// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include "fg_flow_counts.h"
#include "fg_monitor_text.h"
#include "../nr_flow_broker.h"
#include "../obs_filter.h"
#include "../obs_upscale_filter.h"
#include "../obs_split_compare.h"
#include "../obs_quality_trace.h"
#include "sr_display.h"
#include <obs-module.h>
#include <graphics/vec4.h>
#include <util/bmem.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#ifdef OBS_NR_VFG_QA_ACTION
#include <charconv>
#include <string_view>
#endif

namespace nr::fg::vfg {
namespace {
using Microsoft::WRL::ComPtr;
constexpr char qualityKey[] = "vfg_quality_mode";
constexpr char legacyQualityKey[] = "vfg_quality";
constexpr char quickPresetKey[] = "vfg_quick_preset";
constexpr char showAdvancedKey[] = "vfg_show_advanced";
constexpr char dedupModeKey[] = "vfg_dedup_mode";
constexpr char liveAnchorKey[] = "vfg_live_anchor";
constexpr char xefgMfgUnlockKey[] = "vfg_xefg_mfg_unlock";
constexpr char xefgPacingKey[] = "vfg_xefg_pacing";
constexpr char dlssgDllPathKey[] = "vfg_dlssg_dll_path";
constexpr char qualityWarningKey[] = "vfg_quality_warning";
constexpr char perfOptimizedKey[] = "vfg_perf_optimized";
constexpr char flowResolutionKey[] = "vfg_flow_resolution";
constexpr char fgSmoothKey[] = "vfg_fg_smooth";
constexpr char subtitleHoldKey[] = "vfg_subtitle_hold";
constexpr char dynamicHudKey[] = "vfg_dynamic_hud";
constexpr char fgAntiFlickerKey[] = "vfg_anti_flicker";
constexpr char borderGuardKey[] = "vfg_border_guard";
constexpr char backoffMaxSecKey[] = "vfg_backoff_max_sec";

constexpr char hdrConvertEffect[] = R"effect(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float linear_scale;
sampler_state point_clamp {
    Filter = Point;
    AddressU = Clamp;
    AddressV = Clamp;
};
struct VertData {
    float4 pos : POSITION;
    float2 uv : TEXCOORD0;
};
VertData VSMain(VertData v) {
    v.pos = mul(float4(v.pos.xyz, 1.0), ViewProj);
    return v;
}
float3 pq_encode(float3 nitsNorm) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 128.0;
    const float c3 = 2392.0 / 128.0;
    float3 p = pow(saturate(nitsNorm), m1);
    return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}
float4 PSToPq(VertData v) : TARGET {
    float4 s = image.Sample(point_clamp, v.uv);
    float3 c = s.rgb * linear_scale;
    float3 bt2020 = float3(
        0.627403896 * c.r + 0.329283038 * c.g + 0.043313066 * c.b,
        0.069097289 * c.r + 0.919540395 * c.g + 0.011362316 * c.b,
        0.016391439 * c.r + 0.088013308 * c.g + 0.895595253 * c.b
    );
    return float4(pq_encode(bt2020), saturate(s.a));
}
float4 PSScaleScRgb(VertData v) : TARGET {
    float4 s = image.Sample(point_clamp, v.uv);
    return float4(s.rgb * linear_scale, s.a);
}
technique ToPq {
    pass {
        vertex_shader = VSMain(v);
        pixel_shader = PSToPq(v);
    }
}
technique ScaleScRgb {
    pass {
        vertex_shader = VSMain(v);
        pixel_shader = PSScaleScRgb(v);
    }
}
)effect";

struct CaptureScope {
    gs_texrender_t* buffer;
    bool begun = false;
    const bool srgb = gs_framebuffer_srgb_enabled(), linear = gs_get_linear_srgb();
    const gs_cull_mode cull = gs_get_cull_mode();
    explicit CaptureScope(gs_texrender_t* value) : buffer(value) { gs_blend_state_push(); }
    ~CaptureScope()
    {
        if (begun) gs_texrender_end(buffer);
        gs_enable_framebuffer_srgb(srgb);
        gs_set_linear_srgb(linear);
        gs_set_cull_mode(cull);
        gs_blend_state_pop();
    }
};

struct MonitorItem {
    std::string label;
    std::string deviceId;
};

struct Tap {
    explicit Tap(obs_source_t* s) : source(s) {}
    obs_source_t* source;
    std::mutex command;
    std::unique_ptr<Controller> controller;
    std::unique_ptr<ipc::Producer> producer;
    obs_upscale::Filter* upscale{};
    split::Setting splitSetting;
    split::Canvas splitCanvas;
    gs_texrender_t* capture{};
    gs_texrender_t* convertAfter{};
    gs_texrender_t* convertBefore{};
    gs_effect_t* hdrEffect{};
    bool hdrEffectAttempted{};
    gs_color_format activeCaptureFormat{GS_UNKNOWN};
    gs_color_space activeSourceSpace{GS_CS_SRGB};
    DXGI_FORMAT activeFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_COLOR_SPACE_TYPE activeColorSpace{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
    obs_source_t* target{};
    uint32_t previousWidth{}, previousHeight{};
    uint32_t activeWidth{}, activeHeight{};
    bool activeSplit{};
    uint32_t multiplier{2};
    std::atomic_uint32_t runningMultiplier{}; // Running launch, not the next settings-sheet request.
    Quality quality{Quality::Medium};
    uint32_t vfgPerfOptimized{1};
    uint32_t vfgFlowResolution{default_vfg_flow_resolution};
    uint32_t fgSmooth{};
    uint32_t subtitleHold{};
    uint32_t dynamicHud{};
    uint32_t fgAntiFlicker{};
    uint32_t borderGuard{};
    uint32_t vfgBackoffMaxSec{default_vfg_backoff_max_sec};
    uint32_t dedupMode{static_cast<uint32_t>(DedupMode::Auto)};
    uint32_t liveAnchor{1};
    Backend backend{};
    uint32_t gpuShotChange{}, hudLock{}, pacingRepair{}, adaptiveFg{}, adaptiveTargetFps{};
    // XeFG-only opt-in bits; zero for every other backend. Default-off.
    uint32_t xefgStabilityMask{};
    bool xefgMfgUnlock{};
    bool xefgPacing{};
    // The last user-requested count before any normalization, so the sheet can
    // still explain a cap after the saved value has been rewritten to the
    // offered count.
    uint32_t lastRequestedMultiplier{};
    bool sharedNvof{true};
    // Locale key of the last refused launch; cleared by the next settings apply
    // or successful launch so a stale refusal never masquerades as current.
    std::string lastRefusal;
    uint32_t fpsOverlay{1};
    uint32_t lowLatency{1};
    uint32_t gpuPriority{1};
    bool hideFromCapture{false};
    std::string monitorId;
    std::string dlssgDllPath;
    uint64_t lastTick{};
    uint64_t rejectedSinceNs{};
    uint64_t retiredGeneration{};
    bool breakPair{};
    bool resizing{};
    bool stopping{true};
    // Upstream Shared NVOF discovery. The NR filter publishes its instance and
    // resource generation through nr_sampler_snapshot; the broker is keyed by
    // exactly that pair.
    bool nrPresent{};
    bool nrEnabled{};
    uint64_t nrInstance{}, nrGeneration{};
    uint32_t nrWidth{}, nrHeight{};
    uint32_t activeGuidesWidth{}, activeGuidesHeight{};
    FlowCounts flowCounts;
    uint32_t flowLoggedOwner{0xffffffffu};
    uint64_t srPathGeneration{};
    int srPathChoice{-1};
    const nr::FlowBroker* flowCacheBroker{};
    uint64_t flowCacheGeneration{};
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 4> flowMotion;
    std::array<Microsoft::WRL::ComPtr<ID3D11Fence>, 4> flowReady, flowReturn;
    std::array<HANDLE, 4> flowMotionHandle{}, flowReadyHandle{}, flowReturnHandle{};
    std::atomic_bool testCheckpointUsed{};
    std::atomic_bool hideSourceCanvas{false};
    std::atomic_bool vfgActive{false};
    std::atomic_bool detached{false};
};
std::atomic_uint64_t nextTap{0};

struct UpstreamNr {
    obs_source_t* filter{};
    uint64_t instance{}, generation{};
    uint32_t width{}, height{};
    int64_t admission{};
};

// Calls the NR filter's read-only sampler observation. The contract is the one
// nr-qa-host uses; an unrelated source answers false and is skipped.
bool sample_nr(obs_source_t* filter, UpstreamNr& out)
{
    if (!filter) return false;
    calldata_t data;
    calldata_init(&data);
    struct Free { calldata_t* value; ~Free() { calldata_free(value); } } free{&data};
    if (!proc_handler_call(obs_source_get_proc_handler(filter), "nr_sampler_snapshot", &data)) return false;
    out.filter = filter;
    out.instance = static_cast<uint64_t>(calldata_int(&data, "instance"));
    out.generation = static_cast<uint64_t>(calldata_int(&data, "resource_generation"));
    out.width = static_cast<uint32_t>(std::max<int64_t>(0, calldata_int(&data, "width")));
    out.height = static_cast<uint32_t>(std::max<int64_t>(0, calldata_int(&data, "height")));
    out.admission = calldata_int(&data, "admission");
    return out.instance != 0;
}

std::optional<UpstreamNr> upstream_nr(obs_source_t* parent, obs_source_t* self)
{
    if (!parent) return std::nullopt;
    struct Probe { obs_source_t* self; std::optional<UpstreamNr> found; } probe{self, std::nullopt};
    obs_source_enum_filters(parent, [](obs_source_t*, obs_source_t* child, void* opaque) {
        auto& p = *static_cast<Probe*>(opaque);
        if (p.found || child == p.self) return;
        UpstreamNr nr;
        if (sample_nr(child, nr)) p.found = nr;
    }, &probe);
    return probe.found;
}

// Reads the SR filter's read-only per-draw telemetry. The handler is registered
// by obs_upscale::create on the source that owns the integrated SR; a draw with
// no SR at all leaves `answered` false and the extent fallback in charge.
SrPresentSignal sample_sr(obs_source_t* source)
{
    SrPresentSignal signal;
    if (!source) return signal;
    calldata_t data;
    calldata_init(&data);
    struct Free { calldata_t* value; ~Free() { calldata_free(value); } } free{&data};
    if (!proc_handler_call(obs_source_get_proc_handler(source), "sr_flow_snapshot", &data)) return signal;
    signal.answered = true;
    calldata_get_bool(&data, "temporal", &signal.temporal);
    calldata_get_bool(&data, "upscaled", &signal.upscaled);
    signal.presentTick = static_cast<uint64_t>(std::max<int64_t>(0, calldata_int(&data, "present_tick")));
    signal.capturedTick = static_cast<uint64_t>(std::max<int64_t>(0, calldata_int(&data, "captured_tick")));
    return signal;
}

const char* flow_owner_name(nr::FlowOwnerPolicy owner)
{
    switch (owner) {
    case nr::FlowOwnerPolicy::NrOwned: return "nr_owned";
    case nr::FlowOwnerPolicy::ConsumerFallback: return "consumer_fallback";
    case nr::FlowOwnerPolicy::Unavailable: return "unavailable";
    }
    return "invalid";
}

const char* flow_provenance_name(nr::FlowProvenance value)
{
    switch (value) {
    case nr::FlowProvenance::Valid: return "valid";
    case nr::FlowProvenance::DedupReused: return "dedup_reused";
    case nr::FlowProvenance::HeldPrevious: return "held_previous";
    case nr::FlowProvenance::Reset: return "reset";
    case nr::FlowProvenance::Discontinuity: return "discontinuity";
    case nr::FlowProvenance::Unknown: return "unknown";
    }
    return "invalid";
}

void clear_flow_cache(Tap& tap) noexcept;

std::vector<MonitorItem> list_monitors()
{
    std::vector<MonitorItem> list;
    struct Arg { std::vector<MonitorItem>* list; };
    Arg arg{&list};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* a = reinterpret_cast<Arg*>(lp);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) return TRUE;
        std::wstring devId;
        std::wstring friendly;
        for (DWORD i = 0;; ++i) {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (!EnumDisplayDevicesW(mi.szDevice, i, &dd, EDD_GET_DEVICE_INTERFACE_NAME)) break;
            if (!(dd.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
            devId = dd.DeviceID;
            friendly = dd.DeviceString;
            break;
        }
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm);
        const long w = mi.rcMonitor.right - mi.rcMonitor.left;
        const long h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        const bool primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        std::string label = wide_to_utf8(mi.szDevice) + " (" + std::to_string(w) + "x" + std::to_string(h) +
            " @ " + std::to_string(dm.dmDisplayFrequency) + "Hz" +
            (primary ? std::string(", ") + obs_module_text("VFG.Monitor.Primary") : "") + ")";
        a->list->push_back({std::move(label), wide_to_utf8(devId.c_str())});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&arg));
    return list;
}

void log_flow_summary(const FlowCounts& counts, const char* cause) noexcept
{
    if (counts.eligible || counts.reused)
        blog(LOG_INFO, "[vfg-shared] summary frames=%llu shared=%llu hit_rate=%.4f reused=%llu cause=%s reused_shared=%llu reused_resets=%llu",
            static_cast<unsigned long long>(counts.eligible), static_cast<unsigned long long>(counts.hits),
            counts.eligible ? static_cast<double>(counts.hits) / static_cast<double>(counts.eligible) : 0.0,
            static_cast<unsigned long long>(counts.reused), cause,
            static_cast<unsigned long long>(counts.reusedShared), static_cast<unsigned long long>(counts.reusedResets));
}

void disconnect(Tap& tap, const char* cause, bool userStop = false) noexcept
{
    log_flow_summary(tap.flowCounts, cause);
    tap.flowCounts = {};
    clear_flow_cache(tap);
    tap.flowCacheBroker = nullptr;
    tap.flowCacheGeneration = 0;
    if (tap.controller) tap.controller->request_stop(userStop);
    if (tap.producer) {
        tap.retiredGeneration = tap.producer->generation();
        blog(LOG_INFO, "[vfg] original selected generation=%llu qpc_ns=%llu reason=%s",
            static_cast<unsigned long long>(tap.producer->generation()),
            static_cast<unsigned long long>(clock_ns()), cause);
        tap.producer.reset();
    }
    tap.activeWidth = 0;
    tap.runningMultiplier = 0;
    tap.activeHeight = 0;
    tap.activeFormat = DXGI_FORMAT_UNKNOWN;
    tap.activeColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    tap.activeSourceSpace = GS_CS_SRGB;
    tap.resizing = false;
    tap.rejectedSinceNs = 0;
    tap.srPathChoice = -1;
    tap.stopping = true;
    tap.vfgActive.store(false, std::memory_order_release);
}

bool try_recover_peer_exit(Tap& tap, const char* reason, bool forceFaultOnTimeout = false)
{
    if (tap.stopping || tap.detached.load()) {
        disconnect(tap, reason);
        return false;
    }
    // Bracket only the graphics caller's enqueue. Logging, producer teardown
    // and asynchronous child reap/spawn are outside the measured interval.
    const auto startedNs = clock_ns();
    const bool scheduled = tap.controller->begin_async_fallback_relaunch(forceFaultOnTimeout);
    const auto elapsedNs = clock_ns() - startedNs;
    if (!scheduled) {
        disconnect(tap, reason);
        return false;
    }
    blog(LOG_INFO, "[vfg] recovery requested reason=%s enqueue_ns=%llu graphics_thread=%d",
        reason, nr::quality::id(elapsedNs), obs_in_task_thread(OBS_TASK_GRAPHICS) ? 1 : 0);
    if (tap.producer) tap.retiredGeneration = tap.producer->generation();
    tap.producer.reset();
    tap.resizing = false;
    tap.rejectedSinceNs = 0;
    tap.breakPair = true;
    return true;
}

