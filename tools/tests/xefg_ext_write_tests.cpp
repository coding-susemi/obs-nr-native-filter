// SPDX-License-Identifier: GPL-3.0-only
// Verified byte writer and install transaction contract tests.
//
// Every fixture is a caller-owned VirtualAlloc allocation. Single-page sites are
// committed read-write, filled, then switched to PAGE_EXECUTE_READ exactly like
// a provider's .text; the per-page case spans two pages with PAGE_EXECUTE_READ
// and PAGE_READONLY. No real module is opened, mapped or patched. Eight cases
// cover the writer, a two-site commit, a stage-time expected mismatch, a
// commit-time failure after the second write, the stale-state/malformed
// refusals, per-page protection restore, a failure injected at the
// protection-restore step after the copy, and newest-first rollback order.
//
// The two injected observations interpose the test executable's own
// VirtualProtect import for the duration of one case. That hook lives entirely
// in this file; the production writer has no test seam.
#include "xefg_ext_write.h"

#include <windows.h>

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

constexpr size_t kPageSize = 4096;
constexpr size_t kSiteSize = 8;

Bytes pattern(uint8_t seed, size_t size = kSiteSize)
{
    Bytes bytes(size);
    for (size_t index = 0; index < bytes.size(); ++index)
        bytes[index] = static_cast<uint8_t>(seed + index);
    return bytes;
}

std::string hex(const uint8_t* bytes, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t index = 0; index < size; ++index) {
        out.push_back(digits[bytes[index] >> 4]);
        out.push_back(digits[bytes[index] & 0x0F]);
    }
    return out;
}

DWORD protection_of(const void* address)
{
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof info) != sizeof info) return 0;
    return info.Protect;
}

// A committed page whose bytes are written while it is still PAGE_READWRITE and
// which then behaves like an executable image section.
struct Page {
    void* base = nullptr;

    explicit Page(const Bytes& initial)
    {
        base = VirtualAlloc(nullptr, kPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (base == nullptr) throw std::runtime_error("VirtualAlloc failed");
        std::memcpy(base, initial.data(), initial.size());
        DWORD previous = 0;
        if (!VirtualProtect(base, kPageSize, PAGE_EXECUTE_READ, &previous)) {
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
            throw std::runtime_error("VirtualProtect PAGE_EXECUTE_READ failed");
        }
    }
    ~Page()
    {
        if (base != nullptr) VirtualFree(base, 0, MEM_RELEASE);
    }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    uint8_t* bytes() const { return static_cast<uint8_t*>(base); }
};

// Two pages in one allocation whose protections differ: the first is
// PAGE_EXECUTE_READ, the second is the caller's choice (PAGE_READONLY here).
// The site bytes are placed so the site straddles the page boundary.
struct Span {
    void* base = nullptr;
    Bytes initial;

