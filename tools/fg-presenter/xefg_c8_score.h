// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// C8 evidence scorer for XeFG multiplier runs.
//
// The scorer is a pure reader: it never launches PresentMon, never starts a
// presenter and never touches a GPU. It consumes the artefacts a C8 attempt
// saves and decides, per requested multiplier, whether the capture proves the
// configured frame count was paced onto the display.
//
// Capture layout (capture may be the attempt directory or its c8 directory):
//   <c8>/<mult>.csv             PresentMon CSV (--qpc_time --track_frame_type)
//   <c8>/<mult>-trace.txt       saved labelled burst trace (see below)
//   <c8>/<mult>-presenter.log   per-multiplier presenter log (optional; the
//                               scorer also accepts one shared --log)
//   <c8>/hashes.txt             recorded pair, written before the run:
//                               libxess_fg.dll sha256=<hex>
//                               libxell.dll sha256=<hex>
//   <c8>/dlls/libxess_fg.dll    the modules that were run (also accepted at
//   <c8>/dlls/libxell.dll       <c8>/ or the capture root)
//
// Saved labelled trace, one burst boundary per input present, on the same QPC
// clock PresentMon records with --qpc_time:
//   # xefg-c8-trace v1
//   qpc_hz=10000000
//   input_period_ms=20.000000
//   burst index=0 qpc=123456789
//   burst index=1 qpc=123656789
// `burst_ms=<ms>` (or `burst index=<N> burst_ms=<ms>`) is accepted in place of
// `burst qpc=...`; legacy aliases `burst ms=<ms>`, `burst=<ms>`, `burst <ms>`,
// and `period_ms=<ms>` (for `input_period_ms=`) are also accepted. The declared
// input period is only accepted when the recorded boundaries agree with it, so
// a capture without a verified period reads incomplete instead of passing.
//
// Thresholds (never relaxed): configured must equal requested; FrameType must
// separate originals from generated frames; >= 99% of input bursts must show the
// configured total as displayed PresentMon frames; for 3x-6x the median display
// interval must sit within 15% of input_period/configured, the maximum at most
// 2x that target, no interval below 0.5x, and >= 95% of intervals within +/-15%.
// A stock 2x row is scored on count only. A recorded DLL hash that differs from
// the module beside the capture fails every row; absent input never passes.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nr::fg::vfg {

enum class C8Verdict : uint8_t { pass, fail, incomplete };
const char* c8_verdict_name(C8Verdict verdict) noexcept;

// One pass/fail row per requested multiplier. Fields left at -1 (or 0) were not
// produced because an input was missing; the summary renders them as "-".
struct C8Row {
    uint32_t multiplier = 0;
    C8Verdict verdict = C8Verdict::incomplete;
    std::string reason = "capture_missing";
    uint32_t requested = 0;
    uint32_t configured = 0;
    uint32_t observed = 0;
    bool countLine = false;
    bool configuredMatch = false;
    bool frameTypeEvidence = false;
    double inputPeriodMs = -1.0;
    double targetMs = -1.0;
    double medianMs = -1.0;
    double minMs = -1.0;
    double maxMs = -1.0;
    double insidePct = -1.0;
    std::size_t bursts = 0;
    std::size_t burstsOk = 0;
    std::size_t displayed = 0;
    std::size_t originals = 0;
    std::size_t generated = 0;
    std::string csvPath;
    std::string tracePath;
    std::string logPath;
};

// Both provider modules are reported even when a side is absent: module names
// match the files an owner hashes before and after a C8 run.
struct C8HashRow {
    std::string module;
    std::string recorded;
    std::string observed;
    bool recordedPresent = false;
    bool observedPresent = false;
    bool match = false;
};

struct C8Report {
    std::vector<C8Row> rows;
    std::vector<C8HashRow> hashes;
    std::string summary;
    bool allPass() const noexcept;
};

struct C8Input {
    std::filesystem::path capture;
    std::filesystem::path log;
    // Optional explicit trace, used only when the capture holds one multiplier.
    std::filesystem::path savedTrace;
};

// Lowercase hex SHA-256. A missing or unreadable file yields "" and *ok=false.
std::string sha256_hex(std::string_view bytes);
std::string sha256_file_hex(const std::filesystem::path& path, bool* ok = nullptr);

// Scores every multiplier 2..6. Missing captures produce incomplete rows, never
// absent rows, so the sheet always shows the whole requested range.
C8Report score_c8_capture(const C8Input& input);

} // namespace nr::fg::vfg
