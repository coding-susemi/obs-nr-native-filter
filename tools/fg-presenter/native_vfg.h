// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include "vfg_gpu.h"
#include <filesystem>
#include <memory>

namespace nr::fg::vfg {
class NativeVfg final : public IFgBackend {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    NativeVfg(const std::filesystem::path& runtimeDir, Gpu& gpu, const Session& session,
        bool gpuShotChange = false, const std::function<void()>& beat = {});
    ~NativeVfg() override;
    NativeVfg(const NativeVfg&) = delete;
    NativeVfg& operator=(const NativeVfg&) = delete;
    const char* name() const noexcept override { return "nvidia-vfg-native"; }
    unsigned version_tag() const noexcept override;
    bool faulted() const noexcept override;
    std::optional<uint32_t> try_reserve_bank() noexcept override;
    void release_reserved_bank(uint32_t) noexcept override;
    int64_t cuda_run_start_100ns() const noexcept;
    std::array<unsigned, 3> last_mode_runs() const noexcept;
    std::optional<FgPairTicket> submit_pair(const FgPairDesc&, unsigned prevIndex, unsigned currIndex) override;
    bool subframe_ready(const FgPairTicket&, uint32_t sub) override;
    bool retired_work_complete(const FgPairTicket&) override;
    void resolve_subframe(ID3D12GraphicsCommandList*, const FgPairTicket&, ID3D12Resource*, uint32_t sub) override;
    size_t max_in_flight_pairs() const noexcept override { return presentation_depth; }
    void retire_pair(const FgPairTicket&, ID3D12Fence* consumeFence = nullptr, uint64_t consumeValue = 0) noexcept override;
    void synchronize() override;
};
} // namespace nr::fg::vfg
