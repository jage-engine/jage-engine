include_guard(GLOBAL)
include(JageDownload)
set(_dav_version 1.5.5)
set(_dav "${JAGE_DEPS_DIR}/dav1d-${_dav_version}")
jage_fetch_archive("dav1d ${_dav_version}" "https://download.videolan.org/pub/videolan/dav1d/${_dav_version}/dav1d-${_dav_version}.tar.xz"
    "${_dav}.tar.xz" SHA256 ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e "${_dav}" "include/dav1d/dav1d.h")
set(_gen "${JAGE_BINARY_ROOT}/_deps/dav1d-config")
file(MAKE_DIRECTORY "${_gen}")
file(CONFIGURE OUTPUT "${_gen}/vcs_version.h" CONTENT "#define DAV1D_VERSION \"@_dav_version@\"\n" @ONLY)
# Linux x86-64, portable C kernels, 8 bit 4:2:0.
set(_config "")
foreach(_feature ARCH_X86 ARCH_X86_64 CONFIG_8BPC HAVE_ALIGNED_ALLOC HAVE_C11_GENERIC HAVE_CLOCK_GETTIME
                 HAVE_DLSYM HAVE_MEMALIGN HAVE_POSIX_MEMALIGN HAVE_PTHREAD_GETAFFINITY_NP HAVE_PTHREAD_SETAFFINITY_NP
                 HAVE_PTHREAD_SETNAME_NP HAVE_SIGACTION HAVE_SYS_TYPES_H HAVE_UNISTD_H TRIM_DSP_FUNCTIONS)
    string(APPEND _config "#define ${_feature} 1\n")
endforeach()
foreach(_feature ARCH_AARCH64 ARCH_ARM ARCH_LOONGARCH ARCH_LOONGARCH32 ARCH_LOONGARCH64 ARCH_PPC64LE ARCH_RISCV
                 ARCH_RV32 ARCH_RV64 ARCH_X86_32 CONFIG_16BPC CONFIG_ASM_DEBUG CONFIG_LOG ENDIANNESS_BIG HAVE_ASM
                 HAVE_DOTPROD HAVE_ELF_AUX_INFO HAVE_GETAUXVAL HAVE_I8MM HAVE_IO_H HAVE_PTHREAD_NP_H HAVE_PTHREAD_SET_NAME_NP
                 HAVE_SVE HAVE_SVE2)
    string(APPEND _config "#define ${_feature} 0\n")
endforeach()
file(CONFIGURE OUTPUT "${_gen}/config.h" CONTENT "${_config}")
file(GLOB _sources "${_dav}/src/*.c")
add_library(jage_dav1d STATIC ${_sources})
foreach(_file IN LISTS _sources)
    if(_file MATCHES "_tmpl[.]c$")
        set_source_files_properties("${_file}" PROPERTIES COMPILE_DEFINITIONS BITDEPTH=8)
    endif()
endforeach()
target_compile_options(jage_dav1d PRIVATE -w)
target_compile_definitions(jage_dav1d PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_include_directories(jage_dav1d SYSTEM PUBLIC "${_dav}/include" PRIVATE "${_gen}" "${_dav}" "${_dav}/include/dav1d" "${_dav}/src")
jage_third_party_notice(NAME dav1d VERSION ${_dav_version} LICENSE BSD-2-Clause URL https://code.videolan.org/videolan/dav1d
    USE "Linux video playback" FILES "${_dav}/COPYING")
