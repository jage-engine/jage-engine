# Jobs of a build that a test starts, never every core (manual 01, "Builds inside a test").
include_guard(GLOBAL)
set(JAGE_TEST_BUILD_JOBS 4 CACHE STRING "Jobs of a build that a test starts; ctest counts such a test as that many")

# jage_test_builds(<test>...): each named test starts a build of its own
function(jage_test_builds)
    foreach(test ${ARGN})
        set_property(TEST ${test} PROPERTY PROCESSORS ${JAGE_TEST_BUILD_JOBS})
        set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT_MODIFICATION "JAGE_TEST_BUILD_JOBS=set:${JAGE_TEST_BUILD_JOBS}")
    endforeach()
endfunction()

# In a test script: the test's jobs, or fewer where the run names a lower limit
function(jage_test_build_jobs out)
    set(jobs ${JAGE_TEST_BUILD_JOBS})
    if("$ENV{JAGE_TEST_BUILD_JOBS}" MATCHES "^[1-9][0-9]*$")
        set(jobs $ENV{JAGE_TEST_BUILD_JOBS})
    endif()
    foreach(limit CTEST_PARALLEL_LEVEL CMAKE_BUILD_PARALLEL_LEVEL)
        if("$ENV{${limit}}" MATCHES "^[1-9][0-9]*$" AND "$ENV{${limit}}" LESS jobs)
            set(jobs $ENV{${limit}})
        endif()
    endforeach()
    set(${out} ${jobs} PARENT_SCOPE)
endfunction()
