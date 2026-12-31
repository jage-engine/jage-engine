# jage::text - Unicode bidi, Arabic shaping, RTL text pipeline, CLDR plural rules, language codes,
# placeholder parameters, number and date formats, grapheme clusters, line breaking, Thai word breaking and canonical normalisation.
add_library(jage_text STATIC
    src/unicode.cpp src/unicode_bidi_data.cpp src/arabic_shaping_data.cpp src/bidi.cpp src/rtl.cpp
    src/plural.cpp src/cldr_plural_data.cpp src/language.cpp src/parameters.cpp src/localization.cpp src/format.cpp src/cldr_format_data.cpp
    src/segmentation.cpp src/unicode_segmentation_data.cpp src/thai.cpp src/thai_dictionary_data.cpp
    src/normalization.cpp src/unicode_normalization_data.cpp src/natural.cpp)
add_library(jage::text ALIAS jage_text)
target_include_directories(jage_text PUBLIC include)
target_link_libraries(jage_text PUBLIC jage::core jage::platform PRIVATE jage::jobs)
jage_apply_warnings(jage_text)
