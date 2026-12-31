// One test per finding of the security review.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "cpace.hpp"
#include "net_fixture.hpp"
#include "session.hpp"
#include "jage/net/host.hpp"
#include "jage/net/quic.hpp"
#include "jage/test/timing.hpp"
#include "third_party.hpp"
#include "wire.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

namespace {

Bytes hex(std::string_view h) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> arr(std::string_view h) {
    std::array<std::uint8_t, N> a{};
    const Bytes b = hex(h);
    std::memcpy(a.data(), b.data(), N);
    return a;
}

std::span<const std::uint8_t> text(std::string_view t) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(t.data()), t.size()); }

}  // namespace

// CPace on ristretto255 (draft-irtf-cfrg-cpace-13, appendix B.3): the generator, both shares, the same K and the ISK.
JAGE_TEST(crypto, cpace_vectors) {
    const Bytes ci = hex("6f630b425f726573706f6e6465720b415f696e69746961746f72");
    const cpace::Sid sid = arr<16>("7e4b4791d6a8ef019b936c79fb7f2c57");
    cpace::Party a, b;
    check(cpace::start_with_scalar("Password", ci, sid, arr<32>("da3d23700a9e5699258aef94dc060dfda5ebb61f02a5ea77fad53f4ff0976d08"), a), "A's share");
    check(cpace::start_with_scalar("Password", ci, sid, arr<32>("d2316b454718c35362d83d69df6320f38578ed5984651435e2949762d900b80d"), b), "B's share");
    check(a.Y == arr<32>("d40fb265a7abeaee7939d91a585fe59f7053f982c296ec413c624c669308f87a"), "Ya matches the draft");
    check(b.Y == arr<32>("08bcf6e9777a9c313a3db6daa510f2d398403319c2341bd506a92e672eb7e307"), "Yb matches the draft");
    cpace::Isk ia{}, ib{};
    check(cpace::finish(a, b.Y, sid, a.Y, text("ADa"), b.Y, text("ADb"), ia) && cpace::finish(b, a.Y, sid, a.Y, text("ADa"), b.Y, text("ADb"), ib), "both finish");
    const auto isk = arr<64>("4c5469a16b2364c4b944ebc1a79e51d1674ad47db26e8718154f59faebfaa52d8346f30aa58377117eb20d527f2cbc5c76381f7fd372e89df8239f87f2e02ed1");
    check(ia == isk && ib == isk, "both sides reach the draft's ISK");
    const cpace::Point identity{};
    check(!cpace::finish(a, identity, sid, a.Y, {}, identity, {}, ia), "the identity is refused");
}

