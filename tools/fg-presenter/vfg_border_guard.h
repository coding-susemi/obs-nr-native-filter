// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace nr::fg::vfg {

// Post-FG 4-band screen-edge repair + self-contained FastFlow:
// forward-splats single-frame content entering or leaving at the four screen
// borders while leaving interior pixels bit-identical across SDR (sRGB),
// scRGB (FP16), and HDR10 (ST.2084 PQ).
//
// Backend & flow policy:
//   - CudaVfg, DmlVfg and Rife resolve to presenter-owned UAVs.
//   - XeFg owns the present sink and cannot use this post-pass.
//   - When NR-owned optical flow is unavailable (FlowRouting::NrUnavailable),
//     strictly bypasses without launching local OFA or FastFlow.
class VfgBorderGuard final {
public:
    enum class OutputMode : uint32_t { Sdr = 0, ScRgb = 1, Hdr10Pq = 2 };
    enum class Backend : uint8_t { CudaVfg, Rife, DmlVfg, XeFg };
    enum class FlowDecision : uint8_t { Bypass, UseSharedFlow, UseFastFlow };

    static constexpr uint32_t counter_count = 9; // [0..3] changedPx, [4..7] maxDepth, [8] skippedCut
    using Counters = std::array<uint32_t, counter_count>;

    static constexpr bool supports_backend(Backend backend) noexcept
    {
        switch (backend) {
        case Backend::CudaVfg:
        case Backend::Rife:
        case Backend::DmlVfg:
            return true;
        case Backend::XeFg:
            return false;
        }
        return false;
    }

    static constexpr FlowDecision decide_flow(Backend backend, const ImportedFlow& flow,
        bool hasExternalFlow) noexcept
    {
        if (!supports_backend(backend)) return FlowDecision::Bypass;
        switch (flow_routing(flow)) {
        case FlowRouting::Shared:
            return FlowDecision::UseSharedFlow;
        case FlowRouting::NrUnavailable:
            return FlowDecision::Bypass;
        case FlowRouting::LocalFallback:
            return hasExternalFlow ? FlowDecision::UseSharedFlow : FlowDecision::UseFastFlow;
        }
        return FlowDecision::Bypass;
    }

    struct Config {
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        uint32_t width{};
        uint32_t height{};
        uint32_t confWidth{};
        uint32_t confHeight{};
        OutputMode outputMode{OutputMode::Sdr};
        uint32_t generatedCount{};
        Backend backend{Backend::CudaVfg};
        bool useOwnFastFlow{false};
    };

    struct Resources {
        ID3D12Resource* baseFlow{};
        ID3D12Resource* confidence{}; // optional for a sanitized NR motion texture
        std::array<ID3D12Resource*, 2> real{};
        std::span<ID3D12Resource* const> generated{};
        std::array<ID3D12Resource*, 2> disableFlags{};
        std::array<uint64_t, 2> disableFlagOffsets{};
    };

    struct FlowInput {
        uint32_t parity{};
        bool haveFlow{false};
        bool reset{false};
        ImportedFlow importedFlow{};
    };

    struct ComposeRequest {
        uint32_t slot{};
        ID3D12Resource* generated{};
        uint32_t parity{};
        float interpT{0.5f};
        ID3D12Resource* predicationBuffer{};
        uint64_t predicationOffset{};
        ID3D12Resource* disableFlag{};
        ID3D12Fence* fence{};
    };

    VfgBorderGuard() = default;
    ~VfgBorderGuard();
    VfgBorderGuard(const VfgBorderGuard&) = delete;
    VfgBorderGuard& operator=(const VfgBorderGuard&) = delete;

    // Returns false and stays cleanly bypassed on XeFg, missing typed
    // UAV load support, or invalid dimensions.
    bool initialize(ID3D12Device* device, const Config& config);
    bool bind_resources(ID3D12Device* device, const Resources& resources);

    // Captures external/shared flow + confidence into borderFlow_[parity] and
    // builds extrapolated edge velocities. Enforces FlowRouting unconditionally
    // (strictly bypasses and invalidates flow history on NrUnavailable).
    // External resources enter/leave COMMON.
    void record_flow(ID3D12GraphicsCommandList* cmd, const FlowInput& input);

