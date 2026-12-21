// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - OBS filter registration, shared immutable ScalePlan, spatial CAS,
// DLSS, and D3D11<->D3D12 interop (VSR 1:1 Deblur / NIS / Lanczos2 / SmartSR) share
// one source instance and capture lifecycle.
#include "obs_upscale_filter.h"
#include "obs_filter.h"
#include "obs_upscale_dlss.h"
#include "obs_split_compare.h"
#include "obs_quality_trace.h"
#ifdef _WIN32
#include "obs_upscale_vsr.h"
#include "nr_upscale.h"
#include "interop.h"
#endif

#include <obs-module.h>
#include <graphics/vec2.h>
#include <graphics/vec4.h>
#include <util/bmem.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

namespace nr::obs_upscale {
namespace {
constexpr char modeKey[] = "output_mode";
constexpr char sharpnessKey[] = "cas_strength";
constexpr char backendKey[] = "scaling_backend";
constexpr char showAdvancedKey[] = "upscale_show_advanced";
constexpr char modelKey[] = "dlss_model";
constexpr char runtimeKey[] = "dlss_runtime_path";
constexpr char dlssHintKey[] = "dlss_hint";
constexpr char smartSrKey[] = "smart_sr";
constexpr char deblurQualityKey[] = "deblur_quality";
constexpr char deblurStrengthKey[] = "deblur_strength";
constexpr char deblurHintKey[] = "deblur_hint";
constexpr char vsrRuntimeKey[] = "vsr_runtime_path";
constexpr char shaderRootKey[] = "upscale_shader_root";
constexpr uint32_t native = 3;

enum class ScaleBackend : uint32_t {
    Bilinear = 0,
    Dlss = 1,
    Nis = 2,
    Lanczos2 = 3,
    Deblur = 4,
};

constexpr bool valid_backend(long long raw) noexcept
{
    return raw >= 0 && raw <= static_cast<long long>(ScaleBackend::Deblur);
}

// Same five-tap CAS weights as nr_cas.hlsl, adapted to OBS's premultiplied
// linear sampling with HDR-safe scaleMax normalization so highlights > 1.0 never clip.
// AMD FidelityFX CAS algorithm copyright (c) 2020 Advanced Micro Devices, Inc.
// See provenance/source-notices/AMD-FidelityFX-CAS-MIT.txt.
constexpr char effectCode[] = R"effect(
uniform float4x4 ViewProj;
uniform texture2d image;
uniform float2 output_step;
uniform float sharpness;
uniform float multiplier;

sampler_state linear_clamp {
    Filter = Linear;
    AddressU = Clamp;
    AddressV = Clamp;
};

struct VertData {
    float4 pos : POSITION;
    float2 uv : TEXCOORD0;
};
VertData VSMain(VertData v) {
    v.pos = mul(float4(v.pos.xyz, 1.0), ViewProj);
    return v;
}
float3 straight(float4 c) {
    return c.rgb / max(c.a, 0.0001);
}
float3 neighbor(float2 uv, float3 center) {
    float4 sampleColor = image.Sample(linear_clamp, uv);
    // Invisible neighbors must not contribute dark or colored halos.
    return lerp(center, max(straight(sampleColor), 0.0), saturate(sampleColor.a));
}
float4 PSCas(VertData v) : TARGET {
    float4 raw = image.Sample(linear_clamp, v.uv);
    if (sharpness <= 0.0 || raw.a <= 0.0001)
        return float4(raw.rgb * multiplier, raw.a);
    float3 orig = straight(raw);
    float3 c = max(orig, 0.0);
    float3 a = neighbor(v.uv - float2(0.0, output_step.y), c);
    float3 b = neighbor(v.uv - float2(output_step.x, 0.0), c);
    float3 d = neighbor(v.uv + float2(output_step.x, 0.0), c);
    float3 e = neighbor(v.uv + float2(0.0, output_step.y), c);
    float3 lo = min(c, min(min(a, e), min(b, d)));
    float3 hi = max(c, max(max(a, e), max(b, d)));
    float3 scaleMax = max(hi, 1.0);
    float3 amp = sqrt(saturate(min(lo, max(2.0 * scaleMax - hi, 0.0)) / max(hi, 0.0001)));
    float3 w = -amp / lerp(8.0, 5.0, sharpness);
    float3 result = max((c + (a + b + d + e) * w) / (1.0 + 4.0 * w), 0.0);
    result = float3(orig.r < 0.0 ? orig.r : result.r,
                    orig.g < 0.0 ? orig.g : result.g,
                    orig.b < 0.0 ? orig.b : result.b);
    return float4(result * (raw.a * multiplier), raw.a);
}
technique Draw {
    pass {
        vertex_shader = VSMain(v);
        pixel_shader = PSCas(v);
    }
}
)effect";

struct Settings {
    bool enabled = true;
    bool keepSize = false;
    uint32_t mode = native;
    uint32_t strength = 35;
    ScaleBackend backend = ScaleBackend::Bilinear;
    uint32_t model = 1;
    std::string runtime;
    bool smartSr = false;
    uint32_t deblurQuality = 15;
    uint32_t deblurStrength = 100;
    std::string vsrRuntime;
    std::string shaderRoot;
    bool operator==(const Settings&) const = default;
};

constexpr gs_color_space spaces[] = {
    GS_CS_SRGB, GS_CS_SRGB_16F, GS_CS_709_EXTENDED, GS_CS_709_SCRGB,
};

bool supported_space(gs_color_space space) noexcept
{
    switch (space) {
    case GS_CS_SRGB:
    case GS_CS_SRGB_16F:
    case GS_CS_709_EXTENDED:
    case GS_CS_709_SCRGB:
        return true;
    default:
        return false;
    }
}

bool is_hdr_space(gs_color_space space) noexcept
{
    return space == GS_CS_709_EXTENDED || space == GS_CS_709_SCRGB;
}

bool is_linear_16f_space(gs_color_space space) noexcept
{
    return space == GS_CS_SRGB_16F || space == GS_CS_709_EXTENDED || space == GS_CS_709_SCRGB;
}

nr::Extent input_extent(obs_source_t* target)
{
    return target ? nr::Extent{obs_source_get_base_width(target), obs_source_get_base_height(target)}
                  : nr::Extent{0, 0};
}

nr::Extent output_extent(nr::Extent in, uint32_t mode)
{
    const auto out = nr::upscale_extent(in, mode);
    // D3D11 maximum 2D dimension; extreme aspect ratios can exceed it in cover mode.
    return (out.width > 16384 || out.height > 16384) ? in : out;
}

// Single immutable scale plan shared between dimensions() and render().
struct FilterPlan {
    const obs_source_t* target;
    const std::shared_ptr<const Settings> settings;
    const bool hasEffect;
    const gs_color_space space;
    const nr::ScalePlan scale;
    const ScaleBackend backend;
    const uint32_t strength;
    const bool usable;
    const bool passthrough;
    const bool useDlss;
    const bool useSmartSr;

    bool matches(const obs_source_t* t, nr::Extent in, gs_color_space s,
                 const std::shared_ptr<const Settings>& cfg, bool effectReady) const noexcept
    {
        return target == t && scale.source == in && space == s &&
               settings == cfg && hasEffect == effectReady;
    }
};

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
std::atomic<uint64_t> nextInteropInstance{1000};

std::filesystem::path utf8_path(const std::string& value)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()), value.size()));
}

std::filesystem::path module_dir()
{
    wchar_t path[32768]{};
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&module_dir), &mod) && mod) {
        const DWORD len = GetModuleFileNameW(mod, path, ARRAYSIZE(path));
        if (len && len < ARRAYSIZE(path))
            return std::filesystem::path(path).parent_path();
    }
    return {};
}

std::filesystem::path executable_dir()
{
    wchar_t path[32768]{};
    const DWORD len = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (len && len < ARRAYSIZE(path))
        return std::filesystem::path(path).parent_path();
    return {};
}