struct TestWaitSpan {
    volatile int64_t waitStartNs;
    volatile int64_t waitEndNs;
};

// The isolated libobs fixture releases this bounded checkpoint after acting
// on its own presenter. It is never taken without both fixture events.
bool test_checkpoint(Tap& tap, const wchar_t* stage)
{
    if (tap.testCheckpointUsed) return false;
    wchar_t selected[24]{}, name[128]{};
    if (!GetEnvironmentVariableW(L"OBS_NR_TEST_TAP_STAGE", selected, ARRAYSIZE(selected)) ||
        wcscmp(selected, stage) ||
        GetEnvironmentVariableW(L"OBS_NR_TEST_TAP_EVENT", name, ARRAYSIZE(name)) >= ARRAYSIZE(name) ||
        !name[0]) return false;
    const auto observed = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
    if (!observed) return false;
    const auto resumed = OpenEventW(SYNCHRONIZE, FALSE, (std::wstring(name) + L".resume").c_str());
    if (resumed) {
        tap.testCheckpointUsed = true;
        const auto waitMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, (std::wstring(name) + L".wait").c_str());
        auto* waitView = waitMap ? static_cast<TestWaitSpan*>(MapViewOfFile(waitMap, FILE_MAP_WRITE, 0, 0, sizeof(TestWaitSpan))) : nullptr;
        SetEvent(observed);
        const auto waitStart = static_cast<int64_t>(clock_ns());
        WaitForSingleObject(resumed, 250);
        const auto waitEnd = static_cast<int64_t>(clock_ns());
        if (waitView) {
            InterlockedExchange64(&waitView->waitStartNs, waitStart);
            InterlockedExchange64(&waitView->waitEndNs, waitEnd);
            UnmapViewOfFile(waitView);
        }
        if (waitMap) CloseHandle(waitMap);
        CloseHandle(resumed);
    }
    CloseHandle(observed);
    return resumed != nullptr;
}

struct FlowPublish {
    ipc::FlowBundle bundle;
    Microsoft::WRL::ComPtr<ID3D11Fence> returnFence;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context;
    uint64_t returnValue{};
};

// One publish's output extent and whether it starts a new pair.
struct FlowRequest {
    Extent output;
    bool reset;
};

void clear_flow_cache(Tap& tap) noexcept
{
    for (size_t i = 0; i < tap.flowMotion.size(); ++i) {
        tap.flowMotion[i].Reset();
        tap.flowReady[i].Reset();
        tap.flowReturn[i].Reset();
        tap.flowMotionHandle[i] = nullptr;
        tap.flowReadyHandle[i] = nullptr;
        tap.flowReturnHandle[i] = nullptr;
    }
}

// Shared NT handles are valid for one broker generation. Reopen only when the
// publisher replaced the handle; a failed open leaves the cache empty so the
// frame degrades to the original instead of reusing stale motion.
ID3D11Fence* open_fence(ID3D11Device5* device, HANDLE handle, ComPtr<ID3D11Fence>& cache, HANDLE& cached)
{
    if (cache && cached == handle) return cache.Get();
    cache.Reset();
    cached = nullptr;
    if (!handle || FAILED(device->OpenSharedFence(handle, IID_PPV_ARGS(&cache)))) return nullptr;
    cached = handle;
    return cache.Get();
}

ID3D11Texture2D* open_motion(ID3D11Device5* device, size_t slot, HANDLE handle,
    std::array<ComPtr<ID3D11Texture2D>, 4>& cache, std::array<HANDLE, 4>& cached)
{
    if (cache[slot] && cached[slot] == handle) return cache[slot].Get();
    cache[slot].Reset();
    cached[slot] = nullptr;
    if (!handle || FAILED(device->OpenSharedResource1(handle, IID_PPV_ARGS(&cache[slot])))) return nullptr;
    cached[slot] = handle;
    return cache[slot].Get();
}

ipc::FrameKey ipc_key(const nr::FlowColorKey& key)
{
    return {static_cast<uint32_t>(key.sourceInstanceId), static_cast<uint32_t>(key.resourceGeneration),
        key.submissionSerial, key.canonicalTick, key.historyEpoch, key.contentEpoch};
}

// Bridges the leased shared pair into the IPC slot. The D3D11 context waits on
// NR's ready fence before the producer's copy, so the copy never observes a
// half-written analysis texture; the caller signals the return fence afterwards.
std::optional<FlowPublish> bridge_flow(Tap& tap, const nr::ExportedFlow& lease, const FlowRequest& request)
{
    FlowPublish out;
    auto* device = static_cast<ID3D11Device*>(gs_get_device_obj());
    if (!device) return std::nullopt;
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext> immediate;
    ComPtr<ID3D11DeviceContext4> context;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5)))) return std::nullopt;
    device->GetImmediateContext(&immediate);
    if (!immediate || FAILED(immediate.As(&context))) return std::nullopt;
    auto* returned = open_fence(device5.Get(), lease.returnFence, tap.flowReturn[lease.slot],
        tap.flowReturnHandle[lease.slot]);
    if (!returned) return std::nullopt;
    // Every acquired lease must be returned even when the bridge cannot use it.
    const auto release = [&] {
        (void)context->Signal(returned, lease.returnValue);
        context->Flush();
    };
    if (!lease.motion || !tap.activeGuidesWidth || !tap.activeGuidesHeight ||
        lease.guide.guideWidth != tap.activeGuidesWidth || lease.guide.guideHeight != tap.activeGuidesHeight) {
        release();
        return std::nullopt;
    }
    auto* motion = open_motion(device5.Get(), lease.slot, lease.motion, tap.flowMotion, tap.flowMotionHandle);
    auto* ready = open_fence(device5.Get(), lease.readyFence, tap.flowReady[lease.slot], tap.flowReadyHandle[lease.slot]);
    if (!motion || !ready || FAILED(context->Wait(ready, lease.readyValue))) {
        release();
        return std::nullopt;
    }
    const auto& pair = lease.pair;
    out.bundle.motion = motion;
    out.bundle.color = ipc_key(pair.currColorKey);
    out.bundle.pair.owner = ipc::FlowOwner::NrOwned;
    out.bundle.pair.provenance = ipc::FlowProvenance::Valid;
    out.bundle.pair.mvScaleX = static_cast<float>(request.output.width) / static_cast<float>(lease.guide.guideWidth);
    out.bundle.pair.mvScaleY = static_cast<float>(request.output.height) / static_cast<float>(lease.guide.guideHeight);
    out.bundle.pair.pairPrevTick = pair.prevColorKey.canonicalTick;
    out.bundle.pair.pairCurrTick = pair.currColorKey.canonicalTick;
    out.bundle.pair.shotCut = lease.guide.shotCut;
    out.bundle.pair.reset = request.reset || lease.guide.reset || lease.guide.shotCut;
    out.bundle.pair.hasSharedMv = true;
    out.bundle.pair.prevColor = ipc_key(pair.prevColorKey);
    out.bundle.pair.currColor = ipc_key(pair.currColorKey);
    out.returnFence = tap.flowReturn[lease.slot];
    out.returnValue = lease.returnValue;
    out.context = context;
    return out;
}

// Single-owner producer policy. NR-owned frames never fall back to presenter
// analysis: a held/dropped/unmatched pair publishes original-only with reset.
// Consumer fallback is granted only when the upstream filter itself says NR is
// disabled; a missing broker record on an active NR chain is still NR-owned.
FlowPublish resolve_flow(Tap& tap, uint64_t displayTick, const FlowRequest& request)
{
    FlowPublish out;
    if (!tap.nrPresent || !tap.nrEnabled) {
        out.bundle.pair.owner = ipc::FlowOwner::ConsumerFallback;
        out.bundle.pair.provenance = ipc::FlowProvenance::Unknown;
        out.bundle.pair.reset = request.reset;
        return out;
    }
    auto broker = nr::find_flow_broker(tap.nrInstance, tap.nrGeneration);
    if (!broker) {
        out.bundle.pair.owner = ipc::FlowOwner::NrOwned;
        out.bundle.pair.provenance = ipc::FlowProvenance::Reset;
        out.bundle.pair.reset = true;
        return out;
    }
    if (tap.flowCacheBroker != broker.get() || tap.flowCacheGeneration != tap.nrGeneration) {
        clear_flow_cache(tap);
        tap.flowCacheBroker = broker.get();
        tap.flowCacheGeneration = tap.nrGeneration;
    }
    const auto displayed = broker->displayed(tap.nrGeneration, displayTick);
    if (!displayed) {
        out.bundle.pair.owner = ipc::FlowOwner::NrOwned;
        out.bundle.pair.provenance = ipc::FlowProvenance::Reset;
        out.bundle.pair.reset = true;
        return out;
    }
    if (displayed->owner == nr::FlowOwnerPolicy::ConsumerFallback) {
        out.bundle.pair.owner = ipc::FlowOwner::ConsumerFallback;
        out.bundle.pair.provenance = ipc::FlowProvenance::Unknown;
        out.bundle.pair.reset = request.reset;
        return out;
    }
    const bool repeat = displayed->provenance == nr::FlowProvenance::DedupReused;
    if (displayed->owner == nr::FlowOwnerPolicy::NrOwned && displayed->pair &&
        (displayed->provenance == nr::FlowProvenance::Valid || repeat)) {
        if (const auto lease = broker->find_displayed(tap.nrGeneration, displayTick, nr::FlowConsumer::Fg); lease) {
            if (auto bridged = bridge_flow(tap, *lease, request)) {
                if (repeat && !bridged->bundle.pair.reset)
                    bridged->bundle.pair.provenance = ipc::FlowProvenance::DedupReused;
                return *bridged;
            }
        }
        out.bundle.pair.owner = ipc::FlowOwner::NrOwned;
        out.bundle.pair.provenance = ipc::FlowProvenance::HeldPrevious;
        out.bundle.pair.reset = true;
        return out;
    }
    out.bundle.pair.owner = static_cast<ipc::FlowOwner>(static_cast<uint32_t>(displayed->owner));
    out.bundle.pair.provenance =
        (displayed->owner == nr::FlowOwnerPolicy::Unavailable &&
         displayed->provenance == nr::FlowProvenance::Unknown)
            ? ipc::FlowProvenance::Discontinuity
            : static_cast<ipc::FlowProvenance>(static_cast<uint32_t>(displayed->provenance));
    out.bundle.pair.reset = true;
    return out;
}

// The chosen delay path is logged once per NR generation (and whenever it
// changes) so a fallback is never silently in charge.
void log_sr_path(Tap& tap, const SrDisplayDecision& display, const SrPresentSignal& signal)
{
    const int choice = static_cast<int>(display.path);
    if (tap.srPathChoice == choice && tap.srPathGeneration == tap.nrGeneration) return;
    tap.srPathChoice = choice;
    tap.srPathGeneration = tap.nrGeneration;
    blog(LOG_INFO, "[vfg-sr] generation=%llu path=%s delayed=%d shift=%llu display_tick=%llu upscaled=%d temporal=%d present_ns=%llu captured_ns=%llu",
        static_cast<unsigned long long>(tap.nrGeneration),
        display.path == SrDelayPath::Snapshot ? "snapshot" : "extent_fallback",
        display.shift ? 1 : 0, static_cast<unsigned long long>(display.shift),
        static_cast<unsigned long long>(display.displayTick), signal.upscaled ? 1 : 0, signal.temporal ? 1 : 0,
        static_cast<unsigned long long>(signal.presentTick), static_cast<unsigned long long>(signal.capturedTick));
}

void draw_sdr(gs_texture_t* texture, Extent size, gs_blend_type destBlend)
{
    auto* effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const auto prevLinear = gs_set_linear_srgb(true);
    const auto prevSrgb = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, destBlend);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect, "image"), texture);
    while (gs_effect_loop(effect, "Draw"))
        gs_draw_sprite(texture, 0, size.width, size.height);
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(prevSrgb);
    gs_set_linear_srgb(prevLinear);
}

void draw_linear(gs_texture_t* texture, Extent size, gs_blend_type destBlend)
{
    auto* effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const auto prevSrgb = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(false);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, destBlend);
    gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), texture);
    while (gs_effect_loop(effect, "Draw"))
        gs_draw_sprite(texture, 0, size.width, size.height);
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(prevSrgb);
}

bool is_supported_source_space(gs_color_space space) noexcept
{
    switch (space) {
    case GS_CS_SRGB:
    case GS_CS_SRGB_16F:
    case GS_CS_709_EXTENDED:
    case GS_CS_709_SCRGB:
        return true;
    }
    return false;
}

float sdr_white_nits() noexcept
{
    const float whiteNits = obs_get_video_sdr_white_level();
    return whiteNits > 0.0f ? whiteNits : 80.0f;
}

ipc::Shape build_ipc_shape(gs_color_space sourceSpace, Extent output) noexcept
{
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (sourceSpace != GS_CS_SRGB) {
        if (sourceSpace == GS_CS_709_EXTENDED) {
            format = DXGI_FORMAT_R10G10B10A2_UNORM;
            colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        } else {
            format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        }
    }
    return ipc::Shape{output.width, output.height, format, colorSpace};
}

struct HdrConvertParams {
    gs_texture_t* source{};
    Extent output{};
    gs_color_format format{GS_UNKNOWN};
    const char* technique{};
    float linearScale{1.0f};
};

gs_texture_t* convert_hdr_texture(Tap& tap, gs_texrender_t*& target, const HdrConvertParams& params)
{
    if (!params.source || !params.output.width || !params.output.height) return nullptr;
    if (!tap.hdrEffectAttempted) {
        tap.hdrEffectAttempted = true;
        char* errors = nullptr;
        tap.hdrEffect = gs_effect_create(hdrConvertEffect, "obs-nr-hdr-convert.effect", &errors);
        if (!tap.hdrEffect)
            blog(LOG_WARNING, "[vfg] HDR convert effect unavailable: %s", errors ? errors : "");
        bfree(errors);
    }
    if (!tap.hdrEffect) return nullptr;
    if (target && gs_texrender_get_format(target) != params.format) {
        gs_texrender_destroy(target);
        target = nullptr;
    }
    if (!target) target = gs_texrender_create(params.format, GS_ZS_NONE);
    if (!target) return nullptr;
    gs_texrender_reset(target);
    {
        CaptureScope scope(target);
        gs_enable_framebuffer_srgb(false);
        gs_set_linear_srgb(false);
        scope.begun = gs_texrender_begin(target, params.output.width, params.output.height);
        if (!scope.begun) return nullptr;
        gs_ortho(0, float(params.output.width), 0, float(params.output.height), -100, 100);
        gs_enable_blending(false);
        gs_effect_set_texture(gs_effect_get_param_by_name(tap.hdrEffect, "image"), params.source);
        gs_effect_set_float(gs_effect_get_param_by_name(tap.hdrEffect, "linear_scale"), params.linearScale);
        while (gs_effect_loop(tap.hdrEffect, params.technique))
            gs_draw_sprite(params.source, 0, params.output.width, params.output.height);
    }
    return gs_texrender_get_texture(target);
}

void destroy_capture_targets(Tap& tap) noexcept
{
    gs_texrender_destroy(tap.capture);
    tap.capture = nullptr;
    tap.activeCaptureFormat = GS_UNKNOWN;
    tap.activeFormat = DXGI_FORMAT_UNKNOWN;
    tap.activeColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    tap.activeSourceSpace = GS_CS_SRGB;
    gs_texrender_destroy(tap.convertAfter);
    tap.convertAfter = nullptr;
    gs_texrender_destroy(tap.convertBefore);
    tap.convertBefore = nullptr;
}

void render_effects(void* data)
{
    auto& tap = *static_cast<Tap*>(data);
    if (tap.upscale) obs_upscale::render(*tap.upscale, tap.runningMultiplier.load() > 1);
    else obs_source_skip_video_filter(tap.source);
}

