// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - consolidates FramePaceWindow, ScanoutTelemetryTracker, 11-sample refresh latch, and ScanoutMonitor into one allowed header.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>
#endif

namespace nr::fg::vfg {

// Weighted completion counter over a sliding 1-second window (100 ns units).
class CountedFrameRateWindow {
public:
    void reset(int64_t now) noexcept
    {
        start_ = now;
        observations_.clear();
    }

    void complete(int64_t now, uint64_t count)
    {
        if (count) observations_.push_back({now, count});
        while (observations_.size() > 8192 ||
               (!observations_.empty() && observations_.front().time <= now - kWindow)) {
            observations_.pop_front();
        }
    }

    [[nodiscard]] double rate(int64_t now) const noexcept
    {
        const int64_t elapsed = (std::min)(kWindow, (std::max<int64_t>)(0, now - start_));
        if (elapsed < 1'000'000) return 0.0;
        double count = 0.0;
        for (const auto& observation : observations_) {
            if (observation.time > now - kWindow) count += static_cast<double>(observation.count);
        }
        return count * 10'000'000.0 / static_cast<double>(elapsed);
    }

private:
    struct Observation {
        int64_t time;
        uint64_t count;
    };
    static constexpr int64_t kWindow = 10'000'000;
    int64_t start_ = 0;
    std::deque<Observation> observations_;
};

// Frame pacing 1% low window (last 10 s, contiguous >= 200 ms micro-windows, min 100 samples).
class FramePaceWindow {
public:
    static constexpr int64_t kWindow = 100'000'000;
    static constexpr int64_t kGap = 50'000'000;
    static constexpr int64_t kMicroWindow100ns = 2'000'000;
    static constexpr size_t kMinIntervals = 100;

    void reset() noexcept
    {
        last_ = 0;
        intervals_.clear();
    }

    void breakContinuity() noexcept { last_ = 0; }

    void complete(int64_t now)
    {
        if (last_ > 0 && now > last_ && now - last_ <= kGap) {
            intervals_.push_back({now, now - last_});
        }
        last_ = now;
        while (intervals_.size() > 16384 ||
               (!intervals_.empty() && intervals_.front().first <= now - kWindow)) {
            intervals_.pop_front();
        }
    }

    [[nodiscard]] std::optional<double> lowFpsAvg(int64_t now) const
    {
        std::vector<int64_t> recent;
        recent.reserve(intervals_.size());
        for (const auto& entry : intervals_) {
            if (entry.first > now - kWindow) recent.push_back(entry.second);
        }
        if (recent.size() < kMinIntervals) return std::nullopt;
        const size_t slowestCount =
            (std::max<size_t>)(1, static_cast<size_t>(std::ceil(0.01 * static_cast<double>(recent.size()))));
        const size_t split = recent.size() - slowestCount;
        std::nth_element(recent.begin(), recent.begin() + static_cast<std::ptrdiff_t>(split), recent.end());
        double sum = 0.0;
        for (size_t i = split; i < recent.size(); ++i) sum += static_cast<double>(recent[i]);
        const double mean = sum / static_cast<double>(slowestCount);
        if (mean <= 0.0) return std::nullopt;
        return 10'000'000.0 / mean;
    }

