# The engine's default fonts: Noto Sans SC, TC, JP, KR and Thai, Noto Color Emoji (COLRv1), Noto Sans, Noto Sans Arabic and Noto Sans Hebrew, all under
# the SIL Open Font License 1.1. Fetched once into JAGE_DEPS_DIR from pinned commits and a pinned release, each file
# checked against its SHA-256; the build tree's share/jage/fonts holds copies of them (never links into _deps).
# The editor's chrome faces (Roboto, Noto Naskh Arabic) are placed into share/jage/fonts at build time without touching _deps.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/JageFontLibrary.cmake")
set(JAGE_NOTO_CJK_COMMIT "f8d157532fbfaeda587e826d4cd5b21a49186f7c")
set(JAGE_NOTO_EMOJI_COMMIT "e20cbc2bbec1926686be9f9bee7d1d2cfa1fea0e")
set(JAGE_NOTO_THAI_RELEASE "NotoSansThai-v2.002")
set(JAGE_NOTO_FONTS_COMMIT "1849072fd17c2f59a818adde39331cddbbf77bec")
set(JAGE_NOTO_LGC_COMMIT "4bc63d7ebca1faed49c6c685f380ba0abc2c1941")
set(JAGE_NOTO_ARABIC_COMMIT "9f61dc070738ed72b3c16c3fc2018d1fdeb1b891")
set(JAGE_NOTO_HEBREW_COMMIT "d2ce986faa9c149e8961c7bceddb8e376760541a")
set(JAGE_FONTS_DIR "${JAGE_DEPS_DIR}/fonts-1" CACHE INTERNAL "")

function(_jage_font_fetch url file sha256)
    jage_record_dep_file("${JAGE_FONTS_DIR}/${file}" SHA256 "${sha256}")
    if(EXISTS "${JAGE_FONTS_DIR}/${file}")
        return()
    endif()
    file(MAKE_DIRECTORY "${JAGE_FONTS_DIR}")
    message(STATUS "Fetching ${file}")
    jage_download("${url}" "${JAGE_FONTS_DIR}/${file}" SHA256 ${sha256} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "download of ${file} failed: ${_st}")
    endif()
endfunction()

