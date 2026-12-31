// One test per bug the review of the transport found, and the claims it found unpinned.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "net_fixture.hpp"
#include "packet.hpp"
#include "session.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/net/host.hpp"
#include "wire.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

namespace {

ClientIndex slot_of(Server& s, std::uint64_t client_id) {
    for (ClientIndex i = 0; i < s.max_clients(); ++i)
        if (s.client_id(i) == client_id) return i;
    return ~0u;
}

std::uint64_t first_response_seq(const TapLink& tap) {
    for (const Bytes& d : tap.sent) {
        Header h;
        if (parse_header(d, h) && h.type == PacketType::Response) return h.seq;
    }
    return ~0ull;
}

}  // namespace

// A client that connects again with the same token never reuses a nonce under the token's client key.
JAGE_TEST(handshake, same_token_twice) {
    World w(2);
    LoopbackLink base(w.hub, 100);
    TapLink tap(base);
    const auto token = w.token(5);
    std::uint64_t seqs[2] = {};
    for (int round = 0; round < 2; ++round) {
        Client c(tap, w.config);
        tap.sent.clear();
        check(c.connect(token, w.now), "token");
        for (int i = 0; i < 200 && c.state() != ClientState::Connected; ++i) w.step(kMs, c);
        check(c.state() == ClientState::Connected, "connects with the token");
        seqs[round] = first_response_seq(tap);
        w.server->disconnect(slot_of(*w.server, 5));
        for (int i = 0; i < 50; ++i) w.step(kMs, c);
    }
    check(seqs[0] != ~0ull && seqs[1] != ~0ull && seqs[0] != seqs[1] && seqs[0] > 1000 && seqs[1] > 1000, "each connect starts the client's sequence at its own random value");
}

namespace {
std::vector<std::string> g_net_warnings;
void keep_net_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Warning && d.subsystem == "net") g_net_warnings.emplace_back(d.message);
}
}  // namespace

// A request the server cannot open gets no answer, but its reason is a Warning: one per kind every 10 s however many requests come.
JAGE_TEST(handshake, refused_tokens_are_logged_once_per_kind_and_window) {
    World w(2);
    LoopbackLink la(w.hub, 100), lb(w.hub, 101), lc(w.hub, 102);
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    g_net_warnings.clear();
    jage::core::set_diagnostic_sink(&keep_net_warnings, nullptr);
    Client a(la, w.config);
    check(a.connect(w.token(3, 30, 10, test_key(99)), w.now), "a token sealed with another key");
    for (int i = 0; i < 12000 && a.state() != ClientState::Disconnected; ++i) w.step(kMs, a);
    check(a.state() == ClientState::Disconnected && a.last_reason() == DisconnectReason::ConnectFailed, "the client gives up unanswered");
    check(g_net_warnings.size() == 1 && g_net_warnings[0].find("key id 0 does not open with this server's key 0") != std::string::npos,
          "about a hundred requests, one line that names the key id");
    Client b(lb, w.config);
    check(b.connect(w.token(4, 30, 10, test_key(98)), w.now), "another token of another key, after the window");
    for (int i = 0; i < 300; ++i) w.step(kMs, b);
    check(g_net_warnings.size() == 2 && g_net_warnings[1].find("more of this kind since the last line") != std::string::npos, "the next window's line counts the quiet ones");
    const auto stale = w.token(5, 2);
    g_unix += 60;
    Client c(lc, w.config);
    check(c.connect(stale, w.now), "an expired token");
    for (int i = 0; i < 300; ++i) w.step(kMs, c);
    check(g_net_warnings.size() == 3 && g_net_warnings[2].find("expired 58 s ago") != std::string::npos, "an expired token is its own kind");
    jage::core::set_diagnostic_sink(before, before_user);
}

