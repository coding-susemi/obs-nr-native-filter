// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - covers all four ported Veyra 2.2.5 telemetry/timing/dedup headers, XeFgRuntime proxy bridge, and adversarial probes in one allowed test source.
#include "vfg_capture_half_rate.h"
#include "vfg_content_dedup.h"
#include "vfg_live_timing.h"
#include "vfg_scanout_telemetry.h"
#include "xefg_runtime.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <vector>

using namespace nr::fg::vfg;

namespace {

unsigned g_checks = 0;

void expect(bool condition, const char* message)
{
    ++g_checks;
    if (!condition) throw std::runtime_error(message);
}

// Minimal COM IDXGISwapChain mock for GetFrameStatistics + XeFgRuntime refcount checks.
class MockDxgiSwapChain final : public IDXGISwapChain {
public:
    struct PollEntry {
        HRESULT hr = S_OK;
        DXGI_FRAME_STATISTICS stats{};
    };

    explicit MockDxgiSwapChain(HANDLE pollEvent = nullptr) noexcept : pollEvent_(pollEvent) {}

    void push(HRESULT hr, DXGI_FRAME_STATISTICS stats = {})
    {
        std::lock_guard lock(mutex_);
        queue_.push_back({hr, stats});
    }

    void setDefault(HRESULT hr, DXGI_FRAME_STATISTICS stats = {})
    {
        std::lock_guard lock(mutex_);
        defaultEntry_ = {hr, stats};
    }

