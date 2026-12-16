// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - ports Veyra ContentDedup state machine and SceneCadenceAnalyzer flash suppression into one allowed header.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace nr::fg::vfg {

// Repeated-picture removal, phase-locked content cadence, off-beat overlay folding,
// and <= 15 fps holdCadence still refresh for live capture sources.
class ContentDedup {
public:
    struct Decision {
        bool keep = true;
        int64_t contentPts = 0;
        int64_t interval = 0;
        int64_t holdInterval = 0;
        int64_t lateSampleLag = 0;
        const char* reason = "first";
    };

    struct Stats {
        uint64_t observed = 0;
        uint64_t kept = 0;
        uint64_t repeats = 0;
        uint64_t held = 0;
        uint64_t blind = 0;
        uint64_t overlays = 0;
        uint64_t regular = 0;
        uint64_t irregular = 0;
        double maxShiftMs = 0.0;
    };

    void reset() noexcept
    {
        haveKept_ = haveContent_ = skipSpan_ = holding_ = false;
        kept_ = 0;
        prevSample_ = 0;
        lastKeptSample_ = 0;
        lastContent_ = 0;
        timeCount_ = 0;
        timeHead_ = 0;
        period_ = 0;
        misses_ = 0;
        rateCount_ = rateHead_ = 0;
        observedPeriod_ = 0;
        nominalPeriod_ = 0;
        ratePictures_ = rateLastPicture_ = rateLastSequence_ = 0;
        halfRateSamples_.fill(0);
        halfRateRepeats_ = {};
        halfRateSeen_ = 0;
        halfRateOrigin_ = 0;
        contentShift_ = 0;
        phaseReference_ = 0;
        carryingShift_ = false;
        resetPhaseEase();
        lastLarge_ = largeBeat_ = 0;
    }

    Decision observe(const uint64_t* picture, int64_t pts, int64_t transport, bool boundary,
        int64_t hintPeriod = 0, uint64_t captureSequence = 0, bool preserveCaptureCadence = false,
        bool smallChange = false) noexcept
    {
        Decision d{};
        ++stats_.observed;
        if (transport <= 0) transport = 166'667;
        const int64_t previous = prevSample_;
        const bool continuous =
            haveKept_ && !boundary && pts > previous && pts - previous <= transport * 6;
        prevSample_ = pts;
        if (!picture) {
            ++stats_.blind;
            haveKept_ = false;
            if (boundary) {
                reset();
                prevSample_ = pts;
            }
            return keep(d, pts, previous, transport, nullptr, Timing::Sample, "no-picture");
        }
        if (!continuous) {
            reset();
            prevSample_ = halfRateOrigin_ = pts;
            return keep(d, pts, previous, transport, picture, Timing::Sample,
                boundary ? "boundary" : "first", 0, captureSequence);
        }

        const bool changed = *picture != kept_;
        if (changed && !smallChange) noteLargeChange(pts, transport);
        const bool overlay = changed && smallChange && offBeatOverlay(pts, transport);
        const bool repeated = *picture == kept_ || overlay;
        if (transport >= 150'000 && transport <= 185'200) {
            learnHalfRate(pts, transport, captureSequence, repeated);
        }
        if (overlay) {
            rateLastPicture_ = *picture;
            rateLastSequence_ = captureSequence;
            ++stats_.repeats;
            ++stats_.overlays;
            d.keep = false;
            d.reason = "overlay";
            return d;
        }
        if (repeated) {
            constexpr int64_t slowContentPeriod = 416'667;
            if (legacyHold_ || transport >= 250'000) {
                const bool halfCadence = preserveCaptureCadence && nearHalfCadence(transport);
                const int64_t transportWait = transport >= 250'000
                    ? transport * 7 / 8
                    : (std::max)(transport * 23 / 8, slowContentPeriod);
                const int64_t wait = halfCadence
                    ? (holding_ ? 2 : 4) * transport - transport / 4
                    : (holding_ ? 0 : transportWait);
                if (pts - lastKeptSample_ < wait) {
                    ++stats_.repeats;
                    d.keep = false;
                    d.reason = "repeat";
                    return d;
                }
                holding_ = true;
                ++stats_.held;
                d.holdInterval = halfCadence ? transport * 2 : transport;
                return keep(d, pts, previous, transport, picture,
                    halfCadence ? Timing::Hold : Timing::Sample, "hold");
            }
            const int64_t cadence = holdCadence(transport, hintPeriod);
            const int64_t tolerance = transport / 4;
            int64_t due = cadence - tolerance;
            if (!holding_) {
                const int64_t window =
                    (std::max)({cadence * 5 / 2, transport * 3, slowContentPeriod}) - tolerance;
                due = (window + cadence - 1) / cadence * cadence - tolerance;
            }
            if (pts - lastKeptSample_ < due) {
                ++stats_.repeats;
                d.keep = false;
                d.reason = "repeat";
                return d;
            }
            holding_ = true;
            ++stats_.held;
            d.holdInterval = cadence;
            const bool halfCadence = preserveCaptureCadence && smoothHalfCadence(transport);
            return keep(d, pts, previous, transport, picture,
                halfCadence ? Timing::Hold : Timing::Sample, "hold");
        }
        holding_ = false;
        return keep(d, pts, previous, transport, picture, Timing::Cadence, "new", hintPeriod,
            captureSequence, preserveCaptureCadence);
    }

