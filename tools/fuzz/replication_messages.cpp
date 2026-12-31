// The replication layer of a hosted server and its one client: the input is a list of messages a hostile peer puts on the transport's channels, to the server or to the client.
#include <algorithm>
#include <cstdint>
#include <vector>

#include "fuzz.hpp"
#include "jage/net/transport.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"

namespace {

namespace r = jage::replication;
constexpr std::int64_t kFrame = 1'000'000'000 / 60;

void step(r::LocalHost& host, std::int64_t& now, int frames) {
    for (int i = 0; i < frames; ++i) {
        now += kFrame;
        host.update(now);
    }
}

// An operation: a head byte (bit 0 set: toward the client; bits 1 and 2: the channel), a 16-bit length and the message.
int run(std::span<const std::uint8_t> input) {
    std::int64_t now = 0;
    r::SeaRules rules;
    rules.npcs = 4;
    r::LocalHostOptions options;
    options.clients = 1;
    options.clock = [&now] { return now; };
    options.setup = [&rules](r::Session& session) { r::install_sea(session, rules); };
    r::LocalHost host(options);
    step(host, now, 30);
    jage::net::Server* server = host.server().transport_server();
    jage::net::Client* client = host.client(0).transport_client();
    std::size_t at = 0;
    for (int operation = 0; operation < 32 && at + 3 <= input.size(); ++operation) {
        const std::uint8_t head = input[at];
        const std::size_t length = std::min<std::size_t>(input[at + 1] | static_cast<std::size_t>(input[at + 2]) << 8, input.size() - at - 3);
        const std::span<const std::uint8_t> message = input.subspan(at + 3, length);
        at += 3 + length;
        const std::uint8_t channel = (head >> 1) & 3;
        if ((head & 1) == 0) {
            if (client != nullptr) (void)client->send(channel, message);
        } else if (server != nullptr && server->connected(0)) {
            (void)server->send(0, channel, message);
        }
        step(host, now, 2);
    }
    return 0;
}

void add(jage::fuzz::Bytes& seed, bool toward_client, std::uint8_t channel, const r::BitWriter& message) {
    jage::fuzz::Bytes body;
    message.copy_to(body);
    seed.push_back(static_cast<std::uint8_t>((toward_client ? 1 : 0) | channel << 1));
    seed.push_back(static_cast<std::uint8_t>(body.size()));
    seed.push_back(static_cast<std::uint8_t>(body.size() >> 8));
    seed.insert(seed.end(), body.begin(), body.end());
}

r::BitWriter header(std::uint8_t kind) {
    r::BitWriter w;
    w.write(kind, 8);
    return w;
}

std::vector<jage::fuzz::Bytes> seeds() {
    constexpr std::uint8_t kWelcome = 1, kInGame = 2, kSnapshot = 3, kCommands = 4, kEvent = 5, kVersion = 6;
    std::vector<jage::fuzz::Bytes> out;
    jage::fuzz::Bytes commands;
    r::BitWriter c = header(kCommands);
    c.varint(5);
    c.write(0xFFFFFFFFu, 32);
    c.varint(0);
    c.varint(2);
    c.varint(1);
    c.varint(1);
    c.varint(0);
    add(commands, false, r::kChannelSnapshot, c);
    out.push_back(commands);
    jage::fuzz::Bytes control;
    r::BitWriter version = header(kVersion);
    const r::NetProtocolVersion v = r::protocol_version(0);
    version.write(v.engine, 32);
    version.write(v.game, 32);
    version.write(v.events, 64);
    version.write(v.components, 64);
    version.write(v.code, 64);
    version.write(v.build, 64);
    add(control, false, r::kChannelReliable, version);
    add(control, false, r::kChannelReliable, header(kInGame));
    r::BitWriter event = header(kEvent);
    event.write(0x5EA5EA5EA5EA5EA5ull, 64);
    event.write(0, 32);
    add(control, false, r::kChannelReliable, event);
    add(control, true, r::kChannelReliable, event);
    out.push_back(control);
    // toward the client: the server's version as its refusal sends it, then one cut after two parts
    jage::fuzz::Bytes reply;
    add(reply, true, r::kChannelReliable, version);
    r::BitWriter cut = header(kVersion);
    cut.write(v.engine, 32);
    cut.write(v.game, 32);
    add(reply, true, r::kChannelReliable, cut);
    out.push_back(reply);
    jage::fuzz::Bytes snapshot;
    r::BitWriter welcome = header(kWelcome);
    welcome.varint(1);
    welcome.varint(0);
    welcome.varint(30);
    welcome.varint(30);
    welcome.varint(8);
    welcome.varint(4);
    add(snapshot, true, r::kChannelReliable, welcome);
    r::BitWriter s = header(kSnapshot);
    s.varint(50);
    s.varint(1);
    s.varint(40);
    s.svarint(0);
    s.varint(1);
    s.varint(3);
    s.varint(0);
    s.varint(0);
    add(snapshot, true, r::kChannelSnapshot, s);
    out.push_back(snapshot);
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(replication_messages, run, seeds);
