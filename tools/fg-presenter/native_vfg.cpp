// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg_impl.h"
#include "vfg_fence_wait.h"
#include <algorithm>
#include <cmath>

namespace nr::fg::vfg {
std::optional<uint32_t> NativeVfg::try_reserve_bank() noexcept
{
    auto& p = *impl_;
    if (p.failed) return {};
    try {
        if (!p.finish_enqueue()) return {};
        for (uint32_t i = 0; i < p.banks.size(); ++i) {
            if (p.banks[i].reserved || !p.bank_available(i)) continue;
            p.banks[i].reserved = true;
            return i;
        }
    } catch (const std::exception&) {
        p.failed = true;
    }
    return {};
}

void NativeVfg::release_reserved_bank(uint32_t index) noexcept
{
    if (index < impl_->banks.size()) impl_->banks[index].reserved = false;
}

int64_t NativeVfg::cuda_run_start_100ns() const noexcept { return impl_->runStart.load(); }
std::array<unsigned, 3> NativeVfg::last_mode_runs() const noexcept { return impl_->modeRuns; }

std::optional<FgPairTicket> NativeVfg::submit_pair(const FgPairDesc& pair, unsigned prevIndex, unsigned currIndex)
{
    auto& p = *impl_;
    const bool usePlan = pair.plan.count > 0;
    const uint32_t subCount = usePlan ? pair.plan.count : (pair.effectiveMultiplier >= 2 ? pair.effectiveMultiplier - 1 : 0);
    if (!subCount || subCount >= p.ceiling)
        check(E_INVALIDARG, "Native VFG pair multiplier");
    if (usePlan) {
        if (!p.setF32) check(E_NOTIMPL, "NvVFX_SetF32 unavailable");
        for (uint32_t i = 0; i < subCount; ++i) {
            const float t = pair.plan.timesteps[i];
            if (!(t > 0.0f && t < 1.0f) || (i && t <= pair.plan.timesteps[i-1]))
                check(E_INVALIDARG, "Native VFG fractional timestep out of range");
        }
    }
    if (p.failed || pair.discontinuity || !p.finish_enqueue()) return {};
    const auto slot = pair.reservedBank ? pair.reservedBank : try_reserve_bank();
    if (!slot || *slot >= p.banks.size() || !p.banks[*slot].reserved) return {};
    const auto bankIndex = *slot;
    auto& bank = p.banks[bankIndex];
    bank.reserved = false;
    // The bank becomes unconfirmed as soon as its draw list can be submitted.
    // Mark it before record_draw so a Signal throw cannot destroy the Impl.
    // An empty return means this attempt submitted nothing; it must not clear
    // an earlier bank's pending work.
    const bool previousPending = p.pending;
    const bool previousFailed = p.failed;
    p.pending = true;
    p.failed = true;
    const auto stageFence = p.gpu.record_draw([&](ID3D12GraphicsCommandList* cmd) {
        p.copy(cmd, bank, pair.prevTex, 0);
        p.copy(cmd, bank, pair.currTex, 1);
    });
    if (!stageFence) {
        p.pending = previousPending;
        p.failed = previousFailed;
        return {};
    }
    p.gpu.mark_inputs_read(prevIndex, currIndex, stageFence);
    check(p.gpu.drawQueue->Signal(p.stageFence.Get(), stageFence), "CUDA staging fence signal");
    if (pair.onStageQueued) pair.onStageQueued();
    const auto mult = usePlan ? 0u : pair.effectiveMultiplier;
    const auto plan = pair.plan;
    const bool mixed = is_mixed_quality(p.layout.quality) ||
        (pair.mixedForBudget && p.layout.mixed_for_budget(subCount + 1));
    const auto primary = PairLayout::primary(subCount + 1, std::span(plan.timesteps).first(plan.count));
    const auto issue = [&p, &bank, stageFence, mult, usePlan, plan, subCount, mixed, primary, cut = pair.shotCut] {
        const auto enqueueStart = clock_ns();
        {
            Impl::CtxGuard ctx(p);
            CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wait{};
            wait.params.fence.value = stageFence;
            p.cu_check(p.cuWaitExternalSemaphoresAsync(&p.stageSemaphore, &wait, 1, p.stream), "cuWaitExternalSemaphoresAsync");
            bool bound[2]{};
            p.modeRuns = {};
            for (uint32_t sub = 1; sub <= subCount; ++sub) {
                const unsigned i = mixed && (subCount == 1 || sub != primary) ? 1u : 0u;
                auto* effect = p.effects[i];
                if (!bound[i]) {
                    p.cv_check(p.setImage(effect, "SrcImage0", bank.mapped[0].image), "SetImage SrcImage0");
                    p.cv_check(p.setImage(effect, "SrcImage1", bank.mapped[1].image), "SetImage SrcImage1");
                    if (p.activeMultiplier[i] != mult) {
                        p.cv_check(p.setU32(effect, "FrameMultiplier", mult), "FrameMultiplier");
                        p.activeMultiplier[i] = mult;
                    }
                    p.cv_check(p.setU32(effect, "ShotChange", cut ? 1u : 0u), "SetU32 ShotChange");
                    bound[i] = true;
                }
                p.cv_check(p.setImage(effect, "DstImage0", bank.mapped[1 + sub].image), "SetImage DstImage0");
                if (usePlan) {
                    p.cv_check(p.setF32(effect, "Timestep", plan.timesteps[sub - 1]), "SetF32 Timestep");
                } else {
                    p.cv_check(p.setU32(effect, "FrameIndex", sub), "SetU32 FrameIndex");
                }
                p.runStart.store(static_cast<int64_t>(clock_ns() / 100));
                p.cv_check(p.runEffect(effect, 1), "NvVFX_Run");
                ++p.modeRuns[p.layout.mode(i)];
                p.cu_check(p.cuEventRecord(bank.subEvents[sub], p.stream), "cuEventRecord");
            }
        }
        const auto end = clock_ns();
        return Impl::EnqueueTimes{end - enqueueStart, end};
    };
    if (pair.deferNativeEnqueue) {
        p.notifyEnqueued = pair.onEnqueued;
        p.enqueueBank = bankIndex;
        p.enqueue = std::async(std::launch::async, issue);
    } else {
        const auto times = issue();
        if (pair.onEnqueued) pair.onEnqueued(times.workNs, times.endNs);
    }
    const auto id = ++p.nextPairId;
    const uint32_t activeMult = 1 + subCount;
    bank.activePair.emplace(FgPairTicket{id, prevIndex, currIndex, activeMult, subCount,
        static_cast<uint32_t>(bankIndex)});
    bank.retired = false;
    bank.consumeFence.Reset();
    bank.consumeValue = 0;
    p.failed = false;
    return bank.activePair;
}

bool NativeVfg::subframe_ready(const FgPairTicket& ticket, uint32_t subIndex)
{
    auto& p = *impl_;
    if (p.failed || ticket.slotParity >= p.banks.size()) return false;
    if (p.enqueueBank == ticket.slotParity && !p.finish_enqueue()) return false;
    auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || ticket != *bank.activePair || !subIndex || subIndex > ticket.lastSubmittedSub)
        return false;
    Impl::CtxGuard ctx(p);
    const auto status = p.cuEventQuery(bank.subEvents[subIndex]);
    if (status == CUDA_ERROR_NOT_READY) return false;
    p.failed = status != CUDA_SUCCESS;
    p.cu_check(status, "cuEventQuery");
    return true;
}

