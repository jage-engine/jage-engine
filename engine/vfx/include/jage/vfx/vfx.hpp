#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/origin.hpp"
#include "jage/vfx/components.hpp"
#include "jage/vfx/graph_ops.hpp"
#include "jage/vfx/simulate.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::sim { class Simulation; }
namespace jage::renderer { class Renderer; struct DocumentAsker; struct SinkDocument; }
namespace jage::rhi { class Device; }
namespace jage::assets { class Database; }
namespace jage::scene { class Document; }
namespace jage::vfx::graph { struct GpuProgram; }
namespace jage::vfx { struct GraphRuntime; }

// The VFX subsystem (manual chapter 31): the per-world system and the renderer's particle source.
namespace jage::vfx {

// What a platform profile allows (project.json "vfx", per profile under profiles.<name>.vfx).
struct Budget {
    std::uint32_t max_particles = 200000;      // CPU particles alive over every emitter
    std::uint32_t max_gpu_particles = 2000000; // GPU particles alive over every emitter
    std::uint32_t max_emitters = 4096;         // emitters simulated per frame, nearest first
    std::uint32_t max_trail_points = 32;       // points per trail
    bool gpu_path = true;                      // the profile has the GPU simulation
    std::uint32_t gpu_threshold = 4096;        // Auto takes the GPU path from this max_particles on
    float lod_bias = 1;                        // scales every ParticleLod distance
    float max_step = 0.03f;                    // seconds: longer frames simulate in steps of it
    float cpu_ms = 2, gpu_ms = 2;              // the frame time VFX may take on the CPU and the GPU (the VFX test scene's budget)
    std::string row = "desktop";               // the budget row whose tier overrides a VFX graph takes (desktop, low, mobile, web, server)
    std::uint32_t max_decals = 512;            // collision decals alive per world; also the most placed in one frame
    bool decals = true;                        // the profile's switch of collision decals (vfx.decals)
    bool operator==(const Budget&) const = default;
};
[[nodiscard]] Budget budget_for(std::string_view profile);
// Mobile takes precedence over the low row shared by low and deck (manual 31, "Budgets").
[[nodiscard]] Budget budget_for_tier(std::string_view tier, std::string_view family);
[[nodiscard]] std::string_view budget_row(std::string_view tier, std::string_view family) noexcept;
// The profile's budget with a project's "vfx" object over it; unknown keys go to `issues`.
[[nodiscard]] Budget budget_from_json(const core::json::Value& vfx, Budget base, std::vector<std::string>& issues);
[[nodiscard]] core::json::Value budget_to_json(const Budget& b);

struct Stats {
    std::uint32_t emitters = 0, simulated = 0, paused = 0, culled = 0, gpu_emitters = 0;
    std::uint32_t particles = 0, gpu_particles = 0, emitted = 0, died = 0, collided = 0, trail_points = 0, trails = 0;
    std::uint32_t budget_limited = 0;  // emitters whose emission the particle budget cut this frame
    std::uint64_t noise_points = 0, noise_scrolls = 0;  // input points and scroll evaluations across the frame's CPU steps
    std::uint32_t graph_dispatches = 0;
    std::uint32_t graph_effects = 0, graph_systems = 0, graph_gpu_systems = 0, graph_particles = 0, graph_gpu_particles = 0, graph_spawned = 0, graph_events = 0, graph_events_dropped = 0;  // VFX graph effects (manual 49)
    std::int64_t simulate_ns = 0;      // wall time of the update
    std::int64_t simulate_cpu_ns = 0;  // CPU time of the update: the calling thread's outside the jobs plus every emitter step's, on whichever thread ran it
    std::uint32_t decals = 0;                  // collision decals alive after the update
    std::uint32_t decals_placed = 0, decals_recycled = 0, decals_expired = 0, decals_capped = 0;  // this update; capped: over the per-frame budget
    std::int64_t decal_cpu_ns = 0;             // CPU time of the decals' ageing and placement in this update
};

// A collision decal in the world's pool (manual 31, "Collision decals"): presentation, outside the world hash.
struct PooledDecal {
    schema::Vec3 position{};         // world: the point on the surface
    schema::Vec3 normal{0, 1, 0};
    schema::Vec3 tangent{1, 0, 0};   // the decal's x axis on the surface: the roll by its hash, turned at placement
    float size = 0.25f, depth = 0.2f;
    float grow = 0;                  // metres the size gains per second of age: a ring that spreads
    float age = 0, lifetime = 10, fade = 2, opacity = 1, draw_distance = 60;
    std::uint64_t material = 0;      // a decal material asset; 0 the built-in look
    ParticleDecalLook look = ParticleDecalLook::Scorch;
    std::uint32_t serial = 0;        // placements before it in this world
    // the opacity now: the module's, falling to 0 over the last `fade` seconds
    [[nodiscard]] float alpha() const noexcept { const float left = lifetime - age; return fade > 0 && left < fade ? opacity * (left > 0 ? left / fade : 0.0f) : opacity; }
};

// Explicit starts first, then the slots of this tick's automatic births.
struct GpuBirths {
    std::vector<std::uint32_t> slots;
    std::vector<Particle> particles;
    std::uint32_t integrate = 0;
};

struct GpuReadback {
    struct Entry { std::uint32_t slot, id; };
    bool issued = false, ready = false;
    ParticleData data;
    std::vector<Entry> order;
};

// One simulation tick inside a GPU update when several ticks run before the renderer consumes it.
struct GpuStep {
    std::uint32_t first_serial = 0, spawn = 0;
    float dt = 0, system_t = 0;
    double elapsed = 0;  // the emitter's seconds since play at this step
    double expire = 0;   // seconds at which every particle spawned in this step is dead for sure
    Frame frame;
    bool shifted = false;  // world-space particles of earlier steps move by `shift` first: a floating origin's move
    scene::Mat4 shift{};
    std::shared_ptr<GpuBirths> births;
    std::uint32_t capacity = 0;
};

// A GPU emitter's update: the particles to spawn this frame by serial, and the frame they spawn in.
struct GpuUpdate {
    ecs::Entity entity;
    std::uint32_t first_serial = 0, spawn = 0;
    std::uint32_t live_first = 0, live = 0;  // draw window in ring order, or the occupied range for individually placed particles
    float dt = 0, system_t = 0;
    double elapsed = 0;      // the emitter's seconds since play, split for the shader without a float of them
    double step_expire = 0;  // expiry of the first unconsumed tick when `steps` is still null
    std::uint32_t seed = 0;
    Frame frame;
    std::uint64_t update = 0;
    bool shifted = false;  // world-space particles of earlier updates move by `shift` first: a floating origin's move
    scene::Mat4 shift{};
    std::shared_ptr<std::vector<GpuStep>> steps;  // non-null only when multiple unconsumed ticks accumulated (capped at 64)
    std::shared_ptr<GpuBirths> births;
    std::shared_ptr<GpuReadback> readback;
    std::uint32_t capacity = 0;
    bool reset = false;
    [[nodiscard]] GpuStep first_step() const { return {first_serial, spawn, dt, system_t, elapsed, step_expire, frame, shifted, shift, births, capacity}; }
};

// How a VFX graph output draws (manual 49, "Outputs"): its settings with the budget row's overrides and this frame's port values.
// Both forms hand it to the renderer's one output path, which expands the records and shades them with it.
enum class GraphBlend : std::uint8_t { Alpha, Additive, Premultiplied, Opaque };
enum class GraphAlignment : std::uint8_t { CameraPlane = 0, CameraPosition = 3, Velocity = 4, Axes = 5, FixedAxis = 6 };  // ExpandParams' alignment
// A ShaderGraphProperty block's value this frame: the named material's shader graph property it sets (manual 49, "Shader graph outputs").
enum class GraphShaderType : std::uint8_t { Float, Vector2, Vector3, Vector4, Color, Texture2D };
struct GraphShaderValue {
    std::string reference;
    GraphShaderType type = GraphShaderType::Float;
    float value[4] = {0, 0, 0, 0};
    std::uint64_t texture = 0;  // Texture2D: the asset id, 0 for none
    bool operator==(const GraphShaderValue& o) const noexcept {
        return reference == o.reference && type == o.type && texture == o.texture && value[0] == o.value[0] && value[1] == o.value[1] && value[2] == o.value[2] && value[3] == o.value[3];
    }
};
struct GraphOutputDraw {
    bool enabled = true, lit = false, six_way = false, soft = false, flipbook_blend = false, motion_vectors = false;
    float motion_seconds = 0;
    std::uint64_t motion_update = 0;
    scene::Mat4 motion_previous{};
    bool local_motion = false;
    bool mesh_output = false;  // OutputMesh: each particle draws `mesh`
    GraphBlend blend = GraphBlend::Alpha;
    GraphAlignment alignment = GraphAlignment::CameraPlane;
    std::uint32_t flipbook_x = 1, flipbook_y = 1;
    float brightness = 1, smoothness = 0.5f, metallic = 0, absorption = 0, ambient = 1;
    float soft_distance = 0.5f, min_size = 0, max_size = 1;  // metres; shares of the view height, max_size within the row's cap
    std::uint64_t material = 0, texture = 0, normal_map = 0, positive_lightmap = 0, negative_lightmap = 0;  // asset ids, 0: none
    std::uint64_t mesh = 0;                                   // OutputMesh's mesh asset id, 0: none (the output draws nothing)
    std::vector<GraphShaderValue> shader_values;              // set on a copy of the named material per output
    std::string sorting_layer = "Default";
    std::int32_t sorting_order = 0;
    bool distance_sort = false, youngest_first = false;
};

// A VFX graph system's frame on the GPU form (manual 49, "The GPU form"): the runtime's spawn decision and the program's inputs.
// A mesh's or point cache's sample set for the GPU form (pack_sample_set); a skinned one's is the frame's pose of one entity.
struct GraphSampleSet {
    std::uint64_t key = 0, version = 0;  // the asset id, or the entity's skinned mesh; a new version is new data
    bool per_frame = false;              // a skinned pose: uploaded with the frame, never kept
    std::shared_ptr<const std::vector<float>> data;
};
// A word of the property block that holds a texture: the asset and the view its sampler reads it through (another kind reads 0).
enum class GraphTextureKind : std::uint8_t { Texture2D, Texture3D, Cube };
struct GraphTextureWord {
    std::uint32_t word = 0;
    std::uint64_t asset = 0;
    GraphTextureKind kind = GraphTextureKind::Texture2D;
};
struct GraphGpuUpdate {
    std::uint32_t event_level = 0;
    ecs::Entity entity;
    std::uint32_t system = 0;                           // the system's index in the program's effect
    std::shared_ptr<const graph::GpuProgram> program;   // generate_gpu's output for that system
    std::uint32_t first_serial = 0, spawn = 0;
    std::uint32_t live_first = 0, live = 0;  // the newest `live` serials from `live_first`: the only slots that may hold a live particle
    float dt = 0, total = 0;                 // seconds of the frame and since play
    std::uint32_t seed = 0;                  // the system seed
    scene::Mat4 local_to_world{};
    std::vector<float> props;    // the property block, program.property_slots float4 slots (the frame section's values)
    std::vector<float> tables;   // gTables, with overridden curves and gradients; empty: the program's own
    std::vector<float> sources;  // the frame's spawn events (graph::gpu_sources); empty: none
    std::uint64_t update = 0;    // changes once per System update: one simulation per update
    std::uint32_t generation = 0;  // the ring's: a new one starts the renderer's state anew
    bool shifted = false;        // world-space attributes of earlier updates move by `shift` first: a floating origin's move
    scene::Mat4 shift{};
    schema::Vec3 bounds_min{}, bounds_max{};  // world box of the system's particles: the views that do not see it draw nothing of it
    bool draw = true;
    bool consumed = false;  // the renderer simulated it (System::consume_graph_update)
    std::vector<GraphTextureWord> textures;  // words of `props` the renderer fills with a texture asset's bindless index
    std::vector<GraphOutputDraw> outputs;  // per output of the program
    std::vector<GraphSampleSet> sample_sets;                         // the meshes and point caches the program samples (gSamples)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> samples;    // words of `props` the renderer fills with a sample set's handle: word, set
};

class System {
public:
    explicit System(ecs::World& world);
    ~System();
    System(const System&) = delete;
    System& operator=(const System&) = delete;
    // One frame: `dt` real seconds and the world's time scale (unscaled_time systems take dt alone).
    void update(float dt, float time_scale = 1);
    void set_budget(const Budget& b);
    [[nodiscard]] const Budget& budget() const noexcept JAGE_LIFETIMEBOUND { return budget_; }
    void set_world_collider(std::shared_ptr<const WorldCollider> c) { collider_ = std::move(c); }
    void set_gpu(bool available) noexcept { gpu_available_ = available; }  // a renderer that runs the GPU path is attached
    // The camera of the last frame: LOD distances and the culling of emitters out of view use it.
    void set_view(const schema::Vec3& camera, bool valid) noexcept { camera_ = camera; has_camera_ = valid; }
    // The scene's wind of the last frame with its gust fronts, relative to the world's origin: what Scene Wind answers (manual 49).
    void set_wind(const weather::GustRows& rows, const renderer::FrameOverride::GustGround& ground) { wind_ = rows; wind_ground_ = ground; }
    [[nodiscard]] const Stats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    [[nodiscard]] const std::vector<GpuUpdate>& gpu_updates() const noexcept JAGE_LIFETIMEBOUND { return gpu_updates_; }
    // Code may emit between the presentation update and the view's collection.
    void flush_gpu_births(ecs::Entity e);
    // The graph systems on the GPU form this update: the runtime submits them, the renderer's source simulates and draws them. An update the
    // renderer has not simulated stays and merges into the next one of its entity and system: seconds and spawns add, shifts compose.
    [[nodiscard]] const std::vector<GraphGpuUpdate>& graph_updates() const noexcept JAGE_LIFETIMEBOUND { return graph_updates_; }
    void submit_graph_update(GraphGpuUpdate u);
    void report_graph_dispatches(std::uint32_t count) { stats_.graph_dispatches += count; }
    void report_graph_events(ecs::Entity e, std::uint32_t system, std::uint32_t live, std::uint32_t events, std::uint32_t dropped);
    void consume_graph_update(ecs::Entity e, std::uint32_t system, std::uint64_t update) noexcept;
    [[nodiscard]] std::uint64_t updates() const noexcept { return updates_; }
    // The floating origin's moves this system followed, and the last one (manual 31, "Floating origin").
    [[nodiscard]] std::uint64_t origin_moves() const noexcept { return origin_moves_; }
    [[nodiscard]] const scene::OriginWatch& origin() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] ecs::World& world() noexcept { return world_; }
    // Returns the number that fit this frame, including on the GPU path.
    std::uint32_t emit(ecs::Entity e, std::uint32_t count, const EmitValues* values = nullptr);
    // Fires the bursts of an emitter and of its child emitters now, scaled (the splash by impact speed and body size): `speed`
    // multiplies the start speed and the lifetime, `size` the shape and the particles. Returns the particles made.
    std::uint32_t burst(ecs::Entity e, float speed = 1, float size = 1, bool with_children = true);
    // burst at another place of the world: the effect as it stands in the scene, moved to `at` and tilted from the world's up onto
    // `normal`. One effect in the scene serves every hit; its entity stays where it is.
    std::uint32_t burst_at(ecs::Entity e, const schema::Vec3& at, const schema::Vec3& normal, float speed = 1, float size = 1);
    // Play, Stop, Pause and Simulate requests between steps apply at the start of the next step when attached.
    void play(ecs::Entity e, bool with_children = true);
    void stop(ecs::Entity e, bool with_children = true, bool clear = false);
    void clear(ecs::Entity e, bool with_children = true);
    void simulate(ecs::Entity e, float seconds, bool with_children = true, bool restart = true);
    void pause(ecs::Entity e, bool with_children = true);
    // The frame an emitter simulates in (its matrices, the gravity, the planes); used by emit and the tools.
    [[nodiscard]] Frame frame_of(ecs::Entity e, float dt);
    [[nodiscard]] bool gpu_path(ecs::Entity e) const;  // the emitter runs on the GPU this frame
    [[nodiscard]] ecs::Query& emitter_query() noexcept JAGE_LIFETIMEBOUND;  // every ParticleEmitter of the world (the renderer's source walks it)
    [[nodiscard]] ecs::Query& trail_query() noexcept JAGE_LIFETIMEBOUND;    // every TrailRenderer

