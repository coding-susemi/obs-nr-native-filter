// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "interop.h"
#include <filesystem>

namespace nr::obs_upscale {
struct Deblur {
    Extent input, output;
    unsigned quality = 15;
    float modelStrength = 1.f;
    bool valid() const {
        return input == output && input.width && input.height && input.width <= 16384 && input.height <= 16384 &&
               quality >= 12 && quality <= 15 && std::isfinite(modelStrength);
    }
};
class DeblurBudget {
    unsigned slow = 0;
public:
    void observe(bool overBudget) { slow = overBudget ? std::min(5u,slow+1) : 0; }
    unsigned select(unsigned requested) const { return requested == 15 && slow > 4 ? 13 : requested; }
};
struct VsrPaths { std::filesystem::path dll, cache, shaders; };
enum class DeblurResult { Rejected, Cas, VideoSr };
// One worker and one bridge per generation. Bridge owns D3D11 capture, NT handles,
// fences and D3D11 output leases. Submit only when the preceding worker fence retired.
class ObsUpscaleVsr {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    ObsUpscaleVsr(ID3D12Device*, Deblur, const VsrPaths&);
    ~ObsUpscaleVsr();
    DeblurResult submit(interop::Bridge&, const interop::Ticket&, bool previousFrameSlow);
};
}
