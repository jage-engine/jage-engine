#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "../src/internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/bench.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/replication/view.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct ReplPing {
    schema::EntityRef ship{};
    std::uint32_t n = 0;
};
struct ReplNews {
    std::uint32_t n = 0;
};
struct ReplHail {
    std::uint32_t code = 0;
};
struct ReplPrimitiveBuffers {
    std::int32_t tag = 0;
    schema::Buffer<std::int32_t> scores;
    schema::Buffer<std::uint32_t> flags;
};
struct ReplBufEntry {
    std::uint32_t value = 0;
};
struct ReplLargeClientEvent {
    schema::Buffer<ReplBufEntry, 2> items;
};
struct ReplLargeServerEvent {
    schema::Buffer<ReplBufEntry, 2> items;
};
JAGE_SCHEMA_TRAITS(ReplPing);
JAGE_SCHEMA_TRAITS(ReplNews);
JAGE_SCHEMA_TRAITS(ReplHail);
JAGE_SCHEMA_TRAITS(ReplPrimitiveBuffers);
JAGE_SCHEMA_TRAITS(ReplBufEntry);
JAGE_SCHEMA_TRAITS(ReplLargeClientEvent);
JAGE_SCHEMA_TRAITS(ReplLargeServerEvent);

namespace {

// What a server or a client received in each of its steps, kept by a system of the test.
struct Inbox {
    std::vector<ReceivedEvent> typed;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> hails;  // code and the source connection entity
    std::unique_ptr<ecs::Query> query;
    Session* session = nullptr;
};

void collect(ecs::World& w, const sim::Tick&, void* user) {
    auto& in = *static_cast<Inbox*>(user);
    const std::span<const ReceivedEvent> got = in.session->server() != nullptr ? in.session->server()->received() : in.session->client()->received();
    in.typed.insert(in.typed.end(), got.begin(), got.end());
    std::vector<ecs::Entity> done;
    in.query->each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            in.hails.emplace_back(v.get_read<ReplHail>()[i].code, v.get_read<NetEventSource>()[i].connection.id);
            done.push_back(v.entities()[i]);
        }
    });
    for (const ecs::Entity e : done) w.destroy(e);
}

std::shared_ptr<Inbox> inbox(Session& s, sim::Group group = sim::Group::Simulation) {
    auto in = std::make_shared<Inbox>();
    in->session = &s;
    in->query = std::make_unique<ecs::Query>(s.world(), ecs::QueryDesc{{ecs::type_id<ReplHail>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    sim::System sys;
    sys.name = "repl-test.inbox";
    sys.subsystem = "net";
    sys.group = group;
    sys.main = &collect;
    sys.user = in.get();
    (void)s.simulation().add(std::move(sys));
    s.attach(in);
    return in;
}

ecs::Entity own_ship(Session& client) {
    ecs::Entity found{};
    ecs::Query q(client.world(), ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) found = v.entities()[0]; });
    return found;
}

std::string hex(const net::Key& k) {
    std::string s;
    char b[3];
    for (const std::uint8_t v : k) {
        std::snprintf(b, sizeof b, "%02x", v);
        s += b;
    }
    return s;
}

}  // namespace

JAGE_EVENT_IMPL(ReplPing, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(ship);
    JAGE_FIELD(n);
}
JAGE_EVENT_IMPL(ReplNews, 1) {
    b.internal();
    b.route(schema::EventRoute::ServerToClients);
    JAGE_FIELD(n);
}
JAGE_COMPONENT_IMPL(ReplHail, 1) {
    b.internal();
    JAGE_FIELD(code);
}
JAGE_EVENT_IMPL(ReplPrimitiveBuffers, 1) {
    b.internal();
    b.route(schema::EventRoute::ServerToClients);
    JAGE_FIELD(tag);
    JAGE_FIELD(scores);
    JAGE_FIELD(flags);
}

JAGE_TEST(events, an_empty_event_copies_its_type_and_connection_only) {
    ReceivedEvent event;
    event.type = 42;
    event.connection = ecs::Entity::from_id(17);
    std::uint64_t connection = 0;
    std::uint8_t byte = 73;
    JAGE_CHECK(replication::detail::copy_received(event, &byte, 1, &connection) == event.type);
    JAGE_CHECK(connection == event.connection.id() && byte == 73);
}

JAGE_STRUCT_IMPL(ReplBufEntry, 1) {
    b.internal();
    JAGE_FIELD(value);
}
JAGE_EVENT_IMPL(ReplLargeClientEvent, 1) {
    b.internal();
    b.route(schema::EventRoute::ClientToServer);
    JAGE_FIELD(items);
}
JAGE_EVENT_IMPL(ReplLargeServerEvent, 1) {
    b.internal();
    b.route(schema::EventRoute::ServerToClients);
    JAGE_FIELD(items);
}

// Typed events travel their routes reliably and unreliably, an RPC about another client's ghost is refused, event components arrive as
// entities naming their connection, and a server's event component reaches only the connection it names.
JAGE_TEST(events, routes_ownership_and_event_entities) {
    register_event_component(ecs::type_id<ReplHail>(), kRouteToServer | kRouteToClients);
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 2;
    o.profile = "wifi";
    o.clock = [&] { return now; };
    std::vector<std::shared_ptr<Inbox>> boxes;
    o.setup = [&](Session& s) {
        install_sea(s, SeaRules{});
        boxes.push_back(inbox(s));
    };
    LocalHost host(o);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            now += 1'000'000'000 / 60;
            host.update(now);
        }
    };
    run(3);
    Session& a = host.client(0);
    Session& b = host.client(1);
    const ecs::Entity mine = own_ship(a);
    const NetGhost* their_ghost = b.world().get_read<NetGhost>(own_ship(b));
    const ecs::Entity theirs = their_ghost != nullptr ? a.client()->ghost_entity(their_ghost->id) : ecs::Entity{};
    check(a.world().alive(mine) && a.world().alive(theirs), "each client sees its own ship and the other's");
    check(a.client()->send(ReplPing{schema::EntityRef{mine.id()}, 7}), "a client sends an RPC about its own ship");
    check(a.client()->send(ReplPing{schema::EntityRef{theirs.id()}, 8}), "and one about the other client's ship");
    check(!a.client()->send(ReplNews{1}), "a server-to-clients event is not the client's to send");
    const ecs::Entity hail = a.world().create<ReplHail, NetEventTarget>();
    a.world().get<ReplHail>(hail)->code = 5;
    run(1);
    const Inbox& server_box = *boxes[0];
    check(server_box.typed.size() == 1, "the server takes the RPC about the sender's ship and refuses the other");
    if (server_box.typed.size() == 1) {
        ReplPing got{};
        std::memcpy(&got, server_box.typed[0].value.data(), sizeof got);
        const ecs::Entity server_ship = ecs::Entity::from_id(got.ship.id);
        const NetOwner* owner = host.server().world().get_read<NetOwner>(server_ship);
        check(got.n == 7 && owner != nullptr && owner->connection == a.client()->connection_id(), "the RPC's entity is the sender's ship in the server's world");
        check(server_box.typed[0].connection == host.server().server()->connection(a.client()->connection_id()), "it names the sender's connection");
    }
    check(server_box.hails.size() == 1 && server_box.hails[0].first == 5, "an event component arrives as an entity");
    check(host.server().server()->stats().events_refused == 1, "the refusal is counted");
    check(host.server().server()->send(ReplNews{42}) && host.server().server()->send(ReplNews{43}, {}, false), "the server broadcasts reliably and unreliably");
    const ecs::Entity to_b = host.server().world().create<ReplHail, NetEventTarget>();
    host.server().world().get<ReplHail>(to_b)->code = 9;
    host.server().world().get<NetEventTarget>(to_b)->connection.id = host.server().server()->connection(b.client()->connection_id()).id();
    run(1);
    for (std::size_t i = 1; i < 3; ++i) {
        bool reliable = false;
        for (const ReceivedEvent& e : boxes[i]->typed) {
            ReplNews n{};
            std::memcpy(&n, e.value.data(), sizeof n);
            reliable = reliable || n.n == 42;
        }
        check(reliable, "every client gets the reliable broadcast");
    }
    check(boxes[1]->hails.empty() && boxes[2]->hails.size() == 1 && boxes[2]->hails[0].first == 9, "a targeted event component reaches only its connection");
}

// Typed events carrying primitive Buffer<int> and Buffer<uint> fields arrive with all elements intact on both clients.
JAGE_TEST(events, typed_event_with_primitive_int_and_uint_buffers_reaches_both_clients) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 2;
    o.profile = "lan";
    o.clock = [&] { return now; };
    std::vector<std::shared_ptr<Inbox>> boxes;
    o.setup = [&](Session& s) {
        install_sea(s, SeaRules{});
        boxes.push_back(inbox(s));
    };
    LocalHost host(o);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            now += 1'000'000'000 / 60;
            host.update(now);
        }
    };
    run(2);
    ReplPrimitiveBuffers ev;
    ev.tag = -42;
    ev.scores.push_back(-7);
    ev.scores.push_back(0);
    ev.scores.push_back(123456);
    ev.flags.push_back(1u);
    ev.flags.push_back(0xDEADBEEFu);
    check(host.server().server()->send(ev), "server sends typed event with Buffer<int> and Buffer<uint>");
    run(1);
    for (std::size_t ci = 1; ci < 3; ++ci) {
        bool matched = false;
        std::size_t got_scores = 0, got_flags = 0;
        std::int32_t got_tag = 0;
        for (const ReceivedEvent& re : boxes[ci]->typed) {
            if (re.type != ecs::type_id<ReplPrimitiveBuffers>()) continue;
            const auto* got = reinterpret_cast<const ReplPrimitiveBuffers*>(re.value.data());
            got_tag = got->tag;
            got_scores = got->scores.size();
            got_flags = got->flags.size();
            matched = got->tag == -42 && got->scores.size() == 3 && got->scores[0] == -7 && got->scores[1] == 0 && got->scores[2] == 123456 &&
                      got->flags.size() == 2 && got->flags[0] == 1u && got->flags[1] == 0xDEADBEEFu;
        }
        std::printf("  client %zu: tag=%d scores=%zu flags=%zu\n", ci - 1, got_tag, got_scores, got_flags);
        check(matched, "client received scalar tag and all Buffer<int> and Buffer<uint> elements");
    }
}

