// SPDX-License-Identifier: GPL-3.0-only
// Veyra 2.2.5 NR guide-chain parity ports. Reconstructed from the shipped
// app/shaders/*.dxil compute kernels (SM 6.0 -> cs_5_0 equivalent):
//   nvof_densify  <- NvofDensify.dxil
//   flow_refine   <- FlowRefine.dxil   (3x3 cell candidates, luma SAD + median candidate, optional FB error)
//   flow_fill     <- FlowFill.dxil     (radial hole fill over 9 pixel radii x 4 axis neighbours)
//   flow_subpixel <- FlowSubpixel.dxil (5x5 Lucas-Kanade sub-pixel refinement, SSD accept)
//   flow_adapt    <- FlowAdapt.dxil    (nearest cell resample + vector unit rescale)
//   hud_detect / hud_compose <- compact pre-FG HudProtect Detect/Compose stage:
//     static high-contrast HUD/subtitle pixels whose motion is photometrically refuted
//     are re-composed as zero motion so leaked background flow cannot smear them.
//
// Every entry shares the guide root signature: b0 root constants (up to 32 dwords),
// t0..t4 SRV table, u0..u2 UAV table, static linear-clamp sampler s0.
// Flow vectors are current -> previous, working pixels (same sign convention as nr_guides.hlsl).

static const float3 kVeyraLuma709 = float3(0.2126, 0.7152, 0.0722);
static const float3 kVeyraLuma601 = float3(0.299, 0.587, 0.114);

float VeyraLuma709(float3 c) { return dot(c, kVeyraLuma709); }
float VeyraLuma601(float3 c) { return dot(c, kVeyraLuma601); }

float Median9Network(float v0, float v1, float v2, float v3, float v4, float v5, float v6, float v7, float v8)
{
    // Exact min/max network from FlowRefine.dxil (min = FMin op 36, max = FMax op 35).
    const float a12 = max(v3, v5), a13 = min(v3, v5);
    const float a14 = max(v0, v4), a15 = min(v0, v4);
    const float a16 = max(v6, v7), a17 = min(v6, v7);
    const float a18 = max(v1, a12), a19 = min(v1, a12);
    const float a20 = max(v2, a14), a21 = min(v2, a14);
    const float a22 = max(v8, a16), a23 = min(v8, a16);
    const float a24 = max(a19, a13), a25 = min(a19, a13);
    const float a26 = max(a21, a15), a27 = min(a21, a15);
    const float a28 = max(a23, a17), a29 = min(a23, a17);
    const float a30 = min(a18, a20);
    const float a31 = max(a27, a29), a32 = max(a26, a28), a33 = min(a26, a28);
    const float a34 = min(a30, a22);
    const float a35 = min(a24, a32);
    const float a36 = max(a25, a31);
    const float a37 = max(a35, a33), a38 = max(a37, a36), a39 = min(a37, a36);
    const float a40 = min(a34, a38);
    return max(a40, a39);
}

// ---------------------------------------------------------------------------
// NvofDensify: raw NVOF grid (int2 S10.5) + per-cell cost -> full-res flow + confidence.
// flags: 1 = drop out-of-bounds targets, 2 = bilinear warp luma consistency,
//        4 = normalized input (scale 1, conf 1.0, active-flag gate at t4(1,0)&15),
//        8 = zero output.
// ---------------------------------------------------------------------------
cbuffer NvofDensifyParams : register(b0) {
    uint ndGridW, ndGridH, ndOutW, ndOutH;
    uint ndCell, ndFlip, ndCostThreshold, ndFlags;
};
Texture2D<int2> ndRawFlow : register(t0);
Texture2D<uint> ndRawCost : register(t1);
Texture2D<float4> ndTarget : register(t2);
Texture2D<float4> ndCurrent : register(t3);
Texture2D<uint> ndActive : register(t4);
RWTexture2D<float2> ndOutFlow : register(u0);
RWTexture2D<float> ndOutConf : register(u1);

