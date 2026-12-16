// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_gpu_present.h"
#include "PresentBlitVS.h"
#include "PresentBlitPS.h"
#include <algorithm>

namespace nr::fg::vfg {
PresentBlit::PresentBlit(Gpu& gpu, const Session& session, uint32_t ceiling)
{
    auto* chain = gpu.swapchain();
    if (!chain) return;
    check(chain->GetDesc1(&output_), "PresentBlit swapchain");
    auto input = gpu.rawInput.front()->GetDesc();
    auto* device = gpu.d3d_device();
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    const auto format = static_cast<DXGI_FORMAT>(session.shapeFormat);
    // For non-RGBA8 offers Gpu defers compare descriptors until begin_compare.
    // Allocate the typed IPC targets before those descriptors are captured.
    if (format != DXGI_FORMAT_UNKNOWN && input.Format != format) {
        input.Format = format;
        const auto allocate = [&](auto& targets, D3D12_RESOURCE_DESC desc) {
            for (auto& texture : targets)
                check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture)), "typed presenter input");
        };
        allocate(gpu.rawInput, input);
        gpu.input = gpu.rawInput;
        if (session.splitCompare) allocate(gpu.before, input);
        if (ceiling > 1) {
            auto synthetic = input;
            synthetic.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            allocate(gpu.syntheticTex, synthetic);
        }
        check(chain->ResizeBuffers(0, output_.Width, output_.Height, format, output_.Flags), "typed swapchain");
        output_.Format = format;
        check(chain->SetColorSpace1(static_cast<DXGI_COLOR_SPACE_TYPE>(session.shapeColorSpace)), "swapchain colorspace");
    }
    if (input.Width == output_.Width && input.Height == output_.Height &&
        output_.Format == DXGI_FORMAT_R8G8B8A8_UNORM) return;
    capacity_.h = chain->GetFrameLatencyWaitableObject();
    if (!capacity_.h) check(E_FAIL, "PresentBlit frame capacity");
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &input,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source)), "PresentBlit intermediate");
    const D3D12_DESCRIPTOR_HEAP_DESC srv{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC rtv{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, output_.BufferCount};
    check(device->CreateDescriptorHeap(&srv, IID_PPV_ARGS(&srv_)), "PresentBlit SRV");
    check(device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&rtv_)), "PresentBlit RTV");
    device->CreateShaderResourceView(source.Get(), nullptr, srv_->GetCPUDescriptorHandleForHeapStart());
    stride_ = device->GetDescriptorHandleIncrementSize(rtv.Type);
    auto handle = rtv_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < output_.BufferCount; ++i) {
        ComPtr<ID3D12Resource> buffer;
        check(chain->GetBuffer(i, IID_PPV_ARGS(&buffer)), "PresentBlit target");
        device->CreateRenderTargetView(buffer.Get(), nullptr, handle);
        handle.ptr += stride_;
    }
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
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
    pipeline.RTVFormats[0] = output_.Format;
    check(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&pipeline_)), "PresentBlit pipeline");
    const D3D12_RESOURCE_DESC constants{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1536, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    const D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    check(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &constants,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&table_)), "PresentBlit color table");
}

bool PresentBlit::acquire(uint64_t cutoff)
{
    const auto now = clock_ns();
    if (cutoff && now >= cutoff) return false;
    if (!acquired_) {
        // Originals have no synthetic cutoff. Poll them without blocking the
        // worker; the presenter owns the deadline and can service IPC meanwhile.
        const auto wait = cutoff ? std::min<uint64_t>(240, (cutoff - now) / 1'000'000) : 0;
        const auto result = WaitForSingleObject(capacity_.h, static_cast<DWORD>(wait));
        if (result == WAIT_TIMEOUT) return false;
        if (result != WAIT_OBJECT_0) check(E_FAIL, "PresentBlit capacity wait");
        acquired_ = true;
    }
    return !cutoff || clock_ns() < cutoff;
}

void PresentBlit::record(ID3D12GraphicsCommandList* cmd, IDXGISwapChain3* swap)
{
    ComPtr<ID3D12Resource> buffer;
    const auto index = swap->GetCurrentBackBufferIndex();
    check(swap->GetBuffer(index, IID_PPV_ARGS(&buffer)), "PresentBlit backbuffer");
    D3D12_RESOURCE_BARRIER barriers[2]{};
    barriers[0].Transition = {source.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    barriers[1].Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET};
    cmd->ResourceBarrier(2, barriers);
    auto rtv = rtv_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += size_t{index} * stride_;
    const D3D12_VIEWPORT view{0, 0, float(output_.Width), float(output_.Height), 0, 1};
    const D3D12_RECT rect{0, 0, LONG(output_.Width), LONG(output_.Height)};
    cmd->RSSetViewports(1, &view);
    cmd->RSSetScissorRects(1, &rect);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cmd->SetGraphicsRootSignature(root_.Get());
    cmd->SetPipelineState(pipeline_.Get());
    cmd->SetDescriptorHeaps(1, srv_.GetAddressOf());
    cmd->SetGraphicsRootDescriptorTable(0, srv_->GetGPUDescriptorHandleForHeapStart());
    const auto input = source->GetDesc();
    const float flags = output_.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? 514.f : 2.f;
    const float constants[20]{float(input.Width), float(input.Height), flags, 0, view.Width, view.Height, .5f, .5f};
    cmd->SetGraphicsRoot32BitConstants(1, 20, constants, 0);
    cmd->SetGraphicsRootConstantBufferView(2, table_->GetGPUVirtualAddress());
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(3, 1, 0, 0);
    for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd->ResourceBarrier(2, barriers);
}

UINT PresentBlit::flip(IDXGISwapChain3* swap)
{
    acquired_ = false;
    const bool tearing = (output_.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    check(swap->Present(tearing ? 0 : 1, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0), "PresentBlit flip");
    UINT id{};
    check(swap->GetLastPresentCount(&id), "PresentBlit ID");
    return id;
}
} // namespace nr::fg::vfg
