// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace nr::fg::vfg {
// NVIDIA Reflex + D3DKMT GPU priority helper (dynamic loading; safe no-op if unavailable)
namespace detail {
#pragma pack(push, 8)
struct NvSetSleepModeParamsV1 {
    uint32_t version;
    uint8_t bLowLatencyMode;
    uint8_t bLowLatencyBoost;
    uint32_t minimumIntervalUs;
    uint8_t bUseMarkersToOptimize;
    uint8_t bUseMinQueueTime;
    uint8_t rsvd[30];
};
struct NvLatencyMarkerParamsV1 {
    uint32_t version;
    uint64_t frameID;
    uint32_t markerType;
    uint8_t rsvd[64];
};
struct NvAsyncFrameMarkerParamsV1 {
    uint32_t version;
    uint64_t frameID;
    uint32_t markerType;
    uint64_t presentFrameID;
    uint8_t vendorInternal;
    uint8_t rsvd[55];
};
#pragma pack(pop)

template <class T> constexpr uint32_t make_nvapi_ver(uint32_t v) noexcept {
    return static_cast<uint32_t>(sizeof(T)) | (v << 16);
}

constexpr uint32_t idInitialize = 0x0150E828u;
constexpr uint32_t idUnload = 0xD22BDD7Eu;
constexpr uint32_t idSetSleepMode = 0xAC1CA9E0u;
constexpr uint32_t idSleep = 0x852CD1D2u;
constexpr uint32_t idSetLatencyMarker = 0xD9984C05u;
constexpr uint32_t idNotifyOobQueue = 0x03D6E8CBu;
constexpr uint32_t idSetAsyncMarker = 0x13C98F73u;
} // namespace detail

enum class ReflexMarker : uint32_t {
    SimulationStart = 0,
    SimulationEnd = 1,
    RenderSubmitStart = 2,
    RenderSubmitEnd = 3,
    PresentStart = 4,
    PresentEnd = 5,
    OutOfBandRenderSubmitStart = 9,
    OutOfBandRenderSubmitEnd = 10,
    OutOfBandPresentStart = 11,
    OutOfBandPresentEnd = 12
};

struct GpuPriorityReadback {
    uint32_t mode{};
    int d3dkmtRequested{2};
    int d3dkmtActual{-1};
    LONG d3dkmtStatus{};
    const char* d3dkmtState{"UNKNOWN"};
    int d3dQueueRequested{0};
    int d3dQueueActual{0};
    const char* d3dState{"NORMAL"};
    int cudaStreamRequested{0};
    int cudaStreamActual{0};
    const char* cudaState{"NORMAL"};
};

constexpr int d3d_queue_priority_for_mode(uint32_t splitMode, bool legacyHigh) noexcept
{
    if (splitMode >= 4u) return legacyHigh ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    return (splitMode == 1u || splitMode == 3u) ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
}

constexpr int cuda_stream_priority_for_mode(uint32_t splitMode) noexcept
{
    return (splitMode == 1u || splitMode == 3u || splitMode == 4u) ? -1 : 0;
}

struct D3dkmtPriorityResult {
    int requested{2};
    int actual{-1};
    LONG status{};
    const char* state{"UNKNOWN"};
};

inline D3dkmtPriorityResult set_d3dkmt_process_priority(int requested, FILE* log = nullptr) noexcept {
    D3dkmtPriorityResult out{};
    out.requested = requested;
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi) {
        out.state = "PRIORITY_UNSUPPORTED";
        return out;
    }
    using SetPrioFn = LONG(NTAPI*)(HANDLE, int);
    using GetPrioFn = LONG(NTAPI*)(HANDLE, int*);
    auto setFn = reinterpret_cast<SetPrioFn>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
    auto getFn = reinterpret_cast<GetPrioFn>(GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass"));
    if (!setFn) {
        out.state = "PRIORITY_UNSUPPORTED";
        return out;
    }
    out.status = setFn(GetCurrentProcess(), requested);
    if (getFn) (void)getFn(GetCurrentProcess(), &out.actual);
    if (out.status == 0) out.state = "OK";
    else if (static_cast<unsigned long>(out.status) == 0xC00000BBul ||
             static_cast<unsigned long>(out.status) == 0xC0000022ul ||
             static_cast<unsigned long>(out.status) == 0xC0000061ul) out.state = "PRIORITY_UNSUPPORTED";
    else out.state = "APPLY_FAILED";
    if (log) {
        fprintf(log, "event=gpu_priority_change requested=%d actual=%d ntstatus=0x%08lX state=%s\n",
            out.requested, out.actual, static_cast<unsigned long>(out.status), out.state);
    }
    return out;
}

