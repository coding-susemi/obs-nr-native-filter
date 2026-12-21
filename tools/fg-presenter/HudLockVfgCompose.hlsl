// SPDX-License-Identifier: GPL-3.0-only
// Adapted from Veyra 2.2.6 shaders/HudLockVfgCompose.hlsl (GPL-3.0-only).
// VFG sees the two intact pictures. Work only on generated pixels supported
// by fixed contours in those same pictures. Never re-use a previous HUD crop.
#include "HudLockWeight.hlsli"
#include "HudPanel.hlsli"

Texture2D<float4> olderTex : register(t0);
Texture2D<float4> newerTex : register(t1);
Texture2D<float4> stateTex : register(t2);
Texture2D<uint> corners : register(t3);
Texture2D<float> dynamicMask : register(t4);
RWTexture2D<float4> generatedTex : register(u0);
cbuffer Constants : register(b0) {
    uint width, height, outputMode, panelGrid;
    uint dynamicCell, useNewer, flags, tBits;
};

float3 perceptual(float3 v) { return outputMode == 1u ? sqrt(max(v, 0.0) / 2.5) : v; }
float maximum(float3 d) { return max(max(d.x, d.y), d.z); }
// Each row is a 32-bit bitmap: the tile plus an eight-pixel outline on each
// side. Match whole strokes without a large per-pixel texture search.
groupshared uint strokes[32];

// A compass marker can ride astride the border. Look along the rim for a
// compact, high-contrast symbol in either input. Cover both its old and its
// new footprint, including a marker rounding a corner, not the whole margin.
bool rimSymbol(int2 p, int2 tangent, int reach) {
    float2 low = float2(1.0, 1.0), high = float2(0.0, 0.0);
    [unroll] for (int i = -4; i <= 4; ++i) {
        int2 q = clamp(p + tangent * (i * reach / 4), int2(0, 0), int2(int(width), int(height)) - 1);
        const float3 luma = float3(0.2126, 0.7152, 0.0722);
        float2 pair = float2(dot(perceptual(olderTex[q].rgb), luma), dot(perceptual(newerTex[q].rgb), luma));
        low = min(low, pair);
        high = max(high, pair);
    }
    return any(high - low > 0.30);
}

// Fit a continuous displacement field at the intermediate time. Each anchor
// describes B - A and lives at B. Move it back by (1-t) of that displacement.
float2 panelFlow(float2 p, float4 box, uint corner, float t) {
    int2 grid = int2(int(panelGrid & 255u), int((panelGrid >> 8u) & 255u));
    float2 spacing = (box.zw - box.xy) / float2(grid);
    float2 cell = (p - box.xy) / spacing - 0.5;
    float3 sum = float3(0.0, 0.0, 0.0);
    float3 icon = float3(0.0, 0.0, 0.0);
    float unit = min(box.z - box.x, box.w - box.y) / 168.0;
    [loop] for (int j = 0; j < 16; ++j) {
        int2 q = int2(floor(cell)) + int2(j % 4, j / 4) - 1;
        if (any(q < 0) || any(q >= grid)) continue;
        uint bits = corners[uint2(corner, (panelGrid >> 16u) + uint(q.y * grid.x + q.x))];
        float2 motion = float2(float(bits & 255u), float((bits >> 8u) & 255u)) - 128.0;
        if ((bits & 0x80000000u) != 0u) {
            float2 loc = round(box.xy + (float2(q) + 0.5) * spacing);
            loc += (float2(float((bits >> 16u) & 31u), float((bits >> 21u) & 31u)) - 16.0) * unit;
            // Layout packs an icon's midpoint and twice its displacement.
            motion *= 0.5;
            float2 diff = abs(loc + (t - 0.5) * motion - p);
            float reach = float((bits >> 26u) & 31u) * unit;
            float w = 1.0 - smoothstep(reach + unit, reach + 5.0 * unit, max(diff.x, diff.y));
            if (w > icon.z) icon = float3(motion, w);
            bits = 12000u << 16u;
        }
        float2 delta = float2(q) - cell - motion * (1.0 - t) / spacing;
        float weight = float(bits >> 16u) * exp2(-1.15 * dot(delta, delta));
        sum += float3(motion, 1.0) * weight;
    }
    return lerp(sum.xy / max(sum.z, 1.0), icon.xy, icon.z);
}

float3 samplePanel(Texture2D<float4> tex, float2 q) {
    q = clamp(q, float2(0.0, 0.0), float2(float(width), float(height)) - 1.0);
    int2 p = int2(floor(q));
    int2 p1 = min(p + int2(1, 1), int2(int(width) - 1, int(height) - 1));
    float2 f = frac(q);
    return lerp(lerp(tex[p].rgb, tex[int2(p1.x, p.y)].rgb, f.x),
                lerp(tex[int2(p.x, p1.y)].rgb, tex[p1].rgb, f.x), f.y);
}

