// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.5 SubtitleHold.cpp (GPL-3.0-or-later).
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors.
#include "vfg_subtitle_hold.h"
#include "PushOverlay.h"
#include "PushOverlayFill.h"
#include "PushOverlayCompose.h"
#include <bit>
#include <stdexcept>
#include <system_error>

namespace nr::fg::vfg {
namespace guards {
namespace {
void checked(HRESULT hr)
{
    if (FAILED(hr)) throw std::system_error(hr, std::system_category(), "guard D3D12");
}
UINT encoding(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return 0;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 1;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 2;
    default: throw std::invalid_argument("unsupported guard format");
    }
}
constexpr auto heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
constexpr UINT capacity = 256;
constexpr UINT srvCount = 7;
constexpr UINT tables = srvCount + 2;
struct Barriers {
    D3D12_RESOURCE_BARRIER items[tables]{};
    UINT count{};
    void add(ID3D12Resource* r, D3D12_RESOURCE_STATES state)
    {
        for (UINT i = 0; i < count; ++i) if (items[i].Transition.pResource == r) return;
        items[count++].Transition = {r,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,state};
    }
    void restore(Command cmd)
    {
        for (UINT i = 0; i < count; ++i) std::swap(items[i].Transition.StateBefore, items[i].Transition.StateAfter);
        cmd->ResourceBarrier(count, items);
    }
};
}
Context::Context(ID3D12Device* device, D3D12_RESOURCE_DESC desc) :
    device_(device), size{static_cast<UINT>(desc.Width),desc.Height}, format(desc.Format), mode(encoding(format))
{
    if (!device || !size.w || !size.h || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) throw std::invalid_argument("invalid guard size/device");
    D3D12_DESCRIPTOR_RANGE ranges[tables]{};
    D3D12_ROOT_PARAMETER params[tables+1]{};
    for (UINT i = 0; i < tables; ++i) {
        const bool srv = i < srvCount;
        ranges[i] = {srv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
            1, srv ? i : i - srvCount, 0, 0};
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1,&ranges[i]};
    }
    params[tables].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[tables].Constants = {0,0,20};
    D3D12_ROOT_SIGNATURE_DESC signature{};
    signature.NumParameters = tables+1;
    signature.pParameters = params;
    ComPtr<ID3DBlob> blob;
    checked(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr));
    checked(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root_)));
    D3D12_DESCRIPTOR_HEAP_DESC heap{heapType,capacity,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    checked(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&heap_)));
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    checked(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&staging_)));
}
Texture Context::views(ID3D12Resource* r)
{
    if (next_ + 2 > capacity) throw std::length_error("guard views exhausted");
    const auto stride = device_->GetDescriptorHandleIncrementSize(heapType);
    const auto offset = SIZE_T{next_} * stride;
    auto cpu = staging_->GetCPUDescriptorHandleForHeapStart();
    auto dst = heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heap_->GetGPUDescriptorHandleForHeapStart();
    dst.ptr += offset;
    gpu.ptr += offset;
    device_->CreateShaderResourceView(r,nullptr,cpu);
    const bool writable = (r->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (writable) device_->CreateUnorderedAccessView(r,nullptr,nullptr,{cpu.ptr + stride});
    device_->CopyDescriptorsSimple(writable ? 2u : 1u,dst,cpu,heapType);
    next_ += 2;
    return {r,gpu,{gpu.ptr + stride}};
}
Texture Context::make(Size s, DXGI_FORMAT fmt)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,s.w,s.h,1,1,fmt,{1,0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> resource;
    checked(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,
        nullptr,IID_PPV_ARGS(&resource)));
    return views(resource.Get());
}
Pipeline Context::pipeline(D3D12_SHADER_BYTECODE code) const
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root_.Get();
    desc.CS = code;
    Pipeline p;
    checked(device_->CreateComputePipelineState(&desc,IID_PPV_ARGS(&p)));
    return p;
}
void Context::run(Command cmd, const Pass& pass) const
{
    Barriers b;
    ID3D12DescriptorHeap* heaps[]{heap_.Get()};
    cmd->SetDescriptorHeaps(1,heaps);
    cmd->SetComputeRootSignature(root_.Get());
    cmd->SetPipelineState(pass.shader.Get());
    UINT i = 0;
    for (auto* t : pass.reads) {
        b.add(t->get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->SetComputeRootDescriptorTable(i++,t->srv);
    }
    // D3D12 interns identical root signatures. Switching between the PQ
    // and protection heaps can therefore retain tables from the other
    // context, even when the next pass consumes fewer inputs or outputs.
    while (i < srvCount) cmd->SetComputeRootDescriptorTable(i++,(*pass.reads.begin())->srv);
    for (auto* t : pass.writes) {
        b.add(t->get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->SetComputeRootDescriptorTable(i++,t->uav);
    }
    while (i < tables) cmd->SetComputeRootDescriptorTable(i++,(*pass.writes.begin())->uav);
    cmd->ResourceBarrier(b.count,b.items);
    cmd->SetComputeRoot32BitConstants(tables,20,pass.constants.data(),0);
    cmd->Dispatch(pass.groups.w,pass.groups.h,pass.groupZ);
    b.restore(cmd);
}
void Context::copy(Command cmd, ID3D12Resource* dst, ID3D12Resource* src)
{
    Barriers b;
    b.add(src,D3D12_RESOURCE_STATE_COPY_SOURCE);
    b.add(dst,D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->ResourceBarrier(b.count,b.items);
    cmd->CopyResource(dst,src);
    b.restore(cmd);
}
}

using namespace guards;
namespace {
constexpr auto flag = DXGI_FORMAT_R16_FLOAT;
constexpr auto countFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
}
VfgSubtitleHold::VfgSubtitleHold(Context& ctx) : ctx_(ctx),
    zone_(overlay::subtitleZoneFor(ctx.size.w,ctx.size.h)), rule_(overlay::ruleFor(ctx.size.h)),
    size_{zone_.w,zone_.h}, blocks_{size_.w/16,size_.h/16}, grid_{size_.w/8,size_.h/8}
{
    if (!size_.w || !size_.h) throw std::invalid_argument("no subtitle zone");
    track_ = ctx.pipeline({PushOverlay,sizeof PushOverlay});
    fill_ = ctx.pipeline({PushOverlayFill,sizeof PushOverlayFill});
    compose_ = ctx.pipeline({PushOverlayCompose,sizeof PushOverlayCompose});
    counts_ = ctx.make(size_,countFormat);
    for (auto& m : memory_) m = ctx.make(size_,countFormat);
    accept_ = ctx.make(size_,flag);
    crisp_ = ctx.make(size_,flag);
    moves_ = ctx.make(blocks_,countFormat);
    moving_ = ctx.make({1,1},countFormat);
    history_ = ctx.make(size_,flag);
    zoneCopy_ = ctx.make(size_,ctx.format);
}

void VfgSubtitleHold::allocate(Pair& p)
{
    for (auto& m : p.subMask) m = ctx_.make(size_,flag);
}

void VfgSubtitleHold::prepare(Command cmd, Pair& p, bool resetHistory)
{
    const auto& z = zone_;
    const auto& r = rule_;
    const auto& a = p.raw[0];
    const auto& b = p.raw[1];
    auto& prev = p.subMask[0];
    auto& now = p.subMask[1];
    if (!resetHistory) Context::copy(cmd,prev.get(),history_.get());
    const Size blockGrid{(blocks_.w+7)/8,(blocks_.h+7)/8};
    const auto constants = [&](UINT stage) {
        return std::array<UINT,20>{z.x,z.y,z.w,stage,ctx_.mode,resetHistory,UINT(r.flank),UINT(r.stand),
            UINT(r.longest),UINT(r.shortest),UINT(r.fresh),UINT(r.memory),UINT(r.grow),UINT(r.reach),
            blocks_.w,UINT(r.hole),z.h,blocks_.h};
    };
    ctx_.run(cmd,{track_,blockGrid,constants(0),{&b,&a,&prev,&prev,&prev},{&moves_,&accept_}});
    ctx_.run(cmd,{track_,{1,1},constants(1),{&moves_,&prev,&prev,&prev,&prev},{&moving_,&accept_}});
    ctx_.run(cmd,{track_,grid_,constants(2),{&b,&moving_,&moves_,&prev,&a},{&counts_,&crisp_}});
    ctx_.run(cmd,{track_,grid_,constants(3),{&counts_,&memory_[0],&moves_,&crisp_,&moving_},{&accept_,&memory_[1]}});
    ctx_.run(cmd,{track_,grid_,constants(4),{&accept_,&prev,&prev,&prev,&prev},{&now,&memory_[1]}});
    // promotePrev can demote a moving tentative glyph, too. Refill both
    // endpoints from this pair's HUD-clean base, never the prior ticket.
    if (resetHistory) Context::copy(cmd,prev.get(),now.get());
    else ctx_.run(cmd,{track_,grid_,constants(5),{&b,&a,&now,&accept_,&moving_},{&prev,&memory_[1]}});
    std::swap(memory_[0],memory_[1]);
    Context::copy(cmd,history_.get(),now.get());
    for (unsigned i : {0u,1u})
        ctx_.run(cmd,{fill_,grid_,{z.x,z.y,z.w,UINT(r.reach),z.h,0},{&p.raw[i],&p.subMask[i]},{&p.fgInput[i]}});
}

void VfgSubtitleHold::compose(Command cmd, const Pair& p, float phase)
{
    const auto& z = zone_;
    Barriers b;
    b.add(p.output.get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
    b.add(zoneCopy_.get(),D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->ResourceBarrier(b.count,b.items);
    D3D12_TEXTURE_COPY_LOCATION dst{zoneCopy_.get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,{0}};
    D3D12_TEXTURE_COPY_LOCATION src{p.output.get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,{0}};
    const D3D12_BOX box{z.x,z.y,0,z.x+z.w,z.y+z.h,1};
    cmd->CopyTextureRegion(&dst,0,0,0,&src,&box);
    b.restore(cmd);
    ctx_.run(cmd,{compose_,grid_,{z.x,z.y,z.w,z.h,std::bit_cast<UINT>(phase)},
        {&zoneCopy_,&p.raw[0],&p.raw[1],&p.fgInput[0],&p.fgInput[1],&p.subMask[0],&p.subMask[1]},{&p.output}});
}
}
