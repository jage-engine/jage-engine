#pragma once
#include <cstdint>
#include <initializer_list>

#include "jage/net/transport.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/session.hpp"
#include "jage/test/network.hpp"

// A datagram reaches its socket after sendto returns, so stepped tests over real UDP wait for it (manual 02, "A real-time timer under test").
namespace jage::test {

// Runs frame(now) until done() holds or the network budget runs out; the clock moves by the real time that passed, so timeouts keep their meaning.
template <typename Frame, typename Done> bool step_real_until(std::int64_t& now, Frame&& frame, Done&& done) {
    const std::int64_t give_up = platform::monotonic_ns() + kNetworkBudgetNs;
    std::int64_t last = platform::monotonic_ns();
    while (!done()) {
        const std::int64_t real = platform::monotonic_ns();
        if (real >= give_up) return false;
        now += real - last;
        last = real;
        frame(now);
        platform::sleep_ns(1'000'000);
    }
    return true;
}

// Runs frame(now) a frame_ns apart until done() holds or the network budget runs out, never ahead of real time: frames keep their length and timeouts their meaning.
template <typename Frame, typename Done> bool step_paced_until(std::int64_t& now, std::int64_t frame_ns, Frame&& frame, Done&& done) {
    const std::int64_t start = platform::monotonic_ns(), give_up = start + kNetworkBudgetNs, from = now;
    while (!done()) {
        const std::int64_t real = platform::monotonic_ns();
        if (real >= give_up) return false;
        const std::int64_t ahead = now + frame_ns - from - (real - start);
        if (ahead > 0) platform::sleep_ns(ahead);
        now += frame_ns;
        frame(now);
    }
    return true;
}

// Takes arrivals on both sides, without moving a clock, until every packet between the server and each client connected to it has arrived.
inline bool deliver_sent(replication::Session& server, std::initializer_list<replication::Session*> clients, std::int64_t budget_ns = kNetworkBudgetNs) {
    const std::int64_t give_up = platform::monotonic_ns() + budget_ns;
    for (;;) {
        bool all = true;
        const net::Server* ts = server.transport_server();
        for (replication::Session* c : clients) {
            const net::Client* tc = c->transport_client();
            if (ts == nullptr || tc == nullptr || tc->state() != net::ClientState::Connected || tc->server_address() != server.listen_address() || !ts->connected(tc->client_index())) continue;
            const net::ConnectionStats up = tc->connection_stats(), down = ts->connection_stats(tc->client_index());
            all = all && down.packets_received >= up.packets_sent && up.packets_received >= down.packets_sent;
        }
        if (all) return true;
        if (platform::monotonic_ns() >= give_up) return false;
        platform::sleep_ns(50'000);
        server.update_transport(server.now());
        for (replication::Session* c : clients) c->update_transport(c->now());
    }
}

// deliver_sent for a run of frames: after its first failure (a datagram lost for good) it answers false at once, so a run fails in one budget.
class Delivery {
public:
    explicit Delivery(std::int64_t budget_ns = kNetworkBudgetNs) : budget_ns_(budget_ns) {}
    bool operator()(replication::Session& server, std::initializer_list<replication::Session*> clients) {
        failed_ = failed_ || !deliver_sent(server, clients, budget_ns_);
        return !failed_;
    }
    [[nodiscard]] bool failed() const noexcept { return failed_; }
private:
    std::int64_t budget_ns_;
    bool failed_ = false;
};

}  // namespace jage::test
