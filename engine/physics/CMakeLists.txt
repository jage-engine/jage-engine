# jage::physics - rigid bodies, colliders, forces, contacts, queries, character moves and the pose history on Jolt (manual
# chapter 35); Jolt is included only by the sources in src/, its types never reach the public header.
include(JageJolt)
add_library(jage_physics STATIC src/plane.cpp src/tiles.cpp src/tilesets.cpp src/world.cpp src/physical_animation.cpp src/shapes.cpp src/queries.cpp src/motor.cpp src/follow.cpp src/simulation.cpp src/physics_commands.cpp src/blocks.cpp src/blocks_bench.cpp src/ground.cpp src/standing.cpp src/abi_physics.cpp src/joints.cpp src/body_queries.cpp src/snapshot.cpp src/weld.cpp src/materials.cpp src/contacts.cpp src/project_loader.cpp)
add_library(jage::physics ALIAS jage_physics)
target_include_directories(jage_physics PUBLIC include)
target_link_libraries(jage_physics PUBLIC jage::core jage::schema jage::ecs jage::sim jage::scene jage::jobs PRIVATE jage::animation jage::platform jage::csg jage::scripting jage::jolt)
target_compile_definitions(jage_physics PRIVATE JAGE_JOLT_VERSION_STRING="${JAGE_JOLT_VERSION}")
jage_apply_warnings(jage_physics)
# jage::physics_assets - the meshes of colliders and CsgBodies from a project's asset database (manual 35, "Shapes"); apart from jage::physics, so the
# server profile, which has no asset database, links physics without the assets and the GPU libraries behind them.
add_library(jage_physics_assets STATIC src/document_meshes.cpp src/project_materials.cpp src/project_tilesets.cpp src/ragdoll.cpp)
add_library(jage::physics_assets ALIAS jage_physics_assets)
target_link_libraries(jage_physics_assets PUBLIC jage::physics jage::animation jage::assets jage::csg PRIVATE jage::scene jage::platform)
jage_apply_warnings(jage_physics_assets)

# Only clients register the Jolt soft body with the renderer.
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_cloth_render STATIC src/cloth.cpp)
    target_include_directories(jage_cloth_render PUBLIC include)
    target_link_libraries(jage_cloth_render PUBLIC jage::renderer PRIVATE jage::physics jage::jolt)
    target_compile_definitions(jage_cloth_render PRIVATE JAGE_CLOTH)
    jage_apply_warnings(jage_cloth_render)
endif()
