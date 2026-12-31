#include "jage/vfx/simulate.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/vfx/curves.hpp"

namespace jage::vfx {
namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDeg = kPi / 180.0f;

template <typename T>
const T* read(const ecs::World& w, ecs::Entity e) noexcept { return w.get_read<T>(e); }

inline float lifetime_t(float remaining, float life) noexcept { return life > 0 ? std::clamp(1.0f - remaining / life, 0.0f, 1.0f) : 1.0f; }
inline float lifetime_t(const Particle& p) noexcept { return lifetime_t(p.remaining, p.lifetime); }

struct NoiseBlock {
    static constexpr std::size_t width = 128;  // whole groups of eight keep the same lanes and scalar tail
    schema::Vec3 base[width], points[width], octave[width], sum[width];
    std::int32_t cells[width];
    float scroll[width];

    void offset(std::size_t i, double distance, StepResult& work) noexcept {
        const double whole = std::floor(distance);
        cells[i] = lattice_index(whole);
        scroll[i] = std::isfinite(distance) ? static_cast<float>(distance - whole) : 0.0f;
        ++work.noise_scrolls;
    }

    void sample(const ParticleNoise& n, const ParticleState& state, const ParticleData& data, std::size_t first, float dt, StepResult& work) noexcept {
        const std::size_t count = std::min(width, data.particles.size() - first);
        work.noise_points += static_cast<std::uint32_t>(count);
        if (n.scroll_speed.mode == ParticleCurveMode::Constant) {
            if (first == 0) {
                offset(0, static_cast<double>(n.scroll_speed.constant) * state.elapsed, work);
                std::fill_n(cells, count, cells[0]);
                std::fill_n(scroll, count, scroll[0]);
            }
        } else {
            for (std::size_t i = 0; i < count; ++i) {
                const Particle& p = data.particles[first + i];
                const float remaining = p.remaining - dt;
                if (remaining <= 0) { cells[i] = 0; scroll[i] = 0; continue; }
                const float speed = evaluate_drawn(n.scroll_speed, lifetime_t(remaining, p.lifetime), p.seed, channel::kNoise);
                offset(i, static_cast<double>(speed) * state.elapsed, work);
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            base[i] = data.particles[first + i].position * n.frequency;
            sum[i] = {};
        }
        float amp = 1, freq = 1;
        for (std::uint32_t o = 0; o < std::clamp(n.octaves, 1u, 4u); ++o) {
            if (o != 0) {
                for (std::size_t i = 0; i < count; ++i) points[i] = base[i] * freq;
            }
            noise3_channels({o == 0 ? base : points, count}, {cells, count}, {scroll, count}, state.seed, {octave, count});
            for (std::size_t i = 0; i < count; ++i) sum[i] += octave[i] * amp;
            amp *= n.octave_multiplier;
            freq *= n.octave_scale;
        }
    }
};

schema::Vec3 random_unit(std::uint32_t seed, std::uint32_t c1, std::uint32_t c2) noexcept {
    const float z = random01(seed, c1) * 2 - 1, a = random01(seed, c2) * 2 * kPi;
    const float r = std::sqrt(std::max(0.0f, 1 - z * z));
    return {r * dcos(a), r * dsin(a), z};
}

inline schema::Vec3 vec3_curve(const ParticleCurve& x, const ParticleCurve& y, const ParticleCurve& z, float t, std::uint32_t seed, std::uint32_t ch) noexcept {
    return {evaluate(x, t, random01(seed, ch)), evaluate(y, t, random01(seed, ch + 1000)), evaluate(z, t, random01(seed, ch + 2000))};
}

inline float speed_t(const schema::Vec2& range, float speed) noexcept {
    const float span = range.y - range.x;
    return span != 0 ? std::clamp((speed - range.x) / span, 0.0f, 1.0f) : 0.0f;
}

std::mutex g_meshes_mutex;
// a bound mesh: sampled ones (the VFX graph's) go after two sweeps in a row that found no holder; the Mesh shape's stay
struct MeshEntry { std::shared_ptr<const ShapeMesh> mesh; bool sampled = false; std::uint32_t unheld = 0; };
std::unordered_map<std::uint64_t, MeshEntry> g_meshes;

// a point of a mesh: a vertex, a point on an edge or on a triangle (by area), with its interpolated normal
void mesh_point(const ParticleShape& s, const ShapeMesh& m, std::uint32_t seed, schema::Vec3& pos, schema::Vec3& dir) noexcept {
    const std::size_t tris = m.indices.size() / 3;
    if (m.positions.empty()) { pos = {}; dir = {0, 0, -1}; return; }
    auto normal = [&](std::uint32_t i) { return i < m.normals.size() ? m.normals[i] : schema::Vec3{0, 1, 0}; };
    if (s.placement == ParticleMeshPlacement::Vertex || tris == 0) {
        const auto v = static_cast<std::uint32_t>(random01(seed, channel::kShape) * static_cast<float>(m.positions.size())) % static_cast<std::uint32_t>(m.positions.size());
        pos = m.positions[v];
        dir = normal(v);
    } else {
        std::size_t t = 0;
        if (s.placement == ParticleMeshPlacement::Triangle && !m.area.empty() && m.area.back() > 0) {
            const float pick = random01(seed, channel::kShape) * m.area.back();
            t = static_cast<std::size_t>(std::upper_bound(m.area.begin(), m.area.end(), pick) - m.area.begin());
            t = std::min(t, tris - 1);
        } else {
            t = static_cast<std::size_t>(random01(seed, channel::kShape) * static_cast<float>(tris)) % tris;
        }
        const std::uint32_t a = m.indices[t * 3], b = m.indices[t * 3 + 1], c = m.indices[t * 3 + 2];
        float u = random01(seed, channel::kShape2), v = random01(seed, channel::kShape3);
        if (s.placement == ParticleMeshPlacement::Edge) {
            // one of the triangle's three edges
            const auto edge = static_cast<int>(random01(seed, channel::kShape4) * 3) % 3;
            const std::uint32_t e0 = edge == 0 ? a : edge == 1 ? b : c, e1 = edge == 0 ? b : edge == 1 ? c : a;
            pos = lerp(m.positions[e0], m.positions[e1], u);
            dir = normalize(lerp(normal(e0), normal(e1), u));
        } else {
            if (u + v > 1) { u = 1 - u; v = 1 - v; }
            pos = m.positions[a] + (m.positions[b] - m.positions[a]) * u + (m.positions[c] - m.positions[a]) * v;
            dir = normalize(normal(a) * (1 - u - v) + normal(b) * u + normal(c) * v);
        }
    }
    pos += dir * s.normal_offset;
    if (s.model_frame) { pos = {-pos.x, pos.y, -pos.z}; dir = {-dir.x, dir.y, -dir.z}; }
}

// a shape's local emission point and direction (JAGE shape space: cones and hemispheres open along -z, Unity's +z mirrored)
void shape_point(const ParticleShape& s, std::uint32_t seed, float arc_phase, schema::Vec3& pos, schema::Vec3& dir) noexcept {
    if (s.kind == ParticleShapeKind::Mesh) {
        const std::shared_ptr<const ShapeMesh> m = shape_mesh(s.mesh.id);
        if (m != nullptr) { mesh_point(s, *m, seed, pos, dir); return; }
        pos = {};
        dir = {0, 1, 0};
        return;
    }
    const float u1 = random01(seed, channel::kShape), u2 = random01(seed, channel::kShape2), u3 = random01(seed, channel::kShape3);
    float phi = s.arc * kDeg * arc_phase;
    if (s.arc_spread > 0) { const float step = s.arc_spread * s.arc * kDeg; phi = std::floor(phi / step + 0.5f) * step; }
    const float thick = std::clamp(s.radius_thickness, 0.0f, 1.0f);
    switch (s.kind) {
        case ParticleShapeKind::Sphere:
        case ParticleShapeKind::Hemisphere: {
            dir = random_unit(seed, channel::kShape, channel::kShape2);
            if (s.kind == ParticleShapeKind::Hemisphere && dir.z > 0) dir.z = -dir.z;
            const float inner = (1 - thick) * (1 - thick) * (1 - thick);
            const float r = s.radius * static_cast<float>(core::detmath::cbrt(static_cast<double>(inner + (1 - inner) * u3)));
            pos = dir * r;
            return;
        }
        case ParticleShapeKind::Cone:
        case ParticleShapeKind::ConeVolume: {
            const float inner = (1 - thick) * (1 - thick);
            const float f = std::sqrt(inner + (1 - inner) * u3);  // area-uniform in the ring
            const float c = dcos(phi), sn = dsin(phi);
            const float a = std::clamp(s.angle, 0.0f, 90.0f) * kDeg * f;
            dir = {c * dsin(a), sn * dsin(a), -dcos(a)};
            pos = {c * s.radius * f, sn * s.radius * f, 0};
            if (s.kind == ParticleShapeKind::ConeVolume) pos = pos + dir * (s.length * u2);
            return;
        }
        case ParticleShapeKind::Box:
        case ParticleShapeKind::BoxShell:
        case ParticleShapeKind::BoxEdge: {
            schema::Vec3 p{u1 - 0.5f, u2 - 0.5f, u3 - 0.5f};
            if (s.kind != ParticleShapeKind::Box) {
                // onto a face (shell) or an edge, chosen by the stream
                const auto axis = static_cast<int>(random01(seed, channel::kShape4) * 3) % 3;
                const float side = random01(seed, channel::kShape5) < 0.5f ? -0.5f : 0.5f;
                float* c[3] = {&p.x, &p.y, &p.z};
                *c[axis] = side;
                if (s.kind == ParticleShapeKind::BoxEdge) *c[(axis + 1) % 3] = random01(seed, channel::kShape5 + 100) < 0.5f ? -0.5f : 0.5f;
                const float t[3] = {s.box_thickness.x, s.box_thickness.y, s.box_thickness.z};
                *c[axis] -= side * t[axis] * random01(seed, channel::kShape3 + 100);
            }
            pos = p;
            dir = {0, 0, -1};
            return;
        }
        case ParticleShapeKind::Circle: {
            const float inner = (1 - thick) * (1 - thick);
            const float r = s.radius * std::sqrt(inner + (1 - inner) * u3);
            dir = {dcos(phi), dsin(phi), 0};
            pos = dir * r;
            return;
        }
        case ParticleShapeKind::Edge: {
            pos = {(u1 * 2 - 1) * s.radius, 0, 0};
            dir = {0, 1, 0};
            return;
        }
        case ParticleShapeKind::Donut: {
            const float c = dcos(phi), sn = dsin(phi), tube = u2 * 2 * kPi;
            const float inner = (1 - thick) * (1 - thick);
            const float r = s.donut_radius * std::sqrt(inner + (1 - inner) * u3);
            const schema::Vec3 ring{c * s.radius, sn * s.radius, 0};
            dir = {c * dcos(tube), sn * dcos(tube), dsin(tube)};
            pos = ring + dir * r;
            return;
        }
        case ParticleShapeKind::Rectangle: {
            pos = {u1 - 0.5f, u2 - 0.5f, 0};
            dir = {0, 0, -1};
            return;
        }
        case ParticleShapeKind::Mesh: break;
    }
    pos = {};
    dir = {0, 0, -1};
}

float arc_phase(const ParticleShape& s, const ParticleState& st, std::uint32_t seed, std::uint32_t index, std::uint32_t count) noexcept {
    switch (s.arc_mode) {
        case ParticleArcMode::Random: return random01(seed, channel::kShape4 + 7);
        case ParticleArcMode::Loop: { const double x = st.elapsed * static_cast<double>(s.arc_speed); return static_cast<float>(x - std::floor(x)); }
        case ParticleArcMode::PingPong: { const double x = st.elapsed * static_cast<double>(s.arc_speed); const auto f = static_cast<float>(x - 2 * std::floor(x / 2)); return f <= 1 ? f : 2 - f; }
        case ParticleArcMode::BurstSpread: return count > 0 ? static_cast<float>(index) / static_cast<float>(count) : 0.0f;
    }
    return 0;
}

scene::Mat4 shape_matrix(const ParticleShape& s) noexcept {
    return scene::Mat4::trs(s.position, euler_degrees(s.rotation), s.scale);
}

}  // namespace

void shape_mesh_areas(ShapeMesh& mesh) {
    mesh.area.clear();
    float sum = 0;
    const std::size_t n = mesh.positions.size();
    for (std::size_t t = 0; n > 0 && t + 2 < mesh.indices.size(); t += 3) {
        const schema::Vec3 a = mesh.positions[mesh.indices[t] % n], b = mesh.positions[mesh.indices[t + 1] % n], c = mesh.positions[mesh.indices[t + 2] % n];
        sum += 0.5f * length(cross(b - a, c - a));
        mesh.area.push_back(sum);
    }
}

std::vector<float> pack_sample_set(const ShapeMesh& m) {
    const std::size_t nv = m.positions.size(), nt = m.indices.size() / 3;
    std::vector<float> out((1 + nv * 3 + nt) * 4, 0.0f);
    const std::uint32_t head[2] = {static_cast<std::uint32_t>(nv), static_cast<std::uint32_t>(nt)};
    std::memcpy(out.data(), head, sizeof head);
    for (std::size_t v = 0; v < nv; ++v) {
        float* r = out.data() + (1 + v * 3) * 4;
        const schema::Vec3 p = m.positions[v], n = m.normals.size() == nv ? m.normals[v] : schema::Vec3{0, 1, 0};
        const schema::Vec2 uv = m.uvs.size() == nv ? m.uvs[v] : schema::Vec2{};
        const schema::Color c = m.colors.size() == nv ? m.colors[v] : schema::Color{1, 1, 1, 1};
        const float rows[12] = {p.x, p.y, p.z, uv.x, n.x, n.y, n.z, uv.y, c.r, c.g, c.b, c.a};
        std::memcpy(r, rows, sizeof rows);
    }
    for (std::size_t t = 0; t < nt; ++t) {
        float* r = out.data() + (1 + nv * 3 + t) * 4;
        std::memcpy(r, &m.indices[t * 3], 12);
        r[3] = m.area.size() == nt ? m.area[t] : 0.0f;
    }
    return out;
}

std::uint64_t next_sample_version() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void bind_shape_mesh(std::uint64_t id, ShapeMesh mesh, bool sampled) {
    shape_mesh_areas(mesh);
    mesh.packed = pack_sample_set(mesh);
    mesh.version = next_sample_version();
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    MeshEntry& e = g_meshes[id];
    // a binding the Mesh shape made stays the Mesh shape's
    e.sampled = sampled && (e.mesh == nullptr || e.sampled);
    e.unheld = 0;
    e.mesh = std::make_shared<const ShapeMesh>(std::move(mesh));
}

std::shared_ptr<const ShapeMesh> shape_mesh(std::uint64_t id) noexcept {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    const auto it = g_meshes.find(id);
    return it == g_meshes.end() ? nullptr : it->second.mesh;
}

void renew_shape_mesh(std::uint64_t id, bool sampled) noexcept {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    const auto it = g_meshes.find(id);
    if (it == g_meshes.end()) return;
    it->second.unheld = 0;
    if (!sampled) it->second.sampled = false;
}

std::size_t release_unused_sample_meshes() {
    std::vector<std::shared_ptr<const ShapeMesh>> gone;  // destroyed outside the lock
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    for (auto it = g_meshes.begin(); it != g_meshes.end();) {
        MeshEntry& e = it->second;
        e.unheld = e.mesh.use_count() > 1 ? 0u : e.unheld + 1u;
        if (e.sampled && e.unheld >= 2) { gone.push_back(std::move(e.mesh)); it = g_meshes.erase(it); continue; }
        ++it;
    }
    return gone.size();
}

std::size_t sample_mesh_count() noexcept {
    const std::lock_guard<std::mutex> lock(g_meshes_mutex);
    std::size_t n = 0;
    for (const auto& [id, e] : g_meshes) n += e.sampled ? 1u : 0u;
    return n;
}

Modules Modules::of(const ecs::World& w, ecs::Entity e) noexcept {
    Modules m;
    m.main = read<ParticleEmitter>(w, e);
    m.shape = read<ParticleShape>(w, e);
    m.velocity = read<ParticleVelocity>(w, e);
    m.limit = read<ParticleLimitVelocity>(w, e);
    m.inherit = read<ParticleInheritVelocity>(w, e);
    m.force = read<ParticleForce>(w, e);
    m.color = read<ParticleColorOverLifetime>(w, e);
    m.color_speed = read<ParticleColorBySpeed>(w, e);
    m.size = read<ParticleSizeOverLifetime>(w, e);
    m.size_speed = read<ParticleSizeBySpeed>(w, e);
    m.rotation = read<ParticleRotationOverLifetime>(w, e);
    m.rotation_speed = read<ParticleRotationBySpeed>(w, e);
    m.noise = read<ParticleNoise>(w, e);
    m.collision = read<ParticleCollision>(w, e);
    m.decals = read<ParticleCollisionDecal>(w, e);
    m.subs = read<ParticleSubEmitters>(w, e);
    m.sheet = read<ParticleTextureSheet>(w, e);
    m.trails = read<ParticleTrails>(w, e);
    m.renderer = read<ParticleRenderer>(w, e);
    m.lod = read<ParticleLod>(w, e);
    return m;
}

scene::Mat4 simulation_to_world(const ParticleEmitter& main, const Frame& f) noexcept {
    if (main.simulation_space == ParticleSpace::World) return scene::Mat4{};
    const scene::Mat4& base = main.simulation_space == ParticleSpace::Custom ? f.custom : f.emitter;
    if (main.scaling_mode == ParticleScaling::Hierarchy) return base;
    const schema::Vec3 pos{base.m[12], base.m[13], base.m[14]};
    const schema::Vec3 s = main.scaling_mode == ParticleScaling::Local ? f.local_scale : schema::Vec3{1, 1, 1};
    return scene::Mat4::trs(pos, rotation_of(base), s);
}

float size_scale(const ParticleEmitter& main, const Frame& f) noexcept {
    if (main.scaling_mode == ParticleScaling::Shape) return 1;
    const schema::Vec3 s = main.scaling_mode == ParticleScaling::Local ? f.local_scale : scale_of(main.simulation_space == ParticleSpace::Custom ? f.custom : f.emitter);
    return (std::fabs(s.x) + std::fabs(s.y) + std::fabs(s.z)) / 3.0f;
}

void play(const ParticleEmitter& main, ParticleState& state, std::uint64_t entity_id) noexcept {
    const std::uint32_t plays = state.loops + state.serial;  // differs between plays of one entity
    state.seed = main.auto_random_seed ? hash32(static_cast<std::uint32_t>(entity_id) ^ hash32(static_cast<std::uint32_t>(entity_id >> 32)), plays + 1) : main.seed;
    state.time = 0;
    state.elapsed = 0;
    state.loops = 0;
    state.emit_carry = 0;
    state.distance_carry = 0;
    state.emitting = true;
    state.playing = true;
    state.finished = false;
    state.burst_cycles.clear();
    const float r = random01(state.seed, channel::kDelay);
    state.delay = main.start_delay + (std::max(main.start_delay, main.start_delay_max) - main.start_delay) * r;
}

std::uint32_t emit(const Modules& m, ParticleState& state, ParticleData& data, const Frame& f, std::uint32_t count, const EmitValues* values) {
    if (m.main == nullptr) return 0;
    const ParticleEmitter& main = *m.main;
    const std::uint32_t room = main.max_particles > data.particles.size() ? static_cast<std::uint32_t>(main.max_particles - data.particles.size()) : 0;
    count = std::min({count, room, f.budget});
    if (count == 0) return 0;
    const float tn = main.duration > 0 ? std::clamp(state.time / main.duration, 0.0f, 1.0f) : 0.0f;
    const bool world = main.simulation_space == ParticleSpace::World;
    const float sscale = size_scale(main, f);
    const bool shaped = Modules::on(m.shape) && (values == nullptr || values->apply_shape);
    const scene::Mat4 shape_m = shaped ? shape_matrix(*m.shape) : scene::Mat4{};
    // ScalingMode Shape scales the shape alone; the others scale it through the emitter matrix
    data.particles.reserve(data.particles.size() + count);
    for (std::uint32_t k = 0; k < count; ++k) {
        Particle p;
        p.id = ++state.serial;  // ids from 1: 0 is a particle a script made (and a TrailRenderer's points)
        p.seed = hash32(state.seed, p.id);
        const std::uint32_t s = p.seed;
        const float frac = (static_cast<float>(k) + 0.5f) / static_cast<float>(count);  // where in the update it was born
        p.lifetime = std::max(0.0001f, evaluate(main.start_lifetime, tn, random01(s, channel::kLifetime)));
        const float speed = evaluate(main.start_speed, tn, random01(s, channel::kSpeed)) * (values != nullptr ? values->speed_scale : 1.0f);
        p.size = evaluate(main.start_size, tn, random01(s, channel::kSize));
        if (main.start_size_3d && p.size != 0) p.size_axes = {1, evaluate(main.start_size_y, tn, random01(s, channel::kSizeY)) / p.size, evaluate(main.start_size_z, tn, random01(s, channel::kSizeZ)) / p.size};
        p.rotation.z = evaluate(main.start_rotation, tn, random01(s, channel::kRotation));
        if (main.start_rotation_3d) { p.rotation.x = evaluate(main.start_rotation_x, tn, random01(s, channel::kRotationX)); p.rotation.y = evaluate(main.start_rotation_y, tn, random01(s, channel::kRotationY)); }
        if (random01(s, channel::kFlip) < main.flip_rotation) p.rotation = -p.rotation;
        p.color = evaluate(main.start_color, tn, random01(s, channel::kColor));
        // the start point and direction in shape space, then simulation space
        schema::Vec3 pos{}, dir{0, 0, -1};
        if (shaped) {
            shape_point(*m.shape, s, arc_phase(*m.shape, state, s, k, count), pos, dir);
            if (m.shape->spherize_direction > 0) dir = normalize(lerp(dir, normalize(pos), m.shape->spherize_direction));
            if (m.shape->randomize_direction > 0) dir = normalize(lerp(dir, random_unit(s, channel::kShape4 + 11, channel::kShape4 + 12), m.shape->randomize_direction));
            if (m.shape->randomize_position > 0) pos = pos + random_unit(s, channel::kShape4 + 13, channel::kShape4 + 14) * (m.shape->randomize_position * random01(s, channel::kShape4 + 15));
            pos = shape_m.transform_point(pos);
            if (values != nullptr) pos = pos * values->shape_scale;
            // ScalingMode Shape: the emitter's scale shapes the emission, the particles stay unscaled
            if (main.scaling_mode == ParticleScaling::Shape && !world) pos = mul(pos, scale_of(main.simulation_space == ParticleSpace::Custom ? f.custom : f.emitter));
            dir = normalize(rotate(euler_degrees(m.shape->rotation), dir));
            if (m.shape->align_to_direction) { p.rotation.x = static_cast<float>(core::detmath::asin(static_cast<double>(std::clamp(dir.y, -1.0f, 1.0f)))); p.rotation.y = datan2(-dir.x, -dir.z); }
        }
        schema::Vec3 velocity = dir * speed;
        if (world) {
            // the emitter between its last and current pose: spawns along a moving emitter's path, not in clumps
            const schema::Vec3 now{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]}, before{f.previous.m[12], f.previous.m[13], f.previous.m[14]};
            const scene::Mat4 at = main.scaling_mode == ParticleScaling::Local ? scene::Mat4::trs(now, rotation_of(f.emitter), f.local_scale) : f.emitter;
            const schema::Vec3 slide = lerp(before, now, frac) - now;
            pos = at.transform_point(pos) + slide;
            velocity = normalize(transform_vector(f.emitter, dir)) * speed;
        }
        if (values != nullptr && values->has_origin) {
            const schema::Vec3 now{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]};
            pos += world ? values->origin - now : simulation_to_world(main, f).inverse().transform_point(values->origin);
        }
        if (Modules::on(m.inherit) && m.inherit->mode == ParticleInheritMode::Initial) {
            const schema::Vec3 ev = f.dt > 0 ? (schema::Vec3{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]} - schema::Vec3{f.previous.m[12], f.previous.m[13], f.previous.m[14]}) * (1.0f / f.dt) : schema::Vec3{};
            const schema::Vec3 add = ev * evaluate(m.inherit->multiplier, 0, random01(s, channel::kInherit));
            velocity += world ? add : rotate(schema::Quat{-rotation_of(f.emitter).x, -rotation_of(f.emitter).y, -rotation_of(f.emitter).z, rotation_of(f.emitter).w}, add);
        }
        if (values != nullptr) {
            if (values->has_position) pos = values->position;
            if (values->has_velocity) velocity = values->velocity;
            if (values->has_size) p.size = values->size;
            if (values->has_lifetime) p.lifetime = std::max(0.0001f, values->lifetime);
            if (values->has_color) p.color = values->color;
            if (values->has_rotation) p.rotation.z = values->rotation;
            p.color = mul(p.color, values->tint);
            p.size *= values->size_scale;
            p.lifetime = std::max(0.0001f, p.lifetime * values->lifetime_scale);
            p.rotation.z += values->rotation_add;
        }
        (void)sscale;
        p.remaining = p.lifetime;
        p.velocity = velocity;
        // the part of the update since its birth
        const float age = values != nullptr ? 0.0f : f.dt * (1.0f - frac);
        p.position = pos + velocity * age;
        p.remaining -= age;
        data.particles.push_back(p);
    }
    return count;
}

