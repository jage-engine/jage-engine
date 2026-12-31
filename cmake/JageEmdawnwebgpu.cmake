# Dawn's emdawnwebgpu (BSD-3-Clause), the webgpu.h of the WebGPU device on the web (manual 08, "WebGPU device"): the pinned release's
# package, the remote port Emscripten 7.0.5 vendors names the same release and hash; a local copy keeps the build off Emscripten's shared port cache.
include("${CMAKE_CURRENT_LIST_DIR}/JageDownload.cmake")
set(JAGE_EMDAWNWEBGPU_VERSION "v20261105.214757")
set(JAGE_EMDAWNWEBGPU_SHA512 "ad5cfd55ee87d4b878360a180295e368eca53677c97029e7ab40f6a1b655b41d40579f3290edc9d4ba4d48246367860c893dd475bb0a71dd78c491a0e69a364c")
set(_jage_emdawn_dir "${JAGE_DEPS_DIR}/emdawnwebgpu-${JAGE_EMDAWNWEBGPU_VERSION}")
jage_fetch_archive("emdawnwebgpu ${JAGE_EMDAWNWEBGPU_VERSION}" "https://github.com/google/dawn/releases/download/${JAGE_EMDAWNWEBGPU_VERSION}/emdawnwebgpu_pkg-${JAGE_EMDAWNWEBGPU_VERSION}.zip"
    "${_jage_emdawn_dir}.zip" SHA512 ${JAGE_EMDAWNWEBGPU_SHA512} "${_jage_emdawn_dir}" "emdawnwebgpu.port.py" TOP emdawnwebgpu_pkg)
set(JAGE_EMDAWNWEBGPU_PORT "${_jage_emdawn_dir}/emdawnwebgpu.port.py")
jage_third_party_notice(NAME emdawnwebgpu VERSION ${JAGE_EMDAWNWEBGPU_VERSION} LICENSE BSD-3-Clause URL https://github.com/google/dawn
    USE "web builds (webgpu.h of the WebGPU device)" FILES "${_jage_emdawn_dir}/webgpu/src/LICENSE")
