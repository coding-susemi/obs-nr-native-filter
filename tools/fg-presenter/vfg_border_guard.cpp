// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - 6-pass D3D12 border guard pipeline (History/FastLuma/FastFlow/EdgeVel/Splat/Resolve) pinned to a single translation unit by task scope.
#include "vfg_border_guard.h"
#include "BorderGuardHistory_shader.h"
#include "BorderGuardEdgeVel_shader.h"
#include "BorderGuardSplat_shader.h"
#include "BorderGuardResolve_shader.h"
#include "BorderGuardFastLuma_shader.h"
#include "BorderGuardFastFlow_shader.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace nr::fg::vfg {
namespace {
constexpr uint32_t history_stride = 3;
constexpr uint32_t fast_luma_stride = 2;
constexpr uint32_t fast_flow_stride = 5;
constexpr uint32_t edge_vel_stride = 2;
constexpr uint32_t splat_stride = 5;
constexpr uint32_t resolve_stride = 7;
constexpr uint64_t sample_stride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
constexpr auto read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto write_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto common_state = D3D12_RESOURCE_STATE_COMMON;

enum InternalSlot : size_t {
    kFastLuma0 = 0, kFastLuma1 = 1, kCoarseLuma0 = 2, kCoarseLuma1 = 3,
    kCoarseFwd = 4, kCoarseBwd = 5, kBorderFlowRaw = 6, kBorderFlow0 = 7,
    kBorderFlow1 = 8, kEdgeVelRaw = 9, kEdgeVel = 10, kSplat = 11, kDiagCounters = 12
};

struct PassSpec {
    const unsigned char* code;
    size_t size;
    UINT tables;
    UINT srvs;
    UINT uavs;
    UINT constants;
};

struct BandRect { uint32_t ox, oy, w, h, id; };

float bits(uint32_t v) noexcept { return std::bit_cast<float>(v); }

bool is_upload_heap(ID3D12Resource* res) noexcept
{
    D3D12_HEAP_PROPERTIES hp{};
    return res && SUCCEEDED(res->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD;
}

bool supports_typed_uav_load(ID3D12Device* device, DXGI_FORMAT format) noexcept
{
    if (!device || format == DXGI_FORMAT_UNKNOWN) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) ||
        !opts.TypedUAVLoadAdditionalFormats) {
        return false;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fmt{format};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fmt, sizeof(fmt))) &&
        (fmt.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) &&
        (fmt.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
}

D3D12_RESOURCE_BARRIER make_barrier(ID3D12Resource* res, D3D12_RESOURCE_STATES from,
    D3D12_RESOURCE_STATES to) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}

D3D12_RESOURCE_BARRIER make_uav_barrier(ID3D12Resource* res) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    return b;
}

Microsoft::WRL::ComPtr<ID3D12Resource> make_texture(ID3D12Device* device, uint32_t w, uint32_t h,
    DXGI_FORMAT fmt)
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
    Microsoft::WRL::ComPtr<ID3D12Resource> out;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, common_state, nullptr,
            IID_PPV_ARGS(&out)))) {
        return nullptr;
    }
    return out;
}

Microsoft::WRL::ComPtr<ID3D12Resource> make_buffer(ID3D12Device* device, uint64_t bytes,
    D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initial)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heapType;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> out;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, initial, nullptr,
            IID_PPV_ARGS(&out)))) {
        return nullptr;
    }
    return out;
}

template <typename PassT>
bool build_pass(ID3D12Device* device, const PassSpec& spec, PassT& pass)
{
    D3D12_DESCRIPTOR_RANGE1 srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, spec.srvs, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    D3D12_DESCRIPTOR_RANGE1 uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, spec.uavs, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    D3D12_ROOT_PARAMETER1 rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, spec.constants};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &srvRange};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable = {1, &uavRange};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 3;
    rd.Desc_1_1.pParameters = rp;
    Microsoft::WRL::ComPtr<ID3DBlob> sig;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &sig, nullptr)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
            IID_PPV_ARGS(&pass.root)))) {
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = pass.root.Get();
    pd.CS = {spec.code, spec.size};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pass.pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        spec.tables * (spec.srvs + spec.uavs), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&pass.heap)))) return false;
    pass.stride = device->GetDescriptorHandleIncrementSize(hd.Type);
    pass.constants = spec.constants;
    return true;
}

D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(ID3D12DescriptorHeap* heap, UINT stride, UINT slot) noexcept
{
    return {heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64{slot} * stride};
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(ID3D12DescriptorHeap* heap, UINT stride, UINT slot) noexcept
{
    return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{slot} * stride};
}

template <typename PassT>
void bind_tables(ID3D12GraphicsCommandList* cmd, const PassT& pass, UINT srvSlot, UINT uavSlot)
{
    ID3D12DescriptorHeap* heaps[]{pass.heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(pass.root.Get());
    cmd->SetPipelineState(pass.pso.Get());
    cmd->SetComputeRootDescriptorTable(1, gpu_slot(pass.heap.Get(), pass.stride, srvSlot));
    cmd->SetComputeRootDescriptorTable(2, gpu_slot(pass.heap.Get(), pass.stride, uavSlot));
}

template <typename PassT>
void bind_full(ID3D12GraphicsCommandList* cmd, const PassT& pass, const float* constants,
    UINT srvSlot, UINT uavSlot)
{
    bind_tables(cmd, pass, srvSlot, uavSlot);
    cmd->SetComputeRoot32BitConstants(0, pass.constants, constants, 0);
}
} // namespace

