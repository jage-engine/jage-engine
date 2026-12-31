#include <cstdio>
#include <cstdlib>
#include <new>

#include "load_link.hpp"
#include "net_fixture.hpp"
#include "session.hpp"
#include "jage/net/load.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

using namespace jage::net;
using jage::test::check;

namespace {
constinit thread_local std::uint64_t t_allocations = 0;
std::uint64_t thread_allocations() { return t_allocations; }
}  // namespace
// The thread sanitizer's runtime on Linux defines these operators too, a link error there.
#if defined(__linux__) && defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_NET_TEST_NO_ALLOC_HOOK 1
#endif
#endif
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
void* operator new(std::size_t n) {
    ++t_allocations;
    void* p = std::malloc(n == 0 ? 1 : n);
    if (p == nullptr) std::abort();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    ++t_allocations;
    return std::malloc(n == 0 ? 1 : n);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

// The large-world game's zone on loopback UDP: 100 clients (its live capacity; 50 planned), 30 Hz, 450-byte snapshots, 40-byte inputs, reliable events.
JAGE_TEST(load, zone) {
    LoadRun run;
#if defined(JAGE_NET_TEST_SANITIZED)
    run.seconds = 2;
#else
    run.seconds = 5;
#endif
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
    run.allocations = &thread_allocations;
#endif
    const auto measure = [&] {
        const LoadReport r = run_load(run);
        std::printf("load: %s\n", load_json(r).c_str());
        check(r.ok && r.connected == run.clients, "every client connects, none disconnects, every reliable event arrives");
        check(r.snapshots_received * 10 >= r.snapshots_sent * 9 && r.inputs_received * 10 >= r.inputs_sent * 9, "nine in ten snapshots and inputs arrive on loopback");
        check(r.dropped == 0, "the server drops no packet");
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
        check(r.allocations_per_tick == 0, "the server allocates zero times per tick after connect");
#endif
        return r.server_cpu_us_mean;
    };
#if !defined(JAGE_NET_TEST_SANITIZED)
    jage::test::timing_bound("net.load server CPU per tick", jage::test::Bound::Below, 1e6 / run.hz / 4, "us of the server thread's CPU time per tick (a quarter of the tick)", measure);
#else
    (void)measure();
#endif
}

JAGE_TEST(allocation, first_packet_and_wrapped_windows) {
    using namespace jage::net::testing;
    for (const std::uint32_t count : {100u, 20u}) {
        LoadHub hub(count);
        LoadLink server_link(hub, 0);
        ServerConfig config;
        config.max_clients = count;
        config.connects_per_second = count;
        config.token_keys = {{0, test_key(7)}};
        config.public_addresses = {server_link.local_address()};
        config.unix_seconds = &fake_unix;
        Server server(config);
        std::vector<std::unique_ptr<LoadLink>> links;
        std::vector<std::unique_ptr<Client>> clients;
        std::int64_t now = kMs;
        const Address address = server_link.local_address();
        server.add_link(server_link);
        for (std::uint32_t i = 0; i < count; ++i) {
            links.push_back(std::make_unique<LoadLink>(hub, i + 1));
            clients.push_back(std::make_unique<Client>(*links.back()));
            TokenRequest request;
            request.client_id = i + 1;
            request.now_unix = g_unix;
            request.servers = std::span(&address, 1);
            std::array<std::uint8_t, kConnectTokenBytes> token{};
            check(issue_connect_token(test_key(7), request, token) && clients.back()->connect(token, now), "the load client starts its handshake");
        }
        Event event;
        for (int i = 0; i < 100 && server.client_count() != count; ++i) {
            now += kMs;
            for (auto& client : clients) client->update(now);
            server.update(now);
            while (server.poll(event)) {}
        }
        check(server.client_count() == count, "every load client connected");
        std::array<std::uint8_t, 450> snapshot{};
        std::array<std::uint8_t, 40> input{};
        std::array<std::uint8_t, 64> reliable{};
        std::uint64_t allocations = 0, tail = 0, maximum = 0, received = 0;
        std::int64_t server_cpu = 0;
        const std::uint32_t ticks = count == 100 ? 150 : 3000;
        const std::int64_t started = jage::platform::thread_cpu_ns();
        for (std::uint32_t tick = 0; tick < ticks; ++tick) {
            now += 1'000'000'000 / 30;
            for (auto& client : clients) {
                client->update(now);
                while (client->poll(event)) {}
                check(client->send(1, input) == SendResult::Queued, "input queued");
                if (count == 20 || tick % 10 == 0) check(client->send(0, reliable) == SendResult::Queued, "client event queued");
                client->update(now);
            }
            const std::int64_t cpu_before = jage::platform::thread_cpu_ns();
            const std::uint64_t before = thread_allocations();
            server.update(now);
            while (server.poll(event)) if (event.kind == Event::Kind::Message) ++received;
            for (ClientIndex i = 0; i < count; ++i) {
                check(server.send(i, 1, snapshot) == SendResult::Queued, "snapshot queued");
                if (count == 20 || tick % 10 == 0) check(server.send(i, 0, reliable) == SendResult::Queued, "server event queued");
            }
            server.update(now);
            const std::uint64_t delta = thread_allocations() - before;
            server_cpu += jage::platform::thread_cpu_ns() - cpu_before;
            allocations += delta;
            maximum = std::max(maximum, delta);
            if (tick >= 2700) tail += delta;
        }
        const double cpu = static_cast<double>(jage::platform::thread_cpu_ns() - started) / 1000 / ticks;
        std::printf("allocation: clients=%u ticks=%u total=%llu per_tick=%.6f max=%llu tail_300=%llu whole_loop_cpu_us=%.1f server_cpu_us=%.1f received=%llu\n", count, ticks,
            static_cast<unsigned long long>(allocations), static_cast<double>(allocations) / ticks, static_cast<unsigned long long>(maximum), static_cast<unsigned long long>(tail), cpu, static_cast<double>(server_cpu) / 1000 / ticks, static_cast<unsigned long long>(received));
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
        check(allocations == 0 && maximum == 0, "every server tick after connect allocates zero times, including first use and ring wrap");
#endif
        check(server.client_count() == count && received >= static_cast<std::uint64_t>(count) * ticks, "all clients remain connected and their inputs arrive");
    }
}

JAGE_TEST(allocation, fragmented_loss_and_payload_reuse) {
    Config config;
    for (auto& channel : config.channels) {
        channel.window_messages = 16;
        channel.max_message_bytes = 4096;
        channel.buffer_bytes = 8192;
    }
    config.max_pending_receive_bytes = 8192;
    Session sender(config, 0), receiver(config, 0);
    std::array<std::uint8_t, 4096> data{};
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 13 + 7);
    std::array<std::uint8_t, kMaxPlaintext> packet{};
    std::uint64_t up = 0, down = 0, queued = 0, delivered = 0, allocations = 0;
    std::int64_t now = 0;
    constexpr std::size_t sizes[] = {0, 1, 1024, 1025, 4096};
    for (std::uint32_t tick = 0; tick < 1000; ++tick) {
        const std::uint64_t before = thread_allocations();
        now += 33'333'333;
        if (tick < 400) {
            const auto message = std::span(data).first(sizes[tick % 5]);
            if (sender.send(0, message, now) == SendResult::Queued) ++queued;
            if (sender.send(2, message, now) == SendResult::Queued) ++queued;
            for (int i = 0; i < 20; ++i) (void)sender.send(1, message, now);
        }
        sender.update(now);
        receiver.update(now);
        for (int i = 0; i < 32; ++i) {
            const std::size_t n = sender.write(up, now, packet, false);
            if (n == 0) break;
            Control control;
            if (++up % 7 != 1) (void)receiver.read(up - 1, std::span(packet).first(n), now, control);
        }
        std::uint8_t channel = 0;
        std::span<const std::uint8_t> message;
        while (receiver.poll(channel, message)) {
            check(std::equal(message.begin(), message.end(), data.begin()), "compacted fragments preserve their payload bytes");
            if (channel != 1) ++delivered;
        }
        const std::size_t n = receiver.write(down, now, packet, false);
        if (n != 0) {
            Control control;
            (void)sender.read(down++, std::span(packet).first(n), now, control);
        }
        allocations += thread_allocations() - before;
    }
    std::printf("allocation: mixed sizes, loss, queue wrap: allocations=%llu reliable=%llu/%llu resends=%llu payload_pool_bytes=%zu compactions=%zu\n",
        static_cast<unsigned long long>(allocations), static_cast<unsigned long long>(delivered), static_cast<unsigned long long>(queued),
        static_cast<unsigned long long>(sender.stats(now).messages_resent), sender.payload_storage_bytes(), sender.payload_compactions());
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
    check(allocations == 0, "fragmentation, retransmission and zero-byte payload reuse allocate nothing");
#endif
    check(sender.payload_compactions() > 0, "the bounded arena wraps and preserves every live payload");
    check(sender.reference_ring_laps() > 0, "the packet reference ring wraps under loss");
    check(queued > 200 && delivered == queued && sender.reliable_idle(), "both reliable channels deliver every accepted message through loss");
    check(sender.stats(now).messages_resent != 0 && !sender.must_close() && !receiver.must_close(), "resends occur within the fixed queue limits");
}