void draw_transparent(Extent size)
{
    if (!size.width || !size.height) return;
    auto* effect = obs_get_base_effect(OBS_EFFECT_SOLID);
    const vec4 transparent{};
    gs_effect_set_vec4(gs_effect_get_param_by_name(effect, "color"), &transparent);
    // Keep the caller's blend mode: source-only targets can write zero, while
    // the scene's source-over blend keeps the layers already below this one.
    while (gs_effect_loop(effect, "Solid"))
        gs_draw_sprite(nullptr, 0, size.width, size.height);
}

// Returns a displayable capture, if this draw also supplied the presenter.
gs_texture_t* publish(Tap& tap, obs_source_t* target, obs_source_t* parent, Extent canvas,
                      const split::Plan& compare, gs_texture_t*& before)
{
    if (!obs_in_task_thread(OBS_TASK_GRAPHICS)) return nullptr;
    std::unique_lock lock(tap.command, std::try_to_lock);
    if (!lock || !tap.controller) return nullptr;
    if (tap.stopping || tap.detached.load()) {
        disconnect(tap, "stopped_or_detached", true);
        return nullptr;
    }
    switch (tap.controller->poll_async_fallback_relaunch()) {
    case RelaunchState::InFlight: return nullptr;
    case RelaunchState::Failed: disconnect(tap, "relaunch_failed"); return nullptr;
    case RelaunchState::Idle: break;
    case RelaunchState::Ready:
        // Recovery launches either a local 1x or a provider-owned XeFG proxy.
        tap.runningMultiplier = tap.controller->live_settings().multiplier;
        break;
    }
    test_checkpoint(tap, L"before_alive");
    if (!tap.controller->alive()) {
        try_recover_peer_exit(tap, "peer_exit");
        return nullptr;
    }
    const auto exit = tap.controller->exit_reason();
    if (exit == ExitReason::Watchdog || exit == ExitReason::UserClosed) return nullptr;
    if (tap.producer) test_checkpoint(tap, L"after_alive");
    const auto tick = obs_get_video_frame_time();
    if (tick == tap.lastTick) return nullptr;
    tap.lastTick = tick;
    const auto nr = upstream_nr(parent, tap.source);
    tap.nrPresent = nr.has_value();
    tap.nrEnabled = nr && nr->admission == static_cast<int64_t>(nr::sampler::Admission::Ready) &&
        obs_source_enabled(nr->filter);
    if (nr) {
        tap.nrInstance = nr->instance;
        tap.nrGeneration = nr->generation;
        tap.nrWidth = nr->width;
        tap.nrHeight = nr->height;
    } else {
        tap.nrInstance = tap.nrGeneration = 0;
        tap.nrWidth = tap.nrHeight = 0;
    }
    const uint32_t guideWidth = tap.nrPresent ? tap.nrWidth : 0;
    const uint32_t guideHeight = tap.nrPresent ? tap.nrHeight : 0;
    auto* kind = obs_source_get_unversioned_id(parent);
    const gs_color_space wanted[]{
        GS_CS_709_SCRGB, GS_CS_709_EXTENDED, GS_CS_SRGB_16F, GS_CS_SRGB
    };
    const gs_color_space sourceSpace = obs_source_get_color_space(target, ARRAYSIZE(wanted), wanted);
    const Extent inputExtent{obs_source_get_base_width(target), obs_source_get_base_height(target)};
    const auto capture = ipc::capture_plan(tap.runningMultiplier, inputExtent, canvas,
        tap.upscale ? obs_upscale::post_scale(*tap.upscale) : ipc::PostScale{});
    const auto output = capture.work;
    const uint32_t w = output.width, h = output.height;
    if (!kind || strcmp(kind, "monitor_capture") == 0 ||
        gs_get_device_type() != GS_DEVICE_DIRECT3D_11 || !is_supported_source_space(sourceSpace) ||
        !output.width || !output.height ||
        w < 320 || h < 180 || w > 7680 || h > 4320) {
        disconnect(tap, "source_or_size_changed_or_unsupported");
        return nullptr;
    }
    try {
        ipc::Shape shape = build_ipc_shape(sourceSpace, output);
        shape.splitCompare = bool(compare);
        shape.guides = {guideWidth, guideHeight};
        if (tap.producer && !tap.resizing &&
            (tap.activeWidth != w || tap.activeHeight != h || tap.activeSplit != bool(compare) ||
                tap.activeGuidesWidth != guideWidth || tap.activeGuidesHeight != guideHeight ||
                tap.activeSourceSpace != sourceSpace || tap.activeFormat != shape.format ||
                tap.activeColorSpace != shape.colorSpace)) {
            if (!tap.controller->request_resize()) {
                if (!tap.controller->alive() || tap.controller->is_fault_or_watchdog_exit())
                    try_recover_peer_exit(tap, "resize_request_peer_fault");
                else disconnect(tap, "resize_request");
                return nullptr;
            }
            tap.resizing = true;
            blog(LOG_INFO, "[vfg] resize requested old=%ux%u fmt=%u cs=%u new=%ux%u fmt=%u cs=%u generation=%llu",
                tap.activeWidth, tap.activeHeight, static_cast<unsigned>(tap.activeFormat),
                static_cast<unsigned>(tap.activeColorSpace), w, h, static_cast<unsigned>(shape.format),
                static_cast<unsigned>(shape.colorSpace), nr::quality::id(tap.producer->generation()));
        }
        if (tap.resizing) {
            if (!tap.controller->resize_drained()) {
                if (tap.controller->is_fault_or_watchdog_exit())
                    try_recover_peer_exit(tap, "resize_drain_peer_fault");
                return nullptr;
            }
            const auto retired = tap.producer->retire();
            if (retired == ipc::Status::PeerBusy) return nullptr;
            if (retired != ipc::Status::Ok) {
                if (retired == ipc::Status::PeerDead || retired == ipc::Status::Closed)
                    try_recover_peer_exit(tap, "resize_retire_peer_exit");
                else disconnect(tap, "resize_retire");
                return nullptr;
            }
            tap.producer.reset();
            destroy_capture_targets(tap);
            tap.resizing = false;
            tap.breakPair = true;
        }
        if (!tap.producer) {
            if (tap.capture) destroy_capture_targets(tap);
            auto* device = static_cast<ID3D11Device*>(gs_get_device_obj());
            ComPtr<IDXGIDevice> dxgi;
            ComPtr<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC desc{};
            if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
                FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))) {
                disconnect(tap, "adapter_query");
                return nullptr;
            }
            const auto key = LR"(Local\obs-nr-vfg.)" + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++nextTap);
            tap.producer = std::make_unique<ipc::Producer>(device, key, shape);
            ipc::Offer offer;
            try {
                test_checkpoint(tap, L"before_connect");
                auto peer = tap.controller->peer();
                if (test_checkpoint(tap, L"bad_peer")) ++peer.creation;
                offer = tap.producer->connect(peer);
            } catch (const ipc::Error&) {
                if (tap.controller->alive() && !tap.controller->is_fault_or_watchdog_exit()) throw;
                try_recover_peer_exit(tap, "connect_peer_dead");
                return nullptr;
            }
            tap.target = target;
            tap.activeWidth = w;
            tap.activeHeight = h;
            tap.activeSplit = shape.splitCompare;
            tap.activeGuidesWidth = shape.guides.width;
            tap.activeGuidesHeight = shape.guides.height;
            tap.activeFormat = shape.format;
            tap.activeColorSpace = shape.colorSpace;
            tap.activeSourceSpace = sourceSpace;
            if (!tap.controller->offer(offer, shape, desc.AdapterLuid)) {
                if (!tap.controller->alive() || tap.controller->is_fault_or_watchdog_exit())
                    try_recover_peer_exit(tap, "offer_peer_fault");
                else disconnect(tap, "offer_rejected");
                return nullptr;
            }
            blog(LOG_INFO, "[vfg] offered source_uuid=%s tap_uuid=%s size=%ux%u fmt=%u cs=%u generation=%llu qpc_ns=%llu",
                obs_source_get_uuid(parent), obs_source_get_uuid(tap.source), w, h,
                static_cast<unsigned>(shape.format), static_cast<unsigned>(shape.colorSpace),
                static_cast<unsigned long long>(offer.generation), static_cast<unsigned long long>(clock_ns()));
        }
        const auto status = tap.producer->status();
        if (status == ipc::Status::Pending) return nullptr;
        if (status == ipc::Status::Rejected) {
            if (tap.controller->can_recover() && tap.controller->alive() &&
                tap.controller->exit_reason() == ExitReason::None) {
                const auto now = clock_ns();
                if (!tap.rejectedSinceNs) tap.rejectedSinceNs = now;
                if (now - tap.rejectedSinceNs < 500'000'000) return nullptr;
                try_recover_peer_exit(tap, "import_rejected_timeout", true);
            } else try_recover_peer_exit(tap, "import_rejected");
            return nullptr;
        }
        if (status == ipc::Status::PeerDead || status == ipc::Status::Closed) {
            try_recover_peer_exit(tap, "transport_peer_closed");
            return nullptr;
        }
        tap.rejectedSinceNs = 0;
        if (status != ipc::Status::Ok) { disconnect(tap, "transport_status"); return nullptr; }
        if (tap.target != target || tap.previousWidth != output.width || tap.previousHeight != output.height) {
            tap.breakPair = true;
            tap.target = target;
            tap.previousWidth = output.width;
            tap.previousHeight = output.height;
        }
        const gs_color_format captureFormat = gs_get_format_from_space(sourceSpace);
        if (tap.capture && tap.activeCaptureFormat != captureFormat) {
            gs_texrender_destroy(tap.capture);
            tap.capture = nullptr;
            tap.activeCaptureFormat = GS_UNKNOWN;
        }
        if (!tap.capture) {
            tap.capture = gs_texrender_create(captureFormat, GS_ZS_NONE);
            tap.activeCaptureFormat = tap.capture ? captureFormat : GS_UNKNOWN;
        }
        if (!tap.capture) { disconnect(tap, "texture_allocation"); return nullptr; }
        tap.activeSourceSpace = sourceSpace;
        const auto captureQpc = clock_ns();
        if (compare)
            before = tap.splitCanvas.original(compare, output, sourceSpace, true);
        gs_texrender_reset(tap.capture);
        {
            CaptureScope scope(tap.capture);
            gs_enable_framebuffer_srgb(sourceSpace == GS_CS_SRGB);
            scope.begun = gs_texrender_begin_with_color_space(tap.capture, output.width, output.height, sourceSpace);
            if (!scope.begun) { disconnect(tap, "capture_begin"); return nullptr; }
            vec4 clear{};
            gs_clear(GS_CLEAR_COLOR, &clear, 0, 0);
            gs_ortho(0, float(output.width), 0, float(output.height), -100, 100);
            gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
            const auto draw = [&] {
                if (capture.post.mode) obs_source_skip_video_filter(tap.source);
                else render_effects(&tap);
            };
            if (compare) {
                const split::Suppress suppress(compare);
                draw();
            } else {
                draw();
            }
        }
        auto* texture = gs_texrender_get_texture(tap.capture);
        if (compare && !before) {
            disconnect(tap, "split_original_capture");
            return texture;
        }
        const auto rgb = [](gs_texture_t* image) {
            if (!image) return false;
            auto* resource = static_cast<ID3D11Texture2D*>(gs_texture_get_obj(image));
            if (!resource) return false;
            D3D11_TEXTURE2D_DESC desc{};
            resource->GetDesc(&desc);
            return ipc::rgb_capture_format(desc.Format);
        };
        if (!rgb(texture) || (compare && !rgb(before))) {
            disconnect(tap, "unsupported_video_surface");
            return nullptr;
        }
        gs_texture_t* publishTexture = texture;
        gs_texture_t* publishBefore = before;
        if (shape.format == DXGI_FORMAT_R10G10B10A2_UNORM &&
            shape.colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
            const float pqScale = sdr_white_nits() / 10000.0f;
            publishTexture = convert_hdr_texture(tap, tap.convertAfter,
                {texture, output, GS_R10G10B10A2, "ToPq", pqScale});
            if (compare && before) {
                publishBefore = convert_hdr_texture(tap, tap.convertBefore,
                    {before, output, GS_R10G10B10A2, "ToPq", pqScale});
            }
            if (!publishTexture || (compare && !publishBefore)) {
                disconnect(tap, "hdr_pq_convert");
                return texture;
            }
        } else if (sourceSpace == GS_CS_SRGB_16F) {
            const float scRgbScale = sdr_white_nits() / 80.0f;
            publishTexture = convert_hdr_texture(tap, tap.convertAfter,
                {texture, output, GS_RGBA16F, "ScaleScRgb", scRgbScale});
            if (compare && before) {
                publishBefore = convert_hdr_texture(tap, tap.convertBefore,
                    {before, output, GS_RGBA16F, "ScaleScRgb", scRgbScale});
            }
            if (!publishTexture || (compare && !publishBefore)) {
                disconnect(tap, "hdr_scrgb_scale");
                return texture;
            }
        }
        const auto arrival = clock_ns();
        // A prior canvas draw may have presented delayed DLSS colour. Native
        // capture bypasses SR, so pair this picture with this tick's NR guides.
        const SrDraw draw{tick, obs_get_frame_interval_ns(),
            output.width != inputExtent.width || output.height != inputExtent.height};
        const auto srSignal = capture.post.mode ? SrPresentSignal{true, false, false, tick, tick} : sample_sr(tap.source);
        const auto display = sr_display_decision(draw, srSignal);
        log_sr_path(tap, display, srSignal);
        auto flow = resolve_flow(tap, display.displayTick, {output, tap.breakPair});
        if (tap.nrPresent && tap.nrEnabled) {
            tap.flowCounts.observe(flow.bundle.pair);
            if ((tap.flowCounts.eligible + tap.flowCounts.reused) % 600 == 0)
                log_flow_summary(tap.flowCounts, "running");
            const auto owner = static_cast<uint32_t>(flow.bundle.pair.owner);
            if (owner != tap.flowLoggedOwner) {
                tap.flowLoggedOwner = owner;
                blog(LOG_INFO, "[vfg-shared] generation=%llu owner=%s provenance=%s guides=%ux%u output=%ux%u display_tick=%llu shared=%d",
                    static_cast<unsigned long long>(tap.nrGeneration), flow_owner_name(static_cast<nr::FlowOwnerPolicy>(owner)),
                    flow_provenance_name(static_cast<nr::FlowProvenance>(static_cast<uint32_t>(flow.bundle.pair.provenance))),
                    guideWidth, guideHeight, w, h, static_cast<unsigned long long>(display.displayTick),
                    flow.bundle.pair.hasSharedMv ? 1 : 0);
            }
        } else if (tap.flowLoggedOwner != static_cast<uint32_t>(ipc::FlowOwner::ConsumerFallback)) {
            tap.flowLoggedOwner = static_cast<uint32_t>(ipc::FlowOwner::ConsumerFallback);
            blog(LOG_INFO, "[vfg-shared] owner=consumer_fallback provenance=unknown reason=no_upstream_nr output=%ux%u display_tick=%llu",
                w, h, static_cast<unsigned long long>(display.displayTick));
        }
        const auto result = tap.producer->publish(
            publishTexture ? static_cast<ID3D11Texture2D*>(gs_texture_get_obj(publishTexture)) : nullptr,
            captureQpc, arrival, tap.breakPair, tick,
            publishBefore ? static_cast<ID3D11Texture2D*>(gs_texture_get_obj(publishBefore)) : nullptr,
            compare.percent, compare.swap, flow.bundle, capture.post);
        if (flow.returnFence && flow.context) {
            // The producer copy is ordered on the immediate context before this
            // signal, so the broker can reuse the ring slot after GPU completion.
            if (FAILED(flow.context->Signal(flow.returnFence.Get(), flow.returnValue)))
                blog(LOG_WARNING, "[vfg-shared] return fence signal failed");
            flow.context->Flush();
        }
        if (nr::quality::trace_frames())
            blog(LOG_INFO, "[quality] stage=vfg_tap obs_tick_ns=%llu source=%s generation=%llu capture_qpc_ns=%llu arrival_qpc_ns=%llu status=%d",
                nr::quality::id(tick), obs_source_get_uuid(parent), nr::quality::id(tap.producer->generation()),
                nr::quality::id(captureQpc), nr::quality::id(arrival), static_cast<int>(result));
        if (result == ipc::Status::Ok)
            tap.breakPair = false;
        if (result == ipc::Status::PeerDead || result == ipc::Status::Closed ||
            (result != ipc::Status::Ok && result != ipc::Status::Dropped &&
                (!tap.controller->alive() || tap.controller->is_fault_or_watchdog_exit())))
            try_recover_peer_exit(tap, "publish_peer_closed");
        else if (result != ipc::Status::Ok && result != ipc::Status::Dropped) {
            blog(LOG_WARNING, "[vfg] transport publish failed status=%d", static_cast<int>(result));
            disconnect(tap, "publish_fault");
        }
        return texture;
    } catch (const std::exception& e) {
        blog(LOG_WARNING, "[vfg] OBS tap fault: %s", e.what());
        disconnect(tap, "tap_exception");
        return nullptr;
    }
}

