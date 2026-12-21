// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {
UINT imageWords(UINT width, UINT height, DXGI_FORMAT fmt)
{
    return width * height * (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2u : 1u);
}

void setEncodedPixel(Image& img, UINT width, UINT x, UINT y, DXGI_FORMAT fmt, float v)
{
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        using DirectX::PackedVector::XMConvertFloatToHalf;
        const uint16_t channel = XMConvertFloatToHalf(v);
        const uint16_t a = XMConvertFloatToHalf(1.0f);
        const size_t idx = (size_t(y) * width + x) * 2u;
        img[idx] = UINT(channel) | (UINT(channel) << 16u);
        img[idx + 1u] = UINT(channel) | (UINT(a) << 16u);
        return;
    }
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
        const UINT c = static_cast<UINT>(std::lround(clamped * 1023.0f));
        img[size_t(y) * width + x] = (3u << 30u) | c | (c << 10u) | (c << 20u);
        return;
    }
    const UINT c = static_cast<UINT>(std::lround(clamped * 255.0f));
    img[size_t(y) * width + x] = 0xff000000u | c | (c << 8u) | (c << 16u);
}

float readEncodedLuma(const Image& img, UINT width, UINT x, UINT y, DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const uint16_t channel = static_cast<uint16_t>(img[(size_t(y) * width + x) * 2u] & 0xffffu);
        return DirectX::PackedVector::XMConvertHalfToFloat(channel);
    }
    if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM)
        return float(img[size_t(y) * width + x] & 1023u) / 1023.0f;
    return float(img[size_t(y) * width + x] & 255u) / 255.0f;
}

bool sameEncodedPixel(const Image& lhs, const Image& rhs, UINT width, UINT x, UINT y, DXGI_FORMAT fmt)
{
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const size_t idx = (size_t(y) * width + x) * 2u;
        return lhs[idx] == rhs[idx] && lhs[idx + 1u] == rhs[idx + 1u];
    }
    const size_t idx = size_t(y) * width + x;
    return lhs[idx] == rhs[idx];
}

Image fillEncoded(UINT width, UINT height, DXGI_FORMAT fmt, float v)
{
    Image img(imageWords(width, height, fmt));
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x)
            setEncodedPixel(img, width, x, y, fmt, v);
    return img;
}

UINT minimapPatternByte(int ux, int uy)
{
    if (ux >= 86 && ux <= 95) return 208u; // crisp bright vertical road (centroid 90.5)
    if (uy >= 380 && uy <= 385) return 180u; // horizontal cross-road
    const double v = 92.0 + 26.0 * std::sin(double(ux) * 0.11 + double(uy) * 0.07) +
                     22.0 * std::cos(double(ux) * 0.23 - double(uy) * 0.17);
    return static_cast<UINT>(std::clamp(static_cast<int>(std::lround(v)), 56, 136));
}

