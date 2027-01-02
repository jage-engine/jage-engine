# jage::build - build, pack and patch (manual chapter 28): packs.json, the pack format and its mount, the signed
# manifest, `jage build`, the chunk-delta patch estimator and the SteamPipe scripts.
# jage::build_keys: the signature and the trusted key, which a server links without the builder's renderer;
# targets with JAGE_NO_BUILD_TREE ON (installed jage, shipped stand-ins) get the JAGE_BUILD_TREE=0 copy
foreach(_jage_bk_variant default shipped)
    add_library(jage_build_keys_${_jage_bk_variant} STATIC src/keys.cpp src/player_key.cpp)
    target_include_directories(jage_build_keys_${_jage_bk_variant} PUBLIC include)
    target_link_libraries(jage_build_keys_${_jage_bk_variant} PUBLIC jage::core jage::platform PRIVATE jage_sodium)
    jage_apply_warnings(jage_build_keys_${_jage_bk_variant})
endforeach()
add_library(jage_build_keys INTERFACE)
add_library(jage::build_keys ALIAS jage_build_keys)
target_include_directories(jage_build_keys INTERFACE include)
target_link_libraries(jage_build_keys INTERFACE
    $<IF:$<BOOL:$<TARGET_PROPERTY:JAGE_NO_BUILD_TREE>>,jage_build_keys_shipped,jage_build_keys_default>)
# jage::packages: export and engine packages, the feeds a user reads, the access file and the engine update, without the builder (manual 28, "Export packages");
# jage, the editor and other tools link it, a player the manifest and package pins
add_library(jage_packages_obj OBJECT src/zip.cpp src/package_manifest.cpp src/engine_name.cpp src/export_package.cpp src/player_list.cpp src/engine_package.cpp src/engine_parts.cpp src/part_fetch.cpp src/feed_client.cpp src/engine_update.cpp)
target_sources(jage_packages_obj PRIVATE src/module_pins.cpp)
target_include_directories(jage_packages_obj PUBLIC include)
target_link_libraries(jage_packages_obj PUBLIC jage::core jage::platform jage::assets PRIVATE jage::codesign jage::jobs)
jage_apply_warnings(jage_packages_obj)
add_library(jage_packages STATIC $<TARGET_OBJECTS:jage_packages_obj>)
add_library(jage::packages ALIAS jage_packages)
target_include_directories(jage_packages PUBLIC include)
target_link_libraries(jage_packages PUBLIC jage::core jage::platform jage::assets jage::build_keys PRIVATE jage::codesign)
# bundletool, a part of the Android module the store bundle runs through the JDK (manual 28, "Android store bundle")
jage_third_party_notice(NAME bundletool VERSION 1.18.3 LICENSE Apache-2.0 URL https://github.com/google/bundletool
    USE "jage build tool (Android store bundles, run through the JDK, never linked into or shipped with a game)" ENGINE_ONLY FILES "${JAGE_ROOT}/docs/licensing/third-party/bundletool-LICENSE.txt")
# jage::codesign: the operating systems' code signatures through the vendors' tools, with a dry run (manual 28, "Platform signatures"); tool code, no player links it
add_library(jage_codesign STATIC src/codesign/codesign.cpp src/codesign/apple.cpp src/codesign/windows.cpp src/codesign/android.cpp)
add_library(jage::codesign ALIAS jage_codesign)
target_include_directories(jage_codesign PUBLIC include)
target_link_libraries(jage_codesign PUBLIC jage::core jage::platform)
jage_apply_warnings(jage_codesign)
if(WIN32)
    # Authenticode verification through the system's trust API (WinVerifyTrust, CryptQueryObject)
    target_sources(jage_codesign PRIVATE src/codesign/windows_verify.cpp)
    target_link_libraries(jage_codesign PRIVATE wintrust crypt32)