inline GpuPriorityReadback set_gpu_process_priority_mode(uint32_t splitMode, bool legacyHigh, FILE* log) noexcept {
    GpuPriorityReadback out{};
    out.mode = splitMode;
    out.d3dQueueRequested = d3d_queue_priority_for_mode(splitMode, legacyHigh);
    out.cudaStreamRequested = cuda_stream_priority_for_mode(splitMode);

    if (splitMode >= 4u && legacyHigh) {
        // Veyra Realtime Priority (5) with graceful fallback 5 -> 4 (HIGH) -> 3 (ABOVE_NORMAL).
        out.d3dkmtRequested = 5;
        D3dkmtPriorityResult res = set_d3dkmt_process_priority(5);
        if (res.status != 0) res = set_d3dkmt_process_priority(4);
        if (res.status != 0) res = set_d3dkmt_process_priority(3);
        out.d3dkmtActual = res.actual;
        out.d3dkmtStatus = res.status;
        out.d3dkmtState = res.state;
    } else {
        const bool wantD3dkmtHigh = splitMode <= 3u ? (splitMode == 2u || splitMode == 3u) : legacyHigh;
        out.d3dkmtRequested = wantD3dkmtHigh ? 3 : 2;
        const D3dkmtPriorityResult res = set_d3dkmt_process_priority(out.d3dkmtRequested);
        out.d3dkmtActual = res.actual;
        out.d3dkmtStatus = res.status;
        out.d3dkmtState = res.state;
    }

    if (log) {
        fprintf(log,
            "event=gpu_priority mode=%u requested=%d actual=%d ntstatus=0x%08lX state=%s "
            "d3d_req=%d cuda_req=%d\n",
            out.mode, out.d3dkmtRequested, out.d3dkmtActual, static_cast<unsigned long>(out.d3dkmtStatus),
            out.d3dkmtState, out.d3dQueueRequested, out.cudaStreamRequested);
    }
    return out;
}

inline void set_gpu_process_priority(bool high, FILE* log) noexcept {
    (void)set_gpu_process_priority_mode(high ? 3u : 0u, high, log);
}

class ReflexContext final {
    using QueryFn = void*(__cdecl*)(uint32_t);
    using InitFn = int(__cdecl*)();
    using UnloadFn = int(__cdecl*)();
    using SetSleepFn = int(__cdecl*)(IUnknown*, const detail::NvSetSleepModeParamsV1*);
    using SleepFn = int(__cdecl*)(IUnknown*);
    using MarkerFn = int(__cdecl*)(IUnknown*, const detail::NvLatencyMarkerParamsV1*);
    using NotifyOobFn = int(__cdecl*)(ID3D12CommandQueue*, uint32_t);
    using AsyncMarkerFn = int(__cdecl*)(ID3D12CommandQueue*, const detail::NvAsyncFrameMarkerParamsV1*);

