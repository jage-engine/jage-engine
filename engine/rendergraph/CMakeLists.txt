# jage::rendergraph - the render graph above the RHI.
add_library(jage_rendergraph STATIC src/graph.cpp src/test_graph.cpp)
add_library(jage::rendergraph ALIAS jage_rendergraph)
target_include_directories(jage_rendergraph PUBLIC include)
target_link_libraries(jage_rendergraph PUBLIC jage::core jage::rhi jage::jobs PRIVATE jage::shaders jage::platform)
jage_apply_warnings(jage_rendergraph)
