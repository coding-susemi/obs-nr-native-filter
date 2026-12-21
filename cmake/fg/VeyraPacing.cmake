# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — pacing, telemetry, and backoff (Wave 1: Todos 2-3).
#
# Todo 2 adds DisplayLockedPacing, DeadlineWait, FenceEventWait, FgRecoveryBudget,
# and GpuOverloadGuard. Todo 3 adds ScanoutTelemetry, LivePresentationTiming,
# CaptureHalfRate, and ContentDedup. Todos append their presenter sources to
# VEYRA_PACING_SOURCES and register their test targets here; VeyraPort.cmake
# fans the sources out to the K-1 targets.

set(VEYRA_PACING_SOURCES
  tools/fg-presenter/vfg_gpu_present.cpp
  tools/fg-presenter/vfg_flow_scale_patch.cpp)

function(veyra_pacing_dependencies)
  if(NOT OBS_ORT_DML_ROOT)
    foreach(t IN LISTS VEYRA_PORT_TARGETS)
      if(TARGET ${t})
        target_link_libraries(${t} PRIVATE bcrypt d3d12 dxgi)
      endif()
    endforeach()
    foreach(t IN ITEMS obs-nr-fg-presenter obs-nr-fg-presenter-xefg-mock)
      target_sources(${t} PRIVATE tools/fg-presenter/vfg_ampere_compat.cpp)
    endforeach()
  else()
    add_test(NAME vfg_dml_default_smoke COMMAND vfg_native_smoke_tests
      "$<TARGET_FILE:obs-nr-fg-presenter>" "${CMAKE_CURRENT_BINARY_DIR}/vfg_dml_default_smoke" --dml-default)
    set_tests_properties(vfg_dml_default_smoke PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)
    add_test(NAME vfg_post_presenter COMMAND vfg_native_smoke_tests
      "$<TARGET_FILE:obs-nr-fg-presenter>" "${CMAKE_CURRENT_BINARY_DIR}/vfg_post_presenter" --post-dml)
    set_tests_properties(vfg_post_presenter PROPERTIES TIMEOUT 100 RUN_SERIAL TRUE LABELS gpu)
  endif()
  foreach(t IN ITEMS vfg_native_smoke_tests vfg_ab_smoke_runner)
    target_include_directories(${t} PRIVATE src tools/fg-presenter)
    target_compile_definitions(${t} PRIVATE OBS_NR_SMOKE_ADAPTER=1)
  endforeach()
endfunction()
cmake_language(DEFER CALL veyra_pacing_dependencies)
set(VEYRA_PACING_TEST_SOURCES
  tools/tests/vfg_display_locked_pacing_tests.cpp)

add_executable(vfg_display_locked_pacing_tests
  tools/tests/vfg_display_locked_pacing_tests.cpp)
target_compile_features(vfg_display_locked_pacing_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_display_locked_pacing_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_display_locked_pacing_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_display_locked_pacing_tests PRIVATE tools/fg-presenter)
add_test(NAME vfg_display_locked_pacing COMMAND vfg_display_locked_pacing_tests)
set_tests_properties(vfg_display_locked_pacing PROPERTIES TIMEOUT 30)

list(APPEND VEYRA_PACING_TEST_SOURCES
  tools/tests/vfg_scanout_telemetry_tests.cpp)
add_executable(vfg_scanout_telemetry_tests
  tools/tests/vfg_scanout_telemetry_tests.cpp
  tools/fg-presenter/xefg_runtime.cpp)
target_compile_features(vfg_scanout_telemetry_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_scanout_telemetry_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_scanout_telemetry_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_scanout_telemetry_tests PRIVATE tools/fg-presenter deps/xess-3.0.2/inc)
target_link_libraries(vfg_scanout_telemetry_tests PRIVATE dxgi bcrypt wintrust crypt32)
add_test(NAME vfg_scanout_telemetry COMMAND vfg_scanout_telemetry_tests)
set_tests_properties(vfg_scanout_telemetry PROPERTIES TIMEOUT 30)
