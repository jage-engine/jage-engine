# jage::core - the foundation every subsystem links: version, build profile, diagnostics channel.
add_library(jage_core STATIC
    src/base64.cpp
    src/bench.cpp
    src/chunk_store.cpp
    src/file_access.cpp
    src/frame_budget.cpp
    src/frame_thread.cpp
    src/doctor.cpp
    src/engine_pin.cpp
    src/file_format.cpp
    src/bench_commands.cpp
    src/bench_compare.cpp
    src/bench_record.cpp
    src/command.cpp
    src/contract.cpp
    src/core_commands.cpp
    src/detmath.cpp
    src/detmath_pow.cpp
    src/diagnostics.cpp
    src/docs.cpp
    src/code_files.cpp
    src/engine_part.cpp
    src/progress.cpp
    src/work.cpp
    src/geo.cpp
    src/geodesic.cpp
    src/hash.cpp
    src/json.cpp
    src/markdown.cpp
    src/mcp_caller.cpp
    src/memory.cpp
    src/long_frames.cpp
    src/profiler.cpp
    src/project_keys.cpp
    src/recent_lines.cpp
    src/registry.cpp
    src/rng.cpp
    src/sha1.cpp
    src/sha256.cpp
    src/start_refusal.cpp
    src/stats.cpp
    src/step_depth.cpp
    src/probes.cpp
    src/timing.cpp
    src/version.cpp
    src/zone_table.cpp)
add_library(jage::core ALIAS jage_core)
jage_third_party_notice(NAME "Arm optimized-routines" VERSION v26.07 LICENSE MIT URL https://github.com/ARM-software/optimized-routines
    USE "every build: the power function (detmath_pow.cpp, adapted from pow.c, pow_log_data.c and exp_data.c)"
    FILES "${JAGE_ROOT}/docs/licensing/third-party/optimized-routines-LICENSE.txt")
jage_third_party_notice(NAME fdlibm VERSION 5.3 LICENSE "SunPro notice" URL https://netlib.org/fdlibm/
    USE "every build: sine, cosine and arctangent (detmath.cpp, after k_sin.c, k_cos.c, s_atan.c and e_atan2.c, with e_rem_pio2.c's parts of pi/2)"
    FILES "${JAGE_ROOT}/docs/licensing/third-party/fdlibm-5.3-notice.txt")
jage_third_party_notice(NAME GeographicLib VERSION "v2.2 (C library)" LICENSE MIT URL https://github.com/geographiclib/geographiclib-c
    USE "every build: the geodesics (geodesic.cpp, with the structure of geodesic.c)"
    FILES "${JAGE_ROOT}/docs/licensing/third-party/GeographicLib-LICENSE.txt")
# the shape files and history of the tool contract, compiled in (cmake/JageContract.cmake)
jage_write_contract_files(jage_core)
if(WIN32 AND NOT "LOAD_AVERAGE" IN_LIST JAGE_EXTERNAL_PLATFORM_LACKS)
    # the load figure of the timing bounds: GetSystemTimes and the processor queue length (pdh)
    target_sources(jage_core PRIVATE src/load_windows.cpp)
    target_link_libraries(jage_core PRIVATE pdh)
elseif(ANDROID)
    target_link_libraries(jage_core PRIVATE ${CMAKE_DL_LIBS})
endif()
target_include_directories(jage_core PUBLIC include "${JAGE_BINARY_ROOT}/generated/platform")
# sanitizer flags for everything that links the engine, modules included
target_link_libraries(jage_core PUBLIC jage::sanitizer)
target_compile_features(jage_core PUBLIC cxx_std_23)
# the engine version and commit, the configuration and the sanitizer, visible to version.cpp only (cmake/JageVersion.cmake)
set_source_files_properties(src/version.cpp PROPERTIES COMPILE_DEFINITIONS "JAGE_BUILD_COMMIT=\"${JAGE_BUILD_COMMIT}\";JAGE_ENGINE_REVISION=${JAGE_ENGINE_REVISION};JAGE_BUILD_TYPE=\"$<CONFIG>\";JAGE_BUILD_SANITIZER=\"${JAGE_SANITIZER}\";JAGE_VERSION_MAJOR=${JAGE_VERSION_MAJOR};JAGE_VERSION_MINOR=${JAGE_VERSION_MINOR};JAGE_VERSION_PATCH=${JAGE_VERSION_PATCH};JAGE_VERSION_PRERELEASE=\"${JAGE_VERSION_PRERELEASE}\";JAGE_VERSION_NAME=\"${JAGE_VERSION_NAME}\"")
# the same version as the resource a Windows program names its engine with (manual 28, "The engine mark")
if(WIN32 AND NOT JAGE_EXTERNAL_PLATFORM_NAME)
    set(_description "JAGE Engine")
    configure_file(src/version.rc.in "${JAGE_BINARY_ROOT}/generated/jage_version.rc" @ONLY NEWLINE_STYLE UNIX)
    # the room build::name_program writes the game's name into
    string(REPEAT " " 116 _room)
    string(APPEND _description "${_room}")
    configure_file(src/version.rc.in "${JAGE_BINARY_ROOT}/generated/jage_player_version.rc" @ONLY NEWLINE_STYLE UNIX)
endif()
# jage_version_resource(<target> [player])
function(jage_version_resource target)
    if(WIN32 AND NOT JAGE_EXTERNAL_PLATFORM_NAME)
        if("player" IN_LIST ARGN)
            set(_kind "player_")
        endif()
        target_sources(${target} PRIVATE "${JAGE_BINARY_ROOT}/generated/jage_${_kind}version.rc")
    endif()
endfunction()
# the floating-point configuration id of relaxed derivation keys (cmake/JageFloatingPoint.cmake, manual 10)
jage_write_fp_config(jage_core relaxed)
jage_apply_warnings(jage_core)
