# Reconfigures one build tree with and without a release key: JAGE_BUILD_TREE=AUTO recomputes cleanly each time,
# and an explicit JAGE_BUILD_TREE=ON with a compiled key is refused.
foreach(v SOURCE_DIR BINARY_DIR CXX C GENERATOR DEPS_DIR)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "build_tree_reconfigure.cmake: ${v} is not set")
    endif()
endforeach()
set(_key "17cb79fb2b4120f2b1ec65e4198d6e08b28e813feb01e4a400839b85e18080ce")
set(_common -S "${SOURCE_DIR}" -B "${BINARY_DIR}" -G "${GENERATOR}"
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=${CXX} -DCMAKE_C_COMPILER=${C}
    -DJAGE_SHADER_COMPILER=OFF -DJAGE_BUILD_TESTS=ON -DJAGE_CSHARP=OFF -DJAGE_PYTHON=OFF
    -DJAGE_DEPS_DIR=${DEPS_DIR})
if(DEFINED OSX_DEPLOYMENT_TARGET AND NOT "${OSX_DEPLOYMENT_TARGET}" STREQUAL "")
    list(APPEND _common "-DCMAKE_OSX_DEPLOYMENT_TARGET=${OSX_DEPLOYMENT_TARGET}")
endif()
set(_stamp "${BINARY_DIR}/engine/build/jage_build_tree.txt")
function(expect_configure want_ok want_val)
    execute_process(COMMAND ${CMAKE_COMMAND} ${_common} ${ARGN} OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    if(want_ok)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR "expected configure success, got ${_rc}:\n${_out}\n${_err}")
        endif()
        file(READ "${_stamp}" _got)
        string(STRIP "${_got}" _got)
        if(NOT _got STREQUAL "${want_val}")
            message(FATAL_ERROR "expected JAGE_BUILD_TREE=${want_val}, got '${_got}'")
        endif()
    else()
        if(_rc EQUAL 0)
            message(FATAL_ERROR "expected configure refusal, but succeeded:\n${_out}\n${_err}")
        endif()
        if(NOT "${_out}${_err}" MATCHES "${want_val}")
            message(FATAL_ERROR "configure refusal lacked '${want_val}':\n${_out}\n${_err}")
        endif()
    endif()
endfunction()

file(REMOVE_RECURSE "${BINARY_DIR}")
# 1. unkeyed configure (AUTO) -> 1
expect_configure(TRUE "1" "-DJAGE_RELEASE_PUBLIC_KEY=")
# 2. reuse same build tree with a release key (AUTO) -> 0 without error
expect_configure(TRUE "0" "-DJAGE_RELEASE_PUBLIC_KEY=${_key}")
# 3. reuse same build tree removing the key (AUTO) -> back to 1
expect_configure(TRUE "1" "-DJAGE_RELEASE_PUBLIC_KEY=")
# 4. explicit ON combined with a compiled key -> refused
expect_configure(FALSE "JAGE_BUILD_TREE cannot be ON" "-DJAGE_BUILD_TREE=ON" "-DJAGE_RELEASE_PUBLIC_KEY=${_key}")
# 5. explicit OFF without keys -> 0
expect_configure(TRUE "0" "-DJAGE_BUILD_TREE=OFF" "-DJAGE_RELEASE_PUBLIC_KEY=")
file(REMOVE_RECURSE "${BINARY_DIR}")
