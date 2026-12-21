// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - single offline D3D12 Debug Layer GPU test suite verifying PostPass across
// SDR RGBA8, PQ R10G10B10A2, scRGB RGBA16F, split bit-exactness, settings, NaN/Inf, flat colors, alpha, and NIS.
#include "nis/GpuTest.h"
#include "fg/fg_post_scale.h"
#include "../fg-presenter/post_pass.h"
#include "../fg-presenter/proxy_output.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using nr::Extent;
using nr::fg::ipc::PostScale;
using nr::fg::vfg::PostPass;
using nr::scale::ComPtr;
using nr::scale::Texture;
using nr::scale::barrier;
using nr::scale::checked;
using nr::scale::common;
using nr::scale::test::Gpu;
using nr::scale::test::HalfPixel;
using nr::scale::test::require;
using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

using Float4 = std::array<float, 4>;
using Rgba8Pixel = std::array<uint8_t, 4>;
using Rgb10A2Pixel = uint32_t;

constexpr HALF kHalfPosInf = 0x7C00u;
constexpr HALF kHalfNegInf = 0xFC00u;
constexpr HALF kHalfQNaN = 0x7E00u;
constexpr HALF kHalfNegQNaN = 0xFE00u;

bool half_is_finite(HALF h) noexcept
{
    return (h & 0x7C00u) != 0x7C00u;
}

Rgb10A2Pixel pack_rgb10a2(uint32_t r, uint32_t g, uint32_t b, uint32_t a) noexcept
{
    return (r & 1023u) | ((g & 1023u) << 10u) | ((b & 1023u) << 20u) | ((a & 3u) << 30u);
}

uint32_t quantize_unorm(float v, uint32_t maxCode) noexcept
{
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint32_t>(std::floor(clamped * static_cast<float>(maxCode) + 0.5f));
}

template <class Pixel>
struct FormatTraits;

template <>
struct FormatTraits<Rgba8Pixel> {
    static constexpr DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    static constexpr const char* name = "SDR_RGBA8";
    static Float4 to_float(const Rgba8Pixel& p) noexcept
    {
        return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f};
    }
    static Rgba8Pixel from_float(const Float4& c) noexcept
    {
        return {
            static_cast<uint8_t>(quantize_unorm(c[0], 255u)),
            static_cast<uint8_t>(quantize_unorm(c[1], 255u)),
            static_cast<uint8_t>(quantize_unorm(c[2], 255u)),
            static_cast<uint8_t>(quantize_unorm(c[3], 255u))
        };
    }
    static float flat_tol(float) noexcept { return 1.5f / 255.0f; }
    static float plateau_tol(float) noexcept { return 2.5f / 255.0f; }
    static float bound_eps() noexcept { return 1.5f / 255.0f; }
    static std::string describe(const Rgba8Pixel& p)
    {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "(%u,%u,%u,%u)", p[0], p[1], p[2], p[3]);
        return buf;
    }
};

template <>
struct FormatTraits<Rgb10A2Pixel> {
    static constexpr DXGI_FORMAT format = DXGI_FORMAT_R10G10B10A2_UNORM;
    static constexpr const char* name = "PQ_R10G10B10A2";
    static Float4 to_float(Rgb10A2Pixel p) noexcept
    {
        return {
            static_cast<float>(p & 1023u) / 1023.0f,
            static_cast<float>((p >> 10u) & 1023u) / 1023.0f,
            static_cast<float>((p >> 20u) & 1023u) / 1023.0f,
            static_cast<float>((p >> 30u) & 3u) / 3.0f
        };
    }
    static Rgb10A2Pixel from_float(const Float4& c) noexcept
    {
        return pack_rgb10a2(
            quantize_unorm(c[0], 1023u),
            quantize_unorm(c[1], 1023u),
            quantize_unorm(c[2], 1023u),
            quantize_unorm(c[3], 3u));
    }
    static float flat_tol(float) noexcept { return 2.5f / 1023.0f; }
    static float plateau_tol(float) noexcept { return 4.0f / 1023.0f; }
    static float bound_eps() noexcept { return 2.5f / 1023.0f; }
    static std::string describe(Rgb10A2Pixel p)
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "0x%08x(%u,%u,%u,%u)", p,
            p & 1023u, (p >> 10u) & 1023u, (p >> 20u) & 1023u, (p >> 30u) & 3u);
        return buf;
    }
};

template <>
struct FormatTraits<HalfPixel> {
    static constexpr DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr const char* name = "scRGB_RGBA16F";
    static Float4 to_float(const HalfPixel& p) noexcept
    {
        return {
            XMConvertHalfToFloat(p[0]),
            XMConvertHalfToFloat(p[1]),
            XMConvertHalfToFloat(p[2]),
            XMConvertHalfToFloat(p[3])
        };
    }
    static HalfPixel from_float(const Float4& c) noexcept
    {
        return {
            XMConvertFloatToHalf(c[0]),
            XMConvertFloatToHalf(c[1]),
            XMConvertFloatToHalf(c[2]),
            XMConvertFloatToHalf(c[3])
        };
    }
    static float flat_tol(float expected) noexcept
    {
        return 0.004f * std::max(1.0f, std::abs(expected));
    }
    static float plateau_tol(float expected) noexcept
    {
        return 0.012f * std::max(1.0f, std::abs(expected));
    }
    static float bound_eps() noexcept { return 0.005f; }
    static std::string describe(const HalfPixel& p)
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "[%04x,%04x,%04x,%04x](%.4f,%.4f,%.4f,%.4f)",
            p[0], p[1], p[2], p[3],
            XMConvertHalfToFloat(p[0]), XMConvertHalfToFloat(p[1]),
            XMConvertHalfToFloat(p[2]), XMConvertHalfToFloat(p[3]));
        return buf;
    }
};

void fail_msg(const std::string& msg)
{
    throw std::runtime_error(msg);
}

PostScale make_cfg(uint32_t mode, uint32_t backend, uint32_t strength,
                   bool compare = false, uint32_t deblurStrength = 0) noexcept
{
    PostScale cfg{};
    cfg.mode = mode;
    cfg.backend = backend;
    cfg.strength = strength;
    cfg.compare = compare;
    cfg.deblurStrength = deblurStrength;
    return cfg;
}

Texture make_tex(ID3D12Device* d, Extent e, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, e.width, e.height, 1, 1,
        format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    Texture result;
    const D3D12_CLEAR_VALUE sentinel{format, {{1.f,0.f,1.f,0.f}}};
    checked(d->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, common,
        flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ? &sentinel : nullptr, IID_PPV_ARGS(&result)));
    return result;
}

struct RtvTarget {
    Texture resource;
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
};

