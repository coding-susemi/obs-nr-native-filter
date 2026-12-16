// SPDX-License-Identifier: GPL-3.0-only
#include "HdrColor.hlsli"
Texture2D<float4> source : register(t0);
Texture2D<float4> previousPq : register(t1);
Texture2D<float4> currentPq : register(t2);
Texture2D<float4> previousRaw : register(t3);
Texture2D<float4> currentRaw : register(t4);
RWTexture2D<float4> result : register(u0);
cbuffer Dimensions : register(b0) { uint width, height, newer; }

[numthreads(8,8,1)]
void ScRgbToPq(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    float4 s = source[id.xy];
    result[id.xy] = float4(HdrEncodePq(s.rgb), s.a);
}

[numthreads(8,8,1)]
void PqToScRgb(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) return;
    uint2 p = id.xy;
    float4 s = source[p];
    // Preserve snapped guard pixels (and static regions) without a lossy
    // R10 round trip. Prefer the held endpoint when both map to one code.
    bool a = all(s.rgb == previousPq[p].rgb);
    bool b = all(s.rgb == currentPq[p].rgb);
    if (b && (newer || !a)) result[p] = currentRaw[p];
    else if (a) result[p] = previousRaw[p];
    else result[p] = float4(HdrDecodePq(s.rgb), s.a);
}
