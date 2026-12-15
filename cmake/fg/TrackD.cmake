# SPDX-License-Identifier: GPL-3.0-only
# Track D: Smooth Motion NVAPI DRS probe and rollback verification.

add_executable(drs_smooth_motion_tests
  tools/tests/drs_smooth_motion_tests.cpp
  tools/fg-presenter/drs_smooth_motion.cpp)
target_compile_features(drs_smooth_motion_tests PRIVATE cxx_std_20)
target_compile_definitions(drs_smooth_motion_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(drs_smooth_motion_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(drs_smooth_motion_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter")

add_test(NAME drs_smooth_motion COMMAND drs_smooth_motion_tests
  "$<TARGET_FILE:obs-nr-fg-presenter>")
set_tests_properties(drs_smooth_motion PROPERTIES TIMEOUT 30)
