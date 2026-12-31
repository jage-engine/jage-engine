// The determinism harness, its built-in scenario `ecs-churn` and the `jage world` command.
#include "jage/ecs/determinism.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

// No fused multiply-adds: the scenario's float state is the same on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

// The ecs-churn components: internal fixtures, left out of docs, the C# surface and the inspector.
struct DeterminismBody {
    jage::schema::Vec3 position{};
    jage::schema::Vec3 velocity{};
};
JAGE_COMPONENT(DeterminismBody, 1) { b.internal(); JAGE_FIELD(position).doc("ecs-churn scenario: position"); JAGE_FIELD(velocity).doc("ecs-churn scenario: velocity per second"); }
struct DeterminismLife {
    std::uint32_t age = 0;
    std::uint32_t lifespan = 0;
    float energy = 1;
};
JAGE_COMPONENT(DeterminismLife, 1) { b.internal(); JAGE_FIELD(age).doc("ecs-churn scenario: steps lived"); JAGE_FIELD(lifespan).doc("ecs-churn scenario: steps until the entity dies"); JAGE_FIELD(energy).doc("ecs-churn scenario: halves on every child, dies at zero"); }
struct DeterminismLink {
    jage::schema::EntityRef target{};
    float distance2 = 0;  // 4 bytes of padding follow: the hash reads fields, never padding
};
JAGE_COMPONENT(DeterminismLink, 1) { b.internal(); JAGE_FIELD(target).doc("ecs-churn scenario: the entity this one follows"); JAGE_FIELD(distance2).doc("ecs-churn scenario: squared distance to the target"); }
struct DeterminismMark {};
JAGE_COMPONENT(DeterminismMark, 1) { b.internal(); }
struct BenchPosition {
    jage::schema::Vec3 v{};
};
JAGE_COMPONENT(BenchPosition, 1) { b.internal(); JAGE_FIELD(v).doc("ecs-integrate scenario: position"); }
struct BenchVelocity {
    jage::schema::Vec3 v{};
};
JAGE_COMPONENT(BenchVelocity, 1) { b.internal(); JAGE_FIELD(v).doc("ecs-integrate scenario: velocity per second"); }
struct DeterminismGroup {
    std::uint32_t group = 0;
};
JAGE_COMPONENT(DeterminismGroup, 1) { b.internal(); JAGE_FIELD(group).doc("ecs-churn scenario: shared component key, its value splits the archetypes"); }

// The neo-load components: the MMO load test's population (clients and NPCs) with projectiles and respawns.
struct NeoAgent {
    jage::schema::Vec3 position{};
    jage::schema::Vec3 velocity{};
    std::uint32_t team = 0;
    std::uint32_t cooldown = 0;
};
JAGE_COMPONENT(NeoAgent, 1) { b.internal(); JAGE_FIELD(position).doc("neo-load scenario: position"); JAGE_FIELD(velocity).doc("neo-load scenario: velocity per second"); JAGE_FIELD(team).doc("neo-load scenario: team, 0 or 1"); JAGE_FIELD(cooldown).doc("neo-load scenario: ticks until the next shot"); }
struct NeoHealth {
    float hp = 100;
    std::uint32_t respawn = 0;
};
JAGE_COMPONENT(NeoHealth, 1) { b.internal(); JAGE_FIELD(hp).doc("neo-load scenario: hit points"); JAGE_FIELD(respawn).doc("neo-load scenario: ticks until a dead agent returns"); }
struct NeoTarget {
    jage::schema::EntityRef target{};
    std::uint32_t until = 0;
};
JAGE_COMPONENT(NeoTarget, 1) { b.internal(); JAGE_FIELD(target).doc("neo-load scenario: the agent this NPC chases"); JAGE_FIELD(until).doc("neo-load scenario: tick of the next target choice"); }
struct NeoShot {
    jage::schema::Vec3 position{};
    jage::schema::Vec3 velocity{};
    jage::schema::EntityRef target{};
    std::uint32_t ttl = 0;
};
JAGE_COMPONENT(NeoShot, 1) { b.internal(); JAGE_FIELD(position).doc("neo-load scenario: projectile position"); JAGE_FIELD(velocity).doc("neo-load scenario: projectile velocity"); JAGE_FIELD(target).doc("neo-load scenario: the agent it flies at"); JAGE_FIELD(ttl).doc("neo-load scenario: ticks left"); }
struct NeoClient {};
JAGE_COMPONENT(NeoClient, 1) { b.internal(); }

