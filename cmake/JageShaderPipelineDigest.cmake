# What the shared cache's key names of the shader pipeline: its compilers, its own sources and the target table (manual 07, "The shared cache").
# cmake -DDIR=<engine/shaders> -DTARGETS=<shader_targets.inc> -DTOOLS=<versions of the compilers> -DOUT=<header> -P JageShaderPipelineDigest.cmake
file(GLOB _files "${DIR}/src/*.cpp" "${DIR}/src/*.hpp" "${DIR}/include/jage/shaders/*.hpp")
list(SORT _files)
set(_all "${TOOLS}\n")
foreach(_f IN LISTS _files TARGETS)
    file(READ "${_f}" _text)
    string(REPLACE "\r\n" "\n" _text "${_text}")  # one digest whatever line ends a checkout writes
    string(SHA256 _hash "${_text}")
    get_filename_component(_name "${_f}" NAME)
    string(APPEND _all "${_name} ${_hash}\n")
endforeach()
file(WRITE "${OUT}" "#pragma once\nnamespace jage::shaders { inline constexpr char kPipelineInputs[] = R\"(${_all})\"; }\n")