// The server names both ids when it drops an old token.
JAGE_TEST(handshake, a_token_of_the_previous_protocol_id_is_refused_and_named) {
    World w(2);
    check(w.config.protocol_id == kDefaultProtocolId && kDefaultProtocolId == 0x4a41474e45540013ull, "the server has the default id");
    LoopbackLink la(w.hub, 100);
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    g_net_warnings.clear();
    jage::core::set_diagnostic_sink(&keep_net_warnings, nullptr);
    Config old = w.config;
    old.protocol_id = 0x4a41474e45540012ull;
    const Address server = Address::local(1);
    TokenRequest r;
    r.protocol_id = old.protocol_id;
    r.client_id = 9;
    r.now_unix = g_unix;
    r.servers = std::span<const Address>(&server, 1);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    check(issue_connect_token(w.key, r, token), "a token of the previous id");
    Client a(la, old);
    check(a.connect(token, w.now), "the old client starts");
    for (int i = 0; i < 12000 && a.state() != ClientState::Disconnected; ++i) w.step(kMs, a);
    jage::core::set_diagnostic_sink(before, before_user);
    check(a.state() == ClientState::Disconnected && a.last_reason() == DisconnectReason::ConnectFailed, "the old client gives up unanswered");
    check(g_net_warnings.size() == 1 && g_net_warnings[0].find("its token is for protocol id 0x4a41474e45540012, this server's is 0x4a41474e45540013") != std::string::npos,
          "the server's line names both ids");
}

// A denial that follows a challenge reaches the client as Denied, not as a silent timeout.
JAGE_TEST(handshake, denied_after_challenge) {
    World w(1);
    LoopbackLink la(w.hub, 100), lb(w.hub, 101);
    Client a(la, w.config), b(lb, w.config);
    check(a.connect(w.token(1), w.now) && b.connect(w.token(2), w.now), "tokens");
    // both get a challenge; a answers first and takes the only slot, b's response is denied
    for (int i = 0; i < 300 && b.state() != ClientState::Disconnected; ++i) w.step(kMs, a, b);
    check(a.state() == ClientState::Connected, "the first client takes the slot");
    check(b.state() == ClientState::Disconnected && b.last_reason() == DisconnectReason::Denied, "the second learns it was denied");
}

// Spoofed requests in a victim's name cannot use up the victim's connect budget.
JAGE_TEST(handshake, rate_after_seal) {
    World w(4);
    ServerConfig sc;
    sc.token_keys = {{0, w.key}};
    sc.public_addresses = {Address::local(1)};
    sc.connects_per_second = 1;
    sc.unix_seconds = &fake_unix;
    w.server = std::make_unique<Server>(std::move(sc));
    w.server->add_link(w.server_link);
    LoopbackLink victim(w.hub, 100);
    const auto good = w.token(1);
    ConnectToken t;
    check(parse_connect_token(good, t), "token");
    Bytes junk(kRequestBytes, 0);
    wire::Writer wr(junk);
    wr.u8(0);
    wr.bytes(kProtocolVersion);
    wr.u64(w.config.protocol_id);
    wr.u64(t.expire_unix);
    for (int i = 0; i < 50; ++i) (void)victim.send(Address::local(1), junk);
    w.step(kMs);
    check(w.server->stats().dropped_token == 50 && w.server->stats().dropped_rate == 0, "junk is refused at the seal, before the rate limit");
    Client c(victim, w.config);
    check(c.connect(good, w.now), "token");
    for (int i = 0; i < 200 && c.state() != ClientState::Connected; ++i) w.step(kMs, c);
    check(c.state() == ClientState::Connected, "the victim still connects");
    // the limit itself: valid requests from one address beyond the burst are dropped
    LoopbackLink burst(w.hub, 200);
    for (std::uint64_t id = 10; id < 16; ++id) {
        const auto tok = w.token(id);
        ConnectToken p;
        check(parse_connect_token(tok, p), "token");
        Bytes req(kRequestBytes);
        wire::Writer rw(req);
        rw.u8(0);
        rw.bytes(kProtocolVersion);
        rw.u64(p.protocol_id);
        rw.u64(p.expire_unix);
        rw.u8(p.key_id);
        rw.bytes(p.nonce);
        rw.bytes(p.sealed);
        (void)burst.send(Address::local(1), req);
    }
    w.step(kMs);
    check(w.server->stats().dropped_rate == 4, "a burst of two per address passes, the rest is rate-limited");
}