namespace jage::ecs {
namespace {
WorldAuditCommand audit_command = nullptr;
}

void set_world_audit_command(WorldAuditCommand fn) noexcept { audit_command = fn; }

namespace {


std::vector<Scenario>& registry() {
    static std::vector<Scenario> r;
    return r;
}

// The ecs-churn scenario: parallel systems whose structural changes go through command buffers.

// counter-based randomness: a value per (seed, entity, tick), never a generator's state
std::uint64_t mix64(std::uint64_t x) noexcept {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return x;
}
std::uint64_t rnd(std::uint64_t seed, std::uint64_t a, std::uint64_t b) noexcept { return mix64(seed ^ mix64(a ^ mix64(b + 0x9E3779B97F4A7C15ULL))); }
float unit(std::uint64_t h, unsigned shift) noexcept { return static_cast<float>((h >> shift) & 1023u) / 512.0f - 1.0f; }  // exact in [-1, 1)

struct ChurnParams {
    std::uint64_t seed = 0;
    std::uint64_t target = 0;  // the population births steer towards
    std::uint64_t birth_permille = 0;
    std::uint32_t tick = 0;
};

constexpr float kDt = 1.0f / 60.0f;
constexpr float kBound = 100.0f;

void sys_integrate(World&, ChunkView& v, void*) {
    auto body = v.get<DeterminismBody>();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        DeterminismBody& b = body[r];
        b.position.x += b.velocity.x * kDt;
        b.position.y += b.velocity.y * kDt;
        b.position.z += b.velocity.z * kDt;
        if ((b.position.x > kBound && b.velocity.x > 0) || (b.position.x < -kBound && b.velocity.x < 0)) b.velocity.x = -b.velocity.x;
        if ((b.position.y > kBound && b.velocity.y > 0) || (b.position.y < -kBound && b.velocity.y < 0)) b.velocity.y = -b.velocity.y;
        if ((b.position.z > kBound && b.velocity.z > 0) || (b.position.z < -kBound && b.velocity.z < 0)) b.velocity.z = -b.velocity.z;
    }
}

void sys_life(World& w, ChunkView& v, void* user) {
    const auto& p = *static_cast<const ChurnParams*>(user);
    auto life = v.get<DeterminismLife>();
    const auto body = v.get_read<DeterminismBody>();
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        DeterminismLife& l = life[r];
        ++l.age;
        l.energy = std::min(1.0f, l.energy + 0.002f) - 0.0015f;  // regains a little each step, a child costs half
        if (l.age >= l.lifespan || l.energy <= 0.0f) { cb.destroy(ents[r]); continue; }
        if (l.age % 32 != 0) continue;
        const std::uint64_t h = rnd(p.seed, ents[r].id(), p.tick);
        if (h % 1000 >= p.birth_permille) continue;
        const Entity child = cb.create<DeterminismBody, DeterminismLife>();
        DeterminismBody b = body[r];
        b.velocity = schema::Vec3{unit(h, 10) * 8.0f, unit(h, 20) * 8.0f, unit(h, 30) * 8.0f};
        b.position.x += unit(h, 40);
        cb.set(child, b);
        l.energy *= 0.5f;
        cb.set(child, DeterminismLife{0, 200u + static_cast<std::uint32_t>((h >> 44) % 400u), l.energy});
        if ((h >> 54) % 4 == 0) cb.set(child, DeterminismLink{schema::EntityRef{ents[r].id()}, 0.0f});
    }
}

void sys_flags(World& w, ChunkView& v, void* user) {
    const auto& p = *static_cast<const ChurnParams*>(user);
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    const bool marked = v.archetype->has(type_id<DeterminismMark>());
    for (std::uint32_t r = 0; r < v.count; ++r) {
        const std::uint64_t h = rnd(p.seed ^ 0xF1A65EEDULL, ents[r].id(), p.tick);
        if (h % 131 == 0) cb.set_enabled(ents[r], !v.enabled(r));
        else if (h % 97 == 1) { if (marked) cb.remove(ents[r], type_id<DeterminismMark>()); else cb.add(ents[r], type_id<DeterminismMark>()); }
        else if (h % 211 == 2) cb.set_shared(ents[r], SharedValue{type_id<DeterminismGroup>(), (h >> 20) % 4});
    }
}

void sys_links(World& w, ChunkView& v, void*) {
    auto link = v.get<DeterminismLink>();
    const auto body = v.get_read<DeterminismBody>();
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        const Entity target = Entity::from_id(link[r].target.id);
        const DeterminismBody* tb = w.get_read<DeterminismBody>(target);
        if (tb == nullptr) { cb.remove(ents[r], type_id<DeterminismLink>()); continue; }  // the target is gone: so is the link
        const float dx = tb->position.x - body[r].position.x, dy = tb->position.y - body[r].position.y, dz = tb->position.z - body[r].position.z;
        link[r].distance2 = dx * dx + dy * dy + dz * dz;
    }
}

JAGE_SYSTEM("integrate", "ecs") {
    s.internal();
    s.reads<DeterminismBody>().writes<DeterminismBody>().doc("ecs-churn scenario: moves the bodies and bounces them at the bounds");
}
JAGE_SYSTEM("life", "ecs") {
    s.internal();
    s.reads<DeterminismBody, DeterminismLife>().writes<DeterminismLife>().doc("ecs-churn scenario: ages the entities, destroys the spent ones and creates children through the command buffer");
}
JAGE_SYSTEM("flags", "ecs") {
    s.internal();
    s.reads<DeterminismBody>().doc("ecs-churn scenario: toggles enabled bits, the mark tag and the shared group through the command buffer");
}
JAGE_SYSTEM("links", "ecs") {
    s.internal();
    s.reads<DeterminismBody, DeterminismLink>().writes<DeterminismLink>().doc("ecs-churn scenario: measures the distance to the linked entity, removes the link of a gone target");
}

class Churn final : public ScenarioRun {
public:
    Churn(World& w, std::uint64_t seed, std::size_t entities)
        : integrate_(w, QueryDesc{{type_id<DeterminismBody>()}, {}, {}, {}, false}),
          life_(w, QueryDesc{{type_id<DeterminismLife>(), type_id<DeterminismBody>()}, {}, {}, {}, false}),
          flags_(w, QueryDesc{{type_id<DeterminismBody>()}, {}, {}, {}, true}),
          links_(w, QueryDesc{{type_id<DeterminismLink>(), type_id<DeterminismBody>()}, {}, {}, {}, false}) {
        params_.seed = seed;
        params_.target = entities;
        // integrate writes bodies; life and flags then run in parallel; links reads random ones
        systems_.push_back(system_desc("integrate", &integrate_, &sys_integrate, &params_));
        systems_.push_back(system_desc("life", &life_, &sys_life, &params_));
        systems_.push_back(system_desc("flags", &flags_, &sys_flags, &params_));
        systems_.push_back(system_desc("links", &links_, &sys_links, &params_));
        const std::size_t beacons = entities / 20 + 1;
        std::vector<Entity> beacon;
        for (std::size_t i = 0; i < entities; ++i) {
            const std::uint64_t h = rnd(seed, i, 0xB0D1E5ULL);
            const DeterminismBody b{schema::Vec3{unit(h, 0) * kBound, unit(h, 10) * kBound, unit(h, 20) * kBound}, schema::Vec3{unit(h, 30) * 4.0f, unit(h, 40) * 4.0f, unit(h, 50) * 4.0f}};
            if (i < beacons) {
                beacon.push_back(w.create<DeterminismBody>());
                *w.get<DeterminismBody>(beacon.back()) = b;
                continue;
            }
            const Entity e = w.create<DeterminismBody, DeterminismLife>();
            *w.get<DeterminismBody>(e) = b;
            *w.get<DeterminismLife>(e) = DeterminismLife{static_cast<std::uint32_t>(h % 100u), 200u + static_cast<std::uint32_t>((h >> 7) % 400u), 0.5f + static_cast<float>((h >> 17) % 512u) / 1024.0f};
            if (i % 5 == 0) w.set(e, DeterminismLink{schema::EntityRef{beacon[(h >> 33) % beacon.size()].id()}, 0.0f});
        }
    }
    void before_step(World& w, std::uint64_t) override {
        params_.tick = w.tick();
        // births steer the population to the target (10 % per 32 steps of age at the target)
        const auto pop = static_cast<std::int64_t>(w.entity_count());
        const auto target = static_cast<std::int64_t>(params_.target);
        const std::int64_t permille = 100 + (target > 0 ? 600 * (target - pop) / target : 0);
        params_.birth_permille = static_cast<std::uint64_t>(std::clamp<std::int64_t>(permille, 0, 1000));
    }
    std::span<SystemDesc> systems() override { return systems_; }
private:
    Query integrate_, life_, flags_, links_;
    std::vector<SystemDesc> systems_;
    ChurnParams params_;
};