    // The presentation halves of the requests; Unchanged is Play's rule from the drawing, IfIdle a child's start with its parent's.
    enum class Start : std::uint8_t { Unchanged, Restart, Resume, Keep, IfIdle };
    void present_play(ecs::Entity e, Start how);
    void present_stop(ecs::Entity e, bool clear);
    void present_pause(ecs::Entity e);
    void present_simulate(ecs::Entity e, float seconds, bool restart);
    // Attached: vfx-late runs the strict side in the LateSimulation group at `base_hz`; un-attached it runs around each update at 60.
    void set_deferred(bool deferred, std::uint32_t base_hz = 60) noexcept { deferred_ = deferred; base_hz_ = base_hz; }
    [[nodiscard]] bool deferred() const noexcept { return deferred_; }
    // For a view that plays an edited world's particles (manual 14, "View clock"): a stop's Destroy or Disable leaves its entity as it is,
    // and an automatic seed comes from the entity's StableId and its place below it, the same in every world made of one document.
    void set_edit_view(bool on) noexcept { edit_view_ = on; }
    [[nodiscard]] bool edit_view() const noexcept { return edit_view_; }
    [[nodiscard]] std::uint64_t seed_id(ecs::Entity e) const noexcept;  // what an automatic seed is made of: the entity's id, or its place
    [[nodiscard]] std::uint32_t base_hz() const noexcept { return base_hz_; }
    // Structural adds on emitters: inside a step, or any time un-attached.
    [[nodiscard]] bool may_add() const noexcept;
    [[nodiscard]] std::shared_ptr<void>& stop_side() noexcept JAGE_LIFETIMEBOUND { return stop_side_; }  // stop.cpp's state
    // The VFX graph effects of the world (manual 49, "The runtime"): instances, rings, the CPU form's arrays and draws.
    [[nodiscard]] GraphRuntime& graph_runtime() noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const GraphRuntime& graph_runtime() const noexcept JAGE_LIFETIMEBOUND;
    // Collision decals (manual 31): the run-time switch over the profile's; off empties the pool and places none.
    void set_decals(bool on) noexcept;
    [[nodiscard]] bool decals_enabled() const noexcept { return decals_on_ && budget_.decals && budget_.max_decals > 0; }
    [[nodiscard]] std::uint32_t decal_count() const noexcept { return decal_count_; }
    [[nodiscard]] std::uint32_t decal_capacity() const noexcept { return static_cast<std::uint32_t>(decals_.size()); }
    [[nodiscard]] const PooledDecal& decal(std::uint32_t i) const noexcept JAGE_LIFETIMEBOUND { return decals_[(decal_head_ + i) % decals_.size()]; }  // 0: the oldest
    // Places a decal now: false when off or past this frame's max_decals; a full pool recycles its oldest.
    bool place_decal(const PooledDecal& d);
    void clear_decals() noexcept { decal_head_ = decal_count_ = 0; }
    [[nodiscard]] std::uint64_t decals_placed() const noexcept { return decal_serial_; }  // every placement since the system began
private:
    std::uint32_t burst_moved(ecs::Entity e, float speed, float size, bool with_children, const scene::Mat4* move);
    void age_decals(float dt) noexcept;
    void place_hits(std::span<const ParticleEvent> events, const ParticleCollisionDecal& m, std::uint32_t seed);
    std::vector<PooledDecal> decals_;  // a ring of max_decals, made at the first placement
    std::uint32_t decal_head_ = 0, decal_count_ = 0, decals_this_frame_ = 0, decal_serial_ = 0;
    bool decals_on_ = true;
    [[nodiscard]] std::uint32_t room() const noexcept;  // CPU particles the budget still takes
    std::uint32_t emit_into(ecs::Entity e, Frame frame, std::uint32_t count, const EmitValues* values);
    void update_gpu(ecs::Entity e, const Modules& m, ParticleState& st, ParticleData& data, const Frame& frame, std::uint32_t want);
    void forget_gpu(ecs::Entity e);
    [[nodiscard]] bool has_presentation(ecs::Entity e) const noexcept;
    void follow_origin();
    void read_gravity();
    struct Impl;
    std::unique_ptr<Impl> impl_;
    ecs::World& world_;
    std::uint64_t world_id_;  // the registry's key: the destructor never reads the world
    Budget budget_;
    Stats stats_;
    std::shared_ptr<const WorldCollider> collider_;
    std::vector<GpuUpdate> gpu_updates_;
    std::vector<GraphGpuUpdate> graph_updates_;
    schema::Vec3 camera_{}, gravity_{};  // gravity_: what the world steps with (physics::gravity), read once an update
    weather::GustRows wind_ = graph::scene_wind_rows();
    renderer::FrameOverride::GustGround wind_ground_;
    bool has_camera_ = false, gpu_available_ = false, deferred_ = false, edit_view_ = false;
    std::uint64_t updates_ = 0, origin_moves_ = 0;
    std::uint32_t alive_ = 0;  // CPU particles after the last update and the emits since
    std::uint32_t base_hz_ = 60;
    std::shared_ptr<void> stop_side_;
};

