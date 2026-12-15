# SPDX-License-Identifier: GPL-3.0-only
# Track A: Native VFG Timestep oracle & fractional PairBank / cadence targets.

add_executable(vfg_timestep_oracle_tests tools/tests/vfg_timestep_oracle_tests.cpp)
target_compile_features(vfg_timestep_oracle_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_timestep_oracle_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_timestep_oracle_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_timestep_oracle_tests PRIVATE tools/tests)
add_test(NAME vfg_timestep_oracle COMMAND vfg_timestep_oracle_tests
  "${CMAKE_CURRENT_BINARY_DIR}/vfg_timestep_oracle.json")
set_tests_properties(vfg_timestep_oracle PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)

add_executable(vfg_fractional_bank_tests tools/tests/vfg_fractional_bank_tests.cpp)
target_compile_features(vfg_fractional_bank_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_fractional_bank_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_fractional_bank_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_fractional_bank_tests PRIVATE src src/fg tools/fg-presenter)
target_link_libraries(vfg_fractional_bank_tests PRIVATE fg_ipc)
add_test(NAME vfg_fractional_bank COMMAND vfg_fractional_bank_tests)
set_tests_properties(vfg_fractional_bank PROPERTIES TIMEOUT 30)

add_test(NAME vfg_native_fractional_presenter COMMAND vfg_native_smoke_tests
  "$<TARGET_FILE:obs-nr-fg-presenter>" "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_fractional_presenter"
  --fractional-presenter)
set_tests_properties(vfg_native_fractional_presenter PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)

add_test(NAME vfg_native_smoke COMMAND vfg_native_smoke_tests
  "$<TARGET_FILE:obs-nr-fg-presenter>" "${CMAKE_CURRENT_BINARY_DIR}/vfg_native_smoke" --split-telemetry)
set_tests_properties(vfg_native_smoke PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)
