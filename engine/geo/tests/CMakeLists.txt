add_executable(jage_geo_tests test_geo.cpp main.cpp)
# the whole archive: the `geo` command, the scenario and the probe are static registrations nothing references
target_link_libraries(jage_geo_tests PRIVATE jage::test "$<LINK_LIBRARY:WHOLE_ARCHIVE,jage::geo>" jage::sim jage::ecs jage::scene jage::platform)
target_compile_definitions(jage_geo_tests PRIVATE JAGE_GEO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
jage_apply_warnings(jage_geo_tests)
foreach(t testset origin listeners determinism snapshot cli probe run)
    add_test(NAME geo.${t} COMMAND jage_geo_tests ${t})
endforeach()
