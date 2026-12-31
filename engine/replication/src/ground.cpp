// The bench's ground scene: walkers on the character motor over a generated, streamed world (manual 27 "Bench").
#include "jage/replication/ground.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <memory>
#include <unordered_set>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::replication {

namespace {

constexpr float kCell = 128;

std::uint64_t walker_type() { return core::fnv1a64("ground.bench.walker") & ~(std::uint64_t{1} << 63); }
std::uint64_t creature_type() { return core::fnv1a64("ground.bench.creature") & ~(std::uint64_t{1} << 63); }

// A deterministic fraction in [0, 1) of a key.
float unit(std::uint64_t key) {
    key ^= key >> 33;
    key *= 0xff51afd7ed558ccdull;
    key ^= key >> 33;
    key *= 0xc4ceb9fe1a85ec53ull;
    key ^= key >> 33;
    return static_cast<float>(key >> 40) / static_cast<float>(1u << 24);
}

schema::Quat yaw_rotation(float degrees) {
    double s = 0, c = 1;
    core::detmath::sincos(static_cast<double>(degrees) * 0.008726646259971648, s, c);
    return {0, static_cast<float>(s), 0, static_cast<float>(c)};
}

float yaw_of(const schema::Quat& q) { return static_cast<float>(2 * core::detmath::atan2(static_cast<double>(q.y), static_cast<double>(q.w)) * 57.29577951308232); }

// Where a walker starts: a player by its connection id, an NPC by its number, inside the area around the world's centre.
schema::Vec3 start_of(const GroundScene& g, const GroundBenchRules& r, std::uint64_t key) {
    if (r.rows != 0 && key < 1'000'000ull) return {r.spawn.x, 0, r.spawn.z + 8.0f * static_cast<float>((key - 1) % r.rows)};
    const float half = std::min(r.area, g.side) * 0.5f - 4, c = g.side * 0.5f;
    const std::uint64_t k = core::fnv1a64(std::string_view(reinterpret_cast<const char*>(&key), sizeof key)) ^ (r.seed * 0x9e3779b97f4a7c15ull);
    return {c + (unit(k) * 2 - 1) * half, 0, c + (unit(k ^ 0xa5a5a5a5a5a5a5a5ull) * 2 - 1) * half};
}

bool read_unit(const std::vector<std::string>& paths, std::uint32_t u, std::vector<std::uint8_t>& out, std::string& error) {
    if (u >= paths.size() || !platform::read_file(paths[u], out)) {
        error = "no package";
        return false;
    }
    return true;
}

struct GroundState {
    Session* session = nullptr;
    const GroundScene* scene = nullptr;
    GroundBenchRules rules;
    streaming::Residency residency;
    std::unique_ptr<ecs::Query> walkers, creatures, owned, sources, time, connections;
    std::unordered_set<std::int32_t> crewed;
    std::uint32_t npcs_spawned = 0;
    ecs::Entity follow{};
    bool in_game = false;
    std::uint64_t turns = 0;  // the residency's own count: a client's step jumps when it takes the server's
};

NetTick now_tick(const GroundState& s) {
    NetTick t{};
    s.time->each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0].server_tick; });
    return t;
}

const streaming::WorldIndex& index_of(const GroundState& s) { return s.session->server() != nullptr ? s.scene->server : s.scene->client; }

// The ground under a point once its chunk is active, a little above it.
bool ground_at(ecs::World& w, const GroundState& s, schema::Vec3& at) {
    if (!s.residency.activated(index_of(s).locate(static_cast<double>(at.x), 0, static_cast<double>(at.z)))) return false;
    physics::Hit hit;
    if (!physics::raycast(w, {at.x, 400, at.z}, {0, -1, 0}, 800, hit)) return false;
    at.y = hit.point.y + 0.05f;
    return true;
}

