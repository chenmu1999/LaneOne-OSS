function(laneone_text_shader target file symbol)
    set(input "${PROJECT_SOURCE_DIR}/shaders/${file}")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/generated/${symbol}.hpp")
    add_custom_command(OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${input}" "-DOUTPUT=${output}"
                "-DSYMBOL=${symbol}" -DMODE=text -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Embed.cmake"
        DEPENDS "${input}" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Embed.cmake"
        VERBATIM)
    target_sources(${target} PRIVATE "${output}")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
endfunction()

function(laneone_compute_shader target name)
    find_program(LANEONE_GLSLANG NAMES glslangValidator glslang)
    find_program(LANEONE_GLSLC NAMES glslc)
    if(LANEONE_GLSLANG)
        set(compiler "${LANEONE_GLSLANG}" -V --target-env vulkan1.0)
    elseif(LANEONE_GLSLC)
        set(compiler "${LANEONE_GLSLC}" --target-env=vulkan1.0)
    else()
        message(FATAL_ERROR "Install glslang-tools or glslc to compile LaneOne shaders")
    endif()
    set(dir "${PROJECT_SOURCE_DIR}/shaders")
    set(input "${dir}/${name}.comp")
    set(binary "${CMAKE_CURRENT_BINARY_DIR}/generated/${name}.spv")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/generated/${name}_spv.hpp")
    add_custom_command(OUTPUT "${output}"
        BYPRODUCTS "${binary}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
        COMMAND ${compiler} "-I${dir}" -o "${binary}" "${input}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${binary}" "-DOUTPUT=${output}"
                "-DSYMBOL=${name}_spv" -DMODE=spv -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Embed.cmake"
        DEPENDS "${input}" "${dir}/block.glsl" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Embed.cmake"
        VERBATIM)
    target_sources(${target} PRIVATE "${output}")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
endfunction()