[numthreads(16, 16, 1)]
void nvof_densify(uint3 tid : SV_DispatchThreadID)
{
    uint2 p = tid.xy;
    if (p.x >= ndOutW || p.y >= ndOutH) return;
    const bool normalized = (ndFlags & 4u) != 0u;
    if ((ndFlags & 8u) != 0u) {
        ndOutFlow[p] = float2(0.0, 0.0);
        ndOutConf[p] = 0.0;
        return;
    }
    if (normalized) {
        const uint active = ndActive.Load(int3(1, 0, 0)) & 15u;
        if (active != 0u) {
            ndOutFlow[p] = float2(0.0, 0.0);
            ndOutConf[p] = 0.0;
            return;
        }
    }
    const uint2 gridMax = uint2(ndGridW - 1u, ndGridH - 1u);
    const int2 g = int2(min(p / ndCell, gridMax));
    const int2 q = ndRawFlow.Load(int3(g, 0));
    const float scale = normalized ? 1.0 : 0.03125;
    float2 f = float2(float(q.x), float(q.y)) * scale;
    if (ndFlip != 0u) f = -f;

    uint cost = 0u;
    if (!normalized) cost = ndRawCost.Load(int3(g, 0));
    cost = min(cost, 255u);
    float conf = (255.0 - float(cost)) * (1.0 / 255.0);
    if (!(cost < ndCostThreshold)) {
        ndOutFlow[p] = float2(0.0, 0.0);
        ndOutConf[p] = 0.0;
        return;
    }
    if (ndFlags != 0u) {
        const float2 target = float2(p) + f;
        const bool oob = target.x < 0.0 || target.y < 0.0 ||
            target.x > float(ndOutW - 1u) || target.y > float(ndOutH - 1u);
        if (((ndFlags & 1u) != 0u) && oob) {
            ndOutFlow[p] = float2(0.0, 0.0);
            ndOutConf[p] = 0.0;
            return;
        }
        if ((ndFlags & 2u) != 0u) {
            const int2 maxI = int2(int(ndOutW) - 1, int(ndOutH) - 1);
            const float2 flo = floor(target);
            const int2 i0 = int2(flo);
            const float2 fr = target - flo;
            const int2 c00 = clamp(i0, int2(0, 0), maxI);
            const int2 c11 = clamp(i0 + int2(1, 1), int2(0, 0), maxI);
            const int2 c10 = int2(c11.x, c00.y);
            const int2 c01 = int2(c00.x, c11.y);
            const float3 s00 = ndTarget.Load(int3(c00, 0)).rgb;
            const float3 s10 = ndTarget.Load(int3(c10, 0)).rgb;
            const float3 s01 = ndTarget.Load(int3(c01, 0)).rgb;
            const float3 s11 = ndTarget.Load(int3(c11, 0)).rgb;
            const float3 row0 = lerp(s00, s10, fr.x);
            const float3 row1 = lerp(s01, s11, fr.x);
            const float3 bil = lerp(row0, row1, fr.y);
            const float3 cur = ndCurrent.Load(int3(int2(p), 0)).rgb;
            const float d = abs(VeyraLuma709(cur) - VeyraLuma709(bil));
            const float s = saturate((d - 0.03) * 8.333333);
            const float w = 1.0 - s * s * (3.0 - 2.0 * s);
            f *= w;
            conf *= w;
        }
    }
    ndOutFlow[p] = f;
    ndOutConf[p] = conf;
}

// ---------------------------------------------------------------------------
// FlowRefine: per-pixel best of the 3x3 raw grid-cell vectors by 3x3 current-vs-previous
// luma SAD (centre candidate unpenalised, neighbours + penalty), deduplicated, plus a
// median-of-9 candidate and optional forward-backward error.
// Constants: gridW, gridH, outW, outH, cellSize, penalty, flags, reserved.
// flags: 1 = compute FB error (needs t3 opposite raw grid), 2 = normalized input (scale 1,
//        t4 active gate), 4 = zero output, 8 = skip median candidate.
// Output: float4(flow.x, flow.y, bestCost, fbError).
// ---------------------------------------------------------------------------
cbuffer FlowRefineParams : register(b0) {
    uint frGridW, frGridH, frOutW, frOutH;
    uint frCell;
    float frPenalty;
    uint frFlags, frReserved;
};
Texture2D<int2> frRawFlow : register(t0);
Texture2D<float4> frTarget : register(t1);
Texture2D<float4> frCurrent : register(t2);
Texture2D<int2> frOpposite : register(t3);
Texture2D<uint> frActive : register(t4);
RWTexture2D<float4> frOut : register(u0);

