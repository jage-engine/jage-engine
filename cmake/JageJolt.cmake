# Jolt Physics (MIT), the physics dependency behind jage::physics (manual 35).
# The release tarball at a pinned SHA-256, compiled here as one static library from the source list of Jolt's own
# Jolt/Jolt.cmake: double precision (JPH_DOUBLE_PRECISION), cross-platform deterministic (no FMA, Jolt's own trigonometry), the floating-point
# policy of the simulation targets, no GPU compute, no object stream, no debug renderer, no profiler, asserts in Debug builds only, no
# exceptions, RTTI as the engine's (on unless JAGE_EXCEPTIONS is OFF: a class jage_physics derives from Jolt's and a vtable it emits
# then have the type info a sanitized caller's vptr check reads), the SIMD level the compiler targets (x86-64-v3 on x86-64 desktops, whose
# AVX2, F16C, LZCNT and TZCNT paths Jolt takes with FMA still off under its determinism switch; NEON on arm64; manual 01, "CPU floor").
# Not stock Jolt: five files of engine/physics/jolt take the place of the archive's. Geometry/RayTriangle.h and Geometry/RayCapsule.h are JAGE's
# own code behind Jolt's signatures; AABBTree/NodeCodec/NodeCodecQuadTreeHalfFloat.h, Geometry/GJKClosestPoint.h and
# Physics/Collision/CastSphereVsTriangles.cpp are Jolt's MIT files, changed where a comment says JAGE:. JAGE_DEPS_DIR stays
# untouched; each file stops the compile on another Jolt version, and a version change derives the five again (manual 35).
set(JAGE_JOLT_VERSION "5.6.0")
set(JAGE_JOLT_SHA "6e069ee0172478cc78182047aac87e5310ba14a67a53348ae14cc37801fd3f8e")

set(_jage_jolt_dir "${JAGE_DEPS_DIR}/JoltPhysics-${JAGE_JOLT_VERSION}")
jage_fetch_archive("Jolt Physics ${JAGE_JOLT_VERSION}" "https://github.com/jrouwe/JoltPhysics/archive/refs/tags/v${JAGE_JOLT_VERSION}.tar.gz" "${_jage_jolt_dir}.tar.gz" SHA256 ${JAGE_JOLT_SHA} "${_jage_jolt_dir}" "Jolt/Jolt.cmake")

# The sources of the first list in Jolt.cmake: the library without the GPU compute backends and the object stream.
file(READ "${_jage_jolt_dir}/Jolt/Jolt.cmake" _jage_jolt_cmake)
string(FIND "${_jage_jolt_cmake}" "set(JOLT_PHYSICS_SRC_FILES" _jage_jolt_begin)
string(SUBSTRING "${_jage_jolt_cmake}" ${_jage_jolt_begin} -1 _jage_jolt_list)
string(FIND "${_jage_jolt_list}" "\n)" _jage_jolt_end)
string(SUBSTRING "${_jage_jolt_list}" 0 ${_jage_jolt_end} _jage_jolt_list)
string(REGEX MATCHALL "\\\${JOLT_PHYSICS_ROOT}/[A-Za-z0-9_/]+\\.cpp" _jage_jolt_sources "${_jage_jolt_list}")
list(TRANSFORM _jage_jolt_sources REPLACE "\\\${JOLT_PHYSICS_ROOT}" "${_jage_jolt_dir}/Jolt")
list(LENGTH _jage_jolt_sources _jage_jolt_count)
if(_jage_jolt_count LESS 100)
    message(FATAL_ERROR "Jolt.cmake's source list was not found (${_jage_jolt_count} sources)")
endif()

# The files that replace Jolt's: headers found before the archive's, sources compiled instead of them (manual 35, "Edges, rims and boxes" and "Casts
# onto large faces"); the list is the folder
set(_jage_jolt_overrides Jolt/AABBTree/NodeCodec/NodeCodecQuadTreeHalfFloat.h Jolt/Geometry/GJKClosestPoint.h Jolt/Geometry/RayCapsule.h Jolt/Geometry/RayTriangle.h
    Jolt/Physics/Collision/CastSphereVsTriangles.cpp)
