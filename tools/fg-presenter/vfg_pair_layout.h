// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_vfg_session.h"
#include <array>
#include <cmath>
#include <span>

namespace nr::fg::vfg {
struct PairLayout {
    Quality quality;
    bool budgetMix;
    constexpr unsigned effect_count() const noexcept
    {
        return is_mixed_quality(quality) || (quality == Quality::High && budgetMix) ? 2u : 1u;
    }
    constexpr unsigned mode(unsigned index) const noexcept
    {
        if (!index) return static_cast<unsigned>(primary_single_quality(quality));
        return quality == Quality::MixedHighLow || quality == Quality::MixedMedLow ? 0u : 1u;
    }
    constexpr bool mixed_for_budget(unsigned multiplier) const noexcept
    {
        return quality == Quality::High && budgetMix && multiplier >= 2;
    }
    // Mixed tiers keep the nearest-to-midpoint image on the primary model.
    // Break ties toward the later image, including fractional schedules.
    static unsigned primary(unsigned multiplier, std::span<const float> steps) noexcept
    {
        unsigned best = (multiplier + 1) / 2;
        for (unsigned i = 0; i < steps.size(); ++i)
            if (!i || std::abs(steps[i] - .5f) <= std::abs(steps[best - 1] - .5f) + 1e-7f) best = i + 1;
        return best;
    }
};
inline constexpr uint32_t pair_ceiling(const Session& session) noexcept
{
    return session.backend == Backend::NativeVfg && session.fgSmooth && session.multiplier == 2
        ? 3u : session.multiplier;
}
} // namespace nr::fg::vfg
