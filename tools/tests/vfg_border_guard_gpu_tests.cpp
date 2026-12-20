// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - self-contained D3D12 Debug Layer GPU suite covering 4-band repair, FastFlow, sRGB/scRGB/PQ, backend/flow gating, predication, and bypass.
#include "vfg_border_guard.h"
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;
using nr::fg::vfg::ImportedFlow;
using nr::fg::vfg::VfgBorderGuard;
using nr::fg::ipc::FlowOwner;
using nr::fg::ipc::FlowProvenance;

namespace {

void require(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

void checked(HRESULT hr, const char* what)
{
    if (FAILED(hr)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s failed hr=0x%08X", what, static_cast<unsigned>(hr));
        throw std::runtime_error(buf);
    }
}

uint16_t float_to_half(float f) noexcept
{
    uint32_t x = 0;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16u) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (mant >> 13u));
}

float half_to_float(uint16_t h) noexcept
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = sign;
    if (exp == 0) {
        if (mant != 0) {
            float v = static_cast<float>(mant) * (1.0f / 16777216.0f);
            return (h & 0x8000u) ? -v : v;
        }
    } else if (exp == 31) {
        bits |= 0x7F800000u | (mant << 13u);
    } else {
        bits |= ((exp + 112u) << 23u) | (mant << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}

double nits_to_pq(double nits) noexcept
{
    const double l = std::clamp(nits / 10000.0, 0.0, 1.0);
    const double p = std::pow(l, 2610.0 / 16384.0);
    return std::pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) / (1.0 + (2392.0 / 128.0) * p), 2523.0 / 32.0);
}

uint32_t pack_rgba8(double r, double g, double b) noexcept
{
    const auto q = [](double v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)); };
    return q(r) | (q(g) << 8u) | (q(b) << 16u) | (255u << 24u);
}

uint32_t pack_rgb10(double r, double g, double b) noexcept
{
    const auto q = [](double v) { return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0, 1.0) * 1023.0)); };
    return (q(r) & 1023u) | ((q(g) & 1023u) << 10u) | ((q(b) & 1023u) << 20u) | (3u << 30u);
}

double hash_lattice(uint32_t ix, uint32_t iy) noexcept
{
    uint32_t h = ix * 374761393u + iy * 668265263u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    return double((h ^ (h >> 16u)) & 0xFFFFu) / 65535.0;
}

double lattice2d(double x, double y) noexcept
{
    const double cx = std::floor(x / 8.0), cy = std::floor(y / 8.0);
    const uint32_t ix = static_cast<uint32_t>(int(cx) + 4096);
    const uint32_t iy = static_cast<uint32_t>(int(cy) + 4096);
    const double tx = (x - cx * 8.0) / 8.0, ty = (y - cy * 8.0) / 8.0;
    const double a = hash_lattice(ix, iy) * (1.0 - tx) + hash_lattice(ix + 1, iy) * tx;
    const double b = hash_lattice(ix, iy + 1) * (1.0 - tx) + hash_lattice(ix + 1, iy + 1) * tx;
    return a * (1.0 - ty) + b * ty;
}

