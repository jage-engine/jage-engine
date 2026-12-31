add_executable(jage_test_tests test_reference.cpp test_timing.cpp test_gpu.cpp test_alloc.cpp test_project.cpp test_selection.cpp test_temp.cpp test_tolerance.cpp test_git.cpp test_child_limit.cpp main.cpp)
target_link_libraries(jage_test_tests PRIVATE jage::test jage::test_alloc)
jage_apply_warnings(jage_test_tests)
if(JAGE_CSHARP)
    target_compile_definitions(jage_test_tests PRIVATE JAGE_TEST_CSHARP=1)
endif()
if(NOT WIN32)
    # a shared library's allocations, which the watch leaves out of the executable's own (a DLL never reaches the replacement)
    add_library(jage_test_alloc_library SHARED alloc_library.cpp)
    jage_apply_warnings(jage_test_alloc_library)
    target_link_libraries(jage_test_tests PRIVATE jage_test_alloc_library)
    target_compile_definitions(jage_test_tests PRIVATE JAGE_TEST_ALLOC_LIBRARY=1)
endif()
# the one rule of every reference test (manual 15, "Reference images"): a missing file fails and names it, the switch writes, CI never does
add_test(NAME test.reference COMMAND jage_test_tests reference)
# values within stated bounds and their .f32, .f64 and .u32 reference files (manual 15, "Reference images"): one test per rule
add_test(NAME test.tolerance COMMAND jage_test_tests tolerance)
# the one rule of every timing bound (manual 02, "Timing bounds"): measured again after a calm moment, failed by two misses, printed with the load
add_test(NAME test.timing COMMAND jage_test_tests timing)
# the first guard of a process, alone in it, never waits for the load figure (manual 02, "Timing bounds")
add_test(NAME test.first_guard COMMAND jage_test_tests timing.a_first_hang_guard_in_a_process_returns_within_milliseconds)
# the retry rule of work on a shared GPU: a run whose every failed command buffer names the GPU's own recovery runs once more (manual 08, "Failed command buffers")
add_test(NAME test.gpu COMMAND jage_test_tests gpu)
# the allocation watch (manual 02, "Allocation watch"): counts and bytes between two marks; where it cannot count it says why
add_test(NAME test.alloc COMMAND jage_test_tests alloc)
# the one way a test copies a project (manual 01, "Test layouts"): no cache/, no hold lock, no per-process file of another run
add_test(NAME test.project COMMAND jage_test_tests project)
# the runner's selection (manual 02): <suite>.<name> runs one test, a missing one of an existing suite fails, a path with dots is left alone; JAGE_TEST_PART runs every n-th test of a suite; skipped tests are counted (manual 01, "Test presets"); a refused start fails its test (manual 02, "Refused starts")
add_test(NAME test.selection COMMAND jage_test_tests selection selection_parts)
# scoped temp folders: RAII removal, read-only cleanup, JAGE_KEEP_TEST_TEMP=1 and dead-owner sweep (manual 01, 02)
add_test(NAME test.temp COMMAND jage_test_tests temp)
# git on a test's own repository (manual 01, "Git in tests"): the caller's GIT_ variables and configuration never reach it, its repository stays as it was
add_test(NAME test.git COMMAND jage_test_tests git)
# a program a test started and that stands (manual 01, "Test limits"): ended before the test's own limit, by name and with its output, and the suite runs on
add_test(NAME test.child_limit COMMAND jage_test_tests child_limit)
