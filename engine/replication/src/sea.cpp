// The sea: replication's test scene of predicted ships, drifting NPCs and server pushes.
#include "jage/replication/sea.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"

namespace jage::replication {

namespace {

// The platform's libm differs by ulps between machines: the simulation's trigonometry is detmath's
float det_sin(float x) noexcept { return static_cast<float>(core::detmath::sin(static_cast<double>(x))); }
float det_cos(float x) noexcept { return static_cast<float>(core::detmath::cos(static_cast<double>(x))); }

constexpr std::string_view kShip = "sea.ship";
constexpr std::string_view kNpc = "sea.npc";

struct SeaState {
    Session* session = nullptr;
    SeaRules rules;
    std::unique_ptr<ecs::Query> ships, npcs, helms, crews, time;
    bool npcs_spawned = false;
};

NetTick now_tick(SeaState& s) {
    NetTick t{};
    s.time->each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0].server_tick; });
    return t;
}

bool stopped(const SeaRules& r, NetTick t) { return r.stop_at != 0 && t.value >= r.stop_at; }

schema::Quat yaw(float h) { return schema::Quat{0, det_sin(h * 0.5f), 0, det_cos(h * 0.5f)}; }
schema::Quatd yaw_d(double h) {
    return schema::Quatd{0.0, core::detmath::sin(h * 0.5), 0.0, core::detmath::cos(h * 0.5)};
}

void sail(ecs::World& w, const sim::Tick& tick, void* user) {
    auto& s = *static_cast<SeaState*>(user);
    const float dt = static_cast<float>(tick.dt);
    const double dtd = tick.dt;
    s.ships->each_chunk([&](ecs::ChunkView& v) {
        const std::span<SeaShip> ships = v.get<SeaShip>();
        const std::span<const SeaHelm> helms = v.get_read<SeaHelm>();
        const std::span<scene::Transform> tr = v.get<scene::Transform>();
        std::span<scene::WorldPosition> wp = v.get<scene::WorldPosition>();
        const bool has_wp = wp.data() != nullptr;
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            SeaShip& ship = ships[i];
            const SeaHelm& helm = helms[i];
            ship.heading += helm.turn * dt;
            const float target = helm.throttle * 12.0f;
            ship.speed = target > ship.speed ? std::min(target, ship.speed + 6.0f * dt) : std::max(target, ship.speed - 6.0f * dt);
            if (has_wp) {
                const double h = static_cast<double>(ship.heading);
                const double sp = static_cast<double>(ship.speed);
                wp[i].ecef.x += core::detmath::sin(h) * sp * dtd;
                wp[i].ecef.z += core::detmath::cos(h) * sp * dtd;
                wp[i].rotation = yaw_d(h);
            } else {
                tr[i].position.x += det_sin(ship.heading) * ship.speed * dt;
                tr[i].position.z += det_cos(ship.heading) * ship.speed * dt;
                tr[i].rotation = yaw(ship.heading);
            }
            ship.shots += helm.fire.count;
        }
    });
    (void)w;
}

void steer(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<SeaState*>(user);
    const NetTick t = now_tick(s);
    if (!t.valid()) return;
    const ClientReplication* c = s.session->client();
    const float phase = c != nullptr ? static_cast<float>(c->connection_id()) : 0.0f;
    s.helms->each_chunk([&](ecs::ChunkView& v) {
        const std::span<SeaHelm> helms = v.get<SeaHelm>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            SeaHelm& h = helms[i];
            if (stopped(s.rules, t)) {
                h = SeaHelm{};
                continue;
            }
            h.turn = 0.4f * det_sin(static_cast<float>(t.value) * 0.03f + phase);
            h.throttle = (t.value / 90) % 3 != 2 ? 1.0f : 0.3f;
            h.fire.count = t.value % 37 == 0 ? 1u : 0u;
        }
    });
}

