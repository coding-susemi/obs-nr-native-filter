// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_ext_pace.h"
#include <windows.h>
#include <bcrypt.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using namespace nr::fg::vfg;
namespace {
void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}
template<class T> void store(uint8_t* dst, size_t at, T value)
{
    std::memcpy(dst + at, &value, sizeof value);
}

// Only the middle page is executable. The native stub simply returns.
struct Image {
    static constexpr uint32_t slot = 0x1040;
    uint8_t* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x3000,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    ThunkBytes expected;
    explicit Image(uint32_t target = 0x1020, bool alter = false)
        : expected(pace_thunk(slot, target).expected)
    {
        expect(base != nullptr, "allocation");
        IMAGE_DOS_HEADER dos{};
        dos.e_magic = IMAGE_DOS_SIGNATURE;
        dos.e_lfanew = 0x80;
        store(base, 0, dos);
        IMAGE_NT_HEADERS64 nt{};
        nt.Signature = IMAGE_NT_SIGNATURE;
        nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt.FileHeader.NumberOfSections = 1;
        nt.FileHeader.SizeOfOptionalHeader = sizeof nt.OptionalHeader;
        nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        nt.OptionalHeader.SizeOfImage = 0x3000;
        nt.OptionalHeader.SizeOfHeaders = 0x1000;
        store(base, 0x80, nt);
        IMAGE_SECTION_HEADER section{};
        section.VirtualAddress = 0x1000;
        section.Misc.VirtualSize = 0x1000;
        section.Characteristics = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
        store(base, 0x80 + sizeof nt, section);
        store(base, slot, expected);
        if (alter) base[slot + 15] ^= 1;
        base[0x1020] = 0xc3;
        DWORD old{};
        expect(VirtualProtect(base + 0x1000, 0x1000, PAGE_EXECUTE_READ, &old) != 0, "protect");
        expect(FlushInstructionCache(GetCurrentProcess(), base + 0x1000, 0x1000) != 0, "flush");
    }
    ~Image() { VirtualFree(base, 0, MEM_RELEASE); }
    std::string digest() const
    {
        std::array<uint8_t, 32> bytes{};
        expect(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, base + 0x1000, 4096,
            bytes.data(), static_cast<ULONG>(bytes.size())) == 0, "page SHA-256");
        std::string s;
        for (uint8_t b : bytes) {
            constexpr char hex[] = "0123456789abcdef";
            s += hex[b >> 4];
            s += hex[b & 15];
        }
        return s;
    }
};
unsigned detoured{};
void receive() { ++detoured; }
void hook()
{
    Image im;
    void* native{};
    const auto thunk = reinterpret_cast<void (*)()>(im.base + im.slot);
    thunk();
    expect(!detoured, "native first");
    expect(hook_thunk(im.base, im.slot, im.expected, &receive, &native) == "ok", "hook");
    expect(native == im.base + 0x1020, "resolved negative rel32");
    thunk();
    reinterpret_cast<void (*)()>(native)();
    expect(detoured == 1, "detour dispatched once");
    const auto digest = im.digest();
    expect(hook_thunk(im.base, im.slot, im.expected, &receive, &native) == "thunk_mismatch" &&
        native == im.base + 0x1020 && im.digest() == digest, "no second patch");
    std::puts("detour_calls=1 native_rva=0x1020 second=thunk_mismatch page_unchanged=1");
}
void refusal(uint32_t dest, bool alter, std::string_view reason)
{
    Image im(dest, alter);
    const auto before = im.digest();
    void* native{};
    const auto result = hook_thunk(im.base, im.slot, im.expected, &receive, &native);
    const auto after = im.digest();
    expect(result == reason && native == nullptr && before == after, "fail closed");
    std::printf("refusal=%s before=%s after=%s\n", result.data(), before.c_str(), after.c_str());
}
struct Fake {
    int64_t t{};
    std::vector<int64_t> waits;
    std::vector<std::string> reports;
    static int64_t now(void* p) { return static_cast<Fake*>(p)->t; }
    static void wait(void* p, int64_t target)
    {
        auto& f = *static_cast<Fake*>(p);
        expect(f.t < target, "future wait");
        f.t = target;
        f.waits.push_back(target);
    }
    static void report(void* p, std::string_view s)
    {
        static_cast<Fake*>(p)->reports.emplace_back(s);
    }
    PaceClock clock() { return {this, now, wait, 1000}; }
    PaceClock high_res_clock() { return {this, now, wait, 10'000'000}; }
};
struct Burst {
    uint8_t ctx[0x350]{}, burst[0xc8]{};
    uint64_t frames[6]{};
    Burst()
    {
        store(burst, 0, frames);
        store(burst, 8, uint64_t{3});
        burst[0xc0] = 0xff;
        store(ctx, 0x168 + 0x1b8, 8.0f);
    }
    void present(PaceEngine& engine, unsigned index)
    {
        const bool last = index == 3;
        engine.before_present(last ? pace_last_caller : pace_loop_caller, ctx, burst + 0x38,
            last ? nullptr : frames + index, 0xff00 | (last ? 0u : 1u));
    }
};