// The system of a world (made with the world's Simulation, or by `system_for`), null when none.
[[nodiscard]] System* system_of(const ecs::World& world) noexcept;
// The world's system, made now when it has none (tools and tests without a Simulation); lives until release_system, the world's
// destruction, or the Simulation that attaches to the world and takes it over (then until that Simulation ends).
System& system_for(ecs::World& world);
void release_system(const ecs::World& world);  // the system_for system of the world; a Simulation's system is no business of it
// The same, and every component a play added to the world's emitters, trails and graphs goes: the world draws as before its first update.
void release_presentation(ecs::World& world);
// How many worlds have a system: the one `system_of` returns.
[[nodiscard]] std::size_t system_count() noexcept;
// Every Simulation gets the VFX system: a Presentation system after the game's, once per frame, and vfx-late (stop.hpp).
std::shared_ptr<void> attach(sim::Simulation& sim);
// Whether an emitter's enabled modules all run on the GPU path (the reason when not).
[[nodiscard]] bool gpu_supported(const Modules& m, std::string* reason = nullptr) noexcept;

// The renderer draws particle systems and trails of every world it renders (manual 31, "Drawing").
void attach_renderer(renderer::Renderer& renderer);
void detach_renderer(renderer::Renderer& renderer);
// Whether the renderer simulates GPU particles (manual 31, "Drawing"): false on a device that expands by vertex capture, where every
// emitter takes the CPU path, and when the renderer draws no particles (attach_renderer).
[[nodiscard]] bool gpu_simulates(const renderer::Renderer& renderer);
// GPU particles: whether the expansion counts, scans and draws only the live quads (manual 31, "Drawing"); Auto does on a hardware device only.
enum class GpuCompaction : std::uint8_t { Auto, On, Off };
// False when the renderer draws no particles (attach_renderer).
bool set_gpu_compaction(renderer::Renderer& renderer, GpuCompaction mode);
// Whether the renderer's GPU particles draw compacted: its mode on its device, never without the GPU simulation.
[[nodiscard]] bool gpu_compacts(const renderer::Renderer& renderer);
// The bytes of the renderer's particle buffers: the GPU records, and the vertices and mesh indices of every camera's arena or, where
// the expansion runs by vertex capture, of every emitter's own buffers (manual 31, "Drawing").
struct ParticleArenaBytes { std::uint64_t records = 0, vertices = 0, indices = 0, color_history = 0; };  // color_history: the VFX graph's scene colour copy
[[nodiscard]] ParticleArenaBytes particle_arena_bytes(const renderer::Renderer& renderer);
// A CPU particle's record colour (RGBA8, sRGB curve on rgb): public only so that vfx.curves checks it against the formula.
[[nodiscard]] std::uint32_t record_color(const schema::Color& c) noexcept;
// Nanoseconds the particle sources spent preparing draws on the CPU so far (records, sorting, trails), every renderer together.
[[nodiscard]] std::int64_t collect_ns() noexcept;
// The same work in CPU time of the thread that did it: what it costs, whatever else runs on the machine.
[[nodiscard]] std::int64_t collect_cpu_ns() noexcept;
// CPU time the particle sources spent queueing collision decals for the renderers so far (thread CPU time).
[[nodiscard]] std::int64_t decal_queue_cpu_ns() noexcept;

