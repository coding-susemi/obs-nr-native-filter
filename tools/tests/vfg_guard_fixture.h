// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../fg-presenter/vfg_gpu.h"
#include "../fg-presenter/vfg_fence_wait.h"
#include <d3d12sdklayers.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace guard_test {
using namespace nr::fg::vfg;
using Image = std::vector<UINT>;
inline void expect(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
inline Session settings(LUID adapter, UINT width, UINT height)
{
    Session s{};
    s.width = width;
    s.height = height;
    s.adapter = adapter;
    s.gpuShotChange = 1;
    s.multiplier = 4;
    s.subtitleHold = 1;
    s.hudLock = 1;
    return s;
}

struct Device {
    Gpu gpu;
    ComPtr<ID3D12Fence> fence;
    Handle event;
    UINT64 value{};
    explicit Device(const Session& s, HWND window = nullptr) : gpu(s, window, s.multiplier, window != nullptr)
    {
        gpu.configure_guards(s, false);
        check(gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fixture fence");
        event.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        expect(event.h != nullptr, "fixture event");
    }
    void drain()
    {
        check(gpu.drawQueue->Signal(fence.Get(), ++value), "fixture signal");
        check(fence->SetEventOnCompletion(value, event.h), "fixture arm");
        expect(wait_for_fence_event({gpu.d3d_device(), fence.Get(), event.h, value, 15000}) == WAIT_OBJECT_0,
            "fixture timeout");
    }
    void draw(const auto& action)
    {
        expect(gpu.record_draw(action) != 0, "draw unavailable");
        drain();
    }
    Gpu::CompareResult compare(unsigned a, unsigned b)
    {
        Handle ready;
        ready.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        expect(ready.h && gpu.begin_compare(a, b, ready.h, 0, 0), "compare submission");
        drain();
        return gpu.compare_result().value();
    }
    Image transfer(ID3D12Resource* image, const Image& data = {})
    {
        const auto desc = image->GetDesc();
        const UINT pitch = static_cast<UINT>(desc.Width) * (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4);
        const UINT bytes = pitch * desc.Height;
        const bool upload = !data.empty();
        const D3D12_HEAP_PROPERTIES heap{upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ComPtr<ID3D12Resource> staging;
        check(gpu.d3d_device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&staging)), "staging");
        void* mapped{};
        if (upload) {
            expect(data.size() * 4 == bytes, "upload size");
            check(staging->Map(0, nullptr, &mapped), "upload map");
            std::memcpy(mapped, data.data(), bytes);
            staging->Unmap(0, nullptr);
        }
        draw([&](auto* cmd) {
            D3D12_TEXTURE_COPY_LOCATION tex{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION buf{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {0}};
            buf.PlacedFootprint.Footprint = {desc.Format, static_cast<UINT>(desc.Width), desc.Height, 1, pitch};
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {image, 0, D3D12_RESOURCE_STATE_COMMON,
                upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE};
            cmd->ResourceBarrier(1, &b);
            cmd->CopyTextureRegion(upload ? &tex : &buf, 0, 0, 0, upload ? &buf : &tex, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cmd->ResourceBarrier(1, &b);
        });
        if (upload) return {};
        Image out(bytes / 4);
        check(staging->Map(0, nullptr, &mapped), "readback map");
        std::memcpy(out.data(), mapped, bytes);
        staging->Unmap(0, nullptr);
        return out;
    }
    void verify()
    {
        drain();
        ComPtr<ID3D12InfoQueue> info;
        check(gpu.d3d_device()->QueryInterface(IID_PPV_ARGS(&info)), "debug layer missing");
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T n{};
            check(info->GetMessage(i, nullptr, &n), "message size");
            std::vector<BYTE> storage(n);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            check(info->GetMessage(i, msg, &n), "debug message");
            expect(msg->Severity > D3D12_MESSAGE_SEVERITY_ERROR, msg->pDescription);
        }
    }
};

inline void check_release(ID3D12DebugDevice* debug)
{
    ComPtr<ID3D12InfoQueue> info;
    check(debug->QueryInterface(IID_PPV_ARGS(&info)), "live info queue");
    check(debug->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL), "live objects");
    for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
        SIZE_T n{};
        check(info->GetMessage(i, nullptr, &n), "live message size");
        std::vector<BYTE> storage(n);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        check(info->GetMessage(i, msg, &n), "live message");
        expect(msg->Severity > D3D12_MESSAGE_SEVERITY_ERROR && msg->ID != D3D12_MESSAGE_ID_LIVE_RESOURCE &&
            msg->ID != D3D12_MESSAGE_ID_LIVE_MONITOREDFENCE, msg->pDescription);
    }
    std::puts("live resources=0 fences=0");
}

inline void bright_cut(LUID adapter)
{
    auto s = settings(adapter, 64, 36);
    s.shapeFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    Device d(s);
    for (unsigned i = 0; i < 3; ++i) {
        const UINT half = i == 0 ? 0x4000u : i == 1 ? 0x4800u : 0x4801u;
        d.transfer(d.gpu.rawInput[i].Get(), Image(64 * 36 * 2, half * 0x10001u));
    }
    const auto cut = d.compare(0, 1), smallStep = d.compare(1, 2);
    expect(cut.cut && !cut.flash && !smallStep.same && !smallStep.cut, "scRGB histogram clipping");
    std::puts("scRGB FP16 2->8 cut=1 8->8.0078125 cut=0");
}
}
