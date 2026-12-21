// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - presenter contract checks plus deterministic 2x capture jitter A/B suite
#include "fg_vfg_session.h"
#include "fg_backend.h"
#include "vfg_cadence.h"
#include "vfg_display_locked_pacing.h"
#include "vfg_live_anchor.h"
#include "vfg_live_timing.h"
#include "vfg_recovery_budget.h"
#include "vfg_reflex.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace nr::fg::vfg;

unsigned g_checks = 0;

void expect(bool ok, const char* msg)
{
    ++g_checks;
    if (!ok) throw std::runtime_error(msg);
}

void test_session_and_priority_contract()
{
    Session s{};
    expect(validate_session_header(s), "default session header valid");
    expect(s.sessionVersion == 8 && max_pair_subframes == 7, "Session v8 with seven subframes");
    s.backend = Backend::RifeTrt;
    s.multiplier = 4;
    s.prioritySplitMode = 2;
    s.cudaGraphEnabled = 1;
    expect(validate_session_header(s), "RifeTrt prioritySplitMode=2 valid");
    expect(d3d_queue_priority_for_mode(0, false) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, "mode 0 queue normal");
    expect(d3d_queue_priority_for_mode(1, false) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "mode 1 queue high");
    expect(d3d_queue_priority_for_mode(s.prioritySplitMode, false) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        "mode 2 queue normal");
    expect(d3d_queue_priority_for_mode(s.prioritySplitMode, true) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        "mode 2 overrides legacy high queue priority");
    expect(d3d_queue_priority_for_mode(3, false) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "mode 3 queue high");
    expect(cuda_stream_priority_for_mode(0) == 0 && cuda_stream_priority_for_mode(s.prioritySplitMode) == 0,
        "mode 0/2 cuda normal");
    expect(cuda_stream_priority_for_mode(1) < 0 && cuda_stream_priority_for_mode(3) < 0, "mode 1/3 cuda high");
}