    Span(const Bytes& bytes, DWORD second_protection) : initial(bytes)
    {
        if (bytes.size() < 2 || bytes.size() % 2 != 0)
            throw std::runtime_error("span needs an even byte count");
        base = VirtualAlloc(nullptr, kPageSize * 2, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (base == nullptr) throw std::runtime_error("VirtualAlloc failed");
        std::memcpy(dst(), initial.data(), initial.size());
        DWORD previous = 0;
        if (!VirtualProtect(base, kPageSize, PAGE_EXECUTE_READ, &previous)
            || !VirtualProtect(second_page(), kPageSize, second_protection, &previous)) {
            VirtualFree(base, 0, MEM_RELEASE);
            base = nullptr;
            throw std::runtime_error("span protection failed");
        }
    }
    ~Span()
    {
        if (base != nullptr) VirtualFree(base, 0, MEM_RELEASE);
    }
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;
    uint8_t* dst() const
    {
        return static_cast<uint8_t*>(base) + kPageSize - initial.size() / 2;
    }
    uint8_t* second_page() const { return static_cast<uint8_t*>(base) + kPageSize; }
};

bool same(const Page& page, const Bytes& bytes)
{
    return std::memcmp(page.base, bytes.data(), bytes.size()) == 0;
}

// The only way a test may change an executable page: the same protection swap
// the writer uses, restoring PAGE_EXECUTE_READ afterwards.
void poke(void* dst, const Bytes& bytes)
{
    DWORD previous = 0;
    expect(VirtualProtect(dst, kPageSize, PAGE_EXECUTE_READWRITE, &previous) != 0,
        "poke obtains PAGE_EXECUTE_READWRITE");
    std::memcpy(dst, bytes.data(), bytes.size());
    DWORD ignored = 0;
    expect(VirtualProtect(dst, kPageSize, previous, &ignored) != 0, "poke restores protection");
}

// --- test-only failure/order observation ------------------------------------
//
// The production writer calls VirtualProtect through this executable's import
// table. Replacing that one slot for a single case lets the test fail exactly
// one protection call (the restore after a copy) or record the call order of a
// rollback, without any hook in the production sources.

using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);

VirtualProtectFn g_real_virtual_protect = nullptr;
bool g_fail_armed = false;
void* g_fail_address = nullptr;
DWORD g_fail_protect = 0;
bool g_failure_fired = false;
bool g_fail2_armed = false;
void* g_fail2_address = nullptr;
DWORD g_fail2_protect = 0;
bool g_failure2_fired = false;
Bytes g_failure_snapshot;
bool g_recording = false;
std::vector<void*> g_sequence;

BOOL WINAPI interposed_virtual_protect(LPVOID address, SIZE_T size, DWORD protect, PDWORD old)
{
    if (g_recording) g_sequence.push_back(address);
    if (g_fail_armed && address == g_fail_address && protect == g_fail_protect) {
        g_fail_armed = false;
        g_failure_fired = true;
        g_recording = true;
        g_failure_snapshot.assign(static_cast<const uint8_t*>(address),
            static_cast<const uint8_t*>(address) + size);
        SetLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    if (g_fail2_armed && address == g_fail2_address && protect == g_fail2_protect) {
        g_fail2_armed = false;
        g_failure2_fired = true;
        SetLastError(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    return g_real_virtual_protect(address, size, protect, old);
}

void** find_virtual_protect_slot()
{
    auto* module = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (module == nullptr) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const IMAGE_DATA_DIRECTORY& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0 || directory.Size == 0) return nullptr;
    const auto* descriptor =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(module + directory.VirtualAddress);
    for (; descriptor->Name != 0; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0) continue;
        const auto* names =
            reinterpret_cast<const IMAGE_THUNK_DATA*>(module + descriptor->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(module + descriptor->FirstThunk);
        for (; names->u1.AddressOfData != 0; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const auto* import =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(module + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(import->Name), "VirtualProtect") == 0)
                return reinterpret_cast<void**>(&slots->u1.Function);
        }
    }
    return nullptr;
}

class ProtectionHook {
public:
    ProtectionHook()
    {
        slot_ = find_virtual_protect_slot();
        if (slot_ == nullptr) return;
        std::memcpy(&real_, slot_, sizeof real_);
        if (real_ == nullptr) return;
        g_real_virtual_protect = real_;
        DWORD previous = 0;
        if (!real_(slot_, sizeof(void*), PAGE_READWRITE, &previous)) return;
        VirtualProtectFn patched = &interposed_virtual_protect;
        std::memcpy(slot_, &patched, sizeof patched);
        DWORD ignored = 0;
        if (!real_(slot_, sizeof(void*), previous, &ignored)) {
            std::memcpy(slot_, &real_, sizeof real_);
            return;
        }
        installed_ = true;
    }
    ~ProtectionHook()
    {
        if (!installed_) return;
        DWORD previous = 0;
        if (!real_(slot_, sizeof(void*), PAGE_READWRITE, &previous)) return;
        std::memcpy(slot_, &real_, sizeof real_);
        DWORD ignored = 0;
        real_(slot_, sizeof(void*), previous, &ignored);
    }
    ProtectionHook(const ProtectionHook&) = delete;
    ProtectionHook& operator=(const ProtectionHook&) = delete;
    bool installed() const { return installed_; }

private:
    void** slot_ = nullptr;
    VirtualProtectFn real_ = nullptr;
    bool installed_ = false;
};

void arm_restore_failure(void* address, DWORD protect)
{
    g_fail_address = address;
    g_fail_protect = protect;
    g_fail_armed = true;
    g_failure_fired = false;
    g_fail2_address = nullptr;
    g_fail2_protect = 0;
    g_fail2_armed = false;
    g_failure2_fired = false;
    g_failure_snapshot.clear();
    g_sequence.clear();
    g_recording = false;
}

void arm_second_failure(void* address, DWORD protect)
{
    g_fail2_address = address;
    g_fail2_protect = protect;
    g_fail2_armed = true;
    g_failure2_fired = false;
}

void begin_recording()
{
    g_sequence.clear();
    g_recording = true;
}

void end_recording()
{
    g_recording = false;
}

int first_recorded(void* address)
{
    for (size_t index = 0; index < g_sequence.size(); ++index) {
        if (g_sequence[index] == address) return static_cast<int>(index);
    }
    return -1;
}

// --- cases ------------------------------------------------------------------

void case_write_verified()
{
    const Bytes original = pattern(0x10);
    const Bytes replacement = pattern(0x80);
    Page page(original);
    expect(protection_of(page.base) == PAGE_EXECUTE_READ, "fixture starts PAGE_EXECUTE_READ");

    bool modified = false;
    expect(write_verified(page.base, replacement.data(), replacement.size(), original.data(),
               &modified)
            && modified,
        "verified write succeeds and reports modified");
    expect(same(page, replacement), "replacement is resident");
    expect(protection_of(page.base) == PAGE_EXECUTE_READ, "write restores PAGE_EXECUTE_READ");

    modified = true;
    expect(!write_verified(page.base, original.data(), original.size(), original.data(), &modified)
            && !modified,
        "a stale expected byte string refuses unmodified");
    expect(same(page, replacement), "a refused write leaves the bytes");
    expect(protection_of(page.base) == PAGE_EXECUTE_READ, "a refused write leaves protection");

    // Malformed input: null target, null replacement, zero size and a size past
    // the committed page may never write or change protection.
    expect(!write_verified(nullptr, replacement.data(), replacement.size(), nullptr),
        "null dst refuses");
    expect(!write_verified(page.base, nullptr, replacement.size(), nullptr),
        "null replacement refuses");
    expect(!write_verified(page.base, replacement.data(), 0, nullptr), "zero size refuses");
    expect(!write_verified(page.base, replacement.data(), kPageSize + 1, nullptr),
        "size past the page refuses");
    expect(same(page, replacement), "malformed input writes nothing");
    expect(protection_of(page.base) == PAGE_EXECUTE_READ, "malformed input keeps protection");
    std::printf("  write=ok protection=PAGE_EXECUTE_READ stale=refused malformed=4/4\n");
}

void case_two_site_commit()
{
    const Bytes original_a = pattern(0x20);
    const Bytes original_b = pattern(0x40);
    const Bytes replacement_a = pattern(0xA0);
    const Bytes replacement_b = pattern(0xC0);
    Page first(original_a);
    Page second(original_b);

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site a stages");
    expect(transaction.stage(second.base, original_b, replacement_b, &ok) && ok, "site b stages");
    expect(transaction.commit(), "two-site commit succeeds");
    expect(transaction.applied(), "applied after commit");
    expect(same(first, replacement_a), "site a holds its replacement");
    expect(same(second, replacement_b), "site b holds its replacement");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ, "site a protection restored");
    expect(protection_of(second.base) == PAGE_EXECUTE_READ, "site b protection restored");

    const Bytes touch = pattern(0x11);
    poke(first.base, touch);
    expect(transaction.commit(), "second commit is an idempotent true");
    expect(same(first, touch), "second commit rewrites nothing");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ, "idempotent commit keeps protection");
    std::printf("  sites=2 applied=yes protection=PAGE_EXECUTE_READ idempotent=yes\n");
}

