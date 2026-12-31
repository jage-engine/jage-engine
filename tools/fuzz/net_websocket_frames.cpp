// The WebSocket frame reader of both roles: the first byte picks the role and a split point, the rest arrives in two reads.
#include <string>

#include "fuzz.hpp"
#include "jage/net/websocket.hpp"

namespace {

struct Sink final : jage::net::WebSocketFrameSink {
    std::size_t bytes = 0;
    void message(std::span<const std::uint8_t> datagram) override { bytes += datagram.size(); }
    void ping(std::span<const std::uint8_t> payload) override { bytes += payload.size(); }
    void close(std::uint16_t code, bool, std::string_view why) override { bytes += std::size_t{code} + why.size(); }
};

int run(std::span<const std::uint8_t> input) {
    if (input.empty()) return 0;
    const bool server = (input[0] & 1) == 0;
    std::vector<std::uint8_t> buffer(input.begin() + 1, input.end());
    const std::size_t split = buffer.empty() ? 0 : static_cast<std::size_t>(input[0] >> 1) % (buffer.size() + 1);
    jage::net::WebSocketFrameReader reader(server);
    Sink sink;
    std::vector<std::uint8_t> pending(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(split));
    std::size_t used = reader.consume(pending, sink);
    pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(used));
    pending.insert(pending.end(), buffer.begin() + static_cast<std::ptrdiff_t>(split), buffer.end());
    used = reader.consume(pending, sink);
    return used > pending.size() ? 1 : 0;
}

// A client's masked frame (key 1 2 3 4) behind the role byte 0, or a server's plain frame behind the role byte 1.
jage::fuzz::Bytes frame(std::uint8_t first, std::string_view payload, bool masked) {
    jage::fuzz::Bytes f = {first, static_cast<std::uint8_t>((masked ? std::size_t{0x80} : std::size_t{0}) | payload.size())};
    if (masked) f.insert(f.end(), {1, 2, 3, 4});
    for (std::size_t i = 0; i < payload.size(); ++i) f.push_back(static_cast<std::uint8_t>(static_cast<std::uint8_t>(payload[i]) ^ (masked ? 1 + (i & 3) : std::size_t{0})));
    return f;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    for (const bool masked : {true, false}) {
        jage::fuzz::Bytes s = {static_cast<std::uint8_t>(masked ? 0x10 : 0x11)};
        for (const jage::fuzz::Bytes& f : {frame(0x02, "frag", masked), frame(0x80, "ment", masked), frame(0x89, "ping", masked), frame(0x82, "datagram", masked), frame(0x88, "\x03\xe8" "bye", masked)})
            s.insert(s.end(), f.begin(), f.end());
        out.push_back(s);
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(net_websocket_frames, run, seeds);
