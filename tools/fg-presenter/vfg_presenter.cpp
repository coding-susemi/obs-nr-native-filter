// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg.h"
#include "vfg_gpu_present.h"
#include "vfg_pair_layout.h"
#include "vfg_cuda_slice_guard.h"
#include "vfg_display_locked_pacing.h"
#include "vfg_scanout_telemetry.h"
#include "vfg_live_timing.h"
#include "vfg_content_dedup.h"
#include "vfg_capture_half_rate.h"
#include "vfg_deadline_wait.h"
#include "vfg_recovery_budget.h"
#include "vfg_gpu_overload_guard.h"
#ifdef OBS_NR_HAS_VFG_DML
#include "fg_dml_model.h"
#include "vfg_dml_backend.h"
#endif
#ifdef OBS_NR_HAS_RIFE_TRT
#include "rife_trt_backend.h"
#endif
#include "fg_dlssg_admission.h"
#include "vfg_dlssg_backend.h"
#include "vfg_adaptive_fg.h"
#include "vfg_cadence.h"
#include "vfg_generation_scope.h"
#include "vfg_hud.h"
#include "vfg_live_anchor.h"
#include "vfg_pacing_repair.h"
#include "vfg_reflex.h"
#include "vfg_trace.h"
#include "xefg_presenter.h"
#include "xefg_runtime.h"
#include <mmsystem.h>
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <exception>
#include <filesystem>
#include <fcntl.h>
#include <io.h>
#include <intrin.h>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace nr::fg::vfg {
namespace {
LONG64 state(Session& view) { return InterlockedCompareExchange64(&view.state, 0, 0); }

struct DrainFailure final : std::runtime_error {
    DrainFailure() : std::runtime_error("presenter_drain_failed") {}
};

struct MonitorPick {
    wchar_t wantedId[128]{};
    HMONITOR handle{};
    MONITORINFOEXW info{};
    unsigned matches{};
    bool cloned{};
    HMONITOR fallbackNonPrimary{};
    MONITORINFOEXW fallbackNonPrimaryInfo{};
    HMONITOR fallbackPrimary{};
    MONITORINFOEXW fallbackPrimaryInfo{};
};

BOOL CALLBACK enum_monitors(HMONITOR monitor, HDC, LPRECT, LPARAM data)
{
    auto& target = *reinterpret_cast<MonitorPick*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return FALSE;
    const bool isPrimary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    if (isPrimary && !target.fallbackPrimary) {
        target.fallbackPrimary = monitor;
        target.fallbackPrimaryInfo = info;
    } else if (!isPrimary && !target.fallbackNonPrimary) {
        target.fallbackNonPrimary = monitor;
        target.fallbackNonPrimaryInfo = info;
    }
    if (target.wantedId[0]) {
        unsigned active = 0, matches = 0;
        for (DWORD index = 0;; ++index) {
            DISPLAY_DEVICEW device{};
            device.cb = sizeof(device);
            if (!EnumDisplayDevicesW(info.szDevice, index, &device, EDD_GET_DEVICE_INTERFACE_NAME)) break;
            if (!(device.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
            ++active;
            if (_wcsicmp(device.DeviceID, target.wantedId) == 0) ++matches;
        }
        if (matches) {
            target.matches += matches;
            target.cloned |= active != 1;
            target.handle = monitor;
            target.info = info;
        }
    }
    return TRUE;
}

constexpr uint64_t ms = 1000000;
constexpr UINT reveal = WM_APP + 1;
constexpr UINT syncAffinity = WM_APP + 2;
constexpr UINT workerFinished = WM_APP + 3;
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// The official XeFG runtime lives in the session-provided directory or beside
// the presenter. An empty session path selects <exe>/xess-fg.
std::wstring xefg_directory(const Session& s)
{
    if (s.xessRuntimeDir[0]) return s.xessRuntimeDir;
    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(ARRAYSIZE(image)));
    if (!length || length >= ARRAYSIZE(image)) return {};
    return (std::filesystem::path(image).parent_path() / L"xess-fg").wstring();
}

#ifdef OBS_NR_HAS_RIFE_TRT
std::filesystem::path rife_directory()
{
    wchar_t envBuf[32768]{};
    if (const DWORD n = GetEnvironmentVariableW(L"OBS_NR_RIFE_DIR", envBuf, ARRAYSIZE(envBuf)); n && n < ARRAYSIZE(envBuf))
        return std::filesystem::path(envBuf);
    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(ARRAYSIZE(image)));
    if (length && length < ARRAYSIZE(image)) {
        const auto nextToExe = std::filesystem::path(image).parent_path() / L"rife";
        if (std::filesystem::exists(nextToExe / L"rife-engines.json")) return nextToExe;
        const auto parentRife = std::filesystem::path(image).parent_path().parent_path() / L"rife";
        if (std::filesystem::exists(parentRife / L"rife-engines.json")) return parentRife;
    }
    return {};
}

std::filesystem::path trt_bin_directory()
{
    wchar_t envBuf[32768]{};
    if (const DWORD n = GetEnvironmentVariableW(L"OBS_NR_TRT_BIN", envBuf, ARRAYSIZE(envBuf)); n && n < ARRAYSIZE(envBuf))
        return std::filesystem::path(envBuf);
    return {};
}
#endif

struct Feed {
    Session& view;
    HANDLE parent;
    HWND window;
    FILE* log;
    const wchar_t* runtime;
    uint32_t cliMultiplier;
    uint32_t hudScale;
    struct SplitState& split;
    std::atomic_uint64_t heartbeat{clock_ns()};
    std::atomic_int result{-1};
    std::atomic_bool initializing{true};
    std::atomic<LONG> pendingAffinityLog{-1};
    TraceSink trace;
    bool stopped() { return state(view) < 0 || WaitForSingleObject(parent, 0) != WAIT_TIMEOUT; }
    bool active() { return state(view) == 1 && !stopped(); }
    void beat() { heartbeat.store(clock_ns()); }
};

struct SplitState {
    std::mutex mutex;
    Session* session{};
    std::atomic_uint64_t displayEpoch{};
    bool enabled{}, dragging{}, initialized{}, overridden{}, swap{};
    uint32_t observed{50}, percent{50};

