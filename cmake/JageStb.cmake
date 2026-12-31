# stb_vorbis (public domain) is the Vorbis decoder dependency (audio: codec decoders are
# dependencies, the mixer is own code). Pinned to one commit of nothings/stb with its SHA-256.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_STB_COMMIT "78770d85c4d94787a56c7859017da963bc4f3439")
set(JAGE_STB_VORBIS_SHA "7399fe71d37b84148b6a6742f4116313bd47492824e949ce7f3cdcc8cee13693")
set(_jage_stb_dir "${JAGE_DEPS_DIR}/stb-${JAGE_STB_COMMIT}")
jage_record_dep_file("${_jage_stb_dir}/stb_vorbis.c" SHA256 "${JAGE_STB_VORBIS_SHA}")
if(NOT EXISTS "${_jage_stb_dir}/stb_vorbis.c")
    file(MAKE_DIRECTORY "${_jage_stb_dir}")
    message(STATUS "Fetching stb_vorbis.c at ${JAGE_STB_COMMIT}")
    jage_download("https://raw.githubusercontent.com/nothings/stb/${JAGE_STB_COMMIT}/stb_vorbis.c" "${_jage_stb_dir}/stb_vorbis.c" SHA256 ${JAGE_STB_VORBIS_SHA} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "stb_vorbis download failed: ${_st}")
    endif()
endif()
set(JAGE_STB_DIR "${_jage_stb_dir}")
jage_third_party_notice(NAME stb_vorbis VERSION ${JAGE_STB_COMMIT} LICENSE "MIT or public domain" URL https://github.com/nothings/stb
    USE "every build with audio" FILES "${_jage_stb_dir}/stb_vorbis.c" FROM "This software is available under 2 licenses")
