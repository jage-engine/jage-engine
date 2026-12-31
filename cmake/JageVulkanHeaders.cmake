# Vulkan-Headers of the Khronos Group (Apache-2.0 OR MIT), the header-only dependency of the Vulkan device (manual 08, "Vulkan").
# The tag is the Vulkan SDK release whose SPIRV-Cross engine/shaders pins, so the tree carries one SDK version.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_VULKAN_HEADERS_TAG "vulkan-sdk-1.4.363.0")
set(JAGE_VULKAN_HEADERS_SHA "4a078be12bef21cfebc09d878b77a63cff9d68f899254a0b00d0e37ef73e7f7e")
set(_jage_vulkan_headers_dir "${JAGE_DEPS_DIR}/vulkan-headers-${JAGE_VULKAN_HEADERS_TAG}")
jage_fetch_archive("Vulkan-Headers ${JAGE_VULKAN_HEADERS_TAG}" "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/${JAGE_VULKAN_HEADERS_TAG}.tar.gz"
    "${_jage_vulkan_headers_dir}.tar.gz" SHA256 ${JAGE_VULKAN_HEADERS_SHA} "${_jage_vulkan_headers_dir}" "include/vulkan/vulkan_core.h"
    TOP "Vulkan-Headers-${JAGE_VULKAN_HEADERS_TAG}")
set(JAGE_VULKAN_HEADERS_INCLUDE "${_jage_vulkan_headers_dir}/include")
jage_third_party_notice(NAME Vulkan-Headers VERSION ${JAGE_VULKAN_HEADERS_TAG} LICENSE "Apache-2.0 OR MIT" URL https://github.com/KhronosGroup/Vulkan-Headers
    USE "Linux and Android builds (the Vulkan device)" FILES "${_jage_vulkan_headers_dir}/LICENSE.md" "${_jage_vulkan_headers_dir}/LICENSES/Apache-2.0.txt" "${_jage_vulkan_headers_dir}/LICENSES/MIT.txt")