std::uint32_t advance(const Modules& m, ParticleState& state, const Frame& f) {
    if (m.main == nullptr) return 0;
    const ParticleEmitter& main = *m.main;
    const float dt = f.dt;
    const bool first = state.elapsed == 0;  // a play's first frame travelled nothing
    state.elapsed += static_cast<double>(dt);
    if (state.delay > 0) {
        state.delay -= dt;
        if (state.delay > 0) return 0;
    }
    if (!state.playing || !state.emitting) return 0;
    const float duration = std::max(0.05f, main.duration);
    const float t0 = state.time;
    float t1 = t0 + dt;
    std::uint32_t count = 0;
    if (f.self_emission && main.emission_enabled) {
        const float tn = std::clamp(t0 / duration, 0.0f, 1.0f);
        const float rate = std::max(0.0f, evaluate(main.emission_rate, tn, random01(state.seed, channel::kBurst + state.loops)));
        state.emit_carry += rate * dt * f.rate_scale;
        const schema::Vec3 pos{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]};
        const float rate_d = std::max(0.0f, evaluate(main.emission_rate_distance, tn, 0.5f));
        if (rate_d > 0 && !first) state.distance_carry += rate_d * length(pos - state.last_position) * f.rate_scale;
        if (!(state.emit_carry >= 0)) state.emit_carry = 0;  // NaN from a NaN rate or scale emits nothing
        if (!(state.distance_carry >= 0)) state.distance_carry = 0;
        const auto from_rate = core::saturate_cast<std::uint32_t>(static_cast<double>(state.emit_carry)), from_distance = core::saturate_cast<std::uint32_t>(static_cast<double>(state.distance_carry));
        state.emit_carry -= static_cast<float>(from_rate);
        state.distance_carry -= static_cast<float>(from_distance);
        count = from_rate + from_distance;
        // bursts whose times fall into [t0, t1) of this loop
        if (state.burst_cycles.size() != main.bursts.size()) state.burst_cycles.resize(main.bursts.size(), 0u);
        auto fire = [&](float from, float to) {
            for (std::size_t b = 0; b < main.bursts.size(); ++b) {
                const ParticleBurst& burst = main.bursts[b];
                for (;;) {
                    const std::uint32_t done = state.burst_cycles[b];
                    if (burst.cycles != 0 && done >= burst.cycles) break;
                    const float at = burst.time + static_cast<float>(done) * std::max(0.0001f, burst.interval);
                    if (at >= to || at >= duration) break;
                    ++state.burst_cycles[b];
                    if (at < from) continue;
                    const std::uint32_t bs = hash32(state.seed, (state.loops << 16) ^ (static_cast<std::uint32_t>(b) << 8) ^ done);
                    if (random01(bs, channel::kBurst) >= burst.probability) continue;
                    const float r = random01(bs, channel::kBurst + 1);
                    const auto n = static_cast<std::uint32_t>(static_cast<float>(burst.count_min) + (static_cast<float>(std::max(burst.count_min, burst.count_max) - burst.count_min) + 1) * r);
                    count += core::saturate_cast<std::uint32_t>(static_cast<double>(static_cast<float>(std::min(n, std::max(burst.count_min, burst.count_max))) * f.rate_scale + 0.5f));
                }
            }
        };
        fire(t0, std::min(t1, duration));
        if (t1 >= duration && main.loop) {
            std::fill(state.burst_cycles.begin(), state.burst_cycles.end(), 0u);
            fire(0, t1 - duration);
        }
    }
    if (t1 >= duration) {
        if (main.loop) { t1 -= duration * std::floor(t1 / duration); ++state.loops; }
        else { t1 = duration; state.emitting = false; }
    }
    state.time = t1;
    return count;
}

