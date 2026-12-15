// SPDX-License-Identifier: GPL-3.0-only
// Official XeSS 3.0.2 XeFG presenter contract tests.
//
// In-process: constants, neutral depth readback, runtime admission (unsigned
// refusal, pinned mock acceptance, wrong-hash refusal), swapchain-less Gpu, and
// the XeFG/XeLL teardown order.
//
// Child process (the real presenter loop with mock libxess_fg/libxell):
// 10 frames with a shot cut, three back-to-back resize generations, a watchdog
// stall with the 1x recovery relaunch, and clean 1x refusal of unsigned and
// wrong-hash runtimes. The mock DLLs append every ABI call to a file so the
// assertions are made from observed state, not from the presenter's claims.
#include "fg_controller.h"
#include "xefg_ext_unlock.h"
#include "xefg_ext_pace.h"
#include "xefg_ext_write.h"
#include "xefg_presenter.h"
#include "xefg_runtime.h"
#include <bcrypt.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nr::fg;
using namespace nr::fg::vfg;
namespace fs = std::filesystem;

namespace {
void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

std::string read_text(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), {});
}

size_t count_occurrences(std::string_view text, std::string_view needle)
{
    size_t count = 0, position = 0;
    while ((position = text.find(needle, position)) != std::string_view::npos) {
        ++count;
        position += needle.size();
    }
    return count;
}

std::vector<std::string> split_lines(std::string_view text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        if (end > start) lines.emplace_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

// First log line containing `needle`, trimmed at the newline. Used by the
// in-process cases, so it must be defined before every caller.
std::string line_with(const std::string& text, const char* needle)
{
    const auto at = text.find(needle);
    expect(at != std::string::npos, needle);
    const auto end = text.find('\n', at);
    return text.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

// Value of `key=` in one log line, up to the next space. Empty when absent.
std::string field_of(const std::string& line, const char* key)
{
    const auto at = line.find(key);
    if (at == std::string::npos) return {};
    const auto start = at + std::strlen(key);
    const auto end = line.find(' ', start);
    return line.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

// Independent per-input output count from the fixture's own `out` records. It
// never reads the presenter's framesPresented claim.
std::map<uint32_t, uint32_t> fixture_outputs(const std::string& calls)
{
    std::map<uint32_t, uint32_t> counts;
    for (const auto& line : split_lines(calls)) {
        if (line.find("xefg_mock_ext out present_id=") == std::string::npos) continue;
        counts[static_cast<uint32_t>(std::stoul(field_of(line, "present_id=")))] += 1;
    }
    return counts;
}

uint32_t last_observed(const std::string& log)
{
    const auto at = log.rfind("event=xefg_observed observed=");
    if (at == std::string::npos) return 0;
    const auto end = log.find('\n', at);
    return static_cast<uint32_t>(std::stoul(field_of(
        log.substr(at, end == std::string::npos ? std::string::npos : end - at), "observed=")));
}

// The fixture's output count must equal what the provider reported for every
// input, so a provider that reports two frames while emitting one fails.
bool burst_agrees(const std::string& calls, const std::string& log)
{
    const auto observed = last_observed(log);
    const auto counts = fixture_outputs(calls);
    if (!observed || counts.empty()) return false;
    for (const auto& entry : counts)
        if (entry.second != observed) return false;
    return true;
}

struct EnvScope {
    struct Saved {
        std::wstring name;
        std::optional<std::wstring> value;
    };
    std::vector<Saved> saved;
    void set(const wchar_t* name, const std::wstring& value)
    {
        const auto known = std::find_if(saved.begin(), saved.end(),
            [&](const Saved& entry) { return entry.name == name; });
        if (known == saved.end()) {
            wchar_t buffer[32768]{};
            const DWORD length = GetEnvironmentVariableW(name, buffer, ARRAYSIZE(buffer));
            Saved entry{name, std::nullopt};
            if (length && length < ARRAYSIZE(buffer)) entry.value = std::wstring(buffer, length);
            saved.push_back(std::move(entry));
        }
        SetEnvironmentVariableW(name, value.empty() ? nullptr : value.c_str());
    }
    void clear(const wchar_t* name) { set(name, L""); }
    ~EnvScope()
    {
        for (const auto& entry : saved)
            SetEnvironmentVariableW(entry.name.c_str(), entry.value ? entry.value->c_str() : nullptr);
    }
};

std::wstring widen(const std::string& text)
{
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(length), L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

std::string sha256_file(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    const std::vector<unsigned char> bytes(std::istreambuf_iterator<char>(stream), {});
    expect(!bytes.empty(), "hash fixture is readable");
    BCRYPT_ALG_HANDLE algorithm{};
    expect(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0, "bcrypt open");
    std::array<unsigned char, 32> digest{};
    const NTSTATUS status = BCryptHash(algorithm, nullptr, 0, const_cast<unsigned char*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    expect(status >= 0, "bcrypt sha256");
    const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 15]);
    }
    return result;
}

void trust_mock(EnvScope& env, const fs::path& runtimeDir, const std::wstring& callLog)
{
    env.set(L"OBS_NR_TEST_XESS_TRUST_MOCK", L"1");
    env.set(L"OBS_NR_TEST_XESS_FG_SHA256", widen(sha256_file(runtimeDir / L"libxess_fg.dll")));
    env.set(L"OBS_NR_TEST_XESS_XELL_SHA256", widen(sha256_file(runtimeDir / L"libxell.dll")));
    env.set(L"OBS_NR_TEST_XESS_CALL_LOG", callLog);
}

void wait_for(const std::function<bool()>& predicate, DWORD timeoutMs, const char* why,
    const Controller* controller = nullptr)
{
    const auto deadline = clock_ns() + uint64_t{timeoutMs} * 1'000'000;
    while (clock_ns() < deadline) {
        if (predicate()) return;
        if (controller && !controller->alive())
            throw std::runtime_error(std::string("presenter exited while waiting: ") + why);
        Sleep(10);
    }
    throw std::runtime_error(std::string("timeout: ") + why);
}

void wait_for_log(const fs::path& log, std::string_view needle, size_t count, DWORD timeoutMs,
    const char* why, const Controller* controller = nullptr)
{
    wait_for([&] { return count_occurrences(read_text(log), needle) >= count; }, timeoutMs, why, controller);
}

std::string wait_initialized(const fs::path& log, const Controller& controller, const char* backend, size_t count)
{
    const auto prefix = std::string("event=initialized backend=") + backend + ' ';
    std::string snapshot;
    wait_for([&] {
        snapshot = read_text(log);
        // The unbuffered writer can expose the event prefix before its fields.
        const auto lastNewline = snapshot.find_last_of('\n');
        if (lastNewline == std::string::npos) return false;
        snapshot.resize(lastNewline + 1);
        return count_occurrences(snapshot, prefix) >= count;
    }, 20000, "complete presenter initialization record", &controller);
    return snapshot;
}

void expect_initialized_low_latency(const std::string& log, const char* backend, long expected)
{
    const auto at = log.find(std::string("event=initialized backend=") + backend);
    expect(at != std::string::npos, "initialized line");
    const auto end = log.find('\n', at);
    expect(end != std::string::npos, "complete initialized line");
    const auto line = log.substr(at, end - at);
    expect(field_of(line, " low_latency=") == std::to_string(expected),
        "initialized low_latency report");
    std::printf("INFO xefg_presenter: initialized backend=%s low_latency=%ld\n", backend, expected);
}

struct TestWindow {
    HWND hwnd{};
    TestWindow()
    {
        hwnd = CreateWindowExW(0, L"STATIC", L"xefg-presenter-test", WS_OVERLAPPEDWINDOW, 0, 0, 1280, 720,
            nullptr, nullptr, nullptr, nullptr);
        expect(hwnd != nullptr, "hidden test window");
    }
    ~TestWindow() { if (hwnd) DestroyWindow(hwnd); }
    TestWindow(const TestWindow&) = delete;
    TestWindow& operator=(const TestWindow&) = delete;
};

ComPtr<ID3D12Device> make_d3d12_device()
{
    ComPtr<ID3D12Device> device;
    expect(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))),
        "D3D12 device");
    return device;
}

Session make_session(ID3D12Device* device, const fs::path& runtimeDir)
{
    Session session{};
    session.backend = Backend::XeFg;
    session.width = 1280;
    session.height = 720;
    session.adapter = device->GetAdapterLuid();
    session.multiplier = 2;
    // Every real launch publishes the request; a zero request is reserved for
    // the controller's stock-2x recovery session.
    session.xefgRequestMultiplier = 2;
    session.generation = 1;
    session.launchEpoch = 1;
    const auto dir = runtimeDir.wstring();
    expect(dir.size() < ARRAYSIZE(session.xessRuntimeDir), "runtime dir fits session");
    std::copy(dir.begin(), dir.end(), session.xessRuntimeDir);
    session.xessRuntimeDir[dir.size()] = L'\0';
    return session;
}

void constants_contract()
{
    XeFgFrameInput input{};
    input.width = 2560;
    input.height = 1440;
    auto constants = xefg_frame_constants(input);
    expect(constants.resetHistory == 0, "no reset without a cut");
    expect(constants.viewMatrix[0] == 1.0f && constants.viewMatrix[5] == 1.0f &&
        constants.viewMatrix[10] == 1.0f && constants.viewMatrix[15] == 1.0f, "identity view matrix");
    unsigned zeros = 0;
    for (unsigned i = 0; i < 16; ++i) if (i % 5) zeros += constants.viewMatrix[i] == 0.0f ? 1u : 0u;
    expect(zeros == 12, "identity view has exactly twelve zero entries");
    const float f = 1.0f / std::tan(60.0f * 3.14159265358979323846f / 360.0f);
    expect(std::abs(constants.projectionMatrix[5] - f) < 1e-5f, "fixed 60 degree vertical projection");
    expect(std::abs(constants.projectionMatrix[0] - f * 1440.0f / 2560.0f) < 1e-5f,
        "projection respects the render aspect");
    expect(constants.projectionMatrix[11] == -1.0f, "D3D projection w = -z");
    expect(constants.jitterOffsetX == 0.0f && constants.jitterOffsetY == 0.0f, "zero jitter");
    for (const auto cut : {true, false}) {
        XeFgFrameInput shot{};
        shot.shotCut = cut;
        expect((xefg_frame_constants(shot).resetHistory == 1) == cut, "shotCut maps to resetHistory");
    }
    XeFgFrameInput discontinuity{};
    discontinuity.discontinuity = true;
    expect(xefg_frame_constants(discontinuity).resetHistory == 1, "discontinuity maps to resetHistory");
    XeFgFrameInput flowReset{};
    flowReset.flowReset = true;
    expect(xefg_frame_constants(flowReset).resetHistory == 1, "flow reset maps to resetHistory");
    XeFgFrameInput scaled{};
    scaled.mvScaleX = 10.0f / 7.0f;
    scaled.mvScaleY = 0.75f;
    scaled.frameRenderTimeMs = 500.0f;
    auto result = xefg_frame_constants(scaled);
    expect(result.motionVectorScaleX == 10.0f / 7.0f && result.motionVectorScaleY == 0.75f,
        "motion scale passes through");
    expect(result.frameRenderTime == 100.0f, "render time is clamped");
    std::printf("PASS xefg_presenter: constants 2d_identity_view fixed_60deg zero_jitter "
        "shotCut/discontinuity/flowReset -> resetHistory=1 mv_scale passthrough\n");
}

void depth_contract(const fs::path& runtimeDir, const fs::path& scratch)
{
    EnvScope env;
    env.set(L"OBS_NR_TEST_XESS_CALL_LOG", (scratch / L"depth-calls.log").wstring());
    auto device = make_d3d12_device();
    Session session = make_session(device.Get(), runtimeDir);
    TestWindow window;
    Gpu gpu(session, window.hwnd, 2, false);
    expect(gpu.swapchain_less() && gpu.swapchain() == nullptr, "Gpu constructed without a swapchain");
    expect(gpu.dxgi_factory() != nullptr && gpu.d3d_device() != nullptr && gpu.drawQueue != nullptr,
        "swapchain-less Gpu still owns device, queues, and factory");
    XeFgGuides guides;
    expect(guides.ensure(gpu, 896, 504), "guide extent 896x504 allocated");
    expect(guides.width() == 896 && guides.height() == 504, "guide extent recorded");
    expect(guides.verify_neutral(gpu.d3d_device(), gpu.drawQueue.Get()), "neutral depth is R32_FLOAT 1.0");
    expect(guides.ensure(gpu, 960, 540), "guide extent changes cleanly");
    expect(guides.verify_neutral(gpu.d3d_device(), gpu.drawQueue.Get()), "resized depth is still 1.0");
    std::printf("PASS xefg_presenter: gpu swapchain_less=true depth R32_FLOAT=1.0 extent=896x504 "
        "then 960x540\n");
}

