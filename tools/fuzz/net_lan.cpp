// LAN discovery and joining (manual 25): a LanHost on the loopback answers datagrams from anyone before any authentication, and the client reads a beacon and a host's answers to a join.
// The input is datagrams, each a length byte and that many bytes; the first byte of a datagram is the message kind (the magic, the build's protocol id and the padding the
// protocol demands are put around the rest), and 0xFF sends the rest as it is.
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "lan.hpp"
#include "jage/net/host.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"

namespace {

using jage::fuzz::Bytes;
namespace ld = jage::net::lan_detail;

constexpr std::size_t kHeaderBytes = 8 + 1 + 8;
constexpr std::size_t kQueryBytes = 128;

Bytes datagram_of(std::span<const std::uint8_t> segment, std::uint64_t protocol_id) {
    if (segment.empty()) return {};
    if (segment[0] == 0xFF) return Bytes(segment.begin() + 1, segment.end());
    Bytes out = {'J', 'A', 'G', 'E', '-', 'L', 'A', 'N', segment[0]};
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(protocol_id >> (8 * i)));
    out.insert(out.end(), segment.begin() + 1, segment.end());
    if (segment[0] == 1 && out.size() < kQueryBytes) out.resize(kQueryBytes);
    if ((segment[0] == 3 || segment[0] == 7) && out.size() < ld::kPaddedBytes) out.resize(ld::kPaddedBytes);
    return out;
}

int run(std::span<const std::uint8_t> input) {
    const jage::net::Config transport;
    jage::net::LanHost host;
    jage::net::LanHostConfig config;
    config.bind = jage::net::Address::ipv4(127, 0, 0, 1, 0);
    config.discovery_port = 0;
    config.join_code = 424242;
    jage::platform::UdpSocket client;
    if (!host.start(config, transport) || !client.open(jage::platform::SocketAddress{})) return 0;
    jage::platform::SocketAddress to;
    to.ip = {127, 0, 0, 1};
    to.port = host.discovery_port();

    jage::net::LanGame game;
    ld::JoinState join;
    const bool joining = ld::start_join(join, game, transport.protocol_id, 111111);
    std::array<std::uint8_t, jage::net::kConnectTokenBytes> token{};
    std::array<std::uint8_t, 1500> buffer{};
    for (std::size_t at = 0; at < input.size();) {
        const std::size_t length = std::min<std::size_t>(input[at], input.size() - at - 1);
        const Bytes datagram = datagram_of(input.subspan(at + 1, length), transport.protocol_id);
        at += 1 + length;
        if (datagram.empty()) continue;
        // the host: what anyone on the network can send it
        if (client.send_to(to, datagram)) host.update(jage::platform::monotonic_ns());
        jage::platform::SocketAddress from;
        while (client.recv_from(from, buffer) > 0) {}
        // the client: the same bytes as a beacon, and as a host's answer to its join (the session id of the answer is the join's own)
        jage::net::LanGame found;
        std::uint16_t port = 0;
        if (ld::parse_beacon(datagram, transport.protocol_id, found, port)) JAGE_FUZZ_REQUIRE(found.name.size() <= ld::kMaxName);
        if (joining) {
            if (datagram.size() >= kHeaderBytes + join.sid.size()) std::memcpy(join.sid.data(), datagram.data() + kHeaderBytes, join.sid.size());
            JAGE_FUZZ_REQUIRE(ld::join_reply(join, datagram, token) != ld::JoinReply::Granted);
        }
    }
    return 0;
}

std::vector<Bytes> seeds() {
    const auto segment = [](std::initializer_list<std::uint8_t> head, const Bytes& tail = {}) {
        Bytes s(head);
        s.insert(s.end(), tail.begin(), tail.end());
        Bytes out = {static_cast<std::uint8_t>(s.size())};
        out.insert(out.end(), s.begin(), s.end());
        return out;
    };
    const Bytes sid(16, 0x11);
    const Bytes point = {0xe2, 0xf2, 0xae, 0x0a, 0x6a, 0xbc, 0x4e, 0x71, 0xa8, 0x84, 0xa9, 0x61, 0xc5, 0x00, 0x51, 0x5f, 0x58, 0xe3, 0x0b, 0x6a, 0xa5, 0x82, 0xdd, 0x8d, 0xb6, 0xa6, 0x59, 0x45, 0xe0, 0x8d, 0x2d, 0x76};
    Bytes hello = sid;
    hello.insert(hello.end(), point.begin(), point.end());
    Bytes beacon = {0x39, 0x30, 2, 0, 8, 0};
    beacon.insert(beacon.end(), 32, 0x22);
    beacon.push_back(4);
    beacon.insert(beacon.end(), {'t', 'e', 's', 't'});
    std::vector<Bytes> out;
    out.push_back(segment({1}));
    out.push_back(segment({3}, hello));
    Bytes both = segment({3}, hello);
    const Bytes share = segment({6}, hello);
    both.insert(both.end(), share.begin(), share.end());
    out.push_back(both);
    out.push_back(segment({2}, beacon));
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(net_lan, run, seeds);
