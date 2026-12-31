#include <deque>
#include <memory>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/net/host.hpp"
#include "jage/net/simulator.hpp"
#include "jage/platform/time.hpp"
#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::int64_t kMs = 1'000'000;
constexpr std::size_t kHeader = 13;

std::size_t message_size(std::uint32_t seq, std::uint32_t max_bytes) noexcept {
    return kHeader + (std::uint64_t{seq} * 733u) % (std::max<std::uint32_t>(max_bytes, kHeader + 1) - kHeader);
}

std::uint8_t pattern(std::uint32_t seq, std::uint32_t client, std::uint8_t channel, std::size_t i) noexcept {
    return static_cast<std::uint8_t>(seq * 131u + client * 31u + channel * 7u + i);
}

void make_message(std::vector<std::uint8_t>& out, std::uint32_t seq, std::uint32_t client, std::uint8_t channel, std::size_t size) {
    out.resize(size);
    wire::Writer w(out);
    w.u32(seq);
    w.u32(client);
    w.u8(channel);
    w.u32(static_cast<std::uint32_t>(size));
    for (std::size_t i = kHeader; i < size; ++i) out[i] = pattern(seq, client, channel, i);
}

bool read_message(std::span<const std::uint8_t> m, std::uint32_t& seq, std::uint32_t& client, std::uint8_t& channel) {
    wire::Reader r(m);
    std::uint32_t size = 0;
    if (!r.u32(seq) || !r.u32(client) || !r.u8(channel) || !r.u32(size) || size != m.size()) return false;
    for (std::size_t i = kHeader; i < m.size(); ++i)
        if (m[i] != pattern(seq, client, channel, i)) return false;
    return true;
}

struct Tracker {
    std::vector<std::uint8_t> seen;
    std::uint32_t next = 0, last = 0;
    bool any = false;
    ChannelReport r;

    void receive(ChannelKind kind, std::uint32_t seq) {
        if (seq >= seen.size()) seen.resize(static_cast<std::size_t>(seq) + 1024, 0);
        if (seen[seq] != 0) {
            ++r.duplicates;
            return;
        }
        seen[seq] = 1;
        ++r.delivered;
        if (kind == ChannelKind::ReliableOrdered && seq != next) ++r.out_of_order;
        if (kind == ChannelKind::UnreliableSequenced && any && seq <= last) ++r.out_of_order;
        if (kind == ChannelKind::ReliableUnordered && any && seq < last) ++r.out_of_order;
        next = seq + 1;
        last = any ? std::max(last, seq) : seq;
        any = true;
    }
};

void judge(ChannelReport& r, ChannelKind kind) {
    if (kind == ChannelKind::UnreliableSequenced) r.ok = r.duplicates == 0 && r.out_of_order == 0 && r.corrupt == 0 && r.delivered <= r.sent && (r.sent == 0 || r.delivered > 0);
    else if (kind == ChannelKind::ReliableOrdered) r.ok = r.delivered == r.sent && r.duplicates == 0 && r.out_of_order == 0 && r.corrupt == 0;
    else r.ok = r.delivered == r.sent && r.duplicates == 0 && r.corrupt == 0;
}

void add(ChannelReport& into, const ChannelReport& r) {
    into.sent += r.sent;
    into.delivered += r.delivered;
    into.duplicates += r.duplicates;
    into.out_of_order += r.out_of_order;
    into.corrupt += r.corrupt;
}

}  // namespace

