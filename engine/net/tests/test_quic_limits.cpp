// What a stranger may ask of a QUIC server: the counts of every limit, and what each packet costs the thread that polls it.
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "net_fixture.hpp"
#include "jage/net/quic.hpp"
#include "jage/platform/net.hpp"
#include "jage/test/timing.hpp"
#include "third_party.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

namespace {

// A server whose clock only the test moves, with what its polls took.
struct Rig {
    QuicServerConfig config;
    QuicServer server;
    QuicClientConfig client;
    std::int64_t now = platform::monotonic_ns();
    std::int64_t spent = 0;
    std::uint64_t most_read = 0;  // datagrams of connections in one poll
    std::vector<std::unique_ptr<QuicConnection>> clients;

    explicit Rig(Address bind = Address::ipv4(127, 0, 0, 1, 0)) {
        config.bind = bind;
        config.handshake_timeout_ns = 20'000'000'000;
        client.handshake_timeout_ns = 20'000'000'000;
    }
    bool open() {
        std::string error;
        if (!make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), config.identity)) return false;
        client.certificate_hashes = {config.identity.leaf_sha256()};
        return server.open(config, error);
    }
    QuicConnection* join(const Address& at) {
        std::string error;
        clients.push_back(quic_connect(at, client, now, error));
        return clients.back().get();
    }
    void poll_server() {
        const QuicServerStats before = server.stats();
        const std::int64_t at = platform::monotonic_ns();
        server.poll(now);
        spent += platform::monotonic_ns() - at;
        const QuicServerStats after = server.stats();
        most_read = std::max(most_read, after.read + after.over_share - before.read - before.over_share);
    }
    // Both ends, `step` of the clock further, until `done` or the budget ran out.
    template <class Done>
    bool run(std::int64_t step, Done done) {
        const jage::test::HangDeadline deadline;
        for (; !done(); platform::sleep_ns(50'000)) {
            if (!deadline.open()) return false;
            now += step;
            poll_server();
            for (auto& c : clients) c->poll(now);
        }
        return true;
    }
};

// Stands between one client and the server: every packet of the client stays here to be sent again with other content.
struct Between {
    platform::UdpSocket socket;
    platform::SocketAddress server, client;
    Bytes first, latest;

    bool open(const Address& to) {
        platform::SocketAddress bind;
        return Address::ipv4(127, 0, 0, 1, 0).to(bind) && to.to(server) && socket.open(bind);
    }
    [[nodiscard]] Address address() const { return Address::from(socket.local_address()); }
    void pass() {
        std::array<std::uint8_t, 1500> buf{};
        platform::SocketAddress from;
        for (std::ptrdiff_t n = 0; (n = socket.recv_from(from, buf)) > 0;) {
            const std::span<const std::uint8_t> packet(buf.data(), static_cast<std::size_t>(n));
            if (from == server) {
                (void)socket.send_to(client, packet);
                continue;
            }
            client = from;
            latest.assign(packet.begin(), packet.end());
            if (first.empty()) first = latest;
            (void)socket.send_to(server, packet);
        }
    }
    // `packet` with noise behind its first `head` bytes, `size` long.
    void noise(const Bytes& packet, std::size_t head, std::size_t size) {
        Bytes p(packet.begin(), packet.begin() + static_cast<std::ptrdiff_t>(std::min(head, packet.size())));
        p.resize(size);
        randombytes_buf(p.data() + head, size - head);
        (void)socket.send_to(server, p);
    }
};
constexpr std::size_t kLongHead = 1 + 4 + 1 + 18 + 1 + 18 + 1 + 4;  // of a first packet: version, both ids, no token, the length
constexpr std::size_t kShortHead = 1 + 18;

double us(std::int64_t ns, std::uint64_t count) { return static_cast<double>(ns) / 1e3 / static_cast<double>(std::max<std::uint64_t>(count, 1)); }

}  // namespace