    void reset(bool on) {
        std::lock_guard lock(mutex);
        enabled = on;
        dragging = initialized = overridden = swap = false;
        observed = percent = 50;
    }
    uint32_t update(uint32_t value, bool swapSides) {
        std::lock_guard lock(mutex);
        value = std::min(value, 100u);
        if (!initialized || value != observed) {
            observed = value;
            initialized = true;
            overridden = false;
        }
        if (!overridden) percent = observed;
        swap = swapSides;
        return percent;
    }
    bool swapped() {
        std::lock_guard lock(mutex);
        return swap;
    }
    uint32_t current() {
        std::lock_guard lock(mutex);
        return percent;
    }
};

struct FaultGuard {
    Session& view;
    ~FaultGuard() { if (std::uncaught_exceptions() > 0) stamp_exit_reason(view, ExitReason::Fault); }
};

DWORD fixture_ms(const Session& s, const wchar_t* name)
{
    if (s.launchEpoch != 1 && wcscmp(name, L"OBS_NR_TEST_STALL_TEARDOWN_MS")) return 0;
    wchar_t value[8]{};
    const auto n = GetEnvironmentVariableW(name, value, ARRAYSIZE(value));
    if (!n || n >= ARRAYSIZE(value)) return 0;
    wchar_t* end{};
    const auto delay = wcstoul(value, &end, 10);
    return *end ? 0 : std::min(delay, 30'000ul);
}

struct LogWriteScope {
    Session& view;
    explicit LogWriteScope(Session& v) noexcept : view(v) { InterlockedIncrement(&view.logWriteInFlight); }
    ~LogWriteScope() { InterlockedDecrement(&view.logWriteInFlight); }
};

double window_refresh(HWND window) noexcept
{
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return 0;
    return query_monitor_refresh_hz(monitor.szDevice);
}

struct PairTelemetry {
    uint32_t multiplier{1};
    int64_t shiftNs{};
    bool hudLock{}, shotCut{}, pacingRepair{}, adaptiveFg{};
    LONG adaptiveTargetFps{};
    unsigned shotSlot{};
};

template<class... Fields>
void write_trace(Feed& f, bool force, const char* format, Fields... fields)
{
    if (!force && !f.trace.enabled) return;
    char line[640];
    const int len = snprintf(line, sizeof(line), format, fields...);
    if (len > 0) {
        const int bytes = std::min<int>(len, static_cast<int>(sizeof(line) - 1));
        const LogWriteScope ioScope{f.view};
        (void)f.trace.send(line, bytes, force);
    }
}

template<class... Fields>
void trace(Feed& f, const char* format, Fields... fields)
{
    write_trace(f, false, format, fields...);
}

template<class... Fields>
void trace_event(Feed& f, const char* format, Fields... fields)
{
    write_trace(f, true, format, fields...);
}

void record(Feed& f, const char* kind, const ipc::Frame& b, const ipc::Frame* a, UINT id,
    const PairTelemetry& telemetry, uint64_t workNs = 0, uint64_t eventNs = 0)
{
    const auto q = [](uint64_t n) { return static_cast<unsigned long long>(n); };
    trace(f,
        "event=%s generation=%llu b=%llu b_qpc_ns=%llu b_arrival_ns=%llu b_obs_tick=%llu a=%llu a_qpc_ns=%llu present_id=%u qpc_ns=%llu work_ns=%llu eff_mult=%u pacing_shift_ns=%lld hud_lock=%d shot_cut=%d pacing_repair=%d adaptive_fg=%d adaptive_target_fps=%ld shot_slot=%u\n",
        kind, q(b.generation), q(b.serial), q(b.timestampNs), q(b.arrivalNs), q(b.obsTick), q(a ? a->serial : 0),
        q(a ? a->timestampNs : 0), id, q(eventNs ? eventNs : clock_ns()), q(workNs), telemetry.multiplier,
        static_cast<long long>(telemetry.shiftNs), telemetry.hudLock, telemetry.shotCut,
        telemetry.pacingRepair, telemetry.adaptiveFg, telemetry.adaptiveTargetFps, telemetry.shotSlot);
}

struct PendingPair {
    ContentFrame prevFrame, currFrame;
    PairTelemetry telemetry;
    CadencePlan plan;
    uint64_t deadlineNs{}, fid{}, hudEpoch{}, extraNs{};
    std::optional<FgPairTicket> ticket{};
    unsigned nextSub{1}, shotParity{};
    uint64_t stageStart{}, readyAfter{};
    bool stretched{}, learn{}, originalFallback{};
    bool repeat{}, discontinuity{};
    // Repeats own a presentation slot, never the unique-content anchor.
    const ContentFrame& anchor() const { return repeat ? prevFrame : currFrame; }
    uint64_t due() const {
        return ticket && nextSub <= ticket->lastSubmittedSub ? plan.target(nextSub) : plan.originalNs;
    }
};

struct HalfRate {
    std::optional<uint64_t> lastNew, first;
    std::optional<uint64_t> duplicatePass, inversePair;
    bool rephaseOnNextNew{};
    bool skip(DedupMode mode, uint64_t serial, bool same, bool nrDedupReused) {
        if (mode != DedupMode::Adaptive60To30 && mode != DedupMode::Fixed60To30) {
            first.reset();
            duplicatePass.reset();
            inversePair.reset();
            if (!same) lastNew = serial;
            return same;
        }
        if (mode == DedupMode::Fixed60To30) same |= nrDedupReused;
        if (!first && same && lastNew && serial - *lastNew == 1) first = lastNew;
        const bool second = first && (serial - *first) % 2 == 1;
        if (mode == DedupMode::Adaptive60To30 && second && !same) first.reset();
        if (mode == DedupMode::Fixed60To30 && first) {
            if (!second) {
                duplicatePass = same ? std::optional{serial} : std::nullopt;
                // An original on the pass slot, followed by two repeats, is
                // the three-tick hold where 59.94 Hz slips one 60 Hz tick.
                rephaseOnNextNew = nrDedupReused || (lastNew && serial - *lastNew == 2);
            } else {
                const bool inverted = !same && duplicatePass && serial - *duplicatePass == 1;
                const bool confirmed = inverted && (rephaseOnNextNew || (inversePair && serial - *inversePair == 2));
                duplicatePass.reset();
                if (confirmed) {
                    first = serial;
                    lastNew = serial;
                    inversePair.reset();
                    return false;
                }
                inversePair = inverted ? std::optional{serial} : std::nullopt;
            }
            if (!same) lastNew = serial;
            // A trusted repeat is not a new picture, even when it carries motion.
            return second || nrDedupReused;
        }
        if (!same) lastNew = serial;
        return same;
    }
};

struct TimerPeriodGuard {
    bool active{};
    TimerPeriodGuard() noexcept : active(timeBeginPeriod(1) == TIMERR_NOERROR) {}
    ~TimerPeriodGuard() { if (active) timeEndPeriod(1); }
};

void frames(Feed& f)
{
    FaultGuard outerFault{f.view};
    TimerPeriodGuard timerRes;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    if (!f.active()) return;
    f.beat();
    f.initializing.store(true);
    Handle compareReady;
    DeadlineWait paceTimer;
    compareReady.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!compareReady.h) check(HRESULT_FROM_WIN32(GetLastError()), "comparison event");
    if (f.view.width < 320 || f.view.height < 180 || f.view.width > 7680 || f.view.height > 4320 ||
        !f.view.generation || !f.view.mapping[0])
        check(E_INVALIDARG, "unsupported session offer");
    // The preview ceiling is per backend: the opt-in XeFG session may be asked
    // for 6x, every local backend keeps max_multiplier. The provider decides the
    // count it will actually run; the request is carried, not assumed.
    const uint32_t previewLimit = f.view.backend == Backend::XeFg ? 6u : max_multiplier;
    const auto requested = f.cliMultiplier <= 1 || f.view.multiplier == 1 ? 1u :
        std::clamp<uint32_t>(f.view.multiplier ? f.view.multiplier : f.cliMultiplier, 2, previewLimit);
    auto mult = requested;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "adapter factory");
    check(factory->EnumAdapterByLuid(f.view.adapter, IID_PPV_ARGS(&adapter)), "offered adapter");
    check(adapter->GetDesc1(&adapterDesc), "offered adapter description");
    const auto vendor = adapterDesc.VendorId;
    const bool sdr = sdr_rgba8(f.view);
    const bool wantDlssg = f.view.backend == Backend::DlssG && mult > 1 && VfgDlssgBackend::supports_vendor(vendor);
    const bool dlssgAdmitted = wantDlssg && f.view.dlssgDllPath[0] != L'\0' &&
        dlssg::validate_dlssg_dll(f.view.dlssgDllPath).accepted;
    const bool nativeHdr16f = dlssgAdmitted && f.view.shapeFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
    bool preferDml = false;
#ifdef OBS_NR_HAS_VFG_DML
    VfgDmlBackend::configure_dred(vendor);
    preferDml = VfgDmlBackend::supports_vendor(vendor) && (hdr_dml_candidate(f.view) ||
        (sdr && (f.view.backend == Backend::NativeVfg || f.view.backend == Backend::DlssG) &&
            (vendor == amd_vendor_id || f.view.vfgPerfOptimized) &&
            is_amd_supported_quality(decode_quality(f.view.quality)) && f.view.dmlRuntimeDir[0]));
#endif
    if (!sdr && !preferDml && !dlssgAdmitted) {
        mult = 1;
        fprintf(f.log, "event=local_typed_fallback_1x format=%u\n", f.view.shapeFormat);
    }
    // XeFG may carry five generated frames (6x); every other backend keeps 4.
    const uint32_t cadenceLimit = f.view.backend == Backend::XeFg ? 6u : max_multiplier;
    // Official XeFG is the 2x path. The runtime is admitted before any GPU
    // object exists: an unsigned, wrong-hash, or missing library must degrade to
    // a normal 1x preview instead of creating a window with no presentation.
    std::unique_ptr<XeFgRuntime> xefgRuntime;
    bool xeFgOwnsPresent = false;
    if (f.view.backend == Backend::XeFg && mult > 1) {
        xefgRuntime = std::make_unique<XeFgRuntime>();
        if (xefgRuntime->open(xefg_directory(f.view), f.log) == XeFgLoadStatus::Ok) {
            xeFgOwnsPresent = true;
        } else {
            mult = 1;
            xefgRuntime.reset();
            fprintf(f.log, "event=xefg_unavailable_fallback_1x\n");
        }
    }
    fprintf(f.log, "event=offer mode=%ux size=%ux%u quality=%u generation=%llu luid=%08lx:%08lx hwnd=%p pid=%lu backend=%s epoch=%llu\n",
        mult, f.view.width, f.view.height, f.view.quality,
        static_cast<unsigned long long>(f.view.generation), static_cast<unsigned long>(f.view.adapter.HighPart),
        f.view.adapter.LowPart, static_cast<void*>(f.window), GetCurrentProcessId(), backend_name(f.view.backend),
        static_cast<unsigned long long>(f.view.launchEpoch));
    const auto prioReadback = set_gpu_process_priority_mode(f.view.prioritySplitMode,
        InterlockedCompareExchange(&f.view.gpuPriority, 0, 0) != 0, f.log);
    const bool splitRequested = f.view.splitCompare != 0;
    const bool split = splitRequested && !xeFgOwnsPresent;
    if (splitRequested && !split) fprintf(f.log, "event=xefg_split_compare_unsupported requested=1\n");
    f.split.reset(split);
    // DXGI can hold driver interfaces until the swapchain and its GPU
    // resources are released. Keep NVAPI initialized through their teardown.
    std::optional<ReflexContext> reflexOwner;
    const auto ceiling = mult > 1 ? std::max(mult, pair_ceiling(f.view)) : 1u;
    auto gpuOwner = std::make_unique<Gpu>(f.view, f.window, ceiling, !xeFgOwnsPresent, nativeHdr16f);
    Gpu& gpu = *gpuOwner;
    auto blitOwner = std::make_unique<PresentBlit>(gpu);
    auto& blit = *blitOwner;
    if (auto* swap = gpu.swapchain()) {
        DXGI_SWAP_CHAIN_DESC1 descriptor{};
        if (SUCCEEDED(swap->GetDesc1(&descriptor))) {
            RECT client{};
            GetClientRect(f.window, &client);
            fprintf(f.log, "event=swapchain_mode width=%u height=%u input=%ux%u client=%ldx%ld scaling=%u buffer_count=%u flags=0x%X\n",
                descriptor.Width, descriptor.Height, f.view.width, f.view.height,
                client.right - client.left, client.bottom - client.top,
                static_cast<unsigned>(descriptor.Scaling), descriptor.BufferCount, descriptor.Flags);
        }
    }
    const bool useReflex = f.view.backend == Backend::NativeVfg || f.view.backend == Backend::RifeTrt ||
        f.view.backend == Backend::DlssG;
    auto& reflex = reflexOwner.emplace(useReflex ? gpu.d3d_device() : nullptr,
        useReflex ? gpu.drawQueue.Get() : nullptr, f.log);
    struct ReflexDetach {
        ReflexContext& reflex;
        ~ReflexDetach() { reflex.detach_gpu(); }
    } reflexDetach{reflex};
    LONG lastReflex = -1;
    auto sync_reflex = [&]() {
        const LONG want = InterlockedCompareExchange(&f.view.lowLatency, 0, 0) ? 1 : 0;
        if (want != lastReflex) {
            reflex.set_sleep_mode(want != 0);
            lastReflex = want;
        }
    };
    sync_reflex();
    LONG lastHide = InterlockedCompareExchange(&f.view.hideFromCapture, 0, 0) ? 1 : 0;
    auto sync_affinity = [&]() {
        const LONG want = InterlockedCompareExchange(&f.view.hideFromCapture, 0, 0) ? 1 : 0;
        if (want != lastHide) {
            lastHide = want;
            const DWORD affinity = display_affinity(want);
            PostMessageW(f.window, syncAffinity, static_cast<WPARAM>(want), 0);
            fprintf(f.log, "event=display_affinity affinity=0x%lX\n", affinity);
        }
    };
    if (!f.active()) return;
    ipc::Consumer consumer(gpu.ipcQueue.Get(), {f.view.mapping, f.view.generation}, ipc::identity(f.parent));
    FaultGuard innerFault{f.view};
    std::unique_ptr<IFgBackend> backend;
    IFgBackend* vfg{};
    struct MotionTextures {
        std::array<ComPtr<ID3D12Resource>, content_input_count> textures;
        std::array<ipc::GuideShape, content_input_count> shapes{};
        std::array<ImportedFlow, content_input_count> imported{};
    };
    auto motionOwner = std::make_unique<MotionTextures>();
    const auto drain_failure = [&] {
        stamp_exit_reason(f.view, ExitReason::Fault);
        InterlockedExchange(&f.view.drainFailed, 1);
        InterlockedExchange64(&f.view.state, -1);
        ShowWindowAsync(f.window, SW_HIDE);
        (void)gpuOwner.release();
        (void)blitOwner.release();
        (void)motionOwner.release();
        if (std::uncaught_exceptions() == 0) throw DrainFailure{};
    };
    uint64_t flowUnavailable = 0;
    const bool hudLockSupported = f.view.backend != Backend::XeFg;
    const auto work = [&] {
    const auto* providerRuntime = xefgRuntime.get();
    auto& inputMv = motionOwner->textures;
    auto& inputMvShape = motionOwner->shapes;
    auto& imported = motionOwner->imported;
    const auto ensure_mv = [&](unsigned index, ipc::GuideShape shape) -> ID3D12Resource* {
        if (!shape.width || !shape.height) return nullptr;
        if (inputMv[index] && inputMvShape[index] == shape) return inputMv[index].Get();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = shape.width;
        desc.Height = shape.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> created;
        check(gpu.d3d_device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&created)), "imported motion texture");
        inputMv[index] = std::move(created);
        inputMvShape[index] = shape;
        return inputMv[index].Get();
    };
    // External frame providers keep their owners through generation shutdown.
    // Native work exceptions still propagate directly to the worker.
    struct HudUnwindGuard {
        const Gpu& gpu;
        const decltype(drain_failure)& fail;
        bool preserveExternalOwner;
        ~HudUnwindGuard()
        {
            if (!preserveExternalOwner && std::uncaught_exceptions() > 0 && !gpu.drain_hud_on_unwind()) fail();
        }
    } hudUnwind{gpu, drain_failure, f.view.backend != Backend::NativeVfg};
    if (mult > 1) {
        switch (f.view.backend) {
        case Backend::NativeVfg: {
#ifdef OBS_NR_HAS_VFG_DML
            if (preferDml) {
                const std::filesystem::path root(f.view.dmlRuntimeDir);
                const VfgDmlBackend::Config config{root, find_dml_model(root),
                    f.view.width, f.view.height, gpu.input.front()->GetDesc().Format, f.view.quality,
                    f.view.vfgFlowResolution ? f.view.vfgFlowResolution : default_vfg_flow_resolution, mult >= 2};
                std::string reason;
                backend = VfgDmlBackend::try_create(gpu.drawQueue.Get(), config, nullptr, reason);
                if (!backend) fprintf(f.log, "event=dml_unavailable reason=%s\n", reason.c_str());
                f.beat();
            }
#endif
            if (!backend && sdr && vendor == 0x10de &&
                std::filesystem::is_regular_file(std::filesystem::path(f.runtime) / L"NVVideoEffects.dll")) {
                backend = std::make_unique<NativeVfg>(f.runtime, gpu, f.view, f.view.gpuShotChange != 0, [&f] { f.beat(); });
            }
            if (!backend) {
                mult = 1;
                fprintf(f.log, "event=local_vfg_fallback_1x hdr=%d vendor=%x\n", !sdr, vendor);
            }
            vfg = backend.get();
            break;
        }
        case Backend::XeFg: {
            if (!xeFgOwnsPresent || !xefgRuntime) {
                fprintf(f.log, "event=xefg_unavailable_fallback_1x\n");
                break;
            }
            auto owner = std::make_unique<XeFgPresenter>(gpu, f.view, f.log, &f.trace);
            if (!owner->open(std::move(xefgRuntime))) {
                fprintf(f.log, "event=xefg_init_failed_fallback_fault\n");
                check(E_FAIL, "XeFG initialization failed");
            }
            // The provider's measured count, not the request, drives cadence:
            // a declined unlock still presents stock 2x and a declined count
            // setter keeps the previous count, so pacing must follow what runs.
            const auto configured = static_cast<uint32_t>(
                InterlockedCompareExchange(&f.view.xefgConfigured, 0, 0));
            if (configured >= 2 && configured <= 6) mult = configured;
            backend = std::move(owner);
            vfg = backend.get();
            break;
        }
#ifdef OBS_NR_HAS_RIFE_TRT
        case Backend::RifeTrt: {
            const auto rDir = rife_directory();
            const auto tDir = trt_bin_directory();
            auto owner = std::make_unique<RifeTrtBackend>(gpu, f.view, rDir, tDir, f.log);
            if (owner->faulted()) {
                fprintf(f.log, "event=rife_unavailable_fallback_1x reason=%s\n", owner->last_error().c_str());
                mult = 1;
            } else {
                backend = std::move(owner);
                vfg = backend.get();
            }
            break;
        }
#endif
        case Backend::DlssG: {
            std::string dlssgReason;
            if (VfgDlssgBackend::supports_vendor(vendor) && f.view.dlssgDllPath[0] != L'\0') {
                const VfgDlssgBackend::Config cfg{gpu.d3d_device(), gpu.drawQueue.Get(), &gpu, f.log,
                    {f.view.width, f.view.height}, gpu.input.front()->GetDesc().Format, f.view.generation,
                    guide_interval_ns(f.view.transportIntervalNs), f.view.dlssgDllPath};
                if (auto dlssg = VfgDlssgBackend::try_create(cfg, dlssgReason)) {
                    const auto cap = dlssg->multiplier_limit();
                    if (mult > cap) {
                        fprintf(f.log, "event=dlssg_multiplier_clamped requested=%u max=%u\n", mult, cap);
                        mult = cap;
                    }
                    InterlockedExchange(&f.view.dlssgState, static_cast<LONG>(DlssgState::Active));
                    InterlockedExchange(&f.view.dlssgMaxMultiplier, static_cast<LONG>(cap));
                    fprintf(f.log, "event=dlssg_initialized max_multiplier=%u active_multiplier=%u format=%u\n",
                        cap, mult, static_cast<unsigned>(cfg.format));
                    backend = std::move(dlssg);
                    vfg = backend.get();
                }
            } else {
                dlssgReason = !VfgDlssgBackend::supports_vendor(vendor) ? "non_nvidia_adapter" : "dll_path_empty";
            }
            if (!backend) {
                fprintf(f.log, "event=dlssg_unavailable_fallback reason=%s\n", dlssgReason.c_str());
                if (nativeHdr16f && preferDml) gpu.enable_hdr_pq();
                DlssgState fbState = DlssgState::Fallback1x;
#ifdef OBS_NR_HAS_VFG_DML
                if (preferDml && f.view.dmlRuntimeDir[0]) {
                    const std::filesystem::path root(f.view.dmlRuntimeDir);
                    const VfgDmlBackend::Config config{root, find_dml_model(root),
                        f.view.width, f.view.height, gpu.input.front()->GetDesc().Format, f.view.quality,
                        f.view.vfgFlowResolution ? f.view.vfgFlowResolution : default_vfg_flow_resolution, mult >= 2};
                    std::string dmlReason;
                    backend = VfgDmlBackend::try_create(gpu.drawQueue.Get(), config, nullptr, dmlReason);
                    if (backend) fbState = DlssgState::FallbackDml;
                    else fprintf(f.log, "event=dlssg_fallback_dml_unavailable reason=%s\n", dmlReason.c_str());
                    f.beat();
                }
#endif
                if (!backend && sdr && vendor == 0x10de &&
                    std::filesystem::is_regular_file(std::filesystem::path(f.runtime) / L"NVVideoEffects.dll")) {
                    backend = std::make_unique<NativeVfg>(f.runtime, gpu, f.view, f.view.gpuShotChange != 0, [&f] { f.beat(); });
                    fbState = DlssgState::FallbackCuda;
                }
#ifdef OBS_NR_HAS_VFG_DML
                if (!backend && f.view.dmlRuntimeDir[0] && VfgDmlBackend::supports_vendor(vendor) &&
                    is_amd_supported_quality(decode_quality(f.view.quality))) {
                    if (nativeHdr16f) gpu.enable_hdr_pq();
                    const std::filesystem::path root(f.view.dmlRuntimeDir);
                    const VfgDmlBackend::Config config{root, find_dml_model(root),
                        f.view.width, f.view.height, gpu.input.front()->GetDesc().Format, f.view.quality,
                        f.view.vfgFlowResolution ? f.view.vfgFlowResolution : default_vfg_flow_resolution, mult >= 2};
                    std::string dmlReason;
                    backend = VfgDmlBackend::try_create(gpu.drawQueue.Get(), config, nullptr, dmlReason);
                    if (backend) fbState = DlssgState::FallbackDml;
                    f.beat();
                }
#endif
                if (!backend) {
                    mult = 1;
                    fprintf(f.log, "event=dlssg_fallback_1x hdr=%d vendor=%x\n", !sdr, vendor);
                }
                InterlockedExchange(&f.view.dlssgState, static_cast<LONG>(fbState));
                vfg = backend.get();
            }
            break;
        }
        }
    }
    // A 4x pair's three subframes share one 60 Hz period, leaving ~4.2 ms per
    // slot. A synchronous pair enqueue measures 4.3..6.1 ms, so admitting a
    // second pair while the current one presents pushes that pair's subframes
    // past their cutoffs: +0.6..+2.3 ms original latency and late drops against
    // the single-pair baseline. 2x's ~8.3 ms windows absorb the overlap, so
    // 4x stays single-pair by default. The locked 30/24 Hz tail below is
    // the only exception; it never runs a second CUDA enqueue on this CPU.
    const size_t backendCapacity = vfg ? vfg->max_in_flight_pairs() : 1;
    const size_t batchCapacity = mult == max_multiplier ? 1 : backendCapacity;
    const LONG reportedHudLock = hudLockSupported ? InterlockedCompareExchange(&f.view.hudLock, 0, 0) : 0;
    // XeFgPresenter forces XeLL sleep on while a generation backend is active;
    // report the effective presenter state, not the session toggle that cannot
    // apply. A refused/1x XeFg session has vfg == nullptr and must report 0.
    const LONG reportedLowLatency = f.view.backend == Backend::XeFg ? (vfg ? 1 : 0) : lastReflex;
    fprintf(f.log, "event=initialized backend=%s sdk_version=0x%08X low_latency=%ld gpu_shot_change=%u hud_lock=%ld pacing_repair=%ld adaptive_fg=%ld batch_capacity=%zu priority_mode=%u draw_queue_prio=%d d3dkmt_actual=%d\n",
        vfg ? vfg->name() : "original", vfg ? vfg->version_tag() : 0u, reportedLowLatency, f.view.gpuShotChange,
        reportedHudLock, InterlockedCompareExchange(&f.view.pacingRepair, 0, 0),
        InterlockedCompareExchange(&f.view.adaptiveFg, 0, 0), batchCapacity,
        prioReadback.mode, gpu.draw_queue_priority(), prioReadback.d3dkmtActual);
    f.beat();
    f.initializing.store(false);
    if (const auto stall = fixture_ms(f.view, L"OBS_NR_TEST_STALL_WORKER_MS")) {
        fprintf(f.log, "event=test_worker_stalled delay_ms=%lu\n", stall);
        Sleep(stall);
    }
    if (const auto lockStall = fixture_ms(f.view, L"OBS_NR_TEST_STALL_LOG_LOCK_MS")) {
        _lock_file(f.log);
        fprintf(f.log, "event=test_log_locked delay_ms=%lu\n", lockStall);
        Sleep(lockStall);
        _unlock_file(f.log);
    }
    const auto faultExitDelay = fixture_ms(f.view, L"OBS_NR_TEST_FAULT_EXIT_DELAY_MS");
    Handle faultArm;
    if (faultExitDelay) {
        wchar_t name[128]{};
        const auto size = GetEnvironmentVariableW(L"OBS_NR_TEST_FAULT_ARM_EVENT", name, ARRAYSIZE(name));
        if (size && size < ARRAYSIZE(name)) {
            faultArm.h = OpenEventW(SYNCHRONIZE, FALSE, name);
            if (!faultArm.h) check(E_FAIL, "test fault arm event");
        }
    }
    bool shown = false;
    bool validSharedChain = false, xefgHeldAnchor = false;
    ContentHistory history;
    PresenterCadence cadence;
    OriginalLateness originalLateness;
    uint64_t lastOriginalTarget{};
    uint64_t lastPeriod{}, lastLockedPeriod{};
    bool sawRepeat = false;
    PushPacingRepair repair;
    TransportIntervalEstimator transport;
    ContentRateTracker rate;
    AdaptiveMultiplierGate multiplierGate;
    uint64_t previousRepairedPtsNs{}, uniqueOrdinal{}, lastChangedNs{}, previousObsTick{};
    int64_t transportNs = TransportIntervalEstimator::kDefaultNs;
    bool staticHold = false, menuHold = false, wasRepairing = false, wasAdaptive = false, backendFault = false;
    bool hudEnabled = false, hudReset = true, historyBroken = true;
    uint64_t hudEpoch = 0;
    bool hudUnsupportedLogged = false;
    const auto sync_hud_lock = [&] {
        const LONG requested = InterlockedCompareExchange(&f.view.hudLock, 0, 0);
        if (!hudLockSupported && requested && !hudUnsupportedLogged) {
            hudUnsupportedLogged = true;
            fprintf(f.log, "event=xefg_hud_lock_unsupported requested=1\n");
        }
        const bool enabled = vfg && hudLockSupported && requested != 0;
        if (enabled != hudEnabled) { hudReset = true; ++hudEpoch; }
        hudEnabled = enabled;
        gpu.sync_hud_lock(enabled);
    };
    double contentFps = 0;
    auto displayEpoch = f.split.displayEpoch.load();
    auto monitorHz = window_refresh(f.window);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    ScanoutMonitor scanout(static_cast<double>(frequency.QuadPart));
    scanout.setNominalRefreshHz(monitorHz);
    scanout.start(providerRuntime ? providerRuntime->proxy_swapchain() : gpu.swapchain());
    uint64_t nextScanout = clock_ns() + 200 * ms;
    DisplayLockedPacing display;
    LockEarlyAllowance allowance;
    unsigned displayBatch{};
    UINT lastPresent{};
    int64_t lastSubmit{};
    std::deque<std::pair<int64_t, double>> scanoutDelays;
    double scanoutP95 = -1;
    CaptureHalfRate capture;
    ContentDedup dedup;
    LiveArrivalSmoother pll;
    FgRecoveryBudget budget;
    PhaseAllowanceHysteresis phaseHysteresis;
    CapturePairBudgetClock pairBudgetClock;
    uint32_t lastActiveMult = mult;
    FgCostSettling settling;
    GpuOverloadGuard overload;
    FullTierBackoff backoff(int64_t{f.view.vfgBackoffMaxSec} * 10'000'000);
    auto* native = dynamic_cast<NativeVfg*>(vfg);
    bool activeDml = false;
