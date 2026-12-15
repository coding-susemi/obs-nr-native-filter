// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_c8_score.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <system_error>
#include <utility>

namespace nr::fg::vfg {
namespace {

namespace fs = std::filesystem;

constexpr const char* kFgModule = "libxess_fg.dll";
constexpr const char* kXellModule = "libxell.dll";

// ---------------------------------------------------------------- primitives

std::string_view trim(std::string_view s) noexcept
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

char lower_ascii(char c) noexcept
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string lower_ascii(std::string_view s)
{
    std::string out(s);
    for (char& c : out) c = lower_ascii(c);
    return out;
}

bool starts_with(std::string_view s, std::string_view prefix) noexcept
{
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool parse_double(std::string_view s, double& out) noexcept
{
    s = trim(s);
    if (s.empty()) return false;
    const char* begin = s.data();
    const char* end = begin + s.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end && std::isfinite(out);
}

bool parse_u32(std::string_view s, uint32_t& out) noexcept
{
    s = trim(s);
    if (s.empty()) return false;
    const char* begin = s.data();
    const char* end = begin + s.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

bool read_text(const fs::path& path, std::string& out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return !file.bad();
}

std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) lines.push_back(current);
    return lines;
}

std::vector<std::string> split_csv_row(std::string_view line)
{
    std::vector<std::string> cells;
    std::string current;
    bool quoted = false;
    for (char c : line) {
        if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            cells.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    cells.push_back(current);
    return cells;
}

fs::path first_file(std::initializer_list<fs::path> candidates)
{
    std::error_code ec;
    for (const auto& candidate : candidates)
        if (!candidate.empty() && fs::is_regular_file(candidate, ec)) return candidate;
    return {};
}

// ------------------------------------------------------------------- sha-256

class Sha256 {
public:
    Sha256() : state_{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu,
                       0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u}
    {}
    void update(const uint8_t* data, std::size_t size)
    {
        total_ += size;
        while (size != 0) {
            const std::size_t take = std::min(size, block_.size() - used_);
            std::memcpy(block_.data() + used_, data, take);
            used_ += take;
            data += take;
            size -= take;
            if (used_ == block_.size()) {
                transform();
                used_ = 0;
            }
        }
    }
    std::array<uint8_t, 32> finish()
    {
        const uint64_t bits = total_ * 8;
        block_[used_++] = 0x80;
        if (used_ > 56) {
            std::memset(block_.data() + used_, 0, block_.size() - used_);
            transform();
            used_ = 0;
        }
        std::memset(block_.data() + used_, 0, 56 - used_);
        for (unsigned i = 0; i != 8; ++i)
            block_[56 + i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        transform();
        std::array<uint8_t, 32> out{};
        for (unsigned i = 0; i != 8; ++i) {
            out[4 * i] = static_cast<uint8_t>(state_[i] >> 24);
            out[4 * i + 1] = static_cast<uint8_t>(state_[i] >> 16);
            out[4 * i + 2] = static_cast<uint8_t>(state_[i] >> 8);
            out[4 * i + 3] = static_cast<uint8_t>(state_[i]);
        }
        return out;
    }

private:
    static uint32_t rotr(uint32_t value, unsigned count) noexcept
    {
        return (value >> count) | (value << (32 - count));
    }
    void transform()
    {
        static constexpr std::array<uint32_t, 64> k = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
            0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
            0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
            0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
            0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        std::array<uint32_t, 64> w{};
        for (unsigned i = 0; i != 16; ++i) {
            const uint8_t* p = block_.data() + 4 * i;
            w[i] = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
        }
        for (unsigned i = 16; i != 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (unsigned i = 0; i != 64; ++i) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = h + s1 + ch + k[i] + w[i];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        state_[0] += a, state_[1] += b, state_[2] += c, state_[3] += d;
        state_[4] += e, state_[5] += f, state_[6] += g, state_[7] += h;
    }

    std::array<uint32_t, 8> state_{};
    std::array<uint8_t, 64> block_{};
    std::size_t used_ = 0;
    uint64_t total_ = 0;
};

std::string hex(const std::array<uint8_t, 32>& bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t byte : bytes) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
    }
    return out;
}

bool is_hex64(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    return true;
}

// A 64-digit hex token anywhere in the line, lowercased.
std::string find_hex64(std::string_view line)
{
    std::string token;
    for (char c : line) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
            token.push_back(lower_ascii(c));
        } else {
            if (is_hex64(token)) return token;
            token.clear();
        }
    }
    return is_hex64(token) ? token : std::string{};
}

// ------------------------------------------------------------------- capture

struct CsvFrame {
    double displayMs = 0.0;
    int type = 0; // 0 original, 1 generated, 2 repeated
};

struct CsvData {
    bool ok = false;
    std::string reason = "capture_missing";
    std::vector<CsvFrame> frames;
    std::size_t originals = 0;
    std::size_t generated = 0;
};

int find_column(const std::vector<std::string>& header, std::initializer_list<std::string_view> names)
{
    for (std::size_t i = 0; i != header.size(); ++i) {
        const std::string name = lower_ascii(trim(header[i]));
        for (std::string_view wanted : names)
            if (name == lower_ascii(wanted)) return static_cast<int>(i);
    }
    return -1;
}

int classify_frame_type(std::string_view raw)
{
    const std::string type = lower_ascii(trim(raw));
    if (type.empty() || type == "unspecified" || type == "notset") return -1;
    if (type == "application" || type == "original") return 0;
    if (type == "repeated") return 2;
    if (type.find("xefg") != std::string::npos || type.find("xess") != std::string::npos ||
        type.find("generated") != std::string::npos || type.find("interpolated") != std::string::npos ||
        type.find("afmf") != std::string::npos || type.find("fsr") != std::string::npos)
        return 1;
    return -1;
}

bool is_unavailable(std::string_view cell)
{
    const std::string value = lower_ascii(trim(cell));
    return value.empty() || value == "na" || value == "n/a" || value == "-";
}

CsvData parse_csv(const fs::path& path, double qpcHz)
{
    CsvData data;
    std::string text;
    if (!read_text(path, text)) {
        data.reason = "capture_missing";
        return data;
    }
    const std::vector<std::string> lines = split_lines(text);
    if (lines.empty()) {
        data.reason = "csv_empty";
        return data;
    }
    const std::vector<std::string> header = split_csv_row(lines.front());
    const int timeCol = find_column(header, {"CPUStartQPC", "CPUStartQPCTime", "CPUStartTime",
        "TimeInQPC", "TimeInSeconds", "QPCTime", "Time"});
    const int untilCol = find_column(header, {"MsUntilDisplayed"});
    const int typeCol = find_column(header, {"FrameType"});
    const int displayedCol = find_column(header, {"DisplayedTime"});
    const int intervalCol = find_column(header, {"MsBetweenDisplayChange"});
    if (timeCol < 0) {
        data.reason = "time_column_missing";
        return data;
    }
    if (untilCol < 0) {
        data.reason = "display_time_missing";
        return data;
    }
    if (typeCol < 0) {
        data.reason = "frame_type_missing";
        return data;
    }
    const std::string timeName = lower_ascii(trim(header[static_cast<std::size_t>(timeCol)]));
    const bool rawQpc = timeName == "cpustartqpc" || timeName == "qpctime" || timeName == "timeinqpc";
    const bool seconds = timeName == "timeinseconds" || timeName == "time";
    if (rawQpc && !(qpcHz > 0.0)) {
        data.reason = "qpc_frequency_missing";
        return data;
    }

    bool unlabelled = false;
    bool malformed = false;
    for (std::size_t i = 1; i != lines.size(); ++i) {
        const std::string_view line = trim(lines[i]);
        if (line.empty()) continue;
        const std::vector<std::string> cells = split_csv_row(line);
        if (cells.size() < header.size()) {
            malformed = true;
            continue;
        }
        const auto cell = [&cells](int index) -> std::string_view {
            const std::size_t at = static_cast<std::size_t>(index);
            return at < cells.size() ? std::string_view(cells[at]) : std::string_view{};
        };
        double time = 0.0;
        if (!parse_double(cell(timeCol), time)) {
            malformed = true;
            continue;
        }
        bool displayed = false;
        bool rowMalformed = false;
        if (displayedCol >= 0) {
            if (!is_unavailable(cell(displayedCol))) {
                double probe = 0.0;
                displayed = parse_double(cell(displayedCol), probe);
                if (!displayed) rowMalformed = true;
            }
        } else if (intervalCol >= 0) {
            double interval = 0.0;
            displayed = parse_double(cell(intervalCol), interval) && interval > 0.0;
        } else {
            if (!is_unavailable(cell(untilCol))) {
                double probe = 0.0;
                displayed = parse_double(cell(untilCol), probe);
                if (!displayed) rowMalformed = true;
            }
        }
        if (!displayed) {
            if (rowMalformed) malformed = true;
            continue;
        }
        double until = 0.0;
        if (!parse_double(cell(untilCol), until)) {
            data.reason = "display_time_missing";
            return data;
        }
        CsvFrame frame;
        frame.displayMs = rawQpc ? time * 1000.0 / qpcHz : (seconds ? time * 1000.0 : time);
        frame.displayMs += until;
        frame.type = classify_frame_type(cell(typeCol));
        if (frame.type < 0) {
            unlabelled = true;
            continue;
        }
        if (frame.type == 0) ++data.originals;
        else if (frame.type == 1) ++data.generated;
        data.frames.push_back(frame);
    }
    if (malformed) {
        data.reason = "csv_malformed";
        return data;
    }
    if (data.frames.empty()) {
        data.reason = unlabelled ? "frame_type_unlabelled" : "csv_rows_missing";
        return data;
    }
    if (unlabelled) {
        data.reason = "frame_type_unlabelled";
        return data;
    }
    if (data.originals == 0 || data.generated == 0) {
        data.reason = "frame_type_absent";
        return data;
    }
    std::sort(data.frames.begin(), data.frames.end(),
        [](const CsvFrame& a, const CsvFrame& b) { return a.displayMs < b.displayMs; });
    data.ok = true;
    data.reason = "ok";
    return data;
}

// --------------------------------------------------------------------- trace

struct TraceData {
    bool ok = false;
    std::string reason = "trace_missing";
    double qpcHz = 0.0;
    double periodMs = 0.0;
    std::vector<double> burstsMs;
};

double median_of(std::vector<double> values)
{
    if (values.empty()) return 0.0;
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    const double upper = values[mid];
    if (values.size() % 2 != 0) return upper;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid - 1), values.end());
    return (values[mid - 1] + upper) / 2.0;
}