RtvTarget make_rtv_target(ID3D12Device* d, Extent e, DXGI_FORMAT format)
{
    RtvTarget target{};
    // Flip swapchain backbuffers carry ALLOW_RENDER_TARGET without UAV.
    target.resource = make_tex(d, e, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_DESCRIPTOR_HEAP_DESC hd{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    checked(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&target.heap)));
    target.rtv = target.heap->GetCPUDescriptorHandleForHeapStart();
    d->CreateRenderTargetView(target.resource.Get(), nullptr, target.rtv);
    return target;
}

template <class Pixel>
void upload_pixels(Gpu& gpu, ID3D12Resource* resource, Extent e, const std::vector<Pixel>& pixels)
{
    require(pixels.size() == static_cast<size_t>(e.width) * e.height, "upload pixel count mismatch");
    Gpu::Transfer transfer(gpu.d.Get(), resource, D3D12_HEAP_TYPE_UPLOAD);
    void* mapped = nullptr;
    checked(transfer.staging->Map(0, nullptr, &mapped));
    for (UINT y = 0; y < e.height; ++y) {
        std::memcpy(
            static_cast<std::byte*>(mapped) + static_cast<size_t>(y) * transfer.memory.PlacedFootprint.Footprint.RowPitch,
            pixels.data() + static_cast<size_t>(y) * e.width,
            static_cast<size_t>(e.width) * sizeof(Pixel));
    }
    transfer.staging->Unmap(0, nullptr);
    barrier(gpu.cmd.Get(), resource, {common, D3D12_RESOURCE_STATE_COPY_DEST});
    gpu.cmd->CopyTextureRegion(&transfer.image, 0, 0, 0, &transfer.memory, nullptr);
    barrier(gpu.cmd.Get(), resource, {D3D12_RESOURCE_STATE_COPY_DEST, common});
    gpu.run();
}

template <class Pixel>
std::vector<Pixel> run_pass(Gpu& gpu, PostPass& pass, const RtvTarget& dest, const PostScale& cfg)
{
    // Poison destination before every pass so partial writes or no-ops cannot hide behind stale data.
    const float sentinel[4]{1.0f, 0.0f, 1.0f, 0.0f};
    barrier(gpu.cmd.Get(), dest.resource.Get(), {common, D3D12_RESOURCE_STATE_RENDER_TARGET});
    gpu.cmd->ClearRenderTargetView(dest.rtv, sentinel, 0, nullptr);
    barrier(gpu.cmd.Get(), dest.resource.Get(), {D3D12_RESOURCE_STATE_RENDER_TARGET, common});
    pass.record(gpu.cmd.Get(), dest.resource.Get(), dest.rtv, cfg);
    gpu.run();
    return gpu.read<Pixel>(dest.resource.Get());
}

// Independent analytical CPU bilinear upsampler matching D3D12 pixel-center clamp semantics.
template <class Pixel>
std::vector<Pixel> cpu_bilinear(const std::vector<Pixel>& src, Extent inE, Extent outE)
{
    std::vector<Pixel> out(static_cast<size_t>(outE.width) * outE.height);
    const int lastX = static_cast<int>(inE.width) - 1;
    const int lastY = static_cast<int>(inE.height) - 1;
    for (uint32_t y = 0; y < outE.height; ++y) {
        const double sy = (static_cast<double>(y) + 0.5) * static_cast<double>(inE.height) /
                          static_cast<double>(outE.height) - 0.5;
        const int y0 = static_cast<int>(std::floor(sy));
        const double fy = sy - static_cast<double>(y0);
        const auto cy0 = static_cast<uint32_t>(std::clamp(y0, 0, lastY));
        const auto cy1 = static_cast<uint32_t>(std::clamp(y0 + 1, 0, lastY));
        for (uint32_t x = 0; x < outE.width; ++x) {
            const double sx = (static_cast<double>(x) + 0.5) * static_cast<double>(inE.width) /
                              static_cast<double>(outE.width) - 0.5;
            const int x0 = static_cast<int>(std::floor(sx));
            const double fx = sx - static_cast<double>(x0);
            const auto cx0 = static_cast<uint32_t>(std::clamp(x0, 0, lastX));
            const auto cx1 = static_cast<uint32_t>(std::clamp(x0 + 1, 0, lastX));
            const Float4 s00 = FormatTraits<Pixel>::to_float(src[static_cast<size_t>(cy0) * inE.width + cx0]);
            const Float4 s10 = FormatTraits<Pixel>::to_float(src[static_cast<size_t>(cy0) * inE.width + cx1]);
            const Float4 s01 = FormatTraits<Pixel>::to_float(src[static_cast<size_t>(cy1) * inE.width + cx0]);
            const Float4 s11 = FormatTraits<Pixel>::to_float(src[static_cast<size_t>(cy1) * inE.width + cx1]);
            Float4 blended{};
            for (size_t c = 0; c < 4; ++c) {
                const double top = static_cast<double>(s00[c]) * (1.0 - fx) + static_cast<double>(s10[c]) * fx;
                const double bot = static_cast<double>(s01[c]) * (1.0 - fx) + static_cast<double>(s11[c]) * fx;
                blended[c] = static_cast<float>(top * (1.0 - fy) + bot * fy);
            }
            out[static_cast<size_t>(y) * outE.width + x] = FormatTraits<Pixel>::from_float(blended);
        }
    }
    return out;
}

template <class Pixel>
size_t count_diff_pixels(const std::vector<Pixel>& a, const std::vector<Pixel>& b,
                         Extent e, uint32_t xBegin, uint32_t xEnd)
{
    size_t diffs = 0;
    for (uint32_t y = 0; y < e.height; ++y) {
        const size_t row = static_cast<size_t>(y) * e.width;
        for (uint32_t x = xBegin; x < xEnd; ++x) {
            if (a[row + x] != b[row + x]) ++diffs;
        }
    }
    return diffs;
}

template <class Pixel>
void require_bit_exact_region(const std::vector<Pixel>& actual, const std::vector<Pixel>& expected,
                              Extent e, uint32_t xBegin, uint32_t xEnd, const char* context)
{
    for (uint32_t y = 0; y < e.height; ++y) {
        const size_t row = static_cast<size_t>(y) * e.width;
        for (uint32_t x = xBegin; x < xEnd; ++x) {
            if (actual[row + x] != expected[row + x]) {
                char buf[256];
                std::snprintf(buf, sizeof(buf),
                    "%s [%s] bit-exact mismatch at (%u,%u): expected %s actual %s",
                    context, FormatTraits<Pixel>::name, x, y,
                    FormatTraits<Pixel>::describe(expected[row + x]).c_str(),
                    FormatTraits<Pixel>::describe(actual[row + x]).c_str());
                fail_msg(buf);
            }
        }
    }
}

