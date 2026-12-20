// SPDX-License-Identifier: GPL-3.0-only
// Before/after benchmark for the Veyra 2.2.5 NR guide chain on real NVOF:
// runs D3D12Guides over identical synthetic 1080p sequences with
//   arm "mode1-legacy" = pre-port recommended path (legacy nr_guides.cso main, bilinear + soft lock)
//   arm "mode1-veyra"  = FlowRefine -> FlowFill -> FlowSubpixel -> HudProtect -> NrMotionMedian
//   arm "mode0-legacy" = pre-port refined path (legacy nr_guides.cso main, joint bilateral)
//   arm "mode0-veyra"  = NvofDensify -> HudProtect -> NrMotionMedian
// and reports ground-truth EPE / outlier rate, motion-compensated warp PSNR (ghosting),
// HUD-zone warp PSNR and guide GPU submission latency.
#include "nr_guides.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace nr;

namespace {
constexpr uint32_t kWidth = 1920, kHeight = 1080;
void check(HRESULT hr, const char* what) { if (FAILED(hr)) throw std::runtime_error(what); }
int64_t qpc() { LARGE_INTEGER c{}; QueryPerformanceCounter(&c); return c.QuadPart; }
double qpc_ms(int64_t a, int64_t b) {
    LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
    return f.QuadPart ? 1000.0 * static_cast<double>(b - a) / static_cast<double>(f.QuadPart) : 0.0;
}
float half_to_float(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    if (exp == 0) {
        if (!mant) { float z = 0.0f; std::memcpy(&z, &sign, 4); return z; }
        float val = std::ldexp(static_cast<float>(mant), -24);
        return sign ? -val : val;
    }
    if (exp == 0x1fu) return NAN;
    const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
    float out = 0.0f; std::memcpy(&out, &bits, 4); return out;
}

// Procedural textured base image: smooth multi-scale sinusoids + deterministic hash detail.
struct Rgb { uint8_t r, g, b; };
Rgb base_texture(int x, int y, float seed) {
    const float fx = static_cast<float>(x), fy = static_cast<float>(y);
    const float v = 0.5f + 0.22f * std::sin(0.045f * fx + 0.020f * fy + seed) +
        0.16f * std::sin(0.090f * fy - 0.060f * fx + 0.5f * seed + 1.1f) +
        0.08f * std::sin(0.210f * fx + 0.130f * fy + 0.3f * seed);
    uint32_t h = static_cast<uint32_t>(x * 73856093) ^ static_cast<uint32_t>(y * 19349663) ^
        static_cast<uint32_t>(seed * 83492791.0f);
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    const float detail = (static_cast<float>(h & 255u) / 255.0f - 0.5f) * 0.05f;
    const float v2 = v + detail;
    const auto c8 = [](float u) { return static_cast<uint8_t>(std::clamp(std::lround(u * 255.0f), 0L, 255L)); };
    return {c8(v2 + 0.045f * std::sin(0.031f * fx + 0.017f * fy + seed)),
            c8(v2),
            c8(v2 + 0.06f * std::sin(0.023f * fy - 0.029f * fx + 2.0f + seed))};
}

struct HudRect { int x0, y0, x1, y1; };
constexpr std::array<HudRect, 4> kHudRects{{ {80, 60, 360, 140}, {620, 940, 1300, 1010},
    {900, 534, 1020, 546}, {954, 480, 966, 600} }};
bool in_hud(int x, int y) {
    for (const auto& r : kHudRects)
        if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) return true;
    return false;
}
bool near_hud(int x, int y, int radius) {
    for (const auto& r : kHudRects)
        if (x >= r.x0 - radius && x < r.x1 + radius && y >= r.y0 - radius && y < r.y1 + radius) return true;
    return false;
}
uint8_t hud_value(int x, int y) {
    return ((((x * 13 + y * 7 + (x * y) % 5) % 3) == 0) ? 240 : 24);
}

