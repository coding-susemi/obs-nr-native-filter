// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_vfg_session.h"
#include <string>
#include <atomic>
#include <memory>
#include <thread>

namespace nr::fg::vfg {
struct LaunchOptions {
    uint32_t multiplier = 2; // 1 = off (original), 2..6 = VFG
    Quality quality = Quality::Medium;
    std::wstring monitorId;  // empty = auto
    uint32_t fpsOverlay = 1;  // 0 = off, 1 = top-left, 2 = top-right
    uint32_t lowLatency = 1;  // 0 = off, 1 = NVIDIA Reflex on
    uint32_t gpuPriority = 1; // 0 = normal, 1 = high
    uint32_t hideFromCapture = 0; // 0 = capturable (WDA_NONE), 1 = hide from capture (0x11)
    Backend backend{};
    uint32_t gpuShotChange{};
    std::wstring xessRuntimeDir;
    uint32_t xefgStabilityMask{}, sharedNvofEnabled{};
    uint32_t hudLock{}, pacingRepair{}, adaptiveFg{}, adaptiveTargetFps{};
    uint32_t dedupMode = 0; // DedupMode: 0 = off/exact, 1 = auto, 5 = 60->30 adaptive, 6 = 60->30 fixed
    uint32_t liveAnchor = 0; // 0 = off, 1 = live clock phase-lock
    uint64_t transportIntervalNs = 0; // OBS video tick in ns; 0 = presenter default pacing
    uint32_t pacingMode = 0;
    uint32_t rifeFlowMode = 0;
    uint32_t rifePrecision = 0;
    uint32_t xefgSceneThresholdMilli = 700;
    uint32_t xefgUiMode = 0;
    uint32_t smoothMotionDrs = 0;
    uint32_t cudaGraphEnabled = 0;
    uint32_t prioritySplitMode = 0;
    std::wstring dmlRuntimeDir;
    std::wstring dlssgDllPath;
    uint32_t vfgPerfOptimized = 1;
    uint32_t vfgFlowResolution = default_vfg_flow_resolution;
    uint32_t fgSmooth = 0;
    uint32_t subtitleHold = 0;
    uint32_t dynamicHud = 0;
    uint32_t fgAntiFlicker = 0;
    uint32_t borderGuard = 0;
    uint32_t vfgBackoffMaxSec = default_vfg_backoff_max_sec;
    uint32_t adapterVendorId = 0; // 0 = auto-query primary DXGI hardware adapter
    // Stock-2x recovery child: keeps the XeFG runtime, initializes with one
    // interpolation and publishes no live count request, so a provider whose
    // count setter already failed is never asked again.
    bool xefgStockCount{};
};
struct LiveSettings {
    uint32_t multiplier{};
    uint32_t quality{};
    uint32_t dedupMode{};
    uint32_t liveAnchor{};
    uint32_t xefgStabilityMask{}, sharedNvofEnabled{};
    uint32_t vfgPerfOptimized{}, vfgFlowResolution{};
    uint32_t fgSmooth{}, subtitleHold{}, dynamicHud{}, fgAntiFlicker{}, borderGuard{};
    uint32_t vfgBackoffMaxSec{};
    uint32_t shapeFormat{}, shapeColorSpace{};
    // XeFG telemetry copied from the session; 0 = no sample yet.
    uint32_t xefgRequested{}, xefgConfigured{}, xefgObserved{}, xefgRequestMultiplier{};
    LONG xefgRefusalCode{};
    uint32_t dlssgState{}, dlssgMaxMultiplier{};
    wchar_t xessRuntimeDir[520]{};
    wchar_t dmlRuntimeDir[260]{};
    wchar_t dlssgDllPath[520]{};
};
enum class RelaunchState { Idle, InFlight, Ready, Failed };
class Controller final {
    struct ChildSession;
    std::unique_ptr<ChildSession> session_;
    LaunchOptions options_;
    std::atomic<RelaunchState> relaunchState_{RelaunchState::Idle};
    std::atomic_bool stopRequested_{false}, wakeRelaunch_{false};
    bool fallbackRestarted_{};
    uint64_t launchEpoch_{1};
    std::unique_ptr<Controller> replacement_;
    std::jthread relaunchWorker_;
    HANDLE relaunchSettledEvent_{};
    Controller(const LaunchOptions&, bool fallback);
    void run_fallback(LaunchOptions options);
    void sync_live_settings() noexcept;
public:
    explicit Controller(const LaunchOptions& options);
    ~Controller();
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;
    ipc::Peer peer() const;
    bool alive() const noexcept;
    bool exited() const noexcept;
    bool await_exit_cleanup(DWORD timeoutMs = 300) const noexcept;
    bool log_write_in_flight() const noexcept;
    bool offer(const ipc::Offer&, const ipc::Shape&, LUID) noexcept;
    bool request_resize() noexcept;
    bool resize_drained() const noexcept;
    void request_stop(bool userStop = false) noexcept;
    void stop(bool userStop = false) noexcept;
    ExitReason exit_reason() const noexcept;
    bool is_fault_or_watchdog_exit() const noexcept;
    bool can_recover() const noexcept;
    bool begin_async_fallback_relaunch(bool forceFaultOnTimeout = false) noexcept;
    RelaunchState poll_async_fallback_relaunch() noexcept;
    // Blocks until an in-flight fallback relaunch settles (Ready/Failed) or the
    // timeout expires. poll_async_fallback_relaunch() still consumes Ready.
    bool await_async_fallback_relaunch(DWORD timeoutMs) noexcept;
    void set_fps_overlay(uint32_t pos) noexcept;
    void set_low_latency(uint32_t on) noexcept;
    void set_hide_from_capture(uint32_t hide) noexcept;
    void set_hud_lock(uint32_t on) noexcept;
    void set_pacing_repair(uint32_t on) noexcept;
    void set_adaptive_fg(uint32_t on) noexcept;
    void set_adaptive_target_fps(uint32_t fps) noexcept;
    void set_dedup_mode(uint32_t mode) noexcept;
    void set_live_anchor(uint32_t on) noexcept;
    // Publishes a live multiplier request for the running XeFG session; the
    // presenter reads it from shared memory instead of requiring a relaunch.
    void set_multiplier(uint32_t mult) noexcept;
    LiveSettings live_settings() const noexcept;
    static std::wstring find_runtime_dir();
    static std::wstring find_dml_runtime_dir();
    static std::wstring find_dlssg_dll_path(std::wstring_view customPath = {});
    static bool validate_dlssg_dll(std::wstring_view path, std::string& reason) noexcept;
    static bool has_cuda_runtime_dlls(const std::wstring& dir) noexcept;
    static bool has_dml_runtime_dlls(const std::wstring& dir) noexcept;
    static uint32_t primary_adapter_vendor_id() noexcept;
};
namespace detail {
struct WriteEventStatus {
    bool opened{};
    bool pended{};
    bool cancelled{};
    bool aborted{};
    bool deferredToPool{};
    bool timedOut{};
};
struct WriteTestHooks {
    HANDLE reapedEvent{};
    HANDLE stallBeforeIoEvent{};
    bool failPoolPrep{};
    bool skipCancelIoEx{};
};
WriteEventStatus write_event_bounded(const std::wstring& path, const std::string& text,
    DWORD timeoutMs = 150, const WriteTestHooks* hooks = nullptr) noexcept;
// Presenter log path. The default %TEMP% path is truncated once per process so
// a stale unbounded log never survives into a new session; an explicit
// OBS_NR_VFG_LOG path is returned untouched.
std::wstring resolve_log_path();
}
} // namespace nr::fg::vfg
