// The surface game netcode needs: connection events and reasons, the protocol version, not-sent input fields, send rings,
// relevancy that keeps the always-relevant, ghost type and connection numbers.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <limits>
#include <set>
#include <tuple>
#include <vector>

#include "internal.hpp"
#include "raw_client.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/version.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/net/transport.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct SurfaceTrim {
    float trim = 0;
    float hint = 0;
};
JAGE_SCHEMA_TRAITS(SurfaceTrim);
JAGE_COMPONENT_IMPL(SurfaceTrim, 1) {
    b.internal();
    JAGE_FIELD(trim).range(-1, 1);
    JAGE_FIELD(hint).not_sent();
}
struct SurfacePing {
    std::uint32_t n = 0;
};
JAGE_SCHEMA_TRAITS(SurfacePing);
JAGE_COMPONENT_IMPL(SurfacePing, 1) {
    b.internal();
    JAGE_FIELD(n);
}
// an input and an event whose default value owns heap memory, and two that copy as bytes: plain fields and an inline buffer
struct SurfaceLabelInput {
    float steer = 0;
    std::string label = "a default label longer than any small-string buffer";
};
JAGE_SCHEMA_TRAITS(SurfaceLabelInput);
JAGE_COMPONENT_IMPL(SurfaceLabelInput, 1) {
    b.internal();
    JAGE_FIELD(steer).range(-1, 1);
}
struct SurfaceLabelEvent {
    std::int32_t code = 0;
    std::string label = "a default label longer than any small-string buffer";
};
JAGE_SCHEMA_TRAITS(SurfaceLabelEvent);
JAGE_EVENT_IMPL(SurfaceLabelEvent, 1) {
    b.internal();
    b.route(schema::EventRoute::ServerToClients);
    JAGE_FIELD(code);
}
struct SurfaceByte {
    std::uint8_t value = 0;
};
JAGE_SCHEMA_TRAITS(SurfaceByte);
JAGE_STRUCT_IMPL(SurfaceByte, 1) {
    b.internal();
    JAGE_FIELD(value);
}
struct SurfaceNoteInput {
    float steer = 0;
    schema::Buffer<SurfaceByte, 8> note;
};
JAGE_SCHEMA_TRAITS(SurfaceNoteInput);
JAGE_COMPONENT_IMPL(SurfaceNoteInput, 1) {
    b.internal();
    JAGE_FIELD(steer).range(-1, 1);
    JAGE_FIELD(note);
}
// registered at run time, after its name was recorded as an input
struct SurfaceLateNote {
    float steer = 0;
    schema::Buffer<SurfaceByte, 2> note{SurfaceByte{4}, SurfaceByte{5}, SurfaceByte{6}};
};
struct SurfaceFullNoteInput {
    float steer = 0;
    schema::Buffer<SurfaceByte, 2> note{SurfaceByte{1}, SurfaceByte{2}, SurfaceByte{3}};
};
JAGE_SCHEMA_TRAITS(SurfaceFullNoteInput);
JAGE_COMPONENT_IMPL(SurfaceFullNoteInput, 1) {
    b.internal();
    JAGE_FIELD(steer).range(-1, 1);
    JAGE_FIELD(note);
}

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

LocalHostOptions sea_host(std::uint32_t clients, std::int64_t& now) {
    LocalHostOptions o;
    o.clients = clients;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        SeaRules rules;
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

// The server and every client's transport step; the clients' replication stands still, so only what a test sends reaches the server.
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

ecs::Entity singleton_of(ecs::World& w, ecs::TypeId type) {
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{type}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        if (v.count != 0) found = v.entities()[0];
    });
    return found;
}

void send(Session& client, std::uint8_t channel, const BitWriter& w) {
    std::vector<std::uint8_t> out;
    w.copy_to(out);
    (void)client.transport_client()->send(channel, out);
}

using Seen = std::set<std::tuple<std::int32_t, NetLinkState, NetDisconnectReason>>;
void collect(std::span<const NetConnectionEvent> events, Seen& seen) {
    for (const NetConnectionEvent& e : events) seen.emplace(e.id, e.state, e.reason);
}

constexpr std::uint64_t ghost_type(std::string_view name) { return core::fnv1a64(name) & ~(1ull << 63); }

// The errors emitted while it lives.
struct ErrorLog {
    std::vector<std::string> lines;
    void* before_user = nullptr;
    core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    ErrorLog() {
        core::set_diagnostic_sink(
            [](const core::Diagnostic& d, void* user) {
                if (d.severity == core::Severity::Error) static_cast<ErrorLog*>(user)->lines.emplace_back(d.message);
            },
            this);
    }
    ~ErrorLog() { core::set_diagnostic_sink(before, before_user); }
    ErrorLog(const ErrorLog&) = delete;
    ErrorLog& operator=(const ErrorLog&) = delete;
    [[nodiscard]] bool names(std::string_view type) const {
        for (const std::string& l : lines)
            if (l.find(type) != std::string::npos) return true;
        return false;
    }
};

}  // namespace

// Each client's connection opens and closes in the events of the tick that saw it, with the reason the closing side gave; a plain
// close of the other end reads ClosedByPeer, and the reason stays on the client's connection entity.
JAGE_TEST(events, connection_events_name_each_change_with_the_reason_the_closing_side_gave) {
    std::int64_t now = 0;
    LocalHost host(sea_host(3, now));
    Seen server, clients[3];
    auto frames = [&](std::uint32_t n) {
        for (std::uint32_t f = 0; f < n; ++f) {
            now += kFrame;
            host.update(now);
            collect(host.server().server()->connection_events(), server);
            for (std::size_t i = 0; i < 3; ++i) collect(host.client(i).client()->connection_events(), clients[i]);
        }
    };
    frames(120);
    std::int32_t ids[3];
    for (std::size_t i = 0; i < 3; ++i) {
        ids[i] = host.client(i).client()->connection_id();
        check(clients[i].contains({ids[i], NetLinkState::Connected, NetDisconnectReason::None}), "a client sees its connection open");
        check(server.contains({ids[i], NetLinkState::Connected, NetDisconnectReason::None}), "and the server sees it open");
    }
    ecs::World& c0 = host.client(0).world();
    c0.add(host.client(0).client()->connection(), ecs::type_id<NetDisconnectRequest>());
    c0.get<NetDisconnectRequest>(host.client(0).client()->connection())->reason = NetDisconnectReason::NotApproved;
    ecs::World& sw = host.server().world();
    const ecs::Entity s1 = host.server().server()->connection(ids[1]), s2 = host.server().server()->connection(ids[2]);
    sw.add(s1, ecs::type_id<NetDisconnectRequest>());
    sw.get<NetDisconnectRequest>(s1)->reason = NetDisconnectReason::AuthenticationFailed;
    sw.add(s2, ecs::type_id<NetDisconnectRequest>());
    frames(120);
    check(server.contains({ids[0], NetLinkState::Disconnected, NetDisconnectReason::NotApproved}), "the server hears the client's reason");
    check(clients[0].contains({ids[0], NetLinkState::Disconnected, NetDisconnectReason::NotApproved}), "the closing client keeps its own reason");
    check(clients[1].contains({ids[1], NetLinkState::Disconnected, NetDisconnectReason::AuthenticationFailed}), "a client hears the server's reason");
    check(server.contains({ids[1], NetLinkState::Disconnected, NetDisconnectReason::AuthenticationFailed}), "the server keeps its own");
    check(clients[2].contains({ids[2], NetLinkState::Disconnected, NetDisconnectReason::ClosedByPeer}), "a plain close of the server reads ClosedByPeer");
    check(server.contains({ids[2], NetLinkState::Disconnected, NetDisconnectReason::Requested}), "and Requested on the side that closed");
    const NetConnection* nc = host.client(1).world().get_read<NetConnection>(host.client(1).client()->connection());
    check(nc != nullptr && nc->state == NetLinkState::Disconnected && nc->reason == NetDisconnectReason::AuthenticationFailed, "the reason stays on the connection");
}

