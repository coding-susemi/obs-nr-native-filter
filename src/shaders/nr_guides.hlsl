// SPDX-License-Identifier: GPL-3.0-only
// Both analysis inputs cover the full working extent. No crop/resize or second MV scaling.
// Mode 0: Spread/Edge-Adaptive Joint-Bilateral 4-corner subpixel NvofDensify
//         with evidence-based soft static lock (smooth low-speed skin + 1px fg/bg separation + UI lock).
// Mode 3: hybrid 4x4 bilinear upsample with subpixel edge-aware soft static lock,
// Mode 4: zero motion.
//
// `sanitize` is the Shared NVOF export path, compiled separately into
// nr_flow_export.h. The private `main` above keeps Feature 18's NaN marker
// outside activeRect; the exported shared ring never exposes that marker, so a
// consumer on another device/process can sample the texture without filtering.
cbuffer Parameters : register(b0) {
    uint width, height, grid, resetFrame;
    uint activeX, activeY, activeWidth, activeHeight;
};
Texture2D<int2> hardwareFlow : register(t0);
Texture2D<uint> costFlow : register(t1);
Texture2D<float4> curFrame : register(t2);
Texture2D<float4> prevFrame : register(t3);
SamplerState linearClamp : register(s0);
RWTexture2D<float2> motion : register(u0);
RWTexture2D<float> depth : register(u1);
RWTexture2D<int2> externalHints : register(u2);

struct CurPatch {
    float3 c, l, r, u, d;
    float wL, wR, wU, wD, invSumW;
};

CurPatch LoadCurPatch(int2 ip, int2 pm, int2 pp) {
    CurPatch patch;
    patch.c = curFrame.Load(int3(ip, 0)).rgb;
    patch.l = curFrame.Load(int3(pm.x, ip.y, 0)).rgb;
    patch.r = curFrame.Load(int3(pp.x, ip.y, 0)).rgb;
    patch.u = curFrame.Load(int3(ip.x, pm.y, 0)).rgb;
    patch.d = curFrame.Load(int3(ip.x, pp.y, 0)).rgb;
    static const float3 kThird = float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0);
    patch.wL = exp(-dot(abs(patch.l - patch.c), kThird) / 0.05);
    patch.wR = exp(-dot(abs(patch.r - patch.c), kThird) / 0.05);
    patch.wU = exp(-dot(abs(patch.u - patch.c), kThird) / 0.05);
    patch.wD = exp(-dot(abs(patch.d - patch.c), kThird) / 0.05);
    patch.invSumW = 1.0 / (1.0 + patch.wL + patch.wR + patch.wU + patch.wD);
    return patch;
}

float EdgeAwareZeroSad(CurPatch patch, int2 ip, int2 pm, int2 pp, out float centerErr) {
    static const float3 kThird = float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0);
    float eC = dot(abs(patch.c - prevFrame.Load(int3(ip, 0)).rgb), kThird);
    float eL = dot(abs(patch.l - prevFrame.Load(int3(pm.x, ip.y, 0)).rgb), kThird);
    float eR = dot(abs(patch.r - prevFrame.Load(int3(pp.x, ip.y, 0)).rgb), kThird);
    float eU = dot(abs(patch.u - prevFrame.Load(int3(ip.x, pm.y, 0)).rgb), kThird);
    float eD = dot(abs(patch.d - prevFrame.Load(int3(ip.x, pp.y, 0)).rgb), kThird);
    centerErr = eC;
    return (eC + patch.wL * eL + patch.wR * eR + patch.wU * eU + patch.wD * eD) * patch.invSumW;
}

