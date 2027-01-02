# The test games of the full-feature test scene: one scene in C++ (here) and in C# (csharp/), manual chapter 22.
jage_gameplay_module(NAME jage_testgame SOURCES cpp/testgame.cpp OUTPUT_DIRECTORY "${JAGE_BINARY_ROOT}/scripting")
# the same module with a field added to TgHealth: the layout-changing hot reload
jage_gameplay_module(NAME jage_testgame_v2 SOURCES cpp/testgame.cpp DEFINITIONS TG_V2=1 OUTPUT_DIRECTORY "${JAGE_BINARY_ROOT}/scripting")
# the same module with one C++ line changed and identical module and shipped file names: the Steam patch check (manual 28)
jage_gameplay_module(NAME jage_testgame_patch MODULE_NAME jage_testgame OUTPUT_NAME jage_testgame SOURCES cpp/testgame.cpp DEFINITIONS TG_PATCH_LINE=1 OUTPUT_DIRECTORY "${JAGE_BINARY_ROOT}/scripting/patch")
# the test game's own native library, which android.apk and build.player pack through player.native_libraries (manual 28, "Native libraries")
add_library(jage_testplugin SHARED plugin/jage_testplugin.c)
set_target_properties(jage_testplugin PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${JAGE_BINARY_ROOT}/scripting" RUNTIME_OUTPUT_DIRECTORY "${JAGE_BINARY_ROOT}/scripting" C_VISIBILITY_PRESET hidden)
jage_apply_warnings(jage_testplugin)

# the C# surface: `jage csharp` generates, then dotnet builds Jage.Runtime, the analysers, the C# test game, the test runner (Jage.Testing) and its fixture assembly
if(JAGE_CSHARP)
    set(JAGE_CSHARP_GENERATED "${JAGE_BINARY_ROOT}/csharp/generated")
    set(JAGE_CSHARP_BIN "${JAGE_BINARY_ROOT}/csharp/bin")
    add_custom_command(OUTPUT "${JAGE_BINARY_ROOT}/csharp/generated.stamp"
        BYPRODUCTS "${JAGE_CSHARP_GENERATED}/Jage.Components.g.cs" "${JAGE_CSHARP_GENERATED}/Jage.Api.g.cs"
        COMMAND ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> csharp --out "${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E touch "${JAGE_BINARY_ROOT}/csharp/generated.stamp"
        DEPENDS jage
        COMMENT "Generating the C# surface")
    file(GLOB_RECURSE _jage_cs_sources CONFIGURE_DEPENDS "${JAGE_ROOT}/csharp/*.cs" "${JAGE_ROOT}/csharp/*.csproj" "${JAGE_ROOT}/csharp/*.props"
        "${JAGE_ROOT}/csharp/*.targets" "${CMAKE_CURRENT_SOURCE_DIR}/csharp/*.cs" "${CMAKE_CURRENT_SOURCE_DIR}/csharp/*.csproj" "${CMAKE_CURRENT_SOURCE_DIR}/csharp/*.props"
        "${JAGE_ROOT}/tests/testrunner/*.cs" "${JAGE_ROOT}/tests/testrunner/*.csproj" "${JAGE_ROOT}/tests/testrunner/beside/*.cs" "${JAGE_ROOT}/tests/testrunner/beside/*.csproj" "${JAGE_ROOT}/tests/testrunner/*.props"
        "${CMAKE_CURRENT_SOURCE_DIR}/project/tests/MultilineField.cs"
        "${JAGE_ROOT}/tests/services/*.cs" "${JAGE_ROOT}/tests/services/*.csproj" "${JAGE_ROOT}/tests/services/*.props"
        "${JAGE_ROOT}/tests/sequence/*.cs" "${JAGE_ROOT}/tests/sequence/*.csproj" "${JAGE_ROOT}/tests/sequence/*.props"
        "${CMAKE_CURRENT_SOURCE_DIR}/probes/*.cs" "${CMAKE_CURRENT_SOURCE_DIR}/probes/*.csproj" "${CMAKE_CURRENT_SOURCE_DIR}/probes/*.props"
        "${CMAKE_CURRENT_SOURCE_DIR}/depgame/*.cs" "${CMAKE_CURRENT_SOURCE_DIR}/depgame/*.csproj" "${CMAKE_CURRENT_SOURCE_DIR}/depgame/*.props")
    list(APPEND _jage_cs_sources
        "${JAGE_ROOT}/engine/framework/starter/assets/ui/hud/framework.xml"
        "${JAGE_ROOT}/engine/framework/starter/assets/ui/hud/framework.uss")
    set(_jage_cs_outputs "${JAGE_CSHARP_BIN}/Jage.Runtime.dll" "${JAGE_CSHARP_BIN}/Jage.Analyzers.dll" "${JAGE_CSHARP_BIN}/TestGame.dll" "${JAGE_CSHARP_BIN}/TestGame.Imports.dll" "${JAGE_CSHARP_BIN}/Jage.Testing.dll" "${JAGE_CSHARP_BIN}/Jage.Runtime.xml" "${JAGE_CSHARP_BIN}/Jage.Testing.xml" "${JAGE_CSHARP_BIN}/RunnerFixture.dll" "${JAGE_CSHARP_BIN}/RunnerBeside.dll"
        "${JAGE_CSHARP_BIN}/depgame/DepGame.dll" "${JAGE_CSHARP_BIN}/depgame/DepLib.dll" "${JAGE_CSHARP_BIN}/depgame-v2/DepLib.dll" "${JAGE_CSHARP_BIN}/depgame-throws/DepLib.dll"
        "${JAGE_CSHARP_BIN}/Jage.Game.targets" "${JAGE_CSHARP_BIN}/Directory.Build.props")
    # the C# editor library, the player probes and engine services' fixture: not in the server profile, which has no UI or services
    set(_jage_services_fixture "")
    if(NOT JAGE_PROFILE STREQUAL "server")
        list(APPEND _jage_cs_outputs "${JAGE_CSHARP_BIN}/Jage.Editor.dll" "${JAGE_CSHARP_BIN}/Jage.Editor.xml" "${JAGE_CSHARP_BIN}/Jage.Framework.dll" "${JAGE_CSHARP_BIN}/Jage.Framework.xml" "${JAGE_CSHARP_BIN}/TestGameProbes.dll" "${JAGE_CSHARP_BIN}/ServicesFixture.dll" "${JAGE_CSHARP_BIN}/JageSequenceFixture.dll")
        set(_jage_services_fixture
            COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/csharp/Jage.Editor/Jage.Editor.csproj" ${JAGE_DOTNET_ARGS}
                -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
            COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/csharp/Jage.Framework/Jage.Framework.csproj" ${JAGE_DOTNET_ARGS}
                -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
            COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${CMAKE_CURRENT_SOURCE_DIR}/probes/TestGameProbes.csproj"
                ${JAGE_DOTNET_ARGS} -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
            COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/tests/sequence/JageSequenceFixture.csproj"
                ${JAGE_DOTNET_ARGS} -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
            COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/tests/services/ServicesFixture.csproj"
                ${JAGE_DOTNET_ARGS} -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}")
    endif()
    add_custom_command(OUTPUT ${_jage_cs_outputs}
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${CMAKE_CURRENT_SOURCE_DIR}/csharp/TestGame.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/csharp/Jage.Testing/Jage.Testing.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/tests/testrunner/RunnerFixture.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${JAGE_ROOT}/tests/testrunner/beside/RunnerBeside.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        ${_jage_services_fixture}
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${CMAKE_CURRENT_SOURCE_DIR}/depgame/game/DepGame.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}/depgame" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${CMAKE_CURRENT_SOURCE_DIR}/depgame/lib-v2/DepLibV2.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}/depgame-v2" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" build "${CMAKE_CURRENT_SOURCE_DIR}/depgame/lib-throws/DepLibThrows.csproj" ${JAGE_DOTNET_ARGS}
            -o "${JAGE_CSHARP_BIN}/depgame-throws" "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}"
        # the SDK folder a game compiles against (`jage script build`, manual 39): the built assemblies with the two MSBuild files beside them
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${JAGE_ROOT}/csharp/Jage.Game.targets" "${JAGE_ROOT}/csharp/Directory.Build.props" "${JAGE_CSHARP_BIN}/"
        DEPENDS "${JAGE_BINARY_ROOT}/csharp/generated.stamp" ${_jage_cs_sources}
        WORKING_DIRECTORY "${JAGE_BINARY_ROOT}/csharp"
        COMMENT "Building Jage.Runtime, the C# test game, Jage.Testing, the runner fixture, the services fixture and the dependency game")
    add_custom_target(jage_csharp ALL DEPENDS ${_jage_cs_outputs})
    # the assemblies scripting.csharp_pathmap reads; anything else below csharp/bin is a leftover
    set(_jage_cs_assemblies ${_jage_cs_outputs})
    list(FILTER _jage_cs_assemblies INCLUDE REGEX "[.]dll$")
    jage_csharp_assemblies(${_jage_cs_assemblies})
    # the C# test game as a built player: jage-player with its project and assemblies beside it (manual chapter 26)
    if(NOT JAGE_PROFILE STREQUAL "server")
        jage_player_layout(TARGET jage_testgame_built DIR "${JAGE_BINARY_ROOT}/player/testgame" PROJECT "${CMAKE_CURRENT_SOURCE_DIR}/project"
            ASSEMBLIES "${JAGE_CSHARP_BIN}/TestGame.dll" DEPENDS jage_csharp)
        # the game's dependency beside it, where the player's CoreCLR finds it
        add_custom_command(TARGET jage_testgame_built POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${JAGE_CSHARP_BIN}/TestGame.Imports.dll" "${JAGE_BINARY_ROOT}/player/testgame/csharp/")
    endif()
endif()

# the web module's C# game: TestGame's IL on Mono's browser runtime, linked statically (cmake/JageWebCSharp.cmake, manual 22)
if(EMSCRIPTEN AND JAGE_WEB_CSHARP)
    jage_web_csharp_game(NAME jage_testgame_cs_web PROJECT "${CMAKE_CURRENT_SOURCE_DIR}/csharp/TestGame.csproj" ASSEMBLY TestGame)
endif()
# the shipped form: one executable with the static C++ module and the NativeAOT C# game, the build's GC profile compiled in
if(JAGE_PROFILE STREQUAL "server")
    set(JAGE_PLAYER_GC_PROFILE server)
else()
    set(JAGE_PLAYER_GC_PROFILE desktop)
endif()
add_executable(jage_testgame_player player/player.cpp)
target_link_libraries(jage_testgame_player PRIVATE jage::scripting jage_testgame_static)
target_compile_definitions(jage_testgame_player PRIVATE "JAGE_PLAYER_GC_PROFILE=\"${JAGE_PLAYER_GC_PROFILE}\"")
jage_apply_warnings(jage_testgame_player)
if(NOT JAGE_BUILD_TESTS)
    # no package holds it, and its NativeAOT compile takes 3 GB beside the shaders of a start
    set_target_properties(jage_testgame_player PROPERTIES EXCLUDE_FROM_ALL ON)
endif()
if(EMSCRIPTEN AND JAGE_WEB_CSHARP)
    target_link_libraries(jage_testgame_player PRIVATE jage_testgame_cs_web)
    target_compile_definitions(jage_testgame_player PRIVATE JAGE_PLAYER_CSHARP=1 JAGE_PLAYER_WEB_CSHARP=1)
endif()
if(JAGE_CSHARP AND JAGE_CSHARP_AOT)
    set(_aot "${JAGE_BINARY_ROOT}/csharp/aot")
    if(WIN32)
        set(_aot_outputs "${_aot}/TestGame.dll" "${_aot}/TestGame.lib")
    else()
        set(_aot_outputs "${_aot}/TestGame.a" "${_aot}/link.rsp")
    endif()
    add_custom_command(OUTPUT ${_aot_outputs}
        COMMAND ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> script gc --profile ${JAGE_PLAYER_GC_PROFILE} --msbuild "${JAGE_BINARY_ROOT}/csharp/gc.props"
        COMMAND ${CMAKE_COMMAND} -E env ${JAGE_DOTNET_ENV} "${JAGE_DOTNET}" publish "${CMAKE_CURRENT_SOURCE_DIR}/csharp/TestGame.csproj" ${JAGE_DOTNET_ARGS}
            -r ${JAGE_DOTNET_RID} -o "${_aot}" -p:JageAot=true -p:JageObjSuffix=-aot "-p:JageGeneratedDir=${JAGE_CSHARP_GENERATED}" "-p:JageGcProps=${JAGE_BINARY_ROOT}/csharp/gc.props"
        DEPENDS "${JAGE_CSHARP_BIN}/TestGame.dll" jage
        WORKING_DIRECTORY "${JAGE_BINARY_ROOT}/csharp"
        COMMENT "Compiling the C# test game with NativeAOT")
    add_custom_target(jage_testgame_aot DEPENDS ${_aot_outputs})
    add_dependencies(jage_testgame_player jage_testgame_aot)
    target_compile_definitions(jage_testgame_player PRIVATE JAGE_PLAYER_CSHARP=1)
    if(WIN32)
        target_link_libraries(jage_testgame_player PRIVATE "${_aot}/TestGame.lib")
        add_custom_command(TARGET jage_testgame_player POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_aot}/TestGame.dll" "$<TARGET_FILE_DIR:jage_testgame_player>")
    elseif(APPLE)
        target_link_libraries(jage_testgame_player PRIVATE "${_aot}/TestGame.a")
        target_link_options(jage_testgame_player PRIVATE "@${_aot}/link.rsp")
    else()
        # GNU ld resolves in command-line order and the options come first: one group from the runtime to the game
        target_link_options(jage_testgame_player PRIVATE "LINKER:--start-group" "@${_aot}/link.rsp")
        target_link_libraries(jage_testgame_player PRIVATE "${_aot}/TestGame.a" "-Wl,--end-group")
    endif()
    set_target_properties(jage_testgame_player PROPERTIES LINK_DEPENDS "${_aot_outputs}")
endif()
# web.join: page and server link the same subsystems whole, a server refuses a client with other events or components
set(_jage_join_world jage::net jage::scene jage::animation jage::physics jage::third_person jage::navigation jage::streaming jage::replication)
list(JOIN _jage_join_world "," _jage_join_world)
if(JAGE_BUILD_TESTS AND NOT CMAKE_CROSSCOMPILING)
    add_executable(jage_web_join_server web/join_server.cpp)
    target_link_libraries(jage_web_join_server PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${_jage_join_world}>")
    jage_apply_warnings(jage_web_join_server)
endif()
# The web game profile's page modules (manual 04, "Web"): the test game and the platform layer's page tests in headless Chrome
if(EMSCRIPTEN AND NOT JAGE_PROFILE STREQUAL "server")
    add_executable(jage_testgame_page player/player.cpp)
    target_link_libraries(jage_testgame_page PRIVATE jage::scripting jage_testgame_static)
    target_compile_definitions(jage_testgame_page PRIVATE "JAGE_PLAYER_GC_PROFILE=\"${JAGE_PLAYER_GC_PROFILE}\"")
    jage_apply_warnings(jage_testgame_page)
    jage_web_page(jage_testgame_page "${JAGE_ROOT}/engine/platform/src/web/shell.html")
    add_executable(jage_web_page_tests web/page_tests.cpp "${JAGE_ROOT}/engine/framework/src/storage.cpp")
    target_include_directories(jage_web_page_tests PRIVATE "${JAGE_ROOT}/engine/framework/include")
    target_link_libraries(jage_web_page_tests PRIVATE jage::platform jage::audio)
    jage_apply_warnings(jage_web_page_tests)
    jage_web_page(jage_web_page_tests "${CMAKE_CURRENT_SOURCE_DIR}/web/page_tests.html")
    set_target_properties(jage_web_page_tests PROPERTIES OUTPUT_NAME page_tests)
    # a client's network from a page (manual 25, "Browser clients"): the command `jage net session join` over the browser's own objects
    add_executable(jage_web_join web/join_page.cpp)
    target_link_libraries(jage_web_join PRIVATE jage::http "$<LINK_LIBRARY:WHOLE_ARCHIVE,${_jage_join_world}>")
    jage_apply_warnings(jage_web_join)
    jage_web_page(jage_web_join "${JAGE_ROOT}/engine/platform/src/web/shell.html")
    set(JAGE_HOST_BINARY "" CACHE FILEPATH "The native jage_web_join_server of the same sources on this machine, the server of web.join")
    if(JAGE_BUILD_TESTS)
        # the harness of manual 01 "Browser runs" with the browser from JAGE_CHROME or tools/ci/chrome_for_testing.sh
        set(_jage_web_run "C=\"\${JAGE_CHROME:-\$(${JAGE_ROOT}/tools/ci/chrome_for_testing.sh)}\" && exec ${CMAKE_CROSSCOMPILING_EMULATOR} ${JAGE_ROOT}/tools/ci/web_run.mjs --chrome \"\$C\" --timeout 300")
        add_test(NAME web.page_testgame COMMAND sh -c "${_jage_web_run} $<TARGET_FILE_DIR:jage_testgame_page> jage_testgame_page.html 'arg=--game&arg=cpp&arg=--steps&arg=600'")
        set_tests_properties(web.page_testgame PROPERTIES PASS_REGULAR_EXPRESSION "hash c0018af400e664e2 entities 213 steps 600")
        add_test(NAME web.lifetimes COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} "${CMAKE_CURRENT_SOURCE_DIR}/web/lifetimes.mjs")
        add_test(NAME web.transport COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} "${CMAKE_CURRENT_SOURCE_DIR}/web/transport.mjs")
        if(JAGE_HOST_BINARY)
            add_test(NAME web.join COMMAND sh -c "C=\"\${JAGE_CHROME:-\$(${JAGE_ROOT}/tools/ci/chrome_for_testing.sh)}\" && exec ${CMAKE_CROSSCOMPILING_EMULATOR} ${CMAKE_CURRENT_SOURCE_DIR}/web/join.mjs --jage ${JAGE_HOST_BINARY} --chrome \"\$C\" $<TARGET_FILE_DIR:jage_web_join> jage_web_join.html")
            set_tests_properties(web.join PROPERTIES TIMEOUT 300)
        endif()
        add_test(NAME web.page_platform COMMAND sh -c "${_jage_web_run} --flag --autoplay-policy=no-user-gesture-required --flag --force-device-scale-factor=2 $<TARGET_FILE_DIR:jage_web_page_tests> page_tests.html")
    endif()
endif()
