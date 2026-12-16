// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — single test target covering 5 Veyra 2.2.5 pacing/wait/backoff/guard headers + COM stubs
#include "vfg_deadline_wait.h"
#include "vfg_display_locked_pacing.h"
#include "vfg_fence_wait.h"
#include "vfg_gpu_overload_guard.h"
#include "vfg_recovery_budget.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace nr::fg::vfg;

namespace {

unsigned g_checks = 0;

void expect(bool condition, const char* message)
{
    ++g_checks;
    if (!condition) throw std::runtime_error(message);
}

class StubD3D12Device final : public ID3D12Device {
public:
    std::atomic<HRESULT> removedReason{S_OK};
    std::atomic<unsigned> removedQueries{0};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override
    {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    UINT STDMETHODCALLTYPE GetNodeCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateCommandList(UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D12_FEATURE, void*, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE) override { return 0; }
    HRESULT STDMETHODCALLTYPE CreateRootSignature(UINT, const void*, SIZE_T, REFIID, void**) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateRenderTargetView(ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateDepthStencilView(ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CreateSampler(const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) override {}
    void STDMETHODCALLTYPE CopyDescriptors(UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE) override {}
    void STDMETHODCALLTYPE CopyDescriptorsSimple(UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE) override {}
    D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(UINT, UINT, const D3D12_RESOURCE_DESC*) override { return {}; }
    D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(UINT, D3D12_HEAP_TYPE) override { return {}; }
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateHeap(const D3D12_HEAP_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePlacedResource(ID3D12Heap*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateReservedResource(const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateSharedHandle(ID3D12DeviceChild*, const SECURITY_ATTRIBUTES*, DWORD, LPCWSTR, HANDLE*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenSharedHandle(HANDLE, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(LPCWSTR, DWORD, HANDLE*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE MakeResident(UINT, ID3D12Pageable* const*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Evict(UINT, ID3D12Pageable* const*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateFence(UINT64, D3D12_FENCE_FLAGS, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override
    {
        removedQueries.fetch_add(1, std::memory_order_relaxed);
        return removedReason.load(std::memory_order_acquire);
    }
    void STDMETHODCALLTYPE GetCopyableFootprints(const D3D12_RESOURCE_DESC*, UINT, UINT, UINT64, D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*, UINT64*) override {}
    HRESULT STDMETHODCALLTYPE CreateQueryHeap(const D3D12_QUERY_HEAP_DESC*, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateCommandSignature(const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE GetResourceTiling(ID3D12Resource*, UINT*, D3D12_PACKED_MIP_INFO*, D3D12_TILE_SHAPE*, UINT*, UINT, D3D12_SUBRESOURCE_TILING*) override {}
    LUID STDMETHODCALLTYPE GetAdapterLuid() override { return {}; }
};

class StubD3D12Fence final : public ID3D12Fence {
public:
    std::atomic<UINT64> completed{0};
    std::atomic<unsigned> polls{0};
    HANDLE notifyOnPoll = nullptr;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override
    {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    UINT64 STDMETHODCALLTYPE GetCompletedValue() override
    {
        const unsigned count = polls.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (notifyOnPoll && count >= 2) SetEvent(notifyOnPoll);
        return completed.load(std::memory_order_acquire);
    }
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64, HANDLE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Signal(UINT64 value) override
    {
        completed.store(value, std::memory_order_release);
        return S_OK;
    }
};

void test_time_boundary_conversions()
{
    expect(to_100ns(0) == 0, "to_100ns(0) == 0");
    expect(to_100ns(99) == 0 && to_100ns(100) == 1, "to_100ns floors sub-100ns remainder");
    expect(to_100ns(16'666'667ull) == 166'666, "to_100ns converts 60 Hz period");
    expect(to_100ns(UINT64_MAX) == static_cast<int64_t>(UINT64_MAX / 100ull),
        "to_100ns never overflows int64_t at UINT64_MAX");
    expect(from_100ns(0) == 0 && from_100ns(-1) == 0 && from_100ns(INT64_MIN) == 0,
        "from_100ns clamps non-positive values to 0");
    expect(from_100ns(166'667) == 16'666'700ull, "from_100ns scales 100ns ticks to 1ns");
    expect(from_100ns(to_100ns(1'234'567'800ull)) == 1'234'567'800ull,
        "round-trip lossless for exact 100ns multiples");
    expect(from_100ns(INT64_MAX) == UINT64_MAX, "from_100ns saturates overflow to UINT64_MAX");
}

void test_virtual_grids_40s()
{
    struct GridCase {
        const char* name;
        double contentHz;
        double refreshHz;
        double nominalStep;
        double jitter100ns;
        bool expectNearInteger;
        int64_t minSlotDelta;
        int64_t maxSlotDelta;
    };

    const GridCase cases[] = {
        {"59.94@60", 60000.0 / 1001.0, 60.0, 1.0, 0.0, true, 1, 2},
        {"60@120", 60.0, 120.0, 2.0, 15000.0, true, 2, 2},
        {"60@144", 60.0, 144.0, 2.4, 0.0, false, 2, 3},
    };

    for (const auto& c : cases) {
        DisplayLockedPacing pacing;
        const double period = 10'000'000.0 / c.refreshHz;
        const double latch = 12000.0; // 1.2 ms hardware latch
        const int64_t vblank0 = 10'000'000;
        const DisplayLockedPacing::Grid grid{vblank0, period, latch};
        const double contentPeriod = 10'000'000.0 / c.contentHz;
        const unsigned totalFrames = static_cast<unsigned>(std::lround(40.0 * c.contentHz));

        uint64_t drops = 0;
        uint64_t behinds = 0;
        uint64_t pingPongs = 0;
        int64_t prevTarget = 0;
        int64_t prevDelta = 0;
        bool sawNonInteger = false;
        bool sawInteger = false;

        for (unsigned i = 0; i < totalFrames; ++i) {
            // Deterministic alternating +/- jitter for 60@120 arrival jitter stress.
            const double jitter = (c.jitter100ns > 0.0 && (i % 7u == 3u))
                ? c.jitter100ns
                : ((c.jitter100ns > 0.0 && (i % 7u == 4u)) ? -c.jitter100ns * 0.5 : 0.0);
            const int64_t baseDeadline = vblank0 +
                static_cast<int64_t>(std::llround((static_cast<double>(i) + 1.0) * contentPeriod)) +
                25000;
            const int64_t deadline = baseDeadline + static_cast<int64_t>(std::llround(jitter));
            const int64_t readyAt = deadline - 35000;
            const bool generated = (i % 2u) == 1u;

            DisplayLockedPacing::DecideInput in{};
            in.deadline = deadline;
            in.now = readyAt;
            in.generated = generated;
            in.nominalStep = c.nominalStep;
            const auto d = pacing.decide(grid, in);

            if (d.drop) ++drops;
            if (d.kind == DisplayLockedPacing::Kind::Behind) ++behinds;
            if (i > 0) {
                if (d.nearIntegerRatio) sawInteger = true;
                else sawNonInteger = true;
            }

            // Symmetric safeReleaseFor invariant: never before previous vblank + guard.
            const double idx = std::round(static_cast<double>(d.target - grid.vblank) / period);
            const int64_t prevVblank = grid.vblank + static_cast<int64_t>(std::llround((idx - 1.0) * period));
            expect(d.release >= prevVblank + DisplayLockedPacing::kGuard100ns,
                "safeReleaseFor never releases inside prior refresh guard");
            expect(d.release <= d.latest, "safeReleaseFor stays at or before latch deadline");

            if (prevTarget > 0) {
                const int64_t slotDelta = static_cast<int64_t>(
                    std::llround(static_cast<double>(d.target - prevTarget) / period));
                expect(slotDelta >= 1, "strictly monotonic refresh slots");
                if (slotDelta < c.minSlotDelta || slotDelta > c.maxSlotDelta) ++pingPongs;
                if (c.expectNearInteger && prevDelta > 0 &&
                    ((prevDelta > c.minSlotDelta && slotDelta < c.minSlotDelta) ||
                     (prevDelta < c.minSlotDelta && slotDelta > c.minSlotDelta))) {
                    ++pingPongs;
                }
                prevDelta = slotDelta;
            }
            prevTarget = d.target;

            const int64_t presentTime = (std::max)(readyAt, d.release);
            pacing.presented(d, grid, {deadline, presentTime});
        }

        expect(drops == 0, "40s virtual grid must produce 0 drops");
        expect(behinds == 0, "40s virtual grid must produce 0 behind frames");
        expect(pingPongs == 0, "40s virtual grid must produce 0 ping-pong slot oscillations");
        expect(pacing.anchored(), "40s virtual grid must establish 3-frame anchor lock");
        if (c.expectNearInteger) {
            expect(sawInteger && !sawNonInteger, "integer cadence stays classified nearIntegerRatio");
        } else {
            expect(sawNonInteger && !sawInteger, "pulldown 60@144 stays classified non-integer pulldown");
        }
        std::printf("grid=%s frames=%u drops=%llu pingPongs=%llu anchored=%u\n",
            c.name, totalFrames, static_cast<unsigned long long>(drops),
            static_cast<unsigned long long>(pingPongs), pacing.anchoredCount());
    }
}

void test_anchor_grace_hard_miss_salvage_and_allowance()
{
    DisplayLockedPacing pacing;
    const DisplayLockedPacing::Grid grid{10'000'000, 166'666.67, 12000.0};
    const int64_t target1 = grid.vblank + 166'667;

    // Startup 3-frame grace: even a hard-late generated frame is not dropped before 3 clean frames.
    DisplayLockedPacing::DecideInput preAnchor{};
    preAnchor.deadline = target1 - 20000;
    preAnchor.now = target1 - 500; // past kHardMiss100ns (2000)
    preAnchor.generated = true;
    const auto d0 = pacing.decide(grid, preAnchor);
    expect(d0.kind == DisplayLockedPacing::Kind::TooLate && !d0.drop,
        "startup 3-frame grace suppresses generated drop before anchor");

    // Anchor with 3 clean OnTime frames.
    for (int i = 0; i < 3; ++i) {
        const int64_t dl = grid.vblank + static_cast<int64_t>(i + 2) * 166'667 - 50000;
        const auto d = pacing.decide(grid, {dl, dl - 40000, false, DisplayLockedPacing::kPreparedFlip100ns,
            DisplayLockedPacing::kEarlyBand100ns, 0, 1.0, 0});
        expect(d.kind == DisplayLockedPacing::Kind::OnTime, "clean frame is OnTime");
        pacing.presented(d, grid, {dl, (std::max)(dl - 40000, d.release)});
    }
    expect(pacing.anchored() && pacing.anchoredCount() == DisplayLockedPacing::kAnchorFrames,
        "3 clean OnTime frames establish anchor");

    // Soft TooLate (between target - latch and target - kHardMiss100ns): must NOT drop.
    const int64_t dlSoft = grid.vblank + 5 * 166'667 - 50000;
    const int64_t targetSoft = grid.vblank + 5 * 166'667;
    const auto dSoft = pacing.decide(grid, {dlSoft, targetSoft - 6000, true,
        DisplayLockedPacing::kPreparedFlip100ns, DisplayLockedPacing::kEarlyBand100ns, 0, 1.0, 0});
    expect(dSoft.kind == DisplayLockedPacing::Kind::TooLate && !dSoft.drop,
        "sub-kHardMiss100ns TooLate is NOT dropped");

    // Hard TooLate (presentAt >= target - kHardMiss100ns) with no salvage slot: MUST drop.
    const auto dHard = pacing.decide(grid, {dlSoft, targetSoft - 1000, true,
        DisplayLockedPacing::kPreparedFlip100ns, DisplayLockedPacing::kEarlyBand100ns, 0, 1.0, 0});
    expect(dHard.kind == DisplayLockedPacing::Kind::TooLate && dHard.drop,
        "crossing kHardMiss100ns after anchor drops generated frame");

    // Stretched-pair salvage: free refresh before nextDeadline salvages instead of dropping.
    const auto dSalvage = pacing.decide(grid, {dlSoft, targetSoft - 1000, true,
        DisplayLockedPacing::kPreparedFlip100ns, DisplayLockedPacing::kEarlyBand100ns,
        dlSoft + 2 * 166'667, 1.0, 0});
    expect(!dSalvage.drop && dSalvage.target > targetSoft,
        "stretched-pair salvage retargets generated frame into free slot before nextDeadline");

    // Scanout confirmation after predicted one-refresh miss.
    pacing.presented(dSoft, grid, {dlSoft, targetSoft - 6000});
    expect(pacing.awaitingScanoutConfirmation() &&
           pacing.scanoutReviewTime() == dSoft.target + DisplayLockedPacing::kScanoutReviewDelay100ns,
        "predicted one-refresh miss awaits scanout confirmation");
    expect(pacing.confirmPreviousVblank(dSoft.target, grid),
        "matching shown vblank confirms intended slot");
    expect(!pacing.awaitingScanoutConfirmation(), "confirmation clears pending scanout review");

    // LockEarlyAllowance: 0 before 30 samples, learns 5th percentile - 0.2ms in 0.1ms steps.
    LockEarlyAllowance allowance;
    for (int i = 0; i < 29; ++i) allowance.observe(8000);
    expect(allowance.value() == 0, "LockEarlyAllowance waits for 30 samples");
    allowance.observe(8000);
    expect(allowance.value() == 6000, "LockEarlyAllowance learns 5th percentile minus 0.2ms margin");
    allowance.reset();
    expect(allowance.value() == 0, "LockEarlyAllowance reset clears learned value");
}

void test_vrr_and_eligibility_gate()
{
    DisplayLockedPacing::EligibilityInput base{};
    base.appFg = true;
    base.liveStream = true;
    base.timelinePaced = true;
    base.hasLease = true;
    base.batchCount = 2;
    base.automaticSync = true;
    base.gridMeasured = true;
    base.now100ns = 20'000'000;
    base.lastVblank100ns = 19'800'000;
    base.period100ns = 166'667.0;
    base.nominalPeriod100ns = 166'667.0;
    base.latch100ns = 12'000.0;
    base.sourceIntervalMs = 33.333; // 30->60 Hz (ratio = 1.0)

    expect(DisplayLockedPacing::eligible(base), "valid fixed-refresh live FG is eligible");

    { auto vrr = base; vrr.vrrSync = true; expect(!DisplayLockedPacing::eligible(vrr), "vrrSync rejected"); }
    { auto vrr = base; vrr.driverVrr = true; expect(!DisplayLockedPacing::eligible(vrr), "driverVrr rejected"); }
    { auto c = base; c.automaticSync = false; expect(!DisplayLockedPacing::eligible(c), "non-auto sync rejected"); }
    { auto c = base; c.customOutputRate = true; expect(!DisplayLockedPacing::eligible(c), "custom cap rejected"); }
    { auto c = base; c.providerOwnedPresentation = true; expect(!DisplayLockedPacing::eligible(c), "provider-owned rejected"); }
    { auto c = base; c.batchCount = 1; expect(!DisplayLockedPacing::eligible(c), "non-FG batchCount=1 rejected"); }
    { auto c = base; c.lastVblank100ns = base.now100ns - 10'000'000; expect(!DisplayLockedPacing::eligible(c), "stale grid rejected"); }
    { auto c = base; c.period100ns = base.nominalPeriod100ns * 1.03; expect(!DisplayLockedPacing::eligible(c), ">2% drift rejected"); }
    { auto c = base; c.sourceIntervalMs = 20.0; expect(!DisplayLockedPacing::eligible(c), "ratio < 0.9 rejected"); }
    { auto c = base; c.sourceIntervalMs = 95.0; expect(!DisplayLockedPacing::eligible(c), "ratio > 2.6 rejected"); }
    { auto c = base; c.latch100ns = c.period100ns - 30'000.0; expect(!DisplayLockedPacing::eligible(c), "runway < 3 ms rejected"); }
    { auto c = base; c.period100ns = std::numeric_limits<double>::quiet_NaN(); expect(!DisplayLockedPacing::eligible(c), "NaN period rejected"); }
}

void test_gpu_overload_guard_and_realtime_gate()
{
    GpuOverloadGuard guard;
    constexpr int64_t kSec = GpuOverloadGuard::kSecond100ns;
    int64_t t = 10 * kSec;

    // gpuUtil = -1 with clean scanout and non-DWM composition never trips, even with fgSteppedDown=true.
    for (int i = 0; i < 60; ++i, t += kSec / 10) {
        guard.observeReady(t, 40.0);
        GpuOverloadGuard::Input in{};
        in.now = t;
        in.fgSteppedDown = true;
        in.gpuUtil = -1.0;
        in.scanoutP95Ms = 12.0;
        in.refreshMs = 16.667;
        in.compositionMode = -1;
        expect(guard.update(in) == 0 && !guard.engaged(),
            "gpuUtil=-1 and fgSteppedDown never false-trip GpuOverloadGuard");
    }

    // Trip 1 (25 s release): scanoutP95 > max(3*refresh, 10 ms) sustained 4 s with gpuUtil = -1.
    GpuOverloadGuard::Input scanoutHot{};
    scanoutHot.gpuUtil = -1.0;
    scanoutHot.scanoutP95Ms = 55.0;
    scanoutHot.refreshMs = 16.667;
    scanoutHot.now = t;
    expect(guard.update(scanoutHot) == 0, "scanout overload starts countdown");
    scanoutHot.now = t + 39 * (kSec / 10);
    expect(guard.update(scanoutHot) == 0, "scanout overload does not trip before 4 s");
    scanoutHot.now = t + 4 * kSec;
    expect(guard.update(scanoutHot) == 1, "scanout overload trips at 4 s");
    expect(guard.engaged() && guard.reason() == GpuOverloadGuard::Reason::ScanoutWait &&
           guard.tripCount() == 1 && guard.releaseDuration100ns() == 25 * kSec,
        "trip 1 records ScanoutWait and 25 s release window");

    // Clean release with gpuUtil = -1 requires full 25 s.
    t += 4 * kSec;
    GpuOverloadGuard::Input clean{};
    clean.gpuUtil = -1.0;
    clean.scanoutP95Ms = 8.0;
    clean.refreshMs = 16.667;
    clean.now = t;
    expect(guard.update(clean) == 0, "clean countdown starts with gpuUtil=-1");
    clean.now = t + 24 * kSec + 9 * (kSec / 10);
    expect(guard.update(clean) == 0 && guard.engaged(), "trip 1 holds before 25 s");
    clean.now = t + 25 * kSec;
    expect(guard.update(clean) == -1 && !guard.engaged(), "trip 1 releases at 25 s with gpuUtil=-1");
    t = clean.now;

    // Trip 2 (60 s release): explicit DWM composition (mode == 0) sustained 3 s with gpuUtil = -1.
    GpuOverloadGuard::Input dwmHot = clean;
    dwmHot.compositionMode = 0;
    dwmHot.now = t;
    expect(guard.update(dwmHot) == 0, "DWM composition starts 3 s countdown");
    dwmHot.now = t + 29 * (kSec / 10);
    expect(guard.update(dwmHot) == 0, "DWM composition holds before 3 s");
    dwmHot.now = t + 3 * kSec;
    expect(guard.update(dwmHot) == 1 && guard.reason() == GpuOverloadGuard::Reason::DwmComposition &&
           guard.tripCount() == 2 && guard.releaseDuration100ns() == 60 * kSec,
        "trip 2 records DwmComposition and 60 s release window");

    t = dwmHot.now;
    clean.now = t;
    expect(guard.update(clean) == 0, "trip 2 clean countdown starts");
    clean.now = t + 59 * kSec;
    expect(guard.update(clean) == 0 && guard.engaged(), "trip 2 holds before 60 s");
    clean.now = t + 60 * kSec;
    expect(guard.update(clean) == -1 && !guard.engaged(), "trip 2 releases at 60 s");
    t = clean.now;

    // Trip 3 (120 s release): GPU util >= 95% sustained 4 s.
    GpuOverloadGuard::Input utilHot = clean;
    utilHot.gpuUtil = 96.0;
    utilHot.now = t;
    expect(guard.update(utilHot) == 0, "GPU util starts 4 s countdown");
    utilHot.now = t + 4 * kSec;
    expect(guard.update(utilHot) == 1 && guard.reason() == GpuOverloadGuard::Reason::GpuUtil &&
           guard.tripCount() == 3 && guard.releaseDuration100ns() == 120 * kSec,
        "trip 3 records GpuUtil and 120 s release window");

    t = utilHot.now;
    clean.gpuUtil = 80.0;
    clean.now = t;
    expect(guard.update(clean) == 0, "trip 3 clean countdown starts");
    clean.now = t + 119 * kSec;
    expect(guard.update(clean) == 0 && guard.engaged(), "trip 3 holds before 120 s");
    clean.now = t + 120 * kSec;
    expect(guard.update(clean) == -1 && !guard.engaged(), "trip 3 releases at 120 s");
    t = clean.now;

    // Trip 4: latches High permanently until reset().
    utilHot.now = t;
    expect(guard.update(utilHot) == 0, "trip 4 countdown starts");
    utilHot.now = t + 4 * kSec;
    expect(guard.update(utilHot) == 1 && guard.latchedHigh() && guard.releaseDuration100ns() == -1,
        "trip 4 latches High");
    clean.now = t + 300 * kSec;
    expect(guard.update(clean) == 0 && guard.engaged(), "latched High does not release on clean");
    guard.reset();
    expect(!guard.engaged() && !guard.latchedHigh() && guard.tripCount() == 0,
        "reset clears stint latch cleanly");

    // AutoRealtimeGate: 2 s confirm (mode=-1 direct), 1 s DWM drop, 2-trip scanout latch.
    AutoRealtimeGate gate;
    expect(!gate.update(0, -1, false), "AutoRealtimeGate pending at t=0");
    expect(gate.update(2 * kSec, -1, false) && gate.confirmed(), "AutoRealtimeGate confirms at 2 s");
    expect(!gate.update(3 * kSec, 0, false), "DWM drop countdown starts");
    expect(gate.update(4 * kSec, 0, false) && !gate.confirmed() &&
           gate.holdReason() == AutoRealtimeGate::HoldReason::DwmComposition,
        "DWM composition drops Realtime after 1 s");
    expect(!gate.reportSlowScanout() && gate.reportSlowScanout() && gate.latchedHigh(),
        "second slow scanout latches AutoRealtimeGate to High");
}

void test_settling_and_full_tier_backoff()
{
    constexpr int64_t kSec = FullTierBackoff::kSecond100ns;

    // FgCostSettling: 2 s -> 4 s -> 8 s (capped at 8 s), separate from full-tier backoff.
    FgCostSettling settling;
    int64_t t = 1 * kSec;
    expect(settling.observe({false, true, t, true, false}), "first eval is cold warmup");
    // Reduced 2X group must not refresh lastEvaluated_ or alter probe state.
    expect(!settling.observe({false, true, t + 5 * (kSec / 10), true, true}),
        "reduced group ignored by settling");
    const int64_t expectedSettling[] = {2 * kSec, 4 * kSec, 8 * kSec, 8 * kSec};
    for (const int64_t expected : expectedSettling) {
        t += 2 * kSec; // >= 1 s idle triggers probe
        expect(settling.observe({false, true, t, true, false}), "warmup 1 after idle");
        expect(settling.observe({false, true, t + 10000, true, false}), "warmup 2 after idle");
        // Non-cost skip must not end probe.
        expect(!settling.observe({true, false, t + 20000, false, false}) && !settling.holding(t + 20000),
            "non-cost skip does not trip settling hold");
        // Cost-related skip trips 2/4/8 s hold.
        expect(!settling.observe({true, false, t + 30000, true, false}), "cost skip triggers hold");
        expect(settling.holdUntil() == (t + 30000) + expected && settling.holding(t + 30000),
            "FgCostSettling follows 2->4->8 s progression");
        t = settling.holdUntil();
    }
    settling.clearHoldOnCooling();
    expect(!settling.holding(t - kSec) && settling.holdUntil() == 0,
        "FgCostSettling clears hold immediately on base cooling");

    // FullTierBackoff: step-down (8 s) + 3 consecutive probe overloads -> 16 -> 32 -> 60 s,
    // plus configurable 64 s option and baseCooled() early release.
    auto runBackoffProgression = [](FullTierBackoff& backoff, int64_t expectedCap) {
        int64_t now = 10 * kSec;
        constexpr double nomMs = 33.33;
        expect(!backoff.note_step_down(now, nomMs), "1st step-down does not enter cooldown");
        expect(!backoff.note_step_down(now + 10000, nomMs), "2nd step-down does not enter cooldown");
        expect(backoff.note_step_down(now + 20000, nomMs), "3rd step-down enters 8 s cooldown");
        now += 20000;
        expect(backoff.cooldown_until() == now + 8 * kSec && backoff.cooling(now),
            "initial full-tier backoff is 8 s");

        const int64_t expectedRetries[] = {16 * kSec, 32 * kSec, expectedCap};
        for (const int64_t retry : expectedRetries) {
            now = backoff.cooldown_until();
            expect(!backoff.cooling(now), "cooldown expires at exact boundary");
            backoff.note_admitted();
            expect(backoff.probe_active(), "admitted group starts full-tier probe");
            expect(backoff.observe_probe({now + 10000, nomMs * 1.05, nomMs}) ==
                   FullTierBackoff::ProbeOutcome::Running, "overload frame 1");
            expect(backoff.observe_probe({now + 20000, nomMs * 1.05, nomMs}) ==
                   FullTierBackoff::ProbeOutcome::Running, "overload frame 2");
            expect(backoff.observe_probe({now + 30000, nomMs * 1.05, nomMs}) ==
                   FullTierBackoff::ProbeOutcome::Failed, "3rd over-budget frame fails probe");
            now += 30000;
            expect(backoff.cooldown_until() == now + retry && backoff.cooling(now),
                "full-tier backoff matches expected progression (16->32->cap)");
        }
        return now;
    };

    // Default 60 s cap + baseCooled() release.
    FullTierBackoff defaultBackoff;
    expect(defaultBackoff.max_retry_100ns() == 60 * kSec, "default full-tier max retry is 60 s");
    int64_t cooledAt = runBackoffProgression(defaultBackoff, 60 * kSec);

    FgRecoveryBudget budget;
    budget.noteStepDown(cooledAt);
    for (unsigned i = 0; i < FgRecoveryBudget::kSnapshotGroups; ++i) {
        cooledAt += 166'667;
        budget.complete({6.0, false, false, cooledAt, std::nullopt, true});
    }
    expect(!budget.baseCooled(), "base is not cooled right after overload snapshot");
    for (unsigned i = 0; i < 12; ++i) {
        cooledAt += 166'667;
        budget.complete({3.5, false, false, cooledAt, std::nullopt, true});
    }
    expect(budget.baseCooled(), "Live Base-Cost Thermometer reports baseCooled() after base drops");
    expect(defaultBackoff.try_release_on_base_cooled(budget, {cooledAt, 18.0, 1.0, 33.33}),
        "baseCooled() releases full-tier backoff early when headroom returns");
    expect(!defaultBackoff.cooling(cooledAt) && defaultBackoff.backoff_shift() == 0,
        "released full-tier backoff clears cooldown and shift");

    // Configurable 64 s option.
    FullTierBackoff extendedBackoff{FullTierBackoff::kExtendedMaxRetry100ns};
    expect(extendedBackoff.max_retry_100ns() == 64 * kSec, "64 s max retry option preserved");
    (void)runBackoffProgression(extendedBackoff, 64 * kSec);

    // Malformed max retry (< 32 s) safely falls back to 60 s default; nominal growth clears backoff.
    FullTierBackoff malformedBackoff{1000};
    expect(malformedBackoff.max_retry_100ns() == 60 * kSec, "malformed <32s cap falls back to 60 s");
    expect(extendedBackoff.check_nominal_growth(33.33 * 1.20) && extendedBackoff.backoff_shift() == 0,
        ">15% nominal budget widening clears full-tier backoff");
}

void test_fence_event_wait()
{
    StubD3D12Device device;
    StubD3D12Fence fence;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(event != nullptr, "CreateEventW succeeded");

    // Malformed null pointers fail cleanly.
    expect(wait_for_fence_event({nullptr, &fence, event, 1, 10}) == WAIT_FAILED, "null device -> WAIT_FAILED");
    expect(wait_for_fence_event({&device, nullptr, event, 1, 10}) == WAIT_FAILED, "null fence -> WAIT_FAILED");
    expect(wait_for_fence_event({&device, &fence, nullptr, 1, 10}) == WAIT_FAILED, "null event -> WAIT_FAILED");

    // Device-loss sentinel UINT64_MAX returns WAIT_FAILED immediately.
    fence.completed.store(UINT64_MAX, std::memory_order_release);
    expect(wait_for_fence_event({&device, &fence, event, 1, 50}) == WAIT_FAILED,
        "UINT64_MAX completed value returns WAIT_FAILED");

    // Already completed returns WAIT_OBJECT_0 even with timeoutMs == 0.
    fence.completed.store(10, std::memory_order_release);
    expect(wait_for_fence_event({&device, &fence, event, 10, 0}) == WAIT_OBJECT_0,
        "completed >= target returns WAIT_OBJECT_0 immediately");

    // Device removed detected via <=25 ms slice timeout + GetDeviceRemovedReason().
    fence.completed.store(4, std::memory_order_release);
    device.removedReason.store(DXGI_ERROR_DEVICE_REMOVED, std::memory_order_release);
    device.removedQueries.store(0, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    expect(wait_for_fence_event({&device, &fence, event, 5, 500}) == WAIT_FAILED,
        "device removed detected during slice wait");
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    expect(device.removedQueries.load() >= 1 && elapsedMs < 200,
        "slice wait queries GetDeviceRemovedReason well before 500 ms timeout");

    // Stale pre-signaled auto-reset event must NOT authorize completion while completed < target.
    device.removedReason.store(S_OK, std::memory_order_release);
    fence.completed.store(4, std::memory_order_release);
    fence.polls.store(0, std::memory_order_release);
    HANDLE staleConsumed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    expect(staleConsumed != nullptr, "barrier event created");
    fence.notifyOnPoll = staleConsumed;
    SetEvent(event); // stale signal from earlier fence registration

    std::thread completer([&] {
        // Wait until wait_for_fence_event has consumed the stale signal and re-polled < target.
        if (WaitForSingleObject(staleConsumed, 2000) == WAIT_OBJECT_0) {
            fence.completed.store(5, std::memory_order_release);
            SetEvent(event);
        }
    });
    const DWORD staleResult = wait_for_fence_event({&device, &fence, event, 5, 1000});
    completer.join();
    fence.notifyOnPoll = nullptr;
    CloseHandle(staleConsumed);
    expect(staleResult == WAIT_OBJECT_0 && fence.completed.load() == 5 && fence.polls.load() >= 2,
        "wait_for_fence_event rejects stale event wake and re-checks GetCompletedValue");

    // Stale event with no completion eventually times out cleanly.
    fence.completed.store(4, std::memory_order_release);
    SetEvent(event);
    expect(wait_for_fence_event({&device, &fence, event, 5, 20}) == WAIT_TIMEOUT,
        "stale event without fence advance returns WAIT_TIMEOUT");

    CloseHandle(event);
}

void test_deadline_wait()
{
    DeadlineWait waiter;
    expect(waiter.valid(), "DeadlineWait creates waitable timer");
    expect(waiter.high_resolution(), "CREATE_WAITABLE_TIMER_HIGH_RESOLUTION active on Win10/11");

    HANDLE wake = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    HANDLE second = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    HANDLE third = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    expect(wake && second && third, "test wait events created");

    DeadlineWait::WakeTiming timing{};
    const int64_t future = DeadlineWait::now100ns() + 50'000; // +5 ms
    expect(waiter.until(future, [] { return false; }, {wake, nullptr, nullptr, &timing}),
        "signaled wakeEvent wakes until() returning true");
    expect(std::string(timing.reason) == "Source" && !waiter.third_event_woke(),
        "wakeEvent records Source reason");

    expect(!waiter.until(future, [] { return false; }, {nullptr, nullptr, third, &timing}),
        "signaled thirdEvent wakes until() returning false");
    expect(waiter.third_event_woke() && std::string(timing.reason) == "DisplayCapacity",
        "thirdEvent sets third_event_woke() and DisplayCapacity reason");

    expect(!waiter.until(future, [] { return false; }, {nullptr, second, nullptr, &timing}),
        "signaled secondEvent wakes until() returning false");
    expect(!waiter.third_event_woke() && std::string(timing.reason) == "GpuFence",
        "secondEvent records GpuFence reason");

    expect(!waiter.until(future, [] { return true; }), "cancelled until() returns immediately");
    expect(!waiter.until(DeadlineWait::now100ns() - 1000, [] { return false; }),
        "past deadline returns immediately");

    // Malformed NaN slice duration clamps safely without hanging.
    expect(!waiter.slice(std::numeric_limits<double>::quiet_NaN()),
        "NaN slice clamps safely and completes");

    CloseHandle(wake);
    CloseHandle(second);
    CloseHandle(third);
}

void test_adversarial_malformed_and_stale_state()
{
    // Malformed grid inputs to DisplayLockedPacing.
    DisplayLockedPacing pacing;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    for (const DisplayLockedPacing::Grid bad : {
             DisplayLockedPacing::Grid{0, 0.0, 0.0},
             DisplayLockedPacing::Grid{0, -166667.0, 1000.0},
             DisplayLockedPacing::Grid{0, nan, 1000.0},
             DisplayLockedPacing::Grid{0, inf, 1000.0},
             DisplayLockedPacing::Grid{0, 166667.0, -5.0},
             DisplayLockedPacing::Grid{0, 166667.0, nan}}) {
        const auto d = pacing.decide(bad, {100000, 90000, true});
        expect(d.target == 0 && !d.drop, "malformed Grid returns safe default Decision");
        pacing.presented(d, bad, {100000, 95000});
        expect(!pacing.locked(), "malformed Grid presented() leaves pacing unlocked");
    }

    // Stale state reset on DisplayLockedPacing & FgRecoveryBudget & GpuOverloadGuard.
    const DisplayLockedPacing::Grid validGrid{10'000'000, 166'667.0, 12000.0};
    const auto d = pacing.decide(validGrid, {10'166'667, 10'100'000, false});
    pacing.presented(d, validGrid, {10'166'667, 10'120'000});
    expect(pacing.locked(), "valid present locks pacing");
    pacing.reset();
    expect(!pacing.locked() && pacing.anchoredCount() == 0 && !pacing.awaitingScanoutConfirmation(),
        "DisplayLockedPacing reset clears all stale lock state");

    FgRecoveryBudget budget;
    budget.complete({nan, true, false, 10'000'000, nan, true});
    budget.complete({-5.0, true, false, 10'000'000, -1.0, true});
    expect(!budget.baseCost(10'000'000).has_value() && !budget.lastFullCost().has_value(),
        "FgRecoveryBudget ignores NaN and negative costs");

    // Backward timestamp jump in GpuOverloadGuard must not false-trip or stall.
    GpuOverloadGuard guard;
    GpuOverloadGuard::Input hot{};
    hot.now = 100 * GpuOverloadGuard::kSecond100ns;
    hot.gpuUtil = 99.0;
    expect(guard.update(hot) == 0, "hot sample at t=100s");
    hot.now = 50 * GpuOverloadGuard::kSecond100ns; // backward clock jump
    expect(guard.update(hot) == 0 && !guard.engaged(), "backward jump re-anchors without false trip");
    hot.now = 54 * GpuOverloadGuard::kSecond100ns;
    expect(guard.update(hot) == 1 && guard.engaged(), "re-anchored guard still engages after 4 s");
}

} // namespace

int main()
{
    try {
        test_time_boundary_conversions();
        test_virtual_grids_40s();
        test_anchor_grace_hard_miss_salvage_and_allowance();
        test_vrr_and_eligibility_gate();
        test_gpu_overload_guard_and_realtime_gate();
        test_settling_and_full_tier_backoff();
        test_fence_event_wait();
        test_deadline_wait();
        test_adversarial_malformed_and_stale_state();
        std::printf("PASS vfg_display_locked_pacing checks=%u\n", g_checks);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_display_locked_pacing: %s\n", e.what());
        return 1;
    }
}
