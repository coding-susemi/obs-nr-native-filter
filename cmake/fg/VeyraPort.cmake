# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port orchestrator (K-1).
#
# The v0.3.9 protected presenter/CMake files stay untouched: every new source is
# added here through the four split modules and the single fan-out helper below.
include("${CMAKE_CURRENT_LIST_DIR}/VeyraPacing.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/VeyraDml.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/VeyraDlssg.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/VeyraGuards.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/VeyraNrSr.cmake")

# K-1 fan-out targets. Some are created later in CMakeLists.txt (TrackA/TrackB/
# TrackD2, model_subscription_tests), so the fan-out is deferred to the end of
# the directory configure and guarded by if(TARGET ...) for every target.
set(VEYRA_PORT_TARGETS
  obs-nr-fg-presenter
  obs-nr-fg-presenter-xefg-mock
  xefg_capture_support
  anr_shared_flow_tests
  mv_sign_oracle_tests
  vfg_shot_change_gpu_tests
  vfg_hud_lock_gpu_tests
  vfg_guard_chain_smoke
  vfg_hdr_10bit_tests
  xefg_presenter_tests
  vfg_fractional_bank_tests
  rife_trt_backend_tests
  xefg_mv_scale_oracle_tests
  cuda_graph_runner_tests
  vfg_priority_mode_tests
  vfg_dlssg_backend_tests
  model_subscription_tests)

function(veyra_port_fanout)
  set(port_sources ${VEYRA_PACING_SOURCES} ${VEYRA_DML_SOURCES}
    ${VEYRA_GUARDS_SOURCES} ${VEYRA_NRSR_SOURCES})
  if(NOT port_sources AND NOT VEYRA_DML_INCLUDE_DIRS)
    return()
  endif()
  foreach(target IN LISTS VEYRA_PORT_TARGETS)
    if(TARGET ${target})
      if(port_sources)
        target_sources(${target} PRIVATE ${port_sources})
        # PresentBlit uses Gpu::check, whose error type lives in fg_ipc.
        target_link_libraries(${target} PRIVATE fg_ipc vfg_post)
      endif()
      if(VEYRA_DML_INCLUDE_DIRS)
        target_include_directories(${target} PRIVATE ${VEYRA_DML_INCLUDE_DIRS})
      endif()
    endif()
  endforeach()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL veyra_port_fanout)