float EdgeAwareSubpixelSad(CurPatch patch, int2 ip, int2 pm, int2 pp, float2 invSize, float2 mv, out float centerErr) {
    static const float3 kThird = float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0);
    float2 uvC = (float2(ip) + 0.5 + mv) * invSize;
    float2 uvL = (float2(pm.x, ip.y) + 0.5 + mv) * invSize;
    float2 uvR = (float2(pp.x, ip.y) + 0.5 + mv) * invSize;
    float2 uvU = (float2(ip.x, pm.y) + 0.5 + mv) * invSize;
    float2 uvD = (float2(ip.x, pp.y) + 0.5 + mv) * invSize;
    float eC = dot(abs(patch.c - prevFrame.SampleLevel(linearClamp, uvC, 0.0).rgb), kThird);
    float eL = dot(abs(patch.l - prevFrame.SampleLevel(linearClamp, uvL, 0.0).rgb), kThird);
    float eR = dot(abs(patch.r - prevFrame.SampleLevel(linearClamp, uvR, 0.0).rgb), kThird);
    float eU = dot(abs(patch.u - prevFrame.SampleLevel(linearClamp, uvU, 0.0).rgb), kThird);
    float eD = dot(abs(patch.d - prevFrame.SampleLevel(linearClamp, uvD, 0.0).rgb), kThird);
    centerErr = eC;
    return (eC + patch.wL * eL + patch.wR * eR + patch.wU * eU + patch.wD * eD) * patch.invSumW;
}

float SoftStaticKeep(float zeroSad, float centerZero, float mvSad, float centerMv) {
    float edgeRefute = (1.0 - smoothstep(0.006, 0.016, centerZero)) *
                       smoothstep(0.015, 0.035, centerMv - centerZero);
    float patchRefute = (1.0 - smoothstep(0.008, 0.025, zeroSad)) *
                        smoothstep(0.001, 0.010, mvSad - zeroSad);
    float staticFloor = (1.0 - smoothstep(0.004, 0.009, zeroSad)) *
                        (1.0 - smoothstep(0.0001, 0.0008, zeroSad - mvSad));
    float occlFade = 1.0 - smoothstep(0.16, 0.30, mvSad);
    float staticBlock = max(max(edgeRefute, patchRefute), staticFloor);
    return (1.0 - staticBlock) * occlFade;
}

