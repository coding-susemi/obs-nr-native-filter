// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cmath>
#include <cstdint>

namespace nr::fg::vfg {

// Smart 60/59.94 -> 30/29.97 half-rate capture lock.
// Keeps original PTS, aligns phase onto first copies after kSecondCopies consecutive
// second-copy keeps, and skips due repeats within kHitchSlots while a sub-30 fps game
// has not yet drawn its next unique picture.
class CaptureHalfRate {
public:
    static constexpr unsigned kSecondCopies = 3;
    static constexpr unsigned kHitchSlots = 5;
    static constexpr unsigned kAdaptiveUniqueRun = 4;

    void reset() noexcept
    {
        anchored_ = false;
        havePicture_ = false;
        previousNew_ = false;
        shift_ = false;
        secondCopies_ = 0;
        uniqueRun_ = 0;
        lastSequence_ = 0;
        nextSequence_ = 0;
        keptValid_ = false;
        holding_ = false;
        waiting_ = false;
    }

    bool setSkipRepeats(bool enabled) noexcept
    {
        if (skipRepeats_ == enabled) return false;
        skipRepeats_ = enabled;
        reset();
        return true;
    }

    bool setAdaptive(bool enabled) noexcept
    {
        if (adaptive_ == enabled) return false;
        adaptive_ = enabled;
        reset();
        return true;
    }

    [[nodiscard]] static bool supported(double fps) noexcept
    {
        return std::isfinite(fps) && fps >= 59.0 && fps <= 61.0;
    }

    [[nodiscard]] bool accept(int64_t pts, int64_t transportInterval, bool boundary,
        const uint64_t* picture = nullptr, uint64_t sequence = 0, bool retainedRepeat = false) noexcept
    {
        if (transportInterval <= 0) {
            reset();
            return true;
        }
        const bool repeat = picture && havePicture_ && *picture == lastPicture_;
        const bool adjacent = (sequence != 0 && lastSequence_ != 0)
            ? (sequence == lastSequence_ + 1)
            : (anchored_ && pts > last_ && pts - last_ >= transportInterval * 3 / 4 &&
               pts - last_ <= transportInterval * 5 / 4);
        const bool secondCopy = repeat && previousNew_ && adjacent;
        previousNew_ = picture != nullptr && !repeat;
        havePicture_ = picture != nullptr;
        if (picture) lastPicture_ = *picture;
        const bool sequenceRestart = sequence != 0 && lastSequence_ != 0 && sequence <= lastSequence_;
        lastSequence_ = sequence;

        if (boundary || !anchored_ || sequenceRestart || pts < last_ ||
            pts - last_ > transportInterval * 6) {
            anchored_ = true;
            next_ = pts + transportInterval * 2;
            nextSequence_ = sequence != 0 ? sequence + 2 : 0;
            last_ = pts;
            shift_ = false;
            secondCopies_ = 0;
            uniqueRun_ = picture ? 1u : 0u;
            holding_ = false;
            waiting_ = false;
            kept(pts, picture, sequence);
            return true;
        }
        if (picture) {
            if (repeat) uniqueRun_ = 0;
            else if (uniqueRun_ < kAdaptiveUniqueRun) ++uniqueRun_;
        }
        last_ = pts;
        if (sequence != 0 && nextSequence_ == 0) nextSequence_ = sequence;
        const bool beforeDue =
            sequence != 0 ? (sequence < nextSequence_) : (pts + transportInterval / 4 < next_);
        if (beforeDue) {
            if (holding_ && picture && !repeat) {
                holding_ = false;
                waiting_ = false;
                shift_ = false;
                secondCopies_ = 0;
                next_ = pts + transportInterval * 2;
                nextSequence_ = sequence != 0 ? sequence + 2 : 0;
                ++grid_;
                kept(pts, picture, sequence);
                return true;
            }
            if (retainedRepeat && picture && !repeat &&
                (sequence != 0
                    ? (sequence + 1 >= nextSequence_)
                    : (pts + transportInterval + transportInterval / 4 >= next_))) {
                holding_ = false;
                waiting_ = false;
                shift_ = false;
                secondCopies_ = 0;
                next_ = pts + transportInterval * 2;
                nextSequence_ = sequence != 0 ? sequence + 2 : 0;
                ++grid_;
                kept(pts, picture, sequence);
                return true;
            }
            if (adaptive_ && picture && !repeat && uniqueRun_ < kAdaptiveUniqueRun) {
                holding_ = false;
                waiting_ = false;
                shift_ = false;
                secondCopies_ = 0;
                next_ = pts + transportInterval * 2;
                nextSequence_ = sequence != 0 ? sequence + 2 : 0;
                ++shifts_;
                kept(pts, picture, sequence);
                return true;
            }
            if (!shift_ || !picture || repeat || !adjacent) return false;
            shift_ = false;
            secondCopies_ = 0;
            next_ = pts + transportInterval * 2;
            nextSequence_ = sequence != 0 ? sequence + 2 : 0;
            ++shifts_;
            holding_ = false;
            kept(pts, picture, sequence);
            return true;
        }

        const bool repeatOfKept = picture && keptValid_ && *picture == keptPicture_;
        if (skipRepeats_ && repeatOfKept && !holding_) {
            const bool withinHitch = (sequence != 0 && keptSequence_ != 0)
                ? (sequence - keptSequence_ < kHitchSlots)
                : (pts - keptPts_ + transportInterval / 4 <
                   transportInterval * static_cast<int64_t>(kHitchSlots));
            if (withinHitch) {
                waiting_ = true;
                ++repeatsSkipped_;
                return false;
            }
            holding_ = true;
        }

        const int64_t period = transportInterval * 2;
        if (waiting_) {
            next_ = pts + period;
        } else {
            next_ += ((pts + transportInterval / 4 - next_) / period + 1) * period;
        }
        if (sequence != 0) nextSequence_ = sequence + 2;
        if (waiting_) {
            shift_ = false;
            secondCopies_ = 0;
        } else {
            secondCopies_ = secondCopy ? secondCopies_ + 1u : 0u;
            shift_ = secondCopies_ >= kSecondCopies;
            secondKept_ += secondCopy ? 1u : 0u;
        }
        if (!repeatOfKept) holding_ = false;
        held_ += repeatOfKept ? 1u : 0u;
        waiting_ = false;
        ++grid_;
        kept(pts, picture, sequence);
        return true;
    }

