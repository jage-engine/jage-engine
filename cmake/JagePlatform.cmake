# The platform descriptor (manual chapter 01, "Platform descriptor"): one configure-time description of the
# platform a build is for, filled the same way by the in-tree platforms (cmake/platforms/<name>.cmake) and by an
# external platform's jage_platform.cmake. It becomes the header jage/core/platform_descriptor.hpp (constants
# only) and the JAGE_PLATFORM_* variables CMake reads (player runtime naming, the C# runtime identifier).
#
# jage_platform_descriptor(
#     NAME <name>                      the platform's id: runtime.json, build_platform(), scopes, `jage build --platform`
#     DISPLAY_NAME <text>              the adapter's name ("macOS")
#     FAMILY desktop|mobile|console|web
#     GRAPHICS metal|d3d12|vulkan|webgpu|external   the native RHI backend
#     SHADER_TARGET <target>                a row of core/shader_targets.inc
#     [SHADER_PROFILE <profile>]       the shader profile the build compiles for (empty: the desktop rules)
#     [RUNTIME_IDENTIFIER <rid>]       the .NET runtime identifier client C# compiles for (empty: none)
#     [WINDOWED]                       the player shows a window or a display layer
#     [STORE_PATCHES_CONTENT]          content reaches the player only in the store's patch (no content updater)
#     [NAMED_VOLUMES])                 the file system qualifies absolute paths with a volume prefix (<name>:/...)
function(jage_platform_descriptor)
    cmake_parse_arguments(D "WINDOWED;STORE_PATCHES_CONTENT;NAMED_VOLUMES" "NAME;DISPLAY_NAME;FAMILY;GRAPHICS;SHADER_TARGET;SHADER_PROFILE;RUNTIME_IDENTIFIER" "" ${ARGN})
    if(D_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "jage_platform_descriptor: unknown arguments ${D_UNPARSED_ARGUMENTS}")
    endif()
    foreach(v NAME DISPLAY_NAME FAMILY GRAPHICS SHADER_TARGET)
        if(NOT D_${v})
            message(FATAL_ERROR "jage_platform_descriptor: ${v} is required")
        endif()
    endforeach()
    if(NOT D_NAME MATCHES "^[a-z][a-z0-9-]*$")
        message(FATAL_ERROR "jage_platform_descriptor: NAME ${D_NAME} is lower case letters, digits and dashes")
    endif()
    if(NOT D_FAMILY MATCHES "^(desktop|mobile|console|web)$")
        message(FATAL_ERROR "jage_platform_descriptor: FAMILY is desktop, mobile, console or web, not ${D_FAMILY}")
    endif()
    if(NOT D_GRAPHICS MATCHES "^(metal|d3d12|vulkan|webgpu|external)$")
        message(FATAL_ERROR "jage_platform_descriptor: GRAPHICS is metal, d3d12, vulkan, webgpu or external, not ${D_GRAPHICS}")
    endif()
    if(NOT "${D_SHADER_PROFILE}" MATCHES "^([a-z][a-z0-9-]*)?$")
        message(FATAL_ERROR "jage_platform_descriptor: SHADER_PROFILE is lower case letters, digits and dashes, not ${D_SHADER_PROFILE}")
    endif()
    if(NOT "${D_RUNTIME_IDENTIFIER}" MATCHES "^([a-z0-9][a-z0-9.-]*)?$")
        message(FATAL_ERROR "jage_platform_descriptor: RUNTIME_IDENTIFIER is a .NET runtime identifier (lower case letters, digits, dots and dashes), not ${D_RUNTIME_IDENTIFIER}")
    endif()
    if("${D_DISPLAY_NAME}" MATCHES "[\"\\\n]")
        message(FATAL_ERROR "jage_platform_descriptor: DISPLAY_NAME holds no quote, backslash or line break: ${D_DISPLAY_NAME}")
    endif()
    set(_target_rows "${JAGE_ROOT}/engine/core/include/jage/core/shader_targets.inc")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_target_rows}")
    file(STRINGS "${_target_rows}" _rows REGEX "^JAGE_SHADER_(TARGET|VARIANT)")
    set(_targets)
    foreach(_row IN LISTS _rows)
        string(REGEX MATCH "\"([a-z0-9-]+)\"" _name "${_row}")
        list(APPEND _targets "${CMAKE_MATCH_1}")
    endforeach()
    if(NOT D_SHADER_TARGET IN_LIST _targets)
        message(FATAL_ERROR "jage_platform_descriptor: SHADER_TARGET is one of ${_targets}, not ${D_SHADER_TARGET}")
    endif()
    if(DEFINED JAGE_PLATFORM_NAME)
        message(FATAL_ERROR "jage_platform_descriptor: one descriptor per build (already ${JAGE_PLATFORM_NAME})")
    endif()
    foreach(v NAME DISPLAY_NAME FAMILY GRAPHICS SHADER_TARGET SHADER_PROFILE RUNTIME_IDENTIFIER)
        set(JAGE_PLATFORM_${v} "${D_${v}}" PARENT_SCOPE)
    endforeach()
    set(JAGE_PLATFORM_WINDOWED ${D_WINDOWED} PARENT_SCOPE)
    set(JAGE_PLATFORM_STORE_PATCHES_CONTENT ${D_STORE_PATCHES_CONTENT} PARENT_SCOPE)
    set(JAGE_PLATFORM_NAMED_VOLUMES ${D_NAMED_VOLUMES} PARENT_SCOPE)