    [[nodiscard]] std::optional<double> lowFpsTimeWindowAvg(
        int64_t now, int64_t microWindow100ns = kMicroWindow100ns, int64_t window100ns = kWindow) const
    {
        if (microWindow100ns <= 0 || intervals_.empty()) return std::nullopt;
        std::vector<double> recent;
        recent.reserve(intervals_.size());
        size_t runStart = 0;
        int64_t runSum = 0;
        int64_t prevTime = 0;
        for (size_t i = 0; i < intervals_.size(); ++i) {
            const auto [t, dt] = intervals_[i];
            if (dt <= 0) {
                runStart = i + 1;
                runSum = 0;
                prevTime = 0;
                continue;
            }
            const bool contiguous = (i > runStart && t - dt == prevTime);
            if (!contiguous) {
                runStart = i;
                runSum = dt;
            } else {
                runSum += dt;
            }
            prevTime = t;
            while (runStart < i && runSum - intervals_[runStart].second >= microWindow100ns) {
                runSum -= intervals_[runStart].second;
                ++runStart;
            }
            if (runSum >= microWindow100ns && t > now - window100ns) {
                const size_t frames = i - runStart + 1;
                recent.push_back(static_cast<double>(runSum) / static_cast<double>(frames));
            }
        }
        if (recent.size() < kMinIntervals) return std::nullopt;
        const size_t slowestCount =
            (std::max<size_t>)(1, static_cast<size_t>(std::ceil(0.01 * static_cast<double>(recent.size()))));
        const size_t split = recent.size() - slowestCount;
        std::nth_element(recent.begin(), recent.begin() + static_cast<std::ptrdiff_t>(split), recent.end());
        double sum = 0.0;
        for (size_t i = split; i < recent.size(); ++i) sum += recent[i];
        const double mean = sum / static_cast<double>(slowestCount);
        if (mean <= 0.0) return std::nullopt;
        return 10'000'000.0 / mean;
    }

private:
    int64_t last_ = 0;
    std::deque<std::pair<int64_t, int64_t>> intervals_;
};

struct ScanoutSampleInput {
    uint32_t presentCount = 0;
    uint32_t presentRefreshCount = 0;
    uint32_t syncRefreshCount = 0;
    int64_t syncQpc = 0;
    double periodQpc = 0.0;
    bool vrrActive = false;
    int64_t observedQpc = 0;
};

struct ScanoutTelemetry {
    bool supported = false;
    bool fixedRefreshSlotCounters = false;
    bool composed = false;
    int compositionMode = -1;
    double fps = 0.0;
    std::optional<double> low1Fps;
    std::optional<double> displayLow1Fps;
    uint64_t displayedTotal = 0;
    uint64_t dropsTotal = 0;
    uint64_t repeatsTotal = 0;
    uint64_t multiRepeatsTotal = 0;
};

struct RefreshGrid {
    int64_t lastVblank100ns = 0;
    double period100ns = 0.0;
    double nominalPeriod100ns = 0.0;
    double latch100ns = 0.0;
    bool measured = false;
};

// 11-sample sliding window median of dSyncQpc / dSyncRefresh (1 <= dr <= 8,
// 3-sample establishment) paired with a downward-only non-ratcheting latch
// (starts at 1.5 ms, refines downward only within [0.5, 2.0] ms, capped <= 30% period).
class RefreshPeriodLatch {
public:
    static constexpr size_t kWindowSize = 11;
    static constexpr size_t kMinEstablishedSamples = 3;
    static constexpr uint32_t kMaxRefreshDelta = 8;
    static constexpr double kInitialLatchMs = 1.5;
    static constexpr double kMinLatchMs = 0.5;
    static constexpr double kMaxLatchMs = 2.0;
    static constexpr double kMaxLatchPeriodRatio = 0.30;

    void resetWindow() noexcept
    {
        window_.fill(0.0);
        next_ = 0;
        count_ = 0;
        periodQpc_ = 0.0;
        lastSyncQpc_ = 0;
        lastSyncRefresh_ = 0;
    }

    void resetAll() noexcept
    {
        resetWindow();
        latchMs_ = kInitialLatchMs;
    }

    void observeSync(uint32_t syncRefreshCount, int64_t syncQpc) noexcept
    {
        if (syncQpc <= 0) return;
        if (lastSyncQpc_ > 0 && syncRefreshCount > lastSyncRefresh_ && syncQpc > lastSyncQpc_) {
            const uint32_t dr = syncRefreshCount - lastSyncRefresh_;
            if (dr >= 1u && dr <= kMaxRefreshDelta) {
                const double sampleQpc =
                    static_cast<double>(syncQpc - lastSyncQpc_) / static_cast<double>(dr);
                window_[next_] = sampleQpc;
                next_ = (next_ + 1) % kWindowSize;
                if (count_ < kWindowSize) ++count_;
                std::array<double, kWindowSize> sorted{};
                std::copy_n(window_.begin(), count_, sorted.begin());
                std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count_));
                periodQpc_ = (count_ % 2u)
                    ? sorted[count_ / 2u]
                    : 0.5 * (sorted[count_ / 2u - 1u] + sorted[count_ / 2u]);
            }
        }
        lastSyncQpc_ = syncQpc;
        lastSyncRefresh_ = syncRefreshCount;
    }

    void refineLatchMs(double measuredMs) noexcept
    {
        if (std::isfinite(measuredMs) && measuredMs >= kMinLatchMs && measuredMs <= kMaxLatchMs) {
            latchMs_ = std::clamp((std::min)(latchMs_, measuredMs), kMinLatchMs, kMaxLatchMs);
        }
    }

    [[nodiscard]] bool established() const noexcept
    {
        return count_ >= kMinEstablishedSamples && periodQpc_ > 0.0;
    }
    [[nodiscard]] size_t sampleCount() const noexcept { return count_; }
    [[nodiscard]] double periodQpc() const noexcept { return periodQpc_; }
    [[nodiscard]] double latchMs() const noexcept { return latchMs_; }

    [[nodiscard]] RefreshGrid grid(double qpcFreq, double nominalRefreshHz = 0.0) const noexcept
    {
        RefreshGrid out{};
        if (qpcFreq <= 0.0) return out;
        out.nominalPeriod100ns = nominalRefreshHz >= 1.0 ? 1e7 / nominalRefreshHz : 0.0;
        out.measured = established();
        const double period = out.measured
            ? periodQpc_
            : (nominalRefreshHz >= 1.0 ? qpcFreq / nominalRefreshHz : periodQpc_);
        if (lastSyncQpc_ <= 0 || period <= 0.0) return out;
        out.lastVblank100ns =
            static_cast<int64_t>(std::llround(static_cast<double>(lastSyncQpc_) * 1e7 / qpcFreq));
        out.period100ns = period * 1e7 / qpcFreq;
        const double periodMs = period * 1000.0 / qpcFreq;
        out.latch100ns = (std::min)(latchMs_, periodMs * kMaxLatchPeriodRatio) * 10000.0;
        return out;
    }

