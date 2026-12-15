// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_c8_score.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace nr::fg::vfg;

namespace {

void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

struct Scratch {
    fs::path root;
    Scratch()
    {
        static unsigned counter = 0;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() /
            ("xefg_c8_score_tests_" + std::to_string(stamp) + "_" + std::to_string(++counter));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / "c8" / "dlls", ec);
    }
    ~Scratch()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path c8() const { return root / "c8"; }
};

void put(const fs::path& path, const std::string& text)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary);
    expect(static_cast<bool>(file), "write file");
    file << text;
    expect(static_cast<bool>(file), "flush file");
}

void erase(const fs::path& path)
{
    std::error_code ec;
    fs::remove(path, ec);
}

void append_text(const fs::path& path, const std::string& text)
{
    std::ofstream file(path, std::ios::binary | std::ios::app);
    expect(static_cast<bool>(file), "append file");
    file << text;
    expect(static_cast<bool>(file), "flush file");
}

std::string decimal(double value)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(6) << value;
    return out.str();
}

const char* kFgBody = "libxess_fg-synthetic-module-body";
const char* kXellBody = "libxell-synthetic-module-body";

struct Capture {
    fs::path root;
    fs::path c8() const { return root / "c8"; }
    fs::path csv(unsigned mult) const { return c8() / (std::to_string(mult) + ".csv"); }
    fs::path trace(unsigned mult) const { return c8() / (std::to_string(mult) + "-trace.txt"); }
    fs::path log(unsigned mult) const { return c8() / (std::to_string(mult) + "-presenter.log"); }
};

std::string csv_row(const char* type, double displayMs, bool displayed, double intervalMs)
{
    std::ostringstream out;
    const double ticks = displayMs * 1000.0; // qpc_hz=1000000 -> one tick per microsecond
    out << "obs-nr-fg-presenter.exe,4242,0x1,PresentMon,1,0,0,Hardware: Legacy Flip," << type << ","
        << std::fixed << std::setprecision(3) << ticks
        << ",1,1,0,1,1,0,2," << (displayed ? "16.600" : "NA") << ",0,"
        << decimal(intervalMs) << ",0.2," << (displayed ? decimal(intervalMs) : "0") << ",0,2\n";
    return out.str();
}

std::string csv_header(bool frameType)
{
    std::string header =
        "Application,ProcessID,SwapChainAddress,PresentRuntime,SyncInterval,PresentFlags,"
        "AllowsTearing,PresentMode,";
    if (frameType) header += "FrameType,";
    header +=
        "CPUStartQPC,MsCPUBusy,MsCPUWait,MsGPULatency,MsGPUTime,MsGPUBusy,MsGPUWait,DisplayLatency,"
        "DisplayedTime,MsAnimationError,MsBetweenPresents,MsInPresentAPI,MsBetweenDisplayChange,"
        "MsUntilDisplayed,MsRenderPresentLatency\n";
    return header;
}

void write_hashes(const Capture& cap)
{
    put(cap.c8() / "dlls" / "libxess_fg.dll", kFgBody);
    put(cap.c8() / "dlls" / "libxell.dll", kXellBody);
    std::ostringstream out;
    out << "libxess_fg.dll sha256=" << sha256_hex(kFgBody) << "\n";
    out << "libxell.dll sha256=" << sha256_hex(kXellBody) << "\n";
    put(cap.c8() / "hashes.txt", out.str());
}

// Builds a real-format PresentMon capture: every burst starts with one
// Application frame and carries one Intel XeFG frame per remaining display
// offset. Boundary times and the saved trace use qpc_hz=1000000.
void write_capture(const Capture& cap, unsigned multiplier, unsigned requested, unsigned configured,
    double periodMs, const std::vector<std::vector<double>>& bursts, bool frameType = true,
    bool withHashes = true, bool withDroppedRows = true)
{
    std::ostringstream csv;
    csv << csv_header(frameType);
    std::ostringstream trace;
    trace << "# xefg-c8-trace v1\nqpc_hz=1000000\ninput_period_ms=" << decimal(periodMs) << "\n";
    const double interval = periodMs / static_cast<double>(configured);
    for (std::size_t i = 0; i != bursts.size(); ++i) {
        const double boundary = 1000.0 + static_cast<double>(i) * periodMs;
        trace << "burst index=" << i << " qpc=" << decimal(boundary * 1000.0) << "\n";
        for (std::size_t j = 0; j != bursts[i].size(); ++j) {
            const double at = boundary + bursts[i][j];
            const char* type = j == 0 ? "Application" : "Intel XeFG";
            csv << csv_row(type, at, true, interval);
        }
        if (withDroppedRows && i % 3 == 0) {
            // A submitted frame that never reached the display: it must not
            // count toward the burst total.
            csv << csv_row("Intel XeFG", boundary + 0.5, false, 0.0);
        }
    }
    put(cap.csv(multiplier), csv.str());
    put(cap.trace(multiplier), trace.str());
    std::ostringstream log;
    log << "event=xefg_count requested=" << requested << " ceiling=5 configured=" << configured
        << " reported_max=5 observed=" << configured << " source=getter reason=ok recovery=0\n";
    log << "event=xefg_observed observed=" << configured << " configured=" << configured
        << " requested=" << requested << " ceiling=5 present_id=7\n";
    put(cap.log(multiplier), log.str());
    if (withHashes) write_hashes(cap);
}

