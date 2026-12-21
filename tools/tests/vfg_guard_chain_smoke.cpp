// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_guard_fixture.h"
#include "rife_trt_backend.h"

namespace {
using namespace guard_test;
using namespace nr::fg::vfg;
constexpr UINT w = 320, h = 320;
UINT gray(UINT v) { return 0xff000000u | v * 0x10101u; }

// Exercise the presenter's actual admission and subframe indexing, without
// asking a provider to synthesize images or support a particular model tier.
void panel_routes(LUID adapter)
{
    constexpr UINT width = 768, height = 451;
    const auto endpoint = [](UINT bg, UINT marker) {
        Image image(width * height, gray(bg));
        for (UINT y = 337; y <= 429; ++y)
            for (UINT x = 24; x <= 176; ++x)
                image[y * width + x] = gray(x == 24 || x == 176 || y == 337 || y == 429 ? 242 : 96);
        for (UINT y = 426; y <= 432; ++y)
            for (UINT x = marker - 3; x <= marker + 3; ++x)
                image[y * width + x] = gray(5);
        return image;
    };
    const auto a = endpoint(160, 70), b = endpoint(190, 82);
    const Image generated(width * height, gray(128));
    ComPtr<ID3D12DebugDevice> debug;
    for (const auto backend : {Backend::NativeVfg, Backend::DlssG})
    for (bool dml : {false, true})
    for (UINT quality = 0; quality < vfg_quality_count; ++quality)
    for (UINT mult : {2u, 3u, 4u}) {
        auto s = settings(adapter, width, height);
        s.multiplier = mult;
        s.quality = quality;
        s.backend = backend;
        s.subtitleHold = 0;
        if (backend == Backend::DlssG)
            s.dlssgState = static_cast<LONG>(dml ? DlssgState::FallbackDml : DlssgState::FallbackCuda);
        Device d(s);
        auto& gpu = d.gpu;
        gpu.configure_guards(s, dml);
        if (!debug) check(gpu.d3d_device()->QueryInterface(IID_PPV_ARGS(&debug)), "panel debug");
        auto* g = gpu.syntheticTex.front().Get();
        d.transfer(gpu.rawInput[0].Get(), a);
        d.transfer(gpu.rawInput[1].Get(), b);
        d.transfer(g, generated);
        FgPairDesc pair{gpu.rawInput[0].Get(), gpu.rawInput[1].Get(), 1, 2, mult, false};
        pair.reservedBank = 0;
        expect(gpu.prepare_pair(pair, {0, 1, true, true}), "panel reset");
        d.drain();
        gpu.retire_guards(0, {d.fence.Get(), d.value});
        expect(gpu.prepare_pair(pair, {0, 1, false, true}), "panel admission");
        for (UINT sub = 1; sub < mult; ++sub) {
            ID3D12Resource* result{};
            d.draw([&](auto* cmd) {
                result = gpu.record_synthetic_display(cmd, {g, [](auto*) {}, 0, 1, false, 0, true, sub - 1, 0});
            });
            const auto pixels = d.transfer(result);
            const UINT center = 70 + 12 * sub / mult;
            for (UINT x = 66; x <= 86; ++x)
                expect(pixels[429 * width + x] == gray(x >= center - 3 && x <= center + 3 ? 5 : 242),
                    "guard route froze or lost moving panel marker");
        }
        gpu.retire_guards(0, {d.fence.Get(), d.value});
        d.verify();
    }
    check_release(debug.Get());
    std::puts("PASS panel routes: native + DLSS-G fallback, CUDA/DML, all qualities, 2x/3x/4x");
}

void dml_border(LUID adapter)
{
    auto s = settings(adapter, w, h);
    s.subtitleHold = s.hudLock = 0;
    s.borderGuard = 1;
    Device d(s);
    auto& gpu = d.gpu;
    gpu.configure_guards(s, true);
    d.transfer(gpu.rawInput[0].Get(), Image(w*h, gray(96)));
    d.transfer(gpu.rawInput[1].Get(), Image(w*h, gray(160)));
    auto desc = gpu.rawInput[0]->GetDesc();
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> motion;
    check(gpu.d3d_device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motion)), "NR guide");
    d.transfer(motion.Get(), Image(w*h, 0x0000cc00u)); // (-16, 0) in half precision
    const Image dark(w*h, gray(8));
    for (unsigned pass : {0u, 1u, 2u}) {
        FgPairDesc pair{gpu.rawInput[0].Get(), gpu.rawInput[1].Get(), 1, 2, 2, false};
        pair.reservedBank = 0;
        pair.flow = {motion.Get(), w, h, 1, 1, nr::fg::ipc::FlowOwner::NrOwned,
            nr::fg::ipc::FlowProvenance::Valid};
        pair.shotCut = pass == 1;
        if (pass == 2) pair.flow = {};
        auto* generated = gpu.syntheticTex.front().Get();
        d.transfer(generated, dark);
        expect(gpu.prepare_pair(pair, {0, 1, false, false}), "DML border pair");
        ID3D12Resource* result{};
        d.draw([&](auto* cmd) {
            result = gpu.record_synthetic_display(cmd, {generated, [](auto*) {}, 0, 1, false, 0, false, 0});
        });
        const auto pixels = d.transfer(result);
        if (pair.shotCut) expect(pixels == dark, "cut must not reuse border history");
        else {
            expect((pixels[h/2*w+4] & 255u) > 80, "DML border must repair a dark edge");
            expect(pixels[h/2*w+w/2] == gray(8), "DML border changed the center");
        }
        gpu.retire_guards(0, {d.fence.Get(), d.value});
    }
    d.verify();
    std::puts("PASS DML guard chain: NR guide, cut bypass, local FastFlow");
}

