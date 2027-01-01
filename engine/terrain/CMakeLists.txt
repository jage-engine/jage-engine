# jage::terrain - world terrain (manual chapter 42): the world's u16 height grid, the border validator over every shared
# sample and corner, tile import and export, the CLI twin `jage terrain` and its probes.
add_library(jage_terrain STATIC src/validate.cpp src/apron.cpp
    src/surface.cpp src/seams.cpp src/tiles.cpp src/terrain_commands.cpp src/sculpt.cpp src/brushes.cpp src/edit.cpp src/files_behind.cpp src/quad_edit.cpp src/palette.cpp src/ground_edit.cpp src/region.cpp src/copy.cpp src/live_stroke.cpp src/live_quads.cpp src/survey_readers.cpp src/survey_features.cpp src/survey.cpp)
add_library(jage::terrain ALIAS jage_terrain)
target_include_directories(jage_terrain PUBLIC include)
target_link_libraries(jage_terrain PUBLIC jage::core jage::scene PRIVATE jage::platform jage::assets jage::physics)
set_target_properties(jage_terrain PROPERTIES LINK_INTERFACE_MULTIPLICITY 3)
jage_apply_warnings(jage_terrain)
# the renderer twin (manual 15, "Terrain"): CDLOD selection, the slot pool, the passes' draws, `jage terrain render` (not in the server profile)
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_terrain_render STATIC src/render_model.cpp src/jage_terrain_clipmap.cpp src/render_material.cpp src/render.cpp src/relief.cpp src/relief_render.cpp src/render_sample.cpp src/render_checks.cpp src/render_commands.cpp src/render_stream.cpp)
    add_library(jage::terrain_render ALIAS jage_terrain_render)
    target_link_libraries(jage_terrain_render PUBLIC jage::terrain jage::renderer PUBLIC jage::streaming PRIVATE jage::rhi jage::rendergraph jage::shaders jage::platform jage::assets jage::scene jage::ecs jage::jobs)
    jage_apply_warnings(jage_terrain_render)
    jage_fp_class(jage_terrain_render RELAXED)
endif()
