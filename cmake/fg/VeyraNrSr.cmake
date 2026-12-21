# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — NR fine-tune/temporal and SR/upscale (Wave 2: Todos 8-9).
#
# Todo 8 adds NrResidualComposite/Parity/NrTemporal/NrHold/NrReuse DXIL shaders
# and port code into nr_core/nr_stabilize/nr_model; Todo 9 adds the D3D11<->D3D12
# interop 1:1 Deblur, NIS, Lanczos2, SmartSR, and PresentBlit paths. Existing
# FXC cs_5_0 shaders stay untouched; new SM6.0 DXIL targets are declared here.
# Todos append sources to VEYRA_NRSR_SOURCES; VeyraPort.cmake fans them out.

set(VEYRA_NRSR_SOURCES "")
set(VEYRA_NRSR_SHADER_TARGETS "")

set(nr_shader_dir "${CMAKE_CURRENT_LIST_DIR}/../../src/shaders")
set(nr_includes "")
foreach(header NrHdrColor NrLanczos2AA NrLanczos2Reduce NrFineTune NrFineTuneLimits NrCorrection NrProtection)
  list(APPEND nr_includes "${nr_shader_dir}/${header}.hlsli")
endforeach()
set(nr_dxil "")
set(nr_headers "")
foreach(shader NrResidualComposite ParityEncode ParityDecode NrDownsampleEncode NrDownsampleEncode2x
    NrTemporal NrTemporalReduce NrHold NrReuseCompose NrReuseWarp)
  set(binary "${CMAKE_CURRENT_BINARY_DIR}/${shader}.dxil")
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${shader}.h")
  add_custom_command(OUTPUT "${binary}" "${header}"
    COMMAND "${NR_DXC}" -WX -Ges -Gis -HV 2021 -T cs_6_0 -E main
      -Fo "${binary}" -Fh "${header}" -Vn "nr_${shader}" "${nr_shader_dir}/${shader}.hlsl"
    DEPENDS "${nr_shader_dir}/${shader}.hlsl" "${nr_shader_dir}/NrDownsampleEncode.hlsl" ${nr_includes}
    VERBATIM)
  list(APPEND nr_dxil "${binary}")
  list(APPEND nr_headers "${header}")