template <class Pixel>
double rgb_l1_step(const Pixel& a, const Pixel& b) noexcept
{
    const Float4 fa = FormatTraits<Pixel>::to_float(a);
    const Float4 fb = FormatTraits<Pixel>::to_float(b);
    return (std::abs(double(fb[0]) - double(fa[0])) +
            std::abs(double(fb[1]) - double(fa[1])) +
            std::abs(double(fb[2]) - double(fa[2]))) / 3.0;
}

template <class Pixel>
double max_horiz_grad(const std::vector<Pixel>& img, Extent e, uint32_t y, uint32_t x0, uint32_t x1)
{
    double best = 0.0;
    const size_t row = static_cast<size_t>(y) * e.width;
    for (uint32_t x = x0; x + 1 < x1; ++x)
        best = std::max(best, rgb_l1_step(img[row + x], img[row + x + 1]));
    return best;
}

template <class Pixel>
double stripe_p2v(const std::vector<Pixel>& img, Extent e, uint32_t y, uint32_t x0, uint32_t x1)
{
    const size_t row = static_cast<size_t>(y) * e.width;
    double sumP2v = 0.0;
    for (size_t c = 0; c < 3; ++c) {
        double mn = 1e30, mx = -1e30;
        for (uint32_t x = x0; x < x1; ++x) {
            const double v = FormatTraits<Pixel>::to_float(img[row + x])[c];
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }
        sumP2v += (mx - mn);
    }
    return sumP2v / 3.0;
}

template <class Pixel>
double region_grad_energy(const std::vector<Pixel>& img, Extent e,
                          uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    double total = 0.0;
    for (uint32_t y = y0; y + 1 < y1; ++y) {
        const size_t r0 = static_cast<size_t>(y) * e.width;
        const size_t r1 = static_cast<size_t>(y + 1) * e.width;
        for (uint32_t x = x0; x + 1 < x1; ++x) {
            const double dx = rgb_l1_step(img[r0 + x], img[r0 + x + 1]);
            const double dy = rgb_l1_step(img[r0 + x], img[r1 + x]);
            total += dx*dx + dy*dy;
        }
    }
    return total;
}

template <class Pixel>
void require_plateau(const std::vector<Pixel>& img, Extent e,
                     uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                     const Pixel& expectedPx, const char* context)
{
    const Float4 exp = FormatTraits<Pixel>::to_float(expectedPx);
    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * e.width;
        for (uint32_t x = x0; x < x1; ++x) {
            const Float4 act = FormatTraits<Pixel>::to_float(img[row + x]);
            for (size_t c = 0; c < 4; ++c) {
                const float tol = FormatTraits<Pixel>::plateau_tol(exp[c]);
                if (!std::isfinite(act[c]) || std::abs(act[c] - exp[c]) > tol) {
                    char buf[256];
                    std::snprintf(buf, sizeof(buf),
                        "%s [%s] plateau drift at (%u,%u) ch=%zu: expected %.5f actual %.5f tol=%.5f",
                        context, FormatTraits<Pixel>::name, x, y, c, exp[c], act[c], tol);
                    fail_msg(buf);
                }
            }
        }
    }
}

template <class Pixel>
void require_rgb_bounded(const std::vector<Pixel>& img, Extent e,
                         uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1,
                         const Pixel& loPx, const Pixel& hiPx, const char* context)
{
    const Float4 lo = FormatTraits<Pixel>::to_float(loPx);
    const Float4 hi = FormatTraits<Pixel>::to_float(hiPx);
    const float eps = FormatTraits<Pixel>::bound_eps();
    for (uint32_t y = y0; y < y1; ++y) {
        const size_t row = static_cast<size_t>(y) * e.width;
        for (uint32_t x = x0; x < x1; ++x) {
            const Float4 act = FormatTraits<Pixel>::to_float(img[row + x]);
            for (size_t c = 0; c < 3; ++c) {
                const float mn = std::min(lo[c], hi[c]) - eps;
                const float mx = std::max(lo[c], hi[c]) + eps;
                if (!std::isfinite(act[c]) || act[c] < mn || act[c] > mx) {
                    char buf[256];
                    std::snprintf(buf, sizeof(buf),
                        "%s [%s] ringing/overshoot at (%u,%u) ch=%zu: val=%.5f outside [%.5f, %.5f]",
                        context, FormatTraits<Pixel>::name, x, y, c, act[c], mn, mx);
                    fail_msg(buf);
                }
            }
        }
    }
}

template <class Pixel>
struct EdgePalette {
    Pixel lo;
    Pixel mid;
    Pixel hi;
};

// 128x64 -> 256x128 4-band symmetric scene:
//   Band 0 [0,16):  vertical sharp step edges at x=32 (left half) and x=96 (right half)
//   Band 1 [16,32): 1-texel alternating vertical stripes (Nyquist detail)
//   Band 2 [32,48): 45-degree diagonal step edges on both halves
//   Band 3 [48,64): 1-texel intermediate ramp (lo -> mid -> hi) on both halves
template <class Pixel>
std::vector<Pixel> build_four_band_scene(Extent inE, const EdgePalette<Pixel>& pal)
{
    require(inE.width == 128u && inE.height == 64u, "four-band scene expects 128x64");
    std::vector<Pixel> src(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y) {
        for (uint32_t x = 0; x < inE.width; ++x) {
            const uint32_t lx = x % 64u;
            Pixel px = pal.lo;
            if (y < 16u) {
                px = (lx < 32u) ? pal.lo : pal.hi;
            } else if (y < 32u) {
                px = (x & 1u) ? pal.hi : pal.lo;
            } else if (y < 48u) {
                const int diag = static_cast<int>(lx) - 24 + static_cast<int>(y) - 32;
                px = (diag >= 16) ? pal.hi : pal.lo;
            } else {
                if (lx < 31u) px = pal.lo;
                else if (lx == 31u) px = pal.mid;
                else px = pal.hi;
            }
            src[static_cast<size_t>(y) * inE.width + x] = px;
        }
    }
    return src;
}

