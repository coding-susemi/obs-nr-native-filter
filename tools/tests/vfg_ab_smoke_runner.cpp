// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include "vfg_gpu_present.h"
#include "vfg_cuda_slice_guard.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nr::fg;
using namespace nr::fg::vfg;

namespace {
namespace fs = std::filesystem;
SmokeAdapter hardware;

LaunchOptions native_options()
{
    LaunchOptions opts{};
    opts.adapterVendorId = hardware.vendor;
    opts.vfgPerfOptimized = 0;
    return opts;
}

struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
};

void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

std::string read_text(const fs::path& path)
{
    std::ifstream ifs(path);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

size_t count_tokens(const std::string& text, std::string_view token)
{
    size_t c = 0, pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        ++c;
        pos += token.size();
    }
    return c;
}

// Waits on directory change notifications for the next log write instead of
// polling the file. The predicate is re-checked around registration so a write
// racing the setup cannot be missed.
template <class Predicate>
void wait_file_change(const fs::path& path, Predicate ready, uint64_t timeoutMs)
{
    const auto deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        if (ready()) return;
        Handle watch;
        watch.value = FindFirstChangeNotificationW(path.parent_path().c_str(), FALSE,
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
        if (watch.value == INVALID_HANDLE_VALUE) {
            watch.value = nullptr;
            return;
        }
        if (ready()) return;
        const auto now = GetTickCount64();
        if (now >= deadline) return;
        WaitForSingleObject(watch.value, static_cast<DWORD>(deadline - now));
    }
}

std::string find_line(const std::string& text, std::string_view prefix, std::string_view extra = {})
{
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(prefix) && (extra.empty() || line.find(extra) != std::string::npos)) return line;
    }
    return {};
}

std::string field_value(const std::string& line, std::string_view key)
{
    const auto pos = line.find(key);
    if (pos == std::string::npos) return {};
    const auto start = pos + key.size();
    const auto end = line.find_first_of(" \r\n", start);
    return line.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

std::wstring secondary_monitor_id()
{
    std::wstring found;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::wstring*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi) || (mi.dwFlags & MONITORINFOF_PRIMARY)) return TRUE;
        for (DWORD i = 0;; ++i) {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (!EnumDisplayDevicesW(mi.szDevice, i, &dd, EDD_GET_DEVICE_INTERFACE_NAME)) break;
            if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE) {
                *out = dd.DeviceID;
                return FALSE;
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found;
}

struct GpuFixture {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    LUID luid{};
    ipc::Shape shape{};
    ComPtr<ID3D11Texture2D> tex;
    std::vector<uint32_t> scratch;
    std::vector<uint32_t> boxScratch;

    GpuFixture(uint32_t w, uint32_t h) : scratch(size_t{w} * h), boxScratch(size_t{64} * 64)
    {
        D3D_FEATURE_LEVEL fl{};
        expect(SUCCEEDED(D3D11CreateDevice(hardware.selected.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev, &fl, &ctx)), "D3D11CreateDevice");
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        expect(SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&desc)), "adapter");
        luid = desc.AdapterLuid;
        shape = {w, h, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = shape.format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        expect(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)), "CreateTexture2D");
    }

    void fill_frame(uint32_t bg, uint32_t fg, uint32_t boxX)
    {
        std::fill(scratch.begin(), scratch.end(), bg);
        ctx->UpdateSubresource(tex.Get(), 0, nullptr, scratch.data(), shape.width * 4, 0);
        std::fill(boxScratch.begin(), boxScratch.end(), fg);
        const D3D11_BOX box{boxX, shape.height / 2 - 32, 0, boxX + 64, shape.height / 2 + 32, 1};
        ctx->UpdateSubresource(tex.Get(), 0, &box, boxScratch.data(), 64 * 4, 0);
    }

    // Matrix clip: a 160x120 bar moving by the requested pixels per frame. The
    // clip is synthetic and deterministic so the same motion reaches every arm.
    void fill_bar(uint32_t bg, uint32_t fg, uint32_t barX)
    {
        std::fill(scratch.begin(), scratch.end(), bg);
        const uint32_t top = shape.height / 2 - 60;
        for (uint32_t y = top; y < top + 120 && y < shape.height; ++y)
            for (uint32_t x = barX; x < barX + 160 && x < shape.width; ++x)
                scratch[static_cast<size_t>(y) * shape.width + x] = fg;
        ctx->UpdateSubresource(tex.Get(), 0, nullptr, scratch.data(), shape.width * 4, 0);
    }
};

void wait_log_token(const fs::path& logPath, std::string_view token, Controller& controller, uint64_t timeoutMs = 15000)
{
    const auto deadline = clock_ns() + timeoutMs * 1'000'000ULL;
    while (clock_ns() < deadline) {
        const auto txt = read_text(logPath);
        if (txt.find(token) != std::string::npos) return;
        expect(controller.alive(), "presenter exited before expected log token");
        Sleep(5);
    }
    throw std::runtime_error("timed out waiting for log token");
}