std::vector<double> uniform_offsets(unsigned configured, double periodMs)
{
    const double interval = periodMs / static_cast<double>(configured);
    std::vector<double> offsets;
    for (unsigned j = 0; j != configured; ++j) offsets.push_back(1.0 + static_cast<double>(j) * interval);
    return offsets;
}

std::vector<std::vector<double>> repeated(unsigned bursts, const std::vector<double>& offsets)
{
    return std::vector<std::vector<double>>(bursts, offsets);
}

C8Report score(const Capture& cap, const fs::path& log)
{
    C8Input input;
    input.capture = cap.root;
    input.log = log;
    return score_c8_capture(input);
}

C8Row row_of(const C8Report& report, unsigned multiplier)
{
    for (const C8Row& row : report.rows)
        if (row.multiplier == multiplier) return row;
    throw std::runtime_error("row missing");
}

bool reason_has(const C8Row& row, const char* token)
{
    return row.reason.find(token) != std::string::npos;
}

// 1. A good 4x trace passes; a single burst that loses a frame while the next
// gains one fails even though the displayed total matches.
void good_4x()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    const C8Report report = score(cap, cap.log(4));
    const C8Row& row = row_of(report, 4);
    expect(row.verdict == C8Verdict::pass, "good 4x passes");
    expect(row.bursts == 24 && row.burstsOk == 24, "all bursts full");
    expect(row.displayed == 96, "dropped rows excluded from displayed count");
    expect(row.originals == 24 && row.generated == 72, "frame types separated");
    expect(row.targetMs > 4.99 && row.targetMs < 5.01, "target is input/configured");
    expect(row.medianMs > 4.99 && row.medianMs < 5.01, "median interval targets 5 ms");
    expect(report.summary.find("libxess_fg.dll") != std::string::npos, "summary names both modules");

    std::vector<std::vector<double>> lost = repeated(24, uniform_offsets(4, 20.0));
    lost[10] = {1.0, 6.0, 11.0};             // one frame lost
    lost[11] = {1.0, 6.0, 11.0, 16.0, 18.0}; // next burst gains one
    write_capture(cap, 4, 4, 4, 20.0, lost);
    const C8Row& skewed = row_of(score(cap, cap.log(4)), 4);
    expect(skewed.verdict == C8Verdict::fail, "loss-and-gain fails per burst");
    expect(reason_has(skewed, "count_bursts"), "per-burst count is the failing gate");
    expect(skewed.displayed == 96, "total displayed matches despite the skew");
}

// 2. A capture that asks for 6x but paces 2x fails, as does one that reports 6x
// while dropping a frame every fourth burst.
void six_reported_two_paced()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 6, 6, 6, 20.0, repeated(40, {1.0, 11.0}));
    const C8Row& paced = row_of(score(cap, cap.log(6)), 6);
    expect(paced.verdict == C8Verdict::fail, "6x at 2x pacing fails");
    expect(reason_has(paced, "count_bursts"), "2x bursts cannot satisfy a 6x total");

    const auto offsets = uniform_offsets(6, 20.0);
    std::vector<std::vector<double>> dropped = repeated(40, offsets);
    for (std::size_t i = 3; i < dropped.size(); i += 4) dropped[i].pop_back();
    write_capture(cap, 6, 6, 6, 20.0, dropped);
    const C8Row& everyFourth = row_of(score(cap, cap.log(6)), 6);
    expect(everyFourth.verdict == C8Verdict::fail, "one dropped frame per fourth burst fails");
    expect(reason_has(everyFourth, "count_bursts"), "75% of bursts are not enough");
}

