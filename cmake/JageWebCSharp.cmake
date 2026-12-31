# The host compiles the game and writes the tables for the linked Mono interpreter.
if(NOT EMSCRIPTEN OR NOT JAGE_WEB_CSHARP)
    return()
endif()

set(JAGE_WEB_MONO_PACK "${JAGE_DEPS_DIR}/microsoft.netcore.app.runtime.mono.multithread.browser-wasm-${JAGE_WEB_MONO_VERSION}/runtimes/browser-wasm")
set(JAGE_WEB_MONO_NATIVE "${JAGE_WEB_MONO_PACK}/native")
set(JAGE_WEB_MONO_LIB "${JAGE_WEB_MONO_PACK}/lib/net10.0")
set(JAGE_WEB_WASM_APP_BUILDER "${JAGE_DEPS_DIR}/microsoft.net.runtime.webassembly.sdk-${JAGE_WEB_MONO_VERSION}/tasks/net10.0/WasmAppBuilder.dll")
# ILLink of the engine's runtime version, from the local feed JageDotnet.cmake fills: the framework trimmed to what the game reaches
set(_jage_web_illink_dir "${JAGE_DEPS_DIR}/microsoft.net.illink.tasks-${JAGE_DOTNET_RUNTIME_VERSION}")
set(JAGE_WEB_ILLINK "${_jage_web_illink_dir}/tools/net/illink.dll")
foreach(_need "${JAGE_WEB_MONO_NATIVE}/libmonosgen-2.0.a" "${JAGE_WEB_MONO_NATIVE}/System.Private.CoreLib.dll" "${JAGE_WEB_MONO_LIB}/System.Runtime.dll" "${JAGE_WEB_WASM_APP_BUILDER}" "${JAGE_WEB_ILLINK}")
    if(NOT EXISTS "${_need}")
        message(FATAL_ERROR "web C#: the .NET ${JAGE_WEB_MONO_VERSION} packs lack ${_need}")
    endif()
endforeach()
set(_mono "${JAGE_DEPS_DIR}/microsoft.netcore.app.runtime.mono.multithread.browser-wasm-${JAGE_WEB_MONO_VERSION}")
_jage_dotnet_notice("${_mono}/LICENSE.TXT" "${_mono}/THIRD-PARTY-NOTICES.TXT"
    NAME "Mono runtime for the browser (.NET runtime pack, multithreaded)" VERSION ${JAGE_WEB_MONO_VERSION} URL https://github.com/dotnet/runtime
    USE "web builds with C#, linked into the module" RUNTIME_FEATURE csharp)

set(_tasks "${JAGE_DEPS_DIR}/microsoft.net.runtime.webassembly.sdk-${JAGE_WEB_MONO_VERSION}")
file(GLOB _tasks_spec "${_tasks}/*.nuspec")
_jage_dotnet_tool_notice("${_tasks_spec}" "${_mono}/LICENSE.TXT" "${_tasks}/THIRD-PARTY-NOTICES.TXT"
    NAME ".NET WebAssembly SDK tasks" VERSION ${JAGE_WEB_MONO_VERSION} URL https://github.com/dotnet/runtime
    USE "web C# build tools on the host (SDK tasks .nuspec licence expression, MIT text from the Mono pack)")

# the runtime's archives in the order the .NET relink takes them; the components the engine does not use are their stubs
set(JAGE_WEB_MONO_ARCHIVES
    "${JAGE_WEB_MONO_NATIVE}/libmono-ee-interp.a" "${JAGE_WEB_MONO_NATIVE}/libmono-icall-table.a" "${JAGE_WEB_MONO_NATIVE}/libmono-wasm-eh-wasm.a"
    "${JAGE_WEB_MONO_NATIVE}/libmono-wasm-simd.a" "${JAGE_WEB_MONO_NATIVE}/libmono-component-hot_reload-stub-static.a"
    "${JAGE_WEB_MONO_NATIVE}/libmono-component-debugger-stub-static.a" "${JAGE_WEB_MONO_NATIVE}/libmono-component-diagnostics_tracing-stub-static.a"
    "${JAGE_WEB_MONO_NATIVE}/libmono-component-marshal-ilgen-static.a" "${JAGE_WEB_MONO_NATIVE}/libSystem.Native.a"
    "${JAGE_WEB_MONO_NATIVE}/libSystem.IO.Compression.Native.a" "${JAGE_WEB_MONO_NATIVE}/libz.a")

