# SPDX-License-Identifier: GPL-3.0-only
set(_dlssg_presenter "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter")
set(VEYRA_DLSSG_SOURCES
  "${CMAKE_CURRENT_SOURCE_DIR}/src/fg/fg_dlssg_admission.cpp"
  "${_dlssg_presenter}/vfg_dlssg_runtime.cpp"
  "${_dlssg_presenter}/vfg_dlssg_backend.cpp"
  "${_dlssg_presenter}/anr_guides.cpp"
  "${_dlssg_presenter}/shared_guides.cpp")

function(veyra_dlssg_dependencies)
  foreach(target IN ITEMS obs-nr-fg-presenter obs-nr-fg-presenter-xefg-mock)
    if(TARGET ${target})
      target_sources(${target} PRIVATE ${VEYRA_DLSSG_SOURCES})
      target_link_libraries(${target} PRIVATE nr_runtime wintrust crypt32)
    endif()
  endforeach()
endfunction()
cmake_language(DEFER CALL veyra_dlssg_dependencies)

add_executable(vfg_dlssg_backend_tests
  tools/tests/vfg_dlssg_backend_tests.cpp
  ${VEYRA_DLSSG_SOURCES}
  tools/fg-presenter/vfg_gpu.cpp
  tools/fg-presenter/vfg_hud_lock.cpp
  tools/fg-presenter/vfg_shot_change.cpp)
target_compile_features(vfg_dlssg_backend_tests PRIVATE cxx_std_20)
target_compile_definitions(vfg_dlssg_backend_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(vfg_dlssg_backend_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_dlssg_backend_tests PRIVATE src src/fg tools/fg-presenter deps/ngx "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(vfg_dlssg_backend_tests PRIVATE fg_ipc nr_guides nr_runtime d3d12 dxgi user32 winmm bcrypt wintrust crypt32)
add_dependencies(vfg_dlssg_backend_tests vfg_presenter_shaders nr_guides_shaders)
add_test(NAME vfg_dlssg_backend COMMAND vfg_dlssg_backend_tests)
set_tests_properties(vfg_dlssg_backend PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE LABELS gpu
  ENVIRONMENT "OBS_NR_GUIDES_SHADER=${NR_GUIDES_SHADER}")
