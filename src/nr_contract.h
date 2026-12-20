// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Original native contracts; R1/R2 are behavior/provenance references, not copied source.
// No OBS/D3D dependency, clock, global routing or worker implementation here.
#include <array>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>

namespace nr {
struct SettingsRevision {
    const uint64_t value;
    bool operator==(const SettingsRevision&) const = default;
};
struct CompositionStrength {
    const float value;
    bool valid() const { return std::isfinite(value) && value >= 0 && value <= 1; }
    bool operator==(const CompositionStrength&) const = default;
};
// Tuning is captured from the owned core defaults, not re-normalized on submission.
// Preserve the skinStructure=-1 sentinel; vendor tuning admission belongs to the core.
struct ModelTuning {
    const uint32_t preset, style;
    const float intensity, localStructure, localTone, skinStructure;
    const bool autoMask;
    bool valid() const
    {
        return std::isfinite(intensity) && std::isfinite(localStructure) &&
               std::isfinite(localTone) && std::isfinite(skinStructure);
    }
    bool operator==(const ModelTuning&) const = default;
};
struct StabilizeSettings {
    float temporalStrength = 0.0f; // 0..1 (0 disables motion-compensated temporal stability)
    float holdStrength = 0.0f;     // 0..1 (0 disables static-area output hold)
    float holdTolerance = 0.02f;   // 0.005..0.10 relative luma tolerance
    uint32_t motionMode = 1;       // 0 = Veyra densified block vectors, 1 = Veyra refined optical flow, 2 = zero motion
    bool valid() const {
        return std::isfinite(temporalStrength) && temporalStrength >= 0.0f && temporalStrength <= 1.0f &&
               std::isfinite(holdStrength) && holdStrength >= 0.0f && holdStrength <= 1.0f &&
               std::isfinite(holdTolerance) && holdTolerance >= 0.001f && holdTolerance <= 0.25f &&
               motionMode <= 2u;
    }
    bool active() const { return temporalStrength > 0.0f || holdStrength > 0.0f; }
    bool operator==(const StabilizeSettings&) const = default;
};
// Veyra 2.2.5 port (Wave 2): NR fine-tune, temporal tier/hold, and preview reuse contracts.
// Values and ranges mirror V/include/veyra/engine/NrFineTuneSettings.h and
// EnhancementSettings.h; GPU wiring lands in Todos 8 and 13.
inline constexpr std::size_t kNrFineTuneConstantOffset = 42;
inline constexpr std::size_t kNrFineTuneConstantCount = 14;
inline constexpr std::size_t kNrResidualConstantCount = kNrFineTuneConstantOffset + kNrFineTuneConstantCount;
enum class NrTemporalTier : uint8_t { Static, Flow, FlowPlus, LowFrequency };
inline constexpr bool valid_nr_temporal_tier(NrTemporalTier tier) noexcept
{
    switch (tier) {
    case NrTemporalTier::Static: case NrTemporalTier::Flow:
    case NrTemporalTier::FlowPlus: case NrTemporalTier::LowFrequency: return true;
    }
    return false;
}
enum class NrReuseMode : uint8_t { Off, Auto, Half, Third, Quarter };
inline constexpr bool valid_nr_reuse_mode(NrReuseMode mode) noexcept
{
    switch (mode) {
    case NrReuseMode::Off: case NrReuseMode::Auto: case NrReuseMode::Half:
    case NrReuseMode::Third: case NrReuseMode::Quarter: return true;
    }
    return false;
}
struct NrFineTuneSettings {
    bool enabled = false;
    float maxBrighten = 0.0f, maxDarken = 0.0f; // Stops, zero disables that limit.
    float hue = 1.0f, maxChroma = 0.0f; // Chroma excursion in units of diffuse white.
    float shadows = 1.0f, midtones = 1.0f, highlights = 1.0f;
    float tone = 1.0f, texture = 1.0f, clarity = 1.0f;
    float radius = 2.0f; // Broad sampling radius is twice this value in NR working pixels.
    float darkHalo = 0.0f, brightHalo = 0.0f;
    bool operator==(const NrFineTuneSettings&) const = default;
    bool valid() const noexcept
    {
        const auto in_range = [](float value, float lower, float upper) {
            return std::isfinite(value) && value >= lower && value <= upper;
        };
        for (float value : {maxBrighten, maxDarken, hue, shadows, midtones, highlights, tone, texture, clarity})
            if (!in_range(value, 0.0f, 4.0f)) return false;
        return in_range(maxChroma, 0.0f, 2.0f) && in_range(radius, 1.0f, 4.0f) &&
               in_range(darkHalo, 0.0f, 1.0f) && in_range(brightHalo, 0.0f, 1.0f);
    }
    bool active() const noexcept
    {
        return enabled && (maxBrighten != 0.0f || maxDarken != 0.0f || hue != 1.0f || maxChroma != 0.0f ||
                           shadows != 1.0f || midtones != 1.0f || highlights != 1.0f || tone != 1.0f ||
                           texture != 1.0f || clarity != 1.0f || darkHalo != 0.0f || brightHalo != 0.0f);
    }
    std::array<float, kNrFineTuneConstantCount> constants() const noexcept
    {
        return {active() ? 1.0f : 0.0f, maxBrighten, maxDarken, hue, maxChroma, shadows, midtones,
                highlights, tone, texture, clarity, radius, darkHalo, brightHalo};
    }
};
inline constexpr float kNrHoldDarkFloor = 0.05f;
struct NrHoldSettings {
    float strength = 0.0f;  // 0..1 (0 disables output hold)
    float tolerance = 0.02f; // 0.005..0.10 relative luma tolerance
    bool operator==(const NrHoldSettings&) const = default;
    bool valid() const noexcept
    {
        return std::isfinite(strength) && strength >= 0.0f && strength <= 1.0f &&
               std::isfinite(tolerance) && tolerance >= 0.005f && tolerance <= 0.10f;
    }
    bool active() const noexcept { return strength > 0.0f; }
};
struct NrTemporalSettings {
    NrTemporalTier tier = NrTemporalTier::Flow;
    float strength = 0.0f; // 0..1 (0 disables motion-reprojected residual accumulation)
    NrHoldSettings hold{};
    bool operator==(const NrTemporalSettings&) const = default;
    bool valid() const noexcept
    {
        return valid_nr_temporal_tier(tier) && std::isfinite(strength) &&
               strength >= 0.0f && strength <= 1.0f && hold.valid();
    }
    bool active() const noexcept { return strength > 0.0f || hold.active(); }
};
struct Settings {
    const SettingsRevision revision;
    const bool enabled;
    const std::string runtimePath; // Loader validates the canonical path/PE/exports separately.
    const CompositionStrength strength;
    const ModelTuning tuning;
    const uint32_t passes=1, workScale=100;
    const std::optional<ModelTuning> pass2Tuning{};
    const StabilizeSettings stabilize{};
    // 310.9.16.0 performance model switch and worker duplicate-frame reuse; off by default.
    const bool perfModel=false, dedupReuse=false;
    const NrFineTuneSettings fineTune{};
    const NrTemporalSettings temporal{};
    const NrReuseMode reuse=NrReuseMode::Off;
    const CompositionStrength stackStrength{1};
    bool valid() const { return revision.value != 0 && !runtimePath.empty() && strength.valid() && tuning.valid() &&
        (!pass2Tuning || pass2Tuning->valid()) && stabilize.valid() && fineTune.valid() &&
        temporal.valid() && valid_nr_reuse_mode(reuse) && stackStrength.valid() &&
        passes >= 1 && passes <= 2 && workScale >= 50 && workScale <= 100; }
    bool operator==(const Settings&) const = default;
};

enum class PixelFormat { Unknown, Bgra8, Rgba8, Rgba16Float, Rgb10A2 };
enum class ColorSpace { Unknown, Rec709Srgb, ScRgbLinear, Rec2020Linear, Rec2020Pq };
enum class AlphaMode { Unknown, Opaque, Straight, Premultiplied };
struct Extent {
    const uint32_t width, height;
    bool operator==(const Extent&) const = default;
};
struct Rect {
    const uint32_t x, y, width, height;
    bool operator==(const Rect&) const = default;
};
// Percent is a validated Settings::workScale; widen before multiplying odd/large extents.
inline constexpr Extent work_extent(Rect active, uint32_t pct)
{
    return {static_cast<uint32_t>(std::max(uint64_t{1}, (uint64_t{active.width} * pct + 50) / 100)),
        static_cast<uint32_t>(std::max(uint64_t{1}, (uint64_t{active.height} * pct + 50) / 100))};
}
inline constexpr Extent upscale_extent(Extent src, uint32_t mode)
{
    if (!src.width || !src.height) return src;
    if (mode != 1u && mode != 2u) return src;
    const uint32_t targetW = mode == 1u ? 2560u : 3840u;
    const uint32_t targetH = mode == 1u ? 1440u : 2160u;
    if (src.width >= targetW && src.height >= targetH) return src;
    // Cover the target without stretching or downscaling; round the other axis up.
    const bool widthLimits = uint64_t{targetW} * src.height >= uint64_t{targetH} * src.width;
    const uint64_t width = widthLimits ? targetW :
        (uint64_t{src.width} * targetH + src.height - 1) / src.height;
    const uint64_t height = widthLimits ?
        (uint64_t{src.height} * targetW + src.width - 1) / src.width : targetH;
    if (width > UINT32_MAX || height > UINT32_MAX) return src;
    return {static_cast<uint32_t>(width), static_cast<uint32_t>(height)};
}
struct FrameDescriptor {
    const Extent allocation;
    const Rect active;
    const PixelFormat format;
    const ColorSpace color;
    const AlphaMode alpha;
    const float referenceWhiteNits;
    bool valid() const
    {
        if (!allocation.width || !allocation.height || !active.width || !active.height ||
            active.x > allocation.width || active.y > allocation.height ||
            active.width > allocation.width - active.x || active.height > allocation.height - active.y ||
            !std::isfinite(referenceWhiteNits) || referenceWhiteNits <= 0)
            return false;
        if (alpha != AlphaMode::Opaque && alpha != AlphaMode::Straight && alpha != AlphaMode::Premultiplied)
            return false;
        switch (format) {
        case PixelFormat::Bgra8: case PixelFormat::Rgba8: return color == ColorSpace::Rec709Srgb;
        case PixelFormat::Rgba16Float:
            return color == ColorSpace::ScRgbLinear || color == ColorSpace::Rec2020Linear;
        case PixelFormat::Rgb10A2: return color == ColorSpace::Rec2020Pq;
        default: return false;
        }
    }
    bool operator==(const FrameDescriptor&) const = default;
};

// All IDs are nonzero monotonic tokens. Instance IDs outlive address reuse; ingress
// sequences advance on capture, including identical pixels. No HDMI/source PTS is invented.
struct FrameKey {
    const uint64_t instanceId, contentEpoch, ingressSequence;
    bool valid() const { return instanceId && contentEpoch && ingressSequence; }
    bool operator==(const FrameKey&) const = default;
};
struct JobKey {
    const FrameKey frame;
    const uint64_t historyEpoch, resourceGeneration, submissionSerial;
    bool valid() const { return frame.valid() && historyEpoch && resourceGeneration && submissionSerial; }
    bool operator==(const JobKey&) const = default;
};
struct Epochs {
    const uint64_t instanceId, contentEpoch, historyEpoch, resourceGeneration;
    bool valid() const { return instanceId && contentEpoch && historyEpoch && resourceGeneration; }
    bool operator==(const Epochs&) const = default;
};
enum class SourceValidity { Unknown, Valid, Invalid };
struct IngressSample {
    const FrameKey key;
    const uint64_t canonicalTick; // OBS canonical video tick token, NOT upstream PTS.
    const uint64_t precedingCanonicalTick; // Explicit OBS predecessor, not the last successful capture.
    const uint64_t sourceIdentity, deviceIdentity, resourceGeneration;
    const SourceValidity validity; // Explicit upstream validity; pixel repetition is not loss.
    const FrameDescriptor descriptor;
    const Settings settings;
    bool operator==(const IngressSample&) const = default;
};
struct JobContract {
    const JobKey key;
    const IngressSample input; // Private immutable raw and model inputs bind this same sample.
    const uint64_t deadlineTick;
    bool operator==(const JobContract&) const = default;
};
enum class PublicationState { Pending, Completed, Published, Expired, Cancelled };
enum class PublicationEvent { Complete, Publish, Expire, Cancel };
// Expiry/cancellation is irrevocable even when the actual GPU work later completes.
inline std::optional<PublicationState> advance_publication(PublicationState state, PublicationEvent event)
{
    if (state == PublicationState::Expired || state == PublicationState::Cancelled || state == PublicationState::Published)
        return std::nullopt;
    switch (event) {
    case PublicationEvent::Complete:
        if (state == PublicationState::Pending) return PublicationState::Completed;
        break;
    case PublicationEvent::Publish:
        if (state == PublicationState::Completed) return PublicationState::Published;
        break;
    case PublicationEvent::Expire: return PublicationState::Expired;
    case PublicationEvent::Cancel: return PublicationState::Cancelled;
    }
    return std::nullopt;
}
struct CompletedFrame {
    const JobContract job;
    const PublicationState publication;
    const bool producerComplete, workerComplete, evaluated;
};
enum class Phase { Priming, Delayed };
enum class OutputKind { CurrentSource, PrimingRaw, DelayedRaw, DelayedNr };
enum class Status { Disabled, Priming, Applied, Bypassed, Error };
enum class Reason { None, MissingIdentity, InvalidSource, UnknownValidity, InvalidDescriptor,
    InvalidSettings, OldEpoch, KeyMismatch, MissingPrevious, DeadlineMiss, Expired, Cancelled,
    EvaluationFailure, SlotsFull, RetirementBudget, PassFailed, WorkScaleTooSmall, ModelWarmup };
struct Selection {
    const uint64_t canonicalTick;
    const OutputKind kind;
    const Status status;
    const Reason reason;
    const std::optional<FrameKey> frame;
    const std::optional<JobKey> job;
    const bool resetTemporal; // Both NR and OFA, never one independently.
};

// Policy helpers follow. Actual fences/resources and async execution belong to Task7/10/13.
inline Reason input_problem(const IngressSample& input, const Epochs& active)
{
    if (!input.key.valid() || !input.canonicalTick || !input.sourceIdentity || !input.deviceIdentity || !active.valid())
        return Reason::MissingIdentity;
    if (input.precedingCanonicalTick >= input.canonicalTick) return Reason::KeyMismatch;
    if (input.key.instanceId != active.instanceId || input.key.contentEpoch != active.contentEpoch)
        return Reason::OldEpoch;
    if (input.resourceGeneration != active.resourceGeneration) return Reason::KeyMismatch;
    if (input.validity == SourceValidity::Invalid) return Reason::InvalidSource;
    if (input.validity != SourceValidity::Valid) return Reason::UnknownValidity;
    if (!input.descriptor.valid()) return Reason::InvalidDescriptor;
    if (!input.settings.valid()) return Reason::InvalidSettings;
    return Reason::None;
}
inline Reason completion_problem(const JobContract& expected, const CompletedFrame& ready,
                                 const Epochs& active, uint64_t tick)
{
    if (!expected.key.valid() || expected.key.frame != expected.input.key ||
        expected.key.historyEpoch != active.historyEpoch || expected.key.resourceGeneration != active.resourceGeneration ||
        expected.input.resourceGeneration != active.resourceGeneration || ready.job != expected || expected.deadlineTick != tick)
        return Reason::KeyMismatch;
    if (const auto problem = input_problem(expected.input, active); problem != Reason::None) return problem;
    if (ready.publication == PublicationState::Expired) return Reason::Expired;
    if (ready.publication == PublicationState::Cancelled) return Reason::Cancelled;
    if (ready.publication != PublicationState::Completed || !ready.producerComplete || !ready.workerComplete)
        return Reason::DeadlineMiss;
    if (!ready.evaluated) return Reason::EvaluationFailure;
    return Reason::None;
}
// Caller snapshots completion BEFORE selection and then latches this value for every view.
// Raw means the untouched private snapshot, not a recapture or current-source substitute.
inline Selection select_for_tick(const Epochs& active, Phase phase, const IngressSample& current,
                                 const IngressSample* previous = nullptr, const JobContract* expected = nullptr,
                                 const CompletedFrame* ready = nullptr)
{
    if (!current.settings.enabled)
        return {current.canonicalTick, OutputKind::CurrentSource, Status::Disabled, Reason::None, std::nullopt, std::nullopt, false};
    if (const auto problem = input_problem(current, active); problem != Reason::None)
        return {current.canonicalTick, OutputKind::CurrentSource, Status::Bypassed, problem, std::nullopt, std::nullopt, true};
    if (phase == Phase::Priming)
        return {current.canonicalTick, OutputKind::PrimingRaw, Status::Priming, Reason::None, current.key, std::nullopt, false};
    if (!previous)
        return {current.canonicalTick, OutputKind::CurrentSource, Status::Bypassed, Reason::MissingPrevious, std::nullopt, std::nullopt, true};
    if (const auto problem = input_problem(*previous, active); problem != Reason::None)
        return {current.canonicalTick, OutputKind::CurrentSource, Status::Bypassed, problem, std::nullopt, std::nullopt, true};
    if (previous->key.ingressSequence >= current.key.ingressSequence ||
        current.key.ingressSequence - previous->key.ingressSequence != 1 ||
        previous->canonicalTick != current.precedingCanonicalTick || previous->sourceIdentity != current.sourceIdentity ||
        previous->deviceIdentity != current.deviceIdentity || previous->settings != current.settings ||
        previous->descriptor != current.descriptor)
        return {current.canonicalTick, OutputKind::CurrentSource, Status::Bypassed, Reason::KeyMismatch, std::nullopt, std::nullopt, true};
    Reason problem = Reason::DeadlineMiss;
    if (expected && expected->input != *previous) problem = Reason::KeyMismatch;
    else if (expected && ready) problem = completion_problem(*expected, *ready, active, current.canonicalTick);
    if (problem == Reason::None)
        return {current.canonicalTick, OutputKind::DelayedNr, Status::Applied, Reason::None, previous->key, expected->key, false};
    // A job that is only late keeps running in order on the model queue, so NR and OFA history stay joint;
    // only a frame the model never got (no expected job) or a refused/failed result resets them.
    return {current.canonicalTick, OutputKind::DelayedRaw, problem == Reason::EvaluationFailure ? Status::Error : Status::Bypassed,
            problem, previous->key, std::nullopt, !(problem == Reason::DeadlineMiss && expected)};
}

// A late NR result keeps the temporal history, so the frame between two NR frames re-shows the NR frame
// already in the output instead of flashing the raw frame. After one repeat,
// advance on matched raw input rather than freezing a moving scene.
inline constexpr unsigned kMaxHeldNrFrames = 1;
inline bool hold_previous_nr(const Selection& selected, bool targetHoldsNr, uint64_t targetTick, unsigned held) noexcept
{
    return selected.kind == OutputKind::DelayedRaw && selected.reason == Reason::DeadlineMiss && !selected.resetTemporal &&
           targetHoldsNr && targetTick + 1 == selected.canonicalTick && held < kMaxHeldNrFrames;
}

enum class TickAction { CaptureOnce, AwaitLatch, ReuseLatch, Reject };
// Only canonical capture/latch ownership, not a scheduler. One object per instance.
// Calls are serialized by the OBS graphics-thread owner; no locking or foreign calls.
class PerInstanceTick {
    const uint64_t instanceId_;
    uint64_t tick_ = 0;
    std::optional<Selection> selection_;
public:
    explicit PerInstanceTick(uint64_t instanceId) : instanceId_(instanceId) {}
    PerInstanceTick(const PerInstanceTick&) = delete;
    PerInstanceTick& operator=(const PerInstanceTick&) = delete;
    TickAction claim(uint64_t tick)
    {
        if (!instanceId_ || !tick || tick < tick_) return TickAction::Reject;
        if (tick == tick_) return selection_ ? TickAction::ReuseLatch : TickAction::AwaitLatch;
        tick_ = tick;
        selection_.reset();
        return TickAction::CaptureOnce;
    }
    bool latch(uint64_t tick, const Selection& selection)
    {
        if (!tick_ || tick != tick_ || selection.canonicalTick != tick || selection_ ||
            (selection.frame && selection.frame->instanceId != instanceId_)) return false;
        selection_.emplace(selection);
        return true;
    }
    const Selection* peek(uint64_t tick) const
    {
        return tick == tick_ && selection_ ? &*selection_ : nullptr;
    }
};
enum class ResetCause { SourceChanged, Cut, InvalidInput, SettingsChanged, ExtentChanged,
    FormatChanged, DeviceChanged, Disabled, EvaluationSkipped, EvaluationFailure, DeadlineMiss };
struct ResetTransition {
    const Epochs next;
    const bool resetNr, resetOfa, discardDelayed;
};
// Missed/skipped/failed evaluation preserves raw n-1 phase, but resets BOTH histories.
// Source/settings/device/cut/etc discard delayed eligibility, then explicitly prime again.
// Resource replacement is admitted only after checking the retirement budget below.
inline std::optional<ResetTransition> reset_epochs(const Epochs& before, ResetCause cause)
{
    const bool content = cause != ResetCause::EvaluationSkipped && cause != ResetCause::EvaluationFailure &&
                         cause != ResetCause::DeadlineMiss;
    const bool resource = cause == ResetCause::SettingsChanged || cause == ResetCause::ExtentChanged ||
                          cause == ResetCause::FormatChanged || cause == ResetCause::DeviceChanged;
    const auto max = std::numeric_limits<uint64_t>::max();
    if (!before.valid() || before.historyEpoch == max || (content && before.contentEpoch == max) ||
        (resource && before.resourceGeneration == max)) return std::nullopt;
    return ResetTransition{{before.instanceId, before.contentEpoch + (content ? 1 : 0), before.historyEpoch + 1,
                            before.resourceGeneration + (resource ? 1 : 0)}, true, true, content};
}

struct SlotOwnership {
    const std::optional<JobKey> owner;
    const bool submitted, recordingDiscarded, producerComplete, workerComplete, consumerComplete;
};
// Publication state is deliberately absent: expiry/cancel is NOT real completion.
inline bool can_reuse(const SlotOwnership& slot)
{
    if (!slot.owner) return true;
    return slot.producerComplete && slot.consumerComplete &&
           (slot.submitted ? slot.workerComplete : slot.recordingDiscarded);
}
inline std::optional<size_t> admit_slot(std::span<const SlotOwnership> slots)
{
    if (slots.size() != 3) return std::nullopt;
    for (size_t i = 0; i < slots.size(); ++i) if (can_reuse(slots[i])) return i;
    return std::nullopt; // Visible SlotsFull bypass/admission skip; never wait or allocate slot4.
}
struct RetiredGeneration {
    const uint64_t generation;
    const std::array<SlotOwnership, 3> slots;
    const bool featureComplete, recordingsDiscarded;
};
inline bool can_collect(const RetiredGeneration& retired)
{
    if (!retired.featureComplete || !retired.recordingsDiscarded) return false;
    for (const auto& slot : retired.slots) if (!can_reuse(slot)) return false;
    return true;
}
enum class RetirementAction { Retire, AlreadyRetired, BudgetExhausted, Reject };
inline RetirementAction admit_retirement(uint64_t generation, std::span<const RetiredGeneration> retired)
{
    if (!generation || retired.size() > 2) return RetirementAction::Reject;
    for (const auto& entry : retired) if (entry.generation == generation) return RetirementAction::AlreadyRetired;
    return retired.size() == 2 ? RetirementAction::BudgetExhausted : RetirementAction::Retire;
}
} // namespace nr
