// Server authority: hostile commands and events sent through a client's real transport never reach the server's simulation.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <latch>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "internal.hpp"
#include "raw_client.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/time.hpp"
#include "test_provider.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/bench.hpp"
#include "jage/net/transport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/interest.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct AuthAim {
    float yaw = 0;
    float power = 0;
};
JAGE_SCHEMA_TRAITS(AuthAim);
struct AuthMark {
    float power = 0;
};
JAGE_SCHEMA_TRAITS(AuthMark);
struct AuthShot {
    std::int8_t level = 0;
    AuthMark aim{};
};
JAGE_SCHEMA_TRAITS(AuthShot);
struct AuthMarks {
    schema::Buffer<AuthMark> marks{};
};
JAGE_SCHEMA_TRAITS(AuthMarks);
JAGE_STRUCT_IMPL(AuthMark, 1) {
    b.internal();
    JAGE_FIELD(power).range(0, 1);
}
JAGE_EVENT_IMPL(AuthShot, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(level).range(-3, 3);
    JAGE_FIELD(aim);
}
JAGE_COMPONENT_IMPL(AuthMarks, 1) {
    b.internal();
    JAGE_FIELD(marks);
}
// one field of each quantised kind a client may send: bits over a range and steps over any value, in floats, doubles and three lanes
struct AuthGrid {
    float bits_f = 0;
    double bits_d = 0;
    double steps_d = 0;
    schema::Vec3 steps_v{};
};
JAGE_SCHEMA_TRAITS(AuthGrid);
JAGE_EVENT_IMPL(AuthGrid, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(bits_f).replicated().quantize(10, 0, 100);
    JAGE_FIELD(bits_d).replicated().quantize(20, -1, 1);
    JAGE_FIELD(steps_d).replicated().quantize_step(0.001);
    JAGE_FIELD(steps_v).replicated().quantize_step(0.01);
}
JAGE_EVENT_IMPL(AuthAim, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(yaw);
    JAGE_FIELD(power).range(0, 1);
}

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;
const float kNaN = std::numeric_limits<float>::quiet_NaN();

LocalHostOptions sea_host(std::uint32_t clients, std::int64_t& now, std::uint32_t npcs = 0) {
    LocalHostOptions o;
    o.clients = clients;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [npcs](Session& s) {
        SeaRules rules;
        rules.npcs = npcs;
        rules.push_every = 0;
        install_sea(s, rules);
    };
    return o;
}

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

// The server steps while the clients' replication stands still: only what a test sends by hand reaches the server.
void run_server(LocalHost& host, std::int64_t& now, std::uint32_t frames) {
    for (std::uint32_t f = 0; f < frames; ++f) {
        now += kFrame;
        for (std::size_t i = 0; i < host.client_count(); ++i) host.client(i).transport_client()->update(now);
        host.server().update(now);
    }
}

ecs::Entity ship_of(ecs::World& w, std::int32_t connection) {
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetOwner>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.get_read<NetOwner>()[i].connection == connection) found = v.entities()[i];
    });
    return found;
}

std::int32_t connection_of(Session& client) { return client.client()->connection_id(); }

// The image a hostile client writes by hand: the value's own bytes, without the capture that makes every float lane finite.
std::vector<std::uint8_t> forged_image(const Program& p, const void* value) {
    std::vector<std::uint8_t> image;
    capture(p, value, image);
    std::memcpy(image.data(), value, p.type->size);
    return image;
}

// A command message as a hostile client writes it: helm values for `count` ticks from `first`, for the ghost `ghost`, in `groups` groups.
std::vector<std::uint8_t> helm_commands(std::int32_t ghost, std::uint32_t first, std::uint32_t count, const SeaHelm& helm, std::uint32_t groups = 1) {
    const Program* p = full_program(ecs::type_id<SeaHelm>());
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Commands), 8);
    w.varint(0);
    w.write(0, 32);
    w.varint(0);  // timeline
    w.varint(0);
    w.varint(0);
    w.varint(groups);
    const std::vector<std::uint8_t> image = forged_image(*p, &helm);
    for (std::uint32_t g = 0; g < groups; ++g) {
        w.varint(static_cast<std::uint32_t>(ghost));
        w.write(ecs::type_id<SeaHelm>(), 64);
        w.varint(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            w.varint(i == 0 ? first : 1u);
            encode(*p, i == 0 ? nullptr : image.data(), image.data(), w);
        }
    }
    std::vector<std::uint8_t> out;
    w.copy_to(out);
    return out;
}

// Sets a float field of a component value by its schema name when the type has it.
void set_float(std::uint64_t type, void* value, std::string_view name, float v) {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return;
    for (const schema::Field& f : t->fields)
        if (f.name == name && f.kind == schema::Kind::F32) std::memcpy(static_cast<std::uint8_t*>(value) + f.offset, &v, sizeof v);
}

std::vector<std::uint8_t> character_commands(std::int32_t ghost, std::uint32_t first, std::uint32_t count, const void* command) {
    const std::uint64_t type = ecs::type_id<CharacterCommand>();
    const Program* p = full_program(type);
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Commands), 8);
    w.varint(0);
    w.write(0, 32);
    w.varint(0);  // timeline
    w.varint(0);
    w.varint(0);
    w.varint(1);
    w.varint(static_cast<std::uint32_t>(ghost));
    w.write(type, 64);
    w.varint(count);
    std::vector<std::uint8_t> image;
    capture(*p, command, image);
    for (std::uint32_t i = 0; i < count; ++i) {
        w.varint(i == 0 ? first : 1u);
        encode(*p, i == 0 ? nullptr : image.data(), image.data(), w);
    }
    std::vector<std::uint8_t> out;
    w.copy_to(out);
    return out;
}

void send(Session& client, std::uint8_t channel, const std::vector<std::uint8_t>& message) {
    (void)client.transport_client()->send(channel, message);
}

}  // namespace

// A NaN turn and a throttle of 1e30 (range 0 to 1) are refused and counted; the server's ship keeps finite, bounded steering.
JAGE_TEST(authority, a_non_finite_or_out_of_range_input_never_reaches_the_server_entity) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = ship_of(sw, connection_of(host.client(0)));
    check(sw.alive(ship), "the client's ship is on the server");
    const std::int32_t ghost = host.server().server()->ghost_info(ship).id;
    const ServerStats& stats = host.server().server()->stats();
    const std::uint64_t invalid = stats.inputs_invalid;
    for (std::uint32_t f = 0; f < 20; ++f) {
        const NetTick t = host.server().server()->tick();
        send(host.client(0), kChannelSnapshot, helm_commands(ghost, t.value + 1, 1, SeaHelm{kNaN, 1e30f, {}}));
        run_server(host, now, 2);
        const SeaHelm* h = sw.get_read<SeaHelm>(ship);
        const scene::Transform* tr = sw.get_read<scene::Transform>(ship);
        check(std::isfinite(h->turn) && h->throttle >= 0 && h->throttle <= 1, "the server's helm keeps a finite turn and a throttle in its range");
        check(std::isfinite(tr->position.x) && std::isfinite(tr->position.z), "and the ship a finite position");
    }
    std::printf("  %llu invalid inputs counted\n", static_cast<unsigned long long>(stats.inputs_invalid - invalid));
    check(stats.inputs_invalid > invalid, "the refused inputs are counted");
}

namespace {

// A message of one quantised lane changed by a crafted delta of the grid's integer: the bytes a hostile client writes by hand.
std::vector<std::uint8_t> crafted(std::uint64_t type, std::size_t op_index, std::uint32_t lane, std::int64_t delta) {
    const Program* p = full_program(type);
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
    w.write(type, 64);
    for (std::size_t i = 0; i < p->ops.size(); ++i) {
        w.bit(i == op_index);
        if (i != op_index) continue;
        for (std::uint32_t l = 0; l < p->ops[i].lanes; ++l) {
            w.bit(l == lane);
            if (l != lane) continue;
            w.bit(true);
            if (p->ops[i].code == FieldCode::Stepped && p->ops[i].f64) w.packed_varint(zigzag(delta));
            else w.packed(zigzag(delta), 64);
        }
    }
    std::vector<std::uint8_t> out;
    w.copy_to(out);
    return out;
}

}  // namespace

JAGE_TEST(wire_format, snapshot_ghost_ids_must_increase_within_the_signed_range) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 0.5);
    (void)host.server().simulation().set_time_scale(0);
    run(host, now, 0.1);  // drain the server's own snapshots
    const ClientStats& stats = host.client(0).client()->stats();
    const auto despawns = [&](std::uint64_t delta, bool valid) {
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Snapshot), 8);
        w.varint(host.server().server()->tick().value);
        w.varint(1);  // timeline
        w.varint(0);
        w.svarint(0);
        w.varint(0);
        w.varint(0);  // layers
        w.varint(2);
        w.varint(24);
        w.varint(delta);
        w.varint(0);  // spawns
        w.varint(0);  // updates
        std::vector<std::uint8_t> bytes;
        w.copy_to(bytes);
        const auto accepted = stats.snapshots, refused = stats.malformed;
        check(host.server().transport_server()->send(0, kChannelSnapshot, bytes) == net::SendResult::Queued, "the snapshot queues");
        run(host, now, 0.1);
        check(stats.snapshots == accepted + (valid ? 1u : 0u) && stats.malformed == refused + (valid ? 0u : 1u),
              valid ? "the largest ghost id is valid" : "an invalid difference rejects the whole snapshot");
    };
    despawns(0, false);
    despawns(0x1'0000'0001ull, false);
    despawns(INT32_MAX - 24u + 1u, false);
    despawns(INT32_MAX - 24u, true);
}