struct GpuFixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    uint64_t fenceVal{};

    GpuFixture()
    {
        ComPtr<ID3D12Debug> debug;
        checked(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12GetDebugInterface");
        debug->EnableDebugLayer();

        ComPtr<IDXGIFactory4> factory;
        checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(0, &adapter)) ||
            FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
            ComPtr<IDXGIAdapter> warp;
            checked(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
            checked(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)),
                "D3D12CreateDevice WARP");
        }
        checked(device.As(&infoQueue), "ID3D12InfoQueue");
        infoQueue->ClearStoredMessages();

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        checked(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        checked(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
        checked(device->CreateCommandList(0, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd)),
            "CreateCommandList");
        checked(cmd->Close(), "initial cmd Close");
        checked(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "CreateEventW");
    }

    ~GpuFixture()
    {
        if (event) CloseHandle(event);
    }

    template <typename Fn>
    uint64_t run(Fn&& fn)
    {
        checked(alloc->Reset(), "alloc Reset");
        checked(cmd->Reset(alloc.Get(), nullptr), "cmd Reset");
        fn(cmd.Get());
        checked(cmd->Close(), "cmd Close");
        ID3D12CommandList* lists[]{cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        const uint64_t next = ++fenceVal;
        checked(queue->Signal(fence.Get(), next), "queue Signal");
        checked(fence->SetEventOnCompletion(next, event), "SetEventOnCompletion");
        require(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0, "GPU wait timeout");
        checked(device->GetDeviceRemovedReason(), "DeviceRemovedReason");
        return next;
    }

    void assert_zero_debug_errors(const char* context)
    {
        const UINT64 count = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
        UINT64 errors = 0;
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T len = 0;
            infoQueue->GetMessage(i, nullptr, &len);
            std::vector<uint8_t> storage(len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &len)) &&
                (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                 msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR)) {
                std::fprintf(stderr, "D3D12 ERROR [%s]: %s\n", context, msg->pDescription);
                ++errors;
            }
        }
        infoQueue->ClearStoredMessages();
        require(errors == 0, "D3D12 Debug Layer reported errors");
    }

    ComPtr<ID3D12Resource> make_tex(uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool uav = true)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> out;
        checked(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)), "make_tex");
        return out;
    }

    ComPtr<ID3D12Resource> make_buf(uint64_t bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES init)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> out;
        checked(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, init, nullptr,
            IID_PPV_ARGS(&out)), "make_buf");
        return out;
    }

    void upload_buf(ID3D12Resource* dstDefault, const void* data, uint64_t bytes)
    {
        auto up = make_buf(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped{};
        const D3D12_RANGE empty{0, 0};
        checked(up->Map(0, &empty, &mapped), "upload_buf Map");
        std::memcpy(mapped, data, static_cast<size_t>(bytes));
        up->Unmap(0, nullptr);
        run([&](ID3D12GraphicsCommandList* cl) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {dstDefault, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            cl->ResourceBarrier(1, &b);
            cl->CopyBufferRegion(dstDefault, 0, up.Get(), 0, bytes);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        });
    }

    void upload_tex(ID3D12Resource* dst, const void* data, uint32_t rowBytes, uint32_t h)
    {
        const auto desc = dst->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
        auto up = make_buf(totalBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped{};
        const D3D12_RANGE empty{0, 0};
        checked(up->Map(0, &empty, &mapped), "upload_tex Map");
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(static_cast<uint8_t*>(mapped) + fp.Offset + size_t{y} * fp.Footprint.RowPitch,
                static_cast<const uint8_t*>(data) + size_t{y} * rowBytes, rowBytes);
        }
        up->Unmap(0, nullptr);
        run([&](ID3D12GraphicsCommandList* cl) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION s{};
            s.pResource = up.Get();
            s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            s.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION d{};
            d.pResource = dst;
            d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        });
    }

    std::vector<uint8_t> read_tex(ID3D12Resource* src, uint32_t rowBytes, uint32_t h)
    {
        const auto desc = src->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
        auto rb = make_buf(totalBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        run([&](ID3D12GraphicsCommandList* cl) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
            cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION s{};
            s.pResource = src;
            s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION d{};
            d.pResource = rb.Get();
            d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            d.PlacedFootprint = fp;
            cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        });
        std::vector<uint8_t> out(size_t{rowBytes} * h);
        void* mapped{};
        const D3D12_RANGE range{0, static_cast<size_t>(totalBytes)};
        const D3D12_RANGE noWrite{0, 0};
        checked(rb->Map(0, &range, &mapped), "read_tex Map");
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(out.data() + size_t{y} * rowBytes,
                static_cast<const uint8_t*>(mapped) + fp.Offset + size_t{y} * fp.Footprint.RowPitch,
                rowBytes);
        }
        rb->Unmap(0, &noWrite);
        return out;
    }
};

std::vector<uint8_t> make_pan_image(uint32_t w, uint32_t h, double shiftX, double shiftY,
    VfgBorderGuard::OutputMode mode, bool corruptOuterBands)
{
    const uint32_t bpp = (mode == VfgBorderGuard::OutputMode::ScRgb) ? 8u : 4u;
    const uint32_t bw = VfgBorderGuard::compute_band_width(w);
    const uint32_t bh = VfgBorderGuard::compute_band_height(h);
    std::vector<uint8_t> buf(size_t{w} * h * bpp);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = size_t{y} * w + x;
            const bool inBand = (x < bw || x >= w - bw || y < bh || y >= h - bh);
            double r, g, b;
            if (corruptOuterBands && inBand) {
                // Dark corrupted border artifact that BorderGuard must repair.
                r = g = b = (mode == VfgBorderGuard::OutputMode::Hdr10Pq) ? nits_to_pq(2.0) : 0.04;
            } else {
                const double v = 0.20 + 0.72 * lattice2d(double(x) - shiftX, double(y) - shiftY);
                if (mode == VfgBorderGuard::OutputMode::Hdr10Pq) {
                    r = nits_to_pq(30.0 + 420.0 * v);
                    g = nits_to_pq(30.0 + 360.0 * (0.2 + 0.8 * v));
                    b = nits_to_pq(30.0 + 300.0 * (1.0 - 0.5 * v));
                } else if (mode == VfgBorderGuard::OutputMode::ScRgb) {
                    r = 0.25 + 1.5 * v;
                    g = 0.20 + 1.3 * v;
                    b = 0.30 + 1.0 * (1.0 - 0.5 * v);
                } else {
                    r = v;
                    g = std::clamp(v * 0.88 + 0.06, 0.0, 1.0);
                    b = std::clamp(0.95 - 0.5 * v, 0.0, 1.0);
                }
            }
            if (mode == VfgBorderGuard::OutputMode::ScRgb) {
                const uint16_t hpx[4]{float_to_half(float(r)), float_to_half(float(g)),
                    float_to_half(float(b)), float_to_half(1.0f)};
                std::memcpy(buf.data() + idx * 8u, hpx, 8u);
            } else {
                const uint32_t px = (mode == VfgBorderGuard::OutputMode::Hdr10Pq)
                    ? pack_rgb10(r, g, b) : pack_rgba8(r, g, b);
                std::memcpy(buf.data() + idx * 4u, &px, 4u);
            }
        }
    }
    return buf;
}

