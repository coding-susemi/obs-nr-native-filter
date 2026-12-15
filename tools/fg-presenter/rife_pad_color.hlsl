// SPDX-License-Identifier: GPL-3.0-only
cbuffer Params : register(b0)
{
    uint srcW;
    uint srcH;
    uint padW;
    uint padH;
};

Texture2D<float4> srcTex : register(t0);
RWByteAddressBuffer dstBuf : register(u0);

[numthreads(16, 16, 1)]
void pack_main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= padW || tid.y >= padH) return;
    uint sx = min(tid.x, srcW - 1);
    uint sy = min(tid.y, srcH - 1);
    float4 c = srcTex.Load(int3(sx, sy, 0));
    uint idx = tid.y * padW + tid.x;
    uint plane = padW * padH;
    dstBuf.Store(idx * 4u, asuint(c.r));
    dstBuf.Store((plane + idx) * 4u, asuint(c.g));
    dstBuf.Store((2u * plane + idx) * 4u, asuint(c.b));
}

ByteAddressBuffer srcBuf : register(t0);
RWTexture2D<unorm float4> dstTex : register(u0);

[numthreads(16, 16, 1)]
void unpack_main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= srcW || tid.y >= srcH) return;
    uint idx = tid.y * padW + tid.x;
    uint plane = padW * padH;
    float r = asfloat(srcBuf.Load(idx * 4u));
    float g = asfloat(srcBuf.Load((plane + idx) * 4u));
    float b = asfloat(srcBuf.Load((2u * plane + idx) * 4u));
    dstTex[tid.xy] = saturate(float4(r, g, b, 1.0f));
}