StepResult step(const Modules& m, ParticleState& state, ParticleData& data, const Frame& f, std::vector<ParticleEvent>* events) {
    StepResult result;
    if (m.main == nullptr) return result;
    const ParticleEmitter& main = *m.main;
    const float dt = f.dt;
    const scene::Mat4 to_world = simulation_to_world(main, f);
    const bool world = main.simulation_space == ParticleSpace::World;
    const schema::Quat emitter_rot = rotation_of(f.emitter), to_world_rot = rotation_of(to_world);
    const schema::Quat inv_rot{-to_world_rot.x, -to_world_rot.y, -to_world_rot.z, to_world_rot.w};
    const schema::Vec3 gravity = world ? f.gravity : rotate(inv_rot, f.gravity);
    const float sscale = size_scale(main, f);
    auto to_sim = [&](const schema::Vec3& v, bool in_world) { return in_world == world ? v : (in_world ? rotate(inv_rot, v) : rotate(emitter_rot, v)); };
    const schema::Vec3 centre = world ? schema::Vec3{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]} : schema::Vec3{};
    const schema::Vec3 emitter_velocity = dt > 0 ? (schema::Vec3{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]} - schema::Vec3{f.previous.m[12], f.previous.m[13], f.previous.m[14]}) * (1.0f / dt) : schema::Vec3{};

    // the particles: modules, collisions, deaths (order kept: oldest first)
    std::size_t out = 0;
    const bool collide = Modules::on(m.collision);
    bool wants_birth = false;
    if (events != nullptr && m.subs != nullptr) for (const ParticleSubEmitter& sub : m.subs->emitters) wants_birth = wants_birth || sub.type == ParticleSubEmitterType::Birth;
    thread_local NoiseBlock noise;
    const bool turbulent = Modules::on(m.noise);
    for (std::size_t i = 0; i < data.particles.size(); ++i) {
        // Compaction writes only at or behind i, so the next block still holds the input particles.
        if (turbulent && i % NoiseBlock::width == 0) noise.sample(*m.noise, state, data, i, dt, result);
        Particle p = data.particles[i];
        p.remaining -= dt;
        if (p.remaining <= 0) {
            ++result.died;
            if (events != nullptr) events->push_back(ParticleEvent{ParticleSubEmitterType::Death, to_world.transform_point(p.position), transform_vector(to_world, p.velocity), p.color, p.size * sscale, p.lifetime, p.rotation.z, p.id, 0, {0, 1, 0}, {}, 0, 0});
            continue;
        }
        const float t = lifetime_t(p);
        const std::uint32_t s = p.seed;
        p.velocity += gravity * (evaluate_drawn(main.gravity_modifier, t, s, channel::kGravity) * dt);
        if (Modules::on(m.force)) {
            const std::uint32_t fs = m.force->randomized ? hash32(s, state.serial ^ static_cast<std::uint32_t>(lattice_index(std::floor(state.elapsed * 1000.0)))) : s;
            p.velocity += to_sim(vec3_curve(m.force->x, m.force->y, m.force->z, t, fs, channel::kForce), m.force->world_space) * dt;
        }
        if (Modules::on(m.limit)) {
            const ParticleLimitVelocity& l = *m.limit;
            const float factor = dpow(1.0f - std::clamp(l.dampen, 0.0f, 1.0f), dt * 30.0f);
            if (l.separate_axes) {
                schema::Vec3 v = to_sim(p.velocity, false);
                const schema::Vec3 lim = vec3_curve(l.limit, l.limit_y, l.limit_z, t, s, channel::kLimit);
                float* c[3] = {&v.x, &v.y, &v.z};
                const float lm[3] = {std::fabs(lim.x), std::fabs(lim.y), std::fabs(lim.z)};
                for (int a = 0; a < 3; ++a) if (std::fabs(*c[a]) > lm[a]) *c[a] = std::copysign(lm[a] + (std::fabs(*c[a]) - lm[a]) * factor, *c[a]);
                p.velocity = v;
            } else {
                const float lim = std::fabs(evaluate(l.limit, t, random01(s, channel::kLimit)));
                const float sp = length(p.velocity);
                if (sp > lim && sp > 0) p.velocity *= (lim + (sp - lim) * factor) / sp;
            }
            const float drag = evaluate(l.drag, t, random01(s, channel::kDrag));
            if (drag > 0) {
                float k = drag;
                if (l.multiply_drag_by_size) { const float sz = p.size * sscale * 0.5f; k *= sz * sz; }
                if (l.multiply_drag_by_velocity) k *= length(p.velocity);
                p.velocity *= std::max(0.0f, 1.0f - k * dt);
            }
        }
        schema::Vec3 animated{};
        schema::Vec3 move{};
        float speed_mod = 1;
        if (Modules::on(m.velocity)) {
            const ParticleVelocity& v = *m.velocity;
            animated = to_sim(vec3_curve(v.x, v.y, v.z, t, s, channel::kVelocity), v.world_space);
            const schema::Vec3 orbit = vec3_curve(v.orbital_x, v.orbital_y, v.orbital_z, t, s, channel::kOrbital);
            const float radial = evaluate(v.radial, t, random01(s, channel::kRadial));
            const schema::Vec3 rel = p.position - (centre + v.orbital_offset);
            if (orbit.x != 0 || orbit.y != 0 || orbit.z != 0) {
                const schema::Quat q = euler_degrees({orbit.x * dt / kDeg, orbit.y * dt / kDeg, orbit.z * dt / kDeg});
                move += rotate(q, rel) - rel;
            }
            if (radial != 0) move += normalize(rel) * (radial * dt);
            speed_mod = evaluate(v.speed_modifier, t, random01(s, channel::kSpeedModifier));
        }
        if (Modules::on(m.inherit) && m.inherit->mode == ParticleInheritMode::Current) animated += to_sim(emitter_velocity, true) * evaluate(m.inherit->multiplier, t, random01(s, channel::kInherit));
        schema::Vec3 noise_v{};
        float noise_rot = 0;
        if (turbulent) {
            const ParticleNoise& n = *m.noise;
            const schema::Vec3 sum = noise.sum[i % NoiseBlock::width];
            schema::Vec3 strength{evaluate_drawn(n.strength, t, s, channel::kNoiseX), 0, 0};
            strength.y = n.separate_axes ? evaluate_drawn(n.strength_y, t, s, channel::kNoiseY) : strength.x;
            strength.z = n.separate_axes ? evaluate_drawn(n.strength_z, t, s, channel::kNoiseZ) : strength.x;
            if (n.damping && n.frequency > 0) strength = strength * (1.0f / n.frequency);
            const auto amount = [t](const ParticleCurve& c) { return c.mode == ParticleCurveMode::Constant ? c.constant : evaluate(c, t, 0.5f); };
            noise_v = mul(sum, strength) * amount(n.position_amount);
            noise_rot = sum.x * strength.x * amount(n.rotation_amount);
        }
        const schema::Vec3 total = (p.velocity + animated + noise_v) * speed_mod;
        p.animated_velocity = (animated + noise_v) * speed_mod;
        schema::Vec3 next = p.position + total * dt + move;
        // collision: the planes (and the world collider) between the old and the new position
        if (collide) {
            const ParticleCollision& c = *m.collision;
            const float radius = p.size * sscale * 0.5f * c.radius_scale;
            const schema::Vec3 a = to_world.transform_point(p.position), b = to_world.transform_point(next);
            bool hit = false;
            schema::Vec3 hp{}, hn{0, 1, 0};
            float best = 2;
            for (const CollisionPlane& pl : f.planes) {
                const float da = dot(a - pl.point, pl.normal) - radius, db = dot(b - pl.point, pl.normal) - radius;
                if (da >= 0 && db < 0) {
                    const float u = da / (da - db);
                    if (u < best) { best = u; hit = true; hp = lerp(a, b, u); hn = pl.normal; }
                }
            }
            schema::Vec3 wp{}, wn{};
            if (c.kind == ParticleCollisionKind::World && f.world != nullptr && f.world->sweep(a, b, radius, wp, wn)) {
                const float u = length(b - a) > 0 ? length(wp - a) / length(b - a) : 0.0f;
                if (u < best) { best = u; hit = true; hp = wp; hn = wn; }
            }
            if (hit) {
                ++result.collided;
                const schema::Vec3 vw = transform_vector(to_world, p.velocity);
                const float vn = dot(vw, hn);
                const schema::Vec3 normal_part = hn * vn, tangent = vw - normal_part;
                const float bounce = evaluate(c.bounce, t, random01(s, channel::kCollision)), dampen = evaluate(c.dampen, t, random01(s, channel::kCollision + 1));
                const schema::Vec3 out_v = tangent * (1 - std::clamp(dampen, 0.0f, 1.0f)) - normal_part * bounce;
                p.velocity = world ? out_v : rotate(inv_rot, out_v) * (1.0f / std::max(1e-6f, (scale_of(to_world).x + scale_of(to_world).y + scale_of(to_world).z) / 3));
                const schema::Vec3 at = hp + hn * 0.001f;
                next = world ? at : to_world.inverse().transform_point(at);
                p.remaining -= p.lifetime * evaluate(c.lifetime_loss, t, random01(s, channel::kCollision + 2));
                const float sp = length(out_v);
                if (events != nullptr) events->push_back(ParticleEvent{ParticleSubEmitterType::Collision, hp, out_v, p.color, p.size * sscale, p.lifetime, p.rotation.z, p.id, 0, hn, hp - hn * radius, t, length(transform_vector(to_world, total))});
                if (sp < c.min_kill_speed || sp > c.max_kill_speed) p.remaining = 0;
                if (p.remaining <= 0) {
                    ++result.died;
                    if (events != nullptr) events->push_back(ParticleEvent{ParticleSubEmitterType::Death, hp, out_v, p.color, p.size * sscale, p.lifetime, p.rotation.z, p.id, 0, {0, 1, 0}, {}, 0, 0});
                    continue;
                }
            }
        }
        p.position = next;
        schema::Vec3 spin = p.angular_velocity;
        if (Modules::on(m.rotation)) {
            const ParticleRotationOverLifetime& r = *m.rotation;
            spin += r.separate_axes ? vec3_curve(r.x, r.y, r.z, t, s, channel::kRotationLife) : schema::Vec3{0, 0, evaluate(r.z, t, random01(s, channel::kRotationLife))};
        }
        if (Modules::on(m.rotation_speed)) {
            const ParticleRotationBySpeed& r = *m.rotation_speed;
            const float st = speed_t(r.range, length(total));
            spin += r.separate_axes ? vec3_curve(r.x, r.y, r.z, st, s, channel::kRotationSpeed) : schema::Vec3{0, 0, evaluate(r.z, st, random01(s, channel::kRotationSpeed))};
        }
        spin.z += noise_rot;
        if (main.flip_rotation > 0 && random01(s, channel::kFlip) < main.flip_rotation) spin = -spin;
        p.rotation += spin * dt;
        if (wants_birth) events->push_back(ParticleEvent{ParticleSubEmitterType::Birth, to_world.transform_point(p.position), transform_vector(to_world, total), p.color, p.size * sscale, p.lifetime, p.rotation.z, p.id, dt, {0, 1, 0}, {}, 0, 0});
        data.particles[out++] = p;
    }
    data.particles.resize(out);

    // the clock and emission
    const std::uint32_t count = advance(m, state, f);
    if (count > 0 && state.playing) result.emitted = emit(m, state, data, f, count, nullptr);
    if (wants_birth && result.emitted > 0)
        for (std::size_t i = data.particles.size() - result.emitted; i < data.particles.size(); ++i) {
            const Particle& p = data.particles[i];
            events->push_back(ParticleEvent{ParticleSubEmitterType::Birth, to_world.transform_point(p.position), transform_vector(to_world, p.velocity), p.color, p.size * sscale, p.lifetime, p.rotation.z, p.id, 0, {0, 1, 0}, {}, 0, 0});
        }
    state.last_position = {f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]};
    result.finished = (!state.playing || !state.emitting) && data.particles.empty();
    return result;
}

