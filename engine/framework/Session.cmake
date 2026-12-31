target_sources(jage_framework PRIVATE src/boot.cpp src/session.cpp src/save_menus.cpp)
target_link_libraries(jage_framework PUBLIC jage::persist)
