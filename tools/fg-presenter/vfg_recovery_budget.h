// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 FgRecoveryBudget.h and EngineController.cpp backoff; port modified 2026-12-16.
// Copyright (C) 2026 DosukaSOL and the Veyra contributors.
// allow: SIZE_OK — Veyra 2.2.5 recovery budget, settling, hysteresis, and full-tier backoff unit
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace nr::fg::vfg {

// Revision-scoped GPU cost model with Live Base-Cost Thermometer (`baseCooled()`).
class FgRecoveryBudget {
public:
    static constexpr std::size_t kMaxSamples = 64;
    static constexpr unsigned kSnapshotGroups = 8;

    struct CompleteSample {
        std::optional<double> measuredMs{};
        bool evaluated = false;
        bool warmup = false;
        int64_t now = 0;
        std::optional<double> measuredFg{};
        bool fgCostComparable = true;
    };

    struct SustainabilityQuery {
        int64_t now = 0;
        int64_t nominalInterval = 0;
        double presentMs = 0.0;
        double queuedMs = 0.0;
    };

    struct AdmissionQuery {
        int64_t now = 0;
        int64_t deadline = 0;
        double elapsedMs = 0.0;
        double presentMs = 0.0;
        bool warmingHistory = false;
        double queuedMs = 0.0;
    };

    struct FileAdmissionQuery {
        int64_t now = 0;
        int64_t firstDeadline = 0;
        int64_t lastDeadline = 0;
        int64_t outputInterval = 0;
        double elapsedMs = 0.0;
        double presentMs = 0.0;
        std::optional<double> firstFgMs{};
        bool warmingHistory = false;
        double queuedMs = 0.0;
        bool strictFirstOutput = true;
    };

    struct ReducedAdmissionQuery {
        int64_t now = 0;
        int64_t midpointDeadline = 0;
        int64_t outputInterval = 0;
        double elapsedMs = 0.0;
        double presentMs = 0.0;
        std::optional<double> firstFgMs{};
        double queuedMs = 0.0;
    };

    void reset()
    {
        base_.clear();
        fg_.clear();
        warmup_.clear();
        first_.reset();
        midpoint_.reset();
        limited_ = false;
        recoveryPairs_ = 0;
        baseEwma_ = 0.0;
        overloadBaseSnapshot_ = 0.0;
        hasBaseEwma_ = false;
        lastFullEvalAt_ = 0;
        lastFullMs_ = 0.0;
        lastFullAt_ = 0;
        snapshotPending_ = false;
        pendingGroups_ = 0;
        pendingSum_ = 0.0;
    }

    void fgCost(double ms, int64_t now) { add(fg_, now, ms); }

    void observeSingleInterpolation(double ms, int64_t now, bool midpoint)
    {
        auto& samples = midpoint ? midpoint_ : first_;
        if (!samples) samples.emplace();
        add(*samples, now, ms);
    }

    [[nodiscard]] std::optional<double> singleInterpolationCost(int64_t now) const
    {
        const auto first = first_ ? p95(*first_, now, 20000000) : std::nullopt;
        const auto midpoint = midpoint_ ? p95(*midpoint_, now, 20000000) : std::nullopt;
        if (first && midpoint) return (std::max)(*first, *midpoint);
        return first ? first : midpoint;
    }

    void complete(const CompleteSample& s)
    {
        if (s.warmup) {
            if (s.evaluated && s.measuredMs) add(warmup_, s.now, *s.measuredMs);
            return;
        }
        if (s.evaluated && s.measuredFg && s.fgCostComparable) fgCost(*s.measuredFg, s.now);
        if (!s.measuredMs || !std::isfinite(*s.measuredMs) || *s.measuredMs < 0.0) return;
        if (s.evaluated && s.fgCostComparable && *s.measuredMs > 0.0) {
            lastFullMs_ = *s.measuredMs;
            lastFullAt_ = s.now;
        }
        const double ms = *s.measuredMs;
        const auto extra = s.evaluated
            ? (s.measuredFg && std::isfinite(*s.measuredFg) && *s.measuredFg >= 0.0
                   ? s.measuredFg
                   : p95(fg_, s.now, 20000000))
            : std::optional<double>(0.0);
        const double baseSample = (std::max)(0.0, ms - extra.value_or(0.0));
        add(base_, s.now, baseSample);
        if (!hasBaseEwma_) {
            baseEwma_ = baseSample;
            hasBaseEwma_ = true;
        } else {
            baseEwma_ += (baseSample > baseEwma_ ? 0.24 : 0.20) * (baseSample - baseEwma_);
        }
        if (snapshotPending_) {
            pendingSum_ += baseSample;
            if (++pendingGroups_ >= kSnapshotGroups) {
                overloadBaseSnapshot_ = pendingSum_ / static_cast<double>(pendingGroups_);
                snapshotPending_ = false;
            }
        }
    }

    void noteStepDown(int64_t now) noexcept
    {
        if (overloadBaseSnapshot_ <= 0.0 && !snapshotPending_) {
            snapshotPending_ = true;
            pendingGroups_ = 0;
            pendingSum_ = 0.0;
        }
        if (!lastFullEvalAt_) lastFullEvalAt_ = now;
    }

    void noteFullEval(int64_t now) noexcept
    {
        overloadBaseSnapshot_ = 0.0;
        snapshotPending_ = false;
        pendingGroups_ = 0;
        pendingSum_ = 0.0;
        lastFullEvalAt_ = now;
    }

    [[nodiscard]] bool baseCooled() const noexcept
    {
        return overloadBaseSnapshot_ > 0.0 && hasBaseEwma_ &&
            baseEwma_ <= overloadBaseSnapshot_ - (std::max)(0.3, overloadBaseSnapshot_ * 0.15);
    }

    [[nodiscard]] bool sustainableForInterval(const SustainabilityQuery& q) const
    {
        const auto pred = predicted(q.now, false);
        if (!pred || q.nominalInterval <= 0) return true;
        const double budgetMs = static_cast<double>(q.nominalInterval) / 10000.0;
        const double queued = std::isfinite(q.queuedMs) ? (std::max)(0.0, q.queuedMs) : 0.0;
        const double present = std::isfinite(q.presentMs) ? (std::max)(0.0, q.presentMs) : 0.0;
        const double limit = queued > budgetMs * 0.60 ? budgetMs * 0.98 : budgetMs * 1.005;
        return (*pred + present) <= limit;
    }

    [[nodiscard]] std::optional<double> predicted(int64_t now, bool warmingHistory = false) const
    {
        if (warmingHistory) {
            if (auto cost = p95(warmup_, now, 10000000)) return cost;
        }
        const auto base = baseCost(now);
        if (!base) return {};
        return *base + p95(fg_, now, 20000000).value_or(0.0);
    }

    [[nodiscard]] std::optional<double> baseCost(int64_t now) const
    {
        return p95(base_, now, 10000000);
    }

    [[nodiscard]] std::optional<double> lastFullCost() const noexcept
    {
        return lastFullAt_ ? std::optional<double>(lastFullMs_) : std::nullopt;
    }

    [[nodiscard]] int64_t lastFullCostAt() const noexcept { return lastFullAt_; }

    [[nodiscard]] std::optional<double> predictedFull(int64_t now) const
    {
        const auto fg = p95(fg_, now, 20000000);
        const auto base = baseCost(now);
        if (fg && base) return *base + *fg;
        return lastFullCost();
    }

    [[nodiscard]] int64_t processingAllowance(int64_t now, int64_t interval) const
    {
        return static_cast<int64_t>((std::min)(
            static_cast<double>((std::max)(int64_t{0}, interval)),
            baseCost(now).value_or(0.0) * 10000.0));
    }

    [[nodiscard]] int64_t phaseAllowance(int64_t now, int64_t interval) const
    {
        const auto base = baseCost(now);
        const auto fg = p95(fg_, now, 20000000);
        if (!base || !fg || interval <= 0 || (*base + *fg) * 10000.0 > static_cast<double>(interval))
            return 0;
        return static_cast<int64_t>(*fg * 10000.0);
    }

    [[nodiscard]] std::optional<double> fullLoadRatio(int64_t now, int64_t interval) const
    {
        const auto base = baseCost(now);
        const auto fg = p95(fg_, now, 20000000);
        if (!base || !fg || interval <= 0) return {};
        return (*base + *fg) * 10000.0 / static_cast<double>(interval);
    }

    [[nodiscard]] int64_t fgCost100ns(int64_t now) const
    {
        return static_cast<int64_t>(p95(fg_, now, 20000000).value_or(0.0) * 10000.0);
    }

    [[nodiscard]] int64_t requiredDeadlineLead(const AdmissionQuery& q) const
    {
        const auto cost = predicted(q.now, q.warmingHistory);
        const double queued = std::isfinite(q.queuedMs) ? (std::max)(0.0, q.queuedMs) : 0.0;
        const double progress = (std::clamp)(std::isfinite(q.elapsedMs) ? q.elapsedMs : 0.0,
            0.0, queued + baseCost(q.now).value_or(0.0));
        const double present = std::isfinite(q.presentMs) ? (std::max)(0.0, q.presentMs) : 0.0;
        const double need = (std::max)(0.0, queued + cost.value_or(0.0) - progress) + present;
        return static_cast<int64_t>(std::ceil((need - 10.0) * 10000.0));
    }

    [[nodiscard]] bool canAdmit(const AdmissionQuery& q) const
    {
        return q.deadline - q.now >= requiredDeadlineLead(q);
    }

    [[nodiscard]] bool fgEstimateFresh(int64_t now) const
    {
        return p95(fg_, now, 20000000).has_value();
    }

    [[nodiscard]] bool admit(const AdmissionQuery& q)
    {
        return admitBy(q.deadline, q.now + requiredDeadlineLead(q));
    }

    [[nodiscard]] bool admitBy(int64_t deadline, int64_t earliestDeadline) noexcept
    {
        return recordAdmission(deadline >= earliestDeadline);
    }

    [[nodiscard]] bool admitFile(const FileAdmissionQuery& q)
    {
        const auto whole = predicted(q.now, q.warmingHistory);
        const auto base = baseCost(q.now);
        if (q.warmingHistory || !whole || !base || !q.firstFgMs ||
            !std::isfinite(*q.firstFgMs) || *q.firstFgMs < 0.0) {
            return admit({q.now, q.lastDeadline, q.elapsedMs, q.presentMs, q.warmingHistory, q.queuedMs});
        }
        const double queued = std::isfinite(q.queuedMs) ? (std::max)(0.0, q.queuedMs) : 0.0;
        const double progress = (std::clamp)(std::isfinite(q.elapsedMs) ? q.elapsedMs : 0.0,
            0.0, queued + *base);
        const double blit = std::isfinite(q.presentMs) ? (std::max)(0.0, q.presentMs) : 0.0;
        const double grace = static_cast<double>((std::max)(int64_t{0}, q.outputInterval)) / 10000.0;
        const auto fits = [&](int64_t deadline, double cost) noexcept {
            return static_cast<double>(deadline - q.now) / 10000.0 + grace >=
                (std::max)(0.0, queued + cost - progress) + blit;
        };
        return recordAdmission((!q.strictFirstOutput || fits(q.firstDeadline, *base + *q.firstFgMs)) &&
                               fits(q.lastDeadline, *whole));
    }

    [[nodiscard]] bool canAdmitReduced(const ReducedAdmissionQuery& q) const
    {
        const auto base = baseCost(q.now);
        if (!base || !q.firstFgMs || !std::isfinite(*q.firstFgMs) || *q.firstFgMs < 0.0)
            return false;
        const double queued = std::isfinite(q.queuedMs) ? (std::max)(0.0, q.queuedMs) : 0.0;
        const double progress = (std::clamp)(std::isfinite(q.elapsedMs) ? q.elapsedMs : 0.0,
            0.0, queued + *base);
        const double blit = std::isfinite(q.presentMs) ? (std::max)(0.0, q.presentMs) : 0.0;
        const double grace = static_cast<double>((std::max)(int64_t{0}, q.outputInterval)) / 10000.0;
        return static_cast<double>(q.midpointDeadline - q.now) / 10000.0 + grace >=
            (std::max)(0.0, queued + *base + *q.firstFgMs - progress) + blit;
    }

    [[nodiscard]] bool limited() const noexcept { return limited_; }
    [[nodiscard]] bool recovering() const noexcept { return limited_ && recoveryPairs_ > 0; }

private:
    struct Sample { int64_t time; double ms; };

    bool recordAdmission(bool fits) noexcept
    {
        if (!fits) {
            limited_ = true;
            recoveryPairs_ = 0;
            return false;
        }
        if (limited_ && ++recoveryPairs_ >= 2) {
            limited_ = false;
            recoveryPairs_ = 0;
        }
        return true;
    }

    static void add(std::deque<Sample>& values, int64_t now, double ms)
    {
        if (!std::isfinite(ms) || ms < 0.0) return;
        while (!values.empty() &&
               (values.size() >= kMaxSamples || values.front().time < now - 10000000)) {
            values.pop_front();
        }
        values.push_back({now, ms});
    }

    static std::optional<double> p95(const std::deque<Sample>& values, int64_t now, int64_t age)
    {
        std::array<double, kMaxSamples> current{};
        std::size_t count = 0;
        for (const auto& sample : values) {
            if (sample.time >= now - age && sample.time <= now) current[count++] = sample.ms;
        }
        if (!count) return {};
        const auto index = (count * 95 + 99) / 100 - 1;
        std::nth_element(current.begin(),
            current.begin() + static_cast<std::ptrdiff_t>(index),
            current.begin() + static_cast<std::ptrdiff_t>(count));
        return current[index];
    }

    std::deque<Sample> base_, fg_, warmup_;
    std::optional<std::deque<Sample>> first_, midpoint_;
    bool limited_ = false;
    unsigned recoveryPairs_ = 0;
    double baseEwma_ = 0.0;
    double overloadBaseSnapshot_ = 0.0;
    bool hasBaseEwma_ = false;
    bool snapshotPending_ = false;
    unsigned pendingGroups_ = 0;
    double pendingSum_ = 0.0;
    int64_t lastFullEvalAt_ = 0;
    double lastFullMs_ = 0.0;
    int64_t lastFullAt_ = 0;
};

class PhaseAllowanceHysteresis {
public:
    static constexpr double kOff = 1.0;
    static constexpr double kOn = 1.0;
    static constexpr int64_t kOnHold100ns = 20000000;

    void reset() noexcept { off_ = false; belowSince_ = 0; noSampleSince_ = 0; }
    [[nodiscard]] bool off() const noexcept { return off_; }

    [[nodiscard]] int64_t apply(int64_t now, std::optional<double> ratio, int64_t fgCost) noexcept
    {
        if (!ratio || !std::isfinite(*ratio)) {
            belowSince_ = 0;
            if (off_) {
                if (!noSampleSince_) noSampleSince_ = now;
                if (now - noSampleSince_ >= kOnHold100ns) {
                    off_ = false;
                    noSampleSince_ = 0;
                }
            }
            return 0;
        }
        noSampleSince_ = 0;
        if (!off_) {
            if (*ratio > kOff) {
                off_ = true;
                belowSince_ = 0;
            }
        } else if (*ratio <= kOn) {
            if (!belowSince_) belowSince_ = now;
            if (now - belowSince_ >= kOnHold100ns) {
                off_ = false;
                belowSince_ = 0;
            }
        } else {
            belowSince_ = 0;
        }
        return off_ ? 0 : fgCost;
    }

private:
    bool off_ = false;
    int64_t belowSince_ = 0;
    int64_t noSampleSince_ = 0;
};

class RecentShortestInterval {
public:
    static constexpr std::size_t kBuckets = 60;
    static constexpr int64_t kSecond100ns = 10000000;

    void reset() noexcept
    {
        minima_.fill(0);
        bucketStart_ = 0;
        head_ = 0;
    }

    void observe(int64_t now, int64_t interval) noexcept
    {
        if (interval <= 0) return;
        if (!bucketStart_ || now < bucketStart_) {
            minima_.fill(0);
            bucketStart_ = now;
            head_ = 0;
        }
        while (now - bucketStart_ >= kSecond100ns) {
            head_ = (head_ + 1) % kBuckets;
            minima_[head_] = 0;
            bucketStart_ += kSecond100ns;
            if (now - bucketStart_ >= kSecond100ns * static_cast<int64_t>(kBuckets)) {
                minima_.fill(0);
                bucketStart_ = now;
                break;
            }
        }
        auto& m = minima_[head_];
        m = (std::max)(m, interval);
    }

    [[nodiscard]] int64_t shortest() const noexcept
    {
        int64_t best = 0;
        for (const auto m : minima_) {
            if (m && (!best || m < best)) best = m;
        }
        return best;
    }

private:
    std::array<int64_t, kBuckets> minima_{};
    int64_t bucketStart_ = 0;
    std::size_t head_ = 0;
};

// Warmup/settling backoff after an idle gap: retries at 2 s -> 4 s -> 8 s.
class FgCostSettling {
public:
    static constexpr int64_t kIdle100ns = 10000000;
    static constexpr int64_t kRetry100ns = 20000000;
    static constexpr unsigned kEvaluations = 2;
    static constexpr unsigned kProbeGroups = 3;
    static constexpr unsigned kMaxDoublings = 2;

    struct Sample {
        bool skipped = false;
        bool evaluated = false;
        int64_t now = 0;
        bool costRelated = true;
        bool reduced = false;
    };

    void reset() noexcept { *this = FgCostSettling{}; }

    [[nodiscard]] bool observe(const Sample& s) noexcept
    {
        if (s.skipped) {
            if (probing_ && s.costRelated) {
                probing_ = false;
                left_ = 0;
                holdUntil_ = s.now + (kRetry100ns << failures_);
                failures_ = (std::min)(failures_ + 1u, kMaxDoublings);
            }
            return false;
        }
        if (!s.evaluated || s.reduced) return false;
        const bool first = lastEvaluated_ == 0;
        const bool idle = lastEvaluated_ && s.now - lastEvaluated_ >= kIdle100ns;
        lastEvaluated_ = s.now;
        if (first) return true;
        if (idle) {
            left_ = kEvaluations;
            recorded_ = 0;
            probing_ = true;
        }
        if (left_) {
            --left_;
            return true;
        }
        if (probing_ && ++recorded_ >= kProbeGroups) {
            probing_ = false;
            failures_ = 0;
        }
        return false;
    }

    [[nodiscard]] bool holding(int64_t now) const noexcept { return now < holdUntil_; }
    [[nodiscard]] int64_t holdUntil() const noexcept { return holdUntil_; }
    void clearHoldOnCooling() noexcept { holdUntil_ = 0; failures_ = 0; }

private:
    int64_t lastEvaluated_ = 0;
    int64_t holdUntil_ = 0;
    unsigned left_ = 0;
    unsigned recorded_ = 0;
    unsigned failures_ = 0;
    bool probing_ = false;
};

// Separate full-tier probe backoff (EngineController.cpp P0-2 / #496):
// 8 -> 16 -> 32 s exponential backoff, then bounded periodic retry (default 60 s,
// configurable e.g. 64 s option). Never shared with FgCostSettling's 2/4/8 s loop.
class FullTierBackoff {
public:
    static constexpr int64_t kSecond100ns = 10000000;
    static constexpr int64_t kBaseRetry100ns = 8 * kSecond100ns;
    static constexpr int64_t kDefaultMaxRetry100ns = 60 * kSecond100ns;
    static constexpr int64_t kExtendedMaxRetry100ns = 64 * kSecond100ns;
    static constexpr int64_t kProbePass100ns = 5 * kSecond100ns;
    static constexpr unsigned kStepDownThreshold = 3;
    static constexpr unsigned kMaxDoublings = 2;
    static constexpr unsigned kPeriodicCapFailures = 3;

    enum class ProbeOutcome { Running, Failed, Passed };

    struct ProbeSample {
        int64_t now = 0;
        double probeCostMs = 0.0;
        double nomMs = 0.0;
    };

    struct CooledReleaseInput {
        int64_t now = 0;
        double chosenFgMs = 0.0;
        double presentP95Ms = 0.0;
        double nomMs = 0.0;
    };

    explicit FullTierBackoff(int64_t maxRetry100ns = kDefaultMaxRetry100ns) noexcept
        : maxRetry100ns_(maxRetry100ns >= (kBaseRetry100ns << kMaxDoublings)
                             ? maxRetry100ns
                             : kDefaultMaxRetry100ns)
    {}

    void clear() noexcept
    {
        cooldownUntil_ = 0;
        backoffShift_ = 0;
        stepDownStreak_ = 0;
        probeOverStreak_ = 0;
        probeCleanSince_ = 0;
        probeActive_ = false;
        consecutiveFailures_ = 0;
        disabledAtNomMs_ = 0.0;
    }

    [[nodiscard]] bool cooling(int64_t now) const noexcept { return now < cooldownUntil_; }
    [[nodiscard]] int64_t cooldown_until() const noexcept { return cooldownUntil_; }
    [[nodiscard]] unsigned backoff_shift() const noexcept { return backoffShift_; }
    [[nodiscard]] unsigned consecutive_failures() const noexcept { return consecutiveFailures_; }
    [[nodiscard]] bool probe_active() const noexcept { return probeActive_; }
    [[nodiscard]] int64_t max_retry_100ns() const noexcept { return maxRetry100ns_; }

    // Require 3 consecutive step-downs before entering cooldown (8 -> 16 -> 32 s).
    [[nodiscard]] bool note_step_down(int64_t now, double nomMs) noexcept
    {
        if (!std::isfinite(nomMs) || nomMs <= 0.0) return false;
        if (++stepDownStreak_ < kStepDownThreshold) return false;
        const int64_t retry = kBaseRetry100ns << (std::min)(backoffShift_, kMaxDoublings);
        cooldownUntil_ = now + retry;
        backoffShift_ = (std::min)(backoffShift_ + 1u, kMaxDoublings);
        stepDownStreak_ = 0;
        probeActive_ = false;
        probeCleanSince_ = 0;
        probeOverStreak_ = 0;
        disabledAtNomMs_ = nomMs;
        return true;
    }

    void note_admitted() noexcept
    {
        stepDownStreak_ = 0;
        if (backoffShift_ > 0) {
            probeActive_ = true;
            probeOverStreak_ = 0;
        }
    }

    [[nodiscard]] ProbeOutcome observe_probe(const ProbeSample& s) noexcept
    {
        if (!probeActive_ || !std::isfinite(s.probeCostMs) ||
            !std::isfinite(s.nomMs) || s.nomMs <= 0.0) {
            return ProbeOutcome::Running;
        }
        if (s.probeCostMs > s.nomMs * 1.01) {
            ++probeOverStreak_;
            if (s.probeCostMs > s.nomMs * 1.03) probeCleanSince_ = 0;
            const bool failed = probeOverStreak_ >= 3u ||
                (s.probeCostMs > s.nomMs * 1.12 && probeOverStreak_ >= 2u);
            if (failed) {
                if (s.probeCostMs > s.nomMs * 1.02) ++consecutiveFailures_;
                else consecutiveFailures_ = 0;
                const int64_t retry = consecutiveFailures_ >= kPeriodicCapFailures
                    ? maxRetry100ns_
                    : (kBaseRetry100ns << (std::min)(backoffShift_, kMaxDoublings));
                cooldownUntil_ = s.now + retry;
                backoffShift_ = (std::min)(backoffShift_ + 1u, kMaxDoublings);
                probeActive_ = false;
                probeCleanSince_ = 0;
                probeOverStreak_ = 0;
                disabledAtNomMs_ = s.nomMs;
                return ProbeOutcome::Failed;
            }
            return ProbeOutcome::Running;
        }
        probeOverStreak_ = 0;
        if (!probeCleanSince_) probeCleanSince_ = s.now;
        if (s.now - probeCleanSince_ >= kProbePass100ns) {
            clear();
            return ProbeOutcome::Passed;
        }
        return ProbeOutcome::Running;
    }

    [[nodiscard]] bool check_nominal_growth(double nomMs) noexcept
    {
        if (backoffShift_ > 0 && disabledAtNomMs_ > 0.0 &&
            std::isfinite(nomMs) && nomMs > disabledAtNomMs_ * 1.15) {
            clear();
            return true;
        }
        return false;
    }

    [[nodiscard]] bool try_release_on_base_cooled(
        const FgRecoveryBudget& budget, const CooledReleaseInput& in) noexcept
    {
        if (!budget.baseCooled() || cooldownUntil_ <= in.now) return false;
        if (!std::isfinite(in.nomMs) || in.nomMs <= 0.0) return false;
        const double cooledBase = budget.baseCost(in.now).value_or(0.0);
        const double present = std::isfinite(in.presentP95Ms) ? (std::max)(0.0, in.presentP95Ms) : 0.0;
        if (in.chosenFgMs <= 0.0 || (cooledBase + in.chosenFgMs + present) <= in.nomMs * 0.98) {
            clear();
            return true;
        }
        return false;
    }

private:
    int64_t maxRetry100ns_ = kDefaultMaxRetry100ns;
    int64_t cooldownUntil_ = 0;
    unsigned backoffShift_ = 0;
    unsigned stepDownStreak_ = 0;
    unsigned probeOverStreak_ = 0;
    int64_t probeCleanSince_ = 0;
    bool probeActive_ = false;
    unsigned consecutiveFailures_ = 0;
    double disabledAtNomMs_ = 0.0;
};

} // namespace nr::fg::vfg
