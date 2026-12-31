# jage::shaders - the shader pipeline on Slang with SPIRV-Cross as the second Metal path and the GLSL ES path.
include(JageSlang)
if(JAGE_SHADER_COMPILER)
    set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
    set(JAGE_SPIRV_CROSS_VERSION "1.4.363.0")
    set(JAGE_SPIRV_CROSS_TAG "vulkan-sdk-${JAGE_SPIRV_CROSS_VERSION}")
    set(JAGE_SPIRV_CROSS_SHA "f708982e88b763ef5b0394ed468fc2c3628f68cdab89f2e7a946cd628c04e721")
    set(_jage_spirv_cross_dir "${JAGE_DEPS_DIR}/spirv-cross-${JAGE_SPIRV_CROSS_VERSION}")  # not the archive's folder name: the git clones of older configures are spirv-cross-vulkan-sdk-..., the same folder on a case-insensitive volume
    jage_fetch_archive("SPIRV-Cross ${JAGE_SPIRV_CROSS_TAG}" "https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/tags/${JAGE_SPIRV_CROSS_TAG}.tar.gz" "${_jage_spirv_cross_dir}.tar.gz"
        SHA256 ${JAGE_SPIRV_CROSS_SHA} "${_jage_spirv_cross_dir}" "spirv_msl.cpp" TOP "SPIRV-Cross-${JAGE_SPIRV_CROSS_TAG}")
    block()
        # SPIRV-Cross runs git describe when GIT_FOUND, which below the engine checkout describes the engine: skip its find_package(Git), drop the engine's result
        set(CMAKE_DISABLE_FIND_PACKAGE_Git ON)
        set(GIT_FOUND OFF)
        add_subdirectory("${_jage_spirv_cross_dir}" "${JAGE_BINARY_ROOT}/_deps/spirv-cross-build")
    endblock()
    jage_third_party_notice(NAME SPIRV-Cross VERSION ${JAGE_SPIRV_CROSS_TAG} LICENSE Apache-2.0 URL https://github.com/KhronosGroup/SPIRV-Cross
        USE "editor and bake builds (shader compiler)" RUNTIME_EXCLUDE FILES "${_jage_spirv_cross_dir}/LICENSE")
    foreach(t spirv-cross-core spirv-cross-glsl spirv-cross-msl)
        if(TARGET ${t})
            target_compile_options(${t} PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-w>)  # third-party warnings are not ours
            get_target_property(_inc ${t} INTERFACE_INCLUDE_DIRECTORIES)
            set_target_properties(${t} PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
        endif()
    endforeach()
    get_target_property(_slang_inc slang::slang INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(slang::slang PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_slang_inc}")
endif()

# Published algorithms and ported shaders the engine's shader library and runtime use under their licences (manual 01, "Third-party notices").
set(_jage_licences "${JAGE_ROOT}/docs/licensing/third-party")
jage_third_party_notice(NAME "Khronos PBR Neutral" VERSION 180b1a7bddec LICENSE Apache-2.0 URL https://github.com/KhronosGroup/ToneMapping/tree/main/PBR_Neutral
    USE "every build: the Neutral tonemapper of the post stack (post_common.slang)"
    FILES "${_jage_licences}/KhronosGroup-ToneMapping-dep5.txt" "${_jage_licences}/KhronosGroup-ToneMapping-LICENSE.txt")
jage_third_party_notice(NAME "webgl-noise" VERSION 6abed1e77ed1 LICENSE MIT URL https://github.com/ashima/webgl-noise
    USE "every build: the simplex noise of Jage.Runtime (Noise.Simplex)"
    FILES "${_jage_licences}/webgl-noise-LICENSE.txt")
jage_third_party_notice(NAME "Hash without Sine" VERSION 4djSRW LICENSE MIT URL https://www.shadertoy.com/view/4djSRW
    USE "every build: the water surface's flow and foam noise (water_surface.slang)"
    FILES "${_jage_licences}/hash-without-sine-LICENSE.txt")
jage_third_party_notice(NAME "ACES reference transforms (aces-dev)" VERSION v1.3.1 LICENSE "A.M.P.A.S. ACES licence" URL https://github.com/ampas/aces-dev
    USE "every build: the RRT glow, red modifier and Rec.709 ODT steps of the ACES tonemapper (post_common.slang)"
    FILES "${_jage_licences}/aces-dev-v1.3.1-LICENSE.txt")
jage_third_party_notice(NAME "BakingLab ACES fitted curve" VERSION c3868af50d72 LICENSE MIT URL https://github.com/TheRealMJP/BakingLab
    USE "every build: Hill's fitted ACES curve of the ACES tonemapper (post_common.slang)"
    FILES "${_jage_licences}/BakingLab-LICENSE.txt")
jage_third_party_notice(NAME "NVIDIA FXAA" VERSION 3.11 LICENSE BSD-3-Clause URL https://archive.docs.nvidia.com/gameworks/content/gameworkslibrary/graphicssamples/opengl_samples/fxaa.htm
    USE "every build: the FXAA pass of the post stack (post_fxaa.slang)"
    FILES "${_jage_licences}/NVIDIA-FXAA-LICENSE.txt")
jage_third_party_notice(NAME "Fast Rounded Rectangle Shadows" VERSION 2026-12-26 LICENSE CC0-1.0 URL https://madebyevan.com/shaders/fast-rounded-rectangle-shadows/
    USE "every build: the box shadows of the UI (canvas.slang)"
    FILES "${_jage_licences}/fast-rounded-rectangle-shadows-CC0-1.0.txt")

# The pipeline (key, cache, pack, request lines) and the compiler behind a miss, which each executable picks at link time:
# Slang, or none where the executable sets JAGE_SHADER_CACHE_ONLY (a built game's player, manual 28 "Precompiled shaders").
add_library(jage_shaders STATIC src/compiler.cpp src/dxil_scan.cpp src/request_index.cpp src/shared_cache.cpp)
target_link_libraries(jage_shaders PUBLIC jage::core jage::platform PRIVATE jage::jobs)
target_include_directories(jage_shaders PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
# the shared cache's key names the pipeline by its own text, the target table and its compilers, so a changed one never takes the answer of the one before (manual 07, "The shared cache")
file(GLOB _jage_pipeline CONFIGURE_DEPENDS src/*.cpp src/*.hpp include/jage/shaders/*.hpp)
set(_jage_targets "${JAGE_ROOT}/engine/core/include/jage/core/shader_targets.inc")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/pipeline_digest.hpp"
    COMMAND "${CMAKE_COMMAND}" "-DDIR=${CMAKE_CURRENT_SOURCE_DIR}" "-DTARGETS=${_jage_targets}" "-DTOOLS=slang ${JAGE_SLANG_VERSION} spirv-cross ${JAGE_SPIRV_CROSS_VERSION} dxc ${JAGE_DXC_VERSION}"
            "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/generated/pipeline_digest.hpp" -P "${JAGE_ROOT}/cmake/JageShaderPipelineDigest.cmake"
    DEPENDS ${_jage_pipeline} "${_jage_targets}" "${JAGE_ROOT}/cmake/JageShaderPipelineDigest.cmake" VERBATIM)
target_sources(jage_shaders PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/pipeline_digest.hpp")
add_library(jage_shaders_none STATIC src/backend_none.cpp)
target_link_libraries(jage_shaders_none PRIVATE jage::core jage::platform)
target_include_directories(jage_shaders_none PRIVATE include)
if(JAGE_SHADER_COMPILER)
    add_library(jage_shaders_slang STATIC src/backend_slang.cpp src/uniformity.cpp src/slang_compile.cpp src/spirv_msl.cpp src/spirv_glsl.cpp src/spirv_vulkan.cpp)
    target_link_libraries(jage_shaders_slang PRIVATE jage::core jage::platform slang::slang spirv-cross-msl spirv-cross-glsl)
    # the SPIR-V validator: SPIRV-Tools inside the release's slang-glslang library, loaded beside the Slang library Slang itself loads
    if(WIN32)
        set(_jage_validator "slang-glslang.dll")
    elseif(APPLE)
        set(_jage_validator "libslang-glslang-${JAGE_SLANG_VERSION}.dylib")
    else()
        set(_jage_validator "libslang-glslang-${JAGE_SLANG_VERSION}.so")
    endif()
    if(NOT EXISTS "${JAGE_SLANG_LIB_DIR}/${_jage_validator}")
        message(FATAL_ERROR "the Slang release has no ${_jage_validator} in ${JAGE_SLANG_LIB_DIR}: the Spirv target validates every module with it (manual 07)")
    endif()
    if(APPLE)
        set(_jage_validator "@rpath/${_jage_validator}")
    endif()
    target_compile_definitions(jage_shaders_slang PRIVATE JAGE_SLANG_VALIDATOR_LIBRARY="${_jage_validator}")
    target_include_directories(jage_shaders_slang PUBLIC include)
    # the third-party boundaries compile with exceptions in every mode: SPIRV-Cross reports errors only by throwing,
    # and an internal compiler error in Slang outside loadModule* and link leaves it as an exception
    jage_exception_boundary(src/slang_compile.cpp src/spirv_msl.cpp src/spirv_glsl.cpp)
    # evaluated on the executable that links: an empty property is the compiler
    target_link_libraries(jage_shaders INTERFACE $<IF:$<BOOL:$<TARGET_PROPERTY:JAGE_SHADER_CACHE_ONLY>>,jage_shaders_none,jage_shaders_slang>)
    set(_jage_shader_backends jage_shaders_none jage_shaders_slang)
else()
    target_link_libraries(jage_shaders INTERFACE jage_shaders_none)
    set(_jage_shader_backends jage_shaders_none)
endif()
target_compile_definitions(jage_shaders PRIVATE JAGE_SHADER_COMPILER=$<BOOL:${JAGE_SHADER_COMPILER}>)
add_library(jage::shaders ALIAS jage_shaders)
foreach(t jage_shaders ${_jage_shader_backends})
    target_compile_definitions(${t} PRIVATE JAGE_SLANG_VERSION_TEXT="${JAGE_SLANG_VERSION}" JAGE_DXC_VERSION_TEXT="${JAGE_DXC_VERSION}")
    jage_apply_warnings(${t})
endforeach()
# the engine library of Slang modules travels next to the binary in installed layouts
set(JAGE_SHADER_LIBRARY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/library" CACHE INTERNAL "")
# the installed layout (<prefix>/share/jage/shaders, the last place engine_library_path looks)
# without the folders that are ours alone, which the players' layouts leave out as well (engine/player/copy_shaders.cmake)
include("${JAGE_ROOT}/cmake/JagePrivateFolders.cmake")
jage_private_folders("${JAGE_ROOT}" engine/shaders/library _private_shaders)
set(JAGE_PRIVATE_SHADER_FOLDERS "${_private_shaders}" CACHE INTERNAL "")
set(_left_out "")
foreach(_folder IN LISTS _private_shaders)
    list(APPEND _left_out REGEX "/library/${_folder}$" EXCLUDE)
endforeach()
install(DIRECTORY library/ DESTINATION share/jage/shaders ${_left_out})
# jage-shaderc: the build tool that compiles ui::canvas_requests into a compiled canvas set for a program without the compiler
# (manual 07, "Compiled canvas sets"); it runs on the build host, so a cross build has none
if(JAGE_SHADER_COMPILER AND NOT CMAKE_CROSSCOMPILING)
    add_executable(jage-shaderc tool/shaderc.cpp)
    target_link_libraries(jage-shaderc PRIVATE jage_ui_canvas_requests)
    set_target_properties(jage-shaderc PROPERTIES BUILD_RPATH "${JAGE_SLANG_LIB_DIR}")
    jage_apply_warnings(jage-shaderc)
    jage_copy_shader_runtime(jage-shaderc)
endif()
include(JageToolShaders)