void loader_contract(const fs::path& runtimeDir, const fs::path& scratch)
{
    const auto log = scratch / L"loader.log";
    FILE* file = nullptr;
    _wfopen_s(&file, log.c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    EnvScope env;
    env.clear(L"OBS_NR_TEST_XESS_TRUST_MOCK");
    env.clear(L"OBS_NR_TEST_XESS_FG_SHA256");
    env.clear(L"OBS_NR_TEST_XESS_XELL_SHA256");
    XeFgRuntime runtime;
    expect(runtime.open(runtimeDir.wstring(), file) == XeFgLoadStatus::SignatureRejected,
        "unsigned fixtures are refused before admission");
    expect(!runtime.loaded(), "refused runtime has no exports");
    env.set(L"OBS_NR_TEST_XESS_TRUST_MOCK", L"1");
    env.set(L"OBS_NR_TEST_XESS_FG_SHA256", widen(sha256_file(runtimeDir / L"libxess_fg.dll")));
    env.set(L"OBS_NR_TEST_XESS_XELL_SHA256", widen(sha256_file(runtimeDir / L"libxell.dll")));
    expect(runtime.open(runtimeDir.wstring(), file) == XeFgLoadStatus::Ok, "pinned mock runtime admitted");
    expect(runtime.loaded() && runtime.test_fixture(), "all required exports resolved");
    const auto version = runtime.swapchain_version();
    expect(version.major == 3 && version.minor == 0 && version.patch == 2, "mock reports 3.0.2");
    runtime.close();
    env.set(L"OBS_NR_TEST_XESS_FG_SHA256", std::wstring(64, L'0'));
    expect(runtime.open(runtimeDir.wstring(), file) == XeFgLoadStatus::HashMismatch,
        "wrong pinned hash refused");
    env.clear(L"OBS_NR_TEST_XESS_TRUST_MOCK");
    expect(runtime.open((runtimeDir / L"missing").wstring(), file) == XeFgLoadStatus::MissingLibrary,
        "missing runtime directory refused");
    expect(runtime.open(L"relative-xess", file) == XeFgLoadStatus::UntrustedPath,
        "relative runtime directory refused");
    std::printf("PASS xefg_presenter: loader unsigned=%s pinned=ok wrong_hash=%s missing=%s "
        "relative=%s exports_resolved=1\n",
        xefg_load_status_name(XeFgLoadStatus::SignatureRejected),
        xefg_load_status_name(XeFgLoadStatus::HashMismatch),
        xefg_load_status_name(XeFgLoadStatus::MissingLibrary),
        xefg_load_status_name(XeFgLoadStatus::UntrustedPath));
}

void presenter_lifecycle(const fs::path& runtimeDir, const fs::path& scratch)
{
    const auto callLog = scratch / L"lifecycle-calls.log";
    std::error_code ignored;
    fs::remove(callLog, ignored);
    EnvScope env;
    trust_mock(env, runtimeDir, callLog.wstring());
    auto device = make_d3d12_device();
    Session session = make_session(device.Get(), runtimeDir);
    TestWindow window;
    Gpu gpu(session, window.hwnd, 2, false);
    auto runtime = std::make_unique<XeFgRuntime>();
    FILE* file = nullptr;
    const auto presenterLog = scratch / L"lifecycle.log";
    _wfopen_s(&file, presenterLog.c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    expect(runtime->open(runtimeDir.wstring(), file) == XeFgLoadStatus::Ok, "lifecycle runtime admitted");
    XeFgPresenter presenter(gpu, session, file);
    expect(presenter.open(std::move(runtime)), "XeFG presenter initializes on the mock ABI");
    expect(presenter.owns_presentation(), "XeFG owns presentation");
    expect(presenter.max_in_flight_pairs() == 1, "one original pair in flight");
    expect(presenter.close(), "XeFG teardown succeeds");
    if (file) {
        std::fclose(file);
        file = nullptr;
    }
    const auto calls = read_text(callLog);
    const auto presenterOutput = read_text(presenterLog);
    // The stock 2x descriptor is the sentinel: every field the provider sees
    // must equal the pre-burst configuration, and no latency cap is applied.
    const auto init = line_with(calls, "xefg_init hwnd=");
    expect(init.find("size=1280x720 format=28 buffers=3 flags=0x0 swap_effect=4 scaling=0 samples=1 usage=32") !=
        std::string::npos, "the 2x init descriptor is byte-for-byte the stock one");
    const auto recorded = line_with(calls, "xefg_desc buffers=");
    expect(recorded.find("buffers=3 flags=0x0 swap_effect=4 scaling=0 samples=1 usage=32 format=28") !=
        std::string::npos, "DXGI recorded the unchanged stock descriptor");
    const auto initialized = line_with(presenterOutput, "event=xefg_initialized");
    expect(initialized.find("buffer_count=3 latency=0 flag=none") != std::string::npos,
        "the 2x initialized line reports the stock depth and no latency cap");
    expect(presenterOutput.find("latency=skipped flag=none reason=stock_2x") != std::string::npos,
        "the 2x path skips SetMaximumFrameLatency");
    const auto destroy = calls.find("xefg_destroy");
    const auto xellDestroy = calls.find("xell_destroy");
    expect(calls.find("xefg_init ") != std::string::npos, "proxy swapchain initialized");
    expect(destroy != std::string::npos && xellDestroy != std::string::npos && destroy < xellDestroy,
        "xefgSwapChainDestroy precedes xellDestroyContext");
    expect(count_occurrences(calls, "xefg_destroy") == 1 && count_occurrences(calls, "xell_destroy") == 1,
        "exactly one teardown pair");
    std::printf("PASS xefg_presenter: lifecycle init -> destroy -> xell_destroy order "
        "swapchain_less=1 owns_presentation=1\n");
}

// The presenter must take the documented guarded install entry, not the raw
// session install. The provider derives its own report from the image, so the
// applied session reports 5 while a non-XeFg session with the same stale
// switches reports the stock 3: the guard is reachable from the product path
// and no byte is patched for the wrong backend.
void unlock_guard_reachability(const fs::path& extDir, const fs::path& scratch)
{
    const auto logPath = scratch / L"unlock-guard.log";
    const auto callLog = scratch / L"unlock-guard-calls.log";
    std::error_code ignored;
    fs::remove(logPath, ignored);
    fs::remove(callLog, ignored);
    EnvScope env;
    trust_mock(env, extDir, callLog.wstring());
    auto device = make_d3d12_device();
    TestWindow window;
    FILE* file = nullptr;
    _wfopen_s(&file, logPath.c_str(), L"wb");
    expect(file != nullptr, "unlock guard log");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    const auto run = [&](Backend backend) {
        Session session = make_session(device.Get(), extDir);
        session.backend = backend;
        session.multiplier = 6;
        session.xefgRequestMultiplier = 6;
        session.xefgStabilityMask = static_cast<LONG>(xefg_mask_mfg_unlock | xefg_mask_extra_pacing);
        Gpu gpu(session, window.hwnd, 2, false);
        auto runtime = std::make_unique<XeFgRuntime>();
        expect(runtime->open(extDir.wstring(), file) == XeFgLoadStatus::Ok,
            "unlock guard runtime admitted");
        XeFgPresenter presenter(gpu, session, file);
        expect(presenter.open(std::move(runtime)), "unlock guard session initializes");
        expect(presenter.close(), "unlock guard session closes");
        expect(!xefg_ext::installed(), "close releases the provider claim");
    };
    // The applied XeFg session runs first, so the non-XeFg session below is
    // refused while a previous apply is in the same process history.
    run(Backend::XeFg);
    run(Backend::NativeVfg);
    if (file) {
        std::fclose(file);
        file = nullptr;
    }
    const auto log = read_text(logPath);
    expect(count_occurrences(log, "event=xefg_unlock applied=1") == 1, "one applied unlock");
    const auto applied = line_with(log, "event=xefg_unlock applied=1");
    expect(applied.find("family=fg78 sites=5/5") != std::string::npos,
        "the XeFg session applied all five sites");
    const auto refusedAt = log.find("event=xefg_unlock applied=0");
    expect(refusedAt != std::string::npos, "the non-XeFg session reports a refusal");
    const auto refused = line_with(log.substr(refusedAt), "event=xefg_unlock applied=0");
    expect(field_of(refused, "reason=") == "backend_not_xefg",
        "the non-XeFg refusal names the backend guard");
    expect(log.find("event=xefg_count requested=6 ceiling=5 configured=6 reported_max=5") !=
        std::string::npos, "the applied session reports the patched ceiling");
    expect(log.find("event=xefg_count requested=6 ceiling=1 configured=2 reported_max=3 observed=0 "
        "source=getter reason=backend_not_xefg recovery=0") != std::string::npos,
        "the refused session reports the stock ceiling and no live request");
    std::printf("PASS xefg_presenter: unlock_guard applied=1 backend_not_xefg=1 "
        "patched_report=5 stock_report=3\n");
}

void forced_low_latency(const fs::path& runtimeDir, const fs::path& scratch)
{
    const auto callLog = scratch / L"forced-low-latency-calls.log";
    const auto presenterLog = scratch / L"forced-low-latency.log";
    std::error_code ignored;
    fs::remove(callLog, ignored);
    fs::remove(presenterLog, ignored);
    EnvScope env;
    trust_mock(env, runtimeDir, callLog.wstring());
    env.clear(L"OBS_NR_TEST_XESS_SLEEP_UNSUPPORTED");
    env.clear(L"OBS_NR_TEST_XESS_LAST_SLEEP_LOW");
    auto device = make_d3d12_device();
    Session session = make_session(device.Get(), runtimeDir);
    session.lowLatency = 0; // the UI vfg_low_latency unchecked case
    TestWindow window;
    Gpu gpu(session, window.hwnd, 2, false);
    FILE* file = nullptr;
    _wfopen_s(&file, presenterLog.c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    auto runtime = std::make_unique<XeFgRuntime>();
    expect(runtime->open(runtimeDir.wstring(), file) == XeFgLoadStatus::Ok, "forced latency runtime admitted");
    XeFgPresenter presenter(gpu, session, file);
    expect(presenter.open(std::move(runtime)),
        "XeFG forces XeLL sleep so low-latency unchecked still enables 2x");
    expect(presenter.close(), "forced low-latency teardown");
    if (file) {
        std::fclose(file);
        file = nullptr;
    }
    const auto calls = read_text(callLog);
    expect(calls.find("xell_sleep_mode low_latency=1") != std::string::npos,
        "XeLL sleep is forced on despite Session.lowLatency=0");
    expect(calls.find("xefg_latency_reduction context=") != std::string::npos,
        "latency reduction is linked to the sleep-on context");
    expect(calls.find("xefg_enabled latency_mismatch") == std::string::npos,
        "the mock driver never sees a sleep/link mismatch");
    expect(count_occurrences(calls, "xefg_enabled enabled=1") == 1,
        "2x is enabled with low latency unchecked");
    expect(count_occurrences(calls, "xefg_create_context") == 1,
        "one context, no recreate retry");
    const auto log = read_text(presenterLog);
    expect(log.find("event=xefg_low_latency_forced session=0") != std::string::npos,
        "forced low latency is logged");
    expect(log.find("low_latency=1 forced=1") != std::string::npos,
        "initialized reports the effective forced low-latency state");
    expect(log.find("latency_reduction=1") != std::string::npos,
        "initialized keeps the XeLL link");
    std::printf("PASS xefg_presenter: forced_low_latency session=0 -> xell_sleep=1 + link -> "
        "set_enabled=0 no_recreate\n");
}

void sleep_refusal_fallback(const fs::path& runtimeDir, const fs::path& scratch)
{
    const auto callLog = scratch / L"sleep-refusal-calls.log";
    const auto presenterLog = scratch / L"sleep-refusal.log";
    std::error_code ignored;
    fs::remove(callLog, ignored);
    fs::remove(presenterLog, ignored);
    EnvScope env;
    trust_mock(env, runtimeDir, callLog.wstring());
    env.set(L"OBS_NR_TEST_XESS_SLEEP_UNSUPPORTED", L"1");
    auto device = make_d3d12_device();
    Session session = make_session(device.Get(), runtimeDir);
    session.lowLatency = 1;
    TestWindow window;
    Gpu gpu(session, window.hwnd, 2, false);
    FILE* file = nullptr;
    _wfopen_s(&file, presenterLog.c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    auto runtime = std::make_unique<XeFgRuntime>();
    expect(runtime->open(runtimeDir.wstring(), file) == XeFgLoadStatus::Ok, "sleep refusal runtime admitted");
    XeFgPresenter presenter(gpu, session, file);
    expect(!presenter.open(std::move(runtime)),
        "an unsupported XeLL sleep mode is a clean init failure, not a silent 1x");
    expect(presenter.close(), "failed init releases the XeLL context cleanly");
    if (file) {
        std::fclose(file);
        file = nullptr;
    }
    const auto calls = read_text(callLog);
    expect(calls.find("xell_sleep_mode low_latency=1") != std::string::npos, "sleep-on was attempted");
    expect(calls.find("xell_sleep_unsupported") != std::string::npos, "driver rejected sleep-on");
    expect(calls.find("xefg_create_context") == std::string::npos,
        "no XeFG context is created after the sleep refusal");
    const auto log = read_text(presenterLog);
    expect(log.find("event=xefg_init_failed stage=xell_set_sleep_mode result=-10") != std::string::npos,
        "the true failure stage and result are recorded");
    std::printf("PASS xefg_presenter: sleep_refusal -> stage=xell_set_sleep_mode result=-10 "
        "no_context clean_close\n");
}

struct ProducerFixture {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> color, motion;
    std::unique_ptr<ipc::Producer> producer;
    ipc::Shape shape;
    LUID luid{};
    std::vector<uint32_t> pixels;
    ProducerFixture(const std::wstring& mapping, uint32_t width, uint32_t height, uint32_t guideWidth,
        uint32_t guideHeight)
        : shape{width, height, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
              {}, false, false, {guideWidth, guideHeight}}
    {
        D3D_FEATURE_LEVEL level{};
        expect(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &device, &level, &context)), "D3D11CreateDevice");
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        expect(SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&desc)), "producer adapter");
        luid = desc.AdapterLuid;
        color = make_texture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM);
        motion = make_texture(guideWidth, guideHeight, DXGI_FORMAT_R16G16_FLOAT);
        std::vector<uint8_t> zeros(size_t{guideWidth} * guideHeight * 4, 0);
        context->UpdateSubresource(motion.Get(), 0, nullptr, zeros.data(), guideWidth * 4, 0);
        pixels.assign(size_t{width} * height, 0xFF102030u);
        producer = std::make_unique<ipc::Producer>(device.Get(), mapping, shape);
    }
    ComPtr<ID3D11Texture2D> make_texture(uint32_t width, uint32_t height, DXGI_FORMAT format)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        expect(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &texture)), "producer texture");
        return texture;
    }
    ipc::FrameKey key(uint64_t frame, uint64_t tick) const
    {
        return ipc::FrameKey{0x51u, static_cast<uint32_t>(producer->generation()), frame, tick, 1, 2};
    }
    ipc::Status publish(uint64_t frame, uint64_t tick, bool shotCut, uint64_t intervalNs = 16'666'667,
        ipc::FlowProvenance provenance = ipc::FlowProvenance::Valid, uint64_t arrivalAgeNs = 0,
        uint64_t picture = 0)
    {
        const uint32_t bar = static_cast<uint32_t>(((picture ? picture : frame) * 40) % (shape.width - 64));
        std::fill(pixels.begin(), pixels.end(), 0xFF102030u);
        for (uint32_t y = 100; y < 164; ++y)
            for (uint32_t x = bar; x < bar + 64; ++x)
                pixels[size_t{y} * shape.width + x] = 0xFFE8E8E8u;
        context->UpdateSubresource(color.Get(), 0, nullptr, pixels.data(), shape.width * 4, 0);
        const bool validFlow = provenance == ipc::FlowProvenance::Valid;
        ipc::FlowSample flow{};
        flow.owner = ipc::FlowOwner::NrOwned;
        flow.provenance = provenance;
        flow.mvScaleX = static_cast<float>(shape.width) / static_cast<float>(shape.guides.width);
        flow.mvScaleY = static_cast<float>(shape.height) / static_cast<float>(shape.guides.height);
        flow.pairPrevTick = frame ? frame - 1 : 0;
        flow.pairCurrTick = frame;
        flow.shotCut = shotCut;
        flow.reset = !validFlow;
        flow.hasSharedMv = validFlow;
        flow.currColor = key(frame, tick);
        flow.prevColor = frame > 1 ? key(frame - 1, tick - intervalNs) :
            key(0x1000, 0x1000ull * 16'666'667ull);
        const ipc::FlowBundle bundle{validFlow ? motion.Get() : nullptr, flow.currColor, flow};
        const auto status = producer->publish(color.Get(), tick, clock_ns() - arrivalAgeNs, false, tick, nullptr, 50,
            false, bundle);
        if (status != ipc::Status::Ok && status != ipc::Status::Dropped) {
            D3D11_TEXTURE2D_DESC colorDesc{}, motionDesc{};
            color->GetDesc(&colorDesc);
            motion->GetDesc(&motionDesc);
            char message[512]{};
            std::snprintf(message, sizeof(message),
                "producer publish status=%d frame=%llu gen=%llu shape=%ux%u guide=%ux%u color=%ux%u f=%u mips=%u arr=%u "
                "motion=%ux%u f=%u mips=%u arr=%u prev(g=%u s=%llu t=%llu) curr(g=%u s=%llu t=%llu) "
                "mv=%d owner=%d prov=%d scale=%.4f,%.4f ticks=%llu,%llu",
                static_cast<int>(status), static_cast<unsigned long long>(frame),
                static_cast<unsigned long long>(producer->generation()), shape.width, shape.height,
                shape.guides.width, shape.guides.height, colorDesc.Width, colorDesc.Height,
                static_cast<unsigned>(colorDesc.Format), colorDesc.MipLevels, colorDesc.ArraySize,
                motionDesc.Width, motionDesc.Height, static_cast<unsigned>(motionDesc.Format),
                motionDesc.MipLevels, motionDesc.ArraySize, flow.prevColor.resourceGeneration,
                static_cast<unsigned long long>(flow.prevColor.submissionSerial),
                static_cast<unsigned long long>(flow.prevColor.canonicalTick),
                flow.currColor.resourceGeneration,
                static_cast<unsigned long long>(flow.currColor.submissionSerial),
                static_cast<unsigned long long>(flow.currColor.canonicalTick),
                flow.hasSharedMv ? 1 : 0, static_cast<int>(flow.owner), static_cast<int>(flow.provenance),
                flow.mvScaleX, flow.mvScaleY, static_cast<unsigned long long>(flow.pairPrevTick),
                static_cast<unsigned long long>(flow.pairCurrTick));
            throw std::runtime_error(message);
        }
        return status;
    }
};

