// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_backend.h"
#include "anr_guides.h"
#include <cstdio>
#include <memory>
#include <string>

namespace nr::fg::vfg {

class Gpu;

class VfgDlssgBackend final : public IFgBackend {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool faulted_{true};
    bool close_impl();
public:
    struct Config {
        ID3D12Device* device{};
        ID3D12CommandQueue* queue{};
        Gpu* gpu{}; // Optional: marks presenter input slots read on submit_pair.
        FILE* log{};
        Extent size{};
        DXGI_FORMAT format{DXGI_FORMAT_R8G8B8A8_UNORM};
        uint64_t generation{1};
        uint64_t frameIntervalNs{default_frame_interval_ns};
        std::wstring dlssgDllPath;
    };

    static constexpr bool supports_vendor(uint32_t vendorId) noexcept { return vendorId == 0x10deu; }
    static constexpr bool supports_format(DXGI_FORMAT format) noexcept
    {
        return format == DXGI_FORMAT_R8G8B8A8_UNORM ||
               format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               format == DXGI_FORMAT_R10G10B10A2_UNORM;
    }

    VfgDlssgBackend();
    ~VfgDlssgBackend() override;
    VfgDlssgBackend(const VfgDlssgBackend&) = delete;
    VfgDlssgBackend& operator=(const VfgDlssgBackend&) = delete;

    static std::unique_ptr<VfgDlssgBackend> try_create(const Config& config, std::string& reason,
        std::unique_ptr<IAnrGuideProvider> localGuides = nullptr);

    const char* name() const noexcept override { return "NVIDIA DLSS-G"; }
    unsigned version_tag() const noexcept override { return 310u; }
    bool faulted() const noexcept override { return faulted_; }
    uint32_t multiplier_limit() const noexcept;
    const std::wstring& admitted_dll_path() const noexcept;
    SharedGuideStats guide_stats() const noexcept;

    size_t max_in_flight_pairs() const noexcept override { return 1; }
    std::optional<uint32_t> try_reserve_bank() noexcept override;
    void release_reserved_bank(uint32_t bank) noexcept override;
    std::optional<FgPairTicket> submit_pair(const FgPairDesc&, unsigned prevIndex, unsigned currIndex) override;
    bool subframe_ready(const FgPairTicket&, uint32_t sub) override;
    void resolve_subframe(ID3D12GraphicsCommandList*, const FgPairTicket&, ID3D12Resource* outTex,
        uint32_t sub) override;
    void retire_pair(const FgPairTicket&, ID3D12Fence* consumeFence = nullptr, uint64_t consumeValue = 0) noexcept override;
    bool retired_work_complete(const FgPairTicket&) override;
    void synchronize() override;
    bool close() noexcept override;
};

} // namespace nr::fg::vfg