    // Direct-queue border-only motion estimation when BorderGuard is the sole
    // consumer. Enforces FlowRouting unconditionally (strictly bypasses and
    // invalidates luma/flow history whenever FastFlow is not permitted).
    void record_fast_flow(ID3D12GraphicsCommandList* cmd, const FlowInput& input);

    // Repairs the 4 border bands in-place on request.generated. Interior pixels
    // outside the 4 bands are never dispatched or touched.
    void compose(ID3D12GraphicsCommandList* cmd, const ComposeRequest& request);

    void submitted(uint64_t fenceValue) noexcept;
    std::optional<Counters> collect(ID3D12Fence* fence) noexcept;
    void reset_history() noexcept { flowValid_ = {false, false}; lumaValid_ = {false, false}; }

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool ready() const noexcept { return active_ && viewsBound_; }
    [[nodiscard]] bool uses_own_fast_flow() const noexcept { return ownFastFlow_; }
    [[nodiscard]] bool flow_ready(uint32_t parity) const noexcept { return flowValid_[parity & 1u]; }
    [[nodiscard]] uint32_t band_width() const noexcept { return bandW_; }
    [[nodiscard]] uint32_t band_height() const noexcept { return bandH_; }

    static uint32_t compute_band_width(uint32_t width) noexcept;
    static uint32_t compute_band_height(uint32_t height) noexcept;
    static uint64_t estimated_vram_bytes(const Config& config) noexcept;

private:
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    static constexpr uint32_t diagnostic_slots = 16;

    struct Pass {
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> pso;
        ComPtr<ID3D12DescriptorHeap> heap;
        UINT stride{};
        UINT constants{};
    };

    struct DiagnosticSample {
        uint64_t fence{};
        bool valid{};
    };

    void clear_state() noexcept;
    void transition_internal(ID3D12GraphicsCommandList* cmd, size_t idx, ID3D12Resource* res,
        D3D12_RESOURCE_STATES target);
    void dispatch_edge_vel(ID3D12GraphicsCommandList* cmd, uint32_t parity);

    bool active_{};
    bool viewsBound_{};
    bool ownFastFlow_{};
    Backend backend_{Backend::CudaVfg};
    OutputMode outputMode_{OutputMode::Sdr};
    uint32_t width_{}, height_{}, histW_{}, histH_{}, coarseW_{}, coarseH_{};
    uint32_t flowW_{}, flowH_{}, confW_{}, confH_{}, bandW_{}, bandH_{}, maxDim_{};
    uint32_t generatedCount_{};

    ID3D12Resource* baseFlow_{};
    ID3D12Resource* confTex_{};
    std::array<ID3D12Resource*, 2> real_{};
    std::array<bool, 2> flowValid_{};
    std::array<bool, 2> lumaValid_{};

    std::array<ComPtr<ID3D12Resource>, 2> fastLuma_;
    std::array<ComPtr<ID3D12Resource>, 2> coarseLuma_;
    ComPtr<ID3D12Resource> coarseFwd_;
    ComPtr<ID3D12Resource> coarseBwd_;
    ComPtr<ID3D12Resource> borderFlowRaw_;
    std::array<ComPtr<ID3D12Resource>, 2> borderFlow_;
    ComPtr<ID3D12Resource> edgeVelRaw_;
    ComPtr<ID3D12Resource> edgeVel_;
    ComPtr<ID3D12Resource> splat_;
    ComPtr<ID3D12Resource> diagCounters_;
    ComPtr<ID3D12Resource> diagnostics_;
    const uint8_t* diagnosticsMapped_{};
    ComPtr<ID3D12Resource> zeroFlag_;
    ComPtr<ID3D12DescriptorHeap> cpuClearHeap_;
    UINT cpuClearStride_{};
    std::array<D3D12_RESOURCE_STATES, 13> internalStates_{};

    Pass historyPass_;
    Pass fastLumaPass_;
    Pass fastFlowPass_;
    Pass edgeVelPass_;
    Pass splatPass_;
    Pass resolvePass_;

    std::array<DiagnosticSample, diagnostic_slots> samples_{};
    uint32_t sampleRead_{}, sampleWrite_{}, sampleCount_{};
    bool sampleRecorded_{};
};

} // namespace nr::fg::vfg
