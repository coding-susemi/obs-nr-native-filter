// SPDX-License-Identifier: GPL-3.0-only
// Read-only identity probe for a XeFG provider image.
//
// The probe maps a supplied libxess_fg.dll as data, validates the DOS/NT
// headers, and reports the build stamp, size and machine, the 16 bytes at each
// of the five reference RVAs, the family identity and the signature scan
// result. It never calls LoadLibrary, never resolves an xefgSwapChain* export,
// never touches libxell, and never writes to the image or to disk.
//
// Exit codes: 0 readable image, 2 missing directory/file, 3 header rejection.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint16_t kMachineAmd64 = 0x8664;
constexpr uint16_t kMagicPe32Plus = 0x020B;
constexpr uint32_t kSectionExecutable = 0x20000000;
constexpr uint32_t kDirectoryResource = 2;
constexpr size_t kDumpBytes = 16;
constexpr size_t kPatternCapacity = 32;
constexpr unsigned long long kScanCountCap = 999;
constexpr uint32_t kFamilyStampPrimary = 0x69CB0F4Du;
constexpr uint32_t kFamilySizePrimary = 0x015ED000u;
constexpr uint32_t kFamilyStampAlternate = 0x6A95ED0Fu;
constexpr uint32_t kFamilySizeAlternate = 0x015D7000u;
constexpr uint32_t kResourceDirectorySize = 16;
constexpr uint32_t kResourceEntrySize = 8;
constexpr uint32_t kResourceTypeVersion = 16;

// The reference RVA of each site is the patch offset, which trails the
// signature start by the documented shift. The expected bytes are the
// unpatched instruction sequence at the site; "??" is a wildcard immediate or
// displacement.
struct SiteSpec {
    const char* id;
    uint32_t rva;
    const char* signature;
    const char* expected;
};

constexpr SiteSpec kSites[] = {
    {"U1", 0x20DA4Fu, "84 C0 0F 85 ?? ?? ?? ?? 83 FB 01", "0F 85 ?? ?? ?? ??"},
    {"U2", 0x1A5DE4u, "80 79 4D 00 74 ?? 80 79 64 00 74 03 B0 01 C3", "74 ??"},
    {"U3", 0x1A517Du, "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 BB ?? 00 00 00",
        "BB ?? 00 00 00"},
    {"U4", 0x1A45C2u, "84 C0 75 ?? C7 87 6C 01 00 00 ?? 00 00 00",
        "C7 87 6C 01 00 00 ?? 00 00 00"},
    {"U5", 0x20973Bu, "B8 ?? 00 00 00 89 47 20 33 C0", "B8 ?? 00 00 00 89 47 20 33 C0"},
};

struct Pattern {
    uint8_t bytes[kPatternCapacity]{};
    bool fixed[kPatternCapacity]{};
    size_t length = 0;
};

