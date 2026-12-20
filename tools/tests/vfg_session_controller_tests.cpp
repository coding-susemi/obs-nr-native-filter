// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace nr::fg::vfg;
namespace fs = std::filesystem;

void expect(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

struct Handle {
    HANDLE value{};
    ~Handle() { if (value) CloseHandle(value); }
};

void check_header()
{
    LaunchOptions opts{};
    expect(opts.backend == Backend::NativeVfg && opts.multiplier == 2 &&
        opts.vfgPerfOptimized == 1 && opts.vfgFlowResolution == 540 &&
        !opts.fgSmooth && !opts.subtitleHold && !opts.dynamicHud &&
        !opts.fgAntiFlicker && !opts.borderGuard && opts.vfgBackoffMaxSec == 60 &&
        opts.dmlRuntimeDir.empty() && opts.dlssgDllPath.empty() &&
        !opts.gpuShotChange && !opts.hudLock && !opts.pacingRepair &&
        !opts.adaptiveFg && !opts.adaptiveTargetFps && !opts.dedupMode && !opts.liveAnchor && !opts.transportIntervalNs &&
        !opts.xefgStabilityMask && !opts.sharedNvofEnabled && opts.xessRuntimeDir.empty(),
        "v8 launch defaults");
    Session s{};
    expect(s.sessionVersion == 8 && s.sessionBytes == sizeof(Session) &&
        s.vfgPerfOptimized == 1 && s.vfgFlowResolution == 540 &&
        !s.fgSmooth && !s.subtitleHold && !s.dynamicHud &&
        !s.fgAntiFlicker && !s.borderGuard && s.vfgBackoffMaxSec == 60 &&
        s.shapeFormat == 0 && s.shapeColorSpace == 0 &&
        !s.dlssgState && !s.dlssgMaxMultiplier && !s.dlssgDllPath[0] &&
        !s.dedupMode && !s.liveAnchor &&
        !s.transportIntervalNs && !s.xefgStabilityMask && !s.sharedNvofEnabled &&
        !s.xefgRequested && !s.xefgConfigured && !s.xefgObserved && !s.xefgRequestMultiplier && !s.xefgRefusalCode &&
        !s.pacingMode && !s.rifeFlowMode && !s.rifePrecision && s.xefgSceneThresholdMilli == 700 &&
        !s.xefgUiMode && !s.smoothMotionDrs && !s.cudaGraphEnabled && !s.prioritySplitMode &&
        validate_session_header(s), "default v8 session");
    for (const LONG mode : {0L, 1L, 5L, 6L}) {
        s.dedupMode = mode;
        expect(validate_session_header(s), "accept DedupMode v3 header");
    }
    s.dedupMode = 99;
    expect(!validate_session_header(s), "reject dedupMode 99");
    s.dedupMode = 0;
    for (const LONG anchor : {0L, 1L}) {
        s.liveAnchor = anchor;
        expect(validate_session_header(s), "accept liveAnchor v3 header");
    }
    s.liveAnchor = 2;
    expect(!validate_session_header(s), "reject liveAnchor 2");
    s.liveAnchor = 0;
    s.sessionVersion = 99;
    expect(!validate_session_header(s), "reject bad ABI version");
    for (const uint32_t legacy : {2u, 3u, 4u, 5u, 6u, 7u}) {
        s.sessionVersion = legacy;
        expect(!validate_session_header(s), "reject pre-v8 ABI version");
    }
    s.sessionVersion = 8;
    for (uint32_t q = 0; q < vfg_quality_count; ++q) {
        s.quality = q;
        expect(validate_session_header(s), "accept quality 0..5");
    }
    s.quality = vfg_quality_count;
    expect(!validate_session_header(s), "reject quality 6");
    s.quality = 1;
    s.reservedProviderTail[0] = 1;
    expect(!validate_session_header(s), "reject non-zero reservedProviderTail[0]");
    s.reservedProviderTail[0] = 0;
    s.reservedProviderTail[ARRAYSIZE(s.reservedProviderTail) - 1] = 0xdeadbeefu;
    expect(!validate_session_header(s), "reject non-zero reservedProviderTail[last]");
    s.reservedProviderTail[ARRAYSIZE(s.reservedProviderTail) - 1] = 0;
    s.vfgFlowResolution = 123;
    expect(!validate_session_header(s), "reject invalid vfgFlowResolution");
    s.vfgFlowResolution = 1080;
    expect(validate_session_header(s), "accept vfgFlowResolution 1080");
    s.vfgFlowResolution = 540;
    s.vfgBackoffMaxSec = 10;
    expect(!validate_session_header(s), "reject vfgBackoffMaxSec below 32s");
    s.vfgBackoffMaxSec = 64;
    expect(validate_session_header(s), "accept vfgBackoffMaxSec 64s");
    s.vfgBackoffMaxSec = 60;
    s.shapeFormat = static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
    s.shapeColorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    expect(validate_session_header(s), "accept HDR10 PQ shape in session v7");
    s.shapeFormat = static_cast<uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT);
    s.shapeColorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
    expect(validate_session_header(s), "accept scRGB shape in session v7");
    s.shapeFormat = static_cast<uint32_t>(DXGI_FORMAT_R32_UINT);
    expect(!validate_session_header(s), "reject unsupported shapeFormat");
    s.shapeFormat = 0;
    s.shapeColorSpace = 99;
    expect(!validate_session_header(s), "reject unsupported shapeColorSpace");
    s.shapeColorSpace = 0;
    std::fill_n(s.dmlRuntimeDir, ARRAYSIZE(s.dmlRuntimeDir), L'x');
    expect(!validate_session_header(s), "reject unterminated dmlRuntimeDir");
    s.dmlRuntimeDir[ARRAYSIZE(s.dmlRuntimeDir) - 1] = L'\0';
    s.dmlRuntimeDir[0] = L'\0';
    ++s.sessionBytes;
    expect(!validate_session_header(s), "reject oversized ABI byte count");
    --s.sessionBytes;
    --s.sessionBytes;
    expect(!validate_session_header(s), "reject undersized ABI byte count");
    ++s.sessionBytes;
    s.reservedRuntimeDir[0] = L'x';
    expect(!validate_session_header(s), "reject a non-zero reserved PushFlow runtime slot");
    s.reservedRuntimeDir[0] = L'\0';
    s.dlssgDllPath[0] = L'x';
    expect(!validate_session_header(s), "reject non-empty dlssgDllPath on non-DlssG backend");
    s.dlssgDllPath[0] = L'\0';
    s.reservedTier = 1;
    expect(!validate_session_header(s), "reject a non-zero reserved tier");
    s.reservedTier = 0;
    s.reservedMarkerToken = 1;
    expect(!validate_session_header(s), "reject a non-zero reserved marker token");
    s.reservedMarkerToken = 0;
    s.backend = Backend::RifeTrt;
    s.multiplier = 4;
    expect(validate_session_header(s), "accept RifeTrt backend 5");
    s.backend = Backend::DlssG;
    s.multiplier = 2;
    expect(validate_session_header(s), "accept DlssG backend 6 with empty fallback path");
    wcscpy_s(s.dlssgDllPath, L"C:\\Veyra\\nvngx_dlssg.dll");
    expect(validate_session_header(s), "accept DlssG backend 6 with BYO path");
    s.dlssgState = static_cast<LONG>(DlssgState::Fallback1x) + 1;
    expect(!validate_session_header(s), "reject out-of-range dlssgState");
    s.dlssgState = static_cast<LONG>(DlssgState::Active);
    s.dlssgMaxMultiplier = max_multiplier + 1;
    expect(!validate_session_header(s), "reject out-of-range dlssgMaxMultiplier");
    s.dlssgMaxMultiplier = 2;
    expect(validate_session_header(s), "accept valid dlssg telemetry");
    s.dlssgState = 0;
    s.dlssgMaxMultiplier = 0;
    s.dlssgDllPath[0] = L'\0';
    s.backend = static_cast<Backend>(7);
    expect(!validate_session_header(s), "reject unknown backend 7");
    for (const uint32_t retired : {1u, 2u, 4u}) {
        s.backend = static_cast<Backend>(retired);
        expect(!validate_session_header(s), "reject a retired backend value");
    }
    s.backend = Backend::XeFg;
    s.multiplier = 2;
    expect(!validate_session_header(s), "XeFG 2x requires a XeSS runtime dir");
    std::fill_n(s.xessRuntimeDir, ARRAYSIZE(s.xessRuntimeDir), L'x');
    s.xessRuntimeDir[519] = L'\0';
    expect(validate_session_header(s), "XeFG 2x accepts a terminated runtime dir");
    s.multiplier = 1;
    s.xessRuntimeDir[0] = L'\0';
    expect(validate_session_header(s), "XeFG 1x recovery accepts cleared runtime fields");
    s.backend = Backend::NativeVfg;
    s.multiplier = 0;
    s.xefgStabilityMask = static_cast<LONG>(xefg_stability_mask_bits);
    expect(validate_session_header(s), "accept every defined XeFG stability bit");
    s.xefgStabilityMask = static_cast<LONG>(xefg_stability_mask_bits) + 1;
    expect(!validate_session_header(s), "reject an undefined XeFG stability bit");
    s.xefgStabilityMask = 0;
    expect(xefg_mask_mfg_unlock == 1u && xefg_mask_extra_pacing == 2u && xefg_stability_mask_bits == 0x7u,
        "XeFG opt-in bits 0 and 1 sit on the defined stability mask; bit 2 stays reserved");
    expect(xefg_stability_mask_for(Backend::XeFg, 3) == 3 && xefg_stability_mask_for(Backend::NativeVfg, 3) == 0,
        "only XeFG keeps the opt-in mask");
    s.xefgObserved = 7;
    expect(!validate_session_header(s), "reject xefgObserved 7");
    s.xefgObserved = 6;
    expect(validate_session_header(s), "accept xefgObserved 6");
    s.xefgObserved = 0;
    s.xefgRequestMultiplier = 7;
    expect(!validate_session_header(s), "reject xefgRequestMultiplier 7");
    s.xefgRequestMultiplier = 6;
    expect(validate_session_header(s), "accept xefgRequestMultiplier 6");
    s.xefgRequestMultiplier = 0;
    s.xefgRequested = 7;
    expect(!validate_session_header(s), "reject xefgRequested 7");
    s.xefgRequested = 0;
    s.xefgConfigured = 7;
    expect(!validate_session_header(s), "reject xefgConfigured 7");
    s.xefgConfigured = 0;
    s.sharedNvofEnabled = 2;
    expect(!validate_session_header(s), "reject sharedNvofEnabled 2");
    s.sharedNvofEnabled = 1;
    expect(validate_session_header(s), "accept sharedNvofEnabled 1");
    s.sharedNvofEnabled = 0;
    std::fill_n(s.xessRuntimeDir, ARRAYSIZE(s.xessRuntimeDir), L'x');
    expect(!validate_session_header(s), "reject unterminated XeSS runtime path");
    s.xessRuntimeDir[519] = L'\0';
    s.xessRuntimeDir[0] = L'\0';
    stamp_exit_reason(s, ExitReason::Fault);
    stamp_exit_reason(s, ExitReason::UserClosed);
    expect(read_exit_reason(s) == ExitReason::Fault, "the first exit reason wins");
    std::printf("PASS vfg_session_controller: session_v7 dedup={0,1,5,6} liveAnchor={0,1} quality=0..5 accepted; "
        "sessionVersion={2,3,4,5,6,99}, backend=6 and retired {1,2,4}, RifeTrt=5 accepted, dedupMode=99, liveAnchor=2, "
        "reservedProviderTail, dmlRuntimeDir, shapeFormat/shapeColorSpace, XeFG admission and 1x recovery, "
        "stability bits (0x8 rejected), xefg telemetry 0..6 (7 rejected), and mismatched sessionBytes rejected\n");
}

