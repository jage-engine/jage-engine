// The WebSocket server's handshake parser: websocket_upgrade_status on any header block, with an Origin allow-list.
#include <string>

#include "fuzz.hpp"
#include "jage/net/websocket.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    static const jage::net::WebSocketServerOptions options = [] {
        jage::net::WebSocketServerOptions o;
        o.allowed_origins = {"https://play.example", "http://localhost:8080"};
        return o;
    }();
    std::string accept;
    bool subprotocol = false;
    (void)jage::net::websocket_upgrade_status(jage::fuzz::text_of(input), options, accept, subprotocol);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("GET /jage HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                 "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: jage-net-1\r\nOrigin: https://play.example\r\n\r\n"),
            jage::fuzz::bytes_of("GET /jage?room=1 HTTP/1.1\r\nHost: game.example\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\nSec-WebSocket-Key: AQIDBAUGBwgJCgsMDQ4PEA==\r\n"
                                 "Sec-WebSocket-Version: 13\r\nOrigin: http://localhost:8080\r\nContent-Length: 0\r\n\r\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(net_websocket_upgrade, run, seeds);