enum class Scenario { NonRepeat, Repeat, Hud };
const char* scenario_name(Scenario s) {
    return s == Scenario::NonRepeat ? "nonrepeat" : s == Scenario::Repeat ? "repeat" : "hud_subtitle";
}

struct Scene {
    uint32_t w{}, h{};
    std::vector<std::vector<uint8_t>> frames;
    std::vector<float> gtX, gtY;
    std::vector<uint8_t> hudMask;
};
Scene make_scene(Scenario scenario, uint32_t pairs) {
    Scene s; s.w = kWidth; s.h = kHeight;
    s.frames.resize(pairs + 1, std::vector<uint8_t>(static_cast<size_t>(kWidth) * kHeight * 4));
    s.gtX.assign(static_cast<size_t>(kWidth) * kHeight, 0.0f);
    s.gtY.assign(static_cast<size_t>(kWidth) * kHeight, 0.0f);
    s.hudMask.assign(static_cast<size_t>(kWidth) * kHeight, 0);
    for (uint32_t k = 0; k <= pairs; ++k) {
        auto& f = s.frames[k];
        const int sx = scenario == Scenario::Repeat ? 0 : static_cast<int>(k) * 3;
        const int sy = scenario == Scenario::Repeat ? 0 : -static_cast<int>(k) * 2;
        for (uint32_t y = 0; y < s.h; ++y) for (uint32_t x = 0; x < s.w; ++x) {
            const size_t pi = static_cast<size_t>(y) * s.w + x;
            Rgb c{};
            if (scenario == Scenario::Hud && in_hud(static_cast<int>(x), static_cast<int>(y))) {
                const uint8_t g = hud_value(static_cast<int>(x), static_cast<int>(y));
                c = {g, g, g};
                s.hudMask[pi] = 1;
            } else {
                c = base_texture(static_cast<int>(x) - sx, static_cast<int>(y) - sy, scenario == Scenario::Repeat ? 0.7f : 1.3f);
            }
            const size_t i = pi * 4;
            f[i] = c.b; f[i + 1] = c.g; f[i + 2] = c.r; f[i + 3] = 255;
        }
    }
    // cur(x,y) = B(x-3k, y+2k); prev(u,v) = B(u-3(k-1), v+2(k-1)) -> prev(x-3, y+2) = cur(x,y).
    if (scenario != Scenario::Repeat) {
        for (uint32_t y = 0; y < s.h; ++y) for (uint32_t x = 0; x < s.w; ++x) {
            const size_t pi = static_cast<size_t>(y) * s.w + x;
            if (scenario == Scenario::Hud && s.hudMask[pi]) { s.gtX[pi] = 0.0f; s.gtY[pi] = 0.0f; }
            else { s.gtX[pi] = -3.0f; s.gtY[pi] = 2.0f; }
        }
    }
    return s;
}

float luma_at(const std::vector<uint8_t>& f, uint32_t w, uint32_t h, int x, int y) {
    x = std::clamp(x, 0, static_cast<int>(w) - 1);
    y = std::clamp(y, 0, static_cast<int>(h) - 1);
    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
    return 0.2126f * static_cast<float>(f[i + 2]) + 0.7152f * static_cast<float>(f[i + 1]) + 0.0722f * static_cast<float>(f[i]);
}
float bilinear_luma(const std::vector<uint8_t>& f, uint32_t w, uint32_t h, float x, float y) {
    const float cx = std::clamp(x, 0.0f, static_cast<float>(w - 1));
    const float cy = std::clamp(y, 0.0f, static_cast<float>(h - 1));
    const int x0 = static_cast<int>(std::floor(cx)), y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(x0 + 1, static_cast<int>(w) - 1), y1 = std::min(y0 + 1, static_cast<int>(h) - 1);
    const float fx = cx - static_cast<float>(x0), fy = cy - static_cast<float>(y0);
    const float a = luma_at(f, w, h, x0, y0), b = luma_at(f, w, h, x1, y0);
    const float c = luma_at(f, w, h, x0, y1), d = luma_at(f, w, h, x1, y1);
    return (a * (1.0f - fx) + b * fx) * (1.0f - fy) + (c * (1.0f - fx) + d * fx) * fy;
}

