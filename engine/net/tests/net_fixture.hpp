#pragma once
#include <array>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "packet.hpp"
#include "jage/net/simulator.hpp"
#include "jage/net/token.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

namespace jage::net::testing {

using Bytes = std::vector<std::uint8_t>;
constexpr std::int64_t kMs = 1'000'000;

inline std::uint64_t g_unix = 1'800'000'000;
inline std::uint64_t fake_unix() { return g_unix; }

inline Key test_key(std::uint8_t seed) {
    Key k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(seed * 31 + i);
    return k;
}

// Sends `count` datagrams without content to `to` and then `real`; false when a socket does not take one. They lie there when it returns.
inline bool send_behind_empty(platform::UdpSocket& s, const platform::SocketAddress& to, int count, std::span<const std::uint8_t> real) {
    bool taken = true;
    for (int i = 0; i < count; ++i) taken = s.send_to(to, real.first(0)) && taken;
    taken = s.send_to(to, real) && taken;
    platform::sleep_ns(50 * kMs);
    return taken;
}

// One loopback server on local:1 and a virtual clock; clients wrap their own loopback links.
struct World {
    LoopbackHub hub{1 << 16};
    LoopbackLink server_link{hub, 1};
    Key key = test_key(7);
    std::int64_t now = 1000 * kMs;
    std::unique_ptr<Server> server;
    Config config;

    explicit World(std::uint32_t max_clients = 4, Config c = {}, std::uint32_t away_seconds = kServerAwaySeconds) : config(std::move(c)) {
        ServerConfig sc;
        sc.away_seconds = away_seconds;
        sc.transport = config;
        sc.token_keys = {{0, key}};
        sc.public_addresses = {Address::local(1)};
        sc.max_clients = max_clients;
        sc.connects_per_second = 1000;
        sc.unix_seconds = &fake_unix;
        g_unix = 1'800'000'000;
        server = std::make_unique<Server>(std::move(sc));
        server->add_link(server_link);
    }

    std::array<std::uint8_t, kConnectTokenBytes> token(std::uint64_t client_id, std::uint32_t expire = 30, std::uint32_t timeout = 10, Key k = {}, Address server_address = Address::local(1)) const {
        std::array<std::uint8_t, kConnectTokenBytes> t{};
        TokenRequest r;
        r.protocol_id = config.protocol_id;
        r.client_id = client_id;
        r.now_unix = g_unix;
        r.expire_seconds = expire;
        r.timeout_seconds = timeout;
        r.servers = std::span<const Address>(&server_address, 1);
        r.user_data[0] = static_cast<std::uint8_t>(client_id);
        r.user_data[255] = 0xab;
        const Key& use = k == Key{} ? key : k;
        test::check(issue_connect_token(use, r, t), "issue_connect_token");
        return t;
    }

