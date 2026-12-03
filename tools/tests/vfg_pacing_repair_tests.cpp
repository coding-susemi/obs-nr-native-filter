// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_cadence.h"
#include "vfg_live_anchor.h"
#include "vfg_pacing_repair.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <vector>

using namespace nr::fg::vfg;
namespace {
unsigned checks = 0;
void expect(bool value, const char* message)
{
    ++checks;
    if (!value) throw std::runtime_error(message);
}

constexpr int64_t t60 = 166'667, t120 = 83'333;

double interval_stddev(const std::vector<int64_t>& times, std::size_t begin)
{
    std::vector<double> intervals;
    for (std::size_t i = begin + 1; i < times.size(); ++i)
        intervals.push_back(static_cast<double>(times[i] - times[i - 1]) / 10'000.0);
    double mean = 0;
    for (const double value : intervals) mean += value;
    mean /= static_cast<double>(intervals.size());
    double variance = 0;
    for (const double value : intervals) variance += (value - mean) * (value - mean);
    return std::sqrt(variance / static_cast<double>(intervals.size()));
}

void pattern_30_in_60()
{
    PushPacingRepair repair;
    UniqueCadence correctedCadence, originalCadence;
    std::vector<int64_t> output;
    int64_t sample = 0;
    unsigned repaired = 0, cadence30Locks = 0;
    uint64_t originalPeriod = 0;
    for (unsigned i = 0; i < 120; ++i) {
        const auto result = repair.apply(sample, sample, t60, false);
        output.push_back(result.pts);
        if (result.repaired) ++repaired;
        cadence30Locks += correctedCadence.observe(static_cast<uint64_t>(result.pts) * 100) == period_30hz;
        originalPeriod = originalCadence.observe(static_cast<uint64_t>(sample) * 100);
        expect(result.shift == result.pts - sample, "shift reports this sample");
        expect(std::abs(result.shift) <= t60, "repair shift stays within one transport");
        sample += (i % 2 ? 3 : 1) * t60;
    }
    expect(repair.stats().repaired >= 100, "1/3 pattern repairs after warmup");
    expect(interval_stddev(output, 10) < 1.0, "1/3 pattern output intervals are even");
    expect(cadence30Locks > 80, "repaired cadence repeatedly locks to 30 Hz");
    expect(originalPeriod == 0,
        "unrepaired 50 ms cadence loses its lock");
    std::printf("1/3 repaired=%llu jitter_ms=%.4f maxLate=%lld maxEarly=%lld cadence=%llu\n",
        static_cast<unsigned long long>(repair.stats().repaired), interval_stddev(output, 10),
        static_cast<long long>(repair.stats().maxLate),
        static_cast<long long>(repair.stats().maxEarly),
        static_cast<unsigned long long>(period_30hz));
}

void pattern_40_in_120_and_even_cadence()
{
    PushPacingRepair repair;
    std::vector<int64_t> output;
    int64_t sample = 0;
    for (unsigned i = 0; i < 120; ++i) {
        output.push_back(repair.apply(sample, sample, t120, false).pts);
        sample += (i % 2 ? 4 : 2) * t120;
    }
    expect(repair.stats().repaired > 0, "2/4 pattern repairs");
    expect(interval_stddev(output, 10) < 1.0, "2/4 pattern becomes 25 ms cadence");
    const double meanInterval = static_cast<double>(output.back() - output[10]) / static_cast<double>(output.size() - 11);
    expect(std::abs(meanInterval - 250'000.0) < 10'000.0,
        "2/4 output mean is 25 ms in 100 ns units");

    PushPacingRepair evenRepair;
    int64_t evenSample = 0, maxShift = 0;
    for (unsigned i = 0; i < 90; ++i) {
        const auto result = evenRepair.apply(evenSample, evenSample, t60, false);
        maxShift = (std::max)(maxShift, std::abs(result.shift));
        evenSample += 2 * t60;
    }
    expect(maxShift < 10'000, "even 2/2 cadence shifts less than 1 ms");

    PushPacingRepair native60;
    for (unsigned i = 0; i < 60; ++i) {
        const auto result = native60.apply(static_cast<int64_t>(i) * t60,
            static_cast<int64_t>(i) * t60, t60, false);
        expect(result.pts == static_cast<int64_t>(i) * t60, "60-in-60 timestamps pass through");
    }
    expect(native60.stats().repaired == 0, "60-in-60 content passes through");
}

void variable_stall_and_boundaries()
{
    PushPacingRepair variable;
    int64_t sample = 0;
    for (unsigned i = 0; i < 150; ++i) {
        const auto result = variable.apply(sample, sample, t60, false);
        expect(result.pts >= sample - t60 && result.pts <= sample + t60,
            "variable-rate output remains bounded");
        constexpr int offsets[]{0, 6, 0, -6, 0, 0, 6, 0, -6, 0, 0, 6, 0, -6, 0, 0};
        const int64_t next = static_cast<int64_t>(i + 1) * (5 * t60 / 2) +
            static_cast<int64_t>(offsets[(i + 1) % std::size(offsets)]) * t60 / 5;
        sample = next;
    }
    expect(variable.stats().variable > 0 && variable.stats().repaired == 0,
        "unexplained variable cadence remains unrepaired");

    PushPacingRepair stall;
    sample = 0;
    int64_t previousOutput = 0;
    for (unsigned i = 0; i < 35; ++i) {
        const auto result = stall.apply(sample, sample, t60, false);
        expect(result.disposition == PushPacingRepair::Disposition::emit &&
            result.pts <= sample + t60 && (!i || result.pts > previousOutput),
            "stall restart preserves strictly increasing bounded output");
        previousOutput = result.pts;
        sample += (i % 2 ? 3 : 1) * t60;
        if (i == 20) sample += 9 * t60;
    }
    expect(stall.stats().restarts > 0, "stall restarts the fit");
    const auto boundary = stall.apply(-5'000'000, -5'000'000, t60, true);
    expect(boundary.pts == -5'000'000, "explicit boundary permits time-base jump");
}

void transport_delta_contract()
{
    TransportIntervalEstimator estimator;
    for (int64_t t = 1'000'000'000; t <= 1'020'000'000; t += 10'000'000)
        expect(estimator.observe(t) == TransportIntervalEstimator::kDefaultNs, "median estimator warmup");
    expect(estimator.observe(1'030'000'000) == 10'000'000, "rolling median uses regular intervals");
    expect(estimator.observe(1'080'000'000) == 10'000'000, "median rejects a long interval outlier");
    expect(estimator.observe(1'580'000'001) == TransportIntervalEstimator::kDefaultNs, "stall restarts warmup");
    for (const int64_t t : std::array<int64_t, 4>{1'070'000'000, 1'060'000'000, 1'070'000'000, INT64_MIN})
        expect(estimator.observe(t) == TransportIntervalEstimator::kDefaultNs, "non-monotonic input resets estimator");
    struct Transport { int64_t interval, expected; };
    for (const auto [interval, expected] : {Transport{1'000'000, 4'000'000}, {4'166'667, 4'166'667},
            {8'333'333, 8'333'333}, {42'006'667, 42'006'667}, {51'000'000, 50'000'000}}) {
        estimator.reset();
        for (int i = 0; i < 3; ++i)
            expect(estimator.observe(i * interval) == TransportIntervalEstimator::kDefaultNs, "transport warmup");
        const auto measured = estimator.observe(3 * interval);
        std::printf("transport interval_ns=%lld measured_ns=%lld\n", interval, measured);
        expect(measured == expected, "transport median clamps only outside 4-50 ms");
    }

    const auto corrected = PushPacingRepair::Result{11, true, 1};
    const auto times = repaired_times(1'234, 5'000, corrected);
    expect(times && times->repairedContentPtsNs == 1'334 && times->phaseArrivalNs == 5'100,
        "conversion preserves sub-100 ns residue");
    expect(!repaired_times(INT64_MAX, 1, corrected), "content timestamp overflow is rejected");
    expect(!repaired_times(1, INT64_MAX, corrected), "phase arrival overflow is rejected");
}

void anchor_tracks_drift_through_jitter()
{
    constexpr uint64_t ptsEpoch = UINT64_MAX - 8'000'000'000, hostEpoch = (uint64_t{1} << 58) + 37;
    for (const int ppm : {-9'000, 2'000, 9'000}) {
        LiveAnchorClock clock;
        LiveAnchorClock::Timing timing;
        const auto tick = static_cast<uint64_t>(20'000'000 + ppm * 20);
        uint64_t ideal = hostEpoch;
        for (uint64_t i = 0; i < 96; ++i) {
            ideal = hostEpoch + i * tick;
            const auto arrival = i % 4 == 0 || i % 4 == 3 ? ideal + 2'000'000 : ideal - 2'000'000;
            timing = clock.observe({ptsEpoch + i * 20'000'000, arrival}, period_120hz);
        }
        std::printf("anchor injected_ppm=%d clock_ppm=%.6f callback_minus_anchor_ms=%.6f jitter_ms=%.6f "
            "phase_ms=%.6f extra_ns=%llu target_ns=%llu locked=%d snaps=%llu\n", ppm, timing.clockDriftPpm,
            timing.callbackMinusAnchorMs, timing.callbackJitterMs, timing.phaseMs, timing.deadline_extra_ns(),
            timing.realTargetNs, timing.locked, timing.snaps);
        expect(timing.locked && timing.snaps == 0 &&
            std::abs(timing.clockDriftPpm - (std::clamp)(ppm, -5'000, 5'000)) < 0.000001,
            "callback jitter does not corrupt drift or exceed either frequency rail");
        if (ppm != 2'000) continue;
        expect(timing.anchorNs == ideal && timing.callbackMinusAnchorMs == 2 && timing.phaseMs == 8.333333 &&
            timing.realTargetNs == ideal + 8'333'333 && timing.deadline_extra_ns() == 1'000'000,
            "symmetric 2 ms noise leaves the content phase intact and caps deadline slack at 1 ms");
        bool intermediateSlack = false;
        for (uint64_t i = 96; i < 288; ++i) {
            timing = clock.observe({ptsEpoch + i * 20'000'000, hostEpoch + i * tick}, period_120hz);
            intermediateSlack |= timing.deadline_extra_ns() > 0 && timing.deadline_extra_ns() < 1'000'000;
        }
        expect(timing.snaps == 0 && intermediateSlack && timing.deadline_extra_ns() == 0, "quiet callbacks shed slack");
    }
}

void edge_inputs()
{
    constexpr std::array<int64_t, 4> samples{1'000'000, 900'000, 899'999, 899'998};
    constexpr std::array<int64_t, 4> transports{166'667, 166'667, 0, -1};
    constexpr std::array<int64_t, 4> expected{1'000'000, 1'010'000, 1'020'000, 1'030'000};
    PushPacingRepair invalidTransport;
    int64_t prior = 0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto result = invalidTransport.apply(samples[i], samples[i], transports[i], false);
        expect(result.disposition == PushPacingRepair::Disposition::emit &&
            result.pts == expected[i] && (!i || result.pts > prior),
            "invalid transport retains the non-boundary output frontier");
        prior = result.pts;
    }

    PushPacingRepair edge;
    const auto nearLimit = edge.apply(INT64_MAX - 9'999, INT64_MAX - 9'999, t60, false);
    const auto noProgress = edge.apply(INT64_MAX - 10'000, INT64_MAX - 10'000, t60, false);
    expect(nearLimit.disposition == PushPacingRepair::Disposition::emit &&
        noProgress.disposition == PushPacingRepair::Disposition::noRepresentableProgress,
        "near-maximum reversal returns checked non-emission");
    const auto boundary = edge.apply(1, 1, t60, true);
    expect(boundary.disposition == PushPacingRepair::Disposition::emit && boundary.pts == 1,
        "explicit boundary resets the output frontier");
    PushPacingRepair representable;
    const auto beforeGuard = representable.apply(INT64_MAX - 10'001, INT64_MAX - 10'001, t60, false);
    const auto guard = representable.apply(INT64_MAX - 10'002, INT64_MAX - 10'002, t60, false);
    expect(guard.disposition == PushPacingRepair::Disposition::emit &&
        guard.pts == beforeGuard.pts + 10'000, "near-maximum guard advances exactly 1 ms when representable");

}

void late_guard_and_repeatability()
{
    PushPacingRepair resetRepair;
    const auto beforeReset = resetRepair.apply(1'000'000, 1'000'000, t60, false);
    resetRepair.reset();
    const auto afterReset = resetRepair.apply(-5'000'000, -5'000'000, t60, false);
    expect(beforeReset.pts == 1'000'000 && afterReset.pts == -5'000'000,
        "reset clears the previous time base");

    PushPacingRepair repair;
    int64_t time = 0;
    PushPacingRepair::Result previous{};
    for (unsigned i = 0; i < 30; ++i) {
        previous = repair.apply(time, time, t60, false);
        time += (i % 2 ? 3 : 1) * t60;
    }
    const int64_t early = previous.pts - previous.shift + 1;
    const auto guarded = repair.apply(early, early, t60, false);
    expect(!guarded.repaired, "guard fixture is a pass-through frame");
    expect(guarded.disposition == PushPacingRepair::Disposition::emit &&
        guarded.pts == previous.pts + 10'000 && guarded.shift == guarded.pts - early,
        "non-boundary pass-through receives exact monotonic guard and correct shift");

    PushPacingRepair first, second;
    int64_t t1 = 0, t2 = 0;
    for (unsigned i = 0; i < 50; ++i) {
        const auto a = first.apply(t1, t1, t60, false);
        const auto b = second.apply(t2, t2, t60, false);
        expect(a.pts == b.pts && a.repaired == b.repaired, "identical input is deterministic");
        t1 += (i % 2 ? 3 : 1) * t60;
        t2 += (i % 2 ? 3 : 1) * t60;
    }
}
void presenter_locks_through_one_spike()
{
    for (const auto maxInterval : {cadence_max_interval_live_ns, cadence_max_interval_legacy_ns}) {
        for (const auto [spike, next, allow, kept, nextLock] : std::array{
            std::array<uint64_t, 5>{50'100'000, period_30hz, 1, period_30hz, period_30hz},
            std::array<uint64_t, 5>{90'000'000, 50'100'000, 1, period_30hz, 0},
            std::array<uint64_t, 5>{90'000'001, period_30hz, 1, 0, 0},
            std::array<uint64_t, 5>{50'100'000, period_30hz, 0, 0, 0}}) {
            PresenterCadence cadence;
            uint64_t now = period_30hz, locked = 0;
            for (unsigned i = 0; i < 8; ++i, now += period_30hz)
                locked = cadence.observe(now, maxInterval, true);
            expect(locked == period_30hz, "spike fixture starts with a real 30Hz lock");
            now += spike - period_30hz;
            expect(cadence.observe(now, maxInterval, allow != 0) == kept, "only one bounded spike preserves the lock");
            expect(cadence.observe(now + next, maxInterval, true) == nextLock, "normal next tick stays locked; a second spike relocks");
        }
    }
}

void presenter_resets_only_on_sustained_or_severe_lateness()
{
    expect(OriginalLateness::grace(0) == 5'000'000 &&
        OriginalLateness::grace(period_60hz) == 5'555'555 &&
        OriginalLateness::grace(period_30hz) == 11'111'111 &&
        OriginalLateness::grace(period_24hz) == 12'000'000, "original deadline follows the cadence within bounds");
    OriginalLateness late;
    expect(!late.requires_reset(8'000'000), "first mild late original does not reset the live pipeline");
    expect(late.requires_reset(8'000'000), "two consecutive late originals reset the pipeline");
    late.presented();
    expect(!late.requires_reset(8'000'000), "an on-time original clears the late streak");
    late.presented();
    expect(late.requires_reset(30'000'000), "one severe late original resets the pipeline");
}

void repaired_slow_tail_and_rate_change()
{
    for (const auto slow : {period_30hz, period_24hz}) {
        for (const auto fast : {period_60hz, period_40hz}) {
            PushPacingRepair repair;
            PresenterCadence cadence;
            uint64_t raw = 1'000'000'000;
            auto tick = [&](uint64_t gap) {
                raw += gap;
                const auto r = repair.apply(raw / 100, raw / 100, t60, false);
                const auto times = repaired_times(raw, raw, r).value();
                return cadence.observe_repaired(times.repairedContentPtsNs, raw, cadence_max_interval_live_ns);
            };
            uint64_t lock = 0;
            for (unsigned i = 0; i < 24; ++i) lock = tick(slow);
            expect(lock == slow, "warm cadence comes from repaired unique originals");
            for (const uint64_t gap : std::array<uint64_t, 8>{50'100'000, slow, slow, 90'000'000,
                     period_60hz, period_60hz, slow, slow}) {
                lock = tick(gap);
                const auto plan = plan_cadence(raw, 0, lock, 4);
                expect(lock == slow && plan.can_stage_tail(lock, 4, plan.target(3)),
                    "isolated late and two early originals keep the slow 4x tail eligible");
            }
            for (unsigned i = 0; i < 16; ++i) {
                lock = tick(fast);
                if (i >= 3) expect(lock == fast, "sustained faster input relocks within four raw intervals");
            }
        }
    }
}

void repaired_transport_pattern_change()
{
    PushPacingRepair repair;
    PresenterCadence cadence;
    uint64_t raw = 1'000'000'000;
    auto tick = [&](uint64_t gap) {
        raw += gap;
        const auto r = repair.apply(raw / 100, raw / 100, t60, false);
        return cadence.observe_repaired(repaired_times(raw, raw, r)->repairedContentPtsNs,
            raw, cadence_max_interval_live_ns);
    };
    for (unsigned i = 0; i < 48; ++i) {
        const auto lock = tick(i % 2 ? 3 * period_60hz : period_60hz);
        if (i >= 24) expect(lock == period_30hz, "1/3 transport pattern converges on repaired 30Hz");
    }
    for (unsigned i = 0; i < 48; ++i) {
        const auto lock = tick(i % 2 ? 2 * period_60hz : period_60hz);
        if (i >= 16) expect(lock == period_40hz, "alternating 1/2 transport pattern leaves slow lock");
    }
}

void queued_slow_plan_recovers_phase()
{
    uint64_t arrival = 1'000'000'000;
    auto predecessor = plan_cadence(arrival, 0, period_30hz, 4).originalNs;
    for (unsigned i = 0; i < 8; ++i) {
        arrival += i < 2 ? period_60hz : period_30hz;
        auto plan = plan_cadence(arrival, 0, period_30hz, 4);
        plan.follow_queued(predecessor, true);
        expect(plan.target(1) > predecessor && plan.target(4) == plan.originalNs,
            "compressed tail still puts every synthetic after the previous original");
        if (i >= 5) expect(plan.originalNs == arrival + period_30hz + 5'000'000,
            "an early pair must not permanently add another period of original latency");
        predecessor = plan.originalNs;
    }
}
} // namespace

int main()
{
    try {
        pattern_30_in_60();
        pattern_40_in_120_and_even_cadence();
        variable_stall_and_boundaries();
        transport_delta_contract();
        anchor_tracks_drift_through_jitter();
        edge_inputs();
        late_guard_and_repeatability();
        presenter_locks_through_one_spike();
        repaired_slow_tail_and_rate_change();
        repaired_transport_pattern_change();
        queued_slow_plan_recovers_phase();
        presenter_resets_only_on_sustained_or_severe_lateness();
        std::printf("PASS vfg_pacing_repair: %u assertions\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL vfg_pacing_repair after %u assertions: %s\n", checks, error.what());
        return 1;
    }
}
