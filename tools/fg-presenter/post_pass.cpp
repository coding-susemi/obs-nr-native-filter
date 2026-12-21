// SPDX-License-Identifier: GPL-3.0-only
#include "post_pass.h"
#include "nis/Compute.h"
#include "nr_upscale.h"
#include "PresentBlitVS.h"
#include "PresentBlitPS.h"
#include <algorithm>

namespace nr::fg::vfg {
using scale::ComPtr;
namespace {
void check(HRESULT hr, const char* what)
{
    if (FAILED(hr)) throw std::runtime_error(what);
}
}

struct PostPass::Nis {
    scale::Compute decode;
    scale::Texture linear, scaled;
    ComPtr<ID3D12DescriptorHeap> views;
    NisScaler scaler;
    Nis(ID3D12Device* device, ScalePlan plan, const std::filesystem::path& path)
        : decode(device, path / "ScaleBlit.dxil"), linear(scale::texture(device, plan.source)),
          scaled(scale::texture(device, plan.output)), views(scale::descriptors(device)), scaler(device, plan, path) {}
};

PostPass::~PostPass() = default;

PostPass::PostPass(ID3D12Device* device, ID3D12Resource* input, Extent output, const std::filesystem::path& shaders)
    : source(input), output_(output), shaders_(shaders)
{
    srv_ = scale::descriptors(device);
    auto second = srv_->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(input, nullptr, second);
    second.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    device->CreateShaderResourceView(input, nullptr, second);
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].DescriptorTable = {1, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {0, 0, 20};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor = {1, 0};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    const D3D12_ROOT_SIGNATURE_DESC signature{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> bytes;
    check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &bytes, nullptr),
        "PresentBlit root layout");
    check(device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
        IID_PPV_ARGS(&root_)), "PresentBlit root signature");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root_.Get();
    pipeline.VS = {PresentBlitVS, sizeof PresentBlitVS};
    pipeline.PS = {PresentBlitPS, sizeof PresentBlitPS};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = pipeline.SampleDesc.Count = 1;
    pipeline.RTVFormats[0] = input->GetDesc().Format;
    check(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pipeline_)), "PresentBlit pipeline");
    const D3D12_RESOURCE_DESC constants{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1536, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    check(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &constants,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&table_)), "PresentBlit color table");
}

void PostPass::record(ID3D12GraphicsCommandList* cmd, ID3D12Resource* buffer,
                      D3D12_CPU_DESCRIPTOR_HANDLE rtv, const ipc::PostScale& post)
{
    const auto input = source->GetDesc();
    const bool pq = input.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    const bool linear = input.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    // SDK sharpness=0 still applies USM. Use pure Lanczos for true zero.
    const bool useNis = post.use_nis();
    if (useNis) {
        if (!nis_) {
            ComPtr<ID3D12Device> device;
            check(cmd->GetDevice(IID_PPV_ARGS(&device)), "NIS device");
            const ScalePlan plan{scale::size(source.Get()), output_, pq || linear};
            nis_ = std::make_unique<Nis>(device.Get(), plan, shaders_);
            // Do not rewrite the base table while earlier draws reference it.
            auto view = nis_->views->GetCPUDescriptorHandleForHeapStart();
            device->CreateShaderResourceView(source.Get(), nullptr, view);
            view.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            device->CreateShaderResourceView(nis_->scaled.Get(), nullptr, view);
        }
        auto* image = source.Get();
        if (!linear) {
            scale::blit(nis_->decode, cmd, {{image, nis_->linear.Get()}, pq ? -2.f : -1.f});
            image = nis_->linear.Get();
        }
        if (!nis_->scaler.record(cmd, {image, nis_->scaled.Get()}, float(post.strength) / 100.f))
            throw std::runtime_error("Post-VFG NIS recording failed");
        scale::barrier(cmd, nis_->scaled.Get(), {scale::common, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE});
    }
    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Transition = {source.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    barriers[1].Transition = {buffer, 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
    cmd->ResourceBarrier(2, barriers);
    const D3D12_VIEWPORT view{0, 0, float(output_.width), float(output_.height), 0, 1};
    const D3D12_RECT rect{0, 0, LONG(output_.width), LONG(output_.height)};
    cmd->RSSetViewports(1, &view);
    cmd->RSSetScissorRects(1, &rect);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->SetGraphicsRootSignature(root_.Get());
    cmd->SetPipelineState(pipeline_.Get());
    auto* views = useNis ? nis_->views.Get() : srv_.Get();
    cmd->SetDescriptorHeaps(1, &views);
    cmd->SetGraphicsRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
    const bool same = input.Width == output_.width && input.Height == output_.height;
    const float flags = post.mode ? 2048.f : same ? 0.f : 2.f;
    const float constants[20]{float(input.Width), float(input.Height), flags, 0, view.Width, view.Height, .5f, .5f,
        float(post.cas()) / 100.f, float(post.compare), float(useNis), linear ? 0.f : pq ? 2.f : 1.f};
    cmd->SetGraphicsRoot32BitConstants(1, 20, constants, 0);
    cmd->SetGraphicsRootConstantBufferView(2, table_->GetGPUVirtualAddress());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(3, 1, 0, 0);
    for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd->ResourceBarrier(2, barriers);
    if (useNis) scale::barrier(cmd, nis_->scaled.Get(), {D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, scale::common});
}
} // namespace nr::fg::vfg
