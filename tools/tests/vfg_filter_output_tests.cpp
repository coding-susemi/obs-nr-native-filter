// SPDX-License-Identifier: GPL-3.0-only
#include <obs-module.h>
#include <graphics/vec4.h>
#include <util/text-lookup.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
constexpr uint32_t width = 320, height = 180;
std::atomic_uint32_t fixtureWidth{width};
std::atomic fixtureSpace{GS_CS_SRGB};
std::atomic_bool fixtureBlue{};
std::atomic_bool fixtureAnimate{};
std::atomic_bool fixturePacing1750{};
std::atomic_uint32_t fixtureFrameSeq{};
constexpr char filterId[] = "susemi_fg_tap";
using Pixels = std::array<uint8_t, 4>;
constexpr Pixels red{255, 0, 0, 255}, blue{0, 0, 255, 255}, transparent{};

void expect(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

struct TapLogCapture {
    log_handler_t prior{};
    void* param{};
    mutable std::mutex guard;
    std::condition_variable changed;
    std::vector<std::string> lines;
    TapLogCapture()
    {
        base_get_log_handler(&prior, &param);
        base_set_log_handler([](int level, const char* format, va_list args, void* opaque) {
            auto& capture = *static_cast<TapLogCapture*>(opaque);
            va_list copy;
            va_copy(copy, args);
            char text[1024]{};
            const int written = vsnprintf(text, sizeof(text), format, copy);
            va_end(copy);
            if (written > 0) {
                {
                    std::lock_guard lock(capture.guard);
                    capture.lines.emplace_back(text, std::min<size_t>(static_cast<size_t>(written), sizeof(text) - 1));
                }
                capture.changed.notify_all();
            }
            capture.prior(level, format, args, capture.param);
        }, this);
    }
    ~TapLogCapture() { base_set_log_handler(prior, param); }
    TapLogCapture(const TapLogCapture&) = delete;
    TapLogCapture& operator=(const TapLogCapture&) = delete;
    std::string last(const char* prefix) const
    {
        std::lock_guard lock(guard);
        return last_locked(prefix);
    }
    std::string wait_last(const char* prefix, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(guard);
        changed.wait_for(lock, timeout, [&] { return !last_locked(prefix).empty(); });
        return last_locked(prefix);
    }
    std::vector<std::string> snapshot() const
    {
        std::lock_guard lock(guard);
        return lines;
    }
    void clear()
    {
        std::lock_guard lock(guard);
        lines.clear();
    }
private:
    std::string last_locked(const char* prefix) const
    {
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
            if (it->starts_with(prefix)) return *it;
        return {};
    }
};

auto settings() { return std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(obs_data_create(), obs_data_release); }
auto properties(obs_source_t* source)
{
    return std::unique_ptr<obs_properties_t, decltype(&obs_properties_destroy)>(
        obs_source_properties(source), obs_properties_destroy);
}
auto source(const char* id, obs_data_t* data = nullptr)
{
    auto result = std::unique_ptr<obs_source_t, decltype(&obs_source_release)>(
        obs_source_create_private(id, id, data), obs_source_release);
    expect(result && obs_obj_get_data(result.get()), "source creation");
    return result;
}

struct ScopedVendorEnv {
    std::wstring prior;
    bool had{};
    explicit ScopedVendorEnv(const wchar_t* value)
    {
        wchar_t buf[64]{};
        const auto n = GetEnvironmentVariableW(L"OBS_NR_VFG_TEST_VENDOR_ID", buf, ARRAYSIZE(buf));
        if (n && n < ARRAYSIZE(buf)) {
            had = true;
            prior.assign(buf, n);
        }
        SetEnvironmentVariableW(L"OBS_NR_VFG_TEST_VENDOR_ID", value);
    }
    ~ScopedVendorEnv()
    {
        SetEnvironmentVariableW(L"OBS_NR_VFG_TEST_VENDOR_ID", had ? prior.c_str() : nullptr);
    }
};

void quality_contract()
{
    const auto list_values = [](obs_property_t* property) {
        std::vector<long long> out;
        for (size_t i = 0; i < obs_property_list_item_count(property); ++i)
            out.push_back(obs_property_list_item_int(property, i));
        return out;
    };
    const auto check = [](long long legacy, long long expected, bool newer = false) {
        auto values = settings();
        obs_data_set_int(values.get(), "vfg_quality", legacy);
        if (newer) obs_data_set_int(values.get(), "vfg_quality_mode", expected);
        auto filter = source(filterId, values.get());
        obs_source_load(filter.get());
        const auto saved = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(filter.get()), obs_data_release);
        expect(!obs_data_has_user_value(saved.get(), "vfg_quality") &&
            obs_data_get_int(saved.get(), "vfg_quality_mode") == expected, "legacy label meaning must survive reload");
    };
    // NVIDIA path: 2x offers 3 single-model modes (0..2); 3x+ offers all 6 modes (0..5).
    {
        const ScopedVendorEnv nvidia(L"0x10DE");
        auto filter = source(filterId);
        const auto defaults = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(filter.get()), obs_data_release);
        expect(obs_data_get_int(defaults.get(), "vfg_quality_mode") == 1, "Balanced is the default");
        const auto props = properties(filter.get());
        auto* mode = obs_properties_get(props.get(), "vfg_quality_mode");
        expect(mode && list_values(mode) == std::vector<long long>{0, 1, 2}, "2x offers three quality options");
        auto values3x = settings();
        obs_data_set_int(values3x.get(), "vfg_multiplier", 3);
        auto filter3x = source(filterId, values3x.get());
        const auto props3x = properties(filter3x.get());
        auto* mode3x = obs_properties_get(props3x.get(), "vfg_quality_mode");
        expect(mode3x && list_values(mode3x) == std::vector<long long>{0, 1, 2, 3, 4, 5},
            "3x+ offers all six quality options including mixed tiers");
        check(0, 2);
        check(1, 1);
        check(2, 0);
        check(-1, 1);
        check(0, 0, true);
    }
    // AMD path (0x1002): 2x offers {1,2}, 3x+ offers {1,2,3}, Quality=3 allowed,
    // 0.3.8 Quality=Low (0) and 4/5 normalized to Medium (1), vfg_perf_optimized locked ON.
    {
        const ScopedVendorEnv amd(L"0x1002");
        auto filter2x = source(filterId);
        const auto props2x = properties(filter2x.get());
        auto* mode2x = obs_properties_get(props2x.get(), "vfg_quality_mode");
        auto* perf2x = obs_properties_get(props2x.get(), "vfg_perf_optimized");
        expect(mode2x && list_values(mode2x) == std::vector<long long>{1, 2}, "AMD 2x offers Medium/High only");
        expect(perf2x && !obs_property_enabled(perf2x), "AMD locks vfg_perf_optimized ON");

        auto values3x = settings();
        obs_data_set_int(values3x.get(), "vfg_multiplier", 3);
        obs_data_set_int(values3x.get(), "vfg_quality_mode", 3);
        obs_data_set_bool(values3x.get(), "vfg_perf_optimized", false);
        auto filter3x = source(filterId, values3x.get());
        obs_source_load(filter3x.get());
        const auto saved3x = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(filter3x.get()), obs_data_release);
        expect(obs_data_get_int(saved3x.get(), "vfg_quality_mode") == 3 &&
            obs_data_get_bool(saved3x.get(), "vfg_perf_optimized"),
            "AMD 3x allows Quality=3 (MixedHighMed) and forces vfg_perf_optimized=true");
        const auto props3x = properties(filter3x.get());
        auto* mode3x = obs_properties_get(props3x.get(), "vfg_quality_mode");
        expect(mode3x && list_values(mode3x) == std::vector<long long>{1, 2, 3},
            "AMD 3x+ exposes Quality 1/2/3 only");

        for (const long long blocked : {0LL, 4LL, 5LL}) {
            auto bad = settings();
            obs_data_set_int(bad.get(), "vfg_multiplier", 3);
            obs_data_set_int(bad.get(), "vfg_quality_mode", blocked);
            auto f = source(filterId, bad.get());
            obs_source_load(f.get());
            const auto saved = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
                obs_source_get_settings(f.get()), obs_data_release);
            expect(obs_data_get_int(saved.get(), "vfg_quality_mode") == 1,
                "AMD migrates 0.3.8 Low(0) and 4/5 to Medium(1)");
        }
    }
}

void render_fixture(void*, gs_effect_t*)
{
    auto* effect = obs_get_base_effect(OBS_EFFECT_SOLID);
    const vec4 color = fixtureSpace != GS_CS_SRGB ? vec4{1.f, 1.f, 1.f, 1.f} :
        fixtureBlue.load() ? vec4{0.f, 0.f, 1.f, 1.f} : vec4{1.f, 0.f, 0.f, 1.f};
    gs_effect_set_vec4(gs_effect_get_param_by_name(effect, "color"), &color);
    while (gs_effect_loop(effect, "Solid"))
        gs_draw_sprite(nullptr, 0, fixtureWidth.load(), height);
    if (fixtureAnimate.load()) {
        const auto seq = fixtureFrameSeq.fetch_add(1);
        const auto unique = fixturePacing1750.load() ? (seq / 4 * 2 + (seq % 4 != 0)) : seq;
        const vec4 bar{1.f, 1.f, 1.f, 1.f};
        gs_effect_set_vec4(gs_effect_get_param_by_name(effect, "color"), &bar);
        gs_matrix_push();
        gs_matrix_translate3f(static_cast<float>((unique * 16) % 240), 40.f, 0.f);
        while (gs_effect_loop(effect, "Solid"))
            gs_draw_sprite(nullptr, 0, 32, 64);
        gs_matrix_pop();
    }
}

Pixels probe(obs_source_t* src, const Pixels& background, bool sourceOver)
{
    obs_enter_graphics();
    struct Leave { ~Leave() { obs_leave_graphics(); } } leave;
    const auto tex = std::unique_ptr<gs_texrender_t, decltype(&gs_texrender_destroy)>(
        gs_texrender_create(GS_RGBA, GS_ZS_NONE), gs_texrender_destroy);
    const auto stage = std::unique_ptr<gs_stagesurf_t, decltype(&gs_stagesurface_destroy)>(
        gs_stagesurface_create(width, height, GS_RGBA), gs_stagesurface_destroy);
    expect(tex && stage && gs_texrender_begin(tex.get(), width, height), "readback target");
    gs_blend_state_push();
    gs_enable_blending(true);
    gs_blend_function(GS_BLEND_ONE, sourceOver ? GS_BLEND_INVSRCALPHA : GS_BLEND_ZERO);
    gs_ortho(0, static_cast<float>(width), 0, static_cast<float>(height), -100, 100);
    const vec4 color{background[0] / 255.f, background[1] / 255.f, background[2] / 255.f, background[3] / 255.f};
    gs_clear(GS_CLEAR_COLOR, &color, 0, 0);
    obs_source_video_render(src);
    gs_blend_state_pop();
    gs_texrender_end(tex.get());
    gs_stage_texture(stage.get(), gs_texrender_get_texture(tex.get()));
    uint8_t* bytes{};
    uint32_t stride{};
    expect(gs_stagesurface_map(stage.get(), &bytes, &stride), "readback map");
    const auto* p = bytes + stride * (height / 2) + (width / 2) * 4;
    const Pixels out{p[0], p[1], p[2], p[3]};
    gs_stagesurface_unmap(stage.get());
    return out;
}

