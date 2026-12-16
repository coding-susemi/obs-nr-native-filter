# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — NR fine-tune/temporal and SR/upscale (Wave 2: Todos 8-9).
#
# Todo 8 adds NrResidualComposite/Parity/NrTemporal/NrHold/NrReuse DXIL shaders
# and port code into nr_core/nr_stabilize/nr_model; Todo 9 adds the D3D11<->D3D12
# interop 1:1 Deblur, NIS, Lanczos2, SmartSR, and PresentBlit paths. Existing
# FXC cs_5_0 shaders stay untouched; new SM6.0 DXIL targets are declared here.
# Todos append sources to VEYRA_NRSR_SOURCES; VeyraPort.cmake fans them out.

set(VEYRA_NRSR_SOURCES "")
set(VEYRA_NRSR_SHADER_TARGETS "")

set(nr_shader_dir "${CMAKE_CURRENT_LIST_DIR}/../../src/shaders")
set(nr_includes "")
foreach(header NrHdrColor NrLanczos2AA NrLanczos2Reduce NrFineTune NrFineTuneLimits NrCorrection NrProtection)
  list(APPEND nr_includes "${nr_shader_dir}/${header}.hlsli")
endforeach()
set(nr_dxil "")
set(nr_headers "")
foreach(shader NrResidualComposite ParityEncode ParityDecode NrDownsampleEncode NrDownsampleEncode2x
    NrTemporal NrTemporalReduce NrHold NrReuseCompose NrReuseWarp)
  set(binary "${CMAKE_CURRENT_BINARY_DIR}/${shader}.dxil")
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${shader}.h")
  add_custom_command(OUTPUT "${binary}" "${header}"
    COMMAND "${NR_DXC}" -WX -Ges -Gis -HV 2021 -T cs_6_0 -E main
      -Fo "${binary}" -Fh "${header}" -Vn "nr_${shader}" "${nr_shader_dir}/${shader}.hlsl"
    DEPENDS "${nr_shader_dir}/${shader}.hlsl" "${nr_shader_dir}/NrDownsampleEncode.hlsl" ${nr_includes}
    VERBATIM)
  list(APPEND nr_dxil "${binary}")
  list(APPEND nr_headers "${header}")
endforeach()
add_custom_target(veyra_nr_shaders DEPENDS ${nr_dxil} ${nr_headers})
list(APPEND VEYRA_NRSR_SHADER_TARGETS veyra_nr_shaders)
install(FILES ${nr_dxil} DESTINATION bin/64bit)
function(veyra_nr_bind)
  foreach(owner nr_core nr_color nr_model obs-nr-filter model_subscription_tests)
    add_dependencies(${owner} veyra_nr_shaders)
    target_include_directories(${owner} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  endforeach()
  target_link_libraries(nr_color PUBLIC nr_core)
  add_custom_command(TARGET obs-nr-filter POST_BUILD COMMAND "${CMAKE_COMMAND}" -E
    copy_if_different ${nr_dxil} "$<TARGET_FILE_DIR:obs-nr-filter>" VERBATIM)
endfunction()
cmake_language(DEFER CALL veyra_nr_bind)

add_executable(nr_finetune_hdr_gpu_tests tools/tests/nr_finetune_hdr_gpu_tests.cpp)
# The core fixture owns NOMINMAX; do not inherit nr_color's public definitions.
target_link_libraries(nr_finetune_hdr_gpu_tests PRIVATE nr_core "$<LINK_ONLY:nr_color>")
target_compile_options(nr_finetune_hdr_gpu_tests PRIVATE /W4 /WX /permissive-)
add_test(NAME nr_finetune_hdr_gpu COMMAND nr_finetune_hdr_gpu_tests
  "${NR_CODEC_DXIL}" "${CMAKE_CURRENT_BINARY_DIR}/NrTemporalReduce.dxil")
set_tests_properties(nr_finetune_hdr_gpu PROPERTIES RESOURCE_LOCK nr_gpu TIMEOUT 90)
