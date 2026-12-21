// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include "../nr_contract.h"
#include <stdexcept>
#include <fstream>
#include <filesystem>
#include <vector>

namespace nr::scale {
using Microsoft::WRL::ComPtr;
using Texture = ComPtr<ID3D12Resource>;
using List = ID3D12GraphicsCommandList;
using Resource = ID3D12Resource;
constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto linear = DXGI_FORMAT_R16G16B16A16_FLOAT;
inline void checked(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("upscale D3D12 failure " + std::to_string(hr));
}
inline std::vector<std::byte> shader(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto n = file.tellg();
    if (n <= 0 || n > 16*1024*1024) throw std::runtime_error("invalid shader " + path.string());
    std::vector<std::byte> code(static_cast<size_t>(n));
    if (!file.seekg(0).read(reinterpret_cast<char*>(code.data()), n)) throw std::runtime_error("short shader read");
    return code;
}
inline Extent size(Resource* resource) {
    if (!resource) return {};
    const auto d = resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 ||
        d.MipLevels != 1 || d.SampleDesc.Count != 1) return {};
    return {UINT(d.Width), d.Height};
}
inline Texture texture(ID3D12Device* device, Extent extent, DXGI_FORMAT format = linear) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,extent.width,extent.height,1,1,
        format,{1,0},D3D12_TEXTURE_LAYOUT_UNKNOWN,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    Texture result;
    checked(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,common,nullptr,IID_PPV_ARGS(&result)));
    return result;
}
struct Transition { D3D12_RESOURCE_STATES before, after; };
inline void barrier(List* cmd, Resource* image, Transition states) {
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {image,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,states.before,states.after};
    cmd->ResourceBarrier(1,&b);
}
inline ComPtr<ID3D12DescriptorHeap> descriptors(ID3D12Device* device) {
    D3D12_DESCRIPTOR_HEAP_DESC d{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,4,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    ComPtr<ID3D12DescriptorHeap> heap;
    checked(device->CreateDescriptorHeap(&d,IID_PPV_ARGS(&heap)));
    return heap;
}
// One binding per in-flight pass. Inputs and output enter and leave COMMON.
struct Views { Resource* input; Resource* output; Resource* second = nullptr; Resource* third = nullptr; };
struct Grid { UINT x,y; };
inline UINT groups(UINT n, UINT block) { return (n+block-1)/block; }
class Compute {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    std::array<Texture, 4> bound{};
public:
    Compute(ID3D12Device* d, const std::filesystem::path& path) : device(d), heap(descriptors(d)) {
        const auto bytes = shader(path);
        D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,3}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0,0,40};
        params[1].DescriptorTable = {2,ranges};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ShaderRegister = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxAnisotropy = 1;
        D3D12_ROOT_SIGNATURE_DESC desc{2,params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob;
        checked(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr));
        checked(d->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};
        ps.pRootSignature = root.Get();
        ps.CS = {bytes.data(),bytes.size()};
        checked(d->CreateComputePipelineState(&ps,IID_PPV_ARGS(&pipeline)));
    }
    void bind(List* cmd, Views v) {
        for (auto* s : {v.input,v.second,v.third}) if (s) barrier(cmd,s,{common,srv});
        barrier(cmd,v.output,{common,uav});
        // Fixed resources on the presenter queue may still be in flight.
        // Never rewrite an identical shader-visible table between submissions.
        if (bound[0].Get()!=v.input || bound[1].Get()!=v.second ||
            bound[2].Get()!=v.third || bound[3].Get()!=v.output) {
            bound = {v.input, v.second, v.third, v.output};
            write_views(v);
        }
        auto* table = heap.Get();
        cmd->SetDescriptorHeaps(1,&table);
        cmd->SetPipelineState(pipeline.Get());
        cmd->SetComputeRootSignature(root.Get());
        cmd->SetComputeRootDescriptorTable(1,heap->GetGPUDescriptorHandleForHeapStart());
    }
private:
    void write_views(Views v) {
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (auto* s : {v.input,v.second,v.third}) {
            device->CreateShaderResourceView(s ? s : v.input,nullptr,cpu);
            cpu.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC stats{};
        stats.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        stats.Buffer.StructureByteStride = 16;
        const auto desc = v.output->GetDesc();
        stats.Buffer.NumElements = UINT(desc.Width/16);
        device->CreateUnorderedAccessView(v.output,nullptr,desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? &stats : nullptr,cpu);
    }
public:
    static void finish(List* cmd, Views v) {
        for (auto* s : {v.input,v.second,v.third}) if (s) barrier(cmd,s,{srv,common});
        barrier(cmd,v.output,{uav,common});
    }
    template<class Constants> static void dispatch(List* cmd, const Constants& constants, Grid grid) {
        static_assert(sizeof(Constants)%4 == 0 && sizeof(Constants)<=160);
        cmd->SetComputeRoot32BitConstants(0,sizeof(Constants)/4,&constants,0);
        cmd->Dispatch(grid.x,grid.y,1);
    }
};
struct Blit { UINT width,height,outWidth,outHeight; float encode; float dither=0; UINT x=0,y=0; };
inline void blit(Compute& pass,List* cmd,std::pair<Views,float> job) {
    const auto [v,encode] = job;
    const auto a = size(v.input), b = size(v.output);
    pass.bind(cmd,v);
    Compute::dispatch(cmd,Blit{a.width,a.height,b.width,b.height,encode},{groups(b.width,16),groups(b.height,16)});
    pass.finish(cmd,v);
}
}
