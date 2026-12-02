// SPDX-License-Identifier: GPL-3.0-only
Texture2D<float4> inputColor : register(t0);
SamplerState linearClamp : register(s0);

struct VertexOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD;
};

VertexOut vs_main(uint id : SV_VertexID)
{
    VertexOut v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.pos = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}

float4 ps_main(VertexOut v) : SV_Target
{
    return inputColor.Sample(linearClamp, v.uv);
}
