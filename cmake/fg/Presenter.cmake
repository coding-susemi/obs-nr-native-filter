# SPDX-License-Identifier: GPL-3.0-only
add_library(fg_control STATIC src/fg/fg_controller.cpp src/fg/fg_dlssg_admission.cpp)
target_link_libraries(fg_control PUBLIC fg_ipc PRIVATE bcrypt wintrust crypt32)
target_compile_options(fg_control PRIVATE /W4 /WX /permissive-)
target_sources(obs-nr-filter PRIVATE src/fg/fg_tap.cpp)
target_link_libraries(obs-nr-filter PRIVATE fg_control)
option(OBS_NR_VFG_QA_ACTION "Enable the isolated OBS VFG QA settings action" OFF)
if(OBS_NR_VFG_QA_ACTION)
  target_compile_definitions(obs-nr-filter PRIVATE OBS_NR_VFG_QA_ACTION=1)
endif()

set(VFG_PRESENTER_SOURCES
  tools/fg-presenter/vfg_presenter.cpp
  tools/fg-presenter/vfg_gpu.cpp
  tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp
  tools/fg-presenter/native_vfg.cpp
  tools/fg-presenter/native_vfg_runtime.cpp
  tools/fg-presenter/xefg_runtime.cpp
  tools/fg-presenter/xefg_presenter.cpp
  tools/fg-presenter/xefg_ext_scan.cpp
  tools/fg-presenter/xefg_ext_write.cpp
  tools/fg-presenter/xefg_ext_unlock.cpp
  tools/fg-presenter/xefg_ext_pace.cpp)
