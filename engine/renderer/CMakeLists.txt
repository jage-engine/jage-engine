# jage::renderer - the Forward+ renderer: components, GPU stores, extraction, batching,
# clustered lights, the forward passes, the material library, the water and the shader graph materials.
add_library(jage_flipbook OBJECT src/flipbook.cpp)
target_include_directories(jage_flipbook PRIVATE include)
target_link_libraries(jage_flipbook PRIVATE jage::scene jage::assets)
jage_apply_warnings(jage_flipbook)
add_library(jage_renderer STATIC $<TARGET_OBJECTS:jage_flipbook> src/jage_final_gather.cpp src/math.cpp src/load_room.cpp src/load_uploads.cpp src/loaded_textures.cpp src/loader_threads.cpp src/camera.cpp src/dynamic_mesh.cpp src/runtime_texture.cpp src/shader_globals.cpp src/runtime_material.cpp src/runtime.cpp src/draws.cpp src/components.cpp src/gpu.cpp src/shared_content.cpp src/texture_mip_limit.cpp src/derived_textures.cpp src/extract.cpp src/renderer.cpp src/cluster_lists.cpp src/shadows.cpp src/local_shadows.cpp src/overhead_map.cpp src/sun_visibility.cpp src/instance_store.cpp src/cull_stage.cpp src/triangle_budget.cpp src/view_work.cpp src/post.cpp src/post_passes.cpp src/aa_temporal.cpp src/upscaler.cpp src/upscaler_pass.cpp src/upscaler_fsr.cpp src/upscaler_xess.cpp src/exposure.cpp src/features.cpp src/renderer_settings.cpp src/quality.cpp src/quality_resolve.cpp src/quality_settings.cpp src/quality_values.cpp src/quality_registry.cpp src/quality_commands.cpp src/quality_checks.cpp src/quality_change.cpp src/python_surface.cpp src/ambient_occlusion.cpp src/contact_shadows.cpp src/lit_history.cpp src/reflections.cpp src/shadow_penumbra.cpp src/light_shafts.cpp src/fog_lights.cpp src/light_functions.cpp src/light_layers.cpp src/depth_pyramid.cpp src/occlusion.cpp src/portals.cpp src/blue_noise.cpp src/scene_clipmap.cpp src/scene_clipmap_walk.cpp src/environment.cpp src/environment_pass.cpp src/reflection_probes.cpp src/reflection_probe_pass.cpp src/planar_reflections.cpp src/project_assets.cpp src/preview.cpp src/occlusion_check.cpp src/upscaler_info.cpp src/renderer_commands.cpp src/materials.cpp src/skin.cpp src/material_passes.cpp src/water_material.cpp src/water_pass.cpp src/impostor.cpp src/impostor_capture.cpp src/impostors_beside.cpp src/hlod.cpp src/hlod_runtime.cpp src/bench.cpp src/decals.cpp src/decal_pass.cpp src/perceptual.cpp src/image_commands.cpp src/sprite_commands.cpp src/sprite_draw.cpp src/sprite_assets.cpp src/sorting_layers.cpp src/transparent_order.cpp src/graph_materials.cpp src/ground_patch.cpp src/skinning.cpp src/asset_release.cpp src/asset_await.cpp src/streamed_assets.cpp src/streamed_assets_commands.cpp src/tool_textures.cpp src/camera_background.cpp src/sky_tables.cpp src/texture_draw.cpp src/window_registry.cpp src/material_draw.cpp src/material_slots.cpp src/material_names.cpp src/view_modes.cpp src/group_impostor.cpp src/impostor_preview.cpp src/held_settings.cpp src/world_programs.cpp)
target_sources(jage_renderer PRIVATE src/camera2d.cpp)
add_library(jage::renderer ALIAS jage_renderer)
target_include_directories(jage_renderer PUBLIC include)
target_link_libraries(jage_renderer PUBLIC jage::core jage::platform jage::schema jage::ecs jage::assets jage::rhi jage::rendergraph jage::shaders jage::scene jage::jobs jage::shadergraph jage::weather PRIVATE jage::streaming_index jage::python_gen)
jage_apply_warnings(jage_renderer)
target_sources(jage_renderer PRIVATE src/stand_in_requests.cpp)

jage_third_party_notice(
    NAME "Lee Perry-Smith head scan (Infinite Realities)"
    VERSION "2010"
    LICENSE "CC-BY-3.0"
    URL "https://github.com/mrdoob/three.js/tree/dev/examples/models/gltf/LeePerrySmith"
    USE "renderer skin acceptance test fixture"
    FILES "${JAGE_ROOT}/engine/renderer/tests/fixtures/skin/LeePerrySmith/LeePerrySmith_License.txt"
    ENGINE_ONLY
    RUNTIME_EXCLUDE
)

target_sources(jage_renderer PRIVATE src/cloth.cpp)