void reject_parent_options()
{
    const auto reject = [](const LaunchOptions& opts, const char* message) {
        try {
            const Controller controller(opts);
        } catch (const nr::fg::ipc::Error& e) {
            expect(std::string(e.what()).find(message) != std::string::npos, "parent error must be the pre-spawn gate");
            return;
        }
        throw std::runtime_error("parent accepted malformed launch");
    };
    LaunchOptions badDedup{};
    badDedup.dedupMode = 99;
    reject(badDedup, "VFG invalid session header");
    LaunchOptions badAnchor{};
    badAnchor.liveAnchor = 2;
    reject(badAnchor, "VFG invalid session header");
    LaunchOptions xeFgMissing{};
    xeFgMissing.backend = Backend::XeFg;
    reject(xeFgMissing, "VFG invalid session header");
    LaunchOptions xeFgLong{};
    xeFgLong.backend = Backend::XeFg;
    xeFgLong.xessRuntimeDir.assign(520, L'x');
    reject(xeFgLong, "VFG runtime path too long");
    LaunchOptions dmlLong{};
    dmlLong.dmlRuntimeDir.assign(260, L'x');
    reject(dmlLong, "VFG DML runtime path too long");
    for (const Quality blocked : {Quality::Low, Quality::MixedHighLow, Quality::MixedMedLow}) {
        LaunchOptions amdBlocked{};
        amdBlocked.backend = Backend::NativeVfg;
        amdBlocked.multiplier = 3;
        amdBlocked.quality = blocked;
        amdBlocked.adapterVendorId = amd_vendor_id;
        reject(amdBlocked, "AMD VFG supports Medium, High, and High+Medium quality only");
    }
}

