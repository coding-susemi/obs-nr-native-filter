// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace {
// Record one layout and all three 4x outputs on the same list. No upload,
// fence wait, timestamp resolve or pixel readback inside the measured range.
void measureHud4x(Scene& s, const char* tag)
{
    auto& d = s.d;
    UINT64 hz{};
    check(d.queue->GetTimestampFrequency(&hz));
    require(hz != 0, "HUD timestamp frequency");
    const D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 5, 0};
    ComPtr<ID3D12QueryHeap> heap;
    check(d.dev->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)));
    auto buffer = d.buffer(5 * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK);
    constexpr UINT samples = 32;
    double totals[4]{};
    double worst = 0;
    for (UINT i = 0; i <= samples; ++i) {
        const auto stamp = [&](UINT index) { d.cmd->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index); };
        stamp(0);
        const auto ticket = s.lock.prepare(d.cmd.Get(), {0, s.a.get(), s.b.get(), false});
        stamp(1);
        for (UINT sub = 1; sub <= 3; ++sub) {
            s.lock.compose(d.cmd.Get(), ticket, {s.g.get(), float(sub) / 4, sub > 2});
            stamp(sub + 1);
        }
        d.cmd->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 5, buffer.Get(), 0);
        d.submit();
        s.release(ticket);
        if (!i) continue;
        void* mapped{};
        check(buffer->Map(0, nullptr, &mapped));
        UINT64 ticks[5];
        std::memcpy(ticks, mapped, sizeof ticks);
        buffer->Unmap(0, nullptr);
        for (UINT j = 0; j < 4; ++j) {
            require(ticks[j + 1] > ticks[j], "invalid HUD GPU interval");
            totals[j] += double(ticks[j + 1] - ticks[j]) * 1000 / double(hz);
        }
        worst = std::max(worst, double(ticks[4] - ticks[0]) * 1000 / double(hz));
    }
    for (auto& value : totals) value /= samples;
    std::printf("HUD4x %s %ux%u n=%u prepareMs=%.6f composeMs=%.6f/%.6f/%.6f pairMs=%.6f maxMs=%.6f\n",
        tag, s.pool.size.w, s.pool.size.h, samples, totals[0], totals[1], totals[2], totals[3],
        totals[0] + totals[1] + totals[2] + totals[3], worst);
}

