# The external-platform fixture of the rhi.external_platform test: the smallest directory a
# console port provides, built on the desktop. It adds a platform adapter and a forwarding RHI backend
# through jage_external_platform and keeps the desktop OS sources (no REPLACES_OS_SOURCES); its exporter packs `jage build --platform fixture`.
# Its processors have the desktop's floor. It lacks C signals, a load average and named pipes, and hands Jolt its platform hook where the C library has posix_memalign, which
# Jolt allocates with under the hook (every host but Windows).
set(_fixture_jolt)
if(NOT WIN32)
    set(_fixture_jolt JOLT_PLATFORM_HEADER ${CMAKE_CURRENT_LIST_DIR}/jolt_platform.h)
endif()
jage_external_platform(
    NAME fixture
    PLATFORM_SOURCES ${CMAKE_CURRENT_LIST_DIR}/fixture_adapter.cpp
    PLATFORM_REGISTER jage_fixture_register_adapter
    RHI_SOURCES ${CMAKE_CURRENT_LIST_DIR}/fixture_backend.cpp
    RHI_REGISTER jage_fixture_register_backend
    EXPORTER_SOURCES ${CMAKE_CURRENT_LIST_DIR}/fixture_exporter.cpp
    INCLUDE_DIRECTORIES ${CMAKE_CURRENT_LIST_DIR}/..
    COMPILE_DEFINITIONS JAGE_EXTERNAL_FIXTURE=1
    CPU_FLOOR
    LACKS SIGNALS LOAD_AVERAGE FIFOS
    ${_fixture_jolt})
jage_platform_descriptor(NAME fixture DISPLAY_NAME Fixture FAMILY console GRAPHICS external SHADER_TARGET glsl
                         SHADER_PROFILE low WINDOWED STORE_PATCHES_CONTENT NAMED_VOLUMES)