template <class Pixel>
void test_format_core(Gpu& gpu, const std::filesystem::path& shaderDir, const EdgePalette<Pixel>& pal)
{
    std::printf("Testing %s\n", FormatTraits<Pixel>::name);
    constexpr Extent inE{128u, 64u}, outE{256u, 128u};
    constexpr DXGI_FORMAT fmt = FormatTraits<Pixel>::format;
    auto fixedInput = make_tex(gpu.d.Get(), inE, fmt, D3D12_RESOURCE_FLAG_NONE);
    auto dest = make_rtv_target(gpu.d.Get(), outE, fmt);
    const auto src = build_four_band_scene(inE, pal);
    upload_pixels(gpu, fixedInput.Get(), inE, src);
    const auto bilinRef = cpu_bilinear(src, inE, outE);

    PostPass pass(gpu.d.Get(), fixedInput.Get(), outE, shaderDir);

    // 1. Edge recovery vs independent bilinear: pure Lanczos2 (strength=0) and default Lanczos2+CAS (strength=35).
    const auto outS0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 0u));
    const auto outS35 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 35u));

    // Plateaus far from edges stay accurate; edge neighborhood has no ringing outside [lo, hi].
    require_plateau(outS0, outE, 12u, 48u, 8u, 24u, pal.lo, "Lanczos2 lo plateau");
    require_plateau(outS0, outE, 80u, 112u, 8u, 24u, pal.hi, "Lanczos2 hi plateau");
    require_plateau(outS35, outE, 140u, 176u, 8u, 24u, pal.lo, "CAS35 lo plateau");
    require_plateau(outS35, outE, 208u, 244u, 8u, 24u, pal.hi, "CAS35 hi plateau");
    require_rgb_bounded(outS0, outE, 8u, 248u, 8u, 24u, pal.lo, pal.hi, "Lanczos2 band0 bounds");
    require_rgb_bounded(outS35, outE, 8u, 248u, 8u, 24u, pal.lo, pal.hi, "CAS35 band0 bounds");

    const double bilinStep = max_horiz_grad(bilinRef, outE, 16u, 184u, 200u);
    const double s0Step = max_horiz_grad(outS0, outE, 16u, 184u, 200u);
    const double s35Step = max_horiz_grad(outS35, outE, 16u, 184u, 200u);
    require(s0Step > bilinStep * 1.08, "Lanczos2 (strength=0) did not beat bilinear on vertical step edge");
    require(s35Step > s0Step * 1.08, "CAS (strength=35) did not beat strength=0 on vertical step edge");

    const double bilinStripe = stripe_p2v(bilinRef, outE, 48u, 144u, 240u);
    const double s0Stripe = stripe_p2v(outS0, outE, 48u, 144u, 240u);
    require(s0Stripe > bilinStripe * 1.25, "Lanczos2 did not beat bilinear on 1px Nyquist stripes");

    const double bilinDiag = region_grad_energy(bilinRef, outE, 144u, 240u, 70u, 90u);
    const double s35Diag = region_grad_energy(outS35, outE, 144u, 240u, 70u, 90u);
    require(s35Diag > bilinDiag * 1.08, "CAS35 did not beat bilinear on 45-degree diagonal edge");

    // 2. Split compare=true: bit-exact against independent bilinear on left 50%, processed reference on right 50%.
    const auto outSplit = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 35u, true));
    require_bit_exact_region(outSplit, bilinRef, outE, 0u, outE.width / 2u, "split left vs independent bilinear");
    require_bit_exact_region(outSplit, outS35, outE, outE.width / 2u, outE.width, "split right vs processed ref");
    require(count_diff_pixels(outSplit, outS35, outE, 0u, outE.width / 2u) > 200u,
        "split left did not differ from processed output");
    require(count_diff_pixels(outSplit, bilinRef, outE, outE.width / 2u, outE.width) > 200u,
        "split right did not differ from bilinear output");

    // 3. Strength 0 disables sharpening + backend mapping & setting effects.
    const auto outB3S35 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 3u, 35u));
    const auto outB3S100 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 3u, 100u));
    const auto outB2S0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 0u));
    const auto outB1S35 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 1u, 35u));
    const auto outB4D0S80 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 4u, 80u, false, 0u));
    const auto outB4D35S0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 4u, 0u, false, 35u));
    const auto outB4D35 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 4u, 35u, false, 35u));
    const auto outB4D80 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 4u, 35u, false, 80u));
    const auto outMode2 = run_pass<Pixel>(gpu, pass, dest, make_cfg(2u, 0u, 35u));
    const auto outS25 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 25u));
    const auto outS60 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 60u));
    const auto outS100 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 100u));
    const auto outMode0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(0u, 0u, 80u, true));

    require_bit_exact_region(outB3S35, outS0, outE, 0u, outE.width, "backend=3 strength=35 vs strength=0");
    require_bit_exact_region(outB3S100, outS0, outE, 0u, outE.width, "backend=3 strength=100 vs strength=0");
    require_bit_exact_region(outB2S0, outS0, outE, 0u, outE.width, "backend=2 strength=0 vs pure Lanczos2");
    require_bit_exact_region(outB4D0S80, outS0, outE, 0u, outE.width, "backend=4 deblurStrength=0 vs strength=0");
    require_bit_exact_region(outB1S35, outS35, outE, 0u, outE.width, "backend=1 (DLSS) vs backend=0");
    require_bit_exact_region(outB4D35S0, outS0, outE, 0u, outE.width, "backend=4 strength=0 must bypass sharpening");
    require_bit_exact_region(outB4D35, outS35, outE, 0u, outE.width, "backend=4 deblurStrength=35 vs backend=0");
    require_bit_exact_region(outMode2, outS35, outE, 0u, outE.width, "mode=2 (4K) vs mode=1 on same dest");

    const double s25Step = max_horiz_grad(outS25, outE, 16u, 184u, 200u);
    const double s60Step = max_horiz_grad(outS60, outE, 16u, 184u, 200u);
    const double s100Step = max_horiz_grad(outS100, outE, 16u, 184u, 200u);
    const double b4D80Step = max_horiz_grad(outB4D80, outE, 16u, 184u, 200u);
    require(s0Step < s25Step && s25Step < s60Step && s60Step < s100Step,
        "CAS strength did not monotonically sharpen step edge (0 < 25 < 60 < 100)");
    require(s35Step < b4D80Step, "backend=4 deblurStrength=80 did not sharpen more than deblurStrength=35");
    require(count_diff_pixels(outMode0, outSplit, outE, 0u, outE.width) > 200u &&
            count_diff_pixels(outMode0, bilinRef, outE, 0u, outE.width / 2u) > 200u,
        "mode=0 did not bypass post-scale compare/CAS path");

    // 4. NIS (backend=2 with nonzero strength): edge recovery, strength effect, split bit-exactness, heap isolation.
    const auto outNis15 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 15u));
    const auto outNis50 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 50u));
    const auto outNis85 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 85u));
    const auto outNisSplit = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 50u, true));

    require(count_diff_pixels(outNis50, outS0, outE, 0u, outE.width) > 200u,
        "NIS strength=50 matched pure Lanczos2");
    require(count_diff_pixels(outNis50, bilinRef, outE, 0u, outE.width) > 200u,
        "NIS strength=50 matched bilinear");
    require_plateau(outNis50, outE, 140u, 176u, 8u, 24u, pal.lo, "NIS50 lo plateau");
    require_plateau(outNis50, outE, 208u, 244u, 8u, 24u, pal.hi, "NIS50 hi plateau");
    require_rgb_bounded(outNis50, outE, 8u, 248u, 8u, 24u, pal.lo, pal.hi, "NIS50 band0 bounds");

    const double nis50Step = max_horiz_grad(outNis50, outE, 16u, 184u, 200u);
    const double nis50Diag = region_grad_energy(outNis50, outE, 144u, 240u, 70u, 90u);
    require(nis50Step > bilinStep * 1.05, "NIS did not beat bilinear on vertical step edge");
    require(nis50Diag > bilinDiag * 1.05, "NIS did not beat bilinear on 45-degree diagonal edge");

    require(count_diff_pixels(outNis85, outNis15, outE, 0u, outE.width) > 50u,
        "NIS strength=85 did not differ from strength=15");
    const double nis15Energy = region_grad_energy(outNis15, outE, 144u, 240u, 8u, 24u) +
                               region_grad_energy(outNis15, outE, 144u, 240u, 70u, 90u) +
                               region_grad_energy(outNis15, outE, 144u, 240u, 102u, 122u);
    const double nis85Energy = region_grad_energy(outNis85, outE, 144u, 240u, 8u, 24u) +
                               region_grad_energy(outNis85, outE, 144u, 240u, 70u, 90u) +
                               region_grad_energy(outNis85, outE, 144u, 240u, 102u, 122u);
    require(nis85Energy > nis15Energy, "NIS strength=85 did not increase edge contrast over strength=15");

    require_bit_exact_region(outNisSplit, bilinRef, outE, 0u, outE.width / 2u, "NIS split left vs bilinear");
    require_bit_exact_region(outNisSplit, outNis50, outE, outE.width / 2u, outE.width, "NIS split right vs NIS ref");
    require(count_diff_pixels(outNisSplit, outNis50, outE, 0u, outE.width / 2u) > 200u,
        "NIS split left did not differ from NIS processed output");
    require(count_diff_pixels(outNisSplit, bilinRef, outE, outE.width / 2u, outE.width) > 200u,
        "NIS split right did not differ from bilinear output");

    // Switching back to non-NIS backend after lazy NIS init must remain bit-exact.
    const auto outS35AfterNis = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 35u));
    require_bit_exact_region(outS35AfterNis, outS35, outE, 0u, outE.width, "backend=0 after NIS init");

    // Verify fixedInput stayed in COMMON and was never mutated.
    const auto readInput = gpu.read<Pixel>(fixedInput.Get());
    require_bit_exact_region(readInput, src, inE, 0u, inE.width, "fixedInput immutability");

    std::printf("  [%s] 2x edge recovery: bilin=%.4f lanczos=%.4f cas35=%.4f cas100=%.4f nis50=%.4f (split bit-exact)\n",
        FormatTraits<Pixel>::name, bilinStep, s0Step, s35Step, s100Step, nis50Step);
}

