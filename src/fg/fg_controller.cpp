// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include "fg_dlssg_admission.h"
#include "fg_dml_model.h"
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace nr::fg::vfg {
namespace {
namespace fs = std::filesystem;
struct Handle {
    HANDLE value{};
    Handle() = default;
    explicit Handle(HANDLE h) noexcept : value(h) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(other.release()) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) reset(other.release());
        return *this;
    }
    void reset(HANDLE h = nullptr) noexcept
    {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = h;
    }
    HANDLE release() noexcept { return std::exchange(value, nullptr); }
};
struct ModulePin {
    HMODULE mod{};
    ModulePin() = default;
    ~ModulePin() { reset(); }
    ModulePin(const ModulePin&) = delete;
    ModulePin& operator=(const ModulePin&) = delete;
    ModulePin(ModulePin&& other) noexcept : mod(other.release()) {}
    ModulePin& operator=(ModulePin&& other) noexcept
    {
        if (this != &other) reset(other.release());
        return *this;
    }
    bool pin(LPCVOID addr) noexcept
    {
        reset();
        return GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            static_cast<LPCWSTR>(addr),
            &mod) != FALSE && mod != nullptr;
    }
    void reset(HMODULE next = nullptr) noexcept
    {
        if (mod) FreeLibrary(mod);
        mod = next;
    }
    HMODULE release() noexcept { return std::exchange(mod, nullptr); }
};
void require(bool ok, const char* op)
{
    if (!ok) throw ipc::Error(ipc::Status::ProtocolError, HRESULT_FROM_WIN32(GetLastError()), op);
}
// Exhaustive backend policy helpers: a new Backend enumerator is a compile error
// here instead of silently inheriting a negated check somewhere else.
constexpr bool backend_uses_native_vfg(Backend backend) noexcept
{
    return backend == Backend::NativeVfg;
}
constexpr bool backend_supports_auto_fallback(Backend backend) noexcept
{
    return backend == Backend::XeFg || backend == Backend::RifeTrt || backend == Backend::DlssG;
}
constexpr uint32_t backend_multiplier_limit(Backend backend) noexcept
{
    return backend == Backend::XeFg ? 6u : max_multiplier;
}
constexpr LONG xefg_invalid_argument = -4;
void clear_backend_fields(LaunchOptions& options) noexcept
{
    if (options.backend == Backend::XeFg) options.xessRuntimeDir.clear();
    if (options.backend == Backend::DlssG) options.dlssgDllPath.clear();
}
std::wstring env_path(const wchar_t* key)
{
    wchar_t value[4096]{};
    const auto n = GetEnvironmentVariableW(key, value, ARRAYSIZE(value));
    if (!n || n >= ARRAYSIZE(value) || !fs::path(value).is_absolute() || wcschr(value, L'"')) return {};
    return value;
}
fs::path own_module_dir()
{
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&own_module_dir), &mod))
        return {};
    wchar_t buf[4096]{};
    const auto n = GetModuleFileNameW(mod, buf, ARRAYSIZE(buf));
    if (!n || n >= ARRAYSIZE(buf)) return {};
    return fs::path(buf).parent_path();
}
fs::path host_exe_dir()
{
    wchar_t buf[4096]{};
    const auto n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    if (!n || n >= ARRAYSIZE(buf)) return {};
    return fs::path(buf).parent_path();
}
bool has_cuda_vfg_dlls(const fs::path& dir) noexcept
{
    std::error_code ec;
    return fs::is_regular_file(dir / L"NVVideoEffects.dll", ec) &&
           fs::is_regular_file(dir / L"NVCVImage.dll", ec) &&
           fs::is_regular_file(dir / L"nvVFXVideoFrameGeneration.dll", ec) &&
           fs::is_regular_file(dir / L"nvngxruntime.dll", ec) &&
           fs::is_regular_file(dir / L"cudart64_12.dll", ec);
}
bool has_dml_vfg_dlls(const fs::path& dir) noexcept
{
    std::error_code ec;
    return fs::is_regular_file(dir / L"DirectML.dll", ec) &&
           fs::is_regular_file(dir / L"onnxruntime.dll", ec) &&
           fs::is_regular_file(dir / L"onnxruntime_providers_shared.dll", ec) &&
           !find_dml_model(dir).empty();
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
// Veyra installs versioned runtimes under LOCALAPPDATA; compare parsed versions numerically so 2.10.0 beats 2.2.1.
fs::path newest_veyra_runtime(const std::wstring& localApp, const wchar_t* runtimeSubdir,
    bool (*has_dlls)(const fs::path&) noexcept)
{
    const fs::path versions = fs::path(localApp) / L"Programs" / L"Veyra (NVIDIA)" / L"versions";
    std::error_code ec;
    std::optional<VersionTriple> bestVersion;
    fs::path best;
    for (fs::directory_iterator it(versions, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code typeEc;
        if (!it->is_directory(typeEc) || typeEc) continue;
        const auto version = parse_version_dir(it->path().filename().wstring());
        if (!version) continue;
        const auto runtime = (it->path() / L"runtime" / runtimeSubdir).lexically_normal();
        if (!has_dlls(runtime)) continue;
        if (!bestVersion || *version > *bestVersion) {
            bestVersion = version;
            best = runtime;
        }
    }
    return best;
}
std::wstring resolve_presenter_exe()
{
    if (auto p = env_path(L"OBS_NR_VFG_PRESENTER"); !p.empty()) return p;
    const auto mod = own_module_dir();
    const auto exe = host_exe_dir();
    const std::array<fs::path, 4> candidates{
        mod / L"obs-nr-fg-presenter.exe",
        mod / L".." / L".." / L"bin" / L"64bit" / L"obs-nr-fg-presenter.exe",
        exe / L"obs-nr-fg-presenter.exe",
        exe / L"obs-plugins" / L"64bit" / L"obs-nr-fg-presenter.exe"
    };
    std::error_code ec;
    for (const auto& c : candidates) {
        const auto norm = c.lexically_normal();
        if (!norm.empty() && fs::is_regular_file(norm, ec) && !wcschr(norm.c_str(), L'"')) return norm.wstring();
    }
    throw ipc::Error(ipc::Status::ProtocolError, ERROR_FILE_NOT_FOUND, "obs-nr-fg-presenter.exe not found");
}
std::wstring default_log_path_candidate()
{
    wchar_t tmp[4096]{};
    const auto n = GetTempPathW(ARRAYSIZE(tmp), tmp);
    if (!n || n >= ARRAYSIZE(tmp)) throw ipc::Error(ipc::Status::ProtocolError, E_FAIL, "temp dir");
    return (fs::path(tmp) / L"obs-nr-vfg-presenter.log").lexically_normal().wstring();
}

struct PendingIoWrite {
    Handle file;
    Handle event;
    OVERLAPPED ov{};
    std::string text;
    ModulePin waitMod;
    Handle reapedEvent;
    ~PendingIoWrite()
    {
        file.reset();
        event.reset();
        waitMod.reset();
    }
};

struct WriteJobResult {
    std::mutex mtx;
    detail::WriteEventStatus status{};
    Handle doneEvent;
};

struct WriteWorkContext {
    std::wstring path;
    DWORD timeoutMs{};
    bool skipCancelIoEx{};
    ModulePin workMod;
    Handle stallBeforeIoEvent;
    PTP_WAIT tpWait{};
    std::unique_ptr<PendingIoWrite> pending;
    std::shared_ptr<WriteJobResult> result;
    ~WriteWorkContext()
    {
        if (tpWait) {
            CloseThreadpoolWait(tpWait);
            tpWait = nullptr;
        }
    }
};

VOID CALLBACK wait_reap_callback(PTP_CALLBACK_INSTANCE instance, PVOID ctx, PTP_WAIT wait, TP_WAIT_RESULT) noexcept
{
    std::unique_ptr<PendingIoWrite> own(static_cast<PendingIoWrite*>(ctx));
    CloseThreadpoolWait(wait);
    Handle notify = std::move(own->reapedEvent);
    const HMODULE mod = own->waitMod.release();
    own.reset();
    if (notify.value) SetEvent(notify.value);
    notify.reset();
    if (mod) FreeLibraryWhenCallbackReturns(instance, mod);
}

VOID CALLBACK write_work_callback(PTP_CALLBACK_INSTANCE instance, PVOID ctx, PTP_WORK work) noexcept
{
    std::unique_ptr<WriteWorkContext> wctx(static_cast<WriteWorkContext*>(ctx));
    CloseThreadpoolWork(work);
    ModulePin workPin = std::move(wctx->workMod);
    detail::WriteEventStatus localStatus{};
    bool deferred = false;
    try {
        if (wctx->stallBeforeIoEvent.value) {
            WaitForSingleObject(wctx->stallBeforeIoEvent.value, INFINITE);
        }
        auto& p = wctx->pending;
        const bool isPipe = wctx->path.rfind(LR"(\\.\pipe\)", 0) == 0;
        p->file.reset(CreateFileW(wctx->path.c_str(),
            isPipe ? GENERIC_WRITE : FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            isPipe ? OPEN_EXISTING : OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
            nullptr));
        if (p->file.value == INVALID_HANDLE_VALUE) {
            p->file.release();
        } else {
            localStatus.opened = true;
            p->event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (p->event.value) {
                p->ov.hEvent = p->event.value;
                if (!isPipe) {
                    p->ov.Offset = 0xFFFFFFFFu;
                    p->ov.OffsetHigh = 0xFFFFFFFFu;
                }
                DWORD written{};
                if (!WriteFile(p->file.value, p->text.data(),
                        static_cast<DWORD>(p->text.size()), &written, &p->ov)) {
                    if (GetLastError() == ERROR_IO_PENDING) {
                        localStatus.pended = true;
                        if (WaitForSingleObject(p->event.value, wctx->timeoutMs) != WAIT_OBJECT_0) {
                            if (!wctx->skipCancelIoEx) {
                                localStatus.cancelled = (CancelIoEx(p->file.value, &p->ov) != FALSE);
                            }
                            if (WaitForSingleObject(p->event.value, 50) == WAIT_OBJECT_0) {
                                DWORD tr{};
                                if (!GetOverlappedResult(p->file.value, &p->ov, &tr, FALSE) &&
                                    GetLastError() == ERROR_OPERATION_ABORTED) {
                                    localStatus.aborted = true;
                                }
                            } else {
                                // Kernel I/O is still in flight; transfer ownership to pre-allocated TP_WAIT.
                                localStatus.deferredToPool = true;
                                deferred = true;
                            }
                        }
                    }
                }
            }
        }
    } catch (...) {
    }

    if (deferred) {
        {
            std::lock_guard lock(wctx->result->mtx);
            wctx->result->status = localStatus;
        }
        const HANDLE ev = wctx->pending->event.value;
        PTP_WAIT wait = wctx->tpWait;
        wctx->tpWait = nullptr;
        wctx->pending.release();
        SetEvent(wctx->result->doneEvent.value);
        wctx->result.reset();
        SetThreadpoolWait(wait, ev, nullptr);
        wctx.reset();
        const HMODULE workMod = workPin.release();
        if (workMod) FreeLibraryWhenCallbackReturns(instance, workMod);
        return;
    }

    {
        std::lock_guard lock(wctx->result->mtx);
        wctx->result->status = localStatus;
    }
    if (wctx->tpWait) {
        CloseThreadpoolWait(wctx->tpWait);
        wctx->tpWait = nullptr;
    }
    Handle reapNotify = std::move(wctx->pending->reapedEvent);
    wctx->pending.reset();
    SetEvent(wctx->result->doneEvent.value);
    if (reapNotify.value) SetEvent(reapNotify.value);
    reapNotify.reset();
    wctx->result.reset();
    wctx.reset();
    const HMODULE workMod = workPin.release();
    if (workMod) FreeLibraryWhenCallbackReturns(instance, workMod);
}

void write_event(const char* event) noexcept
{
    try {
        detail::write_event_bounded(detail::resolve_log_path(), event ? event : "");
    } catch (...) {
    }
}
} // namespace

namespace detail {
WriteEventStatus write_event_bounded(const std::wstring& path, const std::string& text,
    DWORD timeoutMs, const WriteTestHooks* hooks) noexcept
{
    WriteEventStatus status{};
    try {
        if (path.empty() || text.empty()) return status;
        if (hooks && hooks->failPoolPrep) return status;

        ModulePin workPin, waitPin;
        if (!workPin.pin(&write_event_bounded) || !waitPin.pin(&write_event_bounded)) {
            return status;
        }

        auto result = std::make_shared<WriteJobResult>();
        result->doneEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!result->doneEvent.value) return status;

        auto pending = std::make_unique<PendingIoWrite>();
        pending->waitMod = std::move(waitPin);
        pending->text = text;
        if (hooks && hooks->reapedEvent) {
            HANDLE dupReap = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), hooks->reapedEvent,
                    GetCurrentProcess(), &dupReap, EVENT_MODIFY_STATE, FALSE, 0)) {
                pending->reapedEvent.reset(dupReap);
            }
        } else {
            wchar_t reapName[256]{};
            if (GetEnvironmentVariableW(L"OBS_NR_TEST_DIAG_REAPED_EVENT", reapName, ARRAYSIZE(reapName))) {
                pending->reapedEvent.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE, reapName));
            }
        }

        auto wctx = std::make_unique<WriteWorkContext>();
        wctx->path = path;
        wctx->timeoutMs = timeoutMs;
        wctx->skipCancelIoEx = hooks && hooks->skipCancelIoEx;
        wctx->workMod = std::move(workPin);
        if (hooks && hooks->stallBeforeIoEvent) {
            HANDLE dupStall = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), hooks->stallBeforeIoEvent,
                    GetCurrentProcess(), &dupStall, SYNCHRONIZE, FALSE, 0)) {
                wctx->stallBeforeIoEvent.reset(dupStall);
            }
        } else {
            wchar_t evName[256]{};
            if (GetEnvironmentVariableW(L"OBS_NR_TEST_DIAG_STALL_EVENT", evName, ARRAYSIZE(evName))) {
                wctx->stallBeforeIoEvent.reset(OpenEventW(SYNCHRONIZE, FALSE, evName));
            }
        }
        wctx->result = result;
        wctx->pending = std::move(pending);

        wctx->tpWait = CreateThreadpoolWait(wait_reap_callback, wctx->pending.get(), nullptr);
        if (!wctx->tpWait) return status;

        PTP_WORK tpWork = CreateThreadpoolWork(write_work_callback, wctx.get(), nullptr);
        if (!tpWork) return status;

        wctx.release();
        SubmitThreadpoolWork(tpWork);

        const DWORD waitBudget = timeoutMs + 150;
        if (WaitForSingleObject(result->doneEvent.value, waitBudget) == WAIT_OBJECT_0) {
            std::lock_guard lock(result->mtx);
            return result->status;
        }
        status.timedOut = true;
        return status;
    } catch (...) {
    }
    return status;
}
std::wstring resolve_log_path()
{
    if (auto p = env_path(L"OBS_NR_VFG_LOG"); !p.empty()) return p;
    const auto path = fs::path(default_log_path_candidate());
    static std::once_flag resetOnce;
    std::call_once(resetOnce, [&path] {
        // A previous real-usage run may have left the unbounded %TEMP% log behind.
        std::error_code ec;
        fs::resize_file(path, 0, ec);
    });
    return path.wstring();
}
} // namespace detail