void runtime_less_and_amd_dml_contract(const fs::path& exe, const fs::path& scratch)
{
    const auto emptyLocalApp = fs::absolute(scratch / L"empty-localapp");
    fs::create_directories(emptyLocalApp);
    SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", nullptr);
    SetEnvironmentVariableW(L"OBS_NR_VFG_DML_RUNTIME", nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", emptyLocalApp.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", exe.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", (scratch / L"runtime-less.log").c_str());

    // 1. Runtime-less launch: no CUDA or DML DLLs present, yet NativeVfg degrades
    // cleanly to 1x passthrough using exeDir, and offer() stamps shapeFormat/shapeColorSpace.
    {
        LaunchOptions opts{};
        opts.backend = Backend::NativeVfg;
        opts.multiplier = 2;
        opts.quality = Quality::Medium;
        opts.vfgPerfOptimized = 1;
        opts.adapterVendorId = 0x10DEu;
        Controller ctrl(opts);
        const auto initial = ctrl.live_settings();
        expect(initial.multiplier == 1, "runtime-less launch degrades cleanly to 1x passthrough");
        expect(initial.vfgPerfOptimized == 1 && initial.vfgFlowResolution == 540 &&
            initial.vfgBackoffMaxSec == 60, "v7 fields populated in session view");
        const nr::fg::ipc::Offer offer{L"Local\\vfg-v7-offer-shape", 7};
        const nr::fg::ipc::Shape hdrShape{1920, 1080, DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020};
        expect(ctrl.offer(offer, hdrShape, LUID{1, 0}), "offer stamps HDR PQ shape into Session v7");
        const auto afterOffer = ctrl.live_settings();
        expect(afterOffer.shapeFormat == static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM) &&
            afterOffer.shapeColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020),
            "Controller::offer() records shapeFormat and shapeColorSpace into Session");
        ctrl.stop(true);
        expect(ctrl.await_exit_cleanup(2000), "runtime-less controller cleanup");
    }

    // 2. AMD DML unlock without CUDA DLLs: 4 DML DLLs only (no NVVideoEffects/cudart64_12)
    // allows Quality=3 (MixedHighMed), forces vfgPerfOptimized=1, and keeps multiplier=3.
    const auto dmlDir = (scratch / L"dml-only-runtime").lexically_normal();
    fs::create_directories(dmlDir);
    for (const wchar_t* dll : {L"DirectML.dll", L"onnxruntime.dll",
             L"onnxruntime_providers_shared.dll", L"nvVFXVideoFrameGeneration.dll"}) {
        std::ofstream(dmlDir / dll) << "dml discovery fixture";
    }
    SetEnvironmentVariableW(L"OBS_NR_VFG_DML_RUNTIME", dmlDir.c_str());
    expect(!Controller::has_cuda_runtime_dlls(dmlDir.wstring()), "DML-only dir must not satisfy CUDA check");
    expect(Controller::has_dml_runtime_dlls(dmlDir.wstring()), "DML-only dir satisfies DML check");
    expect(Controller::find_dml_runtime_dir() == dmlDir.wstring(), "find_dml_runtime_dir discovers DML dir");
    {
        LaunchOptions opts{};
        opts.backend = Backend::NativeVfg;
        opts.multiplier = 3;
        opts.quality = Quality::MixedHighMed;
        opts.vfgPerfOptimized = 0; // AMD must force ON
        opts.vfgFlowResolution = 720;
        opts.fgSmooth = 1;
        opts.subtitleHold = 1;
        opts.dynamicHud = 1;
        opts.fgAntiFlicker = 1;
        opts.borderGuard = 1;
        opts.vfgBackoffMaxSec = 64;
        opts.adapterVendorId = amd_vendor_id;
        Controller ctrl(opts);
        const auto live = ctrl.live_settings();
        expect(live.multiplier == 3 && live.quality == static_cast<uint32_t>(Quality::MixedHighMed) &&
            live.vfgPerfOptimized == 1 && live.vfgFlowResolution == 720 &&
            live.fgSmooth == 1 && live.subtitleHold == 1 && live.dynamicHud == 1 &&
            live.fgAntiFlicker == 1 && live.borderGuard == 1 && live.vfgBackoffMaxSec == 64 &&
            std::wstring(live.dmlRuntimeDir) == dmlDir.wstring(),
            "AMD DML unlocks Quality=3 without CUDA DLLs and transports all v7 fields");
        ctrl.stop(true);
        expect(ctrl.await_exit_cleanup(2000), "AMD DML controller cleanup");
    }
    SetEnvironmentVariableW(L"OBS_NR_VFG_DML_RUNTIME", nullptr);
    fs::remove_all(dmlDir);
    fs::remove_all(emptyLocalApp);
    std::printf("PASS vfg_session_controller: runtime_less_1x + offer_shape_pq + amd_dml_quality3_unlock\n");
}

