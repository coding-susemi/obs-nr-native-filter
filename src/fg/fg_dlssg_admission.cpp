// SPDX-License-Identifier: GPL-3.0-only
#include "fg_dlssg_admission.h"
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <vector>

namespace nr::fg::vfg::dlssg {
namespace {
namespace fs = std::filesystem;

constexpr uint64_t max_dll_bytes = 64ull * 1024ull * 1024ull;

std::wstring to_lower_ascii(std::wstring_view input)
{
    std::wstring out;
    out.reserve(input.size());
    for (wchar_t ch : input)
        out.push_back(static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch))));
    return out;
}

std::wstring normalize_final_path(std::wstring path)
{
    constexpr std::wstring_view uncPrefix = L"\\\\?\\UNC\\";
    constexpr std::wstring_view extPrefix = L"\\\\?\\";
    if (path.size() > uncPrefix.size() && path.compare(0, uncPrefix.size(), uncPrefix) == 0) {
        return L"\\\\" + path.substr(uncPrefix.size());
    }
    if (path.size() > extPrefix.size() && path.compare(0, extPrefix.size(), extPrefix) == 0) {
        return path.substr(extPrefix.size());
    }
    return path;
}

bool has_valid_pe64_header(HANDLE file) noexcept
{
    std::array<unsigned char, 4096> header{};
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) return false;
    DWORD readBytes = 0;
    if (!ReadFile(file, header.data(), static_cast<DWORD>(header.size()), &readBytes, nullptr))
        return false;
    if (readBytes < sizeof(IMAGE_DOS_HEADER)) return false;
    IMAGE_DOS_HEADER dos{};
    std::memcpy(&dos, header.data(), sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) return false;
    const auto ntOffset = static_cast<size_t>(dos.e_lfanew);
    if (ntOffset > readBytes || readBytes - ntOffset < sizeof(IMAGE_NT_HEADERS64)) return false;
    IMAGE_NT_HEADERS64 nt{};
    std::memcpy(&nt, header.data() + ntOffset, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return false;
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    if ((nt.FileHeader.Characteristics & IMAGE_FILE_DLL) == 0) return false;
    return true;
}

bool verify_nvidia_authenticode(const std::wstring& path, HANDLE file, std::string& reason) noexcept
{
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path.c_str();
    fileInfo.hFile = file;

    WINTRUST_DATA trust{};
    trust.cbStruct = sizeof(trust);
    trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_NONE;
    trust.dwUnionChoice = WTD_CHOICE_FILE;
    trust.pFile = &fileInfo;
    trust.dwStateAction = WTD_STATEACTION_VERIFY;
    trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = WinVerifyTrust(nullptr, &action, &trust);
    std::array<wchar_t, 256> subject{};
    if (status == ERROR_SUCCESS) {
        const auto* provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
        const auto* signer = provider
            ? WTHelperGetProvSignerFromChain(const_cast<CRYPT_PROVIDER_DATA*>(provider), 0, FALSE, 0)
            : nullptr;
        if (signer && signer->csCertChain && signer->pasCertChain && signer->pasCertChain[0].pCert) {
            CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0,
                nullptr, subject.data(), static_cast<DWORD>(subject.size()));
        }
    }
    trust.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)WinVerifyTrust(nullptr, &action, &trust);

    if (status != ERROR_SUCCESS) {
        reason = "signature_untrusted";
        return false;
    }
    if (std::wstring_view(subject.data()) != L"NVIDIA Corporation") {
        reason = "signer_not_nvidia";
        return false;
    }
    return true;
}

using VersionTriple = std::array<uint32_t, 3>;
std::optional<VersionTriple> parse_version_dir(std::wstring_view name) noexcept
{
    VersionTriple out{};
    size_t i = 0;
    for (size_t part = 0; part < out.size(); ++part) {
        const auto begin = i;
        uint64_t value = 0;
        while (i < name.size() && name[i] >= L'0' && name[i] <= L'9') {
            if (i - begin >= 9) return std::nullopt;
            value = value * 10 + static_cast<uint64_t>(name[i] - L'0');
            ++i;
        }
        if (i == begin) return std::nullopt;
        out[part] = static_cast<uint32_t>(value);
        if (part + 1 < out.size() && (i >= name.size() || name[i++] != L'.')) return std::nullopt;
    }
    return i == name.size() ? std::optional<VersionTriple>(out) : std::nullopt;
}

std::wstring env_var(const wchar_t* name) noexcept
{
    try {
        wchar_t buf[4096]{};
        const DWORD n = GetEnvironmentVariableW(name, buf, ARRAYSIZE(buf));
        if (!n || n >= ARRAYSIZE(buf)) return {};
        return std::wstring(buf, n);
    } catch (...) {
        return {};
    }
}
} // namespace

