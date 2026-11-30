set(SK_PSP2CGC "" CACHE FILEPATH "Offline Vita shader compiler")
if(NOT EXISTS "${SK_PSP2CGC}")
  message(FATAL_ERROR "Set SK_PSP2CGC to the psp2cgc executable")
endif()
foreach(stage v f)
  set(shader "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/gxm/world_${stage}.cg")
  set(binary "${CMAKE_CURRENT_BINARY_DIR}/world_${stage}.gxp")
  set(shader_defines)
  if(stage STREQUAL "f" AND SK_VITA_VARIANT MATCHES "-lut(-noclear|-opaque)?$")
    list(APPEND shader_defines -DSK_VITA_GXM_COMBINED_LUT=1)
  endif()
  set(shader_flags_file "${CMAKE_CURRENT_BINARY_DIR}/world_${stage}_flags.txt")
  file(GENERATE OUTPUT "${shader_flags_file}" CONTENT "${shader_defines}
")
  add_custom_command(OUTPUT "${binary}"
    COMMAND "${SK_PSP2CGC}" ${shader_defines} -profile sce_${stage}p_psp2 -entry main -o "${binary}" "${shader}"
    DEPENDS "${shader}" "${shader_flags_file}" VERBATIM)
  list(APPEND gxm_shaders "${binary}")
  list(APPEND vita_files FILE "${binary}" "world_${stage}.gxp")
endforeach()
if(SK_VITA_VARIANT STREQUAL "gxm-hd-fast-lut-opaque")
  set(opaque_source "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/gxm/world_f_opaque.cg")
  set(opaque_shader "${CMAKE_CURRENT_BINARY_DIR}/world_f_opaque.gxp")
  add_custom_command(OUTPUT "${opaque_shader}"
    COMMAND "${SK_PSP2CGC}" -profile sce_fp_psp2 -entry main -o "${opaque_shader}" "${opaque_source}"
    DEPENDS "${opaque_source}" VERBATIM)
  list(APPEND gxm_shaders "${opaque_shader}")
  list(APPEND vita_files FILE "${opaque_shader}" "world_f_opaque.gxp")
  if(SK_VITA_PROBE_CULL AND SK_VITA_GPU_DRAW_ISOLATION AND SK_VITA_SHADER_SPECIALIZATION)
    foreach(pass clear sky surface cutout billboard)
      set(shader "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/gxm/world_f_${pass}.cg")
      set(binary "${CMAKE_CURRENT_BINARY_DIR}/world_f_${pass}.gxp")
      add_custom_command(OUTPUT "${binary}"
        COMMAND "${SK_PSP2CGC}" -DSK_VITA_GXM_COMBINED_LUT=1 -profile sce_fp_psp2
          -entry main -o "${binary}" "${shader}"
        DEPENDS "${shader}" VERBATIM)
      list(APPEND gxm_shaders "${binary}")
      list(APPEND vita_files FILE "${binary}" "world_f_${pass}.gxp")
    endforeach()
    if(SK_VITA_HALF_EXPERIMENT)
      foreach(pass surface cutout opaque)
        set(shader "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/gxm/world_f_${pass}.cg")
        set(half_binary "${CMAKE_CURRENT_BINARY_DIR}/world_f_${pass}_half.gxp")
        add_custom_command(OUTPUT "${half_binary}"
          COMMAND "${SK_PSP2CGC}" -DSK_VITA_GXM_COMBINED_LUT=1 -DSK_VITA_GXM_HALF=1
            -profile sce_fp_psp2 -entry main -o "${half_binary}" "${shader}"
          DEPENDS "${shader}" VERBATIM)
        list(APPEND gxm_shaders "${half_binary}")
        list(APPEND vita_files FILE "${half_binary}" "world_f_${pass}_half.gxp")
      endforeach()
    endif()
  endif()
endif()
add_custom_target(world_shaders DEPENDS ${gxm_shaders})
add_dependencies(shadowkey_port world_shaders)
target_compile_definitions(shadowkey_port PRIVATE SK_VITA_GXM SK_VITA_RENDER_REPORT)
target_sources(shadowkey_port PRIVATE src/platform/gxm/world.cpp src/platform/sdl/render_report.cpp)
target_link_libraries(shadowkey_port PRIVATE SceIofilemgr_stub vita2d SceDisplay_stub SceGxm_stub SceSysmodule_stub
  SceCommonDialog_stub SceAppMgr_stub ScePgf_stub ScePvf_stub)