void stream(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<GroundState*>(user);
    ClientReplication* c = s.session->client();
    if (c != nullptr && w.alive(s.follow)) {
        bool body = false;
        s.owned->each_chunk([&](ecs::ChunkView& v) {
            if (v.count == 0) return;
            w.get<scene::Transform>(s.follow)->position = v.get_read<scene::Transform>()[0].position;
            body = true;
        });
        // before its body the client holds the ground under the spawn its connection id names
        if (!body && c->connection_id() > 0) w.get<scene::Transform>(s.follow)->position = start_of(*s.scene, s.rules, static_cast<std::uint64_t>(c->connection_id()));
    }
    s.sources->each_chunk([&](ecs::ChunkView& v) {
        const auto t = v.get_read<scene::Transform>();
        auto l = v.get<scene::LocalToWorld>();
        for (std::uint32_t i = 0; i < v.count; ++i) l[i].value = scene::local_matrix(t[i]);
    });
    s.residency.update(w, ++s.turns);
    if (c != nullptr && !s.in_game && c->connection_id() > 0 && w.alive(c->connection())) {
        const schema::Vec3 at = start_of(*s.scene, s.rules, static_cast<std::uint64_t>(c->connection_id()));
        if (s.residency.activated(index_of(s).locate(static_cast<double>(at.x), 0, static_cast<double>(at.z)))) {
            w.add(c->connection(), ecs::type_id<NetInGame>());
            s.in_game = true;
        }
    }
}

void commit(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<GroundState*>(user);
    s.residency.commit(w, s.turns);
}

// The server: a walker for every connection in game, the NPCs as their ground arrives.
void crew(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<GroundState*>(user);
    ServerReplication* server = s.session->server();
    std::vector<std::int32_t> fresh;
    s.connections->each_chunk([&](ecs::ChunkView& v) {
        const auto cs = v.get_read<NetConnection>();
        const auto ids = v.get_read<NetConnectionId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (cs[i].state == NetLinkState::Connected && w.has<NetInGame>(v.entities()[i]) && !s.crewed.contains(ids[i].value)) fresh.push_back(ids[i].value);
    });
    for (const std::int32_t id : fresh) {
        schema::Vec3 at = start_of(*s.scene, s.rules, static_cast<std::uint64_t>(id));
        if (!ground_at(w, s, at)) continue;
        const ecs::Entity body = server->spawn(walker_type(), id);
        w.get<scene::Transform>(body)->position = at;
        if (s.rules.server_follows_bodies) {
            w.add(body, ecs::type_id<streaming::StreamingSource>());
            w.add(body, ecs::type_id<scene::LocalToWorld>());
            w.get<streaming::StreamingSource>(body)->linger_s = 0;
        }
        s.crewed.insert(id);
    }
    while (s.npcs_spawned < s.rules.npcs) {
        schema::Vec3 at = start_of(*s.scene, s.rules, 1'000'000ull + s.npcs_spawned);
        if (!ground_at(w, s, at)) return;
        const ecs::Entity npc = server->spawn(creature_type(), 0);
        w.get<scene::Transform>(npc)->position = at;
        w.get<scene::Transform>(npc)->rotation = yaw_rotation(unit(s.npcs_spawned * 17ull + s.rules.seed) * 360);
        ++s.npcs_spawned;
    }
}

