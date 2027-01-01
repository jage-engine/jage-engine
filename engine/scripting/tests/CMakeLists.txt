add_executable(jage_scripting_tests test_scripting.cpp pretended_debugger.cpp exception_boundary.cpp test_code_build.cpp test_content_hash.cpp test_gameplay_period.cpp main.cpp)
target_link_libraries(jage_scripting_tests PRIVATE jage::test jage::scripting jage::scene)
target_include_directories(jage_scripting_tests PRIVATE ${JAGE_ROOT}/engine/schema/src ${JAGE_ROOT}/engine/scripting/src)
jage_apply_warnings(jage_scripting_tests)
jage_exception_boundary(exception_boundary.cpp)
add_dependencies(jage_scripting_tests jage_testgame)
add_executable(jage_abi_bench abi_bench.cpp)
target_link_libraries(jage_abi_bench PRIVATE jage::scripting)
jage_apply_warnings(jage_abi_bench)
add_test(NAME scripting.relayout COMMAND jage_scripting_tests relayout)
add_test(NAME scripting.types COMMAND jage_scripting_tests types)
add_test(NAME scripting.reload COMMAND jage_scripting_tests reload)
add_test(NAME scripting.content_hash COMMAND jage_scripting_tests content_hash)
add_test(NAME scripting.gc_profiles COMMAND jage_scripting_tests gc_profiles)
# which profile starts the runtime with its debugger and diagnostic port (manual 22, "Diagnostics")
add_test(NAME scripting.clr_diagnostics COMMAND jage_scripting_tests clr_diagnostics)
add_test(NAME scripting.scripting COMMAND jage_scripting_tests scripting)
# the engine's CMake dotnet calls set scripting::dotnet_environment's variables too (JAGE_DOTNET_ENV, the values without a path)
if(JAGE_CSHARP)
    set(_jage_dotnet_fixed "")
    foreach(_v ${JAGE_DOTNET_ENV})
        if(_v MATCHES "^[A-Z_]+=[^/\\:]*$")
            string(APPEND _jage_dotnet_fixed " ${_v}")
        endif()
    endforeach()
    target_compile_definitions(jage_scripting_tests PRIVATE "JAGE_DOTNET_ENV_FIXED=\"${_jage_dotnet_fixed}\"")
    add_test(NAME scripting.dotnet_environment COMMAND jage_scripting_tests dotnet_environment)
endif()
# a fault of game code as one event, and the shipped row script_fault as it was (manual 22, "Faults")
add_test(NAME scripting.faults COMMAND jage_scripting_tests faults)
# a C++ module of a game's own build links its C++ runtime statically unless that build names one (manual 22, "Building")
add_test(NAME scripting.module_runtime COMMAND ${CMAKE_COMMAND} -DJAGE_ROOT=${JAGE_ROOT} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/module-runtime "-DGENERATOR=${CMAKE_GENERATOR}"
         "-DMAKE=${CMAKE_MAKE_PROGRAM}" "-DCXX=${CMAKE_CXX_COMPILER}" -P ${CMAKE_CURRENT_SOURCE_DIR}/module_runtime.cmake)
