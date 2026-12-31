# jage::test - the engine's own minimal test harness (no third-party test framework).
add_library(jage_test STATIC src/test.cpp src/reference.cpp src/timing.cpp src/gpu.cpp src/project.cpp src/tolerance.cpp src/session.cpp src/git.cpp)
add_library(jage::test ALIAS jage_test)
target_include_directories(jage_test PUBLIC include)
target_link_libraries(jage_test PUBLIC jage::core jage::platform)  # per-process temp paths, checked child processes
if(JAGE_CSHARP)
    target_compile_definitions(jage_test PRIVATE JAGE_TEST_CSHARP=1)  # jage::test::csharp_declared under CI
endif()
jage_apply_warnings(jage_test)
# jage::test_alloc: the allocation watch (jage/test/alloc.hpp); an object library, so its operator new reaches only the executables that link it
add_library(jage_test_alloc OBJECT src/alloc.cpp)
add_library(jage::test_alloc ALIAS jage_test_alloc)
target_include_directories(jage_test_alloc PUBLIC include)
jage_apply_warnings(jage_test_alloc)
