// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Spatial.h"
#include <d3d12sdklayers.h>
#include <DirectXPackedVector.h>
#include <cstdio>

namespace nr::scale::test {
using namespace DirectX::PackedVector;
inline void require(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }
inline void debug() {
    ComPtr<ID3D12Debug> layer;
    checked(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)));
    layer->EnableDebugLayer();
}
inline void clean(ID3D12Device* d) {
    checked(d->GetDeviceRemovedReason());
    ComPtr<ID3D12InfoQueue> log;
    checked(d->QueryInterface(IID_PPV_ARGS(&log)));
    for (UINT64 i=0;i<log->GetNumStoredMessages();++i) {
        SIZE_T bytes=0;
        checked(log->GetMessage(i,nullptr,&bytes));
        std::vector<std::byte> data(bytes);
        auto* msg=reinterpret_cast<D3D12_MESSAGE*>(data.data());
        checked(log->GetMessage(i,msg,&bytes));
        require(msg->Severity>D3D12_MESSAGE_SEVERITY_WARNING,msg->pDescription);
    }
}
inline void wait(ID3D12Fence* fence,UINT64 value) {
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    require(event!=nullptr,"fence event");
    const bool ok=SUCCEEDED(fence->SetEventOnCompletion(value,event)) && WaitForSingleObject(event,10000)==WAIT_OBJECT_0;
    CloseHandle(event);
    const auto completed=fence->GetCompletedValue();
    require(ok && completed!=UINT64_MAX && completed>=value,"GPU completion failed");
}
struct Gpu {
    ComPtr<ID3D12Device> d;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<List> cmd;
    ComPtr<ID3D12Fence> fence;
    UINT64 serial=0;
    Gpu() {
        debug();
        checked(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&d)));
        D3D12_COMMAND_QUEUE_DESC desc{};
        checked(d->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)));
        checked(d->CreateCommandAllocator(desc.Type,IID_PPV_ARGS(&allocator)));
        checked(d->CreateCommandList(0,desc.Type,allocator.Get(),nullptr,IID_PPV_ARGS(&cmd)));
        checked(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    }
    void run() {
        checked(cmd->Close());
        ID3D12CommandList* list=cmd.Get();
        queue->ExecuteCommandLists(1,&list);
        checked(queue->Signal(fence.Get(),++serial));
        wait(fence.Get(),serial);
        clean(d.Get());
        checked(allocator->Reset());
        checked(cmd->Reset(allocator.Get(),nullptr));
    }
    struct Transfer {
        Texture staging;
        D3D12_TEXTURE_COPY_LOCATION image{}, memory{};
        UINT64 bytes=0;
        Transfer(ID3D12Device* d,Resource* resource,D3D12_HEAP_TYPE type) {
            image.pResource=resource;
            memory.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            const auto desc=resource->GetDesc();
            d->GetCopyableFootprints(&desc,0,1,0,&memory.PlacedFootprint,nullptr,nullptr,&bytes);
            staging=buffer(d,bytes,type);
            memory.pResource=staging.Get();
        }
    };
    template<class Pixel> Texture input(Extent e,Pixel sample) {
        auto resource=texture(d.Get(),e);
        Transfer t(d.Get(),resource.Get(),D3D12_HEAP_TYPE_UPLOAD);
        void* data=nullptr;
        checked(t.staging->Map(0,nullptr,&data));
        for (UINT y=0;y<e.height;++y) {
            auto* dst=reinterpret_cast<HALF*>(static_cast<BYTE*>(data)+y*t.memory.PlacedFootprint.Footprint.RowPitch);
            for (UINT x=0;x<e.width;++x) {
                dst[x*4]=dst[x*4+1]=dst[x*4+2]=XMConvertFloatToHalf(sample(x,y));
                dst[x*4+3]=XMConvertFloatToHalf(1.f);
            }
        }
        t.staging->Unmap(0,nullptr);
        barrier(cmd.Get(),resource.Get(),{common,D3D12_RESOURCE_STATE_COPY_DEST});
        cmd->CopyTextureRegion(&t.image,0,0,0,&t.memory,nullptr);
        barrier(cmd.Get(),resource.Get(),{D3D12_RESOURCE_STATE_COPY_DEST,common});
        run();
        return resource;
    }
    template<class Pixel> std::vector<Pixel> read(Resource* resource) {
        Transfer t(d.Get(),resource,D3D12_HEAP_TYPE_READBACK);
        const auto e=size(resource);
        barrier(cmd.Get(),resource,{common,D3D12_RESOURCE_STATE_COPY_SOURCE});
        cmd->CopyTextureRegion(&t.memory,0,0,0,&t.image,nullptr);
        barrier(cmd.Get(),resource,{D3D12_RESOURCE_STATE_COPY_SOURCE,common});
        run();
        void* data=nullptr;
        checked(t.staging->Map(0,nullptr,&data));
        std::vector<Pixel> result(size_t(e.width)*e.height);
        for (UINT y=0;y<e.height;++y)
            std::memcpy(result.data()+y*e.width,static_cast<BYTE*>(data)+y*t.memory.PlacedFootprint.Footprint.RowPitch,e.width*sizeof(Pixel));
        t.staging->Unmap(0,nullptr);
        return result;
    }
};
using HalfPixel=std::array<HALF,4>;
}
