# The ARCore SDK for Android (manual 40, "The ARCore backend"): the C header and the licence of the arcore-android-sdk release and the
# com.google.ar:core AAR of Google's Maven repository (native libraries, classes, resources, manifest), pinned by SHA-256. The header on every
# platform (the host tests the backend over it), the rest on Android only.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
# the backend is Android's own, and the tests of its conversions read the header on every host; no other build needs the SDK
if(NOT ANDROID AND NOT JAGE_BUILD_TESTS)
    return()
endif()
set(JAGE_ARCORE_VERSION "1.57.0")
set(JAGE_ARCORE_HEADER_SHA "0dfc2ae3f70acaca7b1fa28e9303a2ce8f1212836809f21306e9226a4d383b50")
set(JAGE_ARCORE_LICENSE_SHA "b67f54fb536b298fee009ff59d26e344e4e720640e9e5666c1f9da5ed7c261cd")
set(JAGE_ARCORE_AAR_SHA "df53bb8ea8e3a9f32e256b91909959d60b2e4c60d8fcc56b905b4c3e926f5c72")
set(_jage_arcore_sdk "${JAGE_DEPS_DIR}/arcore-sdk-${JAGE_ARCORE_VERSION}")
set(_jage_arcore_raw "https://raw.githubusercontent.com/google-ar/arcore-android-sdk/${JAGE_ARCORE_VERSION}")
jage_record_dep_file("${_jage_arcore_sdk}/include/arcore_c_api.h" SHA256 "${JAGE_ARCORE_HEADER_SHA}")
if(NOT EXISTS "${_jage_arcore_sdk}/include/arcore_c_api.h")
    message(STATUS "Fetching ARCore SDK ${JAGE_ARCORE_VERSION}: arcore_c_api.h")
    jage_download("${_jage_arcore_raw}/libraries/include/arcore_c_api.h" "${_jage_arcore_sdk}/include/arcore_c_api.h" SHA256 ${JAGE_ARCORE_HEADER_SHA} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "ARCore SDK ${JAGE_ARCORE_VERSION} arcore_c_api.h download failed: ${_st}")
    endif()
endif()
set(JAGE_ARCORE_INCLUDE "${_jage_arcore_sdk}/include")
if(NOT ANDROID)
    return()
endif()
jage_record_dep_file("${_jage_arcore_sdk}/LICENSE" SHA256 "${JAGE_ARCORE_LICENSE_SHA}")
if(NOT EXISTS "${_jage_arcore_sdk}/LICENSE")
    message(STATUS "Fetching ARCore SDK ${JAGE_ARCORE_VERSION}: LICENSE")
    jage_download("${_jage_arcore_raw}/LICENSE" "${_jage_arcore_sdk}/LICENSE" SHA256 ${JAGE_ARCORE_LICENSE_SHA} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "ARCore SDK ${JAGE_ARCORE_VERSION} LICENSE download failed: ${_st}")
    endif()
endif()
set(JAGE_ARCORE_AAR_DIR "${JAGE_DEPS_DIR}/arcore-aar-${JAGE_ARCORE_VERSION}")
jage_fetch_archive("ARCore AAR ${JAGE_ARCORE_VERSION}" "https://dl.google.com/dl/android/maven2/com/google/ar/core/${JAGE_ARCORE_VERSION}/core-${JAGE_ARCORE_VERSION}.aar"
    "${JAGE_ARCORE_AAR_DIR}.aar" SHA256 ${JAGE_ARCORE_AAR_SHA} "${JAGE_ARCORE_AAR_DIR}" "jni/${CMAKE_ANDROID_ARCH_ABI}/libarcore_sdk_c.so" FLAT)
set(JAGE_ARCORE_LICENSE "${_jage_arcore_sdk}/LICENSE")

# what `jage build` writes into an AR app's manifest comes from the AAR's own manifest; a release that changes it stops the configure
file(READ "${JAGE_ARCORE_AAR_DIR}/AndroidManifest.xml" _jage_arcore_manifest)
string(REGEX MATCH "com\\.google\\.ar\\.core\\.min_apk_version\"[ \n\r\t]*android:value=\"([0-9]+)\"" _jage_arcore_min "${_jage_arcore_manifest}")
set(JAGE_ARCORE_MIN_APK_VERSION "${CMAKE_MATCH_1}")
foreach(_jage_arcore_want "com.google.ar.core.InstallActivity" "<package android:name=\"com.google.ar.core\" />" "<package android:name=\"com.android.vending\" />"
        "com.google.android.play.core.install.BIND_INSTALL_SERVICE" "android:theme=\"@android:style/Theme.Material.Light.Dialog.Alert\"")
    string(FIND "${_jage_arcore_manifest}" "${_jage_arcore_want}" _jage_arcore_at)
    if(_jage_arcore_at LESS 0 OR JAGE_ARCORE_MIN_APK_VERSION STREQUAL "")
        message(FATAL_ERROR "the ARCore AAR ${JAGE_ARCORE_VERSION}'s manifest lacks ${_jage_arcore_want} or the min_apk_version: android::arcore_manifest in engine/build/src/android.cpp writes what 1.57.0 declares (manual 28, \"ARCore\")")
    endif()
endforeach()

# the sentence Google's terms want inside the app, as the AR report prints it
file(STRINGS "${JAGE_ROOT}/engine/ar/include/jage/ar/ar.hpp" _notice REGEX "kArCoreNotice = \"")
string(REGEX MATCH "\"(.+)\"" _notice "${_notice}")
set(_notice "${CMAKE_MATCH_1}")
if(NOT _notice)
    message(FATAL_ERROR "ar.hpp has no kArCoreNotice")
endif()
jage_third_party_notice(NAME "ARCore SDK for Android" VERSION ${JAGE_ARCORE_VERSION} LICENSE "ARCore Additional Terms of Service (header, AAR); Apache-2.0 and others (dependencies)"
    URL https://github.com/google-ar/arcore-android-sdk USE "Android apps with player.android_ar (augmented reality through ARCore)"
    ON_SCREEN "${_notice}"
    RUNTIME_FEATURE arcore RUNTIME_PLATFORM android FILES "${JAGE_ARCORE_LICENSE}")
