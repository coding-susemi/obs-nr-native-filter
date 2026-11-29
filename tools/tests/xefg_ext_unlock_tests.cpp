// SPDX-License-Identifier: GPL-3.0-only
// Version-gated XeFG unlock contract tests.
//
// Every case loads a fresh copy of the xefg_mock_fg_ext fixture, which carries
// the fg78 build identity in its NT headers and the five reference patch sites
// at their exact RVAs inside its own .text. The installer therefore resolves,
// stages and writes a real mapped image; no production provider is touched.
// Nine cases cover the acceptance clauses: the 5/5 install with the session
// ceiling, the derived capability report, confirm() rolling back when the
// provider report stays unchanged, a corrupted U4, a duplicated U2
// signature, the fg95 stamp, the N=1 refusal, the XeFg-only process owner
// (wrong backend, ignored XeMfg path, rollback), and destruction without
// calling rollback (restoring the mapped image and releasing the claim). The
// rollback, corrupted, repeated, and destruction-path cases also prove the
// image is byte-identical to its pre-install snapshot.
#include "xefg_ext_unlock.h"

#include <windows.h>
#include <bcrypt.h>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../src/fg/fg_vfg_session.h"
#include "xess_fg/xefg_swapchain.h"

using namespace nr::fg::vfg;

namespace {

unsigned checks = 0;

void expect(bool value, const char* message)
{
    ++checks;
    if (!value) throw std::runtime_error(message);
}

std::wstring g_fixture_source;

// ---------------------------------------------------------------------------
// File and module helpers.

std::vector<uint8_t> read_file(const std::wstring& path)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("open fixture");
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart <= 0) {
        CloseHandle(file);
        throw std::runtime_error("fixture size");
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(length.QuadPart));
    DWORD read = 0;
    const bool ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)
        && read == bytes.size();
    CloseHandle(file);
    if (!ok) throw std::runtime_error("read fixture");
    return bytes;
}

std::string sha256_hex(const std::vector<uint8_t>& bytes)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        throw std::runtime_error("sha256 provider");
    std::vector<uint8_t> object(4096);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, object.data(), static_cast<ULONG>(object.size()), nullptr,
            0, 0) != 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        throw std::runtime_error("sha256 create");
    }
    uint8_t digest[32]{};
    const bool ok = BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()),
                        static_cast<ULONG>(bytes.size()), 0) == 0
        && BCryptFinishHash(hash, digest, sizeof digest, 0) == 0;
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) throw std::runtime_error("sha256 hash");
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof digest * 2);
    for (const uint8_t byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

std::wstring make_copy()
{
    wchar_t directory[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, directory)) throw std::runtime_error("temp path");
    wchar_t path[MAX_PATH]{};
    if (!GetTempFileNameW(directory, L"xfu", 0, path)) throw std::runtime_error("temp name");
    if (!CopyFileW(g_fixture_source.c_str(), path, FALSE)) throw std::runtime_error("copy fixture");
    return path;
}

struct FixtureModule {
    std::wstring path;
    HMODULE module = nullptr;

    ~FixtureModule()
    {
        if (module != nullptr) FreeLibrary(module);
        if (!path.empty()) DeleteFileW(path.c_str());
    }
    FixtureModule(const FixtureModule&) = delete;
    FixtureModule& operator=(const FixtureModule&) = delete;
    FixtureModule(FixtureModule&& other) noexcept : path(std::move(other.path)), module(other.module)
    {
        other.module = nullptr;
        other.path.clear();
    }
    FixtureModule() = default;
};

FixtureModule load_fresh()
{
    FixtureModule fixture;
    fixture.path = make_copy();
    fixture.module = LoadLibraryW(fixture.path.c_str());
    if (fixture.module == nullptr)
        throw std::runtime_error("LoadLibraryW failed for the ext fixture");
    return fixture;
}

const uint8_t* module_bytes(HMODULE module)
{
    return reinterpret_cast<const uint8_t*>(module);
}

