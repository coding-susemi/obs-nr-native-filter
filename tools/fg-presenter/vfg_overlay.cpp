// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_gpu.h"
#include "OverlayComposite.h"

namespace nr::fg::vfg {
void Gpu::composite_hud(guards::Command cmd, ID3D12Resource* destination)
{
    const auto format = destination->GetDesc().Format;
    if (!overlayPipeline_) {
        D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].DescriptorTable = {2, ranges};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0, 0, 4};
        const D3D12_ROOT_SIGNATURE_DESC signature{3, params};
        ComPtr<ID3DBlob> bytes;
        check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr), "overlay layout");
        check(device_->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
            IID_PPV_ARGS(&overlayRoot_)), "overlay root");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = overlayRoot_.Get();
        pipeline.CS = {OverlayComposite, sizeof OverlayComposite};
        check(device_->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&overlayPipeline_)), "overlay pipeline");
        D3D12_RESOURCE_DESC crop{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 512, 96, 1, 1, format, {1, 0}};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        check(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &crop, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&overlayBackground_)), "overlay background");
        crop.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        check(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &crop, D3D12_RESOURCE_STATE_COPY_SOURCE,
            nullptr, IID_PPV_ARGS(&overlayResult_)), "overlay result");
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&overlayViews_)), "overlay descriptors");
        const DescriptorStager stager(device_.Get());
        auto handle = overlayViews_->GetCPUDescriptorHandleForHeapStart();
        stager.write_srv(overlayBackground_.Get(), nullptr, handle);
        handle.ptr += device_->GetDescriptorHandleIncrementSize(views.Type);
        stager.write_uav(overlayResult_.Get(), handle);
    }
    // Swapchain, split and scaled destinations need neither UAV nor RTV support.
    const UINT x = hudPos_ == 2 ? static_cast<UINT>(desc_.Width) - hudW_ - hudInset_ : hudInset_;
    const D3D12_TEXTURE_COPY_LOCATION dest{destination, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    const D3D12_TEXTURE_COPY_LOCATION bg{overlayBackground_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    const D3D12_TEXTURE_COPY_LOCATION out{overlayResult_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_RESOURCE_BARRIER b[3]{};
    b[0].Transition = {destination, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cmd->ResourceBarrier(1, b);
    const D3D12_BOX region{x, hudInset_, 0, x + hudW_, hudInset_ + hudH_, 1};
    cmd->CopyTextureRegion(&bg, 0, 0, 0, &dest, &region);
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    b[1].Transition = {bg.pResource, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    b[2].Transition = {out.pResource, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    cmd->ResourceBarrier(3, b);
    ring_[ringIdx_].overlayUse = hudUpload_;
    ID3D12DescriptorHeap* heaps[]{overlayViews_.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(overlayRoot_.Get());
    cmd->SetPipelineState(overlayPipeline_.Get());
    cmd->SetComputeRootShaderResourceView(0, hudUpload_->GetGPUVirtualAddress());
    cmd->SetComputeRootDescriptorTable(1, overlayViews_->GetGPUDescriptorHandleForHeapStart());
    const UINT constants[]{hudW_, hudH_, hudFp_.Footprint.RowPitch,
        format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1u : format == DXGI_FORMAT_R10G10B10A2_UNORM ? 2u : 0u};
    cmd->SetComputeRoot32BitConstants(2, 4, constants, 0);
    cmd->Dispatch((hudW_ + 7) / 8, (hudH_ + 7) / 8, 1);
    for (auto i : {1, 2}) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    cmd->ResourceBarrier(2, b + 1);
    const D3D12_BOX crop{0, 0, 0, hudW_, hudH_, 1};
    cmd->CopyTextureRegion(&dest, x, hudInset_, 0, &out, &crop);
}
} // namespace nr::fg::vfg
