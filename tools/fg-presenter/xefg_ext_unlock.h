// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Version-gated XeFG multi-frame-generation unlock.
//
// A provider image is identified by its PE FileHeader TimeDateStamp plus
// SizeOfImage. Only the fg78 layout (libxess_fg.dll 1.3.1.78) carries the five
// verified patch sites; every other build, including the documented fg95
// layout, is refused with "unsupported_family" and no byte guessing. Each site
// is located by its reference RVA first and only then by the shared signature
// scanner, so a duplicate anywhere is "ambiguous" and a drifted expected byte
// is "byte_mismatch". All five writes go through one Transaction: either every
// site holds its replacement or the image is untouched.
//
// The immediate written at U3+1, U4+6 and U5+1 is the session ceiling
// (xe_fg_session_ceiling, i.e. 6x), never the caller's requested multiplier.
// The caller installs before xefgSwapChainD3D12CreateContext and
// xefgSwapChainGetProperties, then calls confirm() with the provider's own
// maxSupportedInterpolations; a provider that still reports a lower ceiling is
// rolled back and reported as "report_unchanged".
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <span>

#include "xefg_ext_scan.h"
#include "xefg_ext_write.h"

namespace nr::fg::vfg {

// Interpolated frames per original frame: 5 means six outputs (6x).
inline constexpr uint32_t xe_fg_session_ceiling = 5;

// One verified patch site. `signature` is an entry of xe_fg_signatures, the
// single copy of the five production byte strings; `rva` is the patch site
// (the signature match start plus the signature's imm offset).
struct UnlockPatch {
    uint32_t rva;
    uint32_t size;
    int32_t imm_offset; // patch-relative ceiling slot, -1 when there is none
    const uint8_t* expected;
    const uint8_t* replacement;
    const SignatureSpec* signature;
};

// A known provider layout. `unlockable == false` documents a family this build
// refuses; `patches` is then empty.
struct ProviderFamily {
    const char* name;
    uint32_t time_date_stamp;
    uint32_t size_of_image;
    const UnlockPatch* patches;
    size_t patch_count;
    bool unlockable;
};

// The family table: fg78 (installed) and fg95 (refused). This is the whole
// version gate; no other build is ever patched.
std::span<const ProviderFamily> provider_families() noexcept;
const ProviderFamily* find_provider_family(uint32_t time_date_stamp, uint32_t size_of_image) noexcept;

struct UnlockReport {
    bool applied = false;
    const char* family = "unknown";
    bool buildKnown = false;
    uint32_t sites = 0;
    const char* reason = "ok";
};

// Owns one install transaction for the lifetime of a provider session.
// install() commits the five patches; confirm() rolls them back when the
// provider's own report did not move; rollback() must be called before the
// module is unloaded.
class UnlockSession {
public:
    UnlockSession() = default;
    UnlockSession(const UnlockSession&) = delete;
    UnlockSession& operator=(const UnlockSession&) = delete;

    // n is the caller's requested multiplier. Values are clamped to 1..5, but
    // n == 1 is refused ("count_is_two"): stock XeFG already produces two
    // frames, so there is nothing to unlock. Nothing is written on any refusal.
    UnlockReport install(HMODULE fg, uint32_t n);

    // Post-initialization check against the provider's own capability report.
    // Keeps the patches when max_supported_interpolations >= configured - 1
    // and rolls every site back otherwise ("report_unchanged").
    UnlockReport confirm(uint32_t max_supported_interpolations, uint32_t configured_multiplier);

    // Restores the staged originals newest-first. No-op when nothing is
    // applied, so a refused install leaves the image untouched.
    void rollback();

    bool applied() const noexcept { return transaction_.applied(); }
    const UnlockReport& report() const noexcept { return report_; }
    const ProviderFamily* family() const noexcept { return family_; }

private:
    Transaction transaction_;
    UnlockReport report_;
    const ProviderFamily* family_ = nullptr;
    bool installed_ = false;
    bool attempted_ = false;
};

} // namespace nr::fg::vfg