// Continue the same warp right up to the rim. Switching between A and B
// whenever a lookup crosses the frame would cut traversing lines into strips.
float2 clipPanel(float2 q, float4 box, float inset) {
    float r = min(box.z - box.x, box.w - box.y) * 0.09;
    float2 center = clamp(q, box.xy + r, box.zw - r);
    float2 delta = q - center;
    return center + delta * saturate((r - inset) / max(length(delta), 0.001));
}

bool onSymbol(uint2 p, float4 box) {
    float2 halfSize = 0.5 * (box.zw - box.xy);
    float shortAxis = min(halfSize.x, halfSize.y);
    float radius = shortAxis * 0.18;
    float2 delta = float2(p) - 0.5 * (box.xy + box.zw);
    float2 gap = abs(delta) - halfSize;
    int reach = int(ceil(shortAxis * 0.115));
    if (any(gap > float(reach)) || all(gap < float(-reach))) return false;
    int2 border = int2(delta.x < 0.0 ? int(box.x) : int(box.z), delta.y < 0.0 ? int(box.y) : int(box.w));
    if (gap.x >= -radius && rimSymbol(int2(border.x, int(p.y)), int2(0, 1), reach)) return true;
    if (gap.y >= -radius && rimSymbol(int2(int(p.x), border.y), int2(1, 0), reach)) return true;
    return false;
}

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 lane : SV_GroupThreadID, uint3 id : SV_DispatchThreadID) {
    const uint2 size = uint2(width, height);
    const uint2 base = group.xy * 16u;
    const uint corner = uint((base.x + 8u) * 2u >= width) + 2u * uint((base.y + 8u) * 2u >= height);
    const uint life = corners[uint2(corner, 0u)];
    // Select the nearest point to the outer corner of this tile. Every lane
    // must agree about running the shared-memory pass, including padded lanes.
    const uint2 outer = min(size - 1u, base + uint2((corner & 1u) != 0u ? 15u : 0u, (corner & 2u) != 0u ? 15u : 0u));
    const bool moving = life != 0u && (flags & 2u) == 0u && inHudLockCorner(outer, width, height);
    if (moving) {
        uint tid = lane.y * 16u + lane.x;
        if (tid < 32u) strokes[tid] = 0u;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint j = 0u; j < 4u; ++j) {
            uint i = tid + j * 256u;
            uint2 xy = uint2(i % 32u, i / 32u);
            int2 q = clamp(int2(base + xy) - 8, int2(0, 0), int2(size) - 1);
            float4 s = stateTex[q];
            // The same stroke can be surrounded by flat road on one side and
            // moving buildings on the other. Use camera evidence for the pair
            // instead of punching independent motion holes through each glyph.
            bool strong = s.x >= 0.30 && s.y >= 0.25 && (s.x >= 0.65 || s.w >= 0.35);
            bool sustained = s.x >= 0.83 && s.w >= 0.22 &&
                             (s.y >= 0.135 || (s.y >= 0.045 && abs(s.z) >= 0.84));
            if (strong || sustained) InterlockedOr(strokes[xy.y], 1u << xy.x);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(id.xy >= size)) return;
    uint2 p = id.xy;
    [branch] if (dynamicCell != 0u) {
        if (dynamicMask[p / dynamicCell] > 0.5) {
            float3 hud = (useNewer != 0u) ? newerTex[p].rgb : olderTex[p].rgb;
            generatedTex[p] = float4(hud, generatedTex[p].a);
            return;
        }
    }
    if ((flags & 2u) != 0u || !inHudLockCorner(p, width, height)) return;

    float t = saturate(asfloat(tBits));
    uint hi = corners[uint2(corner, 2u)];
    if (hi != 0u) {
        // Verified panel motion is independent of the external camera.
        uint lo = corners[uint2(corner, 1u)];
        float4 box = float4(float(lo & 65535u), float(lo >> 16u), float(hi & 65535u), float(hi >> 16u));
        float2 pf = float2(p);
        float edge = panelDistance(pf, box);
        float inset = max(1.0, float(height) / 720.0);
        float2 markA = markerCenter(corners[uint2(corner, 3u)]);
        float2 markB = markerCenter(corners[uint2(corner, 4u)]);
        uint metadata = corners[uint2(corner, 5u)];
        float radius = float(metadata & 255u) * 0.5;
        uint transition = metadata & kTransitionMask;
        if (transition != 0u) {
            // OBS sees a finished frame: feather the join past
            // its displaced edge so the old silhouette cannot show through.
            float distance = radius > 0.0 ? min(edge, length(pf - markB) - radius) : edge;
            float reach = min(box.z - box.x, box.w - box.y) * 0.20;
            float weight = 1.0 - smoothstep(0.45 * reach, reach, distance);
            if (weight > 0.0) {
                float4 g = generatedTex[p];
                generatedTex[p] = float4(lerp(g.rgb, newerTex[p].rgb, weight), g.a);
                return;
            }
        }
        bool track = (transition == 0u) && radius > 0.0;
        float2 pos = lerp(markA, markB, t);
        if (track && length(pf - pos) <= radius + 1.75) {
            // Translate the whole symbol on the pixel grid to keep its strokes sharp.
            generatedTex[p] = float4(samplePanel(newerTex, pf + round(markB - pos)), generatedTex[p].a);
            return;
        }
        bool symbol = (transition == 0u) && !track && onSymbol(p, box);
        if (edge <= inset || symbol) {
            float3 hud = t >= 0.5 ? newerTex[p].rgb : olderTex[p].rgb;
            if (panelGrid != 0u && !symbol) {
                bool interior = edge < -inset;
                // p = A + t*d = B - (1-t)*d. Prefer B unless its tap hits the marker.
                float2 d = interior ? panelFlow(pf, box, corner, t) : float2(0.0, 0.0);
                float2 b = interior ? clipPanel(pf + (1.0 - t) * d, box, inset) : pf;
                float2 a = interior ? clipPanel(pf - t * d, box, inset) : pf;
                float clear = radius + max(1.5, inset);
                if (!track || length(b - markB) > clear) hud = samplePanel(newerTex, b);
                else if (length(a - markA) > clear) hud = samplePanel(olderTex, a);
                else if (length(pf - markA) > clear) hud = olderTex[p].rgb;
                else {
                    float2 tangent = abs(markB.x - markA.x) >= abs(markB.y - markA.y) ? float2(1.0, 0.0) : float2(0.0, 1.0);
                    float signAlong = dot(pf - pos, tangent) < 0.0 ? -1.0 : 1.0;
                    hud = samplePanel(newerTex, pf + signAlong * tangent * (clear + 1.0));
                }
            }
            generatedTex[p] = float4(hud, generatedTex[p].a);
            return;
        }
        if (track && edge > inset && edge < radius * 3.0) {
            // Clear only the old silhouettes and unsupported dark streaks
            // immediately around a moving symbol. Never freeze a whole strip.
            float da = length(pf - markA), db = length(pf - markB);
            if (min(da, db) < radius * 6.0) {
                float3 a = olderTex[p].rgb, b = newerTex[p].rgb;
                float4 g = generatedTex[p];
                float3 excess = min(perceptual(a), perceptual(b)) - perceptual(g.rgb);
                float w = smoothstep(0.018, 0.060, maximum(excess));
                if (min(da, db) <= radius + inset) w = 1.0;
                if (w > 0.0) {
                    float3 clean = db > radius + inset ? b : a;
                    if (max(da, db) <= radius + inset)
                        clean = samplePanel(newerTex, markB + (pf - pos) / max(length(pf - pos), 1.0) * (radius + inset + 1.0));
                    generatedTex[p] = float4(lerp(g.rgb, clean, w), g.a);
                }
                return;
            }
        }
        if (track && min(length(pf - markA), length(pf - markB)) < radius + inset) return;
    }

    if (!moving) return;
    const uint r = clamp((height + 135u) / 270u, 2u, 8u);
    uint columns = ((1u << (r * 2u + 1u)) - 1u) << (lane.x + 8u - r);
    uint support = 0u;
    [loop] for (uint y = lane.y + 8u - r; y <= lane.y + 8u + r && support < r; ++y)
        support += countbits(strokes[y] & columns);
    if (support < r) return;
    float3 a = olderTex[p].rgb;
    float3 b = newerTex[p].rgb;
    // Release on movement or disappearance. Stable AA and glyph interiors
    // retain their screen coordinates even next to high-velocity flow.
    float change = maximum(abs(perceptual(a) - perceptual(b)));
    float w = 1.0 - smoothstep(0.022, 0.070, change);
    // Nearby scenery can happen to match at A and B during a fast pan even
    // when its midpoint is different. Demand history for flat interiors and
    // use two-frame contrast to retain the AA fringe of a proven stroke.
    float4 self = stateTex[p];
    float outline = smoothstep(0.04, 0.14, self.y) * smoothstep(0.08, 0.29, self.x);
    w *= max(outline, smoothstep(0.26, 0.65, self.x));
    if (w > 0.0) {
        float4 g = generatedTex[p];
        generatedTex[p] = float4(lerp(g.rgb, lerp(a, b, t), w), g.a);
    }
}
