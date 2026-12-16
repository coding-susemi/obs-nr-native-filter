// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 FenceEventWait.h; port modified 2026-12-16.
// Copyright (C) 2026 DosukaSOL and the Veyra contributors.
#pragma once

#include <d3d12.h>
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace nr::fg::vfg {

inline constexpr DWORD kFenceWaitSliceMs = 25;

struct FenceWaitRequest {
    ID3D12Device* device = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    UINT64 target = 0;
    DWORD timeoutMs = 0;
};

// Event-driven D3D12 fence wait using <= 25 ms slices, GetCompletedValue()
// verification against target, UINT64_MAX device-loss detection, and
// GetDeviceRemovedReason() checks on slice timeouts.
[[nodiscard]] inline DWORD wait_for_fence_event(const FenceWaitRequest& req) noexcept
{
    if (!req.device || !req.fence || !req.event) return WAIT_FAILED;

    using namespace std::chrono;
    const bool infinite = req.timeoutMs == INFINITE;
    const auto deadline = infinite ? (steady_clock::time_point::max)()
                                   : steady_clock::now() + milliseconds(req.timeoutMs);
    for (;;) {
        // An auto-reset event can remain signaled from an earlier registration
        // on this timeline. Only the completed fence value authorizes reuse.
        const UINT64 completed = req.fence->GetCompletedValue();
        if (completed == UINT64_MAX) return WAIT_FAILED;
        if (completed >= req.target) return WAIT_OBJECT_0;

        DWORD slice = kFenceWaitSliceMs;
        if (!infinite) {
            const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
            if (remaining <= milliseconds::zero()) {
                return FAILED(req.device->GetDeviceRemovedReason()) ? WAIT_FAILED : WAIT_TIMEOUT;
            }
            slice = static_cast<DWORD>(
                (std::min)(remaining, milliseconds(kFenceWaitSliceMs)).count());
        }

        const DWORD wait = WaitForSingleObject(req.event, slice);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_TIMEOUT) return wait;
        if (wait == WAIT_TIMEOUT && FAILED(req.device->GetDeviceRemovedReason()))
            return WAIT_FAILED;
    }
}

} // namespace nr::fg::vfg
