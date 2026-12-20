// SPDX-License-Identifier: GPL-3.0-only
#include "nr_properties.h"
#include "nr_core.h"
#include <obs-module.h>
namespace nr::properties {
std::optional<unsigned> deadline_warning(uint32_t total,uint32_t late)
{
    if(!total || uint64_t{late}*10<total)return std::nullopt;
    return static_cast<unsigned>(std::min(uint64_t{100},(uint64_t{late}*100+total/2)/total));
}
std::optional<DeadlineSnapshot> DeadlineWindow::observe(uint64_t now,const StatusSnapshot& snapshot)
{
    if(!start_)start_=now;
    if(snapshot.state!="priming" && snapshot.reason!="awaitingSettingsObservation") {
        ++total_;
        if(snapshot.state=="bypassed" && (snapshot.reason=="deadlineMiss" || snapshot.reason=="slotsFull"))++late_;
    }
    if(now-start_<5000000000ull)return std::nullopt;
    const auto warning=deadline_warning(total_,late_);
    const DeadlineSnapshot result{(uint64_t{total_}<<32)|late_,warning,warning.has_value()!=warning_};
    warning_=warning.has_value();start_=now;total_=late_=0;
    return result;
}
std::filesystem::path utf8_path(const std::string& value)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(value.data()),value.size()));
}
static constexpr double defaultTemporalStability=0.15, defaultHoldStrength=0.25, defaultHoldTolerance=0.015;