void hud_off_keeps_subtitles(LUID adapter)
{
    Device d(settings(adapter, w, h));
    auto& gpu = d.gpu;
    const Image blank(w*h, gray(16));
    Image text = blank;
    for (UINT row : {265u,284u})
        for (UINT x = 88; x < 232; x += 12)
            for (UINT y = row; y < row+9; ++y)
                text[y*w+x] = text[y*w+x+1] = gray(255);
    auto next = text;
    next[0] = gray(48); // A unique frame, with the same outlined subtitle.
    d.transfer(gpu.rawInput[0].Get(), blank);
    d.transfer(gpu.rawInput[1].Get(), blank);
    d.transfer(gpu.rawInput[2].Get(), text);
    d.transfer(gpu.rawInput[3].Get(), next);
    const auto prepare = [&](UINT i, bool hud, bool hudReset) {
        gpu.sync_hud_lock(hud);
        FgPairDesc pair{gpu.rawInput[i].Get(), gpu.rawInput[i+1].Get(), i+1, i+2, 2, false};
        pair.reservedBank = i;
        expect(gpu.prepare_pair(pair, {i, i+1, hudReset, hud}), "subtitle admission");
        d.drain();
        return pair;
    };
    prepare(0, true, true);
    gpu.retire_guards(0, {d.fence.Get(), d.value});
    const auto first = prepare(1, true, false);
    expect(d.transfer(first.currTex) == blank, "tentative subtitle not inpainted");
    gpu.retire_guards(1, {d.fence.Get(), d.value});
    const auto transition = d.compare(2, 3);
    expect(!transition.same && !transition.cut, "HUD transition must be unique and non-cut");
    const auto held = prepare(2, false, true);
    const auto prev = d.transfer(held.prevTex), curr = d.transfer(held.currTex);
    std::printf("HUD on->off subtitle prev=%08x curr=%08x\n", prev[265*w+88], curr[265*w+88]);
    auto expected = blank;
    expected[0] = next[0];
    expect(prev == blank && curr == expected, "HUD disable discarded subtitle history");
    auto* generated = gpu.syntheticTex.front().Get();
    d.transfer(generated, blank);
    ID3D12Resource* out{};
    d.draw([&](auto* cmd) {
        out = gpu.record_synthetic_display(cmd, {generated, [](auto*) {}, 2, 3, true, 0, false, 0, 2});
    });
    expect(d.transfer(out) == text, "confirmed subtitle missing with HUD off");
    gpu.retire_guards(2, {d.fence.Get(), d.value});
    d.verify();
    std::puts("HUD on->off non-cut subtitle continuity: both inputs inpainted, midpoint restored PASS");
}

