add_executable(jage_core_tests
    test_base64.cpp
    test_chunk_store.cpp
    test_version.cpp
    test_diagnostics.cpp
    test_frame_budget.cpp
    test_frame_thread.cpp
    test_profiler.cpp
    test_json.cpp
    test_work.cpp
    test_detmath.cpp
    test_detmath_reduction.cpp
    test_rng.cpp
    test_geo.cpp
    test_exceptions.cpp
    test_harness.cpp
    test_test_scene.cpp
    test_command.cpp
    test_recent_lines.cpp
    test_registry.cpp
    test_memory.cpp
    test_stats.cpp
    test_manual_html.cpp
    main.cpp)
target_link_libraries(jage_core_tests PRIVATE jage::test jage::platform)
target_compile_definitions(jage_core_tests PRIVATE JAGE_CONFIGURED_SANITIZER="${JAGE_SANITIZER}")
jage_apply_warnings(jage_core_tests)
add_test(NAME core.version COMMAND jage_core_tests version)
add_test(NAME core.base64 COMMAND jage_core_tests base64)
add_test(NAME core.chunk_store COMMAND jage_core_tests chunk_store)
add_test(NAME core.diagnostics COMMAND jage_core_tests diagnostics)
add_test(NAME core.recent_lines COMMAND jage_core_tests recent_lines)
add_test(NAME core.frame_budget COMMAND jage_core_tests frame_budget)
add_test(NAME core.frame_thread COMMAND jage_core_tests frame_thread)
add_test(NAME core.profiler COMMAND jage_core_tests profiler)
add_test(NAME core.json COMMAND jage_core_tests json)
add_test(NAME core.work COMMAND jage_core_tests work)
add_test(NAME core.hash COMMAND jage_core_tests hash)
add_test(NAME core.detmath COMMAND jage_core_tests detmath)
add_test(NAME core.rng COMMAND jage_core_tests rng)
add_test(NAME core.geo COMMAND jage_core_tests geo)
add_test(NAME core.exceptions COMMAND jage_core_tests exceptions)
add_test(NAME core.harness COMMAND jage_core_tests harness)
add_test(NAME core.test_scene COMMAND jage_core_tests test_scene)
add_test(NAME core.command COMMAND jage_core_tests command)
add_test(NAME core.memory COMMAND jage_core_tests memory)
add_test(NAME core.registries COMMAND jage_core_tests registries)
add_test(NAME core.stats COMMAND jage_core_tests stats)
# the manual's Markdown as HTML: a fixture with every construct, every chapter, the refusals (manual 02, "Manual pages")
target_compile_definitions(jage_core_tests PRIVATE JAGE_MARKDOWN_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/markdown_fixture" JAGE_MANUAL_DIR="${JAGE_ROOT}/docs/manual")
add_test(NAME core.manual_html COMMAND jage_core_tests manual_html)
# the registry form's link proof and every refusal: a library of registrations nothing references, linked whole (manual 02, "Static registries")
add_library(jage_registry_fixture STATIC registry_fixture/fixture_registrations.cpp)
target_link_libraries(jage_registry_fixture PUBLIC jage::core)
jage_apply_warnings(jage_registry_fixture)
add_executable(jage_registry_link registry_fixture/link_main.cpp)
target_include_directories(jage_registry_link PRIVATE registry_fixture)
find_package(Threads REQUIRED)  # the racing registrations of the link proof
target_link_libraries(jage_registry_link PRIVATE jage::core Threads::Threads)
jage_link_whole_archives(jage_registry_link jage_registry_fixture)
jage_apply_warnings(jage_registry_link)
jage_fp_class(jage_registry_fixture jage_registry_link STRICT)
add_test(NAME core.registry_link COMMAND jage_registry_link)
# the bench's registry, session, record, comparison and baselines (manual 02, "Bench scenes")
add_executable(jage_core_bench_tests test_bench.cpp main.cpp)
target_link_libraries(jage_core_bench_tests PRIVATE jage::test jage::platform)
jage_apply_warnings(jage_core_bench_tests)
jage_fp_class(jage_core_bench_tests STRICT)
foreach(t bench bench_record bench_compare bench_baseline)
    add_test(NAME core.${t} COMMAND jage_core_bench_tests ${t})
endforeach()
# the bench's steady steps under the allocation watch, in an executable of its own: jage::test_alloc replaces operator new for it
add_executable(jage_core_bench_alloc_tests test_bench_alloc.cpp main.cpp)
target_link_libraries(jage_core_bench_alloc_tests PRIVATE jage::test jage::test_alloc jage::platform)
jage_apply_warnings(jage_core_bench_alloc_tests)
jage_fp_class(jage_core_bench_alloc_tests STRICT)
add_test(NAME core.bench_alloc COMMAND jage_core_bench_alloc_tests bench_alloc)
add_executable(jage_registry_heap test_registry_heap.cpp main.cpp)
target_link_libraries(jage_registry_heap PRIVATE jage::test jage::test_alloc jage::platform)
jage_apply_warnings(jage_registry_heap)
jage_fp_class(jage_registry_heap STRICT)
add_test(NAME core.registry_heap COMMAND jage_registry_heap registry_heap)
# The engine as a subproject of a module: separate configures and builds (manual 01, "Modules").
find_package(Python3 COMPONENTS Interpreter REQUIRED)
# no-sanitizer: properties of the build, not of instrumented code; the sanitizer test presets leave the label out (CMakePresets.json)
# module_dirs builds every library: with the outer build's type, beside its folder, the compiler cache serves the outer build's objects (manual 01, "Modules")
get_filename_component(_beside "${JAGE_BINARY_ROOT}" DIRECTORY)
get_filename_component(_outer "${JAGE_BINARY_ROOT}" NAME)
foreach(mode subproject module_dirs)
    set(_folder_${mode} "${CMAKE_CURRENT_BINARY_DIR}/module-${mode}")
    set(_type_${mode} Release)
endforeach()
set(_shares_objects OFF)
if(NOT MSVC)
    set(_shares_objects ON)
    set(_folder_module_dirs "${_beside}/${_outer}-module-dirs")
    set(_type_module_dirs $<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,Release>)
endif()
foreach(mode subproject module_dirs)
    string(REPLACE "module_dirs" "dirs" _name "${mode}")
    add_test(NAME core.module_${_name} COMMAND ${CMAKE_COMMAND}
        -DMODE=${mode} -DSOURCE_DIR=${JAGE_ROOT} -DBINARY_DIR=${_folder_${mode}} -DBUILD_TYPE=${_type_${mode}} -DSHARES_OBJECTS=${_shares_objects}
        -DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/module_fixture -DDEPS_DIR=${JAGE_DEPS_DIR} -DPYTHON=${Python3_EXECUTABLE}
        "-DPYTHON_MODULE=$<$<AND:$<BOOL:${JAGE_PYTHON_TESTS_ENABLED}>,$<BOOL:${JAGE_EXCEPTIONS}>,$<STREQUAL:${JAGE_SANITIZER},>>:${Python_EXECUTABLE}>"
        -DCXX=${CMAKE_CXX_COMPILER} -DC=${CMAKE_C_COMPILER} -DGENERATOR=${CMAKE_GENERATOR}
        -DEXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX} -DOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET} -DSANITIZER=${JAGE_SANITIZER} -DEXCEPTIONS=${JAGE_EXCEPTIONS} -DVERSION=${JAGE_VERSION} -DAPPLE_HOST=$<BOOL:${JAGE_MACOS}>
        "-DDOTNET=$<$<BOOL:${JAGE_CSHARP}>:${JAGE_DOTNET}>" "-DDOTNET_ENV=${JAGE_DOTNET_ENV}" "-DNUGET_CONFIG=${JAGE_BINARY_ROOT}/csharp/NuGet.config" "-DDOTNET_PACKAGES=${JAGE_DOTNET_PACKAGES}"
        "-DEXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}" "-DSHARED_LINKER_FLAGS=${CMAKE_SHARED_LINKER_FLAGS}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/module_fixture/run_fixture.cmake)
    set_tests_properties(core.module_${_name} PROPERTIES TIMEOUT 3600 RESOURCE_LOCK jage_deps_fetch LABELS no-sanitizer)
    jage_test_builds(core.module_${_name})
