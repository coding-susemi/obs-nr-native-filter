// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - self-contained D3D12 queue timestamp benchmark comparing Medium VfgDmlBackend at 1440p vs 1080p + 4x PostPass.
#include "vfg_dml_backend.h"
#include "vfg_shot_change.h"
#include "vfg_fence_wait.h"
#include "post_pass.h"
#include "fg/fg_post_scale.h"
#include "nr_contract.h"
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nr::fg::vfg;

namespace {
namespace fs = std::filesystem;

constexpr uint32_t kLowW = 1920u, kLowH = 1080u;
constexpr uint32_t kHighW = 2560u, kHighH = 1440u;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t kMultiplier = 4u;
constexpr uint32_t kSubframes = kMultiplier - 1u;
constexpr std::array<float, kSubframes> kTimesteps{0.25f, 0.50f, 0.75f};
constexpr uint32_t kSceneFrames = 16u;
// Medium 4x replay counts: 17 backbone ORT + 3*2 decoder ORT = 23; 16 backbone HLSL + 3*1 midwarp = 19.
constexpr uint64_t kMed4xOrtReplaysPerPair = 23ull;
constexpr uint64_t kMed4xHlslReplaysPerPair = 19ull;
constexpr uint32_t kPreQueryCount = 13u;  // 2 (VFG) + 3*3 (resolve+copy) + 2 (orig copy)
constexpr uint32_t kPostQueryCount = 17u; // 2 (VFG) + 3*4 (resolve+copy+post) + 3 (orig copy+post)
constexpr uint32_t kMaxQueryCount = kPostQueryCount;

void require(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

void check(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lx)", op, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

D3D12_RESOURCE_BARRIER make_transition(ID3D12Resource* res,
                                       D3D12_RESOURCE_STATES before,
                                       D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void copy_common_texture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* dst, ID3D12Resource* src) {
    D3D12_RESOURCE_BARRIER pre[2]{
        make_transition(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        make_transition(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    cmd->ResourceBarrier(2, pre);
    cmd->CopyResource(dst, src);
    D3D12_RESOURCE_BARRIER post[2]{
        make_transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
        make_transition(dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
    };
    cmd->ResourceBarrier(2, post);
}

double ticks_to_ms(uint64_t beginTick, uint64_t endTick, uint64_t freqHz, const char* label) {
    if (endTick < beginTick) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "non-monotonic GPU timestamp for %s (begin=%llu end=%llu)",
            label, static_cast<unsigned long long>(beginTick), static_cast<unsigned long long>(endTick));
        throw std::runtime_error(buf);
    }
    return (static_cast<double>(endTick - beginTick) * 1000.0) / static_cast<double>(freqHz);
}

struct Stats {
    size_t count{};
    double minMs{}, p50Ms{}, p90Ms{}, p95Ms{}, p99Ms{}, maxMs{}, meanMs{}, stddevMs{}, iqrMs{};
};

double quantile_sorted(const std::vector<double>& sorted, double q) {
    if (sorted.size() == 1u) return sorted[0];
    const double pos = q * static_cast<double>(sorted.size() - 1u);
    const auto lo = static_cast<size_t>(std::floor(pos));
    const auto hi = std::min(sorted.size() - 1u, lo + 1u);
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

Stats summarize(std::vector<double> samples) {
    require(!samples.empty(), "empty sample vector");
    std::sort(samples.begin(), samples.end());
    Stats s{};
    s.count = samples.size();
    s.minMs = samples.front();
    s.maxMs = samples.back();
    s.p50Ms = quantile_sorted(samples, 0.50);
    s.p90Ms = quantile_sorted(samples, 0.90);
    s.p95Ms = quantile_sorted(samples, 0.95);
    s.p99Ms = quantile_sorted(samples, 0.99);
    s.iqrMs = quantile_sorted(samples, 0.75) - quantile_sorted(samples, 0.25);
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    s.meanMs = sum / static_cast<double>(samples.size());
    if (samples.size() > 1u) {
        double sq = 0.0;
        for (double v : samples) {
            const double d = v - s.meanMs;
            sq += d * d;
        }
        s.stddevMs = std::sqrt(sq / static_cast<double>(samples.size() - 1u));
    }
    return s;
}

void print_stats(const char* name, const Stats& s) {
    std::printf("  %-26s n=%-4zu p50=%7.3f p90=%7.3f p95=%7.3f p99=%7.3f mean=%7.3f std=%6.3f iqr=%6.3f min=%7.3f max=%7.3f ms\n",
        name, s.count, s.p50Ms, s.p90Ms, s.p95Ms, s.p99Ms, s.meanMs, s.stddevMs, s.iqrMs, s.minMs, s.maxMs);
}

// Fast periodic normalized-coordinate moving scene generator.
// Evaluates the exact same continuous scene S(u, v, phase) at pixel centers
// u=(x+0.5)/W, v=(y+0.5)/H so 1080p and 1440p inputs are resolution-equivalent
// and wrap smoothly across frame 15->0 without triggering scene cuts.
struct SceneGenerator {
    static constexpr uint32_t kLutMask = 4095u;
    std::array<float, 4096> sinLut{};

    SceneGenerator() {
        constexpr double kTwoPi = 6.28318530717958647692;
        for (uint32_t i = 0; i < 4096u; ++i) {
            sinLut[i] = static_cast<float>(std::sin((kTwoPi * static_cast<double>(i)) / 4096.0));
        }
    }

    float fast_sin_turns(float turns) const noexcept {
        const float scaled = turns * 4096.0f;
        const auto idx = static_cast<uint32_t>(static_cast<int32_t>(std::floor(scaled))) & kLutMask;
        return sinLut[idx];
    }

    void render_frame(uint32_t frameIdx, uint32_t width, uint32_t height,
                      uint8_t* dstBytes, uint32_t rowPitch) const {
        constexpr float kTwoPi = 6.28318530717958647692f;
        const float phase = (kTwoPi * static_cast<float>(frameIdx % kSceneFrames)) / static_cast<float>(kSceneFrames);
        const float cosP = std::cos(phase);
        const float sinP = std::sin(phase);

        // Smooth camera pan (~30 px/frame max horizontal step at 1080p, ~40 px at 1440p).
        const float panX = 0.040f * cosP;
        const float panY = 0.024f * sinP;

        // Independently moving foreground rectangle and disc in normalized coordinates.
        const float boxCx = 0.34f + 0.11f * sinP;
        const float boxCy = 0.44f + 0.07f * cosP;
        constexpr float boxHx = 0.11f, boxHy = 0.14f;

        const float discCx = 0.66f - 0.10f * cosP;
        const float discCy = 0.56f + 0.09f * sinP;
        constexpr float discR2 = 0.095f * 0.095f;
        const float aspect = static_cast<float>(width) / static_cast<float>(height);

        const float invW = 1.0f / static_cast<float>(width);
        const float invH = 1.0f / static_cast<float>(height);

        auto to_u8 = [](float x) noexcept -> uint32_t {
            const int v = static_cast<int>(x * 255.0f + 0.5f);
            return static_cast<uint32_t>(std::clamp(v, 0, 255));
        };

        for (uint32_t y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(dstBytes + static_cast<size_t>(y) * rowPitch);
            const float v = (static_cast<float>(y) + 0.5f) * invH;
            const float sv = v + panY;
            const float dyBox = v - boxCy;
            const bool inBoxY = std::fabs(dyBox) < boxHy;
            const float dyDisc = v - discCy;
            const float dyDisc2 = dyDisc * dyDisc;
            const bool inHudY = (v >= 0.045f && v < 0.095f);

            for (uint32_t x = 0; x < width; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) * invW;
                float r{}, g{}, b{};

                if (inHudY && u >= 0.035f && u < 0.195f) {
                    // Static top-left HUD bar with fine deterministic ticks.
                    const bool bar = ((static_cast<int>(u * 120.0f) + static_cast<int>(v * 120.0f)) & 1) == 0;
                    r = bar ? 0.90f : 0.14f;
                    g = bar ? 0.92f : 0.16f;
                    b = bar ? 0.95f : 0.20f;
                } else {
                    const float su = u + panX;
                    const float w1 = fast_sin_turns(su * 3.0f + sv * 1.5f);
                    const float w2 = fast_sin_turns(sv * 5.0f - su * 2.5f + 0.18f);
                    const float w3 = fast_sin_turns(su * 13.0f + sv * 9.0f);
                    const int gx = static_cast<int>(std::floor(su * 32.0f));
                    const int gy = static_cast<int>(std::floor(sv * 18.0f));
                    const float grid = (((gx ^ gy) & 1) != 0) ? 0.08f : -0.08f;
                    const float base = 0.44f + 0.18f * w1 + 0.13f * w2 + 0.06f * w3 + grid;
                    r = base + 0.10f * w1;
                    g = base + 0.07f * w2;
                    b = base - 0.08f * w1 + 0.09f * w3;

                    if (inBoxY) {
                        const float dxBox = u - boxCx;
                        if (std::fabs(dxBox) < boxHx) {
                            const float stripe = fast_sin_turns((dxBox + dyBox) * 26.0f);
                            const float fx = (dxBox + boxHx) / (2.0f * boxHx);
                            const float fy = (dyBox + boxHy) / (2.0f * boxHy);
                            r = 0.20f + 0.65f * fx + 0.12f * stripe;
                            g = 0.25f + 0.55f * fy - 0.10f * stripe;
                            b = 0.78f - 0.45f * fx;
                        }
                    }

                    const float dxDisc = (u - discCx) * aspect;
                    const float dist2 = dxDisc * dxDisc + dyDisc2;
                    if (dist2 < discR2) {
                        const float ring = fast_sin_turns(std::sqrt(dist2) * 42.0f);
                        r = 0.84f + 0.12f * ring;
                        g = 0.52f - 0.18f * ring;
                        b = 0.18f + 0.14f * ring;
                    }
                }

                row[x] = to_u8(r) | (to_u8(g) << 8u) | (to_u8(b) << 16u) | 0xff000000u;
            }
        }
    }
};

struct BenchOptions {
    fs::path modelPath;
    fs::path runtimeDir;
    fs::path shaderDir;
    uint32_t warmupPairs = 16u;
    uint32_t measuredPairs = 32u; // per round (default 2 rounds ABBA => 64 measured pairs per arm)
    uint32_t rounds = 2u;
    uint32_t flowResolution = 540u;
    uint32_t postBackend = 0u;
    uint32_t postStrength = 35u;
    uint32_t adapterVendor = 0u;
    bool enableDebugLayer = false;
};

struct Fixture {
    DXGI_ADAPTER_DESC1 adapterDesc{};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> tsStartAlloc, tsEndAlloc, frameAlloc;
    ComPtr<ID3D12GraphicsCommandList> tsStartList, tsEndList, frameList;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> cutFlags;
    ComPtr<ID3D12QueryHeap> queryHeap;
    ComPtr<ID3D12Resource> queryReadback;
    ComPtr<ID3D12Resource> dest1440;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE dest1440Rtv{};
    std::unique_ptr<void, decltype(&CloseHandle)> fenceEvent{nullptr, CloseHandle};
    uint64_t fenceValue{};
    uint64_t timestampFreqHz{};
    bool debugLayerEnabled{};

    explicit Fixture(const BenchOptions& opts) : debugLayerEnabled(opts.enableDebugLayer) {
        if (opts.enableDebugLayer) {
            ComPtr<ID3D12Debug> debug;
            check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12GetDebugInterface");
            debug->EnableDebugLayer();
        }
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT hr = factory->EnumAdapters1(i, &candidate);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "EnumAdapters1");
            DXGI_ADAPTER_DESC1 desc{};
            check(candidate->GetDesc1(&desc), "GetDesc1");
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (!VfgDmlBackend::supports_vendor(desc.VendorId)) continue;
            if (opts.adapterVendor && desc.VendorId != opts.adapterVendor) continue;
            adapter = std::move(candidate);
            adapterDesc = desc;
            break;
        }
        require(adapter != nullptr, "No supported hardware GPU adapter (NVIDIA 0x10DE or AMD 0x1002) found");

        VfgDmlBackend::configure_dred(adapterDesc.VendorId);
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        if (opts.enableDebugLayer) {
            (void)device.As(&infoQueue);
        }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        check(queue->GetTimestampFrequency(&timestampFreqHz), "GetTimestampFrequency");
        require(timestampFreqHz > 0u, "GPU timestamp frequency is zero");

        auto makeCmd = [&](ComPtr<ID3D12CommandAllocator>& alloc, ComPtr<ID3D12GraphicsCommandList>& list) {
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)),
                "CreateCommandAllocator");
            check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                IID_PPV_ARGS(&list)), "CreateCommandList");
            check(list->Close(), "Close(init list)");
        };
        makeCmd(tsStartAlloc, tsStartList);
        makeCmd(tsEndAlloc, tsEndList);
        makeCmd(frameAlloc, frameList);

        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        fenceEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        require(fenceEvent != nullptr, "CreateEventW");

        // Zeroed shot-change flags buffer: no cuts fire so every subframe runs real interpolation.
        const uint64_t cutBytes = uint64_t{VfgShotChange::slot_count} * VfgShotChange::slot_bytes;
        cutFlags = make_buffer(cutBytes, D3D12_HEAP_TYPE_UPLOAD);
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        check(cutFlags->Map(0, &noRead, &mapped), "Map(cutFlags)");
        std::memset(mapped, 0, static_cast<size_t>(cutBytes));
        cutFlags->Unmap(0, nullptr);

        D3D12_QUERY_HEAP_DESC qhd{};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhd.Count = kMaxQueryCount;
        check(device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&queryHeap)), "CreateQueryHeap(TIMESTAMP)");
        queryReadback = make_buffer(256ull, D3D12_HEAP_TYPE_READBACK);

        // Shared offscreen 1440p RGBA8 render target matching swapchain surface flags in both arms.
        dest1440 = make_texture(kHighW, kHighH, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1u;
        check(device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvHeap)), "CreateDescriptorHeap(RTV)");
        dest1440Rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(dest1440.Get(), nullptr, dest1440Rtv);
    }

    ComPtr<ID3D12Resource> make_buffer(uint64_t bytes, D3D12_HEAP_TYPE heapType) const {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heapType;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const auto initState = heapType == D3D12_HEAP_TYPE_UPLOAD
            ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
        ComPtr<ID3D12Resource> res;
        check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initState,
            nullptr, IID_PPV_ARGS(&res)), "CreateCommittedResource(buffer)");
        return res;
    }

    ComPtr<ID3D12Resource> make_texture(uint32_t width, uint32_t height,
                                        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) const {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = width;
        rd.Height = height;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = kFormat;
        rd.SampleDesc.Count = 1u;
        rd.Flags = flags;
        ComPtr<ID3D12Resource> res;
        check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)), "CreateCommittedResource(texture)");
        return res;
    }

    void wait_queue() {
        check(queue->Signal(fence.Get(), ++fenceValue), "Queue::Signal");
        check(fence->SetEventOnCompletion(fenceValue, fenceEvent.get()), "Fence::SetEventOnCompletion");
        require(wait_for_fence_event({device.Get(), fence.Get(), fenceEvent.get(), fenceValue, 15000}) == WAIT_OBJECT_0,
            "GPU queue wait timeout or device lost");
    }

    void execute_and_wait(ID3D12GraphicsCommandList* list) {
        check(list->Close(), "CommandList::Close");
        ID3D12CommandList* lists[]{list};
        queue->ExecuteCommandLists(1, lists);
        wait_queue();
    }

    void submit_timestamp(ID3D12CommandAllocator* alloc, ID3D12GraphicsCommandList* list, uint32_t queryIndex) {
        check(alloc->Reset(), "ts allocator Reset");
        check(list->Reset(alloc, nullptr), "ts list Reset");
        list->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryIndex);
        check(list->Close(), "ts list Close");
        ID3D12CommandList* lists[]{list};
        queue->ExecuteCommandLists(1, lists);
    }

    std::array<uint64_t, kMaxQueryCount> read_timestamps(uint32_t count) const {
        std::array<uint64_t, kMaxQueryCount> out{};
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(count) * sizeof(uint64_t)};
        check(queryReadback->Map(0, &readRange, &mapped), "Map(queryReadback)");
        std::memcpy(out.data(), mapped, static_cast<size_t>(count) * sizeof(uint64_t));
        const D3D12_RANGE noWrite{0, 0};
        queryReadback->Unmap(0, &noWrite);
        return out;
    }

    std::vector<ComPtr<ID3D12Resource>> create_moving_inputs(const SceneGenerator& gen,
                                                             uint32_t width, uint32_t height) {
        std::vector<ComPtr<ID3D12Resource>> frames;
        frames.reserve(kSceneFrames);
        for (uint32_t i = 0; i < kSceneFrames; ++i) frames.push_back(make_texture(width, height));

        const auto texDesc = frames[0]->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0;
        UINT64 rowBytes = 0, totalBytes = 0;
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
        auto upload = make_buffer(totalBytes, D3D12_HEAP_TYPE_UPLOAD);

        for (uint32_t i = 0; i < kSceneFrames; ++i) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0, 0};
            check(upload->Map(0, &noRead, &mapped), "Map(scene upload)");
            gen.render_frame(i, width, height, static_cast<uint8_t*>(mapped) + fp.Offset, fp.Footprint.RowPitch);
            upload->Unmap(0, nullptr);

            check(frameAlloc->Reset(), "upload allocator Reset");
            check(frameList->Reset(frameAlloc.Get(), nullptr), "upload list Reset");
            const auto toDest = make_transition(frames[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            frameList->ResourceBarrier(1, &toDest);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = frames[i].Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = fp;
            frameList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            const auto toCommon = make_transition(frames[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            frameList->ResourceBarrier(1, &toCommon);
            execute_and_wait(frameList.Get());
        }
        return frames;
    }

    std::vector<uint32_t> readback_texture(ID3D12Resource* tex) {
        const auto desc = tex->GetDesc();
        const auto w = static_cast<uint32_t>(desc.Width);
        const auto h = desc.Height;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0;
        UINT64 rowBytes = 0, totalBytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &numRows, &rowBytes, &totalBytes);
        auto rb = make_buffer(totalBytes, D3D12_HEAP_TYPE_READBACK);

        check(frameAlloc->Reset(), "readback allocator Reset");
        check(frameList->Reset(frameAlloc.Get(), nullptr), "readback list Reset");
        const auto toSrc = make_transition(tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        frameList->ResourceBarrier(1, &toSrc);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        frameList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        const auto toCommon = make_transition(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        frameList->ResourceBarrier(1, &toCommon);
        execute_and_wait(frameList.Get());

        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(totalBytes)};
        check(rb->Map(0, &readRange, &mapped), "Map(readback)");
        std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
        const auto* base = static_cast<const uint8_t*>(mapped) + fp.Offset;
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(pixels.data() + static_cast<size_t>(y) * w,
                base + static_cast<size_t>(y) * fp.Footprint.RowPitch, static_cast<size_t>(w) * 4u);
        }
        const D3D12_RANGE noWrite{0, 0};
        rb->Unmap(0, &noWrite);
        return pixels;
    }

    void check_debug_messages() const {
        if (!debugLayerEnabled || !infoQueue) return;
        unsigned errors = 0;
        for (UINT64 i = 0; i < infoQueue->GetNumStoredMessages(); ++i) {
            SIZE_T size = 0;
            check(infoQueue->GetMessage(i, nullptr, &size), "InfoQueue::GetMessage(size)");
            std::vector<std::byte> storage(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            check(infoQueue->GetMessage(i, msg, &size), "InfoQueue::GetMessage");
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                if (++errors <= 10u) std::fprintf(stderr, "D3D12 ERROR: %s\n", msg->pDescription);
            }
        }
        std::printf("D3D12 debug layer errors=%u\n", errors);
        require(errors == 0u, "D3D12 validation errors detected");
    }
};