    template <class... Clients>
    void step(std::int64_t dt, Clients&... clients) {
        now += dt;
        (clients.update(now), ...);
        server->update(now);
    }
};

inline bool connect(World& w, Client& c, std::uint64_t client_id) {
    if (!c.connect(w.token(client_id), w.now)) return false;
    for (int i = 0; i < 200 && c.state() != ClientState::Connected; ++i) w.step(kMs, c);
    return c.state() == ClientState::Connected;
}

// Wraps a link: records what it sends and injects datagrams on receive.
struct TapLink final : Link {
    Link& inner;
    std::vector<Bytes> sent, received;
    std::deque<std::pair<Address, Bytes>> injected;
    explicit TapLink(Link& l) : inner(l) {}
    bool send(const Address& to, std::span<const std::uint8_t> d) override {
        if (sent.size() < 4096) sent.emplace_back(d.begin(), d.end());
        return inner.send(to, d);
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        if (!injected.empty()) {
            auto item = std::move(injected.front());
            injected.pop_front();
            if (item.second.size() > out.size()) return 0;
            std::copy_n(item.second.begin(), item.second.size(), out.begin());  // an empty packet has no data pointer
            from = item.first;
            return static_cast<std::ptrdiff_t>(item.second.size());
        }
        const std::ptrdiff_t n = inner.receive(from, out);
        if (n > 0 && received.size() < 4096) received.emplace_back(out.begin(), out.begin() + n);
        return n;
    }
    [[nodiscard]] Address local_address() const override { return inner.local_address(); }
};

// The client's session key of the last challenge a tapped client received (what an authenticated test peer signs with).
inline bool session_c2s(const TapLink& tap, const ConnectToken& t, Key& out) {
    bool found = false;
    for (const Bytes& d : tap.received) {
        Header h;
        std::array<std::uint8_t, kDatagramBuffer> plain{};
        if (!parse_header(d, h) || h.type != PacketType::Challenge || open_packet(h, d, t.server_to_client, t.protocol_id, plain) != 8) continue;
        std::uint64_t challenge = 0;
        std::memcpy(&challenge, plain.data(), 8);
        out = session_key(t.client_to_server, challenge);
        found = true;
    }
    return found;
}

inline Bytes numbered(std::uint32_t index, std::size_t size) {
    Bytes b(std::max<std::size_t>(size, 8));
    std::memcpy(b.data(), &index, 4);
    const auto n = static_cast<std::uint32_t>(b.size());
    std::memcpy(b.data() + 4, &n, 4);
    for (std::size_t i = 8; i < b.size(); ++i) b[i] = static_cast<std::uint8_t>(index * 7 + i);
    return b;
}

inline bool intact(std::span<const std::uint8_t> d, std::uint32_t& index) {
    if (d.size() < 8) return false;
    std::uint32_t n = 0;
    std::memcpy(&index, d.data(), 4);
    std::memcpy(&n, d.data() + 4, 4);
    if (n != d.size()) return false;
    for (std::size_t i = 8; i < d.size(); ++i)
        if (d[i] != static_cast<std::uint8_t>(index * 7 + i)) return false;
    return true;
}

// One client behind the simulator against the World's server, on the World's virtual time.
struct Lossy {
    World& w;
    LoopbackLink base;
    SimulatedLink sim;
    Client client;
    Lossy(World& world, std::uint64_t id, const SimProfile& p, std::uint64_t seed)
        : w(world), base(world.hub, 100 + id), sim(base, p, p, seed, [&world] { return world.now; }), client(sim, world.config) {}
    bool connect(std::uint64_t id) {
        if (!client.connect(w.token(id), w.now)) return false;
        for (int i = 0; i < 5000 && client.state() != ClientState::Connected && client.state() != ClientState::Disconnected; ++i) w.step(kMs, client);
        Event e;
        while (w.server->poll(e)) {}
        return client.state() == ClientState::Connected;
    }
};

struct Stream {
    std::vector<std::uint32_t> got;
    std::uint64_t corrupt = 0;
};

inline void collect(Server& server, Client& c, std::uint8_t channel, Stream& up, Stream& down) {
    Event e;
    std::uint32_t index = 0;
    while (server.poll(e))
        if (e.kind == Event::Kind::Message && e.channel == channel) {
            if (intact(e.data, index)) up.got.push_back(index);
            else ++up.corrupt;
        }
    while (c.poll(e))
        if (e.kind == Event::Kind::Message && e.channel == channel) {
            if (intact(e.data, index)) down.got.push_back(index);
            else ++down.corrupt;
        }
}

// Sends `count` numbered messages each way on `channel`, one per `pace`; reliable channels run until all arrived.
inline void exchange(World& w, Client& c, std::uint8_t channel, std::uint32_t count, std::size_t (*size_of)(std::uint32_t), Stream& up, Stream& down, std::int64_t pace = 0,
                     std::int64_t limit = 120'000 * kMs) {
    std::uint32_t sent_up = 0, sent_down = 0;
    const bool reliable = w.config.channels[channel].kind != ChannelKind::UnreliableSequenced;
    std::int64_t next = 0;
    const std::int64_t end = w.now + limit;
    while (w.now < end) {
        if (w.now >= next) {
            if (sent_up < count && c.send(channel, numbered(sent_up, size_of(sent_up))) == SendResult::Queued) ++sent_up;
            if (sent_down < count && w.server->send(c.client_index(), channel, numbered(sent_down, size_of(sent_down))) == SendResult::Queued) ++sent_down;
            next = w.now + pace;
        }
        w.step(kMs, c);
        collect(*w.server, c, channel, up, down);
        if (sent_up == count && sent_down == count && (!reliable || (up.got.size() >= count && down.got.size() >= count))) {
            for (int i = 0; !reliable && i < 1000; ++i) {
                w.step(kMs, c);
                collect(*w.server, c, channel, up, down);
            }
            break;
        }
    }
}

inline std::size_t mixed_size(std::uint32_t i) { return 8 + (i * 389u) % 3000; }

inline SimProfile profile(std::string_view name) {
    SimProfile p;
    test::check(sim_profile(name, p), "the profile exists");
    return p;
}

}  // namespace jage::net::testing
