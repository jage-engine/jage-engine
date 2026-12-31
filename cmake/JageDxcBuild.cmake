# Builds DXC's library from its pinned source archives into OUT, once: OUT exists complete or not at all (cmake -P, the target jage_dxc).
cmake_minimum_required(VERSION 4.0)
if(EXISTS "${OUT}/${LIBRARY}")
    return()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
string(MD5 _tag "${TREE}")
string(SUBSTRING "${_tag}" 0 12 _tag)
set(_work "${OUT}.${_tag}.build")
file(REMOVE_RECURSE "${_work}")
jage_fetch_archive("DXC ${VERSION} (source)" "https://github.com/microsoft/DirectXShaderCompiler/archive/refs/tags/v${VERSION}.tar.gz" "${DEPS}/dxc-${VERSION}-source.tar.gz"
    SHA256 52fa48dad10bed4e995ff78d1336a6497501b5e8c219bf91e968207d65dbee99 "${_work}/DirectXShaderCompiler-${VERSION}" "LICENSE.TXT")
# the DirectX-Headers commit the tag's submodule names
set(_headers 980971e835876dc0cde415e8f9bc646e64667bf7)
jage_fetch_archive("DirectX-Headers ${_headers}" "https://github.com/microsoft/DirectX-Headers/archive/${_headers}.tar.gz" "${DEPS}/DirectX-Headers-${_headers}.tar.gz"
    SHA256 b5a4b6d8806ff7f29f19879f83d015dbe8740676d4ca0b48647a789cc7773c4e "${_work}/DirectX-Headers-${_headers}" "include/directx/d3d12.h")
set(_source "${_work}/DirectXShaderCompiler-${VERSION}")
# no SPIR-V half, which the tag forces on outside Windows: Slang writes SPIR-V itself
file(READ "${_source}/CMakeLists.txt" _text)
string(REPLACE "if(NOT WIN32)\n  set(ENABLE_SPIRV_CODEGEN ON)\nendif()\n" "" _lean "${_text}")
if(_lean STREQUAL _text)
    message(FATAL_ERROR "DXC ${VERSION}: its CMakeLists.txt no longer forces ENABLE_SPIRV_CODEGEN the way cmake/JageDxcBuild.cmake removes")
endif()
file(WRITE "${_source}/CMakeLists.txt" "${_lean}")
# the version text the tag's official build computes from its history, which the DXIL names: the same bytes as Microsoft's Windows release writes
set(_release "1.10.2611.19")
set(_inc "${_source}/utils/version/version.inc")
file(READ "${_inc}" _text)
string(REPLACE "#define RC_FILE_VERSION \"${VERSION}.0\"" "#define RC_FILE_VERSION \"${_release}\"" _text "${_text}")
string(REPLACE "#define RC_PRODUCT_VERSION \"${VERSION}.0\"" "#define RC_PRODUCT_VERSION \"${_release} (b6a4228f9)\"" _text "${_text}")
if(NOT _text MATCHES "FILE_VERSION \"${_release}\"" OR NOT _text MATCHES "PRODUCT_VERSION \"${_release} \\(")
    message(FATAL_ERROR "DXC ${VERSION}: utils/version/version.inc is not the file cmake/JageDxcBuild.cmake writes the release's version text into")
endif()
file(WRITE "${_inc}" "${_text}")
# equal sizes leave the pass's queue in one order whatever the C++ library, so a shader's DXIL is the same from every host (manual 07, "DXC")
set(_pass "${_source}/lib/Transforms/Scalar/ScalarReplAggregatesHLSL.cpp")
file(READ "${_pass}" _text)
string(REPLACE "  std::priority_queue<Value *, std::vector<Value *>,\n                      std::function<bool(Value *, Value *)>>\n      WorkList(size_cmp);" "  JageSizeQueue<Value *, decltype(size_cmp)> WorkList(size_cmp);" _one "${_text}")
if(_one STREQUAL _text)
    message(FATAL_ERROR "DXC ${VERSION}: ScalarReplAggregatesHLSL.cpp no longer holds the queue cmake/JageDxcBuild.cmake replaces")
endif()
file(WRITE "${_pass}" "#include \"size_queue.hpp\"\n${_one}")
file(COPY "${CMAKE_CURRENT_LIST_DIR}/dxc/size_queue.hpp" DESTINATION "${_source}/lib/Transforms/Scalar")
# no contraction (manual 02, "Floating point"): DXC folds constants in double; no path of this machine in the library, and no local symbols
set(_flags "-ffp-contract=off -ffile-prefix-map=${_work}=/dxc")
if(LIBRARY MATCHES "\\.dylib$")
    set(_link "-Wl,-x")
else()
    set(_link "-Wl,-s")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${_source}" -B "${_work}/build" -C "${_source}/cmake/caches/PredefinedParams.cmake"
    -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_FLAGS=${_flags}" "-DCMAKE_CXX_FLAGS=${_flags}" "-DCMAKE_SHARED_LINKER_FLAGS=${_link}" "-DCMAKE_C_COMPILER=${C_COMPILER}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}" "-DCMAKE_C_COMPILER_LAUNCHER=${LAUNCHER}" "-DCMAKE_CXX_COMPILER_LAUNCHER=${LAUNCHER}"
    "-DCMAKE_OSX_DEPLOYMENT_TARGET=${OSX_TARGET}" "-DDIRECTX_HEADER_INCLUDE_DIR=${_work}/DirectX-Headers-${_headers}/include"
    -DENABLE_SPIRV_CODEGEN=OFF -DLLVM_ENABLE_ASSERTIONS=OFF -DHLSL_ENABLE_FIXED_VER=ON -DHLSL_SUPPORT_QUERY_GIT_COMMIT_INFO=OFF
    -DHLSL_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_TESTS=OFF -DSPIRV_BUILD_TESTS=OFF
    COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
jage_build_jobs(_jobs)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_work}/build" --parallel ${_jobs} --target dxcompiler COMMAND_ERROR_IS_FATAL ANY)
file(REAL_PATH "${_work}/build/lib/${LIBRARY}" _built)
file(MAKE_DIRECTORY "${_work}/out")
file(COPY_FILE "${_built}" "${_work}/out/${LIBRARY}")
file(COPY "${_source}/LICENSE.TXT" "${_source}/ThirdPartyNotices.txt" DESTINATION "${_work}/out")
jage_place_folder("DXC ${VERSION}" "${_work}/out" "${OUT}" "${LIBRARY}" "${_work}")