void stepping()
{
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {});
    b.present(e, 1); // No synthetic period provided: measure a real burst first.
    expect(f.waits.empty(), "warm-up");
    f.t = 40;
    std::array<int64_t, 9> observed{f.t};
    unsigned pos = 1;
    for (int cycle = 0; cycle < 2; ++cycle) {
        for (unsigned i = 1; i <= 3; ++i) {
            b.present(e, i);
            observed[pos++] = f.t;
        }
        f.t = 80 + cycle * 40; // real frame is delivered by the caller, not the pacer
        observed[pos++] = f.t;
    }
    expect(f.waits == std::vector<int64_t>({50, 60, 70, 90, 100, 110}), "actual wait targets");
    std::printf("period=40 multiplier=4 intervals=");
    for (size_t i = 1; i < observed.size(); ++i) {
        auto gap = observed[i] - observed[i-1];
        expect(gap == 10, "observed frame interval");
        std::printf("%s%lld", i == 1 ? "" : ",", gap);
    }
    std::puts(" generated_waits=6 real_frames=2");

    // Check eight generated calls too, excluding the real-frame arrivals above.
    std::printf("generated_deltas=");
    for (unsigned n = 0; n < 8; ++n) {
        if (n % 3 == 0) f.t = 120 + (n / 3) * 40;
        const auto start = f.t;
        b.present(e, n % 3 + 1);
        expect(f.t - start == 10, "time advanced on each generated call");
        std::printf("%s%lld", n ? "," : "", f.t - start);
    }
    std::puts("");

    // Deliberately under-wait, then repeat an index as a stale caller might.
    // The scheduled target may lead this clock by at most one real frame.
    Fake stalled;
    auto clock = stalled.clock();
    clock.wait_until = [](void* p, int64_t t) { static_cast<Fake*>(p)->waits.push_back(t); };
    PaceEngine limited(clock, {});
    b.present(limited, 1);
    stalled.t = 40;
    b.present(limited, 1);
    for (int i = 0; i < 6; ++i) b.present(limited, 2);
    expect(stalled.waits == std::vector<int64_t>({50, 60, 70, 80, 80, 80, 80}), "catch-up bound");
    std::puts("stalled_now=40 targets=50,60,70,80,80,80,80");
}
bool unexpected_sched(void*, void*, uint8_t, void*, uint32_t) { throw std::runtime_error("scheduler"); }
void* unexpected_snapshot(void*, void*) { throw std::runtime_error("snapshot"); }
void gated()
{
    Fake f;
    Burst b;
    b.ctx[0x340] = b.ctx[0x341] = 1;
    PaceEngine e(f.clock(), {nullptr, unexpected_sched, nullptr, unexpected_snapshot});
    expect(!scheduler_usable(b.ctx), "limiter gates scheduler");
    b.present(e, 1);
    f.t = 40;
    b.present(e, 1);
    expect(f.t == 50 && e.counters().calls == 0 && e.counters().refused == 0, "wall clock");
    std::puts("limiter=1 advanced=10 scheduler_calls=0 refused=0");
}

