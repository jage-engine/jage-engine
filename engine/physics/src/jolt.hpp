#pragma once
// The only header that includes Jolt; every Jolt type stays in engine/physics/src.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/FixedSizeFreeList.h>
#include <Jolt/Core/JobSystemWithBarrier.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Core/UnorderedSet.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/EmptyShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/GroupFilter.h>
#include <Jolt/Physics/Constraints/DistanceConstraint.h>
#include <Jolt/Physics/Constraints/FixedConstraint.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/PointConstraint.h>
#include <Jolt/Physics/Constraints/SliderConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Constraints/SixDOFConstraint.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>
#ifdef JAGE_CLOTH
#include <Jolt/Physics/SoftBody/SoftBodyCreationSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyMotionProperties.h>
#endif

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/origin.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "standing.hpp"
#include "weld.hpp"

namespace jage::csg {
struct ColliderShapes;
}  // namespace jage::csg

namespace jage::physics::detail {
[[nodiscard]] std::atomic<std::uint64_t>& block_bytes() noexcept;  // the memory pool "physics-blocks"

// Object layers: bits 0 to 15 the mask of layers it collides with, 16 to 19 its layer, bit 20 moving, 21 XY, 22 one-way.
constexpr JPH::ObjectLayer kPlane2D = 1u << 21, kOneWay = 1u << 22;
constexpr bool planar(JPH::ObjectLayer layer) noexcept { return (layer & kPlane2D) != 0; }
constexpr JPH::ObjectLayer object_layer(std::uint8_t layer, std::uint16_t mask, bool moving) noexcept {
    return static_cast<JPH::ObjectLayer>(mask) | ((static_cast<JPH::ObjectLayer>(layer) & 15u) << 16) | (moving ? (1u << 20) : 0u);
}
static_assert(sizeof(JPH::ObjectLayer) == 4, "the object layer carries layer, mask and motion: JPH_OBJECT_LAYER_BITS=32");
// Every bit object_layer can set.
constexpr JPH::ObjectLayer kObjectLayerBits = 0x7F'FFFFu;
static_assert((object_layer(15, 0xFFFF, true) | kPlane2D | kOneWay) == kObjectLayerBits);
constexpr std::uint32_t layer_of(JPH::ObjectLayer o) noexcept { return (o >> 16) & 15u; }
constexpr std::uint32_t mask_of(JPH::ObjectLayer o) noexcept { return o & 0xFFFFu; }
constexpr bool moving_of(JPH::ObjectLayer o) noexcept { return (o & (1u << 20)) != 0; }
constexpr JPH::BroadPhaseLayer kStaticLayer{0};
constexpr JPH::BroadPhaseLayer kMovingLayer{1};

class Layers final : public JPH::BroadPhaseLayerInterface, public JPH::ObjectVsBroadPhaseLayerFilter, public JPH::ObjectLayerPairFilter {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer o) const override { return moving_of(o) ? kMovingLayer : kStaticLayer; }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer l) const override { return l == kMovingLayer ? "moving" : "static"; }
#endif
    bool ShouldCollide(JPH::ObjectLayer o, JPH::BroadPhaseLayer l) const override { return moving_of(o) || l == kMovingLayer; }
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        if (planar(a) != planar(b) || (!moving_of(a) && !moving_of(b))) return false;
        return ((mask_of(a) >> layer_of(b)) & 1u) != 0 && ((mask_of(b) >> layer_of(a)) & 1u) != 0;
    }
};

// Jolt's jobs on JAGE's job system: a job queued here runs as a JAGE job; a barrier's waiter runs what is still queued.
class Jobs final : public JPH::JobSystemWithBarrier {
public:
    explicit Jobs(bool parallel);
    ~Jobs() override;
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;
    int GetMaxConcurrency() const override;
    [[nodiscard]] std::uint64_t queued() const noexcept { return queued_.load(std::memory_order_relaxed); }
    JPH::JobHandle CreateJob(const char* name, JPH::ColorArg color, const JobFunction& fn, JPH::uint32 dependencies) override;
    void WaitForJobs(Barrier* barrier) override;
protected:
    void QueueJob(Job* job) override;
    void QueueJobs(Job** jobs, JPH::uint count) override;
    void FreeJob(Job* job) override;
private:
    JPH::FixedSizeFreeList<Job> jobs_;
    bool parallel_ = true;
    jobs::Counter in_flight_;  // queued jobs whose worker has not dropped its reference yet
    std::atomic<std::uint64_t> queued_{0};  // jobs handed to JAGE's workers since the start
};

struct Leaf {
    std::uint64_t entity = 0;   // the collider's entity
    float friction = 0.5f, restitution = 0;
    bool trigger = false;
    std::uint64_t material = 0;  // the physics material the values came from
};

struct ShapeRecipe;

struct BodyEntry {
    JPH::BodyID id;
    std::uint64_t entity = 0;
    MotionType motion = MotionType::Static;
    std::uint64_t shape_hash = 0;
    JPH::RefConst<JPH::Shape> shape;
    std::shared_ptr<const ShapeRecipe> recipe;  // what the shape was built from; shape_hash is its identity
    std::vector<Leaf> leaves;        // by collider entity id
    bool all_triggers = false;
    bool parented = false;
    // the Transform and velocities as physics wrote or last saw them: a different component value is a game's write
    Vec3 seen_position{}, written_linear{}, written_angular{};
    Quat seen_rotation{};
    Vec3d world_position{};            // the body's double world pose as last computed from the components
    Quat world_rotation{};
    std::uint64_t put = 0;            // the first step after a game's write put it elsewhere, 0 for none
    Vec3d put_position{};             // where that write took it from, in the world
    Quat put_rotation{};
    std::uint64_t seen_origin_moves = 0;
    bool seen = false;
};

// The kinds of a contact event that happened at a place.
inline bool placed(jage::physics::ContactEvent::Kind k) noexcept { return k == jage::physics::ContactEvent::Kind::CollisionEnter || k == jage::physics::ContactEvent::Kind::JointBreak; }

struct RawContact {
    bool added = true;
    JPH::BodyID body1, body2;
    JPH::SubShapeID sub1, sub2;
    std::uint64_t key1 = 0, key2 = 0;  // body1 and body2 as body id and sub shape id, for sorting
    Vec3d point{};
    Vec3 normal{};
    float speed = 0;
    bool sensor = false;
};

// A contact point the listener saw last for a sub-shape pair while the contact log is on (active_contacts).
struct KeptPoint {
    JPH::BodyID body1, body2;
    JPH::SubShapeID sub1, sub2;
    Vec3d point{};
    Vec3 normal{};
};
struct KeptUpdate { std::uint64_t key1 = 0, key2 = 0; KeptPoint kept; };

// The contact log's ring (contacts.cpp): records by running sequence number, `next` the number of the next one; places in world space.
struct LoggedContact { jage::physics::ContactRecord record; Vec3d point{}; };
struct ContactLog {
    std::vector<LoggedContact> ring;
    std::uint64_t next = 0;
    std::uint64_t base = 0;  // `next` when the ring was last sized: nothing older is in it
    bool chosen = false;     // someone set its capacity
};