groupshared float frLuma[324];
groupshared int2 frRaw[36];

float FlowRefineSad(Texture2D<float4> target, const float curL[9], int2 p, float2 flowPx, int2 maxI)
{
    const int2 r = int2(round(flowPx));
    const int2 t = p + r;
    float sum = 0.0;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            const int2 c = clamp(t + int2(dx, dy), int2(0, 0), maxI);
            const float l = VeyraLuma709(target.Load(int3(c, 0)).rgb);
            sum += abs(curL[(dy + 1) * 3 + (dx + 1)] - l);
        }
    }
    return sum * (1.0 / 9.0);
}

void FlowRefineTry(Texture2D<float4> target, const float curL[9], int2 p, int2 maxI,
    int2 value, float scale, float penalty, inout float bestX, inout float bestY, inout float bestCost)
{
    const float fx = float(value.x) * scale;
    const float fy = float(value.y) * scale;
    const float c = FlowRefineSad(target, curL, p, float2(fx, fy), maxI) + penalty;
    if (c < bestCost) {
        bestCost = c;
        bestX = fx;
        bestY = fy;
    }
}

bool SameVec(int2 a, int2 b) { return a.x == b.x && a.y == b.y; }

[numthreads(16, 16, 1)]
void flow_refine(uint3 tid : SV_DispatchThreadID)
{
    const uint lt = tid.x & 15u;
    const uint gt = tid.y & 15u;
    const uint gx = tid.x >> 4;
    const uint gy = tid.y >> 4;
    const uint flat = gt * 16u + lt;

    const bool normalized = (frFlags & 2u) != 0u;
    bool zeroOut = (frFlags & 4u) != 0u;
    if (!zeroOut && normalized) {
        const uint active = frActive.Load(int3(1, 0, 0)) & 15u;
        zeroOut = active != 0u;
    }
    if (zeroOut) {
        if (tid.x < frOutW && tid.y < frOutH) frOut[tid.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const int2 maxI = int2(int(frOutW) - 1, int(frOutH) - 1);
    const int2 gridMaxI = int2(int(frGridW) - 1, int(frGridH) - 1);
    const int gx0 = int(gx * 16u);
    const int gy0 = int(gy * 16u);
    const int2 origin = int2(gx0 - 1, gy0 - 1);
    for (uint idx = flat; idx < 324u; idx += 256u) {
        const int cx = int(idx % 18u);
        const int cy = int(idx / 18u);
        const int2 sp = clamp(origin + int2(cx, cy), int2(0, 0), maxI);
        frLuma[idx] = VeyraLuma709(frCurrent.Load(int3(sp, 0)).rgb);
    }
    const int2 baseCell = int2(int((gx * 16u) / frCell), int((gy * 16u) / frCell));
    if (frCell > 3u) {
        if (flat < 36u) {
            const int sx = int(flat % 6u);
            const int sy = int(flat / 6u);
            const int2 gc = clamp(baseCell + int2(sx - 1, sy - 1), int2(0, 0), gridMaxI);
            frRaw[flat] = frRawFlow.Load(int3(gc, 0));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid.x >= frOutW || tid.y >= frOutH) return;

    float curL[9];
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            const int col = int(lt) + 1 + dx;
            const int row = int(gt) + 1 + dy;
            curL[(dy + 1) * 3 + (dx + 1)] = frLuma[row * 18 + col];
        }
    }

    const int2 cell = int2(int(tid.x / frCell), int(tid.y / frCell));
    int2 raw[9];
    [unroll]
    for (int ry = 0; ry < 3; ++ry) {
        [unroll]
        for (int rx = 0; rx < 3; ++rx) {
            if (frCell > 3u) {
                const int2 li = cell - baseCell + int2(rx, ry);
                raw[ry * 3 + rx] = frRaw[li.y * 6 + li.x];
            } else {
                const int2 gc = clamp(cell + int2(rx - 1, ry - 1), int2(0, 0), gridMaxI);
                raw[ry * 3 + rx] = frRawFlow.Load(int3(gc, 0));
            }
        }
    }

    const float scale = normalized ? 1.0 : 0.03125;
    const int2 ip = int2(tid.xy);
    const int2 centre = raw[4];
    float bestX = float(centre.x) * scale;
    float bestY = float(centre.y) * scale;
    float bestCost = FlowRefineSad(frTarget, curL, ip, float2(bestX, bestY), maxI);

    // FlowRefine.dxil evaluation order: centre, then row-major neighbours 0,1,2,3,5,6,7,8.
    // Any vector equal to the centre or an earlier neighbour reuses that evaluation.
    const int2 r0 = raw[0], r1 = raw[1], r2 = raw[2], r3 = raw[3];
    const int2 r5 = raw[5], r6 = raw[6], r7 = raw[7], r8 = raw[8];
    if (!SameVec(r0, centre)) FlowRefineTry(frTarget, curL, ip, maxI, r0, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r1, centre) && !SameVec(r1, r0)) FlowRefineTry(frTarget, curL, ip, maxI, r1, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r2, centre) && !SameVec(r2, r0) && !SameVec(r2, r1)) FlowRefineTry(frTarget, curL, ip, maxI, r2, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r3, centre) && !SameVec(r3, r0) && !SameVec(r3, r1) && !SameVec(r3, r2)) FlowRefineTry(frTarget, curL, ip, maxI, r3, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r5, centre) && !SameVec(r5, r0) && !SameVec(r5, r1) && !SameVec(r5, r2) && !SameVec(r5, r3)) FlowRefineTry(frTarget, curL, ip, maxI, r5, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r6, centre) && !SameVec(r6, r0) && !SameVec(r6, r1) && !SameVec(r6, r2) && !SameVec(r6, r3) && !SameVec(r6, r5)) FlowRefineTry(frTarget, curL, ip, maxI, r6, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r7, centre) && !SameVec(r7, r0) && !SameVec(r7, r1) && !SameVec(r7, r2) && !SameVec(r7, r3) && !SameVec(r7, r5) && !SameVec(r7, r6)) FlowRefineTry(frTarget, curL, ip, maxI, r7, scale, frPenalty, bestX, bestY, bestCost);
    if (!SameVec(r8, centre) && !SameVec(r8, r0) && !SameVec(r8, r1) && !SameVec(r8, r2) && !SameVec(r8, r3) && !SameVec(r8, r5) && !SameVec(r8, r6) && !SameVec(r8, r7)) FlowRefineTry(frTarget, curL, ip, maxI, r8, scale, frPenalty, bestX, bestY, bestCost);

    if ((frFlags & 8u) == 0u) {
        const float mx = Median9Network(float(centre.x), float(r0.x), float(r1.x), float(r2.x),
            float(r3.x), float(r5.x), float(r6.x), float(r7.x), float(r8.x));
        const float my = Median9Network(float(centre.y), float(r0.y), float(r1.y), float(r2.y),
            float(r3.y), float(r5.y), float(r6.y), float(r7.y), float(r8.y));
        const float2 med = float2(mx, my) * scale;
        if (abs(med.x - bestX) >= 0.5 || abs(med.y - bestY) >= 0.5) {
            const float c = FlowRefineSad(frTarget, curL, ip, med, maxI) + frPenalty;
            if (c < bestCost) {
                bestCost = c;
                bestX = med.x;
                bestY = med.y;
            }
        }
    }

    float fb = 0.0;
    if ((frFlags & 1u) != 0u) {
        const int2 oc = clamp(int2(floor((float2(ip) + 0.5 + float2(bestX, bestY)) / float(frCell))),
            int2(0, 0), gridMaxI);
        const int2 q = frOpposite.Load(int3(oc, 0));
        const float2 sum = float2(bestX, bestY) + float2(float(q.x), float(q.y)) * 0.03125;
        fb = length(sum);
    }
    frOut[tid.xy] = float4(bestX, bestY, bestCost, fb);
}

