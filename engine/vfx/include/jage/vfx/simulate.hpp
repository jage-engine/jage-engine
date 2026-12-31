#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/vfx/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The CPU particle simulation (manual chapter 31, "Simulation"): a pure function of components, state, frame and seed.
namespace jage::vfx {

// An emitter's module components; null where the entity has none.
struct Modules {
    const ParticleEmitter* main = nullptr;
    const ParticleShape* shape = nullptr;
    const ParticleVelocity* velocity = nullptr;
    const ParticleLimitVelocity* limit = nullptr;
    const ParticleInheritVelocity* inherit = nullptr;
    const ParticleForce* force = nullptr;
    const ParticleColorOverLifetime* color = nullptr;
    const ParticleColorBySpeed* color_speed = nullptr;
    const ParticleSizeOverLifetime* size = nullptr;
    const ParticleSizeBySpeed* size_speed = nullptr;
    const ParticleRotationOverLifetime* rotation = nullptr;
    const ParticleRotationBySpeed* rotation_speed = nullptr;
    const ParticleNoise* noise = nullptr;
    const ParticleCollision* collision = nullptr;
    const ParticleCollisionDecal* decals = nullptr;
    const ParticleSubEmitters* subs = nullptr;
    const ParticleTextureSheet* sheet = nullptr;
    const ParticleTrails* trails = nullptr;
    const ParticleRenderer* renderer = nullptr;
    const ParticleLod* lod = nullptr;
    [[nodiscard]] static Modules of(const ecs::World& w, ecs::Entity e) noexcept;
    template <typename M> [[nodiscard]] static bool on(const M* m) noexcept { return m != nullptr && m->enabled; }
};

struct CollisionPlane { schema::Vec3 point{}, normal{0, 1, 0}; };
// A mesh's vertices on the CPU for the Mesh shape and the VFX graph's mesh and point cache samplers, bound by asset id (manual 49, "Samplers").
struct ShapeMesh {
    std::vector<schema::Vec3> positions, normals;
    std::vector<std::uint32_t> indices;  // triangles; none for a point cache
    std::vector<float> area;             // running sum of the triangles' areas
    std::vector<schema::Color> colors;   // per vertex, linear; empty: white
    std::vector<schema::Vec2> uvs;       // per vertex; empty: 0
    std::vector<std::uint16_t> joints;   // a skin: four joints and weights a vertex and the inverse bind matrices in joint order
    std::vector<float> weights;
    std::vector<scene::Mat4> inverse_bind;
    std::vector<float> packed;           // the GPU form's sample set (pack_sample_set)
    std::uint64_t version = 0;           // a new binding of an id, or a new pose, is a new version
    std::uint64_t source = 0;            // a hash of what it was read from (bind_sample_asset), 0 for none
};
// Running areas, the packed set and a new version, then the mesh under its id. `sampled`: the VFX graph's (bind_sample_asset), which
// release_unused_sample_meshes lets go when no effect holds it; the Mesh shape's bindings stay.
void bind_shape_mesh(std::uint64_t id, ShapeMesh mesh, bool sampled = false);
[[nodiscard]] std::shared_ptr<const ShapeMesh> shape_mesh(std::uint64_t id) noexcept;
// A binding bound again unchanged: its life starts anew; `sampled` false makes it the Mesh shape's.
void renew_shape_mesh(std::uint64_t id, bool sampled) noexcept;
// Every update of the graph effects: a sampled binding no effect, pose or GPU update held at this sweep and the one before goes; how many.
std::size_t release_unused_sample_meshes();
[[nodiscard]] std::size_t sample_mesh_count() noexcept;  // sampled bindings now
// The running sum of a mesh's triangle areas (ShapeMesh::area).
void shape_mesh_areas(ShapeMesh& mesh);
// The GPU form's sample set of a mesh: a header row (vertices, triangles), three rows a vertex (position and u, normal and v, colour),
// a row a triangle (three indices, the running area), as vfx_graph_sample.slang reads it.
[[nodiscard]] std::vector<float> pack_sample_set(const ShapeMesh& mesh);
// A version no binding had: bind_shape_mesh's and each skinned pose's.
[[nodiscard]] std::uint64_t next_sample_version() noexcept;
// World collision on the CPU path: a sweep the game or a physics subsystem installs (System::set_world_collider).
class WorldCollider {
public:
    virtual ~WorldCollider() = default;
    // the first hit of a sphere of `radius` moving from `from` to `to` (world space)
    [[nodiscard]] virtual bool sweep(const schema::Vec3& from, const schema::Vec3& to, float radius, schema::Vec3& point, schema::Vec3& normal) const = 0;
};

// What one update hands an emitter.
struct Frame {
    scene::Mat4 emitter;                    // the emitter's world matrix now
    scene::Mat4 previous;                   // and at the last update (spawns in between are interpolated)
    scene::Mat4 custom;                     // Custom space: the custom_space entity's world matrix
    schema::Vec3 local_scale{1, 1, 1};      // the entity's own Transform scale (ScalingMode Local)
    float dt = 0;                           // seconds this update, time scale and simulation speed applied
    schema::Vec3 gravity{0, -9.81f, 0};
    std::span<const CollisionPlane> planes; // world
    const WorldCollider* world = nullptr;
    float rate_scale = 1;                   // LOD and budget share of the emission
    std::uint32_t budget = 0xFFFFFFFFu;     // particles this update may add
    bool self_emission = true;              // false for a sub-emitter: its parent emits it
};

struct ParticleEvent {
    ParticleSubEmitterType type = ParticleSubEmitterType::Death;
    schema::Vec3 position{}, velocity{};    // world
    schema::Color color{1, 1, 1, 1};
    float size = 1, lifetime = 1, rotation = 0;
    std::uint32_t id = 0;
    float dt = 0;                           // Birth: the step the particle lived (its sub-emitter's rate runs over it)
    // Collision: the surface's normal, the point on it, the particle's normalised age and speed at the hit
    schema::Vec3 normal{0, 1, 0}, surface{};
    float age = 0, speed = 0;
};

struct StepResult {
    std::uint32_t emitted = 0, died = 0, collided = 0;
    bool finished = false;
    std::uint32_t noise_points = 0, noise_scrolls = 0;
};

// One particle's values for drawing: what the over-lifetime and by-speed modules make of its start values.
struct ParticleLook {
    schema::Vec3 position{};  // world
    schema::Vec3 velocity{};  // world, base plus animated
    schema::Vec3 size{1, 1, 1};
    schema::Vec3 rotation{};
    schema::Color color{1, 1, 1, 1};
    float frame = 0;          // texture sheet frame, the fraction blends into the next
    bool flip_u = false, flip_v = false;
};

// The matrix from simulation space to world space, and the size scale the scaling mode gives.
[[nodiscard]] scene::Mat4 simulation_to_world(const ParticleEmitter& main, const Frame& f) noexcept;
[[nodiscard]] float size_scale(const ParticleEmitter& main, const Frame& f) noexcept;
// Starts a system: the clock from the start, a seed (the entity id and the play count with auto_random_seed), the start delay.
void play(const ParticleEmitter& main, ParticleState& state, std::uint64_t entity_id) noexcept;
// The clock and emission of one update: how many particles to add (rate, distance, bursts); moves the clock and the loops.
std::uint32_t advance(const Modules& m, ParticleState& state, const Frame& f);
// One update: the clock, the particles' modules and deaths, then emission; events for sub-emitters when `events` is set.
StepResult step(const Modules& m, ParticleState& state, ParticleData& data, const Frame& f, std::vector<ParticleEvent>* events);

// Emits particles now (Unity's Emit and the sub-emitters); unset values take the start values, `apply_shape` the shape.
struct EmitValues {
    bool has_position = false, has_velocity = false, has_size = false, has_lifetime = false, has_color = false, has_rotation = false;
    schema::Vec3 position{}, velocity{};    // simulation space
    float size = 1, lifetime = 1, rotation = 0;
    schema::Color color{1, 1, 1, 1};
    bool apply_shape = true;
    // a sub-emitter's inheritance: multiplies its start colour, size and lifetime, adds to its rotation
    schema::Color tint{1, 1, 1, 1};
    float size_scale = 1, lifetime_scale = 1, rotation_add = 0;
    float speed_scale = 1, shape_scale = 1;  // System::burst: multiply the start speed and the shape's point
    bool has_origin = false;  // the emission point in world space (sub-emitters: the parent particle)
    schema::Vec3 origin{};
};
std::uint32_t emit(const Modules& m, ParticleState& state, ParticleData& data, const Frame& f, std::uint32_t count, const EmitValues* values = nullptr);

[[nodiscard]] ParticleLook look(const Modules& m, const ParticleState& state, const Particle& p, const scene::Mat4& to_world, float size_scale) noexcept;
// The texture sheet frame of a particle (frame index plus blend fraction) and the total frames of a row or sheet
[[nodiscard]] float sheet_frame(const ParticleTextureSheet& sheet, const Particle& p, float speed) noexcept;

// Trails: lays and ages the points behind each particle (PerParticle) in simulation space; Ribbon mode reads the particles.
void update_trails(const Modules& m, const ParticleState& state, const ParticleData& data, ParticleTrailData& trails, std::uint32_t max_points);
// One step of a trail: a point where the entity moved past the minimum distance, points older than `time` dropped.
void update_trail_renderer(TrailRenderer& trail, const schema::Vec3& position, float dt);

// Bounds of the particles in world space, grown by their largest size; false when there are none.
[[nodiscard]] bool particle_bounds(const Modules& m, const ParticleState& state, const ParticleData& data, const scene::Mat4& to_world, float size_scale, schema::Vec3& lo, schema::Vec3& hi) noexcept;
// Conservative bounds of what an emitter can reach (the GPU path, which keeps no particles on the CPU).
void procedural_bounds(const Modules& m, const Frame& f, schema::Vec3& lo, schema::Vec3& hi) noexcept;

}  // namespace jage::vfx

JAGE_FP_STRICT_END
