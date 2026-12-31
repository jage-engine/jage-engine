#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene { struct Transform; }

// Physics (manual 35): rigid bodies, colliders, forces, contacts and queries on Jolt, which never shows in this interface.
namespace jage::physics {

using schema::Quat;
using schema::Quatd;
using schema::Vec3;
using schema::Vec3d;

struct PhysicsMeshTag { static constexpr std::string_view name = "mesh"; };  // the renderer's mesh asset tag
// A physics material document (*.physicsmaterial.json, manual 35 "Physics materials"): a surface name, friction and restitution.
struct PhysicsMaterialAssetTag { static constexpr std::string_view name = "physics_material"; };
struct MaterialValues { schema::StringId surface{}; float friction = 0.5f, restitution = 0; };

enum class MotionType : std::uint8_t { Static = 0, Kinematic = 1, Dynamic = 2 };
enum class ShapeKind : std::uint8_t { Box = 0, Sphere = 1, Capsule = 2, Cylinder = 3, Convex = 4, Mesh = 5, Heightfield = 6, Csg = 7 };
enum class ForceMode : std::uint8_t { Force = 0, Impulse = 1, Acceleration = 2, VelocityChange = 3 };
enum class MotionQuality : std::uint8_t { Discrete = 0, Continuous = 1 };

constexpr std::uint32_t kLayers = 16;
constexpr std::uint16_t kAllLayers = 0xFFFF;

// Put this on a body's root or on a CharacterMotor to use the XY plane.
struct Body2D {
    bool one_way = false;
    bool drop_through = false;
};

// A simulated body. Its entity's Transform is its pose; the Colliders on the entity and on its children without a RigidBody of
// their own are its shape. An entity with a Collider and no RigidBody on it or above it is a static body.
struct RigidBody {
    MotionType motion = MotionType::Dynamic;
    float mass = 0;                    // kg; 0: the colliders' density times their volume
    Vec3 center_of_mass{};             // moves the centre of mass from the shapes' own, in the body's space
    float linear_damping = 0.05f;      // per second
    float angular_damping = 0.05f;
    float gravity_scale = 1;
    MotionQuality quality = MotionQuality::Discrete;
    bool allow_sleep = true;
    Vec3 linear_velocity{};            // m/s in world space; physics writes it every step, a game's write applies before the next
    Vec3 angular_velocity{};           // rad/s in world space
    bool sleeping = false;             // written by physics
};

// One shape of a body. Sizes are full extents in the entity's space; the entity's scale scales the shape.
struct Collider {
    ShapeKind shape = ShapeKind::Box;
    Vec3 size{1, 1, 1};                // box: size; sphere: diameter in x; capsule and cylinder: diameter in x, height in y
    Vec3 center{};                     // offset in the entity's space
    Quat rotation{};
    schema::AssetRef<PhysicsMeshTag> mesh{};  // Convex and Mesh: a bound mesh asset (bind_mesh); without one, set_shape_data's
    float density = 1000;              // kg per cubic metre
    schema::AssetRef<PhysicsMaterialAssetTag> material{};  // its friction, restitution and surface; empty: the default material
    std::uint8_t layer = 0;            // 0 to 15; the colliders of one body share it (the body is what filters)
    std::uint16_t collides_with = kAllLayers;  // a pair collides when each one's mask holds the other's layer; shared by the body's colliders
    bool trigger = false;              // reports overlaps as trigger events and never pushes
};

// World settings: one entity of the world may carry them; without one the defaults apply, with the project's gravity.
struct PhysicsSettings {
    Vec3 gravity{0, -9.81f, 0};
    std::uint32_t collision_steps = 0;  // collision steps per simulation step; 0: one per 1/60 s of the step
    std::uint32_t history_steps = 0;    // steps of body poses kept for rewound queries; 0: one second at the base rate
    std::uint32_t parallel_bodies = 0;  // active bodies from which a step runs on the job system; 0: 512
};

// settings.physics.gravity of the project this process runs (scene::load_project sets it), the default's without one.
[[nodiscard]] Vec3 project_gravity();
void set_project_gravity(Vec3 gravity);
// The gravity a world steps with: its PhysicsSettings', else the project's at its first step, which its snapshots and forks keep.
[[nodiscard]] Vec3 gravity(const ecs::World& world);

// Events, raised after each step in a deterministic order (by kind, then the entity ids).
struct CollisionEnter { schema::EntityRef a{}, b{}; Vec3 point{}; Vec3 normal{}; float speed = 0; };  // normal from a to b; speed along it
struct CollisionExit { schema::EntityRef a{}, b{}; };
struct TriggerEnter { schema::EntityRef trigger{}, other{}; };
struct TriggerExit { schema::EntityRef trigger{}, other{}; };

void link_physics_components() noexcept;

// Shape data from code: a convex point set, a triangle mesh, or a heightfield of samples x samples heights (row-major, x then z,
// spacing apart, centred on the entity). It wins over the Collider's mesh asset; the shape rebuilds when the data changes.
struct ShapeData {
    std::vector<Vec3> points;
    std::vector<std::uint32_t> indices;
    std::vector<float> heights;
    std::uint32_t samples = 0;
    float spacing = 1;
};
void set_shape_data(ecs::World& world, ecs::Entity entity, ShapeData data);
void clear_shape_data(ecs::World& world, ecs::Entity entity);
// Who keeps a bound mesh (manual 35, "Releasing collider meshes"): the caller for good, or the scenes until none names it.
enum class MeshOwner : std::uint8_t { Caller, Scenes };
// A mesh asset for Convex and Mesh colliders (positions, triangles); the same geometry again keeps the colliders' shapes.
// A mesh bound once by its caller stays the caller's.
void bind_mesh(std::uint64_t asset_id, std::span<const Vec3> positions, std::span<const std::uint32_t> indices, MeshOwner owner = MeshOwner::Caller);
// The meshes the scenes bound: the candidates of a release.
[[nodiscard]] std::vector<std::uint64_t> scene_mesh_ids();
// Frees the scenes' meshes no user names, after counting every stepping world outside `counted`; the meshes freed.
std::size_t release_unused_meshes(scene::AssetUsers& users, std::span<ecs::World* const> counted = {});
// A world a bake fills on a job of its own, marked before its first sync: no release looks into it while the job does. With `quiet_csg` a Csg
// collider without a shape is left out without a word: the bake makes the same object once a reader, and the world it runs in says it.
void mark_bake_world(ecs::World& world, bool quiet_csg = false);
// Keeps the meshes of these ids bound while it lives, whoever bound them and whether a user is counted or not: a bake names them unseen.
class MeshHold {
public:
    explicit MeshHold(std::vector<std::uint64_t> ids);
    ~MeshHold();
    MeshHold(const MeshHold&) = delete;
    MeshHold& operator=(const MeshHold&) = delete;
private:
    std::vector<std::uint64_t> ids_;
};
// Called when a collider names an unbound mesh, outside every physics lock; true once it bound the mesh. One call per id.
void set_mesh_binder(std::function<bool(std::uint64_t asset_id)> binder);
[[nodiscard]] bool mesh_bound(std::uint64_t asset_id);
[[nodiscard]] std::size_t bound_mesh_count();  // every bound mesh, the callers' and the scenes'

// Physics materials (manual 35, "Physics materials"): bound by id like meshes; id 0 is the default (friction 0.5, restitution 0,
// no surface). A re-bind with other values changes every collider naming it at the next sync.
void bind_material(std::uint64_t asset_id, const MaterialValues& values);
void unbind_material(std::uint64_t asset_id);  // its document is gone: a collider naming it takes the default at the next sync and says so
// Called when a collider or terrain layer names an unbound material, outside every physics lock; true once it bound it.
void set_material_binder(std::function<bool(std::uint64_t asset_id)> binder);
[[nodiscard]] bool material_bound(std::uint64_t asset_id);
[[nodiscard]] MaterialValues material_values(std::uint64_t asset_id);   // the default's for 0 and for an unbound id
// The document {"format": "jage-physics-material", "version": 1, "surface", "friction" 0 to 10, "restitution" 0 to 1}, refused whole otherwise.
inline constexpr const char* kPhysicsMaterialFormat = "jage-physics-material";
inline constexpr std::uint32_t kPhysicsMaterialVersion = 1;
[[nodiscard]] bool check_material_values(float friction, float restitution, std::string& error);
[[nodiscard]] bool parse_physics_material(std::string_view text, MaterialValues& out, std::string& surface, std::string& error);
[[nodiscard]] std::string physics_material_json(const MaterialValues& values, std::string_view surface);
// The load ladder's material for a friction and restitution pair (manual 35, "Collider migration"): AssetId::sub of
// kDerivedMaterialParent and the two values' bits, bound in memory until a document of the same id binds it.
inline constexpr std::uint64_t kDerivedMaterialParent = 0x6a6167652d706d31ull;
[[nodiscard]] std::uint64_t derived_material_id(float friction, float restitution);
[[nodiscard]] std::string derived_material_path(float friction, float restitution);  // under assets/
void bind_migrated_material(std::uint64_t asset_id, const MaterialValues& values);
[[nodiscard]] std::vector<std::uint64_t> migrated_materials();  // bound by the ladder and by no document since
// bind_document_meshes (document_meshes.hpp) binds the mesh assets a scene document's colliders name.

// Brings the bodies up to the components (created, changed, removed) without stepping: queries see a new collider at once.
void sync(ecs::World& world);
// Moves the existing bodies of these entities (or of the body each belongs to) to their Transforms at once, without a sync's walk
// over every collider: a rewind's or a carrier's pose for the queries that follow. Shapes and new colliders wait for the next sync.
void pose_bodies(ecs::World& world, std::span<const ecs::Entity> entities);
// One step of `dt` seconds: sync, the queued forces, the simulation, transforms, velocities and events written back.
void step(ecs::World& world, float dt);
// Drops the world's bodies, events and history. A Simulation does it with its world and a destroyed world's are gone with it;
// a world that is stepped by hand and lives on calls it when its physics is done.
void release(ecs::World& world);

// Forces at the body's centre of mass, at a world point, and torques. Queued, applied in the next step in a fixed order, so jobs may
// call them in parallel. Force: N over the step; Impulse: N s now; Acceleration: m/s2 whatever the mass; VelocityChange: m/s now.
void add_force(ecs::World& world, ecs::Entity body, Vec3 force, ForceMode mode = ForceMode::Force);
void add_force_at(ecs::World& world, ecs::Entity body, Vec3 force, Vec3 point, ForceMode mode = ForceMode::Force);
void add_force_at_world(ecs::World& world, ecs::Entity body, Vec3 force, Vec3d point, ForceMode mode = ForceMode::Force);
void add_torque(ecs::World& world, ecs::Entity body, Vec3 torque, ForceMode mode = ForceMode::Force);

struct BodyState {
    bool exists = false;
    MotionType motion = MotionType::Static;
    float mass = 0;                // kg, 0 for static and kinematic bodies
    Vec3 center_of_mass{};         // world space
    Vec3 position{};
    Quat rotation{};
    Vec3 linear_velocity{}, angular_velocity{};
    Vec3 inertia{};                // principal moments of inertia, kg m2
    bool sleeping = false;
};
struct BodyStateWorld {
    bool exists = false;
    MotionType motion = MotionType::Static;
    float mass = 0;
    Vec3d center_of_mass{};
    Vec3d position{};
    Quat rotation{};
    Vec3 linear_velocity{}, angular_velocity{};
    Vec3 inertia{};
    bool sleeping = false;
};
[[nodiscard]] BodyState body_state(ecs::World& world, ecs::Entity body);
[[nodiscard]] BodyStateWorld body_state_world(ecs::World& world, ecs::Entity body);
// The velocity of the body's material at a world point (a buoyancy point, a character's ground contact).
[[nodiscard]] Vec3 velocity_at(ecs::World& world, ecs::Entity body, Vec3 point);
[[nodiscard]] Vec3 velocity_at_world(ecs::World& world, ecs::Entity body, Vec3d point);
// The entity whose body holds `entity`'s collider: the entity itself, its nearest ancestor with a RigidBody, or none.
[[nodiscard]] ecs::Entity body_of(ecs::World& world, ecs::Entity entity);
// Whether a step finds a Collider for `body`: an enabled one of its own or of a child that is no body; below a disabled body each one counts.
[[nodiscard]] bool has_collider(ecs::World& world, ecs::Entity body);
// What a character's own queries ignore: its body, or the entity itself without one; its physical bones pass with either.
[[nodiscard]] inline ecs::Entity caster_of(ecs::World& world, ecs::Entity character) {
    const ecs::Entity body = body_of(world, character);
    return body.valid() ? body : character;
}

constexpr std::uint32_t kNoChunk = 0xFFFFFFFFu;

struct ContactEvent {
    enum class Kind : std::uint8_t { CollisionEnter = 0, CollisionExit = 1, TriggerEnter = 2, TriggerExit = 3, JointBreak = 4 } kind = Kind::CollisionEnter;
    ecs::Entity a{}, b{};  // a trigger event: a is the trigger; JointBreak: the joint and its second body, none for the world
    Vec3 point{}, normal{};
    float speed = 0;       // m/s along the normal; JointBreak: the force in N that broke it
};
struct ContactEventWorld {
    ContactEvent::Kind kind = ContactEvent::Kind::CollisionEnter;
    ecs::Entity a{}, b{};
    Vec3d point{};
    Vec3 normal{};
    float speed = 0;
};
// The events of the steps since the last call.
[[nodiscard]] std::vector<ContactEvent> take_events(ecs::World& world);
[[nodiscard]] std::vector<ContactEventWorld> take_events_world(ecs::World& world);

// The contact log (manual 35, "Contact log"): presentation state beside the events, outside snapshots and hashes.
struct ContactRecord {            // one contact event of a step, block and terrain contacts included
    std::uint64_t step = 0;
    ContactEvent::Kind kind{};
    ecs::Entity a{}, b{};         // none on a static block's side
    std::uint64_t stable_a = 0, stable_b = 0;
    std::uint32_t chunk_a = kNoChunk, chunk_b = kNoChunk;
    Vec3 point{}, normal{};
    float speed = 0;
    std::uint64_t material_a = 0, material_b = 0;
};
void set_contact_log(ecs::World& world, std::uint32_t capacity);  // 0: off, nothing recorded
[[nodiscard]] bool contact_log_chosen(ecs::World& world);         // set_contact_log was called for the world, with 0 too
// The records after `cursor` into `out`, advancing it; a reader that fell behind the ring gets what is left and the count it missed.
std::uint32_t read_contacts(ecs::World& world, std::uint64_t& cursor, std::span<ContactRecord> out, std::uint32_t* missed = nullptr);

struct ActiveContact {            // a non-trigger pair in contact now
    ecs::Entity a{}, b{};
    std::uint64_t stable_a = 0, stable_b = 0;
    std::uint32_t chunk_a = kNoChunk, chunk_b = kNoChunk;
    Vec3 point{}, normal{};
    float normal_speed = 0, tangential_speed = 0;
    std::uint64_t material_a = 0, material_b = 0;
};
// The pairs in contact sliding at least `min_tangential_speed`, fastest first; needs the contact log on. Returns all.
std::uint32_t active_contacts(ecs::World& world, float min_tangential_speed, std::span<ActiveContact> out);

// Queries. Results are ordered by distance, then by entity id; triggers only when asked.
struct QueryFilter {
    std::uint16_t layers = kAllLayers;  // the layers a query hits
    ecs::Entity ignore{};               // a body to pass through (the caster), and the physical bones of a character on or below it
    ecs::Entity ignore_also{};          // a second one (the ground carrying a character)
    ecs::Entity ignore_below{};         // passes every body that hangs below this entity, at any depth (`parts_of` a character)
    bool statics = true, kinematics = true, dynamics = true, triggers = false;
    bool plane_2d = false;              // the XY bodies alone; the world queries take and return the scene's own coordinates for them
    bool motor_2d = false, pass_one_way = false;
    float foot_y = 0, rise_2d = 0;  // the motor's feet and its speed upwards: a one-way platform holds what comes down on its top
};
// What the engine's own questions on a character's behalf give `ignore_below`: the character, or none when nothing hangs below it.
[[nodiscard]] inline ecs::Entity parts_of(const ecs::World& world, ecs::Entity character) {
    return ecs::children_of(world, character).empty() ? ecs::Entity{} : character;
}
// The same for a camera, whose target is the character or something below it; none for any other target.
[[nodiscard]] ecs::Entity parts_of_target(const ecs::World& world, ecs::Entity target);
struct Hit {
    ecs::Entity entity{};  // the collider's entity; none on a static block
    ecs::Entity body{};    // the body's entity; none on a static block
    float distance = 0;
    Vec3 point{}, normal{};
    std::uint64_t stable_id = 0;     // a static block: the stable id of the record hit, or of its terrain
    std::uint32_t chunk = kNoChunk;  // a static block: its chunk index
};
struct HitWorld {
    ecs::Entity entity{};
    ecs::Entity body{};
    double distance = 0;
    Vec3d point{};
    Vec3 normal{};
    std::uint64_t stable_id = 0;
    std::uint32_t chunk = kNoChunk;
};
enum class QueryShapeKind : std::uint8_t { Sphere = 0, Box = 1, Capsule = 2 };
struct QueryShape {
    QueryShapeKind kind = QueryShapeKind::Sphere;
    Vec3 size{1, 1, 1};  // as Collider::size
    Quat rotation{};
};
[[nodiscard]] bool raycast(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter = {});
// What a script's query asks first: false with an Error while the world's bodies change on another thread or around the caller (manual 35, "Script queries").
[[nodiscard]] bool script_may_query(ecs::World& world);
// The nearest static collider on the layers: what sound and feet meet; a character's or a vehicle's body never counts.
[[nodiscard]] bool static_ray(const ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, std::uint32_t layers, Hit& hit);
// True for a world with a static collider that is no trigger, the resident static blocks among them.
[[nodiscard]] bool has_statics(const ecs::World& world);
[[nodiscard]] bool is_terrain_hit(ecs::World& world, const Hit& hit);  // true when `hit` struck a static block's terrain height field
[[nodiscard]] std::vector<Hit> raycast_all(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, const QueryFilter& filter = {});
[[nodiscard]] bool raycast_world(ecs::World& world, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter = {});
[[nodiscard]] std::vector<HitWorld> raycast_all_world(ecs::World& world, Vec3d origin, Vec3 direction, double max_distance, const QueryFilter& filter = {});
// A shape moved from `origin` along `direction` (unit); the first body it touches. A body it starts inside of is a hit at distance 0.
[[nodiscard]] bool sweep(ecs::World& world, const QueryShape& shape, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter = {});
[[nodiscard]] bool sweep_world(ecs::World& world, const QueryShape& shape, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter = {});
// Every collider a shape at `center` overlaps, by entity id.
[[nodiscard]] std::vector<Hit> overlap(ecs::World& world, const QueryShape& shape, Vec3 center, const QueryFilter& filter = {});
[[nodiscard]] std::vector<HitWorld> overlap_world(ecs::World& world, const QueryShape& shape, Vec3d center, const QueryFilter& filter = {});
// A ray against one body's colliders alone: its first hit, triggers when the filter asks; the filter's layers and motions apply to the body.
[[nodiscard]] bool raycast_body(ecs::World& world, ecs::Entity body, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter = {});
[[nodiscard]] bool raycast_body_world(ecs::World& world, ecs::Entity body, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter = {});
// Each collider's closest point within max_distance of a shape (distance negative: overlap), nearest first into `out`; returns all.
std::size_t closest_points(ecs::World& world, const QueryShape& shape, Vec3 center, float max_distance, std::span<Hit> out, const QueryFilter& filter = {});
// The same for a body's own shape at its pose, the body never a hit; a mesh or height-field body finds nothing.
std::size_t closest_points_of(ecs::World& world, ecs::Entity body, float max_distance, std::span<Hit> out, const QueryFilter& filter = {});
// How far a point lies inside the convex colliders of `entity`'s body (negative or 0: outside); false without such a body or with a mesh.
[[nodiscard]] bool point_depth(ecs::World& world, ecs::Entity entity, Vec3 point, float& depth);

// Character movement primitives (manual 35, "Characters"): a capsule moved by sweeps that slides along what it hits, climbs steps,
// stays on slopes up to a limit and snaps to the ground; moving ground carries it. statics_only sweeps the static world alone.
struct MoveSettings {
    float radius = 0.4f, height = 1.8f;  // the capsule, standing on its lowest point
    float max_slope = 50;                // degrees a walkable floor may tilt
    float step_height = 0.35f;
    float ground_snap = 0.25f;           // how far it follows the ground down while walking
    float skin = 0.01f;                  // the gap it keeps to every surface
    std::uint32_t iterations = 4;        // slides per move
    bool statics_only = false;
    QueryFilter filter{};
};
struct MoveResult {
    Vec3 position{};                     // the capsule's lowest point after the move
    bool grounded = false;
    Vec3 ground_normal{0, 1, 0};
    ecs::Entity ground{};                // the body under it
    std::uint64_t ground_stable_id = 0;  // a static block under it: the stable id of the record or terrain
    Vec3 ground_velocity{};              // the ground's velocity under it: what a moving platform adds to the next move
    std::uint32_t hits = 0;              // surfaces it slid along
    bool stepped = false;
    bool ceiling = false;                // the vertical part hit something above
    bool pinched = false;                // caught between opposing colliders it does not fit between: it kept its footing and overlaps the rest
    ecs::Entity pinch_floor{};           // pinched: the floor holding it (its ground; none when it stands on nothing walkable)
    ecs::Entity pinch_body{};            // pinched: the body it overlaps deepest at the end of the move (a ceiling, a door, another character's body)
    std::uint64_t pinch_stable_id = 0;   // pinched by a static block: the stable id of the record or terrain
    float pinch_depth = 0;               // pinched: how deep it overlaps that body, metres
    std::uint64_t ground_material = 0;   // the material under it: the ground collider's, the static record's or the terrain quad's
    bool ground_terrain = false;         // it stands on a static block's terrain (terrain_materials gives the blend)
};
[[nodiscard]] MoveResult move(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& settings);

// The material of what a query or move touched (manual 35, "Physics materials").
struct MaterialAt { std::uint64_t material = 0; MaterialValues values; };
[[nodiscard]] MaterialAt material_of(ecs::World& world, const Hit& hit);   // a collider's, a static record's, or the terrain quad under hit.point
[[nodiscard]] MaterialAt ground_material(ecs::World& world, const MoveResult& result);
// Up to four terrain materials at a point: the adjacent quad centres' bilinear weights, cut quads skipped, normalised.
struct TerrainMaterials { std::array<std::uint64_t, 4> material{}; std::array<float, 4> weight{}; std::uint32_t count = 0; };
[[nodiscard]] TerrainMaterials terrain_materials(ecs::World& world, double x, double z);

// The character motor (manual 35, "Character motor"): a predicted motor in sub-steps of at most 1/60 s, the entity's Transform
// position its capsule's lowest point. The ground it stands on carries it.
inline constexpr float kFigureHeight = 1.73f;  // m, the engine's base figure: the height of a new character
enum class Gait : std::uint8_t { Idle = 0, Walk = 1, Run = 2, Sprint = 3 };
// What a motor turns its facing towards: where it goes, or where the input wants it to go.
enum class MotorFacing : std::uint8_t { Velocity = 0, Wish = 1 };
struct CharacterMotor {
    float gravity = 9.8f;
    float jump_height = 1;
    float walk_speed = 2, run_speed = 4, sprint_speed = 6;  // m/s
    float acceleration = 16;           // m/s2 towards the wanted planar velocity, on the ground and in the air
    float braking = 0;                 // m/s2 while no input or a slower one is wanted, 0: as acceleration
    float reversal = 0;                // m/s2 while the wanted velocity points against the one it has, 0: as acceleration
    float turn_speed = 540;            // degrees per second the facing turns towards `facing`
    float max_fall_speed = 30;         // m/s in the world, off a moving carrier too
    float max_carrier_speed = 100;     // m/s: a carrier that moved faster in a step was put elsewhere
    float step_height = 0.4f;
    float max_slope = 50;              // degrees
    float ground_snap = 0.45f;         // how far it follows the ground down while grounded
    float air_snap = 0.12f;            // how close the ground must be to land
    float radius = 0.28f, height = kFigureHeight, skin = 0.025f;
    float mass = 80;                   // kg: a lighter dynamic body that flies into it gives way itself, 0: none does
    bool statics_only = false;         // sweeps against static colliders alone (a server's movement world)
    bool drawn_on_ground = true;       // its picture and what hangs below it are drawn `skin` lower, on the ground the capsule keeps that gap to
    MotorFacing facing = MotorFacing::Velocity;
    // written by motor_step
    Vec3 planar_velocity{};
    float vertical_velocity = 0;
    bool grounded = false;
    bool pinched = false;              // a move of the last step was caught between opposing colliders it does not fit between (manual 35)
    schema::EntityRef pinch_floor{};   // pinched: the floor holding it
    schema::EntityRef pinch_body{};    // pinched: the body it overlaps deepest (a ceiling, a door, another character's body)
    float pinch_depth = 0;             // pinched: how deep it overlaps that body, metres
    Vec3 ground_normal{0, 1, 0};
    schema::EntityRef ground{};        // the body under it
    Vec3 ground_local{};               // its position in the ground body's space, for the carry of the next step
    Vec3 velocity{};                   // of the last step
    float yaw = 0;                     // facing, degrees about +y
    schema::AssetRef<PhysicsMaterialAssetTag> ground_material{};  // the material it stands on
    bool ground_terrain = false;       // it stands on terrain: terrain_materials under it gives the blend
    std::uint32_t landings = 0;        // rises by one each step grounded turns true
    float land_speed = 0;              // m/s downwards at the last landing
    schema::EntityRef carrier{};       // in the air: the moving body it left, whose motion it keeps until it lands
    Vec3 carried_velocity{};           // m/s: that motion; on other ground until it ran out at `acceleration`
};
struct MotorInput {
    float x = 0, y = 0;                // stick: x towards the heading's left (+X at yaw 0), y forward, length up to 1
    float yaw = 0;                     // the camera's yaw the stick is relative to, degrees
    Gait gait = Gait::Run;
    bool jump = false;
    float speed_bonus = 0, jump_bonus = 0;  // speed times (1 + bonus), jump velocity times sqrt(1 + bonus)
    float turn_side = 0;               // the way round a turn of more than 90 degrees takes: above 0 the yaw rises, below 0 it falls, 0 the shorter
    float control = 1;                 // 0 to 1: how much of the stick counts
    Vec3 push{};                       // m/s in the plane of the world it is moved with beside its own way; turns nobody
};
// A stick's sideways axis, right positive, as MotorInput::x and CharacterCommand::x take it for a camera behind the character.
[[nodiscard]] constexpr float stick_x(float right) noexcept { return right > 1 ? -1.0f : right < -1 ? 1.0f : -right; }
// Whether a character that leaves a carrier at `speed` m/s keeps its motion: slower is the rounding of the place it stands on.
[[nodiscard]] constexpr bool keeps_motion(const CharacterMotor& motor, float speed) noexcept { return speed > 0.01f && speed <= motor.max_carrier_speed; }
// The motor's rules in the plane, the ones motor_step runs on: walked forward they are the way a character will go (manual 35, "The way ahead").
inline constexpr float kMotorSubStep = 1.0f / 60.0f;  // seconds, the longest a step takes at once
[[nodiscard]] Vec3 motor_wish(const CharacterMotor& motor, const MotorInput& input) noexcept;                 // the planar velocity the input asks for, m/s in the world
[[nodiscard]] float motor_rate(const CharacterMotor& motor, Vec3 planar, Vec3 wish) noexcept;                   // m/s2 it goes towards the wish with: acceleration, braking or reversal
[[nodiscard]] Vec3 motor_steer(const CharacterMotor& motor, Vec3 planar, Vec3 wish, float dt) noexcept;        // the planar velocity after a sub-step
[[nodiscard]] float motor_turn(const CharacterMotor& motor, float yaw, Vec3 planar, Vec3 wish, float dt, float side = 0) noexcept;  // the facing after a step, degrees
// One motor step of `dt` seconds for an entity with Transform and CharacterMotor; false when it has neither or the motor is off.
bool motor_step(ecs::World& world, ecs::Entity character, const MotorInput& input, float dt);
// The same on the entity's own rows (a system walking its chunks); no structural change may happen between the read and the call.
bool motor_step(ecs::World& world, ecs::Entity character, scene::Transform& transform, CharacterMotor& motor, const MotorInput& input, float dt);

// The follow camera (manual 35, "Follow camera"): a root entity trailing its target's heading, sprung, level, in front of walls.
struct FollowCamera {
    schema::EntityRef target{};
    float distance = 9;                // m behind the target on the horizontal plane
    float height = 3.5f;               // m above the target's origin
    float look_height = 1;             // m above the target's origin the view aims at
    float look_ahead = 0.4f;           // s of the target body's horizontal velocity the aim leads by
    float position_lag = 0.3f;         // s, the position spring's time constant; 0 follows rigidly
    float heading_lag = 0.6f;          // s, the heading's time constant; 0 follows rigidly
    float yaw = 0;                     // degrees about +y added to the target's heading: a game's orbit
    float pitch = 0;                   // degrees added to the elevation distance and height give
    float min_height = -10000;         // the camera's lowest world y (a sea level and a margin)
    float radius = 0.3f;               // m, the sphere swept from the aim to the camera against static colliders; 0: none
    std::uint16_t collides_with = kAllLayers;
    // written by the system
    Vec3 velocity{};                   // the position spring's
    float heading = 0;                 // degrees about +y the camera looks along, 0 along +z
    bool settled = false;              // placed once; the first step snaps behind the target
};
// One follow step of `dt` seconds for an entity with Transform and FollowCamera; false without them or without a live target.
bool follow_step(ecs::World& world, ecs::Entity camera, float dt);

// Body poses of the last steps (PhysicsSettings::history_steps) for lag compensation: queries against the world as it stood.
[[nodiscard]] std::uint64_t history_oldest(ecs::World& world);   // 0 when nothing is recorded
[[nodiscard]] std::uint64_t history_newest(ecs::World& world);
[[nodiscard]] bool history_pose(ecs::World& world, std::uint64_t step, ecs::Entity body, Vec3& position, Quat& rotation);
[[nodiscard]] bool history_pose_world(ecs::World& world, std::uint64_t step, ecs::Entity body, Vec3d& position, Quat& rotation);
[[nodiscard]] bool rewind_raycast(ecs::World& world, std::uint64_t step, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter = {});
[[nodiscard]] bool rewind_raycast_world(ecs::World& world, std::uint64_t step, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter = {});
[[nodiscard]] std::vector<Hit> rewind_overlap(ecs::World& world, std::uint64_t step, const QueryShape& shape, Vec3 center, const QueryFilter& filter = {});
[[nodiscard]] std::vector<HitWorld> rewind_overlap_world(ecs::World& world, std::uint64_t step, const QueryShape& shape, Vec3d center, const QueryFilter& filter = {});

// Static blocks (manual 35, "Static blocks"): a streamed chunk's static colliders as one compound body per layer group plus one
// heightfield body, built off the frame thread, added and removed in one batched call each, outside the per-step component sync.
struct StaticRecord {
    std::uint64_t stable_id = 0;
    ShapeKind shape = ShapeKind::Box;    // Box, Sphere, Capsule, Cylinder, Convex or Mesh
    Vec3 size{1, 1, 1};                  // as Collider: the shape in the record's space, the matrix scales it
    Vec3 center{};
    Quat rotation{};
    std::uint64_t mesh = 0;              // Convex and Mesh: a bound mesh asset (bind_mesh)
    std::uint64_t material = 0;          // the physics material the values below were resolved from; 0: the default
    float friction = 0.5f;
    float restitution = 0;
    std::uint8_t layer = 0;
    std::uint16_t collides_with = kAllLayers;
    float matrix[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};  // 3x4 by columns: x, y and z axes, then the translation (world, or from the block's origin)
};
// Samples of the neighbouring tiles around a tile's heights, so both sides of a border decode alike (manual 35, "Terrain seams").
inline constexpr std::uint32_t kTerrainApron = 2;
// A world terrain layer's material as a host steps it: the id and the values resolved from it.
struct TerrainLayerMaterial { std::uint64_t material = 0; float friction = 0.5f, restitution = 0; };
struct StaticTerrain {
    std::uint64_t stable_id = 0;
    std::uint32_t samples = 0;           // samples x samples of the tile, at least 4; 0: no terrain
    float spacing = 1;
    Vec3 origin{};                       // position of the tile's first sample (world, or from the block's origin); rows run along +z, x within a row
    std::span<const float> heights;      // (samples + 2 apron)^2, the apron's rows and columns around the tile's
    std::uint32_t apron = 0;             // 0 or kTerrainApron
    float min_height = 0, max_height = 0;  // the world's range the 16-bit samples are coded against; equal: the heights' own
    std::span<const std::uint8_t> holes;   // one bit per quad of the tile (scene::holes_bytes order), 1 cut; empty: none
    std::span<const std::uint8_t> apron_holes;  // the neighbours' cut quads in the ring beyond the edges (terrain_apron_holes); empty: none
    float friction = 0.5f;               // the values of a quad whose layer names no material
    float restitution = 0;
    std::uint8_t layer = 0;
    std::uint16_t collides_with = kAllLayers;
    std::span<const std::uint8_t> paint;  // one world layer index per quad of the height field, the apron's ring included, row order; empty: none
    std::span<const TerrainLayerMaterial> layers;  // per world layer; a layer at or past its end names no material
};
// Quads beyond each edge of a tile whose cut bits its shape needs: the apron's samples touch quads up to three beyond the tile's.
inline constexpr std::uint32_t kTerrainHoleRing = 3;
// apron_holes from the neighbours' holes (at (dz + 1) * 3 + dx + 1, empty for none): one bit per quad of the (samples + 5)^2 grid
// without the tile's own, in row order; empty when none is cut.
void terrain_apron_holes(std::uint32_t samples, const std::span<const std::uint8_t> (&neighbours)[9], std::vector<std::uint8_t>& ring);
// The shape's Jolt no-collision samples, one bit each in row order: those whose four quads in the world are cut (`holes`,
// `apron_holes`; none beyond the world or a missing tile). False and `out` empty when there is none.
bool terrain_no_collision(const StaticTerrain& terrain, std::vector<std::uint8_t>& out);
struct StaticBlockDesc {
    std::uint32_t chunk = 0;             // the chunk's index in the world index
    Vec3 origin{};                       // where the block's bodies sit; the shapes are stored relative to it
    schema::Vec3d frame_ecef{};          // the SceneOrigin frame origin belongs to; a Flat world's is world zero
    bool has_frame = false;              // false: the first commit supplies the frame
    Vec3d world_origin{};                // origin in double world coordinates when has_world_origin is true; no frame applies
    bool has_world_origin = false;
    bool relative = false;               // the records' translations and the terrain origin are offsets from origin, not world positions
    std::span<const StaticRecord> records;  // ascending stable ids
    StaticTerrain terrain{};
};
// A block's shapes, built and owned off the frame thread until a commit takes them.
class PreparedBlock {
public:
    struct Impl;
    PreparedBlock();
    explicit PreparedBlock(std::unique_ptr<Impl> impl) noexcept;
    ~PreparedBlock();
    PreparedBlock(PreparedBlock&&) noexcept;
    PreparedBlock& operator=(PreparedBlock&&) noexcept;
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] std::uint32_t chunk() const noexcept;
    [[nodiscard]] std::uint32_t bodies() const noexcept;      // one per layer group, one for the terrain
    [[nodiscard]] std::uint64_t shape_bytes() const noexcept; // the shapes' memory, shared parts once
    [[nodiscard]] Impl* impl() const noexcept { return impl_.get(); }
    [[nodiscard]] std::unique_ptr<Impl> release() noexcept;
private:
    std::unique_ptr<Impl> impl_;
};
// Builds a block's shapes on any thread (a job); false with the reason, naming the record, when a record cannot be built.
[[nodiscard]] bool prepare_static_block(const StaticBlockDesc& desc, PreparedBlock& out, std::string& error);
// Whether physics builds a Mesh or Convex collider of this size from the geometry, and why not.
[[nodiscard]] bool mesh_collider_builds(ShapeKind shape, Vec3 size, std::span<const Vec3> positions, std::span<const std::uint32_t> indices, std::string& why);
// A record no shape can be built from, and why.
struct RejectedRecord { std::uint64_t stable_id = 0; std::string reason; };
// Every such record of a block whose prepare failed, in stable id order; empty when the block fails for another reason.
[[nodiscard]] std::vector<RejectedRecord> rejected_static_records(const StaticBlockDesc& desc);
// The same with the terrain part taken from `terrain`, a block of the same chunk (a package carries its heights only as saved shapes):
// the records' parts are built again, the heightfield is shared.
[[nodiscard]] bool prepare_static_block_keeping_terrain(const StaticBlockDesc& desc, const PreparedBlock& terrain, PreparedBlock& out, std::string& error);
// A block's shapes as Jolt's saved state and the block again from them and its desc, no shape built; the format follows Jolt's
// version and the layout, another is refused. The bytes are trusted (a verified package's): Jolt's reader does not check them.
[[nodiscard]] std::uint64_t static_block_format() noexcept;
[[nodiscard]] bool save_static_block(const PreparedBlock& block, std::vector<std::uint8_t>& out, std::string& error);
[[nodiscard]] bool restore_static_block(const StaticBlockDesc& desc, std::span<const std::uint8_t> saved, PreparedBlock& out, std::string& error);
// The same with `saved` holding the records' parts alone and the terrain part built from the desc's heights (a client package).
[[nodiscard]] bool restore_static_block_building_terrain(const StaticBlockDesc& desc, std::span<const std::uint8_t> saved, PreparedBlock& out, std::string& error);
// Body ids for `chunks` chunks of up to `layer_groups` layer groups each, a fixed id per chunk and part: once per world, before the
// first commit, at the same point of every run.
[[nodiscard]] bool reserve_static_blocks(ecs::World& world, std::uint32_t chunks, std::uint32_t layer_groups, std::string& error);
// Reserved with these counts already: a stream was in this world before, and what it committed may still be resident.
[[nodiscard]] bool static_blocks_reserved(ecs::World& world, std::uint32_t chunks, std::uint32_t layer_groups);
// Adds prepared blocks in one batched call on the frame thread, between steps; all or none.
[[nodiscard]] bool commit_static_blocks(ecs::World& world, std::span<PreparedBlock> blocks, std::string& error);
// Removes the resident blocks of `chunks` in one batched call and wakes what rested on them; the blocks removed.
std::uint32_t remove_static_blocks(ecs::World& world, std::span<const std::uint32_t> chunks);
// The same for one chunk, its shapes handed back as a prepared block that a later commit adds again; false when it is not resident.
[[nodiscard]] bool take_static_block(ecs::World& world, std::uint32_t chunk, PreparedBlock& out);
[[nodiscard]] bool static_block_resident(ecs::World& world, std::uint32_t chunk);
// Where a resident block's bodies sit; false when it is not resident.
[[nodiscard]] bool static_block_origin(ecs::World& world, std::uint32_t chunk, Vec3& origin);
// The terrain part of a resident block replaced by `ground`'s, a block of the same chunk, origin and samples prepared with the terrain
// alone: the body and the records' parts stay, what rests on it wakes. On the frame thread, between steps.
[[nodiscard]] bool replace_static_block_terrain(ecs::World& world, PreparedBlock&& ground, std::string& error);
// The height physics decodes for sample (x, z) of a prepared block's terrain tile, the apron not counted; false without terrain.
[[nodiscard]] bool static_block_terrain_height(const PreparedBlock& block, std::uint32_t x, std::uint32_t z, float& height);
// A resident block's shapes as world-space triangles, for gizmos and checks.
[[nodiscard]] bool static_block_triangles(ecs::World& world, std::uint32_t chunk, std::vector<Vec3>& triangles);
// A prepared block's shapes on any thread, as world-space triangles (three vertices each) with each triangle's collider layer: the navigation bake's input.
[[nodiscard]] bool prepared_block_triangles(const PreparedBlock& block, std::vector<Vec3>& triangles, std::vector<std::uint8_t>& layers);