struct ArmSamples {
    std::vector<double> vfgMs;
    std::vector<double> resolve3xMs;
    std::vector<double> copy4xMs;
    std::vector<double> postDraw4xMs;
    std::vector<double> postTotal4xMs; // post copy4x + post draw4x
    std::vector<double> postSingleCopyMs;
    std::vector<double> postSingleDrawMs;
    std::vector<double> postGen3xDrawMs;
    std::vector<double> postOrig1xDrawMs;
    std::vector<double> totalMs;
    std::vector<double> cpuSubmitMs;
    std::vector<double> roundTotalP50Ms;
};

struct SanityReport {
    uint32_t rgbRange{};
    uint32_t minAlpha{255u};
    double madS1Orig{}, madS2Orig{}, madS3Orig{}, madS1S2{}, madS2S3{};
};

double rgb_mad(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    require(a.size() == b.size() && !a.empty(), "sanity image size mismatch");
    uint64_t sum = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const uint32_t pa = a[i], pb = b[i];
        sum += static_cast<uint64_t>(std::abs(static_cast<int>(pa & 255u) - static_cast<int>(pb & 255u)));
        sum += static_cast<uint64_t>(std::abs(static_cast<int>((pa >> 8u) & 255u) - static_cast<int>((pb >> 8u) & 255u)));
        sum += static_cast<uint64_t>(std::abs(static_cast<int>((pa >> 16u) & 255u) - static_cast<int>((pb >> 16u) & 255u)));
    }
    return static_cast<double>(sum) / (3.0 * static_cast<double>(a.size()));
}

