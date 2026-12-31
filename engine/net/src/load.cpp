// `run_load`: a zone's traffic shape on real UDP sockets, the server measured on its own thread.
#include "jage/net/load.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <vector>

#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::net {
namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kConnectBudget = 30 * kSecond;
constexpr std::int64_t kDrain = kSecond;
constexpr std::size_t kThreadStack = std::size_t{1} << 20;
constexpr std::size_t kClientSocketBuffer = std::size_t{256} << 10;

enum Phase : int { Connecting, Running, Draining, Stopped };

// Counts what the server's socket carries; the transport's own path is unchanged.
class CountingLink final : public Link {
public:
    explicit CountingLink(Link& inner) : inner_(inner) {}
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override {
        bytes_out += datagram.size();
        ++packets_out;
        return inner_.send(to, datagram);
    }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override {
        const std::ptrdiff_t n = inner_.receive(from, out);
        if (n > 0) bytes_in += static_cast<std::uint64_t>(n), ++packets_in;
        return n;
    }
    [[nodiscard]] Address local_address() const override { return inner_.local_address(); }
    [[nodiscard]] platform::SendFailure send_failure() const override { return inner_.send_failure(); }
    [[nodiscard]] std::uint64_t passed_over() const noexcept override { return inner_.passed_over(); }
    std::uint64_t bytes_out = 0, bytes_in = 0, packets_out = 0, packets_in = 0;
private:
    Link& inner_;
};

struct State {
    const LoadRun* run = nullptr;
    Server* server = nullptr;
    CountingLink* counted = nullptr;
    std::vector<std::unique_ptr<UdpLink>> links;
    std::vector<std::unique_ptr<Client>> clients;
    std::vector<std::array<std::uint8_t, kConnectTokenBytes>> tokens;
    std::atomic<int> phase{Connecting};
    std::atomic<std::int64_t> connect_start{0};
    std::int64_t tick_ns = 0;
    // written by the server thread
    std::vector<std::int64_t> cpu;
    std::uint32_t connected = 0;
    double connect_ms = 0, measured_seconds = 0;
    std::uint64_t bytes_out = 0, bytes_in = 0, packets_out = 0, packets_in = 0, allocations = 0;
    std::uint64_t snapshots_sent = 0, inputs_received = 0, events_down_sent = 0, events_up_received = 0, server_disconnects = 0;
    std::uint64_t connect_dropped = 0;
    bool ran = false;
    std::string error;
    // written by the client thread
    std::uint64_t snapshots_received = 0, inputs_sent = 0, events_up_sent = 0, events_down_received = 0, client_disconnects = 0;
};

void pace(std::int64_t& next, std::int64_t tick) {
    next += tick;
    const std::int64_t wait = next - platform::monotonic_ns();
    if (wait > 0) platform::sleep_ns(wait);
    else if (wait < -tick) next = platform::monotonic_ns();  // late by a whole tick: no catch-up burst
}

void server_main(void* arg) {
    State& s = *static_cast<State*>(arg);
    const LoadRun& run = *s.run;
    Server& server = *s.server;
    const std::vector<std::uint8_t> snapshot(run.snapshot_bytes, 0x5a), event(run.event_bytes, 0xa5);
    const auto target = static_cast<std::size_t>(std::max(1.0, run.seconds * run.hz));
    s.cpu.reserve(target);
    const std::int64_t started = platform::monotonic_ns();
    std::int64_t next = started, measure_start = 0, drain_until = 0;
    std::uint64_t tick = 0, bytes_out = 0, bytes_in = 0, packets_out = 0, packets_in = 0, allocations = 0;
    while (true) {
        const std::int64_t cpu_before = platform::thread_cpu_ns();
        const std::int64_t now = platform::monotonic_ns();
        server.update(now);
        Event e;
        while (server.poll(e)) {
            if (e.kind == Event::Kind::Connected) ++s.connected;
            else if (e.kind == Event::Kind::Disconnected) ++s.server_disconnects;
            else if (e.kind == Event::Kind::Message && e.channel == 1) ++s.inputs_received;
            else if (e.kind == Event::Kind::Message && e.channel == 0) ++s.events_up_received;
        }
        const int phase = s.phase.load();
        if (phase == Connecting) {
            if (s.connected == run.clients) {
                s.connect_ms = static_cast<double>(now - s.connect_start.load()) / 1e6;
                measure_start = now;
                bytes_out = s.counted->bytes_out, bytes_in = s.counted->bytes_in, packets_out = s.counted->packets_out, packets_in = s.counted->packets_in;
                if (run.allocations != nullptr) allocations = run.allocations();
                s.connect_dropped = server.stats().packets_dropped;
                s.ran = true;
                s.phase = Running;
            } else if (now - started > kConnectBudget) {
                s.error = "not every client connected within 30 s";
                s.phase = Stopped;
                return;
            }
        } else if (phase == Running) {
            const bool with_event = run.event_every != 0 && tick % run.event_every == 0;
            for (ClientIndex i = 0; i < server.max_clients(); ++i) {
                if (!server.connected(i)) continue;
                if (server.send(i, 1, snapshot) == SendResult::Queued) ++s.snapshots_sent;
                if (with_event && server.send(i, 0, event) == SendResult::Queued) ++s.events_down_sent;
            }
            s.cpu.push_back(platform::thread_cpu_ns() - cpu_before);
            if (s.cpu.size() == target) {
                const std::int64_t end = platform::monotonic_ns();
                s.measured_seconds = static_cast<double>(end - measure_start) / 1e9;
                s.bytes_out = s.counted->bytes_out - bytes_out, s.bytes_in = s.counted->bytes_in - bytes_in;
                s.packets_out = s.counted->packets_out - packets_out, s.packets_in = s.counted->packets_in - packets_in;
                if (run.allocations != nullptr) s.allocations = run.allocations() - allocations;
                drain_until = end + kDrain;
                s.phase = Draining;
            }
        } else if (phase == Draining && now >= drain_until) {
            s.phase = Stopped;
            return;
        }
        ++tick;
        pace(next, s.tick_ns);
    }
}

