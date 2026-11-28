// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_ext_scan.h"

#include <algorithm>
#include <cstring>

namespace nr::fg::vfg {
namespace {

constexpr uint16_t kMachineAmd64 = 0x8664;
constexpr uint16_t kMagicPe32Plus = 0x020B;
constexpr uint32_t kSectionExecutable = 0x20000000;
constexpr size_t kDosHeaderSize = 0x40;
constexpr size_t kNtHeaderSize = 24;   // signature, file header, optional size
constexpr size_t kSectionHeaderSize = 40;
constexpr size_t kMinOptionalSize = 112; // PE32+ through NumberOfRvaAndSizes
constexpr size_t kMaxOptionalSize = 0x1000;
constexpr uint16_t kMaxSections = 96;
// Only the header page of a mapped module is known to be committed before
// SizeOfImage is parsed; no real image has e_lfanew beyond it.
constexpr size_t kModuleHeaderWindow = 0x1000;

bool read_u16(const uint8_t* data, size_t limit, size_t offset, uint16_t& value) noexcept
{
    if (offset > limit || limit - offset < 2) return false;
    value = static_cast<uint16_t>(data[offset] | (static_cast<uint16_t>(data[offset + 1]) << 8));
    return true;
}

bool read_u32(const uint8_t* data, size_t limit, size_t offset, uint32_t& value) noexcept
{
    if (offset > limit || limit - offset < 4) return false;
    value = static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1]) << 8)
        | (static_cast<uint32_t>(data[offset + 2]) << 16)
        | (static_cast<uint32_t>(data[offset + 3]) << 24);
    return true;
}

bool in_view(size_t offset, size_t length, size_t limit) noexcept
{
    return offset <= limit && length <= limit - offset;
}

bool masked_match(const uint8_t* data, const Pattern& pattern) noexcept
{
    for (size_t index = 0; index < pattern.length; ++index) {
        if (pattern.fixed[index] && data[index] != pattern.bytes[index]) return false;
    }
    return true;
}

} // namespace

const char* pe_image_status_name(PeImageStatus status) noexcept
{
    return status == PeImageStatus::ok ? "ok" : "invalid_image";
}

const char* scan_status_name(ScanStatus status) noexcept
{
    switch (status) {
    case ScanStatus::found:
        return "found";
    case ScanStatus::ambiguous:
        return "ambiguous";
    case ScanStatus::not_found:
    default:
        return "not_found";
    }
}

PeImage PeImage::from_memory(const void* base, size_t size, std::string* detail)
{
    return parse(static_cast<const uint8_t*>(base), size, false, detail);
}

PeImage PeImage::from_module(const void* module_base, std::string* detail)
{
    return parse(static_cast<const uint8_t*>(module_base), 0, true, detail);
}

PeImage PeImage::parse(const uint8_t* base, size_t size, bool mapped, std::string* detail)
{
    PeImage image;
    image.base_ = base;
    const auto reject = [&image, detail](const char* reason) {
        image.status_ = PeImageStatus::invalid_image;
        image.detail_ = reason;
        image.executable_.clear();
        if (detail) *detail = reason;
        return image;
    };

    const size_t header_window = mapped ? kModuleHeaderWindow : size;
    if (!base || header_window < kDosHeaderSize) return reject("truncated");
    if (base[0] != 'M' || base[1] != 'Z') return reject("dos_magic");

    uint32_t nt_offset = 0;
    if (!read_u32(base, header_window, 0x3C, nt_offset) || nt_offset < kDosHeaderSize
        || !in_view(nt_offset, kNtHeaderSize, header_window))
        return reject("nt_offset");
    if (std::memcmp(base + nt_offset, "PE\0\0", 4) != 0) return reject("nt_signature");

    uint16_t machine = 0;
    uint16_t section_count = 0;
    uint16_t optional_size = 0;
    if (!read_u16(base, header_window, nt_offset + 4, machine)
        || !read_u16(base, header_window, nt_offset + 6, section_count)
        || !read_u16(base, header_window, nt_offset + 20, optional_size))
        return reject("file_header");
    if (machine != kMachineAmd64) return reject("machine");
    if (section_count == 0 || section_count > kMaxSections) return reject("section_count");
    if (optional_size < kMinOptionalSize || optional_size > kMaxOptionalSize)
        return reject("optional_header");

    const size_t optional_offset = static_cast<size_t>(nt_offset) + kNtHeaderSize;
    if (!in_view(optional_offset, optional_size, header_window)) return reject("optional_header");

    uint16_t magic = 0;
    uint32_t size_of_image = 0;
    uint32_t size_of_headers = 0;
    if (!read_u16(base, header_window, optional_offset, magic)
        || !read_u32(base, header_window, optional_offset + 56, size_of_image)
        || !read_u32(base, header_window, optional_offset + 60, size_of_headers))
        return reject("optional_header");
    if (magic != kMagicPe32Plus) return reject("optional_magic");
    if (size_of_image == 0 || size_of_headers == 0 || size_of_headers > size_of_image)
        return reject("size_of_image");

    const size_t view = mapped ? static_cast<size_t>(size_of_image) : size;
    image.size_ = view;
    image.size_of_image_ = size_of_image;
    image.size_of_headers_ = size_of_headers;

    const size_t section_table = optional_offset + optional_size;
    const size_t table_size = static_cast<size_t>(section_count) * kSectionHeaderSize;
    if (!in_view(section_table, table_size, header_window) || !in_view(section_table, table_size, view))
        return reject("section_table");

    for (uint16_t index = 0; index < section_count; ++index) {
        const size_t entry = section_table + static_cast<size_t>(index) * kSectionHeaderSize;
        uint32_t virtual_size = 0;
        uint32_t va = 0;
        uint32_t raw_size = 0;
        uint32_t raw_offset = 0;
        uint32_t characteristics = 0;
        if (!read_u32(base, view, entry + 8, virtual_size) || !read_u32(base, view, entry + 12, va)
            || !read_u32(base, view, entry + 16, raw_size)
            || !read_u32(base, view, entry + 20, raw_offset)
            || !read_u32(base, view, entry + 36, characteristics))
            return reject("section_table");
        const uint64_t span = std::max<uint64_t>(virtual_size, raw_size);
        if (static_cast<uint64_t>(va) + span > size_of_image) return reject("section_extent");
        if (!mapped && raw_size != 0 && static_cast<uint64_t>(raw_offset) + raw_size > size)
            return reject("section_extent");
        if ((characteristics & kSectionExecutable) == 0) continue;
        const uint8_t* data = nullptr;
        size_t length = 0;
        if (mapped) {
            data = base + va;
            length = static_cast<size_t>(span);
        } else if (raw_size != 0) {
            data = base + raw_offset;
            length = raw_size;
        }
        if (length != 0) image.executable_.push_back({data, length, va});
    }

    image.status_ = PeImageStatus::ok;
    image.detail_ = "ok";
    if (detail) *detail = "ok";
    return image;
}