SanityReport verify_sanity_images(const std::array<std::vector<uint32_t>, 4>& images) {
    SanityReport r{};
    uint32_t minRgb = 255u, maxRgb = 0u;
    for (const auto& img : images) {
        for (uint32_t px : img) {
            const uint32_t cr = px & 255u;
            const uint32_t cg = (px >> 8u) & 255u;
            const uint32_t cb = (px >> 16u) & 255u;
            const uint32_t ca = (px >> 24u) & 255u;
            minRgb = std::min({minRgb, cr, cg, cb});
            maxRgb = std::max({maxRgb, cr, cg, cb});
            r.minAlpha = std::min(r.minAlpha, ca);
        }
    }
    r.rgbRange = maxRgb > minRgb ? (maxRgb - minRgb) : 0u;
    r.madS1Orig = rgb_mad(images[0], images[3]);
    r.madS2Orig = rgb_mad(images[1], images[3]);
    r.madS3Orig = rgb_mad(images[2], images[3]);
    r.madS1S2 = rgb_mad(images[0], images[1]);
    r.madS2S3 = rgb_mad(images[1], images[2]);
    require(r.rgbRange >= 32u, "offscreen output is blank or constant");
    require(r.madS1Orig > 0.25 && r.madS2Orig > 0.25 && r.madS3Orig > 0.25,
        "generated subframes matched original frame (cut or stale copy)");
    require(r.madS1S2 > 0.25 && r.madS2S3 > 0.25,
        "adjacent generated subframes were indistinguishable");
    return r;
}

