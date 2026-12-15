// SPDX-License-Identifier: GPL-3.0-only
#include "drs_smooth_motion.h"

#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const fs::path isolatedExe = argc >= 2
            ? fs::path(argv[1])
            : fs::path("build-v038/Release/obs-nr-fg-presenter.exe");

        DrsSmoothMotion drs;

        // 1) Non-isolated target refusal (global / obs64.exe / live install dir)
        expect(!drs.is_isolated_presenter_path(""), "empty path must be rejected");
        expect(!drs.is_isolated_presenter_path("C:/Program Files/obs-studio/bin/64bit/obs64.exe"),
            "obs64.exe must be rejected");
        expect(!drs.is_isolated_presenter_path("C:/Program Files/obs-studio/bin/64bit/obs-nr-fg-presenter.exe"),
            "live OBS install exe must be rejected");
        expect(drs.is_isolated_presenter_path(isolatedExe), "isolated worktree presenter must be accepted");

        // 2) Zero-write preflight check against NVAPI DRS
        const auto pre = drs.preflight_zero_write(isolatedExe);
        expect(pre.writesPerformed == 0, "preflight must perform zero DRS writes");
        expect(pre.targetIsolated && pre.liveTargetUntouched, "target isolation check");

        // 3) Verdict state machine enforcement: never claim NOT_OBSERVED on failure/blind capture
        DrsExperimentInput partialFail{};
        partialFail.preflightOk = true;
        partialFail.writeSucceeded = false;
        partialFail.requeryMatched = false;
        partialFail.liveRemainedClean = true;
        partialFail.controlGeneratedObserved = false;
        partialFail.coldRelaunchesCompleted = false;
        partialFail.scanoutAvailable = false;
        partialFail.rollbackClean = true;
        expect(evaluate_drs_verdict(partialFail) == DrsVerdict::Inconclusive,
            "partial write / unconfirmed control must yield INCONCLUSIVE, never NOT_OBSERVED");

        DrsExperimentInput fullControlNoGen = partialFail;
        fullControlNoGen.writeSucceeded = true;
        fullControlNoGen.requeryMatched = true;
        fullControlNoGen.controlGeneratedObserved = true;
        fullControlNoGen.coldRelaunchesCompleted = true;
        fullControlNoGen.scanoutAvailable = true;
        fullControlNoGen.experimentalGeneratedObserved = false;
        expect(evaluate_drs_verdict(fullControlNoGen) == DrsVerdict::NotObserved,
            "NOT_OBSERVED allowed only when control observed, requery & cold relaunch & verify-clean succeeded");

        DrsStateSnapshot baseline{};
        std::string err;
        if (pre.nvapiLoaded) {
            expect(drs.query_snapshot(isolatedExe, L"obs64.exe", baseline, err), err.c_str());
            expect(drs.rollback_and_verify_clean(isolatedExe, L"obs64.exe", baseline, err),
                ("verify-clean failed: " + err).c_str());
        }

        std::printf("PASS drs_smooth_motion nvapi=%d session=%d supported=%d writes=%u verdict=%s\n",
            pre.nvapiLoaded ? 1 : 0, pre.drsSessionOpened ? 1 : 0, pre.settingSupported ? 1 : 0,
            pre.writesPerformed, drs_verdict_name(DrsVerdict::Inconclusive));
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
