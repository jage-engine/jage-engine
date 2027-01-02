# FileTransaction and KeptStore, shared with headless document migrations in every profile (manual 14, "File transactions").
add_subdirectory(file_transactions)

# jage::editor - the editor shell (manual 14): commands, session, MCP server, docking,
# panels and the windowed application over the UI runtime.
add_library(jage_editor STATIC src/aa_editor_commands.cpp src/commands.cpp src/session_save.cpp src/collider_check.cpp src/play_from_view.cpp src/gone_names.cpp src/held_prefabs.cpp src/play_start.cpp src/play_keep.cpp src/edit_systems.cpp src/brush_stroke.cpp src/object_brush.cpp src/object_brush_commands.cpp src/object_brush_ground.cpp src/object_brush_panel.cpp src/object_brush_points.cpp src/object_brush_set.cpp src/object_brush_work.cpp src/terrain_copy_commands.cpp src/terrain_copy_objects.cpp src/scene_tool.cpp src/scene_tool_commands.cpp src/scene_tool_presets.cpp src/view_tools.cpp src/chunk_space.cpp src/streamed_statics.cpp src/streamed_components.cpp src/sequence_commands.cpp src/asset_file_commands.cpp src/asset_new_id.cpp src/asset_create_commands.cpp src/volume_editor_commands.cpp src/asset_drop.cpp src/texture_sets.cpp src/texture_set_commands.cpp src/texture_set_panel.cpp src/texture_set_scripts.cpp src/asset_thumbs.cpp src/thumb_render.cpp src/renderer_features.cpp src/hierarchy_edit.cpp src/entity_menu.cpp src/asset_index.cpp src/asset_references.cpp src/session.cpp src/session_files.cpp src/project_update.cpp src/project_migrations.cpp src/console.cpp src/unsaved_work.cpp src/editor_commands.cpp src/arrange_commands.cpp src/mcp.cpp src/editor_cli.cpp src/docking.cpp src/layout_commands.cpp src/panels_core.cpp src/hierarchy_rows.cpp src/menus.cpp src/create_objects.cpp src/palette_panel.cpp src/inspector.cpp src/inspector_sections.cpp src/inspector_lock.cpp src/component_source.cpp src/inspector_attributes.cpp src/color_picker.cpp src/material_preview.cpp src/viewport_profiler.cpp src/orientation_gizmo.cpp src/assets_panel.cpp src/rendering.cpp src/script_panel.cpp src/ui_editor_commands.cpp src/ide.cpp src/own_editor.cpp src/ide_support.cpp src/launch.cpp src/mcp_paths.cpp src/mcp_text.cpp src/tool_canvas.cpp src/tool_canvas_commands.cpp src/tool_editor_commands.cpp src/lsp.cpp src/app.cpp src/splash_panel.cpp src/decal_commands.cpp src/reflection_probe_commands.cpp src/sprite_commands.cpp src/sprite_slicer_panel.cpp src/sprite_atlas_commands.cpp src/blender_commands.cpp src/world_commands.cpp src/world_audit.cpp src/world_audit_panel.cpp src/sim_editor_commands.cpp src/geo_editor_commands.cpp src/run_editor_commands.cpp src/player_protocol.cpp src/python_surface.cpp src/graph.cpp src/graph_canvas.cpp src/graph_layout.cpp src/shadergraph_panel.cpp src/editor_code.cpp src/editor_packages.cpp src/project_panels.cpp src/script_editor_commands.cpp src/build_panel.cpp src/net_editor_commands.cpp src/vfx_panel.cpp src/vfx_graph_panel.cpp src/key_editor.cpp src/key_presets.cpp src/key_library.cpp src/vfx_graph_canvas.cpp src/vfx_graph_commands.cpp src/vfx_graph_preview.cpp src/graph_inspector.cpp src/audio_panel.cpp src/audio_environment.cpp src/audio_surfaces.cpp src/audio_effects.cpp src/animation_panels.cpp src/animation_graph_commands.cpp src/animation_graph_panel.cpp src/animation_preview.cpp src/move_modifier_commands.cpp src/rewind_commands.cpp src/rewind_panel.cpp src/localisation_panel.cpp src/icons.cpp src/csg_editor_commands.cpp src/physics_editor_commands.cpp src/physics_material_commands.cpp src/navigation_editor_commands.cpp src/spline_editor_commands.cpp src/corridor_live.cpp src/corridor_plants.cpp src/scene_handles.cpp src/ar_editor_commands.cpp src/water_editor_commands.cpp src/attach.cpp src/debug_editor_commands.cpp src/new_project.cpp src/launcher_commands.cpp src/viewport_world.cpp src/view_sources.cpp src/restart.cpp src/view_clock.cpp src/edit_mirror.cpp src/helpers.cpp src/view_look.cpp src/edit_marks.cpp src/edit_step.cpp src/undo_table.cpp src/game_view.cpp src/clipmap_editor_commands.cpp src/reflections_editor_commands.cpp src/local_shadow_editor_commands.cpp src/shadow_cache_editor_commands.cpp src/gizmo.cpp src/scene_ray.cpp src/cells_view.cpp src/vegetation_editor_commands.cpp src/streamed_world.cpp src/terrain_tool.cpp src/terrain_tool_commands.cpp src/model_commands.cpp src/operation_commands.cpp src/derive_command.cpp src/tour.cpp src/start_view.cpp src/crash_notice.cpp src/crash_commands.cpp src/help_commands.cpp src/manual_site.cpp src/manual_site_assets.cpp src/manual_site_csharp.cpp src/packages_panel.cpp src/device_commands.cpp src/engine_parts.cpp src/annotations_panel.cpp src/annotate_commands.cpp src/terrain_editor_commands.cpp src/terrain_unsaved.cpp src/writes_behind.cpp src/terrain_panel.cpp src/terrain_survey_commands.cpp src/prefab_commands.cpp src/spline_tool.cpp src/screenshot.cpp src/bar_fit.cpp src/shader_globals_commands.cpp src/inspector_commands.cpp src/scene_gizmos.cpp src/document_rename.cpp src/project_setting_commands.cpp src/preferences.cpp src/impostor_commands.cpp src/preferences_panel.cpp src/pen_page.cpp src/key_sets.cpp)
add_library(jage::editor ALIAS jage_editor)
target_sources(jage_editor PRIVATE src/model_preview.cpp)
target_sources(jage_editor PRIVATE src/gizmos.cpp src/gizmo_batches.cpp src/validators.cpp)
target_include_directories(jage_editor PUBLIC include PRIVATE src)
target_sources(jage_editor PRIVATE
    src/road_window.cpp src/road_commands.cpp src/road_tools.cpp src/road_drawing.cpp
    src/road_profile.cpp src/road_properties.cpp src/road_things.cpp src/road_surface.cpp src/road_objects.cpp)
