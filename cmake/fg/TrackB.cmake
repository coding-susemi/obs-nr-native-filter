# SPDX-License-Identifier: GPL-3.0-only
# Track B: TRT 10.8 RIFE 4.26 builder & RifeTrtBackend targets.
set(OBS_NR_CUDA_INCLUDE "" CACHE PATH "Optional CUDA 12 include directory")
set(OBS_NR_TRT_INCLUDE "" CACHE PATH "Optional TensorRT 10.8 include directory")
set(OBS_NR_TRT_LIB "" CACHE FILEPATH "Optional TensorRT nvinfer_10 import library")
set(OBS_NR_TRT_BIN "" CACHE PATH "Optional TensorRT 10.8 runtime DLL directory")
set(OBS_NR_RIFE_DIR "" CACHE PATH "Optional built RIFE 4.26 engine/manifest directory")

if(OBS_NR_CUDA_INCLUDE AND OBS_NR_TRT_INCLUDE)
  set(RIFE_PAD_SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter/rife_pad_color.hlsl")
  set(RIFE_PAD_PACK_HEADER "${CMAKE_CURRENT_BINARY_DIR}/rife_pad_color_pack_shader.h")
  set(RIFE_PAD_UNPACK_HEADER "${CMAKE_CURRENT_BINARY_DIR}/rife_pad_color_unpack_shader.h")

  add_custom_command(OUTPUT "${RIFE_PAD_PACK_HEADER}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E pack_main -Fh "${RIFE_PAD_PACK_HEADER}"
      -Vn rife_pad_color_pack_shader "${RIFE_PAD_SHADER_SRC}"
    DEPENDS "${RIFE_PAD_SHADER_SRC}" VERBATIM)
  add_custom_command(OUTPUT "${RIFE_PAD_UNPACK_HEADER}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E unpack_main -Fh "${RIFE_PAD_UNPACK_HEADER}"
      -Vn rife_pad_color_unpack_shader "${RIFE_PAD_SHADER_SRC}"
    DEPENDS "${RIFE_PAD_SHADER_SRC}" VERBATIM)
  add_custom_target(rife_pad_color_shaders DEPENDS "${RIFE_PAD_PACK_HEADER}" "${RIFE_PAD_UNPACK_HEADER}")

  add_library(rife_trt STATIC
    tools/fg-presenter/rife_trt_backend.cpp
    "${RIFE_PAD_PACK_HEADER}"
    "${RIFE_PAD_UNPACK_HEADER}")
  add_dependencies(rife_trt rife_pad_color_shaders)
  target_compile_features(rife_trt PUBLIC cxx_std_20)
  target_compile_definitions(rife_trt PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN OBS_NR_HAS_RIFE_TRT=1)
  target_compile_options(rife_trt PRIVATE /W4 /WX /permissive-)
  target_include_directories(rife_trt PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fg"
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${OBS_NR_TRT_INCLUDE}"
    "${OBS_NR_CUDA_INCLUDE}")
  target_link_libraries(rife_trt PUBLIC fg_ipc d3d12 dxgi bcrypt)

  if(TARGET obs-nr-fg-presenter)
    target_link_libraries(obs-nr-fg-presenter PRIVATE rife_trt)
  endif()
  if(TARGET obs-nr-fg-presenter-xefg-mock)
    target_link_libraries(obs-nr-fg-presenter-xefg-mock PRIVATE rife_trt)
  endif()

  add_executable(rife_trt_builder tools/rife-builder/rife_trt_builder.cpp)
  target_compile_features(rife_trt_builder PRIVATE cxx_std_20)
  target_compile_definitions(rife_trt_builder PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(rife_trt_builder PRIVATE /W4 /WX /permissive-)
  target_include_directories(rife_trt_builder PRIVATE "${OBS_NR_TRT_INCLUDE}" "${OBS_NR_CUDA_INCLUDE}")

  add_executable(rife_trt_backend_tests
    tools/tests/rife_trt_backend_tests.cpp
    tools/fg-presenter/vfg_gpu.cpp
    tools/fg-presenter/vfg_hud_lock.cpp
    tools/fg-presenter/vfg_shot_change.cpp
    tools/fg-presenter/vfg_content.h)
  add_dependencies(rife_trt_backend_tests vfg_presenter_shaders rife_trt)
  target_compile_features(rife_trt_backend_tests PRIVATE cxx_std_20)
  target_compile_definitions(rife_trt_backend_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(rife_trt_backend_tests PRIVATE /W4 /WX /permissive-)
  target_include_directories(rife_trt_backend_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/tests"
    "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/fg"
    "${CMAKE_CURRENT_BINARY_DIR}")
  target_link_libraries(rife_trt_backend_tests PRIVATE rife_trt fg_ipc d3d12 dxgi user32 winmm bcrypt)

  set(OBS_NR_RIFE_ACTIVE_DIR "${CMAKE_CURRENT_BINARY_DIR}/rife")
  if(OBS_NR_RIFE_DIR)
    set(OBS_NR_RIFE_ACTIVE_DIR "${OBS_NR_RIFE_DIR}")
  endif()

  add_test(NAME rife_build_slot COMMAND rife_trt_backend_tests --slot-check)
  set_tests_properties(rife_build_slot PROPERTIES TIMEOUT 30)

  add_test(NAME rife_engine_manifest COMMAND rife_trt_backend_tests --manifest-check "${OBS_NR_RIFE_ACTIVE_DIR}")
  set_tests_properties(rife_engine_manifest PROPERTIES TIMEOUT 30)

  add_test(NAME rife_trt_backend COMMAND rife_trt_backend_tests "${OBS_NR_RIFE_ACTIVE_DIR}" "${OBS_NR_TRT_BIN}")
  set_tests_properties(rife_trt_backend PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE LABELS gpu)
endif()
