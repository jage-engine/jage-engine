# Builds lld and llvm-objcopy from LLVM's pinned source into OUT, once: OUT exists complete or not at all (cmake -P, the target jage_lld).
cmake_minimum_required(VERSION 4.0)
if(EXISTS "${OUT}/llvm-objcopy")
    return()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
string(MD5 _tag "${TREE}")
string(SUBSTRING "${_tag}" 0 12 _tag)
set(_work "${OUT}.${_tag}.build")
file(REMOVE_RECURSE "${_work}")
set(_top "llvm-project-${VERSION}.src")
set(_source "${_work}/${_top}")
# only the folders the two programs are built from
jage_fetch_archive("LLVM ${VERSION} (source)" "https://github.com/llvm/llvm-project/releases/download/llvmorg-${VERSION}/${_top}.tar.xz" "${DEPS}/${_top}.tar.xz"
    SHA256 3c29e3e3f31b01df916fabbbf3590bb1901e6e88f96daa1891f9722a33916433 "${_source}" "lld/CMakeLists.txt"
    PATTERNS "${_top}/cmake/*" "${_top}/llvm/*" "${_top}/lld/*" "${_top}/libunwind/*" "${_top}/libc/*" "${_top}/third-party/*")
# no contraction (manual 02, "Floating point"), no path of this machine in the programs, and no local symbols
set(_flags "-ffp-contract=off -ffile-prefix-map=${_work}=/llvm")
# no code generator: a linker without link-time optimisation needs none; no zlib, so every host's linker is the same one
execute_process(COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${_source}/llvm" -B "${_work}/build" -DCMAKE_BUILD_TYPE=MinSizeRel
    "-DCMAKE_C_FLAGS=${_flags}" "-DCMAKE_CXX_FLAGS=${_flags}" "-DCMAKE_EXE_LINKER_FLAGS=-Wl,-x -Wl,-S" "-DCMAKE_C_COMPILER=${C_COMPILER}" "-DCMAKE_CXX_COMPILER=${CXX_COMPILER}"
    "-DCMAKE_C_COMPILER_LAUNCHER=${LAUNCHER}" "-DCMAKE_CXX_COMPILER_LAUNCHER=${LAUNCHER}" "-DCMAKE_OSX_DEPLOYMENT_TARGET=${OSX_TARGET}"
    -DLLVM_ENABLE_PROJECTS=lld -DLLVM_TARGETS_TO_BUILD= -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_APPEND_VC_REV=OFF -DLLVM_ENABLE_BINDINGS=OFF
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_ENABLE_CURL=OFF -DLLVM_ENABLE_HTTPLIB=OFF
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_DOCS=OFF -DLLD_INCLUDE_TESTS=OFF
    COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
jage_build_jobs(_jobs)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_work}/build" --parallel ${_jobs} --target lld llvm-objcopy COMMAND_ERROR_IS_FATAL ANY)
file(MAKE_DIRECTORY "${_work}/out")
foreach(_program IN ITEMS lld llvm-objcopy)
    file(REAL_PATH "${_work}/build/bin/${_program}" _built)
    file(COPY_FILE "${_built}" "${_work}/out/${_program}")
endforeach()
jage_place_folder("LLVM ${VERSION}" "${_work}/out" "${OUT}" "llvm-objcopy" "${_work}")