# One definition for the shipping presenter and the test-fixture presenter. The
# fixture additionally compiles the NR_FG_TEST_MOCK_XESS admission branch, which
# only accepts pinned hashes supplied by the test and never exists in shipping.
function(nr_fg_presenter name)
  add_executable(${name} ${VFG_PRESENTER_SOURCES})
  target_sources(${name} PRIVATE "${VFG_CONTENT_HEADER}"
    ${VFG_FLIP_SCALE_HEADERS})
  add_dependencies(${name} vfg_presenter_shaders nr_guides_shaders)
  target_include_directories(${name} PRIVATE deps/ngx deps/xess-3.0.2/inc)
  target_link_libraries(${name} PRIVATE nr_guides fg_ipc d3d12 dxgi user32 winmm bcrypt wintrust crypt32)
  target_compile_features(${name} PRIVATE cxx_std_20)
  target_compile_definitions(${name} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(${name} PRIVATE /W4 /WX /permissive-)
  if(OBS_NR_VFG_QA_ACTION)
    target_compile_definitions(${name} PRIVATE OBS_NR_VFG_QA_ACTION=1)
  endif()
  target_include_directories(${name} PRIVATE src src/fg "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()
set(VFG_SHOT_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/vfg_shot_change.hlsl")
set(VFG_SHOT_HEADER "${CMAKE_CURRENT_BINARY_DIR}/vfg_shot_change_shader.h")
foreach(PASS update compose)
  set(HUD_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/vfg_hud_lock_${PASS}.hlsl")
  set(HUD_HEADER "${CMAKE_CURRENT_BINARY_DIR}/vfg_hud_lock_${PASS}_shader.h")
  add_custom_command(OUTPUT "${HUD_HEADER}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${HUD_HEADER}"
      -Vn "vfg_hud_lock_${PASS}_shader" "${HUD_SHADER}"
    DEPENDS "${HUD_SHADER}" VERBATIM)
endforeach()
add_custom_command(OUTPUT "${VFG_SHOT_HEADER}"
  COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${VFG_SHOT_HEADER}"
    -Vn vfg_shot_change_shader "${VFG_SHOT_SHADER}"
  DEPENDS "${VFG_SHOT_SHADER}" VERBATIM)
set(VFG_CONTENT_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/vfg_content_compare.hlsl")
set(VFG_CONTENT_HEADER "${CMAKE_CURRENT_BINARY_DIR}/vfg_content_compare_shader.h")
set(ANR_BGRA_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/anr_rgba_to_bgra.hlsl")
foreach(STAGE vs ps)
  set(BGRA_HEADER "${CMAKE_CURRENT_BINARY_DIR}/anr_bgra_${STAGE}.h")
  add_custom_command(OUTPUT "${BGRA_HEADER}"
    COMMAND "${NR_FXC}" /nologo /WX /Ges /T "${STAGE}_5_0" /E "${STAGE}_main" /Fh "${BGRA_HEADER}"
      /Vn "anr_bgra_${STAGE}" "${ANR_BGRA_SHADER}"
    DEPENDS "${ANR_BGRA_SHADER}" VERBATIM)
  list(APPEND ANR_BGRA_HEADERS "${BGRA_HEADER}")
endforeach()
set(VFG_FLIP_SCALE_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/vfg_flip_scale.hlsl")
foreach(STAGE vs ps)
  set(FLIP_HEADER "${CMAKE_CURRENT_BINARY_DIR}/vfg_flip_scale_${STAGE}.h")
  add_custom_command(OUTPUT "${FLIP_HEADER}"
    COMMAND "${NR_FXC}" /nologo /WX /Ges /T "${STAGE}_5_0" /E "${STAGE}_main" /Fh "${FLIP_HEADER}"
      /Vn "vfg_flip_scale_${STAGE}" "${VFG_FLIP_SCALE_SHADER}"
    DEPENDS "${VFG_FLIP_SCALE_SHADER}" VERBATIM)
  list(APPEND VFG_FLIP_SCALE_HEADERS "${FLIP_HEADER}")
endforeach()
add_custom_command(OUTPUT "${VFG_CONTENT_HEADER}"
  COMMAND "${NR_FXC}" /nologo /WX /Ges /T cs_5_0 /E main /Fh "${VFG_CONTENT_HEADER}"
    /Vn vfg_content_shader "${VFG_CONTENT_SHADER}"
  DEPENDS "${VFG_CONTENT_SHADER}" VERBATIM)
set(SHARED_FLOW_SCALE_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/shared_flow_scale.hlsl")
set(SHARED_FLOW_SCALE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/shared_flow_scale_shader.h")
add_custom_command(OUTPUT "${SHARED_FLOW_SCALE_HEADER}"
  COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${SHARED_FLOW_SCALE_HEADER}"
    -Vn shared_flow_scale_shader "${SHARED_FLOW_SCALE_SHADER}"
  DEPENDS "${SHARED_FLOW_SCALE_SHADER}" VERBATIM)
add_custom_target(vfg_presenter_shaders DEPENDS
  ${ANR_BGRA_HEADERS}
  ${VFG_FLIP_SCALE_HEADERS}
  "${VFG_CONTENT_HEADER}" "${VFG_SHOT_HEADER}"
  "${SHARED_FLOW_SCALE_HEADER}"
  "${CMAKE_CURRENT_BINARY_DIR}/vfg_hud_lock_update_shader.h"
  "${CMAKE_CURRENT_BINARY_DIR}/vfg_hud_lock_compose_shader.h")
nr_fg_presenter(obs-nr-fg-presenter)
nr_fg_presenter(obs-nr-fg-presenter-xefg-mock)
target_compile_definitions(obs-nr-fg-presenter-xefg-mock PRIVATE NR_FG_TEST_MOCK_XESS=1)
add_dependencies(obs-nr-filter obs-nr-fg-presenter)

# XeSS 3.0.2 ABI fixtures. The two modules are deliberately unsigned: the
# runtime test proves they are refused by default and admitted only through the
# test-only pinned-hash branch.
add_library(xefg_mock_xell MODULE tools/tests/xefg_mock_dll.cpp)
set_target_properties(xefg_mock_xell PROPERTIES PREFIX "" OUTPUT_NAME "libxell")
target_compile_features(xefg_mock_xell PRIVATE cxx_std_20)
target_compile_definitions(xefg_mock_xell PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
  XEFG_MOCK_LIBRARY_XELL=1 XELL_EXPORT_API=1)
target_compile_options(xefg_mock_xell PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_mock_xell PRIVATE deps/xess-3.0.2/inc)
target_link_libraries(xefg_mock_xell PRIVATE d3d12 dxgi)
add_library(xefg_mock_fg MODULE tools/tests/xefg_mock_dll.cpp)
set_target_properties(xefg_mock_fg PROPERTIES PREFIX "" OUTPUT_NAME "libxess_fg")
target_compile_features(xefg_mock_fg PRIVATE cxx_std_20)
target_compile_definitions(xefg_mock_fg PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
  XEFG_MOCK_LIBRARY_FG=1 XEFG_SWAPCHAIN_EXPORT_API=1)
target_compile_options(xefg_mock_fg PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_mock_fg PRIVATE deps/xess-3.0.2/inc)
target_link_libraries(xefg_mock_fg PRIVATE d3d12 dxgi)

# Unlock fixture: the same XeFG ABI, but its .text carries the five fg78 patch
# sites at their reference RVAs, three 16-byte thunk slots and the fg78 build
# identity in its own NT headers. GetProperties derives the reported ceiling
# from the installed immediate, so the unlock test can prove the coupling. The
# refusal fixture above is a separate target and keeps its stock bytes.
add_library(xefg_mock_fg_ext MODULE tools/tests/xefg_mock_dll.cpp)
set_target_properties(xefg_mock_fg_ext PROPERTIES PREFIX "" OUTPUT_NAME "libxess_fg_ext")
target_compile_features(xefg_mock_fg_ext PRIVATE cxx_std_20)
target_compile_definitions(xefg_mock_fg_ext PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
  XEFG_MOCK_LIBRARY_FG=1 XEFG_MOCK_LIBRARY_FG_EXT=1 XEFG_SWAPCHAIN_EXPORT_API=1)
target_compile_options(xefg_mock_fg_ext PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_mock_fg_ext PRIVATE tools/fg-presenter deps/xess-3.0.2/inc)
target_link_libraries(xefg_mock_fg_ext PRIVATE d3d12 dxgi)

add_executable(xefg_presenter_tests tools/tests/xefg_presenter_tests.cpp
  tools/fg-presenter/xefg_runtime.cpp tools/fg-presenter/xefg_presenter.cpp
  tools/fg-presenter/vfg_gpu.cpp tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp
  tools/fg-presenter/xefg_ext_scan.cpp tools/fg-presenter/xefg_ext_write.cpp
  tools/fg-presenter/xefg_ext_unlock.cpp tools/fg-presenter/xefg_ext_pace.cpp)
target_compile_features(xefg_presenter_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_presenter_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
  NR_FG_TEST_MOCK_XESS=1)
target_compile_options(xefg_presenter_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_presenter_tests PRIVATE src src/fg tools/fg-presenter
  deps/xess-3.0.2/inc deps/ngx "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(xefg_presenter_tests PRIVATE fg_control fg_ipc nr_guides d3d11 d3d12 dxgi
  user32 winmm bcrypt wintrust crypt32)
add_dependencies(xefg_presenter_tests vfg_presenter_shaders nr_guides_shaders xefg_mock_fg xefg_mock_xell
  xefg_mock_fg_ext obs-nr-fg-presenter-xefg-mock)
add_custom_command(TARGET xefg_presenter_tests POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xefg_mock_fg>"
    "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg/libxess_fg.dll"
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:xefg_mock_xell>"
    "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg/libxell.dll"
  VERBATIM)
add_test(NAME xefg_presenter COMMAND xefg_presenter_tests
  "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg"
  "$<TARGET_FILE:obs-nr-fg-presenter-xefg-mock>")
set_tests_properties(xefg_presenter PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE LABELS gpu)
add_test(NAME xefg_menu_hold COMMAND xefg_presenter_tests
  "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg"
  "$<TARGET_FILE:obs-nr-fg-presenter-xefg-mock>" --menu-hold)
set_tests_properties(xefg_menu_hold PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)# Static-menu 4x passthrough: every held input reaches the provider as a
# repeat, and the fixture models the installed runtime's answer to a history
# reset (one frame, RESULT_WARNING_TOO_FEW_FRAMES). The count must stay at 4x.
add_test(NAME xefg_menu_passthrough COMMAND xefg_presenter_tests
  "$<TARGET_FILE_DIR:xefg_presenter_tests>/xess-fg"
  "$<TARGET_FILE:obs-nr-fg-presenter-xefg-mock>" --menu-passthrough)
set_tests_properties(xefg_menu_passthrough PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

# Read-only provider identity probe: maps libxess_fg.dll as data, validates the
# DOS/NT headers and reports the family stamp/size, the bytes at the five
# reference RVAs and the signature scan result. It never loads the image, never
# resolves an export and never writes to the image or to disk.
add_executable(xefg_ext_identity_probe tools/tests/xefg_ext_identity_probe.cpp
  tools/fg-presenter/xefg_ext_scan.cpp)
target_compile_features(xefg_ext_identity_probe PRIVATE cxx_std_20)
target_compile_definitions(xefg_ext_identity_probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_ext_identity_probe PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_ext_identity_probe PRIVATE tools/fg-presenter)
add_dependencies(xefg_ext_identity_probe xefg_mock_fg)
add_test(NAME xefg_ext_identity_probe COMMAND xefg_ext_identity_probe "$<TARGET_FILE_DIR:xefg_mock_fg>")
set_tests_properties(xefg_ext_identity_probe PROPERTIES TIMEOUT 30)

# PE-bounded XeFG signature scanner: raw-memory and mapped-module views, the five
# U1..U5 patterns in one traversal over executable sections only, and the hint
# RVA fallback. Every fixture is a synthetic image, so the provider is never
# mapped or patched by this test.
add_executable(xefg_ext_scan_tests tools/tests/xefg_ext_scan_tests.cpp
  tools/fg-presenter/xefg_ext_scan.cpp)
target_compile_features(xefg_ext_scan_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_ext_scan_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_ext_scan_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_ext_scan_tests PRIVATE tools/fg-presenter)
add_test(NAME xefg_ext_scan_tests COMMAND xefg_ext_scan_tests)
set_tests_properties(xefg_ext_scan_tests PROPERTIES TIMEOUT 30)

# Verified byte writer + all-or-nothing install transaction: protection swap,
# copy, FlushInstructionCache, read-back, expected-byte precondition and
# newest-first rollback. Every fixture is a caller-owned VirtualAlloc page, so
# no provider image is ever mapped or patched by this test.
add_executable(xefg_ext_write_tests tools/tests/xefg_ext_write_tests.cpp
  tools/fg-presenter/xefg_ext_write.cpp)
target_compile_features(xefg_ext_write_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_ext_write_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_ext_write_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_ext_write_tests PRIVATE tools/fg-presenter)
add_test(NAME xefg_ext_write_tests COMMAND xefg_ext_write_tests)
set_tests_properties(xefg_ext_write_tests PROPERTIES TIMEOUT 30)

add_executable(xefg_ext_pace_tests tools/tests/xefg_ext_pace_tests.cpp
  tools/fg-presenter/xefg_ext_pace.cpp tools/fg-presenter/xefg_ext_scan.cpp
  tools/fg-presenter/xefg_ext_write.cpp)
target_compile_features(xefg_ext_pace_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_ext_pace_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_ext_pace_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_ext_pace_tests PRIVATE tools/fg-presenter)
target_link_libraries(xefg_ext_pace_tests PRIVATE bcrypt)
add_test(NAME xefg_ext_pace_tests COMMAND xefg_ext_pace_tests)
set_tests_properties(xefg_ext_pace_tests PROPERTIES TIMEOUT 10)

# Version-gated unlock: the family table (fg78 installed, fg95 refused), the
# RVA-then-signature site resolution, one transaction for all five patches and
# the post-init capability confirm. Every case drives a fresh copy of the ext
# fixture image; a corrupted U4 and a duplicated U2 prove the refusals leave
# the mapped image byte-identical to its pre-install snapshot.
add_executable(xefg_ext_unlock_tests tools/tests/xefg_ext_unlock_tests.cpp
  tools/fg-presenter/xefg_ext_unlock.cpp tools/fg-presenter/xefg_ext_scan.cpp
  tools/fg-presenter/xefg_ext_write.cpp)
target_compile_features(xefg_ext_unlock_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_ext_unlock_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_ext_unlock_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_ext_unlock_tests PRIVATE tools/fg-presenter deps/xess-3.0.2/inc)
target_link_libraries(xefg_ext_unlock_tests PRIVATE bcrypt)
add_dependencies(xefg_ext_unlock_tests xefg_mock_fg_ext)
add_test(NAME xefg_ext_unlock_tests COMMAND xefg_ext_unlock_tests
  "$<TARGET_FILE:xefg_mock_fg_ext>")
set_tests_properties(xefg_ext_unlock_tests PROPERTIES TIMEOUT 120)

# Shared NVOF consumer policy: real D3D12 device records the imported pair, the
# scale/sanitize pass and the three ownership states.
add_executable(anr_shared_flow_tests tools/tests/anr_shared_flow_tests.cpp
  tools/fg-presenter/anr_guides.cpp tools/fg-presenter/shared_guides.cpp
  tools/fg-presenter/vfg_gpu.cpp tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp)
target_compile_features(anr_shared_flow_tests PRIVATE cxx_std_20)
target_compile_definitions(anr_shared_flow_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(anr_shared_flow_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(anr_shared_flow_tests PRIVATE src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(anr_shared_flow_tests PRIVATE fg_ipc nr_guides d3d12 dxgi user32 winmm)
add_dependencies(anr_shared_flow_tests vfg_presenter_shaders nr_guides_shaders)
add_test(NAME anr_shared_flow COMMAND anr_shared_flow_tests)
set_tests_properties(anr_shared_flow PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)

# Moving-bar MV sign/scale oracle: the +8 px/frame clip through the real SR
# counter contract and the real Shared NVOF scale/sanitize pass for both the
# native 1440p and 1080p->1440p arms, plus the interpolated midpoint verdict.
add_executable(mv_sign_oracle_tests tools/tests/mv_sign_oracle_tests.cpp
  tools/fg-presenter/anr_guides.cpp tools/fg-presenter/shared_guides.cpp
  tools/fg-presenter/vfg_gpu.cpp tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp)
target_compile_features(mv_sign_oracle_tests PRIVATE cxx_std_20)
target_compile_definitions(mv_sign_oracle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(mv_sign_oracle_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(mv_sign_oracle_tests PRIVATE src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mv_sign_oracle_tests PRIVATE fg_ipc nr_guides d3d12 dxgi user32 winmm)
add_dependencies(mv_sign_oracle_tests vfg_presenter_shaders nr_guides_shaders)
add_test(NAME mv_sign_oracle COMMAND mv_sign_oracle_tests)
set_tests_properties(mv_sign_oracle PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_shot_change_gpu_tests
  tools/tests/vfg_shot_change_gpu_tests.cpp
  tools/fg-presenter/vfg_gpu.cpp
  tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp
)
target_compile_features(vfg_shot_change_gpu_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_shot_change_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_shot_change_gpu_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_shot_change_gpu_tests PRIVATE src src/fg "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_shot_change_gpu_tests PRIVATE fg_ipc d3d12 dxgi user32 winmm)
add_dependencies(vfg_shot_change_gpu_tests vfg_presenter_shaders)
add_test(NAME vfg_shot_change_gpu COMMAND vfg_shot_change_gpu_tests)
set_tests_properties(vfg_shot_change_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_hud_lock_gpu_tests
  tools/tests/vfg_hud_lock_gpu_tests.cpp
  tools/fg-presenter/vfg_gpu.cpp
  tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp
)
target_compile_features(vfg_hud_lock_gpu_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_hud_lock_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_hud_lock_gpu_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_hud_lock_gpu_tests PRIVATE src src/fg tools/fg-presenter "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_hud_lock_gpu_tests PRIVATE fg_ipc d3d12 dxgi user32 winmm)
add_dependencies(vfg_hud_lock_gpu_tests vfg_presenter_shaders)
add_test(NAME vfg_hud_lock_gpu COMMAND vfg_hud_lock_gpu_tests)
set_tests_properties(vfg_hud_lock_gpu PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

# Veyra-parity band-tolerant content comparison: mode 1 visits every pixel of a
# 64x16 tile and counts RGB components further than the band, instead of stopping
# at the first difference.
set(VFG_CONTENT_BAND_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/vfg_content_compare_band.hlsl")
set(VFG_CONTENT_BAND_HEADER "${CMAKE_CURRENT_BINARY_DIR}/vfg_content_compare_band_shader.h")
add_custom_command(OUTPUT "${VFG_CONTENT_BAND_HEADER}"
  COMMAND "${NR_FXC}" /nologo /WX /Ges /T cs_5_0 /E main /Fh "${VFG_CONTENT_BAND_HEADER}"
    /Vn vfg_content_compare_band_shader "${VFG_CONTENT_BAND_SHADER}"
  DEPENDS "${VFG_CONTENT_BAND_SHADER}" VERBATIM)
add_custom_target(vfg_content_band_shader DEPENDS "${VFG_CONTENT_BAND_HEADER}")
add_executable(vfg_content_dedup_tests tools/tests/vfg_content_dedup_tests.cpp)
target_compile_features(vfg_content_dedup_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_content_dedup_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_content_dedup_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_content_dedup_tests PRIVATE tools/fg-presenter src "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_content_dedup_tests PRIVATE d3d12 dxgi)
add_dependencies(vfg_content_dedup_tests vfg_content_band_shader)
add_test(NAME vfg_content_dedup COMMAND vfg_content_dedup_tests)
set_tests_properties(vfg_content_dedup PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_native_smoke_tests tools/tests/vfg_native_smoke_tests.cpp)
target_compile_features(vfg_native_smoke_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_native_smoke_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(OBS_NR_VFG_QA_ACTION)
  target_compile_definitions(vfg_native_smoke_tests PRIVATE OBS_NR_VFG_QA_ACTION=1)
endif()
target_compile_options(vfg_native_smoke_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_native_smoke_tests PRIVATE src/fg)
target_link_libraries(vfg_native_smoke_tests PRIVATE fg_control d3d11 dxgi user32)
add_dependencies(vfg_native_smoke_tests obs-nr-fg-presenter)

add_executable(vfg_ab_smoke_runner tools/tests/vfg_ab_smoke_runner.cpp)
target_compile_features(vfg_ab_smoke_runner PRIVATE cxx_std_20)
target_compile_definitions(vfg_ab_smoke_runner PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_ab_smoke_runner PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_ab_smoke_runner PRIVATE src/fg)
target_link_libraries(vfg_ab_smoke_runner PRIVATE fg_control d3d11 dxgi user32)
add_dependencies(vfg_ab_smoke_runner obs-nr-fg-presenter)
add_test(NAME vfg_ab_session_abi_contract COMMAND vfg_ab_smoke_runner unused
  "${CMAKE_CURRENT_BINARY_DIR}/vfg_ab_session_abi" --session-abi-selftest)
set_tests_properties(vfg_ab_session_abi_contract PROPERTIES TIMEOUT 20)

add_executable(vfg_presenter_tests tools/tests/vfg_presenter_tests.cpp)
target_compile_features(vfg_presenter_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_presenter_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_presenter_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_presenter_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/fg")
add_test(NAME vfg_presenter COMMAND vfg_presenter_tests)

add_executable(vfg_monitor_text_tests tools/tests/vfg_monitor_text_tests.cpp)
target_compile_features(vfg_monitor_text_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_monitor_text_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_monitor_text_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_monitor_text_tests PRIVATE src/fg)
add_test(NAME vfg_monitor_text COMMAND vfg_monitor_text_tests "${CMAKE_CURRENT_SOURCE_DIR}/data/locale")

add_executable(vfg_session_controller_tests tools/tests/vfg_session_controller_tests.cpp)
target_compile_features(vfg_session_controller_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_session_controller_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_session_controller_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_session_controller_tests PRIVATE src/fg)
target_link_libraries(vfg_session_controller_tests PRIVATE fg_control user32)
add_dependencies(vfg_session_controller_tests vfg_native_smoke_tests)
add_test(NAME vfg_session_controller COMMAND vfg_session_controller_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_session_controller")
set_tests_properties(vfg_session_controller PROPERTIES TIMEOUT 20)
add_test(NAME vfg_session_controller_native COMMAND vfg_native_smoke_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_session_controller_native" --split-telemetry)
set_tests_properties(vfg_session_controller_native PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
add_test(NAME vfg_native_nr_auto_dedup COMMAND vfg_native_smoke_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_nr_auto_dedup" --nr-auto-dedup)
set_tests_properties(vfg_native_nr_auto_dedup PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
add_test(NAME vfg_native_nr_fixed_resync COMMAND vfg_native_smoke_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_nr_fixed_resync" --nr-fixed-resync)
add_test(NAME vfg_native_frame_summary COMMAND vfg_native_smoke_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_frame_summary" --frame-summary)
add_test(NAME vfg_native_30hz_4x COMMAND vfg_native_smoke_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_30hz_4x" --30fps-1440p-4x)
set_tests_properties(vfg_native_nr_fixed_resync vfg_native_frame_summary vfg_native_30hz_4x
  PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)
add_test(NAME vfg_ab_smoke_fixed_cadence COMMAND vfg_ab_smoke_runner
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_ab_smoke_fixed_cadence" dedup-60to30-fixed)
add_test(NAME vfg_ab_smoke_bank_wait_timeout COMMAND vfg_ab_smoke_runner
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_ab_smoke_bank_wait_timeout" bank-wait-timeout)
add_test(NAME vfg_ab_smoke_fixed_drift COMMAND vfg_ab_smoke_runner
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_BINARY_DIR}/vfg_ab_smoke_fixed_drift" dedup-60to30-drift)
set_tests_properties(vfg_ab_smoke_fixed_cadence vfg_ab_smoke_bank_wait_timeout vfg_ab_smoke_fixed_drift PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_log_policy_tests tools/tests/vfg_log_policy_tests.cpp)
target_compile_features(vfg_log_policy_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_log_policy_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_log_policy_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_log_policy_tests PRIVATE src/fg tools/fg-presenter)
target_link_libraries(vfg_log_policy_tests PRIVATE fg_control user32)
add_test(NAME vfg_log_policy COMMAND vfg_log_policy_tests "${CMAKE_CURRENT_BINARY_DIR}/vfg_log_policy")
set_tests_properties(vfg_log_policy PROPERTIES TIMEOUT 20)

add_executable(vfg_pacing_repair_tests tools/tests/vfg_pacing_repair_tests.cpp)
target_compile_features(vfg_pacing_repair_tests PRIVATE cxx_std_20)
target_compile_options(vfg_pacing_repair_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_pacing_repair_tests PRIVATE tools/fg-presenter)
add_test(NAME vfg_pacing_repair COMMAND vfg_pacing_repair_tests)

add_executable(vfg_capture_visibility_tests tools/tests/vfg_capture_visibility_tests.cpp)
target_compile_features(vfg_capture_visibility_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_capture_visibility_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_capture_visibility_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_capture_visibility_tests PRIVATE src/fg)
target_link_libraries(vfg_capture_visibility_tests PRIVATE fg_control d3d11 dxgi user32)
add_dependencies(vfg_capture_visibility_tests obs-nr-fg-presenter)
add_test(NAME vfg_capture_visibility COMMAND vfg_capture_visibility_tests
  $<TARGET_FILE:obs-nr-fg-presenter> "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/vfg_capture_visibility")
set_tests_properties(vfg_capture_visibility PROPERTIES TIMEOUT 60)

add_executable(vfg_adaptive_fg_tests tools/tests/vfg_adaptive_fg_tests.cpp)
target_compile_features(vfg_adaptive_fg_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_adaptive_fg_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_adaptive_fg_tests PRIVATE /W4 /WX /permissive-)
add_test(NAME vfg_adaptive_fg COMMAND vfg_adaptive_fg_tests)
set_tests_properties(vfg_adaptive_fg PROPERTIES TIMEOUT 30)

add_executable(vfg_filter_output_tests tools/tests/vfg_filter_output_tests.cpp)
target_compile_features(vfg_filter_output_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_filter_output_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_filter_output_tests PRIVATE /W4 /WX /permissive-)
target_link_libraries(vfg_filter_output_tests PRIVATE OBS::libobs)
add_dependencies(vfg_filter_output_tests obs-nr-filter)
if(NOT OBS_NR_VFG_QA_ACTION)
  add_test(NAME vfg_filter_output COMMAND vfg_filter_output_tests
    $<TARGET_FILE:obs-nr-filter> "${CMAKE_CURRENT_SOURCE_DIR}/data" $<TARGET_FILE:obs-nr-fg-presenter>
    "$<TARGET_FILE_DIR:OBS::libobs>/libobs-d3d11.dll" "${CMAKE_CURRENT_BINARY_DIR}/vfg_filter_output")
  set_tests_properties(vfg_filter_output PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:OBS::libobs>")
  add_test(NAME vfg_filter_output_properties COMMAND vfg_filter_output_tests
    $<TARGET_FILE:obs-nr-filter> "${CMAKE_CURRENT_SOURCE_DIR}/data" $<TARGET_FILE:obs-nr-fg-presenter>
    "$<TARGET_FILE_DIR:OBS::libobs>/libobs-d3d11.dll" "${CMAKE_CURRENT_BINARY_DIR}/vfg_filter_output_properties"
    properties)
  set_tests_properties(vfg_filter_output_properties PROPERTIES TIMEOUT 20 RUN_SERIAL TRUE
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:OBS::libobs>")
endif()

# C8 evidence scorer: reads the saved PresentMon CSV (--qpc_time
# --track_frame_type), the saved labelled burst trace and the presenter count
# line, then decides each 2x..6x row against the fixed C8 thresholds. It never
# launches PresentMon and never relaxes a gate. The same translation unit builds
# the library used by the unit test and, with XEFG_C8_SCORE_CLI, the standalone
# scorer whose missing input exits non-zero.
add_executable(xefg_c8_score tools/fg-presenter/xefg_c8_score.cpp)
target_compile_features(xefg_c8_score PRIVATE cxx_std_20)
target_compile_definitions(xefg_c8_score PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN XEFG_C8_SCORE_CLI=1)
target_compile_options(xefg_c8_score PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_c8_score PRIVATE tools/fg-presenter)

add_executable(xefg_c8_score_tests tools/tests/xefg_c8_score_tests.cpp
  tools/fg-presenter/xefg_c8_score.cpp)
target_compile_features(xefg_c8_score_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_c8_score_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_c8_score_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_c8_score_tests PRIVATE tools/fg-presenter)
add_test(NAME xefg_c8_score_tests COMMAND xefg_c8_score_tests)
set_tests_properties(xefg_c8_score_tests PROPERTIES TIMEOUT 120)

include(cmake/fg/TrackA.cmake)
include(cmake/fg/TrackB.cmake)
include(cmake/fg/TrackC.cmake)
include(cmake/fg/TrackD.cmake)
include(cmake/fg/TrackD2.cmake)
