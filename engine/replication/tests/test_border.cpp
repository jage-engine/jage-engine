#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

// Further inputs beside the helm: each press is counted on the ship in its own four bits.
struct BorderPedalA {
    jage::replication::InputPress press{};
};
struct BorderPedalB {
    jage::replication::InputPress press{};
};
struct BorderPedalC {
    jage::replication::InputPress press{};
};
struct BorderPedalD {
    jage::replication::InputPress press{};
};
struct BorderPedalE {
    jage::replication::InputPress press{};
};
// Inputs of 180 bytes that change whole every tick.
struct BorderRow {
    jage::schema::Vec3 a{}, b{}, c{}, d{}, e{};
};
struct BorderOarA {
    BorderRow p{}, q{}, r{};
};
struct BorderOarB {
    BorderRow p{}, q{}, r{};
};
struct BorderOarC {
    BorderRow p{}, q{}, r{};
};
struct BorderNotice {
    std::uint32_t n = 0;
};
JAGE_SCHEMA_TRAITS(BorderPedalA);
JAGE_SCHEMA_TRAITS(BorderPedalB);
JAGE_SCHEMA_TRAITS(BorderPedalC);
JAGE_SCHEMA_TRAITS(BorderPedalD);
JAGE_SCHEMA_TRAITS(BorderPedalE);
JAGE_SCHEMA_TRAITS(BorderRow);
JAGE_SCHEMA_TRAITS(BorderOarA);
JAGE_SCHEMA_TRAITS(BorderOarB);
JAGE_SCHEMA_TRAITS(BorderOarC);
JAGE_SCHEMA_TRAITS(BorderNotice);
JAGE_COMPONENT_IMPL(BorderPedalA, 1) {
    b.internal();
    JAGE_FIELD(press);
}
JAGE_COMPONENT_IMPL(BorderPedalB, 1) {
    b.internal();
    JAGE_FIELD(press);
}
JAGE_COMPONENT_IMPL(BorderPedalC, 1) {
    b.internal();
    JAGE_FIELD(press);
}
JAGE_COMPONENT_IMPL(BorderPedalD, 1) {
    b.internal();
    JAGE_FIELD(press);
}
JAGE_COMPONENT_IMPL(BorderPedalE, 1) {
    b.internal();
    JAGE_FIELD(press);
}
JAGE_STRUCT_IMPL(BorderRow, 1) {
    JAGE_FIELD(a);
    JAGE_FIELD(b);
    JAGE_FIELD(c);
    JAGE_FIELD(d);
    JAGE_FIELD(e);
}
JAGE_COMPONENT_IMPL(BorderOarA, 1) {
    b.internal();
    JAGE_FIELD(p);
    JAGE_FIELD(q);
    JAGE_FIELD(r);
}
JAGE_COMPONENT_IMPL(BorderOarB, 1) {
    b.internal();
    JAGE_FIELD(p);
    JAGE_FIELD(q);
    JAGE_FIELD(r);
}
JAGE_COMPONENT_IMPL(BorderOarC, 1) {
    b.internal();
    JAGE_FIELD(p);
    JAGE_FIELD(q);
    JAGE_FIELD(r);
}
JAGE_EVENT_IMPL(BorderNotice, 1) {
    b.internal();
    b.route(jage::schema::EventRoute::ServerToClients);
    JAGE_FIELD(n);
}

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

constexpr float kSpeed = 6, kLeap = 5, kFall = 10;  // m/s, m/s, m/s^2
constexpr double kFps = 90;

std::uint64_t body_type() { return core::fnv1a64("border.body") & ~(std::uint64_t{1} << 63); }

// One border and the record that goes over it.
struct Crossing {
    float border = 1e9f;
    bool crossed = false;
    std::int64_t at = 0;
    NetTick tick{};
    scene::Transform pose{};
    SeaShip ship{};
};
// What the border run is about: the player's stick and presses, and the way from zone to zone.
struct Course {
    float x = 1, z = 0;                    // the stick
    std::uint32_t press = 0;
    bool pedals = false;                   // the body takes five more inputs
    std::array<std::uint32_t, 5> pedal{};  // their presses
    std::uint32_t oars = 0;                // the body takes three heavy inputs, so many ticks of them in a packet
    std::uint32_t stroke = 0;              // the oars' ticks
    bool rests = false;                    // stick and oars let go
    float speed = kSpeed;
    bool keeps_out = false;                // the second zone never makes the body
    std::int64_t now = 0;
    std::array<Crossing, 2> over;          // from the first zone to the second, from there to the third
};

struct Zone {
    Session* session = nullptr;
    Course* course = nullptr;
    std::size_t index = 0;
    std::unique_ptr<ecs::Query> bodies, helms, connections, treads, pedals, rows, oars;
    std::vector<std::int32_t> crewed;
};

template <typename T> void tread(ecs::ChunkView& v, std::uint32_t shift) {
    const std::span<SeaShip> ships = v.get<SeaShip>();
    const std::span<const T> pedals = v.get_read<T>();
    for (std::uint32_t i = 0; i < v.count; ++i)
        if (v.enabled(i)) ships[i].shots += pedals[i].press.count << shift;
}
template <typename T> void press(ecs::ChunkView& v, std::uint32_t& count) {
    for (T& p : v.get<T>()) p.press.count = std::exchange(count, 0u);
}

// Every tick's stroke moves the body another way, its first and its last field alike.
template <typename T> void row(ecs::ChunkView& v, float weight) {
    const std::span<scene::Transform> poses = v.get<scene::Transform>();
    const std::span<const T> oars = v.get_read<T>();
    for (std::uint32_t i = 0; i < v.count; ++i)
        if (v.enabled(i)) poses[i].position.z += (oars[i].p.a.x + oars[i].r.e.z) * weight;
}
template <typename T> void pull(ecs::ChunkView& v, std::uint32_t stroke, std::uint32_t k) {
    const auto at = [stroke](std::uint32_t n) { return stroke == 0 ? 0.0f : static_cast<float>((stroke * 7 + n * 5) % 31) * 0.01f - 0.13f; };
    for (T& oar : v.get<T>())
        for (BorderRow* r : {&oar.p, &oar.q, &oar.r})
            for (schema::Vec3* f : {&r->a, &r->b, &r->c, &r->d, &r->e}) {
                *f = {at(k), at(k + 1), at(k + 2)};
                k += 3;
            }
}

