// The physics test scene, the server benchmark, the CLI twin (`jage physics`, MCP `cli.physics`) and the test-scene probes.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/csg/body.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

namespace jage::physics {
int cmd_physics_blocks(std::span<const std::string_view> args);  // blocks_bench.cpp
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace dm = core::detmath;

constexpr float kGravity = 9.81f;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 rotate(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const float s = q.w;
    const Vec3 c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const Vec3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return add(v, add(scale(c1, 2 * s), scale(c2, 2)));
}

// the analytic swell the scene floats on: the ocean hands a sampler like it to its own buoyancy
float water(float x, float z, double t) {
    const double dx = static_cast<double>(x), dz = static_cast<double>(z);
    return static_cast<float>(0.2 * dm::sin(0.5 * dx + 1.2 * t) + 0.1 * dm::sin(0.7 * dz + 0.8 * t + 0.15 * dx));
}

struct Scene {
    ecs::Entity boat, dock, tower, gate;
    std::vector<ecs::Entity> crates;
    Vec3 character{-2.5f, 0.75f, 11.0f};
    float character_vy = 0;
    bool character_grounded = false;
    float max_roll = 0, max_pitch = 0;
    std::uint32_t collisions = 0, exits = 0, triggers = 0;
    bool boat_hit_dock = false;
    bool motor = true;
};

constexpr Vec3 kFloats[4] = {{-0.8f, -0.4f, -1.8f}, {0.8f, -0.4f, -1.8f}, {-0.8f, -0.4f, 1.8f}, {0.8f, -0.4f, 1.8f}};
constexpr float kBoatMass = 800;

ecs::Entity box_at(ecs::World& w, Vec3 at, Vec3 size, bool trigger = false) {
    const ecs::Entity e = w.create<scene::Transform, Collider>();
    w.get<scene::Transform>(e)->position = at;
    Collider& c = *w.get<Collider>(e);
    c.shape = ShapeKind::Box;
    c.size = size;
    c.trigger = trigger;
    return e;
}

void build(ecs::World& w, Scene& s) {
    link_physics_components();
    csg::link_csg_components();
    s.boat = w.create<scene::Transform, RigidBody, Collider>();
    w.get<scene::Transform>(s.boat)->position = {0, 0.1f, -20};
    RigidBody& rb = *w.get<RigidBody>(s.boat);
    rb.mass = kBoatMass;
    rb.center_of_mass = {0, -0.25f, 0};
    rb.linear_damping = 0.05f;
    rb.angular_damping = 0.3f;
    w.get<Collider>(s.boat)->size = {2.0f, 0.8f, 4.5f};
    // the dock: a CsgBody slab with a mooring notch carved out, its collider the CSG result's triangles
    s.dock = w.create<scene::Transform, csg::CsgBody, Collider>();
    w.get<scene::Transform>(s.dock)->position = {0, 0.1f, 12};
    // CSG reads the body's LocalToWorld for the tool's pose; before the first step the transform system has not written it
    w.add(s.dock, ecs::type_id<scene::LocalToWorld>());
    w.get<scene::LocalToWorld>(s.dock)->value = scene::local_matrix(*w.get_read<scene::Transform>(s.dock));
    csg::CsgBody& cb = *w.get<csg::CsgBody>(s.dock);
    cb.source = {csg::CsgShapeKind::Box, {6, 1.2f, 4}, 24, {}};
    w.get<Collider>(s.dock)->shape = ShapeKind::Csg;
    (void)csg::carve(w, s.dock, csg::CsgOp::Subtract, csg::CsgShape{csg::CsgShapeKind::Box, {1.2f, 1.6f, 1.2f}, 24, {}}, csg::Mat4d::translation({2.6, 0.1, 13.6}));
    csg::update(w, true);
    s.tower = box_at(w, {14, 15, 12}, {8, 30, 8});
    s.gate = box_at(w, {0, 1, 0}, {8, 4, 1}, true);
    for (int i = 0; i < 3; ++i) {
        const ecs::Entity c = box_at(w, {-1.5f + 1.5f * static_cast<float>(i), 3.0f + 0.7f * static_cast<float>(i), 13}, {0.6f, 0.6f, 0.6f});
        w.add(c, ecs::type_id<RigidBody>());
        w.get<RigidBody>(c)->mass = 20;
        s.crates.push_back(c);
    }
}

// the game's step: buoyancy and the motor as forces at points, the character's move, the events
void game_step(ecs::World& w, Scene& s, const sim::Tick& tick) {
    const scene::Transform& tr = *w.get_read<scene::Transform>(s.boat);
    const double t = tick.elapsed;
    const float per_point = kBoatMass * kGravity / 4 / 0.3f;  // floats at 0.3 m depth per point
    for (const Vec3& local : kFloats) {
        const Vec3 p = add(tr.position, rotate(tr.rotation, local));
        const float depth = water(p.x, p.z, t) - p.y;
        if (depth <= 0) continue;
        const Vec3 v = velocity_at(w, s.boat, p);
        const Vec3 f{-60 * v.x, per_point * std::min(depth, 0.8f) - 500 * v.y, -60 * v.z};
        add_force_at(w, s.boat, f, p);
    }
    if (s.motor) add_force_at(w, s.boat, rotate(tr.rotation, {0, 0, 2600}), add(tr.position, rotate(tr.rotation, {0, -0.3f, -2.0f})));
    const float dt = static_cast<float>(tick.dt);
    s.character_vy = s.character_grounded ? 0 : s.character_vy - kGravity * dt;
    MoveSettings ms;
    // the character walks along the dock and stops short of its end
    const float walk = s.character.x < 1.5f ? 1.0f : 0.0f;
    const MoveResult m = move(w, s.character, {walk * dt, s.character_vy * dt, 0}, ms);
    s.character = m.position;
    s.character_grounded = m.grounded;
    for (const ContactEvent& e : take_events(w)) {
        if (e.kind == ContactEvent::Kind::CollisionEnter) {
            ++s.collisions;
            if ((e.a == s.boat && e.b == s.dock) || (e.a == s.dock && e.b == s.boat)) { s.boat_hit_dock = true; s.motor = false; }
        } else if (e.kind == ContactEvent::Kind::CollisionExit) ++s.exits;
        else if (e.kind == ContactEvent::Kind::TriggerEnter) ++s.triggers;
    }
    if (tick.step > static_cast<std::uint64_t>(3.0 / tick.dt)) {
        const double qx = static_cast<double>(tr.rotation.x), qy = static_cast<double>(tr.rotation.y), qz = static_cast<double>(tr.rotation.z), qw = static_cast<double>(tr.rotation.w);
        const float roll = static_cast<float>(dm::asin(std::clamp(2.0 * (qw * qz + qx * qy), -1.0, 1.0)) * 180.0 / 3.14159265358979);
        const float pitch = static_cast<float>(dm::asin(std::clamp(2.0 * (qw * qx - qy * qz), -1.0, 1.0)) * 180.0 / 3.14159265358979);
        s.max_roll = std::max(s.max_roll, std::fabs(roll));
        s.max_pitch = std::max(s.max_pitch, std::fabs(pitch));
    }
}

}  // namespace