void run_round(Fixture& f, const SceneGenerator& sceneGen, const BenchOptions& opts,
               bool isPostArm, uint32_t roundIndex, bool runSanity, ArmSamples& out) {
    const uint32_t vfgW = isPostArm ? kLowW : kHighW;
    const uint32_t vfgH = isPostArm ? kLowH : kHighH;
    const char* armLabel = isPostArm ? "post_1080p" : "pre_1440p";

    auto inputs = f.create_moving_inputs(sceneGen, vfgW, vfgH);
    auto syntheticTex = f.make_texture(vfgW, vfgH);

    ComPtr<ID3D12Resource> fixedInput1080;
    std::unique_ptr<PostPass> postPass;
    nr::fg::ipc::PostScale postCfg{};
    if (isPostArm) {
        fixedInput1080 = f.make_texture(kLowW, kLowH);
        postPass = std::make_unique<PostPass>(f.device.Get(), fixedInput1080.Get(),
            nr::Extent{kHighW, kHighH}, opts.shaderDir);
        postCfg.mode = 1u;
        postCfg.strength = opts.postStrength;
        postCfg.backend = opts.postBackend;
        postCfg.deblurStrength = opts.postStrength;
        require(postCfg.valid(), "invalid PostScale settings");
    }

    ComPtr<ID3D12Fence> gateFence;
    check(f.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gateFence)), "CreateFence(gate)");
    uint64_t gateTarget = 1ull;

    VfgDmlBackend::Config cfg{};
    cfg.runtimeDirectory = opts.runtimeDir;
    cfg.model = opts.modelPath;
    cfg.width = vfgW;
    cfg.height = vfgH;
    cfg.format = kFormat;
    cfg.quality = 1u; // Medium
    cfg.flowResolution = opts.flowResolution;
    cfg.allowBudgetMix = false;
    cfg.enableGraphReplay = true;

    VfgDmlBackend backend(f.queue.Get(), cfg, f.cutFlags.Get());
    struct GateGuard {
        ID3D12Fence* fence{};
        uint64_t* target{};
        ~GateGuard() {
            if (fence && target) (void)fence->Signal(*target + 1ull);
        }
    } gateGuard{gateFence.Get(), &gateTarget};

    require(backend.graph_replay_active(), "Medium fixed-graph replay failed to activate");

    uint32_t usedBankMask = 0u;
    std::vector<double> roundVfg, roundRes, roundCopy, roundPostDraw, roundTotal, roundCpu;
    roundVfg.reserve(opts.measuredPairs);
    roundRes.reserve(opts.measuredPairs);
    roundCopy.reserve(opts.measuredPairs);
    roundPostDraw.reserve(opts.measuredPairs);
    roundTotal.reserve(opts.measuredPairs);
    roundCpu.reserve(opts.measuredPairs);

    auto execute_pair = [&](uint32_t pairOrdinal, bool measure,
                            std::array<std::vector<uint32_t>, 4>* sanityCapture) {
        const uint32_t prevIdx = pairOrdinal % kSceneFrames;
        const uint32_t currIdx = (pairOrdinal + 1u) % kSceneFrames;
        ID3D12Resource* prevTex = inputs[prevIdx].Get();
        ID3D12Resource* currTex = inputs[currIdx].Get();

        FgPairDesc pair{prevTex, currTex, pairOrdinal + 1ull, pairOrdinal + 2ull, kMultiplier, false};
        pair.plan = {kSubframes, {kTimesteps[0], kTimesteps[1], kTimesteps[2]}};
        pair.reservedBank = backend.try_reserve_bank();
        require(pair.reservedBank.has_value(), "failed to reserve VFG bank");
        pair.cutSlot = *pair.reservedBank;

        bool stageQueued = false;
        bool enqueued = false;
        uint64_t cpuSubmitNs = 0u;
        pair.onStageQueued = [&]() {
            stageQueued = true;
            f.submit_timestamp(f.tsStartAlloc.Get(), f.tsStartList.Get(), 0u);
        };
        pair.onEnqueued = [&](uint64_t workNs, uint64_t) {
            enqueued = true;
            cpuSubmitNs = workNs;
            f.submit_timestamp(f.tsEndAlloc.Get(), f.tsEndList.Get(), 1u);
        };

        const auto ticket = backend.try_submit_pair(pair, prevIdx, currIdx);
        require(ticket.has_value() && stageQueued && enqueued &&
            ticket->slotParity == *pair.reservedBank && ticket->lastSubmittedSub == kSubframes,
            "Medium 4x try_submit_pair failed");
        const auto pairStats = backend.last_pair_stats();
        require(pairStats.medBackboneRuns == 1u && pairStats.highBackboneRuns == 0u,
            "unexpected non-Medium backbone execution");

        // Wait for the submitted 4x pair before resolve_subframe (which requires subframe_ready).
        f.wait_queue();
        for (uint32_t sub = 1u; sub <= kSubframes; ++sub) {
            require(backend.subframe_ready(*ticket, sub), "subframe not ready after queue drain");
        }

        // Execute 3 generated subframe displays + 1 real/original frame display (1 command list per displayed frame).
        for (uint32_t disp = 0u; disp < kMultiplier; ++disp) {
            check(f.frameAlloc->Reset(), "frame allocator Reset");
            check(f.frameList->Reset(f.frameAlloc.Get(), nullptr), "frame list Reset");
            auto* cmd = f.frameList.Get();

            const bool generated = disp < kSubframes;
            uint32_t q = 2u + disp * (isPostArm ? 4u : 3u);
            const auto stamp = [&] { cmd->EndQuery(f.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q++); };
            stamp();
            if (generated) {
                backend.resolve_subframe(cmd, *ticket, syntheticTex.Get(), disp + 1u);
                stamp();
            }
            copy_common_texture(cmd, isPostArm ? fixedInput1080.Get() : f.dest1440.Get(),
                                generated ? syntheticTex.Get() : currTex);
            stamp();
            if (isPostArm) {
                postPass->record(cmd, f.dest1440.Get(), f.dest1440Rtv, postCfg);
                stamp();
            }
            if (!generated) {
                require(q == (isPostArm ? kPostQueryCount : kPreQueryCount), "timestamp count");
                cmd->ResolveQueryData(f.queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, q, f.queryReadback.Get(), 0);
            }
            f.execute_and_wait(cmd);

            if (sanityCapture) {
                (*sanityCapture)[disp] = f.readback_texture(f.dest1440.Get());
            }
        }

        // Rotate across all batch_capacity banks using gateFence, releasing every full ring.
        backend.retire_pair(*ticket, gateFence.Get(), gateTarget);
        if (measure) usedBankMask |= (1u << ticket->slotParity);
        if (((pairOrdinal + 1u) % batch_capacity) == 0u) {
            check(gateFence->Signal(gateTarget), "gateFence::Signal");
            ++gateTarget;
        }

        if (!measure) return;

        const uint64_t freq = f.timestampFreqHz;
        const auto ts = f.read_timestamps(isPostArm ? kPostQueryCount : kPreQueryCount);
        const double vfgMs = ticks_to_ms(ts[0], ts[1], freq, "vfg");
        double resSum = 0.0;
        double copySum = 0.0;
        double postDrawSum = 0.0;
        double genDrawSum = 0.0;
        double origDrawMs = 0.0;

        for (uint32_t i = 0; i < kMultiplier; ++i) {
            uint32_t q = 2u + i * (isPostArm ? 4u : 3u);
            if (i < kSubframes) {
                resSum += ticks_to_ms(ts[q], ts[q+1], freq, "resolve");
                ++q;
            }
            const double copy = ticks_to_ms(ts[q], ts[q+1], freq, "copy");
            copySum += copy;
            if (isPostArm) {
                const double draw = ticks_to_ms(ts[q+1], ts[q+2], freq, "post");
                postDrawSum += draw;
                if (i < kSubframes) genDrawSum += draw;
                else origDrawMs = draw;
                out.postSingleCopyMs.push_back(copy);
                out.postSingleDrawMs.push_back(draw);
            }
        }

        const double totalMs = vfgMs + resSum + copySum + postDrawSum;
        const double cpuMs = static_cast<double>(cpuSubmitNs) / 1'000'000.0;

        roundVfg.push_back(vfgMs);
        roundRes.push_back(resSum);
        roundCopy.push_back(copySum);
        roundPostDraw.push_back(postDrawSum);
        roundTotal.push_back(totalMs);
        roundCpu.push_back(cpuMs);

        out.vfgMs.push_back(vfgMs);
        out.resolve3xMs.push_back(resSum);
        out.copy4xMs.push_back(copySum);
        out.totalMs.push_back(totalMs);
        out.cpuSubmitMs.push_back(cpuMs);
        if (isPostArm) {
            out.postDraw4xMs.push_back(postDrawSum);
            out.postTotal4xMs.push_back(copySum + postDrawSum);
            out.postGen3xDrawMs.push_back(genDrawSum);
            out.postOrig1xDrawMs.push_back(origDrawMs);
        }
    };

    // Warmup phase (multiple of batch_capacity so every bank is primed and released cleanly).
    for (uint32_t k = 0u; k < opts.warmupPairs; ++k) {
        execute_pair(k, false, nullptr);
    }
    check(gateFence->Signal(gateTarget), "gateFence::Signal(warmup)");
    ++gateTarget;
    backend.synchronize();
    f.wait_queue();

    const auto refsBefore = backend.ref_counts();
    require(refsBefore.activeBanks == 0u, "active banks remained after warmup drain");

    // Measured phase.
    for (uint32_t k = 0u; k < opts.measuredPairs; ++k) {
        execute_pair(opts.warmupPairs + k, true, nullptr);
    }
    check(gateFence->Signal(gateTarget), "gateFence::Signal(measured)");
    ++gateTarget;
    backend.synchronize();
    f.wait_queue();

    const auto refsAfter = backend.ref_counts();
    const uint32_t fullBankMask = (1u << batch_capacity) - 1u;
    require(usedBankMask == fullBankMask, "benchmark did not exercise all DML banks");
    require(refsAfter.activeBanks == 0u, "active banks leaked after measured drain");
    require(refsAfter.totalPairSubmissions - refsBefore.totalPairSubmissions == opts.measuredPairs,
        "measured pair submission count mismatch");
    require(refsAfter.plainOrtRuns == 0u, "unexpected fallback to plain ORT during benchmark");
    const uint64_t ortReplays = refsAfter.graphReplayRuns - refsBefore.graphReplayRuns;
    const uint64_t hlslReplays = refsAfter.staticHlslReplays - refsBefore.staticHlslReplays;
    require(ortReplays == uint64_t{opts.measuredPairs} * kMed4xOrtReplaysPerPair,
        "unexpected Medium 4x ORT replay count");
    require(hlslReplays == uint64_t{opts.measuredPairs} * kMed4xHlslReplaysPerPair,
        "unexpected Medium 4x static HLSL replay count");

    const auto rVfg = summarize(roundVfg);
    const auto rRes = summarize(roundRes);
    const auto rCopy = summarize(roundCopy);
    const auto rPost = summarize(roundPostDraw);
    const auto rTot = summarize(roundTotal);
    const auto rCpu = summarize(roundCpu);
    out.roundTotalP50Ms.push_back(rTot.p50Ms);

    std::printf("round=%s#%u pairs=%u vfg_p50=%.3fms res3x_p50=%.3fms copy4x_p50=%.3fms "
                "post4x_p50=%.3fms total_p50=%.3fms cpu_submit_p50=%.3fms ort_replays=%llu hlsl_replays=%llu\n",
        armLabel, roundIndex, opts.measuredPairs,
        rVfg.p50Ms, rRes.p50Ms, rCopy.p50Ms, rPost.p50Ms, rTot.p50Ms, rCpu.p50Ms,
        static_cast<unsigned long long>(ortReplays), static_cast<unsigned long long>(hlslReplays));
    std::fflush(stdout);

    // Untimed post-measurement output readback sanity check once per arm.
    if (runSanity) {
        std::array<std::vector<uint32_t>, 4> sanityImages{};
        execute_pair(opts.warmupPairs + opts.measuredPairs, false, &sanityImages);
        check(gateFence->Signal(gateTarget), "gateFence::Signal(sanity)");
        ++gateTarget;
        backend.synchronize();
        f.wait_queue();
        const auto sr = verify_sanity_images(sanityImages);
        std::printf("sanity arm=%s rgb_range=%u min_alpha=%u mad(s1,orig)=%.2f mad(s2,orig)=%.2f "
                    "mad(s3,orig)=%.2f mad(s1,s2)=%.2f mad(s2,s3)=%.2f PASS\n",
            armLabel, sr.rgbRange, sr.minAlpha,
            sr.madS1Orig, sr.madS2Orig, sr.madS3Orig, sr.madS1S2, sr.madS2S3);
    }

    require(backend.close(), "VfgDmlBackend::close drain failed");
    f.wait_queue();
}

