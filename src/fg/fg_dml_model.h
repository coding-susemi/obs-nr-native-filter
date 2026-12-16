// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <filesystem>

namespace nr::fg::vfg {
inline std::filesystem::path find_dml_model(const std::filesystem::path& root)
{
    // Prefer the installer layout. Veyra shares the model with its CUDA runtime.
    constexpr auto name = L"nvVFXVideoFrameGeneration.dll";
    std::error_code ec;
    auto model = root / name;
    if (std::filesystem::is_regular_file(model, ec)) return model;
    model = (root / L".." / L"nvidia-vfg" / name).lexically_normal();
    if (std::filesystem::is_regular_file(model, ec)) return model;
    return {};
}
} // namespace nr::fg::vfg