std::wstring mapping_name(const wchar_t* tag, uint32_t serial)
{
    return std::wstring(L"Local\\nr-xefg-test-") + tag + L"-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(serial);
}

void happy_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    const auto presenterLog = scratch / L"happy-presenter.log";
    const auto callLog = scratch / L"happy-calls.log";
    std::error_code ignored;
    fs::remove(presenterLog, ignored);
    fs::remove(callLog, ignored);
    EnvScope env;
    trust_mock(env, runtimeDir, callLog.wstring());
    env.set(L"OBS_NR_VFG_PRESENTER", presenterExe.wstring());
    env.set(L"OBS_NR_VFG_LOG", presenterLog.wstring());
    env.clear(L"OBS_NR_TEST_STALL_WORKER_MS");
    ProducerFixture fixture(mapping_name(L"happy", 1), 1280, 720, 896, 504);
    LaunchOptions options{};
    options.backend = Backend::XeFg;
    options.multiplier = 2;
    options.xessRuntimeDir = runtimeDir.wstring();
    options.fpsOverlay = 1;
    options.lowLatency = 1;
    Controller controller(options);
    auto offer = fixture.producer->connect(controller.peer());
    expect(controller.offer(offer, fixture.shape, fixture.luid), "happy offer");
    expect(WaitForSingleObject(fixture.producer->control_event(), 10000) == WAIT_OBJECT_0 &&
        fixture.producer->status() == ipc::Status::Ok, "happy IPC handshake");
    wait_initialized(presenterLog, controller, "xefg", 1);
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= 10; ++frame) {
        const auto tick = start + frame * 16'666'667ull;
        while (clock_ns() < tick) Sleep(1);
        fixture.publish(frame, tick, frame == 5);
    }
    wait_for_log(presenterLog, "event=xefg_frame ", 8, 15000, "eight XeFG originals presented", &controller);
    for (int resize = 0; resize < 3; ++resize) {
        expect(controller.request_resize(), "happy request resize");
        wait_for([&] { return controller.resize_drained(); }, 10000, "resize drained", &controller);
        offer = fixture.producer->connect(controller.peer());
        expect(controller.offer(offer, fixture.shape, fixture.luid), "happy re-offer");
        expect(WaitForSingleObject(fixture.producer->control_event(), 10000) == WAIT_OBJECT_0,
            "happy re-offer handshake");
        wait_initialized(presenterLog, controller, "xefg", static_cast<size_t>(resize) + 2);
    }
    controller.stop();
    wait_for([&] { return !controller.alive(); }, 10000, "happy presenter exit");
    expect(fixture.producer->retire() == ipc::Status::Ok, "happy producer retire");

    const auto log = read_text(presenterLog);
    const auto calls = read_text(callLog);
    expect_initialized_low_latency(log, "xefg", 1);
    expect(count_occurrences(log, "event=offer mode=2x") == 4, "four 2x offers");
    expect(count_occurrences(log, "event=initialized backend=xefg") == 4, "four XeFG generations");
    expect(count_occurrences(log, "event=resize_drained") == 3, "three resize drains");
    expect(count_occurrences(log, "event=xefg_teardown") == 4, "four XeFG teardowns");
    expect(count_occurrences(log, "event=error") == 0 &&
        log.find("DXGI_ERROR_INVALID_CALL") == std::string::npos &&
        log.find("0x887A0001") == std::string::npos, "zero presenter errors / invalid calls");
    expect(count_occurrences(log, "event=session_finished exit_reason=0") == 1, "clean session exit");
    expect(count_occurrences(calls, "xefg_destroy") == 4, "four swapchain destroys");
    expect(count_occurrences(calls, "xell_destroy") == 4, "four XeLL destroys");
    expect(count_occurrences(log, "event=xefg_count requested=2 ceiling=1 configured=2 reported_max=3 observed=0 source=absent") == 4,
        "every locked 2x generation keeps one interpolation");
    expect(count_occurrences(calls, "xefg_get_init_params") == 0,
        "the stock mock has no count getter and the presenter never calls one");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames") == 0,
        "a stock 2x session never calls the count setter");
    expect(count_occurrences(log, "event=xefg_observed observed=2 configured=2") >= 1,
        "the stock session is observed at two frames");
    expect(count_occurrences(calls, "xefg_tag_constants") >= 8, "every original tagged");
    expect(count_occurrences(calls, "xefg_tag_resource") >= 24, "depth, motion, and backbuffer tagged");
    expect(calls.find(" type=1 validity=1 state=0 w=896 h=504 format=41 ") != std::string::npos,
        "neutral R32_FLOAT depth tagged at the shared MV guide extent");
    expect(calls.find(" type=2 validity=1 state=0 w=896 h=504 format=34 ") != std::string::npos,
        "R16G16_FLOAT shared MV proxy tagged at the guide extent");
    expect(calls.find("xefg_init hwnd=") != std::string::npos &&
        calls.find("max_interpolations=1 ui_mode=1") != std::string::npos,
        "official 2x init with UI_MODE_NONE");
    expect(calls.find("view0=1.000000") != std::string::npos &&
        calls.find("proj5=1.732051") != std::string::npos &&
        calls.find("proj11=-1.000000") != std::string::npos && calls.find("jitter=0.000000,0.000000")
            != std::string::npos, "identity view, fixed 60 degree projection, zero jitter");
    expect(calls.find("mv_scale=1.428571,1.428571") != std::string::npos,
        "motion scales from the shared analysis extent");
    expect(calls.find("xell_sleep frame_id=") != std::string::npos, "low latency calls xellSleep");
    expect(count_occurrences(calls, "xell_marker") >= 5 * 8, "XeLL markers around every present");
    const auto lines = split_lines(log);
    bool cutPresented = false;
    std::optional<unsigned> cutId;
    for (const auto& line : lines) {
        if (line.find("event=xefg_frame ") == std::string::npos || line.find(" shot_cut=1 ") == std::string::npos)
            continue;
        cutPresented = true;
        expect(line.find(" reset=1 ") != std::string::npos, "shot cut frame resets XeFG history");
        const auto at = line.find("present_id=");
        expect(at != std::string::npos, "shot cut frame has a present id");
        cutId = static_cast<unsigned>(std::stoul(line.substr(at + 11)));
    }
    expect(cutPresented && cutId.has_value(), "frame 5 shot cut was presented");
    expect(calls.find("xefg_tag_constants present_id=" + std::to_string(*cutId) + " reset=1 ") !=
        std::string::npos, "mock observed resetHistory=1 for the shot cut present id");
    expect(calls.find("xefg_tag_constants present_id=" + std::to_string(*cutId) + " reset=0 ") ==
        std::string::npos, "shot cut present id is not tagged without reset");
    auto from = size_t{0};
    for (int index = 0; index < 3; ++index) {
        const auto drained = log.find("event=resize_drained", from);
        expect(drained != std::string::npos, "resize drain line exists");
        const auto teardown = log.rfind("event=xefg_teardown", drained);
        expect(teardown != std::string::npos && teardown < drained,
            "teardown precedes every resize_drained");
        from = drained + 1;
    }
    const auto callLines = split_lines(calls);
    for (size_t index = 0; index < callLines.size(); ++index) {
        if (callLines[index] != "xefg_destroy") continue;
        expect(index + 1 < callLines.size() && callLines[index + 1] == "xell_destroy",
            "every xefgSwapChainDestroy is immediately followed by xellDestroyContext");
    }
    const auto finished = log.rfind("event=session_finished");
    const auto finalTeardown = log.rfind("event=xefg_teardown");
    expect(finished != std::string::npos && finalTeardown != std::string::npos && finalTeardown < finished,
        "final XeFG teardown precedes session_finished");
    std::printf("PASS xefg_presenter: happy init -> 10 frames shot_cut=5 resetHistory=1 -> 3x resize "
        "destroy<xellDestroy<state3 -> clean exit ofa=0 invalid_calls=0\n");
}

void watchdog_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    const auto presenterLog = scratch / L"watchdog-presenter.log";
    const auto callLog = scratch / L"watchdog-calls.log";
    std::error_code ignored;
    fs::remove(presenterLog, ignored);
    fs::remove(callLog, ignored);
    EnvScope env;
    trust_mock(env, runtimeDir, callLog.wstring());
    env.set(L"OBS_NR_VFG_PRESENTER", presenterExe.wstring());
    env.set(L"OBS_NR_VFG_LOG", presenterLog.wstring());
    env.set(L"OBS_NR_TEST_STALL_WORKER_MS", L"3000");
    ProducerFixture fixture(mapping_name(L"watchdog", 2), 1280, 720, 896, 504);
    LaunchOptions options{};
    options.backend = Backend::XeFg;
    options.multiplier = 2;
    options.xessRuntimeDir = runtimeDir.wstring();
    Controller controller(options);
    auto offer = fixture.producer->connect(controller.peer());
    expect(controller.offer(offer, fixture.shape, fixture.luid), "watchdog offer");
    expect(WaitForSingleObject(fixture.producer->control_event(), 10000) == WAIT_OBJECT_0,
        "watchdog handshake");
    wait_initialized(presenterLog, controller, "xefg", 1);
    wait_for_log(presenterLog, "event=test_worker_stalled delay_ms=3000", 1, 5000,
        "worker stall fixture entered", &controller);
    wait_for([&] { return controller.exit_reason() == ExitReason::Watchdog; }, 10000,
        "watchdog exit reason");
    expect(controller.begin_async_fallback_relaunch(), "watchdog fallback begins");
    RelaunchState state = RelaunchState::Idle;
    wait_for([&] {
        state = controller.poll_async_fallback_relaunch();
        return state == RelaunchState::Ready;
    }, 20000, "watchdog relaunch ready");
    expect(state == RelaunchState::Ready, "watchdog relaunch reached Ready");
    offer = fixture.producer->connect(controller.peer());
    expect(controller.offer(offer, fixture.shape, fixture.luid), "watchdog recovery offer");
    expect(WaitForSingleObject(fixture.producer->control_event(), 10000) == WAIT_OBJECT_0,
        "watchdog recovery handshake");
    const auto log = wait_initialized(presenterLog, controller, "original", 1);
    expect_initialized_low_latency(log, "original", 0);
    expect(log.find("event=watchdog_timeout") != std::string::npos, "watchdog stamped");
    expect(log.find("event=controller_auto_fallback_1x_relaunch") != std::string::npos,
        "controller relaunched at 1x");
    expect(log.find("event=offer mode=1x") != std::string::npos, "recovery preview is 1x");
    expect(count_occurrences(log, "event=test_worker_stalled") == 1,
        "recovery child ignores the first-launch stall fixture");
    expect(log.find("event=xefg_runtime_loaded") != std::string::npos &&
        count_occurrences(log, "event=xefg_initialized") == 1, "XeFG ran only in the first session");
    controller.stop();
    wait_for([&] { return !controller.alive(); }, 10000, "watchdog presenter exit");
    expect(fixture.producer->retire() == ipc::Status::Ok, "watchdog producer retire");
    std::printf("PASS xefg_presenter: watchdog stall_ms=3000 -> exit_reason=Watchdog -> "
        "controller_auto_fallback_1x_relaunch -> mode=1x backend=original\n");
}