bool InBoundsPrev(int2 ip, float2 mv, int2 maxIdx) {
    float2 prevPos = float2(ip) + mv;
    return prevPos.x >= 0.0 && prevPos.y >= 0.0 && prevPos.x <= float(maxIdx.x) && prevPos.y <= float(maxIdx.y);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint2 p = tid.xy;
    if (p.x >= width || p.y >= height) return;
    if (resetFrame == 2) { externalHints[p] = hardwareFlow.Load(int3(0, 0, 0)); return; }
    depth[p] = 1.0;
    if (resetFrame == 1 || resetFrame == 4) { motion[p] = float2(0, 0); return; }
    if (p.x < activeX || p.y < activeY || p.x >= activeX + activeWidth || p.y >= activeY + activeHeight) {
        motion[p] = float2(asfloat(0x7fc00000), asfloat(0x7fc00000));
        return;
    }

    uint2 count = uint2((width + grid - 1) / grid, (height + grid - 1) / grid);
    int2 ip = int2(p);
    int2 maxIdx = int2(int(width) - 1, int(height) - 1);
    int2 pm = max(ip - int2(1, 1), int2(0, 0));
    int2 pp = min(ip + int2(1, 1), maxIdx);
    float2 invSize = float2(1.0 / float(width), 1.0 / float(height));

    CurPatch patch = LoadCurPatch(ip, pm, pp);
    float centerZero = 0.0;
    float zeroSad = EdgeAwareZeroSad(patch, ip, pm, pp, centerZero);

    float2 position = clamp((float2(p) + 0.5) / float(grid) - 0.5, 0.0, float2(count - 1));
    uint2 a = uint2(floor(position));
    uint2 b = min(a + 1, count - 1);
    float2 f = position - float2(a);

    float w0 = (1.0 - f.x) * (1.0 - f.y);
    float w1 = f.x * (1.0 - f.y);
    float w2 = (1.0 - f.x) * f.y;
    float w3 = f.x * f.y;

    float2 v0 = float2(hardwareFlow.Load(int3(a, 0))) / 32.0;
    float2 v1 = float2(hardwareFlow.Load(int3(b.x, a.y, 0))) / 32.0;
    float2 v2 = float2(hardwareFlow.Load(int3(a.x, b.y, 0))) / 32.0;
    float2 v3 = float2(hardwareFlow.Load(int3(b, 0))) / 32.0;

    if (resetFrame == 3) {
        float2 mv = w0 * v0 + w1 * v1 + w2 * v2 + w3 * v3;
        if (!InBoundsPrev(ip, mv, maxIdx)) {
            motion[p] = float2(0.0, 0.0);
            return;
        }
        float centerMv = 0.0;
        float mvSad = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, mv, centerMv);
        float keep = SoftStaticKeep(zeroSad, centerZero, mvSad, centerMv);
        motion[p] = mv * keep;
        return;
    }

    uint c0 = costFlow.Load(int3(a, 0));
    uint c1 = costFlow.Load(int3(b.x, a.y, 0));
    uint c2 = costFlow.Load(int3(a.x, b.y, 0));
    uint c3 = costFlow.Load(int3(b, 0));

    bool ok0 = InBoundsPrev(ip, v0, maxIdx);
    bool ok1 = InBoundsPrev(ip, v1, maxIdx);
    bool ok2 = InBoundsPrev(ip, v2, maxIdx);
    bool ok3 = InBoundsPrev(ip, v3, maxIdx);

    float2 vMin = min(min(v0, v1), min(v2, v3));
    float2 vMax = max(max(v0, v1), max(v2, v3));
    float quadSpread = length(vMax - vMin);
    uint maxCost = max(max(c0, c1), max(c2, c3));

    if (ok0 && ok1 && ok2 && ok3 && quadSpread <= 0.25 && maxCost < 32u) {
        float2 mv = w0 * v0 + w1 * v1 + w2 * v2 + w3 * v3;
        float centerMv = 0.0;
        float mvSad = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, mv, centerMv);
        float keep = SoftStaticKeep(zeroSad, centerZero, mvSad, centerMv);
        motion[p] = mv * keep;
        return;
    }

    if (!ok0 && !ok1 && !ok2 && !ok3) {
        motion[p] = float2(0.0, 0.0);
        return;
    }

    float E0 = 1e9, C0 = 1.0;
    float E1 = 1e9, C1 = 1.0;
    float E2 = 1e9, C2 = 1.0;
    float E3 = 1e9, C3 = 1.0;

    if (ok0) {
        E0 = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, v0, C0);
    }
    if (ok1) {
        if (ok0 && all(v1 == v0)) { E1 = E0; C1 = C0; }
        else { E1 = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, v1, C1); }
    }
    if (ok2) {
        if (ok0 && all(v2 == v0)) { E2 = E0; C2 = C0; }
        else if (ok1 && all(v2 == v1)) { E2 = E1; C2 = C1; }
        else { E2 = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, v2, C2); }
    }
    if (ok3) {
        if (ok0 && all(v3 == v0)) { E3 = E0; C3 = C0; }
        else if (ok1 && all(v3 == v1)) { E3 = E1; C3 = C1; }
        else if (ok2 && all(v3 == v2)) { E3 = E2; C3 = C2; }
        else { E3 = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, v3, C3); }
    }

    float minE = 1e9;
    uint minCost = 255u;
    float2 fallbackV = float2(0.0, 0.0);
    float fallbackE = 1e9;
    float fallbackC = 1.0;
    float fallbackScore = 1e9;

    if (ok0) {
        minE = min(minE, E0); minCost = min(minCost, c0);
        float s = E0 + float(c0) * 0.000125;
        if (s < fallbackScore) { fallbackScore = s; fallbackV = v0; fallbackE = E0; fallbackC = C0; }
    }
    if (ok1) {
        minE = min(minE, E1); minCost = min(minCost, c1);
        float s = E1 + float(c1) * 0.000125;
        if (s < fallbackScore) { fallbackScore = s; fallbackV = v1; fallbackE = E1; fallbackC = C1; }
    }
    if (ok2) {
        minE = min(minE, E2); minCost = min(minCost, c2);
        float s = E2 + float(c2) * 0.000125;
        if (s < fallbackScore) { fallbackScore = s; fallbackV = v2; fallbackE = E2; fallbackC = C2; }
    }
    if (ok3) {
        minE = min(minE, E3); minCost = min(minCost, c3);
        float s = E3 + float(c3) * 0.000125;
        if (s < fallbackScore) { fallbackScore = s; fallbackV = v3; fallbackE = E3; fallbackC = C3; }
    }

    float2 mvSum = float2(0.0, 0.0);
    float wSum = 0.0;
    float bestW = -1.0;
    float2 domV = fallbackV;
    float domE = fallbackE;
    float domC = fallbackC;

    if (ok0) {
        float w = w0 * exp(-(E0 - minE) / 0.012) * exp(-float(c0 - minCost) / 96.0);
        mvSum += w * v0; wSum += w;
        if (w > bestW) { bestW = w; domV = v0; domE = E0; domC = C0; }
    }
    if (ok1) {
        float w = w1 * exp(-(E1 - minE) / 0.012) * exp(-float(c1 - minCost) / 96.0);
        mvSum += w * v1; wSum += w;
        if (w > bestW) { bestW = w; domV = v1; domE = E1; domC = C1; }
    }
    if (ok2) {
        float w = w2 * exp(-(E2 - minE) / 0.012) * exp(-float(c2 - minCost) / 96.0);
        mvSum += w * v2; wSum += w;
        if (w > bestW) { bestW = w; domV = v2; domE = E2; domC = C2; }
    }
    if (ok3) {
        float w = w3 * exp(-(E3 - minE) / 0.012) * exp(-float(c3 - minCost) / 96.0);
        mvSum += w * v3; wSum += w;
        if (w > bestW) { bestW = w; domV = v3; domE = E3; domC = C3; }
    }

    float2 mv;
    float mvSad;
    float centerMv;
    if (wSum <= 1e-6) {
        mv = fallbackV;
        mvSad = fallbackE;
        centerMv = fallbackC;
    } else if (bestW >= 0.995 * wSum) {
        mv = domV;
        mvSad = domE;
        centerMv = domC;
    } else {
        mv = mvSum / wSum;
        mvSad = EdgeAwareSubpixelSad(patch, ip, pm, pp, invSize, mv, centerMv);
    }

    float keep = SoftStaticKeep(zeroSad, centerZero, mvSad, centerMv);
    motion[p] = mv * keep;
}

