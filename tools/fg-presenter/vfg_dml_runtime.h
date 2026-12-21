// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <d3d12.h>
#include <DirectML.h>
#include <onnxruntime_c_api.h>
#include <dml_provider_factory.h>
#include <filesystem>
#include <memory>
#include <span>

namespace nr::fg::vfg {
// Declare the runtime before devices, sessions and bindings: all of them
// must be released before their DLLs unload.
class VfgDmlRuntime final {
    struct Unload {
        void operator()(HMODULE module) const { FreeLibrary(module); }
    };
    using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload>;
    Module direct_ml_, shared_, runtime_;
    const OrtApi* api_;
    const OrtDmlApi* provider_;
    OrtEnv* env_{};
    decltype(&DMLCreateDevice) create_;
public:
    explicit VfgDmlRuntime(const std::filesystem::path& directory);
    ~VfgDmlRuntime();
    VfgDmlRuntime(const VfgDmlRuntime&) = delete;
    VfgDmlRuntime& operator=(const VfgDmlRuntime&) = delete;

    const OrtApi& ort() const { return *api_; }
    const OrtDmlApi& dml() const { return *provider_; }
    void check(OrtStatus*) const;
    HRESULT create_device(ID3D12Device*, IDMLDevice**) const;
    struct SessionConfig {
        bool enableGraphCapture{};
        bool disableGraphFusion{};
    };
    using Session = std::unique_ptr<OrtSession, decltype(OrtApi::ReleaseSession)>;
    Session create_session(std::span<const uint8_t> model, IDMLDevice*, ID3D12CommandQueue*,
        SessionConfig = {}) const;
};
} // namespace nr::fg::vfg