// Removing the owner closes its kill-on-close job. Observe the actual child
// exit first so libobs never tears down imported textures mid-presentation.
void stop_preview(const std::filesystem::path& log, obs_properties_t* props, obs_source_t* filter)
{
    std::ifstream stream(log);
    DWORD pid{};
    for (std::string line; std::getline(stream, line);) {
        if (!line.starts_with("event=offer ")) continue;
        const auto pos = line.find(" pid=");
        if (pos != std::string::npos) pid = std::stoul(line.substr(pos + 5));
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), CloseHandle);
    expect(process != nullptr, "open active preview");
    expect(obs_property_button_clicked(obs_properties_get(props, "vfg_stop"), filter), "stop preview");
    expect(WaitForSingleObject(process.get(), 3000) == WAIT_OBJECT_0, "preview stop timeout");
    DWORD status{};
    expect(GetExitCodeProcess(process.get(), &status) && status == 0, "preview exit");
}

void canvas_contract(const std::filesystem::path& log)
{
    TapLogCapture shared;
    auto input = source("vfg_test_color");
    auto data = settings();
    obs_data_set_bool(data.get(), "vfg_hide_source_canvas", true);
    auto filter = source(filterId, data.get());
    obs_source_filter_add(input.get(), filter.get());
    obs_set_output_source(0, input.get());
    struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
    const auto props = properties(filter.get());
    expect(probe(input.get(), blue, false) == red, "before preview source is visible");
    expect(obs_property_button_clicked(obs_properties_get(props.get(), "vfg_off"), filter.get()), "start original preview");
    expect(probe(input.get(), red, false) == transparent, "hidden draw must overwrite source-only RGBA");
    expect(probe(input.get(), blue, true) == blue, "hidden draw must preserve lower scene layers");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool publishing = false;
    while (!publishing && std::chrono::steady_clock::now() < deadline) {
        Sleep(25);
        std::ifstream stream(log);
        for (std::string line; std::getline(stream, line);) {
            if (line.starts_with("event=present_original ")) { publishing = true; break; }
        }
    }
    expect(publishing, "preview must receive originals while the canvas is hidden");
    const auto fallback = shared.wait_last("[vfg-shared]", std::chrono::seconds(3));
    expect(fallback.find("owner=consumer_fallback") != std::string::npos,
        "a chain without an upstream NR filter grants the presenter local analysis");
    const auto activeProps = properties(filter.get());
    auto* active = obs_properties_get(activeProps.get(), "vfg_active_status");
    expect(active && std::string_view(obs_property_description(active)).find("next open") != std::string_view::npos,
        "active preview is distinguished from selected next-open readiness");
    auto nextOpen = settings();
    obs_data_set_int(nextOpen.get(), "vfg_backend", 3);
    auto* nextBackend = obs_properties_get(activeProps.get(), "vfg_backend");
    auto* nextStatus = obs_properties_get(activeProps.get(), "vfg_status");
    expect(obs_property_modified(nextBackend, nextOpen.get()) &&
        std::string_view(obs_property_description(nextStatus)).find("XeSS 3.0.2 runtime") != std::string_view::npos,
        "editing next-open backend while active updates readiness");
    stop_preview(log, props.get(), filter.get());
    expect(probe(input.get(), blue, true) == red, "stopping preview restores source");
    obs_queue_task(OBS_TASK_GRAPHICS, [](void*) {}, nullptr, true);
    obs_source_filter_remove(input.get(), filter.get());
}

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct ChangeNotification {
    HANDLE value{};
    ~ChangeNotification() { if (value) FindCloseChangeNotification(value); }
};

std::string text_of(const fs::path& path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// Waits for the next filesystem modification instead of polling the log.
template <class Predicate>
void await_file_change(const fs::path& path, Predicate ready, const char* description, int timeoutMs = 6000)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (ready()) return;
        ChangeNotification watch;
        watch.value = FindFirstChangeNotificationW(path.parent_path().c_str(), FALSE,
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
        if (watch.value == INVALID_HANDLE_VALUE) {
            watch.value = nullptr;
            expect(false, description);
            return;
        }
        if (ready()) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) {
            expect(false, description);
            return;
        }
        WaitForSingleObject(watch.value, static_cast<DWORD>(remaining));
    }
}

void hdr_transitions(const fs::path& log)
{
    TapLogCapture capture;
    auto input = source("vfg_test_color");
    auto filter = source(filterId);
    obs_source_filter_add(input.get(), filter.get());
    const auto props = properties(filter.get());
    const auto white = obs_get_video_sdr_white_level(), peak = obs_get_video_hdr_nominal_peak_level();
    obs_set_video_levels(160.f, peak);
    expect(obs_get_video_sdr_white_level() == 160.f, "160 nit OBS white");
    obs_set_output_source(0, input.get());
    struct Clear { ~Clear() { obs_set_output_source(0, nullptr); } } clear;
    expect(obs_property_button_clicked(obs_properties_get(props.get(), "vfg_off"), filter.get()), "HDR preview");
    unsigned count{};
    const auto transition = [&](gs_color_space space, std::string_view expected) {
        ++count;
        obs_enter_graphics();
        fixtureSpace = space;
        obs_leave_graphics();
        await_file_change(log, [&] {
            const auto text = text_of(log);
            return text.find("FAIL") != std::string::npos || std::count(text.begin(), text.end(), '\n') == count;
        }, "HDR first frame timeout");
        const auto text = text_of(log);
        std::printf("first frame %u: %s", count, text.c_str());
        expect(text.ends_with(expected), "wrong IPC format, space or first pixel");
    };
    transition(GS_CS_SRGB, "fmt=28 cs=0 pixel=ff0000ff\r\n");
    transition(GS_CS_709_EXTENDED, "fmt=24 cs=12 pixel=e398e639\r\n");
    transition(GS_CS_709_SCRGB, "fmt=10 cs=1 pixel=3c003c00:3c003c00\r\n");
    transition(GS_CS_SRGB_16F, "fmt=10 cs=1 pixel=40004000:3c004000\r\n");
    stop_preview(log, props.get(), filter.get());
    expect(capture.last("[vfg] transport publish failed").empty(), "IPC publish failure");
    obs_source_filter_remove(input.get(), filter.get());
    fixtureSpace = GS_CS_SRGB;
    obs_set_video_levels(white, peak);
    std::puts("HDR same-size transitions 160 nit white: InvalidFrame=0");
}