std::unique_ptr<ScenarioRun> create_churn(World& w, std::uint64_t seed, std::size_t entities) { return std::make_unique<Churn>(w, seed, entities); }

// ecs-integrate: the ECS benchmark as a scenario (integration only, no structural change).

void sys_bench_integrate(World&, ChunkView& v, void*) {
    auto pos = v.get<BenchPosition>();
    const auto vel = v.get_read<BenchVelocity>();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        schema::Vec3& p = pos[r].v;
        const schema::Vec3& d = vel[r].v;
        p.x += d.x * kDt;
        p.y += d.y * kDt;
        p.z += d.z * kDt;
        if (p.x > kBound) p.x -= 2 * kBound; else if (p.x < -kBound) p.x += 2 * kBound;
        if (p.y > kBound) p.y -= 2 * kBound; else if (p.y < -kBound) p.y += 2 * kBound;
        if (p.z > kBound) p.z -= 2 * kBound; else if (p.z < -kBound) p.z += 2 * kBound;
    }
}

JAGE_SYSTEM("bench-integrate", "ecs") {
    s.internal();
    s.reads<BenchPosition, BenchVelocity>().writes<BenchPosition>().doc("ecs-integrate scenario: integrates the positions with the velocities and wraps them at the bounds");
}

class Integrate final : public ScenarioRun {
public:
    Integrate(World& w, std::uint64_t seed, std::size_t entities) : query_(w, QueryDesc{{type_id<BenchPosition>(), type_id<BenchVelocity>()}, {}, {}, {}, false}) {
        systems_.push_back(system_desc("bench-integrate", &query_, &sys_bench_integrate));
        const TypeId types[] = {type_id<BenchPosition>(), type_id<BenchVelocity>()};
        for (std::size_t i = 0; i < entities; ++i) {
            const std::uint64_t h = rnd(seed, i, 0x1A7E6EULL);
            const Entity e = w.create(types);
            w.get<BenchPosition>(e)->v = schema::Vec3{unit(h, 0) * kBound, unit(h, 10) * kBound, unit(h, 20) * kBound};
            w.get<BenchVelocity>(e)->v = schema::Vec3{unit(h, 30) * 8.0f, unit(h, 40) * 8.0f, unit(h, 50) * 8.0f};
        }
    }
    void before_step(World&, std::uint64_t) override {}
    std::span<SystemDesc> systems() override { return systems_; }
private:
    Query query_;
    std::vector<SystemDesc> systems_;
};

std::unique_ptr<ScenarioRun> create_integrate(World& w, std::uint64_t seed, std::size_t entities) { return std::make_unique<Integrate>(w, seed, entities); }

// neo-load: the MMO load test at 30 Hz: two in five agents are clients steered by input, the others NPCs that chase.

constexpr float kNeoDt = 1.0f / 30.0f;
constexpr float kNeoBound = 200.0f;

struct NeoParams {
    std::uint64_t seed = 0;
    std::uint32_t tick = 0;
    std::vector<Entity> agents;  // every agent in creation order: targets come from it
};

void neo_bounce(const schema::Vec3& p, schema::Vec3& v) {
    if ((p.x > kNeoBound && v.x > 0) || (p.x < -kNeoBound && v.x < 0)) v.x = -v.x;
    if ((p.z > kNeoBound && v.z > 0) || (p.z < -kNeoBound && v.z < 0)) v.z = -v.z;
}

void sys_neo_input(World&, ChunkView& v, void* user) {
    const auto& p = *static_cast<const NeoParams*>(user);
    auto agent = v.get<NeoAgent>();
    const auto ents = v.entities();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        const std::uint64_t h = rnd(p.seed ^ 0x1A9C7ULL, ents[r].id(), p.tick / 6);  // a client's input changes five times a second
        agent[r].velocity = schema::Vec3{unit(h, 0) * 6.0f, 0.0f, unit(h, 10) * 6.0f};
    }
}

void sys_neo_chase(World& w, ChunkView& v, void* user) {
    const auto& p = *static_cast<const NeoParams*>(user);
    auto agent = v.get<NeoAgent>();
    auto target = v.get<NeoTarget>();
    const auto ents = v.entities();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (p.tick >= target[r].until && !p.agents.empty()) {
            const std::uint64_t h = rnd(p.seed ^ 0xC4A5EULL, ents[r].id(), p.tick);
            target[r].target = schema::EntityRef{p.agents[h % p.agents.size()].id()};
            target[r].until = p.tick + 60 + static_cast<std::uint32_t>((h >> 20) % 60);
        }
        const NeoAgent* t = w.get_read<NeoAgent>(Entity::from_id(target[r].target.id));
        if (t == nullptr || t == &agent[r]) continue;
        const float dx = t->position.x - agent[r].position.x, dz = t->position.z - agent[r].position.z;
        const float d = std::sqrt(dx * dx + dz * dz);
        if (d > 1.0f) agent[r].velocity = schema::Vec3{dx / d * 4.0f, 0.0f, dz / d * 4.0f};
    }
}