SimulationReport run_simulation(const SimulationRun& run) {
    JAGE_PROFILE_ZONE("net.simulate", "net");
    Config config;
    config.bandwidth_kbps = run.bandwidth_kbps;
    for (ChannelConfig& c : config.channels) c.max_message_bytes = std::max<std::uint32_t>(c.max_message_bytes, 4 * run.max_bytes);
    LoopbackHub hub;
    const std::uint64_t owner = 100;
    RelayLink listener(owner);
    LoopbackLink loopback(hub, owner);
    Link& route = run.steam ? static_cast<Link&>(listener) : static_cast<Link&>(loopback);
    const auto address = route.local_address();
    ServerConfig sc;
    sc.transport = config;
    sc.max_clients = run.clients + 1;
    sc.connects_per_second = 1000;
    sc.public_addresses = {address};
    Key key{};
    random_bytes(key);
    sc.token_keys = {{0, key}};
    Server server(sc);
    server.add_link(route);
    std::int64_t now = 1000 * kMs;
    struct Peer {
        std::unique_ptr<Link> base;
        RelayLink* relay = nullptr;
        std::unique_ptr<SimulatedLink> sim;
        std::unique_ptr<Client> client;
        std::array<std::uint32_t, 3> next_seq{};
        std::array<std::int64_t, 3> next_send{};
        std::array<Tracker, 3> up, down;
        std::array<std::deque<std::vector<std::uint8_t>>, 3> echo;  // reliable echoes the server's full queue refused
    };
    std::vector<Peer> peers(run.clients);
    std::vector<std::int64_t> slot_to_peer(run.clients + 1, -1);
    for (std::uint32_t i = 0; i < run.clients; ++i) {
        Peer& p = peers[i];
        if (run.steam) {
            auto relay = std::make_unique<RelayLink>(i + 1);
            if (!relay->admit(owner) || !listener.admit(i + 1)) return {};
            p.relay = relay.get();
            p.base = std::move(relay);
        } else p.base = std::make_unique<LoopbackLink>(hub, i + 1);
        p.sim = std::make_unique<SimulatedLink>(*p.base, run.profile, run.profile, run.seed * 1000 + i, [&now] { return now; });
        p.client = std::make_unique<Client>(*p.sim, config);
        TokenRequest request;
        request.client_id = i + 1;
        request.protocol_id = config.protocol_id;
        request.now_unix = static_cast<std::uint64_t>(platform::wall_ns() / 1'000'000'000);
        request.servers = {&address, 1};
        std::array<std::uint8_t, kConnectTokenBytes> grant{};
        if (!issue_connect_token(key, request, grant) || !p.client->connect(grant, now)) return {};
    }
    const std::int64_t start = now, stop_sending = now + static_cast<std::int64_t>(run.seconds * 1000) * kMs;
    const std::int64_t deadline = stop_sending + static_cast<std::int64_t>(run.drain_seconds * 1000) * kMs;
    const std::int64_t interval = std::max<std::int64_t>(1, 1000 / std::max<std::uint32_t>(run.rate, 1)) * kMs;
    std::array<std::uint8_t, kMaxDatagram> packet{};
    std::uint64_t target = 0;
    std::vector<std::uint8_t> buffer;
    SimulationReport report;
    auto done = [&] {
        for (const Peer& p : peers) {
            if (p.client->state() != ClientState::Connected) return false;
            for (std::size_t c : {std::size_t{0}, std::size_t{2}}) {
                if (p.up[c].r.delivered < p.up[c].r.sent || p.down[c].r.delivered < p.down[c].r.sent || !p.echo[c].empty()) return false;
            }
        }
        return true;
    };
    while (now < deadline) {
        now += kMs;
        for (Peer& p : peers) p.client->update(now);
        if (run.steam) {
            for (Peer& p : peers)
                while (const auto n = p.relay->take(target, packet))
                    if (target != owner || !listener.feed(p.relay->local_address().local_id(), {packet.data(), n})) return {};
        }
        server.update(now);
        if (run.steam) {
            while (const auto n = listener.take(target, packet))
                if (target == 0 || target > peers.size() || !peers[static_cast<std::size_t>(target - 1)].relay->feed(owner, {packet.data(), n})) return {};
        }
        Event e;
        while (server.poll(e)) {
            if (e.kind == Event::Kind::Connected) {
                slot_to_peer[e.client] = static_cast<std::int64_t>(e.client_id - 1);
                continue;
            }
            if (e.kind != Event::Kind::Message || e.channel > 2 || slot_to_peer[e.client] < 0) continue;
            Peer& p = peers[static_cast<std::size_t>(slot_to_peer[e.client])];
            std::uint32_t seq = 0, client = 0;
            std::uint8_t channel = 0;
            if (!read_message(e.data, seq, client, channel) || channel != e.channel) {
                ++p.up[e.channel].r.corrupt;
                continue;
            }
            p.up[e.channel].receive(config.channels[e.channel].kind, seq);
            const SendResult s = server.send(e.client, e.channel, e.data);
            if (s == SendResult::Queued) ++p.down[e.channel].r.sent;
            else if (config.channels[e.channel].kind != ChannelKind::UnreliableSequenced) p.echo[e.channel].emplace_back(e.data.begin(), e.data.end());
        }
        for (std::size_t i = 0; i < peers.size(); ++i) {
            Peer& p = peers[i];
            for (std::uint8_t c = 0; c < 3; ++c) {
                while (!p.echo[c].empty()) {
                    ClientIndex slot = 0;
                    for (ClientIndex k = 0; k < slot_to_peer.size(); ++k) if (slot_to_peer[k] == static_cast<std::int64_t>(i)) slot = k;
                    if (server.send(slot, c, p.echo[c].front()) != SendResult::Queued) break;
                    ++p.down[c].r.sent;
                    p.echo[c].pop_front();
                }
            }
            while (p.client->poll(e)) {
                if (e.kind != Event::Kind::Message || e.channel > 2) continue;
                std::uint32_t seq = 0, client = 0;
                std::uint8_t channel = 0;
                if (!read_message(e.data, seq, client, channel) || channel != e.channel || client != i) {
                    ++p.down[e.channel].r.corrupt;
                    continue;
                }
                p.down[e.channel].receive(config.channels[e.channel].kind, seq);
            }
            if (p.client->state() != ClientState::Connected || now >= stop_sending) continue;
            for (std::uint8_t c = 0; c < 3; ++c) {
                if (now < p.next_send[c]) continue;
                const std::uint32_t bound = c == 0 ? std::min<std::uint32_t>(run.max_bytes, 600) : c == 1 ? run.max_bytes : 4 * run.max_bytes;
                make_message(buffer, p.next_seq[c], static_cast<std::uint32_t>(i), c, message_size(p.next_seq[c], bound));
                if (p.client->send(c, buffer) != SendResult::Queued) continue;
                ++p.next_seq[c];
                ++p.up[c].r.sent;
                p.next_send[c] = now + (c == 2 ? 10 * interval : interval);
            }
        }
        if (now >= stop_sending && done()) break;
    }
    report.connected = true;
    report.seconds = static_cast<double>(now - start) / 1e9;
    double rtt = 0;
    for (Peer& p : peers) {
        report.connected = report.connected && p.client->state() == ClientState::Connected;
        for (std::size_t c = 0; c < 3; ++c) {
            add(report.up[c], p.up[c].r);
            add(report.down[c], p.down[c].r);
        }
        const ConnectionStats s = p.client->connection_stats();
        rtt += s.rtt_ms;
        report.packets_sent += s.packets_sent;
        report.packets_lost += s.packets_lost;
        report.messages_resent += s.messages_resent;
        report.congestion_events += s.congestion_events;
        const SimStats o = p.sim->outgoing_stats(), in = p.sim->incoming_stats();
        report.link.sent += o.sent + in.sent;
        report.link.delivered += o.delivered + in.delivered;
        report.link.lost += o.lost + in.lost;
        report.link.burst_lost += o.burst_lost + in.burst_lost;
        report.link.duplicated += o.duplicated + in.duplicated;
        report.link.reordered += o.reordered + in.reordered;
        report.link.queue_dropped += o.queue_dropped + in.queue_dropped;
    }
    report.rtt_ms = peers.empty() ? 0 : rtt / static_cast<double>(peers.size());
    report.packet_loss = report.packets_sent != 0 ? static_cast<double>(report.packets_lost) / static_cast<double>(report.packets_sent) : 0;
    report.ok = report.connected;
    for (std::size_t c = 0; c < 3; ++c) {
        judge(report.up[c], config.channels[c].kind);
        judge(report.down[c], config.channels[c].kind);
        report.ok = report.ok && report.up[c].ok && report.down[c].ok;
    }
    return report;
}

}  // namespace jage::net
