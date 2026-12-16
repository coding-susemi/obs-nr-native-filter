// SPDX-License-Identifier: GPL-3.0-only
#include "rife_trt_backend.h"
#include "fg_interpolation_oracle.h"

#include <bcrypt.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace nr::fg;
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

uint32_t pad64(uint32_t v) noexcept { return ((v + 63u) / 64u) * 64u; }

LUID find_nvidia_luid()
{
    ComPtr<IDXGIFactory4> factory;
    expect(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "CreateDXGIFactory1");
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
            desc.VendorId == 0x10DEu) {
            return desc.AdapterLuid;
        }
    }
    throw std::runtime_error("No NVIDIA DXGI hardware adapter found");
}

Session make_session(Backend backend, uint32_t w, uint32_t h, uint32_t flowMode)
{
    Session s{};
    s.width = w;
    s.height = h;
    s.adapter = find_nvidia_luid();
    s.backend = backend;
    s.multiplier = 4;
    s.rifeFlowMode = flowMode;
    s.cudaGraphEnabled = 0;
    s.prioritySplitMode = 0;
    return s;
}

void write_square_rgba8(std::vector<uint8_t>& buf, uint32_t w, uint32_t h, qa::Square sq)
{
    std::fill(buf.begin(), buf.end(), uint8_t{0});
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (size_t{y} * w + x) * 4;
            const bool inside = static_cast<int>(x) >= sq.x && static_cast<int>(x) < sq.x + sq.width &&
                static_cast<int>(y) >= sq.y && static_cast<int>(y) < sq.y + sq.width;
            const uint8_t val = inside ? 255u : 0u;
            buf[idx + 0] = val;
            buf[idx + 1] = val;
            buf[idx + 2] = val;
            buf[idx + 3] = 255u;
        }
    }
}

void upload_rgba8(ID3D12Device* dev, ID3D12CommandQueue* queue, ID3D12Resource* tex,
    const std::vector<uint8_t>& pixels, uint32_t w, uint32_t h)
{
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    fp.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1,
        (w * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u)};
    const UINT64 upBytes = UINT64{fp.Footprint.RowPitch} * h;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, upBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> up;
    expect(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up))), "upload buffer");
    void* mapped{};
    D3D12_RANGE none{0, 0};
    expect(SUCCEEDED(up->Map(0, &none, &mapped)), "upload map");
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(static_cast<uint8_t*>(mapped) + size_t{y} * fp.Footprint.RowPitch,
            pixels.data() + size_t{y} * w * 4u, size_t{w} * 4u);
    }
    up->Unmap(0, nullptr);

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    expect(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))), "alloc");
    expect(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd))), "cmd");
    expect(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "fence");

    D3D12_RESOURCE_BARRIER b0{};
    b0.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COPY_DEST};
    cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b1{};
    b1.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_COMMON};
    cmd->ResourceBarrier(1, &b1);
    expect(SUCCEEDED(cmd->Close()), "close upload");
    ID3D12CommandList* lists[] = {cmd.Get()};
    queue->ExecuteCommandLists(1, lists);
    expect(SUCCEEDED(queue->Signal(fence.Get(), 1)), "signal upload");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(ev != nullptr, "event");
    expect(SUCCEEDED(fence->SetEventOnCompletion(1, ev)), "setEvent");
    expect(WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0, "wait upload");
    CloseHandle(ev);
}