float sheet_frame(const ParticleTextureSheet& sheet, const Particle& p, float speed) noexcept {
    const std::uint32_t tx = std::max(1u, sheet.tiles_x), ty = std::max(1u, sheet.tiles_y);
    const std::uint32_t frames = sheet.animation == ParticleSheetAnimation::SingleRow ? tx : tx * ty;
    const float t = lifetime_t(p);
    float x = t;
    switch (sheet.time_mode) {
        case ParticleSheetTimeMode::Lifetime: x = t * sheet.cycle_count; break;
        case ParticleSheetTimeMode::Speed: x = speed_t(sheet.speed_range, speed); break;
        case ParticleSheetTimeMode::Fps: x = (p.lifetime - p.remaining) * sheet.fps / static_cast<float>(frames); break;
    }
    if (sheet.time_mode != ParticleSheetTimeMode::Speed) x -= std::floor(x);
    const float f = evaluate(sheet.frame_over_time, x, random01(p.seed, channel::kSheetFrame));
    const float start = evaluate(sheet.start_frame, 0, random01(p.seed, channel::kSheetStart));
    float frame = std::clamp(f * static_cast<float>(frames) + start, 0.0f, static_cast<float>(frames) - 0.0001f);
    if (sheet.animation == ParticleSheetAnimation::SingleRow) {
        std::uint32_t row = sheet.row_index;
        if (sheet.row_mode == ParticleSheetRowMode::Random) row = static_cast<std::uint32_t>(random01(p.seed, channel::kSheetRow) * static_cast<float>(ty));
        frame += static_cast<float>(std::min(row, ty - 1) * tx);
    }
    return frame;
}

