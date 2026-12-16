// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 GpuOverloadGuard.h; port modified 2026-12-16.
// Copyright (C) 2026 DosukaSOL and the Veyra contributors.
// allow: SIZE_OK — Veyra 2.2.5 GpuOverloadGuard and AutoRealtimeGate (single allowed header)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace nr::fg::vfg {

// Automatic fullscreen GPU priority overload guard (Veyra 2.2.5):
// - Engages on sustained GPU util >= 95% (4 s), scanout P95 > max(3*refresh, 10 ms) (4 s),
//   or explicit DWM composition mode == 0 (3 s). Unknown gpuUtil (< 0) never trips or blocks release.
// - Releases after clean backoff windows: 25 s (1st) -> 60 s (2nd) -> 120 s (3rd) -> latched High (4th+).
class GpuOverloadGuard {
public:
    static constexpr int64_t kSecond100ns = 10000000;
    static constexpr int64_t kEngage100ns = 4 * kSecond100ns;
    static constexpr int64_t kCompositionEngage100ns = 3 * kSecond100ns;
    static constexpr int64_t kRelease100ns = 25 * kSecond100ns;
    static constexpr int64_t kReleaseBackoff2_100ns = 60 * kSecond100ns;
    static constexpr int64_t kReleaseBackoff3_100ns = 120 * kSecond100ns;
    static constexpr unsigned kMaxRecoverableTrips = 3;
    static constexpr int64_t kReadyWindow100ns = kSecond100ns / 2;
    static constexpr double kUtilOverload = 95.0;
    static constexpr double kUtilClean = 85.0;
    static constexpr std::size_t kMinReadySamples = 3;
    static constexpr double kScanoutOverload = 3.0;
    static constexpr double kScanoutClean = 2.0;
    static constexpr double kScanoutFloorMs = 10.0;

    enum class Reason : unsigned {
        None = 0,
        Ready = 1,
        FgStepDown = 2,
        GpuUtil = 3,
        ScanoutWait = 4,
        DwmComposition = 5
    };

    struct Input {
        int64_t now = 0;
        double intervalMs = 0.0;
        bool fgSteppedDown = false;
        double gpuUtil = -1.0;
        bool steady = true;
        double scanoutP95Ms = -1.0;
        double refreshMs = 0.0;
        int compositionMode = -1;
    };

    void reset()
    {
        ready_.clear();
        overloadSince_ = -1;
        composedSince_ = -1;
        cleanSince_ = -1;
        engaged_ = false;
        tripCount_ = 0;
        reason_ = Reason::None;
        lastP95_ = -1.0;
    }

    void clearPending() noexcept
    {
        overloadSince_ = -1;
        composedSince_ = -1;
        cleanSince_ = -1;
    }

    void observeReady(int64_t now, double readyMs)
    {
        if (!std::isfinite(readyMs) || readyMs < 0.0) return;
        ready_.push_back({now, readyMs});
        expire(now);
    }

    // Returns +1 on engage (demote to High), -1 on release, 0 otherwise.
    [[nodiscard]] int update(const Input& in)
    {
        expire(in.now);
        lastP95_ = readyP95();
        if (!in.steady) {
            clearPending();
            return 0;
        }
        const bool utilHot = std::isfinite(in.gpuUtil) && in.gpuUtil >= kUtilOverload;
        const bool scanoutKnown = in.scanoutP95Ms >= 0.0 && in.refreshMs > 0.0 &&
            std::isfinite(in.scanoutP95Ms) && std::isfinite(in.refreshMs);
        const bool scanoutHot = scanoutKnown &&
            in.scanoutP95Ms > (std::max)(kScanoutOverload * in.refreshMs, kScanoutFloorMs);
        const bool composedHot = in.compositionMode == 0;

        if (!engaged_) {
            if (utilHot || scanoutHot) {
                if (overloadSince_ < 0 || in.now < overloadSince_) overloadSince_ = in.now;
            } else {
                overloadSince_ = -1;
            }
            if (composedHot) {
                if (composedSince_ < 0 || in.now < composedSince_) composedSince_ = in.now;
            } else {
                composedSince_ = -1;
            }
            const bool overloadTripped = overloadSince_ >= 0 && in.now - overloadSince_ >= kEngage100ns;
            const bool composedTripped = composedSince_ >= 0 && in.now - composedSince_ >= kCompositionEngage100ns;
            if (overloadTripped || composedTripped) {
                engaged_ = true;
                ++tripCount_;
                clearPending();
                reason_ = overloadTripped
                    ? (utilHot ? Reason::GpuUtil : Reason::ScanoutWait)
                    : Reason::DwmComposition;
                return 1;
            }
            return 0;
        }

        if (latchedHigh()) {
            cleanSince_ = -1;
            return 0;
        }
        const bool utilClean = !std::isfinite(in.gpuUtil) || in.gpuUtil < 0.0 || in.gpuUtil < kUtilClean;
        const bool scanoutClean = !scanoutKnown ||
            in.scanoutP95Ms < (std::max)(kScanoutClean * in.refreshMs, kScanoutFloorMs);
        const bool clean = utilClean && scanoutClean && !composedHot;
        if (clean) {
            if (cleanSince_ < 0 || in.now < cleanSince_) cleanSince_ = in.now;
            const int64_t required = releaseDuration100ns();
            if (required >= 0 && in.now - cleanSince_ >= required) {
                engaged_ = false;
                cleanSince_ = -1;
                reason_ = Reason::None;
                return -1;
            }
        } else {
            cleanSince_ = -1;
        }
        return 0;
    }