void vfgPanelPhases(Device& d, DXGI_FORMAT fmt, const char* tag)
{
    constexpr UINT W = 803, H = 451;
    constexpr float phases[]{0.25f, 0.5f, 0.75f, 1.f / 3, 2.f / 3};
    Scene s(d, fmt, {true, false, false, VfgHudLock::StaticMode::VfgHigh2x}, W, H);
    const auto frame = [&](UINT bg, int shift, UINT marker) {
        auto img = fillEncoded(W, H, fmt, float(bg) / 255);
        for (UINT y = 337; y <= 429; ++y)
            for (UINT x = 24; x <= 176; ++x) {
                const bool rim = x == 24 || x == 176 || y == 337 || y == 429;
                setEncodedPixel(img, W, x, y, fmt, rim ? 0.95f : float(minimapPatternByte(int(x) - shift, int(y))) / 255);
            }
        for (UINT y = 426; y <= 432; ++y)
            for (UINT x = marker - 3; x <= marker + 3; ++x)
                setEncodedPixel(img, W, x, y, fmt, 0.01f);
        for (UINT y = 390; y < 425; ++y)
            for (UINT x = 690; x < 765; ++x)
                setEncodedPixel(img, W, x, y, fmt, (x / 4) % 2 ? 0.93f : 0.05f);
        return img;
    };
    const auto a = frame(160, 0, 70), b = frame(190, 6, 82);
    auto corrupted = fillEncoded(W, H, fmt, 0.5f);
    for (UINT y = 431; y <= 437; ++y)
        for (UINT x = 67; x <= 85; ++x)
            setEncodedPixel(corrupted, W, x, y, fmt, 0.01f);
    d.transfer(s.g.get(), corrupted);
    d.transfer(s.a.get(), a);
    for (UINT i = 0; i < 9; ++i) {
        d.transfer(s.b.get(), i % 2 ? b : a);
        s.release(s.prepare(0, i == 0));
        std::swap(s.a, s.b);
    }
    d.transfer(s.b.get(), b);
    const auto ticket = s.prepare(0);
    require(s.display(ticket, 0.25f, false) == corrupted, "HUD off still composed panel");
    for (float t : phases) {
        const auto out = s.display(ticket, t);
        const auto luma = [&](UINT x, UINT y) { return readEncodedLuma(out, W, x, y, fmt); };
        double sum = 0, mass = 0, stroke = 0;
        for (UINT y = 352; y <= 374; ++y)
            for (UINT x = 76; x <= 112; ++x)
                if (luma(x, y) > 0.75f) { sum += x; ++mass; }
        for (UINT y = 394; y < 421; ++y)
            for (UINT x = 694; x < 761; ++x)
                stroke += std::abs(luma(x, y) - readEncodedLuma(a, W, x, y, fmt));
        stroke /= 27 * 67;
        double marker = 0;
        UINT ink = 0;
        for (UINT y = 426; y <= 437; ++y)
            for (UINT x = 65; x <= 87; ++x)
                if (luma(x, y) < 0.10f) { marker += x; ++ink; }
        require(mass && ink, "lost road or marker");
        std::printf("HUD[%s] t=%.6f road=%.4f marker=%.4f ink=%u strokeMAE=%.7f\n",
            tag, t, sum / mass, marker / ink, ink, stroke);
        require(std::abs(sum / mass - (90.5 + 6 * t)) < 0.05, "road phase error");
        require(ink == 49 && std::abs(marker / ink - (70 + 12 * t)) < 0.01, "marker shape/phase or ghost");
        require(stroke < 0.001, "fixed stroke phase error");
        for (UINT x = 67; x <= 85; ++x) {
            const bool symbol = std::abs(float(x) - (70 + 12 * t)) < 3.5f;
            require(std::abs(luma(x, 429) - (symbol ? 0.01f : 0.95f)) < 0.003f, "broken rim");
            for (UINT y = 433; y <= 437; ++y) {
                // The first row below B's 7x7 icon still intersects its
                // one-pixel safety margin. Outside the translated symbol
                // that covered background must come from A, not B.
                const bool covered = y == 433 && x >= 80 && x <= 84 && !symbol;
                require(sameEncodedPixel(out, covered ? a : b, W, x, y, fmt), "escaped marker streak");
            }
        }
        require(sameEncodedPixel(out, corrupted, W, 145, 435, fmt), "unrelated gameplay changed");
    }
    s.release(ticket);
    measureHud4x(s, tag);
    const auto gone = fillEncoded(W, H, fmt, 0.58f);
    for (const auto* next : {&gone, &a}) {
        std::swap(s.a, s.b);
        d.transfer(s.b.get(), *next);
        const auto toggle = s.prepare(0);
        for (float t : phases) {
            const auto out = s.display(toggle, t);
            for (UINT y : {380u, 429u, 432u})
                for (UINT x = 40; x <= 160; ++x)
                    require(sameEncodedPixel(out, *next, W, x, y, fmt), "panel transition ghost");
        }
        s.release(toggle);
    }
}

void vfgHudCost1080p(Device& d)
{
    constexpr UINT W = 1920, H = 1080;
    const auto frame = [](UINT bg, int shift) {
        Image img(W * H, gray(bg));
        for (UINT y = 820; y <= 1004; ++y)
            for (UINT x = 48; x <= 352; ++x) {
                const bool rim = x == 48 || x == 352 || y == 820 || y == 1004;
                img[y * W + x] = gray(rim ? 242 : minimapPatternByte(int(x / 2) - shift, int(y / 2) - 73));
            }
        return img;
    };
    const auto a = frame(48, 0), b = frame(148, 6);
    for (auto mode : {VfgHudLock::StaticMode::VfgPair, VfgHudLock::StaticMode::VfgHigh2x}) {
        Scene s(d, DXGI_FORMAT_R8G8B8A8_UNORM, {true, false, false, mode}, W, H);
        d.transfer(s.a.get(), a);
        d.transfer(s.b.get(), b);
        d.transfer(s.g.get(), Image(W * H, gray(128)));
        s.release(s.prepare(0, true));
        const auto ticket = s.prepare(0);
        const bool full = mode == VfgHudLock::StaticMode::VfgHigh2x;
        const auto pixels = s.display(ticket, 0.25f);
        require(pixels[855 * W + 48] == gray(242), "1080p benchmark panel missing");
        require((pixels[855 * W + 193] == gray(208)) == full, "1080p benchmark motion control");
        s.release(ticket);
        measureHud4x(s, full ? "SDR-panel" : "SDR-pair");
    }
}
} // namespace