void refusal_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch,
    bool wrongHash)
{
    const auto tag = wrongHash ? L"wronghash" : L"unsigned";
    const auto presenterLog = scratch / (std::wstring(tag) + L"-presenter.log");
    const auto callLog = scratch / (std::wstring(tag) + L"-calls.log");
    std::error_code ignored;
    fs::remove(presenterLog, ignored);
    fs::remove(callLog, ignored);
    EnvScope env;
    if (wrongHash) {
        trust_mock(env, runtimeDir, callLog.wstring());
        env.set(L"OBS_NR_TEST_XESS_FG_SHA256", std::wstring(64, L'0'));
    } else {
        env.clear(L"OBS_NR_TEST_XESS_TRUST_MOCK");
        env.clear(L"OBS_NR_TEST_XESS_FG_SHA256");
        env.clear(L"OBS_NR_TEST_XESS_XELL_SHA256");
        env.set(L"OBS_NR_TEST_XESS_CALL_LOG", callLog.wstring());
    }
    env.set(L"OBS_NR_VFG_PRESENTER", presenterExe.wstring());
    env.set(L"OBS_NR_VFG_LOG", presenterLog.wstring());
    env.clear(L"OBS_NR_TEST_STALL_WORKER_MS");
    ProducerFixture fixture(mapping_name(tag, wrongHash ? 4 : 3), 1280, 720, 896, 504);
    LaunchOptions options{};
    options.backend = Backend::XeFg;
    options.multiplier = 2;
    options.xessRuntimeDir = runtimeDir.wstring();
    Controller controller(options);
    auto offer = fixture.producer->connect(controller.peer());
    expect(controller.offer(offer, fixture.shape, fixture.luid), "refusal offer");
    expect(WaitForSingleObject(fixture.producer->control_event(), 10000) == WAIT_OBJECT_0,
        "refusal handshake");
    wait_initialized(presenterLog, controller, "original", 1);
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= 3; ++frame) {
        const auto tick = start + frame * 16'666'667ull;
        while (clock_ns() < tick) Sleep(1);
        fixture.publish(frame, tick, false);
    }
    wait_for_log(presenterLog, "event=present_original", 1, 10000, "1x original preview", &controller);
    controller.stop();
    wait_for([&] { return !controller.alive(); }, 10000, "refusal presenter exit");
    expect(fixture.producer->retire() == ipc::Status::Ok, "refusal producer retire");
    const auto log = read_text(presenterLog);
    const auto calls = read_text(callLog);
    expect_initialized_low_latency(log, "original", 0);
    expect(log.find(wrongHash ? "reason=hash_mismatch" : "reason=signature_rejected") !=
        std::string::npos, wrongHash ? "wrong hash reported" : "unsigned runtime reported");
    expect(log.find("gate=libxess_fg") != std::string::npos, "refusal names the refused library");
    expect(log.find("event=xefg_unavailable_fallback_1x") != std::string::npos,
        "refusal degrades to the 1x preview");
    expect(log.find("event=offer mode=1x") != std::string::npos, "refused session offers 1x");
    expect(log.find("event=xefg_initialized") == std::string::npos, "no XeFG context was created");
    expect(calls.empty(), "refused runtime never reaches an XeSS entry point");
    std::printf("PASS xefg_presenter: refusal %s -> xefg_runtime_rejected -> mode=1x "
        "backend=original no_xess_calls\n", wrongHash ? "wrong_hash" : "unsigned");
}

void real_runtime_probe(const fs::path& scratch)
{
    wchar_t directory[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"OBS_NR_TEST_REAL_XESS_DIR", directory,
        ARRAYSIZE(directory));
    if (!length || length >= ARRAYSIZE(directory)) {
        std::printf("SKIP xefg_presenter: real XeSS admission (OBS_NR_TEST_REAL_XESS_DIR unset)\n");
        return;
    }
    FILE* file = nullptr;
    _wfopen_s(&file, (scratch / L"real-runtime.log").c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    XeFgRuntime runtime;
    expect(runtime.open(directory, file) == XeFgLoadStatus::Ok,
        "official signed XeSS runtime admitted by Authenticode and the pinned hash");
    const auto fg = runtime.swapchain_version();
    const auto xell = runtime.xell_version();
    auto device = make_d3d12_device();
    xefg_swapchain_handle_t context{};
    const auto created = runtime.api().d3d12_create_context(device.Get(), &context);
    if (created == XEFG_SWAPCHAIN_RESULT_SUCCESS) (void)runtime.api().destroy(context);
    std::printf("INFO xefg_presenter: real_xess fg=%u.%u.%u xell=%u.%u.%u context_result=%d\n",
        fg.major, fg.minor, fg.patch, xell.major, xell.minor, xell.patch, static_cast<int>(created));
    runtime.close();
    std::printf("PASS xefg_presenter: real_runtime signature=intel hash=pinned_sdk_3.0.2 "
        "context_result=%d (device-dependent, not part of mock acceptance)\n", static_cast<int>(created));
}

ComPtr<ID3D12Resource> make_gpu_texture(Gpu& gpu, DXGI_FORMAT format, uint32_t width, uint32_t height)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = format;
    ComPtr<ID3D12Resource> texture;
    expect(SUCCEEDED(gpu.d3d_device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture))), "live GPU texture");
    return texture;
}

bool upload_gpu_texture(Gpu& gpu, ID3D12Resource* target, const std::vector<uint8_t>& bytes)
{
    auto* device = gpu.d3d_device();
    const auto desc = target->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = total;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))))
        return false;
    void* mapped{};
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(upload->Map(0, &noRead, &mapped))) return false;
    const size_t rowBytes = size_t{desc.Width} * 4;
    for (uint32_t y = 0; y < desc.Height; ++y)
        std::memcpy(static_cast<uint8_t*>(mapped) + size_t{y} * footprint.Footprint.RowPitch,
            bytes.data() + size_t{y} * rowBytes, rowBytes);
    upload->Unmap(0, nullptr);
    const auto fence = gpu.record_draw([&](ID3D12GraphicsCommandList* cmd) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        cmd->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION destination{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION source{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, footprint};
        cmd->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        cmd->ResourceBarrier(1, &barrier);
    });
    if (!fence) return false;
    ComPtr<ID3D12Fence> done;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    const bool ok = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))) &&
        SUCCEEDED(gpu.drawQueue->Signal(done.Get(), 1)) &&
        SUCCEEDED(done->SetEventOnCompletion(1, event)) &&
        WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 && done->GetCompletedValue() == 1;
    CloseHandle(event);
    return ok;
}

void real_live_run(const fs::path& directory, const fs::path& scratch, LONG lowLatency, const char* tag)
{
    const auto logPath = scratch / (std::wstring(L"real-live-") + widen(tag) + L".log");
    FILE* file = nullptr;
    _wfopen_s(&file, logPath.c_str(), L"wb");
    struct File { FILE*& f; ~File() { if (f) fclose(f); } } close{file};
    auto device = make_d3d12_device();
    TestWindow window;
    Session session = make_session(device.Get(), directory);
    session.lowLatency = lowLatency;
    session.fpsOverlay = 0;
    Gpu gpu(session, window.hwnd, 2, false);
    auto runtime = std::make_unique<XeFgRuntime>();
    expect(runtime->open(directory.wstring(), file) == XeFgLoadStatus::Ok,
        "real live official runtime admitted");
    XeFgPresenter presenter(gpu, session, file);
    expect(presenter.open(std::move(runtime)),
        "real live XeFG init + forced XeLL sleep + set_enabled succeeds");
    constexpr uint32_t width = 1280, height = 720;
    std::vector<uint8_t> colorBytes(size_t{width} * height * 4);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            auto* pixel = colorBytes.data() + (size_t{y} * width + x) * 4;
            pixel[0] = static_cast<uint8_t>(x * 255 / width);
            pixel[1] = static_cast<uint8_t>(y * 255 / height);
            pixel[2] = static_cast<uint8_t>(64 + (x / 64) * 16);
            pixel[3] = 255;
        }
    const std::vector<uint8_t> motionBytes(size_t{width} * height * 4, 0);
    auto motion = make_gpu_texture(gpu, DXGI_FORMAT_R16G16_FLOAT, width, height);
    expect(upload_gpu_texture(gpu, gpu.input[0].Get(), colorBytes), "real live color upload");
    expect(upload_gpu_texture(gpu, motion.Get(), motionBytes), "real live zero-MV upload");
    unsigned twoX = 0;
    for (uint32_t frame = 1; frame <= 8; ++frame) {
        FgOriginalDesc original{};
        original.color = gpu.input[0].Get();
        original.index = 0;
        original.multiplier = 2;
        original.discontinuity = frame == 1;
        original.flow.owner = ipc::FlowOwner::NrOwned;
        original.flow.provenance = ipc::FlowProvenance::Valid;
        original.flow.motion = motion.Get();
        original.flow.guideWidth = width;
        original.flow.guideHeight = height;
        original.flow.mvScaleX = 1.0f;
        original.flow.mvScaleY = 1.0f;
        std::optional<UINT> presented;
        for (int attempt = 0; attempt < 100 && !presented; ++attempt) {
            presented = presenter.present_original(original);
            if (!presented) Sleep(2);
        }
        expect(presented.has_value(), "real live present submitted");
        const auto status = presenter.last_present_status();
        std::printf("INFO xefg_presenter: real_live low_latency=%ld frame=%u frames=%u result=%d enabled=%u\n",
            lowLatency, frame, status.framesPresented, status.result, status.enabled);
        if (frame >= 2 && status.valid && status.framesPresented == 2 && status.result == 0 &&
            status.enabled == 1) {
            expect(presenter.last_presented_count() == 2, "last_presented_count matches framesPresented");
            ++twoX;
        }
        Sleep(16);
    }
    expect(presenter.close(), "real live teardown");
    ComPtr<ID3D12Fence> done;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(event != nullptr, "real live drain event");
    const bool drained = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))) &&
        SUCCEEDED(gpu.drawQueue->Signal(done.Get(), 1)) &&
        SUCCEEDED(done->SetEventOnCompletion(1, event)) &&
        WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
    CloseHandle(event);
    expect(drained, "real live draw queue drain");
    if (file) {
        std::fclose(file);
        file = nullptr;
    }
    expect(twoX >= 6, "real XeFG reports 2 presented frames with SUCCESS on at least 6 of 7 frames");
    std::printf("PASS xefg_presenter: real_live low_latency=%ld two_x_frames=%u/7 framesPresented=2 "
        "frameGenResult=0 isFrameGenEnabled=1\n", lowLatency, twoX);
}

void real_live_present(const fs::path& directory, const fs::path& scratch)
{
    if (!fs::exists(directory / L"libxess_fg.dll") || !fs::exists(directory / L"libxell.dll")) {
        std::printf("SKIP xefg_presenter: real live XeSS runtime missing\n");
        return;
    }
    real_live_run(directory, scratch, 1, "on");
    real_live_run(directory, scratch, 0, "off");
}

// The extended fixture is built beside the stock runtime directory and copied
// under the admitted name, exactly like the stock mock is staged by CMake.
fs::path extended_runtime(const fs::path& runtimeDir)
{
    const auto source = runtimeDir.parent_path() / L"libxess_fg_ext.dll";
    expect(fs::exists(source), "extended count fixture was built");
    const auto dir = runtimeDir.parent_path() / L"xess-fg-ext";
    std::error_code error;
    fs::create_directories(dir, error);
    expect(!error, "extended runtime directory");
    fs::copy_file(source, dir / L"libxess_fg.dll", fs::copy_options::overwrite_existing, error);
    expect(!error, "extended count fixture copy");
    fs::copy_file(runtimeDir / L"libxell.dll", dir / L"libxell.dll",
        fs::copy_options::overwrite_existing, error);
    expect(!error, "extended libxell copy");
    return dir;
}

// One controller-driven XeFG session against a chosen runtime directory. The
// request and the unlock switch are launch options; every assertion reads the
// presenter log or the mock's recorded ABI calls, never the presenter's claim.
struct CountSession {
    fs::path logPath, callPath, runtimeDir, presenterExe;
    std::wstring name;
    std::unique_ptr<EnvScope> env;
    std::unique_ptr<ProducerFixture> fixture;
    std::unique_ptr<Controller> controller;

    CountSession(std::wstring tag, const fs::path& runtime, const fs::path& exe,
        const fs::path& scratch, uint32_t serial, bool detailed = true)
        : logPath(scratch / (detailed ? tag + L"-presenter.log" : L"obs-nr-vfg-presenter.log")),
          callPath(scratch / (tag + L"-calls.log")),
          runtimeDir(runtime), presenterExe(exe), name(std::move(tag))
    {
        std::error_code ignored;
        fs::remove(logPath, ignored);
        fs::remove(callPath, ignored);
        env = std::make_unique<EnvScope>();
        trust_mock(*env, runtimeDir, callPath.wstring());
        env->set(L"OBS_NR_VFG_PRESENTER", presenterExe.wstring());
        if (detailed) env->set(L"OBS_NR_VFG_LOG", logPath.wstring());
        else {
            env->clear(L"OBS_NR_VFG_LOG");
            env->clear(L"OBS_NR_VFG_TRACE");
            env->set(L"TMP", scratch.wstring());
        }
        env->clear(L"OBS_NR_TEST_STALL_WORKER_MS");
        fixture = std::make_unique<ProducerFixture>(mapping_name(name.c_str(), serial), 1280, 720,
            896, 504);
    }
    LaunchOptions options(uint32_t multiplier, bool unlock, bool adaptive = false,
        uint32_t targetFps = 0, bool pacing = true) const
    {
        LaunchOptions value{};
        value.backend = Backend::XeFg;
        value.multiplier = multiplier;
        value.xessRuntimeDir = runtimeDir.wstring();
        uint32_t mask = unlock ? xefg_mask_mfg_unlock : 0u;
        if (unlock && pacing) mask |= xefg_mask_extra_pacing;
        value.xefgStabilityMask = mask;
        value.adaptiveFg = adaptive ? 1u : 0u;
        value.adaptiveTargetFps = targetFps;
        value.fpsOverlay = 1;
        value.lowLatency = 1;
        return value;
    }
    void start(uint32_t multiplier, bool unlock, bool adaptive = false, uint32_t targetFps = 0,
        bool pacing = true)
    {
        controller = std::make_unique<Controller>(options(multiplier, unlock, adaptive, targetFps, pacing));
        auto offer = fixture->producer->connect(controller->peer());
        expect(controller->offer(offer, fixture->shape, fixture->luid), "count offer");
        expect(WaitForSingleObject(fixture->producer->control_event(), 10000) == WAIT_OBJECT_0,
            "count handshake");
    }
    void await_initialized(size_t count) const
    {
        ::wait_initialized(logPath, *controller, "xefg", count);
    }
    void publish(uint64_t first, uint64_t count, uint64_t intervalNs, uint64_t cutFrame = 0)
    {
        const auto start = clock_ns();
        for (uint64_t frame = first; frame < first + count; ++frame) {
            const auto tick = start + frame * intervalNs;
            while (clock_ns() < tick) Sleep(1);
            fixture->publish(frame, tick, frame == cutFrame, intervalNs);
        }
    }
    void await_frames(size_t count)
    {
        wait_for_log(logPath, "event=xefg_frame ", count, 20000, "count originals presented",
            controller.get());
    }
    void stop()
    {
        controller->stop();
        wait_for([&] { return !controller->alive(); }, 10000, "count presenter exit");
        expect(fixture->producer->retire() == ipc::Status::Ok, "count producer retire");
        controller.reset();
    }
    std::string log() const { return read_text(logPath); }
    std::string calls() const { return read_text(callPath); }
};