// A client of another game version is closed with VersionMismatch before anything streams, and reads that reason; the same version goes in game.
JAGE_TEST(authority, a_client_of_another_game_version_learns_it_from_the_closed_connection) {
    std::int64_t now = 0;
    LocalHostOptions o = sea_host(1, now);
    o.server.game_version = 2;
    o.client.game_version = 1;
    LocalHost other(o);
    run(other, now, 3.0);
    Session& client = other.client(0);
    const NetConnection* nc = client.world().get_read<NetConnection>(client.client()->connection());
    check(client.transport_client()->state() == net::ClientState::Disconnected, "the client of another version is closed");
    check(client.transport_client()->last_reason() == net::DisconnectReason::VersionMismatch, "with VersionMismatch on the wire");
    check(nc != nullptr && nc->reason == NetDisconnectReason::VersionMismatch, "which its connection reads");
    check(client.client()->version_status() == NetVersionStatus::UpdateRequired && client.client()->version_refusal_text().starts_with("Update required."), "the owner sees the client update");
    check(client.client()->stats().spawns == 0 && other.server().server()->stats().snapshots == 0, "and nothing streamed to it");
    std::int64_t later = 0;
    LocalHostOptions same = sea_host(1, later);
    same.server.game_version = same.client.game_version = 2;
    LocalHost host(same);
    run(host, later, 3.0);
    check(host.server().server()->stats().in_game == 1 && host.client(0).client()->stats().spawns > 0, "a client of the same version goes in game");
}

// A request to go in game without a version streams nothing; a truncated version and one with trailing bytes close the connection.
JAGE_TEST(authority, a_malformed_or_missing_version_never_goes_in_game) {
    std::int64_t now = 0;
    LocalHost host(sea_host(3, now));
    for (std::size_t i = 0; i < host.client_count(); ++i) replication::testing::raw_connect(host, i, now);
    for (std::uint32_t f = 0; f < 240; ++f) {
        bool all = true;
        for (std::size_t i = 0; i < 3; ++i) all = all && host.client(i).transport_client()->state() == net::ClientState::Connected;
        if (all) break;
        run_server(host, now, 1);
    }
    BitWriter in_game;
    in_game.write(static_cast<std::uint8_t>(detail::Msg::InGame), 8);
    send(host.client(0), kChannelReliable, in_game);
    BitWriter cut;
    cut.write(static_cast<std::uint8_t>(detail::Msg::Version), 8);
    cut.write(protocol_version(0).engine, 32);
    send(host.client(1), kChannelReliable, cut);
    BitWriter longer;
    detail::write_version(longer, protocol_version(0));
    longer.write(0xff, 8);
    send(host.client(2), kChannelReliable, longer);
    send(host.client(2), kChannelReliable, in_game);
    run_server(host, now, 60);
    check(host.server().server()->stats().in_game == 0 && host.server().server()->stats().snapshots == 0, "no connection goes in game without its version");
    check(host.client(0).transport_client()->state() == net::ClientState::Connected, "a client without a version stays connected while it may still come");
    for (std::size_t i = 1; i < 3; ++i) {
        check(host.client(i).transport_client()->state() == net::ClientState::Disconnected, "a malformed version closes the connection");
        check(host.client(i).transport_client()->last_reason() == net::DisconnectReason::ProtocolError, "as a protocol violation");
    }
}

// A not-sent field of an input stays on the client: the server applies the sent fields and sees the default for it; a sent field
// outside its range is refused through the same path.
JAGE_TEST(authority, a_not_sent_input_field_stays_on_the_client) {
    check(register_input(ecs::type_id<SurfaceTrim>()), "the trim registers as an input");
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    const std::int32_t id = host.client(0).client()->connection_id();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const ecs::Entity server_ship = ship_of(sw, id), client_ship = ship_of(cw, id);
    check(sw.alive(server_ship) && cw.alive(client_ship), "the client's ship is on both ends");
    sw.add(server_ship, ecs::type_id<SurfaceTrim>());
    cw.add(client_ship, ecs::type_id<SurfaceTrim>());
    for (std::uint32_t f = 0; f < 60; ++f) {
        *cw.get<SurfaceTrim>(client_ship) = SurfaceTrim{0.5f, 7};
        now += kFrame;
        host.update(now);
    }
    const SurfaceTrim* applied = sw.get_read<SurfaceTrim>(server_ship);
    const InputHistory* mine = host.client(0).client()->input_history(client_ship, ecs::type_id<SurfaceTrim>());
    SurfaceTrim sampled{};
    if (mine != nullptr && !mine->empty()) host.client(0).client()->input_value(ecs::type_id<SurfaceTrim>(), (*mine)[mine->size() - 1].value, &sampled);
    std::printf("  server trim %.2f hint %.2f, client history hint %.2f\n", applied != nullptr ? static_cast<double>(applied->trim) : -9.0,
                applied != nullptr ? static_cast<double>(applied->hint) : -9.0, static_cast<double>(sampled.hint));
    check(applied != nullptr && applied->trim == 0.5f, "the sent field arrives");
    check(applied != nullptr && applied->hint == 0, "the not-sent field never leaves the client");
    check(sampled.hint == 7, "the client's own history keeps it");
    const Program* p = command_program(ecs::type_id<SurfaceTrim>());
    const Program* full = full_program(ecs::type_id<SurfaceTrim>());
    check(p != nullptr && full != nullptr && p->ops.size() + 1 == full->ops.size(), "the command program leaves the field out");
    const std::uint64_t invalid = host.server().server()->stats().inputs_invalid;
    for (std::uint32_t f = 0; f < 10; ++f) {
        const SurfaceTrim bad{std::numeric_limits<float>::quiet_NaN(), 0};
        std::vector<std::uint8_t> image;
        capture(*p, &bad, image);
        std::memcpy(image.data(), &bad, sizeof bad);
        BitWriter w;
        w.write(static_cast<std::uint8_t>(detail::Msg::Commands), 8);
        w.varint(0);
        w.write(0, 32);
        w.varint(0);  // timeline
        w.varint(0);
        w.varint(0);
        w.varint(1);
        w.varint(static_cast<std::uint32_t>(host.server().server()->ghost_info(server_ship).id));
        w.write(ecs::type_id<SurfaceTrim>(), 64);
        w.varint(1);
        w.varint(host.server().server()->tick().value + 1);
        encode(*p, nullptr, image.data(), w);
        send(host.client(0), kChannelSnapshot, w);
        run_server(host, now, 2);
    }
    check(host.server().server()->stats().inputs_invalid > invalid, "a non-finite sent field is refused");
    check(std::isfinite(sw.get_read<SurfaceTrim>(server_ship)->trim), "and never reaches the server's entity");
}

