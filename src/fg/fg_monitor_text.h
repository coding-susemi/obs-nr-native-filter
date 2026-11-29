// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <cstdint>
#include <string>

namespace nr::fg::vfg {
inline std::wstring utf8_to_wide(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n)) return {};
    return out;
}

inline std::string wide_to_utf8(const wchar_t* s)
{
    if (!s || !*s) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n), '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr)) return {};
    out.pop_back();
    return out;
}

// The OBS property sheet and its contract tests share one pure UI policy. The
// backend numbers mirror Backend in fg_vfg_session.h; fg_tap.cpp proves that
// mapping with static_assert so the UI can never silently target another
// backend when the enum moves.
namespace ui {
inline constexpr uint32_t backend_native_vfg = 0;
inline constexpr uint32_t backend_pushflow = 1;
inline constexpr uint32_t backend_anr = 2;
inline constexpr uint32_t backend_xefg = 3;
inline constexpr uint32_t backend_xemfg = 4;
inline constexpr uint32_t multiplier_min = 2;
inline constexpr uint32_t multiplier_max = 4;
// XeFG's unlocked ceiling. session.max_multiplier stays 4; the 6 ceiling lives
// in the policy and the presenter, never in that request constant.
inline constexpr uint32_t multiplier_max_xefg = 6;

struct Defaults {
    uint32_t backend = backend_native_vfg;
    uint32_t multiplier = multiplier_min;
    bool low_latency = true;
    bool xemfg_opt_in = false;
    bool shared_nvof = true;
};
inline constexpr Defaults defaults{};

// The presenter's measured XeFG counts. requested == 0 with configured or
// observed == 0 means "no sample yet"; every value is 1..6.
struct Telemetry {
    uint32_t requested = 0;
    uint32_t configured = 0;
    uint32_t observed = 0;
    // The presenter's raw refusal status (0 = none). Any non-zero value means
    // the session could not run the requested count; the sheet names the
    // failure without interpreting a provider error code.
    uint32_t refusal = 0;
};

struct Selection {
    uint32_t backend = backend_native_vfg;
    uint32_t requested_multiplier = multiplier_min;
    bool xemfg_opt_in = false;
    bool xemfg_path = false;
    bool xess_runtime = false;
    bool low_latency = true;
    bool xefg_unlock = false;
    bool xefg_pacing = false;
    Telemetry xefg_telemetry{};
};

enum class Refusal : uint32_t { none = 0, xemfg_opt_in, xemfg_path };

struct Policy {
    uint32_t multiplier_limit = multiplier_max;
    uint32_t effective_multiplier = multiplier_min;
    bool can_launch = true;
    bool split_compare_enabled = true;
    bool hud_lock_enabled = true;
    bool xemfg_opt_in_visible = false;
    bool xemfg_path_visible = false;
    // Property-sheet gates. Each flag follows the code that actually consumes
    // the value so a control whose consumer never runs on the selected backend
    // is hidden instead of silently doing nothing.
    bool quality_visible = true;        // native_vfg.cpp is the only session.quality reader
    bool low_latency_visible = true;    // Reflex gets a device only for NativeVfg
    bool shared_nvof_visible = false;   // no presenter reads session.sharedNvofEnabled
    bool xess_runtime_visible = false;  // the XeSS runtime row only applies to XeFG/XeMFG
    bool xefg_toggles_visible = false;  // the two opt-in rows only exist for XeFG
    bool xefg_unlock = false;
    bool xefg_pacing = false;
    // The saved request may exceed the offered limit only when the unlock and
    // pacing are both on and the runtime is present; then it is preserved so a
    // refused 6x keeps the request for the next attempt instead of rewriting it.
    bool keep_saved_request = false;
    uint32_t requested_multiplier = multiplier_min;
    uint32_t proven_multiplier = multiplier_max;
    Telemetry xefg_telemetry{};
    Refusal refusal = Refusal::none;
    uint32_t reported_low_latency = 0;
    const char* multiplier_hint_key = "VFG.Hint.Multiplier";
    const char* multiplier_reason_key = nullptr;
    const char* split_reason_key = nullptr;
    const char* hud_lock_reason_key = nullptr;
    const char* low_latency_reason_key = nullptr;
    const char* refusal_key = nullptr;
};

inline uint32_t clamp_multiplier(uint32_t requested, uint32_t limit) noexcept
{
    if (requested < multiplier_min) return requested;
    return requested > limit ? limit : requested;
}

// A run proves a multiplier only up to the count it actually observed. A 2x
// run therefore proves nothing above 2, and a 6x request that observed 2
// leaves the proven limit at 2 even though 6 stays selectable.
inline uint32_t proven_multiplier(const Telemetry& telemetry) noexcept
{
    if (telemetry.requested < multiplier_min || telemetry.observed < multiplier_min)
        return multiplier_min;
    uint32_t proven = telemetry.requested < telemetry.observed ? telemetry.requested : telemetry.observed;
    return proven > multiplier_max_xefg ? multiplier_max_xefg : proven;
}

inline const char* xefg_refusal_key(uint32_t refusal) noexcept
{
    return refusal ? "VFG.Status.XeFg.ExtFailed" : nullptr;
}

inline Policy policy(const Selection& selection) noexcept
{
    Policy result;
    result.xemfg_opt_in_visible = selection.backend == backend_xemfg;
    result.xemfg_path_visible = result.xemfg_opt_in_visible && selection.xemfg_opt_in;
    result.xefg_toggles_visible = selection.backend == backend_xefg;
    result.xefg_unlock = selection.xefg_unlock;
    result.xefg_pacing = selection.xefg_pacing;
    result.xefg_telemetry = selection.xefg_telemetry;
    result.requested_multiplier = selection.requested_multiplier ? selection.requested_multiplier : multiplier_min;
    switch (selection.backend) {
    case backend_xefg: {
        // The official 2x presenter owns a proxy swapchain: no post-compose
        // HUD lock, no split compare, and no UI value can disable XeLL sleep.
        // 2x..6x is offered only while the unlock, the pacing switch and the
        // XeSS runtime are all present; the request is then preserved so a
        // refused count is retried on the next open instead of being rewritten.
        const bool offers_six = selection.xefg_unlock && selection.xefg_pacing && selection.xess_runtime;
        result.multiplier_limit = offers_six ? multiplier_max_xefg : 2;
        result.keep_saved_request = offers_six;
        result.proven_multiplier = proven_multiplier(selection.xefg_telemetry);
        if (!selection.xefg_unlock) {
            result.multiplier_hint_key = "VFG.Hint.MultiplierXeFg";
            if (result.requested_multiplier > 2) result.multiplier_reason_key = "VFG.Status.XeFg.UnlockOff";
        } else if (!selection.xefg_pacing) {
            result.multiplier_hint_key = "VFG.Hint.MultiplierXeFgPacingOff";
            if (result.requested_multiplier > 2) result.multiplier_reason_key = "VFG.Status.XeFg.PacingOff";
        } else if (!selection.xess_runtime) {
            result.multiplier_hint_key = "VFG.Hint.MultiplierXeFgRuntimeMissing";
            if (result.requested_multiplier > 2) result.multiplier_reason_key = "VFG.Status.MultiplierCapped";
        } else {
            result.multiplier_hint_key = "VFG.Hint.MultiplierXeFgUnlocked";
            if (selection.xefg_telemetry.refusal)
                result.multiplier_reason_key = "VFG.Status.XeFg.ExtFailed";
            else if (result.requested_multiplier > result.multiplier_limit)
                result.multiplier_reason_key = "VFG.Status.MultiplierCapped";
        }
        if (selection.xefg_telemetry.requested)
            result.requested_multiplier = selection.xefg_telemetry.requested;
        result.split_compare_enabled = false;
        result.split_reason_key = "VFG.Status.SplitCompareXeFg";
        result.hud_lock_enabled = false;
        result.hud_lock_reason_key = "VFG.Status.HudLockXeFg";
        // XeFgPresenter submits no subframes and owns presentation, so the XeSS
        // runtime itself selects quality. GPU cut detection still has to stay
        // visible: its compare result feeds the XeFG history reset, and the
        // proxy backbuffer goes through record_present_copy, which draws the
        // FPS overlay.
        result.quality_visible = false;
        result.xess_runtime_visible = true;
        break;
    }
    case backend_xemfg:
        if (!selection.xemfg_opt_in) {
            result.refusal = Refusal::xemfg_opt_in;
            result.refusal_key = "VFG.Status.XeMfg.OptInRequired";
        } else if (!selection.xemfg_path) {
            result.refusal = Refusal::xemfg_path;
            result.refusal_key = "VFG.Status.XeMfg.Select";
        }
        // XeMfgBackend takes quality from its own provider and uses no Reflex.
        result.quality_visible = false;
        result.low_latency_visible = false;
        result.xess_runtime_visible = true;
        break;
    case backend_pushflow:
    case backend_anr:
        // Both providers ignore session.quality, and ReflexContext is built
        // with a null device for every backend except NativeVfg.
        result.quality_visible = false;
        result.low_latency_visible = false;
        break;
    case backend_native_vfg:
        break;
    default:
        break;
    }
    result.effective_multiplier = clamp_multiplier(selection.requested_multiplier, result.multiplier_limit);
    result.can_launch = result.refusal == Refusal::none;
    if (selection.backend != backend_xefg)
        result.proven_multiplier = result.multiplier_limit;
    if (selection.backend == backend_xefg) {
        if (result.effective_multiplier > 1) {
            // XeFgPresenter calls xellSetSleepMode(1) and enables latency
            // reduction for every UI value, so the status must never imply the
            // toggle can turn it off. A refused/1x session reports 0 below.
            result.low_latency_reason_key = "VFG.Status.LowLatencyForced";
            if (selection.xess_runtime) result.reported_low_latency = 1;
        }
    } else if (result.can_launch && result.effective_multiplier > 1 && selection.low_latency &&
        result.low_latency_visible) {
        result.reported_low_latency = 1;
    }
    return result;
}

inline const char* backend_key(uint32_t backend) noexcept
{
    switch (backend) {
    case backend_pushflow: return "VFG.Backend.PushFlow";
    case backend_anr: return "VFG.Backend.ANR";
    case backend_xefg: return "VFG.Backend.XeFg";
    case backend_xemfg: return "VFG.Backend.XeMfg";
    case backend_native_vfg:
    default: return "VFG.Backend.Native";
    }
}

inline const char* status_state_key(bool preview_open, bool refused) noexcept
{
    if (refused) return "VFG.Status.Refused";
    return preview_open ? "VFG.Status.PreviewOpen" : "VFG.Status.NextOpen";
}

enum class SharedNvofState : uint32_t {
    unavailable = 0,
    shared_from_nr,
    local_fallback,
    nr_owned_waiting,
};

struct SharedNvofInput {
    bool launched = false;
    bool shared_enabled = true;
    bool nr_present = false;
    bool nr_enabled = false;
    uint64_t frames = 0;
    uint64_t hits = 0;
};

inline SharedNvofState shared_nvof_state(const SharedNvofInput& input) noexcept
{
    if (!input.launched) return SharedNvofState::unavailable;
    if (!input.shared_enabled) return SharedNvofState::local_fallback;
    if (input.nr_present && input.nr_enabled)
        return input.frames && input.hits ? SharedNvofState::shared_from_nr : SharedNvofState::nr_owned_waiting;
    return SharedNvofState::local_fallback;
}

inline const char* shared_nvof_key(SharedNvofState state) noexcept
{
    switch (state) {
    case SharedNvofState::shared_from_nr: return "VFG.SharedNvof.FromNr";
    case SharedNvofState::local_fallback: return "VFG.SharedNvof.LocalFallback";
    case SharedNvofState::nr_owned_waiting: return "VFG.SharedNvof.Pending";
    case SharedNvofState::unavailable:
    default: return "VFG.SharedNvof.Unavailable";
    }
}

// The exact text the property sheet renders, shared with the contract tests.
// A NULL property param used to force the unavailable default; this function
// starts from the observed input instead.
template <class TextLookup>
inline std::string shared_nvof_status_text(const SharedNvofInput& input, TextLookup&& text)
{
    const auto state = shared_nvof_state(input);
    std::string line = text(shared_nvof_key(state));
    if (state == SharedNvofState::shared_from_nr || state == SharedNvofState::nr_owned_waiting) {
        line += " (";
        line += std::to_string(input.hits);
        line += "/";
        line += std::to_string(input.frames);
        line += ")";
    }
    if (!input.shared_enabled) {
        line += " | ";
        line += text("VFG.SharedNvof.Off");
    }
    return line;
}

// The sheet never turns a provider report into a display verdict. These are the
// three measured counts, with 0 rendered as "no sample"; only C8 display
// evidence may claim a verified presentation.
template <class TextLookup>
inline std::string multiplier_count_text(uint32_t value, const char* label, TextLookup&& text)
{
    std::string out = text(label);
    out += ' ';
    if (value) {
        out += std::to_string(value);
        out += 'x';
    } else {
        out += text("VFG.Status.NoSample");
    }
    return out;
}

template <class TextLookup>
inline std::string multiplier_telemetry_text(const Telemetry& telemetry, TextLookup&& text)
{
    std::string out = multiplier_count_text(telemetry.requested, "VFG.Status.Requested", text);
    out += " | ";
    out += multiplier_count_text(telemetry.configured, "VFG.Status.Configured", text);
    out += " | ";
    out += multiplier_count_text(telemetry.observed, "VFG.Status.ProviderReported", text);
    if (const char* reason = xefg_refusal_key(telemetry.refusal)) {
        out += " | ";
        out += text(reason);
    }
    return out;
}
} // namespace ui
} // namespace nr::fg::vfg
