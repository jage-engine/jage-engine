# the predicted third-person controller, on the server and the client
add_library(jage_third_person STATIC src/third_person.cpp src/volume.cpp src/first_person.cpp src/top_down.cpp)
add_library(jage::third_person ALIAS jage_third_person)
target_include_directories(jage_third_person PUBLIC include)
target_link_libraries(jage_third_person PUBLIC jage::physics jage::animation)
jage_apply_warnings(jage_third_person)

# camera rigs: evaluated against the view and physics queries, selected by the sequencer's brain
add_library(jage_character_camera STATIC EXCLUDE_FROM_ALL src/camera.cpp src/camera_components.cpp src/camera_commands.cpp src/starter_kits.cpp)
add_library(jage::character_camera ALIAS jage_character_camera)
target_include_directories(jage_character_camera PUBLIC include)
target_link_libraries(jage_character_camera PUBLIC jage::ecs jage::schema jage::scene jage::renderer PRIVATE jage::third_person jage::physics jage::platform)
jage_apply_warnings(jage_character_camera)
jage_fp_class(jage_character_camera RELAXED)