JAGE_TEST(events, presentation_receives_each_targeted_component_across_multiple_steps) {
    register_event_component(ecs::type_id<ReplHail>(), kRouteToServer | kRouteToClients);
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    std::shared_ptr<Inbox> box;
    o.setup = [&](Session& s) {
        install_sea(s, SeaRules{});
        if (s.client()) box = inbox(s, sim::Group::Presentation);
    };
    LocalHost host(o);
    for (int i = 0; i < 180; ++i) host.update(now += 1'000'000'000 / 60);
    Session& server = host.server();
    Session& client = host.client(0);
    const auto connection = server.server()->connection(client.client()->connection_id());
    JAGE_CHECK(box && server.world().alive(connection));
    if (!box || !server.world().alive(connection)) return;
    bool several = false;
    for (std::uint32_t n = 1; n <= 12; ++n) {
        if (n <= 8) {
            auto& w = server.world();
            const auto e = w.create<ReplHail, NetEventTarget>();
            w.get<ReplHail>(e)->code = n;
            w.get<NetEventTarget>(e)->connection.id = connection.id();
        }
        const auto started = client.simulation().stats().steps;
        host.update(now += 200'000'000);
        several = several || client.simulation().stats().steps > started + 1;
    }
    std::printf("    8 targeted components, %zu consumed by Presentation\n", box->hails.size());
    JAGE_CHECK(several && box->hails.size() == 8);
    for (std::size_t i = 0; i < box->hails.size(); ++i) JAGE_CHECK(box->hails[i].first == i + 1);
}

// Frames shorter and longer than a step: a session's events of one update list every step's event once, on the server and the client.
JAGE_TEST(events, an_update_lists_every_steps_events_once) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, SeaRules{}); };
    LocalHost host(o);
    for (int f = 0; f < 180; ++f) host.update(now += 1'000'000'000 / 60);
    Session& server = host.server();
    Session& client = host.client(0);
    const ecs::Entity mine = own_ship(client);
    check(client.world().alive(mine), "the client owns its ship");
    std::vector<int> pings(121, 0), news(121, 0);
    std::uint64_t steps = 0;
    int refused = 0;
    for (int f = 0; f < 360; ++f) {
        if (f < 120) {
            refused += client.client()->send(ReplPing{schema::EntityRef{mine.id()}, static_cast<std::uint32_t>(f + 1)}) ? 0 : 1;
            (void)server.server()->send(ReplNews{static_cast<std::uint32_t>(f + 1)});
        }
        const std::uint64_t before = server.steps();
        host.update(now += (f / 20) % 2 == 0 ? 1'000'000'000 / 90 : 1'000'000'000 / 10);
        steps = std::max(steps, server.steps() - before);
        for (const ReceivedEvent& e : server.received_this_update()) {
            ReplPing p{};
            std::memcpy(&p, e.value.data(), sizeof p);
            if (p.n >= 1 && p.n <= 120) ++pings[p.n];
        }
        for (const ReceivedEvent& e : client.received_this_update()) {
            ReplNews n{};
            std::memcpy(&n, e.value.data(), sizeof n);
            if (n.n >= 1 && n.n <= 120) ++news[n.n];
        }
    }
    int pings_once = 0, news_once = 0;
    for (std::size_t i = 1; i <= 120; ++i) {
        pings_once += pings[i] == 1 ? 1 : 0;
        news_once += news[i] == 1 ? 1 : 0;
    }
    std::printf("  of 120 each: %d pings once on the server, %d news once on the client, up to %llu steps an update\n", pings_once, news_once,
                static_cast<unsigned long long>(steps));
    check(steps >= 3, "some updates run several steps");
    check(refused == 0, "the client sent all 120 pings: " + std::to_string(refused) + " refused");
    check(pings_once == 120 && news_once == 120, "every event once, in either direction");
}

JAGE_TEST(events, a_received_event_with_a_heap_buffer_is_deep_copied_and_destroyed) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, SeaRules{}); };
    LocalHost host(o);
    for (int f = 0; f < 120; ++f) host.update(now += 1'000'000'000 / 60);

    ReplLargeClientEvent c_ev{};
    ReplLargeServerEvent s_ev{};
    for (std::uint32_t i = 0; i < 32; ++i) {
        c_ev.items.push_back(ReplBufEntry{100u + i});
        s_ev.items.push_back(ReplBufEntry{500u + i});
    }
    check(c_ev.items.on_heap() && s_ev.items.on_heap(), "test events exceed inline buffer capacity");
    check(host.client(0).client()->send(c_ev), "client sends heap-buffer event");
    check(host.server().server()->send(s_ev), "server sends heap-buffer event");

    int server_got = 0;
    int client_got = 0;
    for (int f = 0; f < 60; ++f) {
        host.update(now += 1'000'000'000 / 60);
        for (const ReceivedEvent& e : host.server().received_this_update()) {
            if (e.type != schema::type_hash_of<ReplLargeClientEvent>()) continue;
            check(e.value.size() == sizeof(ReplLargeClientEvent), "server event byte size matches");
            const auto* v = reinterpret_cast<const ReplLargeClientEvent*>(e.value.data());
            check(v->items.on_heap() && v->items.size() == 32 && v->items[0].value == 100 && v->items[31].value == 131, "server received heap buffer intact");
            ReceivedEvent dup = e;
            const auto* dv = reinterpret_cast<const ReplLargeClientEvent*>(dup.value.data());
            check(dv->items.data() != v->items.data() && dv->items.size() == 32 && dv->items[31].value == 131, "copying ReceivedEvent deep-copies its buffer");
            ++server_got;
        }
        for (const ReceivedEvent& e : host.client(0).received_this_update()) {
            if (e.type != schema::type_hash_of<ReplLargeServerEvent>()) continue;
            check(e.value.size() == sizeof(ReplLargeServerEvent), "client event byte size matches");
            const auto* v = reinterpret_cast<const ReplLargeServerEvent*>(e.value.data());
            check(v->items.on_heap() && v->items.size() == 32 && v->items[0].value == 500 && v->items[31].value == 531, "client received heap buffer intact");
            ++client_got;
        }
    }
    check(server_got == 1 && client_got == 1, "both large-buffer events arrived once");
    (void)host.server().received_since_read();
    (void)host.client(0).received_since_read();

    // Also drop a held heap-buffer event before approval so HeldEvent frees its buffer on refusal/disconnect.
    std::int64_t now2 = 0;
    LocalHostOptions o2;
    o2.clients = 1;
    o2.profile = "lan";
    o2.clock = [&] { return now2; };
    o2.server.require_approval = true;
    o2.setup = [&](Session& s) { install_sea(s, SeaRules{}); };
    LocalHost held_host(o2);
    for (int f = 0; f < 60; ++f) held_host.update(now2 += 1'000'000'000 / 60);
    (void)held_host.client(0).client()->send(c_ev);
    for (int f = 0; f < 30; ++f) held_host.update(now2 += 1'000'000'000 / 60);
    check(held_host.server().server()->stats().events_held >= 1, "unapproved large-buffer event was held");
}

// The server rewinds the NPCs to the tick a client saw: a ray at the old position hits there and not at the present one, the client's
// view lag arrives with its commands, and a rewind scope puts the present back.
JAGE_TEST(lag, rewinds_to_the_shooters_view) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "d21";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            now += 1'000'000'000 / 60;
            host.update(now);
        }
    };
    run(3);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    ecs::Entity npc{}, ship{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<SeaNpc>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) npc = v.entities()[0]; });
    ecs::Query qs(w, ecs::QueryDesc{{ecs::type_id<SeaShip>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    qs.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) ship = v.entities()[0]; });
    const NetTick then = server.tick();
    const schema::Vec3 old = w.get_read<scene::Transform>(npc)->position;
    run(0.5);
    const schema::Vec3 present = w.get_read<scene::Transform>(npc)->position;
    const float moved = std::sqrt((present.x - old.x) * (present.x - old.x) + (present.z - old.z) * (present.z - old.z));
    check(moved > 2, "the NPC moved on");
    const LagCompensation& lag = server.lag();
    RewindHit hit;
    const schema::Vec3 from{old.x, old.y, old.z - 50};
    check(lag.raycast(then, from, schema::Vec3{0, 0, 1}, 100, hit) && hit.entity == npc, "a ray at the old position hits the NPC as it stood then");
    check(!lag.raycast(server.tick(), from, schema::Vec3{0, 0, 1}, 100, hit) || hit.entity != npc || moved < 6, "the present NPC stands elsewhere");
    const NetInterpolationDelay* d = w.get_read<NetInterpolationDelay>(ship);
    check(d != nullptr && d->ticks >= 2 && d->ticks < 30, "the client's view lag arrives with its commands");
    const NetTick seen = lag.view_tick(w, ship, server.tick());
    check(seen.value + d->ticks == server.tick().value, "the shooter's tick is the present minus that lag");
    const NetTick far = lag.clamp(NetTick{1});
    check(far.value == lag.oldest().value + 1, "a rewind further back than the history is clamped to it, the tick before it held");
    {
        LagCompensation::Scope scope(server.lag(), w, then);
        const schema::Vec3 p = w.get_read<scene::Transform>(npc)->position;
        check(p.x == old.x && p.z == old.z, "inside a scope the world stands as it did then");
    }
    const schema::Vec3 back = w.get_read<scene::Transform>(npc)->position;
    check(back.x == present.x && back.z == present.z, "the scope puts the present back");
}