TraceData parse_trace(const fs::path& path)
{
    TraceData trace;
    std::string text;
    if (!read_text(path, text)) {
        trace.reason = "trace_missing";
        return trace;
    }
    struct Marker {
        double value = 0.0;
        bool raw = false;
    };
    std::vector<Marker> markers;
    for (const std::string& rawLine : split_lines(text)) {
        const std::string_view line = trim(rawLine);
        if (line.empty() || line.front() == '#') continue;
        if (starts_with(line, "qpc_hz")) {
            const std::size_t eq = line.find('=');
            if (eq != std::string_view::npos) parse_double(line.substr(eq + 1), trace.qpcHz);
        } else if (starts_with(line, "input_period_ms") || starts_with(line, "period_ms")) {
            const std::size_t eq = line.find('=');
            if (eq != std::string_view::npos) parse_double(line.substr(eq + 1), trace.periodMs);
        } else if (starts_with(line, "burst")) {
            const bool burstLine =
                line.size() == 5u || line[5] == '=' || line[5] == ' ' || line[5] == '\t';
            const bool burstMsLine = starts_with(line, "burst_ms") && line.size() > 8u &&
                (line[8] == '=' || line[8] == ' ' || line[8] == '\t');
            if (!burstLine && !burstMsLine) continue;
            std::string_view rest = burstMsLine ? line : trim(line.substr(5));
            if (burstLine && !rest.empty() && rest.front() == '=') rest = trim(rest.substr(1));
            Marker marker;
            bool parsed = false;
            bool isRaw = false;
            double number = 0.0;
            // Tokens are `key=value` (`qpc`, `burst_ms`, legacy `ms`) or a bare number (milliseconds).
            while (!rest.empty()) {
                const std::size_t space = rest.find_first_of(" \t,");
                const std::string_view token = rest.substr(0, space);
                rest = space == std::string_view::npos ? std::string_view{} : trim(rest.substr(space + 1));
                const std::size_t eq = token.find('=');
                if (eq != std::string_view::npos) {
                    const std::string key = lower_ascii(trim(token.substr(0, eq)));
                    double value = 0.0;
                    if (!parse_double(token.substr(eq + 1), value)) continue;
                    if (key == "qpc") {
                        number = value;
                        isRaw = true;
                        parsed = true;
                    } else if (key == "ms" || key == "burst_ms") {
                        number = value;
                        isRaw = false;
                        parsed = true;
                    }
                } else if (parse_double(token, number)) {
                    isRaw = false;
                    parsed = true;
                }
            }
            if (parsed) {
                marker.value = number;
                marker.raw = isRaw;
                markers.push_back(marker);
            }
        }
    }
    if (markers.size() < 4) {
        trace.reason = "bursts_missing";
        return trace;
    }
    std::vector<double> bursts;
    bursts.reserve(markers.size());
    for (const Marker& marker : markers) {
        if (marker.raw) {
            if (!(trace.qpcHz > 0.0)) {
                trace.reason = "qpc_frequency_missing";
                return trace;
            }
            bursts.push_back(marker.value * 1000.0 / trace.qpcHz);
        } else {
            bursts.push_back(marker.value);
        }
    }
    std::sort(bursts.begin(), bursts.end());
    for (std::size_t i = 1; i != bursts.size(); ++i)
        if (!(bursts[i] > bursts[i - 1])) {
            trace.reason = "trace_unordered";
            return trace;
        }
    std::vector<double> deltas;
    deltas.reserve(bursts.size() - 1);
    for (std::size_t i = 1; i != bursts.size(); ++i) deltas.push_back(bursts[i] - bursts[i - 1]);
    const double measured = median_of(deltas);
    if (!(trace.periodMs > 0.0) || !(measured > 0.0) ||
        std::fabs(measured - trace.periodMs) > 0.02 * trace.periodMs) {
        trace.reason = "input_period_unverified";
        return trace;
    }
    std::size_t inside = 0;
    for (double delta : deltas)
        if (std::fabs(delta - trace.periodMs) <= 0.05 * trace.periodMs) ++inside;
    if (inside * 100 < deltas.size() * 95) {
        trace.reason = "input_period_unverified";
        return trace;
    }
    trace.burstsMs = std::move(bursts);
    trace.ok = true;
    trace.reason = "ok";
    return trace;
}