// A contact of an entity's collider with a static block's record or terrain, tracked for the log alone.
struct BlockSub { std::uint64_t collider = 0, stable = 0; std::uint32_t chunk = kNoChunk; bool trigger = false; std::uint8_t dormant = 0; };
struct BlockPairKey {
    std::uint64_t collider = 0, stable = 0;
    std::uint32_t chunk = kNoChunk;
    auto operator<=>(const BlockPairKey&) const = default;
};

struct SubPair {
    std::uint64_t collider_a = 0, collider_b = 0;  // a < b
    bool trigger = false;
    std::uint8_t dormant = 0;  // 1: Jolt dropped it when its bodies slept; counts awake steps without the contact coming back
};

struct PairCount { std::uint32_t count = 0; bool trigger = false; std::uint64_t trigger_entity = 0; };

struct QueuedForce {
    std::uint64_t entity = 0;
    std::uint8_t kind = 0;  // 0 force, 1 force at point, 2 torque
    ForceMode mode = ForceMode::Force;
    Vec3 value{};
    Vec3d point{};
    std::uint64_t source = 0;  // the character whose motor pushes; its next step in the same physics step replaces it, not in a snapshot
};

constexpr std::uint32_t kCsgWaitSyncs = 120;  // two seconds of 60 Hz steps without a CSG result: the wait is named once
struct ShapeFailure { std::uint64_t hash = 0; std::string error; std::uint32_t waits = 0; };  // the inputs of a shape that did not build, what was reported, the syncs it waited

struct HistoryBody { std::uint64_t entity = 0; JPH::RVec3 position; JPH::Quat rotation; JPH::RefConst<JPH::Shape> shape; JPH::ObjectLayer layer = 0; MotionType motion = MotionType::Dynamic; bool trigger = false; };
struct HistoryRecord { std::uint64_t key = 0; std::vector<HistoryBody> bodies; };
// The shape a moving body had before it went or changed, while a pose of the history has it.
struct RetiredShape { JPH::RefConst<JPH::Shape> shape; std::shared_ptr<const ShapeRecipe> recipe; };

// A collider's arrays from outside its component: shape data, a bound mesh or a CSG result; the same content has the same id everywhere.
struct Geometry {
    std::shared_ptr<const ShapeData> data;
    std::shared_ptr<const csg::ColliderShapes> csg;
    std::uint64_t id = 0;  // 0: none
};

constexpr std::uint32_t kMaxBodies = 65536;  // Jolt's body table: entity bodies and static blocks share it

// A static block's bodies (blocks.cpp): body and root shape user data carry this bit, the chunk and the part; an entity id never sets it.
constexpr std::uint64_t kBlockTag = std::uint64_t{1} << 63;
constexpr std::uint32_t kNoRecord = 0xFFFFFFFFu;
constexpr std::uint64_t block_user(std::uint32_t chunk, std::uint32_t part) noexcept { return kBlockTag | (static_cast<std::uint64_t>(chunk) << 8) | (part & 0xFFu); }

struct BlockPart {
    JPH::RefConst<JPH::Shape> shape;   // its root: a static compound, one record placed, or the heightfield
    std::uint32_t slot = 0;            // 0 the terrain, 1 and up the layer groups: the body id's offset in the chunk's ids
    std::uint32_t single = kNoRecord;  // the record of a part of one record
    bool terrain = false;
    std::uint8_t layer = 0;
    std::uint16_t mask = kAllLayers;
    JPH::BodyID id;
    JPH::AABox bounds;                 // world space
    std::uint32_t unwelded_hulls = 0;  // static hulls over 32 planes (precomputed on prepare or restore)
};

class Listener;
struct Table;

// What a joint takes over without being made again, in the solver's units and limits: lengths, springs, its motor and its breaking load.
struct JointTuning {
    float travel_min = 0, travel_max = 0, spring_frequency = 0, spring_damping = 0;
    std::uint8_t motor = 0;
    float target = 0, speed = 0, strength = 0, frequency = 0, damping = 0;
    float break_force = 0, break_torque = 0, friction = 0;
    friend bool operator==(const JointTuning&, const JointTuning&) = default;
};
struct LooseBody {
    const JPH::BodyInterface* bodies = nullptr;
    void operator()(JPH::Body* b) const noexcept { bodies->DestroyBodyWithoutID(b); }
};
// A Joint component's constraint (joints.cpp): the bodies it was made between and a hash of what it was made from.
struct JointEntry {
    std::unique_ptr<JPH::Body, LooseBody> stand;  // the world's half far from zero: a body in no system; it outlives the constraint
    JPH::Ref<JPH::TwoBodyConstraint> constraint;
    std::uint64_t hash = 0;
    std::uint64_t body_a = 0, body_b = 0;  // body entity ids; body_b 0 for the world
    bool apart = false;                    // the two bodies do not collide with each other
    JointTuning tuning{};
    Joint joint{};                         // the component the constraint and the tuning are of
    JPH::Vec3 scale_a = JPH::Vec3::sOne(), scale_b = JPH::Vec3::sOne();  // its bodies' scales then
};

}  // namespace jage::physics::detail

struct jage::physics::PreparedBlock::Impl {
    std::uint32_t chunk = 0;
    JPH::RVec3 origin = JPH::RVec3::sZero();
    JPH::Quat rotation = JPH::Quat::sIdentity();
    JPH::RVec3 committed_origin = JPH::RVec3::sZero();
    JPH::Quat committed_rotation = JPH::Quat::sIdentity();
    core::Vec3d committed_frame{};
    bool has_committed_frame = false;
    bool absolute = false;  // committed_origin is in world coordinates
    std::vector<std::uint64_t> stable_ids;   // by record
    std::vector<detail::Leaf> leaves;        // by record: friction and restitution
    std::vector<std::uint8_t> record_part;   // by record: its part
    std::uint64_t terrain_id = 0;
    detail::Leaf terrain_leaf{};
    std::vector<std::uint8_t> terrain_paint;      // one world layer per quad of the height field, the apron's ring included; empty: none
    std::vector<detail::Leaf> terrain_layers;     // per world layer: its material and values; material 0 takes terrain_leaf
    std::uint32_t terrain_samples = 0, terrain_apron = 0;
    std::vector<std::uint8_t> terrain_holes;  // one bit per quad of the tile, empty without holes
    std::vector<std::uint8_t> terrain_apron_holes;  // the neighbours' cut quads in the ring of kTerrainHoleRing around the tile, or empty
    std::vector<detail::BlockPart> parts;    // the terrain first, then the layer groups by layer and mask
    std::uint64_t bytes = 0;
    std::vector<detail::BlockWeld> own_welds;  // intra-part and inter-part welds, precomputed on prepare or restore
    core::MemoryShare held = core::MemoryShare(detail::block_bytes());
    void count() noexcept {  // the shapes and every list above, after they were made or replaced
        held.set(sizeof *this + bytes + core::held_bytes(stable_ids) + core::held_bytes(leaves) + core::held_bytes(record_part) + core::held_bytes(terrain_paint) + core::held_bytes(terrain_layers) +
                 core::held_bytes(terrain_holes) + core::held_bytes(terrain_apron_holes) + core::held_bytes(parts) + core::held_bytes(own_welds));
    }
};