void sys_neo_move(World&, ChunkView& v, void*) {
    auto agent = v.get<NeoAgent>();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        NeoAgent& a = agent[r];
        a.position.x += a.velocity.x * kNeoDt;
        a.position.z += a.velocity.z * kNeoDt;
        neo_bounce(a.position, a.velocity);
        if (a.cooldown > 0) --a.cooldown;
    }
}

void sys_neo_fire(World& w, ChunkView& v, void* user) {
    const auto& p = *static_cast<const NeoParams*>(user);
    const auto agent = v.get_read<NeoAgent>();
    const auto health = v.get_read<NeoHealth>();
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (agent[r].cooldown != 0 || health[r].hp <= 0.0f || p.agents.empty()) continue;
        const std::uint64_t h = rnd(p.seed ^ 0xF12EULL, ents[r].id(), p.tick);
        const Entity at = p.agents[h % p.agents.size()];
        const NeoAgent* t = w.get_read<NeoAgent>(at);
        if (t == nullptr || t->team == agent[r].team) continue;
        const float dx = t->position.x - agent[r].position.x, dz = t->position.z - agent[r].position.z;
        const float d = std::sqrt(dx * dx + dz * dz);
        if (d < 1.0f || d > 60.0f) continue;
        const Entity shot = cb.create<NeoShot>();
        cb.set(shot, NeoShot{agent[r].position, schema::Vec3{dx / d * 40.0f, 0.0f, dz / d * 40.0f}, schema::EntityRef{at.id()}, static_cast<std::uint32_t>(d / 40.0f / kNeoDt) + 2u});
        NeoAgent next = agent[r];
        next.cooldown = 15 + static_cast<std::uint32_t>((h >> 32) % 30);
        cb.set(ents[r], next);
    }
}

void sys_neo_shots(World& w, ChunkView& v, void*) {
    auto shot = v.get<NeoShot>();
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        NeoShot& s = shot[r];
        s.position.x += s.velocity.x * kNeoDt;
        s.position.z += s.velocity.z * kNeoDt;
        const Entity target = Entity::from_id(s.target.id);
        const NeoAgent* t = w.get_read<NeoAgent>(target);
        const NeoHealth* th = w.get_read<NeoHealth>(target);
        bool hit = false;
        if (t != nullptr && th != nullptr && th->hp > 0.0f) {
            const float dx = t->position.x - s.position.x, dz = t->position.z - s.position.z;
            hit = dx * dx + dz * dz < 2.25f;
            if (hit) cb.set(target, NeoHealth{th->hp - 25.0f, th->hp - 25.0f <= 0.0f ? 90u : 0u});
        }
        if (hit || s.ttl == 0) cb.destroy(ents[r]);
        else --s.ttl;
    }
}

void sys_neo_respawn(World& w, ChunkView& v, void* user) {
    const auto& p = *static_cast<const NeoParams*>(user);
    auto health = v.get<NeoHealth>();
    const auto agent = v.get_read<NeoAgent>();
    const auto ents = v.entities();
    CommandBuffer& cb = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        if (health[r].hp > 0.0f) continue;
        if (health[r].respawn > 1) { --health[r].respawn; continue; }
        health[r] = NeoHealth{100.0f, 0};
        const std::uint64_t h = rnd(p.seed ^ 0x5EA7ULL, ents[r].id(), p.tick);
        NeoAgent moved = agent[r];
        moved.position = schema::Vec3{unit(h, 0) * kNeoBound, 0.0f, unit(h, 10) * kNeoBound};
        cb.set(ents[r], moved);
    }
}

JAGE_SYSTEM("neo-input", "ecs") { s.internal(); s.reads<NeoAgent, NeoClient>().writes<NeoAgent>().doc("neo-load scenario: client input steers the clients"); }
JAGE_SYSTEM("neo-chase", "ecs") { s.internal(); s.reads<NeoAgent, NeoTarget>().writes<NeoAgent, NeoTarget>().doc("neo-load scenario: NPCs choose a target now and then and run at it"); }
JAGE_SYSTEM("neo-move", "ecs") { s.internal(); s.reads<NeoAgent>().writes<NeoAgent>().doc("neo-load scenario: moves the agents and bounces them at the bounds"); }
JAGE_SYSTEM("neo-fire", "ecs") { s.internal(); s.reads<NeoAgent, NeoHealth>().doc("neo-load scenario: agents fire at an agent of the other team in range, projectiles through the command buffer"); }
JAGE_SYSTEM("neo-shots", "ecs") { s.internal(); s.reads<NeoShot, NeoAgent, NeoHealth>().writes<NeoShot>().doc("neo-load scenario: projectiles fly, hit and damage through the command buffer, expire"); }
JAGE_SYSTEM("neo-respawn", "ecs") { s.internal(); s.reads<NeoHealth, NeoAgent>().writes<NeoHealth>().doc("neo-load scenario: dead agents wait and return at a new place"); }