struct Controller::ChildSession {
    HANDLE job{}, child{}, mapping{};
    Session* view{};
    HANDLE exitSettledEvent{};
    std::wstring logPath;
    std::jthread observer;

    ~ChildSession()
    {
        // Terminate any live child in the kill-on-close job BEFORE joining observer.
        if (job) {
            CloseHandle(job);
            job = nullptr;
        }
        if (observer.joinable()) observer.join();
        if (exitSettledEvent) CloseHandle(exitSettledEvent);
        if (child) CloseHandle(child);
        if (view) UnmapViewOfFile(view);
        if (mapping) CloseHandle(mapping);
    }
};

bool Controller::has_cuda_runtime_dlls(const std::wstring& dir) noexcept
{
    return !dir.empty() && has_cuda_vfg_dlls(fs::path(dir));
}

bool Controller::has_dml_runtime_dlls(const std::wstring& dir) noexcept
{
    return !dir.empty() && has_dml_vfg_dlls(fs::path(dir));
}

uint32_t Controller::primary_adapter_vendor_id() noexcept
{
    wchar_t overrideBuf[64]{};
    const auto n = GetEnvironmentVariableW(L"OBS_NR_VFG_TEST_VENDOR_ID", overrideBuf, ARRAYSIZE(overrideBuf));
    if (n && n < ARRAYSIZE(overrideBuf)) {
        wchar_t* end = nullptr;
        const auto parsed = std::wcstoul(overrideBuf, &end, 0);
        if (end && end != overrideBuf && *end == L'\0') return static_cast<uint32_t>(parsed);
    }
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) return 0u;
    for (UINT i = 0;; ++i) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        if (!adapter) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        return desc.VendorId;
    }
    return 0u;
}