// 1080p->1440p aspect/scale ratio (4:3 scale: 192x108 -> 256x144, exact 3/4 step).
template <class Pixel>
void test_four_thirds_ratio(Gpu& gpu, const std::filesystem::path& shaderDir, const EdgePalette<Pixel>& pal)
{
    constexpr Extent inE{192u, 108u}, outE{256u, 144u};
    constexpr DXGI_FORMAT fmt = FormatTraits<Pixel>::format;
    auto fixedInput = make_tex(gpu.d.Get(), inE, fmt, D3D12_RESOURCE_FLAG_NONE);
    auto dest = make_rtv_target(gpu.d.Get(), outE, fmt);
    PostPass pass(gpu.d.Get(), fixedInput.Get(), outE, shaderDir);

    // 1D vertical step edges symmetric across both halves (no Y seams => bit-exact hardware bilinear).
    std::vector<Pixel> stepSrc(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y) {
        for (uint32_t x = 0; x < inE.width; ++x) {
            const uint32_t lx = x % 96u;
            stepSrc[static_cast<size_t>(y) * inE.width + x] = (lx < 48u) ? pal.lo : pal.hi;
        }
    }
    upload_pixels(gpu, fixedInput.Get(), inE, stepSrc);
    const auto bilinStepRef = cpu_bilinear(stepSrc, inE, outE);
    const auto cas35 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 35u));
    const auto nis50 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 50u));
    const auto split = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 35u, true));

    const double bG = max_horiz_grad(bilinStepRef, outE, 72u, 180u, 204u);
    const double cG = max_horiz_grad(cas35, outE, 72u, 180u, 204u);
    const double nG = max_horiz_grad(nis50, outE, 72u, 180u, 204u);
    require(cG > bG * 1.10, "4:3 CAS35 did not beat bilinear on step edge");
    require(nG > bG * 1.05, "4:3 NIS50 did not beat bilinear on step edge");
    require_bit_exact_region(split, bilinStepRef, outE, 0u, outE.width / 2u, "4:3 split left vs bilinear");
    require_bit_exact_region(split, cas35, outE, outE.width / 2u, outE.width, "4:3 split right vs CAS35");

    // 1px vertical stripes for pure Lanczos2 (strength=0) recovery at 4:3.
    std::vector<Pixel> stripeSrc(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y)
        for (uint32_t x = 0; x < inE.width; ++x)
            stripeSrc[static_cast<size_t>(y) * inE.width + x] = (x & 1u) ? pal.hi : pal.lo;
    upload_pixels(gpu, fixedInput.Get(), inE, stripeSrc);
    const auto bilinStripeRef = cpu_bilinear(stripeSrc, inE, outE);
    const auto lanc0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 0u));
    require(region_grad_energy(lanc0, outE, 32u, 224u, 32u, 112u) >
            region_grad_energy(bilinStripeRef, outE, 32u, 224u, 32u, 112u) * 1.15,
        "4:3 pure Lanczos2 did not beat bilinear on 1px stripes");
}

template <class Pixel>
void test_flat_colors_for_format(Gpu& gpu, const std::filesystem::path& shaderDir,
                                 const std::vector<Pixel>& swatches)
{
    constexpr Extent inE{128u, 64u}, outE{256u, 128u};
    constexpr DXGI_FORMAT fmt = FormatTraits<Pixel>::format;
    auto fixedInput = make_tex(gpu.d.Get(), inE, fmt, D3D12_RESOURCE_FLAG_NONE);
    auto dest = make_rtv_target(gpu.d.Get(), outE, fmt);
    PostPass pass(gpu.d.Get(), fixedInput.Get(), outE, shaderDir);

    const std::array<PostScale, 4> configs{
        make_cfg(1u, 0u, 50u, false),
        make_cfg(1u, 3u, 0u, false),
        make_cfg(1u, 2u, 50u, false),
        make_cfg(1u, 0u, 50u, true)
    };
    for (size_t s = 0; s < swatches.size(); ++s) {
        const Pixel swatch = swatches[s];
        const Float4 exp = FormatTraits<Pixel>::to_float(swatch);
        std::vector<Pixel> flat(static_cast<size_t>(inE.width) * inE.height, swatch);
        upload_pixels(gpu, fixedInput.Get(), inE, flat);
        for (size_t ci = 0; ci < configs.size(); ++ci) {
            const auto out = run_pass<Pixel>(gpu, pass, dest, configs[ci]);
            for (uint32_t y = 0; y < outE.height; ++y) {
                const size_t row = static_cast<size_t>(y) * outE.width;
                for (uint32_t x = 0; x < outE.width; ++x) {
                    const Float4 act = FormatTraits<Pixel>::to_float(out[row + x]);
                    for (size_t c = 0; c < 4; ++c) {
                        const float tol = FormatTraits<Pixel>::flat_tol(exp[c]);
                        if (!std::isfinite(act[c]) || std::abs(act[c] - exp[c]) > tol) {
                            char buf[256];
                            std::snprintf(buf, sizeof(buf),
                                "flat color [%s] swatch=%zu cfg=%zu at (%u,%u) ch=%zu: expected %.5f actual %.5f tol=%.5f",
                                FormatTraits<Pixel>::name, s, ci, x, y, c, exp[c], act[c], tol);
                            fail_msg(buf);
                        }
                    }
                }
            }
        }
    }
}