// A rogue LAN host without the code: it gets one wrong guess, cannot open what the client sealed, and the client refuses its grant.
JAGE_TEST(lan, rogue_host) {
    platform::UdpSocket rogue;
    platform::SocketAddress lo;
    lo.ip = {127, 0, 0, 1};
    check(rogue.open(lo), "the rogue binds");
    LanGame game;
    game.address = Address::from(rogue.local_address());
    random_bytes(game.host_id);
    const std::uint64_t pid = Config{}.protocol_id;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    std::atomic<bool> done{false};
    bool joined = true;
    jage::test::Thread client([&] {
        joined = lan_join(game, pid, 424242, rogue.local_address().port, token, jage::test::kNetworkBudgetMs);
        done = true;
    });
    const std::span<const std::uint8_t> label = text("jage-lan");
    std::vector<std::uint8_t> ci(label.begin(), label.end());
    for (int i = 0; i < 8; ++i) ci.push_back(static_cast<std::uint8_t>(pid >> (8 * i)));
    ci.insert(ci.end(), game.host_id.begin(), game.host_id.end());
    auto derive = [](const cpace::Isk& isk, std::string_view label, const cpace::Point& ya, const cpace::Point& yb) {
        const std::span<const std::uint8_t> l = text(label);
        Bytes m(l.begin(), l.end());
        m.insert(m.end(), ya.begin(), ya.end());
        m.insert(m.end(), yb.begin(), yb.end());
        return hmac_sha256(isk, m);
    };
    cpace::Party guess;
    cpace::Point ya{};
    cpace::Isk isk{};
    bool guessed_right = true, opened = true, proof_seen = false, shared = false;
    std::array<std::uint8_t, 1500> buf{};
    while (!done.load()) {
        platform::SocketAddress from;
        const std::ptrdiff_t n = rogue.recv_from(from, buf);
        if (n <= 0) {
            platform::sleep_ns(1'000'000);
            continue;
        }
        wire::Reader r(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)));
        std::span<const std::uint8_t> head;
        std::uint8_t kind = 0;
        cpace::Sid sid{};
        if (!r.bytes(head, 8) || !r.u8(kind) || !r.skip(8) || !r.copy(sid)) continue;
        std::array<std::uint8_t, 1200> out{};
        wire::Writer w(out);
        w.bytes(head);
        if (kind == 3 && !shared) {  // Hello: answer with a share for a guessed code
            shared = true;
            check(r.copy(ya) && cpace::start("111111", ci, sid, guess) && cpace::finish(guess, ya, sid, ya, {}, guess.Y, {}, isk), "the rogue answers the hello");
            w.u8(6);
            w.u64(pid);
            w.bytes(sid);
            w.bytes(guess.Y);
        } else if (kind == 7 && !proof_seen) {  // Proof: the rogue checks its one guess and tries to read the sealed address
            proof_seen = true;
            std::span<const std::uint8_t> confirmation, sealed;
            check(r.bytes(confirmation, 32) && r.bytes(sealed, kAddressBytes + kTagBytes), "the proof parses");
            guessed_right = constant_time_equal(derive(isk, "jage-lan client", ya, guess.Y), confirmation);
            std::array<std::uint8_t, 8> head8{'J', 'A', 'G', 'E', '-', 'L', 'A', 'N'};
            std::array<std::uint8_t, 17> ad{};
            wire::Writer aw(ad);
            aw.bytes(head8);
            aw.u8(7);
            aw.u64(pid);
            std::array<std::uint8_t, kAddressBytes> address{};
            opened = aead_open(derive(isk, "jage-lan seal", ya, guess.Y), nonce_from_sequence(0), ad, sealed, address);
            w.u8(4);  // a grant under its own keys
            w.u64(pid);
            w.bytes(sid);
            w.bytes(derive(isk, "jage-lan host", ya, guess.Y));
            Nonce nonce{};
            w.bytes(nonce);
            w.zeros(kConnectTokenBytes + kTagBytes);
        } else {
            continue;
        }
        (void)rogue.send_to(from, std::span<const std::uint8_t>(out.data(), w.size()));
    }
    client.join();
    check(proof_seen && !guessed_right && !opened, "the rogue learns only that its one guess was wrong and cannot open anything the client sealed");
    check(!joined, "the client refuses the rogue's grant");
}