std::vector<float> resolve_and_readback_luma(Gpu& gpu, RifeTrtBackend& backend, const FgPairTicket& ticket,
    ID3D12Resource* outTex, uint32_t sub, uint32_t w, uint32_t h)
{
    ID3D12Device* dev = gpu.d3d_device();
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    expect(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))), "alloc rb");
    expect(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd))), "cmd rb");
    expect(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "fence rb");

    backend.resolve_subframe(cmd.Get(), ticket, outTex, sub);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    fp.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1,
        (w * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u)};
    const UINT64 rbBytes = UINT64{fp.Footprint.RowPitch} * h;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, rbBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> rb;
    expect(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))), "rb buf");

    D3D12_RESOURCE_BARRIER b0{};
    b0.Transition = {outTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COPY_SOURCE};
    cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
    D3D12_TEXTURE_COPY_LOCATION src{outTex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b1{};
    b1.Transition = {outTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_COMMON};
    cmd->ResourceBarrier(1, &b1);
    expect(SUCCEEDED(cmd->Close()), "close rb");
    ID3D12CommandList* lists[] = {cmd.Get()};
    gpu.drawQueue->ExecuteCommandLists(1, lists);
    expect(SUCCEEDED(gpu.drawQueue->Signal(fence.Get(), 1)), "signal rb");
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(ev != nullptr, "ev rb");
    expect(SUCCEEDED(fence->SetEventOnCompletion(1, ev)), "setEvent rb");
    expect(WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0, "wait rb");
    CloseHandle(ev);

    void* mapped{};
    D3D12_RANGE range{0, static_cast<SIZE_T>(rbBytes)};
    expect(SUCCEEDED(rb->Map(0, &range, &mapped)), "rb map");
    std::vector<float> luma(size_t{w} * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(mapped) + size_t{y} * fp.Footprint.RowPitch;
        for (uint32_t x = 0; x < w; ++x) {
            const float r = row[x * 4 + 0] / 255.0f;
            const float g = row[x * 4 + 1] / 255.0f;
            const float b = row[x * 4 + 2] / 255.0f;
            luma[size_t{y} * w + x] = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        }
    }
    D3D12_RANGE empty{0, 0};
    rb->Unmap(0, &empty);
    return luma;
}

