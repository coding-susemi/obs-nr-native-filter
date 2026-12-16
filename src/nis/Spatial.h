// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Compute.h"
#include "../nr_upscale.h"
#include <bit>
#include <cstring>
// We upload 28 DWORD root constants, not a 256-byte CBV.
#define NIS_ALIGNED(bytes) alignas(16)
#include "NIS_Config.h"
#undef NIS_ALIGNED
static_assert(sizeof(NISConfig)==112);

namespace nr {
namespace scale {
inline bool valid(ScaleFrame frame) {
    return frame.input != frame.output && size(frame.input).width && size(frame.output).width &&
        frame.input->GetDesc().Format == linear && frame.output->GetDesc().Format == linear &&
        !(frame.input->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
        (frame.output->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
}
inline Texture buffer(ID3D12Device* device, UINT64 bytes,D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES heap{type};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,0,bytes,1,1,1,DXGI_FORMAT_UNKNOWN,
                              {1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR,D3D12_RESOURCE_FLAG_NONE};
    auto state = common;
    switch (type) {
    case D3D12_HEAP_TYPE_DEFAULT: desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; break;
    case D3D12_HEAP_TYPE_UPLOAD: state = D3D12_RESOURCE_STATE_GENERIC_READ; break;
    case D3D12_HEAP_TYPE_READBACK: state = D3D12_RESOURCE_STATE_COPY_DEST; break;
    default: throw std::invalid_argument("invalid scale buffer heap");
    }
    Texture result;
    checked(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,state,nullptr,IID_PPV_ARGS(&result)));
    return result;
}
}
struct Lanczos2Reduce::Impl : scale::Compute { using Compute::Compute; };
struct NisScaler::Impl {
    const ScalePlan plan;
    const Extent filter;
    scale::Compute prepare;
    std::optional<scale::Compute> scaler;
    scale::Texture prepared, upload, weights[2];
    static constexpr UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, table = pitch * kPhaseCount;
    static constexpr auto format = DXGI_FORMAT_R32G32B32A32_FLOAT;

    Impl(ID3D12Device* d,ScalePlan p,const std::filesystem::path& path)
        : plan(p), filter{std::clamp(p.source.width,(p.output.width+1)/2,p.output.width),
                          std::clamp(p.source.height,(p.output.height+1)/2,p.output.height)},
          prepare(d,path / "ScaleBlit.dxil"), upload(scale::buffer(d,2*table,D3D12_HEAP_TYPE_UPLOAD)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 options{};
        if (SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4,&options,sizeof options)) &&
            options.Native16BitShaderOpsSupported) {
            try { scaler.emplace(d,path / (p.hdr ? "NisHdrFp16.dxil" : "NisSdrFp16.dxil")); }
            catch (const std::runtime_error&) { scaler.reset(); } // Full precision is mandatory below.
        }
        if (!scaler) scaler.emplace(d,path / (p.hdr ? "NisHdr.dxil" : "NisSdr.dxil"));
        if (!p.hdr || filter != p.source) prepared = scale::texture(d,filter);
        for (auto& w : weights) w = scale::texture(d,{2,UINT(kPhaseCount)},format);
        void* mapped = nullptr;
        D3D12_RANGE empty{};
        scale::checked(upload->Map(0,&empty,&mapped));
        for (UINT row=0; row<kPhaseCount; ++row) {
            auto* dst = static_cast<std::byte*>(mapped)+row*pitch;
            std::memcpy(dst,coef_scale[row],sizeof coef_scale[row]);
            std::memcpy(dst+table,coef_usm[row],sizeof coef_usm[row]);
        }
        upload->Unmap(0,nullptr);
    }
    bool record(scale::List* cmd,ScaleFrame frame,float sharpness) {
        using namespace scale;
        const auto [iw,ih] = filter;
        const auto [ow,oh] = plan.output;
        NISConfig config{};
        if (!NVScalerUpdateConfig(config,sharpness,0,0,iw,ih,iw,ih,0,0,ow,oh,ow,oh,
                                  plan.hdr ? NISHDRMode::Linear : NISHDRMode::None)) return false;
        std::array<UINT,28> constants{};
        static_assert(offsetof(NISConfig,reserved1)+sizeof(float)==sizeof constants);
        std::memcpy(constants.data(),&config,sizeof constants);
        // Keep each recording self-contained: discarding the first list cannot lose the weights.
        for (UINT i=0; i<2; ++i) {
            auto* w = weights[i].Get();
            barrier(cmd,w,{common,D3D12_RESOURCE_STATE_COPY_DEST});
            D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = w;
            D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = {i*table,{format,2,UINT(kPhaseCount),1,pitch}};
            cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            barrier(cmd,w,{D3D12_RESOURCE_STATE_COPY_DEST,common});
        }
        if (prepared) blit(prepare,cmd,{{frame.input,prepared.Get()},plan.hdr ? 0.f : 1.f});
        const Views views{prepared ? prepared.Get() : frame.input,frame.output,weights[0].Get(),weights[1].Get()};
        scaler->bind(cmd,views);
        scaler->dispatch(cmd,constants,{groups(ow,32),groups(oh,24)});
        scaler->finish(cmd,views);
        return true;
    }
};
}