uint32_t parse_u32(const wchar_t* s, const char* name) {
    require(s && *s && s[0] != L'-', name);
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long long v = std::wcstoull(s, &end, 0);
    require(errno != ERANGE && end && *end == L'\0' && v <= std::numeric_limits<uint32_t>::max(), name);
    return static_cast<uint32_t>(v);
}

BenchOptions parse_args(int argc, wchar_t** argv) {
    BenchOptions opts{};
    opts.modelPath = fs::absolute(fs::path(argv[1]));
    opts.runtimeDir = fs::absolute(fs::path(argv[2]));
    opts.shaderDir = fs::current_path();

    for (int i = 3; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        auto next = [&](const char* name) -> const wchar_t* {
            require(i + 1 < argc, name);
            return argv[++i];
        };
        if (arg == L"--shader-dir") {
            opts.shaderDir = fs::absolute(fs::path(next("--shader-dir")));
        } else if (arg == L"--warmup") {
            opts.warmupPairs = parse_u32(next("--warmup"), "--warmup");
        } else if (arg == L"--pairs") {
            opts.measuredPairs = parse_u32(next("--pairs"), "--pairs");
        } else if (arg == L"--rounds") {
            opts.rounds = parse_u32(next("--rounds"), "--rounds");
        } else if (arg == L"--flow-res") {
            opts.flowResolution = parse_u32(next("--flow-res"), "--flow-res");
        } else if (arg == L"--post-backend") {
            opts.postBackend = parse_u32(next("--post-backend"), "--post-backend");
        } else if (arg == L"--post-strength") {
            opts.postStrength = parse_u32(next("--post-strength"), "--post-strength");
        } else if (arg == L"--adapter-vendor") {
            opts.adapterVendor = parse_u32(next("--adapter-vendor"), "--adapter-vendor");
        } else if (arg == L"--debug") {
            opts.enableDebugLayer = true;
        } else {
            throw std::invalid_argument("unknown benchmark option");
        }
    }

    require(opts.warmupPairs >= batch_capacity && (opts.warmupPairs % batch_capacity) == 0u,
        "--warmup must be a positive multiple of batch_capacity (8)");
    require(opts.measuredPairs >= batch_capacity && (opts.measuredPairs % batch_capacity) == 0u,
        "--pairs must be a positive multiple of batch_capacity (8)");
    require(opts.rounds >= 1u && opts.rounds <= 16u, "--rounds must be in 1..16");
    require(opts.flowResolution == 540u || opts.flowResolution == 720u ||
        opts.flowResolution == 864u || opts.flowResolution == 1080u,
        "--flow-res must be one of {540, 720, 864, 1080}");
    require(opts.postBackend <= 4u && opts.postStrength <= 100u,
        "invalid --post-backend or --post-strength");
    require(opts.adapterVendor == 0u || VfgDmlBackend::supports_vendor(opts.adapterVendor),
        "--adapter-vendor must be 0x10DE or 0x1002");
    return opts;
}

