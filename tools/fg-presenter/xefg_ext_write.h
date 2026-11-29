// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Verified byte writer and all-or-nothing install transaction.
//
// These are the only routines that change a provider image's executable bytes.
// write_verified compares the current bytes with the expected ones before it
// changes anything, swaps the protection of every page in the range to
// PAGE_EXECUTE_READWRITE, copies, flushes the instruction cache, reads the
// bytes back and restores each page's own original protection. A Transaction
// stages every site against its expected bytes first, commits in stage order
// and, on the first failure, restores every site that may have been modified
// newest-first from the bytes and protections it captured at stage time. A
// failed or rolled-back transaction is single-shot: commit() never re-applies
// it. Nothing here is a test seam; the caller owns the pages.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nr::fg::vfg {

using Bytes = std::vector<uint8_t>;

// One VirtualQuery region inside a write range. A range may span pages with
// different protections, so the writer changes and restores each region
// individually and records its own original protection.
struct PageProtection {
    void* address = nullptr;
    size_t size = 0;
    uint32_t protect = 0;
};

// Copies `size` bytes to `dst` only when the whole range is one committed
// allocation, `dst`/`replacement` are non-null, `size` is non-zero and, when
// `expected` is non-null, the current bytes equal `expected`. Each region is
// made writable individually, the bytes are copied, read back and only then is
// every region restored to its own original protection. `modified` (when
// non-null) becomes true as soon as the copy step is reached, so a later
// read-back or protection-restore failure leaves the caller obliged to roll the
// site back. `error` (when non-null) receives a static diagnostic string on
// refusal or failure, and nullptr on success. Returns true only when the copy
// verified and every protection was restored.
bool write_verified(void* dst, const void* replacement, size_t size,
    const void* expected = nullptr, bool* modified = nullptr,
    const char** error = nullptr);

// All-or-nothing set of verified writes.
class Transaction {
public:
    // Compares `expected` with the bytes at `dst` now (an empty `expected`
    // accepts the current bytes), snapshots the original bytes and every page's
    // protection and queues `replacement`. Nothing is written. Returns the
    // comparison result, which `ok` mirrors when non-null. Any refusal poisons
    // the transaction, so commit() returns false after writing nothing.
    bool stage(void* dst, const Bytes& expected, const Bytes& replacement,
        bool* ok = nullptr);

    // Writes every staged site in stage order through write_verified. On the
    // first failure it restores every site that may have been modified,
    // newest-first, and returns false. Restoring continues past a site that
    // refuses to be restored, and the combined failure is remembered.
    // `error` (when non-null) receives a static diagnostic string on failure
    // and nullptr on success.
    // Returns true only after every write verified. A second call after a
    // success is an idempotent true; after a failure or rollback it is false.
    bool commit(const char** error = nullptr);

    // Restores the staged originals newest-first. Every written site is
    // attempted even when one restore fails. Returns true only when every site
    // was restored; false reports the combined failure. Idempotent: a second
    // call writes nothing and reports the same combined outcome.
    bool rollback(const char** error = nullptr);

    // True only after a fully successful commit that has not been rolled back.
    bool applied() const noexcept;

    // Static diagnostic string from the last failed commit or rollback, or
    // nullptr when no failure has occurred.
    const char* last_error() const noexcept;

private:
    struct Site {
        void* dst = nullptr;
        size_t size = 0;
        Bytes expected;                          // stage-time bytes, the commit precondition
        Bytes replacement;                       // bytes to install
        Bytes original;                          // captured bytes for rollback
        std::vector<PageProtection> pages;       // stage-time per-page protection
        bool written = false;                    // the copy step was reached
    };
    enum class State { staged, applied, failed, rolled_back };
    bool restore_written();
    std::vector<Site> sites_;
    State state_ = State::staged;
    bool stage_failed_ = false;
    bool restore_failed_ = false;
    const char* error_ = nullptr;
};

inline bool Transaction::applied() const noexcept
{
    return state_ == State::applied;
}

inline const char* Transaction::last_error() const noexcept
{
    return error_;
}

} // namespace nr::fg::vfg