void vfgFixedHudStrokesForFormat(Device& d, DXGI_FORMAT fmt, const char* tag)
{
    // Non-multiple-of-16 dimensions also exercise partially populated 16x16 thread groups.
    constexpr UINT W = 803u, H = 451u;
    Scene s(d, fmt, {true, false, false, VfgHudLock::StaticMode::VfgPair}, W, H);
    require(s.lock.keeps_inputs_intact(), "VfgPair must keep VFG inputs intact");
    const Image placeholder = fillEncoded(W, H, fmt, 0.50f);
    d.transfer(s.g.get(), placeholder);

    auto makeScene = [&](UINT i, bool closed, bool still, bool prompt) {
        Image img(imageWords(W, H, fmt));
        for (UINT y = 0; y < H; ++y) {
            for (UINT x = 0; x < W; ++x) {
                const bool local = x > 335u && x < 455u && y > 170u && y < 310u;
                float c = (((still && !local) ? 0u : i) & 1u) ? 0.58f : 0.19f;
                if (x >= 24u && x <= 176u && y >= 337u && y <= 429u) {
                    const bool border = x == 24u || x == 176u || y == 337u || (closed && y == 429u);
                    c = border ? 0.95f : ((i & 1u) ? 0.13f : 0.38f);
                }
                const UINT marker = (i & 1u) ? 78u : 66u;
                if (closed && x >= marker - 3u && x <= marker + 3u && y >= 426u && y <= 432u) c = 0.02f;
                if (prompt && x >= 690u && x < 765u && y >= 390u && y < 425u)
                    c = ((x / 4u) % 2u) ? 0.93f : 0.05f;
                setEncodedPixel(img, W, x, y, fmt, c);
            }
        }
        return img;
    };

    Image prevImg = makeScene(0u, true, false, true);
    d.transfer(s.a.get(), prevImg);
    Image currImg;
    for (UINT i = 0; i < 10u; ++i) {
        currImg = makeScene(i, true, false, true);
        d.transfer(s.b.get(), currImg);
        const auto ticket = s.prepare(i % 2u, i == 0u);
        if (i == 9u) {
            require(s.lock.vfg_layout(ticket) == nullptr, "VfgPair must not expose VfgHigh2x panel layout");
            // 1. VFG model inputs must be bit-identical to originals (zero HUD pre-inpaint).
            require(d.transfer(s.lock.input(ticket, 0u)) == prevImg, "VfgPair modified older FG input");
            require(d.transfer(s.lock.input(ticket, 1u)) == currImg, "VfgPair modified newer FG input");

            const auto half = s.display(ticket, 0.5f);
            const auto early = s.display(ticket, 0.25f);

            // 2. Quantitative A/B fixed HUD stroke error reduction vs corrupted G.
            double rawErrSum = 0.0, protErrSum = 0.0;
            UINT strokePixels = 0u;
            for (UINT y = 394u; y < 421u; ++y) {
                for (UINT x = 694u; x < 761u; ++x) {
                    const float truth = readEncodedLuma(currImg, W, x, y, fmt);
                    const float rawG = readEncodedLuma(placeholder, W, x, y, fmt);
                    const float prot = readEncodedLuma(half, W, x, y, fmt);
                    rawErrSum += std::abs(double(rawG) - double(truth));
                    protErrSum += std::abs(double(prot) - double(truth));
                    ++strokePixels;
                }
            }
            const double rawMad = rawErrSum / double(strokePixels);
            const double protMad = protErrSum / double(strokePixels);
            require(rawMad >= 0.35, "VfgPair test baseline stroke error too small");
            require(protMad <= 0.01 && protMad < rawMad * 0.05, "VfgPair stroke MAD reduction failed");

            // 3. Framed panel holds one consistent timestamp across its interior in VfgPair.
            bool continuous = true;
            for (UINT y = 345u; y < 422u; ++y)
                for (UINT x = 36u; x < 164u; ++x)
                    continuous &= sameEncodedPixel(half, currImg, W, x, y, fmt) &&
                                  sameEncodedPixel(early, prevImg, W, x, y, fmt);
            require(continuous, "VfgPair framed panel timestamp discontinuity");

            // 4. Rim marker stays whole without extending the whole strip, and gameplay stays untouched.
            require(sameEncodedPixel(half, currImg, W, 78u, 431u, fmt) &&
                    sameEncodedPixel(half, currImg, W, 66u, 431u, fmt) &&
                    sameEncodedPixel(early, prevImg, W, 66u, 431u, fmt) &&
                    sameEncodedPixel(half, placeholder, W, 116u, 431u, fmt),
                    "VfgPair rim marker extent mismatch");
            require(sameEncodedPixel(half, placeholder, W, 190u, 400u, fmt) &&
                    sameEncodedPixel(half, placeholder, W, 420u, 235u, fmt),
                    "VfgPair touched moving gameplay outside HUD");
            std::printf("VfgPair[%s]: intactInputs=1 strokeMAD raw=%.4f protected=%.4f panel=1 PASS\n",
                tag, rawMad, protMad);
        }
        s.release(ticket);
        std::swap(s.a, s.b);
        prevImg = currImg;
    }

    // Short camera stop keeps verified panel alive; open shape & disappeared prompt release immediately.
    for (UINT i = 10u; i <= 11u; ++i) {
        currImg = makeScene(i, true, true, true);
        d.transfer(s.b.get(), currImg);
        const auto t = s.prepare(i % 2u);
        if (i == 11u)
            require(sameEncodedPixel(s.display(t, 0.5f), currImg, W, 92u, 386u, fmt),
                "VfgPair dropped verified panel on short camera stop");
        s.release(t);
        std::swap(s.a, s.b);
    }
    currImg = makeScene(12u, false, true, false);
    d.transfer(s.b.get(), currImg);
    const auto openT = s.prepare(0u);
    const auto openOut = s.display(openT, 0.5f);
    require(sameEncodedPixel(openOut, placeholder, W, 92u, 386u, fmt) &&
            sameEncodedPixel(openOut, placeholder, W, 708u, 407u, fmt),
            "VfgPair failed immediate release on open panel / disappeared prompt");
    s.release(openT);
    std::swap(s.a, s.b);

    // Reset clears complete layout; idle camera with local animation must never lock.
    currImg = makeScene(13u, true, true, true);
    d.transfer(s.b.get(), currImg);
    const auto resetT = s.prepare(1u, true);
    require(s.display(resetT, 0.5f) == placeholder, "VfgPair reset did not clear layout");
    s.release(resetT);
    std::swap(s.a, s.b);
    for (UINT i = 14u; i < 29u; ++i) {
        currImg = makeScene(i, true, true, true);
        d.transfer(s.b.get(), currImg);
        const auto t = s.prepare(i % 2u);
        if (i == 28u) require(s.display(t, 0.5f) == placeholder, "VfgPair locked idle camera with local animation");
        s.release(t);
        std::swap(s.a, s.b);
    }
}

