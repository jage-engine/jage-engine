# shaders.precompile_missing_entry: `jage shader-precompile` reports a request whose entry the
# file does not declare as a clear error naming file, entry, stage and the requesting call site, exits
# non-zero, and still compiles the valid request next to it.
foreach(v JAGE SHADER_LIBRARY WORK_DIR)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "precompile_missing_entry.cmake: ${v} is not set")
    endif()
endforeach()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(T "\t")
set(flat "lib:rhi/flat.slang")
set(rhi "lib:rhi")
file(WRITE "${WORK_DIR}/missing.txt"
    "jage-shader-request:1${T}${flat}${T}vsNoSuchEntry${T}vertex${T}spirv${T}${T}0${T}1${T}${T}${rhi}${T}material_passes.cpp:136\n"
    "jage-shader-request:1${T}${flat}${T}vsMain${T}vertex${T}spirv${T}${T}0${T}1${T}${T}${rhi}${T}\n")
set(ENV{JAGE_SHADER_LIBRARY} "${SHADER_LIBRARY}")
execute_process(COMMAND ${JAGE} shader-precompile ${WORK_DIR}/missing.txt --cache ${WORK_DIR}/cache
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
message(STATUS "precompile output:\n${out}${err}")
if(rc EQUAL 0)
    message(FATAL_ERROR "shader-precompile exited 0 for a request whose entry does not exist")
endif()
foreach(needle "FAIL" "entry point 'vsNoSuchEntry' (vertex) does not exist in flat.slang" "requested by material_passes.cpp:136" "1 compiled" "1 failed")
    string(FIND "${out}" "${needle}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "shader-precompile output lacks '${needle}'")
    endif()
endforeach()