// The server: a shove of every player every push_every ticks; NPCs walk a straight line on a ground ray (a creature's stand-in).
void wander(ecs::World& w, const sim::Tick& tick, void* user) {
    auto& s = *static_cast<GroundState*>(user);
    const NetTick t = now_tick(s);
    const bool stopped = s.rules.stop_at != 0 && t.valid() && t.value >= s.rules.stop_at;
    if (s.rules.teleport_at != 0 && t.valid() && t.value == s.rules.teleport_at && !stopped) {
        s.walkers->each_chunk([&](ecs::ChunkView& v) {
            auto tr = v.get<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                physics::Hit hit;
                const float x = tr[i].position.x + 5, z = tr[i].position.z;
                if (physics::raycast(w, {x, 200, z}, {0, -1, 0}, 400, hit)) tr[i].position = {x, hit.point.y + 0.05f, z};
            }
        });
    } else if (s.rules.push_every != 0 && t.valid() && t.value % s.rules.push_every == 0 && !stopped) {
        const std::uint32_t k = t.value / s.rules.push_every;
        const float side = (k % 2 == 0 ? 1.0f : -1.0f) * (s.rules.hard_shove > 0 && k % 3 == 2 ? s.rules.hard_shove : s.rules.shove);
        s.walkers->each_chunk([&](ecs::ChunkView& v) {
            auto motor = v.get<physics::CharacterMotor>();
            for (std::uint32_t i = 0; i < v.count; ++i) motor[i].planar_velocity.z += side;
        });
    }
    const float c = s.scene->side * 0.5f, half = std::min(s.rules.area, s.scene->side) * 0.5f, step = 1.4f * static_cast<float>(tick.dt);
    s.creatures->each_chunk([&](ecs::ChunkView& v) {
        auto tr = v.get<scene::Transform>();
        const auto ids = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            scene::Transform& x = tr[i];
            float yaw = yaw_of(x.rotation);
            const float dx = x.position.x - c, dz = x.position.z - c;
            if (std::fabs(dx) > half || std::fabs(dz) > half) yaw = static_cast<float>(core::detmath::atan2(static_cast<double>(-dx), static_cast<double>(-dz)) * 57.29577951308232);
            else if ((t.value + ids[i].index * 7) % 90 == 0) yaw = unit(ids[i].index * 131ull + t.value) * 360;
            double sn = 0, cs = 1;
            core::detmath::sincos(static_cast<double>(yaw) * 0.017453292519943295, sn, cs);
            const float nx = x.position.x + static_cast<float>(sn) * step, nz = x.position.z + static_cast<float>(cs) * step;
            physics::Hit hit;
            if (physics::raycast(w, {nx, x.position.y + 2, nz}, {0, -1, 0}, 6, hit)) x.position = {nx, hit.point.y, nz};
            x.rotation = yaw_rotation(yaw);
        }
    });
}

// A client walks its body in circles at a sprint and jumps now and then, a pure function of the tick and its connection.
void steer(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<GroundState*>(user);
    const NetTick t = now_tick(s);
    if (!t.valid()) return;
    const std::int32_t id = s.session->client()->connection_id();
    const bool stopped = s.rules.stop_at != 0 && t.value >= s.rules.stop_at;
    const auto phase = static_cast<float>(s.rules.steer == GroundSteer::EastWave ? id : id * 37);
    s.owned->each_chunk([&](ecs::ChunkView& v) {
        auto cmd = v.get<CharacterCommand>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (stopped) {
                cmd[i] = CharacterCommand{};
                cmd[i].gait = 0;
                continue;
            }
            if (s.rules.steer == GroundSteer::EastWave) {
                cmd[i].x = 0;
                cmd[i].y = 1;
                cmd[i].gait = 3;
                cmd[i].yaw = 90 + 20 * static_cast<float>(core::detmath::sin(static_cast<double>(static_cast<float>(t.value) * 0.02f + phase)));
                cmd[i].jump.count = t.value % 70 == 0 ? 1u : 0u;
                continue;
            }
            cmd[i].x = 0;
            cmd[i].y = 1;
            cmd[i].gait = 3;
            cmd[i].yaw = std::fmod(static_cast<float>(t.value) * 0.6f + phase, 360.0f);
            cmd[i].jump.count = t.value % 70 == 0 ? 1u : 0u;
        }
    });
}

void add(Session& session, std::string_view name, void (*fn)(ecs::World&, const sim::Tick&, void*), void* user) {
    sim::System sys = sim::declared(name);
    sys.main = fn;
    sys.user = user;
    (void)session.simulation().add(std::move(sys));
}

}  // namespace

