# lld and llvm-objcopy, with which `jage build` links a Linux client's C# on macOS (manual 28, "Linux clients"): built from LLVM's pinned
# source, once per JAGE_DEPS_DIR, with the target jage_lld. A Linux host links with its own compiler.
if(NOT APPLE OR JAGE_IOS OR CMAKE_CROSSCOMPILING)
    return()
endif()
# the licence texts of the release, here because its source arrives only when jage_lld builds
jage_third_party_notice(NAME "LLVM (lld, llvm-objcopy)" VERSION ${JAGE_LLD_VERSION} LICENSE "Apache-2.0 WITH LLVM-exception" URL https://llvm.org
    USE "the linker of a Linux game's native C# on macOS (share/jage/lld); no game contains it" ENGINE_ONLY RUNTIME_EXCLUDE
    FILES "${CMAKE_CURRENT_LIST_DIR}/lld/LICENSE.TXT" "${CMAKE_CURRENT_LIST_DIR}/lld/ThirdPartyNotices.txt")
# a changed recipe builds into a folder of its own
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/JageLldBuild.cmake" _recipe)
string(SUBSTRING "${_recipe}" 0 8 _recipe)
set(_built "${JAGE_DEPS_DIR}/lld-${JAGE_LLD_VERSION}-${JAGE_PLATFORM_NAME}-${_recipe}")
set(_share "${JAGE_BINARY_ROOT}/share/jage/lld")
add_custom_target(jage_lld
    COMMAND ${CMAKE_COMMAND} "-DOUT=${_built}" "-DVERSION=${JAGE_LLD_VERSION}" "-DDEPS=${JAGE_DEPS_DIR}" "-DTREE=${JAGE_BINARY_ROOT}"
        "-DC_COMPILER=${CMAKE_C_COMPILER}" "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}" "-DLAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}" "-DOSX_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        -P "${CMAKE_CURRENT_LIST_DIR}/JageLldBuild.cmake"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_share}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_built}/lld" "${_built}/llvm-objcopy"
        "${CMAKE_CURRENT_LIST_DIR}/lld/LICENSE.TXT" "${CMAKE_CURRENT_LIST_DIR}/lld/ThirdPartyNotices.txt" "${_share}/"
    COMMENT "Placing lld ${JAGE_LLD_VERSION} in ${_share}" VERBATIM USES_TERMINAL)