// 3. The negative 3,5,7 ms trace at a 5 ms target is rejected by the spacing
// gate even though every burst displays the configured four frames.
void three_five_seven()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 4, 4, 4, 20.0, repeated(24, {0.0, 3.0, 8.0, 15.0}));
    const C8Row& row = row_of(score(cap, cap.log(4)), 4);
    expect(row.verdict == C8Verdict::fail, "3,5,7 ms is rejected");
    expect(!reason_has(row, "count_bursts"), "rejection is not a count failure");
    expect(reason_has(row, "spacing_inside"), "outside-band intervals are the failing gate");
    expect(row.medianMs > 4.99 && row.medianMs < 5.01, "median is still 5 ms");
    expect(row.minMs > 2.99 && row.minMs < 3.01 && row.maxMs > 6.99 && row.maxMs < 7.01,
        "3 ms and 7 ms extremes observed");
    expect(row.insidePct < 95.0, "inside-band share below 95%");
}

// 4. Absent or unverifiable input reads incomplete, never pass.
void incomplete_inputs()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 6, 6, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    const C8Row& mismatch = row_of(score(cap, cap.log(6)), 6);
    expect(mismatch.verdict == C8Verdict::incomplete, "configured != requested is incomplete");
    expect(reason_has(mismatch, "configured_mismatch"), "configured mismatch named");

    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    erase(cap.trace(4));
    const C8Row& noTrace = row_of(score(cap, cap.log(4)), 4);
    expect(noTrace.verdict == C8Verdict::incomplete, "missing saved trace is incomplete");
    expect(reason_has(noTrace, "trace_missing"), "missing trace named");

    // Boundaries jitter around 15 ms while the trace declares 20 ms: the
    // declared period is not verified, so the row cannot pass.
    std::ostringstream trace;
    trace << "# xefg-c8-trace v1\nqpc_hz=1000000\ninput_period_ms=20.000000\n";
    const double jitter[] = {1000.0, 1010.0, 1025.0, 1041.0, 1060.0, 1074.0, 1089.0, 1105.0};
    for (std::size_t i = 0; i != std::size(jitter); ++i)
        trace << "burst index=" << i << " qpc=" << decimal(jitter[i] * 1000.0) << "\n";
    put(cap.trace(4), trace.str());
    const C8Row& unverified = row_of(score(cap, cap.log(4)), 4);
    expect(unverified.verdict == C8Verdict::incomplete, "unverified input period is incomplete");
    expect(reason_has(unverified, "input_period_unverified"), "unverified period named");

    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)), false);
    const C8Row& noTypes = row_of(score(cap, cap.log(4)), 4);
    expect(noTypes.verdict == C8Verdict::incomplete, "missing FrameType is incomplete");
    expect(reason_has(noTypes, "frame_type_missing"), "missing FrameType named");

    put(cap.csv(4), csv_header(true));
    const C8Row& headerOnly = row_of(score(cap, cap.log(4)), 4);
    expect(headerOnly.verdict == C8Verdict::incomplete, "header-only CSV is incomplete");
    expect(reason_has(headerOnly, "csv_rows_missing"), "empty CSV named");

    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    put(cap.log(4), "event=xefg_teardown presents=0\n");
    const C8Row& noCount = row_of(score(cap, cap.log(4)), 4);
    expect(noCount.verdict == C8Verdict::incomplete, "missing count line is incomplete");
    expect(reason_has(noCount, "count_line_missing"), "missing count line named");

    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    append_text(cap.csv(4), "garbage,row,without,a,time\n");
    const C8Row& malformed = row_of(score(cap, cap.log(4)), 4);
    expect(malformed.verdict == C8Verdict::incomplete, "malformed CSV row cannot pass");
    expect(reason_has(malformed, "csv_malformed"), "malformed CSV named");
}

