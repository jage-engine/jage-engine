// CsgBody replication (manual 34, "Networked games"): the server's operation log reaches every client, late joiners too.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/net.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/components.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace c = jage::csg;
namespace r = jage::replication;
namespace e = jage::ecs;

namespace {

// Real UDP arrives in wall time, not in updates: a frame and a 1 ms pause until `done` holds or the hang deadline passes.
template <class Done, class Frame>
void wait_for(const Done& done, const Frame& frame) {
    for (const jage::test::HangDeadline wait; !done() && wait.open();) {
        frame();
        jage::platform::sleep_ns(1'000'000);
    }
}

}  // namespace

// Acceptance: the server's operations replicated to a client give the same result hash; a late-joining client converges.
JAGE_TEST(net, server_operations_reach_clients_and_late_joiners) {
    c::link_csg_components();
    std::int64_t now = 0;
    std::vector<std::shared_ptr<void>> installed;
    r::LocalHostOptions o;
    o.clients = 1;
    o.clock = [&] { return now; };
    r::GhostConfig wall;
    wall.name = "csg-wall";
    wall.always_relevant = true;
    o.setup = [&](r::Session& s) {
        e::World& w = s.world();
        const e::Entity prefab = w.create<jage::scene::Transform, c::CsgBody>();
        c::CsgBody& b = *w.get<c::CsgBody>(prefab);
        b.source.kind = c::CsgShapeKind::Box;
        b.source.size = {4, 2, 1};
        b.interior_material.id = 2;
        if (s.server() != nullptr) b.uv_layout = c::CsgUvLayout::Legacy;  // the maker's side decides how pictures lie, a client's prefab does not
        if (r::ServerReplication* sv = s.server()) (void)sv->register_prefab(prefab, wall);
        else if (r::ClientReplication* cl = s.client()) {
            (void)cl->register_prefab(prefab, wall);
            if (const e::Entity conn = cl->connection(); w.alive(conn)) w.add(conn, e::type_id<r::NetInGame>());
        }
        installed.push_back(c::install_net(s));
    };
    r::LocalHost host(o);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) { now += 1'000'000'000 / 60; host.update(now); }
    };
    run(1);
    r::Session& server = host.server();
    const e::Entity body = server.server()->spawn(jage::core::fnv1a64("csg-wall"));
    JAGE_CHECK(server.world().alive(body));
    run(1);
    for (int i = 0; i < 6; ++i) {
        c::CsgShape tool;
        tool.kind = i % 2 == 0 ? c::CsgShapeKind::Sphere : c::CsgShapeKind::Box;
        tool.size = {0.5f, 0.5f, 0.5f};
        JAGE_CHECK(c::carve(server.world(), body, c::CsgOp::Subtract, tool, c::Mat4d::translation({-1.5 + 0.6 * i, 0.2, 0.5})) == static_cast<std::uint32_t>(i + 1));
        run(0.1);
    }
    run(1);
    const std::int32_t ghost = server.world().get_read<r::NetGhost>(body)->id;
    auto converged = [&](r::Session& client) {
        const e::Entity mine = client.client()->ghost_entity(ghost);
        if (!client.world().alive(mine)) return false;
        c::update(client.world(), true);
        c::update(server.world(), true);
        return client.world().get_read<c::CsgBody>(mine)->sequence == 6 && client.world().get_read<c::CsgBody>(mine)->uv_layout == c::CsgUvLayout::Legacy && c::result_hash(client.world(), mine) == c::result_hash(server.world(), body) && c::result_hash(server.world(), body) != 0;
    };
    JAGE_CHECK(converged(host.client(0)));
    r::Session& late = host.add_client();
    if (late.client() != nullptr) if (const e::Entity conn = late.client()->connection(); late.world().alive(conn)) late.world().add(conn, e::type_id<r::NetInGame>());
    run(2);
    JAGE_CHECK(converged(late));
    for (std::size_t i = 0; i < host.client_count(); ++i) c::release(host.client(i).world());
    c::release(server.world());
}

