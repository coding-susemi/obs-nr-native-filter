// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_guard_fixture.h"
#include "vfg_gpu_present.h"
#include <DirectXPackedVector.h>

void hdr_bypass(LUID, wchar_t**);

namespace {
using namespace guard_test;
constexpr UINT w = 320, h = 320;
constexpr UINT white = 0x4000; // FP16 2.0, 160 cd/m².
constexpr UINT pqWhite = 0xe398e639; // ST 2084(160/10000) = code 569.
constexpr UINT black = 0xc0000000;
constexpr UINT hud = 30*w+80, subtitle = 265*w+88;

Session hdr(LUID adapter, bool linear)
{
    auto s = settings(adapter,w,h);
    s.shapeFormat = linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    s.shapeColorSpace = linear ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 :
        DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    return s;
}

void gray(Image& image, unsigned i, UINT half)
{
    image[i*2] = half * 0x10001u;
    image[i*2+1] = 0x3c000000u | half;
}

Image solid(UINT half)
{
    Image image(w*h*2);
    for (unsigned i = 0; i < w*h; ++i) gray(image, i, half);
    return image;
}

void guarded_frames(LUID adapter, Backend backend)
{
    auto s = hdr(adapter,true);
    s.backend = backend;
    s.fgAntiFlicker = 1;
    Device d(s);
    auto& gpu = d.gpu;
    gpu.configure_guards(s, backend == Backend::NativeVfg);
    const auto upload = [&](unsigned i, const Image& data) {
        gpu.prepare_input(i);
        d.transfer(gpu.rawInput[i].Get(),data);
    };
    upload(1,solid(0));
    Image previous;
    for (unsigned i = 0; i <= 13; ++i) {
        // PQ codes 206 and 141: enough local motion for HUD proof (> .055)
        // but below the global histogram cut threshold (.08).
        auto image = solid(i % 2 ? 0x2800 : 0x2100);
        for (unsigned x = 40; x < 120; ++x) gray(image,30*w+x,white);
        if (i == 13) {
            for (unsigned row : {265u,284u})
                for (unsigned x = 88; x < 232; x += 12)
                    for (unsigned y = row; y < row+9; ++y) {
                        gray(image,y*w+x,white);
                        gray(image,y*w+x+1,white);
                    }
        }
        const unsigned a = 1-i%2, b = i%2;
        upload(b,image);
        const auto change = d.compare(a,b);
        FgPairDesc pair{gpu.rawInput[a].Get(),gpu.rawInput[b].Get(),i+1,i+2,4,false};
        pair.reservedBank = 0;
        expect(gpu.prepare_pair(pair,{a,b,false,true}),"pre-FG admission");
        d.drain();
        expect(pair.currTex->GetDesc().Format == DXGI_FORMAT_R10G10B10A2_UNORM,"DML expected PQ R10");
        if (i == 13) {
            expect(!change.same && !change.cut,"subtitle entry misclassified");
            const auto clean = d.transfer(pair.currTex);
            std::printf("PQ input background=%08x hud=%08x subtitle=%08x\n",clean[0],clean[hud],clean[subtitle]);
            // Veyra 2.2.6 VfgPair keeps PQ HUD intact in VFG inputs while SubtitleHold still inpaints subtitles.
            if (backend == Backend::NativeVfg)
                expect(clean[hud] == pqWhite && clean[subtitle] == clean[0],"PQ intact HUD / subtitle inpaint mismatch");
            else
                expect(clean[hud] == clean[0] && clean[subtitle] == clean[0],"PQ inpaint missing");
            expect(d.transfer(gpu.rawInput[a].Get()) == previous && d.transfer(gpu.rawInput[b].Get()) == image,
                "preprocessing modified scRGB originals");
            auto* generated = gpu.syntheticTex.front().Get();
            d.transfer(generated,Image(w*h,black));
            ID3D12Resource* restored{};
            d.draw([&](auto* cmd) {
                restored = gpu.record_synthetic_display(cmd,{generated,[](auto*){},a,b,true,0,true,2,0});
            });
            const auto pq = d.transfer(generated);
            const auto linear = d.transfer(restored);
            std::printf("non-cut PQ hud=%08x subtitle=%08x scRGB=%08x/%08x\n",
                pq[hud],pq[subtitle],linear[2*hud],linear[2*subtitle]);
            for (const auto pixel : {hud,subtitle}) {
                expect(pq[pixel] == pqWhite,"PQ protected white");
                expect(linear[2*pixel] == 0x40004000 && linear[2*pixel+1] == 0x3c004000,"scRGB restored white");
            }
        }
        gpu.retire_guards(0,{d.fence.Get(),d.value});
        previous = std::move(image);
    }
    d.verify();
}

void cut(LUID adapter)
{
    auto s = hdr(adapter,true);
    s.subtitleHold = 0;
    Device d(s);
    auto& gpu = d.gpu;
    const auto bright = solid(white);
    d.transfer(gpu.rawInput[0].Get(),solid(0));
    d.transfer(gpu.rawInput[1].Get(),bright);
    d.transfer(gpu.rawInput[2].Get(),solid(0x4400));
    // 160->320 nits differs by 74/1023 in PQ, but 0.133 in the old
    // raw scRGB histogram. Only PQ keeps this below the cut threshold.
    expect(!d.compare(1,2).cut,"shot detector did not use PQ");
    const auto change = d.compare(0,1);
    expect(change.cut && !change.flash && !change.same,"automatic HDR cut");
    FgPairDesc pair{gpu.rawInput[0].Get(),gpu.rawInput[1].Get(),1,2,2,false};
    pair.reservedBank = 0;
    expect(gpu.prepare_pair(pair,{0,1,false,false}),"unguarded PQ admission");
    d.drain();
    const Image expected(w*h,pqWhite);
    expect(d.transfer(pair.currTex) == expected,"unguarded PQ input");
    auto* generated = gpu.syntheticTex.front().Get();
    d.transfer(generated,Image(w*h,black));
    ID3D12Resource* display{};
    d.draw([&](auto* cmd) {
        display = gpu.record_synthetic_display(cmd,{generated,[](auto*){},0,1,true,change.parity,false,0});
    });
    expect(d.transfer(generated) == expected && d.transfer(display) == bright,"cut not exact in both encodings");
    d.transfer(generated,Image(w*h,0xdf17c5f1)); // 80 nits: neither endpoint.
    d.draw([&](auto* cmd) {
        display = gpu.record_synthetic_display(cmd,{generated,[](auto*){},0,1,false,0,false,0});
    });
    const auto decoded = d.transfer(display);
    const float level = DirectX::PackedVector::XMConvertHalfToFloat(static_cast<uint16_t>(decoded[0]));
    expect(std::abs(level-1.f) < .006f,"generated PQ pixel was not decoded to scRGB");
    d.verify();
    std::puts("automatic cut=1 raw FP16 and PQ cutMAD=0");
}

void presentation(LUID adapter, bool linear)
{
    auto s = hdr(adapter,linear);
    s.multiplier = 1;
    const std::unique_ptr<HWND__,decltype(&DestroyWindow)> window(
        CreateWindowW(L"STATIC",L"",WS_POPUP,0,0,w,h,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr),DestroyWindow);
    expect(bool(window),"hidden swapchain window");
    Device d(s,window.get());
    auto& gpu = d.gpu;
    PresentBlit blit(gpu);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    check(gpu.swapchain()->GetDesc1(&desc),"swapchain descriptor");
    expect(static_cast<UINT>(desc.Format) == s.shapeFormat && blit.source,"HDR swapchain encoding");
    const UINT halfWhite = 0x80808080;
    gpu.set_hud(1,0,1,1,&halfWhite);
    const auto original = linear ? solid(white) : Image(w*h,pqWhite);
    d.transfer(gpu.rawInput[0].Get(),original);
    ComPtr<ID3D12Resource> target;
    check(gpu.swapchain()->GetBuffer(gpu.swapchain()->GetCurrentBackBufferIndex(),IID_PPV_ARGS(&target)),"buffer");
    expect(blit.acquire(clock_ns()+500'000'000),"frame latency");
    d.draw([&](auto* cmd) {
        gpu.record_present_copy(cmd,{gpu.rawInput[0].Get(),blit.source.Get()});
        blit.record(cmd,gpu.swapchain());
    });
    const auto pixels = d.transfer(target.Get());
    const float level = linear ? DirectX::PackedVector::XMConvertHalfToFloat(static_cast<uint16_t>(pixels[0])) :
        static_cast<float>(pixels[0]&1023u);
    std::printf("swapchain fmt=%u cs=%u overlay=%.4f\n",s.shapeFormat,s.shapeColorSpace,level);
    expect(std::abs(level-(linear ? 2.2698f : 582.f)) < (linear ? .002f : 1.1f),"linear overlay blend");
    expect(std::equal(pixels.begin()+(linear ? 2 : 1),pixels.end(),original.begin()+(linear ? 2 : 1)),
        "untouched blit pixels changed");
    blit.flip(gpu.swapchain());
    d.verify();
}
}

