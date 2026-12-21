# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — pre/post-FG guards and HDR SR shaders (Wave 2: Todos 6-7, 9).
#
# Todo 6 adds HudLock + SubtitleHold with their DXIL headers (-Fh);
# Todo 7 adds FgAntiFlicker + BorderGuard with their DXIL headers (-Fh);
# Todo 9 adds the NIS/Lanczos2/SmartSR/HdrVideoSrRestore/PresentBlit DXIL set.
# Todos append presenter sources to VEYRA_GUARDS_SOURCES and register shader
# targets here; VeyraPort.cmake fans the sources out to the K-1 targets.

set(VEYRA_GUARDS_SOURCES tools/fg-presenter/vfg_subtitle_hold.cpp)
set(VEYRA_GUARDS_SHADER_TARGETS vfg_guards_shaders)
set(guard_dir "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter")
set(guard_headers "")
target_sources(vfg_filter_output_tests PRIVATE tools/tests/vfg_hdr_receiver.cpp)
target_link_libraries(vfg_filter_output_tests PRIVATE fg_ipc)
foreach(pass HudLockUpdate HudLockMask HudLockInpaint HudLockDynamic HudLockFill HudLockCompose
             HudLockVfgLayout HudLockVfgCompose
             PushOverlay PushOverlayFill PushOverlayCompose)
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${pass}.h")
  add_custom_command(OUTPUT "${header}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${header}"
      -Vn "${pass}" "${guard_dir}/${pass}.hlsl"
    DEPENDS "${guard_dir}/${pass}.hlsl" "${guard_dir}/HudLockWeight.hlsli" "${guard_dir}/HudPanel.hlsli" VERBATIM)
  list(APPEND guard_headers "${header}")
endforeach()
set(overlay "${CMAKE_CURRENT_BINARY_DIR}/OverlayComposite.h")
add_custom_command(OUTPUT "${overlay}"
  COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -I "${CMAKE_CURRENT_SOURCE_DIR}/src/nis"
    -Fh "${overlay}" -Vn OverlayComposite "${guard_dir}/OverlayComposite.hlsl"
  DEPENDS "${guard_dir}/OverlayComposite.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/src/nis/HdrColor.hlsli" VERBATIM)
foreach(entry IN ITEMS ScRgbToPq PqToScRgb)
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${entry}.h")
  add_custom_command(OUTPUT "${header}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E "${entry}" -I "${CMAKE_CURRENT_SOURCE_DIR}/src/nis"
      -Fh "${header}" -Vn "${entry}" "${guard_dir}/ScRgbToPq.hlsl"
    DEPENDS "${guard_dir}/ScRgbToPq.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/src/nis/HdrColor.hlsli" VERBATIM)
  list(APPEND guard_headers "${header}")
endforeach()
add_custom_target(vfg_guards_shaders DEPENDS ${guard_headers} "${overlay}")

function(veyra_guard_dependencies)
  foreach(target IN LISTS VEYRA_PORT_TARGETS)
    if(TARGET ${target})
      add_dependencies(${target} ${VEYRA_GUARDS_SHADER_TARGETS})
      target_include_directories(${target} PRIVATE src src/fg "${CMAKE_CURRENT_BINARY_DIR}")
      get_target_property(sources ${target} SOURCES)
      if("${sources}" MATCHES "vfg_gpu\\.cpp")
        target_sources(${target} PRIVATE tools/fg-presenter/vfg_guard_chain.cpp tools/fg-presenter/vfg_overlay.cpp
          tools/fg-presenter/vfg_gpu_hdr.cpp)
      endif()
    endif()
  endforeach()
endfunction()

add_executable(vfg_subtitle_hold_gpu_tests tools/tests/vfg_subtitle_hold_gpu_tests.cpp
  tools/fg-presenter/vfg_hud_lock.cpp tools/fg-presenter/vfg_subtitle_hold.cpp)