void count_6x_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-6x", extDir, presenterExe, scratch, 20);
    session.start(6, true);
    expect(session.controller->live_settings().xefgRequestMultiplier == 6,
        "the 6x request reaches the session header");
    session.await_initialized(1);
    session.publish(1, 10, 16'666'667);
    session.await_frames(6);
    wait_for_log(session.logPath, "event=xefg_observed observed=6", 1, 20000,
        "provider observed six frames", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(log.find("event=offer mode=6x") != std::string::npos, "argv carries 6x");
    const auto count = line_with(log, "event=xefg_count requested=6");
    expect(count.find("ceiling=5 configured=6 reported_max=5 observed=0 source=getter reason=ok recovery=0") !=
        std::string::npos, "6x uses the measured five-frame ceiling");
    const auto unlock = line_with(log, "event=xefg_unlock applied=1");
    expect(unlock.find("family=fg78 sites=5/5") != std::string::npos, "unlock installed five sites");
    expect(calls.find("xefg_init hwnd=") != std::string::npos &&
        calls.find("max_interpolations=5 ui_mode=1") != std::string::npos,
        "init asks for the five-frame session ceiling");
    expect(count_occurrences(calls, "xefg_get_init_params") == 1, "getter called exactly once");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=5 ceiling=5 result=0") == 1,
        "exactly one setter(5)");
    const auto initialized = line_with(log, "event=xefg_initialized");
    expect(initialized.find("buffer_count=8 latency=1 flag=waitable") != std::string::npos,
        "the 6x burst keeps one frame in flight so the paced cadence is the displayed cadence");
    const auto init = line_with(calls, "xefg_init hwnd=");
    expect(init.find("buffers=8 flags=0x40") != std::string::npos,
        "the provider receives the waitable burst descriptor");
    const auto recorded = line_with(calls, "xefg_desc buffers=");
    expect(recorded.find("buffers=8 flags=0x40") != std::string::npos,
        "DXGI recorded the applied waitable burst descriptor");
    std::printf("PASS xefg_presenter: count_6x argv=6x header=6 ceiling=5 configured=6 "
        "setter=5 observed=6 buffer_count=8 latency=1 flag=waitable\n");
}

void count_4x_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-4x", extDir, presenterExe, scratch, 21);
    session.start(4, true);
    session.await_initialized(1);
    session.publish(1, 10, 16'666'667);
    session.await_frames(6);
    wait_for_log(session.logPath, "event=xefg_observed observed=4", 1, 20000,
        "provider observed four frames", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    const auto count = line_with(log, "event=xefg_count requested=4");
    expect(count.find("ceiling=5 configured=4 reported_max=5 observed=0 source=getter reason=ok") !=
        std::string::npos, "4x selects the count under the five-frame ceiling");
    expect(calls.find("max_interpolations=5 ui_mode=1") != std::string::npos,
        "init keeps the five-frame ceiling");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=3 ceiling=5 result=0") == 1,
        "exactly one setter(3)");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames") == 1,
        "no extra count calls on a stable session");
    std::printf("PASS xefg_presenter: count_4x ceiling=5 configured=4 max_interpolations=5 setter=3 "
        "observed=4\n");
}

void count_live_switch_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-live", extDir, presenterExe, scratch, 22);
    session.start(4, true);
    session.await_initialized(1);
    session.publish(1, 4, 16'666'667);
    session.await_frames(2);
    session.controller->set_multiplier(6);
    expect(session.controller->live_settings().xefgRequestMultiplier == 6,
        "the live setter publishes the request into the session view");
    session.publish(5, 8, 16'666'667);
    session.await_frames(7);
    wait_for_log(session.logPath, "event=xefg_count requested=6 ceiling=5 configured=6", 1, 20000,
        "live switch reports configured=6", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(count_occurrences(log, "event=session_started backend=xefg") == 1, "no reopen on a live switch");
    expect(count_occurrences(log, "event=offer mode=4x") == 1 &&
        log.find("event=offer mode=6x") == std::string::npos, "one offer at the launch request");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=5 ceiling=5 result=0") == 1,
        "exactly one setter(5) for the live switch");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=3 ceiling=5 result=0") == 1,
        "the open-time setter(3) stays the only other call");
    expect(line_with(log, "event=xefg_initialized").find("buffer_count=8 latency=1 flag=waitable") !=
        std::string::npos, "the 4x session is already sized for the six-frame ceiling");
    expect(count_occurrences(calls, "xefg_init hwnd=") == 1,
        "the later 6x selection reuses the ceiling-sized proxy");
    std::printf("PASS xefg_presenter: count_live 4x -> 6x setter=5 once configured=6 no_reopen=1 "
        "buffer_count=8\n");
}

void count_ceiling_refusal_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-refusal", extDir, presenterExe, scratch, 23);
    session.env->set(L"OBS_NR_TEST_XESS_REPORT_MAX", L"3");
    session.start(4, true);
    session.await_initialized(1);
    session.publish(1, 4, 16'666'667);
    session.await_frames(2);
    session.controller->set_multiplier(6);
    session.publish(5, 6, 16'666'667);
    session.await_frames(6);
    wait_for_log(session.logPath, "event=xefg_setter_refused requested=6 count=5 ceiling=3 configured=4",
        1, 20000, "ceiling three refuses the 6x count", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    const auto refusal = line_with(log, "event=xefg_setter_refused requested=6");
    expect(refusal.find("result=-4 reason=invalid_argument") != std::string::npos,
        "the provider refused the count with INVALID_ARGUMENT");
    expect(log.find("event=xefg_count requested=6 ceiling=3 configured=6") == std::string::npos,
        "the refused request never reports configured=6");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=5 ceiling=3 result=-4") == 1,
        "the mock rejected the above-ceiling count");
    const auto observed = line_with(log, "event=xefg_observed");
    expect(observed.find("observed=4") != std::string::npos, "the session keeps running at 4x");
    std::printf("PASS xefg_presenter: count_refusal ceiling=3 request=6 setter=5 refused=-4 kept=4x\n");
}

void count_reopen_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession locked(L"count-locked", extDir, presenterExe, scratch, 24);
    locked.start(2, false);
    locked.await_initialized(1);
    locked.publish(1, 4, 16'666'667);
    locked.await_frames(2);
    locked.controller->set_multiplier(6);
    locked.publish(5, 4, 16'666'667);
    wait_for_log(locked.logPath, "event=xefg_count_reopen_required requested=6 ceiling=1 configured=2",
        1, 20000, "a stock ceiling asks for a reopen", locked.controller.get());
    locked.await_frames(4);
    locked.stop();
    const auto lockedLog = locked.log();
    expect(count_occurrences(lockedLog, "event=xefg_count requested=2 ceiling=1 configured=2") == 1,
        "the 2x session keeps ceiling=1 configured=2");
    expect(count_occurrences(lockedLog, "event=xefg_count_reopen_required") == 1,
        "exactly one reopen request is logged");
    expect(lockedLog.find("reason=stock_ceiling") != std::string::npos, "the reopen names its reason");
    expect(count_occurrences(locked.calls(), "xefg_set_num_interpolated_frames") == 0,
        "a stock ceiling never calls the setter");
    // The reopen is a new session, as the property sheet performs it.
    CountSession reopened(L"count-reopened", extDir, presenterExe, scratch, 25);
    reopened.start(6, true);
    reopened.await_initialized(1);
    reopened.publish(1, 6, 16'666'667);
    reopened.await_frames(3);
    wait_for_log(reopened.logPath, "event=xefg_count requested=6 ceiling=5 configured=6", 1, 20000,
        "the reopened session reports configured=6", reopened.controller.get());
    reopened.stop();
    expect(reopened.log().find("event=offer mode=6x") != std::string::npos,
        "the reopened session was launched with 6x");
    std::printf("PASS xefg_presenter: count_reopen locked=ceiling1/configured2 reopen_once=1 "
        "reopened=ceiling5/configured6\n");
}

void count_declined_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-declined", extDir, presenterExe, scratch, 26);
    session.env->set(L"OBS_NR_TEST_XESS_REPORT_MAX", L"3");
    session.start(6, true);
    session.await_initialized(1);
    session.publish(1, 8, 16'666'667);
    session.await_frames(4);
    wait_for_log(session.logPath, "event=xefg_observed observed=2 configured=2", 1, 20000,
        "the declined session presents stock two frames", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto count = line_with(log, "event=xefg_count requested=6");
    expect(count.find("ceiling=1 configured=2 reported_max=3") != std::string::npos,
        "a declined unlock keeps one interpolation");
    expect(count.find("reason=report_unchanged") != std::string::npos,
        "the refusal names the unchanged report");
    const auto unlock = line_with(log, "event=xefg_unlock");
    expect(unlock.find("applied=0") != std::string::npos && unlock.find("sites=0/5") != std::string::npos,
        "the declined unlock rolled every site back");
    expect(count_occurrences(session.calls(), "xefg_set_num_interpolated_frames") == 0,
        "no setter call without a measured ceiling");
    std::printf("PASS xefg_presenter: count_declined requested=6 ceiling=1 configured=2 observed=2 "
        "reason=report_unchanged\n");
}

void count_report_two_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-report2", extDir, presenterExe, scratch, 27);
    session.env->set(L"OBS_NR_TEST_XESS_REPORT_COUNT", L"2");
    session.start(6, true);
    session.await_initialized(1);
    session.publish(1, 8, 16'666'667);
    session.await_frames(4);
    wait_for_log(session.logPath, "event=xefg_observed observed=2 configured=6", 1, 20000,
        "a two-frame provider is reported as observed=2 at configured=6", session.controller.get());
    session.stop();
    expect(line_with(session.log(), "event=xefg_count requested=6").find("configured=6") !=
        std::string::npos, "the request is still reported as configured");
    std::printf("PASS xefg_presenter: count_report2 configured=6 observed=2 (provider stayed at two)\n");
}

void count_setter_failure_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-setter-fail", extDir, presenterExe, scratch, 28);
    session.env->set(L"OBS_NR_TEST_XESS_SETTER_FAIL", L"-1000");
    auto options = session.options(4, true);
    session.controller = std::make_unique<Controller>(options);
    auto offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid),
        "setter failure offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0,
        "setter failure handshake");
    wait_for_log(session.logPath, "event=xefg_setter_refused requested=4 count=3", 1, 20000,
        "the provider setter failure is logged", session.controller.get());
    wait_for([&] { return session.controller->exit_reason() == ExitReason::Fault; }, 10000,
        "setter failure faults the presenter");
    expect(session.controller->begin_async_fallback_relaunch(), "stock-2x recovery begins");
    RelaunchState state = RelaunchState::Idle;
    wait_for([&] {
        state = session.controller->poll_async_fallback_relaunch();
        return state == RelaunchState::Ready;
    }, 20000, "stock-2x recovery ready");
    expect(state == RelaunchState::Ready, "stock-2x recovery reached Ready");
    offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid),
        "stock-2x recovery offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0,
        "stock-2x recovery handshake");
    session.await_initialized(1);
    session.publish(1, 6, 16'666'667);
    wait_for_log(session.logPath, "event=xefg_recovery_observed observed=2 requested=2 configured=2",
        1, 20000, "recovery is announced only after an observed 2x", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(log.find("event=controller_xefg_stock_2x_relaunch requested=4 refusal=-1000") !=
        std::string::npos, "the controller relaunched the stock-2x recovery");
    const auto recovery = line_with(log, "event=xefg_count requested=2 ceiling=1 configured=2");
    expect(recovery.find("reason=stock_recovery recovery=1") != std::string::npos,
        "the recovery session initializes with one interpolation");
    expect(recovery.find("source=getter") != std::string::npos,
        "the recovery still reads the provider's own ceiling");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames") == 1,
        "the recovery never repeats the failed setter");
    expect(count_occurrences(log, "event=xefg_count_reopen_required") == 0,
        "the stock recovery needs no further reopen");
    std::printf("PASS xefg_presenter: count_setter_failure setter=-1000 relaunch=stock_2x once "
        "observed=2 no_second_setter=1\n");
}

void count_5x_cadence_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-5x", extDir, presenterExe, scratch, 29);
    session.start(5, true);
    session.await_initialized(1);
    session.publish(1, 12, 16'666'667, 9);
    session.await_frames(10);
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(line_with(log, "event=xefg_count requested=5").find("ceiling=5 configured=5") !=
        std::string::npos, "5x configures four generated frames");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames count=4 ceiling=5 result=0") == 1,
        "exactly one setter(4)");
    std::vector<std::string> frames;
    for (const auto& line : split_lines(log))
        if (line.find("event=xefg_frame ") != std::string::npos) frames.push_back(line);
    expect(frames.size() >= 8, "at least eight 5x originals presented");
    size_t cutIndex = frames.size();
    for (size_t index = 0; index < frames.size(); ++index) {
        if (frames[index].find(" shot_cut=1 ") == std::string::npos) continue;
        cutIndex = index;
        expect(frames[index].find(" reset=1 ") != std::string::npos, "the cut resets history");
    }
    expect(cutIndex < frames.size(), "the cut frame was presented");
    expect(cutIndex >= 3, "three paired originals precede the cut");
    for (size_t index = cutIndex - 3; index < cutIndex; ++index)
        expect(frames[index].find(" reset=0 ") != std::string::npos,
            "consecutive 5x originals keep reset=0 before the cut");
    for (size_t index = cutIndex + 1; index < frames.size(); ++index)
        expect(frames[index].find(" reset=0 ") != std::string::npos,
            "consecutive 5x originals keep reset=0 after the cut");
    expect(count_occurrences(log, "event=present_vfg_subframe") == 0,
        "XeFG presents no synthetic subframes");
    std::printf("PASS xefg_presenter: count_5x configured=5 setter=4 cut_reset=1 paired_reset=0 "
        "subframes=0\n");
}

void count_adaptive_6x_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"count-adaptive-6x", extDir, presenterExe, scratch, 30);
    session.start(6, true, true, 180);
    session.await_initialized(1);
    session.publish(1, 14, 33'333'333);
    session.await_frames(9);
    wait_for_log(session.logPath, "event=cadence_locked period_ns=33333333", 1, 20000,
        "30 fps content locks the 30 Hz cadence band", session.controller.get());
    session.stop();
    const auto log = session.log();
    expect(line_with(log, "event=xefg_count requested=6").find("configured=6") != std::string::npos,
        "the provider stays at the configured six frames");
    size_t zeroRuns = 0, best = 0;
    for (const auto& line : split_lines(log)) {
        if (line.find("event=xefg_frame ") == std::string::npos) continue;
        if (line.find(" reset=0 ") == std::string::npos) { zeroRuns = 0; continue; }
        best = std::max(best, ++zeroRuns);
    }
    expect(best >= 3, "adaptive 6x cadence admits consecutive pairs for the measured count");
    std::printf("PASS xefg_presenter: count_adaptive_6x input=30fps target=180 configured=6 "
        "cadence=33333333 paired_run=%zu\n", best);
}