// Crafted deltas at the range limits of every quantised field kind, and of the built-in Transform's scale, which no client may send
// as an event: the decode refuses each sum outside the field's integers before any arithmetic overflows, and takes the edges themselves.
JAGE_TEST(authority, crafted_quantised_deltas_at_the_range_limits_are_refused_before_they_overflow) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    const Program* p = full_program(ecs::type_id<AuthGrid>());
    check(p != nullptr && p->ops.size() == 4 && std::all_of(p->ops.begin(), p->ops.end(), [](const FieldOp& op) { return op.code == FieldCode::Quantized || op.code == FieldCode::Stepped; }),
          "the event has four quantised fields");
    if (p == nullptr || p->ops.size() != 4) return;
    const ServerStats& stats = host.server().server()->stats();
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max(), kMin = std::numeric_limits<std::int64_t>::min();
    std::uint64_t outside = 0;
    for (std::size_t i = 0; i < p->ops.size(); ++i) {
        const FieldOp& op = p->ops[i];
        // the base is the default 0: its integer is 0 on a step grid and -min / step over a range
        const std::int64_t base = op.code == FieldCode::Quantized ? static_cast<std::int64_t>(std::nearbyint(-op.min * op.scale)) : 0;
        const std::int64_t top = op.code == FieldCode::Quantized ? (std::int64_t{1} << op.bits) - 1 : 8'999'999'999'999'999'999LL;
        const std::int64_t bottom = op.code == FieldCode::Quantized ? 0 : -8'999'999'999'999'999'999LL;
        for (std::uint32_t lane = 0; lane < op.lanes; ++lane) {
            for (const std::int64_t delta : {kMax, kMin, top - base + 1, bottom - base - 1}) {
                const std::uint64_t refused = stats.events_refused, received = stats.events_received, invalid = stats.inputs_invalid;
                send(host.client(0), kChannelReliable, crafted(ecs::type_id<AuthGrid>(), i, lane, delta));
                run_server(host, now, 2);
                ++outside;
                check(stats.events_refused == refused + 1 && stats.events_received == received && stats.inputs_invalid == invalid,
                      "field " + std::to_string(i) + " lane " + std::to_string(lane) + ": a delta of " + std::to_string(delta) + " is refused at decode");
            }
            for (const std::int64_t delta : {top - base, bottom - base}) {
                const std::uint64_t received = stats.events_received;
                send(host.client(0), kChannelReliable, crafted(ecs::type_id<AuthGrid>(), i, lane, delta));
                run_server(host, now, 2);
                const bool ranged = op.code == FieldCode::Quantized;
                check(!ranged || stats.events_received == received + 1, "field " + std::to_string(i) + ": the range's edge is taken");
            }
        }
    }
    // the built-in Transform is no event a client may send: refused by its route
    const Program* t = full_program(ecs::type_id<scene::Transform>());
    std::size_t scale = 0;
    for (std::size_t i = 0; t != nullptr && i < t->ops.size(); ++i) if (t->ops[i].offset == offsetof(scene::Transform, scale)) scale = i;
    const std::uint64_t refused = stats.events_refused;
    send(host.client(0), kChannelReliable, crafted(ecs::type_id<scene::Transform>(), scale, 0, kMax));
    run_server(host, now, 2);
    std::printf("  %llu crafted deltas outside their field refused at decode\n", static_cast<unsigned long long>(outside));
    check(t != nullptr && scale != 0 && stats.events_refused == refused + 1, "a Transform event with an overflowing scale is refused by its route");
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "refusals at decode are no schema violations: the client stays");
}

// A connection whose version has not come yet: its event is refused, not applied, and without a version it is closed after
// version_seconds as a protocol violation.
JAGE_TEST(authority, nothing_a_client_sends_before_its_version_is_applied) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    replication::testing::raw_connect(host, 0, now);
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Connected; ++f) run_server(host, now, 1);
    const ServerStats& stats = host.server().server()->stats();
    const std::uint64_t received = stats.events_received, refused = stats.events_refused;
    send(host.client(0), kChannelReliable, crafted(ecs::type_id<AuthGrid>(), 0, 0, 1));
    // the server takes it at its next step, which a 30 Hz server reaches within 3 frames of 60 Hz
    for (std::uint32_t f = 0; f < 6 && stats.events_refused == refused; ++f) run_server(host, now, 1);
    check(stats.events_received == received && stats.events_refused == refused + 1, "the event before the version is refused");
    run_server(host, now, 60 * 4);
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "within version_seconds the connection stays");
    run_server(host, now, 60 * 2);
    check(host.client(0).transport_client()->state() == net::ClientState::Disconnected && host.client(0).transport_client()->last_reason() == net::DisconnectReason::ProtocolError,
          "after it, a connection without a version is closed as a protocol violation");
}

JAGE_TEST(authority, the_welcome_queues_one_version_before_an_owner_send_on_either_thread) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    Session& client = host.client(0);
    net::Client& transport = *client.transport_client();
    net::Server& server = *host.server().transport_server();
    for (int i = 0; i < 2; ++i) {
        client.update_transport(now += kFrame);
        server.update(now);
    }
    check(transport.state() == net::ClientState::SendingResponse && server.client_count() == 1, "the server accepted and its welcome waits");
    std::latch start(2);
    std::thread keeper([&] {
        start.arrive_and_wait();
        transport.keep_alive(now);
    });
    start.arrive_and_wait();
    transport.update(now);
    const std::uint8_t marker[] = {0xff};
    check(transport.send(kChannelReliable, marker) == net::SendResult::Queued, "the owner's first send");
    keeper.join();
    client.update_transport(now);
    for (int i = 0; i < 10; ++i) {
        server.update(now += kFrame);
        transport.keep_alive(now);
    }
    net::Event e;
    int messages = 0;
    while (server.poll(e)) {
        if (e.kind != net::Event::Kind::Message) continue;
        check(e.channel == kChannelReliable, "both reliable");
        if (++messages == 1) {
            check(e.data.size() == 41 && e.data.front() == static_cast<std::uint8_t>(detail::Msg::Version), "the version precedes the owner's message");
        } else {
            check(e.data.size() == 1 && e.data.front() == marker[0], "only the owner's message follows");
        }
    }
    check(messages == 2 && transport.connection_stats().messages_sent == 2 && server.stats().connects == 1, "one copy of each on one connection");
}

JAGE_TEST(authority, a_client_silent_since_the_response_is_closed_after_five_seconds) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    replication::testing::raw_connect(host, 0, now);
    Session& server = host.server();
    net::Client& transport = *host.client(0).transport_client();
    for (int i = 0; i < 10 && server.transport_server()->client_count() == 0; ++i) {
        transport.update(now += kFrame);
        server.update(now);
    }
    check(transport.state() == net::ClientState::SendingResponse && server.transport_server()->client_count() == 1, "only the response reached the server");
    for (int i = 0; i < 299; ++i) server.update(now += kFrame);
    check(server.transport_server()->client_count() == 1, "still connected just before five seconds");
    for (int i = 0; i < 8; ++i) server.update(now += kFrame);
    transport.update(now);
    check(server.transport_server()->client_count() == 0 && transport.last_reason() == net::DisconnectReason::ProtocolError, "the same five second deadline");
}

JAGE_TEST(authority, a_loading_client_reads_one_version_refusal_on_return) {
    std::int64_t now = 0;
    LocalHostOptions options = sea_host(1, now);
    options.server.game_version = 2;
    options.client.game_version = 1;
    LocalHost host(options);
    Session& client = host.client(0);
    net::Client& transport = *client.transport_client();
    client.update_transport(now);
    const auto stand = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            host.server().update(now += kFrame);
            if (i % 6 == 0) transport.keep_alive(now);
        }
    };
    stand(60);
    check(host.server().server()->stats().versions_refused == 1, "the server refused the version in the first second");
    stand(7 * 60);
    client.update(now);
    const NetConnection& connection = *client.world().get_read<NetConnection>(client.client()->connection());
    check(connection.state == NetLinkState::Disconnected && connection.reason == NetDisconnectReason::VersionMismatch, "the first owner update reads the close");
    check(client.client()->version_status() == NetVersionStatus::UpdateRequired, "the version reply reached the owner before the close");
    int closes = 0;
    for (int i = 0; i < 3; ++i) {
        client.update(now += 40'000'000);
        for (const NetConnectionEvent& e : client.client()->connection_events())
            if (e.state == NetLinkState::Disconnected && e.reason == NetDisconnectReason::VersionMismatch) ++closes;
    }
    check(closes == 1 && transport.connection_stats().messages_sent == 1 && host.server().transport_server()->stats().connects == 1,
          "one refused version, one close event, no second connection");
}

JAGE_TEST(authority, each_connect_takes_its_own_version_and_keeps_the_previous_close) {
    std::int64_t now = 0;
    net::LoopbackHub hub;
    SessionOptions so;
    so.clock = [&] { return now; };
    so.server.game_version = 1;
    Session first(so);
    so.server.game_version = 2;
    Session second(so);
    check(first.listen_loopback(hub, 1) && second.listen_loopback(hub, 2), "both servers listen");
    SessionOptions co;
    co.clock = so.clock;
    co.role = NetRole::Client;
    co.client.game_version = 1;
    Session client(co);
    net::Client& guest = *client.transport_client();
    const auto set_game = [&](std::uint32_t game) {
        ecs::Query q(client.world(), ecs::QueryDesc{{ecs::type_id<NetProtocolVersion>()}, {}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) v.get<NetProtocolVersion>()[0].game = game; });
    };
    const auto token = [](Session& server, std::uint64_t id) {
        const auto address = server.listen_address();
        return local_token(id, std::span(&address, 1));
    };
    const auto accepted = [&](Session& server) {
        for (int i = 0; i < 10; ++i) {
            guest.keep_alive(now += 100'000'000);
            server.update(now);
        }
        const auto connections = server.server()->connections();
        return connections.size() == 1 && server.server()->version_matched(connections.front()) && guest.connection_stats().messages_sent == 1;
    };
    check(client.connect(token(first, 1), std::make_unique<net::LoopbackLink>(hub, 11)), "first connect");
    set_game(2);
    check(accepted(first), "the version at connect counts even when the game changes before the welcome");
    first.transport_server()->disconnect(guest.client_index(), net::DisconnectReason::NotApproved, 29);
    guest.keep_alive(now += 100'000'000);
    check(client.connect(token(second, 2), std::make_unique<net::LoopbackLink>(hub, 12)), "the owner rejoins before its first step");
    set_game(1);
    check(accepted(second), "a new link sends the new version");
    client.update(now);
    client.update(now += 40'000'000);
    std::string events;
    for (const NetConnectionEvent& e : client.client()->connection_events()) {
        if (e.state == NetLinkState::Connected) events += 'C';
        if (e.state == NetLinkState::Disconnected && e.reason == NetDisconnectReason::NotApproved && e.game_code == 29) events += 'D';
    }
    check(events == "CDC", "the old welcome and close precede the new welcome");
    std::string error;
    check(client.switch_simulated(token(first, 3), std::make_unique<net::LoopbackLink>(hub, 13), {}, {}, 7, {}, error), "the owner switches servers");
    set_game(2);
    check(accepted(first) && first.transport_server()->stats().connects == 2 && second.transport_server()->stats().connects == 1, "one fresh version on the switch");
}

