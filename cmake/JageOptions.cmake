# Build profiles: one binary per platform, five profiles.
# The profile selects which subsystems link into the jage executable; every
# subsystem is still compiled and tested in every configuration.
set(JAGE_PROFILE "editor" CACHE STRING "Build profile: editor, game, server, host or bake")
set_property(CACHE JAGE_PROFILE PROPERTY STRINGS editor game server host bake)
if(NOT JAGE_PROFILE MATCHES "^(editor|game|server|host|bake)$")
    message(FATAL_ERROR "JAGE_PROFILE must be one of editor, game, server, host, bake (got '${JAGE_PROFILE}')")
endif()

# As a subproject, dependencies go to the outermost project's tree, never into the engine checkout; JAGE_DEPS_DIR in the environment wins (the macOS CI jobs' folder, tools/ci/ccache.sh --github).
if(NOT "$ENV{JAGE_DEPS_DIR}" STREQUAL "")
    set(JAGE_DEFAULT_DEPS_DIR "$ENV{JAGE_DEPS_DIR}")
elseif(PROJECT_IS_TOP_LEVEL)
    set(JAGE_DEFAULT_DEPS_DIR "${JAGE_ROOT}/build/_deps")
else()
    set(JAGE_DEFAULT_DEPS_DIR "${CMAKE_SOURCE_DIR}/build/_deps")
endif()
set(JAGE_DEPS_DIR "${JAGE_DEFAULT_DEPS_DIR}" CACHE PATH "Downloaded dependencies, shared by every preset")

option(JAGE_BUILD_TESTS "Configure the engine's own test suites and CLI tests" ${PROJECT_IS_TOP_LEVEL})

option(JAGE_RENDERER_TEST_METAL_VALIDATION "Run drawing tests under Metal's shader validation layer" ON)
function(jage_metal_validation_env out api_when_off)
    if(JAGE_RENDERER_TEST_METAL_VALIDATION)
        set(${out} "MTL_DEBUG_LAYER=1;MTL_SHADER_VALIDATION=1" PARENT_SCOPE)
    else()
        set(${out} "MTL_DEBUG_LAYER=${api_when_off};MTL_SHADER_VALIDATION=0" PARENT_SCOPE)
    endif()
endfunction()
jage_metal_validation_env(_jage_metal_validation_env 0)
jage_metal_validation_env(_jage_drawing_metal_validation_env 1)

# Arm's astcenc in the asset build (manual 10, "ASTC"): a game, server or cross build leaves it out and keeps JAGE's own decoder.
if(CMAKE_CROSSCOMPILING OR JAGE_PROFILE MATCHES "^(game|server)$")
    set(_jage_astc_default OFF)
else()
    set(_jage_astc_default ON)
endif()
option(JAGE_ASTC_ENCODER "Link Arm's ASTC encoder into the asset build (OFF: ASTC decodes, encoding is refused)" ${_jage_astc_default})
# The shader pipeline with Slang. OFF builds it cache-only: `shaders::compile` serves
# precompiled derivation-cache entries and records misses, for targets that cannot run Slang (console
# builds through JAGE_PLATFORM_DIR, manual chapter 07 "Cache-only builds").
option(JAGE_SHADER_COMPILER "Build the shader pipeline with Slang (OFF: cache-only)" ON)
# C++ exceptions and RTTI on JAGE targets. OFF compiles every JAGE target with -fno-exceptions -fno-rtti
# (presets macos-noexcept and linux-noexcept); the engine builds and its tests pass in both modes.
option(JAGE_EXCEPTIONS "Build JAGE targets with C++ exceptions and RTTI (OFF: -fno-exceptions -fno-rtti)" ON)
# An engine whose images and whose games run on older Linux systems (manual 28, "Linux clients"), configured in the image of tools/ci/steam-runtime:
# libstdc++ is linked into every image and the player runtime carries the C library's link files for the games' C#.
option(JAGE_LINUX_PORTABLE "Build the Linux engine and its players for the Steam Runtime's C library" OFF)
if(JAGE_LINUX_PORTABLE)
    add_link_options(-static-libstdc++)