class Neo final : public ScenarioRun {
public:
    Neo(World& w, std::uint64_t seed, std::size_t agents)
        : input_(w, QueryDesc{{type_id<NeoAgent>(), type_id<NeoClient>()}, {}, {}, {}, false}),
          chase_(w, QueryDesc{{type_id<NeoAgent>(), type_id<NeoTarget>()}, {}, {}, {}, false}),
          move_(w, QueryDesc{{type_id<NeoAgent>()}, {}, {}, {}, false}),
          fire_(w, QueryDesc{{type_id<NeoAgent>(), type_id<NeoHealth>()}, {}, {}, {}, false}),
          shots_(w, QueryDesc{{type_id<NeoShot>()}, {}, {}, {}, false}),
          respawn_(w, QueryDesc{{type_id<NeoHealth>(), type_id<NeoAgent>()}, {}, {}, {}, false}) {
        params_.seed = seed;
        // input and chase steer, move integrates; fire, shots and respawn run against the moved state
        systems_.push_back(system_desc("neo-input", &input_, &sys_neo_input, &params_));
        systems_.push_back(system_desc("neo-chase", &chase_, &sys_neo_chase, &params_));
        systems_.push_back(system_desc("neo-move", &move_, &sys_neo_move, &params_));
        systems_.push_back(system_desc("neo-fire", &fire_, &sys_neo_fire, &params_));
        systems_.push_back(system_desc("neo-shots", &shots_, &sys_neo_shots, &params_));
        systems_.push_back(system_desc("neo-respawn", &respawn_, &sys_neo_respawn, &params_));
        for (std::size_t i = 0; i < agents; ++i) {
            const std::uint64_t h = rnd(seed, i, 0xAE0ULL);
            const bool client = i % 5 < 2;
            const Entity e = client ? w.create<NeoAgent, NeoHealth, NeoClient>() : w.create<NeoAgent, NeoHealth, NeoTarget>();
            *w.get<NeoAgent>(e) = NeoAgent{schema::Vec3{unit(h, 0) * kNeoBound, 0.0f, unit(h, 10) * kNeoBound}, schema::Vec3{}, static_cast<std::uint32_t>(i % 2), static_cast<std::uint32_t>((h >> 30) % 30)};
            params_.agents.push_back(e);
        }
    }
    void before_step(World& w, std::uint64_t) override { params_.tick = w.tick(); }
    std::span<SystemDesc> systems() override { return systems_; }
private:
    Query input_, chase_, move_, fire_, shots_, respawn_;
    std::vector<SystemDesc> systems_;
    NeoParams params_;
};

std::unique_ptr<ScenarioRun> create_neo(World& w, std::uint64_t seed, std::size_t entities) { return std::make_unique<Neo>(w, seed, entities); }


// Runs the job pool with `workers` for its lifetime and restores the caller's pool afterwards.
class PoolOverride {
public:
    explicit PoolOverride(unsigned workers) : was_(jobs::started()), previous_(jobs::worker_count()) {
        if (was_) jobs::stop();
        jobs::start(workers);
    }
    ~PoolOverride() {
        jobs::stop();
        if (was_) jobs::start(previous_);
    }
    PoolOverride(const PoolOverride&) = delete;
    PoolOverride& operator=(const PoolOverride&) = delete;
private:
    bool was_;
    unsigned previous_;
};

void add_parts(std::vector<LocateEntry>& out, std::string_view stage, const World& w) {
    for (const auto world_digest = hash_world(w); const WorldHashPart& p : world_digest.parts) out.push_back(LocateEntry{std::string(stage), std::string(p.name), p.hash});
}

// "4 workers" (phases on the pool), "inline, 18 workers", "second process, 18 workers" (Auto)
std::string run_label(unsigned workers, bool second_process, PhaseExecution x) {
    std::string s = std::to_string(workers) + (workers == 1 ? " worker" : " workers");
    if (x == PhaseExecution::Inline) s = "inline, " + s;
    return second_process ? "second process, " + s : s;
}

// the second process: `<prefix> run|locate --scenario ... ` and its output lines
bool run_child(const DeterminismOptions& o, std::string_view scenario, std::string_view sub, std::uint64_t step, std::vector<std::string>& lines, std::string& error) {
    if (o.second_process.empty()) { error = "no second process configured"; return false; }
    std::vector<std::string> args(o.second_process.begin() + 1, o.second_process.end());
    args.emplace_back(sub);
    args.insert(args.end(), {"--scenario", std::string(scenario), "--seed", std::to_string(o.scenario.seed), "--entities", std::to_string(o.scenario.entities),
                             "--steps", std::to_string(o.scenario.steps), "--workers", "0", "--execution", "auto"});
    if (sub == "locate") { args.emplace_back("--step"); args.push_back(std::to_string(step)); }
    std::vector<std::string_view> views(args.begin(), args.end());
    platform::ProcessResult r;
    if (!platform::run_process(platform::ProgramClass::Engine, o.second_process[0], views, r)) { error = "the second process did not start: " + o.second_process[0]; return false; }
    if (r.exit_code != 0) { error = "the second process exited with " + std::to_string(r.exit_code) + ": " + r.stderr_text; return false; }
    lines.clear();
    std::size_t at = 0;
    while (at < r.stdout_text.size()) {
        const std::size_t nl = r.stdout_text.find('\n', at);
        const std::size_t end = nl == std::string::npos ? r.stdout_text.size() : nl;
        if (end > at) lines.emplace_back(r.stdout_text.substr(at, end - at));
        at = end + 1;
    }
    return true;
}

bool parse_u64(std::string_view s, std::uint64_t& v, int base = 10) {
    if (base == 16 && s.starts_with("0x")) s.remove_prefix(2);
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    return ec == std::errc() && p == s.data() + s.size();
}

// a line of the second process with control bytes escaped, so a text-mode "\r" is visible
std::string quoted(std::string_view line) {
    std::string out = "\"";
    for (const char c : line.substr(0, 120)) {
        if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) { char hex[8]; std::snprintf(hex, sizeof hex, "\\x%02x", static_cast<unsigned>(static_cast<unsigned char>(c))); out += hex; }
        else out += c;
    }
    return out + "\"";
}

// "workers <n>" first, then one line per entry
bool parse_workers(const std::vector<std::string>& lines, unsigned& workers, std::string& error) {
    std::uint64_t n = 0;
    if (!lines.empty() && lines[0].starts_with("workers ") && parse_u64(std::string_view(lines[0]).substr(8), n)) {
        workers = static_cast<unsigned>(n);
        return true;
    }
    error = lines.empty() ? "the second process printed nothing" : "the second process printed no worker count: " + quoted(lines[0]);
    return false;
}

}  // namespace

