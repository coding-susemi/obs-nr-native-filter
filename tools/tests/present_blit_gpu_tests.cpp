// SPDX-License-Identifier: GPL-3.0-only
#include "nis/GpuTest.h"
#include "PresentBlitVS.h"
#include "PresentBlitPS.h"
using namespace nr;
using namespace nr::scale;
using namespace nr::scale::test;

int main() try {
    Gpu gpu;
    auto* d=gpu.d.Get();
    auto* cmd=gpu.cmd.Get();
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].DescriptorTable={1,&range};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants={0,0,20};
    params[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor={1,0};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxAnisotropy=1;
    D3D12_ROOT_SIGNATURE_DESC layout{3,params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    checked(D3D12SerializeRootSignature(&layout,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr));
    ComPtr<ID3D12RootSignature> root;
    checked(d->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root)));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC ps{};
    ps.pRootSignature=root.Get();
    ps.VS={PresentBlitVS,sizeof PresentBlitVS};
    ps.PS={PresentBlitPS,sizeof PresentBlitPS};
    ps.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    ps.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
    ps.RasterizerState.DepthClipEnable=TRUE;
    ps.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    ps.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    ps.NumRenderTargets=ps.SampleDesc.Count=1;
    ps.SampleMask=UINT_MAX;
    ps.RTVFormats[0]=DXGI_FORMAT_R10G10B10A2_UNORM;
    ComPtr<ID3D12PipelineState> pipeline;
    checked(d->CreateGraphicsPipelineState(&ps,IID_PPV_ARGS(&pipeline)));
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,0,16,16,1,1,ps.RTVFormats[0],{1,0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
    Texture output;
    checked(d->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,common,nullptr,IID_PPV_ARGS(&output)));
    auto heap=descriptors(d);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    ComPtr<ID3D12DescriptorHeap> target;
    checked(d->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&target)));
    const auto rtv=target->GetCPUDescriptorHandleForHeapStart();
    d->CreateRenderTargetView(output.Get(),nullptr,rtv);
    auto table=buffer(d,1536,D3D12_HEAP_TYPE_UPLOAD);
    for (UINT n : {8u,16u,32u,64u}) {
        auto input=gpu.input({n,n},[](UINT,UINT){return .5f;});
        d->CreateShaderResourceView(input.Get(),nullptr,heap->GetCPUDescriptorHandleForHeapStart());
        auto second=heap->GetCPUDescriptorHandleForHeapStart();
        second.ptr+=d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        d->CreateShaderResourceView(input.Get(),nullptr,second);
        barrier(cmd,input.Get(),{common,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE});
        barrier(cmd,output.Get(),{common,D3D12_RESOURCE_STATE_RENDER_TARGET});
        const D3D12_VIEWPORT vp{0,0,16,16,0,1};
        const D3D12_RECT scissor{0,0,16,16};
        cmd->RSSetViewports(1,&vp);
        cmd->RSSetScissorRects(1,&scissor);
        cmd->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmd->SetGraphicsRootSignature(root.Get());
        cmd->SetPipelineState(pipeline.Get());
        cmd->SetDescriptorHeaps(1,heap.GetAddressOf());
        cmd->SetGraphicsRootDescriptorTable(0,heap->GetGPUDescriptorHandleForHeapStart());
        const float constants[20]{float(n),float(n),514.f,0,16,16,.5f,.5f};
        cmd->SetGraphicsRoot32BitConstants(1,20,constants,0);
        cmd->SetGraphicsRootConstantBufferView(2,table->GetGPUVirtualAddress());
        cmd->DrawInstanced(3,1,0,0);
        barrier(cmd,output.Get(),{D3D12_RESOURCE_STATE_RENDER_TARGET,common});
        const auto pixels=gpu.read<UINT>(output.Get());
        for (UINT i=0;i<256;++i) {
            const double phase=(i%8)*.06711056+((i/16)%8)*.00583715;
            const UINT code=std::fmod(52.9829189*std::fmod(phase,1.),1.)<.5 ? 511u : 512u;
            if (pixels[i]!=(0xc0000000u | (code<<20) | (code<<10) | code)) {
                for (UINT j=0;j<64;++j) std::fprintf(stderr,"%u%c",pixels[j]&1023,j%16==15?'\n':' ');
                std::fprintf(stderr,"n=%u i=%u expected=%u actual=%08x noise=%.7f\n",n,i,code,pixels[i],std::fmod(52.9829189*phase,1.));
                throw std::runtime_error("Jimenez 8x8 R10G10B10A2 mismatch");
            }
        }
    }
    std::puts("PASS D3D12 debug PresentBlit Jimenez 8x8 10-bit, cubic/1:1/2x/4x");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"FAIL: %s\n",e.what());
    return 1;
}