void count_desc_retry_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    // A provider that refuses the waitable flag must still get the burst depth:
    // one retry without the flag, then a normal six-frame session.
    CountSession session(L"count-desc-retry", extDir, presenterExe, scratch, 31);
    session.env->set(L"OBS_NR_TEST_XESS_DESC_REJECT", L"flag");
    session.start(6, true);
    session.await_initialized(1);
    session.publish(1, 8, 16'666'667);
    session.await_frames(4);
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(count_occurrences(log, "event=xefg_desc_retry reason=flag_rejected") == 1,
        "the flagged descriptor is retried exactly once");
    expect(count_occurrences(calls, "xefg_init hwnd=") == 2,
        "one rejected descriptor and one retry, no more");
    expect(count_occurrences(calls, "xefg_init_rejected") == 1, "the flag rejection is recorded by the mock");
    expect(line_with(calls, "xefg_desc buffers=").find("buffers=8 flags=0x0") != std::string::npos,
        "the retry keeps the burst depth without the waitable flag");
    expect(line_with(log, "event=xefg_initialized").find("buffer_count=8 latency=0 flag=none") !=
        std::string::npos, "the retried session initializes without a latency cap");
    expect(log.find("latency=skipped flag=none reason=flag_rejected") != std::string::npos,
        "the retried session logs that the latency call was skipped");
    expect(line_with(log, "event=xefg_count requested=6").find("configured=6") != std::string::npos,
        "the retried session still configures six frames");
    std::printf("PASS xefg_presenter: desc_retry flag_rejected=1 init_calls=2 buffers=8 configured=6 "
        "latency=skipped\n");
}

void count_desc_stock_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    // Both extended descriptors refused: the stock three-buffer descriptor is
    // accepted, and the session continues as the stock-2x recovery.
    CountSession session(L"count-desc-stock", extDir, presenterExe, scratch, 32);
    session.env->set(L"OBS_NR_TEST_XESS_DESC_REJECT", L"extended");
    session.start(6, true);
    session.await_initialized(1);
    session.publish(1, 8, 16'666'667);
    session.await_frames(4);
    wait_for_log(session.logPath, "event=xefg_observed observed=2", 1, 20000,
        "the stock fallback presents two counted frames", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(count_occurrences(log, "event=xefg_desc_retry reason=flag_rejected") == 1,
        "the flagged descriptor is retried once before the stock fallback");
    const auto fallback = line_with(log, "event=xefg_desc_fallback requested=6");
    expect(fallback.find("buffers=3 flag=none") != std::string::npos &&
        fallback.find("reason=descriptor_rejected route=stock_2x") != std::string::npos,
        "both extended descriptors fall back to the stock three-buffer descriptor");
    expect(count_occurrences(calls, "xefg_init hwnd=") == 3,
        "two extended attempts and one accepted stock descriptor");
    expect(count_occurrences(calls, "xefg_init_rejected") == 2, "only the extended descriptors are rejected");
    expect(line_with(calls, "xefg_desc buffers=").find("buffers=3 flags=0x0") != std::string::npos,
        "the applied descriptor is the stock one");
    const auto initialized = line_with(log, "event=xefg_initialized");
    expect(initialized.find("max_interpolations=1 ") != std::string::npos &&
        initialized.find("max_interpolations=5") == std::string::npos &&
        initialized.find("buffer_count=3 latency=0 flag=none") != std::string::npos,
        "the fallback initializes as the stock two-frame session");
    const auto latency = line_with(log, "event=xefg_latency ");
    expect(latency.find("latency=skipped flag=none reason=descriptor_rejected") != std::string::npos &&
        latency.find("reason=flag_rejected") == std::string::npos,
        "the fallback latency line records descriptor rejection instead of flag rejection");
    const auto count = line_with(log, "event=xefg_count requested=2");
    expect(count.find("ceiling=1 configured=2") != std::string::npos &&
        count.find("reason=stock_recovery recovery=1") != std::string::npos,
        "the fallback routes through the stock-2x recovery with a named reason");
    expect(line_with(log, "event=xefg_unlock applied=0").find("reason=descriptor_rejected") !=
        std::string::npos, "the fallback rolled the unlock back");
    expect(log.find("event=xefg_recovery_observed observed=2 requested=2 configured=2") !=
        std::string::npos, "the recovery is announced only after an observed 2x");
    expect(count_occurrences(calls, "xefg_mock_ext burst frames=2") >= 4,
        "the provider emits two counted outputs for every input");
    expect(log.find("event=xefg_init_failed") == std::string::npos,
        "a rejected extended descriptor is not an init fault");
    std::printf("PASS xefg_presenter: desc_stock extended_refused=2 stock_init=1 configured=2 "
        "observed=2 reason=descriptor_rejected\n");
}

// Pacing is forced for every session whose configured count is above two. The
// fixture's own records prove the hooks were installed once, that every burst
// entered them, and how many outputs each input actually produced.
void count_pace_4x_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    const auto started = clock_ns();
    CountSession session(L"pace-4x", extDir, presenterExe, scratch, 40);
    session.start(4, true);
    session.await_initialized(1);
    session.publish(1, 6, 16'666'667);
    session.await_frames(3);
    wait_for_log(session.logPath, "event=xefg_observed observed=4", 1, 20000,
        "the provider observed four frames", session.controller.get());
    session.stop();
    const auto wallMs = static_cast<double>(clock_ns() - started) / 1e6;
    const auto log = session.log();
    const auto calls = session.calls();
    expect(count_occurrences(log, "event=xefg_ext ") == 1, "exactly one pacing summary");
    const auto ext = line_with(log, "event=xefg_ext ");
    expect(ext.find(" unlock=1 pace=1 ") != std::string::npos &&
        ext.find("family=fg78 sites=5/5 requested=4 configured=4 reported_max=5") != std::string::npos,
        "the healthy 4x installs the unlock and the three hooks");
    expect(ext.find("reason=") == std::string::npos, "no reason when both modules accept");
    const auto summaryAt = log.find("event=xefg_ext ");
    const auto firstPresent = log.find("event=xefg_frame ");
    expect(summaryAt != std::string::npos && firstPresent != std::string::npos && summaryAt < firstPresent,
        "the summary precedes the first present");
    const auto elapsed = field_of(ext, "elapsed_ms=");
    expect(!elapsed.empty() && std::stod(elapsed) < 50.0, "scan+install stays under 50 ms");
    const auto done = line_with(log, "event=xefg_pace_done");
    const auto scheduled = std::stoull(field_of(done, "scheduler_calls="));
    expect(scheduled > 0, "a nonzero paced-frame counter");
    expect(count_occurrences(calls, "xefg_mock_ext pace ") >= 3, "one fixture burst per input");
    size_t bursts = 0;
    for (const auto& line : split_lines(calls)) {
        if (line.find("xefg_mock_ext pace present_id=") == std::string::npos) continue;
        ++bursts;
        expect(line.find("hooks=3") != std::string::npos,
            "no install pass ran during presents: every burst saw exactly three hooks");
    }
    expect(bursts >= 3, "the fixture counted every burst");
    expect(last_observed(log) == 4 && burst_agrees(calls, log),
        "the fixture counts four outputs per input independently");
    std::printf("PASS xefg_presenter: pace_4x unlock=1 pace=1 elapsed_ms=%s paced_frames=%llu "
        "outputs_per_input=4 wall_ms=%.0f\n",
        elapsed.c_str(), static_cast<unsigned long long>(scheduled), wallMs);
}

void count_pace_off_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"pace-off", extDir, presenterExe, scratch, 41);
    session.start(4, true, false, 0, false);
    session.await_initialized(1);
    session.publish(1, 5, 16'666'667);
    session.await_frames(2);
    wait_for_log(session.logPath, "event=xefg_observed observed=2", 1, 20000,
        "the pacing-off session presents two frames", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    const auto ext = line_with(log, "event=xefg_ext ");
    expect(ext.find("unlock=0 pace=0") != std::string::npos &&
        ext.find("family=stock sites=0/5 requested=4 configured=2 reported_max=3") != std::string::npos &&
        ext.find("reason=pacing_off") != std::string::npos,
        "an unlock-on request above two with pacing off runs the stock double");
    expect(line_with(calls, "xefg_desc buffers=").find("buffers=3 flags=0x0") != std::string::npos,
        "the stock three-buffer descriptor is applied");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames") == 0, "no count setter");
    expect(log.find("event=xefg_unlock") == std::string::npos, "the unlock is never staged");
    expect(log.find("latency=skipped flag=none reason=stock_2x") != std::string::npos,
        "no latency cap is applied");
    expect(calls.find("xefg_mock_ext pace ") != std::string::npos &&
        calls.find("hooks=0") != std::string::npos, "the fixture bursts run with no detour");
    expect(last_observed(log) == 2, "the capping session presents two frames");
    std::printf("PASS xefg_presenter: pace_off requested=4 configured=2 reason=pacing_off "
        "buffers=3 setters=0 hooks=0\n");
}