set_tests_properties(scripting.module_runtime PROPERTIES TIMEOUT 300)
# managed_call into code at the first byte of a mapping, as the runtime's stubs can be (manual 22, "Sanitizers")
if((CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin") AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|aarch64|arm64)$")
    target_sources(jage_scripting_tests PRIVATE test_foreign_code.cpp)
    add_test(NAME scripting.foreign_code COMMAND jage_scripting_tests foreign_code)
endif()
if(JAGE_CSHARP)
    add_dependencies(jage_scripting_tests jage_csharp)
    foreach(t clr_failure clr_module shutdown csharp_types clr_reload clr_lifetime clr_await clr_capture clr_statics default_world clr_gc_env)
        add_test(NAME scripting.${t} COMMAND jage_scripting_tests ${t})
    endforeach()
    # a project's C# compiled with the pinned SDK the test binary finds from the build tree (manual 39)
    add_test(NAME scripting.code_build COMMAND jage_scripting_tests code_build)
    # the timeout is a hang guard (manual 01)
    set_tests_properties(scripting.code_build PROPERTIES TIMEOUT 2900)
    jage_test_builds(scripting.code_build)
    # the engine's copy of CoreCompile's Inputs and Outputs against the pinned SDK's (manual 39, "The sources hash")
    add_test(NAME scripting.core_compile_copy COMMAND ${CMAKE_COMMAND} -DMODE=core_compile_copy
        -DSDK_TARGETS=${JAGE_DOTNET_HOME}/sdk/${JAGE_DOTNET_SDK_VERSION}/Roslyn/Microsoft.CSharp.Core.targets -DPROPS=${JAGE_ROOT}/csharp/Directory.Build.props
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the analyser that keeps Unity's names out of Jage.Runtime and Jage.Testing (JAGE0005)
    add_test(NAME scripting.surface_names COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=surface_names -DPROJECT=${JAGE_ROOT}/tests/analyzers/surface-names
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/surface-names -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the generator's refusal of a shared component beyond 8 bytes (JAGE0006)
    add_test(NAME scripting.shared_components COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=shared_components -DPROJECT=${JAGE_ROOT}/tests/analyzers/shared-components
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/shared-components -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # a game project's compile diagnostics: a missing using is the compiler's unknown type, a system's interpolated Log line no JAGE0001
    # every analyser id once, and each in manual 22's id table
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    jage_python_test(NAME scripting.diagnostic_ids COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/diagnostic_ids.py ${JAGE_ROOT})
    add_test(NAME scripting.compile_diagnostics COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=compile_diagnostics
        -DMISSING=${JAGE_ROOT}/tests/analyzers/missing-using -DLOGGING=${JAGE_ROOT}/tests/analyzers/system-log -DCREATING=${JAGE_ROOT}/tests/analyzers/system-create -DCONVERTING=${JAGE_ROOT}/tests/analyzers/system-conversions -DTWEENCB=${JAGE_ROOT}/tests/analyzers/tween-callbacks
        -DSENDS=${JAGE_ROOT}/tests/analyzers/discarded-sends
        -DREACHING=${JAGE_ROOT}/tests/analyzers/system-reach -DMARKING=${JAGE_ROOT}/tests/analyzers/allocation-marks -DSEVERITY=${JAGE_ROOT}/tests/analyzers/reached-severity -DLONE=${JAGE_ROOT}/tests/analyzers/lone-handler -DNEWVALUES=${JAGE_ROOT}/tests/analyzers/new-defaults
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/compile-diagnostics -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the generator's refusal of [NotSaved] outside a component (JAGE0007)
    add_test(NAME scripting.save_marks COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=save_marks -DPROJECT=${JAGE_ROOT}/tests/analyzers/save-marks
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/save-marks -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the generator's refusal of Admission = true off a client-to-server event (JAGE0008)
    add_test(NAME scripting.admission_marks COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=admission_marks -DPROJECT=${JAGE_ROOT}/tests/analyzers/admission-marks
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/admission-marks -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the generator's refusal of Buffer<T> in [TelemetryEvent] and clean codegen for Entity, FixedList, FixedString, alias enums and nested structs (JAGE0015)
    add_test(NAME scripting.telemetry_fields COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=telemetry_fields -DPROJECT=${JAGE_ROOT}/tests/analyzers/telemetry-fields
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/telemetry-fields -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the analyser's refusal of World.IsVisualReady inside simulation systems (JAGE0009)
    add_test(NAME scripting.presentation_state COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=presentation_state -DPROJECT=${JAGE_ROOT}/tests/analyzers/presentation-state
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/presentation-state -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the generator's refusal of invalid [Migration] steps, duplicates and ladder gaps (JAGE0010)
    add_test(NAME scripting.migration_marks COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=migration_marks -DPROJECT=${JAGE_ROOT}/tests/analyzers/migration-marks
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/migration-marks -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.sequence_actions COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=sequence_actions -DPROJECT=${JAGE_ROOT}/tests/analyzers/sequence-actions -DPROJECT_KINDS=${JAGE_ROOT}/tests/analyzers/sequence-kinds
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/sequence-actions -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the analyser's refusal of inspector attributes the inspector cannot honour (JAGE0013)
    add_test(NAME scripting.inspector_marks COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=inspector_marks -DPROJECT=${JAGE_ROOT}/tests/analyzers/inspector-marks
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/inspector-marks -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
endif()
# the C++ test game's world hash after 600 fixed steps of 60 Hz, the same on every target: arm64 macOS, x86-64 Linux and Windows, wasm32 under Node (manual 02, "Floating point")
add_test(NAME scripting.player_hash COMMAND jage_testgame_player --game cpp --steps 600)
set_tests_properties(scripting.player_hash PROPERTIES PASS_REGULAR_EXPRESSION "^hash c0018af400e664e2 entities 213 steps 600")
# the C# test game in the web module, on Mono's browser runtime under Node: the same hash (manual 22, "C# in the browser")
if(EMSCRIPTEN AND JAGE_WEB_CSHARP)
    add_test(NAME scripting.browser_entropy COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} "${JAGE_ROOT}/tests/testgame/web/entropy.mjs")
    add_test(NAME scripting.player_hash_cs COMMAND jage_testgame_player --game cs --steps 600 --assemblies $<TARGET_PROPERTY:jage_testgame_cs_web,JAGE_WEB_CSHARP_ASSEMBLIES>)
    set_tests_properties(scripting.player_hash_cs PROPERTIES PASS_REGULAR_EXPRESSION "\nhash c0018af400e664e2 entities 213 steps 600")
endif()
if(NOT "cli" IN_LIST JAGE_LEFT_OUT_SUBSYSTEMS)
    add_test(NAME scripting.generator_deterministic COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=generator
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/generator -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
endif()
if(JAGE_CSHARP)
    # every assembly the C# build declares records its PDB and its documents under /_/, no machine path (manual 22)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)  # python.org on Windows installs python.exe, no python3
    jage_python_test(NAME scripting.csharp_pathmap COMMAND -I ${JAGE_ROOT}/tools/ci/check_assembly_paths.py ${JAGE_BINARY_ROOT}/csharp/bin --declared ${JAGE_BINARY_ROOT}/csharp/assemblies.txt Jage.Runtime.dll TestGame.dll)
    # the XML documentation beside Jage.Runtime and Jage.Testing that IDEs show on hover (manual 22, "IDE help")
    jage_python_test(NAME scripting.csharp_docs COMMAND -I ${JAGE_ROOT}/tools/ci/check_csharp_docs.py ${JAGE_BINARY_ROOT}/csharp/bin)
    # the check on copies of TestGame.dll, one case for each outcome manual 22 lists for the self-test
    jage_python_test(NAME scripting.csharp_pathmap_self_test COMMAND -I ${JAGE_ROOT}/tools/ci/check_assembly_paths.py --self-test ${JAGE_BINARY_ROOT}/csharp/bin)
    # every dotnet call of the engine in a temp folder of its own, gone with the call (manual 01, "Temp folders")
    add_test(NAME scripting.dotnet_temp COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=dotnet_temp -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    set_tests_properties(scripting.dotnet_temp PROPERTIES TIMEOUT 600)
endif()
if(JAGE_CSHARP)
    set(_player "")
    if(JAGE_CSHARP_AOT)
        set(_player "-DPLAYER=$<TARGET_FILE:jage_testgame_player>")
    endif()
    foreach(mode parity gc)
        set(_steps "")
        if(mode STREQUAL "gc" AND NOT JAGE_SANITIZER STREQUAL "")
            set(_steps -DSTEPS=3600)  # a minute at 60 Hz under a sanitizer, whose pause and heap figures measure the sanitizer; the ten-minute soak is for the plain presets
        endif()
        add_test(NAME scripting.${mode} COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> ${_player} ${_steps} -DMODE=${mode} -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    endforeach()
    # copies of Jage.Runtime.dll and of the ahead-of-time player with one other layout and with a type the engine lacks (manual 22, "Engine.Attach")
    set(_ahead "")
    if(JAGE_CSHARP_AOT)
        set(_ahead $<TARGET_FILE:jage_testgame_player>)
    endif()
    jage_python_test(NAME scripting.csharp_other_build COMMAND -I ${CMAKE_CURRENT_SOURCE_DIR}/csharp_other_build.py $<TARGET_FILE:jage> ${JAGE_BINARY_ROOT}/csharp/bin ${CMAKE_CURRENT_BINARY_DIR}/csharp-other-build ${_ahead})
    jage_dotnet_tests(LEAKS_OFF TESTS scripting.csharp_other_build)
    if(JAGE_CSHARP_AOT AND UNIX)
        # started through a parent that leaves SIGUSR1 at the default action with SA_SIGINFO, then collections suspend a spinning thread
        add_test(NAME scripting.inherited_signal COMMAND ${CMAKE_COMMAND} "-DEXEC=$<TARGET_FILE:jage_platform_tests>;signal-exec" ${_player} -DMODE=inherited_signal
            -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
        set_tests_properties(scripting.inherited_signal PROPERTIES TIMEOUT 120 LABELS "notsan")
        jage_dotnet_tests(LEAKS_OFF TESTS scripting.inherited_signal)
    endif()
endif()
if(JAGE_CSHARP)
    # the C# test runner: the passing fixtures must pass, the fixture that fails on purpose must fail (tests/testrunner)
    set(_runner_fixture "${JAGE_BINARY_ROOT}/csharp/bin/RunnerFixture.dll")
    add_test(NAME scripting.await_frames COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter AwaitFrames)
    add_test(NAME scripting.await_frames_determinism COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=await_determinism
        -DFIXTURE=${_runner_fixture} -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.system_alloc_under_gc COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=system_alloc_under_gc
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the hook gives up after 20 rounds of at most 4 s; the timeout ends a runner that hangs
    set_tests_properties(scripting.system_alloc_under_gc PROPERTIES TIMEOUT 300)
    add_test(NAME scripting.test_runner COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerPassing)
    # alone and as the first of its run, where unoptimised code would still allocate
    add_test(NAME scripting.test_runner_optimised COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerPassingOptimised)
    add_test(NAME scripting.test_runner_failures COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_failures -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_relative_assembly COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_relative_assembly
        -DFIXTURE=${_runner_fixture} -DPROJECT=${JAGE_BINARY_ROOT}/player/testgame-project -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_project COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerProject
        --project ${JAGE_BINARY_ROOT}/player/testgame-project)
    add_test(NAME scripting.test_runner_relative_project COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_relative_project -DFIXTURE=${_runner_fixture}
        -DPROJECT=${JAGE_ROOT}/tests/toolgame -DOUT=${CMAKE_CURRENT_BINARY_DIR}/runner_relative_project -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_package_asset COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_package_asset -DFIXTURE=${_runner_fixture}
        -DPROJECT=${JAGE_ROOT}/tests/toolgame -DOUT=${CMAKE_CURRENT_BINARY_DIR}/runner_package_asset -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_audio_clip COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_audio_clip -DFIXTURE=${_runner_fixture}
        -DPROJECT=${JAGE_ROOT}/tests/toolgame -DTONE=${JAGE_ROOT}/engine/assets/tests/fixtures/audio/tone.ogg
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/runner_audio_clip -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_net_teardown COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerNetTeardown)
    # a sanitizer's allocator keeps freed memory back, so its figures say nothing here
    if(JAGE_SANITIZER STREQUAL "")
        add_test(NAME scripting.test_runner_world_memory COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerWorldMemory)
        jage_dotnet_tests(LEAKS_OFF TESTS scripting.test_runner_world_memory)
    endif()
    add_test(NAME scripting.test_runner_memory COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_memory -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # `new T()` of every generated type against its registered defaults, and text stored without its zeros (manual 22, "New values")
    add_test(NAME scripting.new_values COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerNewValues)
    add_test(NAME scripting.clip_contacts COMMAND $<TARGET_FILE:jage> script test --assembly ${_runner_fixture} --filter RunnerClipContacts)
    set_tests_properties(scripting.clip_contacts PROPERTIES ENVIRONMENT "JAGE_TEST_MODEL=${JAGE_ROOT}/engine/animation/tests/fixtures/adventurer.glb")
    # every shipped screen and planted mistakes under the .NET SDK's validator with the schema `jage script build` writes (manual 13, "The words of a screen")
    if(NOT JAGE_PROFILE STREQUAL "server")
        set(_markup "${JAGE_ROOT}/templates,${JAGE_ROOT}/engine/framework/assets,${JAGE_ROOT}/engine/framework/starter,${JAGE_ROOT}/engine/editor/tests/fixtures,${JAGE_ROOT}/engine/player/tests/fixtures,${JAGE_ROOT}/engine/ui/tests/fixtures,${JAGE_ROOT}/tests")
        add_test(NAME scripting.ui_schema COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=ui_schema -DFIXTURE=${_runner_fixture} "-DMARKUP=${_markup}"
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/ui_schema -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
        jage_dotnet_tests(LEAKS_OFF TESTS scripting.ui_schema)
    endif()
    add_test(NAME scripting.test_runner_game_beside COMMAND $<TARGET_FILE:jage> script test --assembly "${JAGE_BINARY_ROOT}/csharp/bin/RunnerBeside.dll")
    add_test(NAME scripting.test_runner_assume COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_assume -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the JIT's arm64 defect: a long loop with a large frame returns, and the pinned runtime still needs the setting (manual 22, "The JIT on arm64")
    set(_jage_arm64 OFF)
    if(JAGE_DOTNET_RID MATCHES "arm64$")
        set(_jage_arm64 ON)
    endif()
    add_test(NAME scripting.jit_loop COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=jit_loop -DFIXTURE=${_runner_fixture} -DARM64=${_jage_arm64}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_list COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_list -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    add_test(NAME scripting.test_runner_names COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=runner_names -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # the .NET runtimes keep their allocations until exit, like the Python interpreter (engine/python/tests): these hosts run without a leak check
    set(_jage_scripting_leaks_off)
    foreach(t clr_failure clr_module shutdown csharp_types clr_reload clr_lifetime clr_await clr_capture clr_statics default_world clr_gc_env parity gc await_frames await_frames_determinism test_runner test_runner_optimised
              test_runner_failures test_runner_assume jit_loop test_runner_list test_runner_names test_runner_memory test_runner_project test_runner_relative_assembly test_runner_relative_project test_runner_package_asset test_runner_audio_clip test_runner_game_beside test_runner_net_teardown
              new_values clip_contacts surface_names shared_components save_marks admission_marks presentation_state migration_marks reload system_alloc_under_gc types)
        list(APPEND _jage_scripting_leaks_off scripting.${t})
    endforeach()
    jage_dotnet_tests(LEAKS_OFF TESTS ${_jage_scripting_leaks_off})
    # the check itself: a host with the requirement on and no marker must refuse the runtime and name the function (manual 22, "Sanitizers")
    add_test(NAME scripting.dotnet_env_refused COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=dotnet_env_refused -DFIXTURE=${_runner_fixture}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    # its host with the marker runs in the environment of test_runner_assume; the refusal clears it again
    jage_dotnet_tests(LEAKS_OFF TESTS scripting.dotnet_env_refused)
endif()
if(JAGE_CSHARP)
    # [Tool] methods of a game and its package through the CLI, the editor command and MCP (tests/toolgame, manual 22 "Tools")
    add_test(NAME scripting.tools COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DMODE=tools -DPROJECT=${JAGE_ROOT}/tests/toolgame
        -DOUT=${CMAKE_CURRENT_BINARY_DIR}/tools -P ${CMAKE_CURRENT_SOURCE_DIR}/checks.cmake)
    set_tests_properties(scripting.tools PROPERTIES TIMEOUT 900)
    jage_dotnet_tests(LEAKS_OFF TESTS scripting.tools)
    add_test(NAME scripting.code_packages COMMAND jage_scripting_tests code_packages)
    set_tests_properties(scripting.code_packages PROPERTIES TIMEOUT 2900)
    jage_test_builds(scripting.code_packages)
endif()
