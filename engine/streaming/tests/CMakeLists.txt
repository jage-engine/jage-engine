add_executable(jage_streaming_tests test_streaming.cpp test_acceptance.cpp test_package.cpp test_client_type.cpp test_client_package.cpp test_package_acceptance.cpp test_residency.cpp test_graph.cpp test_layers.cpp test_convert.cpp main.cpp)
# the pack format for the verified read
target_link_libraries(jage_streaming_tests PRIVATE jage::test jage::scene jage::platform jage::jobs jage::build jage::geo)
# the physics components (Collider, RigidBody, FollowCamera) are what the generated chunks and the reference cases hold
jage_link_whole_archives(jage_streaming_tests jage_streaming jage_physics)
jage_apply_warnings(jage_streaming_tests)
foreach(t format generate index validate package residency graph layers client convert)
    add_test(NAME streaming.${t} COMMAND jage_streaming_tests ${t})
endforeach()
# the large-world test world (1024 chunks, 290 596 entities); the sanitizer builds run an 8 x 8 world (jage::test::sanitized())
add_test(NAME streaming.acceptance COMMAND jage_streaming_tests acceptance)
add_test(NAME streaming.package_acceptance COMMAND jage_streaming_tests package_acceptance)
set_tests_properties(streaming.acceptance streaming.package_acceptance PROPERTIES TIMEOUT 1800 RUN_SERIAL TRUE)
