// SPDX-License-Identifier: GPL-3.0-only
void nr_hotfix_properties(const std::string& runtime)
{
    auto* data=obs_data_create();defaults(data);
    auto* props=controls({"ready","none"});
    auto* quick=obs_properties_get(props,"nr_quick_preset");
    auto* warp=obs_properties_get(props,"nr_reuse_mode");
    auto* dedup=obs_properties_get(props,"nr_dedup_reuse");
    obs_data_set_int(data,"nr_reuse_mode",static_cast<long long>(nr::NrReuseMode::Half));
    expect(obs_property_modified(warp,data) && !obs_property_enabled(dedup),"warp excludes exact reuse");
    for(int preset=1;preset<=4;++preset) {
        obs_data_set_int(data,"nr_quick_preset",preset);
        expect(obs_property_modified(quick,data),"quick preset callback");
        const auto values=decode(data,default_runtime,runtime);
        expect(values.reason.empty() && values.strength.value==0.85f &&
            values.temporal.tier==nr::NrTemporalTier::LowFrequency &&
            values.stabilize.motionMode==1 &&
            values.stabilize.temporalStrength==0.15f && values.stabilize.holdStrength==0.0f &&
            values.stabilize.holdTolerance==0.015f && obs_data_get_double(data,"nr_hold_strength")==0.25,
            "built-in preset composition and anti-flicker");
        expect(values.perfModel==(preset==1) && values.dedupReuse,
            "only the Veyra recommendation uses Model B; all presets reuse exact duplicates");
        expect(values.reuse==nr::NrReuseMode::Off && obs_property_enabled(dedup),"preset restores exact reuse");
        expect(values.tuning.intensity==(preset==3?0.85f:1.0f),"built-in preset vendor intensity");
        if(preset==2)expect(values.pass2Tuning && values.pass2Tuning->intensity==1.0f,"combo pass2 intensity");
    }
    obs_data_set_double(data,"nr_strength",0.27);
    obs_data_set_double(data,"nr_intensity",2.0);
    obs_data_set_double(data,"nr_temporal_stability",0.8);
    obs_data_set_bool(data,"nr_hold_enabled",true);
    obs_data_set_double(data,"nr_hold_strength",0.7);
    obs_data_set_bool(data,"nr_dedup_reuse",false);
    obs_data_set_int(data,"nr_quick_preset",0);
    expect(obs_property_modified(quick,data),"custom preset callback");
    defaults(data);
    const auto saved=decode(data,default_runtime,runtime);
    expect(saved.reason.empty() && saved.strength.value==0.27f && saved.tuning.intensity==2.0f &&
        saved.stabilize.temporalStrength==0.8f && saved.stabilize.holdStrength==0.7f && !saved.dedupReuse,
        "custom and explicit saved settings survive defaults");

    // Advanced fold toggle: defaults to false, folds detail groups/rows while
    // keeping persisted non-default settings intact, and unfolds on true.
    {
        auto* advData=obs_data_create();defaults(advData);
        expect(!obs_data_get_bool(advData,"nr_show_advanced"),"nr_show_advanced defaults to false");
        obs_data_set_int(advData,"nr_passes",2);
        obs_data_set_bool(advData,"nr_fine_enabled",true);
        obs_data_set_bool(advData,"nr_hold_enabled",true);
        obs_data_set_int(advData,"nr_reuse_mode",static_cast<long long>(nr::NrReuseMode::Half));
        obs_data_set_int(advData,"nr_fps_overlay",1);
        auto* advProps=controls({"ready","none"});
        auto* advToggle=obs_properties_get(advProps,"nr_show_advanced");
        expect(advToggle && obs_property_get_type(advToggle)==OBS_PROPERTY_BOOL &&
            obs_property_visible(advToggle),"nr_show_advanced checkbox exposed and visible");
        sync_visibility(advProps,advData);
        for(const auto* hidden:{"nr_grp_pass1","nr_grp_pass2","nr_grp_finetune","nr_grp_stabilize",
                "nr_reuse_mode","nr_fps_overlay"})
            expect(!obs_property_visible(obs_properties_get(advProps,hidden)),hidden);
        for(const auto* core:{"nr_enabled","nr_quick_preset","nr_perf_model","nr_show_advanced",
                "nr_status","nr_reason"})
            expect(obs_property_visible(obs_properties_get(advProps,core)),core);
        const auto decodedFolded=decode(advData,default_runtime,runtime);
        expect(decodedFolded.passes==2 && decodedFolded.fineTune.enabled &&
            decodedFolded.stabilize.holdStrength==0.25f &&
            decodedFolded.reuse==nr::NrReuseMode::Half &&
            obs_data_get_int(advData,"nr_fps_overlay")==1,
            "folding advanced UI preserves saved non-default NR settings");
        obs_data_set_bool(advData,"nr_show_advanced",true);
        expect(obs_property_modified(advToggle,advData),"toggle nr_show_advanced on");
        for(const auto* shown:{"nr_grp_pass1","nr_grp_pass2","nr_grp_finetune","nr_grp_stabilize",
                "nr_reuse_mode","nr_fps_overlay"})
            expect(obs_property_visible(obs_properties_get(advProps,shown)),shown);
        obs_properties_destroy(advProps);
        obs_data_release(advData);
    }

    // Changing a preset-governed control away from Combo (2) demotes nr_quick_preset to Custom (0).
    obs_data_set_int(data,"nr_quick_preset",2);
    expect(obs_property_modified(quick,data),"apply Combo preset");
    expect(obs_data_get_int(data,"nr_quick_preset")==2,"Combo preset active");
    obs_data_set_bool(data,"nr_pass2_custom",false);
    expect(obs_property_modified(obs_properties_get(props,"nr_pass2_custom"),data),"edit pass2_custom");
    expect(obs_data_get_int(data,"nr_quick_preset")==0,"editing detail demotes NR quick preset to Custom");

    obs_properties_destroy(props);obs_data_release(data);
}