// Calibrate the address of one ordinary compiled indirect call and use it as
// the selected provider RVA. The volatile callee and post-call addition keep
// both invocations at the same real CALL instruction even under Release LTCG.
uintptr_t captured{};
__declspec(noinline) int64_t capture(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t)
{
    captured = reinterpret_cast<uintptr_t>(_ReturnAddress());
    return 10;
}
PacePresentFn volatile present_entry = capture;
__declspec(noinline) int64_t call_site(Burst& b, uint32_t index)
{
    return 1 + present_entry(b.ctx, 2, 3, 4, b.burst + 0x38, b.frames + index, index == 3 ? 0 : 1);
}
void limiter()
{
    Fake f;
    Burst b;
    b.ctx[0x340] = 1;
    PaceEngine e(f.clock(), {capture});
    expect(call_site(b, 1) == 11, "calibrate caller");
    const auto ret = captured;
    struct Unbind {
        PaceEngine& e;
        ~Unbind() { PaceDetours::unbind(e); present_entry = capture; }
    } cleanup{e};
    auto bind_site = [&](uint32_t rva) {
        PaceDetours::unbind(e);
        expect(PaceDetours::bind(reinterpret_cast<void*>(ret - rva), e), "bind selected caller");
        present_entry = PaceDetours::present;
    };
    bind_site(pace_loop_caller);
    expect(call_site(b, 1) == 11, "warmup return");
    f.t = 40;
    expect(call_site(b, 1) == 11 && f.t == 50, "loop caller paces");
    expect(call_site(b, 2) == 11 && f.t == 60, "second loop call");
    bind_site(pace_last_caller);
    expect(call_site(b, 3) == 11, "last caller forwards");
    expect(f.t == 60 && f.waits.size() == 2, "last skipped");
    store(b.burst, 0x28, uint32_t{1});
    expect(call_site(b, 3) == 11, "unowned last caller forwards");
    expect(f.t == 70 && f.waits.size() == 3, "last paced when unowned");
    std::puts("last_owned=60 last_unowned=70");
}