# the host glue: the start of the runtime and the JavaScript the runtime imports
add_library(jage_csharp_web STATIC "${JAGE_ROOT}/engine/scripting/src/web/csharp_web.cpp")
target_link_libraries(jage_csharp_web PUBLIC jage::scripting jage::platform jage::core)
target_link_options(jage_csharp_web INTERFACE "--js-library=${JAGE_ROOT}/engine/scripting/src/web/library_csharp_web.js")
set_property(TARGET jage_csharp_web APPEND PROPERTY INTERFACE_LINK_DEPENDS "${JAGE_ROOT}/engine/scripting/src/web/library_csharp_web.js")
jage_apply_warnings(jage_csharp_web)

# the build host's half under Node: a module with every library of the profile, which writes the C# surface (`csharp --out`); made at
# the end of the top-level directory, when the profile's library list is known
set(JAGE_WEB_CSHARP_GENERATED "${JAGE_BINARY_ROOT}/csharp-web/generated")
set(JAGE_WEB_CSHARP_SURFACE_STAMP "${JAGE_BINARY_ROOT}/csharp-web/generated.stamp")
function(_jage_web_csharp_tool)
    add_executable(jage_web_tool "${JAGE_ROOT}/engine/scripting/src/web/surface_tool.cpp")
    set(_libraries "")
    foreach(_t IN LISTS JAGE_WHOLE_ARCHIVE_TARGETS)
        if(TARGET ${_t})
            list(APPEND _libraries ${_t})
        endif()
    endforeach()
    jage_link_whole_archives(jage_web_tool ${_libraries})
    jage_apply_warnings(jage_web_tool)
    add_custom_command(OUTPUT "${JAGE_WEB_CSHARP_SURFACE_STAMP}"
        BYPRODUCTS "${JAGE_WEB_CSHARP_GENERATED}/Jage.Components.g.cs" "${JAGE_WEB_CSHARP_GENERATED}/Jage.Api.g.cs" "${JAGE_WEB_CSHARP_GENERATED}/Jage.Generated.props"
        COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:jage_web_tool> csharp --out "${JAGE_WEB_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E touch "${JAGE_WEB_CSHARP_SURFACE_STAMP}"
        DEPENDS jage_web_tool
        COMMENT "Generating the C# surface of the web build")
    add_custom_target(jage_web_csharp_surface DEPENDS "${JAGE_WEB_CSHARP_SURFACE_STAMP}")
endfunction()
cmake_language(DEFER DIRECTORY "${JAGE_ROOT}" CALL _jage_web_csharp_tool)

# the build host's tool that adds the interpreter's wrappers for function pointer calls (cmake/web/signatures)
set(JAGE_WEB_SIGNATURES_TOOL "${JAGE_BINARY_ROOT}/csharp-web/tools/JageWebSignatures.dll")
add_custom_command(OUTPUT "${JAGE_WEB_SIGNATURES_TOOL}"
    COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/cmake/web/signatures/JageWebSignatures.csproj" ${JAGE_DOTNET_ARGS}
        "-p:BaseIntermediateOutputPath=${JAGE_BINARY_ROOT}/csharp-web/signatures/obj/" -o "${JAGE_BINARY_ROOT}/csharp-web/tools"
    DEPENDS "${JAGE_ROOT}/cmake/web/signatures/Program.cs" "${JAGE_ROOT}/cmake/web/signatures/JageWebSignatures.csproj"
    WORKING_DIRECTORY "${JAGE_BINARY_ROOT}/csharp"
    COMMENT "Building the web build's signature tool")
add_custom_target(jage_web_signatures_tool DEPENDS "${JAGE_WEB_SIGNATURES_TOOL}")