fs::path find_trace(const fs::path& dir, uint32_t multiplier)
{
    const std::string mult = std::to_string(multiplier);
    fs::path exact = first_file({dir / (mult + "-trace.txt"), dir / (mult + "x-trace.txt"),
        dir / (mult + ".trace"), dir / ("trace-" + mult + ".txt")});
    if (!exact.empty()) return exact;
    std::error_code ec;
    std::vector<fs::path> hits;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code typeError;
        if (!it->is_regular_file(typeError)) continue;
        const std::string name = lower_ascii(it->path().filename().string());
        if (name.find("trace") == std::string::npos) continue;
        if (name.find(mult + "x-") != std::string::npos || name.find(mult + "-trace") != std::string::npos ||
            name.find("trace-" + mult) != std::string::npos)
            hits.push_back(it->path());
    }
    std::sort(hits.begin(), hits.end());
    return hits.empty() ? fs::path{} : hits.front();
}

fs::path find_log(const fs::path& dir, const fs::path& capture, uint32_t multiplier)
{
    const std::string mult = std::to_string(multiplier);
    return first_file({dir / (mult + "-presenter.log"), dir / (mult + ".log"),
        capture / (mult + "-presenter.log")});
}

// ---------------------------------------------------------------- count line

struct CountInfo {
    bool found = false;
    uint32_t requested = 0;
    uint32_t configured = 0;
    uint32_t observed = 0;
};