GroundLayout GroundLayout::bench(float area, std::uint64_t seed) {
    GroundLayout l;
    l.chunks_x = l.chunks_z = std::max<std::uint32_t>(2, core::saturate_cast<std::uint32_t>(std::ceil(area / kCell)));
    l.cell = static_cast<std::uint32_t>(kCell);
    const std::uint32_t n = l.chunks_x * l.chunks_z, low = scene::nearest_rank(90, n);
    l.entities = scene::Distribution{3, 4, 4, 4, 3ull * low + 4ull * (n - low)};
    l.colliders = scene::Distribution{1, 2, 2, 2, 1ull * low + 2ull * (n - low)};
    l.seed = seed;
    return l;
}

GroundLayout GroundLayout::row_of_four() {
    GroundLayout l;
    l.chunks_x = 4;
    l.chunks_z = 1;
    l.cell = 64;
    l.entities = scene::Distribution{3, 4, 4, 4, 12};
    l.colliders = scene::Distribution{1, 2, 2, 2, 5};
    l.seed = scene::WorldSpec{}.seed;
    return l;
}

bool GroundScene::make(const std::string& folder, const GroundLayout& layout, std::string& error) {
    physics::link_physics_components();
    streaming::link_streaming_components();
    chunks_x = layout.chunks_x;
    chunks_z = layout.chunks_z;
    side = static_cast<float>(chunks_x) * static_cast<float>(layout.cell);
    scene::WorldSpec spec;
    spec.count_x = layout.chunks_x;
    spec.count_z = layout.chunks_z;
    spec.cell = layout.cell;
    spec.entities = layout.entities;
    spec.colliders = layout.colliders;
    spec.terrain = layout.terrain;
    spec.seed = layout.seed;
    (void)platform::remove_directory(folder);
    scene::WorldReport report;
    if (!scene::generate_synthetic_world(folder, spec, report, error) || !project.open(folder, error)) return false;
    streaming::PackResult sp, cp;
    if (!streaming::pack_world(project, "world", streaming::PackageTarget::Server, 2, sp, error) || !streaming::WorldIndex::read(sp.index, server, error)) return false;
    if (!streaming::pack_world(project, "world", streaming::PackageTarget::Client, 2, cp, error) || !streaming::WorldIndex::read(cp.index, client, error)) return false;
    server_paths.clear();
    client_paths.clear();
    for (std::uint32_t u = 0; u < server.unit_count(); ++u) server_paths.push_back(streaming::packed_package_path(project, "world", streaming::PackageTarget::Server, server.unit_name(u)));
    for (std::uint32_t u = 0; u < client.unit_count(); ++u) client_paths.push_back(streaming::packed_package_path(project, "world", streaming::PackageTarget::Client, client.unit_name(u)));
    return true;
}

namespace {

bool read_server(void* c, std::uint32_t u, std::vector<std::uint8_t>& out, std::string& e) { return read_unit(static_cast<const GroundScene*>(c)->server_paths, u, out, e); }
bool read_client(void* c, std::uint32_t u, std::vector<std::uint8_t>& out, std::string& e) { return read_unit(static_cast<const GroundScene*>(c)->client_paths, u, out, e); }

}  // namespace

std::uint64_t ground_walker_type() noexcept { return walker_type(); }