void case_stage_mismatch()
{
    const Bytes original_a = pattern(0x30);
    const Bytes original_b = pattern(0x50);
    const Bytes replacement_a = pattern(0xB0);
    const Bytes replacement_b = pattern(0xD0);
    Page first(original_a);
    Page second(original_b);

    Transaction transaction;
    bool ok = true;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site zero stages");
    const Bytes wrong = pattern(0xEE);
    expect(!transaction.stage(second.base, wrong, replacement_b, &ok), "differing expected refuses");
    expect(!ok, "the mismatch is reported through ok");
    expect(!transaction.commit(), "commit refuses after a stage mismatch");
    expect(!transaction.applied(), "not applied");
    expect(same(first, original_a), "site zero untouched");
    expect(same(second, original_b), "mismatched site untouched");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ
            && protection_of(second.base) == PAGE_EXECUTE_READ,
        "both protections untouched");
    std::printf("  staged_zero=yes staged_one=refused commit=false site_zero=untouched\n");
}

// Stage three sites, then let the provider-side bytes of the third drift before
// commit. The commit must write the first two, fail at the third before its
// copy, restore both written sites byte-for-byte (newest first) and leave the
// unmodified failing site exactly where the drift put it.
void case_midcommit_rollback()
{
    const Bytes original_a = pattern(0x60);
    const Bytes original_b = pattern(0x70);
    const Bytes original_c = pattern(0x72);
    const Bytes replacement_a = pattern(0xE0);
    const Bytes replacement_b = pattern(0xF0);
    const Bytes replacement_c = pattern(0xF8);
    const Bytes drift = pattern(0x5A);
    Page first(original_a);
    Page second(original_b);
    Page third(original_c);

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site a stages");
    expect(transaction.stage(second.base, original_b, replacement_b, &ok) && ok, "site b stages");
    expect(transaction.stage(third.base, original_c, replacement_c, &ok) && ok, "site c stages");
    poke(third.base, drift);

    expect(!transaction.commit(), "commit fails after the second write");
    expect(!transaction.applied(), "applied is false after the failure");
    expect(same(first, original_a), "first site restored byte-for-byte");
    expect(same(second, original_b), "second site restored byte-for-byte");
    expect(same(third, drift), "unmodified failing site was never clobbered");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ, "first protection restored");
    expect(protection_of(second.base) == PAGE_EXECUTE_READ, "second protection restored");
    expect(protection_of(third.base) == PAGE_EXECUTE_READ, "failing site protection intact");
    std::printf("  site0_captured=%s site0_restored=%s match=yes\n",
        hex(original_a.data(), original_a.size()).c_str(),
        hex(first.bytes(), original_a.size()).c_str());

    expect(transaction.rollback(), "the commit-time rollback completed");
    expect(transaction.rollback(), "rollback stays idempotent and successful");
    expect(same(first, original_a) && same(second, original_b) && same(third, drift),
        "rollback is idempotent");
    expect(!transaction.applied(), "a rolled-back transaction is not applied");
    std::printf("  rollback=idempotent applied=false protections=PAGE_EXECUTE_READ\n");
}

