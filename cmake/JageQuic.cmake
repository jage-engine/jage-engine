# QUIC for WebTransport: ngtcp2 (MIT) with picotls (MIT) as its TLS 1.3 stack, crypto from picotls's
# minicrypto (cifra and micro-ecc, no OpenSSL) and libsodium. Both pinned with SHA-256 and built from source as static libraries.
# ngtcp2's picotls crypto backend names the OpenSSL backend's algorithms; engine/net/src/quic/shim gives its own on libsodium.
# Include directories are plain -I: searched before every -isystem and system directory, so a Homebrew copy in /usr/local/include cannot shadow the pins.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_NGTCP2_VERSION "1.25.0")
set(JAGE_NGTCP2_SHA "1c0843076528a87b65e9a9d455100941f4cb65d44f96c5da6ae56df146043955")
set(JAGE_PICOTLS_COMMIT "7bf08d49fbb72bd2b9f989747c2b260f928c11fc")
set(JAGE_PICOTLS_SHA "0d7501e32f96dc14cdddd2de170d6cba9fe027efa7685ba474098c52f188f29e")

set(_jage_picotls_dir "${JAGE_DEPS_DIR}/picotls-${JAGE_PICOTLS_COMMIT}")
jage_fetch_archive("picotls ${JAGE_PICOTLS_COMMIT}" "https://github.com/h2o/picotls/archive/${JAGE_PICOTLS_COMMIT}.tar.gz" "${_jage_picotls_dir}.tar.gz"
                   SHA256 ${JAGE_PICOTLS_SHA} "${_jage_picotls_dir}" "lib/picotls.c")
set(_jage_ngtcp2_dir "${JAGE_DEPS_DIR}/ngtcp2-${JAGE_NGTCP2_VERSION}")
jage_fetch_archive("ngtcp2 ${JAGE_NGTCP2_VERSION}" "https://github.com/ngtcp2/ngtcp2/releases/download/v${JAGE_NGTCP2_VERSION}/ngtcp2-${JAGE_NGTCP2_VERSION}.tar.gz" "${_jage_ngtcp2_dir}.tar.gz"
                   SHA256 ${JAGE_NGTCP2_SHA} "${_jage_ngtcp2_dir}" "lib/ngtcp2_conn.c")

# picotls: the core and minicrypto (the file lists of its own CMakeLists.txt)
set(_p "${_jage_picotls_dir}")
add_library(jage_picotls STATIC
    ${_p}/lib/picotls.c ${_p}/lib/pembase64.c ${_p}/lib/hpke.c
    ${_p}/lib/cifra.c ${_p}/lib/cifra/x25519.c ${_p}/lib/cifra/chacha20.c ${_p}/lib/cifra/aes128.c ${_p}/lib/cifra/aes256.c ${_p}/lib/cifra/random.c
    ${_p}/lib/minicrypto-pem.c ${_p}/lib/uecc.c ${_p}/lib/asn1.c ${_p}/lib/ffx.c
    ${_p}/deps/micro-ecc/uECC.c ${_p}/deps/cifra/src/aes.c ${_p}/deps/cifra/src/blockwise.c ${_p}/deps/cifra/src/chacha20.c ${_p}/deps/cifra/src/chash.c
    ${_p}/deps/cifra/src/curve25519.c ${_p}/deps/cifra/src/drbg.c ${_p}/deps/cifra/src/hmac.c ${_p}/deps/cifra/src/gcm.c ${_p}/deps/cifra/src/gf128.c
    ${_p}/deps/cifra/src/modes.c ${_p}/deps/cifra/src/poly1305.c ${_p}/deps/cifra/src/sha256.c ${_p}/deps/cifra/src/sha512.c)
target_include_directories(jage_picotls PUBLIC "${_p}/include" "${_p}/deps/micro-ecc" PRIVATE "${_p}/deps/cifra/src/ext" "${_p}/deps/cifra/src")
# its log keeps the state of each call site in plain globals, which every thread with a connection reads and writes
target_compile_definitions(jage_picotls PUBLIC PTLS_HAVE_LOG=0)
if(WIN32)
    target_sources(jage_picotls PRIVATE "${_p}/picotlsvs/picotls/wintimeofday.c")
    target_include_directories(jage_picotls PUBLIC "${_p}/picotlsvs/picotls")
    # NOMINMAX: picotls.h includes Winsock2.h, whose min and max macros would break std::min and std::max in its users
    target_compile_definitions(jage_picotls PUBLIC _WINDOWS=1 WIN32=1 NOMINMAX=1)
    target_link_libraries(jage_picotls PUBLIC bcrypt ws2_32)
endif()