void defaults(obs_data_t* data)
{
    const auto tuning=core_default_tuning();
    obs_data_set_default_bool(data,"nr_enabled",true);
    obs_data_set_default_string(data,"nr_runtime_path",default_runtime);
    // Composition is a 0..1 blend; model intensity is a separate 0..2 control.
    obs_data_set_default_double(data,"nr_strength",0.85);
    obs_data_set_default_int(data,"nr_passes",1);
    obs_data_set_default_int(data,"nr_work_scale",75);
    obs_data_set_default_bool(data,"nr_perf_model",false);
    obs_data_set_default_bool(data,"nr_dedup_reuse",true);
    obs_data_set_default_int(data,"nr_preset",tuning.preset);
    obs_data_set_default_int(data,"nr_style",tuning.style);
    obs_data_set_default_double(data,"nr_intensity",tuning.intensity);
    obs_data_set_default_double(data,"nr_local_structure",tuning.localStructure);
    // Owner decision #768 A (2026-11-03): the OBS default keeps source brightness (local tone 0).
    // Vendor default 1 lifted shadows/green in copy-OBS ow30; core_default_tuning() stays the vendor value.
    obs_data_set_default_double(data,"nr_local_tone",0);
    obs_data_set_default_double(data,"nr_skin_structure",tuning.skinStructure);
    obs_data_set_default_bool(data,"nr_auto_mask",tuning.autoMask);
    obs_data_set_default_bool(data,"nr_pass2_custom",false);
    obs_data_set_default_int(data,"nr_pass2_preset",tuning.preset);
    obs_data_set_default_int(data,"nr_pass2_style",2); // Default 2nd pass suggestion: Cinematic (2) when custom enabled
    obs_data_set_default_double(data,"nr_pass2_intensity",tuning.intensity);
    obs_data_set_default_double(data,"nr_pass2_local_structure",tuning.localStructure);
    obs_data_set_default_double(data,"nr_pass2_local_tone",0);
    obs_data_set_default_double(data,"nr_pass2_skin_structure",tuning.skinStructure);
    obs_data_set_default_bool(data,"nr_pass2_auto_mask",tuning.autoMask);
    obs_data_set_default_double(data,"nr_temporal_stability",defaultTemporalStability);
    obs_data_set_default_int(data,"nr_temporal_tier",static_cast<int>(NrTemporalTier::LowFrequency));
    obs_data_set_default_bool(data,"nr_hold_enabled",false);
    obs_data_set_default_double(data,"nr_hold_strength",defaultHoldStrength);
    obs_data_set_default_double(data,"nr_hold_tolerance",defaultHoldTolerance);
    obs_data_set_default_int(data,"nr_motion_mode",1);
    obs_data_set_default_int(data,"nr_reuse_mode",static_cast<int>(NrReuseMode::Off));
    const NrFineTuneSettings fine{};
    obs_data_set_default_bool(data,"nr_fine_enabled",fine.enabled);
    obs_data_set_default_double(data,"nr_fine_max_brighten",fine.maxBrighten);
    obs_data_set_default_double(data,"nr_fine_max_darken",fine.maxDarken);
    obs_data_set_default_double(data,"nr_fine_hue",fine.hue);
    obs_data_set_default_double(data,"nr_fine_max_chroma",fine.maxChroma);
    obs_data_set_default_double(data,"nr_fine_shadows",fine.shadows);
    obs_data_set_default_double(data,"nr_fine_midtones",fine.midtones);
    obs_data_set_default_double(data,"nr_fine_highlights",fine.highlights);
    obs_data_set_default_double(data,"nr_fine_tone",fine.tone);
    obs_data_set_default_double(data,"nr_fine_texture",fine.texture);
    obs_data_set_default_double(data,"nr_fine_clarity",fine.clarity);
    obs_data_set_default_double(data,"nr_fine_radius",fine.radius);
    obs_data_set_default_double(data,"nr_fine_dark_halo",fine.darkHalo);
    obs_data_set_default_double(data,"nr_fine_bright_halo",fine.brightHalo);
    obs_data_set_default_int(data,"nr_quick_preset",0);
    obs_data_set_default_bool(data,"nr_show_advanced",false);
    obs_data_set_default_int(data,"nr_fps_overlay",0);
}
static bool within(double value,double low,double high)
{
    return std::isfinite(value) && value>=low && value<=high;
}
static bool has_key(obs_data_t* data,const char* key)
{
    return obs_data_has_user_value(data,key) || obs_data_has_default_value(data,key);
}
static double read_double_or(obs_data_t* data,const char* key,double fallback)
{
    return has_key(data,key)?obs_data_get_double(data,key):fallback;
}
static long long read_int_or(obs_data_t* data,const char* key,long long fallback)
{
    return has_key(data,key)?obs_data_get_int(data,key):fallback;
}
static ModelTuning read_tuning_keys(obs_data_t* data,const char* prefix,bool& valid)
{
    const auto k=[prefix](const char* s){return std::string(prefix)+s;};
    const auto preset=obs_data_get_int(data,k("preset").c_str());
    const auto style=obs_data_get_int(data,k("style").c_str());
    const double intensity=obs_data_get_double(data,k("intensity").c_str());
    const double localStructure=obs_data_get_double(data,k("local_structure").c_str());
    const double localTone=obs_data_get_double(data,k("local_tone").c_str());
    const double skinStructure=obs_data_get_double(data,k("skin_structure").c_str());
    const bool presetValid=preset>=0 && preset<=3, styleValid=style>=0 && style<=2;
    valid=presetValid && styleValid && within(intensity,0,2) && within(localStructure,0,2) &&
        within(localTone,0,2) && within(skinStructure,-1,2);
    return {presetValid?static_cast<uint32_t>(preset):0u,styleValid?static_cast<uint32_t>(style):0u,
        static_cast<float>(intensity),static_cast<float>(localStructure),static_cast<float>(localTone),
        static_cast<float>(skinStructure),obs_data_get_bool(data,k("auto_mask").c_str())};
}
static Values read(obs_data_t* data)
{
    bool tuningValid=false;
    const auto tuning=read_tuning_keys(data,"nr_",tuningValid);
    Values v{obs_data_get_bool(data,"nr_enabled"),obs_data_get_string(data,"nr_runtime_path"),
        {static_cast<float>(obs_data_get_double(data,"nr_strength"))},{},tuning};
    const bool pass2Custom=obs_data_get_bool(data,"nr_pass2_custom");
    bool pass2Valid=true;
    if(pass2Custom) {
        v.pass2Tuning.emplace(read_tuning_keys(data,"nr_pass2_",pass2Valid));
    }
    const double strength=obs_data_get_double(data,"nr_strength");
    const auto passes=obs_data_has_user_value(data,"nr_passes") || obs_data_has_default_value(data,"nr_passes")?
        obs_data_get_int(data,"nr_passes"):1;
    const auto scale=obs_data_has_user_value(data,"nr_work_scale") || obs_data_has_default_value(data,"nr_work_scale")?
        obs_data_get_int(data,"nr_work_scale"):100;
    const bool passesValid=passes>=1 && passes<=2, scaleValid=scale>=50 && scale<=100;
    if(passesValid)v.passes=static_cast<uint32_t>(passes);
    if(scaleValid)v.workScale=static_cast<uint32_t>(scale);
    const double temporal=obs_data_has_user_value(data,"nr_temporal_stability") || obs_data_has_default_value(data,"nr_temporal_stability")?
        obs_data_get_double(data,"nr_temporal_stability"):defaultTemporalStability;
    const bool holdOn=obs_data_get_bool(data,"nr_hold_enabled");
    const double holdStrength=obs_data_has_user_value(data,"nr_hold_strength") || obs_data_has_default_value(data,"nr_hold_strength")?
        obs_data_get_double(data,"nr_hold_strength"):defaultHoldStrength;
    const double holdTolerance=obs_data_has_user_value(data,"nr_hold_tolerance") || obs_data_has_default_value(data,"nr_hold_tolerance")?
        obs_data_get_double(data,"nr_hold_tolerance"):defaultHoldTolerance;
    const auto motionMode=obs_data_has_user_value(data,"nr_motion_mode") || obs_data_has_default_value(data,"nr_motion_mode")?
        obs_data_get_int(data,"nr_motion_mode"):1;
    const bool stabValid=within(temporal,0,1) && within(holdStrength,0.1,1) && within(holdTolerance,0.005,0.10) &&
        motionMode>=0 && motionMode<=2;
    const auto rawTier=read_int_or(data,"nr_temporal_tier",static_cast<long long>(NrTemporalTier::LowFrequency));
    const bool tierValid=rawTier>=0 && rawTier<=3 && valid_nr_temporal_tier(static_cast<NrTemporalTier>(rawTier));
    if(stabValid) {
        v.stabilize={static_cast<float>(temporal),holdOn?static_cast<float>(holdStrength):0.0f,
            static_cast<float>(holdTolerance),static_cast<uint32_t>(motionMode)};
    }
    if(stabValid && tierValid) {
        v.temporal={static_cast<NrTemporalTier>(rawTier),static_cast<float>(temporal),
            {holdOn?static_cast<float>(holdStrength):0.0f,static_cast<float>(holdTolerance)}};
    }
    const auto rawReuse=read_int_or(data,"nr_reuse_mode",static_cast<long long>(NrReuseMode::Off));
    const bool reuseValid=rawReuse>=0 && rawReuse<=4 && valid_nr_reuse_mode(static_cast<NrReuseMode>(rawReuse));
    if(reuseValid)v.reuse=static_cast<NrReuseMode>(rawReuse);
    const NrFineTuneSettings fineDefault{};
    const NrFineTuneSettings fine{
        has_key(data,"nr_fine_enabled") && obs_data_get_bool(data,"nr_fine_enabled"),
        static_cast<float>(read_double_or(data,"nr_fine_max_brighten",fineDefault.maxBrighten)),
        static_cast<float>(read_double_or(data,"nr_fine_max_darken",fineDefault.maxDarken)),
        static_cast<float>(read_double_or(data,"nr_fine_hue",fineDefault.hue)),
        static_cast<float>(read_double_or(data,"nr_fine_max_chroma",fineDefault.maxChroma)),
        static_cast<float>(read_double_or(data,"nr_fine_shadows",fineDefault.shadows)),
        static_cast<float>(read_double_or(data,"nr_fine_midtones",fineDefault.midtones)),
        static_cast<float>(read_double_or(data,"nr_fine_highlights",fineDefault.highlights)),
        static_cast<float>(read_double_or(data,"nr_fine_tone",fineDefault.tone)),
        static_cast<float>(read_double_or(data,"nr_fine_texture",fineDefault.texture)),
        static_cast<float>(read_double_or(data,"nr_fine_clarity",fineDefault.clarity)),
        static_cast<float>(read_double_or(data,"nr_fine_radius",fineDefault.radius)),
        static_cast<float>(read_double_or(data,"nr_fine_dark_halo",fineDefault.darkHalo)),
        static_cast<float>(read_double_or(data,"nr_fine_bright_halo",fineDefault.brightHalo)),
    };
    const bool fineValid=fine.valid();
    if(fineValid)v.fineTune=fine;
    if(!std::isfinite(strength) || strength<0 || strength>1)v.reason="invalidStrength";
    else if(!tuningValid || !pass2Valid || !stabValid || !tierValid || !reuseValid || !fineValid)v.reason="invalidTuning";
    else if(!passesValid)v.reason="invalidPasses";
    else if(!scaleValid)v.reason="invalidWorkScale";
    v.perfModel=obs_data_get_bool(data,"nr_perf_model");
    v.dedupReuse=!(obs_data_has_user_value(data,"nr_dedup_reuse") ||
        obs_data_has_default_value(data,"nr_dedup_reuse")) || obs_data_get_bool(data,"nr_dedup_reuse");
    return v;
}
Values decode(obs_data_t* data,const std::string& admittedText,const std::string& immutableRuntime)
{
    auto v=read(data);
    if(immutableRuntime.empty()) {if(v.reason.empty())v.reason="filterRecreateRequired";}
    else if(v.runtimePath==admittedText || v.runtimePath==immutableRuntime)v.runtimePath=immutableRuntime;
    else if(v.reason.empty())v.reason="runtimeChangeRequiresRecreate";
    return v;
}
Values admit(obs_data_t* data,RuntimeInspector inspector,const std::filesystem::path& installedRuntime)
{
    auto v=read(data);
    try {
        auto path=utf8_path(v.runtimePath);
        if(!path.empty() && !path.is_absolute()) {if(v.reason.empty())v.reason="runtimePathNotAbsolute";return v;}
        // Only a missing override may recover automatically. Existing files
        // must still pass admission; a directory or denied path is not a hint.
        if(path.empty() || !std::filesystem::exists(path))path=installedRuntime;
        if(!path.is_absolute() || !std::filesystem::is_regular_file(path)) {
            if(v.reason.empty())v.reason="runtimeMissing";
            return v;
        }
        const auto canonical=std::filesystem::canonical(path);
        // One inspection, one digest read. The legacy identity is the expected hash;
        // a 310.9.16.0 file reports hashMismatch but still carries its computed digest,
        // which is matched against the same allowlist below. A digest equal to a pinned
        // entry is the exact known-good bytes, so no second 276 MB hash is needed.
        const auto candidates=runtime::allowed_runtimes();
        const auto inspection=inspector({canonical,std::string(candidates.front().sha256)});
        const auto* admitted=inspection.accepted && inspection.sha256.empty()?
            &candidates.front():runtime::runtime_variant(inspection.sha256);
        if(!admitted) {
            const std::string reason=inspection.accepted || inspection.reason.empty()?"hashMismatch":inspection.reason;
            if(v.reason.empty())v.reason=reason;
            return v;
        }
        v.runtimeSha256=admitted->sha256;
        v.runtimeSupportsModelB=admitted->supportsModelB;
        const auto text=canonical.generic_u8string();
        v.runtimePath.assign(reinterpret_cast<const char*>(text.data()),text.size());
    } catch(const std::exception&) {if(v.reason.empty())v.reason="runtimePathUnsupported";}
    return v;
}
std::shared_ptr<const Settings> updated(const std::shared_ptr<const Settings>& old,const Values& v)
{
    if(old && old->enabled==v.enabled && old->runtimePath==v.runtimePath && old->tuning==v.tuning &&
       old->passes==v.passes && old->workScale==v.workScale && old->pass2Tuning==v.pass2Tuning &&
       old->stabilize==v.stabilize && old->perfModel==v.perfModel && old->dedupReuse==v.dedupReuse &&
       old->fineTune==v.fineTune && old->temporal==v.temporal && old->reuse==v.reuse &&
       old->stackStrength==v.stackStrength &&
       (old->strength.value==v.strength.value || (std::isnan(old->strength.value) && std::isnan(v.strength.value))))return old;
    return std::make_shared<const Settings>(Settings{{old?old->revision.value+1:1},v.enabled,v.runtimePath,
        v.strength,v.tuning,v.passes,v.workScale,v.pass2Tuning,v.stabilize,v.perfModel,v.dedupReuse,
        v.fineTune,v.temporal,v.reuse,v.stackStrength});
}
bool effective_enabled(bool configured,bool sourceEnabled) {return configured && sourceEnabled;}
NrReuseMode effective_reuse(NrReuseMode configured,bool videoOutputActive)
{
    return videoOutputActive?NrReuseMode::Off:configured;
}
StatusSnapshot status(Status state,Reason reason)
{
    StatusSnapshot result;
    switch(state) {
    case Status::Applied:result.state="ready";break;
    case Status::Priming:result.state="priming";break;
    case Status::Disabled:result.state="bypassed";result.reason="disabled";return result;
    case Status::Bypassed:result.state="bypassed";break;
    case Status::Error:result.state="error";break;
    }
    switch(reason) {
    case Reason::None:result.reason="none";break;
    case Reason::MissingIdentity:result.reason="missingIdentity";break;
    case Reason::InvalidSource:result.reason="invalidSource";break;
    case Reason::UnknownValidity:result.reason="unknownValidity";break;
    case Reason::InvalidDescriptor:result.reason="invalidDescriptor";break;
    case Reason::InvalidSettings:result.reason="invalidSettings";break;
    case Reason::OldEpoch:result.reason="oldEpoch";break;
    case Reason::KeyMismatch:result.reason="keyMismatch";break;
    case Reason::MissingPrevious:result.reason="missingPrevious";break;
    case Reason::DeadlineMiss:result.reason="deadlineMiss";break;
    case Reason::Expired:result.reason="expired";break;
    case Reason::Cancelled:result.reason="cancelled";break;
    case Reason::EvaluationFailure:result.reason="evaluationFailure";break;
    case Reason::SlotsFull:result.reason="slotsFull";break;
    case Reason::RetirementBudget:result.reason="retirementBudget";break;
    case Reason::PassFailed:result.reason="passFailed";break;
    case Reason::WorkScaleTooSmall:result.reason="workScaleTooSmall";break;
    case Reason::ModelWarmup:result.reason="modelWarmup";break;
    }
    return result;
}
static bool matches_nr_preset(obs_data_t* data,long long preset,bool modelBAvailable)
{
    if(!data || preset<1 || preset>4)return false;
    auto close=[](double a,double b){return std::abs(a-b)<1e-6;};
    if(!close(obs_data_get_double(data,"nr_strength"),0.85) || obs_data_get_int(data,"nr_preset")!=2 ||
       !close(obs_data_get_double(data,"nr_local_tone"),0.0) || !close(obs_data_get_double(data,"nr_skin_structure"),-1.0) ||
       !obs_data_get_bool(data,"nr_auto_mask") || !close(obs_data_get_double(data,"nr_temporal_stability"),defaultTemporalStability) ||
       obs_data_get_int(data,"nr_temporal_tier")!=static_cast<long long>(NrTemporalTier::LowFrequency) ||
       obs_data_get_int(data,"nr_motion_mode")!=1 ||
       obs_data_get_bool(data,"nr_hold_enabled") || obs_data_get_bool(data,"nr_perf_model")!=(preset==1 && modelBAvailable) ||
       obs_data_get_int(data,"nr_reuse_mode")!=static_cast<long long>(NrReuseMode::Off) ||
       !obs_data_get_bool(data,"nr_dedup_reuse"))
        return false;
    if(preset==1)return obs_data_get_int(data,"nr_passes")==1 && obs_data_get_int(data,"nr_work_scale")==100 &&
        obs_data_get_int(data,"nr_style")==0 && close(obs_data_get_double(data,"nr_intensity"),1.0) &&
        close(obs_data_get_double(data,"nr_local_structure"),1.0) && !obs_data_get_bool(data,"nr_pass2_custom");
    if(preset==2)return obs_data_get_int(data,"nr_passes")==2 && obs_data_get_int(data,"nr_work_scale")==100 &&
        obs_data_get_int(data,"nr_style")==0 && close(obs_data_get_double(data,"nr_intensity"),1.0) &&
        close(obs_data_get_double(data,"nr_local_structure"),1.0) && obs_data_get_bool(data,"nr_pass2_custom") &&
        obs_data_get_int(data,"nr_pass2_preset")==2 && obs_data_get_int(data,"nr_pass2_style")==2 &&
        close(obs_data_get_double(data,"nr_pass2_intensity"),1.0) && close(obs_data_get_double(data,"nr_pass2_local_structure"),1.0) &&
        close(obs_data_get_double(data,"nr_pass2_local_tone"),0.0) && close(obs_data_get_double(data,"nr_pass2_skin_structure"),-1.0) &&
        obs_data_get_bool(data,"nr_pass2_auto_mask");
    if(preset==3)return obs_data_get_int(data,"nr_passes")==1 && obs_data_get_int(data,"nr_work_scale")==100 &&
        obs_data_get_int(data,"nr_style")==1 && close(obs_data_get_double(data,"nr_intensity"),0.85) &&
        close(obs_data_get_double(data,"nr_local_structure"),0.85) && !obs_data_get_bool(data,"nr_pass2_custom");
    return obs_data_get_int(data,"nr_passes")==1 && obs_data_get_int(data,"nr_work_scale")==75 &&
        obs_data_get_int(data,"nr_style")==0 && close(obs_data_get_double(data,"nr_intensity"),1.0) &&
        close(obs_data_get_double(data,"nr_local_structure"),1.0) && !obs_data_get_bool(data,"nr_pass2_custom");
}

