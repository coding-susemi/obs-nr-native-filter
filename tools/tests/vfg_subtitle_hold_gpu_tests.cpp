// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_subtitle_hold.h"
#include <d3d12sdklayers.h>
#include <DirectXPackedVector.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <vector>

using namespace nr::fg::vfg;
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT w = 320, h = 320;
using Image = std::vector<UINT>;
using Resource = ComPtr<ID3D12Resource>;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void check(HRESULT hr) { if (FAILED(hr)) throw std::system_error(hr,std::system_category()); }
UINT gray(UINT n) { return 0xff000000u | n * 0x10101; }
struct Device {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12InfoQueue> info;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
    HANDLE event{};
    Device()
    {
        ComPtr<ID3D12Debug> debug;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        debug->EnableDebugLayer();
        check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&dev)));
        check(dev.As(&info));
        D3D12_COMMAND_QUEUE_DESC q{};
        check(dev->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)));
        check(dev->CreateCommandAllocator(q.Type,IID_PPV_ARGS(&alloc)));
        check(dev->CreateCommandList(0,q.Type,alloc.Get(),nullptr,IID_PPV_ARGS(&cmd)));
        check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
        event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
        require(event != nullptr,"fence event");
    }
    ~Device() { CloseHandle(event); }
    void submit()
    {
        check(cmd->Close());
        ID3D12CommandList* lists[]{cmd.Get()};
        queue->ExecuteCommandLists(1,lists);
        check(queue->Signal(fence.Get(),++value));
        check(fence->SetEventOnCompletion(value,event));
        require(WaitForSingleObject(event,10000) == WAIT_OBJECT_0,"GPU timeout");
        check(dev->GetDeviceRemovedReason());
        check(alloc->Reset());
        check(cmd->Reset(alloc.Get(),nullptr));
    }
    Resource buffer(UINT bytes, D3D12_HEAP_TYPE type)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,0,bytes,1,1,1,DXGI_FORMAT_UNKNOWN,
            {1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR,D3D12_RESOURCE_FLAG_NONE};
        Resource r;
        check(dev->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,type == D3D12_HEAP_TYPE_UPLOAD ?
            D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&r)));
        return r;
    }
    Image transfer(ID3D12Resource* tex, const Image& data = {})
    {
        const auto desc = tex->GetDesc();
        const UINT tw = static_cast<UINT>(desc.Width);
        const UINT th = desc.Height;
        const auto fmt = desc.Format;
        const UINT bpp = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
        const UINT rowBytes = tw * bpp;
        const UINT pitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
            ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
        const UINT bytes = pitch * th;
        const UINT packedWords = (rowBytes * th) / 4u;
        auto staging = buffer(bytes, data.empty() ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD);
        D3D12_TEXTURE_COPY_LOCATION image{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION buf{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {0}};
        buf.PlacedFootprint.Footprint = {fmt, tw, th, 1, pitch};
        void* ptr{};
        if (!data.empty()) {
            require(data.size() == packedWords, "image size");
            check(staging->Map(0, nullptr, &ptr));
            auto* dstBytes = static_cast<uint8_t*>(ptr);
            const auto* srcBytes = reinterpret_cast<const uint8_t*>(data.data());
            for (UINT y = 0; y < th; ++y)
                std::memcpy(dstBytes + size_t(y) * pitch, srcBytes + size_t(y) * rowBytes, rowBytes);
            staging->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &b);
            cmd->CopyTextureRegion(&image, 0, 0, 0, &buf, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cmd->ResourceBarrier(1, &b);
            submit();
            return {};
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
        cmd->CopyTextureRegion(&buf, 0, 0, 0, &image, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1, &b);
        submit();
        check(staging->Map(0, nullptr, &ptr));
        Image result(packedWords);
        const auto* srcBytes = static_cast<const uint8_t*>(ptr);
        auto* dstBytes = reinterpret_cast<uint8_t*>(result.data());
        for (UINT y = 0; y < th; ++y)
            std::memcpy(dstBytes + size_t(y) * rowBytes, srcBytes + size_t(y) * pitch, rowBytes);
        staging->Unmap(0, nullptr);
        return result;
    }
    void verify()
    {
        cmd.Reset();
        alloc.Reset();
        queue.Reset();
        fence.Reset();
        ComPtr<ID3D12DebugDevice> debug;
        check(dev.As(&debug));
        check(debug->ReportLiveDeviceObjects(D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL));
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T n{};
            check(info->GetMessage(i,nullptr,&n));
            std::vector<BYTE> storage(n);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            check(info->GetMessage(i,msg,&n));
            require(msg->Severity > D3D12_MESSAGE_SEVERITY_ERROR,msg->pDescription);
            require(msg->ID != D3D12_MESSAGE_ID_LIVE_RESOURCE && msg->ID != D3D12_MESSAGE_ID_LIVE_QUERYHEAP &&
                msg->ID != D3D12_MESSAGE_ID_LIVE_MONITOREDFENCE, msg->pDescription);
        }
        std::puts("HUD live resources=0 queryHeaps=0 fences=0");
    }
};
struct Scene {
    Device& d;
    guards::Context pool;
    guards::Texture a, b, g;
    VfgHudLock lock;
    Scene(Device& device, DXGI_FORMAT fmt, VfgHudLock::Options options, UINT width = w, UINT height = h) : d(device),
        pool(d.dev.Get(), {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, fmt, {1, 0},
            D3D12_TEXTURE_LAYOUT_UNKNOWN, {}}),
        a(pool.make({width, height}, fmt)), b(pool.make({width, height}, fmt)), g(pool.make({width, height}, fmt)),
        lock(d.dev.Get(), a.get()->GetDesc(), options) {}
    VfgHudLock::Ticket prepare(unsigned bank, bool reset = false, bool hud = true, bool hudReset = false)
    {
        const auto ticket = lock.prepare(d.cmd.Get(), {bank, a.get(), b.get(), reset, hud, hudReset});
        d.submit();
        return ticket;
    }
    Image display(VfgHudLock::Ticket ticket, float phase, bool hud = true)
    {
        return d.transfer(lock.compose(d.cmd.Get(), ticket, {g.get(), phase, phase > 0.5f, hud}));
    }
    void release(VfgHudLock::Ticket ticket) { lock.retire(ticket, d.fence.Get(), d.value); }
};
void hud(Device& d)
{
    Scene s(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, true});
    // G exceeds the midpoint by 6. The 3 masked rows (two skirts,
    // one half-transparent bar) transmit 5/6 of that offset.
    d.transfer(s.g.get(), Image(w * h, gray(58)));
    for (UINT i = 0; i <= 13; ++i) {
        const auto bg = i % 2 ? 72u : 32u;
        Image frame(w * h, gray(bg));
        for (UINT x = 40; x < 120; ++x) {
            frame[30 * w + x] = gray(255);
            frame[38 * w + x] = gray(128 + bg / 2);
            for (UINT y = 80; y <= 90; ++y)
                frame[y * w + x] = gray(y == 80 || y == 90 || (i == 13 && y == 85) ? 255 : 20);
        }
        for (UINT y = 50; y <= 58; ++y)
            for (UINT x = 150; x <= 158; ++x) frame[y * w + x] = gray(220);
        d.transfer(s.b.get(), frame);
        const auto ticket = s.prepare(i % 2);
        if (i == 13) {
            const auto clean = d.transfer(s.lock.input(ticket, 1));
            require(clean[54*w+154] == gray(bg),"button closure");
            const auto out = s.display(ticket, 0.5f);
            UINT bad = 0;
            for (UINT x = 44; x < 116; ++x)
                bad += clean[38 * w + x] != gray(bg) || clean[30 * w + x] != gray(bg) ||
                    out[38 * w + x] != gray(159) || out[30 * w + x] != gray(255);
            require(!bad, "HUD/bar residual");
            require(out[85*w+70] == gray(20) && s.display(ticket,0.75f)[85*w+70] == gray(255),"dynamic rail");
        }
        s.release(ticket);
        std::swap(s.a, s.b);
    }
}
void movingWorld(Device& d)
{
    Scene s(d,DXGI_FORMAT_R10G10B10A2_UNORM,{true,true});
    const Image generated(w*h,0xc1234567u);
    d.transfer(s.g.get(),generated);
    for (UINT i = 0; i < 14; ++i) {
        Image world(w*h,0xc0000000u);
        for (UINT x = 70; x < 160; x += 9)
            for (UINT y = 269; y < 278; ++y)
                world[y*w+x+3*i] = 0xe0080200u;
        d.transfer(s.b.get(),world);
        const auto ticket = s.prepare(i%2);
        require(d.transfer(s.lock.input(ticket,1)) == world,"PQ world UI removed");
        require(s.display(ticket,0.75f) == generated,"PQ world UI over-mask");
        s.release(ticket);
        std::swap(s.a,s.b);
    }
}
void subtitles(Device& d)
{
    Scene s(d,DXGI_FORMAT_R8G8B8A8_UNORM,{true,true});
    const Image empty(w*h,gray(16));
    Image text = empty;
    for (UINT row : {265u,284u})
        for (UINT x = 88; x < 232; x += 12)
            for (UINT y = row; y < row+9; ++y)
                text[y*w+x] = text[y*w+x+1] = gray(255);
    for (auto* tex : {s.a.get(),s.b.get(),s.g.get()}) d.transfer(tex,empty);
    s.release(s.prepare(7));
    d.transfer(s.b.get(),text);
    const auto first = s.prepare(0);
    require(d.transfer(s.lock.input(first,1)) == empty,"multi-line residual");
    require(s.display(first,0.5f) == empty,"midpoint ghost");
    require(s.display(first,0.5001f) == text,"end snap");
    std::swap(s.a,s.b);
    const auto second = s.prepare(1);
    require(d.transfer(s.lock.input(second,0)) == text,"moving tentative subtitle not demoted");
    require(d.transfer(s.lock.input(first,1)) == empty && s.display(first,0.75f) == text,"bank 0 contaminated");
    s.release(second);
    s.lock.retire(first,d.fence.Get(),d.value+1);
    try { s.prepare(0); throw std::runtime_error("in-flight overwrite"); } catch (const std::logic_error&) {}
    d.submit();
    const auto reused = s.prepare(0,true);
    try { s.lock.input(first,1); throw std::runtime_error("stale ticket"); } catch (const std::logic_error&) {}
    try { s.lock.input(reused,2); throw std::runtime_error("bad endpoint"); } catch (const std::out_of_range&) {}
    s.release(reused);
}
void promotion(Device& d)
{
    Scene s(d,DXGI_FORMAT_R8G8B8A8_UNORM,{false,true});
    VfgHudLock::Ticket prior{};
    for (UINT i = 0; i < 3; ++i) {
        Image frame(w*h,gray(i == 1 ? 48 : 16));
        for (UINT y = 232; y < 241; ++y) frame[y*w+120] = gray(255);
        d.transfer(s.b.get(),frame);
        const auto ticket = s.prepare(i == 0 ? 7 : i-1);
        if (!i) s.release(ticket);
        if (i == 1) prior = ticket;
        if (i == 2) {
            require(d.transfer(s.lock.input(ticket,0))[236*w+120] == gray(48),"promotePrev missed older stroke");
            require(d.transfer(s.lock.input(prior,1))[236*w+120] == gray(255),"promotePrev changed prior ticket");
            s.release(prior);
            s.release(ticket);
        }
        std::swap(s.a,s.b);
    }
}
void scRgb(Device& d)
{
    Scene s(d,DXGI_FORMAT_R16G16B16A16_FLOAT,{true,true});
    Image hdr(w*h*2,0x40003c00u);
    d.transfer(s.b.get(),hdr);
    d.transfer(s.g.get(),hdr);
    const auto ticket = s.prepare(0);
    require(d.transfer(s.lock.input(ticket,1)) == hdr && s.display(ticket,0.5f) == hdr,"scRGB clipped");
    s.release(ticket);
}
void hudProtectCenterCrosshair(Device& d)
{
    // HudProtect fast-lock: crisp center reticle (including 1px center dot) locks within 3 frames
    // over a moving background (vs 7-12 frames previously) and immediately releases when gone.
    Scene s(d,DXGI_FORMAT_R8G8B8A8_UNORM,{true,false,false});
    const Image generated(w*h,gray(96));
    d.transfer(s.g.get(),generated);
    const UINT cx = w / 2, cy = h / 2;
    auto makeFrame = [&](UINT bg, bool showReticle) {
        Image frame(w*h,gray(bg));
        if (showReticle) frame[cy*w+cx] = gray(255); // isolated 1px center reticle dot
        return frame;
    };
    d.transfer(s.a.get(),makeFrame(30,true));
    for (UINT i = 0; i <= 2; ++i) {
        const UINT bg = (i % 2) ? 30u : 110u;
        d.transfer(s.b.get(),makeFrame(bg,true));
        const auto ticket = s.prepare(i % 2, i == 0);
        if (i == 2) {
            // By frame 2 after reset (3rd pair), center reticle is locked: inpainted in fgInput & preserved on compose.
            const auto fgIn = d.transfer(s.lock.input(ticket,1));
            const auto out = s.display(ticket,0.5f);
            require(fgIn[cy*w+cx] != gray(255),"HudProtect center reticle not inpainted out of FG input");
            require(out[cy*w+cx] == gray(255),"HudProtect center reticle not preserved on generated frame");
            require(out[20*w+20] == gray(96),"HudProtect touched moving background outside reticle");
        }
        s.release(ticket);
        std::swap(s.a,s.b);
    }
    // Disappear on next frame: must release immediately with zero ghosting.
    d.transfer(s.b.get(),makeFrame(110,false));
    const auto gone = s.prepare(1,false);
    require(s.display(gone,0.5f)[cy*w+cx] == gray(96),"HudProtect reticle ghosted after disappearing");
    s.release(gone);
}
void dynamicHudToggle(Device& d)
{
    // Verify dynamicHud=false skips dynamic rail locking, while hud=false + dynamicHud=true still locks dynamic rails.
    // Use a 20px-tall rail (y=80..100, center y=90) so static enclosed-interior dilation does not touch y=90.
    const Image generated(w*h,gray(90));
    auto runRail = [&](VfgHudLock::Options opts) {
        Scene s(d,DXGI_FORMAT_R8G8B8A8_UNORM,opts);
        d.transfer(s.g.get(),generated);
        UINT outMid = 0;
        for (UINT i = 0; i <= 13; ++i) {
            const auto bg = i % 2 ? 72u : 32u;
            Image frame(w*h,gray(bg));
            for (UINT x = 40; x < 120; ++x)
                for (UINT y = 80; y <= 100; ++y)
                    frame[y*w+x] = gray(y == 80 || y == 100 || (i == 13 && y == 90) ? 255 : 20);
            d.transfer(s.b.get(),frame);
            const auto ticket = s.prepare(i % 2);
            if (i == 13) outMid = s.display(ticket,0.75f)[90*w+70];
            s.release(ticket);
            std::swap(s.a,s.b);
        }
        return outMid;
    };
    require(runRail({true,false,false}) == gray(90),"dynamicHud=false still overwrote dynamic rail");
    require(runRail({false,false,true}) == gray(255),"hud=false + dynamicHud=true failed to protect dynamic rail");
}
}
#include "vfg_hud_vfg_mode_tests.h"
int main()
{
    try {
        Device d;
        hud(d);
        movingWorld(d);
        subtitles(d);
        promotion(d);
        scRgb(d);
        hudProtectCenterCrosshair(d);
        dynamicHudToggle(d);
        vfgFixedHudStrokesForFormat(d, DXGI_FORMAT_R8G8B8A8_UNORM, "SDR");
        vfgFixedHudStrokesForFormat(d, DXGI_FORMAT_R10G10B10A2_UNORM, "PQ");
        vfgFixedHudStrokesForFormat(d, DXGI_FORMAT_R16G16B16A16_FLOAT, "scRGB");
        vfgClosedMovingMinimap(d);
        vfgPanelPhases(d, DXGI_FORMAT_R8G8B8A8_UNORM, "SDR");
        vfgPanelPhases(d, DXGI_FORMAT_R10G10B10A2_UNORM, "PQ");
        vfgPanelPhases(d, DXGI_FORMAT_R16G16B16A16_FLOAT, "scRGB");
        vfgHudCost1080p(d);
        vfgEscapedHudSamplesAndToggle(d);
        vfgNegativeControlsAndBankIsolation(d);
        standingStillDecayInpaint(d);
        d.verify();
        std::puts("PASS debugErrors=0 HUD/bar residual=0 multi-line ghost=0 snap=.5001 PQ overmask=0 promotePrev isolated scRGB exact hudProtectCenter=fast dynamicHudToggle=ok vfgPair=SDR/PQ/scRGB vfgHigh2xMinimap=ok escapedSamples=ok negControls=ok inpaintDecay=ok");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"FAIL: %s\n",e.what());
        return 1;
    }
}