struct Metrics {
    double epe = 0, outlierPct = 0, warpPsnr = -1, zeroPsnr = -1;
    double hudEpe = -1, hudWarpPsnr = -1, hudZeroPsnr = -1;
    double motionNonZeroPct = 0;
};
Metrics evaluate(const Scene& s, const std::vector<uint8_t>& cur, const std::vector<uint8_t>& prev,
    const std::vector<float>& mv)
{
    const auto psnr = [](double mse) { return mse > 1e-12 ? 10.0 * std::log10(1.0 / mse) : 99.0; };
    double epeSum = 0, warpSe = 0, zeroSe = 0;
    double hudEpeSum = 0, hudWarpSe = 0, hudZeroSe = 0;
    size_t n = 0, outliers = 0, hudN = 0, nonZero = 0;
    for (uint32_t y = 64; y + 64 < s.h; ++y) for (uint32_t x = 64; x + 64 < s.w; ++x) {
        const size_t pi = static_cast<size_t>(y) * s.w + x;
        const float mx = mv[pi * 2], my = mv[pi * 2 + 1];
        if (!std::isfinite(mx) || !std::isfinite(my)) continue;
        const float cx = luma_at(cur, s.w, s.h, static_cast<int>(x), static_cast<int>(y));
        const float wz = bilinear_luma(prev, s.w, s.h, static_cast<float>(x) + mx, static_cast<float>(y) + my);
        const float z = luma_at(prev, s.w, s.h, static_cast<int>(x), static_cast<int>(y));
        const float se = (wz - cx) / 255.0f, ze = (z - cx) / 255.0f;
        if (s.hudMask[pi]) {
            const double e = std::hypot(static_cast<double>(mx - s.gtX[pi]), static_cast<double>(my - s.gtY[pi]));
            hudEpeSum += e;
            hudWarpSe += static_cast<double>(se) * se;
            hudZeroSe += static_cast<double>(ze) * ze;
            ++hudN;
            continue;
        }
        if (near_hud(static_cast<int>(x), static_cast<int>(y), 6)) continue;
        if (std::fabs(mx) > 1e-3f || std::fabs(my) > 1e-3f) ++nonZero;
        const double e = std::hypot(static_cast<double>(mx - s.gtX[pi]), static_cast<double>(my - s.gtY[pi]));
        epeSum += e;
        if (e > 0.5) ++outliers;
        warpSe += static_cast<double>(se) * se;
        zeroSe += static_cast<double>(ze) * ze;
        ++n;
    }
    Metrics m;
    m.hudEpe = m.hudWarpPsnr = m.hudZeroPsnr = -1.0;
    if (n) {
        m.epe = epeSum / static_cast<double>(n);
        m.outlierPct = 100.0 * static_cast<double>(outliers) / static_cast<double>(n);
        m.warpPsnr = psnr(warpSe / static_cast<double>(n));
        m.zeroPsnr = psnr(zeroSe / static_cast<double>(n));
        m.motionNonZeroPct = 100.0 * static_cast<double>(nonZero) / static_cast<double>(n);
    }
    if (hudN) {
        m.hudEpe = hudEpeSum / static_cast<double>(hudN);
        m.hudWarpPsnr = psnr(hudWarpSe / static_cast<double>(hudN));
        m.hudZeroPsnr = psnr(hudZeroSe / static_cast<double>(hudN));
    }
    return m;
}

struct Arm { const char* name; uint32_t mode; bool legacy; };

struct Runner {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> readyFence, ownFence;
    HANDLE ownEvent = nullptr, guideEvent = nullptr;
    uint64_t readyValue = 0, ownValue = 0;
    ComPtr<ID3D12Resource> tex[2], rb;
    std::array<size_t, 2> pingpong{0, 1};
    std::vector<std::byte> shader;