void render(void* data, gs_effect_t*)
{
    auto& tap = *static_cast<Tap*>(data);
    if (split::capturing_original(tap.source))
        return;
    auto* target = obs_filter_get_target(tap.source);
    auto* parent = obs_filter_get_parent(tap.source);
    if (!target || !parent)
        return;
    if (obs_in_task_thread(OBS_TASK_GRAPHICS)) test_checkpoint(tap, L"before_extent");
    const auto size = tap.upscale ? obs_upscale::dimensions(*tap.upscale) :
        Extent{obs_source_get_base_width(target), obs_source_get_base_height(target)};
    const auto compare = split::plan(tap.source);
    gs_texture_t* before{};
    auto* texture = publish(tap, target, parent, size, compare, before);
    if (should_hide_source_canvas(tap.hideSourceCanvas.load(std::memory_order_acquire),
            tap.vfgActive.load(std::memory_order_acquire))) {
        draw_transparent(size);
        return;
    }
    if (!texture || gs_get_color_space() != tap.activeSourceSpace) {
        if (!compare || !tap.splitCanvas.render(compare, size, render_effects, &tap))
            render_effects(&tap);
        return;
    }
    if (compare && tap.splitCanvas.draw(before, texture, size, compare.percent, compare.swap))
        return;
    if (tap.activeSourceSpace == GS_CS_SRGB)
        draw_sdr(texture, size, GS_BLEND_INVSRCALPHA);
    else
        draw_linear(texture, size, GS_BLEND_INVSRCALPHA);
}

Backend decode_backend(long long value);
std::wstring xess_runtime_directory(bool& ready);
ui::Selection selection_from(const Tap& tap, bool xess_ready);
ui::Selection selection_from(obs_data_t* settings, bool xess_ready, const ui::Telemetry& telemetry = {});

bool start(Tap& tap, bool off)
{
    if (obs_in_task_thread(OBS_TASK_GRAPHICS)) return false;
    std::lock_guard lock(tap.command);
    if (tap.detached.load() || tap.producer || (tap.controller && !tap.controller->exited()) ||
        (tap.retiredGeneration && ipc::Producer::generation_retained(tap.retiredGeneration))) return false;
    bool xessReady = false;
    const auto xessDir = xess_runtime_directory(xessReady);
    const auto uiPolicy = ui::policy(selection_from(tap, xessReady));
    if (!off && tap.backend == Backend::XeFg && xessDir.empty()) {
        tap.lastRefusal = "VFG.Status.XeFg.RuntimeMissing";
        blog(LOG_WARNING, "[vfg] presenter launch refused: %s", obs_module_text(tap.lastRefusal.c_str()));
        return false;
    }
    tap.lastRefusal.clear();
    // Settle any exited Controller's observer cleanup before creating the next session.
    tap.controller.reset();
    try {
        LaunchOptions opts{};
        // A preserved request must reach the presenter even when the last run
        // refused it; the session header and the live request carry the truth
        // (configured/observed) and the sheet renders both.
        opts.multiplier = off ? 1u : (uiPolicy.keep_saved_request ? tap.multiplier : uiPolicy.effective_multiplier);
        opts.quality = tap.quality;
        opts.vfgPerfOptimized = tap.vfgPerfOptimized;
        opts.vfgFlowResolution = tap.vfgFlowResolution;
        opts.fgSmooth = tap.fgSmooth;
        opts.subtitleHold = tap.subtitleHold;
        opts.dynamicHud = uiPolicy.hud_lock_enabled ? tap.dynamicHud : 0u;
        opts.fgAntiFlicker = uiPolicy.hud_lock_enabled ? tap.fgAntiFlicker : 0u;
        opts.borderGuard = uiPolicy.hud_lock_enabled ? tap.borderGuard : 0u;
        opts.vfgBackoffMaxSec = tap.vfgBackoffMaxSec;
        opts.dmlRuntimeDir = (tap.backend == Backend::NativeVfg || tap.backend == Backend::DlssG)
            ? Controller::find_dml_runtime_dir() : std::wstring{};
        opts.dlssgDllPath = tap.backend == Backend::DlssG ? utf8_to_wide(tap.dlssgDllPath) : std::wstring{};
        opts.dedupMode = tap.dedupMode;
        opts.liveAnchor = tap.liveAnchor;
        opts.transportIntervalNs = obs_get_frame_interval_ns();
        opts.monitorId = utf8_to_wide(tap.monitorId);
        opts.fpsOverlay = std::min<uint32_t>(tap.fpsOverlay, 2);
        opts.lowLatency = (tap.backend == Backend::XeFg && (off || !xessReady)) ? 0u : (tap.lowLatency ? 1u : 0u);
        opts.gpuPriority = tap.gpuPriority ? 1u : 0u;
        opts.prioritySplitMode = tap.gpuPriority ? 4u : 0u;
        opts.hideFromCapture = tap.hideFromCapture ? 1u : 0u;
        opts.backend = tap.backend;
        opts.gpuShotChange = tap.gpuShotChange;
        opts.hudLock = uiPolicy.hud_lock_enabled ? tap.hudLock : 0u;
        opts.xessRuntimeDir = tap.backend == Backend::XeFg ? xessDir : std::wstring{};
        opts.xefgStabilityMask = tap.xefgStabilityMask;
        opts.sharedNvofEnabled = tap.sharedNvof ? 1u : 0u;
        opts.pacingRepair = tap.pacingRepair;
        opts.adaptiveFg = tap.adaptiveFg;
        opts.adaptiveTargetFps = tap.adaptiveTargetFps;
        tap.controller = std::make_unique<Controller>(opts);
        tap.runningMultiplier = tap.controller->live_settings().multiplier;
        tap.testCheckpointUsed = false;
        tap.stopping = false;
        tap.vfgActive.store(true, std::memory_order_release);
        blog(LOG_INFO, "[vfg] open request mode=%ux quality=%u dedup_mode=%u live_anchor=%u transport_interval_ns=%llu qpc_ns=%llu",
            opts.multiplier, static_cast<unsigned>(opts.quality), opts.dedupMode, opts.liveAnchor,
            static_cast<unsigned long long>(opts.transportIntervalNs), static_cast<unsigned long long>(clock_ns()));
        return true;
    } catch (const std::exception& e) {
        blog(LOG_WARNING, "[vfg] presenter launch failed: %s", e.what());
        return false;
    }
}

void stop(void* data)
{
    auto& tap = *static_cast<Tap*>(data);
    obs_weak_source_t* queued = nullptr;
    {
        std::lock_guard lock(tap.command);
        if (tap.controller) tap.controller->stop(true);
        tap.runningMultiplier = 0;
        if (!tap.stopping && tap.producer) queued = obs_source_get_weak_source(tap.source);
        tap.stopping = true;
        tap.vfgActive.store(false, std::memory_order_release);
    }
    if (queued) obs_queue_task(OBS_TASK_GRAPHICS, [](void* opaque) {
        auto* weak = static_cast<obs_weak_source_t*>(opaque);
        const std::unique_ptr<obs_source_t, decltype(&obs_source_release)> source(
            obs_weak_source_get_source(weak), &obs_source_release);
        obs_weak_source_release(weak);
        if (!source) return;
        auto* state = static_cast<Tap*>(obs_obj_get_data(source.get()));
        if (!state) return;
        obs_enter_graphics();
        {
            std::lock_guard lock(state->command);
            if (state->stopping && state->producer) disconnect(*state, "close_or_filter_removed", true);
        }
        obs_leave_graphics();
    }, queued, false);
}

Backend decode_backend(long long value)
{
    if (value == static_cast<long long>(Backend::XeFg)) return Backend::XeFg;
    if (value == static_cast<long long>(Backend::RifeTrt)) return Backend::RifeTrt;
    if (value == static_cast<long long>(Backend::DlssG)) return Backend::DlssG;
    return Backend::NativeVfg;
}

static_assert(ui::backend_native_vfg == static_cast<uint32_t>(Backend::NativeVfg));
static_assert(ui::backend_xefg == static_cast<uint32_t>(Backend::XeFg));
static_assert(ui::backend_rife_trt == static_cast<uint32_t>(Backend::RifeTrt));
static_assert(ui::backend_dlssg == static_cast<uint32_t>(Backend::DlssG));
static_assert(ui::multiplier_max == max_multiplier);

std::filesystem::path host_exe_directory()
{
    wchar_t image[32768]{};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(ARRAYSIZE(image)));
    if (!length || length >= ARRAYSIZE(image)) return {};
    return std::filesystem::path(image).parent_path();
}

// The presenter defaults an empty session path to <presenter>/xess-fg. The
// plugin resolves the same directory up front so a valid session header can be
// built and the status row can tell "found" from "missing" before launch.
std::wstring xess_runtime_directory(bool& ready)
{
    ready = false;
    std::vector<std::filesystem::path> candidates;
    wchar_t env[32768]{};
    const auto length = GetEnvironmentVariableW(L"OBS_NR_XESS_RUNTIME", env, ARRAYSIZE(env));
    if (length && length < ARRAYSIZE(env) && std::filesystem::path(env).is_absolute())
        candidates.emplace_back(env);
    if (auto host = host_exe_directory(); !host.empty()) candidates.push_back(host / L"xess-fg");
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(candidate / L"libxess_fg.dll", ec) &&
            std::filesystem::exists(candidate / L"libxell.dll", ec)) {
            ready = true;
            return candidate.lexically_normal().wstring();
        }
    }
    // Keep a non-empty path even when the DLLs are missing: the session header
    // stays valid and the presenter reports the exact initialization failure
    // instead of a generic header rejection.
    return candidates.empty() ? std::wstring{} : candidates.front().lexically_normal().wstring();
}

ui::Selection selection_from(const Tap& tap, bool xess_ready)
{
    return {static_cast<uint32_t>(tap.backend), tap.multiplier, xess_ready, tap.lowLatency != 0,
        tap.xefgMfgUnlock, tap.xefgPacing, {}};
}

ui::Selection selection_from(obs_data_t* settings, bool xess_ready, const ui::Telemetry& telemetry)
{
    // A missing saved/default multiplier means "use the 2x default", not the
    // 1x off-preview path; start(off) passes its 1x separately.
    const auto saved = obs_data_get_int(settings, "vfg_multiplier");
    const auto mult = saved > static_cast<long long>(ui::multiplier_min)
        ? static_cast<uint32_t>(saved) : ui::defaults.multiplier;
    return {static_cast<uint32_t>(decode_backend(obs_data_get_int(settings, "vfg_backend"))), mult, xess_ready,
        obs_data_get_bool(settings, "vfg_low_latency"),
        obs_data_get_bool(settings, xefgMfgUnlockKey), obs_data_get_bool(settings, xefgPacingKey),
        telemetry};
}

// A malformed count is always normalized; an out-of-list count is normalized
// only when the current switches cannot represent it, so a refused 6x keeps its
// request while the session runs the offered stock count.
void normalize_saved_multiplier(obs_data_t* settings, const ui::Policy& policy, uint32_t saved)
{
    if (!saved) {
        // An explicit saved 0 is malformed; a missing value keeps the default.
        if (obs_data_has_user_value(settings, "vfg_multiplier"))
            obs_data_set_int(settings, "vfg_multiplier", static_cast<long long>(policy.effective_multiplier));
        return;
    }
    const bool malformed = saved > ui::multiplier_max_xefg || saved < ui::multiplier_min;
    const bool not_offered = saved > policy.multiplier_limit && !policy.keep_saved_request;
    if (malformed || not_offered)
        obs_data_set_int(settings, "vfg_multiplier", static_cast<long long>(policy.effective_multiplier));
}