ParticleLook look(const Modules& m, const ParticleState& state, const Particle& p, const scene::Mat4& to_world, float sscale) noexcept {
    ParticleLook out;
    const float t = lifetime_t(p);
    const std::uint32_t s = p.seed;
    out.position = to_world.transform_point(p.position);
    const schema::Vec3 velocity = p.velocity + p.animated_velocity;
    out.velocity = transform_vector(to_world, velocity);
    const bool by_speed = Modules::on(m.size_speed) || Modules::on(m.color_speed) || (Modules::on(m.sheet) && m.sheet->time_mode == ParticleSheetTimeMode::Speed);
    const float speed = by_speed ? length(velocity) : 0.0f;
    schema::Vec3 size = p.size_axes * (p.size * sscale);
    if (Modules::on(m.size)) {
        const ParticleSizeOverLifetime& z = *m.size;
        size = z.separate_axes ? mul(size, vec3_curve(z.x, z.y, z.z, t, s, channel::kSizeLife)) : size * evaluate_drawn(z.x, t, s, channel::kSizeLife);
    }
    if (Modules::on(m.size_speed)) {
        const ParticleSizeBySpeed& z = *m.size_speed;
        const float st = speed_t(z.range, speed);
        size = z.separate_axes ? mul(size, vec3_curve(z.x, z.y, z.z, st, s, channel::kSizeSpeed)) : size * evaluate(z.x, st, random01(s, channel::kSizeSpeed));
    }
    if (Modules::on(m.noise) && (m.noise->size_amount.mode != ParticleCurveMode::Constant || m.noise->size_amount.constant != 0)) {
        const float n = noise3(p.position.x * m.noise->frequency, p.position.y * m.noise->frequency, p.position.z * m.noise->frequency, state.seed ^ 0x5u);
        size = size * std::max(0.0f, 1.0f + n * evaluate(m.noise->size_amount, t, 0.5f));
    }
    out.size = size;
    out.rotation = p.rotation;
    schema::Color c = p.color;
    if (Modules::on(m.color)) c = mul(c, evaluate_drawn(m.color->color, t, s, channel::kColorLife));
    if (Modules::on(m.color_speed)) c = mul(c, evaluate_drawn(m.color_speed->color, speed_t(m.color_speed->range, speed), s, channel::kColorSpeed));
    out.color = c;
    if (Modules::on(m.sheet)) {
        out.frame = sheet_frame(*m.sheet, p, speed);
        out.flip_u = random01(s, channel::kFlipU) < m.sheet->flip_u;
        out.flip_v = random01(s, channel::kFlipV) < m.sheet->flip_v;
    }
    if (m.renderer != nullptr) {
        if (m.renderer->flip.x > 0 && random01(s, channel::kRendererFlipX) < m.renderer->flip.x) out.flip_u = !out.flip_u;
        if (m.renderer->flip.y > 0 && random01(s, channel::kRendererFlipY) < m.renderer->flip.y) out.flip_v = !out.flip_v;
    }
    return out;
}