// The static bodies' height under the centre of each cell of a side x side grid from world (x, z), rows along +z, clamped to `low` to
// `high`, NaN without ground (manual 35, "Ground heights"). Any thread between steps.
void static_ground_heights(ecs::World& world, double x, double z, float spacing, std::uint32_t side, float low, float high, std::span<float> out);
// Whether the world has held a static body since its physics began; allocates nothing.
[[nodiscard]] bool has_static_ground(ecs::World& world);
// The boxes in which static bodies came, went, moved or changed shape since `since`, an earlier return value (0 at first); the value
// now. Changes no longer held, and a moved scene origin, are one box over everything.
struct GroundBox { Vec3 lo{}, hi{}; };
[[nodiscard]] std::uint64_t static_ground_changes(ecs::World& world, std::uint64_t since, std::vector<GroundBox>& out);

struct Stats {
    std::uint32_t bodies = 0, dynamic = 0, kinematic = 0, statics = 0, active = 0, triggers = 0;
    std::uint32_t blocks = 0, block_bodies = 0;  // resident static blocks and their bodies, not among the counts above
    std::uint64_t steps = 0;
    std::uint64_t job_steps = 0;     // of them the steps that chose the job system (from PhysicsSettings::parallel_bodies active bodies)
    std::uint64_t jobs_queued = 0;   // Jolt jobs those steps handed to JAGE's workers (0 with one worker, where the step's waiter runs them)
    std::uint32_t shape_builds = 0;  // shapes built since the start
    std::uint32_t contacts = 0;      // body pairs touching after the last step
    std::uint32_t body_slots = 0;    // Jolt body ids reserved: the bodies, and the colliders that wait for a CSG result and hold the id their body will take
    std::uint32_t welded_edges = 0;  // welded intervals of static edges (manual 35, "Static seams")
    std::uint32_t unwelded_hulls = 0;  // resident static Convex leaves over 32 planes, which keep their seams
};
[[nodiscard]] Stats stats(ecs::World& world);
// A hash of every body's pose and velocities by entity id: the determinism check.
[[nodiscard]] std::uint64_t state_hash(ecs::World& world);
// A collider's shape as triangles in world space, for gizmos and checks (the body's whole shape when `entity` is a body).
[[nodiscard]] bool shape_triangles(ecs::World& world, ecs::Entity entity, std::vector<Vec3>& triangles);