ScenarioRegistration::ScenarioRegistration(const Scenario& s) noexcept {
    auto& r = registry();
    r.push_back(s);
    std::sort(r.begin(), r.end(), [](const Scenario& a, const Scenario& b) { return a.name < b.name; });
}
std::span<const Scenario> scenarios() noexcept { return registry(); }
const Scenario* find_scenario(std::string_view name) noexcept {
    for (const Scenario& s : registry()) if (s.name == name) return &s;
    return nullptr;
}

std::string hash_text(std::uint64_t h) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(h));
    return buf;
}

void step_world(World& w, ScenarioRun& run, std::uint64_t step) {
    w.advance_tick();
    run.before_step(w, step);
    run_systems(w, run.systems());
    w.playback();
}

std::vector<std::uint64_t> run_scenario(const Scenario& s, const ScenarioOptions& o, unsigned* workers_used) {
    const PoolOverride pool(o.workers);
    if (workers_used != nullptr) *workers_used = jobs::worker_count();
    std::vector<std::uint64_t> hashes;
    hashes.reserve(static_cast<std::size_t>(o.steps) + 1);
    World w;
    w.set_phase_execution(o.execution);
    const std::unique_ptr<ScenarioRun> run = s.create(w, o.seed, o.entities);
    hashes.push_back(world_hash(w));
    for (std::uint64_t k = 1; k <= o.steps; ++k) {
        step_world(w, *run, k);
        hashes.push_back(world_hash(w));
    }
    return hashes;
}

std::vector<LocateEntry> locate_step(const Scenario& s, const ScenarioOptions& o, std::uint64_t step, unsigned* workers_used) {
    const PoolOverride pool(o.workers);
    if (workers_used != nullptr) *workers_used = jobs::worker_count();
    std::vector<LocateEntry> out;
    World w;
    w.set_phase_execution(o.execution);
    const std::unique_ptr<ScenarioRun> run = s.create(w, o.seed, o.entities);
    if (step == 0) { add_parts(out, "setup", w); return out; }
    for (std::uint64_t k = 1; k < step; ++k) step_world(w, *run, k);
    w.advance_tick();
    run->before_step(w, step);
    add_parts(out, "before-step", w);
    const std::span<SystemDesc> systems = run->systems();
    for (std::size_t i = 0; i < systems.size(); ++i) {
        run_systems(w, systems.subspan(i, 1));  // one system at a time: its commands stay pending until the playback, as in the phase
        add_parts(out, systems[i].name, w);
    }
    w.playback();
    add_parts(out, "playback", w);
    return out;
}

DeterminismReport check_determinism(const Scenario& s, const DeterminismOptions& o) {
    DeterminismReport rep;
    if (jobs::outstanding() != 0) { rep.error = "the job pool is busy (" + std::to_string(jobs::outstanding()) + " jobs queued or running): the harness restarts the pool, run it when the pool is idle"; return rep; }
    const std::uint64_t errors_before = core::diagnostic_counts().error;
    struct Run { std::string label; std::vector<std::uint64_t> hashes; unsigned workers = 0; bool child = false; PhaseExecution execution = PhaseExecution::Auto; };
    std::vector<Run> runs;
    // phases on the pool for every worker count, so it reaches every phase; then every phase inline
    const auto add_run = [&](unsigned workers, PhaseExecution x) {
        ScenarioOptions so = o.scenario;
        so.workers = workers;
        so.execution = x;
        Run r;
        r.execution = x;
        r.hashes = run_scenario(s, so, &r.workers);
        r.label = run_label(r.workers, false, x);
        runs.push_back(std::move(r));
    };
    for (const unsigned workers : o.workers) add_run(workers, PhaseExecution::Parallel);
    if (o.inline_run) add_run(0, PhaseExecution::Inline);
    if (const std::uint64_t errors = core::diagnostic_counts().error - errors_before; errors != 0) {
        rep.error = "the scenario emitted " + std::to_string(errors) + " Error diagnostics (manual chapter 06, \"Determinism\": a placeholder from another scope or recordings outside a CommandScope break the contract)";
        return rep;
    }
    // report the reference run's final hash even when the second process fails below
    if (!runs.empty() && !runs[0].hashes.empty()) rep.final_hash = runs[0].hashes.back();
    if (!o.second_process.empty()) {
        std::vector<std::string> lines;
        Run r;
        r.child = true;
        if (!run_child(o, s.name, "run", 0, lines, rep.error)) return rep;
        if (!parse_workers(lines, r.workers, rep.error)) return rep;
        for (std::size_t i = 1; i < lines.size(); ++i) {
            const std::string_view line = lines[i];
            const std::size_t sp = line.find(' ');
            std::uint64_t h = 0;
            if (sp == std::string_view::npos || !parse_u64(line.substr(sp + 1), h, 16)) { rep.error = "the second process printed a malformed line: " + quoted(line); return rep; }
            r.hashes.push_back(h);
        }
        r.label = run_label(r.workers, true, PhaseExecution::Auto);
        runs.push_back(std::move(r));
    }
    for (const Run& r : runs) rep.runs.push_back(r.label);
    if (runs.empty()) { rep.error = "no runs"; return rep; }
    const Run& ref = runs[0];
    for (std::size_t i = 1; i < runs.size(); ++i) {
        const Run& r = runs[i];
        const std::size_t n = std::min(ref.hashes.size(), r.hashes.size());
        std::size_t k = 0;
        while (k < n && ref.hashes[k] == r.hashes[k]) ++k;
        if (k == n && ref.hashes.size() == r.hashes.size()) continue;
        rep.reference = ref.label;
        rep.diverging = r.label;
        rep.step = k;
        // replay both to the step and compare the parts stage by stage
        ScenarioOptions so = o.scenario;
        so.workers = ref.workers;
        so.execution = ref.execution;
        const std::vector<LocateEntry> a = locate_step(s, so, k);
        std::vector<LocateEntry> b;
        if (r.child) {
            std::vector<std::string> lines;
            unsigned w = 0;
            if (!run_child(o, s.name, "locate", k, lines, rep.error) || !parse_workers(lines, w, rep.error)) return rep;
            for (std::size_t li = 1; li < lines.size(); ++li) {
                const std::string& line = lines[li];
                const std::size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? std::string::npos : line.find('\t', t1 + 1);
                std::uint64_t h = 0;
                if (t2 == std::string::npos || !parse_u64(std::string_view(line).substr(t2 + 1), h, 16)) { rep.error = "the second process printed a malformed line: " + quoted(line); return rep; }
                b.push_back(LocateEntry{line.substr(0, t1), line.substr(t1 + 1, t2 - t1 - 1), h});
            }
        } else {
            so.workers = r.workers;
            so.execution = r.execution;
            b = locate_step(s, so, k);
        }
        rep.system = "not reproduced";
        for (std::size_t e = 0; e < a.size() || e < b.size(); ++e) {
            if (e < a.size() && e < b.size() && a[e].stage == b[e].stage && a[e].part == b[e].part && a[e].hash == b[e].hash) continue;
            const LocateEntry& x = e < a.size() ? a[e] : b[e];
            rep.system = x.stage;
            rep.component = x.part;
            break;
        }
        return rep;
    }
    rep.identical = true;
    return rep;
}