bool install_ground_bench(Session& session, const GroundScene& scene, const GroundBenchRules& rules, std::string& error) {
    ecs::World& w = session.world();
    auto s = std::make_shared<GroundState>();
    s->session = &session;
    s->scene = &scene;
    s->rules = rules;
    const bool server = session.server() != nullptr;
    streaming::ResidencyProfile profile = server ? streaming::ResidencyProfile::server() : streaming::ResidencyProfile::client();
    profile.late = streaming::LatePolicy::Wait;  // the bench steps ticks and draws no frame
    if (!server) profile.lead_ticks = 10;
    streaming::PackageReader reader;
    reader.context = const_cast<GroundScene*>(&scene);
    reader.read = server ? &read_server : &read_client;
    if (!s->residency.attach(w, server ? scene.server : scene.client, reader, profile, error)) return false;
    s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<CharacterCommand>(), ecs::type_id<NetOwner>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()},
                                                                {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    s->creatures = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetActor>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    s->owned = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<CharacterCommand>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    s->sources = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<streaming::StreamingSource>(), ecs::type_id<scene::Transform>(), ecs::type_id<scene::LocalToWorld>()}, {}, {}, {}, false});
    s->time = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    // the server holds every chunk from the centre, or the chunks around the spawn and its bodies; a client the chunks around its body
    const ecs::Entity source = w.create<scene::Transform, scene::LocalToWorld, streaming::StreamingSource>();
    w.get<scene::Transform>(source)->position = rules.server_follows_bodies ? rules.spawn : schema::Vec3{scene.side * 0.5f, 0, scene.side * 0.5f};
    if (server && !rules.server_follows_bodies) {
        auto* src = w.get<streaming::StreamingSource>(source);
        src->activate_radius = static_cast<std::int32_t>(scene.chunks_x);
        src->load_radius = static_cast<std::int32_t>(scene.chunks_x) + 1;
    } else if (!server) {
        s->follow = source;
    }
    GhostConfig walker;
    walker.name = "ground.bench.walker";
    walker.mode = NetGhostMode::OwnerPredicted;
    const ecs::Entity prefab = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand, NetAutoCommandTarget, NetOwner, NetInterpolationDelay>();
    w.get<physics::CharacterMotor>(prefab)->statics_only = true;
    GhostConfig creature;
    creature.name = "ground.bench.creature";
    creature.mode = NetGhostMode::Interpolated;
    const ecs::Entity creature_prefab = w.create<scene::Transform, NetActor, NetOwner>();
    w.get<NetActor>(creature_prefab)->kind = NetActorKind::Npc;
    ServerReplication* sr = session.server();
    ClientReplication* cr = session.client();
    const bool registered = sr != nullptr ? sr->register_prefab(prefab, walker) && sr->register_prefab(creature_prefab, creature)
                                          : cr != nullptr && cr->register_prefab(prefab, walker) && cr->register_prefab(creature_prefab, creature);
    if (!registered) {
        error = "the walker prefabs";
        return false;
    }
    add(session, "ground.bench.stream", &stream, s.get());
    add(session, "ground.bench.commit", &commit, s.get());
    if (sr != nullptr) {
        add(session, "ground.bench.crew", &crew, s.get());
        add(session, "ground.bench.wander", &wander, s.get());
    } else {
        add(session, "ground.bench.steer", &steer, s.get());
    }
    session.attach(std::move(s));
    return true;
}

}  // namespace jage::replication

JAGE_SYSTEM("ground.bench.stream", "net") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN).doc("the bench's ground: residency around the sources; a client's source follows its body and it goes in game once its spawn's ground is there");
    s.internal();
}
JAGE_SYSTEM("ground.bench.commit", "net") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-1001).doc("the bench's ground: the residency's activations of the tick");
    s.internal();
}
JAGE_SYSTEM("ground.bench.crew", "net") {
    s.group(jage::schema::SystemGroup::Simulation).doc("the bench's ground: a walker for every connection in game, the NPCs as their ground arrives");
    s.internal();
}
JAGE_SYSTEM("ground.bench.wander", "net") {
    s.group(jage::schema::SystemGroup::Simulation).order(1).writes<jage::physics::CharacterMotor, jage::scene::Transform>().doc("the bench's ground: NPCs walk on the ground by a ray inside the area, players are shoved every push_every ticks and teleported once by the rules");
    s.internal();
}
JAGE_SYSTEM("ground.bench.steer", "net") {
    s.group(jage::schema::SystemGroup::Input).writes<jage::replication::CharacterCommand>().doc("the bench's ground: a client walks its body in circles or east along a wave and jumps now and then, by the rules");
    s.internal();
}