void clients_main(void* arg) {
    State& s = *static_cast<State*>(arg);
    const LoadRun& run = *s.run;
    const std::vector<std::uint8_t> input(run.input_bytes, 0x3c), event(run.event_bytes, 0xc3);
    const std::int64_t start = platform::monotonic_ns();
    s.connect_start = start;
    for (std::size_t i = 0; i < s.clients.size(); ++i) (void)s.clients[i]->connect(s.tokens[i], start);
    std::int64_t next = start;
    std::uint64_t tick = 0;
    while (s.phase.load() != Stopped) {
        const bool sending = s.phase.load() == Running;
        const bool with_event = run.event_every != 0 && tick % run.event_every == 0;
        const std::int64_t now = platform::monotonic_ns();
        for (const auto& c : s.clients) {
            if (sending && c->state() == ClientState::Connected) {
                if (c->send(1, input) == SendResult::Queued) ++s.inputs_sent;
                if (with_event && c->send(0, event) == SendResult::Queued) ++s.events_up_sent;
            }
            c->update(now);
            Event e;
            while (c->poll(e)) {
                if (e.kind == Event::Kind::Disconnected) ++s.client_disconnects;
                else if (e.kind == Event::Kind::Message && e.channel == 1) ++s.snapshots_received;
                else if (e.kind == Event::Kind::Message && e.channel == 0) ++s.events_down_received;
            }
        }
        ++tick;
        pace(next, s.tick_ns);
    }
}

double percentile(std::vector<std::int64_t> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return static_cast<double>(v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size())))]);
}

}  // namespace

