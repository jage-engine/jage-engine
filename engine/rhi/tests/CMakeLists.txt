if(EMSCRIPTEN)
    # the web: the reference cases on the WebGPU device in headless Chrome, a page of its own (manual 08, "WebGPU device")
    add_executable(jage_rhi_web_tests web/reference_webgpu.cpp)
    target_link_libraries(jage_rhi_web_tests PRIVATE jage::test jage::rhi jage::shaders)
    jage_apply_warnings(jage_rhi_web_tests)
    # a browser page: the module's files preloaded, the canvas reachable from the engine's thread, no host file system
    target_link_options(jage_rhi_web_tests PRIVATE -sNODERAWFS=0 -sENVIRONMENT=web,worker -sOFFSCREENCANVAS_SUPPORT=1 -sALLOW_BLOCKING_ON_MAIN_THREAD=0
        "--preload-file=${JAGE_ROOT}/engine/shaders/library@/jage/library" "--preload-file=${CMAKE_CURRENT_SOURCE_DIR}/web/shaders@/jage/cache"
        "--preload-file=${CMAKE_CURRENT_SOURCE_DIR}/ref@/jage/ref")
    set_property(TARGET jage_rhi_web_tests APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/shaders")
    configure_file(web/page.html "${CMAKE_CURRENT_BINARY_DIR}/page.html" COPYONLY)
    add_test(NAME rhi.reference_webgpu COMMAND sh -c "C=\"\${JAGE_CHROME:-\$(${JAGE_ROOT}/tools/ci/chrome_for_testing.sh)}\" && exec ${CMAKE_CROSSCOMPILING_EMULATOR} ${JAGE_ROOT}/tools/ci/web_run.mjs --chrome \"\$C\" --timeout 240 ${CMAKE_CURRENT_BINARY_DIR} page.html m=jage_rhi_web_tests.js")
    set_tests_properties(rhi.reference_webgpu PROPERTIES TIMEOUT 300)
    return()
endif()
add_executable(jage_rhi_tests test_rhi.cpp test_reference.cpp test_storage.cpp test_external.cpp test_timeline.cpp test_uploads.cpp test_gles.cpp test_device_class.cpp test_device_table.cpp test_metal_external_image.cpp main.cpp)
if(TARGET jage_assets_astc)
    jage_link_whole_archives(jage_rhi_tests jage_assets_astc)  # the ASTC encoder registers itself
endif()
if(APPLE)
    enable_language(OBJCXX)
    target_sources(jage_rhi_tests PRIVATE metal_layer.mm)
    set_source_files_properties(metal_layer.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()
target_link_libraries(jage_rhi_tests PRIVATE jage::test jage::rhi jage::shaders jage::assets)  # assets: the ASTC blocks and their software decode
target_include_directories(jage_rhi_tests PRIVATE ../src)  # the backend kit: compile_retry
get_target_property(_jage_rhi_vulkan jage_rhi JAGE_RHI_VULKAN)
if(_jage_rhi_vulkan)
    target_compile_definitions(jage_rhi_tests PRIVATE JAGE_RHI_VULKAN=1)  # the Vulkan cases of rhi.reference
endif()
get_target_property(_jage_rhi_gles jage_rhi JAGE_RHI_GLES)
if(_jage_rhi_gles)
    target_compile_definitions(jage_rhi_tests PRIVATE JAGE_RHI_GLES=1)  # rhi.gles on both GL classes
endif()
jage_apply_warnings(jage_rhi_tests)
add_dependencies(jage_rhi_tests jage)
target_compile_definitions(jage_rhi_tests PRIVATE JAGE_CLI_BINARY="$<TARGET_FILE:jage>")
set_target_properties(jage_rhi_tests PROPERTIES BUILD_RPATH "${JAGE_SLANG_LIB_DIR}")
jage_copy_shader_runtime(jage_rhi_tests)
add_test(NAME rhi.null COMMAND jage_rhi_tests null)
# device classes, forcing, limit profiles and the start guard on the null device with stand-in identities, and the driver list (manual 08, "Device classes")
add_test(NAME rhi.device_class COMMAND jage_rhi_tests device_class)
# the devices whose programs the engine brings, and the Metal libraries beside its texts (manual 08, "Device tables"; manual 28, "Metal libraries")
add_test(NAME rhi.device_table COMMAND jage_rhi_tests device_table)
add_test(NAME rhi.metal_set COMMAND jage_rhi_tests metal_set)
# the WGSL cache of the web page (web/shaders) against the keys of today's shader sources
add_test(NAME rhi.webgpu_shaders COMMAND jage_rhi_tests webgpu_shaders)
set_tests_properties(rhi.webgpu_shaders PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_WEB_DIR=${CMAKE_CURRENT_SOURCE_DIR}/web")
add_test(NAME rhi.driver_list COMMAND jage_rhi_tests driver_list)
# the pipeline hand-over case compiles rhi/flat.slang for the null device and for the native one
set_tests_properties(rhi.null PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
add_test(NAME rhi.reference COMMAND jage_rhi_tests reference)
# the reference set runs on the native backend with the platform validation layer; on machines
# without a GPU it reports skipped
set_tests_properties(rhi.reference PROPERTIES TIMEOUT 600 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_REFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref;JAGE_RHI_SHADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/shaders;MTL_DEBUG_LAYER=1;MTL_SHADER_VALIDATION=1")
if(WIN32)
    set_property(TEST rhi.reference APPEND PROPERTY ENVIRONMENT "JAGE_REQUIRE_D3D12_LAYER=1")
endif()
if(JAGE_PLATFORM_NAME STREQUAL "linux" AND _jage_rhi_vulkan AND NOT JAGE_PROFILE STREQUAL "server")
    # the swapchain of an X11 window on a virtual X server (manual 08, "Vulkan swapchain")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    jage_python_test(NAME rhi.virtual_window COMMAND ${JAGE_ROOT}/tools/ci/virtual_display.py -- $<TARGET_FILE:jage_rhi_tests> window)
    set_tests_properties(rhi.virtual_window PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()
# the external-backend plug-in point: registration in process, then the CMake half, a
# separate configure and build with JAGE_PLATFORM_DIR=external_fixture (cache-only shaders) that
# records shader misses over two processes (engine and project shaders), precompiles them with this
# build's jage and reads them back, checks explicit registrations win and the platform's probe reaches jage
add_test(NAME rhi.external COMMAND jage_rhi_tests external)
set_tests_properties(rhi.external PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_REFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref")
# its build folder stands beside this one at the same depth: the compiler cache keys paths relative to the build folder
add_test(NAME rhi.external_platform COMMAND ${CMAKE_COMMAND}
    -DSOURCE_DIR=${JAGE_ROOT} -DBINARY_DIR=${JAGE_BINARY_ROOT}-external-platform -DBUILD_TYPE=${CMAKE_BUILD_TYPE} -DDEPS_DIR=${JAGE_DEPS_DIR}
    -DFIXTURE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/external_fixture -DJAGE=$<TARGET_FILE:jage>
    -DCXX=${CMAKE_CXX_COMPILER} -DC=${CMAKE_C_COMPILER} -DGENERATOR=${CMAKE_GENERATOR}
    -DSHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR} -DREFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref
    -DEXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX} -DOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET} -DSANITIZER=${JAGE_SANITIZER} -DEXCEPTIONS=${JAGE_EXCEPTIONS} -DVERSION=${JAGE_VERSION}
    "-DEXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}" "-DSHARED_LINKER_FLAGS=${CMAKE_SHARED_LINKER_FLAGS}"
    -P ${CMAKE_CURRENT_SOURCE_DIR}/external_fixture/run_fixture.cmake)
set_tests_properties(rhi.external_platform PROPERTIES TIMEOUT 5400 LABELS "no-asan-ubsan" RESOURCE_LOCK jage_deps_fetch)
jage_test_builds(rhi.external_platform)
# Concurrent `jage rhi-reference` processes writing one pipeline cache directory
add_test(NAME rhi.pipelinecache COMMAND jage_rhi_tests pipelinecache)
# measured 0.8 to 41 s across the four macOS presets under full machine load (24 short CLI runs); the timeout leaves headroom
set_tests_properties(rhi.pipelinecache PROPERTIES TIMEOUT 600 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_REFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref;JAGE_RHI_SHADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/shaders;MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
# without the Metal validation layer, as shipped players run: the layer hid the archive crash at device teardown on the M1
add_test(NAME rhi.archive COMMAND jage_rhi_tests archive)
set_tests_properties(rhi.archive PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_REFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref;JAGE_RHI_SHADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/shaders;MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
# a bundle's .jage-live lock, and that no process makes one of Metal's archiver folders
if(APPLE)
    add_test(NAME rhi.gpuarchiver COMMAND jage_rhi_tests gpuarchiver)
    set_tests_properties(rhi.gpuarchiver PROPERTIES TIMEOUT 120 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_RHI_REFERENCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/ref;JAGE_RHI_SHADER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/shaders;MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
endif()
# a frame of hundreds of passes on one queue: before the fix the Metal device waited forever, so the timeout is the failure
add_test(NAME rhi.lists COMMAND jage_rhi_tests lists)
set_tests_properties(rhi.lists PROPERTIES TIMEOUT 120 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# provokes a real GPU hang on an over-long encoder to verify own-encoder vs innocent-victim reporting (manual 08): RUN_SERIAL keeps it from discarding other suites' live GPU work
add_test(NAME rhi.hang COMMAND jage_rhi_tests hang)
set_tests_properties(rhi.hang PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# the completion handlers of watched command buffers run on Metal's threads: a burst of them under thread sanitizer reported a data race on the log they read
add_test(NAME rhi.completions COMMAND jage_rhi_tests completions)
set_tests_properties(rhi.completions PROPERTIES TIMEOUT 120 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
# 3000 frames through a swapchain without a window, handed out at the display's rate (25 s idle on the M5 and on the M1 runner), without the validation layer as players run
add_test(NAME rhi.timeline COMMAND jage_rhi_tests timeline)
set_tests_properties(rhi.timeline PROPERTIES TIMEOUT 300 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
# the OpenGL ES device on gl31 and gl30 with hand-written GLSL ES 3.00 programs, and on gl32 with the indexed form: slots by type, the slot limit,
# a sampler per slot, a feedback loop and first_instance refused, a program binary round trip, a second swapchain with a present time
add_test(NAME rhi.gles COMMAND jage_rhi_tests gles)
# 29 s on llvmpipe, 209 s under the thread sanitizer on a loaded host
set_tests_properties(rhi.gles PROPERTIES TIMEOUT 900 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR}")
if(JAGE_TSAN_MESA_ENV)
    set_property(TEST rhi.archive rhi.completions rhi.device_class rhi.external rhi.gles rhi.lists rhi.pipelinecache rhi.reference rhi.timeline APPEND PROPERTY ENVIRONMENT "${JAGE_TSAN_MESA_ENV}")
endif()
# zero-copy CVPixelBufferRef external frame images on Metal with full Metal API and shader validation
add_test(NAME rhi.metal_external_image COMMAND jage_rhi_tests metal_external_image)
set_tests_properties(rhi.metal_external_image PROPERTIES TIMEOUT 120 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=1;MTL_SHADER_VALIDATION=1")