VfgBorderGuard::~VfgBorderGuard()
{
    clear_state();
}

uint32_t VfgBorderGuard::compute_band_width(uint32_t width) noexcept
{
    if (width < 4u) return 0u;
    const uint32_t b = static_cast<uint32_t>(std::ceil(0.08 * static_cast<double>(width)));
    return std::min({b, 256u, width / 2u});
}

uint32_t VfgBorderGuard::compute_band_height(uint32_t height) noexcept
{
    if (height < 4u) return 0u;
    const uint32_t b = static_cast<uint32_t>(std::ceil(0.08 * static_cast<double>(height)));
    return std::min({b, 160u, height / 2u});
}

uint64_t VfgBorderGuard::estimated_vram_bytes(const Config& config) noexcept
{
    if (!supports_backend(config.backend) || !config.width || !config.height) return 0;
    const uint64_t fw = config.confWidth ? uint64_t{config.confWidth} : uint64_t{config.width};
    const uint64_t fh = config.confHeight ? uint64_t{config.confHeight} : uint64_t{config.height};
    const uint64_t maxD = std::max(config.width, config.height);
    return fw * fh * 16u + uint64_t{config.width} * config.height * 4u + maxD * 64u;
}

void VfgBorderGuard::clear_state() noexcept
{
    if (diagnostics_ && diagnosticsMapped_) {
        const D3D12_RANGE noWrites{0, 0};
        diagnostics_->Unmap(0, &noWrites);
        diagnosticsMapped_ = nullptr;
    }
    active_ = viewsBound_ = ownFastFlow_ = sampleRecorded_ = false;
    width_ = height_ = histW_ = histH_ = coarseW_ = coarseH_ = 0;
    flowW_ = flowH_ = confW_ = confH_ = bandW_ = bandH_ = maxDim_ = generatedCount_ = 0;
    baseFlow_ = confTex_ = nullptr;
    real_ = {};
    flowValid_ = {};
    lumaValid_ = {};
    fastLuma_ = {};
    coarseLuma_ = {};
    coarseFwd_.Reset();
    coarseBwd_.Reset();
    borderFlowRaw_.Reset();
    borderFlow_ = {};
    edgeVelRaw_.Reset();
    edgeVel_.Reset();
    splat_.Reset();
    diagCounters_.Reset();
    diagnostics_.Reset();
    zeroFlag_.Reset();
    cpuClearHeap_.Reset();
    cpuClearStride_ = 0;
    internalStates_.fill(common_state);
    historyPass_ = {};
    fastLumaPass_ = {};
    fastFlowPass_ = {};
    edgeVelPass_ = {};
    splatPass_ = {};
    resolvePass_ = {};
    samples_ = {};
    sampleRead_ = sampleWrite_ = sampleCount_ = 0;
}

void VfgBorderGuard::transition_internal(ID3D12GraphicsCommandList* cmd, size_t idx,
    ID3D12Resource* res, D3D12_RESOURCE_STATES target)
{
    const auto cur = internalStates_[idx];
    if (cur == target) {
        if (target == write_state) {
            const auto b = make_uav_barrier(res);
            cmd->ResourceBarrier(1, &b);
        }
        return;
    }
    const auto b = make_barrier(res, cur, target);
    cmd->ResourceBarrier(1, &b);
    internalStates_[idx] = target;
}

