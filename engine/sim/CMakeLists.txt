# jage::sim - the time domain: fixed-step clock, time control, scenarios and the `jage sim` command.
add_library(jage_sim STATIC src/clock.cpp src/simulation.cpp src/scenarios.cpp src/sim_commands.cpp src/snapshot.cpp src/run.cpp src/run_commands.cpp src/history.cpp)
add_library(jage::sim ALIAS jage_sim)
target_include_directories(jage_sim PUBLIC include)
target_link_libraries(jage_sim PUBLIC jage::core jage::ecs jage::jobs jage::platform)
jage_apply_warnings(jage_sim)
