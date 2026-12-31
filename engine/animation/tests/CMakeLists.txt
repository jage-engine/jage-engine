include(JageHandcraft)
add_executable(jage_animation_tests test_animation.cpp test_acceptance.cpp test_clock.cpp test_locomotion.cpp test_movement.cpp test_gait.cpp test_posture.cpp test_motion_matching.cpp test_warp.cpp test_constraints.cpp test_full_body_ik.cpp test_ik.cpp test_hands.cpp test_traversal.cpp test_twist.cpp test_contacts.cpp test_rewind.cpp main.cpp)
# the whole archive: the components, the systems, the command and the probes are static registrations
target_link_libraries(jage_animation_tests PRIVATE jage::test "$<LINK_LIBRARY:WHOLE_ARCHIVE,jage::animation>" jage::scene jage::sim jage::jobs jage::replication jage::persist jage::audio)
jage_apply_warnings(jage_animation_tests)
target_compile_definitions(jage_animation_tests PRIVATE JAGE_ANIMATION_FIXTURES="${JAGE_ROOT}/engine/animation/tests/fixtures" JAGE_ASSETS_MODEL_FIXTURES="${JAGE_ROOT}/engine/assets/tests/fixtures/model" JAGE_HANDCRAFT_DIR="${JAGE_HANDCRAFT_DIR}")
target_link_libraries(jage_animation_tests PRIVATE jage::third_person jage::renderer jage::physics)  # MeshRenderer and SkinnedMesh: the part entities of an appearance
target_link_libraries(jage_animation_tests PRIVATE jage::animation_rewind)
foreach(t clips graphs system rigs acceptance clock locomotion movement gait posture distance motion_matching warp constraints full_body_ik ik interaction lod hands traversal twist contacts rewind)
    add_test(NAME animation.${t} COMMAND jage_animation_tests ${t})
endforeach()