// ---------------------------------------------------------------------------
// FlowFill: replace photometrically invalid flows (cost > costMax, or forward-backward
// error above gate) with the cheapest valid neighbour found along 9 radii x 4 axes.
// Constants: w, h, costMax, radiusScale, gateA, gateB, useExtra, reserved.
// t0 flowState (x,y,cost,fb), t1 current frame RGB, t2 extra validity (single float).
// ---------------------------------------------------------------------------
cbuffer FlowFillParams : register(b0) {
    uint ffW, ffH;
    float ffCostMax, ffRadiusScale, ffGateA, ffGateB;
    uint ffUseExtra, ffReserved;
};
Texture2D<float4> ffFlow : register(t0);
Texture2D<float4> ffColor : register(t1);
Texture2D<float> ffExtra : register(t2);
RWTexture2D<float2> ffOut : register(u0);

float4 gFillRadii = float4(2.0, 4.0, 8.0, 12.0);

void FlowFillRadius(int r, int2 ip, int2 maxI, float3 curColor, float radiusScale,
    inout float bestCost, inout float2 bestFlow)
{
    const float radiusPx = float(r) * radiusScale;
    const int2 offsets[4] = { int2(r, 0), int2(-r, 0), int2(0, r), int2(0, -r) };
    [unroll]
    for (int n = 0; n < 4; ++n) {
        const int2 q = ip + offsets[n];
        if (q.x < 0 || q.y < 0 || q.x > maxI.x || q.y > maxI.y) continue;
        const float4 ns = ffFlow.Load(int3(q, 0));
        const float nExtra = (ffUseExtra != 0u) ? ffExtra.Load(int3(q, 0)) : 0.0;
        const float gate = ffUseExtra != 0u ? nExtra : ns.w;
        const bool valid = !(ns.z > ffCostMax) && !(ffGateA > 0.0 && gate > ffGateB);
        if (!valid) continue;
        const float3 nc = ffColor.Load(int3(q, 0)).rgb;
        const float cost = abs(nc.x - curColor.x) + abs(nc.y - curColor.y) + abs(nc.z - curColor.z) + radiusPx;
        if (cost < bestCost) {
            bestCost = cost;
            bestFlow = ns.xy;
        }
    }
}

