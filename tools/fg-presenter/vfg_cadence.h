// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace nr::fg::vfg {
inline constexpr uint64_t period_120hz = 8'333'333, period_60hz = 16'666'667, period_50hz = 20'000'000,
    period_40hz = 25'000'000, period_30hz = 33'333'333, period_24hz = 41'666'667;
inline constexpr int64_t clock_stall_ns = 500'000'000;
// A live-anchor session accepts the 24 Hz band's alternating 33/50 ms transport
// ticks. A liveAnchor=0 session keeps the pre-v5 gate: any gap longer than
// 42 ms is a transport discontinuity, not a cadence sample, so the 17/50 ms
// burst of a 30 Hz source on 60 Hz transport cannot lock 30 Hz.
inline constexpr uint64_t cadence_max_interval_live_ns = 50'000'000;
inline constexpr uint64_t cadence_max_interval_legacy_ns = 42'000'000;
namespace detail {
struct CadenceBand { uint64_t periodNs, toleranceNs; };
inline constexpr std::array<CadenceBand, 6> cadence_bands{{
    {period_120hz, 1'200'000}, {period_60hz, 2'750'000}, {period_50hz, 300'000},
    {period_40hz, 2'750'000}, {period_30hz, 2'750'000}, {period_24hz, 2'000'000}}};
} // namespace detail

class UniqueCadence {
    std::array<uint64_t, 8> intervals_{};
    std::size_t count_{}, next_{};
    std::optional<uint64_t> last_;
    uint64_t total_{};
public:
    void reset() noexcept { *this = {}; }
    // The presenter has independently classified this one gap as a missing
    // sample, not a change in cadence. Keep the window but move its time origin.
    void rebase(uint64_t timestampNs) noexcept { last_ = timestampNs; }

    // Observe only unique originals on one monotonic clock (prefer the OBS
    // output tick if it is supplied consistently). Repeated OBS ticks of the
    // same image are not samples. A 40 Hz source on 60 Hz transport gives
    // alternating ~17/33 ms intervals, so use the mean rather than the median.
    [[nodiscard]] uint64_t observe(uint64_t timestampNs) noexcept
    {
        return observe(timestampNs, cadence_max_interval_live_ns);
    }

    [[nodiscard]] uint64_t observe(uint64_t timestampNs, uint64_t maxIntervalNs) noexcept
    {
        if (!last_ || timestampNs <= *last_ || timestampNs - *last_ > maxIntervalNs ||
            timestampNs - *last_ < 6'000'000) {
            reset();
            last_ = timestampNs;
            return 0;
        }
        if (count_ == intervals_.size()) total_ -= intervals_[next_];
        else ++count_;
        intervals_[next_] = timestampNs - *last_;
        total_ += intervals_[next_];
        next_ = (next_ + 1) % intervals_.size();
        last_ = timestampNs;
        if (count_ < 4) return 0;
        const auto mean = total_ / count_;
        for (const auto [period, tolerance] : detail::cadence_bands) {
            const auto error = mean > period ? mean - period : period - mean;
            if (error <= tolerance) return period;
        }
        return 0;
    }
};

class PresenterCadence {
    UniqueCadence estimator_;
    uint64_t last_{}, locked_{};
    bool bridged_{};
    uint64_t lastRaw_{}, stableRawBand_{};
    unsigned rawRun_{}, earlyHistory_{};
public:
    void reset() noexcept { *this = {}; }

    [[nodiscard]] uint64_t observe(uint64_t timestampNs, uint64_t intervalLimit, bool allowSpike) noexcept
    {
        const auto gap = timestampNs > last_ ? timestampNs - last_ : 0;
        last_ = timestampNs;
        if (allowSpike && locked_ && !bridged_ && gap > cadence_max_interval_live_ns && gap <= 90'000'000) {
            bridged_ = true;
            estimator_.rebase(timestampNs);
            return locked_;
        }
        bridged_ = false;
        return locked_ = estimator_.observe(timestampNs, intervalLimit);
    }