    void init(const std::vector<uint8_t>& cso) {
        shader.resize(cso.size());
        std::memcpy(shader.data(), cso.data(), cso.size());
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{}; adapter->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            adapter.Reset();
        }
        if (!adapter) throw std::runtime_error("no hardware adapter");
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12 device");
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "list");
        check(list->Close(), "list close");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&readyFence)), "ready fence");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ownFence)), "own fence");
        ownEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        guideEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (int i = 0; i < 2; ++i) {
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = kWidth; rd.Height = kHeight; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rd.SampleDesc.Count = 1;
            check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(&tex[i])), "analysis tex");
        }
        D3D12_HEAP_PROPERTIES rbHeap{}; rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC motionDesc{}; motionDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        motionDesc.Width = kWidth; motionDesc.Height = kHeight; motionDesc.DepthOrArraySize = 1; motionDesc.MipLevels = 1;
        motionDesc.Format = DXGI_FORMAT_R16G16_FLOAT; motionDesc.SampleDesc.Count = 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT motionFp{}; UINT64 motionTotal = 0;
        device->GetCopyableFootprints(&motionDesc, 0, 1, 0, &motionFp, nullptr, nullptr, &motionTotal);
        D3D12_RESOURCE_DESC rbd{}; rbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbd.Width = motionTotal; rbd.Height = 1; rbd.DepthOrArraySize = 1; rbd.MipLevels = 1;
        rbd.SampleDesc.Count = 1; rbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        check(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&rb)), "motion readback");
    }
    void waitOwn() {
        check(ownFence->SetEventOnCompletion(ownValue, ownEvent), "own wait arm");
        if (WaitForSingleObject(ownEvent, 3000) != WAIT_OBJECT_0) throw std::runtime_error("own fence timeout");
    }
    void uploadAndSubmit(uint32_t idx, const std::vector<uint8_t>& frame) {
        D3D12_RESOURCE_DESC rd = tex[idx]->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0;
        device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES upHeap{}; upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC upd{}; upd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; upd.Width = total;
        upd.Height = 1; upd.DepthOrArraySize = 1; upd.MipLevels = 1; upd.SampleDesc.Count = 1;
        upd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> up;
        check(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&up)), "upload buffer");
        void* mapped = nullptr;
        check(up->Map(0, nullptr, &mapped), "upload map");
        for (uint32_t y = 0; y < kHeight; ++y)
            std::memcpy(static_cast<uint8_t*>(mapped) + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
                frame.data() + static_cast<size_t>(y) * kWidth * 4, kWidth * 4);
        up->Unmap(0, nullptr);
        check(allocator->Reset(), "allocator reset");
        check(list->Reset(allocator.Get(), nullptr), "list reset");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = tex[idx].Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dl{tex[idx].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        D3D12_TEXTURE_COPY_LOCATION sl{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
        list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        list->ResourceBarrier(1, &b);
        check(list->Close(), "upload list close");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(readyFence.Get(), ++readyValue), "upload signal");
        check(readyFence->SetEventOnCompletion(readyValue, ownEvent), "upload wait arm");
        if (WaitForSingleObject(ownEvent, 3000) != WAIT_OBJECT_0) throw std::runtime_error("upload wait timeout");
    }
    std::vector<float> readMotion(D3D12Guides& guide, ID3D12Fence* completeFence, uint64_t completeValue) {
        check(allocator->Reset(), "allocator reset");
        check(list->Reset(allocator.Get(), nullptr), "list reset");
        ID3D12Resource* motion = guide.result()->motion;
        D3D12_RESOURCE_DESC rd = motion->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 total = 0;
        device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = motion;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
        D3D12_TEXTURE_COPY_LOCATION sl{motion, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        list->ResourceBarrier(1, &b);
        check(list->Close(), "motion copy list");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(ownFence.Get(), ++ownValue), "copy signal");
        waitOwn();
        void* mapped = nullptr;
        const HRESULT mapHr = rb->Map(0, nullptr, &mapped);
        if (FAILED(mapHr)) {
            char message[160];
            std::snprintf(message, sizeof message, "rb map hr=0x%08lx removed=0x%08lx",
                static_cast<unsigned long>(mapHr), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
            throw std::runtime_error(message);
        }
        std::vector<float> mv(static_cast<size_t>(kWidth) * kHeight * 2);
        for (uint32_t y = 0; y < kHeight; ++y) {
            const uint8_t* row = static_cast<const uint8_t*>(mapped) + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch;
            for (uint32_t x = 0; x < kWidth; ++x) {
                uint16_t h[2]{};
                std::memcpy(h, row + static_cast<size_t>(x) * 4, 4);
                mv[(static_cast<size_t>(y) * kWidth + x) * 2] = half_to_float(h[0]);
                mv[(static_cast<size_t>(y) * kWidth + x) * 2 + 1] = half_to_float(h[1]);
            }
        }
        rb->Unmap(0, nullptr);
        (void)completeFence; (void)completeValue;
        return mv;
    }
};