#ifdef OBS_NR_HAS_VFG_DML
    activeDml = dynamic_cast<VfgDmlBackend*>(vfg) != nullptr;
#endif
    if (vfg && !vfg->owns_presentation()) gpu.configure_guards(f.view, activeDml);
    if (native) trace(f, "event=cuda_slice_guard low_100ns=%lld high_100ns=%lld\n",
        CudaSliceGuard::lo100ns, CudaSliceGuard::hi100ns);
    const auto delayReady = fixture_ms(f.view, L"OBS_NR_TEST_DELAY_READY_MS");
    const auto delayedSerial = fixture_ms(f.view, L"OBS_NR_TEST_DELAY_SERIAL");
    const auto fractionalProbe = fixture_ms(f.view, L"OBS_NR_TEST_FRACTIONAL");
    std::optional<FractionalDivmodAccumulator> fractional;
    uint32_t lastTarget{}, lastSource{};
    double presentCost{};
    uint64_t picture{};
    const auto resetTiming = [&] {
        display.reset();
        allowance.reset();
        displayBatch = 0;
        capture.reset();
        dedup.reset();
        pll.reset();
        budget.reset();
        phaseHysteresis.reset();
        pairBudgetClock.reset();
        settling.reset();
        overload.reset();
        backoff.clear();
        fractional.reset();
        lastPresent = 0;
        scanoutDelays.clear();
        scanoutP95 = -1;
    };
    std::deque<PendingPair> queue;
    ComPtr<ID3D12Fence> pairRetireFence;
    if (vfg) check(gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&pairRetireFence)),
        "pair retirement fence");
    struct Retired { FgPairTicket ticket; uint64_t value, since; };
    std::array<std::optional<Retired>, batch_capacity> retired{};
    std::array<uint64_t, batch_capacity> lastRetire{};
    uint64_t retireSeq = 0, recoverySince = 0;
    LiveAnchorClock liveClock;
    HalfRate halfRate;
    DedupMode lastMode = DedupMode::OffExact;
    bool wasLive = false;
    bool lastDecimated = false;
    uint64_t dedupSamples = 0, repeats = 0, decimated = 0;
    struct FrameSummary {
        uint64_t originals{}, repeats{}, decimated{}, subOk{}, subLate{}, subBusy{}, dropOrigLate{}, dropFlow{}, resets{}, tailEnqueues{};
        uint64_t borderPresented{};
    } summary;
    const bool summarizeFrames = vfg && !vfg->owns_presentation();
    uint64_t summaryStart = clock_ns();
    uint64_t hudWindowStart = clock_ns();
    uint64_t hudOrigFrames = 0, hudPresentedFrames = 0;
    uint32_t lastHudPos = UINT32_MAX;
    std::string hudText = "-- FPS", lastHudText;
    auto refresh_hud = [&](bool isOriginal) {
        if (f.view.shapeFormat == DXGI_FORMAT_B8G8R8A8_UNORM) return;
        ++hudPresentedFrames;
        if (isOriginal) ++hudOrigFrames;
        const uint64_t now = clock_ns();
        const uint64_t dt = now - hudWindowStart;
        const uint32_t pos = static_cast<uint32_t>(std::clamp<LONG>(InterlockedCompareExchange(&f.view.fpsOverlay, 0, 0), 0, 2));
        if (dt >= 1000 * ms) {
            const double sec = static_cast<double>(dt) / 1e9;
            hudText = hud::label(static_cast<uint32_t>(hudOrigFrames / sec + 0.5),
                static_cast<uint32_t>(hudPresentedFrames / sec + 0.5));
            hudOrigFrames = 0;
            hudPresentedFrames = 0;
            hudWindowStart = now;
        }
        if (pos == 0) {
            if (lastHudPos != 0) { gpu.set_hud(0, 0, 0, 0, nullptr); lastHudPos = 0; }
            return;
        }
        if (pos != lastHudPos || hudText != lastHudText) {
            const auto img = hud::raster(hudText, f.hudScale);
            gpu.set_hud(pos, hud::inset * f.hudScale, img.width, img.height, img.pixels.data());
            lastHudPos = pos;
            lastHudText = hudText;
        }
    };
    struct Incoming {
        ipc::CopyTicket copy;
        PairTelemetry telemetry;
        uint64_t receivedNs;
        unsigned index;
        bool continuous, interpolate;
        DedupMode mode;
        bool live;
        bool sharedPair{};
        std::optional<unsigned> previousTransport;
        uint64_t compareStart{};
    };
    std::optional<Incoming> incoming;
    uint64_t reflexFrameId = 0;
    const auto retire = [&](const char* reason) {
        const auto& p = queue.front();
        if (p.ticket) {
            const auto& ticket = *p.ticket;
            check(gpu.drawQueue->Signal(pairRetireFence.Get(), ++retireSeq), "pair retirement signal");
            vfg->retire_pair(ticket, pairRetireFence.Get(), retireSeq);
            gpu.retire_guards(ticket.slotParity, {pairRetireFence.Get(), retireSeq});
            lastRetire[ticket.slotParity] = retireSeq;
            retired[ticket.slotParity].emplace(Retired{ticket, retireSeq, clock_ns()});
            trace(f, "event=pair_retired b=%llu bank=%u fence=%llu reason=%s depth=%zu\n",
                p.currFrame.frame.serial, ticket.slotParity, retireSeq, reason, queue.size());
        }
    };
    const auto drain = [&](const char* reason) {
        while (!queue.empty()) { retire(reason); queue.pop_front(); }
    };
    const auto reset = [&](const char* reason) {
        ++summary.resets;
        drain(reason);
        history.invalidate();
        gpu.discard_compare();
        if (incoming) { incoming->continuous = false; incoming->compareStart = 0; }
        historyBroken = true;
        cadence.reset(); repair.reset(); rate.reset(); liveClock.reset(); halfRate = {};
        resetTiming();
        transport.reset(); previousObsTick = 0;
        lastOriginalTarget = lastPeriod = lastLockedPeriod = previousRepairedPtsNs = lastChangedNs = 0;
        sawRepeat = staticHold = menuHold = false;
        lastDecimated = false;
        validSharedChain = false;
        xefgHeldAnchor = false;
    };
    const auto recover_late = [&](uint64_t overdueNs) {
        if (originalLateness.requires_reset(overdueNs)) {
            reset("late");
            return;
        }
        // The missed pair is not a presentation anchor. A lookahead compare
        // against it must also be discarded, but input continuity remains valid.
        drain("late_pair");
        history.invalidate();
        gpu.discard_compare();
        if (incoming) incoming->compareStart = 0;
        historyBroken = true;
        validSharedChain = false;
        xefgHeldAnchor = false;
        lastOriginalTarget = 0;
        pairBudgetClock.reset();
    };
    ipc::PostScale lastPost{};
    const auto ingest = [&] {
        std::array<unsigned, 2 * presentation_depth> pins{};
        size_t count = 0;
        for (const auto& p : queue) { pins[count++] = p.prevFrame.index; pins[count++] = p.currFrame.index; }
        const auto index = history.input_index(std::span(pins).first(count));
        if (index == content_input_count) return;
        // copy_next chooses the oldest visible slot; inspect the same choice so
        // the optional motion copy can be sized before submission.
        std::optional<ipc::Frame> oldest;
        for (size_t slot = 0; slot < ipc::slot_count; ++slot) {
            const auto candidate = consumer.frame(slot);
            if (candidate && (!oldest || candidate->serial < oldest->serial)) oldest = candidate;
        }
        ID3D12Resource* motion = nullptr;
        if (oldest && oldest->flow.hasSharedMv && oldest->shape.guides.width && oldest->shape.guides.height)
            motion = ensure_mv(index, oldest->shape.guides);
        gpu.prepare_input(index);
        const auto next = consumer.copy_next(gpu.rawInput[index].Get(), split ? gpu.before[index].Get() : nullptr,
            motion);
        if (!next.current) {
            if (next.status != ipc::Status::Pending && next.status != ipc::Status::Dropped) check(E_FAIL, "IPC copy_next");
            return;
        }
        if (next.status != ipc::Status::Ok || consumer.order_copy(*next.current, gpu.drawQueue.Get()) != ipc::Status::Ok)
            check(E_FAIL, "IPC copy dependency");
        const auto& b = next.current->frame;
        if (b.post != lastPost) {
            lastPost = b.post;
            const auto& s = b.post;
            constexpr const char* names[]{"Bilinear", "DLSS", "NIS", "Lanczos2", "Deblur"};
            const bool proxy = s.mode && xeFgOwnsPresent;
            fprintf(f.log, "event=post_vfg work=%ux%u target=swapchain mode=%u requested=%s model=%u "
                "route=%s strength=%u cas=%u deblur=%u/%u compare=%d smart_requested=%d temporal=off descale=off reason=%s\n",
                b.shape.width, b.shape.height, s.mode, names[s.backend], s.model,
                proxy ? "DXGI_STRETCH" : s.route(), s.strength, proxy ? 0u : s.cas(),
                s.deblurQuality, s.deblurStrength, int(!proxy && s.compare), int(s.smart),
                proxy ? "xefg_owns_generated_frames" : "local_present");
        }
        ImportedFlow flow{};
        flow.owner = b.flow.owner;
        // Route the verified guide independently of the colour cadence hint.
        flow.provenance = b.flow.carries_guide() ? ipc::FlowProvenance::Valid : b.flow.provenance;
        flow.shotCut = b.flow.shotCut;
        flow.reset = b.flow.reset;
        if (motion) {
            flow.motion = motion;
            flow.guideWidth = b.shape.guides.width;
            flow.guideHeight = b.shape.guides.height;
            flow.mvScaleX = b.flow.mvScaleX;
            flow.mvScaleY = b.flow.mvScaleY;
            const auto ready = gpu.signal_flow_ready();
            flow.ready = {ready.fence, ready.value};
        }
        imported[index] = flow;
        const auto receivedNs = clock_ns();
        if (split) f.split.update(b.splitPercent, b.splitSwap);
        if (vfg && vfg->faulted() && !backendFault) {
            backendFault = true;
            fprintf(f.log, "event=backend_fault_fallback_1x backend=%s\n", vfg->name());
        }
        const PairTelemetry telemetry{1, 0, hudEnabled, false,
            InterlockedCompareExchange(&f.view.pacingRepair, 0, 0) != 0, InterlockedCompareExchange(&f.view.adaptiveFg, 0, 0) != 0,
            InterlockedCompareExchange(&f.view.adaptiveTargetFps, 0, 0)};
        const auto previousTransport = history.latest_admitted();
        const auto step = history.observe(index, b, next.previous.has_value());
        if (step.stale) {
            record(f, "input", b, nullptr, 0, telemetry, 0, receivedNs);
            record(f, "drop_original_stale", b, nullptr, 0, telemetry);
            return;
        }
        if (!step.continuous) { reset("discontinuity"); originalLateness = {}; }
        const auto tick = b.obsTick ? b.obsTick : b.timestampNs;
        if (tick <= INT64_MAX) transportNs = transport.observe(static_cast<int64_t>(tick));
        const auto mode = static_cast<DedupMode>(InterlockedCompareExchange(&f.view.dedupMode, 0, 0));
        const bool live = InterlockedCompareExchange(&f.view.liveAnchor, 0, 0) != 0;
        if (lastMode != mode || wasLive != live) {
            resetTiming(); halfRate = {}; rate.reset(); liveClock.reset();
            lastOriginalTarget = 0; lastMode = mode; wasLive = live;
        }
        incoming.emplace(Incoming{*next.current, telemetry, receivedNs, index, step.continuous, vfg && !backendFault, mode, live,
            next.hasValidSharedMv, step.continuous && previousTransport ? std::optional{previousTransport->index} : std::nullopt});
    };
    const auto advance = [&](uint64_t& wake) {
        auto& p = queue.front();
        const auto now = clock_ns();
        const auto& b = p.currFrame.frame;
        const auto& a = p.prevFrame.frame;
        const auto index = p.currFrame.index;
        if (now > p.deadlineNs && !xeFgOwnsPresent && !p.repeat && !p.originalFallback &&
            now - p.deadlineNs < 30 * ms) {
            record(f, "expiry_original_fallback", b, &a, 0, p.telemetry);
            p.originalFallback = true;
            p.nextSub = p.plan.multiplier;
            p.plan.originalNs = now;
            p.deadlineNs += 30 * ms;
            display.reset();
        } else if (now > p.deadlineNs) {
            ++summary.dropOrigLate;
            record(f, "drop_original_late", b, nullptr, 0, p.telemetry);
            recover_late(now - p.deadlineNs);
            return true;
        }
        // Measure completion even for a successor behind a paced original.
        // Time waiting for the predecessor's display slot is not GPU cost.
        for (auto& sample : queue) {
            if (!sample.learn || !sample.ticket) continue;
            if (now >= sample.readyAfter && vfg->subframe_ready(*sample.ticket, sample.ticket->lastSubmittedSub)) {
                const double cost = double(now - sample.stageStart) / 1e6;
                const auto at = to_100ns(now);
                overload.observeReady(at, cost);
                const bool warm = settling.observe({false, true, at});
                budget.complete({cost, true, warm, at, cost});
                if (!warm) (void)backoff.observe_probe({at, cost, double(sample.plan.periodNs) / 1e6});
                sample.learn = false;
            } else wake = std::min(wake, now + 350'000);
        }
        const auto mediaDue = p.due();
        auto due = mediaDue;
        const auto refresh = scanout.refreshGrid();
        const DisplayLockedPacing::Grid grid{refresh.lastVblank100ns, refresh.period100ns, refresh.latch100ns};
        const bool generated = p.ticket && p.nextSub <= p.ticket->lastSubmittedSub;
        DisplayLockedPacing::EligibilityInput eligibility{};
        eligibility.appFg = vfg && !vfg->owns_presentation();
        eligibility.liveStream = wasLive;
        eligibility.timelinePaced = mediaDue != 0;
        eligibility.hasLease = p.ticket.has_value();
        eligibility.batchCount = p.plan.multiplier;
        eligibility.automaticSync = f.view.pacingMode != 2;
        eligibility.customOutputRate = p.telemetry.adaptiveFg && p.telemetry.adaptiveTargetFps > 1;
        eligibility.providerOwnedPresentation = xeFgOwnsPresent;
        eligibility.gridMeasured = refresh.measured;
        eligibility.now100ns = to_100ns(now);
        eligibility.lastVblank100ns = grid.vblank;
        eligibility.period100ns = grid.period;
        eligibility.nominalPeriod100ns = refresh.nominalPeriod100ns;
        eligibility.latch100ns = grid.latch;
        eligibility.sourceIntervalMs = double(p.plan.periodNs) / 1e6;
        std::optional<DisplayLockedPacing::Decision> decision;
        if (DisplayLockedPacing::eligible(eligibility)) {
            if (displayBatch != p.plan.multiplier) {
                display.reset();
                allowance.reset();
                displayBatch = p.plan.multiplier;
            }
            if (display.awaitingScanoutConfirmation())
                (void)display.confirmPreviousVblank(scanout.confirmedVblank(lastPresent, lastSubmit), grid);
            DisplayLockedPacing::DecideInput input{to_100ns(mediaDue), to_100ns(now), generated};
            input.expectedFlip = DisplayLockedPacing::kUnpreparedFlip100ns;
            input.allowance = allowance.value();
            input.nextDeadline = generated ? to_100ns(p.plan.target(p.nextSub + 1)) : 0;
            input.nominalStep = double(to_100ns(p.plan.periodNs)) / p.plan.multiplier / grid.period;
            decision = display.decide(grid, input);
            // A predicted miss can move the next output one slot behind
            // before DXGI reports that the previous flip actually made it.
            const auto review = display.scanoutReviewTime();
            if (review > input.now && input.now < input.deadline &&
                (decision->drop || review < decision->release)) {
                wake = std::min(wake, from_100ns(std::min(review, input.deadline)));
                return false;
            }
            // On a non-integral panel/output ratio a predicted previous miss
            // can consume the next slot before its media deadline. Re-anchor
            // only if the grid still has a distinct reachable refresh.
            if (decision->drop && !decision->nearIntegerRatio && input.now < input.deadline &&
                !liveFramesShareRefresh(input.deadline + input.expectedFlip, input.nextDeadline,
                    grid.vblank, grid.period, grid.latch)) {
                display.reset();
                allowance.reset();
                input.allowance = 0;
                decision = display.decide(grid, input);
                trace(f, "event=display_reanchor b=%llu sub=%u\n", b.serial, p.nextSub);
            }
            if (decision->drop) {
                ++summary.subLate;
                record(f, "drop_vfg_display_slot", b, &a, 0, p.telemetry);
                ++p.nextSub;
                return true;
            }
            due = from_100ns(decision->release);
        } else if (display.locked()) {
            display.reset();
            allowance.reset();
        }
        if (now < due) { wake = std::min(wake, due); return false; }
        if (native) {
            const auto hold = CudaSliceGuard::holdUntil(native->cuda_run_start_100ns(), to_100ns(now));
            const auto holdLimit = generated
                ? std::min(p.plan.target(p.nextSub + 1), p.plan.synthetic_cutoff(p.nextSub) + p.extraNs)
                : p.deadlineNs;
            if (hold && (!decision || hold + DisplayLockedPacing::kUnpreparedFlip100ns <= decision->latest) &&
                from_100ns(hold) + 500'000 < holdLimit) {
                trace(f, "event=cuda_slice_hold b=%llu hold_until=%lld\n", b.serial, hold);
                wake = std::min(wake, from_100ns(hold));
                return false;
            }
        }
        const auto reportFlip = [&](UINT id) {
            if (xeFgOwnsPresent) return;
            if (const auto shown = scanout.confirmedVblank(lastPresent, lastSubmit)) {
                const auto submitted = double(lastSubmit) * 1e7 / double(frequency.QuadPart);
                scanoutDelays.emplace_back(shown, (double(shown) - submitted) / 10000.0);
                if (scanoutDelays.size() > 128) scanoutDelays.pop_front();
            }
            lastPresent = id;
            lastSubmit = static_cast<int64_t>(double(now) * double(frequency.QuadPart) / 1e9);
            if (decision) {
                const auto end = to_100ns(clock_ns());
                display.presented(*decision, grid, {to_100ns(mediaDue), end});
                if (generated && !p.stretched) allowance.observe(to_100ns(mediaDue) - end);
            }
        };
        const auto retry = [&] { wake = std::min(wake, clock_ns() + 350'000); return false; };
        const bool compose = p.telemetry.hudLock && hudEnabled && p.hudEpoch == hudEpoch;
        if (p.ticket && p.nextSub <= p.ticket->lastSubmittedSub) {
            const auto& ticket = *p.ticket;
            const unsigned sub = p.nextSub;
            const auto next = p.plan.target(sub + 1);
            const auto usual = std::min(next, p.plan.synthetic_cutoff(sub) + p.extraNs);
            auto cutoff = usual;
            if (p.stretched && next > mediaDue) {
                const auto reserve = std::max<uint64_t>(2'500'000, (next - mediaDue) * 2 / 5);
                cutoff = std::max(usual, next - reserve);
                if (now >= usual && f.view.pacingMode != 2 && refresh.measured && liveFramesShareRefresh(to_100ns(now),
                    to_100ns(next), grid.vblank, grid.period, grid.latch)) cutoff = usual;
            }
            const bool ready = now >= p.readyAfter && now < cutoff && vfg->subframe_ready(ticket, sub);
            if (now < cutoff && !ready) { wake = std::min(wake, cutoff); return retry(); }
            if (ready) {
                refresh_hud(false);
                reflex.oob_marker(ReflexMarker::OutOfBandRenderSubmitStart, p.fid, sub);
                reflex.oob_marker(ReflexMarker::OutOfBandRenderSubmitEnd, p.fid, sub);
                reflex.oob_marker(ReflexMarker::OutOfBandPresentStart, p.fid, sub);
                // Resolve and consume on one direct list. Only the pair's backing
                // tensors and masks span displays; the resolve surface is scratch.
                auto* texture = gpu.syntheticTex.front().Get();
                const Gpu::SyntheticFrame synthetic{texture, [&](ID3D12GraphicsCommandList* cmd) {
                    vfg->resolve_subframe(cmd, ticket, texture, sub);
                }, ticket.prevIndex, ticket.currIndex, f.view.gpuShotChange != 0, p.shotParity, compose, sub - 1, ticket.slotParity};
                std::optional<UINT> id;
                if (blit.needed(b.post)) {
                    if (gpu.commands_ready() && blit.acquire(cutoff)) {
                        const auto submitted = gpu.record_draw([&](auto* cmd) {
                            auto* resolved = gpu.record_synthetic_display(cmd, synthetic);
                            gpu.record_present_copy(cmd, {resolved, blit.source.Get(), split ? static_cast<int>(index) : -1,
                                split ? f.split.current() : 50, split && f.split.swapped()});
                            blit.record(cmd, gpu.swapchain(), b.post);
                        });
                        if (submitted) {
                            gpu.mark_inputs_read(ticket.prevIndex, ticket.currIndex, submitted);
                            id = blit.flip(gpu.swapchain());
                        }
                    }
                } else {
                    id = gpu.try_present_synthetic(synthetic, cutoff, split ? static_cast<int>(index) : -1,
                        split ? f.split.current() : 50, split && f.split.swapped());
                }
                if (id) {
                    ++summary.subOk;
                    if (gpu.border_ready(ticket.slotParity)) ++summary.borderPresented;
                    reportFlip(*id);
                    if (now >= usual) record(f, "expiry_salvage", b, &a, *id, p.telemetry);
                } else ++summary.subBusy;
                reflex.oob_marker(ReflexMarker::OutOfBandPresentEnd, p.fid, sub);
                record(f, id ? "present_vfg_subframe" : "drop_vfg_present_busy", b, &a, id.value_or(0), p.telemetry, now - due);
            } else {
                ++summary.subLate;
                record(f, "drop_vfg_subframe_late", b, &a, 0, p.telemetry);
                if (sub == ticket.lastSubmittedSub)
                    record(f, "expiry_original_fallback", b, &a, 0, p.telemetry);
            }
            ++p.nextSub;
            return true;
        }
        if (!gpu.commands_ready() || (blit.needed(b.post) && !blit.acquire(0))) return retry();
        if (!shown) { PostMessageW(f.window, reveal, 0, 0); shown = true; }
        refresh_hud(true);
        if (!p.repeat) reflex.marker(ReflexMarker::PresentStart, p.fid);
        UINT pid = 0;
        if (vfg && vfg->owns_presentation()) {
            FgOriginalDesc original{};
            original.color = gpu.rawInput[index].Get();
            original.index = index;
            original.multiplier = p.telemetry.multiplier;
            // XeFG synthesizes inside Present, not in our synthetic slots.
            // A missing cadence plan or a missed synthetic cutoff does not
            // invalidate the original that actually reached the provider.
            const auto& presented = history.anchor();
            original.discontinuity = p.discontinuity || !presented ||
                presented->frame.generation != a.generation || presented->frame.serial != a.serial;
            original.shotCut = p.telemetry.shotCut;
            original.repeat = p.repeat;
            original.flow = imported[index];
            const auto id = vfg->present_original(original);
            if (!id) return retry();
            pid = *id;
            const uint32_t emitted = vfg->last_presented_count();
            if (emitted > 1) hudPresentedFrames += emitted - 1;
        } else {
            uint64_t start{}, finish{};
            if (blit.needed(b.post)) {
                const auto submitted = gpu.record_draw([&](auto* cmd) {
                    gpu.record_present_copy(cmd, {gpu.rawInput[index].Get(), blit.source.Get(),
                        split ? static_cast<int>(index) : -1, split ? f.split.current() : 50, split && f.split.swapped()});
                    blit.record(cmd, gpu.swapchain(), b.post);
                });
                if (!submitted) return retry();
                gpu.mark_inputs_read(index, index, submitted);
                start = clock_ns();
                pid = blit.flip(gpu.swapchain());
                finish = clock_ns();
            } else {
                pid = gpu.present(gpu.rawInput[index].Get(), false, split ? static_cast<int>(index) : -1,
                    split ? f.split.current() : 50, split && f.split.swapped());
                start = gpu.last_present_start_ns();
                finish = gpu.last_present_end_ns();
            }
            presentCost += .1 * (double(finish - start) / 1e6 - presentCost);
            trace(f, "event=present_timing pid=%lu generation=%llu present_id=%u b=%llu present_start_ns=%llu present_end_ns=%llu\n",
                GetCurrentProcessId(), static_cast<unsigned long long>(b.generation), pid,
                static_cast<unsigned long long>(b.serial),
                static_cast<unsigned long long>(start), static_cast<unsigned long long>(finish));
        }
        reportFlip(pid);
        if (!p.repeat) reflex.marker(ReflexMarker::PresentEnd, p.fid);
        record(f, p.repeat ? split ? "present_repeat_split" : "present_repeat_original" : "present_original", b, nullptr, pid, p.telemetry);
        if (!p.repeat) {
            ++summary.originals;
            history.retain(index, b);
            gpu.enter_steady_state();
            originalLateness.presented();
        }
        retire("present");
        if (!p.repeat) lastOriginalTarget = p.plan.originalNs;
        queue.pop_front();
        if (faultExitDelay && !faultArm.h) throw std::runtime_error("test_live_consumer_fault");
        return true;
    };
    const auto log_dedup = [&] {
        trace(f, "[content-dedup] mode=%u samples=%llu repeat=%llu decimated=%llu content_fps=%.3f half_locked=%d flow_unavailable=%llu\n",
            static_cast<unsigned>(lastMode), dedupSamples, repeats, decimated, contentFps, int(halfRate.first.has_value()),
            flowUnavailable);
    };
    const auto overlap_tail = [&] {
        if (f.view.backend != Backend::NativeVfg || mult != max_multiplier || backendCapacity < 2 ||
            queue.size() != 1 || lastLockedPeriod < period_30hz) return false;
        const auto& p = queue.front();
        // Check the time *after* servicing any prior slot. Don't spend even
        // the staging/driver dispatch cost in the last millisecond before N.
        return p.ticket && p.plan.can_stage_tail(lastLockedPeriod, p.nextSub, clock_ns());
    };
    const auto admit = [&](bool canQueue, bool overlap) {
        const auto b = incoming->copy.frame;
        const auto index = incoming->index;
        auto continuous = incoming->continuous;
        auto anchor = queue.empty() ? history.anchor() : std::optional{queue.back().anchor()};
        auto telemetry = incoming->telemetry;
        telemetry.hudLock &= hudEnabled;
        const bool adaptive = telemetry.adaptiveFg, repairing = telemetry.pacingRepair;
        const bool interpolate = incoming->interpolate, live = incoming->live;
        const auto mode = incoming->mode;
        uint64_t comparedNs{}, compareWorkNs{};
        uint32_t shotParity = 0;
        const auto record_input = [&, comparedAnchor = anchor](const char* comparison = "content_changed") {
            record(f, "input", b, nullptr, 0, telemetry, 0, incoming->receivedNs);
            if (comparedNs) record(f, comparison, b, &comparedAnchor->frame, 0, telemetry, compareWorkNs, comparedNs);
            incoming.reset();
        };
        const auto now = clock_ns();
        if (const auto deadline = b.arrivalNs + 50 * ms; now > deadline) {
            record_input();
            ++summary.dropOrigLate;
            record(f, "drop_original_late", b, nullptr, 0, telemetry);
            recover_late(now - deadline);
            return true;
        }
        // Avoid ever entering a blocking Present behind an uncompleted IPC dependency.
        const auto status = consumer.copy_status(incoming->copy);
        if (status == ipc::Status::Pending) return false;
        if (status != ipc::Status::Ok) check(E_FAIL, "IPC copy completion");
        const bool nrDedupReused = b.flow.owner == ipc::FlowOwner::NrOwned &&
            b.flow.provenance == ipc::FlowProvenance::DedupReused;
        const bool rawValidFlow = flow_routing(imported[index]) == FlowRouting::Shared;
        const auto tick = b.obsTick ? b.obsTick : b.timestampNs;
        const auto interval = f.view.transportIntervalNs ? f.view.transportIntervalNs :
            previousObsTick && tick > previousObsTick ? tick - previousObsTick : 0;
        const bool transport60 = interval >= 16'393'443 && interval <= 16'949'152;
        const bool fixed = transport60 && mode == DedupMode::Fixed60To30;
        const bool xefg = f.view.backend == Backend::XeFg;
        bool same = false, comparedSame = false;
        if ((interpolate || telemetry.hudLock) && anchor) {
            if (!incoming->compareStart) {
                // Compare into a separate shot slot even when synthesis
                // must wait for the current pair's tail.
                while (std::any_of(queue.begin(), queue.end(), [&](const auto& p) {
                    return p.ticket && p.shotParity == shotParity;
                })) ++shotParity;
                // Fixed phase follows adjacent transport images, including frames
                // it skipped. The shot detector still follows the output pair.
                const auto compareIndex = (fixed || lastDecimated)
                    ? incoming->previousTransport.value_or(anchor->index)
                    : anchor->index;
                if (!gpu.begin_compare(compareIndex, index, compareReady.h, static_cast<uint32_t>(mode),
                    shotParity, anchor->index)) return false;
                incoming->compareStart = clock_ns();
            }
            if (!canQueue || (overlap && !overlap_tail())) return false;
            const auto compared = gpu.compare_result();
            if (!compared) return false;
            comparedNs = clock_ns(); compareWorkNs = comparedNs - incoming->compareStart;
            telemetry.shotSlot = shotParity = compared->parity; telemetry.shotCut = compared->cut;
            comparedSame = compared->same;
            same = comparedSame || (mode != DedupMode::OffExact && nrDedupReused);
        } else {
            if (!canQueue) return false;
            if (incoming->compareStart) gpu.discard_compare();
        }
        if (fixed) same |= nrDedupReused;
        // Resume on this original, not on the fixed phase or synthesis anchor
        // from before the hold. observe() still owns this transport input.
        if (menuHold && !same) {
            reset("menu_resume");
            originalLateness = {};
            multiplierGate.reset();
            continuous = false;
            anchor.reset();
        }
        previousObsTick = tick;
        const bool held = interpolate && !split && same && lastChangedNs && b.timestampNs >= lastChangedNs &&
            b.timestampNs - lastChangedNs >= 120 * ms;
        const bool captureTiming = live && !xefg && mode != DedupMode::OffExact;
        const auto transportTicks = to_100ns(interval ? interval : uint64_t(transportNs));
        if (!same) ++picture;
        ContentDedup::Decision content{};
        bool skip{};
        if (captureTiming) {
            const auto pts = to_100ns(b.timestampNs);
            if (transport60 && (fixed || mode == DedupMode::Adaptive60To30)) {
                capture.setSkipRepeats(!fixed);
                capture.setAdaptive(!fixed);
                const bool accepted = capture.accept(pts, transportTicks, !continuous, &picture, b.serial, false);
                if (accepted || same)
                    content = dedup.observe(&picture, pts, transportTicks, !continuous, 0, b.serial, true);
                skip = !accepted || nrDedupReused || (!fixed && !content.keep);
            } else {
                content = dedup.observe(&picture, pts, transportTicks, !continuous, 0, b.serial, true);
                skip = !content.keep;
            }
        } else {
            skip = halfRate.skip(transport60 ? mode : DedupMode::OffExact, b.serial, same, nrDedupReused);
        }
        ++dedupSamples;
        const auto& flow = imported[index];
        const bool flowCut = telemetry.shotCut || flow.shotCut;
        const bool hardFlowBreak = flowCut || flow.provenance == ipc::FlowProvenance::Reset ||
            flow.provenance == ipc::FlowProvenance::Discontinuity ||
            (flow.provenance == ipc::FlowProvenance::Valid && (flow.reset || !rawValidFlow));
        if ((skip || held) && anchor && !(xefg && hardFlowBreak)) {
            if (same) { ++repeats; ++summary.repeats; }
            else { ++decimated; ++summary.decimated; }
            lastDecimated = !same;
            if (lastChangedNs && b.timestampNs >= lastChangedNs && b.timestampNs - lastChangedNs >= 500 * ms) staticHold = true;
            contentFps = rate.observe(b.timestampNs, uniqueOrdinal, staticHold);
            sawRepeat = true;
            if (!continuous || telemetry.shotCut) validSharedChain = false;
            if (xefg && continuous) {
                const bool adjacentToAnchor = b.serial - anchor->frame.serial == 1;
                const bool heldPrevious = flow.owner == ipc::FlowOwner::NrOwned &&
                    flow.provenance == ipc::FlowProvenance::HeldPrevious;
                // HeldPrevious can also mean a failed import. Its original
                // still resets XeFG; let the next fresh guide recover only
                // across one skipped NR repeat proven to match that anchor.
                if (anchor->frame.flow.owner == ipc::FlowOwner::NrOwned &&
                    anchor->frame.flow.provenance == ipc::FlowProvenance::HeldPrevious) {
                    validSharedChain = xefgHeldAnchor && !held && nrDedupReused && comparedSame && adjacentToAnchor;
                } else if (!nrDedupReused && !(heldPrevious && comparedSame && adjacentToAnchor) &&
                        (!comparedSame || (flow.owner == ipc::FlowOwner::NrOwned && !rawValidFlow))) {
                    validSharedChain = false;
                }
            }
            record_input(same ? "repeat_input" : "decimate_input");
            if (!interpolate || split || (held && (!captureTiming || content.holdInterval))) {
                auto& p = queue.emplace_back(PendingPair{*anchor, {b, index}, telemetry, {}, b.arrivalNs + 50 * ms});
                p.repeat = true;
                menuHold |= held;
            }
            if (dedupSamples % 30 == 0) log_dedup();
            return true;
        }
        // Single-owner routing for this pair. NR owns the chain whenever it says
        // so, therefore an unmatched/held pair must show the original frame with
        // reset history rather than duplicating its device analysis locally.
        FlowRouting routing = flow_routing(imported[index]);
        const bool bridgedDedupPair = rawValidFlow && continuous && validSharedChain && anchor.has_value() &&
            !(xefg && (flowCut || flow.reset));
        if (routing == FlowRouting::Shared && !incoming->sharedPair && !bridgedDedupPair)
            routing = FlowRouting::NrUnavailable;
        xefgHeldAnchor = xefg && anchor && validSharedChain && continuous && !flowCut &&
            flow.owner == ipc::FlowOwner::NrOwned && flow.provenance == ipc::FlowProvenance::HeldPrevious;
        validSharedChain = (routing == FlowRouting::Shared) || (rawValidFlow && (!anchor || continuous));
        if (routing == FlowRouting::NrUnavailable) {
            ++flowUnavailable;
            imported[index].motion = nullptr;
            if (imported[index].provenance == ipc::FlowProvenance::Valid)
                imported[index].provenance = ipc::FlowProvenance::Reset;
        }
        lastDecimated = false;
        staticHold = false;
        if (!same) lastChangedNs = b.timestampNs;
        if (repairing != wasRepairing) {
            cadence.reset();
            repair.reset();
            pairBudgetClock.reset();
            previousRepairedPtsNs = lastOriginalTarget = lastPeriod = lastLockedPeriod = 0;
            wasRepairing = repairing;
        }
        const bool useObsTick = mode == DedupMode::OffExact && b.obsTick != 0;
        auto timestamp = useObsTick ? b.obsTick : b.timestampNs;
        auto phaseArrivalNs = b.arrivalNs;
        if (captureTiming && content.keep && !repairing) {
            timestamp = from_100ns(content.contentPts);
            phaseArrivalNs = from_100ns(pll.anchor(to_100ns(b.timestampNs), to_100ns(b.arrivalNs),
                transportTicks, 0) + content.contentPts - to_100ns(b.timestampNs));
            if (content.holdInterval)
                phaseArrivalNs = std::max(phaseArrivalNs, lastOriginalTarget + from_100ns(dedup.holdCadence(transportTicks)));
        }
        if (repairing) {
            if (timestamp > INT64_MAX || phaseArrivalNs > INT64_MAX) { record_input(); return true; }
            const auto raw = static_cast<int64_t>(timestamp);
            const auto result = repair.apply(raw / 100, raw / 100, transportNs / 100, !continuous);
            if (result.disposition == PushPacingRepair::Disposition::noRepresentableProgress) { record_input(); return true; }
            const auto repaired = repaired_times(raw, static_cast<int64_t>(phaseArrivalNs), result);
            if (!repaired || repaired->repairedContentPtsNs < 0 || repaired->phaseArrivalNs < 0) { record_input(); return true; }
            timestamp = static_cast<uint64_t>(repaired->repairedContentPtsNs);
            telemetry.shiftNs = result.shift * 100;
            phaseArrivalNs = static_cast<uint64_t>(repaired->phaseArrivalNs);
        }
        if (interpolate && f.view.backend == Backend::XeFg) {
            // XeFG follows the count its provider actually selected: a live
            // setter switch moves the cadence with it, and a declined one keeps
            // the previous total instead of pacing for a count that is not run.
            const auto configured = static_cast<uint32_t>(
                InterlockedCompareExchange(&f.view.xefgConfigured, 0, 0));
            if (configured >= 2 && configured <= 6) mult = configured;
        }
        telemetry.multiplier = interpolate ? mult : 1u;
        contentFps = rate.observe(b.timestampNs, ++uniqueOrdinal, staticHold);
        // A live-anchor session accepts the 24 Hz band's alternating 33/50 ms
        // transport ticks; liveAnchor=0 keeps the pre-v5 gate so a 17/50 ms
        // dedup burst is a discontinuity, not a 30 Hz cadence lock.
        const auto intervalLimit = live ? cadence_max_interval_live_ns : cadence_max_interval_legacy_ns;
        const bool cleanDedup = continuous && mode != DedupMode::OffExact && !telemetry.shotCut;
        const bool repairTail = repairing && live && cleanDedup && mult == 4 && f.view.backend == Backend::NativeVfg;
        const auto lockedPeriod = !interpolate ? 0 : repairTail ?
            cadence.observe_repaired(timestamp, b.timestampNs, intervalLimit) :
            cadence.observe(timestamp, intervalLimit, cleanDedup && !repairing);
        if (lockedPeriod && lockedPeriod != lastLockedPeriod) {
            trace(f, "event=cadence_locked period_ns=%llu repairing=%d\n",
                static_cast<unsigned long long>(lockedPeriod), repairing ? 1 : 0);
        }
        lastLockedPeriod = lockedPeriod;
        auto period = lockedPeriod;
        const auto previous = repairing ? previousRepairedPtsNs :
            anchor ? (useObsTick ? anchor->frame.obsTick : anchor->frame.timestampNs) : 0;
        if (!period && interpolate && anchor && (repairing || mode != DedupMode::OffExact ||
                (b.obsTick != 0) == (anchor->frame.obsTick != 0)) && previous) {
            if (provisional_120hz(previous, timestamp, sawRepeat)) period = period_120hz;
            else if (provisional_60hz(previous, timestamp, sawRepeat)) period = period_60hz;
        }
        bool variable = false;
        const bool halfRateActive = halfRate.first.has_value() || (captureTiming && transport60 &&
            (fixed || mode == DedupMode::Adaptive60To30));
        if (interpolate && halfRateActive) period = period_30hz;
        else if (!period && interpolate && mode != DedupMode::OffExact && previous && timestamp > previous) {
            period = timestamp - previous;
            variable = true;
        }
        previousRepairedPtsNs = repairing ? timestamp : 0;
        if (adaptive != wasAdaptive) {
            multiplierGate.reset();
            pairBudgetClock.reset();
            wasAdaptive = adaptive;
        }
        if (adaptive && interpolate) {
            // The stock adaptive selector caps XeFG at 2x because the stock
            // provider only offers that count. The opt-in session carries the
            // configured total instead, so cadence and provider agree; every
            // other backend keeps the measured log-distance selection.
            const auto requestedTarget = telemetry.adaptiveTargetFps;
            const auto selected = f.view.backend == Backend::XeFg ? mult :
                adaptive_multiplier(static_cast<AdaptiveBackend>(f.view.backend), mult,
                    contentFps, requestedTarget > 1 ? static_cast<double>(requestedTarget) : monitorHz);
            telemetry.multiplier = multiplierGate.update(selected, static_cast<int64_t>(b.timestampNs / 100));
            if (contentFps > 0 && !halfRate.first)
                period = static_cast<uint64_t>(std::clamp(1e9 / contentFps, 7'500'000.0, 50'000'000.0) + 0.5);
        }
        const bool localVfg = interpolate && (native != nullptr || activeDml);
        const auto gap = anchor && b.timestampNs > anchor->frame.timestampNs ? b.timestampNs - anchor->frame.timestampNs : 0;
        const bool stretched = captureTiming && continuous && transport60 && mode == DedupMode::Adaptive60To30 &&
            !same && !flowCut && gap > period_30hz * 5 / 4 && gap <= period_30hz * 7 / 4;
        const bool promoted = stretched && localVfg && f.view.fgSmooth && mult == 2 && telemetry.multiplier == 2;
        PairPlan steps{};
        if (stretched) {
            period = std::min(gap, cadence_max_interval_live_ns);
            variable = true;
            if (promoted) telemetry.multiplier = 3;
            if (f.view.backend == Backend::RifeTrt) telemetry.multiplier = 2;
        } else if (localVfg && adaptive && telemetry.adaptiveTargetFps > 1 && period && anchor) {
            const auto target = static_cast<uint32_t>(telemetry.adaptiveTargetFps);
            const auto source = static_cast<uint32_t>(std::llround(1e9 / double(period)));
            if (source && target > source && target < source * mult && target % source) {
                if (!fractional || target != lastTarget || source != lastSource)
                    fractional.emplace(target, source);
                lastTarget = target;
                lastSource = source;
                const auto schedule = fractional->next_pair();
                steps = {schedule.generatedCount, schedule.timesteps};
                telemetry.multiplier = schedule.totalFrames;
            } else fractional.reset();
        }
        if (fractionalProbe && localVfg && mult == 4) {
            steps = {3, {.06f, .20f, .70f}};
            telemetry.multiplier = 4;
        }
        const auto activeMult = telemetry.multiplier;
        if (activeMult != lastActiveMult) {
            lastActiveMult = activeMult;
            pairBudgetClock.reset();
            phaseHysteresis.reset();
        }
        // Consult the last *scheduled* target, not just the last original already displayed.
        const auto predecessor = queue.empty() ? lastOriginalTarget : queue.back().plan.originalNs;
        const auto previousTarget = !live && (adaptive || period == lastPeriod) ? predecessor : 0;
        lastPeriod = period;
        auto plan = !anchor || !period ? CadencePlan{} : adaptive || variable ?
            plan_cadence_adaptive(phaseArrivalNs, previousTarget, period, activeMult, cadenceLimit) :
            plan_cadence(phaseArrivalNs, previousTarget, period, activeMult, cadenceLimit);
        constexpr uint64_t maxU64 = (std::numeric_limits<uint64_t>::max)();
        const int64_t fallbackLead100ns =
            (phaseArrivalNs <= maxU64 - period && plan.originalNs > phaseArrivalNs + period)
                ? to_100ns(plan.originalNs - phaseArrivalNs - period)
                : 0;
        LiveAnchorClock::Timing timing{};
        if (live) {
            const auto phase = plan.originalNs ? plan.originalNs - phaseArrivalNs : 0;
            timing = liveClock.observe({b.timestampNs, b.arrivalNs}, phase);
            // Pacing repair owns the content clock. Re-applying the raw callback
            // phase on top would reintroduce the source cadence the repair
            // removes, so the repaired cadence plan keeps the target. The clock
            // still observes every original, and a held frame probes admission.
            if (plan.originalNs && !repairing && !captureTiming)
                plan.originalNs = std::max(b.arrivalNs, timing.anchorNs + phase);
        }
        const uint64_t negotiatedPeriodNs = resolveCapture2xPeriodNs(period, f.view.transportIntervalNs);
        const int64_t capturePeriod100ns = to_100ns(negotiatedPeriodNs);
        const int64_t nominalPeriod100ns = to_100ns(period);
        const int64_t pairSpan100ns = anchor
            ? capturePairSpan100ns(anchor->frame.timestampNs, b.timestampNs, capturePeriod100ns, !continuous)
            : capturePeriod100ns;
        const int64_t timingAt100ns = to_100ns(clock_ns());
        const double clampedPresentMs = std::isfinite(presentCost) ? (std::clamp)(presentCost, 0.0, 100.0) : 0.0;
        const int64_t present100ns = static_cast<int64_t>(std::llround(clampedPresentMs * 10'000.0));
        const Capture2xPhaseInput capture2xInput{
            .eligibility = {
                .live = live,
                .localVfg = localVfg,
                .hasPlan = anchor.has_value() && plan.originalNs != 0,
                .continuous = continuous,
                .historyReset = historyBroken,
                .flowCut = flowCut,
                // The default repair switch is on even on regular 60 Hz
                // transport. Only a corrected sample belongs to its clock.
                .repairing = repairing && telemetry.shiftNs != 0,
                .halfRate = halfRateActive,
                .stretched = stretched,
                .promoted = promoted,
                .variable = variable,
                .holdInterval = content.holdInterval != 0,
                .fixedRefresh = f.view.pacingMode != 2,
                .customOutputRate = adaptive && telemetry.adaptiveTargetFps > 1,
                .smoothProfile = f.view.fgSmooth != 0,
                .sessionMultiplier = mult,
                .activeMultiplier = activeMult
            },
            .pairSpan100ns = pairSpan100ns,
            .capturePeriod100ns = capturePeriod100ns,
            .nominalPeriod100ns = nominalPeriod100ns,
            .baseWork100ns = budget.processingAllowance(timingAt100ns, capturePeriod100ns) + present100ns,
            .margin100ns = live ? to_100ns(timing.deadline_extra_ns()) : 0,
            .fallbackLead100ns = fallbackLead100ns
        };
        const auto capture2x = evaluateCapture2xPhase(
            pairBudgetClock, capture2xInput, [&](int64_t budgetInterval100ns) {
                const auto ratio = budget.fullLoadRatio(timingAt100ns, budgetInterval100ns);
                const int64_t learned = phaseHysteresis.apply(
                    timingAt100ns, ratio, budget.fgCost100ns(timingAt100ns));
                return Capture2xAllowance{ratio.has_value(), learned};
            });
        if (capture2x.bounded && capture2x.windowActive) {
            const uint64_t anchorBaseNs = captureTiming || repairing ? phaseArrivalNs : timing.anchorNs;
            const auto learned = boundedCapture2xTargetNs(std::min(anchorBaseNs, b.arrivalNs), b.arrivalNs,
                period, std::min(fallbackLead100ns, capture2x.extraPhase100ns));
            plan.originalNs = capture2xObsTarget(plan.originalNs, predecessor, period, learned);
            timing = liveClock.set_phase(plan.originalNs > anchorBaseNs ? plan.originalNs - anchorBaseNs : 0);
        } else {
            phaseHysteresis.reset();
        }
        // A bunched callback can reseed the cadence estimator before the front
        // original. Never schedule its successor's first slot in that old pair.
        if (!queue.empty())
            plan.follow_queued(predecessor, repairTail && lockedPeriod >= period_30hz && activeMult == 4 && !adaptive);
        record_input();
        if (dedupSamples % 30 == 0) log_dedup();
        const auto fid = ++reflexFrameId;
        const ContentFrame current{b, index};
        auto& pending = queue.emplace_back(PendingPair{anchor.value_or(current), current, telemetry, plan, 0, fid, hudEpoch});
        pending.shotParity = shotParity;
        pending.stretched = stretched;
        const bool resetHistory = historyBroken || !continuous || flowCut;
        // Only a successful admission advances both temporal trackers.
        // A live HUD epoch change alone never breaks subtitle continuity.
        historyBroken = true;
        pending.discontinuity = !continuous;
        // Reflex sleep is a pacing wait, not a submission dependency. The
        // queued predecessor already paces this overlap; never sleep across it.
        if (!overlap) reflex.sleep(clock_ns(), clock_ns);
        reflex.marker(ReflexMarker::SimulationStart, fid);
        reflex.marker(ReflexMarker::SimulationEnd, fid);
        reflex.marker(ReflexMarker::RenderSubmitStart, fid);
        if (routing == FlowRouting::NrUnavailable) {
            if (vfg && anchor && plan.originalNs) {
                ++summary.dropFlow;
                record(f, "drop_vfg_flow_unavailable", b, &anchor->frame, 0, telemetry);
            }
        } else if (interpolate && anchor && plan.originalNs) {
            const auto& a = anchor->frame;
            const auto stageStart = clock_ns();
            const bool pairLate = stageStart >= plan.synthetic_cutoff(activeMult - 1);
            const auto at = to_100ns(stageStart);
            const auto nominal = double(period) / 1e6;
            bool stepDown = false;
            if (localVfg && !promoted && !pairLate) {
                (void)backoff.check_nominal_growth(nominal);
                const auto grid = scanout.refreshGrid();
                const auto changed = overload.update({at, nominal, budget.limited(), -1, continuous,
                    scanoutP95, grid.period100ns / 10000.0});
                if (changed) {
                    if (prioReadback.d3dkmtActual >= 5) {
                        const auto dyn = set_d3dkmt_process_priority(changed > 0 ? 4 : 5, f.log);
                        trace(f, "event=gpu_overload engaged=%d d3dkmt_actual=%d\n", overload.engaged(), dyn.actual);
                    } else {
                        trace(f, "event=gpu_overload engaged=%d\n", overload.engaged());
                    }
                }
                const int64_t sustainInterval100ns = capture2x.bounded
                    ? capture2x.budgetInterval100ns
                    : to_100ns(period);
                stepDown = overload.engaged() || backoff.cooling(at) ||
                    !budget.admit({at, to_100ns(plan.synthetic_cutoff(activeMult - 1)), 0, presentCost}) ||
                    !budget.sustainableForInterval({at, sustainInterval100ns, presentCost});
                if (stepDown) {
                    budget.noteStepDown(at);
                    if (!backoff.cooling(at) && backoff.note_step_down(at, nominal))
                        trace(f, "event=backoff_begin b=%llu until=%lld\n", b.serial, backoff.cooldown_until());
                } else {
                    if (backoff.backoff_shift() && !backoff.probe_active())
                        trace(f, "event=backoff_recovery b=%llu\n", b.serial);
                    if (!backoff.probe_active()) backoff.note_admitted();
                    budget.noteFullEval(at);
                }
            }
            FgPairDesc pair{gpu.rawInput[anchor->index].Get(), gpu.rawInput[index].Get(), a.serial, b.serial, activeMult,
                !continuous, telemetry.shotCut, imported[index],
                [&] { record(f, "stage_queued", b, &a, 0, telemetry, clock_ns() - stageStart); },
                {}, overlap};
            pair.plan = steps;
            pair.cutSlot = shotParity;
            const PairLayout layout{decode_quality(f.view.quality), mult >= 2};
            pair.mixedForBudget = stepDown && layout.mixed_for_budget(activeMult);
            if (f.trace.enabled) {
                pair.onEnqueued = [&f, b, a, telemetry, native](uint64_t workNs, uint64_t endNs) {
                    record(f, native ? "cuda_enqueued" : "provider_enqueued", b, &a, 0, telemetry, workNs, endNs);
                    if (native) {
                        const auto runs = native->last_mode_runs();
                        trace(f, "event=cuda_modes b=%llu low=%u med=%u high=%u\n", b.serial, runs[0], runs[1], runs[2]);
                    }
                };
            }
            // Under budget pressure, skip pairs only when a lighter tier exists (High mixes with
            // Medium). Medium is the lightest tier both backends admit (Veyra's Performance
            // Edition DirectML graph), so dropping the whole pair there would turn overload into
            // zero generated frames instead of slightly late ones.
            const bool floorQuality = layout.quality == Quality::Medium;
            const bool skipPair = pairLate || (stepDown && !pair.mixedForBudget && !floorQuality);
            if (!skipPair && continuous) pair.reservedBank = vfg->try_reserve_bank();
            const bool staged = pair.reservedBank && gpu.prepare_pair(pair,
                {anchor->index, index, hudReset, telemetry.hudLock, resetHistory});
            const auto ticket = staged ? vfg->try_submit_pair(pair, anchor->index, index) : std::nullopt;
            if (!ticket && pair.reservedBank) {
                if (staged) gpu.retire_guards(*pair.reservedBank);
                vfg->release_reserved_bank(*pair.reservedBank);
            }
            if (ticket) {
                hudReset = false;
                historyBroken = false;
                pending.ticket.emplace(*ticket);
#ifdef OBS_NR_HAS_VFG_DML
                if (auto* dml = dynamic_cast<VfgDmlBackend*>(vfg)) {
                    gpu.mark_external_inputs_read(anchor->index, index);
                    const auto stats = dml->last_pair_stats();
                    trace(f, "event=dml_pair b=%llu high=%u med=%u count=%u\n",
                        b.serial, stats.highBackboneRuns, stats.medBackboneRuns, ticket->lastSubmittedSub);
                }
#endif
                pending.stageStart = stageStart;
                pending.learn = localVfg && !promoted && !stepDown;
                if (delayReady && b.serial == delayedSerial)
                    pending.readyAfter = (stretched ? plan.target(1) : stageStart) + delayReady * ms;
                if (promoted) trace(f, "event=fg_smooth_3x b=%llu gap_ns=%llu learn=%d\n", b.serial, gap, pending.learn);
                if (steps.count) trace(f, "event=fractional b=%llu count=%u t=%.2f,%.2f,%.2f\n",
                    b.serial, steps.count, steps.timesteps[0], steps.timesteps[1], steps.timesteps[2]);
                if (overlap) {
                    ++summary.tailEnqueues;
                    trace(f, "event=tail_staged b=%llu predecessor_b=%llu stage_start_ns=%llu stage_return_ns=%llu "
                        "predecessor_due_ns=%llu\n", b.serial, queue.front().currFrame.frame.serial, stageStart,
                        clock_ns(), queue.front().plan.originalNs);
                }
                retired[ticket->slotParity].reset(); // The backend proved both GPU timelines complete.
                trace(f, "event=pair_admitted b=%llu bank=%u shot_slot=%u depth=%zu prior_fence=%llu completed=%llu\n",
                    b.serial, ticket->slotParity, shotParity, queue.size(), lastRetire[ticket->slotParity], pairRetireFence->GetCompletedValue());
            } else {
                const bool waiting = std::any_of(retired.begin(), retired.end(), [](const auto& bank) { return bank.has_value(); });
                record(f, stepDown ? "drop_vfg_budget" : pairLate ? "drop_vfg_pair_late" :
                    waiting ? "drop_vfg_gpu_busy" : "drop_vfg_stage_busy", b, &a, 0, pending.telemetry);
            }
        } else if (vfg && !continuous) record(f, "drop_vfg_discontinuity", b, nullptr, 0, telemetry);
        reflex.marker(ReflexMarker::RenderSubmitEnd, fid);
        if (live) {
            timing = liveClock.resolve_fg(pending.ticket.has_value());
            if (plan.originalNs) pending.plan.originalNs = timing.fgHeld ? timing.realTargetNs : plan.originalNs;
            pending.extraNs = timing.deadline_extra_ns();
            if (uniqueOrdinal % 15 == 0) trace(f,
                "[live-anchor] b=%llu locked=%d clockDriftPpm=%.2f callbackMinusAnchorMs=%.3f callbackJitterMs=%.3f phaseMs=%.3f deadlineExtraMs=%.3f snaps=%llu fgHeld=%d real_target_ns=%llu\n",
                b.serial, timing.locked, timing.clockDriftPpm, timing.callbackMinusAnchorMs, timing.callbackJitterMs,
                timing.phaseMs, timing.deadlineExtraMs, timing.snaps, timing.fgHeld, pending.plan.originalNs ? pending.plan.originalNs : b.arrivalNs);
        }
        pending.deadlineNs = pending.plan.originalNs ?
            pending.plan.originalNs + OriginalLateness::grace(pending.plan.periodNs) + pending.extraNs : b.arrivalNs + 50 * ms;
        return true;
    };
    while (f.active()) {
        if (faultArm.h && WaitForSingleObject(faultArm.h, 0) == WAIT_OBJECT_0) throw std::runtime_error("test_live_consumer_fault");
        if (const LONG aff = f.pendingAffinityLog.exchange(-1, std::memory_order_acq_rel); aff >= 0)
            fprintf(f.log, "event=display_affinity affinity=0x%lX\n", static_cast<DWORD>(aff));
        sync_reflex(); sync_affinity(); sync_hud_lock();
        const auto now = clock_ns();
        if (now >= nextScanout) {
            if (const auto epoch = f.split.displayEpoch.load(); epoch != displayEpoch) {
                displayEpoch = epoch;
                monitorHz = window_refresh(f.window);
                scanout.setNominalRefreshHz(monitorHz);
                scanout.reset();
                resetTiming();
            }
            while (!scanoutDelays.empty() && to_100ns(now) - scanoutDelays.front().first > 10'000'000)
                scanoutDelays.pop_front();
            scanoutP95 = -1;
            if (scanoutDelays.size() >= 3) {
                std::array<double, 128> samples{};
                std::transform(scanoutDelays.begin(), scanoutDelays.end(), samples.begin(),
                    [](const auto& sample) { return sample.second; });
                const auto rank = (scanoutDelays.size() * 95 + 99) / 100 - 1;
                std::nth_element(samples.begin(), samples.begin() + rank, samples.begin() + scanoutDelays.size());
                scanoutP95 = samples[rank];
            }
            if (f.trace.enabled) {
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                const auto report = scanout.snapshot(qpc.QuadPart, scanout.isRunning());
                trace(f, "event=scanout provider=%s supported=%d displayed=%llu repeats=%llu drops=%llu fps=%.3f p95_ms=%.3f\n",
                    xeFgOwnsPresent ? "xefg" : "local", report.supported, report.displayedTotal, report.repeatsTotal,
                    report.dropsTotal, report.fps, scanoutP95);
            }
            nextScanout = now + 200 * ms;
        }
        if (summarizeFrames && now - summaryStart >= 5000 * ms) {
            fprintf(f.log, "event=vfg_frame_summary window_ms=%llu backend=%s originals=%llu repeats=%llu decimated=%llu "
                "sub_ok=%llu sub_late=%llu sub_busy=%llu drop_orig_late=%llu drop_flow=%llu resets=%llu content_fps=%.3f tail_enqueues=%llu "
                "border_guard=%u border_presented=%llu\n",
                (now - summaryStart) / ms, vfg->name(), summary.originals, summary.repeats, summary.decimated,
                summary.subOk, summary.subLate, summary.subBusy, summary.dropOrigLate, summary.dropFlow, summary.resets, contentFps,
                summary.tailEnqueues, f.view.borderGuard, summary.borderPresented);
            summary = {};
            summaryStart = now;
        }
        auto wake = now + 4 * ms;
        bool stalled = false;
        for (auto& bank : retired) if (bank) {
            const auto completed = pairRetireFence->GetCompletedValue();
            if (completed == UINT64_MAX) check(DXGI_ERROR_DEVICE_REMOVED, "pair retirement device lost");
            if (completed >= bank->value && (backendFault ||
                vfg->retired_work_complete(bank->ticket))) {
                bank.reset();
            } else if (now - bank->since >= 1500 * ms) {
                if (!recoverySince) {
                    trace_event(f, "event=error reason=bank_wait_timeout bank=%u fence=%llu completed=%llu waited_ms=%llu\n",
                        bank->ticket.slotParity, bank->value, completed, (now - bank->since) / ms);
                    recoverySince = now;
                    reset("bank_timeout");
                }
                stalled = true;
                break;
            }
        }
        if (stalled && now - recoverySince >= 240 * ms) drain_failure();
        if (!stalled) {
            if (recoverySince) { trace_event(f, "event=bank_wait_recovered\n"); recoverySince = 0; }
            // One private IPC lookahead can detect a boundary while both pairs
            // are live. It does not compare or enter the backend until Step B.
            if (!incoming) ingest();
            if (!f.active()) break;
            const bool advanced = !queue.empty() && advance(wake);
            const bool overlap = incoming && overlap_tail();
            const bool canQueue = queue.size() < batchCapacity || overlap;
            const bool canCompareAhead = incoming && !canQueue && queue.size() == 1 && vfg && !vfg->owns_presentation() &&
                lastPeriod >= period_30hz && mult == max_multiplier && !incoming->compareStart;
            const bool admitted = incoming && (canQueue || canCompareAhead) && admit(canQueue, overlap);
            if (advanced || admitted) { f.beat(); continue; }
            if (incoming && canQueue) wake = std::min(wake, clock_ns() + 350'000);
        }
        f.beat();
        (void)paceTimer.until(to_100ns(wake), [&] { return !f.active(); },
            {consumer.frame_event(), compareReady.h, f.parent});
    }
    drain(state(f.view) == 2 ? "resize" : "stop");
    if (incoming) record(f, "input", incoming->copy.frame, nullptr, 0, incoming->telemetry, 0, incoming->receivedNs);
    if (dedupSamples) log_dedup();
    };
    const auto shutdown = [&](bool) {
    if (InterlockedCompareExchange(&f.view.drainFailed, 0, 0)) return false;
    gpu.discard_compare();
    PostMessageW(f.window, WM_CANCELMODE, 0, 0);
    // Both queues must be idle before releasing their resources or acknowledging
    // a resize. In particular, a successful Present only submits draw work.
    ComPtr<ID3D12Fence> drainFence;
    if (FAILED(gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&drainFence))))
        drain_failure();
    Handle drainEvent;
    drainEvent.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!drainEvent.h) drain_failure();
    const bool failDrain = fixture_ms(f.view, L"OBS_NR_TEST_FAIL_DRAIN_MS") != 0;
    const auto drain = [&](ID3D12CommandQueue* queue, UINT64 value) {
        if (failDrain) drain_failure();
        if (FAILED(queue->Signal(drainFence.Get(), value)) ||
            FAILED(drainFence->SetEventOnCompletion(value, drainEvent.h))) drain_failure();
        if (WaitForSingleObject(drainEvent.h, 240) != WAIT_OBJECT_0)
            drain_failure();
        const auto completed = drainFence->GetCompletedValue();
        if (completed == UINT64_MAX || completed < value)
            drain_failure();
    };
    try {
        drain(gpu.ipcQueue.Get(), 1);
        drain(gpu.drawQueue.Get(), 2);
        if (vfg) vfg->synchronize(); // Do not acknowledge a failed CUDA drain.
    } catch (const std::exception& error) {
        fprintf(f.log, "event=error message=%s\n", error.what());
        drain_failure();
    } catch (...) {
        drain_failure();
    }
    if (const auto stall = fixture_ms(f.view, L"OBS_NR_TEST_STALL_TEARDOWN_MS")) {
        fprintf(f.log, "event=test_teardown_stalled delay_ms=%lu\n", stall);
        Sleep(stall);
    }
    try {
        if (backend && !backend->close()) drain_failure();
    } catch (...) {
        drain_failure();
    }
    backend.reset();
    if (consumer.close() != ipc::Status::Closed) check(E_FAIL, "IPC drain incomplete");
    f.split.reset(false);
    return false;
    };
    run_generation(work, shutdown);
}
} // namespace
} // namespace nr::fg::vfg