    // The fit can lag a real rate change, or move several corrected PTS after
    // just one noisy arrival. Count independent evidence on the source clock;
    // keep feeding the corrected estimator so quantized 17/33 and 33/50
    // patterns can still establish their own cadence.
    [[nodiscard]] uint64_t observe_repaired(uint64_t pts, uint64_t raw, uint64_t limit) noexcept
    {
        const auto gap = raw > lastRaw_ ? raw - lastRaw_ : 0;
        const auto previous = locked_;
        if (!lastRaw_ || gap < 6'000'000 || gap > 90'000'000 || (gap > limit && bridged_)) {
            reset();
            lastRaw_ = raw;
            return observe(pts, limit, false);
        }
        lastRaw_ = raw;
        uint64_t band = 0;
        for (const auto [period, tolerance] : detail::cadence_bands) {
            if (gap >= period - tolerance && gap <= period + tolerance) { band = period; break; }
        }
        rawRun_ = band == stableRawBand_ ? std::min(rawRun_ + 1, 4u) : 1;
        stableRawBand_ = band;
        const auto estimated = observe(pts, limit, previous >= period_30hz);
        bridged_ = gap > limit;
        if (rawRun_ == 4 && band) {
            earlyHistory_ = 0;
            return locked_ = band;
        }
        if (previous >= period_30hz) {
            // A third short interval in six unique frames is not isolated.
            // Counting a window (not a streak) also releases a 30->40 Hz
            // transition represented by alternating short and normal ticks.
            earlyHistory_ = ((earlyHistory_ << 1) | (gap + 2'750'000 < previous)) & 0x3f;
            if (std::popcount(earlyHistory_) <= 2 &&
                (gap <= previous + 2'750'000 || bridged_ || estimated == previous))
                return locked_ = previous;
        } else earlyHistory_ = 0;
        return estimated;
    }
};

class OriginalLateness {
    bool previousLate_{};
public:
    [[nodiscard]] static constexpr uint64_t grace(uint64_t periodNs) noexcept
    {
        return std::clamp<uint64_t>(periodNs / 3, 5'000'000, 12'000'000);
    }
    [[nodiscard]] bool requires_reset(uint64_t overdueNs) noexcept
    {
        const bool hard = previousLate_ || overdueNs >= 30'000'000;
        previousLate_ = true;
        return hard;
    }
    void presented() noexcept { previousLate_ = false; }
};

struct CadencePlan {
    uint64_t originalNs{}, periodNs{};
    uint32_t multiplier{};
    uint64_t spanNs{}; // Only compressed during recovery from bunched originals.
    void follow_queued(uint64_t predecessor, bool recoverSlowTail) noexcept
    {
        if (!originalNs || target(1) > predecessor) return;
        if (recoverSlowTail) {
            // Advancing by a full locked period here permanently carries an
            // early original's phase debt forward. Recover at most one slot
            // per pair, keeping all four deadlines ordered after the front.
            const auto available = originalNs > predecessor ? originalNs - predecessor : 0;
            spanNs = std::max(3 * periodNs / 4, available);
        }
        originalNs = predecessor + (spanNs ? spanNs : periodNs);
    }
    // The slow 4x tail can stage a successor, but never while a synthetic
    // slot remains, on a provisional/40 Hz cadence, or just before Present.
    [[nodiscard]] bool can_stage_tail(uint64_t lockedPeriod, unsigned nextSub, uint64_t now) const noexcept
    {
        return multiplier == 4 && nextSub == multiplier && lockedPeriod >= period_30hz && periodNs >= period_30hz &&
            originalNs > now && originalNs - now > 1'000'000;
    }
    // Slots 1..multiplier-1 are synthetic; multiplier is the original.
    [[nodiscard]] uint64_t target(uint32_t slot) const noexcept
    {
        const auto span = spanNs ? spanNs : periodNs;
        return slot && slot <= multiplier ? originalNs - span + span * slot / multiplier : 0;
    }

