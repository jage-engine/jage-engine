# Recast, Detour and DetourTileCache of recastnavigation (zlib), the navigation dependency behind jage::navigation (manual 47). The release tarball at a pinned SHA-256, compiled here as one static library with no source altered:
# 64-bit polygon references, a virtual query filter, the floating-point policy of the simulation targets, no exceptions, RTTI as the
# engine's (jage_navigation derives from rcContext, dtTileCacheAlloc, dtTileCacheCompressor and dtQueryFilter). The five qsort calls
# of RecastContour.cpp and DetourNavMeshBuilder.cpp reach a stable sort through a force-included header, so equal keys keep their order
# on every C library. rcBuildHeightfieldLayers and dtBuildTileCacheRegions serve only the tests that compare the engine's own
# (engine/navigation/src/layers.cpp) with them. DetourCrowd, DebugUtils, RecastDemo and the tests are not taken.
set(JAGE_RECAST_VERSION "1.6.0")
set(JAGE_RECAST_SHA "d48ca0121962fa0639502c0f56c4e3ae72f98e55d88727225444f500775c0074")

set(_jage_recast_dir "${JAGE_DEPS_DIR}/recastnavigation-${JAGE_RECAST_VERSION}")
jage_fetch_archive("recastnavigation ${JAGE_RECAST_VERSION}" "https://github.com/recastnavigation/recastnavigation/archive/refs/tags/v${JAGE_RECAST_VERSION}.tar.gz" "${_jage_recast_dir}.tar.gz" SHA256 ${JAGE_RECAST_SHA} "${_jage_recast_dir}" "Detour/Source/DetourNavMesh.cpp")

set(_jage_recast_sources
    Recast/Source/Recast.cpp Recast/Source/RecastAlloc.cpp Recast/Source/RecastArea.cpp Recast/Source/RecastAssert.cpp Recast/Source/RecastContour.cpp
    Recast/Source/RecastFilter.cpp Recast/Source/RecastLayers.cpp Recast/Source/RecastMesh.cpp Recast/Source/RecastMeshDetail.cpp
    Recast/Source/RecastRasterization.cpp Recast/Source/RecastRegion.cpp
    Detour/Source/DetourAlloc.cpp Detour/Source/DetourAssert.cpp Detour/Source/DetourCommon.cpp Detour/Source/DetourNavMesh.cpp
    Detour/Source/DetourNavMeshBuilder.cpp Detour/Source/DetourNavMeshQuery.cpp Detour/Source/DetourNode.cpp
    DetourTileCache/Source/DetourTileCache.cpp DetourTileCache/Source/DetourTileCacheBuilder.cpp)
list(TRANSFORM _jage_recast_sources PREPEND "${_jage_recast_dir}/")
add_library(jage_recast STATIC ${_jage_recast_sources} "${JAGE_ROOT}/engine/navigation/src/recast_qsort.cpp")
target_include_directories(jage_recast SYSTEM PUBLIC "${_jage_recast_dir}/Recast/Include" "${_jage_recast_dir}/Detour/Include" "${_jage_recast_dir}/DetourTileCache/Include")
# every translation unit that includes a Detour header must see the same layout of dtPolyRef and dtQueryFilter
target_compile_definitions(jage_recast PUBLIC DT_POLYREF64 DT_VIRTUAL_QUERYFILTER)
set(_jage_recast_qsort_header "${JAGE_ROOT}/engine/navigation/src/recast_qsort.hpp")
if(MSVC)
    set(_jage_recast_force_include "/FI${_jage_recast_qsort_header}")
else()
    set(_jage_recast_force_include -include "${_jage_recast_qsort_header}")
endif()
set_source_files_properties("${_jage_recast_dir}/Recast/Source/RecastContour.cpp" "${_jage_recast_dir}/Detour/Source/DetourNavMeshBuilder.cpp"
    TARGET_DIRECTORY jage_recast PROPERTIES COMPILE_OPTIONS "${_jage_recast_force_include}")
if(MSVC)
    target_compile_options(jage_recast PRIVATE /w)
    target_compile_definitions(jage_recast PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    if(NOT JAGE_SANITIZER STREQUAL "")
        set_target_properties(jage_recast PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
    endif()
else()
    if(JAGE_EXCEPTIONS)
        target_compile_options(jage_recast PRIVATE -w $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -frtti>)
    else()
        target_compile_options(jage_recast PRIVATE -w $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
    endif()
endif()
add_library(jage::recast ALIAS jage_recast)

jage_third_party_notice(NAME recastnavigation VERSION ${JAGE_RECAST_VERSION} LICENSE Zlib URL https://github.com/recastnavigation/recastnavigation
    USE "every build (navigation)" FILES "${_jage_recast_dir}/License.txt")
