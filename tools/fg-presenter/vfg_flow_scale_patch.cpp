// SPDX-License-Identifier: GPL-3.0-only
// Based on Veyra 2.2.5 VfgFlowScalePatch. Only the loaded High model is affected.
#include "vfg_flow_scale_patch.h"
#include "vfg_ampere_compat.h"
#include <bcrypt.h>
#include <array>
#include <cstring>
#include <format>
#include <mutex>

namespace nr::fg::vfg {
VfgFileLease verified_vfg_file(const std::filesystem::path& path)
{
    VfgFileLease empty(nullptr, CloseHandle);
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return empty;
    VfgFileLease lease(file, CloseHandle);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart != static_cast<LONGLONG>(VfgAmpereCompat::knownSize))
        return empty;
    VfgFileLease mapping(CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
    if (!mapping) return empty;
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> data(
        MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0), UnmapViewOfFile);
    std::array<UCHAR, 32> hash{};
    if (!data || BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(data.get()),
        static_cast<ULONG>(size.QuadPart), hash.data(), static_cast<ULONG>(hash.size())) != 0) return empty;
    std::string digest;
    for (const auto byte : hash) digest += std::format("{:02X}", byte);
    if (digest != VfgAmpereCompat::knownSha256) return empty;
    return lease;
}

namespace {
std::mutex flowMutex;
bool poisoned{};
constexpr uint32_t original = 540;
constexpr size_t instructionOffset = 0x25019;

bool change(uint8_t* address, uint32_t expected, uint32_t value) noexcept
{
    DWORD prior{}, ignored{};
    if (std::memcmp(address, &expected, sizeof(expected)) ||
        !VirtualProtect(address, sizeof(value), PAGE_EXECUTE_READWRITE, &prior)) return false;
    std::memcpy(address, &value, sizeof(value));
    bool restored = false;
    for (int attempt = 0; attempt < 3 && !restored; ++attempt)
        restored = VirtualProtect(address, sizeof(value), prior, &ignored) != FALSE;
    if (!FlushInstructionCache(GetCurrentProcess(), address - 4, 8) || !restored ||
        std::memcmp(address, &value, sizeof(value))) poisoned = true;
    return !poisoned;
}
}

struct VfgFlowScalePatch::State {
    HMODULE module{};
    uint8_t* immediate{};
    uint32_t resolution{};
    ~State() { if (module) FreeLibrary(module); }
};

std::shared_ptr<VfgFlowScalePatch::State> VfgFlowScalePatch::active;

bool VfgFlowScalePatch::apply(HMODULE dll, uint32_t resolution)
{
    if (!resolution) resolution = original;
    if (resolution != original && resolution != 480 && resolution != 448 && resolution != 416 &&
        resolution != 384) return false;
    std::lock_guard lock(flowMutex);
    if (poisoned || !dll) return false;
    if (active) {
        if (active->module != dll || active->resolution != resolution) return false;
        state_ = active;
        return true;
    }
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(dll, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size() || !verified_vfg_file(path.data())) return false;
    auto* base = reinterpret_cast<uint8_t*>(dll);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 4096) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || instructionOffset + 8 > nt->OptionalHeader.SizeOfImage) return false;
    constexpr uint8_t expected[]{0xc7, 0x44, 0x24, 0x54, 0x1c, 0x02, 0, 0};
    auto* instruction = base + instructionOffset;
    if (std::memcmp(instruction, expected, sizeof(expected))) return false;
    auto state = std::make_shared<State>();
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(dll), &state->module)) return false;
    state->immediate = instruction + 4;
    state->resolution = resolution;
    if (resolution != original && !change(state->immediate, original, resolution)) {
        if (poisoned) active = state;
        return false;
    }
    state_ = active = std::move(state);
    return true;
}

VfgFlowScalePatch::~VfgFlowScalePatch() { reset(); }
bool VfgFlowScalePatch::restoreUncertain() noexcept
{
    std::lock_guard lock(flowMutex);
    return poisoned;
}
bool VfgFlowScalePatch::reset() noexcept
{
    std::lock_guard lock(flowMutex);
    if (!state_) return !poisoned;
    if (state_.use_count() == 2 && state_->resolution != original &&
        !change(state_->immediate, state_->resolution, original)) poisoned = true;
    state_.reset();
    if (!poisoned && active.use_count() == 1) active.reset();
    return !poisoned;
}
} // namespace nr::fg::vfg