void update_trails(const Modules& m, const ParticleState& state, const ParticleData& data, ParticleTrailData& trails, std::uint32_t max_points) {
    if (!Modules::on(m.trails) || m.main == nullptr) { trails.points.clear(); return; }
    const ParticleTrails& tr = *m.trails;
    if (tr.mode == ParticleTrailMode::Ribbon) { trails.points.clear(); return; }  // ribbons connect the particles themselves
    const std::uint32_t cap = std::clamp(std::min(tr.max_points, max_points), 2u, 1024u);
    const double now = state.elapsed;
    const float orphan_life = evaluate(tr.lifetime, 1, 0.5f);  // seconds the points of a dead particle stay
    schema::Buffer<TrailPoint, 2> next;
    next.reserve(trails.points.size() + data.particles.size());
    std::size_t j = 0;
    const auto& pts = trails.points;
    // particles and points are both in id order: one merge walk
    for (const Particle& p : data.particles) {
        while (j < pts.size() && pts[j].particle < p.id) {
            if (!tr.die_with_particles) {
                // a dead particle's points fade with the age of the newest of them
                const TrailPoint& q = pts[j];
                if (now - q.time < static_cast<double>(orphan_life)) next.push_back(q);
            }
            ++j;
        }
        const bool has = random01(p.seed, channel::kTrail) < tr.ratio;
        const std::size_t first = next.size();
        float life = evaluate(tr.lifetime, lifetime_t(p), random01(p.seed, channel::kTrailLife)) * p.lifetime;
        if (tr.size_affects_lifetime) life *= p.size;
        while (j < pts.size() && pts[j].particle == p.id) {
            if (has && now - pts[j].time <= static_cast<double>(life)) next.push_back(pts[j]);
            ++j;
        }
        if (!has) continue;
        const bool far = next.size() == first || length(next.back().position - p.position) >= tr.min_vertex_distance;
        if (far) next.push_back(TrailPoint{p.position, now, p.id, p.size, p.color});
        const std::size_t count = next.size() - first;
        if (count > cap) next.erase(next.begin() + static_cast<std::ptrdiff_t>(first), next.begin() + static_cast<std::ptrdiff_t>(first + count - cap));
    }
    while (j < pts.size()) {
        if (!tr.die_with_particles && now - pts[j].time < static_cast<double>(orphan_life)) next.push_back(pts[j]);
        ++j;
    }
    trails.points = std::move(next);
}