bool token_u32(std::string_view line, std::string_view key, uint32_t& out)
{
    const std::size_t at = line.find(key);
    if (at == std::string_view::npos) return false;
    std::string_view rest = line.substr(at + key.size());
    const std::size_t end = rest.find_first_of(" \t,\r");
    if (end != std::string_view::npos) rest = rest.substr(0, end);
    return parse_u32(rest, out);
}

CountInfo find_count(const fs::path& log, uint32_t multiplier)
{
    CountInfo info;
    std::string text;
    if (!read_text(log, text)) return info;
    CountInfo fallback;
    for (const std::string& rawLine : split_lines(text)) {
        const std::string_view line = trim(rawLine);
        const bool count = line.find("event=xefg_count") != std::string_view::npos;
        const bool observedLine = line.find("event=xefg_observed") != std::string_view::npos;
        if (!count && !observedLine) continue;
        uint32_t requested = 0, configured = 0, observed = 0;
        if (!token_u32(line, "requested=", requested)) continue;
        (void)token_u32(line, "configured=", configured);
        (void)token_u32(line, "observed=", observed);
        if (requested != multiplier) continue;
        if (count) {
            info.found = true;
            info.requested = requested;
            info.configured = configured;
            if (observed != 0) info.observed = observed;
        } else if (!fallback.found && !info.found) {
            fallback.found = true;
            fallback.requested = requested;
            fallback.configured = configured;
            if (observed != 0) fallback.observed = observed;
        }
        if (observed != 0 && info.observed == 0) info.observed = observed;
    }
    if (!info.found && fallback.found) return fallback;
    return info;
}