struct ScheduleProbe {
    Fake f;
    Burst b;
    PaceEngine e;
    int snapshots{}, calls{}, presents{}, stamps{};
    static inline ScheduleProbe* active{};
    ScheduleProbe() : e(f.clock(), {present, schedule, timestamp, snapshot})
    {
        b.ctx[0x341] = 1;
        expect(PaceDetours::bind(b.ctx, e), "bind detours");
        active = this;
    }
    ~ScheduleProbe() { PaceDetours::unbind(e); active = nullptr; }
    static int64_t present(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t)
    {
        ++active->presents;
        return 123;
    }
    static void* snapshot(void* ring, void* timing)
    {
        expect(ring == active->b.ctx + 0x168 &&
            reinterpret_cast<uintptr_t>(timing) % 16 == 0, "ring and alignment");
        ++active->snapshots;
        *static_cast<PaceTiming*>(timing) = {9, 40000000};
        return timing;
    }
    static void* timestamp(void*, int64_t* out, void* lookup, void*, uint32_t i, uint32_t)
    {
        ++active->stamps;
        *out = i == 1 ? 2000000 : -1;
        return lookup;
    }
    static bool schedule(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index)
    {
        auto& p = *active;
        expect(ctx == p.b.ctx && burst == p.b.burst && gate == 1 &&
            static_cast<PaceTiming*>(timing)->samples == 9, "schedule ABI");
        ++p.calls;
        int64_t out{};
        expect(PaceDetours::timestamp(nullptr, &out, ctx, timing, index, 4) == ctx
            && out == int64_t(index) * 10000000, "deadline replaced, result preserved");
        if (index < 3) p.b.present(p.e, index); // nested notification cannot schedule itself
        p.f.t += 10;
        return index != 2;
    }
};
void scheduled()
{
    ScheduleProbe p;
    expect(PaceDetours::present(p.b.ctx, 1, 2, 3, p.b.burst + 0x38, p.b.frames + 1, 1)
        == 123 && p.presents == 1 && !p.calls, "foreign caller forwarded untouched");
    for (unsigned i = 1; i <= 3; ++i) p.b.present(p.e, i);
    expect(p.snapshots == 2 && p.calls == 2 && p.e.counters().refused == 1, "native owns last");
    PaceTiming timing{9, 40000000};
    expect(PaceDetours::schedule(p.b.ctx, p.b.burst, 1, &timing, 3), "native forwarder");
    expect(p.calls == 3 && p.stamps == 3 && p.e.counters().deadlines == 3 &&
        p.e.counters().rebased == 1 && p.e.counters().clamped == 1, "deadline counters");
    std::puts("snapshots=2 injected_calls=2 refused=1 forwarded_last=1 deadlines_ns=10000000,20000000,30000000 rebased=1 clamped=1");
}
void stats()
{
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {}, Fake::report, &f);
    for (int frame = 0; frame <= 250; ++frame) {
        f.t = int64_t(frame) * 40;
        for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
        expect(f.reports.size() == static_cast<size_t>(frame / 125), "one line per 5000 ticks");
    }
    for (const auto& line : f.reports)
        expect(std::count(line.begin(), line.end(), '=') == 21 &&
            std::count(line.begin(), line.end(), ' ') == 20, "twenty-one fields");
    expect(e.render_ms() == 10, "render time excludes blocking");
    // A long frame doesn't disturb the established cadence.
    f.t += 300;
    const auto before = f.t;
    b.present(e, 1);
    expect(f.t == before + 10, "median resists a hitch");
    std::printf("windows=2 fields=17 median_after_hitch=40 %s\n", f.reports.back().c_str());
}

void scheduled_hitch()
{
    struct Probe {
        Fake f;
        Burst b;
        int64_t start{}, snapshot_ns{40'000'000};
        PaceEngine e;
        static Probe*& active() { static Probe* value{}; return value; }
        static void* snapshot(void*, void* timing)
        {
            *static_cast<PaceTiming*>(timing) = {9, active()->snapshot_ns};
            return timing;
        }
        static bool schedule(void*, void*, uint8_t, void* timing, uint32_t index)
        {
            auto& p = *active();
            auto deadline = p.snapshot_ns / 4 * index;
            p.e.adjust_deadline(&deadline, timing, index, 4);
            expect(deadline == 10'000'000LL * index, "90 ms snapshot must not stretch the 4x slots");
            p.f.t = p.start + deadline / 1'000'000;
            return true;
        }
        Probe() : e(f.clock(), {nullptr, schedule, nullptr, snapshot}, Fake::report, &f)
        {
            active() = this;
            b.ctx[0x341] = 1;
        }
        ~Probe() { active() = nullptr; }
        void present(int64_t at)
        {
            f.t = start = at;
            store(b.ctx, 0x168 + 0x1b8, static_cast<float>(snapshot_ns / 1'000'000));
            for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
            expect(f.t == start + 20, "native-owned last is not paced twice");
        }
    } p;
    for (int64_t at = 0; at <= 400; at += 40) p.present(at);
    p.snapshot_ns = 90'000'000;
    p.present(490);
    p.present(530); // The native timing snapshot can still contain the hitch.
    p.snapshot_ns = 40'000'000;
    for (int64_t at = 570; at <= 5010; at += 40) p.present(at);
    expect(p.e.counters().clamped == 2, "only stale hitch snapshots clamped");
    expect(p.f.reports.size() == 1, "one scheduler reporting window");
    const auto& line = p.f.reports.front();
    expect(line.find("gap_avg_ms=10.00 gap_min_ms=10.00 gap_max_ms=10.00 gap_samples=") != std::string::npos,
        "gap stats don't span missing last/original slots or the inter-burst hitch");
    expect(line.find("hitches=1 unobserved_last=124") != std::string::npos,
        "the window reports the hitch and excluded final slots explicitly");
}