void properties_contract(const fs::path& data, const fs::path& scratch, const fs::path& previewLog)
{
    quality_contract();
    const auto locale_lookup = [&](const char* locale) {
        const auto pathUtf8 = (data / "locale" / locale).u8string();
        return std::unique_ptr<lookup_t, decltype(&text_lookup_destroy)>(
            text_lookup_create(reinterpret_cast<const char*>(pathUtf8.c_str())), text_lookup_destroy);
    };
    const auto en = locale_lookup("en-US.ini");
    const auto ko = locale_lookup("ko-KR.ini");
    expect(en && ko, "locale tables");
    const auto text = [&](const char* key) {
        const char* value{};
        expect(text_lookup_getstr(en.get(), key, &value) && value && *value, key);
        return std::string(value);
    };
    for (const bool legacy : {false, true}) {
        auto values = settings();
        if (legacy) obs_data_set_int(values.get(), "vfg_quality_mode", 1);
        auto filter = source(filterId, values.get());
        obs_source_load(filter.get());
        const auto saved = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(filter.get()), obs_data_release);
        for (const auto& [key, expected] : std::initializer_list<std::pair<const char*, int>>{
                 {"vfg_quick_preset", 0}, {"vfg_multiplier", 2}, {"vfg_quality_mode", 1}, {"vfg_fps_overlay", 1},
                 {"vfg_dedup_mode", 1}, {"vfg_backend", 0}, {"vfg_adaptive_target_fps", 0},
                 {"vfg_flow_resolution", 540}, {"vfg_backoff_max_sec", 60},
                 {"cas_strength", 35}, {"scaling_backend", 0}, {"dlss_model", 1}, {"split_compare_position", 50}})
            expect(obs_data_get_int(saved.get(), key) == expected, key);
        for (const auto* key : {"vfg_low_latency", "vfg_gpu_priority", "vfg_live_anchor", "vfg_shared_nvof",
                 "vfg_pacing_repair", "vfg_perf_optimized"})
            expect(obs_data_get_bool(saved.get(), key), key);
        for (const auto* key : {"vfg_show_advanced", "upscale_show_advanced", "vfg_hide_from_capture",
                 "vfg_hide_source_canvas", "vfg_upscale", "vfg_upscale_compare",
                 "split_compare_enabled", "vfg_hud_lock", "vfg_fg_smooth", "vfg_subtitle_hold",
                 "vfg_dynamic_hud", "vfg_anti_flicker", "vfg_border_guard",
                 "vfg_gpu_shot_change", "vfg_adaptive_fg", "vfg_xefg_mfg_unlock",
                 "vfg_xefg_pacing"})
            expect(!obs_data_get_bool(saved.get(), key), key);
        for (const auto* key : {"vfg_monitor", "dlss_runtime_path"})
            expect(std::string_view(obs_data_get_string(saved.get(), key)).empty(), key);
    }

    // A scene saved by a retired backend must keep loading instead of being
    // rejected: the boundary rewrites 1/2/4/unknown to NativeVfg, while the
    // explicit XeFG value 3 keeps reading as XeFG.
    for (const long long retired : {1, 2, 4, 99}) {
        auto saved = settings();
        obs_data_set_int(saved.get(), "vfg_backend", retired);
        auto migrated = source(filterId, saved.get());
        obs_source_load(migrated.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> stored(
            obs_source_get_settings(migrated.get()), obs_data_release);
        expect(obs_data_get_int(stored.get(), "vfg_backend") == 0,
            "retired backend normalizes to NativeVfg at the settings boundary");
        const auto migratedProps = properties(migrated.get());
        expect(std::string_view(obs_property_description(obs_properties_get(migratedProps.get(), "vfg_status")))
                   .find("NVIDIA VFG") != std::string_view::npos,
            "a retired backend still reaches the NativeVfg sheet");
    }
    {
        auto saved = settings();
        obs_data_set_int(saved.get(), "vfg_backend", 3);
        auto xefg = source(filterId, saved.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> stored(
            obs_source_get_settings(xefg.get()), obs_data_release);
        const auto xefgProps = properties(xefg.get());
        expect(obs_data_get_int(stored.get(), "vfg_backend") == 3 &&
            !obs_property_visible(obs_properties_get(xefgProps.get(), "vfg_quality_mode")),
            "XeFg keeps its persisted value 3 and its XeFG sheet");
    }

    auto values = settings();
    auto filter = source(filterId, values.get());
    const auto props = properties(filter.get());
    const auto get = [&](const char* key) {
        auto* property = obs_properties_get(props.get(), key);
        expect(property != nullptr, key);
        return property;
    };
    {
        auto* coreGroup = get("vfg_grp_core");
        expect(std::string_view(obs_property_description(coreGroup)) == text("VFG.Group.Core"),
            "core group header is locale-driven");
        expect(obs_property_next(&coreGroup) && coreGroup == get("vfg_grp_ab"), "A/B group follows core");
        auto* upscaleGroup = get("vfg_upscale");
        expect(obs_property_next(&upscaleGroup) && upscaleGroup == get("vfg_grp_control"),
            "preview control group sits at bottom after upscale");
        expect(!obs_property_next(&upscaleGroup), "preview control group is the final top-level group");
    }
    auto* backend = get("vfg_backend");
    auto* target = get("vfg_adaptive_target_fps");
    auto* status = get("vfg_status");
    const auto status_has = [](obs_property_t* property, std::string_view expected) {
        const std::string_view observed = obs_property_description(property);
        std::printf("status expected=%.*s actual=%s\n", static_cast<int>(expected.size()), expected.data(), observed.data());
        expect(observed.find(expected) != std::string_view::npos, "selected backend readiness");
    };
    status_has(status, "NVIDIA VFG");
    const auto list = [](obs_property_t* property, std::initializer_list<int> choices) {
        expect(obs_property_get_type(property) == OBS_PROPERTY_LIST &&
            obs_property_list_format(property) == OBS_COMBO_FORMAT_INT &&
            obs_property_list_item_count(property) == choices.size(), obs_property_name(property));
        size_t index = 0;
        for (const auto choice : choices)
            expect(obs_property_list_item_int(property, index++) == choice, obs_property_name(property));
    };
    list(backend, {0, 3, 5, 6});
    {
        auto dlssgSaved = settings();
        obs_data_set_int(dlssgSaved.get(), "vfg_backend", 6);
        auto dlssgSrc = source(filterId, dlssgSaved.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> stored(
            obs_source_get_settings(dlssgSrc.get()), obs_data_release);
        const auto dlssgProps = properties(dlssgSrc.get());
        expect(obs_data_get_int(stored.get(), "vfg_backend") == 6 &&
            obs_property_visible(obs_properties_get(dlssgProps.get(), "vfg_dlssg_dll_path")) &&
            !obs_property_visible(obs_properties_get(dlssgProps.get(), "vfg_quality_mode")),
            "DlssG keeps value 6, reveals BYO DLL path, hides NativeVfg quality");
    }
    list(target, {0, 60, 120, 144, 165, 240});
    auto* dedup = get("vfg_dedup_mode");
    list(dedup, {0, 1, 5, 6});
    expect(std::string_view(obs_property_list_item_name(dedup, 0)) == text("VFG.DedupMode.Off") &&
        std::string_view(obs_property_list_item_name(dedup, 1)) == text("VFG.DedupMode.Auto") &&
        std::string_view(obs_property_list_item_name(dedup, 2)) == text("VFG.DedupMode.Adaptive") &&
        std::string_view(obs_property_list_item_name(dedup, 3)) == text("VFG.DedupMode.Fixed"),
        "dedup choices use their locale labels");
    // fgSmooth <-> Adaptive60To30 linkage: enabling fgSmooth promotes dedup to 5,
    // and changing dedup away from 5 disables fgSmooth (both UI callbacks and update).
    {
        auto* fgSmoothProp = get("vfg_fg_smooth");
        auto linkValues = settings();
        obs_data_set_int(linkValues.get(), "vfg_dedup_mode", 1);
        obs_data_set_bool(linkValues.get(), "vfg_fg_smooth", true);
        expect(obs_property_modified(fgSmoothProp, linkValues.get()) &&
            obs_data_get_int(linkValues.get(), "vfg_dedup_mode") == 5,
            "enabling fgSmooth promotes vfg_dedup_mode to Adaptive60To30 (5)");
        obs_data_set_int(linkValues.get(), "vfg_dedup_mode", 1);
        expect(obs_property_modified(dedup, linkValues.get()) &&
            !obs_data_get_bool(linkValues.get(), "vfg_fg_smooth"),
            "changing vfg_dedup_mode away from Adaptive60To30 clears fgSmooth");

        auto linkFilter = source(filterId, linkValues.get());
        auto turnOn = settings();
        obs_data_set_int(turnOn.get(), "vfg_dedup_mode", 1);
        obs_data_set_bool(turnOn.get(), "vfg_fg_smooth", true);
        obs_source_update(linkFilter.get(), turnOn.get());
        obs_source_load(linkFilter.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> afterOn(
            obs_source_get_settings(linkFilter.get()), obs_data_release);
        expect(obs_data_get_bool(afterOn.get(), "vfg_fg_smooth") &&
            obs_data_get_int(afterOn.get(), "vfg_dedup_mode") == 5,
            "apply_settings promotes dedup to Adaptive60To30 when fgSmooth turns on");
        auto turnOff = settings();
        obs_data_set_int(turnOff.get(), "vfg_dedup_mode", 0);
        obs_data_set_bool(turnOff.get(), "vfg_fg_smooth", true);
        obs_source_update(linkFilter.get(), turnOff.get());
        obs_source_load(linkFilter.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> afterOff(
            obs_source_get_settings(linkFilter.get()), obs_data_release);
        expect(!obs_data_get_bool(afterOff.get(), "vfg_fg_smooth") &&
            obs_data_get_int(afterOff.get(), "vfg_dedup_mode") == 0,
            "apply_settings turns fgSmooth off when dedup leaves Adaptive60To30");
    }
    list(get("vfg_flow_resolution"), {540, 720, 864, 1080});
    list(get("vfg_backoff_max_sec"), {60, 64, 120});
    auto* anchor = get("vfg_live_anchor");
    expect(obs_property_get_type(anchor) == OBS_PROPERTY_BOOL &&
        std::string_view(obs_property_description(anchor)) == text("VFG.LiveAnchor"), "live anchor bool label");
    auto* qualityWarning = get("vfg_quality_warning");
    expect(obs_property_get_type(qualityWarning) == OBS_PROPERTY_TEXT &&
        obs_property_text_type(qualityWarning) == OBS_TEXT_INFO && !obs_property_enabled(qualityWarning) &&
        std::string_view(obs_property_description(qualityWarning)) == text("VFG.QualityWarning"),
        "quality warning is a read-only info hint with its locale text");
    auto* qualityChoice = get("vfg_quality_mode");
    expect(!obs_property_visible(qualityWarning), "quality warning hidden for the Balanced default");
    obs_data_set_int(values.get(), "vfg_quality_mode", 0);
    expect(obs_property_modified(qualityChoice, values.get()) && obs_property_visible(qualityWarning),
        "Fast quality shows the warning");
    obs_data_set_int(values.get(), "vfg_quality_mode", 2);
    expect(obs_property_modified(qualityChoice, values.get()) && !obs_property_visible(qualityWarning),
        "Best quality hides the warning");
    obs_data_set_int(values.get(), "vfg_quality_mode", 1);
    expect(obs_property_modified(qualityChoice, values.get()) && !obs_property_visible(qualityWarning),
        "Balanced quality hides the warning");
    obs_data_set_int(values.get(), "vfg_quality_mode", 0);
    expect(obs_property_modified(qualityChoice, values.get()) && obs_property_visible(qualityWarning),
        "Fast quality shows the warning on Native");
    // Native consumes the gated controls: the quality mode, perf toggle, and Reflex.
    // Core rows stay visible while vfg_show_advanced=false; advanced rows fold until toggled on.
    expect(obs_property_visible(get("vfg_quick_preset")) && obs_property_visible(backend) &&
        obs_property_visible(get("vfg_multiplier")) && obs_property_visible(qualityChoice) &&
        obs_property_visible(get("vfg_perf_optimized")) && obs_property_visible(get("vfg_low_latency")) &&
        obs_property_visible(get("vfg_show_advanced")),
        "Native keeps quick preset, backend, multiplier, quality, perf, low latency, and show-advanced visible");
    for (const auto* folded : {"vfg_flow_resolution", "vfg_fg_smooth", "vfg_dedup_mode", "vfg_live_anchor",
             "vfg_monitor", "vfg_fps_overlay", "vfg_gpu_priority", "vfg_grp_ab", "vfg_gpu_shot_change",
             "vfg_backoff_max_sec", "vfg_dynamic_hud", "vfg_border_guard", "vfg_hide_from_capture",
             "vfg_hide_source_canvas", "split_compare_enabled", "split_compare_position",
             "split_compare_swap", "vfg_upscale_compare"})
        expect(!obs_property_visible(get(folded)), folded);
    expect(!obs_property_visible(get("vfg_shared_nvof")), "Shared NVOF toggle stays hidden without a reader");
    expect(!obs_property_visible(get("vfg_xess_runtime_info")), "Native hides the XeSS runtime row");
    obs_data_set_bool(values.get(), "vfg_show_advanced", true);
    expect(obs_property_modified(get("vfg_show_advanced"), values.get()), "unfold VFG advanced controls");
    expect(obs_property_visible(get("vfg_gpu_shot_change")) && obs_property_visible(get("vfg_fps_overlay")) &&
        obs_property_visible(get("vfg_flow_resolution")) && obs_property_visible(get("vfg_dedup_mode")) &&
        obs_property_visible(get("vfg_grp_ab")) && obs_property_visible(get("vfg_hide_from_capture")) &&
        obs_property_visible(get("vfg_hide_source_canvas")) && obs_property_visible(get("split_compare_enabled")) &&
        obs_property_visible(get("vfg_upscale_compare")),
        "Unfolding vfg_show_advanced exposes all advanced controls");
    {
        auto savedValues = settings();
        obs_data_set_int(savedValues.get(), "vfg_backend", 3);
        auto savedFilter = source(filterId, savedValues.get());
        const auto savedProps = properties(savedFilter.get());
        expect(!obs_property_visible(obs_properties_get(savedProps.get(), "vfg_quality_mode")) &&
            !obs_property_visible(obs_properties_get(savedProps.get(), "vfg_gpu_shot_change")) &&
            !obs_property_visible(obs_properties_get(savedProps.get(), "vfg_fps_overlay")) &&
            obs_property_visible(obs_properties_get(savedProps.get(), "vfg_xess_runtime_info")),
            "libobs applies the saved XeFG backend when it opens the sheet (advanced folded)");
        obs_data_set_bool(savedValues.get(), "vfg_show_advanced", true);
        expect(obs_property_modified(obs_properties_get(savedProps.get(), "vfg_show_advanced"), savedValues.get()) &&
            !obs_property_visible(obs_properties_get(savedProps.get(), "vfg_quality_mode")) &&
            obs_property_visible(obs_properties_get(savedProps.get(), "vfg_gpu_shot_change")) &&
            obs_property_visible(obs_properties_get(savedProps.get(), "vfg_fps_overlay")) &&
            obs_property_visible(obs_properties_get(savedProps.get(), "vfg_xess_runtime_info")),
            "libobs unfolds XeFG advanced rows while keeping quality hidden");
    }
    obs_data_set_bool(values.get(), "vfg_show_advanced", false);
    expect(obs_property_modified(get("vfg_show_advanced"), values.get()), "refold VFG advanced controls");
    std::printf("PASS VFG Veyra controls: dedup default=1 live_anchor default=true warning_gated_by_quality (label=%s)\n",
        text("VFG.QualityWarning").c_str());
    std::fflush(stdout);
    {
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> nrDefaults(
            obs_get_source_defaults("susemi_nr_filter"), obs_data_release);
        expect(nrDefaults && !obs_data_get_bool(nrDefaults.get(), "nr_perf_model") &&
            obs_data_get_bool(nrDefaults.get(), "nr_dedup_reuse"),
            "NR Model B stays opt-in while worker reuse defaults on");
        std::printf("PASS NR defaults: perf_model=%d dedup_reuse=%d (Model B opt-in)\n",
            obs_data_get_bool(nrDefaults.get(), "nr_perf_model") ? 1 : 0,
            obs_data_get_bool(nrDefaults.get(), "nr_dedup_reuse") ? 1 : 0);
        std::fflush(stdout);
    }
    // VFG Quick Preset contracts (NVIDIA + AMD + XeFG opt-in ship-off invariant + custom demotion).
    {
        const ScopedVendorEnv nvidia(L"0x10DE");
        auto qpData = settings();
        auto qpFilter = source(filterId, qpData.get());
        const auto qpProps = properties(qpFilter.get());
        auto* qp = obs_properties_get(qpProps.get(), "vfg_quick_preset");
        list(qp, {0, 1, 2, 3});
        expect(std::string_view(obs_property_list_item_name(qp, 1)) == text("VFG.QuickPreset.Game60"),
            "VFG quick preset Game60 uses [Recommended] locale label");

        obs_data_set_int(qpData.get(), "vfg_quick_preset", 1);
        expect(obs_property_modified(qp, qpData.get()), "apply Game60 preset");
        expect(obs_data_get_bool(qpData.get(), "vfg_border_guard") &&
            obs_data_get_bool(qpData.get(), "vfg_gpu_shot_change") &&
            obs_data_get_bool(qpData.get(), "vfg_pacing_repair") &&
            obs_data_get_int(qpData.get(), "vfg_flow_resolution") == 540, "Game60 restores recommended guards");
        expect(obs_data_get_int(qpData.get(), "vfg_backend") == 0 &&
            obs_data_get_int(qpData.get(), "vfg_multiplier") == 2 &&
            obs_data_get_bool(qpData.get(), "vfg_perf_optimized") &&
            obs_data_get_int(qpData.get(), "vfg_quality_mode") == 1 &&
            obs_data_get_int(qpData.get(), "vfg_dedup_mode") == 1 &&
            !obs_data_get_bool(qpData.get(), "vfg_fg_smooth") &&
            obs_data_get_bool(qpData.get(), "vfg_live_anchor") &&
            obs_data_get_bool(qpData.get(), "vfg_subtitle_hold") &&
            obs_data_get_bool(qpData.get(), "vfg_anti_flicker") &&
            obs_data_get_bool(qpData.get(), "vfg_low_latency") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_mfg_unlock") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_pacing"),
            "Game60 sets recommended 2x profile and leaves XeFG opt-ins off");

        obs_source_update(qpFilter.get(), qpData.get());
        const auto reopenedProps = properties(qpFilter.get());
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> afterReopen(
            obs_source_get_settings(qpFilter.get()), obs_data_release);
        expect(obs_data_get_int(afterReopen.get(), "vfg_quick_preset") == 1,
            "reopening VFG properties preserves active Game60 quick preset");
        (void)reopenedProps;

        obs_data_set_int(qpData.get(), "vfg_multiplier", 4);
        expect(obs_property_modified(obs_properties_get(qpProps.get(), "vfg_multiplier"), qpData.get()) &&
            obs_data_get_int(qpData.get(), "vfg_quick_preset") == 0,
            "modifying multiplier demotes Game60 to Custom");

        obs_data_set_int(qpData.get(), "vfg_quick_preset", 2);
        expect(obs_property_modified(qp, qpData.get()), "apply Console30 preset");
        expect(obs_data_get_bool(qpData.get(), "vfg_border_guard"), "Console30 restores edge repair");
        expect(obs_data_get_int(qpData.get(), "vfg_backend") == 0 &&
            obs_data_get_int(qpData.get(), "vfg_multiplier") == 3 &&
            obs_data_get_int(qpData.get(), "vfg_dedup_mode") == 5 &&
            obs_data_get_bool(qpData.get(), "vfg_fg_smooth") &&
            obs_data_get_bool(qpData.get(), "vfg_subtitle_hold") &&
            obs_data_get_bool(qpData.get(), "vfg_anti_flicker") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_mfg_unlock") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_pacing"),
            "Console30 sets 3x adaptive smooth profile and leaves XeFG opt-ins off");

        obs_data_set_int(qpData.get(), "vfg_quick_preset", 3);
        expect(obs_property_modified(qp, qpData.get()), "apply Fast preset on NVIDIA");
        expect(obs_data_get_int(qpData.get(), "vfg_backend") == 0 &&
            obs_data_get_int(qpData.get(), "vfg_multiplier") == 2 &&
            obs_data_get_int(qpData.get(), "vfg_quality_mode") == 0 &&
            obs_data_get_bool(qpData.get(), "vfg_low_latency") &&
            !obs_data_get_bool(qpData.get(), "vfg_hud_lock") &&
            !obs_data_get_bool(qpData.get(), "vfg_subtitle_hold") &&
            !obs_data_get_bool(qpData.get(), "vfg_dynamic_hud") &&
            !obs_data_get_bool(qpData.get(), "vfg_anti_flicker") &&
            !obs_data_get_bool(qpData.get(), "vfg_border_guard") &&
            !obs_data_get_bool(qpData.get(), "vfg_gpu_shot_change") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_mfg_unlock") &&
            !obs_data_get_bool(qpData.get(), "vfg_xefg_pacing"),
            "Fast sets 2x Low quality + low latency with extra passes off and XeFG opt-ins off");
        expect(obs_property_visible(obs_properties_get(qpProps.get(), "vfg_quality_warning")),
            "Fast on NVIDIA shows quality warning");

        obs_data_set_int(qpData.get(), "vfg_quality_mode", 2);
        expect(obs_property_modified(obs_properties_get(qpProps.get(), "vfg_quality_mode"), qpData.get()) &&
            obs_data_get_int(qpData.get(), "vfg_quick_preset") == 0,
            "modifying quality demotes Fast to Custom");
    }
    {
        const ScopedVendorEnv amd(L"0x1002");
        auto amdData = settings();
        auto amdFilter = source(filterId, amdData.get());
        const auto amdProps = properties(amdFilter.get());
        auto* qp = obs_properties_get(amdProps.get(), "vfg_quick_preset");
        obs_data_set_int(amdData.get(), "vfg_quick_preset", 3);
        expect(obs_property_modified(qp, amdData.get()), "apply Fast preset on AMD");
        expect(obs_data_get_int(amdData.get(), "vfg_quality_mode") == 1 &&
            obs_data_get_bool(amdData.get(), "vfg_perf_optimized") &&
            !obs_property_visible(obs_properties_get(amdProps.get(), "vfg_quality_warning")) &&
            !obs_data_get_bool(amdData.get(), "vfg_xefg_mfg_unlock") &&
            !obs_data_get_bool(amdData.get(), "vfg_xefg_pacing"),
            "AMD Fast preset clamps quality to Medium and keeps DML + XeFG off");
    }
    // Persisted non-default settings (PS5 MFG style) survive UI fold state, plus standalone Upscale & NR fold tests.
    {
        auto ps5 = settings();
        obs_data_set_bool(ps5.get(), "vfg_show_advanced", false);
        obs_data_set_bool(ps5.get(), "vfg_gpu_shot_change", true);
        obs_data_set_bool(ps5.get(), "vfg_subtitle_hold", true);
        obs_data_set_bool(ps5.get(), "vfg_anti_flicker", true);
        obs_data_set_bool(ps5.get(), "vfg_hide_from_capture", true);
        obs_data_set_bool(ps5.get(), "split_compare_enabled", true);
        obs_data_set_bool(ps5.get(), "vfg_upscale", true);
        obs_data_set_int(ps5.get(), "scaling_backend", 1);
        obs_data_set_int(ps5.get(), "dlss_model", 2);
        auto ps5Filter = source(filterId, ps5.get());
        const auto ps5Props = properties(ps5Filter.get());
        expect(!obs_property_visible(obs_properties_get(ps5Props.get(), "vfg_gpu_shot_change")) &&
            !obs_property_visible(obs_properties_get(ps5Props.get(), "split_compare_enabled")) &&
            !obs_property_visible(obs_properties_get(ps5Props.get(), "dlss_model")),
            "folded UI hides advanced VFG, split compare, and upscale detail rows");
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> persisted(
            obs_source_get_settings(ps5Filter.get()), obs_data_release);
        expect(obs_data_get_bool(persisted.get(), "vfg_gpu_shot_change") &&
            obs_data_get_bool(persisted.get(), "vfg_subtitle_hold") &&
            obs_data_get_bool(persisted.get(), "vfg_anti_flicker") &&
            obs_data_get_bool(persisted.get(), "vfg_hide_from_capture") &&
            obs_data_get_bool(persisted.get(), "split_compare_enabled") &&
            obs_data_get_int(persisted.get(), "scaling_backend") == 1 &&
            obs_data_get_int(persisted.get(), "dlss_model") == 2,
            "persisted non-default settings stay intact while advanced UI is folded");
    }
    {
        auto upData = settings();
        obs_data_set_int(upData.get(), "output_mode", 3);
        obs_data_set_int(upData.get(), "scaling_backend", 1);
        obs_data_set_bool(upData.get(), "smart_sr", true);
        auto upFilter = source("susemi_upscale_filter", upData.get());
        const auto upProps = properties(upFilter.get());
        expect(obs_property_visible(obs_properties_get(upProps.get(), "output_mode")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "scaling_backend")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "upscale_show_advanced")),
            "Upscale core controls visible when folded");
        for (const auto* folded : {"dlss_model", "dlss_hint", "smart_sr", "deblur_quality",
                 "deblur_strength", "deblur_hint", "cas_strength", "upscale_info",
                 "split_compare_enabled", "split_compare_position", "split_compare_swap"})
            expect(!obs_property_visible(obs_properties_get(upProps.get(), folded)), folded);
        obs_data_set_bool(upData.get(), "upscale_show_advanced", true);
        expect(obs_property_modified(obs_properties_get(upProps.get(), "upscale_show_advanced"), upData.get()),
            "unfold Upscale advanced controls");
        expect(obs_property_visible(obs_properties_get(upProps.get(), "dlss_model")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "dlss_hint")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "cas_strength")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "upscale_info")) &&
            obs_property_visible(obs_properties_get(upProps.get(), "split_compare_enabled")) &&
            !obs_property_visible(obs_properties_get(upProps.get(), "smart_sr")) &&
            !obs_property_visible(obs_properties_get(upProps.get(), "deblur_quality")),
            "Upscale unfolded DLSS exposes DLSS/CAS/split controls while gating NIS/Deblur rows");
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> upSaved(
            obs_source_get_settings(upFilter.get()), obs_data_release);
        expect(obs_data_get_bool(upSaved.get(), "smart_sr"), "persisted Upscale smart_sr preserved");
    }
    {
        auto nrData = settings();
        obs_data_set_bool(nrData.get(), "nr_fine_enabled", true);
        obs_data_set_bool(nrData.get(), "split_compare_enabled", true);
        auto nrFilter = source("susemi_nr_filter", nrData.get());
        const auto nrProps = properties(nrFilter.get());
        expect(obs_property_visible(obs_properties_get(nrProps.get(), "nr_enabled")) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "nr_quick_preset")) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "nr_show_advanced")) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "nr_status")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "nr_grp_pass1")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "nr_grp_finetune")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "nr_grp_stabilize")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "nr_reuse_mode")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "nr_fps_overlay")) &&
            !obs_property_visible(obs_properties_get(nrProps.get(), "split_compare_enabled")),
            "Native NR folds advanced groups, FPS overlay, and split compare while keeping core + status visible");
        obs_data_set_bool(nrData.get(), "nr_show_advanced", true);
        expect(obs_property_modified(obs_properties_get(nrProps.get(), "nr_show_advanced"), nrData.get()) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "nr_grp_pass1")) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "nr_grp_finetune")) &&
            obs_property_visible(obs_properties_get(nrProps.get(), "split_compare_enabled")),
            "Native NR unfolds advanced groups and split compare");
    }
    std::puts("PASS v0.4.0 UX polish: VFG presets, AMD/XeFG invariants, Upscale & NR fold/unfold, settings preservation");
    std::fflush(stdout);
    obs_data_set_bool(values.get(), "vfg_show_advanced", true);
    obs_data_set_int(values.get(), "vfg_multiplier", 4);
    obs_data_set_int(values.get(), "vfg_backend", 3);
    expect(obs_property_modified(backend, values.get()), "refresh XeFG");
    expect(obs_data_get_int(values.get(), "vfg_multiplier") == 2, "XeFG clamps the saved 4x to 2x");
    {
        auto* multiplier = get("vfg_multiplier");
        expect(obs_property_get_type(multiplier) == OBS_PROPERTY_LIST &&
            obs_property_list_item_count(multiplier) == 1 && obs_property_list_item_int(multiplier, 0) == 2,
            "XeFG exposes only 2x");
    }
    expect(!obs_property_visible(get("split_compare_enabled")) &&
        !obs_property_visible(get("split_compare_position")) &&
        !obs_property_visible(get("split_compare_swap")), "XeFG hides split compare");
    expect(obs_property_visible(get("vfg_split_compare_notice")) &&
        std::string_view(obs_property_description(get("vfg_split_compare_notice"))).find("not supported") !=
            std::string_view::npos, "XeFG explains the split compare gate");
    expect(!obs_property_visible(get("vfg_hud_lock")) && obs_property_visible(get("vfg_hud_lock_notice")) &&
        std::string_view(obs_property_description(get("vfg_hud_lock_notice"))).find("HUD lock needs") !=
            std::string_view::npos, "XeFG hides HUD lock with its reason");
    expect(obs_property_visible(get("vfg_low_latency_notice")) &&
        std::string_view(obs_property_description(get("vfg_low_latency_notice"))).find("forced") !=
            std::string_view::npos, "XeFG discloses forced low latency");
    status_has(get("vfg_xess_runtime_info"), "XeSS 3.0.2 runtime");
    status_has(get("vfg_shared_nvof_status"), "Unavailable");
    expect(!obs_property_visible(get("vfg_quality_mode")) && !obs_property_visible(get("vfg_quality_warning")) &&
        !obs_property_visible(get("vfg_shared_nvof")),
        "switching to XeFG with Fast selected hides the Native-only warning and the unread Shared NVOF toggle");
    expect(obs_property_visible(get("vfg_gpu_shot_change")) && obs_property_visible(get("vfg_fps_overlay")),
        "XeFG keeps GPU cut detection and the FPS overlay the proxy backbuffer draws");
    expect(obs_property_visible(get("vfg_low_latency")) && obs_property_visible(get("vfg_low_latency_notice")) &&
        obs_property_visible(get("vfg_xess_runtime_info")), "XeFG keeps forced low latency and the XeSS runtime row");
    std::printf("PASS VFG XeFG controls: multiplier=2x split_compare=off hud_lock=off low_latency=forced\n");
    std::fflush(stdout);

    // XeFG 2x..6x is capability-gated. The runtime fixture makes the sheet see
    // the folder without loading a provider; the two switches decide the list
    // and the telemetry row stays the only place that names a measured count.
    {
    const auto xessDir = scratch / L"xefg-dummy-runtime";
    fs::create_directories(xessDir);
    std::ofstream(xessDir / L"libxess_fg.dll") << "inert runtime fixture";
    std::ofstream(xessDir / L"libxell.dll") << "inert runtime fixture";
    wchar_t priorXess[4096]{};
    const auto priorXessLen = GetEnvironmentVariableW(L"OBS_NR_XESS_RUNTIME", priorXess, ARRAYSIZE(priorXess));
    struct RestoreXess {
        std::wstring prior;
        ~RestoreXess() { SetEnvironmentVariableW(L"OBS_NR_XESS_RUNTIME", prior.empty() ? nullptr : prior.c_str()); }
    } restoreXess{priorXessLen && priorXessLen < ARRAYSIZE(priorXess) ?
        std::wstring(priorXess, priorXessLen) : std::wstring{}};
    expect(SetEnvironmentVariableW(L"OBS_NR_XESS_RUNTIME", xessDir.c_str()) != FALSE,
        "isolate the XeFG runtime fixture");

    struct SheetState {
        std::unique_ptr<obs_source_t, decltype(&obs_source_release)> source;
        std::unique_ptr<obs_properties_t, decltype(&obs_properties_destroy)> props;
        std::unique_ptr<obs_data_t, decltype(&obs_data_release)> saved;
    };
    const auto open_sheet = [&](long long mult, bool unlock, bool pacing, long long backendValue) {
        auto saved = settings();
        obs_data_set_int(saved.get(), "vfg_backend", backendValue);
        obs_data_set_int(saved.get(), "vfg_multiplier", mult);
        obs_data_set_bool(saved.get(), "vfg_xefg_mfg_unlock", unlock);
        obs_data_set_bool(saved.get(), "vfg_xefg_pacing", pacing);
        auto filter = source(filterId, saved.get());
        auto props = properties(filter.get());
        return SheetState{std::move(filter), std::move(props), std::move(saved)};
    };
    const auto saved_multiplier = [](obs_source_t* filter) {
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> saved(
            obs_source_get_settings(filter), obs_data_release);
        return obs_data_get_int(saved.get(), "vfg_multiplier");
    };
    const auto saved_bool = [](obs_source_t* filter, const char* key) {
        const std::unique_ptr<obs_data_t, decltype(&obs_data_release)> saved(
            obs_source_get_settings(filter), obs_data_release);
        return obs_data_get_bool(saved.get(), key);
    };
    const auto list_values = [](obs_property_t* property) {
        std::vector<long long> out;
        for (size_t i = 0; i < obs_property_list_item_count(property); ++i)
            out.push_back(obs_property_list_item_int(property, i));
        return out;
    };
    {
        auto opened = open_sheet(4, false, false, 3);
        expect(!saved_bool(opened.source.get(), "vfg_xefg_mfg_unlock") &&
            !saved_bool(opened.source.get(), "vfg_xefg_pacing"), "XeFG opt-ins default off");
        auto* unlockRow = obs_properties_get(opened.props.get(), "vfg_xefg_mfg_unlock");
        auto* pacingRow = obs_properties_get(opened.props.get(), "vfg_xefg_pacing");
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        auto* notice = obs_properties_get(opened.props.get(), "vfg_multiplier_notice");
        auto* telemetry = obs_properties_get(opened.props.get(), "vfg_xefg_telemetry");
        expect(unlockRow && pacingRow && multiplier && notice && telemetry, "XeFG rows exist");
        expect(obs_property_visible(unlockRow) && obs_property_visible(pacingRow) &&
            obs_property_get_type(unlockRow) == OBS_PROPERTY_BOOL &&
            obs_property_get_type(pacingRow) == OBS_PROPERTY_BOOL &&
            obs_property_enabled(unlockRow) && obs_property_enabled(pacingRow),
            "the two XeFG rows are enabled booleans while no preview is open");
        expect(saved_multiplier(opened.source.get()) == 2, "unlock off normalizes a saved 4x to 2x");
        expect(list_values(multiplier) == std::vector<long long>{2}, "unlock off offers exactly 2x");
        std::printf("XeFG unlock off debug: saved=%lld notice_visible=%d notice=%s hint=%s\n",
            saved_multiplier(opened.source.get()), obs_property_visible(notice) ? 1 : 0,
            obs_property_description(notice), obs_property_long_description(multiplier));
        std::fflush(stdout);
        expect(obs_property_visible(notice) &&
            std::string_view(obs_property_description(notice)) == text("VFG.Status.XeFg.UnlockOff"),
            "unlock off shows the unlock cap notice");
        expect(std::string_view(obs_property_long_description(multiplier)) == text("VFG.Hint.MultiplierXeFg"),
            "unlock off keeps the 2x-only hint");
        expect(obs_property_visible(telemetry) &&
            std::string_view(obs_property_description(telemetry)).find(text("VFG.Status.NoSample")) !=
                std::string_view::npos,
            "the XeFG telemetry row reports no sample before a run");
        std::printf("XeFG unlock off: limit=2 list=1 notice=%s\n", obs_property_description(notice));
        std::fflush(stdout);
    }
    {
        auto opened = open_sheet(6, true, true, 3);
        auto* unlockRow = obs_properties_get(opened.props.get(), "vfg_xefg_mfg_unlock");
        auto* pacingRow = obs_properties_get(opened.props.get(), "vfg_xefg_pacing");
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        auto* notice = obs_properties_get(opened.props.get(), "vfg_multiplier_notice");
        expect(obs_property_get_type(unlockRow) == OBS_PROPERTY_BOOL &&
            obs_property_get_type(pacingRow) == OBS_PROPERTY_BOOL &&
            obs_property_enabled(unlockRow) && obs_property_enabled(pacingRow),
            "the two XeFG rows stay enabled while no preview is open");
        expect(saved_multiplier(opened.source.get()) == 6, "a saved 6x is preserved when the unlock is on");
        expect(list_values(multiplier) == std::vector<long long>{2, 3, 4, 5, 6},
            "both switches plus the runtime offer 2x..6x");
        expect(std::string_view(obs_property_list_item_name(multiplier, 4)).find(
                   text("VFG.Multiplier.Unproven")) != std::string_view::npos,
            "6x is selectable but labeled unproven before a 6x run");
        expect(!obs_property_visible(notice), "no cap notice when the request is offered");
        expect(std::string_view(obs_property_long_description(multiplier)) ==
            text("VFG.Hint.MultiplierXeFgUnlocked"), "unlock on uses the 2x..6x hint");
        obs_source_load(opened.source.get());
        expect(saved_multiplier(opened.source.get()) == 6, "a saved 6x survives a reload with the unlock on");
        std::printf("XeFG unlocked: limit=6 list=5 saved=6\n");
        std::fflush(stdout);
    }
    {
        auto opened = open_sheet(6, true, false, 3);
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        auto* notice = obs_properties_get(opened.props.get(), "vfg_multiplier_notice");
        expect(saved_multiplier(opened.source.get()) == 2, "unlock on plus pacing off keeps the saved 2x");
        expect(list_values(multiplier) == std::vector<long long>{2}, "pacing off offers exactly 2x");
        expect(obs_property_visible(notice) &&
            std::string_view(obs_property_description(notice)) == text("VFG.Status.XeFg.PacingOff"),
            "pacing off shows the pacing reason");
        expect(std::string_view(obs_property_long_description(multiplier)) ==
            text("VFG.Hint.MultiplierXeFgPacingOff"), "pacing off uses its own hint");
        std::printf("XeFG pacing off: limit=2 list=1 notice=%s\n", obs_property_description(notice));
        std::fflush(stdout);
    }
    {
        auto opened = open_sheet(4, true, true, 0);
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        auto* unlockRow = obs_properties_get(opened.props.get(), "vfg_xefg_mfg_unlock");
        auto* pacingRow = obs_properties_get(opened.props.get(), "vfg_xefg_pacing");
        expect(list_values(multiplier) == std::vector<long long>{2, 3, 4},
            "the XeFG switches leave another backend's 2x..4x list unchanged");
        expect(!obs_property_visible(unlockRow) && !obs_property_visible(pacingRow),
            "the XeFG opt-in rows are hidden on another backend");
        expect(saved_multiplier(opened.source.get()) == 4, "another backend keeps its saved 4x");
        std::printf("non-XeFg with both switches on: list=3 saved=4 rows=hidden\n");
        std::fflush(stdout);
    }
    {
        auto opened = open_sheet(7, true, true, 3);
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        auto* notice = obs_properties_get(opened.props.get(), "vfg_multiplier_notice");
        expect(saved_multiplier(opened.source.get()) == 6, "a malformed saved 7x normalizes to the 6x ceiling");
        expect(list_values(multiplier) == std::vector<long long>{2, 3, 4, 5, 6} &&
            obs_property_visible(notice) &&
            std::string_view(obs_property_description(notice)) == text("VFG.Status.MultiplierCapped"),
            "the malformed request still shows the cap notice");
        auto zero = open_sheet(0, false, false, 3);
        expect(saved_multiplier(zero.source.get()) == 2, "a saved 0x normalizes to the 2x default");
        std::printf("XeFG malformed inputs: 7x->6x, 0x->2x\n");
        std::fflush(stdout);
    }
    {
        // One source, three saved requests, two reopens: 4x -> 2x -> 6x keeps
        // the request while the offered list stays 2x..6x.
        auto opened = open_sheet(4, true, true, 3);
        auto* multiplier = obs_properties_get(opened.props.get(), "vfg_multiplier");
        expect(saved_multiplier(opened.source.get()) == 4 && list_values(multiplier) ==
            std::vector<long long>{2, 3, 4, 5, 6}, "4x opens with the full unlocked list");
        obs_data_set_int(opened.saved.get(), "vfg_multiplier", 2);
        obs_source_update(opened.source.get(), opened.saved.get());
        const auto props2 = properties(opened.source.get());
        auto* multiplier2 = obs_properties_get(props2.get(), "vfg_multiplier");
        expect(saved_multiplier(opened.source.get()) == 2 && list_values(multiplier2) ==
            std::vector<long long>{2, 3, 4, 5, 6}, "2x reopens with the full unlocked list");
        obs_data_set_int(opened.saved.get(), "vfg_multiplier", 6);
        obs_source_update(opened.source.get(), opened.saved.get());
        const auto props3 = properties(opened.source.get());
        auto* multiplier3 = obs_properties_get(props3.get(), "vfg_multiplier");
        expect(saved_multiplier(opened.source.get()) == 6 && list_values(multiplier3) ==
            std::vector<long long>{2, 3, 4, 5, 6}, "6x reopens with the request preserved");
        std::printf("XeFG sheet sequence: 5/4 -> 5/2 -> 5/6 (list/request) across two reopens\n");
        std::fflush(stdout);
    }
    {
        // The saved request travels through the property sheet into the session
        // view the presenter reads; the sheet keeps telemetry separate.
        auto opened = open_sheet(6, true, true, 3);
        auto input = source("vfg_test_color");
        obs_source_filter_add(input.get(), opened.source.get());
        obs_set_output_source(0, input.get());
        struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
        TapLogCapture tapLog;
        auto* backendRow = obs_properties_get(opened.props.get(), "vfg_backend");
        const auto offset = text_of(previewLog).size();
        expect(obs_property_button_clicked(obs_properties_get(opened.props.get(), "vfg_start"), opened.source.get()),
            "start a 6x XeFG preview from the property sheet");
        expect(!tapLog.wait_last("[vfg] open request mode=6x", std::chrono::seconds(2)).empty(),
            "the saved 6x reaches the session request");
        expect(obs_property_modified(backendRow, opened.saved.get()), "refresh live XeFG telemetry");
        auto* telemetry = obs_properties_get(opened.props.get(), "vfg_xefg_telemetry");
        const std::string shown = obs_property_description(telemetry);
        constexpr uint32_t expectedRequestCount = 6;
        const std::string expectedRequested =
            text("VFG.Status.Requested") + " " + std::to_string(expectedRequestCount) + "x";
        const std::string expectedProvider =
            text("VFG.Status.ProviderReported") + " " + text("VFG.Status.NoSample");
        expect(shown.find(expectedRequested) != std::string::npos &&
            saved_multiplier(opened.source.get()) == expectedRequestCount,
            "the live sheet reports the session request count");
        expect(shown.find(expectedProvider) != std::string::npos,
            "no provider sample is invented before the presenter reports one");
        std::printf("XeFG live telemetry: %s\n", shown.c_str());
        std::fflush(stdout);
        await_file_change(previewLog, [&] {
            return text_of(previewLog).find("event=present_original ", offset) != std::string::npos;
        }, "6x request preview published an original");
        stop_preview(previewLog, opened.props.get(), opened.source.get());
        obs_source_filter_remove(input.get(), opened.source.get());
    }
    }

    {
        auto input = source("vfg_test_color");
        auto liveData = settings();
        auto liveFilter = source(filterId, liveData.get());
        obs_source_filter_add(input.get(), liveFilter.get());
        obs_set_output_source(0, input.get());
        struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
        auto liveProps = properties(liveFilter.get());
        auto* liveBackend = obs_properties_get(liveProps.get(), "vfg_backend");
        auto* liveStatus = obs_properties_get(liveProps.get(), "vfg_status");
        auto* liveShared = obs_properties_get(liveProps.get(), "vfg_shared_nvof_status");
        auto* liveRuntime = obs_properties_get(liveProps.get(), "vfg_xess_runtime_info");
        expect(liveBackend != nullptr, "live backend row exists");
        expect(liveStatus != nullptr, "live status row exists");
        expect(liveShared != nullptr, "live shared status row exists");
        expect(liveRuntime != nullptr, "live runtime info row exists");
        const auto offset = text_of(previewLog).size();
        expect(obs_property_button_clicked(obs_properties_get(liveProps.get(), "vfg_off"), liveFilter.get()),
            "start live-state preview");
        expect(obs_property_modified(liveBackend, liveData.get()), "refresh live status");
        expect(std::string_view(obs_property_description(liveStatus)).find("Preview open") !=
            std::string_view::npos, "live status reports Preview open");
        expect(std::string_view(obs_property_description(liveShared)).find("Local NVOF fallback") !=
            std::string_view::npos, "live shared status uses the property param");
        expect(std::string_view(obs_property_description(liveRuntime)).find("falls back to 1x originals") !=
            std::string_view::npos, "live runtime info uses the property param");
        std::printf("live status: status=%s | shared=%s | runtime=%s\n",
            obs_property_description(liveStatus), obs_property_description(liveShared),
            obs_property_description(liveRuntime));
        std::fflush(stdout);
        await_file_change(previewLog, [&] {
            return text_of(previewLog).find("event=present_original ", offset) != std::string::npos;
        }, "live-state preview published an original");
        stop_preview(previewLog, liveProps.get(), liveFilter.get());
        expect(obs_property_modified(liveBackend, liveData.get()), "refresh closed status");
        expect(std::string_view(obs_property_description(liveShared)).find("Unavailable") !=
            std::string_view::npos, "closed preview reports Unavailable");
        std::printf("PASS VFG live status: Preview open + Local NVOF fallback + fallback note, "
            "Unavailable after close\n");
        std::fflush(stdout);
        obs_source_filter_remove(input.get(), liveFilter.get());
    }
    {
        const auto log = scratch / "live-controls-presenter.log";
        fs::remove(log);
        wchar_t previousLog[4096]{};
        const auto previousLen = GetEnvironmentVariableW(L"OBS_NR_VFG_LOG", previousLog, ARRAYSIZE(previousLog));
        struct RestoreLog {
            std::wstring prior;
            ~RestoreLog() { SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", prior.empty() ? nullptr : prior.c_str()); }
        } restoreLog{previousLen && previousLen < ARRAYSIZE(previousLog) ?
            std::wstring(previousLog, previousLen) : std::wstring{}};
        SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
        TapLogCapture tapLog;
        auto input = source("vfg_test_color");
        auto liveData = settings();
        auto liveFilter = source(filterId, liveData.get());
        obs_source_filter_add(input.get(), liveFilter.get());
        obs_set_output_source(0, input.get());
        struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
        auto propsLive = properties(liveFilter.get());
        const auto offset = text_of(log).size();
        expect(obs_property_button_clicked(obs_properties_get(propsLive.get(), "vfg_off"), liveFilter.get()),
            "start 1x preview for live dedup/anchor updates");
        await_file_change(log,
            [&] { return text_of(log).substr(offset).find("event=present_original ") != std::string::npos; },
            "live-control preview publishes originals", 10000);
        tapLog.clear();
        const auto wait_line = [&](const char* prefix) { return tapLog.wait_last(prefix, std::chrono::seconds(2)); };
        auto update = settings();
        obs_data_set_int(update.get(), "vfg_dedup_mode", 5);
        obs_data_set_bool(update.get(), "vfg_live_anchor", false);
        obs_source_update(liveFilter.get(), update.get());
        const auto applied = wait_line("[vfg] live settings applied dedup_mode=5 live_anchor=0");
        const auto saved = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(liveFilter.get()), obs_data_release);
        std::printf("live update saved_dedup=%lld saved_anchor=%d captured=%zu\n",
            static_cast<long long>(obs_data_get_int(saved.get(), "vfg_dedup_mode")),
            obs_data_get_bool(saved.get(), "vfg_live_anchor") ? 1 : 0, tapLog.snapshot().size());
        for (const auto& line : tapLog.snapshot()) std::printf("live log: %s\n", line.c_str());
        std::fflush(stdout);
        expect(!applied.empty(), "live dedup/live anchor re-apply to the open session");
        std::printf("live update: %s\n", applied.c_str());
        std::fflush(stdout);

        auto invalid = settings();
        obs_data_set_int(invalid.get(), "vfg_dedup_mode", 99);
        obs_data_set_bool(invalid.get(), "vfg_live_anchor", false);
        tapLog.clear();
        obs_source_update(liveFilter.get(), invalid.get());
        const auto clamped = wait_line("[vfg] live settings applied dedup_mode=0 live_anchor=0");
        const auto normalized = std::unique_ptr<obs_data_t, decltype(&obs_data_release)>(
            obs_source_get_settings(liveFilter.get()), obs_data_release);
        std::printf("live clamp saved_dedup=%lld captured=%zu\n",
            static_cast<long long>(obs_data_get_int(normalized.get(), "vfg_dedup_mode")), tapLog.snapshot().size());
        for (const auto& line : tapLog.snapshot()) std::printf("clamp log: %s\n", line.c_str());
        expect(!clamped.empty(), "invalid dedup mode 99 clamps to Off/Exact live");
        expect(obs_data_get_int(normalized.get(), "vfg_dedup_mode") == 0,
            "invalid dedup mode is normalized in saved settings");
        std::printf("live clamp: %s\n", clamped.c_str());
        std::fflush(stdout);
        stop_preview(log, propsLive.get(), liveFilter.get());
        obs_source_filter_remove(input.get(), liveFilter.get());
    }
    const auto tap = text_of(data.parent_path() / "src" / "fg" / "fg_tap.cpp");
    const std::regex localeKey(R"key("(VFG\.[A-Za-z0-9_.]+)")key");
    const std::sregex_iterator first(tap.begin(), tap.end(), localeKey), end;
    expect(first != end, "VFG locale references found");
    for (const auto* locale : {"en-US.ini", "ko-KR.ini"}) {
        const auto pathUtf8 = (data / "locale" / locale).u8string();
        const auto lookup = std::unique_ptr<lookup_t, decltype(&text_lookup_destroy)>(
            text_lookup_create(reinterpret_cast<const char*>(pathUtf8.c_str())), text_lookup_destroy);
        expect(lookup != nullptr, locale);
        for (auto it = first; it != end; ++it) {
            const auto key = (*it)[1].str();
            const char* translated{};
            if (!text_lookup_getstr(lookup.get(), key.c_str(), &translated) || !*translated)
                throw std::runtime_error(std::string(locale) + ": missing " + key);
        }
    }
    std::puts("PASS VFG defaults, callbacks, selected readiness and en-US/ko-KR key parity");

    const std::regex scopedKey(R"(^((?:VFG|NR)\.[A-Za-z0-9_.]+)\s*=)");
    const auto locale_keys = [&](const fs::path& path) {
        std::set<std::string> keys;
        std::ifstream stream(path);
        for (std::string line; std::getline(stream, line);) {
            std::smatch match;
            if (std::regex_search(line, match, scopedKey)) keys.insert(match[1].str());
        }
        return keys;
    };
    const auto enKeys = locale_keys(data / "locale" / "en-US.ini");
    const auto koKeys = locale_keys(data / "locale" / "ko-KR.ini");
    std::string missing;
    for (const auto& key : enKeys)
        if (!koKeys.contains(key)) missing += " ko-KR:" + key;
    for (const auto& key : koKeys)
        if (!enKeys.contains(key)) missing += " en-US:" + key;
    expect(enKeys.size() > 6 && missing.empty(), ("VFG/NR locale key parity" + missing).c_str());
    for (const auto* key : {"NR.PerfModel", "NR.Hint.PerfModel", "NR.PerfModel.Unavailable",
             "NR.DedupReuse", "NR.Hint.DedupReuse", "NR.RuntimeInfo"}) {
        for (auto* table : {en.get(), ko.get()}) {
            const char* value{};
            expect(text_lookup_getstr(table, key, &value) && value && *value, key);
        }
    }
    std::printf("PASS locale parity: %zu VFG/NR keys in en-US and ko-KR, NR Model B/Reuse/Runtime keys present\n",
        enKeys.size());
    std::fflush(stdout);
}