struct ArmResult { std::vector<double> latMs; std::vector<Metrics> samples; };

ArmResult run_arm(Runner& r, const Scene& scene, const Arm& arm, uint32_t pairs) {
    auto guide = std::make_unique<D3D12Guides>(r.device.Get(), r.queue.Get(), Extent{kWidth, kHeight},
        std::span<const std::byte>(r.shader.data(), r.shader.size()), 16666667ull);
    ArmResult out;
    std::optional<FlowImage> previous;
    for (uint32_t k = 0; k <= pairs; ++k) {
        const uint32_t idx = k & 1u;
        r.uploadAndSubmit(idx, scene.frames[k]);
        const JobKey key{FrameKey{0x4242u, 1u, k + 1u}, 1u, 1u, k + 1u};
        const FlowImage current{key, r.tex[idx].Get(), NV_OF_FENCE_POINT{r.readyFence.Get(), r.readyValue}};
        const bool reset = (k == 0);
        const FlowInput in{current, reset ? nullptr : (previous ? &*previous : nullptr),
            Extent{kWidth, kHeight}, Rect{0, 0, kWidth, kHeight}, reset, arm.mode, arm.legacy};
        const int64_t t0 = qpc();
        const FlowProblem problem = guide->submit(in);
        if (problem != FlowProblem::None)
            throw std::runtime_error(std::string("guide submit failed arm=") + arm.name + " pair=" + std::to_string(k) +
                " code=" + std::to_string(static_cast<int>(problem)));
        const FlowResult* res = guide->result();
        if (!res || !res->complete.fence) throw std::runtime_error("no guide result");
        check(res->complete.fence->SetEventOnCompletion(res->complete.value, r.guideEvent), "guide wait arm");
        if (WaitForSingleObject(r.guideEvent, 5000) != WAIT_OBJECT_0) throw std::runtime_error("guide complete timeout");
        const int64_t t1 = qpc();
        std::vector<float> mv;
        if (k >= 1) {
            mv = r.readMotion(*guide, res->complete.fence, res->complete.value);
            out.latMs.push_back(qpc_ms(t0, t1));
        }
        check(r.readyFence->SetEventOnCompletion(r.readyValue, r.ownEvent), "consumer wait arm");
        if (WaitForSingleObject(r.ownEvent, 3000) != WAIT_OBJECT_0) throw std::runtime_error("consumer wait timeout");
        const NV_OF_FENCE_POINT consumer{r.readyFence.Get(), r.readyValue};
        if (!guide->collect(key, consumer)) throw std::runtime_error("guide collect failed");
        if (k >= 1 && (k >= pairs - 1)) out.samples.push_back(evaluate(scene, scene.frames[k], scene.frames[k - 1], mv));
        previous.emplace(current);
    }
    guide.reset();
    return out;
}