void pace_to(uint64_t targetNs)
{
    static thread_local struct HighResTimer {
        HANDLE h{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
        ~HighResTimer() { if (h) CloseHandle(h); }
    } timer;
    for (;;) {
        const uint64_t now = clock_ns();
        if (now >= targetNs) return;
        const auto rem = targetNs - now;
        if (rem <= 300'000ULL) { YieldProcessor(); continue; }
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>((rem - 200'000ULL) / 100ULL);
        if (timer.h && SetWaitableTimer(timer.h, &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(timer.h, static_cast<DWORD>(rem / 1'000'000ULL + 2)) != WAIT_FAILED)
            continue;
        if (rem > 2'000'000ULL) Sleep(1);
        else SwitchToThread();
    }
}

void wait_controller_exit(Controller& controller)
{
    controller.stop();
    Sleep(50);
    for (int i = 0; i < 80 && controller.alive(); ++i) Sleep(50);
    expect(!controller.alive(), "presenter still alive after stop");
}

void publish_ok_or_dropped(ipc::Producer& producer, ID3D11Texture2D* tex, uint64_t ts, uint64_t obsTick = 0)
{
    const auto pub = producer.publish(tex, ts, clock_ns(), false, obsTick, nullptr, 50);
    expect(pub == ipc::Status::Ok || pub == ipc::Status::Dropped, "publish");
}

std::wstring unique_mapping(std::wstring_view tag)
{
    static uint32_t seq = 0;
    return LR"(Local\nr-ab-)" + std::wstring(tag) + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(++seq);
}

void run_shot_change(const std::wstring& presenter, const fs::path& logDir, const std::wstring& monId)
{
    const auto log = logDir / L"ab-shot-change.log";
    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gfx(1280, 720);
    ipc::Producer producer(gfx.dev.Get(), unique_mapping(L"shot"), gfx.shape);
    auto opts = native_options();
    opts.multiplier = 2;
    opts.gpuShotChange = 1;
    opts.monitorId = monId;
    Controller controller(opts);
    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, gfx.shape, gfx.luid), "offer");
    expect(WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "handshake");
    wait_log_token(log, "event=initialized backend=nvidia-vfg-native", controller);

    const auto start = clock_ns();
    for (uint32_t f = 0; f < 60; ++f) {
        const auto ts = start + uint64_t{f} * 1'000'000'000ULL / 60;
        pace_to(ts);
        if (f >= 20 && f < 35) gfx.fill_frame(0xFFFFFFFFu, 0xFF101010u, (f * 32) % 1000);
        else gfx.fill_frame(0xFF101010u, 0xFFFFFFFFu, (f * 32) % 1000);
        publish_ok_or_dropped(producer, gfx.tex.Get(), ts);
    }
    Sleep(300);
    wait_controller_exit(controller);
    expect(producer.retire() == ipc::Status::Ok, "retire");

    const auto content = read_text(log);
    expect(content.find("gpu_shot_change=1") != std::string::npos, "gpu_shot_change=1 missing");
    expect(count_tokens(content, "shot_cut=1") >= 2, "expected shot_cut=1 on cut frames");
    expect(count_tokens(content, "event=present_vfg_subframe ") >= 10, "insufficient synthetic subframes");
    expect(count_tokens(content, "event=error") == 0, "unexpected error in shot-change");
    std::printf("PASS ab_shot_change cuts=%zu subframes=%zu\n",
        count_tokens(content, "shot_cut=1"), count_tokens(content, "event=present_vfg_subframe "));
}

void run_hud_lock(const std::wstring& presenter, const fs::path& logDir, const std::wstring& monId)
{
    const auto log = logDir / L"ab-hud-lock.log";
    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gfx(1280, 720);
    ipc::Producer producer(gfx.dev.Get(), unique_mapping(L"hud"), gfx.shape);
    auto opts = native_options();
    opts.multiplier = 2;
    opts.gpuShotChange = 1;
    opts.hudLock = 0;
    opts.monitorId = monId;
    Controller controller(opts);
    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, gfx.shape, gfx.luid), "offer");
    expect(WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "handshake");
    wait_log_token(log, "event=initialized backend=nvidia-vfg-native", controller);

    const auto start = clock_ns();
    for (uint32_t f = 0; f < 90; ++f) {
        if (f == 30) controller.set_hud_lock(1);
        if (f == 60) controller.set_hud_lock(0);
        const auto ts = start + uint64_t{f} * 1'000'000'000ULL / 60;
        pace_to(ts);
        if (f >= 45 && f < 55) gfx.fill_frame(0xFFFFFFFFu, 0xFF202020u, (f * 32) % 1000);
        else gfx.fill_frame(0xFF202020u, 0xFFFFFFFFu, (f * 32) % 1000);
        publish_ok_or_dropped(producer, gfx.tex.Get(), ts);
    }
    Sleep(300);
    wait_controller_exit(controller);
    expect(producer.retire() == ipc::Status::Ok, "retire");

    const auto content = read_text(log);
    expect(count_tokens(content, "event=offer ") == 1, "must stay on same PID without restart");
    const auto p0 = content.find("hud_lock=0 ");
    const auto p1 = content.find("hud_lock=1 ", p0 == std::string::npos ? 0 : p0);
    const auto p2 = content.find("hud_lock=0 ", p1 == std::string::npos ? 0 : p1);
    expect(p0 != std::string::npos && p1 != std::string::npos && p2 != std::string::npos,
        "hud_lock must toggle live 0 -> 1 -> 0");
    expect(count_tokens(content, "shot_cut=1") >= 1, "expected shot_cut=1 during hud-lock run");
    expect(count_tokens(content, "event=present_vfg_subframe ") >= 20, "insufficient synthetic subframes");
    expect(count_tokens(content, "event=error") == 0, "unexpected error in hud-lock");
    std::printf("PASS ab_hud_lock subframes=%zu cuts=%zu\n",
        count_tokens(content, "event=present_vfg_subframe "), count_tokens(content, "shot_cut=1"));
}

void run_pacing_repair(const std::wstring& presenter, const fs::path& logDir, const std::wstring& monId)
{
    const auto log = logDir / L"ab-pacing-repair.log";
    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gfx(1280, 720);
    ipc::Producer producer(gfx.dev.Get(), unique_mapping(L"pacing"), gfx.shape);
    auto opts = native_options();
    opts.multiplier = 2;
    opts.pacingRepair = 0;
    opts.adaptiveFg = 0;
    opts.monitorId = monId;
    Controller controller(opts);
    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, gfx.shape, gfx.luid), "offer");
    expect(WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "handshake");
    wait_log_token(log, "event=initialized backend=nvidia-vfg-native", controller);

    const auto start = clock_ns();
    uint32_t lastUnique = UINT32_MAX;
    uint32_t serial = 0;
    const uint32_t ticksPerSeg = 112;
    for (uint32_t seg = 0; seg < 3; ++seg) {
        const uint32_t repairOn = (seg == 1) ? 1u : 0u;
        controller.set_pacing_repair(repairOn);
        const uint32_t segFirstSerial = serial + 1;
        for (uint32_t k = 0; k < ticksPerSeg; ++k) {
            const uint32_t tick = seg * ticksPerSeg + k;
            const auto ts = start + uint64_t{tick} * 1'000'000'000ULL / 60;
            pace_to(ts);
            const uint32_t unique = tick / 4 * 2 + (tick % 4 != 0);
            if (unique != lastUnique) {
                gfx.fill_frame(0xFF202020u, 0xFF20A0FFu, (unique * 40) % (gfx.shape.width - 128));
                lastUnique = unique;
            }
            const auto pub = producer.publish(gfx.tex.Get(), ts, clock_ns(), false, ts, nullptr, 50);
            expect(pub == ipc::Status::Ok || pub == ipc::Status::Dropped, "publish");
            if (pub == ipc::Status::Ok) ++serial;
        }
        std::printf("PACING_SEG seg=%u repair=%u first_serial=%u last_serial=%u\n",
            seg + 1, repairOn, segFirstSerial, serial);
    }
    Sleep(300);
    wait_controller_exit(controller);
    expect(producer.retire() == ipc::Status::Ok, "retire");

    const auto content = read_text(log);
    expect(count_tokens(content, "event=offer ") == 1, "must stay on same PID");
    expect(count_tokens(content, "event=present_vfg_subframe ") >= 30, "insufficient synthetic subframes");
    expect(count_tokens(content, "event=error") == 0, "unexpected error in pacing-repair");
    std::printf("PASS ab_pacing_repair_run subframes=%zu\n", count_tokens(content, "event=present_vfg_subframe "));
}