template<class Predicate>
void await(Predicate test, const char* description, int timeoutMs = 6000)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!test()) {
        expect(Clock::now() < deadline, description);
        Sleep(1);
    }
}

std::string field(const std::string& line, const char* key)
{
    const auto pos = line.find(key);
    if (pos == std::string::npos) return {};
    const auto start = pos + strlen(key);
    return line.substr(start, line.find_first_of(" \r\n", start) - start);
}

std::string event(const std::string& text, const char* token, const char* epoch = "")
{
    for (size_t start = 0; start < text.size();) {
        const auto end = text.find('\n', start);
        if (end == std::string::npos) break;
        const auto line = text.substr(start, end - start);
        if (line.starts_with(token) && line.find(epoch) != std::string::npos) return line;
        start = end + 1;
    }
    return {};
}

size_t count_events(const std::string& text, const char* token)
{
    size_t count = 0;
    for (auto pos = text.find(token); pos != std::string::npos; pos = text.find(token, pos + 1)) ++count;
    return count;
}

void pacing_repair_ab_case(const fs::path& log)
{
    SetEnvironmentVariableW(L"OBS_NR_TEST_STALL_TEARDOWN_MS", nullptr);
    fixtureFrameSeq.store(0);
    fixturePacing1750.store(true);
    fixtureAnimate.store(true);
    struct ResetFixture {
        ~ResetFixture()
        {
            fixtureAnimate.store(false);
            fixturePacing1750.store(false);
        }
    } resetFixture;

    auto input = source("vfg_test_color");
    auto data = settings();
    obs_data_set_int(data.get(), "vfg_backend", 0);
    obs_data_set_int(data.get(), "vfg_multiplier", 2);
    obs_data_set_bool(data.get(), "vfg_pacing_repair", false);
    obs_data_set_bool(data.get(), "vfg_adaptive_fg", false);
    auto filter = source(filterId, data.get());
    obs_source_filter_add(input.get(), filter.get());
    obs_set_output_source(0, input.get());
    struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
    const auto props = properties(filter.get());

    expect(obs_property_button_clicked(obs_properties_get(props.get(), "vfg_start"), filter.get()),
        "start NativeVfg for real-OBS pacing repair A/B");
    await([&] {
        return !event(text_of(log), "event=initialized backend=nvidia-vfg-native ", "pacing_repair=0 adaptive_fg=0").empty();
    }, "NativeVfg initialized with pacing_repair=0 adaptive_fg=0", 12000);

    struct OrigSample { uint64_t serial; double qpcMs; int repair; int64_t shiftNs; };
    const auto parseOriginals = [](const std::string& text) {
        std::vector<OrigSample> out;
        std::istringstream iss(text);
        for (std::string line; std::getline(iss, line);) {
            if (!line.starts_with("event=present_original ")) continue;
            const auto b = field(line, " b=");
            const auto q = field(line, " qpc_ns=");
            const auto pr = field(line, " pacing_repair=");
            const auto sh = field(line, " pacing_shift_ns=");
            if (b.empty() || q.empty() || pr.empty() || sh.empty()) continue;
            out.push_back({std::stoull(b), static_cast<double>(std::stoull(q)) / 1e6, std::stoi(pr), std::stoll(sh)});
        }
        return out;
    };

    const auto countWhere = [&](int wantRepair, size_t startIdx) {
        const auto rows = parseOriginals(text_of(log));
        size_t count = 0;
        for (size_t i = startIdx; i < rows.size(); ++i)
            if (rows[i].repair == wantRepair) ++count;
        return count;
    };

    await([&] { return countWhere(0, 0) >= 56; }, "segment 1 (OFF) 56 originals", 10000);
    const size_t seg1EndIdx = parseOriginals(text_of(log)).size();

    {
        auto up = settings();
        obs_data_set_bool(up.get(), "vfg_pacing_repair", true);
        obs_source_update(filter.get(), up.get());
    }
    await([&] { return countWhere(1, seg1EndIdx) >= 56; }, "segment 2 (ON) 56 originals", 10000);
    const size_t seg2EndIdx = parseOriginals(text_of(log)).size();

    {
        auto up = settings();
        obs_data_set_bool(up.get(), "vfg_pacing_repair", false);
        obs_source_update(filter.get(), up.get());
    }
    await([&] { return countWhere(0, seg2EndIdx) >= 56; }, "segment 3 (OFF) 56 originals", 10000);

    stop_preview(log, props.get(), filter.get());
    obs_source_filter_remove(input.get(), filter.get());

    const auto fullLog = text_of(log);
    wchar_t copyDest[4096]{};
    const auto copyLen = GetEnvironmentVariableW(L"OBS_NR_VFG_PACING_LOG", copyDest, ARRAYSIZE(copyDest));
    if (copyLen && copyLen < ARRAYSIZE(copyDest)) {
        std::error_code ec;
        fs::create_directories(fs::path(copyDest).parent_path(), ec);
        fs::copy_file(log, fs::path(copyDest), fs::copy_options::overwrite_existing, ec);
        expect(!ec, "copy real-OBS pacing repair presenter log");
    }

    expect(count_events(fullLog, "event=offer ") == 1, "single presenter PID across OFF->ON->OFF");
    expect(count_events(fullLog, "adaptive_fg=1") == 0, "adaptive_fg must stay 0");
    expect(count_events(fullLog, "hud_lock=1") == 0, "hud_lock must stay 0");
    expect(count_events(fullLog, "event=error") == 0, "zero errors in real-OBS pacing repair A/B");
    expect(fullLog.find("event=cadence_locked period_ns=33333333 repairing=1") != std::string::npos,
        "UniqueCadence 30 Hz lock observed during ON segment");

    const auto rows = parseOriginals(fullLog);
    const auto checkSegment = [&](int segNum, int wantRepair, size_t lo, size_t hi) {
        std::vector<OrigSample> seg;
        for (size_t i = lo; i < hi && i < rows.size(); ++i)
            if (rows[i].repair == wantRepair) seg.push_back(rows[i]);
        expect(seg.size() >= 56, "insufficient segment originals");
        std::vector<double> errs;
        int64_t shiftNz = 0;
        for (size_t i = 17; i < seg.size(); ++i) {
            errs.push_back(std::abs((seg[i].qpcMs - seg[i - 1].qpcMs) - 33.333333));
            if (seg[i].shiftNs != 0) ++shiftNz;
        }
        for (size_t i = 0; i < 17; ++i)
            if (seg[i].shiftNs != 0) ++shiftNz;
        std::sort(errs.begin(), errs.end());
        const size_t p90Idx = std::min(errs.size() - 1, (errs.size() * 9 + 9) / 10 - 1);
        const double p90 = errs[p90Idx];
        const double maxErr = errs.back();
        size_t subs = 0;
        std::istringstream iss(fullLog);
        for (std::string line; std::getline(iss, line);) {
            if (!line.starts_with("event=present_vfg_subframe ")) continue;
            const auto b = field(line, "b=");
            if (b.empty()) continue;
            const auto s = std::stoull(b);
            if (s >= seg.front().serial && s <= seg.back().serial) ++subs;
        }
        std::printf("PACING_LIBOBS seg=%d repair=%d first_serial=%llu last_serial=%llu settled_dts=%zu p90_err=%.2fms max_err=%.2fms subframes=%zu shift_nz=%lld\n",
            segNum, wantRepair, static_cast<unsigned long long>(seg.front().serial),
            static_cast<unsigned long long>(seg.back().serial), errs.size(), p90, maxErr, subs, static_cast<long long>(shiftNz));
        if (wantRepair) {
            expect(subs > 0 && shiftNz > 0 && p90 <= 5.0 && maxErr <= 8.0, "real-OBS pacing ON threshold failed");
        } else {
            expect(p90 >= 10.0, "real-OBS pacing OFF judder threshold failed");
        }
    };
    checkSegment(1, 0, 0, seg1EndIdx);
    checkSegment(2, 1, seg1EndIdx, seg2EndIdx);
    checkSegment(3, 0, seg2EndIdx, rows.size());
    std::puts("PASS libobs_pacing_repair_ab");
}

