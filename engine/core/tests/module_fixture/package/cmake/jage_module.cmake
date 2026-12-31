# A module with every hook and a library in each of the four places: a command, probes, a schema type, a world system, a Python binding and package for every
# program; a hosting provider and a script service of the server alone; a probe of the client; a panel of the editor. As a package it takes
# name, version and commit from its lock row. Its types stay off the wire, so it states no NETWORK_TYPES.
get_filename_component(_fixture "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
foreach(_part module server client editor)
    add_library(jage_fixture_${_part} STATIC "${_fixture}/src/fixture_${_part}.cpp")
    jage_apply_warnings(jage_fixture_${_part})
endforeach()
target_include_directories(jage_fixture_module PUBLIC "${_fixture}/src")
target_link_libraries(jage_fixture_module PUBLIC jage::core jage::schema jage::ecs jage::sim jage::python_gen)
target_link_libraries(jage_fixture_server PUBLIC jage::persist jage::scripting)
target_link_libraries(jage_fixture_client PUBLIC jage_fixture_module)
target_link_libraries(jage_fixture_editor PUBLIC jage::editor jage::platform jage::shaders)
set(_identity NAME fixture VERSION 0.0.1)
if(JAGE_MODULE_PACKAGE)
    set(_identity "")
endif()
jage_module(${_identity} LIBRARIES jage_fixture_module SERVER_LIBRARIES jage_fixture_server CLIENT_LIBRARIES jage_fixture_client EDITOR_LIBRARIES jage_fixture_editor
    PYTHON_BINDINGS ../src/fixture_python.cpp PYTHON_PACKAGES ../python/jage_fixture)
