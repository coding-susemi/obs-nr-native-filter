// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <span>

namespace nr::fg::vfg {

// Post-FG detail anti-flicker: suppresses moving high-frequency brightness and
// blur pumping on generated frames across SDR (sRGB), scRGB (FP16), and HDR10
// (ST.2084 PQ) via 3 compute passes:
//   Pass 0 (ReduceReal): 16x16 linear luminance + perceptual motion diff grid.
//   Pass 1 (UsmReduce):  18x18 TGSM motion-gated 3x3 cross USM + gen reduction.
//   Pass 2 (Conserve):   Jensen linear luminance conservation (maxGain <= 1.35).
// Present-sink XeFG never applies anti-flicker.
class VfgAntiFlicker final {
public:
    enum class OutputMode : uint32_t { Sdr = 0, ScRgb = 1, Hdr10Pq = 2 };
    enum class Backend : uint8_t { CudaVfg, Rife, DmlVfg, XeFg };

    static constexpr float default_usm_strength = 0.80f;
    static constexpr float default_max_gain = 1.35f;
    static constexpr float max_allowed_gain = 1.35f;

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

    struct Config {
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        uint32_t width{};
        uint32_t height{};
        OutputMode outputMode{OutputMode::Sdr};
        uint32_t generatedCount{};
        Backend backend{Backend::CudaVfg};
        float usmStrength{default_usm_strength};
        float maxGain{default_max_gain};
    };

    struct Resources {
        std::array<ID3D12Resource*, 2> real{};
        std::span<ID3D12Resource* const> generated{};
        std::array<ID3D12Resource*, 2> disableFlags{};
        std::array<uint64_t, 2> disableFlagOffsets{};
    };

    struct ComposeRequest {
        uint32_t slot{};
        ID3D12Resource* generated{};
        uint32_t parity{};
        float interpT{0.5f};
        ID3D12Resource* predicationBuffer{};
        uint64_t predicationOffset{};
        ID3D12Resource* disableFlag{};
    };

    VfgAntiFlicker() = default;
    ~VfgAntiFlicker() = default;
    VfgAntiFlicker(const VfgAntiFlicker&) = delete;
    VfgAntiFlicker& operator=(const VfgAntiFlicker&) = delete;

    // Returns false and leaves the pass cleanly bypassed on XeFG or invalid input.
    bool initialize(ID3D12Device* device, const Config& config);
    bool bind_resources(ID3D12Device* device, const Resources& resources);

    // Reduces real[parity] into realLow_[parity] (plus motion diff against 1-parity).
    // External resources enter and leave in D3D12_RESOURCE_STATE_COMMON.
    void record_real(ID3D12GraphicsCommandList* cmd, uint32_t parity, bool reset);

    // Applies USM + linear luminance conservation onto request.generated.
    // Safely bypasses without modifying generated when inactive, unbound, missing
    // real history, predicated off (cutFlags != 0), or disableFlag != 0.
    void compose(ID3D12GraphicsCommandList* cmd, const ComposeRequest& request);

    void reset_history() noexcept { realValid_ = {false, false}; }

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool ready() const noexcept { return active_ && viewsBound_; }
    [[nodiscard]] bool history_ready() const noexcept { return realValid_[0] && realValid_[1]; }
    [[nodiscard]] float max_gain() const noexcept { return maxGain_; }

    static uint64_t estimated_vram_bytes(const Config& config) noexcept;

private:
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct Pass {
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> pso;
        ComPtr<ID3D12DescriptorHeap> heap;
        UINT stride{};
        UINT constants{8};
    };

    void clear_state() noexcept;
    void transition_internal(ID3D12GraphicsCommandList* cmd, size_t idx, ID3D12Resource* res,
        D3D12_RESOURCE_STATES target);

    bool active_{};
    bool viewsBound_{};
    uint32_t width_{}, height_{}, gridW_{}, gridH_{};
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    OutputMode outputMode_{OutputMode::Sdr};
    uint32_t generatedCount_{};
    float usmStrength_{default_usm_strength};
    float maxGain_{default_max_gain};

    std::array<ID3D12Resource*, 2> real_{};
    std::array<bool, 2> realValid_{};

    std::array<ComPtr<ID3D12Resource>, 2> realLow_;
    ComPtr<ID3D12Resource> genLow_;
    ComPtr<ID3D12Resource> scratch_;
    ComPtr<ID3D12Resource> zeroFlag_;
    std::array<D3D12_RESOURCE_STATES, 4> internalStates_{};

    Pass reduceRealPass_;
    Pass usmReducePass_;
    Pass conservePass_;
};

} // namespace nr::fg::vfg