std::filesystem::path resolve_shader_dir(const std::string& overrideRoot, const wchar_t* probe)
{
    std::error_code ec;
    const auto has = [&](const std::filesystem::path& dir) {
        return !dir.empty() && std::filesystem::is_regular_file(dir / probe, ec);
    };
    if (!overrideRoot.empty()) {
        const auto p = utf8_path(overrideRoot);
        if (has(p)) return p;
    }
    if (const auto mod = module_dir(); has(mod)) return mod;
    if (obs_current_module()) {
        if (char* raw = obs_module_file("shaders")) {
            const auto p = utf8_path(raw);
            bfree(raw);
            if (has(p)) return p;
        }
    }
    if (const auto exe = executable_dir(); has(exe)) return exe;
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec && has(cwd)) return cwd;
    return {};
}

std::vector<std::byte> read_shader_file(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
        throw std::runtime_error("upscale shader unavailable");
    const auto length = file.tellg();
    if (length <= 0 || length > 16 * 1024 * 1024)
        throw std::runtime_error("upscale shader invalid length");
    std::vector<std::byte> data(static_cast<size_t>(length));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(data.data()), length);
    if (!file)
        throw std::runtime_error("upscale shader read failed");
    return data;
}

VsrPaths resolve_vsr_paths(const std::string& overrideDll, const std::filesystem::path& shaders)
{
    std::error_code ec;
    std::filesystem::path dll;
    if (!overrideDll.empty()) {
        dll = utf8_path(overrideDll);
    } else {
        const auto exe = executable_dir();
        if (!exe.empty() && std::filesystem::is_regular_file(exe / L"vsr" / L"nvngx_vsr.dll", ec))
            dll = exe / L"vsr" / L"nvngx_vsr.dll";
        else if (const auto mod = module_dir(); !mod.empty())
            dll = mod / L"nvngx_vsr.dll";
        else
            dll = shaders / L"nvngx_vsr.dll";
    }
    std::filesystem::path cache;
    if (obs_current_module()) {
        if (char* raw = obs_module_config_path("upscale-vsr")) {
            cache = utf8_path(raw);
            bfree(raw);
        }
    }
    if (cache.empty() || !cache.is_absolute())
        cache = std::filesystem::temp_directory_path(ec) / L"obs-nr-upscale-vsr";
    return {dll, cache, shaders};
}

bool wait_d3d12_fence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD timeoutMs) noexcept
{
    if (!fence || !value)
        return true;
    const auto done = fence->GetCompletedValue();
    if (done == UINT64_MAX)
        return false;
    if (done >= value)
        return true;
    if (!event || !ResetEvent(event) || FAILED(fence->SetEventOnCompletion(value, event)))
        return false;
    return WaitForSingleObject(event, timeoutMs) == WAIT_OBJECT_0 &&
           fence->GetCompletedValue() != UINT64_MAX && fence->GetCompletedValue() >= value;
}

struct SharedSurface {
    ComPtr<ID3D12Resource> d3d12;
    ComPtr<ID3D11Texture2D> d3d11;
    HANDLE handle = nullptr;
    ~SharedSurface() { if (handle) CloseHandle(handle); }
    SharedSurface() = default;
    SharedSurface(const SharedSurface&) = delete;
    SharedSurface& operator=(const SharedSurface&) = delete;

    void create(ID3D12Device* dev12, ID3D11Device5* dev11, Extent ext)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = ext.width;
        desc.Height = ext.height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                     D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        if (FAILED(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &desc,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&d3d12))))
            throw std::runtime_error("D3D12 shared upscale texture");
        if (FAILED(dev12->CreateSharedHandle(d3d12.Get(), nullptr, GENERIC_ALL, nullptr, &handle)))
            throw std::runtime_error("D3D12 shared upscale handle");
        if (FAILED(dev11->OpenSharedResource1(handle, IID_PPV_ARGS(&d3d11))))
            throw std::runtime_error("D3D11 open shared upscale texture");
    }
};

struct DeblurSession {
    const uint64_t instance;
    const Extent size;
    const gs_color_space space;
    const uint32_t quality;
    const uint32_t strengthPct;
    const std::string vsrRuntime;
    const std::string shaderRoot;
    std::shared_ptr<interop::Context> context;
    std::unique_ptr<interop::Bridge> bridge;
    std::unique_ptr<ObsUpscaleVsr> vsr;
    gs_texture_t* presentation = nullptr;
    HANDLE event = nullptr;
    uint64_t serial = 0;
    bool previousSlow = false;
    DeblurResult lastRoute = DeblurResult::Rejected;

    DeblurSession(ID3D11Device* d3d11, Extent ext, gs_color_space sp, const Settings& cfg)
        : instance(nextInteropInstance.fetch_add(1)), size(ext), space(sp),
          quality(cfg.deblurQuality), strengthPct(cfg.deblurStrength),
          vsrRuntime(cfg.vsrRuntime), shaderRoot(cfg.shaderRoot)
    {
        const auto dxilDir = resolve_shader_dir(cfg.shaderRoot, L"nr_cas.dxil");
        const auto csoDir = resolve_shader_dir(cfg.shaderRoot, L"nr_interop_vertex.cso");
        if (dxilDir.empty() || csoDir.empty())
            throw std::runtime_error("deblur shaders unavailable");
        context = interop::Context::create(d3d11);
        const bool linear16f = is_linear_16f_space(sp);
        const FrameDescriptor desc{ext, {0, 0, ext.width, ext.height},
            linear16f ? PixelFormat::Rgba16Float : PixelFormat::Rgba8,
            linear16f ? ColorSpace::ScRgbLinear : ColorSpace::Rec709Srgb,
            AlphaMode::Premultiplied, 80.0f};
        bridge = std::make_unique<interop::Bridge>(context, 1, desc,
            read_shader_file(csoDir / L"nr_interop_vertex.cso"),
            read_shader_file(csoDir / L"nr_interop_pixel.cso"));
        const Deblur deblurCfg{ext, ext, cfg.deblurQuality, static_cast<float>(cfg.deblurStrength) / 100.0f};
        vsr = std::make_unique<ObsUpscaleVsr>(context->device(), deblurCfg, resolve_vsr_paths(cfg.vsrRuntime, dxilDir));
        event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event)
            throw std::runtime_error("deblur wait event");
        presentation = gs_texture_create(ext.width, ext.height, linear16f ? GS_RGBA16F : GS_RGBA, 1, nullptr, 0);
        if (!presentation)
            throw std::runtime_error("deblur presentation texture");
    }

    ~DeblurSession()
    {
        if (presentation) {
            gs_texture_destroy(presentation);
            presentation = nullptr;
        }
        if (bridge && !bridge->close()) {
            // Never destroy unresolved GPU leases.
            (void)vsr.release();
            (void)bridge.release();
        }
        if (event)
            CloseHandle(event);
    }

    bool matches(ID3D11Device* d3d11, Extent ext, gs_color_space sp, const Settings& cfg) const noexcept
    {
        return size == ext && space == sp && quality == cfg.deblurQuality &&
               strengthPct == cfg.deblurStrength && vsrRuntime == cfg.vsrRuntime &&
               shaderRoot == cfg.shaderRoot && context &&
               interop::compatible_context(d3d11, context->device(), context->queue());
    }

    gs_texture_t* run(ID3D11Device* d3d11, ID3D11Texture2D* captured, uint64_t intervalNs)
    {
        if (!captured || !bridge || !vsr || !presentation)
            return nullptr;
        const uint64_t next = ++serial;
        const JobKey key{{instance, 1, next}, 1, 1, next};
        const auto ticket = bridge->capture(key, captured);
        if (!ticket)
            return nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        const auto route = vsr->submit(*bridge, *ticket, previousSlow);
        lastRoute = route;
        if (route == DeblurResult::Rejected)
            return nullptr;
        const auto own = bridge->ownership(ticket->slot);
        if (!wait_d3d12_fence(bridge->worker_fence(), own.worker, event, 500))
            return nullptr;
        const auto elapsedNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        const uint64_t budgetNs = intervalNs ? intervalNs : 16'666'667ull;
        previousSlow = elapsedNs > budgetNs;
        const auto view = bridge->acquire_output(*ticket);
        if (!view)
            return nullptr;
        auto* outTex = static_cast<ID3D11Texture2D*>(gs_texture_get_obj(presentation));
        ComPtr<ID3D11DeviceContext> ctx11;
        d3d11->GetImmediateContext(&ctx11);
        if (outTex && ctx11)
            ctx11->CopyResource(outTex, view->texture);
        auto consumerEvent = interop::ConsumerEvent::create();
        if (!consumerEvent || !bridge->end_consumer(*view, consumerEvent) ||
            WaitForSingleObject(consumerEvent->handle(), 500) != WAIT_OBJECT_0)
            return nullptr;
        return outTex ? presentation : nullptr;
    }
};

