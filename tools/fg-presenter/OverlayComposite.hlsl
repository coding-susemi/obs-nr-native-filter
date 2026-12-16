// SPDX-License-Identifier: GPL-3.0-only
// Veyra 2.2.5 OverlayComposite, adapted to a cropped 1:1 compute blit.
#include "HdrColor.hlsli"
ByteAddressBuffer overlay : register(t0);
Texture2D<float4> background : register(t1);
RWTexture2D<float4> result : register(u0);
cbuffer Rect : register(b0) { uint width, height, pitch, mode; }

[numthreads(8,8,1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= width || tid.y >= height) return;
    uint rgba = overlay.Load(tid.y * pitch + tid.x * 4);
    float4 over = float4((rgba >> uint4(0,8,16,24)) & 255u) / 255.0;
    float4 bg = background[tid.xy];
    if (mode == 0 || over.a == 0) {
        result[tid.xy] = over + bg * (1.0 - over.a);
        return;
    }
    float3 c = saturate(over.rgb / over.a);
    float3 ui = select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4)) * (203.0 / 80.0);
    float3 blended = lerp(mode == 2 ? HdrDecodePq(bg.rgb) : bg.rgb, ui, over.a);
    result[tid.xy] = float4(mode == 2 ? HdrEncodePq(blended) : blended, over.a + bg.a * (1.0 - over.a));
}