// A failed transaction is consumed: commit() must not replay the surviving
// staged site, and malformed stages must never produce a writable transaction.
void case_stale_state()
{
    const Bytes original_a = pattern(0x81);
    const Bytes original_b = pattern(0x91);
    const Bytes original_c = pattern(0xA1);
    const Bytes replacement_a = pattern(0x01);
    const Bytes replacement_b = pattern(0x02);
    const Bytes replacement_c = pattern(0x03);
    const Bytes drift = pattern(0x44);
    Page first(original_a);
    Page second(original_b);
    Page third(original_c);

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site a stages");
    expect(transaction.stage(second.base, original_b, replacement_b, &ok) && ok, "site b stages");
    expect(transaction.stage(third.base, original_c, replacement_c, &ok) && ok, "site c stages");
    poke(third.base, drift);
    expect(!transaction.commit(), "first commit fails");
    expect(!transaction.commit(), "a second commit refuses");
    expect(same(first, original_a) && same(second, original_b) && same(third, drift),
        "the failed commit is not replayed");
    expect(transaction.rollback(), "rollback after a failed commit is a no-op success");
    expect(same(first, original_a) && same(second, original_b) && same(third, drift),
        "rollback after a failure writes nothing");
    expect(!transaction.applied(), "still not applied");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ
            && protection_of(second.base) == PAGE_EXECUTE_READ
            && protection_of(third.base) == PAGE_EXECUTE_READ,
        "no protection left writable");

    Page page(original_a);
    Transaction malformed;
    ok = true;
    expect(!malformed.stage(nullptr, original_a, replacement_a, &ok) && !ok,
        "null dst stage refuses");
    expect(!malformed.stage(page.base, original_a, Bytes{}, &ok) && !ok,
        "empty replacement stage refuses");
    expect(!malformed.stage(page.base, Bytes(kSiteSize * 2, 0x00), replacement_a, &ok) && !ok,
        "expected-size mismatch stage refuses");
    const Bytes oversized(kPageSize + 1, 0xCC);
    expect(!malformed.stage(page.base, Bytes{}, oversized, &ok) && !ok,
        "size past the page stage refuses");
    expect(!malformed.commit(), "a malformed transaction never commits");
    expect(same(page, original_a), "a malformed transaction writes nothing");
    expect(protection_of(page.base) == PAGE_EXECUTE_READ, "a malformed transaction keeps protection");
    std::printf("  second_commit=false replay=no rollback=no-op malformed=4/4\n");
}

