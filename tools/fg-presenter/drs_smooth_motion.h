// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace nr::fg::vfg {

inline constexpr uint32_t kDrsSmoothMotionEnableId = 0xB0CC0875u;
inline constexpr uint32_t kDrsSmoothMotionFlagId = 0xB0D384C0u;

enum class DrsVerdict {
    Inconclusive,
    NotObserved,
    Observed,
    RolledBackClean,
};

const char* drs_verdict_name(DrsVerdict v) noexcept;

struct DrsPreflightResult {
    bool nvapiLoaded{};
    bool drsSessionOpened{};
    bool targetIsolated{};
    bool liveTargetUntouched{};
    bool settingSupported{};
    uint32_t writesPerformed{};
    std::string reason;
};

struct DrsStateSnapshot {
    bool sessionOk{};
    bool isolatedAppPresent{};
    bool liveAppPresent{};
    bool hasEnableSetting{};
    uint32_t enableValue{};
    bool hasFlagSetting{};
    uint32_t flagValue{};
    bool operator==(const DrsStateSnapshot&) const = default;
};

struct DrsExperimentInput {
    bool preflightOk{};
    bool writeSucceeded{};
    bool requeryMatched{};
    bool liveRemainedClean{};
    bool controlGeneratedObserved{};
    bool coldRelaunchesCompleted{};
    bool experimentalGeneratedObserved{};
    bool scanoutAvailable{};
    bool rollbackClean{};
};

[[nodiscard]] DrsVerdict evaluate_drs_verdict(const DrsExperimentInput& in) noexcept;

class DrsSmoothMotion final {
    struct Api;
    Api* api_{};
public:
    DrsSmoothMotion() noexcept;
    ~DrsSmoothMotion();
    DrsSmoothMotion(const DrsSmoothMotion&) = delete;
    DrsSmoothMotion& operator=(const DrsSmoothMotion&) = delete;

    [[nodiscard]] bool is_isolated_presenter_path(const std::filesystem::path& targetExe) noexcept;
    [[nodiscard]] DrsPreflightResult preflight_zero_write(const std::filesystem::path& isolatedExe,
        const std::filesystem::path& liveObsExe = L"obs64.exe");
    [[nodiscard]] bool query_snapshot(const std::filesystem::path& isolatedExe,
        const std::filesystem::path& liveObsExe, DrsStateSnapshot& out, std::string& error);
    [[nodiscard]] bool apply_isolated(const std::filesystem::path& isolatedExe, bool enable,
        bool& partialWrite, std::string& error);
    [[nodiscard]] bool rollback_and_verify_clean(const std::filesystem::path& isolatedExe,
        const std::filesystem::path& liveObsExe, const DrsStateSnapshot& baseline, std::string& error);
};

} // namespace nr::fg::vfg