namespace jage::physics::detail {

struct MotorTarget {
    Vec3 position{};
    Quat rotation{};
    // above 0: the joint alone, towards `rotation` against the body it hangs on, with this torque at most
    float torque = 0, stiffness = 0, damping = 0;
    float muscles = 1;  // of the drive's own strength
};

std::uint64_t next_ground_start() noexcept;
struct Table {
    bool of_bake = false;  // mark_bake_world: another thread's; under the tables' lock
    bool quiet_csg = false;
    std::map<std::uint64_t, MotorTarget> motor_targets;
    std::set<std::uint64_t> invalid_motors;
    std::optional<Vec3> own_gravity;  // the project's when the world first stepped, or its snapshot's; PhysicsSettings wins over it
    Table();
    ~Table();
    Layers layers;
    std::unique_ptr<Jobs> jobs, inline_jobs;  // made after Jolt registered its allocator
    std::unique_ptr<JPH::TempAllocator> temp;
    std::unique_ptr<JPH::PhysicsSystem> system;
    std::unique_ptr<Listener> listener;
    std::map<std::uint64_t, BodyEntry> bodies;               // by body entity id: the deterministic order
    std::vector<std::pair<std::uint64_t, BodyEntry*>> moving;  // the kinematic and dynamic ones of `bodies` in its order, for the step of the sync that listed them
    Standing standing;                                         // which bodies a sync plans
    bool plan_every_body = false;
    std::uint32_t planned = 0;                                 // bodies the last sync planned
    struct Place {
        bool active = false;
        scene::WorldSpace space = scene::WorldSpace::Local;
        Vec3d ecef{};
        std::uint64_t moves = 0;
        friend bool operator==(const Place& a, const Place& b) noexcept { return a.active == b.active && a.space == b.space && a.moves == b.moves && std::memcmp(&a.ecef, &b.ecef, sizeof(Vec3d)) == 0; }
    } planned_under;                                           // the origin the standing bodies were planned under
    std::unordered_map<std::uint32_t, std::uint64_t> by_index;  // BodyID index to body entity id
    // the BodyID index of each body entity, reserved in entity order at the first sync that sees its colliders and held while they exist: a body whose CSG result arrives in a following sync takes its index, so ids never follow the order results arrive in
    std::map<std::uint64_t, std::uint32_t> slots;
    std::vector<std::uint32_t> free_slots;    // released indices, the last released first (the order of Jolt's own list)
    std::uint32_t next_slot = 0;
    std::vector<std::uint8_t> slot_sequence;  // per index the sequence number of the body made there last, +1 per body like Jolt's
    std::uint32_t slot_limit = 0;             // body ids this table hands out; 0: the 65 536 Jolt was made for (a test lowers it)
    std::set<std::uint64_t> full_reported;    // body entities whose "the physics world is full" went out: once each, until the body is made or the entity goes
    std::unordered_map<std::uint64_t, const Leaf*> leaf_of;    // collider entity to its leaf (valid between syncs)
    std::map<std::uint64_t, Geometry> data;  // set_shape_data, by collider entity id
    std::mutex forces_mutex;
    std::vector<QueuedForce> forces;
    std::atomic<std::uint32_t> motor_pushes{0};  // the queued forces with a source
    std::mutex contacts_mutex;
    std::vector<RawContact> contacts;
    std::unordered_set<std::uint64_t> landed;  // under contacts_mutex: body pairs this step put on a one-way platform
    std::unordered_set<std::uint32_t> rebuilt_bodies;  // body indices whose leaf ids or trigger flags changed in this sync
    std::map<std::pair<std::uint64_t, std::uint64_t>, SubPair> sub_pairs;  // (body1 key, body2 key) of a live sub-shape contact
    std::map<std::pair<std::uint64_t, std::uint64_t>, PairCount> pairs;    // live collider pairs (a < b)
    std::vector<ContactEventWorld> events;
    ContactLog log;                                     // presentation state: outside snapshots and hashes
    std::vector<KeptUpdate> kept_updates;               // under contacts_mutex: the step's points while the log is on
    std::map<std::pair<std::uint64_t, std::uint64_t>, KeptPoint> kept;  // the last point per live sub-shape pair
    std::map<std::pair<std::uint64_t, std::uint64_t>, BlockSub> block_subs;  // live sub-shape contacts with a block's side
    std::map<BlockPairKey, std::uint32_t> block_pairs;  // live collider and record or terrain pairs
    std::set<std::pair<std::uint64_t, std::uint64_t>> unbound_reported;  // (collider or layer, material) whose Error went out
    std::vector<HistoryRecord> history;  // a ring, oldest first
    std::uint32_t history_capacity = 30;
    std::unordered_map<const JPH::Shape*, RetiredShape> retired;  // of the history's poses whose body has another shape now or is gone
    std::uint64_t steps = 0;
    std::uint64_t job_steps = 0;  // steps that ran on the job system
    std::uint32_t shape_builds = 0;
    bool importing_mesh = false;
    void set_importing_mesh(bool importing);
    std::map<std::uint64_t, ShapeFailure> shape_failures;  // by body entity id
    PhysicsSettings settings{};
    // static blocks: their body ids start at block_base, `block_stride` per chunk; resident blocks by chunk index
    std::vector<std::unique_ptr<PreparedBlock::Impl>> blocks;
    std::uint32_t block_base = 0, block_stride = 0, blocks_resident = 0, block_bodies = 0;
    std::atomic<std::uint32_t> changing{0};  // syncs, steps, block changes and restores under way: the script queries refuse to read then
    std::unique_ptr<scene::OriginWatch> origin;  // a floating origin's move, for the bodies that stand in the scene's axes
    std::uint64_t origin_moves = 0;
    Vec3d origin_last_ecef{};
    scene::WorldSpace origin_last_space = scene::WorldSpace::Geodetic;
    bool origin_seen = false;
    // the origin the joints' world anchors and the follow cameras stand under, kept by the origin's followers and physics.origin alike
    Vec3d places_under{};
    std::uint64_t places_restores = 0;
    bool places_known = false;
    std::uint8_t blocks_placed = 0;  // the kind of origin the resident blocks stand in: 0 none, 1 Flat, 2 Geodetic
    std::map<std::uint64_t, JointEntry> joints;  // by joint entity id
    std::set<std::pair<std::uint64_t, std::uint64_t>> joints_by_body;  // (body, joint) entity ids, by body then joint
    JPH::Ref<JPH::GroupFilter> joint_pairs;      // keeps jointed bodies that do not collide apart
    std::uint32_t joints_waiting = 0;
    std::uint64_t joints_made = 0;
    std::uint32_t joints_powered = 0, joints_breakable = 0;  // joints with a motor on, joints with a breaking load
    float joint_seconds = 0;                     // the length of the last collision step, for a joint's force from its impulse
    std::set<std::uint64_t> joint_refused;       // joint entities whose refusal went out once
    std::set<std::uint64_t> joint_clamped;       // joint entities whose clamped limit was reported once
    bool joint_pairs_dirty = false;              // a body took its joints along; the sync's end sets the groups again
    std::vector<JPH::AABox> ground_changes;      // static_ground_changes: the last ones in world space, the first numbered ground_first
    std::uint64_t ground_start = next_ground_start(), ground_first = ground_start;  // a world's next physics never counts on from its last
    WeldTable welds;                             // the welded edges of static leaves (weld.hpp)
    std::vector<ContactSeen>* seen = nullptr;    // trace_static_contacts' list
    std::mutex seen_mutex;
};

// Held by whatever changes the world's bodies, blocks or system (Table::changing); it nests.
class Changing {
public:
    explicit Changing(Table& t) noexcept : t_(t) { t_.changing.fetch_add(1, std::memory_order_acq_rel); }
    ~Changing() { t_.changing.fetch_sub(1, std::memory_order_acq_rel); }
    Changing(const Changing&) = delete;
    Changing& operator=(const Changing&) = delete;
private:
    Table& t_;
};

// Welds (weld.cpp): the polytope of a Box or Convex leaf placed in its body's space; false for another shape, a hull over 32 planes (`over`) or a non-finite placement.
bool leaf_polytope(const JPH::Shape& shape, JPH::Vec3Arg position, JPH::QuatArg rotation, std::uint32_t sub, Polytope& out, bool& over);
WeldPlacement weld_placement(JPH::RVec3Arg to_c, JPH::QuatArg to_q, JPH::RVec3Arg from_c, JPH::QuatArg from_q);
inline void weld_dirty(Table& t, JPH::BodyID id) { if (!id.IsInvalid()) t.welds.dirty.push_back(id.GetIndex()); }
void prepare_block_welds(PreparedBlock::Impl& block);
// A static body, or its place before and after, changed the ground (ground.cpp).
void ground_changed(Table& t, const JPH::AABox& bounds);
void ground_changed(Table& t, JPH::BodyID id);
void update_welds(Table& t);
bool has_mesh_or_heightfield(const JPH::Shape& shape) noexcept;

// True when every lookup the engine or Jolt makes with this id on this shape stays inside the shape (the engine's ten shape types).
inline bool sub_shape_ok(const JPH::Shape* shape, JPH::SubShapeID id) noexcept {
    switch (shape->GetSubType()) {
        case JPH::EShapeSubType::StaticCompound: {
            const auto* compound = static_cast<const JPH::StaticCompoundShape*>(shape);
            if (!compound->IsSubShapeIDValid(id)) return false;
            JPH::SubShapeID rest;
            return sub_shape_ok(compound->GetSubShape(compound->GetSubShapeIndexFromID(id, rest)).mShape, rest);
        }
        case JPH::EShapeSubType::RotatedTranslated:
        case JPH::EShapeSubType::OffsetCenterOfMass: return sub_shape_ok(static_cast<const JPH::DecoratedShape*>(shape)->GetInnerShape(), id);
        case JPH::EShapeSubType::Box:
        case JPH::EShapeSubType::Sphere:
        case JPH::EShapeSubType::Capsule:
        case JPH::EShapeSubType::Cylinder:
        case JPH::EShapeSubType::ConvexHull:
        case JPH::EShapeSubType::Mesh:
        case JPH::EShapeSubType::HeightField: return true;
        default: return false;
    }
}
inline JPH::SubShapeID sub_shape(std::uint32_t value) noexcept {
    JPH::SubShapeID id;
    id.SetValue(value);
    return id;
}

// The record a sub-shape of a static block's body is, through the body's root shape; null for an entity's body and for an id or a
// tag that names no resident block's record.
inline const Leaf* block_leaf(const Table& t, const JPH::Shape* root, const JPH::SubShapeID& sub, std::uint64_t& stable_id, std::uint32_t& chunk) {
    const std::uint64_t user = root->GetUserData();
    if ((user & kBlockTag) == 0) return nullptr;
    const auto c = static_cast<std::uint32_t>(user >> 8);
    if (c >= t.blocks.size() || !t.blocks[c]) return nullptr;
    chunk = c;
    const PreparedBlock::Impl& b = *t.blocks[c];
    if ((user & 0xFFu) >= b.parts.size()) return nullptr;
    const BlockPart& p = b.parts[user & 0xFFu];
    if (p.terrain) { stable_id = b.terrain_id; return &b.terrain_leaf; }
    std::uint32_t record = p.single;
    if (record == kNoRecord) {
        if (root->GetSubType() != JPH::EShapeSubType::StaticCompound) return nullptr;
        const auto* compound = static_cast<const JPH::StaticCompoundShape*>(root);
        if (!compound->IsSubShapeIDValid(sub)) return nullptr;
        JPH::SubShapeID rest;
        record = compound->GetCompoundUserData(compound->GetSubShapeIndexFromID(sub, rest));
    }
    if (record >= b.leaves.size() || record >= b.stable_ids.size()) return nullptr;
    stable_id = b.stable_ids[record];
    return &b.leaves[record];
}

// The leaf of a terrain triangle: its quad's painted layer's material, else the terrain's own values.
inline const Leaf* terrain_quad_leaf(const PreparedBlock::Impl& b, const JPH::Shape* root, const JPH::SubShapeID& sub) {
    if (b.terrain_paint.empty() || b.terrain_layers.empty()) return &b.terrain_leaf;
    JPH::uint x = 0, y = 0, triangle = 0;
    static_cast<const JPH::HeightFieldShape*>(root)->GetSubShapeCoordinates(sub, x, y, triangle);
    const std::size_t quads = static_cast<std::size_t>(b.terrain_samples) + 2 * b.terrain_apron - 1;
    const std::size_t i = static_cast<std::size_t>(y) * quads + x;
    if (i >= b.terrain_paint.size()) return &b.terrain_leaf;
    const std::uint8_t layer = b.terrain_paint[i];
    return layer < b.terrain_layers.size() && b.terrain_layers[layer].material != 0 ? &b.terrain_layers[layer] : &b.terrain_leaf;
}

// block_leaf with a terrain triangle resolved to its quad's layer.
inline const Leaf* block_leaf_at(const Table& t, const JPH::Shape* root, const JPH::SubShapeID& sub, std::uint64_t& stable_id, std::uint32_t& chunk) {
    const Leaf* l = block_leaf(t, root, sub, stable_id, chunk);
    if (l == nullptr || chunk >= t.blocks.size() || !t.blocks[chunk]) return l;
    const PreparedBlock::Impl& b = *t.blocks[chunk];
    return l == &b.terrain_leaf ? terrain_quad_leaf(b, root, sub) : l;
}

// True for a block's terrain with an apron or holes, whose triangles terrain_discards sorts.
inline bool terrain_filters(const Table& t, const JPH::Shape* root) {
    const std::uint64_t user = root->GetUserData();
    if ((user & kBlockTag) == 0) return false;
    const PreparedBlock::Impl& b = *t.blocks[static_cast<std::uint32_t>(user >> 8)];
    return b.parts[user & 0xFFu].terrain && (b.terrain_apron != 0 || !b.terrain_holes.empty());
}

// True for a triangle of a block's terrain that is no ground: an apron triangle (a neighbour's copy) or one of a cut quad.
inline bool terrain_discards(const Table& t, const JPH::Shape* root, const JPH::SubShapeID& sub) {
    const std::uint64_t user = root->GetUserData();
    if ((user & kBlockTag) == 0) return false;
    const PreparedBlock::Impl& b = *t.blocks[static_cast<std::uint32_t>(user >> 8)];
    if (!b.parts[user & 0xFFu].terrain || (b.terrain_apron == 0 && b.terrain_holes.empty())) return false;
    JPH::uint x = 0, y = 0, triangle = 0;
    static_cast<const JPH::HeightFieldShape*>(root)->GetSubShapeCoordinates(sub, x, y, triangle);
    const JPH::uint a = b.terrain_apron, q = b.terrain_samples - 1;
    if (x < a || y < a || x >= a + q || y >= a + q) return true;
    if (b.terrain_holes.empty()) return false;
    const std::size_t i = static_cast<std::size_t>(y - a) * q + (x - a);
    return ((b.terrain_holes[i >> 3] >> (i & 7u)) & 1u) != 0;
}

// Position (x, z) of the hole ring's (q + 2 r)^2 grid, the tile's quads at r to r + q - 1, as its index among the ring's quads.
inline std::size_t terrain_ring_index(std::int64_t x, std::int64_t z, std::int64_t q) noexcept {
    const std::int64_t r = kTerrainHoleRing, n = q + 2 * r;
    if (z < r) return static_cast<std::size_t>(z * n + x);
    if (z < r + q) return static_cast<std::size_t>(r * n + (z - r) * 2 * r + (x < r ? x : x - q));
    return static_cast<std::size_t>(r * n + q * 2 * r + (z - r - q) * n + x);
}

// True for a triangle of a block's terrain whose quad borders a cut quad, its own or a neighbour tile's: a rim edge beside a cut
// triangle Jolt keeps is inactive.
inline bool terrain_rim(const Table& t, const JPH::Shape* root, const JPH::SubShapeID& sub) {
    const std::uint64_t user = root->GetUserData();
    if ((user & kBlockTag) == 0) return false;
    const PreparedBlock::Impl& b = *t.blocks[static_cast<std::uint32_t>(user >> 8)];
    if (!b.parts[user & 0xFFu].terrain || (b.terrain_holes.empty() && b.terrain_apron_holes.empty())) return false;
    JPH::uint x = 0, y = 0, triangle = 0;
    static_cast<const JPH::HeightFieldShape*>(root)->GetSubShapeCoordinates(sub, x, y, triangle);
    const std::int64_t a = b.terrain_apron, q = b.terrain_samples - 1, qx = static_cast<std::int64_t>(x) - a, qy = static_cast<std::int64_t>(y) - a;
    for (std::int64_t dy = -1; dy <= 1; ++dy)
        for (std::int64_t dx = -1; dx <= 1; ++dx) {
            const std::int64_t nx = qx + dx, ny = qy + dy, r = kTerrainHoleRing;
            if (nx >= 0 && ny >= 0 && nx < q && ny < q) {
                const std::size_t i = static_cast<std::size_t>(ny * q + nx);
                if (!b.terrain_holes.empty() && ((b.terrain_holes[i >> 3] >> (i & 7u)) & 1u) != 0) return true;
            } else if (!b.terrain_apron_holes.empty() && nx >= -r && ny >= -r && nx < q + r && ny < q + r) {
                const std::size_t i = terrain_ring_index(nx + r, ny + r, q);
                if (((b.terrain_apron_holes[i >> 3] >> (i & 7u)) & 1u) != 0) return true;
            }
        }
    return false;
}

// Physics materials (materials.cpp): a collider's or layer's values, asking the binder once for an unbound id; `bound` false then.
MaterialValues resolve_material(std::uint64_t id, bool& bound);
// The step's contact log and kept points (contacts.cpp), after the events of process_contacts.
void log_contacts(Table& t, std::span<const ContactEventWorld> events, std::span<const RawContact> records, std::uint64_t step);

// The collider entity of a sub-shape of an entity's body (0 for a block's), and whether neither of two bodies simulates (world.cpp).
std::uint64_t collider_of(const Table& t, JPH::BodyID body, JPH::SubShapeID sub);
bool asleep(Table& t, JPH::BodyID a, JPH::BodyID b);

Table& table(ecs::World& world JAGE_LIFETIMEBOUND);
Table* find_table(ecs::World& world JAGE_LIFETIMEBOUND);
std::vector<ecs::World*> table_worlds();  // every world with a table but the bakes', by address

// Shapes (shapes.cpp): one collider of a body with the arrays it names.
struct ShapeInput {
    ecs::Entity collider{};
    Collider c{};
    MaterialValues material{};                   // c.material's values as bound now
    JPH::Mat44 local = JPH::Mat44::sIdentity();  // collider entity in the body's space, scale included
    bool has_affine = false;
    bool importing = false;
    Geometry geometry;                           // of a Convex, Mesh, Heightfield or Csg collider (read_source)
    const char* missing = nullptr;               // why it has none to build from; empty: a CSG result the CSG system still builds or reported
};
// All a body's shape and mass are made of: the same recipe gives the same shape in every world and process.
struct ShapeRecipe {
    MotionType motion = MotionType::Static;
    MotionQuality quality = MotionQuality::Discrete;
    float mass = 0, extra_mass = 0;              // the RigidBody's and a CsgBody's
    Vec3 center_of_mass{};
    JPH::Vec3 scale = JPH::Vec3::sOne();         // the body entity's
    bool static_sheared = false, affine_chain = false;
    bool plane_2d = false, one_way = false;      // the Body2D's: held in XY, a platform from above
    JPH::Mat44 linear = JPH::Mat44::sIdentity();  // the body entity's world matrix without its place, for a sheared static
    std::vector<ShapeInput> inputs;              // by collider entity id
};
// The hash of a recipe, the arrays by their ids; a body keeps its shape while it stays the same.
std::uint64_t identity(const ShapeRecipe& recipe);
Geometry geometry_of(ShapeData data);
Geometry geometry_of(std::shared_ptr<const csg::ColliderShapes> collider);
// Whether the arrays are of the kind the collider's shape reads, a heightfield's of its sample count.
bool fits(ShapeKind shape, const Geometry& geometry);
// Sets the collider's geometry or what is missing; `ask` lets the mesh binder bind an unbound mesh.
void read_source(ecs::World& world, const Table& t, ShapeInput& in, bool ask);
// How often what a collider names was bound, changed or given up, in the process: a plan made before that is made again.
std::uint64_t mesh_changes() noexcept;
std::uint64_t material_changes() noexcept;
// Meshes and affine-baked leaves of one block, shared across records with identical shape and linear 3x3.
struct AffineGeometryCache {
    struct Key {
        std::uint64_t mesh = 0;
        bool hull = false;
        float scale[3] = {};
        bool operator<(const Key& o) const {
            if (mesh != o.mesh) return mesh < o.mesh;
            if (hull != o.hull) return hull < o.hull;
            return std::memcmp(scale, o.scale, sizeof scale) < 0;
        }
    };
    struct ShearedKey {
        ShapeKind shape = ShapeKind::Box;
        std::uint64_t mesh = 0;
        float size[3] = {};
        float linear[9] = {};
        bool operator<(const ShearedKey& o) const {
            if (shape != o.shape) return shape < o.shape;
            if (mesh != o.mesh) return mesh < o.mesh;
            if (const int c = std::memcmp(size, o.size, sizeof size); c != 0) return c < 0;
            return std::memcmp(linear, o.linear, sizeof linear) < 0;
        }
    };
    std::map<Key, JPH::RefConst<JPH::Shape>> shapes;
    std::map<ShearedKey, JPH::RefConst<JPH::Shape>> sheared;
    std::map<std::uint64_t, std::pair<std::vector<Vec3>, std::vector<std::uint32_t>>> meshes;
};
float linear_shear(const JPH::Mat44& m) noexcept;
float linear_det(const JPH::Mat44& m) noexcept;
JPH::RefConst<JPH::Shape> build_static_leaf(ShapeKind shape, Vec3 size, std::uint64_t mesh, float density, std::uint64_t user, const JPH::Mat44& m, AffineGeometryCache* cache,
                                            std::string_view owner_name, JPH::Vec3& out_position, JPH::Quat& out_rotation, std::string& error,
                                            std::span<const Vec3> override_pts = {}, std::span<const std::uint32_t> override_idx = {});
JPH::RefConst<JPH::Shape> primitive_shape(const Collider& c, JPH::Vec3 scale, std::string& error, bool sharp = false);  // Box, Sphere, Capsule, Cylinder
JPH::RefConst<JPH::Shape> hull_shape(std::span<const Vec3> points, JPH::Vec3 scale, float density, std::uint64_t user, std::string& error, bool sharp = false);
JPH::RefConst<JPH::Shape> mesh_shape(std::span<const Vec3> points, std::span<const std::uint32_t> indices, JPH::Vec3 scale, std::uint64_t user, std::string& error);
bool bound_geometry(std::uint64_t asset_id, std::vector<Vec3>& points, std::vector<std::uint32_t>& indices);
inline JPH::Vec3 to_jolt(Vec3 v) noexcept { return {v.x, v.y, v.z}; }
inline JPH::Quat to_jolt(Quat q) noexcept { return {q.x, q.y, q.z, q.w}; }
inline Vec3 from_jolt(JPH::Vec3Arg v) noexcept { return {v.GetX(), v.GetY(), v.GetZ()}; }
inline Quat from_jolt(JPH::QuatArg q) noexcept { return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()}; }
inline JPH::RVec3 to_jolt_r(Vec3d v) noexcept { return {v.x, v.y, v.z}; }
inline Vec3d from_jolt_r(JPH::RVec3Arg v) noexcept { return {v.GetX(), v.GetY(), v.GetZ()}; }
inline JPH::Quat to_jolt_d(Quatd q) noexcept {
    const JPH::Quat j(static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w));
    return j.LengthSq() > 1e-12f ? j.Normalized() : JPH::Quat::sIdentity();
}
inline Quatd from_jolt_d(JPH::QuatArg q) noexcept {
    return {static_cast<double>(q.GetX()), static_cast<double>(q.GetY()), static_cast<double>(q.GetZ()), static_cast<double>(q.GetW())};
}

