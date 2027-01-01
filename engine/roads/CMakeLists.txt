include(JageManifold)
add_library(jage_roads STATIC src/document.cpp src/kind.cpp src/line.cpp src/problem.cpp
    src/network.cpp src/validate.cpp src/edits.cpp src/commands.cpp src/needs.cpp
    src/junction.cpp src/junction_arms.cpp src/junction_check.cpp src/junction_clip.cpp src/junction_ground.cpp src/junction_level.cpp src/junction_marks.cpp src/junction_mesh.cpp src/junction_outline.cpp src/junction_rings.cpp)
add_library(jage::roads ALIAS jage_roads)
target_sources(jage_roads PRIVATE src/survey.cpp src/survey_fit.cpp src/survey_read.cpp
    src/survey_join.cpp src/survey_widths.cpp src/survey_review.cpp)
target_sources(jage_roads PRIVATE src/street.cpp src/street_plan.cpp src/street_marks.cpp src/street_mesh.cpp)
target_include_directories(jage_roads PUBLIC include)
target_link_libraries(jage_roads PUBLIC jage::core jage::schema PRIVATE jage::platform jage::scripting jage_clipper2)
jage_apply_warnings(jage_roads)
# Clipper2 reports a refusal by throwing
jage_exception_boundary(src/junction_clip.cpp)
target_sources(jage_roads PRIVATE src/barrier.cpp src/barrier_mesh.cpp)
target_sources(jage_roads PRIVATE src/railway.cpp src/rail_train.cpp src/rail_crossing.cpp src/rail_service.cpp)
target_sources(jage_roads PRIVATE src/rail_mesh.cpp src/rail_bed.cpp src/rail_shapes.cpp src/rail_cars.cpp)

if(NOT JAGE_PROFILE STREQUAL "server")
    add_library(jage_roads_render STATIC src/rail_display.cpp src/rail_surface.cpp)
    add_library(jage::roads_render ALIAS jage_roads_render)
    target_link_libraries(jage_roads_render PUBLIC jage::roads PRIVATE jage::renderer jage::jobs jage::scripting)
    jage_apply_warnings(jage_roads_render)
    jage_fp_class(jage_roads_render RELAXED)
endif()