void vfgClosedMovingMinimap(Device& d)
{
    constexpr UINT W = 803u, H = 451u;
    Scene highS(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, VfgHudLock::StaticMode::VfgHigh2x}, W, H);
    Scene pairS(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, VfgHudLock::StaticMode::VfgPair}, W, H);
    const Image badGen(W * H, gray(128u));
    d.transfer(highS.g.get(), badGen);
    d.transfer(pairS.g.get(), badGen);

    auto makeMapFrame = [&](UINT bgByte, int mapShift) {
        Image img(W * H, gray(bgByte));
        for (UINT y = 337u; y <= 429u; ++y) {
            for (UINT x = 24u; x <= 176u; ++x) {
                const bool border = x == 24u || x == 176u || y == 337u || y == 429u;
                img[y * W + x] = gray(border ? 242u : minimapPatternByte(int(x) - mapShift, int(y)));
            }
        }
        return img;
    };

    const Image frameA = makeMapFrame(48u, 0);
    const Image frameB = makeMapFrame(148u, 6);
    const Image truthMid = makeMapFrame(98u, 3);
    d.transfer(highS.a.get(), frameA);
    d.transfer(pairS.a.get(), frameA);

    for (UINT i = 0u; i <= 9u; ++i) {
        const Image& frame = (i & 1u) ? frameB : frameA;
        d.transfer(highS.b.get(), frame);
        d.transfer(pairS.b.get(), frame);
        const auto tHigh = highS.prepare(i % 2u, i == 0u);
        const auto tPair = pairS.prepare(i % 2u, i == 0u);
        if (i == 9u) {
            require(highS.lock.vfg_layout(tHigh) != nullptr, "VfgHigh2x must expose panel layout");
            require(pairS.lock.vfg_layout(tPair) == nullptr, "VfgPair must not expose panel layout");
            require(d.transfer(highS.lock.input(tHigh, 0u)) == frameA &&
                    d.transfer(highS.lock.input(tHigh, 1u)) == frameB,
                    "VfgHigh2x modified intact VFG inputs");
            const Image outHigh = highS.display(tHigh, 0.5f);
            const Image outPair = pairS.display(tPair, 0.5f);

            double errHighMid = 0.0, errPairMid = 0.0, errHighA = 0.0, errHighB = 0.0, errRawG = 0.0;
            double sumXHigh = 0.0, massHigh = 0.0, sumXPair = 0.0, massPair = 0.0;
            UINT count = 0u;
            for (UINT y = 350u; y <= 416u; ++y) {
                for (UINT x = 40u; x <= 160u; ++x) {
                    const double hVal = double(outHigh[y * W + x] & 255u);
                    const double pVal = double(outPair[y * W + x] & 255u);
                    const double mVal = double(truthMid[y * W + x] & 255u);
                    const double aVal = double(frameA[y * W + x] & 255u);
                    const double bVal = double(frameB[y * W + x] & 255u);
                    errHighMid += std::abs(hVal - mVal);
                    errPairMid += std::abs(pVal - mVal);
                    errHighA += std::abs(hVal - aVal);
                    errHighB += std::abs(hVal - bVal);
                    errRawG += std::abs(128.0 - mVal);
                    ++count;
                    if (y >= 352u && y <= 374u && x >= 76u && x <= 112u) {
                        if (hVal > 190.0) { sumXHigh += double(x); massHigh += 1.0; }
                        if (pVal > 190.0) { sumXPair += double(x); massPair += 1.0; }
                    }
                }
            }
            errHighMid /= double(count);
            errPairMid /= double(count);
            errHighA /= double(count);
            errHighB /= double(count);
            errRawG /= double(count);
            require(massHigh > 100.0 && massPair > 100.0, "minimap road centroid mass missing");
            const double centroidHigh = sumXHigh / massHigh;
            const double centroidPair = sumXPair / massPair;
            std::printf("VfgHigh2x minimap: highMidMAD=%.3f pairMidMAD=%.3f highVsA=%.3f highVsB=%.3f rawMAD=%.3f centroidHigh=%.3f centroidPair=%.3f\n",
                errHighMid, errPairMid, errHighA, errHighB, errRawG, centroidHigh, centroidPair);
            require(errHighMid <= 2.0, "VfgHigh2x minimap interior interpolation MAD too high");
            require(errPairMid >= 10.0 && errHighA >= 10.0 && errHighB >= 10.0 && errRawG >= 30.0,
                "minimap A/B motion separation too small");
            require(errHighMid < errPairMid * 0.20 && errHighMid < errRawG * 0.10,
                "VfgHigh2x did not beat frozen VfgPair / raw G");
            require(std::abs(centroidHigh - 93.5) <= 0.5, "VfgHigh2x minimap road did not interpolate to midpoint");
            require(std::abs(centroidPair - 96.5) <= 0.5, "VfgPair minimap baseline did not snap to newer frame");
        }
        highS.release(tHigh);
        pairS.release(tPair);
        std::swap(highS.a, highS.b);
        std::swap(pairS.a, pairS.b);
    }
}

