// The server's front door: the input is split into up to four datagrams sent to a loopback server from a stranger's address, then the server runs its receive and timers.
#include <array>
#include <memory>

#include "fuzz.hpp"
#include "jage/net/link.hpp"
#include "jage/net/transport.hpp"

namespace {

constexpr std::int64_t kMs = 1'000'000;
std::uint64_t unix_now() { return 1'800'000'000; }

int run(std::span<const std::uint8_t> input) {
    if (input.size() < 4) return 0;
    jage::net::LoopbackHub hub(256);
    jage::net::LoopbackLink server_link(hub, 1), stranger(hub, 2);
    jage::net::ServerConfig config;
    config.token_keys = {{0, jage::net::Key{}}};
    config.public_addresses = {jage::net::Address::local(1)};
    config.max_clients = 2;
    config.unix_seconds = &unix_now;
    jage::net::Server server(std::move(config));
    server.add_link(server_link);
    const std::span<const std::uint8_t> body = input.subspan(3);
    std::size_t at = 0;
    std::int64_t now = 1000 * kMs;
    for (int i = 0; i < 4; ++i) {
        const std::size_t n = i == 3 ? body.size() - at : input[static_cast<std::size_t>(i)] % (body.size() - at + 1);
        (void)stranger.send(jage::net::Address::local(1), body.subspan(at, std::min<std::size_t>(n, jage::net::kMaxDatagram)));
        at += n;
        now += 10 * kMs;
        server.update(now);
        jage::net::Event event;
        while (server.poll(event)) {}
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    // the first datagram of a real connect: a client over the same hub asks the server
    jage::net::LoopbackHub hub(256);
    jage::net::LoopbackLink server_link(hub, 1), client_link(hub, 100);
    jage::net::Client client(client_link);
    const jage::net::Address server = jage::net::Address::local(1);
    jage::net::TokenRequest request;
    request.client_id = 5;
    request.now_unix = unix_now();
    request.servers = std::span<const jage::net::Address>(&server, 1);
    std::array<std::uint8_t, jage::net::kConnectTokenBytes> token{};
    if (!jage::net::issue_connect_token(jage::net::Key{}, request, token) || !client.connect(token, 1000 * kMs)) return {};
    client.update(1010 * kMs);
    std::array<std::uint8_t, jage::net::kMaxDatagram> datagram{};
    jage::net::Address from;
    const std::ptrdiff_t n = server_link.receive(from, datagram);
    if (n <= 0) return {};
    jage::fuzz::Bytes seed = {0, 0, 0};
    seed.insert(seed.end(), datagram.begin(), datagram.begin() + n);
    return {seed};
}

}  // namespace

JAGE_FUZZ_HARNESS(net_server_datagrams, run, seeds);
