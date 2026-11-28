// SPDX-License-Identifier: GPL-3.0-only
// PE-bounded XeFG signature scanner contract tests.
//
// Every fixture is a synthetic PE32+ AMD64 image built in memory: DOS and NT
// headers, one executable .text, one non-executable .rdata, SizeOfImage
// covering both, and PointerToRawData == VirtualAddress so the same bytes are a
// valid raw-file view and a valid mapped-module view. The provider is never
// opened. Seven cases: the six acceptance clauses plus the failure QA that
// mutates one fixed byte of U4 and demands not_found instead of a wrong site.
#include "xefg_ext_scan.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

using namespace nr::fg::vfg;

namespace {

unsigned checks = 0;

void expect(bool value, const char* message)
{
    ++checks;
    if (!value) throw std::runtime_error(message);
}

constexpr uint32_t kSizeOfHeaders = 0x400;
constexpr uint32_t kSectionSize = 0x1000;
constexpr uint32_t kTextRva = 0x1000;
constexpr uint32_t kRdataRva = 0x2000;
constexpr uint32_t kSizeOfImage = 0x3000;
constexpr size_t kOptionalOffset = 0x98; // e_lfanew 0x80 + 24
constexpr size_t kSectionTable = kOptionalOffset + 240;
constexpr uint32_t kSiteOffsets[5] = {0x40, 0x140, 0x240, 0x340, 0x440};

void put_u16(std::vector<uint8_t>& bytes, size_t offset, uint16_t value)
{
    bytes[offset] = static_cast<uint8_t>(value);
    bytes[offset + 1] = static_cast<uint8_t>(value >> 8);
}

void put_u32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value)
{
    for (unsigned index = 0; index < 4; ++index)
        bytes[offset + index] = static_cast<uint8_t>(value >> (index * 8));
}

void put_section(std::vector<uint8_t>& bytes, size_t entry, uint32_t rva, uint32_t size,
    uint32_t characteristics)
{
    put_u32(bytes, entry + 8, size);  // VirtualSize
    put_u32(bytes, entry + 12, rva);  // VirtualAddress
    put_u32(bytes, entry + 16, size); // SizeOfRawData
    put_u32(bytes, entry + 20, rva);  // PointerToRawData == VA
    put_u32(bytes, entry + 36, characteristics);
}

std::vector<Pattern> production_patterns()
{
    std::vector<Pattern> patterns;
    for (const SignatureSpec& spec : xe_fg_signatures) {
        Pattern pattern;
        expect(pattern_from_spec(spec, pattern), "production signature parses");
        patterns.push_back(pattern);
    }
    expect(patterns.size() == xe_fg_signature_count, "five production signatures");
    return patterns;
}

void write_pattern(std::vector<uint8_t>& bytes, uint32_t rva, const Pattern& pattern, uint8_t wildcard)
{
    for (size_t index = 0; index < pattern.length; ++index)
        bytes[rva + index] = pattern.fixed[index] ? pattern.bytes[index] : wildcard;
}

struct Fixture {
    std::vector<uint8_t> bytes;
};

Fixture build_image(const std::vector<Pattern>& patterns)
{
    Fixture fixture;
    fixture.bytes.assign(kSizeOfImage, 0xCC);
    std::vector<uint8_t>& bytes = fixture.bytes;
    std::memset(bytes.data(), 0, kSizeOfHeaders);

    bytes[0] = 'M';
    bytes[1] = 'Z';
    put_u32(bytes, 0x3C, 0x80);                  // e_lfanew
    std::memcpy(bytes.data() + 0x80, "PE\0\0", 4);
    put_u16(bytes, 0x84, 0x8664);                // Machine AMD64
    put_u16(bytes, 0x86, 2);                     // NumberOfSections
    put_u16(bytes, 0x94, 240);                   // SizeOfOptionalHeader
    put_u16(bytes, kOptionalOffset, 0x020B);     // PE32+
    put_u32(bytes, kOptionalOffset + 32, 0x1000); // SectionAlignment
    put_u32(bytes, kOptionalOffset + 36, 0x200);  // FileAlignment
    put_u32(bytes, kOptionalOffset + 56, kSizeOfImage);
    put_u32(bytes, kOptionalOffset + 60, kSizeOfHeaders);
    put_u32(bytes, kOptionalOffset + 108, 16);   // NumberOfRvaAndSizes
    std::memcpy(bytes.data() + kSectionTable, ".text", 5);
    put_section(bytes, kSectionTable, kTextRva, kSectionSize, 0x60000020);
    std::memcpy(bytes.data() + kSectionTable + 40, ".rdata", 6);
    put_section(bytes, kSectionTable + 40, kRdataRva, kSectionSize, 0x40000040);

    const uint8_t wildcards[5] = {0x00, 0x7F, 0xFF, 0x5A, 0xA5};
    for (size_t index = 0; index < patterns.size(); ++index)
        write_pattern(bytes, kTextRva + kSiteOffsets[index], patterns[index], wildcards[index]);
    return fixture;
}