double pixel_l1_diff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t idx,
    VfgBorderGuard::OutputMode mode) noexcept
{
    if (mode == VfgBorderGuard::OutputMode::ScRgb) {
        uint16_t pa[4]{}, pb[4]{};
        std::memcpy(pa, a.data() + idx * 8u, 8u);
        std::memcpy(pb, b.data() + idx * 8u, 8u);
        return (std::abs(half_to_float(pa[0]) - half_to_float(pb[0]))
              + std::abs(half_to_float(pa[1]) - half_to_float(pb[1]))
              + std::abs(half_to_float(pa[2]) - half_to_float(pb[2]))) / 3.0;
    }
    uint32_t pa = 0, pb = 0;
    std::memcpy(&pa, a.data() + idx * 4u, 4u);
    std::memcpy(&pb, b.data() + idx * 4u, 4u);
    if (mode == VfgBorderGuard::OutputMode::Hdr10Pq) {
        const auto d = [](uint32_t x, uint32_t y, uint32_t sh) {
            return std::abs(int((x >> sh) & 1023u) - int((y >> sh) & 1023u)) / 1023.0;
        };
        return (d(pa, pb, 0) + d(pa, pb, 10) + d(pa, pb, 20)) / 3.0;
    }
    const auto d = [](uint32_t x, uint32_t y, uint32_t sh) {
        return std::abs(int((x >> sh) & 255u) - int((y >> sh) & 255u)) / 255.0;
    };
    return (d(pa, pb, 0) + d(pa, pb, 8) + d(pa, pb, 16)) / 3.0;
}

struct BorderMetrics {
    double lrOffErr{};
    double lrOnErr{};
    double tbOffErr{};
    double tbOnErr{};
    uint64_t centerByteDiffs{};
};

BorderMetrics measure_border_and_center(const std::vector<uint8_t>& before, const std::vector<uint8_t>& after,
    const std::vector<uint8_t>& truth, uint32_t w, uint32_t h, VfgBorderGuard::OutputMode mode)
{
    const uint32_t bpp = (mode == VfgBorderGuard::OutputMode::ScRgb) ? 8u : 4u;
    const uint32_t bw = VfgBorderGuard::compute_band_width(w);
    const uint32_t bh = VfgBorderGuard::compute_band_height(h);
    double lrOffSum = 0.0, lrOnSum = 0.0;
    double tbOffSum = 0.0, tbOnSum = 0.0;
    uint64_t lrPx = 0, tbPx = 0;
    BorderMetrics out{};
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = size_t{y} * w + x;
            const bool inLr = (x < bw || x >= w - bw);
            const bool inTb = (!inLr && (y < bh || y >= h - bh));
            if (!inLr && !inTb) {
                if (std::memcmp(before.data() + idx * bpp, after.data() + idx * bpp, bpp) != 0) {
                    ++out.centerByteDiffs;
                }
                continue;
            }
            if (inLr) {
                lrOffSum += pixel_l1_diff(before, truth, idx, mode);
                lrOnSum += pixel_l1_diff(after, truth, idx, mode);
                ++lrPx;
            } else {
                tbOffSum += pixel_l1_diff(before, truth, idx, mode);
                tbOnSum += pixel_l1_diff(after, truth, idx, mode);
                ++tbPx;
            }
        }
    }
    out.lrOffErr = lrPx ? lrOffSum / double(lrPx) : 0.0;
    out.lrOnErr = lrPx ? lrOnSum / double(lrPx) : 0.0;
    out.tbOffErr = tbPx ? tbOffSum / double(tbPx) : 0.0;
    out.tbOnErr = tbPx ? tbOnSum / double(tbPx) : 0.0;
    return out;
}

