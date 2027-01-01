# jage::scripting - the language surfaces (manual chapter 22): the C ABI table, script types, the
# script host for C++ gameplay modules, C# assemblies on CoreCLR and statically linked units, GC profiles.
add_library(jage_scripting STATIC src/abi.cpp src/abi_speech.cpp src/abi_share.cpp src/abi_haptics.cpp src/abi_text_format.cpp src/abi_process.cpp src/abi_describe.cpp src/script_types.cpp src/host.cpp src/clr_host.cpp src/edit_mode.cpp src/scene_tool.cpp src/gc_profile.cpp src/debugger.cpp
    src/scripting_commands.cpp src/input_overrides_command.cpp src/scripting_probes.cpp src/service.cpp src/csharp_gen.cpp src/toolchain.cpp src/code_build.cpp src/file_digests.cpp src/component_sources.cpp src/abi_java.cpp src/tools.cpp src/tool_run.cpp)
add_library(jage::scripting ALIAS jage_scripting)
target_include_directories(jage_scripting PUBLIC include)
target_link_libraries(jage_scripting PUBLIC jage::core jage::schema jage::ecs jage::sim jage::jobs jage::platform PRIVATE jage::text jage::game_packages)
if(JAGE_CSHARP)
    # hostfxr headers from the pinned SDK's host pack; libnethost.a is not linked because it carries private libc++ typeinfo
    target_compile_definitions(jage_scripting PRIVATE JAGE_CLR_HOSTING=1)
    # the pinned toolchain by version, never by path: an installed engine finds the SDK beside itself
    set_source_files_properties(src/toolchain.cpp PROPERTIES COMPILE_DEFINITIONS
        "JAGE_DOTNET_SDK_VERSION_TEXT=\"${JAGE_DOTNET_SDK_VERSION}\";JAGE_DOTNET_RUNTIME_VERSION_TEXT=\"${JAGE_DOTNET_RUNTIME_VERSION}\";JAGE_DOTNET_RID_TEXT=\"${JAGE_DOTNET_RID}\"")
    target_include_directories(jage_scripting SYSTEM PRIVATE "${JAGE_NETHOST_DIR}")
else()
    target_compile_definitions(jage_scripting PRIVATE JAGE_CLR_HOSTING=0)
endif()
jage_apply_warnings(jage_scripting)

# the header-only surface C++ gameplay modules compile against (jage_gameplay_module, cmake/JageScripting.cmake)
add_library(jage_gameplay INTERFACE)
add_library(jage::gameplay ALIAS jage_gameplay)
target_include_directories(jage_gameplay INTERFACE include ${JAGE_ROOT}/engine/core/include ${JAGE_ROOT}/engine/schema/include)
target_link_libraries(jage_gameplay INTERFACE jage::sanitizer)
