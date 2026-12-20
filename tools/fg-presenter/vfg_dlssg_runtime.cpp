// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_dlssg_runtime.h"
#include "anr_ngx_keys.h"
#include "nr_runtime.h"
#include <nvsdk_ngx.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <mutex>

namespace nr::fg::vfg {
namespace {
namespace k = anr::keys;
namespace fs = std::filesystem;

using Result = NVSDK_NGX_Result;
using Parameter = NVSDK_NGX_Parameter;
using NgxHandle = NVSDK_NGX_Handle;
using List = ID3D12GraphicsCommandList;

using InitExt = Result (NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*,
    NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
using GetCapParams = Result (NVSDK_CONV*)(Parameter**);
using AllocParams = Result (NVSDK_CONV*)(Parameter**);
using DestroyParams = Result (NVSDK_CONV*)(Parameter*);
using CreateFeat = Result (NVSDK_CONV*)(List*, NVSDK_NGX_Feature, Parameter*, NgxHandle**);
using EvalFeat = Result (NVSDK_CONV*)(List*, const NgxHandle*, Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFeat = Result (NVSDK_CONV*)(NgxHandle*);
using Shutdown1 = Result (NVSDK_CONV*)(ID3D12Device*, unsigned*);

struct Outcome {
    Result result{NVSDK_NGX_Result_Fail};
    DWORD seh{};
    bool ok(FILE* log, const char* stage, std::string* reason = nullptr) const
    {
        if (result == NVSDK_NGX_Result_Success) return true;
        if (log) {
            fprintf(log, "event=dlssg_runtime_fault stage=%s result=0x%X seh=0x%lX\n",
                stage, static_cast<unsigned>(result), seh);
        }
        if (reason) {
            char buf[96]{};
            snprintf(buf, sizeof(buf), "%s_0x%X", stage, static_cast<unsigned>(result));
            *reason = buf;
        }
        return false;
    }
};

template <class F, class... Args>
__declspec(noinline) Outcome protected_call(F fn, Args... args)
{
    __try {
        return {fn(args...), 0};
    } __except (GetExceptionCode() == 0xE06D7363u ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER) {
        return {NVSDK_NGX_Result_FAIL_PlatformError, GetExceptionCode()};
    }
}

bool module_matches_path(HMODULE module, const fs::path& expected) noexcept
{
    if (!module) return false;
    std::array<wchar_t, 32768> buf{};
    const DWORD len = GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
    if (!len || len >= buf.size()) return false;
    std::error_code ec;
    return fs::equivalent(expected, fs::path(buf.data(), buf.data() + len), ec) && !ec;
}

std::wstring ngx_data_directory()
{
    wchar_t temp[4096]{};
    const DWORD len = GetTempPathW(ARRAYSIZE(temp), temp);
    fs::path base = (len && len < ARRAYSIZE(temp)) ? fs::path(temp) : fs::temp_directory_path();
    fs::path dir = base / L"obs-nr-dlssg-ngx";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir.wstring();
}

std::mutex g_ngxMutex;
} // namespace

struct VfgDlssgRuntime::Impl {
    FILE* log{};
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    dlssg::PinnedFile dlssgPin;
    dlssg::PinnedFile driverPin;
    std::wstring admittedPath;
    std::wstring dllDir;
    std::wstring dataDir;
    HMODULE driverModule{};
    GetCapParams getCaps{};
    AllocParams allocParams{};
    DestroyParams destroyParams{};
    CreateFeat createFeat{};
    EvalFeat evalFeat{};
    ReleaseFeat releaseFeat{};
    Shutdown1 shutdown1{};
    Parameter* caps{};
    Parameter* params{};
    NgxHandle* handle{};
    uint32_t maxGenerated{};
    uint32_t width{};
    uint32_t height{};
    bool initialized{};
    bool quarantined{};
    std::array<float, 16> projection{}, inverse{}, identity{};
};

VfgDlssgRuntime::VfgDlssgRuntime(FILE* log) : impl_(std::make_unique<Impl>())
{
    impl_->log = log;
}

VfgDlssgRuntime::~VfgDlssgRuntime()
{
    try {
        if (close()) return;
    } catch (...) {
    }
    (void)impl_.release();
}

uint32_t VfgDlssgRuntime::max_generated() const noexcept
{
    return impl_ ? impl_->maxGenerated : 0u;
}

const std::wstring& VfgDlssgRuntime::admitted_path() const noexcept
{
    static const std::wstring empty;
    return impl_ ? impl_->admittedPath : empty;
}

bool VfgDlssgRuntime::close() noexcept
{
    if (!impl_) return true;
    auto& s = *impl_;
    std::lock_guard lock(g_ngxMutex);
    if (s.quarantined) return false;
    bool ok = true;
    if (s.handle && s.releaseFeat) {
        if (!protected_call(s.releaseFeat, s.handle).ok(s.log, "ReleaseFeature")) ok = false;
        s.handle = nullptr;
    }
    if (s.params && s.destroyParams) {
        (void)protected_call(s.destroyParams, s.params);
        s.params = nullptr;
    }
    if (s.caps && s.destroyParams) {
        (void)protected_call(s.destroyParams, s.caps);
        s.caps = nullptr;
    }
    if (s.initialized && s.shutdown1) {
        unsigned remaining = 0;
        if (!protected_call(s.shutdown1, s.device.Get(), &remaining).ok(s.log, "Shutdown1")) ok = false;
        s.initialized = false;
    }
    if (!ok) {
        s.quarantined = true;
        return false;
    }
    if (s.driverModule) {
        FreeLibrary(s.driverModule);
        s.driverModule = nullptr;
    }
    s.device.Reset();
    s.driverPin.reset();
    s.dlssgPin.reset();
    s.maxGenerated = 0;
    return true;
}

uint32_t VfgDlssgRuntime::open(ID3D12Device* device, std::wstring_view dlssgDllPath, std::string& reason)
{
    reason.clear();
    if (!device) {
        reason = "null_device";
        return 0;
    }
    auto admitted = dlssg::validate_dlssg_dll(dlssgDllPath);
    if (!admitted.accepted) {
        reason = "admission_" + admitted.reason;
        if (impl_->log) {
            fprintf(impl_->log, "event=dlssg_admission_rejected reason=%s\n", admitted.reason.c_str());
        }
        return 0;
    }

    std::lock_guard lock(g_ngxMutex);
    auto& s = *impl_;
    if (s.quarantined || s.initialized) {
        reason = "runtime_busy";
        return 0;
    }

    try {
        // Resolve and TOCTOU-pin the active NVIDIA driver _nvngx.dll.
        const auto driverInfo = nr::runtime::resolve_driver();
        if (!driverInfo.signatureVerified) {
            reason = "driver_ngx_signature_rejected";
            return 0;
        }
        dlssg::PinnedFile driverPin(CreateFileW(driverInfo.identity.canonicalPath.c_str(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!driverPin.valid()) {
            reason = "driver_ngx_pin_failed";
            return 0;
        }
        const auto rechecked = nr::runtime::resolve_driver();
        if (!rechecked.signatureVerified ||
            rechecked.identity.canonicalPath != driverInfo.identity.canonicalPath ||
            rechecked.identity.sha256 != driverInfo.identity.sha256) {
            reason = "driver_ngx_changed";
            return 0;
        }

        // Refuse if a different nvngx_dlssg.dll is already mapped in this process.
        if (const HMODULE existing = GetModuleHandleW(L"nvngx_dlssg.dll");
            existing && !module_matches_path(existing, admitted.canonicalPath)) {
            reason = "conflicting_dlssg_loaded";
            return 0;
        }

        HMODULE mod = LoadLibraryExW(driverInfo.identity.canonicalPath.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            reason = "driver_ngx_load_failed";
            return 0;
        }

        const auto sym = [mod](const char* name) { return GetProcAddress(mod, name); };
        const auto initExt = std::bit_cast<InitExt>(sym("NVSDK_NGX_D3D12_Init_Ext"));
        s.getCaps = std::bit_cast<GetCapParams>(sym("NVSDK_NGX_D3D12_GetCapabilityParameters"));
        s.allocParams = std::bit_cast<AllocParams>(sym("NVSDK_NGX_D3D12_AllocateParameters"));
        s.destroyParams = std::bit_cast<DestroyParams>(sym("NVSDK_NGX_D3D12_DestroyParameters"));
        s.createFeat = std::bit_cast<CreateFeat>(sym("NVSDK_NGX_D3D12_CreateFeature"));
        s.evalFeat = std::bit_cast<EvalFeat>(sym("NVSDK_NGX_D3D12_EvaluateFeature"));
        s.releaseFeat = std::bit_cast<ReleaseFeat>(sym("NVSDK_NGX_D3D12_ReleaseFeature"));
        s.shutdown1 = std::bit_cast<Shutdown1>(sym("NVSDK_NGX_D3D12_Shutdown1"));

        if (!initExt || !s.getCaps || !s.allocParams || !s.destroyParams ||
            !s.createFeat || !s.evalFeat || !s.releaseFeat || !s.shutdown1) {
            FreeLibrary(mod);
            reason = "driver_ngx_exports_missing";
            return 0;
        }

        s.device = device;
        s.driverModule = mod;
        s.driverPin = std::move(driverPin);
        s.dlssgPin = std::move(admitted.pinned);
        s.admittedPath = std::move(admitted.canonicalPath);
        s.dllDir = fs::path(s.admittedPath).parent_path().wstring();
        s.dataDir = ngx_data_directory();

        const wchar_t* paths[1]{s.dllDir.c_str()};
        NVSDK_NGX_FeatureCommonInfo info{};
        info.PathListInfo.Path = paths;
        info.PathListInfo.Length = 1;

        if (!protected_call(initExt, 0x24480451ull, s.dataDir.c_str(), device,
                NVSDK_NGX_Version_API, &info).ok(s.log, "Init_Ext", &reason)) {
            s.driverModule = nullptr;
            FreeLibrary(mod);
            s.device.Reset();
            s.driverPin.reset();
            s.dlssgPin.reset();
            return 0;
        }
        s.initialized = true;

        if (!protected_call(s.getCaps, &s.caps).ok(s.log, "GetCapabilityParameters", &reason) || !s.caps) {
            if (reason.empty()) reason = "caps_null";
            return 0;
        }

        // Confirm the loaded nvngx_dlssg.dll is our admitted BYO image (not DriverStore).
        if (const HMODULE loadedDlssg = GetModuleHandleW(L"nvngx_dlssg.dll");
            loadedDlssg && !module_matches_path(loadedDlssg, s.admittedPath)) {
            reason = "loaded_dlssg_path_mismatch";
            return 0;
        }

        int capMax = -1;
        if (s.caps->Get(k::multiFrameCountMax, &capMax) != NVSDK_NGX_Result_Success || capMax < 1) {
            // Fallback unsigned read in case runtime stored unsigned directly.
            unsigned uCapMax = 0;
            if (s.caps->Get(k::multiFrameCountMax, &uCapMax) != NVSDK_NGX_Result_Success ||
                uCapMax < 1 || uCapMax > 16) {
                reason = "multi_frame_count_max_unsupported";
                if (s.log) {
                    fprintf(s.log, "event=dlssg_capability_rejected cap_mfg=%d\n", capMax);
                }
                return 0;
            }
            capMax = static_cast<int>(uCapMax);
        }

        if (!protected_call(s.allocParams, &s.params).ok(s.log, "AllocateParameters", &reason) || !s.params) {
            if (reason.empty()) reason = "alloc_params_null";
            return 0;
        }

        s.maxGenerated = static_cast<uint32_t>(std::clamp(capMax, 1, 3));
        if (s.log) {
            fprintf(s.log, "event=dlssg_runtime_opened cap_mfg=%d clamped_max_gen=%u dll=%ls\n",
                capMax, s.maxGenerated, s.admittedPath.c_str());
        }
        return s.maxGenerated;
    } catch (const std::exception& e) {
        reason = std::string("open_exception_") + e.what();
        return 0;
    } catch (...) {
        reason = "open_exception";
        return 0;
    }
}

bool VfgDlssgRuntime::create(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
    DXGI_FORMAT format, std::string& reason)
{
    reason.clear();
    if (!impl_ || !list || !width || !height) {
        reason = "invalid_create_args";
        return false;
    }
    std::lock_guard lock(g_ngxMutex);
    auto& s = *impl_;
    if (!s.initialized || s.quarantined || !s.params || !s.maxGenerated) {
        reason = "runtime_not_ready";
        return false;
    }

    s.width = width;
    s.height = height;
    auto& p = *s.params;
    p.Reset();
    p.Set(k::creationNodeMask, 1u);
    p.Set(k::visibilityNodeMask, 1u);
    p.Set(k::width, width);
    p.Set(k::height, height);
    p.Set(k::internalWidth, width);
    p.Set(k::internalHeight, height);
    p.Set(k::backbufferFormat, static_cast<unsigned>(format));
    p.Set(k::dynamicResolution, 0u);
    p.Set(k::resourceAlwaysProvidedFlags, k::alwaysProvided);
    p.Set(k::resourceNeverProvidedFlags, k::neverProvided);
    p.Set(k::multiFrameCountMax, s.maxGenerated);

    constexpr float nearPlane = 0.1f, farPlane = 1000.f;
    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    const float z = farPlane / (farPlane - nearPlane), w = -nearPlane * z;
    s.identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    s.projection = {1.f / aspect, 0, 0, 0, 0, 1, 0, 0, 0, 0, z, 1, 0, 0, w, 0};
    s.inverse = {aspect, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1.f / w, 0, 0, 1, -z / w};
    p.Set(k::cameraViewToClip, s.projection.data());
    p.Set(k::clipToCameraView, s.inverse.data());
    for (const auto* key : {k::clipToLensClip, k::clipToPrevClip, k::prevClipToClip}) {
        p.Set(key, s.identity.data());
    }
    p.Set(k::cameraNear, nearPlane);
    p.Set(k::cameraFar, farPlane);
    p.Set(k::cameraFov, 1.5707963f);
    p.Set(k::cameraAspectRatio, aspect);
    p.Set(k::cameraMotionIncluded, 1u);
    p.Set(k::depthInverted, 0u);
    p.Set(k::mvecJittered, 0u);
    p.Set(k::mvecInvalidValue, k::invalidMotionVector);
    for (unsigned i = 0; i < 3; ++i) {
        p.Set(k::cameraPosition[i], 0.f);
        p.Set(k::cameraRight[i], i == 0 ? 1.f : 0.f);
        p.Set(k::cameraUp[i], i == 1 ? 1.f : 0.f);
        p.Set(k::cameraForward[i], i == 2 ? 1.f : 0.f);
    }

    if (!protected_call(s.createFeat, list, k::feature, &p, &s.handle).ok(s.log, "CreateFeature", &reason)) {
        return false;
    }
    if (!s.handle) {
        reason = "create_feature_null_handle";
        return false;
    }
    // Re-confirm the loaded nvngx_dlssg.dll after feature creation.
    if (const HMODULE loadedDlssg = GetModuleHandleW(L"nvngx_dlssg.dll");
        loadedDlssg && !module_matches_path(loadedDlssg, s.admittedPath)) {
        reason = "loaded_dlssg_path_mismatch_after_create";
        return false;
    }
    return true;
}

bool VfgDlssgRuntime::evaluate(ID3D12GraphicsCommandList* list, const DlssgEvalDesc& e)
{
    if (!impl_ || !list) return false;
    std::lock_guard lock(g_ngxMutex);
    auto& s = *impl_;
    if (!s.initialized || s.quarantined || !s.handle || !s.params || !s.width || !s.height) return false;
    auto& p = *s.params;
    p.Set(k::backbuffer, e.color);
    p.Set(k::mvecs, e.motion);
    p.Set(k::depth, e.depth);
    p.Set(k::outputInterpolated, e.output);
    p.Set(k::outputDisableInterpolation, e.disable);
    p.Set(k::backbufferFrameId, static_cast<unsigned long long>(e.frameId));
    p.Set(k::multiFrameCount, e.count);
    p.Set(k::multiFrameIndex, e.index);
    p.Set(k::reset, static_cast<unsigned>(e.reset));
    p.Set(k::mvecScaleX, -1.0f / static_cast<float>(s.width));
    p.Set(k::mvecScaleY, -1.0f / static_cast<float>(s.height));
    return protected_call(s.evalFeat, list, s.handle, &p,
        static_cast<PFN_NVSDK_NGX_ProgressCallback>(nullptr)).ok(s.log, "EvaluateFeature");
}

} // namespace nr::fg::vfg