[numthreads(16, 16, 1)]
void flow_fill(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    if (p.x >= ffW || p.y >= ffH) return;
    const int2 ip = int2(p);
    const int2 maxI = int2(int(ffW) - 1, int(ffH) - 1);
    const float4 self = ffFlow.Load(int3(ip, 0));
    const float selfExtra = (ffUseExtra != 0u) ? ffExtra.Load(int3(ip, 0)) : 0.0;
    const float selfGate = ffUseExtra != 0u ? selfExtra : self.w;
    const bool selfValid = !(self.z > ffCostMax) && !(ffGateA > 0.0 && selfGate > ffGateB);
    if (selfValid) {
        ffOut[p] = self.xy;
        return;
    }
    const float3 curColor = ffColor.Load(int3(ip, 0)).rgb;
    float bestCost = 1.0e9;
    float2 bestFlow = self.xy;
    // Radii from FlowFill.dxil: 2,4,8,12,16,24,32,48,64.
    const int radii[9] = { 2, 4, 8, 12, 16, 24, 32, 48, 64 };
    [loop]
    for (int i = 0; i < 9; ++i) {
        const int r = radii[i];
        if (!(float(r) * ffRadiusScale < bestCost)) break;
        FlowFillRadius(r, ip, maxI, curColor, ffRadiusScale, bestCost, bestFlow);
    }
    ffOut[p] = bestFlow;
}

// ---------------------------------------------------------------------------
// FlowSubpixel: iterative 5x5 Lucas-Kanade refinement of a dense flow field.
// Constants: w, h, iterations, maxDelta, minEigen, pad.  BT.601 luma (as FlowSubpixel.dxil).
// ---------------------------------------------------------------------------
cbuffer FlowSubpixelParams : register(b0) {
    uint fsW, fsH, fsIterations;
    float fsMaxDelta;
    float fsMinEigen;
    float fsPad0, fsPad1, fsPad2;
};
Texture2D<float2> fsFlow : register(t0);
Texture2D<float4> fsTarget : register(t1);
Texture2D<float4> fsCurrent : register(t2);
SamplerState fsLinear : register(s0);
RWTexture2D<float2> fsOut : register(u0);