JAGE_TEST(authority, a_loading_client_repeats_a_lost_first_packet_without_a_step) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    net::Client& guest = *host.client(0).transport_client();
    for (int i = 0; i < 2; ++i) {
        host.client(0).update_transport(now += kFrame);
        host.server().update_transport(now);
    }
    net::SimProfile loss;
    loss.loss = 1;
    check(host.set_profile(0, loss, {}) && guest.state() == net::ClientState::SendingResponse, "the welcome waits");
    guest.keep_alive(now += 300'000'000);
    check(host.set_profile(0, {}, {}), "the path clears");
    for (int i = 0; i < 80; ++i) {
        host.server().update(now += 100'000'000);
        guest.keep_alive(now);
    }
    const auto connections = host.server().server()->connections();
    check(connections.size() == 1 && host.server().server()->version_matched(connections.front()), "the server received the version");
    check(guest.connection_stats().messages_sent == 1 && guest.connection_stats().messages_resent > 0, "one logical send and a resend");
}

// (a) The version leaves in the call that completes the handshake: the client only takes its arrivals until its transport is
// connected, then stalls 8 s without any update, and the server, whose rule closes a connection without a version at 5 s, keeps it.
JAGE_TEST(authority, the_version_leaves_in_the_call_that_completes_the_handshake) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Connected; ++f) {
        now += kFrame;
        host.client(0).client()->take_arrivals();
        host.server().update(now);
    }
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "the connection completed inside a take_arrivals call");
    for (std::uint32_t f = 0; f < 60 * 8; ++f) {
        now += kFrame;
        host.server().update(now);
    }
    run(host, now, 3.0);
    check(host.client(0).transport_client()->state() == net::ClientState::Connected && host.client(0).client()->stats().snapshots > 0,
          "after 8 s of stall the client plays: the server had its version before 5 s");
}

// (a2) A paused game runs only its receive group (Session::update_transport, C# NetWorlds.Receive): the connection that completes there
// sends its version there, so 8 s of receive-only updates after the connect keep it, and the client plays afterwards.
JAGE_TEST(authority, a_connection_that_completes_in_a_receive_only_update_sends_its_version_there) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Connected; ++f) {
        now += kFrame;
        host.client(0).update_transport(now);
        host.server().update(now);
    }
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "the connection completed inside an update_transport call");
    for (std::uint32_t f = 0; f < 60 * 8; ++f) {
        now += kFrame;
        host.client(0).update_transport(now);
        host.server().update(now);
    }
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "after 8 s of receive-only updates the connection stays");
    run(host, now, 3.0);
    check(host.client(0).transport_client()->state() == net::ClientState::Connected && host.client(0).client()->stats().snapshots > 0, "and the client plays");
}

// (a3) The server's answer arrives between a step's receive and its send (20 ms on the way in, a system between them moves the clock 30 ms):
// the step's last transport update completes the connection and sends the version, so 8 s without any client update keep it.
JAGE_TEST(authority, the_version_leaves_in_the_step_whose_last_transport_update_completes_the_connection) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    net::SimProfile slow;
    slow.latency_ms = 20;
    check(host.set_profile(0, net::SimProfile{}, slow), "the server's datagrams take 20 ms, the client's leave at once");
    struct Bump {
        std::int64_t* now;
        net::Client* transport;
        bool connecting_at_bump = false;
    } bump{&now, host.client(0).transport_client()};
    sim::System sys;
    sys.name = "test.bump";
    sys.subsystem = "net";
    sys.group = sim::Group::Simulation;
    sys.order = 0;
    sys.main = [](ecs::World&, const sim::Tick&, void* user) {
        Bump& b = *static_cast<Bump*>(user);
        b.connecting_at_bump = b.transport->state() != net::ClientState::Connected;
        if (b.connecting_at_bump) *b.now += 30'000'000;
    };
    sys.user = &bump;
    (void)host.client(0).simulation().add(std::move(sys));
    bool in_step = false;
    for (std::uint32_t f = 0; f < 240 && bump.transport->state() != net::ClientState::Connected; ++f) {
        now += kFrame;
        bump.connecting_at_bump = false;
        host.client(0).update(now);
        in_step = bump.connecting_at_bump && bump.transport->state() == net::ClientState::Connected;
        host.server().update(now);
    }
    check(in_step, "the connection completed in the step's last transport update");
    for (std::uint32_t f = 0; f < 60 * 8; ++f) {
        now += kFrame;
        host.server().update(now);
    }
    run(host, now, 3.0);
    check(bump.transport->state() == net::ClientState::Connected && host.client(0).client()->stats().snapshots > 0, "after 8 s without a client update the client plays");
}

// (b) The server's rule is unchanged: a client that never sends its version is closed at 5 s although it keeps its connection alive
// with a packet every 200 ms.
JAGE_TEST(authority, a_client_without_a_version_is_closed_at_5_s_although_it_sends_every_200_ms) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    replication::testing::raw_connect(host, 0, now);
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Connected; ++f) run_server(host, now, 1);
    const std::int64_t connected = now;
    while (now - connected < 4'500'000'000) {
        now += kFrame;
        if ((now / kFrame) % 12 == 0) host.client(0).transport_client()->update(now);
        host.server().update(now);
    }
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "at 4.5 s the connection stays");
    while (now - connected < 7'000'000'000) {
        now += kFrame;
        if ((now / kFrame) % 12 == 0) host.client(0).transport_client()->update(now);
        host.server().update(now);
    }
    check(host.client(0).transport_client()->state() == net::ClientState::Disconnected && host.client(0).transport_client()->last_reason() == net::DisconnectReason::ProtocolError,
          "after 5 s without a version it is closed as a protocol violation");
}

// (c) Another protocol version is refused at once, not at the 5 s deadline: the server's version goes back, and a client that does not close
// on it (this one sends by hand) is closed 2.5 s later.
JAGE_TEST(authority, another_protocol_version_is_refused_at_once) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    replication::testing::raw_connect(host, 0, now);
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Connected; ++f) run_server(host, now, 1);
    NetProtocolVersion other = protocol_version(0);
    other.engine += 1;
    BitWriter w;
    detail::write_version(w, other);
    std::vector<std::uint8_t> bytes;
    w.copy_to(bytes);
    send(host.client(0), kChannelReliable, bytes);
    const std::int64_t sent = now;
    for (std::uint32_t f = 0; f < 240 && host.client(0).transport_client()->state() != net::ClientState::Disconnected; ++f) run_server(host, now, 1);
    check(host.server().server()->stats().versions_refused == 1 && host.server().server()->stats().version_replies == 1, "the refusal goes back with the server's version");
    check(host.client(0).transport_client()->state() == net::ClientState::Disconnected && host.client(0).transport_client()->last_reason() == net::DisconnectReason::VersionMismatch &&
              now - sent < 3'000'000'000,
          "the other version is closed with VersionMismatch 2.5 s after the reply");
}

// More than max_invalid_per_second values outside their schema in a second close the connection as a protocol violation.
JAGE_TEST(authority, a_client_that_keeps_sending_invalid_values_is_closed_with_protocol_error) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    const Program* p = full_program(ecs::type_id<AuthAim>());
    check(p != nullptr, "the event has a program");
    for (std::uint32_t i = 0; i < 40; ++i) {
        const AuthAim aim{kNaN, 2};
        const std::vector<std::uint8_t> image = forged_image(*p, &aim);
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
        w.write(ecs::type_id<AuthAim>(), 64);
        encode(*p, nullptr, image.data(), w);
        std::vector<std::uint8_t> out;
        w.copy_to(out);
        send(host.client(0), kChannelReliable, out);
    }
    run_server(host, now, 30);
    const ServerStats& stats = host.server().server()->stats();
    std::printf("  %llu events refused, %llu invalid, %llu received\n", static_cast<unsigned long long>(stats.events_refused),
                static_cast<unsigned long long>(stats.inputs_invalid), static_cast<unsigned long long>(stats.events_received));
    check(stats.events_received == 0, "no invalid event reaches the game");
    check(host.client(0).transport_client()->state() == net::ClientState::Disconnected, "the client is closed");
    check(host.client(0).transport_client()->last_reason() == net::DisconnectReason::ProtocolError, "as a protocol violation");
}

// 128 commands for ticks a million ahead neither fill the history nor lock out the client's real input of the next ticks.
JAGE_TEST(authority, far_future_command_ticks_do_not_lock_out_the_input) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = ship_of(sw, connection_of(host.client(0)));
    const std::int32_t ghost = host.server().server()->ghost_info(ship).id;
    const NetTick t = host.server().server()->tick();
    for (std::uint32_t m = 0; m < 8; ++m) send(host.client(0), kChannelSnapshot, helm_commands(ghost, t.value + 1'000'000 + m * 16, 16, SeaHelm{0, 0, {}}));
    run_server(host, now, 1);
    std::uint32_t followed = 0;
    for (std::uint32_t f = 0; f < 10; ++f) {
        const NetTick now_tick = host.server().server()->tick();
        send(host.client(0), kChannelSnapshot, helm_commands(ghost, now_tick.value + 1, 4, SeaHelm{0.25f, 0.5f, {}}));
        run_server(host, now, 2);
        const SeaHelm* h = sw.get_read<SeaHelm>(ship);
        if (h->turn == 0.25f && h->throttle == 0.5f) ++followed;
    }
    std::printf("  the server followed the real input on %u of 10 checks\n", followed);
    check(followed >= 9, "the server applies the real input of the next ticks");
}

// A ship given to another connection takes nothing its old owner queued, and its new owner's first press fires.
JAGE_TEST(authority, a_new_owner_does_not_inherit_the_old_owner_inputs) {
    std::int64_t now = 0;
    LocalHost host(sea_host(2, now));
    run(host, now, 2.0);
    ecs::World& sw = host.server().world();
    const std::int32_t a = connection_of(host.client(0)), b = connection_of(host.client(1));
    const ecs::Entity ship = ship_of(sw, a);
    const std::int32_t ghost = host.server().server()->ghost_info(ship).id;
    const NetTick t = host.server().server()->tick();
    SeaHelm queued{0, 1, {}};
    queued.fire.count = 50;
    send(host.client(0), kChannelSnapshot, helm_commands(ghost, t.value + 1, 16, queued));
    run_server(host, now, 4);
    sw.get<NetOwner>(ship)->connection = b;
    const std::uint32_t shots = sw.get_read<SeaShip>(ship)->shots;
    run_server(host, now, 6);
    check(sw.get_read<SeaHelm>(ship)->throttle == 0, "the old owner's queued throttle no longer steers the ship");
    // the second client hears of it, sails it and fires every 37 ticks
    run(host, now, 1.5);
    const std::uint32_t fired = sw.get_read<SeaShip>(ship)->shots - shots;
    std::printf("  shots after the handover: %u\n", fired);
    check(sw.get_read<SeaHelm>(ship)->throttle > 0 && fired >= 1 && fired <= 2, "the new owner's presses fire once each, the old owner's fifty never");
}