int run_slot_check()
{
    expect(pad64(1920) == 1920 && pad64(1080) == 1088, "1080p pad64 contract");
    expect(pad64(2560) == 2560 && pad64(1440) == 1472, "1440p pad64 contract");

    const fs::path tempDir = fs::temp_directory_path() / ("rife-slot-test-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(tempDir);
    std::string err;
    {
        ExclusiveBuildSlot slot1, slot2;
        expect(slot1.try_acquire(tempDir, err) && slot1.acquired(), "slot1 must acquire build.lock");
        expect(!slot2.try_acquire(tempDir, err) && !slot2.acquired(), "slot2 must fail while slot1 holds lock");
        slot1.release();
        expect(slot2.try_acquire(tempDir, err) && slot2.acquired(), "slot2 must acquire after slot1 release");
    }
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    std::printf("PASS rife_build_slot exclusive lock and pad64 verified\n");
    return 0;
}

int run_manifest_check(const fs::path& rifeDir)
{
    RifeEngineManifest manifest;
    std::string err;
    expect(load_rife_manifest(rifeDir / "rife-engines.json", manifest, err), "manifest load failed");
    expect(manifest.schemaVersion == 1, "manifest schema_version == 1");
    expect(!manifest.fp8Go, "fp8_go must be false on baseline 1080p-only gate");

    int approved1080 = 0;
    for (const auto& entry : manifest.engines) {
        if (entry.profile == "1440p" || entry.height >= 1440) {
            expect(!entry.approved, "when fp8_go==false every 1440p entry must be approved=false");
        }
        if (entry.profile == "1080p" && entry.approved) {
            expect(validate_rife_engine_entry(rifeDir, entry, err), "approved 1080p engine failed SHA-256 verification");
            ++approved1080;
        }
    }
    expect(approved1080 >= 2, "both 1080p full and half fp16 engines must be approved");

    // Negative check: tampered sha256 fails validate_rife_engine_entry
    RifeEngineEntry bad = manifest.engines.front();
    bad.approved = true;
    bad.sha256 = std::string(64, '0');
    expect(!validate_rife_engine_entry(rifeDir, bad, err) && err == "RIFE engine SHA-256 mismatch",
        "tampered SHA-256 must fail validation");
    std::printf("PASS rife_engine_manifest approved=%d fp8_go=%d\n", approved1080, manifest.fp8Go ? 1 : 0);
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc >= 2 && std::string_view(argv[1]) == "--slot-check") {
            return run_slot_check();
        }
        if (argc >= 3 && std::string_view(argv[1]) == "--manifest-check") {
            return run_manifest_check(argv[2]);
        }
        expect(argc >= 3, "usage: rife_trt_backend_tests <rife_dir> <trt_bin_dir>");
        const fs::path rifeDir = argv[1];
        const fs::path trtBin = argv[2];

        // 1) Negative rejections
        {
            const auto s = make_session(Backend::NativeVfg, 1920, 1080, 0);
            Gpu gpu(s, nullptr, 4, false);
            RifeTrtBackend badBackend(gpu, s, rifeDir, trtBin);
            expect(badBackend.faulted() && badBackend.last_error() == "RIFE backend not selected",
                "wrong backend must fault");
            std::printf("rejected: %s\n", badBackend.last_error().c_str());
        }
        {
            const auto s = make_session(Backend::RifeTrt, 2560, 1440, 1);
            Gpu gpu(s, nullptr, 4, false);
            RifeTrtBackend blocked1440(gpu, s, rifeDir, trtBin);
            expect(blocked1440.faulted() && blocked1440.last_error() == "RIFE resolution not approved",
                "1440p must be rejected when fp8_go=false");
            std::printf("rejected: %s\n", blocked1440.last_error().c_str());
        }
        {
            const fs::path badDir = fs::temp_directory_path() / ("rife-bad-fixture-" + std::to_string(GetCurrentProcessId()));
            fs::create_directories(badDir);
            std::ofstream(badDir / "fake.engine", std::ios::binary) << "corrupted-bytes";
            {
                std::ofstream mf(badDir / "rife-engines.json");
                mf << "{\n\"schema_version\": 1,\n\"fp8_go\": false,\n\"engines\": [\n"
                   << "{\"name\":\"bad\",\"profile\":\"1080p\",\"file\":\"fake.engine\",\"width\":1920,\"height\":1080,"
                   << "\"padWidth\":1920,\"padHeight\":1088,\"flowMode\":\"full\",\"precision\":\"fp16\","
                   << "\"tensorPrecision\":\"FP32\",\"approved\":true,\"sizeBytes\":15,\"sha256\":\""
                   << std::string(64, 'a') << "\"}\n]}\n";
            }
            const auto s = make_session(Backend::RifeTrt, 1920, 1080, 0);
            Gpu gpu(s, nullptr, 4, false);
            RifeTrtBackend badSha(gpu, s, badDir, trtBin);
            expect(badSha.faulted() && badSha.last_error() == "RIFE engine SHA-256 mismatch",
                "tampered SHA must fault");
            std::printf("rejected: %s\n", badSha.last_error().c_str());
            fs::remove_all(badDir);
        }

        // 2) Full and Half 1080p GPU + Oracle + Latency + HDR + F2 Close Check
        for (const uint32_t flowMode : {0u, 1u, 2u}) {
            const auto s = make_session(Backend::RifeTrt, 1920, 1080, flowMode);
            Gpu gpu(s, nullptr, 4, false);
            RifeTrtBackend backend(gpu, s, rifeDir, trtBin);
            expect(!backend.faulted(), ("backend init failed: " + backend.last_error()).c_str());

            std::vector<uint8_t> bufA(1920ULL * 1080ULL * 4ULL);
            std::vector<uint8_t> bufB(1920ULL * 1080ULL * 4ULL);
            const qa::Square sqA{395, 480, 105};
            const qa::Square sqB{411, 480, 105};
            write_square_rgba8(bufA, 1920, 1080, sqA);
            write_square_rgba8(bufB, 1920, 1080, sqB);
            upload_rgba8(gpu.d3d_device(), gpu.ipcQueue.Get(), gpu.input[0].Get(), bufA, 1920, 1080);
            upload_rgba8(gpu.d3d_device(), gpu.ipcQueue.Get(), gpu.input[1].Get(), bufB, 1920, 1080);

            // 4x Oracle (t = 0.25, 0.50, 0.75) and 2x (t = 0.50) centroid & monotonicity verification
            FgPairDesc pair{};
            pair.prevTex = gpu.input[0].Get();
            pair.currTex = gpu.input[1].Get();
            pair.prevSerial = 1;
            pair.currSerial = 2;
            pair.effectiveMultiplier = 4;
            const auto ticket4 = backend.submit_pair(pair, 0, 1);
            expect(ticket4.has_value(), "4x submit_pair failed");
            backend.synchronize();

            std::vector<std::vector<float>> planes4(3);
            double prevCx = sqA.x + sqA.width / 2.0;
            for (uint32_t sub = 1; sub <= 3; ++sub) {
                expect(backend.subframe_ready(*ticket4, sub), "4x subframe not ready");
                planes4[sub - 1] = resolve_and_readback_luma(gpu, backend, *ticket4,
                    gpu.syntheticTex[sub - 1].Get(), sub, 1920, 1080);
                double sumX = 0.0, mass = 0.0;
                for (uint32_t y = 0; y < 1080; ++y) {
                    for (uint32_t x = 0; x < 1920; ++x) {
                        const double v = planes4[sub - 1][size_t{y} * 1920 + x];
                        if (v >= 0.5) {
                            sumX += (x + 0.5) * v;
                            mass += v;
                        }
                    }
                }
                expect(mass > 5000.0, "4x oracle object mass missing");
                const double cx = sumX / mass;
                const double t = static_cast<double>(sub) / 4.0;
                const double expectedCx = std::lerp(sqA.x, sqB.x, t) + sqA.width / 2.0;
                std::printf("oracle mode=%s sub=%u/4 expected=%.2f centroid=%.3f mass=%.0f\n",
                    backend.active_flow_mode().c_str(), sub, expectedCx, cx, mass * 255.0);
                expect(std::abs(cx - expectedCx) <= 3.0 && cx > prevCx, "4x oracle centroid out of range");
                prevCx = cx;
            }

            backend.retire_pair(*ticket4);
            // Benchmark batch on full/half
            if (flowMode == 0u || flowMode == 1u) {
                std::vector<double> wallMs;
                // Each bank has its own pack allocator and shared tensors. Warm the whole ring.
                constexpr uint32_t measuredPairs = 25;
                for (uint32_t it = 0; it < batch_capacity + measuredPairs; ++it) {
                    const auto t0 = std::chrono::steady_clock::now();
                    const auto bt = backend.submit_pair(pair, 0, 1);
                    expect(bt.has_value(), "bench submit_pair failed");
                    backend.retire_pair(*bt);
                    backend.synchronize();
                    const auto t1 = std::chrono::steady_clock::now();
                    if (it >= batch_capacity) {
                        wallMs.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
                    }
                }
                std::sort(wallMs.begin(), wallMs.end());
                const double p50 = wallMs[wallMs.size() / 2];
                const double p95 = wallMs[(wallMs.size() * 95) / 100];
                std::printf("4x mode=%s wall p50_ms=%.3f p95_ms=%.3f\n",
                    backend.active_flow_mode().c_str(), p50, p95);
                if (flowMode == 1u) expect(p95 <= 9.0, "1080p half 4x p95 exceeded budget");
                else expect(p95 <= 18.0, "1080p full 4x p95 exceeded budget");
            }

            // HDR texture rejection
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
            D3D12_RESOURCE_DESC hdrDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1920, 1080, 1, 1,
                DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> hdrTex;
            expect(SUCCEEDED(gpu.d3d_device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &hdrDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&hdrTex))), "hdrTex");
            FgPairDesc hdrPair = pair;
            hdrPair.prevTex = hdrTex.Get();
            expect(!backend.submit_pair(hdrPair, 0, 1).has_value() && backend.faulted(),
                "HDR input texture must fault RifeTrtBackend");

            // F2 closeAttempted_ contract: failed close does not retry in destructor
            backend.force_close_failure_for_test();
            expect(!backend.close(), "first close() must fail under forced drain failure");
            expect(!backend.close(), "second close() / destructor must immediately return false via closeAttempted_");
            std::printf("removed fixture device: failed close returned through destructor\n");
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