endif()
option(JAGE_WERROR "Treat warnings as errors (on in CI)" OFF)
set(JAGE_SANITIZER "" CACHE STRING "Sanitizer: empty, address, thread or undefined; address,undefined for JAGE_FUZZ")
set_property(CACHE JAGE_SANITIZER PROPERTY STRINGS "" address thread undefined "address,undefined")
# The shaders a start asks for, compiled at build time by the jage just linked (manual 07, "The shaders an engine brings"): it runs on the build host,
# and a sanitizer's would take minutes for it.
if(CMAKE_CROSSCOMPILING OR NOT JAGE_SHADER_COMPILER OR JAGE_PROFILE STREQUAL "server" OR NOT JAGE_SANITIZER STREQUAL "")
    set(_jage_start_default OFF)
else()
    set(_jage_start_default ON)
endif()
option(JAGE_START_SHADERS "Compile the shaders a start of the engine asks for into share/jage of the build tree" ${_jage_start_default})
set(JAGE_METAL_SET "" CACHE PATH "share/jage/metal of an engine package: its Metal libraries answer where this Mac has no Metal toolchain")
# The libFuzzer executables of tools/fuzz (manual 01, "Fuzz tests"): Clang on Linux with JAGE_SANITIZER address,undefined, preset linux-fuzz.
option(JAGE_FUZZ "Build the libFuzzer harnesses of tools/fuzz (Clang on Linux)" OFF)
option(JAGE_ANNOTATE_OVERLAY "Compile development annotation overlay into player" ON)

# Deterministic builds: the engine tree maps to . top-level and to jage/ as a subproject.
if(PROJECT_IS_TOP_LEVEL)
    set(JAGE_PATH_MAP_TARGET ".")
else()
    set(JAGE_PATH_MAP_TARGET "jage")
endif()
add_compile_definitions(JAGE_PROFILE_${JAGE_PROFILE}=1 JAGE_PROFILE_NAME="${JAGE_PROFILE}")
# ccache's CCACHE_BASEDIR hands the compiler source paths relative to the build directory: both forms map alike. The sources generated into the
# build directory (the third-party notices) map to their path below it, which is the form ccache hands over, so a build with the cache and one without
# give the same object; the longest matching prefix wins, so this beats the source tree's map when the build directory is below it.
file(RELATIVE_PATH _jage_root_rel "${CMAKE_BINARY_DIR}" "${JAGE_ROOT}")
string(REGEX REPLACE "/$" "" _jage_root_rel "${_jage_root_rel}")
file(RELATIVE_PATH _jage_deps_rel "${CMAKE_BINARY_DIR}" "${JAGE_DEPS_DIR}")
string(REGEX REPLACE "/$" "" _jage_deps_rel "${_jage_deps_rel}")
if(DEFINED JAGE_SOURCE_PREFIX)
    set(_jage_map_target "${JAGE_SOURCE_PREFIX}")
elseif(PROJECT_IS_TOP_LEVEL)
    set(_jage_map_target "")
else()
    set(_jage_map_target "jage/")
