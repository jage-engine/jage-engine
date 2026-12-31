# jage_gameplay_module's C++ runtime: a build that names none links the module's statically, a build that names one keeps it (manual 22, "Building").
# cmake -DJAGE_ROOT=<tree> -DWORK=<dir> -DGENERATOR=<generator> -DMAKE=<make program> -DCXX=<compiler> -P module_runtime.cmake
function(probe tag expect_shared expect_static)
    set(dir "${WORK}/${tag}")
    file(REMOVE_RECURSE "${dir}")
    execute_process(COMMAND ${CMAKE_COMMAND} -S "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/module_runtime" -B "${dir}" -G "${GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${MAKE}" "-DCMAKE_CXX_COMPILER=${CXX}"
                            "-DJAGE_ROOT=${JAGE_ROOT}" ${ARGN} OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0 OR NOT EXISTS "${dir}/runtime.txt")
        message(FATAL_ERROR "the module fixture's configure (${tag}) failed with ${rc}:\n${out}\n${err}")
    endif()
    file(READ "${dir}/runtime.txt" got)
    if(NOT got STREQUAL "shared=${expect_shared}\nstatic=${expect_static}\n")
        message(FATAL_ERROR "a build that ${tag} gives its module targets the runtimes\n${got}not shared=${expect_shared}, static=${expect_static}")
    endif()
    message(STATUS "a build that ${tag}: shared=${expect_shared}, static=${expect_static}")
endfunction()
probe("names no runtime" MultiThreaded _static-NOTFOUND)
probe("names the DLL runtime" MultiThreadedDLL MultiThreadedDLL -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL)
file(REMOVE_RECURSE "${WORK}")
