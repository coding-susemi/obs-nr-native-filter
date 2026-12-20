// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <string_view>
#include <utility>

namespace nr::fg::vfg::dlssg {

struct PinnedFile {
    HANDLE handle{INVALID_HANDLE_VALUE};
    PinnedFile() = default;
    explicit PinnedFile(HANDLE h) noexcept : handle(h) {}
    ~PinnedFile() { reset(); }
    PinnedFile(const PinnedFile&) = delete;
    PinnedFile& operator=(const PinnedFile&) = delete;
    PinnedFile(PinnedFile&& other) noexcept : handle(std::exchange(other.handle, INVALID_HANDLE_VALUE)) {}
    PinnedFile& operator=(PinnedFile&& other) noexcept
    {
        if (this != &other) reset(std::exchange(other.handle, INVALID_HANDLE_VALUE));
        return *this;
    }
    bool valid() const noexcept { return handle && handle != INVALID_HANDLE_VALUE; }
    void reset(HANDLE next = INVALID_HANDLE_VALUE) noexcept
    {
        if (valid()) CloseHandle(handle);
        handle = next;
    }
};

struct AdmissionResult {
    bool accepted{};
    std::wstring canonicalPath;
    std::string reason;
    PinnedFile pinned;
};

// TOCTOU-pinned validation of a BYO external nvngx_dlssg.dll:
// regular non-reparse file, leaf filename nvngx_dlssg.dll, non-DriverStore,
// valid PE64 headers, and WinVerifyTrust Authenticode signed by "NVIDIA Corporation".
AdmissionResult validate_dlssg_dll(std::wstring_view path) noexcept;

// Resolves a valid BYO external nvngx_dlssg.dll in priority order:
// 1. explicit customPath (if non-empty)
// 2. OBS_NR_DLSSG_DLL env var
// 3. Veyra versioned/app experimental & dlssg-lite paths
// 4. ProgramFiles Veyra-NRVideo experimental path
std::wstring find_dlssg_dll_path(std::wstring_view customPath = {}) noexcept;

} // namespace nr::fg::vfg::dlssg