void print_summary(const Fixture& f, const BenchOptions& opts,
                   const ArmSamples& pre, const ArmSamples& post) {
    const auto preVfg = summarize(pre.vfgMs);
    const auto preRes = summarize(pre.resolve3xMs);
    const auto preCopy = summarize(pre.copy4xMs);
    const auto preTot = summarize(pre.totalMs);
    const auto preCpu = summarize(pre.cpuSubmitMs);

    const auto postVfg = summarize(post.vfgMs);
    const auto postRes = summarize(post.resolve3xMs);
    const auto postCopy = summarize(post.copy4xMs);
    const auto postDraw = summarize(post.postDraw4xMs);
    const auto postCombined = summarize(post.postTotal4xMs);
    const auto postSingleCopy = summarize(post.postSingleCopyMs);
    const auto postSingleDraw = summarize(post.postSingleDrawMs);
    const auto postGen3x = summarize(post.postGen3xDrawMs);
    const auto postOrig1x = summarize(post.postOrig1xDrawMs);
    const auto postTot = summarize(post.totalMs);
    const auto postCpu = summarize(post.cpuSubmitMs);

    auto drift_pct = [](const std::vector<double>& roundP50) -> double {
        if (roundP50.size() < 2u || roundP50.front() <= 0.0) return 0.0;
        return 100.0 * (roundP50.back() - roundP50.front()) / roundP50.front();
    };

    std::puts("\n=== Arm A: pre_1440p (Medium VfgDmlBackend 2560x1440 4x + 3x resolve + 4x output copy; pre-upscale EXCLUDED) ===");
    print_stats("vfg_1440p_gpu", preVfg);
    print_stats("resolve_3x_1440p_gpu", preRes);
    print_stats("output_copy_4x_1440p_gpu", preCopy);
    print_stats("total_pre_excl_upscale", preTot);
    print_stats("cpu_submit_wall", preCpu);
    if (pre.roundTotalP50Ms.size() >= 2u) {
        std::printf("  round_p50_drift=%.2f%% (first=%.3fms last=%.3fms)\n",
            drift_pct(pre.roundTotalP50Ms), pre.roundTotalP50Ms.front(), pre.roundTotalP50Ms.back());
    }

    std::puts("\n=== Arm B: post_1080p (Medium VfgDmlBackend 1920x1080 4x + 3x resolve + 4x fixedInput copy + 4x PostPass 1440p) ===");
    print_stats("vfg_1080p_gpu", postVfg);
    print_stats("resolve_3x_1080p_gpu", postRes);
    print_stats("post_copy_4x_1080p_gpu", postCopy);
    print_stats("post_draw_4x_1440p_gpu", postDraw);
    print_stats("post_copy_plus_draw_4x", postCombined);
    print_stats("post_single_copy_1080p", postSingleCopy);
    print_stats("post_single_draw_1440p", postSingleDraw);
    print_stats("post_gen_3x_draw_1440p", postGen3x);
    print_stats("post_orig_1x_draw_1440p", postOrig1x);
    print_stats("total_post_gpu", postTot);
    print_stats("cpu_submit_wall", postCpu);
    if (post.roundTotalP50Ms.size() >= 2u) {
        std::printf("  round_p50_drift=%.2f%% (first=%.3fms last=%.3fms)\n",
            drift_pct(post.roundTotalP50Ms), post.roundTotalP50Ms.front(), post.roundTotalP50Ms.back());
    }

    const double vfgSavingsP50 = preVfg.p50Ms - postVfg.p50Ms;
    const double vfgSavingsPct = preVfg.p50Ms > 0.0 ? (100.0 * vfgSavingsP50 / preVfg.p50Ms) : 0.0;
    const double netDeltaP50 = postTot.p50Ms - preTot.p50Ms;
    const double netDeltaPct = preTot.p50Ms > 0.0 ? (100.0 * netDeltaP50 / preTot.p50Ms) : 0.0;
    const double netDeltaMean = postTot.meanMs - preTot.meanMs;
    const double netDeltaP90 = postTot.p90Ms - preTot.p90Ms;
    const double speedupRatio = postTot.p50Ms > 0.0 ? (preTot.p50Ms / postTot.p50Ms) : 0.0;

    constexpr double kPairBudget60HzMs = 1000.0 / 60.0;
    constexpr double kDispBudget240HzMs = 1000.0 / 240.0;

    std::puts("\n=== Comparison (4x pair = 3 generated + 1 real; GPU queue timestamps) ===");
    std::printf("  VFG-only savings (1440p -> 1080p):   p50=%+.3f ms (%+.2f%%) [%.3f -> %.3f ms]\n",
        vfgSavingsP50, vfgSavingsPct, preVfg.p50Ms, postVfg.p50Ms);
    std::printf("  Post-pass cost (4x copy + 4x draw):  p50=%.3f ms (copy4x=%.3f ms + draw4x=%.3f ms; 1x draw=%.3f ms)\n",
        postCombined.p50Ms, postCopy.p50Ms, postDraw.p50Ms, postSingleDraw.p50Ms);
    std::printf("  CONSERVATIVE net (pre_upscale EXCLUDED): post - pre = %+.3f ms (%+.2f%%) p50 | %+.3f ms mean | %+.3f ms p90 | ratio=%.3fx\n",
        netDeltaP50, netDeltaPct, netDeltaMean, netDeltaP90, speedupRatio);
    std::printf("  60->240 Hz GPU budget share (p50):   pre=%.1f%% (%.3f ms/pair, %.3f ms/disp) | post=%.1f%% (%.3f ms/pair, %.3f ms/disp) [pair=%.3f disp=%.3f ms]\n",
        100.0 * preTot.p50Ms / kPairBudget60HzMs, preTot.p50Ms, preTot.p50Ms / 4.0,
        100.0 * postTot.p50Ms / kPairBudget60HzMs, postTot.p50Ms, postTot.p50Ms / 4.0,
        kPairBudget60HzMs, kDispBudget240HzMs);


    std::printf("\n=== Methodology & Exclusions ===\n"
                "  adapter=%ls vendor=0x%04x device=0x%04x vram=%llu MiB ts_freq=%llu Hz debug_layer=%d\n"
                "  vfg_config: Medium(quality=1) 4x(t=0.25,0.50,0.75) flow_res=%u format=RGBA8 graph_replay=1\n"
                "  post_config: PostPass(1920x1080->2560x1440 RGBA8) mode=1 strength=%u backend=%u shaders=%ls\n"
                "  protocol: counterbalanced %s rounds=%u warmup=%u/round measured=%u/round (%u total pairs/arm, %u post draws)\n"
                "  included: real Medium DML+HLSL VFG, 3x real resolve_subframe, 4x unconditional CopyResource (offscreen/fixedInput), 4x real PostPass RTV draws\n"
                "  excluded: OBS pre-VFG 1080p->1440p upscale (conservative vs post), DXGI Present/VSync, IPC copy, guard chain (HudLock/Border/AntiFlicker/ShotChange), live OBS/game, Intel/XeFG DLL\n",
        f.adapterDesc.Description, f.adapterDesc.VendorId, f.adapterDesc.DeviceId,
        static_cast<unsigned long long>(f.adapterDesc.DedicatedVideoMemory / (1024ull * 1024ull)),
        static_cast<unsigned long long>(f.timestampFreqHz), int(f.debugLayerEnabled),
        opts.flowResolution, opts.postStrength, opts.postBackend, opts.shaderDir.c_str(),
        opts.rounds == 1u ? "AB" : "ABBA", opts.rounds, opts.warmupPairs, opts.measuredPairs,
        opts.rounds * opts.measuredPairs, opts.rounds * opts.measuredPairs * kMultiplier);
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
            std::puts("vfg_post_bench MODEL RUNTIME [--debug] [--pairs N] [--warmup N] [--rounds N] "
                      "[--post-backend 0..4] [--post-strength 0..100] [--shader-dir DIR] [--flow-res HEIGHT] [--adapter-vendor ID]");
            return 0;
        }
        if (argc < 3 || !argv[1] || !*argv[1] || !argv[2] || !*argv[2]) {
            std::puts("SKIP: model (nvVFXVideoFrameGeneration.dll) and runtime directory arguments required");
            return 77;
        }
        const BenchOptions opts = parse_args(argc, argv);
        Fixture fixture(opts);
        const SceneGenerator sceneGen;

        std::printf("vfg_post_bench: adapter=%ls vendor=0x%04x ts_freq=%llu Hz flow_res=%u "
                    "post=(mode=1 strength=%u backend=%u) warmup=%u pairs=%u/round rounds=%u%s\n",
            fixture.adapterDesc.Description, fixture.adapterDesc.VendorId,
            static_cast<unsigned long long>(fixture.timestampFreqHz), opts.flowResolution,
            opts.postStrength, opts.postBackend, opts.warmupPairs, opts.measuredPairs, opts.rounds,
            opts.enableDebugLayer ? " [D3D12 DEBUG LAYER ON - TIMINGS PERTURBED]" : "");

        ArmSamples pre{}, post{};
        try {
            for (uint32_t r = 0; r < opts.rounds; ++r) {
                const bool first = (r & 1u) != 0;
                for (bool isPost : {first, !first})
                    run_round(fixture, sceneGen, opts, isPost, r, r == 0, isPost ? post : pre);
            }
        } catch (...) {
            fixture.check_debug_messages();
            throw;
        }

        fixture.check_debug_messages();
        print_summary(fixture, opts, pre, post);
        return 0;
    } catch (const std::exception& err) {
        std::fprintf(stderr, "FAIL: %s\n", err.what());
        return 1;
    }
}
