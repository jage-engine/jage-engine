#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "net_fixture.hpp"
#include "packet.hpp"
#include "session.hpp"
#include "jage/core/rng.hpp"
#include "wire.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;

namespace {

std::uint64_t iterations(std::uint64_t fallback) {
    const char* v = std::getenv("JAGE_NET_FUZZ_ITERATIONS");
    return v != nullptr ? std::strtoull(v, nullptr, 10) : fallback;
}

// Random frames that look like the real ones: plausible types, fields near and far from the valid ranges.
std::size_t random_frames(jage::core::Rng& rng, std::span<std::uint8_t> out, bool plausible = false) {
    wire::Writer w(out);
    const std::uint64_t frames = 1 + rng.below(6);
    auto field = [&](std::uint64_t typical) -> std::uint64_t {
        switch (rng.below(4)) {
            case 0: return rng.below(typical + 1);
            case 1: return typical + rng.below(4);
            case 2: return rng.below(1ull << 20);
            default: return rng.next_u64() >> 2;
        }
    };
    for (std::uint64_t f = 0; f < frames && w.left() > 16; ++f) {
        if (plausible && rng.chance(0.9)) {
            const auto channel = static_cast<std::uint8_t>(rng.below(3));
            const std::uint64_t id = rng.below(1100);
            if (rng.chance(0.5) || w.left() < kFragmentBytes + 40) {
                const std::uint64_t len = rng.below(std::min<std::uint64_t>(w.left() - 12, kFragmentBytes));
                w.u8(static_cast<std::uint8_t>(FrameType::Message));
                w.u8(channel);
                w.varint(id);
                w.varint(len);
                w.zeros(static_cast<std::size_t>(len));
            } else {
                const std::uint64_t total = kFragmentBytes + 1 + rng.below(250 * 1024);
                const std::uint64_t count = (total + kFragmentBytes - 1) / kFragmentBytes;
                const std::uint64_t index = rng.below(count);
                const std::uint64_t len = index + 1 < count ? kFragmentBytes : total - kFragmentBytes * (count - 1);
                w.u8(static_cast<std::uint8_t>(FrameType::Fragment));
                w.u8(channel);
                w.varint(id);
                w.varint(total);
                w.varint(index);
                w.varint(len);
                w.zeros(static_cast<std::size_t>(len));
            }
            continue;
        }
        const auto type = static_cast<std::uint8_t>(rng.below(10));
        w.u8(type);
        switch (static_cast<FrameType>(type)) {
            case FrameType::Ack: w.varint(field(64)); w.varint(field(1000)); w.u64(rng.next_u64()); break;
            case FrameType::Message: {
                w.u8(static_cast<std::uint8_t>(rng.below(5)));
                w.varint(field(1100));
                const std::uint64_t len = field(64);
                w.varint(len);
                w.zeros(static_cast<std::size_t>(std::min<std::uint64_t>(len, w.left())));
                break;
            }
            case FrameType::Fragment: {
                w.u8(static_cast<std::uint8_t>(rng.below(5)));
                w.varint(field(1100));
                w.varint(field(300 * 1024));
                w.varint(field(260));
                const std::uint64_t len = rng.chance(0.5) ? kFragmentBytes : field(kFragmentBytes);
                w.varint(len);
                w.zeros(static_cast<std::size_t>(std::min<std::uint64_t>(len, w.left())));
                break;
            }
            case FrameType::Welcome: w.u16(static_cast<std::uint16_t>(rng.next_u32())); w.u16(static_cast<std::uint16_t>(rng.next_u32())); w.u32(rng.next_u32()); break;
            case FrameType::PathChallenge:
            case FrameType::PathResponse: w.u64(rng.next_u64()); break;
            case FrameType::Disconnect: w.u8(static_cast<std::uint8_t>(rng.below(12))); w.u16(static_cast<std::uint16_t>(rng.next_u32())); break;
            default: {
                std::array<std::uint8_t, 8> junk{};
                for (auto& b : junk) b = static_cast<std::uint8_t>(rng.next_u32());
                w.bytes(std::span<const std::uint8_t>(junk.data(), static_cast<std::size_t>(rng.below(8))));
                break;
            }
        }
    }
    return w.size();
}

std::uint64_t receive_bound(const Config& c) {
    std::uint64_t b = c.max_pending_receive_bytes;
    for (const ChannelConfig& ch : c.channels) b += ch.kind == ChannelKind::UnreliableSequenced ? ch.max_message_bytes : ch.buffer_bytes;
    return b;
}

}  // namespace

