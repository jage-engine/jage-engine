add_executable(jage_shaders_tests test_shaders.cpp test_gles.cpp test_shared_cache.cpp main.cpp)
target_link_libraries(jage_shaders_tests PRIVATE jage::test jage::shaders jage::jobs)
jage_apply_warnings(jage_shaders_tests)
target_compile_definitions(jage_shaders_tests PRIVATE JAGE_SHADER_COMPILER=$<BOOL:${JAGE_SHADER_COMPILER}>)  # the Slang boundary test exists in the Slang build only
set_target_properties(jage_shaders_tests PROPERTIES BUILD_RPATH "${JAGE_SLANG_LIB_DIR}")
jage_copy_shader_runtime(jage_shaders_tests)
add_test(NAME shaders.compile COMMAND jage_shaders_tests compile)
set_tests_properties(shaders.compile PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# the uniformity and parameter-cap test shaders
target_compile_definitions(jage_shaders_tests PRIVATE JAGE_SHADER_TEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/uniformity")
add_test(NAME shaders.uniformity COMMAND jage_shaders_tests uniformity)
set_tests_properties(shaders.uniformity PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# local arrays a DXIL stage keeps in indexable storage: the reader's fixtures, and where DXC is the library's fragment stages
target_compile_definitions(jage_shaders_tests PRIVATE JAGE_SHADER_DXIL_DIR="${CMAKE_CURRENT_SOURCE_DIR}/dxil")
add_test(NAME shaders.indexable COMMAND jage_shaders_tests indexable)
set_tests_properties(shaders.indexable PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# platform shader libraries and cache-only request lines
target_compile_definitions(jage_shaders_tests PRIVATE JAGE_SHADER_PLATFORM_LIBRARY="${CMAKE_CURRENT_SOURCE_DIR}/platform_library")
target_compile_definitions(jage_shaders_tests PRIVATE JAGE_SHADER_TARGETS_FILE="${JAGE_ROOT}/engine/core/include/jage/core/shader_targets.inc")
add_test(NAME shaders.platform COMMAND jage_shaders_tests platform)
set_tests_properties(shaders.platform PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# the Vulkan target: SPIR-V 1.3 in the engine's binding layout, every module validated
add_test(NAME shaders.vulkan COMMAND jage_shaders_tests vulkan)
set_tests_properties(shaders.vulkan PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# An entry the file does not declare is a clear error with its call site, in the compiler and in shader-precompile
add_test(NAME shaders.precompile_missing_entry COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage> -DSHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}
    -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/precompile_missing_entry -P ${CMAKE_CURRENT_SOURCE_DIR}/precompile_missing_entry.cmake)
add_dependencies(jage_shaders_tests jage)
# the pipeline without the compiler, as a built game's player links it (manual 28, "Precompiled shaders")
add_executable(jage_shaders_precompiled_tests test_precompiled.cpp main.cpp)
target_link_libraries(jage_shaders_precompiled_tests PRIVATE jage::test jage::shaders)
set_target_properties(jage_shaders_precompiled_tests PROPERTIES JAGE_SHADER_CACHE_ONLY ON)
jage_apply_warnings(jage_shaders_precompiled_tests)
add_test(NAME shaders.precompiled COMMAND jage_shaders_precompiled_tests precompiled)
set_tests_properties(shaders.precompiled PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
add_test(NAME shaders.targets COMMAND jage_shaders_tests targets)
set_tests_properties(shaders.targets PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# compiled shaders from another machine (manual 07, "The shared cache")
add_test(NAME shaders.sharedcache COMMAND jage_shaders_tests sharedcache)
set_tests_properties(shaders.sharedcache PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# the glsl-es target in the slots profile of the GL device
add_test(NAME shaders.gles COMMAND jage_shaders_tests gles)
set_tests_properties(shaders.gles PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