struct SpatialD3d12Session {
    const ScalePlan plan;
    const ScaleBackend backend;
    const bool smartSrEnabled;
    const std::string shaderRoot;
    std::filesystem::path shadersDir;
    std::shared_ptr<interop::Context> context;
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> ctx11;
    SharedSurface input;
    SharedSurface output;
    ComPtr<ID3D12Fence> fence12;
    ComPtr<ID3D11Fence> fence11;
    HANDLE fenceHandle = nullptr;
    HANDLE waitEvent = nullptr;
    UINT64 fenceValue = 0;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::unique_ptr<NisScaler> nis;
    std::unique_ptr<Lanczos2Reduce> lanczos;
    std::unique_ptr<SmartSR> smartSr;
    ComPtr<ID3D12Resource> smartReduced;
    std::optional<Extent> smartReducedExtent;
    std::unique_ptr<NisScaler> smartNis;
    gs_texture_t* presentation = nullptr;

    SpatialD3d12Session(ID3D11Device* d3d11, ScalePlan p, ScaleBackend b, const Settings& cfg)
        : plan(p), backend(b), smartSrEnabled(cfg.smartSr), shaderRoot(cfg.shaderRoot)
    {
        shadersDir = resolve_shader_dir(cfg.shaderRoot, L"ScaleBlit.dxil");
        if (shadersDir.empty())
            throw std::runtime_error("spatial D3D12 shaders unavailable");
        context = interop::Context::create(d3d11);
        if (FAILED(d3d11->QueryInterface(IID_PPV_ARGS(&device11))))
            throw std::runtime_error("D3D11.4 device required");
        ComPtr<ID3D11DeviceContext> imm;
        d3d11->GetImmediateContext(&imm);
        if (!imm || FAILED(imm.As(&ctx11)))
            throw std::runtime_error("D3D11.4 context required");
        auto* dev12 = context->device();
        input.create(dev12, device11.Get(), p.source);
        output.create(dev12, device11.Get(), p.output);
        if (FAILED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12))) ||
            FAILED(dev12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &fenceHandle)) ||
            FAILED(device11->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&fence11))))
            throw std::runtime_error("D3D11/D3D12 shared upscale fence");
        waitEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!waitEvent)
            throw std::runtime_error("upscale fence event");
        if (FAILED(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(list->Close()))
            throw std::runtime_error("D3D12 upscale command list");
        switch (b) {
        case ScaleBackend::Nis:
            nis = std::make_unique<NisScaler>(dev12, p, shadersDir);
            break;
        case ScaleBackend::Lanczos2:
            lanczos = std::make_unique<Lanczos2Reduce>(dev12, shadersDir);
            break;
        case ScaleBackend::Bilinear:
        case ScaleBackend::Dlss:
        case ScaleBackend::Deblur:
            throw std::invalid_argument("invalid D3D12 spatial backend");
        }
        if (smartSrEnabled)
            smartSr = std::make_unique<SmartSR>(dev12, p.source, shadersDir);
        presentation = gs_texture_create(p.output.width, p.output.height, GS_RGBA16F, 1, nullptr, 0);
        if (!presentation)
            throw std::runtime_error("upscale presentation texture");
    }

    ~SpatialD3d12Session()
    {
        const bool drained = wait_d3d12_fence(fence12.Get(), fenceValue, waitEvent, 1500);
        if (presentation) {
            gs_texture_destroy(presentation);
            presentation = nullptr;
        }
        if (!drained) {
            // Retain live D3D12 objects if completion could not be proved.
            (void)nis.release();
            (void)lanczos.release();
            (void)smartSr.release();
            (void)smartNis.release();
        }
        if (fenceHandle) CloseHandle(fenceHandle);
        if (waitEvent) CloseHandle(waitEvent);
    }

    bool matches(ID3D11Device* d3d11, ScalePlan p, ScaleBackend b, const Settings& cfg) const noexcept
    {
        return plan.source == p.source && plan.output == p.output && plan.hdr == p.hdr &&
               backend == b && smartSrEnabled == cfg.smartSr && shaderRoot == cfg.shaderRoot &&
               context && interop::compatible_context(d3d11, context->device(), context->queue());
    }

    void ensure_smart_reduced(Extent reduced)
    {
        if (smartReduced && smartReducedExtent && *smartReducedExtent == reduced)
            return;
        smartReduced.Reset();
        smartNis.reset();
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = reduced.width;
        desc.Height = reduced.height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(context->device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(&smartReduced))))
            throw std::runtime_error("SmartSR intermediate texture");
        if (backend == ScaleBackend::Nis)
            smartNis = std::make_unique<NisScaler>(context->device(), ScalePlan{reduced, plan.output, plan.hdr}, shadersDir);
        smartReducedExtent.emplace(reduced);
    }

    gs_texture_t* run(ID3D11Texture2D* captured, gs_color_space space, float sharpness)
    {
        if (!captured || !presentation)
            return nullptr;
        if (!wait_d3d12_fence(fence12.Get(), fenceValue, waitEvent, 500))
            return nullptr;
        ctx11->CopyResource(input.d3d11.Get(), captured);
        const UINT64 producerDone = ++fenceValue;
        if (FAILED(ctx11->Signal(fence11.Get(), producerDone)))
            return nullptr;
        ctx11->Flush();
        auto* queue = context->queue();
        if (FAILED(queue->Wait(fence12.Get(), producerDone)))
            return nullptr;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
            return nullptr;
        const UINT64 workerDone = ++fenceValue;
        ID3D12Resource* scaleSource = input.d3d12.Get();
        NisScaler* activeNis = nis.get();
        if (smartSr) {
            const SmartSrSource meta{space == GS_CS_SRGB ? ColorSpace::Rec709Srgb : ColorSpace::ScRgbLinear};
            const Extent reduced = smartSr->update(meta);
            (void)smartSr->probe(list.Get(), input.d3d12.Get(), {fence12.Get(), workerDone});
            if (reduced.width && reduced.height && reduced != plan.source) {
                ensure_smart_reduced(reduced);
                if (smartSr->reduce(list.Get(), {input.d3d12.Get(), smartReduced.Get()}, meta)) {
                    scaleSource = smartReduced.Get();
                    if (smartNis)
                        activeNis = smartNis.get();
                }
            }
        }
        bool recorded = false;
        switch (backend) {
        case ScaleBackend::Nis:
            recorded = activeNis && activeNis->record(list.Get(), {scaleSource, output.d3d12.Get()}, sharpness);
            break;
        case ScaleBackend::Lanczos2:
            recorded = lanczos && lanczos->record(list.Get(), {scaleSource, output.d3d12.Get()}, plan.hdr);
            break;
        case ScaleBackend::Bilinear:
        case ScaleBackend::Dlss:
        case ScaleBackend::Deblur:
            recorded = false;
            break;
        }
        if (!recorded || FAILED(list->Close()))
            return nullptr;
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(queue->Signal(fence12.Get(), workerDone)))
            return nullptr;
        if (FAILED(ctx11->Wait(fence11.Get(), workerDone)))
            return nullptr;
        auto* outTex = static_cast<ID3D11Texture2D*>(gs_texture_get_obj(presentation));
        if (!outTex)
            return nullptr;
        ctx11->CopyResource(outTex, output.d3d11.Get());
        return presentation;
    }
};
#endif
}