SceneReport run_scene(std::uint32_t steps, std::uint32_t base_hz, std::uint32_t parallel_bodies) {
    SceneReport r;
    ecs::World w;
    Scene s;
    build(w, s);
    // made after the scene so no entity id of the scene moves
    if (parallel_bodies != 0) w.get<PhysicsSettings>(w.create<PhysicsSettings>())->parallel_bodies = parallel_bodies;
    {
        sim::Simulation sim(w, base_hz);
        sim::System game;
        game.name = "physics.scene";
        game.subsystem = "physics";
        game.group = sim::Group::Simulation;
        game.user = &s;
        game.main = [](ecs::World& world, const sim::Tick& tick, void* user) { game_step(world, *static_cast<Scene*>(user), tick); };
        std::string error;
        if (sim.add(std::move(game), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "physics", error); return r; }
        const std::int64_t t0 = platform::monotonic_ns();
        r.steps = static_cast<std::uint32_t>(sim.run(steps));
        r.step_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / std::max<std::uint32_t>(1, r.steps);
        r.hash = state_hash(w);
        r.job_steps = stats(w).job_steps;
        r.boat = w.get_read<scene::Transform>(s.boat)->position;
        r.max_roll = s.max_roll;
        r.max_pitch = s.max_pitch;
        r.collisions = s.collisions;
        r.exits = s.exits;
        r.triggers = s.triggers;
        r.boat_hit_dock = s.boat_hit_dock;
        r.crates_resting = true;
        for (const ecs::Entity c : s.crates) {
            const RigidBody& rb = *w.get_read<RigidBody>(c);
            const float speed = std::sqrt(rb.linear_velocity.x * rb.linear_velocity.x + rb.linear_velocity.y * rb.linear_velocity.y + rb.linear_velocity.z * rb.linear_velocity.z);
            r.crates_resting = r.crates_resting && (rb.sleeping || speed < 0.05f) && w.get_read<scene::Transform>(c)->position.y > 0.6f;
        }
        r.character = s.character;
        r.character_grounded = s.character_grounded;
    }
    return r;
}