private:
    std::array<double, kWindowSize> window_{};
    size_t next_ = 0;
    size_t count_ = 0;
    double periodQpc_ = 0.0;
    int64_t lastSyncQpc_ = 0;
    uint32_t lastSyncRefresh_ = 0;
    double latchMs_ = kInitialLatchMs;
};

// Pure DXGI scanout telemetry tracker (header-only). Converts DXGI_FRAME_STATISTICS
// observations into displayed FPS, 1% low, proven drops, and confirmed repeats.
class ScanoutTelemetryTracker {
public:
    explicit ScanoutTelemetryTracker(double qpcFrequency = 10'000'000.0) noexcept
        : qpcFreq_(qpcFrequency) {}

    void setQpcFrequency(double qpcFrequency) noexcept { qpcFreq_ = qpcFrequency; }

    void reset(int64_t nowQpc = 0) noexcept
    {
        hasLast_ = false;
        lastPresentCount_ = 0;
        lastPresentRefresh_ = 0;
        lastSyncRefreshForPrev_ = 0;
        lastScanout100ns_ = 0;
        displayedTotal_ = 0;
        dropsTotal_ = 0;
        repeatsTotal_ = 0;
        multiRepeatsTotal_ = 0;
        pace_.reset();
        if (nowQpc > 0) {
            epochQpc_ = nowQpc;
            rate_.reset(qpcTo100ns(nowQpc));
        } else {
            epochQpc_ = 0;
            rate_.reset(0);
        }
    }

    void resetPace() noexcept { pace_.reset(); }