uint32_t read_le32(const uint8_t* data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8)
        | (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void put_le32(uint8_t* data, uint32_t value)
{
    data[0] = static_cast<uint8_t>(value);
    data[1] = static_cast<uint8_t>(value >> 8);
    data[2] = static_cast<uint8_t>(value >> 16);
    data[3] = static_cast<uint8_t>(value >> 24);
}

// The only way a test changes the fixture's code or header page: the same
// protection swap the real writer uses, restoring the observed protection.
void poke(HMODULE module, uint32_t rva, const std::vector<uint8_t>& bytes)
{
    uint8_t* target = const_cast<uint8_t*>(module_bytes(module)) + rva;
    DWORD previous = 0;
    expect(VirtualProtect(target, bytes.size(), PAGE_EXECUTE_READWRITE, &previous) != 0,
        "poke obtains PAGE_EXECUTE_READWRITE");
    std::memcpy(target, bytes.data(), bytes.size());
    FlushInstructionCache(GetCurrentProcess(), target, bytes.size());
    DWORD ignored = 0;
    expect(VirtualProtect(target, bytes.size(), previous, &ignored) != 0, "poke restores protection");
}

// Rewrite the mapped NT headers so install() sees a different provider build.
void patch_identity(HMODULE module, uint32_t stamp, uint32_t size_of_image)
{
    uint8_t* image = const_cast<uint8_t*>(module_bytes(module));
    const uint32_t nt = read_le32(image + 0x3C);
    expect(std::memcmp(image + nt, "PE\0\0", 4) == 0, "fixture has an NT signature");
    const uint32_t optional = nt + 24;
    DWORD previous = 0;
    expect(VirtualProtect(image, 0x1000, PAGE_READWRITE, &previous) != 0,
        "header page is writable");
    put_le32(image + nt + 8, stamp);
    put_le32(image + optional + 56, size_of_image);
    DWORD ignored = 0;
    expect(VirtualProtect(image, 0x1000, previous, &ignored) != 0, "header page restored");
}

using GetPropertiesFn = xefg_swapchain_result_t (*)(xefg_swapchain_handle_t,
    xefg_swapchain_properties_t*);

uint32_t reported_max(HMODULE module)
{
    const auto get_properties = std::bit_cast<GetPropertiesFn>(
        GetProcAddress(module, "xefgSwapChainGetProperties"));
    expect(get_properties != nullptr, "fixture exports xefgSwapChainGetProperties");
    xefg_swapchain_properties_t properties{};
    expect(get_properties(nullptr, &properties) == XEFG_SWAPCHAIN_RESULT_SUCCESS,
        "GetProperties succeeds");
    return properties.maxSupportedInterpolations;
}

// Every executable byte of the mapped image, keyed by RVA.
struct ImageSnapshot {
    std::vector<uint32_t> rvas;
    std::vector<Bytes> bytes;
};

ImageSnapshot snapshot_image(HMODULE module)
{
    std::string detail;
    const PeImage image = PeImage::from_module(module, &detail);
    expect(image.valid(), "fixture image parses");
    ImageSnapshot snapshot;
    for (const PeExecRegion& region : image.executable_sections()) {
        snapshot.rvas.push_back(region.rva);
        snapshot.bytes.emplace_back(region.data, region.data + region.size);
    }
    expect(!snapshot.bytes.empty(), "fixture has an executable section");
    return snapshot;
}

bool image_identical(HMODULE module, const ImageSnapshot& snapshot)
{
    std::string detail;
    const PeImage image = PeImage::from_module(module, &detail);
    if (!image.valid()) return false;
    const auto& regions = image.executable_sections();
    if (regions.size() != snapshot.rvas.size()) return false;
    for (size_t index = 0; index < regions.size(); ++index) {
        if (regions[index].rva != snapshot.rvas[index]) return false;
        if (regions[index].size != snapshot.bytes[index].size()) return false;
        if (std::memcmp(regions[index].data, snapshot.bytes[index].data(),
                snapshot.bytes[index].size())
            != 0)
            return false;
    }
    return true;
}

std::string snapshot_sha256(const ImageSnapshot& snapshot)
{
    std::vector<uint8_t> flat;
    for (size_t index = 0; index < snapshot.bytes.size(); ++index) {
        const uint32_t rva = snapshot.rvas[index];
        flat.push_back(static_cast<uint8_t>(rva));
        flat.push_back(static_cast<uint8_t>(rva >> 8));
        flat.push_back(static_cast<uint8_t>(rva >> 16));
        flat.push_back(static_cast<uint8_t>(rva >> 24));
        flat.insert(flat.end(), snapshot.bytes[index].begin(), snapshot.bytes[index].end());
    }
    return sha256_hex(flat);
}

const ProviderFamily* fg78_family()
{
    return find_provider_family(0x69CB0F4Du, 0x015ED000u);
}

Bytes patched_replacement(const UnlockPatch& patch)
{
    Bytes replacement(patch.replacement, patch.replacement + patch.size);
    if (patch.imm_offset >= 0) put_le32(replacement.data() + patch.imm_offset, xe_fg_session_ceiling);
    return replacement;
}

void print_report(const char* name, const UnlockReport& report)
{
    std::printf(
        "  case=%s applied=%s family=%s buildKnown=%s sites=%u reason=%s\n", name,
        report.applied ? "true" : "false", report.family, report.buildKnown ? "true" : "false",
        static_cast<unsigned>(report.sites), report.reason);
}

// A scratch log the unlock writes to; text() reads it back through the same
// handle so the assertion sees every line the install emitted.
struct TempLog {
    std::wstring path;
    FILE* file{};
    TempLog()
    {
        wchar_t directory[MAX_PATH]{};
        wchar_t name[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, directory) || !GetTempFileNameW(directory, L"xfl", 0, name))
            throw std::runtime_error("temp log name");
        path = name;
        if (_wfopen_s(&file, path.c_str(), L"wb+") != 0 || file == nullptr)
            throw std::runtime_error("open temp log");
    }
    ~TempLog()
    {
        if (file != nullptr) std::fclose(file);
        if (!path.empty()) DeleteFileW(path.c_str());
    }
    TempLog(const TempLog&) = delete;
    TempLog& operator=(const TempLog&) = delete;
    std::string text()
    {
        std::fflush(file);
        _fseeki64(file, 0, SEEK_SET);
        std::string out;
        char buffer[512];
        size_t got = 0;
        while ((got = std::fread(buffer, 1, sizeof buffer, file)) > 0) out.append(buffer, got);
        return out;
    }
};