void test_backend_and_nr_flow_policy(GpuFixture& fx)
{
    using Backend = VfgBorderGuard::Backend;
    using Decision = VfgBorderGuard::FlowDecision;

    require(VfgBorderGuard::supports_backend(Backend::CudaVfg), "CudaVfg supported");
    require(VfgBorderGuard::supports_backend(Backend::Rife), "Rife supported");
    require(VfgBorderGuard::supports_backend(Backend::DmlVfg), "DmlVfg supported");
    require(!VfgBorderGuard::supports_backend(Backend::XeFg), "XeFg must auto-bypass");

    auto dummyTex = fx.make_tex(64, 64, DXGI_FORMAT_R16G16_FLOAT);
    ImportedFlow nrValid{};
    nrValid.owner = FlowOwner::NrOwned;
    nrValid.provenance = FlowProvenance::Valid;
    nrValid.motion = dummyTex.Get();
    nrValid.guideWidth = 64;
    nrValid.guideHeight = 64;

    ImportedFlow nrHeld{};
    nrHeld.owner = FlowOwner::NrOwned;
    nrHeld.provenance = FlowProvenance::HeldPrevious;

    ImportedFlow fallback{};
    fallback.owner = FlowOwner::ConsumerFallback;

    require(VfgBorderGuard::decide_flow(Backend::DmlVfg, nrValid, true) == Decision::UseSharedFlow, "DML NR shared");
    require(VfgBorderGuard::decide_flow(Backend::DmlVfg, nrHeld, false) == Decision::Bypass, "DML NR unavailable");
    require(VfgBorderGuard::decide_flow(Backend::XeFg, nrValid, true) == Decision::Bypass, "XeFg bypass");
    require(VfgBorderGuard::decide_flow(Backend::CudaVfg, nrValid, true) == Decision::UseSharedFlow, "NR shared");
    require(VfgBorderGuard::decide_flow(Backend::CudaVfg, nrHeld, true) == Decision::Bypass, "NR unavailable bypass");
    require(VfgBorderGuard::decide_flow(Backend::Rife, nrHeld, false) == Decision::Bypass, "Rife NR unavailable no FastFlow");
    require(VfgBorderGuard::decide_flow(Backend::CudaVfg, fallback, false) == Decision::UseFastFlow, "fallback FastFlow");

    // DML resolves into the presenter UAV; XeFG owns its own sink.
    VfgBorderGuard guard;
    VfgBorderGuard::Config cfg{};
    cfg.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cfg.width = 256;
    cfg.height = 256;
    cfg.generatedCount = 2;
    cfg.useOwnFastFlow = true;
    cfg.backend = Backend::DmlVfg;
    require(guard.initialize(fx.device.Get(), cfg), "DmlVfg initialize");
    require(guard.active(), "DmlVfg active");

    cfg.backend = Backend::XeFg;
    require(!guard.initialize(fx.device.Get(), cfg), "XeFg initialize must bypass");
    require(!guard.active(), "XeFg inactive");

    // Stale-state check: valid CudaVfg init followed by invalid/bypass init clears state cleanly.
    cfg.backend = Backend::CudaVfg;
    require(guard.initialize(fx.device.Get(), cfg), "CudaVfg init");
    require(guard.active(), "CudaVfg active");
    cfg.width = 2; // < 4 -> bandW = 0 -> malformed
    require(!guard.initialize(fx.device.Get(), cfg), "tiny width rejected");
    require(!guard.active() && !guard.ready(), "stale state cleared");

    // Live GPU check (a): default FlowInput (unconditional FlowRouting) enforces
    // NrUnavailable bypass under useOwnFastFlow without any opt-in flag.
    cfg.width = 256;
    cfg.height = 256;
    require(guard.initialize(fx.device.Get(), cfg), "re-init for NrUnavailable check");
    auto r0 = fx.make_tex(256, 256, cfg.format);
    auto r1 = fx.make_tex(256, 256, cfg.format);
    auto g0 = fx.make_tex(256, 256, cfg.format);
    auto g1 = fx.make_tex(256, 256, cfg.format);
    ID3D12Resource* gens[2]{g0.Get(), g1.Get()};
    require(guard.bind_resources(fx.device.Get(), {nullptr, nullptr, {r0.Get(), r1.Get()}, gens, {}, {}}),
        "bind for NrUnavailable check");
    const auto imgA = make_pan_image(256, 256, 0.0, 0.0, VfgBorderGuard::OutputMode::Sdr, false);
    const auto imgB = make_pan_image(256, 256, 16.0, 16.0, VfgBorderGuard::OutputMode::Sdr, false);
    const auto imgC = make_pan_image(256, 256, 32.0, 32.0, VfgBorderGuard::OutputMode::Sdr, false);
    const auto imgG = make_pan_image(256, 256, 8.0, 8.0, VfgBorderGuard::OutputMode::Sdr, true);
    fx.upload_tex(r0.Get(), imgA.data(), 256 * 4, 256);
    fx.upload_tex(r1.Get(), imgB.data(), 256 * 4, 256);
    fx.upload_tex(g0.Get(), imgG.data(), 256 * 4, 256);
    fx.upload_tex(g1.Get(), imgG.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput fi0{};
        fi0.parity = 0;
        fi0.reset = true;
        fi0.importedFlow = nrHeld;
        VfgBorderGuard::FlowInput fi1{};
        fi1.parity = 1;
        fi1.importedFlow = nrHeld;
        guard.record_fast_flow(cl, fi0);
        guard.record_fast_flow(cl, fi1);
        guard.compose(cl, {1, g1.Get(), 1, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0) && !guard.flow_ready(1), "default FlowInput NrUnavailable must not run FastFlow");
    require(fx.read_tex(g1.Get(), 256 * 4, 256) == imgG, "NrUnavailable compose must bypass bit-identically");

    // Live GPU check (b): warming BOTH luma parities -> NrUnavailable skip -> resuming
    // LocalFallback MUST NOT reuse stale lumaValid_[p] (tested for both alternating and
    // same-parity resumes), and must recover cleanly once two fresh frames arrive.
    fx.upload_tex(r0.Get(), imgA.data(), 256 * 4, 256);
    fx.upload_tex(r1.Get(), imgB.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput w0{};
        w0.parity = 0;
        w0.reset = true;
        w0.importedFlow = fallback;
        guard.record_fast_flow(cl, w0);

        VfgBorderGuard::FlowInput w1{};
        w1.parity = 1;
        w1.importedFlow = fallback;
        guard.record_fast_flow(cl, w1);
    });
    require(!guard.flow_ready(0) && guard.flow_ready(1), "warmed both luma parities (0 and 1)");

    // Complete parity 0 flow too so both luma AND flow parities are fully warm.
    fx.upload_tex(r0.Get(), imgC.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput w2{};
        w2.parity = 0;
        w2.importedFlow = fallback;
        guard.record_fast_flow(cl, w2);
    });
    require(guard.flow_ready(0) && guard.flow_ready(1), "both parities warm before NrUnavailable skip");

    // Skip parity 1 via NrUnavailable (without reset=true), then resume LocalFallback on parity 0.
    fx.upload_tex(g0.Get(), imgG.data(), 256 * 4, 256);
    fx.upload_tex(g1.Get(), imgG.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput skip{};
        skip.parity = 1;
        skip.importedFlow = nrHeld;
        guard.record_fast_flow(cl, skip);
        guard.compose(cl, {1, g1.Get(), 1, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0) && !guard.flow_ready(1), "NrUnavailable skip invalidates flow history");
    require(fx.read_tex(g1.Get(), 256 * 4, 256) == imgG, "skipped frame compose must bypass");

    // Resume on opposite parity 0 (reset=false): must rebuild luma[0] only, NOT consume stale luma[1]!
    fx.upload_tex(r0.Get(), imgA.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput resume0{};
        resume0.parity = 0;
        resume0.importedFlow = fallback;
        guard.record_fast_flow(cl, resume0);
        guard.compose(cl, {0, g0.Get(), 0, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0), "resumed frame after NrUnavailable must not reuse stale lumaValid_[1]");
    require(fx.read_tex(g0.Get(), 256 * 4, 256) == imgG, "first resumed frame must bypass without stale luma");

    // Second consecutive LocalFallback frame (parity 1) now has fresh luma[0] -> FastFlow succeeds.
    fx.upload_tex(r1.Get(), imgB.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput resume1{};
        resume1.parity = 1;
        resume1.importedFlow = fallback;
        guard.record_fast_flow(cl, resume1);
    });
    require(guard.flow_ready(1), "second resumed frame builds fresh FastFlow");

    // Same-parity resume check: both luma parities are warm again; skip parity 0, then resume parity 0.
    fx.upload_tex(g0.Get(), imgG.data(), 256 * 4, 256);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        VfgBorderGuard::FlowInput skip0{};
        skip0.parity = 0;
        skip0.importedFlow = nrHeld;
        guard.record_fast_flow(cl, skip0);

        VfgBorderGuard::FlowInput resumeSame{};
        resumeSame.parity = 0;
        resumeSame.importedFlow = fallback;
        guard.record_fast_flow(cl, resumeSame);
        guard.compose(cl, {0, g0.Get(), 0, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0), "same-parity resume after NrUnavailable must not reuse stale lumaValid_[1]");
    require(fx.read_tex(g0.Get(), 256 * 4, 256) == imgG, "same-parity resumed frame must bypass");

    fx.assert_zero_debug_errors("backend_and_nr_flow_policy");
    std::printf("PASS border-guard backend_and_nr_flow_policy\n");
}