// Congestion control: a 1 Mbit/s bottleneck with a 32 KiB queue, and 2 percent random loss: transfers finish near the link rate.
JAGE_TEST(congestion, bottleneck_and_loss) {
    World w(2);
    Lossy l(w, 1, profile("congested"), 21);
    check(l.connect(1), "connects through the bottleneck");
    const std::int64_t start = w.now;
    std::uint32_t queued = 0, delivered = 0;
    constexpr std::uint32_t kMessages = 64;
    while (delivered < kMessages && w.now - start < 60'000 * kMs) {
        if (queued < kMessages && l.client.send(2, numbered(queued, 16 * 1024)) == SendResult::Queued) ++queued;
        w.step(kMs, l.client);
        Event e;
        std::uint32_t index = 0;
        while (w.server->poll(e))
            if (e.kind == Event::Kind::Message && intact(e.data, index)) ++delivered;
    }
    const double seconds = static_cast<double>(w.now - start) / 1e9;
    const double kbps = kMessages * 16.0 * 1024 * 8 / 1000 / seconds;
    const SimStats link = l.sim.outgoing_stats();
    const ConnectionStats s = l.client.connection_stats();
    std::printf("congestion: 1 MiB through 1000 kbps in %.2f s = %.0f kbps goodput, queue drops %llu of %llu, congestion events %llu, rtt %.1f ms, cwnd %llu\n", seconds, kbps,
                static_cast<unsigned long long>(link.queue_dropped), static_cast<unsigned long long>(link.sent), static_cast<unsigned long long>(s.congestion_events), s.rtt_ms,
                static_cast<unsigned long long>(s.cwnd_bytes));
    check(delivered == kMessages, "the transfer completes");
    check(kbps > 700, "goodput above 70 percent of the bottleneck");
    check(link.queue_dropped * 20 < link.sent, "the controller keeps queue overflow under 5 percent");
    check(s.congestion_events > 0 && s.rtt_ms < 400, "losses reduce the window and the queue delay stays bounded");

    World w2(2);
    Lossy r(w2, 1, profile("d21"), 22);
    check(r.connect(1), "connects through 2 percent loss");
    const std::int64_t t0 = w2.now;
    queued = delivered = 0;
    while (delivered < 32 && w2.now - t0 < 60'000 * kMs) {
        if (queued < 32 && r.client.send(2, numbered(queued, 16 * 1024)) == SendResult::Queued) ++queued;
        w2.step(kMs, r.client);
        Event e;
        std::uint32_t index = 0;
        while (w2.server->poll(e))
            if (e.kind == Event::Kind::Message && intact(e.data, index)) ++delivered;
    }
    const double lossy_seconds = static_cast<double>(w2.now - t0) / 1e9;
    std::printf("congestion: 512 KiB through 100 ms RTT and 2 %% loss in %.2f s, cwnd %llu, congestion events %llu\n", lossy_seconds,
                static_cast<unsigned long long>(r.client.connection_stats().cwnd_bytes), static_cast<unsigned long long>(r.client.connection_stats().congestion_events));
    check(delivered == 32 && lossy_seconds < 20, "random loss slows the transfer but does not stall it");
}