std::wstring Controller::find_runtime_dir()
{
    if (auto p = env_path(L"OBS_NR_VFG_RUNTIME"); !p.empty() && has_cuda_vfg_dlls(p)) return p;
    wchar_t localApp[4096]{};
    const auto la = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, ARRAYSIZE(localApp));
    const bool hasLocalApp = la && la < ARRAYSIZE(localApp);
    const auto mod = own_module_dir();
    const auto exe = host_exe_dir();
    std::vector<fs::path> candidates{
        exe / L"nvidia-vfg",
        mod / L"nvidia-vfg",
        mod / L".." / L".." / L"bin" / L"64bit" / L"nvidia-vfg"
    };
    if (hasLocalApp) {
        if (auto versioned = newest_veyra_runtime(localApp, L"nvidia-vfg", has_cuda_vfg_dlls); !versioned.empty())
            candidates.push_back(versioned);
        candidates.push_back(fs::path(localApp) / L"Programs" / L"Veyra-2.1.9-NVIDIA-Virtual-Camera" /
            L"Veyra-2.1.9-virtual-camera-NVIDIA-win64-portable" / L"runtime" / L"nvidia-vfg");
    }
    wchar_t progFiles[4096]{};
    const auto pf = GetEnvironmentVariableW(L"ProgramFiles", progFiles, ARRAYSIZE(progFiles));
    if (pf && pf < ARRAYSIZE(progFiles)) {
        candidates.push_back(fs::path(progFiles) / L"Veyra-NRVideo" / L"runtime" / L"nvidia-vfg");
    }
    for (const auto& c : candidates) {
        const auto norm = c.lexically_normal();
        if (!norm.empty() && has_cuda_vfg_dlls(norm) && !wcschr(norm.c_str(), L'"')) return norm.wstring();
    }
    return {};
}

