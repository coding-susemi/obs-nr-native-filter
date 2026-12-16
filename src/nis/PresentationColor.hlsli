// SPDX-License-Identifier: GPL-3.0-only
// Custom (完整 B): Dolby Vision per-pixel highlight expansion.
//
// 257 entries of "nits of lift", packed four to a float4 (entry k -> k>>2, lane
// k&3) and sent as a constant-buffer root descriptor, not a texture: the host
// rebuilds the whole table every frame, and a dynamic index into a cbuffer is a
// constant load rather than a sampled fetch. The table is derived on the CPU
// (veyra/pipeline/DoviEnhancedCurve.h) from the same L1 levels the follow curve
// uses, so nothing here has to know about Dolby Vision itself.
cbuffer DoviExpansionTable : register(b1)
{
    float4 doviExtra[65];   // 260 floats; entries 0..256 are used
    // CB1's colour restraint: the 65-point circular hue table follows the
    // expansion entries, then the two global coefficients.
    float4 doviHue[17];     // 65 floats used
    float4 doviColor;       // x=chroma, y=saturation, z=1 when the table is live
};


// ST2084 encode, matching cm4NitsToPq on the CPU side.
float DoviPq(float nits)
{
    const float y = pow(saturate(nits / 10000.0), 2610.0 / 16384.0);
    return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 2523.0 / 32.0);
}


float DoviExtraAt(int k)
{
    const float4 v = doviExtra[k >> 2];
    const int lane = k & 3;
    return lane == 0 ? v.x : (lane == 1 ? v.y : (lane == 2 ? v.z : v.w));
}

// CB1's cb1_dv_enhanced_pixel: look the lift up by the BT.2020 luminance, turn it
// into a ratio of that luminance, restrain it by the creative anchors' colour
// table, then cap the ratio with a soft knee so the expansion
// never overshoots the display ceiling in a single step. `dvp.x` is the master peak the table is indexed against, `dvp.y`
// the ceiling the picture may reach.

float DoviHueAt(int k)
{
    const float4 v = doviHue[k >> 2];
    const int lane = k & 3;
    return lane == 0 ? v.x : (lane == 1 ? v.y : (lane == 2 ? v.z : v.w));
}

// CB1's chroma gate. The lift is one luminance gain across all three channels, so
// a saturated highlight would carry its colour past what the display can show.
// Returns the fraction of the lift that survives, bounded to [0.65, 1]; neutral
// greys bypass the transform, exactly like doviColorRestraint() on the CPU.
float DoviColorRestraint(float3 nits, float masterNits)
{
    if (doviColor.z < 0.5) return 1.0;
    if (all(nits == nits.rrr)) return 1.0;
    static const float3x3 rgb2lms = {
        0.4122214708, 0.5363325363, 0.0514459929,
        0.2119034982, 0.6806995451, 0.1073969566,
        0.0883024619, 0.2817188376, 0.6299787005
    };
    const float3 lms = mul(rgb2lms, max(nits, 0.0));
    const float3 v = float3(DoviPq(lms.x), DoviPq(lms.y), DoviPq(lms.z));
    const float intensity = dot(v, float3(0.4, 0.4, 0.2));
    if (!(intensity > 1e-6)) return 1.0;
    const float ct = dot(v, float3(4.455, -4.851, 0.396));
    const float cp = dot(v, float3(0.8056, 0.3572, -1.1628));
    const float gate = smoothstep(0.0, 0.15, length(float2(ct, cp)) / intensity);
    const float z = saturate(intensity / DoviPq(masterNits));
    const float pos = (atan2(cp, ct) + 3.14159265) / 6.2831853 * 64.0;
    // clamp, not min: atan2 can return NaN for (0,0) input, and min() would keep a
    // negative index that reads doviHue out of bounds. idx+1 below needs 0..63.
    const int idx = clamp(int(pos), 0, 63);
    const float frac = saturate(pos - float(idx));
    const float hue = lerp(DoviHueAt(idx), DoviHueAt(idx + 1), frac);
    const float severity = doviColor.x * abs(2.0 * z - 1.0) + doviColor.y + hue;
    return max(0.65, 1.0 / (1.0 + 0.5 * gate * severity));
}

float3 DoviExpand(float3 nits, float4 dvp)
{
    const float y = dot(nits, float3(.2627, .6780, .0593));
    // Custom: the negated comparisons are the NaN-safe form. "y <= 10.0" is false
    // for NaN, so a NaN pixel (16F working texture, FG/NR/XeSS upstream may produce
    // one) would fall through, saturate(NaN) is undefined, and int(u) can be negative
    // - which indexes the b1 constant buffer out of bounds. "!(y > 10.0)" is true for
    // NaN and returns early, exactly like the CPU reference in DoviEnhancedCurve.h.
    if (!(y > 10.0) || !(dvp.x > 10.0)) return nits;
    const float u = saturate((y - 10.0) / max(dvp.x - 10.0, 1e-3)) * 256.0;
    // clamp, not min: min() would keep a negative index if u ever came out negative.
    const int index = clamp(int(u), 0, 255);
    float extra = lerp(DoviExtraAt(index), DoviExtraAt(index + 1), u - float(index));
    if (!(extra > 0.0)) return nits;
    // CB1 applies the colour gate before the soft knee.
    extra *= DoviColorRestraint(nits, dvp.x);
    // The knee is measured on the brightest channel, so a saturated highlight is
    // protected exactly like a neutral one.
    const float peak = max(max(nits.r, nits.g), nits.b);
    const float headroom = max(0.0, dvp.y / max(peak, 1e-3) - 1.0);
    const float knee = 0.9 * headroom, width = 0.1 * headroom;
    float delta = extra / y;   // the lift as a multiple of this pixel's luminance
    if (delta > knee) {
        const float tail = delta - knee;
        delta = knee + (width + tail > 0.0 ? width * tail / (width + tail) : 0.0);
    }
    return nits * (1.0 + delta);
}