namespace {

// A server and a client with the ghost type surface.box; the client goes in game at once.
LocalHostOptions box_host(std::int64_t& now) {
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        const ecs::Entity box = s.world().create<scene::Transform>();
        const GhostConfig config{.name = "surface.box"};
        if (ServerReplication* r = s.server()) (void)r->register_prefab(box, config);
        if (ClientReplication* c = s.client()) {
            (void)c->register_prefab(box, config);
            if (const ecs::Entity conn = c->connection(); s.world().alive(conn)) s.world().add(conn, ecs::type_id<NetInGame>());
        }
    };
    return o;
}

}  // namespace

// Rings from NetSendSettings: a ghost beyond a ring goes at most every ring interval; a near, an always-relevant and a carrier every tick.
JAGE_TEST(interest, send_rings_space_out_far_ghosts_but_never_an_always_relevant_one_or_a_carrier) {
    std::int64_t now = 0;
    LocalHost host(box_host(now));
    ecs::World& sw = host.server().world();
    NetSendSettings* send = sw.get<NetSendSettings>(singleton_of(sw, ecs::type_id<NetSendSettings>()));
    check(send != nullptr, "the server world holds the send settings");
    send->ring1_radius = 50;
    send->ring1_interval = 4;
    send->ring2_radius = 200;
    send->ring2_interval = 10;
    const float x[5] = {10, 120, 400, 400, 400};
    ecs::Entity boxes[5];
    for (std::size_t i = 0; i < 5; ++i) {
        boxes[i] = host.server().server()->spawn(ghost_type("surface.box"));
        sw.get<scene::Transform>(boxes[i])->position = schema::Vec3{x[i], 0, 0};
    }
    sw.add(boxes[3], ecs::type_id<NetAlwaysRelevant>());
    sw.add(boxes[4], ecs::type_id<NetCarrier>());
    run(host, now, 1.0);
    const ecs::Entity conn = host.server().server()->connection(host.client(0).client()->connection_id());
    sw.add(conn, ecs::type_id<NetFocus>());
    ClientReplication& client = *host.client(0).client();
    std::uint32_t updates[5] = {}, last[5] = {};
    for (std::uint32_t f = 0; f < 180; ++f) {
        for (const ecs::Entity b : boxes) sw.get<scene::Transform>(b)->position.z += 0.01f;
        now += kFrame;
        host.update(now);
        for (std::size_t i = 0; i < 5; ++i) {
            const GhostInfo g = client.ghost_info(client.ghost_entity(host.server().server()->ghost_info(boxes[i]).id));
            if (g.ghost && g.newest_tick.value != last[i]) ++updates[i], last[i] = g.newest_tick.value;
        }
    }
    std::printf("  updates in 90 ticks: near %u, beyond 50 m (every 4) %u, beyond 200 m (every 10) %u, always relevant at 400 m %u, carrier at 400 m %u\n", updates[0], updates[1], updates[2], updates[3],
                updates[4]);
    check(updates[0] >= 80 && updates[3] >= 80, "a near and an always-relevant ghost go every tick");
    check(updates[4] >= 80, "a carrier goes every tick: a client holds it where a snapshot came without it");
    check(updates[1] >= 18 && updates[1] <= 26, "beyond the first ring every fourth tick");
    check(updates[2] >= 7 && updates[2] <= 12 && updates[2] < updates[1], "beyond the second every tenth");
}

// In the set-is-relevant mode an empty set takes every ghost away but the always-relevant one.
JAGE_TEST(interest, the_relevancy_set_never_takes_an_always_relevant_ghost_away) {
    std::int64_t now = 0;
    LocalHost host(box_host(now));
    ecs::World& sw = host.server().world();
    const ecs::Entity plain = host.server().server()->spawn(ghost_type("surface.box"));
    const ecs::Entity always = host.server().server()->spawn(ghost_type("surface.box"));
    sw.add(always, ecs::type_id<NetAlwaysRelevant>());
    run(host, now, 1.0);
    ClientReplication& client = *host.client(0).client();
    check(client.stats().ghosts == 2, "both ghosts arrive while relevancy is off");
    host.server().server()->set_relevancy_mode(NetRelevancyMode::SetIsRelevant);
    run(host, now, 1.0);
    check(!client.ghost_info(client.ghost_entity(host.server().server()->ghost_info(plain).id)).ghost, "a ghost the set does not name leaves");
    check(client.ghost_info(client.ghost_entity(host.server().server()->ghost_info(always).id)).ghost, "the always-relevant one stays");
}