endfunction()

# The in-tree platform of this build when no external platform described one.
function(jage_platform_descriptor_in_tree)
    if(EMSCRIPTEN)
        include("${JAGE_ROOT}/cmake/platforms/web.cmake")
    elseif(ANDROID)
        include("${JAGE_ROOT}/cmake/platforms/android.cmake")
    elseif(JAGE_IOS)
        include("${JAGE_ROOT}/cmake/platforms/ios.cmake")
    elseif(APPLE)
        include("${JAGE_ROOT}/cmake/platforms/macos.cmake")
    elseif(WIN32)
        include("${JAGE_ROOT}/cmake/platforms/windows.cmake")
    else()
        include("${JAGE_ROOT}/cmake/platforms/linux.cmake")
    endif()
    foreach(v NAME DISPLAY_NAME FAMILY GRAPHICS SHADER_TARGET SHADER_PROFILE RUNTIME_IDENTIFIER WINDOWED STORE_PATCHES_CONTENT NAMED_VOLUMES)
        set(JAGE_PLATFORM_${v} "${JAGE_PLATFORM_${v}}" PARENT_SCOPE)
    endforeach()
endfunction()

# The target's machine word for CMake: one CMAKE_OSX_ARCHITECTURES entry wins over the processor, the host's outside a cross build.
# Several entries are refused: the engine's package identity names one machine word.
function(jage_platform_arch out_arch out_rid out_error processor osx_architectures)
    list(LENGTH osx_architectures _n)
    set(${out_error} "" PARENT_SCOPE)
    if(_n GREATER 1)
        set(${out_error} "CMAKE_OSX_ARCHITECTURES names ${_n} architectures (${osx_architectures}): engine.json, the package identity and its install check name one machine word, so configure one build per architecture" PARENT_SCOPE)
        set(${out_arch} unknown PARENT_SCOPE)
        set(${out_rid} x64 PARENT_SCOPE)
        return()
    elseif(_n EQUAL 1)
        set(processor "${osx_architectures}")
    endif()
    if(processor MATCHES "^(arm64|arm64e|aarch64|ARM64)$")
        set(${out_arch} arm64 PARENT_SCOPE)
        set(${out_rid} arm64 PARENT_SCOPE)
    elseif(processor MATCHES "^(armv7|armv7-a|armv7a|armeabi-v7a|arm)$")
        set(${out_arch} armv7 PARENT_SCOPE)
        set(${out_rid} arm PARENT_SCOPE)
    elseif(processor MATCHES "^(x86_64|x86_64h|AMD64|amd64|x64)$")
        set(${out_arch} x86_64 PARENT_SCOPE)
        set(${out_rid} x64 PARENT_SCOPE)
    elseif(processor MATCHES "^(wasm32|wasm)$")
        set(${out_arch} wasm32 PARENT_SCOPE)
        set(${out_rid} wasm PARENT_SCOPE)
    else()
        set(${out_arch} unknown PARENT_SCOPE)
        set(${out_rid} x64 PARENT_SCOPE)
    endif()
