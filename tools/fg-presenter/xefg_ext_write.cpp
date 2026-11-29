// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_ext_write.h"

#include <windows.h>

#include <cstring>
#include <utility>

namespace nr::fg::vfg {
namespace {

// The range must be committed, readable and owned by one allocation. A request
// that walks off the end of the page (or past the allocation) is refused before
// a byte is read or written; a guard or no-access page is never a patch site.
// Every distinct VirtualQuery region keeps its own protection value.
bool collect_pages(void* dst, size_t size, std::vector<PageProtection>& pages)
{
    if (dst == nullptr || size == 0) return false;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(dst);
    if (size - 1 > UINTPTR_MAX - begin) return false;
    const uintptr_t end = begin + size;
    if (end <= begin) return false;

    void* allocation = nullptr;
    uintptr_t cursor = begin;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof info) != sizeof info)
            return false;
        if (info.State != MEM_COMMIT) return false;
        constexpr DWORD kPermissionMask = 0xFF;
        if ((info.Protect & kPermissionMask) == PAGE_NOACCESS) return false;
        if ((info.Protect & PAGE_GUARD) != 0) return false;
        if (allocation == nullptr) {
            allocation = info.AllocationBase;
        } else if (allocation != info.AllocationBase) {
            return false;
        }
        const uintptr_t region_end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (region_end <= cursor) return false;
        const uintptr_t chunk_end = region_end < end ? region_end : end;
        pages.push_back({reinterpret_cast<void*>(cursor),
            static_cast<size_t>(chunk_end - cursor), static_cast<uint32_t>(info.Protect)});
        cursor = chunk_end;
    }
    return !pages.empty();
}

// Restores the first `count` regions to their own protection, attempting every
// one even after a failure and reporting the combined result.
bool restore_pages(const std::vector<PageProtection>& pages, size_t count) noexcept
{
    bool all = true;
    for (size_t index = 0; index < count; ++index) {
        DWORD ignored = 0;
        if (!VirtualProtect(pages[index].address, pages[index].size,
                static_cast<DWORD>(pages[index].protect), &ignored))
            all = false;
    }
    return all;
}

} // namespace

bool write_verified(void* dst, const void* replacement, size_t size, const void* expected,
    bool* modified, const char** error)
{
    if (error != nullptr) *error = nullptr;
    if (modified != nullptr) *modified = false;
    if (replacement == nullptr) {
        if (error != nullptr) *error = "invalid_argument";
        return false;
    }

    std::vector<PageProtection> pages;
    if (!collect_pages(dst, size, pages)) {
        if (error != nullptr) *error = "invalid_range";
        return false;
    }

    Bytes original(size);
    std::memcpy(original.data(), dst, size);
    if (expected != nullptr && std::memcmp(original.data(), expected, size) != 0) {
        if (error != nullptr) *error = "expected_mismatch";
        return false;
    }

    // Make each region writable in turn. A region that refuses leaves the ones
    // before it writable, so put those back before reporting the refusal.
    size_t writable = 0;
    for (; writable < pages.size(); ++writable) {
        DWORD previous = 0;
        if (!VirtualProtect(pages[writable].address, pages[writable].size,
                PAGE_EXECUTE_READWRITE, &previous))
            break;
    }
    if (writable != pages.size()) {
        const bool restored = restore_pages(pages, writable);
        if (error != nullptr) {
            *error = restored ? "make_writable_failed"
                              : "make_writable_failed_and_restore_failed";
        }
        return false;
    }

    // From here the site has been modified even if a later step fails.
    if (modified != nullptr) *modified = true;
    std::memcpy(dst, replacement, size);
    FlushInstructionCache(GetCurrentProcess(), dst, size);
    const bool verified = std::memcmp(dst, replacement, size) == 0;
    if (!verified) {
        std::memcpy(dst, original.data(), size);
        FlushInstructionCache(GetCurrentProcess(), dst, size);
    }

    // The copy already happened: a restore failure must surface as a failed
    // write even though the bytes may look correct.
    const bool restored = restore_pages(pages, pages.size());
    if (!verified || !restored) {
        if (error != nullptr) {
            if (!verified && !restored)
                *error = "verify_failed_and_restore_failed";
            else if (!verified)
                *error = "verify_failed";
            else
                *error = "restore_failed";
        }
        return false;
    }
    return true;
}