void crew(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<SeaState*>(user);
    ServerReplication* server = s.session->server();
    if (server == nullptr) return;
    const std::uint64_t ship_type = core::fnv1a64(kShip) & ~(std::uint64_t{1} << 63), npc_type = core::fnv1a64(kNpc) & ~(std::uint64_t{1} << 63);
    if (!s.npcs_spawned) {
        s.npcs_spawned = true;
        core::Rng rng = core::Rng::stream(s.rules.seed, "sea.npcs");
        for (std::uint32_t i = 0; i < s.rules.npcs; ++i) {
            const ecs::Entity e = server->spawn(npc_type);
            scene::Transform* tr = w.get<scene::Transform>(e);
            SeaNpc* n = w.get<SeaNpc>(e);
            if (tr == nullptr || n == nullptr) continue;
            if (scene::WorldPosition* wp = w.get<scene::WorldPosition>(e)) {
                const double dx = rng.uniform(-0.5, 0.5) * static_cast<double>(s.rules.area);
                const double dz = rng.uniform(-0.5, 0.5) * static_cast<double>(s.rules.area);
                n->heading = static_cast<float>(rng.uniform(0, 6.283185307179586));
                n->speed = static_cast<float>(rng.uniform(4, 10));
                n->turn = static_cast<float>(rng.uniform(-0.2, 0.2));
                wp->ecef = {s.rules.origin.x + dx, s.rules.origin.y, s.rules.origin.z + dz};
                wp->rotation = yaw_d(static_cast<double>(n->heading));
            } else {
                tr->position = schema::Vec3{static_cast<float>(rng.uniform(-0.5, 0.5)) * s.rules.area, 0, static_cast<float>(rng.uniform(-0.5, 0.5)) * s.rules.area};
                n->heading = static_cast<float>(rng.uniform(0, 6.283185307179586));
                n->speed = static_cast<float>(rng.uniform(4, 10));
                n->turn = static_cast<float>(rng.uniform(-0.2, 0.2));
                tr->rotation = yaw(n->heading);
            }
        }
    }
    std::vector<std::pair<ecs::Entity, std::int32_t>> fresh;
    s.crews->each_chunk([&](ecs::ChunkView& v) {
        const std::span<const NetConnection> cs = v.get_read<NetConnection>();
        const std::span<const NetConnectionId> ids = v.get_read<NetConnectionId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (cs[i].state == NetLinkState::Connected && server->version_matched(v.entities()[i])) fresh.emplace_back(v.entities()[i], ids[i].value);
    });
    for (const auto& [conn, id] : fresh) {
        const ecs::Entity ship = server->spawn(ship_type, id);
        core::Rng at = core::Rng::stream(s.rules.seed, "sea.ships", static_cast<std::uint64_t>(id));
        if (scene::WorldPosition* wp = w.get<scene::WorldPosition>(ship)) {
            const double dx = at.uniform(-0.5, 0.5) * static_cast<double>(s.rules.area);
            const double dz = at.uniform(-0.5, 0.5) * static_cast<double>(s.rules.area);
            wp->ecef = {s.rules.origin.x + dx, s.rules.origin.y, s.rules.origin.z + dz};
        } else if (scene::Transform* tr = w.get<scene::Transform>(ship)) {
            tr->position = schema::Vec3{static_cast<float>(at.uniform(-0.5, 0.5)) * s.rules.area, 0, static_cast<float>(at.uniform(-0.5, 0.5)) * s.rules.area};
        }
        w.add(conn, ecs::type_id<SeaCrew>());
        w.add(conn, ecs::type_id<NetInGame>());
    }
}

