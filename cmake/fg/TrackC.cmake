# SPDX-License-Identifier: GPL-3.0-only
# Track C: XeFG UI extract shader & anisotropic MV scale oracle target.
set(XEFG_HUD_EXTRACT_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/xefg_hud_extract.hlsl")
set(XEFG_HUD_EXTRACT_HEADER "${CMAKE_CURRENT_BINARY_DIR}/xefg_hud_extract_shader.h")
add_custom_command(OUTPUT "${XEFG_HUD_EXTRACT_HEADER}"
  COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${XEFG_HUD_EXTRACT_HEADER}"
    -Vn xefg_hud_extract_shader "${XEFG_HUD_EXTRACT_SHADER}"
  DEPENDS "${XEFG_HUD_EXTRACT_SHADER}" VERBATIM)
add_custom_target(xefg_hud_extract_shader DEPENDS "${XEFG_HUD_EXTRACT_HEADER}")

add_executable(xefg_mv_scale_oracle_tests
  tools/tests/xefg_mv_scale_oracle_tests.cpp
  tools/fg-presenter/xefg_presenter.cpp
  tools/fg-presenter/xefg_ext_scan.cpp
  tools/fg-presenter/xefg_ext_write.cpp
  tools/fg-presenter/xefg_ext_unlock.cpp
  tools/fg-presenter/xefg_ext_pace.cpp
  tools/fg-presenter/xefg_runtime.cpp
  tools/fg-presenter/vfg_gpu.cpp
  tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp)
add_dependencies(xefg_mv_scale_oracle_tests vfg_presenter_shaders xefg_hud_extract_shader)
target_compile_features(xefg_mv_scale_oracle_tests PRIVATE cxx_std_20)
target_compile_definitions(xefg_mv_scale_oracle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(xefg_mv_scale_oracle_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(xefg_mv_scale_oracle_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/deps/ngx"
  "${CMAKE_CURRENT_SOURCE_DIR}/deps/xess-3.0.2/inc"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/fg"
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
  "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(xefg_mv_scale_oracle_tests PRIVATE fg_ipc d3d12 dxgi user32 winmm bcrypt wintrust crypt32)
add_test(NAME xefg_mv_scale_oracle COMMAND xefg_mv_scale_oracle_tests)
set_tests_properties(xefg_mv_scale_oracle PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)