size_t count_occurrences(const std::string& text, const char* needle)
{
    const size_t length = std::strlen(needle);
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + length))
        ++count;
    return count;
}

// ---------------------------------------------------------------------------
// Acceptance cases.

// Correct bytes: five sites apply, the three immediates hold the session
// ceiling (5, not the requested 4), the provider reports the installed value,
// confirm keeps it, and rollback restores the image byte-for-byte.
void case_apply_ceiling()
{
    const ProviderFamily* family = fg78_family();
    expect(family != nullptr && family->unlockable, "family table carries fg78");
    expect(family->patch_count == 5, "fg78 has five patches");
    const uint32_t reference_rvas[5] = {0x20DA4Fu, 0x1A5DE4u, 0x1A517Du, 0x1A45C2u, 0x20973Bu};
    for (size_t index = 0; index < 5; ++index)
        expect(family->patches[index].rva == reference_rvas[index], "patch RVA is the reference");

    FixtureModule fixture = load_fresh();
    const uint8_t* base = module_bytes(fixture.module);
    expect(reported_max(fixture.module) == 3, "stock fixture reports 3");
    expect(!xefg_ext::installed(), "no process owner before the first install");
    const ImageSnapshot before = snapshot_image(fixture.module);

    UnlockSession session;
    const UnlockReport report = session.install(fixture.module, 4);
    print_report("apply-ceiling", report);
    expect(report.applied, "install applies");
    expect(xefg_ext::installed(), "an applied install owns the process");
    expect(report.sites == 5, "five sites installed");
    expect(std::strcmp(report.family, "fg78") == 0, "family is fg78");
    expect(report.buildKnown, "fg78 build is known");
    expect(std::strcmp(report.reason, "ok") == 0, "reason is ok");

    // Read the bytes back out of the mapped image, not just the report struct.
    for (size_t index = 0; index < 5; ++index) {
        const UnlockPatch& patch = family->patches[index];
        const Bytes expected = patched_replacement(patch);
        expect(std::memcmp(base + patch.rva, expected.data(), expected.size()) == 0,
            "replacement is resident at its RVA");
        std::printf("  site=%s rva=0x%x replacement=1", patch.signature->id,
            static_cast<unsigned>(patch.rva));
        if (patch.imm_offset >= 0)
            std::printf(" imm=0x%x", static_cast<unsigned>(patch.imm_offset));
        std::printf("\n");
    }
    expect(read_le32(base + 0x1A517Du + 1) == xe_fg_session_ceiling, "U3+1 holds the ceiling");
    expect(read_le32(base + 0x1A45C2u + 6) == xe_fg_session_ceiling, "U4+6 holds the ceiling");
    expect(read_le32(base + 0x20973Bu + 1) == xe_fg_session_ceiling, "U5+1 holds the ceiling");
    expect(read_le32(base + 0x1A517Du + 1) != 4, "the ceiling is not the requested count");

    const uint32_t derived = reported_max(fixture.module);
    expect(derived == xe_fg_session_ceiling, "provider reports the installed ceiling");
    const UnlockReport confirmed = session.confirm(derived, 6);
    expect(confirmed.applied && std::strcmp(confirmed.reason, "ok") == 0, "confirm keeps the install");

    session.rollback();
    expect(image_identical(fixture.module, before), "rollback restores the image");
    expect(!xefg_ext::installed(), "rollback releases the process owner");
    expect(reported_max(fixture.module) == 3, "report returns to the stock value");
    std::printf("  imm32_ceiling=5 requested=4 derived=%u rollback=identical\n",
        static_cast<unsigned>(derived));
}