set(_cjk_url "https://raw.githubusercontent.com/notofonts/noto-cjk/${JAGE_NOTO_CJK_COMMIT}")
_jage_font_fetch("${_cjk_url}/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf" "NotoSansSC-Regular.otf" faa6c9df652116dde789d351359f3d7e5d2285a2b2a1f04a2d7244df706d5ea9)
_jage_font_fetch("${_cjk_url}/Sans/SubsetOTF/TC/NotoSansTC-Regular.otf" "NotoSansTC-Regular.otf" 5bab0cb3c1cf89dde07c4a95a4054b195afbcfe784d69d75c340780712237537)
_jage_font_fetch("${_cjk_url}/Sans/SubsetOTF/JP/NotoSansJP-Regular.otf" "NotoSansJP-Regular.otf" dff723ba59d57d136764a04b9b2d03205544f7cd785a711442d6d2d085ac5073)
_jage_font_fetch("${_cjk_url}/Sans/SubsetOTF/KR/NotoSansKR-Regular.otf" "NotoSansKR-Regular.otf" 69975a0ac8472717870aefeab0a4d52739308d90856b9955313b2ad5e0148d68)
_jage_font_fetch("${_cjk_url}/Sans/LICENSE" "OFL-NotoSansCJK.txt" 6a73f9541c2de74158c0e7cf6b0a58ef774f5a780bf191f2d7ec9cc53efe2bf2)
set(_emoji_url "https://raw.githubusercontent.com/googlefonts/noto-emoji/${JAGE_NOTO_EMOJI_COMMIT}")
_jage_font_fetch("${_emoji_url}/2D/fonts/Noto-COLRv1.ttf" "Noto-COLRv1.ttf" b8e25ea68db82f9e4d0aee921f4420be2be39887bd5c893a2ad98710531f9d0c)
_jage_font_fetch("${_emoji_url}/LICENSE" "OFL-NotoEmoji.txt" 500bb1ccf43df7bbb522112f9133a52b16e1c35e809632f5d8609b179152de5b)
# the per-script faces behind Noto Sans SC: Noto Sans 2.015, Noto Sans Arabic 2.013, Noto Sans Hebrew 3.001, unhinted, each with its bold
set(_noto_url "https://raw.githubusercontent.com/notofonts/notofonts.github.io/${JAGE_NOTO_FONTS_COMMIT}/fonts")
_jage_font_fetch("${_noto_url}/NotoSans/unhinted/ttf/NotoSans-Regular.ttf" "NotoSans-Regular.ttf" f3961a9cde016d41a4879aecda1474d3a36d6bf54fa0e4643de029cc2248b0e8)
_jage_font_fetch("${_noto_url}/NotoSans/unhinted/ttf/NotoSans-Bold.ttf" "NotoSans-Bold.ttf" 87cb2d84472a7d66da659ee47b6cdb9552326e8c128245231f191b6ac72529d9)
_jage_font_fetch("${_noto_url}/NotoSansArabic/unhinted/ttf/NotoSansArabic-Regular.ttf" "NotoSansArabic-Regular.ttf" bd86ca02f087d7f3c3788ba458fb6b73744c7639ed276b8d870dba6def6c40d0)
_jage_font_fetch("${_noto_url}/NotoSansArabic/unhinted/ttf/NotoSansArabic-Bold.ttf" "NotoSansArabic-Bold.ttf" f4cb79f842a07d1bcf597879574358fb7010f73761396d1d0f2445dfedb4d2ca)
_jage_font_fetch("${_noto_url}/NotoSansHebrew/unhinted/ttf/NotoSansHebrew-Regular.ttf" "NotoSansHebrew-Regular.ttf" 04272f5600d0ec816d31d0df73b23aa8d3501ea359ebe820da31c11ffcf00853)
_jage_font_fetch("${_noto_url}/NotoSansHebrew/unhinted/ttf/NotoSansHebrew-Bold.ttf" "NotoSansHebrew-Bold.ttf" dfdb3056de1f4542b888c77a1a8a750548a802e271479f56e52152423b64dde8)
_jage_font_fetch("https://raw.githubusercontent.com/notofonts/latin-greek-cyrillic/${JAGE_NOTO_LGC_COMMIT}/OFL.txt" "OFL-NotoSans.txt" cee9892f9f0cc8fe882c9e9537ee6a89621d86ee7ceaf70b02e2b2b1c25c061a)
_jage_font_fetch("https://raw.githubusercontent.com/notofonts/arabic/${JAGE_NOTO_ARABIC_COMMIT}/OFL.txt" "OFL-NotoSansArabic.txt" a7a5a25eb188bf1cd96982030d53e23c33485c69b1044a562254226857ee13af)
_jage_font_fetch("https://raw.githubusercontent.com/notofonts/hebrew/${JAGE_NOTO_HEBREW_COMMIT}/OFL.txt" "OFL-NotoSansHebrew.txt" e08036dbb38d9e7a033a721e0ca60befde2ed9d1a8075922dbd3429093dd793b)

# a copy that appears whole under its name: the font is the probe, so it is placed after the licence
function(_jage_font_place from to)
    jage_tree_tag(_tag)
    file(COPY_FILE "${from}" "${to}.${_tag}.tmp")
    file(RENAME "${to}.${_tag}.tmp" "${to}")
endfunction()