// Converts between the caller's Transform frame (origin-relative when SceneOrigin exists) and Jolt's double world frame.
// A Body2D's body stands in the scene's own axes, those Jolt locks its plane to: its frame is the inactive one.
struct OriginFrame {
    bool active = false;
    bool flat = true;
    scene::WorldSpace space = scene::WorldSpace::Local;  // the world's, with or without an origin
    scene::SceneOrigin origin{};
    core::geo::LocalFrame level{};  // Geodetic: the origin's own, so a point needs no trigonometry
    core::geo::Mat3d ecef_to_local{};
    JPH::Quat local_to_world = JPH::Quat::sIdentity();
    JPH::Quat world_to_local = JPH::Quat::sIdentity();

    OriginFrame() noexcept = default;
    explicit OriginFrame(const ecs::World& world) noexcept;
    explicit OriginFrame(const scene::SceneOrigin& o) noexcept { set(o); }
    OriginFrame(const ecs::World& world, bool plane) noexcept : OriginFrame(plane ? OriginFrame() : OriginFrame(world)) {}
    void set(const scene::SceneOrigin& o) noexcept {
        active = true;
        origin = o;
        space = o.space;
        flat = o.space == scene::WorldSpace::Flat;
        if (!flat) {
            level = core::geo::enu_frame_at(o.ecef);
            ecef_to_local = core::geo::engine_rotation(level);
            world_to_local = to_jolt_d(core::geo::to_quat(ecef_to_local));
            local_to_world = world_to_local.Conjugated();
        }
    }
    [[nodiscard]] bool turned() const noexcept { return active && !flat; }
    [[nodiscard]] bool names_world() const noexcept { return active || space != scene::WorldSpace::Geodetic; }  // a place of the scene has one in the world
    [[nodiscard]] Vec3d place_to_world(const Vec3d& l) const noexcept {
        if (!active) return l;
        return flat ? core::geo::add(origin.ecef, l) : core::geo::from_local(level, l);
    }
    [[nodiscard]] JPH::RVec3 pos_to_world(Vec3 p) const noexcept { return to_jolt_r(place_to_world({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)})); }
    [[nodiscard]] Vec3 pos_to_local(JPH::RVec3Arg p) const noexcept {
        if (!active) return {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
        return pos_to_local(from_jolt_r(p));
    }
    [[nodiscard]] Vec3 pos_to_local(const Vec3d& p) const noexcept {
        if (!active) return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        return flat ? scene::to_local(origin, p) : scene::to_local(level, p);
    }
    [[nodiscard]] JPH::Vec3 dir_to_world(Vec3 d) const noexcept {
        if (!active || flat) return to_jolt(d);
        const Vec3d w = core::geo::mul_transposed(ecef_to_local, {static_cast<double>(d.x), static_cast<double>(d.y), static_cast<double>(d.z)});
        return {static_cast<float>(w.x), static_cast<float>(w.y), static_cast<float>(w.z)};
    }
    [[nodiscard]] Vec3 dir_to_local(JPH::Vec3Arg d) const noexcept {
        if (!active || flat) return from_jolt(d);
        const Vec3d l = core::geo::mul(ecef_to_local, Vec3d{static_cast<double>(d.GetX()), static_cast<double>(d.GetY()), static_cast<double>(d.GetZ())});
        return {static_cast<float>(l.x), static_cast<float>(l.y), static_cast<float>(l.z)};
    }
    [[nodiscard]] Vec3 dir_to_local(Vec3 d) const noexcept { return dir_to_local(to_jolt(d)); }
    [[nodiscard]] JPH::Quat rot_to_world(Quat q) const noexcept {
        const JPH::Quat j = to_jolt(q);
        const JPH::Quat u = j.LengthSq() > 1e-12f ? j.Normalized() : JPH::Quat::sIdentity();
        return !active || flat ? u : (local_to_world * u).Normalized();
    }
    [[nodiscard]] Quat rot_to_local(JPH::QuatArg q) const noexcept {
        return !active || flat ? from_jolt(q) : from_jolt((world_to_local * q).Normalized());
    }
    [[nodiscard]] Hit to_local_hit(const HitWorld& hw) const noexcept {
        Hit h;
        h.entity = hw.entity;
        h.body = hw.body;
        h.distance = static_cast<float>(hw.distance);
        h.point = pos_to_local(hw.point);
        h.normal = dir_to_local(hw.normal);
        h.stable_id = hw.stable_id;
        h.chunk = hw.chunk;
        return h;
    }
};