// The fixture's capability report is read out of the installed immediate. A
// byte written by hand changes the report; an install moves it to the ceiling.
void case_derived_report()
{
    {
        FixtureModule fixture = load_fresh();
        expect(reported_max(fixture.module) == 3, "stock report starts at 3");
        poke(fixture.module, 0x1A517Du + 1, {0x04, 0x00, 0x00, 0x00});
        expect(reported_max(fixture.module) == 4, "report follows the mapped byte");
        std::printf("  stock=3 hand_written=4 derived=yes\n");
    }
    FixtureModule fixture = load_fresh();
    UnlockSession session;
    expect(session.install(fixture.module, 6).applied, "install for the derived report");
    const uint32_t derived = reported_max(fixture.module);
    expect(derived == xe_fg_session_ceiling, "reports the installed ceiling, not a constant");
    expect(derived == read_le32(module_bytes(fixture.module) + 0x1A517Du + 1),
        "report equals the mapped immediate");
    session.rollback();
    std::printf("  installed=%u report=%u report_equals_memory=yes\n",
        static_cast<unsigned>(xe_fg_session_ceiling), static_cast<unsigned>(derived));
}

// A corrupted U4 (inside the signature wildcard, outside the expected bytes):
// byte_mismatch, zero sites, and the image is byte-identical to the snapshot.
void case_corrupted_u4()
{
    FixtureModule fixture = load_fresh();
    const wchar_t* path = fixture.path.c_str();
    const std::string file_before = sha256_hex(read_file(path));
    poke(fixture.module, 0x1A45C2u + 9, {0x7F});
    const ImageSnapshot before = snapshot_image(fixture.module);

    UnlockSession session;
    const UnlockReport report = session.install(fixture.module, 4);
    print_report("corrupted-u4", report);
    expect(!report.applied, "corrupted U4 does not apply");
    expect(report.sites == 0, "no site installed");
    expect(std::strcmp(report.reason, "byte_mismatch") == 0, "reason is byte_mismatch");
    expect(image_identical(fixture.module, before), "image is byte-identical to the snapshot");
    const std::string file_after = sha256_hex(read_file(path));
    expect(file_before == file_after, "fixture file is byte-identical");
    std::printf("  sha256_before=%s\n  sha256_after =%s\n  diff=zero\n", file_before.c_str(),
        file_after.c_str());
}