// The expansion's inputs as vfx_particles.slang reads them: its constants and one record a particle (manual 31, "Drawing").
struct ExpandParams {
    float right[4], up[4], forward[4], camera[4], local_rot[4], pivot_mode[4], stretch[4], sizes[4], sheet[4];
    std::uint32_t counts[4];
    float camera_velocity[4];
    float motion_delta[12]{};
    float origin[4];  // the render origin: the particles' world centres less it, then their corners, so a small quad keeps its shape far out
    std::uint32_t ring[4];  // quad i reads record slot (first + i) % slots: first, slots
};
static_assert(sizeof(ExpandParams) == 16 * 16, "ExpandParams matches vfx_particles.slang");
struct ExpandRecord { float a[4], b[4], c[4], d[4]; };  // position and roll, size and colour, velocity and frame, 3D rotation, flags and a graph's pivot

// The expansion of a VFX graph output's quads, one for both forms (manual 49, "Outputs"): `camera` is the view camera's world matrix relative
// to the render origin `origin`; a perspective camera's tangent of half its vertical field of view, an orthographic one's half height.
struct GraphExpandView {
    scene::Mat4 camera{};
    schema::Vec3 origin{}, camera_velocity{};
    float tan_half_fov = 0.57735027f, ortho_half = 5;
    bool orthographic = false;
};
[[nodiscard]] ExpandParams graph_expand_params(const GraphOutputDraw& look, const GraphExpandView& view, const scene::Mat4& local_to_world, std::uint32_t quads);
// An OutputMesh's limits per output and view: its particles times the mesh's vertices and times its indices (manual 49, "Limits").
inline constexpr std::uint64_t kGraphMeshVertexLimit = 1u << 22, kGraphMeshIndexLimit = 1u << 25;
// An OutputMesh's expansion: mesh particles of `vertices` and `indices` each, turned by the output's alignment as its quads would be.
void graph_mesh_params(ExpandParams& e, std::uint32_t vertices, std::uint32_t indices);