void run_adaptive(const std::wstring& presenter, const fs::path& logDir, const std::wstring& monId)
{
    const auto log = logDir / L"ab-adaptive.log";
    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gfx(1280, 720);
    ipc::Producer producer(gfx.dev.Get(), unique_mapping(L"adaptive"), gfx.shape);
    auto opts = native_options();
    opts.multiplier = 4;
    opts.adaptiveFg = 1;
    opts.adaptiveTargetFps = 120;
    opts.monitorId = monId;
    Controller controller(opts);
    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, gfx.shape, gfx.luid), "offer");
    expect(WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "handshake");
    wait_log_token(log, "event=initialized backend=nvidia-vfg-native", controller);

    uint64_t cursorNs = clock_ns();
    uint32_t serial = 0;
    const struct SegSpec { uint32_t fps; uint32_t frames; } segs[]{{30, 60}, {60, 120}, {30, 60}};
    for (uint32_t s = 0; s < 3; ++s) {
        const uint64_t stepNs = 1'000'000'000ULL / segs[s].fps;
        const uint32_t firstSerial = serial + 1;
        for (uint32_t f = 0; f < segs[s].frames; ++f) {
            cursorNs += stepNs;
            pace_to(cursorNs);
            gfx.fill_frame(0xFF181818u, 0xFFFF8020u, ((serial + 1) * 32) % (gfx.shape.width - 128));
            const auto pub = producer.publish(gfx.tex.Get(), cursorNs, clock_ns(), false, 0, nullptr, 50);
            expect(pub == ipc::Status::Ok || pub == ipc::Status::Dropped, "publish");
            if (pub == ipc::Status::Ok) ++serial;
        }
        std::printf("ADAPTIVE_SEG seg=%u fps=%u first_serial=%u last_serial=%u\n",
            s + 1, segs[s].fps, firstSerial, serial);
    }
    Sleep(300);
    wait_controller_exit(controller);
    expect(producer.retire() == ipc::Status::Ok, "retire");

    const auto content = read_text(log);
    expect(count_tokens(content, "event=offer ") == 1, "must stay on same PID");
    expect(count_tokens(content, "event=error") == 0, "unexpected error in adaptive");
    std::printf("PASS ab_adaptive_run subframes=%zu\n", count_tokens(content, "event=present_vfg_subframe "));
}

