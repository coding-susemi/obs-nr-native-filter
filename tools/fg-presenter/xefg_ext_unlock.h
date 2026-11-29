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
//
// Ownership is process-local: while an applied session holds the patches, this
// process is the XeFG presentation owner and the XeMfg transport refuses to
// open. Every preview is its own presenter process, so a second preview runs
// as an independent session with its own switches; nothing here is a
// cross-process lock or shared with the XeMfg swapchain, pacing or telemetry.
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <utility>

#include "xefg_ext_scan.h"
#include "xefg_ext_write.h"

namespace nr::fg::vfg {

// Defined by fg_vfg_session.h. The unlock is legal only for the XeFG preview,
// so the guard only needs the session's backend tag.
enum class Backend : uint32_t;
class UnlockSession;

namespace xefg_ext {

namespace detail {
// The one process-local counter. It is read by XeMfgBackend::open through
// installed(); there is no named mutex, no shared memory and no file.
inline std::atomic<int>& owner_claims() noexcept
{
    static std::atomic<int> claims{};
    return claims;
}
} // namespace detail

// RAII claim on the shared provider image. UnlockSession holds one while its
// five patches are applied (or if a rollback fails to restore the image), so a
// live claim means another presenter backend must not open in this process.
class OwnerClaim final {
    friend class nr::fg::vfg::UnlockSession;
    bool held_{true};
    // Only used when UnlockSession::~UnlockSession() detects a failed rollback:
    // keeping the counter non-zero ensures installed() stays true while
    // patches may remain mapped.
    void leak() noexcept { held_ = false; }
public:
    OwnerClaim() noexcept { detail::owner_claims().fetch_add(1, std::memory_order_acq_rel); }
    ~OwnerClaim() { release(); }
    OwnerClaim(const OwnerClaim&) = delete;
    OwnerClaim& operator=(const OwnerClaim&) = delete;
    OwnerClaim(OwnerClaim&& other) noexcept : held_(std::exchange(other.held_, false)) {}
    OwnerClaim& operator=(OwnerClaim&& other) noexcept
    {
        if (this != &other) {
            release();
            held_ = std::exchange(other.held_, false);
        }
        return *this;
    }
    void release() noexcept
    {
        if (!held_) return;
        held_ = false;
        detail::owner_claims().fetch_sub(1, std::memory_order_acq_rel);
    }
};

// True while at least one installed session in this process still holds its
// patches. A refused or rolled-back install leaves it false.
inline bool installed() noexcept
{
    return detail::owner_claims().load(std::memory_order_acquire) > 0;
}

} // namespace xefg_ext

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
// provider's own report did not move; rollback() restores the image explicitly.
//
// Destruction contract (roll-back-on-destroy): ~UnlockSession() rolls back any
// still-applied install before releasing OwnerClaim, rather than leaving the
// image patched and keeping the claim held. Rolling back on destruction is the
// safest contract for a shared DLL image that must never be left patched on an
// error path, and avoids leaking installed()==true forever if a caller forgets
// to call rollback(). Only if transaction_.rollback() fails (or throws) is the
// claim kept held so installed() never reports false while patches remain
// mapped.
class UnlockSession {
public:
    UnlockSession() = default;
    ~UnlockSession();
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
    // True once install() ran, whether it applied or refused; retries report
    // the cached result and must not repeat the session's one-line records.
    bool attempted() const noexcept { return attempted_; }

private:
    Transaction transaction_;
    UnlockReport report_;
    const ProviderFamily* family_ = nullptr;
    std::optional<xefg_ext::OwnerClaim> owner_;
    bool installed_ = false;
    bool attempted_ = false;
};

namespace xefg_ext {

// The only install entry a preview may call. A session whose backend is not
// Backend::XeFg is refused with "backend_not_xefg" before a byte is resolved,
// so a XeMfg session can never patch the companion image. An XeFg session that
// also carries a configured XeMfg DLL path records that the slot is ignored
// exactly once per session. Call once per session, before create_context.
UnlockReport install(UnlockSession& session, Backend backend, HMODULE fg, uint32_t n,
    const wchar_t* xemfgDllPath, FILE* log);

} // namespace xefg_ext

} // namespace nr::fg::vfg