groupshared float fsTile[484];

[numthreads(16, 16, 1)]
void flow_subpixel(uint3 tid : SV_DispatchThreadID)
{
    const uint lt = tid.x & 15u;
    const uint gt = tid.y & 15u;
    const uint gx = tid.x >> 4;
    const uint gy = tid.y >> 4;
    const uint flat = gt * 16u + lt;
    const int2 maxI = int2(int(fsW) - 1, int(fsH) - 1);
    const int gx0 = int(gx * 16u) - 3;
    const int gy0 = int(gy * 16u) - 3;
    for (uint idx = flat; idx < 484u; idx += 256u) {
        const int2 tp = clamp(int2(gx0 + int(idx % 22u), gy0 + int(idx / 22u)), int2(0, 0), maxI);
        fsTile[idx] = VeyraLuma601(fsCurrent.Load(int3(tp, 0)).rgb);
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid.x >= fsW || tid.y >= fsH) return;

    const int2 ip = int2(tid.xy);
    const float2 orig = fsFlow.Load(int3(ip, 0));
    if (!isfinite(orig.x) || !isfinite(orig.y)) {
        fsOut[ip] = float2(0.0, 0.0);
        return;
    }

    float gxx = 0.0, gxy = 0.0, gyy = 0.0;
    [unroll]
    for (int sy = -2; sy <= 2; ++sy) {
        [unroll]
        for (int sx = -2; sx <= 2; ++sx) {
            const int c = int(lt) + 3 + sx;
            const int r = int(gt) + 3 + sy;
            const float ix = 0.5 * (fsTile[r * 22 + (c + 1)] - fsTile[r * 22 + (c - 1)]);
            const float iy = 0.5 * (fsTile[(r + 1) * 22 + c] - fsTile[(r - 1) * 22 + c]);
            gxx += ix * ix;
            gxy += ix * iy;
            gyy += iy * iy;
        }
    }
    const float det = gxx * gyy - gxy * gxy;
    const float halfTrace = 0.5 * (gxx + gyy);
    const float disc = sqrt(max(0.0, 0.25 * (gxx - gyy) * (gxx - gyy) + gxy * gxy));
    const float minEigen = halfTrace - disc;
    if (det <= 0.0 || minEigen < fsMinEigen) {
        fsOut[ip] = orig;
        return;
    }
    const float invDet = 1.0 / det;
    const float2 invSize = float2(1.0 / float(fsW), 1.0 / float(fsH));
    float2 flow = orig;
    float initSsd = 0.0;
    [loop]
    for (uint it = 0u; it < fsIterations; ++it) {
        float bx = 0.0, by = 0.0, ssd = 0.0;
        [unroll]
        for (int sy = -2; sy <= 2; ++sy) {
            [unroll]
            for (int sx = -2; sx <= 2; ++sx) {
                const int c = int(lt) + 3 + sx;
                const int r = int(gt) + 3 + sy;
                const float ix = 0.5 * (fsTile[r * 22 + (c + 1)] - fsTile[r * 22 + (c - 1)]);
                const float iy = 0.5 * (fsTile[(r + 1) * 22 + c] - fsTile[(r - 1) * 22 + c]);
                const float2 uv = (float2(ip) + float2(sx, sy) + 0.5 + flow) * invSize;
                const float sampleLuma = VeyraLuma601(fsTarget.SampleLevel(fsLinear, uv, 0.0).rgb);
                const float e = sampleLuma - fsTile[r * 22 + c];
                bx += e * ix;
                by += e * iy;
                ssd += e * e;
            }
        }
        if (it == 0u) initSsd = ssd;
        float2 delta;
        delta.x = (bx * gyy - by * gxy) * invDet;
        delta.y = (by * gxx - bx * gxy) * invDet;
        flow = clamp(flow - delta, orig - fsMaxDelta, orig + fsMaxDelta);
    }
    float finalSsd = 0.0;
    [unroll]
    for (int fy = -2; fy <= 2; ++fy) {
        [unroll]
        for (int fx = -2; fx <= 2; ++fx) {
            const int c = int(lt) + 3 + fx;
            const int r = int(gt) + 3 + fy;
            const float2 uv = (float2(ip) + float2(fx, fy) + 0.5 + flow) * invSize;
            const float e = VeyraLuma601(fsTarget.SampleLevel(fsLinear, uv, 0.0).rgb) - fsTile[r * 22 + c];
            finalSsd += e * e;
        }
    }
    const bool ok = isfinite(flow.x) && isfinite(flow.y) && finalSsd < initSsd;
    fsOut[ip] = ok ? flow : orig;
}

