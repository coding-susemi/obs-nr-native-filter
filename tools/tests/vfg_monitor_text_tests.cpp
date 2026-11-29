// SPDX-License-Identifier: GPL-3.0-only
#include "fg_monitor_text.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>

namespace {
using nr::fg::vfg::ui::SharedNvofState;

bool contains(std::string_view text, std::string_view needle)
{
    return text.find(needle) != std::string_view::npos;
}

std::string unquote(std::string value)
{
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        return value.substr(1, value.size() - 2);
    return value;
}

std::map<std::string, std::string> read_locale(const std::filesystem::path& path)
{
    std::map<std::string, std::string> out;
    std::ifstream file(path);
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto key = line.substr(0, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        out[key] = unquote(line.substr(eq + 1));
    }
    return out;
}

std::filesystem::path locale_directory()
{
    std::error_code ec;
    auto dir = std::filesystem::current_path(ec);
    for (int depth = 0; !ec && depth < 6; ++depth) {
        if (std::filesystem::exists(dir / "data" / "locale" / "en-US.ini", ec))
            return dir / "data" / "locale";
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    return {};
}

int fail(const char* reason)
{
    std::fprintf(stderr, "FAIL vfg_monitor_text: %s\n", reason);
    return 1;
}
} // namespace

int main(int argc, char** argv)
{
    using nr::fg::vfg::utf8_to_wide;
    using nr::fg::vfg::wide_to_utf8;
    const std::wstring ids[]{
        LR"(\\?\DISPLAY#ACR1234#5&123456&0&UID1234#{abcdef})",
        L"\\\\.\\DISPLAY2",
        L"monitor-\uD55C\uAD6D",
    };
    for (const auto& id : ids) {
        const auto encoded = wide_to_utf8(id.c_str());
        if (encoded.empty() || encoded.find('\0') != std::string::npos || utf8_to_wide(encoded) != id)
            return fail("monitor ID round trip");
    }
    if (!wide_to_utf8(L"").empty() || !utf8_to_wide("").empty())
        return fail("auto selection must remain empty");

    using namespace nr::fg::vfg::ui;
    if (defaults.backend != backend_native_vfg || defaults.multiplier != 2 || !defaults.low_latency ||
        defaults.xemfg_opt_in || !defaults.shared_nvof)
        return fail("UI defaults");

    const auto xefg = policy(Selection{backend_xefg, 4, false, false, true, false});
    if (xefg.multiplier_limit != 2 || xefg.effective_multiplier != 2 || !xefg.can_launch ||
        xefg.split_compare_enabled || xefg.hud_lock_enabled || !xefg.split_reason_key ||
        !xefg.hud_lock_reason_key || !xefg.multiplier_reason_key || !xefg.low_latency_reason_key ||
        xefg.reported_low_latency != 1)
        return fail("XeFG 2x clamp, split/HUD gating, or forced low latency");
    const auto xefg1x = policy(Selection{backend_xefg, 1, false, false, true, true});
    if (xefg1x.effective_multiplier != 1 || xefg1x.reported_low_latency != 0)
        return fail("XeFG 1x must not report low_latency=1");
    const auto xefgMissing = policy(Selection{backend_xefg, 2, false, false, false, true});
    if (xefgMissing.reported_low_latency != 0 || !xefgMissing.low_latency_reason_key)
        return fail("XeFG without the runtime reports no running low latency");
    const auto xemfgOptOut = policy(Selection{backend_xemfg, 4, false, false, true, true});
    if (xemfgOptOut.can_launch || xemfgOptOut.refusal != Refusal::xemfg_opt_in || !xemfgOptOut.refusal_key ||
        xemfgOptOut.reported_low_latency != 0)
        return fail("XeMFG opt-in refusal");
    const auto xemfgPath = policy(Selection{backend_xemfg, 4, true, false, true, true});
    if (xemfgPath.can_launch || xemfgPath.refusal != Refusal::xemfg_path || !xemfgPath.refusal_key)
        return fail("XeMFG DLL path refusal");
    const auto xemfgReady = policy(Selection{backend_xemfg, 4, true, true, true, true});
    if (!xemfgReady.can_launch || xemfgReady.effective_multiplier != 4 || !xemfgReady.split_compare_enabled ||
        !xemfgReady.hud_lock_enabled || xemfgReady.reported_low_latency != 0)
        return fail("XeMFG 4x keeps split compare and HUD lock but reports no Reflex");

    // The 2x..6x list is a capability claim: both switches and the runtime must
    // be present, a 2x sample proves nothing above 2, and a refused 6x keeps
    // its request while the sheet reports what actually ran.
    const auto xefgUnlockOff = policy(Selection{backend_xefg, 6, false, false, true, true, false, false});
    if (xefgUnlockOff.multiplier_limit != 2 || xefgUnlockOff.effective_multiplier != 2 ||
        xefgUnlockOff.keep_saved_request || !xefgUnlockOff.multiplier_reason_key ||
        std::string_view(xefgUnlockOff.multiplier_reason_key) != "VFG.Status.XeFg.UnlockOff" ||
        std::string_view(xefgUnlockOff.multiplier_hint_key) != "VFG.Hint.MultiplierXeFg")
        return fail("unlock off must offer 2x only and name the unlock");
    const auto xefgUnlocked = policy(Selection{backend_xefg, 6, false, false, true, true, true, true});
    if (xefgUnlocked.multiplier_limit != 6 || xefgUnlocked.effective_multiplier != 6 ||
        xefgUnlocked.multiplier_reason_key || !xefgUnlocked.keep_saved_request ||
        xefgUnlocked.proven_multiplier != 2 ||
        std::string_view(xefgUnlocked.multiplier_hint_key) != "VFG.Hint.MultiplierXeFgUnlocked")
        return fail("both switches plus the runtime must offer 2x..6x without claiming proof");
    const auto xefgPacingOff = policy(Selection{backend_xefg, 6, false, false, true, true, true, false});
    if (xefgPacingOff.multiplier_limit != 2 || xefgPacingOff.keep_saved_request ||
        std::string_view(xefgPacingOff.multiplier_reason_key ? xefgPacingOff.multiplier_reason_key : "") !=
            "VFG.Status.XeFg.PacingOff")
        return fail("unlock on + pacing off must offer 2x and name the pacing reason");
    const auto xefgNoRuntime = policy(Selection{backend_xefg, 6, false, false, false, true, true, true});
    if (xefgNoRuntime.multiplier_limit != 2 || xefgNoRuntime.keep_saved_request)
        return fail("the unlock cannot offer 6x without the XeSS runtime");
    const auto xefgNonXefg = policy(Selection{backend_native_vfg, 4, false, false, true, true, true, true});
    if (xefgNonXefg.multiplier_limit != 4 || xefgNonXefg.effective_multiplier != 4 ||
        xefgNonXefg.xefg_toggles_visible || xefgNonXefg.proven_multiplier != 4)
        return fail("XeFG switches must not change another backend");
    const auto proven4 = policy(Selection{backend_xefg, 4, false, false, true, true, true, true, Telemetry{4, 4, 4, 0}});
    if (proven4.multiplier_limit != 6 || proven4.proven_multiplier != 4 || proven4.effective_multiplier != 4)
        return fail("a 4x run leaves 6x offered but unproven");
    const auto proven2 = policy(Selection{backend_xefg, 2, false, false, true, true, true, true, Telemetry{2, 2, 2, 0}});
    if (proven2.proven_multiplier != 2)
        return fail("a 2x run proves nothing above 2");
    const auto failed6 = policy(Selection{backend_xefg, 6, false, false, true, true, true, true,
        Telemetry{6, 2, 2, 1}});
    if (failed6.multiplier_limit != 6 || failed6.proven_multiplier != 2 || failed6.requested_multiplier != 6 ||
        !failed6.keep_saved_request ||
        std::string_view(failed6.multiplier_reason_key ? failed6.multiplier_reason_key : "") !=
            "VFG.Status.XeFg.ExtFailed")
        return fail("a refused 6x keeps requested=6 and proves only 2");

    if (shared_nvof_state({false, true, true, true, 1, 1}) != SharedNvofState::unavailable ||
        shared_nvof_state({true, false, true, true, 1, 1}) != SharedNvofState::local_fallback ||
        shared_nvof_state({true, true, false, false, 1, 1}) != SharedNvofState::local_fallback ||
        shared_nvof_state({true, true, true, true, 4, 4}) != SharedNvofState::shared_from_nr ||
        shared_nvof_state({true, true, true, true, 4, 0}) != SharedNvofState::nr_owned_waiting)
        return fail("Shared NVOF state table");

    const auto locale = argc > 1 ? std::filesystem::path(argv[1]) : locale_directory();
    if (locale.empty()) return fail("locale directory not found");
    const auto en = read_locale(locale / "en-US.ini");
    const auto ko = read_locale(locale / "ko-KR.ini");
    if (en.empty() || en.size() != ko.size()) return fail("en-US/ko-KR key count parity");
    for (const auto& [key, value] : en) {
        if (!ko.contains(key) || value.empty() || ko.at(key).empty())
            return fail(key.c_str());
    }
    for (const auto& [key, value] : ko) {
        if (!en.contains(key) || value.empty())
            return fail(key.c_str());
    }
    for (const char* key : {"VFG.Backend.XeFg", "VFG.Backend.XeMfg", "VFG.XeMfg.OptIn", "VFG.XeMfg.DllPath",
             "VFG.XeMfg.Warning", "VFG.SharedNvof", "VFG.SharedNvof.Status", "VFG.SharedNvof.FromNr",
             "VFG.SharedNvof.LocalFallback", "VFG.SharedNvof.Unavailable", "VFG.SharedNvof.Pending",
             "VFG.XessRuntimeInfo", "VFG.Status.XeFg.Ready", "VFG.Status.XeFg.RuntimeMissing",
             "VFG.Status.XeMfg.OptInRequired", "VFG.Status.XeMfg.Select", "VFG.Status.XeMfg.Missing",
             "VFG.Status.XeMfg.InvalidPath",
             "VFG.Status.XeMfg.Ready", "VFG.Status.SplitCompareXeFg", "VFG.Status.HudLockXeFg",
             "VFG.Status.MultiplierCapped", "VFG.Status.LowLatencyForced", "VFG.Status.NextOpen",
             "VFG.Status.PreviewOpen", "VFG.Status.Refused", "VFG.Status.Requested", "VFG.Status.FallbackNote",
             "VFG.Status.NoPresenterAbove1x", "VFG.Hint.MultiplierXeFg", "VFG.Hint.LowLatencyXeFg",
             "VFG.Status.XeFg.UnlockOff", "VFG.Status.XeFg.PacingOff", "VFG.Status.XeFg.ExtFailed",
             "VFG.Hint.MultiplierXeFgUnlocked", "VFG.Hint.MultiplierXeFgPacingOff",
             "VFG.Hint.MultiplierXeFgRuntimeMissing", "VFG.Status.Configured", "VFG.Status.ProviderReported",
             "VFG.Status.NoSample", "VFG.Multiplier.Unproven", "VFG.XeFg.Unlock", "VFG.Hint.XeFg.Unlock",
             "VFG.XeFg.Pacing", "VFG.Hint.XeFg.Pacing", "VFG.XeFg.MultiplierStatus"}) {
        if (!en.contains(key) || !ko.contains(key)) return fail(key);
    }
    // The XeFG backend label is reviewed prose; only its presence is a contract.
    if (en.at("VFG.Backend.XeMfg") != "XeMFG (3x/4x Opt-in)" ||
        en.at("VFG.SharedNvof.FromNr") != "Shared from NR (OFA 0 local)" ||
        en.at("VFG.SharedNvof.LocalFallback") != "Local NVOF fallback" ||
        !contains(en.at("VFG.SharedNvof.Unavailable"), "Unavailable") ||
        !contains(en.at("VFG.Status.LowLatencyForced"), "forced"))
        return fail("exact English status strings");
    const auto locale_text = [&](const char* key) { return en.at(key); };
    const auto korean_text = [&](const char* key) { return ko.at(key); };
    // The labels come from the locale keys and the counts are machine-consumed
    // numeric suffixes; the sentence itself is reviewed prose, so it is never
    // pinned. Korean must render the same three counts through its own keys.
    const auto triple = multiplier_telemetry_text(Telemetry{6, 6, 2, 0}, locale_text);
    const auto tripleKo = multiplier_telemetry_text(Telemetry{6, 6, 2, 0}, korean_text);
    if (!contains(triple, en.at("VFG.Status.Requested")) ||
        !contains(triple, en.at("VFG.Status.Configured")) ||
        !contains(triple, en.at("VFG.Status.ProviderReported")) ||
        !contains(triple, "6x") || !contains(triple, "2x") ||
        contains(triple, en.at("VFG.Status.NoSample")) ||
        !contains(tripleKo, ko.at("VFG.Status.Requested")) ||
        !contains(tripleKo, ko.at("VFG.Status.ProviderReported")) || triple == tripleKo)
        return fail("the telemetry triple renders the keyed labels and counts");
    const auto unsampled = multiplier_telemetry_text(Telemetry{6, 6, 0, 0}, locale_text);
    if (!contains(unsampled, en.at("VFG.Status.NoSample")) || contains(unsampled, "0x"))
        return fail("0 renders the no-sample key, never a zero count");
    const auto extFailure = multiplier_telemetry_text(Telemetry{6, 2, 2, 1}, locale_text);
    if (!contains(extFailure, en.at("VFG.Status.XeFg.ExtFailed")))
        return fail("a refused run must name the extension failure");
    const auto pacingFailure = policy(Selection{backend_xefg, 6, false, false, true, true, true, false,
        Telemetry{6, 2, 2, 1}});
    const auto extFailurePolicy = policy(Selection{backend_xefg, 6, false, false, true, true, true, true,
        Telemetry{6, 2, 2, 1}});
    if (!pacingFailure.multiplier_reason_key || !extFailurePolicy.multiplier_reason_key ||
        std::string_view(pacingFailure.multiplier_reason_key) == extFailurePolicy.multiplier_reason_key)
        return fail("identical counts must still name different failures");
    if (shared_nvof_status_text({true, true, true, true, 120, 120}, locale_text) !=
            "Shared from NR (OFA 0 local) (120/120)" ||
        shared_nvof_status_text({true, true, true, true, 4, 0}, locale_text) !=
            "NR-owned (pair pending; OFA 0 local) (0/4)" ||
        shared_nvof_status_text({true, true, false, false, 0, 0}, locale_text) != "Local NVOF fallback" ||
        shared_nvof_status_text({true, false, true, true, 4, 4}, locale_text) !=
            "Local NVOF fallback | Shared NVOF is off" ||
        shared_nvof_status_text({false, true, false, false, 0, 0}, locale_text) != "Unavailable (preview closed)")
        return fail("Shared NVOF status rendering");
    if (ko.at("VFG.SharedNvof.FromNr") == en.at("VFG.SharedNvof.FromNr") ||
        ko.at("VFG.Status.LowLatencyForced") == en.at("VFG.Status.LowLatencyForced"))
        return fail("Korean status strings are not untranslated copies");
    std::puts("PASS vfg_monitor_text");
    return 0;
}