endif()
# The MSVC-style drivers (cl, clang-cl) stamp objects and images unless /Brepro is set; clang-cl
# takes the GCC-style path map only through /clang:, and cl maps source paths with /pathmap.
if(MSVC)
    add_compile_options(/Brepro)
    add_link_options(/Brepro)
    # an image names its PDB by file name only, never the build machine's folder (manual 28, "Deterministic by construction")
    add_link_options(/PDBALTPATH:%_PDB%)
    # CMAKE_MSVC_RUNTIME_LIBRARY, the presets' static runtime, reaches fetched dependencies that declare an older CMake minimum
    set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
    # the main thread gets the 8 MB stack macOS and Linux give it (Windows defaults to 1 MB, which the
    # SVG depth tests overflow under ASan); the job-system workers set their own size, platform::kJobWorkerStackBytes = 8 MiB on every platform
    add_link_options(/STACK:8388608)
    # link.exe would write an .ilk beside every Debug and RelWithDebInfo image; lld-link writes none
    include(JageIncrementalLink)
    jage_link_without_incremental()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # the longest matching prefix wins, so dependencies read deps/ wherever JAGE_DEPS_DIR is
        add_compile_options(/clang:-ffile-prefix-map=${JAGE_ROOT}/=${_jage_map_target} /clang:-ffile-prefix-map=${_jage_root_rel}/=${_jage_map_target} /clang:-ffile-prefix-map=${JAGE_DEPS_DIR}/=deps/ /clang:-ffile-prefix-map=${_jage_deps_rel}/=deps/ /clang:-ffile-prefix-map=${CMAKE_BINARY_DIR}/=)
        # an object's debug records name no folder either: it is compiled in a fixed `.`, and its command line stays out
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/clang:-fdebug-compilation-dir=.;-gno-codeview-command-line>")
    else()
        # cl needs /experimental:deterministic for /pathmap and matches native backslash paths
        file(TO_NATIVE_PATH "${JAGE_ROOT}" _jage_root_native)
        file(TO_NATIVE_PATH "${JAGE_DEPS_DIR}" _jage_deps_native)
        add_compile_options(/experimental:deterministic /pathmap:${_jage_deps_native}=deps /pathmap:${_jage_root_native}=${JAGE_PATH_MAP_TARGET})
    endif()
    # lld-link names a relative path in a PDB below this folder, not below the build's, and hashes the PDB into the image; link.exe has no such option
    if(CMAKE_LINKER MATCHES "[Ll][Ll][Dd]-[Ll][Ii][Nn][Kk]")
        add_link_options("/PDBSOURCEPATH:C:\\jage")
    endif()
    # The C runtime's fopen, getenv and friends are used with checked sizes; the *_s variants
    # are not portable, so the deprecation warning (C4996) is off.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # the longest matching prefix wins: Opus's assertions name their files, as deps/ wherever JAGE_DEPS_DIR is
    # the compilation directory is a fixed `.`, a placeholder for reproducibility: linked outputs carry no debug info (-Wl,-S)
    add_compile_options(-ffile-prefix-map=${JAGE_ROOT}/=${_jage_map_target} -ffile-prefix-map=${_jage_root_rel}/=${_jage_map_target} -ffile-prefix-map=${JAGE_DEPS_DIR}/=deps/ -ffile-prefix-map=${_jage_deps_rel}/=deps/ -ffile-prefix-map=${CMAKE_BINARY_DIR}/= -fno-record-command-line -fdebug-compilation-dir=.)
    # a fuzz and a thread sanitizer build keep their debug information, so a report names files and lines
    if(NOT JAGE_FUZZ AND NOT JAGE_SANITIZER STREQUAL "thread")
        add_link_options(-Wl,-S)
    endif()
endif()

# Deterministic static archives on macOS: Apple's ar and ranlib write the current time into the
# archive unless ZERO_AR_DATE is set (proven by tools/gates/double_build.sh).
if(APPLE)
    foreach(lang C CXX)
        set(CMAKE_${lang}_ARCHIVE_CREATE "ZERO_AR_DATE=1 <CMAKE_AR> qc <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(CMAKE_${lang}_ARCHIVE_APPEND "ZERO_AR_DATE=1 <CMAKE_AR> q <TARGET> <LINK_FLAGS> <OBJECTS>")
        set(CMAKE_${lang}_ARCHIVE_FINISH "ZERO_AR_DATE=1 <CMAKE_RANLIB> <TARGET>")
    endforeach()
    # selector stubs branch through the one _objc_msgSend stub: Apple's ld gave the fast ones a GOT slot in thread order
    add_link_options(-Wl,-objc_stubs_small)
endif()