    [[nodiscard]] uint64_t shifts() const noexcept { return shifts_; }
    [[nodiscard]] uint64_t gridKept() const noexcept { return grid_; }
    [[nodiscard]] uint64_t secondCopiesKept() const noexcept { return secondKept_; }
    [[nodiscard]] uint64_t repeatsSkipped() const noexcept { return repeatsSkipped_; }
    [[nodiscard]] uint64_t repeatsHeld() const noexcept { return held_; }

private:
    void kept(int64_t pts, const uint64_t* picture, uint64_t sequence) noexcept
    {
        keptValid_ = picture != nullptr;
        if (picture) keptPicture_ = *picture;
        keptPts_ = pts;
        keptSequence_ = sequence;
    }

    bool anchored_ = false;
    bool havePicture_ = false;
    bool previousNew_ = false;
    bool shift_ = false;
    int64_t next_ = 0;
    int64_t last_ = 0;
    uint64_t lastSequence_ = 0;
    uint64_t nextSequence_ = 0;
    uint64_t lastPicture_ = 0;
    uint64_t shifts_ = 0;
    uint64_t grid_ = 0;
    uint64_t secondKept_ = 0;
    unsigned secondCopies_ = 0;
    bool skipRepeats_ = true;
    bool adaptive_ = false;
    unsigned uniqueRun_ = 0;
    bool keptValid_ = false;
    bool holding_ = false;
    bool waiting_ = false;
    uint64_t keptPicture_ = 0;
    uint64_t keptSequence_ = 0;
    uint64_t repeatsSkipped_ = 0;
    uint64_t held_ = 0;
    int64_t keptPts_ = 0;
};

} // namespace nr::fg::vfg