// `jage physics materials ...` lives in jage::physics_assets, which sets it at static initialisation; the server profile has none.
using MaterialsCommand = int (*)(std::span<const std::string_view> args);
void set_materials_command(MaterialsCommand command) noexcept;

// The physics backend's name and version for logs and info output ("Jolt 5.6.0").
[[nodiscard]] std::string_view backend_version() noexcept;

// The physics test scene (manual 35, "Test scene"): a motor boat on four buoyancy points over an analytic swell drives through a
// trigger gate into a dock (a carved CsgBody) beside a graybox tower, crates fall onto the dock and a character walks across it.
struct SceneReport {
    std::uint64_t hash = 0;          // state_hash after the last step
    std::uint32_t steps = 0;
    Vec3 boat{};
    float max_roll = 0, max_pitch = 0;  // degrees, after the boat settled
    std::uint32_t collisions = 0, exits = 0, triggers = 0;
    bool boat_hit_dock = false, crates_resting = false, character_grounded = false;
    Vec3 character{};
    double step_us = 0;              // mean wall time of a step
    std::uint64_t job_steps = 0, jobs_queued = 0;  // steps that chose the job system, Jolt jobs JAGE's workers ran
};
[[nodiscard]] SceneReport run_scene(std::uint32_t steps, std::uint32_t base_hz = 30, std::uint32_t parallel_bodies = 0);

