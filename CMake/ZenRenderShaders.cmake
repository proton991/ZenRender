# Compile the stock shaders and optional application source directories into one module tree.
# Pass output_dir to RenderDevice. Building the library itself does not require a shader compiler.
function(zen_render_compile_shaders target output_dir)
    find_program(GLSL_VALIDATOR glslangValidator REQUIRED HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/Bin32")
    cmake_path(ABSOLUTE_PATH output_dir BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
    _zen_render_shader_variants("" "${target}" "${output_dir}" ${ARGN})
endfunction()

function(_zen_render_compile_module source output environment)
    get_filename_component(directory "${output}" DIRECTORY)
    file(MAKE_DIRECTORY "${directory}")
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${GLSL_VALIDATOR}" --target-env "${environment}" -V ${ARGN} "${source}" -o "${output}"
                "-I${ZenRender_SHADER_DIR}" "-I${ZenRender_INCLUDE_DIR}"
                "-I$<JOIN:$<TARGET_PROPERTY:ZenRHI::Core,INTERFACE_INCLUDE_DIRECTORIES>,;-I>"
                --depfile "${output}.d"
        DEPENDS "${source}"
        DEPFILE "${output}.d"
        COMMAND_EXPAND_LISTS VERBATIM)
endfunction()

# The library's private variant manifest and the consumer's build rules must agree.
# Use a single enumeration for both, including the combined GPU/stream/micromap cases.
function(_zen_render_shader_variants manifest target output_dir)
    set(binaries)
    set(sources)
    set(reorder_files "")
    set(stream_files "")
    set(micromap_files "")
    foreach(root IN ITEMS "${ZenRender_SHADER_DIR}" ${ARGN})
        cmake_path(ABSOLUTE_PATH root NORMALIZE)
        file(GLOB_RECURSE modules CONFIGURE_DEPENDS RELATIVE "${root}"
            "${root}/*.frag" "${root}/*.vert" "${root}/*.geom" "${root}/*.comp"
            "${root}/*.rgen" "${root}/*.rmiss" "${root}/*.rchit" "${root}/*.rahit" "${root}/*.rcall")
        foreach(module IN LISTS modules)
            set(source "${root}/${module}")
            list(APPEND sources "${source}")
            file(READ "${source}" glsl)
            get_filename_component(filename "${module}" NAME)
            set(environment spirv1.3)
            if(filename MATCHES "^ray_query_micromap_.*[.]comp$|[.](rgen|rmiss|rchit|rahit|rcall)$")
                set(environment spirv1.4)
            endif()
            set(variants base)
            if(filename MATCHES "[.](rgen|rchit)$" AND glsl MATCHES "ray_pipeline[.]glsl")
                list(APPEND variants ser_nv ser_ext)
                string(APPEND reorder_files "    \"${module}.spv\",\n")
            endif()
            if(glsl MATCHES "include \"forward_material[.]glsl\"")
                list(APPEND variants gpu)
            endif()
            # The final bounce reads the segments emitted by the earlier bounces.
            # Give it its own reflected access before enumerating stream and micromap variants.
            if(glsl MATCHES "include \"world_cache_shade[.]glsl\"")
                list(APPEND variants final)
            endif()
            set(micromap OFF)
            if(glsl MATCHES "GL_EXT_ray_query" AND NOT glsl MATCHES "gl_EnableOpacityMicromapEXT")
                set(micromap ON)
            endif()
            if(micromap OR (filename MATCHES "[.]rchit$" AND glsl MATCHES "hybrid_hit[.]glsl"))
                foreach(base_variant ${variants})
                    list(APPEND variants "${base_variant}_stream")
                endforeach()
            endif()
            if(filename MATCHES "^hybrid_trace(_noguide)?_field(_young)?[.]comp$")
                list(APPEND variants world32 world64)
            endif()
            if(filename MATCHES "^gi_denoise_temporal(_validation)?(_antilag)?(_bicubic)?[.]comp$")
                list(APPEND variants seed32 seed64)
            endif()
            foreach(variant IN LISTS variants)
                set(definitions)
                string(REGEX REPLACE "_stream$" "" base "${variant}")
                set(path "${module}")
                if(NOT base STREQUAL "base")
                    string(APPEND path ".${base}")
                endif()
                if(base MATCHES "^seed")
                    list(APPEND definitions -DDENOISE_WEIGHTED_SEED=1)
                elseif(base MATCHES "^world")
                    list(APPEND definitions -DHYBRID_FIELD_WORLD_CACHE=1)
                elseif(base MATCHES "^ser_(nv|ext)$")
                    string(TOUPPER "${CMAKE_MATCH_1}" vendor)
                    list(APPEND definitions "-DZEN_INVOCATION_REORDER_${vendor}=1")
                elseif(base STREQUAL "final")
                    list(APPEND definitions -DWORLD_CACHE_FINAL=1)
                elseif(base STREQUAL "gpu")
                    list(APPEND definitions -DGPU_FORWARD_DRAW=1)
                endif()
                if(base MATCHES "64$")
                    list(APPEND definitions -DGI_CACHE_KEY64=1)
                endif()
                if(variant MATCHES "_stream$")
                    string(APPEND stream_files "    \"${path}.spv\",\n")
                    string(APPEND path ".stream")
                    list(APPEND definitions -DHYBRID_HIT_STREAM=1)
                endif()
                if(target)
                    _zen_render_compile_module("${source}" "${output_dir}/${path}.spv" "${environment}" ${definitions})
                    list(APPEND binaries "${output_dir}/${path}.spv")
                endif()
                if(micromap)
                    string(APPEND micromap_files "    \"${path}.spv\",\n")
                    if(target)
                        _zen_render_compile_module("${source}" "${output_dir}/${path}.omm.spv" spirv1.4
                            -DZEN_OPACITY_MICROMAP=1 ${definitions})
                        list(APPEND binaries "${output_dir}/${path}.omm.spv")
                    endif()
                endif()
            endforeach()
        endforeach()
    endforeach()

    # Stage source contents determine which variants exist. Includes are tracked by depfiles.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${sources})
    if(target)
        add_custom_target("${target}" DEPENDS ${binaries} SOURCES ${sources})
    else()
        file(GENERATE OUTPUT "${manifest}" CONTENT
"#pragma once
#include <string_view>
namespace zen::rc
{
inline constexpr std::string_view kOpacityMicromapShaderFiles[] = {
${micromap_files}};
inline constexpr std::string_view kHitStreamShaderFiles[] = {
${stream_files}};
inline constexpr std::string_view kInvocationReorderShaderFiles[] = {
${reorder_files}};
} // namespace zen::rc
")
    endif()
endfunction()
