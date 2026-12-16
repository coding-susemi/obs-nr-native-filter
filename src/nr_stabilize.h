// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "nr_core.h"
#include <filesystem>
#include <d3d12.h>
#include <wrl/client.h>
#include <span>

namespace nr {
struct NrTemporalFrame {
    NrList* list;
    ID3D12Resource *base,*raw,*motion;
    bool reset,hdr;
    double intervalMs;
    const Settings& settings;
};
class NrTemporal {
    Extent size_,low_;
    NrKernel temporal_,hold_;
    std::optional<NrKernel> reduce_;
    NrImage lowResidual_,lowGuide_,filtered_;
    struct History { NrImage residual,guide,held,luma; };
    History history_[2];
    UINT index_=0;
    std::optional<NrTemporalTier> previous_;
    bool held_=false;
public:
    // Optional reducer is staged alongside the plugin. Absence selects Flow.
    NrTemporal(ID3D12Device*,Extent,const std::filesystem::path& reducer);
    NrTemporalTier effective(NrTemporalTier) const;
    // Inputs SRV, result UAV. Return result to UAV after reading.
    ID3D12Resource* record(const NrTemporalFrame&);
};

class NrReuse {
    Extent size_;
    NrKernel compose_,warp_;
    NrImage keySource_,keyOutput_,displacement_[2],motion_;
public:
    NrReuse(ID3D12Device*,Extent);
    void store(NrList*,ID3D12Resource* source,ID3D12Resource* output);
    // A warp writes slot 0; the following inference chains through it into slot 1.
    ID3D12Resource* compose(NrList*,ID3D12Resource* flow,bool chain);
    void warp(NrList*,ID3D12Resource* source,ID3D12Resource* output);
};
struct StabilizeConstants {
    uint32_t width, height;
    float temporalStrength;
    float holdStrength;
    float holdTolerance;
    uint32_t hasHistory;
    uint32_t pad0{0}, pad1{0};
};
static_assert(sizeof(StabilizeConstants) == 32);

class D3D12StabilizePass final {
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
public:
    D3D12StabilizePass(ID3D12Device*, std::span<const std::byte> shader);
    bool record(ID3D12GraphicsCommandList* cmd, ID3D12DescriptorHeap* heap, Extent size,
        const StabilizeSettings& settings, bool hasHistory,
        ID3D12Resource* curOrig, ID3D12Resource* curNr, ID3D12Resource* motion,
        ID3D12Resource* prevOrig, ID3D12Resource* prevTemporal, ID3D12Resource* prevHold,
        ID3D12Resource* outHold, ID3D12Resource* outTemporal, ID3D12Resource* outOrig);
};
}