// A second copy of the U2 signature anywhere in .text: ambiguous, no writes.
void case_duplicate_u2()
{
    FixtureModule fixture = load_fresh();
    const uint32_t signature_rva = 0x1A5DE4u - 4; // the signature starts four bytes earlier
    const uint8_t* base = module_bytes(fixture.module);
    const std::vector<uint8_t> signature(base + signature_rva, base + signature_rva + 15);
    poke(fixture.module, 0x210000u, signature);
    const ImageSnapshot before = snapshot_image(fixture.module);

    UnlockSession session;
    const UnlockReport report = session.install(fixture.module, 4);
    print_report("duplicate-u2", report);
    expect(!report.applied, "a duplicate does not apply");
    expect(report.sites == 0, "no site installed");
    expect(std::strcmp(report.reason, "ambiguous") == 0, "reason is ambiguous");
    expect(image_identical(fixture.module, before), "duplicate refusal writes nothing");
    std::printf("  duplicate_rva=0x210000 original_rva=0x%x writes=0\n",
        static_cast<unsigned>(signature_rva));
}

// The documented fg95 build: present in the table, refused by name.
void case_unsupported_family()
{
    FixtureModule fixture = load_fresh();
    patch_identity(fixture.module, 0x6A95ED0Fu, 0x015D7000u);
    const ImageSnapshot before = snapshot_image(fixture.module);

    UnlockSession session;
    const UnlockReport report = session.install(fixture.module, 4);
    print_report("unsupported-family", report);
    expect(!report.applied, "fg95 does not apply");
    expect(report.sites == 0, "no site installed");
    expect(std::strcmp(report.family, "fg95") == 0, "family is named fg95");
    expect(report.buildKnown, "the fg95 build is known");
    expect(std::strcmp(report.reason, "unsupported_family") == 0, "reason is unsupported_family");
    expect(image_identical(fixture.module, before), "unknown family writes nothing");
}

// N=1 means stock 2x: refused before a byte is resolved.
void case_count_is_two()
{
    {
        FixtureModule fixture = load_fresh();
        const ImageSnapshot before = snapshot_image(fixture.module);
        UnlockSession session;
        const UnlockReport report = session.install(fixture.module, 1);
        print_report("count-is-two", report);
        expect(!report.applied, "n=1 does not apply");
        expect(report.sites == 0, "no site installed");
        expect(std::strcmp(report.reason, "count_is_two") == 0, "reason is count_is_two");
        expect(image_identical(fixture.module, before), "n=1 writes nothing");
    }
    // n=0 clamps to 1 and is refused the same way.
    FixtureModule fixture = load_fresh();
    UnlockSession session;
    const UnlockReport report = session.install(fixture.module, 0);
    expect(!report.applied && std::strcmp(report.reason, "count_is_two") == 0,
        "n=0 clamps to the count_is_two refusal");
    std::printf("  n=1 reason=count_is_two n=0 clamped=count_is_two writes=0\n");
}