void runtime_version_order(const fs::path& scratch)
{
    const auto localApp = fs::absolute(scratch / L"veyra-localapp");
    const auto versions = localApp / L"Programs" / L"Veyra (NVIDIA)" / L"versions";
    const auto make_runtime = [&](const wchar_t* version, bool complete) {
        const auto dir = (versions / version / L"runtime" / L"nvidia-vfg").lexically_normal();
        fs::create_directories(dir);
        for (const wchar_t* dll : {L"NVVideoEffects.dll", L"NVCVImage.dll", L"nvVFXVideoFrameGeneration.dll",
                 L"nvngxruntime.dll", L"cudart64_12.dll"}) {
            std::ofstream(dir / dll) << "discovery only";
        }
        if (!complete) fs::remove(dir / L"cudart64_12.dll");
        return dir;
    };
    const auto older = make_runtime(L"2.2.1", true);
    const auto newer = make_runtime(L"2.10.0", true);
    make_runtime(L"2.9.9", false);
    SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", localApp.c_str());
    expect(Controller::find_runtime_dir() == newer.wstring(),
        "Veyra discovery sorts versions numerically and skips incomplete installs");
    std::printf("PASS vfg_session_controller: runtime_version_order 2.10.0 > 2.2.1 (incomplete 2.9.9 skipped)\n");
    fs::remove(newer / L"nvngxruntime.dll");
    expect(Controller::find_runtime_dir() == older.wstring(),
        "next complete Veyra version wins when the newest install lost its DLLs");
    fs::remove_all(localApp);
}

