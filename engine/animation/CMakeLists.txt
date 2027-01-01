# jage::animation - skeletons, clips with compression, the evaluator with its three state tiers, graphs, avatars and
# retargeting, the pose modifiers, part composition and the crowd path (manual chapter 32). No renderer: the
# server profile runs tier A; the renderer reads poses through Renderer::set_pose_source.
add_library(jage_animation STATIC src/pose.cpp src/skeleton.cpp src/clip.cpp src/graph.cpp src/movement.cpp src/movement_together.cpp src/gait.cpp src/gait_run.cpp src/posture.cpp src/body_skin.cpp src/reaction.cpp src/animator.cpp src/avatar.cpp
    src/modifiers.cpp src/motion_matching.cpp src/components.cpp src/system.cpp src/parts.cpp src/commands.cpp src/probes.cpp src/abi_anim.cpp src/project_assets.cpp src/warp.cpp
    src/constraint.cpp src/ik.cpp src/interaction.cpp src/record.cpp src/full_body_ik.cpp src/distance.cpp src/hands.cpp src/traversal.cpp src/twist.cpp src/contacts.cpp src/clip_solve.cpp src/crowd_groups.cpp)
add_library(jage::animation ALIAS jage_animation)
include(JageHandcraft)
target_include_directories(jage_animation PUBLIC include)
target_link_libraries(jage_animation PUBLIC jage::core jage::schema jage::platform jage::ecs jage::jobs jage::sim jage::scene jage::assets jage::scripting PRIVATE jage::physics)
jage_apply_warnings(jage_animation)
# what looks back at a figure's last seconds: a library of its own that `jage` and its editor link, so no player carries it (manual 32, "Rewind")
add_library(jage_animation_rewind STATIC rewind/src/recorder.cpp rewind/src/recording.cpp rewind/src/commands.cpp)
add_library(jage::animation_rewind ALIAS jage_animation_rewind)
target_include_directories(jage_animation_rewind PUBLIC rewind/include)
target_link_libraries(jage_animation_rewind PUBLIC jage::animation)
jage_apply_warnings(jage_animation_rewind)
jage_fp_class(jage_animation_rewind STRICT)