endif()
add_library(jage_build STATIC src/load_blocks.cpp src/pack.cpp src/packs.cpp src/build.cpp src/bake_steps.cpp src/editor_packages.cpp src/editor_keys.cpp src/package_steps.cpp src/video_encode.cpp src/engine_mark.cpp src/program_identity.cpp src/release_key.cpp src/notices.cpp src/shader_census.cpp src/parked_files.cpp src/shared_shaders.cpp src/material_variants.cpp src/textures_by_path.cpp src/glyph_stage.cpp src/sprite_stage.cpp src/start_reads.cpp src/patch.cpp src/steam.cpp src/publish.cpp src/native.cpp src/native_libraries.cpp src/bindiff.cpp src/app.cpp
    src/exporter.cpp src/storage_checks.cpp src/build_commands.cpp src/build_talk.cpp src/export_lookup.cpp src/runtime_files.cpp src/exporter_plugin.cpp src/run_tool.cpp src/platform_module.cpp src/devices.cpp)
# Use the assembly names the pinned .NET reference pack exposes to the C# compiler.
set(_editor_references "")
if(JAGE_CSHARP)
    file(GLOB _editor_dlls "${JAGE_DOTNET_HOME}/packs/Microsoft.NETCore.App.Ref/${JAGE_DOTNET_RUNTIME_VERSION}/ref/net10.0/*.dll")
    if(NOT _editor_dlls)
        message(FATAL_ERROR "The .NET SDK lacks the ${JAGE_DOTNET_RUNTIME_VERSION} reference pack for editor packages")
    endif()
    foreach(_dll IN LISTS _editor_dlls)
        get_filename_component(_name "${_dll}" NAME_WLE)
        string(APPEND _editor_references "\"${_name}\",\n")
    endforeach()
endif()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/dotnet_references.inc" CONTENT "@_editor_references@" @ONLY)
set_source_files_properties(src/editor_packages.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}")

# the linker of a Linux client's C# on macOS, built by the target jage_lld (manual 28, "Linux clients")
set(JAGE_LLD_VERSION "23.1.8")
if(JAGE_CSHARP AND JAGE_CSHARP_AOT AND NOT JAGE_PROFILE STREQUAL "server")
    include("${JAGE_ROOT}/cmake/JageLld.cmake")
endif()
set_source_files_properties(src/exporters/linux.cpp PROPERTIES COMPILE_DEFINITIONS "JAGE_LLD_VERSION_TEXT=\"${JAGE_LLD_VERSION}\"")
# the exporters of `jage build` (manual 28, "Exporters"): every platform-specific step of the build lives in its folder
target_sources(jage_build PRIVATE src/exporters/builtin.cpp src/exporters/web.cpp src/web_commands.cpp src/exporters/windows.cpp src/exporters/windows_runtime.cpp src/exporters/linux.cpp src/exporters/desktop_launch.cpp src/elf_needs.cpp
    src/exporters/macos/exporter.cpp src/exporters/macos/bundle.cpp src/exporters/macos/seal.cpp src/exporters/macos/metal_library.cpp src/start_set.cpp
    src/exporters/android/exporter.cpp src/exporters/android/apk.cpp src/exporters/android/apk_tree.cpp src/exporters/android/bundle.cpp src/exporters/android/tool_pins.cpp
    src/exporters/ios/exporter.cpp src/exporters/ios/plist.cpp src/exporters/ios/launch_assets.cpp src/exporters/ios/signing.cpp src/exporters/ios/deploy.cpp)
# an external platform's exporter (JAGE_PLATFORM_DIR, jage_external_platform EXPORTER_SOURCES), registered by its own source
if(JAGE_EXTERNAL_PLATFORM_EXPORTER_SOURCES)
    target_sources(jage_build PRIVATE ${JAGE_EXTERNAL_PLATFORM_EXPORTER_SOURCES})
    target_include_directories(jage_build PRIVATE ${JAGE_EXTERNAL_PLATFORM_INCLUDE_DIRECTORIES})
    target_compile_definitions(jage_build PRIVATE ${JAGE_EXTERNAL_PLATFORM_COMPILE_DEFINITIONS})
