# The bridge test runs headless against the Blender on the PATH; CI installs the pinned one (tools/ci/blender.sh) and sets
# JAGE_REQUIRE_BLENDER, so a runner without it fails the configure instead of skipping the test.
find_program(JAGE_BLENDER blender)
if(NOT JAGE_BLENDER AND DEFINED ENV{JAGE_REQUIRE_BLENDER})
    message(FATAL_ERROR "JAGE_REQUIRE_BLENDER is set and no blender is on the PATH (tools/ci/blender.sh installs the pinned Blender)")
endif()
if(JAGE_BLENDER)
    set(JAGE_BRIDGE_PROJECT "${JAGE_BINARY_ROOT}/blender-bridge-project")
    add_test(NAME tools.blender_bridge COMMAND ${JAGE_BLENDER} -b --factory-startup --python ${CMAKE_CURRENT_SOURCE_DIR}/test_bridge.py -- "${JAGE_BRIDGE_PROJECT}" $<TARGET_FILE:jage>)
    set_tests_properties(tools.blender_bridge PROPERTIES PASS_REGULAR_EXPRESSION "bridge-test-ok" FIXTURES_SETUP blender_bridge_project ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    # what the watcher does with the exported files: every glTF and the prefab import and no issue is left
    add_test(NAME tools.blender_bridge_import COMMAND jage assets scan --project "${JAGE_BRIDGE_PROJECT}")
    set_tests_properties(tools.blender_bridge_import PROPERTIES PASS_REGULAR_EXPRESSION "[0-9]+ assets, [0-9]+ imported, 0 with issues" FAIL_REGULAR_EXPRESSION "  issue " FIXTURES_REQUIRED blender_bridge_project)
    # the model export: jage model-export writes the greybox as .glb and .fbx, and Blender imports both with the expected counts and a 1 m cube at 1 m
    set(JAGE_EXPORT_DIR "${JAGE_BINARY_ROOT}/blender-export")
    add_test(NAME tools.blender_export_source COMMAND jage_assets_tests export_blender_input)
    set_tests_properties(tools.blender_export_source PROPERTIES ENVIRONMENT "JAGE_EXPORT_DIR=${JAGE_EXPORT_DIR}" FIXTURES_SETUP blender_export_source)
    add_test(NAME tools.blender_export_import COMMAND ${JAGE_BLENDER} -b --factory-startup --python-exit-code 1 --python ${CMAKE_CURRENT_SOURCE_DIR}/test_export_import.py -- $<TARGET_FILE:jage> "${JAGE_EXPORT_DIR}")
    set_tests_properties(tools.blender_export_import PROPERTIES PASS_REGULAR_EXPRESSION "export-import-ok" FIXTURES_REQUIRED blender_export_source ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
endif()
# the return direction: blender.open writes a scene entity's model into the exchange folder, the add-on opens it and sends an edit back
# over the same asset, which keeps its id and the scene's reference
if(JAGE_BLENDER)
    add_test(NAME tools.blender_return COMMAND ${JAGE_BLENDER} -b --factory-startup --python-exit-code 1 --python ${CMAKE_CURRENT_SOURCE_DIR}/test_return.py --
        $<TARGET_FILE:jage> "${JAGE_BINARY_ROOT}/blender-return-project" "${JAGE_ROOT}/engine/assets/tests/fixtures/model/scene.glb")
    set_tests_properties(tools.blender_return PROPERTIES PASS_REGULAR_EXPRESSION "return-test-ok" FIXTURES_SETUP blender_return_project ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    # the launch: Blender starts detached with the add-on and imports a greybox's exchange (POSIX: the wrapper is a shell script)
    if(NOT WIN32)
        file(MAKE_DIRECTORY "${JAGE_BINARY_ROOT}/blender-launch")
        add_test(NAME tools.blender_launch COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DBLENDER=${JAGE_BLENDER} -DPROJECT=${JAGE_BINARY_ROOT}/blender-return-project
            -DWORK=${JAGE_BINARY_ROOT}/blender-launch -P ${CMAKE_CURRENT_SOURCE_DIR}/launch_blender.cmake)
        set_tests_properties(tools.blender_launch PROPERTIES PASS_REGULAR_EXPRESSION "blender-launch-ok" FIXTURES_REQUIRED blender_return_project ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
    endif()
endif()
# without a Blender the command fails with a named reason, never silently
add_test(NAME tools.blender_open_without_blender COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DPROJECT=${JAGE_BINARY_ROOT}/blender-missing-project
    -DFIXTURE=${JAGE_ROOT}/engine/assets/tests/fixtures/model/scene.glb -P ${CMAKE_CURRENT_SOURCE_DIR}/open_without_blender.cmake)
# the script of `jage textureset script --tool blender` bakes a painted cube without a window, and the engine shows the set on it
find_package(Python3 COMPONENTS Interpreter REQUIRED)
jage_python_test(NAME tools.blender_texture_set COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/test_texture_set.py $<TARGET_FILE:jage> "${JAGE_BLENDER}")
set_tests_properties(tools.blender_texture_set PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};PYTHONDONTWRITEBYTECODE=1")