// A packet with the id of a known connection passes every limit on new ones: until its handshake has finished a connection opens 32, and one poll reads 256.
JAGE_TEST(webtransport, an_unfinished_handshake_opens_its_share_of_packets) {
    Rig rig;
    check(rig.open(), "the server binds");
    Between between;
    check(between.open(rig.server.local_address()), "the socket between binds");
    (void)rig.join(between.address());
    const jage::test::HangDeadline deadline;
    while (rig.server.stats().accepted == 0 && deadline.open()) {
        between.pass();
        rig.poll_server();
    }
    check(rig.server.stats().accepted == 1, "the handshake begins");
    const QuicServerStats before = rig.server.stats();
    const auto arrived = [&] { return rig.server.stats().read + rig.server.stats().over_share - before.read - before.over_share; };
    while (arrived() < 1500 && deadline.open()) {
        for (int i = 0; i < 500; ++i) between.noise(between.first, kLongHead, between.first.size());
        for (int i = 0; i < 4; ++i) rig.poll_server();
    }
    const QuicServerStats after = rig.server.stats();
    std::printf("webtransport: %llu packets for one unfinished handshake, %llu opened, at most %llu read in one poll\n", static_cast<unsigned long long>(arrived()),
                static_cast<unsigned long long>(after.read), static_cast<unsigned long long>(rig.most_read));
    check(after.read <= 32 && after.over_share >= 1468, "32 are opened, the rest is dropped unopened");
    check(rig.most_read <= 256, "one poll reads 256 datagrams, the socket keeps the rest");
}

// One line has 65,536 networks of 64 bits: a listener without a place left still takes a player of another network, and he has the next turn but one.
JAGE_TEST(webtransport, networks_take_turns) {
    Address any;
    check(parse_address("[::]:0", any), "the address reads");
    Rig rig(any);
    rig.config.handshakes_per_second = 10;
    rig.config.source_handshakes_per_second = 1000;
    rig.config.max_handshakes_per_source = 1000;
    rig.config.max_connections = 20;
    rig.config.retry_threshold = 0;  // every address proves itself
    Address one, other = Address::ipv4(127, 0, 0, 1, 0);
    if (!parse_address("[::1]:1", one) || !rig.open()) {
        std::printf("webtransport: this machine has no IPv6, so there is no second network\n");
        return;
    }
    one.port = other.port = rig.server.local_address().port;
    for (int i = 0; i < 30; ++i) (void)rig.join(one);
    const auto places = [&] { return rig.server.connection_count() + rig.server.stats().waiting; };
    check(rig.run(0, [&] { return places() == 20 && rig.server.stats().refused >= 10; }), "thirty of one network take every place, ten are refused");
    const QuicServerStats full = rig.server.stats();
    const QuicConnection* late = rig.join(other);
    check(rig.run(0, [&] { return rig.server.stats().refused > full.refused; }) && places() == 20, "a player of another network gets the place of the network's newest");
    check(rig.run(1'000'000, [&] { return late->established(); }), "he connects");
    const std::uint64_t turns = rig.server.stats().accepted - full.accepted;
    std::printf("webtransport: %llu handshakes began until the player of the other network was in, %llu wait\n", static_cast<unsigned long long>(turns),
                static_cast<unsigned long long>(rig.server.stats().waiting));
    check(turns <= 6, "before the others who came first");
    const QuicServerStats before = rig.server.stats();
    check(before.waiting >= 10, "they wait");
    rig.now += rig.config.handshake_timeout_ns + 1;
    rig.poll_server();
    const QuicServerStats after = rig.server.stats();
    check(after.waiting == 0 && after.refused - before.refused >= before.waiting, "whoever waited in vain is counted");
}

JAGE_TEST(webtransport, retries_and_token_checks_have_a_budget) {
    Rig rig;
    rig.config.retry_threshold = 0;
    rig.config.retries_per_second = 100;      // ten at once
    rig.config.token_checks_per_second = 50;  // five
    check(rig.open(), "the server binds");
    for (int i = 0; i < 40; ++i) (void)rig.join(rig.server.local_address());
    const auto count = [&] { return rig.server.stats(); };
    check(rig.run(0, [&] { return count().refused >= 35; }), "forty come at once");
    const QuicServerStats s = count();
    check(s.retries == 10, "ten get a Retry");
    check(s.refused == 35 && s.accepted + s.waiting == 5, "five of their ten tokens are checked");
}

