// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace nr::fg::vfg {

struct Rational {
    int64_t num = 0;
    int32_t den = 1;
    bool known = true;

    [[nodiscard]] static constexpr Rational unknown() noexcept { return Rational{0, 1, false}; }
    [[nodiscard]] constexpr bool isUnknown() const noexcept { return !known; }
};

[[nodiscard]] inline int64_t liveSourceInterval100ns(Rational duration, double nominalFps) noexcept
{
    if (!duration.isUnknown() && duration.den > 0 && duration.num > 0) {
        return static_cast<int64_t>(std::clamp(
            static_cast<long double>(duration.num) * 10'000'000.0L / static_cast<long double>(duration.den),
            10'000.0L, 1'000'000.0L) + 0.5L);
    }
    if (std::isfinite(nominalFps) && nominalFps >= 10.0 && nominalFps <= 1000.0) {
        return static_cast<int64_t>(std::llround(10'000'000.0 / nominalFps));
    }
    return 200'000;
}

[[nodiscard]] inline int64_t livePhaseInterval100ns(
    Rational duration, double nominalFps, bool compositor) noexcept
{
    return liveSourceInterval100ns(compositor ? Rational::unknown() : duration, nominalFps);
}

// Variable-refresh capture often retains the negotiated maximum-rate sample duration.
// The actual A/B source span controls interpolation, never a stale/reset predecessor.
[[nodiscard]] inline int64_t capturePairInterval100ns(
    Rational duration, double nominalFps, double previousPtsMs, double ptsMs, bool reset) noexcept
{
    const double span = ptsMs - previousPtsMs;
    if (!reset && std::isfinite(span) && span >= 1.0 && span <= 100.0) {
        return static_cast<int64_t>(std::llround(span * 10'000.0));
    }
    return liveSourceInterval100ns(duration, nominalFps);
}

// Admission and interpolation keep the exact A/B span. Judge sustained GPU
// cost on a short run of near-nominal capture pairs instead: one short PTS
// followed by a compensating long one must not disable phase learning for 2 s.
class CapturePairBudgetClock {
public:
    static constexpr std::size_t kWindow = 8;

    void reset() noexcept
    {
        spans_.fill(0);
        sum_ = 0;
        period_ = 0;
        next_ = 0;
        count_ = 0;
    }

    [[nodiscard]] int64_t observe(int64_t span, int64_t period) noexcept
    {
        if (period_ != period) reset();
        constexpr int64_t maxSafePeriod = (std::numeric_limits<int64_t>::max)() / 16;
        if (period <= 0 || period > maxSafePeriod) {
            reset();
            return span;
        }
        const int64_t tolerance = period / 8;
        if (span < period - tolerance || span > period + tolerance) {
            reset();
            return span;
        }
        period_ = period;
        if (count_ == spans_.size()) sum_ -= spans_[next_];
        else ++count_;
        spans_[next_] = span;
        next_ = (next_ + 1) % spans_.size();
        sum_ += span;
        return interval();
    }

    // At 2x a sustainable pair has at most one interval of GPU work and
    // half an interval to the midpoint. The legacy delay includes one interval
    // and base work already. The deadline margin is added separately.
    [[nodiscard]] int64_t limit2x(int64_t allowance, int64_t base, int64_t margin) const noexcept
    {
        if (!count_) return allowance;
        const int64_t clampedBase = (std::max<int64_t>)(0, base);
        const int64_t clampedMargin = (std::max<int64_t>)(0, margin);
        const int64_t half = interval() / 2;
        const int64_t afterBase = clampedBase < half ? half - clampedBase : 0;
        const int64_t ceiling = clampedMargin < afterBase ? afterBase - clampedMargin : 0;
        return (std::min)(allowance, ceiling);
    }

    [[nodiscard]] bool active() const noexcept { return count_ > 0; }
    [[nodiscard]] std::size_t count() const noexcept { return count_; }
    [[nodiscard]] int64_t windowInterval100ns() const noexcept { return count_ ? interval() : 0; }

private:
    [[nodiscard]] int64_t interval() const noexcept
    {
        return (std::min)(period_, sum_ / static_cast<int64_t>(count_));
    }

    std::array<int64_t, kWindow> spans_{};
    int64_t sum_ = 0;
    int64_t period_ = 0;
    std::size_t next_ = 0;
    std::size_t count_ = 0;
};

// Eligibility inputs for bounded 2x live capture phase/budget stabilization:
// local VFG 2x on fixed refresh, normal transport cadence, non-custom rate,
// non-smooth latency profile, without history/discontinuity/gap breaks.
struct Capture2xPhaseEligibility {
    bool live = false;
    bool localVfg = false;
    bool hasPlan = false;
    bool continuous = false;
    bool historyReset = false;
    bool flowCut = false;
    bool repairing = false;
    bool halfRate = false;
    bool stretched = false;
    bool promoted = false;
    bool variable = false;
    bool holdInterval = false;
    bool fixedRefresh = false;
    bool customOutputRate = false;
    bool smoothProfile = false;
    uint32_t sessionMultiplier = 1;
    uint32_t activeMultiplier = 1;

    [[nodiscard]] constexpr bool eligible() const noexcept
    {
        return live && localVfg && hasPlan && continuous && !historyReset && !flowCut &&
            !repairing && !halfRate && !stretched && !promoted && !variable && !holdInterval &&
            fixedRefresh && !customOutputRate && !smoothProfile &&
            sessionMultiplier == 2 && activeMultiplier == 2;
    }
};

// Prefer the negotiated transport period when it matches the locked source
// cadence (e.g. exact 59.94 Hz vs nominal 60 Hz band); otherwise keep cadence.
[[nodiscard]] inline uint64_t resolveCapture2xPeriodNs(
    uint64_t cadencePeriodNs, uint64_t transportIntervalNs) noexcept
{
    if (transportIntervalNs > 0 && cadencePeriodNs > 0) {
        const uint64_t diff = cadencePeriodNs > transportIntervalNs
            ? cadencePeriodNs - transportIntervalNs
            : transportIntervalNs - cadencePeriodNs;
        if (diff <= transportIntervalNs / 8) return transportIntervalNs;
    }
    return cadencePeriodNs ? cadencePeriodNs : transportIntervalNs;
}

// Exact A/B pair timestamp span in 100 ns ticks via integer subtraction first
// so large 64-bit timestamps (> 2^53) retain full 100 ns precision.
[[nodiscard]] inline int64_t capturePairSpan100ns(
    uint64_t previousPtsNs, uint64_t currentPtsNs, int64_t fallback100ns, bool reset) noexcept
{
    if (!reset && currentPtsNs > previousPtsNs) {
        const uint64_t spanNs = currentPtsNs - previousPtsNs;
        if (spanNs >= 1'000'000 && spanNs <= 100'000'000) {
            return static_cast<int64_t>(spanNs / 100ull);
        }
    }
    return fallback100ns;
}

struct Capture2xAllowance {
    bool hasEstimate = false;
    int64_t allowance100ns = 0;
};

struct Capture2xPhaseInput {
    Capture2xPhaseEligibility eligibility{};
    int64_t pairSpan100ns = 0;
    int64_t capturePeriod100ns = 0;
    int64_t nominalPeriod100ns = 0;
    int64_t baseWork100ns = 0;
    int64_t margin100ns = 0;
    int64_t fallbackLead100ns = 0;
};

struct Capture2xPhaseOutput {
    bool bounded = false;
    bool windowActive = false;
    int64_t budgetInterval100ns = 0;
    int64_t learnedAllowance100ns = 0;
    int64_t fgPhaseAllowance100ns = 0;
    int64_t extraPhase100ns = 0;
};

// Judge sustained 2x capture load on near-nominal pair spans and cap extra
// phase so base work + extra phase + deadline margin never exceed half a period.
template<class LearnAllowance>
[[nodiscard]] inline Capture2xPhaseOutput evaluateCapture2xPhase(
    CapturePairBudgetClock& clock, const Capture2xPhaseInput& in,
    LearnAllowance&& learnAllowance) noexcept(noexcept(learnAllowance(int64_t{})))
{
    Capture2xPhaseOutput out{};
    out.bounded = in.eligibility.eligible();
    if (!out.bounded) {
        clock.reset();
        out.budgetInterval100ns = in.nominalPeriod100ns;
        return out;
    }
    out.budgetInterval100ns = clock.observe(in.pairSpan100ns, in.capturePeriod100ns);
    out.windowActive = clock.active();

    const Capture2xAllowance learned = learnAllowance(out.budgetInterval100ns);
    out.learnedAllowance100ns = learned.allowance100ns;
    const int64_t clampedBase = (std::max<int64_t>)(0, in.baseWork100ns);
    const int64_t clampedMargin = (std::max<int64_t>)(0, in.margin100ns);
    out.fgPhaseAllowance100ns = clock.limit2x(learned.allowance100ns, clampedBase, clampedMargin);

    if (!out.windowActive) {
        out.extraPhase100ns = (std::max<int64_t>)(0, in.fallbackLead100ns);
        return out;
    }

    const int64_t halfInterval = clock.windowInterval100ns() / 2;
    const int64_t maxExtra = clampedMargin < halfInterval ? halfInterval - clampedMargin : 0;
    if (!learned.hasEstimate) {
        out.extraPhase100ns = (std::clamp)(in.fallbackLead100ns, int64_t{0}, maxExtra);
    } else {
        const int64_t boundedBase = (std::min)(clampedBase, maxExtra);
        const int64_t boundedFg = (std::max<int64_t>)(0, out.fgPhaseAllowance100ns);
        constexpr int64_t maxI64 = (std::numeric_limits<int64_t>::max)();
        const int64_t totalExtra = boundedBase <= maxI64 - boundedFg
            ? boundedBase + boundedFg
            : maxExtra;
        out.extraPhase100ns = (std::clamp)(totalExtra, int64_t{0}, maxExtra);
    }
    return out;
}

// Compute the bounded 2x real-frame presentation target (ns), strictly capped
// at anchor + 1.5 * periodNs so queue depth and latency cannot grow.
[[nodiscard]] inline uint64_t boundedCapture2xTargetNs(
    uint64_t anchorBaseNs, uint64_t arrivalNs, uint64_t periodNs, int64_t extraPhase100ns) noexcept
{
    constexpr uint64_t maxU64 = (std::numeric_limits<uint64_t>::max)();
    const uint64_t rawExtraNs = extraPhase100ns > 0
        ? (static_cast<uint64_t>(extraPhase100ns) > maxU64 / 100ull
            ? maxU64
            : static_cast<uint64_t>(extraPhase100ns) * 100ull)
        : 0ull;
    const uint64_t extraNs = (std::min)(rawExtraNs, periodNs / 2);
    const uint64_t phaseNs = periodNs <= maxU64 - extraNs ? periodNs + extraNs : maxU64;
    const uint64_t targetNs = anchorBaseNs <= maxU64 - phaseNs ? anchorBaseNs + phaseNs : maxU64;
    return (std::max)(arrivalNs, targetNs);
}

// Unlike the player, OBS already has a scheduled target. A learned phase
// is allowed to spend less of that lead, never add to it. Bound late PTS
// jumps by the callback clock; carrying an early PTS forward loses cutoffs.
[[nodiscard]] inline uint64_t capture2xObsTarget(uint64_t scheduled, uint64_t predecessor,
    uint64_t period, uint64_t learned) noexcept
{
    const auto target = (std::min)(scheduled, learned);
    // Do not cross the prior original and trigger follow_queued's full-period
    // recovery. Leave genuine bunching to the original recovery path.
    if (predecessor && (target <= predecessor || target - predecessor <= (period + 1) / 2))
        return scheduled;
    return target;
}

[[nodiscard]] inline int64_t fixedHalfRateRephaseDeadline(
    int64_t deadline, int64_t previousDeadline, int64_t transportPeriod) noexcept
{
    if (previousDeadline <= 0 || transportPeriod <= 0) return deadline;
    return (std::max)(deadline, previousDeadline + transportPeriod);
}

[[nodiscard]] inline constexpr bool livePacesSourcePts(
    bool fg, bool physicalCapture, bool screenCapture) noexcept
{
    return fg || !(physicalCapture || screenCapture);
}

[[nodiscard]] inline double livePairHoldMs(
    bool hasGenerated, double realPtsMs, double generatedPtsMs) noexcept
{
    if (!hasGenerated || !std::isfinite(realPtsMs) || !std::isfinite(generatedPtsMs)) return 0.0;
    return std::clamp(realPtsMs - generatedPtsMs, 0.0, 1000.0 / 30.0);
}

// 2nd-order PLL presentation anchor for live FG pairs (PTS + tracked callback offset).
// One outlier callback beyond min(interval/3, 8 ms) does not move the line; a second
// consecutive outlier on the same side snaps immediately.
class LiveArrivalSmoother {
public:
    static constexpr double kGain = 0.1;
    static constexpr double kDriftGain = kGain * kGain / 4.0;
    static constexpr int64_t kLead100ns = 5000;
    static constexpr int64_t kPairLead100ns = 2000;

    void reset() noexcept
    {
        offset_ = 0.0;
        drift_ = 0.0;
        outside_ = 0.0;
        samples_ = 0;
    }

    [[nodiscard]] int64_t anchor(
        int64_t source, int64_t callback, int64_t interval, int64_t lead = kLead100ns) noexcept
    {
        const double measured = static_cast<double>(callback - source);
        const double error = measured - offset_;
        const int64_t bound = (std::min<int64_t>)(interval / 3, 80'000);
        const bool outside = samples_ > 0 && std::abs(error) > static_cast<double>(bound);
        if (outside && error * outside_ <= 0.0) {
            outside_ = error;
        } else if (outside || samples_ == 0) {
            snaps_ += samples_ > 0 ? 1u : 0u;
            offset_ = measured;
            outside_ = 0.0;
            samples_ = 1;
        } else {
            outside_ = 0.0;
            samples_ = (std::min)(samples_ + 1u, 10u);
            if (samples_ < 10u) {
                offset_ += error / static_cast<double>(samples_);
            } else {
                offset_ += kGain * error + drift_;
                drift_ += kDriftGain * error;
            }
            jitter_ += 0.02 * (std::abs(error) - jitter_);
        }
        return source + static_cast<int64_t>(std::llround(offset_)) - lead;
    }

    [[nodiscard]] int64_t contentAnchor(
        int64_t contentPts, int64_t samplePts, int64_t callback, int64_t transportInterval) noexcept
    {
        return anchor(samplePts, callback, transportInterval) + (contentPts - samplePts) +
            transportInterval / 2;
    }

    [[nodiscard]] double jitterMs() const noexcept { return jitter_ / 10'000.0; }
    [[nodiscard]] double driftPpm(int64_t interval) const noexcept
    {
        return interval > 0 ? drift_ / static_cast<double>(interval) * 1e6 : 0.0;
    }
    [[nodiscard]] uint64_t snaps() const noexcept { return snaps_; }

private:
    double offset_ = 0.0;
    double drift_ = 0.0;
    double jitter_ = 0.0;
    double outside_ = 0.0;
    unsigned samples_ = 0;
    uint64_t snaps_ = 0;
};

// Smooth ready-driven capture only when the PTS clock is regular and delivery is jittery.
// Returns 0 for the ready-driven path; holds a real frame at most min(8 ms, period / 2).
class LiveCapturePacer {
public:
    static constexpr int64_t kMaxHold100ns = 80'000;
    static constexpr unsigned kWarmupFrames = 24;

    void reset() noexcept { *this = {}; }

    [[nodiscard]] int64_t deadline(int64_t pts, int64_t arrival, int64_t period) noexcept
    {
        if (arrival <= 0 || period <= 0) {
            reset();
            return 0;
        }
        const int64_t ptsDelta = pts - lastPts_;
        const int64_t arrivalDelta = arrival - lastArrival_;
        if (lastArrival_ != 0) {
            if (std::abs(ptsDelta - period) > period / 10 || arrivalDelta <= 0 ||
                arrivalDelta > 2 * period || period != period_) {
                reset();
            } else {
                jitter_ += 0.04 * (std::abs(static_cast<double>(arrivalDelta - ptsDelta)) - jitter_);
                samples_ = (std::min)(samples_ + 1u, kWarmupFrames);
            }
        }
        lastPts_ = pts;
        lastArrival_ = arrival;
        period_ = period;
        const int64_t anchor = clock_.anchor(pts, arrival, period) + LiveArrivalSmoother::kLead100ns;

        if (samples_ < kWarmupFrames || jitter_ < (target_ != 0 ? 4500.0 : 10'000.0)) {
            target_ = 0;
            return 0;
        }

        const int64_t maxHold = (std::min)(kMaxHold100ns, period / 2);
        const int64_t reserve =
            (std::min)(maxHold, static_cast<int64_t>(std::llround(15'000.0 + 2.0 * jitter_)));
        int64_t due = anchor + reserve;
        if (target_ != 0) {
            const int64_t next = target_ + ptsDelta;
            const int64_t slew = (std::max<int64_t>)(1, period / 200);
            due = std::clamp(due, next - slew, next + slew);
        }
        target_ = due;
        return std::clamp(due, arrival, arrival + maxHold);
    }

    [[nodiscard]] double jitterMs() const noexcept { return jitter_ / 10'000.0; }

private:
    LiveArrivalSmoother clock_;
    int64_t lastPts_ = 0;
    int64_t lastArrival_ = 0;
    int64_t period_ = 0;
    int64_t target_ = 0;
    double jitter_ = 0.0;
    unsigned samples_ = 0;
};

inline constexpr int64_t kLiveGeneratedGrace100ns = 100'000;

[[nodiscard]] inline int64_t liveGeneratedGrace100ns(int64_t callback, int64_t anchor) noexcept
{
    return kLiveGeneratedGrace100ns + (std::max<int64_t>)(0, callback - anchor);
}

[[nodiscard]] inline bool liveFramesShareRefresh(
    int64_t generated, int64_t real, int64_t lastVblank, double period, double latch) noexcept
{
    if (period <= 0.0) return false;
    const auto refresh = [&](int64_t present) noexcept {
        return std::ceil((static_cast<double>(present - lastVblank) + latch) / period);
    };
    return refresh(generated) >= refresh(real);
}

inline constexpr double kLiveJitterWaitMinIntervalMs = 12.5;
inline constexpr double kLiveJitterWaitMaxMs = 3.0;

[[nodiscard]] inline double liveSmoothedCapacityWaitMs(
    double outputIntervalMs, double callbackJitterMs = 0.0) noexcept
{
    const double base = std::clamp(2.0 - (outputIntervalMs - 5.0) / 12.0, 1.0, 2.0);
    return outputIntervalMs < kLiveJitterWaitMinIntervalMs
        ? base
        : std::clamp(1.0 + 3.125 * callbackJitterMs, base, kLiveJitterWaitMaxMs);
}

[[nodiscard]] inline double liveHalfRateCapacityWaitMs(
    double baseMs, double outputIntervalMs, double refreshMs, double untilRealMs) noexcept
{
    const double usual = (std::min)(baseMs, outputIntervalMs / 2.0);
    if (refreshMs <= 0.0 || outputIntervalMs < 1.8 * refreshMs) return usual;
    const double slack = std::clamp(untilRealMs - refreshMs - 0.5, 0.0, refreshMs);
    return (std::min)((std::max)(baseMs, slack), outputIntervalMs / 2.0);
}

} // namespace nr::fg::vfg
