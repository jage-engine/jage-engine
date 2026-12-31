# The fixture platform's own targets, added after the engine: the check program run_fixture.cmake runs, and the QUIC source
# compiled against an ngtcp2 header that brings no socket or byte order header of the C library (NGTCP2_USE_GENERIC_SOCKADDR).
add_executable(jage_external_fixture_check check.cpp)
target_include_directories(jage_external_fixture_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/.. ${JAGE_ROOT}/engine/rhi/src)
target_link_libraries(jage_external_fixture_check PRIVATE jage::rhi jage::shaders jage::platform jage::persist)
if(JAGE_EXTERNAL_PLATFORM_JOLT_PLATFORM_HEADER)
    target_link_libraries(jage_external_fixture_check PRIVATE jage::jolt)
    target_compile_definitions(jage_external_fixture_check PRIVATE JAGE_EXTERNAL_FIXTURE_JOLT=1)
endif()
jage_apply_warnings(jage_external_fixture_check)
add_library(jage_external_fixture_quic OBJECT ${JAGE_ROOT}/engine/net/src/quic/ngtcp2_quic.cpp)
target_link_libraries(jage_external_fixture_quic PRIVATE jage::net jage_ngtcp2)
target_compile_definitions(jage_external_fixture_quic PRIVATE NGTCP2_USE_GENERIC_SOCKADDR=1 NGTCP2_AF_INET=2 NGTCP2_AF_INET6=10)
jage_apply_warnings(jage_external_fixture_quic)