// Drive the public IPC/controller boundary. Source PTS and RGB values define
// the oracle; never infer a repeat or the expected shot cut from the log.
void run_pair_probe(const std::wstring& presenter, const fs::path& log, const std::wstring& mon)
{
    const auto name = log.stem().string();
    const bool exact = name == "dedup-exact";
    const bool noisy = name == "dedup-noisy", adaptive = name == "dedup-60to30-adaptive", fixed = name == "dedup-60to30-fixed";
    const bool drift = name == "dedup-60to30-drift";
    const bool live = name == "live-anchor", shot = name == "2-deep-repeat-shot-change";
    const bool blocked = name == "bank-wait-timeout", resize = name == "2-deep-resize", discontinuity = name == "2-deep-discontinuity";
    const bool cutover = discontinuity || resize || blocked;
    const auto mode = adaptive ? DedupMode::Adaptive60To30 : (fixed || drift) ? DedupMode::Fixed60To30 :
        noisy || shot ? DedupMode::Auto : DedupMode::OffExact;

    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gpu(1280, 720);
    auto opts = native_options();
    opts.lowLatency = 0;
    opts.monitorId = mon;
    opts.dedupMode = static_cast<uint32_t>(mode);
    opts.transportIntervalNs = 16'666'667;
    opts.gpuShotChange = shot;
    opts.liveAnchor = live;
    ipc::Producer producer(gpu.dev.Get(), unique_mapping(L"pair"), gpu.shape);
    Controller ctl(opts);
    expect(ctl.offer(producer.connect(ctl.peer()), gpu.shape, gpu.luid) &&
        WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "pair probe bind");
    wait_log_token(log, "event=initialized", ctl);
    const auto send = [&](unsigned rgb, uint64_t pts) {
        const auto pixel = 0xff000000u | rgb * 0x010101u;
        gpu.fill_frame(pixel, pixel, 0);
        expect(producer.publish(gpu.tex.Get(), pts, clock_ns()) == ipc::Status::Ok, "pair probe publish");
    };
    const auto wait_line = [&](std::string_view key, unsigned timeout) {
        const auto end = clock_ns() + uint64_t{timeout} * 1'000'000;
        do { if (read_text(log).find(key) != std::string::npos) return; pace_to(clock_ns() + 250'000); } while (clock_ns() < end);
        throw std::runtime_error(std::string("timed out waiting for ") + std::string(key));
    };
    const auto event = [&](std::string_view kind, unsigned serial) {
        return "event=" + std::string(kind) + " generation=" + std::to_string(producer.generation()) + " b=" + std::to_string(serial) + " ";
    };
    ComPtr<ID3D12Fence> release;
    ComPtr<ID3D11DeviceContext4> gatedContext;
    ComPtr<ID3D11Fence> gate;
    if (blocked) {
        // Create the shared fence before streaming; insert the wait while two pairs are live.
        ComPtr<ID3D11Device5> d11;
        ComPtr<ID3D12Device> d12;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        Handle shared;
        expect(SUCCEEDED(gpu.dev.As(&d11)) && SUCCEEDED(gpu.ctx.As(&gatedContext)) && SUCCEEDED(gpu.dev.As(&dxgi)) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(d11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&gate))) &&
            SUCCEEDED(gate->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared.value)) &&
            SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))) &&
            SUCCEEDED(d12->OpenSharedHandle(shared.value, IID_PPV_ARGS(&release))), "install shared GPU gate");
    }
    unsigned count = 0;
    if (cutover || shot) {
        const auto basePts = clock_ns();
        send(32, basePts);
        wait_line(event("present_original", 1), 3000);
        send(224, basePts + 16'666'667);
        wait_line("event=pair_admitted b=2 ", 1000);
        if (shot) send(226, basePts + 25'000'000);
        send(215, basePts + 33'333'333);
        const unsigned last = shot ? 4 : 3;
        wait_line("event=pair_admitted b=" + std::to_string(last) + " ", 1000);
        if (shot) wait_line(event("present_original", last), 1000);
        if (resize) {
            expect(ctl.request_resize(), "request resize");
            wait_file_change(log, [&] { return ctl.resize_drained(); }, 2000);
            expect(ctl.resize_drained(), "resize drain acknowledgement");
            GpuFixture resizedGpu(960, 540);
            ipc::Producer resized(resizedGpu.dev.Get(), unique_mapping(L"resized"), resizedGpu.shape);
            expect(ctl.offer(resized.connect(ctl.peer()), resizedGpu.shape, resizedGpu.luid) &&
                WaitForSingleObject(resized.control_event(), 10000) == WAIT_OBJECT_0, "resize offer");
            wait_file_change(log, [&] { return count_tokens(read_text(log), "event=initialized") >= 2; }, 3000);
            expect(count_tokens(read_text(log), "event=initialized") == 2, "resized backend ready");
            resizedGpu.fill_frame(0xff303030, 0xff303030, 0);
            expect(resized.publish(resizedGpu.tex.Get(), basePts + 50'000'000, clock_ns()) == ipc::Status::Ok, "resized anchor");
            wait_line("event=present_original generation=" + std::to_string(resized.generation()) + " b=1 ", 3000);
        } else if (discontinuity || blocked) {
            if (blocked) expect(SUCCEEDED(gatedContext->Wait(gate.Get(), 1)), "delay consumer queue");
            send(96, basePts + 1); // backwards PTS; read by IPC before the image is ready
            if (blocked) {
                try { wait_line("reason=bank_wait_timeout", 1950); }
                catch (...) { (void)release->Signal(1); throw; }
                expect(SUCCEEDED(release->Signal(1)), "release GPU gate");
                wait_line("event=bank_wait_recovered", 500);
            }
            const unsigned anchor = blocked ? 5 : 4;
            if (blocked) send(80, basePts + 16'666'668);
            wait_line(event("present_original", anchor), 1200);
            send(120, basePts + (blocked ? 33'333'335 : 16'666'668));
            wait_line(event("present_original", anchor + 1), 1200);
        }
    } else {
        count = live ? 120u : 48u;
        const auto basePts = clock_ns() + 2'000'000;
        const auto phase = fixed || adaptive;
        for (unsigned i = 0; i < count; ++i) {
            const auto ts = basePts + uint64_t{i} * 1'000'000'000 / 60;
            const unsigned id = drift ? (i - (i >= 16) - (i >= 33)) / 2 : phase ? i < 16 ? i / 2 : i < 32 ? 8 + (i - 16) / 4 : 12 + i - 32 : noisy || exact ? i / 3 : i;
            const unsigned rgb = (id % 2 ? 200u : 32u) + (noisy || exact ? i % 3 : 0);
            pace_to(live ? basePts + (ts - basePts) * 1002 / 1000 : ts);
            send(rgb, ts);
        }
        wait_line(event("input", count), 2000);
        wait_line(event("present_original", noisy ? count - 2 : fixed || drift ? count - 1 : count), 2000);
    }
    wait_controller_exit(ctl);
    const auto report = read_text(log);
    expect(count_tokens(report, "event=error") == unsigned(blocked), "unexpected error count in pair probe");
    std::vector<bool> repeats(count + 1), originals(count + 1), skipped(count + 1);
    uint64_t lastFence = 0, timeoutMs = 0, recover = 0;
    unsigned retired = 0, reuse = 0;
    bool boundary = false, overlap = false, locked = false, cut = false, afterCut = false, repeatSlot = false;
    unsigned cutSlot = 2;
    double phaseMs = 0, ppm = 0;
    std::istringstream lines(report);
    const auto field_u64 = [](const std::string& line, const char* key) {
        return std::stoull(field_value(line, " " + std::string(key) + "="));
    };
    for (std::string line; std::getline(lines, line);) {
        const auto serial = field_value(line, " b=");
        const auto b = serial.empty() ? 0ULL : std::stoull(serial);
        if (line.starts_with("event=pair_admitted")) {
            const auto prior = field_u64(line, "prior_fence");
            expect(field_u64(line, "completed") >= prior, "bank reused before consumer completion");
            reuse += prior > 0;
            if (b == (shot ? 4u : 3u) && field_u64(line, "depth") == 2) overlap = true;
            if (shot && b == 2) cutSlot = static_cast<unsigned>(field_u64(line, "shot_slot"));
        } else if (line.starts_with("event=pair_retired")) {
            const auto fence = field_u64(line, "fence");
            if (resize && boundary && fence == 1) lastFence = 0;
            expect(fence > lastFence, "retire sequence must increase");
            lastFence = fence;
            if (line.find(resize ? "reason=resize" : "reason=discontinuity") != std::string::npos) {
                if (!boundary) expect(field_u64(line, "depth") == 2, "discontinuity did not drain two pairs");
                boundary = true;
                ++retired;
            }
        } else if (line.starts_with("event=present_vfg_subframe")) {
            expect(!boundary || (b != 2 && b != 3), "stale synthetic after drain");
            if (shot && b == 2) cut = field_u64(line, "shot_cut") == 1 && field_u64(line, "shot_slot") == cutSlot;
            if (shot && b == 4) afterCut = field_u64(line, "shot_cut") == 0 && field_u64(line, "a") == 2;
        } else if (line.starts_with("event=repeat_input")) {
            if (b <= count) repeats[static_cast<size_t>(b)] = true;
            if (shot && b == 3) repeatSlot = field_u64(line, "shot_slot") != cutSlot;
        } else if (b && b <= count && line.starts_with("event=present_original")) originals[static_cast<size_t>(b)] = true;
        else if (b && b <= count && line.starts_with("event=decimate_input")) skipped[static_cast<size_t>(b)] = true;
        else if (line.starts_with("event=error reason=bank_wait_timeout")) {
            timeoutMs = field_u64(line, "waited_ms");
            expect(field_u64(line, "completed") < field_u64(line, "fence"), "test did not delay a consumer fence");
        } else if (line.starts_with("event=bank_wait_recovered")) ++recover;
        else if (line.starts_with("[live-anchor]") && field_u64(line, "locked")) {
            locked = true;
            phaseMs = std::stod(line.substr(line.find("phaseMs=") + 8));
            ppm = std::stod(line.substr(line.find("clockDriftPpm=") + 14));
        }
    }
    if (cutover) {
        expect(overlap && retired == 2 && (resize || reuse), "must retire both banks and resume cleanly");
        expect(!blocked || (timeoutMs > 0 && timeoutMs <= 2000 && recover == 1), "bounded timeout and recovery required");
        std::printf("PASS %s depth=2 retired=%u stale_subframes=0 reused_early=0 wait_ms=%llu recovered=%llu errors=%u\n", name.c_str(), retired, timeoutMs, recover, unsigned(blocked));
    } else if (shot) {
        expect(overlap && cut && afterCut && repeatSlot, "overlapped repeat clobbered a cut or its predecessor");
        std::printf("PASS %s gpu_shot_change=1 depth=2 repeat_b=3 cut_b=2 shot_cut=1 next_b=4 next_shot_cut=0 errors=0\n", name.c_str());
    } else if (live) {
        expect(locked && phaseMs > 10 && phaseMs < 25 && ppm > 300 && ppm < 4200, "live phase and implanted +2000ppm source drift");
        std::printf("PASS live-anchor locked=1 phaseMs=%.3f clockDriftPpm=%.2f errors=0\n", phaseMs, ppm);
    } else {
        for (unsigned i = 0; i < count; ++i) {
            const bool unique = drift ? (i < 16 ? i % 2 == 0 : i < 33 ? i % 2 == 1 : i % 2 == 0) : exact || (noisy ? i % 3 == 0 : fixed || i < 16 ? i % 2 == 0 : i >= 32 || i % 4 == 0);
            // The old pass slot may still present the third copy before
            // seeing the next picture. It must never lose that next picture.
            if (!drift || (i != 16 && i != 33))
                expect(originals[i + 1] == unique && ((repeats[i + 1] || skipped[i + 1]) != unique),
                    "dedup decision differs from source sequence");
        }
        if (drift) expect(std::none_of(skipped.begin(), skipped.end(), [](bool value) { return value; }),
            "two three-tick holds must not decimate any new picture");
        expect(!count_tokens(report, "[live-anchor]") && count_tokens(report, "[content-dedup]") > 0, "dedup telemetry with live anchor disabled");
        std::printf("PASS %s mode=%u samples=%u originals=%zu repeats=%zu decimated=%zu errors=0\n", name.c_str(), static_cast<unsigned>(mode), count,
            size_t(std::count(originals.begin(), originals.end(), true)), size_t(std::count(repeats.begin(), repeats.end(), true)), size_t(std::count(skipped.begin(), skipped.end(), true)));
    }
}
// Matrix arm: one presenter launch on the real backend with the deterministic
// moving-bar clip. Emits one JSON status line the PowerShell matrix consumes;
// a fallback, fault or missing runtime is BLOCKED, never a PASS.
struct MonitorMode {
    uint32_t width{}, height{}, hz{};
};