endfunction()
# Emscripten's toolchain file names the processor x86; the machine word of its output is wasm32
if(EMSCRIPTEN)
    jage_platform_arch(JAGE_PLATFORM_ARCH JAGE_PLATFORM_RID_ARCH _jage_arch_error "wasm32" "")
else()
    jage_platform_arch(JAGE_PLATFORM_ARCH JAGE_PLATFORM_RID_ARCH _jage_arch_error "${CMAKE_SYSTEM_PROCESSOR}" "${CMAKE_OSX_ARCHITECTURES}")
endif()
if(_jage_arch_error AND NOT CMAKE_SCRIPT_MODE_FILE)
    message(FATAL_ERROR "${_jage_arch_error}")
endif()

# Writes the header once the descriptor is known (called from the top-level CMakeLists).
function(jage_platform_descriptor_write)
    foreach(f WINDOWED STORE_PATCHES_CONTENT NAMED_VOLUMES)
        if(JAGE_PLATFORM_${f})
            set(_${f} true)
        else()
            set(_${f} false)
        endif()
    endforeach()
    if(JAGE_EXTERNAL_PLATFORM_NAME)
        set(_external true)
    else()
        set(_external false)
    endif()
    set(_out "${JAGE_BINARY_ROOT}/generated/platform/jage/core/platform_descriptor.hpp")
    file(CONFIGURE OUTPUT "${_out}" CONTENT "#pragma once
#include <string_view>

// Generated by cmake/JagePlatform.cmake from the build's platform descriptor (manual 01, \"Platform descriptor\").
namespace jage::core::platform_descriptor {
inline constexpr std::string_view kName = \"${JAGE_PLATFORM_NAME}\";
inline constexpr std::string_view kDisplayName = \"${JAGE_PLATFORM_DISPLAY_NAME}\";
inline constexpr std::string_view kFamily = \"${JAGE_PLATFORM_FAMILY}\";
inline constexpr std::string_view kGraphics = \"${JAGE_PLATFORM_GRAPHICS}\";
inline constexpr std::string_view kShaderTarget = \"${JAGE_PLATFORM_SHADER_TARGET}\";
inline constexpr std::string_view kShaderProfile = \"${JAGE_PLATFORM_SHADER_PROFILE}\";
inline constexpr std::string_view kRuntimeIdentifier = \"${JAGE_PLATFORM_RUNTIME_IDENTIFIER}\";
#if defined(__aarch64__) || defined(_M_ARM64)
inline constexpr std::string_view kArch = \"arm64\";
inline constexpr std::string_view kBuildPlatform = \"${JAGE_PLATFORM_NAME}-arm64\";
#elif defined(__arm__) || defined(_M_ARM)
inline constexpr std::string_view kArch = \"armv7\";
inline constexpr std::string_view kBuildPlatform = \"${JAGE_PLATFORM_NAME}-armv7\";
#elif defined(__x86_64__) || defined(_M_X64)
inline constexpr std::string_view kArch = \"x86_64\";
inline constexpr std::string_view kBuildPlatform = \"${JAGE_PLATFORM_NAME}-x86_64\";
#elif defined(__wasm32__)
inline constexpr std::string_view kArch = \"wasm32\";
inline constexpr std::string_view kBuildPlatform = \"${JAGE_PLATFORM_NAME}-wasm32\";
#else
inline constexpr std::string_view kArch = \"unknown\";
inline constexpr std::string_view kBuildPlatform = \"${JAGE_PLATFORM_NAME}-unknown\";
#endif
inline constexpr bool kWindowed = ${_WINDOWED};
inline constexpr bool kStorePatchesContent = ${_STORE_PATCHES_CONTENT};
inline constexpr bool kNamedVolumes = ${_NAMED_VOLUMES};
inline constexpr bool kExternal = ${_external};
}  // namespace jage::core::platform_descriptor
")
    message(STATUS "JAGE platform: ${JAGE_PLATFORM_NAME} (${JAGE_PLATFORM_FAMILY}, ${JAGE_PLATFORM_GRAPHICS}, ${JAGE_PLATFORM_SHADER_TARGET})")
endfunction()
