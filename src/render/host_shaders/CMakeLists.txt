# SPDX-FileCopyrightText: Copyright 2023 Citra Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

if (TARGET glslang-standalone)
    set(GLSLANG_COMPILER glslang-standalone)
elseif (TARGET glslang::glslang-standalone)
    set(GLSLANG_COMPILER glslang::glslang-standalone)
endif()

set(SHADER_INCLUDE ${CMAKE_CURRENT_BINARY_DIR}/include)
set(SHADER_DIR ${SHADER_INCLUDE}/render/host_shaders)
set(HOST_SHADERS_INCLUDE ${SHADER_INCLUDE} PARENT_SCOPE)

set(SHADER_FILES "")

function(add_host_shader FILENAME SHADER_NAME)
    set(SOURCE_HEADER_FILE ${SHADER_DIR}/${SHADER_NAME}.h)
    set(DEPFILE ${SOURCE_HEADER_FILE}.d)
    string(TOUPPER ${SHADER_NAME} SYMBOL)
    set(SHADER_DEFINES ${ARGN})
    list(TRANSFORM SHADER_DEFINES PREPEND "-D")
    add_custom_command(
        OUTPUT ${SOURCE_HEADER_FILE}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
        COMMAND ${GLSLANG_COMPILER} --target-env vulkan1.3
                -o ${SOURCE_HEADER_FILE} --vn ${SYMBOL} --depfile ${DEPFILE}
                ${SHADER_DEFINES} ${CMAKE_CURRENT_SOURCE_DIR}/${FILENAME}
        COMMAND ${CMAKE_COMMAND} "-DHEADER_FILE=${SOURCE_HEADER_FILE}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/AddShaderHeaderInclude.cmake
        DEPENDS ${GLSLANG_COMPILER} ${CMAKE_CURRENT_SOURCE_DIR}/${FILENAME}
                ${CMAKE_CURRENT_SOURCE_DIR}/AddShaderHeaderInclude.cmake
        DEPFILE ${DEPFILE}
        BYPRODUCTS ${DEPFILE}
        COMMENT "Building host shader ${FILENAME} -> ${SOURCE_HEADER_FILE}"
        VERBATIM
    )
    set(SHADER_HEADERS ${SHADER_HEADERS} ${SOURCE_HEADER_FILE} PARENT_SCOPE)
    set(SHADER_FILES ${SHADER_FILES} ${FILENAME} PARENT_SCOPE)
endfunction()

add_host_shader(color_to_ms_depth.frag color_to_ms_depth_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_frag)
add_host_shader(ms_image_blit.frag ms_image_blit_msaa_frag SRC_MSAA=1)
add_host_shader(fault_buffer_process.comp fault_buffer_process_comp)
add_host_shader(fs_tri.vert fs_tri_vert)
add_host_shader(fsr.comp fsr_easu_comp SAMPLE_EASU=1)
add_host_shader(fsr.comp fsr_rcas_comp SAMPLE_RCAS=1)
add_host_shader(post_process.frag post_process_frag)
add_host_shader(dlss_composite.comp dlss_composite_comp)
add_host_shader(game/particle_light_walk.vert particle_light_walk_vert)
add_host_shader(game/particle_effects.frag particle_effects_frag)
add_host_shader(game/particle_sort.comp particle_sort_comp)
add_host_shader(game/particle_heat.frag particle_heat_frag)
add_host_shader(game/power_lights.comp power_lights_comp)
add_host_shader(game/power_lights.frag power_lights_frag)
add_host_shader(game/sparks.comp sparks_comp)
add_host_shader(game/sparks.vert sparks_vert)
add_host_shader(game/sparks.frag sparks_frag)
add_host_shader(game/particle_debris.frag particle_debris_frag)
add_host_shader(game/water.frag water_frag)
add_host_shader(game/wet_surfaces.frag wet_surfaces_frag)
add_host_shader(game/sun_shadow_mask.frag sun_shadow_mask_frag)
add_host_shader(game/opaque_depth.frag opaque_depth_frag)
add_host_shader(game/ssr_mirror.frag ssr_mirror_frag)
add_host_shader(game/rain.frag rain_frag)
add_host_shader(game/volumetric.frag volumetric_frag)
add_host_shader(game/debris_light_walk.vert debris_light_walk_vert)
add_host_shader(game/debris_light_walk_v100.vert debris_light_walk_v100_vert)
add_host_shader(game/post_blur7.frag post_blur7_frag)
add_host_shader(game/bloom_blur7.frag bloom_blur7_frag)
add_host_shader(game/depth_haze.frag depth_haze_frag)
add_host_shader(game/motion_prep.frag motion_prep_frag)
add_host_shader(game/motion_tile_max.frag motion_tile_max_frag)
add_host_shader(game/motion_gather.frag motion_gather_frag)
add_host_shader(game/motion_composite.frag motion_composite_frag)
add_host_shader(game/copy_scaled.frag copy_scaled_frag)
add_host_shader(game/bloom_add.frag bloom_add_frag)
add_host_shader(game/tonemap.frag tonemap_frag)
add_host_shader(game/bloom_bright.frag bloom_bright_frag)
add_host_shader(game/bloom_combine.frag bloom_combine_frag)
add_host_shader(game/depth_copy.frag depth_copy_frag)
add_host_shader(game/linear_depth.frag linear_depth_frag)
add_host_shader(game/ao_blur.frag ao_blur_frag)
add_host_shader(game/ambient_occlusion.frag ambient_occlusion_frag)
add_host_shader(game/ssr_half.frag ssr_half_frag)
add_host_shader(game/ssr_quarter.frag ssr_quarter_frag)
add_host_shader(game/ssr_fill.frag ssr_fill_frag)
add_host_shader(game/ssr_blur.frag ssr_blur_frag)
add_host_shader(game/ssr_trace.frag ssr_trace_frag)
add_host_shader(game/sun_shafts.frag sun_shafts_frag)
add_host_shader(game/quarter_fog.frag quarter_fog_frag)
add_host_shader(game/scene_fog.frag scene_fog_frag)
add_host_shader(game/aa_blend.frag aa_blend_frag)
add_host_shader(game/aa_edges.frag aa_edges_frag)
add_host_shader(game/aa_weights.frag aa_weights_frag)
add_host_shader(game/final_copy.frag final_copy_frag)
add_host_shader(game/camera_motion.frag camera_motion_frag)
add_host_shader(game/half_far.frag half_far_frag)
add_host_shader(game/fill.frag fill_frag)
add_host_shader(game/mesh_u16x4.vert mesh_u16x4_vert)
add_host_shader(game/scene_copy.frag scene_copy_frag)
add_host_shader(game/exposure_meter.comp exposure_meter_comp)
add_host_shader(game/tiled_lighting.comp tiled_lighting_comp)

foreach(BPP IN ITEMS 8 16 32 64 96 128)
    add_host_shader(tiling.comp tiling_micro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=0)
    add_host_shader(tiling.comp tiling_macro_${BPP}_comp BITS_PER_PIXEL=${BPP} IS_MACRO_TILED=1)
endforeach()

list(REMOVE_DUPLICATES SHADER_FILES)
add_custom_target(host_shaders DEPENDS ${SHADER_HEADERS} SOURCES ${SHADER_FILES})