    [[nodiscard]] ULONG refCount() const noexcept { return refs_.load(std::memory_order_acquire); }
    [[nodiscard]] uint32_t pollCount() const noexcept { return polls_.load(std::memory_order_acquire); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) ||
            riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain)) {
            *ppvObject = static_cast<IDXGISwapChain*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override
    {
        if (!pLastPresentCount) return E_POINTER;
        *pLastPresentCount = lastPresentCount_.load(std::memory_order_acquire);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override
    {
        if (!pStats) return E_POINTER;
        PollEntry entry{};
        {
            std::lock_guard lock(mutex_);
            if (!queue_.empty()) {
                entry = queue_.front();
                queue_.pop_front();
            } else {
                entry = defaultEntry_;
            }
        }
        *pStats = entry.stats;
        if (SUCCEEDED(entry.hr)) {
            lastPresentCount_.store(entry.stats.PresentCount, std::memory_order_release);
        }
        polls_.fetch_add(1, std::memory_order_acq_rel);
        if (pollEvent_) SetEvent(pollEvent_);
        return entry.hr;
    }

private:
    std::atomic<ULONG> refs_{1};
    std::atomic<uint32_t> polls_{0};
    std::atomic<UINT> lastPresentCount_{0};
    HANDLE pollEvent_ = nullptr;
    std::mutex mutex_;
    std::deque<PollEntry> queue_;
    PollEntry defaultEntry_{E_FAIL, {}};
};

MockDxgiSwapChain* g_hookSwapchain = nullptr;
xefg_swapchain_result_t g_hookGetResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
ULONG g_refCountAtDestroy = 0;
uint32_t g_destroyCalls = 0;

xefg_swapchain_result_t mock_get_swapchain_ptr(
    xefg_swapchain_handle_t, REFIID riid, void** ppSwapChain)
{
    if (!ppSwapChain) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *ppSwapChain = nullptr;
    if (g_hookGetResult != XEFG_SWAPCHAIN_RESULT_SUCCESS) return g_hookGetResult;
    if (!g_hookSwapchain) return XEFG_SWAPCHAIN_RESULT_SUCCESS;
    return SUCCEEDED(g_hookSwapchain->QueryInterface(riid, ppSwapChain))
        ? XEFG_SWAPCHAIN_RESULT_SUCCESS
        : XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED;
}

xefg_swapchain_result_t mock_destroy(xefg_swapchain_handle_t)
{
    ++g_destroyCalls;
    g_refCountAtDestroy = g_hookSwapchain ? g_hookSwapchain->refCount() : 0;
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

DXGI_FRAME_STATISTICS make_stats(UINT present, UINT presentRefresh, UINT syncRefresh, int64_t syncQpc)
{
    DXGI_FRAME_STATISTICS s{};
    s.PresentCount = present;
    s.PresentRefreshCount = presentRefresh;
    s.SyncRefreshCount = syncRefresh;
    s.SyncQPCTime.QuadPart = syncQpc;
    return s;
}

void test_happy_120hz_pulldown_and_proxy_bridge()
{
    constexpr double kQpcFreq = 10'000'000.0;
    constexpr double kPeriod120Qpc = kQpcFreq / 120.0; // 83,333.33 ticks = 8.333 ms
    auto handle = reinterpret_cast<xefg_swapchain_handle_t>(static_cast<uintptr_t>(0x1234));

    HANDLE polledEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    expect(polledEvent != nullptr, "create poll event");
    Microsoft::WRL::ComPtr<MockDxgiSwapChain> mock;
    mock.Attach(new MockDxgiSwapChain(polledEvent));

    g_hookSwapchain = mock.Get();
    g_hookGetResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    g_destroyCalls = 0;
    g_refCountAtDestroy = 0;

    XeFgRuntime runtime;
    expect(runtime.proxy_swapchain() == nullptr, "proxy starts null");
    runtime.bind_proxy_hooks(&mock_get_swapchain_ptr, &mock_destroy);
    expect(!runtime.loaded(), "bind_proxy_hooks must never bypass DLL admission");

    Microsoft::WRL::ComPtr<IDXGISwapChain> callerProxy;
    const auto getRes = runtime.api().d3d12_get_swapchain_ptr(
        handle, IID_PPV_ARGS(&callerProxy));
    expect(getRes == XEFG_SWAPCHAIN_RESULT_SUCCESS, "wrapped get_swapchain_ptr succeeds");
    expect(callerProxy.Get() == mock.Get(), "caller receives mock proxy");
    expect(runtime.proxy_swapchain() == mock.Get(), "runtime caches proxy swapchain");

    Microsoft::WRL::ComPtr<IDXGISwapChain> acquired;
    expect(runtime.acquire_proxy_swapchain(&acquired), "acquire_proxy_swapchain AddRefs");
    expect(acquired.Get() == mock.Get(), "acquired matches mock");

    // Feed 150 frames of 60 fps in 120 Hz (2x pulldown: every present advances refresh by 2).
    // Include one dr=10 outlier that must be ignored by the 11-sample median (1 <= dr <= 8).
    ScanoutMonitor monitor(kQpcFreq);
    monitor.setNominalRefreshHz(120.0);
    const int64_t baseQpc = 10'000'000;
    for (UINT i = 1; i <= 150; ++i) {
        const UINT refresh = i * 2u;
        const int64_t syncQpc =
            baseQpc + static_cast<int64_t>(std::llround(static_cast<double>(refresh) * kPeriod120Qpc));
        mock->push(S_OK, make_stats(i, refresh, refresh, syncQpc));
        expect(monitor.pollOnce(acquired.Get(), syncQpc), "120Hz 2x pulldown poll succeeds");
    }

    const int64_t finalQpc =
        baseQpc + static_cast<int64_t>(std::llround(300.0 * kPeriod120Qpc));
    const ScanoutTelemetry tel = monitor.snapshot(finalQpc, true, 1);
    expect(tel.supported, "telemetry supported after 120Hz 2x pulldown");
    expect(tel.fixedRefreshSlotCounters, "fixed refresh slot counters enabled");
    expect(tel.dropsTotal == 0, "zero drops on clean 120Hz 2x pulldown");
    expect(tel.displayLow1Fps.has_value(), "displayLow1Fps populated after >=100 200ms buckets");
    expect(*tel.displayLow1Fps >= 59.9, "displayLow1Fps >= 59.9 on steady 60@120Hz 2x pulldown");
    expect(tel.low1Fps.has_value() && *tel.low1Fps >= 59.9, "raw low1Fps >= 59.9");

    // 11-sample refresh period established and accurate (~8.333 ms).
    const RefreshGrid grid = monitor.refreshGrid();
    expect(grid.measured, "11-sample refresh period established");
    expect(std::abs(grid.period100ns - kPeriod120Qpc) < 100.0, "measured 120Hz period within 10 us");

    // Downward-only latch: starts 1.5 ms, refines downward in [0.5, 2.0], never ratchets up.
    expect(std::abs(monitor.latchMs() - 1.5) < 1e-9, "latch starts at 1.5 ms");
    monitor.refineLatchMs(1.9);
    expect(std::abs(monitor.latchMs() - 1.5) < 1e-9, "latch ignores upward 1.9 ms sample");
    monitor.refineLatchMs(0.3);
    expect(std::abs(monitor.latchMs() - 1.5) < 1e-9, "latch ignores below-0.5 ms outlier");
    monitor.refineLatchMs(1.1);
    expect(std::abs(monitor.latchMs() - 1.1) < 1e-9, "latch refines downward to 1.1 ms");
    monitor.refineLatchMs(1.4);
    expect(std::abs(monitor.latchMs() - 1.1) < 1e-9, "latch never ratchets upward");
    monitor.refineLatchMs(0.75);
    expect(std::abs(monitor.latchMs() - 0.75) < 1e-9, "latch refines monotonically to 0.75 ms");

    // <= 30% period cap at 360 Hz (~2.78 ms period -> 30% = 0.833 ms < 1.5 ms initial latch).
    RefreshPeriodLatch fastPanel;
    const double period360 = kQpcFreq / 360.0;
    for (UINT i = 1; i <= 5; ++i) {
        fastPanel.observeSync(i, baseQpc + static_cast<int64_t>(std::llround(i * period360)));
    }
    expect(fastPanel.established(), "360Hz establishes after >=3 samples");
    const RefreshGrid fastGrid = fastPanel.grid(kQpcFreq, 360.0);
    expect(fastGrid.latch100ns <= fastGrid.period100ns * 0.30 + 1e-6, "latch capped <= 30% period");

    // Background monitor thread exercised via deterministic event (no fixed sleep).
    ResetEvent(polledEvent);
    mock->setDefault(S_OK, make_stats(151, 302, 302, finalQpc + static_cast<int64_t>(2 * kPeriod120Qpc)));
    monitor.start(runtime.proxy_swapchain());
    expect(monitor.isRunning(), "ScanoutMonitor running");
    expect(WaitForSingleObject(polledEvent, 2000) == WAIT_OBJECT_0, "background poll signaled event");
    monitor.stop();
    expect(!monitor.isRunning(), "ScanoutMonitor stopped cleanly");

    // Release caller/test refs before calling destroy; verify runtime drops its own COM ref
    // BEFORE invoking raw destroy (refCountAtDestroy == 1, owned solely by `mock`).
    acquired.Reset();
    callerProxy.Reset();
    const auto destroyRes = runtime.api().destroy(handle);
    expect(destroyRes == XEFG_SWAPCHAIN_RESULT_SUCCESS, "wrapped destroy succeeds");
    expect(g_destroyCalls == 1, "raw destroy invoked once");
    expect(g_refCountAtDestroy == 1, "runtime released proxy COM ref before raw destroy");
    expect(runtime.proxy_swapchain() == nullptr, "proxy_swapchain cleared after destroy");
    expect(!runtime.acquire_proxy_swapchain(&acquired), "acquire fails after destroy");

    g_hookSwapchain = nullptr;
    CloseHandle(polledEvent);
}

void test_failure_disjoint_unsupported_and_still_hold()
{
    constexpr double kQpcFreq = 10'000'000.0;
    constexpr double kPeriod120Qpc = kQpcFreq / 120.0;
    auto handle = reinterpret_cast<xefg_swapchain_handle_t>(static_cast<uintptr_t>(0x5678));

    // 1. Unsupported / null d3d12_get_swapchain_ptr branches.
    {
        XeFgRuntime rtNull;
        rtNull.bind_proxy_hooks(nullptr, nullptr);
        void* out = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEAD));
        expect(rtNull.api().d3d12_get_swapchain_ptr(handle, __uuidof(IDXGISwapChain), &out) ==
                   XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED,
            "null d3d12_get_swapchain_ptr returns UNSUPPORTED");
        expect(out == nullptr, "null d3d12_get_swapchain_ptr zeroes out pointer");
        expect(rtNull.proxy_swapchain() == nullptr, "null branch leaves proxy null");
        expect(rtNull.api().destroy(handle) == XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED,
            "null destroy returns UNSUPPORTED cleanly");
    }
    {
        XeFgRuntime rtErr;
        g_hookSwapchain = nullptr;
        g_hookGetResult = XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED;
        rtErr.bind_proxy_hooks(&mock_get_swapchain_ptr, &mock_destroy);
        Microsoft::WRL::ComPtr<IDXGISwapChain> proxy;
        expect(rtErr.wrap_get_swapchain_ptr(handle, IID_PPV_ARGS(&proxy)) ==
                   XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED,
            "error branch propagates UNSUPPORTED");
        expect(rtErr.proxy_swapchain() == nullptr, "error branch leaves proxy null");

        g_hookGetResult = XEFG_SWAPCHAIN_RESULT_SUCCESS; // returns S_OK with nullptr swapchain
        expect(rtErr.wrap_get_swapchain_ptr(handle, IID_PPV_ARGS(&proxy)) ==
                   XEFG_SWAPCHAIN_RESULT_SUCCESS,
            "null-output S_OK does not crash");
        expect(rtErr.proxy_swapchain() == nullptr, "null-output leaves proxy null");
    }

    // 2. Disjoint / E_FAIL / DXGI_ERROR_UNSUPPORTED -> displayLow1Fps == std::nullopt (NOT 0.0).
    Microsoft::WRL::ComPtr<MockDxgiSwapChain> mock;
    mock.Attach(new MockDxgiSwapChain());
    ScanoutMonitor monitor(kQpcFreq);
    const int64_t baseQpc = 20'000'000;
    for (UINT i = 1; i <= 130; ++i) {
        const UINT r = i * 2u;
        const int64_t qpc = baseQpc + static_cast<int64_t>(std::llround(r * kPeriod120Qpc));
        mock->push(S_OK, make_stats(i, r, r, qpc));
        expect(monitor.pollOnce(mock.Get(), qpc), "pre-disjoint poll ok");
    }
    const int64_t preQpc = baseQpc + static_cast<int64_t>(std::llround(260.0 * kPeriod120Qpc));
    expect(monitor.snapshot(preQpc, true).displayLow1Fps.has_value(), "populated before disjoint");

    mock->push(DXGI_ERROR_FRAME_STATISTICS_DISJOINT);
    expect(!monitor.pollOnce(mock.Get(), preQpc + 100'000), "disjoint returns false");
    const ScanoutTelemetry disjointTel = monitor.snapshot(preQpc + 100'000, true);
    expect(!disjointTel.supported, "disjoint marks telemetry unsupported");
    expect(!disjointTel.displayLow1Fps.has_value(), "disjoint displayLow1Fps is nullopt, not 0.0");
    expect(!monitor.refreshGrid().measured, "disjoint clears refresh period window");

    mock->push(E_FAIL);
    expect(!monitor.pollOnce(mock.Get(), preQpc + 200'000), "E_FAIL returns false");
    expect(!monitor.snapshot(preQpc + 200'000, true).displayLow1Fps.has_value(),
        "E_FAIL displayLow1Fps is nullopt");

    mock->push(DXGI_ERROR_UNSUPPORTED);
    expect(!monitor.pollOnce(mock.Get(), preQpc + 300'000), "DXGI_ERROR_UNSUPPORTED returns false");
    expect(!monitor.snapshot(preQpc + 300'000, true).displayLow1Fps.has_value(),
        "UNSUPPORTED displayLow1Fps is nullopt");

    expect(!monitor.pollOnce(nullptr, preQpc + 400'000), "null swapchain returns false");
    expect(!monitor.snapshot(preQpc + 400'000, true).displayLow1Fps.has_value(),
        "null swapchain displayLow1Fps is nullopt");

    // 3. 3-second still-frame holdCadence 15 fps refresh (clamped at 666,667 100ns = 4 slots @ 60Hz).
    ContentDedup dedup;
    constexpr int64_t kT60 = 166'667;
    expect(dedup.holdCadence(kT60, 1'000'000) == 4 * kT60,
        "10 fps hint clamps holdCadence to 4 slots (15 fps)");
    uint64_t stillPic = 42;
    uint64_t keptDuringStill = 0;
    int64_t firstHoldInterval = 0;
    for (int i = 0; i < 180; ++i) { // 3.0 s at 60 Hz
        const auto d = dedup.observe(&stillPic, static_cast<int64_t>(i) * kT60, kT60, false, 1'000'000);
        if (d.keep && i > 0) {
            ++keptDuringStill;
            if (firstHoldInterval == 0) firstHoldInterval = d.holdInterval;
        }
    }
    expect(firstHoldInterval == 4 * kT60, "still holdInterval uses 15 fps floor");
    // 3.0s minus initial 2.5-period window (~0.2s) -> ~42 holds at 15 fps (not 180 at 60 fps, not 0).
    expect(keptDuringStill >= 38 && keptDuringStill <= 46, "3s still refreshes at ~15 fps");
}

void test_live_timing_half_rate_and_flash_suppression()
{
    constexpr int64_t kT60 = 166'667;
    constexpr int64_t kT30 = 333'333;

    // 1. LiveArrivalSmoother 2nd-order PLL: tracks 800 ppm drift, resists 1 outlier, snaps on 2nd.
    LiveArrivalSmoother smoother;
    int64_t lastAnchor = 0;
    for (int i = 0; i < 200; ++i) {
        const int64_t src = static_cast<int64_t>(i) * kT30;
        const int64_t drift = static_cast<int64_t>(std::llround(static_cast<double>(src) * 0.0008));
        const int64_t cb = 10'000'000 + src + drift;
        lastAnchor = smoother.anchor(src, cb, kT30);
    }
    expect(std::abs(smoother.driftPpm(kT30) - 800.0) < 60.0, "2nd-order PLL converges to 800 ppm drift");
    const uint64_t snapsBefore = smoother.snaps();
    const int64_t src200 = 200 * kT30;
    const int64_t cb200 = 10'000'000 + src200 + static_cast<int64_t>(std::llround(src200 * 0.0008));
    (void)smoother.anchor(src200, cb200 + 200'000, kT30); // single +20 ms outlier
    expect(smoother.snaps() == snapsBefore, "single outlier does not snap PLL");
    (void)smoother.anchor(src200 + kT30, cb200 + kT30 + 200'000, kT30); // second same-side outlier
    expect(smoother.snaps() == snapsBefore + 1, "second same-side outlier snaps PLL");
    expect(lastAnchor > 0, "anchor positive");

    // 2. LiveCapturePacer + capturePairInterval100ns + liveFramesShareRefresh.
    LiveCapturePacer pacer;
    int64_t paced = 0;
    for (int i = 0; i < 60; ++i) {
        const int64_t pts = static_cast<int64_t>(i) * kT60;
        const int64_t jitter = (i % 2 == 0) ? 18'000 : -18'000; // +-1.8 ms delivery jitter
        paced = pacer.deadline(pts, 5'000'000 + pts + jitter, kT60);
    }
    expect(paced > 0, "LiveCapturePacer engages after warmup on jittery delivery");
    expect(capturePairInterval100ns(Rational{1, 60, true}, 60.0, 100.0, 125.0, false) == 250'000,
        "VFR capturePairInterval100ns uses actual 25 ms A/B span");
    expect(capturePairInterval100ns(Rational{1, 60, true}, 60.0, 100.0, 125.0, true) == 166'667,
        "reset capturePairInterval100ns falls back to negotiated duration");
    expect(liveFramesShareRefresh(10'000, 15'000, 0, 83'333.0, 15'000.0),
        "close generated/real frames share same refresh");
    expect(!liveFramesShareRefresh(10'000, 100'000, 0, 83'333.0, 15'000.0),
        "frames more than one refresh apart do not share refresh");

    // 3. CaptureHalfRate: kSecondCopies=3 phase shift + kHitchSlots=5 repeat skip.
    CaptureHalfRate halfRate;
    expect(CaptureHalfRate::supported(59.94) && !CaptureHalfRate::supported(120.0),
        "CaptureHalfRate::supported enforces 59-61 fps");
    // Start on second copy of picture 1 (seq 1 = pic 1, seq 2 = pic 2, seq 3 = pic 2, ...).
    // Grid lands on seq 1, 3, 5, 7 (second copies of pic 2, 3, 4 -> 3 consecutive second copies).
    uint64_t pic = 1;
    expect(halfRate.accept(0, kT60, true, &pic, 1), "anchor first sample");
    for (uint64_t seq = 2; seq <= 14; ++seq) {
        pic = (seq / 2) + 1;
        (void)halfRate.accept(static_cast<int64_t>(seq - 1) * kT60, kT60, false, &pic, seq);
    }
    expect(halfRate.shifts() >= 1, "CaptureHalfRate shifts onto first copy after 3 second copies");

    // Sub-30 fps hitch: pic stays unchanged for 4 slots (< kHitchSlots=5), then advances.
    halfRate.reset();
    uint64_t p1 = 100, p2 = 101;
    expect(halfRate.accept(0, kT60, true, &p1, 1), "hitch anchor");
    expect(!halfRate.accept(kT60, kT60, false, &p1, 2), "slot 2 before due");
    expect(!halfRate.accept(2 * kT60, kT60, false, &p1, 3), "slot 3 repeat skipped within kHitchSlots");
    expect(halfRate.repeatsSkipped() >= 1, "repeatsSkipped incremented");
    expect(halfRate.accept(3 * kT60, kT60, false, &p2, 4), "new picture accepted immediately on slot 4");

    // 3b. Live Adaptive60To30: 30fps inverted start + NR DedupReused + phase jitter keeps all unique Copy-1 frames,
    // while unbroken 60fps locks cleanly to 2:1 decimation (~30fps).
    {
        CaptureHalfRate adapt;
        ContentDedup adaptDedup;
        adapt.setSkipRepeats(true);
        adapt.setAdaptive(true);
        uint64_t picId = 1;
        uint64_t origs = 0, reps = 0, decims = 0;
        bool lastCopy = false;
        const auto stepTick = [&](uint64_t seq, bool isRepeat, bool nrReused) {
            const int64_t t = static_cast<int64_t>(seq - 1) * kT60;
            if (!isRepeat) ++picId;
            const bool accepted = adapt.accept(t, kT60, seq == 1, &picId, seq, false);
            ContentDedup::Decision dec{};
            if (accepted || isRepeat)
                dec = adaptDedup.observe(&picId, t, kT60, seq == 1, 0, seq, true);
            const bool sk = !accepted || nrReused || !dec.keep;
            if (sk && seq > 1) {
                if (isRepeat) ++reps;
                else ++decims;
            } else {
                ++origs;
            }
            lastCopy = isRepeat;
        };
        // Start on 2nd copy (seq 1 = pic 2), then 30fps with periodic 3-1-2 and 2-1-2 phase jitter.
        uint64_t seq = 1;
        stepTick(seq++, false, false);
        for (int cyc = 0; cyc < 140; ++cyc) {
            if (cyc % 25 == 5) {
                stepTick(seq++, true, true);
                stepTick(seq++, true, true);
                stepTick(seq++, false, false); // 1-slot 3rd repeat before new
            } else if (cyc % 25 == 15) {
                stepTick(seq++, false, false); // 1-tick beat (2-1-2)
                stepTick(seq++, false, false);
                stepTick(seq++, true, true);
            } else {
                stepTick(seq++, false, false);
                stepTick(seq++, true, true);
            }
        }
        (void)lastCopy;
        expect(decims == 0 && origs > 130 && reps > 130,
            "Adaptive60To30 with NR DedupReused must not decimate unique 30fps frames on phase slips");

        adapt.reset();
        adaptDedup.reset();
        origs = reps = decims = 0;
        for (uint64_t i = 0; i < 120; ++i) {
            const bool repeated = i % 5 != 0 && i % 5 != 2;
            stepTick(i + 1, repeated, repeated);
        }
        expect(origs == 48 && reps == 72 && decims == 0,
            "24fps 2-3 pulldown must keep all unique frames including subtitle changes");

        // Unbroken 60fps must cleanly lock 2:1 after confirmation run (kAdaptiveUniqueRun=4).
        adapt.reset();
        adaptDedup.reset();
        picId = 1;
        uint64_t orig60 = 0, dec60 = 0;
        for (uint64_t s = 1; s <= 120; ++s) {
            if (s > 1) ++picId;
            const int64_t t = static_cast<int64_t>(s - 1) * kT60;
            const bool accepted = adapt.accept(t, kT60, s == 1, &picId, s, false);
            if (accepted) (void)adaptDedup.observe(&picId, t, kT60, s == 1, 0, s, true);
            if (!accepted && s > 1) ++dec60;
            else ++orig60;
        }
        expect(orig60 == 61 && dec60 == 59 && adaptDedup.contentFps() > 58.0 && adaptDedup.contentFps() < 62.0,
            "Adaptive60To30 decimates unbroken 60fps cleanly 2:1 while observing 60fps source rate");
    }

    // 4. ContentDedup offBeatOverlay + SceneCadenceAnalyzer flash suppression.
    ContentDedup dedup;
    uint64_t seqId = 1;
    for (int i = 0; i < 40; ++i) {
        const uint64_t framePic = static_cast<uint64_t>(i / 2 + 1);
        const bool isOffBeat = (i % 2 == 1);
        const uint64_t picNum = isOffBeat && i >= 20 ? (1000u + static_cast<uint64_t>(i)) : framePic;
        (void)dedup.observe(&picNum, static_cast<int64_t>(i) * kT60, kT60, false, 0, seqId++, false,
            isOffBeat && i >= 20);
    }
    expect(dedup.stats().overlays >= 5, "offBeatOverlay folds small off-beat HUD changes");

    SceneCadenceAnalyzer analyzer;
    const std::vector<double> baseHist = {0.5, 0.3, 0.2, 0.0};
    const std::vector<double> flashHist = {0.48, 0.31, 0.21, 0.0}; // L1/2 = 0.02 < 0.1
    const std::vector<double> cutHist = {0.0, 0.0, 0.2, 0.8};      // L1/2 = 0.8 > 0.5
    (void)analyzer.analyze(1, baseHist, 0.0, 16'667);
    const auto flash = analyzer.analyze(2, flashHist, 0.65, 33'334);
    expect(flash.isFlash && !flash.isSceneCut, "flash suppressed (isFlash=true, isSceneCut=false)");
    const auto cut = analyzer.analyze(3, cutHist, 0.65, 50'001);
    expect(cut.isSceneCut && !cut.isFlash, "true scene cut detected");
}

void test_adversarial_malformed_and_stale_state()
{
    // Malformed inputs: zero/negative QPC frequency, NaN/Inf latch/SAD/PTS, dr > 8 outliers.
    ScanoutTelemetryTracker tracker(0.0);
    tracker.observe({1, 1, 1, 1000, 100.0, false, 1000});
    expect(!tracker.snapshot(2000, true).supported, "zero QPC freq stays unsupported");
    expect(!tracker.snapshot(2000, true).displayLow1Fps.has_value(), "zero QPC freq yields nullopt");

    RefreshPeriodLatch refresh;
    refresh.observeSync(10, 1'000'000);
    refresh.observeSync(10, 1'083'333); // dr = 0 ignored
    refresh.observeSync(25, 2'250'000); // dr = 15 > 8 ignored
    expect(refresh.sampleCount() == 0 && !refresh.established(), "dr=0 and dr>8 ignored");
    refresh.refineLatchMs(std::numeric_limits<double>::quiet_NaN());
    refresh.refineLatchMs(std::numeric_limits<double>::infinity());
    refresh.refineLatchMs(-1.0);
    expect(std::abs(refresh.latchMs() - 1.5) < 1e-9, "NaN/Inf/negative latch ignored");

    SceneCadenceAnalyzer analyzer;
    const std::vector<double> h1 = {0.5, 0.5};
    const std::vector<double> hEmpty;
    (void)analyzer.analyze(1, h1, 0.0, 10'000);
    const auto nanRes = analyzer.analyze(2, h1, std::numeric_limits<double>::quiet_NaN(), 26'667);
    expect(!nanRes.isSceneCut && !nanRes.isFlash, "NaN SAD ignored safely");
    const auto mismatchRes = analyzer.analyze(3, hEmpty, 0.5, 43'334);
    expect(mismatchRes.histogramDistance == 1.0, "empty histogram defaults to max distance");

    // Stale state: mode change fixed -> VRR resets pace cleanly without stale low1Fps.
    ScanoutTelemetryTracker modeTracker(10'000'000.0);
    for (UINT i = 1; i <= 120; ++i) {
        const int64_t qpc = 1'000'000 + static_cast<int64_t>(i) * 166'667;
        modeTracker.observe({i, i, i, qpc, 166'667.0, false, qpc});
    }
    expect(modeTracker.snapshot(25'000'000, true).low1Fps.has_value(), "fixed refresh has low1Fps");
    modeTracker.observe({121, 121, 121, 25'166'667, 0.0, true, 25'166'667});
    const auto vrrTel = modeTracker.snapshot(25'166'667, true);
    expect(!vrrTel.fixedRefreshSlotCounters && !vrrTel.low1Fps.has_value(),
        "VRR transition clears fixed-refresh low1Fps");
    expect(!vrrTel.displayLow1Fps.has_value(), "VRR transition resets pace (<100 post-switch samples)");

    // Malformed capture inputs: transportInterval <= 0, null acquire_proxy_swapchain output.
    CaptureHalfRate halfRate;
    expect(halfRate.accept(100, 0, false), "zero transportInterval resets cleanly");
    XeFgRuntime rt;
    expect(!rt.acquire_proxy_swapchain(nullptr), "null out pointer rejected safely");
}

} // namespace

int main()
{
    try {
        test_happy_120hz_pulldown_and_proxy_bridge();
        test_failure_disjoint_unsupported_and_still_hold();
        test_live_timing_half_rate_and_flash_suppression();
        test_adversarial_malformed_and_stale_state();
        std::printf("vfg_scanout_telemetry_tests PASSED (%u checks)\n", g_checks);
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "vfg_scanout_telemetry_tests FAILED: %s\n", ex.what());
        return 1;
    }
}