struct Filter {
    explicit Filter(obs_source_t* source_) : source(source_) {}
    obs_source_t* source;
    split::Setting splitSetting;
    split::Canvas splitCanvas;
    gs_effect_t* effect = nullptr;
    gs_eparam_t* outputStep = nullptr;
    gs_eparam_t* sharpness = nullptr;
    gs_eparam_t* multiplier = nullptr;
    gs_eparam_t* image = nullptr;
    ObsUpscaleDlss* dlss = nullptr;
    gs_texrender_t* capture[2]{};
    gs_color_format captureFormat = GS_UNKNOWN;
    uint32_t captureWidth = 0, captureHeight = 0;
    uint64_t ticks[2]{};
    uint64_t lastTraceTick{};
    unsigned current = 0;
    obs_source_t* lastTarget = nullptr; // Compare identity only; never dereference after the draw.
    std::shared_ptr<const Settings> lastSettings;
    bool dlssAttempted = false;
    bool publishedDlss = false;
    ObsUpscaleFlowRequest capturedFlow; // Displayed Shared-NVOF provenance of capture[f.current].
    std::atomic<bool> reset{false};
    std::atomic<std::shared_ptr<const Settings>> settings;
    mutable std::atomic<std::shared_ptr<const FilterPlan>> plan;

    // Consistent per-draw telemetry for sr_flow_snapshot and sr_plan_snapshot.
    std::atomic<uint64_t> snapPresentTick{0};
    std::atomic<uint64_t> snapCapturedTick{0};
    std::atomic<bool> snapUpscaled{false};
    std::atomic<bool> snapTemporal{false};
    std::atomic<bool> snapNgxActive{false};
    std::atomic<bool> snapUsedDlss{false};
    std::atomic<bool> snapInteropActive{false};
    std::atomic<int> snapDeblurRoute{0};

#ifdef _WIN32
    gs_texrender_t* interopCapture = nullptr;
    gs_color_format interopCaptureFormat = GS_UNKNOWN;
    std::unique_ptr<DeblurSession> deblur;
    std::unique_ptr<SpatialD3d12Session> spatial12;
    bool interopFailed = false;
#endif
};

namespace {
std::shared_ptr<const FilterPlan> compute_plan(const Filter& f, obs_source_t* target)
{
    const auto in = input_extent(target);
    const auto cfg = f.settings.load(std::memory_order_acquire);
    const auto space = target ? obs_source_get_color_space(target, OBS_COUNTOF(spaces), spaces) : GS_CS_SRGB;
    const bool hasEffect = f.effect != nullptr;
    if (const auto existing = f.plan.load(std::memory_order_acquire)) {
        if (existing->matches(target, in, space, cfg, hasEffect))
            return existing;
    }
    const bool usable = target && hasEffect && cfg && (cfg->enabled || cfg->keepSize) &&
                        in.width && in.height && supported_space(space) && cfg->mode != 0;
    const ScaleBackend backend = (cfg && cfg->enabled) ? cfg->backend : ScaleBackend::Bilinear;
    const uint32_t strength = (cfg && cfg->enabled) ? cfg->strength : 0u;
    const nr::Extent out = [&]() -> nr::Extent {
        if (!usable)
            return in;
        switch (backend) {
        case ScaleBackend::Deblur:
            return in; // 1:1 Deblur is strictly native resolution.
        case ScaleBackend::Bilinear:
        case ScaleBackend::Dlss:
        case ScaleBackend::Nis:
        case ScaleBackend::Lanczos2:
            return output_extent(in, cfg->mode);
        }
        return in;
    }();
    const bool useDlss = usable && cfg->enabled && backend == ScaleBackend::Dlss && (cfg->mode == native || in != out);
    const bool passthrough = !usable || (backend == ScaleBackend::Bilinear && in == out && strength == 0);
    const bool useSmartSr = usable && cfg->enabled && cfg->smartSr &&
                            (backend == ScaleBackend::Nis || backend == ScaleBackend::Lanczos2);
    auto next = std::make_shared<const FilterPlan>(FilterPlan{
        target, cfg, hasEffect, space, nr::ScalePlan{in, out, is_hdr_space(space)},
        backend, strength, usable, passthrough, useDlss, useSmartSr});
    f.plan.store(next, std::memory_order_release);
    return next;
}

#ifdef _WIN32
gs_texture_t* capture_for_interop(Filter& f, nr::Extent in, gs_color_space captureSpace)
{
    const auto format = gs_get_format_from_space(captureSpace);
    if (f.interopCapture && f.interopCaptureFormat != format) {
        gs_texrender_destroy(f.interopCapture);
        f.interopCapture = nullptr;
        f.interopCaptureFormat = GS_UNKNOWN;
    }
    if (!f.interopCapture) {
        f.interopCapture = gs_texrender_create(format, GS_ZS_NONE);
        f.interopCaptureFormat = format;
    }
    if (!f.interopCapture)
        return nullptr;
    gs_texrender_reset(f.interopCapture);
    const bool prevSrgb = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(false);
    const bool begun = gs_texrender_begin_with_color_space(f.interopCapture, in.width, in.height, captureSpace);
    if (!begun) {
        gs_enable_framebuffer_srgb(prevSrgb);
        return nullptr;
    }
    gs_blend_state_push();
    gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    vec4 clear{};
    gs_clear(GS_CLEAR_COLOR, &clear, 0, 0);
    gs_ortho(0, static_cast<float>(in.width), 0, static_cast<float>(in.height), -100, 100);
    obs_source_skip_video_filter(f.source);
    gs_blend_state_pop();
    gs_texrender_end(f.interopCapture);
    gs_enable_framebuffer_srgb(prevSrgb);
    return gs_texrender_get_texture(f.interopCapture);
}

void draw_interop_texture(Filter& f, gs_texture_t* tex, nr::Extent out,
                          bool linear16fTex, float multiplier)
{
    const auto destSpace = gs_get_color_space();
    const bool destIsSrgb = destSpace == GS_CS_SRGB;
    const bool prevLinear = gs_set_linear_srgb(linear16fTex ? destIsSrgb : !destIsSrgb);
    const bool prevSrgb = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(linear16fTex ? destIsSrgb : !destIsSrgb);
    gs_effect_set_float(f.sharpness, 0.0f);
    gs_effect_set_float(f.multiplier, multiplier);
    if (!linear16fTex && !destIsSrgb)
        gs_effect_set_texture_srgb(f.image, tex);
    else
        gs_effect_set_texture(f.image, tex);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    while (gs_effect_loop(f.effect, "Draw"))
        gs_draw_sprite(tex, 0, out.width, out.height);
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(prevSrgb);
    gs_set_linear_srgb(prevLinear);
}

bool draw_deblur(Filter& f, const FilterPlan& plan, float multiplier)
{
    if (f.interopFailed || gs_get_device_type() != GS_DEVICE_DIRECT3D_11)
        return false;
    auto* d3d11 = static_cast<ID3D11Device*>(gs_get_device_obj());
    if (!d3d11)
        return false;
    try {
        if (!f.deblur || !f.deblur->matches(d3d11, plan.scale.source, plan.space, *plan.settings)) {
            f.deblur.reset();
            f.deblur = std::make_unique<DeblurSession>(d3d11, plan.scale.source, plan.space, *plan.settings);
        }
        auto* captured = capture_for_interop(f, plan.scale.source, plan.space);
        auto* captured11 = captured ? static_cast<ID3D11Texture2D*>(gs_texture_get_obj(captured)) : nullptr;
        auto* outTex = f.deblur->run(d3d11, captured11, obs_get_frame_interval_ns());
        f.snapDeblurRoute.store(static_cast<int>(f.deblur->lastRoute), std::memory_order_relaxed);
        if (!outTex)
            return false;
        draw_interop_texture(f, outTex, plan.scale.output, is_linear_16f_space(plan.space), multiplier);
        return true;
    } catch (const std::exception& e) {
        blog(LOG_INFO, "obs-nr-upscale: 1:1 Deblur unavailable, falling back to CAS: %s", e.what());
        f.deblur.reset();
        f.interopFailed = true;
        f.snapDeblurRoute.store(static_cast<int>(DeblurResult::Cas), std::memory_order_relaxed);
        return false;
    }
}

bool draw_spatial_d3d12(Filter& f, const FilterPlan& plan, float multiplier)
{
    if (f.interopFailed || gs_get_device_type() != GS_DEVICE_DIRECT3D_11)
        return false;
    auto* d3d11 = static_cast<ID3D11Device*>(gs_get_device_obj());
    if (!d3d11)
        return false;
    try {
        if (!f.spatial12 || !f.spatial12->matches(d3d11, plan.scale, plan.backend, *plan.settings)) {
            f.spatial12.reset();
            f.spatial12 = std::make_unique<SpatialD3d12Session>(d3d11, plan.scale, plan.backend, *plan.settings);
        }
        const auto captureSpace = plan.space == GS_CS_SRGB ? GS_CS_SRGB_16F : plan.space;
        auto* captured = capture_for_interop(f, plan.scale.source, captureSpace);
        auto* captured11 = captured ? static_cast<ID3D11Texture2D*>(gs_texture_get_obj(captured)) : nullptr;
        auto* outTex = f.spatial12->run(captured11, plan.space, static_cast<float>(plan.strength) / 100.0f);
        if (!outTex)
            return false;
        draw_interop_texture(f, outTex, plan.scale.output, true, multiplier);
        return true;
    } catch (const std::exception& e) {
        blog(LOG_INFO, "obs-nr-upscale: D3D12 spatial backend unavailable, falling back to CAS: %s", e.what());
        f.spatial12.reset();
        f.interopFailed = true;
        return false;
    }
}
#endif
}