    void observe(const ScanoutSampleInput& s)
    {
        if (qpcFreq_ <= 0.0) return;
        if (s.vrrActive ? (s.presentCount == 0 || s.observedQpc <= 0) : s.syncQpc <= 0) return;
        if (epochQpc_ == 0) epochQpc_ = s.vrrActive ? s.observedQpc : s.syncQpc;

        const bool modeChanged = s.vrrActive != lastVrr_;
        const bool samePresent = hasLast_ && s.presentCount == lastPresentCount_;
        if (samePresent && !modeChanged) {
            if (!s.vrrActive && s.syncRefreshCount > lastSyncRefreshForPrev_) {
                lastSyncRefreshForPrev_ = s.syncRefreshCount;
            }
            return;
        }

        const bool exactSync = !s.vrrActive && s.syncRefreshCount == s.presentRefreshCount;
        const bool canBackdate = !s.vrrActive && s.periodQpc > 0.0 &&
            s.syncRefreshCount > s.presentRefreshCount &&
            (s.syncRefreshCount - s.presentRefreshCount) <= 16u;
        const bool dated = exactSync || canBackdate || s.vrrActive;
        const int64_t scanoutQpc = s.vrrActive
            ? s.observedQpc
            : (exactSync
                ? s.syncQpc
                : (canBackdate
                    ? s.syncQpc - static_cast<int64_t>(std::llround(
                          static_cast<double>(s.syncRefreshCount - s.presentRefreshCount) * s.periodQpc))
                    : s.syncQpc));
        const int64_t scanout100ns = qpcTo100ns(scanoutQpc);

        if (!hasLast_ || modeChanged || s.presentCount < lastPresentCount_ ||
            (!s.vrrActive && s.presentRefreshCount < lastPresentRefresh_)) {
            hasLast_ = true;
            if (modeChanged) pace_.reset();
            lastVrr_ = s.vrrActive;
            lastPresentCount_ = s.presentCount;
            lastPresentRefresh_ = s.presentRefreshCount;
            lastSyncRefreshForPrev_ = (std::max)(s.presentRefreshCount, s.syncRefreshCount);
            lastScanout100ns_ = scanout100ns;
            rate_.reset(scanout100ns);
            pace_.breakContinuity();
            if (dated && !samePresent) pace_.complete(scanout100ns);
            if (s.vrrActive && !samePresent) ++displayedTotal_;
            return;
        }

        if (lastScanout100ns_ > 0 && scanout100ns > lastScanout100ns_ &&
            (scanout100ns - lastScanout100ns_) > 20'000'000LL) {
            rate_.reset(scanout100ns);
            pace_.reset();
            if (dated) pace_.complete(scanout100ns);
            if (s.vrrActive) ++displayedTotal_;
            lastPresentCount_ = s.presentCount;
            lastPresentRefresh_ = s.presentRefreshCount;
            lastSyncRefreshForPrev_ = (std::max)(s.presentRefreshCount, s.syncRefreshCount);
            lastScanout100ns_ = scanout100ns;
            return;
        }

        const uint32_t dp = s.presentCount - lastPresentCount_;
        const uint32_t dr = s.vrrActive ? 0u : s.presentRefreshCount - lastPresentRefresh_;
        const uint32_t confirmedRepeats = lastSyncRefreshForPrev_ > lastPresentRefresh_
            ? (std::min)(dr, lastSyncRefreshForPrev_ - lastPresentRefresh_)
            : 0u;
        const uint32_t availableRefreshes = dr - confirmedRepeats;
        const uint32_t provenDrops =
            !s.vrrActive && dp > availableRefreshes ? (dp - availableRefreshes) : 0u;
        const uint32_t displayedNow = s.vrrActive ? 1u : dp - provenDrops;
        const uint32_t repeatsNow = dr > displayedNow ? (dr - displayedNow) : 0u;

        displayedTotal_ += displayedNow;
        dropsTotal_ += provenDrops;
        repeatsTotal_ += repeatsNow;
        if (!s.vrrActive && dr >= 3u && dp >= 1u) ++multiRepeatsTotal_;

        if (displayedNow > 0) rate_.complete(scanout100ns, displayedNow);
        if (s.vrrActive && dp > 1u) pace_.breakContinuity();
        if (dated && displayedNow == 1 && scanout100ns > lastScanout100ns_) {
            pace_.complete(scanout100ns);
        } else if (!dated || displayedNow > 1) {
            pace_.breakContinuity();
        }

        lastPresentCount_ = s.presentCount;
        lastPresentRefresh_ = s.presentRefreshCount;
        lastSyncRefreshForPrev_ = (std::max)(s.presentRefreshCount, s.syncRefreshCount);
        if (scanout100ns > lastScanout100ns_) lastScanout100ns_ = scanout100ns;
    }

    void observeDisjoint(int64_t nowQpc = 0) noexcept
    {
        (void)nowQpc;
        hasLast_ = false;
        lastPresentCount_ = 0;
        lastPresentRefresh_ = 0;
        lastSyncRefreshForPrev_ = 0;
        pace_.breakContinuity();
    }

    [[nodiscard]] ScanoutTelemetry snapshot(
        int64_t nowQpc, bool active, int compositionMode = -1) const
    {
        ScanoutTelemetry t{};
        t.compositionMode = compositionMode;
        t.composed = (compositionMode == 0);
        t.displayedTotal = displayedTotal_;
        t.dropsTotal = dropsTotal_;
        t.repeatsTotal = repeatsTotal_;
        t.multiRepeatsTotal = multiRepeatsTotal_;
        if (!active || !hasLast_ || displayedTotal_ < 2 || qpcFreq_ <= 0.0 || epochQpc_ == 0) {
            t.supported = false;
            return t;
        }
        const int64_t now100ns = nowQpc > 0 ? qpcTo100ns(nowQpc) : lastScanout100ns_;
        t.supported = true;
        t.fixedRefreshSlotCounters = !lastVrr_;
        t.fps = rate_.rate(now100ns);
        if (!lastVrr_) t.low1Fps = pace_.lowFpsAvg(now100ns);
        t.displayLow1Fps = pace_.lowFpsTimeWindowAvg(now100ns);
        return t;
    }

private:
    [[nodiscard]] int64_t qpcTo100ns(int64_t qpc) const noexcept
    {
        return static_cast<int64_t>(std::llround(static_cast<double>(qpc - epochQpc_) * 1e7 / qpcFreq_)) +
            1'000'000'000LL;
    }