// Bug: a ghost or a focus beyond the int32 cells, or a NaN one, was cast to a cell unchecked (undefined behaviour)
JAGE_TEST(lag, the_interest_grid_takes_any_float_position) {
    Interest grid(64);
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    const InterestGhost ghosts[] = {{1, schema::Vec3{10, 0, 10}, true}, {2, schema::Vec3{1e30f, 0, -1e30f}, true}, {3, schema::Vec3{nan, 0, 5}, true}};
    grid.rebuild(ghosts);
    std::vector<std::uint32_t> near, wide, lost;
    grid.query(schema::Vec3{0, 0, 0}, 50, near);
    grid.query(schema::Vec3{0, 0, 0}, inf, wide);
    grid.query(schema::Vec3{nan, 0, 0}, 50, lost);
    check(near.size() == 1 && near[0] == 1, "a ghost 14 m out is near; one at 1e30 m and a NaN one are not");
    check(wide.size() == 2, "an infinite radius reaches every finite ghost");
    check(lost.empty(), "a NaN focus sees nothing");
}

// Bug: the session's scaled clock truncated each update's scaled nanoseconds: half a nanosecond a call at half speed and odd frames.
JAGE_TEST(between_steps, a_half_speed_session_clock_keeps_every_nanosecond) {
    ScaledClock c;
    std::int64_t real = 1'000'000'000;
    (void)c.now(real, 1, 2);
    for (int i = 0; i < 100'000; ++i) {
        real += 1'000'001;
        (void)c.now(real, 1, 2);
    }
    check(c.scaled == 1'000'000'000 + 50'000'050'000, "100,000 updates of 1,000,001 ns at half speed are 50,000,050,000 ns");
    const std::int64_t at = c.scaled;
    check(c.now(real + 3, 1, 2) == at + 1, "a reading between updates is the same clock");
    (void)c.now(real + 1'000'000, 2, 1);
    check(c.scaled == at + 1 + 2 * (1'000'000 - 3), "a new scale counts from the newest reading");
    ScaledClock odd;
    (void)odd.now(0, 57, 100);
    check(odd.now(100, 57, 100) == 57, "100 ns at 0.57 are 57 ns, which the double product made 56");
    // frames ending on floor(n 10^9 / 60) take one 60 Hz step each, whatever frame the session started on
    bool each = true;
    for (std::uint64_t phase = 0; phase < 3; ++phase) {
        StepCount steps;
        for (std::uint64_t n = phase; n <= phase + 12; ++n) {
            const auto end = static_cast<std::int64_t>(n * 1'000'000'000u / 60);
            each = each && steps.due(end, end + 1, 60, 8) == (n == phase ? 0u : 1u);
        }
    }
    check(each, "one step a frame in every phase of the frame clock");
}

// Bug: scale_span multiplied before it divided, past int64 at scale 10^6 after 2 h 34 min, and wrapped (m % den) * num at a scale of
// (2^40 + 1) / (2^40 + 1); a new scale counts from the newest reading, so a pause keeps what a reading returned.
JAGE_TEST(between_steps, a_session_clock_never_runs_back_and_saturates) {
    ScaledClock c;
    (void)c.now(0, 1, 1);
    const std::int64_t mid = c.now(8'000'000, 1, 1);
    const std::int64_t paused = c.now(12'000'000, 0, 1);
    const std::int64_t later = c.now(16'000'000, 0, 1);
    std::printf("readings 8 ms %lld, after the pause %lld and %lld\n", static_cast<long long>(mid), static_cast<long long>(paused), static_cast<long long>(later));
    check(mid == 8'000'000 && paused == 8'000'000 && later == 8'000'000, "a pause after a reading keeps what the reading returned");
    check(c.now(20'000'000, 1, 1) == 12'000'000 && c.now(21'000'000, 1, 1) == 13'000'000, "resumed, it counts from the newest reading on");
    ScaledClock fast;
    (void)fast.now(0, 1'000'000, 1);
    const std::int64_t three_hours = fast.now(10'800'000'000'000, 1'000'000, 1);
    check(three_hours == std::numeric_limits<std::int64_t>::max(), "three hours at scale 10^6 stand at the end of int64");
    check(fast.at(10'800'000'000'001) == std::numeric_limits<std::int64_t>::max(), "and stay there");
    ScaledClock wide;
    const std::uint64_t big = (std::uint64_t{1} << 40) + 1;
    (void)wide.now(0, big, big);
    check(wide.now(1'000'000'007, big, big) == 1'000'000'007, "a scale of (2^40 + 1) / (2^40 + 1) is one");
    (void)wide.now(1'000'000'007, 3 * big, 2 * big);
    check(wide.now(3'000'000'007, 3 * big, 2 * big) == 4'000'000'007, "and 3 (2^40 + 1) / 2 (2^40 + 1) is 1.5");
}

// Bug: the client's clock read the session's without taking a reading, so a pause counted from the last update and took back what the
// client had read: steps of an update at 4 ms read 8 ms, a pause at 12 ms and a resume to 20 ms are 16 ms of steps, not 12.
JAGE_TEST(between_steps, a_client_session_keeps_the_time_its_client_read) {
    std::int64_t t = 0;
    SessionOptions co;
    co.role = NetRole::Client;
    co.hz = 1000;
    co.clock = [&t] { return t; };
    Session client(co);
    ecs::Query rate(client.world(), ecs::QueryDesc{{ecs::type_id<NetTickRate>()}, {}, {}, {}, false});
    rate.each_chunk([](ecs::ChunkView& v) { for (NetTickRate& r : v.get<NetTickRate>()) r.max_steps_per_frame = 64; });
    client.update(0);
    t = 8'000'000;
    client.update(4'000'000);
    const std::uint64_t read = client.simulation().stats().steps;
    client.simulation().pause(true);
    t = 12'000'000;
    client.update(t);
    const std::uint64_t paused = client.simulation().stats().steps;
    client.simulation().pause(false);
    t = 20'000'000;
    client.update(t);
    const std::uint64_t resumed = client.simulation().stats().steps;
    std::printf("client session steps: %llu after 4 ms, %llu paused, %llu resumed at 20 ms\n", static_cast<unsigned long long>(read),
                static_cast<unsigned long long>(paused), static_cast<unsigned long long>(resumed));
    check(read == 4 && paused == 4, "4 steps by the update at 4 ms, none paused");
    check(resumed == 16, "the 8 ms the client read stay: 16 ms of steps after the pause");
}

// Bug: the slack stood in scaled time and a synchronised client had none (1, 3, 2 steps at 2x, 0, 2, 1 on whole ticks); counted from the
// clock's whole value, 116 days of uptime lost the nanosecond again. Every frame's share over a day, the clock starting at 116 days.
JAGE_TEST(between_steps, server_and_client_take_each_frames_exact_share_of_steps_over_a_day) {
    constexpr std::uint64_t kFrames = 86'400ull * 60;
    constexpr std::int64_t kUptime = 10'000'000'000'000'000;
    for (const auto& [num, den] : {std::pair<std::uint64_t, std::uint64_t>{1, 2}, {1, 1}, {2, 1}}) {
        for (const std::uint64_t hz : {60ull, 30ull}) {
            ScaledClock clock;
            StepCount server, client;
            const double offset = 1000;  // a synchronised client whose ticks stand 1000 ahead of the server's count
            double reached = offset;
            std::uint64_t wrong_server = 0, wrong_unsynced = 0, wrong_synced = 0, first = 0;
            for (std::uint64_t n = 0; n <= kFrames; ++n) {
                const auto end = static_cast<std::int64_t>(n / 60 * 1'000'000'000u + n % 60 * 1'000'000'000u / 60);
                const std::int64_t now = clock.now(kUptime + end, num, den);
                const std::int64_t reach = clock.at(kUptime + end + 1);
                const std::uint64_t share = n == 0 ? 0 : n * num * hz / (60 * den) - (n - 1) * num * hz / (60 * den);
                const std::uint64_t by_server = server.due(now, reach, hz, 8), by_client = client.due(now, reach, hz, 8);
                const double ticks = ticks_reached(offset, kUptime, reach, static_cast<double>(hz));
                const auto synced = static_cast<std::uint64_t>(ticks - reached);
                reached = ticks;
                if (by_server != share) ++wrong_server;
                if (by_client != share) ++wrong_unsynced;
                if (synced != share) ++wrong_synced;
                if (first == 0 && (by_server != share || by_client != share || synced != share)) first = n;
            }
            std::printf("scale %llu/%llu, %llu Hz: off their share over a day: server %llu, unsynchronised client %llu, synchronised %llu frames (first %llu)\n",
                        static_cast<unsigned long long>(num), static_cast<unsigned long long>(den), static_cast<unsigned long long>(hz),
                        static_cast<unsigned long long>(wrong_server), static_cast<unsigned long long>(wrong_unsynced), static_cast<unsigned long long>(wrong_synced),
                        static_cast<unsigned long long>(first));
            check(wrong_server == 0 && wrong_unsynced == 0 && wrong_synced == 0, "every frame of a day takes its share on the server and the client");
        }
    }
}

// The same through two sessions on one frame clock: a server and a client session (not connected, so it counts its own steps) set to
// 0.5, 1 and 2 take each frame's share of 60 Hz steps, starting on frames 6, 7 and 8 (frame 6 ends on a whole nanosecond).
JAGE_TEST(between_steps, a_server_and_a_client_session_step_alike_at_every_scale) {
    for (const auto& [num, den] : {std::pair<std::uint64_t, std::uint64_t>{1, 2}, {1, 1}, {2, 1}}) {
        for (std::uint64_t from = 6; from <= 8; ++from) {
            SessionOptions so;
            so.role = NetRole::Server;
            so.hz = 60;
            Session server(so);
            SessionOptions co;
            co.role = NetRole::Client;
            co.hz = 60;
            Session client(co);
            const double scale = static_cast<double>(num) / static_cast<double>(den);
            check(server.simulation().set_time_scale(scale) && client.simulation().set_time_scale(scale), "both take the scale");
            std::uint64_t wrong = 0;
            for (std::uint64_t n = from; n <= from + 3600; ++n) {
                const auto end = static_cast<std::int64_t>(n * 1'000'000'000u / 60);
                const std::uint64_t s0 = server.simulation().step(), c0 = client.simulation().stats().steps;
                server.update(end);
                client.update(end);
                const std::uint64_t share = n == from ? 0 : (n - from) * num / den - (n - from - 1) * num / den;
                if (server.simulation().step() - s0 != share || client.simulation().stats().steps - c0 != share) ++wrong;
            }
            std::printf("scale %llu/%llu from frame %llu: %llu of 3600 frames off their share on a session\n", static_cast<unsigned long long>(num),
                        static_cast<unsigned long long>(den), static_cast<unsigned long long>(from), static_cast<unsigned long long>(wrong));
            check(wrong == 0, "each frame takes its share of steps on both sessions");
        }
    }
}

namespace {
// One tick of the lag history as the server writes it: every enabled ghost with a Transform, by slot in query order.
void record(LagCompensation& lag, ecs::World& w, NetTick tick) {
    lag.watch_origin(w);
    std::vector<ecs::Entity> ghosts;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) ghosts.push_back(v.entities()[i]);
    });
    lag.begin(tick, static_cast<std::uint32_t>(ghosts.size()));
    for (std::uint32_t slot = 0; slot < ghosts.size(); ++slot) {
        const ecs::Entity e = ghosts[slot];
        const scene::Transform& t = *w.get_read<scene::Transform>(e);
        const NetHitShape* shape = w.get_read<NetHitShape>(e);
        lag.add(slot, e, static_cast<std::int32_t>(slot + 1), t.position, t.rotation, 1, 0, shape != nullptr ? *shape : NetHitShape{}, false);
    }
    lag.end();
}
}  // namespace

// Bug: the ray's sphere test squared kilometres in float, so shots from 3 km missed a 0.5 m sphere they passed 0.35 m from.
JAGE_TEST(lag, a_ray_from_three_kilometres_hits_the_sphere_it_grazes) {
    ecs::World w;
    const ecs::Entity e = w.create<scene::Transform, NetGhost>();
    const schema::Vec3 c{1234.567f, 1.5f, -2345.678f};
    w.get<scene::Transform>(e)->position = c;
    LagCompensation lag;
    record(lag, w, NetTick{1});
    int hits = 0, exact = 0;
    for (int k = 0; k < 64; ++k) {
        const double a = static_cast<double>(k) * 0.09817477042468103;
        const double dx = std::cos(a), dz = std::sin(a);
        const schema::Vec3 from{static_cast<float>(static_cast<double>(c.x) - dx * 3000.0 - dz * 0.35), c.y, static_cast<float>(static_cast<double>(c.z) - dz * 3000.0 + dx * 0.35)};
        RewindHit hit;
        if (!lag.raycast(NetTick{1}, from, schema::Vec3{static_cast<float>(dx), 0, static_cast<float>(dz)}, 3100, hit) || hit.entity != e) continue;
        ++hits;
        if (std::abs(static_cast<double>(hit.distance) - (3000.0 - std::sqrt(0.25 - 0.35 * 0.35))) < 0.01) ++exact;
    }
    check(hits == 64, "every ray from 3 km hits the sphere it passes 0.35 m from");
    check(exact == 64, "and enters it within a centimetre of the true distance");
    // a non-finite origin or direction hits nothing (a NaN discriminant read as a hit at distance 0)
    RewindHit none;
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    check(!lag.raycast(NetTick{1}, schema::Vec3{nan, c.y, c.z}, schema::Vec3{0, 0, 1}, 3100, none), "a NaN origin hits nothing");
    check(!lag.raycast(NetTick{1}, schema::Vec3{c.x, c.y, c.z - 10}, schema::Vec3{inf, 0, 1}, 3100, none), "an infinite direction hits nothing");
}

// Bug: a NaN range passed every 't > max_distance' test and hit; a negative radius was a sphere of |r| to a ray and shrank an overlap,
// as a negative query radius did; the shape's offset was added to its position in float, which at 8 km rounds 0.2 mm away.
JAGE_TEST(lag, a_rewind_query_takes_neither_a_nan_range_nor_a_negative_radius_and_keeps_the_offset) {
    ecs::World w;
    const ecs::Entity e = w.create<scene::Transform, NetGhost, NetHitShape>();
    w.get<scene::Transform>(e)->position = {0, 0, 0};
    LagCompensation lag;
    record(lag, w, NetTick{1});
    const float nan = std::numeric_limits<float>::quiet_NaN();
    RewindHit hit;
    const bool nan_range = lag.raycast(NetTick{1}, schema::Vec3{-10, 0, 0}, schema::Vec3{1, 0, 0}, nan, hit);
    const bool inf_range = lag.raycast(NetTick{1}, schema::Vec3{-10, 0, 0}, schema::Vec3{1, 0, 0}, std::numeric_limits<float>::infinity(), hit);
    w.get<NetHitShape>(e)->radius = -2;
    record(lag, w, NetTick{2});
    const bool ray_negative = lag.raycast(NetTick{2}, schema::Vec3{-10, 1.5f, 0}, schema::Vec3{1, 0, 0}, 100, hit);
    std::vector<RewindHit> near;
    lag.overlap(NetTick{2}, schema::Vec3{0, 1.5f, 0}, 5, near);
    std::vector<RewindHit> inside;
    lag.overlap(NetTick{1}, schema::Vec3{0, 0, 0}, -0.25f, inside);
    w.get<NetHitShape>(e)->radius = 0.4999f;
    w.get<NetHitShape>(e)->center = {0.0002f, 0, 0};
    w.get<scene::Transform>(e)->position = {8000, 0, 0};
    record(lag, w, NetTick{3});
    const bool offset = lag.raycast(NetTick{3}, schema::Vec3{8000.5f, 0, -10}, schema::Vec3{0, 0, 1}, 100, hit);
    std::printf("NaN range hits %d, infinite range %d, radius -2: ray %d, overlap %zu, query radius -0.25: overlap %zu, a 0.2 mm offset at 8 km kept %d\n",
                nan_range ? 1 : 0, inf_range ? 1 : 0, ray_negative ? 1 : 0, near.size(), inside.size(), offset ? 1 : 0);
    check(!nan_range && inf_range, "a NaN range hits nothing, an infinite one reaches the sphere");
    check(!ray_negative && near.empty(), "a negative radius is no sphere to a ray nor to an overlap");
    check(inside.empty(), "a negative query radius reaches nothing, not even the sphere around the centre");
    check(offset && std::abs(hit.distance - 10.0f) < 0.05f, "a ray 0.4998 m from the offset centre hits the 0.4999 m sphere at 8 km");
}

// Acceptance: after a floating origin's move a rewind to a tick before it hits the ghost where it stood, in the new frame.
JAGE_TEST(lag, a_rewind_across_a_floating_origin_move_hits) {
    ecs::World w;
    const ecs::Entity origin = w.create<scene::SceneOrigin>();
    w.get<scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    scene::OriginWatch watch(w);
    (void)watch.moved();
    const ecs::Entity e = w.create<scene::Transform, NetGhost>();
    LagCompensation lag;
    // tick 1 is held as the tick before the view of tick 2: a view clamps one tick short of the oldest
    w.get<scene::Transform>(e)->position = {980, 1.5f, 0};
    record(lag, w, NetTick{1});
    w.get<scene::Transform>(e)->position = {990, 1.5f, 0};
    record(lag, w, NetTick{2});
    w.get<scene::Transform>(e)->position = {1000, 1.5f, 0};
    record(lag, w, NetTick{3});
    // the move: the origin 1 km east, the ghost's Transform in the new frame
    w.get<scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
    JAGE_CHECK(watch.moved());
    w.get<scene::Transform>(e)->position = watch.map(schema::Vec3{1010, 1.5f, 0});
    RewindHit hit;
    const schema::Vec3 from = watch.map(schema::Vec3{990, 1.5f, -20}), dir = watch.map_direction(schema::Vec3{0, 0, 1});
    const bool before = lag.raycast(NetTick{2}, from, dir, 40, hit) && hit.entity == e;
    // halfway from tick 2 to 3 the blended root stands at 995 in the old frame
    RewindHit half;
    const bool blended = lag.raycast(NetTick{3}, 0.5f, watch.map(schema::Vec3{995, 1.5f, -20}), dir, 40, half) && half.entity == e;
    record(lag, w, NetTick{4});
    schema::Vec3 at{};
    const bool stood = lag.position(NetTick{3}, e, at);
    const schema::Vec3 want = watch.map(schema::Vec3{1000, 1.5f, 0});
    std::printf("lag across an origin move: the rewound ray %s at %.4f m, tick 3 at %.4f m from its mapped place\n", before ? "hits" : "misses", static_cast<double>(hit.distance),
                static_cast<double>(std::fabs(at.x - want.x) + std::fabs(at.y - want.y) + std::fabs(at.z - want.z)));
    check(before && std::fabs(hit.distance - 19.5f) < 0.01f, "a rewound ray from before the move hits the ghost where it stood");
    check(blended && std::fabs(half.distance - 19.5f) < 0.01f, "and so does a view between two ticks before the move");
    check(stood && std::fabs(at.x - want.x) + std::fabs(at.y - want.y) + std::fabs(at.z - want.z) < 1e-3f, "the recorded position is in the new frame");
}

// Bug: a disabled NPC went on drifting and the lag history went on recording it, so a rewound ray still hit an entity the world treats as gone.
JAGE_TEST(lag, a_disabled_npc_neither_drifts_nor_takes_a_rewound_hit) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 1;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "d21";
    o.clock = [&] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            now += 1'000'000'000 / 60;
            host.update(now);
        }
    };
    run(3);
    ServerReplication& server = *host.server().server();
    ecs::World& w = host.server().world();
    ecs::Entity npc{}, ship{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<SeaNpc>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) npc = v.entities()[0]; });
    ecs::Query qs(w, ecs::QueryDesc{{ecs::type_id<SeaShip>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    qs.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) ship = v.entities()[0]; });
    const LagCompensation& lag = server.lag();
    RewindHit hit;
    auto hits = [&](NetTick tick, const schema::Vec3& at) { return lag.raycast(tick, schema::Vec3{at.x, at.y, at.z - 50}, schema::Vec3{0, 0, 1}, 100, hit) && hit.entity == npc; };
    const schema::Vec3 ship_at = w.get_read<scene::Transform>(ship)->position;
    run(0.5);
    check(w.get_read<scene::Transform>(ship)->position.x != ship_at.x || w.get_read<scene::Transform>(ship)->position.z != ship_at.z, "an enabled ship sails");
    w.set_enabled(ship, false);
    const schema::Vec3 moored = w.get_read<scene::Transform>(ship)->position;
    run(0.5);
    check(w.get_read<scene::Transform>(ship)->position.x == moored.x && w.get_read<scene::Transform>(ship)->position.z == moored.z, "a disabled ship does not sail");
    w.set_enabled(ship, true);
    run(0.5);
    const NetTick before = server.tick();
    const schema::Vec3 stood = w.get_read<scene::Transform>(npc)->position;
    check(hits(before, stood), "an enabled NPC is hit where it stood");
    w.set_enabled(npc, false);
    run(0.5);
    const schema::Vec3 now_at = w.get_read<scene::Transform>(npc)->position;
    check(now_at.x == stood.x && now_at.z == stood.z, "a disabled NPC does not drift");
    check(!hits(server.tick(), stood), "a rewound ray at the present misses a disabled NPC");
    check(hits(before, stood), "the history still knows where it stood while it was enabled");
    w.set_enabled(npc, true);
    run(0.5);
    const schema::Vec3 again = w.get_read<scene::Transform>(npc)->position;
    check(again.x != stood.x || again.z != stood.z, "an enabled NPC drifts again");
    check(hits(server.tick(), again), "and takes a rewound hit again");
}

