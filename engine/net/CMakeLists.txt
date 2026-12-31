# jage::net - the transport: connect tokens, encrypted UDP sessions, channels, loopback, LAN, WebSocket, WebTransport.
include(JageSodium)
include(JageQuic)
add_library(jage_net STATIC src/crypto.cpp src/token.cpp src/link.cpp src/packet.cpp src/session.cpp src/endpoint.cpp src/keep_alive.cpp src/simulator.cpp src/scenario.cpp src/load.cpp src/lan.cpp src/cpace.cpp
    src/websocket.cpp src/webtransport.cpp src/quic/ngtcp2_quic.cpp src/quic/certificate.cpp src/net_commands.cpp
    src/web/endpoint.cpp src/web/web_listener.cpp)
if(EMSCRIPTEN)
    # a page's network: the browser's WebSocket and WebTransport objects (manual 25, "Browser clients")
    target_sources(jage_net PRIVATE src/web/web_link_browser.cpp)
    target_link_options(jage_net INTERFACE "--js-library=${CMAKE_CURRENT_SOURCE_DIR}/src/web/library_webnet.js")
    set_property(TARGET jage_net APPEND PROPERTY INTERFACE_LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/web/library_webnet.js")
else()
    target_sources(jage_net PRIVATE src/web/web_link_native.cpp)
endif()
add_library(jage::net ALIAS jage_net)
target_include_directories(jage_net PUBLIC include)
target_link_libraries(jage_net PUBLIC jage::core jage::platform PRIVATE jage_sodium jage_ngtcp2)
jage_apply_warnings(jage_net)