    double qpcFreq_ = 10'000'000.0;
    int64_t epochQpc_ = 0;
    bool hasLast_ = false;
    bool lastVrr_ = false;
    uint32_t lastPresentCount_ = 0;
    uint32_t lastPresentRefresh_ = 0;
    uint32_t lastSyncRefreshForPrev_ = 0;
    int64_t lastScanout100ns_ = 0;
    uint64_t displayedTotal_ = 0;
    uint64_t dropsTotal_ = 0;
    uint64_t repeatsTotal_ = 0;
    uint64_t multiRepeatsTotal_ = 0;
    CountedFrameRateWindow rate_;
    FramePaceWindow pace_;
};

#ifdef _WIN32
// DXGI scanout polling monitor. Polls IDXGISwapChain::GetFrameStatistics into
// ScanoutTelemetryTracker and RefreshPeriodLatch. Stopped cleanly before
// ResizeBuffers, mode switches, and swapchain teardown.
class ScanoutMonitor {
public:
    explicit ScanoutMonitor(double qpcFrequency = 10'000'000.0) noexcept
        : qpcFreq_(qpcFrequency), tracker_(qpcFrequency) {}
    ~ScanoutMonitor() { stop(); }
    ScanoutMonitor(const ScanoutMonitor&) = delete;
    ScanoutMonitor& operator=(const ScanoutMonitor&) = delete;

