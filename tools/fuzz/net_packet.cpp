// The datagram header and its authenticated decryption: parse_header on any bytes, then open_packet under a fixed key for every packet type.
#include <array>

#include "fuzz.hpp"
#include "packet.hpp"

namespace {

const jage::net::Key& key() {
    static const jage::net::Key k = [] {
        jage::net::Key out{};
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::uint8_t>(i * 7 + 1);
        return out;
    }();
    return k;
}

int run(std::span<const std::uint8_t> input) {
    jage::net::Header header;
    if (!jage::net::parse_header(input, header)) return 0;
    std::array<std::uint8_t, jage::net::kDatagramBuffer> plain{};
    if (input.size() > plain.size()) return 0;
    (void)jage::net::open_packet(header, input, key(), jage::net::kDefaultProtocolId, plain);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::array<std::uint8_t, jage::net::kDatagramBuffer> out{};
    const std::array<std::uint8_t, 6> frame = {3, 0, 1, 2, 'h', 'i'};
    std::vector<jage::fuzz::Bytes> seeds;
    for (const jage::net::PacketType type : {jage::net::PacketType::Payload, jage::net::PacketType::Response}) {
        const std::size_t n = jage::net::seal_packet(type, 9, 1234, key(), jage::net::kDefaultProtocolId, frame, out);
        seeds.emplace_back(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n));
    }
    return seeds;
}

}  // namespace

JAGE_FUZZ_HARNESS(net_packet, run, seeds);