    [[nodiscard]] bool engaged() const noexcept { return engaged_; }
    [[nodiscard]] bool latchedHigh() const noexcept { return tripCount_ > kMaxRecoverableTrips; }
    [[nodiscard]] unsigned tripCount() const noexcept { return tripCount_; }

    [[nodiscard]] int64_t releaseDuration100ns() const noexcept
    {
        if (tripCount_ <= 1) return kRelease100ns;
        if (tripCount_ == 2) return kReleaseBackoff2_100ns;
        if (tripCount_ == 3) return kReleaseBackoff3_100ns;
        return -1;
    }

    [[nodiscard]] Reason reason() const noexcept { return reason_; }
    [[nodiscard]] double lastReadyP95Ms() const noexcept { return lastP95_; }

    [[nodiscard]] static const char* reasonName(Reason r) noexcept
    {
        switch (r) {
        case Reason::None: return "none";
        case Reason::Ready: return "gpu-ready-p95";
        case Reason::FgStepDown: return "fg-step-down";
        case Reason::GpuUtil: return "gpu-utilization";
        case Reason::ScanoutWait: return "scanout-wait";
        case Reason::DwmComposition: return "dwm-composition";
        }
        return "none";
    }

private:
    struct Sample { int64_t time; double ms; };

    void expire(int64_t now)
    {
        while (!ready_.empty() &&
               (now < ready_.front().time || now - ready_.front().time > kReadyWindow100ns)) {
            ready_.pop_front();
        }
    }

    [[nodiscard]] double readyP95() const
    {
        if (ready_.size() < kMinReadySamples) return -1.0;
        scratch_.clear();
        for (const auto& s : ready_) scratch_.push_back(s.ms);
        const auto index = (scratch_.size() * 95 + 99) / 100 - 1;
        std::nth_element(scratch_.begin(),
            scratch_.begin() + static_cast<std::ptrdiff_t>(index),
            scratch_.end());
        return scratch_[index];
    }

    std::deque<Sample> ready_;
    mutable std::vector<double> scratch_;
    int64_t overloadSince_ = -1;
    int64_t composedSince_ = -1;
    int64_t cleanSince_ = -1;
    bool engaged_ = false;
    unsigned tripCount_ = 0;
    Reason reason_ = Reason::None;
    double lastP95_ = -1.0;
};

// Direct-presentation gate for Auto Realtime GPU priority promotion/demotion.
class AutoRealtimeGate {
public:
    enum class HoldReason : unsigned {
        None = 0,
        Pending = 1,
        DwmComposition = 2,
        Occluded = 3,
        ScanoutLatch = 4
    };

    static constexpr int64_t kConfirm100ns = 2 * GpuOverloadGuard::kSecond100ns;
    static constexpr int64_t kDrop100ns = GpuOverloadGuard::kSecond100ns;
    static constexpr int64_t kOccludeDrop100ns = 3 * GpuOverloadGuard::kSecond100ns;

    void reset() noexcept
    {
        since_ = -1;
        occludedSince_ = -1;
        confirmed_ = false;
        scanoutTrips_ = 0;
        holdReason_ = HoldReason::Pending;
    }

    [[nodiscard]] bool update(int64_t now, int compositionMode, bool occluded = false) noexcept
    {
        if (latchedHigh()) {
            const bool changed = confirmed_;
            confirmed_ = false;
            since_ = -1;
            occludedSince_ = -1;
            holdReason_ = HoldReason::ScanoutLatch;
            return changed;
        }
        const bool direct = compositionMode != 0 && compositionMode != 3;
        if (!confirmed_) {
            occludedSince_ = -1;
            if (!direct || occluded) {
                since_ = -1;
                holdReason_ = !direct ? HoldReason::DwmComposition : HoldReason::Occluded;
                return false;
            }
            holdReason_ = HoldReason::Pending;
            if (since_ < 0 || now < since_) since_ = now;
            if (now - since_ < kConfirm100ns) return false;
            confirmed_ = true;
            since_ = -1;
            holdReason_ = HoldReason::None;
            return true;
        }
        if (!direct) {
            if (since_ < 0 || now < since_) since_ = now;
            if (now - since_ >= kDrop100ns) {
                confirmed_ = false;
                since_ = -1;
                occludedSince_ = -1;
                holdReason_ = HoldReason::DwmComposition;
                return true;
            }
        } else {
            since_ = -1;
        }
        if (occluded) {
            if (occludedSince_ < 0 || now < occludedSince_) occludedSince_ = now;
            if (now - occludedSince_ >= kOccludeDrop100ns) {
                confirmed_ = false;
                since_ = -1;
                occludedSince_ = -1;
                holdReason_ = HoldReason::Occluded;
                return true;
            }
        } else {
            occludedSince_ = -1;
        }
        return false;
    }

    [[nodiscard]] bool confirmed() const noexcept { return confirmed_; }
    [[nodiscard]] bool latchedHigh() const noexcept { return scanoutTrips_ >= 2; }
    [[nodiscard]] HoldReason holdReason() const noexcept { return holdReason_; }

    [[nodiscard]] bool reportSlowScanout() noexcept
    {
        if (latchedHigh()) return false;
        return ++scanoutTrips_ == 2;
    }

private:
    int64_t since_ = -1;
    int64_t occludedSince_ = -1;
    bool confirmed_ = false;
    unsigned scanoutTrips_ = 0;
    HoldReason holdReason_ = HoldReason::Pending;
};

} // namespace nr::fg::vfg
