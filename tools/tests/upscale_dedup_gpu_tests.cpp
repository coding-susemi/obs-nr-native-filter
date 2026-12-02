// SPDX-License-Identifier: GPL-3.0-only
#include "obs_upscale_dlss.h"
#include <obs-module.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
constexpr uint32_t width = 640, height = 360, outWidth = 1280, outHeight = 720;
constexpr uint64_t instance = 34;
obs_module_t* module = nullptr;

void expect(bool condition, const char* what)
{
    if (!condition) throw std::runtime_error(what);
}

struct MotionFixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> motion;
    std::shared_ptr<nr::FlowBroker> broker;
    struct Submission {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
    };
    std::vector<Submission> submitted;

    explicit MotionFixture(ID3D11Device* renderer)
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        expect(SUCCEEDED(renderer->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
            SUCCEEDED(dxgi->GetAdapter(&adapter)), "OBS-renderer adapter");
        expect(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))),
            "D3D12 flow export adapter");
        D3D12_COMMAND_QUEUE_DESC q{};
        expect(SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))), "flow queue");
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, {}, {}, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        desc.SampleDesc.Count = 1;
        expect(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motion))), "motion texture");
        broker = nr::FlowBroker::create({device.Get(), queue.Get(), {width, height}, instance});
        expect(bool(broker), "NR flow broker");
    }

    std::optional<nr::FramePairKey> publish(uint64_t tick)
    {
        // Analysis leads display by one tick. These are fixture vectors, but
        // transport and lease/fence return are the unmodified production path.
        const auto ref = [](uint64_t t) { return nr::FlowFrameRef{{{instance, 1, t}, 1, 1, t}, t}; };
        const nr::FlowExport flow{ref(tick - 1), ref(tick - 2), motion.Get(),
            {width, height, 0, 0, width, height}};
        auto& job = submitted.emplace_back();
        expect(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&job.alloc))) &&
            SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, job.alloc.Get(), nullptr,
                IID_PPV_ARGS(&job.list))), "flow command list");
        const bool recorded = broker->record_export(job.list.Get(), flow);
        expect(SUCCEEDED(job.list->Close()), "close flow list");
        if (!recorded) return {};
        ID3D12CommandList* lists[]{job.list.Get()};
        queue->ExecuteCommandLists(1, lists);
        broker->commit_export(queue.Get());
        return broker->pair_for_job(1, tick, tick - 1);
    }

    ~MotionFixture() { (void)broker->close(); }
};

using Pixels = std::vector<uint8_t>;
Pixels read_pixels(gs_texture_t* output, gs_stagesurf_t* stage)
{
    gs_stage_texture(stage, output);
    uint8_t* bytes{};
    uint32_t stride{};
    expect(gs_stagesurface_map(stage, &bytes, &stride), "map HDR half-float output");
    constexpr size_t row = outWidth * 8;
    Pixels out(outHeight * row);
    for (size_t y = 0; y < outHeight; ++y)
        std::memcpy(out.data() + y * row, bytes + y * stride, row);
    gs_stagesurface_unmap(stage);
    return out;
}