// One expansion through the device's form (csExpand and csExpandMesh, or their vs entries by vertex capture) read back for vfx.floor;
// a non-empty mesh expands mesh particles: counts.y its vertices, counts.w its indices.
struct ExpandProbe {
    ExpandParams params{};
    std::vector<ExpandRecord> records;
    std::vector<renderer::GpuVertex> mesh;
    std::vector<std::uint32_t> mesh_indices;
};
[[nodiscard]] bool run_expand_probe(rhi::Device& device, const ExpandProbe& probe, std::vector<renderer::GpuVertex>& vertices, std::vector<std::uint32_t>& indices, bool& captured, std::string& error);

// The GPU form's file: the generated text at <shader cache>/vfx/vg_<hash>.slang (content addressed), written when it differs.
[[nodiscard]] bool write_graph_program(const graph::GpuProgram& program, std::string& path, std::string& error);
// Compiles both entries of a generated program for a target name ("metal", "spirv", "hlsl", "dxil") and profile, as the census asks them;
// the report names each entry's bytes, bindings and non-uniform resource indices.
[[nodiscard]] bool check_graph_program(const graph::GpuProgram& program, std::string_view target, std::string_view profile, std::string& report, std::string& error);
// One frame of a graph system's GPU form on a device without a renderer (vfx.graph_gpu and the forms' comparison).
struct GraphProbeFrame {
    std::uint32_t first_serial = 0, spawn = 0, seed = 0;
    float dt = 0, total = 0;
    scene::Mat4 local_to_world{};
    std::vector<float> props, tables, sources;  // as GraphGpuUpdate's
    bool shifted = false;
    scene::Mat4 shift{};
    // a last frame's linear depth for collide with the depth buffer: rows of `depth_row` texels, its camera as the renderer's history
    std::vector<float> depth;
    std::uint32_t depth_width = 0, depth_height = 0, depth_row = 0;
    scene::Mat4 depth_view_projection{}, depth_view{};
    float depth_tan_half = 1, depth_aspect = 1, depth_ortho_half = 1, depth_far = 1000, depth_near = 0.1f;
    bool depth_orthographic = false;
    // the gSamples rows of the program's meshes and point caches (pack_sample_set back to back; a handle is a set's first row plus one)
    std::vector<float> samples;
    // a last frame's opaque colour: rows of `color_row` words, two a texel for RGBA16F (color_half) or one RGBA8 sRGB
    std::vector<std::uint32_t> color;
    std::uint32_t color_width = 0, color_height = 0, color_row = 0;
    bool color_half = true;
    float color_exposure = 1;  // the exposure on it; the records hold their colour in it
    std::uint32_t sampler = 0;  // the bindless sampler the texture samplers read with (GraphFrame.more.x)
};
// After the last frame: per slot the state rows then the alive words (GpuProgram::state_vectors), and the records with their live words.
struct GraphProbeResult {
    std::vector<float> state, records;
};
// Frames and results in instance order (one or two), then parent-first program order. Each instance has its own event range.
[[nodiscard]] bool run_graph_probes(rhi::Device& device, std::span<const graph::GpuProgram> programs, std::span<const std::vector<GraphProbeFrame>> frames,
                                    std::span<GraphProbeResult> results, std::string& error);
