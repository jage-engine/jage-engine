# jage::debug - the debug channel (manual 44): the loopback listener a debugger or an agent attaches to, its owner-only discovery files,
# the token check and the hello, the bounds before authentication, the connection log, and the client side that lists and attaches to targets.
add_library(jage_debug STATIC src/channel.cpp src/targets.cpp src/debug_commands.cpp src/debug_probe.cpp)
add_library(jage::debug ALIAS jage_debug)
target_include_directories(jage_debug PUBLIC include)
target_link_libraries(jage_debug PUBLIC jage::core jage::platform PRIVATE jage::schema)
jage_apply_warnings(jage_debug)