struct MonitorInfo {
    std::wstring id;
    MonitorMode mode;
    bool primary{};
};

std::vector<MonitorInfo> all_monitors()
{
    std::vector<MonitorInfo> result;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) return TRUE;
        MonitorInfo info;
        info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmPelsWidth &&
            mode.dmPelsHeight && mode.dmDisplayFrequency > 1) {
            info.mode.width = mode.dmPelsWidth;
            info.mode.height = mode.dmPelsHeight;
            info.mode.hz = mode.dmDisplayFrequency;
        }
        for (DWORD i = 0;; ++i) {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (!EnumDisplayDevicesW(mi.szDevice, i, &dd, EDD_GET_DEVICE_INTERFACE_NAME)) break;
            if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE) {
                info.id = dd.DeviceID;
                break;
            }
        }
        if (!info.id.empty()) out->push_back(std::move(info));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}

MonitorInfo secondary_monitor_info()
{
    auto monitors = all_monitors();
    for (auto& monitor : monitors)
        if (!monitor.primary) return monitor;
    return monitors.empty() ? MonitorInfo{} : monitors.front();
}

MonitorInfo select_monitor(uint32_t hz)
{
    auto monitors = all_monitors();
    // A QA presenter rejects the primary target, so prefer a non-primary match
    // before falling back to the primary that a normal build can use.
    for (const auto& monitor : monitors)
        if (!monitor.primary && monitor.mode.hz == hz) return monitor;
    for (const auto& monitor : monitors)
        if (monitor.mode.hz == hz) return monitor;
    for (const auto& monitor : monitors)
        if (!monitor.primary && monitor.mode.hz >= hz) return monitor;
    for (const auto& monitor : monitors)
        if (monitor.mode.hz >= hz) return monitor;
    for (const auto& monitor : monitors)
        if (!monitor.primary) return monitor;
    return monitors.empty() ? MonitorInfo{} : monitors.front();
}

struct SessionCell {
    std::wstring abi, backend;
    uint32_t fps{}, height{}, hz{}, frames{};
};

bool parse_u32_token(const wchar_t* text, uint32_t& out)
{
    const std::wstring value(text ? text : L"");
    if (value.empty()) return false;
    std::string narrow;
    narrow.reserve(value.size());
    for (const wchar_t ch : value) {
        if (ch < 0 || ch > 0x7f) return false;
        narrow.push_back(static_cast<char>(ch));
    }
    uint32_t parsed{};
    const auto result = std::from_chars(narrow.data(), narrow.data() + narrow.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != narrow.data() + narrow.size()) return false;
    out = parsed;
    return true;
}

bool valid_cell(const SessionCell& cell, std::string& why)
{
    static_assert(session_version == 5 || session_version == 6 || session_version == 7 || session_version == 8,
        "session ABI version");
    if (cell.abi != L"v5" && cell.abi != L"v6" && cell.abi != L"v7" && cell.abi != L"v8") {
        why = "session ABI";
        return false;
    }
    const std::wstring expectedAbi = L"v" + std::to_wstring(session_version);
    if (cell.abi != expectedAbi) {
        why = "runner binary and --session-abi disagree";
        return false;
    }
    if (cell.fps != 30 && cell.fps != 35 && cell.fps != 45 && cell.fps != 58) {
        why = "input fps";
        return false;
    }
    if (cell.height != 1080 && cell.height != 1440) { why = "height"; return false; }
    if (cell.hz != 60 && cell.hz != 96 && cell.hz != 120 && cell.hz != 144 && cell.hz != 240) {
        why = "target hz";
        return false;
    }
    if (cell.height == 1440 && cell.hz == 240) { why = "1440p has no 240 Hz cell"; return false; }
    if (cell.frames < 32 || cell.frames > 200) { why = "frame count"; return false; }
    if (cell.backend != L"control" && cell.backend != L"native" && cell.backend != L"xefg") {
        why = "backend";
        return false;
    }
    return true;
}

void expect_cell(const SessionCell& cell)
{
    std::string why;
    const bool ok = valid_cell(cell, why);
    expect(ok, why.c_str());
}