void fallback_live_settings_survive(const fs::path& exe, const fs::path& scratch)
{
    const auto localApp = fs::absolute(scratch / L"live-settings-localapp");
    fs::create_directories(localApp / L"obs-nr-native-filter");
    SetEnvironmentVariableW(L"LOCALAPPDATA", localApp.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", exe.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", (scratch / L"live-settings.log").c_str());
    LaunchOptions opts{};
    opts.backend = Backend::XeFg;
    opts.multiplier = 2;
    opts.xefgStabilityMask = 3;
    opts.sharedNvofEnabled = 1;
    opts.xessRuntimeDir = L"unused-xess";
    Controller ctrl(opts);
    ctrl.set_dedup_mode(5);
    ctrl.set_live_anchor(1);
    ctrl.set_dedup_mode(99); // invalid live input must not perturb the session
    const auto applied = ctrl.live_settings();
    expect(applied.dedupMode == 5 && applied.liveAnchor == 1 &&
        applied.xefgStabilityMask == 3 && applied.sharedNvofEnabled == 1 &&
        std::wstring(applied.xessRuntimeDir) == L"unused-xess",
        "live setters publish the XeFG launch contract to the running session");
    expect(ctrl.begin_async_fallback_relaunch(true), "simulated fallback relaunch begins");
    expect(ctrl.await_async_fallback_relaunch(8000), "simulated fallback relaunch settles");
    expect(ctrl.poll_async_fallback_relaunch() == RelaunchState::Ready, "simulated fallback relaunch reaches Ready");
    const auto recovered = ctrl.live_settings();
    expect(recovered.dedupMode == 5 && recovered.liveAnchor == 1 &&
        recovered.xefgStabilityMask == 3 && recovered.sharedNvofEnabled == 1 &&
        std::wstring(recovered.xessRuntimeDir).empty(),
        "dedupMode and liveAnchor survive the fallback relaunch; a 1x XeFG recovery clears the runtime path");
    std::printf("PASS vfg_session_controller: live_settings_survive_fallback dedup=5 anchor=1 "
        "stability=3 shared_nvof=1 runtime_cleared_by_1x (invalid dedup=99 ignored)\n");
    ctrl.stop(true);
    expect(ctrl.await_exit_cleanup(2000), "fallback live settings cleanup");
    fs::remove_all(localApp);
}

void xefg_stability_mask_transport(const fs::path& exe, const fs::path& scratch)
{
    const auto localApp = fs::absolute(scratch / L"xefg-mask-localapp");
    fs::create_directories(localApp / L"obs-nr-native-filter");
    SetEnvironmentVariableW(L"LOCALAPPDATA", localApp.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", exe.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG", (scratch / L"xefg-mask.log").c_str());
    {
        LaunchOptions opts{};
        opts.backend = Backend::XeFg;
        opts.multiplier = 2;
        opts.xessRuntimeDir = L"unused-xess";
        opts.xefgStabilityMask = xefg_mask_mfg_unlock | xefg_mask_extra_pacing;
        Controller ctrl(opts);
        const auto applied = ctrl.live_settings();
        expect(applied.xefgStabilityMask == 3, "XeFG option bits 0 and 1 reach the session header and view");
        expect(applied.xefgRequestMultiplier == 2, "launch request publishes xefgRequestMultiplier=2");
        expect(applied.xefgObserved == 0 && applied.xefgRequested == 0 && applied.xefgConfigured == 0 &&
            applied.xefgRefusalCode == 0, "XeFG telemetry starts unsampled");
        ctrl.set_multiplier(6);
        expect(ctrl.live_settings().xefgRequestMultiplier == 6, "set_multiplier publishes the live request");
        ctrl.set_multiplier(7);
        expect(ctrl.live_settings().xefgRequestMultiplier == 6, "an out-of-range live request is ignored");
        ctrl.stop(true);
        expect(ctrl.await_exit_cleanup(2000), "XeFG mask session cleanup");
    }
    {
        LaunchOptions opts{};
        opts.backend = Backend::NativeVfg;
        opts.multiplier = 1;
        opts.xefgStabilityMask = xefg_stability_mask_bits;
        Controller ctrl(opts);
        const auto applied = ctrl.live_settings();
        expect(applied.xefgStabilityMask == 0, "a backend other than XeFG forces the opt-in bits to 0");
        expect(applied.xefgRequestMultiplier == 0, "a backend other than XeFG publishes no XeFG request");
        ctrl.stop(true);
        expect(ctrl.await_exit_cleanup(2000), "non-XeFG mask session cleanup");
    }
    std::printf("PASS vfg_session_controller: xefg_mask transport xeFg_mask=3 request=2->6; native_mask=0 request=0\n");
    fs::remove_all(localApp);
}

