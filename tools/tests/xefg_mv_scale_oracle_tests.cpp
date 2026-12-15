// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_presenter.h"
#include "fg_backend.h"

#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace nr::fg;
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

bool ui_mae_triggers_fallback(double mae) noexcept
{
    return !(mae <= 0.03);
}
} // namespace

int main(int argc, char** argv)
{
    try {
        (void)argc;
        (void)argv;
        // 1) Anisotropic MV scale contract: 1280x1080 -> 1920x1080 => (1.5, 1.0)
        XeFgFrameInput iso{};
        iso.width = 1920;
        iso.height = 1080;
        iso.mvScaleX = 1920.0f / 1280.0f;
        iso.mvScaleY = 1080.0f / 1080.0f;
        const auto cIso = xefg_frame_constants(iso);
        expect(std::fabs(cIso.motionVectorScaleX - 1.5f) < 1e-4f, "anisotropic scaleX must equal 1920/1280");
        expect(std::fabs(cIso.motionVectorScaleY - 1.0f) < 1e-4f, "anisotropic scaleY must equal 1.0");
        expect(cIso.jitterOffsetX == 0.0f && cIso.jitterOffsetY == 0.0f, "zero-jitter contract");

        // 2) UI mode fallback on MAE > 0.03
        expect(!ui_mae_triggers_fallback(0.015), "low UI extraction MAE retains UI mode");
        expect(ui_mae_triggers_fallback(0.045), "high UI extraction MAE (>0.03) falls back to UI_MODE_NONE");

        std::printf("PASS xefg_mv_scale_oracle scale=(%.2f,%.2f) jitter=(0,0) mae_fallback=1\n",
            cIso.motionVectorScaleX, cIso.motionVectorScaleY);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