int wmain(int argc, wchar_t** argv)
{
    try {
        expect(argc == 3,"presenter and scratch paths");
        ComPtr<ID3D12Debug> layer;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)),"D3D12 debug layer");
        layer->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"factory");
        DXGI_ADAPTER_DESC1 desc{};
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            check(factory->EnumAdapters1(i,&adapter),"NVIDIA adapter required");
            check(adapter->GetDesc1(&desc),"adapter");
            if (desc.VendorId == 0x10de) break;
        }
        std::printf("adapter=%ls\n",desc.Description);
        ComPtr<ID3D12DebugDevice> debug;
        {
            Device owner(hdr(desc.AdapterLuid,true));
            check(owner.gpu.d3d_device()->QueryInterface(IID_PPV_ARGS(&debug)),"debug device");
            guarded_frames(desc.AdapterLuid, Backend::NativeVfg);
            guarded_frames(desc.AdapterLuid, Backend::RifeTrt);
            cut(desc.AdapterLuid);
            for (bool linear : {false,true}) presentation(desc.AdapterLuid,linear);
            owner.verify();
        }
        check_release(debug.Get());
        hdr_bypass(desc.AdapterLuid,argv);
        std::puts("PASS HDR D3D12 debugErrors=0 liveResources=0 liveFences=0");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"FAIL: %s\n",e.what());
        return 1;
    }
}
