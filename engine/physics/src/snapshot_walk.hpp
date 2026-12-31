#pragma once
// The physics section's reader as tests and fuzz seeds see it (manual 35, "Snapshots"): the verdict and where each record lies.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"

namespace jage::physics::detail {

enum class SectionVerdict : std::uint8_t {
    Sound,       // restore it
    ColdValues,  // structurally sound, a value is outside the limits: restore the world, physics cold
    Malformed,   // refuse the snapshot
};

// Records of the table, by offset from each list's count: a slot is entity then index, a joint entity, hash, kind.
inline constexpr std::size_t kSlotBytes = 12, kSlotIndexAt = 8, kJointRecordBytes = 17, kResidentBytes = 4;
// Positions, force application points and contacts occupy three doubles.
inline constexpr std::size_t kTableBodyBytes = 114, kTableSeenPositionAt = 22, kTableWorldRotationAt = 98, kEventPointAt = 17, kForceValueAt = 10, kHistoryPositionAt = 8, kHistoryLayerAt = 48, kHistoryRecordBytes = 54;
inline constexpr std::size_t kPairCountBytes = 29, kPairCountAt = 16;
// Shape data: entity, geometry; a body its components no longer describe: body, recipe; a pose of a shape its body no longer has: record,
// entity, position, rotation, recipe. A geometry is 1 and up, a body and a record their place in the lists above.
inline constexpr std::size_t kShapeDataBytes = 12, kLeavingBytes = 8, kRetiredPoseBytes = 4 + 8 + 24 + 16 + 4, kRetiredPositionAt = 12;
// A recipe of one collider and no shear with its mass's place; a geometry's first point behind its kind and count; a carried joint's kind and first anchor.
inline constexpr std::size_t kPlainRecipeBytes = 40 + 149, kRecipeMassAt = 2, kGeometryPointAt = 1 + 4, kCarriedKindAt = 4, kCarriedAnchorAt = 23;
extern const std::uint32_t kBodyIdBroadPhaseBit;
// Jolt's saved body (double precision), by offset from its BodyID: active flag, double position, rotation; a moving body's velocities, sleep offset and sleep flag last.
inline constexpr std::size_t kBodyActiveAt = 4, kBodyPositionAt = 5, kBodyRotationAt = 29, kBodyLinearAt = 45, kBodyAngularAt = 57, kBodyAllowSleepingAt = 169;

// Jolt's saved constraint of each joint kind in JointKind's order, from the start of its record behind its index: the enabled flag,
// the accumulated impulses up to the first motor state or the direction, the motor states and targets, a target rotation last.
struct ConstraintLayout {
    std::size_t bytes = 0;
    std::uint8_t motors = 0;
    std::size_t motor_at[2] = {};
    std::size_t targets_at = 0, targets = 0;  // the motor's target velocity and angle floats
    bool orientation = false;
    std::size_t direction_at = 0;  // a unit vector last: the direction between a Distance's points
};
inline constexpr ConstraintLayout kConstraintLayouts[6] = {
    {25, 0, {0, 0}, 0, 0, false, 0},
    {13, 0, {0, 0}, 0, 0, false, 0},
    {41, 1, {29, 0}, 33, 2, false, 0},
    {73, 2, {37, 41}, 45, 3, true, 0},
    {41, 1, {29, 0}, 33, 2, false, 0},
    {17, 0, {0, 0}, 0, 0, false, 5},
};
inline constexpr std::size_t kConstraintEnabledAt = 0;

// Jolt's saved contact cache, by offset from a pair's key: the key (two BodyIDs), the deltas, the manifold count; a manifold's key
// (BodyID, sub-shape, BodyID, sub-shape), its point count, normal, friction impulses, then its points of position 1, 2 and impulse.
inline constexpr std::size_t kPairBytes = 8 + 24, kManifoldKeyBytes = 16, kManifoldPointsAt = 16, kManifoldNormalAt = 18, kManifoldBytes = 18 + 24, kPointBytes = 28;
// Where the walker found each record, for tests and fuzz seeds that damage one field.
struct WalkedBody {
    std::uint64_t entity = 0;  // the body table's entity of this id
    std::uint32_t id = 0;
    std::size_t at = 0;  // offset of the record in the section (its BodyID)
    bool moving = false;  // the record carries motion properties
    std::uint8_t active = 0, allow_sleeping = 0;
    double position[3] = {};
    float rotation[4] = {}, linear[3] = {}, angular[3] = {};
};
struct WalkedConstraint {
    std::uint32_t index = 0;
    std::size_t at = 0;  // offset of the record in the section (its index)
    std::uint8_t kind = 0, enabled = 0;
    std::int32_t motor[2] = {};  // Hinge and Slider: [0]; SwingTwist: swing, twist
    float targets[3] = {}, target_rotation[4] = {};  // Hinge: velocity, angle; Slider: velocity, position; SwingTwist: velocity and rotation
};
struct WalkedManifold {
    std::size_t at = 0;  // offset of its key in the section
    std::uint32_t pair = 0;  // its pair's place in `pairs`
    std::uint16_t points = 0;
};
struct WalkedSection {
    std::size_t next_slot_at = 0, slots_at = 0, free_slots_at = 0, table_bodies_at = 0, joints_at = 0, resident_at = 0, pair_counts_at = 0, events_at = 0, forces_at = 0, history_at = 0;  // offsets of each list's count
    std::size_t geometry_at = 0, shape_data_at = 0, recipes_at = 0, leaving_at = 0, carried_joints_at = 0, rebuilt_at = 0, retired_at = 0;
    std::size_t bodies_at = 0, contacts_at = 0, constraints_at = 0, ccd_at = 0;  // offsets of Jolt's parts (their length before them) and of the CCD keys' count
    std::vector<WalkedBody> bodies;
    std::vector<WalkedConstraint> constraints;
    std::vector<std::size_t> pairs;  // offset of each contact pair's key
    std::vector<WalkedManifold> manifolds;
};

// The verdict of the restore on a section of this build's version; `out` may be null.
[[nodiscard]] SectionVerdict walk_section(std::span<const std::uint8_t> section, WalkedSection* out, std::string& why);

// The engine's joints hold their motors off between steps: the layout test sets one and gets back what Jolt holds after it.
struct JointMotor {
    std::int32_t state = 0, second_state = 0;  // Hinge and Slider: state; SwingTwist: swing, twist
    float velocity[3] = {}, angle = 0, rotation[4] = {0, 0, 0, 1};
};
bool set_joint_motor(ecs::World& world, ecs::Entity joint, JointMotor& motor);
// Whether the contact listener finds a static block's record for this sub-shape of the body with this id; false for an entity's body.
[[nodiscard]] bool block_leaf_found(ecs::World& world, std::uint32_t body_id, std::uint32_t sub_shape);

}  // namespace jage::physics::detail