Extent dimensions(const Filter& f)
{
    auto* target = obs_filter_get_target(f.source);
    return compute_plan(f, target)->scale.output;
}

fg::ipc::PostScale post_scale(const Filter& f)
{
    const auto plan = compute_plan(f, obs_filter_get_target(f.source));
    if (!plan->usable) return {};
    // In integrated comparison mode the canvas keeps its size but shows
    // bilinear. The presenter needs the original request for the right half.
    const auto& cfg = *plan->settings;
    return {cfg.mode, static_cast<uint32_t>(cfg.backend), cfg.strength, cfg.model,
        cfg.deblurQuality, cfg.deblurStrength, !cfg.enabled && cfg.keepSize, cfg.smartSr};
}

bool update(Filter* f, obs_data_t* settings, bool enabled, bool keepSize)
{
    if (!f)
        return false;
    const auto rawMode = obs_data_get_int(settings, modeKey);
    const auto mode = rawMode >= 0 && rawMode <= native ? static_cast<uint32_t>(rawMode) : 0u;
    const auto strength = static_cast<uint32_t>(std::clamp(obs_data_get_int(settings, sharpnessKey), 0LL, 100LL));
    const auto rawBackend = obs_data_get_int(settings, backendKey);
    const auto backend = valid_backend(rawBackend) ? static_cast<ScaleBackend>(rawBackend) : ScaleBackend::Bilinear;
    const auto rawModel = obs_data_get_int(settings, modelKey);
    const auto model = rawModel >= 0 && rawModel <= 2 ? static_cast<uint32_t>(rawModel) : 1u;
    const bool smartSr = obs_data_get_bool(settings, smartSrKey);
    const auto rawQ = obs_data_has_user_value(settings, deblurQualityKey) || obs_data_has_default_value(settings, deblurQualityKey)
        ? obs_data_get_int(settings, deblurQualityKey) : 15LL;
    const auto deblurQuality = static_cast<uint32_t>(std::clamp(rawQ, 12LL, 15LL));
    const auto rawS = obs_data_has_user_value(settings, deblurStrengthKey) || obs_data_has_default_value(settings, deblurStrengthKey)
        ? obs_data_get_int(settings, deblurStrengthKey) : 100LL;
    const auto deblurStrength = static_cast<uint32_t>(std::clamp(rawS, 0LL, 100LL));
    Settings next{enabled, keepSize, mode, strength, backend, model,
                  obs_data_get_string(settings, runtimeKey), smartSr, deblurQuality, deblurStrength,
                  obs_data_get_string(settings, vsrRuntimeKey), obs_data_get_string(settings, shaderRootKey)};
    const auto current = f->settings.load(std::memory_order_acquire);
    if (current && *current == next)
        return false;
    f->settings.store(std::make_shared<const Settings>(std::move(next)), std::memory_order_release);
    return true;
}

void enabled_changed(void* data, calldata_t*)
{
    static_cast<Filter*>(data)->reset.store(true);
}

static void sr_snapshot(void* data, calldata_t* params);
static void sr_plan_snapshot(void* data, calldata_t* params);

Filter* create(obs_data_t* settings, obs_source_t* source)
{
    auto* f = new (std::nothrow) Filter(source);
    if (!f)
        return nullptr;
    update(f, settings, true);
    char* error = nullptr;
    obs_enter_graphics();
    f->effect = gs_effect_create(effectCode, "obs-nr-upscale.effect", &error);
    if (f->effect) {
        f->outputStep = gs_effect_get_param_by_name(f->effect, "output_step");
        f->sharpness = gs_effect_get_param_by_name(f->effect, "sharpness");
        f->multiplier = gs_effect_get_param_by_name(f->effect, "multiplier");
        f->image = gs_effect_get_param_by_name(f->effect, "image");
    }
    obs_leave_graphics();
    if (!f->effect)
        blog(LOG_WARNING, "obs-nr-upscale: spatial effect unavailable, passing through: %s", error ? error : "");
    bfree(error);
    signal_handler_connect(obs_source_get_signal_handler(source), "enable", enabled_changed, f);
    // Both the standalone filter and the FG tap's integrated SR must publish the
    // same read-only telemetry seam on the source that owns this draw.
    proc_handler_add(obs_source_get_proc_handler(source),
        "void sr_flow_snapshot(out int ofa_exec, out int shared_hits, out int shared_fallbacks, "
        "out int shared_misses, out int local_fallback, out int dedup_holds, out int ngx_resets, "
        "out int present_tick, out int captured_tick, "
        "out bool upscaled, out bool temporal, out bool ngx_active)",
        sr_snapshot, f);
    proc_handler_add(obs_source_get_proc_handler(source),
        "void sr_plan_snapshot(out int src_w, out int src_h, out int out_w, out int out_h, "
        "out bool hdr, out int backend, out int deblur_route, out bool interop_active)",
        sr_plan_snapshot, f);
    return f;
}

void destroy(Filter* f)
{
    if (!f)
        return;
    signal_handler_disconnect(obs_source_get_signal_handler(f->source), "enable", enabled_changed, f);
    obs_upscale_dlss_destroy(f->dlss);
    obs_enter_graphics();
#ifdef _WIN32
    f->deblur.reset();
    f->spatial12.reset();
    gs_texrender_destroy(f->interopCapture);
    f->interopCapture = nullptr;
#endif
    f->splitCanvas.clear();
    for (auto* capture : f->capture)
        gs_texrender_destroy(capture);
    if (f->effect)
        gs_effect_destroy(f->effect);
    obs_leave_graphics();
    delete f;
}