template <class Pixel>
void test_alpha_for_format(Gpu& gpu, const std::filesystem::path& shaderDir,
                           const std::vector<Pixel>& constantAlphaSwatches,
                           const Pixel& rgbLoA0, const Pixel& rgbHiA0,
                           const Pixel& rgbLoAMid, const Pixel& rgbHiAMid,
                           const Pixel& alphaEdgeLo, const Pixel& alphaEdgeHi)
{
    constexpr Extent inE{128u, 64u}, outE{256u, 128u};
    constexpr DXGI_FORMAT fmt = FormatTraits<Pixel>::format;
    auto fixedInput = make_tex(gpu.d.Get(), inE, fmt, D3D12_RESOURCE_FLAG_NONE);
    auto dest = make_rtv_target(gpu.d.Get(), outE, fmt);
    PostPass pass(gpu.d.Get(), fixedInput.Get(), outE, shaderDir);

    // 1. Constant non-opaque alpha preserved (never overwritten to 1, RGB never premultiplied/zeroed).
    test_flat_colors_for_format(gpu, shaderDir, constantAlphaSwatches);

    // 2. Zero-alpha RGB step: alpha stays 0 everywhere and CAS is suppressed (strength=80 == strength=0).
    std::vector<Pixel> srcA0(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y)
        for (uint32_t x = 0; x < inE.width; ++x)
            srcA0[static_cast<size_t>(y) * inE.width + x] = ((x % 64u) < 32u) ? rgbLoA0 : rgbHiA0;
    upload_pixels(gpu, fixedInput.Get(), inE, srcA0);
    const auto outA0S0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 0u));
    const auto outA0S80 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 80u));
    const auto outA0Nis = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 50u));
    require_bit_exact_region(outA0S80, outA0S0, outE, 0u, outE.width, "zero-alpha CAS suppression");
    for (const auto& img : {&outA0S0, &outA0S80, &outA0Nis}) {
        for (const Pixel& px : *img) {
            const float a = FormatTraits<Pixel>::to_float(px)[3];
            require(std::isfinite(a) && std::abs(a) <= 1e-5f, "zero alpha was not preserved");
        }
    }

    // 3. Semi-transparent RGB step: CAS sharpens RGB while keeping alpha exact.
    std::vector<Pixel> srcAMid(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y)
        for (uint32_t x = 0; x < inE.width; ++x)
            srcAMid[static_cast<size_t>(y) * inE.width + x] = ((x % 64u) < 32u) ? rgbLoAMid : rgbHiAMid;
    upload_pixels(gpu, fixedInput.Get(), inE, srcAMid);
    const auto outAMidS0 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 0u));
    const auto outAMidS60 = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 60u));
    const float expectedMidA = FormatTraits<Pixel>::to_float(rgbLoAMid)[3];
    require(max_horiz_grad(outAMidS60, outE, 64u, 184u, 200u) >
            max_horiz_grad(outAMidS0, outE, 64u, 184u, 200u) * 1.08,
        "semi-transparent RGB edge did not sharpen with CAS");
    for (const Pixel& px : outAMidS60) {
        const float a = FormatTraits<Pixel>::to_float(px)[3];
        require(std::isfinite(a) && std::abs(a - expectedMidA) <= FormatTraits<Pixel>::flat_tol(expectedMidA),
            "semi-transparent alpha drifted during CAS");
    }

    // 4. Spatially varying alpha step with uniform RGB: plateaus preserved, bounded transition, RGB uncorrupted, split exact.
    std::vector<Pixel> srcAEdge(static_cast<size_t>(inE.width) * inE.height);
    for (uint32_t y = 0; y < inE.height; ++y)
        for (uint32_t x = 0; x < inE.width; ++x)
            srcAEdge[static_cast<size_t>(y) * inE.width + x] = ((x % 64u) < 32u) ? alphaEdgeLo : alphaEdgeHi;
    upload_pixels(gpu, fixedInput.Get(), inE, srcAEdge);
    const auto bilinA = cpu_bilinear(srcAEdge, inE, outE);
    const auto outAEdgeCas = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 50u));
    const auto outAEdgeNis = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 2u, 50u));
    const auto outAEdgeSplit = run_pass<Pixel>(gpu, pass, dest, make_cfg(1u, 0u, 50u, true));

    const Float4 expLo = FormatTraits<Pixel>::to_float(alphaEdgeLo);
    const Float4 expHi = FormatTraits<Pixel>::to_float(alphaEdgeHi);
    const float eps = FormatTraits<Pixel>::bound_eps();
    for (const auto& img : {&outAEdgeCas, &outAEdgeNis}) {
        require_plateau(*img, outE, 140u, 176u, 16u, 112u, alphaEdgeLo, "alpha edge lo plateau");
        require_plateau(*img, outE, 208u, 244u, 16u, 112u, alphaEdgeHi, "alpha edge hi plateau");
        for (uint32_t y = 0; y < outE.height; ++y) {
            const size_t row = static_cast<size_t>(y) * outE.width;
            for (uint32_t x = 0; x < outE.width; ++x) {
                const Float4 px = FormatTraits<Pixel>::to_float((*img)[row + x]);
                require(std::isfinite(px[3]) && px[3] >= expLo[3] - eps && px[3] <= expHi[3] + eps,
                    "alpha transition overshot bounds");
                for (size_t c = 0; c < 3; ++c) {
                    require(std::isfinite(px[c]) && std::abs(px[c] - expLo[c]) <= FormatTraits<Pixel>::flat_tol(expLo[c]),
                        "alpha edge corrupted uniform RGB");
                }
            }
        }
    }
    require_bit_exact_region(outAEdgeSplit, bilinA, outE, 0u, outE.width / 2u, "alpha split left vs bilinear");
    require_bit_exact_region(outAEdgeSplit, outAEdgeCas, outE, outE.width / 2u, outE.width, "alpha split right vs processed");
}