void vfgEscapedHudSamplesAndToggle(Device& d)
{
    constexpr UINT W = 803u, H = 451u;
    Scene s(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, VfgHudLock::StaticMode::VfgHigh2x}, W, H);

    auto makeRimFrame = [&](UINT bgByte, UINT markerX, bool showPanel) {
        Image img(W * H, gray(bgByte));
        if (!showPanel) return img;
        for (UINT y = 337u; y <= 429u; ++y) {
            for (UINT x = 24u; x <= 176u; ++x) {
                const bool border = x == 24u || x == 176u || y == 337u || y == 429u;
                img[y * W + x] = gray(border ? 242u : minimapPatternByte(int(x), int(y)));
            }
        }
        // Compact 7x7 dark compass marker (luma 0.02 < 0.095) riding astride bottom border y=429.
        for (UINT y = 426u; y <= 432u; ++y)
            for (UINT x = markerX - 3u; x <= markerX + 3u; ++x)
                img[y * W + x] = gray(5u);
        return img;
    };

    const Image frameA = makeRimFrame(160u, 70u, true);
    const Image frameB = makeRimFrame(190u, 82u, true);
    d.transfer(s.a.get(), frameA);

    // Build corrupted generated frame with escaped dark HUD samples + old silhouette + legitimate dark gameplay.
    Image corruptedG(W * H, gray(175u));
    for (UINT y = 433u; y <= 437u; ++y)
        for (UINT x = 73u; x <= 79u; ++x)
            corruptedG[y * W + x] = gray(10u); // escaped dark streak dragged outward from rim marker
    for (UINT y = 431u; y <= 432u; ++y)
        for (UINT x = 68u; x <= 72u; ++x)
            corruptedG[y * W + x] = gray(5u); // old marker A silhouette outside border
    for (UINT y = 433u; y <= 437u; ++y)
        for (UINT x = 136u; x <= 144u; ++x)
            corruptedG[y * W + x] = gray(40u); // negative control: dark gameplay outside marker reach
    d.transfer(s.g.get(), corruptedG);

    for (UINT i = 0u; i <= 9u; ++i) {
        d.transfer(s.b.get(), (i & 1u) ? frameB : frameA);
        const auto ticket = s.prepare(i % 2u, i == 0u);
        if (i == 9u) {
            const Image out = s.display(ticket, 0.5f);
            // 1. Midpoint rim marker translated rigidly to (76, 429).
            require(out[429u * W + 76u] == gray(5u), "rim marker not translated to midpoint");

            // 2. Quantitative rejection of escaped dark HUD streak outside border.
            double rawStreakErr = 0.0, protStreakErr = 0.0;
            UINT nStreak = 0u;
            for (UINT y = 433u; y <= 437u; ++y) {
                for (UINT x = 73u; x <= 79u; ++x) {
                    rawStreakErr += std::abs(double(corruptedG[y * W + x] & 255u) - 190.0);
                    protStreakErr += std::abs(double(out[y * W + x] & 255u) - 190.0);
                    ++nStreak;
                }
            }
            rawStreakErr /= double(nStreak);
            protStreakErr /= double(nStreak);
            require(rawStreakErr >= 150.0 && protStreakErr <= 2.0,
                "escaped dark HUD streak was not rejected");

            // 3. Old marker A silhouette outside border restored to clean background B (190).
            require(out[432u * W + 70u] == gray(190u), "old rim marker silhouette not cleared");

            // 4. Negative control: legitimate dark gameplay patch outside marker reach stays untouched.
            for (UINT y = 433u; y <= 437u; ++y)
                for (UINT x = 136u; x <= 144u; ++x)
                    require(out[y * W + x] == gray(40u), "escaped-sample rejection touched unrelated dark gameplay");

            std::printf("VfgHigh2x escapedSamples: streakMAD raw=%.2f protected=%.2f oldSilhouette=%u negCtrl=%u PASS\n",
                rawStreakErr, protStreakErr, out[432u * W + 70u] & 255u, out[435u * W + 140u] & 255u);
        }
        s.release(ticket);
        std::swap(s.a, s.b);
    }

    // Subtest 3B: panel toggle leave (kLeave) rejects ghosted silhouette inside AND outside old border.
    const Image goneB = makeRimFrame(150u, 82u, false);
    Image ghostG(W * H, gray(150u));
    for (UINT y = 337u; y <= 433u; ++y)
        for (UINT x = 24u; x <= 176u; ++x)
            ghostG[y * W + x] = gray(15u);
    d.transfer(s.g.get(), ghostG);
    d.transfer(s.b.get(), goneB);
    const auto leaveTicket = s.prepare(0u);
    const Image leaveOut = s.display(leaveTicket, 0.5f);
    const double rawGhostErr = std::abs(15.0 - 150.0);
    const double insideErr = std::abs(double(leaveOut[380u * W + 100u] & 255u) - 150.0);
    const double outsideErr = std::abs(double(leaveOut[431u * W + 100u] & 255u) - 150.0);
    require(insideErr <= 2.0 && outsideErr <= 2.0, "panel leave toggle failed to reject escaped silhouette");
    std::printf("VfgHigh2x panelLeave: rawGhost=%.1f insideErr=%.2f outsideRimErr=%.2f PASS\n",
        rawGhostErr, insideErr, outsideErr);
    s.release(leaveTicket);
}