// Both sides, in the Predicted group: the stick moves the body over the ground, a press makes it leap.
void walk(ecs::World&, const sim::Tick& tick, void* user) {
    const float dt = static_cast<float>(tick.dt), speed = static_cast<Zone*>(user)->course->speed;
    static_cast<Zone*>(user)->bodies->each_chunk([&](ecs::ChunkView& v) {
        const std::span<scene::Transform> poses = v.get<scene::Transform>();
        const std::span<SeaShip> ships = v.get<SeaShip>();
        const std::span<const SeaHelm> helms = v.get_read<SeaHelm>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            schema::Vec3& p = poses[i].position;
            float& rise = ships[i].speed;
            p.x += helms[i].throttle * speed * dt;
            p.z += helms[i].turn * speed * dt;
            if (helms[i].fire.count != 0 && p.y <= 0) {
                rise = kLeap;
                ++ships[i].shots;
            }
            if (p.y <= 0 && rise <= 0) continue;
            rise -= kFall * dt;
            p.y += rise * dt;
            if (p.y <= 0) p.y = rise = 0;
        }
    });
    if (const auto& treads = static_cast<Zone*>(user)->treads)
        treads->each_chunk([](ecs::ChunkView& v) {
            tread<BorderPedalA>(v, 0);
            tread<BorderPedalB>(v, 4);
            tread<BorderPedalC>(v, 8);
            tread<BorderPedalD>(v, 12);
            tread<BorderPedalE>(v, 16);
        });
    if (const auto& rows = static_cast<Zone*>(user)->rows)
        rows->each_chunk([](ecs::ChunkView& v) {
            row<BorderOarA>(v, 1);
            row<BorderOarB>(v, 0.5f);
            row<BorderOarC>(v, 0.25f);
        });
}

void play(ecs::World&, const sim::Tick&, void* user) {
    Zone& zone = *static_cast<Zone*>(user);
    Course& c = *zone.course;
    zone.helms->each_chunk([&](ecs::ChunkView& v) {
        for (SeaHelm& h : v.get<SeaHelm>()) {
            h.throttle = c.x;
            h.turn = c.z;
            h.fire.count = std::exchange(c.press, 0u);
        }
    });
    if (zone.pedals != nullptr)
        zone.pedals->each_chunk([&](ecs::ChunkView& v) {
            press<BorderPedalA>(v, c.pedal[0]);
            press<BorderPedalB>(v, c.pedal[1]);
            press<BorderPedalC>(v, c.pedal[2]);
            press<BorderPedalD>(v, c.pedal[3]);
            press<BorderPedalE>(v, c.pedal[4]);
        });
    if (zone.oars == nullptr) return;
    const std::uint32_t stroke = c.rests ? 0 : ++c.stroke;
    zone.oars->each_chunk([&](ecs::ChunkView& v) {
        pull<BorderOarA>(v, stroke, 0);
        pull<BorderOarB>(v, stroke, 1);
        pull<BorderOarC>(v, stroke, 2);
    });
}

// A zone: a body per connection, behind a border the record's; over its own border it captures the body and keeps it out of play.
void serve(ecs::World& w, const sim::Tick&, void* user) {
    Zone& zone = *static_cast<Zone*>(user);
    Course& c = *zone.course;
    ServerReplication& server = *zone.session->server();
    std::vector<std::pair<ecs::Entity, std::int32_t>> fresh;
    zone.connections->each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const std::int32_t id = v.get_read<NetConnectionId>()[i].value;
            if (v.get_read<NetConnection>()[i].state == NetLinkState::Connected && std::find(zone.crewed.begin(), zone.crewed.end(), id) == zone.crewed.end()) fresh.emplace_back(v.entities()[i], id);
        }
    });
    for (const auto& [connection, id] : fresh) {
        zone.crewed.push_back(id);
        w.add(connection, ecs::type_id<NetInGame>());
        const Crossing* from = zone.index > 0 ? &c.over[zone.index - 1] : nullptr;
        if (from != nullptr && (c.keeps_out || !from->crossed)) continue;
        const ecs::Entity body = server.spawn(body_type(), id);
        if (from == nullptr) continue;
        *w.get<scene::Transform>(body) = from->pose;
        *w.get<SeaShip>(body) = from->ship;
        w.add(body, ecs::type_id<NetAwaitsCommand>());
    }
    if (zone.index >= c.over.size() || c.over[zone.index].crossed) return;
    Crossing& next = c.over[zone.index];
    ecs::Entity over{};
    zone.bodies->each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.enabled(i) && v.get_read<scene::Transform>()[i].position.x >= next.border) over = v.entities()[i];
    });
    if (!over.valid()) return;
    next.crossed = true;
    next.at = c.now;
    next.tick = server.tick();
    next.pose = *w.get_read<scene::Transform>(over);
    next.ship = *w.get_read<SeaShip>(over);
    w.set_enabled(over, false);
    server.hold(over, true, true);
}