void run_matrix_arm(const std::wstring& presenter, const fs::path& logDir, const MonitorInfo& monitor,
    const std::wstring& arm, uint32_t mult, double stepPx, uint32_t frames, uint32_t trial,
    uint32_t fps = 60, uint32_t height = 1440, uint32_t hz = 240, bool adaptive = false,
    bool requireDisplay = false)
{
    struct Spec {
        Backend backend;
        const char* name;
        const char* expected;
        bool hud;
    } spec{};
    if (arm == L"control") spec = {Backend::NativeVfg, "control", "original", false};
    else if (arm == L"native") spec = {Backend::NativeVfg, "native", "nvidia-vfg-native", true};
    else if (arm == L"xefg") spec = {Backend::XeFg, "xefg", "xefg", true};
    else throw std::runtime_error("unknown matrix arm");

    auto env = [](const wchar_t* key) {
        wchar_t buf[1024]{};
        const auto n = GetEnvironmentVariableW(key, buf, ARRAYSIZE(buf));
        return (n && n < ARRAYSIZE(buf)) ? std::wstring(buf, n) : std::wstring{};
    };
    const auto xess = env(L"OBS_NR_XESS_RUNTIME");
    const auto exists = [](const fs::path& path) {
        std::error_code ec;
        return fs::exists(path, ec) && !ec;
    };
    const auto monitorOk = monitor.mode.hz > 0 && monitor.mode.hz >= hz;
    uint32_t published = 0, dropped = 0;
    const auto blocked = [&](const char* reason) {
        std::printf("MATRIX_ARM {\"arm\":\"%s\",\"backend\":\"%s\",\"mult\":%u,\"stepPx\":%.2f,"
                    "\"frames\":%u,\"trial\":%u,\"status\":\"BLOCKED\",\"reason\":\"%s\","
                    "\"published\":%u,\"dropped\":%u,\"monitorHz\":%u,\"monitorWidth\":%u,"
                    "\"monitorHeight\":%u,\"renderWidth\":%u,\"renderHeight\":%u,"
                    "\"monitorOk\":%u}\n",
            spec.name, spec.expected, mult, stepPx, frames, trial, reason, published, dropped,
            monitor.mode.hz, monitor.mode.width, monitor.mode.height, height == 1080 ? 1920u : 2560u,
            height, monitorOk ? 1u : 0u);
    };
    if (requireDisplay && !monitorOk) return blocked("monitor-refresh-below-target");
    if (spec.backend == Backend::XeFg) {
        if (xess.empty() || !exists(fs::path(xess) / L"libxess_fg.dll") || !exists(fs::path(xess) / L"libxell.dll"))
            return blocked("external-xess-runtime-absent");
    }
    const auto log = logDir / ("matrix-" + std::string(spec.name) + "-" + std::to_string(mult) + "x-t" +
        std::to_string(trial) + ".log");
    fs::remove(log);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
    GpuFixture gfx(height == 1080 ? 1920 : 2560, height);
    ipc::Producer producer(gfx.dev.Get(), unique_mapping(L"matrix"), gfx.shape);
    auto opts = native_options();
    opts.multiplier = mult;
    if (adaptive) {
        opts.adaptiveFg = 1;
        opts.adaptiveTargetFps = hz;
        opts.transportIntervalNs = 1'000'000'000ULL / fps;
    }
    opts.backend = spec.backend;
    opts.gpuShotChange = 1;
    opts.monitorId = monitor.id;
    opts.xessRuntimeDir = xess;
    opts.sharedNvofEnabled = 1;
    opts.hudLock = spec.hud ? 1u : 0u;
    Controller controller(opts);
    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, gfx.shape, gfx.luid), "matrix arm offer");
    expect(WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "matrix arm handshake");

    const std::string initToken = std::string("event=initialized backend=") + spec.expected;
    const auto initDeadline = clock_ns() + 20'000'000'000ULL;
    while (clock_ns() < initDeadline && read_text(log).find(initToken) == std::string::npos) {
        if (!controller.alive()) break;
        Sleep(10);
    }
    const auto start = clock_ns();
    const uint32_t span = gfx.shape.width > 240 ? gfx.shape.width - 200 : 1;
    std::ofstream stamps(logDir / "producer-qpc.tsv");
    stamps << "frame\ttarget_ns\tsubmit_ns\treturn_ns\tstatus\n";
    for (uint32_t frame = 0; frame < frames; ++frame) {
        const auto ts = start + uint64_t{frame} * 1'000'000'000ULL / fps;
        pace_to(ts);
        const auto barX = static_cast<uint32_t>(std::lround(40.0 + frame * stepPx)) % span;
        gfx.fill_bar(0xFF101010u, 0xFFFFFFFFu, barX);
        ipc::Status pub = ipc::Status::Pending;
        uint64_t submit_ns = 0;
        for (int attempt = 0; attempt < 100; ++attempt) {
            submit_ns = clock_ns();
            pub = producer.publish(gfx.tex.Get(), ts, submit_ns, false, 0, nullptr, 50);
            if (pub == ipc::Status::Ok || pub == ipc::Status::Dropped) break;
            if (pub != ipc::Status::Pending && pub != ipc::Status::PeerBusy) break;
            Sleep(2);
        }
        stamps << frame << '\t' << ts << '\t' << submit_ns << '\t' << clock_ns() << '\t'
               << (pub == ipc::Status::Ok ? "OK" : pub == ipc::Status::Dropped ? "DROPPED" : "OTHER")
               << '\n';
        if (pub == ipc::Status::Ok) ++published;
        else if (pub == ipc::Status::Dropped) ++dropped;
        else {
            std::fprintf(stderr, "matrix arm publish status=%d alive=%d exit=%ld\n", static_cast<int>(pub),
                controller.alive() ? 1 : 0, static_cast<LONG>(controller.exit_reason()));
            throw std::runtime_error("matrix arm publish");
        }
    }
    Sleep(300);
    wait_controller_exit(controller);
    expect(producer.retire() == ipc::Status::Ok, "matrix arm retire");

    const auto content = read_text(log);
    const auto finished = find_line(content, "event=session_finished");
    const auto finishedReason = field_value(finished, "exit_reason=");
    if (finished.empty() || (finishedReason != "0" && finishedReason != "1") ||
        field_value(finished, "worker_result=") != "0")
        return blocked("abnormal-exit");
    if (content.find("event=error") != std::string::npos) return blocked("backend-error");
    if (published != frames) return blocked("published_shortfall");
    std::string fallback;
    for (const char* token : {"xefg_unavailable_fallback_1x", "xefg_init_failed_fallback_fault",
             "backend_fault_fallback_1x"}) {
        if (content.find(token) != std::string::npos) {
            fallback = token;
            break;
        }
    }
    if (fallback.empty() && content.find(initToken) == std::string::npos)
        fallback = "backend-not-initialized";
    if (!fallback.empty()) return blocked(fallback.c_str());

    std::string logPath = log.generic_string();
    std::string escaped;
    for (const char ch : logPath) {
        if (ch == '\\') escaped += "\\\\";
        else escaped += ch;
    }
    std::printf("MATRIX_ARM {\"arm\":\"%s\",\"backend\":\"%s\",\"mult\":%u,\"stepPx\":%.2f,"
                "\"frames\":%u,\"trial\":%u,\"status\":\"RAN\",\"reason\":\"\",\"published\":%u,"
                "\"dropped\":%u,\"monitorHz\":%u,\"monitorWidth\":%u,\"monitorHeight\":%u,"
                "\"renderWidth\":%u,\"renderHeight\":%u,\"monitorOk\":%u,\"log\":\"%s\"}\n",
        spec.name, spec.expected, mult, stepPx, frames, trial, published, dropped, monitor.mode.hz,
        monitor.mode.width, monitor.mode.height, height == 1080 ? 1920u : 2560u, height,
        monitorOk ? 1u : 0u, escaped.c_str());
}
struct Scenario {
    std::wstring_view name;
    Quality quality{Quality::Medium};
    unsigned delay{};
};