// A site straddling two pages whose protections differ must get each page back
// with its own protection, both after a commit and after a rollback.
void case_per_page_protection()
{
    const Bytes original = pattern(0x12, 16);
    const Bytes replacement = pattern(0x60, 16);
    Span span(original, PAGE_READONLY);
    expect(protection_of(span.base) == PAGE_EXECUTE_READ, "first page is PAGE_EXECUTE_READ");
    expect(protection_of(span.second_page()) == PAGE_READONLY, "second page is PAGE_READONLY");

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(span.dst(), original, replacement, &ok) && ok, "spanning site stages");
    expect(transaction.commit(), "spanning site commits");
    expect(transaction.applied(), "spanning site applied");
    expect(std::memcmp(span.dst(), replacement.data(), replacement.size()) == 0,
        "spanning replacement is resident");
    expect(protection_of(span.base) == PAGE_EXECUTE_READ, "first page keeps its own protection");
    expect(protection_of(span.second_page()) == PAGE_READONLY, "second page keeps PAGE_READONLY");
    std::printf("  commit_protections=0x%lx,0x%lx expected=0x%x,0x%x\n",
        static_cast<unsigned long>(protection_of(span.base)),
        static_cast<unsigned long>(protection_of(span.second_page())),
        static_cast<unsigned>(PAGE_EXECUTE_READ), static_cast<unsigned>(PAGE_READONLY));

    expect(transaction.rollback(), "spanning rollback succeeds");
    expect(std::memcmp(span.dst(), original.data(), original.size()) == 0,
        "spanning original restored byte-for-byte");
    expect(protection_of(span.base) == PAGE_EXECUTE_READ, "first page protection restored");
    expect(protection_of(span.second_page()) == PAGE_READONLY, "second page protection restored");
    std::printf("  rollback_protections=0x%lx,0x%lx original_bytes=yes\n",
        static_cast<unsigned long>(protection_of(span.base)),
        static_cast<unsigned long>(protection_of(span.second_page())));
}

