# The fixture of the ctest platform.os_sources (manual 01, "External platforms"): a platform with REPLACES_OS_SOURCES as a port
# declares it. Its system calls are the build machine's, so it names the engine's POSIX files by JAGE_ROOT.
set(_fixture_apple)
if(APPLE)
    set(_fixture_apple ${CMAKE_CURRENT_LIST_DIR}/fixture_apple.cpp)
endif()
jage_external_platform(
    NAME os-sources-fixture
    REPLACES_OS_SOURCES
    PLATFORM_SOURCES ${JAGE_ROOT}/engine/platform/src/posix/file_posix.cpp ${JAGE_ROOT}/engine/platform/src/posix/time_posix.cpp
                     ${JAGE_ROOT}/engine/platform/src/posix/thread_posix.cpp ${JAGE_ROOT}/engine/platform/src/posix/process_posix.cpp
                     ${_fixture_apple})
jage_platform_descriptor(NAME fixture DISPLAY_NAME Fixture FAMILY console GRAPHICS external SHADER_TARGET glsl SHADER_PROFILE low)
