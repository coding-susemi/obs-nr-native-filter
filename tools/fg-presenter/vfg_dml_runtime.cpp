// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.6 VfgAmdDmlBackend.cpp for presenter-owned D3D12 queues.
#include "vfg_dml_runtime.h"
#include <bit>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace nr::fg::vfg {
namespace {
HMODULE load(const std::filesystem::path& file)
{
    if (!file.is_absolute()) throw std::invalid_argument("VFG requires an absolute runtime directory");
    if (file.filename() == L"DirectML.dll") {
        DWORD ignored{};
        const auto size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
        std::vector<BYTE> data(size);
        void* info{};
        UINT bytes{};
        if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) ||
            !VerQueryValueW(data.data(), L"\\", &info, &bytes) || bytes < sizeof(VS_FIXEDFILEINFO))
            throw std::runtime_error("Cannot read DirectML.dll version");
        const auto* version = static_cast<const VS_FIXEDFILEINFO*>(info);
        if (version->dwFileVersionMS != MAKELONG(15, 1) || HIWORD(version->dwFileVersionLS) != 4)
            throw std::runtime_error("VFG requires DirectML 1.15.4");
    }
    const auto module = LoadLibraryExW(file.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) throw std::system_error(GetLastError(), std::system_category(), file.filename().string());
    return module;
}
}

VfgDmlRuntime::VfgDmlRuntime(const std::filesystem::path& directory)
    : direct_ml_(load(directory / L"DirectML.dll")),
      shared_(load(directory / L"onnxruntime_providers_shared.dll")),
      runtime_(load(directory / L"onnxruntime.dll"))
{
    create_ = std::bit_cast<decltype(create_)>(GetProcAddress(direct_ml_.get(), "DMLCreateDevice"));
    const auto get_base = std::bit_cast<decltype(&OrtGetApiBase)>(GetProcAddress(runtime_.get(), "OrtGetApiBase"));
    if (!create_ || !get_base) throw std::runtime_error("Missing DMLCreateDevice or OrtGetApiBase");
    const auto* base = get_base();
    if (!base || std::string_view(base->GetVersionString()) != "1.24.4")
        throw std::runtime_error("VFG requires ONNX Runtime 1.24.4");
    api_ = base->GetApi(ORT_API_VERSION);
    if (!api_) throw std::runtime_error("Incompatible ORT API");
    const void* provider{};
    check(api_->GetExecutionProviderApi("DML", ORT_API_VERSION, &provider));
    if (!provider) throw std::runtime_error("ORT DML execution provider unavailable");
    provider_ = static_cast<const OrtDmlApi*>(provider);
    check(api_->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "obs-vfg", &env_));
}

VfgDmlRuntime::~VfgDmlRuntime() { api_->ReleaseEnv(env_); }

void VfgDmlRuntime::check(OrtStatus* status) const
{
    if (!status) return;
    std::unique_ptr<OrtStatus, decltype(OrtApi::ReleaseStatus)> owned(status, api_->ReleaseStatus);
    throw std::runtime_error(api_->GetErrorMessage(status));
}

HRESULT VfgDmlRuntime::create_device(ID3D12Device* device, IDMLDevice** output) const
{
    return create_(device, DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(output));
}

VfgDmlRuntime::Session VfgDmlRuntime::create_session(std::span<const uint8_t> model,
    IDMLDevice* device, ID3D12CommandQueue* queue, SessionConfig config) const
{
    if (config.enableGraphCapture && config.disableGraphFusion)
        throw std::invalid_argument("DirectML graph capture requires graph fusion");
    OrtSessionOptions* opts{};
    check(api_->CreateSessionOptions(&opts));
    std::unique_ptr<OrtSessionOptions, decltype(OrtApi::ReleaseSessionOptions)> owned(opts, api_->ReleaseSessionOptions);
    check(api_->DisableMemPattern(opts));
    check(api_->SetSessionExecutionMode(opts, ORT_SEQUENTIAL));
    check(api_->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL));
    // DMLProviderFactory snapshots session config entries when DML1 is appended,
    // so graph capture / fusion flags must be registered before DML1.
    if (config.enableGraphCapture)
        check(api_->AddSessionConfigEntry(opts, "ep.dml.enable_graph_capture", "1"));
    if (config.disableGraphFusion)
        check(api_->AddSessionConfigEntry(opts, "ep.dml.disable_graph_fusion", "1"));
    check(provider_->SessionOptionsAppendExecutionProvider_DML1(opts, device, queue));
    OrtSession* session{};
    check(api_->CreateSessionFromArray(env_, model.data(), model.size(), opts, &session));
    return Session(session, api_->ReleaseSession);
}
} // namespace nr::fg::vfg