endforeach()
add_custom_target(veyra_nr_shaders DEPENDS ${nr_dxil} ${nr_headers})
list(APPEND VEYRA_NRSR_SHADER_TARGETS veyra_nr_shaders)
install(FILES ${nr_dxil} DESTINATION bin/64bit)
function(veyra_nr_bind)
  foreach(owner nr_core nr_color nr_model obs-nr-filter model_subscription_tests)
    add_dependencies(${owner} veyra_nr_shaders)
    target_include_directories(${owner} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  endforeach()
  target_link_libraries(nr_color PUBLIC nr_core)
  add_custom_command(TARGET obs-nr-filter POST_BUILD COMMAND "${CMAKE_COMMAND}" -E
    copy_if_different ${nr_dxil} "$<TARGET_FILE_DIR:obs-nr-filter>" VERBATIM)
  # The model loads the exact reducer staged beside the plugin, not the
  # compiler output in the parent directory. Include staging in this test.
  add_dependencies(nr_model_pipeline_tests obs-nr-filter)
endfunction()
cmake_language(DEFER CALL veyra_nr_bind)

add_test(NAME nr_model_pipeline_1080p_temporal COMMAND nr_model_pipeline_tests --1080p-temporal)
set_tests_properties(nr_model_pipeline_1080p_temporal PROPERTIES TIMEOUT 120 RESOURCE_LOCK nr_gpu
  ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>")

add_executable(nr_finetune_hdr_gpu_tests tools/tests/nr_finetune_hdr_gpu_tests.cpp)
# The core fixture owns NOMINMAX; do not inherit nr_color's public definitions.
target_link_libraries(nr_finetune_hdr_gpu_tests PRIVATE nr_core "$<LINK_ONLY:nr_color>")
target_compile_options(nr_finetune_hdr_gpu_tests PRIVATE /W4 /WX /permissive-)
add_test(NAME nr_finetune_hdr_gpu COMMAND nr_finetune_hdr_gpu_tests
  "${NR_CODEC_DXIL}" "${CMAKE_CURRENT_BINARY_DIR}/NrTemporalReduce.dxil")
set_tests_properties(nr_finetune_hdr_gpu PROPERTIES RESOURCE_LOCK nr_gpu TIMEOUT 90)

# Todo 9: D3D11<->D3D12 interop Deblur, NIS, Lanczos2, SmartSR, PresentBlit.
# Own all paths locally; never rely on variables leaked by VeyraGuards.cmake.
if(NOT DEFINED NR_COLOR_ROOT)
  get_filename_component(NR_COLOR_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
endif()
set(t9_bins "${CMAKE_CURRENT_BINARY_DIR}")
set(t9_inc "${CMAKE_CURRENT_SOURCE_DIR}/src/nis")
set(t9_src "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders")

function(t9_compute name file profile)
  add_custom_command(OUTPUT "${t9_bins}/${name}.dxil"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T ${profile} -E main -I "${t9_inc}" ${ARGN}
      -Fo "${t9_bins}/${name}.dxil" "${file}"
    DEPENDS "${file}" "${t9_inc}/NIS_Config.h" "${t9_inc}/NIS_Scaler.h"
      "${t9_inc}/HdrColor.hlsli" "${t9_inc}/Lanczos2AA.hlsli"
      "${t9_inc}/Lanczos2Reduce.hlsli" "${t9_src}/SmartSrCoding.hlsli" VERBATIM)
  set(t9_outputs ${t9_outputs} "${t9_bins}/${name}.dxil" PARENT_SCOPE)
endfunction()

set(t9_outputs)
foreach(mode IN ITEMS Sdr Hdr)
  set(hdr 0)
  if(mode STREQUAL Hdr)
    set(hdr 1)
  endif()
  t9_compute(Nis${mode} "${t9_src}/Nis.hlsl" cs_6_0 -DNIS_HDR_MODE=${hdr})
  t9_compute(Nis${mode}Fp16 "${t9_src}/Nis.hlsl" cs_6_2 -DNIS_HDR_MODE=${hdr}
    -enable-16bit-types -DNIS_USE_HALF_PRECISION=1 -DNIS_HLSL_6_2=1)
endforeach()
foreach(name IN ITEMS ScaleBlit SmartSrProbeReduce SmartSrProbeResidual SmartSrReduce HdrVideoSrRestore)
  t9_compute(${name} "${t9_src}/${name}.hlsl" cs_6_0)
endforeach()
t9_compute(Lanczos2Reduce "${t9_inc}/Lanczos2Reduce.hlsl" cs_6_0)
add_custom_target(veyra_upscale_shaders DEPENDS ${t9_outputs})
list(APPEND VEYRA_NRSR_SHADER_TARGETS veyra_upscale_shaders)
install(FILES ${t9_outputs} DESTINATION bin/64bit)

add_dependencies(nr_color veyra_upscale_shaders)
add_library(vfg_post STATIC tools/fg-presenter/post_pass.cpp)
target_link_libraries(vfg_post PRIVATE nr_color fg_ipc)
target_compile_options(vfg_post PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_post PRIVATE "${t9_bins}" src)
add_dependencies(vfg_post veyra_present_blit veyra_upscale_shaders)
add_executable(vfg_post_gpu_tests tools/tests/vfg_post_gpu_tests.cpp)
target_link_libraries(vfg_post_gpu_tests PRIVATE vfg_post nr_color fg_ipc)
target_compile_options(vfg_post_gpu_tests PRIVATE /W4 /WX /permissive-)
add_test(NAME vfg_post_gpu COMMAND vfg_post_gpu_tests WORKING_DIRECTORY "${t9_bins}")
set_tests_properties(vfg_post_gpu PROPERTIES TIMEOUT 90 RESOURCE_LOCK nr_gpu)
add_dependencies(obs-nr-filter veyra_upscale_shaders)
add_custom_command(TARGET obs-nr-filter POST_BUILD COMMAND "${CMAKE_COMMAND}" -E
  copy_if_different ${t9_outputs} "$<TARGET_FILE_DIR:obs-nr-filter>" VERBATIM)
target_sources(nr_color PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/obs_upscale_vsr.cpp")
target_include_directories(nr_color PRIVATE "${t9_inc}")
target_link_libraries(nr_color PUBLIC nr_runtime nr_interop crypt32)

foreach(name IN ITEMS upscale_nis_lanczos_gpu smart_sr vsr_deblur_contract present_blit_gpu)
  add_executable(${name}_tests "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/${name}_tests.cpp")
  target_link_libraries(${name}_tests PRIVATE nr_color)
  target_compile_options(${name}_tests PRIVATE /W4 /WX /permissive-)
  target_include_directories(${name}_tests PRIVATE "${t9_bins}")
  add_dependencies(${name}_tests nr_color_shaders nr_interop_shaders veyra_upscale_shaders veyra_present_blit)
  add_test(NAME ${name} COMMAND ${name}_tests WORKING_DIRECTORY "${t9_bins}")
endforeach()

# Todo 13: OBS upscale HDR (scRGB/709_EXTENDED/SRGB_16F), shared ScalePlan,
# 1:1 Deblur VSR->CAS fallback, NIS/Lanczos2/SmartSR interop, and NR 4-tier GPU test.
add_executable(obs_upscale_hdr_deblur_tests
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/obs_upscale_hdr_deblur_tests.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/obs_upscale_filter.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/obs_upscale_dlss.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/obs_split_compare.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/nr_properties.cpp")
target_compile_features(obs_upscale_hdr_deblur_tests PRIVATE cxx_std_20)
target_compile_options(obs_upscale_hdr_deblur_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(obs_upscale_hdr_deblur_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/deps/nvofa" "${t9_bins}")
target_compile_definitions(obs_upscale_hdr_deblur_tests PRIVATE
  "NR_TEST_OBS_DIR=\"$<TARGET_FILE_DIR:OBS::libobs>\""
  "NR_TEST_SHADER_DIR=\"${t9_bins}\"")
target_link_libraries(obs_upscale_hdr_deblur_tests PRIVATE
  OBS::libobs nr_color nr_core nr_interop nr_runtime nr_guides d3d11 d3dcompiler dxgi crypt32 wintrust)
add_dependencies(obs_upscale_hdr_deblur_tests
  nr_color_shaders nr_interop_shaders veyra_upscale_shaders veyra_nr_shaders)
add_test(NAME obs_upscale_hdr_deblur COMMAND obs_upscale_hdr_deblur_tests WORKING_DIRECTORY "${t9_bins}")
set_tests_properties(obs_upscale_hdr_deblur PROPERTIES TIMEOUT 120 RESOURCE_LOCK nr_gpu
  ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>")
