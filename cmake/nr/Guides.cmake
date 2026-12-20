# Task8 leaf only. Shared steward includes this after reading the stable interface.
get_filename_component(NR_GUIDES_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
find_program(NR_GUIDES_FXC NAMES fxc.exe HINTS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64" REQUIRED)
set(NR_GUIDES_SHADER "${CMAKE_CURRENT_BINARY_DIR}/nr_guides.cso")
add_custom_command(OUTPUT "${NR_GUIDES_SHADER}"
 COMMAND "${NR_GUIDES_FXC}" /nologo /WX /Ges /Gis /T cs_5_0 /E main /Fo "${NR_GUIDES_SHADER}" "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl"
 DEPENDS "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl" VERBATIM)
add_custom_target(nr_guides_shaders DEPENDS "${NR_GUIDES_SHADER}")
# Shared NVOF export entry from the same source; the broker embeds it so the
# sanitize path cannot drift from the private Feature 18 guide shader.
set(NR_FLOW_EXPORT_HEADER "${CMAKE_CURRENT_BINARY_DIR}/nr_flow_export.h")
add_custom_command(OUTPUT "${NR_FLOW_EXPORT_HEADER}"
 COMMAND "${NR_GUIDES_FXC}" /nologo /WX /Ges /Gis /T cs_5_0 /E sanitize /Fh "${NR_FLOW_EXPORT_HEADER}" /Vn nr_flow_export_shader "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl"
 DEPENDS "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl" VERBATIM)
add_custom_target(nr_flow_export_shader DEPENDS "${NR_FLOW_EXPORT_HEADER}")
set(NR_MOTION_MEDIAN_HEADER "${CMAKE_CURRENT_BINARY_DIR}/nr_motion_median.h")
add_custom_command(OUTPUT "${NR_MOTION_MEDIAN_HEADER}"
 COMMAND "${NR_GUIDES_FXC}" /nologo /WX /Ges /Gis /T cs_5_0 /E median /Fh "${NR_MOTION_MEDIAN_HEADER}" /Vn nr_motion_median_shader "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl"
 DEPENDS "${NR_GUIDES_ROOT}/src/shaders/nr_guides.hlsl" VERBATIM)
add_custom_target(nr_motion_median_shader DEPENDS "${NR_MOTION_MEDIAN_HEADER}")
# Veyra 2.2.5 guide-chain parity kernels (NvofDensify, FlowRefine, FlowFill,
# FlowSubpixel, FlowAdapt, pre-FG HudProtect detect/compose), embedded like median.
set(NR_VEYRA_GUIDES_HEADERS "")
foreach(NR_VEYRA_ENTRY IN ITEMS nvof_densify flow_refine flow_fill flow_subpixel flow_adapt hud_detect hud_compose)
  set(NR_VEYRA_HEADER "${CMAKE_CURRENT_BINARY_DIR}/nr_${NR_VEYRA_ENTRY}.h")
  string(TOUPPER "${NR_VEYRA_ENTRY}" NR_VEYRA_UPPER)
  add_custom_command(OUTPUT "${NR_VEYRA_HEADER}"
    COMMAND "${NR_GUIDES_FXC}" /nologo /WX /Ges /Gis /T cs_5_0 /E ${NR_VEYRA_ENTRY} /Fh "${NR_VEYRA_HEADER}" /Vn nr_${NR_VEYRA_ENTRY}_shader
      "${NR_GUIDES_ROOT}/src/shaders/nr_guides_veyra.hlsl"
    DEPENDS "${NR_GUIDES_ROOT}/src/shaders/nr_guides_veyra.hlsl" VERBATIM)
  list(APPEND NR_VEYRA_GUIDES_HEADERS "${NR_VEYRA_HEADER}")
endforeach()
add_custom_target(nr_veyra_guides_shaders DEPENDS ${NR_VEYRA_GUIDES_HEADERS})
# Two instances of the same leaf: the product library, and a test transport that
# alone compiles the teardown checkpoint (pause between close() and collection)
# and the lifetime-pin counter. No QA hook exists in the shipped objects.
foreach(NR_GUIDES_TARGET IN ITEMS nr_guides nr_guides_test_transport)
  add_library(${NR_GUIDES_TARGET} STATIC "${NR_GUIDES_ROOT}/src/nr_guides.cpp" "${NR_GUIDES_ROOT}/src/nr_flow_broker.cpp")
  target_include_directories(${NR_GUIDES_TARGET} PUBLIC "${NR_GUIDES_ROOT}/src" "${NR_GUIDES_ROOT}/deps/nvofa")
  target_include_directories(${NR_GUIDES_TARGET} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_features(${NR_GUIDES_TARGET} PUBLIC cxx_std_20)
  target_compile_definitions(${NR_GUIDES_TARGET} PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(${NR_GUIDES_TARGET} PRIVATE /W4 /WX /permissive-)
  target_link_libraries(${NR_GUIDES_TARGET} PUBLIC d3d12 dxgi bcrypt crypt32 wintrust)
  add_dependencies(${NR_GUIDES_TARGET} nr_guides_shaders nr_flow_export_shader nr_motion_median_shader nr_veyra_guides_shaders)
endforeach()
target_compile_definitions(nr_guides_test_transport PUBLIC NR_FLOW_BROKER_TEST_PROBE)
add_library(nr_flow_scenario STATIC "${NR_GUIDES_ROOT}/tools/host/nr_flow_scenario.cpp")
target_link_libraries(nr_flow_scenario PUBLIC nr_guides)
target_include_directories(nr_flow_scenario PUBLIC "${NR_GUIDES_ROOT}/tools/host")
target_compile_options(nr_flow_scenario PRIVATE /W4 /WX /permissive-)
if(TARGET OBS::libobs)
  target_compile_definitions(nr_flow_scenario PRIVATE NR_FLOW_WITH_OBS)
  target_link_libraries(nr_flow_scenario PRIVATE OBS::libobs nr_interop)
endif()
add_executable(flow_contract_tests "${NR_GUIDES_ROOT}/tools/tests/flow_contract_tests.cpp")
target_include_directories(flow_contract_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(flow_contract_tests PRIVATE nr_guides_test_transport nr_flow_scenario)
add_dependencies(flow_contract_tests nr_motion_median_shader nr_veyra_guides_shaders)
target_compile_options(flow_contract_tests PRIVATE /W4 /WX /permissive-)
add_test(NAME flow_contract COMMAND flow_contract_tests)
# Opt-in device lane over the same host: the shared ring, its NT handles and the
# display mapping are exercised on the real adapter; a host without a hardware
# D3D12 adapter reports SKIP and still passes.
add_test(NAME flow_contract_gpu COMMAND flow_contract_tests --gpu)
set_tests_properties(flow_contract_gpu PROPERTIES TIMEOUT 300
  ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:OBS::libobs>")
# Manual before/after guide-chain benchmark (real NVOF + real guide kernels, synthetic 1080p sequences).
add_executable(veyra_guide_bench "${NR_GUIDES_ROOT}/tools/tests/veyra_guide_bench.cpp")
target_include_directories(veyra_guide_bench PRIVATE "${NR_GUIDES_ROOT}/src" "${NR_GUIDES_ROOT}/deps/nvofa")
target_compile_features(veyra_guide_bench PRIVATE cxx_std_20)
target_compile_definitions(veyra_guide_bench PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(veyra_guide_bench PRIVATE /W4 /WX /permissive-)
target_link_libraries(veyra_guide_bench PRIVATE nr_guides d3d12 dxgi bcrypt crypt32 wintrust)
add_dependencies(veyra_guide_bench nr_guides_shaders)
