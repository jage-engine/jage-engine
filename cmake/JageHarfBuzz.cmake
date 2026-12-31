# HarfBuzz subsetter (Old MIT licence), the build-time font subsetting dependency (2026-11-28, manual 28).
# Fetched from the release archive at a pinned SHA-256 and compiled as a static library linked into the jage tool only,
# never into jage-player or a shipped runtime (ENGINE_ONLY notice).
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_HARFBUZZ_VERSION "15.2.0")
set(JAGE_HARFBUZZ_SHA "e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb")
set(_jage_harfbuzz_dir "${JAGE_DEPS_DIR}/harfbuzz-${JAGE_HARFBUZZ_VERSION}")
jage_fetch_archive("HarfBuzz ${JAGE_HARFBUZZ_VERSION}"
    "https://github.com/harfbuzz/harfbuzz/releases/download/${JAGE_HARFBUZZ_VERSION}/harfbuzz-${JAGE_HARFBUZZ_VERSION}.tar.xz"
    "${_jage_harfbuzz_dir}.tar.xz" SHA256 ${JAGE_HARFBUZZ_SHA} "${_jage_harfbuzz_dir}" "src/hb-subset.h")

add_library(jage_harfbuzz_subset STATIC EXCLUDE_FROM_ALL
    "${_jage_harfbuzz_dir}/src/harfbuzz-subset.cc")
target_include_directories(jage_harfbuzz_subset SYSTEM PUBLIC "${_jage_harfbuzz_dir}/src")
target_compile_definitions(jage_harfbuzz_subset PRIVATE
    HB_NO_PRAGMA_GCC_DIAGNOSTIC_ERROR
    HB_NO_BUFFER_SERIALIZE
    HB_NO_BUFFER_MESSAGE
    HB_NO_BUFFER_VERIFY
    HB_NO_DRAW
    HB_NO_PAINT)
if(MSVC)
    target_compile_options(jage_harfbuzz_subset PRIVATE /w /bigobj)
    target_compile_definitions(jage_harfbuzz_subset PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(jage_harfbuzz_subset PRIVATE -w -fno-exceptions -fno-rtti)
endif()
if(MSVC AND NOT JAGE_SANITIZER STREQUAL "")
    set_target_properties(jage_harfbuzz_subset PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
endif()

jage_third_party_notice(NAME HarfBuzz VERSION ${JAGE_HARFBUZZ_VERSION} LICENSE MIT URL https://github.com/harfbuzz/harfbuzz
    USE "jage build tool (build-time font subsetting, never shipped in games)" ENGINE_ONLY FILES "${_jage_harfbuzz_dir}/COPYING")
