// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - 3-pass D3D12 anti-flicker pipeline (ReduceReal/UsmReduce/Conserve) pinned to a single translation unit by task scope.
#include "vfg_anti_flicker.h"
#include "FgAntiFlickerReduceReal_shader.h"
#include "FgAntiFlickerUsmReduce_shader.h"
#include "FgAntiFlickerConserve_shader.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace nr::fg::vfg {
namespace {
constexpr uint32_t reduce_stride = 3;   // 2 SRVs + 1 UAV
constexpr uint32_t usm_stride = 5;      // 3 SRVs + 2 UAVs
constexpr uint32_t conserve_stride = 6; // 5 SRVs + 1 UAV
constexpr auto read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto write_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto common_state = D3D12_RESOURCE_STATE_COMMON;

struct PassSpec {
    const unsigned char* code;
    size_t size;
    UINT slots;
    UINT srvs;
    UINT uavs;
    bool samplers;
};

float bits(uint32_t v) noexcept { return std::bit_cast<float>(v); }

uint64_t format_bytes(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8u;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16u;
    default: return 4u;
    }
}

bool is_upload_heap(ID3D12Resource* res) noexcept
{
    D3D12_HEAP_PROPERTIES hp{};
    return res && SUCCEEDED(res->GetHeapProperties(&hp, nullptr)) && hp.Type == D3D12_HEAP_TYPE_UPLOAD;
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

Microsoft::WRL::ComPtr<ID3D12Resource> make_zero_flag(ID3D12Device* device)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 16;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Microsoft::WRL::ComPtr<ID3D12Resource> out;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)))) {
        return nullptr;
    }
    void* mapped{};
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(out->Map(0, &noRead, &mapped))) return nullptr;
    std::memset(mapped, 0, 16);
    out->Unmap(0, nullptr);
    return out;
}

bool build_pass(ID3D12Device* device, const PassSpec& spec,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& root,
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& pso,
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>& heap, UINT& stride)
{
    D3D12_DESCRIPTOR_RANGE1 srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, spec.srvs, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    D3D12_DESCRIPTOR_RANGE1 uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, spec.uavs, 0, 0,
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
    D3D12_ROOT_PARAMETER1 rp[3]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 8};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &srvRange};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable = {1, &uavRange};
    D3D12_STATIC_SAMPLER_DESC samplers[2]{};
    for (UINT i = 0; i < 2; ++i) {
        samplers[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rd{};
    rd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rd.Desc_1_1.NumParameters = 3;
    rd.Desc_1_1.pParameters = rp;
    if (spec.samplers) {
        rd.Desc_1_1.NumStaticSamplers = 2;
        rd.Desc_1_1.pStaticSamplers = samplers;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> sig;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rd, &sig, nullptr)) ||
        FAILED(device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
            IID_PPV_ARGS(&root)))) {
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {spec.code, spec.size};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) return false;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, spec.slots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
    stride = device->GetDescriptorHandleIncrementSize(hd.Type);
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
} // namespace

uint64_t VfgAntiFlicker::estimated_vram_bytes(const Config& config) noexcept
{
    if (!supports_backend(config.backend) || !config.width || !config.height) return 0;
    const uint64_t gw = (uint64_t{config.width} + 15u) / 16u;
    const uint64_t gh = (uint64_t{config.height} + 15u) / 16u;
    return uint64_t{config.width} * config.height * format_bytes(config.format) + gw * gh * 10u;
}

void VfgAntiFlicker::clear_state() noexcept
{
    active_ = viewsBound_ = false;
    width_ = height_ = gridW_ = gridH_ = generatedCount_ = 0;
    format_ = DXGI_FORMAT_UNKNOWN;
    real_ = {};
    realValid_ = {};
    realLow_ = {};
    genLow_.Reset();
    scratch_.Reset();
    zeroFlag_.Reset();
    internalStates_.fill(common_state);
    reduceRealPass_ = {};
    usmReducePass_ = {};
    conservePass_ = {};
}