// --------------------------------------------------------------- hashes/rows

struct HashPair {
    bool fail = false;
    bool missing = false;
};

fs::path find_module(const fs::path& dir, const fs::path& capture, std::string_view module)
{
    const fs::path name(module);
    return first_file({dir / "dlls" / name, dir / name, capture / "dlls" / name, capture / name});
}

C8HashRow hash_row(const fs::path& dir, const fs::path& capture, std::string_view module)
{
    C8HashRow row;
    row.module = std::string(module);
    std::string recordedText;
    if (read_text(dir / "hashes.txt", recordedText)) {
        const std::string moduleLower = lower_ascii(module);
        for (const std::string& line : split_lines(recordedText)) {
            if (lower_ascii(line).find(moduleLower) == std::string::npos) continue;
            const std::string token = find_hex64(line);
            if (!token.empty()) {
                row.recorded = token;
                row.recordedPresent = true;
                break;
            }
        }
    }
    if (!row.recordedPresent) {
        std::string sidecar;
        const fs::path file = dir / (std::string(module) + ".sha256");
        if (read_text(file, sidecar)) {
            const std::string token = find_hex64(sidecar);
            if (!token.empty()) {
                row.recorded = token;
                row.recordedPresent = true;
            }
        }
    }
    bool ok = false;
    const fs::path observed = find_module(dir, capture, module);
    row.observed = sha256_file_hex(observed, &ok);
    row.observedPresent = ok;
    row.match = row.recordedPresent && row.observedPresent && row.recorded == row.observed;
    return row;
}

std::string join_reasons(const std::vector<std::string>& reasons)
{
    std::string out;
    for (const std::string& reason : reasons) {
        if (!out.empty()) out.push_back(',');
        out += reason;
    }
    return out;
}

void append_unique(std::vector<std::string>& target, const std::string& value)
{
    if (std::find(target.begin(), target.end(), value) == target.end()) target.push_back(value);
}

