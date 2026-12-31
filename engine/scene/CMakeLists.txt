# jage::scene - the scene document, commands, prefabs, multi-scene and semantic diff.
add_library(jage_scene STATIC src/components.cpp src/document.cpp src/filed_text.cpp src/commands.cpp src/prefab.cpp src/references.cpp src/world.cpp src/diff.cpp src/project.cpp src/project_loader.cpp src/project_lock.cpp src/ecs_bridge.cpp src/scene_commands.cpp src/runtime.cpp src/scene_hooks.cpp src/asset_users.cpp src/synthetic.cpp src/mat4.cpp src/transform.cpp src/terrain.cpp src/origin.cpp)
target_sources(jage_scene PRIVATE src/camera2d.cpp src/paint_pattern.cpp)
add_library(jage::scene ALIAS jage_scene)
target_include_directories(jage_scene PUBLIC include)
target_link_libraries(jage_scene PUBLIC jage::core jage::schema jage::platform jage::ecs jage::jobs jage::sim)
jage_apply_warnings(jage_scene)
jage_third_party_notice(NAME "Mesa GLU" VERSION 9.0.3 LICENSE SGI-B-2.0 URL https://gitlab.freedesktop.org/mesa/glu
    USE "every build: the inverse of a 4 x 4 matrix (mat4.cpp, Matrices.cs, occlusion.cpp, fbx.cpp and annotate_pick.cpp, after __gluInvertMatrixd of project.c)"
    FILES "${JAGE_ROOT}/docs/licensing/third-party/mesa-glu-LICENSE.txt")
