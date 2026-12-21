// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg/fg_post_scale.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <filesystem>
#include <memory>

namespace nr::fg::vfg {
// One fixed source and one direct timeline per generation. Both surfaces
// enter and leave COMMON (PRESENT for a flip buffer).
class PostPass {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D12DescriptorHeap> srv_;
    Ptr<ID3D12RootSignature> root_;
    Ptr<ID3D12PipelineState> pipeline_;
    Ptr<ID3D12Resource> table_, source;
    Extent output_;
    std::filesystem::path shaders_;
    struct Nis;
    std::unique_ptr<Nis> nis_;
public:
    PostPass(ID3D12Device*, ID3D12Resource*, Extent, const std::filesystem::path&);
    ~PostPass();
    void record(ID3D12GraphicsCommandList*, ID3D12Resource*, D3D12_CPU_DESCRIPTOR_HANDLE, const ipc::PostScale&);
};
}