if(NOT EXISTS "${JAGE_FONTS_DIR}/NotoSansThai-Regular.ttf")
    set(_thai_dir "${JAGE_DEPS_DIR}/${JAGE_NOTO_THAI_RELEASE}")
    jage_fetch_archive("Noto Sans Thai ${JAGE_NOTO_THAI_RELEASE}" "https://github.com/notofonts/thai/releases/download/${JAGE_NOTO_THAI_RELEASE}/${JAGE_NOTO_THAI_RELEASE}.zip" "${_thai_dir}.zip"
        SHA256 af889cc673fc714060ce5e4e088fbad32aa4c0571a19958efeaff128a22da485 "${_thai_dir}" "NotoSansThai/unhinted/ttf/NotoSansThai-Regular.ttf" FLAT)
    file(MAKE_DIRECTORY "${JAGE_FONTS_DIR}")
    _jage_font_place("${_thai_dir}/OFL.txt" "${JAGE_FONTS_DIR}/OFL-NotoSansThai.txt")
    _jage_font_place("${_thai_dir}/NotoSansThai/unhinted/ttf/NotoSansThai-Regular.ttf" "${JAGE_FONTS_DIR}/NotoSansThai-Regular.ttf")
endif()
jage_record_dep_file("${JAGE_FONTS_DIR}/OFL-NotoSansThai.txt")
jage_record_dep_file("${JAGE_FONTS_DIR}/NotoSansThai-Regular.ttf")
# what older configures left in the folder before the Thai archive moved beside fonts-1
if(EXISTS "${JAGE_FONTS_DIR}/${JAGE_NOTO_THAI_RELEASE}.zip")
    file(REMOVE "${JAGE_FONTS_DIR}/${JAGE_NOTO_THAI_RELEASE}.zip")
endif()
if(EXISTS "${JAGE_FONTS_DIR}/thai-extract")
    file(REMOVE_RECURSE "${JAGE_FONTS_DIR}/thai-extract")
endif()

set(JAGE_FETCHED_FONT_FILES
    NotoSansSC-Regular.otf NotoSansTC-Regular.otf NotoSansJP-Regular.otf NotoSansKR-Regular.otf OFL-NotoSansCJK.txt
    Noto-COLRv1.ttf OFL-NotoEmoji.txt
    OFL-NotoSansThai.txt NotoSansThai-Regular.ttf
    NotoSans-Regular.ttf NotoSans-Bold.ttf OFL-NotoSans.txt NotoSansArabic-Regular.ttf NotoSansArabic-Bold.ttf OFL-NotoSansArabic.txt
    NotoSansHebrew-Regular.ttf NotoSansHebrew-Bold.ttf OFL-NotoSansHebrew.txt
    CACHE INTERNAL "")
# the build tree's share/jage/fonts is a real directory holding copies of the fetched fonts (never links into _deps)
file(MAKE_DIRECTORY "${JAGE_BINARY_ROOT}/share/jage")
jage_font_library_link("${JAGE_BINARY_ROOT}/share/jage/fonts" "${JAGE_FONTS_DIR}" ${JAGE_FETCHED_FONT_FILES})
set(JAGE_FONT_LIBRARY_DIR "${JAGE_BINARY_ROOT}/share/jage/fonts" CACHE INTERNAL "")
# The faces of the editor's chrome and of the ui commands, Roboto and Noto Naskh Arabic, live in engine/ui/fonts with their licences.
# A build places them into the build tree's share/jage/fonts alone, leaving JAGE_DEPS_DIR read-only; the player layout leaves the Arabic face out.
set(JAGE_CHROME_FONT_FILES LICENSE-Roboto.txt Roboto-Regular.ttf OFL-NotoNaskhArabic.txt NotoNaskhArabic-Regular.ttf CACHE INTERNAL "")
set(JAGE_ENGINE_ONLY_FONT_FILES OFL-NotoNaskhArabic.txt NotoNaskhArabic-Regular.ttf CACHE INTERNAL "")
set(_chrome_outputs "")
foreach(_chrome IN LISTS JAGE_CHROME_FONT_FILES)
    add_custom_command(OUTPUT "${JAGE_BINARY_ROOT}/share/jage/fonts/${_chrome}"
        COMMAND ${CMAKE_COMMAND} "-DFROM=${JAGE_ROOT}/engine/ui/fonts/${_chrome}" "-DTO=${JAGE_BINARY_ROOT}/share/jage/fonts/${_chrome}"
            -P "${CMAKE_CURRENT_LIST_DIR}/JagePlaceFont.cmake"
        DEPENDS "${JAGE_ROOT}/engine/ui/fonts/${_chrome}" "${CMAKE_CURRENT_LIST_DIR}/JagePlaceFont.cmake" VERBATIM)
    list(APPEND _chrome_outputs "${JAGE_BINARY_ROOT}/share/jage/fonts/${_chrome}")