void apply_settings(Tap& tap, obs_data_t* settings)
{
    const auto mult = static_cast<uint32_t>(obs_data_get_int(settings, "vfg_multiplier"));
    // Older scenes saved the opposite numbers for the Fast and Best UI choices.
    if (obs_data_has_user_value(settings, legacyQualityKey)) {
        if (!obs_data_has_user_value(settings, qualityKey)) {
            const auto legacy = obs_data_get_int(settings, legacyQualityKey);
            const auto migrated = legacy == 0 ? Quality::High : legacy == 2 ? Quality::Low : Quality::Medium;
            obs_data_set_int(settings, qualityKey, static_cast<long long>(migrated));
        }
        obs_data_unset_user_value(settings, legacyQualityKey);
    }
    const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
    const auto qualityRaw = obs_data_get_int(settings, qualityKey);
    Quality quality = decode_quality(qualityRaw);
    if (qualityRaw < 0 || qualityRaw >= static_cast<long long>(vfg_quality_count)) {
        obs_data_set_int(settings, qualityKey, static_cast<long long>(quality));
    }
    // AMD DirectML unlocks Quality 1/2/3 only; migrate 0.3.8 Low (0) and 4/5 to Medium (1).
    if (isAmd && !is_amd_supported_quality(quality)) {
        quality = Quality::Medium;
        obs_data_set_int(settings, qualityKey, static_cast<long long>(quality));
    }
    const bool perfOptimized = isAmd ? true : obs_data_get_bool(settings, perfOptimizedKey);
    if (isAmd && !obs_data_get_bool(settings, perfOptimizedKey))
        obs_data_set_bool(settings, perfOptimizedKey, true);
    auto flowRes = static_cast<uint32_t>(obs_data_get_int(settings, flowResolutionKey));
    if (!is_valid_vfg_flow_resolution(flowRes) || flowRes == 0) {
        flowRes = default_vfg_flow_resolution;
        obs_data_set_int(settings, flowResolutionKey, static_cast<long long>(flowRes));
    }
    auto backoffMaxSec = static_cast<uint32_t>(obs_data_get_int(settings, backoffMaxSecKey));
    if (!is_valid_vfg_backoff_max_sec(backoffMaxSec) || backoffMaxSec == 0) {
        backoffMaxSec = default_vfg_backoff_max_sec;
        obs_data_set_int(settings, backoffMaxSecKey, static_cast<long long>(backoffMaxSec));
    }
    const auto dedupRaw = obs_data_get_int(settings, dedupModeKey);
    const bool dedupValid = is_valid_dedup_mode(static_cast<uint32_t>(dedupRaw));
    // An out-of-range saved value (for example 99) must never reach the session header.
    if (!dedupValid) obs_data_set_int(settings, dedupModeKey, static_cast<long long>(DedupMode::OffExact));
    uint32_t dedup = dedupValid ? static_cast<uint32_t>(dedupRaw) : static_cast<uint32_t>(DedupMode::OffExact);
    bool fgSmooth = obs_data_get_bool(settings, fgSmoothKey);
    const uint32_t subtitleHold = obs_data_get_bool(settings, subtitleHoldKey) ? 1u : 0u;
    const uint32_t dynamicHud = obs_data_get_bool(settings, dynamicHudKey) ? 1u : 0u;
    const uint32_t fgAntiFlicker = obs_data_get_bool(settings, fgAntiFlickerKey) ? 1u : 0u;
    const uint32_t borderGuard = obs_data_get_bool(settings, borderGuardKey) ? 1u : 0u;
    const uint32_t liveAnchor = obs_data_get_bool(settings, liveAnchorKey) ? 1u : 0u;
    const auto hud = static_cast<uint32_t>(std::clamp<long long>(obs_data_get_int(settings, "vfg_fps_overlay"), 0, 2));
    const uint32_t ll = obs_data_get_bool(settings, "vfg_low_latency") ? 1u : 0u;
    const uint32_t gp = obs_data_get_bool(settings, "vfg_gpu_priority") ? 1u : 0u;
    const bool hideFromCapture = obs_data_get_bool(settings, "vfg_hide_from_capture");
    const bool hideSourceCanvas = obs_data_get_bool(settings, "vfg_hide_source_canvas");
    const char* mon = obs_data_get_string(settings, "vfg_monitor");
    const char* dlssgPath = obs_data_get_string(settings, dlssgDllPathKey);
    const bool enabled = obs_data_get_bool(settings, "vfg_upscale");
    const bool compare = obs_data_get_bool(settings, "vfg_upscale_compare");
    const auto backend = decode_backend(obs_data_get_int(settings, "vfg_backend"));
    // Persisted values from a retired backend become NativeVfg here, at the
    // OBS settings boundary, so the next scene save carries a supported value.
    if (obs_data_get_int(settings, "vfg_backend") != static_cast<long long>(backend))
        obs_data_set_int(settings, "vfg_backend", static_cast<long long>(backend));
    const bool xefgUnlock = obs_data_get_bool(settings, xefgMfgUnlockKey);
    const bool xefgPacing = obs_data_get_bool(settings, xefgPacingKey);
    const auto xefgMask = xefg_stability_mask_for(backend,
        (xefgUnlock ? xefg_mask_mfg_unlock : 0u) | (xefgPacing ? xefg_mask_extra_pacing : 0u));
    const bool sharedNvof = obs_data_get_bool(settings, "vfg_shared_nvof");
    bool xessReady = false;
    (void)xess_runtime_directory(xessReady);
    const auto uiPolicy = ui::policy(selection_from(settings, xessReady));
    // Normalize only a count the current switches cannot represent; a refused
    // 6x keeps its request so the next open retries it.
    normalize_saved_multiplier(settings, uiPolicy, mult);
    if (!uiPolicy.split_compare_enabled)
        obs_data_set_bool(settings, "split_compare_enabled", false);
    std::lock_guard lock(tap.command);
    tap.splitSetting.update(settings);
    if (obs_upscale::update(tap.upscale, settings, enabled && !compare, enabled) && tap.runningMultiplier <= 1)
        tap.breakPair = true;
    const auto previousDedup = tap.dedupMode;
    const auto previousLiveAnchor = tap.liveAnchor;
    if (fgSmooth && dedup != static_cast<uint32_t>(DedupMode::Adaptive60To30)) {
        if (tap.fgSmooth == 0) {
            dedup = static_cast<uint32_t>(DedupMode::Adaptive60To30);
            obs_data_set_int(settings, dedupModeKey, static_cast<long long>(dedup));
        } else {
            fgSmooth = false;
            obs_data_set_bool(settings, fgSmoothKey, false);
        }
    }
    tap.backend = backend;
    tap.lastRequestedMultiplier = mult >= ui::multiplier_min ? mult : uiPolicy.effective_multiplier;
    tap.multiplier = uiPolicy.keep_saved_request && mult >= ui::multiplier_min && mult <= ui::multiplier_max_xefg
        ? mult : uiPolicy.effective_multiplier;
    tap.xefgMfgUnlock = xefgUnlock;
    tap.xefgPacing = xefgPacing;
    tap.quality = quality;
    tap.vfgPerfOptimized = perfOptimized ? 1u : 0u;
    tap.vfgFlowResolution = flowRes;
    tap.fgSmooth = fgSmooth ? 1u : 0u;
    tap.subtitleHold = uiPolicy.hud_lock_enabled ? subtitleHold : 0u;
    tap.dynamicHud = uiPolicy.hud_lock_enabled ? dynamicHud : 0u;
    tap.fgAntiFlicker = uiPolicy.hud_lock_enabled ? fgAntiFlicker : 0u;
    tap.borderGuard = uiPolicy.hud_lock_enabled ? borderGuard : 0u;
    tap.vfgBackoffMaxSec = backoffMaxSec;
    tap.dedupMode = dedup;
    tap.liveAnchor = liveAnchor;
    tap.fpsOverlay = hud;
    tap.lowLatency = ll;
    tap.gpuPriority = gp;
    tap.hideFromCapture = hideFromCapture;
    tap.xefgStabilityMask = xefgMask;
    tap.sharedNvof = sharedNvof;
    tap.gpuShotChange = obs_data_get_bool(settings, "vfg_gpu_shot_change");
    tap.hudLock = uiPolicy.hud_lock_enabled && obs_data_get_bool(settings, "vfg_hud_lock");
    tap.pacingRepair = obs_data_get_bool(settings, "vfg_pacing_repair");
    tap.adaptiveFg = obs_data_get_bool(settings, "vfg_adaptive_fg");
    tap.adaptiveTargetFps = static_cast<uint32_t>(std::clamp(obs_data_get_int(settings, "vfg_adaptive_target_fps"), 0LL, static_cast<long long>(LONG_MAX)));
    tap.hideSourceCanvas.store(hideSourceCanvas, std::memory_order_release);
    tap.monitorId = mon ? mon : "";
    tap.dlssgDllPath = dlssgPath ? dlssgPath : "";
    tap.lastRefusal.clear();
    if (tap.controller) {
        tap.controller->set_fps_overlay(tap.fpsOverlay);
        tap.controller->set_low_latency(tap.lowLatency);
        tap.controller->set_hide_from_capture(tap.hideFromCapture ? 1u : 0u);
        tap.controller->set_hud_lock(tap.hudLock);
        tap.controller->set_pacing_repair(tap.pacingRepair);
        tap.controller->set_adaptive_fg(tap.adaptiveFg);
        tap.controller->set_adaptive_target_fps(tap.adaptiveTargetFps);
        tap.controller->set_dedup_mode(tap.dedupMode);
        tap.controller->set_live_anchor(tap.liveAnchor);
        tap.controller->set_multiplier(tap.multiplier);
        if (tap.dedupMode != previousDedup || tap.liveAnchor != previousLiveAnchor)
            blog(LOG_INFO, "[vfg] live settings applied dedup_mode=%u live_anchor=%u", tap.dedupMode, tap.liveAnchor);
    }
}

#ifdef OBS_NR_VFG_QA_ACTION
constexpr char qaKey[] = "vfg_qa_request_v1";
constexpr std::size_t qaTokenSize = 32;
struct QaAction {
    char token[qaTokenSize + 1]{};
    std::atomic_bool pending{false};
    std::atomic_ullong lastSequence{0};
    bool armed{};
};
QaAction qa;

void init_qa_action()
{
    const auto n = GetEnvironmentVariableA("OBS_NR_VFG_QA_ARM", qa.token, ARRAYSIZE(qa.token));
    qa.armed = n == qaTokenSize && std::string_view(qa.token, qaTokenSize).find_first_not_of("0123456789abcdef") == std::string_view::npos;
    blog(LOG_INFO, "[vfg-qa] gate=%s", qa.armed ? "armed" : "unarmed");
}

enum class QaVerb { Open2x, Close };
struct QaRequest {
    obs_weak_source_t* source;
    unsigned long long sequence;
    QaVerb verb;
    ~QaRequest() { obs_weak_source_release(source); }
};

void qa_ack(unsigned long long sequence, const char* outcome)
{
    blog(LOG_INFO, "[vfg-qa] seq=%llu outcome=%s qpc_ns=%llu", sequence, outcome,
        static_cast<unsigned long long>(clock_ns()));
}

void qa_dispatch(void* opaque)
{
    struct ReleasePending { ~ReleasePending() { qa.pending.store(false); } } pending;
    const std::unique_ptr<QaRequest> request(static_cast<QaRequest*>(opaque));
    if (!obs_in_task_thread(OBS_TASK_UI) || obs_in_task_thread(OBS_TASK_GRAPHICS)) {
        qa_ack(request->sequence, "wrong_thread");
        return;
    }
    const std::unique_ptr<obs_source_t, decltype(&obs_source_release)> source(
        obs_weak_source_get_source(request->source), &obs_source_release);
    auto* tap = source ? static_cast<Tap*>(obs_obj_get_data(source.get())) : nullptr;
    if (!tap) {
        qa_ack(request->sequence, "source_gone");
        return;
    }
    if (request->verb == QaVerb::Open2x) {
        qa_ack(request->sequence, start(*tap, false) ? "opened" : "rejected");
        return;
    }
    stop(tap);
    qa_ack(request->sequence, "closed");
}

void qa_update(void* opaque, obs_data_t* settings)
{
    if (!opaque || !settings) return;
    apply_settings(*static_cast<Tap*>(opaque), settings);
    if (!qa.armed) return;
    const char* raw = obs_data_get_string(settings, qaKey);
    if (!raw || !*raw) return;
    const std::string value(raw);
    obs_data_unset_user_value(settings, qaKey);
    if (value.size() <= qaTokenSize + 1 || value[qaTokenSize] != ':' ||
        std::string_view(value.data(), qaTokenSize) != std::string_view(qa.token, qaTokenSize)) {
        qa_ack(0, "invalid_arm");
        return;
    }
    const auto rest = std::string_view(value).substr(qaTokenSize + 1);
    const auto colon = rest.find(':');
    if (colon == std::string_view::npos) { qa_ack(0, "invalid_request"); return; }
    unsigned long long sequence = 0;
    const auto limit = rest.data() + colon;
    const auto parsed = std::from_chars(rest.data(), limit, sequence);
    const auto action = rest.substr(colon + 1);
    if (parsed.ec != std::errc{} || parsed.ptr != limit || !sequence || (action != "open2x" && action != "close")) {
        qa_ack(0, "invalid_request");
        return;
    }
    auto last = qa.lastSequence.load();
    do {
        if (sequence <= last) { qa_ack(sequence, "duplicate_or_stale"); return; }
    } while (!qa.lastSequence.compare_exchange_strong(last, sequence));
    if (qa.pending.exchange(true)) { qa_ack(sequence, "busy"); return; }
    auto& tap = *static_cast<Tap*>(opaque);
    auto* weak = obs_source_get_weak_source(tap.source);
    auto* request = new (std::nothrow) QaRequest{weak, sequence, action == "open2x" ? QaVerb::Open2x : QaVerb::Close};
    if (!request) {
        obs_weak_source_release(weak);
        qa.pending.store(false);
        qa_ack(sequence, "allocation_failed");
        return;
    }
    obs_queue_task(OBS_TASK_UI, qa_dispatch, request, false);
}
#endif

// One owner for the quality gate: ui::policy() decides whether the selected
// backend even reads session.quality, and the warning only adds the Fast mode.
bool quality_warning_visible(const ui::Policy& policy, obs_data_t* settings)
{
    const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
    return !isAmd && policy.quality_visible && settings && obs_data_get_int(settings, qualityKey) == 0;
}

// Forward declaration for preset/detail callbacks defined below.
void sync_visibility(obs_properties_t* properties, obs_data_t* settings);

enum class QuickPreset : long long {
    Custom = 0,
    Game60 = 1,
    Console30 = 2,
    Fast = 3,
};

bool matches_quick_preset(obs_data_t* settings, QuickPreset preset, bool isAmd)
{
    if (!settings) return false;
    if (obs_data_get_int(settings, "vfg_backend") != static_cast<long long>(Backend::NativeVfg))
        return false;
    if (!obs_data_get_bool(settings, perfOptimizedKey))
        return false;
    if (!obs_data_get_bool(settings, liveAnchorKey))
        return false;
    if (!obs_data_get_bool(settings, "vfg_low_latency"))
        return false;
    if ((preset == QuickPreset::Game60 || preset == QuickPreset::Console30) &&
        (!obs_data_get_bool(settings, borderGuardKey) || !obs_data_get_bool(settings, "vfg_pacing_repair") ||
         !obs_data_get_bool(settings, "vfg_gpu_shot_change") ||
         obs_data_get_int(settings, flowResolutionKey) != default_vfg_flow_resolution))
        return false;
    switch (preset) {
    case QuickPreset::Game60:
        return obs_data_get_int(settings, "vfg_multiplier") == 2 &&
            obs_data_get_int(settings, qualityKey) == static_cast<long long>(Quality::Medium) &&
            obs_data_get_int(settings, dedupModeKey) == static_cast<long long>(DedupMode::Auto) &&
            !obs_data_get_bool(settings, fgSmoothKey) &&
            obs_data_get_bool(settings, subtitleHoldKey) &&
            obs_data_get_bool(settings, fgAntiFlickerKey);
    case QuickPreset::Console30:
        return obs_data_get_int(settings, "vfg_multiplier") == 3 &&
            obs_data_get_int(settings, qualityKey) == static_cast<long long>(Quality::Medium) &&
            obs_data_get_int(settings, dedupModeKey) == static_cast<long long>(DedupMode::Adaptive60To30) &&
            obs_data_get_bool(settings, fgSmoothKey) &&
            obs_data_get_bool(settings, subtitleHoldKey) &&
            obs_data_get_bool(settings, fgAntiFlickerKey);
    case QuickPreset::Fast:
        return obs_data_get_int(settings, "vfg_multiplier") == 2 &&
            obs_data_get_int(settings, qualityKey) == static_cast<long long>(isAmd ? Quality::Medium : Quality::Low) &&
            obs_data_get_int(settings, dedupModeKey) == static_cast<long long>(DedupMode::Auto) &&
            !obs_data_get_bool(settings, fgSmoothKey) &&
            !obs_data_get_bool(settings, "vfg_hud_lock") &&
            !obs_data_get_bool(settings, subtitleHoldKey) &&
            !obs_data_get_bool(settings, dynamicHudKey) &&
            !obs_data_get_bool(settings, fgAntiFlickerKey) &&
            !obs_data_get_bool(settings, borderGuardKey) &&
            !obs_data_get_bool(settings, "vfg_gpu_shot_change");
    case QuickPreset::Custom:
    default:
        return false;
    }
}

