#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "net_fixture.hpp"
#include "session.hpp"
#include "wire.hpp"

using namespace jage::net;
using namespace jage::net::testing;
using jage::test::check;
namespace platform = jage::platform;

JAGE_TEST(congestion, a_full_snapshot_each_tick_and_reliable_bursts_share_one_budget) {
    Config config;
    config.bandwidth_kbps = 128;
    World w(1, config);
    LoopbackLink link(w.hub, 100);
    Client client(link, config);
    check(connect(w, client, 1), "the budgeted connection opens");
    for (int i = 0; i < 10; ++i) w.step(kMs, client);
    w.server->reserve_snapshot(0, 1, 320, 30);
    std::array<std::uint64_t, 121> sent{};
    sent[0] = w.server->connection_stats(0).bytes_sent;
    int snapshots = 0, events = 0;
    for (std::size_t tick = 1; tick <= 120; ++tick) {
        if (tick % 30 == 1)
            for (int n = 0; n < 20; ++n) check(w.server->send(0, 0, Bytes(300)) == SendResult::Queued, "the reliable burst queues");
        check(w.server->send(0, 1, Bytes(320)) == SendResult::Queued, "the full snapshot queues");
        w.step(33'333'334, client);
        client.update(w.now);
        Event e;
        while (client.poll(e)) {
            if (e.kind != Event::Kind::Message) continue;
            if (e.channel == 1 && e.data.size() == 320) ++snapshots;
            if (e.channel == 0) ++events;
        }
        sent[tick] = w.server->connection_stats(0).bytes_sent;
        if (tick >= 30) check(sent[tick] - sent[tick - 30] <= 16000, "every second stays within 128 kbps");
    }
    check(snapshots == 120 && events > 0, "all full snapshots and reliable events reach the client");
}

JAGE_TEST(congestion, acknowledgements_get_through_a_spent_budget_and_a_snapshot_reservation) {
    for (const bool reserved : {false, true}) {
        Config config;
        config.bandwidth_kbps = 10;
        Session server(config, 0), client(Config{}, 0);
        std::array<std::uint8_t, kMaxPlaintext> packet{};
        Control control;
        std::uint64_t seq = 0;
        if (reserved) {
            server.reserve_snapshot(1, 352, 3);  // 1248 of 1250 bytes reserved
        } else {
            server.reserve_snapshot(1, 320, 30);
            check(server.send(0, Bytes(1000), 0) == SendResult::Queued && server.send(0, Bytes(182), 0) == SendResult::Queued, "the burst queues");
            for (; seq < 2; ++seq) check(server.write(seq, 0, packet, false) != 0, "the burst goes in two packets");
            check(server.stats(0).bytes_sent == 1250, "the burst spends the full rolling second");
        }
        check(server.send(0, Bytes(1), 0) == SendResult::Queued && server.write(seq, 0, packet, false) == 0, "the send limit holds back new data");
        check(client.send(0, Bytes(8), 0) == SendResult::Queued, "the client queues a reliable event");
        const auto n = client.write(0, 0, packet, false);
        check(n && server.read(0, std::span(packet).first(n), kMs, control), "the server receives the event");
        const auto ack = server.write(seq, kMs, packet, !reserved);
        check(ack != 0 && client.read(seq, std::span(packet).first(ack), 2 * kMs, control) && client.reliable_idle(),
              reserved ? "the snapshot reservation lets the acknowledgement through" : "the rolling cap lets the acknowledgement through");
        check(client.write(1, 2 * kMs, packet, false) == 0, "no data or ping rides with the acknowledgement");
        check(server.write(seq + 1, 2 * kMs, packet, false) == 0, "the acknowledgement is sent once and data stays queued");
    }
}