// The fuzz run: malformed and adversarial packets never crash, never allocate without bound, never reach the application.
JAGE_TEST(fuzz, packets) {
    jage::core::Rng rng = jage::core::Rng::stream(5, "net.fuzz");
    const std::uint64_t n = iterations(200'000);
    Config cfg;
    const std::uint64_t bound = receive_bound(cfg);

    // the frame parser behind decryption, fed directly
    {
        Session s(cfg, 0);
        std::array<std::uint8_t, kMaxPlaintext> buf{};
        Control ctl;
        std::uint64_t max_buffered = 0;
        for (std::uint64_t i = 0; i < n * 5; ++i) {
            std::size_t len = 0;
            if (rng.chance(0.3)) {
                len = static_cast<std::size_t>(rng.below(buf.size() + 1));
                for (std::size_t k = 0; k < len; ++k) buf[k] = static_cast<std::uint8_t>(rng.next_u32());
            } else {
                len = random_frames(rng, buf);
            }
            (void)s.read(i, std::span<const std::uint8_t>(buf.data(), len), static_cast<std::int64_t>(i) * 1000, ctl);
            if (i % 64 == 0) {
                std::uint8_t channel = 0;
                std::span<const std::uint8_t> data;
                while (s.poll(channel, data)) {}
                max_buffered = std::max<std::uint64_t>(max_buffered, s.stats(0).receive_buffered_bytes);
            }
        }
        std::printf("fuzz: %llu frame sets into a session, peak buffered %llu bytes (bound %llu), violations %llu\n", static_cast<unsigned long long>(n * 5),
                    static_cast<unsigned long long>(max_buffered), static_cast<unsigned long long>(bound), static_cast<unsigned long long>(s.violations()));
        check(max_buffered <= bound, "the session's receive buffers stay inside the configured bound");
    }

    World w(8);
    LoopbackLink good_base(w.hub, 100);
    TapLink good(good_base);
    Client client(good, w.config);
    check(connect(w, client, 1), "the honest client connects");
    std::uint64_t honest_messages = 0, foreign_events = 0, honest_sent = 0;
    std::vector<LoopbackLink*> attackers;
    std::vector<std::unique_ptr<LoopbackLink>> owned;
    for (std::uint64_t i = 0; i < 16; ++i) {
        owned.push_back(std::make_unique<LoopbackLink>(w.hub, 1000 + i));
        attackers.push_back(owned.back().get());
    }
    const auto token = w.token(77);
    std::array<std::uint8_t, kMaxDatagram> d{};
    auto drain = [&] {
        Event e;
        std::uint32_t index = 0;
        while (w.server->poll(e)) {
            if (e.client_id == 1 && e.kind == Event::Kind::Message && intact(e.data, index)) ++honest_messages;
            else if (e.client_id != 1) ++foreign_events;
        }
        while (client.poll(e)) {}
        Address from;
        std::array<std::uint8_t, 1500> sink{};
        for (LoopbackLink* a : attackers)
            while (a->receive(from, sink) > 0) {}
    };
    for (std::uint64_t i = 0; i < n; ++i) {
        LoopbackLink& a = *attackers[i % attackers.size()];
        if (i % 4096 == 0) a.rebind(1000 + rng.below(1u << 20));
        std::size_t len = 0;
        switch (rng.below(5)) {
            case 0:
                len = static_cast<std::size_t>(rng.below(kMaxDatagram + 1));
                for (std::size_t k = 0; k < len; ++k) d[k] = static_cast<std::uint8_t>(rng.next_u32());
                break;
            case 1: {
                const Bytes& src = good.sent[static_cast<std::size_t>(rng.below(good.sent.size()))];
                len = src.size();
                std::memcpy(d.data(), src.data(), len);
                for (std::uint64_t k = 0, flips = 1 + rng.below(4); k < flips; ++k) d[static_cast<std::size_t>(rng.below(len))] ^= static_cast<std::uint8_t>(1u << rng.below(8));
                if (rng.chance(0.2)) len = static_cast<std::size_t>(rng.below(len + 1));
                break;
            }
            case 2: {
                ConnectToken t;
                (void)parse_connect_token(token, t);
                wire::Writer wr(d);
                wr.u8(0);
                wr.bytes(kProtocolVersion);
                wr.u64(rng.chance(0.9) ? w.config.protocol_id : rng.next_u64());
                wr.u64(t.expire_unix + (rng.chance(0.5) ? 0 : rng.below(100)));
                wr.u8(static_cast<std::uint8_t>(rng.below(3)));
                wr.bytes(t.nonce);
                wr.bytes(t.sealed);
                len = wr.size();
                d[static_cast<std::size_t>(1 + kVersionBytes + 17 + 12 + rng.below(kSealedPrivateBytes))] ^= 1;
                break;
            }
            case 3: {
                std::array<std::uint8_t, 400> plain{};
                const std::size_t pl = random_frames(rng, plain);
                const auto type = static_cast<PacketType>(1 + rng.below(4));
                const std::uint32_t connection = rng.next_u32();
                const std::uint64_t seq = rng.next_u64() >> rng.below(64);
                const auto seal_key = test_key(static_cast<std::uint8_t>(rng.below(255)));
                len = seal_packet(type, connection, seq, seal_key, w.config.protocol_id, std::span<const std::uint8_t>(plain.data(), pl), d);
                break;
            }
            default:
                len = kMaxDatagram;
                d[0] = 0x0f;
                for (std::size_t k = 1; k < len; ++k) d[k] = static_cast<std::uint8_t>(rng.next_u32());
                break;
        }
        (void)a.send(Address::local(1), std::span<const std::uint8_t>(d.data(), len));
        if (rng.chance(0.3)) {
            Bytes junk(static_cast<std::size_t>(rng.below(kMaxDatagram)));
            for (auto& b : junk) b = static_cast<std::uint8_t>(rng.next_u32());
            good.injected.emplace_back(Address::local(1), std::move(junk));
        }
        if (i % 256 == 0) {
            if (client.send(0, numbered(static_cast<std::uint32_t>(honest_sent), 64)) == SendResult::Queued) ++honest_sent;
            w.step(kMs, client);
            drain();
        }
    }
    for (int i = 0; i < 2000 && honest_messages < honest_sent; ++i) {
        w.step(kMs, client);
        drain();
    }
    const ServerStats& st = w.server->stats();
    std::printf("fuzz: %llu unauthenticated datagrams, dropped %llu (malformed %llu, token %llu, expired %llu, replay %llu, decrypt %llu, rate %llu, unknown %llu)\n",
                static_cast<unsigned long long>(n), static_cast<unsigned long long>(st.packets_dropped), static_cast<unsigned long long>(st.dropped_malformed),
                static_cast<unsigned long long>(st.dropped_token), static_cast<unsigned long long>(st.dropped_expired), static_cast<unsigned long long>(st.dropped_replay),
                static_cast<unsigned long long>(st.dropped_decrypt), static_cast<unsigned long long>(st.dropped_rate), static_cast<unsigned long long>(st.dropped_unknown));
    check(foreign_events == 0 && w.server->client_count() == 1, "no packet without a valid token reaches the application");
    check(client.state() == ClientState::Connected && honest_messages == honest_sent, "the honest client is unaffected");
    check(st.pending_handshakes <= 1024 && st.token_history <= 4 * (8 + 1024), "handshake tables stay bounded");

    // an authenticated adversary: valid keys, hostile frames
    LoopbackLink mallory_link(w.hub, 900);
    TapLink mallory_tap(mallory_link);
    std::uint64_t reconnects = 0, crafted = 0, peak = 0;
    ConnectToken mt;
    std::uint64_t seq = 1ull << 60;  // above the client's random start, so the replay window takes it
    for (std::uint64_t round = 0; crafted < n / 2 && round < 10'000; ++round) {
        Client mallory(mallory_tap, w.config);
        mallory_tap.received.clear();
        const auto mtoken = w.token(500 + round);
        check(parse_connect_token(mtoken, mt), "token");
        if (!mallory.connect(mtoken, w.now)) break;
        for (int i = 0; i < 100 && mallory.state() != ClientState::Connected; ++i) w.step(kMs, mallory, client);
        if (mallory.state() != ClientState::Connected) continue;
        ++reconnects;
        ClientIndex slot = 0;
        for (ClientIndex k = 0; k < w.server->max_clients(); ++k)
            if (w.server->client_id(k) == 500 + round) slot = k;
        Key session{};
        check(session_c2s(mallory_tap, mt, session), "the adversary knows its session key");
        while (w.server->connected(slot) && crafted < n / 2) {
            for (int k = 0; k < 64; ++k, ++crafted) {
                std::array<std::uint8_t, kMaxPlaintext> plain{};
                const std::size_t pl = random_frames(rng, plain, true);
                const std::size_t len = seal_packet(PacketType::Payload, 0, seq++, session, w.config.protocol_id, std::span<const std::uint8_t>(plain.data(), pl), d);
                (void)mallory_link.send(Address::local(1), std::span<const std::uint8_t>(d.data(), len));
            }
            w.step(kMs, client);
            peak = std::max<std::uint64_t>(peak, w.server->connection_stats(slot).receive_buffered_bytes);
            drain();
            Address from;
            std::array<std::uint8_t, 1500> sink{};
            while (mallory_link.receive(from, sink) > 0) {}
        }
    }
    std::printf("fuzz: %llu authenticated hostile packets over %llu connections, peak buffered %llu bytes (bound %llu)\n", static_cast<unsigned long long>(crafted),
                static_cast<unsigned long long>(reconnects), static_cast<unsigned long long>(peak), static_cast<unsigned long long>(bound));
    check(crafted >= n / 2 && peak <= bound, "authenticated hostile frames stay inside the receive bound");
    check(client.state() == ClientState::Connected, "the honest client survives the adversary");
}

// Every named simulator profile: all three channels keep their contract both ways (the loss simulator acceptance).
JAGE_TEST(profiles, all_channels) {
    {
        LoopbackHub hub;
        LoopbackLink a(hub, 1), b(hub, 2);
        std::int64_t now = 0;
        SimProfile p = profile("d21");
        p.duplicate = 0.05;
        p.reorder = 0.05;
        SimulatedLink sim(a, p, SimProfile{}, 3, [&now] { return now; });
        std::array<std::uint8_t, 64> m{};
        std::uint64_t received = 0;
        std::int64_t first = -1;
        for (int i = 0; i < 20'000; ++i) {
            (void)sim.send(Address::local(2), m);
            now += kMs / 4;
            sim.flush();
            Address from;
            std::array<std::uint8_t, 1500> buf{};
            while (b.receive(from, buf) > 0) {
                ++received;
                if (first < 0) first = now;
            }
        }
        const SimStats s = sim.outgoing_stats();
        const double loss = static_cast<double>(s.lost) / static_cast<double>(s.sent);
        check(loss > 0.015 && loss < 0.025, "the loss rate matches the profile");
        check(s.duplicated > 800 && s.duplicated < 1200 && s.reordered > 800, "duplication and reordering match the profile");
        check(first >= 50 * kMs && first < 51 * kMs, "the first datagram arrives after the profile's latency");
        check(received > 0, "datagrams arrive");
    }
    for (std::string_view name : sim_profile_names()) {
        SimulationRun run;
        run.profile = profile(name);
        run.clients = 2;
        run.seconds = 8;
        run.rate = 30;
        const SimulationReport r = run_simulation(run);
        std::printf("profiles: %-10.*s %s rtt %6.1f ms loss %5.2f %% resent %5llu up %llu/%llu/%llu down %llu/%llu/%llu of %llu/%llu/%llu\n", static_cast<int>(name.size()), name.data(),
                    r.ok ? "ok" : "FAILED", r.rtt_ms, r.packet_loss * 100, static_cast<unsigned long long>(r.messages_resent), static_cast<unsigned long long>(r.up[0].delivered),
                    static_cast<unsigned long long>(r.up[1].delivered), static_cast<unsigned long long>(r.up[2].delivered), static_cast<unsigned long long>(r.down[0].delivered),
                    static_cast<unsigned long long>(r.down[1].delivered), static_cast<unsigned long long>(r.down[2].delivered), static_cast<unsigned long long>(r.up[0].sent),
                    static_cast<unsigned long long>(r.up[1].sent), static_cast<unsigned long long>(r.up[2].sent));
        check(r.ok, "every channel keeps its contract under the profile");
        if (name != "hostile") check(r.up[1].delivered * 10 >= r.up[1].sent * 8 && r.down[1].delivered * 10 >= r.down[1].sent * 8, "snapshots: four in five arrive");
    }
}

// A path whose round trip outlasts the client's challenge patience still connects: the welcome arrives while the client waits for it.
JAGE_TEST(handshake, slow_round_trip) {
    for (const double one_way_ms : {100.0, 450.0, 600.0, 1500.0}) {
        World w(2);
        SimProfile p;
        p.latency_ms = one_way_ms;
        Lossy l(w, 1, p, 5);
        const std::int64_t start = w.now;
        check(l.client.connect(w.token(1, 60, 30), w.now), "the token parses");
        while (l.client.state() != ClientState::Connected && l.client.state() != ClientState::Disconnected && w.now - start < 30'000 * kMs) w.step(kMs, l.client);
        std::printf("handshake: %.0f ms one way, %s after %lld ms\n", one_way_ms, l.client.state() == ClientState::Connected ? "connected" : "not connected", static_cast<long long>((w.now - start) / kMs));
        check(l.client.state() == ClientState::Connected, "the client connects over a round trip of any length inside the token's timeout");
    }
}

namespace {

// Drops the client's responses to a challenge until `until`: the server keeps its challenge and answers every request with it.
struct DropResponses final : Link {
    Link& inner;
    const std::int64_t& now;
    std::int64_t until;
    std::uint32_t dropped = 0;
    DropResponses(Link& l, const std::int64_t& clock, std::int64_t end) : inner(l), now(clock), until(end) {}
    bool send(const Address& to, std::span<const std::uint8_t> d) override {
        Header h;
        if (now < until && parse_header(d, h) && h.type == PacketType::Response) {
            ++dropped;
            return true;
        }
        return inner.send(to, d);
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override { return inner.receive(from, out); }
    [[nodiscard]] Address local_address() const override { return inner.local_address(); }
};

}  // namespace

// Responses that never arrive while the client waits are answered again when the server repeats the challenge, not ignored.
JAGE_TEST(handshake, lost_responses) {
    World w(2);
    LoopbackLink base(w.hub, 100);
    DropResponses gate(base, w.now, w.now + 2500 * kMs);
    Client c(gate, w.config);
    check(c.connect(w.token(1, 60, 30), w.now), "the token parses");
    const std::int64_t start = w.now;
    while (c.state() != ClientState::Connected && c.state() != ClientState::Disconnected && w.now - start < 20'000 * kMs) w.step(kMs, c);
    std::printf("handshake: %u responses lost, %s after %lld ms\n", gate.dropped, c.state() == ClientState::Connected ? "connected" : "not connected", static_cast<long long>((w.now - start) / kMs));
    check(gate.dropped >= 20 && c.state() == ClientState::Connected, "the client connects once its responses get through");
}

namespace {

// Passes the first challenge the client receives and drops the copies the server sends for each repeated request.
struct FirstChallengeOnly final : Link {
    Link& inner;
    bool seen = false;
    std::uint32_t dropped = 0;
    explicit FirstChallengeOnly(Link& l) : inner(l) {}
    bool send(const Address& to, std::span<const std::uint8_t> d) override { return inner.send(to, d); }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        for (;;) {
            const std::ptrdiff_t n = inner.receive(from, out);
            Header h;
            if (n <= 0 || !parse_header(out.first(static_cast<std::size_t>(n)), h) || h.type != PacketType::Challenge) return n;
            if (!seen) {
                seen = true;
                return n;
            }
            ++dropped;
        }
    }
    [[nodiscard]] Address local_address() const override { return inner.local_address(); }
};

}  // namespace

// The welcome of a server that answered the client's response is accepted after the client started over with its request.
JAGE_TEST(handshake, welcome_after_starting_over) {
    World w(2);
    LoopbackLink base(w.hub, 100);
    SimProfile p;
    p.latency_ms = 600;
    SimulatedLink sim(base, p, p, 5, [&w] { return w.now; });
    FirstChallengeOnly once(sim);
    Client c(once, w.config);
    check(c.connect(w.token(1, 60, 30), w.now), "the token parses");
    const std::int64_t start = w.now;
    while (c.state() != ClientState::Connected && c.state() != ClientState::Disconnected && w.now - start < 20'000 * kMs) w.step(kMs, c);
    std::printf("handshake: %u challenge copies dropped, %s after %lld ms\n", once.dropped, c.state() == ClientState::Connected ? "connected" : "not connected", static_cast<long long>((w.now - start) / kMs));
    check(once.dropped >= 5 && c.state() == ClientState::Connected, "the client connects although the welcome came after its second second");
}

namespace {

// Reseals the first challenge above every sequence a server starts at and records the sequences after it.
struct RaiseFirstChallenge final : Link {
    static constexpr std::uint64_t kHigh = std::uint64_t{1} << 60;
    Link& inner;
    Key key;
    std::uint64_t protocol_id;
    bool raised = false;
    std::vector<std::uint64_t> later;
    std::array<std::uint8_t, kMaxDatagram> plain{};
    RaiseFirstChallenge(Link& l, const Key& k, std::uint64_t protocol) : inner(l), key(k), protocol_id(protocol) {}
    bool send(const Address& to, std::span<const std::uint8_t> d) override { return inner.send(to, d); }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        const std::ptrdiff_t n = inner.receive(from, out);
        Header h;
        if (n <= 0 || !parse_header(out.first(static_cast<std::size_t>(n)), h) || h.type != PacketType::Challenge) return n;
        if (raised) {
            later.push_back(h.seq);
            return n;
        }
        raised = true;
        const std::ptrdiff_t m = open_packet(h, out.first(static_cast<std::size_t>(n)), key, protocol_id, plain);
        if (m < 0) return n;
        std::array<std::uint8_t, kMaxDatagram> sealed{};
        const std::size_t k = seal_packet(PacketType::Challenge, h.connection_id, kHigh, key, protocol_id, std::span<const std::uint8_t>(plain.data(), static_cast<std::size_t>(m)), sealed);
        if (k == 0 || k > out.size()) return n;
        std::copy_n(sealed.begin(), k, out.begin());
        return static_cast<std::ptrdiff_t>(k);
    }
    [[nodiscard]] Address local_address() const override { return inner.local_address(); }
};

}  // namespace

// A client whose process stalled past the server's pending entry connects to the new entry, whose sequence starts lower.
JAGE_TEST(handshake, challenge_of_a_renewed_pending_entry) {
    World w(2);
    const auto token = w.token(10, 60, 2);
    ConnectToken t;
    check(parse_connect_token(token, t), "the token parses");
    LoopbackLink base(w.hub, 100);
    RaiseFirstChallenge raise(base, t.server_to_client, w.config.protocol_id);
    Client c(raise, w.config);
    check(c.connect(token, w.now), "the client connects with the token");
    w.step(kMs, c);
    for (int i = 0; i < 2500; ++i) w.step(kMs);
    const std::int64_t start = w.now;
    while (c.state() != ClientState::Connected && c.state() != ClientState::Disconnected && w.now - start < 10'000 * kMs) w.step(kMs, c);
    const bool lower = !raise.later.empty() && raise.later.front() < RaiseFirstChallenge::kHigh;
    std::printf("handshake: first challenge resealed at 2^60, %zu of the renewed entry below it, %s after %lld ms\n", raise.later.size(),
                c.state() == ClientState::Connected ? "connected" : "not connected", static_cast<long long>((w.now - start) / kMs));
    check(raise.raised && lower, "the renewed entry's challenges start below the first one");
    check(c.state() == ClientState::Connected, "the client connects to the renewed entry");
}

JAGE_TEST(fuzz, disconnect_frame_length) {
    Session s(Config{}, 0);
    std::array<std::uint8_t, 5> frame{static_cast<std::uint8_t>(FrameType::Disconnect), static_cast<std::uint8_t>(DisconnectReason::Requested), 0x34, 0x12, 0xff};
    for (std::size_t n = 1; n < 4; ++n) {
        Control control;
        check(!s.read(n, std::span(frame).first(n), 0, control) && !control.disconnect, "a truncated disconnect has no effect");
    }
    Control control;
    check(s.read(4, std::span(frame).first(4), 0, control) && control.disconnect && control.game_code == 0x1234, "the complete disconnect is accepted");
    control = {};
    check(!s.read(5, frame, 0, control) && !control.disconnect, "a malformed suffix cancels the disconnect too");
}