bool VfgBorderGuard::initialize(ID3D12Device* device, const Config& config)
{
    clear_state();
    if (!supports_backend(config.backend)) return false;
    if (!device || !config.width || !config.height || !config.generatedCount ||
        !supports_typed_uav_load(device, config.format)) {
        return false;
    }
    bandW_ = compute_band_width(config.width);
    bandH_ = compute_band_height(config.height);
    if (!bandW_ || !bandH_) { clear_state(); return false; }

    backend_ = config.backend;
    outputMode_ = config.outputMode;
    width_ = config.width;
    height_ = config.height;
    confW_ = std::max(1u, config.confWidth);
    confH_ = std::max(1u, config.confHeight);
    maxDim_ = std::max(width_, height_);
    generatedCount_ = config.generatedCount;
    ownFastFlow_ = config.useOwnFastFlow;

    if (ownFastFlow_) {
        const double scale = std::min({0.5, 640.0 / double(width_), 360.0 / double(height_)});
        histW_ = std::max(64u, static_cast<uint32_t>(double(width_) * scale + 0.5) & ~3u);
        histH_ = std::max(64u, static_cast<uint32_t>(double(height_) * scale + 0.5) & ~3u);
        coarseW_ = std::max(16u, histW_ / 4u);
        coarseH_ = std::max(16u, histH_ / 4u);
        for (unsigned i = 0; i < 2; ++i) {
            fastLuma_[i] = make_texture(device, histW_, histH_, DXGI_FORMAT_R8G8B8A8_UNORM);
            coarseLuma_[i] = make_texture(device, coarseW_, coarseH_, DXGI_FORMAT_R8G8B8A8_UNORM);
            if (!fastLuma_[i] || !coarseLuma_[i]) { clear_state(); return false; }
        }
        coarseFwd_ = make_texture(device, coarseW_, coarseH_, DXGI_FORMAT_R16G16B16A16_FLOAT);
        coarseBwd_ = make_texture(device, coarseW_, coarseH_, DXGI_FORMAT_R16G16B16A16_FLOAT);
        borderFlowRaw_ = make_texture(device, histW_, histH_, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!coarseFwd_ || !coarseBwd_ || !borderFlowRaw_) { clear_state(); return false; }
    } else {
        histW_ = confW_;
        histH_ = confH_;
    }

    for (auto& bf : borderFlow_) {
        bf = make_texture(device, histW_, histH_, DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!bf) { clear_state(); return false; }
    }
    edgeVelRaw_ = make_texture(device, maxDim_, 4, DXGI_FORMAT_R16G16B16A16_FLOAT);
    edgeVel_ = make_texture(device, maxDim_, 4, DXGI_FORMAT_R16G16B16A16_FLOAT);
    splat_ = make_texture(device, width_, height_, DXGI_FORMAT_R32_UINT);
    diagCounters_ = make_texture(device, counter_count, 1, DXGI_FORMAT_R32_UINT);
    zeroFlag_ = make_buffer(device, 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!edgeVelRaw_ || !edgeVel_ || !splat_ || !diagCounters_ || !zeroFlag_) { clear_state(); return false; }
    {
        void* mapped{};
        const D3D12_RANGE noRead{0, 0};
        if (FAILED(zeroFlag_->Map(0, &noRead, &mapped))) { clear_state(); return false; }
        std::memset(mapped, 0, 16);
        zeroFlag_->Unmap(0, nullptr);
    }
    diagnostics_ = make_buffer(device, sample_stride * diagnostic_slots,
        D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    if (diagnostics_) {
        void* mapped{};
        const D3D12_RANGE full{0, static_cast<size_t>(sample_stride * diagnostic_slots)};
        if (SUCCEEDED(diagnostics_->Map(0, &full, &mapped))) {
            diagnosticsMapped_ = static_cast<const uint8_t*>(mapped);
        }
    }
    const D3D12_DESCRIPTOR_HEAP_DESC clearDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&clearDesc, IID_PPV_ARGS(&cpuClearHeap_)))) {
        clear_state();
        return false;
    }
    cpuClearStride_ = device->GetDescriptorHandleIncrementSize(clearDesc.Type);

    const bool flowOk = ownFastFlow_
        ? (build_pass(device, {BorderGuardFastLuma_shader, sizeof(BorderGuardFastLuma_shader), 4, 1, 1, 8}, fastLumaPass_) &&
           build_pass(device, {BorderGuardFastFlow_shader, sizeof(BorderGuardFastFlow_shader), 8, 4, 1, 12}, fastFlowPass_))
        : build_pass(device, {BorderGuardHistory_shader, sizeof(BorderGuardHistory_shader), 2, 2, 1, 8}, historyPass_);
    if (!flowOk ||
        !build_pass(device, {BorderGuardEdgeVel_shader, sizeof(BorderGuardEdgeVel_shader), 3, 1, 1, 8}, edgeVelPass_) ||
        !build_pass(device, {BorderGuardSplat_shader, sizeof(BorderGuardSplat_shader), 2, 4, 1, 16}, splatPass_) ||
        !build_pass(device, {BorderGuardResolve_shader, sizeof(BorderGuardResolve_shader),
            2u * generatedCount_, 5, 2, 16}, resolvePass_)) {
        clear_state();
        return false;
    }
    active_ = true;
    return true;
}

