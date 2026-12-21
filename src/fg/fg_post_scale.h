// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../nr_contract.h"

namespace nr::fg::ipc {
// A per-picture setting, never a property of a motion pair or IPC allocation.
// mode: 0 disabled, 1/2 request 1440p/4K canvas, 3 native. The final raster
// always targets the actual swapchain, without a second monitor resize.
struct PostScale {
    uint32_t mode{}, backend{}, strength{}, model{}, deblurQuality{}, deblurStrength{};
    bool compare{}, smart{};
    bool operator==(const PostScale&) const = default;

    constexpr bool use_nis() const { return mode && backend == 2 && strength; }
    constexpr uint32_t cas() const {
        if (!mode || !strength || backend == 2 || backend == 3) return 0;
        return backend == 4 ? deblurStrength : strength;
    }
    constexpr const char* route() const {
        return !mode ? "off" : use_nis() ? "NIS" : cas() ? "Lanczos2+CAS" : "Lanczos2";
    }
    constexpr bool valid() const {
        return mode ? mode <= 3 && backend <= 4 && strength <= 100 && model <= 2 &&
            (!deblurQuality || (deblurQuality >= 12 && deblurQuality <= 15)) && deblurStrength <= 100
            : *this == PostScale{};
    }
    constexpr uint64_t pack() const {
        return mode ? 0x5000000000000000ull | mode | (backend << 2) | (strength << 5) |
            (model << 12) | (deblurQuality << 14) | (deblurStrength << 18) |
            (uint32_t(compare) << 25) | (uint32_t(smart) << 26) : 0;
    }
    static constexpr PostScale unpack(uint64_t word) {
        const auto v = uint32_t(word);
        return {v & 3, (v >> 2) & 7, (v >> 5) & 127, (v >> 12) & 3,
            (v >> 14) & 15, (v >> 18) & 127, bool(v & (1u << 25)), bool(v & (1u << 26))};
    }
};
struct CapturePlan {
    Extent work;
    PostScale post;
};
constexpr CapturePlan capture_plan(uint32_t runningMultiplier, Extent source, Extent canvas, PostScale scale) {
    return runningMultiplier > 1 && scale.mode ? CapturePlan{source, scale} : CapturePlan{canvas, {}};
}
}