namespace {
std::uint64_t splitmix(std::uint64_t& state) {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
float unit(std::uint64_t& state) { return static_cast<float>(splitmix(state) >> 40) / static_cast<float>(1u << 24); }
}  // namespace

BenchCell bench_cell(std::uint32_t index, std::uint32_t side) {
    BenchCell c;
    std::uint64_t state = 0x5EED000000000000ull + index;
    side = std::max<std::uint32_t>(1, side);
    c.origin = {static_cast<float>(index % side) * kBenchCellSize, 0, static_cast<float>((index / side) % side) * kBenchCellSize};
    c.samples = 17;
    c.spacing = kBenchCellSize / 16;
    c.heights.resize(std::size_t{c.samples} * c.samples);
    for (float& h : c.heights) h = 0.3f * unit(state);
    for (int b = 0; b < 40; ++b) {
        const float x = unit(state), z = unit(state), sx = unit(state), sz = unit(state);
        c.boxes.push_back({{c.origin.x + 2 + x * (kBenchCellSize - 4), 1.5f, c.origin.z + 2 + z * (kBenchCellSize - 4)}, {1 + sx * 3, 3, 1 + sz * 3}});
    }
    return c;
}

void bench_actors(std::uint32_t count, std::uint32_t side, std::vector<Vec3>& positions, std::vector<Vec3>& directions) {
    std::uint64_t state = 0xAC7095EEDull;
    const float extent = static_cast<float>(std::max<std::uint32_t>(1, side)) * kBenchCellSize;
    positions.resize(count);
    directions.resize(count);
    for (std::uint32_t a = 0; a < count; ++a) {
        const float x = unit(state), z = unit(state), dx = unit(state) - 0.5f, dz = unit(state) - 0.5f;
        positions[a] = {x * extent, 2, z * extent};
        const float len = std::sqrt(dx * dx + dz * dz);
        directions[a] = len > 0 ? Vec3{dx / len, 0, dz / len} : Vec3{1, 0, 0};
    }
}

BenchReport run_bench(std::uint32_t actors, std::uint32_t steps, std::uint32_t cells) {
    BenchReport r;
    r.actors = actors;
    r.cells = cells;
    link_physics_components();
    if (!jobs::started()) jobs::start();
    ecs::World w;
    const std::uint32_t side = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::sqrt(static_cast<double>(cells))));
    std::vector<std::vector<ecs::Entity>> loaded;
    std::uint32_t cell_serial = 0;
    auto load_cell = [&](std::uint32_t index) {
        const BenchCell cell = bench_cell(index, side);
        std::vector<ecs::Entity> es;
        const float half = static_cast<float>(cell.samples - 1) * cell.spacing * 0.5f;
        const ecs::Entity ground = w.create<scene::Transform, Collider>();
        w.get<scene::Transform>(ground)->position = {cell.origin.x + half, 0, cell.origin.z + half};
        w.get<Collider>(ground)->shape = ShapeKind::Heightfield;
        ShapeData hd;
        hd.samples = cell.samples;
        hd.spacing = cell.spacing;
        hd.heights = cell.heights;
        set_shape_data(w, ground, std::move(hd));
        es.push_back(ground);
        for (const BenchBox& b : cell.boxes) es.push_back(box_at(w, b.center, b.size));
        loaded.push_back(std::move(es));
    };
    for (std::uint32_t c = 0; c < cells; ++c) load_cell(cell_serial++ % (side * side));
    sync(w);
    std::vector<Vec3> pos, dir;
    bench_actors(actors, side, pos, dir);
    MoveSettings ms;
    ms.statics_only = true;
    const float dt = 1.0f / 30;
    std::vector<double> times;
    std::int64_t move_ns = 0, stream_ns = 0;
    std::uint32_t streams = 0;
    for (std::uint32_t s = 0; s < steps; ++s) {
        const std::int64_t t0 = platform::monotonic_ns();
        // streaming: every second the oldest cell goes and the same grid cell comes in again, freshly built
        if (s % 30 == 29 && !loaded.empty()) {
            for (const ecs::Entity e : loaded.front()) { clear_shape_data(w, e); w.destroy(e); }
            loaded.erase(loaded.begin());
            load_cell(cell_serial++ % (side * side));
            sync(w);
            stream_ns += platform::monotonic_ns() - t0;
            ++streams;
        }
        const std::int64_t m0 = platform::monotonic_ns();
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{"physics.bench.moves", "physics", actors, 8, [&](std::size_t b, std::size_t e) {
            for (std::size_t a = b; a < e; ++a) {
                const Vec3 d{dir[a].x * 5 * dt, -kGravity * dt * dt, dir[a].z * 5 * dt};
                const MoveResult m = move(w, pos[a], d, ms);
                if (m.hits > 0) dir[a] = {-dir[a].z, 0, dir[a].x};
                pos[a] = m.position;
            }
        }, &done, nullptr, false});
        jobs::wait(done);
        move_ns += platform::monotonic_ns() - m0;
        times.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1000.0);
    }
    r.steps = steps;
    r.statics = stats(w).statics;
    std::vector<double> sorted = times;
    std::sort(sorted.begin(), sorted.end());
    double total = 0;
    for (const double t : times) total += t;
    if (!times.empty()) {
        r.mean_us = total / static_cast<double>(times.size());
        r.p95_us = sorted[std::min(sorted.size() - 1, sorted.size() * 95 / 100)];
        r.max_us = sorted.back();
    }
    r.move_us = static_cast<double>(move_ns) / 1000.0 / std::max<double>(1, static_cast<double>(steps) * actors);
    r.stream_us = streams > 0 ? static_cast<double>(stream_ns) / 1000.0 / streams : 0;
    r.hash = core::xxh64(pos.data(), pos.size() * sizeof(Vec3));
    release(w);
    return r;
}