void frame_interval_120_case(const fs::path& log, const std::string& graphics)
{
    obs_video_info video{};
    video.graphics_module = graphics.c_str();
    video.fps_num = 120;
    video.fps_den = 1;
    video.base_width = video.output_width = width;
    video.base_height = video.output_height = height;
    video.output_format = VIDEO_FORMAT_RGBA;
    video.colorspace = VIDEO_CS_709;
    video.range = VIDEO_RANGE_FULL;
    expect(obs_reset_video(&video) == OBS_VIDEO_SUCCESS, "120/1 obs_reset_video");
    const auto interval = obs_get_frame_interval_ns();
    std::printf("120Hz obs_reset_video interval_ns=%llu\n", static_cast<unsigned long long>(interval));
    expect(interval == 8333333ULL, "120/1 OBS video tick must be 8333333 ns");

    TapLogCapture tapLog;
    auto input = source("vfg_test_color");
    auto data = settings();
    auto filter = source(filterId, data.get());
    obs_source_filter_add(input.get(), filter.get());
    obs_set_output_source(0, input.get());
    struct ClearOutput { ~ClearOutput() { obs_set_output_source(0, nullptr); } } clearOutput;
    const auto offset = text_of(log).size();
    const auto props = properties(filter.get());
    expect(obs_property_button_clicked(obs_properties_get(props.get(), "vfg_off"), filter.get()),
        "start 120Hz tap preview");
    const auto opened = tapLog.last("[vfg] open request ");
    expect(!opened.empty() && opened.find("transport_interval_ns=8333333") != std::string::npos &&
        opened.find("dedup_mode=1") != std::string::npos &&
        opened.find("live_anchor=1") != std::string::npos,
        "120Hz open request carries interval, dedup and live anchor");
    std::printf("120Hz open request: %s\n", opened.c_str());
    std::fflush(stdout);

    await([&] {
        std::istringstream stream(text_of(log).substr(offset));
        size_t count = 0;
        for (std::string line; std::getline(stream, line);)
            if (line.starts_with("event=present_original ")) ++count;
        return count >= 24;
    }, "120Hz presenter originals", 10000);

    struct Sample { uint64_t tick, qpc; };
    std::vector<Sample> samples;
    std::istringstream stream(text_of(log).substr(offset));
    for (std::string line; std::getline(stream, line);) {
        if (!line.starts_with("event=present_original ")) continue;
        const auto tick = field(line, "b_obs_tick=");
        const auto qpc = field(line, "qpc_ns=");
        if (!tick.empty() && !qpc.empty()) samples.push_back({std::stoull(tick), std::stoull(qpc)});
    }
    std::vector<int64_t> tickDeltas, qpcDeltas;
    bool monotonic = true;
    for (size_t i = 1; i < samples.size(); ++i) {
        const auto tickDelta = static_cast<int64_t>(samples[i].tick) - static_cast<int64_t>(samples[i - 1].tick);
        if (tickDelta <= 0) monotonic = false;
        tickDeltas.push_back(tickDelta);
        qpcDeltas.push_back(static_cast<int64_t>(samples[i].qpc) - static_cast<int64_t>(samples[i - 1].qpc));
    }
    std::sort(tickDeltas.begin(), tickDeltas.end());
    std::sort(qpcDeltas.begin(), qpcDeltas.end());
    const auto medianTick = tickDeltas[tickDeltas.size() / 2];
    const auto medianQpc = qpcDeltas[qpcDeltas.size() / 2];
    std::printf("120Hz delivery frames=%zu median_tick_delta_ns=%lld median_qpc_delta_ns=%lld\n",
        samples.size(), static_cast<long long>(medianTick), static_cast<long long>(medianQpc));
    std::fflush(stdout);
    expect(monotonic, "120Hz OBS ticks strictly advance");
    expect(medianTick >= 6'000'000 && medianTick <= 12'000'000, "120Hz OBS tick cadence near 8.33 ms");
    expect(medianQpc >= 6'000'000 && medianQpc <= 12'000'000, "120Hz presenter cadence near 8.33 ms");
    expect(std::llabs(medianTick - medianQpc) <= 2'000'000, "presenter follows the OBS 120Hz tick");

    stop_preview(log, props.get(), filter.get());
    obs_source_filter_remove(input.get(), filter.get());
    obs_queue_task(OBS_TASK_GRAPHICS, [](void*) {}, nullptr, true);
    std::puts("PASS 120Hz obs_reset_video tap delivery");
}
} // namespace

