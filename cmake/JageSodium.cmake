# libsodium (ISC): ChaCha20-Poly1305, X25519, HMAC-SHA256 and the random source of the transport.
# The signed release tarball at a pinned SHA-256 (minisign key RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3),
# built from source as a static library of portable C: no assembly and no intrinsics, the same code on every platform.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_SODIUM_VERSION "1.0.22")
set(JAGE_SODIUM_SHA "adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349")
set(_jage_sodium_dir "${JAGE_DEPS_DIR}/libsodium-${JAGE_SODIUM_VERSION}")
# the release ships version.h for builds without configure (its MSVC and Zig builds use it the same way)
function(_jage_sodium_version_h tree)
    file(COPY_FILE "${tree}/builds/msvc/version.h" "${tree}/src/libsodium/include/sodium/version.h")
endfunction()
# the GitHub release asset is the same signed tarball (same SHA-256), the mirror for a failed try
jage_fetch_archive("libsodium ${JAGE_SODIUM_VERSION}"
    "https://download.libsodium.org/libsodium/releases/libsodium-${JAGE_SODIUM_VERSION}.tar.gz;https://github.com/jedisct1/libsodium/releases/download/${JAGE_SODIUM_VERSION}-RELEASE/libsodium-${JAGE_SODIUM_VERSION}.tar.gz"
    "${_jage_sodium_dir}.tar.gz" SHA256 ${JAGE_SODIUM_SHA} "${_jage_sodium_dir}" "src/libsodium/include/sodium/version.h" POST _jage_sodium_version_h)
file(GLOB_RECURSE _jage_sodium_sources "${_jage_sodium_dir}/src/libsodium/*.c")
add_library(jage_sodium STATIC ${_jage_sodium_sources})
target_include_directories(jage_sodium PUBLIC "${_jage_sodium_dir}/src/libsodium/include" PRIVATE "${_jage_sodium_dir}/src/libsodium/include/sodium")
target_compile_definitions(jage_sodium PUBLIC SODIUM_STATIC=1 PRIVATE CONFIGURED=1 NATIVE_LITTLE_ENDIAN=1 HAVE_STDINT_H=1 HAVE_INTTYPES_H=1)
if(APPLE)
    target_compile_definitions(jage_sodium PRIVATE HAVE_PTHREAD=1 HAVE_ARC4RANDOM=1 HAVE_ARC4RANDOM_BUF=1 HAVE_SYS_PARAM_H=1)
elseif(ANDROID)
    target_compile_definitions(jage_sodium PRIVATE _GNU_SOURCE=1 HAVE_PTHREAD=1 HAVE_SYS_PARAM_H=1)  # getrandom(3) is API 28; libsodium uses SYS_getrandom with /dev/urandom fallback
elseif(UNIX)
    target_compile_definitions(jage_sodium PRIVATE _GNU_SOURCE=1 HAVE_PTHREAD=1 HAVE_SYS_RANDOM_H=1 HAVE_GETRANDOM=1 HAVE_SYS_PARAM_H=1)  # getrandom(2), glibc 2.25+
endif()
if(NOT MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    target_compile_definitions(jage_sodium PRIVATE HAVE_TI_MODE=1)  # 128-bit integers for Poly1305 and X25519
endif()
if(MSVC)
    target_compile_options(jage_sodium PRIVATE /w)
else()
    target_compile_options(jage_sodium PRIVATE -w -fno-strict-aliasing -fwrapv)
endif()
if(ANDROID AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    # NDK r30's Clang follows the variables of the unrolled permutation until no memory is left, so this file has line tables alone
    set_property(SOURCE "${_jage_sodium_dir}/src/libsodium/crypto_core/keccak1600/ref/keccak1600_ref.c" APPEND PROPERTY COMPILE_OPTIONS -gline-tables-only)
endif()
if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(jage_sodium PUBLIC Threads::Threads)
endif()
add_library(jage::sodium ALIAS jage_sodium)
if(MSVC)
    target_compile_definitions(jage_sodium PRIVATE _CRT_SECURE_NO_WARNINGS=1)  # as its own MSVC projects define it
endif()
jage_third_party_notice(NAME libsodium VERSION ${JAGE_SODIUM_VERSION} LICENSE ISC URL https://libsodium.org
    USE "every build (transport encryption, signed manifests)" FILES "${_jage_sodium_dir}/LICENSE")
