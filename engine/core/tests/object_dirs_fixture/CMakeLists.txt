# One source file under the engine's compiler options: run_object_dirs.cmake builds it in build directories of different names.
cmake_minimum_required(VERSION 4.0)
project(jage_object_dirs_fixture CXX)
list(APPEND CMAKE_MODULE_PATH "${JAGE_ROOT}/cmake")
include(JageOptions)
add_library(object_dirs_probe OBJECT probe.cpp)
