// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include "vfg_gpu_present.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nr::fg;
using namespace nr::fg::vfg;

namespace {
SmokeAdapter hardware;
bool dmlDefault{};
bool postDml{};
void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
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

enum class Fixture { Standard, Hotfix, PacingAdaptive, Fractional, SplitTelemetry, Parity, Batch, Hz120, NrAutoDedup, NrFixedResync, FrameSummary, MenuHold, LowRateMeasurement, Jitter30Measure, Steady60Measure, DrainFailure };

void wait_initialized(const std::wstring& logPath, Controller& controller)
{
    const auto deadline = clock_ns() + 15'000'000'000ULL;
    while (clock_ns() < deadline) {
        {
            std::ifstream ifs(logPath);
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            if (content.find(dmlDefault ? "event=initialized backend=VFG DirectML" :
                "event=initialized backend=nvidia-vfg-native") != std::string::npos) return;
        }
        expect(controller.alive(), "presenter exited before initialization");
        Sleep(5);
    }
    throw std::runtime_error("timed out waiting for presenter initialization");
}

void run_multiplier(uint32_t mult, const std::wstring& presenterPath, const std::wstring& logPath,
    const std::wstring& monitorId, uint32_t cadence = 0, Quality quality = Quality::Medium, Fixture fixture = Fixture::Standard)
{
    const bool hotfix = fixture == Fixture::Hotfix, wiring = fixture == Fixture::PacingAdaptive;
    const bool resync = fixture == Fixture::NrFixedResync, summaryOnly = fixture == Fixture::FrameSummary;
    const bool jitter30 = fixture == Fixture::Jitter30Measure;
    const bool ab = jitter30 || fixture == Fixture::Steady60Measure;
    const bool measure = fixture == Fixture::LowRateMeasurement || ab;
    const bool slow4x = (summaryOnly || measure || postDml) && mult == 4;
    const bool menuHold = fixture == Fixture::MenuHold;
    const bool nrDedup = fixture == Fixture::NrAutoDedup || resync || summaryOnly || menuHold || measure || postDml;
    const bool scheduler = fixture == Fixture::Batch || fixture == Fixture::Hz120;
    const bool split = fixture == Fixture::SplitTelemetry, parity = fixture == Fixture::Parity || scheduler;
    const bool drainFailure = fixture == Fixture::DrainFailure;
    const bool fractional = fixture == Fixture::Fractional;
    const uint32_t transportHz = fixture == Fixture::Hz120 ? 120u : 60u;
    std::error_code ec;
    std::filesystem::remove(logPath, ec);
    expect(!ec, "cannot clear stale presenter log");
    struct DrainFailureEnv {
        bool armed;
        ~DrainFailureEnv() { if (armed) SetEnvironmentVariableW(L"OBS_NR_TEST_FAIL_DRAIN_MS", nullptr); }
    } drainFailureEnv{drainFailure};
    if (drainFailure)
        expect(SetEnvironmentVariableW(L"OBS_NR_TEST_FAIL_DRAIN_MS", L"1") != FALSE, "arm drain failure fixture");
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", presenterPath.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", summaryOnly ? nullptr : logPath.c_str());
    if (summaryOnly) {
        const auto dir = std::filesystem::absolute(logPath).parent_path();
        expect(SetEnvironmentVariableW(L"TEMP", dir.c_str()) && SetEnvironmentVariableW(L"TMP", dir.c_str()),
            "isolate default presenter log from live OBS");
    }
    if (resync || summaryOnly || menuHold)
        SetEnvironmentVariableW(L"OBS_NR_VFG_TRACE", summaryOnly ? L"0" : L"1");
    if (!ab)
        SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", nullptr); // Verify auto-discovery of Veyra 2.1.9 runtime!

