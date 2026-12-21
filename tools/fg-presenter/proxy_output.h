// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg/fg_vfg_session.h"

namespace nr::fg::vfg {
// The provider owns the generated surfaces inside Present. Keep the tagged
// backbuffer native; DXGI fits the entire stream to the HWND after generation.
inline DXGI_SWAP_CHAIN_DESC1 proxy_output(const Session& session, UINT buffers, UINT flags)
{
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = session.width;
    desc.Height = session.height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = buffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.Flags = flags;
    return desc;
}
}