// More command messages at once than command_burst are dropped before they are decoded.
JAGE_TEST(authority, commands_over_the_burst_are_dropped) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = ship_of(sw, connection_of(host.client(0)));
    const std::int32_t ghost = host.server().server()->ghost_info(ship).id;
    const ServerStats& stats = host.server().server()->stats();
    const NetTick t = host.server().server()->tick();
    for (std::uint32_t m = 0; m < 100; ++m) send(host.client(0), kChannelSnapshot, helm_commands(ghost, t.value + 1, 16, SeaHelm{}));
    const std::uint64_t before = stats.commands, dropped = stats.commands_dropped, ticks = stats.ticks;
    run_server(host, now, 1);
    const std::uint64_t taken = stats.commands - before, stepped = stats.ticks - ticks;
    std::printf("  %llu of 100 command messages taken over %llu ticks, %llu dropped\n", static_cast<unsigned long long>(taken), static_cast<unsigned long long>(stepped),
                static_cast<unsigned long long>(stats.commands_dropped - dropped));
    check(stepped <= 1 && taken <= host.server().server()->config().command_burst, "one tick takes at most the burst");
    check(stats.commands_dropped - dropped + taken >= 100, "the rest are counted as dropped");
}

// The check covers ranged integers and nested structs; the client's own sends are brought within the schema first.
JAGE_TEST(authority, ranged_integers_nested_fields_and_buffer_elements_are_checked_and_a_client_clamps_its_own) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    const Program* p = full_program(ecs::type_id<AuthShot>());
    check(p != nullptr, "the event has a program");
    const ServerStats& stats = host.server().server()->stats();
    auto hostile = [&](const AuthShot& shot) {
        const std::vector<std::uint8_t> image = forged_image(*p, &shot);
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
        w.write(ecs::type_id<AuthShot>(), 64);
        encode(*p, nullptr, image.data(), w);
        std::vector<std::uint8_t> out;
        w.copy_to(out);
        send(host.client(0), kChannelReliable, out);
    };
    AuthShot level;
    level.level = 9;
    AuthShot nested;
    nested.aim.power = kNaN;
    const std::uint64_t invalid = stats.inputs_invalid, received = stats.events_received;
    hostile(level);
    hostile(nested);
    run_server(host, now, 4);
    std::printf("  %llu of 2 refused as outside the schema, %llu received\n", static_cast<unsigned long long>(stats.inputs_invalid - invalid),
                static_cast<unsigned long long>(stats.events_received - received));
    check(stats.inputs_invalid - invalid == 2 && stats.events_received == received, "a level of 9 and a NaN nested power are refused");
    AuthShot own;
    own.level = 9;
    own.aim.power = kNaN;
    check(host.client(0).client()->send(own), "the client sends its own out-of-range shot");
    run(host, now, 0.5);
    check(stats.inputs_invalid - invalid == 2 && stats.events_received == received + 1, "clamped by the client, it arrives and is taken");
}

// Buffer elements are checked one by one, and clamping brings each within its field.
JAGE_TEST(authority, buffer_elements_are_checked_and_clamped) {
    const Program* p = full_program(ecs::type_id<AuthMarks>());
    check(p != nullptr, "the component has a program");
    AuthMarks marks;
    marks.marks.push_back(AuthMark{0.5f});
    marks.marks.push_back(AuthMark{5});
    marks.marks.push_back(AuthMark{0.25f});
    std::vector<std::uint8_t> image;
    capture(*p, &marks, image);
    // the third element as a hostile client writes it: capture never leaves a NaN
    std::memcpy(image.data() + p->type->size + 4 + 2 * sizeof(AuthMark), &kNaN, sizeof kNaN);
    check(!within_schema(*p, image.data()), "an element of 5 and a NaN element fail the check");
    clamp_to_schema(*p, image.data());
    check(within_schema(*p, image.data()), "clamped, every element is inside");
    AuthMarks back;
    restore(*p, image.data(), &back);
    check(back.marks.size() == 3 && back.marks[0].power == 0.5f && back.marks[1].power == 1 && back.marks[2].power == 0, "0.5 stays, 5 becomes 1, NaN the default 0");
}

// A command for the last tick of the lead window is taken, one beyond it is refused and counted.
JAGE_TEST(authority, the_lead_window_takes_its_last_tick_and_refuses_the_next) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    ServerReplication& server = *host.server().server();
    ecs::World& sw = host.server().world();
    const ecs::Entity ship = ship_of(sw, connection_of(host.client(0)));
    const std::int32_t ghost = server.ghost_info(ship).id;
    const NetTick t = server.tick();
    const std::uint32_t lead = std::min(server.config().max_input_lead, 127u);
    const std::uint64_t refused = server.stats().inputs_refused;
    send(host.client(0), kChannelSnapshot, helm_commands(ghost, t.value + lead, 4, SeaHelm{0.25f, 0.5f, {}}));
    run_server(host, now, 1);
    const InputHistory* h = server.input_history(ship, ecs::type_id<SeaHelm>());
    check(h != nullptr, "the ship has a history");
    if (h == nullptr) return;
    const std::uint32_t taken = h->newest().value - (t.value + lead) + 1;
    const std::uint64_t over = server.stats().inputs_refused - refused;
    std::printf("  %u of 4 ticks from the window's end taken, %llu refused\n", taken, static_cast<unsigned long long>(over));
    check(taken >= 1 && taken <= 2 && taken + over == 4, "the ticks up to the window's end are taken, the ones after it refused");
}

// The interest grid saturates its cells: a non-finite or far position is a defined cell (the nightly UBSan run checks the casts).
JAGE_TEST(authority, the_interest_grid_takes_non_finite_and_far_positions) {
    Interest in(64);
    const InterestGhost ghosts[] = {{0, {kNaN, 0, kNaN}, true}, {1, {1e30f, 0, 1e30f}, true}, {2, {10, 0, 10}, true}, {3, {-1e30f, 0, 3e9f}, true}};
    in.rebuild(ghosts);
    std::vector<std::uint32_t> near, far, lost;
    in.query({0, 0, 0}, 100, near);
    in.query({1e30f, 0, 1e30f}, 100, far);
    in.query({kNaN, 0, kNaN}, 100, lost);
    check(near.size() == 1 && near[0] == 2, "near the origin only the ghost there");
    check(far.size() == 1 && far[0] == 1, "the far ghost is found where it is");
    check(lost.empty(), "a non-finite focus sees nothing");
}

// A command naming speed_bonus and jump_bonus fields moves the server's body no faster than a sprint and no higher than its jump;
// the bonuses are the server's CharacterBonus, which does speed it up and reaches the owner.
JAGE_TEST(character_authority, a_command_cannot_raise_the_server_body_speed_or_jump) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    physics::link_physics_components();
    ecs::World& sw = host.server().world();
    const ecs::Entity floor = sw.create<scene::Transform, physics::Collider>();
    sw.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    sw.get<physics::Collider>(floor)->size = {4000, 1, 4000};
    const ecs::Entity body = sw.create<scene::Transform, physics::CharacterMotor, CharacterCommand, CharacterBonus, NetOwner, NetGhost>();
    sw.get<scene::Transform>(body)->position = {0, 0.05f, 0};
    run(host, now, 1.0);
    sw.get<NetOwner>(body)->connection = connection_of(host.client(0));
    run(host, now, 1.0);
    const std::int32_t ghost = host.server().server()->ghost_info(body).id;
    check(ghost != 0, "the body is a ghost");
    const physics::CharacterMotor& m = *sw.get_read<physics::CharacterMotor>(body);
    auto drive = [&](float seconds, float& speed, float& height) {
        CharacterCommand c;
        c.y = 1;
        c.gait = 3;
        set_float(ecs::type_id<CharacterCommand>(), &c, "speed_bonus", 100.0f);
        set_float(ecs::type_id<CharacterCommand>(), &c, "jump_bonus", 1e30f);
        speed = 0;
        height = 0;
        for (std::uint32_t f = 0; f < static_cast<std::uint32_t>(seconds * 30); ++f) {
            ++c.jump.count;
            send(host.client(0), kChannelSnapshot, character_commands(ghost, host.server().server()->tick().value + 1, 1, &c));
            run_server(host, now, 2);
            const scene::Transform& t = *sw.get_read<scene::Transform>(body);
            check(std::isfinite(t.position.x) && std::isfinite(t.position.y) && std::isfinite(t.position.z), "the body stays finite");
            speed = std::max(speed, std::hypot(m.planar_velocity.x, m.planar_velocity.z));
            height = std::max(height, t.position.y);
        }
    };
    float speed = 0, height = 0;
    drive(1.5f, speed, height);
    std::printf("  a hostile command: %.2f m/s at most (sprint %.1f), %.2f m high at most (jump %.1f)\n", static_cast<double>(speed), static_cast<double>(m.sprint_speed),
                static_cast<double>(height), static_cast<double>(m.jump_height));
    check(speed <= m.sprint_speed * 1.01f, "no faster than a sprint");
    check(height <= m.jump_height + 0.2f, "no higher than a jump");
    sw.get<CharacterBonus>(body)->speed = 1;
    drive(1.5f, speed, height);
    std::printf("  with the server's bonus of 1: %.2f m/s at most\n", static_cast<double>(speed));
    check(speed > m.sprint_speed * 1.5f && speed <= m.sprint_speed * 2.02f, "the server's bonus doubles the speed");
    run(host, now, 0.5);
    const ecs::Entity mine = host.client(0).client()->ghost_entity(ghost);
    const CharacterBonus* owned = host.client(0).world().alive(mine) ? host.client(0).world().get_read<CharacterBonus>(mine) : nullptr;
    check(owned != nullptr && owned->speed == 1, "the owner's ghost holds the server's bonus");
}

#include "jage/replication/authority.hpp"

struct LootRequest {
    schema::EntityRef target{}, actor{};
};
JAGE_SCHEMA_TRAITS(LootRequest);
JAGE_EVENT_IMPL(LootRequest, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(target);
    JAGE_FIELD(actor);
}

struct Wallet {
    std::int32_t gold = 0;
};
JAGE_SCHEMA_TRAITS(Wallet);
JAGE_COMPONENT_IMPL(Wallet, 1) {
    b.internal();
    JAGE_FIELD(gold).ledger("gold");
}

