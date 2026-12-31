# The Khronos validation layer for Android (manual 08, "Vulkan validation on a phone"): the ABI's library of the Android binaries of
# Vulkan-ValidationLayers' release for the SDK the Vulkan-Headers pin, and the repository's licence, pinned by SHA-256. Development APKs only.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_VULKAN_VALIDATION_VERSION "1.4.363.0")
set(JAGE_VULKAN_VALIDATION_SHA "b2727789f4c4d83b7149e904768bbaf54e8236ec912691730a70e22aebcba419")
set(JAGE_VULKAN_VALIDATION_LICENSE_SHA "db3010170b904cb7212ef6abd2336f316bf735060eeeca23f1a737f459cc73e4")
set(_jage_vvl_tag "vulkan-sdk-${JAGE_VULKAN_VALIDATION_VERSION}")
set(JAGE_VULKAN_VALIDATION_DIR "${JAGE_DEPS_DIR}/vulkan-validation-layers-android-${JAGE_VULKAN_VALIDATION_VERSION}")
jage_fetch_archive("Vulkan-ValidationLayers ${JAGE_VULKAN_VALIDATION_VERSION} (Android)"
    "https://github.com/KhronosGroup/Vulkan-ValidationLayers/releases/download/${_jage_vvl_tag}/android-binaries-${JAGE_VULKAN_VALIDATION_VERSION}.tar.gz"
    "${JAGE_VULKAN_VALIDATION_DIR}.tar.gz" SHA256 ${JAGE_VULKAN_VALIDATION_SHA} "${JAGE_VULKAN_VALIDATION_DIR}" "${CMAKE_ANDROID_ARCH_ABI}/libVkLayer_khronos_validation.so"
    TOP "android-binaries-${JAGE_VULKAN_VALIDATION_VERSION}")
set(JAGE_VULKAN_VALIDATION_LIBRARY "${JAGE_VULKAN_VALIDATION_DIR}/${CMAKE_ANDROID_ARCH_ABI}/libVkLayer_khronos_validation.so")
set(JAGE_VULKAN_VALIDATION_LICENSE "${JAGE_VULKAN_VALIDATION_DIR}/LICENSE.txt")
jage_record_dep_file("${JAGE_VULKAN_VALIDATION_LICENSE}" SHA256 "${JAGE_VULKAN_VALIDATION_LICENSE_SHA}")
if(NOT EXISTS "${JAGE_VULKAN_VALIDATION_LICENSE}")
    message(STATUS "Fetching Vulkan-ValidationLayers ${JAGE_VULKAN_VALIDATION_VERSION}: LICENSE.txt")
    jage_download("https://raw.githubusercontent.com/KhronosGroup/Vulkan-ValidationLayers/${_jage_vvl_tag}/LICENSE.txt" "${JAGE_VULKAN_VALIDATION_LICENSE}"
        SHA256 ${JAGE_VULKAN_VALIDATION_LICENSE_SHA} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "Vulkan-ValidationLayers ${JAGE_VULKAN_VALIDATION_VERSION} LICENSE.txt download failed: ${_st}")
    endif()
endif()

jage_third_party_notice(NAME "Vulkan-ValidationLayers (Android binaries)" VERSION ${JAGE_VULKAN_VALIDATION_VERSION}
    LICENSE "Apache-2.0; MIT, BSL-1.0 and BSD-2-Clause for files named in it"
    URL https://github.com/KhronosGroup/Vulkan-ValidationLayers USE "development APKs (lib/<abi>/libVkLayer_khronos_validation.so), never a release build"
    RUNTIME_FEATURE validation RUNTIME_PLATFORM android FILES "${JAGE_VULKAN_VALIDATION_LICENSE}")
