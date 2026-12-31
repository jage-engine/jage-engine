# DXC for macOS and Linux, which Slang calls for the dxil target (manual 07, "DXC"): built from the tag's source archives (LLVM licence), once per
# JAGE_DEPS_DIR, with the target jage_dxc. Windows takes the Windows SDK's (JageSlang.cmake).
if(WIN32)
    return()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
# the licence texts of the tag, here because its source arrives only when jage_dxc builds
jage_third_party_notice(NAME "DirectX Shader Compiler" VERSION ${JAGE_DXC_VERSION} LICENSE "NCSA" URL https://github.com/microsoft/DirectXShaderCompiler
    USE "the engine's shader compiler for Windows games (libdxcompiler)" ENGINE_ONLY RUNTIME_EXCLUDE FILES "${CMAKE_CURRENT_LIST_DIR}/dxc/LICENSE.TXT" "${CMAKE_CURRENT_LIST_DIR}/dxc/ThirdPartyNotices.txt")
set(_library "${CMAKE_SHARED_LIBRARY_PREFIX}dxcompiler${CMAKE_SHARED_LIBRARY_SUFFIX}")
# a changed recipe builds into a folder of its own
file(READ "${CMAKE_CURRENT_LIST_DIR}/JageDxcBuild.cmake" _recipe)
file(READ "${CMAKE_CURRENT_LIST_DIR}/dxc/size_queue.hpp" _queue)
string(SHA256 _recipe "${_recipe}${_queue}")
string(SUBSTRING "${_recipe}" 0 8 _recipe)
set(_built "${JAGE_DEPS_DIR}/dxc-${JAGE_DXC_VERSION}-${JAGE_PLATFORM_NAME}-${_recipe}")
# where `jage` looks, in a build tree and in an install alike
set(_share "${JAGE_BINARY_ROOT}/share/jage/dxc")
add_custom_target(jage_dxc
    COMMAND ${CMAKE_COMMAND} "-DOUT=${_built}" "-DLIBRARY=${_library}" "-DVERSION=${JAGE_DXC_VERSION}" "-DDEPS=${JAGE_DEPS_DIR}" "-DTREE=${JAGE_BINARY_ROOT}"
        "-DC_COMPILER=${CMAKE_C_COMPILER}" "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}" "-DLAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}" "-DOSX_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        -P "${CMAKE_CURRENT_LIST_DIR}/JageDxcBuild.cmake"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_share}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_built}/${_library}" "${_built}/LICENSE.TXT" "${_built}/ThirdPartyNotices.txt" "${_share}/"
    COMMENT "Placing DXC ${JAGE_DXC_VERSION} in ${_share}" VERBATIM USES_TERMINAL)