bool VfgBorderGuard::bind_resources(ID3D12Device* device, const Resources& res)
{
    viewsBound_ = false;
    flowValid_ = {};
    lumaValid_ = {};
    if (!active_ || !device || !res.real[0] || !res.real[1] ||
        res.generated.size() < generatedCount_ ||
        (!ownFastFlow_ && !res.baseFlow) ||
        (res.disableFlagOffsets[0] & 3u) != 0 || (res.disableFlagOffsets[1] & 3u) != 0) {
        return false;
    }
    for (uint32_t i = 0; i < generatedCount_; ++i) {
        if (!res.generated[i]) return false;
    }
    ComPtr<ID3D12DescriptorHeap> cpuStage;
    const D3D12_DESCRIPTOR_HEAP_DESC stageDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&stageDesc, IID_PPV_ARGS(&cpuStage)))) return false;
    const auto stageCpu = cpuStage->GetCPUDescriptorHandleForHeapStart();

    const auto write_srv = [&](const Pass& pass, UINT slot, ID3D12Resource* tex,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = nullptr) {
        device->CreateShaderResourceView(tex, desc, stageCpu);
        device->CopyDescriptorsSimple(1, cpu_slot(pass.heap.Get(), pass.stride, slot), stageCpu,
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    };
    const auto write_flag_srv = [&](const Pass& pass, UINT slot, ID3D12Resource* buf, uint64_t byteOffset) {
        D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_R32_TYPELESS;
        vd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        vd.Buffer.FirstElement = buf ? (byteOffset / 4u) : 0u;
        vd.Buffer.NumElements = 1;
        vd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        write_srv(pass, slot, buf ? buf : zeroFlag_.Get(), &vd);
    };
    const auto write_uav_at = [&](ID3D12Resource* tex, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = tex->GetDesc().Format;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(tex, nullptr, &ud, dst);
    };
    const auto write_uav = [&](const Pass& pass, UINT slot, ID3D12Resource* tex) {
        write_uav_at(tex, cpu_slot(pass.heap.Get(), pass.stride, slot));
    };

    baseFlow_ = res.baseFlow;
    confTex_ = res.confidence;
    if (baseFlow_) {
        const auto fd = baseFlow_->GetDesc();
        flowW_ = std::max(1u, static_cast<uint32_t>(fd.Width));
        flowH_ = std::max(1u, fd.Height);
    } else {
        flowW_ = histW_;
        flowH_ = histH_;
    }
    if (confTex_) {
        const auto cd = confTex_->GetDesc();
        confW_ = std::max(1u, static_cast<uint32_t>(cd.Width));
        confH_ = std::max(1u, cd.Height);
    }
    real_ = res.real;

    auto clearCpu = cpuClearHeap_->GetCPUDescriptorHandleForHeapStart();
    write_uav_at(splat_.Get(), clearCpu);
    clearCpu.ptr += cpuClearStride_;
    write_uav_at(diagCounters_.Get(), clearCpu);

    if (ownFastFlow_) {
        for (uint32_t p = 0; p < 2; ++p) {
            const UINT l0 = p * fast_luma_stride;
            write_srv(fastLumaPass_, l0 + 0, real_[p]);
            write_uav(fastLumaPass_, l0 + 1, fastLuma_[p].Get());
            const UINT l1 = (2u + p) * fast_luma_stride;
            write_srv(fastLumaPass_, l1 + 0, fastLuma_[p].Get());
            write_uav(fastLumaPass_, l1 + 1, coarseLuma_[p].Get());

            const UINT f0 = (0u + p) * fast_flow_stride;
            write_srv(fastFlowPass_, f0 + 0, coarseLuma_[p].Get());
            write_srv(fastFlowPass_, f0 + 1, coarseLuma_[1u - p].Get());
            write_srv(fastFlowPass_, f0 + 2, borderFlow_[1u - p].Get());
            write_srv(fastFlowPass_, f0 + 3, borderFlow_[1u - p].Get());
            write_uav(fastFlowPass_, f0 + 4, coarseFwd_.Get());

            const UINT f1 = (2u + p) * fast_flow_stride;
            write_srv(fastFlowPass_, f1 + 0, coarseLuma_[1u - p].Get());
            write_srv(fastFlowPass_, f1 + 1, coarseLuma_[p].Get());
            write_srv(fastFlowPass_, f1 + 2, borderFlow_[1u - p].Get());
            write_srv(fastFlowPass_, f1 + 3, borderFlow_[1u - p].Get());
            write_uav(fastFlowPass_, f1 + 4, coarseBwd_.Get());

            const UINT f2 = (4u + p) * fast_flow_stride;
            write_srv(fastFlowPass_, f2 + 0, fastLuma_[p].Get());
            write_srv(fastFlowPass_, f2 + 1, fastLuma_[1u - p].Get());
            write_srv(fastFlowPass_, f2 + 2, coarseFwd_.Get());
            write_srv(fastFlowPass_, f2 + 3, coarseBwd_.Get());
            write_uav(fastFlowPass_, f2 + 4, borderFlowRaw_.Get());

            const UINT f3 = (6u + p) * fast_flow_stride;
            write_srv(fastFlowPass_, f3 + 0, fastLuma_[p].Get());
            write_srv(fastFlowPass_, f3 + 1, fastLuma_[1u - p].Get());
            write_srv(fastFlowPass_, f3 + 2, borderFlowRaw_.Get());
            write_srv(fastFlowPass_, f3 + 3, coarseBwd_.Get());
            write_uav(fastFlowPass_, f3 + 4, borderFlow_[p].Get());
        }
    } else {
        for (uint32_t p = 0; p < 2; ++p) {
            const UINT base = p * history_stride;
            write_srv(historyPass_, base + 0, baseFlow_);
            // Keep t1 bound even when the NR ring has no confidence plane.
            write_srv(historyPass_, base + 1, confTex_ ? confTex_ : baseFlow_);
            write_uav(historyPass_, base + 2, borderFlow_[p].Get());
        }
    }

    for (uint32_t p = 0; p < 2; ++p) {
        const UINT eBase = p * edge_vel_stride;
        write_srv(edgeVelPass_, eBase + 0, borderFlow_[p].Get());
        write_uav(edgeVelPass_, eBase + 1, edgeVelRaw_.Get());

        const UINT sBase = p * splat_stride;
        write_srv(splatPass_, sBase + 0, borderFlow_[p].Get());
        write_srv(splatPass_, sBase + 1, borderFlow_[1u - p].Get());
        write_srv(splatPass_, sBase + 2, edgeVel_.Get());
        write_flag_srv(splatPass_, sBase + 3, res.disableFlags[p], res.disableFlagOffsets[p]);
        write_uav(splatPass_, sBase + 4, splat_.Get());
    }
    write_srv(edgeVelPass_, 2u * edge_vel_stride + 0, edgeVelRaw_.Get());
    write_uav(edgeVelPass_, 2u * edge_vel_stride + 1, edgeVel_.Get());

    for (uint32_t p = 0; p < 2; ++p) {
        for (uint32_t slot = 0; slot < generatedCount_; ++slot) {
            const UINT rBase = (p * generatedCount_ + slot) * resolve_stride;
            write_srv(resolvePass_, rBase + 0, real_[1u - p]);
            write_srv(resolvePass_, rBase + 1, real_[p]);
            write_srv(resolvePass_, rBase + 2, borderFlow_[p].Get());
            write_srv(resolvePass_, rBase + 3, splat_.Get());
            write_flag_srv(resolvePass_, rBase + 4, res.disableFlags[p], res.disableFlagOffsets[p]);
            write_uav(resolvePass_, rBase + 5, res.generated[slot]);
            write_uav(resolvePass_, rBase + 6, diagCounters_.Get());
        }
    }
    viewsBound_ = true;
    return true;
}