C8Row score_row(uint32_t multiplier, const C8Input& input, const fs::path& dir,
    bool hashFail, bool hashMissing)
{
    C8Row row;
    row.multiplier = multiplier;
    const std::string mult = std::to_string(multiplier);
    const fs::path capture = input.capture;
    std::vector<std::string> missing;
    std::vector<std::string> fails;

    const fs::path csv = first_file({dir / (mult + ".csv"), dir / (mult + "x.csv")});
    row.csvPath = csv.string();
    fs::path trace = input.savedTrace;
    if (trace.empty()) trace = find_trace(dir, multiplier);
    row.tracePath = trace.string();
    fs::path log = find_log(dir, capture, multiplier);
    if (log.empty()) log = input.log;
    row.logPath = log.string();

    TraceData traceData;
    if (trace.empty()) {
        append_unique(missing, "trace_missing");
    } else {
        traceData = parse_trace(trace);
        if (traceData.ok) row.inputPeriodMs = traceData.periodMs;
        else append_unique(missing, traceData.reason);
    }

    CountInfo count;
    if (log.empty()) {
        append_unique(missing, "count_line_missing");
    } else {
        count = find_count(log, multiplier);
        if (!count.found) {
            append_unique(missing, "count_line_missing");
        } else {
            row.countLine = true;
            row.requested = count.requested;
            row.configured = count.configured;
            row.observed = count.observed;
            if (count.requested != multiplier) append_unique(missing, "requested_mismatch");
            else if (count.configured != count.requested) append_unique(missing, "configured_mismatch");
            else row.configuredMatch = true;
        }
    }

    CsvData csvData;
    if (csv.empty()) {
        append_unique(missing, "capture_missing");
    } else {
        csvData = parse_csv(csv, traceData.qpcHz);
        if (!csvData.ok) {
            append_unique(missing, csvData.reason);
        } else {
            row.frameTypeEvidence = true;
            row.displayed = csvData.frames.size();
            row.originals = csvData.originals;
            row.generated = csvData.generated;
        }
    }

    if (csvData.ok && traceData.ok && row.configuredMatch) {
        const std::vector<double>& bursts = traceData.burstsMs;
        row.bursts = bursts.size();
        row.targetMs = traceData.periodMs / static_cast<double>(count.configured);
        for (std::size_t i = 0; i != bursts.size(); ++i) {
            const double low = bursts[i];
            const double high = i + 1 < bursts.size() ? bursts[i + 1] : bursts[i] + traceData.periodMs;
            std::size_t present = 0;
            for (const CsvFrame& frame : csvData.frames)
                if (frame.displayMs >= low && frame.displayMs < high) ++present;
            if (present == count.configured) ++row.burstsOk;
        }
        if (row.burstsOk * 100 < row.bursts * 99) fails.push_back("count_bursts");

        if (count.configured >= 2) {
            // Timing is recorded for every row (2x keeps it as the baseline); the
            // spacing gates themselves apply to 3x-6x only.
            const double target = row.targetMs;
            const double windowLow = bursts.front();
            const double windowHigh = bursts.back() + traceData.periodMs;
            std::vector<double> shown;
            for (const CsvFrame& frame : csvData.frames)
                if (frame.displayMs >= windowLow && frame.displayMs < windowHigh)
                    shown.push_back(frame.displayMs);
            if (shown.size() < 2) {
                if (count.configured > 2) append_unique(missing, "spacing_missing");
            } else {
                std::vector<double> spread;
                spread.reserve(shown.size() - 1);
                for (std::size_t i = 1; i != shown.size(); ++i) spread.push_back(shown[i] - shown[i - 1]);
                row.medianMs = median_of(spread);
                row.minMs = *std::min_element(spread.begin(), spread.end());
                row.maxMs = *std::max_element(spread.begin(), spread.end());
                std::size_t inside = 0;
                for (double interval : spread)
                    if (std::fabs(interval - target) <= 0.15 * target) ++inside;
                row.insidePct = 100.0 * static_cast<double>(inside) / static_cast<double>(spread.size());
                if (count.configured > 2) {
                    if (std::fabs(row.medianMs - target) > 0.15 * target) fails.push_back("spacing_median");
                    if (row.maxMs > 2.0 * target) fails.push_back("spacing_max");
                    if (row.minMs < 0.5 * target) fails.push_back("spacing_min");
                    if (row.insidePct < 95.0) fails.push_back("spacing_inside");
                }
            }
        }
    }

    if (hashFail) {
        row.verdict = C8Verdict::fail;
        row.reason = fails.empty() ? "hash_changed" : "hash_changed," + join_reasons(fails);
    } else if (!fails.empty()) {
        row.verdict = C8Verdict::fail;
        row.reason = join_reasons(fails);
    } else if (hashMissing) {
        row.verdict = C8Verdict::incomplete;
        append_unique(missing, "hash_missing");
        row.reason = join_reasons(missing);
    } else if (!missing.empty()) {
        row.verdict = C8Verdict::incomplete;
        row.reason = join_reasons(missing);
    } else {
        row.verdict = C8Verdict::pass;
        row.reason = "ok";
    }
    return row;
}