// Bug: a session was named by its world's address and the name outlived the world, so a world built there found a dangling session.
JAGE_TEST(net, a_destroyed_sessions_world_leaves_no_session_named) {
    r::SessionOptions so;
    so.role = r::NetRole::Server;
    so.name = "net-address";
    auto session = std::make_unique<r::Session>(so);
    const e::World* address = &session->world();
    JAGE_CHECK(!c::net_installed(address));
    std::shared_ptr<void> handle = c::install_net(*session);
    JAGE_CHECK(c::net_installed(address));
    session.reset();
    JAGE_CHECK(!c::net_installed(address));
    handle.reset();
}

// Bug: the end of an older handle unnamed the session a later install_net named for the same world.
JAGE_TEST(net, an_older_handles_end_keeps_the_later_install) {
    r::SessionOptions so;
    so.role = r::NetRole::Server;
    so.name = "net-handles";
    r::Session session(so);
    std::shared_ptr<void> older = c::install_net(session);
    std::shared_ptr<void> newer = c::install_net(session);
    older.reset();
    JAGE_CHECK(c::net_installed(&session.world()));
    newer.reset();
    JAGE_CHECK(!c::net_installed(&session.world()));
}

// A rejoin after a close no update read: the earlier server's operation reaches the next step marked, and the new server's body never gets it.
JAGE_TEST(net, an_earlier_servers_operation_after_a_rejoin_leaves_the_new_body_unchanged) {
    c::link_csg_components();
    std::int64_t now = 0;
    r::GhostConfig wall;
    wall.name = "csg-wall";
    wall.always_relevant = true;
    auto prefab = [&](r::Session& s) {
        e::World& w = s.world();
        const e::Entity p = w.create<jage::scene::Transform, c::CsgBody>();
        c::CsgBody& b = *w.get<c::CsgBody>(p);
        b.source.kind = c::CsgShapeKind::Box;
        b.source.size = {4, 2, 1};
        if (r::ServerReplication* sv = s.server()) (void)sv->register_prefab(p, wall);
        else if (r::ClientReplication* cl = s.client()) (void)cl->register_prefab(p, wall);
    };
    r::SessionOptions so;
    so.role = r::NetRole::Server;
    so.name = "csg-rejoin";
    so.clock = [&] { return now; };
    r::Session server(so);
    std::string error;
    JAGE_CHECK(server.listen_udp(jage::net::Address::ipv4(127, 0, 0, 1, 0), error));
    r::SessionOptions co;
    co.role = r::NetRole::Client;
    co.clock = [&] { return now; };
    r::Session client(co);
    prefab(server);
    prefab(client);
    const std::shared_ptr<void> on_server = c::install_net(server), on_client = c::install_net(client);
    const e::Entity body = server.server()->spawn(jage::core::fnv1a64("csg-wall"));
    auto token = [&](std::uint64_t account) {
        std::uint8_t t[jage::net::kConnectTokenBytes] = {};
        std::string err;
        JAGE_CHECK(r::issue_ticket(jage::net::TokenKey{r::kLocalKeyId, r::local_token_key()}, server.listen_address(), r::NetTicket{account, 1, 0}, 60, t, err));
        return std::vector<std::uint8_t>(t, t + sizeof t);
    };
    auto tick = [&] {
        server.update(now += 1'000'000'000 / 60);
        client.update(now);
        if (const e::Entity conn = client.client()->connection(); client.world().alive(conn) && !client.world().has<r::NetInGame>(conn)) client.world().add(conn, e::type_id<r::NetInGame>());
    };
    auto ghost_body = [&] { return client.client()->ghost_entity(server.world().get_read<r::NetGhost>(body)->id); };
    JAGE_CHECK(client.connect_udp(token(51), error));
    wait_for([&] { return client.world().alive(ghost_body()); }, tick);
    JAGE_CHECK(client.world().alive(ghost_body()));
    e::Entity peer{};
    e::Query connections(server.world(), e::QueryDesc{{e::type_id<r::NetConnection>()}, {}, {}, {}, false});
    connections.each_chunk([&](e::ChunkView& v) { if (v.count != 0) peer = v.entities()[0]; });
    c::CsgNetOperation op{};
    op.ghost = server.world().get_read<r::NetGhost>(body)->id;
    op.sequence = 1;
    op.shape.kind = c::CsgShapeKind::Sphere;
    op.shape.size = {0.5f, 0.5f, 0.5f};
    JAGE_CHECK(server.server()->send(op, peer, true));
    server.world().add(peer, e::type_id<r::NetDisconnectRequest>());
    wait_for([&] { return client.transport_client()->state() == jage::net::ClientState::Disconnected; }, [&] {
        server.update(now += 1'000'000'000 / 60);
        client.update_transport(now);
    });
    JAGE_CHECK(client.transport_client()->state() == jage::net::ClientState::Disconnected);
    JAGE_CHECK(client.connect_udp(token(52), error));
    bool carried = false;
    wait_for([&] { return client.world().alive(ghost_body()); }, [&] {
        tick();
        for (const r::ReceivedEvent& ev : client.received_this_update()) carried = carried || (ev.type == jage::schema::type_hash_of<c::CsgNetOperation>() && ev.earlier_connection);
    });
    for (int f = 0; f < 10; ++f) {
        tick();
        jage::platform::sleep_ns(1'000'000);
    }
    const e::Entity mine = ghost_body();
    JAGE_CHECK(carried);
    JAGE_CHECK(client.world().alive(mine));
    c::update(client.world(), true);
    c::update(server.world(), true);
    JAGE_CHECK(c::result_hash(server.world(), body) != 0 && c::result_hash(client.world(), mine) == c::result_hash(server.world(), body));
    c::release(client.world());
    c::release(server.world());
}

// Bug: held client operations outlived a connection loss or server handover and reached the next server's ghost with the same id.
JAGE_TEST(net, held_operations_do_not_cross_disconnect_or_server_handover) {
    c::link_csg_components();
    std::int64_t now = 0;
    std::vector<std::shared_ptr<void>> installed;

    auto register_wall = [](r::Session& s, bool always_relevant) {
        e::World& w = s.world();
        const e::Entity prefab = w.create<jage::scene::Transform, c::CsgBody>();
        c::CsgBody& b = *w.get<c::CsgBody>(prefab);
        b.source.kind = c::CsgShapeKind::Box;
        b.source.size = {4, 2, 1};
        b.interior_material.id = 2;
        r::GhostConfig wall;
        wall.name = "csg-wall";
        wall.always_relevant = always_relevant;
        if (r::ServerReplication* sv = s.server()) (void)sv->register_prefab(prefab, wall);
        else if (r::ClientReplication* cl = s.client()) (void)cl->register_prefab(prefab, wall);
    };

    auto make_server = [&](const char* name, bool always_relevant, bool hide_ghosts) {
        r::SessionOptions so;
        so.role = r::NetRole::Server;
        so.name = name;
        so.clock = [&] { return now; };
        auto s = std::make_unique<r::Session>(so);
        std::string err;
        JAGE_CHECK(s->listen_udp(jage::net::Address::ipv4(127, 0, 0, 1, 0), err));
        register_wall(*s, always_relevant);
        if (hide_ghosts) s->server()->set_relevancy_mode(r::NetRelevancyMode::SetIsRelevant);
        installed.push_back(c::install_net(*s));
        return s;
    };

    auto server_a = make_server("csg-a", false, true);
    auto server_b = make_server("csg-b", true, false);
    auto server_c = make_server("csg-c", true, false);

    r::SessionOptions co;
    co.role = r::NetRole::Client;
    co.name = "csg-client";
    co.clock = [&] { return now; };
    r::Session client(co);
    register_wall(client, true);
    installed.push_back(c::install_net(client));

    auto token_for = [](const r::Session& s, std::uint64_t client_id) {
        const jage::net::Address addr = s.listen_address();
        return r::local_token(client_id, std::span<const jage::net::Address>(&addr, 1));
    };

    // at least `seconds` of updates, then on until `done` holds
    auto step = [&](double seconds, std::initializer_list<r::Session*> sessions, const std::function<bool()>& done = [] { return true; }) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        wait_for([&] { return now >= end && done(); }, [&] {
            now += 1'000'000'000 / 60;
            for (r::Session* s : sessions) s->update(now);
        });
    };
    auto connected = [&] { return client.client()->connection_id() != 0; };
    auto disconnected = [&] {
        const e::Entity cn = client.client()->connection();
        return client.world().alive(cn) && client.world().get_read<r::NetConnection>(cn)->state == r::NetLinkState::Disconnected;
    };
    auto ghost_arrived = [&](r::Session& server, e::Entity body) {
        return [&client, &server, body] {
            const r::NetGhost* g = server.world().get_read<r::NetGhost>(body);
            return g != nullptr && client.world().alive(client.client()->ghost_entity(g->id));
        };
    };

    auto ensure_in_game = [&] {
        const e::Entity conn = client.client()->connection();
        if (client.world().alive(conn) && !client.world().has<r::NetInGame>(conn))
            (void)client.world().add(conn, e::type_id<r::NetInGame>());
    };

    // Server A: spawn a body kept out of the client's relevancy set, carve it, and let the operation arrive and sit held.
    std::string err;
    const auto tok_a1 = token_for(*server_a, 1);
    JAGE_CHECK(client.connect_udp(tok_a1, err));
    ensure_in_game();
    step(0.6, {server_a.get(), &client}, connected);
    JAGE_CHECK(client.client()->connection_id() != 0);

    const e::Entity body_a = server_a->server()->spawn(jage::core::fnv1a64("csg-wall"));
    JAGE_CHECK(server_a->world().alive(body_a));
    c::CsgShape tool;
    tool.kind = c::CsgShapeKind::Sphere;
    tool.size = {0.8f, 0.8f, 0.8f};
    JAGE_CHECK(c::carve(server_a->world(), body_a, c::CsgOp::Subtract, tool, c::Mat4d::translation({0.0, 0.0, 0.4})) == 1u);
    step(0.6, {server_a.get(), &client}, [&] { return client.client()->stats().events_received >= 1u; });
    const std::int32_t ghost_a = server_a->world().get_read<r::NetGhost>(body_a)->id;
    JAGE_CHECK(ghost_a != 0);
    JAGE_CHECK(client.client()->stats().events_received >= 1u);
    JAGE_CHECK(!client.world().alive(client.client()->ghost_entity(ghost_a)));

    // 1. Connection loss: disconnect and join Server B, whose uncarved ghost reuses the same id.
    client.disconnect();
    step(0.4, {server_a.get(), &client}, disconnected);
    const e::Entity conn = client.client()->connection();
    JAGE_CHECK(client.world().alive(conn) && client.world().get_read<r::NetConnection>(conn)->state == r::NetLinkState::Disconnected);

    const auto tok_b = token_for(*server_b, 2);
    JAGE_CHECK(client.connect_udp(tok_b, err));
    ensure_in_game();
    step(0.6, {server_b.get(), &client}, connected);
    JAGE_CHECK(client.client()->connection_id() != 0);
    const e::Entity body_b = server_b->server()->spawn(jage::core::fnv1a64("csg-wall"));
    JAGE_CHECK(server_b->world().alive(body_b));
    step(0.8, {server_b.get(), &client}, ghost_arrived(*server_b, body_b));
    const std::int32_t ghost_b = server_b->world().get_read<r::NetGhost>(body_b)->id;
    JAGE_CHECK(ghost_b == ghost_a);

    const e::Entity mine_b = client.client()->ghost_entity(ghost_b);
    JAGE_CHECK(client.world().alive(mine_b));
    if (client.world().alive(mine_b)) {
        c::update(client.world(), true);
        c::update(server_b->world(), true);
        JAGE_CHECK(c::operations(client.world(), mine_b).empty());
        JAGE_CHECK(client.world().get_read<c::CsgBody>(mine_b)->sequence == 0u);
        JAGE_CHECK(c::result_hash(client.world(), mine_b) == c::result_hash(server_b->world(), body_b));
        // the new server's own operation still reaches its ghost
        const std::uint64_t before_b = client.client()->stats().events_received;
        JAGE_CHECK(c::carve(server_b->world(), body_b, c::CsgOp::Subtract, tool, c::Mat4d::translation({1.0, 0.0, 0.4})) == 1u);
        step(0.6, {server_b.get(), &client}, [&] { return client.client()->stats().events_received > before_b; });
        c::update(client.world(), true);
        c::update(server_b->world(), true);
        JAGE_CHECK(client.world().get_read<c::CsgBody>(mine_b)->sequence == 1u);
        JAGE_CHECK(c::result_hash(client.world(), mine_b) == c::result_hash(server_b->world(), body_b));
    }

    // 2. Server handover (switch_server without disconnect): hold an op from Server A again, then hand over to Server C.
    client.disconnect();
    step(0.4, {server_b.get(), &client}, disconnected);
    const std::uint64_t before_a2 = client.client()->stats().events_received;
    const auto tok_a2 = token_for(*server_a, 3);
    JAGE_CHECK(client.connect_udp(tok_a2, err));
    ensure_in_game();
    step(0.8, {server_a.get(), &client}, [&] { return connected() && client.client()->stats().events_received > before_a2; });
    JAGE_CHECK(client.client()->connection_id() != 0);
    JAGE_CHECK(client.client()->stats().events_received > before_a2);
    JAGE_CHECK(!client.world().alive(client.client()->ghost_entity(ghost_a)));

    const auto tok_c = token_for(*server_c, 4);
    JAGE_CHECK(client.switch_server(tok_c, err));
    ensure_in_game();
    step(0.6, {server_a.get(), server_c.get(), &client}, connected);
    JAGE_CHECK(client.client()->connection_id() != 0);
    const e::Entity body_c = server_c->server()->spawn(jage::core::fnv1a64("csg-wall"));
    JAGE_CHECK(server_c->world().alive(body_c));
    step(0.8, {server_c.get(), &client}, ghost_arrived(*server_c, body_c));
    const std::int32_t ghost_c = server_c->world().get_read<r::NetGhost>(body_c)->id;
    JAGE_CHECK(ghost_c == ghost_a);

    const e::Entity mine_c = client.client()->ghost_entity(ghost_c);
    JAGE_CHECK(client.world().alive(mine_c));
    if (client.world().alive(mine_c)) {
        c::update(client.world(), true);
        c::update(server_c->world(), true);
        JAGE_CHECK(c::operations(client.world(), mine_c).empty());
        JAGE_CHECK(client.world().get_read<c::CsgBody>(mine_c)->sequence == 0u);
        JAGE_CHECK(c::result_hash(client.world(), mine_c) == c::result_hash(server_c->world(), body_c));
    }

    c::release(client.world());
    c::release(server_a->world());
    c::release(server_b->world());
    c::release(server_c->world());
}

// Bug: a step that read the old close and the new server's welcome together skipped the new server's operations.
JAGE_TEST(net, disconnect_and_reconnect_within_one_step_keeps_the_new_servers_operations) {
    c::link_csg_components();
    std::int64_t now = 0;
    r::GhostConfig wall;
    wall.name = "csg-wall";
    wall.always_relevant = true;
    auto prefab = [&](r::Session& s) {
        e::World& w = s.world();
        const e::Entity p = w.create<jage::scene::Transform, c::CsgBody>();
        c::CsgBody& b = *w.get<c::CsgBody>(p);
        b.source.kind = c::CsgShapeKind::Box;
        b.source.size = {4, 2, 1};
        if (r::ServerReplication* sv = s.server()) (void)sv->register_prefab(p, wall);
        else if (r::ClientReplication* cl = s.client()) (void)cl->register_prefab(p, wall);
    };
    r::SessionOptions so;
    so.role = r::NetRole::Server;
    so.name = "csg-one-step";
    so.clock = [&] { return now; };
    r::Session server(so);
    std::string error;
    JAGE_CHECK(server.listen_udp(jage::net::Address::ipv4(127, 0, 0, 1, 0), error));
    r::SessionOptions co;
    co.role = r::NetRole::Client;
    co.clock = [&] { return now; };
    r::Session client(co);
    prefab(server);
    prefab(client);
    const std::shared_ptr<void> on_server = c::install_net(server), on_client = c::install_net(client);
    const e::Entity body = server.server()->spawn(jage::core::fnv1a64("csg-wall"));
    auto token = [&](std::uint64_t account) {
        std::uint8_t t[jage::net::kConnectTokenBytes] = {};
        std::string err;
        JAGE_CHECK(r::issue_ticket(jage::net::TokenKey{r::kLocalKeyId, r::local_token_key()}, server.listen_address(), r::NetTicket{account, 1, 0}, 60, t, err));
        return std::vector<std::uint8_t>(t, t + sizeof t);
    };
    auto server_frame = [&] {
        server.update(now += 1'000'000'000 / 60);
        for (const e::Entity conn : server.server()->connections())
            if (!server.world().has<r::NetInGame>(conn)) server.world().add(conn, e::type_id<r::NetInGame>());
    };
    auto ghost_body = [&] { return client.client()->ghost_entity(server.world().get_read<r::NetGhost>(body)->id); };
    JAGE_CHECK(client.connect_udp(token(61), error));
    wait_for([&] { return client.world().alive(ghost_body()); }, [&] {
        server_frame();
        client.update(now);
    });
    JAGE_CHECK(client.world().alive(ghost_body()));
    e::Entity peer{};
    for (const e::Entity conn : server.server()->connections()) peer = conn;
    server.world().add(peer, e::type_id<r::NetDisconnectRequest>());
    wait_for([&] { return client.transport_client()->state() == jage::net::ClientState::Disconnected; }, [&] {
        server_frame();
        client.update_transport(now);
    });
    JAGE_CHECK(client.transport_client()->state() == jage::net::ClientState::Disconnected);
    c::CsgShape tool;
    tool.kind = c::CsgShapeKind::Sphere;
    tool.size = {0.5f, 0.5f, 0.5f};
    JAGE_CHECK(c::carve(server.world(), body, c::CsgOp::Subtract, tool, c::Mat4d::translation({0.0, 0.0, 0.4})) == 1u);
    // the close stays unread: the client's transport alone runs until the welcome and the carve are in, no step reads them
    const std::uint64_t steps_before = client.steps();
    JAGE_CHECK(client.connect_udp(token(62), error));
    wait_for([&] { return client.transport_client()->state() == jage::net::ClientState::Connected; }, [&] {
        server_frame();
        client.update_transport(now);
    });
    for (int f = 0; f < 10; ++f) {
        server_frame();
        client.update_transport(now);
        jage::platform::sleep_ns(1'000'000);
    }
    JAGE_CHECK(client.transport_client()->state() == jage::net::ClientState::Connected);
    JAGE_CHECK(client.steps() == steps_before);
    int frames = 0;
    wait_for([&] { return frames >= 10 && client.world().alive(ghost_body()); }, [&] {
        server_frame();
        client.update(now);
        ++frames;
    });
    const e::Entity mine = ghost_body();
    JAGE_CHECK(client.world().alive(mine));
    if (client.world().alive(mine)) {
        c::update(client.world(), true);
        c::update(server.world(), true);
        JAGE_CHECK(client.world().get_read<c::CsgBody>(mine)->sequence == 1u);
        JAGE_CHECK(c::result_hash(client.world(), mine) == c::result_hash(server.world(), body));
    }
    c::release(client.world());
    c::release(server.world());
}