void test_shared_flow_color_mode(GpuFixture& fx, VfgBorderGuard::OutputMode mode, DXGI_FORMAT fmt, const char* tag)
{
    constexpr uint32_t W = 256, H = 256;
    constexpr uint32_t FW = 128, FH = 128;
    const uint32_t bpp = (mode == VfgBorderGuard::OutputMode::ScRgb) ? 8u : 4u;
    const uint32_t rowBytes = W * bpp;

    VfgBorderGuard guard;
    VfgBorderGuard::Config cfg{};
    cfg.format = fmt;
    cfg.width = W;
    cfg.height = H;
    cfg.confWidth = FW;
    cfg.confHeight = FH;
    cfg.outputMode = mode;
    cfg.generatedCount = 2;
    cfg.backend = VfgBorderGuard::Backend::CudaVfg;
    cfg.useOwnFastFlow = false;
    require(guard.initialize(fx.device.Get(), cfg), "shared-flow initialize");

    auto real0 = fx.make_tex(W, H, fmt);
    auto real1 = fx.make_tex(W, H, fmt);
    auto gen0 = fx.make_tex(W, H, fmt);
    auto gen1 = fx.make_tex(W, H, fmt);
    auto baseFlow = fx.make_tex(FW, FH, DXGI_FORMAT_R16G16_FLOAT, false);
    auto confTex = fx.make_tex(FW, FH, DXGI_FORMAT_R16_FLOAT, false);
    auto predBuf = fx.make_buf(512, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
    auto disableUp = fx.make_buf(16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    {
        void* m{};
        const D3D12_RANGE empty{0, 0};
        checked(disableUp->Map(0, &empty, &m), "disableUp Map");
        const uint32_t one = 1u;
        std::memcpy(m, &one, 4);
        disableUp->Unmap(0, nullptr);
    }

    // Scene moves diagonally by (+18, +18) work px/frame so left/right AND top/bottom
    // bands all carry entering/exiting content -> B->A flow = (-9, -9) flow px (FW=W/2, FH=H/2).
    constexpr double panPx = 18.0;
    std::vector<uint16_t> flowData(size_t{FW} * FH * 2u);
    std::vector<uint16_t> confData(size_t{FW} * FH, float_to_half(1.0f));
    const uint16_t fxHalf = float_to_half(float(-panPx * double(FW) / double(W)));
    const uint16_t fyHalf = float_to_half(float(-panPx * double(FH) / double(H)));
    for (size_t i = 0; i < size_t{FW} * FH; ++i) {
        flowData[i * 2u + 0] = fxHalf;
        flowData[i * 2u + 1] = fyHalf;
    }
    fx.upload_tex(baseFlow.Get(), flowData.data(), FW * 4u, FH);
    fx.upload_tex(confTex.Get(), confData.data(), FW * 2u, FH);

    ID3D12Resource* gens[2]{gen0.Get(), gen1.Get()};
    VfgBorderGuard::Resources res{};
    res.baseFlow = baseFlow.Get();
    res.confidence = confTex.Get();
    res.real = {real0.Get(), real1.Get()};
    res.generated = gens;
    res.disableFlags = {disableUp.Get(), nullptr};
    require(guard.bind_resources(fx.device.Get(), res), "shared-flow bind_resources");

    const auto imgA = make_pan_image(W, H, 0.0, 0.0, mode, false);
    const auto imgB = make_pan_image(W, H, panPx, panPx, mode, false);
    const auto imgTruth = make_pan_image(W, H, 0.5 * panPx, 0.5 * panPx, mode, false);
    const auto imgCorrupt = make_pan_image(W, H, 0.5 * panPx, 0.5 * panPx, mode, true);

    fx.upload_tex(real0.Get(), imgA.data(), rowBytes, H);
    fx.upload_tex(real1.Get(), imgB.data(), rowBytes, H);

    // 1) Missing history / haveFlow=false bypass.
    fx.upload_tex(gen1.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_flow(cl, {1, false, false, {}});
        guard.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == imgCorrupt, "missing flow must bypass");

    // 2) Happy path: 2 flow frames + predication=0 -> all 4 bands repaired with center bit-identical!
    // Uses default ImportedFlow{} (LocalFallback) on parity 0 and explicit NrOwned+Valid on parity 1.
    ImportedFlow nrValid{};
    nrValid.owner = FlowOwner::NrOwned;
    nrValid.provenance = FlowProvenance::Valid;
    nrValid.motion = baseFlow.Get();
    nrValid.guideWidth = FW;
    nrValid.guideHeight = FH;
    uint32_t predZero[128]{};
    fx.upload_buf(predBuf.Get(), predZero, sizeof(predZero));
    fx.upload_tex(gen1.Get(), imgCorrupt.data(), rowBytes, H);
    const uint64_t fHappy = fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_flow(cl, {0, true, false, {}});
        guard.record_flow(cl, {1, true, false, nrValid});
        guard.compose(cl, {1, gen1.Get(), 1, 0.5f, predBuf.Get(), 256, nullptr, fx.fence.Get()});
    });
    guard.submitted(fHappy);
    const auto counters = guard.collect(fx.fence.Get());
    require(counters.has_value(), "diagnostic counters collected");
    require((*counters)[0] > 0 && (*counters)[1] > 0 && (*counters)[2] > 0 && (*counters)[3] > 0,
        "border guard must repair all 4 bands (left, right, top, bottom)");
    const uint64_t totalChanged = uint64_t((*counters)[0]) + (*counters)[1] + (*counters)[2] + (*counters)[3];

    const auto repaired = fx.read_tex(gen1.Get(), rowBytes, H);
    const auto metrics = measure_border_and_center(imgCorrupt, repaired, imgTruth, W, H, mode);
    require(metrics.centerByteDiffs == 0, "center pixels MUST remain bit-identical");
    require(metrics.lrOnErr < metrics.lrOffErr * 0.50, "left/right border band error must drop by >50%");
    require(metrics.tbOnErr < metrics.tbOffErr * 0.50, "top/bottom border band error must drop by >50%");

    // 3) cutFlags != 0 predication bypass (offset 256 = 1).
    uint32_t predCut[128]{};
    predCut[64] = 1u;
    fx.upload_buf(predBuf.Get(), predCut, sizeof(predCut));
    fx.upload_tex(gen1.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.compose(cl, {1, gen1.Get(), 1, 0.5f, predBuf.Get(), 256, nullptr, fx.fence.Get()});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == imgCorrupt, "cutFlags != 0 predication must bypass");

    // 4) disableFlag != 0 shader bypass (parity 0 / slot 0) + skippedCut diagnostic counter.
    fx.upload_tex(gen0.Get(), imgCorrupt.data(), rowBytes, H);
    const uint64_t fCut = fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.compose(cl, {0, gen0.Get(), 0, 0.5f, nullptr, 0, disableUp.Get(), fx.fence.Get()});
    });
    guard.submitted(fCut);
    const auto cutCounters = guard.collect(fx.fence.Get());
    require(cutCounters.has_value() && (*cutCounters)[8] >= 1u, "disableFlag must increment skippedCut");
    require(fx.read_tex(gen0.Get(), rowBytes, H) == imgCorrupt, "disableFlag != 0 must bypass");

    // 5) Default FlowInput with NrUnavailable unconditionally bypasses record_flow & invalidates history.
    ImportedFlow nrHeld{};
    nrHeld.owner = FlowOwner::NrOwned;
    nrHeld.provenance = FlowProvenance::HeldPrevious;
    fx.upload_tex(gen1.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_flow(cl, {1, true, false, nrHeld});
        guard.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0) && !guard.flow_ready(1), "NrUnavailable record_flow must clear flow history");
    require(fx.read_tex(gen1.Get(), rowBytes, H) == imgCorrupt, "NrUnavailable shared-flow must bypass");

    // 6) reset=true clears flow history and bypasses cleanly.
    fx.upload_tex(gen1.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_flow(cl, {1, true, true, {}});
        guard.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == imgCorrupt, "reset=true must bypass");

    fx.assert_zero_debug_errors(tag);
    std::printf(
        "PASS border-guard shared-flow mode=%s lrOff=%.4f lrOn=%.4f tbOff=%.4f tbOn=%.4f changed=%llu centerDiffs=%llu\n",
        tag, metrics.lrOffErr, metrics.lrOnErr, metrics.tbOffErr, metrics.tbOnErr,
        static_cast<unsigned long long>(totalChanged),
        static_cast<unsigned long long>(metrics.centerByteDiffs));
}

