// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — Veyra 2.2.5 hybrid graph bindings and D3D12 command state machine.
// Adapted from VfgAmdDmlBackend.cpp, Copyright (C) 2026 DosukaSOL and contributors.
#include "vfg_dml_backend.h"
#include "vfg_dml_runtime.h"
#include "vfg_shot_change.h"
#include "vfg_fence_wait.h"
#include "VfgMediumOnnxBuilder.h"
#include <dxgi1_6.h>
#include <algorithm>
#include "fg_vfg_session.h"
#include <cstring>
#include <stdexcept>
#include <system_error>
#include "VfgAmdPreprocess_shader.h"
#include "VfgAmdWindowCrossAttn_shader.h"
#include "VfgAmdFlowMidWarp_shader.h"
#include "VfgAmdFinalMerge_shader.h"
#include "VfgAmdMedPreprocess_shader.h"
#include "VfgAmdMedWindowAttn_shader.h"
#include "VfgAmdMedExactGelu_shader.h"
#include "VfgAmdMedMidWarp_shader.h"
#include "VfgAmdMedFinalWarp_shader.h"

namespace nr::fg::vfg {
using Microsoft::WRL::ComPtr;
namespace {
constexpr uint32_t cutBytes = VfgShotChange::slot_count * VfgShotChange::slot_bytes;
static_assert(batch_capacity <= VfgShotChange::pair_slots);
constexpr uint64_t alignUp(uint64_t v, uint64_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

uint16_t floatToHalf(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        if (mant & 0x00001000u) mant += 0x00002000u;
        return uint16_t(sign | (mant >> 13));
    }
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    if (mant & 0x00001000u) {
        mant += 0x00002000u;
        if (mant & 0x00800000u) {
            mant = 0;
            if (exp + 1 >= 31) return uint16_t(sign | 0x7C00u);
            return uint16_t(sign | uint32_t(exp + 1) << 10);
        }
    }
    return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

void checkHr(HRESULT hr, const char* op) {
    if (FAILED(hr)) throw std::system_error(hr, std::system_category(), op);
}

void transitionBarrier(D3D12_RESOURCE_BARRIER& b, ID3D12Resource* r,
                       D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* tex,
                D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    transitionBarrier(b, tex, from, to);
    list->ResourceBarrier(1, &b);
}

ComPtr<ID3D12Resource> makeUploadBuffer(ID3D12Device* device, uint64_t bytes) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.SampleDesc.Count = 1;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> resource;
    checkHr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource)), "VFG upload");
    return resource;
}

struct Bank {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::array<ComPtr<ID3D12Resource>, max_pair_subframes> output;
    ComPtr<ID3D12Resource> prev, curr;
    std::optional<FgPairTicket> ticket;
    std::array<uint64_t, max_pair_subframes> ready{};
    ComPtr<ID3D12Fence> consume;
    uint64_t consumeValue{};
    bool reserved{}, retired{};
    bool complete(uint64_t generated) const {
        if (!ticket) return true;
        const auto consumed = consume ? consume->GetCompletedValue() : 0;
        return retired && generated >= ready[ticket->lastSubmittedSub - 1] &&
            consumed != UINT64_MAX && consumed >= consumeValue;
    }
};

struct StaticGpuBuf {
    ComPtr<ID3D12Resource> res;
    uint64_t alignedBytes = 0;
};

struct DmlTensorBuf {
    ComPtr<ID3D12Resource> res;
    void* dmlAlloc = nullptr;
    OrtValue* val = nullptr;
    uint64_t tensorBytes = 0;
    uint64_t alignedBytes = 0;
};

struct Model {
    VfgDmlRuntime& runtime;
    const OrtApi* ort = &runtime.ort();
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    uint32_t quality{};
    DXGI_FORMAT format{};
    FgxFlowGeometry geo{};
    ComPtr<IDMLDevice> dmlDevice;
    OrtMemoryInfo* dmlMemInfo = nullptr;
    OrtRunOptions* runOpts = nullptr;
    std::array<OrtSession*, 9> bbSegSess{};
    std::array<OrtIoBinding*, 9> bbSegBind{};
    OrtSession* fb0Session = nullptr;
    OrtSession* fb1Session = nullptr;
    OrtIoBinding* fb0Binding = nullptr;
    OrtIoBinding* fb1Binding = nullptr;

    // FGX_Medium (quality == 1) sessions & bindings
    static constexpr bool medHlslGelu = true;
    std::vector<OrtSession*> medSegSess;
    std::vector<OrtIoBinding*> medSegBind;
    OrtSession* medS1Session = nullptr;
    OrtSession* medS2Session = nullptr;
    OrtIoBinding* medS1Binding = nullptr;
    OrtIoBinding* medS2Binding = nullptr;

    // Zero-copy D3D12 <-> DirectML FP16 tensors (High FGXEMA32)
    DmlTensorBuf tImgsPad;
    DmlTensorBuf tB4Mot, tB4App, tB5Mot, tB5App;
    DmlTensorBuf tTimestep;
    DmlTensorBuf tB0Out, tB1Extra;
    DmlTensorBuf tFlow, tMask;

    // Zero-copy D3D12 <-> DirectML FP16 tensors (Medium FGX_Medium)
    DmlTensorBuf tMedImg1x, tMedImg2x, tMedImg4x;
    DmlTensorBuf tMedAttn1Ps, tMedAttn2Ps;
    DmlTensorBuf tMedStage1, tMedMidWarp, tMedStage2;
    std::array<DmlTensorBuf, 2> tMedA1X, tMedA2X;
    DmlTensorBuf tMedA1Qkv, tMedA1Attn, tMedA1Mlp;
    DmlTensorBuf tMedA2Qkv, tMedA2Attn, tMedA2Mlp;
    std::array<StaticGpuBuf, 4> medA1Rpb, medA2Rpb;

    uint32_t b4NW = 0, b5NW = 0;
    std::array<DmlTensorBuf, 2> tB4Xn1, tB5Xn1;
    DmlTensorBuf tB4Qkv, tB4AppWin, tB4MotDiff;
    DmlTensorBuf tB5Qkv, tB5AppWin, tB5MotDiff;
    std::array<DmlTensorBuf, 3> tB4MotAcc, tB5MotAcc;

    // Static Flash-LDS WindowCrossAttn lookup tables
    std::array<StaticGpuBuf, 2> b4MaskBuf, b5MaskBuf;
    std::array<StaticGpuBuf, 4> b4CorBuf, b5CorBuf;

    // Precompiled DXIL HLSL compute pipelines
    ComPtr<ID3D12RootSignature> preRootSig, attnRootSig, medGeluRootSig, midWarpRootSig, mergeRootSig;
    ComPtr<ID3D12PipelineState> prePso, attnPso, medGeluPso, midWarpPso, mergePso;

    static constexpr uint32_t kDescsPerSlot = 6u;
    static constexpr uint32_t kPreSlotBase = 0u;
    static constexpr uint32_t kAttn4SlotBase = kPreSlotBase + batch_capacity;
    static constexpr uint32_t kAttn5SlotBase = kAttn4SlotBase + 4;
    static constexpr uint32_t kMidWarpSlot = kAttn5SlotBase + 4;
    static constexpr uint32_t kMedGeluA1Slot = kMidWarpSlot + 1;
    static constexpr uint32_t kMedGeluA2Slot = kMedGeluA1Slot + 1;
    static constexpr uint32_t kMergeSlotBase = kMedGeluA2Slot + 1;

    static constexpr uint32_t kTotalDescSlots = kMergeSlotBase + batch_capacity * max_pair_subframes;
    ComPtr<ID3D12DescriptorHeap> descHeap;
    uint32_t descStride{};
    ComPtr<ID3D12GraphicsCommandList> miniList;
    ComPtr<ID3D12Resource> tUploadBuf;
    uint8_t* tUploadMapped{};
    ID3D12CommandAllocator* allocator{};
    std::vector<ComPtr<ID3D12Resource>> staging;