void malformed_child(const fs::path& exe, const fs::path& log)
{
    const auto probe_reject = [&](const wchar_t* tag, auto mutate) {
        const auto caseLog = log.parent_path() / (std::wstring(L"malformed-") + tag + L".log");
        fs::remove(caseLog);
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        const Handle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(Session), nullptr)};
        auto* view = static_cast<Session*>(MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(Session)));
        expect(view != nullptr, "map malformed child session");
        *view = Session{};
        mutate(*view);
        UnmapViewOfFile(view);
        Handle parent;
        expect(DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &parent.value,
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0) != FALSE, "duplicate test parent");
        const auto num = [](HANDLE value) { return std::to_wstring(reinterpret_cast<uintptr_t>(value)); };
        auto cmd = L"\"" + exe.wstring() + L"\" " + num(parent.value) + L" " + num(mapping.value) + L" \"" +
            exe.parent_path().wstring() + L"\" \"" + caseLog.wstring() + L"\" off";
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION pi{};
        expect(CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, exe.parent_path().c_str(), &startup, &pi) != FALSE, "launch malformed session fixture");
        const Handle process{pi.hProcess}, thread{pi.hThread};
        const bool exited = WaitForSingleObject(process.value, 3000) == WAIT_OBJECT_0;
        if (!exited) TerminateProcess(process.value, 5);
        DWORD code{};
        expect(exited && GetExitCodeProcess(process.value, &code) && code != 0, "malformed child must exit promptly");
        std::ifstream stream(caseLog);
        const std::string text{std::istreambuf_iterator<char>(stream), {}};
        expect(text.find("event=error message=unsupported_session_version") != std::string::npos &&
            text.find("event=initialized ") == std::string::npos, "malformed child rejects before backend init");
    };
    probe_reject(L"v99", [](Session& s) { s.sessionVersion = 99; });
    probe_reject(L"v6", [](Session& s) { s.sessionVersion = 6; });
    probe_reject(L"tail", [](Session& s) { s.reservedProviderTail[7] = 1; });
}