// Interpose VirtualProtect and fail the restore call of the second site after
// its bytes were already copied. The commit must treat the site as modified,
// restore its original bytes byte-for-byte and leave applied() false.
void case_restore_failure_rollback()
{
    const Bytes original_a = pattern(0x21);
    const Bytes original_b = pattern(0x43);
    const Bytes replacement_a = pattern(0xA1);
    const Bytes replacement_b = pattern(0xB3);
    Page first(original_a);
    Page second(original_b);

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site a stages");
    expect(transaction.stage(second.base, original_b, replacement_b, &ok) && ok, "site b stages");

    ProtectionHook hook;
    expect(hook.installed(), "the test executable's VirtualProtect IAT is interposed");
    arm_restore_failure(second.base, PAGE_EXECUTE_READ);
    expect(!transaction.commit(), "commit fails at the protection restore");
    expect(g_failure_fired, "the injected failure hit a restore call");
    expect(g_failure_snapshot == replacement_b, "the bytes were copied before the failing restore");
    expect(!transaction.applied(), "applied is false");
    expect(same(first, original_a), "earlier site restored");
    expect(same(second, original_b), "modified failing site restored byte-for-byte");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ, "first site protection restored");
    expect(protection_of(second.base) == PAGE_EXECUTE_READ, "failing site protection restored");
    expect(transaction.rollback(), "the commit-time rollback was complete");
    std::printf("  failing_site_copied=%s failing_site_restored=%s match=yes applied=false\n",
        hex(replacement_b.data(), replacement_b.size()).c_str(),
        hex(second.bytes(), original_b.size()).c_str());
}

// A successful commit followed by rollback must touch the newest site first.
void case_rollback_order()
{
    const Bytes original_a = pattern(0x31);
    const Bytes original_b = pattern(0x41);
    const Bytes original_c = pattern(0x51);
    const Bytes replacement_a = pattern(0xC1);
    const Bytes replacement_b = pattern(0xD1);
    const Bytes replacement_c = pattern(0xE1);
    Page first(original_a);
    Page second(original_b);
    Page third(original_c);

    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(first.base, original_a, replacement_a, &ok) && ok, "site a stages");
    expect(transaction.stage(second.base, original_b, replacement_b, &ok) && ok, "site b stages");
    expect(transaction.stage(third.base, original_c, replacement_c, &ok) && ok, "site c stages");
    expect(transaction.commit(), "three-site commit succeeds");

    ProtectionHook hook;
    expect(hook.installed(), "the test executable's VirtualProtect IAT is interposed");
    begin_recording();
    expect(transaction.rollback(), "rollback restores all three sites");
    end_recording();

    const int index_a = first_recorded(first.base);
    const int index_b = first_recorded(second.base);
    const int index_c = first_recorded(third.base);
    expect(index_a >= 0 && index_b >= 0 && index_c >= 0, "every site was restored");
    expect(index_c < index_b && index_b < index_a, "rollback restored newest-first");
    expect(!transaction.applied(), "rolled back");
    expect(same(first, original_a) && same(second, original_b) && same(third, original_c),
        "all originals restored");
    expect(protection_of(first.base) == PAGE_EXECUTE_READ
            && protection_of(second.base) == PAGE_EXECUTE_READ
            && protection_of(third.base) == PAGE_EXECUTE_READ,
        "all protections restored");
    std::printf("  order=c,b,a indices=%d,%d,%d applied=false\n", index_c, index_b, index_a);
}