// The frame of one body: the scene's for a Body2D's, the world's for any other.
inline const OriginFrame& frame_of(const OriginFrame& world, bool plane) noexcept {
    static const OriginFrame scene;
    return plane ? scene : world;
}

// A shape's triangles in the caller's frame (origin-relative when SceneOrigin exists), through its leaves.
void world_triangles(const JPH::Shape& shape, JPH::RVec3 position_com, JPH::Quat rotation, const OriginFrame& frame, std::vector<Vec3>& out);
void decompose_rt(const JPH::Mat44& m, JPH::Vec3& position, JPH::Quat& rotation, JPH::Vec3& scale);  // affine, no shear
JPH::Quat rotation_xy(JPH::QuatArg q);  // the turn about z alone (world.cpp)
// A body entity's pose in the frame of its body and its scale; `of` is the world's frame.
void world_pose(const OriginFrame& of, ecs::World& w, ecs::Entity e, JPH::RVec3& position, JPH::Quat& rotation, JPH::Vec3& scale, bool& parented, bool& has_wp);
// A body's shape from its recipe alone, its centre of mass moved; null with the reason when it cannot be built.
JPH::RefConst<JPH::Shape> build_shape(const ShapeRecipe& recipe, std::string& error, std::string_view owner_name = {});

// A query's direction as a unit vector, up for none; one whose squared length would overflow is scaled first.
inline JPH::Vec3 unit_direction(Vec3 d) noexcept {
    const float most = std::max({std::fabs(d.x), std::fabs(d.y), std::fabs(d.z)});
    return (most < 1e18f ? to_jolt(d) : to_jolt(d) / most).NormalizedOr(JPH::Vec3::sAxisY());
}
// A query shape's rotation as a unit quaternion; false for one without a direction (zeroed, vanishing or not finite): it finds nothing.
inline bool unit_rotation(Quat q, JPH::Quat& out) noexcept {
    const float square = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(square >= FLT_MIN && square <= FLT_MAX)) return false;
    out = to_jolt(q).Normalized();
    return true;
}

