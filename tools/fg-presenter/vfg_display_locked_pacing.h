// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 DisplayLockedPacing.h; port modified 2026-12-16.
// Copyright (C) 2026 DosukaSOL and the Veyra contributors.
// allow: SIZE_OK — indivisible Veyra 2.2.5 fixed-refresh pacing state machine and allowance learner
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace nr::fg::vfg {

// Boundary conversions between OBS presenter nanoseconds (uint64_t, 1 ns)
// and Veyra fixed-refresh pacing ticks (int64_t, 100 ns).
[[nodiscard]] constexpr int64_t to_100ns(uint64_t ns) noexcept
{
    return static_cast<int64_t>(ns / 100ull);
}

[[nodiscard]] constexpr uint64_t from_100ns(int64_t ticks100ns) noexcept
{
    if (ticks100ns <= 0) return 0;
    const auto ticks = static_cast<uint64_t>(ticks100ns);
    if (ticks > UINT64_MAX / 100ull) return UINT64_MAX;
    return ticks * 100ull;
}

// Fixed-refresh display-locked presentation for live frame generation.
//
// Preserves Veyra 2.2.5 permanent invariants:
// 1. Symmetric bounded release (`safeReleaseFor`) keeps natural deadlines when
//    cleanly ahead of the latch and advances only into the safe window near latch.
// 2. `kHardMiss100ns` avoids dropping generated frames on minor sub-ms jitter
//    inside a conservative latch estimate.
// 3. `EligibilityInput` / `eligible()` strictly requires live FG, fixed-refresh
//    Automatic sync, no VRR, no custom cap, no provider-owned presentation,
//    fresh measured/virtual grid within +-2% of nominal, ratio in [0.9, 2.6],
//    and runway >= 3.0 ms.
class DisplayLockedPacing {
public:
    struct Grid {
        int64_t vblank = 0;
        double period = 0.0;
        double latch = 0.0;
    };

    enum class Kind { OnTime, Held, Repeat, Behind, TooLate };

    struct Decision {
        int64_t target = 0;
        int64_t release = 0;
        int64_t latest = 0;
        bool drop = false;
        bool nearIntegerRatio = false;
        Kind kind = Kind::OnTime;
    };

    static constexpr int64_t kEarlyBand100ns = 10000;
    static constexpr int64_t kHoldBand100ns = 3000;
    static constexpr int64_t kRepeatSlipHoldBand100ns = 15000;
    static constexpr int64_t kLateSlipHoldBand100ns = 10000;
    static constexpr int64_t kRepeatSlipGraceWindow100ns = 20000000;
    static constexpr int64_t kDriftMeasureSpan100ns = 10000000;
    static constexpr int64_t kFasterDriftMargin100ns = 3000;
    static constexpr unsigned kRepeatSlipGraceFrames = 60;
    static constexpr unsigned kRepeatSlipMaxGraceFrames = 240;
    static constexpr unsigned kLateSlipGraceFrames = 2;
    static constexpr int64_t kGuard100ns = 3000;
    static constexpr int64_t kReleaseSafety100ns = 25000;
    static constexpr int64_t kReleasePhaseStep100ns = 2000;
    static constexpr int64_t kGraphOverlapReserve100ns = 30000;
    static constexpr int64_t kHardMiss100ns = 2000;
    static constexpr int64_t kPreparedFlip100ns = 3500;
    static constexpr int64_t kUnpreparedFlip100ns = 10000;
    static constexpr int64_t kScanoutReviewDelay100ns = 50000;
    static constexpr int64_t kMultiRefreshHoldBand100ns = 5000;
    static constexpr int64_t kMultiRefreshForwardJitter100ns = 40000;
    static constexpr int64_t kMultiRefreshPostSlipBand100ns = 35000;
    static constexpr int64_t kMultiRefreshSlipGraceWindow100ns = 40000000;
    static constexpr int64_t kSlowerDriftMargin100ns = 3000;
    static constexpr int64_t kSlowDriftMeasureSpan100ns = 40000000;
    static constexpr double kMultiRefreshCadenceJitter = 0.40;
    static constexpr double kIntegerRatioTolerance = 0.08;
    static constexpr double kMaxIntegerRatioTolerance = 0.16;
    static constexpr double kNominalSlotJitter = 0.26;
    static constexpr unsigned kAnchorFrames = 3;

    struct EligibilityInput {
        bool appFg = false;
        bool liveStream = false;
        bool timelinePaced = false;
        bool pairFgHeld = false;
        bool disabled = false;
        bool hasLease = false;
        unsigned batchCount = 0;
        bool automaticSync = false;
        bool customOutputRate = false;
        bool providerOwnedPresentation = false;
        bool vrrSync = false;
        bool driverVrr = false;
        bool virtualGrid = false;
        bool gridMeasured = false;
        int64_t now100ns = 0;
        int64_t lastVblank100ns = 0;
        double period100ns = 0.0;
        double nominalPeriod100ns = 0.0;
        double latch100ns = 0.0;
        double sourceIntervalMs = 0.0;
    };

    struct DecideInput {
        int64_t deadline = 0;
        int64_t now = 0;
        bool generated = false;
        int64_t expectedFlip = kPreparedFlip100ns;
        int64_t allowance = kEarlyBand100ns;
        int64_t nextDeadline = 0;
        double nominalStep = 0.0;
        int64_t graphReserve = 0;
    };

    struct PresentReport {
        int64_t deadline = 0;
        int64_t presentTime = 0;
    };

    [[nodiscard]] static bool eligible(const EligibilityInput& in) noexcept
    {
        if (!in.appFg || !in.liveStream || !in.timelinePaced || in.pairFgHeld || in.disabled ||
            !in.hasLease || in.batchCount <= 1 || !in.automaticSync || in.customOutputRate ||
            in.providerOwnedPresentation || in.vrrSync || in.driverVrr) {
            return false;
        }
        if (!std::isfinite(in.period100ns) || !std::isfinite(in.nominalPeriod100ns) ||
            !std::isfinite(in.latch100ns) || !std::isfinite(in.sourceIntervalMs) ||
            in.latch100ns < 0.0 || in.sourceIntervalMs <= 0.0) {
            return false;
        }
        const bool gridFresh = in.virtualGrid ||
            (in.lastVblank100ns > 0 && in.now100ns >= in.lastVblank100ns &&
             in.now100ns - in.lastVblank100ns < 10000000);
        const bool periodValid = (in.gridMeasured || in.virtualGrid) && in.period100ns >= 55000.0 &&
            (in.virtualGrid ||
             (in.nominalPeriod100ns > 0.0 &&
              std::abs(in.period100ns - in.nominalPeriod100ns) <= 0.02 * in.nominalPeriod100ns));
        const double outputInterval = in.sourceIntervalMs * 10000.0 /
            static_cast<double>((std::max)(1u, in.batchCount));
        const double ratio = in.period100ns > 0.0 ? outputInterval / in.period100ns : 0.0;
        const double runway = in.period100ns - in.latch100ns -
            static_cast<double>(kGuard100ns + kPreparedFlip100ns);
        return gridFresh && periodValid && ratio >= 0.9 && ratio <= 2.6 && runway >= 30000.0;
    }

    void reset() noexcept
    {
        lastTarget_ = 0;
        lastDeadline_ = 0;
        postSlipBand_ = 0;
        lastReleaseLead_ = 0;
        predictedMissTarget_ = 0;
        anchoredCount_ = 0;
        postSlipGrace_ = 0;
        driftAnchorDeadline_ = 0;
        driftRefreshes_ = 0;
        lastStepInt_ = 0;
        slowAnchorDeadline_ = 0;
        slowRefreshes_ = 0;
        fasterThanPanel_ = false;
        slowerThanPanel_ = false;
    }

    [[nodiscard]] bool locked() const noexcept { return lastTarget_ != 0; }
    [[nodiscard]] bool anchored() const noexcept { return anchoredCount_ >= kAnchorFrames; }
    [[nodiscard]] unsigned anchoredCount() const noexcept { return anchoredCount_; }
    [[nodiscard]] bool awaitingScanoutConfirmation() const noexcept { return predictedMissTarget_ != 0; }
    [[nodiscard]] int64_t scanoutReviewTime() const noexcept
    {
        return predictedMissTarget_ ? predictedMissTarget_ + kScanoutReviewDelay100ns : 0;
    }

    [[nodiscard]] bool confirmPreviousVblank(int64_t shown, const Grid& grid) noexcept
    {
        if (!predictedMissTarget_ || shown <= 0 || !std::isfinite(grid.period) || grid.period <= 0.0)
            return false;
        const bool usedIntendedSlot =
            std::abs(static_cast<double>(shown - predictedMissTarget_)) <= grid.period / 8.0;
        predictedMissTarget_ = 0;
        if (usedIntendedSlot) lastTarget_ = shown;
        return usedIntendedSlot;
    }

    [[nodiscard]] Decision decide(const Grid& grid, const DecideInput& in) const noexcept
    {
        Decision d;
        if (!std::isfinite(grid.period) || grid.period <= 0.0 ||
            !std::isfinite(grid.latch) || grid.latch < 0.0) {
            return d;
        }
        const double period = grid.period;
        const int64_t latchTicks = static_cast<int64_t>(std::llround(grid.latch));
        const double nominalStep = std::isfinite(in.nominalStep) ? in.nominalStep : 0.0;
        const int64_t graphReserve = (std::max)(int64_t{0}, in.graphReserve);
        const auto vblankAt = [&](double index) noexcept {
            return grid.vblank + static_cast<int64_t>(std::llround(index * period));
        };
        const auto latchOf = [&](int64_t vblank) noexcept {
            return vblank - latchTicks - kPreparedFlip100ns;
        };

        double cadenceIndex = 0.0;
        bool keepReleasePhase = false;
        const auto safeReleaseFor = [&](double idx, int64_t tgt) noexcept {
            const int64_t earliestSafe = vblankAt(idx - 1.0) + kGuard100ns;
            const int64_t safeLatest = (std::max)(earliestSafe,
                tgt - latchTicks - kUnpreparedFlip100ns - kReleaseSafety100ns - graphReserve);
            const int64_t mediaRelease = (std::clamp)(in.deadline, earliestSafe, safeLatest);
            if (!keepReleasePhase || idx != cadenceIndex) return mediaRelease;
            const int64_t lead = (std::clamp)(tgt - mediaRelease,
                lastReleaseLead_ - kReleasePhaseStep100ns,
                lastReleaseLead_ + kReleasePhaseStep100ns);
            return (std::clamp)(tgt - lead,
                (std::max)(earliestSafe, mediaRelease - kEarlyBand100ns),
                (std::min)(safeLatest, mediaRelease + kEarlyBand100ns));
        };

        const int64_t allowance = (std::clamp)(in.allowance, int64_t{0}, kEarlyBand100ns);
        const int64_t earliest = in.deadline - allowance;
        const double naturalIndex = std::ceil(
            (static_cast<double>(earliest - grid.vblank) + grid.latch +
             static_cast<double>(kPreparedFlip100ns)) / period);
        double targetIndex = naturalIndex;
        int64_t target = vblankAt(targetIndex);

        double lastIndex = 0.0;
        if (lastTarget_) {
            lastIndex = std::round(static_cast<double>(lastTarget_ - grid.vblank) / period);
            const double rawStep = static_cast<double>(in.deadline - lastDeadline_) / period;
            const double nearestInt = (std::max)(1.0, std::round(rawStep));
            const double ratioTol = (std::min)(kMaxIntegerRatioTolerance,
                kIntegerRatioTolerance * nearestInt);
            const double slotJitter =
                (nearestInt >= 2.0 && lastStepInt_ == static_cast<int64_t>(nearestInt))
                    ? kMultiRefreshCadenceJitter
                    : kNominalSlotJitter;
            const bool steadyNominalSlot = std::abs(nominalStep - nearestInt) < ratioTol &&
                std::abs(rawStep - nearestInt) < slotJitter;
            const bool nearIntegerRatio = steadyNominalSlot ||
                std::abs(rawStep - nearestInt) < ratioTol;
            d.nearIntegerRatio = nearIntegerRatio;

            const int64_t next = vblankAt(lastIndex + 1.0);
            const int64_t lastVblank = vblankAt(lastIndex);
            const bool sameRefreshAsLast =
                static_cast<int64_t>(std::llround(naturalIndex)) ==
                static_cast<int64_t>(std::llround(lastIndex));

            if (nearIntegerRatio) {
                cadenceIndex = lastIndex + nearestInt;
                keepReleasePhase = anchored() && lastStepInt_ == static_cast<int64_t>(nearestInt);
                const int64_t continuity = vblankAt(cadenceIndex);
                const int64_t continuityRelease = safeReleaseFor(lastIndex + nearestInt, continuity);
                const bool continuityReachable =
                    (std::max)(in.now, continuityRelease) + in.expectedFlip <= continuity - latchTicks;
                const bool canAbsorbPhaseJitter = steadyNominalSlot &&
                    targetIndex == cadenceIndex + 1.0 &&
                    in.deadline - continuityRelease <= static_cast<int64_t>(std::llround(period * 0.75));
                const bool canAbsorbMultiRefreshJitter = steadyNominalSlot && nearestInt >= 2.0 &&
                    lastStepInt_ == static_cast<int64_t>(nearestInt) &&
                    targetIndex == cadenceIndex + 1.0 &&
                    in.deadline - (latchOf(continuity) + allowance) <=
                        (std::min)(kMultiRefreshForwardJitter100ns,
                            static_cast<int64_t>(std::llround(period * 0.5)));
                if (target > continuity && continuityReachable &&
                    (canAbsorbPhaseJitter || canAbsorbMultiRefreshJitter ||
                     in.deadline - (latchOf(continuity) + allowance) <= kHoldBand100ns)) {
                    targetIndex = lastIndex + nearestInt;
                    target = continuity;
                    d.kind = Kind::Held;
                } else if (target < next) {
                    const int64_t backwardHold = postSlipGrace_ > 0
                        ? (std::max)(kHoldBand100ns,
                            (std::min)(postSlipBand_, static_cast<int64_t>(std::llround(period * 0.15))))
                        : kHoldBand100ns;
                    const bool boundedSlotHold = steadyNominalSlot && continuityReachable &&
                        continuityRelease - in.deadline <= kEarlyBand100ns;
                    d.kind = (sameRefreshAsLast &&
                              (boundedSlotHold || latchOf(lastVblank) - in.deadline <= backwardHold))
                        ? Kind::Held
                        : Kind::Behind;
                    targetIndex = lastIndex + 1.0;
                    target = next;
                } else if (target < continuity &&
                           lastStepInt_ == static_cast<int64_t>(std::llround(nearestInt))) {
                    const int64_t backwardHoldMult = postSlipGrace_ > 0
                        ? (std::max)(kMultiRefreshHoldBand100ns,
                            slowerThanPanel_
                                ? (std::min)((std::max)(postSlipBand_, kMultiRefreshPostSlipBand100ns),
                                    static_cast<int64_t>(std::llround(period * 0.45)))
                                : (std::min)(postSlipBand_,
                                    static_cast<int64_t>(std::llround(period * 0.30))))
                        : kMultiRefreshHoldBand100ns;
                    const double prevStepIndex = lastIndex + nearestInt - 1.0;
                    const int64_t prevStepVblank = vblankAt(prevStepIndex);
                    const bool oneRefreshBelowContinuity =
                        static_cast<int64_t>(std::llround(naturalIndex)) ==
                        static_cast<int64_t>(std::llround(prevStepIndex));
                    const bool boundedSlotHold = steadyNominalSlot && continuityReachable &&
                        continuityRelease - in.deadline <= kEarlyBand100ns;
                    if (oneRefreshBelowContinuity &&
                        (boundedSlotHold || latchOf(prevStepVblank) - in.deadline <= backwardHoldMult)) {
                        targetIndex = lastIndex + nearestInt;
                        target = continuity;
                        d.kind = Kind::Held;
                    }
                } else if (target > continuity) {
                    d.kind = Kind::Repeat;
                }
            } else {
                const double pulldownMaxStep = (std::max)(1.0, std::ceil(rawStep));
                const int64_t pulldownMax = vblankAt(lastIndex + pulldownMaxStep);
                if (target < next) {
                    d.kind = (sameRefreshAsLast && latchOf(lastVblank) - in.deadline <= kHoldBand100ns)
                        ? Kind::Held
                        : Kind::Behind;
                    targetIndex = lastIndex + 1.0;
                    target = next;
                } else if (target > pulldownMax) {
                    d.kind = Kind::Repeat;
                }
            }
        }

        d.target = target;
        d.release = safeReleaseFor(targetIndex, target);
        d.latest = latchOf(target);
        const int64_t presentAt = (std::max)(in.now, d.release);
        if (presentAt > target - latchTicks) d.kind = Kind::TooLate;
        bool hardTooLate = (d.kind == Kind::TooLate) && (presentAt >= target - kHardMiss100ns);
        if (in.generated && (hardTooLate || d.kind == Kind::Behind) && in.nextDeadline > in.deadline) {
            const double earliestReachableIdx = std::ceil(
                (static_cast<double>(in.now + in.expectedFlip - grid.vblank) + grid.latch) / period);
            double salvageIdx = (std::max)(hardTooLate ? targetIndex + 1.0 : targetIndex,
                earliestReachableIdx);
            if (lastTarget_) salvageIdx = (std::max)(salvageIdx, lastIndex + 1.0);
            const int64_t nextEarliest = in.nextDeadline - allowance - kHoldBand100ns;
            const double nextNaturalIdx = std::ceil(
                (static_cast<double>(nextEarliest - grid.vblank) + grid.latch +
                 static_cast<double>(kPreparedFlip100ns)) / period);
            if (static_cast<int64_t>(std::llround(salvageIdx)) <
                static_cast<int64_t>(std::llround(nextNaturalIdx))) {
                const int64_t salvageTarget = vblankAt(salvageIdx);
                const int64_t salvageRelease = safeReleaseFor(salvageIdx, salvageTarget);
                if ((std::max)(in.now, salvageRelease) + in.expectedFlip <= salvageTarget - latchTicks) {
                    targetIndex = salvageIdx;
                    target = salvageTarget;
                    d.target = salvageTarget;
                    d.release = salvageRelease;
                    d.latest = latchOf(salvageTarget);
                    d.kind = (!lastTarget_ ||
                              static_cast<int64_t>(std::llround(salvageIdx)) >
                              static_cast<int64_t>(std::llround(lastIndex)) + 1)
                        ? Kind::Repeat
                        : Kind::Held;
                    hardTooLate = false;
                }
            }
        }
        d.drop = in.generated && (anchoredCount_ >= kAnchorFrames) &&
            (d.kind == Kind::Behind || hardTooLate);
        return d;
    }

    void presented(const Decision& d, const Grid& grid, PresentReport report) noexcept
    {
        if (!std::isfinite(grid.period) || grid.period <= 0.0 ||
            !std::isfinite(grid.latch) || grid.latch < 0.0) {
            return;
        }
        const int64_t latchTicks = static_cast<int64_t>(std::llround(grid.latch));
        const bool late = report.presentTime > d.target - latchTicks;
        predictedMissTarget_ = 0;
        double contentStepPeriod = grid.period;
        if (lastDeadline_) {
            const double rawStep = static_cast<double>(report.deadline - lastDeadline_) / grid.period;
            const double nearestInt = (std::max)(1.0, std::round(rawStep));
            const double ratioTol = (std::min)(kMaxIntegerRatioTolerance,
                kIntegerRatioTolerance * nearestInt);
            const int64_t stepInt = std::abs(rawStep - nearestInt) < ratioTol
                ? static_cast<int64_t>(std::llround(nearestInt))
                : (lastStepInt_ >= 2 &&
                   std::abs(rawStep - static_cast<double>(lastStepInt_)) < kMultiRefreshCadenceJitter
                       ? lastStepInt_
                       : 0);
            if (stepInt > 0) {
                lastStepInt_ = stepInt;
                contentStepPeriod = grid.period * static_cast<double>(stepInt);
                if (driftRefreshes_ == 0) driftAnchorDeadline_ = lastDeadline_;
                driftRefreshes_ += lastStepInt_;
                const double expectedSpan = static_cast<double>(driftRefreshes_) * grid.period;
                if (expectedSpan >= static_cast<double>(kDriftMeasureSpan100ns)) {
                    const double actualSpan = static_cast<double>(report.deadline - driftAnchorDeadline_);
                    fasterThanPanel_ = (actualSpan < expectedSpan - static_cast<double>(kFasterDriftMargin100ns));
                    driftAnchorDeadline_ = report.deadline;
                    driftRefreshes_ = 0;
                }
                if (slowRefreshes_ == 0) slowAnchorDeadline_ = lastDeadline_;
                slowRefreshes_ += stepInt;
                const double slowExpected = static_cast<double>(slowRefreshes_) * grid.period;
                if (slowExpected >= static_cast<double>(kSlowDriftMeasureSpan100ns)) {
                    const double slowActual = static_cast<double>(report.deadline - slowAnchorDeadline_);
                    slowerThanPanel_ =
                        slowActual > slowExpected + static_cast<double>(kSlowerDriftMargin100ns) * slowExpected / 1e7;
                    slowAnchorDeadline_ = report.deadline;
                    slowRefreshes_ = 0;
                }
            } else {
                lastStepInt_ = 0;
                driftRefreshes_ = 0;
                slowRefreshes_ = 0;
                slowerThanPanel_ = false;
            }
        }
        if (late) {
            const double actualIndex = std::ceil(
                (static_cast<double>(report.presentTime - grid.vblank) + grid.latch) / grid.period);
            const int64_t actualVblank = grid.vblank + static_cast<int64_t>(std::llround(actualIndex * grid.period));
            const int64_t nextVblank = d.target + static_cast<int64_t>(std::llround(grid.period));
            lastTarget_ = (std::max)(nextVblank, actualVblank);
            if (lastTarget_ == nextVblank) predictedMissTarget_ = d.target;
        } else {
            lastTarget_ = d.target;
        }
        lastDeadline_ = report.deadline;
        lastReleaseLead_ = d.target - d.release;
        const int64_t graceWindow = (slowerThanPanel_ && lastStepInt_ >= 2)
            ? kMultiRefreshSlipGraceWindow100ns
            : kRepeatSlipGraceWindow100ns;
        const unsigned beatGraceFrames = contentStepPeriod > 0.0
            ? (std::clamp)(static_cast<unsigned>(std::ceil(static_cast<double>(graceWindow) / contentStepPeriod)),
                kRepeatSlipGraceFrames, kRepeatSlipMaxGraceFrames)
            : kRepeatSlipGraceFrames;
        const int64_t latchOfTarget = d.target - latchTicks - kPreparedFlip100ns;
        const bool nearLatchBeatSlip = late && !fasterThanPanel_ &&
            (latchOfTarget - report.deadline <= kRepeatSlipHoldBand100ns);
        if (d.kind == Kind::Repeat || nearLatchBeatSlip) {
            postSlipGrace_ = (std::max)(postSlipGrace_, beatGraceFrames);
            postSlipBand_ = (std::max)(postSlipBand_, kRepeatSlipHoldBand100ns);
        } else if (late) {
            if (postSlipGrace_ == 0) postSlipBand_ = kLateSlipHoldBand100ns;
            postSlipGrace_ = (std::max)(postSlipGrace_, kLateSlipGraceFrames);
        } else if (postSlipGrace_ > 0) {
            if (--postSlipGrace_ == 0) postSlipBand_ = 0;
        }
        if (!late && d.kind == Kind::OnTime) {
            if (anchoredCount_ < kAnchorFrames) ++anchoredCount_;
        } else if (anchoredCount_ < kAnchorFrames &&
                   (late || d.kind == Kind::Behind || d.kind == Kind::TooLate)) {
            anchoredCount_ = 0;
        }
    }

private:
    int64_t lastTarget_ = 0;
    int64_t lastDeadline_ = 0;
    int64_t postSlipBand_ = 0;
    int64_t driftAnchorDeadline_ = 0;
    int64_t driftRefreshes_ = 0;
    int64_t lastStepInt_ = 0;
    int64_t slowAnchorDeadline_ = 0;
    int64_t slowRefreshes_ = 0;
    int64_t lastReleaseLead_ = 0;
    int64_t predictedMissTarget_ = 0;
    unsigned anchoredCount_ = 0;
    unsigned postSlipGrace_ = 0;
    bool fasterThanPanel_ = false;
    bool slowerThanPanel_ = false;
};

class LockEarlyAllowance {
public:
    static constexpr std::size_t kMinSamples = 30;
    static constexpr int64_t kMargin100ns = 2000;
    static constexpr int64_t kStep100ns = 1000;

    void reset() noexcept
    {
        samples_.fill(0);
        count_ = 0;
        next_ = 0;
        value_ = 0;
    }

    [[nodiscard]] int64_t value() const noexcept { return value_; }

    void observe(int64_t slack) noexcept
    {
        samples_[next_] = slack;
        next_ = (next_ + 1) % samples_.size();
        count_ = (std::min)(count_ + 1, samples_.size());
        if (count_ < kMinSamples) return;
        auto values = samples_;
        const auto index = count_ / 20;
        std::nth_element(values.begin(),
            values.begin() + static_cast<std::ptrdiff_t>(index),
            values.begin() + static_cast<std::ptrdiff_t>(count_));
        const int64_t target = (std::clamp)(values[index] - kMargin100ns,
            int64_t{0}, DisplayLockedPacing::kEarlyBand100ns);
        if (target >= value_ + kStep100ns || target <= value_ - kStep100ns ||
            (target == 0 && value_ != 0 && target < value_)) {
            value_ = target;
        }
    }

private:
    std::array<int64_t, 120> samples_{};
    std::size_t count_ = 0;
    std::size_t next_ = 0;
    int64_t value_ = 0;
};

} // namespace nr::fg::vfg