// Sessions in separate processes over UDP: `net session host` serves the sea, `net session join` connects with a token from the shared
// key and synchronises; `net session play` runs a local host with two clients and compares them with the server.
JAGE_TEST(cli, sessions_over_udp_and_play) {
    const std::string self = platform::executable_path();
    net::Key key{};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::uint8_t>(i * 7 + 3);
    const std::string k = "env:JAGE_TEST_SESSION_TOKEN_KEY";
    check(platform::set_env("JAGE_TEST_SESSION_TOKEN_KEY", hex(key)), "the token key's variable is set");
    const jage::test::TempDir port_file_tmp_1("repl-port", false);
    const std::string& port_file = port_file_tmp_1.path();
    platform::Process host;
    const std::string host_seconds = std::to_string(jage::test::kNetworkBudgetSeconds * 2);  // outlives the join's cap; the test ends it
    const std::string_view host_args[] = {"net", "session", "host", "--bind", "127.0.0.1:0", "--key", k, "--npcs", "6", "--seconds", host_seconds, "--port-file", port_file, "--json"};
    check(host.start(jage::platform::ProgramClass::Engine, self, host_args), "the host starts");
    std::string out;
    check(host.read_until(out, "listening on", jage::test::kNetworkBudgetMs), "the host listens");
    std::vector<std::uint8_t> port;
    for (int i = 0; i < jage::test::kNetworkBudgetMs / 50 && !platform::read_file(port_file, port); ++i) platform::sleep_ns(50'000'000);
    const std::string addr = "127.0.0.1:" + std::string(port.begin(), port.end());
    platform::ProcessResult r;
    // the join ends once it is synchronised; the budget is its cap for a slow host (a sanitizer on a loaded machine, a stalled loopback), not a wait,
    // and the token's silence timeout outlasts it
    const std::string cap = std::to_string(jage::test::kNetworkBudgetSeconds);
    const std::string_view join[] = {"net", "session", "join", addr, "--key", k, "--until-synchronised", "--seconds", cap, "--timeout", cap, "--json"};
    jage::test::timing_bound("replication.features join ends when it synchronises", jage::test::Bound::Below, jage::test::kNetworkBudgetSeconds * 5.0 / 6.0, "s (not at its cap)", [&] {
        const std::int64_t joining = platform::monotonic_ns();
        check(jage::test::run_process(self, join, r) && r.stdout_text.find("\"synchronised\":true") != std::string::npos, "a client in another process joins and synchronises");
        return static_cast<double>(platform::monotonic_ns() - joining) / 1e9;
    });
    const std::string_view join_zero[] = {"net", "session", "join", addr, "--key", k, "--timeout", "0"};
    check(jage::test::run_process(self, join_zero, r, 2), "net session join refuses a timeout of 0");
    // the key itself as the value: refused and never printed, through a runner that prints no failed command line
    const std::string raw = hex(key);
    const std::string_view join_raw[] = {"net", "session", "join", addr, "--key", raw, "--seconds", "1"};
    check(platform::run_process(platform::ProgramClass::Engine, self, join_raw, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("--key takes env:<VARIABLE> or file:<path>") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(raw.substr(0, 16)) == std::string::npos,
          "net session join refuses a key given as its value and never prints it");
    const std::string with_equals = "--key=" + raw, named_raw = "env:" + raw;
    const std::string_view join_equals[] = {"net", "session", "join", addr, with_equals, "--seconds", "1"};
    check(platform::run_process(platform::ProgramClass::Engine, self, join_equals, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("unknown option --key=<value>") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(raw.substr(0, 16)) == std::string::npos,
          "net session join refuses --key=<key> and shows the option without its value");
    const std::string_view join_named_raw[] = {"net", "session", "join", addr, "--key", named_raw, "--seconds", "1"};
    check(platform::run_process(platform::ProgramClass::Engine, self, join_named_raw, r) && r.exit_code == 2 && (r.stdout_text + r.stderr_text).find("the variable named after env: is not set") != std::string::npos &&
              (r.stdout_text + r.stderr_text).find(raw.substr(0, 16)) == std::string::npos,
          "net session join refuses env:<key> and names neither the variable nor the key");
    host.kill();
    (void)host.wait(5000);
    (void)platform::remove_file(port_file);
    const std::string_view play[] = {"net", "session", "play", "--clients", "2", "--seconds", "10", "--json"};
    check(jage::test::run_process(self, play, r) && r.stdout_text.find("\"match\":true") != std::string::npos, "net session play: every client holds the server's state");
    const std::string_view bad[] = {"net", "session", "nonsense"};
    check(jage::test::run_process(self, bad, r, 2), "an unknown subcommand is a usage error");
    check(platform::unset_env("JAGE_TEST_SESSION_TOKEN_KEY"), "the token key's variable is cleared");
}

// The view's options are checked before a run: a size out of bounds, an option without an output, play's --out without --world-hash, and a
// build without the render twin (as the server profile) names why it has no view; play's world hashes are the same run to run.
JAGE_TEST(cli, view_options_are_refused_without_their_output) {
    const std::string self = platform::executable_path();
    platform::ProcessResult r;
    const auto refused = [&](std::initializer_list<std::string_view> extra, std::string_view why) {
        std::vector<std::string_view> a{"net", "session", "play", "--clients", "1", "--seconds", "2"};
        a.insert(a.end(), extra.begin(), extra.end());
        const bool ok = jage::test::run_process(self, a, r, 2) && (r.stdout_text + r.stderr_text).find(why) != std::string::npos;
        check(ok, "refused with \"" + std::string(why) + "\": " + r.stderr_text);
    };
    refused({"--capture", "x", "--view-size", "32x32"}, "--view-size takes WxH, even, 64 to 8192");
    refused({"--capture", "x", "--view-size", "1921x1080"}, "--view-size takes WxH, even, 64 to 8192");
    refused({"--capture", "x", "--view-fps", "0"}, "--view-fps takes 1 to 120");
    for (const std::string_view option : {"--focus", "--view-fps", "--view-from", "--view-seconds"})
        refused({option, "1"}, std::string(option) + " needs --view, --capture, --record or --view-csv");
    refused({"--camera", "top"}, "--camera needs --view, --capture, --record or --view-csv");
    refused({"--no-overlay"}, "--no-overlay needs --view, --capture, --record or --view-csv");
    refused({"--out", "x"}, "--out writes world-hashes.csv and needs --world-hash");
    refused({"--view-csv", "x.csv"}, "this build has no renderer: the server profile runs sessions without a view");
    const std::string_view bench[] = {"net", "session", "bench", "--clients", "1", "--seconds", "1", "--record", "x.mp4"};
    check(jage::test::run_process(self, bench, r, 2) && r.stderr_text.find("this build has no renderer") != std::string::npos, "bench names the missing renderer too");
    const std::string_view play[] = {"net", "session", "play", "--clients", "2", "--seconds", "6", "--world-hash", "--json"};
    std::string first;
    for (int i = 0; i < 2; ++i) {
        check(jage::test::run_process(self, play, r) && r.stdout_text.find("\"match\":true") != std::string::npos, "play with --world-hash runs and matches");
        const std::size_t at = r.stdout_text.find("\"world_sequence\":\"");
        check(at != std::string::npos, "play's JSON carries the world sequence");
        if (at == std::string::npos) return;
        const std::string seq = r.stdout_text.substr(at + 18, 64);
        if (i == 0) first = seq;
        else check(seq == first, "two runs of play hash the same world: " + seq.substr(0, 16));
    }
}

// A short run of the bench: every client connects, the server's cost and the bandwidth are measured, the graph is written.
JAGE_TEST(bench, measures_a_short_run) {
    BenchOptions o;
    o.clients = 16;
    o.npcs = 60;
    o.seconds = 3;
    o.repeats = 1;
    const jage::test::TempDir out_dir("repl-bench", false);
    o.out = out_dir.path();
    const BenchReport r = run_bench(o);
    check(r.ok && r.repeats.size() == 1, "the bench runs");
    check(r.repeats[0].connected == o.clients, "every client connects");
    check(r.repeats[0].server_ms_mean > 0 && r.repeats[0].kbps_per_client_mean > 0, "cost and bandwidth are measured");
    const BenchRepeat& b = r.repeats[0];
    const double parts = b.receive_ms + b.capture_ms + b.interest_ms + b.encode_ms + b.queue_ms + b.transport_ms + b.simulation_ms;
    check(b.receive_ms > 0 && b.capture_ms > 0 && b.interest_ms > 0 && b.encode_ms > 0 && b.queue_ms > 0 && b.transport_ms > 0 && b.simulation_ms >= 0, "every part of the tick is measured");
    check(b.parse_ms > 0 && b.parse_ms < b.receive_ms && b.sets_cpu_ms > 0 && b.encode_cpu_ms > 0, "the commands read ahead and the per-thread sums are measured");
    check(std::abs(parts - b.server_ms_mean) <= 1e-6 * b.server_ms_mean, "the parts add up to the server's cost per tick");
    std::vector<std::uint8_t> svg;
    check(platform::read_file(platform::join(o.out, "bench.svg"), svg) && svg.size() > 200, "the graph is written");
    std::printf("%s\n", bench_json(r).c_str());
}

// The snapshot passes walk the ghosts a connection knows, not every ghost of the zone: 2000 NPCs far from 8 clients cost them nothing.
JAGE_TEST(bench, the_snapshot_passes_walk_what_a_connection_knows) {
    BenchOptions o;
    o.clients = 8;
    o.npcs = 2000;
    o.area = 4000;
    o.radius = 100;
    o.seconds = 2;
    o.repeats = 1;
    const BenchReport r = run_bench(o);
    check(r.ok && r.repeats.size() == 1, "the bench runs: " + r.error);
    if (!r.ok) return;
    const BenchRepeat& b = r.repeats[0];
    std::printf("    %llu ghosts, interest %.2f, %.2f ghost entries walked per snapshot\n", static_cast<unsigned long long>(b.ghosts), b.interest_mean, b.slot_visits_per_snapshot);
    check(b.connected == o.clients && b.slot_visits_per_snapshot > 0, "every client is in game and the passes walk its ghosts");
    check(b.slot_visits_per_snapshot <= 8 * (b.interest_mean + 1), "a snapshot walks about twice the ghosts its connection knows");
    check(b.slot_visits_per_snapshot * 20 < static_cast<double>(b.ghosts), "and not the zone's ghosts");
}

// The ground scene: predicting characters on the motor and creatures on a ground ray over a generated streamed world.
JAGE_TEST(bench, runs_characters_on_streamed_ground) {
    BenchOptions o;
    o.scene = "ground";
    o.clients = 4;
    o.npcs = 40;
    o.area = 300;
    o.radius = 104;
    o.seconds = 4;
    o.repeats = 1;
    o.push_every = 60;
    check(!run_bench(o).ok, "the ground scene asks for predicting clients");
    o.predict = true;
    o.scene = "moon";
    check(!run_bench(o).ok, "an unknown scene is refused");
    o.scene = "ground";
    const BenchReport r = run_bench(o);
    check(r.ok && r.repeats.size() == 1, "the ground bench runs: " + r.error);
    if (!r.ok) return;
    const BenchRepeat& b = r.repeats[0];
    std::printf("    ground: %u clients, %llu ghosts, server %.3f ms per tick, replication %.3f, %.3f corrections per second and client\n", b.connected,
                static_cast<unsigned long long>(b.ghosts), b.server_ms_mean, b.replication_ms, b.corrections_per_client_s);
    check(b.connected == o.clients && b.ghosts == o.clients + o.npcs && b.interest == "streaming", "every client is in game with a walker, every NPC stands, interest on the world's chunks");
    check(b.replication_ms > 0 && b.replication_ms < b.server_ms_mean, "the server's cost holds its replication and the simulation");
    check(b.corrections_per_client_s > 0, "the server's shoves reach the predicting clients as corrections");
    const std::string json = bench_json(r);
    check(json.find("\"scene\": \"ground\"") != std::string::npos && json.find("\"replication_ms\"") != std::string::npos, "the report names the scene and the replication's part");
}

// The bench's numbers do not depend on the job pool: the same predicting sea run inline, then on 1, 2 and N workers, hands the
// transport the same bytes in the same order and ends in the same server world, interest sequence, corrections and replays.
JAGE_TEST(bench, a_run_is_the_same_on_the_job_pool_as_inline) {
    BenchOptions o;
    o.clients = 24;
    o.npcs = 40;
    o.area = 400;
    o.radius = 120;
    o.seconds = 3;
    o.repeats = 1;
    o.predict = true;
    o.push_every = 30;
    o.interest_hash = true;
    o.wire_hash = true;
    const bool pool = jobs::started();
    const unsigned before = pool ? jobs::worker_count() : 0;
    if (pool) jobs::stop();
    const BenchReport inline_run = run_bench(o);
    const unsigned many = std::max(4u, jobs::pool_size(jobs::pool_inputs()));
    std::vector<BenchReport> pooled;
    for (const unsigned w : {1u, 2u, many}) {
        o.workers = w;
        pooled.push_back(run_bench(o));
    }
    check(!jobs::started(), "the bench leaves the pool as it found it");
    if (pool) jobs::start(before);
    check(inline_run.ok && inline_run.repeats.size() == 1, "the inline run: " + inline_run.error);
    if (!inline_run.ok) return;
    const BenchRepeat& a = inline_run.repeats[0];
    std::printf("    inline: wire %s, world %016llx, interest %s, %.4f corrections per client and second, %llu ticks replayed\n", a.wire_sequence.substr(0, 16).c_str(),
                static_cast<unsigned long long>(a.world_hash), a.interest_sequence.substr(0, 16).c_str(), a.corrections_per_client_s, static_cast<unsigned long long>(a.resimulated_ticks));
    check(a.workers == 1 && !a.wire_sequence.empty() && a.world_hash != 0, "the inline run builds its snapshots on one thread and hashes the wire and the world");
    for (const BenchReport& r : pooled) {
        check(r.ok && r.repeats.size() == 1, "a pooled run: " + r.error);
        if (!r.ok) return;
        const BenchRepeat& b = r.repeats[0];
        std::printf("    %u workers (snapshots on %u): wire %s, world %016llx, interest %s, %.4f, %llu\n", r.options.workers, b.workers, b.wire_sequence.substr(0, 16).c_str(),
                    static_cast<unsigned long long>(b.world_hash), b.interest_sequence.substr(0, 16).c_str(), b.corrections_per_client_s,
                    static_cast<unsigned long long>(b.resimulated_ticks));
        check(b.workers == r.options.workers, "the snapshots are spread over every worker of the pool");
        check(b.wire_sequence == a.wire_sequence, "the transport gets the inline run's bytes in its order");
        check(b.world_hash == a.world_hash, "the server world ends as the inline run's");
        check(b.interest_sequence == a.interest_sequence, "the interest sequence is the inline run's");
        check(b.corrections_per_client_s == a.corrections_per_client_s && b.resimulated_ticks == a.resimulated_ticks, "the corrections and replays are the inline run's");
    }
}

// A process that runs its own pool, as the editor and jage mcp do, keeps it: --workers of another size is refused, nothing restarts.
JAGE_TEST(bench, workers_are_refused_while_the_process_runs_another_pool) {
    const bool pool = jobs::started();
    const unsigned before = pool ? jobs::worker_count() : 0;
    if (pool) jobs::stop();
    jobs::start(2);
    BenchOptions o;
    o.clients = 4;
    o.seconds = 1;
    o.repeats = 1;
    o.workers = 3;
    const BenchReport r = run_bench(o);
    const bool kept = jobs::started() && jobs::worker_count() == 2;
    jobs::stop();
    if (pool) jobs::start(before);
    check(!r.ok && r.repeats.empty() && r.error.find("--workers 3") != std::string::npos, "the run is refused: " + r.error);
    check(kept, "the process's pool of 2 threads runs on");
}

namespace {
// A viewer that only counts: what the bench hands it per tick.
struct CountingViewer final : SessionViewer {
    std::uint64_t ticks = 0, measured = 0, last_tick = 0;
    std::vector<ViewTick> seconds;
    bool tick(LocalHost& host, const ViewTick& t) override {
        ++ticks;
        if (t.measured) ++measured;
        last_tick = t.tick;
        if (host.server().server() == nullptr) return false;
        if (t.second >= 0 && (seconds.empty() || seconds.back().second != t.second)) seconds.push_back(t);
        return true;
    }
    ViewReport finish() override { return {}; }
};
}  // namespace

// The bench hands a viewer every tick after the timed update with the seconds it closed, and the world hashes do not move with it.
JAGE_TEST(bench, hands_a_viewer_every_tick_and_hashes_the_world) {
    BenchOptions o;
    o.clients = 8;
    o.npcs = 40;
    o.area = 300;
    o.radius = 80;
    o.seconds = 2;
    o.repeats = 1;
    o.predict = true;
    o.push_every = 15;
    o.world_hash = true;
    const BenchReport plain = run_bench(o);
    CountingViewer viewer;
    o.viewer = &viewer;
    const BenchReport viewed = run_bench(o);
    check(plain.ok && viewed.ok, "both runs: " + plain.error + viewed.error);
    if (!plain.ok || !viewed.ok) return;
    std::printf("    %llu ticks, %llu measured, world sequence %s\n", static_cast<unsigned long long>(viewer.ticks), static_cast<unsigned long long>(viewer.measured),
                viewed.repeats[0].world_sequence.substr(0, 16).c_str());
    check(viewer.ticks == 5 * 30 && viewer.measured == 2 * 30, "three seconds of warm-up and two measured, every tick handed over");
    check(viewed.repeats[0].world_hashes.size() == 5 * 30 && viewed.repeats[0].world_hashes == plain.repeats[0].world_hashes, "every tick's world hash is the run's without the viewer");
    check(!viewed.repeats[0].world_sequence.empty() && viewed.repeats[0].world_sequence == plain.repeats[0].world_sequence, "and so is the sequence");
    check(viewer.seconds.size() == viewed.series.size(), "a closed second per row of the series");
    for (std::size_t i = 0; i < viewer.seconds.size() && i < viewed.series.size(); ++i)
        check(viewer.seconds[i].kbps_per_client == viewed.series[i].kbps_per_client && viewer.seconds[i].second_server_ms == viewed.series[i].server_ms &&
                  viewer.seconds[i].corrections_per_client == viewed.series[i].corrections_per_client,
              "the viewer reads second " + std::to_string(i) + " as the CSV holds it");
    check(viewed.series.back().corrections_per_client > 0, "the pushes reach the clients as corrections in a second's row");
    o.viewer = nullptr;
    o.seed = 2;
    check(run_bench(o).repeats[0].world_sequence != plain.repeats[0].world_sequence, "another seed is another world");
}

// Far out a ghost's float pose steps by centimetres; the world hash reads its place in doubles.
JAGE_TEST(bench, the_world_hash_reads_a_ghost_in_the_worlds_doubles) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.npcs = 3;
    rules.area = 100;
    rules.has_origin = true;
    rules.origin = {806'000, 0, 806'000};
    LocalHostOptions o;
    o.clients = 1;
    o.server.world_space = scene::WorldSpace::Flat;
    o.clock = [&now] { return now; };
    o.setup = [&rules](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    for (int i = 0; i < 30; ++i) host.update(now += 1'000'000'000 / 30);
    WorldHasher hasher(host);
    const std::uint64_t stood = hasher.hash();
    check(hasher.hash() == stood, "a session that stands hashes the same");
    std::size_t moved = 0;
    ecs::Query npcs(host.server().world(), ecs::QueryDesc{{ecs::type_id<SeaNpc>(), ecs::type_id<scene::WorldPosition>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    npcs.each_chunk([&](ecs::ChunkView& v) {
        for (scene::WorldPosition& at : v.get<scene::WorldPosition>()) {
            at.ecef.x += 0.001;
            ++moved;
        }
    });
    check(moved == 3 && hasher.hash() != stood, "a millimetre of three bodies is another world");
}

namespace {
struct ReregItem {
    std::int32_t id = 0;
    float weight = 0;
};
struct ReregShip {
    float hp = 100;
    float speed = 0;
    schema::Buffer<ReregItem, 4> cargo;
};
struct TsanItem {
    std::int32_t code = 1;
    float mass = 2.0f;
};
struct TsanHull {
    float armor = 80.0f;
    float speed = 5.0f;
    schema::Buffer<TsanItem, 4> hold;
};
}  // namespace

JAGE_SCHEMA_TRAITS(ReregItem);
JAGE_SCHEMA_TRAITS(ReregShip);
JAGE_SCHEMA_TRAITS(TsanItem);

JAGE_TEST(wire_format, reregistering_a_type_keeps_codec_programs_valid_for_unchanged_and_changed_fields) {
    const auto reg_item = [](double max_w) {
        schema::Type t = schema::declare<ReregItem>("ReregItem", 1, false, false, [](schema::Builder<ReregItem>& b) {
            b.internal();
            JAGE_FIELD(id).replicated();
            JAGE_FIELD(weight).replicated().range(0, 1000);
        }, {});
        t.fields[1].max = max_w;
        schema::register_type(std::move(t));
    };
    const auto reg_ship = [](double max_hp, bool replicate_speed) {
        schema::Type t = schema::declare<ReregShip>("ReregShip", 1, true, false, [](schema::Builder<ReregShip>& b) {
            b.internal();
            JAGE_FIELD(hp).replicated().range(0, 100);
            JAGE_FIELD(speed).range(0, 50);
            JAGE_FIELD(cargo).replicated();
        }, {});
        t.fields[0].max = max_hp;
        t.fields[1].replicated = replicate_speed;
        schema::register_type(std::move(t));
    };

    const std::uint64_t ship_hash = core::fnv1a64(schema::StructTraits<ReregShip>::name);
    reg_item(1000.0);
    reg_ship(100.0, false);

    const Program* p1 = replicated_program(ship_hash);
    check(p1 != nullptr && p1->ops.size() == 2 && p1->buffers == 1, "initial program has hp and cargo");
    if (p1 == nullptr) return;

    auto roundtrip = [&](const Program& p, const ReregShip& in, ReregShip& out) -> std::vector<std::uint8_t> {
        std::vector<std::uint8_t> img, dec;
        capture(p, &in, img);
        BitWriter w;
        encode(p, nullptr, img.data(), w);
        std::vector<std::uint8_t> wire;
        w.copy_to(wire);
        BitReader r(wire);
        check(decode(p, nullptr, r, dec), "decode succeeds");
        restore(p, dec.data(), &out);
        return dec;
    };

    ReregShip src;
    src.hp = 75.0f;
    src.speed = 12.5f;
    src.cargo.resize(2);
    src.cargo[0] = ReregItem{7, 10.0f};
    src.cargo[1] = ReregItem{9, 25.0f};

    ReregShip dst1;
    std::vector<std::uint8_t> img1 = roundtrip(*p1, src, dst1);
    check(within_schema(*p1, img1.data()), "initial image is within [0, 100]");
    check(dst1.hp == 75.0f && dst1.speed == 0.0f && dst1.cargo.size() == 2 && dst1.cargo[1].id == 9, "initial decode matches");

    // re-register unchanged: cached program and its field pointers remain valid
    reg_item(1000.0);
    reg_ship(100.0, false);
    const Program* p2 = replicated_program(ship_hash);
    check(p2 == p1, "unchanged re-registration keeps the cached program");
    ReregShip dst2;
    std::vector<std::uint8_t> img2 = roundtrip(*p2, src, dst2);
    check(within_schema(*p2, img2.data()), "unchanged re-registration keeps range and buffer access valid");
    check(dst2.hp == 75.0f && dst2.cargo.size() == 2 && dst2.cargo[0].id == 7 && dst2.cargo[1].weight == 25.0f, "decode after unchanged re-registration matches");

    // registering an unrelated brand-new type does not invalidate or rebuild ReregShip's cached program
    struct ReregUnrelated { std::uint32_t tag = 0; };
    {
        schema::Type u = schema::declare<ReregUnrelated>("ReregUnrelated", 1, true, false, [](schema::Builder<ReregUnrelated>& b) {
            b.internal();
            JAGE_FIELD(tag).replicated();
        }, {});
        schema::register_type(std::move(u));
    }
    check(replicated_program(ship_hash) == p1, "unrelated brand-new type keeps existing cached program");

    // changing only the nested struct rebuilds the enclosing ship program too
    reg_item(20.0);
    const Program* p_nested = replicated_program(ship_hash);
    check(p_nested != nullptr && p_nested != p1 && p_nested->ops.size() == 2, "changing a nested struct rebuilds the enclosing type's program");
    if (p_nested == nullptr) return;
    ReregShip dst_nested;
    std::vector<std::uint8_t> img_nested = roundtrip(*p_nested, src, dst_nested);
    check(!within_schema(*p_nested, img_nested.data()), "enclosing program sees nested weight max 20");

    // re-register ship with a changed range and an added replicated field (same memory layout)
    reg_ship(50.0, true);
    const Program* p3 = replicated_program(ship_hash);
    check(p3 != nullptr && p3 != p_nested && p3->ops.size() == 3, "changed re-registration rebuilds the program with the new replicated field");
    if (p3 == nullptr) return;
    ReregShip dst3;
    std::vector<std::uint8_t> img3 = roundtrip(*p3, src, dst3);
    check(dst3.hp == 75.0f && dst3.speed == 12.5f && dst3.cargo.size() == 2, "newly replicated speed field now travels");
    check(!within_schema(*p3, img3.data()), "new range [0, 50] on hp and [0, 20] on nested weight rejects 75 and 25");
    // the immediately previous retired program still reads safely without use-after-free
    check(!within_schema(*p_nested, img_nested.data()), "retired program stays readable after one changed re-registration");

    // 1,000 changed re-registrations keep retired schema generations and retired codec programs bounded
    const std::size_t retired_programs_before = retired_program_count();
    for (int i = 0; i < 1000; ++i) {
        reg_ship(50.0 + static_cast<double>(i + 1), true);
        const Program* pi = replicated_program(ship_hash);
        check(pi != nullptr, "rebuilt program is non-null");
        if (pi == nullptr) return;
        std::vector<std::uint8_t> img;
        capture(*pi, &src, img);
        check(schema::retired_generation_count(ship_hash) == 1, "at most one retired schema generation per type");
    }
    check(retired_program_count() <= retired_programs_before + 4, "retired codec programs stay bounded across 1,000 changes");
}

JAGE_TEST(wire_format, concurrent_registrations_from_jobs_while_encoding_snapshots) {
    const auto reg_item = [](double max_mass) {
        schema::Type t = schema::declare<TsanItem>("TsanItem", 1, false, false, [](schema::Builder<TsanItem>& b) {
            b.internal();
            JAGE_FIELD(code).replicated();
            JAGE_FIELD(mass).replicated().range(0, 100);
        }, {});
        t.fields[1].max = max_mass;
        schema::register_type(std::move(t));
    };
    const auto reg_hull = [](double max_armor, bool rep_speed) {
        schema::Type t = schema::declare<TsanHull>("TsanHull", 1, true, false, [](schema::Builder<TsanHull>& b) {
            b.internal();
            JAGE_FIELD(armor).replicated().range(0, 100);
            JAGE_FIELD(speed).range(0, 50);
            JAGE_FIELD(hold).replicated();
        }, {});
        t.fields[0].max = max_armor;
        t.fields[1].replicated = rep_speed;
        schema::register_type(std::move(t));
    };

    reg_item(100.0);
    reg_hull(100.0, false);
    const schema::Type* hull_type = schema::find_type("TsanHull");
    check(hull_type != nullptr, "TsanHull registered before jobs");
    if (hull_type == nullptr) return;
    const std::uint64_t hull_hash = hull_type->hash;
    const std::uint64_t rev_before = hull_type->revision;
    const Program* p_before = replicated_program(hull_hash);
    check(p_before != nullptr && p_before->ops.size() == 2, "initial TsanHull program has 2 ops");

    TsanHull sample;
    sample.armor = 60.0f;
    sample.speed = 9.0f;
    sample.hold.resize(1);
    sample.hold[0] = TsanItem{3, 12.0f};

    const bool started_here = !jobs::started();
    if (started_here) jobs::start(4);
    jobs::Counter done;
    std::atomic<int> encoded_ok{0};
    jobs::parallel_for(jobs::ParallelForDesc{"tsan-rereg-encode", "replication", 4, 1, [&](std::size_t begin, std::size_t) {
        if (begin == 0) {
            for (int i = 0; i < 64; ++i) {
                reg_hull(100.0, false);  // identical: immediate no-op
                reg_hull(40.0 + static_cast<double>(i % 5), true);  // changed: queued on worker
            }
            return;
        }
        for (int i = 0; i < 64; ++i) {
            const Program* p = replicated_program(hull_hash);
            if (p == nullptr) continue;
            std::vector<std::uint8_t> img, dec;
            capture(*p, &sample, img);
            BitWriter w;
            encode(*p, nullptr, img.data(), w);
            std::vector<std::uint8_t> wire;
            w.copy_to(wire);
            BitReader r(wire);
            if (decode(*p, nullptr, r, dec) && within_schema(*p, dec.data())) encoded_ok.fetch_add(1, std::memory_order_relaxed);
        }
    }, &done});
    jobs::wait(done);
    if (started_here) jobs::stop();

    check(encoded_ok.load() == 3 * 64, "all concurrent snapshot encodes succeeded without racing");
    check(schema::pending_registration_count() >= 1 && hull_type->revision == rev_before, "worker change stays queued until safe point");

    // ECS structural-change flush (World::playback) applies the queued registration at the safe point
    ecs::World world;
    world.playback();
    check(schema::pending_registration_count() == 0, "safe point drains queued registrations");
    check(hull_type->revision > rev_before, "queued registration is visible after safe point");
    const Program* p_after = replicated_program(hull_hash);
    check(p_after != nullptr && p_after != p_before && p_after->ops.size() == 3, "codec rebuilt program with newly replicated field after safe point");
    if (p_after != nullptr) {
        std::vector<std::uint8_t> img, dec;
        capture(*p_after, &sample, img);
        BitWriter w;
        encode(*p_after, nullptr, img.data(), w);
        std::vector<std::uint8_t> wire;
        w.copy_to(wire);
        BitReader r(wire);
        TsanHull out;
        check(decode(*p_after, nullptr, r, dec), "post-safe-point decode succeeds");
        restore(*p_after, dec.data(), &out);
        check(out.armor == 60.0f && out.speed == 9.0f && !within_schema(*p_after, dec.data()), "new range and replicated field active after safe point");
    }
}

JAGE_TEST(wire_format, self_referencing_buffers_compute_effective_revision_in_bounded_steps) {
    struct SelfTree {
        std::int32_t value = 1;
        schema::Buffer<std::uint8_t, 1> left;
        schema::Buffer<std::uint8_t, 1> right;
    };
    const std::uint64_t hash = core::fnv1a64("SelfTree");
    const auto reg_tree = [&](double max_v) {
        schema::Type t;
        t.name = "SelfTree";
        t.hash = hash;
        t.version = 1;
        t.size = sizeof(SelfTree);
        t.align = alignof(SelfTree);
        t.is_component = true;
        t.internal = true;
        schema::Field val;
        val.name = "value";
        val.kind = schema::Kind::I32;
        val.offset = offsetof(SelfTree, value);
        val.size = sizeof(std::int32_t);
        val.count = 1;
        val.replicated = true;
        val.has_min = true;
        val.has_max = true;
        val.min = 0.0;
        val.max = max_v;
        schema::Field left;
        left.name = "left";
        left.kind = schema::Kind::Buffer;
        left.element = schema::Kind::Struct;
        left.type = hash;
        left.element_size = sizeof(SelfTree);
        left.offset = offsetof(SelfTree, left);
        left.size = sizeof(SelfTree::left);
        left.replicated = true;
        schema::Field right = left;
        right.name = "right";
        right.offset = offsetof(SelfTree, right);
        t.fields = {val, left, right};
        schema::register_type(std::move(t));
    };

    reg_tree(10.0);
    const Program* p1 = replicated_program(hash);
    check(p1 != nullptr, "self-referencing buffer type builds a codec program");
    check(last_effective_revision_visits() <= 2, "visited set bounds two self-referencing buffer fields to O(types)");

    // second lookup hits the effective-revision cache with zero type visits
    const Program* p2 = replicated_program(hash);
    check(p2 == p1 && last_effective_revision_visits() == 0, "cached effective revision avoids walking fields again");

    // changing the type invalidates the cache and rebuilds in bounded visits
    reg_tree(20.0);
    const Program* p3 = replicated_program(hash);
    check(p3 != nullptr && p3 != p1 && last_effective_revision_visits() <= 2, "schema change invalidates cached effective revision and rebuilds boundedly");
}

JAGE_TEST(wire_format, schema_safe_point_clears_coarse_float_report_pointers) {
    struct CoarsePos {
        float x = 0;
    };
    const std::uint64_t hash = core::fnv1a64("CoarsePosSafePoint");
    const auto reg = [&](double bound) {
        schema::Type t;
        t.name = "CoarsePosSafePoint";
        t.hash = hash;
        t.version = 1;
        t.size = sizeof(CoarsePos);
        t.align = alignof(CoarsePos);
        t.is_component = true;
        t.internal = true;
        schema::Field f;
        f.name = "x";
        f.kind = schema::Kind::F32;
        f.offset = offsetof(CoarsePos, x);
        f.size = sizeof(float);
        f.count = 1;
        f.replicated = true;
        f.quant.bits = 30;
        f.quant.min = -bound;
        f.quant.max = bound;
        f.quant.precision = (2.0 * bound) / static_cast<double>((std::uint64_t{1} << 30) - 1);
        t.fields = {f};
        schema::register_type(std::move(t));
    };

    reg(100000.0);
    const std::uint64_t warn_before = core::diagnostic_counts().warning;
    const Program* p1 = replicated_program(hash);
    check(p1 != nullptr, "coarse float type builds a codec program");
    check(core::diagnostic_counts().warning == warn_before + 1, "coarse float emits a warning once for the current field");
    check(coarse_float_report_count() >= 1, "coarse float field pointer is tracked before the safe point");

    // re-registering with a changed range fires on_schema_safe_point and clears coarse_floats so freed Field* addresses are never kept
    reg(120000.0);
    check(coarse_float_report_count() == 0, "schema safe point clears coarse_floats");
    const std::uint64_t warn_after_clear = core::diagnostic_counts().warning;
    const Program* p2 = replicated_program(hash);
    check(p2 != nullptr && p2 != p1, "rebuilt program reflects the changed field");
    check(core::diagnostic_counts().warning == warn_after_clear + 1, "rebuilt coarse float warns again instead of being suppressed by a stale pointer");
    check(coarse_float_report_count() == 1, "coarse_floats holds only the live generation's field");
}