void apply_quick_preset(obs_data_t* settings, QuickPreset preset, bool isAmd)
{
    if (!settings) return;
    // Invariant: vfg_xefg_mfg_unlock and vfg_xefg_pacing remain opt-in off;
    // no quick preset ever turns either switch on.
    if (preset == QuickPreset::Game60 || preset == QuickPreset::Console30) {
        obs_data_set_bool(settings, borderGuardKey, true);
        obs_data_set_bool(settings, "vfg_gpu_shot_change", true);
        obs_data_set_bool(settings, "vfg_pacing_repair", true);
        obs_data_set_int(settings, flowResolutionKey, default_vfg_flow_resolution);
    }
    switch (preset) {
    case QuickPreset::Game60:
        obs_data_set_int(settings, "vfg_backend", static_cast<long long>(Backend::NativeVfg));
        obs_data_set_int(settings, "vfg_multiplier", 2);
        obs_data_set_bool(settings, perfOptimizedKey, true);
        obs_data_set_int(settings, qualityKey, static_cast<long long>(Quality::Medium));
        obs_data_set_int(settings, dedupModeKey, static_cast<long long>(DedupMode::Auto));
        obs_data_set_bool(settings, fgSmoothKey, false);
        obs_data_set_bool(settings, liveAnchorKey, true);
        obs_data_set_bool(settings, subtitleHoldKey, true);
        obs_data_set_bool(settings, fgAntiFlickerKey, true);
        obs_data_set_bool(settings, "vfg_low_latency", true);
        break;
    case QuickPreset::Console30:
        obs_data_set_int(settings, "vfg_backend", static_cast<long long>(Backend::NativeVfg));
        obs_data_set_int(settings, "vfg_multiplier", 3);
        obs_data_set_bool(settings, perfOptimizedKey, true);
        obs_data_set_int(settings, qualityKey, static_cast<long long>(Quality::Medium));
        obs_data_set_int(settings, dedupModeKey, static_cast<long long>(DedupMode::Adaptive60To30));
        obs_data_set_bool(settings, fgSmoothKey, true);
        obs_data_set_bool(settings, liveAnchorKey, true);
        obs_data_set_bool(settings, subtitleHoldKey, true);
        obs_data_set_bool(settings, fgAntiFlickerKey, true);
        obs_data_set_bool(settings, "vfg_low_latency", true);
        break;
    case QuickPreset::Fast:
        obs_data_set_int(settings, "vfg_backend", static_cast<long long>(Backend::NativeVfg));
        obs_data_set_int(settings, "vfg_multiplier", 2);
        obs_data_set_bool(settings, perfOptimizedKey, true);
        obs_data_set_int(settings, qualityKey, static_cast<long long>(isAmd ? Quality::Medium : Quality::Low));
        obs_data_set_int(settings, dedupModeKey, static_cast<long long>(DedupMode::Auto));
        obs_data_set_bool(settings, fgSmoothKey, false);
        obs_data_set_bool(settings, liveAnchorKey, true);
        obs_data_set_bool(settings, "vfg_low_latency", true);
        obs_data_set_bool(settings, "vfg_hud_lock", false);
        obs_data_set_bool(settings, subtitleHoldKey, false);
        obs_data_set_bool(settings, dynamicHudKey, false);
        obs_data_set_bool(settings, fgAntiFlickerKey, false);
        obs_data_set_bool(settings, borderGuardKey, false);
        obs_data_set_bool(settings, "vfg_gpu_shot_change", false);
        break;
    case QuickPreset::Custom:
    default:
        break;
    }
}

void demote_quick_preset_on_detail_edit(obs_property_t* prop, obs_data_t* settings)
{
    if (!prop || !settings) return;
    const char* name = obs_property_name(prop);
    if (!name || std::strcmp(name, quickPresetKey) == 0 || std::strcmp(name, showAdvancedKey) == 0)
        return;
    const auto rawPreset = obs_data_get_int(settings, quickPresetKey);
    if (rawPreset < static_cast<long long>(QuickPreset::Game60) ||
        rawPreset > static_cast<long long>(QuickPreset::Fast))
        return;
    const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
    if (!matches_quick_preset(settings, static_cast<QuickPreset>(rawPreset), isAmd))
        obs_data_set_int(settings, quickPresetKey, static_cast<long long>(QuickPreset::Custom));
}

bool refresh_quality_warning(obs_properties_t* properties, obs_property_t* prop, obs_data_t* settings)
{
    demote_quick_preset_on_detail_edit(prop, settings);
    const auto policy = ui::policy(selection_from(settings, false));
    obs_property_set_visible(obs_properties_get(properties, qualityWarningKey),
        quality_warning_visible(policy, settings));
    return true;
}

bool refresh_fg_smooth(obs_properties_t*, obs_property_t* prop, obs_data_t* settings)
{
    if (!settings) return false;
    if (obs_data_get_bool(settings, fgSmoothKey))
        obs_data_set_int(settings, dedupModeKey, static_cast<long long>(DedupMode::Adaptive60To30));
    demote_quick_preset_on_detail_edit(prop, settings);
    return true;
}

bool refresh_dedup_mode(obs_properties_t*, obs_property_t* prop, obs_data_t* settings)
{
    if (!settings) return false;
    if (obs_data_get_int(settings, dedupModeKey) != static_cast<long long>(DedupMode::Adaptive60To30))
        obs_data_set_bool(settings, fgSmoothKey, false);
    demote_quick_preset_on_detail_edit(prop, settings);
    return true;
}

bool on_vfg_detail_modified(obs_properties_t*, obs_property_t* prop, obs_data_t* settings)
{
    demote_quick_preset_on_detail_edit(prop, settings);
    return true;
}

void populate_quality_list(obs_property_t* qual, bool isAmd, bool allowMixed)
{
    if (!qual) return;
    obs_property_list_clear(qual);
    if (!isAmd)
        obs_property_list_add_int(qual, obs_module_text("VFG.Quality.Fast"), static_cast<long long>(Quality::Low));
    obs_property_list_add_int(qual, obs_module_text("VFG.Quality.Balanced"), static_cast<long long>(Quality::Medium));
    obs_property_list_add_int(qual, obs_module_text("VFG.Quality.Best"), static_cast<long long>(Quality::High));
    if (allowMixed) {
        obs_property_list_add_int(qual, obs_module_text("VFG.Quality.MixedHighMed"),
            static_cast<long long>(Quality::MixedHighMed));
        if (!isAmd) {
            obs_property_list_add_int(qual, obs_module_text("VFG.Quality.MixedHighLow"),
                static_cast<long long>(Quality::MixedHighLow));
            obs_property_list_add_int(qual, obs_module_text("VFG.Quality.MixedMedLow"),
                static_cast<long long>(Quality::MixedMedLow));
        }
    }
}

struct UiLive {
    bool preview_open{};
    bool nr_present{};
    bool nr_enabled{};
    uint64_t frames{};
    uint64_t hits{};
    std::string refusal;
    uint32_t lastRequestedMultiplier{};
    uint32_t xefgRequested{}, xefgConfigured{}, xefgObserved{}, xefgRequestMultiplier{};
    LONG xefgRefusalCode{};
    uint32_t dlssgState{}, dlssgMaxMultiplier{};
};

UiLive ui_live(obs_properties_t* properties)
{
    UiLive live;
    auto* tap = properties ? static_cast<Tap*>(obs_properties_get_param(properties)) : nullptr;
    if (!tap) return live;
    std::lock_guard lock(tap->command);
    live.preview_open = tap->controller && tap->controller->alive() && !tap->stopping;
    live.nr_present = tap->nrPresent;
    live.nr_enabled = tap->nrEnabled;
    live.frames = tap->flowCounts.eligible;
    live.hits = tap->flowCounts.hits;
    live.refusal = tap->lastRefusal;
    live.lastRequestedMultiplier = tap->lastRequestedMultiplier;
    if (tap->controller) {
        const auto settings = tap->controller->live_settings();
        live.xefgRequested = settings.xefgRequested;
        live.xefgConfigured = settings.xefgConfigured;
        live.xefgObserved = settings.xefgObserved;
        live.xefgRequestMultiplier = settings.xefgRequestMultiplier;
        live.xefgRefusalCode = settings.xefgRefusalCode;
        live.dlssgState = settings.dlssgState;
        live.dlssgMaxMultiplier = settings.dlssgMaxMultiplier;
    }
    return live;
}

std::string multiplier_label(uint32_t multiplier)
{
    switch (multiplier) {
    case 2: return "2x (120fps)";
    case 3: return "3x (180fps)";
    case 4: return "4x (240fps)";
    case 5: return "5x (300fps)";
    case 6: return "6x (360fps)";
    default: return std::to_string(multiplier) + "x";
    }
}

void set_visible(obs_properties_t* properties, const char* key, bool visible)
{
    if (auto* property = obs_properties_get(properties, key))
        obs_property_set_visible(property, visible);
}

void set_info(obs_properties_t* properties, const char* key, const std::string& text)
{
    if (auto* property = obs_properties_get(properties, key))
        obs_property_set_description(property, text.c_str());
}

void sync_visibility(obs_properties_t* properties, obs_data_t* settings)
{
    if (!properties || !settings) return;
    const auto backend = decode_backend(obs_data_get_int(settings, "vfg_backend"));
    bool xessReady = false;
    const auto xessDir = xess_runtime_directory(xessReady);
    const auto live = ui_live(properties);
    ui::Telemetry telemetry{};
    if (backend == Backend::XeFg) {
        telemetry.requested = live.xefgRequested ? live.xefgRequested : live.xefgRequestMultiplier;
        telemetry.configured = live.xefgConfigured;
        telemetry.observed = live.xefgObserved;
        telemetry.refusal = static_cast<uint32_t>(live.xefgRefusalCode);
    }
    const auto selection = selection_from(settings, xessReady, telemetry);
    const auto policy = ui::policy(selection);

    // Hide controls whose consumer never runs on the selected backend: the
    // presenter reads Quality only for NativeVfg and builds Reflex only for
    // NativeVfg. The Shared NVOF toggle is not read by any presenter, so it
    // stays hidden for every backend while the status row keeps reporting the
    // NR feed. GPU cut detection and the FPS overlay stay visible everywhere:
    // the shared compare feeds every backend's cut reset and record_present_copy
    // also draws the HUD, XeFG's proxy backbuffer included.
    const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
    const bool showAdvanced = obs_data_get_bool(settings, showAdvancedKey);
    set_visible(properties, qualityKey, policy.quality_visible);
    if (auto* qual = obs_properties_get(properties, qualityKey)) {
        populate_quality_list(qual, isAmd, policy.effective_multiplier >= 3);
        const auto currentQuality = decode_quality(obs_data_get_int(settings, qualityKey));
        if (isAmd && !is_amd_supported_quality(currentQuality))
            obs_data_set_int(settings, qualityKey, static_cast<long long>(Quality::Medium));
    }
    set_visible(properties, qualityWarningKey, quality_warning_visible(policy, settings));
    set_visible(properties, perfOptimizedKey, policy.quality_visible);
    if (auto* perf = obs_properties_get(properties, perfOptimizedKey)) {
        obs_property_set_enabled(perf, !isAmd);
        obs_property_set_long_description(perf, obs_module_text(
            isAmd ? "VFG.Hint.PerfOptimizedAmd" : "VFG.Hint.PerfOptimized"));
        if (isAmd) obs_data_set_bool(settings, perfOptimizedKey, true);
    }
    set_visible(properties, flowResolutionKey, showAdvanced && policy.quality_visible);
    set_visible(properties, fgSmoothKey, showAdvanced && policy.quality_visible);
    set_visible(properties, dedupModeKey, showAdvanced);
    set_visible(properties, liveAnchorKey, showAdvanced);
    set_visible(properties, "vfg_monitor", showAdvanced);
    set_visible(properties, "vfg_fps_overlay", showAdvanced);
    set_visible(properties, "vfg_gpu_priority", showAdvanced);
    set_visible(properties, "vfg_grp_ab", showAdvanced);
    set_visible(properties, backoffMaxSecKey, showAdvanced && policy.quality_visible);
    set_visible(properties, "vfg_gpu_shot_change", showAdvanced);
    set_visible(properties, "vfg_pacing_repair", showAdvanced);
    set_visible(properties, "vfg_adaptive_fg", showAdvanced);
    set_visible(properties, "vfg_adaptive_target_fps", showAdvanced && obs_data_get_bool(settings, "vfg_adaptive_fg"));
    set_visible(properties, "vfg_shared_nvof", policy.shared_nvof_visible);
    set_visible(properties, "vfg_xess_runtime_info", policy.xess_runtime_visible);
    set_visible(properties, dlssgDllPathKey, policy.dlssg_options_visible);

    if (auto* mult = obs_properties_get(properties, "vfg_multiplier")) {
        obs_property_list_clear(mult);
        for (uint32_t value = ui::multiplier_min; value <= policy.multiplier_limit; ++value) {
            std::string label = multiplier_label(value);
            // XeFG above 2x is offered as unproven until a run actually
            // requested and observed that count. Other backends keep their
            // existing labels and ceilings.
            if (policy.xefg_toggles_visible && value > policy.proven_multiplier) {
                label += " (";
                label += obs_module_text("VFG.Multiplier.Unproven");
                label += ")";
            }
            obs_property_list_add_int(mult, label.c_str(), value);
        }
        normalize_saved_multiplier(settings, policy,
            static_cast<uint32_t>(obs_data_get_int(settings, "vfg_multiplier")));
        obs_property_set_long_description(mult, obs_module_text(policy.multiplier_hint_key));
    }
    if (auto* notice = obs_properties_get(properties, "vfg_multiplier_notice")) {
        uint32_t requested = policy.requested_multiplier;
        if (live.lastRequestedMultiplier > requested) requested = live.lastRequestedMultiplier;
        const bool over_offered = policy.xefg_toggles_visible && requested > policy.multiplier_limit;
        const char* noticeKey = "VFG.Status.MultiplierCapped";
        if (over_offered) {
            if (!policy.xefg_unlock) noticeKey = "VFG.Status.XeFg.UnlockOff";
            else if (!policy.xefg_pacing) noticeKey = "VFG.Status.XeFg.PacingOff";
            else if (policy.multiplier_reason_key) noticeKey = policy.multiplier_reason_key;
        }
        obs_property_set_visible(notice, over_offered);
        obs_property_set_description(notice, obs_module_text(noticeKey));
    }
    set_visible(properties, xefgMfgUnlockKey, policy.xefg_toggles_visible);
    set_visible(properties, xefgPacingKey, policy.xefg_toggles_visible);
    for (const char* key : {xefgMfgUnlockKey, xefgPacingKey})
        if (auto* row = obs_properties_get(properties, key))
            obs_property_set_enabled(row, !live.preview_open);
    if (auto* telemetryRow = obs_properties_get(properties, "vfg_xefg_telemetry")) {
        obs_property_set_visible(telemetryRow, policy.xefg_toggles_visible);
        obs_property_set_description(telemetryRow, ui::multiplier_telemetry_text(policy.xefg_telemetry,
            [](const char* key) { return std::string(obs_module_text(key)); }).c_str());
    }

    for (const auto* key : {"split_compare_enabled", "split_compare_position", "split_compare_swap"})
        set_visible(properties, key, showAdvanced && policy.split_compare_enabled);
    if (!policy.split_compare_enabled) obs_data_set_bool(settings, "split_compare_enabled", false);
    if (auto* notice = obs_properties_get(properties, "vfg_split_compare_notice")) {
        obs_property_set_visible(notice, showAdvanced && !policy.split_compare_enabled);
        obs_property_set_description(notice, obs_module_text(
            policy.split_reason_key ? policy.split_reason_key : "VFG.Status.SplitCompareXeFg"));
    }

    set_visible(properties, "vfg_hud_lock", showAdvanced && policy.hud_lock_enabled);
    set_visible(properties, subtitleHoldKey, showAdvanced && policy.hud_lock_enabled);
    set_visible(properties, dynamicHudKey, showAdvanced && policy.hud_lock_enabled);
    set_visible(properties, fgAntiFlickerKey, showAdvanced && policy.hud_lock_enabled);
    set_visible(properties, borderGuardKey, showAdvanced && policy.hud_lock_enabled);
    if (auto* notice = obs_properties_get(properties, "vfg_hud_lock_notice")) {
        obs_property_set_visible(notice, !policy.hud_lock_enabled);
        obs_property_set_description(notice, obs_module_text(
            policy.hud_lock_reason_key ? policy.hud_lock_reason_key : "VFG.Status.HudLockXeFg"));
    }
    set_visible(properties, "vfg_hide_from_capture", showAdvanced);
    set_visible(properties, "vfg_hide_source_canvas", showAdvanced);
    set_visible(properties, "vfg_upscale_compare", showAdvanced);
    set_visible(properties, "vfg_proxy_scale_notice", backend == Backend::XeFg);
    obs_upscale::sync_visibility(properties, settings);

    if (auto* lowLatency = obs_properties_get(properties, "vfg_low_latency")) {
        const bool forced = policy.low_latency_reason_key != nullptr;
        obs_property_set_visible(lowLatency, policy.low_latency_visible);
        obs_property_set_enabled(lowLatency, !forced);
        obs_property_set_long_description(lowLatency, obs_module_text(
            forced ? "VFG.Hint.LowLatencyXeFg" : "VFG.Hint.LowLatency"));
    }
    if (auto* notice = obs_properties_get(properties, "vfg_low_latency_notice")) {
        obs_property_set_visible(notice, policy.low_latency_visible && policy.low_latency_reason_key != nullptr);
        obs_property_set_description(notice, obs_module_text(
            policy.low_latency_reason_key ? policy.low_latency_reason_key : "VFG.Status.LowLatencyForced"));
    }

    const char* statusKey = "VFG.Status.Ready";
    if (backend == Backend::XeFg)
        statusKey = xessReady ? "VFG.Status.XeFg.Ready" : "VFG.Status.XeFg.RuntimeMissing";
    else if (backend == Backend::RifeTrt)
        statusKey = "VFG.Status.RifeTrt.Ready";
    else if (backend == Backend::DlssG) {
        const char* rawCustom = obs_data_get_string(settings, dlssgDllPathKey);
        const std::wstring customPath = rawCustom && *rawCustom ? utf8_to_wide(rawCustom) : std::wstring{};
        std::string dlssgReason;
        const bool dlssgReady = !isAmd && (!customPath.empty()
            ? Controller::validate_dlssg_dll(customPath, dlssgReason)
            : !Controller::find_dlssg_dll_path().empty());
        statusKey = dlssgReady ? "VFG.Status.DlssG.Ready" : "VFG.Status.DlssG.Missing";
    } else {
        const bool hasDml = !Controller::find_dml_runtime_dir().empty();
        const bool hasCuda = !Controller::find_runtime_dir().empty();
        statusKey = (isAmd ? hasDml : (hasCuda || hasDml)) ? "VFG.Status.Ready" : "VFG.Status.MissingRuntime";
    }
    if (auto* status = obs_properties_get(properties, "vfg_status")) {
        std::string text;
        if (!live.refusal.empty() && !live.preview_open) {
            text = obs_module_text("VFG.Status.Refused");
            text += " ";
            text += obs_module_text(live.refusal.c_str());
        } else if (live.preview_open) {
            text = obs_module_text("VFG.Status.PreviewOpen");
            text += " ";
            text += obs_module_text(ui::backend_key(static_cast<uint32_t>(backend)));
            if (backend == Backend::DlssG && live.dlssgState != 0) {
                text += " | ";
                switch (static_cast<DlssgState>(live.dlssgState)) {
                case DlssgState::Active:
                    text += obs_module_text("VFG.Status.DlssG.Active");
                    if (live.dlssgMaxMultiplier >= 2) {
                        text += " (max ";
                        text += std::to_string(live.dlssgMaxMultiplier);
                        text += "x)";
                    }
                    break;
                case DlssgState::FallbackCuda:
                    text += obs_module_text("VFG.Status.DlssG.FallbackCuda");
                    break;
                case DlssgState::FallbackDml:
                    text += obs_module_text("VFG.Status.DlssG.FallbackDml");
                    break;
                case DlssgState::Fallback1x:
                    text += obs_module_text("VFG.Status.DlssG.Fallback1x");
                    break;
                default:
                    break;
                }
            }
            text += " | ";
            text += obs_module_text(statusKey);
        } else {
            text = obs_module_text(statusKey);
        }
        obs_property_set_description(status, text.c_str());
    }

    std::string runtimeInfo;
    if (!live.refusal.empty()) {
        runtimeInfo = obs_module_text("VFG.Status.Refused");
        runtimeInfo += " ";
        runtimeInfo += obs_module_text(live.refusal.c_str());
        runtimeInfo += " | ";
    }
    runtimeInfo += obs_module_text(xessReady ? "VFG.Status.XeFg.RuntimeFound" : "VFG.Status.XeFg.RuntimeNotFound");
    if (!xessDir.empty()) {
        runtimeInfo += " (";
        runtimeInfo += wide_to_utf8(xessDir.c_str());
        runtimeInfo += ")";
    }
    runtimeInfo += " | ";
    runtimeInfo += obs_module_text("VFG.Status.Requested");
    runtimeInfo += " ";
    runtimeInfo += obs_module_text(ui::backend_key(static_cast<uint32_t>(backend)));
    runtimeInfo += " ";
    runtimeInfo += std::to_string(backend == Backend::XeFg ? policy.requested_multiplier : policy.effective_multiplier);
    runtimeInfo += "x";
    if (live.preview_open) {
        runtimeInfo += " | ";
        runtimeInfo += obs_module_text("VFG.Status.FallbackNote");
    }
    if (policy.multiplier_reason_key) {
        runtimeInfo += " | ";
        runtimeInfo += obs_module_text(policy.multiplier_reason_key);
    }
    if (policy.low_latency_reason_key) {
        runtimeInfo += " | ";
        runtimeInfo += obs_module_text(policy.low_latency_reason_key);
    }
    set_info(properties, "vfg_xess_runtime_info", runtimeInfo);

    const ui::SharedNvofInput sharedInput{
        // The Shared NVOF toggle is dormant (no presenter reads the session
        // flag), so the status row reports the live feed instead of a saved
        // value that changes nothing.
        live.preview_open, true, live.nr_present, live.nr_enabled, live.frames, live.hits};
    const auto shared = ui::shared_nvof_status_text(sharedInput,
        [](const char* key) { return std::string(obs_module_text(key)); });
    set_info(properties, "vfg_shared_nvof_status", shared);
}