void vfgNegativeControlsAndBankIsolation(Device& d)
{
    constexpr UINT W = 803u, H = 451u;
    Scene s(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, VfgHudLock::StaticMode::VfgHigh2x}, W, H);
    const Image baseG(W * H, gray(128u));
    d.transfer(s.g.get(), baseG);

    auto makeFrame = [&](UINT i, bool closedBottom, bool showStrokes, bool staticCamera) {
        Image img(W * H, gray(((staticCamera ? 0u : i) & 1u) ? 148u : 48u));
        if (staticCamera) {
            // Local animated character in screen center only (must not trigger camera motion).
            for (UINT y = 171u; y < 310u; ++y)
                for (UINT x = 336u; x < 455u; ++x)
                    img[y * W + x] = gray((i & 1u) ? 200u : 24u);
        } else {
            // Center gameplay static decoy (must NEVER lock in VFG mode).
            for (UINT y = 190u; y <= 260u; ++y)
                for (UINT x = 360u; x <= 440u; ++x)
                    img[y * W + x] = gray(((x / 4u) % 2u) ? 235u : 20u);
        }
        // Bottom-left shape: open 3-sided bracket when closedBottom==false, closed minimap when true.
        for (UINT y = 337u; y <= 429u; ++y) {
            for (UINT x = 24u; x <= 176u; ++x) {
                const bool border = x == 24u || x == 176u || y == 337u || (closedBottom && y == 429u);
                if (border) img[y * W + x] = gray(242u);
                else if (closedBottom) img[y * W + x] = gray(minimapPatternByte(int(x) - int((i & 1u) * 6u), int(y)));
            }
        }
        if (showStrokes) {
            for (UINT y = 390u; y < 425u; ++y)
                for (UINT x = 690u; x < 765u; ++x)
                    img[y * W + x] = gray(((x / 4u) % 2u) ? 237u : 13u);
        }
        return img;
    };

    // NC1 + NC2: moving camera with center decoy + open 3-sided bracket.
    d.transfer(s.a.get(), makeFrame(0u, false, true, false));
    for (UINT i = 0u; i <= 9u; ++i) {
        d.transfer(s.b.get(), makeFrame(i, false, true, false));
        const auto t = s.prepare(i % 2u, i == 0u);
        if (i == 9u) {
            const Image out = s.display(t, 0.5f);
            UINT centerTouched = 0u, openInteriorTouched = 0u;
            for (UINT y = 190u; y <= 260u; ++y)
                for (UINT x = 360u; x <= 440u; ++x)
                    centerTouched += out[y * W + x] != gray(128u);
            for (UINT y = 350u; y <= 416u; ++y)
                for (UINT x = 40u; x <= 160u; ++x)
                    openInteriorTouched += out[y * W + x] != gray(128u);
            require(centerTouched == 0u, "NC1 failed: center gameplay decoy was locked");
            require(openInteriorTouched == 0u, "NC2 failed: open 3-sided bracket interior was treated as closed panel");
            require(out[407u * W + 708u] == gray(237u), "control corner stroke missing during NC1/NC2");
        }
        s.release(t);
        std::swap(s.a, s.b);
    }

    // NC4: disappearing fixed corner stroke releases immediately on next frame.
    d.transfer(s.b.get(), makeFrame(10u, false, false, false));
    const auto goneT = s.prepare(0u);
    const Image goneOut = s.display(goneT, 0.5f);
    UINT ghostStrokes = 0u;
    for (UINT y = 390u; y < 425u; ++y)
        for (UINT x = 690u; x < 765u; ++x)
            ghostStrokes += goneOut[y * W + x] != gray(128u);
    require(ghostStrokes == 0u, "NC4 failed: disappeared stroke ghosted");
    s.release(goneT);
    std::swap(s.a, s.b);

    // NC6: multi-bank isolation in VfgHigh2x (preparing blank B/C on bank 1 must not contaminate bank 0 A/B).
    d.transfer(s.a.get(), makeFrame(0u, true, true, false));
    for (UINT i = 0u; i <= 8u; ++i) {
        d.transfer(s.b.get(), makeFrame(i, true, true, false));
        const auto t = s.prepare(i % 2u, i == 0u);
        s.release(t);
        std::swap(s.a, s.b);
    }
    d.transfer(s.b.get(), makeFrame(9u, true, true, false));
    const auto bank0 = s.prepare(0u);
    const Image bank0Before = s.display(bank0, 0.5f);
    require(bank0Before[407u * W + 708u] == gray(237u) && bank0Before[365u * W + 93u] != gray(128u),
        "NC6 bank 0 baseline missing stroke/minimap");
    std::swap(s.a, s.b);
    d.transfer(s.b.get(), Image(W * H, gray(30u)));
    const auto bank1 = s.prepare(1u);
    const Image bank0After = s.display(bank0, 0.5f);
    require(bank0After == bank0Before, "NC6 failed: bank 1 prepare contaminated active bank 0 VfgHigh2x snapshot");
    s.release(bank1);
    s.release(bank0);

    // NC5 + NC3: reset clears everything, then 16 idle-camera frames with local animation must lock 0 pixels.
    d.transfer(s.a.get(), makeFrame(0u, true, true, true));
    for (UINT i = 0u; i < 16u; ++i) {
        d.transfer(s.b.get(), makeFrame(i, true, true, true));
        const auto t = s.prepare(i % 2u, i == 0u);
        if (i == 0u || i == 15u)
            require(s.display(t, 0.5f) == baseG,
                i == 0u ? "NC5 failed: reset did not clear layout" : "NC3 failed: idle camera locked scene");
        s.release(t);
        std::swap(s.a, s.b);
    }
    std::puts("VfgHigh2x negControls: centerDecoy=0 openBracket=0 idleCam=0 strokeRelease=0 reset=0 bankIso=1 PASS");
}