namespace {

struct WorldArgs {
    std::string scenario = "ecs-churn";
    ScenarioOptions options;
    std::vector<unsigned> workers{1, 2, 4, 8, 0};
    bool workers_given = false;
    std::uint64_t step = 0;
    unsigned processes = 2;
    std::string file;
    bool scenario_given = false;
    bool execution_given = false;  // determinism sets it per run: refused there
};

bool parse_world_args(std::span<const std::string_view> args, WorldArgs& a) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view k = args[i];
        const bool has_value = i + 1 < args.size();
        std::uint64_t v = 0;
        if (k == "--scenario" && has_value) { a.scenario = std::string(args[++i]); a.scenario_given = true; }
        else if (k == "--seed" && has_value && parse_u64(args[i + 1], v)) { a.options.seed = v; ++i; }
        else if (k == "--entities" && has_value && parse_u64(args[i + 1], v)) { a.options.entities = static_cast<std::size_t>(v); ++i; }
        else if (k == "--steps" && has_value && parse_u64(args[i + 1], v)) { a.options.steps = v; ++i; }
        else if (k == "--step" && has_value && parse_u64(args[i + 1], v)) { a.step = v; ++i; }
        else if (k == "--processes" && has_value && parse_u64(args[i + 1], v) && (v == 1 || v == 2)) { a.processes = static_cast<unsigned>(v); ++i; }
        else if (k == "--execution" && has_value && parse_phase_execution(args[i + 1], a.options.execution)) { a.execution_given = true; ++i; }
        else if (k == "--workers" && has_value) {
            a.workers.clear();
            std::string_view list = args[++i];
            while (!list.empty()) {
                const std::size_t comma = list.find(',');
                const std::string_view item = list.substr(0, comma);
                if (item == "hw") a.workers.push_back(0);
                else if (parse_u64(item, v)) a.workers.push_back(static_cast<unsigned>(v));
                else return false;
                list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
            }
            if (a.workers.empty()) return false;
            a.options.workers = a.workers[0];
            a.workers_given = true;
        } else if (!k.starts_with("--") && a.file.empty()) {
            a.file = std::string(k);
        } else {
            return false;
        }
    }
    if (!a.workers_given) a.options.workers = 0;
    return true;
}

void print_hash(const WorldHash& h, std::uint32_t tick, std::size_t entities) {
    std::printf("world-hash %s tick %u entities %zu\n", hash_text(h.value).c_str(), tick, entities);
    for (const WorldHashPart& p : h.parts) std::printf("  %-24.*s %s\n", static_cast<int>(p.name.size()), p.name.data(), hash_text(p.hash).c_str());
}