void drift(ecs::World&, const sim::Tick& tick, void* user) {
    auto& s = *static_cast<SeaState*>(user);
    const NetTick t = now_tick(s);
    const bool stop = stopped(s.rules, t);
    const float dt = static_cast<float>(tick.dt);
    const double dtd = tick.dt;
    s.npcs->each_chunk([&](ecs::ChunkView& v) {
        const std::span<SeaNpc> ns = v.get<SeaNpc>();
        const std::span<scene::Transform> tr = v.get<scene::Transform>();
        std::span<scene::WorldPosition> wp = v.get<scene::WorldPosition>();
        const bool has_wp = wp.data() != nullptr;
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            SeaNpc& n = ns[i];
            if (stop) {
                n.speed = 0;
                continue;
            }
            n.heading += n.turn * dt;
            if (has_wp) {
                const double h = static_cast<double>(n.heading);
                const double sp = static_cast<double>(n.speed);
                wp[i].ecef.x += core::detmath::sin(h) * sp * dtd;
                wp[i].ecef.z += core::detmath::cos(h) * sp * dtd;
                wp[i].rotation = yaw_d(h);
            } else {
                tr[i].position.x += det_sin(n.heading) * n.speed * dt;
                tr[i].position.z += det_cos(n.heading) * n.speed * dt;
                tr[i].rotation = yaw(n.heading);
            }
        }
    });
    if (s.rules.push_every != 0 && !stop && t.value % s.rules.push_every == 0) {
        // the server alone changes the ships: their owners mispredict and correct
        s.ships->each_chunk([&](ecs::ChunkView& v) {
            const std::span<SeaShip> ships = v.get<SeaShip>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                if (!v.enabled(i)) continue;
                ships[i].speed += 3;
                ++ships[i].pushes;
            }
        });
    }
}

ecs::Entity make_ship(ecs::World& w, bool with_world_pos) {
    const ecs::Entity e = w.create<scene::Transform, SeaShip, SeaHelm, NetAutoCommandTarget, NetOwner, NetHitShape, NetInterpolationDelay>();
    if (with_world_pos) w.add(e, ecs::type_id<scene::WorldPosition>());
    w.get<NetHitShape>(e)->radius = 4;
    return e;
}

ecs::Entity make_npc(ecs::World& w, bool with_world_pos) {
    const ecs::Entity e = w.create<scene::Transform, SeaNpc, NetHitShape>();
    if (with_world_pos) w.add(e, ecs::type_id<scene::WorldPosition>());
    w.get<NetHitShape>(e)->radius = 6;
    return e;
}

}  // namespace

void install_sea(Session& session, const SeaRules& rules) {
    ecs::World& w = session.world();
    if (!register_input(ecs::type_id<SeaHelm>())) return;  // the refusal names the type
    auto state = std::make_shared<SeaState>();
    state->session = &session;
    state->rules = rules;
    state->ships = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<SeaHelm>(), ecs::type_id<scene::Transform>(), ecs::type_id<Simulated>()}, {}, {}, {}, false});
    state->npcs = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<SeaNpc>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    state->helms = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<SeaHelm>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    state->crews = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {ecs::type_id<SeaCrew>()}, {}, {}, false});
    state->time = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    GhostConfig ship;
    ship.name = std::string(kShip);
    ship.mode = NetGhostMode::OwnerPredicted;
    ship.importance = 2;
    GhostConfig npc;
    npc.name = std::string(kNpc);
    const ecs::Entity ship_prefab = make_ship(w, rules.has_origin), npc_prefab = make_npc(w, rules.has_origin);
    sim::Simulation& sim = session.simulation();
    sim::System sail_system = sim::declared("sea.sail");
    sail_system.main = &sail;
    sail_system.user = state.get();
    (void)sim.add(std::move(sail_system));
    if (ServerReplication* s = session.server()) {
        (void)s->register_prefab(ship_prefab, ship);
        (void)s->register_prefab(npc_prefab, npc);
        sim::System c = sim::declared("sea.crew");
        c.main = &crew;
        c.user = state.get();
        (void)sim.add(std::move(c));
        sim::System d = sim::declared("sea.drift");
        d.main = &drift;
        d.user = state.get();
        (void)sim.add(std::move(d));
    } else if (ClientReplication* c = session.client()) {
        (void)c->register_prefab(ship_prefab, ship);
        (void)c->register_prefab(npc_prefab, npc);
        sim::System st = sim::declared("sea.steer");
        st.main = &steer;
        st.user = state.get();
        (void)sim.add(std::move(st));
        if (const ecs::Entity conn = c->connection(); w.alive(conn)) w.add(conn, ecs::type_id<NetInGame>());
    }
    session.attach(std::move(state));
}