void test_proxy_target(Gpu& gpu)
{
    namespace vfg = nr::fg::vfg;
    ComPtr<IDXGIFactory4> factory;
    checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    for (const UINT mult : {2u, 3u, 4u}) {
        vfg::Session session{};
        session.backend = vfg::Backend::XeFg;
        session.multiplier = mult;
        const auto plan = nr::fg::ipc::capture_plan(session.multiplier, {1920,1080}, {2560,1440},
            make_cfg(1,2,35,true));
        session.width = plan.work.width;
        session.height = plan.work.height;
        const auto desc = vfg::proxy_output(session, 3, 0);
        const std::unique_ptr<HWND__,decltype(&DestroyWindow)> window(
            CreateWindowW(L"STATIC",L"",WS_POPUP,0,0,2560,1440,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr),
            DestroyWindow);
        RECT client{};
        require(window && GetClientRect(window.get(), &client) && client.right == 2560 && client.bottom == 1440,
            "hidden 1440p proxy client");
        ComPtr<IDXGISwapChain1> chain;
        checked(factory->CreateSwapChainForHwnd(gpu.queue.Get(), window.get(), &desc, nullptr, nullptr, &chain));
        DXGI_SWAP_CHAIN_DESC1 actual{};
        checked(chain->GetDesc1(&actual));
        ComPtr<ID3D12Resource> buffer;
        checked(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)));
        require(plan.post.mode == 1 && actual.Scaling == DXGI_SCALING_STRETCH &&
            nr::scale::size(buffer.Get()) == Extent{1920,1080}, "provider must not generate at canvas size");
        checked(chain->Present(0,0));
        gpu.run();
        std::printf("PASS proxy DXGI %ux native=1920x1080 client=2560x1440 stretch (no provider DLL)\n", mult);
    }
}

void test_scrgb_nan_inf(Gpu& gpu, const std::filesystem::path& shaderDir)
{
    constexpr Extent inE{128u, 64u}, outE{256u, 128u};
    auto fixedInput = make_tex(gpu.d.Get(), inE, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE);
    auto dest = make_rtv_target(gpu.d.Get(), outE, DXGI_FORMAT_R16G16B16A16_FLOAT);
    PostPass pass(gpu.d.Get(), fixedInput.Get(), outE, shaderDir);

    const HalfPixel bg = FormatTraits<HalfPixel>::from_float({0.5f, 0.25f, 0.75f, 1.0f});
    const HalfPixel bright = FormatTraits<HalfPixel>::from_float({2.5f, 2.0f, 1.5f, 1.0f});
    const HALF one = XMConvertFloatToHalf(1.0f);
    std::vector<HalfPixel> src(static_cast<size_t>(inE.width) * inE.height, bg);

    struct Hazard { uint32_t x, y; };
    std::vector<Hazard> hazards;
    auto plant = [&](uint32_t x, uint32_t y, HalfPixel value) {
        src[static_cast<size_t>(y) * inE.width + x] = value;
        hazards.push_back({x, y});
    };

    // Isolated non-finite texels.
    plant(24u, 16u, {kHalfQNaN, kHalfQNaN, kHalfQNaN, one});
    plant(56u, 16u, {kHalfPosInf, kHalfPosInf, kHalfPosInf, one});
    plant(88u, 16u, {kHalfNegInf, kHalfNegInf, kHalfNegInf, one});

    // 2x2 all-NaN block so all 4 center Lanczos2 taps are non-finite simultaneously.
    for (uint32_t dy = 0; dy < 2u; ++dy)
        for (uint32_t dx = 0; dx < 2u; ++dx)
            plant(24u + dx, 40u + dy, {kHalfQNaN, kHalfNegQNaN, kHalfQNaN, one});

    // 2x2 mixed +Inf / -Inf / NaN block.
    plant(56u, 40u, {kHalfPosInf, kHalfNegInf, kHalfQNaN, one});
    plant(57u, 40u, {kHalfNegInf, kHalfQNaN, kHalfPosInf, one});
    plant(56u, 41u, {kHalfQNaN, kHalfPosInf, kHalfNegInf, one});
    plant(57u, 41u, {kHalfNegQNaN, kHalfNegInf, kHalfPosInf, one});

    // Mixed single-channel NaN/Inf directly adjacent to a >1 HDR texel.
    plant(88u, 40u, {kHalfQNaN, kHalfPosInf, kHalfNegInf, one});
    plant(89u, 40u, bright);

    upload_pixels(gpu, fixedInput.Get(), inE, src);

    struct Case { const char* label; PostScale cfg; };
    const std::array<Case, 3> cases{{
        {"Lanczos2+CAS", make_cfg(1u, 0u, 50u)},
        {"Lanczos2_noCAS", make_cfg(1u, 3u, 0u)},
        {"NIS", make_cfg(1u, 2u, 50u)}
    }};

    const Float4 expBg = FormatTraits<HalfPixel>::to_float(bg);
    for (const auto& c : cases) {
        const auto out = run_pass<HalfPixel>(gpu, pass, dest, c.cfg);
        size_t cleanChecked = 0;
        for (uint32_t y = 0; y < outE.height; ++y) {
            const size_t row = static_cast<size_t>(y) * outE.width;
            for (uint32_t x = 0; x < outE.width; ++x) {
                const HalfPixel px = out[row + x];
                for (size_t ch = 0; ch < 4; ++ch) {
                    if (!half_is_finite(px[ch]) || !std::isfinite(XMConvertHalfToFloat(px[ch]))) {
                        char buf[256];
                        std::snprintf(buf, sizeof(buf),
                            "NaN/Inf escaped in %s at (%u,%u) ch=%zu raw=0x%04x pixel=%s",
                            c.label, x, y, ch, px[ch], FormatTraits<HalfPixel>::describe(px).c_str());
                        fail_msg(buf);
                    }
                }
                bool nearHazard = false;
                for (const auto& h : hazards) {
                    const int dx = static_cast<int>(x) - static_cast<int>(h.x * 2u);
                    const int dy = static_cast<int>(y) - static_cast<int>(h.y * 2u);
                    if (std::abs(dx) <= 14 && std::abs(dy) <= 14) {
                        nearHazard = true;
                        break;
                    }
                }
                if (!nearHazard) {
                    const Float4 act = FormatTraits<HalfPixel>::to_float(px);
                    for (size_t ch = 0; ch < 4; ++ch) {
                        if (std::abs(act[ch] - expBg[ch]) > 0.004f) {
                            char buf[256];
                            std::snprintf(buf, sizeof(buf),
                                "NaN/Inf polluted clean background in %s at (%u,%u) ch=%zu: expected %.4f actual %.4f",
                                c.label, x, y, ch, expBg[ch], act[ch]);
                            fail_msg(buf);
                        }
                    }
                    ++cleanChecked;
                }
            }
        }
        require(cleanChecked > 20000u, "insufficient clean background pixels verified in NaN/Inf test");
    }
    std::puts("  [scRGB_RGBA16F] NaN/Inf containment verified across Lanczos2+CAS, pure Lanczos2, and NIS");
}

} // namespace