PeImage raw_view(const Fixture& fixture, std::string& detail)
{
    return PeImage::from_memory(fixture.bytes.data(), fixture.bytes.size(), &detail);
}

void scan(const PeImage& image, const std::vector<Pattern>& patterns, PatternHits* hits)
{
    expect(image.valid(), "image parses");
    expect(scan_signatures(image, patterns.data(), patterns.size(), hits), "scan runs");
}

void case_single_copy()
{
    const std::vector<Pattern> patterns = production_patterns();
    const uint32_t expected_imm[5] = {2, 4, 13, 4, 0};
    for (size_t index = 0; index < patterns.size(); ++index) {
        expect(patterns[index].imm_offset == expected_imm[index], "imm offset is the patch hint");
        expect(patterns[index].imm_offset < patterns[index].length, "imm offset inside the pattern");
    }
    const Fixture fixture = build_image(patterns);
    const std::vector<uint8_t> before = fixture.bytes;
    std::string detail;
    const PeImage image = raw_view(fixture, detail);
    expect(image.valid(), "raw file view parses");
    PatternHits hits[5]{};
    scan(image, patterns, hits);
    for (size_t index = 0; index < patterns.size(); ++index) {
        const uint32_t expected = kTextRva + kSiteOffsets[index];
        expect(classify_hits(hits[index]) == ScanStatus::found, "exactly one copy");
        expect(hits[index].count == 1 && hits[index].rva[0] == expected, "resolves to the placed RVA");
        std::printf("  site=%s rva=0x%x expected=0x%x count=%u\n", xe_fg_signatures[index].id,
            static_cast<unsigned>(hits[index].rva[0]), static_cast<unsigned>(expected),
            static_cast<unsigned>(hits[index].count));
    }
    const PeImage module = PeImage::from_module(fixture.bytes.data(), &detail);
    expect(module.valid(), "mapped module view parses");
    PatternHits module_hits[5]{};
    scan(module, patterns, module_hits);
    for (size_t index = 0; index < patterns.size(); ++index) {
        expect(module_hits[index].count == 1
            && module_hits[index].rva[0] == kTextRva + kSiteOffsets[index], "mapped view RVA");
    }
    expect(fixture.bytes == before, "the scan never writes to the image");
    std::printf("  module_view=5/5 same_rva=yes image_unchanged=yes\n");
}

void case_wildcards()
{
    const std::vector<Pattern> patterns = production_patterns();
    const uint8_t fills[2] = {0x00, 0xFF};
    for (const uint8_t fill : fills) {
        Fixture fixture = build_image(patterns);
        for (size_t index = 0; index < patterns.size(); ++index) {
            size_t wildcard_count = 0;
            for (size_t byte = 0; byte < patterns[index].length; ++byte)
                wildcard_count += patterns[index].fixed[byte] ? 0 : 1;
            expect(wildcard_count != 0, "every site carries a wildcard byte");
            write_pattern(fixture.bytes, kTextRva + kSiteOffsets[index], patterns[index], fill);
        }
        std::string detail;
        PatternHits hits[5]{};
        scan(raw_view(fixture, detail), patterns, hits);
        for (size_t index = 0; index < patterns.size(); ++index) {
            expect(hits[index].count == 1 && hits[index].rva[0] == kTextRva + kSiteOffsets[index],
                "wildcard bytes do not change the site");
        }
        std::printf("  wildcard_fill=0x%02x found=5/5 rva_unchanged=yes\n",
            static_cast<unsigned>(fill));
    }
}

