// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_dlssg_admission.h"
#include <d3d12.h>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace nr::fg::vfg {

struct DlssgEvalDesc {
    ID3D12Resource* color{};
    ID3D12Resource* motion{};
    ID3D12Resource* depth{};
    ID3D12Resource* output{};
    ID3D12Resource* disable{};
    uint64_t frameId{};
    uint32_t count{1};
    uint32_t index{1};
    bool reset{};
};

class VfgDlssgRuntime final {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    explicit VfgDlssgRuntime(FILE* log = nullptr);
    ~VfgDlssgRuntime();
    VfgDlssgRuntime(const VfgDlssgRuntime&) = delete;
    VfgDlssgRuntime& operator=(const VfgDlssgRuntime&) = delete;

    // Admits the BYO external nvngx_dlssg.dll, initializes NGX D3D12 via the
    // active driver _nvngx.dll with PathListInfo pinned to that DLL's directory,
    // and queries DLSSG.MultiFrameCountMax. Returns 0 on refusal/failure.
    uint32_t open(ID3D12Device* device, std::wstring_view dlssgDllPath, std::string& reason);

    // Creates the offscreen DLSS-G feature on the caller's open command list.
    bool create(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
        DXGI_FORMAT format, std::string& reason);

    // Records NVSDK_NGX_D3D12_EvaluateFeature with MvecScaleX/Y = (-1/W, -1/H).
    bool evaluate(ID3D12GraphicsCommandList* list, const DlssgEvalDesc& eval);

    uint32_t max_generated() const noexcept;
    const std::wstring& admitted_path() const noexcept;
    bool close() noexcept;
};

} // namespace nr::fg::vfg