void VfgBorderGuard::dispatch_edge_vel(ID3D12GraphicsCommandList* cmd, uint32_t parity)
{
    transition_internal(cmd, kEdgeVelRaw, edgeVelRaw_.Get(), write_state);
    const float ec0[8]{bits(width_), bits(height_), bits(bandW_), bits(bandH_),
        bits(maxDim_), bits(0u), bits(histW_), bits(histH_)};
    const UINT eBase = parity * edge_vel_stride;
    bind_full(cmd, edgeVelPass_, ec0, eBase, eBase + 1);
    cmd->Dispatch((maxDim_ + 63u) / 64u, 4, 1);

    transition_internal(cmd, kEdgeVelRaw, edgeVelRaw_.Get(), read_state);
    transition_internal(cmd, kEdgeVel, edgeVel_.Get(), write_state);
    const float ec1[8]{bits(width_), bits(height_), bits(bandW_), bits(bandH_),
        bits(maxDim_), bits(1u), bits(histW_), bits(histH_)};
    bind_full(cmd, edgeVelPass_, ec1, 2u * edge_vel_stride, 2u * edge_vel_stride + 1);
    cmd->Dispatch((maxDim_ + 63u) / 64u, 4, 1);
    transition_internal(cmd, kEdgeVel, edgeVel_.Get(), read_state);
}

void VfgBorderGuard::record_flow(ID3D12GraphicsCommandList* cmd, const FlowInput& input)
{
    if (!active_ || !viewsBound_ || !cmd || ownFastFlow_) return;
    const uint32_t p = input.parity & 1u;
    if (input.reset) flowValid_ = {};
    if (decide_flow(backend_, input.importedFlow, baseFlow_ != nullptr) != FlowDecision::UseSharedFlow) {
        flowValid_ = {};
        return;
    }
    if (!input.haveFlow || input.reset || !baseFlow_ ||
        (!confTex_ && input.importedFlow.motion != baseFlow_)) {
        flowValid_[p] = false;
        return;
    }
    const bool distinct = confTex_ && baseFlow_ != confTex_;
    const auto bFlow = make_barrier(baseFlow_, common_state, read_state);
    cmd->ResourceBarrier(1, &bFlow);
    if (distinct) {
        const auto bConf = make_barrier(confTex_, common_state, read_state);
        cmd->ResourceBarrier(1, &bConf);
    }
    transition_internal(cmd, kBorderFlow0 + p, borderFlow_[p].Get(), write_state);

    const float hc[8]{bits(histW_), bits(histH_), bits(flowW_), bits(flowH_),
        bits(confTex_ ? confW_ : 0u), bits(confH_), bits(width_), bits(height_)};
    const UINT hBase = p * history_stride;
    bind_full(cmd, historyPass_, hc, hBase, hBase + 2);
    cmd->Dispatch((histW_ + 15u) / 16u, (histH_ + 15u) / 16u, 1);

    transition_internal(cmd, kBorderFlow0 + p, borderFlow_[p].Get(), read_state);
    const auto rFlow = make_barrier(baseFlow_, read_state, common_state);
    cmd->ResourceBarrier(1, &rFlow);
    if (distinct) {
        const auto rConf = make_barrier(confTex_, read_state, common_state);
        cmd->ResourceBarrier(1, &rConf);
    }
    dispatch_edge_vel(cmd, p);
    flowValid_[p] = true;
}