    [[nodiscard]] double contentFps() const noexcept
    {
        const int64_t period = measuredPeriod();
        return period > 0 ? 1e7 / static_cast<double>(period) : 0.0;
    }

    [[nodiscard]] int64_t intervalHint(int64_t transport) const noexcept
    {
        const int64_t measured = measuredPeriod();
        return (std::max)(transport, measured > 0 ? measured : transport);
    }

    [[nodiscard]] bool nearHalfCadence(int64_t transport) const noexcept
    {
        return transport > 0 && std::llabs(measuredPeriod() - transport * 2) <= transport / 8;
    }

    [[nodiscard]] int64_t nominalPeriod(int64_t transport) const noexcept
    {
        if (nominalPeriod_ > 0) return (std::max)(transport, nominalPeriod_);
        return intervalHint(transport);
    }

    [[nodiscard]] bool smoothHalfCadence(int64_t transport) const noexcept
    {
        if (transport <= 0) return false;
        if (nearHalfCadence(transport)) return true;
        return nominalPeriod_ >= transport * 16 / 10 && nominalPeriod_ <= transport * 26 / 10;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool cadenceLearned() const noexcept { return nominalPeriod_ > 0; }
    void setLegacyHold(bool legacy) noexcept { legacyHold_ = legacy; }

    // Still refresh interval in whole transport slots, capped at 666667 (15 fps).
    [[nodiscard]] int64_t holdCadence(int64_t transport, int64_t hintPeriod = 0) const noexcept
    {
        if (transport <= 0) return 0;
        int64_t period = nominalPeriod_ > 0
            ? nominalPeriod_
            : (measuredPeriod() > 0 ? measuredPeriod()
                                    : (hintPeriod > 0 ? hintPeriod : transport * 2));
        period = (std::min<int64_t>)(period, 666'667);
        const auto slots = static_cast<int64_t>(
            std::floor(static_cast<double>(period) / static_cast<double>(transport) + 0.501));
        return (std::max<int64_t>)(1, slots) * transport;
    }

    [[nodiscard]] bool suggestHalfRate() const noexcept
    {
        const auto [lo, hi] = std::minmax(halfRateRepeats_[0], halfRateRepeats_[1]);
        return halfRateSeen_ >= halfRateSamples_.size() && hi >= 12u && lo * 6u <= hi;
    }

private:
    enum class Timing { Sample, Hold, Cadence };
    static constexpr unsigned kTimes = 48;

    [[nodiscard]] bool offBeatOverlay(int64_t pts, int64_t transport) const noexcept
    {
        const int64_t fitted = nominalPeriod_ > 0 ? nominalPeriod_ : measuredPeriod();
        const int64_t large =
            (lastLarge_ > 0 && pts - lastLarge_ <= 10'000'000) ? largeBeat_ : 0;
        return haveContent_ && transport > 0 && transport < 250'000 &&
            (std::max)(fitted, large) >= transport * 7 / 4 &&
            pts - lastKeptSample_ <= transport * 5 / 4;
    }

    void noteLargeChange(int64_t pts, int64_t transport) noexcept
    {
        if (lastLarge_ > 0) {
            const int64_t gap = pts - lastLarge_;
            if (gap >= transport / 2 && gap <= transport * 5) {
                largeBeat_ = largeBeat_ > 0 ? (largeBeat_ * 7 + gap) / 8 : gap;
            } else if (gap > transport * 5) {
                largeBeat_ = 0;
            }
        }
        lastLarge_ = pts;
    }

    void learnHalfRate(int64_t pts, int64_t transport, uint64_t sequence, bool repeated) noexcept
    {
        const uint64_t slot = sequence != 0
            ? sequence
            : static_cast<uint64_t>((pts - halfRateOrigin_ + transport / 2) / transport);
        uint8_t& sample = halfRateSamples_[halfRateSeen_ % halfRateSamples_.size()];
        if (sample) --halfRateRepeats_[sample - 1u];
        sample = repeated ? static_cast<uint8_t>((slot & 1u) + 1u) : 0u;
        if (sample) ++halfRateRepeats_[sample - 1u];
        ++halfRateSeen_;
    }

    void resetPhaseEase() noexcept
    {
        phaseSamples_ = 0;
        easingPhase_ = false;
    }

    [[nodiscard]] int64_t easeStuckPhase(int64_t content, int64_t pts, int64_t transport) noexcept
    {
        const int64_t shift = pts - content;
        const int64_t wholePeriod = period_ < transport * 3 / 2 ? transport : transport * 2;
        if (std::llabs(period_ - wholePeriod) > transport / 8 ||
            shift <= (easingPhase_ ? transport / 8 : transport / 4)) {
            resetPhaseEase();
            return content;
        }
        if (!easingPhase_) {
            if (phaseSamples_ == 0) phaseReference_ = shift;
            if (++phaseSamples_ == 8u) {
                easingPhase_ = phaseReference_ - shift < transport / 100;
                phaseSamples_ = 0;
            }
        }
        return easingPhase_ ? (std::min)(pts, content + transport / 32) : content;
    }

    [[nodiscard]] int64_t measuredPeriod() const noexcept
    {
        if (period_ > 0 && misses_ == 0 && observedPeriod_ > 0 &&
            std::llabs(period_ - observedPeriod_) * 100 <= observedPeriod_ * 3) {
            return period_;
        }
        return observedPeriod_;
    }

    Decision& keep(Decision& d, int64_t pts, int64_t previous, int64_t transport,
        const uint64_t* picture, Timing timing, const char* reason, int64_t hint = 0,
        uint64_t captureSequence = 0, bool preserveCaptureCadence = false) noexcept
    {
        d.keep = true;
        d.reason = reason;
        ++stats_.kept;
        int64_t content = pts;
        bool fitted = false;
        if (!haveContent_ && picture) observeRate(pts, transport, false, *picture, captureSequence);
        if (timing == Timing::Cadence) {
            const int64_t lastChange =
                rateCount_ ? rateTimes_[(rateHead_ + kTimes - 1u) % kTimes] : pts;
            const bool longStill =
                skipSpan_ && pts - lastChange > (std::max<int64_t>)(transport * 6, 2'500'000);
            observeRate(pts, transport, longStill, *picture, captureSequence);
            const bool resumeAfterHold = skipSpan_ && preserveCaptureCadence && carryingShift_;
            if (skipSpan_) {
                timeCount_ = 0;
                timeHead_ = 0;
            }
            if (resumeAfterHold) {
                period_ = 0;
                misses_ = 0;
            }
            if (timeCount_ == 0 && !resumeAfterHold) push(lastKeptSample_);
            push(pts);
            if (timeCount_ >= 8u) {
                const unsigned n = timeCount_;
                const unsigned first = (timeHead_ + kTimes - n) % kTimes;
                const double origin = static_cast<double>(times_[first]);
                const double mean = static_cast<double>(n - 1u) / 2.0;
                double sxx = 0.0;
                double sxt = 0.0;
                double st = 0.0;
                for (unsigned i = 0; i < n; ++i) {
                    st += static_cast<double>(times_[(first + i) % kTimes]) - origin;
                }
                for (unsigned i = 0; i < n; ++i) {
                    const double x = static_cast<double>(i) - mean;
                    const double t =
                        static_cast<double>(times_[(first + i) % kTimes]) - origin - st / n;
                    sxx += x * x;
                    sxt += x * t;
                }
                period_ = (std::max<int64_t>)(
                    static_cast<int64_t>(std::llround(sxt / sxx)), transport - transport / 8);
                if (hint > 0 && std::llabs(period_ - hint) * 100 < hint * 3) period_ = hint;
                nominalPeriod_ = nominalPeriod_ > 0
                    ? static_cast<int64_t>(std::llround(
                          static_cast<double>(nominalPeriod_) * 0.85 +
                          static_cast<double>(period_) * 0.15))
                    : period_;
            }
            const int64_t lo = (std::max)(lastKeptSample_, previous);
            const int64_t hi = pts;
            if (period_ > 0) {
                const int64_t predicted = lastContent_ + period_;
                const int64_t tolerance = transport / 2;
                if (predicted >= lo - tolerance && predicted <= hi + tolerance) {
                    content = std::clamp(predicted, lo + 1, hi);
                    misses_ = 0;
                    ++stats_.regular;
                    fitted = true;
                    if (preserveCaptureCadence) content = easeStuckPhase(content, pts, transport);
                } else {
                    ++stats_.irregular;
                    if (++misses_ >= 2u) {
                        timeCount_ = 0;
                        timeHead_ = 0;
                        period_ = 0;
                        misses_ = 0;
                        push(pts);
                    }
                }
            }
            if (preserveCaptureCadence) {
                if (fitted) {
                    carryingShift_ = false;
                } else {
                    resetPhaseEase();
                    if (carryingShift_) {
                        contentShift_ = (std::max<int64_t>)(0, contentShift_ - transport / 32);
                        content = std::clamp(pts - contentShift_, lo + 1, hi);
                    }
                }
            }
        }
        if (timing == Timing::Hold) {
            content = pts - contentShift_;
            carryingShift_ = true;
            resetPhaseEase();
        }
        if (haveContent_) {
            content = (std::max)(content, lastContent_ + 10'000);
            d.interval = content - lastContent_;
            if (preserveCaptureCadence && fitted && !skipSpan_ &&
                std::llabs(pts - lastKeptSample_ - 3 * transport) <= transport / 4 &&
                std::llabs(d.interval - 2 * transport) <= transport / 4 &&
                pts - content >= transport / 2) {
                d.lateSampleLag = pts - content;
            }
        }
        if (preserveCaptureCadence || timing == Timing::Hold) {
            contentShift_ = (std::max<int64_t>)(0, pts - content);
        }
        skipSpan_ = timing != Timing::Cadence && haveContent_;
        haveContent_ = true;
        stats_.maxShiftMs =
            (std::max)(stats_.maxShiftMs, static_cast<double>(pts - content) / 1e4);
        d.contentPts = content;
        if (picture) {
            kept_ = *picture;
            haveKept_ = true;
        }
        lastKeptSample_ = pts;
        lastContent_ = content;
        return d;
    }

    void push(int64_t time) noexcept
    {
        times_[timeHead_] = time;
        timeHead_ = (timeHead_ + 1u) % kTimes;
        timeCount_ = (std::min)(timeCount_ + 1u, kTimes);
    }

    void observeRate(int64_t pts, int64_t transport, bool afterHold, uint64_t picture,
        uint64_t captureSequence) noexcept
    {
        if (afterHold) rateCount_ = rateHead_ = 0;
        uint64_t changes = 1;
        if (captureSequence != 0 && rateLastSequence_ != 0 && captureSequence > rateLastSequence_ &&
            picture > rateLastPicture_ && (picture >> 56) == (rateLastPicture_ >> 56) &&
            picture - rateLastPicture_ <= captureSequence - rateLastSequence_) {
            changes = picture - rateLastPicture_;
        }
        rateLastPicture_ = picture;
        rateLastSequence_ = captureSequence;
        ratePictures_ += changes;
        rateTimes_[rateHead_] = pts;
        rateCounts_[rateHead_] = ratePictures_;
        rateHead_ = (rateHead_ + 1u) % kTimes;
        rateCount_ = (std::min)(rateCount_ + 1u, kTimes);
        unsigned first = (rateHead_ + kTimes - rateCount_) % kTimes;
        while (rateCount_ > 8u && pts - rateTimes_[first] > 7'500'000) {
            --rateCount_;
            first = (first + 1u) % kTimes;
        }
        if (rateCount_ >= 8u && pts > rateTimes_[first] && ratePictures_ > rateCounts_[first]) {
            observedPeriod_ = (std::max)(
                transport, (pts - rateTimes_[first]) / static_cast<int64_t>(ratePictures_ - rateCounts_[first]));
        }
    }

    uint64_t kept_ = 0;
    std::array<int64_t, kTimes> times_{};
    std::array<int64_t, kTimes> rateTimes_{};
    std::array<uint64_t, kTimes> rateCounts_{};
    uint64_t ratePictures_ = 0;
    uint64_t rateLastPicture_ = 0;
    uint64_t rateLastSequence_ = 0;
    unsigned timeCount_ = 0;
    unsigned timeHead_ = 0;
    unsigned misses_ = 0;
    unsigned rateCount_ = 0;
    unsigned rateHead_ = 0;
    bool haveKept_ = false;
    bool haveContent_ = false;
    bool skipSpan_ = false;
    bool holding_ = false;
    int64_t prevSample_ = 0;
    int64_t lastKeptSample_ = 0;
    int64_t lastContent_ = 0;
    int64_t period_ = 0;
    std::array<uint8_t, 64> halfRateSamples_{};
    std::array<unsigned, 2> halfRateRepeats_{};
    uint64_t halfRateSeen_ = 0;
    int64_t halfRateOrigin_ = 0;
    int64_t observedPeriod_ = 0;
    int64_t nominalPeriod_ = 0;
    int64_t contentShift_ = 0;
    int64_t phaseReference_ = 0;
    unsigned phaseSamples_ = 0;
    bool carryingShift_ = false;
    bool easingPhase_ = false;
    bool legacyHold_ = false;
    int64_t lastLarge_ = 0;
    int64_t largeBeat_ = 0;
    Stats stats_{};
};

// Flash suppression and hard-cut/cadence-break classification ported from
// Veyra 2.2.5 SceneCadenceAnalyzer: high SAD with low normalized L1 histogram
// distance classifies as a flash (not a scene cut), preventing false FG resets.
struct SceneAnalysisResult {
    bool isSceneCut = false;
    bool isFlash = false;
    bool isDuplicate = false;
    bool isCadenceBreak = false;
    double histogramDistance = 0.0;
    double sadScore = 0.0;
    double ptsDeltaUs = 0.0;
    uint64_t frameId = 0;
};

class SceneCadenceAnalyzer {
public:
    struct Config {
        double sceneCutHistogramThreshold = 0.5;
        double sceneCutSadThreshold = 0.3;
        double replacementHistogramThreshold = 0.9;
        double replacementSadThreshold = 0.08;
        double flashHistogramThreshold = 0.1;
        double flashSadThreshold = 0.5;
        double duplicateSadThreshold = 0.001;
        double duplicatePtsWindowUs = 1000.0;
        double cadenceBreakPtsJitterUs = 5000.0;
    };

    explicit SceneCadenceAnalyzer(const Config& config = {}) noexcept : config_(config) {}

    void reset() noexcept
    {
        hasBaseline_ = false;
        prevHistogram_.clear();
        cadenceCount_ = 0;
        cadencePosition_ = 0;
    }

    SceneAnalysisResult analyze(uint64_t frameId, std::span<const double> histogram, double sad,
        uint64_t ptsUs, uint64_t sourceStep = 1)
    {
        SceneAnalysisResult result{};
        result.frameId = frameId;
        result.sadScore = sad;
        if (!std::isfinite(sad)) return result;

        if (!hasBaseline_) {
            prevHistogram_.assign(histogram.begin(), histogram.end());
            prevPtsUs_ = ptsUs;
            hasBaseline_ = true;
            lastResult_ = result;
            return result;
        }

        result.histogramDistance = histogramDistance(histogram, prevHistogram_);
        result.ptsDeltaUs = static_cast<double>(ptsUs > prevPtsUs_ ? ptsUs - prevPtsUs_ : 0);

        if (sad < config_.duplicateSadThreshold &&
            result.ptsDeltaUs < config_.duplicatePtsWindowUs) {
            result.isDuplicate = true;
            ++duplicateCount_;
        } else if (sad > config_.flashSadThreshold &&
                   result.histogramDistance < config_.flashHistogramThreshold) {
            result.isFlash = true;
            ++flashCount_;
        } else if ((sad > config_.sceneCutSadThreshold &&
                    result.histogramDistance > config_.sceneCutHistogramThreshold) ||
                   (sad > config_.replacementSadThreshold &&
                    result.histogramDistance > config_.replacementHistogramThreshold)) {
            result.isSceneCut = true;
            ++sceneCutCount_;
        }

        double cadenceDeltaUs = 0.0;
        if (result.ptsDeltaUs > 0.0 && result.ptsDeltaUs < 1e15) {
            cadenceDeltaUs = result.ptsDeltaUs / static_cast<double>(sourceStep ? sourceStep : 1u);
            if (cadenceCount_ > 0) {
                auto intervals = cadenceIntervals_;
                auto middle = intervals.begin() + static_cast<std::ptrdiff_t>(cadenceCount_ / 2u);
                std::nth_element(intervals.begin(), middle,
                    intervals.begin() + static_cast<std::ptrdiff_t>(cadenceCount_));
                result.isCadenceBreak =
                    cadenceDeltaUs > (*middle) * 3.0 + config_.cadenceBreakPtsJitterUs;
            }
        }

        if (!result.isDuplicate) {
            prevHistogram_.assign(histogram.begin(), histogram.end());
            prevPtsUs_ = ptsUs;
        }
        if (cadenceDeltaUs > 0.0 && !result.isDuplicate) {
            cadenceIntervals_[cadencePosition_] = cadenceDeltaUs;
            cadencePosition_ = (cadencePosition_ + 1u) % static_cast<unsigned>(cadenceIntervals_.size());
            if (cadenceCount_ < cadenceIntervals_.size()) ++cadenceCount_;
        }
        lastResult_ = result;
        return result;
    }

    [[nodiscard]] const SceneAnalysisResult& lastResult() const noexcept { return lastResult_; }
    [[nodiscard]] uint64_t sceneCutCount() const noexcept { return sceneCutCount_; }
    [[nodiscard]] uint64_t flashCount() const noexcept { return flashCount_; }
    [[nodiscard]] uint64_t duplicateCount() const noexcept { return duplicateCount_; }

private:
    [[nodiscard]] static double histogramDistance(
        std::span<const double> a, std::span<const double> b) noexcept
    {
        if (a.size() != b.size() || a.empty()) return 1.0;
        double sum = 0.0;
        for (size_t i = 0; i < a.size(); ++i) {
            if (!std::isfinite(a[i]) || !std::isfinite(b[i])) return 1.0;
            sum += std::abs(a[i] - b[i]);
        }
        return sum * 0.5;
    }

    Config config_{};
    bool hasBaseline_ = false;
    std::vector<double> prevHistogram_;
    uint64_t prevPtsUs_ = 0;
    uint64_t sceneCutCount_ = 0;
    uint64_t flashCount_ = 0;
    uint64_t duplicateCount_ = 0;
    SceneAnalysisResult lastResult_{};
    std::array<double, 5> cadenceIntervals_{};
    unsigned cadenceCount_ = 0;
    unsigned cadencePosition_ = 0;
};

} // namespace nr::fg::vfg