int run_host(int argc, wchar_t** argv)
{
    try {
        expect(argc == 6 || argc == 7, "arguments: plugin plugin-data presenter graphics-module scratch [case]");
        fs::create_directories(argv[5]);
        const auto plugin = std::filesystem::path(argv[1]).string();
        const auto data = std::filesystem::path(argv[2]).string();
        const auto graphics = std::filesystem::path(argv[4]).string();
        const auto scratch = std::filesystem::path(argv[5]) / std::to_wstring(GetCurrentProcessId());
        std::filesystem::create_directories(scratch);
        const auto log = scratch / "canvas-presenter.log";
        std::filesystem::remove(log);
        SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", argv[3]);
        SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
        struct Plugin { HMODULE value{}; ~Plugin() { if (value) FreeLibrary(value); } } pluginHandle;
        expect(obs_startup("en-US", scratch.string().c_str(), nullptr), "obs_startup");
        struct Shutdown { ~Shutdown() { obs_shutdown(); } } shutdown;
        obs_video_info video{};
        video.graphics_module = graphics.c_str();
        video.fps_num = 60; video.fps_den = 1;
        video.base_width = video.output_width = width;
        video.base_height = video.output_height = height;
        video.output_format = VIDEO_FORMAT_RGBA;
        video.colorspace = VIDEO_CS_709;
        video.range = VIDEO_RANGE_FULL;
        expect(obs_reset_video(&video) == OBS_VIDEO_SUCCESS, "obs_reset_video");
        obs_module_t* module{};
        pluginHandle.value = LoadLibraryW(argv[1]);
        expect(pluginHandle.value != nullptr, "retain plugin through libobs teardown");
        expect(obs_open_module(&module, plugin.c_str(), data.c_str()) == MODULE_SUCCESS &&
            obs_init_module(module), "load release plugin");
        obs_source_info info{};
        info.id = "vfg_test_color";
        info.type = OBS_SOURCE_TYPE_INPUT;
        info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
        info.get_name = [](void*) { return "VFG color fixture"; };
        info.create = [](obs_data_t*, obs_source_t* src) -> void* { return src; };
        info.destroy = [](void*) {};
        info.video_render = render_fixture;
        info.video_get_color_space = [](void*, size_t, const gs_color_space*) { return fixtureSpace.load(); };
        info.get_width = [](void*) { return fixtureWidth.load(); };
        info.get_height = [](void*) { return height; };
        obs_register_source(&info);
        if (argc == 7) {
            SetEnvironmentVariableW(L"LOCALAPPDATA", scratch.c_str());
            const std::wstring_view scenario = argv[6];
            if (scenario == L"properties") {
                properties_contract(fs::path(argv[2]), scratch, log);
                (void)obs_wait_for_destroy_queue(); // The return counts work processed, not success.
                return 0;
            }
            if (scenario == L"pacing-repair-ab") {
                wchar_t rtBuf[4096]{};
                if (!GetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", rtBuf, ARRAYSIZE(rtBuf))) {
                    const auto siblingRt = fs::path(argv[4]).parent_path() / L"nvidia-vfg";
                    SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", siblingRt.c_str());
                }
                pacing_repair_ab_case(log);
                return 0;
            }
            throw std::runtime_error("unknown scenario");
        }
        canvas_contract(log);
        SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", argv[0]);
        const auto hdrLog = scratch / "hdr.log";
        SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", hdrLog.c_str());
        hdr_transitions(hdrLog);
        SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", argv[3]);
        SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", log.c_str());
        frame_interval_120_case(log, graphics);
        (void)obs_wait_for_destroy_queue(); // The return counts work processed, not success.
        std::puts("PASS vfg_filter_output: RGBA zero, scene blend, preview feed and restore");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_filter_output: %s\n", e.what());
        return 1;
    }
}

int hdr_receiver(wchar_t**);
int wmain(int argc, wchar_t** argv)
{
    if (argc == 6 && std::wstring_view(argv[5]) == L"off") return hdr_receiver(argv);
    return run_host(argc, argv);
}