namespace {
std::array<std::uint64_t, 5> sea_types() { return {ecs::type_id<scene::WorldPosition>(), ecs::type_id<scene::Transform>(), ecs::type_id<SeaShip>(), ecs::type_id<SeaNpc>(), ecs::type_id<NetOwner>()}; }

// the fields a client does not receive hold their defaults there
void mask_audience(const Program& p, std::vector<std::uint8_t>& image, Audience audience) {
    const auto* defaults = static_cast<const std::uint8_t*>(p.type->defaults);
    for (const schema::Field& f : p.type->fields)
        if (f.replicated && !receives(f.send_to, audience) && defaults != nullptr)
            std::memcpy(image.data() + f.offset, defaults + f.offset, static_cast<std::size_t>(f.size) * std::max(f.count, 1u));
}
}  // namespace

bool sea_matches(Session& server, Session& client, std::string& why) {
    ecs::World& sw = server.world();
    ecs::World& cw = client.world();
    ClientReplication* c = client.client();
    if (c == nullptr || server.server() == nullptr) {
        why = "not a server and a client";
        return false;
    }
    ecs::Query q(sw, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    bool ok = true;
    std::uint64_t ghosts = 0;
    std::vector<std::uint8_t> a, b;
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count && ok; ++i) {
            const ecs::Entity se = v.entities()[i];
            const std::int32_t id = v.get_read<NetGhost>()[i].id;
            if (id == 0) continue;
            ++ghosts;
            const ecs::Entity ce = c->ghost_entity(id);
            if (!cw.alive(ce)) {
                why = "ghost " + std::to_string(id) + " is missing on " + client.name();
                ok = false;
                return;
            }
            if (sw.enabled(se) != cw.enabled(ce)) {
                why = "ghost " + std::to_string(id) + " differs in its enable bit on " + client.name();
                ok = false;
                return;
            }
            for (const std::uint64_t t : sea_types()) {
                const Program* p = replicated_program(t);
                const void* sv = sw.get_read(se, t);
                const void* cv = cw.get_read(ce, t);
                // a fading correction is drawn over the simulated pose until the next step
                scene::Transform simulated{};
                if (t == ecs::type_id<scene::Transform>() && c->simulated_pose(ce, simulated)) cv = &simulated;
                if (sv == nullptr && cv == nullptr) continue;
                if (p == nullptr) {
                    why = "a component of ghost " + std::to_string(id) + " has no replicated fields";
                    ok = false;
                    return;
                }
                if ((sv == nullptr) != (cv == nullptr)) {
                    why = "ghost " + std::to_string(id) + " differs in its components";
                    ok = false;
                    return;
                }
                a.clear();
                b.clear();
                capture(*p, sv, a);
                capture(*p, cv, b);
                const NetOwner* owner = sw.get_read<NetOwner>(se);
                mask_audience(*p, a, owner != nullptr && owner->connection == c->connection_id() ? Audience::Owner : Audience::Other);
                // a predicted ghost matches the server within the correction epsilon or on neighbouring grid points; the others are exact
                const bool predicted = cw.has<NetPredicted>(ce);
                if (predicted ? !close(*p, a.data(), b.data(), c->config().correction_epsilon) : !equal(*p, a.data(), b.data())) {
                    why = "ghost " + std::to_string(id) + " differs in " + std::string(p->type->name) + " on " + client.name();
                    ok = false;
                    return;
                }
            }
        }
    });
    if (ok && ghosts == 0) {
        why = "the server has no ghosts";
        ok = false;
    }
    return ok;
}

