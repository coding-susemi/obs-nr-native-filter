// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "nr_runtime.h"
#include "nr_model_passes.h"
#include <obs.h>
namespace nr::properties {
inline constexpr char default_runtime[]="";
// The 310.8.0.0 owner identity stays the default resolver; nr::runtime::allowed_runtimes()
// is the single admission table for both pinned builds.
inline constexpr char runtime_sha256[]="e67dee209320cdafe0e93e45675d7aa34323a53acc57a72b2e40a181581c989a";
// tuning is decoded from the seven nr_* model controls; ranges follow OptiScaler [DlssNr]
// (preset 0..3, style 0..2, intensity/localStructure/localTone 0..2, skinStructure -1..2).
struct Values { bool enabled;std::string runtimePath;CompositionStrength strength;std::string reason;ModelTuning tuning;
    uint32_t passes=1,workScale=75;std::optional<ModelTuning> pass2Tuning{};StabilizeSettings stabilize{};
    bool perfModel=false,dedupReuse=false;std::string runtimeSha256;bool runtimeSupportsModelB=false;
    NrFineTuneSettings fineTune{};NrTemporalSettings temporal{};NrReuseMode reuse=NrReuseMode::Off;
    CompositionStrength stackStrength{1}; };
struct StatusSnapshot {std::string state,reason;};
std::optional<unsigned> deadline_warning(uint32_t total,uint32_t late);
struct DeadlineSnapshot {const uint64_t packed;const std::optional<unsigned> warning;const bool changed;};
// One graphics-thread owner per filter; caller supplies each distinct nonzero video timestamp.
class DeadlineWindow {
    uint64_t start_=0;
    uint32_t total_=0,late_=0;
    bool warning_=false;
public:
    std::optional<DeadlineSnapshot> observe(uint64_t now,const StatusSnapshot&);
};
struct Configuration {std::shared_ptr<const Settings> settings;std::string reason;};
void defaults(obs_data_t*);
std::filesystem::path utf8_path(const std::string&);
Values decode(obs_data_t*,const std::string& admittedText,const std::string& immutableRuntime);
using RuntimeInspector=runtime::Inspection (*)(const runtime::RuntimeIdentity&);
Values admit(obs_data_t*,RuntimeInspector=runtime::inspect,const std::filesystem::path& installedRuntime={});
std::shared_ptr<const Settings> updated(const std::shared_ptr<const Settings>&,const Values&);
bool effective_enabled(bool configured,bool sourceEnabled);
NrReuseMode effective_reuse(NrReuseMode configured,bool videoOutputActive);
StatusSnapshot status(Status,Reason);
struct Labels {
    const char* enabled="Enable native NR";
    const char* strength="Composition strength";
    const char* passes="NR passes";
    const char* workScale="NR working scale";
    const char* perfModel="Use performance model (Model B, 310.9.16.0)";
    const char* dedupReuse="Reuse duplicate frames in the NR worker [Recommended]";
    const char* runtimeInfo="NR runtime";
    const char* hintPerfModel="310.9.16.0 only: switches the NGX NR network from Model A full weights to the verified Model B small-FP8 preset. 310.8.0.0 keeps Model A.";
    const char* hintDedupReuse="When consecutive source frames are identical, reuse the previous NR result instead of evaluating again.";
    const char* perfModelUnavailable="Performance model (Model B) needs the 310.9.16.0 NR runtime; the current runtime keeps Model A.";
    const char* preset="NR model preset (0-3)";
    const char* style="NR style";
    const char* styleStandard="Standard";
    const char* styleNatural="Natural";
    const char* styleCinematic="Cinematic";
    const char* intensity="NR intensity (0-2)";
    const char* localStructure="Local structure (0-2)";
    const char* localTone="Local tone (0-2)";
    const char* skinStructure="Skin structure (-1 = follow local structure)";
    const char* autoMask="Automatic mask";
    const char* pass2Custom="Custom 2nd pass tuning";
    const char* pass2Preset="2nd pass preset (0-3)";
    const char* pass2Style="2nd pass style";
    const char* pass2Intensity="2nd pass intensity (0-2)";
    const char* pass2LocalStructure="2nd pass local structure (0-2)";
    const char* pass2LocalTone="2nd pass local tone (0-2)";
    const char* pass2SkinStructure="2nd pass skin structure (-1 = follow local)";
    const char* pass2AutoMask="2nd pass automatic mask";
    const char* groupBasic="Basic / Preset / Performance";
    const char* groupPass1="1st Pass NR Picture Control";
    const char* groupPass2="2nd Pass Combo (2-pass only)";
    const char* groupFineTune="NR Fine-Tune (Veyra)";
    const char* groupStabilize="Anti-flicker / Stabilizer (Veyra)";
    const char* groupStatus="FPS HUD / Status";
    const char* fineEnabled="Enable NR fine-tune";
    const char* hintFineTune="Shapes NR brightness limits, chroma, tonal balance, detail, and halo suppression without changing the base codec.";
    const char* fineMaxBrighten="Max brighten (EV stops, 0 = off)";
    const char* fineMaxDarken="Max darken (EV stops, 0 = off)";
    const char* fineHue="Hue transfer (0-4)";
    const char* fineMaxChroma="Max chroma excursion (0-2, 0 = off)";
    const char* fineShadows="Shadows (0-4)";
    const char* fineMidtones="Midtones (0-4)";
    const char* fineHighlights="Highlights (0-4)";
    const char* fineTone="Tone (0-4)";
    const char* fineTexture="Texture (0-4)";
    const char* fineClarity="Clarity (0-4)";
    const char* fineRadius="Detail radius (1-4 px)";
    const char* fineDarkHalo="Dark halo suppression (0-1)";
    const char* fineBrightHalo="Bright halo suppression (0-1)";
    const char* temporalTier="Temporal stability mode (4-tier)";
    const char* temporalTierStatic="Static (no motion warp)";
    const char* temporalTierFlow="Flow (motion-compensated)";
    const char* temporalTierFlowPlus="Flow+ (motion + occlusion guard)";
    const char* temporalTierLowFreq="Low-frequency (shimmer reducer) [Recommended]";
    const char* hintTemporalTier="Selects the 4-tier Veyra temporal residual filter. Low-frequency falls back to Flow if its reducer shader is absent.";
    const char* reuseMode="Preview NR motion reuse";
    const char* reuseOff="Off (evaluate every unique frame)";
    const char* reuseAuto="Auto (conservative cadence)";
    const char* reuseHalf="1/2 cadence (warp every 2nd frame)";
    const char* reuseThird="1/3 cadence (warp every 3rd frame)";
    const char* reuseQuarter="1/4 cadence (warp every 4th frame)";
    const char* hintReuseMode="Preview only (SDR full-frame): reuses the previous NR residual with optical-flow motion warp on intermediate frames to lower GPU load.";
    const char* quickPreset="Quick preset";
    const char* quickPresetCustom="Custom (keep current values)";
    const char* quickPresetVeyra="Veyra Standard + Anti-flicker [Recommended]";
    const char* quickPresetCombo="2-Pass Combo (Standard + Cinematic)";
    const char* quickPresetNatural="Natural (Soft detail)";
    const char* quickPresetFast="Fast (75% working scale)";
    const char* showAdvanced="Show advanced settings";
    const char* hintShowAdvanced="Show or fold 1st/2nd pass tuning, NR Fine-Tune (Veyra), 4-tier temporal stabilization, motion reuse, FPS overlay, and split comparison controls.";
    const char* temporalStability="Temporal stability (0-1)";
    const char* holdEnabled="Static output stabilizer (zero-ghosting)";
    const char* holdStrength="Static stabilizer strength (0.1-1)";
    const char* holdTolerance="Static change tolerance (0.005-0.10)";
    const char* motionMode="NR motion tracking mode";
    const char* motionRefined="Veyra block vectors (NvofDensify)";
    const char* motionBilinear="Veyra refined optical flow (Refine+Fill+Subpixel) [Recommended]";
    const char* motionZero="Zero motion (disable motion warp)";
    const char* hintMotion="Recommended runs the Veyra 2.2.5 chain: FlowRefine 3x3 luma matching, FlowFill hole repair, FlowSubpixel Lucas-Kanade and static HUD/subtitle motion protection. Block vectors is the fast cost-checked densify path.";
    const char* fpsOverlay="Pre/Post FPS overlay";
    const char* fpsOverlayOff="Off (clean output)";
    const char* fpsOverlayTopLeft="Top-Left";
    const char* fpsOverlayTopRight="Top-Right";
    const char* hintQuickPreset="Apply a Veyra-style recommended profile in one click, or leave on Custom.";
    const char* hintWorkScale="Lower working scale (75%) saves GPU frame time on 1440p/4K or 2-pass.";
    const char* hintPass2="Run a second NR pass with an independent style (e.g. 1st Standard + 2nd Cinematic).";
    const char* hintTemporal="Motion-compensated temporal smoothing using NVOF optical flow (reduces camera-pan shimmer).";
    const char* hintHold="Locks stationary background/UI pixels when source luma changes by <= tolerance; zero ghosting on moving objects.";
    const char* statusText=nullptr; // already localized status/reason line; null = raw code
    const char* reasonText=nullptr;
    const char* deadlineText=nullptr;
    const char* passesText=nullptr;
    const char* runtimeInfoText=nullptr; // admitted version/model capability, null = label only
    bool perfModelAvailable=true;
    model::PassStatus passStatus{1,1,0,0};
};
// Resolves the Model B, dedup-reuse, and runtime labels through the module locale. The
// caller keeps the struct defaults for every other field and for perfModelUnavailable.
Labels localized_labels();
void sync_visibility(obs_properties_t*,obs_data_t*);
obs_properties_t* controls(const StatusSnapshot&,const Labels& labels=Labels{});
}
