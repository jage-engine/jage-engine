# jage::tween - the engine's tweens (manual chapter 43): the simulation tier's tracks as enableable components on the
# entity they move, the presentation stage outside the world, the 31 eases, control, events and `jage tween`.
add_library(jage_tween STATIC src/track.cpp src/ease.cpp src/math.cpp src/components.cpp src/origin.cpp src/system.cpp src/tween.cpp src/stage.cpp src/requests.cpp src/scenario.cpp src/probes.cpp src/commands.cpp src/abi_tween.cpp)
add_library(jage::tween ALIAS jage_tween)
target_include_directories(jage_tween PUBLIC include)
target_link_libraries(jage_tween PUBLIC jage::core jage::schema jage::ecs jage::sim jage::scene PRIVATE jage::jobs jage::platform jage::scripting)
jage_apply_warnings(jage_tween)

# Presentation writers (PropertyBlock, RuntimeMaterial, audio buses and parameters): left out of the server profile.
if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_tween_present STATIC src/present.cpp)
    add_library(jage::tween_present ALIAS jage_tween_present)
    target_link_libraries(jage_tween_present PUBLIC jage::tween PRIVATE jage::renderer jage::audio jage::scripting)
    jage_apply_warnings(jage_tween_present)
    jage_fp_class(jage_tween_present RELAXED)
endif()