// 5. Both provider hashes land in the sheet; a changed module fails the row.
void hash_drift()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 4, 4, 4, 20.0, repeated(24, uniform_offsets(4, 20.0)));
    expect(row_of(score(cap, cap.log(4)), 4).verdict == C8Verdict::pass, "matching pair passes");

    put(cap.c8() / "dlls" / "libxell.dll", std::string(kXellBody) + "-changed");
    const C8Report changed = score(cap, cap.log(4));
    const C8Row& drifted = row_of(changed, 4);
    expect(drifted.verdict == C8Verdict::fail, "changed hash fails the row");
    expect(reason_has(drifted, "hash_changed"), "changed hash named");
    expect(changed.summary.find(sha256_hex(kFgBody)) != std::string::npos, "fg hash in sheet");
    expect(changed.summary.find(sha256_hex(std::string(kXellBody) + "-changed")) != std::string::npos,
        "observed xell hash in sheet");
    expect(changed.summary.find("| changed |") != std::string::npos, "changed status in sheet");

    erase(cap.c8() / "hashes.txt");
    erase(cap.c8() / "dlls" / "libxess_fg.dll");
    erase(cap.c8() / "dlls" / "libxell.dll");
    const C8Row& missing = row_of(score(cap, cap.log(4)), 4);
    expect(missing.verdict == C8Verdict::incomplete, "missing hash pair is incomplete");
    expect(reason_has(missing, "hash_missing"), "missing hash named");

    expect(sha256_hex("abc") ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "sha-256 known vector");
}

// 6. A stock 2x trace is scored on count only: irregular display spacing does
// not gate it.
void stock_2x_count_only()
{
    Scratch scratch;
    Capture cap{scratch.root};
    write_capture(cap, 2, 2, 2, 20.0, repeated(24, {1.0, 7.0}));
    const C8Row& row = row_of(score(cap, cap.log(2)), 2);
    expect(row.verdict == C8Verdict::pass, "stock 2x pass on count");
    expect(row.bursts == 24 && row.burstsOk == 24, "2x bursts computed");
    expect(row.medianMs > 5.99 && row.medianMs < 6.01, "2x timing recorded as baseline");
    expect(row.insidePct >= 0.0 && row.insidePct < 95.0, "2x baseline is outside the 3x-6x band");
    expect(row.reason == "ok", "2x spacing is not a gate");
}

// 7. A trace written with the header-documented `burst_ms=` token scores
// normally, legacy `burst ms=` still parses, and unknown tokens read incomplete.
void documented_burst_ms_token()
{
    Scratch scratch;
    Capture cap{scratch.root};
    const double periodMs = 20.0;
    const unsigned burstsCount = 24;
    write_capture(cap, 4, 4, 4, periodMs, repeated(burstsCount, uniform_offsets(4, periodMs)));

    auto write_trace = [&](const char* lineFormat) {
        std::ostringstream trace;
        trace << "# xefg-c8-trace v1\nqpc_hz=1000000\ninput_period_ms=" << decimal(periodMs) << "\n";
        for (unsigned i = 0; i != burstsCount; ++i) {
            const double boundaryMs = 1000.0 + static_cast<double>(i) * periodMs;
            if (std::string(lineFormat) == "burst_ms=") {
                trace << "burst_ms=" << decimal(boundaryMs) << "\n";
            } else if (std::string(lineFormat) == "burst index burst_ms=") {
                trace << "burst index=" << i << " burst_ms=" << decimal(boundaryMs) << "\n";
            } else if (std::string(lineFormat) == "burst ms=") {
                trace << "burst index=" << i << " ms=" << decimal(boundaryMs) << "\n";
            } else {
                trace << lineFormat << decimal(boundaryMs) << "\n";
            }
        }
        put(cap.trace(4), trace.str());
    };

    write_trace("burst_ms=");
    const C8Row& docRow = row_of(score(cap, cap.log(4)), 4);
    expect(docRow.verdict == C8Verdict::pass, "documented burst_ms= passes");
    expect(docRow.bursts == burstsCount && docRow.burstsOk == burstsCount,
        "documented burst_ms= scores all bursts");
    expect(docRow.reason == "ok", "documented burst_ms= reason ok");

    write_trace("burst index burst_ms=");
    const C8Row& indexedDocRow = row_of(score(cap, cap.log(4)), 4);
    expect(indexedDocRow.verdict == C8Verdict::pass, "indexed burst_ms= passes");

    write_trace("burst ms=");
    const C8Row& legacyRow = row_of(score(cap, cap.log(4)), 4);
    expect(legacyRow.verdict == C8Verdict::pass, "legacy burst ms= alias still passes");

    write_trace("burst_unknown=");
    const C8Row& unknownPrefix = row_of(score(cap, cap.log(4)), 4);
    expect(unknownPrefix.verdict == C8Verdict::incomplete, "unknown burst_unknown= is incomplete");
    expect(reason_has(unknownPrefix, "bursts_missing"), "unknown token reports bursts_missing");

    write_trace("burst bogus=");
    const C8Row& unknownKey = row_of(score(cap, cap.log(4)), 4);
    expect(unknownKey.verdict == C8Verdict::incomplete, "unknown burst bogus= is incomplete");
    expect(reason_has(unknownKey, "bursts_missing"), "unknown key reports bursts_missing");
}

