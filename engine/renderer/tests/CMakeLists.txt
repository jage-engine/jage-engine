add_library(jage_renderer_scenes STATIC
    scenes/aa_flight.cpp scenes/aa_scene.cpp scenes/ao_scene.cpp scenes/contact_shadows_scene.cpp
    scenes/decal_scene.cpp scenes/deck_copies_bench.cpp scenes/exposure_scene.cpp scenes/fog_lights_scene.cpp
    scenes/gi_scene.cpp scenes/glossy_figure_scene.cpp scenes/hlod_scene.cpp scenes/impostor_scene.cpp
    scenes/jage_gi_command.cpp scenes/light_functions_scene.cpp scenes/local_shadow_scene.cpp scenes/material_draw_scene.cpp
    scenes/mip_bench.cpp scenes/occlusion_bench.cpp scenes/portal_scene.cpp scenes/quality_bench.cpp
    scenes/quality_commands.cpp scenes/quality_matrix.cpp scenes/quality_scenes.cpp
    scenes/reflections_scene.cpp scenes/render_command.cpp scenes/runtime_scene.cpp scenes/scene_clipmap_scene.cpp
    scenes/shadergraph_scene.cpp scenes/shadow_penumbra_scene.cpp scenes/skin_scene.cpp scenes/specular_aa_scene.cpp
    scenes/sprite_scene.cpp scenes/stochastic_bench.cpp scenes/sun_shadow_cache_scene.cpp scenes/test_scene.cpp
    scenes/texture_draw_scene.cpp scenes/upscaler_scene.cpp scenes/material_layers_scene.cpp)
