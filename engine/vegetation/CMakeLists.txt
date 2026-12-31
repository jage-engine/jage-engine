# jage::vegetation - vegetation cells (manual chapter 48): the cells file, the cover table and its limits, the chunks
# around the camera, the CPU stage, the CLI twin `jage vegetation` and its probes; every profile, the server's client bake included.
add_library(jage_vegetation STATIC src/cells.cpp src/table.cpp src/resident.cpp src/world.cpp src/stage.cpp src/vegetation_commands.cpp)
add_library(jage::vegetation ALIAS jage_vegetation)
target_include_directories(jage_vegetation PUBLIC include)
target_link_libraries(jage_vegetation PUBLIC jage::core jage::schema jage::scene PRIVATE jage::platform jage::assets jage::jobs)
jage_apply_warnings(jage_vegetation)
# the renderer twin (manual 48, "Drawing", "GPU stage"): the table baked, the GPU stage, the vegetation domain's draws, project views and measurements
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_vegetation_render STATIC src/render.cpp src/casters.cpp src/gpu_stage.cpp src/project_view.cpp src/render_commands.cpp)
    add_library(jage::vegetation_render ALIAS jage_vegetation_render)
    target_link_libraries(jage_vegetation_render PUBLIC jage::vegetation jage::terrain_render jage::renderer jage::streaming jage::shadergraph PRIVATE jage::rhi jage::rendergraph jage::shaders jage::platform jage::assets jage::scene jage::ecs jage::jobs)
    jage_apply_warnings(jage_vegetation_render)
    jage_fp_class(jage_vegetation_render RELAXED)
endif()