// The token's second server is tried when the first does not answer; an expired token ends the attempt.
JAGE_TEST(handshake, fallback_and_expiry) {
    World w(2);
    LoopbackLink link(w.hub, 100);
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    const Address servers[2] = {Address::local(77), Address::local(1)};
    TokenRequest r;
    r.client_id = 3;
    r.now_unix = g_unix;
    r.timeout_seconds = 1;
    r.servers = servers;
    check(issue_connect_token(w.key, r, token), "token");
    Client c(link, w.config);
    check(c.connect(token, w.now), "token");
    for (int i = 0; i < 3000 && c.state() != ClientState::Connected; ++i) w.step(kMs, c);
    check(c.state() == ClientState::Connected && c.server_address() == Address::local(1), "the second server takes over after the first one's timeout");

    LoopbackLink l2(w.hub, 101);
    Client late(l2, w.config);
    const Address nobody = Address::local(78);
    r.client_id = 4;
    r.expire_seconds = 2;
    r.timeout_seconds = 10;
    r.servers = std::span<const Address>(&nobody, 1);
    check(issue_connect_token(w.key, r, token), "token");
    check(late.connect(token, w.now), "token");
    for (int i = 0; i < 3000 && late.state() != ClientState::Disconnected; ++i) w.step(kMs, late);
    check(late.last_reason() == DisconnectReason::TokenExpired, "a handshake that outlives the token ends with TokenExpired");
}

// Over its receive rate a peer loses unreliable messages and is closed for reliable ones; a peer that breaks the protocol is disconnected.
JAGE_TEST(lifecycle, rate_limit_and_protocol_error) {
    Config cfg;
    cfg.channels[1].receive_messages_per_second = 20;
    cfg.channels[1].receive_burst = 5;
    World w(2, cfg);
    LoopbackLink link(w.hub, 100);
    Client c(link, w.config);
    check(connect(w, c, 1), "connects");
    std::uint32_t got = 0;
    for (int i = 0; i < 1000; ++i) {
        (void)c.send(1, numbered(static_cast<std::uint32_t>(i), 16));
        w.step(kMs, c);
        Event e;
        while (w.server->poll(e)) got += e.kind == Event::Kind::Message;
    }
    for (int i = 0; i < 200; ++i) w.step(kMs, c);
    Event e;
    while (w.server->poll(e)) got += e.kind == Event::Kind::Message;
    const ConnectionStats s = w.server->connection_stats(slot_of(*w.server, 1));
    check(got >= 20 && got <= 35 && s.messages_rate_limited + got == 1000, "unreliable: about 20 per second pass, the rest is dropped and counted");

    // a reliable message is acknowledged before the rate is checked: over the rate the connection closes, nothing acknowledged is lost silently
    Config strict;
    strict.channels[0].receive_messages_per_second = 20;
    strict.channels[0].receive_burst = 5;
    World ws(2, strict);
    LoopbackLink sl(ws.hub, 100);
    Client sc(sl, ws.config);
    check(connect(ws, sc, 1), "connects");
    for (std::uint32_t i = 0; i < 50; ++i) (void)sc.send(0, numbered(i, 16));
    bool closed = false;
    for (int i = 0; i < 500 && !closed; ++i) {
        ws.step(kMs, sc);
        Event ev;
        while (ws.server->poll(ev)) closed = closed || (ev.kind == Event::Kind::Disconnected && ev.reason == DisconnectReason::ProtocolError);
    }
    for (int i = 0; i < 100; ++i) ws.step(kMs, sc);
    check(closed && sc.state() == ClientState::Disconnected && sc.last_reason() == DisconnectReason::ProtocolError, "reliable: over the rate closes the connection as a protocol violation");

    // an authenticated peer sending messages beyond the receive window: violations, then ProtocolError
    LoopbackLink ml(w.hub, 101);
    TapLink tap(ml);
    Client m(tap, w.config);
    const auto token = w.token(2);
    ConnectToken t;
    check(parse_connect_token(token, t) && m.connect(token, w.now), "token");
    for (int i = 0; i < 200 && m.state() != ClientState::Connected; ++i) w.step(kMs, m);
    check(m.state() == ClientState::Connected, "connects");
    bool dropped = false;
    std::array<std::uint8_t, kMaxDatagram> d{};
    std::uint64_t seq = 1ull << 60;
    Key session{};
    check(session_c2s(tap, t, session), "the session key");
    for (int i = 0; i < 100 && !dropped; ++i) {
        std::array<std::uint8_t, 64> plain{};
        wire::Writer pw(plain);
        pw.u8(static_cast<std::uint8_t>(FrameType::Message));
        pw.u8(0);
        pw.varint(1'000'000 + static_cast<std::uint64_t>(i));
        pw.varint(4);
        pw.zeros(4);
        const std::size_t n = seal_packet(PacketType::Payload, 0, seq++, session, w.config.protocol_id, std::span<const std::uint8_t>(plain.data(), pw.size()), d);
        (void)ml.send(Address::local(1), std::span<const std::uint8_t>(d.data(), n));
        w.step(kMs);
        while (w.server->poll(e))
            if (e.kind == Event::Kind::Disconnected && e.client_id == 2) dropped = e.reason == DisconnectReason::ProtocolError;
    }
    check(dropped, "more than 32 violations disconnect the peer with ProtocolError");
}