// Keep-alives hold an idle connection, a vanished peer times out, a clean disconnect delivers what was queued first.
JAGE_TEST(lifecycle, keepalive_timeout_disconnect) {
    World w(4);
    LoopbackLink la(w.hub, 100), lb(w.hub, 101), lc(w.hub, 102);
    Client a(la, w.config), b(lb, w.config), c(lc, w.config);
    check(connect(w, a, 1) && connect(w, b, 2) && connect(w, c, 3), "three clients connect");
    Event e;
    while (w.server->poll(e)) {}
    for (int i = 0; i < 30'000; ++i) w.step(kMs, a, b, c);
    check(a.state() == ClientState::Connected && w.server->client_count() == 3, "30 idle seconds: keep-alives hold every connection");
    check(a.connection_stats().packets_received > 200, "keep-alives carry acknowledgements");

    bool timed_out = false;
    for (int i = 0; i < 11'000 && !timed_out; ++i) {
        w.step(kMs, a, c);
        while (w.server->poll(e))
            if (e.kind == Event::Kind::Disconnected) timed_out = e.reason == DisconnectReason::Timeout && e.client_id == 2;
    }
    check(timed_out && w.server->stats().timeouts == 1, "a silent client times out after the token's timeout");

    for (std::uint32_t i = 0; i < 50; ++i) check(c.send(0, numbered(i, 200)) == SendResult::Queued, "queued");
    c.disconnect();
    std::uint32_t received = 0;
    bool disconnected_after = false;
    for (int i = 0; i < 3000 && !disconnected_after; ++i) {
        w.step(kMs, a, c);
        std::uint32_t index = 0;
        while (w.server->poll(e)) {
            if (e.kind == Event::Kind::Message && e.client_id == 3 && intact(e.data, index) && index == received) ++received;
            if (e.kind == Event::Kind::Disconnected && e.client_id == 3) disconnected_after = received == 50 && e.reason == DisconnectReason::Requested;
        }
    }
    check(disconnected_after && c.state() == ClientState::Disconnected, "a clean disconnect flushes the reliable queue before it closes");

    w.server->shutdown();
    for (int i = 0; i < 100 && a.state() == ClientState::Connected; ++i) w.step(kMs, a);
    check(a.state() == ClientState::Disconnected && a.last_reason() == DisconnectReason::ServerShutdown, "a shutdown reaches the client");
}

// The server alone runs for `seconds`; true when it dropped a client for its silence.
static bool stand(World& w, int seconds, std::int64_t step = 100 * kMs) {
    bool dropped = false;
    Event e;
    for (std::int64_t t = 0; t < seconds * 1000 * kMs; t += step) {
        w.now += step;
        w.server->update(w.now);
        while (w.server->poll(e)) dropped = dropped || (e.kind == Event::Kind::Disconnected && e.reason == DisconnectReason::Timeout && !e.by_peer);
    }
    return dropped;
}

static bool reads_timeout(Client& c) {
    Event e;
    while (c.poll(e))
        if (e.kind == Event::Kind::Disconnected) return e.reason == DisconnectReason::Timeout && e.by_peer;
    return false;
}

// A client dropped for its silence learns it on its next update, by the server's word; one that missed the word is told when it speaks again.
JAGE_TEST(lifecycle, a_client_dropped_for_silence_is_told) {
    World w(4);
    LoopbackLink la(w.hub, 100), lb(w.hub, 101);
    Client a(la, w.config), b(lb, w.config);
    check(connect(w, a, 1) && connect(w, b, 2), "two clients connect");
    lb.rebind(555);  // what the server sends to b's address is lost
    check(stand(w, 12) && w.server->stats().timeouts == 2 && w.server->client_count() == 0, "both are dropped after the token's timeout");
    a.update(w.now);
    check(a.state() == ClientState::Disconnected && a.last_reason() == DisconnectReason::Timeout && reads_timeout(a), "the next update reads the server's word");
    b.update(w.now);
    check(b.state() == ClientState::Connected, "the other one heard nothing yet");
    for (int i = 0; i < 300 && b.state() == ClientState::Connected; ++i) w.step(kMs, b);
    check(b.state() == ClientState::Disconnected && b.last_reason() == DisconnectReason::Timeout && reads_timeout(b), "its first packets are answered with the reason");
}

// Both ends stood (one process under a debugger, a suspended laptop): nobody was silent, and the time afterwards counts again.
JAGE_TEST(lifecycle, a_standstill_of_this_process_is_no_silence_of_the_peer) {
    World w(2);
    LoopbackLink la(w.hub, 100);
    Client a(la, w.config);
    check(connect(w, a, 1), "connects");
    w.now += 30'000 * kMs;
    w.server->update(w.now);
    check(w.server->client_count() == 1, "the server that stood for 30 s keeps its client");
    a.update(w.now);
    for (int i = 0; i < 500; ++i) w.step(kMs, a);
    check(a.state() == ClientState::Connected && w.server->client_count() == 1, "and the client its server");
    check(stand(w, 12), "a client that is silent while the server runs is dropped as before");
}

// The keep-alive thread's calls hold a client whose owner stands, keep the newest unreliable and every reliable message, and end with kStandSeconds.
JAGE_TEST(lifecycle, keep_alive_holds_a_client_whose_owner_stands) {
    World w(2);
    LoopbackLink la(w.hub, 100);
    Client a(la, w.config);
    check(connect(w, a, 1), "connects");
    Event e;
    while (a.poll(e)) {}
    std::uint32_t reliable = 0, latest = 0;
    const auto keep = [&](int seconds, bool sending) {
        for (int i = 0; i < seconds * 10; ++i) {
            w.now += 100 * kMs;
            if (sending && i % 10 == 0) check(w.server->send(0, 0, numbered(reliable++, 40)) == SendResult::Queued, "a reliable message each second");
            if (sending) check(w.server->send(0, 1, numbered(latest++, 300)) == SendResult::Queued, "a snapshot each 100 ms");
            w.server->update(w.now);
            a.keep_alive(w.now);
        }
    };
    keep(30, true);
    check(w.server->client_count() == 1, "30 s of standing keep the connection");
    std::uint32_t next = 0, unreliable = 0, newest = 0, index = 0;
    a.update(w.now);
    while (a.poll(e)) {
        if (e.kind != Event::Kind::Message || !intact(e.data, index)) continue;
        if (e.channel == 0) check(index == next++, "the reliable ones in order");
        if (e.channel == 1) ++unreliable, newest = index;
    }
    check(next == reliable && a.state() == ClientState::Connected, "every reliable message arrived");
    check(unreliable == 64 && newest == latest - 1, "the newest 64 snapshots are kept, the older ones are not");
    check(a.send(0, numbered(7, 100)) == SendResult::Queued, "the client plays on");
    bool heard = false;
    for (int i = 0; i < 200 && !heard; ++i) {
        w.step(kMs, a);
        while (w.server->poll(e)) heard = heard || (e.kind == Event::Kind::Message && intact(e.data, index) && index == 7);
    }
    check(heard, "the server hears it");
    keep(static_cast<int>(kStandSeconds) - 5, false);
    check(w.server->client_count() == 1, "it holds up to kStandSeconds");
    keep(20, false);
    check(w.server->client_count() == 0 && w.server->stats().timeouts == 1, "an owner that never comes back is a real loss");
    a.update(w.now);
    check(a.state() == ClientState::Disconnected && a.last_reason() == DisconnectReason::Timeout, "and reads it when it does");
}

JAGE_TEST(lifecycle, keep_alive_connects_before_the_first_update_and_counts_the_handshake_in_the_stand) {
    World w;
    LoopbackLink link(w.hub, 100);
    Client client(link);
    const std::int64_t stand = std::int64_t{kStandSeconds} * 1000 * kMs;
    const std::int64_t start = w.now += stand;
    check(client.connect(w.token(1), start), "the owner starts a connect on its own clock");
    for (int i = 0; i < 10; ++i) {
        w.now += 100 * kMs;
        client.keep_alive(w.now);
        w.server->update(w.now);
    }
    check(client.state() == ClientState::Connected && w.server->stats().connects == 1, "the owner never stepped");
    const auto sent = client.connection_stats().packets_sent;
    client.keep_alive(start + stand + kMs);
    check(client.connection_stats().packets_sent == sent, "the welcome did not restart the limit");
    Event e;
    check(client.poll(e) && e.kind == Event::Kind::Connected && !client.poll(e), "the owner reads one connection");
}

JAGE_TEST(lifecycle, keep_alive_leaves_the_close_and_the_next_attempt_to_the_owner) {
    World w;
    LoopbackLink link(w.hub, 100);
    Client client(link);
    const auto keep = [&] {
        w.now += 100 * kMs;
        client.keep_alive(w.now);
        w.server->update(w.now);
    };
    check(client.connect(w.token(1), w.now), "the client starts");
    for (int i = 0; i < 5; ++i) keep();
    w.server->disconnect(0, DisconnectReason::NotApproved, 17);
    for (int i = 0; i < 80; ++i) keep();
    client.update(w.now);
    Event e;
    check(client.poll(e) && e.kind == Event::Kind::Connected, "the welcome remains first");
    check(client.poll(e) && e.kind == Event::Kind::Disconnected && e.by_peer && e.reason == DisconnectReason::NotApproved && e.game_code == 17,
          "the owner reads the reason and code");
    check(!client.poll(e) && client.state() == ClientState::Disconnected && w.server->stats().connects == 1, "nothing restarts the client");
    check(client.connect(w.token(2), w.now), "the owner connects again");
    for (int i = 0; i < 5; ++i) keep();
    check(client.poll(e) && e.kind == Event::Kind::Connected && !client.poll(e) && w.server->stats().connects == 2, "one fresh connection");
}

// Two ends of a loopback hub whose link the keep-alive thread may use, as UDP: a guest of a player who hosts.
class GuestLink final : public Link {
public:
    GuestLink(LoopbackHub& hub, std::uint64_t id) : link_(hub, id) {}
    bool send(const Address& to, std::span<const std::uint8_t> d) override { return link_.send(to, d); }
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override { return link_.receive(from, out); }
    [[nodiscard]] Address local_address() const override { return link_.local_address(); }
    [[nodiscard]] bool any_thread() const noexcept override { return true; }
private:
    LoopbackLink link_;
};

JAGE_TEST(lifecycle, a_close_at_the_welcome_leaves_one_close_and_no_live_client) {
    World w;
    GuestLink link(w.hub, 100);
    Client client(link);
    check(client.connect(w.token(1), w.now), "starts");
    w.step(kMs, client);
    w.step(kMs, client);
    check(client.state() == ClientState::SendingResponse && w.server->client_count() == 1, "the welcome waits");
    std::latch start(2);
    std::thread keeper([&] {
        start.arrive_and_wait();
        client.keep_alive(w.now);
    });
    start.arrive_and_wait();
    client.close_now();
    keeper.join();
    client.keep_alive(w.now + 100 * kMs);
    client.update(w.now + 200 * kMs);
    Event e;
    if (client.poll(e) && e.kind == Event::Kind::Connected) check(client.poll(e), "the close follows the welcome");
    check(e.kind == Event::Kind::Disconnected && e.reason == DisconnectReason::Requested && !client.poll(e), "one owner close");
    check(client.state() == ClientState::Disconnected && w.server->stats().connects == 1, "the attempt ended");
}

// A player hosts and his main thread stands: the thread's calls hold his guests, who read it, and his own client, which stands with him.
JAGE_TEST(lifecycle, keep_alive_holds_the_guests_of_a_host_that_stands) {
    World w(4);
    GuestLink listen(w.hub, 2);
    w.server->add_link(listen);
    LoopbackLink lo(w.hub, 100), lg(w.hub, 101);
    Client own(lo, w.config), guest(lg, w.config);
    check(own.connect(w.token(1), w.now) && guest.connect(w.token(2), w.now, Address::local(2)), "both start");
    for (int i = 0; i < 100; ++i) w.step(kMs, own, guest);
    check(w.server->client_count() == 2 && guest.state() == ClientState::Connected && guest.server_stood_ns() < 0, "the host's own player and a guest are in");
    Event e;
    while (w.server->poll(e)) {}
    std::uint32_t reliable = 0, latest = 0, index = 0;
    const auto stand_for = [&](int seconds, bool speaks, bool sending) {
        for (int i = 0; i < seconds * 10; ++i) {
            w.now += 100 * kMs;
            if (sending && i % 10 == 0) check(guest.send(0, numbered(reliable++, 40)) == SendResult::Queued, "a reliable message each second");
            if (sending) check(guest.send(1, numbered(latest++, 100)) == SendResult::Queued, "a command each 100 ms");
            guest.update(w.now);
            if (speaks) w.server->keep_alive(w.now);
        }
    };
    stand_for(30, true, true);
    check(guest.state() == ClientState::Connected && w.server->client_count() == 2, "30 s of standing keep the guest and the host's own player");
    check(guest.server_stood_ns() > 29'000 * kMs, "the guest reads how long the host stands");
    std::uint32_t next = 0, commands = 0, newest = 0;
    for (int i = 0; i < 200; ++i) {
        w.step(kMs, own, guest);
        while (w.server->poll(e)) {
            check(e.kind == Event::Kind::Message && intact(e.data, index), "nobody left");
            if (e.channel == 0) check(index == next++, "the reliable ones in order");
            if (e.channel == 1) ++commands, newest = index;
        }
    }
    check(next == reliable && commands == 64 && newest == latest - 1, "every reliable message and the newest 64 commands wait for the host");
    check(guest.server_stood_ns() < 0 && guest.state() == ClientState::Connected && own.state() == ClientState::Connected, "back again both play on and the guest reads that too");
    stand_for(5, true, false);
    stand_for(9, false, false);
    check(guest.state() == ClientState::Connected, "a host that is killed while it stands");
    stand_for(2, false, false);
    check(guest.state() == ClientState::Disconnected && guest.last_reason() == DisconnectReason::Timeout, "is given up after the token's timeout");
    check(guest.connect(w.token(3), w.now, Address::local(2)), "starts again");
    w.server->update(w.now);
    for (int i = 0; i < 100; ++i) w.step(kMs, own, guest);
    check(guest.state() == ClientState::Connected, "and is in again");
    stand_for(static_cast<int>(kStandSeconds) - 1, true, false);
    check(guest.state() == ClientState::Connected, "a host is spoken for up to kStandSeconds");
    stand_for(13, true, false);
    check(guest.state() == ClientState::Disconnected && guest.last_reason() == DisconnectReason::Timeout, "and no longer");
}

// A host whose tick stands still means the client that left by its place: nobody else gets that place before the host has read its end.
JAGE_TEST(lifecycle, a_place_is_given_out_again_once_its_end_was_read) {
    World w(2);
    GuestLink listen(w.hub, 2);
    w.server->add_link(listen);
    LoopbackLink la(w.hub, 101), lb(w.hub, 102), lc(w.hub, 103);
    Client a(la, w.config), b(lb, w.config), c(lc, w.config);
    check(a.connect(w.token(1), w.now, Address::local(2)), "A starts");
    for (int i = 0; i < 200 && a.state() != ClientState::Connected; ++i) w.step(kMs, a);
    Event e;
    check(w.server->poll(e) && e.kind == Event::Kind::Connected && e.client == 0 && e.client_id == 1, "the host knows A by place 0");
    const auto stands_until = [&](const auto& done) {
        for (int i = 0; i < 600 && !done(); ++i) {
            w.now += 5 * kMs;
            a.update(w.now);
            b.update(w.now);
            w.server->keep_alive(w.now);
        }
        return done();
    };
    a.disconnect();
    check(stands_until([&] { return a.state() == ClientState::Disconnected && w.server->client_count() == 0; }), "the host stands in its tick and A leaves");
    check(b.connect(w.token(2), w.now, Address::local(2)), "B starts");
    check(stands_until([&] { return b.state() == ClientState::Connected; }), "and B joins");
    check(b.client_index() != 0 && w.server->client_id(0) == 0, "B has a place of its own");
    check(w.server->send(0, 0, numbered(7, 64)) == SendResult::NotConnected, "what the tick sends to A is taken for nobody");
    w.server->disconnect(0);
    int heard = 0;
    for (int i = 0; i < 200; ++i) {
        w.now += kMs;
        b.update(w.now);
        w.server->keep_alive(w.now);
        while (b.poll(e)) heard += e.kind != Event::Kind::Connected;
    }
    check(heard == 0 && b.state() == ClientState::Connected, "B hears nothing meant for A and keeps its connection when A is thrown out");
    check(w.server->poll(e) && e.kind == Event::Kind::Disconnected && e.client == 0 && e.client_id == 1, "the host reads first that A left");
    check(w.server->poll(e) && e.kind == Event::Kind::Connected && e.client == b.client_index() && e.client_id == 2, "then that B came");
    check(!w.server->poll(e), "and nothing more");
    check(c.connect(w.token(3), w.now, Address::local(2)), "C starts");
    for (int i = 0; i < 200 && c.state() != ClientState::Connected; ++i) w.step(kMs, b, c);
    check(c.state() == ClientState::Connected && c.client_index() == 0, "the place whose end was read is given out again");
}

// Nobody polls while a host's main thread stands. A client that leaves keeps its share of what one client may leave unread and waits for its
// next place until the host has read its end; others come and leave beside it, as many as the server has places.
JAGE_TEST(lifecycle, the_event_queue_of_a_standing_host_is_bounded) {
    Config config;
    config.max_pending_receive_bytes = 64 * 1024;
    World w(4, config);
    GuestLink listen(w.hub, 2);
    w.server->add_link(listen);
    std::vector<std::unique_ptr<LoopbackLink>> links;
    std::vector<std::unique_ptr<Client>> guests;
    for (std::uint32_t i = 0; i < 5; ++i) {
        links.push_back(std::make_unique<LoopbackLink>(w.hub, 101 + i));
        guests.push_back(std::make_unique<Client>(*links.back(), w.config));
    }
    w.server->update(w.now);
    const auto stands_until = [&](Client& guest, ClientState state, int steps = 600) {
        for (int i = 0; i < steps && guest.state() != state; ++i) {
            guest.update(w.now += 5 * kMs);
            w.server->keep_alive(w.now);
        }
        return guest.state() == state;
    };
    const auto visits = [&](std::uint32_t who, std::uint32_t messages, int steps = 600) {
        Client& guest = *guests[who];
        if (!guest.connect(w.token(who + 1), w.now, Address::local(2)) || !stands_until(guest, ClientState::Connected, steps)) return false;
        for (std::uint32_t i = 0; i < messages; ++i) check(guest.send(0, numbered(i, 4096)) == SendResult::Queued, "a message");
        guest.disconnect();
        check(stands_until(guest, ClientState::Disconnected), "and leaves");
        return true;
    };
    check(visits(0, 12), "a guest comes, sends 48 KiB and leaves");
    check(!visits(0, 12, 200), "his next place waits for the host");
    check(visits(1, 2) && visits(2, 0) && visits(3, 0), "three others come and leave beside him");
    check(!visits(4, 0, 200), "a fifth end has no room on a server of four places");
    Event e;
    std::array<std::size_t, 5> bytes{};
    int came = 0, left = 0;
    while (w.server->poll(e)) {
        if (e.kind == Event::Kind::Message) bytes[static_cast<std::size_t>(e.client_id - 1)] += e.data.size();
        came += e.kind == Event::Kind::Connected;
        left += e.kind == Event::Kind::Disconnected;
    }
    std::printf("    the guests left %zu and %zu bytes for a host that stands\n", bytes[0], bytes[1]);
    check(came == 4 && left == 4, "the host reads who came and left");
    check(bytes[0] == 16 * 1024, "the first one's messages stay within his share, a quarter of the bound");
    check(bytes[1] == 2 * 4096, "and cost the next one none of his");
    for (int i = 0; i < 2000 && (guests[0]->state() != ClientState::Connected || guests[4]->state() != ClientState::Connected); ++i) w.step(kMs, *guests[0], *guests[4]);
    check(guests[0]->state() == ClientState::Connected && guests[4]->state() == ClientState::Connected, "the host runs and those who waited have their places");
}

// A client that is dropped for breaking the protocol leaves its end to read and none of its messages.
JAGE_TEST(lifecycle, a_session_that_broke_the_protocol_leaves_no_messages) {
    Config config;
    config.max_pending_receive_bytes = 64 * 1024;
    World w(2, config);
    LoopbackLink link(w.hub, 100);
    Client a(link, w.config);
    check(connect(w, a, 1), "connects");
    for (std::uint32_t i = 0; i < 32; ++i) check(a.send(0, numbered(i, 4096)) == SendResult::Queued, "a message");
    for (int i = 0; i < 2000 && w.server->client_count() != 0; ++i) w.step(kMs, a);
    int messages = 0;
    DisconnectReason reason = DisconnectReason::None;
    Event e;
    while (w.server->poll(e)) {
        messages += e.kind == Event::Kind::Message;
        if (e.kind == Event::Kind::Disconnected) reason = e.reason;
    }
    check(w.server->client_count() == 0 && reason == DisconnectReason::ProtocolError, "more than a client may leave unread ends its session");
    check(messages == 0, std::to_string(messages) + " of its messages wait");
}

// A link only its owner's thread may use stays his while he stands: the keep-alive thread sends nothing over it.
JAGE_TEST(lifecycle, the_keep_alive_thread_leaves_a_link_of_the_owners_thread_alone) {
    for (const bool any : {false, true}) {
        World w(2);
        LoopbackLink own(w.hub, 100);
        GuestLink shared(w.hub, 101);
        Client a(any ? static_cast<Link&>(shared) : own, w.config);
        check(connect(w, a, 1), "connects");
        const std::uint64_t sent = a.connection_stats().packets_sent;
        platform::sleep_ns(300 * kMs);
        a.keep_alive();
        check((a.connection_stats().packets_sent > sent) == any, any ? "it speaks over a link for every thread" : "it is silent over the owner's");
    }
}

// The thread itself: a host over UDP that calls nothing for twice the token's timeout of his guest's time.
JAGE_TEST(lifecycle, the_keep_alive_thread_answers_for_a_host) {
    if (!jage::test::require_udp()) return;
    Config config;
    config.any_thread = true;
    World w(2, config);
    UdpLink listen, link;
    check(listen.open(Address::ipv4(127, 0, 0, 1, 0)) && link.open(Address::ipv4(127, 0, 0, 1, 0)), "sockets");
    w.server->add_link(listen);
    check(w.server->any_thread_link(), "UDP serves the thread");
    Client guest(link, w.config);
    std::int64_t ahead = 0;
    const auto play = [&] { guest.update(platform::monotonic_ns() + ahead); };
    const auto run = [&](const auto& done) {
        for (const std::int64_t end = platform::monotonic_ns() + jage::test::kNetworkBudgetNs; !done() && platform::monotonic_ns() < end; platform::sleep_ns(2 * kMs)) {
            w.server->update(platform::monotonic_ns());
            play();
        }
        return done();
    };
    check(guest.connect(w.token(1), platform::monotonic_ns(), listen.local_address()), "starts");
    check(run([&] { return guest.state() == ClientState::Connected && w.server->client_count() == 1; }), "connects");
    {
        const KeepAlive keep(*w.server);
        check(jage::test::hears(20, ahead, [&] { return guest.connection_stats().packets_received; }, play), "the host's thread speaks on");
        check(guest.state() == ClientState::Connected && w.server->client_count() == 1, "20 s without the host's calls under a timeout of 10 s");
        check(guest.server_stood_ns() > 10'000 * kMs, "the guest knows it");
        check(run([&] { return guest.server_stood_ns() < 0; }) && guest.state() == ClientState::Connected, "and that the host is back");
    }
    for (int i = 0; i < 60 && guest.state() == ClientState::Connected; ++i, ahead += 250 * kMs) play();
    check(guest.state() == ClientState::Disconnected && guest.last_reason() == DisconnectReason::Timeout, "a server nobody speaks for is given up as before");
}

// The host's phone stopped the app: his guests wait kAwaySeconds, and he goes on at the same port.
JAGE_TEST(lifecycle, the_guests_of_a_host_that_is_away_wait) {
    if (!jage::test::require_udp()) return;
    World w(2);
    UdpLink listen, link;
    check(listen.open(Address::ipv4(127, 0, 0, 1, 0)) && link.open(Address::ipv4(127, 0, 0, 1, 0)), "sockets");
    w.server->add_link(listen);
    Client guest(link, w.config);
    const Address at = listen.local_address();
    const auto run = [&](const auto& done) {
        for (int i = 0; i < 2000 && !done(); ++i) {
            w.step(kMs, guest);
            platform::sleep_ns(kMs);
        }
        return done();
    };
    const auto alone = [&](int seconds) {
        for (int i = 0; i < seconds * 10; ++i) guest.update(w.now += 100 * kMs);
    };
    check(guest.connect(w.token(1), w.now, at) && run([&] { return guest.state() == ClientState::Connected && w.server->client_count() == 1; }), "connects over UDP");
    w.server->set_away(true);
    platform::sleep_ns(1'100 * kMs);
    alone(50);
    check(guest.state() == ClientState::Connected && guest.server_stood_ns() > 40'000 * kMs, "50 s away are no loss, and the guest knows");
    w.server->set_away(false);
    check(listen.local_address() == at, "back after more than a second it listens at the same port");
    check(run([&] { return guest.server_stood_ns() < 0; }) && guest.state() == ClientState::Connected && w.server->client_count() == 1, "the same connection goes on");
    w.server->set_away(true);
    platform::sleep_ns(50 * kMs);
    alone(static_cast<int>(kAwaySeconds) + 2);
    check(guest.state() == ClientState::Disconnected && guest.last_reason() == DisconnectReason::Timeout, "longer than kAwaySeconds is a loss");
}

namespace {
// A relay provider between two peers: datagrams by receiver, as Steam's own thread holds them.
struct Provider {
    struct End {
        Provider* provider = nullptr;
        std::uint64_t self = 0;
    };
    std::mutex mutex;
    std::map<std::uint64_t, std::deque<std::pair<std::uint64_t, std::vector<std::uint8_t>>>> waiting;
    static std::uint32_t receive(void* context, std::uint64_t* peer, std::uint8_t* bytes, std::uint32_t size) {
        const End& end = *static_cast<End*>(context);
        const std::lock_guard lock(end.provider->mutex);
        auto& q = end.provider->waiting[end.self];
        if (q.empty() || q.front().second.size() > size) return 0;
        *peer = q.front().first;
        const auto n = static_cast<std::uint32_t>(q.front().second.size());
        std::copy(q.front().second.begin(), q.front().second.end(), bytes);
        q.pop_front();
        return n;
    }
    static void send(void* context, std::uint64_t peer, const std::uint8_t* bytes, std::uint32_t size) {
        const End& end = *static_cast<End*>(context);
        const std::lock_guard lock(end.provider->mutex);
        end.provider->waiting[peer].emplace_back(end.self, std::vector<std::uint8_t>(bytes, bytes + size));
    }
    // what the game thread does each frame
    static void pump(End& end, RelayLink& link) {
        std::array<std::uint8_t, kMinDatagram> b{};
        std::uint64_t peer = 0;
        while (const std::uint32_t n = receive(&end, &peer, b.data(), static_cast<std::uint32_t>(b.size()))) (void)link.feed(peer, std::span(b).first(n));
        while (const std::uint32_t n = link.take(peer, b)) send(&end, peer, b.data(), n);
    }
};
}  // namespace

// Over a relay the game thread moves the datagrams; with the provider's own functions either end is spoken for while it stands.
JAGE_TEST(lifecycle, a_relay_holds_both_ends_with_its_providers_exchange) {
    Provider provider;
    Provider::End host_end{&provider, 70}, guest_end{&provider, 71};
    RelayLink host(70), link(71);
    const Key key = test_key(9);
    ServerConfig sc;
    sc.token_keys = {{0, key}};
    sc.check_server_address = false;
    sc.unix_seconds = &fake_unix;
    Server server(sc);
    server.add_link(host);
    g_unix = 1'800'000'000;
    const Address at = RelayLink::address(70);
    TokenRequest r;
    r.client_id = 71;
    r.now_unix = g_unix;
    r.servers = {&at, 1};
    std::array<std::uint8_t, kConnectTokenBytes> token{};
    check(issue_connect_token(key, r, token) && host.admit(71, token) && link.admit(70, token), "the provider names both");
    Client guest(link, {});
    std::int64_t now = 1000 * kMs;
    const auto run = [&](bool host_runs, bool guest_runs, int ms) {
        for (int t = 0; t < ms; t += 20) {
            now += 20 * kMs;
            if (host_runs) Provider::pump(host_end, host), server.update(now), Provider::pump(host_end, host);
            else server.keep_alive(now);
            if (guest_runs) Provider::pump(guest_end, link), guest.update(now), Provider::pump(guest_end, link);
            else guest.keep_alive(now);
        }
        return guest.state() == ClientState::Connected && server.client_count() == 1;
    };
    check(guest.connect(token, now) && run(true, true, 1000), "connects over the relay");
    check(!host.any_thread() && !link.any_thread(), "without an exchange only the game thread moves its datagrams");
    host.set_exchange({&Provider::receive, &Provider::send, &host_end});
    link.set_exchange({&Provider::receive, &Provider::send, &guest_end});
    check(host.any_thread() && link.any_thread(), "with it any thread may");
    check(run(false, true, 30'000) && guest.server_stood_ns() > 29'000 * kMs, "a host that stands for 30 s keeps its guest");
    check(run(true, false, 30'000), "a guest that stands for 30 s stays");
    check(run(true, true, 1000) && guest.server_stood_ns() < 0, "both go on");
    host.set_exchange({});
    check(!run(false, true, 12'000) && guest.last_reason() == DisconnectReason::Timeout, "without the exchange the guest gives a standing host up");
}

// The server decides how long an admitted client that is away keeps its place; one it has not admitted has the token's timeout.
JAGE_TEST(lifecycle, a_dedicated_server_limits_how_long_an_away_client_keeps_its_place) {
    struct Case { std::uint32_t setting; bool admitted; int kept, lost; };
    for (const Case& c : {Case{kServerAwaySeconds, false, 9, 12}, Case{kServerAwaySeconds, true, 19, 22}, Case{45, true, 44, 47}, Case{5, true, 9, 12}, Case{600, true, 59, 62}}) {
        World w(2, {}, c.setting);
        LoopbackLink link(w.hub, 100);
        Client a(link, w.config);
        check(connect(w, a, 1), "connects");
        if (c.admitted) w.server->admit(0);
        a.set_away(true);
        const std::string what = std::to_string(c.setting) + (c.admitted ? " s, admitted: " : " s, not admitted: ");
        check(!stand(w, c.kept) && w.server->client_stood_ns(0) > 0, what + "kept for " + std::to_string(c.kept) + " s");
        check(stand(w, c.lost - c.kept), what + "gone after " + std::to_string(c.lost) + " s");
    }
}

// A packet whose frames are malformed changes nothing, neither what it says of its owner nor how long the server waits for him.
JAGE_TEST(lifecycle, a_malformed_packet_says_nothing_of_its_owner) {
    const std::array<std::uint8_t, 3> cut{static_cast<std::uint8_t>(FrameType::Away), static_cast<std::uint8_t>(FrameType::Standing), static_cast<std::uint8_t>(FrameType::Disconnect)};
    Session reader(Config{}, 0);
    Control c;
    check(!reader.read(1, cut, 0, c) && !c.away && !c.standing, "the reader hands out nothing of it");
    World w(2);
    LoopbackLink link(w.hub, 100);
    TapLink tap(link);
    Client a(tap, w.config);
    const auto token = w.token(1);
    ConnectToken t;
    check(parse_connect_token(token, t) && a.connect(token, w.now), "starts");
    for (int i = 0; i < 200 && a.state() != ClientState::Connected; ++i) w.step(kMs, a);
    Key session{};
    check(a.state() == ClientState::Connected && session_c2s(tap, t, session), "connects");
    w.server->admit(0);
    std::array<std::uint8_t, kMaxDatagram> d{};
    const std::size_t n = seal_packet(PacketType::Payload, 0, 1ull << 60, session, w.config.protocol_id, cut, d);
    check(n != 0 && link.send(Address::local(1), std::span<const std::uint8_t>(d.data(), n)), "the packet leaves");
    w.server->update(w.now += kMs);
    check(w.server->stats().dropped_malformed == 1 && w.server->client_stood_ns(0) < 0, "its client is not away");
    check(stand(w, 12), "and has the token's timeout");
}

// The system tells of the resume on a thread of its own: a reader on another one sees the address the link was opened at.
JAGE_TEST(lifecycle, a_link_that_opens_again_keeps_its_address_for_every_reader) {
    if (!jage::test::require_udp()) return;
    UdpLink link;
    check(link.open(Address::ipv4(127, 0, 0, 1, 0)), "opens");
    const Address at = link.local_address();
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0}, wrong{0};
    jage::test::Thread reader([&] {
        while (!stop.load()) {
            if (!(link.local_address() == at)) ++wrong;
            ++reads;
        }
    });
    while (reads.load() == 0) platform::sleep_ns(kMs);
    for (int i = 0; i < 200; ++i) link.reopen(true);
    stop = true;
    reader.join();
    check(wrong.load() == 0 && link.local_address() == at, std::to_string(wrong.load()) + " of " + std::to_string(reads.load()) + " reads saw another address");
}

// A client that said it is away is waited for instead of the token's timeout, goes on from a fresh socket and is told when it was longer.
JAGE_TEST(lifecycle, a_client_that_said_it_is_away_is_waited_for) {
    if (!jage::test::require_udp()) return;
    World w(2, {}, kAwaySeconds);
    UdpLink server_link, link;
    check(server_link.open(Address::ipv4(127, 0, 0, 1, 0)) && link.open(Address::ipv4(127, 0, 0, 1, 0)), "sockets");
    w.server->add_link(server_link);
    Client a(link, w.config);
    const auto run = [&](const auto& done) {
        for (int i = 0; i < 2000 && !done(); ++i) {
            w.step(kMs, a);
            platform::sleep_ns(kMs);
        }
        return done();
    };
    check(a.connect(w.token(1), w.now, server_link.local_address()), "starts");
    check(run([&] { return a.state() == ClientState::Connected && w.server->client_count() == 1; }), "connects over UDP");
    w.server->admit(0);
    const std::uint16_t port = link.local_address().port;
    a.set_away(true);
    platform::sleep_ns(1'100 * kMs);
    check(!stand(w, 30) && w.server->client_count() == 1, "30 s away are no loss");
    a.set_away(false);
    check(link.local_address().port != port, "back after more than a second it has a fresh socket");
    check(run([&] { return w.server->stats().migrations == 1; }) && a.state() == ClientState::Connected, "the server follows it there");
    check(stand(w, 12), "back again it is held to the token's timeout");
    check(run([&] { return a.state() == ClientState::Disconnected; }) && a.last_reason() == DisconnectReason::Timeout, "and is told");
    check(a.connect(w.token(2), w.now, server_link.local_address()), "starts again");
    check(run([&] { return a.state() == ClientState::Connected && w.server->client_count() == 1; }), "connects again");
    w.server->admit(0);
    a.set_away(true);
    platform::sleep_ns(50 * kMs);
    check(stand(w, static_cast<int>(kAwaySeconds) + 5), "longer than kAwaySeconds is a loss");
}

// The client's address changes: the server validates the new path, moves the connection and nothing is lost.
JAGE_TEST(migration, address_change) {
    World w(2);
    LoopbackLink base(w.hub, 100);
    TapLink tap(base);
    Client c(tap, w.config);
    check(connect(w, c, 9), "connects");
    const Address before = w.server->client_address(0);
    base.rebind(555);
    std::uint32_t sent = 0;
    std::vector<std::uint32_t> got;
    Event e;
    for (int i = 0; i < 2000; ++i) {
        if (i % 10 == 0 && sent < 100 && c.send(0, numbered(sent, 300)) == SendResult::Queued) ++sent;
        w.step(kMs, c);
        std::uint32_t index = 0;
        while (w.server->poll(e))
            if (e.kind == Event::Kind::Message && intact(e.data, index)) got.push_back(index);
    }
    check(c.state() == ClientState::Connected && w.server->client_address(0) == Address::local(555) && !(before == Address::local(555)), "the server follows the new address");
    check(w.server->stats().migrations == 1 && w.server->connection_stats(0).migrations == 1, "one migration, counted");
    check(got.size() == 100 && std::is_sorted(got.begin(), got.end()), "every message across the change arrives in order");

    const std::uint64_t replays = w.server->stats().dropped_replay;
    LoopbackLink attacker(w.hub, 777);
    for (std::size_t i = tap.sent.size() - 5; i < tap.sent.size(); ++i) (void)attacker.send(Address::local(1), tap.sent[i]);
    Bytes forged = tap.sent[tap.sent.size() - 1];
    forged[forged.size() - 3] ^= 0x40;
    forged[0] = static_cast<std::uint8_t>((forged[0] & 0x8f) | 0x70);
    (void)attacker.send(Address::local(1), forged);
    for (int i = 0; i < 200; ++i) w.step(kMs, c);
    check(w.server->stats().dropped_replay > replays, "a replayed packet from another address is dropped");
    check(w.server->client_address(0) == Address::local(555) && w.server->stats().migrations == 1, "no migration to the attacker");
}

// Reliable ordered under 100 ms RTT and 2 percent loss: every message once, in order, intact, both ways.
JAGE_TEST(reliable_ordered, d21) {
    World w(2);
    Lossy l(w, 1, profile("d21"), 11);
    check(l.connect(1), "connects through the d21 profile");
    Stream up, down;
    exchange(w, l.client, 0, 600, &mixed_size, up, down, 5 * kMs);
    for (Stream* s : {&up, &down}) {
        check(s->corrupt == 0 && s->got.size() == 600, "every message arrives intact");
        bool in_order = true;
        for (std::uint32_t i = 0; i < s->got.size(); ++i) in_order = in_order && s->got[i] == i;
        check(in_order, "in send order, none twice");
    }
    check(l.client.connection_stats().messages_resent > 0 && l.client.connection_stats().packets_lost > 0, "losses happened and were repaired");
}

// Reliable unordered: every message once, and a lost message does not hold back the ones behind it.
JAGE_TEST(reliable_unordered, d21) {
    World w(2);
    Lossy l(w, 1, profile("d21"), 12);
    check(l.connect(1), "connects");
    Stream up, down;
    exchange(w, l.client, 2, 600, &mixed_size, up, down, 5 * kMs);
    for (Stream* s : {&up, &down}) {
        std::vector<std::uint32_t> sorted = s->got;
        std::sort(sorted.begin(), sorted.end());
        bool once = sorted.size() == 600;
        for (std::uint32_t i = 0; once && i < sorted.size(); ++i) once = sorted[i] == i;
        check(s->corrupt == 0 && once, "every message exactly once, intact");
        check(!std::is_sorted(s->got.begin(), s->got.end()), "delivery overtakes a lost message (no head-of-line blocking)");
    }
}

// Unreliable sequenced: newest wins, never a duplicate or an older message after a newer one; stale queued messages expire.
JAGE_TEST(unreliable_sequenced, mobile) {
    World w(2);
    Lossy l(w, 1, profile("mobile"), 13);
    check(l.connect(1), "connects");
    Stream up, down;
    exchange(w, l.client, 1, 600, &mixed_size, up, down, 33 * kMs);
    for (Stream* s : {&up, &down}) {
        bool increasing = true;
        for (std::size_t i = 1; i < s->got.size(); ++i) increasing = increasing && s->got[i] > s->got[i - 1];
        std::printf("unreliable_sequenced: %zu of 600 delivered under the mobile profile\n", s->got.size());
        check(s->corrupt == 0 && increasing, "strictly increasing and intact despite duplication and reordering");
        check(s->got.size() > 480 && s->got.size() < 600, "at 30 Hz four in five snapshots of up to three fragments arrive; lost ones are not resent");
    }
    Config tight;
    tight.bandwidth_kbps = 64;
    World w2(2, tight);
    LoopbackLink lb(w2.hub, 100);
    Client c(lb, w2.config);
    check(connect(w2, c, 1), "connects");
    std::uint64_t late = 0, got = 0;
    for (std::uint32_t i = 0; i < 1000; ++i) {
        Bytes m = numbered(i, 1000);
        const std::int64_t stamp = w2.now;
        std::memcpy(m.data() + 8, &stamp, 8);
        (void)c.send(1, m);
        w2.step(5 * kMs, c);
        Event e;
        while (w2.server->poll(e)) {
            if (e.kind != Event::Kind::Message || e.data.size() < 16) continue;
            std::int64_t t = 0;
            std::memcpy(&t, e.data.data() + 8, 8);
            ++got;
            if (w2.now - t > 250 * kMs) ++late;
        }
    }
    check(c.connection_stats().messages_dropped > 0 && got > 0 && late == 0, "under a tight budget expired snapshots are dropped, never delivered late");
}

namespace {
constexpr std::size_t kSizes[] = {8, 1023, 1024, 1025, 2048, 2049, 100 * 1024, 256 * 1024};
std::size_t boundary_size(std::uint32_t i) { return kSizes[i % 8]; }
}  // namespace

// Fragmentation: boundary and maximum sizes over loss, the size limit, and the receiver's reassembly limits.
JAGE_TEST(fragmentation, sizes_and_limits) {
    World w(2);
    Lossy l(w, 1, profile("d21"), 14);
    check(l.connect(1), "connects");
    for (std::uint8_t channel : {std::uint8_t{0}, std::uint8_t{1}}) {
        Stream up, down;
        exchange(w, l.client, channel, 8, &boundary_size, up, down, 300 * kMs);
        check(up.corrupt == 0 && down.corrupt == 0, "reassembled messages are intact");
        if (channel == 0) check(up.got.size() == 8 && down.got.size() == 8, "reliable: every size up to the maximum arrives");
        else check(!up.got.empty() && !down.got.empty(), "unreliable: fragmented snapshots arrive");
    }
    check(l.client.send(0, Bytes(256 * 1024 + 1)) == SendResult::TooLarge, "above the channel maximum is refused");
    check(l.client.connection_stats().fragments_sent > 300, "large messages went out as fragments");

    Config cfg;
    cfg.channels[0].buffer_bytes = 64 * 1024;
    cfg.channels[0].max_message_bytes = 64 * 1024;
    Session s(cfg, 0);
    Control ctl;
    std::uint64_t seq = 0;
    auto frame = [&](std::uint8_t channel, std::uint64_t id, std::uint64_t total, std::uint64_t index, std::size_t len) {
        Bytes p(len + 64);
        wire::Writer wr(p);
        wr.u8(static_cast<std::uint8_t>(FrameType::Fragment));
        wr.u8(channel);
        wr.varint(id);
        wr.varint(total);
        wr.varint(index);
        wr.varint(len);
        wr.zeros(len);
        return s.read(seq++, std::span<const std::uint8_t>(p.data(), wr.size()), 0, ctl);
    };
    check(!frame(0, 0, 65 * 1024, 0, kFragmentBytes), "a total above the maximum is refused");
    check(!frame(0, 0, 4000, 9, kFragmentBytes), "an index beyond the count is refused");
    check(!frame(0, 0, 4000, 1, 100), "a short middle fragment is refused");
    check(!frame(9, 0, 4000, 0, kFragmentBytes), "an unknown channel is refused");
    for (std::uint64_t id = 0; id < 200; ++id) (void)frame(0, id, 60 * 1024, 0, kFragmentBytes);
    check(s.stats(0).receive_buffered_bytes <= 64 * 1024 && s.violations() > 4, "partial messages never exceed the reassembly budget");
}

JAGE_TEST(lifecycle, disconnect_code_survives_two_lost_packets) {
    for (const std::uint16_t code : {std::uint16_t{0}, std::uint16_t{0xf123}, std::uint16_t{0xffff}}) {
        World world(1);
        LoopbackLink link(world.hub, 100);
        Client client(link, world.config);
        check(connect(world, client, 1), "the client connects");
        Event event;
        while (client.poll(event)) {}
        while (world.server->poll(event)) {}
        Address from;
        std::array<std::uint8_t, kMaxDatagram> packet{};
        while (link.receive(from, packet) > 0) {}
        world.server->disconnect(client.client_index(), code);
        check(link.receive(from, packet) > 0 && link.receive(from, packet) > 0, "the first two disconnect packets are lost");
        client.update(world.now + kMs);
        std::uint32_t disconnects = 0;
        while (client.poll(event)) {
            if (event.kind != Event::Kind::Disconnected) continue;
            ++disconnects;
            check(event.reason == DisconnectReason::Requested && event.game_code == code, "the third packet preserves the reason and full game code");
        }
        check(disconnects == 1 && client.state() == ClientState::Disconnected, "exactly one disconnect event arrives");
        check(link.receive(from, packet) == 0, "there were exactly three disconnect packets");
        check(world.server->poll(event) && event.kind == Event::Kind::Disconnected && event.game_code == code, "the server event records the same code");
    }
}