// Hits (queries.cpp, shared with body_queries.cpp): by distance then ids, by collider, a block's record or an entity's collider.
bool hit_less(const Hit& a, const Hit& b);
bool hit_world_less(const HitWorld& a, const HitWorld& b);
bool same_collider(const Hit& a, const Hit& b);
bool same_collider_world(const HitWorld& a, const HitWorld& b);
bool collider_less(const Hit& a, const Hit& b);
bool collider_world_less(const HitWorld& a, const HitWorld& b);
bool trigger_leaf(const Table& t, std::uint64_t collider);
HitWorld make_hit_world(const Table& t, const JPH::Body& b, const JPH::SubShapeID& sub, double distance, JPH::RVec3Arg point, JPH::Vec3Arg normal);
// A query's sphere, box or capsule on the stack: Jolt frees no embedded shape, so building one allocates nothing.
class LocalShape {
public:
    explicit LocalShape(const QueryShape& s);
    LocalShape(const LocalShape&) = delete;
    LocalShape& operator=(const LocalShape&) = delete;
    [[nodiscard]] const JPH::Shape& get() const;
private:
    std::variant<std::monostate, JPH::SphereShape, JPH::BoxShape, JPH::CapsuleShape> shape_;
};
// raycast_all and overlap into a vector the caller keeps, so the script batches reuse one per thread.
void raycast_all_into(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, const QueryFilter& filter, std::vector<Hit>& out);
void overlap_into(ecs::World& world, const QueryShape& shape, Vec3 center, const QueryFilter& filter, std::vector<Hit>& out);
// One body's first ray hit and a shape's contacts with the bodies near it, each in a frame at the body's centre of mass (manual 35, "Long queries").
bool ray_body_world(const Table& t, const JPH::Body& b, Vec3d origin, Vec3 direction, double max_distance, bool triggers, HitWorld& hit);
void collide_near_world(const Table& t, const JPH::Shape& shape, JPH::QuatArg rotation, JPH::RVec3Arg center, const JPH::CollideShapeSettings& settings, const QueryFilter& filter,
                        const JPH::BodyFilter& bodyf, bool depth, std::vector<HitWorld>& out);
