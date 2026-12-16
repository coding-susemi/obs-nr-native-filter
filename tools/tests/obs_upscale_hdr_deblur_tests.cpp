// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - single real-GPU libobs test binary covering HDR/16F/4K pixel readbacks,
// DLSS spatial-fallback sr_flow_snapshot regression, D3D11<->D3D12 interop backends, and 4-tier NR.
#include "obs_upscale_filter.h"
#include "obs_upscale_vsr.h"
#include "nr_properties.h"
#include "nr_stabilize.h"
#include "nr_core.h"

#include <obs-module.h>
#include <graphics/vec4.h>
#include <DirectXPackedVector.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" void nr_register_upscale_filter(void);
extern "C" obs_module_t* obs_current_module(void) { return nullptr; }
extern "C" const char* obs_module_text(const char* key) { return key; }

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace DirectX::PackedVector;

void expect(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
void check(HRESULT hr, const char* why) { if (FAILED(hr)) throw std::runtime_error(why); }

struct TestSource {
    uint32_t width = 640, height = 360;
    gs_color_space space = GS_CS_709_SCRGB;
    float fill = 4.0f;
    gs_texture_t* tex = nullptr;
    uint32_t texW = 0, texH = 0;
    float texFill = -1.0f;
};
TestSource* gSource = nullptr;

void register_test_source()
{
    obs_source_info info{};
    info.id = "t13_hdr_test_source";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB | OBS_SOURCE_CUSTOM_DRAW;
    info.get_name = [](void*) { return "t13_hdr_test_source"; };
    info.create = [](obs_data_t*, obs_source_t*) -> void* { gSource = new TestSource(); return gSource; };
    info.destroy = [](void* data) {
        auto* s = static_cast<TestSource*>(data);
        obs_enter_graphics();
        gs_texture_destroy(s->tex);
        obs_leave_graphics();
        if (gSource == s) gSource = nullptr;
        delete s;
    };
    info.get_width = [](void* d) { return static_cast<TestSource*>(d)->width; };
    info.get_height = [](void* d) { return static_cast<TestSource*>(d)->height; };
    info.video_get_color_space = [](void* d, size_t, const gs_color_space*) { return static_cast<TestSource*>(d)->space; };
    info.video_render = [](void* d, gs_effect_t*) {
        auto* s = static_cast<TestSource*>(d);
        if (!s->width || !s->height) return;
        if (!s->tex || s->texW != s->width || s->texH != s->height || s->texFill != s->fill) {
            gs_texture_destroy(s->tex);
            std::vector<HALF> px(size_t(s->width) * s->height * 4);
            const HALF v = XMConvertFloatToHalf(s->fill), one = XMConvertFloatToHalf(1.0f);
            for (size_t i = 0; i < px.size(); i += 4) { px[i] = v; px[i + 1] = v; px[i + 2] = v; px[i + 3] = one; }
            const uint8_t* ptr = reinterpret_cast<const uint8_t*>(px.data());
            s->tex = gs_texture_create(s->width, s->height, GS_RGBA16F, 1, &ptr, 0);
            s->texW = s->width; s->texH = s->height; s->texFill = s->fill;
        }
        auto* fx = obs_get_base_effect(OBS_EFFECT_DEFAULT);
        gs_effect_set_texture(gs_effect_get_param_by_name(fx, "image"), s->tex);
        while (gs_effect_loop(fx, "Draw")) gs_draw_sprite(s->tex, 0, s->width, s->height);
    };
    obs_register_source(&info);
}

struct Snapshots {
    int64_t srcW = 0, srcH = 0, outW = 0, outH = 0, backend = 0, deblurRoute = 0;
    int64_t presentTick = 0, capturedTick = 0;
    bool hdr = false, interopActive = false, upscaled = false, temporal = false, ngxActive = false;
};

Snapshots read_snapshots(obs_source_t* filter)
{
    Snapshots s{};
    calldata_t d;
    calldata_init(&d);
    expect(proc_handler_call(obs_source_get_proc_handler(filter), "sr_plan_snapshot", &d), "sr_plan_snapshot");
    s.srcW = calldata_int(&d, "src_w"); s.srcH = calldata_int(&d, "src_h");
    s.outW = calldata_int(&d, "out_w"); s.outH = calldata_int(&d, "out_h");
    s.hdr = calldata_bool(&d, "hdr"); s.backend = calldata_int(&d, "backend");
    s.deblurRoute = calldata_int(&d, "deblur_route"); s.interopActive = calldata_bool(&d, "interop_active");
    calldata_free(&d);
    calldata_init(&d);
    expect(proc_handler_call(obs_source_get_proc_handler(filter), "sr_flow_snapshot", &d), "sr_flow_snapshot");
    s.presentTick = calldata_int(&d, "present_tick"); s.capturedTick = calldata_int(&d, "captured_tick");
    s.upscaled = calldata_bool(&d, "upscaled"); s.temporal = calldata_bool(&d, "temporal");
    s.ngxActive = calldata_bool(&d, "ngx_active");
    calldata_free(&d);
    return s;
}

float render_center_r(obs_source_t* parent, uint32_t outW, uint32_t outH, gs_color_space destSpace)
{
    obs_enter_graphics();
    auto* tr = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
    auto* stage = gs_stagesurface_create(outW, outH, GS_RGBA16F);
    expect(tr && stage, "render/stage surface");
    gs_texrender_reset(tr);
    expect(gs_texrender_begin_with_color_space(tr, outW, outH, destSpace), "begin render");
    vec4 clear{};
    gs_clear(GS_CLEAR_COLOR, &clear, 0, 0);
    gs_ortho(0, float(outW), 0, float(outH), -100, 100);
    obs_source_video_render(parent);
    gs_texrender_end(tr);
    gs_stage_texture(stage, gs_texrender_get_texture(tr));
    uint8_t* data = nullptr; uint32_t pitch = 0;
    expect(gs_stagesurface_map(stage, &data, &pitch), "stage map");
    const auto* row = reinterpret_cast<const HALF*>(data + size_t(outH / 2) * pitch);
    const float r = XMConvertHalfToFloat(row[(outW / 2) * 4]);
    gs_stagesurface_unmap(stage);
    gs_stagesurface_destroy(stage);
    gs_texrender_destroy(tr);
    obs_leave_graphics();
    return r;
}

uint64_t wait_obs_tick(uint64_t afterTick = 0)
{
    struct Waiter { HANDLE ev; uint64_t after; uint64_t tick = 0; };
    Waiter w{CreateEventW(nullptr, TRUE, FALSE, nullptr), afterTick, 0};
    expect(w.ev != nullptr, "tick event");
    const auto cb = +[](void* p, uint32_t, uint32_t) {
        auto* st = static_cast<Waiter*>(p);
        const uint64_t t = obs_get_video_frame_time();
        if (t && t > st->after) { st->tick = t; SetEvent(st->ev); }
    };
    obs_add_main_render_callback(cb, &w);
    const DWORD rc = WaitForSingleObject(w.ev, 3000);
    obs_remove_main_render_callback(cb, &w);
    CloseHandle(w.ev);
    expect(rc == WAIT_OBJECT_0 && w.tick > afterTick, "OBS video tick");
    return w.tick;
}

void update_filter(obs_source_t* filter, int mode, int backend, bool smartSr = false,
                   int deblurQ = 15, const char* vsrDll = "C:/nonexistent-t13/nvngx_vsr.dll",
                   const char* dlssDll = "C:/nonexistent-t13/nvngx_dlss.dll")
{
    auto* cfg = obs_data_create();
    nr::obs_upscale::defaults(cfg);
    obs_data_set_int(cfg, "output_mode", mode);
    obs_data_set_int(cfg, "scaling_backend", backend);
    obs_data_set_int(cfg, "cas_strength", 45);
    obs_data_set_bool(cfg, "smart_sr", smartSr);
    obs_data_set_int(cfg, "deblur_quality", deblurQ);
    obs_data_set_string(cfg, "vsr_runtime_path", vsrDll);
    obs_data_set_string(cfg, "dlss_runtime_path", dlssDll);
    obs_data_set_string(cfg, "upscale_shader_root", NR_TEST_SHADER_DIR);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(ev != nullptr, "update event");
    auto* sig = obs_source_get_signal_handler(filter);
    const auto onUpdate = +[](void* h, calldata_t*) { SetEvent(h); };
    signal_handler_connect(sig, "update", onUpdate, ev);
    obs_source_update(filter, cfg);
    const DWORD wait = WaitForSingleObject(ev, 3000);
    signal_handler_disconnect(sig, "update", onUpdate, ev);
    CloseHandle(ev);
    obs_data_release(cfg);
    expect(wait == WAIT_OBJECT_0, "OBS source update signal");
}

void test_nr_4tier_temporal_gpu()
{
    using namespace nr;
    const auto reducer = fs::path(NR_TEST_SHADER_DIR) / L"NrTemporalReduce.dxil";
    expect(fs::is_regular_file(reducer), "NrTemporalReduce.dxil built");
    auto* legacy = obs_data_create_from_json(
        R"({"nr_enabled":true,"nr_strength":0.85,"nr_passes":1,"nr_work_scale":75,"nr_preset":0,"nr_style":0,"nr_intensity":1,"nr_local_structure":1,"nr_local_tone":0,"nr_skin_structure":-1,"nr_auto_mask":true,"nr_temporal_stability":0.35,"nr_hold_enabled":false,"nr_hold_strength":0.25,"nr_hold_tolerance":0.015,"nr_motion_mode":0})");
    const auto compat = properties::decode(legacy, properties::default_runtime, "C:/dummy/nvngx_dlssnr.dll");
    expect(compat.reason.empty() && compat.temporal.tier == NrTemporalTier::LowFrequency &&
           compat.fineTune == NrFineTuneSettings{} && compat.reuse == NrReuseMode::Off, "0.3.8 NR compat");
    obs_data_release(legacy);

    ComPtr<IDXGIFactory4> fac; check(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "dxgi");
    ComPtr<IDXGIAdapter1> ad;
    for (UINT i = 0; fac->EnumAdapters1(i, &ad) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc{}; ad->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        ad.Reset();
    }
    ComPtr<ID3D12Device> dev; check(D3D12CreateDevice(ad.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "d3d12");
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> q; check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
    ComPtr<ID3D12CommandAllocator> alloc; check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "alloc");
    ComPtr<ID3D12GraphicsCommandList> cmd; check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)), "cmd");
    ComPtr<ID3D12Fence> fence; check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    constexpr Extent ext{32, 32};
    NrTemporal pass(dev.Get(), ext, reducer);
    auto base = nr_image(dev.Get(), ext), raw = nr_image(dev.Get(), ext), mv = nr_image(dev.Get(), ext);
    for (auto* t : {base.Get(), raw.Get(), mv.Get()}) nr_transition(cmd.Get(), t, nrWrite, nrRead);
    UINT64 fv = 0;
    for (auto tier : {NrTemporalTier::Static, NrTemporalTier::Flow, NrTemporalTier::FlowPlus, NrTemporalTier::LowFrequency}) {
        expect(pass.effective(tier) == tier, "4-tier reducer admitted");
        auto cfgData = obs_data_create(); properties::defaults(cfgData);
        obs_data_set_int(cfgData, "nr_temporal_tier", static_cast<long long>(tier));
        obs_data_set_double(cfgData, "nr_temporal_stability", 0.6);
        const auto s = properties::updated({}, properties::decode(cfgData, properties::default_runtime, "C:/dummy/nvngx_dlssnr.dll"));
        obs_data_release(cfgData);
        auto* out = pass.record({cmd.Get(), base.Get(), raw.Get(), mv.Get(), true, true, 16.67, *s});
        expect(out != nullptr, "NrTemporal tier record");
        check(cmd->Close(), "close");
        ID3D12CommandList* ls[]{cmd.Get()}; q->ExecuteCommandLists(1, ls);
        check(q->Signal(fence.Get(), ++fv), "sig");
        check(fence->SetEventOnCompletion(fv, ev), "ev");
        expect(WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0, "NrTemporal GPU wait");
        check(alloc->Reset(), "reset alloc"); check(cmd->Reset(alloc.Get(), nullptr), "reset cmd");
    }
    CloseHandle(ev);
}
} // namespace

