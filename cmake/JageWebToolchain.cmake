# Toolchain of the preset web-wasm (manual 01, "Web"): the pinned Emscripten's own toolchain file for wasm32.
set(JAGE_EMSCRIPTEN_VERSION "7.0.5")

# the SDK folder tools/ci/emscripten_sdk.sh prints: the cache variable, else JAGE_EMSCRIPTEN in the environment
if(NOT JAGE_EMSCRIPTEN)
    if("$ENV{JAGE_EMSCRIPTEN}" STREQUAL "")
        message(FATAL_ERROR "web-wasm needs Emscripten ${JAGE_EMSCRIPTEN_VERSION}: run tools/ci/emscripten_sdk.sh and pass the folder it prints as JAGE_EMSCRIPTEN in the environment or as -DJAGE_EMSCRIPTEN=<folder>")
    endif()
    file(TO_CMAKE_PATH "$ENV{JAGE_EMSCRIPTEN}" JAGE_EMSCRIPTEN)
    set(JAGE_EMSCRIPTEN "${JAGE_EMSCRIPTEN}" CACHE PATH "The Emscripten SDK of the web-wasm build (tools/ci/emscripten_sdk.sh)")
endif()
set(_jage_emscripten_root "${JAGE_EMSCRIPTEN}/install/emscripten")
if(NOT EXISTS "${_jage_emscripten_root}/emscripten-version.txt" OR NOT EXISTS "${_jage_emscripten_root}/cmake/Modules/Platform/Emscripten.cmake" OR NOT EXISTS "${_jage_emscripten_root}/.emscripten")
    message(FATAL_ERROR "${JAGE_EMSCRIPTEN} is no SDK of tools/ci/emscripten_sdk.sh (no install/emscripten with emscripten-version.txt, its toolchain file and .emscripten)")
endif()
file(READ "${_jage_emscripten_root}/emscripten-version.txt" _jage_emscripten_found)
string(REGEX REPLACE "[\"\r\n ]" "" _jage_emscripten_found "${_jage_emscripten_found}")
# a release build may name itself <version>-git; tools/ci/emscripten_sdk.sh pins the exact revision
if(NOT _jage_emscripten_found STREQUAL JAGE_EMSCRIPTEN_VERSION AND NOT _jage_emscripten_found STREQUAL "${JAGE_EMSCRIPTEN_VERSION}-git")
    message(FATAL_ERROR "${JAGE_EMSCRIPTEN} is Emscripten '${_jage_emscripten_found}', the build is pinned to ${JAGE_EMSCRIPTEN_VERSION} (cmake/JageWebToolchain.cmake)")
endif()
# try_compile projects read this file again without the cache
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES JAGE_EMSCRIPTEN)
# ctest runs the .js executables with the SDK's Node; Emscripten.cmake would take the first node on PATH
set(CMAKE_CROSSCOMPILING_EMULATOR "${JAGE_EMSCRIPTEN}/node/bin/node")

include("${_jage_emscripten_root}/cmake/Modules/Platform/Emscripten.cmake")