    explicit Model(VfgDmlRuntime& rt) : runtime(rt) {}
    void freeTensor(DmlTensorBuf& t) {
        if (t.val) { ort->ReleaseValue(t.val); t.val = nullptr; }
        if (t.dmlAlloc) {
            if (OrtStatus* st = runtime.dml().FreeGPUAllocation(t.dmlAlloc); st) ort->ReleaseStatus(st);
            t.dmlAlloc = nullptr;
        }
        t.res.Reset();
        t.tensorBytes = 0;
        t.alignedBytes = 0;
    }

    ~Model() {
        {
            for (auto& b : bbSegBind) { if (b) { ort->ReleaseIoBinding(b); b = nullptr; } }
            for (auto& b : medSegBind) { if (b) { ort->ReleaseIoBinding(b); b = nullptr; } }
            medSegBind.clear();
            if (fb0Binding) { ort->ReleaseIoBinding(fb0Binding); fb0Binding = nullptr; }
            if (fb1Binding) { ort->ReleaseIoBinding(fb1Binding); fb1Binding = nullptr; }
            if (medS1Binding) { ort->ReleaseIoBinding(medS1Binding); medS1Binding = nullptr; }
            if (medS2Binding) { ort->ReleaseIoBinding(medS2Binding); medS2Binding = nullptr; }
            if (runOpts) { ort->ReleaseRunOptions(runOpts); runOpts = nullptr; }
        }

        freeTensor(tImgsPad);
        freeTensor(tB4Mot); freeTensor(tB4App); freeTensor(tB5Mot); freeTensor(tB5App);
        freeTensor(tTimestep); freeTensor(tB0Out); freeTensor(tB1Extra);
        freeTensor(tFlow); freeTensor(tMask);
        freeTensor(tMedImg1x); freeTensor(tMedImg2x); freeTensor(tMedImg4x);
        freeTensor(tMedAttn1Ps); freeTensor(tMedAttn2Ps);
        freeTensor(tMedStage1); freeTensor(tMedMidWarp); freeTensor(tMedStage2);
        for (auto& t : tMedA1X) freeTensor(t);
        for (auto& t : tMedA2X) freeTensor(t);
        freeTensor(tMedA1Qkv); freeTensor(tMedA1Attn); freeTensor(tMedA1Mlp);
        freeTensor(tMedA2Qkv); freeTensor(tMedA2Attn); freeTensor(tMedA2Mlp);
        for (auto& s : medA1Rpb) s.res.Reset();
        for (auto& s : medA2Rpb) s.res.Reset();
        for (auto& t : tB4Xn1) freeTensor(t);
        freeTensor(tB4Qkv); freeTensor(tB4AppWin); freeTensor(tB4MotDiff);
        for (auto& t : tB4MotAcc) freeTensor(t);
        for (auto& t : tB5Xn1) freeTensor(t);
        freeTensor(tB5Qkv); freeTensor(tB5AppWin); freeTensor(tB5MotDiff);
        for (auto& t : tB5MotAcc) freeTensor(t);

        for (auto& s : b4MaskBuf) s.res.Reset();
        for (auto& s : b5MaskBuf) s.res.Reset();
        for (auto& s : b4CorBuf) s.res.Reset();
        for (auto& s : b5CorBuf) s.res.Reset();

        {
            for (auto& s : bbSegSess) { if (s) { ort->ReleaseSession(s); s = nullptr; } }
            for (auto& s : medSegSess) { if (s) { ort->ReleaseSession(s); s = nullptr; } }
            medSegSess.clear();
            if (fb0Session) { ort->ReleaseSession(fb0Session); fb0Session = nullptr; }
            if (fb1Session) { ort->ReleaseSession(fb1Session); fb1Session = nullptr; }
            if (medS1Session) { ort->ReleaseSession(medS1Session); medS1Session = nullptr; }
            if (medS2Session) { ort->ReleaseSession(medS2Session); medS2Session = nullptr; }
            if (dmlMemInfo) { ort->ReleaseMemoryInfo(dmlMemInfo); dmlMemInfo = nullptr; }
        }

        if (tUploadBuf && tUploadMapped) { tUploadBuf->Unmap(0, nullptr); tUploadMapped = nullptr; }

    }
    D3D12_CPU_DESCRIPTOR_HANDLE slotCpu(uint32_t slot, uint32_t offset = 0) const {
        return {descHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(slot * kDescsPerSlot + offset) * descStride};
    }

    D3D12_GPU_DESCRIPTOR_HANDLE slotGpu(uint32_t slot, uint32_t offset = 0) const {
        return {descHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(slot * kDescsPerSlot + offset) * descStride};
    }

