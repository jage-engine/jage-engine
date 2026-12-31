#pragma once
#include <cstdint>
#include <string_view>

#include "jage/core/loop_time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The animation components (manual chapter 32): tier A control state lives here, is hashed and replicates where declared.
namespace jage::animation {

struct AnimGraphAssetTag { static constexpr std::string_view name = "anim_graph"; };      // a .animgraph.json document
struct AvatarAssetTag { static constexpr std::string_view name = "avatar"; };             // a .avatar.json document
struct ClipAssetTag { static constexpr std::string_view name = "clip"; };                 // a model's clip:<name> or a .clip.json
struct PartCatalogAssetTag { static constexpr std::string_view name = "part_catalog"; };  // a .parts.json document
struct PoseDatabaseAssetTag { static constexpr std::string_view name = "pose_database"; };  // a .posedb.json document

// What an animator still does while no camera sees it, and the clock it follows.
enum class AnimatorCulling : std::uint8_t { AlwaysAnimate = 0, CullUpdateTransforms = 1, CullCompletely = 2 };
enum class AnimatorUpdate : std::uint8_t { Normal = 0, Fixed = 1, UnscaledTime = 2 };
// Who moves the entity by the root motion: the animator (Apply), or a controller reading RootMotion (Unity's OnAnimatorMove).
enum class RootMotionMode : std::uint8_t { Apply = 0, Expose = 1 };

// An animated character: its graph, its avatar and how it runs.
struct Animator {
    schema::AssetRef<AnimGraphAssetTag> graph{};
    schema::AssetRef<AvatarAssetTag> avatar{};
    bool enabled = true;                 // off: tier A stands still and the bones keep what code sets
    bool apply_root_motion = false;      // the states' root motion moves the entity (or feeds its character controller)
    AnimatorCulling culling_mode = AnimatorCulling::AlwaysAnimate;
    AnimatorUpdate update_mode = AnimatorUpdate::Normal;
    float speed = 1;
    bool keep_state_on_disable = false;
    bool fire_events = true;             // the clips' events land in AnimationEvents
    RootMotionMode root_motion_mode = RootMotionMode::Apply;
};

struct AnimationBudget {
    std::uint32_t frame_us = 2000;
    schema::EntityRef local_player{}, camera_target{};
    float full_distance = 25, far_distance = 60;
    float full_height = 0.15f, far_height = 0.025f;
};

struct AnimationLodTier {
    std::uint32_t period = 1;
    std::uint32_t layers = 0;
    std::uint32_t influences = 0;
    bool modifiers = true;
};

struct AnimationLod {
    schema::Vec3 center{0, 1, 0};
    float radius = 1;
    float priority = 1;
    std::uint32_t cost_us = 0;
    AnimationLodTier close{};
    AnimationLodTier medium{2, 2, 4, false};
    AnimationLodTier distant{4, 1, 2, false};
};

// A normalised time held exactly (`jage/core/loop_time.hpp`, registered by the schema).
using LoopTime = core::LoopTime;

// One layer's place in its state machine (tier A).
struct AnimatorLayerState {
    std::int16_t state = -1;             // the current state, -1 before the first update
    std::int16_t next = -1;              // the transition's destination, -1 outside a transition
    std::int16_t transition = -1;        // the transition taken: index in the source state's list, or 1000 + index of an any-state one
    std::int16_t frozen = -1;            // an interrupted transition's source, blended out over `frozen_weight`
    std::int16_t frozen_next = -1;
    std::uint16_t entries = 0;           // a state entered, also the same one again, counts one on
    std::uint16_t noted = 0;             // the entries the states' parts have seen, in a graph with parts
    std::uint64_t loops = 0;             // completed loops of the current state
    LoopTime time{};                     // normalised time of the current state
    LoopTime next_time{};                // normalised time of the destination
    float progress = 0;                  // the transition's share done, 0..1
    float duration = 0;                  // the transition's length in seconds
    LoopTime frozen_time{}, frozen_next_time{};
    float frozen_blend = 0, frozen_weight = 0;
    LoopTime previous_time{}, previous_next_time{};  // the tick before: the render alpha interpolates
    float previous_progress = 0;
    float weight = 1;                    // the layer's weight; its sign bit: the layer is off (animator.hpp, layer_on)
};

// The animator's parameters and layers (tier A), sized from the graph at the first update.
struct AnimatorState {
    std::uint64_t graph = 0;             // the graph these values belong to
    schema::Buffer<float, 16> parameters;
    schema::Buffer<AnimatorLayerState, 4> layers;
    std::uint32_t tick = 0;
};

struct ShapeWeight { schema::StringId name{}; float weight = 0; };
struct ShapeDriver {
    schema::StringId name{}, bone{};
    float start = 0, end = 90;
};
struct BlendShapes {
    schema::Buffer<ShapeWeight> weights;
    schema::Buffer<ShapeWeight> animated;
    schema::Buffer<ShapeDriver> drivers;
    schema::AssetRef<ClipAssetTag> lip_track{};
    schema::EntityRef voice{};
};

// The root motion of the last tick in the entity's frame (tier A): what a character controller sweeps.
struct RootMotion {
    schema::Vec3 delta_position{};
    schema::Quat delta_rotation{};
};

// What a record tells of: a moment (a clip's marker, a foot that comes down), or that a part of a movement modifier or a state began or ended.
enum class AnimationEventKind : std::uint8_t { Moment = 0, Start = 1, End = 2 };
// An event of the last tick, for gameplay and scripts.
struct AnimationEventRecord {
    schema::StringId name{};
    float float_value = 0;
    std::int32_t int_value = 0;
    schema::StringId string_value{};
    std::uint16_t layer = 0;
    std::int16_t state = -1;
    float time = 0;                      // the clip time it sits at
    float weight = 1;                    // the clip's share when it fired (Unity's animatorClipInfo.weight)
    AnimationEventKind kind = AnimationEventKind::Moment;
};
struct AnimationEvents {
    schema::Buffer<AnimationEventRecord, 4> events;
    std::uint32_t tick = 0;
};

// Pose modifiers (tier C, presentation): IK goals, look-at, foot placement, locomotion warps, spring chains and constraints.
struct TwoBoneIk {
    schema::StringId tip{};              // the end bone (a hand or a foot); its parent and grandparent bend
    schema::EntityRef target{};          // an entity to reach, or `position` in the character's frame when none
    schema::Vec3 position{};
    schema::Quat rotation{};
    bool match_rotation = false;
    schema::Vec3 pole{0, 0, 1};          // the bend direction in the character's frame
    float weight = 1;
};
struct IkGoals { schema::Buffer<TwoBoneIk, 4> goals; };
// The elbows and knees take a goal their limb bends towards; its hand or foot stays where it is.
enum class IkSlot : std::uint8_t { LeftHand, RightHand, LeftFoot, RightFoot, Hips, Head, LeftElbow, RightElbow, LeftKnee, RightKnee };
struct IkEffector {
    IkSlot slot = IkSlot::LeftHand;
    bool active = true;
    schema::EntityRef target{};
    schema::StringId socket{};
    schema::Vec3 position{};
    schema::Quat rotation{};
    float position_weight = 1, rotation_weight = 0;
    float blend_in = 0, blend_out = 0;
};
struct IkJoint {
    schema::StringId slot{};
    float max_angle = 180, stiffness = 0;
};
struct FullBodyIk {
    bool enabled = true;
    float max_shift = 0.25f;
    std::uint8_t iterations = 6;
    schema::Buffer<IkEffector, 2> effectors;
    schema::Buffer<IkJoint, 4> joints;
};
// Chains of any length, solved after foot placement and before FullBodyIk: tails, necks, tentacles, more arms, aimed weapons.
enum class ChainSolver : std::uint8_t { Fabrik = 0, Ccd = 1, Aim = 2 };
struct IkChain {
    ChainSolver solver = ChainSolver::Fabrik;
    schema::StringId root{}, tip{};      // the first and the last bone; every bone between them turns
    schema::EntityRef target{};          // an entity or an animator to reach, none: `position` in the world
    schema::StringId socket{};           // a bone of the target animator
    schema::Vec3 position{};             // metres in the target's frame, or in the world
    schema::Quat rotation{};
    float weight = 1, rotation_weight = 0;
    schema::Vec3 pole{};                 // in the character's frame: where a straight chain bends, or where Aim turns `up_axis`
    schema::Vec3 aim_axis{0, 0, 1};      // Aim: the tip's axis that points at the target
    schema::Vec3 up_axis{0, 1, 0};
    std::uint8_t iterations = 16;
};
struct IkChains { bool enabled = true; schema::Buffer<IkChain, 2> chains; };
// How far a joint may turn from its rest: a cone (`swing`) about `axis` and the twist about it; a swing of 0 makes a hinge.
struct RotationLimit {
    schema::StringId bone{};
    schema::Vec3 axis{0, 1, 0};          // in the bone's frame
    float swing = 180;
    float twist_min = -180, twist_max = 180;
};
struct RotationLimits { bool enabled = true; schema::Buffer<RotationLimit, 4> joints; };
// Moves, turns and scales bones before every other modifier; children follow a scale by their place and keep their size.
struct BoneSpace {
    schema::StringId bone{};
    schema::Vec3 offset{};               // metres in the parent's frame
    schema::Quat rotation{};
    schema::Vec3 scale{1, 1, 1};
    bool scale_children = false;
};
struct BoneSpaceAdjuster { bool enabled = true; float weight = 1; schema::Buffer<BoneSpace, 4> bones; };
// The avatar's twist bones take their share of the roll a solver gave the hand or the foot; a character without this component has it on.
struct TwistBones { bool enabled = true; };
// Where a character takes hold of this entity and how long that takes (manual chapter 32, "Interactions").
struct InteractionTarget {
    IkSlot slot = IkSlot::RightHand;     // what reaches for it unless the start names another
    schema::Vec3 position{};             // the grip in this entity's frame
    schema::Quat rotation{};
    float position_weight = 1, rotation_weight = 1;
    float reach = 0.3f;                  // seconds to the touch
    float hold = 0;                      // seconds held; 0: until it is stopped
    float release = 0.3f;
    schema::StringId on_touch{}, on_release{};  // events the character's AnimationEvents take
    schema::Vec3 bend_position{};        // what the elbow or knee of that hand or foot bends towards, in this entity's frame
    float bend_weight = 0;
};
enum class InteractionPhase : std::uint8_t { Reach = 0, Hold = 1, Release = 2 };
struct Interaction {
    schema::EntityRef target{};          // the entity with the InteractionTarget
    IkSlot slot = IkSlot::RightHand;
    bool paused = false;
    bool stopped = false;                // set to let go; the tick removes the entry when the release ends
    InteractionPhase phase = InteractionPhase::Reach;
    double time = 0;                     // seconds in the phase
    float weight = 0, previous_weight = 0;
    float from = 0;                      // the weight the release began at
    float release = 0;                   // seconds the release takes, kept when the target goes
};
struct Interactions { schema::Buffer<Interaction, 2> active; };
// A held finger pose per hand (tier C, after FullBodyIk): a hand clip at a time, weighted by the IK grip's fade when it follows it.
enum class Hand : std::uint8_t { Left, Right };
struct HandGrip {
    Hand hand = Hand::Left;
    schema::AssetRef<ClipAssetTag> clip{};
    float time = 0;                      // seconds into the clip
    float weight = 1;
    bool follow_ik = true;               // the weight times the FullBodyIk effector's fade on that hand
};
struct HandPose {
    bool enabled = true;
    schema::Buffer<HandGrip, 2> hands;
};
struct LookAt {
    schema::EntityRef target{};
    schema::Vec3 position{};             // in world space when no target
    float weight = 1;
    float body_weight = 0.2f, head_weight = 1, eyes_weight = 0.5f;
    float clamp_degrees = 70;
};
struct GroundLeg {
    schema::StringId foot{};
    schema::StringId root{};             // the leg's first bone when it has more than two; none: the foot's parent and grandparent bend
};
struct FootPlacement {
    bool enabled = true;
    float probe_height = 0.5f;           // above the foot the probe starts
    float probe_depth = 0.6f;            // below the standing foot it searches
    float max_step = 0.4f;               // the hips drop at most this far
    float foot_height = 0.08f;           // the ankle above the character's base in the avatar's rest pose
    std::uint32_t layers = 0xFFFFFFFFu;
    schema::StringId body{};             // the bone the legs hang from; none: the avatar's hips
    float body_tilt = 0;                 // the share of the ground's slope the body leans with
    float max_tilt = 30;                 // degrees
    float settle = 0;                    // seconds the body's drop and lean take to follow the ground; 0: at once
    schema::Buffer<GroundLeg, 4> legs{}; // none: the avatar's two feet
};
// The controller supplies world velocity to distance matching and locomotion warps.
struct CapsuleMotion {
    schema::Vec3 velocity{};             // the capsule's velocity in world space, metres per second
    schema::Vec3 animation_velocity{};   // what the playing clips travel per second in the character's frame; zero: their motion tables
    float turn = 0;                      // degrees the drawn body stands turned from the entity's facing after this tick
    float previous_turn = 0;             // and after the one before
};
struct DistanceMatch {
    bool enabled = true;
    float braking = 8;
    float start_distance = 0;
    schema::Vec3 turn_acceleration{};
    float ground_height = 0;             // height of the capsule origin above touchdown in metres
    float gravity = 9.81f;
    bool use_distance = false;
    float distance = 0;
    std::int32_t state = -1;
    schema::Vec3d point{};               // predicted marker in world coordinates, as WorldPosition.ecef
    float seconds = 0;
    float metres = 0;
    bool leaving = false;
    schema::Vec3d previous_position{};   // last position in world coordinates for outgoing pivot travel
    float sample_time = 0;
    schema::Vec3 clip_velocity{};
    schema::Vec3 planar_velocity{};
};
struct StrideWarp {
    bool enabled = true;
    float min_ratio = 0.5f;              // the shortest stride against the clip's
    float max_ratio = 1.5f;              // the longest
    float max_pelvis_drop = 0.15f;       // metres the hips sink at most as the stride lengthens
    float rate = 2;                      // the ratio's change per second; 0: at once
    float weight = 1;
};
struct OrientationWarp {
    bool enabled = true;
    float max_degrees = 90;              // the largest turn of the lower body from the clip's direction
    float spine_counter = 1;             // the share of the turn the spine takes back: 1 keeps the chest on the facing
    float rate = 360;                    // degrees per second the turn follows a new direction; 0: at once
    float weight = 1;
};
// Where a foot's contact comes from: the contact fields (a clip's property curves or code), or the clips' markers.
enum class FootContactSource : std::uint8_t { Curves = 0, Markers = 1 };
struct FootLock {
    bool enabled = true;
    FootContactSource source = FootContactSource::Curves;
    float left_contact = 0;              // above 0.5 the left foot is planted
    float right_contact = 0;
    float blend_in = 0;                  // seconds the lock takes to hold fully after the plant
    float blend_out = 0.15f;             // seconds the foot takes back to the animation after the lift
    float max_distance = 0.35f;          // metres the animated foot may leave the lock before it breaks
    float max_turn = 60;                 // degrees the animated foot may turn about the vertical before it breaks
    float step_distance = 0.1f;          // metres a stand may leave a foot behind before that foot steps after it; 0: never
    float step_turn = 35;                // degrees, as step_distance; 0: never
    float step_seconds = 0.25f;          // what such a step takes
    float step_height = 0.06f;           // metres it lifts the foot
    float release_height = 0;            // metres a released foot is lifted on its way back to a clip place farther off than step_distance; 0: it stays as low as the clip has it
};
// Motion warping (manual chapter 32, "Motion warping"): what a clip's warp window did with its target, written by the tick.
enum class WarpResult : std::uint8_t { None = 0, Warping = 1, Landed = 2, Interrupted = 3, RefusedScale = 4, RefusedOffset = 5, RefusedTurn = 6 };
// A target gameplay sets for the warp windows that name it; the fields from `result` on are the tick's.
struct WarpTarget {
    schema::StringId name{};             // the target a clip's warp window names
    schema::Vec3d position{};            // where the root lands at the window's end: as a WorldPosition, under a parent in its space
    schema::Quatd rotation{};            // the facing there (its turn about the vertical)
    bool active = true;                  // off: windows naming it play their root motion unwarped
    WarpResult result = WarpResult::None;
    std::uint8_t axis = 0;               // a refused scale or offset: 0 x, 1 y, 2 z
    std::int16_t clip = -1;              // the clip of the animator's definition and its window that took the target
    std::int16_t window = -1;
    float asked = 0;                     // a refusal: the scale, metres or degrees the target needed
    float start = 0;                     // the clip time warping began
    float reached = 0;                   // the clip time the warp has reached
    schema::Vec3 scale{1, 1, 1};         // per axis of the character's frame where warping began
    schema::Vec3 offset{};               // metres along the axes the clip barely travels along
    float turn = 0;                      // radians added to the clip's own turn over the window
};
struct MotionWarp {
    bool enabled = true;
    schema::EntityRef mover{};           // the entity the root motion moves (the capsule); none: the animator's own
    schema::Buffer<WarpTarget, 4> targets;
};
struct SpringChain {
    schema::StringId root{};             // the first bone of the chain; every descendant follows
    float stiffness = 0.6f;              // the pull back to the animated pose per step
    float damping = 0.2f;
    float gravity = 0.0f;                // metres per second squared along -y
    float drag = 0.05f;
    float radius = 0.03f;                // the chain's thickness against the colliders
    float max_angle = 75;                // degrees from the animated pose
};
struct SpringChains { schema::Buffer<SpringChain, 4> chains; };
struct SpringCollider {
    schema::StringId bone{};             // the bone it rides on
    schema::Vec3 offset{};               // a capsule from offset to offset_end in the bone's frame
    schema::Vec3 offset_end{};
    float radius = 0.08f;
};
struct SpringColliders { schema::Buffer<SpringCollider, 4> colliders; };
enum class ConstraintKind : std::uint8_t { Position = 0, Rotation = 1, Aim = 2, Parent = 3, Scale = 4, LookAt = 5 };
// Where an aim or look-at takes its up direction from (Unity's AimConstraint.WorldUpType, other order).
enum class ConstraintUp : std::uint8_t { Vector = 0, Object = 1, ObjectRotation = 2, None = 3 };
// One source of a constraint; the offsets place the entity in this source's frame (a parent constraint's).
struct ConstraintSource {
    schema::EntityRef entity{};
    float weight = 1;
    schema::Vec3 position_offset{};
    schema::Quat rotation_offset{};
};
// Places its entity from its sources after the poses and before rendering (manual chapter 32, "Transform constraints").
struct TransformConstraint {
    ConstraintKind kind = ConstraintKind::Rotation;
    schema::Buffer<ConstraintSource, 4> sources;
    float weight = 1;
    bool active = true;
    schema::Vec3 position_offset{};      // Position: added to the blended sources' position
    schema::Quat rotation_offset{};      // Rotation, Aim, LookAt: applied after the blended rotation
    schema::Vec3 aim_axis{0, 0, 1};      // Aim: the entity's axis that points at the sources
    schema::Vec3 up_axis{0, 1, 0};
    ConstraintUp up = ConstraintUp::Vector;
    schema::Vec3 world_up{0, 1, 0};
    schema::EntityRef up_object{};
    float roll = 0;                      // degrees about the aim axis
    std::uint8_t axes = 7;               // translation and scale: bit 0 x, 1 y, 2 z
    std::uint8_t rotation_axes = 7;      // rotation: bit 0 x, 1 y, 2 z of the z-x-y Euler angles
};

// Part composition: a shared skeleton dressed from a catalog (replicated, so every client assembles the same character).
struct Appearance {
    schema::AssetRef<PartCatalogAssetTag> catalog{};
    schema::Buffer<schema::StringId, 8> parts;  // part ids from the catalog, applied in order
    std::uint32_t revision = 0;
    std::uint32_t applied = 0;           // revision + 1 once the part entities follow it (the tick dresses)
};

// A body driving a named bone of the presented pose, in the opposite direction to an attachment.
struct RagdollBone {
    schema::EntityRef character{};
    schema::StringId bone{};
};

struct PhysicalAnimation {
    schema::StringId face_up{}, face_down{}, pelvis{};
    schema::Vec3 pelvis_forward{0, 0, 1};
    float blend_seconds = 1;
    schema::Vec3 pelvis_up{0, 1, 0};
    float rest_linear = 0.06f;
    float rest_angular = 0.2f;
    float rest_seconds = 0.2f;
    float ground_distance = 3;
    bool limp = false;
    bool get_up = false;
    bool rising = false;
    bool supine = false;
    std::uint32_t rise_serial = 0;
    std::uint32_t applied_serial = 0;
    bool resume_matcher = false;
    std::uint32_t rest_ticks = 0;
    std::uint32_t rise_ticks = 0;
    float step_angle = 0;                // degrees: a hit that tips a standing character no further is caught with a step; 0: none
    float brace = 0;                     // how hard a falling body protects itself, 0: not at all
    float lean = 0;                      // degrees the last hit tips it
    schema::Vec3 push{};                 // metres that hit still moves it, on the world's plane
    schema::Vec3 fall{};                 // the way it falls, on the world's plane
    std::uint32_t fall_ticks = 0;
    std::uint32_t touch_ticks = 0;       // since the trunk met the ground
};

struct RagdollDrive {
    schema::StringId group{};
    float strength = 12;
    float damping = 1;
    float max_force = 5000;
    float weight = 0;
    float recovery = 0.4f;
    std::uint32_t hit_tick = 0;
    float blend = 0;
    bool powered = false;
    bool sampled = false;
};

// A bone entity of a socket: the entity follows a bone of the character's pose (a sword in the hand), set in presentation.
struct Attachment {
    schema::EntityRef character{};       // the entity with the Animator
    schema::StringId bone{};
    schema::Vec3 position{};
    schema::Quat rotation{};
};

// The crowd path (pack-crowd's native form): characters beyond the full-evaluation budget share skinned prototypes by phase.
// The entity carries the SkinnedMesh and MeshRenderer itself; members of one clip, avatar and phase bucket share one skinning.
struct CrowdMember {
    schema::AssetRef<ClipAssetTag> clip{};
    schema::AssetRef<AvatarAssetTag> avatar{};  // the skeleton the clip plays on (the mesh's joints by name)
    std::uint64_t phase = 0;             // the fraction of the clip in 2^-64, advanced on the fixed step (tier A)
    float speed = 1;
};

// One desired future trajectory sample in character-local XZ space for motion matching.
struct TrajectoryPoint {
    float time = 0;                      // future horizon in seconds
    schema::Vec2 position{};             // local XZ offset in metres
    float facing_deg = 0;                // local facing offset in degrees about +Y
};

// Motion matching driver (tier A control inputs): replaces layer 0 with pose search when enabled.
struct MotionMatcher {
    schema::AssetRef<PoseDatabaseAssetTag> database{};
    bool enabled = true;
    float blend_seconds = 0.20f;         // inertialization half-life duration in seconds
    float search_interval = 0.05f;       // minimum seconds between periodic searches
    float continuing_bias = 0.15f;       // cost discount for staying on the active clip
    float trajectory_weight = 1.0f;      // multiplier on future trajectory channels
    float pose_weight = 1.0f;            // multiplier on current pose channels
    std::uint32_t tag_mask = 0xFFFFFFFFu;
    std::uint32_t playing_tags = 0;      // the take that plays also goes on by these, which choose none anew
    std::uint32_t kind_tags = 0;         // tags that name a kind of row: it needs its kind and one of its other tags in tag_mask
    bool kinds_only = false;             // while a kind is asked for, rows of none are out
    bool from_start = false;             // a row of the asked kind is entered at its start
    float asked_turn = 0;                // degrees a row of the asked kind turns in all, 0: the path and the pose choose
    schema::Buffer<TrajectoryPoint, 4> trajectory;
};

// Motion matching predicted state (tier A): selected clip, monotonic exact phase and inertialization counter.
struct MotionMatchState {
    std::uint64_t database = 0;
    std::int32_t clip_index = -1;
    LoopTime clip_time{};
    std::int32_t previous_clip_index = -1;
    LoopTime previous_clip_time{};
    std::uint32_t jump_serial = 0;
    float last_cost = 0;
    float search_cooldown = 0;
    std::uint32_t last_tag_mask = 0xFFFFFFFFu;
    std::uint8_t foot_contacts = 0;      // bit 0: left planted, bit 1: right planted
    bool active = false;
};

// Marks a figure whose last seconds the editor keeps while the game plays in it (manual chapter 32, "Rewind"); a built game does nothing with it.
struct AnimationWatch {
    bool enabled = true;
    float seconds = 30;
};

void link_animation_components() noexcept;

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationBudget, "AnimationBudget");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationWatch, "AnimationWatch");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationLodTier, "AnimationLodTier");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationLod, "AnimationLod");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Animator, "Animator");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimatorLayerState, "AnimatorLayerState");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimatorState, "AnimatorState");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::ShapeWeight, "ShapeWeight");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::ShapeDriver, "ShapeDriver");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::BlendShapes, "BlendShapes");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::RootMotion, "RootMotion");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationEventRecord, "AnimationEventRecord");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::AnimationEvents, "AnimationEvents");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TwoBoneIk, "TwoBoneIk");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::IkGoals, "IkGoals");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::IkEffector, "IkEffector");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::IkJoint, "IkJoint");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::FullBodyIk, "FullBodyIk");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::IkChain, "IkChain");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::IkChains, "IkChains");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::RotationLimit, "RotationLimit");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::RotationLimits, "RotationLimits");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::BoneSpace, "BoneSpace");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::BoneSpaceAdjuster, "BoneSpaceAdjuster");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TwistBones, "TwistBones");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::InteractionTarget, "InteractionTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Interaction, "Interaction");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Interactions, "Interactions");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::HandGrip, "HandGrip");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::HandPose, "HandPose");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::LookAt, "LookAt");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::GroundLeg, "GroundLeg");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::FootPlacement, "FootPlacement");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::CapsuleMotion, "CapsuleMotion");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::DistanceMatch, "DistanceMatch");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::StrideWarp, "StrideWarp");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::OrientationWarp, "OrientationWarp");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::FootLock, "FootLock");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::WarpTarget, "WarpTarget");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MotionWarp, "MotionWarp");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::SpringChain, "SpringChain");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::SpringChains, "SpringChains");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::SpringCollider, "SpringCollider");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::SpringColliders, "SpringColliders");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::ConstraintSource, "ConstraintSource");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TransformConstraint, "TransformConstraint");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Appearance, "Appearance");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::PhysicalAnimation, "PhysicalAnimation");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::RagdollDrive, "RagdollDrive");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::RagdollBone, "RagdollBone");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::Attachment, "Attachment");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::CrowdMember, "CrowdMember");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::TrajectoryPoint, "TrajectoryPoint");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MotionMatcher, "MotionMatcher");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::MotionMatchState, "MotionMatchState");

JAGE_FP_STRICT_END