// The server workload's content for every engine the benchmark runs (manual 35, "Server benchmark"): cell `index` of a side x
// side grid of 32 m cells seeded by its index (a 17 x 17 heightfield, 40 box buildings); the actors' starts and directions.
constexpr float kBenchCellSize = 32;
struct BenchBox { Vec3 center{}, size{}; };
struct BenchCell {
    Vec3 origin{};                 // the cell's corner; the heightfield spans origin to origin + 32 m in x and z
    std::uint32_t samples = 17;
    float spacing = 2;
    std::vector<float> heights;    // samples x samples, row by row along +z, x within a row
    std::vector<BenchBox> boxes;
};
[[nodiscard]] BenchCell bench_cell(std::uint32_t index, std::uint32_t side);
void bench_actors(std::uint32_t count, std::uint32_t side, std::vector<Vec3>& positions, std::vector<Vec3>& directions);

// The server workload on Jolt: `actors` capsules moved by sweeps against a statics-only world of cells that stream in and out
// (one a second), on the job system.
struct BenchReport {
    std::uint32_t actors = 0, steps = 0, cells = 0, statics = 0;
    double mean_us = 0, p95_us = 0, max_us = 0;   // a step: every actor's move plus the stream
    double move_us = 0;                            // one move, mean
    double stream_us = 0;                          // one cell out and one in, mean
    std::uint64_t hash = 0;                        // of the actors' final positions
};
[[nodiscard]] BenchReport run_bench(std::uint32_t actors, std::uint32_t steps, std::uint32_t cells);