void count_pace_unavailable_child(const fs::path& extDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession session(L"pace-unavailable", extDir, presenterExe, scratch, 42);
    session.env->set(L"OBS_NR_TEST_XEFG_PACE_CORRUPT", L"1");
    session.start(4, true);
    session.await_initialized(1);
    session.publish(1, 5, 16'666'667);
    session.await_frames(2);
    wait_for_log(session.logPath, "event=xefg_observed observed=2 configured=2", 1, 20000,
        "the fallback presents the stock double", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    expect(count_occurrences(log, "event=xefg_ext ") == 1, "exactly one pacing summary");
    const auto ext = line_with(log, "event=xefg_ext ");
    expect(ext.find("unlock=0 pace=0") != std::string::npos &&
        ext.find("requested=4 configured=2 reported_max=3") != std::string::npos &&
        ext.find("reason=pacing_unavailable") != std::string::npos &&
        ext.find("detail=thunk_mismatch") != std::string::npos,
        "a refused install names its reason and the module's own detail");
    expect(count_occurrences(log,
        "event=xefg_pace_retry requested=4 detail=thunk_mismatch route=stock_2x") == 1,
        "the burst session is relaunched on the stock descriptor once");
    expect(count_occurrences(log, "event=xefg_init_failed") == 0, "the retry is not an init fault");
    expect(log.find("event=xefg_count requested=4 ceiling=1 configured=2 reported_max=3") !=
        std::string::npos && log.find("reason=pacing_unavailable recovery=0") != std::string::npos,
        "the count line reports the capped configuration");
    expect(count_occurrences(calls, "xefg_init hwnd=") == 2, "burst then stock init");
    expect(line_with(calls, "xefg_init hwnd=").find("buffers=8 flags=0x40") != std::string::npos,
        "the burst descriptor came first");
    expect(calls.rfind("xefg_desc buffers=3 flags=0x0") != std::string::npos,
        "the presenting proxy is the stock three-buffer one");
    const auto firstCreate = calls.find("xefg_create_context");
    const auto firstDestroy = calls.find("xefg_destroy");
    const auto secondCreate = firstCreate == std::string::npos ? std::string::npos :
        calls.find("xefg_create_context", firstCreate + 1);
    expect(firstDestroy != std::string::npos && secondCreate != std::string::npos &&
        firstDestroy < secondCreate, "the burst context is torn down before the stock relaunch");
    expect(count_occurrences(calls, "xefg_set_num_interpolated_frames") == 0, "no count setter at two");
    expect(calls.find("hooks=0") != std::string::npos, "the first present runs without a detour");
    expect(last_observed(log) == 2, "observed=2 on the stock descriptor");
    std::printf("PASS xefg_presenter: pace_unavailable requested=4 configured=2 observed=2 "
        "reason=pacing_unavailable detail=thunk_mismatch relaunch=1\n");
}

// A live count change that crosses the two-output boundary reopens the presenter
// instead of toggling hooks: 4x -> 2x and 2x -> 6x each ask for a relaunch, and
// the fresh 6x session owns its hooks before its first present.
void count_pace_boundary_child(const fs::path& extDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession four(L"pace-boundary-4x", extDir, presenterExe, scratch, 43);
    four.start(4, true);
    four.await_initialized(1);
    four.publish(1, 5, 16'666'667);
    four.await_frames(2);
    four.controller->set_multiplier(2);
    four.publish(5, 3, 16'666'667);
    wait_for_log(four.logPath, "event=xefg_count_reopen_required requested=2", 1, 20000,
        "the down-crossing asks for a reopen", four.controller.get());
    four.stop();
    const auto fourLog = four.log();
    const auto fourCalls = four.calls();
    expect(line_with(fourLog, "event=xefg_count_reopen_required requested=2").find(
        "reason=pacing_boundary") != std::string::npos, "the down-crossing names the pacing boundary");
    expect(count_occurrences(fourCalls, "xefg_set_num_interpolated_frames count=1") == 0,
        "the hooks are never toggled down to two in place");
    expect(line_with(fourCalls, "xefg_desc buffers=").find("buffers=8 flags=0x40") != std::string::npos,
        "the 4x session presents on the eight-buffer burst descriptor");
    expect(line_with(fourLog, "event=xefg_initialized").find("latency=1 flag=waitable") !=
        std::string::npos, "the 4x session keeps one frame in flight");

    CountSession two(L"pace-boundary-2x", extDir, presenterExe, scratch, 44);
    two.start(2, false);
    two.await_initialized(1);
    two.publish(1, 5, 16'666'667);
    two.await_frames(2);
    two.controller->set_multiplier(6);
    two.publish(6, 3, 16'666'667);
    wait_for_log(two.logPath, "event=xefg_count_reopen_required requested=6", 1, 20000,
        "the up-crossing asks for a reopen", two.controller.get());
    two.stop();
    const auto twoLog = two.log();
    const auto twoCalls = two.calls();
    expect(line_with(twoLog, "event=xefg_ext ").find("pace=0") != std::string::npos,
        "the two-output session owns no hooks");
    size_t bursts = 0;
    for (const auto& line : split_lines(twoCalls)) {
        if (line.find("xefg_mock_ext pace present_id=") == std::string::npos) continue;
        ++bursts;
        expect(line.find("hooks=0") != std::string::npos, "every 2x burst ran without a detour");
    }
    expect(bursts >= 1, "the 2x fixture bursted");
    expect(line_with(twoCalls, "xefg_desc buffers=").find("buffers=3 flags=0x0") != std::string::npos,
        "the 2x session presents on the stock three-buffer descriptor");
    expect(line_with(twoLog, "event=xefg_initialized").find("latency=0 flag=none") !=
        std::string::npos, "the 2x session applies no latency cap");
    expect(count_occurrences(twoCalls, "xefg_set_num_interpolated_frames") == 0,
        "the 2x session never calls the setter");

    CountSession six(L"pace-boundary-6x", extDir, presenterExe, scratch, 45);
    six.start(6, true);
    six.await_initialized(1);
    six.publish(1, 6, 16'666'667);
    six.await_frames(3);
    six.stop();
    const auto sixLog = six.log();
    const auto sixCalls = six.calls();
    const auto summaryAt = sixLog.find("event=xefg_ext ");
    const auto firstPresent = sixLog.find("event=xefg_frame ");
    expect(summaryAt != std::string::npos && firstPresent != std::string::npos && summaryAt < firstPresent &&
        line_with(sixLog, "event=xefg_ext ").find("pace=1") != std::string::npos,
        "pacing is active before the first 6x present");
    expect(line_with(sixCalls, "xefg_desc buffers=").find("buffers=8 flags=0x40") != std::string::npos,
        "the 6x session is sized to the same burst descriptor");
    expect(sixCalls.find("hooks=3") != std::string::npos, "the 6x bursts enter the detours");
    std::printf("PASS xefg_presenter: pace_boundary 4x->2x reopen=pacing_boundary 2x->6x reopen=1 "
        "descriptors=8/7,3/0,8/7 hooks_at_two=0\n");
}

// The fixture counts its own outputs: two per input agrees with observed=2, one
// per input while the provider still reports two does not.
void count_output_guard_child(const fs::path& extDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    {
        CountSession misleading(L"count-output-guard", extDir, presenterExe, scratch, 46);
        misleading.env->set(L"OBS_NR_TEST_XESS_BURST_OUTPUTS", L"1");
        misleading.env->set(L"OBS_NR_TEST_XESS_REPORT_COUNT", L"2");
        misleading.start(2, false);
        misleading.await_initialized(1);
        misleading.publish(1, 5, 16'666'667);
        misleading.await_frames(2);
        wait_for_log(misleading.logPath, "event=xefg_observed observed=2", 1, 20000,
            "the misleading provider still reports two frames", misleading.controller.get());
        misleading.stop();
        const auto calls = misleading.calls();
        const auto log = misleading.log();
        const auto counts = fixture_outputs(calls);
        expect(!counts.empty(), "the fixture counted its output frames");
        for (const auto& entry : counts) expect(entry.second == 1, "one output per input was emitted");
        expect(last_observed(log) == 2, "the provider's own line still says observed=2");
        expect(!burst_agrees(calls, log), "the independent count rejects the misleading report");
    }

    CountSession healthy(L"count-output-healthy", extDir, presenterExe, scratch, 47);
    healthy.start(2, false);
    healthy.await_initialized(1);
    healthy.publish(1, 5, 16'666'667);
    healthy.await_frames(2);
    wait_for_log(healthy.logPath, "event=xefg_observed observed=2", 1, 20000,
        "the honest provider reports two frames", healthy.controller.get());
    healthy.stop();
    expect(burst_agrees(healthy.calls(), healthy.log()), "two outputs per input matches observed=2");
    std::printf("PASS xefg_presenter: output_guard one_output/observed2=rejected "
        "two_outputs/observed2=accepted\n");
}

// The fixture exposes its synthetic provider image so this test can force a
// second install pass on an already-hooked slot. The failure is the byte
// precondition, not the clock, and it stays far under the open budget.
void pace_fixture_probe(const fs::path& extDir)
{
    HMODULE module = LoadLibraryW((extDir / L"libxess_fg.dll").c_str());
    expect(module != nullptr, "the extended fixture loads");
    struct Unload {
        HMODULE module;
        ~Unload() { if (module) FreeLibrary(module); }
    } unload{module};
    const auto provider = reinterpret_cast<void* (*)()>(GetProcAddress(module, "xefgMockPaceImage"));
    expect(provider != nullptr, "the fixture exposes its synthetic provider image");
    void* base = provider();
    expect(base != nullptr, "the synthetic image is mapped");
    void* native{};
    const auto firstAt = clock_ns();
    const auto first = hook_thunk(base, pace_present.rva, pace_present.expected,
        reinterpret_cast<void*>(&PaceDetours::present), &native);
    const auto firstNs = clock_ns() - firstAt;
    expect(first == "ok" && native != nullptr, "the first install pass writes the thunk");
    const auto secondAt = clock_ns();
    const auto second = hook_thunk(base, pace_present.rva, pace_present.expected,
        reinterpret_cast<void*>(&PaceDetours::present), &native);
    const auto secondNs = clock_ns() - secondAt;
    expect(second == "thunk_mismatch", "a forced second pass fails on the byte precondition");
    expect(firstNs < 50'000'000 && secondNs < 50'000'000, "both passes stay under 50 ms");
    Bytes installed(16, 0xcc);
    installed[0] = 0xff;
    installed[1] = 0x25;
    std::fill(installed.begin() + 2, installed.begin() + 6, uint8_t{0});
    void* detour = reinterpret_cast<void*>(&PaceDetours::present);
    std::memcpy(installed.data() + 6, &detour, sizeof detour);
    Transaction restore;
    expect(restore.stage(static_cast<uint8_t*>(base) + pace_present.rva, installed,
               Bytes(pace_present.expected.begin(), pace_present.expected.end())) && restore.commit(),
        "the probe restores the slot");
    std::printf("PASS xefg_presenter: pace_install_once first_ms=%.2f second_fail_ms=%.2f "
        "second=%.*s\n", static_cast<double>(firstNs) / 1e6, static_cast<double>(secondNs) / 1e6,
        static_cast<int>(second.size()), second.data());
}

void launch_argument_contract(const fs::path& presenterExe, const fs::path& scratch)
{
    // A real mapping makes the parse observable: with an accepted argument the
    // presenter reaches session validation and writes unsupported_session_version;
    // a rejected argument exits 2 before it opens the log.
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(Session)), nullptr);
    expect(mapping != nullptr, "argument mapping");
    void* view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Session));
    expect(view != nullptr, "argument mapping view");
    std::memset(view, 0, sizeof(Session));
    UnmapViewOfFile(view);
    const auto run = [&](const std::wstring& mode, const fs::path& logPath) {
        std::error_code ignored;
        fs::remove(logPath, ignored);
        const auto args = L"1 " + std::to_wstring(reinterpret_cast<uintptr_t>(mapping)) + L" \"" +
            scratch.wstring() + L"\" \"" + logPath.wstring() + L"\" " + mode;
        std::wstring command = L"\"" + presenterExe.wstring() + L"\" " + args;
        std::vector<wchar_t> buffer(command.begin(), command.end());
        buffer.push_back(L'\0');
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        expect(CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process), "spawn presenter argument probe");
        WaitForSingleObject(process.hProcess, 10000);
        DWORD code = 1;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return code;
    };
    const auto accepted = run(L"6x", scratch / L"arg-6x.log");
    const auto acceptedLog = read_text(scratch / L"arg-6x.log");
    expect(accepted == 2 && acceptedLog.find("unsupported_session_version") != std::string::npos,
        "6x parses and reaches session validation");
    const auto refused = run(L"7x", scratch / L"arg-7x.log");
    expect(refused == 2 && !fs::exists(scratch / L"arg-7x.log"), "7x exits 2 before any session");
    CloseHandle(mapping);
    std::printf("PASS xefg_presenter: launch_args 6x=parsed(reaches_validation) 7x=exit2_no_session\n");
}

void dedup_reused_presents_original_child(const fs::path& extDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession session(L"dedup-reused", extDir, presenterExe, scratch, 48);
    session.start(4, true);
    session.await_initialized(1);
    const auto start = clock_ns();
    constexpr uint64_t intervalNs = 16'666'667;
    // Odd frames simulate NR dedup reuse (NrOwned + DedupReused); even frames are
    // Valid. Before the fix, 100% of frames were dropped before Present (presents=0).
    for (uint64_t frame = 1; frame <= 8; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        const auto prov = (frame % 2 == 1) ? ipc::FlowProvenance::DedupReused : ipc::FlowProvenance::Valid;
        session.fixture->publish(frame, tick, false, intervalNs, prov);
    }
    session.await_frames(6);
    // Followed by consecutive Valid frames: shared MV interpolation resumes cleanly.
    for (uint64_t frame = 9; frame <= 12; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        session.fixture->publish(frame, tick, false, intervalNs, ipc::FlowProvenance::Valid);
    }
    session.await_frames(10);
    session.stop();
    const auto log = session.log();
    expect(count_occurrences(log, "event=xefg_frame ") >= 10,
        "originals present even when NR dedup reuse interleaves every pair");
    expect(log.find("shared_mv=0 ") != std::string::npos && log.find("reset=1 ") != std::string::npos,
        "unavailable pairs present original frames with reset history");
    expect(log.find("shared_mv=1 ") != std::string::npos && log.find("reset=0 ") != std::string::npos,
        "consecutive Valid frames resume shared MV without reset");
    const auto teardown = line_with(log, "event=xefg_teardown");
    const auto presents = std::stoull(field_of(teardown, "presents="));
    expect(presents >= 10, "non-zero presents reported on teardown");
    std::printf("PASS xefg_presenter: dedup_reused_presents_original presents=%llu\n",
        static_cast<unsigned long long>(presents));
}

void dedup_reused_bridged_4x_child(const fs::path& extDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession session(L"dedup-bridged-4x", extDir, presenterExe, scratch, 49);
    auto opts = session.options(4, true);
    opts.dedupMode = static_cast<uint32_t>(DedupMode::Auto);
    session.controller = std::make_unique<Controller>(opts);
    auto offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid),
        "bridged dedup offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0,
        "bridged dedup handshake");
    session.await_initialized(1);
    const auto start = clock_ns();
    constexpr uint64_t intervalNs = 16'666'667;
    // Odd frames (1,3,5,7,9,11) are Valid unique frames; even frames (2,4,6,8,10,12)
    // simulate NR DedupReused (even with downstream SR jitter changing pixels).
    for (uint64_t frame = 1; frame <= 12; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        const auto prov = (frame % 2 == 1) ? ipc::FlowProvenance::Valid : ipc::FlowProvenance::DedupReused;
        session.fixture->publish(frame, tick, false, intervalNs, prov);
    }
    session.await_frames(6);
    wait_for_log(session.logPath, "event=xefg_observed observed=4", 1, 20000,
        "30fps DedupMode::Auto bridges across NR DedupReused to emit 4x XeFG",
        session.controller.get());
    session.stop();
    const auto log = session.log();
    expect(count_occurrences(log, "event=xefg_frame ") == 6,
        "all 6 DedupReused frames were deduplicated without presenting resets");
    expect(count_occurrences(log, "shared_mv=1 ") >= 5 && count_occurrences(log, "reset=0 ") >= 5,
        "unique frames after frame 1 all use bridged shared MV without reset");
    expect(last_observed(log) == 4, "bridged 30fps+DedupReused stream sustains 4x XeFG");
    std::printf("PASS xefg_presenter: dedup_reused_bridged_4x unique_presented=6 observed=4\n");
}

void held_then_dedup_child(const fs::path& extDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"held-then-dedup", extDir, presenterExe, scratch, 55);
    session.env->set(L"OBS_NR_VFG_TRACE", L"1");
    auto options = session.options(4, true);
    options.dedupMode = static_cast<uint32_t>(DedupMode::Auto);
    session.controller = std::make_unique<Controller>(options);
    auto offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid), "held-dedup offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0,
        "held-dedup handshake");
    session.await_initialized(1);
    const auto start = clock_ns();
    constexpr uint64_t intervalNs = 33'333'333;
    for (uint64_t frame = 1; frame <= 11; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        const auto provenance = frame == 5 || frame == 8 ? ipc::FlowProvenance::HeldPrevious :
            frame == 6 || frame == 9 ? ipc::FlowProvenance::DedupReused : ipc::FlowProvenance::Valid;
        expect(session.fixture->publish(frame, tick, false, intervalNs, provenance, 0, frame == 6 ? 5 : frame) ==
            ipc::Status::Ok, "held-dedup input published");
    }
    session.await_frames(9);
    session.stop();
    std::map<uint64_t, std::string> presents;
    std::string proxyFrame;
    for (const auto& line : split_lines(session.log())) {
        if (line.starts_with("event=xefg_frame ")) proxyFrame = line;
        else if (line.starts_with("event=present_original ")) {
            expect(!proxyFrame.empty(), "provider frame precedes original trace");
            presents.emplace(std::stoull(field_of(line, " b=")), std::exchange(proxyFrame, {}));
        }
    }
    expect(!presents.contains(6) && !presents.contains(9), "NR dedup inputs do not replace the presented anchor");
    const auto calls = session.calls();
    const auto check = [&](uint64_t frame, bool reset) {
        expect(presents.contains(frame), "held/recovery original reached the provider");
        const auto& line = presents.at(frame);
        const auto id = field_of(line, " present_id=");
        expect(field_of(line, " shared_mv=") == (reset ? "0" : "1"), "held-dedup shared guide decision");
        expect(calls.find("xefg_tag_constants present_id=" + id + (reset ? " reset=1 " : " reset=0 ")) !=
            std::string::npos, "mock provider received held-dedup reset decision");
    };
    check(5, true);  // Never use unavailable motion.
    check(7, false); // The skipped repeat matched the held original.
    check(8, true);
    check(10, true); // Distinct pixels on the skipped repeat: retain the reset.
    check(11, false);
    std::puts("PASS xefg_presenter: held_then_dedup matching_recovery=7 unmatched_reset=10 shared_recovery=11");
}

