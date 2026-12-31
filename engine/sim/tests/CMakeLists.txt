add_executable(jage_sim_tests test_sim.cpp test_snapshot.cpp test_run.cpp main.cpp)
# the whole archive: the `sim` command and the probe are static registrations nothing references
target_link_libraries(jage_sim_tests PRIVATE jage::test "$<LINK_LIBRARY:WHOLE_ARCHIVE,jage::sim>" jage::ecs jage::platform)
jage_apply_warnings(jage_sim_tests)
# the steps-per-second acceptance bounds hold without a sanitizer only
if(NOT JAGE_SANITIZER STREQUAL "")
    target_compile_definitions(jage_sim_tests PRIVATE JAGE_SIM_TEST_SANITIZED=1)
endif()
foreach(t clock text state rates order control presentation errors determinism cli bench snapshot record replay runlog runcli)
    add_test(NAME sim.${t} COMMAND jage_sim_tests ${t})
endforeach()