void retention(LUID adapter, Backend backend)
{
    auto s = settings(adapter, w, h);
    s.backend = backend;
    Device d(s);
    auto& gpu = d.gpu;
    auto* generated = gpu.syntheticTex[0].Get();
    d.transfer(generated, Image(w*h, gray(58)));
    const auto prepare = [&](UINT bank, UINT a, UINT b) {
        FgPairDesc pair{gpu.rawInput[a].Get(), gpu.rawInput[b].Get(), 1, 2, 4, false};
        pair.reservedBank = bank;
        expect(gpu.prepare_pair(pair, {a, b, false, true}), "guard admission");
        d.drain();
        return pair;
    };
    const auto display = [&](bool cut) {
        ID3D12Resource* result{};
        d.draw([&](auto* cmd) {
            result = gpu.record_synthetic_display(cmd, {generated, [](auto*) {}, 0, 1, cut, 0, true, 2, 0});
        });
        return d.transfer(result);
    };
    Image b;
    d.transfer(gpu.rawInput[1].Get(), Image(w*h, gray(16)));
    for (UINT i = 0; i <= 13; ++i) {
        // The subtitle detector requires a dark outline (luma <= .28).
        b.assign(w*h, gray(i%2 ? 64 : 32));
        for (UINT x = 40; x < 120; ++x) b[30*w+x] = gray(255);
        if (i == 13) {
            for (UINT row : {265u,284u})
                for (UINT x = 88; x < 232; x += 12)
                    for (UINT y = row; y < row+9; ++y)
                        b[y*w+x] = b[y*w+x+1] = gray(255);
        }
        d.transfer(gpu.rawInput[i%2].Get(), b);
        if (i == 13) break;
        prepare(7, 1-i%2, i%2);
        gpu.retire_guards(7, {d.fence.Get(), d.value});
    }
    auto* original = gpu.rawInput[0].Get();
    const auto a = d.transfer(original);
    d.draw([&](auto* cmd) { gpu.record_present_copy(cmd, {original, gpu.rawInput[3].Get()}); });
    expect(d.transfer(gpu.rawInput[3].Get()) == a, "first original changed");
    const auto ab = prepare(0, 0, 1);
    auto clean = d.transfer(ab.currTex);
    std::printf("clean hud=%08x subtitle=%08x\n", clean[30*w+80], clean[265*w+88]);
    // Veyra 2.2.6 VfgPair keeps fixed HUD intact in VFG inputs while SubtitleHold still inpaints subtitles.
    if (backend == Backend::NativeVfg)
        expect(clean[30*w+80] == gray(255) && clean[265*w+88] == gray(64), "VFG intact HUD / subtitle inpaint mismatch");
    else
        expect(clean[30*w+80] == gray(64) && clean[265*w+88] == gray(64), "inpaint missing");
    const auto before = display(false);
    expect(before[30*w+80] == gray(255) && before[265*w+88] == gray(255), "held pixels missing");
    d.transfer(gpu.rawInput[2].Get(), Image(w*h, gray(16)));
    prepare(1, 1, 2);
    expect(display(false) == before && d.transfer(ab.currTex) == clean, "B/C contaminated A/B");
    gpu.retire_guards(1, {d.fence.Get(), d.value});
    d.transfer(gpu.rawInput[2].Get(), b);
    const auto changed = d.compare(0, 1);
    const auto duplicate = d.compare(1, 2);
    expect(!changed.same && duplicate.same && !duplicate.cut, "A B B duplicate classification");
    expect(d.compare(0, 1).cut && display(true) == b, "raw B cut overwrite");
    gpu.retire_guards(0, {d.fence.Get(), d.value});
    const UINT halfRed = 0x80000080u;
    gpu.set_hud(1, 0, 1, 1, &halfRed);
    d.draw([&](auto* cmd) { gpu.record_present_copy(cmd, {original, gpu.rawInput[3].Get()}); });
    auto overlay = d.transfer(gpu.rawInput[3].Get());
    expect(overlay[0] == 0xff101090u && overlay[1] == a[1], "premultiplied overlay");
    d.verify();
    std::puts("bank7->0 A/B retained through B/C: HUD+subtitle bit-identical; first=A repeat=1 cut=B overlay PASS");
}