void run_provider(const fs::path& presenter, const fs::path& directory, Scenario scenario)
{
    const auto mode = scenario.name;
    const bool rife = mode == L"rife-50ms-no-3x";
    const bool smooth = mode == L"fg-smooth-50ms" || mode == L"fg-smooth-50ms-cuda";
    const bool fractional = mode == L"dml-fractional-timesteps";
    const bool mixed = mode == L"cuda-mixed-3-4-5";
    const bool fallback = mode == L"dml-vfg-fallback";
    const bool recovery = mode == L"backoff-recovery";
    const bool slice = mode == L"cuda-slice-guard";
    const bool expiry = mode == L"expiry-salvage";
    const bool live = smooth || rife || expiry;
    const bool dml = fractional || mode == L"fg-smooth-50ms";
    const auto log = directory / (std::wstring(mode) + L"-" + std::to_wstring(unsigned(scenario.quality)) +
        L"-" + std::to_wstring(scenario.delay) + L".log");
    fs::remove(log);
    const auto set = [](const wchar_t* key, const wchar_t* value) {
        expect(SetEnvironmentVariableW(key, value) != FALSE, "scenario environment");
    };
    set(L"OBS_NR_VFG_PRESENTER", presenter.c_str());
    set(L"OBS_NR_VFG_LOG", log.c_str());
    set(L"OBS_NR_TEST_FRACTIONAL", fractional ? L"1" : nullptr);
    set(L"OBS_NR_TEST_DELAY_SERIAL", recovery ? L"8" : expiry ? L"24" : nullptr);
    set(L"OBS_NR_TEST_DELAY_READY_MS", std::to_wstring(scenario.delay).c_str());
    if (rife) {
        const auto root = presenter.parent_path() / "rife";
        set(L"OBS_NR_RIFE_DIR", root.c_str());
        set(L"OBS_NR_TRT_BIN", root.c_str());
    }
    if (slice) {
        constexpr int64_t start = 50000;
        expect(!CudaSliceGuard::holdUntil(start, start + 10999) &&
            CudaSliceGuard::holdUntil(start, start + 11000) == start + 23000 &&
            CudaSliceGuard::holdUntil(start, start + 22999) == start + 23000 &&
            !CudaSliceGuard::holdUntil(start, start + 23000), "CUDA slice boundaries");
    }
    GpuFixture gpu(rife ? 1920 : 1280, rife ? 1080 : 720);
    ipc::Producer producer(gpu.dev.Get(), unique_mapping(mode), gpu.shape);
    LaunchOptions opts{};
    opts.adapterVendorId = hardware.vendor;
    opts.monitorId = secondary_monitor_id();
    opts.lowLatency = 0;
    opts.backend = rife ? Backend::RifeTrt : Backend::NativeVfg;
    opts.quality = scenario.quality;
    opts.multiplier = fractional || slice ? 4u : mixed ? 3u : 2u;
    opts.vfgPerfOptimized = dml || fallback || (mixed && scenario.quality != Quality::MixedHighMed);
    opts.vfgFlowResolution = mixed ? 480 : 540;
    opts.fgSmooth = smooth || rife;
    opts.liveAnchor = live;
    opts.dedupMode = unsigned(live ? DedupMode::Adaptive60To30 : DedupMode::OffExact);
    opts.transportIntervalNs = slice ? 8'333'333 : 16'666'667;
    opts.pacingMode = expiry ? 2u : 0u;
    if (fallback) opts.dmlRuntimeDir = (directory / "absent-dml").wstring();
    Controller ctl(opts);
    expect(ctl.offer(producer.connect(ctl.peer()), gpu.shape, gpu.luid) &&
        WaitForSingleObject(producer.control_event(), 10000) == WAIT_OBJECT_0, "provider handshake");
    const auto expected = rife ? "rife-trt" : dml ? "VFG DirectML" : "nvidia-vfg-native";
    wait_log_token(log, " d3dkmt_actual=", ctl);
    expect(read_text(log).find(std::string("event=initialized backend=") + expected + " ") != std::string::npos,
        "unexpected provider");
    const auto start = clock_ns();
    const unsigned frames = recovery ? 550 : slice ? 144 : 54;
    for (unsigned i = 0; i < frames; ++i) {
        const auto ts = start + uint64_t{i} * 1'000'000'000 / (slice ? 120 : 60);
        pace_to(ts);
        // Serial 21 holds for three transport ticks. Serial 24 is 50 ms later;
        // serial 26 must then be the next distinct displayed original.
        const unsigned picture = live ? (i - unsigned(i >= 22)) / 2 : i;
        gpu.fill_frame(0xff202020u, 0xfff08020u, (picture * 32) % 1024);
        expect(producer.publish(gpu.tex.Get(), ts, clock_ns(), false, ts) == ipc::Status::Ok, "provider publish");
    }
    const auto event = [generation = producer.generation()](const char* name, unsigned b) {
        return "event=" + std::string(name) + " generation=" + std::to_string(generation) +
            " b=" + std::to_string(b) + " ";
    };
    wait_log_token(log, event("present_original", frames), ctl, 3000);
    wait_controller_exit(ctl);
    expect(producer.retire() == ipc::Status::Ok, "provider retirement");
    const auto text = read_text(log);
    const auto has = [&](std::string_view token) { return text.find(token) != std::string::npos; };
    expect(!has("event=error") && !has("fallback_1x") &&
        has("worker_result=0") && has("event=present_vfg_subframe "), "provider output or teardown");
    if (live) {
        expect(has(event("present_original", 24)) && has(event("present_original", 26)),
            "stretched and following originals");
        if (smooth) expect(has("event=fg_smooth_3x b=24 gap_ns=50000000 learn=0") &&
            count_tokens(text, event("present_vfg_subframe", 24)) == 2, "50ms pair must emit two synthetic frames");
        if (rife) expect(!has("eff_mult=3") && !has("event=fg_smooth_3x") &&
            has("event=pair_admitted b=24 "), "RIFE must stay at 2x");
        if (expiry) expect(scenario.delay < 15 ? has(event("expiry_salvage", 24)) &&
            has(event("present_vfg_subframe", 24)) : has(event("expiry_original_fallback", 24)) &&
            !has(event("present_vfg_subframe", 24)), "stretched expiry decision");
    }
    if (fractional) expect(has("count=3 t=0.06,0.20,0.70") && has("high=1 med=1 count=3") &&
        count_tokens(text, event("present_vfg_subframe", 24)) == 3, "fractional DirectML output");
    if (mixed) {
        const auto runs = scenario.quality == Quality::MixedHighMed ? "low=0 med=1 high=1" :
            scenario.quality == Quality::MixedHighLow ? "low=1 med=0 high=1" : "low=1 med=1 high=0";
        expect(has(std::string("event=cuda_modes b=24 ") + runs) && count_tokens(text, event("present_vfg_subframe", 24)) == 2,
            "both CUDA modes must execute and present");
    }
    if (fallback) expect(has("event=dml_unavailable") && has("event=cuda_enqueued"),
        "missing DirectML must fall back to CUDA");
    if (recovery) {
        const auto down = text.find("event=backoff_begin ");
        const auto up = text.find("event=backoff_recovery ", down);
        expect(up != std::string::npos && text.find("event=present_vfg_subframe ", up) != std::string::npos,
            "backoff must resume synthetic output");
    }
    if (slice) expect(has("event=cuda_enqueued") && has("event=cuda_slice_hold "),
        "native CUDA slice did not defer a flip");
    std::printf("PASS %ls quality=%u backend=%s delay_ms=%u subframes=%zu\n", mode.data(),
        unsigned(opts.quality), expected, scenario.delay, count_tokens(text, "event=present_vfg_subframe "));
}