PileReport run_pile(std::uint32_t bodies, std::uint32_t steps, std::uint32_t parallel_bodies) {
    PileReport r;
    r.bodies = bodies;
    r.steps = steps;
    link_physics_components();
    if (!jobs::started()) jobs::start();
    ecs::World w;
    const ecs::Entity settings = w.create<PhysicsSettings>();
    w.get<PhysicsSettings>(settings)->parallel_bodies = parallel_bodies;
    (void)box_at(w, {0, -0.5f, 0}, {200, 1, 200});
    const std::uint32_t side = std::max<std::uint32_t>(1, jage::core::saturate_cast<std::uint32_t>(std::ceil(std::sqrt(static_cast<double>(bodies) / 4))));
    for (std::uint32_t i = 0; i < bodies; ++i) {
        const float x = static_cast<float>(i % side), z = static_cast<float>((i / side) % side), y = static_cast<float>(i / (side * side));
        const ecs::Entity e = box_at(w, {x * 1.1f - static_cast<float>(side) * 0.55f, 0.5f + y * 1.05f, z * 1.1f - static_cast<float>(side) * 0.55f + 0.3f * y}, {1, 1, 1});
        w.add(e, ecs::type_id<RigidBody>());
        w.get<RigidBody>(e)->allow_sleep = false;  // every body stays active: the cost of a busy pile
    }
    sync(w);
    const std::int64_t t0 = platform::monotonic_ns();
    for (std::uint32_t s = 0; s < steps; ++s) step(w, 1.0f / 60);
    r.step_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / std::max<std::uint32_t>(1, steps);
    r.hash = state_hash(w);
    r.job_steps = stats(w).job_steps;
    r.jobs_queued = stats(w).jobs_queued;
    release(w);
    return r;
}