int main() try {
    const fs::path dataDir = fs::temp_directory_path() / ("obs-t13-hdr-deblur-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(dataDir);
    expect(obs_startup("en-US", dataDir.string().c_str(), nullptr), "obs_startup");
    struct Cleanup { fs::path dir; ~Cleanup() { obs_shutdown(); std::error_code ec; fs::remove_all(dir, ec); } } cleanup{dataDir};

    obs_video_info video{};
    const auto gfx = (fs::path(NR_TEST_OBS_DIR) / L"libobs-d3d11.dll").string();
    video.graphics_module = gfx.c_str();
    video.fps_num = 60; video.fps_den = 1;
    video.base_width = video.output_width = 640; video.base_height = video.output_height = 360;
    video.output_format = VIDEO_FORMAT_RGBA; video.colorspace = VIDEO_CS_709; video.range = VIDEO_RANGE_FULL;
    const auto prevCwd = fs::current_path();
    fs::current_path(NR_TEST_OBS_DIR);
    const int resetRc = obs_reset_video(&video);
    fs::current_path(prevCwd);
    expect(resetRc == OBS_VIDEO_SUCCESS, "obs_reset_video");

    register_test_source();
    nr_register_upscale_filter();
    obs_source_t* parent = obs_source_create_private("t13_hdr_test_source", "parent", nullptr);
    obs_source_t* filter = obs_source_create_private("susemi_upscale_filter", "upscale", nullptr);
    expect(parent && filter && gSource, "sources created");
    obs_source_filter_add(parent, filter);

    // 1. HDR/16F color spaces (scRGB, 709_EXTENDED, SRGB_16F) are admitted and preserve >1.0 highlights.
    update_filter(filter, 1, 0); // 1440p Bilinear + CAS
    float casHdr = 0.0f, casExt = 0.0f, casSrgb16f = 0.0f;
    for (gs_color_space sp : {GS_CS_709_SCRGB, GS_CS_709_EXTENDED, GS_CS_SRGB_16F}) {
        gSource->space = sp; gSource->fill = 4.0f;
        expect(obs_source_get_width(parent) == 2560 && obs_source_get_height(parent) == 1440, "HDR/16F 1440p dimensions");
        const float r = render_center_r(parent, 2560, 1440, sp);
        const auto snap = read_snapshots(filter);
        expect(std::isfinite(r) && r > 3.5f, "HDR/16F CAS preserves >1.0 highlight");
        expect(snap.outW == 2560 && snap.outH == 1440 && snap.hdr == (sp != GS_CS_SRGB_16F) &&
               snap.upscaled && !snap.temporal && !snap.ngxActive && snap.presentTick == snap.capturedTick,
               "CAS HDR/16F plan/flow snapshot");
        if (sp == GS_CS_709_SCRGB) casHdr = r;
        else if (sp == GS_CS_709_EXTENDED) casExt = r;
        else casSrgb16f = r;
    }
    gSource->space = GS_CS_709_SCRGB; gSource->fill = 4.0f;

    // 2. D3D11<->D3D12 interop NIS, Lanczos2, and SmartSR on HDR scRGB.
    for (const auto& [be, smart, label] : std::array<std::tuple<int, bool, const char*>, 3>{
             {{2, false, "NIS"}, {3, false, "Lanczos2"}, {2, true, "NIS+SmartSR"}}}) {
        update_filter(filter, 1, be, smart);
        expect(obs_source_get_width(parent) == 2560 && obs_source_get_height(parent) == 1440, label);
        const float r = render_center_r(parent, 2560, 1440, GS_CS_709_SCRGB);
        const auto snap = read_snapshots(filter);
        expect(std::isfinite(r) && r > 3.5f && snap.interopActive && snap.hdr && snap.upscaled &&
               !snap.temporal && !snap.ngxActive && snap.outW == 2560 && snap.outH == 1440, label);
    }

    // 3. DLSS (scaling_backend=1) spatial fallback publishes real drawn tick/scale/non-DLSS state (never stale/zero).
    const uint64_t tBeforeDlss = wait_obs_tick(0);
    update_filter(filter, 1, 1, false, 15, "C:/absent-t13/nvngx_vsr.dll", "C:/absent-t13/nvngx_dlss.dll");
    gSource->space = GS_CS_709_SCRGB; gSource->fill = 4.0f;
    expect(obs_source_get_width(parent) == 2560 && obs_source_get_height(parent) == 1440, "DLSS 1440p dimensions");
    const float dlssFb1 = render_center_r(parent, 2560, 1440, GS_CS_709_SCRGB);
    const auto dlssSnap1 = read_snapshots(filter);
    expect(std::isfinite(dlssFb1) && dlssFb1 > 3.5f, "DLSS spatial fallback renders unclipped HDR highlight");
    expect(dlssSnap1.outW == 2560 && dlssSnap1.outH == 1440 && dlssSnap1.hdr && dlssSnap1.backend == 1 &&
           dlssSnap1.presentTick > 0 && dlssSnap1.capturedTick >= static_cast<int64_t>(tBeforeDlss) &&
           dlssSnap1.presentTick == dlssSnap1.capturedTick && dlssSnap1.upscaled &&
           !dlssSnap1.temporal && !dlssSnap1.ngxActive, "DLSS spatial fallback frame 1 sr_flow_snapshot");
    const uint64_t tNextDlss = wait_obs_tick(static_cast<uint64_t>(dlssSnap1.capturedTick));
    const float dlssFb2 = render_center_r(parent, 2560, 1440, GS_CS_709_SCRGB);
    const auto dlssSnap2 = read_snapshots(filter);
    expect(std::isfinite(dlssFb2) && dlssFb2 > 3.5f, "DLSS spatial fallback frame 2 pixels");
    expect(dlssSnap2.presentTick > 0 && dlssSnap2.capturedTick >= static_cast<int64_t>(tNextDlss) &&
           dlssSnap2.presentTick <= dlssSnap2.capturedTick && dlssSnap2.upscaled && !dlssSnap2.ngxActive &&
           dlssSnap2.temporal == (dlssSnap2.presentTick != dlssSnap2.capturedTick) &&
           (!dlssSnap2.temporal || dlssSnap2.presentTick == dlssSnap1.capturedTick),
           "DLSS spatial fallback frame 2 sr_flow_snapshot");

    // 4. 1:1 Deblur (VSR 1.8.3.0) enforces 1:1 ScalePlan even if mode=4K, and falls back to CAS when VSR absent.
    update_filter(filter, 2, 4, false, 15, "C:/absent-t13/nvngx_vsr.dll");
    expect(obs_source_get_width(parent) == 640 && obs_source_get_height(parent) == 360, "Deblur enforces 1:1 dimensions");
    const float deblurHdr = render_center_r(parent, 640, 360, GS_CS_709_SCRGB);
    const auto deblurSnap = read_snapshots(filter);
    expect(std::isfinite(deblurHdr) && deblurHdr > 3.5f && deblurSnap.interopActive &&
           deblurSnap.deblurRoute == static_cast<int64_t>(nr::obs_upscale::DeblurResult::Cas) &&
           deblurSnap.outW == 640 && deblurSnap.outH == 360 && !deblurSnap.upscaled && !deblurSnap.temporal,
           "HDR 1:1 Deblur falls back cleanly to CAS preserving scRGB highlight");
    gSource->space = GS_CS_SRGB; gSource->fill = 0.5f;
    const float deblurSdr = render_center_r(parent, 640, 360, GS_CS_SRGB);
    const auto deblurSdrSnap = read_snapshots(filter);
    expect(std::isfinite(deblurSdr) && deblurSdr > 0.1f && deblurSdrSnap.interopActive &&
           deblurSdrSnap.deblurRoute == static_cast<int64_t>(nr::obs_upscale::DeblurResult::Cas), "SDR 1:1 Deblur CAS fallback");

    // 5. Malformed input and stale-state probes: invalid backend/mode/quality, unsupported color, 4K render, zero extent.
    update_filter(filter, 99, 99, false, 5);
    expect(obs_source_get_width(parent) == 640 && obs_source_get_height(parent) == 360, "malformed mode/backend safe passthrough");
    update_filter(filter, 2, 3); // 4K Lanczos2
    gSource->space = static_cast<gs_color_space>(99);
    expect(obs_source_get_width(parent) == 640 && obs_source_get_height(parent) == 360, "unsupported color space bypassed safely");
    gSource->space = GS_CS_709_SCRGB; gSource->fill = 4.0f;
    expect(obs_source_get_width(parent) == 3840 && obs_source_get_height(parent) == 2160, "stale-state switch to 4K HDR immediate");
    const float hdr4k = render_center_r(parent, 3840, 2160, GS_CS_709_SCRGB);
    const auto snap4k = read_snapshots(filter);
    expect(std::isfinite(hdr4k) && hdr4k > 3.5f && snap4k.interopActive && snap4k.hdr && snap4k.upscaled &&
           !snap4k.temporal && !snap4k.ngxActive && snap4k.outW == 3840 && snap4k.outH == 2160,
           "4K Lanczos2 HDR transition renders unclipped pixels");
    gSource->width = 0; gSource->height = 0;
    expect(obs_source_get_width(parent) == 0 && obs_source_get_height(parent) == 0, "zero-extent safe");

    obs_source_filter_remove(parent, filter);
    obs_source_release(filter);
    obs_source_release(parent);
    test_nr_4tier_temporal_gpu();
    std::printf("PASS obs_upscale_hdr_deblur casHdr=%.2f casExt=%.2f casSrgb16f=%.2f dlssFb=%.2f hdr4k=%.2f deblurHdr=%.2f deblurSdr=%.2f 4tier=OK\n",
                casHdr, casExt, casSrgb16f, dlssFb1, hdr4k, deblurHdr, deblurSdr);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "FAIL obs_upscale_hdr_deblur: %s\n", e.what());
    return 1;
}