bool parse_pattern(std::string_view text, Pattern& out) noexcept
{
    out = Pattern{};
    const auto hex_digit = [](char value) -> int {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    };
    size_t count = 0;
    size_t cursor = 0;
    size_t first_fixed = 0;
    bool have_fixed = false;
    while (cursor < text.size()) {
        if (text[cursor] == ' ') {
            ++cursor;
            continue;
        }
        if (count >= pe_pattern_capacity) return false;
        if (text[cursor] == '?') {
            if (cursor + 1 >= text.size() || text[cursor + 1] != '?') return false;
            cursor += 2;
        } else {
            if (cursor + 1 >= text.size()) return false;
            const int high = hex_digit(text[cursor]);
            const int low = hex_digit(text[cursor + 1]);
            if (high < 0 || low < 0) return false;
            out.fixed[count] = true;
            out.bytes[count] = static_cast<uint8_t>((high << 4) | low);
            if (!have_fixed) {
                have_fixed = true;
                first_fixed = count;
            }
            cursor += 2;
        }
        ++count;
    }
    if (count == 0 || !have_fixed) return false;
    out.length = count;
    out.first_fixed = first_fixed;
    return true;
}

bool pattern_from_spec(const SignatureSpec& spec, Pattern& out) noexcept
{
    if (!parse_pattern(spec.text, out)) return false;
    out.imm_offset = spec.imm_offset;
    return true;
}

bool scan_signatures(const PeImage& image, const Pattern* patterns, size_t pattern_count,
    PatternHits* hits) noexcept
{
    if (pattern_count != 0 && (!patterns || !hits)) return false;
    for (size_t index = 0; index < pattern_count; ++index) hits[index] = PatternHits{};
    if (!image.valid()) return false;

    for (const PeExecRegion& region : image.executable_sections()) {
        for (size_t index = 0; index < pattern_count; ++index) {
            PatternHits& hit = hits[index];
            const Pattern& pattern = patterns[index];
            if (hit.count >= pe_pattern_hit_cap) continue;
            if (pattern.length == 0 || pattern.first_fixed >= pattern.length) continue;
            if (region.size < pattern.length) continue;

            const size_t first = pattern.first_fixed;
            const uint8_t* cursor = region.data + first;
            size_t remaining = region.size - first;
            while (hit.count < pe_pattern_hit_cap && remaining != 0) {
                const void* found = std::memchr(cursor, pattern.bytes[first], remaining);
                if (!found) break;
                const uint8_t* candidate = static_cast<const uint8_t*>(found);
                const size_t start = static_cast<size_t>(candidate - region.data) - first;
                if (start + pattern.length <= region.size
                    && masked_match(region.data + start, pattern)) {
                    hit.rva[hit.count] = region.rva + static_cast<uint32_t>(start);
                    ++hit.count;
                }
                const size_t step = static_cast<size_t>(candidate - cursor) + 1;
                if (step >= remaining) break;
                cursor += step;
                remaining -= step;
            }
        }
    }
    return true;
}

ScanStatus classify_hits(const PatternHits& hits) noexcept
{
    if (hits.count == 0) return ScanStatus::not_found;
    if (hits.count == 1) return ScanStatus::found;
    return ScanStatus::ambiguous;
}

HintResolution resolve_hint(const PatternHits& hits, uint32_t hint_rva) noexcept
{
    HintResolution resolution;
    resolution.status = classify_hits(hits);
    if (resolution.status != ScanStatus::found) return resolution;
    resolution.rva = hits.rva[0];
    resolution.hint_matched = hint_rva != 0 && hint_rva == resolution.rva;
    return resolution;
}

} // namespace nr::fg::vfg