// A loss event whose packets all arrive late is undone; a blackout is persistent congestion and the window floor holds.
JAGE_TEST(congestion, spurious_undo_and_blackout) {
    World w(2);
    SimProfile reorder;
    reorder.latency_ms = 20;
    reorder.reorder = 0.05;
    reorder.reorder_ms = 30;
    Lossy l(w, 1, reorder, 31);
    check(l.connect(1), "connects");
    std::uint32_t queued = 0, delivered = 0;
    for (int i = 0; i < 20'000 && delivered < 64; ++i) {
        if (queued < 64 && l.client.send(2, numbered(queued, 16 * 1024)) == SendResult::Queued) ++queued;
        w.step(kMs, l.client);
        Event e;
        while (w.server->poll(e)) delivered += e.kind == Event::Kind::Message;
    }
    const ConnectionStats s = l.client.connection_stats();
    std::printf("congestion: reordering only: %llu loss events, %llu undone, %llu spurious losses\n", static_cast<unsigned long long>(s.congestion_events),
                static_cast<unsigned long long>(s.congestion_undos), static_cast<unsigned long long>(s.spurious_losses));
    check(delivered == 64 && s.spurious_losses > 0 && s.congestion_undos > 0, "reordering triggers loss events that are undone");

    SimProfile dark;
    dark.latency_ms = 20;
    dark.loss = 1.0;
    l.sim.set_profiles(dark, dark);
    for (int i = 0; i < 4 && l.client.send(2, numbered(100 + static_cast<std::uint32_t>(i), 4096)) == SendResult::Queued; ++i) {}
    for (int i = 0; i < 4000; ++i) w.step(kMs, l.client);
    l.sim.set_profiles(reorder, reorder);
    std::uint32_t after = 0;
    std::uint64_t lowest = ~0ull, floor = 0;
    for (int i = 0; i < 3000; ++i) {
        w.step(kMs, l.client);
        const ConnectionStats now = l.client.connection_stats();
        lowest = std::min(lowest, now.cwnd_bytes);
        floor = std::max<std::uint64_t>(2 * kMaxDatagram, static_cast<std::uint64_t>(256 * 125.0 * now.rtt_ms / 1000));
        Event e;
        std::uint32_t index = 0;
        while (w.server->poll(e)) after += e.kind == Event::Kind::Message && intact(e.data, index) && index >= 100;
    }
    check(l.client.state() == ClientState::Connected && after == 4, "the connection recovers and delivers what was sent into the blackout");
    const ConnectionStats b = l.client.connection_stats();
    std::printf("congestion: blackout: persistent congestion %llu, lowest window %llu, floor %llu\n", static_cast<unsigned long long>(b.persistent_congestions),
                static_cast<unsigned long long>(lowest), static_cast<unsigned long long>(floor));
    check(b.persistent_congestions >= 1 && lowest >= 2 * kMaxDatagram && lowest <= floor + 2 * kMaxDatagram, "the blackout is persistent congestion: the window drops to its floor and no lower");
}