# jage_web_csharp_game(NAME <name> PROJECT <csproj> ASSEMBLY <name>): the game's IL with Jage.Runtime, the framework and the runtime's
# call tables for them, as the static library <name> a module links; the assemblies the module reads at start land in <name>-assemblies
function(jage_web_csharp_game)
    cmake_parse_arguments(G "" "NAME;PROJECT;ASSEMBLY" "SOURCES" ${ARGN})
    set(_root "${JAGE_BINARY_ROOT}/csharp-web/${G_NAME}")
    set(_il "${_root}/il")
    set(_asm "${_root}/assemblies")
    set(_gen "${_root}/native")
    file(GLOB_RECURSE _sources CONFIGURE_DEPENDS "${JAGE_ROOT}/csharp/*.cs" "${JAGE_ROOT}/csharp/*.csproj" "${JAGE_ROOT}/csharp/*.props" "${JAGE_ROOT}/csharp/*.targets")
    get_filename_component(_project_dir "${G_PROJECT}" DIRECTORY)
    file(GLOB_RECURSE _game_sources CONFIGURE_DEPENDS "${_project_dir}/*.cs" "${_project_dir}/*.csproj" "${_project_dir}/*.props")
    # stamps, since dotnet's incremental build leaves an unchanged assembly's time as it was
    add_custom_command(OUTPUT "${_root}/il.stamp"
        BYPRODUCTS "${_il}/${G_ASSEMBLY}.dll" "${_il}/Jage.Runtime.dll"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${G_PROJECT}" ${JAGE_DOTNET_ARGS} -o "${_il}"
            "-p:JageGeneratedDir=${JAGE_WEB_CSHARP_GENERATED}" -p:JageWeb=true
        COMMAND ${CMAKE_COMMAND} -E touch "${_root}/il.stamp"
        DEPENDS "${JAGE_WEB_CSHARP_SURFACE_STAMP}" ${_sources} ${_game_sources}
        WORKING_DIRECTORY "${JAGE_BINARY_ROOT}/csharp"
        COMMENT "Building the C# of ${G_NAME} for the web module")
    # the folder the module reads: the game's assemblies whole, the runtime pack's framework and CoreLib trimmed to what they reach
    set(_full "${_root}/full")
    add_custom_command(OUTPUT "${_root}/assemblies.stamp"
        BYPRODUCTS "${_asm}/${G_ASSEMBLY}.dll" "${_asm}/System.Private.CoreLib.dll"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${_full}" "${_asm}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_full}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${JAGE_WEB_MONO_LIB}" "${_full}"
        COMMAND ${CMAKE_COMMAND} -E copy "${JAGE_WEB_MONO_NATIVE}/System.Private.CoreLib.dll" "${_full}/"
        COMMAND ${CMAKE_COMMAND} -DFROM=${_il} -DTO=${_full} -P "${JAGE_ROOT}/cmake/web/copy_assemblies.cmake"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" exec "${JAGE_WEB_ILLINK}" -a "${_full}/${G_ASSEMBLY}.dll" entrypoint
            -a "${_full}/Jage.Runtime.dll" entrypoint -d "${_full}" -out "${_asm}" --trim-mode link --action copy ${G_ASSEMBLY} --action copy Jage.Runtime
            --feature System.Globalization.Invariant true --feature System.Resources.UseSystemResourceKeys true
            --feature System.Diagnostics.Tracing.EventSource.IsSupported false --warn 0
        COMMAND ${CMAKE_COMMAND} -E touch "${_root}/assemblies.stamp"
        DEPENDS "${_root}/il.stamp"
        COMMENT "Trimming the assemblies of ${G_NAME} for the web module")
    # the interpreter's tables: managed-to-native wrappers for every P/Invoke and function pointer signature, native entries of
    # [UnmanagedCallersOnly(EntryPoint)] methods (jage_game_entry), written by the WebAssembly SDK's own task
    # the task's wrappers cover P/Invokes only; JageWebSignatures adds those of every unmanaged function pointer the IL calls
    add_custom_command(OUTPUT "${_gen}/pinvoke-table.h" "${_gen}/wasm_m2n_invoke.g.h"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_gen}/task"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" msbuild "${JAGE_ROOT}/cmake/web/JageWebNative.proj" -nologo -v:minimal -nodeReuse:false
            "-p:JageWasmAppBuilder=${JAGE_WEB_WASM_APP_BUILDER}" "-p:JageAssemblyDir=${_asm}" "-p:JageOut=${_gen}/task"
        COMMAND ${CMAKE_COMMAND} -E copy "${_gen}/task/pinvoke-table.h" "${_gen}/pinvoke-table.h"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" "${JAGE_WEB_SIGNATURES_TOOL}" "${_gen}/task/wasm_m2n_invoke.g.h" "${_gen}/wasm_m2n_invoke.g.h" "${_il}/${G_ASSEMBLY}.dll" "${_il}/Jage.Runtime.dll"
        DEPENDS "${_root}/assemblies.stamp" "${JAGE_ROOT}/cmake/web/JageWebNative.proj" "${JAGE_WEB_SIGNATURES_TOOL}"
        WORKING_DIRECTORY "${JAGE_BINARY_ROOT}/csharp"
        COMMENT "Writing the C# call tables of ${G_NAME}")
    add_custom_target(${G_NAME}_assemblies DEPENDS "${_root}/assemblies.stamp" "${_gen}/pinvoke-table.h")
    add_dependencies(${G_NAME}_assemblies jage_web_csharp_surface jage_web_signatures_tool)
    # the pack's own C sources of the runtime's start and its tables, compiled with the module's compiler (third-party code, manual 02)
    add_library(jage_mono_web_${G_NAME} STATIC "${JAGE_WEB_MONO_NATIVE}/src/pinvoke.c" "${JAGE_WEB_MONO_NATIVE}/src/runtime.c" "${JAGE_WEB_MONO_NATIVE}/src/corebindings.c"
        "${_gen}/pinvoke-table.h" "${_gen}/wasm_m2n_invoke.g.h")
    add_dependencies(jage_mono_web_${G_NAME} ${G_NAME}_assemblies)
    target_include_directories(jage_mono_web_${G_NAME} SYSTEM PRIVATE "${_gen}" "${JAGE_WEB_MONO_NATIVE}/include/wasm" "${JAGE_WEB_MONO_NATIVE}/include/mono-2.0")
    target_compile_definitions(jage_mono_web_${G_NAME} PRIVATE GEN_PINVOKE=1 INVARIANT_GLOBALIZATION=1 DISABLE_PERFTRACING_LISTEN_PORTS=1)
    target_compile_options(jage_mono_web_${G_NAME} PRIVATE -w)
    add_library(${G_NAME} INTERFACE)
    target_link_libraries(${G_NAME} INTERFACE jage_mono_web_${G_NAME} jage_csharp_web "-Wl,--whole-archive" "${JAGE_WEB_MONO_NATIVE}/libmonosgen-2.0.a" "-Wl,--no-whole-archive" ${JAGE_WEB_MONO_ARCHIVES})
    set_target_properties(${G_NAME} PROPERTIES JAGE_WEB_CSHARP_ASSEMBLIES "${_asm}" JAGE_WEB_CSHARP_IL "${_il}")
