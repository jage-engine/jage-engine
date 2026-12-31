# jage::vfx - particle systems and trails (row 22, manual chapter 31): the particle system's modules as components, the
# deterministic CPU simulation on the job system, the GPU path in vfx_particles.slang, the renderer's particle source, budgets
# and LOD per platform profile, particle assets, the CLI and editor commands; the VFX graph's skinned samplers read jage::animation's poses.
add_library(jage_vfx STATIC src/components.cpp src/curves.cpp src/simulate.cpp src/system.cpp src/render.cpp src/sprites.cpp src/asset.cpp src/vfx_commands.cpp src/graph.cpp src/graph_library.cpp src/graph_tools.cpp src/graph_ops.cpp src/graph_run.cpp src/graph_asset.cpp src/graph_system.cpp src/vfxgraph_commands.cpp src/sample_assets.cpp)
add_library(jage::vfx ALIAS jage_vfx)
target_include_directories(jage_vfx PUBLIC include)
target_link_libraries(jage_vfx PUBLIC jage::core jage::schema jage::ecs jage::sim jage::scene jage::renderer jage::vfx_stop PRIVATE jage::jobs jage::platform jage::rhi jage::rendergraph jage::shaders jage::assets jage::animation jage::physics)
jage_apply_warnings(jage_vfx)
# jage::vfx_stop - the strict side of vfx (manual 31, "Stop actions"): vfx-late (spawn, the presentation adds, the stop count and
# its actions, trail autodestruct), the requests, the curve functions it shares with the simulation, the VFX graph compiler (manual 49). It and jage_vfx call each
# other (attach_stop and the requests one way, instantiate_asset, bind_asset and the System the other): a declared cycle.
add_library(jage_vfx_stop STATIC src/stop.cpp src/curve_eval.cpp src/graph_compile.cpp src/graph_bounds.cpp src/graph_slang.cpp)
add_library(jage::vfx_stop ALIAS jage_vfx_stop)
target_include_directories(jage_vfx_stop PUBLIC include)
target_link_libraries(jage_vfx_stop PUBLIC jage::core jage::schema jage::ecs jage::sim jage::scene jage::vfx jage::assets PRIVATE jage::platform)
set_target_properties(jage_vfx jage_vfx_stop PROPERTIES LINK_INTERFACE_MULTIPLICITY 3)
jage_apply_warnings(jage_vfx_stop)
