# jage::shadergraph - the shader graph (manual chapter 21): the graph document, the node library
# with JAGE's node functions, the code generator for the Lit and Unlit master stacks, the material schema
# of a graph and the CLI.
add_library(jage_shadergraph STATIC
    src/graph.cpp src/library.cpp src/node_functions.cpp src/space_transform.cpp src/code_reads.cpp src/codegen.cpp
    src/nodes_master.cpp src/nodes_input.cpp src/nodes_math.cpp src/nodes_artistic.cpp src/nodes_channel.cpp
    src/nodes_uv.cpp src/nodes_procedural.cpp src/nodes_utility.cpp src/tools.cpp src/material.cpp src/commands.cpp)
add_library(jage::shadergraph ALIAS jage_shadergraph)
target_include_directories(jage_shadergraph PUBLIC include)
target_link_libraries(jage_shadergraph PUBLIC jage::core jage::schema jage::platform jage::shaders)
jage_apply_warnings(jage_shadergraph)