void install(std::vector<std::unique_ptr<Zone>>& zones, Session& session, Course& course, std::size_t index) {
    ecs::World& w = session.world();
    const ecs::TypeId pedals[] = {ecs::type_id<BorderPedalA>(), ecs::type_id<BorderPedalB>(), ecs::type_id<BorderPedalC>(), ecs::type_id<BorderPedalD>(), ecs::type_id<BorderPedalE>()};
    const ecs::TypeId oars[] = {ecs::type_id<BorderOarA>(), ecs::type_id<BorderOarB>(), ecs::type_id<BorderOarC>()};
    if (!register_input(ecs::type_id<SeaHelm>())) return;
    for (const ecs::TypeId t : pedals)
        if (!register_input(t)) return;
    for (const ecs::TypeId t : oars)
        if (!register_input(t)) return;
    auto z = std::make_unique<Zone>();
    z->session = &session;
    z->course = &course;
    z->index = index;
    const ecs::TypeId pose = ecs::type_id<scene::Transform>(), helm = ecs::type_id<SeaHelm>();
    z->bodies = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{pose, ecs::type_id<SeaShip>(), helm, ecs::type_id<Simulated>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    z->helms = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{helm, ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    z->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    if (course.pedals) {
        std::vector<ecs::TypeId> treads(std::begin(pedals), std::end(pedals)), own = treads;
        treads.push_back(ecs::type_id<SeaShip>());
        treads.push_back(ecs::type_id<Simulated>());
        own.push_back(ecs::type_id<NetOwnedLocally>());
        z->treads = std::make_unique<ecs::Query>(w, ecs::QueryDesc{std::move(treads), {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        z->pedals = std::make_unique<ecs::Query>(w, ecs::QueryDesc{std::move(own), {}, {}, {}, false});
    }
    if (course.oars != 0) {
        std::vector<ecs::TypeId> rows(std::begin(oars), std::end(oars)), own = rows;
        rows.push_back(pose);
        rows.push_back(ecs::type_id<Simulated>());
        own.push_back(ecs::type_id<NetOwnedLocally>());
        z->rows = std::make_unique<ecs::Query>(w, ecs::QueryDesc{std::move(rows), {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        z->oars = std::make_unique<ecs::Query>(w, ecs::QueryDesc{std::move(own), {}, {}, {}, false});
    }
    const auto add = [&](std::string_view name, sim::Group group, void (*fn)(ecs::World&, const sim::Tick&, void*)) {
        sim::System s;
        s.name = name;
        s.subsystem = "net";
        s.group = group;
        s.main = fn;
        s.user = z.get();
        (void)session.simulation().add(std::move(s));
    };
    add("border.walk", sim::Group::Predicted, &walk);
    const ecs::Entity prefab = w.create<scene::Transform, SeaShip, SeaHelm, NetAutoCommandTarget, NetOwner>();
    if (course.pedals)
        for (const ecs::TypeId t : pedals) w.add(prefab, t);
    if (course.oars != 0)
        for (const ecs::TypeId t : oars) w.add(prefab, t);
    const GhostConfig config{.name = "border.body", .mode = NetGhostMode::OwnerPredicted};
    if (ServerReplication* s = session.server()) {
        (void)s->register_prefab(prefab, config);
        add("border.serve", sim::Group::Simulation, &serve);
    } else if (ClientReplication* c = session.client()) {
        (void)c->register_prefab(prefab, config);
        add("border.play", sim::Group::Input, &play);
        w.add(c->connection(), ecs::type_id<NetInGame>());
    }
    zones.push_back(std::move(z));
}

// Zones in a row and a player `rtt_ms` away from each on one clock; a grant leaves its zone 30 ms after the crossing.
struct Rig {
    Course course;
    std::vector<std::unique_ptr<Zone>> zones;
    double frames = 0, one_way;
    double loss = 0, jitter_ms = 0;        // of the links made from now on
    LocalHost first, second;
    std::unique_ptr<LocalHost> third;
    std::unique_ptr<Session> occupant, client;
    double way_max = 0, way_min = 1e9, rise_max = 0;  // the drawn way of a frame in parts of the speed's
    std::size_t packet_max = 0;                                      // the largest command packet, in bytes
    schema::Vec3 last{};
    bool drawn = false;
    const LocalHost* standing = nullptr;  // the zone whose process takes no step

    LocalHostOptions zone(std::size_t index, std::uint32_t slots) {
        LocalHostOptions o;
        o.clients = 0;
        o.max_clients = slots;
        o.clock = [this] { return course.now; };
        o.setup = [this, index](Session& s) { install(zones, s, course, index); };
        return o;
    }
    Rig(double rtt_ms, std::uint32_t slots, double stand_in_seconds, bool pedals = false, std::uint32_t oars = 0, float speed = kSpeed)
        : course(with(pedals, oars, speed)), one_way(rtt_ms / 2), first(zone(0, 0)), second(zone(1, slots)) {
        client = join(first, 1, stand_in_seconds);
        install(zones, *client, course, 0);
    }
    static Course with(bool pedals, std::uint32_t oars, float speed) {
        Course c;
        c.pedals = pedals;
        c.oars = oars;
        c.speed = speed;
        return c;
    }
    [[nodiscard]] net::SimProfile way() const {
        net::SimProfile p;
        p.latency_ms = one_way;
        p.jitter_ms = jitter_ms;
        p.loss = loss;
        return p;
    }
    static auto token(std::uint64_t player) {
        const net::Address server = net::Address::local(1);
        return local_token(player, std::span<const net::Address>(&server, 1));
    }
    std::unique_ptr<Session> join(LocalHost& host, std::uint64_t player, double stand_in_seconds) {
        SessionOptions o;
        o.role = NetRole::Client;
        o.name = "player " + std::to_string(player);
        o.clock = [this] { return course.now; };
        o.client.stand_in_seconds = stand_in_seconds;
        if (course.oars != 0) o.client.input_redundancy = course.oars;
        auto s = std::make_unique<Session>(std::move(o));
        check(s->connect_simulated(token(player), std::make_unique<net::LoopbackLink>(host.hub(), 1000 + player), way(), way(), player, net::Address::local(1)), "the player connects");
        return s;
    }
    void frame() {
        frames += 1;
        course.now = static_cast<std::int64_t>(frames * 1e9 / kFps);
        if (standing != &first) first.update(course.now);
        if (standing != &second) second.update(course.now);
        if (third != nullptr) third->update(course.now);
        if (occupant != nullptr) occupant->update(course.now);
        client->update(course.now);
        packet_max = std::max(packet_max, client->client()->last_commands().size());
        const ecs::Entity e = body();
        const scene::Transform* t = e.valid() ? client->world().get_read<scene::Transform>(e) : nullptr;
        if (t == nullptr) { drawn = false; return; }
        const schema::Vec3 p = t->position;
        if (drawn) {
            const double part = std::hypot(static_cast<double>(p.x - last.x), static_cast<double>(p.z - last.z)) * kFps / static_cast<double>(course.speed);
            way_max = std::max(way_max, part);
            way_min = std::min(way_min, part);
            rise_max = std::max(rise_max, std::fabs(static_cast<double>(p.y - last.y)) * kFps / static_cast<double>(kLeap));
        }
        last = p;
        drawn = true;
    }
    void run(double seconds) {
        for (double n = std::round(seconds * kFps); n > 0; n -= 1) frame();
    }
    // A zone stands or runs again, and its packets say so.
    void stand(LocalHost& host, bool on) {
        host.server().transport_server()->set_away(on);
        standing = on ? &host : nullptr;
    }
    // The steps the player takes in two seconds beside a zone that stands, from the first half second on.
    std::uint64_t steps_beside(LocalHost& host) {
        stand(host, true);
        run(0.5);
        const std::uint64_t before = client->steps();
        run(2);
        return client->steps() - before;
    }
    [[nodiscard]] bool waits() { return client->world().has<NetServerStanding>(client->client()->connection()); }
    // The player's drawn body: the stand-in or the ghost, in every frame one of them.
    ecs::Entity body() { return only(client->world(), ecs::type_id<NetOwnedLocally>()); }
    // The ticks the player's count is ahead of the zone's.
    [[nodiscard]] int ahead(LocalHost& host) const { return static_cast<int>(client->client()->predicted_tick().value - host.server().server()->tick().value); }
    // The player lets go, and both sides come to stand: the zone when its count reaches the player's, which a gap put ahead by its length.
    void halt(LocalHost& host) {
        course.x = course.z = 0;
        course.rests = true;
        run(1);
        const std::uint32_t stood = client->client()->predicted_tick().value;
        for (int i = 0; i < 900 && host.server().server()->tick().value < stood; ++i) frame();
        check(host.server().server()->tick().value >= stood, "the zone reaches the tick the player stood at");
        run(0.5);
    }
    [[nodiscard]] bool connected() {
        const NetConnection* c = client->world().get_read<NetConnection>(client->client()->connection());
        return c != nullptr && c->state == NetLinkState::Connected;
    }
    ecs::Entity stand_in() { return only(client->world(), ecs::type_id<NetStandIn>()); }
    static ecs::Entity only(ecs::World& w, ecs::TypeId kind) {
        ecs::Entity e{};
        ecs::Query q(w, ecs::QueryDesc{{kind, ecs::type_id<SeaShip>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) e = v.entities()[0]; });
        return e;
    }
    [[nodiscard]] const ClientStats& stats() { return client->client()->stats(); }
    NetSwitch state() {
        const NetSwitch* s = client->world().get_read<NetSwitch>(client->client()->connection());
        return s != nullptr ? *s : NetSwitch{};
    }
    // On to a border `metres` ahead of the drawn body, until zone `k` has captured it.
    void reach(std::size_t k, float metres) {
        check(body().valid(), "the zone's body is the player's");
        Crossing& c = course.over[k];
        c.border = client->world().get_read<scene::Transform>(body())->position.x + metres;
        way_max = rise_max = 0;
        way_min = 1e9;
        for (int i = 0; i < 900 && !c.crossed; ++i) frame();
        check(c.crossed, "the body crosses the border");
        corrections_at = stats().corrections;
    }
    // Until a grant that leaves zone `k` so many milliseconds after the crossing is with the player.
    void wait(std::size_t k, double ms) {
        const auto grant = course.over[k].at + static_cast<std::int64_t>((ms + one_way) * 1e6);
        while (course.now < grant) frame();
        check(stats().corrections == corrections_at, "the state the body waits in on its old zone corrects nothing");
    }
    void take(std::size_t k, LocalHost& next, bool named = true) {
        std::string error;
        const bool switched = client->switch_simulated(token(2 + k), std::make_unique<net::LoopbackLink>(next.hub(), 1077 + k), way(), way(), 7 + k, net::Address::local(1), error,
                                                       named ? course.over[k].tick : NetTick{});
        check(switched && state().phase == NetSwitchPhase::Waiting && stand_in().valid(), "the player switches: " + error);
    }
    void cross() {
        run(6);
        reach(0, 1);
        wait(0, 30);
        take(0, second);
    }
    void arrive(std::uint64_t switches = 1) {
        for (int i = 0; i < 900 && stats().switches < switches; ++i) frame();
        check(stats().switches == switches && state().phase == NetSwitchPhase::Arrived && !stand_in().valid(), "the next zone's body took over");
    }
    std::uint64_t corrections_at = 0;
    // The body as a zone has it.
    static scene::Transform at(LocalHost& host) {
        const ecs::Entity e = only(host.server().world(), ecs::type_id<SeaHelm>());
        check(e.valid(), "the zone has the body");
        return e.valid() ? *host.server().world().get_read<scene::Transform>(e) : scene::Transform{};
    }
    static std::uint32_t shots(LocalHost& host) {
        const ecs::Entity e = only(host.server().world(), ecs::type_id<SeaHelm>());
        return e.valid() ? host.server().world().get_read<SeaShip>(e)->shots : 0;
    }
    scene::Transform simulated() {
        const ecs::Entity e = body();
        scene::Transform t = *client->world().get_read<scene::Transform>(e);
        (void)client->client()->simulated_pose(e, t);
        return t;
    }
};

double apart(const schema::Vec3& a, const schema::Vec3& b) {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y), static_cast<double>(a.z - b.z));
}

}  // namespace

// Straight over the border at 6 m/s, 80 and 150 ms from both zones: every frame draws the body on at its speed, the next zone takes the
// kept commands and corrects nothing after its body's arrival.
JAGE_TEST(border, a_body_walks_over_at_its_speed_in_every_frame) {
    for (const double rtt : {80.0, 150.0}) {
        Rig r(rtt, 0, 30);
        r.cross();
        for (int i = 0; i < 900 && r.stats().switches == 0; ++i) r.frame();
        const std::uint64_t corrections = r.stats().corrections;
        const double gap = r.stats().switch_ms;
        r.run(6);
        std::printf("    %.0f ms: %.0f ms without a zone, a frame's way %.3f to %.3f of the speed's, %llu corrections after the arrival, slack %.2f\n", rtt, gap, r.way_min, r.way_max,
                    static_cast<unsigned long long>(r.stats().corrections - corrections), r.stats().command_slack);
        check(r.stats().switches == 1 && r.state().phase == NetSwitchPhase::Arrived && !r.stand_in().valid(), "the next zone's body took over");
        check(r.way_min > 0.9 && r.way_max < 1.1, "the drawn speed stays within ten percent in every frame");
        check(r.stats().corrections == corrections, "both sides run the same steps from the arrival on");
    }
}

// A turn and a leap between the zones: both arrive, once, where the player made them.
JAGE_TEST(border, a_turn_and_a_leap_between_the_zones_arrive) {
    for (const double rtt : {80.0, 150.0}) {
        Rig r(rtt, 0, 30);
        r.cross();
        r.run(0.03);
        r.course.x = 0;
        r.course.z = 1;
        r.run(0.05);
        r.course.press = 1;
        const float turned = r.last.x;
        const bool between = r.stats().switches == 0;
        for (int i = 0; i < 900 && r.stats().switches == 0; ++i) r.frame();
        const std::uint64_t corrections = r.stats().corrections;
        r.run(3);
        const double fastest = r.way_max, rise = r.rise_max;
        r.course.z = 0;
        r.run(2);
        const ecs::Entity there = Rig::only(r.second.server().world(), ecs::type_id<SeaHelm>());
        check(there.valid(), "the next zone has the body");
        if (!there.valid()) continue;
        const scene::Transform at = *r.second.server().world().get_read<scene::Transform>(there);
        const std::uint32_t leaps = r.second.server().world().get_read<SeaShip>(there)->shots;
        std::printf("    %.0f ms: turned at x %.2f, the zone has x %.2f z %.2f and %u leaps, %.5f m apart, a frame's way at most %.3f, its rise %.3f of the leap's\n", rtt, static_cast<double>(turned),
                    static_cast<double>(at.position.x), static_cast<double>(at.position.z), leaps, apart(at.position, r.simulated().position), fastest, rise);
        check(between, "the turn and the leap fall between the zones");
        check(leaps == 1 && at.position.z > 10 && std::fabs(at.position.x - turned) < 0.5f, "the zone's body turned where the player did and leapt once");
        check(apart(at.position, r.simulated().position) < 0.001 && r.stats().corrections == corrections, "both sides have it at one place without a correction");
        check(fastest < 1.1 && rise < 1.1, "no frame moves the body faster than it goes");
    }
}

// A full next zone refuses: the body fades to where the first one has it and stays there until the stand-in's time ends.
JAGE_TEST(border, a_refused_player_stands_where_the_first_zone_has_the_body) {
    Rig r(80, 1, 4);
    r.occupant = r.join(r.second, 5, 30);
    install(r.zones, *r.occupant, r.course, 0);
    r.cross();
    for (int i = 0; i < 900 && r.state().phase == NetSwitchPhase::Waiting; ++i) r.frame();
    check(r.state().phase == NetSwitchPhase::Failed && r.stand_in().valid(), "the refusal is told, the stand-in stays");
    const double before = apart(r.last, r.course.over[0].pose.position);
    std::uint32_t back = 0;
    for (int i = 0; i < 135 && r.stand_in().valid(); ++i) {
        const double far = apart(r.last, r.course.over[0].pose.position);
        r.frame();
        if (apart(r.last, r.course.over[0].pose.position) > std::max(far, 0.001) + 1e-6) ++back;
    }
    std::printf("    %.3f m past the border's record at the refusal, %.5f m a second and a half after it\n", before, apart(r.last, r.course.over[0].pose.position));
    check(before > 0.5 && before < 2, "the refused body was on its way");
    check(back == 0 && apart(r.last, r.course.over[0].pose.position) < 0.001, "it goes back once, faded, and stands");
    for (int i = 0; i < 900 && r.stand_in().valid(); ++i) r.frame();
    check(!r.stand_in().valid() && r.state().phase == NetSwitchPhase::TimedOut && r.state().seconds >= 4, "the end of the wait is told");
}

// The first zone stands when its player goes over: the switch ends his wait and his body walks on from where it was held. The next zone's own
// standstill holds him again, before his count is the usual one, and nothing of either wait is played fast.
JAGE_TEST(border, a_switch_leaves_a_zone_that_stands_and_waits_with_the_next) {
    Rig r(80, 0, 30);
    r.run(6);
    r.reach(0, 1);
    r.wait(0, 30);
    const std::uint64_t held = r.steps_beside(r.first);
    check(held <= 1 && r.waits(), "the player waits with the zone he leaves: " + std::to_string(held) + " steps");
    r.way_max = 0;
    r.way_min = 1e9;
    r.take(0, r.second);
    check(!r.waits(), "the switch ends the wait");
    r.arrive();
    r.run(0.5);
    std::printf("    a frame's way %.3f to %.3f of the speed's from the switch on, %llu ticks skipped\n", r.way_min, r.way_max, static_cast<unsigned long long>(r.stats().skipped_ticks));
    check(r.way_min > 0.9 && r.way_max < 1.1 && r.stats().skipped_ticks == 0, "his body walks on at its speed while the zone he left stands");
    const std::uint64_t again = r.steps_beside(r.second);
    check(again <= 1 && r.waits(), "he waits with the next zone: " + std::to_string(again) + " steps");
    const schema::Vec3 stood = r.last;
    const std::uint64_t before = r.client->steps();
    r.stand(r.second, false);
    r.run(3);
    const std::uint64_t steps = r.client->steps() - before;
    check(!r.waits() && r.connected() && apart(stood, r.last) > 2 * static_cast<double>(kSpeed), "and walks on when it runs again");
    check(steps <= 3 * 30 + 8 && r.stats().skipped_ticks == 0, "no step of the wait is played fast: " + std::to_string(steps) + " in 3 s");
    r.halt(r.second);
    check(apart(Rig::at(r.second).position, r.simulated().position) < 0.001, "both sides have him at one place");
}

// Two zones whose steps stand years apart, either one ahead: between them the player's world counts on at the old zone's step, and the next
// zone's first snapshot sets its step, once.
JAGE_TEST(border, a_switch_between_zones_of_different_steps_counts_on_until_the_next_one_answers) {
    for (const bool next_ahead : {true, false}) {
        Rig r(80, 0, 30);
        sim::Simulation& ahead = (next_ahead ? r.second : r.first).server().simulation();
        sim::TimeState years = ahead.state();
        years.step = (std::uint64_t{1} << 33) + 77'760'000;  // its ticks are the low 32 bits
        std::string error;
        check(ahead.restore(years, error), "a zone has run for years: " + error);
        std::vector<std::uint64_t> counted;
        sim::System s;
        s.name = "border.counted";
        s.subsystem = "net";
        s.group = sim::Group::Simulation;
        s.main = [](ecs::World&, const sim::Tick& tick, void* user) { static_cast<std::vector<std::uint64_t>*>(user)->push_back(tick.step); };
        s.user = &counted;
        check(r.client->simulation().add(std::move(s)) != sim::kNoSystem, "the player's steps are counted");
        r.cross();
        const std::size_t left = counted.size();
        const std::int64_t from = r.course.now;
        r.arrive();
        r.run(1);
        std::size_t jumps = 0, first = 0;
        for (std::size_t i = std::max<std::size_t>(left, 1); i < counted.size(); ++i) {
            const std::int64_t by = static_cast<std::int64_t>(counted[i] - counted[i - 1]);
            if (by >= 1 && by <= 3) continue;
            if (jumps++ == 0) first = i;
        }
        const double due = static_cast<double>(r.course.now - from) * 30 / 1e9;  // by the course's own clock
        const std::size_t steps = counted.size() - left;
        const std::int64_t lead = counted.empty() ? -1 : static_cast<std::int64_t>(counted.back() - r.second.server().simulation().step());
        std::printf("    the next zone %s: %zu steps of %.1f due, %zu of them before the one jump of %zu, then %lld ahead of the zone\n", next_ahead ? "ahead" : "behind", steps, due,
                    first - std::min(first, left), jumps, static_cast<long long>(lead));
        check(jumps == 1 && first > left + 2, "the step goes on between the zones and is set once: " + std::to_string(jumps) + " jumps");
        check(std::fabs(static_cast<double>(steps) - due) <= 6, "and never stands");
        check(lead >= 0 && lead <= 30, "it is the next zone's then, less than a second ahead: " + std::to_string(lead));
    }
}

// A next zone without a body: the stand-in runs as far as its kept commands, stands, and goes after its time, told to the game.
JAGE_TEST(border, a_stand_in_no_body_follows_stops_and_its_end_is_told) {
    Rig r(80, 0, 4);
    r.course.keeps_out = true;
    r.cross();
    r.run(2.8);
    const schema::Vec3 stopped = r.last;
    r.run(0.5);
    std::printf("    ran on %.2f m past its record, then stood\n", apart(stopped, r.course.over[0].pose.position));
    check(r.stand_in().valid() && apart(stopped, r.last) == 0 && apart(stopped, r.course.over[0].pose.position) < 64 * 6.0 / 30 + 0.01, "it stands once as many commands are kept as one correction replays");
    for (int i = 0; i < 900 && r.stand_in().valid(); ++i) r.frame();
    check(!r.stand_in().valid() && r.state().phase == NetSwitchPhase::TimedOut && r.stats().switches == 0, "the stand-in goes, and the game reads that it did");
}

// A grant slower than one correction replays: nothing the player did on the way runs in the next zone, what the player does there does.
JAGE_TEST(border, a_slow_grant_takes_no_old_command_along) {
    for (const double ticks : {100.0, 200.0}) {
        Rig r(80, 0, 30);
        r.run(6);
        r.reach(0, 1);
        r.wait(0, ticks * 500 / 30);
        r.course.press = 1;
        r.wait(0, ticks * 1000 / 30);
        r.take(0, r.second);
        check(!r.client->world().has<Simulated>(r.stand_in()), "the stand-in stands");
        r.course.x = 0;
        r.arrive();
        r.run(1);
        const schema::Vec3 record = r.course.over[0].pose.position;
        const double off = apart(Rig::at(r.second).position, record);
        const std::uint32_t old_leaps = Rig::shots(r.second);
        r.course.z = 1;
        r.course.press = 1;
        r.run(1);
        const float gone = Rig::at(r.second).position.z - record.z;
        r.course.z = 0;
        r.run(1);
        std::printf("    %.0f ticks: %.4f m off the record a second after the arrival, %u leaps; then %.2f m in a second, %u leaps, %.5f m apart\n", ticks, off, old_leaps, static_cast<double>(gone),
                    Rig::shots(r.second), apart(Rig::at(r.second).position, r.simulated().position));
        check(off < 0.001 && old_leaps == 0, "no command and no press from before the switch reaches the next zone's body");
        check(gone > 4 && Rig::shots(r.second) == 1, "the player's input moves it at once");
        check(apart(Rig::at(r.second).position, r.simulated().position) < 0.001, "both sides have it at one place");
    }
}

// A game that names no tick: the stand-in stands, the next zone's body stands as it came until the first command it gets.
JAGE_TEST(border, a_switch_without_a_tick_stands_and_starts_with_the_first_command) {
    Rig r(80, 0, 30);
    r.run(6);
    r.reach(0, 1);
    r.wait(0, 30);
    r.take(0, r.second, false);
    const schema::Vec3 stood = r.last;
    r.course.press = 1;
    double moved = 0;
    for (int i = 0; i < 900 && r.stats().switches == 0; ++i) {
        r.frame();
        if (r.stats().switches == 0) moved = std::max(moved, apart(stood, r.last));
    }
    check(moved == 0 && r.stats().switches == 1, "the stand-in stands until the next zone's body is there");
    r.run(3);
    r.course.x = 0;
    r.run(1);
    std::printf("    %.2f m past the record, %u leaps, %.5f m apart\n", static_cast<double>(Rig::at(r.second).position.x - r.course.over[0].pose.position.x), Rig::shots(r.second),
                apart(Rig::at(r.second).position, r.simulated().position));
    check(Rig::at(r.second).position.x - r.course.over[0].pose.position.x > 15 && Rig::shots(r.second) == 0, "it goes on with the live input, the press between the zones is gone");
    check(apart(Rig::at(r.second).position, r.simulated().position) < 0.001, "both sides have it at one place");
}

// What the next zone changes on a resting body before the tick of its first command: the player sees it, though nothing follows it. On a
// short way the zone knows the change as received before that tick and sends it no more.
JAGE_TEST(border, a_change_right_after_the_arrival_reaches_the_player) {
    for (const double rtt : {2.0, 20.0, 40.0, 80.0})
        for (const int frames : {0, 1, 2, 3, 5, 45}) {
            Rig r(rtt, 0, 30);
            r.run(2);
            r.course.x = 0;
            r.run(1);
            r.reach(0, -1);
            r.wait(0, 30);
            r.take(0, r.second);
            r.arrive();
            for (int i = 0; i < frames; ++i) r.frame();
            const std::uint64_t corrections = r.stats().corrections;
            const ecs::Entity there = Rig::only(r.second.server().world(), ecs::type_id<SeaHelm>());
            check(there.valid(), "the next zone has the body");
            if (!there.valid()) continue;
            r.second.server().world().get<SeaShip>(there)->shots += 5;
            r.run(2);
            const SeaShip* seen = r.body().valid() ? r.client->world().get_read<SeaShip>(r.body()) : nullptr;
            const std::string when = std::to_string(static_cast<int>(rtt)) + " ms, changed " + std::to_string(frames) + " frames after the arrival: ";
            check(seen != nullptr && seen->shots == 5 && Rig::shots(r.second) == 5, when + "the player sees " + std::to_string(seen != nullptr ? seen->shots : 0) + " of 5");
            check(r.stats().corrections == corrections + 1, when + std::to_string(r.stats().corrections - corrections) + " corrections, not one");
        }
}

// The next border comes while the count still runs down from the first gap.
JAGE_TEST(border, a_second_border_soon_after_the_first) {
    Rig r(80, 0, 30);
    r.third = std::make_unique<LocalHost>(r.zone(2, 0));
    r.cross();
    r.arrive();
    r.reach(1, 2);
    r.wait(1, 30);
    r.take(1, *r.third);
    r.arrive(2);
    const std::uint64_t corrections = r.stats().corrections;
    r.run(4);
    const double slowest = r.way_min, fastest = r.way_max;
    r.halt(*r.third);
    std::printf("    a frame's way %.3f to %.3f of the speed's, %.5f m apart\n", slowest, fastest, apart(Rig::at(*r.third).position, r.simulated().position));
    check(slowest > 0.9 && fastest < 1.1 && r.stats().corrections == corrections, "the drawn speed stays over the second border");
    check(apart(Rig::at(*r.third).position, r.simulated().position) < 0.001, "both sides have it at one place");
}

// A tenth of the packets lost and 20 ms of jitter on the way to the next zone: the kept commands go again until they are there.
JAGE_TEST(border, a_lossy_way_brings_the_kept_commands_over) {
    Rig r(80, 0, 30);
    r.run(6);
    r.reach(0, 1);
    r.wait(0, 30);
    r.loss = 0.1;
    r.jitter_ms = 20;
    r.take(0, r.second);
    r.run(0.03);
    r.course.x = 0;
    r.course.z = 1;
    r.run(0.05);
    r.course.press = 1;
    const float turned = r.last.x;
    r.arrive();
    r.run(3);
    r.course.z = 0;
    r.run(2);
    const scene::Transform there = Rig::at(r.second);
    std::printf("    turned at x %.2f, the zone has x %.2f z %.2f and %u leaps, %.5f m apart\n", static_cast<double>(turned), static_cast<double>(there.position.x), static_cast<double>(there.position.z),
                Rig::shots(r.second), apart(there.position, r.simulated().position));
    check(Rig::shots(r.second) == 1 && there.position.z > 10 && std::fabs(there.position.x - turned) < 0.7f, "the turn and the leap arrive");
    check(apart(there.position, r.simulated().position) < 0.01, "both sides have it at one place");
}

// Six input types and a gap of 45 ticks: more kept commands than one packet has groups for, and every stream's arrive in time.
JAGE_TEST(border, six_inputs_and_a_long_gap_share_the_packets) {
    Rig r(80, 0, 30, true);
    r.run(6);
    r.reach(0, 1);
    for (std::size_t k = 0; k < r.course.pedal.size(); ++k) {
        r.wait(0, 200 * static_cast<double>(k + 1));
        r.course.pedal[k] = 1;
    }
    r.wait(0, 1200);
    r.take(0, r.second);
    r.arrive();
    const std::uint64_t corrections = r.stats().corrections;
    check(r.stats().command_groups <= kMaxCommandGroups, "a packet stays within its groups");
    const int came = r.ahead(r.second);
    r.run(4);
    const int went = r.ahead(r.second);
    r.halt(r.second);
    std::printf("    presses %05x, %llu corrections after the arrival, %d ticks ahead at it, %d four seconds later, %.5f m apart\n", Rig::shots(r.second),
                static_cast<unsigned long long>(r.stats().corrections - corrections), came, went, apart(Rig::at(r.second).position, r.simulated().position));
    check(came < 64 && went <= came - 5, "the count is ahead by no more than one correction replays and comes back by a twentieth of the time");
    check(Rig::shots(r.second) == 0x11111, "each input's press arrives once");
    check(r.stats().corrections == corrections && apart(Rig::at(r.second).position, r.simulated().position) < 0.001, "both sides run the same steps from the arrival on");
}

// Three heavy inputs, whose kept commands are three times what the server takes in a message: they go over in small packets, all of them.
JAGE_TEST(border, heavy_inputs_go_over_in_packets_the_server_takes) {
    Rig r(80, 0, 30, false, 4);
    r.run(6);
    r.reach(0, 1);
    r.wait(0, 1200);
    r.take(0, r.second);
    r.arrive();
    const std::uint64_t corrections = r.stats().corrections;
    r.run(4);
    r.halt(r.second);
    std::printf("    a packet of at most %zu bytes, %llu corrections after the arrival, %.5f m apart\n", r.packet_max, static_cast<unsigned long long>(r.stats().corrections - corrections),
                apart(Rig::at(r.second).position, r.simulated().position));
    check(r.packet_max <= kMaxCommandBytes / 2, "a packet stays far below the server's limit");
    check(r.connected(), "the next server keeps the player");
    check(r.stats().corrections == corrections && apart(Rig::at(r.second).position, r.simulated().position) < 0.001, "both sides run the same steps from the arrival on");
}

// The same inputs with 16 ticks of each asked for in every packet: the newest go, as many as the server takes.
JAGE_TEST(border, a_packet_leaves_out_the_oldest_ticks_past_the_limit) {
    Rig r(80, 0, 30, false, 16);
    r.run(6);
    r.halt(r.first);
    std::printf("    a packet of at most %zu bytes, %.5f m apart\n", r.packet_max, apart(Rig::at(r.first).position, r.simulated().position));
    check(r.packet_max > kMaxCommandBytes / 2 && r.packet_max <= kMaxCommandBytes, "a packet is no larger than the server takes");
    check(r.connected() && apart(Rig::at(r.first).position, r.simulated().position) < 0.001, "the server keeps the player, and both sides have the body at one place");
}

// A game drops the stand-in's commands between the zones: the presses before them are counted, none comes again.
JAGE_TEST(border, commands_dropped_between_the_zones_repeat_no_press) {
    Rig r(150, 0, 30, true);
    r.run(4);
    for (int i = 0; i < 3; ++i) {
        r.course.pedal[0] = 1;
        r.run(0.5);
    }
    r.reach(0, 1);
    r.wait(0, 30);
    r.take(0, r.second);
    r.run(0.1);
    InputHistory* kept = r.client->client()->input_history(r.stand_in(), ecs::type_id<BorderPedalA>());
    check(kept != nullptr && kept->size() != 0, "the stand-in's commands are kept");
    if (kept != nullptr) kept->clear();
    r.arrive();
    r.run(1);
    check(r.course.over[0].ship.shots == 3 && Rig::shots(r.second) == 3, "three presses before the border are three behind it");
}

// A body that goes 10 and 20 m a tick: its pace goes over the border with it, so no step there is taken for a jump.
JAGE_TEST(border, a_fast_body_goes_over_without_a_jump) {
    for (const float speed : {300.0f, 600.0f}) {
        Rig r(80, 0, 30, false, 0, speed);
        r.cross();
        r.arrive();
        r.run(1);
        std::printf("    %.0f m/s: a frame's way %.3f to %.3f of the speed's\n", static_cast<double>(speed), r.way_min, r.way_max);
        check(r.way_min > 0.9 && r.way_max < 1.1, "the drawn speed stays within ten percent in every frame");
    }
}

// Two client worlds of one process cross at the same time, each its own way.
JAGE_TEST(border, two_players_of_one_process_cross_together) {
    Rig a(80, 0, 30), b(150, 0, 30);
    a.cross();
    b.cross();
    b.course.x = 0;
    b.course.z = 1;
    for (int i = 0; i < 900 && (a.stats().switches == 0 || b.stats().switches == 0); ++i) {
        a.frame();
        b.frame();
    }
    for (int i = 0; i < 270; ++i) {
        a.frame();
        b.frame();
    }
    check(a.way_min > 0.9 && a.way_max < 1.1 && b.way_max < 1.1, "the drawn speeds stay");
    b.course.z = 0;
    b.run(1);
    check(Rig::at(a.second).position.z == 0 && Rig::at(b.second).position.z > 10, "each zone has its own player's way");
    check(apart(Rig::at(b.second).position, b.simulated().position) < 0.001, "both sides have it at one place");
}

// The old zone's last event came in a frame without a step: the switch hands it on, marked as the server's before.
JAGE_TEST(border, an_unread_event_of_the_old_zone_outlives_the_switch) {
    Rig r(80, 0, 30);
    r.run(6);
    r.reach(0, 1);
    r.wait(0, 30);
    ecs::Entity to{};
    ecs::Query players(r.first.server().world(), ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    players.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) to = v.entities()[0]; });
    check(r.first.server().server()->send(BorderNotice{7}, to, true), "the old zone sends an event");
    for (int i = 0; i < 12; ++i) {
        r.frames += 1;
        r.course.now = static_cast<std::int64_t>(r.frames * 1e9 / kFps);
        r.first.update(r.course.now);
        r.second.update(r.course.now);
        r.client->client()->take_arrivals();
    }
    r.take(0, r.second);
    std::uint32_t seen = 0, value = 0;
    bool earlier = false;
    for (int i = 0; i < 270; ++i) {
        r.frame();
        for (const ReceivedEvent& e : r.client->received_this_update()) {
            if (e.type != ecs::type_id<BorderNotice>() || e.value.size() != sizeof(BorderNotice)) continue;
            ++seen;
            earlier = e.earlier_connection;
            std::memcpy(&value, e.value.data(), sizeof value);
        }
    }
    check(seen == 1 && value == 7 && earlier, "the next step reads it once, as the earlier connection's");
    check(r.stats().switches == 1, "the next zone's body took over");
}