[[nodiscard]] bool run_graph_probe(rhi::Device& device, const graph::GpuProgram& program, const std::vector<GraphProbeFrame>& frames, GraphProbeResult& out, std::string& error);

// ---- particle assets: vfx/<name>.particles.json, a hierarchy of emitters whose components are schema JSON ----
struct ParticleAsset {
    std::string name;
    struct Node { std::string name; std::int32_t parent = -1; core::json::Value transform; core::json::Value components; };
    std::vector<Node> nodes;  // the first is the root
};
[[nodiscard]] core::json::Value asset_to_json(const ParticleAsset& a);
[[nodiscard]] bool asset_from_json(const core::json::Value& v, ParticleAsset& out, std::vector<std::string>& issues);
// The emitter subtree under `root` as an asset (the editor's save)
[[nodiscard]] ParticleAsset capture_asset(const ecs::World& world, ecs::Entity root, std::string_view name);
// Makes the asset's emitters as entities; `parent` the entity they hang under (null: a new root). Returns the root.
ecs::Entity instantiate_asset(ecs::World& world, const ParticleAsset& asset, ecs::Entity parent, std::vector<std::string>& issues, std::vector<ecs::Entity>* spawned_nodes = nullptr);
// Assets by id for ParticleEffect: bind_project_assets binds those a document names (manual 31).
// A binding with other content replaces the asset; a reader keeps the one it holds.
void bind_asset(std::uint64_t id, ParticleAsset asset);
[[nodiscard]] std::shared_ptr<const ParticleAsset> bound_asset(std::uint64_t id);
[[nodiscard]] std::uint64_t asset_bind_generation() noexcept;
// Binds a particle asset no renderer bound, for strict spawn (manual 31, "Particle assets"): the script services register one at
// static initialisation that reads their database under their lock; false with the reason.
using AssetResolver = bool (*)(std::uint64_t id, std::string& error);
void set_asset_resolver(AssetResolver resolver) noexcept;
[[nodiscard]] AssetResolver asset_resolver() noexcept;
// Reads one particle asset from a database and binds it under its id (asset_from_json over its text); false with the reason.
bool bind_database_asset(assets::Database& db, std::uint64_t id, std::string& error);
// The same from the asset's file, on any thread; `path` names it in the error.
bool bind_asset_file(std::uint64_t id, const std::string& file, std::string_view path, std::string& error);
// The particle assets a document names, read from the project and bound; `emitters` their nodes, one document each, for the renderer.
[[nodiscard]] bool bind_document_assets(assets::Database& db, const scene::Document& doc, std::vector<renderer::SinkDocument>& emitters, std::string& error);
// The word that these assets come with a document read beside the frame, while the token lives: an edited world's effect starts once
// nobody expects its asset any more, a playing one goes on as it was. The word of an `asker` at rest holds nothing back. Any thread.
[[nodiscard]] std::shared_ptr<const void> expect_assets(std::span<const std::uint64_t> ids, std::shared_ptr<const renderer::DocumentAsker> asker = {});
[[nodiscard]] bool asset_expected(std::uint64_t id) noexcept;
[[nodiscard]] bool effects_wait(ecs::World& world);  // an enabled effect or graph of the world has not started and names an expected asset

// The built-in test effects of the VFX test scene and the editor's new-effect menu (fire, smoke, sparks, ...).
[[nodiscard]] std::vector<std::string> builtin_effects();  // manual 31, "Built-in effects"
[[nodiscard]] bool builtin_effect(std::string_view name, ParticleAsset& out);

}  // namespace jage::vfx

JAGE_FP_STRICT_END