namespace {
struct Players {
    std::int64_t now = 0;
    LocalHost host;
    ServerReplication& server = *host.server().server();
    ecs::World& world = server.world();
    Authority& authority = server.authority();
    ecs::Entity player{}, ship{}, other{};
    explicit Players(std::uint32_t npcs = 0) : host(sea_host(2, now, npcs)) {
        run(host, now, 1);
        player = server.connection(connection_of(host.client(0)));
        ship = ship_of(world, connection_of(host.client(0)));
        other = ship_of(world, connection_of(host.client(1)));
        world.get<NetCommandTarget>(player)->target.id = ship.id();
    }
    void policy(std::string_view json) {
        std::string error;
        check(authority.set_policy(json, error), error);
    }
    void step() {
        const auto start = server.tick();
        do { run_server(host, now, 1); } while (start == server.tick());
    }
    bool saw(CheckKind k) {
        for (const Violation& v : authority.this_tick())
            if (v.kind == k && v.tick == server.tick().value && v.connection == static_cast<std::uint32_t>(connection_of(host.client(0)))) return true;
        return false;
    }
    void fire(std::uint32_t shots) {
        send(host.client(0), kChannelSnapshot, helm_commands(server.ghost_info(ship).id, server.tick().value + 1, 1, SeaHelm{0, 0, {shots}}));
        step();
    }
    void loot(bool forged) {
        const auto ghost = static_cast<std::uint64_t>(server.ghost_info(other).id);
        loot_at(ghost, forged ? ghost : 0);
    }
    void loot_at(std::uint64_t target, std::uint64_t actor) {
        LootRequest e{};
        e.target.id = target;
        e.actor.id = actor;
        const auto type = ecs::type_id<LootRequest>();
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
        w.write(type, 64);
        const auto& p = *full_program(type);
        const auto image = forged_image(p, &e);
        encode(p, nullptr, image.data(), w);
        std::vector<std::uint8_t> bytes;
        w.copy_to(bytes);
        send(host.client(0), kChannelReliable, bytes);
        step();
    }
};
}

JAGE_TEST(authority_policy, thresholds_decay_and_atomic_replacement) {
    Players f;
    auto& a = f.authority;
    const auto id = a.declare("game.price", CheckKind::Game);
    f.policy(R"({"thresholds":{"kick":3,"ban_temporary":5},"ban_temporary_seconds":60,"leak_per_second":1,"checks":{"game.price":{"respond":"drop","weight":2}}})");
    std::string error;
    check(!a.set_policy(R"({"thresholds":{"ban_permanent":1}})", error), "no automated permanent bans");
    check(!a.set_policy(R"({"checks":{"typo":{"weight":3}}})", error), "unknown checks fail closed");
    check(a.report(f.player, id, 9, 3) == Response::Drop, "the previous policy remains");
    f.step();
    check(a.score(f.player) < 512 && a.score(f.player) > 256, "the score leaks in ticks");
    check(a.report(f.player, id, 9, 3) == Response::Kick, "kick threshold");
    check(a.report(f.player, id, 9, 3) == Response::Kick, "a guest has no account to ban");
    f.world.add(f.player, ecs::type_id<NetAccount>());
    *f.world.get<NetAccount>(f.player) = {3, 5, false};
    check(a.report(f.player, id, 9, 3) == Response::BanTemporary, "temporary threshold");
    const auto score = a.score(f.player);
    check(a.report_player(f.server.connection(connection_of(f.host.client(1))), f.player, 4, "review") &&
          a.score(f.player) == score && a.this_tick().back().response == Response::Log, "a report never triggers a sanction");
    check(a.report(f.server.connection(connection_of(f.host.client(1))), a.declare("game.other", CheckKind::Game), 1, 0) == Response::Log, "an unnamed check logs");
}

JAGE_TEST(authority_checks, teleport_and_authorised_jump) {
    Players f;
    f.policy(R"({"classes":{"default":{"max_step":8}},"checks":{"teleport":{"respond":"correct"}}})");
    f.step();
    auto& w = f.world;
    const float x = w.get_read<scene::Transform>(f.ship)->position.x;
    w.get<scene::Transform>(f.ship)->position.x += 50;
    f.step();
    check(f.saw(CheckKind::Teleport) && w.get_read<scene::Transform>(f.ship)->position.x == x, "an unannounced jump is put back");
    f.authority.allow(f.ship, CheckKind::Teleport, 2);
    w.get<scene::Transform>(f.ship)->position.x += 50;
    f.step();
    check(!f.saw(CheckKind::Teleport) && w.get_read<scene::Transform>(f.ship)->position.x > x + 40, "an announced arrival is accepted");
}

// The ground under a character carries it from the place it had there: the correction clears that place, or the next step undoes it.
JAGE_TEST(authority_checks, a_character_put_back_is_not_carried_on_by_its_ground) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    physics::link_physics_components();
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    const ecs::Entity floor = w.create<scene::Transform, physics::Collider>();
    w.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    w.get<physics::Collider>(floor)->size = {4000, 1, 4000};
    const ecs::Entity body = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand, NetOwner, NetGhost>();
    w.get<scene::Transform>(body)->position = {0, 0.05f, 0};
    run(host, now, 1.0);
    w.get<NetOwner>(body)->connection = connection_of(host.client(0));
    NetCommandTarget* target = w.get<NetCommandTarget>(server.connection(connection_of(host.client(0))));
    check(target != nullptr, "the connection has a command target");
    if (target == nullptr) return;
    target->target.id = body.id();
    std::string error;
    check(server.authority().set_policy(R"({"classes":{"default":{"max_step":8}},"checks":{"teleport":{"respond":"correct"}}})", error), error);
    run(host, now, 1.0);
    const auto step = [&] { const auto start = server.tick(); do { run_server(host, now, 1); } while (start == server.tick()); };
    const float x = w.get_read<scene::Transform>(body)->position.x;
    check(w.get_read<physics::CharacterMotor>(body)->ground.id == floor.id(), "the character stands on the floor");
    const auto found = [&] { const NetAuthority* a = w.get_read<NetAuthority>(server.connection(connection_of(host.client(0)))); return a != nullptr ? a->violations : 0u; };
    const std::uint32_t before = found();
    w.get<scene::Transform>(body)->position.x += 50;
    w.get<physics::CharacterMotor>(body)->ground_local.x += 50;
    float farthest = 0;
    for (int i = 0; i < 5; ++i) {
        step();
        farthest = std::max(farthest, std::fabs(w.get_read<scene::Transform>(body)->position.x - x));
    }
    check(farthest < 0.01f, "a jump is put back in its tick and stays put back");
    std::printf("  one jump of 50 m, five ticks: found %u times\n", found() - before);
    check(found() - before == 1, "the jump is found once: the ground does not carry the character out again each tick");
    check(w.get_read<physics::CharacterMotor>(body)->ground.id == floor.id(), "the character stands on the floor again");
}

JAGE_TEST(authority_checks, speed_vertical_and_acceleration) {
    Players f;
    f.policy(R"({"classes":{"default":{"max_speed":10,"max_acceleration":5,"max_vertical_speed":5,"window_ticks":1}},"checks":{"movement.speed":{"respond":"correct"},"movement.acceleration":{"respond":"correct"},"movement.vertical":{"respond":"correct"}}})");
    f.step();
    f.step();
    for (const float dx : {1.f, 0.f, 0.1f}) {
        if (dx == .1f) f.step();
        const auto p = f.world.get_read<scene::Transform>(f.ship)->position;
        auto& pos = f.world.get<scene::Transform>(f.ship)->position;
        pos.x += dx;
        if (dx == 0) pos.y += 1;
        f.step();
        const auto after = f.world.get_read<scene::Transform>(f.ship)->position;
        check(f.saw(CheckKind::Movement) && after.x == p.x && after.y == p.y, "movement corrected and recorded");
    }
}

JAGE_TEST(authority_checks, repeated_presses_spend_the_bucket) {
    Players f;
    f.policy(R"({"checks":{"rate.SeaHelm.fire":{"per_second":1,"burst":1,"respond":"drop"}}})");
    f.fire(3);
    check(f.saw(CheckKind::Rate) && f.world.get_read<SeaHelm>(f.ship)->fire.count == 1, "two excess shots dropped");
}

JAGE_TEST(authority_checks, cooldown_rejects_the_second_event) {
    Players f;
    f.policy(R"({"checks":{"cooldown.LootRequest":{"ticks":5,"respond":"drop"},"reach.LootRequest":{"target":"target","reach":100000,"respond":"drop"}}})");
    f.loot(false);
    check(!f.server.received().empty(), "a relevant unowned target is legal");
    f.loot(false);
    check(f.saw(CheckKind::Cooldown) && f.server.received().empty(), "a second event is too early");
}

JAGE_TEST(authority_checks, reach_does_not_authorise_other_fields) {
    Players f;
    f.policy(R"({"checks":{"reach.LootRequest":{"target":"target","reach":0.01,"respond":"drop"}}})");
    f.loot(false);
    check(f.saw(CheckKind::Reach) && f.server.received().empty(), "the target is too far");
    f.loot(true);
    check(f.saw(CheckKind::Protocol) && f.server.received().empty(), "the actor must belong to the sender");
}

JAGE_TEST(authority_checks, a_forged_grant_is_a_route_violation) {
    Players f;
    send(f.host.client(0), kChannelReliable, crafted(ecs::type_id<Wallet>(), 0, 0, 1000));
    f.step();
    check(f.saw(CheckKind::Protocol) && f.server.received().empty(), "a client cannot grant itself gold");
}

JAGE_TEST(authority_checks, ledger_reconciles_spawns_transfers_and_vanished_chunks) {
    Players f;
    const auto e = f.world.create<Wallet>();
    f.world.get<Wallet>(e)->gold = 10;
    f.authority.mint("gold", 10);
    f.step();
    f.world.add(e, ecs::type_id<scene::Transform>());
    f.step();
    check(f.authority.this_tick().empty(), "moving chunks is no mint");
    f.world.get<Wallet>(e)->gold += 7;
    f.step();
    check(!f.authority.this_tick().empty() && f.authority.this_tick().back().kind == CheckKind::Ledger, "unbooked gold is recorded");
    f.authority.burn("gold", 17);
    f.world.destroy(e);
    f.step();
    check(f.authority.this_tick().empty(), "a booked despawn balances");
}

JAGE_TEST(anticheat_seam, both_required_providers_exchange_bytes_before_gameplay) {
    ScriptedProvider first, second;
    second.name = "second";
    check(register_provider(first) && register_provider(second), "register both providers");
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(1, now));
        auto& server = *host.server().server();
        std::string error;
        auto& a = server.authority();
        check(!a.set_policy(R"({"providers":{"require":["unknown"]}})", error), "a missing provider refuses the policy");
        check(a.set_policy(R"({"providers":{"require":["test","second"]},"checks":{"provider.test.71":{"respond":"log"}}})", error), error);
        run(host, now, .6);
        check(first.replies && second.replies && server.stats().in_game == 1, "both clients answered before approval");
        first.violate(PeerAction::BanPermanent);
        run(host, now, .2);
        check(server.stats().in_game == 1 && a.snapshot().find("provider.test.71") != std::string::npos, "policy can override the provider");
        auto peer = server.connection(static_cast<std::int32_t>(first.connected));
        server.world().add(peer, ecs::type_id<NetAccount>());
        *server.world().get<NetAccount>(peer) = {17, 18, false};
        check(a.set_policy(R"({"providers":{"require":["test"]},"ban_temporary_seconds":60})", error), error);
        first.violate(PeerAction::BanTemporary);
        run(host, now, .5);
        check(first.forwards && first.sanctions && server.stats().in_game == 0, "policy removal, forwarding and sanction");
    }
    check(first.ended && second.ended && !first.connected, "unregister and end");
    unregister_provider(second);
    unregister_provider(first);
}