// Force a pre-copy make-writable failure on the second page of a spanning site
// together with a failed protection restore on the first page. The writer must
// report a distinct combined error string and Transaction::applied() must be
// false.
void case_precopy_restore_failure()
{
    const Bytes original = pattern(0x14, 16);
    const Bytes replacement = pattern(0x74, 16);
    Span span(original, PAGE_READONLY);

    ProtectionHook hook;
    expect(hook.installed(), "the test executable's VirtualProtect IAT is interposed");

    // Single failure: second page refuses PAGE_EXECUTE_READWRITE, first page
    // restores cleanly.
    arm_restore_failure(span.second_page(), PAGE_EXECUTE_READWRITE);
    bool modified = true;
    const char* single_error = nullptr;
    expect(!write_verified(span.dst(), replacement.data(), replacement.size(), original.data(),
               &modified, &single_error),
        "single pre-copy make-writable failure returns false");
    expect(!modified, "single failure leaves modified=false");
    expect(g_failure_fired, "single make-writable failure fired");
    expect(single_error != nullptr && single_error[0] != '\0',
        "single failure reports non-empty error");
    expect(std::strcmp(single_error, "make_writable_failed") == 0,
        "single failure reports make_writable_failed");
    expect(std::memcmp(span.dst(), original.data(), original.size()) == 0,
        "single failure leaves original bytes");
    expect(protection_of(span.base) == PAGE_EXECUTE_READ,
        "single failure restored first page protection");
    expect(protection_of(span.second_page()) == PAGE_READONLY,
        "single failure preserved second page protection");

    // Double failure via write_verified: second page refuses
    // PAGE_EXECUTE_READWRITE and restoring the first page to PAGE_EXECUTE_READ
    // also refuses.
    arm_restore_failure(span.second_page(), PAGE_EXECUTE_READWRITE);
    arm_second_failure(span.dst(), PAGE_EXECUTE_READ);
    modified = true;
    const char* double_error = nullptr;
    expect(!write_verified(span.dst(), replacement.data(), replacement.size(), original.data(),
               &modified, &double_error),
        "double failure in write_verified returns false");
    expect(!modified, "double failure leaves modified=false");
    expect(g_failure_fired && g_failure2_fired, "both make-writable and restore failures fired");
    expect(double_error != nullptr && double_error[0] != '\0',
        "double failure surfaces non-empty error");
    expect(std::strcmp(double_error, "make_writable_failed_and_restore_failed") == 0,
        "double failure surfaces combined error string");
    expect(std::strcmp(double_error, single_error) != 0,
        "combined error is distinct from single failure");
    expect(std::memcmp(span.dst(), original.data(), original.size()) == 0,
        "double failure wrote no bytes");

    // Reset page 1 protection cleanly before the Transaction check.
    DWORD ignored = 0;
    expect(VirtualProtect(span.dst(), 8, PAGE_EXECUTE_READ, &ignored) != 0,
        "fixture restores page 1 protection");

    // Double failure via Transaction::commit: must surface the non-empty
    // combined error string and keep applied() == false.
    Transaction transaction;
    bool ok = false;
    expect(transaction.stage(span.dst(), original, replacement, &ok) && ok,
        "spanning site stages");
    arm_restore_failure(span.second_page(), PAGE_EXECUTE_READWRITE);
    arm_second_failure(span.dst(), PAGE_EXECUTE_READ);
    const char* tx_error = nullptr;
    expect(!transaction.commit(&tx_error), "transaction commit fails on double failure");
    expect(g_failure_fired && g_failure2_fired,
        "both failures fired during transaction commit");
    expect(!transaction.applied(), "applied() is false after double failure");
    expect(tx_error != nullptr && tx_error[0] != '\0',
        "transaction commit surfaces non-empty error");
    expect(transaction.last_error() != nullptr
            && std::strcmp(tx_error, transaction.last_error()) == 0,
        "last_error() matches commit error");
    expect(std::strcmp(tx_error, "make_writable_failed_and_restore_failed") == 0,
        "transaction surfaces combined pre-copy restore failure");
    expect(std::memcmp(span.dst(), original.data(), original.size()) == 0,
        "transaction double failure wrote no bytes");
    expect(VirtualProtect(span.dst(), 8, PAGE_EXECUTE_READ, &ignored) != 0,
        "fixture restores page 1 protection after transaction check");
    std::printf("  single_error=%s double_error=%s tx_error=%s applied=false\n",
        single_error, double_error, tx_error);
}

} // namespace

int main()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"write-verified", case_write_verified},
        {"two-site-commit", case_two_site_commit},
        {"stage-expected-mismatch", case_stage_mismatch},
        {"midcommit-rollback", case_midcommit_rollback},
        {"stale-state-malformed", case_stale_state},
        {"per-page-protection", case_per_page_protection},
        {"restore-failure-rollback", case_restore_failure_rollback},
        {"rollback-order", case_rollback_order},
        {"precopy-restore-failure", case_precopy_restore_failure},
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
    std::printf("write: %u/%u\n", passed, case_count);
    return passed == case_count ? 0 : 1;
}
