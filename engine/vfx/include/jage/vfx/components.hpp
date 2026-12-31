#pragma once
#include <cstdint>
#include <string_view>

#include "jage/renderer/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// VFX components (manual chapter 31): Unity's ParticleSystem modules on the emitter entity; angles in radians.
namespace jage::vfx {

using renderer::ColorKey;
using renderer::CurveKey;
using renderer::MaterialAssetTag;
using renderer::MeshAssetTag;
struct ParticleAssetTag { static constexpr std::string_view name = "particles"; };  // a vfx/<name>.particles.json asset
struct VfxGraphAssetTag { static constexpr std::string_view name = "vfxgraph"; };   // a vfx/<name>.vfxgraph.json effect (manual 49)

inline constexpr std::uint32_t kCurveKeys = 6;     // keys per curve; a converter thins longer ones
inline constexpr std::uint32_t kGradientKeys = 8;  // keys of each kind per gradient

// How a particle value is given.
enum class ParticleCurveMode : std::uint8_t { Constant = 0, Curve = 1, TwoCurves = 2, TwoConstants = 3 };
// A particle value: a constant, a curve over the normalised time, or a random pick between two of either.
struct ParticleCurve {
    ParticleCurveMode mode = ParticleCurveMode::Constant;
    std::uint8_t count = 0;      // keys of the curve
    std::uint8_t count_min = 0;  // keys of the lower curve (TwoCurves)
    float constant = 0;          // Constant; TwoConstants: the upper value
    float constant_min = 0;      // TwoConstants: the lower value
    float multiplier = 1;        // scales both curves
    CurveKey keys[kCurveKeys];
    CurveKey keys_min[kCurveKeys];
};

// a constant curve, and the straight line from 0 to 1 over the normalised time
[[nodiscard]] constexpr ParticleCurve flat(float v) noexcept { ParticleCurve c; c.constant = v; return c; }
[[nodiscard]] constexpr ParticleCurve ramp() noexcept {
    ParticleCurve c;
    c.mode = ParticleCurveMode::Curve;
    c.count = 2;
    c.keys[0] = CurveKey{0, 0, 1, 1};
    c.keys[1] = CurveKey{1, 1, 1, 1};
    return c;
}

// How a particle colour is given.
enum class ParticleGradientMode : std::uint8_t { Color = 0, Gradient = 1, TwoColors = 2, TwoGradients = 3, RandomColor = 4 };
struct ParticleAlphaKey { float time = 0, alpha = 1; };
struct ParticleGradientKeys {
    std::uint8_t color_count = 0, alpha_count = 0;
    bool stepped = false;  // steps instead of blends
    ColorKey colors[kGradientKeys];
    ParticleAlphaKey alphas[kGradientKeys];
};
// Particle colours and gradient keys use sRGB for RGB. Alpha is linear.
struct ParticleGradient {
    ParticleGradientMode mode = ParticleGradientMode::Color;
    schema::Color color{1, 1, 1, 1};      // Color; TwoColors: the upper colour
    schema::Color color_min{1, 1, 1, 1};  // TwoColors: the lower colour
    ParticleGradientKeys gradient;                // Gradient, RandomColor; TwoGradients: the upper
    ParticleGradientKeys gradient_min;            // TwoGradients: the lower
};

enum class ParticleSpace : std::uint8_t { Local = 0, World = 1, Custom = 2 };
enum class ParticleScaling : std::uint8_t { Hierarchy = 0, Local = 1, Shape = 2 };
enum class ParticleRenderMode : std::uint8_t { Billboard = 0, Stretch = 1, HorizontalBillboard = 2, VerticalBillboard = 3, Mesh = 4, None = 5 };
enum class ParticlePath : std::uint8_t { Auto = 0, Cpu = 1, Gpu = 2 };
enum class ParticleCulling : std::uint8_t { Automatic = 0, PauseAndCatchup = 1, Pause = 2, AlwaysSimulate = 3 };
enum class ParticleStopAction : std::uint8_t { None = 0, Disable = 1, Destroy = 2, Callback = 3 };

struct ParticleBurst {
    float time = 0;               // seconds into the system's duration
    std::uint32_t count_min = 30, count_max = 30;
    std::uint32_t cycles = 1;     // 0: every interval for as long as the system emits
    float interval = 0.01f;
    float probability = 1;
};

// The clock, the start values and the emission of a particle system.
struct ParticleEmitter {
    bool playing = false;
    bool play_on_awake = true;
    bool loop = true;
    bool prewarm = false;
    float duration = 5;
    float start_delay = 0, start_delay_max = 0;
    ParticleCurve start_lifetime = flat(5);
    ParticleCurve start_speed = flat(5);
    bool start_size_3d = false;
    ParticleCurve start_size = flat(1);
    ParticleCurve start_size_y = flat(1);
    ParticleCurve start_size_z = flat(1);
    bool start_rotation_3d = false;
    ParticleCurve start_rotation;    // z: the billboard roll
    ParticleCurve start_rotation_x;
    ParticleCurve start_rotation_y;
    float flip_rotation = 0;         // share of particles that turn the other way
    ParticleGradient start_color;
    ParticleCurve gravity_modifier;
    float simulation_speed = 1;
    ParticleSpace simulation_space = ParticleSpace::Local;
    schema::EntityRef custom_space{};
    ParticleScaling scaling_mode = ParticleScaling::Local;
    bool use_unscaled_time = false;
    std::uint32_t max_particles = 1000;
    std::uint32_t seed = 0;
    bool auto_random_seed = true;
    ParticleCulling culling = ParticleCulling::Automatic;
    ParticleStopAction stop_action = ParticleStopAction::None;
    ParticlePath path = ParticlePath::Auto;
    bool emission_enabled = true;
    ParticleCurve emission_rate = flat(10);
    ParticleCurve emission_rate_distance;
    schema::Buffer<ParticleBurst, 2> bursts;
};

// The shapes particles are emitted from.
enum class ParticleShapeKind : std::uint8_t { Sphere = 0, Hemisphere = 2, Cone = 4, Box = 5, Mesh = 6, ConeVolume = 8, Circle = 10, Edge = 12, BoxShell = 15, BoxEdge = 16, Donut = 17, Rectangle = 18 };
enum class ParticleArcMode : std::uint8_t { Random = 0, Loop = 1, PingPong = 2, BurstSpread = 3 };
enum class ParticleMeshPlacement : std::uint8_t { Vertex = 0, Edge = 1, Triangle = 2 };
struct ParticleShape {
    bool enabled = true;
    ParticleShapeKind kind = ParticleShapeKind::Cone;
    float radius = 1, radius_thickness = 1;
    float angle = 25;      // degrees
    float length = 5;
    float arc = 360;       // degrees
    ParticleArcMode arc_mode = ParticleArcMode::Random;
    float arc_spread = 0, arc_speed = 1;
    float donut_radius = 0.2f;
    schema::Vec3 box_thickness{};
    schema::Vec3 position{}, rotation{}, scale{1, 1, 1};  // rotation in degrees
    bool align_to_direction = false;
    float randomize_direction = 0, spherize_direction = 0, randomize_position = 0;
    schema::AssetRef<MeshAssetTag> mesh{};  // Mesh: the mesh particles start on
    ParticleMeshPlacement placement = ParticleMeshPlacement::Triangle;
    float normal_offset = 0;
    bool model_frame = false;  // the mesh is a model's (FBX, glTF) in its file's frame: its points turn half about y
};

struct ParticleVelocity {
    bool enabled = false;
    bool world_space = false;
    ParticleCurve x, y, z;
    ParticleCurve orbital_x, orbital_y, orbital_z;  // radians per second about the emitter
    schema::Vec3 orbital_offset{};
    ParticleCurve radial;
    ParticleCurve speed_modifier = flat(1);
};

struct ParticleLimitVelocity {
    bool enabled = false;
    bool separate_axes = false, world_space = false;
    ParticleCurve limit = flat(1), limit_y = flat(1), limit_z = flat(1);
    float dampen = 0;  // share d of the excess removed in a thirtieth of a second: (1 - d)^(30 t) of it is left after t seconds, at every frame rate
    ParticleCurve drag;
    bool multiply_drag_by_size = true, multiply_drag_by_velocity = true;
};

enum class ParticleInheritMode : std::uint8_t { Initial = 0, Current = 1 };
struct ParticleInheritVelocity {
    bool enabled = false;
    ParticleInheritMode mode = ParticleInheritMode::Initial;
    ParticleCurve multiplier;
};

struct ParticleForce {
    bool enabled = false;
    bool world_space = false;
    bool randomized = false;  // a new random force every frame instead of one per particle
    ParticleCurve x, y, z;
};

struct ParticleColorOverLifetime { bool enabled = false; ParticleGradient color; };
struct ParticleColorBySpeed { bool enabled = false; ParticleGradient color; schema::Vec2 range{0, 1}; };
struct ParticleSizeOverLifetime { bool enabled = false; bool separate_axes = false; ParticleCurve x = flat(1), y = flat(1), z = flat(1); };
struct ParticleSizeBySpeed { bool enabled = false; bool separate_axes = false; ParticleCurve x = flat(1), y = flat(1), z = flat(1); schema::Vec2 range{0, 1}; };
struct ParticleRotationOverLifetime { bool enabled = false; bool separate_axes = false; ParticleCurve x, y, z; };  // radians per second
struct ParticleRotationBySpeed { bool enabled = false; bool separate_axes = false; ParticleCurve x, y, z; schema::Vec2 range{0, 1}; };

struct ParticleNoise {
    bool enabled = false;
    bool separate_axes = false;
    ParticleCurve strength = flat(1), strength_y = flat(1), strength_z = flat(1);
    float frequency = 0.5f;
    ParticleCurve scroll_speed;
    bool damping = true;
    std::uint32_t octaves = 1;
    float octave_multiplier = 0.5f, octave_scale = 2;
    ParticleCurve position_amount = flat(1);
    ParticleCurve rotation_amount, size_amount;
};

enum class ParticleCollisionKind : std::uint8_t { Planes = 0, World = 1 };
struct ParticleCollision {
    bool enabled = false;
    ParticleCollisionKind kind = ParticleCollisionKind::Planes;
    schema::Buffer<schema::EntityRef, 4> planes;  // each plane is its entity's xz plane, normal +y
    ParticleCurve dampen, bounce = flat(1), lifetime_loss;
    float min_kill_speed = 0, max_kill_speed = 10000;
    float radius_scale = 1;
    float depth_thickness = 1;  // World on the GPU path: how thick a depth buffer surface is
    std::uint32_t collides_with = 0xFFFFFFFFu;
    bool send_collision_messages = false;
};

// JAGE's built-in decal looks: what a ParticleCollisionDecal without a material places (sprites.hpp).
enum class ParticleDecalLook : std::uint8_t { Scorch = 0, Wet = 1, Ripple = 2 };
// JAGE's: a decal where a particle of the CPU path hits a collision plane or the world collider (manual 31, "Collision decals").
struct ParticleCollisionDecal {
    bool enabled = false;
    schema::AssetRef<MaterialAssetTag> material{};  // a decal material (shader "Decal"); none or unbound: the built-in look
    ParticleDecalLook look = ParticleDecalLook::Scorch;
    ParticleCurve size = flat(0.25f);  // metres across, over the particle's normalised age at the hit
    float depth = 0.2f;                // metres the box reaches through the surface, half on each side
    float lifetime = 10;               // seconds a decal stays
    float fade = 2;                    // the last seconds over which it fades out
    float opacity = 1;
    float probability = 1;             // share of the hits that place one
    float min_speed = 0;               // m/s: a slower hit places none
    float draw_distance = 60;          // metres; the distance fade starts at 0.9 of it
};

enum class ParticleSubEmitterType : std::uint8_t { Birth = 0, Collision = 1, Death = 2, Trigger = 3, Manual = 4 };
namespace inherit { inline constexpr std::uint32_t kColor = 1, kSize = 2, kRotation = 4, kLifetime = 8, kDuration = 16; }
struct ParticleSubEmitter {
    schema::EntityRef emitter{};  // an entity with its own ParticleEmitter; its bursts (or one particle) fire per event
    ParticleSubEmitterType type = ParticleSubEmitterType::Birth;
    std::uint32_t inherit = 0;
    float probability = 1;
};
struct ParticleSubEmitters { schema::Buffer<ParticleSubEmitter, 2> emitters; };

enum class ParticleSheetAnimation : std::uint8_t { WholeSheet = 0, SingleRow = 1 };
enum class ParticleSheetRowMode : std::uint8_t { Custom = 0, Random = 1, MeshIndex = 2 };
enum class ParticleSheetTimeMode : std::uint8_t { Lifetime = 0, Speed = 1, Fps = 2 };
struct ParticleTextureSheet {
    bool enabled = false;
    std::uint32_t tiles_x = 1, tiles_y = 1;
    ParticleSheetAnimation animation = ParticleSheetAnimation::WholeSheet;
    ParticleSheetRowMode row_mode = ParticleSheetRowMode::Custom;
    std::uint32_t row_index = 0;
    ParticleCurve frame_over_time = ramp();
    ParticleCurve start_frame;
    float cycle_count = 1;
    ParticleSheetTimeMode time_mode = ParticleSheetTimeMode::Lifetime;
    float fps = 30;
    schema::Vec2 speed_range{0, 1};
    float flip_u = 0, flip_v = 0;  // share of particles mirrored
};

enum class ParticleTrailMode : std::uint8_t { PerParticle = 0, Ribbon = 1 };
enum class ParticleTrailTexture : std::uint8_t { Stretch = 0, Tile = 1, DistributePerSegment = 2, RepeatPerSegment = 3 };
struct ParticleTrails {
    bool enabled = false;
    ParticleTrailMode mode = ParticleTrailMode::PerParticle;
    float ratio = 1;  // share of particles with a trail
    ParticleCurve lifetime = flat(1);  // share of the particle's lifetime a point lives
    float min_vertex_distance = 0.2f;
    bool world_space = false;
    bool die_with_particles = true;
    ParticleTrailTexture texture_mode = ParticleTrailTexture::Stretch;
    bool size_affects_width = true, size_affects_lifetime = false, inherit_particle_color = true;
    ParticleGradient color_over_lifetime;
    ParticleCurve width_over_trail = flat(1);
    ParticleGradient color_over_trail;
    std::uint32_t ribbon_count = 1;
    std::uint32_t max_points = 32;  // points kept per trail (the profile's trail budget caps it)
};

enum class ParticleSort : std::uint8_t { None = 0, ByDistance = 1, OldestInFront = 2, YoungestInFront = 3, ByDepth = 4 };
enum class ParticleAlignment : std::uint8_t { View = 0, World = 1, Local = 2, Facing = 3, Velocity = 4 };
// JAGE's built-in sprites and their blends: what a renderer without a material draws with (sprites.hpp).
enum class ParticleSprite : std::uint8_t { Disc = 0, Streak = 1, Puff = 2, Droplet = 3, Ring = 4 };
enum class ParticleBlend : std::uint8_t { Alpha = 0, Additive = 1 };
// How a system's particles are drawn.
struct ParticleRenderer {
    schema::AssetRef<MaterialAssetTag> material{};
    schema::AssetRef<MaterialAssetTag> trail_material{};
    ParticleRenderMode render_mode = ParticleRenderMode::Billboard;
    schema::AssetRef<MeshAssetTag> mesh{};
    ParticleSort sort_mode = ParticleSort::None;
    float sorting_fudge = 0;
    float min_particle_size = 0, max_particle_size = 0.5f;  // shares of the view height
    float camera_velocity_scale = 0, velocity_scale = 0, length_scale = 2;
    ParticleAlignment alignment = ParticleAlignment::View;
    schema::Vec3 pivot{};
    schema::Vec3 flip{};  // share of particles mirrored per axis
    bool allow_roll = true;
    std::uint32_t layers = 1;
    std::uint32_t sorting_layer = 0;  // transparent materials: the sorting layer's id (manual 46, "The transparent order")
    std::int16_t order_in_layer = 0;  // transparent materials: the order within the layer
    // without a material: the built-in sprite, its blend, the fade into the scene behind and the scale of the colour
    ParticleSprite sprite = ParticleSprite::Disc;
    ParticleBlend blend = ParticleBlend::Alpha;
    float soft_distance = 0.4f;  // metres; 0: no fade
    float brightness = 1;        // above 1: a glow the bloom picks up
};

// JAGE's level of detail per emitter: past each distance the emission scales down; past cull_distance nothing simulates or draws.
struct ParticleLod {
    float distance_1 = 40, distance_2 = 120;
    float rate_1 = 0.5f, rate_2 = 0.2f;
    float cull_distance = 0;  // 0: none
};

// One particle; positions and velocities in world space or the emitter's, by the simulation space.
struct Particle {
    schema::Vec3 position{}, velocity{};
    schema::Vec3 animated_velocity{};    // the velocity modules' share of the last step (stretched particles use the sum)
    schema::Vec3 rotation{}, angular_velocity{};
    schema::Vec3 size_axes{1, 1, 1};     // start size per axis relative to size
    float size = 1;                      // start size
    float lifetime = 1, remaining = 1;
    schema::Color color{1, 1, 1, 1};     // sRGB start colour, linear alpha
    std::uint32_t seed = 0;              // the particle's random stream
    std::uint32_t id = 0;                // emission serial: trails and sub-emitters follow it
};
struct ParticleData {
    schema::Buffer<Particle, 2> particles;  // the particles alive, oldest first
};

// The system's clock, emission state and the frame's bounds (written by the simulation, read by tools and replays).
struct ParticleState {
    float time = 0;                 // seconds into the current loop of the duration
    double elapsed = 0;             // seconds since play
    float delay = -1;               // start delay left; -1 before the first play
    float emit_carry = 0, distance_carry = 0;
    schema::Vec3 last_position{};
    std::uint32_t serial = 0;       // particles emitted so far
    std::uint32_t loops = 0;
    std::uint32_t seed = 0;         // the seed in use
    bool emitting = false;
    bool playing = false;           // the system runs (Play, play on awake, a sub-emitter); ParticleEmitter.playing is the request
    bool finished = false;          // a non-looping system ran out: it starts again on the next Play
    bool paused = false;            // the clock and the particles stand
    bool on_gpu = false;            // simulated on the GPU path
    std::uint32_t gpu_issued = 0, gpu_consumed = 0;  // the last GPU update the system issued and the renderer simulated
    bool visible = true;            // inside a camera's view in the last frame
    float lod_rate = 1;             // the emission scale of the LOD this frame
    schema::Vec3 bounds_min{}, bounds_max{};
    schema::Buffer<std::uint32_t, 4> burst_cycles;  // cycles fired per burst in this loop
};

struct TrailPoint {
    schema::Vec3 position{};
    double time = 0;                // when the point was laid
    std::uint32_t particle = 0;     // the particle's id (0 for a TrailRenderer)
    float width = 1;
    schema::Color color{1, 1, 1, 1};
};
struct ParticleTrailData { schema::Buffer<TrailPoint, 2> points; };  // by particle id, oldest point first

// A ribbon behind the entity.
struct TrailRenderer {
    bool emitting = true;
    float time = 5;
    float min_vertex_distance = 0.1f;
    ParticleCurve width = flat(1);
    float width_multiplier = 1;
    ParticleGradient color;
    schema::AssetRef<MaterialAssetTag> material{};
    ParticleTrailTexture texture_mode = ParticleTrailTexture::Stretch;
    bool autodestruct = false;
    std::uint32_t layers = 1;
    double clock = 0;  // the trail's own time
    schema::Buffer<TrailPoint, 2> points;
};

// The strict stop count of a particle system (manual 31, "Stop actions"): game steps in 1/65536, hashed.
enum class ParticleStopState : std::uint8_t { None = 0, Running = 1, Paused = 2, Fired = 3 };
struct ParticleStop {
    std::int64_t ticks = 0;  // counted since the start
    std::int64_t end = 0;    // the count at which the stop action fires
    ParticleStopState state = ParticleStopState::None;
    bool stopped = false;    // Stop since the start
    bool awake = false;      // its first enabled step ran: play on awake had its turn
    bool counted = false;    // non-looping, no sub-emitter, Disable or Destroy: the count fires
};

// The strict autodestruct of a TrailRenderer: steps without a move or emission, and the trail's settings copied each step.
struct TrailStop {
    std::int64_t idle = 0;  // 1/65536 steps since the last move while emitting
    schema::Vec3 last{};    // the translation of the last step
    float time = 0;
    bool emitting = false;
    bool autodestruct = false;
};

// A particle asset placed in a scene: its emitters are made as children in the first step it is enabled.
struct ParticleEffect {
    schema::AssetRef<ParticleAssetTag> asset{};
    bool spawned = false;
};

struct TextureAssetTag { static constexpr std::string_view name = "texture"; };         // a 2D, 3D or cube texture asset
struct PointCacheAssetTag { static constexpr std::string_view name = "point_cache"; };  // a point cache asset

// An exposed property this entity changes: numbers in `value`, or the asset of a texture, mesh or point cache property; the property's
// type is the graph's. Curves and gradients live in the optional component ParticleGraphCurves.
struct ParticleGraphOverride {
    schema::StringId property{};  // the property's id in the graph
    schema::Vec4 value{};         // the numbers, x first; int, uint and bool as their values
    schema::AssetRef<TextureAssetTag> texture{};
    schema::AssetRef<MeshAssetTag> mesh{};
    schema::AssetRef<PointCacheAssetTag> point_cache{};
};
struct ParticleGraphCurveOverride {
    schema::StringId property{};
    ParticleCurve curve;  // its keys and multiplier
};
struct ParticleGraphGradientOverride {
    schema::StringId property{};
    ParticleGradientKeys gradient;  // linear graph keys, shown in sRGB
};
// The curve and gradient overrides of a ParticleGraph entity, added with the first one.
struct ParticleGraphCurves {
    schema::Buffer<ParticleGraphCurveOverride, 1> curves;
    schema::Buffer<ParticleGraphGradientOverride, 1> gradients;
};
// A VFX graph effect on an entity (manual 49, "The runtime"): one component plays every system of the asset.
struct ParticleGraph {
    schema::AssetRef<VfxGraphAssetTag> asset{};
    bool playing = false;         // the request: Play sets it, Stop clears it
    bool play_on_awake = true;
    std::uint32_t seed = 0;
    bool auto_random_seed = true;
    float simulation_speed = 1;
    bool use_unscaled_time = false;
    ParticleStopAction stop_action = ParticleStopAction::None;
    ParticleCulling culling = ParticleCulling::Automatic;
    schema::Buffer<ParticleGraphOverride, 2> overrides;
};
// One system of a playing graph effect, as the last frame left it.
struct ParticleGraphSystem {
    std::uint32_t alive = 0, capacity = 0, spawned = 0, dropped = 0;
    bool on_gpu = false;   // simulated by the GPU form this frame
    bool enabled = true;   // the budget row keeps it
};
// The drawing's clock and readouts of a graph effect (presentation state; the rings and arrays live in the world's vfx System).
struct ParticleGraphState {
    double elapsed = 0;     // seconds since play
    std::uint32_t seed = 0;
    std::uint32_t plays = 0;
    bool playing = false, paused = false, finished = false;
    bool visible = true;    // inside a camera's view in the last frame
    bool culled = false;    // the LOD's cull distance or the emitter cut this frame
    float lod_rate = 1;
    schema::Vec3 bounds_min{}, bounds_max{};
    schema::Buffer<ParticleGraphSystem, 4> systems;
};

void link_vfx_components() noexcept;

}  // namespace jage::vfx

JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleCurve, "ParticleCurve");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleAlphaKey, "ParticleAlphaKey");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGradientKeys, "ParticleGradientKeys");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGradient, "ParticleGradient");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleBurst, "ParticleBurst");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleEmitter, "ParticleEmitter");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleShape, "ParticleShape");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleVelocity, "ParticleVelocity");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleLimitVelocity, "ParticleLimitVelocity");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleInheritVelocity, "ParticleInheritVelocity");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleForce, "ParticleForce");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleColorOverLifetime, "ParticleColorOverLifetime");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleColorBySpeed, "ParticleColorBySpeed");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleSizeOverLifetime, "ParticleSizeOverLifetime");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleSizeBySpeed, "ParticleSizeBySpeed");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleRotationOverLifetime, "ParticleRotationOverLifetime");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleRotationBySpeed, "ParticleRotationBySpeed");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleNoise, "ParticleNoise");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleCollision, "ParticleCollision");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleCollisionDecal, "ParticleCollisionDecal");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleSubEmitter, "ParticleSubEmitter");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleSubEmitters, "ParticleSubEmitters");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleTextureSheet, "ParticleTextureSheet");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleTrails, "ParticleTrails");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleRenderer, "ParticleRenderer");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleLod, "ParticleLod");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::Particle, "Particle");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleData, "ParticleData");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleState, "ParticleState");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::TrailPoint, "TrailPoint");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleTrailData, "ParticleTrailData");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::TrailRenderer, "TrailRenderer");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleEffect, "ParticleEffect");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleStop, "ParticleStop");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::TrailStop, "TrailStop");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphOverride, "ParticleGraphOverride");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphCurveOverride, "ParticleGraphCurveOverride");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphGradientOverride, "ParticleGraphGradientOverride");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphCurves, "ParticleGraphCurves");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraph, "ParticleGraph");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphSystem, "ParticleGraphSystem");
JAGE_SCHEMA_TRAITS_NAMED(jage::vfx::ParticleGraphState, "ParticleGraphState");

JAGE_FP_STRICT_END