void update_trail_renderer(TrailRenderer& trail, const schema::Vec3& position, float dt) {
    trail.clock += static_cast<double>(dt);
    auto& pts = trail.points;
    std::size_t keep = 0;
    while (keep < pts.size() && trail.clock - pts[keep].time > static_cast<double>(trail.time)) ++keep;
    if (keep > 0) pts.erase(pts.begin(), pts.begin() + static_cast<std::ptrdiff_t>(keep));
    if (!trail.emitting) return;
    // the last point is the head at the entity; a point is laid where it moved the minimum distance from the last laid one
    if (pts.empty()) { pts.push_back(TrailPoint{position, trail.clock, 0, 1, {1, 1, 1, 1}}); pts.push_back(pts.back()); return; }
    TrailPoint& head = pts.back();
    head.position = position;
    head.time = trail.clock;
    if (pts.size() < 2 || length(pts[pts.size() - 2].position - position) >= trail.min_vertex_distance) pts.push_back(pts.back());
}

bool particle_bounds(const Modules& m, const ParticleState& state, const ParticleData& data, const scene::Mat4& to_world, float sscale, schema::Vec3& lo, schema::Vec3& hi) noexcept {
    if (data.particles.empty()) return false;
    lo = {1e30f, 1e30f, 1e30f};
    hi = {-1e30f, -1e30f, -1e30f};
    float big = 0;
    for (const Particle& p : data.particles) {
        const schema::Vec3 w = to_world.transform_point(p.position);
        lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
        hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
        big = std::max({big, std::fabs(p.size * p.size_axes.x), std::fabs(p.size * p.size_axes.y), std::fabs(p.size * p.size_axes.z)});
    }
    float grow = 1;
    if (Modules::on(m.size)) grow = std::max({curve_max(m.size->x), m.size->separate_axes ? curve_max(m.size->y) : 0.0f, m.size->separate_axes ? curve_max(m.size->z) : 0.0f});
    if (Modules::on(m.size_speed)) grow *= std::max(1.0f, curve_max(m.size_speed->x));
    float r = big * sscale * grow;
    if (m.renderer != nullptr && m.renderer->render_mode == ParticleRenderMode::Stretch) r *= std::max(1.0f, m.renderer->length_scale) + 1;
    (void)state;
    lo = lo - schema::Vec3{r, r, r};
    hi = hi + schema::Vec3{r, r, r};
    return true;
}

