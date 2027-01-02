# jage::script_bindings - the engine services of the script ABI (manual chapter 22, "Engine services"): the UI runtime, input,
# the application, the scene flow, assets and the renderer's runtime API behind the table's service functions. Not in the
# server profile, which has no UI, renderer, scenes or assets: there the process answers for itself (abi_process.cpp) and every other row is absent.
add_library(jage_script_bindings STATIC src/bindings.cpp src/ui_bindings.cpp src/world_commands.cpp src/world_bench.cpp src/input_bindings.cpp src/app_bindings.cpp
    src/scene_bindings.cpp src/asset_bindings.cpp src/render_bindings.cpp src/ui_documents.cpp)
add_library(jage::script_bindings ALIAS jage_script_bindings)
target_include_directories(jage_script_bindings PUBLIC include)
target_link_libraries(jage_script_bindings PUBLIC jage::scripting jage::ui jage::ui_world jage::renderer jage::vfx jage::scene jage::assets jage::animation jage::platform jage::text jage::build PRIVATE jage::physics_assets jage::audio jage::water)
# Vegetation.SetCells, GetCells and Stats reach the drawn cells (manual 48, "C#"); the server profile has no renderer twin
if(NOT JAGE_PROFILE STREQUAL "server")
    target_link_libraries(jage_script_bindings PRIVATE jage::vegetation_render)
    target_compile_definitions(jage_script_bindings PRIVATE JAGE_SCRIPT_VEGETATION=1)
endif()
jage_apply_warnings(jage_script_bindings)

if(JAGE_BUILD_TESTS AND NOT "engine/scripting/bindings/tests" IN_LIST JAGE_LEFT_OUT_SUBSYSTEMS)
    add_subdirectory(tests)
endif()

add_library(jage_framework_bindings STATIC src/framework_bindings.cpp src/framework_settings.cpp src/achievement_bindings.cpp src/framework_platform.cpp)
add_library(jage::framework_bindings ALIAS jage_framework_bindings)
target_link_libraries(jage_framework_bindings PUBLIC jage::framework PRIVATE jage::script_bindings jage::replication jage::persist jage::audio)
jage_apply_warnings(jage_framework_bindings)