// Bench movers over side x side bench cells as static blocks (manual 35, "Static blocks"): blocks resident from the start, streamed
// around the movers, or streamed one at a time in a shuffled order; the hash covers every move result of every step.
enum class BlockArrival : std::uint8_t { AllResident = 0, Streamed = 1, Shuffled = 2 };
struct BlockWalkReport {
    bool ok = false;
    std::uint32_t steps = 0, commits = 0, removes = 0, max_resident = 0;
    double commit_us_max = 0, remove_us_max = 0;   // thread CPU time of the frame thread's calls
    double travel_m = 0;                           // the movers' mean distance from their start at the end
    std::uint32_t chunks_entered = 0;              // moves that ended in another chunk than they started in
    double moves_us = 0;                           // wall time of a step's moves, mean
    std::uint64_t hash = 0;
};
// `painted`: every tile painted with four materials in 8 x 8 quad patches; the moves and the hash are the same.
[[nodiscard]] BlockWalkReport run_block_walk(std::uint32_t actors, std::uint32_t steps, std::uint32_t side, BlockArrival arrival, bool painted = false);

// A pile of boxes dropped onto a floor at 60 Hz (manual 35, "Threads"): the mean step with the job system from
// `parallel_bodies` active bodies on, and the state hash, which does not depend on it.
struct PileReport { std::uint32_t bodies = 0, steps = 0; double step_us = 0; std::uint64_t hash = 0; std::uint64_t job_steps = 0, jobs_queued = 0; };
[[nodiscard]] PileReport run_pile(std::uint32_t bodies, std::uint32_t steps, std::uint32_t parallel_bodies);

}  // namespace jage::physics

JAGE_SCHEMA_TRAITS_NAMED(jage::physics::Body2D, "Body2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::RigidBody, "RigidBody");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::Collider, "Collider");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::PhysicsSettings, "PhysicsSettings");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::CollisionEnter, "CollisionEnter");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::CollisionExit, "CollisionExit");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TriggerEnter, "TriggerEnter");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TriggerExit, "TriggerExit");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::CharacterMotor, "CharacterMotor");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::MotorInput, "MotorInput");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::FollowCamera, "FollowCamera");

JAGE_FP_STRICT_END