    [[nodiscard]] bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] HRESULT lastHresult() const noexcept { return lastHr_.load(std::memory_order_acquire); }

    void setPeriodQpc(double periodQpc) noexcept
    {
        periodQpc_.store(periodQpc > 0.0 ? periodQpc : 0.0, std::memory_order_relaxed);
    }

    void setNominalRefreshHz(double hz) noexcept
    {
        nominalRefreshHz_.store(hz >= 1.0 ? hz : 0.0, std::memory_order_relaxed);
    }

    void setVrrActive(bool active) noexcept { vrrActive_.store(active, std::memory_order_relaxed); }

    void reset(int64_t nowQpc = 0)
    {
        std::lock_guard lock(mutex_);
        tracker_.reset(nowQpc);
        refresh_.resetAll();
        latestFixed_ = {};
        lastHr_.store(S_OK, std::memory_order_release);
    }

    void resetPace()
    {
        std::lock_guard lock(mutex_);
        tracker_.resetPace();
    }

    void observeDisjoint(int64_t nowQpc = 0)
    {
        std::lock_guard lock(mutex_);
        tracker_.observeDisjoint(nowQpc);
        refresh_.resetWindow();
        latestFixed_ = {};
    }

    void refineLatchMs(double measuredMs)
    {
        std::lock_guard lock(mutex_);
        refresh_.refineLatchMs(measuredMs);
    }

    [[nodiscard]] RefreshGrid refreshGrid() const
    {
        std::lock_guard lock(mutex_);
        return refresh_.grid(qpcFreq_, nominalRefreshHz_.load(std::memory_order_relaxed));
    }

    [[nodiscard]] double latchMs() const
    {
        std::lock_guard lock(mutex_);
        return refresh_.latchMs();
    }

    [[nodiscard]] double periodQpc() const
    {
        std::lock_guard lock(mutex_);
        return refresh_.periodQpc();
    }

    [[nodiscard]] int64_t confirmedVblank(UINT id, int64_t submitQpc) const
    {
        if (!id || vrrActive_.load(std::memory_order_relaxed) || qpcFreq_ <= 0.0) return 0;
        const std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock || latestFixed_.PresentCount != id || !latestFixed_.PresentRefreshCount ||
            !latestFixed_.SyncQPCTime.QuadPart ||
            latestFixed_.SyncRefreshCount < latestFixed_.PresentRefreshCount) {
            return 0;
        }
        const UINT refreshes = latestFixed_.SyncRefreshCount - latestFixed_.PresentRefreshCount;
        const double period = refresh_.established()
            ? refresh_.periodQpc()
            : periodQpc_.load(std::memory_order_relaxed);
        if (period <= 0.0 || refreshes > 2u) return 0;
        const int64_t scanout = latestFixed_.SyncQPCTime.QuadPart -
            static_cast<int64_t>(std::llround(static_cast<double>(refreshes) * period));
        return scanout >= submitQpc
            ? static_cast<int64_t>(std::llround(static_cast<double>(scanout) * 1e7 / qpcFreq_))
            : 0;
    }

    [[nodiscard]] ScanoutTelemetry snapshot(int64_t nowQpc, bool active, int compositionMode = -1) const
    {
        std::lock_guard lock(mutex_);
        return tracker_.snapshot(nowQpc, active, compositionMode);
    }

    // Single poll step; callable directly for deterministic tests or from run().
    bool pollOnce(IDXGISwapChain* target, int64_t nowQpcOverride = 0)
    {
        if (!target) {
            lastHr_.store(E_POINTER, std::memory_order_release);
            observeDisjoint(nowQpcOverride);
            return false;
        }
        DXGI_FRAME_STATISTICS stats{};
        const HRESULT hr = target->GetFrameStatistics(&stats);
        lastHr_.store(hr, std::memory_order_release);
        if (FAILED(hr) || !stats.SyncQPCTime.QuadPart) {
            int64_t nowQpc = nowQpcOverride;
            if (nowQpc <= 0) {
                LARGE_INTEGER qpc{};
                QueryPerformanceCounter(&qpc);
                nowQpc = qpc.QuadPart;
            }
            observeDisjoint(nowQpc);
            return false;
        }
        const bool vrrActive = vrrActive_.load(std::memory_order_relaxed);
        int64_t polledQpc = nowQpcOverride;
        if (vrrActive && polledQpc <= 0) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            polledQpc = qpc.QuadPart;
        }
        std::lock_guard lock(mutex_);
        if (!vrrActive) {
            refresh_.observeSync(stats.SyncRefreshCount, stats.SyncQPCTime.QuadPart);
            if (refresh_.established()) {
                periodQpc_.store(refresh_.periodQpc(), std::memory_order_relaxed);
            }
        }
        const double effectivePeriodQpc = refresh_.established()
            ? refresh_.periodQpc()
            : periodQpc_.load(std::memory_order_relaxed);
        latestFixed_ = vrrActive ? DXGI_FRAME_STATISTICS{} : stats;
        tracker_.observe({stats.PresentCount, stats.PresentRefreshCount, stats.SyncRefreshCount,
            stats.SyncQPCTime.QuadPart, effectivePeriodQpc, vrrActive, polledQpc});
        return true;
    }

    void start(IDXGISwapChain* chain)
    {
        stop();
        if (!chain) return;
        {
            std::lock_guard lock(mutex_);
            latestFixed_ = {};
        }
        chain_ = chain;
        running_.store(true, std::memory_order_release);
        thread_ = std::thread([this] { run(); });
    }

    void stop()
    {
        running_.store(false, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
        chain_.Reset();
    }

private:
    void run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        HANDLE timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        while (running_.load(std::memory_order_acquire)) {
            (void)pollOnce(chain_.Get());
            if (!running_.load(std::memory_order_acquire)) break;
            const double periodQpc = periodQpc_.load(std::memory_order_relaxed);
            const double periodMs =
                (periodQpc > 0.0 && qpcFreq_ > 0.0) ? (periodQpc * 1000.0 / qpcFreq_) : 10.0;
            const double pollMs = std::clamp(periodMs / 2.5, 1.0, 4.0);
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(std::llround(pollMs * 10000.0));
            const DWORD sleepFallbackMs = static_cast<DWORD>((std::max)(1L, std::lround(pollMs)));
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, 10);
            } else {
                Sleep(sleepFallbackMs);
            }
        }
        if (timer) CloseHandle(timer);
    }

    double qpcFreq_ = 10'000'000.0;
    mutable std::mutex mutex_;
    DXGI_FRAME_STATISTICS latestFixed_{};
    RefreshPeriodLatch refresh_;
    ScanoutTelemetryTracker tracker_;
    std::atomic<double> periodQpc_{0.0};
    std::atomic<double> nominalRefreshHz_{0.0};
    std::atomic<bool> vrrActive_{false};
    std::atomic<HRESULT> lastHr_{S_OK};
    std::thread thread_;
    std::atomic<bool> running_{false};
    Microsoft::WRL::ComPtr<IDXGISwapChain> chain_;
};
#endif

} // namespace nr::fg::vfg