int wmain(int argc, wchar_t** argv)
{
    using namespace nr::fg::vfg;
    // The launch multiplier is carried numerically: "off" or "<n>x" for
    // 1..6, so the opt-in 6x request reaches the presenter as argv, not only
    // through the shared header. Anything else exits 2 before any session I/O.
    uint32_t cliMult = 0;
    if (argc == 6) {
        if (wcscmp(argv[5], L"off") == 0) {
            cliMult = 1;
        } else {
            const auto* text = argv[5];
            uint64_t value = 0;
            bool digits = false;
            while (*text >= L'0' && *text <= L'9') {
                digits = true;
                value = value * 10 + static_cast<uint64_t>(*text - L'0');
                if (value > 6) break;
                ++text;
            }
            if (digits && value >= 1 && value <= 6 && text[0] == L'x' && text[1] == L'\0')
                cliMult = static_cast<uint32_t>(value);
        }
    }
    if (!cliMult) return 2;

    const auto handle = [](const wchar_t* s) {
        wchar_t* end{};
        const auto n = wcstoull(s, &end, 10);
        return n && !*end ? reinterpret_cast<HANDLE>(static_cast<uintptr_t>(n)) : nullptr;
    };
    Handle parent, mapping;
    parent.h = handle(argv[1]);
    mapping.h = handle(argv[2]);
    if (!parent.h || !mapping.h) return 2;
    auto* view = static_cast<Session*>(MapViewOfFile(mapping.h, FILE_MAP_WRITE, 0, 0, sizeof(Session)));
    if (!view) return 2;
    struct View { Session* p; ~View() { UnmapViewOfFile(p); } } map{view};

    const bool isPipeLog = wcsncmp(argv[4], L"\\\\.\\pipe\\", 9) == 0;
    const HANDLE logHandle = CreateFileW(argv[4],
        isPipeLog ? GENERIC_WRITE : FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        isPipeLog ? OPEN_EXISTING : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logHandle == INVALID_HANDLE_VALUE) return 2;
    const int logFd = _open_osfhandle(reinterpret_cast<intptr_t>(logHandle), _O_APPEND | _O_BINARY);
    if (logFd == -1) { CloseHandle(logHandle); return 2; }
    FILE* file = _fdopen(logFd, "ab");
    if (!file) { _close(logFd); return 2; }
    std::unique_ptr<FILE, decltype(&fclose)> log(file, &fclose);
    setvbuf(file, nullptr, _IONBF, 0);
    if (!validate_session_header(*view)) {
        fprintf(file, "event=error message=unsupported_session_version\n");
        return 2;
    }
    if (view->launchEpoch != 1 || view->backend == Backend::NativeVfg)
        SetEnvironmentVariableW(L"OBS_NR_TEST_REJECT_FIRST_IMPORT", nullptr);
    fprintf(file, "event=session_started backend=%s pid=%lu epoch=%llu\n", backend_name(view->backend),
        GetCurrentProcessId(), static_cast<unsigned long long>(view->launchEpoch));

    // Wait briefly for offer() if monitorId is supplied through Session
    DeadlineWait offerWait;
    while (state(*view) == 0 && WaitForSingleObject(parent.h, 0) == WAIT_TIMEOUT)
        (void)offerWait.slice(2.0, {parent.h});
    if (state(*view) < 0) return 0;

    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        (void)SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    MonitorPick target{};
#ifdef OBS_NR_VFG_QA_ACTION
    const auto reject = [&](const char* reason) {
        fprintf(file, "event=qa_monitor_rejected reason=%s\n", reason);
        return 2;
    };
    const DWORD len = GetEnvironmentVariableW(L"OBS_NR_VFG_QA_MONITOR", target.wantedId, ARRAYSIZE(target.wantedId));
    if (!len || len >= ARRAYSIZE(target.wantedId)) return reject("missing_or_invalid_selector");
    if (!EnumDisplayMonitors(nullptr, nullptr, enum_monitors, reinterpret_cast<LPARAM>(&target))) return reject("enumeration_failed");
    if (!target.matches) return reject("no_active_match");
    if (target.matches != 1 || target.cloned) return reject("ambiguous_or_cloned");
    if (target.info.dwFlags & MONITORINFOF_PRIMARY) return reject("primary_target");
    RECT bounds = target.info.rcMonitor;
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return reject("invalid_rectangle");
#else
    if (view->monitorId[0]) wcscpy_s(target.wantedId, view->monitorId);
    EnumDisplayMonitors(nullptr, nullptr, enum_monitors, reinterpret_cast<LPARAM>(&target));
    RECT bounds{0, 0, static_cast<LONG>(view->width), static_cast<LONG>(view->height)};
    if (target.matches >= 1) {
        bounds = target.info.rcMonitor;
    } else if (target.fallbackNonPrimary) {
        bounds = target.fallbackNonPrimaryInfo.rcMonitor;
    } else if (target.fallbackPrimary) {
        bounds = target.fallbackPrimaryInfo.rcMonitor;
    }
#endif

    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ObsNrVfgPreviewWindow";
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        auto* split = reinterpret_cast<SplitState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == workerFinished) return 0;
        if (msg == WM_DISPLAYCHANGE && split) ++split->displayEpoch;
        if (msg == reveal) {
            auto* s = split ? split->session : nullptr;
            if (s && state(*s) == 1) {
                const DWORD affinity = display_affinity(InterlockedCompareExchange(&s->hideFromCapture, 0, 0));
                SetWindowDisplayAffinity(hwnd, affinity);
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            }
            return 0;
        }
        if (msg == syncAffinity) {
            auto* s = split ? split->session : nullptr;
            const DWORD affinity = s ? display_affinity(InterlockedCompareExchange(&s->hideFromCapture, 0, 0))
                                     : static_cast<DWORD>(wp ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
            SetWindowDisplayAffinity(hwnd, affinity);
            return 0;
        }
        if (split && (msg == WM_LBUTTONDOWN || msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP ||
            msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE)) {
            std::unique_lock lock(split->mutex);
            if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
                split->dragging = false;
                lock.unlock();
                if (msg == WM_CANCELMODE && GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            RECT client{};
            if (!split->enabled || !GetClientRect(hwnd, &client) || client.right <= 0) {
                split->dragging = false;
                return 0;
            }
            const int x = std::clamp(GET_X_LPARAM(lp), 0, static_cast<int>(client.right));
            if (msg == WM_LBUTTONDOWN) {
                const int divider = static_cast<int>(static_cast<int64_t>(client.right) * split->percent / 100);
                if (std::abs(x - divider) > 12) return 0;
                SetCapture(hwnd);
                split->dragging = GetCapture() == hwnd;
            }
            if (split->dragging) {
                split->percent = static_cast<uint32_t>((static_cast<int64_t>(x) * 100 + client.right / 2) / client.right);
                split->overridden = true;
                if (msg == WM_LBUTTONUP) {
                    split->dragging = false;
                    lock.unlock();
                    ReleaseCapture();
                }
            }
            return 0;
        }
        if (msg == WM_CLOSE || (msg == WM_KEYDOWN && wp == VK_ESCAPE)
#ifdef OBS_NR_VFG_QA_ACTION
            || msg == WM_DISPLAYCHANGE
#endif
        ) {
            auto* s = split ? split->session : nullptr;
            if (s) {
                if (msg != WM_DISPLAYCHANGE)
                    stamp_exit_reason(*s, ExitReason::UserClosed);
                InterlockedExchange64(&s->state, -1);
            }
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    };
    if (!RegisterClassW(&wc)) return 2;

#ifdef OBS_NR_VFG_QA_ACTION
    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_NOACTIVATE;
#else
    const DWORD exStyle = WS_EX_NOACTIVATE;
#endif
    auto window = CreateWindowExW(exStyle, wc.lpszClassName, L"OBS NVIDIA VFG",
        WS_POPUP, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!window) return 2;

#ifdef OBS_NR_VFG_QA_ACTION
    RECT actual{};
    if (MonitorFromWindow(window, MONITOR_DEFAULTTONULL) != target.handle ||
        !GetWindowRect(window, &actual) || !EqualRect(&actual, &bounds)) {
        DestroyWindow(window);
        return reject("window_position_mismatch");
    }
    fprintf(file, "event=qa_monitor_selected id=%ls device=%ls rect=%ld,%ld,%ld,%ld primary=0\n",
        target.wantedId, target.info.szDevice, bounds.left, bounds.top, bounds.right, bounds.bottom);
#endif
    SplitState split;
    split.session = view;
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&split));
    const LONG initialHide = InterlockedCompareExchange(&view->hideFromCapture, 0, 0) ? 1 : 0;
    const DWORD initialAffinity = display_affinity(initialHide);
    if (!SetWindowDisplayAffinity(window, initialAffinity)) {
        fprintf(file, "event=display_affinity_failed affinity=0x%lX err=%lu\n",
            initialAffinity, GetLastError());
        if (initialHide) { DestroyWindow(window); return 2; }
    } else {
        fprintf(file, "event=display_affinity affinity=0x%lX\n", initialAffinity);
    }

    const auto hudScale = hud::scale_for(view->width, view->height,
        static_cast<uint32_t>(bounds.right - bounds.left), static_cast<uint32_t>(bounds.bottom - bounds.top),
        GetDpiForWindow(window));
    const auto traceConfig = trace_config_from_env();
    Feed feed{*view, parent.h, window, file, argv[3], cliMult, hudScale, split};
    feed.trace.file = logHandle;
    feed.trace.stream = file;
    feed.trace.enabled = traceConfig.enabled;
    feed.trace.limitBytes = traceConfig.limitBytes;
    Handle workerDone;
    workerDone.h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!workerDone.h) {
        fprintf(file, "event=error message=worker_done_event_failed\n");
        DestroyWindow(window);
        return 2;
    }
    const auto watchdog = SetTimer(window, 1, 200, nullptr);
    if (!watchdog) {
        fprintf(file, "event=error message=watchdog_timer_failed\n");
        DestroyWindow(window);
        return 2;
    }
    std::thread worker([&] {
        (void)SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        try {
            while (!feed.stopped()) {
                const auto current = state(*view);
                if (current == 1) {
                    frames(feed);
                } else if (current == 2) {
                    if (InterlockedCompareExchange64(&view->state, 3, 2) == 2)
                        fprintf(file, "event=resize_drained hwnd=%p\n", static_cast<void*>(window));
                } else if (current != 0 && current != 3) {
                    check(E_INVALIDARG, "invalid presenter state");
                }
                feed.beat();
                if (state(*view) != 1) WaitForSingleObject(parent.h, 10);
            }
            feed.result.store(0);
        }
        catch (const std::exception& e) {
            stamp_exit_reason(*view, ExitReason::Fault);
            InterlockedExchange64(&view->state, -1);
            fprintf(file, "event=error message=%s\n", e.what());
            if (const auto stall = fixture_ms(*view, L"OBS_NR_TEST_FAULT_EXIT_DELAY_MS")) Sleep(stall);
            feed.result.store(1);
        }
        SetEvent(workerDone.h);
        PostMessageW(window, workerFinished, 0, 0);
    });
    MSG msg{};
    while (feed.result.load() < 0 && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER) {
            const auto initializing = feed.initializing.load();
            const auto heartbeat = feed.heartbeat.load();
            const auto elapsed = clock_ns() - heartbeat;
            const auto timeout = (initializing ? 15000 : 2000) * ms;
            if (feed.stopped()) {
                break;
            } else if (elapsed > timeout) {
                InterlockedExchange(&view->watchdogInitializing, initializing ? 1 : 0);
                InterlockedExchange64(&view->watchdogElapsedMs,
                    static_cast<LONG64>(std::max<int64_t>(1, elapsed / ms)));
                stamp_exit_reason(*view, ExitReason::Watchdog);
                break;
            }
            DWORD currentAffinity = WDA_NONE;
            const DWORD wantedAffinity = display_affinity(InterlockedCompareExchange(&view->hideFromCapture, 0, 0));
            if (GetWindowDisplayAffinity(window, &currentAffinity) && currentAffinity != wantedAffinity) {
                if (SetWindowDisplayAffinity(window, wantedAffinity))
                    feed.pendingAffinityLog.store(static_cast<LONG>(wantedAffinity), std::memory_order_release);
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (feed.stopped()) break;
    }
    KillTimer(window, watchdog);
    InterlockedExchange64(&view->state, -1);
    ShowWindow(window, SW_HIDE);
    if (WaitForSingleObject(workerDone.h, static_cast<DWORD>(teardown_budget_ms)) != WAIT_OBJECT_0) {
        const auto reason = read_exit_reason(*view);
        InterlockedExchange(&view->forceTerminated, 1);
        TerminateProcess(GetCurrentProcess(), reason == ExitReason::UserClosed ? 0u : 2u);
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    worker.join();
    DestroyWindow(window);
    const auto reason = read_exit_reason(*view);
    const auto result = feed.result.load();
    fprintf(file, "event=session_finished exit_reason=%ld worker_result=%d\n", static_cast<LONG>(reason), result);
    return reason == ExitReason::Watchdog ? 2 : result == 0 ? 0 : 1;
}
