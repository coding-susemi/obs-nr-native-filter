// SPDX-License-Identifier: GPL-3.0-only
cbuffer Params : register(b0)
{
    uint width;
    uint height;
    uint rsvd0;
    uint rsvd1;
};

Texture2D<float4> beforeTex : register(t0);
Texture2D<float4> afterTex : register(t1);
RWTexture2D<float4> uiTex : register(u0);

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= width || tid.y >= height) return;
    float4 b = beforeTex.Load(int3(tid.xy, 0));
    float4 a = afterTex.Load(int3(tid.xy, 0));
    float diff = max(abs(a.r - b.r), max(abs(a.g - b.g), abs(a.b - b.b)));
    uiTex[tid.xy] = diff > 0.03f ? float4(a.rgb, saturate((diff - 0.03f) * 8.0f)) : float4(0, 0, 0, 0);
}