void test_capture_pair_budget_clock_contract()
{
    CapturePairBudgetClock budget;
    expect(!budget.active() && budget.count() == 0 && budget.windowInterval100ns() == 0,
        "fresh CapturePairBudgetClock starts inactive");

    for (int i = 0; i < 8; ++i) {
        expect(budget.observe(166'666, 166'666) == 166'666, "nominal 60 Hz fills window");
    }
    expect(budget.active() && budget.count() == CapturePairBudgetClock::kWindow,
        "window saturates at 8 pairs");

    // Veyra 2.2.6 (7e5565b) Hagibis / HDMI DirectML 2x regression:
    // a single early PTS pair (16.1535 ms) must not drop the running budget below a
    // 16.249 ms GPU estimate, and its compensating long span (17.1797 ms) must not
    // inflate the negotiated 16.6666 ms budget.
    expect(budget.observe(161'535, 166'666) == 166'024 && budget.windowInterval100ns() > 162'490,
        "one early callback keeps sustainable pair budget");
    expect(budget.observe(171'797, 166'666) == 166'666,
        "compensating span cannot grow negotiated budget");
    expect(budget.limit2x(143'500, 17'000, 10'000) == 56'333,
        "2x cap includes base work and deadline margin only once");
    expect(budget.limit2x(0, 17'000, 10'000) == 0,
        "no extra phase during overload");
    expect(budget.limit2x(27'000, 17'000, 10'000) == 27'000,
        "short GPU work gains no artificial delay");

    for (int i = 0; i < 8; ++i) (void)budget.observe(158'000, 166'666);
    expect(budget.observe(158'000, 166'666) == 158'000,
        "sustained faster input tightens pair budget");

    // Out-of-band cadence change resets immediately without retaining stale spans.
    expect(budget.observe(83'333, 166'666) == 83'333 && !budget.active(),
        "out-of-band cadence change passes through and resets window");
    expect(budget.limit2x(143'500, 17'000, 10'000) == 143'500,
        "inactive window retains original allowance");
    expect(budget.observe(162'000, 166'666) == 162'000 && budget.count() == 1,
        "no stale spans survive a cadence change");

    // Negotiated rate change and explicit reset clear the window.
    expect(budget.observe(333'333, 333'333) == 333'333 && budget.count() == 1,
        "negotiated rate change starts a fresh window");
    budget.reset();
    expect(!budget.active() && budget.observe(320'000, 333'333) == 320'000,
        "reset drops prior pair budget across history resets");

    // Exact +/- period/8 boundary and adversarial overflow safety.
    budget.reset();
    constexpr int64_t p60 = 166'664; // divisible by 8 -> tolerance = 20,833
    constexpr int64_t tol = p60 / 8;
    expect(budget.observe(p60 - tol, p60) == p60 - tol && budget.active(),
        "exact -period/8 boundary stays in-band");
    expect(budget.observe(p60 + tol, p60) == p60 && budget.count() == 2,
        "exact +period/8 boundary stays in-band and clamps to negotiated period");
    expect(budget.observe(p60 - tol - 1, p60) == p60 - tol - 1 && !budget.active(),
        "span beyond -period/8 resets window");
    expect(budget.observe(p60, p60) == p60 && budget.active(), "re-enter window");
    expect(budget.observe(p60 + tol + 1, p60) == p60 + tol + 1 && !budget.active(),
        "span beyond +period/8 resets window");

    constexpr int64_t maxI64 = (std::numeric_limits<int64_t>::max)();
    expect(budget.observe(166'666, 0) == 166'666 && !budget.active(), "zero period resets safely");
    expect(budget.observe(166'666, -100) == 166'666 && !budget.active(), "negative period resets safely");
    expect(budget.observe(166'666, maxI64) == 166'666 && !budget.active(), "extreme period resets safely");
    expect(budget.observe(166'666, 166'666) == 166'666 && budget.active(), "valid period activates");
    expect(budget.limit2x(100'000, maxI64, maxI64) == 0, "extreme base/margin saturates to zero");
    expect(budget.limit2x(100'000, -50'000, -50'000) == 83'333,
        "negative base/margin cannot inflate ceiling above half interval");

    // Negotiated period & exact 64-bit integer span helpers.
    constexpr uint64_t ntsc5994Ns = 16'683'333;
    expect(resolveCapture2xPeriodNs(period_60hz, ntsc5994Ns) == ntsc5994Ns,
        "59.94 Hz transport period preserved over nominal 60 Hz cadence band");
    expect(resolveCapture2xPeriodNs(period_30hz, period_60hz) == period_30hz,
        "30 Hz content cadence preserved when transport is 60 Hz");
    expect(resolveCapture2xPeriodNs(period_60hz, 0) == period_60hz,
        "zero transport period falls back to cadence period");

    constexpr uint64_t highEpoch = (uint64_t{1} << 58) + 123'456;
    expect(capturePairSpan100ns(highEpoch, highEpoch + 16'153'500, 166'666, false) == 161'535,
        "integer pair span keeps exact 100 ns precision above 2^53");
    expect(capturePairSpan100ns(highEpoch, highEpoch + 16'153'500, 166'666, true) == 166'666,
        "reset pair span falls back to negotiated period");
    expect(capturePairSpan100ns(highEpoch, highEpoch + 500'000, 166'666, false) == 166'666 &&
        capturePairSpan100ns(highEpoch, highEpoch + 150'000'000, 166'666, false) == 166'666 &&
        capturePairSpan100ns(highEpoch, highEpoch, 166'666, false) == 166'666,
        "out-of-range or non-monotonic spans fall back safely");
}

void test_capture_2x_eligibility_and_mode_gates()
{
    auto makeValid = []() noexcept {
        Capture2xPhaseEligibility e{};
        e.live = true;
        e.localVfg = true;
        e.hasPlan = true;
        e.continuous = true;
        e.fixedRefresh = true;
        e.sessionMultiplier = 2;
        e.activeMultiplier = 2;
        return e;
    };

    const auto evalOnce = [](CapturePairBudgetClock& clock, const Capture2xPhaseEligibility& e,
                             int64_t span, bool hasEst, int64_t learned, int64_t base,
                             int64_t margin, int64_t fallbackLead) {
        Capture2xPhaseInput in{};
        in.eligibility = e;
        in.pairSpan100ns = span;
        in.capturePeriod100ns = 166'666;
        in.nominalPeriod100ns = 166'666;
        in.baseWork100ns = base;
        in.margin100ns = margin;
        in.fallbackLead100ns = fallbackLead;
        return evaluateCapture2xPhase(clock, in, [&](int64_t) noexcept {
            return Capture2xAllowance{hasEst, learned};
        });
    };

    // Valid baseline: cold start preserves clamped fallback lead; warm load bounds extra phase.
    CapturePairBudgetClock clock;
    const auto cold = evalOnce(clock, makeValid(), 166'666, false, 0, 0, 5'000, 50'000);
    expect(cold.bounded && cold.windowActive && cold.extraPhase100ns == 50'000,
        "cold start preserves 5 ms fallback lead inside half-period cap");

    const auto coldClamped = evalOnce(clock, makeValid(), 166'666, false, 0, 0, 10'000, 120'000);
    expect(coldClamped.extraPhase100ns == 73'333,
        "cold start clamps oversized fallback lead to half-period minus margin");

    const auto warmHeavy = evalOnce(clock, makeValid(), 166'666, true, 143'500, 17'000, 10'000, 50'000);
    expect(warmHeavy.bounded && warmHeavy.windowActive &&
        warmHeavy.fgPhaseAllowance100ns == 56'333 && warmHeavy.extraPhase100ns == 73'333,
        "warm heavy 2x caps extra phase at half-period minus margin");

    const auto warmLight = evalOnce(clock, makeValid(), 166'666, true, 27'000, 5'000, 2'000, 50'000);
    expect(warmLight.fgPhaseAllowance100ns == 27'000 && warmLight.extraPhase100ns == 32'000,
        "warm light 2x uses only needed phase without artificial delay");

    const auto overload = evalOnce(clock, makeValid(), 166'666, true, 0, 17'000, 10'000, 50'000);
    expect(overload.fgPhaseAllowance100ns == 0 && overload.extraPhase100ns == 17'000,
        "overload keeps zero extra FG phase");

    // Verify every disqualifying gate disables bounded 2x and resets the window.
    const auto assertDisqualified = [&](auto mutate, const char* label) {
        CapturePairBudgetClock c;
        (void)evalOnce(c, makeValid(), 166'666, true, 143'500, 17'000, 10'000, 50'000);
        expect(c.active(), "window active before gate flip");
        auto e = makeValid();
        mutate(e);
        const auto out = evalOnce(c, e, 161'535, true, 143'500, 17'000, 10'000, 50'000);
        expect(!out.bounded && !out.windowActive && !c.active() && out.budgetInterval100ns == 166'666, label);
    };
    assertDisqualified([](auto& e) { e.live = false; }, "non-live excluded");
    assertDisqualified([](auto& e) { e.localVfg = false; }, "non-local VFG excluded");
    assertDisqualified([](auto& e) { e.hasPlan = false; }, "missing plan excluded");
    assertDisqualified([](auto& e) { e.continuous = false; }, "discontinuity excluded");
    assertDisqualified([](auto& e) { e.historyReset = true; }, "history reset excluded");
    assertDisqualified([](auto& e) { e.flowCut = true; }, "shot/flow cut excluded");
    assertDisqualified([](auto& e) { e.repairing = true; }, "pacing repair excluded");
    assertDisqualified([](auto& e) { e.halfRate = true; }, "half-rate 60->30 excluded");
    assertDisqualified([](auto& e) { e.stretched = true; }, "gap-stretched pair excluded");
    assertDisqualified([](auto& e) { e.promoted = true; }, "3x-promoted pair excluded");
    assertDisqualified([](auto& e) { e.variable = true; }, "variable cadence excluded");
    assertDisqualified([](auto& e) { e.holdInterval = true; }, "still hold excluded");
    assertDisqualified([](auto& e) { e.fixedRefresh = false; }, "VRR/tearing excluded");
    assertDisqualified([](auto& e) { e.customOutputRate = true; }, "custom output rate excluded");
    assertDisqualified([](auto& e) { e.smoothProfile = true; }, "Smooth profile excluded");
    assertDisqualified([](auto& e) { e.sessionMultiplier = 4; }, "4x session excluded");
    assertDisqualified([](auto& e) { e.activeMultiplier = 3; }, "non-2x active multiplier excluded");

    // LiveAnchorClock::set_phase updates phaseMs and realTargetNs without perturbing anchor/snaps.
    LiveAnchorClock anchor;
    constexpr uint64_t epoch = 10'000'000'000ull;
    LiveAnchorClock::Timing t{};
    for (uint64_t i = 0; i < 20; ++i) {
        t = anchor.observe({epoch + i * period_60hz, epoch + i * period_60hz}, period_60hz + 5'000'000);
    }
    const uint64_t anchorBefore = t.anchorNs;
    const uint64_t snapsBefore = t.snaps;
    const auto updated = anchor.set_phase(period_60hz + 7'333'300);
    expect(updated.anchorNs == anchorBefore && updated.snaps == snapsBefore &&
        std::abs(updated.phaseMs - 24.0) < 0.001 &&
        updated.realTargetNs == anchorBefore + period_60hz + 7'333'300,
        "LiveAnchorClock::set_phase syncs bounded 2x phase cleanly");
}

enum class Capture2xArm { LegacyRawSpan, UncappedAllowance, PlayerBounded, ObsBefore, ObsBounded };

struct Capture2xAbMetrics {
    unsigned hysteresisOffPairs = 0;
    unsigned spuriousStepDowns = 0;
    unsigned expiredSubframes = 0;
    unsigned followQueuedTriggers = 0;
    unsigned budgetInflationPairs = 0;
    unsigned admissionStalls = 0;
    std::size_t peakQueueDepth = 0;
    double maxPhaseStepMs = 0.0;
    double maxLatencyAnchorMs = 0.0;
    double maxLatencyArrivalMs = 0.0;
    double meanLatencyArrivalMs = 0.0;
};

struct Capture2xBurstScenario {
    const char* name = "";
    uint64_t periodNs = period_60hz;
    double baseMs = 0.0;
    double fgMs = 0.0;
    double presentMs = 0.0;
    std::vector<int64_t> ptsOffsetsNs;
};

Capture2xAbMetrics run_capture_2x_ab(const Capture2xBurstScenario& sc, Capture2xArm arm)
{
    Capture2xAbMetrics m{};
    FgRecoveryBudget budget;
    PhaseAllowanceHysteresis phaseHysteresis;
    CapturePairBudgetClock pairBudgetClock;
    LiveAnchorClock liveClock;
    PresenterCadence cadence;

    std::deque<uint64_t> queue; // scheduled originalNs of in-flight pairs
    constexpr uint64_t epochNs = 10'000'000'000ull;
    const int64_t capturePeriod100ns = to_100ns(sc.periodNs);
    const int64_t present100ns = static_cast<int64_t>(std::llround(sc.presentMs * 10'000.0));
    const double totalCostMs = sc.baseMs + sc.fgMs + sc.presentMs;
    const uint64_t totalCostNs = static_cast<uint64_t>(std::llround(totalCostMs * 1e6));

    uint64_t prevPtsNs = 0;
    uint64_t lastOriginal = 0;
    bool havePrevExtra = false;
    int64_t prevExtra100ns = 0;
    double latencyArrivalSumMs = 0.0;
    unsigned measuredPairs = 0;

    for (std::size_t i = 0; i < sc.ptsOffsetsNs.size(); ++i) {
        const uint64_t arrivalNs = epochNs + static_cast<uint64_t>(i) * sc.periodNs;
        const int64_t offsetNs = sc.ptsOffsetsNs[i];
        const uint64_t ptsNs = offsetNs >= 0
            ? arrivalNs + static_cast<uint64_t>(offsetNs)
            : arrivalNs - static_cast<uint64_t>(-offsetNs);
        const int64_t at100ns = to_100ns(arrivalNs);

        // Retire originals whose presentation time has elapsed before this arrival.
        while (!queue.empty() && queue.front() <= arrivalNs) {
            queue.pop_front();
        }

        // Record the previous pair's GPU completion cost so FgRecoveryBudget stays warm.
        if (i > 0) {
            budget.complete({sc.baseMs + sc.fgMs, true, false, at100ns, sc.fgMs, true});
        }

        const uint64_t lockedPeriod = cadence.observe(ptsNs, cadence_max_interval_live_ns, false);
        const uint64_t effectivePeriod = lockedPeriod ? lockedPeriod : sc.periodNs;
        auto plan = plan_cadence(arrivalNs, 0, effectivePeriod, 2);
        const uint64_t initialLeadNs =
            plan.originalNs > arrivalNs + effectivePeriod ? plan.originalNs - arrivalNs - effectivePeriod : 0;
        const uint64_t initialPhaseNs = plan.originalNs ? plan.originalNs - arrivalNs : 0;
        auto timing = liveClock.observe({ptsNs, arrivalNs}, initialPhaseNs);
        if (i == 0) {
            prevPtsNs = ptsNs;
            continue;
        }

        const int64_t pairSpan100ns = capturePairSpan100ns(prevPtsNs, ptsNs, capturePeriod100ns, false);
        prevPtsNs = ptsNs;
        const int64_t baseWork100ns = budget.processingAllowance(at100ns, capturePeriod100ns) + present100ns;
        const int64_t margin100ns = to_100ns(timing.deadline_extra_ns());

        int64_t budgetInterval100ns = capturePeriod100ns;
        int64_t extraPhase100ns = 0;

        const auto scheduled = (std::max)(arrivalNs, timing.anchorNs + initialPhaseNs);
        if (arm == Capture2xArm::ObsBefore) {
            plan.originalNs = scheduled;
        } else if (arm == Capture2xArm::LegacyRawSpan) {
            // Baseline A0: raw single-pair PTS span drives hysteresis and sustainability.
            budgetInterval100ns = pairSpan100ns;
            const auto ratio = budget.fullLoadRatio(at100ns, budgetInterval100ns);
            const int64_t learned = phaseHysteresis.apply(at100ns, ratio, budget.fgCost100ns(at100ns));
            const int64_t half = capturePeriod100ns / 2;
            const int64_t cap = baseWork100ns + margin100ns < half ? half - baseWork100ns - margin100ns : 0;
            extraPhase100ns = baseWork100ns + (std::min)(learned, cap);
            const uint64_t targetNs = timing.anchorNs + effectivePeriod + from_100ns(extraPhase100ns);
            plan.originalNs = (std::max)(arrivalNs, targetNs);
        } else if (arm == Capture2xArm::UncappedAllowance) {
            // Baseline A1: smoothed pair budget WITHOUT limit2x cap (extends queue / adds latency).
            budgetInterval100ns = pairBudgetClock.observe(pairSpan100ns, capturePeriod100ns);
            const auto ratio = budget.fullLoadRatio(at100ns, budgetInterval100ns);
            const int64_t learned = phaseHysteresis.apply(at100ns, ratio, budget.fgCost100ns(at100ns));
            extraPhase100ns = baseWork100ns + learned;
            const uint64_t targetNs = timing.anchorNs + effectivePeriod + from_100ns(extraPhase100ns);
            plan.originalNs = (std::max)(arrivalNs, targetNs);
        } else {
            // Player budget followed by the existing, tighter OBS schedule.
            const Capture2xPhaseInput input{
                .eligibility = {
                    .live = true,
                    .localVfg = true,
                    .hasPlan = plan.originalNs != 0,
                    .continuous = true,
                    .historyReset = false,
                    .flowCut = false,
                    .repairing = false,
                    .halfRate = false,
                    .stretched = false,
                    .promoted = false,
                    .variable = false,
                    .holdInterval = false,
                    .fixedRefresh = true,
                    .customOutputRate = false,
                    .smoothProfile = false,
                    .sessionMultiplier = 2,
                    .activeMultiplier = 2
                },
                .pairSpan100ns = pairSpan100ns,
                .capturePeriod100ns = capturePeriod100ns,
                .nominalPeriod100ns = to_100ns(effectivePeriod),
                .baseWork100ns = baseWork100ns,
                .margin100ns = margin100ns,
                .fallbackLead100ns = to_100ns(initialLeadNs)
            };
            const auto decision = evaluateCapture2xPhase(
                pairBudgetClock, input, [&](int64_t interval100ns) {
                    const auto ratio = budget.fullLoadRatio(at100ns, interval100ns);
                    const int64_t learned = phaseHysteresis.apply(at100ns, ratio, budget.fgCost100ns(at100ns));
                    return Capture2xAllowance{ratio.has_value(), learned};
                });
            expect(decision.bounded && decision.windowActive, "bounded 2x stays active across in-band jitter");
            budgetInterval100ns = decision.budgetInterval100ns;
            extraPhase100ns = decision.extraPhase100ns;
            plan.originalNs = boundedCapture2xTargetNs(
                timing.anchorNs, arrivalNs, effectivePeriod, decision.extraPhase100ns);
            if (arm == Capture2xArm::ObsBounded) {
                plan.originalNs = boundedCapture2xTargetNs((std::min)(timing.anchorNs, arrivalNs), arrivalNs,
                    effectivePeriod, (std::min)(input.fallbackLead100ns, decision.extraPhase100ns));
                plan.originalNs = capture2xObsTarget(scheduled, lastOriginal, effectivePeriod, plan.originalNs);
            }
            timing = liveClock.set_phase(plan.originalNs - timing.anchorNs);
        }

        if (phaseHysteresis.off()) ++m.hysteresisOffPairs;
        if (budgetInterval100ns > capturePeriod100ns) ++m.budgetInflationPairs;
        if (!budget.sustainableForInterval({at100ns, budgetInterval100ns, sc.presentMs})) ++m.spuriousStepDowns;

        if (!queue.empty()) {
            const uint64_t beforeFollow = plan.originalNs;
            plan.follow_queued(queue.back(), false);
            if (plan.originalNs != beforeFollow) ++m.followQueuedTriggers;
        }

        // Check midpoint synthetic slot readiness against cutoff + live-anchor slack.
        const uint64_t cutoff1 = (std::min)(plan.target(2), plan.synthetic_cutoff(1) + timing.deadline_extra_ns());
        if (arrivalNs + totalCostNs > cutoff1) ++m.expiredSubframes;

        if (queue.size() >= presentation_depth) ++m.admissionStalls;
        if (arm == Capture2xArm::ObsBounded || arm == Capture2xArm::ObsBefore) {
            if (arm == Capture2xArm::ObsBounded)
                expect(plan.originalNs <= scheduled, "2x added latency to existing OBS plan");
            extraPhase100ns = to_100ns(plan.originalNs) - at100ns;
        }
        lastOriginal = plan.originalNs;
        queue.push_back(plan.originalNs);
        m.peakQueueDepth = (std::max)(m.peakQueueDepth, queue.size());

        (void)liveClock.resolve_fg(true);

        if (i >= 24) {
            if (havePrevExtra) {
                const double stepMs = std::abs(static_cast<double>(extraPhase100ns - prevExtra100ns)) / 10'000.0;
                m.maxPhaseStepMs = (std::max)(m.maxPhaseStepMs, stepMs);
            }
            prevExtra100ns = extraPhase100ns;
            havePrevExtra = true;
            const double latAnchorMs = plan.originalNs >= timing.anchorNs
                ? static_cast<double>(plan.originalNs - timing.anchorNs) / 1e6
                : 0.0;
            const double latArrivalMs = plan.originalNs >= arrivalNs
                ? static_cast<double>(plan.originalNs - arrivalNs) / 1e6
                : 0.0;
            m.maxLatencyAnchorMs = (std::max)(m.maxLatencyAnchorMs, latAnchorMs);
            m.maxLatencyArrivalMs = (std::max)(m.maxLatencyArrivalMs, latArrivalMs);
            latencyArrivalSumMs += latArrivalMs;
            ++measuredPairs;
        }
    }

    if (measuredPairs > 0) {
        m.meanLatencyArrivalMs = latencyArrivalSumMs / static_cast<double>(measuredPairs);
    }
    return m;
}

void test_capture_2x_jitter_bursts_quantitative_ab()
{
    std::vector<Capture2xBurstScenario> scenarios;

    // 1. 60 Hz 2x negative-first bursts (including exact Veyra 7e5565b 16.1535 / 17.1797 ms pair).
    {
        Capture2xBurstScenario s{"60hz_neg_burst", period_60hz, 1.7, 14.549, 0.0, std::vector<int64_t>(240, 0)};
        s.ptsOffsetsNs[30] = -513'100; // span 16.1535 ms -> compensating 17.1797 ms
        s.ptsOffsetsNs[90] = -1'200'000;
        s.ptsOffsetsNs[91] = -2'200'000;
        s.ptsOffsetsNs[92] = -1'000'000; // -1.2, -1.0, +1.2, +1.0 ms spans
        s.ptsOffsetsNs[150] = -1'500'000;
        s.ptsOffsetsNs[152] = -1'200'000; // alternating -1.5, +1.5, -1.2, +1.2 ms spans
        scenarios.push_back(std::move(s));
    }

    // 2. 60 Hz 2x positive-first bursts: proves no budget inflation and bounded queue depth vs uncapped A1.
    {
        Capture2xBurstScenario s{"60hz_pos_burst", period_60hz, 1.7, 14.549, 0.0, std::vector<int64_t>(240, 0)};
        s.ptsOffsetsNs[30] = 800'000;  // +0.8, -0.8 ms
        s.ptsOffsetsNs[90] = 1'800'000; // +1.8, -1.8 ms
        s.ptsOffsetsNs[150] = 1'400'000;
        s.ptsOffsetsNs[151] = 2'400'000;
        s.ptsOffsetsNs[152] = 1'000'000; // +1.4, +1.0, -1.4, -1.0 ms
        scenarios.push_back(std::move(s));
    }

    // 3. 60 Hz 2x exact vfg_presenter.cpp DirectML cost path (base=0, fg=15.80 ms, present=0.50 ms) with +/- bursts.
    {
        Capture2xBurstScenario s{"60hz_presenter_dml", period_60hz, 0.0, 15.80, 0.50, std::vector<int64_t>(240, 0)};
        s.ptsOffsetsNs[30] = -1'200'000; // -1.2, +1.2 ms
        s.ptsOffsetsNs[90] = 1'600'000;  // +1.6, -1.6 ms
        s.ptsOffsetsNs[150] = -1'400'000;
        s.ptsOffsetsNs[152] = 1'400'000; // -1.4, +1.4, +1.4, -1.4 ms
        scenarios.push_back(std::move(s));
    }

    // 4. 30 Hz native 2x capture (30 -> 60 Hz) with negative & positive +/-2.5..3.0 ms bursts.
    {
        Capture2xBurstScenario s{"30hz_mixed_burst", period_30hz, 2.5, 29.6, 0.0, std::vector<int64_t>(160, 0)};
        s.ptsOffsetsNs[30] = -2'500'000; // -2.5, +2.5 ms
        s.ptsOffsetsNs[70] = 3'000'000;  // +3.0, -3.0 ms
        s.ptsOffsetsNs[110] = -2'000'000;
        s.ptsOffsetsNs[111] = -3'500'000;
        s.ptsOffsetsNs[112] = -1'500'000; // -2.0, -1.5, +2.0, +1.5 ms
        scenarios.push_back(std::move(s));
    }

    for (const auto& sc : scenarios) {
        const auto a0 = run_capture_2x_ab(sc, Capture2xArm::LegacyRawSpan);
        const auto a1 = run_capture_2x_ab(sc, Capture2xArm::UncappedAllowance);
        const auto b = run_capture_2x_ab(sc, Capture2xArm::PlayerBounded);
        const auto before = run_capture_2x_ab(sc, Capture2xArm::ObsBefore);
        const auto after = run_capture_2x_ab(sc, Capture2xArm::ObsBounded);
        std::printf("OBS_CAPTURE_2X %s phaseStep=%.4f->%.4fms meanLatency=%.4f->%.4fms depth=%zu->%zu expired=%u->%u\n",
            sc.name, before.maxPhaseStepMs, after.maxPhaseStepMs, before.meanLatencyArrivalMs,
            after.meanLatencyArrivalMs, before.peakQueueDepth, after.peakQueueDepth,
            before.expiredSubframes, after.expiredSubframes);
        expect(after.maxPhaseStepMs <= before.maxPhaseStepMs &&
            after.meanLatencyArrivalMs <= before.meanLatencyArrivalMs && after.peakQueueDepth <= before.peakQueueDepth &&
            !after.admissionStalls && !after.followQueuedTriggers && !after.spuriousStepDowns &&
            after.expiredSubframes <= before.expiredSubframes,
            "OBS capture jitter, latency or queue regression");
        const double periodMs = static_cast<double>(sc.periodNs) / 1e6;

        std::printf(
            "AB_CAPTURE_2X scenario=%s "
            "A0[hystOff=%u stepDown=%u expired=%u maxStep=%.3fms] "
            "A1[peakDepth=%zu stalls=%u meanLat=%.3fms maxAnchor=%.3fms] "
            "B[hystOff=%u stepDown=%u expired=%u maxStep=%.3fms peakDepth=%zu stalls=%u "
            "budgetInfl=%u follow=%u meanLat=%.3fms maxAnchor=%.3fms]\n",
            sc.name,
            a0.hysteresisOffPairs, a0.spuriousStepDowns, a0.expiredSubframes, a0.maxPhaseStepMs,
            a1.peakQueueDepth, a1.admissionStalls, a1.meanLatencyArrivalMs, a1.maxLatencyAnchorMs,
            b.hysteresisOffPairs, b.spuriousStepDowns, b.expiredSubframes, b.maxPhaseStepMs,
            b.peakQueueDepth, b.admissionStalls, b.budgetInflationPairs, b.followQueuedTriggers,
            b.meanLatencyArrivalMs, b.maxLatencyAnchorMs);

        // A0/A1/B isolate the upstream player policy, not the OBS baseline.
        expect(a0.hysteresisOffPairs >= 60, "A0 raw-span trips 2s phase hysteresis hold");
        expect(a0.spuriousStepDowns >= 1, "A0 raw-span trips spurious budget step-down");
        expect(a0.expiredSubframes >= 60, "A0 raw-span causes generated subframe expiries");
        expect(a0.maxPhaseStepMs >= 5.0, "A0 raw-span suffers >=5 ms phase cliff");

        // Arm B eliminates all cliffs, step-downs, expiries, budget inflations, and queue stalls.
        expect(b.hysteresisOffPairs == 0, "B bounded 2x keeps phase learning active across bursts");
        expect(b.spuriousStepDowns == 0, "B bounded 2x avoids spurious budget step-downs");
        expect(b.expiredSubframes == 0 && b.expiredSubframes < a0.expiredSubframes,
            "B bounded 2x eliminates burst-induced subframe expiries");
        expect(b.maxPhaseStepMs < 0.6 && b.maxPhaseStepMs * 10.0 < a0.maxPhaseStepMs,
            "B bounded 2x cuts phase step magnitude by >10x");
        expect(b.budgetInflationPairs == 0, "B bounded 2x never inflates budget above negotiated period");
        expect(b.followQueuedTriggers == 0, "B bounded 2x keeps synthetic slots cleanly ordered");
        expect(b.peakQueueDepth <= presentation_depth && b.admissionStalls == 0,
            "B bounded 2x keeps presenter queue depth strictly <= presentation_depth with zero stalls");
        expect(b.maxLatencyAnchorMs <= 1.5 * periodMs + 0.01,
            "B bounded 2x keeps anchor-relative phase latency strictly <= 1.5 * period");
        expect(b.meanLatencyArrivalMs + 5.0 < a1.meanLatencyArrivalMs,
            "B bounded 2x saves >5 ms mean latency vs uncapped phase allowance A1");

        // Positive-jitter scenarios additionally prove uncapped A1 overflows presentation_depth (3 > 2).
        if (sc.ptsOffsetsNs[90] > 0 || sc.ptsOffsetsNs[70] > 0) {
            expect(a1.peakQueueDepth > presentation_depth && a1.admissionStalls > 0,
                "A1 uncapped allowance extends presenter queue past presentation_depth");
        }
    }
}
} // namespace

int main()
{
    try {
        test_session_and_priority_contract();
        test_capture_pair_budget_clock_contract();
        test_capture_2x_eligibility_and_mode_gates();
        test_capture_2x_jitter_bursts_quantitative_ab();
        std::printf("PASS vfg_presenter contract checks verified (checks=%u)\n", g_checks);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