void sync_visibility(obs_properties_t* props,obs_data_t* data)
{
    const bool showAdvanced=obs_data_get_bool(data,"nr_show_advanced");
    const bool twoPass=obs_data_get_int(data,"nr_passes")>=2;
    const bool pass2Custom=obs_data_get_bool(data,"nr_pass2_custom");
    const bool holdOn=obs_data_get_bool(data,"nr_hold_enabled");
    const bool fineOn=obs_data_get_bool(data,"nr_fine_enabled");
    if(auto* p=obs_properties_get(props,"nr_reuse_mode"))obs_property_set_visible(p,showAdvanced);
    if(auto* p=obs_properties_get(props,"nr_dedup_reuse"))
        obs_property_set_enabled(p,obs_data_get_int(data,"nr_reuse_mode")==static_cast<long long>(NrReuseMode::Off));
    if(auto* g=obs_properties_get(props,"nr_grp_pass1"))obs_property_set_visible(g,showAdvanced);
    if(auto* g=obs_properties_get(props,"nr_grp_pass2"))obs_property_set_visible(g,showAdvanced && twoPass);
    for(const auto* k:{"nr_pass2_preset","nr_pass2_style","nr_pass2_intensity","nr_pass2_local_structure",
        "nr_pass2_local_tone","nr_pass2_skin_structure","nr_pass2_auto_mask"}) {
        if(auto* p=obs_properties_get(props,k))obs_property_set_visible(p,twoPass && pass2Custom);
    }
    if(auto* g=obs_properties_get(props,"nr_grp_finetune"))obs_property_set_visible(g,showAdvanced);
    for(const auto* k:{"nr_fine_max_brighten","nr_fine_max_darken","nr_fine_hue","nr_fine_max_chroma",
        "nr_fine_shadows","nr_fine_midtones","nr_fine_highlights","nr_fine_tone","nr_fine_texture",
        "nr_fine_clarity","nr_fine_radius","nr_fine_dark_halo","nr_fine_bright_halo"}) {
        if(auto* p=obs_properties_get(props,k))obs_property_set_visible(p,fineOn);
    }
    if(auto* g=obs_properties_get(props,"nr_grp_stabilize"))obs_property_set_visible(g,showAdvanced);
    for(const auto* k:{"nr_hold_strength","nr_hold_tolerance"}) {
        if(auto* p=obs_properties_get(props,k))obs_property_set_visible(p,holdOn);
    }
    if(auto* p=obs_properties_get(props,"nr_fps_overlay"))obs_property_set_visible(p,showAdvanced);
    for(const auto* k:{"split_compare_enabled","split_compare_position","split_compare_swap"}) {
        if(auto* p=obs_properties_get(props,k))obs_property_set_visible(p,showAdvanced);
    }
}
static bool on_nr_preset_or_layout_changed(obs_properties_t* props,obs_property_t* prop,obs_data_t* data)
{
    if(!props || !data)return false;
    const char* pname=prop?obs_property_name(prop):nullptr;
    auto* perf=obs_properties_get(props,"nr_perf_model");
    const bool modelBAvailable=perf && obs_property_enabled(perf);
    if(pname && std::string(pname)=="nr_quick_preset") {
        const auto preset=obs_data_get_int(data,"nr_quick_preset");
        if(preset>=1 && preset<=4) {
            obs_data_set_double(data,"nr_strength",0.85);
            obs_data_set_int(data,"nr_preset",2);
            obs_data_set_double(data,"nr_local_tone",0.0);
            obs_data_set_double(data,"nr_skin_structure",-1.0);
            obs_data_set_bool(data,"nr_auto_mask",true);
            obs_data_set_int(data,"nr_temporal_tier",static_cast<long long>(NrTemporalTier::LowFrequency));
            obs_data_set_int(data,"nr_motion_mode",1);
            obs_data_set_double(data,"nr_temporal_stability",defaultTemporalStability);
            obs_data_set_bool(data,"nr_hold_enabled",false);
            obs_data_set_double(data,"nr_hold_strength",defaultHoldStrength);
            obs_data_set_double(data,"nr_hold_tolerance",defaultHoldTolerance);
            obs_data_set_bool(data,"nr_perf_model",preset==1 && modelBAvailable);
            obs_data_set_int(data,"nr_reuse_mode",static_cast<long long>(NrReuseMode::Off));
            obs_data_set_bool(data,"nr_dedup_reuse",true);
            if(preset==1) {
                obs_data_set_int(data,"nr_passes",1);
                obs_data_set_int(data,"nr_work_scale",100);
                obs_data_set_int(data,"nr_style",0);
                obs_data_set_double(data,"nr_intensity",1.0);
                obs_data_set_double(data,"nr_local_structure",1.0);
                obs_data_set_bool(data,"nr_pass2_custom",false);
            } else if(preset==2) {
                obs_data_set_int(data,"nr_passes",2);
                obs_data_set_int(data,"nr_work_scale",100);
                obs_data_set_int(data,"nr_style",0);
                obs_data_set_double(data,"nr_intensity",1.0);
                obs_data_set_double(data,"nr_local_structure",1.0);
                obs_data_set_bool(data,"nr_pass2_custom",true);
                obs_data_set_int(data,"nr_pass2_preset",2);
                obs_data_set_int(data,"nr_pass2_style",2);
                obs_data_set_double(data,"nr_pass2_intensity",1.0);
                obs_data_set_double(data,"nr_pass2_local_structure",1.0);
                obs_data_set_double(data,"nr_pass2_local_tone",0.0);
                obs_data_set_double(data,"nr_pass2_skin_structure",-1.0);
                obs_data_set_bool(data,"nr_pass2_auto_mask",true);
            } else if(preset==3) {
                obs_data_set_int(data,"nr_passes",1);
                obs_data_set_int(data,"nr_work_scale",100);
                obs_data_set_int(data,"nr_style",1);
                obs_data_set_double(data,"nr_intensity",0.85);
                obs_data_set_double(data,"nr_local_structure",0.85);
                obs_data_set_bool(data,"nr_pass2_custom",false);
            } else if(preset==4) {
                obs_data_set_int(data,"nr_passes",1);
                obs_data_set_int(data,"nr_work_scale",75);
                obs_data_set_int(data,"nr_style",0);
                obs_data_set_double(data,"nr_intensity",1.0);
                obs_data_set_double(data,"nr_local_structure",1.0);
                obs_data_set_bool(data,"nr_pass2_custom",false);
            }
        }
    } else if(pname && std::string(pname)!="nr_show_advanced") {
        const auto preset=obs_data_get_int(data,"nr_quick_preset");
        if(preset>=1 && preset<=4 && !matches_nr_preset(data,preset,modelBAvailable))
            obs_data_set_int(data,"nr_quick_preset",0);
    }
    sync_visibility(props,data);
    return true;
}
// Kept next to controls() so the plugin entry point and the contract tests resolve the
// Model B / dedup-reuse / runtime labels through the same locale lookups.
Labels localized_labels()
{
    Labels labels;
    labels.perfModel=obs_module_text("NR.PerfModel");
    labels.hintPerfModel=obs_module_text("NR.Hint.PerfModel");
    labels.dedupReuse=obs_module_text("NR.DedupReuse");
    labels.hintDedupReuse=obs_module_text("NR.Hint.DedupReuse");
    labels.runtimeInfo=obs_module_text("NR.RuntimeInfo");
    return labels;
}
obs_properties_t* controls(const StatusSnapshot& snapshot,const Labels& labels)
{
    auto* props=obs_properties_create();
    auto* grpBasic=obs_properties_create();
    obs_properties_add_bool(grpBasic,"nr_enabled",labels.enabled);
    auto* qp=obs_properties_add_list(grpBasic,"nr_quick_preset",labels.quickPreset,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(qp,labels.quickPresetCustom,0);
    obs_property_list_add_int(qp,labels.quickPresetVeyra,1);
    obs_property_list_add_int(qp,labels.quickPresetCombo,2);
    obs_property_list_add_int(qp,labels.quickPresetNatural,3);
    obs_property_list_add_int(qp,labels.quickPresetFast,4);
    obs_property_set_long_description(qp,labels.hintQuickPreset);
    obs_property_set_modified_callback(qp,on_nr_preset_or_layout_changed);

    obs_properties_add_float_slider(grpBasic,"nr_strength",labels.strength,0,1,.01);
    auto* pPasses=obs_properties_add_int_slider(grpBasic,"nr_passes",labels.passes,1,2,1);
    obs_property_set_modified_callback(pPasses,on_nr_preset_or_layout_changed);
    auto* pScale=obs_properties_add_int_slider(grpBasic,"nr_work_scale",labels.workScale,50,100,5);
    obs_property_int_set_suffix(pScale,"%");
    obs_property_set_long_description(pScale,labels.hintWorkScale);
    auto* pPerf=obs_properties_add_bool(grpBasic,"nr_perf_model",labels.perfModel);
    const bool modelBGated=!labels.perfModelAvailable && labels.perfModelUnavailable;
    obs_property_set_long_description(pPerf,modelBGated?labels.perfModelUnavailable:labels.hintPerfModel);
    obs_property_set_enabled(pPerf,labels.perfModelAvailable);
    auto* pDedup=obs_properties_add_bool(grpBasic,"nr_dedup_reuse",labels.dedupReuse);
    obs_property_set_long_description(pDedup,labels.hintDedupReuse);
    auto* pRuntime=obs_properties_add_text(grpBasic,"nr_runtime_info",
        labels.runtimeInfoText?labels.runtimeInfoText:labels.runtimeInfo,OBS_TEXT_INFO);
    obs_property_set_enabled(pRuntime,false);
    if(modelBGated) {
        auto* pUnavailable=obs_properties_add_text(grpBasic,"nr_perf_model_unavailable",labels.perfModelUnavailable,OBS_TEXT_INFO);
        obs_property_set_enabled(pUnavailable,false);
    }
    auto* pReuse=obs_properties_add_list(grpBasic,"nr_reuse_mode",labels.reuseMode,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(pReuse,labels.reuseOff,static_cast<long long>(NrReuseMode::Off));
    obs_property_list_add_int(pReuse,labels.reuseAuto,static_cast<long long>(NrReuseMode::Auto));
    obs_property_list_add_int(pReuse,labels.reuseHalf,static_cast<long long>(NrReuseMode::Half));
    obs_property_list_add_int(pReuse,labels.reuseThird,static_cast<long long>(NrReuseMode::Third));
    obs_property_list_add_int(pReuse,labels.reuseQuarter,static_cast<long long>(NrReuseMode::Quarter));
    obs_property_set_long_description(pReuse,labels.hintReuseMode);
    obs_property_set_visible(pReuse,false);
    auto* pAdv=obs_properties_add_bool(grpBasic,"nr_show_advanced",labels.showAdvanced);
    obs_property_set_long_description(pAdv,labels.hintShowAdvanced);
    obs_property_set_modified_callback(pAdv,on_nr_preset_or_layout_changed);
    obs_properties_add_group(props,"nr_grp_basic",labels.groupBasic,OBS_GROUP_NORMAL,grpBasic);

    auto* grpPass1=obs_properties_create();
    obs_properties_add_int_slider(grpPass1,"nr_preset",labels.preset,0,3,1);
    auto* style=obs_properties_add_list(grpPass1,"nr_style",labels.style,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(style,labels.styleStandard,0);
    obs_property_list_add_int(style,labels.styleNatural,1);
    obs_property_list_add_int(style,labels.styleCinematic,2);
    obs_properties_add_float_slider(grpPass1,"nr_intensity",labels.intensity,0,2,.05);
    obs_properties_add_float_slider(grpPass1,"nr_local_structure",labels.localStructure,0,2,.05);
    obs_properties_add_float_slider(grpPass1,"nr_local_tone",labels.localTone,0,2,.05);
    obs_properties_add_float_slider(grpPass1,"nr_skin_structure",labels.skinStructure,-1,2,.05);
    obs_properties_add_bool(grpPass1,"nr_auto_mask",labels.autoMask);
    auto* gPass1=obs_properties_add_group(props,"nr_grp_pass1",labels.groupPass1,OBS_GROUP_NORMAL,grpPass1);
    obs_property_set_visible(gPass1,false);

    auto* grpPass2=obs_properties_create();
    auto* p2Custom=obs_properties_add_bool(grpPass2,"nr_pass2_custom",labels.pass2Custom);
    obs_property_set_long_description(p2Custom,labels.hintPass2);
    obs_property_set_modified_callback(p2Custom,on_nr_preset_or_layout_changed);
    obs_properties_add_int_slider(grpPass2,"nr_pass2_preset",labels.pass2Preset,0,3,1);
    auto* p2style=obs_properties_add_list(grpPass2,"nr_pass2_style",labels.pass2Style,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(p2style,labels.styleStandard,0);
    obs_property_list_add_int(p2style,labels.styleNatural,1);
    obs_property_list_add_int(p2style,labels.styleCinematic,2);
    obs_properties_add_float_slider(grpPass2,"nr_pass2_intensity",labels.pass2Intensity,0,2,.05);
    obs_properties_add_float_slider(grpPass2,"nr_pass2_local_structure",labels.pass2LocalStructure,0,2,.05);
    obs_properties_add_float_slider(grpPass2,"nr_pass2_local_tone",labels.pass2LocalTone,0,2,.05);
    obs_properties_add_float_slider(grpPass2,"nr_pass2_skin_structure",labels.pass2SkinStructure,-1,2,.05);
    obs_properties_add_bool(grpPass2,"nr_pass2_auto_mask",labels.pass2AutoMask);
    auto* gPass2=obs_properties_add_group(props,"nr_grp_pass2",labels.groupPass2,OBS_GROUP_NORMAL,grpPass2);
    obs_property_set_visible(gPass2,false);

    auto* grpFine=obs_properties_create();
    auto* pFine=obs_properties_add_bool(grpFine,"nr_fine_enabled",labels.fineEnabled);
    obs_property_set_long_description(pFine,labels.hintFineTune);
    obs_property_set_modified_callback(pFine,on_nr_preset_or_layout_changed);
    obs_properties_add_float_slider(grpFine,"nr_fine_max_brighten",labels.fineMaxBrighten,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_max_darken",labels.fineMaxDarken,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_hue",labels.fineHue,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_max_chroma",labels.fineMaxChroma,0,2,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_shadows",labels.fineShadows,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_midtones",labels.fineMidtones,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_highlights",labels.fineHighlights,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_tone",labels.fineTone,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_texture",labels.fineTexture,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_clarity",labels.fineClarity,0,4,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_radius",labels.fineRadius,1,4,.1);
    obs_properties_add_float_slider(grpFine,"nr_fine_dark_halo",labels.fineDarkHalo,0,1,.05);
    obs_properties_add_float_slider(grpFine,"nr_fine_bright_halo",labels.fineBrightHalo,0,1,.05);
    auto* gFine=obs_properties_add_group(props,"nr_grp_finetune",labels.groupFineTune,OBS_GROUP_NORMAL,grpFine);
    obs_property_set_visible(gFine,false);

    auto* grpStab=obs_properties_create();
    auto* pTier=obs_properties_add_list(grpStab,"nr_temporal_tier",labels.temporalTier,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(pTier,labels.temporalTierStatic,static_cast<long long>(NrTemporalTier::Static));
    obs_property_list_add_int(pTier,labels.temporalTierFlow,static_cast<long long>(NrTemporalTier::Flow));
    obs_property_list_add_int(pTier,labels.temporalTierFlowPlus,static_cast<long long>(NrTemporalTier::FlowPlus));
    obs_property_list_add_int(pTier,labels.temporalTierLowFreq,static_cast<long long>(NrTemporalTier::LowFrequency));
    obs_property_set_long_description(pTier,labels.hintTemporalTier);
    auto* pTemp=obs_properties_add_float_slider(grpStab,"nr_temporal_stability",labels.temporalStability,0,1,.05);
    obs_property_set_long_description(pTemp,labels.hintTemporal);
    auto* pHold=obs_properties_add_bool(grpStab,"nr_hold_enabled",labels.holdEnabled);
    obs_property_set_long_description(pHold,labels.hintHold);
    obs_property_set_modified_callback(pHold,on_nr_preset_or_layout_changed);
    obs_properties_add_float_slider(grpStab,"nr_hold_strength",labels.holdStrength,.1,1,.05);
    obs_properties_add_float_slider(grpStab,"nr_hold_tolerance",labels.holdTolerance,.005,.10,.005);
    auto* pMot=obs_properties_add_list(grpStab,"nr_motion_mode",labels.motionMode,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(pMot,labels.motionRefined,0);
    obs_property_list_add_int(pMot,labels.motionBilinear,1);
    obs_property_list_add_int(pMot,labels.motionZero,2);
    obs_property_set_long_description(pMot,labels.hintMotion);
    auto* gStab=obs_properties_add_group(props,"nr_grp_stabilize",labels.groupStabilize,OBS_GROUP_NORMAL,grpStab);
    obs_property_set_visible(gStab,false);

    auto* grpStatus=obs_properties_create();
    auto* fpsList=obs_properties_add_list(grpStatus,"nr_fps_overlay",labels.fpsOverlay,OBS_COMBO_TYPE_LIST,OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(fpsList,labels.fpsOverlayOff,0);
    obs_property_list_add_int(fpsList,labels.fpsOverlayTopLeft,1);
    obs_property_list_add_int(fpsList,labels.fpsOverlayTopRight,2);
    obs_property_set_visible(fpsList,false);
    obs_properties_add_text(grpStatus,"nr_status",labels.statusText?labels.statusText:snapshot.state.c_str(),OBS_TEXT_INFO);
    obs_properties_add_text(grpStatus,"nr_reason",labels.reasonText?labels.reasonText:snapshot.reason.c_str(),OBS_TEXT_INFO);
    obs_property_set_enabled(obs_properties_get(grpStatus,"nr_status"),false);
    obs_property_set_enabled(obs_properties_get(grpStatus,"nr_reason"),false);
    if(labels.deadlineText) {
        auto* deadline=obs_properties_add_text(grpStatus,"nr_deadline",labels.deadlineText,OBS_TEXT_INFO);
        obs_property_set_enabled(deadline,false);
    }
    if(labels.passStatus.requested>1 || labels.passStatus.effective<labels.passStatus.requested) {
        auto* passes=obs_properties_add_text(grpStatus,"nr_passes_status",labels.passesText?labels.passesText:labels.passes,OBS_TEXT_INFO);
        obs_property_set_enabled(passes,false);
    }
    obs_properties_add_group(props,"nr_grp_status",labels.groupStatus,OBS_GROUP_NORMAL,grpStatus);
    for(const auto* key:{"nr_strength","nr_work_scale","nr_perf_model","nr_dedup_reuse","nr_reuse_mode",
            "nr_preset","nr_style","nr_intensity","nr_local_structure","nr_local_tone","nr_skin_structure",
            "nr_auto_mask","nr_pass2_preset","nr_pass2_style","nr_pass2_intensity","nr_pass2_local_structure",
            "nr_pass2_local_tone","nr_pass2_skin_structure","nr_pass2_auto_mask","nr_temporal_tier",
            "nr_temporal_stability","nr_motion_mode"})
        obs_property_set_modified_callback(obs_properties_get(props,key),on_nr_preset_or_layout_changed);
    return props;
}
}