target_include_directories(jage_renderer_scenes PUBLIC scenes PRIVATE ../src)
target_link_libraries(jage_renderer_scenes PUBLIC jage::renderer PRIVATE jage::streaming_index jage::test)
jage_apply_warnings(jage_renderer_scenes)
string(TOUPPER "${JAGE_BUILD_TREE}" _build_tree)
if(NOT _build_tree MATCHES "^(OFF|0|FALSE|NO)$" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private/tests.cmake")
    set(_private_scenes ON)
    target_sources(jage_renderer_scenes PRIVATE private/scenes/fixture_path.cpp private/scenes/coast_scenes.cpp private/scenes/shadergraph_scene.cpp)
    target_include_directories(jage_renderer_scenes PRIVATE private/scenes)
    target_compile_definitions(jage_renderer_scenes PRIVATE JAGE_PRIVATE_TESTS=1)
else()
    target_compile_definitions(jage_renderer_scenes PRIVATE JAGE_PRIVATE_TESTS=0)
endif()

if(EMSCRIPTEN)
    # the web: the test scene on the WebGPU device in headless Chrome, a page of its own (manual 15, "The test scene on WebGPU")
    add_executable(jage_renderer_web_tests web/test_scene_webgpu.cpp)
    target_link_libraries(jage_renderer_web_tests PRIVATE jage_renderer_scenes jage::test jage::renderer jage::jobs jage::scene)
    jage_apply_warnings(jage_renderer_web_tests)
    # the twin goes in when it exists; without it the page fails and names the file (manual 15, "Reference images")
    set(_jage_web_refs "")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ref/test-scene.webgpu.rgba")
        set(_jage_web_refs "--preload-file=${CMAKE_CURRENT_SOURCE_DIR}/ref/test-scene.webgpu.rgba@/jage/ref/test-scene.webgpu.rgba")
    endif()
    target_link_options(jage_renderer_web_tests PRIVATE -sNODERAWFS=0 -sENVIRONMENT=web,worker -sOFFSCREENCANVAS_SUPPORT=1 -sALLOW_BLOCKING_ON_MAIN_THREAD=0
        "--preload-file=${JAGE_ROOT}/engine/shaders/library@/jage/library" "--preload-file=${CMAKE_CURRENT_SOURCE_DIR}/web/shaders@/jage/cache" ${_jage_web_refs})
    configure_file(${JAGE_ROOT}/engine/rhi/tests/web/page.html "${CMAKE_CURRENT_BINARY_DIR}/page.html" COPYONLY)
    add_test(NAME renderer.test_scene_webgpu COMMAND sh -c "C=\"\${JAGE_CHROME:-\$(${JAGE_ROOT}/tools/ci/chrome_for_testing.sh)}\" && exec ${CMAKE_CROSSCOMPILING_EMULATOR} ${JAGE_ROOT}/tools/ci/web_run.mjs --chrome \"\$C\" --timeout 600 ${CMAKE_CURRENT_BINARY_DIR} page.html m=jage_renderer_web_tests.js")
    set_tests_properties(renderer.test_scene_webgpu PROPERTIES TIMEOUT 700)
    return()
endif()
add_executable(jage_renderer_tests test_renderer.cpp test_gi.cpp test_final_gather.cpp test_runtime.cpp test_reflection_probes.cpp test_material_layers.cpp test_impostor.cpp test_hlod.cpp test_decals.cpp main.cpp test_shadergraph_materials.cpp test_shadergraph_render.cpp test_model_materials.cpp test_grading.cpp test_ao.cpp test_contact_shadows.cpp test_reflections.cpp test_planar_probes.cpp test_local_shadows.cpp test_shadow_cache.cpp test_memory.cpp test_streamed_assets.cpp test_loader_threads.cpp test_exposure.cpp test_scene_clipmap.cpp test_quality.cpp test_cull.cpp test_occlusion.cpp test_derived_textures.cpp test_bench.cpp test_taa.cpp test_taa_scenes.cpp test_floor_capture.cpp test_floor.cpp test_wind.cpp test_vertex_motion.cpp test_stochastic.cpp test_sprites.cpp test_skin.cpp test_shadow_casters.cpp test_upscaler.cpp test_portals.cpp)
target_sources(jage_renderer_tests PRIVATE test_opaque_edges.cpp test_thin_blades.cpp test_floor_lists.cpp test_cloth.cpp test_fog_lights.cpp test_lights.cpp test_specular_aa.cpp test_cloud_shadow.cpp test_mip_bias.cpp test_aa_flight.cpp)
target_sources(jage_renderer_tests PRIVATE test_penumbra.cpp test_material_records.cpp test_material_names.cpp test_snow.cpp test_sun_visibility.cpp test_depth_of_field.cpp test_group_impostor.cpp test_gi_start.cpp test_light_leaps.cpp)
target_sources(jage_renderer_tests PRIVATE ../src/renderer_commands.cpp test_world_text.cpp test_world_labels.cpp test_world_panels.cpp)
target_link_libraries(jage_renderer_tests PRIVATE jage::ui_world)
jage_link_whole_archives(jage_renderer_tests jage_renderer_scenes)
if(TARGET jage_assets_astc)
    jage_link_whole_archives(jage_renderer_tests jage_assets_astc)  # the ASTC encoder registers itself
endif()
jage_link_whole_archives(jage_renderer_tests jage_cloth_render)
target_link_libraries(jage_renderer_tests PRIVATE jage::test jage::test_alloc jage::renderer jage::build jage::weather jage::water_render jage::terrain_render jage::physics jage::ui jage::streaming)
if(NOT JAGE_PROFILE STREQUAL "server")
    jage_link_whole_archives(jage_renderer_tests jage_water_render_scenes)
    target_sources(jage_renderer_tests PRIVATE test_camera_rig.cpp)
    jage_link_whole_archives(jage_renderer_tests jage_sequencer_present jage_character_camera)
endif()
# renderer.floor draws vegetation cells on the GL classes (manual 48): the render twin and its meadow
target_link_libraries(jage_renderer_tests PRIVATE jage_vegetation_scenes)
add_dependencies(jage_renderer_tests jage_dev)
if(TARGET jage_csharp AND NOT JAGE_PROFILE STREQUAL "server")
    add_dependencies(jage_renderer_tests jage_csharp jage_testgame_project_copy)
    target_compile_definitions(jage_renderer_tests PRIVATE JAGE_TESTGAME_ASSEMBLY="${JAGE_BINARY_ROOT}/csharp/bin/TestGame.dll"
        JAGE_TESTGAME_PROJECT="${JAGE_BINARY_ROOT}/player/testgame-project")
endif()
target_compile_definitions(jage_renderer_tests PRIVATE JAGE_CLI_BINARY="$<TARGET_FILE:jage_dev>" JAGE_GRAPH_FIXTURES="${JAGE_ROOT}/engine/shadergraph/tests/fixtures/graphs" JAGE_RENDERER_REFS="${CMAKE_CURRENT_SOURCE_DIR}/ref" JAGE_ASSET_FIXTURES="${JAGE_ROOT}/engine/assets/tests/fixtures" JAGE_RENDERER_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures" JAGE_SOURCE_ROOT="${JAGE_ROOT}")
set_target_properties(jage_renderer_tests PROPERTIES BUILD_RPATH "${JAGE_SLANG_LIB_DIR}")
get_target_property(_jage_rhi_vulkan jage_rhi JAGE_RHI_VULKAN)
if(_jage_rhi_vulkan)
    target_compile_definitions(jage_renderer_tests PRIVATE JAGE_RHI_VULKAN=1)  # the Vulkan backend's fault hooks
endif()
get_target_property(_jage_rhi_gles jage_rhi JAGE_RHI_GLES)
if(_jage_rhi_gles)
    target_compile_definitions(jage_renderer_tests PRIVATE JAGE_RHI_GLES=1)  # the GL backend's fault hooks
endif()
jage_copy_shader_runtime(jage_renderer_tests)
jage_apply_warnings(jage_renderer_tests)
get_filename_component(_clipmap_preset "${JAGE_BINARY_ROOT}" NAME)
set_property(SOURCE test_scene_clipmap.cpp APPEND PROPERTY COMPILE_DEFINITIONS JAGE_CLIPMAP_TEST_PRESET="${_clipmap_preset}")
foreach(t world_panels world_labels world_text components cloth thin_blades extract batching materials shadows scene post postgpu dof motion grading features rendersettings cli ao aogpu contactshadows sunvisibility reflections planar foglights lights specular_aa mip_bias aa_flight urp lodfade environment probes probegpu probecli urpshaders urpshadersgpu shaderentries lit impostor impostorcli impostorgpu hlod hlodcli hlodgpu decals decalscli decalsgpu shadergraphmaterials shadergraphrender runtime modelmaterials streamedassets exposure exposuregpu clipmap clipmapgpu clipmapjobs clipmapwalk gi gigpu gistart quality cullgpu occlusiongpu portals derivedtextures bench taa taa_history vertexmotion floor sprites spritesgpu spritescli skin skingpu snow wetness overhead upscaler upscaler_gpu)
    add_test(NAME renderer.${t} COMMAND jage_renderer_tests ${t})
endforeach()
if(NOT JAGE_PROFILE STREQUAL "server")
    add_test(NAME renderer.camera_rig COMMAND jage_renderer_tests camera_rig)
    set_tests_properties(renderer.camera_rig PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
endif()
set_tests_properties(renderer.world_text renderer.cloth renderer.thin_blades renderer.scene renderer.batching renderer.materials renderer.shadows renderer.postgpu renderer.dof renderer.motion renderer.grading renderer.features renderer.rendersettings renderer.cli renderer.aogpu renderer.contactshadows renderer.sunvisibility renderer.reflections renderer.planar renderer.foglights renderer.lights renderer.specular_aa renderer.mip_bias renderer.aa_flight renderer.urp renderer.lodfade renderer.environment renderer.probes renderer.probegpu renderer.probecli renderer.urpshaders renderer.urpshadersgpu renderer.shaderentries renderer.lit renderer.impostor renderer.impostorcli renderer.impostorgpu renderer.hlodcli renderer.hlodgpu renderer.decalscli renderer.shadergraphmaterials renderer.shadergraphrender renderer.runtime renderer.modelmaterials renderer.streamedassets renderer.exposuregpu renderer.clipmapgpu renderer.clipmapjobs renderer.clipmapwalk renderer.gigpu renderer.gistart renderer.derivedtextures renderer.quality renderer.cullgpu renderer.occlusiongpu renderer.portals renderer.bench renderer.taa renderer.taa_history renderer.vertexmotion renderer.upscaler_gpu renderer.floor renderer.sprites renderer.spritesgpu renderer.skingpu renderer.snow renderer.wetness renderer.overhead renderer.clipmap PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};${_jage_metal_validation_env}")
# the GPU time of three casters' shadow passes, compared with each other: alone and without the layers
add_test(NAME renderer.shadowcost COMMAND jage_renderer_tests shadowcost)
set_tests_properties(renderer.shadowcost PROPERTIES RUN_SERIAL TRUE ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
# its pictures are compared without the layers: on macOS 27.3 shader validation moves a texture's implicit gradient beside a triangle's edge
set_tests_properties(renderer.decalsgpu PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=0;MTL_SHADER_VALIDATION=0")
if(APPLE)
    # the same cases under both layers: no reference file is compared, and the first fault either layer reports ends the process
    add_test(NAME renderer.decalsgpu_validated COMMAND jage_renderer_tests decalsgpu)
    # a mask of every layer in a flat interpolant, which the layers report when it travels as float bits
    add_test(NAME renderer.impostorgpu_validated COMMAND jage_renderer_tests impostorgpu.a_tree_on_every_rendering_layer_draws_as_on_the_first)
    set_tests_properties(renderer.decalsgpu_validated renderer.impostorgpu_validated PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};MTL_DEBUG_LAYER=1;MTL_SHADER_VALIDATION=1;MTL_SHADER_VALIDATION_ABORT_ON_FAULT=1;MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1")
    if(NOT JAGE_RENDERER_TEST_METAL_VALIDATION)
        set_tests_properties(renderer.decalsgpu_validated renderer.impostorgpu_validated PROPERTIES DISABLED TRUE)
    endif()
endif()
# the longest suite of cases runs as five entries, each every fifth case (manual 02)
foreach(t memory_1 memory_2 memory_3 memory_4 memory_5)
    add_test(NAME renderer.${t} COMMAND jage_renderer_tests memory)
    string(REPLACE "memory_" "" _memory_part "${t}")
    set_tests_properties(renderer.${t} PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};${_jage_metal_validation_env};JAGE_TEST_PART=${_memory_part}/5:memory")
endforeach()
if(NOT APPLE)
    # a software rasteriser keeps its images and its pipelines' code in main memory: one of these at a time
    set_property(TEST renderer.memory_1 renderer.memory_2 renderer.memory_3 renderer.memory_4 renderer.memory_5 renderer.cullgpu PROPERTY RESOURCE_LOCK renderer-memory)
endif()
if(_private_scenes)
    include(${CMAKE_CURRENT_SOURCE_DIR}/private/tests.cmake)
else()
    target_compile_definitions(jage_renderer_tests PRIVATE JAGE_PRIVATE_TESTS=0)
    set(_private_gl_cases)
endif()
if(JAGE_TSAN_MESA_ENV)
    set_property(TEST renderer.floor APPEND PROPERTY ENVIRONMENT "${JAGE_TSAN_MESA_ENV}")
    # the cases of renderer.floor that make GL devices and mask no device, for linux-tsan's GL step (manual 08, "OpenGL ES device")
    add_test(NAME renderer.floor_gl COMMAND jage_renderer_tests
             floor.floor_gl31_compute_needs_fit_es31_minimums_and_glsl_es_310
             floor.a_gl_device_of_either_class_takes_the_texture_pyramid_the_job_system_lists_and_the_mean
             floor.gl31_and_gl30_draw_cells_from_the_cpu_stage
             floor.gl31_and_gl30_draw_a_blended_impostor_and_its_shadow_in_8_5_1_units
             ${_private_gl_cases}
             floor.captured_skinning_equals_cs_skin_within_the_position_bound
             floor.gl_previous_vertex_stream_carries_flag_motion
             floor.the_terrain_base_map_bakes_and_draws_on_the_texture_slots_classes
             floor.terrain_lit_takes_the_decal_buffers_on_gl_devices_of_either_class
             floor.window_0_is_the_empty_sets_on_texture_slots)
    set_tests_properties(renderer.floor_gl PROPERTIES ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};${_jage_metal_validation_env};${JAGE_TSAN_MESA_ENV}")
endif()
# the quality matrix's calibration on Metal, where its bounds were measured (manual 15, "Quality matrix")
# the temporal method's rows beyond still and edge at high: measurements that add no code path to renderer.taa_history and outlast their time instrumented
add_test(NAME renderer.shader_globals COMMAND jage_renderer_tests shader_globals)
add_test(NAME renderer.taa_scenes COMMAND jage_renderer_tests taa_scenes)
set_tests_properties(renderer.taa_scenes PROPERTIES TIMEOUT 900 LABELS "no-sanitizer" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};${_jage_metal_validation_env}")
set_tests_properties(renderer.aa_flight PROPERTIES TIMEOUT 900)  # some 1,200 frames of 650 objects
# no-sanitizer on the three measurements below that outlast 900 s under the thread sanitizer: the sanitizer test presets leave the label out
if(APPLE)
    add_test(NAME renderer.quality_calibration COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage_dev> -DOUT=${CMAKE_CURRENT_BINARY_DIR}/quality-calibration
             -P ${CMAKE_CURRENT_SOURCE_DIR}/quality_calibration.cmake)
    # 45 s on the M5 Pro without validation; eight times that under Metal's validation layers on the M1 nightly
    set_tests_properties(renderer.quality_calibration PROPERTIES TIMEOUT 900 LABELS "no-sanitizer" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
    # every shadow and reflection key and the render scale at its tier floor pass the checks on the test scene and the rooms
    add_test(NAME renderer.coherent_off COMMAND $<TARGET_FILE:jage_dev> quality matrix --require-pass --size 320x180 --frames 0 --out ${CMAKE_CURRENT_BINARY_DIR}/coherent-off
             --scenes test-scene,lamp-room,lamp-room-dense,probe-room,cells-meadow,rain-stage,skin-head --profiles desktop,low
             --keys shadows.sun,shadows.local_resolution,shadows.local_atlas,shadows.local_update,shadows.local_moving_interval,shadows.sun_update,shadows.atlas,shadows.levels,shadows.level_resolution,shadows.filter,reflections.max_probes,reflections.every_frame,reflections.blending,reflections.box_projection,weather.rain_density,weather.rain_drops,weather.rain_impacts,weather.wetness,weather.overhead_map,vegetation.density,vegetation.cells,textures.mip_limit,render.scale,render.scale_filter,skin.scatter,impostors.march_steps,impostors.wind,render.mip_bias)
    set_tests_properties(renderer.coherent_off PROPERTIES TIMEOUT 900 LABELS "no-sanitizer" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
endif()
# on every backend: no pipeline after a commit; on Metal every frame after it a fresh start's of the same age
# the address and thread sanitizers' resident memory holds their shadow and quarantine, which grow with the run and the load: no rise bound, the rise is printed
# Metal's validation layers hold memory of their own for each pipeline the timed device makes (manual 15, "Quality change")
if(APPLE AND JAGE_RENDERER_TEST_METAL_VALIDATION)
    set(_jage_rise_bounds --max-rise-mib 720 --max-rise-software-mib 1600)
else()
    set(_jage_rise_bounds --max-rise-mib 600 --max-rise-software-mib 1600)
endif()
if(JAGE_SANITIZER MATCHES "address|thread")
    set(_jage_rise_bounds)
endif()
add_test(NAME renderer.quality_change COMMAND $<TARGET_FILE:jage_dev> quality change --require --size 320x180 --frames 12 --scenes test-scene,weather-stage,impostors,decals --tiers low,high,low ${_jage_rise_bounds}
         --out ${CMAKE_CURRENT_BINARY_DIR}/quality-change)
set_tests_properties(renderer.quality_change PROPERTIES TIMEOUT 1800 SKIP_REGULAR_EXPRESSION "no native GPU backend" FAIL_REGULAR_EXPRESSION "medians [0-9.]+ and 0\\.00" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
# a failing check names itself: a rise bound of 1 MiB fails and says so on every backend
add_test(NAME renderer.quality_change_names_failures COMMAND $<TARGET_FILE:jage_dev> quality change --require --size 320x180 --frames 8 --scenes test-scene --tiers low,high --max-rise-mib 1 --max-rise-software-mib 1
         --out ${CMAKE_CURRENT_BINARY_DIR}/quality-change-names-failures)
set_tests_properties(renderer.quality_change_names_failures PROPERTIES TIMEOUT 900 SKIP_REGULAR_EXPRESSION "no native GPU backend" PASS_REGULAR_EXPRESSION "test-scene: FAILED, resident memory rises by" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
# what both tiers hold at once during a change at 1920x1080, where the backend reports its memory by name (manual 08, "Memory by name"), at one render scale
add_test(NAME renderer.quality_change_memory COMMAND $<TARGET_FILE:jage_dev> quality change --require --size 1920x1080 --frames 24 --scenes test-scene,weather-stage --tiers low,high,low --set render.scale=1 --max-overlap-mib 64
         --out ${CMAKE_CURRENT_BINARY_DIR}/quality-change-memory)
set_tests_properties(renderer.quality_change_memory PROPERTIES TIMEOUT 900 LABELS "no-sanitizer" SKIP_REGULAR_EXPRESSION "no native GPU backend;the backend reports no memory by name" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
# a tier change across render scales also holds the old scale's scene targets until the frames in flight retire (manual 15, "Render scale")
# a hang guard: five times its time alone, 568 s under the thread sanitizer (manual 01, "Test presets")
if(NOT JAGE_SANITIZER STREQUAL "")
    set(_jage_scale_memory_timeout 2900)
else()
    set(_jage_scale_memory_timeout 900)
endif()
add_test(NAME renderer.quality_change_scale_memory COMMAND $<TARGET_FILE:jage_dev> quality change --require --size 1920x1080 --frames 24 --scenes test-scene --tiers low,high,low --max-overlap-mib 144
         --out ${CMAKE_CURRENT_BINARY_DIR}/quality-change-scale-memory)
set_tests_properties(renderer.quality_change_scale_memory PROPERTIES TIMEOUT ${_jage_scale_memory_timeout} SKIP_REGULAR_EXPRESSION "no native GPU backend;the backend reports no memory by name" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};JAGE_BATCH=1;${_jage_metal_validation_env}")
# The cull stage's random field (manual 15, "Cull stage"): a million instances, the push gate configures a tenth.
set(JAGE_CULL_TEST_INSTANCES 1000000 CACHE STRING "Instances of the cullgpu suite's random field")
set_property(TEST renderer.cullgpu APPEND PROPERTY ENVIRONMENT "JAGE_CULL_TEST_INSTANCES=${JAGE_CULL_TEST_INSTANCES}")
# the cli suite in two processes at once, as CTest -j, other presets and other worktrees run it;
# a fixed temp path or another shared resource shows up as a failing copy with its full output.
# Measured 45 to 91 s across the four macOS presets under full machine load, 213 s for both rounds under Metal validation on macos-clang (load 5 to 10); the timeout leaves headroom.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
# a sanitizer slows the copies until they overlap for their whole run, so one round there stands for the two of a plain build
if(JAGE_SANITIZER STREQUAL "")
    set(_jage_cli_parallel_rounds 2)
else()
    set(_jage_cli_parallel_rounds 1)
endif()
jage_python_test(NAME renderer.cli_parallel COMMAND ${JAGE_ROOT}/tools/stress/parallel_suite.py --copies 2 --rounds ${_jage_cli_parallel_rounds} --logs ${CMAKE_CURRENT_BINARY_DIR}/cli_parallel -- $<TARGET_FILE:jage_renderer_tests> cli)
set_tests_properties(renderer.cli_parallel PROPERTIES TIMEOUT 900 ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};${_jage_metal_validation_env}")
# jage clipmap sheet of a GI scene and the refusals of its options (manual 15, "GI scenes and the reference")
add_test(NAME renderer.gi_sheet COMMAND ${CMAKE_COMMAND} -DJAGE=$<TARGET_FILE:jage_dev> -DOUT=${CMAKE_CURRENT_BINARY_DIR}/gi-sheet -P ${CMAKE_CURRENT_SOURCE_DIR}/gi_sheet.cmake)
set_tests_properties(renderer.gi_sheet PROPERTIES TIMEOUT 300 SKIP_REGULAR_EXPRESSION "no native GPU backend" ENVIRONMENT "JAGE_SHADER_LIBRARY=${JAGE_SHADER_LIBRARY_DIR};CI=1")