void VfgBorderGuard::record_fast_flow(ID3D12GraphicsCommandList* cmd, const FlowInput& input)
{
    if (!active_ || !viewsBound_ || !cmd || !ownFastFlow_) return;
    const uint32_t p = input.parity & 1u;
    if (input.reset) {
        reset_history();
    }
    // Never launch FastFlow when NR owns optical flow (shared or unavailable);
    // invalidate both luma and flow history so stale frames are never reused on resume.
    if (decide_flow(backend_, input.importedFlow, false) != FlowDecision::UseFastFlow) {
        reset_history();
        return;
    }
    const auto bReal = make_barrier(real_[p], common_state, read_state);
    cmd->ResourceBarrier(1, &bReal);
    transition_internal(cmd, kFastLuma0 + p, fastLuma_[p].Get(), write_state);
    const float lc0[8]{bits(width_), bits(height_), bits(histW_), bits(histH_),
        bits(static_cast<uint32_t>(outputMode_)), bits(0u), bits(0u), bits(0u)};
    bind_full(cmd, fastLumaPass_, lc0, p * fast_luma_stride, p * fast_luma_stride + 1);
    cmd->Dispatch((histW_ + 15u) / 16u, (histH_ + 15u) / 16u, 1);

    const auto rReal = make_barrier(real_[p], read_state, common_state);
    cmd->ResourceBarrier(1, &rReal);
    transition_internal(cmd, kFastLuma0 + p, fastLuma_[p].Get(), read_state);
    transition_internal(cmd, kCoarseLuma0 + p, coarseLuma_[p].Get(), write_state);
    const float lc1[8]{bits(histW_), bits(histH_), bits(coarseW_), bits(coarseH_),
        bits(static_cast<uint32_t>(outputMode_)), bits(1u), bits(0u), bits(0u)};
    bind_full(cmd, fastLumaPass_, lc1, (2u + p) * fast_luma_stride, (2u + p) * fast_luma_stride + 1);
    cmd->Dispatch((coarseW_ + 15u) / 16u, (coarseH_ + 15u) / 16u, 1);
    transition_internal(cmd, kCoarseLuma0 + p, coarseLuma_[p].Get(), read_state);

    const bool havePrev = !input.reset && lumaValid_[1u - p];
    lumaValid_[p] = true;
    if (!havePrev) {
        flowValid_[p] = false;
        return;
    }

    transition_internal(cmd, kFastLuma0 + (1u - p), fastLuma_[1u - p].Get(), read_state);
    transition_internal(cmd, kCoarseLuma0 + (1u - p), coarseLuma_[1u - p].Get(), read_state);
    transition_internal(cmd, kBorderFlow0 + (1u - p), borderFlow_[1u - p].Get(), read_state);
    transition_internal(cmd, kCoarseFwd, coarseFwd_.Get(), write_state);
    transition_internal(cmd, kCoarseBwd, coarseBwd_.Get(), write_state);

    const float fc0[12]{bits(width_), bits(height_), bits(coarseW_), bits(coarseH_),
        bits(bandW_), bits(bandH_), bits(0u), bits(coarseW_), bits(coarseH_), 0.0f, 0.0f, 0.0f};
    bind_full(cmd, fastFlowPass_, fc0, (0u + p) * fast_flow_stride, (0u + p) * fast_flow_stride + 4);
    cmd->Dispatch((coarseW_ + 15u) / 16u, (coarseH_ + 15u) / 16u, 1);

    const float fc1[12]{bits(width_), bits(height_), bits(coarseW_), bits(coarseH_),
        bits(bandW_), bits(bandH_), bits(1u), bits(coarseW_), bits(coarseH_), 0.0f, 0.0f, 0.0f};
    bind_full(cmd, fastFlowPass_, fc1, (2u + p) * fast_flow_stride, (2u + p) * fast_flow_stride + 4);
    cmd->Dispatch((coarseW_ + 15u) / 16u, (coarseH_ + 15u) / 16u, 1);

    transition_internal(cmd, kCoarseFwd, coarseFwd_.Get(), read_state);
    transition_internal(cmd, kCoarseBwd, coarseBwd_.Get(), read_state);
    transition_internal(cmd, kBorderFlowRaw, borderFlowRaw_.Get(), write_state);
    const float fc2[12]{bits(width_), bits(height_), bits(histW_), bits(histH_),
        bits(bandW_), bits(bandH_), bits(2u), bits(coarseW_), bits(coarseH_), 0.0f, 0.0f, 0.0f};
    bind_full(cmd, fastFlowPass_, fc2, (4u + p) * fast_flow_stride, (4u + p) * fast_flow_stride + 4);
    cmd->Dispatch((histW_ + 15u) / 16u, (histH_ + 15u) / 16u, 1);

    transition_internal(cmd, kBorderFlowRaw, borderFlowRaw_.Get(), read_state);
    transition_internal(cmd, kBorderFlow0 + p, borderFlow_[p].Get(), write_state);
    const float fc3[12]{bits(width_), bits(height_), bits(histW_), bits(histH_),
        bits(bandW_), bits(bandH_), bits(3u), bits(coarseW_), bits(coarseH_), 0.0f, 0.0f, 0.0f};
    bind_full(cmd, fastFlowPass_, fc3, (6u + p) * fast_flow_stride, (6u + p) * fast_flow_stride + 4);
    cmd->Dispatch((histW_ + 15u) / 16u, (histH_ + 15u) / 16u, 1);

    transition_internal(cmd, kBorderFlow0 + p, borderFlow_[p].Get(), read_state);
    dispatch_edge_vel(cmd, p);
    flowValid_[p] = true;
}