endforeach()
add_custom_target(jage_chrome_fonts ALL DEPENDS ${_chrome_outputs})
jage_third_party_notice(NAME "Noto Sans CJK" VERSION ${JAGE_NOTO_CJK_COMMIT} LICENSE OFL-1.1 URL https://github.com/notofonts/noto-cjk
    USE "builds that ship the default CJK fonts" RUNTIME_FILE fonts/OFL-NotoSansCJK.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoSansCJK.txt")
jage_third_party_notice(NAME "Noto Color Emoji" VERSION ${JAGE_NOTO_EMOJI_COMMIT} LICENSE OFL-1.1 URL https://github.com/googlefonts/noto-emoji
    USE "builds that ship the default emoji font" RUNTIME_FILE fonts/OFL-NotoEmoji.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoEmoji.txt")
jage_third_party_notice(NAME "Noto Sans Thai" VERSION ${JAGE_NOTO_THAI_RELEASE} LICENSE OFL-1.1 URL https://github.com/notofonts/thai
    USE "builds that ship the default Thai font" RUNTIME_FILE fonts/OFL-NotoSansThai.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoSansThai.txt")
jage_third_party_notice(NAME "Noto Sans" VERSION 2.015 LICENSE OFL-1.1 URL https://github.com/notofonts/latin-greek-cyrillic
    USE "builds that ship the default Latin, Greek and Cyrillic face" RUNTIME_FILE fonts/OFL-NotoSans.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoSans.txt")
jage_third_party_notice(NAME "Noto Sans Arabic" VERSION 2.013 LICENSE OFL-1.1 URL https://github.com/notofonts/arabic
    USE "builds that ship the default Arabic face" RUNTIME_FILE fonts/OFL-NotoSansArabic.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoSansArabic.txt")
jage_third_party_notice(NAME "Noto Sans Hebrew" VERSION 3.001 LICENSE OFL-1.1 URL https://github.com/notofonts/hebrew
    USE "builds that ship the default Hebrew face" RUNTIME_FILE fonts/OFL-NotoSansHebrew.txt
        FILES "${JAGE_FONTS_DIR}/OFL-NotoSansHebrew.txt")
jage_third_party_notice(NAME "Roboto" VERSION 2.001047 LICENSE Apache-2.0 URL https://github.com/googlefonts/roboto
    USE "the editor's chrome, the ui commands and the loading screen's status line of every build (Latin, Greek and Cyrillic faces)" FILES "${JAGE_ROOT}/engine/ui/fonts/LICENSE-Roboto.txt")
jage_third_party_notice(NAME "Noto Naskh Arabic" VERSION 2.021 LICENSE OFL-1.1 URL https://github.com/notofonts/arabic ENGINE_ONLY
    USE "the editor's chrome and the ui commands (the Arabic face)" FILES "${JAGE_ROOT}/engine/ui/fonts/OFL-NotoNaskhArabic.txt")
jage_third_party_notice(NAME "Unicode data (UCD 17, CLDR plurals, ICU thaidict.txt 79.1)" VERSION 17 LICENSE Unicode-3.0 URL https://www.unicode.org/license.txt
    USE "every build (text segmentation, bidi, plurals, number and date formats, Thai line breaking, canonical normalisation)" FILES "${JAGE_ROOT}/docs/licensing/third-party/Unicode-3.0.txt")
