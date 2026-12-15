// SPDX-License-Identifier: GPL-3.0-only
#include "drs_smooth_motion.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwctype>

namespace nr::fg::vfg {
namespace {
namespace fs = std::filesystem;

constexpr uint32_t kIdCreateSession = 0x0694D52Eu;
constexpr uint32_t kIdDestroySession = 0xDAD9CFF8u;
constexpr uint32_t kIdLoadSettings = 0x375DBD6Bu;
constexpr uint32_t kIdSaveSettings = 0xFCBC7E14u;
constexpr uint32_t kIdCreateProfile = 0xCC176068u;
constexpr uint32_t kIdFindProfileByName = 0x7E4A9A0Bu;
constexpr uint32_t kIdDeleteProfile = 0x17093206u;
constexpr uint32_t kIdCreateApplication = 0x4347A9DEu;
constexpr uint32_t kIdFindApplicationByName = 0xEEE566B2u;
constexpr uint32_t kIdDeleteApplication = 0x2C694BC6u;
constexpr uint32_t kIdGetSetting = 0x73BF8338u;
constexpr uint32_t kIdSetSetting = 0x577DD202u;
constexpr uint32_t kIdDeleteProfileSetting = 0xE4A26362u;

using NvSession = void*;
using NvProfile = void*;
constexpr size_t kNvStringMax = 2048;

#pragma pack(push, 8)
struct NvDrsSetting {
    uint32_t version;
    uint16_t settingName[kNvStringMax];
    uint32_t settingId;
    uint32_t settingType; // 0 = DWORD
    uint32_t settingLocation;
    uint32_t isCurrentPredefined;
    uint32_t isPredefinedValid;
    uint32_t u32PredefinedValue;
    uint8_t predefinedExtra[4096];
    uint32_t u32CurrentValue;
    uint8_t currentExtra[4096];
};

struct NvDrsProfile {
    uint32_t version;
    uint16_t profileName[kNvStringMax];
    uint32_t gpuSupport;
    uint32_t isPredefined;
    uint32_t numOfApps;
    uint32_t numOfSettings;
};

struct NvDrsApplication {
    uint32_t version;
    uint32_t isPredefined;
    uint16_t appName[kNvStringMax];
    uint16_t userFriendlyName[kNvStringMax];
    uint16_t launcher[kNvStringMax];
    uint16_t fileInFolder[kNvStringMax];
    uint32_t flags;
};
#pragma pack(pop)

void copy_utf16(uint16_t* dst, std::wstring_view src) noexcept
{
    std::memset(dst, 0, kNvStringMax * sizeof(uint16_t));
    const size_t n = std::min(src.size(), kNvStringMax - 1);
    for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint16_t>(src[i]);
}

std::wstring lower_w(std::wstring s)
{
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

constexpr wchar_t kIsolatedProfileName[] = L"OBS_NR_Isolated_VFG_Smoke";
} // namespace

struct DrsSmoothMotion::Api {
    HMODULE nvapi{};
    int(__cdecl* createSession)(NvSession*){};
    int(__cdecl* destroySession)(NvSession){};
    int(__cdecl* loadSettings)(NvSession){};
    int(__cdecl* saveSettings)(NvSession){};
    int(__cdecl* createProfile)(NvSession, NvDrsProfile*, NvProfile*){};
    int(__cdecl* findProfileByName)(NvSession, uint16_t*, NvProfile*){};
    int(__cdecl* deleteProfile)(NvSession, NvProfile){};
    int(__cdecl* createApplication)(NvSession, NvProfile, NvDrsApplication*){};
    int(__cdecl* findApplicationByName)(NvSession, uint16_t*, NvProfile*, NvDrsApplication*){};
    int(__cdecl* deleteApplication)(NvSession, NvProfile, uint16_t*){};
    int(__cdecl* getSetting)(NvSession, NvProfile, uint32_t, NvDrsSetting*){};
    int(__cdecl* setSetting)(NvSession, NvProfile, NvDrsSetting*){};
    int(__cdecl* deleteProfileSetting)(NvSession, NvProfile, uint32_t){};
    bool ok{};
};

const char* drs_verdict_name(DrsVerdict v) noexcept
{
    switch (v) {
    case DrsVerdict::Inconclusive: return "INCONCLUSIVE";
    case DrsVerdict::NotObserved: return "NOT_OBSERVED";
    case DrsVerdict::Observed: return "OBSERVED";
    case DrsVerdict::RolledBackClean: return "ROLLED_BACK_CLEAN";
    }
    return "INCONCLUSIVE";
}

DrsVerdict evaluate_drs_verdict(const DrsExperimentInput& in) noexcept
{
    if (!in.preflightOk || !in.writeSucceeded || !in.requeryMatched || !in.liveRemainedClean ||
        !in.controlGeneratedObserved || !in.coldRelaunchesCompleted || !in.scanoutAvailable ||
        !in.rollbackClean) {
        return DrsVerdict::Inconclusive;
    }
    return in.experimentalGeneratedObserved ? DrsVerdict::Observed : DrsVerdict::NotObserved;
}

DrsSmoothMotion::DrsSmoothMotion() noexcept : api_(new Api{})
{
    api_->nvapi = LoadLibraryW(L"nvapi64.dll");
    if (!api_->nvapi) return;
    using QueryFn = void*(__cdecl*)(uint32_t);
    auto query = reinterpret_cast<QueryFn>(GetProcAddress(api_->nvapi, "nvapi_QueryInterface"));
    if (!query) return;
    auto grab = [&](uint32_t id, auto& fn) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(query(id));
        return fn != nullptr;
    };
    api_->ok =
        grab(kIdCreateSession, api_->createSession) &&
        grab(kIdDestroySession, api_->destroySession) &&
        grab(kIdLoadSettings, api_->loadSettings) &&
        grab(kIdSaveSettings, api_->saveSettings) &&
        grab(kIdCreateProfile, api_->createProfile) &&
        grab(kIdFindProfileByName, api_->findProfileByName) &&
        grab(kIdDeleteProfile, api_->deleteProfile) &&
        grab(kIdCreateApplication, api_->createApplication) &&
        grab(kIdFindApplicationByName, api_->findApplicationByName) &&
        grab(kIdDeleteApplication, api_->deleteApplication) &&
        grab(kIdGetSetting, api_->getSetting) &&
        grab(kIdSetSetting, api_->setSetting) &&
        grab(kIdDeleteProfileSetting, api_->deleteProfileSetting);
}

DrsSmoothMotion::~DrsSmoothMotion()
{
    if (api_) {
        if (api_->nvapi) FreeLibrary(api_->nvapi);
        delete api_;
        api_ = nullptr;
    }
}

bool DrsSmoothMotion::is_isolated_presenter_path(const fs::path& targetExe) noexcept
{
    if (targetExe.empty()) return false;
    const std::wstring norm = lower_w(targetExe.lexically_normal().wstring());
    if (norm.find(L"obs64.exe") != std::wstring::npos) return false;
    if (norm.find(L"\\program files\\obs-studio") != std::wstring::npos) return false;
    return lower_w(targetExe.filename().wstring()) == L"obs-nr-fg-presenter.exe";
}

DrsPreflightResult DrsSmoothMotion::preflight_zero_write(const fs::path& isolatedExe,
    const fs::path& liveObsExe)
{
    DrsPreflightResult res{};
    res.nvapiLoaded = (api_ && api_->nvapi != nullptr);
    res.targetIsolated = is_isolated_presenter_path(isolatedExe);
    res.liveTargetUntouched = (lower_w(liveObsExe.filename().wstring()) == L"obs64.exe");
    if (!res.nvapiLoaded || !api_->ok) {
        res.reason = "nvapi_drs_unavailable";
        return res;
    }
    if (!res.targetIsolated) {
        res.reason = "target_not_isolated_presenter";
        return res;
    }

    NvSession session{};
    if (api_->createSession(&session) != 0 || !session) {
        res.reason = "drs_create_session_failed";
        return res;
    }
    res.drsSessionOpened = true;
    const int loadSt = api_->loadSettings(session);
    if (loadSt != 0) {
        (void)api_->destroySession(session);
        res.reason = "drs_load_settings_failed";
        return res;
    }

    // Read-only probe: check whether driver exposes global base profile query for 0xB0CC0875 / 0xB0D384C0.
    NvProfile prof{};
    uint16_t baseName[kNvStringMax]{};
    copy_utf16(baseName, L"Base Profile");
    if (api_->findProfileByName(session, baseName, &prof) == 0 && prof) {
        NvDrsSetting sEnable{};
        sEnable.version = static_cast<uint32_t>(sizeof(NvDrsSetting)) | (1u << 16);
        const int st = api_->getSetting(session, prof, kDrsSmoothMotionEnableId, &sEnable);
        NvDrsSetting sFlag{};
        sFlag.version = static_cast<uint32_t>(sizeof(NvDrsSetting)) | (1u << 16);
        const int st2 = api_->getSetting(session, prof, kDrsSmoothMotionFlagId, &sFlag);
        res.settingSupported = (st == 0 || st2 == 0);
    }
    res.reason = res.settingSupported ? "ok" : "setting_id_unsupported_zero_write_inconclusive";
    (void)api_->destroySession(session);
    return res;
}

bool DrsSmoothMotion::query_snapshot(const fs::path& isolatedExe, const fs::path& liveObsExe,
    DrsStateSnapshot& out, std::string& error)
{
    out = {};
    if (!api_ || !api_->ok) {
        error = "nvapi_drs_unavailable";
        return false;
    }
    NvSession session{};
    if (api_->createSession(&session) != 0 || !session) {
        error = "drs_create_session_failed";
        return false;
    }
    if (api_->loadSettings(session) != 0) {
        (void)api_->destroySession(session);
        error = "drs_load_settings_failed";
        return false;
    }
    out.sessionOk = true;
    uint16_t isoName[kNvStringMax]{};
    copy_utf16(isoName, isolatedExe.filename().wstring());
    NvProfile prof{};
    NvDrsApplication app{};
    app.version = static_cast<uint32_t>(sizeof(NvDrsApplication)) | (4u << 16);
    if (api_->findApplicationByName(session, isoName, &prof, &app) == 0 && prof) {
        out.isolatedAppPresent = true;
        NvDrsSetting sEnable{};
        sEnable.version = static_cast<uint32_t>(sizeof(NvDrsSetting)) | (1u << 16);
        if (api_->getSetting(session, prof, kDrsSmoothMotionEnableId, &sEnable) == 0) {
            out.hasEnableSetting = true;
            out.enableValue = sEnable.u32CurrentValue;
        }
        NvDrsSetting sFlag{};
        sFlag.version = static_cast<uint32_t>(sizeof(NvDrsSetting)) | (1u << 16);
        if (api_->getSetting(session, prof, kDrsSmoothMotionFlagId, &sFlag) == 0) {
            out.hasFlagSetting = true;
            out.flagValue = sFlag.u32CurrentValue;
        }
    }
    uint16_t liveName[kNvStringMax]{};
    copy_utf16(liveName, liveObsExe.filename().wstring());
    NvProfile liveProf{};
    NvDrsApplication liveApp{};
    liveApp.version = static_cast<uint32_t>(sizeof(NvDrsApplication)) | (4u << 16);
    if (api_->findApplicationByName(session, liveName, &liveProf, &liveApp) == 0 && liveProf) {
        out.liveAppPresent = true;
    }
    (void)api_->destroySession(session);
    return true;
}

bool DrsSmoothMotion::apply_isolated(const fs::path& isolatedExe, bool enable,
    bool& partialWrite, std::string& error)
{
    partialWrite = false;
    if (!is_isolated_presenter_path(isolatedExe)) {
        error = "refusing_non_isolated_target";
        return false;
    }
    if (!api_ || !api_->ok) {
        error = "nvapi_drs_unavailable";
        return false;
    }
    NvSession session{};
    if (api_->createSession(&session) != 0 || !session) {
        error = "drs_create_session_failed";
        return false;
    }
    auto closeSession = [&] { (void)api_->destroySession(session); };
    if (api_->loadSettings(session) != 0) {
        closeSession();
        error = "drs_load_settings_failed";
        return false;
    }
    uint16_t profName[kNvStringMax]{};
    copy_utf16(profName, kIsolatedProfileName);
    NvProfile prof{};
    if (api_->findProfileByName(session, profName, &prof) != 0 || !prof) {
        NvDrsProfile np{};
        np.version = static_cast<uint32_t>(sizeof(NvDrsProfile)) | (1u << 16);
        copy_utf16(np.profileName, kIsolatedProfileName);
        if (api_->createProfile(session, &np, &prof) != 0 || !prof) {
            closeSession();
            error = "drs_create_profile_failed";
            return false;
        }
        partialWrite = true;
    }
    NvDrsApplication app{};
    app.version = static_cast<uint32_t>(sizeof(NvDrsApplication)) | (4u << 16);
    copy_utf16(app.appName, isolatedExe.wstring());
    copy_utf16(app.userFriendlyName, L"OBS NR Isolated FG Presenter");
    if (api_->createApplication(session, prof, &app) != 0) {
        error = "drs_create_application_failed";
        closeSession();
        return false;
    }
    partialWrite = true;

    NvDrsSetting sEnable{};
    sEnable.version = static_cast<uint32_t>(sizeof(NvDrsSetting)) | (1u << 16);
    sEnable.settingId = kDrsSmoothMotionEnableId;
    sEnable.u32CurrentValue = enable ? 1u : 0u;
    if (api_->setSetting(session, prof, &sEnable) != 0 || api_->saveSettings(session) != 0) {
        error = "drs_set_or_save_failed";
        closeSession();
        return false;
    }
    partialWrite = false;
    closeSession();
    return true;
}

bool DrsSmoothMotion::rollback_and_verify_clean(const fs::path& isolatedExe,
    const fs::path& liveObsExe, const DrsStateSnapshot& baseline, std::string& error)
{
    if (!api_ || !api_->ok) {
        error = "nvapi_drs_unavailable";
        return false;
    }
    NvSession session{};
    if (api_->createSession(&session) != 0 || !session) {
        error = "drs_create_session_failed";
        return false;
    }
    (void)api_->loadSettings(session);
    uint16_t profName[kNvStringMax]{};
    copy_utf16(profName, kIsolatedProfileName);
    NvProfile prof{};
    if (api_->findProfileByName(session, profName, &prof) == 0 && prof) {
        (void)api_->deleteProfile(session, prof);
        (void)api_->saveSettings(session);
    }
    (void)api_->destroySession(session);

    DrsStateSnapshot after{};
    if (!query_snapshot(isolatedExe, liveObsExe, after, error)) return false;
    if (!(after == baseline)) {
        error = "drs_rollback_mismatch";
        return false;
    }
    return true;
}

} // namespace nr::fg::vfg