JAGE_TEST(anticheat_seam, unprotected_violated_and_silent_peers_have_no_body) {
    for (auto state : {Integrity::Unprotected, Integrity::Violated, Integrity::Unknown}) {
        ScriptedProvider provider;
        provider.script = state;
        check(register_provider(provider), "install test protection");
        {
            std::int64_t now = 0;
            LocalHost host(sea_host(1, now));
            auto& server = *host.server().server();
            std::string error;
            check(server.authority().set_policy(R"({"providers":{"require":["test"],"timeout_seconds":1}})", error), error);
            bool body = false;
            for (int i = 0; i < 150; ++i) {
                run(host, now, .017);
                for (auto c : server.connections()) body |= server.world().has<SeaCrew>(c);
            }
            check(!body && provider.forwards && !provider.connected, "no body while held or refused");
        }
        unregister_provider(provider);
    }
}

JAGE_TEST(bench, authority_records_one_cheating_client_in_fifty) {
    BenchOptions o;
    o.clients = 50;
    o.npcs = 0;
    o.profile = "none";
    o.seconds = o.repeats = 1;
    o.authority = "cheat";
    const auto r = run_bench(o);
    check(r.ok && r.repeats[0].violations == r.repeats[0].ticks, "one jump per measured tick");
}

JAGE_TEST(authority_checks, a_static_wall_blocks_a_relevant_target) {
    Players f;
    physics::link_physics_components();
    f.policy(R"({"checks":{"reach.LootRequest":{"target":"target","reach":100000,"line_of_sight":true,"respond":"drop"}}})");
    const auto a = f.world.get_read<scene::Transform>(f.ship)->position;
    const auto b = f.world.get_read<scene::Transform>(f.other)->position;
    const auto wall = f.world.create<scene::Transform, physics::Collider>();
    f.world.get<scene::Transform>(wall)->position = {(a.x+b.x)*.5f, (a.y+b.y)*.5f, (a.z+b.z)*.5f};
    f.world.get<physics::Collider>(wall)->size = {4, 4, 4};
    physics::step(f.world, 1.f / 30);
    f.loot(false);
    check(f.saw(CheckKind::LineOfSight) && f.server.received().empty(), "a static obstruction blocks the transfer");
}

JAGE_TEST(anticheat_seam, each_local_client_answers_its_own_challenge) {
    ScriptedProvider provider;
    check(register_provider(provider), "install test protection");
    {
        std::int64_t now = 0;
        LocalHost host(sea_host(2, now));
        auto& server = *host.server().server();
        std::string error;
        check(server.authority().set_policy(R"({"providers":{"require":["test"]}})", error), error);
        run(host, now, .6);
        check(provider.replies == 2 && server.stats().in_game == 2, "each client proves its own identity");
    }
    unregister_provider(provider);
}

JAGE_TEST(authority_checks, correction_restores_the_fifteen_tick_window) {
    Players f;
    f.policy(R"({"classes":{"default":{"max_speed":10,"max_step":8,"window_ticks":15}},"checks":{"movement.speed":{"respond":"correct"}}})");
    f.step();
    const auto anchor = *f.world.get_read<scene::Transform>(f.ship);
    for (int i = 0; i < 15; ++i) {
        auto* tr = f.world.get<scene::Transform>(f.ship);
        tr->position.x += 1;
        tr->rotation = {0, 1, 0, 0};
        f.step();
    }
    const auto& end = *f.world.get_read<scene::Transform>(f.ship);
    check(f.saw(CheckKind::Movement) && end.position.x == anchor.position.x && end.rotation.w == anchor.rotation.w,
          "threefold speed restores the accepted pose at the start of the window");
}

JAGE_TEST(authority_checks, first_window_has_no_prior_velocity) {
    Players f;
    f.policy(R"({"classes":{"default":{"max_acceleration":40,"window_ticks":5}},"checks":{"movement.acceleration":{"respond":"correct"}}})");
    f.step();
    for (int i = 0; i < 5; ++i) {
        f.world.get<scene::Transform>(f.ship)->position.x += .31f;
        f.step();
    }
    check(!f.saw(CheckKind::Movement), "the first measured velocity starts the acceleration history");
    for (int i = 0; i < 5; ++i) f.step();
    check(f.saw(CheckKind::Movement), "the second window detects abrupt braking");
}

JAGE_TEST(authority_checks, a_new_commander_never_inherits_a_stale_pose) {
    for (bool gap : {true, false}) {
        Players f;
        f.policy(R"({"classes":{"default":{"max_step":8}},"checks":{"teleport":{"respond":"correct"}}})");
        f.step();
        auto& w = f.world;
        w.get<NetCommandTarget>(f.player)->target.id = 0;
        if (gap) {
            w.get<NetOwner>(f.ship)->connection = 0;
            f.step();
        }
        const auto id = connection_of(f.host.client(gap ? 0 : 1));
        w.get<NetOwner>(f.ship)->connection = id;
        w.get<NetCommandTarget>(f.server.connection(id))->target.id = f.ship.id();
        const auto x = w.get<scene::Transform>(f.ship)->position.x += 50;
        f.step();
        check(f.authority.this_tick().empty() && std::abs(w.get_read<scene::Transform>(f.ship)->position.x - x) <= .4f,
              gap ? "unmeasured movement is free" : "ownership starts a new track");
    }
}

JAGE_TEST(authority_checks, missing_history_drops_without_a_record) {
    Players f;
    f.policy(R"({"checks":{"reach.LootRequest":{"target":"target","reach":3,"respond":"drop"}}})");
    LootRequest e{};
    e.target.id = f.world.create<scene::Transform>().id();
    check(!f.authority.event(f.player, *schema::find_type("LootRequest"), &e) && f.authority.this_tick().empty(),
          "a target spawned after the view frame cannot be judged");
}

JAGE_TEST(authority_checks, event_jitter_does_not_shorten_the_sustained_cooldown) {
    Players f;
    f.policy(R"({"checks":{"cooldown.LootRequest":{"ticks":5,"respond":"drop"}}})");
    LootRequest e{};
    auto attempt = [&] { return f.authority.event(f.player, *schema::find_type("LootRequest"), &e); };
    check(attempt(), "first action passes");
    for (int i = 0; i < 4; ++i) f.step();
    check(attempt() && !f.saw(CheckKind::Cooldown), "a one-tick arrival squeeze is allowed");
    for (int i = 0; i < 4; ++i) f.step();
    check(!attempt() && f.saw(CheckKind::Cooldown), "jitter credit does not accumulate");
}

JAGE_TEST(authority_checks, only_a_previous_owner_has_in_flight_commands) {
    for (int loss = 0; loss < 3; ++loss) {
        Players f;
        const auto ghost = f.server.ghost_info(f.ship).id;
        f.fire(1);
        const auto forged = f.server.ghost_info(f.other).id;
        auto command = [&](std::int32_t id) {
            send(f.host.client(0), kChannelSnapshot, helm_commands(id, f.server.tick().value + 1, 1, SeaHelm{0, 1, {}}));
            f.step();
        };
        command(forged);
        check(f.saw(CheckKind::Protocol), "never owned has no grace");
        const auto before = f.server.stats().inputs_refused;
        f.world.get<NetCommandTarget>(f.player)->target.id = 0;
        if (loss == 0) f.world.get<NetOwner>(f.ship)->connection = connection_of(f.host.client(1));
        if (loss == 1) f.world.set_enabled(f.ship, false);
        if (loss == 2) f.world.destroy(f.ship);
        run_server(f.host, f.now, 9);
        command(ghost);
        check(f.server.stats().inputs_refused > before && !f.saw(CheckKind::Protocol), "150 ms in flight is refused without blame");
        run(f.host, f.now, .5);
        command(ghost);
        check(f.saw(CheckKind::Protocol) == (loss == 2), "a client is blamed only once it heard of the despawn");
    }
}

JAGE_TEST(authority_policy, small_leaks_accumulate_across_reports) {
    Players f;
    f.policy(R"({"leak_per_second":0.01,"checks":{"teleport":{"weight":1}}})");
    f.authority.report(f.player, core::fnv1a64("teleport"), 15, 5);
    for (int i = 0; i < 30; ++i) {
        f.step();
        f.authority.report(f.player, core::fnv1a64("protocol.tick"), 1, 0);
    }
    check(f.authority.score(f.player) == 254, "one second leaks two whole subpoints even with intervening records");
}

JAGE_TEST(authority_policy, a_schema_change_rebinds_reach) {
    Players f;
    f.policy(R"({"checks":{"reach.LootRequest":{"target":"target","reach":3,"respond":"drop"}}})");
    const auto original = *schema::find_type("LootRequest");
    auto changed = original;
    std::swap(changed.fields[0].offset, changed.fields[1].offset);
    check(schema::register_type(std::move(changed)), "register the reordered request");
    f.authority.begin();
    check(f.authority.target_offset(original.hash) == sizeof(schema::EntityRef), "reach follows the named field");
    check(schema::register_type(schema::Type(original)), "restore the request");
}

JAGE_TEST(anticheat_seam, provider_defaults_apply_to_all_reason_codes) {
    Players f;
    f.policy(R"({"checks":{"provider.test":{"respond":"log"},"provider.test.2":{"respond":"kick"}}})");
    auto report = [&](const char* name) {
        return f.authority.report(f.player, f.authority.declare(name, CheckKind::Provider), 1, 0, 0, Response::Kick);
    };
    check(report("provider.test.1") == Response::Log && report("provider.test.2") == Response::Kick, "exact rule overrides provider default");
}

JAGE_TEST(anticheat_seam, one_peer_cannot_consume_another_peers_challenge_budget) {
    ScriptedProvider provider;
    check(register_provider(provider), "install test protection");
    {
        Players f;
        const auto a = static_cast<std::uint32_t>(connection_of(f.host.client(0)));
        const auto b = static_cast<std::uint32_t>(connection_of(f.host.client(1)));
        auto& host = provider.server;
        const auto replies = provider.replies;
        for (std::uint32_t i = 0; i < f.server.config().max_events_per_tick; ++i) host.send(host.self, a, {});
        const std::byte challenge[]{std::byte{19}};
        check(!host.send(host.self, a, challenge), "the provider learns when its peer budget runs out");
        check(host.send(host.self, b, challenge), "another peer has its own budget");
        run(f.host, f.now, .6);
        check(provider.replies > replies, "the second peer answers during the first peer's burst");
    }
    unregister_provider(provider);
}

