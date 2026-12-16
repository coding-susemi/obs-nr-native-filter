// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_gpu.h"
#include "ScRgbToPq.h"
#include "PqToScRgb.h"

namespace nr::fg::vfg {
Gpu::Hdr::Hdr(Gpu& gpu) : context(gpu.d3d_device(), gpu.desc_),
    encode(context.pipeline({ScRgbToPq, sizeof ScRgbToPq})),
    decode(context.pipeline({PqToScRgb, sizeof PqToScRgb}))
{
    for (unsigned i = 0; i < raw.size(); ++i) {
        raw[i] = context.views(gpu.rawInput[i].Get());
        pq[i] = context.make(context.size, DXGI_FORMAT_R10G10B10A2_UNORM);
        gpu.input[i] = pq[i].resource;
    }
    composed = context.views(gpu.syntheticTex.front().Get());
    restored = context.make(context.size, context.format);
}

void Gpu::Hdr::scRgbToPq2020(guards::Command cmd, unsigned index)
{
    // prepare_input invalidates the slot before IPC reuse. Both comparison
    // and pair preparation run on drawQueue, including the first anchor.
    if (encoded.at(index)) return;
    const auto [w,h] = context.size;
    context.run(cmd, {encode, {(w+7)/8,(h+7)/8}, {w,h}, {&raw[index]}, {&pq[index]}});
    encoded[index] = true;
}

ID3D12Resource* Gpu::Hdr::restore(guards::Command cmd, std::array<unsigned,2> endpoints, bool newer)
{
    const auto [a,b] = endpoints;
    const auto [w,h] = context.size;
    context.run(cmd, {decode, {(w+7)/8,(h+7)/8}, {w,h,newer},
        {&composed,&pq[a],&pq[b],&raw[a],&raw[b]}, {&restored}});
    return restored.get();
}

ID3D12Resource* Gpu::working(unsigned index) const
{
    return hdr_ ? hdr_->pq.at(index).get() : rawInput.at(index).Get();
}
}