int cmd_world(std::span<const std::string_view> args) {
    constexpr const char* kUsage = "world audit <project> <scene-or-world> [--json] | world hash <baked-or-snapshot-file> | world snapshot|restore|fork ... | world hash|run|locate|determinism [--scenario <name>] [--seed <n>] [--entities <n>] [--steps <n>] [--step <n>] [--workers <n,n,...|hw>] [--execution auto|inline|parallel] [--processes 1|2] | world scenarios";
    if (args.empty()) { core::emit(core::Severity::Error, "ecs", kUsage); return 2; }
    const std::string_view sub = args[0];
    if (sub == "audit") {
        if (audit_command != nullptr) return audit_command(args.subspan(1));
        core::emit(core::Severity::Error, "ecs", "world audit requires the editor profile");
        return 2;
    }
    if (sub == "snapshot" || sub == "restore" || sub == "fork") {
        // the time domain (engine/sim) implements them: they capture the clock too
        if (const WorldCommandExtension ext = world_command_extension()) return ext(sub, args.subspan(1));
        core::emit(core::Severity::Error, "ecs", "world " + std::string(sub) + ": this binary does not link the time domain (engine/sim)");
        return 2;
    }
    WorldArgs a;
    if (!parse_world_args(args.subspan(1), a)) { core::emit(core::Severity::Error, "ecs", kUsage); return 2; }
    if (sub == "scenarios") {
        for (const Scenario& s : scenarios()) std::printf("%-16.*s %.*s\n", static_cast<int>(s.name.size()), s.name.data(), static_cast<int>(s.summary.size()), s.summary.data());
        return 0;
    }
    if (sub == "hash" && !a.file.empty() && !a.scenario_given) {
        platform::MappedFile mapped;
        if (!mapped.open(a.file)) { core::emit(core::Severity::Error, "ecs", "world hash: cannot open the baked chunk or snapshot file"); return 1; }
        World w;
        if (mapped.bytes().size() >= 8 && std::memcmp(mapped.bytes().data(), "JAGESNAP", 8) == 0) {
            // a world snapshot: the restored world's hash equals the captured world's hash
            std::string error;
            const std::shared_ptr<const Snapshot> snap = Snapshot::open(std::vector<std::uint8_t>(mapped.bytes().begin(), mapped.bytes().end()), error);
            if (snap == nullptr || !restore(w, *snap, error)) { core::emit(core::Severity::Error, "ecs", "world hash: " + error); return 1; }
        } else if (!load_baked(w, mapped.bytes())) {
            return 1;
        }
        print_hash(hash_world(w), w.tick(), w.entity_count());
        return 0;
    }
    const Scenario* s = find_scenario(a.scenario);
    if (s == nullptr) { core::emit(core::Severity::Error, "ecs", "world: unknown scenario (jage world scenarios lists them)"); return 2; }
    if (sub == "hash") {
        const PoolOverride pool(a.options.workers);
        World w;
        w.set_phase_execution(a.options.execution);
        const std::unique_ptr<ScenarioRun> run = s->create(w, a.options.seed, a.options.entities);
        for (std::uint64_t k = 1; k <= a.options.steps; ++k) step_world(w, *run, k);
        print_hash(hash_world(w), w.tick(), w.entity_count());
        return 0;
    }
    if (sub == "run") {
        unsigned used = 0;
        const std::uint64_t errors_before = core::diagnostic_counts().error;
        const std::vector<std::uint64_t> hashes = run_scenario(*s, a.options, &used);
        if (core::diagnostic_counts().error != errors_before) { core::emit(core::Severity::Error, "ecs", "world run: the scenario emitted Error diagnostics"); return 1; }
        std::string out = "workers " + std::to_string(used) + "\n";
        for (std::size_t k = 0; k < hashes.size(); ++k) out += std::to_string(k) + " " + hash_text(hashes[k]) + "\n";
        std::fputs(out.c_str(), stdout);
        return 0;
    }
    if (sub == "locate") {
        unsigned used = 0;
        const std::vector<LocateEntry> entries = locate_step(*s, a.options, a.step, &used);
        std::string out = "workers " + std::to_string(used) + "\n";
        for (const LocateEntry& e : entries) out += e.stage + "\t" + e.part + "\t" + hash_text(e.hash) + "\n";
        std::fputs(out.c_str(), stdout);
        return 0;
    }
    if (sub == "determinism") {
        if (a.execution_given) { core::emit(core::Severity::Error, "ecs", "world determinism runs every worker count on the pool and once inline: --execution is for hash, run and locate"); return 2; }
        DeterminismOptions o;
        o.scenario = a.options;
        o.workers = a.workers;
        if (a.processes == 2) o.second_process = {platform::executable_path(), "world"};
        const DeterminismReport r = check_determinism(*s, o);
        std::printf("determinism %.*s: seed %llu, %zu entities, %llu steps\n", static_cast<int>(s->name.size()), s->name.data(), static_cast<unsigned long long>(o.scenario.seed), o.scenario.entities, static_cast<unsigned long long>(o.scenario.steps));
        for (const std::string& label : r.runs) std::printf("  run: %s\n", label.c_str());
        if (!r.error.empty()) { core::emit(core::Severity::Error, "ecs", "world determinism: " + r.error); return 1; }
        if (r.identical) { std::printf("identical: every run has the same hash after every step, final %s\n", hash_text(r.final_hash).c_str()); return 0; }
        std::printf("DIVERGED: %s and %s differ first at step %llu, after %s, in %s\n", r.reference.c_str(), r.diverging.c_str(), static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.empty() ? "(no part)" : r.component.c_str());
        return 1;
    }
    core::emit(core::Severity::Error, "ecs", kUsage);
    return 2;
}

// test-scene probe: 200 steps of ecs-churn with 500 entities hash the same with 1 and 4 workers
bool probe_determinism() {
    DeterminismOptions o;
    o.scenario.entities = 500;
    o.scenario.steps = 200;
    o.workers = {1, 4};
    const Scenario* s = find_scenario("ecs-churn");
    return s != nullptr && check_determinism(*s, o).identical;
}

}  // namespace
}  // namespace jage::ecs

JAGE_TEST_SCENE_PROBE("determinism-worker-counts", "ecs", &jage::ecs::probe_determinism);
static const jage::ecs::ScenarioRegistration jage_churn_scenario{jage::ecs::Scenario{
    "ecs-churn", "parallel systems move, age, kill, spawn, flag, regroup and link entities through command buffers", &jage::ecs::create_churn}};
static const jage::ecs::ScenarioRegistration jage_integrate_scenario{jage::ecs::Scenario{
    "ecs-integrate", "the ECS benchmark: one system integrates the positions of N entities with their velocities, no structural change",
    &jage::ecs::create_integrate}};
static const jage::ecs::ScenarioRegistration jage_neo_scenario{jage::ecs::Scenario{
    "neo-load", "the MMO load test at 30 Hz: clients steered by input and NPCs that chase fire projectiles through command buffers, take damage and respawn (entities: agents)",
    &jage::ecs::create_neo}};
JAGE_COMMAND("world", "ecs", "audit a saved scene or streamed world, hash a world (baked chunks, a snapshot or a scenario after N steps), run and compare scenarios across worker counts, inline phases and processes, capture, restore and fork world snapshots",
             "audit <project> <scene-or-world> [--json] | hash <baked-or-snapshot-file> | snapshot --scenario <name> [--seed <n>] [--entities <n>] [--hz <n>] [--epoch <UTC>] [--steps <n>] [--workers <n>] --out <file> | restore <file> [--steps <n>] [--seed <n>] [--workers <n>] [--hashes] | fork <file> [--forks <n>] [--steps <n>] [--diverge] [--workers <n>] | hash|run|locate|determinism [--scenario <name>] [--seed <n>] [--entities <n>] [--steps <n>] [--step <n>] [--workers <n,...|hw>] [--execution auto|inline|parallel] [--processes 1|2] | scenarios",
             &jage::ecs::cmd_world, None,
             {.values = "scenario seed entities hz epoch steps workers forks step execution processes", .paths = "out", .flags = "json hashes diverge"});