// closest_points and closest_points_of as the calling thread's list, valid until its next closest-points query.
const std::vector<Hit>& closest_points_list(ecs::World& world, const QueryShape& shape, Vec3 center, float max_distance, const QueryFilter& filter);
const std::vector<Hit>& closest_points_of_list(ecs::World& world, ecs::Entity body, float max_distance, const QueryFilter& filter);
// Jolt's allocations since count_jolt_allocations wrapped its allocator (body_queries.cpp, the allocation test).
std::uint64_t jolt_allocations() noexcept;
void count_jolt_allocations();
// Runs fn once inside the next allocation or release Jolt makes, after count_jolt_allocations: a test's way into the middle of a change. An empty fn takes it back.
void inside_next_jolt_allocation(std::function<void()> fn);

struct MoveResultWorld {
    Vec3d position{};
    bool grounded = false;
    Vec3 ground_normal{0, 1, 0};
    ecs::Entity ground{};
    std::uint64_t ground_stable_id = 0;
    Vec3 ground_velocity{};
    std::uint32_t hits = 0;
    bool stepped = false;
    bool ceiling = false;
    bool pinched = false;
    ecs::Entity pinch_floor{};
    ecs::Entity pinch_body{};
    std::uint64_t pinch_stable_id = 0;
    float pinch_depth = 0;
    std::uint64_t ground_material = 0;
    bool ground_terrain = false;
};
[[nodiscard]] MaterialAt material_of_world(ecs::World& world, const HitWorld& hit);
[[nodiscard]] bool terrain_hit_world(ecs::World& world, const HitWorld& hit);
MoveResultWorld move_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& settings);
MoveResultWorld carry_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& settings);

