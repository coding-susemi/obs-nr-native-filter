// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include <filesystem>
#include <memory>

namespace nr::fg::vfg {
class VfgDmlBackend final : public IFgBackend {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    struct Config {
        std::filesystem::path runtimeDirectory, model;
        uint32_t width{}, height{};
        DXGI_FORMAT format{DXGI_FORMAT_R8G8B8A8_UNORM};
        uint32_t quality{2}, flowResolution{540};
        bool allowBudgetMix{}; // Preload Medium alongside High for per-pair mixedForBudget.
        bool enableGraphReplay{true}; // Capture fixed DirectML graphs once at init and replay per frame.
    };
    struct PairStats { uint32_t highBackboneRuns{}, medBackboneRuns{}; };
    struct RefCounts {
        uint32_t queueRefs{};
        uint32_t dmlDeviceRefs{};
        uint32_t maxBankAllocatorRefs{};
        uint32_t maxTensorRefs{};
        uint32_t staticAllocatorRefs{};
        uint32_t activeBanks{};
        uint64_t totalPairSubmissions{};
        uint64_t graphReplayRuns{};
        uint64_t plainOrtRuns{};
        uint64_t staticHlslReplays{};
    };
    static constexpr bool supports_vendor(uint32_t id) { return id == 0x1002 || id == 0x10de; }
    // DRED policy only applies to devices created AFTER this call.
    static void configure_dred(uint32_t vendor);
    // The presenter owns the direct queue. Inputs and predicate must be ordered on
    // it before submit_pair; all are returned to COMMON. Null predicate means no cut.
    VfgDmlBackend(ID3D12CommandQueue*, const Config&, ID3D12Resource* cutFlags = nullptr);
    static std::unique_ptr<VfgDmlBackend> try_create(ID3D12CommandQueue*, const Config&,
        ID3D12Resource* cutFlags, std::string& reason);
    ~VfgDmlBackend() override;
    const char* name() const noexcept override { return "VFG DirectML"; }
    unsigned version_tag() const noexcept override { return 226; }
    bool faulted() const noexcept override;
    bool graph_replay_active() const noexcept;
    size_t max_in_flight_pairs() const noexcept override { return presentation_depth; }
    std::optional<uint32_t> try_reserve_bank() noexcept override;
    void release_reserved_bank(uint32_t) noexcept override;
    std::optional<FgPairTicket> submit_pair(const FgPairDesc&, unsigned, unsigned) override;
    bool subframe_ready(const FgPairTicket&, uint32_t) override;
    void resolve_subframe(ID3D12GraphicsCommandList*, const FgPairTicket&, ID3D12Resource*, uint32_t) override;
    void retire_pair(const FgPairTicket&, ID3D12Fence* = nullptr, uint64_t = 0) noexcept override;
    bool retired_work_complete(const FgPairTicket&) override;
    PairStats last_pair_stats() const noexcept;
    RefCounts ref_counts() const noexcept;
    void synchronize() override;
    bool close() noexcept override;
};
} // namespace nr::fg::vfg
