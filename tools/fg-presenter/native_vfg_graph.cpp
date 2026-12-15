// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg_graph.h"

namespace nr::fg::vfg {

void CudaGraphRunner::reset() noexcept
{
    captured_ = {};
    stats_ = {};
    disabledOnFailure_ = false;
}

bool CudaGraphRunner::execute(IRifeGraphHook* hook, size_t bank, uint32_t subIndex, float timestep,
    void* stream, const std::function<bool()>& nonCapturedFallback)
{
    if (hook && !disabledOnFailure_ && bank < batch_capacity && subIndex < max_pair_subframes &&
        hook->supports_cuda_graph()) {
        stats_.active = true;
        if (!captured_[bank][subIndex]) {
            if (hook->capture_pair_graph(bank, subIndex, timestep, stream)) {
                captured_[bank][subIndex] = true;
                ++stats_.captures;
            } else {
                ++stats_.fallbacks;
                disabledOnFailure_ = true;
                stats_.active = false;
                return nonCapturedFallback ? nonCapturedFallback() : false;
            }
        }
        if (hook->replay_pair_graph(bank, subIndex, timestep, stream)) {
            ++stats_.replays;
            return true;
        }
        ++stats_.fallbacks;
        captured_[bank][subIndex] = false;
        disabledOnFailure_ = true;
        stats_.active = false;
    }
    return nonCapturedFallback ? nonCapturedFallback() : false;
}

} // namespace nr::fg::vfg