// A message above a channel's buffer is accepted on both ends (the buffer grows to the largest message).
JAGE_TEST(fragmentation, buffer_below_message) {
    Config cfg;
    cfg.channels[0].buffer_bytes = 64 * 1024;
    World w(2, cfg);
    LoopbackLink link(w.hub, 100);
    Client c(link, w.config);
    check(connect(w, c, 1), "connects");
    check(c.send(0, numbered(1, 200 * 1024)) == SendResult::Queued, "a 200 KiB message queues");
    std::uint32_t index = 0;
    bool got = false;
    for (int i = 0; i < 2000 && !got; ++i) {
        w.step(kMs, c);
        Event e;
        while (w.server->poll(e)) got = got || (e.kind == Event::Kind::Message && intact(e.data, index) && index == 1);
    }
    check(got && c.state() == ClientState::Connected && w.server->connection_stats(0).protocol_violations == 0, "it arrives whole and the peer stays connected");
}

// A captured stats query is answered once.
JAGE_TEST(udp, stats_replay) {
    const Key key = test_key(9);
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "binds");
    ServerConfig sc;
    sc.token_keys = {{0, key}};
    Server server(std::move(sc));
    server.add_link(link);
    std::array<std::uint8_t, kMaxDatagram> q{};
    wire::Writer qw(q);
    qw.u8(0x0f);
    qw.u64(static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000));
    qw.u64(0x1234567890abcdefull);
    qw.u8(0);
    const Mac mac = hmac_sha256(key, std::span<const std::uint8_t>(q.data() + 1, 17));
    qw.bytes(mac);
    platform::UdpSocket s;
    platform::SocketAddress lo, target;
    lo.ip = {127, 0, 0, 1};
    check(s.open(lo) && link.local_address().to(target), "socket");
    int answers = 0;
    // serves until `done` or the end: the first answer waits the budget, the replay is over once the server counted it and a short window passed
    auto serve = [&](std::int64_t end, auto done) {
        while (platform::monotonic_ns() < end && !done()) {
            server.update(platform::monotonic_ns());
            std::array<std::uint8_t, 1500> buf{};
            platform::SocketAddress from;
            if (s.recv_from(from, buf) > 0) ++answers;
        }
    };
    check(s.send_to(target, q), "sends the query");
    serve(platform::monotonic_ns() + jage::test::kNetworkBudgetNs, [&] { return answers > 0; });
    const std::uint64_t dropped = server.stats().dropped_token;
    check(s.send_to(target, q), "sends the same query again");
    serve(platform::monotonic_ns() + jage::test::kNetworkBudgetNs, [&] { return server.stats().dropped_token > dropped; });
    serve(platform::monotonic_ns() + 300'000'000, [] { return false; });
    check(answers == 1 && server.stats().stats_queries == 1, "the replayed query gets no answer");
}
