# jage::streaming - streamed worlds (manual chapter 41): the world index world.jageworld, its incremental builder,
# the cell lookup and the reference validator over the chunk directories of a world document; the server chunk packages; residency and its soak.
# WorldIndex reader (world.jageworld), the streaming cache paths and the table of streamed worlds, with no physics or scripting dependencies, linkable by renderer and tools alone.
add_library(jage_streaming_index STATIC src/index.cpp src/paths.cpp src/streamed_world.cpp)
add_library(jage::streaming_index ALIAS jage_streaming_index)
target_include_directories(jage_streaming_index PUBLIC include)
target_link_libraries(jage_streaming_index PUBLIC jage::core jage::platform jage::scene)
jage_apply_warnings(jage_streaming_index)

add_library(jage_streaming STATIC src/builder.cpp src/package.cpp src/client_package.cpp src/far_terrain.cpp src/cloud_ground.cpp src/proxy_package.cpp src/pack.cpp src/parallel.cpp src/rows.cpp src/residency.cpp src/soak.cpp src/convert.cpp src/space.cpp src/streaming_commands.cpp)
add_library(jage::streaming ALIAS jage_streaming)
target_include_directories(jage_streaming PUBLIC include)
# physics builds and saves the static block's shapes at the bake and restores them at load
target_link_libraries(jage_streaming PUBLIC jage::streaming_index jage::core jage::platform jage::schema jage::ecs jage::jobs jage::scene jage::terrain jage::vegetation jage::physics jage::weather)
# the settled-stamp rule of the asset database (manual 10) decides which directory is read for its digest
target_link_libraries(jage_streaming PRIVATE jage::assets jage::physics_assets)
jage_apply_warnings(jage_streaming)
