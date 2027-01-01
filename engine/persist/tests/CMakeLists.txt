add_executable(jage_persist_tests test_persist.cpp test_android_data.cpp test_hosted.cpp test_open_server.cpp test_places.cpp test_weather_way.cpp test_one_step.cpp main.cpp)
# the whole archive: the commands, probes and schema registrations are static registrations nothing references
target_link_libraries(jage_persist_tests PRIVATE jage::test "$<LINK_LIBRARY:WHOLE_ARCHIVE,jage::persist>" jage::build jage::water)
# the place mappers of tween and physics and the origin's move register statically (persist.places)
jage_link_whole_archives(jage_persist_tests jage_tween jage_physics jage_geo jage_navigation)
target_include_directories(jage_persist_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../platform/src/android ${CMAKE_CURRENT_SOURCE_DIR}/../../build/tests)
jage_apply_warnings(jage_persist_tests)
foreach(t weather_way one_step hosted kv kv_writer save_migration save_model records updater token_parity places)
    add_test(NAME persist.${t} COMMAND jage_persist_tests ${t})
endforeach()
# golden connect tokens, which the engine issues byte for byte
set_property(TEST persist.token_parity APPEND PROPERTY ENVIRONMENT "JAGE_TOKEN_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/tokens")
add_executable(jage_kv_bench kv_bench.cpp)
target_link_libraries(jage_kv_bench PRIVATE jage::persist)
jage_apply_warnings(jage_kv_bench)
# every shipped save version loads against this build
add_test(NAME persist.shipped_saves COMMAND jage_persist_tests save check ${CMAKE_CURRENT_SOURCE_DIR}/saves)
