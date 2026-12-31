# libopus (BSD-3-Clause), the stream codec dependency (music and voice derive to Opus
# streams). Built from the release tarball at a pinned SHA-256 with its own CMake; no programs, tests or shared library.
include_guard(GLOBAL)  # assets and audio both include it
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_OPUS_VERSION "1.6.1")
set(JAGE_OPUS_SHA "6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1")  # SHA256SUMS.txt of downloads.xiph.org/releases/opus, which equals the hash of the download
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_STACK_PROTECTOR OFF CACHE BOOL "" FORCE)
# Derivations are byte-identical on every machine: fixed point, no float API (its analysis is float), no intrinsics: integer maths only.
set(OPUS_FIXED_POINT ON CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API OFF CACHE BOOL "" FORCE)
set(OPUS_DISABLE_INTRINSICS ON CACHE BOOL "" FORCE)
set(_jage_opus_dir "${JAGE_DEPS_DIR}/opus-${JAGE_OPUS_VERSION}")
# downloads.xiph.org redirects to ftp.osuosl.org, so the second URL is the MacPorts distfile mirror, the same bytes on another host
jage_fetch_archive("Opus ${JAGE_OPUS_VERSION}"
    "https://downloads.xiph.org/releases/opus/opus-${JAGE_OPUS_VERSION}.tar.gz;https://distfiles.macports.org/libopus/opus-${JAGE_OPUS_VERSION}.tar.gz"
    "${_jage_opus_dir}.tar.gz" SHA256 ${JAGE_OPUS_SHA} "${_jage_opus_dir}" "include/opus.h")
# a 32-bit target compiles a copy whose celt/arch.h takes the exact 64-bit multiplies too, so it derives the bytes a 64-bit one does
set(_jage_opus_src "${_jage_opus_dir}")
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(_jage_opus_src "${JAGE_BINARY_ROOT}/_deps/opus-${JAGE_OPUS_VERSION}-int64")
    if(NOT EXISTS "${_jage_opus_src}/int64.stamp")
        file(REMOVE_RECURSE "${_jage_opus_src}")
        file(COPY "${_jage_opus_dir}/" DESTINATION "${_jage_opus_src}")
        file(READ "${_jage_opus_src}/celt/arch.h" _jage_opus_arch)
        string(REPLACE "#if defined(__x86_64__) || defined(__LP64__) || defined(_WIN64) || defined (__mips)\n#define OPUS_FAST_INT64 1" "#if 1\n#define OPUS_FAST_INT64 1" _jage_opus_arch32 "${_jage_opus_arch}")
        if(_jage_opus_arch32 STREQUAL _jage_opus_arch)
            message(FATAL_ERROR "Opus ${JAGE_OPUS_VERSION}: celt/arch.h no longer chooses OPUS_FAST_INT64 as cmake/JageOpus.cmake expects")
        endif()
        file(WRITE "${_jage_opus_src}/celt/arch.h" "${_jage_opus_arch32}")
        file(WRITE "${_jage_opus_src}/int64.stamp" "")
    endif()
endif()
# out of `all` and of the install: opus builds as the dependency it is, and its headers and archive stay out of an installed engine
add_subdirectory("${_jage_opus_src}" "${JAGE_BINARY_ROOT}/_deps/opus-build" EXCLUDE_FROM_ALL)
if(MSVC AND NOT CMAKE_MSVC_RUNTIME_LIBRARY STREQUAL "")
    # opus pins its own runtime (the DLL one unless OPUS_STATIC_RUNTIME): it takes the engine's
    set_target_properties(opus PROPERTIES MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")
endif()
if(TARGET opus)
    target_compile_options(opus PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-w>)
    # cl warns C4293 on the arm of VSHR32 that a constant negative shift never takes (opus_multistream_encoder.c)
    target_compile_options(opus PRIVATE $<$<C_COMPILER_ID:MSVC>:/wd4293>)
    get_target_property(_opus_inc opus INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(opus PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_opus_inc}")
endif()
jage_third_party_notice(NAME Opus VERSION v${JAGE_OPUS_VERSION} LICENSE BSD-3-Clause URL https://github.com/xiph/opus
    USE "every build with audio" FILES "${_jage_opus_dir}/COPYING")
