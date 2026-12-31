# jage::navigation - navigation meshes baked per tile by Recast, a mesh per agent profile with link chains in a stable order and own
# queries ordered by stable polygon ids (manual chapter 47); Recast and Detour are included only by src/recast.hpp.
include(JageRecast)
add_library(jage_navigation STATIC src/components.cpp src/bake.cpp src/layers.cpp src/tileset.cpp src/mesh.cpp src/query.cpp src/graph.cpp src/scenes.cpp src/world.cpp src/scene_tiles.cpp src/residency_listener.cpp src/nav_commands.cpp src/requests.cpp src/agents.cpp src/obstacles.cpp src/links.cpp src/abi_navigation.cpp src/bench.cpp)
add_library(jage::navigation ALIAS jage_navigation)
target_include_directories(jage_navigation PUBLIC include)
target_link_libraries(jage_navigation PUBLIC jage::core jage::schema jage::ecs jage::sim jage::jobs PRIVATE jage::platform jage::streaming jage::recast jage::scripting jage::scene jage::physics jage::spline jage::water)
target_compile_definitions(jage_navigation PRIVATE JAGE_RECAST_VERSION_STRING="${JAGE_RECAST_VERSION}")
jage_apply_warnings(jage_navigation)
# jage::navigation_assets - the section baker of server packages: a unit's tiles from the project's documents through the derivation
# cache and the cache server; apart from jage::navigation, so the server profile, which has no asset database, links navigation without it.
add_library(jage_navigation_assets STATIC src/bake_world.cpp src/project_bake.cpp src/nav_bake_command.cpp)
add_library(jage::navigation_assets ALIAS jage_navigation_assets)
target_link_libraries(jage_navigation_assets PUBLIC jage::navigation jage::streaming PRIVATE jage::recast jage::assets jage::scene jage::physics jage::physics_assets jage::csg jage::spline jage::water jage::platform)
target_compile_definitions(jage_navigation_assets PRIVATE JAGE_RECAST_VERSION_STRING="${JAGE_RECAST_VERSION}")
jage_apply_warnings(jage_navigation_assets)