void case_duplicate()
{
    const std::vector<Pattern> patterns = production_patterns();
    Fixture fixture = build_image(patterns);
    write_pattern(fixture.bytes, kTextRva + 0x800, patterns[2], 0x33);
    std::string detail;
    PatternHits hits[5]{};
    scan(raw_view(fixture, detail), patterns, hits);
    expect(classify_hits(hits[2]) == ScanStatus::ambiguous, "duplicate U3 is ambiguous");
    expect(hits[2].count == 2, "exactly two copies counted");
    expect(hits[2].rva[0] == kTextRva + kSiteOffsets[2] && hits[2].rva[1] == kTextRva + 0x800,
        "both duplicate RVAs recorded");
    const HintResolution hinted = resolve_hint(hits[2], hits[2].rva[1]);
    expect(hinted.status == ScanStatus::ambiguous && !hinted.hint_matched,
        "a hint never rescues a duplicate");
    for (size_t index = 0; index < patterns.size(); ++index) {
        if (index == 2) continue;
        expect(classify_hits(hits[index]) == ScanStatus::found, "other sites stay unique");
    }
    std::printf("  U3 count=%u status=%s rva0=0x%x rva1=0x%x hint_status=%s\n",
        static_cast<unsigned>(hits[2].count), scan_status_name(classify_hits(hits[2])),
        static_cast<unsigned>(hits[2].rva[0]), static_cast<unsigned>(hits[2].rva[1]),
        scan_status_name(hinted.status));
}

void case_rdata()
{
    const std::vector<Pattern> patterns = production_patterns();
    Fixture fixture = build_image(patterns);
    const uint32_t u4_rva = kTextRva + kSiteOffsets[3];
    std::memset(fixture.bytes.data() + u4_rva, 0xCC, patterns[3].length);
    write_pattern(fixture.bytes, kRdataRva + 0x40, patterns[3], 0x11);
    std::string detail;
    PatternHits hits[5]{};
    scan(raw_view(fixture, detail), patterns, hits);
    expect(hits[3].count == 0, "the .rdata copy is invisible");
    expect(classify_hits(hits[3]) == ScanStatus::not_found, "U4 is not_found");
    for (size_t index = 0; index < patterns.size(); ++index) {
        if (index == 3) continue;
        expect(hits[index].count == 1 && hits[index].rva[0] == kTextRva + kSiteOffsets[index],
            "other sites unaffected");
    }
    std::printf("  U4_in_rdata status=%s count=%u others=4/4\n",
        scan_status_name(classify_hits(hits[3])), static_cast<unsigned>(hits[3].count));
}

void case_truncated()
{
    const std::vector<Pattern> patterns = production_patterns();
    const Fixture fixture = build_image(patterns);
    std::string detail;
    const PeImage truncated = PeImage::from_memory(fixture.bytes.data(), 1024, &detail);
    expect(truncated.status() == PeImageStatus::invalid_image, "1 KiB image is invalid_image");
    expect(std::strcmp(pe_image_status_name(truncated.status()), "invalid_image") == 0, "status name");
    PatternHits hits[5]{};
    expect(!scan_signatures(truncated, patterns.data(), patterns.size(), hits), "scan refuses");
    for (const PatternHits& hit : hits) expect(hit.count == 0, "no hit from an invalid image");
    std::printf("  truncated_1k status=%s detail=%s scan=refused\n",
        pe_image_status_name(truncated.status()), truncated.detail());

    Fixture outside = fixture;
    put_u32(outside.bytes, 0x3C, 0x7FFF0000u);
    const PeImage escaped = PeImage::from_memory(outside.bytes.data(), outside.bytes.size(), &detail);
    expect(escaped.status() == PeImageStatus::invalid_image, "e_lfanew outside the view is invalid");
    expect(!scan_signatures(escaped, patterns.data(), patterns.size(), hits), "scan refuses");
    std::printf("  e_lfanew_outside status=%s detail=%s no_crash=yes\n",
        pe_image_status_name(escaped.status()), escaped.detail());
}