void menu_hold_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"menu-hold", runtimeDir, presenterExe, scratch, 50);
    session.env->set(L"OBS_NR_VFG_TRACE", L"1");
    constexpr uint64_t intervalNs = 16'666'667;
    constexpr uint64_t lastMoving = 16, resume = 41, end = resume + 9;
    auto opts = session.options(2, false);
    opts.dedupMode = static_cast<uint32_t>(DedupMode::Auto);
    opts.transportIntervalNs = intervalNs;
    opts.hideFromCapture = 1;
    opts.fpsOverlay = 0;
    session.controller = std::make_unique<Controller>(opts);
    const auto offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid), "XeFG menu hold offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0 &&
        session.fixture->producer->status() == ipc::Status::Ok, "XeFG menu hold handshake");
    session.await_initialized(1);
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= end; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        // Keep the same pixels, but keep transport and shared-flow keys contiguous.
        const auto picture = frame < resume ? (std::min)(frame, lastMoving) : frame - (resume - lastMoving - 1);
        expect(session.fixture->publish(frame, tick, false, intervalNs, ipc::FlowProvenance::Valid, 0, picture) ==
            ipc::Status::Ok, "XeFG menu hold fixture must not lose a transport tick");
    }
    Sleep(300);
    session.stop();
    const auto log = session.log();
    const auto calls = session.calls();
    std::map<uint64_t, std::string> presents;
    std::map<uint64_t, unsigned> repeats;
    std::string proxyFrame;
    for (const auto& line : split_lines(log)) {
        if (line.starts_with("event=repeat_input ")) {
            ++repeats[std::stoull(field_of(line, " b="))];
        } else if (line.starts_with("event=xefg_frame ")) {
            expect(proxyFrame.empty(), "each successful XeFG proxy Present must map to one input");
            proxyFrame = line;
        } else if (line.starts_with("event=present_original ") || line.starts_with("event=present_repeat_original ")) {
            expect(!proxyFrame.empty(), "XeFG input present must follow a successful proxy Present");
            const auto serial = std::stoull(field_of(line, " b="));
            expect(presents.emplace(serial, std::exchange(proxyFrame, {})).second, "duplicate XeFG present for input");
        }
    }
    expect(proxyFrame.empty(), "unexpected unmapped XeFG proxy Present");
    for (uint64_t frame = lastMoving + 1; frame < resume; ++frame) {
        const bool due = (frame - lastMoving) * intervalNs >= 120'000'000;
        expect(repeats[frame] == 1, "each identical XeFG menu input must reach dedup");
        expect(presents.contains(frame) == due, "XeFG must present each held input once from 120ms, never sooner");
        if (due) expect(field_of(presents.at(frame), " repeat=") == "1", "held XeFG proxy Present must be a repeat");
        if (due) expect(field_of(presents.at(frame), " reset=") == "0",
            "a held XeFG proxy Present must not reset history");
    }
    const auto check_reset = [&](uint64_t serial, bool reset) {
        expect(presents.contains(serial), "XeFG must present the first and second changed inputs after the hold");
        const auto& line = presents.at(serial);
        expect(field_of(line, " repeat=") == "0" && field_of(line, " reset=") == (reset ? "1" : "0"),
            "XeFG must reset on the first changed frame and resume normal interpolation on the next");
        expect(field_of(line, " discontinuity=") == (reset ? "1" : "0"), "XeFG must break history only on the first change");
        if (!reset) expect(field_of(line, " shared_mv=") == "1", "XeFG interpolation must resume with shared motion");
        const auto id = field_of(line, " present_id=");
        expect(calls.find("xefg_tag_constants present_id=" + id + (reset ? " reset=1 " : " reset=0 ")) != std::string::npos,
            "mock provider must receive the expected resetHistory flag");
    };
    check_reset(resume, true);
    check_reset(resume + 1, false);
    std::printf("PASS xefg_presenter: menu hold proxy presents and immediate interpolation recovery\n");
}

void menu_passthrough_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    // Real usage (2026-12-09 log): a static menu re-presents every input, and
    // every one of those repeats used to reach the provider as resetHistory=1.
    // The installed runtime answered RESULT_WARNING_TOO_FEW_FRAMES with a single
    // frame (observed=1, result=3) and blocked Present for the whole burst: the
    // menu dropped to 1x/15 fps. The reset-stall fixture models that answer, so
    // a repeat that asks for a reset cannot pass this test.
    CountSession session(L"menu-passthrough", extended_runtime(runtimeDir), presenterExe, scratch, 51);
    session.env->set(L"OBS_NR_VFG_TRACE", L"1");
    session.env->set(L"OBS_NR_TEST_XESS_RESET_STALLS", L"1");
    constexpr uint64_t intervalNs = 16'666'667;
    constexpr uint64_t moving = 8, end = 80;
    auto opts = session.options(4, true);
    opts.dedupMode = static_cast<uint32_t>(DedupMode::Auto);
    opts.transportIntervalNs = intervalNs;
    opts.hideFromCapture = 1;
    opts.fpsOverlay = 0;
    session.controller = std::make_unique<Controller>(opts);
    const auto offer = session.fixture->producer->connect(session.controller->peer());
    expect(session.controller->offer(offer, session.fixture->shape, session.fixture->luid),
        "XeFG menu passthrough offer");
    expect(WaitForSingleObject(session.fixture->producer->control_event(), 10000) == WAIT_OBJECT_0 &&
        session.fixture->producer->status() == ipc::Status::Ok, "XeFG menu passthrough handshake");
    session.await_initialized(1);
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= end; ++frame) {
        const auto tick = start + frame * intervalNs;
        while (clock_ns() < tick) Sleep(1);
        // Identical pixels after the move, contiguous transport and flow keys.
        const auto picture = (std::min)(frame, moving);
        expect(session.fixture->publish(frame, tick, false, intervalNs, ipc::FlowProvenance::Valid, 0,
            picture) == ipc::Status::Ok, "XeFG menu passthrough fixture must not lose a transport tick");
    }
    Sleep(300);
    session.stop();
    const auto log = session.log();
    unsigned repeats = 0, repeatedResets = 0;
    for (const auto& line : split_lines(log)) {
        if (!line.starts_with("event=xefg_frame ") || field_of(line, " repeat=") != "1") continue;
        ++repeats;
        if (field_of(line, " reset=") != "0") ++repeatedResets;
        expect(field_of(line, " shared_mv=") == "0", "a repeat held exactly the neutral guide");
    }
    expect(repeats >= 20, "the 1.3 s hold must reach the provider as one-present-per-input");
    expect(repeatedResets == 0, "XeFG history must survive a held menu frame");
    expect(last_observed(log) == 4, "a held menu keeps the 4x count instead of collapsing to 1x");
    std::printf("PASS xefg_presenter: menu_passthrough repeats=%u repeated_resets=%u observed=%u\n",
        repeats, repeatedResets, last_observed(log));
}

void default_log_child(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    CountSession session(L"default-log", runtimeDir, presenterExe, scratch, 79, false);
    session.start(2, false);
    session.await_initialized(1);
    session.publish(1, 24, 33'333'333);
    wait_for_log(session.callPath, "xefg_tag_constants ", 12, 10000,
        "mock saw a burst of originals", session.controller.get());
    session.stop();
    const auto log = session.log();
    const auto detailed = count_occurrences(log, "event=xefg_frame ");
    const auto summaries = count_occurrences(log, "event=xefg_frame_summary ");
    size_t accounted = 0;
    for (const auto& line : split_lines(log))
        if (line.starts_with("event=xefg_frame_summary ")) accounted += std::stoul(field_of(line, " frames="));
    const auto presents = std::stoul(field_of(line_with(log, "event=xefg_teardown "), " presents="));
    std::printf("default_log bytes=%zu details=%zu summaries=%zu accounted=%zu presents=%lu\n",
        log.size(), detailed, summaries, accounted, presents);
    expect(presents >= 12 && accounted == presents, "summary accounts for each successful original");
    expect(log.size() < 3000 && detailed == 0 &&
        log.find("event=xefg_observed ") == std::string::npos &&
        log.find("event=xefg_present_status ") == std::string::npos,
        "default log stays within the burst diagnostic budget without high-frequency detail");
}

void unlocked_cadence_history_child(const fs::path& runtimeDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession session(L"unlocked-cadence-history", runtimeDir, presenterExe, scratch, 80);
    session.start(2, false);
    session.await_initialized(1);
    constexpr uint64_t period = 29'000'000; // Outside every fixed cadence band.
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= 8; ++frame) {
        session.fixture->publish(frame, start + frame * period, frame == 5, period);
        session.await_frames(static_cast<size_t>(frame));
    }
    session.stop();
    const auto log = session.log();
    expect(log.find("event=cadence_locked ") == std::string::npos &&
        log.find("event=pair_admitted ") == std::string::npos,
        "the out-of-band stream runs without local cadence tickets");
    bool correct = true;
    const auto calls = session.calls();
    for (unsigned id = 1; id <= 8; ++id) {
        const auto key = "xefg_tag_constants present_id=" + std::to_string(id) + " ";
        const auto line = line_with(calls, key.c_str());
        const auto reset = field_of(line, " reset=");
        std::printf("unlocked_cadence present_id=%u reset=%s\n", id, reset.c_str());
        if (id != 2) correct = correct && reset == ((id == 1 || id == 5) ? "1" : "0");
    }
    expect(correct, "XeFG keeps history with valid motion when cadence is unlocked, except on a shot cut");
}

void missed_cutoff_history_child(const fs::path& runtimeDir, const fs::path& presenterExe,
    const fs::path& scratch)
{
    CountSession session(L"missed-cutoff-history", runtimeDir, presenterExe, scratch, 81);
    session.start(2, false);
    session.await_initialized(1);
    constexpr uint64_t period = 33'333'333;
    const auto start = clock_ns();
    for (uint64_t frame = 1; frame <= 5; ++frame) {
        // Frame five locks 30 Hz. Its arrival is after the synthetic cutoff
        // (~20 ms), but still before the original's 38 ms drop deadline.
        session.fixture->publish(frame, start + frame * period, false, period,
            ipc::FlowProvenance::Valid, frame == 5 ? 24'000'000 : 0);
        session.await_frames(static_cast<size_t>(frame));
    }
    session.stop();
    const auto log = session.log();
    const auto late = line_with(log, "event=drop_vfg_pair_late ");
    expect(field_of(late, " b=") == "5", "frame five missed the local synthetic cutoff");
    const auto constants = line_with(session.calls(), "xefg_tag_constants present_id=5 ");
    expect(field_of(constants, " reset=") == "0",
        "local cutoff miss does not reset the provider's successfully presented predecessor");
    std::printf("missed_cutoff input=5 original=5 reset=0\n");
}

void run_all(const fs::path& runtimeDir, const fs::path& presenterExe, const fs::path& scratch)
{
    expect(fs::exists(runtimeDir / L"libxess_fg.dll") && fs::exists(runtimeDir / L"libxell.dll"),
        "mock runtime fixtures exist");
    expect(fs::exists(presenterExe), "mock presenter exists");
    const auto extDir = extended_runtime(runtimeDir);
    constants_contract();
    depth_contract(runtimeDir, scratch);
    loader_contract(runtimeDir, scratch);
    real_runtime_probe(scratch);
    presenter_lifecycle(runtimeDir, scratch);
    unlock_guard_reachability(extDir, scratch);
    forced_low_latency(runtimeDir, scratch);
    sleep_refusal_fallback(runtimeDir, scratch);
    happy_child(runtimeDir, presenterExe, scratch);
    watchdog_child(runtimeDir, presenterExe, scratch);
    refusal_child(runtimeDir, presenterExe, scratch, false);
    refusal_child(runtimeDir, presenterExe, scratch, true);
    launch_argument_contract(presenterExe, scratch);
    count_6x_child(extDir, presenterExe, scratch);
    count_4x_child(extDir, presenterExe, scratch);
    count_live_switch_child(extDir, presenterExe, scratch);
    count_ceiling_refusal_child(extDir, presenterExe, scratch);
    count_reopen_child(extDir, presenterExe, scratch);
    count_declined_child(extDir, presenterExe, scratch);
    count_report_two_child(extDir, presenterExe, scratch);
    count_setter_failure_child(extDir, presenterExe, scratch);
    count_5x_cadence_child(extDir, presenterExe, scratch);
    count_adaptive_6x_child(extDir, presenterExe, scratch);
    count_desc_retry_child(extDir, presenterExe, scratch);
    count_desc_stock_child(extDir, presenterExe, scratch);
    count_pace_4x_child(extDir, presenterExe, scratch);
    count_pace_off_child(extDir, presenterExe, scratch);
    count_pace_unavailable_child(extDir, presenterExe, scratch);
    count_pace_boundary_child(extDir, presenterExe, scratch);
    count_output_guard_child(extDir, presenterExe, scratch);
    dedup_reused_presents_original_child(extDir, presenterExe, scratch);
    dedup_reused_bridged_4x_child(extDir, presenterExe, scratch);
    held_then_dedup_child(extDir, presenterExe, scratch);
    default_log_child(runtimeDir, presenterExe, scratch);
    unlocked_cadence_history_child(runtimeDir, presenterExe, scratch);
    missed_cutoff_history_child(runtimeDir, presenterExe, scratch);
    pace_fixture_probe(extDir);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "usage: xefg_presenter_tests <mock-runtime-dir> <mock-presenter-exe>\n");
        return 2;
    }
    const fs::path runtimeDir = fs::absolute(argv[1]);
    const fs::path presenterExe = fs::absolute(argv[2]);
    const auto scratch = fs::temp_directory_path() /
        ("xefg-presenter-tests-" + std::to_string(GetCurrentProcessId()));
    std::error_code error;
    fs::create_directories(scratch, error);
    if (error) {
        std::fprintf(stderr, "FAIL xefg_presenter: scratch directory: %s\n", error.message().c_str());
        return 1;
    }
    const auto finalize = [&] {
        wchar_t keep[8]{};
        if (GetEnvironmentVariableW(L"OBS_NR_TEST_KEEP_SCRATCH", keep, ARRAYSIZE(keep)) == 1 &&
            keep[0] == L'1') {
            std::printf("INFO xefg_presenter: scratch=%s\n", scratch.string().c_str());
            return;
        }
        std::error_code ignored;
        fs::remove_all(scratch, ignored);
    };
    if (argc >= 4 && std::string(argv[3]) == "--real-live") {
        try {
            real_live_present(runtimeDir, scratch);
            return 0;
        } catch (const std::exception& failure) {
            std::fprintf(stderr, "FAIL xefg_presenter real_live: %s (artifacts: %s)\n", failure.what(),
                scratch.string().c_str());
            return 1;
        }
    }
    try {
        if (argc == 4 && std::string(argv[3]) == "--menu-hold") {
            menu_hold_child(runtimeDir, presenterExe, scratch);
            finalize();
            return 0;
        }
        if (argc == 4 && std::string(argv[3]) == "--menu-passthrough") {
            menu_passthrough_child(runtimeDir, presenterExe, scratch);
            finalize();
            return 0;
        }
        if (argc >= 4 && std::string(argv[3]) == "--default-log") {
            default_log_child(runtimeDir, presenterExe, scratch);
            finalize();
            return 0;
        }
        if (argc >= 4 && std::string(argv[3]) == "--unlocked-cadence") {
            unlocked_cadence_history_child(runtimeDir, presenterExe, scratch);
            finalize();
            return 0;
        }
        if (argc >= 4 && std::string(argv[3]) == "--missed-cutoff") {
            missed_cutoff_history_child(runtimeDir, presenterExe, scratch);
            finalize();
            return 0;
        }
        run_all(runtimeDir, presenterExe, scratch);
        finalize();
        std::printf("PASS xefg_presenter: all contracts\n");
        return 0;
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "FAIL xefg_presenter: %s (artifacts: %s)\n", failure.what(),
            scratch.string().c_str());
        return 1;
    }
}