// The libobs filter helper owns its render target privately. Capture explicitly
// for DLSS so the fallback can reuse this exact frame without a second source draw.
namespace {
struct NrProbe {
    bool present = false, enabled = false, ready = false;
    uint64_t instance = 0, generation = 0;
};

struct NrFilterSearch {
    obs_source_t* found = nullptr;
};

void find_nr_filter(obs_source_t*, obs_source_t* child, void* param)
{
    auto& search = *static_cast<NrFilterSearch*>(param);
    if (search.found || !child)
        return;
    const char* id = obs_source_get_id(child);
    if (id && !std::strcmp(id, "susemi_nr_filter"))
        search.found = child;
}

// Same public, read-only seam the OBS properties use: the NR filter publishes its
// instance and resource generation on the graphics owner thread.
NrProbe probe_nr(obs_source_t* parent)
{
    NrProbe probe;
    if (!parent)
        return probe;
    NrFilterSearch search;
    obs_source_enum_filters(parent, find_nr_filter, &search);
    if (!search.found)
        return probe;
    probe.present = true;
    probe.enabled = obs_source_enabled(search.found);
    calldata_t data;
    calldata_init(&data);
    if (proc_handler_call(obs_source_get_proc_handler(search.found), "nr_sampler_snapshot", &data)) {
        probe.instance = static_cast<uint64_t>(calldata_int(&data, "instance"));
        probe.generation = static_cast<uint64_t>(calldata_int(&data, "resource_generation"));
        probe.ready = calldata_int(&data, "admission") == static_cast<long long>(nr::sampler::Admission::Ready);
    }
    calldata_free(&data);
    return probe;
}

// The displayed frame for the captured tick; a missing record while NR owns the
// chain is a late frame, never permission for speculative local OFA.
ObsUpscaleFlowRequest flow_request(obs_source_t* parent, uint64_t tick)
{
    ObsUpscaleFlowRequest request;
    request.displayedTick = tick;
    request.previousDisplayedTick = tick > 1 ? tick - 1 : 0;
    const auto probe = probe_nr(parent);
    SrFlowInput decision{probe.present, probe.enabled, probe.ready};
    if (probe.present && probe.enabled && probe.ready && probe.instance) {
        request.sourceInstanceId = probe.instance;
        request.resourceGeneration = probe.generation;
        request.broker = nr::find_flow_broker(probe.instance, probe.generation);
        if (request.broker) {
            const auto displayed = request.broker->displayed(probe.generation, tick);
            if (displayed) {
                decision.displayFound = true;
                decision.owner = displayed->owner;
                decision.provenance = displayed->provenance;
                decision.pairAvailable =
                    displayed->provenance == nr::FlowProvenance::Valid && displayed->pair.has_value();
                if (decision.pairAvailable) {
                    request.pair = displayed->pair;
                    request.sharedMvToken = displayed->pair->currColorKey.submissionSerial;
                }
                request.reset = displayed->provenance == nr::FlowProvenance::Reset ||
                                displayed->provenance == nr::FlowProvenance::Discontinuity;
            }
        }
    }
    request.mode = sr_flow_mode(decision);
    return request;
}
}

static bool draw_dlss(Filter& f, const FilterPlan& plan, bool& outUsedTemporalDlss)
{
    outUsedTemporalDlss = false;
    const auto& settings = *plan.settings;
    const auto in = plan.scale.source;
    const auto out = plan.scale.output;
    const auto space = plan.space;
    if (!f.dlssAttempted) {
        f.dlss = obs_upscale_dlss_create();
        f.dlssAttempted = true;
    }
    if (!f.dlss)
        return false;
    const auto format = gs_get_format_from_space(space);
    if (f.captureFormat != format || f.captureWidth != in.width || f.captureHeight != in.height) {
        for (auto*& capture : f.capture) {
            gs_texrender_destroy(capture);
            capture = nullptr;
        }
        f.captureFormat = format;
        f.captureWidth = in.width;
        f.captureHeight = in.height;
        f.ticks[0] = f.ticks[1] = 0;
    }
    const auto now = obs_get_video_frame_time();
    const auto interval = obs_get_frame_interval_ns();
    if (!now || !interval)
        return false;
    if (f.ticks[f.current] != now) {
        const auto next = f.current ^ 1u;
        if (!f.capture[next])
            f.capture[next] = gs_texrender_create(format, GS_ZS_NONE);
        f.ticks[next] = 0;
        auto* capture = f.capture[next];
        if (!capture)
            return false;
        gs_texrender_reset(capture);
        if (!gs_texrender_begin_with_color_space(capture, in.width, in.height, space)) {
            obs_upscale_dlss_reset(f.dlss);
            f.ticks[0] = f.ticks[1] = 0;
            return false;
        }
        gs_blend_state_push();
        gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
        vec4 clear{};
        gs_clear(GS_CLEAR_COLOR, &clear, 0, 0);
        gs_ortho(0, static_cast<float>(in.width), 0, static_cast<float>(in.height), -100, 100);
        obs_source_skip_video_filter(f.source);
        gs_blend_state_pop();
        gs_texrender_end(capture);
        f.current = next;
        f.ticks[next] = now;
        f.capturedFlow = flow_request(obs_filter_get_parent(f.source), nr::sampler::canonical_tick(now, interval));
    }
    const auto previous = f.current ^ 1u;
    const auto prior = f.ticks[previous];
    // Spatial and temporal output must represent the same OBS tick. A late
    // DLSS completion is never shown after its spatial twin was presented.
    const bool adjacent = prior && now > prior && now - prior <= interval + interval / 2;
    auto* input = gs_texrender_get_texture(f.capture[f.current]);
    if (!input)
        return false;
    auto* prevTex = adjacent ? gs_texrender_get_texture(f.capture[previous]) : nullptr;
    auto* spatial = prevTex ? prevTex : input;
    uint64_t spatialPresentTick = prevTex ? prior : now;
#if defined(_WIN32) && defined(OBS_NR_VFG_QA_ACTION)
    if (obs_upscale_dlss_qa_legacy_pacing()) {
        spatial = input;
        spatialPresentTick = now;
    }
#endif
    auto* output = obs_upscale_dlss_render(f.dlss, input, adjacent ? prior : 0,
                                          out.width, out.height, settings.model, settings.runtime.c_str(),
                                          &f.capturedFlow);
    if (nr::quality::trace_frames() && f.lastTraceTick != now) {
        f.lastTraceTick = now;
        const auto* parent = obs_filter_get_parent(f.source);
        const auto* uuid = parent ? obs_source_get_uuid(parent) : nullptr;
        blog(LOG_INFO, "[quality] stage=sr obs_tick_ns=%llu input_tick_ns=%llu source=%s path=%s size=%ux%u",
             nr::quality::id(now), nr::quality::id(output ? (adjacent ? prior : now) : spatialPresentTick),
             uuid ? uuid : "-", output ? "dlss" : "spatial_fallback", out.width, out.height);
    }
    const bool linear16f = is_linear_16f_space(space);
    const bool destIsSrgb = gs_get_color_space() == GS_CS_SRGB;
    const bool linear = gs_set_linear_srgb(destIsSrgb);
    const bool srgb = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(destIsSrgb);
    if (output)
        gs_effect_set_texture(f.image, output);
    else if (!linear16f)
        gs_effect_set_texture_srgb(f.image, spatial);
    else
        gs_effect_set_texture(f.image, spatial);
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    while (gs_effect_loop(f.effect, "Draw"))
        gs_draw_sprite(output ? output : spatial, 0, out.width, out.height);
    gs_blend_state_pop();
    gs_enable_framebuffer_srgb(srgb);
    gs_set_linear_srgb(linear);
    if (output) {
        outUsedTemporalDlss = true;
        if (!f.publishedDlss) {
            f.publishedDlss = true;
            blog(LOG_INFO, "obs-nr-upscale: presented DLSS frame (%ux%u -> %ux%u)",
                 in.width, in.height, out.width, out.height);
        }
    } else {
        f.snapPresentTick.store(spatialPresentTick, std::memory_order_relaxed);
        f.snapCapturedTick.store(now, std::memory_order_relaxed);
        f.snapUpscaled.store(in != out, std::memory_order_relaxed);
        f.snapTemporal.store(spatialPresentTick != now, std::memory_order_relaxed);
        f.snapNgxActive.store(false, std::memory_order_relaxed);
    }
    return true;
}