cbuffer ExportParameters : register(b0) {
    uint exportWidth, exportHeight, exportActiveX, exportActiveY;
    uint exportActiveWidth, exportActiveHeight, exportGrid, exportReserved;
};
Texture2D<float2> privateMotion : register(t0);
RWTexture2D<float2> exportedMotion : register(u0);

// Copy the private guide texture into the broker's shared slot. Pixels outside
// activeRect and any non-finite vector become (0,0); this is the only place a
// consumer's motion is allowed to come from.
[numthreads(8, 8, 1)]
void sanitize(uint3 tid : SV_DispatchThreadID) {
    uint2 p = tid.xy;
    if (p.x >= exportWidth || p.y >= exportHeight) return;
    float2 mv = privateMotion.Load(int3(p, 0));
    const bool inside = p.x >= exportActiveX && p.y >= exportActiveY &&
        p.x < exportActiveX + exportActiveWidth && p.y < exportActiveY + exportActiveHeight;
    if (!inside || !all(isfinite(mv))) {
        exportedMotion[p] = float2(0, 0);
        return;
    }
    exportedMotion[p] = mv;
}

// Veyra 2.2.5 NrMotionMedian parity: exact 3x3 component-wise sorting-network
// median on densified motion vectors to suppress isolated NVOF outlier spikes
// (temporal shimmering/wobble) while preserving 1px step edges and Feature 18's
// NaN sentinel outside activeRect.
[numthreads(16, 16, 1)]
void median(uint3 tid : SV_DispatchThreadID) {
    uint2 p = tid.xy;
    if (p.x >= exportWidth || p.y >= exportHeight) return;
    const bool inside = p.x >= exportActiveX && p.y >= exportActiveY &&
        p.x < exportActiveX + exportActiveWidth && p.y < exportActiveY + exportActiveHeight;
    if (!inside) {
        exportedMotion[p] = float2(asfloat(0x7fc00000), asfloat(0x7fc00000));
        return;
    }
    const int2 minPt = int2(int(exportActiveX), int(exportActiveY));
    const int2 maxPt = int2(int(exportActiveX + exportActiveWidth) - 1, int(exportActiveY + exportActiveHeight) - 1);
    const int2 ip = int2(p);
    const int xm = clamp(ip.x - 1, minPt.x, maxPt.x);
    const int x0 = clamp(ip.x,     minPt.x, maxPt.x);
    const int xp = clamp(ip.x + 1, minPt.x, maxPt.x);
    const int ym = clamp(ip.y - 1, minPt.y, maxPt.y);
    const int y0 = clamp(ip.y,     minPt.y, maxPt.y);
    const int yp = clamp(ip.y + 1, minPt.y, maxPt.y);

    float2 r0a = privateMotion.Load(int3(xm, ym, 0));
    float2 r0b = privateMotion.Load(int3(x0, ym, 0));
    float2 r0c = privateMotion.Load(int3(xp, ym, 0));
    float2 r1a = privateMotion.Load(int3(xm, y0, 0));
    float2 r1b = privateMotion.Load(int3(x0, y0, 0));
    float2 r1c = privateMotion.Load(int3(xp, y0, 0));
    float2 r2a = privateMotion.Load(int3(xm, yp, 0));
    float2 r2b = privateMotion.Load(int3(x0, yp, 0));
    float2 r2c = privateMotion.Load(int3(xp, yp, 0));

    // Sort each 3-element row into (min, med, max)
    float2 r0bcMin = min(r0b, r0c), r0bcMax = max(r0b, r0c);
    float2 r0Min = min(r0a, r0bcMin), r0MidTmp = max(r0a, r0bcMin);
    float2 r0Med = min(r0MidTmp, r0bcMax), r0Max = max(r0MidTmp, r0bcMax);

    float2 r1bcMin = min(r1b, r1c), r1bcMax = max(r1b, r1c);
    float2 r1Min = min(r1a, r1bcMin), r1MidTmp = max(r1a, r1bcMin);
    float2 r1Med = min(r1MidTmp, r1bcMax), r1Max = max(r1MidTmp, r1bcMax);

    float2 r2bcMin = min(r2b, r2c), r2bcMax = max(r2b, r2c);
    float2 r2Min = min(r2a, r2bcMin), r2MidTmp = max(r2a, r2bcMin);
    float2 r2Med = min(r2MidTmp, r2bcMax), r2Max = max(r2MidTmp, r2bcMax);

    // Median of 9 = median(max(row mins), med(row meds), min(row maxes))
    float2 maxOfMins = max(max(r0Min, r1Min), r2Min);
    float2 minOfMaxs = min(min(r0Max, r1Max), r2Max);
    float2 m12Min = min(r1Med, r2Med), m12Max = max(r1Med, r2Med);
    float2 medOfMeds = min(max(r0Med, m12Min), m12Max);

    float2 abMin = min(medOfMeds, minOfMaxs), abMax = max(medOfMeds, minOfMaxs);
    float2 med = min(max(maxOfMins, abMin), abMax);
    exportedMotion[p] = all(isfinite(med)) ? med : float2(0.0, 0.0);
}
