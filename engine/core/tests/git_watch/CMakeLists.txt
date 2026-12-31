cmake_minimum_required(VERSION 4.0)
# the policy set the tree is built and tested with; 4.0 is the oldest CMake that generates it
cmake_policy(VERSION 3.28)
project(JageGitWatch LANGUAGES CXX)
set(JAGE_ENGINE_DIR "" CACHE PATH "JAGE engine checkout")
# the engine's view: JAGE_BUILD_COMMIT names this checkout's commit
set(JAGE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${JAGE_ENGINE_DIR}/cmake/JageVersion.cmake")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/engine_commit.txt" CONTENT "${JAGE_BUILD_COMMIT}\n")
# a module's view: its identity source carries the commit of the directory that calls jage_module
include("${JAGE_ENGINE_DIR}/cmake/JageModules.cmake")
add_library(jage::core INTERFACE IMPORTED)
add_library(jage_player INTERFACE)  # jage_module names itself on the engine's player
add_library(git_watch_probe STATIC probe.cpp)
jage_module(NAME probe VERSION 1.0 LIBRARIES git_watch_probe)
add_custom_target(noop)