void render(Filter& f, bool canvasOnly)
{
    auto* target = obs_filter_get_target(f.source);
    if (!target || !obs_filter_get_parent(f.source))
        return;
    const auto plan = compute_plan(f, target);
    const auto& settings = *plan->settings;
    const auto in = plan->scale.source;
    const auto out = plan->scale.output;
    const auto space = plan->space;
    const bool settingsChanged = !f.lastSettings || *f.lastSettings != settings;
    const bool dlssInvalidated = f.reset.exchange(false) || canvasOnly || f.lastTarget != target || !plan->useDlss || !f.lastSettings ||
        f.lastSettings->mode != settings.mode || f.lastSettings->backend != settings.backend ||
        f.lastSettings->model != settings.model || f.lastSettings->runtime != settings.runtime;
    if (dlssInvalidated) {
        obs_upscale_dlss_reset(f.dlss);
        f.ticks[0] = f.ticks[1] = 0;
        f.publishedDlss = false;
    }
#ifdef _WIN32
    if (f.lastTarget != target || settingsChanged) {
        f.interopFailed = false;
        if (plan->backend != ScaleBackend::Deblur)
            f.deblur.reset();
        if (plan->backend != ScaleBackend::Nis && plan->backend != ScaleBackend::Lanczos2)
            f.spatial12.reset();
    }
#endif
    f.lastTarget = target;
    f.lastSettings = plan->settings;
    const uint64_t now = obs_get_video_frame_time();
    f.snapPresentTick.store(now, std::memory_order_relaxed);
    f.snapCapturedTick.store(now, std::memory_order_relaxed);
    f.snapUpscaled.store(in != out, std::memory_order_relaxed);
    f.snapTemporal.store(false, std::memory_order_relaxed);
    f.snapNgxActive.store(false, std::memory_order_relaxed);
    f.snapUsedDlss.store(false, std::memory_order_relaxed);
    f.snapInteropActive.store(false, std::memory_order_relaxed);

    if (plan->passthrough) {
        obs_source_skip_video_filter(f.source);
        return;
    }

    const auto step = vec2{1.0f / static_cast<float>(out.width), 1.0f / static_cast<float>(out.height)};
    const float multiplier = (space != GS_CS_709_SCRGB && gs_get_color_space() == GS_CS_709_SCRGB)
        ? obs_get_video_sdr_white_level() / 80.0f : 1.0f;
    gs_effect_set_vec2(f.outputStep, &step);
    gs_effect_set_float(f.sharpness, static_cast<float>(plan->strength) / 100.0f);
    gs_effect_set_float(f.multiplier, multiplier);

    // Duplicate draws, pending imports and mismatched canvas colour spaces
    // must not run temporal SR or block on the interop queue during VFG.
    switch (canvasOnly ? ScaleBackend::Bilinear : plan->backend) {
    case ScaleBackend::Dlss: {
        bool usedTemporalDlss = false;
        if (plan->useDlss && draw_dlss(f, *plan, usedTemporalDlss)) {
            f.snapUsedDlss.store(usedTemporalDlss, std::memory_order_release);
            return;
        }
        break;
    }
    case ScaleBackend::Deblur:
#ifdef _WIN32
        if (draw_deblur(f, *plan, multiplier)) {
            f.snapInteropActive.store(true, std::memory_order_relaxed);
            return;
        }
#endif
        break;
    case ScaleBackend::Nis:
    case ScaleBackend::Lanczos2:
#ifdef _WIN32
        if (draw_spatial_d3d12(f, *plan, multiplier)) {
            f.snapInteropActive.store(true, std::memory_order_relaxed);
            return;
        }
#endif
        break;
    case ScaleBackend::Bilinear:
        break;
    }

    // Spatial CAS fallback / default bilinear+CAS path (SDR and HDR).
    gs_effect_set_float(f.sharpness, canvasOnly ? 0.f : static_cast<float>(plan->strength) / 100.0f);
    gs_effect_set_float(f.multiplier, multiplier);
    if (!obs_source_process_filter_begin_with_color_space(f.source, gs_get_format_from_space(space), space,
                                                          OBS_NO_DIRECT_RENDERING))
        return;
    gs_blend_state_push();
    gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
    obs_source_process_filter_end(f.source, f.effect, out.width, out.height);
    gs_blend_state_pop();
}

void defaults(obs_data_t* settings)
{
    obs_data_set_default_int(settings, modeKey, native);
    obs_data_set_default_int(settings, sharpnessKey, 35);
    obs_data_set_default_int(settings, backendKey, static_cast<long long>(ScaleBackend::Bilinear));
    obs_data_set_default_bool(settings, showAdvancedKey, false);
    obs_data_set_default_int(settings, modelKey, 1);
    obs_data_set_default_string(settings, runtimeKey, "");
    obs_data_set_default_bool(settings, smartSrKey, false);
    obs_data_set_default_int(settings, deblurQualityKey, 15);
    obs_data_set_default_int(settings, deblurStrengthKey, 100);
    obs_data_set_default_string(settings, vsrRuntimeKey, "");
}

// Public read-only seam for the FG tap: whether SR upscaled and which tick its
// presented frame belongs to (the temporal output trails the capture by one).
static void sr_snapshot(void* data, calldata_t* params)
{
    const auto* filter = static_cast<const Filter*>(data);
    if (!filter)
        return;
    ObsUpscaleDlssStats stats{};
    const bool hasDlss = filter->dlss && obs_upscale_dlss_stats(filter->dlss, &stats);
    calldata_set_int(params, "ofa_exec", static_cast<int64_t>(hasDlss ? stats.ofaExec : 0));
    calldata_set_int(params, "shared_hits", static_cast<int64_t>(hasDlss ? stats.sharedMvHits : 0));
    calldata_set_int(params, "shared_fallbacks", static_cast<int64_t>(hasDlss ? stats.sharedMvFallbacks : 0));
    calldata_set_int(params, "shared_misses", static_cast<int64_t>(hasDlss ? stats.sharedMvMisses : 0));
    calldata_set_int(params, "local_fallback", static_cast<int64_t>(hasDlss ? stats.localFallback : 0));
    calldata_set_int(params, "dedup_holds", static_cast<int64_t>(hasDlss ? stats.dedupHolds : 0));
    calldata_set_int(params, "ngx_resets", static_cast<int64_t>(hasDlss ? stats.ngxResets : 0));
    if (filter->snapUsedDlss.load(std::memory_order_acquire) && hasDlss) {
        calldata_set_int(params, "present_tick", static_cast<int64_t>(stats.presentTick));
        calldata_set_int(params, "captured_tick", static_cast<int64_t>(stats.capturedTick));
        calldata_set_bool(params, "upscaled", stats.upscaled);
        calldata_set_bool(params, "temporal", stats.temporal);
        calldata_set_bool(params, "ngx_active", stats.ngxActive);
    } else {
        calldata_set_int(params, "present_tick", static_cast<int64_t>(filter->snapPresentTick.load(std::memory_order_relaxed)));
        calldata_set_int(params, "captured_tick", static_cast<int64_t>(filter->snapCapturedTick.load(std::memory_order_relaxed)));
        calldata_set_bool(params, "upscaled", filter->snapUpscaled.load(std::memory_order_relaxed));
        calldata_set_bool(params, "temporal", filter->snapTemporal.load(std::memory_order_relaxed));
        calldata_set_bool(params, "ngx_active", filter->snapNgxActive.load(std::memory_order_relaxed));
    }
}

static void sr_plan_snapshot(void* data, calldata_t* params)
{
    const auto* filter = static_cast<const Filter*>(data);
    if (!filter)
        return;
    const auto plan = filter->plan.load(std::memory_order_acquire);
    calldata_set_int(params, "src_w", plan ? static_cast<int64_t>(plan->scale.source.width) : 0);
    calldata_set_int(params, "src_h", plan ? static_cast<int64_t>(plan->scale.source.height) : 0);
    calldata_set_int(params, "out_w", plan ? static_cast<int64_t>(plan->scale.output.width) : 0);
    calldata_set_int(params, "out_h", plan ? static_cast<int64_t>(plan->scale.output.height) : 0);
    calldata_set_bool(params, "hdr", plan && plan->scale.hdr);
    calldata_set_int(params, "backend", plan ? static_cast<int64_t>(plan->backend) : 0);
    calldata_set_int(params, "deblur_route", filter->snapDeblurRoute.load(std::memory_order_relaxed));
    calldata_set_bool(params, "interop_active", filter->snapInteropActive.load(std::memory_order_relaxed));
}

static bool sync_controls(obs_properties_t* props, obs_property_t*, obs_data_t* settings)
{
    sync_visibility(props, settings);
    return true;
}