bool session_abi_selftest()
{
    const uint32_t heights[] = {1080, 1440};
    const uint32_t rates[] = {60, 96, 120, 144, 240};
    const uint32_t fps[] = {30, 35, 45, 58};
    const std::wstring abi = L"v" + std::to_wstring(session_version);
    unsigned cells = 0;
    for (const auto height : heights) {
        for (const auto hz : rates) {
            if (height == 1440 && hz == 240) continue;
            for (const auto rate : fps) {
                SessionCell cell{abi, L"native", rate, height, hz, 64};
                expect_cell(cell);
                const auto mult = std::clamp<unsigned>((hz + rate / 2) / rate, 2u, 4u);
                expect(mult >= 2 && mult <= 4, "cell multiplier range");
                ++cells;
            }
        }
    }
    expect(cells == 36, "36 evaluated cells");
    std::string why;
    for (const wchar_t* legacy : {L"v5", L"v6", L"v7"}) {
        if (abi != legacy) {
            SessionCell badAbi{legacy, L"native", 35, 1080, 144, 64};
            expect(!valid_cell(badAbi, why), "legacy ABI is rejected");
        }
    }
    Session s{};
    expect(s.sessionVersion == 8 && validate_session_header(s), "v8 session header valid");
    s.sessionVersion = 7;
    expect(!validate_session_header(s), "v7 session header rejected");
    s.sessionVersion = 6;
    expect(!validate_session_header(s), "v6 session header rejected");
    s.sessionVersion = 5;
    expect(!validate_session_header(s), "v5 session header rejected");
    s.sessionVersion = 8;
    s.reservedProviderTail[0] = 1;
    expect(!validate_session_header(s), "corrupt v8 reservedProviderTail rejected");
    s.reservedProviderTail[0] = 0;
    SessionCell bad{abi, L"native", 60, 1080, 144, 64};
    expect(!valid_cell(bad, why), "fps 60 rejected");
    bad = {abi, L"native", 35, 720, 144, 64};
    expect(!valid_cell(bad, why), "height 720 rejected");
    bad = {abi, L"native", 35, 1080, 59, 64};
    expect(!valid_cell(bad, why), "hz 59 rejected");
    bad = {abi, L"native", 35, 1440, 240, 64};
    expect(!valid_cell(bad, why), "1440/240 rejected");
    bad = {abi, L"native", 35, 1080, 144, 31};
    expect(!valid_cell(bad, why), "frames 31 rejected");
    bad = {abi, L"other", 35, 1080, 144, 64};
    expect(!valid_cell(bad, why), "backend rejected");
    uint32_t parsed{};
    expect(parse_u32_token(L"35", parsed) && parsed == 35, "plain number");
    expect(!parse_u32_token(L"35x", parsed), "trailing garbage rejected");
    expect(!parse_u32_token(L"", parsed), "empty number rejected");
    std::printf("PASS session_abi_selftest cells=%u session_version=%u pilot=1080p@144Hz/35fps/mult=%u\n",
        cells, session_version, std::clamp<unsigned>((144u + 35u / 2) / 35u, 2u, 4u));
    return true;
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        expect(argc >= 4, "usage: vfg_ab_smoke_runner <presenter.exe> <log_dir> <mode> [args]");
        const std::wstring presenter = fs::absolute(fs::path(argv[1])).wstring();
        const fs::path logDir = fs::absolute(fs::path(argv[2]));
        if (std::wstring_view(argv[3]) != L"--session-abi-selftest" && !hardware.select(argc, argv)) return 77;
        expect(argc >= 4, "missing mode");
        const std::wstring_view mode = argv[3];
        if (mode != L"--session-abi" && mode != L"matrix-arm") expect(argc == 4, "unexpected argument");
        if (mode == L"--session-abi-selftest") {
            expect(session_abi_selftest(), "session ABI matrix contract");
            return 0;
        }
        fs::create_directories(logDir);
        const auto monId = secondary_monitor_id();
        if (mode != L"--session-abi") expect(!monId.empty(), "no active secondary display");
        expect(SetEnvironmentVariableW(L"OBS_NR_VFG_QA_MONITOR",
            monId.empty() ? nullptr : monId.c_str()) != FALSE, "set QA monitor");

        const auto vfgRuntime = Controller::find_runtime_dir();
        const auto isolatedLocalApp = logDir / L"localappdata";
        fs::create_directories(isolatedLocalApp);
        expect(SetEnvironmentVariableW(L"LOCALAPPDATA", isolatedLocalApp.c_str()) != FALSE, "isolate LOCALAPPDATA");
        if (!vfgRuntime.empty()) {
            expect(SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", vfgRuntime.c_str()) != FALSE, "preserve VFG runtime");
        }

        if (mode == L"cuda-mixed-3-4-5") {
            for (const auto q : {Quality::MixedHighMed, Quality::MixedHighLow, Quality::MixedMedLow})
                run_provider(presenter, logDir, {mode, q});
        } else if (mode == L"expiry-salvage") {
            for (unsigned delay : {8u, 22u}) run_provider(presenter, logDir, {mode, Quality::Medium, delay});
        } else if (mode == L"fg-smooth-50ms" || mode == L"fg-smooth-50ms-cuda" || mode == L"rife-50ms-no-3x" ||
            mode == L"dml-fractional-timesteps" || mode == L"dml-vfg-fallback" || mode == L"backoff-recovery" ||
            mode == L"cuda-slice-guard") {
            run_provider(presenter, logDir, {mode, mode == L"dml-fractional-timesteps" ?
                Quality::MixedHighMed : Quality::Medium, mode == L"backoff-recovery" ? 19u : 0u});
        } else if (mode == L"--session-abi") {
            expect(argc == 15, "usage: ... --session-abi <v5|v6|v7> --fps <30|35|45|58> "
                "--height <1080|1440> --hz <60|96|120|144|240> --frames <32..200> "
                "--backend <control|native|xefg>");
            expect(std::wstring_view(argv[5]) == L"--fps" && std::wstring_view(argv[7]) == L"--height" &&
                std::wstring_view(argv[9]) == L"--hz" && std::wstring_view(argv[11]) == L"--frames" &&
                std::wstring_view(argv[13]) == L"--backend", "invalid supplemental producer flags");
            SessionCell cell;
            cell.abi = argv[4];
            cell.backend = argv[14];
            expect(parse_u32_token(argv[6], cell.fps) && parse_u32_token(argv[8], cell.height) &&
                parse_u32_token(argv[10], cell.hz) && parse_u32_token(argv[12], cell.frames),
                "numeric cell argument");
            expect_cell(cell);
            const auto mult = std::clamp<unsigned>((cell.hz + cell.fps / 2) / cell.fps, 2u, 4u);
            std::printf("FEEDER session_version=%u height=%lu target_hz=%lu fps=%lu frames=%lu\n",
                session_version, cell.height, cell.hz, cell.fps, cell.frames);
            const auto selected = select_monitor(cell.hz);
            expect(!selected.id.empty(), "no display for the requested cell");
            expect(SetEnvironmentVariableW(L"OBS_NR_VFG_QA_MONITOR", selected.id.c_str()) != FALSE,
                "set selected QA monitor");
            run_matrix_arm(presenter, logDir, selected, cell.backend, mult, 3.0, cell.frames, 1,
                cell.fps, cell.height, cell.hz, true, true);
        } else if (mode == L"dedup-noisy" || mode == L"dedup-60to30-adaptive" || mode == L"dedup-60to30-fixed" ||
            mode == L"dedup-60to30-drift" || mode == L"live-anchor" ||
            mode == L"2-deep-repeat-shot-change" || mode == L"2-deep-discontinuity" || mode == L"2-deep-resize" || mode == L"bank-wait-timeout") {
            if (mode == L"dedup-noisy") run_pair_probe(presenter, logDir / L"dedup-exact.log", monId);
            run_pair_probe(presenter, logDir / (std::wstring(mode) + L".log"), monId);
        } else if (mode == L"shot-change") run_shot_change(presenter, logDir, monId);
        else if (mode == L"hud-lock") run_hud_lock(presenter, logDir, monId);
        else if (mode == L"pacing-repair") run_pacing_repair(presenter, logDir, monId);
        else if (mode == L"adaptive") run_adaptive(presenter, logDir, monId);
        else if (mode == L"matrix-arm") {
            expect(argc == 9, "usage: ... matrix-arm <arm> <mult> <stepPx> <frames> <trial>");
            run_matrix_arm(presenter, logDir, secondary_monitor_info(), argv[4],
                static_cast<uint32_t>(std::stoul(argv[5])),
                std::stod(argv[6]), static_cast<uint32_t>(std::stoul(argv[7])),
                static_cast<uint32_t>(std::stoul(argv[8])));
        } else throw std::runtime_error("unknown mode");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_ab_smoke_runner: %s\n", e.what());
        return 1;
    }
}
