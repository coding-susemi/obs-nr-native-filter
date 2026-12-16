// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace nr::fg::vfg {
// Hold a read-only file lease from identity verification through module load.
using VfgFileLease = std::unique_ptr<void, decltype(&CloseHandle)>;
VfgFileLease verified_vfg_file(const std::filesystem::path&);

class VfgFlowScalePatch {
    struct State;
    static std::shared_ptr<State> active;
    std::shared_ptr<State> state_;
public:
    VfgFlowScalePatch() = default;
    ~VfgFlowScalePatch();
    VfgFlowScalePatch(const VfgFlowScalePatch&) = delete;
    VfgFlowScalePatch& operator=(const VfgFlowScalePatch&) = delete;
    bool apply(HMODULE, uint32_t);
    bool reset() noexcept;
    static bool restoreUncertain() noexcept;
};
} // namespace nr::fg::vfg
