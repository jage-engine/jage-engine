# jage_precompiled_canvas(<target> <out dir> [TARGETS <shader target>...]): jage-shaderc writes the canvas set (manual 07).
# A relative <out dir> lies in the calling folder's build tree.
function(jage_precompiled_canvas target out_dir)
    cmake_parse_arguments(PARSE_ARGV 2 ARG "" "" "TARGETS")
    if(NOT TARGET jage-shaderc)
        message(FATAL_ERROR "jage_precompiled_canvas(${target}): the build tool jage-shaderc exists only in a build with the shader compiler (JAGE_SHADER_COMPILER) whose programs run on the build host")
    endif()
    if(ARG_TARGETS)
        set(_targets ${ARG_TARGETS})
    elseif(APPLE)
        set(_targets metal)
    elseif(WIN32)
        set(_targets dxil)
    else()
        set(_targets spirv glsl-es glsl-es-indexed)
    endif()
    set(_dxc)
    if("dxil" IN_LIST _targets AND TARGET jage_dxc)
        set(_dxc jage_dxc)
    elseif("dxil" IN_LIST _targets AND NOT JAGE_DXC_DIR)
        message(FATAL_ERROR "jage_precompiled_canvas(${target}): the dxil target needs DXC (dxcompiler.dll and dxil.dll), which this configure did not find: on a Windows host install the Windows SDK or set JAGE_DXC_DIR")
    endif()
    get_filename_component(out_dir "${out_dir}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    set(_args)
    foreach(t IN LISTS _targets)
        list(APPEND _args --target ${t})
    endforeach()
    file(GLOB_RECURSE _sources CONFIGURE_DEPENDS "${JAGE_SHADER_LIBRARY_DIR}/*.slang")
    set(_stamp "${CMAKE_CURRENT_BINARY_DIR}/${target}_canvas_set.stamp")
    # the set's copy of canvas.slang is an output too, so a set folder removed by hand is written again
    add_custom_command(OUTPUT "${_stamp}" "${out_dir}/library/ui/canvas.slang"
        COMMAND ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage-shaderc> canvas ${_args} --library "${JAGE_SHADER_LIBRARY_DIR}" --cache "${CMAKE_CURRENT_BINARY_DIR}/${target}_canvas_cache" --out "${out_dir}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_stamp}"
        DEPENDS jage-shaderc ${_dxc} ${_sources}
        COMMENT "Compiling the canvas shaders of ${target} into ${out_dir}"
        VERBATIM)
    add_custom_target(${target}_canvas_set DEPENDS "${_stamp}" "${out_dir}/library/ui/canvas.slang")
    set_property(TARGET ${target} APPEND PROPERTY JAGE_CANVAS_TARGETS ${_targets})
    add_dependencies(${target} ${target}_canvas_set)
endfunction()

# jage_start_shaders(<target>): the shaders a start of this engine asks for, compiled into share/jage/compiled-shaders of the build tree, on a
# Mac their Metal libraries into share/jage/metal (manual 07, "The shaders an engine brings"). <target> is jage: it names them itself, so the
# step runs after its link and again once jage, a shader file or a template changed. It is a target of its own: one that fails leaves jage as it is.
function(jage_start_shaders target)
    set(_out "${JAGE_BINARY_ROOT}/share/jage/compiled-shaders")
    set(_metal "${JAGE_BINARY_ROOT}/share/jage/metal")
    set(_why "")
    if(NOT JAGE_START_SHADERS)
        set(_why "it was built with JAGE_START_SHADERS=OFF, as cross, sanitizer and web builds are")
    elseif(NOT TARGET jage-shaderc OR JAGE_PROFILE STREQUAL "server")
        message(FATAL_ERROR "JAGE_START_SHADERS=ON needs a jage that runs on the build host, with the shader compiler and a renderer: JAGE_SHADER_COMPILER=ON, no cross build, no server profile")
    elseif(WIN32 AND NOT JAGE_DXC_DIR AND NOT TARGET jage_dxc)
        set(_why "the build machine had no DXC: install the Windows SDK or set JAGE_DXC_DIR")
    endif()
    file(MAKE_DIRECTORY "${_out}")
    if(NOT _why STREQUAL "")
        message(STATUS "The engine brings no shader compiled, a first start compiles them: ${_why}")
        string(REPEAT "[0-9a-f]" 16 _key)
        file(GLOB _old "${_out}/${_key}.bin")
        list(FILTER _old INCLUDE REGEX "/[0-9a-f]+[.]bin$")  # a glob on a Mac takes upper case too
        file(REMOVE ${_old} "${_out}/start.stamp" "${_out}/surfaces.stamp" "${_metal}/set.json" "${_metal}/libraries.store")
        file(CONFIGURE OUTPUT "${_out}/start.json" CONTENT [[{"format": "jage-start-shaders", "version": 1, "line": "this engine brings no shader compiled, a first start compiles them: @_why@", "target": "", "programs": 0, "libraries": 0, "compiler": "", "devices": [], "missing": "@_why@", "cure": ""}
]] @ONLY)
    else()
        set(_args --out "${_out}" --cache "${CMAKE_CURRENT_BINARY_DIR}/start_shaders_cache")
        set(_depends ${target})
        if(APPLE)
            list(APPEND _args --metal-out "${_metal}")
            if(NOT JAGE_METAL_SET STREQUAL "")
                if(NOT EXISTS "${JAGE_METAL_SET}/set.json" OR NOT EXISTS "${JAGE_METAL_SET}/libraries.store")
                    message(FATAL_ERROR "JAGE_METAL_SET=${JAGE_METAL_SET} holds no set.json with its libraries.store: it is the folder share/jage/metal of an engine package")
                endif()
                list(APPEND _args --metal-set "${JAGE_METAL_SET}")
                list(APPEND _depends "${JAGE_METAL_SET}/set.json" "${JAGE_METAL_SET}/libraries.store")
            endif()
            execute_process(COMMAND /usr/bin/xcrun metal --version RESULT_VARIABLE _no_metal OUTPUT_QUIET ERROR_QUIET)
            if(NOT _no_metal EQUAL 0 AND JAGE_METAL_SET STREQUAL "")
                message(WARNING "This Mac has no Metal toolchain, so the engine brings its shaders as text and the first start on a Mac compiles them, seconds of it. "
                                "Either run `xcodebuild -downloadComponent MetalToolchain`, or configure with -DJAGE_METAL_SET=<share/jage/metal of an engine package>.")
            endif()
        endif()
        # what a new project starts with; the templates that are ours alone are in no installed engine
        jage_private_folders("${JAGE_ROOT}" templates _private)
        file(GLOB _templates RELATIVE "${JAGE_ROOT}/templates" CONFIGURE_DEPENDS "${JAGE_ROOT}/templates/*/project.json")
        foreach(_project IN LISTS _templates)
            get_filename_component(_id "${_project}" DIRECTORY)
            if(NOT _id IN_LIST _private)
                list(APPEND _args --project "${JAGE_ROOT}/templates/${_id}")
                file(GLOB_RECURSE _files CONFIGURE_DEPENDS "${JAGE_ROOT}/templates/${_id}/*")
                list(APPEND _depends ${_files})
            endif()
        endforeach()
        file(GLOB_RECURSE _sources CONFIGURE_DEPENDS "${JAGE_SHADER_LIBRARY_DIR}/*.slang")
        set(_stamp "${_out}/start.stamp")
        add_custom_command(OUTPUT "${_stamp}"
            COMMAND ${CMAKE_COMMAND} -E env JAGE_BATCH=1 "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}" ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:${target}> start-shaders ${_args}
            COMMAND "${CMAKE_COMMAND}" -E touch "${_stamp}"
            DEPENDS ${_depends} ${_sources}
            COMMENT "Compiling the shaders of a start into ${_out}"
            VERBATIM)
        add_custom_target(jage_start_shaders ALL DEPENDS "${_stamp}")
        if(TARGET jage_csharp)
            add_dependencies(jage_start_shaders jage_csharp)  # each takes up to 3 GB: one after the other
        endif()
        foreach(_reads jage_editor_tests jage_splash_tests)  # editor.stand_ins and splash.loading read the set
            if(TARGET ${_reads})
                add_dependencies(${_reads} jage_start_shaders)
            endif()
        endforeach()
    endif()
    install(DIRECTORY "${_out}/" DESTINATION share/jage/compiled-shaders FILES_MATCHING PATTERN "*.bin" PATTERN "start.json")
    if(APPLE)
        file(MAKE_DIRECTORY "${_metal}")
        install(DIRECTORY "${_metal}/" DESTINATION share/jage/metal FILES_MATCHING PATTERN "set.json" PATTERN "libraries.store")
    endif()
    # the install says what a first start of it finds
    install(CODE "set(_start \"${_out}/start.json\")" )
    install(CODE [[
if(EXISTS "${_start}")
    file(READ "${_start}" _start)
    string(JSON _start_line GET "${_start}" line)
    message(STATUS "Shaders: ${_start_line}")
else()
    message(WARNING "The build tree holds no compiled shaders, so a first start of this install compiles them: build the target jage_start_shaders, or everything, and install again")
endif()
]])
endfunction()