int hex_digit(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool parse_pattern(const char* text, Pattern& out)
{
    size_t count = 0;
    const char* cursor = text;
    while (*cursor) {
        while (*cursor == ' ') ++cursor;
        if (!*cursor) break;
        if (count >= kPatternCapacity) return false;
        if (cursor[0] == '?' && cursor[1] == '?') {
            out.fixed[count] = false;
            out.bytes[count] = 0;
            cursor += 2;
        } else {
            const int high = hex_digit(cursor[0]);
            const int low = hex_digit(cursor[1]);
            if (high < 0 || low < 0) return false;
            out.fixed[count] = true;
            out.bytes[count] = static_cast<uint8_t>((high << 4) | low);
            cursor += 2;
        }
        ++count;
    }
    out.length = count;
    return count > 0;
}

struct Section {
    uint32_t va = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_size = 0;
    uint32_t raw_offset = 0;
    uint32_t characteristics = 0;
};

// One read-only mapping of the provider image. Header parsing and every scan
// reads this view only; nothing is loaded as a module.
class Image {
public:
    Image() = default;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    ~Image()
    {
        if (view_) UnmapViewOfFile(view_);
        if (mapping_) CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    bool map(const std::wstring& path, std::string& error)
    {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            error = "open";
            return false;
        }
        LARGE_INTEGER length{};
        if (!GetFileSizeEx(file_, &length) || length.QuadPart <= 0) {
            error = "empty";
            return false;
        }
        if (static_cast<unsigned long long>(length.QuadPart) > 0xFFFFFFFFull) {
            error = "size";
            return false;
        }
        size_ = static_cast<size_t>(length.QuadPart);
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping_) {
            error = "map";
            return false;
        }
        view_ = static_cast<const uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
        if (!view_) {
            error = "view";
            return false;
        }
        base_ = view_;
        return true;
    }

    bool parse(std::string& error)
    {
        if (size_ < 0x40) return fail(error, "too_small");
        if (base_[0] != 'M' || base_[1] != 'Z') return fail(error, "dos_magic");
        uint32_t nt_offset = 0;
        if (!read_u32(0x3C, nt_offset)) return fail(error, "dos_header");
        if (nt_offset < 0x40) return fail(error, "nt_offset");
        if (!in_bounds(nt_offset, 24)) return fail(error, "nt_offset");
        if (std::memcmp(base_ + nt_offset, "PE\0\0", 4) != 0) return fail(error, "nt_signature");

        uint16_t machine = 0;
        uint16_t section_count = 0;
        uint16_t optional_size = 0;
        uint32_t stamp = 0;
        if (!read_u16(nt_offset + 4, machine) || !read_u16(nt_offset + 6, section_count)
            || !read_u32(nt_offset + 8, stamp) || !read_u16(nt_offset + 20, optional_size))
            return fail(error, "file_header");
        stamp_ = stamp;
        if (machine != kMachineAmd64) return fail(error, "machine");
        if (section_count == 0 || section_count > 96) return fail(error, "section_count");

        const size_t optional_offset = static_cast<size_t>(nt_offset) + 24;
        if (!in_bounds(optional_offset, optional_size)) return fail(error, "optional_header");
        if (optional_size < 112) return fail(error, "optional_header");

        uint16_t magic = 0;
        if (!read_u16(optional_offset, magic)) return fail(error, "optional_header");
        if (magic != kMagicPe32Plus) return fail(error, "optional_magic");

        uint32_t size_of_headers = 0;
        uint32_t size_of_image = 0;
        if (!read_u32(optional_offset + 60, size_of_headers)
            || !read_u32(optional_offset + 56, size_of_image))
            return fail(error, "optional_header");
        if (size_of_headers == 0 || size_of_headers > size_) return fail(error, "size_of_headers");
        if (size_of_image == 0) return fail(error, "size_of_image");
        size_of_headers_ = size_of_headers;
        size_of_image_ = size_of_image;
        machine_ = machine;

        const size_t section_offset = optional_offset + optional_size;
        const size_t table_size = static_cast<size_t>(section_count) * 40;
        if (!in_bounds(section_offset, table_size)) return fail(error, "section_table");

        uint64_t max_va_end = 0;
        for (size_t index = 0; index < section_count; ++index) {
            const size_t entry = section_offset + index * 40;
            Section section;
            uint32_t virtual_size = 0;
            uint32_t characteristics = 0;
            if (!read_u32(entry + 8, virtual_size) || !read_u32(entry + 12, section.va)
                || !read_u32(entry + 16, section.raw_size) || !read_u32(entry + 20, section.raw_offset)
                || !read_u32(entry + 36, characteristics))
                return fail(error, "section_table");
            section.virtual_size = virtual_size;
            section.characteristics = characteristics;
            if (section.raw_size != 0) {
                if (static_cast<uint64_t>(section.raw_offset) + section.raw_size > size_)
                    return fail(error, "section_extent");
            }
            const uint64_t span = std::max<uint64_t>(section.virtual_size, section.raw_size);
            max_va_end = std::max<uint64_t>(max_va_end, static_cast<uint64_t>(section.va) + span);
            sections_.push_back(section);
        }
        if (max_va_end > size_of_image_) return fail(error, "size_of_image");

        // Resource directory index 2 (RT_VERSION) is the only capability the
        // image can report without being loaded.
        uint32_t resource_rva = 0;
        uint32_t resource_size = 0;
        const size_t directories = optional_offset + 112;
        if (optional_size >= 112 + (kDirectoryResource + 1) * 8
            && in_bounds(directories + kDirectoryResource * 8, 8)) {
            uint32_t directory_rva = 0;
            if (read_u32(directories + kDirectoryResource * 8, directory_rva)
                && read_u32(directories + kDirectoryResource * 8 + 4, resource_size)
                && directory_rva != 0 && resource_size != 0) {
                const uint8_t* directory = ptr(directory_rva, resource_size);
                if (directory) {
                    resource_rva = directory_rva;
                    resource_size_ = resource_size;
                }
            }
        }
        resource_rva_ = resource_rva;
        return true;
    }

    bool fail(std::string& error, const char* reason)
    {
        error = reason;
        return false;
    }

    bool in_bounds(size_t offset, size_t length) const
    {
        return offset <= size_ && length <= size_ - offset;
    }

    bool read_u16(size_t offset, uint16_t& value) const
    {
        const uint8_t* data = ptr_at(offset, 2);
        if (!data) return false;
        value = static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
        return true;
    }

    bool read_u32(size_t offset, uint32_t& value) const
    {
        const uint8_t* data = ptr_at(offset, 4);
        if (!data) return false;
        value = static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8)
            | (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
        return true;
    }

    const uint8_t* ptr_at(size_t offset, size_t length) const
    {
        if (!in_bounds(offset, length)) return nullptr;
        return base_ + offset;
    }

    // Translates an RVA to a file offset when (and only when) the requested
    // bytes are backed by raw file data.
    bool offset_of(uint32_t rva, size_t length, size_t& offset) const
    {
        if (rva < size_of_headers_) {
            if (!in_bounds(rva, length)) return false;
            offset = rva;
            return true;
        }
        for (const Section& section : sections_) {
            if (rva < section.va) continue;
            const uint64_t delta = static_cast<uint64_t>(rva) - section.va;
            const uint64_t span = std::max<uint64_t>(section.virtual_size, section.raw_size);
            if (delta >= span) continue;
            if (delta + length > section.raw_size) return false;
            const uint64_t file_offset = static_cast<uint64_t>(section.raw_offset) + delta;
            if (file_offset + length > size_) return false;
            offset = static_cast<size_t>(file_offset);
            return true;
        }
        return false;
    }

    const uint8_t* ptr(uint32_t rva, size_t length) const
    {
        size_t offset = 0;
        if (!offset_of(rva, length, offset)) return nullptr;
        return base_ + offset;
    }

    size_t size() const { return size_; }
    uint32_t stamp() const { return stamp_; }
    uint32_t size_of_image() const { return size_of_image_; }
    uint16_t machine() const { return machine_; }
    uint32_t size_of_headers() const { return size_of_headers_; }
    const std::vector<Section>& sections() const { return sections_; }
    const uint8_t* base() const { return base_; }
    uint32_t resource_rva() const { return resource_rva_; }
    uint32_t resource_size() const { return resource_size_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    const uint8_t* view_ = nullptr;
    const uint8_t* base_ = nullptr;
    size_t size_ = 0;
    uint32_t stamp_ = 0;
    uint16_t machine_ = 0;
    uint32_t size_of_headers_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t resource_rva_ = 0;
    uint32_t resource_size_ = 0;
    std::vector<Section> sections_;
};

struct Capability {
    bool available = false;
    uint32_t file_ms = 0;
    uint32_t file_ls = 0;
    uint32_t product_ms = 0;
    uint32_t product_ls = 0;
};

bool read_u16_in(const uint8_t* data, size_t size, size_t offset, uint16_t& value)
{
    if (offset > size || size - offset < 2) return false;
    value = static_cast<uint16_t>(data[offset] | (static_cast<uint16_t>(data[offset + 1]) << 8));
    return true;
}

bool read_u32_in(const uint8_t* data, size_t size, size_t offset, uint32_t& value)
{
    if (offset > size || size - offset < 4) return false;
    value = static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1]) << 8)
        | (static_cast<uint32_t>(data[offset + 2]) << 16)
        | (static_cast<uint32_t>(data[offset + 3]) << 24);
    return true;
}

