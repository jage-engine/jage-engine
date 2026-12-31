// Static block benchmarks (manual 35, "Static blocks"): large-world chunk content as entities and as blocks.
#include "jolt.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/core/detmath.hpp"

namespace jage::physics {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr float kChunkSize = 512;
constexpr std::uint32_t kGridSide = 32;
constexpr std::uint64_t kRockMesh = 0x5EED'0000'0000'0100ull;
constexpr std::uint32_t kRocks = 8;

std::uint64_t mix(std::uint64_t& state) {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
float unit(std::uint64_t& state) { return static_cast<float>(mix(state) >> 40) / static_cast<float>(1u << 24); }

// A rock: an icosahedron subdivided once or twice, its points pushed out by up to 30 percent.
void rock(std::uint32_t k, std::vector<Vec3>& points, std::vector<std::uint32_t>& indices) {
    const float t = 1.6180339887f;
    points = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t}, {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
    indices = {0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4, 11, 10, 2, 10, 7, 6, 7, 1, 8,
               3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9, 4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1};
    for (std::uint32_t level = 0; level < 1 + k % 2; ++level) {
        std::vector<std::uint32_t> next;
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
            const std::uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
            auto mid = [&](std::uint32_t u, std::uint32_t v) {
                points.push_back({(points[u].x + points[v].x) * 0.5f, (points[u].y + points[v].y) * 0.5f, (points[u].z + points[v].z) * 0.5f});
                return static_cast<std::uint32_t>(points.size() - 1);
            };
            const std::uint32_t ab = mid(a, b), bc = mid(b, c), ca = mid(c, a);
            next.insert(next.end(), {a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca});
        }
        indices = std::move(next);
    }
    std::uint64_t state = 0xB0C4ull + k;
    for (Vec3& p : points) {
        const float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
        const float r = (1 + 0.3f * unit(state)) / len;
        p = {p.x * r, p.y * r, p.z * r};
    }
}

void bind_rocks() {
    for (std::uint32_t k = 0; k < kRocks; ++k) {
        std::vector<Vec3> points;
        std::vector<std::uint32_t> indices;
        rock(k, points, indices);
        bind_mesh(kRockMesh + k, points, indices);
    }
}

// One static collider of the generated content, in world space.
struct Placement {
    std::uint64_t stable_id = 0;
    ShapeKind shape = ShapeKind::Box;
    Vec3 size{1, 1, 1};
    std::uint64_t mesh = 0;
    Vec3 position{};
    Quat rotation{};
    float scale = 1;
};

// Collider counts of the 32 x 32 large-world grid, by chunk index, a fixed shuffle of the distribution.
std::vector<std::uint32_t> large_world_counts(std::string& error) {
    std::vector<std::uint32_t> counts;
    if (!scene::distribution_counts(scene::Distribution{4, 504, 1091, 1977, 164'390}, kGridSide * kGridSide, counts, error)) return {};
    std::uint64_t state = 0xC011'1DE5ull;
    for (std::size_t i = counts.size() - 1; i > 0; --i) std::swap(counts[i], counts[mix(state) % (i + 1)]);
    return counts;
}

// A chunk's placements: one in five a rock (Mesh), the rest boxes of 1 to 6 m turned about y, stable ids ascending.
void chunk_placements(std::uint32_t chunk, std::uint32_t count, Vec3 origin, std::vector<Placement>& out) {
    out.clear();
    std::uint64_t state = 0x57A7'1C00'0000ull + chunk;
    for (std::uint32_t i = 0; i < count; ++i) {
        Placement p;
        p.stable_id = (static_cast<std::uint64_t>(chunk + 1) << 32) | (std::uint64_t{1} << 30) | i;
        const float x = 2 + unit(state) * (kChunkSize - 4), z = 2 + unit(state) * (kChunkSize - 4), yaw = unit(state) * 6.2831853f;
        p.rotation = {0, static_cast<float>(jage::core::detmath::sin(static_cast<double>(yaw * 0.5f))), 0, static_cast<float>(jage::core::detmath::cos(static_cast<double>(yaw * 0.5f)))};
        if (i % 5 == 4) {
            p.shape = ShapeKind::Mesh;
            p.mesh = kRockMesh + static_cast<std::uint64_t>(mix(state) % kRocks);
            p.scale = 1 + static_cast<float>(mix(state) % 3) * 0.5f;
            p.position = {origin.x + x, origin.y + p.scale, origin.z + z};
        } else {
            p.size = {1 + unit(state) * 5, 1 + unit(state) * 5, 1 + unit(state) * 5};
            p.position = {origin.x + x, origin.y + p.size.y * 0.5f, origin.z + z};
        }
        out.push_back(p);
    }
}

Vec3 chunk_origin(std::uint32_t chunk) { return {static_cast<float>(chunk % kGridSide) * kChunkSize, 0, static_cast<float>(chunk / kGridSide) * kChunkSize}; }

// The chunks of a resident set: the k chunks of a square around the grid's centre, in chunk index order.
std::vector<std::uint32_t> resident_chunks(std::uint32_t k) {
    std::vector<std::uint32_t> all(kGridSide * kGridSide);
    for (std::uint32_t i = 0; i < all.size(); ++i) all[i] = i;
    auto ring = [](std::uint32_t c) {
        const int x = static_cast<int>(c % kGridSide) - 16, z = static_cast<int>(c / kGridSide) - 16;
        return std::max(x < 0 ? -x - 1 : x, z < 0 ? -z - 1 : z) * 4096 + static_cast<int>(c);
    };
    std::sort(all.begin(), all.end(), [&](std::uint32_t a, std::uint32_t b) { return ring(a) < ring(b); });
    all.resize(std::min<std::size_t>(k, all.size()));
    std::sort(all.begin(), all.end());
    return all;
}

struct StepTimes { double first_ms = 0, mean_us = 0, p50_us = 0, max_us = 0, cpu_us = 0, ray_ns = 0; std::uint32_t ray_hits = 0; };

// 300 kinematic capsules walking across the resident area at 5 m/s, bouncing at its edges; physics.step timed after warm-up.
StepTimes time_steps(ecs::World& w, std::span<const std::uint32_t> chunks, std::uint32_t movers, std::uint32_t steps) {
    float lo_x = 1e30f, lo_z = 1e30f, hi_x = -1e30f, hi_z = -1e30f;
    for (const std::uint32_t c : chunks) {
        const Vec3 o = chunk_origin(c);
        lo_x = std::min(lo_x, o.x); lo_z = std::min(lo_z, o.z); hi_x = std::max(hi_x, o.x + kChunkSize); hi_z = std::max(hi_z, o.z + kChunkSize);
    }
    if (chunks.empty()) { lo_x = lo_z = 0; hi_x = hi_z = kChunkSize; }
    std::vector<ecs::Entity> bodies;
    std::vector<Vec3> dir;
    std::uint64_t state = 0x30F3ull;
    for (std::uint32_t m = 0; m < movers; ++m) {
        const ecs::Entity e = w.create<scene::Transform, RigidBody, Collider>();
        w.get<scene::Transform>(e)->position = {lo_x + unit(state) * (hi_x - lo_x), 3, lo_z + unit(state) * (hi_z - lo_z)};
        w.get<RigidBody>(e)->motion = MotionType::Kinematic;
        Collider& c = *w.get<Collider>(e);
        c.shape = ShapeKind::Capsule;
        c.size = {0.8f, 1.8f, 0.8f};
        c.layer = 1;
        const float a = unit(state) * 6.2831853f;
        dir.push_back({static_cast<float>(jage::core::detmath::cos(static_cast<double>(a))), 0, static_cast<float>(jage::core::detmath::sin(static_cast<double>(a)))});
        bodies.push_back(e);
    }
    const float dt = 1.0f / 30;
    StepTimes r;
    const std::int64_t f0 = platform::monotonic_ns();
    step(w, dt);
    r.first_ms = static_cast<double>(platform::monotonic_ns() - f0) / 1e6;
    std::vector<double> wall;
    std::int64_t cpu = 0;
    for (std::uint32_t s = 0; s < steps + 10; ++s) {
        for (std::size_t m = 0; m < bodies.size(); ++m) {
            Vec3& p = w.get<scene::Transform>(bodies[m])->position;
            p = {p.x + dir[m].x * 5 * dt, p.y, p.z + dir[m].z * 5 * dt};
            if (p.x < lo_x || p.x > hi_x) dir[m].x = -dir[m].x;
            if (p.z < lo_z || p.z > hi_z) dir[m].z = -dir[m].z;
        }
        const std::int64_t c0 = platform::thread_cpu_ns(), t0 = platform::monotonic_ns();
        step(w, dt);
        const std::int64_t t1 = platform::monotonic_ns(), c1 = platform::thread_cpu_ns();
        if (s < 10) continue;
        wall.push_back(static_cast<double>(t1 - t0) / 1000.0);
        cpu += c1 - c0;
    }
    std::vector<double> sorted = wall;
    std::sort(sorted.begin(), sorted.end());
    double total = 0;
    for (const double v : wall) total += v;
    if (!wall.empty()) {
        r.mean_us = total / static_cast<double>(wall.size());
        r.p50_us = sorted[sorted.size() / 2];
        r.max_us = sorted.back();
        r.cpu_us = static_cast<double>(cpu) / 1000.0 / static_cast<double>(wall.size());
    }
    // first-hit rays straight down over the resident area: the query cost per hit
    constexpr std::uint32_t kRays = 20000;
    std::uint64_t ray_state = 0x4A75ull;
    std::vector<Vec3> from(kRays);
    for (Vec3& f : from) f = {lo_x + unit(ray_state) * (hi_x - lo_x), 50, lo_z + unit(ray_state) * (hi_z - lo_z)};
    QueryFilter statics;
    statics.kinematics = statics.dynamics = false;
    const std::int64_t q0 = platform::thread_cpu_ns();
    for (const Vec3& f : from) { Hit h; r.ray_hits += raycast(w, f, {0, -1, 0}, 100, h, statics) ? 1u : 0u; }
    r.ray_ns = static_cast<double>(platform::thread_cpu_ns() - q0) / kRays;
    return r;
}

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool flag(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }
std::uint32_t number(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    return static_cast<std::uint32_t>(std::max(0, std::atoi(option(args, name, fallback).c_str())));
}
void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }
Value num(double v) { return Value(v); }
Value count(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

// The step with the content of `chunks` as static collider entities, one body each: today's path.
int step_entities(std::span<const std::uint32_t> chunks, const std::vector<std::uint32_t>& counts, std::uint32_t per_chunk, std::uint32_t movers, std::uint32_t steps) {
    link_physics_components();
    bind_rocks();
    const std::uint64_t rss0 = platform::resident_bytes();
    ecs::World w;
    std::vector<Placement> placements;
    std::uint64_t colliders = 0, meshes = 0;
    for (const std::uint32_t c : chunks) {
        chunk_placements(c, per_chunk != 0 ? per_chunk : counts[c], chunk_origin(c), placements);
        for (const Placement& p : placements) {
            const ecs::Entity e = w.create<scene::Transform, Collider>();
            scene::Transform& tr = *w.get<scene::Transform>(e);
            tr.position = p.position;
            tr.rotation = p.rotation;
            tr.scale = {p.scale, p.scale, p.scale};
            Collider& col = *w.get<Collider>(e);
            col.shape = p.shape;
            col.size = p.size;
            col.mesh.id = p.mesh;
            meshes += p.shape == ShapeKind::Mesh ? 1 : 0;
        }
        colliders += placements.size();
    }
    const StepTimes t = time_steps(w, chunks, movers, steps);
    const Stats s = stats(w);
    const std::uint64_t rss1 = platform::resident_bytes();
    print(Value(Object{{"mode", Value("entities")}, {"chunks", count(chunks.size())}, {"colliders", count(colliders)}, {"mesh_colliders", count(meshes)}, {"movers", count(movers)},
                       {"bodies", count(s.bodies)}, {"statics", count(s.statics)}, {"welded_edges", count(s.welded_edges)}, {"unwelded_hulls", count(s.unwelded_hulls)}, {"steps", count(steps)}, {"first_step_ms", num(t.first_ms)}, {"step_mean_us", num(t.mean_us)},
                       {"step_p50_us", num(t.p50_us)}, {"step_max_us", num(t.max_us)}, {"step_cpu_us", num(t.cpu_us)}, {"ray_ns", num(t.ray_ns)}, {"ray_hits", count(t.ray_hits)}, {"rss_mib", num(static_cast<double>(rss1 - std::min(rss1, rss0)) / 1048576.0)}}));
    release(w);
    return 0;
}

StaticRecord to_record(const Placement& p) {
    StaticRecord r;
    r.stable_id = p.stable_id;
    r.shape = p.shape;
    r.size = p.size;
    r.mesh = p.mesh;
    const Quat q = p.rotation;
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z, xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z, wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    const float m[12] = {1 - 2 * (yy + zz), 2 * (xy + wz), 2 * (xz - wy), 2 * (xy - wz), 1 - 2 * (xx + zz), 2 * (yz + wx), 2 * (xz + wy), 2 * (yz - wx), 1 - 2 * (xx + yy),
                         p.position.x, p.position.y, p.position.z};
    for (int i = 0; i < 12; ++i) r.matrix[i] = i < 9 ? m[i] * p.scale : m[i];
    return r;
}

// Terrain of a chunk: value noise of 0 to 3 m on a 32 m lattice, bilinear between its points; plain arithmetic, the same bits everywhere.
std::vector<float> terrain_heights(std::uint32_t chunk, std::uint32_t samples) {
    std::vector<float> h(std::size_t{samples} * samples);
    const std::uint32_t lattice = 17;
    std::vector<float> knots(std::size_t{lattice} * lattice);
    std::uint64_t state = 0x7E44'A100ull + chunk;
    for (float& k : knots) k = 3 * unit(state);
    const float step = static_cast<float>(lattice - 1) / static_cast<float>(std::max<std::uint32_t>(1, samples - 1));
    for (std::uint32_t z = 0; z < samples; ++z)
        for (std::uint32_t x = 0; x < samples; ++x) {
            const float fx = static_cast<float>(x) * step, fz = static_cast<float>(z) * step;
            const std::uint32_t ix = std::min<std::uint32_t>(lattice - 2, static_cast<std::uint32_t>(fx)), iz = std::min<std::uint32_t>(lattice - 2, static_cast<std::uint32_t>(fz));
            const float u = fx - static_cast<float>(ix), v = fz - static_cast<float>(iz);
            const float a = knots[iz * lattice + ix], b = knots[iz * lattice + ix + 1], c = knots[(iz + 1) * lattice + ix], d = knots[(iz + 1) * lattice + ix + 1];
            h[std::size_t{z} * samples + x] = (a * (1 - u) + b * u) * (1 - v) + (c * (1 - u) + d * u) * v;
        }
    return h;
}

// The inputs of one block: records and terrain heights, kept alive while it is prepared.
struct BlockInput {
    std::vector<StaticRecord> records;
    std::vector<float> heights;
    std::vector<std::uint8_t> holes, paint;
    std::vector<TerrainLayerMaterial> layers;
    StaticBlockDesc desc;
};

// Four bench materials painted over a tile in 8 x 8 quad patches: the per-quad material's cost.
constexpr std::uint64_t kBenchMaterials[4] = {0x6a616765'62000001ull, 0x6a616765'62000002ull, 0x6a616765'62000003ull, 0x6a616765'62000004ull};
void paint_bench_terrain(BlockInput& in) {
    const std::uint32_t quads = in.desc.terrain.samples + 2 * in.desc.terrain.apron - 1;
    in.paint.resize(static_cast<std::size_t>(quads) * quads);
    for (std::uint32_t z = 0; z < quads; ++z)
        for (std::uint32_t x = 0; x < quads; ++x) in.paint[static_cast<std::size_t>(z) * quads + x] = static_cast<std::uint8_t>(((x / 8) + (z / 8)) % 4);
    in.layers.clear();
    for (std::uint32_t i = 0; i < 4; ++i) {
        MaterialValues v;
        v.friction = 0.3f + 0.2f * static_cast<float>(i);
        bind_material(kBenchMaterials[i], v);
        in.layers.push_back(TerrainLayerMaterial{kBenchMaterials[i], v.friction, v.restitution});
    }
    in.desc.terrain.paint = in.paint;
    in.desc.terrain.layers = in.layers;
}

// A tile's hole bits with a 6 x 4 quad hole at its centre, the large-world game's stair entrance.
std::vector<std::uint8_t> centre_hole(std::uint32_t samples) {
    const std::uint32_t q = samples - 1, x0 = q / 2 - 3, z0 = q / 2 - 2;
    std::vector<std::uint8_t> bits((std::size_t{q} * q + 7) / 8, 0);
    for (std::uint32_t z = z0; z < z0 + 4; ++z)
        for (std::uint32_t x = x0; x < x0 + 6; ++x) bits[(std::size_t{z} * q + x) / 8] = static_cast<std::uint8_t>(bits[(std::size_t{z} * q + x) / 8] | (1u << ((std::size_t{z} * q + x) % 8)));
    return bits;
}

// With the apron the tile's outer samples repeat outwards, the world edge's clamp; the range is the large-world game's 0 to 1000 m.
void large_world_block(std::uint32_t chunk, std::uint32_t count, std::uint32_t samples, BlockInput& in, std::uint32_t apron = kTerrainApron) {
    std::vector<Placement> placements;
    const Vec3 origin = chunk_origin(chunk);
    chunk_placements(chunk, count, origin, placements);
    in.records.clear();
    for (const Placement& p : placements) in.records.push_back(to_record(p));
    in.heights = samples != 0 ? terrain_heights(chunk, samples) : std::vector<float>{};
    in.desc = StaticBlockDesc{};
    in.desc.chunk = chunk;
    in.desc.origin = origin;
    in.desc.records = in.records;
    if (samples != 0) {
        in.desc.terrain.stable_id = (static_cast<std::uint64_t>(chunk + 1) << 32) | 0xFFFFFFFFull;
        in.desc.terrain.samples = samples;
        in.desc.terrain.spacing = kChunkSize / static_cast<float>(samples - 1);
        in.desc.terrain.origin = origin;
        in.desc.terrain.min_height = 0;
        in.desc.terrain.max_height = 1000;
        in.desc.terrain.apron = apron;
        if (apron != 0) {
            const std::uint32_t m = samples + 2 * apron;
            std::vector<float> field(std::size_t{m} * m);
            for (std::uint32_t z = 0; z < m; ++z)
                for (std::uint32_t x = 0; x < m; ++x)
                    field[std::size_t{z} * m + x] = in.heights[std::size_t{std::clamp(z, apron, samples + apron - 1) - apron} * samples + (std::clamp(x, apron, samples + apron - 1) - apron)];
            in.heights = std::move(field);
        }
        in.desc.terrain.heights = in.heights;
    }
}

// Prepares blocks on the job system, one job each; the thread CPU time of each, in ns.
bool prepare_on_jobs(std::span<BlockInput> inputs, std::vector<PreparedBlock>& out, std::vector<std::int64_t>& cpu_ns) {
    out.clear();
    out.resize(inputs.size());
    cpu_ns.assign(inputs.size(), 0);
    std::vector<std::string> errors(inputs.size());
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"physics.block.prepare", "physics", inputs.size(), 1, [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) {
            const std::int64_t c0 = platform::thread_cpu_ns();
            (void)prepare_static_block(inputs[i].desc, out[i], errors[i]);
            cpu_ns[i] = platform::thread_cpu_ns() - c0;
        }
    }, &done, nullptr, false});
    jobs::wait(done);
    for (std::size_t i = 0; i < inputs.size(); ++i)
        if (!out[i].ready()) { std::printf("prepare failed: %s\n", errors[i].c_str()); return false; }
    return true;
}

// The step with the content of `chunks` as resident static blocks, one compound and one heightfield body each.
int step_blocks(std::span<const std::uint32_t> chunks, const std::vector<std::uint32_t>& counts, std::uint32_t per_chunk, std::uint32_t samples, std::uint32_t movers, std::uint32_t steps) {
    link_physics_components();
    bind_rocks();
    const std::uint64_t rss0 = platform::resident_bytes();
    ecs::World w;
    std::string error;
    if (!reserve_static_blocks(w, kGridSide * kGridSide, 1, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::vector<BlockInput> inputs(chunks.size());
    std::uint64_t colliders = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        large_world_block(chunks[i], per_chunk != 0 ? per_chunk : counts[chunks[i]], samples, inputs[i]);
        colliders += inputs[i].records.size();
    }
    std::vector<PreparedBlock> prepared;
    std::vector<std::int64_t> cpu;
    const std::int64_t p0 = platform::monotonic_ns();
    if (!prepare_on_jobs(inputs, prepared, cpu)) return 1;
    const double prepare_ms = static_cast<double>(platform::monotonic_ns() - p0) / 1e6;
    std::uint64_t bytes = 0;
    for (const PreparedBlock& b : prepared) bytes += b.shape_bytes();
    inputs.clear();
    const std::int64_t c0 = platform::thread_cpu_ns();
    if (!commit_static_blocks(w, prepared, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const double commit_us = static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0;
    const StepTimes t = time_steps(w, chunks, movers, steps);
    const Stats s = stats(w);
    const std::uint64_t rss1 = platform::resident_bytes();
    print(Value(Object{{"mode", Value("blocks")}, {"chunks", count(chunks.size())}, {"colliders", count(colliders)}, {"terrain_samples", count(samples)}, {"movers", count(movers)},
                       {"blocks", count(s.blocks)}, {"block_bodies", count(s.block_bodies)}, {"bodies", count(s.bodies)}, {"welded_edges", count(s.welded_edges)}, {"unwelded_hulls", count(s.unwelded_hulls)}, {"prepare_wall_ms", num(prepare_ms)}, {"shape_mib", num(static_cast<double>(bytes) / 1048576.0)},
                       {"commit_cpu_us", num(commit_us)}, {"steps", count(steps)}, {"first_step_ms", num(t.first_ms)}, {"step_mean_us", num(t.mean_us)}, {"step_p50_us", num(t.p50_us)},
                       {"step_max_us", num(t.max_us)}, {"step_cpu_us", num(t.cpu_us)}, {"ray_ns", num(t.ray_ns)}, {"ray_hits", count(t.ray_hits)}, {"rss_mib", num(static_cast<double>(rss1 - std::min(rss1, rss0)) / 1048576.0)}}));
    release(w);
    return 0;
}

class BytesOut final : public JPH::StreamOut {
public:
    void WriteBytes(const void* data, size_t n) override { const auto* b = static_cast<const std::uint8_t*>(data); bytes.insert(bytes.end(), b, b + n); }
    bool IsFailed() const override { return false; }
    std::vector<std::uint8_t> bytes;
};
class BytesIn final : public JPH::StreamIn {
public:
    explicit BytesIn(std::span<const std::uint8_t> b) : b_(b) {}
    void ReadBytes(void* data, size_t n) override {
        if (n == 0) return;  // Jolt reads an empty array as (nullptr, 0)
        if (n > b_.size() - at_) { failed_ = eof_ = true; std::memset(data, 0, n); return; }
        std::memcpy(data, b_.data() + at_, n);
        at_ += n;
    }
    bool IsEOF() const override { return eof_; }
    bool IsFailed() const override { return failed_; }
private:
    std::span<const std::uint8_t> b_;
    std::size_t at_ = 0;
    bool failed_ = false, eof_ = false;
};

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// One prepare on a job: its thread CPU time in us, the block in `out`.
double prepare_on_a_job(const StaticBlockDesc& desc, PreparedBlock& out) {
    std::int64_t cpu = 0;
    std::string error;
    jobs::Counter done;
    jobs::run(jobs::JobDesc{"physics.block.prepare", "physics", [&] {
        const std::int64_t c0 = platform::thread_cpu_ns();
        (void)prepare_static_block(desc, out, error);
        cpu = platform::thread_cpu_ns() - c0;
    }, &done, nullptr, false});
    jobs::wait(done);
    if (!out.ready()) std::printf("prepare failed: %s\n", error.c_str());
    return static_cast<double>(cpu) / 1000.0;
}

// The bytes Jolt saves a shape and its children to, and the times to save and restore them, in us.
Value save_restore(const JPH::Shape& shape, std::uint32_t repeat) {
    std::vector<double> save, restore;
    std::size_t size = 0;
    bool ok = true;
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BytesOut out;
        JPH::Shape::ShapeToIDMap shapes;
        JPH::Shape::MaterialToIDMap materials;
        std::int64_t c0 = platform::thread_cpu_ns();
        shape.SaveWithChildren(out, shapes, materials);
        save.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
        size = out.bytes.size();
        BytesIn in(out.bytes);
        JPH::Shape::IDToShapeMap ids;
        JPH::Shape::IDToMaterialMap mats;
        c0 = platform::thread_cpu_ns();
        const JPH::Shape::ShapeResult result = JPH::Shape::sRestoreWithChildren(in, ids, mats);
        restore.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
        ok = ok && result.IsValid() && !in.IsFailed();
    }
    return Value(Object{{"bytes", count(size)}, {"save_us", num(median(save))}, {"restore_us", num(median(restore))}, {"restored", Value(ok)}});
}

// Shape builds on a job for the mean, p99 and largest block and a 513 x 513 heightfield, Jolt's
// save and restore of the built shapes, commit and remove of the p99 block, and the steps after a commit and a removal.
int build_report(std::uint32_t repeat, std::uint32_t samples) {
    link_physics_components();
    bind_rocks();
    Array sizes;
    PreparedBlock p99_records;
    for (const std::uint32_t n : {161u, 1091u, 1977u}) {
        std::vector<double> cpu;
        std::uint64_t bytes = 0;
        for (std::uint32_t r = 0; r < repeat; ++r) {
            BlockInput in;
            large_world_block(500, n, 0, in);
            PreparedBlock b;
            cpu.push_back(prepare_on_a_job(in.desc, b));
            bytes = b.shape_bytes();
            if (n == 1091) p99_records = std::move(b);
        }
        sizes.push_back(Value(Object{{"records", count(n)}, {"build_us", num(median(cpu))}, {"shape_kib", num(static_cast<double>(bytes) / 1024.0)}}));
    }
    std::vector<double> terrain_cpu;
    PreparedBlock terrain;
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BlockInput in;
        large_world_block(500, 0, samples, in);
        terrain_cpu.push_back(prepare_on_a_job(in.desc, terrain));
    }
    std::vector<double> bare_cpu;
    PreparedBlock bare;
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BlockInput in;
        large_world_block(500, 0, samples, in, 0);
        bare_cpu.push_back(prepare_on_a_job(in.desc, bare));
    }
    std::vector<double> hole_cpu;
    PreparedBlock holed;
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BlockInput in;
        large_world_block(500, 0, samples, in);
        in.holes = centre_hole(samples);
        in.desc.terrain.holes = in.holes;
        hole_cpu.push_back(prepare_on_a_job(in.desc, holed));
    }
    const std::size_t field = std::size_t{samples + 2 * kTerrainApron} * (samples + 2 * kTerrainApron);
    Value terrain_value(Object{{"samples", count(samples)}, {"apron", count(kTerrainApron)}, {"build_us", num(median(terrain_cpu))}, {"shape_kib", num(static_cast<double>(terrain.shape_bytes()) / 1024.0)},
                               {"input_kib", num(static_cast<double>(field * sizeof(float)) / 1024.0)}, {"without_apron_build_us", num(median(bare_cpu))},
                               {"without_apron_shape_kib", num(static_cast<double>(bare.shape_bytes()) / 1024.0)}, {"with_hole_build_us", num(median(hole_cpu))},
                               {"with_hole_shape_kib", num(static_cast<double>(holed.shape_bytes()) / 1024.0)}});
    Value saved(Object{{"terrain", save_restore(*terrain.impl()->parts.front().shape, repeat)}, {"p99_compound", save_restore(*p99_records.impl()->parts.front().shape, repeat)}});