std::string number(double value, int precision = 3)
{
    if (value < 0.0) return "-";
    std::ostringstream out;
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

const char* hash_status(const C8HashRow& row)
{
    if (row.match) return "match";
    if (row.recordedPresent && row.observedPresent) return "changed";
    if (!row.recordedPresent && !row.observedPresent) return "missing";
    return row.recordedPresent ? "module_missing" : "unrecorded";
}

std::string render_summary(const C8Input& input, const C8Report& report, const fs::path& dir)
{
    std::ostringstream out;
    out << "# XeFG C8 evidence sheet\n\n";
    out << "Scored capture: " << dir.string() << "\n\n";
    out << "Presenter log: " << input.log.string() << "\n\n";
    out << "A row passes only when configured equals requested, PresentMon FrameType separates "
           "originals from generated frames, and at least 99% of input bursts display the "
           "configured total. Every row above 2x also gates display spacing: median interval "
           "within 15% of input_period/configured, maximum at most 2x the target, no interval "
           "below 0.5x, and at least 95% of intervals within +/-15%. A stock 2x row is scored on "
           "count only. A changed provider hash fails the row; missing input reads incomplete.\n\n";
    out << "| mult | verdict | reason | requested | configured | observed | bursts | bursts_ok | "
           "displayed | target_ms | median_ms | min_ms | max_ms | inside_pct | input_period_ms | "
           "trace |\n";
    out << "|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|\n";
    std::size_t passes = 0, failures = 0, incomplete = 0;
    for (const C8Row& row : report.rows) {
        if (row.verdict == C8Verdict::pass) ++passes;
        else if (row.verdict == C8Verdict::fail) ++failures;
        else ++incomplete;
        out << "| " << row.multiplier << " | " << c8_verdict_name(row.verdict) << " | " << row.reason
            << " | " << row.requested << " | " << row.configured << " | " << row.observed << " | "
            << row.bursts << " | " << row.burstsOk << " | " << row.displayed << " | "
            << number(row.targetMs) << " | " << number(row.medianMs) << " | " << number(row.minMs)
            << " | " << number(row.maxMs) << " | " << number(row.insidePct, 1) << " | "
            << number(row.inputPeriodMs) << " | "
            << (row.tracePath.empty() ? "-" : fs::path(row.tracePath).filename().string()) << " |\n";
    }
    out << "\n## DLL hashes\n\n";
    out << "| module | recorded | observed | status |\n|---|---|---|---|\n";
    for (const C8HashRow& row : report.hashes)
        out << "| " << row.module << " | " << (row.recordedPresent ? row.recorded : "missing")
            << " | " << (row.observedPresent ? row.observed : "missing") << " | "
            << hash_status(row) << " |\n";
    out << "\nResult: " << passes << "/" << report.rows.size() << " pass, " << failures
        << " fail, " << incomplete << " incomplete\n";
    return out.str();
}

} // namespace

const char* c8_verdict_name(C8Verdict verdict) noexcept
{
    switch (verdict) {
    case C8Verdict::pass: return "pass";
    case C8Verdict::fail: return "fail";
    case C8Verdict::incomplete: return "incomplete";
    }
    return "incomplete";
}