struct ResourceEntry {
    uint32_t name_or_id = 0;
    uint32_t offset_to_data = 0;
};

bool read_resource_directory(const uint8_t* root, size_t root_size, uint32_t directory_offset,
    std::vector<ResourceEntry>& entries)
{
    uint16_t named = 0;
    uint16_t ids = 0;
    if (!read_u16_in(root, root_size, directory_offset + 12, named)
        || !read_u16_in(root, root_size, directory_offset + 14, ids))
        return false;
    const uint32_t total = static_cast<uint32_t>(named) + ids;
    if (total > 4096) return false;
    const uint64_t end = static_cast<uint64_t>(directory_offset) + kResourceDirectorySize
        + static_cast<uint64_t>(total) * kResourceEntrySize;
    if (end > root_size) return false;
    for (uint32_t index = 0; index < total; ++index) {
        const size_t entry = static_cast<size_t>(directory_offset) + kResourceDirectorySize
            + static_cast<size_t>(index) * kResourceEntrySize;
        ResourceEntry value;
        if (!read_u32_in(root, root_size, entry, value.name_or_id)
            || !read_u32_in(root, root_size, entry + 4, value.offset_to_data))
            return false;
        entries.push_back(value);
    }
    return true;
}

bool find_version_data(const Image& image, uint32_t& rva, uint32_t& size)
{
    const uint8_t* root = image.ptr(image.resource_rva(), image.resource_size());
    if (!root || image.resource_size() < kResourceDirectorySize) return false;
    const size_t root_size = image.resource_size();
    uint32_t directory_offset = 0;
    for (int level = 0; level < 3; ++level) {
        std::vector<ResourceEntry> entries;
        if (!read_resource_directory(root, root_size, directory_offset, entries) || entries.empty())
            return false;
        const ResourceEntry* pick = nullptr;
        for (const ResourceEntry& entry : entries) {
            if ((entry.name_or_id & 0x80000000u) != 0) continue; // named entry
            if (level == 0 && entry.name_or_id != kResourceTypeVersion) continue;
            pick = &entry;
            break;
        }
        if (!pick) return false;
        if ((pick->offset_to_data & 0x80000000u) != 0) {
            if (level == 2) return false;
            directory_offset = pick->offset_to_data & 0x7FFFFFFFu;
            continue;
        }
        if (level < 1) return false;
        if (!read_u32_in(root, root_size, pick->offset_to_data, rva)
            || !read_u32_in(root, root_size, pick->offset_to_data + 4, size))
            return false;
        return rva != 0 && size != 0;
    }
    return false;
}