    // commit and remove of the p99 block with its terrain, thread CPU time on the frame thread
    ecs::World w;
    std::string error;
    if (!reserve_static_blocks(w, kGridSide * kGridSide, 1, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::vector<double> commit, remove;
    if (!commit_static_blocks(w, {}, error)) { std::printf("%s\n", error.c_str()); return 1; }
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BlockInput in;
        large_world_block(500, 1091, samples, in);
        PreparedBlock b;
        (void)prepare_on_a_job(in.desc, b);
        std::int64_t c0 = platform::thread_cpu_ns();
        if (!commit_static_blocks(w, std::span<PreparedBlock>(&b, 1), error)) { std::printf("%s\n", error.c_str()); return 1; }
        commit.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
        const std::uint32_t chunk = 500;
        c0 = platform::thread_cpu_ns();
        (void)remove_static_blocks(w, std::span<const std::uint32_t>(&chunk, 1));
        remove.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
    }
    release(w);

    // the broadphase: steps after a commit and after a removal against steady steps, 341 blocks resident and 300 movers
    ecs::World z;
    if (!reserve_static_blocks(z, kGridSide * kGridSide, 1, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::string fit;
    const std::vector<std::uint32_t> counts = large_world_counts(fit);
    const std::vector<std::uint32_t> zone = resident_chunks(341);
    std::vector<BlockInput> inputs(zone.size());
    for (std::size_t i = 0; i < zone.size(); ++i) large_world_block(zone[i], counts[zone[i]], 65, inputs[i]);
    std::vector<PreparedBlock> prepared;
    std::vector<std::int64_t> cpu_ns;
    if (!prepare_on_jobs(inputs, prepared, cpu_ns) || !commit_static_blocks(z, prepared, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const StepTimes steady = time_steps(z, zone, 300, 60);
    std::vector<double> after_commit, after_remove;
    const float dt = 1.0f / 30;
    for (std::uint32_t r = 0; r < repeat; ++r) {
        BlockInput in;
        const std::uint32_t chunk = 0;
        large_world_block(chunk, 1091, 65, in);
        PreparedBlock b;
        (void)prepare_on_a_job(in.desc, b);
        if (!commit_static_blocks(z, std::span<PreparedBlock>(&b, 1), error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::int64_t c0 = platform::thread_cpu_ns();
        step(z, dt);
        after_commit.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
        (void)remove_static_blocks(z, std::span<const std::uint32_t>(&chunk, 1));
        c0 = platform::thread_cpu_ns();
        step(z, dt);
        after_remove.push_back(static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
    }
    const std::int64_t o0 = platform::thread_cpu_ns();
    detail::table(z).system->OptimizeBroadPhase();
    const double optimize_us = static_cast<double>(platform::thread_cpu_ns() - o0) / 1000.0;
    release(z);
    print(Value(Object{{"repeat", count(repeat)}, {"records_only", Value(std::move(sizes))}, {"terrain", std::move(terrain_value)}, {"saved", std::move(saved)},
                       {"p99_commit_cpu_us", num(median(commit))}, {"p99_commit_cpu_us_max", num(*std::max_element(commit.begin(), commit.end()))},
                       {"p99_remove_cpu_us", num(median(remove))}, {"p99_remove_cpu_us_max", num(*std::max_element(remove.begin(), remove.end()))},
                       {"zone_steady_step_cpu_us", num(steady.cpu_us)}, {"zone_step_after_commit_cpu_us", num(median(after_commit))}, {"zone_step_after_remove_cpu_us", num(median(after_remove))},
                       {"zone_optimize_broadphase_cpu_us", num(optimize_us)}}));
    return 0;
}

BlockInput bench_block(std::uint32_t index, std::uint32_t side) {
    const BenchCell cell = bench_cell(index, side);
    BlockInput in;
    for (std::size_t i = 0; i < cell.boxes.size(); ++i) {
        StaticRecord r;
        r.stable_id = (static_cast<std::uint64_t>(index + 1) << 16) | i;
        r.size = cell.boxes[i].size;
        r.matrix[9] = cell.boxes[i].center.x;
        r.matrix[10] = cell.boxes[i].center.y;
        r.matrix[11] = cell.boxes[i].center.z;
        in.records.push_back(r);
    }
    in.heights = cell.heights;
    in.desc.chunk = index;
    in.desc.origin = cell.origin;
    in.desc.records = in.records;
    in.desc.terrain.stable_id = (static_cast<std::uint64_t>(index + 1) << 16) | 0xFFFFu;
    in.desc.terrain.samples = cell.samples;
    in.desc.terrain.spacing = cell.spacing;
    in.desc.terrain.origin = cell.origin;
    in.desc.terrain.heights = in.heights;
    return in;
}

}  // namespace

BlockWalkReport run_block_walk(std::uint32_t actors, std::uint32_t steps, std::uint32_t side, BlockArrival arrival, bool painted) {
    BlockWalkReport r;
    link_physics_components();
    if (!jobs::started()) jobs::start();
    side = std::max<std::uint32_t>(1, side);
    const std::uint32_t chunks = side * side;
    ecs::World w;
    std::string error;
    if (!reserve_static_blocks(w, chunks, 1, error)) { std::printf("%s\n", error.c_str()); return r; }
    std::vector<Vec3> pos, dir;
    bench_actors(actors, side, pos, dir);
    std::vector<std::uint8_t> resident(chunks, 0);
    auto cell = [&](float v) { return std::clamp(jage::core::saturate_cast<int>(std::floor(v / kBenchCellSize)), 0, static_cast<int>(side) - 1); };
    // the chunks within `ring` cells of a mover
    auto near = [&](std::uint32_t ring) {
        std::vector<std::uint8_t> out(chunks, 0);
        for (const Vec3& p : pos) {
            const int cx = cell(p.x), cz = cell(p.z), k = static_cast<int>(ring);
            for (int z = std::max(0, cz - k); z <= std::min(static_cast<int>(side) - 1, cz + k); ++z)
                for (int x = std::max(0, cx - k); x <= std::min(static_cast<int>(side) - 1, cx + k); ++x) out[static_cast<std::size_t>(z) * side + static_cast<std::size_t>(x)] = 1;
        }
        return out;
    };
    std::uint64_t shuffle = 0x5A0F'F1E5ull;
    auto shuffled = [&](std::vector<std::uint32_t> v) {
        for (std::size_t i = v.size(); i > 1; --i) std::swap(v[i - 1], v[mix(shuffle) % i]);
        return v;
    };
    MoveSettings ms;
    ms.statics_only = true;
    const float dt = 1.0f / 30;
    std::vector<MoveResult> results(actors);
    const std::vector<Vec3> start = pos;
    std::vector<std::uint32_t> was(actors);
    std::uint64_t hash = 0;
    for (std::uint32_t s = 0; s < steps; ++s) {
        const std::vector<std::uint8_t> wanted = arrival == BlockArrival::AllResident ? std::vector<std::uint8_t>(chunks, 1) : near(1);
        const std::vector<std::uint8_t> kept = arrival == BlockArrival::AllResident ? wanted : near(2);
        std::vector<std::uint32_t> add, drop;
        for (std::uint32_t c = 0; c < chunks; ++c) {
            if (wanted[c] != 0 && resident[c] == 0) add.push_back(c);
            if (kept[c] == 0 && resident[c] != 0) drop.push_back(c);
        }
        if (!drop.empty()) {
            const std::vector<std::uint32_t> order = arrival == BlockArrival::Shuffled ? shuffled(drop) : drop;
            for (std::size_t i = 0; i < order.size(); i += arrival == BlockArrival::Shuffled ? 1 : order.size()) {
                const std::size_t n = arrival == BlockArrival::Shuffled ? 1 : order.size();
                const std::int64_t c0 = platform::thread_cpu_ns();
                r.removes += remove_static_blocks(w, std::span<const std::uint32_t>(order.data() + i, n));
                r.remove_us_max = std::max(r.remove_us_max, static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
            }
            for (const std::uint32_t c : drop) resident[c] = 0;
        }
        if (!add.empty()) {
            const std::vector<std::uint32_t> order = arrival == BlockArrival::Shuffled ? shuffled(add) : add;
            std::vector<BlockInput> inputs;
            for (const std::uint32_t c : order) inputs.push_back(bench_block(c, side));
            for (BlockInput& in : inputs) {
                in.desc.records = in.records;
                in.desc.terrain.heights = in.heights;
                if (painted) paint_bench_terrain(in);
            }
            std::vector<PreparedBlock> prepared;
            std::vector<std::int64_t> cpu_ns;
            if (!prepare_on_jobs(inputs, prepared, cpu_ns)) return r;
            for (std::size_t i = 0; i < prepared.size(); i += arrival == BlockArrival::Shuffled ? 1 : prepared.size()) {
                const std::size_t n = arrival == BlockArrival::Shuffled ? 1 : prepared.size();
                const std::int64_t c0 = platform::thread_cpu_ns();
                if (!commit_static_blocks(w, std::span<PreparedBlock>(prepared.data() + i, n), error)) { std::printf("%s\n", error.c_str()); return r; }
                r.commit_us_max = std::max(r.commit_us_max, static_cast<double>(platform::thread_cpu_ns() - c0) / 1000.0);
                r.commits += static_cast<std::uint32_t>(n);
            }
            for (const std::uint32_t c : add) resident[c] = 1;
        }
        r.max_resident = std::max(r.max_resident, stats(w).blocks);
        jobs::Counter done;
        const std::int64_t m0 = platform::monotonic_ns();
        jobs::parallel_for(jobs::ParallelForDesc{"physics.blocks.moves", "physics", actors, 8, [&](std::size_t b, std::size_t e) {
            for (std::size_t a = b; a < e; ++a) {
                const Vec3 d{dir[a].x * 5 * dt, -9.81f * dt * dt, dir[a].z * 5 * dt};
                results[a] = move(w, pos[a], d, ms);
                // a mover turns when a wall held it back, not on every ground contact
                const float dx = results[a].position.x - pos[a].x, dz = results[a].position.z - pos[a].z;
                if (dx * dx + dz * dz < 0.25f * (d.x * d.x + d.z * d.z)) dir[a] = {-dir[a].z, 0, dir[a].x};
                pos[a] = results[a].position;
            }
        }, &done, nullptr, false});
        jobs::wait(done);
        r.moves_us += static_cast<double>(platform::monotonic_ns() - m0) / 1000.0;
        for (std::size_t a = 0; a < actors; ++a) {
            const std::uint32_t c = static_cast<std::uint32_t>(cell(pos[a].z)) * side + static_cast<std::uint32_t>(cell(pos[a].x));
            if (s > 0 && c != was[a]) ++r.chunks_entered;
            was[a] = c;
        }
        for (const MoveResult& m : results) {
            const std::uint64_t fields[3] = {m.ground_stable_id, (static_cast<std::uint64_t>(m.hits) << 8) | (m.grounded ? 1u : 0u) | (m.stepped ? 2u : 0u), m.ground.id()};
            hash = core::xxh64(&m.position, sizeof m.position, hash);
            hash = core::xxh64(&m.ground_normal, sizeof m.ground_normal, hash);
            hash = core::xxh64(fields, sizeof fields, hash);
        }
    }
    for (std::size_t a = 0; a < actors; ++a) r.travel_m += static_cast<double>(std::sqrt((pos[a].x - start[a].x) * (pos[a].x - start[a].x) + (pos[a].z - start[a].z) * (pos[a].z - start[a].z))) / static_cast<double>(actors);
    r.steps = steps;
    r.moves_us /= std::max<std::uint32_t>(1, steps);
    r.hash = hash;
    r.ok = true;
    release(w);
    return r;
}

namespace {

// The terrain seam rule's cost: 3 x 3 tiles of 32 m on shared rolling ground, with the apron (and so the triangle discard and Jolt's
// enhanced internal edge removal) and without, the same spheres rolling over both; steps, contacts, rays and the discard test alone.
struct SeamRun { double step_us = 0, contacts = 0, ray_ns = 0, read_us = 0, active_us = 0; std::uint64_t logged = 0; std::uint32_t active = 0; };
struct SeamOptions { bool painted = false; std::uint32_t log = 0; };
SeamRun seam_run(std::uint32_t apron, bool holes, std::uint32_t bodies, std::uint32_t steps, std::uint32_t rays, double& discard_ns, const SeamOptions& o = {}) {
    constexpr std::uint32_t kSamples = 33;
    const auto ground = [](float x, float z) {
        return 3.0f + 2.0f * static_cast<float>(jage::core::detmath::sin(static_cast<double>(x * 0.13f))) * static_cast<float>(jage::core::detmath::cos(static_cast<double>(z * 0.11f)));
    };
    ecs::World w;
    std::string error;
    SeamRun r;
    if (!reserve_static_blocks(w, 9, 1, error)) { std::printf("%s\n", error.c_str()); return r; }
    std::vector<std::vector<float>> heights(9);
    std::vector<BlockInput> painting(9);
    std::vector<PreparedBlock> prepared(9);
    const std::vector<std::uint8_t> hole = holes ? centre_hole(kSamples) : std::vector<std::uint8_t>{};
    for (std::uint32_t c = 0; c < 9; ++c) {
        const std::uint32_t m = kSamples + 2 * apron;
        const Vec3 origin{static_cast<float>(c % 3) * 32, 0, static_cast<float>(c / 3) * 32};
        for (std::uint32_t j = 0; j < m; ++j)
            for (std::uint32_t i = 0; i < m; ++i)
                heights[c].push_back(ground(origin.x + static_cast<float>(i) - static_cast<float>(apron), origin.z + static_cast<float>(j) - static_cast<float>(apron)));
        StaticBlockDesc d;
        d.chunk = c;
        d.origin = origin;
        d.terrain.stable_id = 0x4000'2000u + c;
        d.terrain.samples = kSamples;
        d.terrain.origin = origin;
        d.terrain.heights = heights[c];
        d.terrain.apron = apron;
        d.terrain.min_height = -100;
        d.terrain.max_height = 100;
        d.terrain.holes = hole;
        if (o.painted) {
            painting[c].desc = d;
            paint_bench_terrain(painting[c]);
            d = painting[c].desc;
        }
        if (!prepare_static_block(d, prepared[c], error)) { std::printf("%s\n", error.c_str()); return r; }
    }
    if (!commit_static_blocks(w, prepared, error)) { std::printf("%s\n", error.c_str()); return r; }
    set_contact_log(w, o.log);
    std::uint64_t state = 0x5EA35u;
    for (std::uint32_t b = 0; b < bodies; ++b) {
        const float x = 2 + unit(state) * 92, z = 2 + unit(state) * 92, angle = unit(state) * 6.2831853f;
        const ecs::Entity e = w.create<scene::Transform, RigidBody, Collider>();
        w.get<scene::Transform>(e)->position = {x, ground(x, z) + 0.45f, z};
        RigidBody& rb = *w.get<RigidBody>(e);
        double s = 0, c = 0;
        jage::core::detmath::sincos(static_cast<double>(angle), s, c);
        rb.linear_velocity = {5 * static_cast<float>(c), 0, 5 * static_cast<float>(s)};
        rb.allow_sleep = false;
        Collider& col = *w.get<Collider>(e);
        col.shape = ShapeKind::Sphere;
        col.size = {0.8f, 0.8f, 0.8f};
    }
    for (int i = 0; i < 60; ++i) step(w, 1.0f / 60);
    double contacts = 0;
    std::uint64_t cursor = 0;
    std::vector<ContactRecord> records(4096);
    std::int64_t stepping = 0;
    for (std::uint32_t i = 0; i < steps; ++i) {
        const std::int64_t t0 = platform::monotonic_ns();
        step(w, 1.0f / 60);
        stepping += platform::monotonic_ns() - t0;
        contacts += stats(w).contacts;
        // a reader drains the log between steps, as audio does
        if (o.log != 0) { const std::int64_t q0 = platform::monotonic_ns(); r.logged += read_contacts(w, cursor, records); r.read_us += static_cast<double>(platform::monotonic_ns() - q0) / 1000.0; }
    }
    r.step_us = static_cast<double>(stepping) / 1000.0 / steps;
    r.read_us /= steps;
    r.contacts = contacts / steps;
    if (o.log != 0) {
        std::vector<ActiveContact> active(1024);
        constexpr int kCalls = 200;
        const std::int64_t a0 = platform::thread_cpu_ns();
        for (int i = 0; i < kCalls; ++i) r.active = active_contacts(w, 0.0f, active);
        r.active_us = static_cast<double>(platform::thread_cpu_ns() - a0) / 1000.0 / kCalls;
    }
    std::uint64_t ray_state = 0x4A75u;
    Hit h;
    std::uint32_t found = 0;
    const std::int64_t q0 = platform::thread_cpu_ns();
    for (std::uint32_t i = 0; i < rays; ++i) found += raycast(w, {unit(ray_state) * 96, 20, unit(ray_state) * 96}, {0, -1, 0}, 40, h) ? 1u : 0u;
    r.ray_ns = static_cast<double>(platform::thread_cpu_ns() - q0) / rays;
    if (found != rays && !holes) std::printf("%u of %u rays found the ground\n", found, rays);
    // the discard test alone, on a triangle of chunk 4 beside its hole's place
    detail::Table& t = detail::table(w);
    JPH::RayCastResult hit;
    if (t.system->GetNarrowPhaseQueryNoLock().CastRay(JPH::RRayCast(JPH::RVec3(40.3, 20.0, 48.4), JPH::Vec3(0, -40, 0)), hit)) {
        JPH::BodyLockRead lock(t.system->GetBodyLockInterfaceNoLock(), hit.mBodyID);
        const JPH::Shape* shape = lock.GetBody().GetShape();
        std::uint32_t kept = 0;
        const std::int64_t d0 = platform::thread_cpu_ns();
        for (int i = 0; i < 10'000'000; ++i) kept += detail::terrain_discards(t, shape, hit.mSubShapeID2) ? 0u : 1u;
        discard_ns = static_cast<double>(platform::thread_cpu_ns() - d0) / 1e7;
        if (kept != 10'000'000) std::printf("the middle triangle was discarded\n");
    }
    release(w);
    return r;
}

int seam_report(std::uint32_t bodies, std::uint32_t steps, std::uint32_t rays) {
    link_physics_components();
    double bare_discard = 0, apron_discard = 0, hole_discard = 0;
    const SeamRun bare = seam_run(0, false, bodies, steps, rays, bare_discard), apron = seam_run(kTerrainApron, false, bodies, steps, rays, apron_discard);
    const SeamRun holed = seam_run(kTerrainApron, true, bodies, steps, rays, hole_discard);
    const double per_contact = apron.contacts > 0 ? (apron.step_us - bare.step_us) * 1000.0 / apron.contacts : 0;
    // the per-quad material and the contact log on the apron's tiles: painted with the log off, then on with a reader each step
    double painted_discard = 0, logged_discard = 0;
    const SeamRun painted = seam_run(kTerrainApron, false, bodies, steps, rays, painted_discard, SeamOptions{true, 0});
    const SeamRun logged = seam_run(kTerrainApron, false, bodies, steps, rays, logged_discard, SeamOptions{true, 1024});
    print(Value(Object{{"bodies", count(bodies)}, {"steps", count(steps)}, {"rays", count(rays)},
                       {"painted", Value(Object{{"step_us", num(painted.step_us)}, {"contact_pairs", num(painted.contacts)}})},
                       {"painted_log", Value(Object{{"step_us", num(logged.step_us)}, {"records_per_step", num(static_cast<double>(logged.logged) / steps)}, {"read_us", num(logged.read_us)},
                                                    {"active_pairs", count(logged.active)}, {"active_contacts_us", num(logged.active_us)}})},
                       {"without_apron", Value(Object{{"step_us", num(bare.step_us)}, {"contact_pairs", num(bare.contacts)}, {"ray_ns", num(bare.ray_ns)}, {"discard_test_ns", num(bare_discard)}})},
                       {"apron", Value(Object{{"step_us", num(apron.step_us)}, {"contact_pairs", num(apron.contacts)}, {"ray_ns", num(apron.ray_ns)}, {"discard_test_ns", num(apron_discard)}})},
                       {"apron_with_holes", Value(Object{{"step_us", num(holed.step_us)}, {"contact_pairs", num(holed.contacts)}, {"ray_ns", num(holed.ray_ns)}, {"discard_test_ns", num(hole_discard)}})},
                       {"step_delta_ns_per_contact_pair", num(per_contact)}, {"ray_delta_ns", num(apron.ray_ns - bare.ray_ns)}}));
    return 0;
}

// blocks: a ray names a record's stable id, and movers walking over streamed blocks arriving in a shuffled order match an all-resident run
bool probe_blocks() {
    const BlockWalkReport all = run_block_walk(12, 90, 6, BlockArrival::AllResident), shuffled = run_block_walk(12, 90, 6, BlockArrival::Shuffled);
    if (!all.ok || !shuffled.ok || all.hash != shuffled.hash) { core::emit(core::Severity::Error, "physics", "movers on shuffled static blocks differ from an all-resident run"); return false; }
    link_physics_components();
    ecs::World w;
    std::string error;
    BlockInput in = bench_block(0, 1);
    in.desc.records = in.records;
    in.desc.terrain.heights = in.heights;
    PreparedBlock b;
    Hit h;
    const bool hit = reserve_static_blocks(w, 1, 1, error) && prepare_static_block(in.desc, b, error) && commit_static_blocks(w, std::span<PreparedBlock>(&b, 1), error) &&
                     raycast(w, {in.records[0].matrix[9], 10, in.records[0].matrix[11]}, {0, -1, 0}, 20, h) && h.stable_id == in.records[0].stable_id && h.chunk == 0;
    release(w);
    if (!hit) { core::emit(core::Severity::Error, "physics", "a ray onto a static block did not name its record: " + error); return false; }
    return true;
}
}  // namespace

int cmd_physics_blocks(std::span<const std::string_view> args) {
    const std::string_view sub = args.empty() ? std::string_view{} : args[0];
    const std::span<const std::string_view> rest = args.empty() ? args : args.subspan(1);
    if (sub == "step") {
        if (!jobs::started()) jobs::start(number(rest, "--threads", "0"));
        std::string error;
        const std::vector<std::uint32_t> counts = large_world_counts(error);
        if (counts.empty()) { std::printf("the large-world collider distribution does not fit: %s\n", error.c_str()); return 1; }
        const std::vector<std::uint32_t> chunks = resident_chunks(number(rest, "--chunks", "9"));
        const std::uint32_t per_chunk = number(rest, "--per-chunk", "0"), movers = number(rest, "--movers", "300"), steps = std::max<std::uint32_t>(1, number(rest, "--steps", "120"));
        if (flag(rest, "--entities")) return step_entities(chunks, counts, per_chunk, movers, steps);
        return step_blocks(chunks, counts, per_chunk, number(rest, "--terrain", "513"), movers, steps);
    }
    if (sub == "build") {
        if (!jobs::started()) jobs::start(number(rest, "--threads", "0"));
        return build_report(std::max<std::uint32_t>(1, number(rest, "--repeat", "5")), std::max<std::uint32_t>(4, number(rest, "--terrain", "513")));
    }
    if (sub == "seams") {
        if (!jobs::started()) jobs::start(number(rest, "--threads", "0"));
        return seam_report(std::max<std::uint32_t>(1, number(rest, "--bodies", "1000")), std::max<std::uint32_t>(1, number(rest, "--steps", "300")), std::max<std::uint32_t>(1, number(rest, "--rays", "200000")));
    }
    if (sub == "walk") {
        if (!jobs::started()) jobs::start(number(rest, "--threads", "0"));
        const std::uint32_t actors = std::max<std::uint32_t>(1, number(rest, "--actors", "300")), steps = std::max<std::uint32_t>(1, number(rest, "--steps", "900"));
        const std::uint32_t side = std::max<std::uint32_t>(1, number(rest, "--side", "32"));
        Array runs;
        const BlockWalkReport painted = run_block_walk(actors, steps, side, BlockArrival::AllResident, true);
        for (const BlockArrival a : {BlockArrival::AllResident, BlockArrival::Streamed, BlockArrival::Shuffled}) {
            const BlockWalkReport r = run_block_walk(actors, steps, side, a);
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(r.hash));
            runs.push_back(Value(Object{{"arrival", Value(a == BlockArrival::AllResident ? "all-resident" : a == BlockArrival::Streamed ? "streamed" : "shuffled")}, {"ok", Value(r.ok)},
                                        {"hash", Value(std::string(hex))}, {"commits", count(r.commits)}, {"removes", count(r.removes)}, {"max_resident", count(r.max_resident)},
                                        {"commit_cpu_us_max", num(r.commit_us_max)}, {"remove_cpu_us_max", num(r.remove_us_max)},
                                        {"travel_m", num(r.travel_m)}, {"chunks_entered", count(r.chunks_entered)}, {"moves_us", num(r.moves_us)}}));
        }
        {
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(painted.hash));
            runs.push_back(Value(Object{{"arrival", Value("all-resident-painted")}, {"ok", Value(painted.ok)}, {"hash", Value(std::string(hex))}, {"moves_us", num(painted.moves_us)}}));
        }
        print(Value(Object{{"actors", count(actors)}, {"steps", count(steps)}, {"side", count(side)}, {"workers", count(jobs::worker_count())}, {"runs", Value(std::move(runs))}}));
        return 0;
    }
    std::printf("usage: jage physics blocks step [--chunks k] [--per-chunk n] [--entities] [--terrain samples] [--movers n] [--steps n] [--threads n] | build [--repeat n] [--terrain samples] [--threads n] | walk [--actors n] [--steps n] [--side n] [--threads n] | seams [--bodies n] [--steps n] [--rays n] [--threads n]\n");
    return 2;
}

}  // namespace jage::physics

JAGE_TEST_SCENE_PROBE("blocks", "physics", &jage::physics::probe_blocks);