LoadReport run_load(const LoadRun& run) {
    LoadReport r;
    r.clients = run.clients;
    r.hz = run.hz;
    if (run.clients == 0 || run.hz == 0 || run.seconds <= 0) {
        r.error = "the load needs clients, a rate and seconds";
        return r;
    }
    r.tick_budget_us = 1e6 / run.hz;
    Address loopback = Address::ipv4(127, 0, 0, 1, 0);
    if (run.ipv6) {
        loopback = Address{};
        loopback.kind = Address::Kind::IPv6;
        loopback.bytes[15] = 1;
    }
    UdpLink udp;
    if (!udp.open(loopback)) {
        r.error = "the server socket does not open";
        return r;
    }
    CountingLink counted(udp);
    Key key{};
    random_bytes(key);
    ServerConfig sc;
    sc.transport.bandwidth_kbps = run.bandwidth_kbps;
    sc.token_keys = {{0, key}};
    sc.public_addresses = {udp.local_address()};
    sc.max_clients = run.clients;
    sc.connects_per_second = std::max<std::uint32_t>(run.clients, 4);  // every client shares the loopback address
    sc.max_pending = std::max<std::uint32_t>(run.clients, 1024);
    Server server(std::move(sc));
    server.add_link(counted);

    State s;
    s.run = &run;
    s.server = &server;
    s.counted = &counted;
    s.tick_ns = kSecond / run.hz;
    const Address server_address = udp.local_address();
    const auto unix_now = static_cast<std::uint64_t>(platform::wall_ns() / kSecond);
    for (std::uint32_t i = 0; i < run.clients; ++i) {
        auto link = std::make_unique<UdpLink>();
        if (!link->open(loopback, kClientSocketBuffer)) {
            r.error = "the socket of client " + std::to_string(i) + " does not open (the process's descriptor limit?)";
            return r;
        }
        TokenRequest t;
        t.client_id = i + 1;
        t.now_unix = unix_now;
        t.expire_seconds = 60;
        t.timeout_seconds = kSilenceSeconds;
        t.servers = std::span<const Address>(&server_address, 1);
        auto& token = s.tokens.emplace_back();
        if (!issue_connect_token(key, t, token)) {
            r.error = "a token does not issue";
            return r;
        }
        s.clients.push_back(std::make_unique<Client>(*link));
        s.links.push_back(std::move(link));
    }
    platform::ThreadHandle server_thread, client_thread;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStack, &server_main, &s, server_thread)) {
        r.error = "the server thread does not start";
        return r;
    }
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStack, &clients_main, &s, client_thread)) {
        s.phase = Stopped;
        platform::join_thread(server_thread);
        r.error = "the client thread does not start";
        return r;
    }
    platform::join_thread(server_thread);
    platform::join_thread(client_thread);

    r.error = s.error;
    r.connected = s.connected;
    r.connect_ms = s.connect_ms;
    r.ticks = s.cpu.size();
    if (!s.cpu.empty()) {
        std::int64_t total = 0;
        for (std::int64_t c : s.cpu) total += c;
        r.server_cpu_us_mean = static_cast<double>(total) / static_cast<double>(s.cpu.size()) / 1e3;
        r.server_cpu_us_p50 = percentile(s.cpu, 0.5) / 1e3;
        r.server_cpu_us_p99 = percentile(s.cpu, 0.99) / 1e3;
        r.server_cpu_us_max = static_cast<double>(*std::max_element(s.cpu.begin(), s.cpu.end())) / 1e3;
    }
    if (s.measured_seconds > 0) {
        r.server_send_kbps = static_cast<double>(s.bytes_out) * 8 / 1e3 / s.measured_seconds;
        r.server_receive_kbps = static_cast<double>(s.bytes_in) * 8 / 1e3 / s.measured_seconds;
        r.server_send_packets = static_cast<double>(s.packets_out) / s.measured_seconds;
        r.server_receive_packets = static_cast<double>(s.packets_in) / s.measured_seconds;
        r.send_kbps_per_client = r.server_send_kbps / run.clients;
        r.receive_kbps_per_client = r.server_receive_kbps / run.clients;
    }
    if (run.allocations != nullptr && !s.cpu.empty()) r.allocations_per_tick = static_cast<double>(s.allocations) / static_cast<double>(s.cpu.size());
    r.snapshots_sent = s.snapshots_sent;
    r.snapshots_received = s.snapshots_received;
    r.inputs_sent = s.inputs_sent;
    r.inputs_received = s.inputs_received;
    r.events_sent = s.events_up_sent + s.events_down_sent;
    r.events_received = s.events_up_received + s.events_down_received;
    r.connect_dropped = s.ran ? s.connect_dropped : server.stats().packets_dropped;
    r.dropped = server.stats().packets_dropped - r.connect_dropped;
    r.disconnects = s.server_disconnects + s.client_disconnects;
    r.ok = r.error.empty() && r.connected == run.clients && r.disconnects == 0 && r.events_received == r.events_sent;
    return r;
}

std::string load_json(const LoadReport& r) {
    char text[1536];
    const int n = std::snprintf(
        text, sizeof text,
        "{\"ok\":%s,\"clients\":%u,\"connected\":%u,\"hz\":%u,\"connect_ms\":%.1f,\"ticks\":%llu,\"tick_budget_us\":%.1f,\"server_cpu_us\":{\"mean\":%.1f,\"p50\":%.1f,\"p99\":%.1f,"
        "\"max\":%.1f},\"server_send_kbps\":%.1f,\"server_receive_kbps\":%.1f,\"server_send_packets\":%.1f,\"server_receive_packets\":%.1f,\"send_kbps_per_client\":%.2f,"
        "\"receive_kbps_per_client\":%.2f,\"snapshots\":[%llu,%llu],\"inputs\":[%llu,%llu],\"events\":[%llu,%llu],\"dropped\":%llu,\"connect_dropped\":%llu,\"disconnects\":%llu,\"allocations_per_tick\":%.2f,"
        "\"error\":\"%s\"}",
        r.ok ? "true" : "false", r.clients, r.connected, r.hz, r.connect_ms, static_cast<unsigned long long>(r.ticks), r.tick_budget_us, r.server_cpu_us_mean, r.server_cpu_us_p50,
        r.server_cpu_us_p99, r.server_cpu_us_max, r.server_send_kbps, r.server_receive_kbps, r.server_send_packets, r.server_receive_packets, r.send_kbps_per_client,
        r.receive_kbps_per_client, static_cast<unsigned long long>(r.snapshots_sent), static_cast<unsigned long long>(r.snapshots_received),
        static_cast<unsigned long long>(r.inputs_sent), static_cast<unsigned long long>(r.inputs_received), static_cast<unsigned long long>(r.events_sent),
        static_cast<unsigned long long>(r.events_received), static_cast<unsigned long long>(r.dropped), static_cast<unsigned long long>(r.connect_dropped), static_cast<unsigned long long>(r.disconnects), r.allocations_per_tick,
        r.error.c_str());
    return n > 0 ? std::string(text, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof text - 1)) : std::string();
}

}  // namespace jage::net