std::wstring Controller::find_dml_runtime_dir()
{
    if (auto p = env_path(L"OBS_NR_VFG_DML_RUNTIME"); !p.empty() && has_dml_vfg_dlls(p)) return p;
    if (auto p = env_path(L"OBS_NR_VFG_RUNTIME"); !p.empty() && has_dml_vfg_dlls(p)) return p;
    wchar_t localApp[4096]{};
    const auto la = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, ARRAYSIZE(localApp));
    const bool hasLocalApp = la && la < ARRAYSIZE(localApp);
    const auto mod = own_module_dir();
    const auto exe = host_exe_dir();
    std::vector<fs::path> candidates{
        exe / L"vfg-dml",
        mod / L"vfg-dml",
        mod / L".." / L".." / L"bin" / L"64bit" / L"vfg-dml",
        exe / L"nvidia-vfg",
        mod / L"nvidia-vfg",
        mod / L".." / L".." / L"bin" / L"64bit" / L"nvidia-vfg"
    };
    if (hasLocalApp) {
        if (auto versioned = newest_veyra_runtime(localApp, L"vfg-dml", has_dml_vfg_dlls); !versioned.empty())
            candidates.push_back(versioned);
        candidates.push_back(fs::path(localApp) / L"Programs" / L"Veyra (NVIDIA)" / L"app" / L"runtime" / L"vfg-dml");
    }
    wchar_t progFiles[4096]{};
    const auto pf = GetEnvironmentVariableW(L"ProgramFiles", progFiles, ARRAYSIZE(progFiles));
    if (pf && pf < ARRAYSIZE(progFiles)) {
        candidates.push_back(fs::path(progFiles) / L"Veyra-NRVideo" / L"runtime" / L"vfg-dml");
    }
    for (const auto& c : candidates) {
        const auto norm = c.lexically_normal();
        if (!norm.empty() && has_dml_vfg_dlls(norm) && !wcschr(norm.c_str(), L'"')) return norm.wstring();
    }
    return {};
}

std::wstring Controller::find_dlssg_dll_path(std::wstring_view customPath)
{
    return dlssg::find_dlssg_dll_path(customPath);
}

bool Controller::validate_dlssg_dll(std::wstring_view path, std::string& reason) noexcept
{
    const auto res = dlssg::validate_dlssg_dll(path);
    reason = res.reason;
    return res.accepted;
}

Controller::Controller(const LaunchOptions& options) : Controller(options, false) {}