    HMODULE nvapi_{};
    InitFn init_{};
    UnloadFn unload_{};
    SetSleepFn setSleep_{};
    SleepFn sleep_{};
    MarkerFn marker_{};
    NotifyOobFn notifyOob_{};
    AsyncMarkerFn asyncMarker_{};
    IUnknown* device_{};
    ID3D12CommandQueue* oobQueue_{};
    bool initialized_{};
    bool enabled_{};
    bool sleepDisabledFallback_{};
    unsigned slowSleepStreak_{};
    FILE* log_{};

public:
    ReflexContext(ID3D12Device* dev, ID3D12CommandQueue* drawQueue, FILE* log) : device_(dev), oobQueue_(drawQueue), log_(log) {
        nvapi_ = LoadLibraryW(L"nvapi64.dll");
        if (!nvapi_) return;
        auto query = reinterpret_cast<QueryFn>(GetProcAddress(nvapi_, "nvapi_QueryInterface"));
        if (!query) return;
        init_ = reinterpret_cast<InitFn>(query(detail::idInitialize));
        unload_ = reinterpret_cast<UnloadFn>(query(detail::idUnload));
        setSleep_ = reinterpret_cast<SetSleepFn>(query(detail::idSetSleepMode));
        sleep_ = reinterpret_cast<SleepFn>(query(detail::idSleep));
        marker_ = reinterpret_cast<MarkerFn>(query(detail::idSetLatencyMarker));
        notifyOob_ = reinterpret_cast<NotifyOobFn>(query(detail::idNotifyOobQueue));
        asyncMarker_ = reinterpret_cast<AsyncMarkerFn>(query(detail::idSetAsyncMarker));
        if (!init_ || init_() != 0) return;
        initialized_ = true;
        if (notifyOob_ && oobQueue_) {
            const int st = notifyOob_(oobQueue_, 1u);
            if (log_) fprintf(log_, "event=reflex_oob_queue status=%d\n", st);
        }
    }

    ~ReflexContext() {
        detach_gpu();
        if (initialized_ && unload_) (void)unload_();
        if (nvapi_) FreeLibrary(nvapi_);
    }

    void detach_gpu() noexcept {
        if (enabled_) set_sleep_mode(false);
        device_ = nullptr;
        oobQueue_ = nullptr;
    }

    ReflexContext(const ReflexContext&) = delete;
    ReflexContext& operator=(const ReflexContext&) = delete;

    void set_sleep_mode(bool enable) noexcept {
        if (!initialized_ || !setSleep_ || !device_) return;
        detail::NvSetSleepModeParamsV1 p{};
        p.version = detail::make_nvapi_ver<detail::NvSetSleepModeParamsV1>(1);
        p.bLowLatencyMode = enable ? 1u : 0u;
        p.bLowLatencyBoost = 0u; // Veyra 2.1.6: Off/On without Boost
        p.minimumIntervalUs = 0u;
        p.bUseMarkersToOptimize = enable ? 1u : 0u;
        const int st = setSleep_(device_, &p);
        enabled_ = enable && st == 0;
        if (log_) fprintf(log_, "event=reflex_mode enabled=%d status=%d\n", enabled_ ? 1 : 0, st);
    }

    void sleep(uint64_t nowNs, uint64_t(*clockFn)() noexcept) noexcept {
        if (!initialized_ || !enabled_ || sleepDisabledFallback_ || !sleep_ || !device_) return;
        const uint64_t t0 = nowNs;
        (void)sleep_(device_);
        const uint64_t dtMs = (clockFn() - t0) / 1000000ULL;
        if (dtMs > 50ULL) {
            if (++slowSleepStreak_ >= 3u) {
                sleepDisabledFallback_ = true;
                if (log_) fprintf(log_, "event=reflex_sleep_fallback reason=long_sleep dt_ms=%llu\n", static_cast<unsigned long long>(dtMs));
            }
        } else {
            slowSleepStreak_ = 0;
        }
    }

    void marker(ReflexMarker kind, uint64_t frameId) noexcept {
        if (!initialized_ || !enabled_ || !marker_ || !device_) return;
        detail::NvLatencyMarkerParamsV1 p{};
        p.version = detail::make_nvapi_ver<detail::NvLatencyMarkerParamsV1>(1);
        p.frameID = frameId;
        p.markerType = static_cast<uint32_t>(kind);
        (void)marker_(device_, &p);
    }

    void oob_marker(ReflexMarker kind, uint64_t frameId, uint64_t presentFrameId) noexcept {
        if (!initialized_ || !enabled_ || !asyncMarker_ || !oobQueue_) return;
        detail::NvAsyncFrameMarkerParamsV1 p{};
        p.version = detail::make_nvapi_ver<detail::NvAsyncFrameMarkerParamsV1>(1);
        p.frameID = frameId;
        p.markerType = static_cast<uint32_t>(kind);
        p.presentFrameID = presentFrameId;
        (void)asyncMarker_(oobQueue_, &p);
    }
};
} // namespace nr::fg::vfg
