// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - self-contained D3D12 Debug Layer GPU suite covering sRGB, scRGB, PQ, predication, and bypass contracts.
#include "vfg_anti_flicker.h"
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using nr::fg::vfg::VfgAntiFlicker;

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

double srgb_to_lin(double c) noexcept
{
    c = std::clamp(c, 0.0, 1.0);
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

double pq_to_nits(double pq) noexcept
{
    pq = std::clamp(pq, 0.0, 1.0);
    const double p = std::pow(pq, 32.0 / 2523.0);
    const double num = std::max(p - 3424.0 / 4096.0, 0.0);
    const double den = std::max(2413.0 / 128.0 - (2392.0 / 128.0) * p, 1e-9);
    return 10000.0 * std::pow(num / den, 16384.0 / 2610.0);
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
    void run(Fn&& fn)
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

    ComPtr<ID3D12Resource> make_tex(uint32_t w, uint32_t h, DXGI_FORMAT fmt)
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
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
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

struct Metrics {
    double meanLin{};
    double lapRms{};
};

Metrics measure_frame(const std::vector<uint8_t>& raw, uint32_t w, uint32_t h,
    VfgAntiFlicker::OutputMode mode)
{
    std::vector<double> enc(size_t{w} * h);
    double sumLin = 0.0;
    for (size_t i = 0; i < size_t{w} * h; ++i) {
        if (mode == VfgAntiFlicker::OutputMode::ScRgb) {
            uint16_t px[4]{};
            std::memcpy(px, raw.data() + i * 8u, 8u);
            const double r = half_to_float(px[0]);
            const double g = half_to_float(px[1]);
            const double b = half_to_float(px[2]);
            enc[i] = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            sumLin += std::max(enc[i], 0.0);
        } else {
            uint32_t px = 0;
            std::memcpy(&px, raw.data() + i * 4u, 4u);
            if (mode == VfgAntiFlicker::OutputMode::Hdr10Pq) {
                const double r = double(px & 1023u) / 1023.0;
                const double g = double((px >> 10u) & 1023u) / 1023.0;
                const double b = double((px >> 20u) & 1023u) / 1023.0;
                enc[i] = 0.2627 * r + 0.6780 * g + 0.0593 * b;
                sumLin += 0.2627 * pq_to_nits(r) + 0.6780 * pq_to_nits(g) + 0.0593 * pq_to_nits(b);
            } else {
                const double r = double(px & 255u) / 255.0;
                const double g = double((px >> 8u) & 255u) / 255.0;
                const double b = double((px >> 16u) & 255u) / 255.0;
                enc[i] = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                sumLin += 0.2126 * srgb_to_lin(r) + 0.7152 * srgb_to_lin(g) + 0.0722 * srgb_to_lin(b);
            }
        }
    }
    double lapSq = 0.0;
    uint64_t lapCnt = 0;
    for (uint32_t y = 2; y + 2 < h; ++y) {
        for (uint32_t x = 2; x + 2 < w; ++x) {
            const double c = enc[size_t{y} * w + x];
            const double l = -4.0 * c + enc[size_t{y - 1} * w + x] + enc[size_t{y + 1} * w + x]
                + enc[size_t{y} * w + x - 1] + enc[size_t{y} * w + x + 1];
            lapSq += l * l;
            ++lapCnt;
        }
    }
    return {sumLin / double(size_t{w} * h), lapCnt ? std::sqrt(lapSq / double(lapCnt)) : 0.0};
}

void test_gating_and_malformed(GpuFixture& fx)
{
    require(VfgAntiFlicker::supports_backend(VfgAntiFlicker::Backend::CudaVfg), "CudaVfg supported");
    require(VfgAntiFlicker::supports_backend(VfgAntiFlicker::Backend::Rife), "Rife supported");
    require(VfgAntiFlicker::supports_backend(VfgAntiFlicker::Backend::DmlVfg), "DmlVfg supported");
    require(!VfgAntiFlicker::supports_backend(VfgAntiFlicker::Backend::XeFg), "XeFg unsupported");

    VfgAntiFlicker pass;
    VfgAntiFlicker::Config cfg{};
    cfg.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cfg.width = 64;
    cfg.height = 64;
    cfg.generatedCount = 2;
    cfg.backend = VfgAntiFlicker::Backend::XeFg;
    require(!pass.initialize(fx.device.Get(), cfg), "XeFg must bypass initialize");
    require(!pass.active() && !pass.ready(), "XeFg inactive");

    // Valid init clamps maxGain <= 1.35.
    cfg.backend = VfgAntiFlicker::Backend::DmlVfg;
    cfg.maxGain = 2.50f;
    require(pass.initialize(fx.device.Get(), cfg), "DmlVfg init");
    require(pass.active() && pass.max_gain() <= 1.35f, "maxGain clamped <= 1.35");

    // Stale-state check: re-initializing with malformed config clears prior active state.
    VfgAntiFlicker::Config bad = cfg;
    bad.maxGain = std::numeric_limits<float>::quiet_NaN();
    require(!pass.initialize(fx.device.Get(), bad), "NaN maxGain rejected");
    require(!pass.active() && !pass.ready(), "stale state cleared on failed re-init");

    bad = cfg;
    bad.width = 0;
    require(!pass.initialize(fx.device.Get(), bad), "zero width rejected");

    require(pass.initialize(fx.device.Get(), cfg), "valid re-init");
    VfgAntiFlicker::Resources badRes{};
    badRes.disableFlagOffsets = {2, 0}; // unaligned
    require(!pass.bind_resources(fx.device.Get(), badRes), "unaligned offset / null resources rejected");
    require(!pass.ready(), "not ready after failed bind");
    fx.assert_zero_debug_errors("gating_and_malformed");
    std::printf("PASS anti-flicker gating_and_malformed\n");
}

void test_color_mode(GpuFixture& fx, VfgAntiFlicker::OutputMode mode, DXGI_FORMAT fmt, const char* tag)
{
    constexpr uint32_t W = 256, H = 256;
    const uint32_t bpp = (mode == VfgAntiFlicker::OutputMode::ScRgb) ? 8u : 4u;
    const uint32_t rowBytes = W * bpp;

    VfgAntiFlicker pass;
    VfgAntiFlicker::Config cfg{};
    cfg.format = fmt;
    cfg.width = W;
    cfg.height = H;
    cfg.outputMode = mode;
    cfg.generatedCount = 2;
    cfg.backend = VfgAntiFlicker::Backend::CudaVfg;
    require(pass.initialize(fx.device.Get(), cfg), "initialize failed");

    auto real0 = fx.make_tex(W, H, fmt);
    auto real1 = fx.make_tex(W, H, fmt);
    auto gen0 = fx.make_tex(W, H, fmt);
    auto gen1 = fx.make_tex(W, H, fmt);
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

    ID3D12Resource* gens[2]{gen0.Get(), gen1.Get()};
    VfgAntiFlicker::Resources res{};
    res.real = {real0.Get(), real1.Get()};
    res.generated = gens;
    res.disableFlags = {disableUp.Get(), nullptr};
    require(pass.bind_resources(fx.device.Get(), res), "bind_resources failed");

    const auto pack_pixel = [&](std::vector<uint8_t>& buf, size_t idx, double r, double g, double b) {
        if (mode == VfgAntiFlicker::OutputMode::ScRgb) {
            const uint16_t hpx[4]{float_to_half(float(r)), float_to_half(float(g)),
                float_to_half(float(b)), float_to_half(1.0f)};
            std::memcpy(buf.data() + idx * 8u, hpx, 8u);
        } else {
            const uint32_t px = (mode == VfgAntiFlicker::OutputMode::Hdr10Pq)
                ? pack_rgb10(r, g, b) : pack_rgba8(r, g, b);
            std::memcpy(buf.data() + idx * 4u, &px, 4u);
        }
    };

    const double darkVal = (mode == VfgAntiFlicker::OutputMode::Hdr10Pq) ? nits_to_pq(50.0)
        : (mode == VfgAntiFlicker::OutputMode::ScRgb) ? 0.15 : 0.12;
    const double brightVal = (mode == VfgAntiFlicker::OutputMode::Hdr10Pq) ? nits_to_pq(450.0)
        : (mode == VfgAntiFlicker::OutputMode::ScRgb) ? 1.80 : 0.94;
    const auto leaf = [&](double x, double y) {
        return (std::sin(x * 1.05) * std::sin(y * 0.95) > 0.0) ? brightVal : darkVal;
    };

    std::vector<uint8_t> foliageA(size_t{W} * H * bpp);
    std::vector<uint8_t> foliageB(size_t{W} * H * bpp);
    std::vector<uint8_t> foliageGen(size_t{W} * H * bpp);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t idx = size_t{y} * W + x;
            const double vA = leaf(double(x), double(y));
            const double vB = leaf(double(x) + 1.5, double(y) + 0.5);
            pack_pixel(foliageA, idx, vA * 0.85, vA, vA * 0.78);
            pack_pixel(foliageB, idx, vB * 0.85, vB, vB * 0.78);
            double sumG = 0.0;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const double w = (dx == 0 && dy == 0) ? 2.0 : 1.0;
                    sumG += w * leaf(double(x) + 0.75 + dx, double(y) + 0.25 + dy);
                }
            }
            // In scRGB (linear FP16) 3x3 average preserves mean linear luminance; simulate
            // a 25% darkening dip so conservation gain is exercised and verified <= 1.35.
            const double scRgbDip = (mode == VfgAntiFlicker::OutputMode::ScRgb) ? 0.75 : 1.0;
            const double vG = (sumG / 10.0) * scRgbDip;
            pack_pixel(foliageGen, idx, vG * 0.85, vG, vG * 0.78);
        }
    }

    // 1) Missing-history safe bypass: cold start and single real frame leave gen bit-identical.
    fx.upload_tex(real0.Get(), foliageA.data(), rowBytes, H);
    fx.upload_tex(gen1.Get(), foliageGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
        pass.record_real(cl, 0, true);
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
    });
    require(!pass.history_ready(), "single frame must not mark history ready");
    require(fx.read_tex(gen1.Get(), rowBytes, H) == foliageGen, "missing history must bypass bit-identically");

    // 2) Still-frame bit-exact invariance.
    fx.upload_tex(real0.Get(), foliageA.data(), rowBytes, H);
    fx.upload_tex(real1.Get(), foliageA.data(), rowBytes, H);
    fx.upload_tex(gen1.Get(), foliageA.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.record_real(cl, 0, true);
        pass.record_real(cl, 1, false);
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == foliageA, "still frame must be bit-identical");

    // 3) Moving foliage: linear luminance conservation + sharpness recovery, bounded by maxGain <= 1.35.
    uint32_t predZero[128]{};
    fx.upload_buf(predBuf.Get(), predZero, sizeof(predZero));
    fx.upload_tex(real0.Get(), foliageA.data(), rowBytes, H);
    fx.upload_tex(real1.Get(), foliageB.data(), rowBytes, H);
    fx.upload_tex(gen1.Get(), foliageGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.record_real(cl, 0, true);
        pass.record_real(cl, 1, false);
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, predBuf.Get(), 256, nullptr});
    });
    const auto fixRaw = fx.read_tex(gen1.Get(), rowBytes, H);
    const auto mA = measure_frame(foliageA, W, H, mode);
    const auto mB = measure_frame(foliageB, W, H, mode);
    const auto mOrig = measure_frame(foliageGen, W, H, mode);
    const auto mFix = measure_frame(fixRaw, W, H, mode);
    const double targetLin = 0.5 * (mA.meanLin + mB.meanLin);
    const double origDeficit = 100.0 * (mOrig.meanLin - targetLin) / targetLin;
    const double fixDeficit = 100.0 * (mFix.meanLin - targetLin) / targetLin;
    require(origDeficit < -15.0, "fixture must exhibit >= 15% luminance deficit");
    require(std::abs(fixDeficit) < std::abs(origDeficit) * 0.40, "luminance conservation insufficient");
    require(mFix.meanLin <= targetLin * 1.05, "conserved luminance overshot target");
    require(mFix.lapRms > mOrig.lapRms * 1.10, "USM sharpness recovery insufficient");

    // 3b) Direct maxGain <= 1.35 safety ceiling check (usmStrength = 0 on heavily dimmed moving frame).
    {
        VfgAntiFlicker ceilingPass;
        VfgAntiFlicker::Config cCfg = cfg;
        cCfg.usmStrength = 0.0f;
        cCfg.maxGain = 3.0f; // must be clamped to <= 1.35
        require(ceilingPass.initialize(fx.device.Get(), cCfg), "ceiling pass init");
        require(ceilingPass.max_gain() <= 1.35f, "ceiling pass maxGain clamped <= 1.35");
        require(ceilingPass.bind_resources(fx.device.Get(), res), "ceiling pass bind");

        std::vector<uint8_t> dimGen(size_t{W} * H * bpp);
        const double dimVal = (mode == VfgAntiFlicker::OutputMode::Hdr10Pq) ? nits_to_pq(45.0)
            : (mode == VfgAntiFlicker::OutputMode::ScRgb) ? 0.25 : 0.35;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                pack_pixel(dimGen, size_t{y} * W + x, dimVal, dimVal, dimVal);
            }
        }
        fx.upload_tex(real0.Get(), foliageA.data(), rowBytes, H);
        fx.upload_tex(real1.Get(), foliageB.data(), rowBytes, H);
        fx.upload_tex(gen1.Get(), dimGen.data(), rowBytes, H);
        fx.run([&](ID3D12GraphicsCommandList* cl) {
            ceilingPass.record_real(cl, 0, true);
            ceilingPass.record_real(cl, 1, false);
            ceilingPass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
        });
        const auto mDimOrig = measure_frame(dimGen, W, H, mode);
        const auto mDimFix = measure_frame(fx.read_tex(gen1.Get(), rowBytes, H), W, H, mode);
        const double ceilRatio = mDimFix.meanLin / std::max(mDimOrig.meanLin, 1e-6);
        require(ceilRatio >= 1.25 && ceilRatio <= 1.36, "Conserve maxGain ceiling violated (> 1.35)");
    }

    // 4) Fast-pan wall: zero brightening overshoot (bounded by min(lowA, lowB)).
    std::vector<uint8_t> wallA(size_t{W} * H * bpp), wallB(size_t{W} * H * bpp), wallGen(size_t{W} * H * bpp);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t idx = size_t{y} * W + x;
            const double vA = (x >= 96) ? brightVal : darkVal;
            const double vB = (x >= 160) ? brightVal : darkVal;
            const double vG = (x >= 128) ? brightVal : darkVal;
            pack_pixel(wallA, idx, vA, vA, vA);
            pack_pixel(wallB, idx, vB, vB, vB);
            pack_pixel(wallGen, idx, vG, vG, vG);
        }
    }
    fx.upload_tex(real0.Get(), wallA.data(), rowBytes, H);
    fx.upload_tex(real1.Get(), wallB.data(), rowBytes, H);
    fx.upload_tex(gen1.Get(), wallGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.record_real(cl, 0, true);
        pass.record_real(cl, 1, false);
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
    });
    const auto mWallOrig = measure_frame(wallGen, W, H, mode);
    const auto mWallFix = measure_frame(fx.read_tex(gen1.Get(), rowBytes, H), W, H, mode);
    const double overshootPct = 100.0 * (mWallFix.meanLin - mWallOrig.meanLin) / mWallOrig.meanLin;
    require(overshootPct < 0.5, "fast-pan wall brightened unexpectedly");

    // 5) cutFlags != 0 predication bypass (DEFAULT-heap buffer at offset 256).
    uint32_t predCut[128]{};
    predCut[64] = 1u; // byte offset 256
    fx.upload_buf(predBuf.Get(), predCut, sizeof(predCut));
    fx.upload_tex(real0.Get(), foliageA.data(), rowBytes, H);
    fx.upload_tex(real1.Get(), foliageB.data(), rowBytes, H);
    fx.upload_tex(gen1.Get(), foliageGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.record_real(cl, 0, true);
        pass.record_real(cl, 1, false);
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, predBuf.Get(), 256, nullptr});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == foliageGen, "cutFlags != 0 predication must bypass");

    // 6) Shader disableFlag != 0 bypass (parity 0 / slot 0).
    fx.upload_tex(gen0.Get(), foliageGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.record_real(cl, 1, true);
        pass.record_real(cl, 0, false);
        pass.compose(cl, {0, gen0.Get(), 0, 0.5f, nullptr, 0, disableUp.Get()});
    });
    require(fx.read_tex(gen0.Get(), rowBytes, H) == foliageGen, "disableFlag != 0 must bypass");

    // 7) reset_history() stale-state bypass.
    pass.reset_history();
    fx.upload_tex(gen1.Get(), foliageGen.data(), rowBytes, H);
    fx.run([&](ID3D12GraphicsCommandList* cl) {
        pass.compose(cl, {1, gen1.Get(), 1, 0.5f, nullptr, 0, nullptr});
    });
    require(fx.read_tex(gen1.Get(), rowBytes, H) == foliageGen, "reset_history must bypass");

    fx.assert_zero_debug_errors(tag);
    std::printf("PASS anti-flicker mode=%s origDeficit=%.2f%% fixDeficit=%.2f%% lapOrig=%.4f lapFix=%.4f overshoot=%.3f%%\n",
        tag, origDeficit, fixDeficit, mOrig.lapRms, mFix.lapRms, overshootPct);
}

} // namespace

int main()
{
    try {
        GpuFixture fx;
        test_gating_and_malformed(fx);
        test_color_mode(fx, VfgAntiFlicker::OutputMode::Sdr, DXGI_FORMAT_R8G8B8A8_UNORM, "sRGB");
        test_color_mode(fx, VfgAntiFlicker::OutputMode::ScRgb, DXGI_FORMAT_R16G16B16A16_FLOAT, "scRGB");
        test_color_mode(fx, VfgAntiFlicker::OutputMode::Hdr10Pq, DXGI_FORMAT_R10G10B10A2_UNORM, "PQ");
        std::printf("ALL vfg_anti_flicker_gpu_tests PASSED\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