// Lift the shadows without touching the highlights, move the mid-gray reference
// with the peak held fixed, then roll off and cap the top end.
float HdrCurveLuminance(float nits, float4 c0, float4 c1)
{
    // c1.y packs the ceiling in its integer part and the shoulder shape in its
    // fraction (+0.5 = BT.2390). Unpack once, up front: the mid-gray gamma below
    // needs the ceiling before the shoulder does. It used to live in c1.w, but
    // c1.w is the DV guard's envelope and is overwritten every frame, so the
    // shape never survived a real playback.
    const float ceiling = floor(c1.y);
    const int mode = (c1.y - ceiling >= 0.25) ? 1 : 0;
    if (c0.x != 0.0 && c0.y > 0.0) {
        const float w = saturate(1.0 - nits / c0.y);
        nits *= 1.0 + w * w * (exp2(c0.x) - 1.0);
    }
    if (c0.z > 0.0 && abs(c0.z - 203.0) > 0.5) {
        const float peak = ceiling > 0.0 ? ceiling : 1000.0;
        if (peak > c0.z + 1.0) {
            const float g = log(c0.z / peak) / log(203.0 / peak);
            nits = peak * pow(max(nits / peak, 0.0), g);
        }
    }
    // Custom (2026-12-01): highlight roll-off shape, selectable like mpv's
    // --tone-mapping. c1.w carries the mode (the slot was always 0.0 before):
    //   0 = the original rational soft knee (Veyra's own, kept as the default so
    //       every saved setting renders exactly as before)
    //   1 = BT.2390 Hermite-spline roll-off, the construction mpv's `bt2390` uses
    //
    // Both start compressing at c0.w and reach the ceiling smoothly; only the
    // shape between them differs. The rational knee's falloff is tuned by
    // rollOffPercent (c1.x); BT.2390 derives the whole segment from (knee, peak)
    // and therefore ignores c1.x.
    if (c0.w > 0.0 && nits > c0.w) {
        if (mode == 1) {
            // ITU-R BT.2390 EETF, Hermite-spline segment.
            //
            // Over [knee, peak] the curve must leave the knee with slope 1 (so the
            // detail just below it is untouched) and arrive at the peak with slope 0.
            // Writing x for the position across that segment, the cubic Hermite
            // basis gives
            //     P(x) = h00*ks + h10*(1-ks) + h01*1 + h11*0
            // with ks the knee as a fraction of the peak and the (1-ks) factor on the
            // entry tangent converting a slope of 1 into x-space.
            //
            // Solved exactly, this simplifies to the closed form below - evaluated
            // numerically before writing it down: monotonic, f(ks)=ks, f(1)=1, and
            // f'(ks)=1. It is NOT a smoothstep (that differs by ~0.013 mid-segment),
            // which is why the Hermite form is written out rather than approximated.
            //
            // 2026-12-02 (audit A/E): the peak is c0.w + c1.x, NOT the hard ceiling.
            // c1.x is `peak - start` in this mode (the CPU stops multiplying by
            // rollOffPercent here), and that `peak` is the one followDovi /
            // content-peak actually computed for this frame. Reading the ceiling
            // instead pinned the shoulder to the 1000-nit fallback whenever the
            // user had not set a hard cap, which is exactly when the dynamic
            // closing point matters most. The hard ceiling still applies at the end.
            const float peak = c0.w + c1.x;
            if (peak > c0.w + 1.0) {
                const float ks = saturate(c0.w / peak);
                const float t = saturate(nits / peak);
                if (t > ks) {
                    const float denom = max(1.0 - ks, 1e-4);
                    const float x = saturate((t - ks) / denom);
                    const float x2 = x * x;
                    const float x3 = x2 * x;
                    const float h00 = 2.0 * x3 - 3.0 * x2 + 1.0;
                    const float h10 = x3 - 2.0 * x2 + x;
                    const float h01 = -2.0 * x3 + 3.0 * x2;
                    const float spline = h00 * ks + h10 * (1.0 - ks) + h01;
                    nits = peak * saturate(spline);
                }
            }
        } else if (c1.x > 0.0) {
            nits = c0.w + (nits - c0.w) / (1.0 + (nits - c0.w) / c1.x);
        }
    }
    if (ceiling > 0.0) nits = min(nits, ceiling);
    return nits;
}

float3 HdrCurve(float3 nits, float4 c0, float4 c1)
{
    // A per-channel gamma/knee changes hue and clipping negative scRGB removes
    // BT.2020 colors outside BT.709. Apply one luminance gain to all components.
    const float y = dot(nits, float3(.212639, .715169, .072192));
    if (y <= 1e-6) return nits;
    float3 mapped = nits * (HdrCurveLuminance(y, c0, c1) / y);
    // Same unpacking as HdrCurveLuminance: c1.y is ceiling (+0.5 if BT.2390).
    const float ceiling = floor(c1.y);
    if (ceiling > 0.0) {
        const float3 rgb2020 = HdrTo2020(mapped);
        const float peak = max(max(rgb2020.r, rgb2020.g), rgb2020.b);
        if (peak > ceiling) mapped *= ceiling / peak;
    }
    return mapped;
}