std::string sha256_hex(std::string_view bytes)
{
    Sha256 hash;
    hash.update(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    return hex(hash.finish());
}

std::string sha256_file_hex(const fs::path& path, bool* ok)
{
    if (ok) *ok = false;
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    Sha256 hash;
    std::array<char, 64 * 1024> buffer{};
    while (file) {
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = file.gcount();
        if (got > 0)
            hash.update(reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<std::size_t>(got));
    }
    if (file.bad()) return {};
    if (ok) *ok = true;
    return hex(hash.finish());
}

bool C8Report::allPass() const noexcept
{
    if (rows.empty() || rows.size() != 5) return false;
    for (const C8Row& row : rows)
        if (row.verdict != C8Verdict::pass) return false;
    for (const C8HashRow& row : hashes)
        if (!row.match) return false;
    return true;
}

C8Report score_c8_capture(const C8Input& input)
{
    C8Report report;
    std::error_code ec;
    const fs::path c8 = fs::is_directory(input.capture / "c8", ec) ? input.capture / "c8"
                                                                   : input.capture;
    report.hashes.push_back(hash_row(c8, input.capture, kFgModule));
    report.hashes.push_back(hash_row(c8, input.capture, kXellModule));
    bool hashFail = false, hashMissing = false;
    for (const C8HashRow& row : report.hashes) {
        if (row.recordedPresent && row.observedPresent && !row.match) hashFail = true;
        if (!(row.recordedPresent && row.observedPresent)) hashMissing = true;
    }
    for (uint32_t multiplier = 2; multiplier <= 6; ++multiplier)
        report.rows.push_back(score_row(multiplier, input, c8, hashFail, hashMissing));
    report.summary = render_summary(input, report, c8);
    return report;
}

} // namespace nr::fg::vfg

#ifdef XEFG_C8_SCORE_CLI
#include <cstdio>

namespace {
void usage()
{
    std::fprintf(stderr,
        "usage: xefg_c8_score --capture <attemptDir> --log <presenter.log> --out <c8/summary.md>\n");
}
} // namespace

int main(int argc, char** argv)
{
    std::filesystem::path capture, log, out;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--capture" && i + 1 < argc) capture = argv[++i];
        else if (arg == "--log" && i + 1 < argc) log = argv[++i];
        else if (arg == "--out" && i + 1 < argc) out = argv[++i];
        else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "c8: unknown_argument=%s\n", std::string(arg).c_str());
            usage();
            return 2;
        }
    }
    std::error_code ec;
    if (capture.empty() || !std::filesystem::is_directory(capture, ec)) {
        std::fprintf(stderr, "c8: missing_input capture=%s\n", capture.string().c_str());
        return 2;
    }
    if (log.empty() || !std::filesystem::is_regular_file(log, ec)) {
        std::fprintf(stderr, "c8: missing_input log=%s\n", log.string().c_str());
        return 2;
    }
    if (out.empty()) {
        std::fprintf(stderr, "c8: missing_input out=\n");
        return 2;
    }
    nr::fg::vfg::C8Input input;
    input.capture = capture;
    input.log = log;
    const nr::fg::vfg::C8Report report = nr::fg::vfg::score_c8_capture(input);
    if (!out.parent_path().empty()) std::filesystem::create_directories(out.parent_path(), ec);
    std::ofstream file(out, std::ios::binary);
    if (!file) {
        std::fprintf(stderr, "c8: write_failed out=%s\n", out.string().c_str());
        return 2;
    }
    file << report.summary;
    file.close();
    if (!file) {
        std::fprintf(stderr, "c8: write_failed out=%s\n", out.string().c_str());
        return 2;
    }
    std::size_t passes = 0;
    for (const auto& row : report.rows) {
        if (row.verdict == nr::fg::vfg::C8Verdict::pass) ++passes;
        std::printf("row=%ux verdict=%s reason=%s requested=%u configured=%u bursts=%zu/%zu "
                    "displayed=%zu\n",
            row.multiplier, nr::fg::vfg::c8_verdict_name(row.verdict), row.reason.c_str(),
            row.requested, row.configured, row.burstsOk, row.bursts, row.displayed);
    }
    std::printf("c8: %zu/%zu\n", passes, report.rows.size());
    return report.allPass() ? 0 : 1;
}
#endif
