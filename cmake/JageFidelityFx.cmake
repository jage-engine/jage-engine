# The FSR 3.1 shader headers of the AMD FidelityFX SDK (MIT; manual 07, "Dependency root"): 20 files of one commit of GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, each pinned by SHA-256.
# They stay out of the source tree, whose gates fail on the names of console makers that several of them carry: they live in JAGE_DEPS_DIR, and the build tree's
# share/jage/shader-dependencies/fidelityfx holds regular copies of them (never links into _deps) that the player layouts and the install carry beside the shader library.
include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_FIDELITYFX_COMMIT "7539ae8b6568ad29ed78a753404351daf3b5cca7")
set(_jage_fidelityfx_dir "${JAGE_DEPS_DIR}/fidelityfx-${JAGE_FIDELITYFX_COMMIT}")
set(_jage_fidelityfx_raw "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${JAGE_FIDELITYFX_COMMIT}/Kits/FidelityFX")

function(_jage_fidelityfx_fetch path sha256)
    jage_record_dep_file("${_jage_fidelityfx_dir}/${path}" SHA256 "${sha256}")
    if(EXISTS "${_jage_fidelityfx_dir}/${path}")
        return()
    endif()
    get_filename_component(_folder "${_jage_fidelityfx_dir}/${path}" DIRECTORY)
    file(MAKE_DIRECTORY "${_folder}")
    message(STATUS "Fetching FidelityFX ${path}")
    jage_download("${_jage_fidelityfx_raw}/${path}" "${_jage_fidelityfx_dir}/${path}" SHA256 ${sha256} _st)
    list(GET _st 0 _code)
    if(NOT _code EQUAL 0)
        message(FATAL_ERROR "FidelityFX ${path} download failed: ${_st}")
    endif()
endfunction()

_jage_fidelityfx_fetch(api/internal/gpu/ffx_common_types.h 30b4f299e48eddaa64d9ad56c259fc13688fa5bc5735475c84d9ae10fd94907c)
_jage_fidelityfx_fetch(api/internal/gpu/ffx_core.h db3268fc71b7663ca4b51504998602dde9e91262385efbf81acdc9a790133a4d)
_jage_fidelityfx_fetch(api/internal/gpu/ffx_core_hlsl.h c14a6bcb12f40284412b54c584bc86d424e5231fc579211008bcda547c3d5d05)
_jage_fidelityfx_fetch(api/internal/gpu/ffx_core_gpu_common.h 2df061c94b04bb4dedb6931a9e8241c1aa94eae826c506a75851a7f72ea4f4e8)
_jage_fidelityfx_fetch(api/internal/gpu/ffx_core_gpu_common_half.h 1f7368a8cd327c87c6b8031cf8c2aa32a6c46bb39d8fadf151212dcfd5d61900)
_jage_fidelityfx_fetch(api/internal/gpu/ffx_core_portability.h 217281792d09b88ad122055a6361a9303ccbce22238172fa6b30df7978d38968)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_accumulate.h d3d47fbf9c83bddbeb6f0d0f05f648b739a7edfaee287ea38fb18bf53ed478a3)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_common.h b4ee5b5dbf10df0e81d704cfff92507231fb3e3b93f06b9bfa8490f316e7bb66)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_instability.h ea921c3af883fa5ef20d214749b269d793668ea916d97a749dd86c3320ad1d46)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h 3f3362c5115688ad5a868c497c4ce45d0e0019cac51dac277e2f918dac76c242)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h 12e14745f8da1df56546873726c6f5ea10e26a944ebaff982fa10f18084280bb)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h 1346c7dd03c39430bcac4e482fb4a33b3e45af76ecfb214cd61b833b036c59ee)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_rcas.h 7942c22fdaafaaf7648c20877104160e76d3fa2ab810a7f763e906bf7e3c36ba)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h 2d6f878fd59444d767ff02214256ed93e8fd3a5b4b423bd1a90c9821b757b327)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h 4190a25578ed28f56a83b1ed3c1cbd239cf73b622ff4819b8e8fc89e3eade433)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_sample.h 4446848fedae924d28235839c5d2884c3daaa9f02d34f64912a96b670d285f03)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change.h 09097c77256ce5a0a43c286eb3d6e2a5568be7905d9b7374058135df18c2210e)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_upsample.h ccff9b22f7051b864d46d1d11a8efd0a0b8dd96d0cb2b94515e61df579deaf60)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/spd/ffx_spd.h 4d3b02d58b215f7d0d3fcdc4cabfa8f2cd03a8efdde12f770c2142b1ccc81033)
_jage_fidelityfx_fetch(upscalers/fsr3/include/gpu/fsr1/ffx_fsr1.h 328ee880b26f400f7d8e59ffcdf55b83ae71d6de759e72f106a3c8cfc0d4cc8e)

set(JAGE_FIDELITYFX_FILES
    api/internal/gpu/ffx_common_types.h api/internal/gpu/ffx_core.h api/internal/gpu/ffx_core_hlsl.h api/internal/gpu/ffx_core_gpu_common.h
    api/internal/gpu/ffx_core_gpu_common_half.h api/internal/gpu/ffx_core_portability.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_accumulate.h upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_common.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_instability.h upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_rcas.h upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_resources.h upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_sample.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change.h
    upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_upsample.h upscalers/fsr3/include/gpu/spd/ffx_spd.h upscalers/fsr3/include/gpu/fsr1/ffx_fsr1.h
    CACHE INTERNAL "")

# the build tree's share/jage/shader-dependencies is a real directory of regular copies, the relative layout of the SDK kept: rcas.h includes ../../../../../api/internal/gpu/ffx_core.h
set(JAGE_SHADER_DEPENDENCIES_DIR "${JAGE_BINARY_ROOT}/share/jage/shader-dependencies" CACHE INTERNAL "")
set(_jage_fidelityfx_staged "${JAGE_SHADER_DEPENDENCIES_DIR}/fidelityfx")
if(IS_SYMLINK "${JAGE_SHADER_DEPENDENCIES_DIR}")
    file(REMOVE "${JAGE_SHADER_DEPENDENCIES_DIR}")
endif()
file(MAKE_DIRECTORY "${_jage_fidelityfx_staged}")
file(GLOB_RECURSE _jage_fidelityfx_staged_files RELATIVE "${_jage_fidelityfx_staged}" "${_jage_fidelityfx_staged}/*")
foreach(_file IN LISTS _jage_fidelityfx_staged_files)
    if(NOT _file IN_LIST JAGE_FIDELITYFX_FILES)
        file(REMOVE "${_jage_fidelityfx_staged}/${_file}")
    endif()
endforeach()
foreach(_file IN LISTS JAGE_FIDELITYFX_FILES)
    get_filename_component(_folder "${_jage_fidelityfx_staged}/${_file}" DIRECTORY)
    file(MAKE_DIRECTORY "${_folder}")
    if(IS_SYMLINK "${_jage_fidelityfx_staged}/${_file}")
        file(REMOVE "${_jage_fidelityfx_staged}/${_file}")
    endif()
    file(COPY_FILE "${_jage_fidelityfx_dir}/${_file}" "${_jage_fidelityfx_staged}/${_file}" ONLY_IF_DIFFERENT)
endforeach()

jage_third_party_notice(NAME "AMD FidelityFX FSR 3.1" VERSION "SDK 2.4.0 (FSR 3.1.6, commit 7539ae8)" LICENSE MIT URL https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
    USE "the FSR upscaler's shaders in every game that upscales with FSR" FILES "${_jage_fidelityfx_dir}/api/internal/gpu/ffx_core.h" HEADER)