// Ownership is process-local and XeFg-only: a XeMfg session is refused before
// a byte resolves, an empty XeMfg path records nothing, a configured one
// records the ignored slot exactly once per session even on a retry, and a
// rolled-back install clears installed().
void case_owner_scope()
{
    {
        FixtureModule fixture = load_fresh();
        const ImageSnapshot before = snapshot_image(fixture.module);
        expect(!xefg_ext::installed(), "no owner before an install");
        UnlockSession session;
        const UnlockReport report =
            xefg_ext::install(session, Backend::XeMfg, fixture.module, 4, nullptr, nullptr);
        print_report("backend-not-xefg", report);
        expect(!report.applied && report.sites == 0, "a XeMfg session installs nothing");
        expect(std::strcmp(report.reason, "backend_not_xefg") == 0, "reason names the wrong backend");
        expect(image_identical(fixture.module, before), "the wrong backend touches no byte");
        expect(!xefg_ext::installed(), "a refused install owns nothing");
        std::printf("  backend=xemfg applied=0 sites=0 reason=backend_not_xefg writes=0\n");
    }
    {
        FixtureModule fixture = load_fresh();
        TempLog log;
        UnlockSession session;
        const UnlockReport report =
            xefg_ext::install(session, Backend::XeFg, fixture.module, 4, L"", log.file);
        expect(report.applied, "an empty XeMfg path still installs");
        expect(log.text().find("event=xefg_ext_coexist") == std::string::npos,
            "an empty XeMfg path records nothing");
        session.rollback();
        expect(!xefg_ext::installed(), "rollback clears the owner after an empty path");
        std::printf("  xemfg_path=empty coexist_lines=0\n");
    }
    {
        FixtureModule fixture = load_fresh();
        TempLog log;
        UnlockSession session;
        const UnlockReport first = xefg_ext::install(session, Backend::XeFg, fixture.module, 4,
            L"C:\\MFGUnlocker.dll", log.file);
        expect(first.applied, "an XeFg session with an ignored XeMfg path installs");
        expect(xefg_ext::installed(), "an applied install owns the process");
        const UnlockReport again = xefg_ext::install(session, Backend::XeFg, fixture.module, 4,
            L"C:\\MFGUnlocker.dll", log.file);
        expect(again.applied && again.sites == first.sites, "a retry reports the cached install");
        const size_t lines = count_occurrences(log.text(), "event=xefg_ext_coexist xemfg_path_ignored=1\n");
        expect(lines == 1, "the ignored XeMfg slot is recorded exactly once");
        std::printf("  xemfg_path=set coexist_lines=%zu installed=1\n", lines);
        session.rollback();
        expect(!xefg_ext::installed(), "a rolled-back install reports false");
    }
}

// Destroying an applied UnlockSession without calling rollback() (e.g. on an
// error path) must restore the mapped image and release the process claim so
// the image and installed() agree, and a later install still succeeds.
void case_destroy_without_rollback()
{
    FixtureModule fixture = load_fresh();
    expect(!xefg_ext::installed(), "no owner before destruction-path session");
    expect(reported_max(fixture.module) == 3, "stock fixture reports 3 before session");
    const ImageSnapshot before = snapshot_image(fixture.module);
    const std::string sha256_before = snapshot_sha256(before);

    std::string sha256_applied;
    {
        UnlockSession session;
        const UnlockReport report = session.install(fixture.module, 4);
        print_report("destroy-without-rollback", report);
        expect(report.applied && report.sites == 5, "destruction-path install applies");
        expect(xefg_ext::installed(), "applied session holds process claim");
        expect(reported_max(fixture.module) == xe_fg_session_ceiling,
            "applied session raises provider ceiling");
        sha256_applied = snapshot_sha256(snapshot_image(fixture.module));
        expect(sha256_applied != sha256_before, "applied session modifies mapped image");
    }

    const ImageSnapshot after = snapshot_image(fixture.module);
    const std::string sha256_after = snapshot_sha256(after);
    expect(sha256_after == sha256_before, "mapped image sha256 matches pre-session snapshot");
    expect(image_identical(fixture.module, before),
        "destruction without rollback restores mapped image byte-for-byte");
    expect(!xefg_ext::installed(), "destruction without rollback releases process claim");
    expect(reported_max(fixture.module) == 3, "report returns to stock value after destruction");

    {
        UnlockSession next;
        const UnlockReport retry = next.install(fixture.module, 4);
        expect(retry.applied && retry.sites == 5, "later install succeeds after destruction");
        expect(xefg_ext::installed(), "later install acquires process claim");
        expect(reported_max(fixture.module) == xe_fg_session_ceiling,
            "later install raises provider ceiling");
        next.rollback();
    }
    expect(!xefg_ext::installed(), "later session cleanup leaves claim released");
    expect(snapshot_sha256(snapshot_image(fixture.module)) == sha256_before,
        "image remains identical to snapshot after later install and rollback");

    std::printf("  sha256_before =%s\n  sha256_applied=%s\n  sha256_after  =%s\n"
                "  installed_after=false later_install=ok\n",
        sha256_before.c_str(), sha256_applied.c_str(), sha256_after.c_str());
}