void case_hint()
{
    const std::vector<Pattern> patterns = production_patterns();
    const Fixture fixture = build_image(patterns);
    std::string detail;
    PatternHits hits[5]{};
    scan(raw_view(fixture, detail), patterns, hits);
    const uint32_t scan_rva = kTextRva + kSiteOffsets[1];

    const HintResolution exact = resolve_hint(hits[1], scan_rva);
    expect(exact.status == ScanStatus::found && exact.rva == scan_rva && exact.hint_matched,
        "an exact hint confirms the site");

    const HintResolution off = resolve_hint(hits[1], scan_rva + 1);
    expect(off.status == ScanStatus::found, "one-byte-off hint still resolves");
    expect(off.rva == scan_rva, "it falls back to the scan RVA, not the hint");
    expect(!off.hint_matched, "the off hint is not treated as a match");

    const HintResolution none = resolve_hint(hits[1], 0);
    expect(none.status == ScanStatus::found && none.rva == scan_rva && !none.hint_matched,
        "no hint uses the unique scan");

    const HintResolution distant = resolve_hint(hits[1], 0x9000);
    expect(distant.status == ScanStatus::found && distant.rva == scan_rva, "a distant hint falls back");

    std::printf("  hint=0x%x rva=0x%x matched=%s\n", static_cast<unsigned>(scan_rva + 1),
        static_cast<unsigned>(off.rva), off.hint_matched ? "yes" : "no");
}

// Failure QA: one changed fixed byte must be not_found, never a wrong site.
void case_mutated()
{
    const std::vector<Pattern> patterns = production_patterns();
    Fixture fixture = build_image(patterns);
    fixture.bytes[kTextRva + kSiteOffsets[3] + 2] = 0x74; // U4 "84 C0 75" -> "84 C0 74"
    std::string detail;
    PatternHits hits[5]{};
    scan(raw_view(fixture, detail), patterns, hits);
    expect(hits[3].count == 0, "mutated U4 records no site");
    expect(classify_hits(hits[3]) == ScanStatus::not_found, "mutated U4 is not_found");
    expect(resolve_hint(hits[3], kTextRva + kSiteOffsets[3]).status == ScanStatus::not_found,
        "a hint does not invent a site");
    for (size_t index = 0; index < patterns.size(); ++index) {
        if (index == 3) continue;
        expect(hits[index].count == 1 && hits[index].rva[0] == kTextRva + kSiteOffsets[index],
            "unmutated sites keep their RVAs");
    }
    std::printf("  mutated_u4 status=%s count=%u wrong_site=no\n",
        scan_status_name(classify_hits(hits[3])), static_cast<unsigned>(hits[3].count));
}

} // namespace

int main()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"single-copy-each", case_single_copy},
        {"wildcard-any-value", case_wildcards},
        {"duplicate-ambiguous", case_duplicate},
        {"rdata-not-executable", case_rdata},
        {"truncated-1k-invalid", case_truncated},
        {"hint-one-byte-off", case_hint},
        {"mutated-fixed-byte", case_mutated},
    };
    const unsigned case_count = static_cast<unsigned>(sizeof(cases) / sizeof(cases[0]));
    unsigned passed = 0;
    for (const Case& entry : cases) {
        try {
            entry.run();
            ++passed;
            std::printf("acceptance=%s result=PASS\n", entry.name);
        } catch (const std::exception& error) {
            std::printf("acceptance=%s result=FAIL detail=%s\n", entry.name, error.what());
        }
    }
    std::printf("checks=%u\n", checks);
    std::printf("scan: %u/%u\n", passed, case_count);
    return passed == case_count ? 0 : 1;
}