int main(int argc, char** argv) try {
    const std::filesystem::path shaderDir =
        (argc >= 2 && argv[1] && argv[1][0] != '\0') ? std::filesystem::path(argv[1]) : std::filesystem::path(".");

    Gpu gpu;
    test_proxy_target(gpu);

    // Format palettes: exact multiples of 16 (UNORM8/UNORM10) and exact dyadic FP16 (scRGB >1 HDR)
    // so 2D 2x hardware bilinear matches independent CPU bilinear bit-for-bit with zero rounding ambiguity.
    const EdgePalette<Rgba8Pixel> sdrPal{
        Rgba8Pixel{80u, 64u, 96u, 255u},
        Rgba8Pixel{144u, 128u, 160u, 255u},
        Rgba8Pixel{208u, 192u, 224u, 255u}
    };
    const EdgePalette<Rgb10A2Pixel> pqPal{
        pack_rgb10a2(464u, 432u, 480u, 3u),
        pack_rgb10a2(544u, 512u, 560u, 3u),
        pack_rgb10a2(624u, 592u, 640u, 3u)
    };
    const EdgePalette<HalfPixel> scRgbPal{
        FormatTraits<HalfPixel>::from_float({0.5f, 0.25f, 0.75f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({1.5f, 1.25f, 1.75f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({2.5f, 2.25f, 2.75f, 1.0f})
    };

    // 1. Core native->larger (2x) edge recovery, split bit-exactness, strength 0, setting effects, and NIS.
    test_format_core(gpu, shaderDir, sdrPal);
    test_format_core(gpu, shaderDir, pqPal);
    test_format_core(gpu, shaderDir, scRgbPal);

    // 2. Realistic 1080p->1440p (4:3) upscale ratio across all 3 formats.
    test_four_thirds_ratio(gpu, shaderDir, sdrPal);
    test_four_thirds_ratio(gpu, shaderDir, pqPal);
    test_four_thirds_ratio(gpu, shaderDir, scRgbPal);

    // 3. Flat colors across all 3 formats, including HDR >1 and negative scRGB (wide-gamut and all-negative).
    test_flat_colors_for_format<Rgba8Pixel>(gpu, shaderDir, {
        {0u, 0u, 0u, 255u},
        {16u, 32u, 48u, 255u},
        {96u, 144u, 192u, 255u},
        {240u, 224u, 208u, 255u},
        {255u, 255u, 255u, 255u}
    });
    test_flat_colors_for_format<Rgb10A2Pixel>(gpu, shaderDir, {
        pack_rgb10a2(0u, 0u, 0u, 3u),
        pack_rgb10a2(160u, 200u, 240u, 3u),
        pack_rgb10a2(512u, 576u, 448u, 3u),
        pack_rgb10a2(768u, 704u, 640u, 3u),
        pack_rgb10a2(1023u, 1023u, 1023u, 3u)
    });
    test_flat_colors_for_format<HalfPixel>(gpu, shaderDir, {
        FormatTraits<HalfPixel>::from_float({0.0f, 0.0f, 0.0f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({0.25f, 0.5f, 0.75f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({2.5f, 4.0f, 1.5f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({8.0f, 3.0f, 1.25f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({-0.25f, 1.5f, -0.0625f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({1.75f, -0.125f, -0.0625f, 1.0f}),
        FormatTraits<HalfPixel>::from_float({-0.5f, -0.25f, -0.125f, 1.0f})
    });
    std::puts("  flat colors verified (SDR RGBA8, PQ R10G10B10A2, scRGB >1 & negative)");

    // 4. Alpha preservation, zero-alpha CAS suppression, semi-transparent sharpening, and alpha edge split.
    test_alpha_for_format<Rgba8Pixel>(gpu, shaderDir,
        {{80u, 144u, 208u, 0u}, {80u, 144u, 208u, 64u}, {80u, 144u, 208u, 128u}, {80u, 144u, 208u, 192u}},
        {80u, 64u, 96u, 0u}, {208u, 192u, 224u, 0u},
        {80u, 64u, 96u, 128u}, {208u, 192u, 224u, 128u},
        {128u, 160u, 192u, 64u}, {128u, 160u, 192u, 192u});
    test_alpha_for_format<Rgb10A2Pixel>(gpu, shaderDir,
        {pack_rgb10a2(480u, 544u, 608u, 0u), pack_rgb10a2(480u, 544u, 608u, 1u),
         pack_rgb10a2(480u, 544u, 608u, 2u), pack_rgb10a2(480u, 544u, 608u, 3u)},
        pack_rgb10a2(464u, 432u, 480u, 0u), pack_rgb10a2(624u, 592u, 640u, 0u),
        pack_rgb10a2(464u, 432u, 480u, 2u), pack_rgb10a2(624u, 592u, 640u, 2u),
        pack_rgb10a2(512u, 544u, 576u, 0u), pack_rgb10a2(512u, 544u, 576u, 3u));
    test_alpha_for_format<HalfPixel>(gpu, shaderDir,
        {FormatTraits<HalfPixel>::from_float({1.5f, 2.5f, 0.75f, 0.0f}),
         FormatTraits<HalfPixel>::from_float({1.5f, 2.5f, 0.75f, 0.25f}),
         FormatTraits<HalfPixel>::from_float({1.5f, 2.5f, 0.75f, 0.5f}),
         FormatTraits<HalfPixel>::from_float({1.5f, 2.5f, 0.75f, 1.0f})},
        FormatTraits<HalfPixel>::from_float({0.5f, 0.25f, 0.75f, 0.0f}),
        FormatTraits<HalfPixel>::from_float({2.5f, 2.25f, 2.75f, 0.0f}),
        FormatTraits<HalfPixel>::from_float({0.5f, 0.25f, 0.75f, 0.5f}),
        FormatTraits<HalfPixel>::from_float({2.5f, 2.25f, 2.75f, 0.5f}),
        FormatTraits<HalfPixel>::from_float({1.5f, 2.0f, 0.75f, 0.25f}),
        FormatTraits<HalfPixel>::from_float({1.5f, 2.0f, 0.75f, 0.75f}));
    std::puts("  alpha handling verified (SDR RGBA8, PQ R10G10B10A2, scRGB RGBA16F)");

    // 5. scRGB NaN/Inf safety.
    test_scrgb_nan_inf(gpu, shaderDir);

    std::puts("PASS D3D12 debug PostPass: SDR RGBA8, PQ R10G10B10A2, scRGB RGBA16F; edge recovery, split, settings, flat, alpha, NIS, NaN/Inf");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    return 1;
}
