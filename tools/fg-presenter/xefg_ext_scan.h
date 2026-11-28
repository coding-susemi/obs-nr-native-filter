// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PE-bounded XeFG signature scanner.
//
// Locates the five XeFG patch sites inside the executable sections of a
// read-only view of libxess_fg.dll: either the raw file bytes or an already
// mapped image base. Nothing here writes to the image, loads it as a module or
// matches outside a validated section extent. Every executable section is
// walked once and all five patterns are tested at each position, so the sites
// cost a single pass over the image. A
// pattern with more than one copy anywhere is ambiguous: the later patcher must
// never pick a site from a duplicate.
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace nr::fg::vfg {

enum class PeImageStatus : uint32_t {
    ok = 0,
    invalid_image,
};
const char* pe_image_status_name(PeImageStatus status) noexcept;

// One executable section, clipped to the validated image view.
struct PeExecRegion {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint32_t rva = 0;
};

// Read-only PE32+ AMD64 view. from_memory takes raw file bytes (headers plus
// each section at its PointerToRawData); from_module takes a mapped base such
// as an HMODULE, whose headers and sections sit at their virtual addresses.
// Every failure returns PeImageStatus::invalid_image and leaves a short reason
// in detail(); no read leaves the validated view.
class PeImage {
public:
    PeImage() = default;

    static PeImage from_memory(const void* base, size_t size, std::string* detail = nullptr);
    static PeImage from_module(const void* module_base, std::string* detail = nullptr);

    PeImageStatus status() const noexcept { return status_; }
    bool valid() const noexcept { return status_ == PeImageStatus::ok; }
    const char* detail() const noexcept { return detail_; }
    const uint8_t* base() const noexcept { return base_; }
    size_t size() const noexcept { return size_; }
    uint32_t size_of_image() const noexcept { return size_of_image_; }
    uint32_t size_of_headers() const noexcept { return size_of_headers_; }
    const std::vector<PeExecRegion>& executable_sections() const noexcept { return executable_; }

private:
    static PeImage parse(const uint8_t* base, size_t size, bool mapped, std::string* detail);

    PeImageStatus status_ = PeImageStatus::invalid_image;
    const char* detail_ = "unparsed";
    const uint8_t* base_ = nullptr;
    size_t size_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t size_of_headers_ = 0;
    std::vector<PeExecRegion> executable_;
};

inline constexpr size_t pe_pattern_capacity = 32;

// Bytes plus a wildcard mask. first_fixed is the index the scanner hands to
// memchr; imm_offset is the match-relative byte the patcher rewrites later.
struct Pattern {
    uint8_t bytes[pe_pattern_capacity]{};
    bool fixed[pe_pattern_capacity]{};
    size_t length = 0;
    size_t first_fixed = 0;
    uint32_t imm_offset = 0;
};

// "48 8B ?? 89 01" -> bytes, mask and first fixed index.
// Rejects a malformed token, an empty pattern and one without a fixed byte.
bool parse_pattern(std::string_view text, Pattern& out) noexcept;

// The five production sites in U1..U5 order. This table is the single source of
// the signature bytes; later patchers reuse it instead of repeating them. The
// imm offset is match-relative, so the patch site is match RVA + imm_offset.
struct SignatureSpec {
    const char* id;
    const char* text;
    uint32_t imm_offset;
};

inline constexpr SignatureSpec xe_fg_signatures[] = {
    {"U1", "84 C0 0F 85 ?? ?? ?? ?? 83 FB 01", 2},
    {"U2", "80 79 4D 00 74 ?? 80 79 64 00 74 03 B0 01 C3", 4},
    {"U3", "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 BB ?? 00 00 00", 13},
    {"U4", "84 C0 75 ?? C7 87 6C 01 00 00 ?? 00 00 00", 4},
    {"U5", "B8 ?? 00 00 00 89 47 20 33 C0", 0},
};
inline constexpr size_t xe_fg_signature_count = std::size(xe_fg_signatures);

bool pattern_from_spec(const SignatureSpec& spec, Pattern& out) noexcept;

// Counting stops at two: "ambiguous" only needs to know there is a duplicate.
inline constexpr uint32_t pe_pattern_hit_cap = 2;

struct PatternHits {
    uint32_t count = 0;
    uint32_t rva[pe_pattern_hit_cap]{};
};

enum class ScanStatus : uint32_t {
    not_found = 0,
    found,
    ambiguous,
};
const char* scan_status_name(ScanStatus status) noexcept;

// One traversal over every executable section: at each position every pattern
// is tested, filtered first by its fixed byte at that offset. Returns false
// with every hit zeroed when the image itself was rejected.
bool scan_signatures(const PeImage& image, const Pattern* patterns, size_t pattern_count,
    PatternHits* hits) noexcept;

// 0 matches -> not_found, exactly one -> found, more than one -> ambiguous.
ScanStatus classify_hits(const PatternHits& hits) noexcept;

struct HintResolution {
    ScanStatus status = ScanStatus::not_found;
    uint32_t rva = 0;          // the scan RVA when status == found
    bool hint_matched = false; // hint_rva was non-zero and equals rva
};

// Prefers a match at hint_rva and otherwise falls back to the unique scan
// result; hint 0 means "no hint". A hint cannot rescue a duplicate.
HintResolution resolve_hint(const PatternHits& hits, uint32_t hint_rva) noexcept;

} // namespace nr::fg::vfg
