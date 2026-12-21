# SPDX-License-Identifier: GPL-3.0-only
set(OBS_ORT_DML_ROOT "" CACHE PATH "DirectML 1.15.4 + ONNX Runtime 1.24.4 header cache root")
set(VEYRA_DML_SOURCES "")
set(VEYRA_DML_INCLUDE_DIRS "")
if(NOT OBS_ORT_DML_ROOT)
  return()
endif()

# Verify the headers consumed by this provider, not an arbitrary system SDK.
set(_lock_path "${CMAKE_CURRENT_SOURCE_DIR}/provenance/sdk-lock.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_lock_path}")
file(READ "${_lock_path}" _sdk)
foreach(package IN ITEMS directml ort)
  string(JSON headers GET "${_sdk}" ort_dml ${package} headers)
  string(JSON count LENGTH "${headers}")
  math(EXPR last "${count} - 1")
  foreach(i RANGE ${last})
    string(JSON relative GET "${headers}" ${i} path)
    string(JSON expected GET "${headers}" ${i} sha256)
    set(header "${OBS_ORT_DML_ROOT}/${relative}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${header}")
    file(SHA256 "${header}" actual)
    if(NOT actual STREQUAL expected)
      message(FATAL_ERROR "VFG SDK header SHA-256 mismatch: ${header}")
    endif()
  endforeach()
endforeach()
unset(_sdk)
set(VEYRA_DML_INCLUDE_DIRS "${OBS_ORT_DML_ROOT}/dml/include"
  "${OBS_ORT_DML_ROOT}/ort/build/native/include" "${CMAKE_CURRENT_BINARY_DIR}")
set(_presenter "${CMAKE_CURRENT_SOURCE_DIR}/tools/fg-presenter")
set(VEYRA_DML_HEADERS "")
foreach(stage IN ITEMS FinalMerge FlowMidWarp MedExactGelu MedFinalWarp MedMidWarp
    MedPreprocess MedWindowAttn Preprocess ShotChange WindowCrossAttn)
  set(shader "VfgAmd${stage}")
  set(src "${_presenter}/${shader}.hlsl")
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${shader}_shader.h")
  add_custom_command(OUTPUT "${header}"
    COMMAND "${NR_COLOR_DXC}" -WX -Ges -T cs_6_0 -E main -Fh "${header}"
      -Vn "${shader}_shader" "${src}"
    DEPENDS "${src}" VERBATIM)
  list(APPEND VEYRA_DML_HEADERS "${header}")
endforeach()
add_custom_target(vfg_dml_shaders DEPENDS ${VEYRA_DML_HEADERS})
set(VEYRA_DML_SOURCES
  "${_presenter}/vfg_dml_runtime.cpp"
  "${_presenter}/VfgEma32OnnxBuilder.cpp"
  "${_presenter}/VfgMediumOnnxBuilder.cpp")
set(VEYRA_BUILDER_SOURCES ${VEYRA_DML_SOURCES})
list(APPEND VEYRA_DML_SOURCES
  "${_presenter}/vfg_dml_backend.cpp"
  "${_presenter}/vfg_ampere_compat.cpp")

# The orchestrator adds sources/includes once the late K-1 targets exist.
function(veyra_dml_dependencies)
  foreach(target IN LISTS VEYRA_PORT_TARGETS ITEMS vfg_dml_builder_tests vfg_dml_backend_tests vfg_post_bench)
    if(TARGET ${target})
      add_dependencies(${target} vfg_dml_shaders)
      target_link_libraries(${target} PRIVATE bcrypt version d3d12 dxgi)
      target_include_directories(${target} PRIVATE src src/fg)
      target_compile_features(${target} PRIVATE cxx_std_20)
      target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN OBS_NR_HAS_VFG_DML=1)
    endif()
  endforeach()
endfunction()
cmake_language(DEFER CALL veyra_dml_dependencies)

add_executable(vfg_dml_builder_tests tools/tests/vfg_dml_builder_tests.cpp ${VEYRA_BUILDER_SOURCES})
target_compile_options(vfg_dml_builder_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_dml_builder_tests PRIVATE "${_presenter}" ${VEYRA_DML_INCLUDE_DIRS})
target_link_libraries(vfg_dml_builder_tests PRIVATE d3d12)
set(OBS_VFG_TEST_MODEL "" CACHE FILEPATH "Optional read-only nvVFXVideoFrameGeneration.dll for real graph tests")
set(OBS_VFG_TEST_RUNTIME "" CACHE PATH "Optional trusted vfg-dml directory for DML session tests")
add_test(NAME vfg_dml_builder COMMAND vfg_dml_builder_tests "${OBS_VFG_TEST_MODEL}" "${OBS_VFG_TEST_RUNTIME}")
set_tests_properties(vfg_dml_builder PROPERTIES TIMEOUT 90)

add_executable(vfg_dml_backend_tests tools/tests/vfg_dml_backend_tests.cpp ${VEYRA_DML_SOURCES})
target_compile_options(vfg_dml_backend_tests PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_dml_backend_tests PRIVATE "${_presenter}" ${VEYRA_DML_INCLUDE_DIRS})
add_test(NAME vfg_dml_backend COMMAND vfg_dml_backend_tests "${OBS_VFG_TEST_MODEL}" "${OBS_VFG_TEST_RUNTIME}")
set_tests_properties(vfg_dml_backend PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)

add_executable(vfg_post_bench tools/tests/vfg_post_bench.cpp ${VEYRA_DML_SOURCES})
target_compile_options(vfg_post_bench PRIVATE /W4 /WX /permissive-)
target_include_directories(vfg_post_bench PRIVATE "${_presenter}" ${VEYRA_DML_INCLUDE_DIRS})
target_link_libraries(vfg_post_bench PRIVATE vfg_post)
add_test(NAME vfg_post_bench COMMAND vfg_post_bench "${OBS_VFG_TEST_MODEL}" "${OBS_VFG_TEST_RUNTIME}"
  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(vfg_post_bench PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE LABELS gpu)