namespace {

std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
Value vec(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }

Value scene_value(const SceneReport& r) {
    return Value(Object{{"steps", Value(static_cast<std::int64_t>(r.steps))}, {"hash", Value(hex(r.hash))}, {"boat", vec(r.boat)}, {"max_roll", Value(static_cast<double>(r.max_roll))}, {"max_pitch", Value(static_cast<double>(r.max_pitch))},
                        {"boat_hit_dock", Value(r.boat_hit_dock)}, {"collisions", Value(static_cast<std::int64_t>(r.collisions))}, {"exits", Value(static_cast<std::int64_t>(r.exits))}, {"triggers", Value(static_cast<std::int64_t>(r.triggers))},
                        {"crates_resting", Value(r.crates_resting)}, {"character", vec(r.character)}, {"character_grounded", Value(r.character_grounded)}, {"step_us", Value(r.step_us)},
                        {"job_steps", Value(static_cast<std::int64_t>(r.job_steps))}});
}

std::atomic<MaterialsCommand> g_materials_command{nullptr};

int cmd_physics(std::span<const std::string_view> args) {
    if (args.empty()) { std::printf("usage: jage physics info | materials migrate <project> [--dry-run] | scene [--steps n] [--hz n] [--threads n] | bench [--actors n] [--steps n] [--cells n] | pile [--bodies n] [--steps n] | blocks step [--chunks k] [--per-chunk n] [--entities] [--terrain samples] [--movers n] [--steps n] [--threads n] | blocks build [--repeat n] [--terrain samples] [--threads n] | blocks walk [--actors n] [--steps n] [--side n] [--threads n] | blocks seams [--bodies n] [--steps n] [--rays n] [--threads n] | joints [--bodies n] [--steps n] | joints --remove n [--joints n]\n"); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "info") {
        print(Value(Object{{"backend", Value(std::string(backend_version()))}, {"precision", Value("single")}, {"cross_platform_deterministic", Value(true)}, {"layers", Value(static_cast<std::int64_t>(kLayers))},
                           {"shapes", Value(Array{Value("Box"), Value("Sphere"), Value("Capsule"), Value("Cylinder"), Value("Convex"), Value("Mesh"), Value("Heightfield"), Value("Csg")})}}));
        return 0;
    }
    if (sub == "scene") {
        const unsigned threads = static_cast<unsigned>(std::atoi(option(rest, "--threads", "0").c_str()));
        if (!jobs::started()) jobs::start(threads);
        const std::uint32_t steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", "360").c_str())));
        const std::uint32_t hz = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--hz", "30").c_str())));
        Value v = scene_value(run_scene(steps, hz));
        v.as_object().push_back({"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))});
        print(v);
        return 0;
    }
    if (sub == "bench") {
        const std::uint32_t actors = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--actors", "300").c_str())));
        const std::uint32_t steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", "300").c_str())));
        const std::uint32_t cells = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--cells", "16").c_str())));
        const BenchReport r = run_bench(actors, steps, cells);
        print(Value(Object{{"engine", Value(std::string(backend_version()))}, {"actors", Value(static_cast<std::int64_t>(r.actors))}, {"steps", Value(static_cast<std::int64_t>(r.steps))}, {"cells", Value(static_cast<std::int64_t>(r.cells))},
                           {"statics", Value(static_cast<std::int64_t>(r.statics))}, {"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))}, {"mean_us", Value(r.mean_us)}, {"p95_us", Value(r.p95_us)}, {"max_us", Value(r.max_us)},
                           {"move_us", Value(r.move_us)}, {"stream_us", Value(r.stream_us)}, {"hash", Value(hex(r.hash))}}));
        return 0;
    }
    if (sub == "blocks") return cmd_physics_blocks(rest);
    if (sub == "materials") {
        if (const MaterialsCommand c = g_materials_command.load()) return c(rest);
        std::printf("this build has no project materials (the server profile carries no asset database)\n");
        return 1;
    }
    if (sub == "joints") {
        const std::uint32_t bodies = static_cast<std::uint32_t>(std::max(2, std::atoi(option(rest, "--bodies", "1000").c_str())));
        const std::uint32_t steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", "300").c_str())));
        if (const int removed = std::atoi(option(rest, "--remove", "0").c_str()); removed > 0) {
            const std::uint32_t joints = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--joints", "1000").c_str())));
            print(Value(Object{{"joints", Value(static_cast<std::int64_t>(joints))}, {"removed", Value(static_cast<std::int64_t>(removed))},
                               {"remove_sync_us", Value(run_joint_removal_bench(joints, static_cast<std::uint32_t>(removed)))}}));
            return 0;
        }
        const JointBenchReport jointed = run_joint_bench(bodies, steps, true), free_run = run_joint_bench(bodies, steps, false);
        print(Value(Object{{"bodies", Value(static_cast<std::int64_t>(bodies))}, {"joints", Value(static_cast<std::int64_t>(jointed.joints))}, {"steps", Value(static_cast<std::int64_t>(steps))},
                           {"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))}, {"jointed_us", Value(jointed.step_us)}, {"free_us", Value(free_run.step_us)},
                           {"jointed_hash", Value(hex(jointed.hash))}, {"free_hash", Value(hex(free_run.hash))}, {"job_steps", Value(static_cast<std::int64_t>(jointed.job_steps))}}));
        return 0;
    }
    if (sub == "pile") {
        const std::uint32_t bodies = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--bodies", "512").c_str())));
        const std::uint32_t steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", "300").c_str())));
        const PileReport inline_run = run_pile(bodies, steps, 0xFFFFFFFFu), parallel_run = run_pile(bodies, steps, 1);
        print(Value(Object{{"bodies", Value(static_cast<std::int64_t>(bodies))}, {"steps", Value(static_cast<std::int64_t>(steps))}, {"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))},
                           {"inline_us", Value(inline_run.step_us)}, {"parallel_us", Value(parallel_run.step_us)}, {"hash", Value(hex(inline_run.hash))}, {"same_hash", Value(inline_run.hash == parallel_run.hash)},
                           {"job_steps", Value(static_cast<std::int64_t>(parallel_run.job_steps))}, {"jobs_queued", Value(static_cast<std::int64_t>(parallel_run.jobs_queued))}}));
        return 0;
    }
    std::printf("unknown physics command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// the test scene: the boat floats, hits the dock and passes the gate, the crates come to rest, the character stands on the dock,
// and a second run gives the same state hash
bool probe_scene() {
    const SceneReport a = run_scene(240), b = run_scene(240);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "physics", "two runs of the test scene differ"); return false; }
    if (!a.boat_hit_dock || a.triggers == 0) { core::emit(core::Severity::Error, "physics", "the boat did not pass the gate into the dock"); return false; }
    if (!a.crates_resting || !a.character_grounded) { core::emit(core::Severity::Error, "physics", "the crates or the character did not come to rest on the dock"); return false; }
    return true;
}

// queries: a ray down onto a box finds its top, a sphere sweep stops at it, an overlap names it
bool probe_queries() {
    link_physics_components();
    ecs::World w;
    const ecs::Entity floor = box_at(w, {0, -0.5f, 0}, {10, 1, 10});
    sync(w);
    Hit h;
    const bool ray = raycast(w, {0, 5, 0}, {0, -1, 0}, 10, h) && h.entity == floor && std::fabs(h.distance - 5) < 1e-4f;
    QueryShape sphere;
    sphere.size = {1, 1, 1};
    const bool swept = sweep(w, sphere, {0, 5, 0}, {0, -1, 0}, 10, h) && std::fabs(h.distance - 4.5f) < 1e-3f;
    const bool over = overlap(w, sphere, {0, 0.2f, 0}).size() == 1;
    release(w);
    if (!ray || !swept || !over) { core::emit(core::Severity::Error, "physics", "a ray, sweep or overlap missed the floor"); return false; }
    return true;
}

}  // namespace

void set_materials_command(MaterialsCommand command) noexcept { g_materials_command.store(command); }

}  // namespace jage::physics

JAGE_COMMAND("physics", "physics", "physics on Jolt: the build's settings, the project's collider migration to physics materials, the physics test scene, the server movement benchmark, a pile inline and on the job system, static blocks, jointed chains against free bodies",
             "info | materials migrate <project> [--dry-run] | scene [--steps n] [--hz n] [--threads n] | bench [--actors n] [--steps n] [--cells n] | pile [--bodies n] [--steps n] | blocks step [--chunks k] [--per-chunk n] [--entities] [--terrain samples] [--movers n] [--steps n] [--threads n] | blocks build [--repeat n] [--terrain samples] [--threads n] | blocks walk [--actors n] [--steps n] [--side n] [--threads n] | blocks seams [--bodies n] [--steps n] [--rays n] [--threads n] | joints [--bodies n] [--steps n] | joints --remove n [--joints n]",
             &jage::physics::cmd_physics, None,
             {.values = "steps hz threads actors cells bodies chunks per-chunk terrain movers repeat side rays remove joints", .flags = "dry-run entities"});
JAGE_TEST_SCENE_PROBE("scene", "physics", &jage::physics::probe_scene);
JAGE_TEST_SCENE_PROBE("queries", "physics", &jage::physics::probe_queries);