// ---------------------------------------------------------------------------
// FlowAdapt: nearest-cell resample from (inW,inH) to (outW,outH) and rescale the
// vector from input-grid units to output pixels (x * outW / inW).
// ---------------------------------------------------------------------------
cbuffer FlowAdaptParams : register(b0) {
    uint faInW, faInH, faOutW, faOutH;
};
Texture2D<float2> faFlow : register(t0);
RWTexture2D<float2> faOut : register(u0);

[numthreads(16, 16, 1)]
void flow_adapt(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    if (p.x >= faOutW || p.y >= faOutH) return;
    const int ix = min(int(float(p.x + 0.5) * float(faInW) / float(faOutW)), int(faInW) - 1);
    const int iy = min(int(float(p.y + 0.5) * float(faInH) / float(faOutH)), int(faInH) - 1);
    const float2 f = faFlow.Load(int3(ix, iy, 0));
    faOut[p] = float2(f.x * float(faOutW) / float(faInW), f.y * float(faOutH) / float(faInH));
}

// ---------------------------------------------------------------------------
// Pre-FG HUD protection (compact HudProtect Detect + Compose):
// A pixel is protected when its zero-motion luma error is within staticMax AND the
// motion-compensated luma error is refuted (motion does not explain the pixel).
// Compose writes zero motion on masked pixels; everything else passes unchanged.
// ---------------------------------------------------------------------------
cbuffer HudProtectParams : register(b0) {
    uint hpW, hpH;
    float hpStaticMax, hpRefuteMargin, hpContrastMin;
    float hpPad0, hpPad1, hpPad2;
};
Texture2D<float4> hdCurrent : register(t0);
Texture2D<float4> hdPrevious : register(t1);
Texture2D<float2> hdMotion : register(t2);
SamplerState hdLinear : register(s0);
RWTexture2D<float> hdMask : register(u0);

[numthreads(16, 16, 1)]
void hud_detect(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    if (p.x >= hpW || p.y >= hpH) return;
    const int2 ip = int2(p);
    const int2 maxI = int2(int(hpW) - 1, int(hpH) - 1);
    const float lc = VeyraLuma709(hdCurrent.Load(int3(ip, 0)).rgb);
    const float lp = VeyraLuma709(hdPrevious.Load(int3(ip, 0)).rgb);
    const float e0 = abs(lc - lp);
    const float2 mv = hdMotion.Load(int3(ip, 0));
    float mask = 0.0;
    if (isfinite(mv.x) && isfinite(mv.y)) {
        const float2 target = clamp(float2(ip) + mv, float2(0.0, 0.0), float2(maxI));
        const float lpm = VeyraLuma709(hdPrevious.SampleLevel(hdLinear,
            (target + 0.5) / float2(float(hpW), float(hpH)), 0.0).rgb);
        const float e1 = abs(lc - lpm);
        const bool isStatic = e0 <= hpStaticMax;
        const bool refuted = e1 > e0 + hpRefuteMargin;
        if (isStatic && refuted) mask = 1.0;
    }
    hdMask[p] = mask;
}

Texture2D<float2> hcMotion : register(t0);
Texture2D<float> hcMask : register(t1);
RWTexture2D<float2> hcOut : register(u0);
RWTexture2D<float> hcDepth : register(u1);

[numthreads(16, 16, 1)]
void hud_compose(uint3 tid : SV_DispatchThreadID)
{
    const uint2 p = tid.xy;
    if (p.x >= hpW || p.y >= hpH) return;
    const float2 mv = hcMotion.Load(int3(int2(p), 0));
    const float m = hcMask.Load(int3(int2(p), 0));
    hcOut[p] = (m > 0.5) ? float2(0.0, 0.0) : mv;
    hcDepth[p] = 1.0;
}
