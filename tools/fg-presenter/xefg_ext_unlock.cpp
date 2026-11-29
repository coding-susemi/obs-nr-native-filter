// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_ext_unlock.h"

#include <cstring>
#include <string>

// The session protocol owns the Backend tag. It is only on the presenter's
// include path, while the unlock contract test compiles this file directly, so
// bridge to it relative to this translation unit.
#include "../../src/fg/fg_vfg_session.h"

namespace nr::fg::vfg {
namespace {

// libxess_fg.dll 1.3.1.78. The expected bytes are the unpatched instruction
// sequence at each reference RVA; the replacement keeps the instruction length
// and clears the immediate that the unlock raises.
constexpr uint8_t kU1Expected[] = {0x0F, 0x85, 0xCC, 0x00, 0x00, 0x00};
constexpr uint8_t kU1Replacement[] = {0xE9, 0xCD, 0x00, 0x00, 0x00, 0x90};
constexpr uint8_t kU2Expected[] = {0x74, 0x09};
constexpr uint8_t kU2Replacement[] = {0xEB, 0x06};
constexpr uint8_t kU3Expected[] = {0xBB, 0x03, 0x00, 0x00, 0x00};
constexpr uint8_t kU3Replacement[] = {0xBB, 0x00, 0x00, 0x00, 0x00};
constexpr uint8_t kU4Expected[] = {0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
constexpr uint8_t kU4Replacement[] = {0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
constexpr uint8_t kU5Expected[] = {0xB8, 0x01, 0x00, 0x00, 0x00};
constexpr uint8_t kU5Replacement[] = {0xB8, 0x00, 0x00, 0x00, 0x00};

// U1..U5 in the shared signature table's order. The signature pointer is the
// only copy of the byte strings; the scanner resolves each site from it.
constexpr UnlockPatch kFg78Patches[] = {
    {0x20DA4Fu, sizeof(kU1Expected), -1, kU1Expected, kU1Replacement, &xe_fg_signatures[0]},
    {0x1A5DE4u, sizeof(kU2Expected), -1, kU2Expected, kU2Replacement, &xe_fg_signatures[1]},
    {0x1A517Du, sizeof(kU3Expected), 1, kU3Expected, kU3Replacement, &xe_fg_signatures[2]},
    {0x1A45C2u, sizeof(kU4Expected), 6, kU4Expected, kU4Replacement, &xe_fg_signatures[3]},
    {0x20973Bu, sizeof(kU5Expected), 1, kU5Expected, kU5Replacement, &xe_fg_signatures[4]},
};
static_assert(sizeof(kFg78Patches) / sizeof(kFg78Patches[0]) == xe_fg_signature_count,
    "one patch per shared signature");

constexpr ProviderFamily kFamilies[] = {
    {"fg78", 0x69CB0F4Du, 0x015ED000u, kFg78Patches,
        sizeof(kFg78Patches) / sizeof(kFg78Patches[0]), true},
    // Documented alternate layout. Present in the table so the refusal names
    // the family; no byte guessing is allowed for a build this tree never saw.
    {"fg95", 0x6A95ED0Fu, 0x015D7000u, nullptr, 0, false},
};

// PeImage deliberately exposes only the fields the scanner needs; the version
// gate also needs the FileHeader TimeDateStamp. The DOS/NT walk is repeated
// here over the already validated image, bounded by SizeOfHeaders.
uint32_t image_time_date_stamp(const PeImage& image) noexcept
{
    const uint8_t* base = image.base();
    const size_t limit = image.size_of_headers();
    if (base == nullptr || limit < 0x40) return 0;
    uint32_t nt_offset = 0;
    std::memcpy(&nt_offset, base + 0x3C, sizeof nt_offset);
    if (nt_offset > limit || limit - nt_offset < 12) return 0;
    uint32_t stamp = 0;
    std::memcpy(&stamp, base + nt_offset + 8, sizeof stamp);
    return stamp;
}

bool executable_window(const PeImage& image, uint32_t rva, uint32_t size) noexcept
{
    if (size == 0) return false;
    const uint64_t begin = rva;
    const uint64_t end = begin + size;
    for (const PeExecRegion& region : image.executable_sections()) {
        if (begin >= region.rva && end <= static_cast<uint64_t>(region.rva) + region.size)
            return true;
    }
    return false;
}

bool bytes_equal(const uint8_t* data, const uint8_t* expected, size_t size) noexcept
{
    return std::memcmp(data, expected, size) == 0;
}

void put_le32(uint8_t* dst, uint32_t value) noexcept
{
    dst[0] = static_cast<uint8_t>(value);
    dst[1] = static_cast<uint8_t>(value >> 8);
    dst[2] = static_cast<uint8_t>(value >> 16);
    dst[3] = static_cast<uint8_t>(value >> 24);
}

} // namespace

std::span<const ProviderFamily> provider_families() noexcept
{
    return kFamilies;
}

const ProviderFamily* find_provider_family(uint32_t time_date_stamp, uint32_t size_of_image) noexcept
{
    for (const ProviderFamily& family : kFamilies) {
        if (family.time_date_stamp == time_date_stamp && family.size_of_image == size_of_image)
            return &family;
    }
    return nullptr;
}

UnlockSession::~UnlockSession()
{
    try {
        rollback();
    } catch (...) {
        // If rollback throws before restoring the image, keep the claim held.
    }
    if (owner_.has_value()) {
        // Rollback failed or threw: patches may still remain mapped, so keep
        // the process-local claim held rather than releasing it in ~OwnerClaim().
        owner_->leak();
    }
}

UnlockReport UnlockSession::install(HMODULE fg, uint32_t n)
{
    if (attempted_) return report_;
    attempted_ = true;

    if (fg == nullptr) {
        report_.reason = "invalid_image";
        return report_;
    }

    // The caller's count is clamped to 1..5 for the log and the refusal, but the
    // session ceiling below is what the patches write.
    if (n == 0) n = 1;
    if (n > xe_fg_session_ceiling) n = xe_fg_session_ceiling;
    if (n == 1) {
        report_.reason = "count_is_two";
        return report_;
    }

    std::string detail;
    const PeImage image = PeImage::from_module(fg, &detail);
    if (!image.valid()) {
        report_.reason = "invalid_image";
        return report_;
    }

    const ProviderFamily* family = find_provider_family(image_time_date_stamp(image),
        image.size_of_image());
    if (family == nullptr) {
        report_.reason = "unsupported_family";
        return report_;
    }
    family_ = family;
    report_.family = family->name;
    report_.buildKnown = true;
    if (!family->unlockable || family->patch_count == 0
        || family->patch_count > xe_fg_signature_count) {
        report_.reason = "unsupported_family";
        return report_;
    }

    // One traversal for all five signatures. A duplicate anywhere must refuse
    // before any site is accepted, even when the reference RVA still matches.
    Pattern patterns[xe_fg_signature_count];
    for (size_t index = 0; index < family->patch_count; ++index) {
        if (!pattern_from_spec(*family->patches[index].signature, patterns[index])) {
            report_.reason = "layout_invalid";
            return report_;
        }
    }
    PatternHits hits[xe_fg_signature_count]{};
    if (!scan_signatures(image, patterns, family->patch_count, hits)) {
        report_.reason = "invalid_image";
        return report_;
    }

    const uint8_t* base = image.base();
    struct Site {
        void* dst;
        Bytes expected;
        Bytes replacement;
    } sites[xe_fg_signature_count];
    size_t site_count = 0;

    for (size_t index = 0; index < family->patch_count; ++index) {
        const UnlockPatch& patch = family->patches[index];
        const PatternHits& hit = hits[index];
        const ScanStatus status = classify_hits(hit);
        if (status == ScanStatus::ambiguous) {
            report_.reason = "ambiguous";
            return report_;
        }

        // RVA first: the reference site is authoritative when its bytes still
        // match. The signature is only a fallback for a drifted layout.
        const bool rva_executable = executable_window(image, patch.rva, patch.size);
        const bool rva_matches = rva_executable
            && bytes_equal(base + patch.rva, patch.expected, patch.size);
        uint32_t target_rva = 0;
        bool resolved = false;
        if (rva_matches) {
            target_rva = patch.rva;
            resolved = true;
        } else if (status == ScanStatus::found) {
            const uint32_t signature_rva = hit.rva[0];
            const uint64_t candidate = static_cast<uint64_t>(signature_rva)
                + static_cast<uint64_t>(patch.signature->imm_offset);
            if (candidate <= UINT32_MAX
                && executable_window(image, static_cast<uint32_t>(candidate), patch.size)
                && bytes_equal(base + candidate, patch.expected, patch.size)) {
                target_rva = static_cast<uint32_t>(candidate);
                resolved = true;
            }
        }
        if (!resolved) {
            report_.reason = "byte_mismatch";
            return report_;
        }

        Site& site = sites[site_count];
        site.dst = const_cast<uint8_t*>(base + target_rva);
        site.expected.assign(patch.expected, patch.expected + patch.size);
        site.replacement.assign(patch.replacement, patch.replacement + patch.size);
        if (patch.imm_offset >= 0) {
            if (static_cast<size_t>(patch.imm_offset) + 4 > site.replacement.size()) {
                report_.reason = "layout_invalid";
                return report_;
            }
            put_le32(site.replacement.data() + patch.imm_offset, xe_fg_session_ceiling);
        }
        ++site_count;
    }

    if (site_count != family->patch_count) {
        report_.reason = "layout_invalid";
        return report_;
    }

    // One transaction: every site stages against its expected bytes, then one
    // commit either installs all five or restores whatever it wrote.
    for (size_t index = 0; index < site_count; ++index) {
        bool ok = false;
        if (!transaction_.stage(sites[index].dst, sites[index].expected, sites[index].replacement,
                &ok)
            || !ok) {
            report_.reason = "write_refused";
            return report_;
        }
    }
    if (!transaction_.commit()) {
        report_.reason = "write_refused";
        return report_;
    }

    installed_ = true;
    owner_.emplace();
    report_.applied = true;
    report_.sites = static_cast<uint32_t>(site_count);
    report_.reason = "ok";
    return report_;
}

UnlockReport UnlockSession::confirm(uint32_t max_supported_interpolations,
    uint32_t configured_multiplier)
{
    if (!installed_) return report_;
    const uint32_t required = configured_multiplier > 1 ? configured_multiplier - 1 : 0;
    if (max_supported_interpolations >= required) return report_;

    installed_ = false;
    report_.applied = false;
    report_.sites = 0;
    if (transaction_.rollback()) {
        owner_.reset();
        report_.reason = "report_unchanged";
    } else {
        // Keep OwnerClaim held while patches may still remain mapped.
        report_.reason = "rollback_failed";
    }
    return report_;
}

void UnlockSession::rollback()
{
    if (!installed_) return;
    installed_ = false;
    report_.applied = false;
    if (transaction_.rollback()) {
        owner_.reset();
        if (std::strcmp(report_.reason, "ok") == 0)
            report_.reason = "rolled_back";
    } else {
        // Keep OwnerClaim held while patches may still remain mapped.
        report_.reason = "rollback_failed";
    }
}

UnlockReport xefg_ext::install(UnlockSession& session, Backend backend, HMODULE fg, uint32_t n,
    const wchar_t* xemfgDllPath, FILE* log)
{
    UnlockReport refused;
    if (backend != Backend::XeFg) {
        // A XeMfg session shares libxess_fg.dll with the companion validator but
        // must never become a second owner of the presentation path.
        refused.reason = "backend_not_xefg";
        return refused;
    }
    // The XeMfg DLL path is sheet configuration for every backend; an XeFg
    // preview ignores it. install() is idempotent, so gating on the first
    // attempt keeps this to one line per session even if the caller retries.
    if (!session.attempted() && xemfgDllPath != nullptr && xemfgDllPath[0] != L'\0' && log != nullptr)
        std::fprintf(log, "event=xefg_ext_coexist xemfg_path_ignored=1\n");
    return session.install(fg, n);
}

} // namespace nr::fg::vfg