// Wrong answers back the host off globally and replace the join code after `rotate_after` of them.
JAGE_TEST(lan, code_rotation) {
    LanHost host;
    LanHostConfig lc;
    lc.bind = Address::ipv4(127, 0, 0, 1, 0);
    lc.discovery_port = 0;
    lc.join_code = 424242;
    lc.rotate_after = 3;
    lc.refusal_backoff_ns = 1'000'000;
    check(host.start(lc), "starts");
    std::atomic<bool> stop{false};
    jage::test::Thread t([&] {
        while (!stop.load()) {
            host.update(platform::monotonic_ns());
            platform::sleep_ns(200'000);
        }
    });
    const Address direct = Address::ipv4(127, 0, 0, 1, host.discovery_port());
    // a window that closed before the host thread answered is asked again, and a join waits for its answer up to the budget: no count depends on a host's speed
    std::vector<LanGame> games;
    for (int attempt = 0; attempt < jage::test::kNetworkBudgetMs / 400 && games.empty(); ++attempt) games = lan_discover(Config{}.protocol_id, 400, host.discovery_port(), std::span<const Address>(&direct, 1));
    const bool found = games.size() == 1;
    check(found, "found");
    if (!found) {
        stop = true;
        t.join();
        return;
    }
    constexpr int kJoinGuardMs = jage::test::kNetworkBudgetMs;
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    int wrong = 0;
    for (std::uint32_t guess = 100000; guess < 100003; ++guess) wrong += lan_join(games[0], Config{}.protocol_id, guess, host.discovery_port(), token, kJoinGuardMs) ? 0 : 1;
    for (const std::int64_t give_up = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; host.code_rotations() < 1 && platform::monotonic_ns() < give_up;) platform::sleep_ns(1'000'000);
    const std::uint32_t fresh = host.join_code();
    const bool old_works = lan_join(games[0], Config{}.protocol_id, 424242, host.discovery_port(), token, kJoinGuardMs);
    platform::sleep_ns(50'000'000);
    const bool new_works = lan_join(games[0], Config{}.protocol_id, fresh, host.discovery_port(), token, kJoinGuardMs);
    stop = true;
    t.join();
    check(wrong == 3 && host.refused_joins() >= 3 && host.code_rotations() >= 1 && fresh != 424242, "three wrong answers replace the code");
    check(!old_works && new_works, "the old code is gone, the new one joins");
}

// A Retry proves source addresses once handshakes pile up: a flood of Initials from sources that never answer does not block a real client.
JAGE_TEST(webtransport, retry_under_flood) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    qc.handshake_timeout_ns = 1'000'000'000;
    qc.retry_threshold = 8;
    std::string error;
    check(server.open(qc, error), "binds");
    QuicClientConfig cc;
    cc.certificate_hashes = {identity.leaf_sha256()};
    std::vector<std::unique_ptr<QuicConnection>> flood;  // each on its own port, never polled again: they cannot answer a Retry
    std::size_t peak = 0;  // server state the flood holds at once
    // both ends read this clock, which moves only when the test moves it: a host that stalls for seconds expires no handshake
    std::int64_t now = platform::monotonic_ns();
    for (int i = 0; i < 200; ++i) {
        flood.push_back(quic_connect(server.local_address(), cc, now, error));
        server.poll(now);
        peak = std::max(peak, server.connection_count());
    }
    std::unique_ptr<QuicConnection> real = quic_connect(server.local_address(), cc, now, error);
    check(real != nullptr, "the real client starts");
    const std::int64_t start = platform::monotonic_ns();
    while (real && !real->established() && !real->closed() && platform::monotonic_ns() - start < jage::test::kNetworkBudgetNs) {
        now += 100'000;  // slower than the wall clock of the loop below
        server.poll(now);
        real->poll(now);
        platform::sleep_ns(200'000);
    }
    const std::size_t during = server.connection_count();
    const QuicServerStats s = server.stats();
    std::printf("webtransport: flood of 200 Initials: %llu connections (at most %zu at once), %llu Retries, real client %s in %.1f ms\n", static_cast<unsigned long long>(s.accepted), peak,
                static_cast<unsigned long long>(s.retries), real && real->established() ? "connected" : "blocked", static_cast<double>(platform::monotonic_ns() - start) / 1e6);
    check(real && real->established(), "the real client connects through the flood (it answers the Retry)");
    check(peak <= 8 && during <= 9 && s.retries >= 100 && s.accepted + s.retries + s.waiting >= 200, "the flood got Retries, never more than the threshold of connections");
    for (int i = 0; i < 300; ++i) {  // three seconds of the clock, past the handshake timeout of the flood
        if (!real) break;
        now += 10'000'000;
        server.poll(now);
        real->poll(now);
        platform::sleep_ns(1'000'000);
    }
    check(server.connection_count() == 1, "unfinished handshakes are dropped after the handshake timeout");
}

// Empty datagrams in front of a client's first packet: the poll that finds them reads that packet too.
JAGE_TEST(webtransport, empty_datagrams_hold_no_handshake_back) {
    QuicIdentity identity;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), identity), "identity");
    QuicServer server;
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.identity = identity;
    std::string error;
    check(server.open(qc, error), "binds");
    platform::UdpSocket s;
    platform::SocketAddress lo, target;
    lo.ip = {127, 0, 0, 1};
    check(s.open(lo) && server.local_address().to(target), "socket");
    const std::uint8_t byte = 0;
    for (int i = 0; i < 100; ++i) check(s.send_to(target, std::span(&byte, 0)), "sends an empty datagram");
    QuicClientConfig cc;
    cc.certificate_hashes = {identity.leaf_sha256()};
    const std::int64_t now = platform::monotonic_ns();
    const std::unique_ptr<QuicConnection> client = quic_connect(server.local_address(), cc, now, error);
    check(client != nullptr, "a client starts");
    platform::sleep_ns(50 * kMs);
    server.poll(now);
    const QuicServerStats st = server.stats();
    check(st.accepted + st.retries == 1, "its first packet was read in the same poll");
    check(st.passed_over == 100, "and the empty ones are counted");
}

