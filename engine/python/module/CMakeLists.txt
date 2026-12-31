set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(JAGE_PYTHON_PACKAGE_ROOT "${JAGE_BINARY_ROOT}/python" CACHE INTERNAL "")
set(_pkg "${JAGE_PYTHON_PACKAGE_ROOT}/jage")
set(_src "${JAGE_ROOT}/engine/python/package/jage")

# The stamp carries the dependency; the stub directory is rewritten so stale stubs go.
# The struct bindings compile as _binding_units translation units, so no single compile holds them all.
set(_binding_units 10)
set(_gen_sources "${_gen}/jage_generated.cpp")
set(_gen_headers "")
math(EXPR _last_unit "${_binding_units} - 1")
foreach(_unit RANGE ${_last_unit})
    if(_unit LESS 10)
        set(_unit "0${_unit}")
    endif()
    list(APPEND _gen_sources "${_gen}/jage_generated_types_${_unit}.cpp")
    list(APPEND _gen_headers "${_gen}/jage_generated_types_${_unit}.hpp")
endforeach()
# The command functions fill these files in order, a next one when a file reaches its bound: kBindingCliFiles in generator.hpp.
set(_cli_files 8)
math(EXPR _last_cli "${_cli_files} - 1")
foreach(_file RANGE ${_last_cli})
    list(APPEND _gen_sources "${_gen}/jage_generated_cli_0${_file}.cpp")
endforeach()
add_custom_command(
    OUTPUT "${_gen}/python.stamp"
    BYPRODUCTS "${_gen}/_exports.py" ${_gen_sources} ${_gen_headers} "${_gen}/jage_generated.hpp"
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${_gen}/_jage"
    COMMAND ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> python --out "${_gen}" --units ${_binding_units}
    COMMAND ${CMAKE_COMMAND} -E touch "${_gen}/python.stamp"
    DEPENDS jage
    COMMENT "Generating the Python bindings and stubs (jage python)"
    VERBATIM)
add_custom_target(jage_python_generated DEPENDS "${_gen}/python.stamp")

get_property(_module_bindings GLOBAL PROPERTY JAGE_MODULE_PYTHON_BINDINGS)
get_property(_module_packages GLOBAL PROPERTY JAGE_MODULE_PYTHON_PACKAGES)
if("jage_editor" IN_LIST JAGE_WHOLE_ARCHIVE_TARGETS)
    set(_editor editor.cpp)
else()
    set(_editor editor_none.cpp)
endif()
if("jage_renderer" IN_LIST JAGE_WHOLE_ARCHIVE_TARGETS)
    set(_render render.cpp)
else()
    set(_render render_none.cpp)
endif()
nanobind_add_module(jage_python STABLE_ABI NB_STATIC NB_SUPPRESS_WARNINGS NOSTRIP
    module.cpp handles.cpp values.cpp world.cpp sim.cpp record.cpp cli.cpp ${_editor} ${_render} ${_gen_sources} ${_module_bindings})
add_dependencies(jage_python jage_python_generated)
# The private runtime headers are on the include path of the generated sources only; a module's bindings see jage/python/bindings.hpp.
set_source_files_properties(${_gen_sources} PROPERTIES GENERATED TRUE INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(jage_python PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
set_target_properties(jage_python PROPERTIES OUTPUT_NAME _jage LIBRARY_OUTPUT_DIRECTORY "${_pkg}" RUNTIME_OUTPUT_DIRECTORY "${_pkg}")
foreach(_cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${_cfg} _CFG)
    set_target_properties(jage_python PROPERTIES LIBRARY_OUTPUT_DIRECTORY_${_CFG} "${_pkg}" RUNTIME_OUTPUT_DIRECTORY_${_CFG} "${_pkg}")
endforeach()
if(NOT JAGE_PROFILE STREQUAL "server")
    set_target_properties(jage_python PROPERTIES JAGE_FONT_SUBSETTER ON)
endif()
jage_link_whole_archives(jage_python ${JAGE_WHOLE_ARCHIVE_TARGETS})
jage_link_module_identities(jage_python)
jage_exception_boundary_target(jage_python)
target_compile_definitions(jage_python PRIVATE JAGE_PYTHON_MODULE=1)
# Python loads the module into its own process: the CPU floor's check runs before the module's constructors (manual 04, "CPU floor")
set_target_properties(jage_python PROPERTIES JAGE_CPU_FLOOR_CHECK ON)
set_target_properties(jage_python PROPERTIES BUILD_RPATH "${JAGE_SLANG_LIB_DIR}")
jage_copy_shader_runtime(jage_python)
# Export only the init function, so the static C++ runtime cannot interpose on other extensions.
if(APPLE)
    target_link_options(jage_python PRIVATE "-Wl,-exported_symbol,_PyInit__jage")
elseif(NOT MSVC)
    target_link_options(jage_python PRIVATE "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/module.version" "-Wl,--exclude-libs,ALL")
    set_property(TARGET jage_python APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/module.version")
endif()
if(JAGE_PROFILE STREQUAL "server")
    if(APPLE)
        target_link_options(jage_python PRIVATE -Wl,-dead_strip_dylibs)
    elseif(NOT MSVC)
        target_link_options(jage_python PRIVATE -Wl,--as-needed)
    endif()
endif()
if(JAGE_PYTHON_STATIC_RUNTIME AND NOT APPLE AND NOT MSVC)
    target_link_options(jage_python PRIVATE -static-libstdc++ -static-libgcc)
endif()
if(MSVC AND CMAKE_MSVC_RUNTIME_LIBRARY STREQUAL "MultiThreaded")
    # static C++ runtime, but the interpreter's UCRT: one stdio and file descriptor table for the CLI capture
    target_link_options(jage_python PRIVATE /NODEFAULTLIB:libucrt.lib)
    target_link_libraries(jage_python PRIVATE ucrt.lib)
endif()
if(JAGE_SANITIZER STREQUAL "address" AND NOT APPLE AND NOT MSVC)
    # a module loaded into an uninstrumented interpreter takes the shared ASan runtime the test preloads
    target_link_options(jage_python PRIVATE -shared-libasan)
endif()

set(_package_files __init__.py _views.py py.typed types.py cli.py editor.py render.py modules/__init__.py)
set(_copies COMMAND ${CMAKE_COMMAND} -E make_directory "${_pkg}/modules")
foreach(_f IN LISTS _package_files)
    list(APPEND _copies COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_src}/${_f}" "${_pkg}/${_f}")
endforeach()
foreach(_dir IN LISTS _module_packages)
    get_filename_component(_name "${_dir}" NAME)
    list(APPEND _copies COMMAND ${CMAKE_COMMAND} -E copy_directory "${_dir}" "${JAGE_PYTHON_PACKAGE_ROOT}/${_name}")
endforeach()
add_custom_target(jage_python_package ALL
    ${_copies}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_gen}/_exports.py" "${_pkg}/_exports.py"
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${_pkg}/_jage"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${_gen}/_jage" "${_pkg}/_jage"
    DEPENDS jage_python jage_python_generated
    COMMENT "Assembling the Python package jage in ${JAGE_PYTHON_PACKAGE_ROOT}"
    VERBATIM)

if(JAGE_BUILD_TESTS)
    add_subdirectory("${JAGE_ROOT}/engine/python/tests" python-tests)
endif()
