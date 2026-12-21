// SPDX-License-Identifier: GPL-3.0-only
#include "nr_stabilize.h"
#include "NrTemporal.h"
#include "NrTemporalReduce.h"
#include "NrHold.h"
#include "NrReuseCompose.h"
#include "NrReuseWarp.h"
#include <fstream>
#include <array>
#include <stdexcept>

namespace nr {
NrTemporal::NrTemporal(ID3D12Device* d,Extent size,const std::filesystem::path& reducer)
    :size_(size),low_{(size.width+1)/2,(size.height+1)/2},temporal_(d,nr_NrTemporal),hold_(d,nr_NrHold),
     filtered_(nr_image(d,size)) {
    for(auto& h:history_)h={nr_image(d,size),nr_image(d,size),nr_image(d,size),nr_image(d,size,DXGI_FORMAT_R32_FLOAT)};
    // Only accept the exact companion built with this shader ABI.
    std::ifstream file(reducer,std::ios::binary|std::ios::ate);
    if(!file || file.tellg()!=std::streamoff(sizeof nr_NrTemporalReduce))return;
    std::array<unsigned char,sizeof nr_NrTemporalReduce> bytes{};
    file.seekg(0);
    if(!file.read(reinterpret_cast<char*>(bytes.data()),sizeof nr_NrTemporalReduce) ||
       !std::equal(bytes.begin(),bytes.end(),nr_NrTemporalReduce))return;
    reduce_.emplace(d,bytes);
    lowResidual_=nr_image(d,low_);lowGuide_=nr_image(d,low_);
}
NrTemporalTier NrTemporal::effective(NrTemporalTier tier) const {
    return tier==NrTemporalTier::LowFrequency && !reduce_?NrTemporalTier::Flow:tier;
}
ID3D12Resource* NrTemporal::record(const NrTemporalFrame& f) {
    const auto& s=f.settings.temporal;
    if(!s.valid() || !f.settings.fineTune.valid() || !f.list || !f.base || !f.raw || !f.motion)
        throw std::invalid_argument("NR temporal frame");
    const auto tier=effective(s.tier);
    const bool sane=std::isfinite(f.intervalMs) && f.intervalMs>0 && f.intervalMs<=250;
    const bool valid=!f.reset && previous_==tier && sane;
    auto& prev=history_[index_^1];auto& next=history_[index_];
    auto* list=f.list;
    const bool low=tier==NrTemporalTier::LowFrequency;
    if(low) {
        // Veyra 2.2.6: both passes use one signed perceptual guide, even in HDR.
        const struct {Extent size,low;UINT reserved,protect;} c{size_,low_,0,0};
        reduce_->run({list,low_,8,{f.base,f.base,f.raw},{lowResidual_.Get(),lowGuide_.Get()}},c);
        for(auto* t:{lowResidual_.Get(),lowGuide_.Get()})nr_transition(list,t,nrWrite,nrRead);
    }
    const auto& look=f.settings.fineTune;
    const struct {
        Extent size;float weight,total,regions[20];
        UINT route;Extent low;float pad,correction[7],hdr,retention[4],enabled,bright,dark,chroma;
    } c{size_,valid?float(std::exp(-f.intervalMs/80))*s.strength:0.f,f.settings.strength.value,{},
        UINT(tier)+1,low_,0,{},float(f.hdr),{},
        float(look.active()),look.maxBrighten,look.maxDarken,look.maxChroma};
    static_assert(sizeof(c)==44*4);
    for(auto* t:{prev.residual.Get(),prev.guide.Get()})nr_transition(list,t,nrWrite,nrRead);
    temporal_.run({list,size_,8,{f.base,f.raw,prev.residual.Get(),prev.guide.Get(),f.motion,
        low?lowResidual_.Get():prev.guide.Get(),low?lowGuide_.Get():prev.guide.Get()},
        {filtered_.Get(),next.residual.Get(),next.guide.Get()}},c);
    for(auto* t:{prev.residual.Get(),prev.guide.Get()})nr_transition(list,t,nrRead,nrWrite);
    if(low)for(auto* t:{lowResidual_.Get(),lowGuide_.Get()})nr_transition(list,t,nrRead,nrWrite);
    if(s.hold.active()) {
        const struct {Extent size,base;float strength,tolerance;UINT history;} hc{
            size_,size_,s.hold.strength,s.hold.tolerance,UINT(valid && held_)};
        for(auto* t:{filtered_.Get(),prev.held.Get(),prev.luma.Get()})nr_transition(list,t,nrWrite,nrRead);
        hold_.run({list,size_,16,{filtered_.Get(),prev.held.Get(),f.base,prev.luma.Get()},
            {next.held.Get(),next.luma.Get()}},hc);
        for(auto* t:{filtered_.Get(),prev.held.Get(),prev.luma.Get()})nr_transition(list,t,nrRead,nrWrite);
    }
    previous_=tier;held_=s.hold.active();index_^=1;
    return held_?next.held.Get():filtered_.Get();
}
NrReuse::NrReuse(ID3D12Device* d,Extent size):size_(size),compose_(d,nr_NrReuseCompose),warp_(d,nr_NrReuseWarp),
    keySource_(nr_image(d,size)),keyOutput_(nr_image(d,size)),displacement_{nr_image(d,size),nr_image(d,size)},
    motion_(nr_image(d,size,DXGI_FORMAT_R16G16_FLOAT)) {}
void NrReuse::store(NrList* list,ID3D12Resource* source,ID3D12Resource* output) {
    const auto copy=[&](ID3D12Resource* from,ID3D12Resource* to) {
        nr_transition(list,from,nrRead,D3D12_RESOURCE_STATE_COPY_SOURCE);
        nr_transition(list,to,nrWrite,D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(to,from);
        nr_transition(list,to,D3D12_RESOURCE_STATE_COPY_DEST,nrWrite);
        nr_transition(list,from,D3D12_RESOURCE_STATE_COPY_SOURCE,nrRead);
    };
    copy(source,keySource_.Get());copy(output,keyOutput_.Get());
}
ID3D12Resource* NrReuse::compose(NrList* list,ID3D12Resource* flow,bool chain) {
    const struct {Extent size;UINT chain,pad[5];} c{size_,UINT(chain),{}};
    auto* previous=displacement_[!chain].Get();
    nr_transition(list,previous,nrWrite,nrRead);
    compose_.run({list,size_,16,{flow,previous},{displacement_[chain].Get(),motion_.Get()}},c);
    nr_transition(list,previous,nrRead,nrWrite);
    nr_transition(list,motion_.Get(),nrWrite,nrRead);
    return motion_.Get();
}
void NrReuse::warp(NrList* list,ID3D12Resource* source,ID3D12Resource* output) {
    const struct {Extent size,flow;float lo,hi,pad[4],detailLo,detailHi,regions[16];}
        c{size_,size_,.03f,.08f,{},.03f,.09f,{}};
    for(auto* t:{keyOutput_.Get(),keySource_.Get(),displacement_[0].Get()})nr_transition(list,t,nrWrite,nrRead);
    warp_.run({list,size_,16,{source,keyOutput_.Get(),keySource_.Get(),displacement_[0].Get()},{output}},c);
    for(auto* t:{keyOutput_.Get(),keySource_.Get(),displacement_[0].Get()})nr_transition(list,t,nrRead,nrWrite);
}
namespace {
void check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("stabilize D3D12 initialization failed");
}
}

D3D12StabilizePass::D3D12StabilizePass(ID3D12Device* device, std::span<const std::byte> shader) : device_(device) {
    if (!device || shader.empty()) throw std::invalid_argument("stabilize shader required");
    std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    std::array<D3D12_ROOT_PARAMETER, 2> params{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, sizeof(StabilizeConstants) / 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {static_cast<UINT>(ranges.size()), ranges.data()};
    D3D12_ROOT_SIGNATURE_DESC desc{static_cast<UINT>(params.size()), params.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3DBlob> blob, error;
    check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
    check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};
    ps.pRootSignature = root_.Get();
    ps.CS = {shader.data(), shader.size()};
    check(device->CreateComputePipelineState(&ps, IID_PPV_ARGS(&pipeline_)));
}

bool D3D12StabilizePass::record(ID3D12GraphicsCommandList* cmd, ID3D12DescriptorHeap* heap, Extent size,
    const StabilizeSettings& settings, bool hasHistory,
    ID3D12Resource* curOrig, ID3D12Resource* curNr, ID3D12Resource* motion,
    ID3D12Resource* prevOrig, ID3D12Resource* prevTemporal, ID3D12Resource* prevHold,
    ID3D12Resource* outHold, ID3D12Resource* outTemporal, ID3D12Resource* outOrig) {
    if (!cmd || !heap || !size.width || !size.height || !settings.valid() ||
        !curOrig || !curNr || !motion || !prevOrig || !prevTemporal || !prevHold ||
        !outHold || !outTemporal || !outOrig) return false;
    const auto hd = heap->GetDesc();
    if (hd.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || hd.NumDescriptors < 9 ||
        !(hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return false;

    const std::array<ID3D12Resource*, 6> srvs{curOrig, curNr, motion, prevOrig, prevTemporal, prevHold};
    const std::array<ID3D12Resource*, 3> uavs{outHold, outTemporal, outOrig};
    const auto validTex = [&](ID3D12Resource* r, DXGI_FORMAT fmt, bool needUav) {
        const auto d = r->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != size.width || d.Height != size.height ||
            d.DepthOrArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1) return false;
        if (fmt != DXGI_FORMAT_UNKNOWN && d.Format != fmt) return false;
        if (needUav && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        return SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&owner))) && owner.Get() == device_.Get();
    };
    for (size_t i = 0; i < srvs.size(); ++i) {
        const auto fmt = i == 2 ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (!validTex(srvs[i], fmt, false)) return false;
    }
    for (auto* u : uavs) {
        if (!validTex(u, DXGI_FORMAT_R16G16B16A16_FLOAT, true)) return false;
    }
    if (outHold == prevHold || outTemporal == prevTemporal || outOrig == prevOrig) return false;

    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    const UINT stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto* s : srvs) {
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = s->GetDesc().Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(s, &view, cpu);
        cpu.ptr += stride;
    }
    for (auto* u : uavs) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = u->GetDesc().Format;
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(u, nullptr, &view, cpu);
        cpu.ptr += stride;
    }

    const StabilizeConstants constants{
        size.width, size.height,
        settings.temporalStrength, settings.holdStrength, settings.holdTolerance,
        hasHistory ? 1u : 0u, 0u, 0u
    };
    cmd->SetDescriptorHeaps(1, &heap);
    cmd->SetComputeRootSignature(root_.Get());
    cmd->SetPipelineState(pipeline_.Get());
    cmd->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
    cmd->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
    cmd->Dispatch((size.width + 7) / 8, (size.height + 7) / 8, 1);
    return true;
}
}