target_compile_features(vfg_subtitle_hold_gpu_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_subtitle_hold_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_subtitle_hold_gpu_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_subtitle_hold_gpu_tests PRIVATE src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_subtitle_hold_gpu_tests PRIVATE fg_ipc d3d12 dxgi)
add_dependencies(vfg_subtitle_hold_gpu_tests vfg_guards_shaders vfg_presenter_shaders)
add_test(NAME vfg_subtitle_hold_gpu COMMAND vfg_subtitle_hold_gpu_tests)
set_tests_properties(vfg_subtitle_hold_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

# Todo 7: FgAntiFlicker (3 DXIL -Fh) + BorderGuard + FastFlow (6 DXIL -Fh).
list(APPEND VEYRA_GUARDS_SOURCES
  tools/fg-presenter/vfg_anti_flicker.cpp
  tools/fg-presenter/vfg_border_guard.cpp)

set(post_guard_headers "")
foreach(shader IN ITEMS
    FgAntiFlickerReduceReal
    FgAntiFlickerUsmReduce
    FgAntiFlickerConserve
    BorderGuardHistory
    BorderGuardEdgeVel
    BorderGuardSplat
    BorderGuardResolve
    BorderGuardFastLuma
    BorderGuardFastFlow)
  set(src "${guard_dir}/${shader}.hlsl")
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${shader}_shader.h")
  set(extra_deps "")
  if(shader STREQUAL "BorderGuardResolve")
    set(extra_deps "${CMAKE_CURRENT_SOURCE_DIR}/src/nis/HdrColor.hlsli")
  endif()
  add_custom_command(OUTPUT "${header}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${header}"
      -Vn "${shader}_shader" "${src}"
    DEPENDS "${src}" ${extra_deps} VERBATIM)
  list(APPEND post_guard_headers "${header}")
endforeach()
add_custom_target(vfg_post_guard_shaders DEPENDS ${post_guard_headers})
list(APPEND VEYRA_GUARDS_SHADER_TARGETS vfg_post_guard_shaders)

add_executable(vfg_anti_flicker_gpu_tests
  tools/tests/vfg_anti_flicker_gpu_tests.cpp
  tools/fg-presenter/vfg_anti_flicker.cpp)
target_compile_features(vfg_anti_flicker_gpu_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_anti_flicker_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_anti_flicker_gpu_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_anti_flicker_gpu_tests PRIVATE
  src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_anti_flicker_gpu_tests PRIVATE d3d12 dxgi)
add_dependencies(vfg_anti_flicker_gpu_tests vfg_post_guard_shaders)
add_test(NAME vfg_anti_flicker_gpu COMMAND vfg_anti_flicker_gpu_tests)
set_tests_properties(vfg_anti_flicker_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_border_guard_gpu_tests
  tools/tests/vfg_border_guard_gpu_tests.cpp
  tools/fg-presenter/vfg_border_guard.cpp)
target_compile_features(vfg_border_guard_gpu_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_border_guard_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_border_guard_gpu_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_border_guard_gpu_tests PRIVATE
  src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_border_guard_gpu_tests PRIVATE d3d12 dxgi)
add_dependencies(vfg_border_guard_gpu_tests vfg_post_guard_shaders)
add_test(NAME vfg_border_guard_gpu COMMAND vfg_border_guard_gpu_tests)
set_tests_properties(vfg_border_guard_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

# Todo 9: PresentBlit DXIL headers (vs_6_0 / ps_6_0).
set(t9_bins "${CMAKE_CURRENT_BINARY_DIR}")
set(t9_inc "${CMAKE_CURRENT_SOURCE_DIR}/src/nis")
set(t9_blit "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/PresentBlit.hlsl")
foreach(stage IN ITEMS vs ps)
  string(TOUPPER "${stage}" suffix)
  set(name PresentBlit${suffix})
  add_custom_command(OUTPUT "${t9_bins}/${name}.h"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T ${stage}_6_0 -E ${stage}Main -I "${t9_inc}"
      -Fh "${t9_bins}/${name}.h" -Vn ${name} "${t9_blit}"
    DEPENDS "${t9_blit}" "${t9_inc}/HdrColor.hlsli" "${t9_inc}/PresentationRotation.hlsli"
      "${t9_inc}/Lanczos2AA.hlsli" "${t9_inc}/PresentationColor.hlsli"
      "${t9_inc}/PresentationAdaptiveWidth.hlsli" VERBATIM)
endforeach()
add_custom_target(veyra_present_blit DEPENDS "${t9_bins}/PresentBlitVS.h" "${t9_bins}/PresentBlitPS.h")
list(APPEND VEYRA_GUARDS_SHADER_TARGETS veyra_present_blit)
foreach(t IN ITEMS obs-nr-fg-presenter obs-nr-fg-presenter-xefg-mock)
  if(TARGET ${t})
    add_dependencies(${t} veyra_present_blit)
    target_include_directories(${t} PRIVATE "${t9_bins}")
  endif()
endforeach()

if(TARGET rife_trt)
  add_executable(vfg_guard_chain_smoke tools/tests/vfg_guard_chain_smoke.cpp
    tools/fg-presenter/vfg_gpu.cpp tools/fg-presenter/vfg_hud_lock.cpp tools/fg-presenter/vfg_shot_change.cpp)
  target_compile_features(vfg_guard_chain_smoke PRIVATE cxx_std_20)
  target_compile_options(vfg_guard_chain_smoke PRIVATE /W4 /WX /permissive-)
  target_link_libraries(vfg_guard_chain_smoke PRIVATE rife_trt fg_ipc d3d12 dxgi user32 winmm bcrypt)
  add_dependencies(vfg_guard_chain_smoke vfg_presenter_shaders)
  add_test(NAME vfg_guard_chain COMMAND vfg_guard_chain_smoke
    "$<TARGET_FILE_DIR:vfg_guard_chain_smoke>/rife" "${OBS_NR_TRT_BIN}")
  set_tests_properties(vfg_guard_chain PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS gpu)
endif()
add_executable(vfg_hdr_10bit_tests tools/tests/vfg_hdr_10bit_tests.cpp tools/tests/vfg_hdr_bypass.cpp
  tools/fg-presenter/vfg_gpu.cpp tools/fg-presenter/vfg_hud_lock.cpp tools/fg-presenter/vfg_shot_change.cpp)
target_compile_features(vfg_hdr_10bit_tests PRIVATE cxx_std_20)
target_compile_options(vfg_hdr_10bit_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_hdr_10bit_tests PRIVATE tools/fg-presenter)
target_link_libraries(vfg_hdr_10bit_tests PRIVATE fg_control d3d12 dxgi user32 winmm)
add_dependencies(vfg_hdr_10bit_tests vfg_presenter_shaders obs-nr-fg-presenter)
add_test(NAME vfg_hdr_10bit COMMAND vfg_hdr_10bit_tests
  "$<TARGET_FILE:obs-nr-fg-presenter>" "${CMAKE_CURRENT_BINARY_DIR}/vfg_hdr_10bit")
set_tests_properties(vfg_hdr_10bit PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)
cmake_language(DEFER CALL veyra_guard_dependencies)