JAGE_TEST(authority_policy, repeated_unnamed_protocol_refusals_reach_the_flood_limit) {
    Players f;
    Response verdict{};
    for (std::uint32_t i = 0; i <= f.server.config().max_invalid_per_second; ++i)
        verdict = f.authority.report(f.player, core::fnv1a64("protocol.route"), 1, 0);
    check(verdict == Response::Kick, "persistent protocol refusals close the sender by default");
}

// A client whose clock runs past the lead window sends the bucket's two messages a tick of sixteen groups each for two seconds:
// every group is refused, each message is recorded once, and the client is never closed.
JAGE_TEST(authority_policy, command_ticks_past_the_window_never_close_the_client) {
    Players f;
    const std::int32_t ghost = f.server.ghost_info(f.ship).id;
    const std::uint32_t lead = std::min(f.server.config().max_input_lead, 127u);
    const std::uint64_t refused = f.server.stats().inputs_refused;
    const std::uint32_t before = f.world.get_read<NetAuthority>(f.player)->violations;
    const std::uint32_t steps = 2 * f.server.config().max_invalid_per_second;
    for (std::uint32_t i = 0; i < steps; ++i) {
        for (std::uint32_t g = 0; g < 2; ++g)
            send(f.host.client(0), kChannelSnapshot, helm_commands(ghost, f.server.tick().value + lead + 4 + g, 1, SeaHelm{}, static_cast<std::uint32_t>(kMaxCommandGroups)));
        f.step();
    }
    const NetAuthority* a = f.world.alive(f.player) ? f.world.get_read<NetAuthority>(f.player) : nullptr;
    check(a != nullptr, "the connection is still there");
    if (a == nullptr) return;
    std::printf("  %llu groups refused, %u records, %u kicks\n", static_cast<unsigned long long>(f.server.stats().inputs_refused - refused), a->violations - before, a->kicks);
    check(f.server.stats().inputs_refused - refused == 2 * steps * kMaxCommandGroups && a->violations - before == 2 * steps && a->kicks == 0,
          "every group is refused, each message recorded once, none kicks");
    run(f.host, f.now, 0.5);
    check(f.host.client(0).transport_client()->state() == net::ClientState::Connected, "the client stays connected");
}

// A client goes on sending the neutral input for its disabled body, 60 a second at 60 Hz, and 32 at 30 Hz with an extra message every
// half second. For a body given away or destroyed out of game it stops once it hears of it.
JAGE_TEST(authority_policy, commands_for_a_body_out_of_its_hands_never_close_an_honest_client) {
    enum class Loss { Disabled, Given, OutOfGame };
    struct Case { const char* name; Loss loss; std::uint32_t hz; };
    for (const Case& k : {Case{"disabled", Loss::Disabled, 60}, Case{"disabled", Loss::Disabled, 30}, Case{"given away", Loss::Given, 60}, Case{"destroyed out of game", Loss::OutOfGame, 60}}) {
        std::int64_t now = 0;
        LocalHostOptions options = sea_host(2, now);
        options.hz = k.hz;
        options.server.auto_in_game = k.loss != Loss::OutOfGame;
        LocalHost host(std::move(options));
        ServerReplication& server = *host.server().server();
        ecs::World& world = server.world();
        run(host, now, 1);
        if (k.loss == Loss::OutOfGame) {
            world.add(server.connection(connection_of(host.client(0))), ecs::type_id<NetInGame>());
            run(host, now, 1);
        }
        const std::int32_t connection = connection_of(host.client(0));
        const ecs::Entity player = server.connection(connection), ship = ship_of(world, connection);
        const std::int32_t ghost = server.ghost_info(ship).id;
        if (k.loss == Loss::Disabled) world.set_enabled(ship, false);
        if (k.loss == Loss::Given) world.get<NetOwner>(ship)->connection = connection_of(host.client(1));
        if (k.loss == Loss::OutOfGame) {
            world.remove(player, ecs::type_id<NetInGame>());
            world.destroy(ship);
        }
        run(host, now, 0.5);
        const std::uint64_t refused = server.stats().inputs_refused;
        for (int i = 0; i < 6; ++i) {
            if (k.hz == 30) send(host.client(0), kChannelSnapshot, helm_commands(ghost, server.tick().value + 1, 1, SeaHelm{}));
            run(host, now, 0.5);
        }
        const NetAuthority* a = world.alive(player) ? world.get_read<NetAuthority>(player) : nullptr;
        std::printf("  %s, %u Hz: %llu commands refused in 3 s, %u records, %u kicks\n", k.name, k.hz, static_cast<unsigned long long>(server.stats().inputs_refused - refused),
                    a != nullptr ? a->violations : 0, a != nullptr ? a->kicks : 0);
        if (k.loss == Loss::Disabled) check(server.stats().inputs_refused - refused >= 2 * k.hz, "the client goes on sending");
        else check(server.stats().inputs_refused == refused, "the client sends for it no more");
        check(a != nullptr && a->violations == 0 && a->kicks == 0, "nothing is held against it");
        check(host.client(0).transport_client()->state() == net::ClientState::Connected, "it stays connected");
    }
}

// Three seconds of commands arrive at once after a stall of the route or of the server.
JAGE_TEST(authority_policy, a_stall_that_ends_in_a_burst_of_commands_never_closes_the_client) {
    for (const std::uint32_t hz : {30u, 60u, 120u}) {
        std::int64_t now = 0;
        LocalHostOptions options = sea_host(1, now);
        options.hz = hz;
        LocalHost host(std::move(options));
        run(host, now, 1);
        ServerReplication& server = *host.server().server();
        const std::int32_t connection = connection_of(host.client(0));
        const ecs::Entity player = server.connection(connection);
        const std::int32_t ghost = server.ghost_info(ship_of(server.world(), connection)).id;
        const std::uint64_t dropped = server.stats().commands_dropped;
        for (std::uint32_t m = 0; m < 3 * hz; ++m) send(host.client(0), kChannelSnapshot, helm_commands(ghost, server.tick().value + 1, 1, SeaHelm{}));
        run(host, now, 1);
        const NetAuthority* a = server.world().alive(player) ? server.world().get_read<NetAuthority>(player) : nullptr;
        std::printf("  %u Hz: %llu of %u messages dropped, %u records, %u kicks\n", hz, static_cast<unsigned long long>(server.stats().commands_dropped - dropped), 3 * hz,
                    a != nullptr ? a->violations : 0, a != nullptr ? a->kicks : 0);
        check(server.stats().commands_dropped - dropped > 0, "the bucket drops what is over it");
        check(a != nullptr && a->violations == 0 && a->kicks == 0, "a stall is no flood");
    }
}

// A game that sends one event a tick has as many on their way as a stall had ticks; without a stall the limit of a tick holds.
JAGE_TEST(authority_policy, a_stall_that_ends_in_a_burst_of_events_never_closes_the_client) {
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
    w.write(schema::find_type("AuthShot")->hash, 64);
    const AuthShot shot{1, {0.5f}};
    const Program* p = full_program(schema::find_type("AuthShot")->hash);
    encode(*p, nullptr, forged_image(*p, &shot).data(), w);
    std::vector<std::uint8_t> event;
    w.copy_to(event);
    for (const std::uint32_t hz : {30u, 60u, 120u}) {
        std::int64_t now = 0;
        LocalHostOptions options = sea_host(1, now);
        options.hz = hz;
        LocalHost host(std::move(options));
        run(host, now, 1);
        Session& client = host.client(0);
        const auto& stats = host.server().server()->stats();
        const std::uint64_t before = stats.events_received;
        const std::uint32_t held = std::min(9 * hz, 1000u);  // a client's reliable window is 1024 messages
        for (int i = 0; i < 4; ++i) {
            if (i % 2 != 0) now += 9'000'000'000;  // the server stands itself
            else
                for (const std::int64_t end = now + 9'000'000'000; now < end;) {
                    now += kFrame;
                    host.update_server(now);
                }
            for (std::uint32_t n = 0; n < held; ++n) send(client, kChannelReliable, event);
            run(host, now, 1);
        }
        std::printf("  %u Hz: %llu of %u events after four stalls of 9 s\n", hz, static_cast<unsigned long long>(stats.events_received - before), 4 * held);
        check(stats.events_received - before == 4 * held && client.transport_client()->state() == net::ClientState::Connected, "every event of the stalls arrives and the client stays");
        for (int i = 0; i < 30; ++i) {
            for (std::uint32_t n = 0; n < 300; ++n) send(client, kChannelReliable, event);
            run(host, now, 0.05);
        }
        check(client.transport_client()->state() == net::ClientState::Disconnected, "300 events a tick without a stall close it");
    }
}

// Bug: silence was measured from the last message, so a client that sent only keepalives saved up an event for each tick without a limit.
JAGE_TEST(authority_policy, a_client_that_sends_only_keepalives_saves_up_no_events) {
    BitWriter w;
    w.write(static_cast<std::uint8_t>(detail::Msg::Event), 8);
    w.write(schema::find_type("AuthShot")->hash, 64);
    const AuthShot shot{1, {0.5f}};
    const Program* p = full_program(schema::find_type("AuthShot")->hash);
    encode(*p, nullptr, forged_image(*p, &shot).data(), w);
    std::vector<std::uint8_t> event;
    w.copy_to(event);
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 1);
    Session& client = host.client(0);
    ServerReplication& server = *host.server().server();
    const std::uint32_t limit = server.config().max_events_per_tick;
    // the client's transport alone runs: no command, no acknowledgement of a snapshot
    for (const std::int64_t end = now + 60'000'000'000; now < end;) {
        now += kFrame;
        client.transport_client()->update(now);
        host.update_server(now);
    }
    check(client.transport_client()->state() == net::ClientState::Connected, "keepalives hold the connection for a minute");
    const std::uint64_t before = server.stats().events_received;
    for (int i = 0; i < 30; ++i) {
        for (std::uint32_t n = 0; n < limit + limit / 6; ++n) send(client, kChannelReliable, event);
        run(host, now, 0.05);
    }
    std::printf("  %llu events taken after a minute of keepalives\n", static_cast<unsigned long long>(server.stats().events_received - before));
    check(client.transport_client()->state() == net::ClientState::Disconnected, "a sixth over the limit of a tick closes it as if it had never been quiet");
}

