// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include "vfg_gpu.h"
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nr::fg::vfg {

enum class RifeFlowMode : uint32_t {
    Full = 0,
    Half = 1,
    Auto = 2,
};

struct RifeEngineEntry {
    std::string name;
    std::string profile;
    std::string file;
    std::string sha256;
    std::string flowMode;
    std::string precision;
    std::string tensorPrecision;
    uint32_t width{};
    uint32_t height{};
    uint32_t padWidth{};
    uint32_t padHeight{};
    uint64_t sizeBytes{};
    bool approved{};
};

struct RifeEngineManifest {
    uint32_t schemaVersion{};
    bool fp8Go{};
    std::string policy;
    std::vector<RifeEngineEntry> engines;
};

[[nodiscard]] bool load_rife_manifest(const std::filesystem::path& manifestPath, RifeEngineManifest& out,
    std::string& error);

[[nodiscard]] bool validate_rife_engine_entry(const std::filesystem::path& baseDir, const RifeEngineEntry& entry,
    std::string& error);

class ExclusiveBuildSlot final {
    HANDLE lockFile_{INVALID_HANDLE_VALUE};
    std::filesystem::path path_;
public:
    ExclusiveBuildSlot() = default;
    ~ExclusiveBuildSlot();
    ExclusiveBuildSlot(const ExclusiveBuildSlot&) = delete;
    ExclusiveBuildSlot& operator=(const ExclusiveBuildSlot&) = delete;
    [[nodiscard]] bool try_acquire(const std::filesystem::path& dir, std::string& error);
    void release() noexcept;
    [[nodiscard]] bool acquired() const noexcept { return lockFile_ != INVALID_HANDLE_VALUE; }
};

class RifeTrtBackend final : public IFgBackend, public IRifeGraphHook {
    struct Impl;
    std::unique_ptr<Impl> p_;
    std::string error_;
    bool closeAttempted_{};

public:
    RifeTrtBackend(Gpu& gpu, const Session& session, const std::filesystem::path& rifeDir,
        const std::filesystem::path& trtBinDir, FILE* log = nullptr);
    ~RifeTrtBackend() override;
    RifeTrtBackend(const RifeTrtBackend&) = delete;
    RifeTrtBackend& operator=(const RifeTrtBackend&) = delete;

    const char* name() const noexcept override { return "rife-trt"; }
    unsigned version_tag() const noexcept override { return 0x04260000u; }
    bool faulted() const noexcept override;
    const std::string& last_error() const noexcept { return error_; }
    size_t max_in_flight_pairs() const noexcept override { return presentation_depth; }
    std::optional<uint32_t> try_reserve_bank() noexcept override;
    void release_reserved_bank(uint32_t) noexcept override;

    std::optional<FgPairTicket> submit_pair(const FgPairDesc&, unsigned prevIndex, unsigned currIndex) override;
    bool subframe_ready(const FgPairTicket&, uint32_t sub) override;
    bool retired_work_complete(const FgPairTicket&) override;
    void resolve_subframe(ID3D12GraphicsCommandList*, const FgPairTicket&, ID3D12Resource* outTex, uint32_t sub) override;
    void retire_pair(const FgPairTicket&, ID3D12Fence* consumeFence = nullptr, uint64_t consumeValue = 0) noexcept override;
    void synchronize() override;
    bool close() noexcept override;

    IRifeGraphHook* rife_graph_hook() noexcept override { return this; }
    bool supports_cuda_graph() const noexcept override;
    bool capture_pair_graph(size_t bank, uint32_t subIndex, float timestep, void* stream) override;
    bool replay_pair_graph(size_t bank, uint32_t subIndex, float timestep, void* stream) override;

    [[nodiscard]] std::string active_flow_mode() const;
    [[nodiscard]] double last_cuda_event_ms() const noexcept;
    [[nodiscard]] double last_cpu_submit_ms() const noexcept;
    [[nodiscard]] double last_stage_ms() const noexcept;
    [[nodiscard]] int stream_priority() const noexcept;
    void force_close_failure_for_test() noexcept;
};

} // namespace nr::fg::vfg