void VfgAntiFlicker::transition_internal(ID3D12GraphicsCommandList* cmd, size_t idx,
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

bool VfgAntiFlicker::initialize(ID3D12Device* device, const Config& config)
{
    clear_state();
    if (!supports_backend(config.backend)) return false;
    if (!device || !config.width || !config.height || !config.generatedCount ||
        config.format == DXGI_FORMAT_UNKNOWN ||
        !std::isfinite(config.usmStrength) || !std::isfinite(config.maxGain)) {
        return false;
    }
    width_ = config.width;
    height_ = config.height;
    gridW_ = (width_ + 15u) / 16u;
    gridH_ = (height_ + 15u) / 16u;
    format_ = config.format;
    outputMode_ = config.outputMode;
    generatedCount_ = config.generatedCount;
    usmStrength_ = std::clamp(config.usmStrength, 0.0f, 2.0f);
    maxGain_ = std::clamp(config.maxGain, 1.0f, max_allowed_gain);

    for (auto& low : realLow_) {
        low = make_texture(device, gridW_, gridH_, DXGI_FORMAT_R16G16_FLOAT);
        if (!low) { clear_state(); return false; }
    }
    genLow_ = make_texture(device, gridW_, gridH_, DXGI_FORMAT_R16_FLOAT);
    scratch_ = make_texture(device, width_, height_, format_);
    zeroFlag_ = make_zero_flag(device);
    if (!genLow_ || !scratch_ || !zeroFlag_) { clear_state(); return false; }

    const PassSpec rSpec{FgAntiFlickerReduceReal_shader, sizeof(FgAntiFlickerReduceReal_shader),
        2u * reduce_stride, 2, 1, false};
    const PassSpec uSpec{FgAntiFlickerUsmReduce_shader, sizeof(FgAntiFlickerUsmReduce_shader),
        2u * generatedCount_ * usm_stride, 3, 2, true};
    const PassSpec cSpec{FgAntiFlickerConserve_shader, sizeof(FgAntiFlickerConserve_shader),
        2u * generatedCount_ * conserve_stride, 5, 1, true};
    if (!build_pass(device, rSpec, reduceRealPass_.root, reduceRealPass_.pso,
            reduceRealPass_.heap, reduceRealPass_.stride) ||
        !build_pass(device, uSpec, usmReducePass_.root, usmReducePass_.pso,
            usmReducePass_.heap, usmReducePass_.stride) ||
        !build_pass(device, cSpec, conservePass_.root, conservePass_.pso,
            conservePass_.heap, conservePass_.stride)) {
        clear_state();
        return false;
    }
    active_ = true;
    return true;
}

bool VfgAntiFlicker::bind_resources(ID3D12Device* device, const Resources& res)
{
    viewsBound_ = false;
    realValid_ = {};
    if (!active_ || !device || !res.real[0] || !res.real[1] ||
        res.generated.size() < generatedCount_ ||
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
    const auto write_uav = [&](const Pass& pass, UINT slot, ID3D12Resource* tex) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = tex->GetDesc().Format;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(tex, nullptr, &ud, cpu_slot(pass.heap.Get(), pass.stride, slot));
    };

    real_ = res.real;
    for (uint32_t p = 0; p < 2; ++p) {
        const uint32_t base = p * reduce_stride;
        write_srv(reduceRealPass_, base + 0, real_[p]);
        write_srv(reduceRealPass_, base + 1, real_[1u - p]);
        write_uav(reduceRealPass_, base + 2, realLow_[p].Get());
    }
    for (uint32_t p = 0; p < 2; ++p) {
        for (uint32_t slot = 0; slot < generatedCount_; ++slot) {
            const uint32_t tableIdx = p * generatedCount_ + slot;
            const uint32_t uBase = tableIdx * usm_stride;
            write_srv(usmReducePass_, uBase + 0, res.generated[slot]);
            write_srv(usmReducePass_, uBase + 1, realLow_[p].Get());
            write_flag_srv(usmReducePass_, uBase + 2, res.disableFlags[p], res.disableFlagOffsets[p]);
            write_uav(usmReducePass_, uBase + 3, scratch_.Get());
            write_uav(usmReducePass_, uBase + 4, genLow_.Get());

            const uint32_t cBase = tableIdx * conserve_stride;
            write_srv(conservePass_, cBase + 0, scratch_.Get());
            write_srv(conservePass_, cBase + 1, realLow_[1u - p].Get());
            write_srv(conservePass_, cBase + 2, realLow_[p].Get());
            write_srv(conservePass_, cBase + 3, genLow_.Get());
            write_flag_srv(conservePass_, cBase + 4, res.disableFlags[p], res.disableFlagOffsets[p]);
            write_uav(conservePass_, cBase + 5, res.generated[slot]);
        }
    }
    viewsBound_ = true;
    return true;
}

void VfgAntiFlicker::record_real(ID3D12GraphicsCommandList* cmd, uint32_t parity, bool reset)
{
    if (!active_ || !viewsBound_ || !cmd) return;
    parity &= 1u;
    if (reset) realValid_ = {};
    const bool havePrev = !reset && realValid_[1u - parity] && real_[1u - parity] != nullptr;
    const bool distinctPrev = havePrev && real_[1u - parity] != real_[parity];

    const auto bCur = make_barrier(real_[parity], common_state, read_state);
    cmd->ResourceBarrier(1, &bCur);
    if (distinctPrev) {
        const auto bPrev = make_barrier(real_[1u - parity], common_state, read_state);
        cmd->ResourceBarrier(1, &bPrev);
    }
    transition_internal(cmd, parity, realLow_[parity].Get(), write_state);

    const float c[8]{bits(width_), bits(height_), bits(gridW_), bits(gridH_),
        bits(static_cast<uint32_t>(outputMode_)), bits(havePrev ? 0u : 1u), 0.0f, 0.0f};
    ID3D12DescriptorHeap* heaps[]{reduceRealPass_.heap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(reduceRealPass_.root.Get());
    cmd->SetPipelineState(reduceRealPass_.pso.Get());
    cmd->SetComputeRoot32BitConstants(0, 8, c, 0);
    const UINT base = parity * reduce_stride;
    cmd->SetComputeRootDescriptorTable(1, gpu_slot(reduceRealPass_.heap.Get(), reduceRealPass_.stride, base));
    cmd->SetComputeRootDescriptorTable(2, gpu_slot(reduceRealPass_.heap.Get(), reduceRealPass_.stride, base + 2));
    cmd->Dispatch(gridW_, gridH_, 1);

    transition_internal(cmd, parity, realLow_[parity].Get(), read_state);
    const auto rCur = make_barrier(real_[parity], read_state, common_state);
    cmd->ResourceBarrier(1, &rCur);
    if (distinctPrev) {
        const auto rPrev = make_barrier(real_[1u - parity], read_state, common_state);
        cmd->ResourceBarrier(1, &rPrev);
    }
    realValid_[parity] = true;
}

void VfgAntiFlicker::compose(ID3D12GraphicsCommandList* cmd, const ComposeRequest& req)
{
    if (!active_ || !viewsBound_ || !cmd || req.slot >= generatedCount_ || !req.generated) return;
    if (!realValid_[0] || !realValid_[1]) return;
    const uint32_t parity = req.parity & 1u;
    const uint32_t tableIdx = parity * generatedCount_ + req.slot;
    const bool barrierPred = req.predicationBuffer && !is_upload_heap(req.predicationBuffer);
    const bool barrierDis = req.disableFlag && !is_upload_heap(req.disableFlag);
    const bool sameFlag = barrierPred && barrierDis && req.predicationBuffer == req.disableFlag;

    const auto bGenIn = make_barrier(req.generated, common_state, read_state);
    cmd->ResourceBarrier(1, &bGenIn);
    transition_internal(cmd, 0, realLow_[0].Get(), read_state);
    transition_internal(cmd, 1, realLow_[1].Get(), read_state);
    transition_internal(cmd, 2, scratch_.Get(), write_state);
    transition_internal(cmd, 3, genLow_.Get(), write_state);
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

    if (req.predicationBuffer) {
        cmd->SetPredication(req.predicationBuffer, req.predicationOffset, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
    }
    const uint32_t flags = req.disableFlag ? 2u : 0u;
    const float uConst[8]{bits(width_), bits(height_), bits(gridW_), bits(gridH_),
        bits(static_cast<uint32_t>(outputMode_)), bits(flags), usmStrength_, 0.0f};
    {
        ID3D12DescriptorHeap* heaps[]{usmReducePass_.heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(usmReducePass_.root.Get());
        cmd->SetPipelineState(usmReducePass_.pso.Get());
        cmd->SetComputeRoot32BitConstants(0, 8, uConst, 0);
        const UINT uBase = tableIdx * usm_stride;
        cmd->SetComputeRootDescriptorTable(1, gpu_slot(usmReducePass_.heap.Get(), usmReducePass_.stride, uBase));
        cmd->SetComputeRootDescriptorTable(2, gpu_slot(usmReducePass_.heap.Get(), usmReducePass_.stride, uBase + 3));
        cmd->Dispatch(gridW_, gridH_, 1);
    }

    transition_internal(cmd, 2, scratch_.Get(), read_state);
    transition_internal(cmd, 3, genLow_.Get(), read_state);
    const auto bGenOut = make_barrier(req.generated, read_state, write_state);
    cmd->ResourceBarrier(1, &bGenOut);

    const float t = std::isfinite(req.interpT) ? std::clamp(req.interpT, 0.0f, 1.0f) : 0.5f;
    const float cConst[8]{bits(width_), bits(height_), bits(gridW_), bits(gridH_),
        bits(static_cast<uint32_t>(outputMode_)), bits(flags), t, maxGain_};
    {
        ID3D12DescriptorHeap* heaps[]{conservePass_.heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(conservePass_.root.Get());
        cmd->SetPipelineState(conservePass_.pso.Get());
        cmd->SetComputeRoot32BitConstants(0, 8, cConst, 0);
        const UINT cBase = tableIdx * conserve_stride;
        cmd->SetComputeRootDescriptorTable(1, gpu_slot(conservePass_.heap.Get(), conservePass_.stride, cBase));
        cmd->SetComputeRootDescriptorTable(2, gpu_slot(conservePass_.heap.Get(), conservePass_.stride, cBase + 5));
        cmd->Dispatch(gridW_, gridH_, 1);
    }
    if (req.predicationBuffer) {
        cmd->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }

    const auto rGen = make_barrier(req.generated, write_state, common_state);
    cmd->ResourceBarrier(1, &rGen);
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

} // namespace nr::fg::vfg
