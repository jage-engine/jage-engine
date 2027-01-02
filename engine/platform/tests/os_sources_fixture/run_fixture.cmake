# ctest platform.os_sources: configures the engine as an external platform that replaces the OS sources, and builds
# and runs its check against jage::platform.
include("${SOURCE_DIR}/cmake/JageTestJobs.cmake")
set(_args -S "${SOURCE_DIR}" -B "${BINARY_DIR}" -G "${GENERATOR}" "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}" "-DCMAKE_CXX_COMPILER=${CXX}" "-DCMAKE_C_COMPILER=${C}"
    "-DJAGE_PLATFORM_DIR=${FIXTURE_DIR}" "-DJAGE_DEPS_DIR=${DEPS_DIR}"
    -DJAGE_SHADER_COMPILER=OFF -DJAGE_BUILD_TESTS=OFF -DJAGE_PROFILE=game -DJAGE_WERROR=ON "-DJAGE_EXCEPTIONS=${EXCEPTIONS}" "-DJAGE_VERSION=${VERSION}")
if(OSX_DEPLOYMENT_TARGET)
    list(APPEND _args "-DCMAKE_OSX_DEPLOYMENT_TARGET=${OSX_DEPLOYMENT_TARGET}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" ${_args} OUTPUT_VARIABLE _out ERROR_VARIABLE _out RESULT_VARIABLE _code)
if(NOT _code EQUAL 0)
    message(FATAL_ERROR "the configure failed:\n${_out}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${BINARY_DIR}" --target jage_os_sources_check OUTPUT_VARIABLE _out ERROR_VARIABLE _out RESULT_VARIABLE _code)
if(NOT _code EQUAL 0)
    message(FATAL_ERROR "the build failed:\n${_out}")
endif()
set(_folder "${BINARY_DIR}/os-sources-check")
file(REMOVE_RECURSE "${_folder}")
execute_process(COMMAND "${BINARY_DIR}/external-platform/jage_os_sources_check" "${_folder}" RESULT_VARIABLE _code)
file(REMOVE_RECURSE "${_folder}")
if(NOT _code EQUAL 0)
    message(FATAL_ERROR "the check failed: ${_code}")
endif()
