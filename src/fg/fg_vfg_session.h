// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_ipc.h"
#include <cstdio>

namespace nr::fg::vfg {
inline constexpr uint32_t max_multiplier = 4;
inline constexpr uint32_t session_version = 6;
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
enum class Backend : uint32_t { NativeVfg = 0, XeFg = 3, RifeTrt = 5 };
inline constexpr bool is_valid_backend(Backend backend) noexcept
{
    switch (backend) {
    case Backend::NativeVfg:
    case Backend::XeFg:
    case Backend::RifeTrt:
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
    }
    return "invalid";
}
// ABI kept byte-for-byte: the presenter and the controller both read this word.
enum class ExitReason : LONG { None = 0, UserClosed = 1, Fault = 2, Watchdog = 3 };
enum class Quality : uint32_t { Low = 0, Medium = 1, High = 2 };
inline constexpr Quality decode_quality(long long mode) noexcept
{
    return mode == 0 ? Quality::Low : mode == 2 ? Quality::High : Quality::Medium;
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
    wchar_t reservedRuntimeDir[520]{}, reservedAnrDllPath[520]{}, xessRuntimeDir[520]{}, reservedProviderPath[520]{};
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
    uint32_t prioritySplitMode{};         // 0..3 expectation matrix mode
};
inline bool reserved_session_words_zero(const Session& s) noexcept
{
    return s.reservedTier == 0 && s.reservedAnrOptIn == 0 && s.reservedMarkerToken == 0 &&
        s.reservedXeMfgOptIn == 0 && s.reservedPushflowActive == 0 &&
        s.reservedRuntimeDir[0] == L'\0' && s.reservedAnrDllPath[0] == L'\0' &&
        s.reservedProviderPath[0] == L'\0';
}
inline bool validate_session_header(const Session& s) noexcept
{
    if (s.sessionVersion != session_version || s.sessionBytes != sizeof(Session) ||
        !is_valid_backend(s.backend) || !reserved_session_words_zero(s) ||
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
        s.prioritySplitMode > 3 ||
        !wmemchr(s.xessRuntimeDir, L'\0', ARRAYSIZE(s.xessRuntimeDir))) return false;
    // A multiplier-1 recovery header is always legal: run_fallback clears the
    // XeFG runtime path when it degrades to the original frame.
    if (s.multiplier == 1) return true;
    switch (s.backend) {
    case Backend::NativeVfg:
    case Backend::RifeTrt:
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