JAGE_TEST(allocation, storage_spreads_over_cache_sets) {
    std::array<bool, kCacheColors> used{};
    for (std::size_t i = 0; i < kCacheColors; ++i) {
        const std::size_t color = cache_color();
        check(color % kCacheLine == 0 && color < kCacheColors * kCacheLine && !used[color / kCacheLine], "consecutive reservations start on distinct cache lines of a 16 KB span");
        used[color / kCacheLine] = true;
    }
    const Session session(Config{}, 0);
    std::printf("allocation: default reference ring=%zu bytes, payload arenas and records=%zu bytes\n", session.reference_storage_bytes(), session.payload_storage_bytes());
    check(session.reference_storage_bytes() <= 256 * 1024, "packet references share one ring sized by the reliable windows, not a datagram's worth per sent slot");
}

JAGE_TEST(allocation, polled_payload_survives_send_arena_wrap) {
    Config config;
    config.max_pending_receive_bytes = 512;
    for (auto& channel : config.channels) {
        channel.window_messages = 16;
        channel.max_message_bytes = 128;
        channel.buffer_bytes = 512;
    }
    Session session(config, 0);
    const std::array<std::uint8_t, 8> frame{3, 0, 0, 4, 0x12, 0x34, 0x56, 0x78};
    Control control;
    check(session.read(0, frame, 0, control), "a complete reliable message arrives");
    std::uint8_t channel = 0;
    std::span<const std::uint8_t> polled;
    check(session.poll(channel, polled) && polled.size() == 4, "the application holds the polled span");
    std::array<std::uint8_t, 128> outgoing{};
    const std::uint64_t before = thread_allocations();
    for (int i = 0; i < 1000; ++i) {
        check(session.send(1, outgoing, 0) == SendResult::Queued, "the bounded unreliable queue replaces its oldest payload");
        check(session.send(1, polled, 0) == SendResult::Queued, "the application can echo its held span through arena reuse");
    }
    const std::uint64_t allocations = thread_allocations() - before;
#if !defined(JAGE_NET_TEST_NO_ALLOC_HOOK)
    check(allocations == 0, "send arena reuse allocates nothing");
#else
    (void)allocations;
#endif
    check(session.payload_compactions() > 0 && std::equal(polled.begin(), polled.end(), frame.begin() + 4), "send never invalidates data held until the next poll or update");
}