ComPtr<ID3D12DebugDevice> rife(LUID adapter, const char* engines, const char* runtime)
{
    auto s = settings(adapter, 1920, 1080);
    s.backend = Backend::RifeTrt;
    s.rifeFlowMode = 1;
    s.multiplier = 2;
    s.fgAntiFlicker = s.borderGuard = 1;
    Device d(s);
    auto& gpu = d.gpu;
    RifeTrtBackend backend(gpu, s, engines, runtime, stdout);
    expect(!backend.faulted(), backend.last_error().c_str());
    Image a(s.width*s.height, gray(16)), b = a;
    for (UINT y = 480; y < 585; ++y)
        for (UINT x = 395; x < 500; ++x) {
            a[y*s.width+x] = gray(255);
            b[y*s.width+x+16] = gray(255);
        }
    d.transfer(gpu.rawInput[0].Get(), a);
    d.transfer(gpu.rawInput[1].Get(), b);
    for (UINT i = 0; i < 8; ++i)
        expect(backend.try_reserve_bank() == i, "missing or duplicate reservation");
    expect(!backend.try_reserve_bank(), "ninth reservation");
    ComPtr<ID3D12Fence> gate;
    check(gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "gate");
    for (UINT bank : {7u, 0u}) {
        FgPairDesc pair{gpu.rawInput[0].Get(), gpu.rawInput[1].Get(), 1, 2, 2, false};
        pair.reservedBank = bank;
        expect(gpu.prepare_pair(pair, {0,1,true,true}), "RIFE prepare");
        expect(pair.prevTex != gpu.rawInput[0].Get() && pair.currTex != gpu.rawInput[1].Get(),
            "RIFE raw input alias");
        const auto t = backend.try_submit_pair(pair, 0, 1);
        expect(t && t->slotParity == bank && t->lastSubmittedSub == 1, "RIFE reservation");
        backend.synchronize();
        expect(backend.subframe_ready(*t, 1), "RIFE subframe");
        auto* generated = gpu.syntheticTex[0].Get();
        ID3D12Resource* result{};
        d.draw([&](auto* cmd) {
            result = gpu.record_synthetic_display(cmd, {generated, [&](auto* list) {
                backend.resolve_subframe(list, *t, generated, 1);
            }, 0, 1, false, 0, true, 0, bank});
        });
        const auto frame = d.transfer(result);
        double sum{}, mass{};
        for (UINT y = 0; y < s.height; ++y)
            for (UINT x = 0; x < s.width; ++x)
                if ((frame[y*s.width+x] & 255) > 127) { sum += x + .5; ++mass; }
        expect(mass > 5000 && std::abs(sum / mass - 455.5) < 3, "RIFE midpoint centroid");
        const UINT64 point = bank == 7 ? 1 : 2;
        gpu.retire_guards(bank, {gate.Get(), point});
        backend.retire_pair(*t, gate.Get(), point);
        expect(!backend.try_reserve_bank() && !backend.retired_work_complete(*t), "early reuse");
        check(gate->Signal(point), "gate release");
        expect(backend.retired_work_complete(*t) && backend.try_reserve_bank() == bank, "late reuse");
        std::printf("RIFE 2x bank=%u centroid=%.3f fence blocked/released\n", bank, sum / mass);
    }
    for (UINT i = 0; i < 8; ++i) backend.release_reserved_bank(i);
    expect(backend.close(), "RIFE drain");
    d.verify();
    std::puts("interpolated=2 full=8 wrap=7->0");
    ComPtr<ID3D12DebugDevice> debug;
    check(gpu.d3d_device()->QueryInterface(IID_PPV_ARGS(&debug)), "debug device");
    return debug;
}

LUID nvidia()
{
    ComPtr<IDXGIFactory1> factory;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI");
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        check(factory->EnumAdapters1(i, &adapter), "NVIDIA adapter required");
        DXGI_ADAPTER_DESC1 desc{};
        check(adapter->GetDesc1(&desc), "adapter");
        if (desc.VendorId == 0x10de) {
            std::printf("adapter=%ls\n", desc.Description);
            return desc.AdapterLuid;
        }
    }
}
}

int main(int argc, char** argv)
{
    try {
        guard_test::expect(argc == 3, "engine and runtime directories");
        Microsoft::WRL::ComPtr<ID3D12Debug> debug;
        nr::fg::vfg::check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "debug layer");
        debug->EnableDebugLayer();
        const auto adapter = nvidia();
        panel_routes(adapter);
        dml_border(adapter);
        guard_test::bright_cut(adapter);
        hud_off_keeps_subtitles(adapter);
        retention(adapter, Backend::RifeTrt);
        retention(adapter, Backend::NativeVfg);
        check_release(rife(adapter, argv[1], argv[2]).Get());
        std::puts("PASS D3D12 debugErrors=0");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