namespace {

// A spot in one of the spaces a server counts in, and the places around it: metres east, up and south. 806 km out a float steps 62 mm.
struct Spot {
    const char* name;
    scene::WorldSpace space;
    schema::Vec3d base;
    [[nodiscard]] schema::Vec3d at(double x, double y, double z) const {
        if (space == scene::WorldSpace::Geodetic) return core::geo::from_local(core::geo::enu_frame_at(base), {x, y, z});
        return {base.x + x, base.y + y, base.z + z};
    }
    void put(ecs::World& w, ecs::Entity e, double x, double y, double z) const {
        const schema::Vec3d p = at(x, y, z);
        if (space == scene::WorldSpace::Local) w.get<scene::Transform>(e)->position = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        else w.get<scene::WorldPosition>(e)->ecef = p;
    }
};

std::vector<Spot> spots() {
    return {{"Local", scene::WorldSpace::Local, {}},
            {"Flat, 806 km out", scene::WorldSpace::Flat, {-806'000.0, 0, 390'000.0}},
            {"Geodetic", scene::WorldSpace::Geodetic, core::geo::to_ecef({54.3, 10.1, 0})}};
}

const Spot kHere{"Local", scene::WorldSpace::Local, {}};

// Three ghost types in a zone that shows 100 m around: one that follows it, one seen from 400 m, one seen from 600 m.
LocalHostOptions radius_host(std::uint32_t clients, std::int64_t& now, const Spot& spot = kHere, std::uint32_t snapshot_bytes = 1150) {
    LocalHostOptions o;
    o.clients = clients;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.enter_radius = 100;
    o.server.leave_radius = 116;
    o.server.snapshot_bytes = snapshot_bytes;
    o.server.world_space = spot.space;
    o.setup = [spot](Session& s) {
        ecs::World& w = s.world();
        const auto add = [&](const char* name, float enter) {
            const ecs::Entity prefab = spot.space == scene::WorldSpace::Local ? w.create<scene::Transform>() : w.create<scene::WorldPosition, scene::Transform>();
            GhostConfig config;
            config.name = name;
            config.enter_radius = enter;
            if (ServerReplication* r = s.server()) (void)r->register_prefab(prefab, config);
            if (ClientReplication* c = s.client()) (void)c->register_prefab(prefab, config);
        };
        add("radius.plain", 0);
        add("radius.arrival", 400);
        add("radius.capsule", 600);
        ClientReplication* const c = s.client();
        if (c == nullptr) return;
        w.add(c->connection(), ecs::type_id<NetInGame>());
        if (spot.space == scene::WorldSpace::Local) return;
        scene::SceneOrigin& origin = *w.get<scene::SceneOrigin>(w.create<scene::SceneOrigin>());
        origin.space = spot.space;
        origin.ecef = spot.base;
        if (spot.space == scene::WorldSpace::Geodetic) origin.frame_ecef = spot.base;
    };
    return o;
}

bool sees(LocalHost& host, std::size_t client, ecs::Entity ghost) {
    const std::int32_t id = host.server().server()->ghost_info(ghost).id;
    ClientReplication& c = *host.client(client).client();
    return id != 0 && c.ghost_info(c.ghost_entity(id)).ghost;
}

void look_from(LocalHost& host, std::size_t client, const schema::Vec3d& place) {
    ecs::World& w = host.server().world();
    const ecs::Entity connection = host.server().server()->connection(host.client(client).client()->connection_id());
    if (!w.has<NetFocus>(connection)) w.add(connection, ecs::type_id<NetFocus>());
    w.get<NetFocus>(connection)->position = place;
}

ecs::Entity spawn_at(LocalHost& host, const Spot& spot, std::string_view type, double x, double y, double z) {
    const ecs::Entity e = host.server().server()->spawn(ghost_type(type));
    spot.put(host.server().world(), e, x, y, z);
    return e;
}

}  // namespace

JAGE_TEST(interest, a_type_with_a_radius_of_its_own_comes_at_it_and_leaves_past_its_margin_on_each_client_alone) {
    for (const Spot& spot : spots()) {
        const std::string in = std::string(" (") + spot.name + ")";
        std::int64_t now = 0;
        LocalHost host(radius_host(2, now, spot));
        run(host, now, 0.5);
        ecs::World& sw = host.server().world();
        look_from(host, 0, spot.base);
        look_from(host, 1, spot.at(-20, 0, 0));
        const ecs::Entity plain = spawn_at(host, spot, "radius.plain", 390, 0, 0);
        const ecs::Entity arrival = spawn_at(host, spot, "radius.arrival", 390, 0, 0);
        const ecs::Entity edge = spawn_at(host, spot, "radius.arrival", 0, 0, 400.02);
        run(host, now, 0.5);
        check(sees(host, 0, arrival) && !sees(host, 1, arrival), "a type of 400 m is there at 390 m and not at 410 m" + in);
        check(!sees(host, 0, plain) && !sees(host, 1, plain), "a type without a radius of its own keeps the zone's 100 m" + in);
        check(!sees(host, 0, edge), "20 mm beyond the radius is beyond it" + in);
        spot.put(sw, edge, 0, 0, 399.98);
        spot.put(sw, arrival, 410, 0, 0);
        run(host, now, 0.5);
        check(sees(host, 0, edge), "20 mm inside is inside" + in);
        check(sees(host, 0, arrival) && !sees(host, 1, arrival), "at 410 m the client that knew it keeps it and no other gets it" + in);
        look_from(host, 1, spot.at(100, 0, 0));
        spot.put(sw, arrival, 425, 0, 0);
        run(host, now, 0.5);
        check(!sees(host, 0, arrival) && sees(host, 1, arrival), "past the margin it leaves that client alone" + in);
    }
}

JAGE_TEST(interest, a_radius_of_its_own_counts_along_the_ground_and_an_entitys_goes_before_its_types) {
    for (const Spot& spot : spots()) {
        const std::string in = std::string(" (") + spot.name + ")";
        std::int64_t now = 0;
        LocalHost host(radius_host(1, now, spot));
        run(host, now, 0.5);
        ecs::World& sw = host.server().world();
        look_from(host, 0, spot.base);
        const ecs::Entity above = spawn_at(host, spot, "radius.capsule", 50, 240, 0);
        const ecs::Entity far_above = spawn_at(host, spot, "radius.capsule", 0, 240, 595);
        const ecs::Entity plain = spawn_at(host, spot, "radius.plain", 50, 240, 0);
        const ecs::Entity limited = spawn_at(host, spot, "radius.plain", 0, 240, 50);
        sw.add(limited, ecs::type_id<NetRelevanceRadius>());
        *sw.get<NetRelevanceRadius>(limited) = {600, 620, 200};
        const auto hangs_at = [&](double height) {
            spot.put(sw, limited, 0, height, 50);
            run(host, now, 0.5);
            return sees(host, 0, limited);
        };
        run(host, now, 0.5);
        check(sees(host, 0, above), "240 m above a spot 50 m away is in reach" + in);
        check(sees(host, 0, far_above), "and so 595 m away, 641 m through the air" + in);
        check(!sees(host, 0, plain), "the zone's radius counts through the air" + in);
        check(!sees(host, 0, limited), "a height limit of 200 m leaves one at 240 m out" + in);
        check(hangs_at(190) && hangs_at(215) && !hangs_at(225), "it comes below the limit and leaves above the limit and the margin" + in);
        check(hangs_at(190), "and comes back" + in);
        sw.remove(limited, ecs::type_id<NetRelevanceRadius>());
        run(host, now, 0.5);
        check(!sees(host, 0, limited), "without the component its type's radius holds, here the zone's" + in);
    }
}

