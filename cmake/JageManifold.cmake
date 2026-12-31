# Manifold (Apache 2.0) with Clipper2 (BSL 1.0), the CSG dependency behind jage::csg (manual 34).
# Release tarballs at pinned SHA-256s, compiled here as two static libraries: sequential (no TBB), no bindings, no
# iostream API, the floating-point policy of the simulation targets. Clipper2 is the commit Manifold's release pins.
include_guard(GLOBAL)
set(JAGE_MANIFOLD_VERSION "3.5.4")
set(JAGE_MANIFOLD_SHA "ce2f8b7798409b9f07e092c0ec0524ed0806431e01aea4020b65d0e934ea9438")
set(JAGE_CLIPPER2_COMMIT "46f639177fe418f9689e8ddb74f08a870c71f5b4")
set(JAGE_CLIPPER2_SHA "73f5783e0c88299976334f48e3e356c756b96212c652ecc8bceec3bd99455bcb")

set(_jage_manifold_dir "${JAGE_DEPS_DIR}/manifold-${JAGE_MANIFOLD_VERSION}")
set(_jage_clipper2_dir "${JAGE_DEPS_DIR}/Clipper2-${JAGE_CLIPPER2_COMMIT}")
jage_fetch_archive("Manifold ${JAGE_MANIFOLD_VERSION}" "https://github.com/elalish/manifold/archive/refs/tags/v${JAGE_MANIFOLD_VERSION}.tar.gz" "${_jage_manifold_dir}.tar.gz" SHA256 ${JAGE_MANIFOLD_SHA} "${_jage_manifold_dir}" "src/manifold.cpp")
jage_fetch_archive("Clipper2 ${JAGE_CLIPPER2_COMMIT}" "https://github.com/AngusJohnson/Clipper2/archive/${JAGE_CLIPPER2_COMMIT}.tar.gz" "${_jage_clipper2_dir}.tar.gz" SHA256 ${JAGE_CLIPPER2_SHA} "${_jage_clipper2_dir}" "CPP/Clipper2Lib/src/clipper.engine.cpp")

set(_jage_clipper2_lib "${_jage_clipper2_dir}/CPP/Clipper2Lib")
add_library(jage_clipper2 STATIC "${_jage_clipper2_lib}/src/clipper.engine.cpp" "${_jage_clipper2_lib}/src/clipper.offset.cpp" "${_jage_clipper2_lib}/src/clipper.rectclip.cpp")
target_include_directories(jage_clipper2 SYSTEM PUBLIC "${_jage_clipper2_lib}/include")

set(_jage_manifold_sources boolean3 boolean_result constructors csg_tree edge_op execution_impl face_op impl manifold minkowski polygon properties quickhull sdf smoothing sort subdivision tree2d cross_section/cross_section)
list(TRANSFORM _jage_manifold_sources PREPEND "${_jage_manifold_dir}/src/")
list(TRANSFORM _jage_manifold_sources APPEND ".cpp")
add_library(jage_manifold STATIC ${_jage_manifold_sources})
target_include_directories(jage_manifold SYSTEM PUBLIC "${_jage_manifold_dir}/include")
target_compile_definitions(jage_manifold PUBLIC MANIFOLD_PAR=-1 MANIFOLD_CROSS_SECTION MANIFOLD_NO_IOSTREAM MANIFOLD_NO_FILESYSTEM)
target_link_libraries(jage_manifold PRIVATE jage_clipper2)
# manifold.cpp uses std::atomic_load on shared_ptr, which the MSVC STL deprecates (STL4029) past the /w below
target_compile_definitions(jage_manifold PRIVATE _SILENCE_CXX20_OLD_SHARED_PTR_ATOMIC_SUPPORT_DEPRECATION_WARNING)
foreach(t jage_clipper2 jage_manifold)
    if(MSVC)
        target_compile_options(${t} PRIVATE /w /bigobj /EHsc)
        target_compile_definitions(${t} PRIVATE NOMINMAX)
    else()
        target_compile_options(${t} PRIVATE -w)
    endif()
    if(MSVC AND NOT JAGE_SANITIZER STREQUAL "")
        set_target_properties(${t} PROPERTIES MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
    endif()
endforeach()
add_library(jage::manifold ALIAS jage_manifold)

jage_third_party_notice(NAME Manifold VERSION ${JAGE_MANIFOLD_VERSION} LICENSE Apache-2.0 URL https://github.com/elalish/manifold
    USE "every build (mesh cutting and joining)" FILES "${_jage_manifold_dir}/LICENSE")
jage_third_party_notice(NAME "Manifold svd.h" VERSION ${JAGE_MANIFOLD_VERSION} LICENSE MIT URL https://github.com/elalish/manifold/blob/master/src/svd.h
    USE "every build (mesh cutting and joining)" FILES "${_jage_manifold_dir}/src/svd.h" HEADER)
jage_third_party_notice(NAME "Manifold math.h (FreeBSD msun via musl)" VERSION ${JAGE_MANIFOLD_VERSION} LICENSE "SunPro notice" URL https://github.com/elalish/manifold/blob/master/include/manifold/math.h
    USE "every build (mesh cutting and joining)" FILES "${_jage_manifold_dir}/include/manifold/math.h" HEADER FROM "Adapted from FreeBSD")
jage_third_party_notice(NAME Clipper2 VERSION ${JAGE_CLIPPER2_COMMIT} LICENSE BSL-1.0 URL https://github.com/AngusJohnson/Clipper2
    USE "every build (mesh cutting and joining)" FILES "${_jage_clipper2_dir}/LICENSE")