void test_fast_flow(GpuFixture& fx, VfgBorderGuard::Backend backend, const char* tag)
{
    constexpr uint32_t W = 256, H = 256;
    constexpr uint32_t rowBytes = W * 4u;
    constexpr double panPx = 16.0;

    VfgBorderGuard guard;
    VfgBorderGuard::Config cfg{};
    cfg.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cfg.width = W;
    cfg.height = H;
    cfg.outputMode = VfgBorderGuard::OutputMode::Sdr;
    cfg.generatedCount = 2;
    cfg.backend = backend;
    cfg.useOwnFastFlow = true;
    require(guard.initialize(fx.device.Get(), cfg), "FastFlow init");
    require(guard.uses_own_fast_flow(), "uses_own_fast_flow true");

    auto real0 = fx.make_tex(W, H, cfg.format);
    auto real1 = fx.make_tex(W, H, cfg.format);
    auto gen0 = fx.make_tex(W, H, cfg.format);
    auto gen1 = fx.make_tex(W, H, cfg.format);
    ID3D12Resource* gens[2]{gen0.Get(), gen1.Get()};
    require(guard.bind_resources(fx.device.Get(), {nullptr, nullptr, {real0.Get(), real1.Get()}, gens, {}, {}}),
        "FastFlow bind_resources");

    const auto img0 = make_pan_image(W, H, 0.0, 0.0, VfgBorderGuard::OutputMode::Sdr, false);
    const auto img1 = make_pan_image(W, H, panPx, panPx, VfgBorderGuard::OutputMode::Sdr, false);
    const auto img2 = make_pan_image(W, H, 2.0 * panPx, 2.0 * panPx, VfgBorderGuard::OutputMode::Sdr, false);
    const auto imgTruth = make_pan_image(W, H, 1.5 * panPx, 1.5 * panPx, VfgBorderGuard::OutputMode::Sdr, false);
    const auto imgCorrupt = make_pan_image(W, H, 1.5 * panPx, 1.5 * panPx, VfgBorderGuard::OutputMode::Sdr, true);

    // Frame 0 (cold start): missing previous luma -> flow_ready(0) == false -> bypass.
    fx.upload_tex(real0.Get(), img0.data(), rowBytes, H);
    fx.upload_tex(gen0.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_fast_flow(cl, {0, false, true, {}});
        guard.compose(cl, {0, gen0.Get(), 0, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(!guard.flow_ready(0), "first FastFlow frame must lack history");
    require(fx.read_tex(gen0.Get(), rowBytes, H) == imgCorrupt, "first FastFlow frame must bypass");

    // Frame 1 (parity 1) + Frame 2 (parity 0): full two-frame FastFlow history active.
    fx.upload_tex(real1.Get(), img1.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_fast_flow(cl, {1, false, false, {}});
    });
    require(guard.flow_ready(1), "second FastFlow frame builds flow");

    fx.upload_tex(real0.Get(), img2.data(), rowBytes, H);
    fx.upload_tex(gen0.Get(), imgCorrupt.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        guard.record_fast_flow(cl, {0, false, false, {}});
        guard.compose(cl, {0, gen0.Get(), 0, 0.5f, nullptr, 0, nullptr, fx.fence.Get()});
    });
    require(guard.flow_ready(0), "third FastFlow frame builds flow");

    const auto repaired = fx.read_tex(gen0.Get(), rowBytes, H);
    const auto metrics = measure_border_and_center(imgCorrupt, repaired, imgTruth, W, H, VfgBorderGuard::OutputMode::Sdr);
    require(metrics.centerByteDiffs == 0, "FastFlow center pixels MUST remain bit-identical");
    require(metrics.lrOnErr < metrics.lrOffErr * 0.65, "FastFlow left/right border repair error drop insufficient");
    require(metrics.tbOnErr < metrics.tbOffErr * 0.65, "FastFlow top/bottom border repair error drop insufficient");

    fx.assert_zero_debug_errors(tag);
    std::printf("PASS border-guard fast-flow-%s lrOff=%.4f lrOn=%.4f tbOff=%.4f tbOn=%.4f centerDiffs=%llu\n", tag,
        metrics.lrOffErr, metrics.lrOnErr, metrics.tbOffErr, metrics.tbOnErr,
        static_cast<unsigned long long>(metrics.centerByteDiffs));
}

} // namespace

int main()
{
    try {
        GpuFixture fx;
        test_backend_and_nr_flow_policy(fx);
        test_shared_flow_color_mode(fx, VfgBorderGuard::OutputMode::Sdr, DXGI_FORMAT_R8G8B8A8_UNORM, "sRGB");
        test_shared_flow_color_mode(fx, VfgBorderGuard::OutputMode::ScRgb, DXGI_FORMAT_R16G16B16A16_FLOAT, "scRGB");
        test_shared_flow_color_mode(fx, VfgBorderGuard::OutputMode::Hdr10Pq, DXGI_FORMAT_R10G10B10A2_UNORM, "PQ");
        test_fast_flow(fx, VfgBorderGuard::Backend::Rife, "rife");
        test_fast_flow(fx, VfgBorderGuard::Backend::DmlVfg, "dml");
        std::printf("ALL vfg_border_guard_gpu_tests PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