SeaDigest sea_digest(Session& session) {
    SeaDigest out;
    ecs::World& w = session.world();
    const ClientReplication* c = session.client();
    std::vector<std::pair<std::int32_t, ecs::Entity>> ghosts;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (const std::int32_t id = v.get_read<NetGhost>()[i].id; id != 0) ghosts.emplace_back(id, v.entities()[i]);
    });
    std::sort(ghosts.begin(), ghosts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::uint8_t> image, bytes;
    BitWriter wire;
    for (const auto& [id, e] : ghosts) {
        wire.varint(static_cast<std::uint64_t>(id));
        wire.bit(w.enabled(e));
        for (const std::uint64_t t : sea_types()) {
            const Program* p = replicated_program(t);
            const void* value = w.get_read(e, t);
            wire.bit(value != nullptr);
            if (p == nullptr || value == nullptr) continue;
            scene::Transform simulated{};
            if (c != nullptr && t == ecs::type_id<scene::Transform>() && c->simulated_pose(e, simulated)) value = &simulated;
            image.clear();
            capture(*p, value, image);
            if (c != nullptr && w.has<NetPredicted>(e))
                if (const std::uint8_t* received = c->received_image(id, t)) {
                    out.predicted_close = out.predicted_close && close(*p, received, image.data(), c->config().correction_epsilon);
                    // its owner receives exact values, every other player and this number the grid's
                    image.clear();
                    capture(*p, received, image);
                }
            encode(*p, p->defaults.data(), image.data(), wire, nullptr, Audience::Other);
        }
    }
    wire.copy_to(bytes);
    out.hash = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    out.ghosts = static_cast<std::uint32_t>(ghosts.size());
    return out;
}

}  // namespace jage::replication

using SeaHelm = jage::replication::SeaHelm;
using SeaShip = jage::replication::SeaShip;
using SeaNpc = jage::replication::SeaNpc;
using SeaCrew = jage::replication::SeaCrew;
using SeaRules = jage::replication::SeaRules;
JAGE_COMPONENT_IMPL(SeaHelm, 1) {
    b.internal();
    JAGE_FIELD(turn).doc("radians per second");
    JAGE_FIELD(throttle).range(0, 1);
    JAGE_FIELD(fire);
}
JAGE_COMPONENT_IMPL(SeaShip, 1) {
    b.internal();
    JAGE_FIELD(heading).predicted().quantize_step(0.0001);
    JAGE_FIELD(speed).predicted().quantize_step(0.001);
    JAGE_FIELD(shots).predicted();
    JAGE_FIELD(pushes).owner_only().doc("the server's pushes of this ship: only its owner receives the count");
}
JAGE_COMPONENT_IMPL(SeaNpc, 1) {
    b.internal();
    JAGE_FIELD(heading).interpolated().quantize_step(0.0001);
    JAGE_FIELD(speed).replicated().quantize_to(0.01, 0, 40);
    JAGE_FIELD(turn).replicated().quantize_step(0.0001);
}
JAGE_COMPONENT_IMPL(SeaCrew, 1) { b.internal(); }
JAGE_COMPONENT_IMPL(SeaRules, 1) {
    b.internal();
    JAGE_FIELD(npcs);
    JAGE_FIELD(area);
    JAGE_FIELD(push_every);
    JAGE_FIELD(stop_at);
    JAGE_FIELD(seed);
}
JAGE_SYSTEM("sea.sail", "net") {
    s.group(jage::schema::SystemGroup::Predicted).writes<SeaShip, jage::scene::Transform>().reads<SeaHelm>().doc("the sea scene: ships sail on their helm, predicted by their owners");
    s.internal();
}
JAGE_SYSTEM("sea.steer", "net") {
    s.group(jage::schema::SystemGroup::Input).writes<SeaHelm>().doc("the sea scene: a client steers its own ship along a pattern of the tick");
    s.internal();
}
JAGE_SYSTEM("sea.crew", "net") {
    s.group(jage::schema::SystemGroup::Simulation).doc("the sea scene: a ship for every new connection, the NPCs at the start");
    s.internal();
}
JAGE_SYSTEM("sea.drift", "net") {
    s.group(jage::schema::SystemGroup::Simulation).order(1).writes<SeaNpc, SeaShip, jage::scene::Transform>().doc("the sea scene: NPCs drift, and the server pushes the ships now and then");
    s.internal();
}