bool read_capability(const Image& image, Capability& capability)
{
    uint32_t rva = 0;
    uint32_t size = 0;
    if (!find_version_data(image, rva, size) || size < 92) return false;
    const uint8_t* info = image.ptr(rva, size);
    if (!info) return false;

    uint16_t length = 0;
    uint16_t value_length = 0;
    uint16_t type = 0;
    if (!read_u16_in(info, size, 0, length) || !read_u16_in(info, size, 2, value_length)
        || !read_u16_in(info, size, 4, type))
        return false;
    if (length < 92 || type != 0 || value_length == 0) return false;
    const size_t limit = std::min<size_t>(length, size);
    if (limit < 92) return false;
    static const wchar_t kKey[] = L"VS_VERSION_INFO";
    if (limit < 6 + sizeof(kKey) || std::memcmp(info + 6, kKey, sizeof(kKey)) != 0) return false;

    const size_t fixed_offset = (6 + sizeof(kKey) + 3) & ~size_t{3};
    if (fixed_offset + 52 > limit) return false;
    uint32_t signature = 0;
    if (!read_u32_in(info, limit, fixed_offset, signature) || signature != 0xFEEF04BDu)
        return false;
    if (!read_u32_in(info, limit, fixed_offset + 8, capability.file_ms)
        || !read_u32_in(info, limit, fixed_offset + 12, capability.file_ls)
        || !read_u32_in(info, limit, fixed_offset + 16, capability.product_ms)
        || !read_u32_in(info, limit, fixed_offset + 20, capability.product_ls))
        return false;
    capability.available = true;
    return true;
}

unsigned long long scan_pattern(const Image& image, const Pattern& pattern)
{
    if (pattern.length == 0) return 0;
    size_t first = 0;
    while (first < pattern.length && !pattern.fixed[first]) ++first;
    if (first == pattern.length) return 0;

    unsigned long long count = 0;
    for (const Section& section : image.sections()) {
        if ((section.characteristics & kSectionExecutable) == 0) continue;
        if (section.raw_size == 0) continue;
        if (static_cast<uint64_t>(section.raw_offset) + section.raw_size > image.size()) continue;
        const size_t length = section.raw_size;
        if (length < pattern.length) continue;
        const uint8_t* data = image.base() + section.raw_offset;
        const size_t limit = length - pattern.length;
        for (size_t position = 0; position <= limit; ++position) {
            if (data[position + first] != pattern.bytes[first]) continue;
            bool matched = true;
            for (size_t index = 0; index < pattern.length; ++index) {
                if (pattern.fixed[index] && data[position + index] != pattern.bytes[index]) {
                    matched = false;
                    break;
                }
            }
            if (!matched) continue;
            ++count;
            if (count >= kScanCountCap) return count;
        }
    }
    return count;
}