// A handshake's curve arithmetic runs on the thread that polls the server: Initials wait for their turn, so no flood takes more of it than the rate allows.
JAGE_TEST(webtransport, handshakes_wait_for_their_turn) {
    QuicServerConfig qc;
    qc.bind = Address::ipv4(127, 0, 0, 1, 0);
    qc.handshakes_per_second = 10;
    qc.source_handshakes_per_second = 1;  // sixteen at once, eight without a Retry
    qc.max_handshakes_per_source = 64;
    qc.retry_threshold = 64;
    check(make_self_signed_identity("localhost", 14, static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000), qc.identity), "identity");
    QuicServer server;
    std::string error;
    check(server.open(qc, error), "binds");
    QuicClientConfig cc;
    cc.certificate_hashes = {qc.identity.leaf_sha256()};
    std::int64_t now = platform::monotonic_ns();  // both ends' clock, moved by the test alone
    std::vector<std::unique_ptr<QuicConnection>> clients;
    for (int i = 0; i < 20; ++i) clients.push_back(quic_connect(server.local_address(), cc, now, error));
    const auto begun = [&] { return server.stats().accepted; };
    std::uint64_t most = 0;
    const auto poll = [&](std::int64_t step) {
        const std::uint64_t before = begun();
        server.poll(now += step);
        most = std::max(most, begun() - before);
        for (auto& c : clients) c->poll(now);
    };
    const jage::test::HangDeadline deadline;
    while (server.stats().retries < 8 && deadline.open()) poll(0);  // until the Initials of all have arrived, on a slow host some polls later
    check(begun() == 1, "with the clock at rest one handshake begins, the others wait");
    const auto done = [&] { return std::ranges::count_if(clients, [](const auto& c) { return c->established(); }); };
    const std::int64_t start = now;
    while (done() < 16 && now - start < 20'000'000'000) poll(10'000'000);
    const double seconds = static_cast<double>(now - start) / 1e9;
    const QuicServerStats s = server.stats();
    std::printf("webtransport: 20 clients of one address, %lld connected after %.2f s of the clock, %llu begun, at most %llu in one poll, %llu Retries, %llu refused\n", static_cast<long long>(done()), seconds,
                static_cast<unsigned long long>(s.accepted), static_cast<unsigned long long>(most), static_cast<unsigned long long>(s.retries), static_cast<unsigned long long>(s.refused));
    check(done() >= 16 && most == 1, "each has its turn, one at a time");
    check(seconds >= 1.4, "ten a second, whatever arrives");
    check(s.retries >= 8, "from half of its burst on the source proves its address");
}

// A NAT hands one client's old address to another client: its packets still find its own connection by connection id.
JAGE_TEST(migration, address_reused) {
    World w(4);
    LoopbackLink la(w.hub, 100), lb(w.hub, 101);
    Client a(la, w.config), b(lb, w.config);
    check(connect(w, a, 1) && connect(w, b, 2), "two clients");
    la.rebind(300);  // a moves on, its old address local:100 is free
    lb.rebind(100);  // and b gets it, while the server still maps local:100 to a
    std::vector<std::uint32_t> got;
    std::uint32_t sent = 0;
    for (int i = 0; i < 1500; ++i) {
        if (i % 10 == 0 && sent < 50 && b.send(0, numbered(sent, 64)) == SendResult::Queued) ++sent;
        w.step(kMs, a, b);
        Event e;
        std::uint32_t index = 0;
        while (w.server->poll(e))
            if (e.kind == Event::Kind::Message && e.client_id == 2 && intact(e.data, index)) got.push_back(index);
    }
    check(got.size() == 50 && a.state() == ClientState::Connected && b.state() == ClientState::Connected, "b's packets reach b's connection, a keeps its own");
}

// A repeated handshake response is recognised under the token's key: neither a decrypt failure nor a lost packet.
JAGE_TEST(handshake, repeated_response) {
    World w(2);
    LoopbackLink base(w.hub, 100);
    TapLink tap(base);
    Client c(tap, w.config);
    check(connect(w, c, 1), "connects");
    Bytes response;
    for (const Bytes& d : tap.sent) {
        Header h;
        if (parse_header(d, h) && h.type == PacketType::Response) response = d;
    }
    check(!response.empty(), "the response was captured");
    const ServerStats before = w.server->stats();
    (void)base.send(Address::local(1), response);
    w.step(kMs, c);
    const ServerStats& after = w.server->stats();
    check(after.dropped_decrypt == before.dropped_decrypt && after.dropped_replay == before.dropped_replay + 1, "it decrypts under the token key and is recognised as a repeat");
}

// One acknowledgement frame per packet: a second one is a protocol violation.
JAGE_TEST(fuzz, one_ack_per_packet) {
    Config cfg;
    Session s(cfg, 0);
    Bytes p(64);
    wire::Writer w(p);
    for (int i = 0; i < 2; ++i) {
        w.u8(static_cast<std::uint8_t>(FrameType::Ack));
        w.varint(0);
        w.varint(0);
        w.u64(0);
    }
    Control ctl;
    (void)s.write(0, 0, std::span<std::uint8_t>(Bytes(kMaxPlaintext).data(), kMaxPlaintext), true);
    check(!s.read(0, std::span<const std::uint8_t>(p.data(), w.size()), 0, ctl) && s.violations() == 1, "two acks in one packet are refused");
}
