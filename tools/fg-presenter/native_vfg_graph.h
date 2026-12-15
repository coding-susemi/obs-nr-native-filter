// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include <array>
#include <cstdint>
#include <functional>

namespace nr::fg::vfg {

struct CudaGraphStats {
    uint64_t replays{};
    uint64_t captures{};
    uint64_t fallbacks{};
    bool active{};
};

class CudaGraphRunner final {
    std::array<std::array<bool, max_pair_subframes>, batch_capacity> captured_{};
    CudaGraphStats stats_{};
    bool disabledOnFailure_{};
public:
    void reset() noexcept;
    [[nodiscard]] bool execute(IRifeGraphHook* hook, size_t bank, uint32_t subIndex, float timestep,
        void* stream, const std::function<bool()>& nonCapturedFallback);
    [[nodiscard]] const CudaGraphStats& stats() const noexcept { return stats_; }
};

} // namespace nr::fg::vfg