// The wire of a client is the same bytes with and without a ghost that has a radius of its own and is out of it.
JAGE_TEST(interest, types_without_a_radius_of_their_own_go_out_bit_for_bit_as_before) {
    const auto wire = [](bool other) {
        std::int64_t now = 0;
        LocalHost host(radius_host(1, now, kHere, 320));
        run(host, now, 0.4);
        look_from(host, 0, {});
        std::vector<ecs::Entity> plain;
        for (int i = 0; i < 40; ++i) plain.push_back(spawn_at(host, kHere, "radius.plain", 6 * i, 0, 0));
        if (other) (void)spawn_at(host, kHere, "radius.capsule", 700, 0, 0);
        std::vector<std::uint8_t> out;
        for (int f = 0; f < 120; ++f) {
            for (std::size_t i = 0; i < plain.size(); ++i) kHere.put(host.server().world(), plain[i], 6 * static_cast<double>(i) - 0.25 * f, 0, 0.1 * f);
            host.update(now += kFrame);
            const auto last = host.server().server()->last_snapshot();
            out.insert(out.end(), last.begin(), last.end());
        }
        return out;
    };
    const std::vector<std::uint8_t> alone = wire(false), beside = wire(true);
    check(alone.size() > 10'000 && alone == beside, "120 frames of 40 bodies that come and go are the same bytes");
}

JAGE_TEST(interest, a_ghost_beyond_the_general_radius_takes_no_room_from_a_near_one_in_a_full_snapshot) {
    struct Counted { std::uint32_t near = 0, far = 0; };
    const auto measure = [](bool with_far) {
        std::int64_t now = 0;
        LocalHost host(radius_host(1, now, kHere, 320));
        run(host, now, 0.4);
        ServerReplication& server = *host.server().server();
        ClientReplication& client = *host.client(0).client();
        ecs::World& sw = host.server().world();
        look_from(host, 0, {});
        std::vector<ecs::Entity> near, far;
        for (int i = 0; i < 48; ++i) near.push_back(spawn_at(host, kHere, "radius.plain", 5 + i, 0, 0));
        run(host, now, 1.0);
        for (int i = 0; with_far && i < 16; ++i) {
            far.push_back(spawn_at(host, kHere, "radius.capsule", 350 + 10 * i, 0, 0));
            sw.add(far.back(), ecs::type_id<NetImportance>());
            sw.get<NetImportance>(far.back())->value = 40;
        }
        std::vector<std::uint32_t> last(near.size(), 0);
        Counted n;
        for (int step = 0; step < 60; ++step) {
            for (const ecs::Entity e : near) sw.get<scene::Transform>(e)->position.z += 0.25f;
            for (const ecs::Entity e : far) sw.get<scene::Transform>(e)->position.z += 0.25f;
            host.update(now += kFrame);
            for (std::size_t i = 0; i < near.size(); ++i) {
                const GhostInfo g = client.ghost_info(client.ghost_entity(server.ghost_info(near[i]).id));
                if (!g.ghost || g.newest_tick.value == last[i]) continue;
                last[i] = g.newest_tick.value;
                ++n.near;
            }
        }
        run(host, now, 1.0);
        for (const ecs::Entity e : far) n.far += sees(host, 0, e) ? 1u : 0u;
        return n;
    };
    const Counted alone = measure(false), beside = measure(true);
    std::printf("  320 bytes a snapshot, 48 near bodies: %u updates alone, %u beside 16 far ones of importance 40\n", alone.near, beside.near);
    check(alone.near > 0 && beside.near == alone.near, "the near bodies arrive as often as without the far ones");
    check(beside.far == 16, "and the far ones arrive once the near ones leave room");
}

JAGE_TEST(interest, a_mirror_of_a_neighbour_zone_keeps_its_types_radius) {
    std::int64_t now_a = 0, now_b = 0;
    LocalHost a(radius_host(1, now_a)), b(radius_host(1, now_b));
    run(a, now_a, 0.4);
    run(b, now_b, 0.4);
    ServerReplication& server = *b.server().server();
    const ecs::Entity arrival = spawn_at(b, kHere, "radius.arrival", 380, 120, 0), plain = spawn_at(b, kHere, "radius.plain", 10, 0, 0);
    check(server.in_own_radius(arrival, {}) && server.in_own_radius(arrival, {-40, 0, 0}) && !server.in_own_radius(arrival, {-41, 0, 0}) &&
              server.in_own_radius(arrival, {-41, 0, 0}, 12) && !server.in_own_radius(plain, {}), "the source tells who is known at 420 m, and nothing of a type that follows the zone's");
    const ecs::Entity mirror = a.server().server()->peer_mirror({}, server.peer_snapshot(arrival));
    look_from(a, 0, {});
    run(a, now_a, 0.5);
    check(mirror.valid() && sees(a, 0, mirror), "a client of the other zone sees it at 380 m");
}

// The acceptance scale: 80 clients and 200 bodies on 1 km, with and without 16 things seen from 600 m.
JAGE_TEST(interest, sixteen_far_seen_ghosts_cost_eighty_clients_a_few_tests_each) {
    double cost[2] = {};
    for (const int far_count : {0, 16}) {
        std::int64_t now = 0;
        LocalHost host(radius_host(80, now));
        run(host, now, 1.0);
        check(host.server().server()->stats().in_game == 80, "all clients are in the game");
        for (std::size_t i = 0; i < 80; ++i) look_from(host, i, {static_cast<double>(i % 10) * 110 - 495, 0, static_cast<double>(i / 10) * 125 - 437.5});
        for (int i = 0; i < 200; ++i) (void)spawn_at(host, kHere, "radius.plain", (i * 73) % 1000 - 500, 0, (i * 137) % 1000 - 500);
        std::vector<ecs::Entity> far;
        for (int i = 0; i < far_count; ++i) far.push_back(spawn_at(host, kHere, "radius.capsule", (i % 4) * 260 - 390, i % 2 == 0 ? 240 : 0, (i / 4) * 260 - 390));
        run(host, now, 0.5);
        std::vector<double> sends;
        for (int f = 0; f < 120; ++f) {
            const std::uint64_t before = host.server().server()->stats().ticks;
            host.update(now += kFrame);
            if (host.server().server()->stats().ticks != before) sends.push_back(host.server().server()->stats().interest_ns / 1000);
        }
        std::sort(sends.begin(), sends.end());
        cost[far_count == 0 ? 0 : 1] = sends.empty() ? 0 : sends[sends.size() / 2];
        if (far_count != 0) check(sees(host, 0, far.front()) && !sees(host, 0, far.back()), "a client sees the one 115 m away, 240 m up, and not the one 1200 m away");
    }
    std::printf("  80 clients, 200 bodies: the interest pass takes %.1f us a send, %.1f us with 16 ghosts of 600 m (median)\n", cost[0], cost[1]);
}

// The ghost types name their prefab, image bytes and buffers; a connection's numbers come from both replication and the transport.
JAGE_TEST(events, ghost_types_and_connection_numbers_answer_what_went_over_the_wire) {
    std::int64_t now = 0;
    LocalHost host(sea_host(1, now));
    run(host, now, 2.0);
    bool ship = false;
    for (const GhostTypeStats& t : host.server().server()->type_stats())
        if (t.name == "sea.ship") ship = host.server().world().alive(t.prefab) && t.image_bytes > 0 && t.ghosts == 1 && t.bytes > 0;
    check(ship, "the ship type names its prefab, the bytes of its image, its ghost and what it sent");
    const ecs::Entity conn = host.server().server()->connection(host.client(0).client()->connection_id());
    NetConnectionInfo s;
    check(host.server().server()->connection_info(conn, s), "the server knows its connection");
    check(s.snapshots > 0 && s.newest_input.valid() && s.newest_snapshot.valid() && s.transport.packets_sent > 0, "with snapshots, inputs and packets");
    const NetConnectionInfo c = host.client(0).client()->connection_info();
    check(c.id == s.id && c.snapshots > 0 && c.newest_snapshot.valid() && c.transport.packets_received > 0, "the client's side agrees");
    NetConnectionInfo none;
    check(!host.server().server()->connection_info(ecs::Entity{}, none), "a null entity is no connection");
}

// Every part of the protocol version follows what it covers: the game's number, the network events and inputs, the replicated components.
JAGE_TEST(wire_format, the_protocol_version_follows_each_of_its_parts) {
    const NetProtocolVersion a = protocol_version(1), b = protocol_version(2);
    check(a.engine == b.engine && a.events == b.events && a.components == b.components && a.game == 1 && b.game == 2, "the game part is the game's number");
    check(a.engine == static_cast<std::uint32_t>(net::kDefaultProtocolId & 0xffffffffu), "the engine part is the wire format's");
    register_event_component(ecs::type_id<SurfacePing>(), kRouteToServer);
    const NetProtocolVersion c = protocol_version(1);
    check(c.events != a.events && c.components == a.components, "a new network event changes the events part alone");
    check(register_input(ecs::type_id<SurfaceTrim>()), "the trim registers as an input");
    const NetProtocolVersion d = protocol_version(1);
    check(d.events != c.events && d.components == a.components, "so does a new input");
    check(refused_parts(d, protocol_version(1), {}) == 0 && refused_parts(d, c, {}) == kVersionEvents, "the parts compare whole");
    scripting::clear_running_code();
    (void)scripting::set_running_code("1a2b3c4d5e6f708192a3b4c5d6e7f8091a2b3c4d5e6f708192a3b4c5d6e7f809", "Game");
    const NetProtocolVersion e = protocol_version(1);
    check(e.code == 0x1a2b3c4d5e6f7081ull && e.events == d.events && e.components == d.components && e.game == d.game && e.build == d.build,
          "a changed running code changes the code part alone, its first 16 hex digits");
    scripting::clear_running_code();
    (void)scripting::set_running_code("untrusted", "a wildcard");
    check(protocol_version(1).code == 0, "an untrusted code sends 0");
    scripting::clear_running_code();
    const std::string_view commit = core::build_commit();
    std::uint64_t expected = 0;
    if (commit.size() >= 12 && commit.find_first_not_of("0123456789abcdef") >= 12) expected = std::strtoull(std::string(commit.substr(0, 12)).c_str(), nullptr, 16);
    check(e.build == expected && (commit == "unknown" || e.build != 0), "the build part is the engine commit's first 12 hex digits");
}

// A default value that owns heap memory would be shared by the byte copy replication makes of it: its input and its event are refused by name.
JAGE_TEST(wire_format, an_input_or_event_whose_default_owns_memory_is_refused_by_name) {
    ErrorLog log;
    const bool input = register_input(ecs::type_id<SurfaceLabelInput>()) || is_input(ecs::type_id<SurfaceLabelInput>());
    const bool full = register_input(ecs::type_id<SurfaceFullNoteInput>()) || is_input(ecs::type_id<SurfaceFullNoteInput>());
    const Program* event = full_program(ecs::type_id<SurfaceLabelEvent>());
    std::printf("  register_input %s and %s, event program %s, %zu errors\n", input ? "accepted" : "refused", full ? "accepted" : "refused", event != nullptr ? "built" : "refused",
                log.lines.size());
    check(!input, "an input with a std::string member is refused");
    check(log.names("SurfaceLabelInput"), "the refusal names the input type");
    check(!full && log.names("SurfaceFullNoteInput"), "an input whose default buffer is filled past its inline capacity is refused by name");
    // a script event whose nested struct field holds a buffer with data in its default: registration empties it, so its bytes share nothing
    static std::uint8_t held[1] = {3};
    JageFieldDesc hold_f[1]{};
    hold_f[0] = JageFieldDesc{"bytes", nullptr, static_cast<std::uint32_t>(schema::Kind::Buffer), 0, sizeof(JageBuffer), 1, ecs::type_id<SurfaceByte>(),
                              static_cast<std::uint32_t>(schema::Kind::Struct), sizeof(SurfaceByte), 0, 0, 0, 0, 0, 0, 0, nullptr};
    JageFieldDesc outer_f[1]{};
    outer_f[0] = JageFieldDesc{"hold", nullptr, static_cast<std::uint32_t>(schema::Kind::Struct), 0, sizeof(JageBuffer), 1, core::fnv1a64("SurfaceScriptHold"), 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    JageBuffer nested_default{};
    nested_default.data = held;
    nested_default.count = 1;
    nested_default.capacity = 1;
    nested_default.element_size = 1;
    nested_default.element_align = 1;
    JageTypeDesc nd[2]{};
    nd[0] = JageTypeDesc{"SurfaceScriptHold", "", 1, sizeof(JageBuffer), 8, 0, hold_f, nullptr, 1, 0, nullptr, nullptr, 0, 0, nullptr};
    nd[1] = JageTypeDesc{"SurfaceScriptNested", "", 1, sizeof(JageBuffer), 8, JAGE_TYPE_EVENT, outer_f, nullptr, 1, 0, &nested_default, nullptr,
                         static_cast<std::uint32_t>(schema::EventRoute::ServerToClients), 0, nullptr};
    std::string error;
    check(scripting::register_types(std::span<const JageTypeDesc>(nd, 2), error), "the nested script types register");
    const schema::Type* nested = schema::find_type(core::fnv1a64("SurfaceScriptNested"));
    const auto* kept = nested != nullptr ? static_cast<const JageBuffer*>(nested->defaults) : nullptr;
    check(kept != nullptr && kept->data == nullptr && kept->count == 0, "registration empties the nested buffer of a script default");
    check(nested != nullptr && defaults_copy_as_bytes(*nested) && !log.names("SurfaceScriptNested"), "a default with emptied buffers copies as bytes and is not refused");
    // a script event whose struct field names its own type: its registration is refused for the cycle
    JageFieldDesc self_f[2]{};
    self_f[0] = JageFieldDesc{"bytes", nullptr, static_cast<std::uint32_t>(schema::Kind::Buffer), 0, sizeof(JageBuffer), 1, ecs::type_id<SurfaceByte>(),
                              static_cast<std::uint32_t>(schema::Kind::Struct), sizeof(SurfaceByte), 0, 0, 0, 0, 0, 0, 0, nullptr};
    self_f[1] = JageFieldDesc{"self", nullptr, static_cast<std::uint32_t>(schema::Kind::Struct), 0, 2 * sizeof(JageBuffer), 1, core::fnv1a64("SurfaceScriptSelf"), 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    const JageTypeDesc self_d{"SurfaceScriptSelf", "", 1, 2 * sizeof(JageBuffer), 8, JAGE_TYPE_EVENT, self_f, nullptr, 2, 0, nullptr, nullptr,
                              static_cast<std::uint32_t>(schema::EventRoute::ServerToClients), 0, nullptr};
    check(!scripting::register_types(std::span<const JageTypeDesc>(&self_d, 1), error), "a script type naming itself is refused at registration");
    check(error.find("SurfaceScriptSelf") != std::string::npos && error.find("cyclic struct field") != std::string::npos, "the refusal names the type and the cycle");
    check(full_program(core::fnv1a64("SurfaceScriptSelf")) == nullptr, "a type that did not register has no program");
    check(event == nullptr && log.names("SurfaceLabelEvent"), "an event with a std::string member gets no program, named in an error");
}

// Plain fields and an inline buffer copy as bytes: such an input registers and its program builds.
JAGE_TEST(wire_format, an_input_whose_default_copies_as_bytes_registers) {
    ErrorLog log;
    check(register_input(ecs::type_id<SurfaceTrim>()) && is_input(ecs::type_id<SurfaceTrim>()), "a trivial input registers");
    check(register_input(ecs::type_id<SurfaceNoteInput>()) && is_input(ecs::type_id<SurfaceNoteInput>()), "an input with an inline buffer registers");
    check(full_program(ecs::type_id<SurfaceNoteInput>()) != nullptr, "its program builds");
    check(log.lines.empty(), "without an error");
}

// A script type's buffers live on the heap and are empty in its default: its input and its event register, and a value with buffer
// elements started from a byte copy of that default round-trips through its image.
JAGE_TEST(wire_format, a_script_input_or_event_with_a_buffer_registers_and_round_trips_through_an_image) {
    ErrorLog log;
    JageFieldDesc f[2]{};
    f[0] = JageFieldDesc{"steer", nullptr, static_cast<std::uint32_t>(schema::Kind::F32), 0, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, nullptr};
    f[1] = JageFieldDesc{"note", nullptr, static_cast<std::uint32_t>(schema::Kind::Buffer), 8, sizeof(JageBuffer), 1, ecs::type_id<SurfaceByte>(),
                         static_cast<std::uint32_t>(schema::Kind::Struct), sizeof(SurfaceByte), 0, 0, 0, 0, 0, 0, 0, nullptr};
    alignas(8) std::uint8_t defaults[8 + sizeof(JageBuffer)]{};
    const float steer = 0.25f;
    std::memcpy(defaults, &steer, sizeof steer);
    JageTypeDesc d[2]{};
    d[0] = JageTypeDesc{"SurfaceScriptInput", "", 1, sizeof defaults, 8, JAGE_TYPE_COMPONENT, f, nullptr, 2, 0, defaults, nullptr, 0, 0, nullptr};
    d[1] = JageTypeDesc{"SurfaceScriptEvent", "", 1, sizeof defaults, 8, JAGE_TYPE_EVENT, f, nullptr, 2, 0, defaults, nullptr,
                        static_cast<std::uint32_t>(schema::EventRoute::ServerToClients), 0, nullptr};
    std::string error;
    check(scripting::register_types(std::span<const JageTypeDesc>(d, 2), error), "the script types register");
    const std::uint64_t input = core::fnv1a64("SurfaceScriptInput"), event = core::fnv1a64("SurfaceScriptEvent");
    const schema::Type* t = schema::find_type(input);
    check(t != nullptr && !t->trivial && !t->relocatable && t->copy != nullptr, "a script type with a buffer has a copy function and is not relocatable");
    const bool registered = register_input(input) && is_input(input);
    const Program* p = full_program(input);
    const Program* e = full_program(event);
    std::printf("  script input %s, input program %s, event program %s, %zu errors\n", registered ? "registered" : "refused", p != nullptr ? "built" : "refused",
                e != nullptr ? "built" : "refused", log.lines.size());
    check(registered && p != nullptr && e != nullptr && log.lines.empty(), "its input registers and both programs build without an error");
    if (t == nullptr || p == nullptr) return;
    const schema::Field& note = t->fields[1];
    alignas(8) std::uint8_t sent[sizeof defaults], got[sizeof defaults];
    std::memcpy(sent, t->defaults, t->size);
    std::memcpy(got, t->defaults, t->size);
    note.buffer_resize(sent + note.offset, 2);
    static_cast<SurfaceByte*>(note.buffer_data(sent + note.offset))[0].value = 7;
    static_cast<SurfaceByte*>(note.buffer_data(sent + note.offset))[1].value = 9;
    std::vector<std::uint8_t> image;
    capture(*p, sent, image);
    restore(*p, image.data(), got);
    float steer_got = 0;
    std::memcpy(&steer_got, got, sizeof steer_got);
    const auto* bytes = static_cast<const SurfaceByte*>(note.buffer_data(got + note.offset));
    check(steer_got == 0.25f && note.buffer_size(got + note.offset) == 2 && bytes != nullptr && bytes[0].value == 7 && bytes[1].value == 9,
          "the default's field and the buffer's elements arrive");
    t->destroy(sent);
    t->destroy(got);

    JageFieldDesc pf[2]{};
    pf[0].name = "scores";
    pf[0].kind = static_cast<std::uint32_t>(schema::Kind::Buffer);
    pf[0].offset = 0;
    pf[0].size = sizeof(JageBuffer);
    pf[0].count = 1;
    pf[0].element = static_cast<std::uint32_t>(schema::Kind::I32);
    pf[0].element_size = sizeof(std::int32_t);
    pf[1].name = "flags";
    pf[1].kind = static_cast<std::uint32_t>(schema::Kind::Buffer);
    pf[1].offset = sizeof(JageBuffer);
    pf[1].size = sizeof(JageBuffer);
    pf[1].count = 1;
    pf[1].element = static_cast<std::uint32_t>(schema::Kind::U32);
    pf[1].element_size = sizeof(std::uint32_t);
    alignas(8) std::uint8_t pdef[2 * sizeof(JageBuffer)]{};
    JageTypeDesc pd{};
    pd.name = "SurfaceScriptPrimitiveBufferEvent";
    pd.module = "";
    pd.version = 1;
    pd.size = sizeof pdef;
    pd.align = 8;
    pd.flags = JAGE_TYPE_EVENT;
    pd.fields = pf;
    pd.field_count = 2;
    pd.defaults = pdef;
    pd.route = static_cast<std::uint32_t>(schema::EventRoute::ServerToClients);
    check(scripting::register_types(std::span<const JageTypeDesc>(&pd, 1), error), "the primitive-buffer script event registers");
    const std::uint64_t pevent = core::fnv1a64("SurfaceScriptPrimitiveBufferEvent");
    const schema::Type* pt = schema::find_type(pevent);
    const Program* pp = full_program(pevent);
    check(pt != nullptr && pp != nullptr && pp->buffers == 2, "both primitive buffers enter the event program");
    if (pt == nullptr || pp == nullptr) return;
    alignas(8) std::uint8_t psent[sizeof pdef], pgot[sizeof pdef];
    std::memcpy(psent, pt->defaults, pt->size);
    std::memcpy(pgot, pt->defaults, pt->size);
    pt->fields[0].buffer_resize(psent + pt->fields[0].offset, 2);
    static_cast<std::int32_t*>(pt->fields[0].buffer_data(psent + pt->fields[0].offset))[0] = -17;
    static_cast<std::int32_t*>(pt->fields[0].buffer_data(psent + pt->fields[0].offset))[1] = 1024;
    pt->fields[1].buffer_resize(psent + pt->fields[1].offset, 2);
    static_cast<std::uint32_t*>(pt->fields[1].buffer_data(psent + pt->fields[1].offset))[0] = 7u;
    static_cast<std::uint32_t*>(pt->fields[1].buffer_data(psent + pt->fields[1].offset))[1] = 0xdeadbeefu;
    std::vector<std::uint8_t> pimg, pdec;
    capture(*pp, psent, pimg);
    BitWriter pw;
    encode(*pp, nullptr, pimg.data(), pw);
    std::vector<std::uint8_t> pbytes;
    pw.copy_to(pbytes);
    BitReader pr(pbytes);
    check(decode(*pp, nullptr, pr, pdec), "the primitive-buffer script event decodes");
    restore(*pp, pdec.data(), pgot);
    const auto* sc = static_cast<const std::int32_t*>(pt->fields[0].buffer_data(pgot + pt->fields[0].offset));
    const auto* fl = static_cast<const std::uint32_t*>(pt->fields[1].buffer_data(pgot + pt->fields[1].offset));
    check(pt->fields[0].buffer_size(pgot + pt->fields[0].offset) == 2 && sc != nullptr && sc[0] == -17 && sc[1] == 1024 &&
              pt->fields[1].buffer_size(pgot + pt->fields[1].offset) == 2 && fl != nullptr && fl[0] == 7u && fl[1] == 0xdeadbeefu,
          "script Buffer<int> and Buffer<uint> round-trip through the wire codec");
    pt->destroy(psent);
    pt->destroy(pgot);
}

// An input recorded before its type registers with a default that owns memory: the game's own stream of it sends no command group.
JAGE_TEST(wire_format, a_recorded_input_whose_type_is_refused_later_sends_no_command_group) {
    const std::uint64_t hash = core::fnv1a64("SurfaceLateNoteInput");
    check(register_input(hash) && is_input(hash), "an input recorded before its type is known is accepted");
    ErrorLog log;
    schema::register_declared<SurfaceLateNote>("SurfaceLateNoteInput", 1, true, [](schema::Builder<SurfaceLateNote>& b) {
        b.internal();
        JAGE_FIELD(steer);
        JAGE_FIELD(note);
    });
    const schema::Type* t = schema::find_type(hash);
    check(t != nullptr && command_program(hash) == nullptr && log.names("SurfaceLateNoteInput"), "its command program is refused by name");
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.clock = [&now] { return now; };
    o.setup = [](Session& session) {
        if (ClientReplication* r = session.client()) session.world().add(r->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    run(host, now, 2.0);
    ClientReplication* c = host.client(0).client();
    check(c != nullptr && t != nullptr, "the client runs");
    if (c == nullptr || t == nullptr) return;
    // the game's own stream, written in a step after the inputs were sampled and before the commands go out
    struct Writer {
        ClientReplication* client;
        std::uint64_t type;
        std::vector<std::uint8_t> value;
        std::uint32_t written = 0;
    } writer{c, hash, std::vector<std::uint8_t>(t->size, 0)};
    sim::System sys;
    sys.name = "test.late_input";
    sys.subsystem = "net";
    sys.group = sim::Group::Simulation;
    sys.order = 0;
    sys.main = [](ecs::World&, const sim::Tick&, void* user) {
        Writer& w = *static_cast<Writer*>(user);
        if (w.written != 0) return;
        if (InputHistory* h = w.client->input_history(w.client->connection(), w.type, true)) {
            h->add(NetTick{1}, w.value);
            ++w.written;
        }
    };
    sys.user = &writer;
    (void)host.client(0).simulation().add(std::move(sys));
    const std::uint64_t commands = c->stats().commands;
    run(host, now, 0.5);
    std::printf("  stream written %u times, %llu command packets after, the last with %u groups\n", writer.written,
                static_cast<unsigned long long>(c->stats().commands - commands), c->stats().command_groups);
    check(writer.written == 1, "the game wrote its stream");
    check(c->stats().commands > commands && c->stats().command_groups == 0, "commands go out without a group for it");
}
