# SPDX-License-Identifier: GPL-3.0-only
# Track D2: CUDA Graph capture/fallback runner & 4-mode GPU priority verification.

add_executable(vfg_priority_mode_tests tools/tests/vfg_priority_mode_tests.cpp)
target_compile_features(vfg_priority_mode_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_priority_mode_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_priority_mode_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_priority_mode_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/fg")
target_link_libraries(vfg_priority_mode_tests PRIVATE d3d12 dxgi)
add_test(NAME vfg_priority_mode COMMAND vfg_priority_mode_tests "${OBS_NR_TRT_BIN}")
set_tests_properties(vfg_priority_mode PROPERTIES TIMEOUT 60 RUN_SERIAL TRUE LABELS gpu)

if(TARGET rife_trt)
  add_library(native_vfg_graph STATIC tools/fg-presenter/native_vfg_graph.cpp)
  target_compile_features(native_vfg_graph PUBLIC cxx_std_20)
  target_compile_definitions(native_vfg_graph PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(native_vfg_graph PRIVATE /W4 /WX /permissive-)
  target_include_directories(native_vfg_graph PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fg")

  if(TARGET obs-nr-fg-presenter)
    target_link_libraries(obs-nr-fg-presenter PRIVATE native_vfg_graph)
  endif()
  if(TARGET obs-nr-fg-presenter-xefg-mock)
    target_link_libraries(obs-nr-fg-presenter-xefg-mock PRIVATE native_vfg_graph)
  endif()

  set(OBS_NR_RIFE_ACTIVE_DIR "${CMAKE_CURRENT_BINARY_DIR}/rife")
  if(OBS_NR_RIFE_DIR)
    set(OBS_NR_RIFE_ACTIVE_DIR "${OBS_NR_RIFE_DIR}")
  endif()

  add_executable(cuda_graph_runner_tests
    tools/tests/cuda_graph_runner_tests.cpp
    tools/fg-presenter/vfg_gpu.cpp
    tools/fg-presenter/vfg_hud_lock.cpp
    tools/fg-presenter/vfg_shot_change.cpp
    tools/fg-presenter/vfg_content.h)
  add_dependencies(cuda_graph_runner_tests vfg_presenter_shaders rife_trt native_vfg_graph)
  target_compile_features(cuda_graph_runner_tests PRIVATE cxx_std_20)
  target_compile_definitions(cuda_graph_runner_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(cuda_graph_runner_tests PRIVATE /W4 /WX /permissive-)
  target_include_directories(cuda_graph_runner_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fg"
    "${CMAKE_CURRENT_BINARY_DIR}")
  target_link_libraries(cuda_graph_runner_tests PRIVATE native_vfg_graph rife_trt fg_ipc d3d12 dxgi user32 winmm bcrypt)
  add_test(NAME cuda_graph_runner COMMAND cuda_graph_runner_tests "${OBS_NR_RIFE_ACTIVE_DIR}" "${OBS_NR_TRT_BIN}")
  set_tests_properties(cuda_graph_runner PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE LABELS gpu)
endif()