// Query filters (queries.cpp, shared with the character moves).
// True for a physical bone of the character `caster`, whose animator is `caster` itself or a part below it.
bool own_bone(const ecs::World& w, ecs::Entity body, ecs::Entity caster);
// True for the body `user` names when its entity hangs below `above`; a static block's body never does.
inline bool hangs_below(const ecs::World& w, std::uint64_t user, ecs::Entity above) {
    return above.valid() && (user & kBlockTag) == 0 && ecs::is_descendant(w, ecs::Entity::from_id(user), above);
}
class BodyFilterOf final : public JPH::BodyFilter {
public:
    BodyFilterOf(const ecs::World& w, const QueryFilter& f) : w_(w), f_(f) {}
    bool ShouldCollideLocked(const JPH::Body& b) const override;
private:
    const ecs::World& w_;
    const QueryFilter& f_;
};
class BroadFilterOf final : public JPH::BroadPhaseLayerFilter {
public:
    explicit BroadFilterOf(const QueryFilter& f) : f_(f) {}
    bool ShouldCollide(JPH::BroadPhaseLayer l) const override { return l == kStaticLayer ? f_.statics : (f_.kinematics || f_.dynamics); }
private:
    const QueryFilter& f_;
};
class ObjectFilterOf final : public JPH::ObjectLayerFilter {
public:
    explicit ObjectFilterOf(const QueryFilter& f) : f_(f) {}
    bool ShouldCollide(JPH::ObjectLayer o) const override { return planar(o) == f_.plane_2d && ((f_.layers >> layer_of(o)) & 1u) != 0; }
private:
    const QueryFilter& f_;
};

void ensure_jolt();
// Jolt's assert handler (builds with JPH_ENABLE_ASSERTS): an Error naming expression, message, file and line, then Jolt's breakpoint.
bool jolt_assert_failed(const char* expression, const char* message, const char* file, JPH::uint line);
// Test hook: every Jolt assert compiled in goes to jolt_assert_failed (true in a build without them).
bool jolt_asserts_routed();
void sync_for_restore(ecs::World& world, Table& t);
void ensure_system(Table& t);
void map_static_blocks(Table& t, const OriginFrame& now);  // the resident blocks after the world gained, lost or changed its kind of origin
// Joints (joints.cpp): made, changed and dropped to match the Joint components after the bodies synced; a body's go before it does.
void sync_joints(ecs::World& world, Table& t);
void follow_places(ecs::World& world, Table& t);  // world anchors and follow cameras after a move of the origin no follower mapped (joints.cpp)
using MotorBatch = std::vector<JPH::TwoBodyConstraint*>;
MotorBatch start_motors(ecs::World& world, Table& t);
void stop_motors(Table& t, const MotorBatch& batch);
// The joints' own motors run in the step alone: off between steps, as a snapshot holds them.
void power_joints(Table& t, bool on);
// Takes out the joints whose load of the last collision step was over their breaking load, one JointBreak event each.
void break_joints(ecs::World& world, Table& t, float seconds);
void drop_joints_of(Table& t, std::uint64_t body);
// Snapshots: whether the next sync leaves the joint as it is; the joint of a captured hash with its captured tuning, asleep, null when it
// does not come out; the collision groups of the joints there are.
bool joint_current(ecs::World& world, const Table& t, std::uint64_t id, const JointEntry& entry);
// The joint entity's component and its bodies' scales; false without one.
bool joint_source(ecs::World& world, std::uint64_t id, Joint& joint, JPH::Vec3& scale_a, JPH::Vec3& scale_b);
JPH::TwoBodyConstraint* restore_joint(const OriginFrame& of, Table& t, std::uint64_t id, const Joint& joint, JPH::Vec3 scale_a, JPH::Vec3 scale_b, std::uint64_t hash);
void apply_joint_pairs(ecs::World& world, Table& t);
void drop_all_joints(Table& t);
void drop_joint(Table& t, std::uint64_t joint);
// Test hooks (world.cpp): the id Jolt holds for a body entity's body (index in bits 0 to 22, sequence number from bit 23; 0xFFFFFFFF without a body) and a lower limit of body ids for a world.
std::uint32_t body_id_of(ecs::World& world, ecs::Entity entity);
bool save_body_shape_with_children(ecs::World& world, ecs::Entity entity, std::vector<std::uint8_t>& out);
void limit_body_ids(ecs::World& world, std::uint32_t limit);
// Test hook (blocks.cpp): the id of a resident block's part (the terrain first, then the layer groups); 0xFFFFFFFF without one.
std::uint32_t block_body_id(ecs::World& world, std::uint32_t chunk, std::uint32_t part);
// The fastest a body moves, m/s; a carrier that moved further in a step was put there.
inline constexpr float kMaxLinearVelocity = 1000;
// The motor's carry (manual 35, "Characters"): a move without the push-out that passes through what the capsule starts inside of.
MoveResult carry(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& settings);
// The bodies that are no wall to a character's motor (manual 35, "Light bodies"): dynamic, lighter than it and in its capsule already.
struct LightBodies {
    float mass = 0;            // kg, the character's
    std::uint64_t ground = 0;  // the body it stands on or left, a wall whatever it weighs
    float floor = 1;           // from this rise of the contact's normal on the body is a floor, and a wall too
    bool met = false;          // a sweep began inside one
};
// The motor's move and probe for the nearest walkable face, past light bodies they begin inside of.
MoveResult motor_move(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& settings, LightBodies& light);
MoveResultWorld motor_move_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& settings, LightBodies& light);
bool motor_ground(ecs::World& world, const QueryShape& shape, Vec3 origin, float max_distance, Hit& hit, const QueryFilter& filter, LightBodies& light);
bool motor_ground_world(ecs::World& world, const QueryShape& shape, Vec3d origin, double max_distance, HitWorld& hit, const QueryFilter& filter, LightBodies& light);
// Pushes the light bodies in the capsule out with the next physics step; the character's own share of the way, once per physics step.
[[nodiscard]] Vec3 push_light(ecs::World& world, ecs::Entity character, Vec3 position, Vec3 velocity, const MoveSettings& settings, const LightBodies& light);
[[nodiscard]] Vec3 push_light_world(ecs::World& world, ecs::Entity character, Vec3d position, Vec3 velocity, const MoveSettings& settings, const LightBodies& light);
// In the step after a game's write of the body's pose: true, and in `at` where `local` lay in the world before it. A kinematic body has gone there with a velocity and is never one.
[[nodiscard]] bool put_elsewhere(ecs::World& world, ecs::Entity body, Vec3 local, Vec3& at);
[[nodiscard]] bool put_elsewhere_world(ecs::World& world, ecs::Entity body, Vec3 local, Vec3d& at);
// What a move at `position` starts inside of (a cast at fraction 0), as the move finds it: depth 0 or more, the outward normal; false: nothing.
bool start_contact(ecs::World& world, Vec3 position, const MoveSettings& settings, float& depth, Vec3& normal);
// A move's slide cast from `position` along `displacement`, as a move that starts outside every collider casts: the first hit within its length and the skin.
bool slide_cast(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& settings, Hit& hit);

}  // namespace jage::physics::detail