AdmissionResult validate_dlssg_dll(std::wstring_view rawPath) noexcept
{
    AdmissionResult res{};
    try {
        if (rawPath.empty()) {
            res.reason = "empty_path";
            return res;
        }
        if (rawPath.find(L'"') != std::wstring_view::npos) {
            res.reason = "invalid_chars";
            return res;
        }
        const fs::path input(rawPath);
        if (!input.is_absolute()) {
            res.reason = "not_absolute";
            return res;
        }
        if (to_lower_ascii(input.filename().wstring()) != L"nvngx_dlssg.dll") {
            res.reason = "invalid_filename";
            return res;
        }

        PinnedFile pinned(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!pinned.valid()) {
            res.reason = "open_failed";
            return res;
        }

        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(pinned.handle, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
            res.reason = "reparse_or_directory";
            return res;
        }

        const uint64_t fileSize = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (fileSize == 0 || fileSize > max_dll_bytes) {
            res.reason = "invalid_file_size";
            return res;
        }

        std::wstring finalPath(4096, L'\0');
        const DWORD len = GetFinalPathNameByHandleW(pinned.handle, finalPath.data(),
            static_cast<DWORD>(finalPath.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!len || len >= finalPath.size()) {
            res.reason = "canonical_path_failed";
            return res;
        }
        finalPath.resize(len);
        finalPath = normalize_final_path(std::move(finalPath));

        const auto lowerPath = to_lower_ascii(finalPath);
        if (lowerPath.find(L"\\driverstore\\filerepository\\") != std::wstring::npos) {
            res.reason = "driverstore_unsupported";
            return res;
        }

        if (!has_valid_pe64_header(pinned.handle)) {
            res.reason = "pe64_invalid";
            return res;
        }

        if (!verify_nvidia_authenticode(finalPath, pinned.handle, res.reason)) {
            return res;
        }

        res.accepted = true;
        res.canonicalPath = std::move(finalPath);
        res.reason = "ok";
        res.pinned = std::move(pinned);
        return res;
    } catch (...) {
        res.accepted = false;
        res.reason = "exception";
        return res;
    }
}

std::wstring find_dlssg_dll_path(std::wstring_view customPath) noexcept
{
    try {
        std::vector<fs::path> candidates;
        if (!customPath.empty()) {
            candidates.emplace_back(customPath);
        }
        if (const auto envPath = env_var(L"OBS_NR_DLSSG_DLL"); !envPath.empty()) {
            candidates.emplace_back(envPath);
        }
        if (const auto localApp = env_var(L"LOCALAPPDATA"); !localApp.empty()) {
            const fs::path veyraRoot = fs::path(localApp) / L"Programs" / L"Veyra (NVIDIA)";
            const fs::path versions = veyraRoot / L"versions";
            std::error_code ec;
            if (fs::is_directory(versions, ec)) {
                std::vector<std::pair<VersionTriple, fs::path>> versioned;
                for (const auto& entry : fs::directory_iterator(versions, ec)) {
                    if (!entry.is_directory(ec)) continue;
                    const auto parsed = parse_version_dir(entry.path().filename().wstring());
                    if (!parsed) continue;
                    versioned.emplace_back(*parsed, entry.path() / L"runtime" / L"experimental" / L"nvngx_dlssg.dll");
                    versioned.emplace_back(*parsed, entry.path() / L"runtime" / L"experimental" / L"dlssg-lite" / L"nvngx_dlssg.dll");
                }
                std::sort(versioned.begin(), versioned.end(),
                    [](const auto& a, const auto& b) { return a.first > b.first; });
                for (auto& [ver, path] : versioned) candidates.push_back(std::move(path));
            }
            candidates.push_back(veyraRoot / L"app" / L"runtime" / L"experimental" / L"nvngx_dlssg.dll");
            candidates.push_back(veyraRoot / L"app" / L"runtime" / L"experimental" / L"dlssg-lite" / L"nvngx_dlssg.dll");
        }
        if (const auto progFiles = env_var(L"ProgramFiles"); !progFiles.empty()) {
            candidates.push_back(fs::path(progFiles) / L"Veyra-NRVideo" / L"runtime" / L"experimental" / L"nvngx_dlssg.dll");
        }
        for (const auto& candidate : candidates) {
            const auto norm = candidate.lexically_normal();
            if (norm.empty() || norm.wstring().size() >= 520) continue;
            auto admitted = validate_dlssg_dll(norm.wstring());
            if (admitted.accepted && admitted.canonicalPath.size() < 520) {
                return admitted.canonicalPath;
            }
        }
        return {};
    } catch (...) {
        return {};
    }
}

} // namespace nr::fg::vfg::dlssg