void NativeVfg::resolve_subframe(ID3D12GraphicsCommandList* cmd, const FgPairTicket& ticket,
    ID3D12Resource* outTex, uint32_t sub)
{
    const auto& p = *impl_;
    if (p.failed || ticket.slotParity >= p.banks.size()) check(E_INVALIDARG, "inactive Native VFG pair");
    const auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || ticket != *bank.activePair || !sub || sub > ticket.lastSubmittedSub)
        check(E_INVALIDARG, "inactive Native VFG pair");
    p.copy(cmd, bank, outTex, 1 + sub);
}

bool NativeVfg::retired_work_complete(const FgPairTicket& ticket)
{
    auto& p = *impl_;
    if (p.failed || ticket.slotParity >= p.banks.size() || !ticket.lastSubmittedSub ||
        ticket.lastSubmittedSub >= max_fractional_multiplier) return false;
    // A deferred enqueue records the CUDA events after the presenter already
    // saw the ticket; until it finishes the events still describe the prior
    // occupant of the bank.
    if (p.enqueueBank == ticket.slotParity && !p.finish_enqueue()) return false;
    const auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || ticket != *bank.activePair) return false;
    Impl::CtxGuard ctx(p);
    const auto status = p.cuEventQuery(bank.subEvents[ticket.lastSubmittedSub]);
    if (status == CUDA_ERROR_NOT_READY) return false;
    p.failed = status != CUDA_SUCCESS;
    p.cu_check(status, "cuEventQuery");
    return true;
}

void NativeVfg::retire_pair(const FgPairTicket& ticket, ID3D12Fence* consumeFence, uint64_t consumeValue) noexcept
{
    auto& p = *impl_;
    if (ticket.slotParity >= p.banks.size()) return;
    auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || *bank.activePair != ticket) return;
    bank.consumeFence = consumeFence;
    bank.consumeValue = consumeValue;
    bank.retired = true;
}

void NativeVfg::synchronize()
{
    auto& p = *impl_;
    if (!p.finish_enqueue(true, std::chrono::seconds{5})) {
        p.failed = true;
        check(E_FAIL, "Native VFG enqueue drain timeout");
    }
    Impl::CtxGuard ctx(p);
    CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS signal{};
    signal.params.fence.value = ++p.completionValue;
    p.cu_check(p.cuSignalExternalSemaphoresAsync(&p.completionSemaphore, &signal, 1, p.stream),
        "cuSignalExternalSemaphoresAsync");
    check(p.completionFence->SetEventOnCompletion(p.completionValue, p.completionEvent.h), "CUDA completion arm");
    if (wait_for_fence_event({p.gpu.d3d_device(), p.completionFence.Get(), p.completionEvent.h,
        p.completionValue, 5000}) != WAIT_OBJECT_0) check(E_FAIL, "CUDA stream drain");
    p.pending = false;
}

unsigned NativeVfg::version_tag() const noexcept
{
    return impl_->version;
}

bool NativeVfg::faulted() const noexcept
{
    return impl_->failed;
}
} // namespace nr::fg::vfg
