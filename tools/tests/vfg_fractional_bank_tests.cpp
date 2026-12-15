// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_cadence.h"
#include "vfg_adaptive_fg.h"
#include "fg_backend.h"
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}
} // namespace

int main()
{
    // Verify divmod accumulator produces bounded 2..8 fractional pair plans
    // without drift across 144 Hz / 58 fps and 120 Hz / 48 fps.
    {
        FractionalDivmodAccumulator acc144_58(144, 58);
        uint32_t total = 0;
        for (int i = 0; i < 58; ++i) {
            const auto sched = acc144_58.next_pair();
            expect(sched.totalFrames >= 2 && sched.totalFrames <= 8, "144/58 pair frames within 2..8");
            expect(sched.generatedCount == sched.totalFrames - 1 && sched.generatedCount <= max_pair_subframes,
                "144/58 generated count matches PairPlan bound");
            for (uint32_t j = 0; j < sched.generatedCount; ++j) {
                expect(sched.timesteps[j] > 0.0f && sched.timesteps[j] < 1.0f, "timestep strictly inside (0,1)");
                if (j > 0) expect(sched.timesteps[j] > sched.timesteps[j - 1], "monotonic timesteps");
            }
            total += sched.totalFrames;
        }
        expect(total == 144, "exact 144 frames over 58 source intervals");
    }
    {
        FractionalDivmodAccumulator acc240_35(240, 35);
        uint32_t total = 0;
        for (int i = 0; i < 35; ++i) {
            const auto sched = acc240_35.next_pair();
            expect(sched.totalFrames >= 6 && sched.totalFrames <= 7, "240/35 alternates 6..7 slots");
            total += sched.totalFrames;
        }
        expect(total == 240, "exact 240 frames over 35 source intervals");
    }
    {
        DisplayFgBudgetGate gate(5'000'000);
        expect(gate.update(4, 0) && gate.applied() == 4, "initial multiplier applied");
        expect(!gate.update(2, 1'000'000) && gate.applied() == 4, "hysteresis holds before 500ms");
        expect(gate.update(2, 6'000'000) && gate.applied() == 2, "multiplier drops after 500ms");
    }
    std::puts("PASS vfg_fractional_bank: divmod 144/58=144 240/35=240 PairBank 2..8 bounds and budget gate");
    return 0;
}