bool refresh_backend_properties(obs_properties_t* properties, obs_property_t* prop, obs_data_t* settings)
{
    if (!properties || !settings) return false;
    const char* name = prop ? obs_property_name(prop) : nullptr;
    if (name && std::strcmp(name, quickPresetKey) == 0) {
        const auto rawPreset = obs_data_get_int(settings, quickPresetKey);
        if (rawPreset >= static_cast<long long>(QuickPreset::Game60) &&
            rawPreset <= static_cast<long long>(QuickPreset::Fast)) {
            const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
            apply_quick_preset(settings, static_cast<QuickPreset>(rawPreset), isAmd);
        }
    } else {
        demote_quick_preset_on_detail_edit(prop, settings);
    }
    sync_visibility(properties, settings);
    return true;
}

obs_properties_t* properties(void* opaque)
{
    // Callbacks receive the topmost properties object (libobs get_topmost_parent),
    // so this is the one that must carry the live Tap.
    auto* p = obs_properties_create_param(opaque, nullptr);
    auto* coreGrp = obs_properties_create();
    auto* quickPreset = obs_properties_add_list(coreGrp, quickPresetKey, obs_module_text("VFG.QuickPreset"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(quickPreset, obs_module_text("VFG.QuickPreset.Custom"),
        static_cast<long long>(QuickPreset::Custom));
    obs_property_list_add_int(quickPreset, obs_module_text("VFG.QuickPreset.Game60"),
        static_cast<long long>(QuickPreset::Game60));
    obs_property_list_add_int(quickPreset, obs_module_text("VFG.QuickPreset.Console30"),
        static_cast<long long>(QuickPreset::Console30));
    obs_property_list_add_int(quickPreset, obs_module_text("VFG.QuickPreset.Fast"),
        static_cast<long long>(QuickPreset::Fast));
    obs_property_set_long_description(quickPreset, obs_module_text("VFG.Hint.QuickPreset"));
    obs_property_set_modified_callback(quickPreset, refresh_backend_properties);

    auto* backend = obs_properties_add_list(coreGrp, "vfg_backend", obs_module_text("VFG.Backend"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(backend, obs_module_text("VFG.Backend.Native"), static_cast<long long>(Backend::NativeVfg));
    obs_property_list_add_int(backend, obs_module_text("VFG.Backend.XeFg"), static_cast<long long>(Backend::XeFg));
    obs_property_list_add_int(backend, obs_module_text("VFG.Backend.RifeTrt"), static_cast<long long>(Backend::RifeTrt));
    obs_property_list_add_int(backend, obs_module_text("VFG.Backend.DlssG"), static_cast<long long>(Backend::DlssG));
    obs_property_set_long_description(backend, obs_module_text("VFG.Hint.Reopen"));
    obs_property_set_modified_callback(backend, refresh_backend_properties);

    auto* dlssgDll = obs_properties_add_path(coreGrp, dlssgDllPathKey, obs_module_text("VFG.DlssG.DllPath"),
        OBS_PATH_FILE, "DLSS-G DLL (nvngx_dlssg.dll);;DLL (*.dll)", nullptr);
    obs_property_set_long_description(dlssgDll, obs_module_text("VFG.Hint.DlssG.DllPath"));
    obs_property_set_visible(dlssgDll, false);
    obs_property_set_modified_callback(dlssgDll, refresh_backend_properties);

    auto* mult = obs_properties_add_list(coreGrp, "vfg_multiplier", obs_module_text("VFG.Multiplier"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(mult, "2x (120fps)", 2);
    obs_property_list_add_int(mult, "3x (180fps)", 3);
    obs_property_list_add_int(mult, "4x (240fps)", 4);
    obs_property_set_long_description(mult, obs_module_text("VFG.Hint.Multiplier"));
    obs_property_set_modified_callback(mult, refresh_backend_properties);
    auto* xefgUnlock = obs_properties_add_bool(coreGrp, xefgMfgUnlockKey,
        obs_module_text("VFG.XeFg.Unlock"));
    obs_property_set_long_description(xefgUnlock, obs_module_text("VFG.Hint.XeFg.Unlock"));
    obs_property_set_modified_callback(xefgUnlock, refresh_backend_properties);
    auto* xefgPacing = obs_properties_add_bool(coreGrp, xefgPacingKey,
        obs_module_text("VFG.XeFg.Pacing"));
    obs_property_set_long_description(xefgPacing, obs_module_text("VFG.Hint.XeFg.Pacing"));
    obs_property_set_modified_callback(xefgPacing, refresh_backend_properties);
    obs_property_set_visible(xefgUnlock, false);
    obs_property_set_visible(xefgPacing, false);
    auto* multiplierNotice = obs_properties_add_text(coreGrp, "vfg_multiplier_notice",
        obs_module_text("VFG.Status.XeFg.UnlockOff"), OBS_TEXT_INFO);
    obs_property_set_enabled(multiplierNotice, false);
    obs_property_set_visible(multiplierNotice, false);

    const bool isAmd = Controller::primary_adapter_vendor_id() == amd_vendor_id;
    auto* qual = obs_properties_add_list(coreGrp, qualityKey, obs_module_text("VFG.Quality"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    populate_quality_list(qual, isAmd, false);
    obs_property_set_long_description(qual, obs_module_text("VFG.Hint.Reopen"));
    auto* qualityWarning = obs_properties_add_text(coreGrp, qualityWarningKey,
        obs_module_text("VFG.QualityWarning"), OBS_TEXT_INFO);
    obs_property_set_enabled(qualityWarning, false);
    bool fastQuality = false;
    if (opaque) {
        auto* tap = static_cast<Tap*>(opaque);
        std::lock_guard lock(tap->command);
        fastQuality = !isAmd && tap->quality == Quality::Low;
    }
    obs_property_set_visible(qualityWarning, fastQuality);
    obs_property_set_modified_callback(qual, refresh_quality_warning);

    auto* perfOpt = obs_properties_add_bool(coreGrp, perfOptimizedKey, obs_module_text("VFG.PerfOptimized"));
    obs_property_set_long_description(perfOpt, obs_module_text(
        isAmd ? "VFG.Hint.PerfOptimizedAmd" : "VFG.Hint.PerfOptimized"));
    obs_property_set_enabled(perfOpt, !isAmd);
    obs_property_set_modified_callback(perfOpt, on_vfg_detail_modified);

    auto* flowRes = obs_properties_add_list(coreGrp, flowResolutionKey, obs_module_text("VFG.FlowResolution"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(flowRes, obs_module_text("VFG.FlowResolution.540"), 540);
    obs_property_list_add_int(flowRes, obs_module_text("VFG.FlowResolution.720"), 720);
    obs_property_list_add_int(flowRes, obs_module_text("VFG.FlowResolution.864"), 864);
    obs_property_list_add_int(flowRes, obs_module_text("VFG.FlowResolution.1080"), 1080);
    obs_property_set_long_description(flowRes, obs_module_text("VFG.Hint.FlowResolution"));
    obs_property_set_modified_callback(flowRes, on_vfg_detail_modified);

    auto* fgSmooth = obs_properties_add_bool(coreGrp, fgSmoothKey, obs_module_text("VFG.FgSmooth"));
    obs_property_set_long_description(fgSmooth, obs_module_text("VFG.Hint.FgSmooth"));
    obs_property_set_modified_callback(fgSmooth, refresh_fg_smooth);

    auto* dedup = obs_properties_add_list(coreGrp, dedupModeKey, obs_module_text("VFG.DedupMode"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(dedup, obs_module_text("VFG.DedupMode.Off"), static_cast<long long>(DedupMode::OffExact));
    obs_property_list_add_int(dedup, obs_module_text("VFG.DedupMode.Auto"), static_cast<long long>(DedupMode::Auto));
    obs_property_list_add_int(dedup, obs_module_text("VFG.DedupMode.Adaptive"),
        static_cast<long long>(DedupMode::Adaptive60To30));
    obs_property_list_add_int(dedup, obs_module_text("VFG.DedupMode.Fixed"),
        static_cast<long long>(DedupMode::Fixed60To30));
    obs_property_set_long_description(dedup, obs_module_text("VFG.Hint.DedupMode"));
    obs_property_set_modified_callback(dedup, refresh_dedup_mode);

    auto* liveAnchor = obs_properties_add_bool(coreGrp, liveAnchorKey, obs_module_text("VFG.LiveAnchor"));
    obs_property_set_long_description(liveAnchor, obs_module_text("VFG.Hint.LiveAnchor"));
    obs_property_set_modified_callback(liveAnchor, on_vfg_detail_modified);

    auto* sharedNvof = obs_properties_add_bool(coreGrp, "vfg_shared_nvof", obs_module_text("VFG.SharedNvof"));
    obs_property_set_long_description(sharedNvof, obs_module_text("VFG.Hint.SharedNvof"));
    obs_property_set_modified_callback(sharedNvof, refresh_backend_properties);

    auto* mon = obs_properties_add_list(coreGrp, "vfg_monitor", obs_module_text("VFG.Monitor"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(mon, obs_module_text("VFG.Monitor.Auto"), "");
    for (const auto& m : list_monitors()) {
        obs_property_list_add_string(mon, m.label.c_str(), m.deviceId.c_str());
    }
    obs_property_set_long_description(mon, obs_module_text("VFG.Hint.Reopen"));

    auto* hud = obs_properties_add_list(coreGrp, "vfg_fps_overlay", obs_module_text("VFG.FpsOverlay"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(hud, obs_module_text("VFG.FpsOverlay.Off"), 0);
    obs_property_list_add_int(hud, obs_module_text("VFG.FpsOverlay.TopLeft"), 1);
    obs_property_list_add_int(hud, obs_module_text("VFG.FpsOverlay.TopRight"), 2);
    obs_property_set_long_description(hud, obs_module_text("VFG.Hint.FpsOverlay"));

    auto* ll = obs_properties_add_bool(coreGrp, "vfg_low_latency", obs_module_text("VFG.LowLatency"));
    obs_property_set_long_description(ll, obs_module_text("VFG.Hint.LowLatency"));
    obs_property_set_modified_callback(ll, refresh_backend_properties);
    auto* llNotice = obs_properties_add_text(coreGrp, "vfg_low_latency_notice",
        obs_module_text("VFG.Status.LowLatencyForced"), OBS_TEXT_INFO);
    obs_property_set_enabled(llNotice, false);
    obs_property_set_visible(llNotice, false);
    auto* gp = obs_properties_add_bool(coreGrp, "vfg_gpu_priority", obs_module_text("VFG.GpuPriority"));
    obs_property_set_long_description(gp, obs_module_text("VFG.Hint.GpuPriority"));
    auto* showAdvanced = obs_properties_add_bool(coreGrp, showAdvancedKey, obs_module_text("VFG.ShowAdvanced"));
    obs_property_set_long_description(showAdvanced, obs_module_text("VFG.Hint.ShowAdvanced"));
    obs_property_set_modified_callback(showAdvanced, refresh_backend_properties);
    obs_properties_add_group(p, "vfg_grp_core", obs_module_text("VFG.Group.Core"), OBS_GROUP_NORMAL, coreGrp);

    auto* abGrp = obs_properties_create();
    auto* hudLock = obs_properties_add_bool(abGrp, "vfg_hud_lock", obs_module_text("VFG.HudLock"));
    obs_property_set_modified_callback(hudLock, refresh_backend_properties);
    auto* hudLockNotice = obs_properties_add_text(abGrp, "vfg_hud_lock_notice",
        obs_module_text("VFG.Status.HudLockXeFg"), OBS_TEXT_INFO);
    obs_property_set_enabled(hudLockNotice, false);
    obs_property_set_visible(hudLockNotice, false);
    auto* subtitleHold = obs_properties_add_bool(abGrp, subtitleHoldKey, obs_module_text("VFG.SubtitleHold"));
    obs_property_set_long_description(subtitleHold, obs_module_text("VFG.Hint.SubtitleHold"));
    obs_property_set_modified_callback(subtitleHold, on_vfg_detail_modified);
    auto* dynamicHud = obs_properties_add_bool(abGrp, dynamicHudKey, obs_module_text("VFG.DynamicHud"));
    obs_property_set_long_description(dynamicHud, obs_module_text("VFG.Hint.DynamicHud"));
    obs_property_set_modified_callback(dynamicHud, on_vfg_detail_modified);
    auto* antiFlicker = obs_properties_add_bool(abGrp, fgAntiFlickerKey, obs_module_text("VFG.AntiFlicker"));
    obs_property_set_long_description(antiFlicker, obs_module_text("VFG.Hint.AntiFlicker"));
    obs_property_set_modified_callback(antiFlicker, on_vfg_detail_modified);
    auto* borderGuard = obs_properties_add_bool(abGrp, borderGuardKey, obs_module_text("VFG.BorderGuard"));
    obs_property_set_long_description(borderGuard, obs_module_text("VFG.Hint.BorderGuard"));
    obs_property_set_modified_callback(borderGuard, on_vfg_detail_modified);
    auto* backoffMax = obs_properties_add_list(abGrp, backoffMaxSecKey, obs_module_text("VFG.BackoffMaxSec"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(backoffMax, obs_module_text("VFG.BackoffMaxSec.60"), 60);
    obs_property_list_add_int(backoffMax, obs_module_text("VFG.BackoffMaxSec.64"), 64);
    obs_property_list_add_int(backoffMax, obs_module_text("VFG.BackoffMaxSec.120"), 120);
    obs_property_set_long_description(backoffMax, obs_module_text("VFG.Hint.BackoffMaxSec"));
    auto* shot = obs_properties_add_bool(abGrp, "vfg_gpu_shot_change", obs_module_text("VFG.GpuShotChange"));
    obs_property_set_long_description(shot, obs_module_text("VFG.Hint.GpuShotChange"));
    obs_property_set_modified_callback(shot, on_vfg_detail_modified);
    auto* pacing = obs_properties_add_bool(abGrp, "vfg_pacing_repair", obs_module_text("VFG.PacingRepair"));
    obs_property_set_modified_callback(pacing, on_vfg_detail_modified);
    auto* adaptive = obs_properties_add_bool(abGrp, "vfg_adaptive_fg", obs_module_text("VFG.AdaptiveFG"));
    auto* target = obs_properties_add_list(abGrp, "vfg_adaptive_target_fps", obs_module_text("VFG.AdaptiveTargetFPS"),
        OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(target, obs_module_text("VFG.AdaptiveTargetFPS.Auto"), 0);
    for (const int fps : {60, 120, 144, 165, 240})
        obs_property_list_add_int(target, std::to_string(fps).c_str(), fps);
    obs_property_set_modified_callback(adaptive, [](obs_properties_t* props, obs_property_t*, obs_data_t* settings) {
        obs_property_set_visible(obs_properties_get(props, "vfg_adaptive_target_fps"),
            obs_data_get_bool(settings, showAdvancedKey) && obs_data_get_bool(settings, "vfg_adaptive_fg"));
        return true;
    });
    auto* abGroupProp = obs_properties_add_group(p, "vfg_grp_ab", obs_module_text("VFG.Group.AB"), OBS_GROUP_NORMAL, abGrp);
    obs_property_set_visible(abGroupProp, false);
    split::add_properties(p);
    auto* splitNotice = obs_properties_add_text(p, "vfg_split_compare_notice",
        obs_module_text("VFG.Status.SplitCompareXeFg"), OBS_TEXT_INFO);
    obs_property_set_enabled(splitNotice, false);
    obs_property_set_visible(splitNotice, false);
    auto* upscale = obs_properties_create();
    auto* proxyNotice = obs_properties_add_text(upscale, "vfg_proxy_scale_notice",
        obs_module_text("VFG.Upscale.ProxyNotice"), OBS_TEXT_INFO);
    obs_property_set_visible(proxyNotice, false);
    auto* compare = obs_properties_add_bool(upscale, "vfg_upscale_compare", obs_module_text("VFG.Upscale.Compare"));
    obs_property_set_long_description(compare, obs_module_text("VFG.Upscale.CompareHint"));
    obs_upscale::add_properties(upscale);
    auto* scaleGroup = obs_properties_add_group(p, "vfg_upscale", obs_module_text("VFG.Group.Upscale"), OBS_GROUP_CHECKABLE, upscale);
    obs_property_set_long_description(scaleGroup, obs_module_text("VFG.Upscale.PostHint"));

    auto* ctrlGrp = obs_properties_create();
    bool running = false;
    if (opaque) {
        auto* tap = static_cast<Tap*>(opaque);
        std::lock_guard lock(tap->command);
        running = tap->controller && tap->controller->alive() && !tap->stopping;
    }
    auto* st = obs_properties_add_text(ctrlGrp, "vfg_status", obs_module_text("VFG.Status.MissingRuntime"), OBS_TEXT_INFO);
    obs_property_set_enabled(st, false);
    auto* runtimeInfo = obs_properties_add_text(ctrlGrp, "vfg_xess_runtime_info",
        obs_module_text("VFG.Status.XeFg.RuntimeMissing"), OBS_TEXT_INFO);
    obs_property_set_enabled(runtimeInfo, false);
    auto* sharedStatus = obs_properties_add_text(ctrlGrp, "vfg_shared_nvof_status",
        obs_module_text("VFG.SharedNvof.Unavailable"), OBS_TEXT_INFO);
    obs_property_set_enabled(sharedStatus, false);
    auto* xefgTelemetry = obs_properties_add_text(ctrlGrp, "vfg_xefg_telemetry",
        obs_module_text("VFG.XeFg.MultiplierStatus"), OBS_TEXT_INFO);
    obs_property_set_enabled(xefgTelemetry, false);
    obs_property_set_visible(xefgTelemetry, false);
    if (running) {
        auto* active = obs_properties_add_text(ctrlGrp, "vfg_active_status",
            obs_module_text("VFG.Status.ActivePreview"), OBS_TEXT_INFO);
        obs_property_set_enabled(active, false);
    }

    obs_properties_add_button2(ctrlGrp, "vfg_start", obs_module_text("VFG.Open"),
        [](obs_properties_t*, obs_property_t*, void* data) { return data && start(*static_cast<Tap*>(data), false); }, opaque);
    obs_properties_add_button2(ctrlGrp, "vfg_off", obs_module_text("VFG.OpenOff"),
        [](obs_properties_t*, obs_property_t*, void* data) { return data && start(*static_cast<Tap*>(data), true); }, opaque);
    obs_properties_add_button2(ctrlGrp, "vfg_stop", obs_module_text("VFG.Close"),
        [](obs_properties_t*, obs_property_t*, void* data) { if (!data) return false; stop(data); return true; }, opaque);
    auto* hideCapture = obs_properties_add_bool(ctrlGrp, "vfg_hide_from_capture", obs_module_text("VFG.HideFromCapture"));
    obs_property_set_long_description(hideCapture, obs_module_text("VFG.Hint.HideFromCapture"));
    auto* hideCanvas = obs_properties_add_bool(ctrlGrp, "vfg_hide_source_canvas", obs_module_text("VFG.HideSourceCanvas"));
    obs_property_set_long_description(hideCanvas, obs_module_text("VFG.Hint.HideSourceCanvas"));
    obs_properties_add_group(p, "vfg_grp_control", obs_module_text("VFG.Group.Control"), OBS_GROUP_NORMAL, ctrlGrp);
    if (opaque) {
        if (auto* cur = obs_source_get_settings(static_cast<Tap*>(opaque)->source)) {
            sync_visibility(p, cur);
            obs_data_release(cur);
        }
    } else {
        for (const auto* key : {flowResolutionKey, fgSmoothKey, dedupModeKey, liveAnchorKey,
                 "vfg_monitor", "vfg_fps_overlay", "vfg_gpu_priority", "vfg_hide_from_capture",
                 "vfg_hide_source_canvas", "vfg_upscale_compare",
                 "split_compare_enabled", "split_compare_position", "split_compare_swap"}) {
            set_visible(p, key, false);
        }
    }
    return p;
}
} // namespace
} // namespace nr::fg::vfg

extern "C" void nr_register_vfg_tap()
{
    using namespace nr::fg::vfg;
    namespace obs_upscale = nr::obs_upscale;
    obs_source_info info{};
    info.id = "susemi_fg_tap";
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
    info.get_name = [](void*) -> const char* { return obs_module_text("VFG.Name"); };
    info.get_defaults = [](obs_data_t* settings) {
        obs_data_set_default_int(settings, quickPresetKey, static_cast<long long>(QuickPreset::Custom));
        obs_data_set_default_bool(settings, showAdvancedKey, false);
        obs_data_set_default_int(settings, "vfg_multiplier", ui::defaults.multiplier);
        obs_data_set_default_int(settings, qualityKey, static_cast<long long>(Quality::Medium));
        obs_data_set_default_bool(settings, perfOptimizedKey, ui::defaults.vfg_perf_optimized);
        obs_data_set_default_int(settings, flowResolutionKey, default_vfg_flow_resolution);
        obs_data_set_default_bool(settings, fgSmoothKey, false);
        obs_data_set_default_bool(settings, subtitleHoldKey, false);
        obs_data_set_default_bool(settings, dynamicHudKey, false);
        obs_data_set_default_bool(settings, fgAntiFlickerKey, false);
        obs_data_set_default_bool(settings, borderGuardKey, false);
        obs_data_set_default_int(settings, backoffMaxSecKey, default_vfg_backoff_max_sec);
        obs_data_set_default_int(settings, dedupModeKey, static_cast<long long>(DedupMode::Auto));
        obs_data_set_default_bool(settings, liveAnchorKey, true);
        obs_data_set_default_string(settings, "vfg_monitor", "");
        obs_data_set_default_int(settings, "vfg_fps_overlay", 1);
        obs_data_set_default_bool(settings, "vfg_low_latency", ui::defaults.low_latency);
        obs_data_set_default_bool(settings, "vfg_gpu_priority", true);
        obs_data_set_default_bool(settings, "vfg_hide_from_capture", false);
        obs_data_set_default_bool(settings, "vfg_hide_source_canvas", false);
        obs_data_set_default_int(settings, "vfg_backend", static_cast<long long>(ui::defaults.backend));
        obs_data_set_default_string(settings, dlssgDllPathKey, "");
        // XeFG opt-ins ship off; no preset, migration or default may enable them.
        obs_data_set_default_bool(settings, xefgMfgUnlockKey, false);
        obs_data_set_default_bool(settings, xefgPacingKey, false);
        obs_data_set_default_bool(settings, "vfg_shared_nvof", ui::defaults.shared_nvof);
        obs_data_set_default_bool(settings, "vfg_hud_lock", false);
        obs_data_set_default_bool(settings, "vfg_gpu_shot_change", false);
        obs_data_set_default_bool(settings, "vfg_pacing_repair", true);
        obs_data_set_default_bool(settings, "vfg_adaptive_fg", false);
        obs_data_set_default_int(settings, "vfg_adaptive_target_fps", 0);
        obs_upscale::defaults(settings);
        nr::split::defaults(settings);
        obs_data_set_default_bool(settings, "vfg_upscale", false);
        obs_data_set_default_bool(settings, "vfg_upscale_compare", false);
    };
    info.create = [](obs_data_t* settings, obs_source_t* source) -> void* {
#ifdef OBS_NR_VFG_QA_ACTION
        obs_data_unset_user_value(settings, qaKey);
#endif
        auto* tap = new (std::nothrow) Tap(source);
        if (tap && settings) {
            tap->upscale = obs_upscale::create(settings, source);
            apply_settings(*tap, settings);
        }
        return tap;
    };
#ifdef OBS_NR_VFG_QA_ACTION
    init_qa_action();
    info.update = qa_update;
    info.load = [](void* data, obs_data_t* settings) {
        obs_data_unset_user_value(settings, qaKey);
        if (data && settings) apply_settings(*static_cast<Tap*>(data), settings);
    };
#else
    info.update = [](void* data, obs_data_t* settings) {
        if (data && settings) apply_settings(*static_cast<Tap*>(data), settings);
    };
    info.load = [](void* data, obs_data_t* settings) {
        if (data && settings) apply_settings(*static_cast<Tap*>(data), settings);
    };
#endif
    info.filter_remove = [](void* data, obs_source_t*) {
        if (!data) return;
        static_cast<Tap*>(data)->detached.store(true);
        stop(data);
    };
    info.destroy = [](void* data) {
        auto* tap = static_cast<Tap*>(data);
        obs_enter_graphics();
        if (tap->controller) disconnect(*tap, "filter_destroyed", true);
        destroy_capture_targets(*tap);
        if (tap->hdrEffect) gs_effect_destroy(tap->hdrEffect);
        tap->hdrEffect = nullptr;
        tap->splitCanvas.clear();
        obs_leave_graphics();
        obs_upscale::destroy(tap->upscale);
        // disconnect() may park IPC textures while the child still has them.
        // Reap the child outside the graphics lock, then collect safe retired
        // resources before OBS can unload the plugin and its graphics modules.
        tap->controller.reset();
        if (tap->retiredGeneration)
            (void)nr::fg::ipc::Producer::generation_retained(tap->retiredGeneration);
        delete tap;
    };
    info.get_width = [](void* data) {
        auto* tap = static_cast<Tap*>(data);
        return tap->upscale ? obs_upscale::dimensions(*tap->upscale).width :
            obs_source_get_base_width(obs_filter_get_target(tap->source));
    };
    info.get_height = [](void* data) {
        auto* tap = static_cast<Tap*>(data);
        return tap->upscale ? obs_upscale::dimensions(*tap->upscale).height :
            obs_source_get_base_height(obs_filter_get_target(tap->source));
    };
    info.video_get_color_space = [](void* data, size_t count, const gs_color_space* preferred) {
        auto* target = obs_filter_get_target(static_cast<Tap*>(data)->source);
        return target ? obs_source_get_color_space(target, count, preferred) : GS_CS_SRGB;
    };
    info.video_render = render;
    info.get_properties = properties;
    obs_register_source(&info);
}