    const auto rtDir = Controller::find_runtime_dir();
    expect(dmlDefault || !rtDir.empty(), "Controller::find_runtime_dir() returned empty");

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    expect(SUCCEEDED(D3D11CreateDevice(hardware.selected.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &dev, &fl, &ctx)), "D3D11CreateDevice");

    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    expect(SUCCEEDED(dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)), "adapter");

    const ipc::PostScale request{1, mult == 2 ? 2u : mult == 3 ? 1u : 0u, 35, 1, 15, 100, mult == 3};
    const auto route = ipc::capture_plan(mult, {1920,1080}, {2560,1440}, postDml ? request : ipc::PostScale{});
    ipc::Shape shape{postDml ? route.work.width : hotfix || slow4x ? 2560u : wiring || split || scheduler || nrDedup ? 1280u : 1920u,
        postDml ? route.work.height : hotfix || slow4x ? 1440u : wiring || split || scheduler || nrDedup ? 720u : 1080u,
        DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
    shape.splitCompare = split;
    if (resync) shape.guides = {shape.width / 4, shape.height / 4};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = shape.width;
    td.Height = shape.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = shape.format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex;
    expect(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)), "CreateTexture2D");
    ComPtr<ID3D11Texture2D> motion;
    if (resync) {
        td.Width = shape.guides.width;
        td.Height = shape.guides.height;
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        const std::vector<uint32_t> zeros(static_cast<size_t>(td.Width) * td.Height, 0);
        const D3D11_SUBRESOURCE_DATA motionData{zeros.data(), td.Width * 4, 0};
        expect(SUCCEEDED(dev->CreateTexture2D(&td, &motionData, &motion)), "shared NR motion");
    }

    const auto mappingKey = LR"(Local\nr-vfg-smoke-)" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(mult) +
        (drainFailure ? L"-drain" : fractional ? L"-frac" : L"");
    ipc::Producer producer(dev.Get(), mappingKey, shape);
    LaunchOptions opts{};
    opts.adapterVendorId = hardware.vendor;
    if (!dmlDefault) opts.vfgPerfOptimized = 0;
    opts.multiplier = mult;
    opts.quality = quality;
    opts.monitorId = monitorId;
    opts.liveAnchor = slow4x;
    if (nrDedup) {
        opts.transportIntervalNs = 16'666'667;
        opts.dedupMode = static_cast<uint32_t>(resync ? DedupMode::Fixed60To30 : DedupMode::Auto);
        opts.hideFromCapture = 1;
    }
    if (scheduler) { opts.lowLatency = 0; opts.transportIntervalNs = 1'000'000'000 / transportHz; }
    opts.pacingRepair = wiring || ab;
    if (postDml) {
        opts.dedupMode = static_cast<uint32_t>(DedupMode::Adaptive60To30);
        opts.liveAnchor = opts.pacingRepair = 1;
        opts.hudLock = opts.borderGuard = opts.subtitleHold = opts.fgAntiFlicker = 1;
    }
    if (ab) opts.fpsOverlay = 0;
    opts.adaptiveFg = wiring;
    opts.adaptiveTargetFps = wiring ? 60u : 0u;
    Controller controller(opts);
    if (split) {
        controller.set_hud_lock(1);
        controller.set_pacing_repair(1);
        controller.set_adaptive_fg(1);
        controller.set_adaptive_target_fps(90);
    }

    const auto offer = producer.connect(controller.peer());
    expect(controller.offer(offer, shape, desc.AdapterLuid), "controller.offer");

    const DWORD waitHandshake = WaitForSingleObject(producer.control_event(), 10000);
    expect(waitHandshake == WAIT_OBJECT_0 && producer.status() == ipc::Status::Ok, "IPC handshake ready");
    if (parity || nrDedup || drainFailure || dmlDefault) wait_initialized(logPath, controller);

    std::vector<uint32_t> row(shape.width * 64, 0xFF2080FFu);
    std::vector<uint32_t> background;
    if (cadence || parity || menuHold) {
        background.resize(static_cast<size_t>(shape.width) * shape.height, 0xFF202020u);
        ctx->UpdateSubresource(tex.Get(), 0, nullptr, background.data(), shape.width * 4, 0);
    }
    const auto start = clock_ns();
    uint32_t last = UINT32_MAX, accepted = 0, repeated = 0;
    const uint32_t warmupCount = parity ? 16 : 0;
    constexpr uint32_t phaseFlip = 24;
    constexpr uint32_t lastMoving = 15, resume = 40; // Zero-based input ticks.
    // The explicit pre-hold boundary skips one IPC serial, not an input tick.
    const auto menuSerial = [](uint32_t tick) { return tick + (tick >= lastMoving ? 2u : 1u); };
    const uint32_t count = menuHold ? resume + 10 : slow4x ? 660 : summaryOnly ? 340 :
        parity ? (warmupCount + 120) : hotfix ? 360 : wiring ? 180 : cadence ? 96 : 45;
    uint64_t measureStartNs = 0;
    uint32_t nextUniqueTick = 0, jitterUnique = 0;
    struct InputSample { uint64_t target, arrival; bool repeat, accepted; };
    std::vector<InputSample> inputSamples;
    if (ab) inputSamples.reserve(count);
    HANDLE paceTimer = (parity || slow4x || menuHold)
        ? CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)
        : nullptr;
    struct TimerClose { HANDLE h; ~TimerClose() { if (h) CloseHandle(h); } } paceTimerGuard{paceTimer};
    for (uint32_t f = 0; f < count; ++f) {
        uint64_t jitterOffset = 0;
        if (jitter30 && f == nextUniqueTick) {
            if (f) ++jitterUnique;
            const auto phase = jitterUnique % 60;
            // At 60 Hz transport: 3 ticks then 1 tick, and two nearby 1-tick gaps.
            // During measurement delay the 3-tick original another 100 us.
            nextUniqueTick += f < 120 ? 2u : phase == 24 ? 3u :
                (phase == 25 || phase == 44 || phase == 45) ? 1u : 2u;
            if (f >= 120 && phase == 25) jitterOffset = 100'000;
        }
        const auto ts = start + uint64_t{f} * 1'000'000'000 / transportHz + jitterOffset;
        if (cadence || parity || menuHold) {
            while (clock_ns() < ts) {
                const auto rem = ts - (std::min)(ts, clock_ns());
                if (paceTimer) {
                    if (rem <= 300'000ULL) { YieldProcessor(); continue; }
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>((rem - 200'000ULL) / 100ULL);
                    if (SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE) &&
                        WaitForSingleObject(paceTimer, static_cast<DWORD>(rem / 1'000'000ULL + 2)) != WAIT_FAILED)
                        continue;
                }
                if (rem > 2'000'000) Sleep(1);
                else SwitchToThread();
            }
        }
        if (parity && f == warmupCount) {
            measureStartNs = clock_ns();
            std::printf("PARITY_WINDOW mult=%ux start_ns=%llu first_serial=%u last_serial=%u\n",
                mult, static_cast<unsigned long long>(measureStartNs), warmupCount + 1, count);
        }
        // NrFixedResync extends one picture to a third tick without an IPC gap.
        const uint32_t unique = jitter30 ? jitterUnique : menuHold ? (f < resume ? (std::min)(f, lastMoving) : f - (resume - lastMoving - 1)) :
            resync ? (f - (f >= phaseFlip ? 1u : 0u)) / 2 :
            wiring ? (f / 4 * 2 + (f % 4 != 0)) : cadence ? f * cadence / 60 : f;
        const bool repeat = unique == last;
        if (!repeat) {
            if ((cadence || parity || menuHold) && last != UINT32_MAX) {
                const uint32_t oldX = (last * 40) % (shape.width - 128);
                const D3D11_BOX oldBox{oldX, 200, 0, oldX + 64, 264, 1};
                ctx->UpdateSubresource(tex.Get(), 0, &oldBox, background.data(), 64 * 4, 0);
            }
            const uint32_t x = (unique * 40) % (shape.width - 128);
            const D3D11_BOX box{x, 200, 0, x + 64, 264, 1};
            ctx->UpdateSubresource(tex.Get(), 0, &box, row.data(), 64 * 4, 0);
        }
        if (nrDedup && !menuHold && repeat) {
            // Deliberately change a visible patch so pixel compare cannot
            // replace the assertion that the presenter honors NR provenance.
            const D3D11_BOX drift{1100, 350, 0, 1164, 414, 1};
            ctx->UpdateSubresource(tex.Get(), 0, &drift, row.data(), 64 * 4, 0);
        } else if (nrDedup && !menuHold && f) {
            const D3D11_BOX drift{1100, 350, 0, 1164, 414, 1};
            ctx->UpdateSubresource(tex.Get(), 0, &drift, background.data(), 64 * 4, 0);
        }
        last = unique;
        const auto now = clock_ns();
        ipc::FlowBundle flow{};
        if (resync) {
            const uint64_t serial = f + 1;
            const auto key = [&](uint64_t frame, uint64_t tick) {
                return ipc::FrameKey{0x51u, static_cast<uint32_t>(producer.generation()), frame, tick, 1, 2};
            };
            auto& pair = flow.pair;
            pair.owner = ipc::FlowOwner::NrOwned;
            pair.provenance = repeat ? ipc::FlowProvenance::DedupReused : ipc::FlowProvenance::Valid;
            pair.mvScaleX = pair.mvScaleY = 4.0f;
            pair.pairPrevTick = serial - 1;
            pair.pairCurrTick = serial;
            pair.reset = repeat;
            pair.hasSharedMv = !repeat;
            pair.currColor = key(serial, ts);
            pair.prevColor = serial > 1 ? key(serial - 1, start + uint64_t{f - 1} * 1'000'000'000 / transportHz) :
                key(0x1000, 0x1000ull * 16'666'667ull);
            flow.color = pair.currColor;
            if (!repeat) flow.motion = motion.Get();
        } else if (nrDedup && !menuHold) {
            flow.pair.owner = repeat ? ipc::FlowOwner::NrOwned : ipc::FlowOwner::ConsumerFallback;
            flow.pair.provenance = repeat ? ipc::FlowProvenance::DedupReused : ipc::FlowProvenance::Unknown;
        }
        // Seed the held picture as a fresh original. A late warm-up pair must
        // not leave the first identical tick responsible for establishing it.
        const bool discontinuity = menuHold ? f == lastMoving :
            !hotfix && !wiring && !parity && !nrDedup && cadence && f == 48;
        const auto pub = producer.publish(tex.Get(), ts, now, discontinuity,
            cadence || menuHold ? ts : 0, split ? tex.Get() : nullptr, 50, false, flow, route.post);
        expect(pub == ipc::Status::Ok || pub == ipc::Status::Dropped, "publish");
        if (ab) inputSamples.push_back({ts, now, repeat, pub == ipc::Status::Ok});
        if (resync && f <= phaseFlip + 4) expect(pub == ipc::Status::Ok, "phase flip fixture must not lose a transport tick");
        if (menuHold) expect(pub == ipc::Status::Ok, "menu hold fixture must not lose a transport tick");
        if (pub == ipc::Status::Ok) {
            ++accepted;
            if (repeat) ++repeated;
        }
        if (!cadence && !parity && !menuHold) Sleep(16);
    }
    if (parity || nrDedup) Sleep(300);

    controller.stop();
    Sleep(100);
    for (int i = 0; i < 60 && controller.alive(); ++i) Sleep(50);
    expect(!controller.alive(), "presenter still alive after stop");
    expect(producer.retire() == ipc::Status::Ok, "producer.retire");

    std::ifstream ifs(logPath);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    expect(content.find(dmlDefault ? "event=initialized backend=VFG DirectML" :
        "event=initialized backend=nvidia-vfg-native") != std::string::npos, "missing selected backend init");
    if (dmlDefault && !postDml) expect(content.find("event=dml_pair ") != std::string::npos &&
        content.find(" high=0 med=1 count=1") != std::string::npos &&
        content.find("fallback_1x") == std::string::npos && content.find("event=dml_unavailable") == std::string::npos,
        "default Medium DirectML execution");
    const auto events = [&](std::string_view name) {
        size_t c = 0, pos = 0;
        while ((pos = content.find(name, pos)) != std::string::npos) { ++c; pos += name.size(); }
        return c;
    };
    if (drainFailure) {
        expect(content.find("event=error message=presenter_drain_failed") != std::string::npos,
            "unconfirmed drain was not reported");
        expect(content.find("event=session_finished") != std::string::npos,
            "presenter did not finish after an unconfirmed drain");
        expect(content.find("event=shutdown_force_terminate") == std::string::npos,
            "unconfirmed drain was force-terminated");
        std::puts("PASS vfg_native_smoke: unconfirmed drain fails closed without TerminateProcess");
        return;
    }
    const auto subCount = events("event=present_vfg_subframe");
    const auto origCount = events("event=present_original");
    expect(events("event=error") == 0, "presenter logged an error");
    if (postDml) {
        expect(content.find("event=post_vfg work=1920x1080 target=swapchain mode=1") != std::string::npos &&
            content.find("event=offer mode=" + std::to_string(mult) + "x size=1920x1080") != std::string::npos &&
            content.find("fallback_1x") == std::string::npos && events("event=session_finished exit_reason=0 worker_result=0")==1,
            "native work and post scale on the actual presenter");
        expect(origCount >= 15 && subCount >= (mult - 1) * 15, "missing original or generated presents");
        if (mult == 4) {
            const auto at = content.rfind("event=vfg_frame_summary ");
            expect(at != std::string::npos && events("event=vfg_frame_summary ") >= 2, "missing steady 4x window");
            const auto line = content.substr(at, content.find('\n',at)-at);
            std::printf("%s\n", line.c_str());
            expect(line.find("drop_flow=0 resets=0 ") != std::string::npos &&
                std::stoul(line.substr(line.find("sub_ok=")+7)) >= 375, "4x flow, reset or cadence regression");
        }
        std::printf("PASS post VFG %ux originals=%zu generated=%zu\n", mult, origCount, subCount);
        return;
    }
    if (fractional) {
        expect(origCount > 0 && subCount > 0, "fractional presenter must deliver originals and subframes");
        std::printf("PASS vfg_native_fractional_presenter: originals=%zu subframes=%zu\n", origCount, subCount);
        return;
    }
    if (ab) {
        expect(content.find("pacing_repair=1 adaptive_fg=0") != std::string::npos, "missing pacing repair configuration");
        expect(content.find("fallback_1x") == std::string::npos, "backend fell back to 1x");
        std::printf("VFG_AB workload=%s mult=4 transport_hz=60 size=2560x1440 first_serial=121 last_serial=600 accepted=%u repeated=%u\n",
            jitter30 ? "jitter30" : "steady60", accepted, repeated);
        for (size_t i = 0; i < inputSamples.size(); ++i) {
            const auto& s = inputSamples[i];
            std::printf("INPUT serial=%zu target_ns=%llu arrival_ns=%llu repeat=%d accepted=%d\n",
                i + 1, static_cast<unsigned long long>(s.target), static_cast<unsigned long long>(s.arrival),
                s.repeat ? 1 : 0, s.accepted ? 1 : 0);
        }
        return;
    }
    if (measure) {
        // Same post-acquisition input serials on both executables, not two
        // independently aligned wall-clock summary windows. Log both drops
        // and output volume so dropping whole pairs cannot look like success.
        const auto field = [](const std::string& line, const char* key) {
            const auto at = line.find(key);
            expect(at != std::string::npos, "missing low-rate trace field");
            return std::stoull(line.substr(at + std::strlen(key)));
        };
        std::vector<uint64_t> latency, stageDelay;
        unsigned ok{}, late{}, busy{}, originalLate{}, pairDrop{}, overlaps{};
        unsigned lastPresented{};
        std::istringstream lines(content);
        for (std::string line; std::getline(lines, line);) {
            if (!line.starts_with("event=") || line.find(" b=") == std::string::npos) continue;
            const auto b = field(line, " b=");
            const bool original = line.starts_with("event=present_original ");
            if (original) lastPresented = static_cast<unsigned>(b);
            if (b < 301 || b > 600) continue;
            if (original || line.starts_with("event=stage_queued ")) {
                const auto delta = field(line, " qpc_ns=") - field(line, " b_arrival_ns=");
                if (original) latency.push_back(delta);
                else {
                    stageDelay.push_back(delta);
                    if (field(line, " a=") > lastPresented) ++overlaps;
                }
            } else if (line.starts_with("event=present_vfg_subframe ")) ++ok;
            else if (line.starts_with("event=drop_vfg_subframe_late ")) ++late;
            else if (line.starts_with("event=drop_vfg_present_busy ")) ++busy;
            else if (line.starts_with("event=drop_original_late ")) ++originalLate;
            else if (line.starts_with("event=drop_vfg_")) ++pairDrop;
        }
        expect(latency.size() >= 100 && stageDelay.size() >= 100 && ok > 250, "insufficient low-rate measurement samples");
        std::sort(latency.begin(), latency.end());
        std::sort(stageDelay.begin(), stageDelay.end());
        const auto msAt = [](const auto& v, size_t percentile) {
            return static_cast<double>(v[(v.size() * percentile + 99) / 100 - 1]) / 1e6;
        };
        std::printf("VFG_30HZ_4X first_serial=301 last_serial=600 originals=%zu staged=%zu sub_ok=%u sub_late=%u "
            "sub_busy=%u drop_orig_late=%u pair_drop=%u stage_before_predecessor_original=%u "
            "arrival_to_original_p50_ms=%.3f arrival_to_original_p95_ms=%.3f arrival_to_original_max_ms=%.3f "
            "arrival_to_stage_p50_ms=%.3f arrival_to_stage_p95_ms=%.3f\n", latency.size(), stageDelay.size(), ok, late,
            busy, originalLate, pairDrop, overlaps, msAt(latency, 50), msAt(latency, 95), msAt(latency, 100),
            msAt(stageDelay, 50), msAt(stageDelay, 95));
        return;
    }
    if (menuHold) {
        struct Tick {
            unsigned same{}, original{}, repeat{}, synthetic{}, discontinuity{};
            unsigned long samePrev{}, syntheticPrev{};
        };
        std::vector<Tick> ticks(menuSerial(count - 1) + 1);
        for (std::istringstream in(content); in.good();) {
            std::string line;
            std::getline(in, line);
            const bool same = line.starts_with("event=repeat_input ");
            const bool original = line.starts_with("event=present_original ");
            const bool repeat = line.starts_with("event=present_repeat_original ");
            const bool synthetic = line.starts_with("event=present_vfg_subframe ");
            const bool discontinuity = line.starts_with("event=drop_vfg_discontinuity ");
            if (!same && !original && !repeat && !synthetic && !discontinuity) continue;
            const auto serial = std::stoul(line.substr(line.find(" b=") + 3));
            expect(serial > 0 && serial < ticks.size() && serial != lastMoving + 1,
                "menu hold trace has a valid input serial");
            auto& tick = ticks[serial];
            if (same) {
                ++tick.same;
                tick.samePrev = std::stoul(line.substr(line.find(" a=") + 3));
            }
            if (original) ++tick.original;
            if (repeat) ++tick.repeat;
            if (discontinuity) ++tick.discontinuity;
            if (synthetic) {
                ++tick.synthetic;
                tick.syntheticPrev = std::stoul(line.substr(line.find(" a=") + 3));
            }
        }
        const auto seed = menuSerial(lastMoving);
        expect(ticks[seed].original == 1 && ticks[seed].discontinuity == 1 && !ticks[seed].synthetic,
            "menu hold fixture must establish its anchor independently of warm-up");
        for (uint32_t f = lastMoving + 1; f < resume; ++f) {
            const auto elapsed = uint64_t{f} * 1'000'000'000 / transportHz -
                uint64_t{lastMoving} * 1'000'000'000 / transportHz;
            const auto& tick = ticks[menuSerial(f)];
            expect(tick.same == 1 && tick.samePrev == seed && !tick.original && !tick.synthetic,
                "identical menu tick must stay deduplicated against the seeded original");
            expect(tick.repeat == (elapsed >= 120'000'000 ? 1u : 0u),
                "menu must present exactly once per input tick at or after 120ms, and never earlier");
        }
        const auto& first = ticks[menuSerial(resume)];
        const auto& next = ticks[menuSerial(resume + 1)];
        expect(first.discontinuity == 1 && first.original == 1 && !first.repeat && !first.synthetic,
            "first changed frame must present only the reset original");
        expect(next.original == 1 && next.synthetic == 1 && next.syntheticPrev == menuSerial(resume),
            "the following input must interpolate from the new original, not the pre-hold anchor");
        std::printf("PASS VFG menu hold: 60Hz repeats and immediate interpolation recovery\n");
        return;
    }
    if (resync) {
        const auto has = [&](std::string_view event, uint32_t serial) {
            for (std::istringstream in(content); in.good();) {
                std::string line;
                std::getline(in, line);
                if (line.starts_with("event=" + std::string(event) + " ") &&
                    line.find(" b=" + std::to_string(serial) + " ") != std::string::npos) return true;
            }
            return false;
        };
        expect(has("present_original", phaseFlip - 1) && has("repeat_input", phaseFlip),
            "fixture locks to original 30fps phase");
        expect(has("repeat_input", phaseFlip + 1) && has("present_original", phaseFlip + 2) &&
            has("repeat_input", phaseFlip + 3) && has("present_original", phaseFlip + 4),
            "Fixed60To30 must suppress NR held ticks and present the new phase within one pair");
        expect(!has("drop_vfg_flow_unavailable", phaseFlip + 1) && !has("drop_vfg_flow_unavailable", phaseFlip + 2) &&
            !has("drop_vfg_flow_unavailable", phaseFlip + 4) && has("present_vfg_subframe", phaseFlip + 4),
            "shared NR motion resumes interpolation on the corrected phase");
        std::printf("PASS VFG NR Fixed resync flip_serial=%u first_corrected_original=%u\n", phaseFlip + 1, phaseFlip + 2);
        return;
    }
    if (summaryOnly) {
        expect(events("event=session_finished exit_reason=0 worker_result=0") == 1,
            "summary requires one clean presenter shutdown");
        const auto position = content.rfind("event=vfg_frame_summary ");
        expect(position != std::string::npos && events("event=vfg_frame_summary ") == (slow4x ? 2u : 1u),
            "default log emits complete 5s NativeVfg windows, including a post-acquisition window for 4x");
        const auto line = content.substr(position, content.find('\n', position) - position);
        unsigned long long window{}, originals{}, held{}, decimated{}, subOk{}, subLate{}, subBusy{}, dropLate{}, dropFlow{}, resets{};
        double fps{};
        expect(sscanf_s(line.c_str(), "event=vfg_frame_summary window_ms=%llu backend=nvidia-vfg-native originals=%llu repeats=%llu "
            "decimated=%llu sub_ok=%llu sub_late=%llu sub_busy=%llu drop_orig_late=%llu drop_flow=%llu resets=%llu content_fps=%lf",
            &window, &originals, &held, &decimated, &subOk, &subLate, &subBusy, &dropLate, &dropFlow, &resets, &fps) == 11 &&
            window >= 5000 && window < 6000 && originals > 100 && held > 100 && decimated == 0 && subOk > 0 &&
            dropFlow == 0 && fps >= 28.5 && fps <= 31.5 && origCount == 0 && subCount == 0,
            "default summary reports measured presentations and repeats without frame tracing");
        if (slow4x) {
            expect(content.find("size=2560x1440 quality=1 ") != std::string::npos &&
                content.find("batch_capacity=1") != std::string::npos, "1440p Medium 4x GPU fixture initialized");
            const auto tail = line.find(" tail_enqueues=");
            expect(tail != std::string::npos && std::stoull(line.substr(tail + std::strlen(" tail_enqueues="))) > 0,
                "locked 30 Hz must enqueue a successor before its predecessor's original");
            if (!(subOk >= originals * 5 / 2 && subLate <= 3 && dropLate == 0 && resets == 0))
                throw std::runtime_error("30 Hz 4x missed timing limits: " + line);
        }
        std::printf("PASS VFG Native default summary: %s\n", line.c_str());
        return;
    }
    if (nrDedup) {
        const auto position = content.rfind("[content-dedup]");
        expect(position != std::string::npos, "missing presenter content-rate summary");
        const auto summary = content.substr(position, content.find('\n', position) - position);
        const auto at = summary.find("content_fps=");
        expect(at != std::string::npos && summary.find("mode=1 ") != std::string::npos &&
            summary.find("flow_unavailable=0") != std::string::npos, "Auto dedup without unavailable-flow ticks");
        const auto fps = std::stod(summary.substr(at + 12));
        const auto repeats = events("event=repeat_input ");
        expect(fps >= cadence - 1.5 && fps <= cadence + 1.5 && repeats >= repeated * 9 / 10 &&
            origCount > 15, "the presenter must count unique content rather than 60 transport FPS");
        std::printf("PASS VFG NR Auto target=%u %s\n", cadence, summary.c_str());
        return;
    }
    if (parity) {
        // 4x keeps one pair in flight so its ~4.2 ms subframe windows are not
        // queued behind a second pair's staging/enqueue; 2x keeps both banks.
        const auto depth = mult == max_multiplier ? "batch_capacity=1" : "batch_capacity=2";
        expect(content.find(depth) != std::string::npos, mult == max_multiplier ?
            "4x initialized with more than one pair in flight" : "2x lost its two-bank initialization");
        if (mult == max_multiplier) {
            std::istringstream lines(content);
            for (std::string line; std::getline(lines, line);) {
                if (!line.starts_with("event=pair_admitted ")) continue;
                const auto at = line.find(" depth=");
                expect(at != std::string::npos && line.compare(at + 7, 1, "1") == 0 &&
                    (at + 8 == line.size() || line[at + 8] == ' '), "a 4x admission queued a second pair");
            }
        }
    }
    if (split) {
        std::map<std::string, std::string> ingress;
        unsigned originals = 0, repeats = 0, mismatched = 0, wrongRepeat = 0;
        std::istringstream lines(content);
        for (std::string line; std::getline(lines, line);) {
            const bool input = line.starts_with("event=input ");
            const bool original = line.starts_with("event=present_original ");
            const bool repeat = line.starts_with("event=present_repeat_split ");
            if (!input && !original && !repeat) continue;
            const auto key = line.find("generation=");
            const auto keyEnd = line.find(" b_qpc_ns=");
            const auto values = line.find("eff_mult=");
            expect(key != std::string::npos && keyEnd > key && keyEnd != std::string::npos &&
                values != std::string::npos, "frame identity and A/B fields");
            const auto id = line.substr(key, keyEnd - key);
            const auto snapshot = line.substr(values);
            if (input) {
                expect(ingress.emplace(id, snapshot).second, "one input per frame");
                continue;
            }
            expect(line.find(" present_id=0 ") == std::string::npos, "observed actual present");
            originals += original;
            repeats += repeat;
            if (const auto it = ingress.find(id); it == ingress.end() || it->second != snapshot) ++mismatched;
            const auto flags = "hud_lock=1 shot_cut=0 pacing_repair=1 adaptive_fg=1 adaptive_target_fps=90";
            if (repeat && (!snapshot.starts_with("eff_mult=1 pacing_shift_ns=0 ") ||
                snapshot.find(flags) == std::string::npos)) ++wrongRepeat;
            if (original) expect(snapshot.find(flags) != std::string::npos, "original reports applied live flags");
        }
        std::printf("split telemetry originals=%u repeats=%u mismatched=%u wrong_repeat=%u\n",
            originals, repeats, mismatched, wrongRepeat);
        expect(originals && repeats && !mismatched && !wrongRepeat, "input and real split/original presents share actual frame telemetry");
    }
    if (wiring) {
        bool repaired = false, adaptivePair = false;
        std::istringstream lines(content);
        for (std::string line; std::getline(lines, line);) {
            if (line.starts_with("event=present_original ")) {
                constexpr std::string_view key = "pacing_shift_ns=";
                const auto shift = line.find(key);
                if (shift != std::string::npos && std::stoll(line.substr(shift + key.size())) != 0) repaired = true;
            }
            if (line.starts_with("event=stage_queued ") && line.find("eff_mult=2 ") != std::string::npos)
                adaptivePair = true;
        }
        expect(repaired && adaptivePair, "transport cadence repair and adaptive 2x pair reach the actual presenter");
    }
    if (cadence)
        std::printf("CADENCE hz=%u accepted=%u duplicate_writes=%u\n", cadence, accepted, repeated);
    if (scheduler) {
        expect(content.find("batch_capacity=2") != std::string::npos, "native two-bank initialization");
        const auto value = [](const std::string& line, std::string_view key) {
            const auto pos = line.find(key);
            expect(pos != std::string::npos, "missing frame metric");
            return std::stoull(line.substr(pos + key.size()));
        };
        std::map<uint64_t, size_t> staged, presented;
        std::vector<uint64_t> times;
        std::istringstream lines(content);
        size_t order = 0;
        for (std::string line; std::getline(lines, line); ++order) {
            const bool stage = line.starts_with("event=stage_queued "), original = line.starts_with("event=present_original ");
            if (!stage && !original && !line.starts_with("event=present_vfg_subframe ")) continue;
            const auto serial = value(line, " b=");
            if (stage) {
                if (value(line, " a=") + 1 == serial) staged.emplace(serial, order);
            } else {
                if (original) presented.emplace(serial, order);
                if (serial > warmupCount) times.push_back(value(line, " qpc_ns="));
            }
        }
        uint64_t predecessor = 0;
        for (const auto& [b, stage] : staged) {
            if (staged.contains(b + 1) && presented.contains(b) && stage < staged.at(b + 1) && staged.at(b + 1) < presented.at(b)) {
                predecessor = b;
                break;
            }
        }
        if (fixture == Fixture::Batch) {
            expect(predecessor != 0, "a chained N+1 must be staged before presenting original N");
            std::printf("BATCH batch_capacity=2 stage_queued_b=%llu order=%zu before_present_original_b=%llu order=%zu\n",
                predecessor + 1, staged.at(predecessor + 1), predecessor, presented.at(predecessor));
        } else {
            expect(content.find("event=cadence_locked period_ns=8333333") != std::string::npos && times.size() >= 2,
                "120 Hz content cadence must lock");
            const double hz = double(times.size() - 1) * 1e9 / double(times.back() - times.front());
            expect(hz > 216 && hz < 264 && times.size() >= 216, "measured 120 Hz originals plus one synthetic per period");
            std::printf("120FPS transport_hz=120 eff_mult=2 period_ns=8333333 measured_presents=%zu output_hz=%.2f\n", times.size(), hz);
        }
    }
    if (hotfix) {
        const auto mode = static_cast<unsigned>(quality);
        expect(content.find("size=2560x1440 quality=" + std::to_string(mode) + " ") != std::string::npos,
            "wrong resolution or mode in presenter");
        std::printf("HOTFIX quality=%u late=%zu pair_late=%zu busy=%zu original_late=%zu synthetic=%zu original=%zu\n", mode,
            events("event=drop_vfg_subframe_late"), events("event=drop_vfg_pair_late"),
            events("event=drop_vfg_present_busy"), events("event=drop_original_late"), subCount, origCount);
    }
    expect(subCount >= (mult - 1) * 5, "insufficient VFG interpolated subframes presented");
    expect(origCount >= 5, "insufficient original frames presented");
    std::printf("PASS vfg_native_smoke multiplier=%ux subframes=%zu originals=%zu\n", mult, subCount, origCount);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        expect(argc >= 3, "missing presenter or log directory");
        if (!hardware.select(argc, argv)) return 77;
        postDml = argc == 4 && std::wstring_view(argv[3]) == L"--post-dml";
        dmlDefault = postDml || (argc == 4 && std::wstring_view(argv[3]) == L"--dml-default");
        const bool cadence = argc == 4 && std::wstring_view(argv[3]) == L"--cadence";
        const bool wiring = argc == 4 && std::wstring_view(argv[3]) == L"--pacing-adaptive";
        const bool split = argc == 4 && std::wstring_view(argv[3]) == L"--split-telemetry";
        const bool hotfix = argc == 4 && std::wstring_view(argv[3]) == L"--1440p-4x";
        const bool high = argc == 4 && std::wstring_view(argv[3]) == L"--1440p-4x-high";
        const bool parity = argc >= 4 && std::wstring_view(argv[3]) == L"--parity";
        const bool batch = argc == 4 && std::wstring_view(argv[3]) == L"--batch-capacity-2";
        const bool hz120 = argc == 4 && std::wstring_view(argv[3]) == L"--120fps-2x";
        const bool nrDedup = argc == 4 && std::wstring_view(argv[3]) == L"--nr-auto-dedup";
        const bool resync = argc == 4 && std::wstring_view(argv[3]) == L"--nr-fixed-resync";
        const bool summary = argc == 4 && std::wstring_view(argv[3]) == L"--frame-summary";
        const bool slow4x = argc == 4 && std::wstring_view(argv[3]) == L"--30fps-1440p-4x";
        const bool measure = argc == 4 && std::wstring_view(argv[3]) == L"--30fps-1440p-4x-measure";
        const bool jitter30 = argc == 4 && std::wstring_view(argv[3]) == L"--jitter30-4x-measure";
        const bool steady60 = argc == 4 && std::wstring_view(argv[3]) == L"--steady60-4x-measure";
#ifdef OBS_NR_VFG_QA_ACTION
        constexpr bool allowPrimary = false;
#else
        const bool allowPrimary = (argc == 4 && std::wstring_view(argv[3]) == L"--allow-primary") ||
            (parity && argc == 5 && std::wstring_view(argv[4]) == L"--allow-primary");
#endif
        const bool fractionalPresenter = argc == 4 && std::wstring_view(argv[3]) == L"--fractional-presenter";
        expect(argc == 3 || dmlDefault || cadence || wiring || split || hotfix || high || batch || hz120 || nrDedup || resync || summary || slow4x || measure || jitter30 || steady60 || fractionalPresenter ||
            (parity && (argc == 4 || allowPrimary)) || (allowPrimary && argc == 4),
            "usage: vfg_native_smoke_tests <presenter.exe> <log_dir> [--cadence|--pacing-adaptive|--split-telemetry|--1440p-4x|--1440p-4x-high|--parity [--allow-primary]|--allow-primary]");
        const std::wstring presenter = argv[1];
        const std::filesystem::path logDir = argv[2];
        const auto monId = secondary_monitor_id();
        if (dmlDefault) {
            std::filesystem::create_directories(logDir);
            if (postDml) {
                const auto dir = std::filesystem::absolute(logDir);
                expect(SetEnvironmentVariableW(L"TEMP", dir.c_str()) && SetEnvironmentVariableW(L"TMP", dir.c_str()) &&
                    SetEnvironmentVariableW(L"OBS_NR_VFG_TRACE", L"1"), "isolate post VFG trace");
                for (unsigned m : {2u,3u,4u})
                    run_multiplier(m, presenter, (dir / (std::to_wstring(m)+L"x.log")).wstring(), monId, 30);
                return 0;
            }
            run_multiplier(2, presenter, (logDir / L"default.log").wstring(), monId, 60);
            return 0;
        }
        expect(allowPrimary || !monId.empty(), "no active secondary display");
        expect(SetEnvironmentVariableW(L"OBS_NR_VFG_QA_MONITOR", monId.empty() ? nullptr : monId.c_str()) != FALSE,
            "set QA monitor override");
        if (jitter30 || steady60) {
            const auto dir = std::filesystem::absolute(logDir);
            std::filesystem::create_directories(dir);
            expect(SetEnvironmentVariableW(L"TEMP", dir.c_str()) && SetEnvironmentVariableW(L"TMP", dir.c_str()),
                "isolate A/B presenter TEMP");
            run_multiplier(4, presenter, (dir / L"obs-nr-vfg-presenter.log").wstring(), monId,
                jitter30 ? 30u : 60u, Quality::Medium, jitter30 ? Fixture::Jitter30Measure : Fixture::Steady60Measure);
            return 0;
        }
        if (resync || summary || slow4x || measure) {
            std::filesystem::create_directories(logDir);
            run_multiplier(slow4x || measure ? 4 : 2, presenter, (logDir / (resync ? L"nr-fixed-resync.log" : L"obs-nr-vfg-presenter.log")).wstring(),
                monId, 30, Quality::Medium, measure ? Fixture::LowRateMeasurement : resync ? Fixture::NrFixedResync : Fixture::FrameSummary);
            return 0;
        }
        if (nrDedup) {
            std::filesystem::create_directories(logDir);
            for (const auto fps : {30u, 40u})
                run_multiplier(2, presenter, (logDir / (L"nr-auto-" + std::to_wstring(fps) + L".log")).wstring(),
                    monId, fps, Quality::Medium, Fixture::NrAutoDedup);
            run_multiplier(2, presenter, (logDir / (L"menu-hold-" + std::to_wstring(GetCurrentProcessId()) + L".log")).wstring(),
                monId, 0, Quality::Medium, Fixture::MenuHold);
            return 0;
        }
        if (batch || hz120) {
            std::filesystem::create_directories(logDir);
            run_multiplier(2, presenter, (logDir / (batch ? L"batch-capacity-2.log" : L"120fps-2x.log")).wstring(),
                monId, 0, Quality::Medium, batch ? Fixture::Batch : Fixture::Hz120);
            return 0;
        }
        if (parity) {
            std::filesystem::create_directories(logDir);
            run_multiplier(2, presenter, (logDir / L"parity-2x.log").wstring(), monId, 0, Quality::Medium, Fixture::Parity);
            run_multiplier(4, presenter, (logDir / L"parity-4x.log").wstring(), monId, 0, Quality::Medium, Fixture::Parity);
            return 0;
        }
        if (fractionalPresenter) {
            std::filesystem::create_directories(logDir);
            run_multiplier(2, presenter, (logDir / L"fractional-presenter.log").wstring(), monId, 0, Quality::Medium, Fixture::Fractional);
            return 0;
        }
        if (split) {
            std::filesystem::create_directories(logDir);
            run_multiplier(2, presenter, (logDir / L"native-split-telemetry.log").wstring(), monId, 30,
                Quality::Medium, Fixture::SplitTelemetry);
            run_multiplier(2, presenter, (logDir / L"drain-failure.log").wstring(), monId, 0,
                Quality::Medium, Fixture::DrainFailure);
            return 0;
        }
        if (wiring) {
            run_multiplier(4, presenter, (logDir / L"pacing-adaptive.log").wstring(), monId, 30, Quality::Medium, Fixture::PacingAdaptive);
            return 0;
        }
        if (high) {
            run_multiplier(4, presenter, (logDir / L"1440p-4x-mode-2.log").wstring(), monId, 60, Quality::High, Fixture::Hotfix);
            return 0;
        }
        if (hotfix) {
            for (const auto quality : {Quality::Medium, Quality::Low})
                run_multiplier(4, presenter, (logDir / (L"1440p-4x-mode-" +
                    std::to_wstring(static_cast<unsigned>(quality)) + L".log")).wstring(), monId, 60, quality, Fixture::Hotfix);
            return 0;
        }
        if (cadence) {
            for (const auto hz : {30u, 40u, 60u})
                run_multiplier(2, presenter, (logDir / (L"cadence-" + std::to_wstring(hz) + L".log")).wstring(), monId, hz);
            return 0;
        }
        run_multiplier(2, presenter, (logDir / L"smoke-2x.log").wstring(), monId);
        run_multiplier(3, presenter, (logDir / L"smoke-3x.log").wstring(), monId);
        run_multiplier(4, presenter, (logDir / L"smoke-4x.log").wstring(), monId);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_native_smoke: %s\n", e.what());
        return 1;
    }
}