void procedural_bounds(const Modules& m, const Frame& f, schema::Vec3& lo, schema::Vec3& hi) noexcept {
    const schema::Vec3 at{f.emitter.m[12], f.emitter.m[13], f.emitter.m[14]};
    float reach = 1;
    if (m.main != nullptr) {
        const float life = curve_max(m.main->start_lifetime), speed = curve_max(m.main->start_speed), g = curve_max(m.main->gravity_modifier) * length(f.gravity);
        reach = speed * life + 0.5f * g * life * life + curve_max(m.main->start_size) * size_scale(*m.main, f);
        if (Modules::on(m.velocity)) reach += life * std::max({curve_max(m.velocity->x), curve_max(m.velocity->y), curve_max(m.velocity->z)}) * 1.7320508f;
        if (Modules::on(m.force)) reach += 0.5f * life * life * std::max({curve_max(m.force->x), curve_max(m.force->y), curve_max(m.force->z)}) * 1.7320508f;
        if (Modules::on(m.noise)) reach += life * curve_max(m.noise->strength) * 1.7320508f;
    }
    if (Modules::on(m.shape)) {
        const schema::Vec3 sc = scale_of(f.emitter);
        reach += (m.shape->radius + m.shape->length + length(m.shape->scale) + length(m.shape->position)) * std::max({sc.x, sc.y, sc.z});
    }
    lo = at - schema::Vec3{reach, reach, reach};
    hi = at + schema::Vec3{reach, reach, reach};
}

}  // namespace jage::vfx
