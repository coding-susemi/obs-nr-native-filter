// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_gpu.h"
#include "SubtitleHoldRule.h"

namespace nr::fg::vfg {
void Gpu::configure_guards(const Session& session, bool dml)
{
    dml_ = dml;
    rife_ = session.backend == Backend::RifeTrt;
    subtitles_ = session.subtitleHold && overlay::subtitleZoneFor(session.width, session.height).w;
    dynamicHud_ = session.dynamicHud != 0;
    border_ = session.borderGuard != 0 && session.backend != Backend::XeFg;
    flicker_ = session.fgAntiFlicker != 0;
    // Veyra 2.2.6: VFG backends keep model inputs intact (no pre-FG HUD inpaint)
    // and stabilize fixed HUD strokes, closed rectangular panels, and escaped rim
    // samples on generated frames. High VFG / DML at 2x also enables separate
    // closed-minimap interior interpolation.
    const LONG dlssgState = session.dlssgState;
    const bool dlssgVfgFallback = session.backend == Backend::DlssG &&
        (dml || dlssgState == static_cast<LONG>(DlssgState::FallbackCuda) ||
         dlssgState == static_cast<LONG>(DlssgState::FallbackDml));
    const bool vfgPair = session.backend == Backend::NativeVfg || dlssgVfgFallback;
    if (vfgPair) {
        const bool high = decode_quality(session.quality) == Quality::High || dml;
        hudMode_ = (high && session.multiplier == 2u)
            ? VfgHudLock::StaticMode::VfgHigh2x
            : VfgHudLock::StaticMode::VfgPair;
    } else {
        hudMode_ = VfgHudLock::StaticMode::Inpaint;
    }
}

bool Gpu::prepare_pair(FgPairDesc& pair, Endpoints endpoints)
{
    if (!pair.reservedBank || *pair.reservedBank >= guards_.size()) return false;
    auto& bank = guards_[*pair.reservedBank];
    // A backend can reject after pre-processing was submitted. That draw still
    // owns the bank until its own queue point completes.
    const auto completed = done_->GetCompletedValue();
    if (bank.active || completed == UINT64_MAX || completed < bank.preparation) return false;
    const auto [prev, curr, hudReset, hud, resetHistory] = endpoints;
    const bool protect = hud || dynamicHud_ || subtitles_ || border_ || flicker_;
    if (!protect) {
        pair.prevTex = working(prev);
        pair.currTex = working(curr);
        input[prev] = pair.prevTex;
        input[curr] = pair.currTex;
        if (!hdr_ || (hdr_->encoded[prev] && hdr_->encoded[curr])) return true;
    }
    if (protect && !protection_) {
        protection_ = std::make_unique<VfgHudLock>(device_.Get(), working(0)->GetDesc(),
            VfgHudLock::Options{true, subtitles_, dynamicHud_, hudMode_});
    }
    const auto fence = record_draw([&](auto* cmd) {
        if (hdr_) {
            hdr_->scRgbToPq2020(cmd, prev);
            hdr_->scRgbToPq2020(cmd, curr);
        }
        if (!protect) return;
        bank.ticket = protection_->prepare(cmd, {*pair.reservedBank, working(prev),
            working(curr), resetHistory || pair.discontinuity || pair.shotCut, hud, hudReset});
        // These are endpoint aliases, not another rolling pair of writable
        // textures. The bank retains ownership across subsequent admissions.
        input[prev] = protection_->input(bank.ticket, 0);
        input[curr] = protection_->input(bank.ticket, 1);
        pair.prevTex = input[prev].Get();
        pair.currTex = input[curr].Get();
        prepare_post(cmd, bank, pair);
    });
    if (!fence) return false;
    mark_inputs_read(prev, curr, fence);
    bank.preparation = fence;
    bank.steps = pair.plan;
    bank.multiplier = pair.effectiveMultiplier;
    bank.active = protect;
    return true;
}

void Gpu::prepare_post(guards::Command cmd, GuardBank& bank, const FgPairDesc& pair)
{
    using Border = VfgBorderGuard;
    using Flicker = VfgAntiFlicker;
    const auto d = pair.currTex->GetDesc();
    const auto w = static_cast<UINT>(d.Width);
    const auto mode = d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1u :
        d.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? 2u : 0u;
    const std::array real{pair.prevTex, pair.currTex};
    const std::array generated{syntheticTex.front().Get()};
    if (border_) {
        const auto backend = dml_ ? Border::Backend::DmlVfg :
            rife_ ? Border::Backend::Rife : Border::Backend::CudaVfg;
        const auto route = Border::decide_flow(backend, pair.flow, false);
        bank.border.reset_history();
        if (route != Border::FlowDecision::Bypass && !pair.shotCut && !pair.discontinuity &&
            !pair.flow.shotCut && !pair.flow.reset) {
            const bool local = route == Border::FlowDecision::UseFastFlow;
            const bool init = !bank.border.ready() || bank.border.uses_own_fast_flow() != local;
            if (init) {
                // The history shader samples the full guide in work coordinates.
                // Keep the per-bank history bounded even for a 4K input.
                const Border::Config config{d.Format, w, d.Height, (std::min)(640u, pair.flow.guideWidth),
                    (std::min)(360u, pair.flow.guideHeight), static_cast<Border::OutputMode>(mode), 1, backend, local};
                bank.border.initialize(device_.Get(), config);
            }
            // prepare() established retirement of this bank. The NR motion
            // slot rotates independently, so rebind it before recording reads.
            if (bank.border.active() && (init || !local) &&
                !bank.border.bind_resources(device_.Get(), {local ? nullptr : pair.flow.motion, nullptr, real, generated}))
                check(E_FAIL, "border guard binding");
            if (local) {
                bank.border.record_fast_flow(cmd, {0, false, true, pair.flow});
                bank.border.record_fast_flow(cmd, {1, false, false, pair.flow});
            } else {
                bank.border.record_flow(cmd, {1, true, false, pair.flow});
            }
        }
    }
    if (flicker_) {
        if (!bank.flicker.ready()) {
            const auto backend = dml_ ? Flicker::Backend::DmlVfg :
                rife_ ? Flicker::Backend::Rife : Flicker::Backend::CudaVfg;
            const Flicker::Config config{d.Format, w, d.Height, static_cast<Flicker::OutputMode>(mode), 1, backend};
            if (bank.flicker.initialize(device_.Get(), config) &&
                !bank.flicker.bind_resources(device_.Get(), {real, generated}))
                check(E_FAIL, "anti-flicker binding");
        }
        bank.flicker.record_real(cmd, 0, true);
        bank.flicker.record_real(cmd, 1, false);
    }
}

void Gpu::retire_guards(unsigned index, FgFencePoint display)
{
    auto& bank = guards_.at(index);
    if (!bank.active) return;
    if (!display.fence) display = {done_.Get(), bank.preparation};
    protection_->retire(bank.ticket, display.fence, display.value);
    bank.active = false;
}
} // namespace nr::fg::vfg