bool Transaction::stage(void* dst, const Bytes& expected, const Bytes& replacement, bool* ok)
{
    bool staged = false;
    if (state_ == State::staged && dst != nullptr && !replacement.empty()
        && (expected.empty() || expected.size() == replacement.size())) {
        Site site;
        site.dst = dst;
        site.size = replacement.size();
        site.replacement = replacement;
        if (collect_pages(dst, site.size, site.pages)) {
            site.original.resize(site.size);
            std::memcpy(site.original.data(), dst, site.size);
            site.expected = expected.empty() ? site.original : expected;
            if (std::memcmp(site.original.data(), site.expected.data(), site.size) == 0) {
                sites_.push_back(std::move(site));
                staged = true;
            }
        }
    }
    if (!staged) stage_failed_ = true;
    if (ok != nullptr) *ok = staged;
    return staged;
}

bool Transaction::commit(const char** error)
{
    if (error != nullptr) *error = nullptr;
    if (state_ == State::applied) return true;
    if (state_ != State::staged || stage_failed_ || sites_.empty()) {
        if (state_ == State::staged) state_ = State::failed;
        if (error_ == nullptr) {
            if (stage_failed_)
                error_ = "stage_failed";
            else if (sites_.empty())
                error_ = "no_sites_staged";
            else
                error_ = "transaction_not_staged";
        }
        if (error != nullptr) *error = error_;
        return false;
    }

    for (Site& site : sites_) {
        bool modified = false;
        const char* write_error = nullptr;
        const bool written = write_verified(site.dst, site.replacement.data(), site.size,
            site.expected.data(), &modified, &write_error);
        // A site whose copy was reached must be rolled back even when the
        // read-back or the protection restore failed.
        site.written = modified;
        if (!written) {
            const bool restored = restore_written();
            if (!restored) restore_failed_ = true;
            state_ = State::failed;
            if (!restored && write_error != nullptr
                && std::strcmp(write_error, "make_writable_failed_and_restore_failed") == 0) {
                error_ = "make_writable_failed_and_restore_failed_and_rollback_failed";
            } else if (!restored) {
                error_ = "rollback_failed";
            } else {
                error_ = write_error != nullptr ? write_error : "write_failed";
            }
            if (error != nullptr) *error = error_;
            return false;
        }
    }
    error_ = nullptr;
    state_ = State::applied;
    return true;
}

bool Transaction::rollback(const char** error)
{
    if (error != nullptr) *error = nullptr;
    switch (state_) {
    case State::applied:
    case State::failed: {
        const bool restored = restore_written();
        if (!restored) {
            restore_failed_ = true;
            error_ = "rollback_failed";
        }
        state_ = State::rolled_back;
        break;
    }
    case State::staged:
        state_ = State::rolled_back;
        break;
    case State::rolled_back:
        break;
    }
    if (restore_failed_ && error != nullptr)
        *error = error_ != nullptr ? error_ : "rollback_failed";
    return !restore_failed_;
}

bool Transaction::restore_written()
{
    bool all = true;
    for (auto site = sites_.rbegin(); site != sites_.rend(); ++site) {
        if (!site->written) continue;
        bool modified = false;
        const bool bytes_ok = write_verified(site->dst, site->original.data(), site->size,
            nullptr, &modified);
        // Reassert the protection captured at stage time: the rollback write
        // restores what it observed, which may be a protection a failed commit
        // left behind. Attempt every region even if one refuses.
        bool protection_ok = true;
        for (const PageProtection& page : site->pages) {
            DWORD ignored = 0;
            if (!VirtualProtect(page.address, page.size, static_cast<DWORD>(page.protect),
                    &ignored))
                protection_ok = false;
        }
        all = (bytes_ok && protection_ok) && all;
        site->written = false;
    }
    return all;
}

} // namespace nr::fg::vfg