void default_format_drops()
{
    Scratch scratch;
    Capture cap{scratch.root};
    const double periodMs = 20.0;
    const auto offsets = uniform_offsets(4, periodMs);
    std::ostringstream csv;
    csv << "Application,ProcessID,SwapChainAddress,Runtime,SyncInterval,PresentFlags,"
           "AllowsTearing,PresentMode,FrameType,TimeInQPC,MsBetweenPresents,"
           "MsInPresentAPI,MsBetweenDisplayChange,MsUntilDisplayed\n";
    std::ostringstream trace;
    trace << "# xefg-c8-trace v1\nqpc_hz=1000000\ninput_period_ms=" << decimal(periodMs) << "\n";
    for (unsigned i = 0; i != 24; ++i) {
        const double boundary = 1000.0 + static_cast<double>(i) * periodMs;
        trace << "burst index=" << i << " qpc=" << decimal(boundary * 1000.0) << "\n";
        for (unsigned j = 0; j != 4; ++j) {
            const double at = boundary + offsets[j];
            csv << "obs-nr-fg-presenter.exe,4242,0x1,DXGI,1,0,0,Hardware: Legacy Flip,"
                << (j == 0 ? "Application" : "Intel XeFG") << ","
                << std::fixed << std::setprecision(3) << (at * 1000.0) << ","
                << decimal(periodMs / 4.0) << ",0.2,5.0,0.000\n";
        }
        if (i % 4 == 0) {
            csv << "obs-nr-fg-presenter.exe,4242,0x1,DXGI,1,0,0,Hardware: Legacy Flip,"
                << "Intel XeFG," << std::fixed << std::setprecision(3) << ((boundary + 0.5) * 1000.0)
                << ",5.0,0.2,NA,NA\n";
        }
    }
    // Re-test without MsBetweenDisplayChange column (TimeInQPC + MsUntilDisplayed == NA only)
    std::ostringstream csvDefaultOnly;
    csvDefaultOnly << "Application,ProcessID,FrameType,TimeInQPC,MsUntilDisplayed\n";
    for (unsigned i = 0; i != 24; ++i) {
        const double boundary = 1000.0 + static_cast<double>(i) * periodMs;
        for (unsigned j = 0; j != 4; ++j) {
            const double at = boundary + offsets[j];
            csvDefaultOnly << "obs-nr-fg-presenter.exe,4242,"
                << (j == 0 ? "Application" : "Intel XeFG") << ","
                << std::fixed << std::setprecision(3) << (at * 1000.0) << ",0.000\n";
        }
        if (i % 4 == 0) {
            csvDefaultOnly << "obs-nr-fg-presenter.exe,4242,Intel XeFG,"
                << std::fixed << std::setprecision(3) << ((boundary + 0.5) * 1000.0) << ",NA\n";
        }
    }
    write_capture(cap, 4, 4, 4, periodMs, repeated(24, offsets));
    put(cap.csv(4), csvDefaultOnly.str());
    const C8Row& row = row_of(score(cap, cap.log(4)), 4);
    expect(row.verdict == C8Verdict::pass, "default TimeInQPC + MsUntilDisplayed==NA format passes");
    expect(row.bursts == 24 && row.burstsOk == 24, "default format excludes NA dropped rows cleanly");
}

} // namespace

int main()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"good-4x", good_4x},
        {"six-at-two", six_reported_two_paced},
        {"3-5-7", three_five_seven},
        {"incomplete-inputs", incomplete_inputs},
        {"hash-drift", hash_drift},
        {"stock-2x-count-only", stock_2x_count_only},
        {"documented-burst-ms-token", documented_burst_ms_token},
        {"default-format-drops", default_format_drops},
    };
    unsigned passed = 0;
    for (const Case& test : cases) {
        try {
            test.run();
            ++passed;
            std::printf("acceptance=%s result=PASS\n", test.name);
        } catch (const std::exception& ex) {
            std::printf("acceptance=%s result=FAIL %s\n", test.name, ex.what());
        }
    }
    std::printf("c8: %u/%zu\n", passed, std::size(cases));
    return passed == std::size(cases) ? 0 : 1;
}