void exercise(const std::string& runtime)
{
    obs_enter_graphics();
    auto* renderer = static_cast<ID3D11Device*>(gs_get_device_obj());
    auto* input = gs_texture_create(width, height, GS_RGBA, 1, nullptr, GS_DYNAMIC);
    auto* stage = gs_stagesurface_create(outWidth, outHeight, GS_RGBA16F);
    obs_leave_graphics();
    expect(renderer && input && stage, "allocate OBS GPU sprites");
    const struct Textures {
        gs_texture_t* input;
        gs_stagesurf_t* stage;
        ~Textures() { obs_enter_graphics(); gs_stagesurface_destroy(stage); gs_texture_destroy(input); obs_leave_graphics(); }
    } textures{input, stage};
    MotionFixture motion(renderer);
    const auto backend = std::unique_ptr<ObsUpscaleDlss, decltype(&obs_upscale_dlss_destroy)>(
        obs_upscale_dlss_create(), obs_upscale_dlss_destroy);
    expect(bool(backend), "start production D3D11 SR worker");
    Pixels original, frame(width * height * 4);
    unsigned streak = 0;
    uint64_t last = 0, serial = 10;
    ObsUpscaleDlssStats stats{};
    struct Witness {
        unsigned holds = 0;
        uint64_t resetStart = 0, fallbackStart = 0;
    } witness;
    const auto deadline = GetTickCount64() + 12000;
    while (GetTickCount64() < deadline && streak < 16) {
        obs_enter_graphics();
        const struct Leave { ~Leave() { obs_leave_graphics(); } } leave;
        const uint64_t now = obs_get_video_frame_time(), interval = obs_get_frame_interval_ns();
        if (!now || now == last) {
            obs_leave_graphics();
            Sleep(1);
            obs_enter_graphics();
            continue;
        }
        const bool contiguous = last && now > last && now - last <= interval + interval / 2;
        if (!contiguous) { streak = 0; original.clear(); }
        const bool duplicate = (++serial % 2 == 0);
        if (!duplicate) {
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const auto offset = (size_t(y) * width + x) * 4;
                    frame[offset] = uint8_t((x + serial * 3) % 256);
                    frame[offset + 1] = uint8_t(y % 256);
                    frame[offset + 2] = 140;
                    frame[offset + 3] = 255;
                }
            }
            gs_texture_set_image(input, frame.data(), width * 4, false);
        }
        ObsUpscaleFlowRequest request{};
        request.sourceInstanceId = instance;
        request.resourceGeneration = 1;
        request.displayedTick = serial;
        request.previousDisplayedTick = serial - 1;
        request.broker = motion.broker;
        if (!duplicate) {
            request.pair = motion.publish(serial);
            if (request.pair) request.sharedMvToken = serial - 1;
        }
        request.mode = sr_flow_mode({true, true, true, true, bool(request.pair), nr::FlowOwnerPolicy::NrOwned,
            duplicate ? nr::FlowProvenance::DedupReused : nr::FlowProvenance::Valid});
        auto* output = obs_upscale_dlss_render(backend.get(), input, contiguous ? last : 0,
            outWidth, outHeight, 1, runtime.c_str(), &request);
        last = now;
        expect(obs_upscale_dlss_stats(backend.get(), &stats), "read SR counters");
        if (!output || !contiguous) { streak = 0; original.clear(); continue; }
        if (duplicate) { // displayed predecessor is unique; this captures a duplicate
            auto pixels = read_pixels(output, stage);
            if (!streak) witness = {0, stats.ngxResets, stats.sharedMvFallbacks};
            expect(original.empty() || pixels != original, "the next unique SR image must actually change");
            original = std::move(pixels);
        } else if (!original.empty()) {
            expect(read_pixels(output, stage) == original, "repeat the entire prior SR output bit-for-bit");
            ++witness.holds;
        } else {
            continue;
        }
        ++streak;
    }
    expect(streak == 16 && witness.holds == 8, "16 uninterrupted temporal presentations");
    expect(stats.dedupHolds >= 8 && stats.sharedMvHits >= 8 && stats.sharedMvFallbacks == witness.fallbackStart &&
        stats.ngxResets == witness.resetStart && stats.ofaExec == 0,
        "8 zero-evaluation holds and 7 real shared MV continuations without NGX reset or local OFA");
    std::printf("PASS upscale_dedup_gpu bit_equal=%u shared_after_hold=7 ngx_reset_delta=0 local_ofa=0\n",
        witness.holds);
}
}

extern "C" obs_module_t* obs_current_module(void) { return module; }

int wmain(int argc, wchar_t** argv) try {
    expect(argc == 6, "arguments: plugin plugin-data graphics-module scratch nvngx_dlss.dll");
    const auto plugin = fs::path(argv[1]).string(), data = fs::path(argv[2]).string();
    const auto graphics = fs::path(argv[3]).string(), profile = fs::path(argv[4]).string();
    fs::create_directories(profile);
    expect(obs_startup("en-US", profile.c_str(), nullptr), "start isolated libobs");
    const struct Shutdown { ~Shutdown() { obs_shutdown(); } } shutdown;
    obs_video_info video{};
    video.graphics_module = graphics.c_str();
    video.fps_num = 60; video.fps_den = 1;
    video.base_width = video.output_width = width;
    video.base_height = video.output_height = height;
    video.output_format = VIDEO_FORMAT_RGBA; video.colorspace = VIDEO_CS_709; video.range = VIDEO_RANGE_FULL;
    expect(obs_reset_video(&video) == OBS_VIDEO_SUCCESS, "headless D3D11 graphics");
    expect(obs_open_module(&module, plugin.c_str(), data.c_str()) == MODULE_SUCCESS, "module configuration path");
    exercise(fs::path(argv[5]).string());
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL upscale_dedup_gpu: %s\n", error.what());
    return 1;
}
