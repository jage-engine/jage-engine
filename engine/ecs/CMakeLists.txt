# jage::ecs - entities, archetype chunks, queries, command buffers, worlds.
add_library(jage_ecs STATIC src/ecs.cpp src/baked.cpp src/hierarchy.cpp src/relayout.cpp src/ecs_probes.cpp src/world_hash.cpp src/determinism.cpp src/snapshot.cpp src/scenario_bench.cpp)
add_library(jage::ecs ALIAS jage_ecs)
target_include_directories(jage_ecs PUBLIC include)
target_link_libraries(jage_ecs PUBLIC jage::core jage::schema jage::jobs jage::platform)
jage_apply_warnings(jage_ecs)