void print_site(const Image& image, const SiteSpec& site, const Pattern& signature,
    const Pattern& expected)
{
    const bool readable = image.ptr(site.rva, kDumpBytes) != nullptr;
    const uint8_t* view = readable ? image.ptr(site.rva, kDumpBytes) : nullptr;
    bool matched = false;
    if (readable) {
        const uint8_t* site_bytes = image.ptr(site.rva, expected.length);
        if (site_bytes) {
            matched = true;
            for (size_t index = 0; index < expected.length; ++index) {
                if (expected.fixed[index] && site_bytes[index] != expected.bytes[index]) {
                    matched = false;
                    break;
                }
            }
        }
    }
    const unsigned long long hits = scan_pattern(image, signature);

    std::printf("site=%s rva=0x%x match=%s bounds=%s bytes=", site.id, static_cast<unsigned>(site.rva),
        matched ? "yes" : "no", readable ? "in_image" : "outside_image");
    if (view) {
        for (size_t index = 0; index < kDumpBytes; ++index) {
            std::printf("%s%02x", index == 0 ? "" : " ", static_cast<unsigned>(view[index]));
        }
    } else {
        std::printf("unavailable");
    }
    if (hits == 0) {
        std::printf(" scan=no\n");
    } else {
        std::printf(" scan=yes count=%llu%s\n", hits, hits >= kScanCountCap ? "+" : "");
    }
}

int run(const std::wstring& argument)
{
    DWORD attributes = GetFileAttributesW(argument.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        std::printf("event=xefg_probe reason=missing path=%ls err=%lu\n", argument.c_str(),
            static_cast<unsigned long>(GetLastError()));
        return 2;
    }
    std::wstring path = argument;
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if (!path.empty() && path.back() != L'\\' && path.back() != L'/') path += L'\\';
        path += L"libxess_fg.dll";
        attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            std::printf("event=xefg_probe reason=missing path=%ls\n", path.c_str());
            return 2;
        }
    }

    Image image;
    std::string error;
    if (!image.map(path, error)) {
        if (error == "empty") {
            std::printf("event=xefg_probe reason=headers detail=empty bytes=0\n");
            return 3;
        }
        std::printf("event=xefg_probe reason=unreadable path=%ls detail=%s err=%lu\n", path.c_str(),
            error.c_str(), static_cast<unsigned long>(GetLastError()));
        return 2;
    }
    if (!image.parse(error)) {
        std::printf("event=xefg_probe reason=headers detail=%s bytes=%llu\n", error.c_str(),
            static_cast<unsigned long long>(image.size()));
        return 3;
    }

    std::printf("event=xefg_probe stamp=0x%08x size=0x%x machine=0x%x\n",
        static_cast<unsigned>(image.stamp()), static_cast<unsigned>(image.size_of_image()),
        static_cast<unsigned>(image.machine()));

    if (image.stamp() == kFamilyStampPrimary && image.size_of_image() == kFamilySizePrimary) {
        std::printf("family=fg78 layout=reference\n");
    } else if (image.stamp() == kFamilyStampAlternate
        && image.size_of_image() == kFamilySizeAlternate) {
        std::printf("family=fg95 layout=alternate\n");
    } else {
        std::printf("family=unknown\n");
    }
    std::printf("image=libxess_fg.dll path=%ls file_size=0x%llx sections=%llu\n", path.c_str(),
        static_cast<unsigned long long>(image.size()),
        static_cast<unsigned long long>(image.sections().size()));

    Capability capability;
    if (read_capability(image, capability)) {
        std::printf("reported_capability=file_version=%u.%u.%u.%u product_version=%u.%u.%u.%u "
                    "source=version_resource\n",
            static_cast<unsigned>(capability.file_ms >> 16),
            static_cast<unsigned>(capability.file_ms & 0xFFFFu),
            static_cast<unsigned>(capability.file_ls >> 16),
            static_cast<unsigned>(capability.file_ls & 0xFFFFu),
            static_cast<unsigned>(capability.product_ms >> 16),
            static_cast<unsigned>(capability.product_ms & 0xFFFFu),
            static_cast<unsigned>(capability.product_ls >> 16),
            static_cast<unsigned>(capability.product_ls & 0xFFFFu));
    } else {
        std::printf("reported_capability=unknown reason=offline_image\n");
    }

    for (const SiteSpec& site : kSites) {
        Pattern signature;
        Pattern expected;
        if (!parse_pattern(site.signature, signature) || !parse_pattern(site.expected, expected))
            return 3;
        print_site(image, site, signature, expected);
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) {
        std::printf("event=xefg_probe reason=missing detail=usage "
                    "usage=xefg_ext_identity_probe <directory-or-dll>\n");
        return 2;
    }
    return run(std::wstring(argv[1]));
}
