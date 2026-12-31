# A project with nothing but the compiler cache module: its launcher is written out for run_compiler_cache.cmake.
cmake_minimum_required(VERSION 4.0)
project(jage_compiler_cache_fixture CXX)
list(APPEND CMAKE_MODULE_PATH "${JAGE_ROOT}/cmake")
include(JageCompilerCache)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/launcher.txt" "${CMAKE_CXX_COMPILER_LAUNCHER}")