void standingStillDecayInpaint(Device& d)
{
    constexpr UINT W = 256u, H = 144u;
    Scene s(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, VfgHudLock::StaticMode::Inpaint}, W, H);
    const Image baseG(W * H, gray(128u));
    d.transfer(s.g.get(), baseG);

    auto cornerHud = [](UINT x, UINT y) { return x >= 12u && x < 76u && y >= 10u && y < 40u; };
    auto offRegionDecoy = [](UINT x, UINT y) { return x >= 90u && x <= 108u && y >= 12u && y <= 40u; };
    auto makeFrame = [&](int shift, UINT tick, bool movingBg) {
        Image img(W * H);
        for (UINT y = 0u; y < H; ++y) {
            for (UINT x = 0u; x < W; ++x) {
                UINT v;
                if (cornerHud(x, y) || offRegionDecoy(x, y)) {
                    v = ((x / 3u) % 2u) ? 230u : 25u;
                } else {
                    const int sft = movingBg ? shift : 0;
                    uint32_t hash = uint32_t(int(x) + sft) * 374761393u + uint32_t(int(y) + sft / 3) * 668265263u;
                    hash = (hash ^ (hash >> 13u)) * 1274126177u;
                    v = 40u + (hash >> 25u);
                    if (!movingBg && ((x == 8u && y == 25u) || (x == 40u && y == 56u)))
                        v = (tick & 1u) ? 245u : 15u; // isolated swaying leaves must not arm surround proof
                }
                img[y * W + x] = gray(v);
            }
        }
        return img;
    };

    d.transfer(s.a.get(), makeFrame(0, 0u, false));
    UINT tick = 0u;
    // Phase 1: 20 idle frames with swaying leaf noise -> 0 pixels locked or inpainted.
    for (UINT k = 0u; k < 20u; ++k, ++tick) {
        const Image frame = makeFrame(int(tick) * 5, tick, false);
        d.transfer(s.b.get(), frame);
        const auto t = s.prepare(tick % 2u, tick == 0u);
        if (k == 19u) {
            require(s.display(t, 0.5f) == baseG, "Inpaint locked pixels while standing still");
            require(d.transfer(s.lock.input(t, 1u)) == frame, "Inpaint pre-inpainted while standing still");
        }
        s.release(t);
        std::swap(s.a, s.b);
    }
    // Phase 2: 20 moving frames -> corner HUD locks, off-corner/off-reticle decoy stays untouched.
    for (UINT k = 0u; k < 20u; ++k, ++tick) {
        const Image frame = makeFrame(int(tick) * 5, tick, true);
        d.transfer(s.b.get(), frame);
        const auto t = s.prepare(tick % 2u);
        if (k == 19u) {
            const Image out = s.display(t, 0.5f);
            const Image fgIn = d.transfer(s.lock.input(t, 1u));
            UINT hudHeld = 0u, hudTotal = 0u, decoyTouched = 0u;
            for (UINT y = 0u; y < H; ++y) {
                for (UINT x = 0u; x < W; ++x) {
                    if (cornerHud(x, y)) { ++hudTotal; hudHeld += out[y * W + x] == frame[y * W + x]; }
                    else if (offRegionDecoy(x, y))
                        decoyTouched += (out[y * W + x] != gray(128u)) || (fgIn[y * W + x] != frame[y * W + x]);
                }
            }
            require(hudHeld >= hudTotal * 95u / 100u, "Inpaint corner HUD failed to lock over coherent motion");
            require(decoyTouched == 0u, "Inpaint touched off-corner non-reticle decoy");
        }
        s.release(t);
        std::swap(s.a, s.b);
    }
    // Phase 3: 15 idle frames -> proof decays below 0.70 and disarms inpaint + compose cleanly.
    for (UINT k = 0u; k < 15u; ++k, ++tick) {
        const Image frame = makeFrame(int(tick) * 5, tick, false);
        d.transfer(s.b.get(), frame);
        const auto t = s.prepare(tick % 2u);
        if (k == 14u) {
            require(s.display(t, 0.5f) == baseG, "Inpaint did not disarm compose after camera stop");
            require(d.transfer(s.lock.input(t, 1u)) == frame, "Inpaint did not disarm pre-FG inpaint after stop");
        }
        s.release(t);
        std::swap(s.a, s.b);
    }
    std::puts("Inpaint 2.2.6 decay: idleLeaves=0 cornerLock>=95% offCornerDecoy=0 stopDisarm=0 PASS");
}
} // namespace

#include "vfg_hud_phase_tests.h"
