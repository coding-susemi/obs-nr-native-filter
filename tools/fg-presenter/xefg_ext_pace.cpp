// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_ext_pace.h"
#include "xefg_ext_scan.h"
#include "xefg_ext_write.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <limits>

namespace nr::fg::vfg {
namespace {
template<class T> T load(const void* p, size_t offset)
{
    T result;
    std::memcpy(&result, static_cast<const uint8_t*>(p) + offset, sizeof result);
    return result;
}
bool executable(const PeImage& image, int64_t rva, size_t length)
{
    for (const auto& s : image.executable_sections()) {
        if (rva >= s.rva && length <= s.size && uint64_t(rva - s.rva) <= s.size - length)
            return true;
    }
    return false;
}
int64_t plus(int64_t a, int64_t nonnegative)
{
    constexpr auto limit = std::numeric_limits<int64_t>::max();
    return a > limit - nonnegative ? limit : a + nonnegative;
}
struct Guard {
    bool& flag;
    explicit Guard(bool& f) : flag(f) { flag = true; }
    ~Guard() { flag = false; }
};
PaceEngine* bound{};
uintptr_t module_base{};
thread_local bool in_present{}, in_timestamp{};
} // namespace

std::string_view hook_thunk(void* base, uint32_t rva, const ThunkBytes& expected,
    void* detour, void** native)
{
    if (!base || !native || !detour) return "invalid_argument";
    const auto image = PeImage::from_module(base);
    if (!image.valid()) return "invalid_image";
    if (!executable(image, rva, expected.size())) return "thunk_outside_text";
    auto* slot = static_cast<uint8_t*>(base) + rva;
    if (expected[0] != 0xe9 || !std::all_of(expected.begin() + 5, expected.end(),
            [](uint8_t b) { return b == 0xcc; })
        || std::memcmp(slot, expected.data(), expected.size()) != 0)
        return "thunk_mismatch";
    const int64_t dest = int64_t(rva) + 5 + load<int32_t>(expected.data(), 1);
    if (!executable(image, dest, 1)) return "target_outside_text";
    if (dest >= rva && dest < int64_t(rva) + 16) return "target_inside_thunk";

    ThunkBytes replacement{0xff, 0x25};
    static_assert(sizeof(detour) == 8);
    std::memcpy(replacement.data() + 6, &detour, sizeof detour);
    replacement[14] = replacement[15] = 0xcc;
    // Transaction uses write_verified and can restore even a post-copy failure.
    Transaction tx;
    if (!tx.stage(slot, Bytes(expected.begin(), expected.end()),
            Bytes(replacement.begin(), replacement.end()))) return "thunk_mismatch";
    if (!tx.commit()) return tx.rollback() ? "write_failed" : "restore_failed";
    *native = static_cast<uint8_t*>(base) + dest;
    return "ok";
}

bool scheduler_usable(const void* ctx) noexcept
{
    const auto* bytes = static_cast<const uint8_t*>(ctx);
    return bytes && bytes[0x340] == 0 && bytes[0x341] != 0;
}
PaceEngine::PaceEngine(PaceClock clock, PaceNative native, Report report, void* user)
    : clock_(clock), native_(native), report_(report), report_user_(user)
{
    if (clock_.now) window_start_ = clock_.now(clock_.user);
}
double PaceEngine::ms(int64_t ticks) const noexcept
{
    return clock_.ticks_per_second > 0 ? 1000.0 * ticks / clock_.ticks_per_second : 0;
}
double PaceEngine::render_ms() const noexcept { return ms(render_); }

void PaceEngine::note_burst(int64_t now, uint32_t multiplier)
{
    // Long gaps are stalls, not cadence samples.
    const auto dt = burst_start_ >= 0 ? now - burst_start_ : 0;
    if (dt > 0 && dt <= clock_.ticks_per_second / 8) {
        periods_[pos_] = dt;
        pos_ = (pos_ + 1) % periods_.size();
        samples_ = std::min(samples_ + 1, periods_.size());
        auto sorted = periods_;
        std::sort(sorted.begin(), sorted.begin() + samples_);
        period_ = sorted[samples_ / 2];
        render_ = std::max<int64_t>(0, period_ - blocked_);
    }
    // Even after a stall, start the next burst on the current clock.
    blocked_ = 0;
    burst_start_ = now;
    interval_ = period_ / multiplier;
    target_ = now;
}
void PaceEngine::record_gap(int64_t now, uint32_t multiplier)
{
    if (last_gap_at_ >= 0) {
        const auto gap = now - last_gap_at_;
        gap_min_ = gaps_ ? std::min(gap_min_, gap) : gap;
        gap_max_ = gaps_ ? std::max(gap_max_, gap) : gap;
        gap_sum_ += static_cast<double>(gap);
        ++gaps_;
    }
    last_gap_at_ = now;
    if ((now - window_start_) / clock_.ticks_per_second < 5) return;
    if (report_ && gaps_) {
        char line[768];
        const int n = std::snprintf(line, sizeof line,
            "multiplier=%u frame_ms=%.2f fps=%.1f target_ms=%.2f gap_avg_ms=%.2f "
            "gap_min_ms=%.2f gap_max_ms=%.2f frames=%llu scheduler_calls=%llu refused=%llu "
            "inside_ms=%.2f deadline_calls=%llu rebased=%llu clamped=%llu render_est_ms=%.2f",
            multiplier, ms(period_), period_ ? 1000.0 / ms(period_) : 0.0, ms(interval_),
            1000.0 * gap_sum_ / clock_.ticks_per_second / gaps_, ms(gap_min_), ms(gap_max_),
            gaps_, counters_.calls, counters_.refused,
            counters_.calls ? 1000.0 * inside_sum_ / clock_.ticks_per_second / counters_.calls : 0.0,
            counters_.deadlines, counters_.rebased, counters_.clamped, render_ms());
        if (n > 0 && size_t(n) < sizeof line) report_(report_user_, {line, size_t(n)});
    }
    gaps_ = 0;
    gap_sum_ = 0;
    window_start_ = now;
}

void PaceEngine::before_present(uint32_t caller, void* ctx, void* arg5, void* arg6, uint64_t arg7)
{
    const bool last = caller == pace_last_caller;
    if ((!last && caller != pace_loop_caller) || !ctx || !arg5 || presenting_ ||
        static_cast<uint8_t>(arg7) != (last ? 0 : 1) || !clock_.now || clock_.ticks_per_second <= 0)
        return;
    Guard guard(presenting_);
    auto* burst = static_cast<uint8_t*>(arg5) - 0x38;
    const auto count = load<uint64_t>(burst, 8);
    if (count < 2 || count > 5) return;
    const auto multiplier = static_cast<uint32_t>(count + 1);
    uint32_t index = static_cast<uint32_t>(count);
    if (!last) {
        const auto frames = load<uintptr_t>(burst, 0);
        const auto entry = reinterpret_cast<uintptr_t>(arg6);
        if (!frames || entry < frames) return;
        const auto offset = entry - frames;
        if (offset % 8 || offset < 8 || offset / 8 >= count) return;
        index = static_cast<uint32_t>(offset / 8);
    }
    const bool sched = native_.schedule && native_.snapshot && scheduler_usable(ctx);
    if (last && (sched || (count > 2 && load<uint8_t>(ctx, 0x340) &&
            load<uint32_t>(burst, 0x28) == 0))) return;
    const auto now = clock_.now(clock_.user);
    if (index == 1) note_burst(now, multiplier);
    if (sched) {
        auto* ring = static_cast<uint8_t*>(ctx) + 0x168;
        ring_ = ring;
        PaceTiming timing{};
        native_.snapshot(ring, &timing);
        const auto start = clock_.now(clock_.user);
        const bool ok = native_.schedule(ctx, burst, burst[0xc0] & 1, &timing, index);
        const auto end = clock_.now(clock_.user);
        ++counters_.calls;
        if (!ok) ++counters_.refused;
        inside_sum_ += static_cast<double>(end - start);
        blocked_ = plus(blocked_, end - start);
        record_gap(end, multiplier);
    } else if (interval_ > 0 && clock_.wait_until) {
        target_ = std::min(plus(target_, interval_), plus(now, period_));
        if (target_ > now) clock_.wait_until(clock_.user, target_);
        const auto end = clock_.now(clock_.user);
        blocked_ = plus(blocked_, end - now);
        record_gap(end, multiplier);
    }
}

void PaceEngine::adjust_deadline(int64_t* out, const void* timing, uint32_t index, uint32_t multiplier)
{
    if (!out || !timing || !index || index >= multiplier || multiplier < 3 || multiplier > 6)
        return;
    const auto unit = load<int64_t>(timing, 8) / multiplier;
    if (unit <= 0) return;
    ++counters_.deadlines;
    if (index == 1 || index <= last_index_ || multiplier != last_multiplier_) {
        auto native_unit = unit;
        if (ring_) {
            float measured = load<float>(ring_, 0x1b8);
            if (!(measured >= 0.125f && measured <= 500.0f)) measured = 500.0f;
            native_unit = std::min(unit, static_cast<int64_t>(measured * 1000000.0f) / multiplier);
            if (native_unit < unit) ++counters_.clamped;
        }
        step_ = unit;
        deadline_ = plus(*out, index * (unit - native_unit));
        ++counters_.rebased;
    } else {
        deadline_ = plus(deadline_, (index - last_index_) * step_);
    }
    last_index_ = index;
    last_multiplier_ = multiplier;
    *out = deadline_;
}

bool PaceDetours::bind(const void* base, PaceEngine& engine) noexcept
{
    if (bound || !base || !engine.native().present) return false;
    module_base = reinterpret_cast<uintptr_t>(base);
    bound = &engine;
    return true;
}
void PaceDetours::unbind(PaceEngine& engine) noexcept
{
    if (bound == &engine) bound = nullptr;
}
__declspec(noinline) int64_t PaceDetours::present(void* ctx, uint32_t a2, uint32_t a3,
    uint64_t a4, void* arg5, void* arg6, uint64_t arg7)
{
    auto& engine = *bound;
    const auto native = engine.native().present;
    if (in_present) return native(ctx, a2, a3, a4, arg5, arg6, arg7);
    Guard guard(in_present);
    const auto caller = reinterpret_cast<uintptr_t>(_ReturnAddress()) - module_base;
    if (caller == pace_loop_caller || caller == pace_last_caller)
        engine.before_present(static_cast<uint32_t>(caller), ctx, arg5, arg6, arg7);
    return native(ctx, a2, a3, a4, arg5, arg6, arg7);
}
bool PaceDetours::schedule(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index)
{
    const auto native = bound->native().schedule;
    return native && native(ctx, burst, gate, timing, index);
}
void* PaceDetours::timestamp(void* a1, int64_t* out, void* lookup, void* timing,
    uint32_t index, uint32_t multiplier)
{
    auto& engine = *bound;
    const auto native = engine.native().timestamp;
    if (!native) return nullptr;
    if (in_timestamp) return native(a1, out, lookup, timing, index, multiplier);
    Guard guard(in_timestamp);
    auto* result = native(a1, out, lookup, timing, index, multiplier);
    engine.adjust_deadline(out, timing, index, multiplier);
    return result;
}
} // namespace nr::fg::vfg