# ngtcp2 and its picotls crypto backend
set(_n "${_jage_ngtcp2_dir}")
file(GLOB _jage_ngtcp2_sources "${_n}/lib/*.c")
add_library(jage_ngtcp2 STATIC ${_jage_ngtcp2_sources} ${_n}/crypto/shared.c ${_n}/crypto/picotls/picotls.c "${JAGE_ROOT}/engine/net/src/quic/shim/ciphers.cpp")
# the shim directory comes first: its picotls/openssl.h names ours, so ngtcp2's backend never reaches OpenSSL
target_include_directories(jage_ngtcp2 BEFORE PRIVATE "${JAGE_ROOT}/engine/net/src/quic/shim")
target_include_directories(jage_ngtcp2 PUBLIC "${_n}/lib/includes" "${_n}/crypto/includes" PRIVATE "${_n}/lib" "${_n}/crypto" "${_p}/deps/cifra/src")
target_compile_definitions(jage_ngtcp2 PUBLIC NGTCP2_STATICLIB=1)
# the byte order and address headers are what the C library has, asked at configure time, so an external platform gets its own
# (Windows takes ngtcp2's own WIN32 branch); compiled only, never linked, so a cross toolchain answers too; _GNU_SOURCE goes with
# be64toh, which glibc declares only under it
# a big-endian C library converts nothing: ngtcp2 reads its byte order from WORDS_BIGENDIAN, which CMake knows per compiler
if(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
    target_compile_definitions(jage_ngtcp2 PRIVATE WORDS_BIGENDIAN=1)
endif()
if(NOT WIN32)
    include(CheckIncludeFile)
    include(CheckSymbolExists)
    set(_jage_quic_try_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    set(_jage_quic_headers)
    foreach(_h arpa/inet.h netinet/in.h endian.h sys/endian.h byteswap.h)
        string(MAKE_C_IDENTIFIER "JAGE_QUIC_HAVE_${_h}" _v)
        string(TOUPPER "${_v}" _v)
        check_include_file("${_h}" ${_v})
        if(${_v})
            string(REPLACE "JAGE_QUIC_" "" _d "${_v}")
            target_compile_definitions(jage_ngtcp2 PRIVATE ${_d}=1)
            list(APPEND _jage_quic_headers "${_h}")
        endif()
    endforeach()
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE=1)
    list(FILTER _jage_quic_headers INCLUDE REGEX "endian")
    if(_jage_quic_headers)
        check_symbol_exists(be64toh "${_jage_quic_headers}" JAGE_QUIC_HAVE_DECL_BE64TOH)
    endif()
    if(JAGE_QUIC_HAVE_BYTESWAP_H)
        check_symbol_exists(bswap_64 "byteswap.h" JAGE_QUIC_HAVE_DECL_BSWAP_64)
    endif()
    unset(CMAKE_REQUIRED_DEFINITIONS)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_jage_quic_try_type}")
    if(JAGE_QUIC_HAVE_DECL_BE64TOH)
        target_compile_definitions(jage_ngtcp2 PRIVATE HAVE_DECL_BE64TOH=1 _GNU_SOURCE=1)
    endif()
    if(JAGE_QUIC_HAVE_DECL_BSWAP_64)
        target_compile_definitions(jage_ngtcp2 PRIVATE HAVE_DECL_BSWAP_64=1)
    endif()
endif()
target_link_libraries(jage_ngtcp2 PUBLIC jage_picotls jage_sodium)
foreach(_t jage_picotls jage_ngtcp2)
    if(MSVC)
        target_compile_options(${_t} PRIVATE /w)
    else()
        target_compile_options(${_t} PRIVATE -w)
    endif()
endforeach()
# cifra's bitops.h passes a uint32_t* to _BitScanReverse's unsigned long* under _WINDOWS: clang treats that as an error in C
# by default and -w does not lower it (cl.exe only warns, C4057, which /w silences). Its caller, OCB, is not built.
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_options(jage_picotls PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wno-incompatible-pointer-types>)
endif()
# cifra calls its hash functions through cf_chash's void* typed pointers by design, which UBSan's function check rejects
if(JAGE_SANITIZER MATCHES "undefined" AND NOT MSVC)
    target_compile_options(jage_picotls PRIVATE $<$<COMPILE_LANGUAGE:C>:-fno-sanitize=function>)
endif()
# ngtcp2's ngtcp2_max and ngtcp2_min are C11 _Generic, which cl.exe compiles only with /std:c11
set_target_properties(jage_picotls jage_ngtcp2 PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
# picotls.h's inline functions use C compound literals, an error by default for cl.exe in C++ (C4576) that /w leaves on
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(jage_ngtcp2 PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/wd4576>)
endif()
# picotls.h defines PTLS_BUILD_ASSERT_EXPR only for __GNUC__ but uses it for every clang; clang-cl has no __GNUC__
if(MSVC AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    foreach(_t jage_picotls jage_ngtcp2)
        target_compile_options(${_t} PRIVATE "$<$<COMPILE_LANGUAGE:C>:/FI${JAGE_ROOT}/engine/net/src/quic/shim/clang_cl_picotls.h>")
    endforeach()
endif()
jage_third_party_notice(NAME ngtcp2 VERSION ${JAGE_NGTCP2_VERSION} LICENSE MIT URL https://github.com/ngtcp2/ngtcp2
    USE "every build (WebTransport)" FILES "${_jage_ngtcp2_dir}/COPYING")
jage_third_party_notice(NAME picotls VERSION ${JAGE_PICOTLS_COMMIT} LICENSE MIT URL https://github.com/h2o/picotls
    USE "every build (WebTransport)" FILES "${_jage_picotls_dir}/include/picotls.h" HEADER)