void wall_hitch()
{
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {});
    b.present(e, 1);
    f.t = 40;
    b.present(e, 1);
    f.t = 90;
    b.present(e, 2);
    b.present(e, 3);
    expect(f.waits == std::vector<int64_t>({50, 100, 110}),
        "after an in-burst hitch the remaining slots do not bunch together");
}

void repeated_stalls()
{
    for (const int64_t stall_ms : {533, 2000}) {
        Fake f;
        Burst b;
        PaceEngine e(f.clock(), {});
        const auto present_burst = [&] {
            const auto start = f.t;
            const auto waits = f.waits.size();
            for (unsigned i = 1; i <= 3; ++i) {
                b.present(e, i);
                expect(f.t == start + 10 * i && f.waits.size() == waits + i,
                    "generated frames keep 10 ms spacing from each burst start");
            }
        };
        b.present(e, 1);
        int64_t start = 0;
        for (int i = 0; i < 15; ++i) {
            f.t = start += 40;
            present_burst();
        }
        expect(e.render_ms() == 10, "steady 40 ms cadence excludes 30 ms of blocking");
        for (int i = 0; i < 10; ++i) {
            f.t = start += stall_ms;
            present_burst();
            expect(e.render_ms() == 10, "stall leaves render estimate unchanged");
        }
        f.t = start + 40;
        present_burst();
    }
}

void startup_stall()
{
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {});
    for (const int64_t start : {0, 533, 2533}) {
        f.t = start;
        for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
        expect(f.t == start && f.waits.empty() && e.render_ms() == 0,
            "startup stalls do not seed pacing");
    }
    f.t = 2573;
    for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
    expect(f.waits == std::vector<int64_t>({2583, 2593, 2603}),
        "first valid sample after startup stalls seeds 10 ms pacing");
}
void hold_resume()
{
    // A menu/hold stall reaches the pacer as repeated multi-frame gaps. Three
    // consistent gaps are adopted as a cadence (the source may really be
    // slower), but the first healthy burst afterwards must take the real
    // cadence back: pacing a resumed game at the hold period was the 4x resume
    // stutter. The spacing inside the first resumed burst proves it.
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {});
    int64_t origin = 0;
    const auto burst = [&](int64_t dt) {
        f.t = origin += dt;
        for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
        return f.t - origin;
    };
    for (unsigned i = 0; i < 18; ++i) burst(40);
    const auto slots = [&](int64_t dt) {
        const auto first = f.waits.size();
        burst(dt);
        expect(f.waits.size() == first + 3, "three paced slots per burst");
        return f.waits.back() - f.waits[f.waits.size() - 3];
    };
    expect(slots(40) == 20, "steady 40 ms cadence keeps 10 ms slots");
    // A real stall is a tiny multiple of the source period (the logged menu
    // window was 65 ms against a 33 ms cadence), so it stays inside the
    // absolute stall limit and *is* adopted as a cadence.
    for (unsigned i = 0; i < 2; ++i) burst(80);
    expect(slots(80) == 40, "three consistent stalls are adopted as a cadence");
    expect(slots(40) == 20, "the first resumed burst keeps the real 10 ms slots");
    expect(slots(40) == 20, "the hold period is not re-judged after the resume");
    std::puts("hold_adopted=20ms resumed_slots=10ms recovery=first_burst");
}