Controller::Controller(const LaunchOptions& options, bool fallback) : options_(options)
{
    const uint32_t vendorId = options.adapterVendorId ? options.adapterVendorId : primary_adapter_vendor_id();
    const bool isAmd = (vendorId == amd_vendor_id);
    const auto requestedMult = std::clamp<uint32_t>(options.multiplier, 1, backend_multiplier_limit(options.backend));
    if (isAmd && backend_uses_native_vfg(options.backend) && requestedMult > 1 &&
        !is_amd_supported_quality(options.quality)) {
        throw ipc::Error(ipc::Status::ProtocolError, E_INVALIDARG,
            "AMD VFG supports Medium, High, and High+Medium quality only");
    }
    Session header{};
    header.backend = options.backend;
    header.gpuShotChange = options.gpuShotChange != 0;
    header.dedupMode = static_cast<LONG>(options.dedupMode);
    header.liveAnchor = static_cast<LONG>(options.liveAnchor);
    header.transportIntervalNs = options.transportIntervalNs;
    header.launchEpoch = fallback ? 2 : 1;
    header.xefgStabilityMask = xefg_stability_mask_for(options.backend, options.xefgStabilityMask);
    header.sharedNvofEnabled = options.sharedNvofEnabled;
    header.quality = static_cast<uint32_t>(options.quality);
    header.vfgPerfOptimized = isAmd ? 1u : (options.vfgPerfOptimized ? 1u : 0u);
    header.vfgFlowResolution = options.vfgFlowResolution;
    header.fgSmooth = options.fgSmooth ? 1u : 0u;
    header.subtitleHold = options.subtitleHold ? 1u : 0u;
    header.dynamicHud = options.dynamicHud ? 1u : 0u;
    header.fgAntiFlicker = options.fgAntiFlicker ? 1u : 0u;
    header.borderGuard = options.borderGuard ? 1u : 0u;
    header.vfgBackoffMaxSec = options.vfgBackoffMaxSec;
    header.pacingMode = options.pacingMode;
    header.rifeFlowMode = options.rifeFlowMode;
    header.rifePrecision = options.rifePrecision;
    header.xefgSceneThresholdMilli = options.xefgSceneThresholdMilli;
    header.xefgUiMode = options.xefgUiMode;
    header.smoothMotionDrs = options.smoothMotionDrs;
    header.cudaGraphEnabled = options.cudaGraphEnabled;
    header.prioritySplitMode = options.prioritySplitMode;
    require(options.xessRuntimeDir.size() < ARRAYSIZE(header.xessRuntimeDir), "VFG runtime path too long");
    std::copy(options.xessRuntimeDir.begin(), options.xessRuntimeDir.end(), header.xessRuntimeDir);
    const bool wantsDlssg = options.backend == Backend::DlssG;
    const std::wstring dlssgPath = wantsDlssg
        ? (!options.dlssgDllPath.empty() ? options.dlssgDllPath : find_dlssg_dll_path())
        : std::wstring{};
    require(dlssgPath.size() < ARRAYSIZE(header.dlssgDllPath), "VFG DLSS-G DLL path too long");
    std::copy(dlssgPath.begin(), dlssgPath.end(), header.dlssgDllPath);
    const std::wstring dmlDir = !options.dmlRuntimeDir.empty()
        ? options.dmlRuntimeDir
        : ((backend_uses_native_vfg(options.backend) || wantsDlssg) ? find_dml_runtime_dir() : std::wstring{});
    require(dmlDir.size() < ARRAYSIZE(header.dmlRuntimeDir), "VFG DML runtime path too long");
    std::copy(dmlDir.begin(), dmlDir.end(), header.dmlRuntimeDir);
    options_.vfgPerfOptimized = header.vfgPerfOptimized;
    options_.dmlRuntimeDir = dmlDir;
    options_.dlssgDllPath = dlssgPath;
    header.multiplier = requestedMult;
    require(validate_session_header(header), "VFG invalid session header");
    const auto exe = resolve_presenter_exe();
    const auto log = detail::resolve_log_path();
    const auto exeDir = fs::path(exe).parent_path().wstring();
    const bool nativeFg = backend_uses_native_vfg(options.backend) && requestedMult > 1;
    const bool dlssgFg = wantsDlssg && requestedMult > 1;
    const auto cudaDir = ((nativeFg || dlssgFg) && !isAmd) ? find_runtime_dir() : std::wstring{};
    const bool dmlUsable = (nativeFg || dlssgFg) && !dmlDir.empty() && has_dml_vfg_dlls(dmlDir) &&
        (isAmd || ((header.vfgPerfOptimized != 0 || dlssgFg) && is_amd_supported_quality(options.quality)));
    std::wstring runtime = exeDir;
    uint32_t mult = requestedMult;
    if (nativeFg) {
        if (isAmd) {
            if (dmlUsable) runtime = dmlDir;
            else mult = 1u;
        } else if (!cudaDir.empty()) {
            runtime = cudaDir;
        } else if (dmlUsable) {
            runtime = dmlDir;
        } else {
            mult = 1u;
        }
    } else if (dlssgFg) {
        if (!cudaDir.empty()) runtime = cudaDir;
        else if (dmlUsable) runtime = dmlDir;
    }
    options_.multiplier = mult;
    header.multiplier = mult;
    Handle job{CreateJobObjectW(nullptr, nullptr)}, parent;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Session), nullptr)};
    require(job.value && mapping.value, "VFG job/session mapping");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    require(SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)), "VFG job limits");
    require(DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &parent.value,
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE, TRUE, 0), "VFG parent identity");
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<std::byte> storage(bytes);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    require(InitializeProcThreadAttributeList(attrs, 1, 0, &bytes), "VFG attribute list");
    struct Attributes { LPPROC_THREAD_ATTRIBUTE_LIST p; ~Attributes() { DeleteProcThreadAttributeList(p); } } cleanup{attrs};
    HANDLE allowed[]{parent.value, mapping.value};
    require(UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, allowed, sizeof(allowed), nullptr, nullptr), "VFG inheritance list");
    const auto num = [](HANDLE h) { return std::to_wstring(reinterpret_cast<uintptr_t>(h)); };
    const auto modeStr = mult == 1 ? L"off" : (std::to_wstring(mult) + L"x");
    auto args = L"\"" + exe + L"\" " + num(parent.value) + L" " + num(mapping.value)
        + L" \"" + runtime + L"\" \"" + log + L"\" " + modeStr;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attrs;
    PROCESS_INFORMATION child{};
    auto* view = static_cast<Session*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(Session)));
    require(view != nullptr, "VFG map session");
    struct View { Session* p; ~View() { if (p) UnmapViewOfFile(p); } } guard{view};
    *view = header;
    view->multiplier = mult;
    require(validate_session_header(*view), "VFG invalid mapped session header");
    InterlockedExchange(&view->fpsOverlay, static_cast<LONG>(std::min<uint32_t>(options.fpsOverlay, 2)));
    InterlockedExchange(&view->lowLatency, static_cast<LONG>(options.lowLatency ? 1u : 0u));
    InterlockedExchange(&view->gpuPriority, static_cast<LONG>(options.gpuPriority ? 1u : 0u));
    InterlockedExchange(&view->hideFromCapture, static_cast<LONG>(options.hideFromCapture ? 1u : 0u));
    view->hudLock = options.hudLock != 0;
    view->pacingRepair = options.pacingRepair != 0;
    view->adaptiveFg = options.adaptiveFg != 0;
    view->adaptiveTargetFps = options.adaptiveTargetFps <= LONG_MAX ? static_cast<LONG>(options.adaptiveTargetFps) : 0;
    InterlockedExchange(&view->xefgRequestMultiplier, options_.backend == Backend::XeFg
        && !options_.xefgStockCount
        ? static_cast<LONG>(std::clamp<uint32_t>(options_.multiplier, 1u,
            backend_multiplier_limit(options_.backend))) : 0);
    require(CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, TRUE,
        CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, runtime.c_str(),
        &startup.StartupInfo, &child), "VFG start presenter");
    Handle process{child.hProcess}, thread{child.hThread};
    if (!AssignProcessToJobObject(job.value, process.value) || ResumeThread(thread.value) == DWORD(-1)) {
        const auto error = GetLastError();
        TerminateProcess(process.value, ERROR_CANCELLED);
        SetLastError(error);
        require(false, "VFG bind presenter job");
    }
    AllowSetForegroundWindow(child.dwProcessId);
    auto session = std::make_unique<ChildSession>();
    Handle exitSettled{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    require(exitSettled.value != nullptr, "VFG exit settled event");
    session->view = view;
    guard.p = nullptr;
    session->child = process.release();
    session->mapping = mapping.release();
    session->job = job.release();
    session->exitSettledEvent = exitSettled.release();
    session->logPath = log;
    session->observer = std::jthread([s = session.get()] {
        WaitForSingleObject(s->child, INFINITE);
        const auto reason = read_exit_reason(*s->view);
        const auto wdMs = InterlockedCompareExchange64(&s->view->watchdogElapsedMs, 0, 0);
        const auto wdInit = InterlockedCompareExchange(&s->view->watchdogInitializing, 0, 0) != 0;
        const auto forced = InterlockedCompareExchange(&s->view->forceTerminated, 0, 0) != 0;
        const auto drainFailed = InterlockedCompareExchange(&s->view->drainFailed, 0, 0) != 0;
        std::string diag;
        if (drainFailed) diag += "event=error message=presenter_drain_failed\n";
        if (wdMs > 0) {
            char line[128];
            const int n = snprintf(line, sizeof(line),
                "event=watchdog_timeout initializing=%d elapsed_ms=%lld\n",
                wdInit ? 1 : 0, static_cast<long long>(wdMs));
            if (n > 0) diag.append(line, static_cast<size_t>(n));
        }
        if (forced) {
            char line[128];
            const int n = snprintf(line, sizeof(line),
                "event=shutdown_force_terminate watchdog=%d exit_reason=%ld\n",
                reason == ExitReason::Watchdog, static_cast<LONG>(reason));
            if (n > 0) diag.append(line, static_cast<size_t>(n));
        }
        if (!diag.empty()) detail::write_event_bounded(s->logPath, diag, 150);
        SetEvent(s->exitSettledEvent);
    });
    session_ = std::move(session);
    Handle relaunchSettled{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    require(relaunchSettled.value != nullptr, "VFG relaunch settled event");
    // Start relaunchWorker_ last, after session_ is committed, so constructor errors never deadlock unwind.
    if (!fallback && backend_supports_auto_fallback(options.backend)) {
        // The recovery mode is decided when the child exits: an XeFG session
        // whose count setter failed non-argument reopens as stock 2x with the
        // same runtime, while every other failure keeps the 1x path.
        auto recovery = options_;
        relaunchWorker_ = std::jthread([this, recovery = std::move(recovery)] { run_fallback(recovery); });
    }
    relaunchSettledEvent_ = relaunchSettled.release();
}

ipc::Peer Controller::peer() const { return ipc::identity(session_->child); }
bool Controller::alive() const noexcept { return session_ && WaitForSingleObject(session_->child, 0) == WAIT_TIMEOUT; }
bool Controller::exited() const noexcept
{
    return relaunchState_.load() != RelaunchState::InFlight &&
        relaunchState_.load() != RelaunchState::Ready &&
        session_ && WaitForSingleObject(session_->child, 0) == WAIT_OBJECT_0;
}
bool Controller::await_exit_cleanup(DWORD timeoutMs) const noexcept
{
    return session_ && session_->exitSettledEvent &&
        WaitForSingleObject(session_->exitSettledEvent, timeoutMs) == WAIT_OBJECT_0;
}
bool Controller::log_write_in_flight() const noexcept
{
    return session_ && session_->view &&
        InterlockedCompareExchange(&session_->view->logWriteInFlight, 0, 0) > 0;
}
bool Controller::request_resize() noexcept
{
    return session_ && session_->view && InterlockedCompareExchange64(&session_->view->state, 2, 1) == 1;
}
bool Controller::resize_drained() const noexcept
{
    return session_ && session_->view && InterlockedCompareExchange64(&session_->view->state, 3, 3) == 3;
}
ExitReason Controller::exit_reason() const noexcept
{
    return session_ && session_->view ? read_exit_reason(*session_->view) : ExitReason::None;
}

void Controller::request_stop(bool userStop) noexcept
{
    stopRequested_.store(true);
    if (session_ && session_->view) {
        if (userStop) stamp_exit_reason(*session_->view, ExitReason::UserClosed);
        InterlockedExchange64(&session_->view->state, -1);
    }
    wakeRelaunch_.store(true);
    wakeRelaunch_.notify_one();
}

void Controller::stop(bool userStop) noexcept
{
    request_stop(userStop);
    if (relaunchWorker_.joinable()) relaunchWorker_.join();
    replacement_.reset();
    relaunchState_.store(RelaunchState::Idle);
    if (relaunchSettledEvent_) SetEvent(relaunchSettledEvent_);
}

bool Controller::is_fault_or_watchdog_exit() const noexcept
{
    const auto reason = exit_reason();
    return reason == ExitReason::Fault || reason == ExitReason::Watchdog;
}

bool Controller::can_recover() const noexcept
{
    return backend_supports_auto_fallback(options_.backend) && !fallbackRestarted_ && !stopRequested_.load() &&
        exit_reason() != ExitReason::UserClosed;
}

bool Controller::begin_async_fallback_relaunch(bool forceFaultOnTimeout) noexcept
{
    if (!can_recover() || (!forceFaultOnTimeout && !is_fault_or_watchdog_exit() && alive())) return false;
    if (forceFaultOnTimeout && session_ && session_->view) stamp_exit_reason(*session_->view, ExitReason::Fault);
    if (exit_reason() == ExitReason::UserClosed) return false;
    fallbackRestarted_ = true;
    if (relaunchSettledEvent_) ResetEvent(relaunchSettledEvent_);
    relaunchState_.store(RelaunchState::InFlight);
    wakeRelaunch_.store(true);
    wakeRelaunch_.notify_one();
    return true;
}

void Controller::run_fallback(LaunchOptions recovery)
{
    wakeRelaunch_.wait(false);
    if (stopRequested_.load() || exit_reason() == ExitReason::UserClosed) return;
    try {
        if (alive()) {
            // Ask the presenter to stop and give it the same bounded teardown
            // budget as its worker before forcing the fallback. The wait stays
            // responsive to stop so OBS shutdown never joins a full budget.
            InterlockedExchange64(&session_->view->state, -1);
            const auto deadline = GetTickCount64() + teardown_budget_ms;
            while (alive() && !stopRequested_.load() && GetTickCount64() < deadline)
                WaitForSingleObject(session_->child, 50);
            if (alive()) TerminateProcess(session_->child, 2);
        }
        require(WaitForSingleObject(session_->child, 1000) == WAIT_OBJECT_0, "VFG faulted child reap");
        await_exit_cleanup(200);
        if (stopRequested_.load() || exit_reason() == ExitReason::UserClosed) return;
        if (stopRequested_.load()) return;
        const LONG refusal = session_ && session_->view
            ? InterlockedCompareExchange(&session_->view->xefgRefusalCode, 0, 0) : 0;
        // A non-argument count-setter failure is the one case that retries with
        // the provider still admitted: the stock-2x child keeps xessRuntimeDir,
        // initializes with one interpolation and never calls the setter. An
        // INVALID_ARGUMENT refusal is an out-of-range request, not a fault, and
        // an admission failure has no refusal code at all.
        const bool stockCount = recovery.backend == Backend::XeFg && recovery.multiplier > 2 &&
            refusal != 0 && refusal != xefg_invalid_argument;
        if (stockCount) {
            recovery.multiplier = 2;
            recovery.xefgStockCount = true;
            write_event(("event=controller_xefg_stock_2x_relaunch requested=" +
                std::to_string(options_.multiplier) + " refusal=" + std::to_string(refusal) + "\n").c_str());
        } else {
            recovery.multiplier = 1;
            clear_backend_fields(recovery);
            write_event("event=controller_auto_fallback_1x_relaunch\n");
        }
        replacement_.reset(new Controller(recovery, true));
        if (stopRequested_.load()) replacement_.reset();
        relaunchState_.store(replacement_ ? RelaunchState::Ready : RelaunchState::Failed);
        if (relaunchSettledEvent_) SetEvent(relaunchSettledEvent_);
    } catch (const std::exception&) {
        relaunchState_.store(RelaunchState::Failed);
        if (relaunchSettledEvent_) SetEvent(relaunchSettledEvent_);
    }
}

RelaunchState Controller::poll_async_fallback_relaunch() noexcept
{
    const auto result = relaunchState_.load();
    if (result == RelaunchState::Ready && !stopRequested_.load()) {
        std::swap(session_, replacement_->session_);
        if (replacement_->options_.xefgStockCount) {
            options_.multiplier = 2;
            options_.xefgStockCount = true;
        } else {
            options_.multiplier = 1;
            clear_backend_fields(options_);
        }
        ++launchEpoch_;
        sync_live_settings();
        relaunchState_.store(RelaunchState::Idle);
    }
    return result;
}

bool Controller::await_async_fallback_relaunch(DWORD timeoutMs) noexcept
{
    return relaunchSettledEvent_ && WaitForSingleObject(relaunchSettledEvent_, timeoutMs) == WAIT_OBJECT_0;
}

void Controller::set_fps_overlay(uint32_t pos) noexcept
{
    options_.fpsOverlay = pos;
    if (session_ && session_->view) InterlockedExchange(&session_->view->fpsOverlay, static_cast<LONG>(pos));
}
void Controller::set_low_latency(uint32_t on) noexcept
{
    options_.lowLatency = on;
    if (session_ && session_->view) InterlockedExchange(&session_->view->lowLatency, static_cast<LONG>(on));
}
void Controller::set_hide_from_capture(uint32_t hide) noexcept
{
    options_.hideFromCapture = hide ? 1u : 0u;
    if (session_ && session_->view)
        InterlockedExchange(&session_->view->hideFromCapture, static_cast<LONG>(options_.hideFromCapture));
}
void Controller::set_hud_lock(uint32_t on) noexcept
{
    options_.hudLock = on != 0;
    if (session_ && session_->view) InterlockedExchange(&session_->view->hudLock, static_cast<LONG>(options_.hudLock));
}
void Controller::set_pacing_repair(uint32_t on) noexcept
{
    options_.pacingRepair = on != 0;
    if (session_ && session_->view)
        InterlockedExchange(&session_->view->pacingRepair, static_cast<LONG>(options_.pacingRepair));
}
void Controller::set_adaptive_fg(uint32_t on) noexcept
{
    options_.adaptiveFg = on != 0;
    if (session_ && session_->view)
        InterlockedExchange(&session_->view->adaptiveFg, static_cast<LONG>(options_.adaptiveFg));
}
void Controller::set_adaptive_target_fps(uint32_t fps) noexcept
{
    options_.adaptiveTargetFps = fps <= LONG_MAX ? fps : 0;
    if (session_ && session_->view)
        InterlockedExchange(&session_->view->adaptiveTargetFps, static_cast<LONG>(options_.adaptiveTargetFps));
}
void Controller::set_dedup_mode(uint32_t mode) noexcept
{
    if (!is_valid_dedup_mode(mode)) return;
    options_.dedupMode = mode;
    if (session_ && session_->view) InterlockedExchange(&session_->view->dedupMode, static_cast<LONG>(mode));
}
void Controller::set_live_anchor(uint32_t on) noexcept
{
    if (!is_valid_live_anchor(on)) return;
    options_.liveAnchor = on;
    if (session_ && session_->view) InterlockedExchange(&session_->view->liveAnchor, static_cast<LONG>(on));
}
void Controller::set_multiplier(uint32_t mult) noexcept
{
    if (mult == 0 || mult > 6) return;
    options_.multiplier = mult;
    if (session_ && session_->view)
        InterlockedExchange(&session_->view->xefgRequestMultiplier,
            options_.backend == Backend::XeFg && !options_.xefgStockCount && sdr_rgba8(*session_->view)
                ? static_cast<LONG>(mult) : 0);
}
LiveSettings Controller::live_settings() const noexcept
{
    LiveSettings result{};
    auto* view = session_ && session_->view ? session_->view : nullptr;
    if (view) {
        result.multiplier = view->multiplier;
        result.quality = view->quality;
        result.dedupMode = static_cast<uint32_t>(InterlockedCompareExchange(&view->dedupMode, 0, 0));
        result.liveAnchor = static_cast<uint32_t>(InterlockedCompareExchange(&view->liveAnchor, 0, 0));
        result.xefgStabilityMask = static_cast<uint32_t>(InterlockedCompareExchange(&view->xefgStabilityMask, 0, 0));
        result.sharedNvofEnabled = static_cast<uint32_t>(InterlockedCompareExchange(&view->sharedNvofEnabled, 0, 0));
        result.vfgPerfOptimized = view->vfgPerfOptimized;
        result.vfgFlowResolution = view->vfgFlowResolution;
        result.fgSmooth = view->fgSmooth;
        result.subtitleHold = view->subtitleHold;
        result.dynamicHud = view->dynamicHud;
        result.fgAntiFlicker = view->fgAntiFlicker;
        result.borderGuard = view->borderGuard;
        result.vfgBackoffMaxSec = view->vfgBackoffMaxSec;
        result.shapeFormat = view->shapeFormat;
        result.shapeColorSpace = view->shapeColorSpace;
        result.xefgRequested = static_cast<uint32_t>(InterlockedCompareExchange(&view->xefgRequested, 0, 0));
        result.xefgConfigured = static_cast<uint32_t>(InterlockedCompareExchange(&view->xefgConfigured, 0, 0));
        result.xefgObserved = static_cast<uint32_t>(InterlockedCompareExchange(&view->xefgObserved, 0, 0));
        result.xefgRequestMultiplier =
            static_cast<uint32_t>(InterlockedCompareExchange(&view->xefgRequestMultiplier, 0, 0));
        result.xefgRefusalCode = InterlockedCompareExchange(&view->xefgRefusalCode, 0, 0);
        result.dlssgState = static_cast<uint32_t>(InterlockedCompareExchange(&view->dlssgState, 0, 0));
        result.dlssgMaxMultiplier = static_cast<uint32_t>(InterlockedCompareExchange(&view->dlssgMaxMultiplier, 0, 0));
        std::copy_n(std::begin(view->xessRuntimeDir), ARRAYSIZE(result.xessRuntimeDir), result.xessRuntimeDir);
        std::copy_n(std::begin(view->dmlRuntimeDir), ARRAYSIZE(result.dmlRuntimeDir), result.dmlRuntimeDir);
        std::copy_n(std::begin(view->dlssgDllPath), ARRAYSIZE(result.dlssgDllPath), result.dlssgDllPath);
    } else {
        result.multiplier = options_.multiplier;
        result.quality = static_cast<uint32_t>(options_.quality);
        result.dedupMode = options_.dedupMode;
        result.liveAnchor = options_.liveAnchor;
        result.xefgStabilityMask = xefg_stability_mask_for(options_.backend, options_.xefgStabilityMask);
        result.sharedNvofEnabled = options_.sharedNvofEnabled;
        result.vfgPerfOptimized = options_.vfgPerfOptimized;
        result.vfgFlowResolution = options_.vfgFlowResolution;
        result.fgSmooth = options_.fgSmooth;
        result.subtitleHold = options_.subtitleHold;
        result.dynamicHud = options_.dynamicHud;
        result.fgAntiFlicker = options_.fgAntiFlicker;
        result.borderGuard = options_.borderGuard;
        result.vfgBackoffMaxSec = options_.vfgBackoffMaxSec;
        result.xefgRequestMultiplier = options_.backend == Backend::XeFg && !options_.xefgStockCount
            ? std::clamp<uint32_t>(options_.multiplier, 1u, backend_multiplier_limit(options_.backend)) : 0u;
        std::copy(options_.xessRuntimeDir.begin(), options_.xessRuntimeDir.end(), result.xessRuntimeDir);
        std::copy(options_.dmlRuntimeDir.begin(), options_.dmlRuntimeDir.end(), result.dmlRuntimeDir);
        std::copy(options_.dlssgDllPath.begin(), options_.dlssgDllPath.end(), result.dlssgDllPath);
    }
    return result;
}

void Controller::sync_live_settings() noexcept
{
    set_fps_overlay(options_.fpsOverlay);
    set_low_latency(options_.lowLatency);
    set_hide_from_capture(options_.hideFromCapture);
    set_hud_lock(options_.hudLock);
    set_pacing_repair(options_.pacingRepair);
    set_adaptive_fg(options_.adaptiveFg);
    set_adaptive_target_fps(options_.adaptiveTargetFps);
    set_dedup_mode(options_.dedupMode);
    set_live_anchor(options_.liveAnchor);
}

Controller::~Controller()
{
    stop();
    session_.reset();
    if (relaunchSettledEvent_) CloseHandle(relaunchSettledEvent_);
}

bool Controller::offer(const ipc::Offer& offer, const ipc::Shape& shape, LUID adapter) noexcept
{
    if (!session_ || !session_->view || offer.mapping.size() >= ARRAYSIZE(session_->view->mapping)) return false;
    auto* view = session_->view;
    const auto prior = InterlockedCompareExchange64(&view->state, 0, 0);
    if (prior != 0 && prior != 3) return false;
    view->generation = offer.generation;
    view->width = shape.width;
    view->height = shape.height;
    view->shapeFormat = static_cast<uint32_t>(shape.format);
    view->shapeColorSpace = static_cast<uint32_t>(shape.colorSpace);
    view->splitCompare = shape.splitCompare ? 1u : 0u;
    view->quality = static_cast<uint32_t>(options_.quality);
    view->multiplier = sdr_rgba8(*view) || hdr_dml_candidate(*view) || hdr_dlssg_candidate(*view)
        ? std::clamp<uint32_t>(options_.multiplier, 1, backend_multiplier_limit(options_.backend)) : 1u;
    view->adapter = adapter;
    InterlockedExchange(&view->fpsOverlay, static_cast<LONG>(std::min<uint32_t>(options_.fpsOverlay, 2)));
    InterlockedExchange(&view->lowLatency, static_cast<LONG>(options_.lowLatency ? 1u : 0u));
    InterlockedExchange(&view->gpuPriority, static_cast<LONG>(options_.gpuPriority ? 1u : 0u));
    InterlockedExchange(&view->hideFromCapture, static_cast<LONG>(options_.hideFromCapture ? 1u : 0u));
    InterlockedExchange(&view->dedupMode, static_cast<LONG>(options_.dedupMode));
    InterlockedExchange(&view->liveAnchor, static_cast<LONG>(options_.liveAnchor));
    InterlockedExchange(&view->xefgStabilityMask,
        static_cast<LONG>(xefg_stability_mask_for(options_.backend, options_.xefgStabilityMask)));
    InterlockedExchange(&view->xefgRequestMultiplier, options_.backend == Backend::XeFg &&
        !options_.xefgStockCount && sdr_rgba8(*view) ? static_cast<LONG>(view->multiplier) : 0);
    InterlockedExchange(&view->sharedNvofEnabled, static_cast<LONG>(options_.sharedNvofEnabled));
    wcscpy_s(view->mapping, offer.mapping.c_str());
    if (!options_.monitorId.empty() && options_.monitorId.size() < ARRAYSIZE(view->monitorId)) {
        wcscpy_s(view->monitorId, options_.monitorId.c_str());
    } else {
        view->monitorId[0] = L'\0';
    }
    return InterlockedCompareExchange64(&view->state, 1, prior) == prior;
}
} // namespace nr::fg::vfg
