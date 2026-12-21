// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_gpu_present.h"
#include <algorithm>

namespace nr::fg::vfg {
PresentBlit::PresentBlit(Gpu& gpu)
{
    auto* chain = gpu.swapchain();
    if (!chain) return;
    check(chain->GetDesc1(&output_), "PresentBlit swapchain");
    const auto input = gpu.rawInput.front()->GetDesc();
    auto* device = gpu.d3d_device();
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    if (input.Format != output_.Format) check(E_INVALIDARG, "PresentBlit encoding mismatch");
    directCopy_ = input.Width == output_.Width && input.Height == output_.Height &&
        output_.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    capacity_.h = chain->GetFrameLatencyWaitableObject();
    if (!capacity_.h) check(E_FAIL, "PresentBlit frame capacity");
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &input,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source)), "PresentBlit intermediate");
    const D3D12_DESCRIPTOR_HEAP_DESC rtv{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, output_.BufferCount};
    check(device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&rtv_)), "PresentBlit RTV");
    stride_ = device->GetDescriptorHandleIncrementSize(rtv.Type);
    auto handle = rtv_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < output_.BufferCount; ++i) {
        ComPtr<ID3D12Resource> buffer;
        check(chain->GetBuffer(i, IID_PPV_ARGS(&buffer)), "PresentBlit target");
        device->CreateRenderTargetView(buffer.Get(), nullptr, handle);
        handle.ptr += stride_;
    }
    wchar_t exe[32768]{};
    const auto n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (!n || n >= ARRAYSIZE(exe)) check(E_FAIL, "PresentBlit shader directory");
    pass_ = std::make_unique<PostPass>(device, source.Get(), Extent{output_.Width, output_.Height},
        std::filesystem::path(exe).parent_path());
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

void PresentBlit::record(ID3D12GraphicsCommandList* cmd, IDXGISwapChain3* swap, const ipc::PostScale& post)
{
    ComPtr<ID3D12Resource> buffer;
    const auto index = swap->GetCurrentBackBufferIndex();
    check(swap->GetBuffer(index, IID_PPV_ARGS(&buffer)), "PresentBlit backbuffer");
    auto rtv = rtv_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += size_t{index} * stride_;
    pass_->record(cmd, buffer.Get(), rtv, post);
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
