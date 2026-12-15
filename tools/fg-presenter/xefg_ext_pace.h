// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace nr::fg::vfg {

using ThunkBytes = std::array<uint8_t, 16>;
struct PaceThunk {
    uint32_t rva;
    ThunkBytes expected;
};
constexpr PaceThunk pace_thunk(uint32_t rva, uint32_t target)
{
    ThunkBytes bytes{};
    bytes.fill(0xcc);
    bytes[0] = 0xe9;
    for (unsigned i = 0; i != 4; ++i)
        bytes[1 + i] = static_cast<uint8_t>((target - rva - 5) >> (8 * i));
    return {rva, bytes};
}
inline constexpr auto pace_present = pace_thunk(0x25c0, 0x21f730);
inline constexpr auto pace_schedule = pace_thunk(0x3100, 0x21ee30);
inline constexpr auto pace_timestamp = pace_thunk(0x3430, 0x224b30);
inline constexpr uint32_t pace_ring_snapshot_rva = 0x224cf0;
inline constexpr uint32_t pace_loop_caller = 0x2202ed, pace_last_caller = 0x220467;

// Install only while the provider is quiescent. On success *native is the
// original jump destination (copying PC-relative bytes elsewhere would break it).
// On refusal *native is unchanged. The owner retains expected for uninstall.
std::string_view hook_thunk(void* base, uint32_t rva, const ThunkBytes& expected,
    void* detour, void** native);

struct PaceClock {
    void* user;
    int64_t (*now)(void*);
    void (*wait_until)(void*, int64_t);
    int64_t ticks_per_second;
};
struct alignas(16) PaceTiming {
    int64_t samples, median_ns;
};
static_assert(sizeof(PaceTiming) == 16);
using PacePresentFn = int64_t (*)(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t);
using PaceSchedFn = bool (*)(void*, void*, uint8_t, void*, uint32_t);
using PaceTimestampFn = void* (*)(void*, int64_t*, void*, void*, uint32_t, uint32_t);
using PaceSnapshotFn = void* (*)(void*, void*);
struct PaceNative {
    PacePresentFn present{};
    PaceSchedFn schedule{};
    PaceTimestampFn timestamp{};
    PaceSnapshotFn snapshot{};
};
struct PaceCounters {
    uint64_t calls{}, refused{}, deadlines{}, rebased{}, clamped{};
};
bool scheduler_usable(const void* ctx) noexcept;

// One engine per swapchain/present thread. The clock is monotonic, starts at
// a nonnegative tick and may start at zero. Native callbacks use the fg78 ABI.
class PaceEngine {
public:
    using Report = void (*)(void*, std::string_view);
    PaceEngine(PaceClock clock, PaceNative native, Report report = nullptr, void* user = nullptr);
    void before_present(uint32_t caller_rva, void* ctx, void* arg5, void* arg6, uint64_t arg7);
    void adjust_deadline(int64_t* out, const void* timing, uint32_t index, uint32_t multiplier);
    const PaceNative& native() const noexcept { return native_; }
    const PaceCounters& counters() const noexcept { return counters_; }
    double render_ms() const noexcept;
    double tick_ms() const noexcept;
    double lead_ms() const noexcept;
    uint64_t late_frames() const noexcept { return late_; }
    uint64_t unobserved_last() const noexcept { return unobserved_last_; }
    void set_display_tick(int64_t ns) noexcept { display_tick_ = ns > 0 ? ns : 0; }

private:
    void note_burst(int64_t now, uint32_t multiplier);
    void record_gap(int64_t now, uint32_t index, uint32_t multiplier);
    void update_tick();
    void update_lead();
    double ms(int64_t ticks) const noexcept;
    PaceClock clock_;
    PaceNative native_;
    Report report_;
    void* report_user_;
    PaceCounters counters_{};
    std::array<int64_t, 15> periods_{};
    size_t samples_{}, pos_{};
    unsigned shifted_bursts_{};
    bool slow_release_{};
    int64_t candidate_period_{};
    int64_t burst_start_{-1}, period_{}, interval_{}, target_{}, blocked_{}, render_{};
    const uint8_t* ring_{};
    int64_t deadline_{}, step_{}, tick_{}, lead_{}, late_max_{}, display_tick_{};
    uint32_t last_index_{}, last_multiplier_{};
    int64_t last_gap_at_{-1}, window_start_{}, gap_min_{}, gap_max_{};
    double gap_sum_{}, inside_sum_{};
    uint32_t last_gap_index_{};
    uint64_t gaps_{}, hitches_{}, unobserved_last_{}, late_{};
    bool presenting_{};
};

// Bind before installing any of these ABI entry points. Restore all thunks
// and drain calls before unbinding or destroying the engine. No presenter
// globals, and no TLS binding that would be lost on the provider's thread.
class PaceDetours {
public:
    static bool bind(const void* base, PaceEngine& engine) noexcept;
    static void unbind(PaceEngine& engine) noexcept;
    static int64_t present(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t);
    static bool schedule(void*, void*, uint8_t, void*, uint32_t);
    static void* timestamp(void*, int64_t*, void*, void*, uint32_t, uint32_t);
};
} // namespace nr::fg::vfg
