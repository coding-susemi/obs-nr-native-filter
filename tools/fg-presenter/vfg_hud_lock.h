// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_vfg_session.h"
#include "vfg_content.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <memory>
#include <initializer_list>

namespace nr::fg::vfg {
namespace guards {
using Microsoft::WRL::ComPtr;
using Pipeline = ComPtr<ID3D12PipelineState>;
using Command = ID3D12GraphicsCommandList*;
struct Texture {
    ComPtr<ID3D12Resource> resource;
    D3D12_GPU_DESCRIPTOR_HANDLE srv{}, uav{};
    ID3D12Resource* get() const { return resource.Get(); }
};
struct Size { UINT w, h; };
struct Pass {
    const Pipeline& shader;
    Size groups;
    std::array<UINT, 20> constants;
    std::initializer_list<const Texture*> reads, writes;
    UINT groupZ = 1;
};
// One immutable descriptor pair per texture, never re-staged on bank rotation.
class Context {
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12DescriptorHeap> heap_, staging_;
    UINT next_{};
public:
    const Size size;
    const DXGI_FORMAT format;
    const UINT mode;
    Context(ID3D12Device*, D3D12_RESOURCE_DESC);
    Texture views(ID3D12Resource*);
    Texture make(Size, DXGI_FORMAT);
    Pipeline pipeline(D3D12_SHADER_BYTECODE) const;
    void run(Command, const Pass&) const;
    static void copy(Command, ID3D12Resource* dst, ID3D12Resource* src);
};
struct Pair {
    Texture raw[2], fgInput[2], hudMask[2], hudState, vfgLayout, hudDynamic, subMask[2], output;
    ComPtr<ID3D12Fence> fence;
    UINT64 retirement{};
    UINT64 serial{};
    bool hudPrepared{};
};
}
class VfgSubtitleHold;
class VfgHudLock final {
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;
public:
    static constexpr unsigned max_banks = 8;
    struct Ticket { unsigned bank; UINT64 serial; };
    struct Admission {
        unsigned bank;
        ID3D12Resource *older, *newer;
        bool reset; // Common scene/history break, not a live HUD toggle.
        bool hud = true;
        bool hudReset{};
    };
    // VFG modes keep model inputs intact (no pre-FG HUD inpaint) and stabilize
    // fixed HUD strokes, closed panels, and escaped rim samples on generated frames.
    enum class StaticMode { Inpaint, VfgPair, VfgHigh2x };
    struct Options {
        bool hud, subtitles;
        bool dynamicHud = true;
        StaticMode mode = StaticMode::Inpaint;
    };
    VfgHudLock(ID3D12Device*, D3D12_RESOURCE_DESC, Options);
    ~VfgHudLock();
    // Record on one ordered queue, COMMON in/out. Reserve before prepare;
    // retire after the last display submission. Keep this owner alive until drain.
    Ticket prepare(guards::Command, Admission);
    ID3D12Resource* input(Ticket, unsigned endpoint) const;
    ID3D12Resource* vfg_layout(Ticket) const;
    bool keeps_inputs_intact() const noexcept { return vfgMode_; }
    struct Generated {
        ID3D12Resource* texture;
        float phase;
        bool newerHud = false;
        bool hud = true;
    };
    ID3D12Resource* compose(guards::Command, Ticket, Generated);
    void retire(Ticket, ID3D12Fence*, UINT64 displayValue);

    // Existing display-only Gpu contract; never used by the pre-FG path.
    VfgHudLock(ID3D12Device*, const std::array<Resource, content_input_count>& inputs,
        const std::array<Resource, 2 * (max_multiplier - 1)>& generated);
    void update(ID3D12GraphicsCommandList*, unsigned current, unsigned previous, bool reset);
    // generated indexes the 2-deep bank: slotParity * (max_multiplier - 1) + subframe.
    void compose(ID3D12GraphicsCommandList*, unsigned generated, unsigned held);
    ID3D12Resource* state() const noexcept { return state_.get(); }
    ID3D12Resource* output() const noexcept { return scratch_.get(); }
private:
    guards::Context ctx_;
    guards::Pipeline update_, compose_, mask_, inpaint_, dynamic_, fill_;
    guards::Texture state_, scratch_, core_, history_, layout_, rails_, dummyMask_;
    std::array<guards::Texture, content_input_count> inputs_;
    std::array<guards::Texture, 2 * (max_multiplier - 1)> generated_;
    std::unique_ptr<VfgSubtitleHold> subtitles_;
    std::array<guards::Pair, max_banks> pairs_;
    UINT64 serial_{};
    UINT cell_{};
    guards::Size cells_{};
    bool dynamicHud_{};
    bool vfgMode_{};
    bool panelMotion_{};
    const guards::Pair& active(Ticket) const;
    void protect(guards::Command, guards::Pair&, bool reset, bool runStatic);
    void validate(ID3D12Resource*) const;
};
}