    void stageTexSrv(ID3D12Resource* tex, uint32_t slot, uint32_t offset) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(tex, &srv, slotCpu(slot, offset));
    }

    void stageRawBufSrv(ID3D12Resource* res, uint64_t alignedBytes, uint32_t slot, uint32_t offset) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = UINT(alignedBytes / 4u);
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(res, &srv, slotCpu(slot, offset));
    }

    void createRawBufUav(ID3D12Resource* res, uint64_t alignedBytes, uint32_t slot, uint32_t offset) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = 0;
        uav.Buffer.NumElements = UINT(alignedBytes / 4u);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(res, nullptr, &uav, slotCpu(slot, offset));
    }

    void allocFp16Tensor(DmlTensorBuf& out, const std::vector<int64_t>& shape) {
        uint64_t elems = 1;
        for (int64_t d : shape) elems *= uint64_t(d);
        out.tensorBytes = elems * 2u;
        out.alignedBytes = alignUp(std::max<uint64_t>(out.tensorBytes, 4u), 256u);

        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = out.alignedBytes;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        checkHr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out.res)), "CreateCommittedResource(DML tensor)");
        runtime.check(runtime.dml().CreateGPUAllocationFromD3DResource(out.res.Get(), &out.dmlAlloc));
        runtime.check(ort->CreateTensorWithDataAsOrtValue(
            dmlMemInfo, out.dmlAlloc, size_t(out.tensorBytes), shape.data(), shape.size(),
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16, &out.val));
    }

    void pipeline(std::span<const BYTE> cs, uint32_t numConsts, uint32_t numSrvs, uint32_t numUavs,
                  bool linearSampler, ComPtr<ID3D12RootSignature>& outSig, ComPtr<ID3D12PipelineState>& outPso) {
        D3D12_DESCRIPTOR_RANGE1 ranges[2]{};
        UINT numRanges = 0;
        if (numSrvs > 0u) {
            ranges[numRanges].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[numRanges].NumDescriptors = numSrvs;
            ranges[numRanges].BaseShaderRegister = 0;
            ranges[numRanges].OffsetInDescriptorsFromTableStart = 0;
            ranges[numRanges].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
            ++numRanges;
        }
        if (numUavs > 0u) {
            ranges[numRanges].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[numRanges].NumDescriptors = numUavs;
            ranges[numRanges].BaseShaderRegister = 0;
            ranges[numRanges].OffsetInDescriptorsFromTableStart = numSrvs;
            ranges[numRanges].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
            ++numRanges;
        }

        D3D12_ROOT_PARAMETER1 params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, numConsts};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {numRanges, ranges};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1.NumParameters = 2;
        rs.Desc_1_1.pParameters = params;
        rs.Desc_1_1.NumStaticSamplers = linearSampler ? 1u : 0u;
        rs.Desc_1_1.pStaticSamplers = linearSampler ? &samp : nullptr;

        ComPtr<ID3DBlob> blob, err;
        checkHr(D3D12SerializeVersionedRootSignature(&rs, &blob, &err), "D3D12SerializeVersionedRootSignature");
        checkHr(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&outSig)), "CreateRootSignature");

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = outSig.Get();
        pd.CS = {cs.data(), cs.size()};
        checkHr(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&outPso)), "VFG pipeline");
    }

    void uploadStaticBuffer(const void* data, uint64_t byteSize, StaticGpuBuf& out) {
        out.alignedBytes = alignUp(std::max<uint64_t>(byteSize, 4u), 256u);
        D3D12_HEAP_PROPERTIES defHp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = out.alignedBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        checkHr(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.res)), "CreateCommittedResource(static)");

        auto& staticUpload = staging.emplace_back(makeUploadBuffer(device.Get(), out.alignedBytes));
        void* mapped = nullptr;
        checkHr(staticUpload->Map(0, nullptr, &mapped), "Map(static staging)");
        std::memcpy(mapped, data, size_t(byteSize));
        staticUpload->Unmap(0, nullptr);

        miniList->CopyBufferRegion(out.res.Get(), 0, staticUpload.Get(), 0, byteSize);
        D3D12_RESOURCE_BARRIER b{};
        transitionBarrier(b, out.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        miniList->ResourceBarrier(1, &b);

    }

    // Reset the list for each pass, but append to the same reserved allocator
    // until the pair fence completes. No allocator waits or mid-pair admission.
    void begin() { checkHr(miniList->Reset(allocator, nullptr), "VFG list reset"); }
    void execute() {
        checkHr(miniList->Close(), "VFG list close");
        ID3D12CommandList* lists[]{miniList.Get()};
        queue->ExecuteCommandLists(1, lists);
    }
    void uploadTimestepToGpu(float timestep, uint32_t slot) {
        const uint16_t h = floatToHalf(timestep);
        begin();
        const uint64_t srcOff = uint64_t(slot) * 256u;
        const uint32_t packed = uint32_t(h);
        std::memcpy(tUploadMapped + srcOff, &packed, sizeof(packed));

        D3D12_RESOURCE_BARRIER b{};
        transitionBarrier(b, tTimestep.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        miniList->ResourceBarrier(1, &b);
        miniList->CopyBufferRegion(tTimestep.res.Get(), 0, tUploadBuf.Get(), srcOff, 4u);
        transitionBarrier(b, tTimestep.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        miniList->ResourceBarrier(1, &b);

        execute();
    }
    void dispatchWindowCrossAttn(bool isStage5, uint32_t blockIdx) {
        begin();

        const DmlTensorBuf& qkvBuf = isStage5 ? tB5Qkv : tB4Qkv;
        const DmlTensorBuf& appBuf = isStage5 ? tB5AppWin : tB4AppWin;
        const DmlTensorBuf& motBuf = isStage5 ? tB5MotDiff : tB4MotDiff;
        const uint32_t nW       = isStage5 ? b5NW : b4NW;
        const uint32_t C        = isStage5 ? 512u : 256u;
        const uint32_t numHeads = isStage5 ? 16u  : 8u;
        const uint32_t md       = isStage5 ? 128u : 64u;
        const uint32_t descSlot = (isStage5 ? kAttn5SlotBase : kAttn4SlotBase) + blockIdx;

        D3D12_RESOURCE_BARRIER preB{};
        transitionBarrier(preB, qkvBuf.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        miniList->ResourceBarrier(1, &preB);

        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        miniList->SetDescriptorHeaps(1, heaps);
        miniList->SetComputeRootSignature(attnRootSig.Get());
        miniList->SetPipelineState(attnPso.Get());
        const uint32_t consts[4] = {nW, C, numHeads, md};
        miniList->SetComputeRoot32BitConstants(0, 4, consts, 0);
        miniList->SetComputeRootDescriptorTable(1, slotGpu(descSlot));
        miniList->Dispatch(numHeads, nW, 2u);

        D3D12_RESOURCE_BARRIER postB[3]{};
        transitionBarrier(postB[0], qkvBuf.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB[1].UAV.pResource = appBuf.res.Get();
        postB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB[2].UAV.pResource = motBuf.res.Get();
        miniList->ResourceBarrier(3, postB);
        execute();
    }

    void dispatchFlowMidWarp() {
        begin();

        D3D12_RESOURCE_BARRIER preB[2]{};
        transitionBarrier(preB[0], tImgsPad.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transitionBarrier(preB[1], tB0Out.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        miniList->ResourceBarrier(2, preB);

        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        miniList->SetDescriptorHeaps(1, heaps);
        miniList->SetComputeRootSignature(midWarpRootSig.Get());
        miniList->SetPipelineState(midWarpPso.Get());
        const uint32_t consts[2] = {geo.padW, geo.padH};
        miniList->SetComputeRoot32BitConstants(0, 2, consts, 0);
        miniList->SetComputeRootDescriptorTable(1, slotGpu(kMidWarpSlot));
        const uint32_t w2 = geo.padW / 2u;
        const uint32_t h2 = geo.padH / 2u;
        miniList->Dispatch(((w2 / 2u) + 15u) / 16u, (h2 + 15u) / 16u, 1u);

        D3D12_RESOURCE_BARRIER postB[3]{};
        transitionBarrier(postB[0], tImgsPad.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transitionBarrier(postB[1], tB0Out.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB[2].UAV.pResource = tB1Extra.res.Get();
        miniList->ResourceBarrier(3, postB);
        execute();
    }

    void dispatchMedWindowAttn(bool isA2, uint32_t blockIdx) {
        begin();

        const DmlTensorBuf& qkvBuf  = isA2 ? tMedA2Qkv  : tMedA1Qkv;
        const DmlTensorBuf& attnBuf = isA2 ? tMedA2Attn : tMedA1Attn;
        const uint32_t H = isA2 ? (geo.padH / 16u) : (geo.padH / 8u);
        const uint32_t W = isA2 ? (geo.padW / 16u) : (geo.padW / 8u);
        const uint32_t C = isA2 ? 256u : 128u;
        const uint32_t numHeads = isA2 ? 8u : 4u;
        const uint32_t shift = (blockIdx & 1u) ? 4u : 0u;
        const uint32_t nWx = (W + shift + 7u) / 8u;
        const uint32_t nWy = (H + shift + 7u) / 8u;
        const uint32_t descSlot = (isA2 ? kAttn5SlotBase : kAttn4SlotBase) + blockIdx;

        D3D12_RESOURCE_BARRIER preB{};
        transitionBarrier(preB, qkvBuf.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        miniList->ResourceBarrier(1, &preB);

        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        miniList->SetDescriptorHeaps(1, heaps);
        miniList->SetComputeRootSignature(attnRootSig.Get());
        miniList->SetPipelineState(attnPso.Get());
        const uint32_t consts[6] = {H, W, C, numHeads, shift, nWx};
        miniList->SetComputeRoot32BitConstants(0, 6, consts, 0);
        miniList->SetComputeRootDescriptorTable(1, slotGpu(descSlot));
        miniList->Dispatch(numHeads, nWx, nWy);

        D3D12_RESOURCE_BARRIER postB[2]{};
        transitionBarrier(postB[0], qkvBuf.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB[1].UAV.pResource = attnBuf.res.Get();
        miniList->ResourceBarrier(2, postB);
        execute();
    }

    void dispatchMedExactGelu(bool isA2) {
        begin();

        const DmlTensorBuf& mlpBuf = isA2 ? tMedA2Mlp : tMedA1Mlp;
        const uint32_t H = isA2 ? (geo.padH / 16u) : (geo.padH / 8u);
        const uint32_t W = isA2 ? (geo.padW / 16u) : (geo.padW / 8u);
        const uint32_t C = isA2 ? 256u : 128u;
        const uint32_t totalF16x8 = (H * W * 4u * C) / 8u;

        D3D12_RESOURCE_BARRIER preB{};
        preB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; preB.UAV.pResource = mlpBuf.res.Get();
        miniList->ResourceBarrier(1, &preB);

        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        miniList->SetDescriptorHeaps(1, heaps);
        miniList->SetComputeRootSignature(medGeluRootSig.Get());
        miniList->SetPipelineState(medGeluPso.Get());
        miniList->SetComputeRoot32BitConstants(0, 1, &totalF16x8, 0);
        miniList->SetComputeRootDescriptorTable(1, slotGpu(isA2 ? kMedGeluA2Slot : kMedGeluA1Slot));
        miniList->Dispatch((totalF16x8 + 255u) / 256u, 1u, 1u);

        D3D12_RESOURCE_BARRIER postB{};
        postB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB.UAV.pResource = mlpBuf.res.Get();
        miniList->ResourceBarrier(1, &postB);
        execute();
    }

    void dispatchMedMidWarp() {
        begin();

        D3D12_RESOURCE_BARRIER preB[2]{};
        transitionBarrier(preB[0], tMedImg1x.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transitionBarrier(preB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        miniList->ResourceBarrier(2, preB);

        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        miniList->SetDescriptorHeaps(1, heaps);
        miniList->SetComputeRootSignature(midWarpRootSig.Get());
        miniList->SetPipelineState(midWarpPso.Get());
        const uint32_t consts[2] = {geo.padW, geo.padH};
        miniList->SetComputeRoot32BitConstants(0, 2, consts, 0);
        miniList->SetComputeRootDescriptorTable(1, slotGpu(kMidWarpSlot));
        const uint32_t w2 = geo.padW / 2u;
        const uint32_t h2 = geo.padH / 2u;
        miniList->Dispatch(((w2 / 2u) + 15u) / 16u, (h2 + 15u) / 16u, 1u);

        D3D12_RESOURCE_BARRIER postB[3]{};
        transitionBarrier(postB[0], tMedImg1x.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transitionBarrier(postB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; postB[2].UAV.pResource = tMedMidWarp.res.Get();
        miniList->ResourceBarrier(3, postB);
        execute();
    }

    void populateStaticDescriptors() {
        for (uint32_t slot = 0; slot < batch_capacity; ++slot) {
            if (quality == 1u) {
                createRawBufUav(tMedImg1x.res.Get(), tMedImg1x.alignedBytes, slot, 2);
                createRawBufUav(tMedImg2x.res.Get(), tMedImg2x.alignedBytes, slot, 3);
                createRawBufUav(tMedImg4x.res.Get(), tMedImg4x.alignedBytes, slot, 4);
            } else {
                createRawBufUav(tImgsPad.res.Get(), tImgsPad.alignedBytes, slot, 2);
            }
        }
        if (quality == 1u) {
            // Medium Flash-LDS WindowAttn Stage 1 [6..9] and Stage 2 [10..13]
            for (uint32_t b = 0; b < 4; ++b) {
                const uint32_t s1 = kAttn4SlotBase + b;
                stageRawBufSrv(tMedA1Qkv.res.Get(), tMedA1Qkv.alignedBytes, s1, 0);
                stageRawBufSrv(medA1Rpb[b].res.Get(), medA1Rpb[b].alignedBytes, s1, 1);
                createRawBufUav(tMedA1Attn.res.Get(), tMedA1Attn.alignedBytes, s1, 2);

                const uint32_t s2 = kAttn5SlotBase + b;
                stageRawBufSrv(tMedA2Qkv.res.Get(), tMedA2Qkv.alignedBytes, s2, 0);
                stageRawBufSrv(medA2Rpb[b].res.Get(), medA2Rpb[b].alignedBytes, s2, 1);
                createRawBufUav(tMedA2Attn.res.Get(), tMedA2Attn.alignedBytes, s2, 2);
            }
            // Medium MidWarp [14]: img1x + stage1 -> midWarp
            stageRawBufSrv(tMedImg1x.res.Get(), tMedImg1x.alignedBytes, kMidWarpSlot, 0);
            stageRawBufSrv(tMedStage1.res.Get(), tMedStage1.alignedBytes, kMidWarpSlot, 1);
            createRawBufUav(tMedMidWarp.res.Get(), tMedMidWarp.alignedBytes, kMidWarpSlot, 2);
            {
                createRawBufUav(tMedA1Mlp.res.Get(), tMedA1Mlp.alignedBytes, kMedGeluA1Slot, 0);
                createRawBufUav(tMedA2Mlp.res.Get(), tMedA2Mlp.alignedBytes, kMedGeluA2Slot, 0);
            }
            return;
        }
        // WindowCrossAttn Stage 4 [6..9] and Stage 5 [10..13] (High only)
        for (uint32_t b = 0; b < 4; ++b) {
            const uint32_t s4 = kAttn4SlotBase + b;
            stageRawBufSrv(tB4Qkv.res.Get(), tB4Qkv.alignedBytes, s4, 0);
            stageRawBufSrv(b4CorBuf[b].res.Get(), b4CorBuf[b].alignedBytes, s4, 1);
            stageRawBufSrv(b4MaskBuf[b & 1u].res.Get(), b4MaskBuf[b & 1u].alignedBytes, s4, 2);
            createRawBufUav(tB4AppWin.res.Get(), tB4AppWin.alignedBytes, s4, 3);
            createRawBufUav(tB4MotDiff.res.Get(), tB4MotDiff.alignedBytes, s4, 4);

            const uint32_t s5 = kAttn5SlotBase + b;
            stageRawBufSrv(tB5Qkv.res.Get(), tB5Qkv.alignedBytes, s5, 0);
            stageRawBufSrv(b5CorBuf[b].res.Get(), b5CorBuf[b].alignedBytes, s5, 1);
            stageRawBufSrv(b5MaskBuf[b & 1u].res.Get(), b5MaskBuf[b & 1u].alignedBytes, s5, 2);
            createRawBufUav(tB5AppWin.res.Get(), tB5AppWin.alignedBytes, s5, 3);
            createRawBufUav(tB5MotDiff.res.Get(), tB5MotDiff.alignedBytes, s5, 4);
        }
        // FlowMidWarp [14]
        stageRawBufSrv(tImgsPad.res.Get(), tImgsPad.alignedBytes, kMidWarpSlot, 0);
        stageRawBufSrv(tB0Out.res.Get(), tB0Out.alignedBytes, kMidWarpSlot, 1);
        createRawBufUav(tB1Extra.res.Get(), tB1Extra.alignedBytes, kMidWarpSlot, 2);
    }

    void initialize(const VfgDmlBackend::Config& config, IDMLDevice* dml, uint32_t mode) {
        quality = mode;
        format = config.format;
        dmlDevice = dml;
        const auto res = config.flowResolution;
        const bool highRes = res == 384 || res == 416 || res == 448 || res == 480 || res == 540;
        geo = quality == 1 ? computeFgxMediumGeometry(config.width, config.height, res)
            : computeFgxFlowGeometry(config.width, config.height, highRes ? res : 540);
        runtime.check(ort->CreateMemoryInfo("DML", OrtDeviceAllocator, 0, OrtMemTypeDefault, &dmlMemInfo));
        runtime.check(ort->CreateRunOptions(&runOpts));
        runtime.check(ort->AddRunConfigEntry(runOpts, "disable_synchronize_execution_providers", "1"));
        std::string builderErr;
        FgxHybridBackbonePlan hybridPlan;
        FgxMediumHybridBackbonePlan medHybridPlan;
        auto session = [&](const auto& bytes) {
            return runtime.create_session(bytes, dml, queue.Get()).release();
        };
        const auto& modelPath = config.model;
        if (quality == 1u) {
            std::vector<uint8_t> s1Bytes, s2Bytes;
            std::unordered_map<std::string, FgxTensor> weights;
            if (!loadFgxMediumWeights(modelPath.wstring(), weights, builderErr) ||
                !buildFgxMediumHybridBackbone(weights, geo.padH, geo.padW, medHlslGelu, medHybridPlan, builderErr) ||
                !buildFgxMediumStage1Onnx(weights, geo.padH, geo.padW, s1Bytes, builderErr) ||
                !buildFgxMediumStage2Onnx(weights, geo.padH, geo.padW, s2Bytes, builderErr)) {
                throw std::runtime_error(builderErr);
            }
            medSegSess.resize(medHybridPlan.segOnnx.size());
            for (size_t i = 0; i < medSegSess.size(); ++i) medSegSess[i] = session(medHybridPlan.segOnnx[i]);
            medS1Session = session(s1Bytes);
            medS2Session = session(s2Bytes);
            pipeline(VfgAmdMedPreprocess_shader, 8u, 2u, 3u, true, preRootSig, prePso);
            pipeline(VfgAmdMedWindowAttn_shader, 6u, 2u, 1u, false, attnRootSig, attnPso);
            pipeline(VfgAmdMedExactGelu_shader, 1u, 0u, 1u, false, medGeluRootSig, medGeluPso);
            pipeline(VfgAmdMedMidWarp_shader, 2u, 2u, 1u, false, midWarpRootSig, midWarpPso);
            pipeline(VfgAmdMedFinalWarp_shader, 10u, 5u, 1u, true, mergeRootSig, mergePso);
        } else {
            std::vector<uint8_t> fb0Bytes, fb1Bytes;
            std::unordered_map<std::string, FgxTensor> weights;
            if (!loadFgxEma32Weights(modelPath.wstring(), weights, builderErr) ||
                !buildFgxEma32HybridBackbone(weights, geo.padH, geo.padW, hybridPlan, builderErr) ||
                !buildFgxEma32FlowB0Onnx(weights, geo.padH, geo.padW, fb0Bytes, builderErr) ||
                !buildFgxEma32FlowB1Onnx(weights, geo.padH, geo.padW, fb1Bytes, builderErr)) {
                throw std::runtime_error(builderErr);
            }
            for (size_t i = 0; i < bbSegSess.size(); ++i) bbSegSess[i] = session(hybridPlan.segOnnx[i]);
            fb0Session = session(fb0Bytes);
            fb1Session = session(fb1Bytes);
            pipeline(VfgAmdPreprocess_shader, 6u, 2u, 1u, true, preRootSig, prePso);
            pipeline(VfgAmdWindowCrossAttn_shader, 4u, 3u, 2u, false, attnRootSig, attnPso);
            pipeline(VfgAmdFlowMidWarp_shader, 2u, 2u, 1u, false, midWarpRootSig, midWarpPso);
            pipeline(VfgAmdFinalMerge_shader, 10u, 5u, 1u, true, mergeRootSig, mergePso);
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kTotalDescSlots * kDescsPerSlot;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        checkHr(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap)), "CreateDescriptorHeap");
        descStride = device->GetDescriptorHandleIncrementSize(hd.Type);
        checkHr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
            IID_PPV_ARGS(&miniList)), "VFG list");
        tUploadBuf = makeUploadBuffer(device.Get(), batch_capacity * max_pair_subframes * 256u);
        checkHr(tUploadBuf->Map(0, nullptr, reinterpret_cast<void**>(&tUploadMapped)), "Map(tUploadBuf)");
        // Allocate FP16 DML tensors & bind sessions
        const int64_t H = int64_t(geo.padH), W = int64_t(geo.padW);
        const int64_t h2 = H / 2, w2 = W / 2;
        const int64_t h4 = H / 4, w4 = W / 4;

        if (quality == 1u) {
            const int64_t h8 = H / 8, w8 = W / 8, n1 = h8 * w8;
            const int64_t h16 = H / 16, w16 = W / 16, n2 = h16 * w16;
            allocFp16Tensor(tMedImg1x,   {1, 6,  H,  W});
            allocFp16Tensor(tMedImg2x,   {1, 6,  h2, w2});
            allocFp16Tensor(tMedImg4x,   {1, 6,  h4, w4});
            allocFp16Tensor(tMedAttn1Ps, {1, 8,  h2, w2});
            allocFp16Tensor(tMedAttn2Ps, {1, 16, h4, w4});
            allocFp16Tensor(tTimestep,   {1, 1,  1,  1});
            allocFp16Tensor(tMedStage1,  {1, 12, h4, w4});
            allocFp16Tensor(tMedMidWarp, {1, 24, h2, w2});
            allocFp16Tensor(tMedStage2,  {1, 12, h2, w2});
            allocFp16Tensor(tMedA1X[0],  {n1, 128});
            allocFp16Tensor(tMedA1X[1],  {n1, 128});
            allocFp16Tensor(tMedA1Qkv,   {n1, 384});
            allocFp16Tensor(tMedA1Attn,  {n1, 128});
            allocFp16Tensor(tMedA2X[0],  {n2, 256});
            allocFp16Tensor(tMedA2X[1],  {n2, 256});
            allocFp16Tensor(tMedA2Qkv,   {n2, 768});
            allocFp16Tensor(tMedA2Attn,  {n2, 256});
            allocFp16Tensor(tMedA1Mlp, {n1, 512});
            allocFp16Tensor(tMedA2Mlp, {n2, 1024});
            for (int bi = 0; bi < 4; ++bi) {
                uploadStaticBuffer(medHybridPlan.a1RpbScaled[bi].data(), medHybridPlan.a1RpbScaled[bi].size() * 2u, medA1Rpb[bi]);
                uploadStaticBuffer(medHybridPlan.a2RpbScaled[bi].data(), medHybridPlan.a2RpbScaled[bi].size() * 2u, medA2Rpb[bi]);
            }
            medSegBind.assign(medSegSess.size(), nullptr);
            for (size_t i = 0; i < medSegSess.size(); ++i) {
                runtime.check(ort->CreateIoBinding(medSegSess[i], &medSegBind[i]));
            }
            auto bindIn = [&](size_t seg, const char* nm, const DmlTensorBuf& b) {
                runtime.check(ort->BindInput(medSegBind[seg], nm, b.val));
            };
            auto bindOut = [&](size_t seg, const char* nm, const DmlTensorBuf& b) {
                runtime.check(ort->BindOutput(medSegBind[seg], nm, b.val));
            };
            bindIn(0, "img_1x", tMedImg1x);
            bindOut(0, "x_out", tMedA1X[0]);
            bindOut(0, "qkv_out", tMedA1Qkv);
            {
                for (int b = 0; b < 8; ++b) {
                    const bool isA2 = (b >= 4);
                    const int bi = b & 3;
                    const size_t segA = size_t(1 + b * 2);
                    const size_t segB = segA + 1u;
                    auto& xArr = isA2 ? tMedA2X : tMedA1X;
                    const auto& attnBuf = isA2 ? tMedA2Attn : tMedA1Attn;
                    const auto& mlpBuf  = isA2 ? tMedA2Mlp  : tMedA1Mlp;
                    const auto& qkvBuf  = isA2 ? tMedA2Qkv  : tMedA1Qkv;
                    bindIn(segA, "x_in", xArr[0]);
                    bindIn(segA, "attn_in", attnBuf);
                    bindOut(segA, "x1_out", xArr[1]);
                    bindOut(segA, "mlp_out", mlpBuf);
                    bindIn(segB, "x1_in", xArr[1]);
                    bindIn(segB, "mlp_in", mlpBuf);
                    if (bi < 3) {
                        bindOut(segB, "x_out", xArr[0]);
                        bindOut(segB, "qkv_out", qkvBuf);
                    } else if (!isA2) {
                        bindOut(segB, "attn1_ps", tMedAttn1Ps);
                        bindOut(segB, "x_out", tMedA2X[0]);
                        bindOut(segB, "qkv_out", tMedA2Qkv);
                    } else {
                        bindOut(segB, "attn2_ps", tMedAttn2Ps);
                    }
                }
            }
            runtime.check(ort->CreateIoBinding(medS1Session, &medS1Binding));
            runtime.check(ort->BindInput(medS1Binding, "attn2_ps", tMedAttn2Ps.val));
            runtime.check(ort->BindInput(medS1Binding, "img_4x", tMedImg4x.val));
            runtime.check(ort->BindInput(medS1Binding, "timestep", tTimestep.val));
            runtime.check(ort->BindOutput(medS1Binding, "stage1_out", tMedStage1.val));
            runtime.check(ort->CreateIoBinding(medS2Session, &medS2Binding));
            runtime.check(ort->BindInput(medS2Binding, "attn1_ps", tMedAttn1Ps.val));
            runtime.check(ort->BindInput(medS2Binding, "img_2x", tMedImg2x.val));
            runtime.check(ort->BindInput(medS2Binding, "mid_warp", tMedMidWarp.val));
            runtime.check(ort->BindInput(medS2Binding, "timestep", tTimestep.val));
            runtime.check(ort->BindOutput(medS2Binding, "stage2_out", tMedStage2.val));
        } else {
            const int64_t H4 = H / 8, W4 = W / 8;
            const int64_t H5 = H / 16, W5 = W / 16;
            b4NW = hybridPlan.b4NW;
            b5NW = hybridPlan.b5NW;
            const int64_t nW4 = int64_t(b4NW), nW5 = int64_t(b5NW);

            allocFp16Tensor(tImgsPad,      {2, 3,  H,  W});
            allocFp16Tensor(tB4Mot,        {2, 16, h2, w2});
            allocFp16Tensor(tB4App,        {2, 16, h2, w2});
            allocFp16Tensor(tB5Mot,        {2, 32, h4, w4});
            allocFp16Tensor(tB5App,        {2, 32, h4, w4});
            allocFp16Tensor(tTimestep,     {1, 1,  1,  1});
            allocFp16Tensor(tB0Out,        {1, 12, h4, w4});
            allocFp16Tensor(tB1Extra,      {1, 30, h2, w2});
            allocFp16Tensor(tFlow,         {1, 8,  H,  W});
            allocFp16Tensor(tMask,         {1, 4,  H,  W});
            allocFp16Tensor(tB4Xn1[0],     {2, H4 * W4, 256});
            allocFp16Tensor(tB4Xn1[1],     {2, H4 * W4, 256});
            allocFp16Tensor(tB4Qkv,        {2, nW4, 49, 768});
            allocFp16Tensor(tB4AppWin,     {2, nW4 * 49, 256});
            allocFp16Tensor(tB4MotDiff,    {2, nW4 * 49, 64});
            allocFp16Tensor(tB4MotAcc[0],  {2, H4 * W4, 64});
            allocFp16Tensor(tB4MotAcc[1],  {2, H4 * W4, 64});
            allocFp16Tensor(tB4MotAcc[2],  {2, H4 * W4, 64});
            allocFp16Tensor(tB5Xn1[0],     {2, H5 * W5, 512});
            allocFp16Tensor(tB5Xn1[1],     {2, H5 * W5, 512});
            allocFp16Tensor(tB5Qkv,        {2, nW5, 49, 1536});
            allocFp16Tensor(tB5AppWin,     {2, nW5 * 49, 512});
            allocFp16Tensor(tB5MotDiff,    {2, nW5 * 49, 128});
            allocFp16Tensor(tB5MotAcc[0],  {2, H5 * W5, 128});
            allocFp16Tensor(tB5MotAcc[1],  {2, H5 * W5, 128});
            allocFp16Tensor(tB5MotAcc[2],  {2, H5 * W5, 128});

            for (int s = 0; s < 2; ++s) {
                uploadStaticBuffer(hybridPlan.b4MaskBits[s].data(), hybridPlan.b4MaskBits[s].size() * 4u, b4MaskBuf[s]);
                uploadStaticBuffer(hybridPlan.b5MaskBits[s].data(), hybridPlan.b5MaskBits[s].size() * 4u, b5MaskBuf[s]);
            }
            for (int bi = 0; bi < 4; ++bi) {
                uploadStaticBuffer(hybridPlan.b4CorFp16[bi].data(), hybridPlan.b4CorFp16[bi].size() * 2u, b4CorBuf[bi]);
                uploadStaticBuffer(hybridPlan.b5CorFp16[bi].data(), hybridPlan.b5CorFp16[bi].size() * 2u, b5CorBuf[bi]);
            }

            // Bind 9 hybrid backbone segments + split flow head
            for (int i = 0; i < 9; ++i) {
                runtime.check(ort->CreateIoBinding(bbSegSess[i], &bbSegBind[i]));
            }
            auto bindIn = [&](int seg, const char* nm, const DmlTensorBuf& b) {
                runtime.check(ort->BindInput(bbSegBind[seg], nm, b.val));
            };
            auto bindOut = [&](int seg, const char* nm, const DmlTensorBuf& b) {
                runtime.check(ort->BindOutput(bbSegBind[seg], nm, b.val));
            };

            bindIn(0, "imgs_pad", tImgsPad);
            bindOut(0, "xn1_out", tB4Xn1[0]);
            bindOut(0, "qkv_out", tB4Qkv);
            for (int k = 1; k <= 3; ++k) {
                const int inSlot = (k - 1) & 1, outSlot = k & 1;
                bindIn(k, "xn1_in", tB4Xn1[inSlot]);
                bindIn(k, "app_win", tB4AppWin);
                bindIn(k, "mot_diff", tB4MotDiff);
                bindOut(k, "mot_out", tB4MotAcc[k - 1]);
                bindOut(k, "xn1_out", tB4Xn1[outSlot]);
                bindOut(k, "qkv_out", tB4Qkv);
            }
            bindIn(4, "xn1_in", tB4Xn1[1]);
            bindIn(4, "app_win", tB4AppWin);
            bindIn(4, "mot_diff", tB4MotDiff);
            bindIn(4, "mot0", tB4MotAcc[0]);
            bindIn(4, "mot1", tB4MotAcc[1]);
            bindIn(4, "mot2", tB4MotAcc[2]);
            bindOut(4, "b4_mot_ps", tB4Mot);
            bindOut(4, "b4_app_ps", tB4App);
            bindOut(4, "xn1_out", tB5Xn1[0]);
            bindOut(4, "qkv_out", tB5Qkv);
            for (int k = 1; k <= 3; ++k) {
                const int seg = 4 + k, inSlot = (k - 1) & 1, outSlot = k & 1;
                bindIn(seg, "xn1_in", tB5Xn1[inSlot]);
                bindIn(seg, "app_win", tB5AppWin);
                bindIn(seg, "mot_diff", tB5MotDiff);
                bindOut(seg, "mot_out", tB5MotAcc[k - 1]);
                bindOut(seg, "xn1_out", tB5Xn1[outSlot]);
                bindOut(seg, "qkv_out", tB5Qkv);
            }
            bindIn(8, "xn1_in", tB5Xn1[1]);
            bindIn(8, "app_win", tB5AppWin);
            bindIn(8, "mot_diff", tB5MotDiff);
            bindIn(8, "mot0", tB5MotAcc[0]);
            bindIn(8, "mot1", tB5MotAcc[1]);
            bindIn(8, "mot2", tB5MotAcc[2]);
            bindOut(8, "b5_mot_ps", tB5Mot);
            bindOut(8, "b5_app_ps", tB5App);

            runtime.check(ort->CreateIoBinding(fb0Session, &fb0Binding));
            runtime.check(ort->BindInput(fb0Binding, "imgs_pad", tImgsPad.val));
            runtime.check(ort->BindInput(fb0Binding, "b5_mot_ps", tB5Mot.val));
            runtime.check(ort->BindInput(fb0Binding, "b5_app_ps", tB5App.val));
            runtime.check(ort->BindInput(fb0Binding, "timestep", tTimestep.val));
            runtime.check(ort->BindOutput(fb0Binding, "b0_out", tB0Out.val));
            runtime.check(ort->CreateIoBinding(fb1Session, &fb1Binding));
            runtime.check(ort->BindInput(fb1Binding, "b4_mot_ps", tB4Mot.val));
            runtime.check(ort->BindInput(fb1Binding, "b4_app_ps", tB4App.val));
            runtime.check(ort->BindInput(fb1Binding, "b1_extra", tB1Extra.val));
            runtime.check(ort->BindInput(fb1Binding, "b0_out", tB0Out.val));
            runtime.check(ort->BindInput(fb1Binding, "timestep", tTimestep.val));
            runtime.check(ort->BindOutput(fb1Binding, "flow", tFlow.val));
            runtime.check(ort->BindOutput(fb1Binding, "mask", tMask.val));
        }

        populateStaticDescriptors();

        execute();
    }

    void run(OrtSession* session, OrtIoBinding* binding) {
        runtime.check(ort->RunWithBinding(session, runOpts, binding));
    }

    void backbone(const Bank& bank, uint32_t index) {
        allocator = bank.allocator.Get();
        stageTexSrv(bank.prev.Get(), index, 0);
        stageTexSrv(bank.curr.Get(), index, 1);
        begin();
        auto* list = miniList.Get();
        ID3D12DescriptorHeap* heaps[] = {descHeap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(preRootSig.Get());
        list->SetPipelineState(prePso.Get());
        if (quality == 1u) {
            const uint32_t consts[8] = {
                geo.srcW, geo.srcH, geo.flowW, geo.flowH,
                geo.padW, geo.padH, geo.padL, geo.padT
            };
            list->SetComputeRoot32BitConstants(0, 8, consts, 0);
            list->SetComputeRootDescriptorTable(1, slotGpu(kPreSlotBase + index));
            list->Dispatch(((geo.padW / 4u) + 7u) / 8u, ((geo.padH / 4u) + 7u) / 8u, 1u);

            D3D12_RESOURCE_BARRIER uavB[3]{};
            uavB[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[0].UAV.pResource = tMedImg1x.res.Get();
            uavB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[1].UAV.pResource = tMedImg2x.res.Get();
            uavB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; uavB[2].UAV.pResource = tMedImg4x.res.Get();
            list->ResourceBarrier(3, uavB);
        } else {
            const uint32_t consts[6] = {geo.flowW, geo.flowH, geo.padW, geo.padH, geo.padL, geo.padT};
            list->SetComputeRoot32BitConstants(0, 6, consts, 0);
            list->SetComputeRootDescriptorTable(1, slotGpu(kPreSlotBase + index));
            list->Dispatch(((geo.padW / 2u) + 15u) / 16u, (geo.padH + 15u) / 16u, 2u);

            D3D12_RESOURCE_BARRIER uavB{};
            uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavB.UAV.pResource = tImgsPad.res.Get();
            list->ResourceBarrier(1, &uavB);
        }
        execute();
        if (quality == 1) {
            run(medSegSess[0], medSegBind[0]);
            for (unsigned b = 0; b < 8; ++b) {
                const size_t a = 1 + 2 * b;
                dispatchMedWindowAttn(b >= 4, b % 4);
                run(medSegSess[a], medSegBind[a]);
                dispatchMedExactGelu(b >= 4);
                run(medSegSess[a + 1], medSegBind[a + 1]);
            }
        } else {
            for (unsigned b = 0; b < 8; ++b) {
                run(bbSegSess[b], bbSegBind[b]);
                dispatchWindowCrossAttn(b >= 4, b % 4);
            }
            run(bbSegSess[8], bbSegBind[8]);
        }
    }

    struct Frame {
        uint32_t index, sub, cutSlot;
        float t;
        bool reset;
    };
    void generate(const Bank& bank, const Frame& frame, ID3D12Resource* flags) {
        const uint32_t offset = frame.index * max_pair_subframes + frame.sub;
        uploadTimestepToGpu(frame.t, offset);
        if (quality == 1) {
            run(medS1Session, medS1Binding);
            dispatchMedMidWarp();
            run(medS2Session, medS2Binding);
        } else {
            run(fb0Session, fb0Binding);
            dispatchFlowMidWarp();
            run(fb1Session, fb1Binding);
        }
        const auto slot = kMergeSlotBase + offset;
        auto* output = bank.output[frame.sub].Get();
        auto& left = quality == 1 ? tMedStage2 : tFlow;
        auto& right = quality == 1 ? tMedStage1 : tMask;
        stageTexSrv(bank.prev.Get(), slot, 0);
        stageTexSrv(bank.curr.Get(), slot, 1);
        stageRawBufSrv(left.res.Get(), left.alignedBytes, slot, 2);
        stageRawBufSrv(right.res.Get(), right.alignedBytes, slot, 3);
        stageRawBufSrv(flags, cutBytes, slot, 4);
        device->CreateUnorderedAccessView(output, nullptr, nullptr, slotCpu(slot, 5));
        begin();
        auto* list = miniList.Get();
        const auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        transition(list, left.res.Get(), uav, srv);
        transition(list, right.res.Get(), uav, srv);
        transition(list, output, D3D12_RESOURCE_STATE_COMMON, uav);
        ID3D12DescriptorHeap* heaps[]{descHeap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(mergeRootSig.Get());
        list->SetPipelineState(mergePso.Get());
        const uint32_t constants[]{geo.srcW, geo.srcH, geo.flowW, geo.flowH,
            geo.padW, geo.padH, geo.padL, geo.padT,
            VfgShotChange::predicate_offset(frame.cutSlot), frame.reset ? 1u : 0u};
        list->SetComputeRoot32BitConstants(0, 10, constants, 0);
        list->SetComputeRootDescriptorTable(1, slotGpu(slot));
        list->Dispatch((geo.srcW + 15) / 16, (geo.srcH + 15) / 16, 1);
        transition(list, left.res.Get(), srv, uav);
        transition(list, right.res.Get(), srv, uav);
        transition(list, output, uav, D3D12_RESOURCE_STATE_COMMON);
        execute();
    }
};
} // namespace

struct VfgDmlBackend::Impl {
    VfgDmlRuntime runtime;
    Config config;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> flags;
    ComPtr<ID3D12Fence> fence;
    uint64_t serial{}, nextPair{};
    std::array<Bank, batch_capacity> banks;
    std::unique_ptr<Model> high, med;
    PairStats stats{};
    bool failed{};

    Impl(ID3D12CommandQueue* q, const Config& c, ID3D12Resource* cuts)
        : runtime(c.runtimeDirectory), config(c), queue(q), flags(cuts) {
        if (!q || q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            c.width < 64 || c.height < 64 || c.width > 16384 || c.height > 16384 ||
            c.quality < 1 || c.quality > 3 || !c.model.is_absolute() ||
            (c.format != DXGI_FORMAT_R8G8B8A8_UNORM && c.format != DXGI_FORMAT_R10G10B10A2_UNORM) ||
            (cuts && (cuts->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || cuts->GetDesc().Width < cutBytes)))
            throw std::invalid_argument("Invalid DirectML VFG configuration");
        checkHr(q->GetDevice(IID_PPV_ARGS(&device)), "VFG queue device");
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        checkHr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
        checkHr(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "VFG adapter");
        checkHr(adapter->GetDesc(&desc), "VFG adapter description");
        if (!supports_vendor(desc.VendorId)) throw std::invalid_argument("VFG requires NVIDIA or AMD");
        checkHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "VFG fence");
        for (auto& bank : banks) {
            checkHr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bank.allocator)),
                "VFG pair allocator");
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = c.width;
            rd.Height = c.height;
            rd.DepthOrArraySize = rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Format = c.format;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            for (auto& out : bank.output)
                checkHr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out)), "VFG output");
        }
    }

    void initialize() {
        ComPtr<IDMLDevice> dml;
        checkHr(runtime.create_device(device.Get(), &dml), "DMLCreateDevice");
        auto build = [&](std::unique_ptr<Model>& model, uint32_t mode) {
            model = std::make_unique<Model>(runtime);
            model->device = device;
            model->queue = queue;
            model->allocator = banks[0].allocator.Get();
            model->initialize(config, dml.Get(), mode);
            drain();
            model->staging.clear();
        };
        if (config.quality != 1) build(high, 2);
        if (config.quality != 2 || config.allowBudgetMix) build(med, 1);
    }

    bool matches(ID3D12Resource* tex) const {
        if (!tex) return false;
        const auto d = tex->GetDesc();
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == config.width &&
            d.Height == config.height && d.Format == config.format && d.SampleDesc.Count == 1 &&
            d.DepthOrArraySize == 1 && d.MipLevels == 1;
    }
    uint64_t signal() {
        checkHr(queue->Signal(fence.Get(), ++serial), "VFG signal");
        return serial;
    }
    // Startup and explicit teardown only. Admission and generation never enter here.
    void drain() {
        std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
        if (!event) throw std::system_error(GetLastError(), std::system_category(), "VFG event");
        auto wait = [&](ID3D12Fence* f, uint64_t target) {
            checkHr(f->SetEventOnCompletion(target, event.get()), "VFG drain");
            if (wait_for_fence_event({device.Get(), f, event.get(), target, 10000}) != WAIT_OBJECT_0)
                throw std::runtime_error("VFG drain failed");
        };
        wait(fence.Get(), signal());
        for (auto& b : banks) if (b.consume) wait(b.consume.Get(), b.consumeValue);
    }
};

void VfgDmlBackend::configure_dred(uint32_t vendor) {
    if (vendor != 0x1002) return;
    // AMD's compiler may overflow its stack with DRED PageFault tracking enabled.
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
        dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_OFF);
    }
}

VfgDmlBackend::VfgDmlBackend(ID3D12CommandQueue* q, const Config& config, ID3D12Resource* cuts)
    : impl_(std::make_unique<Impl>(q, config, cuts)) {
    try { impl_->initialize(); }
    catch (...) {
        if (!close()) (void)impl_.release(); // Never destroy resources still in use.
        throw;
    }
}
std::unique_ptr<VfgDmlBackend> VfgDmlBackend::try_create(ID3D12CommandQueue* q, const Config& config,
                                                         ID3D12Resource* cuts, std::string& reason) {
    reason.clear();
    try { return std::make_unique<VfgDmlBackend>(q, config, cuts); }
    catch (const std::runtime_error& e) { reason = e.what(); }
    catch (const std::invalid_argument& e) { reason = e.what(); }
    return {};
}
VfgDmlBackend::~VfgDmlBackend() {
    if (!close()) (void)impl_.release();
}
bool VfgDmlBackend::faulted() const noexcept { return !impl_ || impl_->failed; }
VfgDmlBackend::PairStats VfgDmlBackend::last_pair_stats() const noexcept { return impl_ ? impl_->stats : PairStats{}; }
void VfgDmlBackend::synchronize() { if (impl_) impl_->drain(); }
bool VfgDmlBackend::close() noexcept {
    if (!impl_) return true;
    try { synchronize(); }
    catch (const std::exception&) {
        impl_->failed = true;
        if (SUCCEEDED(impl_->device->GetDeviceRemovedReason())) return false;
    }
    impl_.reset();
    return true;
}

std::optional<uint32_t> VfgDmlBackend::try_reserve_bank() noexcept {
    if (faulted()) return {};
    const auto completed = impl_->fence->GetCompletedValue();
    if (completed == UINT64_MAX) { impl_->failed = true; return {}; }
    for (uint32_t i = 0; i < batch_capacity; ++i) {
        auto& b = impl_->banks[i];
        if (b.reserved || !b.complete(completed)) continue;
        b.ticket.reset();
        b.consume.Reset();
        b.consumeValue = 0;
        b.retired = false;
        b.reserved = true;
        return i;
    }
    return {};
}
void VfgDmlBackend::release_reserved_bank(uint32_t i) noexcept {
    if (impl_ && i < batch_capacity) impl_->banks[i].reserved = false;
}

std::optional<FgPairTicket> VfgDmlBackend::submit_pair(const FgPairDesc& pair, unsigned prev, unsigned curr) {
    if (faulted() || pair.discontinuity || !impl_->matches(pair.prevTex) || !impl_->matches(pair.currTex) ||
        (pair.prevTex->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        (pair.currTex->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return {};
    auto& p = *impl_;
    const auto m = pair.effectiveMultiplier;
    const auto count = pair.plan.count ? pair.plan.count : (m >= 2 ? m - 1 : 0);
    if (!count || count > max_pair_subframes || (m && m != count + 1) ||
        pair.cutSlot.value_or(0) >= VfgShotChange::pair_slots) return {};
    std::array<float, max_pair_subframes> times{};
    uint32_t primary = (count + 2) / 2 - 1;
    for (uint32_t i = 0; i < count; ++i) {
        const float t = pair.plan.count ? pair.plan.timesteps[i] : float(i + 1) / float(m);
        if (!(t > 0 && t < 1) || (i && times[i-1] >= t)) return {};
        times[i] = t;
        if (pair.plan.count && (!i || std::abs(t - .5f) <= std::abs(times[primary] - .5f) + 1e-7f)) primary = i;
    }
    const bool mixed = p.config.quality == 3 || (pair.mixedForBudget && count >= 1);
    if (mixed && (!p.high || !p.med)) return {};
    const auto index = pair.reservedBank ? pair.reservedBank : try_reserve_bank();
    if (!index || *index >= batch_capacity || !p.banks[*index].reserved) return {};
    auto& bank = p.banks[*index];
    p.failed = true; // Once queued, failure cannot masquerade as an empty admission.
    bank.reserved = false;
    checkHr(bank.allocator->Reset(), "VFG bank reset");
    bank.prev = pair.prevTex;
    bank.curr = pair.currTex;
    // COMMON inputs and the raw cut SRV promote for read and decay on each Execute.
    if (pair.onStageQueued) pair.onStageQueued();
    const auto start = clock_ns();
    bool highBackboneValid = false, medBackboneValid = false;
    p.stats = {};
    for (uint32_t i = 0; i < count; ++i) {
        const bool useHigh = mixed ? (count > 1 && i == primary) : p.config.quality == 2;
        auto& model = useHigh ? *p.high : *p.med;
        auto& valid = useHigh ? highBackboneValid : medBackboneValid;
        if (!valid) {
            model.backbone(bank, *index);
            valid = true;
            ++(useHigh ? p.stats.highBackboneRuns : p.stats.medBackboneRuns);
        }
        model.generate(bank, {*index, i, pair.cutSlot.value_or(*index), times[i], pair.shotCut}, p.flags.Get());
        bank.ready[i] = p.signal();
    }
    const auto end = clock_ns();
    if (pair.onEnqueued) pair.onEnqueued(end - start, end);
    bank.ticket.emplace(FgPairTicket{++p.nextPair, prev, curr, count + 1, count, *index});
    p.failed = false;
    return bank.ticket;
}

bool VfgDmlBackend::subframe_ready(const FgPairTicket& ticket, uint32_t sub) {
    if (faulted() || ticket.slotParity >= batch_capacity || !sub || sub > ticket.lastSubmittedSub) return false;
    const auto& b = impl_->banks[ticket.slotParity];
    if (b.ticket != ticket || b.retired) return false;
    const auto completed = impl_->fence->GetCompletedValue();
    if (completed == UINT64_MAX) impl_->failed = true;
    return !impl_->failed && completed >= b.ready[sub - 1];
}
void VfgDmlBackend::resolve_subframe(ID3D12GraphicsCommandList* list, const FgPairTicket& ticket,
                                     ID3D12Resource* out, uint32_t sub) {
    if (!list || !subframe_ready(ticket, sub) || !impl_->matches(out)) throw std::invalid_argument("VFG resolve");
    transition(list, out, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(out, impl_->banks[ticket.slotParity].output[sub - 1].Get());
    transition(list, out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
}
void VfgDmlBackend::retire_pair(const FgPairTicket& ticket, ID3D12Fence* consumer, uint64_t value) noexcept {
    if (!impl_ || ticket.slotParity >= batch_capacity) return;
    auto& b = impl_->banks[ticket.slotParity];
    if (b.ticket != ticket || b.retired) return;
    b.consume = consumer;
    b.consumeValue = value;
    b.retired = true;
}
bool VfgDmlBackend::retired_work_complete(const FgPairTicket& ticket) {
    if (faulted() || ticket.slotParity >= batch_capacity) return false;
    const auto& b = impl_->banks[ticket.slotParity];
    const auto completed = impl_->fence->GetCompletedValue();
    return b.ticket == ticket && completed != UINT64_MAX && b.complete(completed);
}
} // namespace nr::fg::vfg