    [[nodiscard]] uint64_t synthetic_cutoff(uint32_t slot) const noexcept
    {
        if (!slot || slot >= multiplier) return 0;
        const auto due = target(slot);
        const auto next = target(slot + 1);
        if (periodNs == period_120hz) return next - 150'000;
        if (periodNs == period_60hz && multiplier == 4)
            return next - 250'000;
        if (periodNs >= period_30hz && multiplier >= 3)
            return next - 500'000;
        return due + 3'000'000 < next ? due + 3'000'000 : next;
    }
};

// A confirmed unique pair one native tick apart does not need to wait four
// intervals. A repeat disarms this fallback until the estimator locks again.
[[nodiscard]] inline bool provisional_120hz(uint64_t a, uint64_t b, bool sawRepeat) noexcept
{
    return !sawRepeat && b > a && b - a >= 7'000'000 && b - a <= 9'600'000;
}

[[nodiscard]] inline bool provisional_60hz(uint64_t a, uint64_t b, bool sawRepeat) noexcept
{
    return !sawRepeat && b > a && b - a >= 14'000'000 && b - a <= 19'000'000;
}

// maxMultiplier is the backend's preview ceiling: 4 for every local backend,
// and 6 for the opt-in XeFG session, whose provider can emit five generated
// frames per original after the measured count is applied.
[[nodiscard]] inline CadencePlan plan_cadence(uint64_t arrivalNs, uint64_t previousOriginalTargetNs,
    uint64_t periodNs, uint32_t multiplier, uint32_t maxMultiplier = 4) noexcept
{
    if (std::none_of(detail::cadence_bands.begin(), detail::cadence_bands.end(),
            [periodNs](detail::CadenceBand band) { return periodNs == band.periodNs; }) ||
        multiplier < 2 || multiplier > maxMultiplier || arrivalNs > UINT64_MAX - 2 * periodNs)
        return {};
    // Preserve phase across the 40 Hz source's non-uniform transport ticks.
    // On startup, its one-tick quantization needs up to 1/3 period extra lead.
    // On the first 60 Hz pair the SDK starts with cold interpolation state.
    // Keep the ensuing slots even instead of dropping the first subframe
    // when the initial enqueue outlasts its nominal 4x slot.
    // Slow source cadences also need room for the full CUDA submission batch.
    const auto lead = periodNs == period_40hz ? periodNs / 3 :
        (periodNs == period_60hz || periodNs >= period_30hz) ? 5'000'000 : 0;
    const auto seed = arrivalNs + periodNs + lead;
    if (previousOriginalTargetNs && previousOriginalTargetNs <= UINT64_MAX - periodNs) {
        const auto proposed = previousOriginalTargetNs + periodNs;
        if (proposed >= arrivalNs + 3 * periodNs / 4 && proposed <= arrivalNs + 7 * periodNs / 4)
            return {proposed, periodNs, multiplier};
    }
    return {seed, periodNs, multiplier};
}

[[nodiscard]] inline CadencePlan plan_cadence_adaptive(uint64_t arrivalNs,
    uint64_t previousOriginalTargetNs, uint64_t contentPeriodNs, uint32_t effectiveMult,
    uint32_t maxMultiplier = 4) noexcept
{
    if (contentPeriodNs < 7'500'000 || contentPeriodNs > 50'000'000 ||
        effectiveMult < 2 || effectiveMult > maxMultiplier ||
        arrivalNs > UINT64_MAX - 2 * contentPeriodNs)
        return {};
    if (previousOriginalTargetNs && previousOriginalTargetNs <= UINT64_MAX - contentPeriodNs) {
        const auto proposed = previousOriginalTargetNs + contentPeriodNs;
        if (proposed >= contentPeriodNs && proposed >= arrivalNs + 3 * contentPeriodNs / 4 &&
            proposed <= arrivalNs + 7 * contentPeriodNs / 4)
            return {proposed, contentPeriodNs, effectiveMult};
    }
    const uint64_t lead = contentPeriodNs >= period_30hz && effectiveMult >= 3 ? 5'000'000 : 0;
    return {arrivalNs + contentPeriodNs + lead, contentPeriodNs, effectiveMult};
}

// Exact integer divmod(1e9 * M, N) accumulator for fractional display-slot
// generation across arbitrary source/display refresh ratios.
class FractionalDivmodAccumulator {
    uint64_t numerator_{};
    uint64_t denominator_{};
    uint64_t remainder_{};
public:
    FractionalDivmodAccumulator(uint32_t displayHz, uint32_t sourceHz) noexcept
        : numerator_(uint64_t{displayHz})
        , denominator_(sourceHz ? uint64_t{sourceHz} : 1ull)
    {}

    void reset() noexcept { remainder_ = 0; }

    struct PairSchedule {
        uint32_t totalFrames{}; // total display slots in this source interval (originals + generated)
        uint32_t generatedCount{}; // up to 7 (max_pair_subframes)
        std::array<float, 7> timesteps{};
    };

    [[nodiscard]] PairSchedule next_pair() noexcept
    {
        PairSchedule out{};
        if (!denominator_ || numerator_ <= denominator_) {
            out.totalFrames = 1;
            return out;
        }
        const uint64_t sum = numerator_ + remainder_;
        const uint64_t total = sum / denominator_;
        remainder_ = sum % denominator_;
        const uint32_t clampedTotal = static_cast<uint32_t>(std::clamp<uint64_t>(total, 1, 8));
        out.totalFrames = clampedTotal;
        out.generatedCount = clampedTotal > 1 ? clampedTotal - 1 : 0;
        for (uint32_t i = 0; i < out.generatedCount; ++i) {
            const float raw = static_cast<float>(i + 1) / static_cast<float>(clampedTotal);
            // Guard strictly inside (0, 1) so Timestep=1.0 is never sent.
            out.timesteps[i] = std::clamp(raw, 0.001f, 0.999f);
        }
        return out;
    }
};
} // namespace nr::fg::vfg