// The figures of manual 25: what each packet of a stranger takes of the polling thread. Counts are checked, times printed.
JAGE_TEST(web, handshake_cost) {
    constexpr int kEach = 100;
    {
        Rig rig;
        rig.config.handshakes_per_second = 0;
        rig.config.retry_threshold = rig.config.max_handshakes_per_source = 4096;
        check(rig.open(), "the server binds");
        for (int i = 0; i < 40; ++i) (void)rig.join(rig.server.local_address());
        check(rig.run(100'000, [&] { return std::ranges::all_of(rig.clients, [](const auto& c) { return c->established(); }); }), "forty handshakes finish");
        std::printf("web: a whole handshake %.0f us\n", us(rig.spent, 40));
    }
    {
        Rig rig;
        rig.config.retry_threshold = 0;
        rig.config.retries_per_second = rig.config.token_checks_per_second = 10 * kEach;
        rig.config.source_handshakes_per_second = 4096;
        rig.config.max_handshakes_per_source = 4096;
        check(rig.open(), "the server binds");
        for (int i = 0; i < kEach; ++i) (void)rig.join(rig.server.local_address());
        const jage::test::HangDeadline deadline;
        while (rig.server.stats().retries < kEach && deadline.open()) rig.poll_server();
        check(rig.server.stats().retries == kEach, "each gets a Retry");
        const double retry = us(rig.spent, kEach);
        const auto proven = [&] { return rig.server.stats().accepted + rig.server.stats().waiting; };
        while (proven() == 0 && deadline.open()) {
            rig.clients.front()->poll(rig.now);
            rig.poll_server();  // the one handshake that begins while the clock rests
        }
        rig.spent = 0;
        while (proven() < kEach && deadline.open()) {
            for (auto& c : rig.clients) c->poll(rig.now);
            rig.poll_server();
        }
        check(proven() == kEach, "each token is checked");
        const double token = us(rig.spent, kEach - 1);
        rig.spent = 0;
        for (int i = 0; i < kEach; ++i) (void)rig.join(rig.server.local_address());
        while (rig.server.stats().refused < kEach && deadline.open()) rig.poll_server();
        std::printf("web: a Retry %.1f us, a checked token %.1f us, a first packet above the budget %.1f us\n", retry, token, us(rig.spent, kEach));
        check(rig.server.stats().refused == kEach && rig.server.stats().retries == kEach, "above the budget none does");
    }
    Rig rig;
    check(rig.open(), "the server binds");
    Between between;
    check(between.open(rig.server.local_address()), "the socket between binds");
    const QuicConnection* client = rig.join(between.address());
    const jage::test::HangDeadline deadline;
    while (rig.server.stats().accepted == 0 && deadline.open()) {
        between.pass();
        rig.poll_server();
    }
    // the packets of `count` calls of `send` that a connection opened, or dropped, and what one took
    const auto cost = [&](const char* what, int count, const auto& send) {
        const QuicServerStats before = rig.server.stats();
        rig.spent = 0;
        for (int i = 0; i < count; ++i) send();
        const auto seen = [&] { return rig.server.stats().read + rig.server.stats().over_share - before.read - before.over_share; };
        while (seen() < static_cast<std::uint64_t>(count) && deadline.open()) rig.poll_server();
        const QuicServerStats after = rig.server.stats();
        std::printf("web: %s: %llu opened, %llu dropped, %.2f us each\n", what, static_cast<unsigned long long>(after.read - before.read), static_cast<unsigned long long>(after.over_share - before.over_share),
                    us(rig.spent, seen()));
        return after.read - before.read;
    };
    check(cost("1,200 bytes for an unfinished handshake", 20, [&] { between.noise(between.first, kLongHead, between.first.size()); }) == 20, "the first of them are opened");
    (void)cost("the same above its share", 20, [&] { between.noise(between.first, kLongHead, between.first.size()); });
    check(cost("the same above its share", 80, [&] { between.noise(between.first, kLongHead, between.first.size()); }) == 0, "above the share none is");
    check(!client->established(), "that handshake is spent");
    Between next;
    check(next.open(rig.server.local_address()), "the next socket between binds");
    const QuicConnection* second = rig.join(next.address());
    check(rig.run(1'000'000, [&] { next.pass(); return second->established() && !next.latest.empty() && (next.latest.front() & 0x80) == 0; }), "another one finishes");
    const Bytes one_rtt = next.latest;
    check(cost("1,200 bytes for a finished one", 80, [&] { next.noise(one_rtt, kShortHead, 1200); }) >= 80, "a finished connection opens each");
}