endif()
add_library(jage::build ALIAS jage_build)
# the Java shell of an Android client (one template for every kiosk and AR setting, the callback, speech, share and haptics classes), compiled into the build tool as text; jage build turns it into classes.dex
file(READ "${JAGE_ROOT}/engine/build/android/JageActivity.java" JAGE_ANDROID_SHELL_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/kiosk/JageDeviceAdminReceiver.java" JAGE_ANDROID_ADMIN_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/kiosk/JageBootReceiver.java" JAGE_ANDROID_BOOT_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/kiosk/device_admin.xml" JAGE_ANDROID_ADMIN_XML)
file(READ "${JAGE_ROOT}/engine/build/android/JageSpeech.java" JAGE_ANDROID_SPEECH_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/JageShare.java" JAGE_ANDROID_SHARE_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/JageShareProvider.java" JAGE_ANDROID_SHARE_PROVIDER_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/JageHaptics.java" JAGE_ANDROID_HAPTICS_SOURCE)
file(READ "${JAGE_ROOT}/engine/build/android/JageCallback.java" JAGE_ANDROID_CALLBACK_SOURCE)
configure_file("${JAGE_ROOT}/engine/build/android/shell_source.cpp.in" "${JAGE_BINARY_ROOT}/engine/build/android_shell_source.cpp" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${JAGE_ROOT}/engine/build/android/JageActivity.java" "${JAGE_ROOT}/engine/build/android/JageSpeech.java"
    "${JAGE_ROOT}/engine/build/android/JageShare.java" "${JAGE_ROOT}/engine/build/android/JageShareProvider.java" "${JAGE_ROOT}/engine/build/android/JageHaptics.java"
    "${JAGE_ROOT}/engine/build/android/JageCallback.java")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${JAGE_ROOT}/engine/build/android/kiosk/JageDeviceAdminReceiver.java"
    "${JAGE_ROOT}/engine/build/android/kiosk/JageBootReceiver.java" "${JAGE_ROOT}/engine/build/android/kiosk/device_admin.xml")
target_sources(jage_build PRIVATE "${JAGE_BINARY_ROOT}/engine/build/android_shell_source.cpp")
target_include_directories(jage_build PUBLIC include)
target_link_libraries(jage_build PRIVATE jage::roads)
target_link_libraries(jage_build PUBLIC jage::core jage::platform jage::rhi jage::build_keys jage::packages PRIVATE jage::codesign jage::animation jage::assets jage::audio jage::csg jage::scene jage::streaming jage::physics_assets jage::scripting jage::shaders jage::renderer jage::splash jage::text jage::ui jage_sodium)
if(NOT JAGE_PROFILE STREQUAL "server")
    target_link_libraries(jage_build PRIVATE jage::terrain_render)
    target_compile_definitions(jage_build PRIVATE JAGE_BUILD_TERRAIN=1)
endif()
string(REPLACE ";" "," _jage_engine_only_fonts "${JAGE_ENGINE_ONLY_FONT_FILES}")
set_source_files_properties(src/runtime_files.cpp PROPERTIES COMPILE_DEFINITIONS "JAGE_ENGINE_ONLY_FONTS=\"${_jage_engine_only_fonts}\"")
jage_apply_warnings(jage_build)
# jage::export_feed: the commands of export and engine packages, the builder's side of export packages and the feed service (manual 28, "Feeds"), the project
# package manager (manual 45), jage doctor, the platform modules' checks and their tool home (manual 28, "Platform modules"), the device lists and launchers ("Devices and Build & Run"); jage and the editor link it, a player never
jage_third_party_notice(NAME "butler" VERSION "15.32.0" LICENSE MIT URL "https://github.com/itchio/butler/releases/tag/v15.32.0"
    USE "External itch.io publishing tool" FILES "${JAGE_ROOT}/engine/build/butler-LICENSE.txt" ENGINE_ONLY)
add_library(jage_export_feed STATIC src/publish_itch.cpp src/export_commands.cpp src/engine_commands.cpp src/engine_app.cpp src/part_commands.cpp src/export_install.cpp src/player_fetch.cpp src/feed_service.cpp src/feed_commands.cpp
    src/package_resolve.cpp src/package_archive.cpp src/package_store.cpp src/package_feed.cpp src/package_git.cpp src/package_commands.cpp src/doctor_checks.cpp src/doctor_commands.cpp
    src/modules/apple_module.cpp src/modules/android_module.cpp src/modules/native_module.cpp src/tool_home.cpp src/module_commands.cpp
    src/modules/android_deploy.cpp src/modules/ios_devices.cpp src/device_cli.cpp)
add_library(jage::export_feed ALIAS jage_export_feed)
target_link_libraries(jage_export_feed PUBLIC jage::build jage::packages jage::assets jage::core jage::platform PRIVATE jage::scene jage::scripting jage::shaders jage::rhi jage_sodium)
target_include_directories(jage_export_feed PRIVATE src)
jage_apply_warnings(jage_export_feed)
# jage::host_tools: what a tool on the developer's machine needs and a player never does, downloads unpacked among it (manual 28, "Downloads and archives"); jage and the editor link it
add_library(jage_host_tools STATIC src/archive.cpp)
add_library(jage::host_tools ALIAS jage_host_tools)
target_include_directories(jage_host_tools PUBLIC include)
target_link_libraries(jage_host_tools PUBLIC jage::core jage::platform PRIVATE jage::assets)
jage_apply_warnings(jage_host_tools)
target_link_libraries(jage_export_feed PUBLIC jage::host_tools)
# the manifest key built players trust, for a studio that builds its engine itself; empty: the key jage build writes into a copied player, else the development key
set(JAGE_RELEASE_PUBLIC_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) built players trust; empty: a game's own key that jage build writes into its player, else the development key")
if(JAGE_RELEASE_PUBLIC_KEY AND NOT JAGE_RELEASE_PUBLIC_KEY MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "JAGE_RELEASE_PUBLIC_KEY is 64 lowercase hex digits")
endif()
string(LENGTH "${JAGE_RELEASE_PUBLIC_KEY}" _jage_key_length)
if(JAGE_RELEASE_PUBLIC_KEY AND NOT _jage_key_length EQUAL 64)
    message(FATAL_ERROR "JAGE_RELEASE_PUBLIC_KEY is 64 lowercase hex digits")
endif()
# the keys of the export package classes this engine installs (manual 28, "Export packages"); a vendor class's key comes as a key file, never from here
set(JAGE_EXPORT_PUBLIC_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) of the public export package class; empty: its development key")
set(JAGE_EXPORT_LICENSED_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) of the licensed export package class; empty: its development key")
# the keys of the project package classes (manual 45, "Classes and keys"), a key pair of their own beside the export keys
set(JAGE_PACKAGE_PUBLIC_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) of the public project package class; empty: its development key")
set(JAGE_PACKAGE_LICENSED_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) of the licensed project package class; empty: its development key")
# the key one build makes for its own engine package and forgets (manual 01, "A key of one build"): it verifies that engine's folder and nothing else
set(JAGE_ENGINE_BUILD_KEY "" CACHE STRING "Ed25519 public key (64 hex digits) this engine takes for its own package beside the public class's key; empty: none")
foreach(_jage_key JAGE_EXPORT_PUBLIC_KEY JAGE_EXPORT_LICENSED_KEY JAGE_PACKAGE_PUBLIC_KEY JAGE_PACKAGE_LICENSED_KEY JAGE_ENGINE_BUILD_KEY)
    string(LENGTH "${${_jage_key}}" _jage_key_length)
    if(${_jage_key} AND (NOT ${_jage_key} MATCHES "^[0-9a-f]+$" OR NOT _jage_key_length EQUAL 64))
        message(FATAL_ERROR "${_jage_key} is 64 lowercase hex digits")
    endif()
endforeach()
# one key in two roles would let an archive of one kind or class pass as the other
set(_jage_keys_seen "")
foreach(_jage_key JAGE_EXPORT_PUBLIC_KEY JAGE_EXPORT_LICENSED_KEY JAGE_PACKAGE_PUBLIC_KEY JAGE_PACKAGE_LICENSED_KEY JAGE_ENGINE_BUILD_KEY)
    if(${_jage_key})
        foreach(_jage_seen IN LISTS _jage_keys_seen)
            if("${${_jage_seen}}" STREQUAL "${${_jage_key}}")
                message(FATAL_ERROR "${_jage_key} equals ${_jage_seen}: each class of each kind has a key pair of its own")
            endif()
        endforeach()
        list(APPEND _jage_keys_seen ${_jage_key})
    endif()
endforeach()
set_source_files_properties(src/package_manifest.cpp PROPERTIES COMPILE_DEFINITIONS
    "JAGE_EXPORT_PUBLIC_KEY=\"${JAGE_EXPORT_PUBLIC_KEY}\";JAGE_EXPORT_LICENSED_KEY=\"${JAGE_EXPORT_LICENSED_KEY}\";JAGE_PACKAGE_PUBLIC_KEY=\"${JAGE_PACKAGE_PUBLIC_KEY}\";JAGE_PACKAGE_LICENSED_KEY=\"${JAGE_PACKAGE_LICENSED_KEY}\";JAGE_ENGINE_BUILD_KEY=\"${JAGE_ENGINE_BUILD_KEY}\"")
# the build-tree test exception is compiled in, never read from an ancestor CMakeCache.txt (manual 28, "Platform modules");
# AUTO computes the effective value fresh on every configure so reusing a build tree across keyed and unkeyed configures never freezes a stale default
set(_jage_keyed FALSE)
if(JAGE_RELEASE_PUBLIC_KEY OR JAGE_EXPORT_PUBLIC_KEY OR JAGE_EXPORT_LICENSED_KEY OR JAGE_PACKAGE_PUBLIC_KEY OR JAGE_PACKAGE_LICENSED_KEY OR JAGE_ENGINE_BUILD_KEY)
    set(_jage_keyed TRUE)
endif()
set(JAGE_BUILD_TREE "AUTO" CACHE STRING "Compile build-tree test exceptions (AUTO, ON, OFF): AUTO enables only when unkeyed, native and JAGE_BUILD_TESTS is ON; OFF in packaged, installed and keyed builds")
string(TOUPPER "${JAGE_BUILD_TREE}" _jage_build_tree_mode)
if(_jage_build_tree_mode STREQUAL "" OR _jage_build_tree_mode STREQUAL "AUTO")
    if(NOT _jage_keyed AND NOT CMAKE_CROSSCOMPILING AND JAGE_BUILD_TESTS)
        set(_jage_build_tree_def 1)
    else()
        set(_jage_build_tree_def 0)
    endif()
elseif(_jage_build_tree_mode STREQUAL "ON" OR _jage_build_tree_mode STREQUAL "1" OR _jage_build_tree_mode STREQUAL "TRUE" OR _jage_build_tree_mode STREQUAL "YES")
    if(_jage_keyed)
        message(FATAL_ERROR "JAGE_BUILD_TREE cannot be ON when a release, export or package key is compiled in: pass -DJAGE_BUILD_TREE=OFF or leave it AUTO")
    endif()
    set(_jage_build_tree_def 1)
elseif(_jage_build_tree_mode STREQUAL "OFF" OR _jage_build_tree_mode STREQUAL "0" OR _jage_build_tree_mode STREQUAL "FALSE" OR _jage_build_tree_mode STREQUAL "NO")
    set(_jage_build_tree_def 0)
else()
    message(FATAL_ERROR "JAGE_BUILD_TREE must be AUTO, ON or OFF, got '${JAGE_BUILD_TREE}'")
endif()
set_property(GLOBAL PROPERTY JAGE_BUILD_TREE_ACTIVE "${_jage_build_tree_def}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/jage_build_tree.txt" CONTENT "${_jage_build_tree_def}\n")
target_compile_definitions(jage_build_keys_default PRIVATE
    "JAGE_BUILD_TREE=${_jage_build_tree_def}"
    "JAGE_RELEASE_PUBLIC_KEY=\"${JAGE_RELEASE_PUBLIC_KEY}\"")
target_compile_definitions(jage_build_keys_shipped PRIVATE
    "JAGE_BUILD_TREE=0"
    "JAGE_RELEASE_PUBLIC_KEY=\"${JAGE_RELEASE_PUBLIC_KEY}\"")