// A client that acts on a target every tick names it until it hears that the target left play.
JAGE_TEST(authority_policy, requests_for_a_target_the_client_still_shows_are_refused_without_a_record) {
    for (const bool destroyed : {false, true}) {
        Players f;
        f.policy(R"({"checks":{"reach.LootRequest":{"target":"target","reach":1000,"respond":"drop"}}})");
        const auto ghost = static_cast<std::uint64_t>(f.server.ghost_info(f.other).id);
        if (destroyed) f.world.destroy(f.other);
        else f.world.set_enabled(f.other, false);
        const std::uint64_t refused = f.server.stats().events_refused;
        const std::uint32_t tries = 2 * f.server.config().max_invalid_per_second;
        for (std::uint32_t i = 0; i < tries; ++i) f.loot_at(ghost, 0);
        const NetAuthority* a = f.world.get_read<NetAuthority>(f.player);
        check(f.server.stats().events_refused - refused == tries && f.server.received().empty(), "every request is refused");
        check(a->violations == 0 && a->kicks == 0, "the client shows the target, so nothing is held against it");
        run(f.host, f.now, 0.5);
        f.loot_at(ghost, 0);
        check(f.saw(CheckKind::Protocol) == destroyed, "a despawn the client heard of ends that");
        f.loot_at(0, 0);
        check(!f.saw(CheckKind::Protocol), "no target claims none");
    }
}

// A hostile client sends 600 messages a frame with ticks past the window: the command bucket bounds what is decoded and recorded,
// protocol.flood kicks it, nothing it sends during the notice is decoded, the history and the log stay untouched, the connection closes.
JAGE_TEST(authority_policy, a_flood_of_ticks_past_the_window_is_bounded_and_closed) {
    Players f;
    const std::int32_t ghost = f.server.ghost_info(f.ship).id;
    const std::uint32_t lead = std::min(f.server.config().max_input_lead, 127u);
    const NetTick floor{f.server.tick().value + lead + 1};
    const auto& stats = f.server.stats();
    const std::uint64_t dropped = stats.commands_dropped;
    const auto log = core::diagnostic_counts();
    const auto tick = core::fnv1a64("protocol.tick"), flood = core::fnv1a64("protocol.flood");
    std::uint64_t sent = 0, ticks = 0, records = 0, widest = 0, decoded_after_kick = 0;
    bool kicked = false;
    for (std::uint32_t step = 0; step < 30; ++step, ++ticks) {
        const std::uint64_t decoded = stats.commands + stats.commands_dropped;
        for (std::uint32_t m = 0; m < 600; ++m, ++sent) send(f.host.client(0), kChannelSnapshot, helm_commands(ghost, f.server.tick().value + lead + 4, 1, SeaHelm{}));
        f.step();
        if (kicked) decoded_after_kick += stats.commands + stats.commands_dropped - decoded;
        widest = std::max<std::uint64_t>(widest, f.authority.this_tick().size());
        for (const Violation& v : f.authority.this_tick()) {
            records += v.check == tick;
            kicked = kicked || (v.check == flood && v.response >= Response::Kick);
        }
    }
    run(f.host, f.now, 3.0);
    const auto after = core::diagnostic_counts();
    const std::uint64_t burst = f.server.config().command_burst, warnings = after.warning + after.error - log.warning - log.error;
    std::printf("  %llu messages in %llu ticks: %llu over the bucket, %llu tick records, widest tick %llu, %llu decoded after the kick, %llu warnings\n",
                static_cast<unsigned long long>(sent), static_cast<unsigned long long>(ticks), static_cast<unsigned long long>(stats.commands_dropped - dropped),
                static_cast<unsigned long long>(records), static_cast<unsigned long long>(widest), static_cast<unsigned long long>(decoded_after_kick),
                static_cast<unsigned long long>(warnings));
    check(stats.commands_dropped > dropped, "the command bucket drops what is over it");
    check(records > 0 && records <= burst + 2 * ticks, "the command bucket bounds the tick records");
    check(kicked && decoded_after_kick == 0, "protocol.flood kicks the sender and nothing it sends after is decoded");
    check(f.host.client(0).transport_client()->state() == net::ClientState::Disconnected, "the connection closes after the notice");
    const InputHistory* later = f.world.alive(f.ship) ? f.server.input_history(f.ship, ecs::type_id<SeaHelm>()) : nullptr;
    check(later == nullptr || !later->newest().valid() || later->newest().since(floor) < 0, "no tick past the window enters the input history");
    check(warnings <= 4, "the log stays short");
}

JAGE_TEST(bench, authority_passes_for_a_thousand_agents) {
    Players f(998);
    f.policy(R"({"checks":{"rate.AuthAim":{"per_second":10,"burst":2,"respond":"drop"},"cooldown.AuthAim":{"ticks":4,"respond":"drop"},"reach.LootRequest":{"target":"target","reach":10000,"line_of_sight":true,"respond":"drop"},"teleport":{"weight":1}}})");
    const auto* aim = schema::find_type("AuthAim");
    const auto* loot = schema::find_type("LootRequest");
    const auto* program = full_program(aim->hash);
    AuthAim input{};
    const auto image = forged_image(*program, &input);
    LootRequest target{};
    target.target.id = f.other.id();
    physics::link_physics_components();
    const auto wall = f.world.create<scene::Transform, physics::Collider>();
    f.world.get<scene::Transform>(wall)->position.y = -10;
    f.world.get<physics::Collider>(wall)->size = {1000, 1, 1000};
    physics::step(f.world, 1.f / 30);
    std::vector<ecs::Entity> agents;
    for (int i = 0; i < 1000; ++i) agents.push_back(f.world.create<Wallet, NetAuthority>());
    const auto teleport = core::fnv1a64("teleport");
    constexpr unsigned samples = 150;
    std::array<std::vector<double>, 5> times;
    bool valid = true;
    for (unsigned tick = 0; tick < samples + 30; ++tick) {
        f.step();
        const auto start = platform::monotonic_ns();
        for (unsigned i = 0; i < 200; ++i) valid &= within_schema(*program, image.data());
        const auto protocol = platform::monotonic_ns();
        for (unsigned i = 0; i < 200; ++i) valid &= f.authority.event(agents[200 * (tick % 5) + i], *aim, &input);
        const auto rates = platform::monotonic_ns();
        for (unsigned i = 0; i < 20; ++i) valid &= f.authority.event(f.player, *loot, &target);
        const auto reach = platform::monotonic_ns();
        for (unsigned i = 0; i < 20; ++i) f.authority.report(agents[i], teleport, 50, 8);
        const auto records = platform::monotonic_ns();
        for (unsigned i = 0; i < agents.size(); ++i) f.world.get<Wallet>(agents[i])->gold += i % 2 ? 1 : -1;
        const auto changed = platform::monotonic_ns();
        f.authority.audit();
        const auto ledger = platform::monotonic_ns();
        valid &= f.authority.this_tick().size() == 20;
        if (tick < 30) continue;
        const std::int64_t elapsed[]{protocol - start, rates - protocol, reach - rates, records - reach, ledger - changed};
        for (unsigned i = 0; i < times.size(); ++i) times[i].push_back(static_cast<double>(elapsed[i]) / 1e6);
    }
    check(valid, "200 legal actions, 20 visible requests, 20 scored records and 1000 balanced accounts per tick");
    const char* names[]{"schema", "rate_cooldown", "reach_sight", "score_record", "ledger"};
    for (unsigned i = 0; i < times.size(); ++i) {
        auto& t = times[i];
        std::sort(t.begin(), t.end());
        double sum = 0;
        for (double ms : t) sum += ms;
        std::printf("  %s ms mean %.6f p50 %.6f p99 %.6f max %.6f\n", names[i], sum / samples, t[74], t[148], t.back());
    }
}

// Sending max_events_per_tick (256) events in a tick keeps the connection; 257 closes it with ProtocolError and clears live connection stats.
JAGE_TEST(authority, a_client_past_max_events_per_tick_is_closed_and_counted) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    const std::uint32_t limit = ServerConfig{}.max_events_per_tick;
    check(limit == 256, "default max_events_per_tick is 256");
    for (std::uint32_t i = 0; i < limit; ++i) check(host.client(0).client()->send(AuthAim{0.25f, 0.5f}), "client sends event up to bound");
    run(host, now, 0.25);
    const ServerStats& stats = host.server().server()->stats();
    const ecs::Entity cconn = host.client(0).client()->connection();
    check(stats.events_received == limit, "all 256 events in one tick arrive: " + std::to_string(stats.events_received));
    check(stats.connections == 1 && stats.in_game == 1 && stats.events_overflow_closed == 0, "at the bound the connection stays in game");
    check(host.client(0).world().get_read<NetConnection>(cconn)->state == NetLinkState::Connected, "client stays connected at bound");
    for (std::uint32_t i = 0; i < limit + 1; ++i) (void)host.client(0).client()->send(AuthAim{0.25f, 0.5f});
    NetDisconnectReason seen_client_reason = NetDisconnectReason::None;
    NetDisconnectReason seen_server_reason = NetDisconnectReason::None;
    for (int f = 0; f < 30; ++f) {
        now += kFrame;
        host.update(now);
        for (const NetConnectionEvent& e : host.client(0).client()->connection_events())
            if (e.state == NetLinkState::Disconnected) seen_client_reason = e.reason;
        for (const NetConnectionEvent& e : host.server().server()->connection_events())
            if (e.state == NetLinkState::Disconnected) seen_server_reason = e.reason;
    }
    const NetConnection* nc = host.client(0).world().get_read<NetConnection>(cconn);
    const bool in_game = host.client(0).world().has<NetInGame>(cconn);
    std::printf("  after overflow: connections=%llu in_game=%llu events_received=%llu events_refused=%llu events_overflow_closed=%llu client_state=%u client_reason=%u seen_client=%u seen_server=%u client_in_game=%d\n",
                static_cast<unsigned long long>(stats.connections), static_cast<unsigned long long>(stats.in_game),
                static_cast<unsigned long long>(stats.events_received), static_cast<unsigned long long>(stats.events_refused),
                static_cast<unsigned long long>(stats.events_overflow_closed),
                static_cast<unsigned>(nc->state), static_cast<unsigned>(nc->reason),
                static_cast<unsigned>(seen_client_reason), static_cast<unsigned>(seen_server_reason), in_game ? 1 : 0);
    check(nc->state == NetLinkState::Disconnected && nc->reason == NetDisconnectReason::ProtocolError, "client sees Disconnected with ProtocolError");
    check(seen_client_reason == NetDisconnectReason::ProtocolError && seen_server_reason == NetDisconnectReason::ProtocolError, "both sides list ProtocolError in connection_events");
    check(!in_game, "client leaves the game");
    check(stats.in_game == 0 && stats.connections == 0 && stats.events_overflow_closed == 1 && stats.events_refused == 1, "server drops live counts and records the event-limit close");
}