void cancel_io_contract(const fs::path& scratch)
{
    const std::string bigPayload(262144, 'X');

    // 1a. Normal mode: overlapped WriteFile hits ERROR_IO_PENDING, CancelIoEx cancels it with ERROR_OPERATION_ABORTED.
    {
        const auto pipeName = std::wstring(LR"(\\.\pipe\obs-nr-ctrl-cancel-a-)") + std::to_wstring(GetCurrentProcessId());
        const Handle pipe{CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_WAIT, 1, 64, 64, 0, nullptr)};
        expect(pipe.value != INVALID_HANDLE_VALUE, "create controller cancel pipe 1a");
        const Handle stopPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle connectedPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        std::thread server([&] {
            if (ConnectNamedPipe(pipe.value, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                SetEvent(connectedPipe.value);
                WaitForSingleObject(stopPipe.value, INFINITE);
            }
        });
        struct ServerJoin {
            HANDLE stop; HANDLE p; std::thread& t;
            ~ServerJoin() { SetEvent(stop); CancelIoEx(p, nullptr); DisconnectNamedPipe(p); if (t.joinable()) t.join(); }
        } serverGuard{stopPipe.value, pipe.value, server};
        Sleep(20);
        const auto t0 = clock_ns();
        const auto ioRes = nr::fg::vfg::detail::write_event_bounded(pipeName, bigPayload, 50);
        const auto elapsedMs = (clock_ns() - t0) / 1'000'000ULL;
        expect(WaitForSingleObject(connectedPipe.value, 1000) == WAIT_OBJECT_0, "server pipe 1a connected");
        expect(ioRes.opened && ioRes.pended && ioRes.cancelled && ioRes.aborted &&
            !ioRes.deferredToPool && !ioRes.timedOut,
            "1a: overlapped write must hit ERROR_IO_PENDING and complete via CancelIoEx with ERROR_OPERATION_ABORTED");
        expect(elapsedMs < 600, "1a: bounded overlapped write must return promptly");
    }

    // 1b. Delayed completion past cancel grace: PendingIoWrite + module stay retained in TP_WAIT until kernel completion.
    {
        const auto pipeName = std::wstring(LR"(\\.\pipe\obs-nr-ctrl-cancel-b-)") + std::to_wstring(GetCurrentProcessId());
        const Handle pipe{CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_WAIT, 1, 64, 64, 0, nullptr)};
        expect(pipe.value != INVALID_HANDLE_VALUE, "create controller cancel pipe 1b");
        const Handle stopPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle connectedPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle reapedEvent{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        expect(stopPipe.value && connectedPipe.value && reapedEvent.value, "create 1b events");
        std::thread server([&] {
            if (ConnectNamedPipe(pipe.value, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                SetEvent(connectedPipe.value);
                WaitForSingleObject(stopPipe.value, INFINITE);
            }
        });
        struct ServerJoin {
            HANDLE stop; HANDLE p; std::thread& t;
            ~ServerJoin() { SetEvent(stop); CancelIoEx(p, nullptr); DisconnectNamedPipe(p); if (t.joinable()) t.join(); }
        } serverGuard{stopPipe.value, pipe.value, server};
        Sleep(20);
        const auto t0 = clock_ns();
        const nr::fg::vfg::detail::WriteTestHooks hooks{reapedEvent.value, nullptr, false, true};
        const auto ioRes = nr::fg::vfg::detail::write_event_bounded(pipeName, bigPayload, 50, &hooks);
        const auto elapsedMs = (clock_ns() - t0) / 1'000'000ULL;
        expect(WaitForSingleObject(connectedPipe.value, 1000) == WAIT_OBJECT_0, "server pipe 1b connected");
        expect(ioRes.opened && ioRes.pended && !ioRes.cancelled && ioRes.deferredToPool && !ioRes.timedOut,
            "1b: delayed pending write past grace must hand off to TP_WAIT without claiming CancelIoEx");
        expect(elapsedMs < 600, "1b: caller must return bounded without waiting for kernel completion");
        expect(WaitForSingleObject(reapedEvent.value, 30) == WAIT_TIMEOUT,
            "1b: PendingIoWrite must stay retained while kernel WriteFile has not completed");
        SetEvent(stopPipe.value);
        CancelIoEx(pipe.value, nullptr);
        DisconnectNamedPipe(pipe.value);
        server.join();
        expect(WaitForSingleObject(reapedEvent.value, 2000) == WAIT_OBJECT_0,
            "1b: TP_WAIT callback must reap PendingIoWrite after kernel I/O completes");
    }

    // 1c. Forced threadpool-prep failure on a LIVE, OPENABLE pipe server must never call CreateFileW.
    {
        const auto pipeName = std::wstring(LR"(\\.\pipe\obs-nr-ctrl-cancel-c-)") + std::to_wstring(GetCurrentProcessId());
        const Handle pipe{CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_WAIT, 2, 64, 64, 0, nullptr)};
        expect(pipe.value != INVALID_HANDLE_VALUE, "create controller cancel pipe 1c");
        const Handle stopPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle connectedPipe{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle connOvEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        expect(stopPipe.value && connectedPipe.value && connOvEv.value, "create 1c events");
        std::thread server([&] {
            OVERLAPPED ov{};
            ov.hEvent = connOvEv.value;
            if (!ConnectNamedPipe(pipe.value, &ov)) {
                const auto err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    const HANDLE waits[2]{connOvEv.value, stopPipe.value};
                    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) return;
                } else if (err != ERROR_PIPE_CONNECTED) {
                    return;
                }
            }
            SetEvent(connectedPipe.value);
            WaitForSingleObject(stopPipe.value, INFINITE);
        });
        struct ServerJoin {
            HANDLE stop; HANDLE p; std::thread& t;
            ~ServerJoin() { SetEvent(stop); CancelIoEx(p, nullptr); DisconnectNamedPipe(p); if (t.joinable()) t.join(); }
        } serverGuard{stopPipe.value, pipe.value, server};
        Sleep(20);
        const nr::fg::vfg::detail::WriteTestHooks failHooks{nullptr, nullptr, true, false};
        const auto tFail0 = clock_ns();
        const auto failRes = nr::fg::vfg::detail::write_event_bounded(pipeName, "small", 50, &failHooks);
        const auto failMs = (clock_ns() - tFail0) / 1'000'000ULL;
        expect(!failRes.opened && !failRes.pended && !failRes.deferredToPool && !failRes.timedOut && failMs < 50,
            "1c: threadpool preparation failure must return bounded");
        expect(WaitForSingleObject(connectedPipe.value, 60) == WAIT_TIMEOUT,
            "1c: live pipe server must NOT be connected when threadpool prep fails");
        // Control on the exact same live pipe server: failPoolPrep=false connects and writes cleanly.
        const auto ctrlRes = nr::fg::vfg::detail::write_event_bounded(pipeName, bigPayload, 50);
        expect(WaitForSingleObject(connectedPipe.value, 1000) == WAIT_OBJECT_0,
            "1c control: same live pipe server must connect when prep succeeds");
        expect(ctrlRes.opened && ctrlRes.pended && ctrlRes.cancelled && ctrlRes.aborted,
            "1c control: live pipe write succeeds up to ERROR_IO_PENDING/CancelIoEx");
    }

    // 1d. Stalled diagnostic open/write in TP_WORK must NOT block write_event_bounded, Controller cleanup, destruction, or reopen.
    // Also verify zero OS handle leaks across repeated normal diagnostic writes.
    {
        const auto diagLog = scratch / L"ctrl-diag-stall.log";
        fs::remove(diagLog);
        const Handle stallEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        const Handle reapEv{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        expect(stallEv.value && reapEv.value, "create 1d direct stall events");
        struct StallSignalGuard {
            HANDLE ev{};
            ~StallSignalGuard() { if (ev) SetEvent(ev); }
        } stallGuard{stallEv.value};
        const nr::fg::vfg::detail::WriteTestHooks stallHooks{reapEv.value, stallEv.value, false, false};
        const auto t0 = clock_ns();
        const auto st = nr::fg::vfg::detail::write_event_bounded(diagLog.wstring(), "event=direct_stall_probe\n", 50, &stallHooks);
        const auto callMs = (clock_ns() - t0) / 1'000'000ULL;
        expect(st.timedOut && callMs < 500, "1d direct: stalled open/write returns bounded with timedOut=true");
        expect(WaitForSingleObject(reapEv.value, 20) == WAIT_TIMEOUT,
            "1d direct: TP_WORK retains state until stalled open/write completes");
        SetEvent(stallEv.value);
        expect(WaitForSingleObject(reapEv.value, 2000) == WAIT_OBJECT_0,
            "1d direct: TP_WORK completes and signals reaped after stall clears");
        const auto txt = [&] { std::ifstream s(diagLog); return std::string(std::istreambuf_iterator<char>(s), {}); }();
        expect(txt.find("event=direct_stall_probe") != std::string::npos,
            "1d direct: deferred write wrote payload once stall cleared");

        // Repeated normal diagnostic writes must not leak file/event/threadpool handles.
        DWORD handlesBeforeLoop = 0, handlesAfterLoop = 0;
        expect(GetProcessHandleCount(GetCurrentProcess(), &handlesBeforeLoop) != FALSE, "query handles before normal loop");
        for (int i = 0; i < 16; ++i) {
            const Handle loopReap{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
            const nr::fg::vfg::detail::WriteTestHooks loopHooks{loopReap.value, nullptr, false, false};
            const auto ws = nr::fg::vfg::detail::write_event_bounded(diagLog.wstring(), "event=handle_leak_probe\n", 150, &loopHooks);
            expect(ws.opened && !ws.timedOut && !ws.deferredToPool, "normal write succeeds cleanly");
            expect(WaitForSingleObject(loopReap.value, 1000) == WAIT_OBJECT_0, "normal write reaps handles");
        }
        Sleep(30);
        expect(GetProcessHandleCount(GetCurrentProcess(), &handlesAfterLoop) != FALSE, "query handles after normal loop");
        expect(handlesAfterLoop <= handlesBeforeLoop + 2,
            "repeated diagnostic write_event_bounded calls must not leak OS handles");
    }

}

}

int wmain(int argc, wchar_t** argv)
{
    try {
        expect(argc == 3, "arguments: presenter scratch");
        const fs::path exe(argv[1]), scratch = fs::path(argv[2]) / std::to_wstring(GetCurrentProcessId());
        fs::create_directories(scratch);
        const auto log = scratch / L"malformed-session.log";
        fs::remove(log);
        check_header();
        SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER", (scratch / L"must-not-run.exe").c_str());
        reject_parent_options();
        runtime_version_order(scratch);
        runtime_less_and_amd_dml_contract(exe, scratch);
        malformed_child(exe, log);
        cancel_io_contract(scratch);
        fallback_live_settings_survive(exe, scratch);
        xefg_stability_mask_transport(exe, scratch);
        std::puts("PASS vfg_session_controller: v7 defaults, malformed header/v6/tail and paths, parent and child admission, "
            "numeric runtime order, runtime-less 1x + offer shape + AMD DML unlock, overlapped cancel contract, "
            "live dedup/anchor/XeFG across fallback, XeFG opt-in mask transport");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_session_controller: %s\n", e.what());
        return 1;
    }
}
