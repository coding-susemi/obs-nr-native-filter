// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

namespace nr::fg::vfg {
// HAGS: avoid inserting a graphics packet in the middle of a CUDA timeslice.
struct CudaSliceGuard {
    static constexpr int64_t lo100ns = 11'000, hi100ns = 23'000;
    static constexpr int64_t holdUntil(int64_t start, int64_t now) noexcept
    {
        if (start <= 0 || now < start) return 0;
        const auto elapsed = now - start;
        return elapsed >= lo100ns && elapsed < hi100ns ? start + hi100ns : 0;
    }
};
} // namespace nr::fg::vfg
