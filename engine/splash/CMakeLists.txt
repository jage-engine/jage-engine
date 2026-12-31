# jage::splash - the splash screen: the project setting, the timeline and layout, the GPU presenter
# on the render graph, the CPU reference compositor, the boot sequence that presents it from the first frame and the CLI.
add_library(jage_splash STATIC src/settings.cpp src/timeline.cpp src/reference.cpp src/presenter.cpp src/stage_requests.cpp src/status_line.cpp src/boot.cpp src/splash_commands.cpp)
add_library(jage::splash ALIAS jage_splash)
target_include_directories(jage_splash PUBLIC include)
target_link_libraries(jage_splash PUBLIC jage::core jage::schema jage::platform jage::assets jage::rhi jage::rendergraph jage::shaders PRIVATE jage::scene jage::renderer jage::jobs jage::ui jage::text)
jage_apply_warnings(jage_splash)
