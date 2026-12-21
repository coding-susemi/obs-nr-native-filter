// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.6 HudLock.cpp (GPL-3.0-or-later).
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors.
#include "vfg_subtitle_hold.h"
#include "vfg_hud_lock_update_shader.h"
#include "vfg_hud_lock_compose_shader.h"
#include "HudLockUpdate.h"
#include "HudLockCompose.h"
#include "HudLockMask.h"
#include "HudLockInpaint.h"
#include "HudLockDynamic.h"
#include "HudLockFill.h"
#include "HudLockVfgLayout.h"
#include "HudLockVfgCompose.h"
#include <algorithm>
#include <bit>
#include <stdexcept>

namespace nr::fg::vfg {
using namespace guards;
namespace {
Size groups(Size s, UINT tile = 16) { return {(s.w + tile - 1) / tile, (s.h + tile - 1) / tile}; }
constexpr auto counts = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr auto maskFormat = DXGI_FORMAT_R8_UNORM;
constexpr auto layoutFormat = DXGI_FORMAT_R32_UINT;
constexpr UINT kPanelColumns = 20u;
constexpr UINT kPanelRows = 12u;
constexpr UINT kPanelHeader = 6u;
}

VfgHudLock::~VfgHudLock() = default;
VfgHudLock::VfgHudLock(ID3D12Device* device, const std::array<Resource, content_input_count>& inputs,
    const std::array<Resource, 2 * (max_multiplier - 1)>& generated) : ctx_(device, inputs[0]->GetDesc())
{
    update_ = ctx_.pipeline({vfg_hud_lock_update_shader, sizeof vfg_hud_lock_update_shader});
    compose_ = ctx_.pipeline({vfg_hud_lock_compose_shader, sizeof vfg_hud_lock_compose_shader});
    state_ = ctx_.make(ctx_.size, counts);
    scratch_ = ctx_.make(ctx_.size, ctx_.format);
    for (unsigned i = 0; i < inputs.size(); ++i) inputs_[i] = ctx_.views(inputs[i].Get());
    for (unsigned i = 0; i < generated.size(); ++i)
        if (generated[i]) generated_[i] = ctx_.views(generated[i].Get());
}

void VfgHudLock::update(Command cmd, unsigned current, unsigned previous, bool reset)
{
    const auto [w,h] = ctx_.size;
    ctx_.run(cmd, {update_, groups(ctx_.size), {w,h,reset,ctx_.mode,1},
        {&inputs_.at(current), &inputs_.at(previous)}, {&state_}});
}

void VfgHudLock::compose(Command cmd, unsigned generated, unsigned held)
{
    const auto [w,h] = ctx_.size;
    ctx_.run(cmd, {compose_, groups(ctx_.size), {w,h,ctx_.mode,1},
        {&generated_.at(generated), &inputs_.at(held), &state_, &state_}, {&scratch_}});
}

VfgHudLock::VfgHudLock(ID3D12Device* device, D3D12_RESOURCE_DESC desc, Options options) : ctx_(device, desc),
    dynamicHud_(options.dynamicHud),
    vfgMode_(options.hud && (options.mode == StaticMode::VfgPair || options.mode == StaticMode::VfgHigh2x)),
    panelMotion_(options.hud && options.mode == StaticMode::VfgHigh2x)
{
    if (options.subtitles) subtitles_ = std::make_unique<VfgSubtitleHold>(ctx_);
    if (!options.hud && !options.dynamicHud) return;
    update_ = ctx_.pipeline({HudLockUpdate, sizeof HudLockUpdate});
    compose_ = ctx_.pipeline(vfgMode_
        ? D3D12_SHADER_BYTECODE{HudLockVfgCompose, sizeof HudLockVfgCompose}
        : D3D12_SHADER_BYTECODE{HudLockCompose, sizeof HudLockCompose});
    state_ = ctx_.make(ctx_.size, counts);
    dummyMask_ = ctx_.make({1u, 1u}, maskFormat);
    if (vfgMode_) {
        const UINT entries = kPanelHeader + (panelMotion_ ? kPanelColumns * kPanelRows : 0u);
        layout_ = ctx_.make({4u, entries}, layoutFormat);
        mask_ = ctx_.pipeline({HudLockVfgLayout, sizeof HudLockVfgLayout});
    } else if (options.hud) {
        mask_ = ctx_.pipeline({HudLockMask, sizeof HudLockMask});
        inpaint_ = ctx_.pipeline({HudLockInpaint, sizeof HudLockInpaint});
        history_ = ctx_.make(ctx_.size, maskFormat);
        core_ = ctx_.make(ctx_.size, maskFormat);
    }
    if (options.dynamicHud) {
        dynamic_ = ctx_.pipeline({HudLockDynamic, sizeof HudLockDynamic});
        fill_ = ctx_.pipeline({HudLockFill, sizeof HudLockFill});
        cell_ = std::clamp((ctx_.size.h + 269u) / 270u, 2u, 8u);
        cells_ = groups(ctx_.size, cell_);
        rails_ = ctx_.make(cells_, maskFormat);
    }
}

void VfgHudLock::validate(ID3D12Resource* image) const
{
    if (!image) throw std::invalid_argument("null guard frame");
    const auto d = image->GetDesc();
    if (d.Width != ctx_.size.w || d.Height != ctx_.size.h || d.Format != ctx_.format ||
        d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
        d.MipLevels != 1 || d.SampleDesc.Count != 1)
        throw std::invalid_argument("guard frame geometry/encoding mismatch");
}

VfgHudLock::Ticket VfgHudLock::prepare(Command cmd, Admission a)
{
    if (!cmd || scratch_.get()) throw std::invalid_argument("invalid pre-FG recorder");
    validate(a.older);
    validate(a.newer);
    auto& p = pairs_.at(a.bank);
    if (p.serial) {
        if (!p.fence) throw std::logic_error("guard bank still reserved");
        const auto done = p.fence->GetCompletedValue();
        if (done == UINT64_MAX || done < p.retirement) throw std::logic_error("guard bank still in flight");
        p.fence.Reset();
    }
    if (!p.output.get()) {
        for (auto& raw : p.raw) raw = ctx_.make(ctx_.size, ctx_.format);
        for (auto& fg : p.fgInput) fg = ctx_.make(ctx_.size, ctx_.format);
        if (vfgMode_) {
            const UINT entries = kPanelHeader + (panelMotion_ ? kPanelColumns * kPanelRows : 0u);
            p.hudState = ctx_.make(ctx_.size, counts);
            p.vfgLayout = ctx_.make({4u, entries}, layoutFormat);
        } else if (mask_) {
            for (auto& m : p.hudMask) m = ctx_.make(ctx_.size, maskFormat);
        }
        if (dynamicHud_) {
            p.hudDynamic = ctx_.make(cells_, maskFormat);
        }
        if (subtitles_) subtitles_->allocate(p);
        p.output = ctx_.make(ctx_.size, ctx_.format);
    }
    Context::copy(cmd, p.raw[0].get(), a.older);
    Context::copy(cmd, p.raw[1].get(), a.newer);
    for (unsigned i : {0u,1u}) Context::copy(cmd, p.fgInput[i].get(), p.raw[i].get());
    const bool resetHistory = a.reset || !serial_;
    p.hudPrepared = (mask_ != nullptr) && a.hud;
    if (p.hudPrepared || dynamicHud_) protect(cmd, p, resetHistory || a.hudReset, p.hudPrepared);
    if (subtitles_) subtitles_->prepare(cmd, p, resetHistory);
    p.serial = ++serial_;
    return {a.bank, p.serial};
}

void VfgHudLock::protect(Command cmd, Pair& p, bool reset, bool runStatic)
{
    const auto [w,h] = ctx_.size;
    const auto grid = groups(ctx_.size);
    const auto mode = ctx_.mode;
    const UINT resetFlag = reset ? 1u : 0u;
    const UINT allowDyn = dynamicHud_ ? 1u : 0u;
    const UINT allowReticle = vfgMode_ ? 0u : 1u;
    auto& a = p.raw[0];
    auto& b = p.raw[1];
    ctx_.run(cmd, {update_, grid, {w, h, resetFlag, mode, allowDyn, allowReticle}, {&b, &a}, {&state_}});
    if (vfgMode_) {
        const UINT header = panelMotion_ ? kPanelHeader : 0u;
        const UINT layoutReset = (reset || !runStatic) ? 1u : 0u;
        ctx_.run(cmd, {mask_, {4u, 1u}, {w, h, layoutReset, mode, allowDyn, 0u, 0u, header}, {&b, &a}, {&layout_}});
        if (panelMotion_ && !layoutReset)
            ctx_.run(cmd, {mask_, {4u, kPanelColumns},
                {w, h, 0u, mode, allowDyn, kPanelColumns, kPanelRows, kPanelHeader},
                {&b, &a}, {&layout_}, kPanelRows});
        Context::copy(cmd, p.hudState.get(), state_.get());
        Context::copy(cmd, p.vfgLayout.get(), layout_.get());
    } else if (runStatic) {
        ctx_.run(cmd, {mask_, grid, {w, h, 0u, mode, resetFlag, 1u, allowReticle, allowDyn}, {&state_, &history_}, {&core_}});
        ctx_.run(cmd, {mask_, grid, {w, h, 1u, mode, resetFlag, 1u, allowReticle, allowDyn}, {&state_, &core_}, {&p.hudMask[1]}});
        Context::copy(cmd, p.hudMask[0].get(), reset ? p.hudMask[1].get() : history_.get());
        Context::copy(cmd, history_.get(), p.hudMask[1].get());
        if (!reset)
            for (unsigned i : {0u,1u})
                ctx_.run(cmd, {inpaint_, grid, {w, h, h >= 1800u ? 40u : 20u},
                    {&p.raw[i], &p.hudMask[i]}, {&p.fgInput[i]}});
    }
    if (dynamicHud_) {
        const auto [x,y] = cells_;
        ctx_.run(cmd, {dynamic_, groups(cells_, 8u), {w, h, resetFlag, mode, cell_, x, y}, {&b, &state_, &a}, {&rails_}});
        ctx_.run(cmd, {fill_, groups(cells_, 8u), {x, y, resetFlag}, {&rails_}, {&p.hudDynamic}});
    }
}

const Pair& VfgHudLock::active(Ticket ticket) const
{
    const auto& p = pairs_.at(ticket.bank);
    if (!ticket.serial || ticket.serial != p.serial || p.fence) throw std::logic_error("stale guard ticket");
    return p;
}

ID3D12Resource* VfgHudLock::input(Ticket ticket, unsigned endpoint) const
{
    if (endpoint > 1) throw std::out_of_range("guard endpoint");
    return active(ticket).fgInput[endpoint].get();
}

ID3D12Resource* VfgHudLock::vfg_layout(Ticket ticket) const
{
    const auto& p = active(ticket);
    return (panelMotion_ && p.hudPrepared) ? p.vfgLayout.get() : nullptr;
}

ID3D12Resource* VfgHudLock::compose(Command cmd, Ticket ticket, Generated frame)
{
    const auto& p = active(ticket);
    if (!cmd || !(frame.phase >= 0 && frame.phase <= 1)) throw std::invalid_argument("invalid guard compose");
    validate(frame.texture);
    Context::copy(cmd, p.output.get(), frame.texture);
    const auto [w,h] = ctx_.size;
    const bool runStatic = mask_ && frame.hud && p.hudPrepared;
    if (runStatic || dynamicHud_) {
        const UINT dynCell = dynamicHud_ ? cell_ : 0u;
        const UINT useNewer = (dynamicHud_ && frame.newerHud) ? 1u : 0u;
        const auto* dyn = dynamicHud_ ? &p.hudDynamic : &dummyMask_;
        if (vfgMode_) {
            constexpr UINT grid = kPanelColumns | (kPanelRows << 8u) | (kPanelHeader << 16u);
            const UINT panelGrid = (runStatic && panelMotion_) ? grid : 0u;
            const UINT flags = runStatic ? 0u : 2u;
            ctx_.run(cmd, {compose_, groups(ctx_.size),
                {w, h, ctx_.mode, panelGrid, dynCell, useNewer, flags, std::bit_cast<UINT>(frame.phase)},
                {&p.raw[0], &p.raw[1], &p.hudState, &p.vfgLayout, dyn},
                {&p.output}});
        } else {
            const auto* m0 = runStatic ? &p.hudMask[0] : &dummyMask_;
            const auto* m1 = runStatic ? &p.hudMask[1] : &dummyMask_;
            ctx_.run(cmd, {compose_, groups(ctx_.size),
                {w, h, ctx_.mode, runStatic ? 1u : 0u, dynCell, useNewer, 5u, std::bit_cast<UINT>(frame.phase)},
                {&p.raw[0], &p.raw[1], m0, m1, &p.fgInput[0], &p.fgInput[1], dyn},
                {&p.output}});
        }
    }
    if (subtitles_) subtitles_->compose(cmd, p, frame.phase);
    return p.output.get();
}

void VfgHudLock::retire(Ticket ticket, ID3D12Fence* fence, UINT64 value)
{
    active(ticket);
    if (!fence || !value || value == UINT64_MAX) throw std::invalid_argument("invalid display fence");
    auto& p = pairs_[ticket.bank];
    p.fence = fence;
    p.retirement = value;
}
}
