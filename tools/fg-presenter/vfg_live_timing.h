// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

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