// Provider reports the stock ceiling (below configured - 1) after install:
// confirm() must roll back every patch, release the owner claim, report
// applied=false and reason=report_unchanged, and leave the mapped image
// sha256-identical to its pre-install snapshot.
void case_confirm_report_unchanged()
{
    struct EnvVarGuard {
        const wchar_t* name;
        explicit EnvVarGuard(const wchar_t* key, const wchar_t* value) : name(key)
        {
            expect(SetEnvironmentVariableW(name, value) != 0, "set env knob");
        }
        ~EnvVarGuard() { SetEnvironmentVariableW(name, nullptr); }
        EnvVarGuard(const EnvVarGuard&) = delete;
        EnvVarGuard& operator=(const EnvVarGuard&) = delete;
    };

    FixtureModule fixture = load_fresh();
    expect(!xefg_ext::installed(), "no owner before report-unchanged case");
    expect(reported_max(fixture.module) == 3, "stock fixture reports 3 before install");
    const ImageSnapshot before = snapshot_image(fixture.module);
    const std::string sha256_before = snapshot_sha256(before);

    std::string sha256_applied;
    {
        EnvVarGuard report_max(L"OBS_NR_TEST_XESS_REPORT_MAX", L"3");
        UnlockSession session;
        const UnlockReport installed = session.install(fixture.module, 6);
        expect(installed.applied && installed.sites == 5, "install applies before confirm");
        expect(xefg_ext::installed(), "applied install owns the process");
        sha256_applied = snapshot_sha256(snapshot_image(fixture.module));
        expect(sha256_applied != sha256_before, "install modifies mapped image before confirm");

        const uint32_t reported = reported_max(fixture.module);
        expect(reported == 3, "fixture reports stock ceiling 3 while overridden");

        const UnlockReport confirmed = session.confirm(reported, 6);
        print_report("confirm-report-unchanged", confirmed);
        expect(!confirmed.applied, "confirm rolls back when report stays below configured-1");
        expect(confirmed.sites == 0, "rolled-back report clears site count");
        expect(std::strcmp(confirmed.reason, "report_unchanged") == 0,
            "reason is report_unchanged");
        expect(!session.applied(), "session reports not applied after confirm rollback");
        expect(!session.report().applied
                && std::strcmp(session.report().reason, "report_unchanged") == 0,
            "session report retains report_unchanged");
        expect(!xefg_ext::installed(), "confirm rollback releases the process owner claim");
    }

    const ImageSnapshot after = snapshot_image(fixture.module);
    const std::string sha256_after = snapshot_sha256(after);
    expect(sha256_after == sha256_before, "mapped image sha256 matches pre-install snapshot");
    expect(image_identical(fixture.module, before),
        "confirm rollback restores mapped image byte-for-byte");
    expect(reported_max(fixture.module) == 3, "provider reports stock ceiling after rollback");

    std::printf("  sha256_before =%s\n  sha256_applied=%s\n  sha256_after  =%s\n"
                "  reason=report_unchanged applied=false installed=false\n",
        sha256_before.c_str(), sha256_applied.c_str(), sha256_after.c_str());
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: xefg_ext_unlock_tests <xefg_mock_fg_ext.dll>\n");
        return 2;
    }
    {
        const int wide = MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, nullptr, 0);
        if (wide <= 0) return 2;
        g_fixture_source.resize(static_cast<size_t>(wide));
        MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, g_fixture_source.data(), wide);
        while (!g_fixture_source.empty() && g_fixture_source.back() == L'\0')
            g_fixture_source.pop_back();
    }

    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"apply-ceiling", case_apply_ceiling},
        {"derived-report", case_derived_report},
        {"confirm-report-unchanged", case_confirm_report_unchanged},
        {"corrupted-u4", case_corrupted_u4},
        {"duplicate-u2", case_duplicate_u2},
        {"unsupported-family", case_unsupported_family},
        {"count-is-two", case_count_is_two},
        {"owner-scope", case_owner_scope},
        {"destroy-without-rollback", case_destroy_without_rollback},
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
    std::printf("unlock: %u/%u\n", passed, case_count);
    return passed == case_count ? 0 : 1;
}