void sync_visibility(obs_properties_t* props, obs_data_t* settings)
{
    if (!props || !settings)
        return;
    const bool enabled = obs_data_get_int(settings, modeKey) != 0;
    const bool showAdvanced = obs_data_get_bool(settings, showAdvancedKey);
    const auto rawBackend = obs_data_get_int(settings, backendKey);
    const auto backend = valid_backend(rawBackend) ? static_cast<ScaleBackend>(rawBackend) : ScaleBackend::Bilinear;
    const bool dlss = enabled && backend == ScaleBackend::Dlss;
    const bool smartSrCapable = enabled && (backend == ScaleBackend::Nis || backend == ScaleBackend::Lanczos2);
    const bool deblur = enabled && backend == ScaleBackend::Deblur;
    const bool sharpCapable = enabled && (backend == ScaleBackend::Bilinear || backend == ScaleBackend::Dlss ||
                                          backend == ScaleBackend::Nis);
    if (auto* p = obs_properties_get(props, backendKey))
        obs_property_set_enabled(p, enabled);
    if (auto* p = obs_properties_get(props, sharpnessKey))
        obs_property_set_enabled(p, sharpCapable);
    for (const auto* key : {modelKey, dlssHintKey})
        if (auto* p = obs_properties_get(props, key)) obs_property_set_visible(p, showAdvanced && dlss);
    if (auto* p = obs_properties_get(props, smartSrKey))
        obs_property_set_visible(p, showAdvanced && smartSrCapable);
    for (const auto* key : {deblurQualityKey, deblurStrengthKey, deblurHintKey})
        if (auto* p = obs_properties_get(props, key)) obs_property_set_visible(p, showAdvanced && deblur);
    for (const auto* key : {sharpnessKey, "upscale_info"})
        if (auto* p = obs_properties_get(props, key)) obs_property_set_visible(p, showAdvanced);
    if (obs_properties_get(props, "vfg_upscale") == nullptr) {
        for (const auto* key : {"split_compare_enabled", "split_compare_position", "split_compare_swap"})
            if (auto* p = obs_properties_get(props, key)) obs_property_set_visible(p, showAdvanced);
    }
}

void add_properties(obs_properties_t* props)
{
    auto* modes = obs_properties_add_list(props, modeKey, obs_module_text("Upscale.Output"),
                                         OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(modes, obs_module_text("Upscale.Off"), 0);
    obs_property_list_add_int(modes, obs_module_text("Upscale.Native"), native);
    obs_property_list_add_int(modes, "1440p", 1);
    obs_property_list_add_int(modes, "4K", 2);
    obs_property_set_modified_callback(modes, sync_controls);
    auto* backend = obs_properties_add_list(props, backendKey, obs_module_text("Upscale.Backend"),
                                           OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(backend, obs_module_text("Upscale.Bilinear"), static_cast<long long>(ScaleBackend::Bilinear));
    obs_property_list_add_int(backend, obs_module_text("Upscale.Dlss"), static_cast<long long>(ScaleBackend::Dlss));
    obs_property_list_add_int(backend, obs_module_text("Upscale.Nis"), static_cast<long long>(ScaleBackend::Nis));
    obs_property_list_add_int(backend, obs_module_text("Upscale.Lanczos2"), static_cast<long long>(ScaleBackend::Lanczos2));
    obs_property_list_add_int(backend, obs_module_text("Upscale.Deblur"), static_cast<long long>(ScaleBackend::Deblur));
    obs_property_set_modified_callback(backend, sync_controls);
    auto* showAdv = obs_properties_add_bool(props, showAdvancedKey, obs_module_text("Upscale.ShowAdvanced"));
    obs_property_set_long_description(showAdv, obs_module_text("Upscale.Hint.ShowAdvanced"));
    obs_property_set_modified_callback(showAdv, sync_controls);
    auto* model = obs_properties_add_list(props, modelKey, obs_module_text("Upscale.DlssModel"),
                                         OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(model, obs_module_text("Upscale.DlssModelK"), 0);
    obs_property_list_add_int(model, obs_module_text("Upscale.DlssModelM"), 1);
    obs_property_list_add_int(model, obs_module_text("Upscale.DlssModelL"), 2);
    obs_property_set_visible(model, false);
    auto* dlssHint = obs_properties_add_text(props, dlssHintKey, obs_module_text("Upscale.DlssHint"), OBS_TEXT_INFO);
    obs_property_set_visible(dlssHint, false);
    auto* smartSr = obs_properties_add_bool(props, smartSrKey, obs_module_text("Upscale.SmartSr"));
    obs_property_set_long_description(smartSr, obs_module_text("Upscale.Hint.SmartSr"));
    obs_property_set_visible(smartSr, false);
    auto* deblurQ = obs_properties_add_list(props, deblurQualityKey, obs_module_text("Upscale.DeblurQuality"),
                                            OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(deblurQ, obs_module_text("Upscale.DeblurQuality.12"), 12);
    obs_property_list_add_int(deblurQ, obs_module_text("Upscale.DeblurQuality.13"), 13);
    obs_property_list_add_int(deblurQ, obs_module_text("Upscale.DeblurQuality.14"), 14);
    obs_property_list_add_int(deblurQ, obs_module_text("Upscale.DeblurQuality.15"), 15);
    obs_property_set_visible(deblurQ, false);
    auto* deblurStr = obs_properties_add_int_slider(props, deblurStrengthKey, obs_module_text("Upscale.DeblurStrength"), 0, 100, 1);
    obs_property_set_visible(deblurStr, false);
    auto* deblurHint = obs_properties_add_text(props, deblurHintKey, obs_module_text("Upscale.DeblurHint"), OBS_TEXT_INFO);
    obs_property_set_visible(deblurHint, false);
    auto* sharp = obs_properties_add_int_slider(props, sharpnessKey, obs_module_text("Upscale.Strength"), 0, 100, 1);
    obs_property_set_visible(sharp, false);
    auto* infoText = obs_properties_add_text(props, "upscale_info", obs_module_text("Upscale.Hint"), OBS_TEXT_INFO);
    obs_property_set_visible(infoText, false);
}
}

extern "C" void nr_register_upscale_filter(void)
{
    using namespace nr::obs_upscale;
    obs_source_info info{};
    info.id = "susemi_upscale_filter";
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB | OBS_SOURCE_DEPRECATED;
    info.get_name = [](void*) { return obs_module_text("Upscale.Name"); };
    info.create = [](obs_data_t* settings, obs_source_t* source) -> void* {
        auto* filter = create(settings, source);
        if (filter)
            filter->splitSetting.update(settings);
        return filter;
    };
    info.destroy = [](void* data) { destroy(static_cast<Filter*>(data)); };
    info.update = [](void* data, obs_data_t* settings) {
        auto* filter = static_cast<Filter*>(data);
        filter->splitSetting.update(settings);
        update(filter, settings, true);
    };
    info.get_defaults = [](obs_data_t* settings) {
        defaults(settings);
        nr::split::defaults(settings);
    };
    info.get_properties = [](void* opaque) {
        auto* props = obs_properties_create();
        add_properties(props);
        nr::split::add_properties(props);
        if (opaque) {
            if (auto* cur = obs_source_get_settings(static_cast<Filter*>(opaque)->source)) {
                sync_visibility(props, cur);
                obs_data_release(cur);
            }
        } else {
            for (const auto* key : {"split_compare_enabled", "split_compare_position", "split_compare_swap"})
                if (auto* p = obs_properties_get(props, key)) obs_property_set_visible(p, false);
        }
        return props;
    };
    info.get_width = [](void* data) { return dimensions(*static_cast<Filter*>(data)).width; };
    info.get_height = [](void* data) { return dimensions(*static_cast<Filter*>(data)).height; };
    info.video_get_color_space = [](void* data, size_t count, const gs_color_space* preferred) {
        auto* target = obs_filter_get_target(static_cast<Filter*>(data)->source);
        return target ? obs_source_get_color_space(target, count, preferred) : GS_CS_SRGB;
    };
    info.video_render = [](void* data, gs_effect_t*) {
        auto& filter = *static_cast<Filter*>(data);
        if (nr::split::capturing_original(filter.source))
            return;
        if (const auto plan = nr::split::plan(filter.source)) {
            if (filter.splitCanvas.render(plan, dimensions(filter), [](void* arg) {
                    render(*static_cast<Filter*>(arg));
                }, data))
                return;
        }
        render(filter);
    };
    obs_register_source(&info);
}