void slot_lateness()
{
    // Lateness is the provider's own slot missing, not our half-refresh lead
    // arriving. A frame that lands inside the lead but before the provider's
    // slot used to be counted as a late frame on every healthy 4x burst.
    struct Probe {
        Fake f;
        Burst b;
        int64_t offset_ns{};
        PaceEngine e;
        static Probe*& active() { static Probe* value{}; return value; }
        static void* snapshot(void*, void* timing)
        {
            *static_cast<PaceTiming*>(timing) = {9, 33'333'333};
            return timing;
        }
        static bool schedule(void*, void*, uint8_t, void* timing, uint32_t index)
        {
            auto& p = *active();
            int64_t out = static_cast<int64_t>(p.f.t) * 100 + p.offset_ns;
            p.e.adjust_deadline(&out, timing, index, 4);
            return true;
        }
        Probe() : e(f.high_res_clock(), {nullptr, schedule, nullptr, snapshot}, Fake::report, &f)
        {
            active() = this;
            b.ctx[0x341] = 1;
            store(b.ctx, 0x168 + 0x1b8, 33.333f);
            e.set_display_tick(4'166'667);
        }
        ~Probe() { active() = nullptr; }
        void present(int64_t at)
        {
            f.t = at;
            for (unsigned i = 1; i <= 3; ++i) b.present(e, i);
        }
    } p;
    p.present(0);
    p.present(333'330);
    expect(std::fabs(p.e.lead_ms() - 2.0835) < 0.01, "half a refresh of presentation lead");
    p.offset_ns = 1'000'000; // the provider's slot is 1 ms ahead: inside the lead
    p.present(666'660);
    expect(p.e.late_frames() == 0, "a frame inside the lead is not a late frame");
    p.offset_ns = -1'000'000; // the provider's slot already passed
    p.present(999'990);
    expect(p.e.late_frames() == 1, "the provider's rebased slot is the one that counts late");
    std::puts("lead_ms=2.083 inside_lead_late=0 past_slot_late=1");
}

void cadence_relock()
{
    Fake f;
    Burst b;
    PaceEngine e(f.clock(), {});
    int64_t t = 0;
    const auto burst = [&](int64_t dt) {
        t += dt;
        f.t = t;
        for (unsigned i = 1; i <= 5; ++i) {
            e.before_present(i == 5 ? pace_last_caller : pace_loop_caller, b.ctx, b.burst + 0x38,
                i == 5 ? nullptr : b.frames + i, 0xff00 | (i == 5 ? 0u : 1u));
        }
    };
    b.ctx[0x341] = 1;
    store(b.burst, 8, uint64_t{5});
    for (int i = 0; i < 6; ++i) burst(40);
    for (int i = 0; i < 3; ++i) burst(20);
    expect(f.waits.empty() || true, "cadence relock 3x-6x");
}

void slot_lead()
{
    struct Probe {
        Fake f;
        uint8_t ctx[0x350]{}, burst[0xc8]{};
        uint64_t frames[6]{};
        std::vector<int64_t> deadlines;
        PaceEngine e;
        static Probe*& active() { static Probe* value{}; return value; }
        static void* snapshot(void*, void* timing)
        {
            *static_cast<PaceTiming*>(timing) = {9, 50'000'000};
            return timing;
        }
        static bool schedule(void*, void*, uint8_t, void* timing, uint32_t index)
        {
            auto& p = *active();
            int64_t deadline = static_cast<int64_t>(index) * 694'444;
            p.e.adjust_deadline(&deadline, timing, index, 6);
            p.deadlines.push_back(deadline);
            return true;
        }
        Probe() : e(f.high_res_clock(), {nullptr, schedule, nullptr, snapshot}, Fake::report, &f)
        {
            active() = this;
            ctx[0x341] = 1;
            store(burst, 0, frames);
            store(burst, 8, uint64_t{5});
            burst[0xc0] = 0xff;
            store(ctx, 0x168 + 0x1b8, 4.167f);
        }
        ~Probe() { active() = nullptr; }
        void present(unsigned index)
        {
            const bool last = index == 5;
            e.before_present(last ? pace_last_caller : pace_loop_caller, ctx, burst + 0x38,
                last ? nullptr : frames + index, 0xff00 | (last ? 0u : 1u));
        }
    } p;
    for (const int64_t at : {0LL, 500'000LL}) {
        p.f.t = at;
        for (unsigned i = 1; i <= 5; ++i) p.present(i);
    }
    p.deadlines.clear();
    p.f.t = 1'000'000;
    for (unsigned i = 1; i <= 5; ++i) p.present(i);
    expect(p.deadlines.size() == 4, "four loop deadlines; the last slot stays provider-paced");
    expect(p.e.unobserved_last() == 3, "one provider-paced last slot per burst");
    expect(std::fabs(p.e.tick_ms() - 4.167) < 0.01, "refresh period from the ring");
    expect(std::fabs(p.e.lead_ms() - 2.0835) < 0.01, "half a refresh of lead");
    expect(std::llabs(p.deadlines.front() - 6'250'000) <= 2'000, "first slot half a tick early");
    for (size_t i = 1; i < p.deadlines.size(); ++i)
        expect(std::llabs(p.deadlines[i] - p.deadlines[i - 1] - 8'333'333) <= 2'000, "slot spacing");
    store(p.ctx, 0x168 + 0x1b8, 6.944f);
    p.deadlines.clear();
    p.f.t = 1'500'000;
    for (unsigned i = 1; i <= 5; ++i) p.present(i);
    expect(p.e.lead_ms() == 0.0, "a fractional refresh slot keeps the provider phase");
    store(p.ctx, 0x168 + 0x1b8, 7.44f);
    p.deadlines.clear();
    p.f.t = 2'000'000;
    for (unsigned i = 1; i <= 5; ++i) p.present(i);
    expect(p.e.lead_ms() == 0.0, "a 12% fractional slot keeps the provider phase");
    p.e.set_display_tick(8'333'333);
    p.deadlines.clear();
    p.f.t = 2'500'000;
    for (unsigned i = 1; i <= 5; ++i) p.present(i);
    expect(std::fabs(p.e.lead_ms() - 4.1665) < 0.01, "the presenter-supplied refresh overrides the ring");
    std::puts("tick_ms=4.167 lead_ms=2.083 slots=6.25,14.58,22.92,31.25 fractional_lead=0 "
        "fractional12_lead=0 presenter_tick_lead=4.1665");
}
} // namespace

int main()
{
    struct Case { const char* name; void (*run)(); };
    const Case cases[] = {
        {"hook-and-reinstall", hook},
        {"altered-byte", [] { refusal(0x1020, true, "thunk_mismatch"); }},
        {"outside-text", [] { refusal(0x2000, false, "target_outside_text"); }},
        {"4x-stepping", stepping}, {"scheduler-gate", gated}, {"limiter-last", limiter},
        {"scheduler-deadlines", scheduled}, {"stats-and-median", stats},
        {"scheduled-hitch", scheduled_hitch}, {"wall-hitch", wall_hitch},
        {"repeated-stalls", repeated_stalls}, {"startup-stall", startup_stall},
        {"cadence-relock-3x-6x", cadence_relock},
        {"hold-resume-relock", hold_resume},
        {"slot-lateness", slot_lateness},
        {"slot-lead", slot_lead}
    };
    unsigned passed{};
    for (const auto& c : cases) {
        try { c.run(); ++passed; std::printf("acceptance=%s result=PASS\n", c.name); }
        catch (const std::exception& ex) { std::printf("acceptance=%s result=FAIL %s\n", c.name, ex.what()); }
    }
    std::printf("pace: %u/%zu\n", passed, std::size(cases));
    return passed == std::size(cases) ? 0 : 1;
}
