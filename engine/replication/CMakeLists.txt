# jage::replication - replication over the transport (manual 27): ghosts, snapshots, interest, inputs, prediction,
# interpolation, events and RPCs, lag compensation, sessions, the `net session` command and the bench.
add_library(jage_replication STATIC src/authority.cpp src/authority_bindings.cpp src/anticheat.cpp src/codec.cpp src/ghosts.cpp src/interest.cpp src/lag.cpp src/server.cpp src/client.cpp src/session.cpp src/ground.cpp src/sea.cpp src/character.cpp src/bench.cpp src/commands.cpp src/abi_net.cpp src/abi_lan.cpp src/hosting.cpp src/surface.cpp src/view_hook.cpp)
add_library(jage::replication ALIAS jage_replication)
target_include_directories(jage_replication PUBLIC include)
target_link_libraries(jage_replication PUBLIC jage::core jage::schema jage::platform jage::net jage::ecs jage::sim jage::scene jage::jobs jage::scripting jage::streaming jage::physics jage::navigation jage::third_person)
jage_apply_warnings(jage_replication)
# the session view (manual 27, "Viewing a session"): the renderer's twin draws a session; not in the server profile
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_replication_render STATIC render/session_view.cpp)
    add_library(jage::replication_render ALIAS jage_replication_render)
    target_link_libraries(jage_replication_render PUBLIC jage::replication PRIVATE jage::renderer jage::rendergraph jage::rhi jage::ui jage::assets jage::player)
    jage_apply_warnings(jage_replication_render)
    jage_fp_class(jage_replication_render RELAXED)
endif()
