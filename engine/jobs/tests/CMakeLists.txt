add_executable(jage_jobs_tests test_jobs.cpp main.cpp)
target_link_libraries(jage_jobs_tests PRIVATE jage::test jage::jobs)
jage_apply_warnings(jage_jobs_tests)
add_test(NAME jobs.basic COMMAND jage_jobs_tests basic)
add_test(NAME jobs.parallel COMMAND jage_jobs_tests parallel)
add_test(NAME jobs.size COMMAND jage_jobs_tests size)  # the pool size from hardware, affinity, CPU quota and --jobs or JAGE_JOBS
add_test(NAME jobs.schedule COMMAND jage_jobs_tests schedule)  # nested phases keep the outer counters
add_test(NAME jobs.stress COMMAND jage_jobs_tests stress)
add_test(NAME jobs.wait COMMAND jage_jobs_tests wait)  # a wait sleeps, wakes for its counter and for jobs, and lends its priority
add_test(NAME jobs.steal COMMAND jage_jobs_tests steal)  # every job exactly once with growth, steals and foreign pushes
add_test(NAME jobs.bench COMMAND jage_jobs_tests bench)  # One million entities integrate inside the bound
add_test(NAME jobs.idle COMMAND jage_jobs_tests idle)  # idle workers park, wake per job, spin when asked
add_test(NAME jobs.outside COMMAND jage_jobs_tests outside)  # a thread outside the pool runs its own parallel_for while the only worker waits on it
add_test(NAME jobs.exit COMMAND jage_jobs_tests exit)  # exit with the pool running, from main and from a worker
set_tests_properties(jobs.exit PROPERTIES TIMEOUT 300)
# sanitizer builds run the bench with fewer rounds and no timing bound
if(NOT JAGE_SANITIZER STREQUAL "")
    target_compile_definitions(jage_jobs_tests PRIVATE JAGE_JOBS_TEST_SANITIZED=1)
endif()