Metrics average_metrics(const std::vector<Metrics>& v) {
    Metrics m;
    m.epe = m.outlierPct = m.warpPsnr = m.zeroPsnr = 0.0;
    m.hudEpe = m.hudWarpPsnr = m.hudZeroPsnr = 0.0;
    m.motionNonZeroPct = 0.0;
    if (v.empty()) return m;
    for (const auto& s : v) {
        m.epe += s.epe; m.outlierPct += s.outlierPct; m.warpPsnr += s.warpPsnr; m.zeroPsnr += s.zeroPsnr;
        m.hudEpe += s.hudEpe; m.hudWarpPsnr += s.hudWarpPsnr; m.hudZeroPsnr += s.hudZeroPsnr;
        m.motionNonZeroPct += s.motionNonZeroPct;
    }
    const double n = static_cast<double>(v.size());
    m.epe /= n; m.outlierPct /= n; m.warpPsnr /= n; m.zeroPsnr /= n;
    m.hudEpe /= n; m.hudWarpPsnr /= n; m.hudZeroPsnr /= n; m.motionNonZeroPct /= n;
    return m;
}
double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc < 2) {
            std::fprintf(stderr, "usage: veyra_guide_bench <nr_guides.cso> [pairs=5]\n");
            return 2;
        }
        std::ifstream ifs(argv[1], std::ios::binary | std::ios::ate);
        if (!ifs) throw std::runtime_error("cannot open nr_guides.cso");
        const auto csoSize = static_cast<size_t>(ifs.tellg());
        ifs.seekg(0);
        std::vector<uint8_t> cso(csoSize);
        if (!ifs.read(reinterpret_cast<char*>(cso.data()), static_cast<std::streamsize>(csoSize)))
            throw std::runtime_error("cso read");
        const uint32_t pairs = argc > 2 ? static_cast<uint32_t>(std::max(2, std::atoi(argv[2]))) : 5u;
        const std::string onlyScenario = argc > 3 ? argv[3] : "all";
        const std::string onlyArm = argc > 4 ? argv[4] : "all";
        Runner* r = new Runner();
        r->init(cso);
        const std::array<Arm, 4> arms{{ {"mode1-legacy", 1u, true}, {"mode1-veyra", 1u, false},
            {"mode0-legacy", 0u, true}, {"mode0-veyra", 0u, false} }};
        for (const Scenario scenario : { Scenario::NonRepeat, Scenario::Hud, Scenario::Repeat }) {
            if (onlyScenario != "all" && onlyScenario != scenario_name(scenario)) continue;
            Scene scene = make_scene(scenario, pairs);
            for (const auto& arm : arms) {
                if (onlyArm != "all" && onlyArm != arm.name) continue;
                const ArmResult res = run_arm(*r, scene, arm, pairs);
                const Metrics m = average_metrics(res.samples);
                const double latP50 = median_of(res.latMs);
                double latMin = res.latMs.empty() ? 0.0 : *std::min_element(res.latMs.begin(), res.latMs.end());
                std::printf("VEYRA_BENCH {\"scenario\":\"%s\",\"arm\":\"%s\",\"mode\":%u,\"legacy\":%d,"
                    "\"pairs\":%u,\"epe\":%.4f,\"outlierPct\":%.3f,\"warpPsnr\":%.3f,\"zeroPsnr\":%.3f,"
                    "\"hudEpe\":%.4f,\"hudWarpPsnr\":%.3f,\"hudZeroPsnr\":%.3f,\"motionNonZeroPct\":%.2f,"
                    "\"guideMsP50\":%.3f,\"guideMsMin\":%.3f}\n",
                    scenario_name(scenario), arm.name, arm.mode, arm.legacy ? 1 : 0, pairs,
                    m.epe, m.outlierPct, m.warpPsnr, m.zeroPsnr, m.hudEpe, m.hudWarpPsnr, m.hudZeroPsnr,
                    m.motionNonZeroPct, latP50, latMin);
                std::fflush(stdout);
            }
        }
        std::fflush(stdout);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL veyra_guide_bench: %s\n", e.what());
        return 1;
    }
}