endfunction()

# Link a C# game into a custom web module (manual 22).
set(JAGE_WEB_CSHARP_PROJECT "" CACHE FILEPATH "The C# game project a web module links")
set(JAGE_WEB_CSHARP_ASSEMBLY "" CACHE STRING "The game assembly of JAGE_WEB_CSHARP_PROJECT")
function(jage_web_link_csharp target)
    if(JAGE_WEB_CSHARP_PROJECT STREQUAL "" OR JAGE_WEB_CSHARP_ASSEMBLY STREQUAL "")
        message(FATAL_ERROR "jage_web_link_csharp(${target}): JAGE_WEB_CSHARP_PROJECT and JAGE_WEB_CSHARP_ASSEMBLY name the game")
    endif()
    if(NOT TARGET jage_web_game_csharp)
        jage_web_csharp_game(NAME jage_web_game_csharp PROJECT "${JAGE_WEB_CSHARP_PROJECT}" ASSEMBLY "${JAGE_WEB_CSHARP_ASSEMBLY}")
    endif()
    target_link_libraries(${target} PRIVATE jage_web_game_csharp)
    target_compile_definitions(${target} PRIVATE "JAGE_WEB_CSHARP_ASSEMBLY_NAME=\"${JAGE_WEB_CSHARP_ASSEMBLY}\"")
    get_target_property(_asm jage_web_game_csharp JAGE_WEB_CSHARP_ASSEMBLIES)
    get_target_property(_il jage_web_game_csharp JAGE_WEB_CSHARP_IL)
    set_target_properties(${target} PROPERTIES JAGE_WEB_CSHARP_ASSEMBLIES "${_asm}" JAGE_WEB_CSHARP_IL "${_il}")
endfunction()