file(GLOB_RECURSE _jage_jolt_override_files RELATIVE "${JAGE_ROOT}/engine/physics/jolt" CONFIGURE_DEPENDS "${JAGE_ROOT}/engine/physics/jolt/*.h" "${JAGE_ROOT}/engine/physics/jolt/*.cpp")
list(SORT _jage_jolt_override_files)
if(NOT _jage_jolt_override_files STREQUAL "${_jage_jolt_overrides}")
    message(FATAL_ERROR "engine/physics/jolt holds ${_jage_jolt_override_files}, cmake/JageJolt.cmake lists ${_jage_jolt_overrides}: name every replaced Jolt file in the list")
endif()
foreach(_jage_jolt_file IN LISTS _jage_jolt_overrides)
    if(_jage_jolt_file MATCHES "\\.cpp$")
        list(FIND _jage_jolt_sources "${_jage_jolt_dir}/${_jage_jolt_file}" _jage_jolt_at)
        if(_jage_jolt_at EQUAL -1)
            message(FATAL_ERROR "Jolt.cmake's source list has no ${_jage_jolt_file}, which engine/physics/jolt replaces")
        endif()
        list(REMOVE_AT _jage_jolt_sources ${_jage_jolt_at})
        list(APPEND _jage_jolt_sources "${JAGE_ROOT}/engine/physics/jolt/${_jage_jolt_file}")
    endif()
endforeach()
add_library(jage_jolt STATIC ${_jage_jolt_sources})
target_include_directories(jage_jolt SYSTEM PUBLIC "${_jage_jolt_dir}")
target_include_directories(jage_jolt SYSTEM BEFORE PUBLIC "${JAGE_ROOT}/engine/physics/jolt")
# A header added or removed changes every Jolt compile line, so no build tree or compiler cache keeps an object of the other set
string(SHA256 _jage_jolt_override_key "${_jage_jolt_overrides}")
string(SUBSTRING "${_jage_jolt_override_key}" 0 16 _jage_jolt_override_key)
target_compile_definitions(jage_jolt PRIVATE JAGE_JOLT_OVERRIDES=0x${_jage_jolt_override_key})
# every translation unit that includes a Jolt header must see the same defines (Jolt checks them at RegisterTypes)
target_compile_definitions(jage_jolt PUBLIC JPH_DOUBLE_PRECISION JPH_CROSS_PLATFORM_DETERMINISTIC JPH_OBJECT_LAYER_BITS=32)
# an external platform's Jolt hook (manual 01, "External platforms"): Jolt includes Jolt/Core/PlatformBlue.h under JPH_PLATFORM_BLUE
if(JAGE_EXTERNAL_PLATFORM_JOLT_PLATFORM_HEADER)
    set(_jage_jolt_hook_dir "${JAGE_BINARY_ROOT}/generated/jolt-platform")
    configure_file("${JAGE_EXTERNAL_PLATFORM_JOLT_PLATFORM_HEADER}" "${_jage_jolt_hook_dir}/Jolt/Core/PlatformBlue.h" COPYONLY)
    target_include_directories(jage_jolt SYSTEM PUBLIC "${_jage_jolt_hook_dir}")
    target_compile_definitions(jage_jolt PUBLIC JPH_PLATFORM_BLUE)
endif()
# Jolt's asserts make its Mutex read the owner thread id before taking the lock, a race the thread sanitizer reports (manual 01)
if(JAGE_SANITIZER STREQUAL "thread")
    target_compile_definitions(jage_jolt PUBLIC JPH_NO_DEBUG)
endif()
find_package(Threads REQUIRED)
target_link_libraries(jage_jolt PUBLIC Threads::Threads)
if(MSVC)
    target_compile_options(jage_jolt PRIVATE /w /bigobj)
    target_compile_definitions(jage_jolt PRIVATE NOMINMAX)
    if(NOT JAGE_SANITIZER STREQUAL "")
        set_target_properties(jage_jolt PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
    endif()
else()
    if(JAGE_EXCEPTIONS)
        target_compile_options(jage_jolt PRIVATE -w $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -frtti>)
    else()
        target_compile_options(jage_jolt PRIVATE -w $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
    endif()
endif()
add_library(jage::jolt ALIAS jage_jolt)

jage_third_party_notice(NAME "Jolt Physics" VERSION ${JAGE_JOLT_VERSION} LICENSE MIT URL https://github.com/jrouwe/JoltPhysics
    USE "every build (physics)" FILES "${_jage_jolt_dir}/LICENSE")
