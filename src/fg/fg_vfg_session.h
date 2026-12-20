// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_ipc.h"
#include <cstdio>

namespace nr::fg::vfg {
inline constexpr uint32_t max_multiplier = 4;
inline constexpr uint32_t session_version = 8;
inline constexpr uint32_t vfg_quality_count = 6;
inline constexpr uint32_t default_vfg_flow_resolution = 540;
inline constexpr uint32_t default_vfg_backoff_max_sec = 60;
inline constexpr uint32_t amd_vendor_id = 0x1002u;
inline constexpr uint32_t teardown_budget_ms = 25000;
inline constexpr uint32_t xefg_stability_mask_bits = 0x7;
inline constexpr uint32_t xefg_mask_mfg_unlock = 1u << 0;
inline constexpr uint32_t xefg_mask_extra_pacing = 1u << 1; // bit 2 stays reserved
enum class DedupMode : uint32_t { OffExact = 0, Auto = 1, Adaptive60To30 = 5, Fixed60To30 = 6 };
inline constexpr bool is_valid_dedup_mode(uint32_t mode) noexcept
{
    switch (static_cast<DedupMode>(mode)) {
    case DedupMode::OffExact:
    case DedupMode::Auto:
    case DedupMode::Adaptive60To30:
    case DedupMode::Fixed60To30:
        return true;
    }
    return false;
}
inline constexpr bool is_valid_live_anchor(uint32_t anchor) noexcept
{
    return anchor <= 1;
}
// Only the two shipping backends are addressable. NativeVfg keeps its persisted
// value 0 and XeFg keeps 3 so an existing PS5 MFG scene (vfg_backend=3) keeps
// reading as XeFG. The retired PushFlow (1), ANR (2) and XeMFG (4) values never
// reach this header: the OBS settings boundary normalizes them to NativeVfg.
enum class Backend : uint32_t { NativeVfg = 0, XeFg = 3, RifeTrt = 5, DlssG = 6 };
enum class DlssgState : uint32_t { Inactive = 0, Active = 1, FallbackCuda = 2, FallbackDml = 3, Fallback1x = 4 };
inline constexpr bool is_valid_backend(Backend backend) noexcept
{
    switch (backend) {
    case Backend::NativeVfg:
    case Backend::XeFg:
    case Backend::RifeTrt:
    case Backend::DlssG:
        return true;
    }
    return false;
}
inline constexpr bool is_valid_switch(uint32_t on) noexcept
{
    return on <= 1;
}
// The opt-in bits are XeFG-only state. Every other backend gets zero so a
// stale saved switch can never leak into a session that cannot honour it.
inline constexpr uint32_t xefg_stability_mask_for(Backend backend, uint32_t mask) noexcept
{
    return backend == Backend::XeFg ? mask : 0u;
}
inline constexpr const char* backend_name(Backend backend) noexcept
{
    switch (backend) {
    case Backend::NativeVfg: return "nvidia-vfg-native";
    case Backend::XeFg: return "xefg";
    case Backend::RifeTrt: return "rife-trt";
    case Backend::DlssG: return "nvidia-dlssg";
    }
    return "invalid";
}
// ABI kept byte-for-byte: the presenter and the controller both read this word.
enum class ExitReason : LONG { None = 0, UserClosed = 1, Fault = 2, Watchdog = 3 };
// VFG quality tiers (Veyra 2.2.5): 0..2 run one model per subframe; 3..5 are
// mixed tiers used at 3x+ (primary on middle subframe, secondary on outer).
enum class Quality : uint32_t {
    Low = 0,
    Medium = 1,
    High = 2,
    MixedHighMed = 3,
    MixedHighLow = 4,
    MixedMedLow = 5,
};
inline constexpr bool is_valid_quality(uint32_t mode) noexcept
{
    return mode < vfg_quality_count;
}
inline constexpr bool is_mixed_quality(Quality quality) noexcept
{
    const auto v = static_cast<uint32_t>(quality);
    return v >= 3 && v < vfg_quality_count;
}
// AMD DirectML VFG ships Medium and High ONNX builders only; Low (0) and
// mixed tiers using Low (4, 5) require CUDA NvVFX and are blocked on AMD.
inline constexpr bool is_amd_supported_quality(Quality quality) noexcept
{
    return quality == Quality::Medium || quality == Quality::High || quality == Quality::MixedHighMed;
}
inline constexpr Quality primary_single_quality(Quality quality) noexcept
{
    switch (quality) {
    case Quality::Low: return Quality::Low;
    case Quality::Medium:
    case Quality::MixedMedLow: return Quality::Medium;
    case Quality::High:
    case Quality::MixedHighMed:
    case Quality::MixedHighLow: return Quality::High;
    }
    return Quality::Medium;
}
inline constexpr Quality decode_quality(long long mode) noexcept
{
    return (mode >= 0 && mode < static_cast<long long>(vfg_quality_count))
        ? static_cast<Quality>(mode) : Quality::Medium;
}
inline constexpr bool is_valid_vfg_flow_resolution(uint32_t resolution) noexcept
{
    switch (resolution) {
    case 0:
    case 384:
    case 416:
    case 448:
    case 480:
    case 540:
    case 720:
    case 864:
    case 1080:
        return true;
    default:
        return false;
    }
}
inline constexpr bool is_valid_vfg_backoff_max_sec(uint32_t sec) noexcept
{
    return sec == 0 || (sec >= 32 && sec <= 300);
}
inline constexpr bool is_valid_shape_format(uint32_t format) noexcept
{
    switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}
inline constexpr bool is_valid_shape_color_space(uint32_t colorSpace) noexcept
{
    switch (static_cast<DXGI_COLOR_SPACE_TYPE>(colorSpace)) {
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        return true;
    default:
        return false;
    }
}

// Fixed shared-memory layout between the plugin and obs-nr-fg-presenter. Fields
// that belonged to the retired PushFlow/ANR/XeMFG backends stay in place, renamed
// reserved*, so the byte offsets of every live field are unchanged. The reserved
// words must be zero and validate_session_header enforces that on both the
// producer setup and the mapped header.
struct Session {
    uint32_t sessionVersion = session_version;
    uint32_t sessionBytes = sizeof(Session);
    Backend backend{};
    uint32_t reservedTier{};                 // was PushFlowTier
    uint32_t gpuShotChange{}, reservedAnrOptIn{};
    uint64_t launchEpoch = 1; // A recovery child must not replay first-launch fixtures.
    uint64_t reservedMarkerToken{}; // was the PushFlow starting-marker token
    wchar_t reservedRuntimeDir[520]{}, dlssgDllPath[520]{}, xessRuntimeDir[520]{};
    wchar_t dmlRuntimeDir[260]{};
    uint32_t vfgPerfOptimized{1};
    uint32_t vfgFlowResolution{default_vfg_flow_resolution};
    uint32_t fgSmooth{};
    uint32_t subtitleHold{};
    uint32_t dynamicHud{};
    uint32_t fgAntiFlicker{};
    uint32_t borderGuard{};
    uint32_t vfgBackoffMaxSec{default_vfg_backoff_max_sec};
    uint32_t shapeFormat{};     // DXGI_FORMAT stamped by Controller::offer()
    uint32_t shapeColorSpace{}; // DXGI_COLOR_SPACE_TYPE stamped by Controller::offer()
    alignas(4) volatile LONG dlssgState{};
    alignas(4) volatile LONG dlssgMaxMultiplier{};
    uint32_t reservedProviderTail[118]{};
    alignas(4) volatile LONG reservedXeMfgOptIn{}, xefgStabilityMask{}, sharedNvofEnabled{};
    alignas(4) volatile LONG hudLock{}, pacingRepair{}, adaptiveFg{}, adaptiveTargetFps{}, exitReason{};
    alignas(4) volatile LONG forceTerminated{}, watchdogInitializing{}, reservedPushflowActive{}, drainFailed{}, logWriteInFlight{};
    alignas(8) volatile LONG64 watchdogElapsedMs{};
    alignas(8) volatile LONG64 state; // 0 initializing, 1 offered, 2 drain for resize, 3 drained, -1 stop
    uint64_t generation;
    uint32_t width, height;
    uint32_t multiplier; // 1 = original preview, 2..6 = VFG interpolated preview
    uint32_t quality;    // NVIDIA VFG Mode (Quality)
    LUID adapter;
    wchar_t mapping[112];
    wchar_t monitorId[128]; // Empty = auto display selection
    alignas(4) volatile LONG fpsOverlay;  // 0 = off, 1 = top-left, 2 = top-right
    alignas(4) volatile LONG lowLatency;  // 0 = off, 1 = NVIDIA Reflex on
    alignas(4) volatile LONG gpuPriority; // 0 = normal, 1 = high
    alignas(4) volatile LONG hideFromCapture; // 0 = capturable (WDA_NONE), 1 = hidden (WDA_EXCLUDEFROMCAPTURE = 0x11)
    uint32_t splitCompare; // Fixed for the lifetime of each offered generation.
    alignas(4) volatile LONG dedupMode{0}; // DedupMode: 0 = off/exact, 1 = auto, 5 = 60->30 adaptive, 6 = 60->30 fixed
    alignas(4) volatile LONG liveAnchor{0}; // 0 = off, 1 = live clock phase-lock
    uint64_t transportIntervalNs{0}; // OBS video tick in ns; 0 = presenter default pacing
    // XeFG telemetry: every count is 0 until sampled (0 = no sample yet). The
    // presenter publishes requested/configured/observed/refusal and consumes the
    // controller's live request; no other backend may set these.
    alignas(4) volatile LONG xefgRequested{}, xefgConfigured{}, xefgObserved{};
    alignas(4) volatile LONG xefgRequestMultiplier{}, xefgRefusalCode{};
    // Session v6 additions (v0.3.8 nextgen).
    uint32_t pacingMode{};                // 0 = auto, 1 = vsync/grid, 2 = tearing
    uint32_t rifeFlowMode{};              // 0 = auto, 1 = full, 2 = half
    uint32_t rifePrecision{};             // 0 = fp16, 1 = fp8
    uint32_t xefgSceneThresholdMilli{700}; // 500..900 (0.5..0.9)
    uint32_t xefgUiMode{};                // 0 = none, 1 = auto/backbuffer, 2 = hud_extract, 3 = force
    uint32_t smoothMotionDrs{};           // 0 = off, 1 = opt-in DRS probe
    uint32_t cudaGraphEnabled{};          // 0 = off, 1 = CUDA Graph SetParams
    uint32_t prioritySplitMode{};         // 0..3 expectation matrix mode, 4 = Veyra Realtime(5) + High queue/stream
};
static_assert(static_cast<uint32_t>(Backend::NativeVfg) == 0);
static_assert(static_cast<uint32_t>(Backend::XeFg) == 3);
static_assert(static_cast<uint32_t>(Backend::RifeTrt) == 5);
static_assert(static_cast<uint32_t>(Backend::DlssG) == 6);
static_assert(offsetof(Session, dlssgDllPath) == 1080);
static_assert(offsetof(Session, xessRuntimeDir) == 2120);
static_assert(offsetof(Session, dmlRuntimeDir) == 3160);
static_assert(offsetof(Session, vfgPerfOptimized) == 3680);
static_assert(offsetof(Session, shapeFormat) == 3712);
static_assert(offsetof(Session, shapeColorSpace) == 3716);
static_assert(offsetof(Session, dlssgState) == 3720);
static_assert(offsetof(Session, dlssgMaxMultiplier) == 3724);
static_assert(offsetof(Session, reservedProviderTail) == 3728);
static_assert(offsetof(Session, xefgStabilityMask) == 4204);
static_assert(offsetof(Session, xefgRefusalCode) == 4840);
static_assert(offsetof(Session, pacingMode) == 4844);
static_assert(sizeof(Session) == 4880);

inline bool sdr_rgba8(const Session& s) noexcept
{
    return (!s.shapeFormat || s.shapeFormat == DXGI_FORMAT_R8G8B8A8_UNORM) &&
        s.shapeColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

inline bool hdr_dml_candidate(const Session& s) noexcept
{
    const bool pq = s.shapeFormat == DXGI_FORMAT_R10G10B10A2_UNORM &&
        s.shapeColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const bool linear = s.shapeFormat == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        s.shapeColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    return (pq || linear) && (s.backend == Backend::NativeVfg || s.backend == Backend::DlssG) &&
        s.dmlRuntimeDir[0] && is_amd_supported_quality(decode_quality(s.quality));
}

inline bool hdr_dlssg_candidate(const Session& s) noexcept
{
    const bool pq = s.shapeFormat == DXGI_FORMAT_R10G10B10A2_UNORM &&
        s.shapeColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const bool linear = s.shapeFormat == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        s.shapeColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    return (pq || linear) && s.backend == Backend::DlssG && s.dlssgDllPath[0] != L'\0';
}

inline bool reserved_session_words_zero(const Session& s) noexcept
{
    if (s.reservedTier != 0 || s.reservedAnrOptIn != 0 || s.reservedMarkerToken != 0 ||
        s.reservedXeMfgOptIn != 0 || s.reservedPushflowActive != 0 ||
        s.reservedRuntimeDir[0] != L'\0')
        return false;
    if (s.backend != Backend::DlssG && s.dlssgDllPath[0] != L'\0')
        return false;
    for (const uint32_t word : s.reservedProviderTail) {
        if (word != 0) return false;
    }
    return true;
}
inline bool validate_session_header(const Session& s) noexcept
{
    if (s.sessionVersion != session_version || s.sessionBytes != sizeof(Session) ||
        !is_valid_backend(s.backend) || !reserved_session_words_zero(s) ||
        !is_valid_quality(s.quality) ||
        !is_valid_switch(s.vfgPerfOptimized) ||
        !is_valid_vfg_flow_resolution(s.vfgFlowResolution) ||
        !is_valid_switch(s.fgSmooth) ||
        !is_valid_switch(s.subtitleHold) ||
        !is_valid_switch(s.dynamicHud) ||
        !is_valid_switch(s.fgAntiFlicker) ||
        !is_valid_switch(s.borderGuard) ||
        !is_valid_vfg_backoff_max_sec(s.vfgBackoffMaxSec) ||
        !is_valid_shape_format(s.shapeFormat) ||
        !is_valid_shape_color_space(s.shapeColorSpace) ||
        static_cast<uint32_t>(s.dlssgState) > static_cast<uint32_t>(DlssgState::Fallback1x) ||
        static_cast<uint32_t>(s.dlssgMaxMultiplier) > max_multiplier ||
        !is_valid_dedup_mode(static_cast<uint32_t>(s.dedupMode)) ||
        !is_valid_live_anchor(static_cast<uint32_t>(s.liveAnchor)) ||
        !is_valid_switch(static_cast<uint32_t>(s.sharedNvofEnabled)) ||
        (static_cast<uint32_t>(s.xefgStabilityMask) & ~xefg_stability_mask_bits) ||
        static_cast<uint32_t>(s.xefgRequested) > 6 ||
        static_cast<uint32_t>(s.xefgConfigured) > 6 ||
        static_cast<uint32_t>(s.xefgObserved) > 6 ||
        static_cast<uint32_t>(s.xefgRequestMultiplier) > 6 ||
        s.pacingMode > 2 || s.rifeFlowMode > 2 || s.rifePrecision > 1 ||
        (s.xefgSceneThresholdMilli != 0 &&
            (s.xefgSceneThresholdMilli < 100 || s.xefgSceneThresholdMilli > 1000)) ||
        s.xefgUiMode > 3 || s.smoothMotionDrs > 1 || s.cudaGraphEnabled > 1 ||
        s.prioritySplitMode > 4 ||
        !wmemchr(s.dlssgDllPath, L'\0', ARRAYSIZE(s.dlssgDllPath)) ||
        !wmemchr(s.xessRuntimeDir, L'\0', ARRAYSIZE(s.xessRuntimeDir)) ||
        !wmemchr(s.dmlRuntimeDir, L'\0', ARRAYSIZE(s.dmlRuntimeDir))) return false;
    if (s.multiplier == 1) return true;
    switch (s.backend) {
    case Backend::NativeVfg:
    case Backend::RifeTrt:
    case Backend::DlssG:
        return true;
    case Backend::XeFg:
        return s.xessRuntimeDir[0] != L'\0';
    }
    return false;
}
inline ExitReason read_exit_reason(Session& s) noexcept
{
    return static_cast<ExitReason>(InterlockedCompareExchange(&s.exitReason, 0, 0));
}
inline void stamp_exit_reason(Session& s, ExitReason reason) noexcept
{
    InterlockedCompareExchange(&s.exitReason, static_cast<LONG>(reason), 0);
}
inline constexpr DWORD display_affinity(LONG hideFromCapture) noexcept
{
    return hideFromCapture ? 0x11u : 0x0u;
}
inline constexpr bool should_hide_source_canvas(bool hideSourceCanvas, bool vfgActive) noexcept
{
    return hideSourceCanvas && vfgActive;
}
inline uint64_t clock_ns() noexcept
{
    LARGE_INTEGER tick{}, rate{};
    QueryPerformanceCounter(&tick);
    QueryPerformanceFrequency(&rate);
    const auto t = static_cast<uint64_t>(tick.QuadPart), f = static_cast<uint64_t>(rate.QuadPart);
    return t / f * 1000000000ULL + t % f * 1000000000ULL / f;
}
} // namespace nr::fg::vfg