target_sources(jage_editor PRIVATE
    src/object_why.cpp
    ../audio/src/why_sound.cpp
    ../navigation/src/why_navigation.cpp
    ../physics/src/why_motion.cpp
    ../renderer/src/why_visible.cpp
    ../scripting/src/why_script.cpp
    ../ui/src/why_click.cpp)
target_link_libraries(jage_editor PUBLIC jage::trace jage::file_transactions jage::ar jage::core jage::platform jage::scene jage::ui jage::ecs jage::sim jage::geo jage::schema jage::assets jage::rhi jage::jobs jage::splash jage::python_gen jage::shadergraph jage::scripting jage::script_bindings jage::replication jage::vfx jage::audio jage::player jage::build jage::export_feed jage::host_tools jage::animation jage::animation_rewind jage::csg jage::navigation jage::navigation_assets $<TARGET_NAME_IF_EXISTS:jage_csg_render> jage::physics jage::physics_assets jage::spline jage::terrain jage::water jage::weather jage::renderer jage::rendergraph jage::shaders jage::streaming jage::debug)
target_link_libraries(jage_editor PRIVATE jage::sequencer jage::roads)
target_sources(jage_editor PRIVATE src/names_elsewhere.cpp src/terms_window.cpp src/terms_language.cpp)
target_link_libraries(jage_editor PRIVATE jage::framework)  # the screen reader's announcements for the terms window
target_sources(jage_editor PRIVATE src/file_questions.cpp src/about_panel.cpp src/start_picture.cpp src/start_window.cpp src/scene_2d_overlay.cpp src/tile_palette.cpp src/tile_palette_panel.cpp)
jage_apply_warnings(jage_editor)
# the tour's steps and the panels' chapters where an install has them (share/jage/editor, manual 14 "The tour")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/data/tour.json" "${JAGE_BINARY_ROOT}/share/jage/editor/tour.json" COPYONLY)
# remove stale Python bytecode directories left under tools/blender by pre-fix Blender runs
file(GLOB_RECURSE _jage_blender_pycache LIST_DIRECTORIES TRUE "${JAGE_ROOT}/tools/blender/__pycache__")
set(_jage_removed_pycache "")
foreach(_p ${_jage_blender_pycache})
    get_filename_component(_pname "${_p}" NAME)
    if(IS_DIRECTORY "${_p}" AND NOT IS_SYMLINK "${_p}" AND _pname STREQUAL "__pycache__")
        file(REMOVE_RECURSE "${_p}")
        list(APPEND _jage_removed_pycache "${_p}")
    endif()
endforeach()
if(_jage_removed_pycache)
    message(STATUS "Removed stale Blender bytecode directories: ${_jage_removed_pycache}")
endif()
# the JAGE Bridge add-on beside the binaries (share/jage/blender), copied so Blender never writes __pycache__ into the source tree
set(_jage_bridge_dst "${JAGE_BINARY_ROOT}/share/jage/blender/jage_bridge")
if(IS_SYMLINK "${_jage_bridge_dst}")
    file(REMOVE "${_jage_bridge_dst}")
endif()
file(MAKE_DIRECTORY "${_jage_bridge_dst}")
file(GLOB _jage_bridge_files CONFIGURE_DEPENDS "${JAGE_ROOT}/tools/blender/jage_bridge/*.py")
foreach(_f ${_jage_bridge_files})
    file(RELATIVE_PATH _name "${JAGE_ROOT}/tools/blender/jage_bridge" "${_f}")
    if(IS_SYMLINK "${_jage_bridge_dst}/${_name}")
        file(REMOVE "${_jage_bridge_dst}/${_name}")
    endif()
    file(COPY_FILE "${_f}" "${_jage_bridge_dst}/${_name}" ONLY_IF_DIFFERENT)
endforeach()

target_sources(jage_editor PRIVATE src/cloth_editor.cpp)
if(TARGET jage_sequencer_present)
    target_link_libraries(jage_editor PUBLIC jage::sequencer_present)
    target_sources(jage_editor PRIVATE src/sequence_preview.cpp src/sequence_render.cpp src/sequencer_panel.cpp)
endif()