endforeach()
# a commit reconfigures the build, also after git gc packed the branch ref
add_test(NAME core.git_watch COMMAND ${CMAKE_COMMAND}
    -DSOURCE_DIR=${JAGE_ROOT} -DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/git-watch -DTEST_DIR=${CMAKE_CURRENT_SOURCE_DIR}/git_watch
    -DCXX=${CMAKE_CXX_COMPILER} -DGENERATOR=${CMAKE_GENERATOR} -P ${CMAKE_CURRENT_SOURCE_DIR}/git_watch/run_git_watch.cmake)
set_tests_properties(core.git_watch PROPERTIES TIMEOUT 600)
# the compiler cache launcher: the shared remote, off, the Apple shim keyed by its version, no launcher with the cache off
add_test(NAME core.compiler_cache COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${JAGE_ROOT} -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/compiler-cache
    -DCXX=${CMAKE_CXX_COMPILER} -DGENERATOR=${CMAKE_GENERATOR} -P ${CMAKE_CURRENT_SOURCE_DIR}/compiler_cache_fixture/run_compiler_cache.cmake)
set_tests_properties(core.compiler_cache PROPERTIES TIMEOUT 300)
# the object of one source is the same bytes in build directories of different names, as the shared compiler cache serves objects across presets (GNU-style drivers)
if(NOT MSVC)
    add_test(NAME core.object_dirs COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${JAGE_ROOT} -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/object-dirs
        -DCXX=${CMAKE_CXX_COMPILER} -DGENERATOR=${CMAKE_GENERATOR} -P ${CMAKE_CURRENT_SOURCE_DIR}/object_dirs_fixture/run_object_dirs.cmake)
    set_tests_properties(core.object_dirs PROPERTIES TIMEOUT 300)
endif()