void VfgBorderGuard::compose(ID3D12GraphicsCommandList* cmd, const ComposeRequest& req)
{
    if (!active_ || !viewsBound_ || !cmd || req.slot >= generatedCount_ || !req.generated) return;
    const uint32_t p = req.parity & 1u;
    (void)collect(req.fence);
    sampleRecorded_ = false;
    if (!flowValid_[p]) return;

    const bool prevValid = flowValid_[1u - p];
    const bool barrierPred = req.predicationBuffer && !is_upload_heap(req.predicationBuffer);
    const bool barrierDis = req.disableFlag && !is_upload_heap(req.disableFlag);
    const bool sameFlag = barrierPred && barrierDis && req.predicationBuffer == req.disableFlag;

    transition_internal(cmd, kBorderFlow0 + p, borderFlow_[p].Get(), read_state);
    transition_internal(cmd, kBorderFlow0 + (1u - p), borderFlow_[1u - p].Get(), read_state);
    transition_internal(cmd, kEdgeVel, edgeVel_.Get(), read_state);
    transition_internal(cmd, kSplat, splat_.Get(), write_state);
    transition_internal(cmd, kDiagCounters, diagCounters_.Get(), write_state);
    if (sameFlag) {
        const auto b = make_barrier(req.predicationBuffer, common_state,
            D3D12_RESOURCE_STATE_PREDICATION | read_state);
        cmd->ResourceBarrier(1, &b);
    } else {
        if (barrierPred) {
            const auto b = make_barrier(req.predicationBuffer, common_state, D3D12_RESOURCE_STATE_PREDICATION);
            cmd->ResourceBarrier(1, &b);
        }
        if (barrierDis) {
            const auto b = make_barrier(req.disableFlag, common_state, read_state);
            cmd->ResourceBarrier(1, &b);
        }
    }

    const UINT clearZero[4]{0, 0, 0, 0};
    const D3D12_RECT clearRects[4]{
        {0, 0, static_cast<LONG>(bandW_), static_cast<LONG>(height_)},
        {static_cast<LONG>(width_ - bandW_), 0, static_cast<LONG>(width_), static_cast<LONG>(height_)},
        {0, 0, static_cast<LONG>(width_), static_cast<LONG>(bandH_)},
        {0, static_cast<LONG>(height_ - bandH_), static_cast<LONG>(width_), static_cast<LONG>(height_)},
    };
    {
        ID3D12DescriptorHeap* heaps[]{splatPass_.heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->ClearUnorderedAccessViewUint(gpu_slot(splatPass_.heap.Get(), splatPass_.stride, 4),
            cpuClearHeap_->GetCPUDescriptorHandleForHeapStart(), splat_.Get(), clearZero, 4, clearRects);
    }
    {
        ID3D12DescriptorHeap* heaps[]{resolvePass_.heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        auto cpuDiag = cpuClearHeap_->GetCPUDescriptorHandleForHeapStart();
        cpuDiag.ptr += cpuClearStride_;
        cmd->ClearUnorderedAccessViewUint(gpu_slot(resolvePass_.heap.Get(), resolvePass_.stride, 6),
            cpuDiag, diagCounters_.Get(), clearZero, 0, nullptr);
    }
    const D3D12_RESOURCE_BARRIER uavSync[2]{make_uav_barrier(splat_.Get()), make_uav_barrier(diagCounters_.Get())};
    cmd->ResourceBarrier(2, uavSync);

    if (req.predicationBuffer) {
        cmd->SetPredication(req.predicationBuffer, req.predicationOffset, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    }
    const float t = std::isfinite(req.interpT) ? std::clamp(req.interpT, 0.0f, 1.0f) : 0.5f;
    const uint32_t sFlags = (prevValid ? 1u : 0u) | (req.disableFlag ? 2u : 0u);
    const UINT sBase = p * splat_stride;
    const uint32_t splatW = std::min({width_ / 2u, 255u, bandW_ * 2u});
    const uint32_t splatH = std::min({height_ / 2u, 255u, bandH_ * 2u});
    const BandRect splatBands[4]{
        {0u, 0u, splatW, height_, 0u},
        {width_ - splatW, 0u, splatW, height_, 1u},
        {0u, 0u, width_, splatH, 2u},
        {0u, height_ - splatH, width_, splatH, 3u},
    };
    bind_tables(cmd, splatPass_, sBase, sBase + 4);
    for (const auto& b : splatBands) {
        if (!b.w || !b.h) continue;
        const float sc[16]{bits(width_), bits(height_), bits(b.ox), bits(b.oy),
            bits(b.w), bits(b.h), bits(b.id), bits(bandW_), bits(bandH_),
            bits(sFlags), t, bits(histW_), bits(histH_), 0.0f, 0.0f, 0.0f};
        cmd->SetComputeRoot32BitConstants(0, 16, sc, 0);
        cmd->Dispatch((b.w + 15u) / 16u, (b.h + 15u) / 16u, 1);
    }

    transition_internal(cmd, kSplat, splat_.Get(), read_state);
    const bool distinctReals = real_[0] != real_[1];
    const auto bGen = make_barrier(req.generated, common_state, write_state);
    const auto bR0 = make_barrier(real_[0], common_state, read_state);
    cmd->ResourceBarrier(1, &bGen);
    cmd->ResourceBarrier(1, &bR0);
    if (distinctReals) {
        const auto bR1 = make_barrier(real_[1], common_state, read_state);
        cmd->ResourceBarrier(1, &bR1);
    }

    const uint32_t midW = (width_ > 2u * bandW_) ? (width_ - 2u * bandW_) : 0u;
    const BandRect resolveBands[4]{
        {0u, 0u, bandW_, height_, 0u},
        {width_ - bandW_, 0u, bandW_, height_, 1u},
        {bandW_, 0u, midW, bandH_, 2u},
        {bandW_, height_ - bandH_, midW, bandH_, 3u},
    };
    const uint32_t rFlags = req.disableFlag ? 2u : 0u;
    const UINT rBase = (p * generatedCount_ + req.slot) * resolve_stride;
    bind_tables(cmd, resolvePass_, rBase, rBase + 5);
    for (const auto& b : resolveBands) {
        if (!b.w || !b.h) continue;
        const float rc[16]{bits(width_), bits(height_), bits(b.ox), bits(b.oy),
            bits(b.w), bits(b.h), bits(b.id), bits(bandW_), bits(bandH_),
            bits(static_cast<uint32_t>(outputMode_)), bits(rFlags), bits(histW_), bits(histH_),
            t, 0.0f, 0.0f};
        cmd->SetComputeRoot32BitConstants(0, 16, rc, 0);
        cmd->Dispatch((b.w + 15u) / 16u, (b.h + 15u) / 16u, 1);
    }

    if (req.predicationBuffer) {
        cmd->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    if (diagnostics_ && sampleCount_ < diagnostic_slots) {
        transition_internal(cmd, kDiagCounters, diagCounters_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION rbDst{};
        rbDst.pResource = diagnostics_.Get();
        rbDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        rbDst.PlacedFootprint.Offset = UINT64{sampleWrite_} * sample_stride;
        rbDst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, counter_count, 1, 1,
            D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        D3D12_TEXTURE_COPY_LOCATION diagSrc{};
        diagSrc.pResource = diagCounters_.Get();
        diagSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd->CopyTextureRegion(&rbDst, 0, 0, 0, &diagSrc, nullptr);
        sampleRecorded_ = true;
    }

    const auto rGen = make_barrier(req.generated, write_state, common_state);
    const auto rR0 = make_barrier(real_[0], read_state, common_state);
    cmd->ResourceBarrier(1, &rGen);
    cmd->ResourceBarrier(1, &rR0);
    if (distinctReals) {
        const auto rR1 = make_barrier(real_[1], read_state, common_state);
        cmd->ResourceBarrier(1, &rR1);
    }
    if (sameFlag) {
        const auto b = make_barrier(req.predicationBuffer,
            D3D12_RESOURCE_STATE_PREDICATION | read_state, common_state);
        cmd->ResourceBarrier(1, &b);
    } else {
        if (barrierPred) {
            const auto b = make_barrier(req.predicationBuffer, D3D12_RESOURCE_STATE_PREDICATION, common_state);
            cmd->ResourceBarrier(1, &b);
        }
        if (barrierDis) {
            const auto b = make_barrier(req.disableFlag, read_state, common_state);
            cmd->ResourceBarrier(1, &b);
        }
    }
}

void VfgBorderGuard::submitted(uint64_t fenceValue) noexcept
{
    if (!sampleRecorded_) return;
    samples_[sampleWrite_] = {fenceValue, true};
    sampleWrite_ = (sampleWrite_ + 1u) % diagnostic_slots;
    ++sampleCount_;
    sampleRecorded_ = false;
}

std::optional<VfgBorderGuard::Counters> VfgBorderGuard::collect(ID3D12Fence* fence) noexcept
{
    if (!diagnosticsMapped_ || !fence) return std::nullopt;
    const uint64_t completed = fence->GetCompletedValue();
    std::optional<Counters> latest;
    while (sampleCount_ && samples_[sampleRead_].fence <= completed) {
        Counters c{};
        std::memcpy(c.data(), diagnosticsMapped_ + size_t{sampleRead_} * sample_stride, sizeof(c));
        latest = c;
        sampleRead_ = (sampleRead_ + 1u) % diagnostic_slots;
        --sampleCount_;
    }
    return latest;
}

} // namespace nr::fg::vfg
