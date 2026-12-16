// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 DeadlineWait.h; port modified 2026-12-16.
// Copyright (C) 2026 DosukaSOL and the Veyra contributors.
#pragma once

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace nr::fg::vfg {

// High-resolution waitable timer deadline waiter without changing global timer resolution.
class DeadlineWait {
public:
    static constexpr int64_t kSpinTail100ns = 2000; // 0.20 ms bounded spin tail

    struct WakeTiming {
        int64_t armBegin = 0;
        int64_t armEnd = 0;
        int64_t planned = 0;
        int64_t resumed = 0;
        const char* reason = "DeadlineCheck";
    };

    struct WaitOptions {
        HANDLE wakeEvent = nullptr;
        HANDLE secondEvent = nullptr;
        HANDLE thirdEvent = nullptr;
        WakeTiming* timing = nullptr;
    };

    DeadlineWait() noexcept
    {
        timer_ = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer_) {
            highResolution_ = true;
            return;
        }
        lastError_ = GetLastError();
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!timer_) lastError_ = GetLastError();
    }

    ~DeadlineWait() noexcept
    {
        if (timer_) CloseHandle(timer_);
    }

    DeadlineWait(const DeadlineWait&) = delete;
    DeadlineWait& operator=(const DeadlineWait&) = delete;

    [[nodiscard]] static int64_t now100ns() noexcept
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count() / 100;
    }

    [[nodiscard]] bool valid() const noexcept { return timer_ != nullptr; }
    [[nodiscard]] bool high_resolution() const noexcept { return highResolution_; }
    [[nodiscard]] DWORD last_error() const noexcept { return lastError_; }
    [[nodiscard]] bool third_event_woke() const noexcept { return thirdEventWoke_; }

    // Bounded tail wait for an already-ready frame. Returns true if wakeEvent fired first.
    template <class Cancel>
    [[nodiscard]] bool until(int64_t deadline, Cancel&& cancelled, const WaitOptions& opt = {}) noexcept
    {
        thirdEventWoke_ = false;
        auto remaining = deadline - now100ns();
        if (remaining <= 0 || cancelled()) return false;
        if (remaining > kSpinTail100ns) {
            const double sliceMs = (std::min)(1.0,
                static_cast<double>(remaining - kSpinTail100ns) / 10000.0);
            const bool sourceWoke = slice(sliceMs, opt);
            if (sourceWoke || eventWoke_) return sourceWoke;
            remaining = deadline - now100ns();
            if (remaining > kSpinTail100ns) return false;
        }
        unsigned polls = 0;
        while (now100ns() < deadline) {
            if ((polls++ & 31u) == 0u) {
                if (cancelled()) return false;
                if (opt.wakeEvent && WaitForSingleObject(opt.wakeEvent, 0) == WAIT_OBJECT_0)
                    return true;
                if (opt.secondEvent && WaitForSingleObject(opt.secondEvent, 0) == WAIT_OBJECT_0)
                    return false;
                if (opt.thirdEvent && WaitForSingleObject(opt.thirdEvent, 0) == WAIT_OBJECT_0) {
                    thirdEventWoke_ = true;
                    return false;
                }
            }
            YieldProcessor();
        }
        return false;
    }

    // Waits for the timer or an external event; returns true when wakeEvent fired first.
    [[nodiscard]] bool slice(double milliseconds = 1.0, const WaitOptions& opt = {}) noexcept
    {
        const double bounded = std::isfinite(milliseconds)
            ? (std::clamp)(milliseconds, 0.05, 2.0)
            : 1.0;
        return timer_wait(bounded, opt);
    }

    // Waits for an arriving source frame when idle, bounded by the timer.
    [[nodiscard]] bool wait_for_idle_source(HANDLE sourceEvent, WakeTiming* timing = nullptr) noexcept
    {
        if (!sourceEvent) {
            WaitOptions opt{};
            opt.timing = timing;
            return slice(1.0, opt);
        }
        if (!timer_) {
            thirdEventWoke_ = false;
            if (timing) {
                timing->armBegin = now100ns();
                timing->planned = timing->armBegin + 10000;
            }
            eventWoke_ = WaitForSingleObject(sourceEvent, 1) == WAIT_OBJECT_0;
            if (timing) {
                timing->resumed = now100ns();
                timing->reason = eventWoke_ ? "Source" : "Fallback";
            }
            return eventWoke_;
        }
        WaitOptions opt{};
        opt.wakeEvent = sourceEvent;
        opt.timing = timing;
        return timer_wait(4.0, opt);
    }

private:
    [[nodiscard]] bool timer_wait(double milliseconds, const WaitOptions& opt) noexcept
    {
        eventWoke_ = false;
        thirdEventWoke_ = false;
        if (!timer_) {
            if (opt.timing) {
                opt.timing->armBegin = now100ns();
                opt.timing->planned = opt.timing->armBegin + 10000;
            }
            Sleep(1);
            if (opt.timing) {
                opt.timing->resumed = now100ns();
                opt.timing->reason = "Fallback";
            }
            return false;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -(std::max)(LONGLONG{1}, static_cast<LONGLONG>(milliseconds * 10000.0));
        if (opt.timing) {
            opt.timing->armBegin = now100ns();
            opt.timing->planned = opt.timing->armBegin - due.QuadPart;
        }
        if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            lastError_ = GetLastError();
            if (opt.timing) {
                opt.timing->resumed = now100ns();
                opt.timing->reason = "ArmFailed";
            }
            return false;
        }
        if (opt.timing) opt.timing->armEnd = now100ns();

        HANDLE handles[4]{};
        DWORD count = 0;
        DWORD wakeIndex = UINT_MAX;
        DWORD thirdIndex = UINT_MAX;
        if (opt.wakeEvent) {
            wakeIndex = count;
            handles[count++] = opt.wakeEvent;
        }
        if (opt.secondEvent) handles[count++] = opt.secondEvent;
        if (opt.thirdEvent) {
            thirdIndex = count;
            handles[count++] = opt.thirdEvent;
        }
        const DWORD timerIndex = count;
        handles[count++] = timer_;

        const DWORD result = count == 1
            ? WaitForSingleObject(timer_, 10)
            : WaitForMultipleObjects(count, handles, FALSE, 10);
        if (opt.timing) {
            opt.timing->resumed = now100ns();
            if (result == WAIT_OBJECT_0 + timerIndex) {
                opt.timing->reason = "Timer";
            } else if (result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + timerIndex) {
                if (wakeIndex != UINT_MAX && result == WAIT_OBJECT_0 + wakeIndex)
                    opt.timing->reason = "Source";
                else if (thirdIndex != UINT_MAX && result == WAIT_OBJECT_0 + thirdIndex)
                    opt.timing->reason = "DisplayCapacity";
                else
                    opt.timing->reason = "GpuFence";
            } else {
                opt.timing->reason = result == WAIT_TIMEOUT ? "Timeout" : "WaitFailed";
            }
        }
        if (result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + timerIndex) {
            eventWoke_ = true;
            if (thirdIndex != UINT_MAX && result == WAIT_OBJECT_0 + thirdIndex)
                thirdEventWoke_ = true;
            return wakeIndex != UINT_MAX && result == WAIT_OBJECT_0 + wakeIndex;
        }
        return false;
    }

    HANDLE timer_ = nullptr;
    DWORD lastError_ = ERROR_SUCCESS;
    bool highResolution_ = false;
    bool eventWoke_ = false;
    bool thirdEventWoke_ = false;
};

} // namespace nr::fg::vfg
