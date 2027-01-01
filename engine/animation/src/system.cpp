#include "jage/animation/system.hpp"

#include "crowd_groups.hpp"
#include "foot_placement.hpp"
#include "internal.hpp"
#include "jage/animation/constraint.hpp"
#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/ik.hpp"
#include "jage/animation/interaction.hpp"
#include "gait_run.hpp"
#include "movement_run.hpp"
#include "jage/animation/override.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/parts.hpp"
#include "jage/animation/reaction.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/animation/twist.hpp"
#include "jage/animation/watch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

JAGE_SYSTEM("animation.tick", "animation") {
    s.group(jage::schema::SystemGroup::Predicted).order(-1000).reads<jage::animation::Animator, jage::animation::MotionMatcher, jage::animation::CapsuleMotion, jage::animation::InteractionTarget>().writes<jage::animation::DistanceMatch, jage::animation::AnimatorState, jage::animation::BlendShapes, jage::animation::MotionMatchState, jage::animation::RootMotion, jage::animation::AnimationEvents, jage::animation::Interactions, jage::animation::Appearance, jage::animation::CrowdMember, jage::scene::Transform, jage::scene::WorldPosition>()
        .doc("tier A: dresses changed appearances, steps state machines, distance clocks, motion matchers and interactions, fires the clips' events, writes their property curves and applies root motion on the fixed step");
}
JAGE_SYSTEM("animation.modifiers", "animation") {
    s.group(jage::schema::SystemGroup::Predicted).order(-999).reads<jage::animation::Animator, jage::animation::MotionMatchState, jage::animation::CapsuleMotion, jage::animation::FootLock, jage::animation::FootPlacement, jage::animation::DistanceMatch, jage::animation::TraversalState, jage::animation::RootMotion>().writes<jage::animation::MoveModifiers, jage::animation::PhysicalAnimation, jage::animation::AnimationEvents, jage::animation::AnimatorState>()
        .doc("tier A: the clocks and strengths of the movement modifiers on a figure, what of a group works, the pace they leave it, the takes they ask for, the clocks of their layers and their events");
}
JAGE_SYSTEM("animation.pose", "animation") {
    s.group(jage::schema::SystemGroup::Presentation).order(500).reads<jage::animation::Animator, jage::animation::AnimatorState, jage::animation::BlendShapes, jage::animation::MotionMatcher, jage::animation::MotionMatchState, jage::animation::FullBodyIk,
        jage::animation::RagdollBone, jage::animation::RagdollDrive, jage::animation::PhysicalAnimation, jage::animation::DistanceMatch, jage::animation::AnimationBudget, jage::animation::AnimationLod, jage::animation::HandPose,
        jage::animation::IkChains, jage::animation::RotationLimits, jage::animation::BoneSpaceAdjuster, jage::animation::TwistBones, jage::animation::Interactions, jage::animation::InteractionTarget, jage::physics::CharacterMotor, jage::animation::MoveModifiers>()
        .doc("tier C: allocate visible poses by significance, interpolate reduced updates and present bones, attachments and constraints without changing components");
}

JAGE_SYSTEM("animation.lowered", "animation") {
    s.group(jage::schema::SystemGroup::Presentation).order(2'000'000'100).reads<jage::scene::LocalToWorld, jage::physics::CharacterMotor>()
        .doc("after transform-frame: what a motor's picture lowers stands under the transforms the frame ends with");
}

namespace jage::animation {
namespace {

std::atomic<Watcher*> g_watcher{nullptr};

std::uint64_t parse_id(std::string_view hex) { return hex.empty() ? 0 : std::strtoull(std::string(hex).c_str(), nullptr, 16); }

struct BodyState {
    struct Fade {
        Bone world;
        float weight = 0, release = 0, position = 0, rotation = 0;
    };
    std::array<Fade, std::tuple_size_v<IkTargets>> fades{};
    IkTargets targets{};
    BendMemory bends;
    std::uint64_t frame = 0;
    // an interaction's grip as last seen, which its release fades from when the entity is gone
    struct Held { std::uint64_t target = 0; IkSlot slot{}; Bone world; float position = 0, rotation = 0; Vec3 bend; float bend_weight = 0; };
    std::vector<Held> held;
    std::array<float, 2> hands{};       // what a finger pose with follow_ik takes
};

// What IkChains, RotationLimits, BoneSpaceAdjuster and FootPlacement name, as bones of the instance's rig.
struct IkBinds {
    struct Named { schema::StringId name; int bone = -1; };
    struct Chain { schema::StringId root, tip; std::vector<int> bones; };
    struct Target { Bone model; bool live = false; };
    std::vector<Chain> chains;
    std::vector<Target> targets;        // model space, frozen before any solver of the frame runs
    std::vector<Named> limited, adjusted;
    std::vector<JointLimit> limits;
    std::vector<BoneAdjustment> adjustments;
    std::vector<GroundLeg> legs;        // the entries `feet` was built from
    Named body;
    std::vector<int> feet;              // the avatar's left and right foot first, -1 for one the legs leave out
    std::vector<std::vector<int>> leg_chains;
    std::vector<Sole> soles;                       // per foot
    GroundState ground;
    float reach = 0;
    std::vector<float> support;
    bool legs_bound = false;
};

enum class Tier { None, Close, Medium, Distant };

struct PoseHistory {
    Tier tier = Tier::None;
    Vec3 position{};
    Quat rotation{};
    std::uint64_t frame = 0, key = 0, due = 0;
    LoopTime phase{};
    float alpha = 0;
    std::uint32_t tick = 0, period = 1, span = 1, remaining = 0;
    bool valid = false, waiting = false;
};

struct PoseSamples {
    Pose pose, model, previous, current;
};

// How a character whose feet nobody plants takes a push: step after step, and as the way is over it steps home and lets its feet go.
enum class Catches : std::uint8_t { No, Steps, LetsGo };
// Where a drawn frame had a body and the moving floor under it.
struct Stood { Bone body{}, floor_at{}; std::uint64_t floor = 0, frame = ~0ull; };
struct BoundDefinition : Definition {
    BoundDefinition() = default;
    explicit BoundDefinition(Definition&& source) : Definition(std::move(source)) {}
    std::vector<std::uint8_t> stands;
};
struct RealClock {
    struct Selection {
        std::int16_t destination = -1, transition = -1;
        std::uint16_t entries = 0;
    };
    AnimatorState state;
    std::vector<float> seen;
    std::vector<Selection> layers;
};
struct Instance {
    float relief = 0;                   // how much of the drawn ground's relief the feet stand on
    PoseHistory history;
    std::unique_ptr<RealClock> real_clock;
    double pending_seconds = 0;
    std::shared_ptr<BoundDefinition> def;
    std::uint64_t graph = 0, avatar = 0, rig = 0;
    std::uint8_t ticks = 0;             // run for the first time on this machine, counted to 2
    bool outdated = false;              // a re-import replaced its takes or its rig: bound again before it poses next
    bool entity_mode = false;
    std::vector<ecs::Entity> bones;     // entity mode: one per skeleton bone
    std::vector<Mat4> rel;              // entity mode: each bone's posed matrix relative to the animator
    std::shared_ptr<PoseSamples> samples = std::make_shared<PoseSamples>();
    std::vector<ecs::Entity> ragdoll;
    Inertializer get_up;
    Pose resting, risen;                // `risen`: the clip under the first frame of a get-up, which still shows the resting body
    bool was_driven = false;
    Pose plain;                         // the model pose before the modifiers, kept while bodies stand in for bones
    Pose unplaced;                      // the pose before foot placement, kept while a character rises
    float carried = 1;                  // how much of the modifiers' shift a limp body still shows
    float lowered = -1;                 // the share of the motor's gap it is drawn lower by: none for one that lies; below zero: not shown yet
    std::optional<FullBodyRig> body_rig;
    std::vector<SkinPlace> skin;        // of its avatar
    std::unique_ptr<BodyState> body;
    IkBinds ik;
    PoseSpace space;                    // the modifiers' scratch
    std::vector<SpringState> springs;
    std::vector<SpringCapsule> capsules;
    std::vector<int> chain;
    std::vector<float> shares;
    int head = -1, hips = -1, feet[2] = {-1, -1}, toes[2] = {-1, -1};  // from the avatar's slots
    Vec3 across{};                      // model space, unit: from the right foot to the left one, on the level
    std::vector<int> spine;             // between the hips and the neck, parent first
    std::vector<PlayingClip> playing;
    float stand_weight = 0;
    FootLockState locks[2];
    std::vector<detail::FootSupport> supports;
    Catches catches = Catches::No;
    float caught_for = 0;               // seconds since the way of the push ended
    Stood stood;
    float warp_angle = 0;               // the orientation warp's turn, radians
    float stride_ratio = 1;             // the stride warp's ratio as it follows the capsule
    float hips_level = -1;              // the height the clips' hips sway about, model units; below zero: none yet
    Vec3 stride_line{0, 0, 1};          // the clips' last travel direction
    std::uint64_t warp_frame = ~0ull;
    std::uint64_t frame = 0, posed_frame = 0;
    std::vector<std::string> issues;
    bool failed = false;
    std::uint64_t grown = 0;  // Library::grown at the bind: one with issues binds again after a growth
    std::vector<PropertyValue> props;
    struct Target { ecs::Entity e; ecs::TypeId type = 0; std::uint32_t offset = 0; schema::Kind kind{}; bool ok = false; };
    std::map<std::string, Target, std::less<>> targets;  // property paths resolved on first use
    // Motion matching runtime binding and tier C inertialization state.
    std::shared_ptr<PoseDatabase> mm_db;
    std::uint64_t mm_db_id = 0;
    bool mm_pending = false, hold_pose = false;
    const std::vector<ClipBinding>* mm_bindings = nullptr;
    bool mm_retarget = false;
    Retarget mm_rt;
    Pose mm_rt_src;
    std::array<Pose, 2> mm_early;
    std::array<Pose, 5> cut;  // a cut's old pose now, then both sources over one stretch of time
    Inertializer inertial;
    std::uint32_t last_jump_serial = 0;
    bool last_mm_active = false;
    std::array<float, 2> mm_contacts{};
    std::int32_t last_clip_index = -1;
    LoopTime last_sample_lt{};
    std::uint64_t last_mm_db = 0;
    bool has_last_sample = false;
    std::uint64_t inertial_frame = ~0ull;
    std::uint32_t drawn_tick = 0;  // the place on the simulation's clock the last frame showed
    float drawn_alpha = 0;
    bool has_drawn = false;
    // HandPose: per hand its clip on the skeleton, the bones below the hand it writes and every bone below the hand
    struct HandBind { std::uint64_t clip = 0, skeleton = 0; int hand = -1; ClipBinding binding; std::vector<int> bones, below; };
    std::array<HandBind, 2> hands;
    Pose hand_pose;
    std::vector<TwistLimb> twists;      // the avatar's, on this rig
    struct PartLayer { std::uint32_t serial = 0, part = 0; std::shared_ptr<BoundDefinition> def; };
    std::vector<PartLayer> part_layers;  // of the Layer parts at work, and the graphs with the clips of the Takes parts
    std::shared_ptr<const BoundDefinition> played;  // the graph the last frame's clips come from, null: `def`
    // What the last frame's Layer parts on the legs bring in place of the figure's own clips, and the shares left to those.
    struct Legs { float own_contact = 1, own_travel = 1; std::array<float, 2> contact{}; Vec3 travel{}; } legs;
    detail::FigureGait gait;
    detail::FigurePosture posture;
    Pose past;                          // a watcher's frame, drawn while `rewound`
    bool rewound = false;
};
const Pose& drawn_pose(const Instance& inst) { return inst.rewound ? inst.past : inst.samples->model; }
const BoundDefinition& graph_played(const Instance& inst) { return inst.played != nullptr ? *inst.played : *inst.def; }
struct CrowdPose { std::uint64_t frame = 0, mesh = 0; Pose local, pose; std::vector<Mat4> model; std::vector<int> joint_bones; const Skeleton* skeleton = nullptr; };
// Judge the whole take, including its last frame. A pause between two steps is not a stand.
bool stands_in_clip(const Definition& def, std::size_t index, const int (&feet)[2]) {
    const auto& clip = def.clips[index];
    if (feet[0] < 0 || feet[1] < 0 || index >= def.bindings.size()) return false;
    for (const auto& m : clip.markers) if (m.name.starts_with("plant.") || m.name.starts_with("lift.")) return false;
    const auto& sk = def.skeleton;
    const auto& binding = def.bindings[index];
    const auto moves = [&](const Track& track) {
        if (track.frames.size() < 2 || track.bone >= binding.bones.size()) return false;
        for (const int foot : feet) for (int b = foot; b >= 0; b = sk.parents[static_cast<std::size_t>(b)])
            if (binding.bones[track.bone] == b) return true;
        return false;
    };
    if (std::ranges::none_of(clip.tracks, moves)) return true;
    const auto at = [&](const Pose& pose, int foot) {
        Bone b = pose[static_cast<std::size_t>(foot)];
        for (int i = sk.parents[static_cast<std::size_t>(foot)]; i >= 0; i = sk.parents[static_cast<std::size_t>(i)]) b = compose(pose[static_cast<std::size_t>(i)], b);
        return b.t;
    };
    Pose pose = sk.rest;
    sample_to_end(clip, binding, 0, pose);
    const Vec3 left = at(pose, feet[0]), right = at(pose, feet[1]);
    for (std::uint32_t frame = 1; frame < clip.frames; ++frame) {
        sample_to_end(clip, binding, clip.duration * static_cast<float>(frame) / static_cast<float>(clip.frames - 1), pose);
        if (length(sub(at(pose, feet[0]), left)) > 0.001f || length(sub(at(pose, feet[1]), right)) > 0.001f) return false;
    }
    return true;
}

std::int64_t check_stands(BoundDefinition& def, const int (&feet)[2]) {
    if (!def.stands.empty()) return 0;
    def.stands.resize(def.clips.size());
    for (std::size_t i = 0; i < def.clips.size(); ++i) def.stands[i] = stands_in_clip(def, i, feet) ? 1 : 0;
    return static_cast<std::int64_t>(def.clips.size());
}

float standing_weight(const Instance& inst) {
    const auto& stands = graph_played(inst).stands;
    float weight = 0;
    for (const PlayingClip& c : inst.playing) if (stands[static_cast<std::size_t>(c.clip)]) weight += c.weight;
    return weight;
}

// The two foot contacts the pose stage plants on: FootLock's fields in Curves mode, markers and unmarked stands in Markers mode.
void contacts_of(const Definition* def, std::span<const PlayingClip> playing, const FootLock& lock, std::array<float, 2>& out, float stand = 0) {
    out = {lock.left_contact, lock.right_contact};
    if (lock.source != FootContactSource::Markers) return;
    out = {0, 0};
    if (def == nullptr) return;
    out[0] = marker_contact(*def, playing, "plant.L", "lift.L") + stand;
    out[1] = marker_contact(*def, playing, "plant.R", "lift.R") + stand;
}
// Whether anything says when the feet stand: the matched take, the markers of the clips that play, or a contact that is written.
bool tells_of_feet(const Instance& inst, const FootLock& lock, bool matched) {
    if (lock.source == FootContactSource::Curves)
        return lock.left_contact > 0 || lock.right_contact > 0 || std::ranges::any_of(inst.props, [&](const PropertyValue& v) {
            const auto at = inst.targets.find(*v.path);
            return at != inst.targets.end() && at->second.ok && at->second.type == ecs::type_id<FootLock>();
        });
    if (matched) return true;
    float share = 0;
    for (const PlayingClip& c : inst.playing)
        if (std::ranges::any_of(graph_played(inst).clips[static_cast<std::size_t>(c.clip)].markers, [](const ClipMarker& m) { return m.name.starts_with("plant."); })) share += c.weight;
    return share > 0.5f;
}
struct Work { ecs::Entity e; Instance* inst; Animator* animator; AnimatorState* state; const MotionMatcher* matcher; MotionMatchState* mm_state; RootMotion* root; AnimationEvents* events; scene::Transform* transform; WarpInput warp; DistanceInput distance; bool action; const MoveModifiers* moves = nullptr; float step_rate = 1; SearchSeen search{}; };
struct MoveWork {
    ecs::Entity e;
    Instance* inst = nullptr;
    MoveModifiers* moves = nullptr;
    const Animator* animator = nullptr;
    const AnimatorState* state = nullptr;
    const MotionMatchState* mm_state = nullptr;
    const FootLock* lock = nullptr;
    const PhysicalAnimation* physical = nullptr;
    AnimationEvents* events = nullptr;
    AnimatorState* own = nullptr;       // to write: a state was entered, or the animator went off and the tick its parts end in counts
    std::uint64_t graph = 0;            // whose states carry parts of the figure
    std::shared_ptr<const Graph> states{};  // that one
    std::shared_ptr<const Graph> before{};  // the one the figure's record names
    bool matching = false;
    float speed = 0, scale = 1;
    Vec3 velocity{};
    Quat facing{};
    detail::Moved moved = detail::Moved::AsClip;
    const DistanceMatch* distance = nullptr;
    std::vector<detail::FollowedStrength> followed{};
    std::vector<PutAsk> puts{};         // what follows on a modifier that ran out in this tick
    FallAsk fall{};
};
struct PoseLayer {
    std::uint64_t frame = 0;
    std::uint64_t rig = 0;
    std::uint64_t structure = 0;
    std::map<std::uint64_t, ClipBinding> bindings;
    Skeleton skeleton;
    AnimatorState initial;
    std::vector<ecs::Entity> bones;
    Pose local, scratch, model, mirrored;
    Bone root;
    Mirror mirror;
    std::uint64_t mirror_rig = 0, mirror_avatar = 0;
    float weight = 0;
    bool graph = false;
    bool move_root = false;
    bool mirror_built = false;
};
struct PoseWork {
    const PoseLayer* layer = nullptr;
    ecs::Entity e;
    Instance* inst;
    const AnimatorState* state;
    const MotionMatcher* matcher = nullptr;
    const MotionMatchState* mm_state = nullptr;
    Bone to_world;                         // of the drawn body
    float gap_below = 0;                   // how far that stands under the Transform
    detail::Moved moved = detail::Moved::AsClip;
    const AnimationLod* lod = nullptr;
    const PhysicalAnimation* physical = nullptr;
    bool always = false, related = false, driven = false, directed = false;
    bool modifiers = false, evaluate = false, smooth = false, discontinuous = false;
    std::uint64_t gap = 1;
    PoseWork* shared = nullptr;
    long owners = 1;
    float ticks_per_frame = 0;
    std::size_t layers = ~std::size_t{0};
    std::uint32_t period = 1;
    const FullBodyIk* body = nullptr;
    const IkChains* chain_set = nullptr;   // the entity's
    const IkChains* chains = nullptr;      // solved this frame
    const RotationLimits* limits = nullptr;
    const BoneSpaceAdjuster* adjuster = nullptr;
    const Interactions* interactions = nullptr;
    FullBodyRig::JointMask simulated{};
    std::uint32_t probe_allowance = 0, ahead_allowance = 0;
    std::array<float, 2> contacts{};
    const IkGoals* ik = nullptr;
    const LookAt* look = nullptr;
    const FootPlacement* feet = nullptr;
    const CapsuleMotion* motion = nullptr;
    const DistanceMatch* distance = nullptr;
    const StrideWarp* stride = nullptr;
    const OrientationWarp* orient = nullptr;
    const FootLock* lock = nullptr;
    const MotionWarp* warp = nullptr;
    float speed = 1;
    const SpringChains* springs = nullptr;
    const SpringColliders* colliders = nullptr;
    const HandPose* hands = nullptr;
    const MoveModifiers* moves = nullptr;  // null for a figure nothing lies on
    bool stands = false;                  // its feet may be held, so its floor counts
    std::array<const Clip*, 2> hand_clips{};
    bool strip = false;
    float mm_sample_s = 0;
    float delta = 0, elapsed = 0;          // this picture and the pictures since the last evaluation
    bool paused = false;
    float since = 0;                       // the simulation's seconds since the frame before
    bool mm_active = false;
    bool twist = true;
};
struct Candidate {
    std::size_t index;
    std::uint64_t id;
    float rank;
    std::int64_t cost = 0;
    bool pinned = false, first = false;
    std::uint64_t age = 0;
};
using EntityNames = std::unordered_map<std::uint64_t, std::string>;
// A table filled anew each frame: a key the frame before had keeps its node, so a steady scene allocates nothing.
template <typename T> struct FrameTable {
    std::unordered_map<std::uint64_t, T> now, before;
    void begin() { now.swap(before); }
    void set(std::uint64_t id, const T& value) {
        if (auto node = before.extract(id); !node.empty()) {
            node.mapped() = value;
            now.insert(std::move(node));
        } else now[id] = value;
    }
    void end() { before.clear(); }
};
// The queries of a presented frame, kept with their world.
struct PoseQueries {
    ecs::Query budgets, animators, bodies, attachments, shapes, constraints, crowd, motors;
    explicit PoseQueries(ecs::World& w)
        : budgets(w, over({ecs::type_id<AnimationBudget>()})),
          animators(w, over({ecs::type_id<Animator>()})),
          bodies(w, over({ecs::type_id<RagdollBone>(), ecs::type_id<scene::Transform>()})),
          attachments(w, over({ecs::type_id<Attachment>(), ecs::type_id<scene::Transform>()})),
          shapes(w, over({ecs::type_id<BlendShapes>()})),
          constraints(w, over({ecs::type_id<TransformConstraint>(), ecs::type_id<scene::Transform>()})),
          crowd(w, over({ecs::type_id<CrowdMember>()})),
          motors(w, any_motor()) {}
    static ecs::QueryDesc over(std::vector<ecs::TypeId> all) { return {std::move(all), {}, {}, {}, false}; }
    // one that rests too: a clip moves the capsule while its motor is off
    static ecs::QueryDesc any_motor() {
        ecs::QueryDesc d = over({ecs::type_id<scene::Transform>()});
        d.present = {ecs::type_id<physics::CharacterMotor>()};
        return d;
    }
};
// One world's animation: its instances, the presented worlds and crowd groups of the last frame, the buffers the systems reuse.
struct WorldState {
    std::unordered_map<std::uint64_t, Instance> instances;
    bool outdated = false;  // some of them are
    std::unordered_map<std::uint64_t, PoseLayer> layers;
    std::uint64_t frame = 0;
    std::uint64_t step = 0;             // the simulation's, counted from here where no simulation says it
    bool rewound = false;               // an instance is
    struct StepsOf { std::weak_ptr<const void> owner; std::vector<int> feet; std::shared_ptr<const ClipSteps> steps; };
    std::unordered_map<const Clip*, StepsOf> clip_steps;  // the foot falls of the clips an uneven gait was drawn on
    float tick_seconds = 1.0f / 60;
    bool ticked = false;
    std::unique_ptr<PoseQueries> queries;  // made by the world's first presented frame
    FrameTable<Mat4> worlds;
    std::unordered_map<std::uint64_t, float> gaps;           // by motor: how far under its Transform its picture stands
    std::unordered_map<std::uint64_t, float> lying;          // by character with bodies: the share of that it takes
    std::vector<std::pair<ecs::Entity, float>> lowered;       // the entities `worlds` holds for that alone, with their gap
    CrowdGroups crowds;
    std::vector<CrowdGroups::Member> crowd_members;  // this frame's
    FrameTable<std::uint64_t> shares;
    FrameTable<std::uint32_t> skin_limits;
    struct CrowdCost { std::int64_t cost = 0; bool estimated = false; };
    struct CrowdTier { Tier tier = Tier::None; std::uint64_t frame = 0; };
    std::unordered_map<std::uint64_t, CrowdCost> crowd_costs;
    std::unordered_map<std::uint64_t, CrowdTier> crowd_tiers;
    struct PresentedShapes {
        std::vector<ShapeWeight> weights;
        std::vector<int> bones;                  // the drivers' joints, checked by name
        std::vector<schema::StringId> visemes;   // the lip track's shapes, checked by text
        std::uint64_t frame = 0;
    };
    std::unordered_map<std::uint64_t, PresentedShapes> shapes;
    std::vector<ecs::Entity> constrained, constraint_out;  // this frame's placing order
    std::unordered_map<std::uint64_t, std::uint8_t> constraint_state;
    std::vector<std::pair<ecs::Entity, std::size_t>> constraint_stack;
    std::vector<std::uint64_t> constraint_deps, constraint_cycles;
    std::uint64_t constraint_cycle_key = 0;  // the cycles last warned about
    std::vector<ecs::Entity> ents, dress, fresh;
    std::unordered_map<std::uint64_t, AnimatorState> early;  // by entity: what calls set before a tick added the component
    std::unordered_map<std::uint64_t, std::vector<ecs::Entity>> dressed;  // by character: its part entities, which go with it
    std::vector<Work> work;
    std::vector<MoveWork> move_work;
    detail::DocMap modifier_docs;       // what lies on its figures, the library's own objects
    detail::DocMap replaced_docs;       // and what their files held until this tick
    std::unordered_map<std::uint64_t, detail::Told> told;  // of the figures with parts, what this machine said of them
    struct Shown { SignalShown signal; double until = 0; };
    std::vector<Shown> shown;           // the oldest first
    double heard = 0;                   // seconds of live ticks
    std::unordered_map<std::uint64_t, std::shared_ptr<const Graph>> state_graphs;  // whose states a figure's record names while no animator plays them
    LodProjector preview;
    std::vector<PoseWork> pose_work;
    std::vector<Candidate> candidates;
    std::vector<std::size_t> posing, solving;
    std::shared_ptr<const EntityNames> names;    // name_entities' table, asked before the library's resolver
    std::map<std::uint64_t, Clip> pose_clips;    // bind_pose_clip's takes
    std::unique_ptr<scene::OriginWatch> origin;  // spring tips are kept in world space: a floating origin's move maps them
};

using PoseBindings = std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<ClipBinding>>;
struct PoseRead {
    std::shared_ptr<PoseDatabase> table;
    PoseBindings bindings;
    std::string error;
    std::atomic<bool> done{false};
};

struct Library {
    std::mutex mutex;
    std::uint64_t signals = 0;          // shown so far, in any world: a number never comes again
    std::string folder;
    core::Sha256 folder_stamp;  // the import index and manifest bind_project read the caches against
    std::shared_ptr<detail::ModelFiles> models;  // read_ahead's reader shares them: a start reads a model file once
    std::unique_ptr<detail::ProjectAssets> db;
    std::map<std::uint64_t, Graph> graphs;
    std::map<std::uint64_t, Clip> clips;
    std::map<std::uint64_t, Avatar> avatars;
    std::map<std::uint64_t, AvatarMask> masks;
    std::map<std::uint64_t, std::shared_ptr<const MoveModifier>> modifiers;  // null: it did not load
    std::map<std::uint64_t, std::vector<std::string>> skins;
    std::map<std::uint64_t, std::vector<std::string>> earlier_skins;  // the joints before a re-import, for a renderer that still draws the earlier mesh
    std::set<std::uint64_t> registered;  // clips, pose databases and skins registered in memory: they win over the project's
    std::map<std::string, std::string, std::less<>> reloaded;  // by model file, the import read_model_reload took over last
    std::uint64_t reloads = 0;
    std::map<std::uint64_t, Skeleton> clip_rigs;  // by clip: the skeleton of the model the take comes from
    std::set<std::string> warned;  // clip load failures already emitted, once per graph and motion
    std::set<std::uint64_t> no_bodies;  // modifiers with a fall that met a figure without a physical assembly, said once
    std::set<std::uint64_t> lost_tracks;  // lip tracks that did not load, not asked for again
    std::map<std::uint64_t, PartCatalog> catalogs;
    std::map<std::uint64_t, std::string> failures;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::shared_ptr<BoundDefinition>> definitions;
    std::map<std::uint64_t, std::shared_ptr<PoseDatabase>> pose_dbs;
    std::map<std::uint64_t, std::shared_ptr<PoseRead>> pose_reads;
    std::map<std::uint64_t, std::string> pose_errors;
    std::uint64_t pose_revision = 0;
    PoseBindings pose_db_bindings;  // (db_id, skeleton hash)
    std::map<std::pair<std::uint64_t, std::uint64_t>, ClipBinding> crowd_bindings;  // (clip, avatar)
    std::unordered_map<std::uint64_t, CrowdPose> crowd;                             // by share key
    std::unordered_map<std::uint64_t, WorldState> worlds;
    NameOf name_of;
    GroundProbe probe;
    WorldGround world_ground = nullptr, static_ground = nullptr;
    detail::DrawnGround drawn_ground = nullptr;
    GroundReliefSource ground_relief;
    LodViewSource lod_view;
    Vec3 viewer{};
    bool has_viewer = false;
    VoiceClock voice_clock = nullptr;
    Budget budget;
    Stats stats;
    std::uint64_t grown = 0;  // growths of the project's mount that added manifest parts
};
Library& lib() { static Library& l = *new Library; return l; }  // outlives every world

// read_ahead's own reader over the bound project, so its reads hold no lock the frame takes.
struct Reload;
struct Ahead {
    std::mutex mutex;
    Library read;
    std::weak_ptr<Reload> reload;  // the last model's takes, while a mesh of it still waits for them
};
Ahead& ahead() { static Ahead a; return a; }

// a pack that opened may hold what a miss looked for: misses are asked again, failed animators bind again
void take_parts(Library& l) {
    if (!l.db || !l.db->take_parts()) return;
    ++l.grown;
    l.pose_errors.clear();
    std::erase_if(l.clip_rigs, [](const auto& kv) { return kv.second.size() == 0; });
    std::erase_if(l.modifiers, [](const auto& kv) { return kv.second == nullptr; });
    l.warned.clear(); l.lost_tracks.clear();
    l.definitions.clear();
}

detail::ProjectAssets* database(Library& l) {
    take_parts(l);
    if (l.db || l.folder.empty()) return l.db.get();
    if (l.models == nullptr) l.models = std::make_shared<detail::ModelFiles>();
    l.db = std::make_unique<detail::ProjectAssets>(l.folder, l.models);
    if (!l.db->opened()) { core::emit(core::Severity::Warning, "animation", "the asset manifest of " + l.folder + " did not open"); l.db.reset(); }
    return l.db.get();
}

bool read_json(Library& l, std::uint64_t id, core::json::Value& out, std::string& error) {
    detail::ProjectAssets* db = database(l);
    if (db == nullptr) { error = "no project bound"; return false; }
    return db->json(id, out, error);
}

const Graph* graph_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.graphs.find(id); it != l.graphs.end()) return &it->second;
    const core::LoadWait held("an animator's graph");
    core::json::Value v;
    if (!read_json(l, id, v, error)) return nullptr;
    Graph g;
    std::vector<std::string> issues;
    if (!graph_from_json(v, g, issues)) { error = issues.empty() ? "graph unreadable" : issues.front(); return nullptr; }
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "animation", "graph " + g.name + ": " + i);
    return &l.graphs.emplace(id, std::move(g)).first->second;
}

const Clip* clip_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.clips.find(id); it != l.clips.end()) return &it->second;
    detail::ProjectAssets* db = database(l);
    if (db == nullptr) { error = "no project bound"; return nullptr; }
    const core::LoadWait held("an animation clip");
    Clip c;
    if (!db->clip(id, c, error)) return nullptr;
    return &l.clips.emplace(id, std::move(c)).first->second;
}

const Avatar* avatar_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.avatars.find(id); it != l.avatars.end()) return &it->second;
    core::json::Value v;
    if (!read_json(l, id, v, error)) return nullptr;
    Avatar a;
    if (!avatar_from_json(v, a, error)) return nullptr;
    return &l.avatars.emplace(id, std::move(a)).first->second;
}

const AvatarMask* mask_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.masks.find(id); it != l.masks.end()) return &it->second;
    const core::LoadWait held("an avatar mask");
    core::json::Value v;
    if (!read_json(l, id, v, error)) return nullptr;
    AvatarMask m;
    if (!mask_from_json(v, m, error)) return nullptr;
    return &l.masks.emplace(id, std::move(m)).first->second;
}

std::shared_ptr<const MoveModifier> modifier_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.modifiers.find(id); it != l.modifiers.end()) {
        if (it->second == nullptr) error = "it did not load";
        return it->second;
    }
    const core::LoadWait held("a movement modifier");
    core::json::Value v;
    std::vector<std::string> issues;
    auto made = std::make_shared<MoveModifier>();
    if (!read_json(l, id, v, error)) made = nullptr;
    else if (!modifier_from_json(v, *made, issues)) {
        error = issues.empty() ? "unreadable" : issues.front();
        made = nullptr;
    } else for (const std::string& i : issues) core::emit(core::Severity::Warning, "animation", "movement modifier " + made->name + ": " + i);
    if (made == nullptr) core::emit(core::Severity::Warning, "animation", "movement modifier " + (id != 0 ? detail::asset_text(id) + ": " : std::string()) + error);
    return l.modifiers.emplace(id, std::move(made)).first->second;
}

std::shared_ptr<PoseDatabase> pose_db_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.pose_dbs.find(id); it != l.pose_dbs.end()) return it->second;
    const core::LoadWait held("a pose table");
    JAGE_PROFILE_ZONE("animation.read_pose_table", "animation");
    detail::ProjectAssets* db = database(l);
    if (db == nullptr) { error = "no project bound"; return nullptr; }
    auto loaded = std::make_shared<PoseDatabase>();
    if (!db->pose_database(id, *loaded, error)) return nullptr;
    return l.pose_dbs.emplace(id, std::move(loaded)).first->second;
}

const std::vector<ClipBinding>* pose_db_bindings_of(Library& l, std::uint64_t db_id, const PoseDatabase& db, const Skeleton& sk) {
    const auto key = std::make_pair(db_id, sk.hash());
    if (const auto it = l.pose_db_bindings.find(key); it != l.pose_db_bindings.end()) return &it->second;
    JAGE_PROFILE_ZONE("animation.bind_pose_table", "animation");
    std::vector<ClipBinding> list;
    list.reserve(db.clips.size());
    for (const Clip& c : db.clips) list.push_back(bind_clip(c, sk));
    return &l.pose_db_bindings.emplace(key, std::move(list)).first->second;
}

// Even a pool with just its frame worker must leave a late read off the frame.
struct PoseReader {
    platform::ThreadHandle thread;
    std::mutex mutex;
    std::condition_variable wake;
    std::list<std::function<void()>> queue;
    bool stop = false;

    ~PoseReader() {
        if (!thread.joinable) return;
        { const std::lock_guard lock(mutex); stop = true; }
        wake.notify_one();
        platform::join_thread(thread);
    }

    void serve() {
        const jobs::BackgroundScope background;
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [this] { return stop || !queue.empty(); });
            if (stop) return;
            auto read = std::move(queue.front());
            queue.pop_front();
            lock.unlock();
            read();
            lock.lock();
        }
    }

    bool submit(std::function<void()> read) {
        const auto run = [](void* data) { static_cast<PoseReader*>(data)->serve(); };
        if (!thread.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, run, this, thread)) return false;
        { const std::lock_guard lock(mutex); queue.push_back(std::move(read)); }
        wake.notify_one();
        return true;
    }
};

// A table reader can be the only one with an open manifest.
void refresh_pose_reads(Library& l) {
    if (l.pose_reads.empty() && l.pose_errors.empty()) return;
    if (l.pose_revision == platform::mount_revision(l.folder)) return;
    l.pose_reads.clear();
    if (!l.pose_errors.empty()) {
        l.pose_errors.clear();
        ++l.grown;
    }
}

void request_pose(Library& l, std::uint64_t id) {
    if (l.pose_reads.contains(id)) return;
    if (!l.models) l.models = std::make_shared<detail::ModelFiles>();
    auto result = std::make_shared<PoseRead>();
    if (l.pose_reads.empty() && l.pose_errors.empty()) l.pose_revision = platform::mount_revision(l.folder);
    l.pose_reads.emplace(id, result);
    auto read = [id, folder = l.folder, models = l.models, weak = std::weak_ptr<PoseRead>(result)] {
        const auto out = weak.lock();
        if (!out) return;
        Library r;
        r.folder = folder;
        r.models = models;
        out->table = pose_db_of(r, id, out->error);
        if (out->table) {
            (void)pose_db_bindings_of(r, id, *out->table, out->table->skeleton);
            out->bindings = std::move(r.pose_db_bindings);
        }
        out->done.store(true, std::memory_order_release);
    };
    if (jobs::worker_count() > 1) {
        jobs::JobDesc job;
        job.name = "animation-pose-table";
        job.subsystem = "animation";
        job.top_level = job.background = true;
        job.fn = std::move(read);
        jobs::run(std::move(job));
    } else {
        static PoseReader reader;
        if (!reader.submit(std::move(read))) {
            result->error = "could not start the pose table reader";
            result->done.store(true, std::memory_order_release);
        }
    }
}

// Publish once per world tick or on an explicit animator bind.
void take_pose_reads(Library& l) {
    refresh_pose_reads(l);
    std::erase_if(l.pose_reads, [&](const auto& pair) {
        const auto& [id, read] = pair;
        if (!read->done.load(std::memory_order_acquire)) return false;
        if (!l.pose_dbs.contains(id)) {
            if (read->table) {
                l.pose_dbs.emplace(id, std::move(read->table));
                l.pose_db_bindings.merge(read->bindings);
            } else l.pose_errors.emplace(id, std::move(read->error));
        }
        return true;
    });
}

const Skeleton* clip_rig_of(Library& l, std::uint64_t clip) {
    if (const auto it = l.clip_rigs.find(clip); it != l.clip_rigs.end()) return it->second.size() > 0 ? &it->second : nullptr;
    detail::ProjectAssets* db = database(l);
    Skeleton sk;
    std::string error;
    if (db == nullptr || !db->clip_rig(clip, sk, error)) sk = Skeleton{};
    const Skeleton& kept = l.clip_rigs.emplace(clip, std::move(sk)).first->second;
    return kept.size() > 0 ? &kept : nullptr;
}

const std::vector<std::string>* skin_of(Library& l, std::uint64_t mesh) {
    if (const auto it = l.skins.find(mesh); it != l.skins.end()) return &it->second;
    detail::ProjectAssets* db = database(l);
    if (db == nullptr) return nullptr;
    std::vector<std::string> joints;
    std::string error;
    if (!db->skin(mesh, joints, error)) return nullptr;
    return &l.skins.emplace(mesh, std::move(joints)).first->second;
}

// The joints of a mesh whose renderer draws it with `count` of them: before it bound a new import, the earlier one's.
const std::vector<std::string>* drawn_skin_of(Library& l, std::uint64_t mesh, std::size_t count) {
    const std::vector<std::string>* now = skin_of(l, mesh);
    if (now != nullptr && now->size() == count) return now;
    const auto it = l.earlier_skins.find(mesh);
    return it != l.earlier_skins.end() && it->second.size() == count ? &it->second : now;
}

// What names a world's entities, taken under the library's lock and asked outside it.
struct Naming {
    std::shared_ptr<const EntityNames> own;
    NameOf resolver;
};
Naming naming_of(const Library& l, const WorldState& ws) { return {ws.names, l.name_of}; }

std::string name_of(const Naming& naming, const ecs::World& w, ecs::Entity e) {
    if (naming.own != nullptr) if (const auto it = naming.own->find(e.id()); it != naming.own->end()) return it->second;
    if (naming.resolver) return naming.resolver(w, e);
    const auto* n = w.get_read<scene::EntityName>(e);
    return n != nullptr && n->name.hash != 0 ? std::string(schema::intern_text(n->name)) : std::string();
}

// the bone entities below an animator, parent first (the animator itself is the skeleton's frame, not a bone)
struct Rig { Skeleton skeleton; std::vector<ecs::Entity> bones; };
void collect_rig(const Naming& naming, const ecs::World& w, ecs::Entity root, Skeleton& rig, std::vector<ecs::Entity>& bones) { collect_entity_rig(w, root, [&](const ecs::World& ww, ecs::Entity e) { return name_of(naming, ww, e); }, rig, bones); }

// whether a skinned mesh below the animator names bone entities (the renderer's SkinnedMesh, read through the schema)
bool skins_list_bones(const ecs::World& w, ecs::Entity root) {
    static const schema::Type* type = schema::find_type("SkinnedMesh");
    static const std::uint32_t offset = [] { if (type != nullptr) for (const schema::Field& f : type->fields) if (f.name == "bones") return f.offset; return 0xFFFFFFFFu; }();
    if (type == nullptr || offset == 0xFFFFFFFFu) return false;
    const ecs::TypeId id = core::fnv1a64("SkinnedMesh");
    std::vector<ecs::Entity> stack{root};
    while (!stack.empty()) {
        const ecs::Entity e = stack.back();
        stack.pop_back();
        if (const auto* c = static_cast<const std::uint8_t*>(w.get_read(e, id))) {
            schema::BufferHeader h;
            std::memcpy(&h, c + offset, sizeof h);
            if (h.size > 0) return true;
        }
        for (const schema::EntityRef ch : ecs::children_of(w, e)) stack.push_back(ecs::Entity::from_id(ch.id));
    }
    return false;
}

// binds an animator: its rig, its graph's definition on that rig; failures are remembered so they report once
bool bound(const Library& l, const WorldState& ws, ecs::Entity e, const Animator& a, std::uint64_t mm_db_id) {
    const auto it = ws.instances.find(e.id());
    if (it == ws.instances.end()) return false;
    const auto& inst = it->second;
    if (inst.graph != a.graph.id || inst.avatar != a.avatar.id || inst.outdated || (!inst.issues.empty() && inst.grown != l.grown)) return false;
    if (inst.hold_pose && l.pose_reads.contains(mm_db_id)) return true;
    return (inst.def || inst.failed) && inst.mm_db_id == mm_db_id;
}

// the head, hips and feet the look-at and the foot placement work on: the avatar's slots of those kinds, else common names
void locate_slots(Instance& inst, const Avatar* avatar) {
    const Skeleton& sk = inst.def->skeleton;
    inst.ik = {};
    inst.body_rig.emplace(sk, avatar);
    inst.skin = avatar != nullptr ? avatar->skin : std::vector<SkinPlace>{};
    inst.twists = avatar != nullptr ? bind_twists(*avatar, sk) : std::vector<TwistLimb>{};
    inst.head = inst.hips = inst.feet[0] = inst.feet[1] = inst.toes[0] = inst.toes[1] = -1;
    if (avatar != nullptr) {
        if (const Profile* p = builtin_profile(avatar->profile)) for (const ProfileSlot& ps : p->slots) {
            const int b = avatar->bone_of(ps.name);
            const int here = b >= 0 ? sk.find(avatar->skeleton.names[static_cast<std::size_t>(b)]) : -1;
            if (here < 0) continue;
            if (ps.kind == "head" && inst.head < 0) inst.head = here;
            else if (ps.kind == "hips" && inst.hips < 0) inst.hips = here;
            else if (ps.kind == "foot" && ps.side != Side::Centre) { int& f = inst.feet[ps.side == Side::Left ? 0 : 1]; if (f < 0) f = here; }
            else if (ps.kind == "toes" && ps.side != Side::Centre) { int& t = inst.toes[ps.side == Side::Left ? 0 : 1]; if (t < 0) t = here; }
        }
    }
    for (const char* n : {"Head", "head", "Bip01 Head", "mixamorig:Head"}) if (inst.head < 0) inst.head = sk.find(n);
    for (const char* n : {"Hips", "pelvis", "hips", "Pelvis"}) if (inst.hips < 0) inst.hips = sk.find(n);
    for (const char* n : {"LeftFoot", "foot.L", "Ankle_L", "LeftAnkle"}) if (inst.feet[0] < 0) inst.feet[0] = sk.find(n);
    for (const char* n : {"RightFoot", "foot.R", "Ankle_R", "RightAnkle"}) if (inst.feet[1] < 0) inst.feet[1] = sk.find(n);
    for (const char* n : {"LeftToes", "toes.L", "Ball_L", "LeftToeBase"}) if (inst.toes[0] < 0) inst.toes[0] = sk.find(n);
    for (const char* n : {"RightToes", "toes.R", "Ball_R", "RightToeBase"}) if (inst.toes[1] < 0) inst.toes[1] = sk.find(n);
    inst.across = {};
    if (inst.feet[0] >= 0 && inst.feet[1] >= 0) {
        thread_local Pose rest;
        sk.to_model(sk.rest, rest);
        const Vec3 off = sub(rest[static_cast<std::size_t>(inst.feet[0])].t, rest[static_cast<std::size_t>(inst.feet[1])].t), way{off.x, 0, off.z};
        if (const float wide = length(way); wide > 1e-4f) inst.across = mul(way, 1 / wide);
    }
    // the spine an orientation warp turns back: the avatar's spine and chest slots, else the path to the head without its last two
    std::vector<int> path;
    for (int b = inst.head; b >= 0 && b != inst.hips; b = sk.parents[static_cast<std::size_t>(b)]) path.push_back(b);
    std::reverse(path.begin(), path.end());
    inst.spine.clear();
    if (inst.hips < 0 || inst.head < 0 || path.empty() || sk.parents[static_cast<std::size_t>(path.front())] != inst.hips) return;
    if (avatar != nullptr) if (const Profile* p = builtin_profile(avatar->profile)) for (const ProfileSlot& ps : p->slots) {
        if (ps.kind != "spine" && ps.kind != "chest" && ps.kind != "upper_chest") continue;
        const int b = avatar->bone_of(ps.name);
        const int here = b >= 0 ? sk.find(avatar->skeleton.names[static_cast<std::size_t>(b)]) : -1;
        if (here >= 0 && std::find(path.begin(), path.end(), here) != path.end()) inst.spine.push_back(here);
    }
    std::sort(inst.spine.begin(), inst.spine.end());
    if (inst.spine.empty()) inst.spine.assign(path.begin(), path.size() > 2 ? path.end() - 2 : path.begin() + 1);
}

// The library's lock, with the entity's rig collected when `stale` asks for it: the name resolver takes its host's lock, so it never runs under this one
template <typename Stale>
std::unique_lock<std::mutex> lock_with_rig(Library& l, const ecs::World& w, ecs::Entity e, Rig& rig, Stale&& stale) {
    std::unique_lock lock(l.mutex);
    if (!stale()) return lock;
    const Naming naming = naming_of(l, l.worlds[w.id()]);
    lock.unlock();
    collect_rig(naming, w, e, rig.skeleton, rig.bones);
    lock.lock();
    return lock;
}
std::unique_lock<std::mutex> lock_to_bind(Library& l, const ecs::World& w, ecs::Entity e, const Animator& a, const MotionMatcher* mm, Rig& rig) {
    return lock_with_rig(l, w, e, rig, [&] {
        if (mm) take_pose_reads(l);
        return !bound(l, l.worlds[w.id()], e, a, mm != nullptr ? mm->database.id : 0);
    });
}

// A graph's clips from the library, null for one that does not load, which is an issue and said once.
std::vector<const Clip*> clips_for(Library& l, const Graph& g, std::vector<std::string>& issues, std::set<std::string>& reported) {
    const detail::ProjectAssets::Ask ask(l.db.get());
    std::vector<const Clip*> clips(g.motions.size(), nullptr);
    for (std::size_t m = 0; m < g.motions.size(); ++m) {
        if (g.motions[m].clip.empty()) continue;
        std::string cerr;
        clips[m] = clip_of(l, parse_id(g.motions[m].clip), cerr);
        if (clips[m] == nullptr) {
            detail::ProjectAssets* db = database(l);
            const std::string what = db != nullptr ? db->describe(parse_id(g.motions[m].clip)) : g.motions[m].clip;
            issues.push_back("clip " + what + ": " + cerr);
            reported.insert("motion " + g.motions[m].name + ": clip " + g.motions[m].clip + " missing");
            const std::string line = "animator " + g.name + ": motion " + g.motions[m].name + ": clip " + what + " (" + g.motions[m].clip + ") did not load: " + cerr;
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
        }
    }
    return clips;
}
// The avatar that names a figure's bones; without one they are found by their build, into `found`.
const Avatar* body_avatar(const Skeleton& skeleton, const Avatar* avatar, Avatar& found) {
    const Profile* humanoid = builtin_profile("humanoid");
    if (humanoid == nullptr || (avatar != nullptr && !avatar->map.empty())) return avatar;
    found = auto_map(skeleton, *humanoid);
    return &found;
}
// The masks of the layers that name parts of the body.
void keep_to_bodies(Definition& def, const Graph& g, const Skeleton& skeleton, const Avatar* avatar) {
    Avatar found;
    if (std::ranges::all_of(g.layers, [](const Layer& l) { return l.body.empty(); })) return;
    avatar = body_avatar(skeleton, avatar, found);
    for (std::size_t li = 0; li < g.layers.size(); ++li) {
        if (g.layers[li].body.empty()) continue;
        std::vector<float> body = avatar != nullptr ? body_weights(skeleton, *avatar, g.layers[li].body) : std::vector<float>(skeleton.size(), 0.0f);
        if (std::ranges::all_of(body, [](float w) { return w <= 0; })) def.issues.push_back("layer " + g.layers[li].name + ": the figure has no bones of the parts of the body it is kept to, it shows nothing");
        std::vector<float>& mask = def.masks[li];
        for (std::size_t b = 0; b < mask.size() && b < body.size(); ++b) body[b] *= mask[b];
        mask = std::move(body);
    }
}
std::shared_ptr<BoundDefinition> define(Library& l, const Graph& g, std::uint64_t id, const Skeleton& skeleton, const Avatar* avatar, std::span<const Clip* const> clips, const std::set<std::string>& reported) {
    std::vector<const AvatarMask*> masks(g.layers.size(), nullptr);
    for (std::size_t li = 0; li < g.layers.size(); ++li) if (!g.layers[li].mask.empty()) { std::string merr; masks[li] = mask_of(l, parse_id(g.layers[li].mask), merr); }
    std::vector<std::pair<std::string, std::string>> slots;
    if (avatar != nullptr) for (const SlotBinding& sb : avatar->map) slots.emplace_back(sb.slot, sb.bone);
    auto def = std::make_shared<BoundDefinition>(std::move(*build_definition(g, id, skeleton, clips, masks, slots)));
    keep_to_bodies(*def, g, skeleton, avatar);
    for (const std::string& i : def->issues) if (!reported.contains(i)) core::emit(core::Severity::Warning, "animation", "animator " + g.name + ": " + i);
    return def;
}

// binds an animator: its graph's definition on its rig, which an animator not bound yet brings (lock_to_bind)
Instance* bind(Library& l, ecs::World& w, WorldState& ws, ecs::Entity e, const Animator& a, const MotionMatcher* mm, Rig& collected) {
    const std::uint64_t mm_id = mm != nullptr ? mm->database.id : 0;
    Instance& inst = ws.instances[e.id()];
    const bool same_graph = inst.graph == a.graph.id && inst.avatar == a.avatar.id && (inst.issues.empty() || inst.grown == l.grown) && !inst.outdated;
    const bool same = same_graph && inst.mm_db_id == mm_id;
    if (inst.def && same && !inst.mm_pending) { inst.hold_pose = false; return &inst; }
    if (inst.failed && same) return nullptr;
    const bool pending = mm_id != 0 && !l.pose_dbs.contains(mm_id) && !l.pose_errors.contains(mm_id)
                         && (l.pose_reads.contains(mm_id) || (core::on_frame_thread() && !l.folder.empty()));
    if (pending) {
        request_pose(l, mm_id);
        if (same_graph && inst.def && a.graph.id == 0) {
            inst.hold_pose = true;
            if (auto* state = w.get<MotionMatchState>(e); state && state->active) {
                state->active = false;
                ++state->jump_serial;
            }
            if (auto* root = w.get<RootMotion>(e)) *root = RootMotion{};
            if (auto* events = w.get<AnimationEvents>(e)) events->events.clear();
            return nullptr;
        }
        if (same && inst.mm_pending) return inst.def ? &inst : nullptr;
    }
    const bool keep_graph = same_graph && inst.def && a.graph.id != 0 && (pending || inst.mm_pending);
    if (!keep_graph) {
        const std::uint8_t ticks = inst.ticks;
        inst = Instance{};
        inst.ticks = ticks;
        inst.grown = l.grown;
        inst.graph = a.graph.id;
        inst.avatar = a.avatar.id;
    }
    inst.mm_db_id = mm_id;
    inst.mm_pending = pending;
    if (pending && a.graph.id == 0) return nullptr;
    std::string error;
    const Avatar* avatar = a.avatar.id != 0 ? avatar_of(l, a.avatar.id, error) : nullptr;
    std::shared_ptr<PoseDatabase> mm_db;
    if (mm_id != 0 && !pending) {
        std::string mm_err;
        if (const auto it = l.pose_errors.find(mm_id); it != l.pose_errors.end()) mm_err = it->second;
        else mm_db = pose_db_of(l, mm_id, mm_err);
        if (!mm_db) {
            const std::string line = "motion matcher database " + std::to_string(mm_id) + ": " + mm_err;
            inst.issues.push_back(line);
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
        }
    }
    Skeleton& rig = collected.skeleton;
    std::vector<ecs::Entity>& bones = collected.bones;
    auto bind_mm_to_instance = [&](const Skeleton& skeleton) {
        inst.mm_db = mm_db;
        inst.mm_bindings = nullptr;
        inst.mm_retarget = false;
        if (!mm_db) return;
        const bool same_sk = mm_db->skeleton.size() == skeleton.size() && mm_db->skeleton.hash() == skeleton.hash();
        if (!same_sk && avatar != nullptr && mm_db->has_avatar) {
            inst.mm_retarget = true;
            inst.mm_rt = make_retarget(mm_db->avatar, *avatar);
            inst.mm_bindings = pose_db_bindings_of(l, mm_id, *mm_db, mm_db->skeleton);
        } else {
            inst.mm_retarget = false;
            inst.mm_bindings = pose_db_bindings_of(l, mm_id, *mm_db, skeleton);
        }
    };
    if (keep_graph) {
        bind_mm_to_instance(inst.def->skeleton);
        return &inst;
    }
    if (a.graph.id == 0) {
        if (!mm_db) { inst.failed = true; inst.issues.push_back("no graph"); return nullptr; }
        const Skeleton& db_sk = mm_db->skeleton;
        std::size_t named = 0;
        if (avatar != nullptr) for (const std::string& n : avatar->skeleton.names) if (rig.find(n) >= 0) ++named;
        inst.entity_mode = !bones.empty() && (avatar == nullptr || named * 2 >= avatar->skeleton.size());
        const Skeleton& skeleton = inst.entity_mode ? rig : (avatar != nullptr ? avatar->skeleton : db_sk);
        if (inst.entity_mode) inst.bones = std::move(bones);
        if (skeleton.size() == 0) { inst.failed = true; inst.issues.push_back("no skeleton"); return nullptr; }
        inst.rig = skeleton.hash();
        auto def = std::make_shared<BoundDefinition>();
        def->skeleton = skeleton;
        inst.def = std::move(def);
        bind_mm_to_instance(skeleton);
        locate_slots(inst, avatar != nullptr ? avatar : (mm_db->has_avatar ? &mm_db->avatar : nullptr));
        return &inst;
    }
    const Graph* g = graph_of(l, a.graph.id, error);
    if (g == nullptr) { inst.failed = true; inst.issues.push_back("graph: " + error); core::emit(core::Severity::Warning, "animation", "animator graph " + std::to_string(a.graph.id) + ": " + error); return nullptr; }
    const detail::ProjectAssets::Ask ask(l.db.get());  // one look at a model file for all the graph's takes and their rig
    std::set<std::string> reported;
    const std::vector<const Clip*> clips = clips_for(l, *g, inst.issues, reported);
    std::size_t named = 0;
    if (avatar != nullptr) for (const std::string& n : avatar->skeleton.names) if (rig.find(n) >= 0) ++named;
    // without an avatar and bone entities, the clips' model skeleton poses the skins, as the clip preview does
    const Skeleton* model_rig = nullptr;
    if (avatar == nullptr && !skins_list_bones(w, e)) {
        bool any = false;
        for (const Clip* c : clips) if (c != nullptr) for (const std::string& b : c->bones) any = any || rig.find(b) >= 0;
        for (std::size_t m = 0; m < g->motions.size() && !any && model_rig == nullptr; ++m) if (clips[m] != nullptr) model_rig = clip_rig_of(l, parse_id(g->motions[m].clip));
    }
    inst.entity_mode = !bones.empty() && model_rig == nullptr && (avatar == nullptr || named * 2 >= avatar->skeleton.size());
    const Skeleton& skeleton = inst.entity_mode ? rig : (avatar != nullptr ? avatar->skeleton : model_rig != nullptr ? *model_rig : rig);
    if (inst.entity_mode) inst.bones = std::move(bones);
    if (skeleton.size() == 0 && std::ranges::none_of(clips, [](const Clip* c) { return c && !c->properties.empty(); })
        && std::ranges::none_of(g->parameters, [](const Parameter& p) { return p.name.starts_with(":BlendShapes."); })) {
        inst.failed = true;
        inst.issues.push_back("no skeleton: neither bone entities nor an avatar");
        return nullptr;
    }
    inst.rig = skeleton.hash();
    const auto key = std::make_pair(a.graph.id, inst.rig ^ (a.avatar.id * 0x9E3779B97F4A7C15ull));  // masks map slots through the avatar
    if (const auto it = l.definitions.find(key); it != l.definitions.end()) {
        inst.def = it->second;
        bind_mm_to_instance(inst.def->skeleton);
        locate_slots(inst, avatar);
        return &inst;
    }
    inst.def = define(l, *g, a.graph.id, skeleton, avatar, clips, reported);
    l.definitions[key] = inst.def;
    bind_mm_to_instance(inst.def->skeleton);
    locate_slots(inst, avatar);
    return &inst;
}

// What a Layer part plays, above an empty base layer so that all of it lies on the figure's pose.
Graph part_graph(const Graph* own, const LayerPart& p) {
    Graph g;
    Layer base;
    base.name = "Below";
    base.machines.push_back({.name = base.name, .path = base.name, .states = {0}, .default_state = 0});
    base.states.push_back({.name = "Empty", .path = "Below.Empty"});
    const LayerBlending mode = p.mode == LayerMode::Add ? LayerBlending::Additive : LayerBlending::Override;
    std::vector<std::string> body;
    for (const BodyPart part : p.body) if (const auto at = static_cast<std::size_t>(part); at < body_parts().size()) body.emplace_back(body_parts()[at]);
    if (own != nullptr) {
        g = *own;
        for (std::size_t i = 0; i < g.layers.size(); ++i) {
            Layer& layer = g.layers[i];
            if (i == 0) { layer.blending = mode; layer.weight = 1; }
            if (layer.mask.empty()) layer.mask = detail::asset_text(p.mask.id);
            if (layer.body.empty()) layer.body = body;
            if (layer.synced_layer >= 0) ++layer.synced_layer;
        }
    } else {
        Motion clip;
        clip.name = "Clip";
        clip.clip = detail::asset_text(p.clip.id);
        g.name = "layer part";
        g.motions.push_back(std::move(clip));
        Layer layer;
        layer.name = "Part";
        layer.blending = mode;
        layer.body = std::move(body);
        layer.mask = detail::asset_text(p.mask.id);
        layer.machines.push_back({.name = layer.name, .path = layer.name, .states = {0}, .default_state = 0});
        layer.states.push_back({.name = "Clip", .path = "Part.Clip", .motion = 0});
        g.layers.push_back(std::move(layer));
    }
    g.layers.insert(g.layers.begin(), std::move(base));
    return g;
}
std::shared_ptr<BoundDefinition> part_layer_of(Library& l, const LayerPart& p, const Instance& inst) {
    if (p.clip.id == 0 && p.graph.id == 0) return nullptr;
    std::uint64_t body = 0;
    for (const BodyPart part : p.body) body |= std::uint64_t{1} << static_cast<unsigned>(part);
    const std::uint64_t what[] = {p.clip.id, p.graph.id, p.mask.id, static_cast<std::uint64_t>(p.mode) | body << 8};
    const auto key = std::make_pair(core::fnv1a64({reinterpret_cast<const char*>(what), sizeof what}), inst.rig ^ (inst.avatar * 0x9E3779B97F4A7C15ull));
    if (const auto it = l.definitions.find(key); it != l.definitions.end()) return it->second;
    std::string error;
    const Graph* own = p.graph.id != 0 ? graph_of(l, p.graph.id, error) : nullptr;
    std::shared_ptr<BoundDefinition> def;
    if (p.graph.id == 0 || own != nullptr) {
        const Graph g = part_graph(own, p);
        std::vector<const Clip*> clips;
        for (const Motion& m : g.motions) clips.push_back(m.clip.empty() ? nullptr : clip_of(l, parse_id(m.clip), error));
        std::vector<const AvatarMask*> masks;
        for (const Layer& layer : g.layers) masks.push_back(layer.mask.empty() ? nullptr : mask_of(l, parse_id(layer.mask), error));
        const Avatar* avatar = inst.avatar != 0 ? avatar_of(l, inst.avatar, error) : nullptr;
        std::vector<std::pair<std::string, std::string>> slots;
        if (avatar != nullptr) for (const SlotBinding& sb : avatar->map) slots.emplace_back(sb.slot, sb.bone);
        def = std::make_shared<BoundDefinition>(std::move(*build_definition(g, p.graph.id != 0 ? p.graph.id : p.clip.id, inst.def->skeleton, clips, masks, slots)));
        keep_to_bodies(*def, g, inst.def->skeleton, avatar);
        def->strip_layers = true;
        for (const std::string& i : def->issues) core::emit(core::Severity::Warning, "animation", "a movement modifier's layer: " + i);
    }
    if (const std::string line = "a movement modifier's layer: " + error; !error.empty() && l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
    return l.definitions[key] = std::move(def);  // null: not tried again until a graph changes
}

// The figure's graph with other clips in the place of its own; null where it plays none of them.
std::shared_ptr<BoundDefinition> swapped_graph_of(Library& l, const TakesPart& p, const Instance& inst) {
    if (p.replace.empty() || inst.graph == 0) return nullptr;
    std::vector<std::uint64_t> what{inst.graph};
    for (const TakeSwap& s : p.replace) { what.push_back(s.clip.id); what.push_back(s.with.id); }
    const auto key = std::make_pair(core::fnv1a64({reinterpret_cast<const char*>(what.data()), what.size() * sizeof what[0]}), inst.rig ^ (inst.avatar * 0x9E3779B97F4A7C15ull));
    if (const auto it = l.definitions.find(key); it != l.definitions.end()) return it->second;
    Graph g = inst.def->graph;
    bool any = false;
    for (Motion& m : g.motions) for (const TakeSwap& s : p.replace) if (!m.clip.empty() && parse_id(m.clip) == s.clip.id && s.with.id != 0) {
        m.clip = detail::asset_text(s.with.id);
        any = true;
        break;
    }
    std::shared_ptr<BoundDefinition> def;
    if (any) {
        std::string error;
        std::vector<const Clip*> clips;
        for (const Motion& m : g.motions) clips.push_back(m.clip.empty() ? nullptr : clip_of(l, parse_id(m.clip), error));
        def = std::make_shared<BoundDefinition>(std::move(*build_definition(g, inst.graph, inst.def->skeleton, clips, {}, {})));
        def->masks = inst.def->masks;
        for (const std::string& i : def->issues) core::emit(core::Severity::Warning, "animation", "the takes of a movement modifier: " + i);
        if (def->motion_clip.size() != inst.def->motion_clip.size()) def = nullptr;
    }
    return l.definitions[key] = std::move(def);
}

// The parts of the states a figure's graph is in, with their weights; motion matching stands in for the base layer.
void state_parts(const Graph& g, const AnimatorState& s, bool matching, std::vector<detail::StatePart>& out) {
    out.clear();
    if (s.layers.size() != g.layers.size()) return;
    for (std::size_t li = matching ? 1 : 0; li < s.layers.size(); ++li) {
        const AnimatorLayerState& ls = s.layers[li];
        const float layer = li == 0 ? 1.0f : std::clamp(ls.weight, 0.0f, 1.0f);
        const auto add = [&](std::int16_t state, float now, float before, bool stays) {
            const std::span<const MovePart> parts = detail::parts_of_state(g, li, state);
            for (std::size_t i = 0; i < parts.size(); ++i)
                if (parts[i].enabled) out.push_back({.part = &parts[i], .key = detail::key_of(li, static_cast<std::size_t>(state), i), .weight = now, .weight_before = before, .layer = layer, .stays = stays});
        };
        if (ls.next >= 0) {
            add(ls.state, 1 - ls.progress, 1 - std::min(ls.previous_progress, ls.progress), false);
            add(ls.next, ls.progress, std::min(ls.previous_progress, ls.progress), true);
        } else {
            const float left = ls.frozen >= 0 ? ls.frozen_weight : 0;  // of the transition this tick ended
            add(ls.state, 1, 1 - left, true);
            if (left > 0) add(ls.frozen, 0, left, false);
        }
    }
}

// The state each layer is in or goes to, of a graph whose states carry parts.
void layer_states(const Graph& g, const AnimatorState& s, bool matching, std::vector<detail::LayerNow>& out) {
    out.clear();
    if (s.layers.size() != g.layers.size()) return;
    for (std::size_t li = 0; li < s.layers.size(); ++li) {
        const AnimatorLayerState& ls = s.layers[li];
        if (matching && li == 0) out.push_back({.parts = {.layer = 0, .weight = 1}});
        else out.push_back({.parts = {.layer = static_cast<std::uint16_t>(li), .state = ls.next >= 0 ? ls.next : ls.state, .weight = li == 0 ? 1.0f : std::clamp(ls.weight, 0.0f, 1.0f)}, .entered = ls.entries != ls.noted});
    }
}
// The graph a record names: of the figure's animator, else from the library, so a figure whose animator never played here has it too.
std::shared_ptr<const Graph> state_graph(Library& l, WorldState& ws, const Instance* inst, std::uint64_t id) {
    if (id == 0) return nullptr;
    if (inst != nullptr && inst->graph == id) return {inst->def, &inst->def->graph};
    const auto [it, fresh] = ws.state_graphs.try_emplace(id);
    std::string error;
    if (const Graph* g = fresh ? graph_of(l, id, error) : nullptr) it->second = std::make_shared<const Graph>(*g);
    return it->second;
}
AnimationEventRecord record_of(const PartEvent& ev) {
    AnimationEventRecord rec;
    rec.name = ev.name;
    rec.float_value = ev.value;
    rec.weight = ev.weight;
    rec.kind = ev.kind;
    return rec;
}
const MovePartKind* takes_kind() { static const MovePartKind* const k = find_move_part("takes"); return k; }
float flat(Vec3 v) { return std::sqrt(v.x * v.x + v.z * v.z); }
detail::Moved moved_by(const Animator* animator, const CapsuleMotion* motion, bool acts) {
    if (acts) return detail::Moved::Acts;
    if (animator != nullptr && animator->apply_root_motion && (animator->root_motion_mode == RootMotionMode::Apply || motion == nullptr)) return detail::Moved::ByClip;
    return motion != nullptr ? detail::Moved::Known : detail::Moved::AsClip;
}
const MovePartKind* layer_kind() { static const MovePartKind* const k = find_move_part("layer"); return k; }
const MovePartKind* posture_kind() { static const MovePartKind* const k = find_move_part("posture"); return k; }
const MovePartKind* balance_kind() { static const MovePartKind* const k = find_move_part("balance"); return k; }
const MovePartKind* flinch_kind() { static const MovePartKind* const k = find_move_part("flinch"); return k; }
const MovePartKind* stagger_kind() { static const MovePartKind* const k = find_move_part("stagger"); return k; }
const MovePartKind* gait_kind() { static const MovePartKind* const k = find_move_part("gait"); return k; }
// The legs the Gait parts of a figure work on: the avatar's two, those of its FootPlacement and those a part names.
void bind_gait(Library& l, Instance& inst, std::span<const MovePart* const> parts, const FootPlacement* ground) {
    detail::FigureGait& g = inst.gait;
    static const schema::StringId left = schema::intern("left"), right = schema::intern("right");
    thread_local std::vector<schema::StringId> asked;
    asked.clear();
    const auto ask = [&](schema::StringId name) { if (name.hash != 0 && name != left && name != right && std::ranges::find(asked, name) == asked.end()) asked.push_back(name); };
    if (ground != nullptr) for (const GroundLeg& leg : ground->legs) ask(leg.foot);
    for (const MovePart* p : parts) ask(static_cast<const GaitPart*>(p->fields.get())->leg);
    if (!g.legs.empty() && g.asked == asked) return;
    const Skeleton& sk = inst.def->skeleton;
    detail::FigureGait was = std::move(g);
    g = {};
    g.asked = asked;
    g.names = {{left, 0}, {right, 1}};
    g.feet = {inst.feet[0], inst.feet[1]};
    for (const schema::StringId name : asked) {
        const int bone = sk.find(schema::intern_text(name));
        if (bone < 0) {
            const std::string line = "animator " + inst.def->graph.name + ": Gait names the leg \"" + std::string(schema::intern_text(name)) + "\", which is no bone of its skeleton; left, right or the name of a foot's bone";
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
            continue;
        }
        auto at = std::ranges::find(g.feet, bone);
        if (at == g.feet.end() && g.feet.size() < kMostLegs) at = g.feet.insert(g.feet.end(), bone);
        else if (at == g.feet.end()) {
            const std::string line = "animator " + inst.def->graph.name + ": Gait works on eight named legs at most, \"" + std::string(schema::intern_text(name)) + "\" goes as its clip";
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
        }
        if (at != g.feet.end()) g.names.emplace_back(name, static_cast<int>(at - g.feet.begin()));
    }
    g.chains.resize(g.feet.size());
    if (ground != nullptr) for (const GroundLeg& leg : ground->legs) for (const auto& [name, i] : g.names) if (name == leg.foot && leg.root.hash != 0) {
        std::vector<int>& chain = g.chains[static_cast<std::size_t>(i)];
        chain_bones(sk, sk.find(schema::intern_text(leg.root)), g.feet[static_cast<std::size_t>(i)], chain);
        if (chain.size() <= 3) chain.clear();
    }
    g.hips = inst.hips;
    if (g.hips < 0 && ground != nullptr) g.hips = sk.find(schema::intern_text(ground->body));
    if (g.hips < 0) for (const int foot : g.feet) if (foot >= 0) {  // the bone every leg hangs from
        const auto above = [&](int bone, int of) { for (; of >= 0; of = sk.parents[static_cast<std::size_t>(of)]) if (of == bone) return true; return false; };
        if (g.hips < 0) g.hips = foot;
        while (g.hips >= 0 && (g.hips == foot || !above(g.hips, foot))) g.hips = sk.parents[static_cast<std::size_t>(g.hips)];
    }
    for (std::size_t i = 0; i < g.feet.size(); ++i) g.legs.push_back(gait_leg(sk, g.hips, g.feet[i], g.chains[i]));
    // another name for a leg moves nothing that is drawn
    if (was.live && was.feet.size() >= 2 && std::ranges::equal(was.feet, std::span(g.feet).first(std::min(was.feet.size(), g.feet.size())))) g.drawn = was.drawn, g.frame = was.frame, g.live = true;
    if (!inst.mm_retarget || !inst.mm_db) return;
    const PoseDatabase& db = *inst.mm_db;
    for (std::size_t i = 0; i < g.feet.size(); ++i) {
        const int slot = i < 2 ? db.avatar.bone_of(i == 0 ? "LeftFoot" : "RightFoot") : -1;
        g.source_feet.push_back(slot >= 0 ? db.skeleton.find(db.avatar.skeleton.names[static_cast<std::size_t>(slot)]) : i < 2 || g.feet[i] < 0 ? -1 : db.skeleton.find(sk.names[static_cast<std::size_t>(g.feet[i])]));
    }
}
// The documents on a figure and the definitions of their layers, before its tick and before its pose; the caller holds the library.
void bind_moves(Library& l, WorldState& ws, Instance* inst, const MoveModifiers& m, std::span<const detail::StatePart> states, const FootPlacement* ground, bool legs = true) {
    std::string error;
    thread_local std::vector<const MovePart*> gaits;
    gaits.clear();
    const auto doc_of = [&](std::uint64_t id) -> const MoveModifier* {
        auto doc = modifier_of(l, id, error);
        auto& kept = ws.modifier_docs[id];
        if (kept != doc) {
            if (kept != nullptr) ws.replaced_docs.try_emplace(id, kept);
            kept = std::move(doc);
        }
        return kept.get();
    };
    if (inst != nullptr) inst->part_layers.clear();
    bool holds_itself = false;
    const auto add = [&](const MovePart& p, std::uint32_t serial, std::uint32_t part) {
        if (inst == nullptr || p.kind == nullptr) return;
        if (p.kind == gait_kind() && p.enabled) gaits.push_back(&p);
        holds_itself = holds_itself || ((p.kind == posture_kind() || p.kind == balance_kind() || p.kind == flinch_kind() || p.kind == stagger_kind()) && p.enabled);
        std::shared_ptr<BoundDefinition> def;
        if (p.kind == layer_kind()) def = part_layer_of(l, *static_cast<const LayerPart*>(p.fields.get()), *inst);
        else if (p.kind == takes_kind() && serial != 0) def = swapped_graph_of(l, *static_cast<const TakesPart*>(p.fields.get()), *inst);
        if (def != nullptr) inst->part_layers.push_back({serial, part, std::move(def)});
    };
    for (const auto& id : m.follows) (void)doc_of(id.id);
    for (const ActiveModifier& a : m.active)
        if (const MoveModifier* doc = doc_of(a.modifier.id)) for (std::size_t i = 0; i < doc->parts.size(); ++i) add(doc->parts[i], a.serial, static_cast<std::uint32_t>(i));
    for (const detail::StatePart& s : states) add(*s.part, 0, s.key);
    if (legs && inst != nullptr && (!gaits.empty() || m.step_rate != 1 || (holds_itself && !inst->posture.rig))) bind_gait(l, *inst, gaits, ground);
    if (legs && inst != nullptr && holds_itself && !inst->posture.rig) inst->posture.rig = body_rig(inst->def->skeleton, *inst->body_rig, inst->gait.legs, inst->skin);
}
const Definition* part_layer(const Instance& inst, const detail::WorkingPart& w);
bool matching(const Instance& inst, const MotionMatchState* mm);
// The figure's graph with the clips of its highest modifier in the place of its own, and that modifier's serial; the graph itself and 0 without one.
std::pair<const Definition&, std::uint32_t> take_of(const Instance& inst, const MoveModifiers& m, const detail::ModifierDocs& docs, float alpha) {
    thread_local std::vector<detail::WorkingPart> parts;
    detail::working_parts(m, docs, {}, alpha, parts);
    for (std::size_t i = parts.size(); i-- > 0;)
        if (parts[i].part->kind == takes_kind() && parts[i].weight >= 0.5f) if (const Definition* d = part_layer(inst, parts[i])) return {*d, parts[i].serial};
    return {*inst.def, 0};
}
const Definition* part_layer(const Instance& inst, const detail::WorkingPart& w) {
    for (const Instance::PartLayer& p : inst.part_layers) if (p.serial == w.serial && p.part == w.index) return p.def.get();
    return nullptr;
}
// A Layer part's small graph where its clocks stand; `fresh` when it has none yet.
void part_state(const Definition& d, const MoveModifiers& m, const detail::WorkingPart& w, const Definition& figure, const AnimatorState* values, float speed, AnimatorState& out, bool& fresh) {
    reset(d, out);
    for (std::size_t i = 0; i < d.graph.parameters.size(); ++i) {
        const std::string& name = d.graph.parameters[i].name;
        if (name == "strength") out.parameters[i] = w.strength;
        else if (name == "step_phase") out.parameters[i] = std::max(0.0f, m.phase);
        else if (name == "speed") out.parameters[i] = speed;
        else if (const int own = values != nullptr ? figure.graph.parameter(name) : -1; own >= 0 && static_cast<std::size_t>(own) < values->parameters.size()) out.parameters[i] = values->parameters[static_cast<std::size_t>(own)];
    }
    fresh = true;
    for (const ModifierLayer& c : m.layers) if (c.serial == w.serial && c.part == w.index && c.layer < out.layers.size()) {
        out.layers[c.layer] = c.state;
        fresh = false;
    }
}

const PartCatalog* catalog_of(Library& l, std::uint64_t id, std::string& error) {
    if (const auto it = l.catalogs.find(id); it != l.catalogs.end()) return &it->second;
    core::json::Value v;
    if (!read_json(l, id, v, error)) return nullptr;
    PartCatalog c;
    if (!catalog_from_json(v, c, error)) return nullptr;
    return &l.catalogs.emplace(id, std::move(c)).first->second;
}

}  // namespace

namespace detail {
const PartCatalog* load_catalog(std::uint64_t id, std::string& error) { Library& l = lib(); const std::lock_guard lock(l.mutex); return catalog_of(l, id, error); }
void store_catalog(std::uint64_t id, const PartCatalog& c) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.catalogs[id] = c; }
}  // namespace detail

void collect_entity_rig(const ecs::World& w, ecs::Entity root, const NameOf& naming, Skeleton& rig, std::vector<ecs::Entity>& bones) {
    std::vector<std::pair<ecs::Entity, int>> stack;
    for (const schema::EntityRef c : ecs::children_of(w, root)) stack.emplace_back(ecs::Entity::from_id(c.id), -1);
    std::reverse(stack.begin(), stack.end());
    while (!stack.empty()) {
        const auto [e, parent] = stack.back();
        stack.pop_back();
        const auto* t = w.get_read<scene::Transform>(e);
        if (t == nullptr || w.get_read<RagdollBone>(e)) continue;
        const int index = static_cast<int>(bones.size());
        bones.push_back(e);
        rig.names.push_back(naming(w, e));
        rig.parents.push_back(parent);
        rig.rest.push_back(Bone{t->position, t->rotation, t->scale});
        std::vector<std::pair<ecs::Entity, int>> kids;
        for (const schema::EntityRef c : ecs::children_of(w, e)) kids.emplace_back(ecs::Entity::from_id(c.id), index);
        stack.insert(stack.end(), kids.rbegin(), kids.rend());
    }
}

namespace {
float sample_take(const Skeleton& rig, const Clip& clip, const ClipBinding& binding, float seconds, Pose& pose) {
    const float t = state_sample_time(clip, clip.duration > 0 ? seconds / clip.duration : 0.0f, 0);
    pose = rig.rest;
    sample(clip, binding, t, pose);
    return t;
}

void reflect(Bone& bone) {
    bone.t.x = -bone.t.x;
    bone.r.y = -bone.r.y;
    bone.r.z = -bone.r.z;
}

template <typename Set>
void place_take(const Mat4& root, std::span<const ecs::Entity> bones, const Pose& model, Set&& set) {
    for (std::size_t b = 0; b < bones.size() && b < model.size(); ++b) set(bones[b].id(), root * matrix(model[b]));
}
}  // namespace

AnimatorState* state_of(ecs::World& w, ecs::Entity e) {
    if (!w.alive(e)) return nullptr;
    if (AnimatorState* s = w.get<AnimatorState>(e)) return s;
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    return &l.worlds[w.id()].early[e.id()];
}

AnimatorState* place_state(ecs::World& w, ecs::Entity e) {
    if (AnimatorState* s = w.get<AnimatorState>(e)) return s;
    if (!w.add(e, ecs::type_id<AnimatorState>())) return nullptr;
    AnimatorState* s = w.get<AnimatorState>(e);
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    auto& early = l.worlds[w.id()].early;
    if (const auto it = early.find(e.id()); it != early.end()) {
        *s = std::move(it->second);
        early.erase(it);
    }
    return s;
}

bool copy_clip(std::uint64_t id, Clip& clip) {
    auto& library = lib();
    const std::lock_guard lock(library.mutex);
    std::string error;
    const auto* source = clip_of(library, id, error);
    if (!source) return false;
    clip = *source;
    return true;
}

namespace {
bool layer_stale(const PoseLayer& layer, const ecs::World& w) { return layer.bones.empty() || layer.structure != w.structure() || layer.graph; }

std::unique_lock<std::mutex> lock_for_layer(Library& l, const ecs::World& w, ecs::Entity e, const Animator* animator, Rig& rig) {
    return lock_with_rig(l, w, e, rig, [&] {
        WorldState& ws = l.worlds[w.id()];
        if (animator && animator->graph.id) {
            if (!bound(l, ws, e, *animator, 0)) return true;
            if (ws.instances[e.id()].def) return false;
        }
        return layer_stale(ws.layers[e.id()], w);
    });
}

const Skeleton& layer_rig(Library& l, ecs::World& w, WorldState& ws, PoseLayer& layer, ecs::Entity e, const Animator* animator, Rig& rig, Instance*& inst) {
    inst = animator && animator->graph.id ? bind(l, w, ws, e, *animator, nullptr, rig) : nullptr;
    if (!inst && layer_stale(layer, w)) {
        layer.skeleton = std::move(rig.skeleton);
        layer.bones = std::move(rig.bones);
        layer.structure = w.structure();
    }
    return inst ? inst->def->skeleton : layer.skeleton;
}

bool mirror_ready(Library& l, PoseLayer& layer, const Skeleton& rig, std::uint64_t hash, std::uint64_t avatar) {
    if (!layer.mirror_built || layer.mirror_rig != hash || layer.mirror_avatar != avatar) {
        std::string error;
        const Avatar* found = avatar != 0 ? avatar_of(l, avatar, error) : nullptr;
        layer.mirror = found ? make_mirror(*found, rig) : Mirror{};
        layer.mirror_rig = hash;
        layer.mirror_avatar = avatar;
        layer.mirror_built = true;
    }
    return !layer.mirror.empty();
}
}  // namespace

bool can_mirror(ecs::World& w, ecs::Entity e) {
    if (!w.alive(e)) return false;
    Library& l = lib();
    const auto* animator = w.get_read<Animator>(e);
    Rig named;
    const auto lock = lock_for_layer(l, w, e, animator, named);
    auto& ws = l.worlds[w.id()];
    auto& layer = ws.layers[e.id()];
    Instance* inst = nullptr;
    const auto& rig = layer_rig(l, w, ws, layer, e, animator, named, inst);
    return rig.size() > 0 && mirror_ready(l, layer, rig, inst ? inst->rig : rig.hash(), animator ? animator->avatar.id : 0);
}

void bind_pose_clip(ecs::World& w, std::uint64_t id, Clip clip) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    WorldState& ws = l.worlds[w.id()];
    ws.pose_clips.insert_or_assign(id, std::move(clip));
    for (auto& [entity, layer] : ws.layers) layer.bindings.erase(id);
}

bool set_pose_override(ecs::World& w, ecs::Entity e, std::span<const PoseClip> clips, float weight) {
    if (!w.alive(e) || clips.empty() || !(weight > 0 && weight <= 1)) return false;
    Library& l = lib();
    const auto* animator = w.get_read<Animator>(e);
    Rig named;
    const auto lock = lock_for_layer(l, w, e, animator, named);
    auto& ws = l.worlds[w.id()];
    auto& layer = ws.layers[e.id()];
    Instance* inst = nullptr;
    const auto& rig = layer_rig(l, w, ws, layer, e, animator, named, inst);
    if (rig.size() == 0) return false;
    const auto hash = inst ? inst->rig : rig.hash();
    const bool mirrored = std::any_of(clips.begin(), clips.end(), [](const PoseClip& c) { return c.mirror && c.weight > 0; });
    if (mirrored && !mirror_ready(l, layer, rig, hash, animator ? animator->avatar.id : 0)) return false;
    if (hash != layer.rig) {
        layer.bindings.clear();
        layer.rig = hash;
    }
    layer.frame = 0;
    layer.graph = inst != nullptr;
    layer.weight = weight;
    layer.move_root = false;
    layer.root = {};
    float total = 0;
    for (const auto& source : clips) {
        if (!std::isfinite(source.seconds) || !(source.weight >= 0 && source.weight <= 1)) return false;
        if (source.weight == 0) continue;
        std::string error;
        const auto own = ws.pose_clips.find(source.clip);
        const Clip* clip = own != ws.pose_clips.end() ? &own->second : clip_of(l, source.clip, error);
        if (!clip) return false;
        auto [it, fresh] = layer.bindings.try_emplace(source.clip);
        if (fresh) it->second = bind_clip(*clip, rig);
        const auto& binding = it->second;
        const float t = sample_take(rig, *clip, binding, source.seconds, layer.scratch);
        Bone root;
        if (source.presented_root || source.world_root) strip_root(*clip, binding, t, layer.scratch);
        if (source.presented_root) {
            const auto travel = root_motion(*clip, state_sample_time(*clip, 0, 0), t);
            root.t = travel.position;
            root.r = travel.rotation;
            layer.move_root = true;
        }
        if (source.mirror) {
            mirror_pose(layer.mirror, rig, layer.scratch, layer.mirrored);
            std::swap(layer.scratch, layer.mirrored);
            reflect(root);
        }
        if (total == 0) {
            layer.local = layer.scratch;
            layer.root = root;
        } else {
            const float share = source.weight / (total + source.weight);
            blend(layer.local, layer.local, layer.scratch, share);
            layer.root = lerp(layer.root, root, share);
        }
        total += source.weight;
    }
    if (total == 0) return false;
    if (weight < 1) layer.root = lerp(Bone{}, layer.root, weight);
    layer.frame = ws.frame + 1;
    return true;
}

void present_take(const ecs::World& w, ecs::Entity root, const Skeleton& rig, std::span<const ecs::Entity> bones, const Clip& clip, float clip_seconds,
                  std::unordered_map<std::uint64_t, Mat4>& worlds) {
    const ClipBinding binding = bind_clip(clip, rig);
    Pose local, model;
    (void)sample_take(rig, clip, binding, clip_seconds, local);
    rig.to_model(local, model);
    worlds.clear();
    place_take(scene::world_of(w, root), bones, model, [&](std::uint64_t bone, const Mat4& world) { worlds[bone] = world; });
}

ProjectVersion project_version(std::string_view folder) {
    core::Sha256Stream stamp;
    for (const char* file : {"cache/index.json", "assets.manifest.json"}) {
        for (const std::string& part : assets::part_files(folder, file)) {
            std::vector<std::uint8_t> bytes;
            stamp.update(std::string_view(part).substr(std::min(part.size(), folder.size())));
            if (platform::read_file(part, bytes)) stamp.update(std::span<const std::uint8_t>(bytes));
        }
    }
    return {std::string(folder), stamp.finish()};
}
bool project_bound(const ProjectVersion& version) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    return l.folder == version.folder && l.folder_stamp == version.stamp;
}
void bind_project(std::string_view folder) { bind_project_version(project_version(folder)); }
void bind_project_version(const ProjectVersion& version) {
    // the caches hold what the source and the entry's settings make: a new import or manifest drops them
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    if (l.folder == version.folder && l.folder_stamp == version.stamp) return;
    l.folder = version.folder;
    l.folder_stamp = version.stamp;
    l.db.reset(); l.models.reset();
    l.graphs.clear(); l.clips.clear(); l.avatars.clear(); l.masks.clear(); l.modifiers.clear(); l.skins.clear(); l.clip_rigs.clear(); l.warned.clear(); l.lost_tracks.clear(); l.definitions.clear();
    l.pose_dbs.clear(); l.pose_db_bindings.clear(); l.pose_reads.clear(); l.pose_errors.clear();
    l.crowd_bindings.clear(); l.crowd.clear();
    l.earlier_skins.clear(); l.registered.clear(); l.reloaded.clear();
    for (auto& [w, ws] : l.worlds) { ws.instances.clear(); ws.layers.clear(); ws.state_graphs.clear(); }
}

namespace {
// Every asset the parts of a modifier or of a state play from.
void read_parts(Library& r, std::span<const MovePart> parts) {
    std::string error;
    for (const MovePart& part : parts) {
        if (part.kind == nullptr) continue;
        if (part.kind == takes_kind()) for (const TakeSwap& swap : static_cast<const TakesPart*>(part.fields.get())->replace) if (swap.with.id != 0) (void)clip_of(r, swap.with.id, error);
        if (part.kind != layer_kind()) continue;
        const auto& layer = *static_cast<const LayerPart*>(part.fields.get());
        if (layer.clip.id != 0) (void)clip_of(r, layer.clip.id, error);
        if (layer.mask.id != 0) (void)mask_of(r, layer.mask.id, error);
        const Graph* small = layer.graph.id != 0 ? graph_of(r, layer.graph.id, error) : nullptr;
        if (small == nullptr) continue;
        for (const Motion& m : small->motions) if (!m.clip.empty()) (void)clip_of(r, parse_id(m.clip), error);
        for (const Layer& l : small->layers) if (!l.mask.empty()) (void)mask_of(r, parse_id(l.mask), error);
    }
}
}  // namespace

namespace {
// What a model's new import holds for the library, read once for all its meshes.
struct Reload {
    std::string path, import;
    bool bound = false;               // the library read this project then
    std::set<std::uint64_t> changed;  // the model's takes, by every id they are asked for, and the takes in use the project has no more
    Library read;
};

std::shared_ptr<Reload> read_reload(std::string folder, const assets::AssetRecord& model, std::string import) {
    auto out = std::make_shared<Reload>();
    out->path = model.path;
    out->import = std::move(import);
    Library& r = out->read;
    r.folder = std::move(folder);
    for (const assets::SubAsset& sub : model.subassets) if (sub.name.starts_with("clip:")) out->changed.insert(sub.id.value);
    std::set<std::uint64_t> used;
    Library& l = lib();
    {
        const std::lock_guard lock(l.mutex);
        out->bound = l.folder == r.folder;
        if (!out->bound) return out;
        for (const auto& [id, clip] : l.clips) if (!l.registered.contains(id)) used.insert(id);
        for (const auto& [id, graph] : l.graphs)
            for (const Motion& m : graph.motions) if (const std::uint64_t clip = parse_id(m.clip); out->changed.contains(clip) && !l.registered.contains(clip)) used.insert(clip);
    }
    detail::ProjectAssets* const db = database(r);
    if (db == nullptr) return out;
    const detail::ProjectAssets::Ask ask(db);  // one look at the model file for all its takes
    std::string error;
    for (const std::uint64_t id : used) {
        const std::string* path = db->path_of(id);
        if (path != nullptr && *path != model.path) continue;
        out->changed.insert(id);
        if (path != nullptr && clip_of(r, id, error) != nullptr) (void)clip_rig_of(r, id);
    }
    std::vector<std::uint64_t> databases;
    {
        const std::lock_guard lock(l.mutex);
        for (const auto& [id, held] : l.pose_dbs)
            if (!l.registered.contains(id) && std::ranges::any_of(held->clip_infos, [&](const PoseDbClipInfo& c) { return r.clips.contains(c.asset_id); })) databases.push_back(id);
    }
    for (const std::uint64_t id : databases) (void)pose_db_of(r, id, error);
    return out;
}

// Under the library's mutex, between two frames. An animator keeps what it posed with until it binds again.
void take_reload(Library& l, Reload& t) {
    std::string& known = l.reloaded[t.path];
    if (!t.bound || known == t.import) return;
    known = t.import;
    ++l.reloads;
    l.pose_reads.clear(); l.pose_errors.clear();
    if (t.read.db) { l.db = std::move(t.read.db); l.models = std::move(t.read.models); }
    std::erase_if(t.changed, [&](std::uint64_t id) { return l.registered.contains(id); });
    for (const std::uint64_t id : t.changed) { l.clips.erase(id); l.clip_rigs.erase(id); }
    l.clips.merge(t.read.clips);
    l.clip_rigs.merge(t.read.clip_rigs);
    std::set<std::uint64_t> graphs, databases;
    for (const auto& [id, graph] : l.graphs)
        if (std::ranges::any_of(graph.motions, [&](const Motion& m) { return t.changed.contains(parse_id(m.clip)); })) graphs.insert(id);
    // the layers and swapped takes of modifiers and states have definitions of their own; one that failed is tried again
    std::erase_if(l.definitions, [&](const auto& kv) {
        return kv.second == nullptr || graphs.contains(kv.first.first) || std::ranges::any_of(kv.second->graph.motions, [&](const Motion& m) { return t.changed.contains(parse_id(m.clip)); });
    });
    for (auto& [id, db] : t.read.pose_dbs) {
        if (l.registered.contains(id)) continue;
        l.pose_dbs[id] = std::move(db);
        std::erase_if(l.pose_db_bindings, [&](const auto& kv) { return kv.first.first == id; });
        databases.insert(id);
    }
    l.crowd.clear();
    std::erase_if(l.crowd_bindings, [&](const auto& kv) { return t.changed.contains(kv.first.first); });
    for (auto& [world, ws] : l.worlds) {
        for (auto& [entity, inst] : ws.instances) {
            if (graphs.contains(inst.graph) || databases.contains(inst.mm_db_id)) inst.outdated = ws.outdated = true;
            for (Instance::HandBind& hand : inst.hands) if (t.changed.contains(hand.clip)) hand = {};
        }
        for (auto& [entity, layer] : ws.layers) std::erase_if(layer.bindings, [&](const auto& kv) { return t.changed.contains(kv.first); });
    }
}

// A step binds the animators a re-import left with earlier takes; a picture that comes without one has them bound here.
void bind_outdated(Library& l, ecs::World& w) {
    std::vector<std::uint64_t> ids;
    {
        const std::lock_guard lock(l.mutex);
        const auto it = l.worlds.find(w.id());
        if (it == l.worlds.end() || !std::exchange(it->second.outdated, false)) return;
        for (const auto& [id, inst] : it->second.instances) if (inst.outdated) ids.push_back(id);
    }
    for (const std::uint64_t id : ids) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        const Animator* a = w.alive(e) ? w.get_read<Animator>(e) : nullptr;
        if (a == nullptr || !a->enabled) continue;
        const MotionMatcher* mm = w.get_read<MotionMatcher>(e);
        Rig rig;
        const auto lock = lock_to_bind(l, w, e, *a, mm, rig);
        (void)bind(l, w, l.worlds[w.id()], e, *a, mm, rig);
    }
}
}  // namespace

std::function<void()> read_model_reload(std::string_view folder, const assets::AssetRecord& model, std::uint64_t mesh, const std::vector<std::string>& joints) {
    if (joints.empty() && std::ranges::none_of(model.subassets, [](const assets::SubAsset& sub) { return sub.name.starts_with("clip:"); })) return {};
    std::string project = platform::normalize(folder), import = model.intermediate_dir + "|" + model.content_hash.hex();
    std::shared_ptr<Reload> reload;
    {
        Ahead& a = ahead();
        const std::lock_guard reading(a.mutex);
        reload = a.reload.lock();
        if (reload == nullptr || reload->read.folder != project || reload->path != model.path || reload->import != import) a.reload = reload = read_reload(std::move(project), model, std::move(import));
    }
    return [reload, mesh, joints] {
        Library& l = lib();
        const std::lock_guard lock(l.mutex);
        if (l.folder != reload->read.folder) return;
        take_reload(l, *reload);
        if (joints.empty() || l.registered.contains(mesh)) return;
        l.crowd.clear();
        std::vector<std::string>& now = l.skins[mesh];
        if (now == joints) { l.earlier_skins.erase(mesh); return; }
        if (!now.empty()) l.earlier_skins[mesh] = std::move(now);
        now = joints;
    };
}

void read_ahead(std::span<const std::uint64_t> ids, std::span<const std::uint64_t> skins) {
    if (ids.empty() && skins.empty()) return;
    Ahead& a = ahead();
    const std::lock_guard reading(a.mutex);
    Library& r = a.read;
    Library& l = lib();
    {
        const std::lock_guard lock(l.mutex);
        if (l.models == nullptr) l.models = std::make_shared<detail::ModelFiles>();
        if (r.models != l.models || r.reloads != l.reloads) r.db.reset();
        r.models = l.models;
        r.folder = l.folder;
        r.folder_stamp = l.folder_stamp;
        r.reloads = l.reloads;
    }
    detail::ProjectAssets* db = database(r);
    if (db == nullptr) return;
    const detail::ProjectAssets::Ask ask(db);
    const auto table = [&](std::uint64_t id, std::string& error) {
        {
            const std::lock_guard lock(l.mutex);
            refresh_pose_reads(l);
            if (l.pose_dbs.contains(id) || l.pose_reads.contains(id)) return;
        }
        if (const auto loaded = pose_db_of(r, id, error)) (void)pose_db_bindings_of(r, id, *loaded, loaded->skeleton);
    };
    for (const std::uint64_t id : ids) {
        const std::string what = db->describe(id);
        std::string error;
        if (what.find(" clip:") != std::string::npos) {
            if (clip_of(r, id, error) != nullptr) (void)clip_rig_of(r, id);
            continue;
        }
        if (what.ends_with(".posedb.json")) { table(id, error); continue; }
        // a binary asset is no animation document
        if (what.find(".json") == std::string::npos) continue;
        core::json::Value v;
        if (!db->json(id, v, error) || v.type() != core::json::Type::Object) continue;
        const core::json::Value* format = v.find("format");
        if (format == nullptr || format->type() != core::json::Type::String) continue;
        if (format->as_string() == "jage-avatar") (void)avatar_of(r, id, error);
        if (format->as_string() == "jage-avatar-mask") (void)mask_of(r, id, error);
        if (format->as_string() == "jage-pose-db") table(id, error);
        if (format->as_string() == "jage-clip") (void)clip_of(r, id, error);
        if (format->as_string() == "jage-part-catalog") (void)catalog_of(r, id, error);
        if (format->as_string() == "jage-move-modifier") if (const auto doc = modifier_of(r, id, error); doc != nullptr) read_parts(r, doc->parts);
        if (format->as_string() != "jage-anim-graph") continue;
        const Graph* g = graph_of(r, id, error);
        if (g == nullptr) continue;
        for (const Motion& m : g->motions) {
            if (m.clip.empty()) continue;
            const std::uint64_t clip = parse_id(m.clip);
            if (clip_of(r, clip, error) != nullptr) (void)clip_rig_of(r, clip);
        }
        for (const Layer& layer : g->layers) {
            if (!layer.mask.empty()) (void)mask_of(r, parse_id(layer.mask), error);
            for (const State& state : layer.states) read_parts(r, state.parts);
        }
    }
    for (const std::uint64_t mesh : skins) (void)skin_of(r, mesh);
    const std::lock_guard lock(l.mutex);
    if (l.folder == r.folder && l.folder_stamp == r.folder_stamp && l.reloads == r.reloads) {
        // what is there stays: a graph registered in memory wins over the project's
        for (const auto& [id, held] : r.pose_dbs) {
            if (l.pose_errors.erase(id)) ++l.grown;
            l.pose_reads.erase(id);
        }
        l.pose_dbs.merge(r.pose_dbs);
        std::erase_if(r.pose_db_bindings, [&](const auto& kv) { return r.pose_dbs.contains(kv.first.first); });
        l.pose_db_bindings.merge(r.pose_db_bindings);
        l.graphs.merge(r.graphs);
        l.clips.merge(r.clips);
        l.avatars.merge(r.avatars);
        l.masks.merge(r.masks);
        l.modifiers.merge(r.modifiers);
        l.catalogs.merge(r.catalogs);
        l.skins.merge(r.skins);
        l.clip_rigs.merge(r.clip_rigs);
    }
    r.pose_dbs.clear(); r.pose_db_bindings.clear();
    r.graphs.clear(); r.clips.clear(); r.avatars.clear(); r.masks.clear(); r.modifiers.clear(); r.catalogs.clear(); r.skins.clear(); r.clip_rigs.clear();
}

void take_skin(std::uint64_t mesh, const std::vector<std::string>& joints) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.skins.try_emplace(mesh, joints); }

namespace {
// What a list built in code may hold too: a figure's record has a bit for each part.
void keep_most(std::vector<MovePart>& parts, std::string_view whose) {
    if (parts.size() <= kMostParts) return;
    core::emit(core::Severity::Warning, "animation", std::string(whose) + " carries " + std::to_string(parts.size()) + " parts: the ones after the first " + std::to_string(kMostParts) + " are left out");
    parts.resize(kMostParts);
}
}  // namespace
namespace {
// What was built from a graph, and what could not be built: this graph may hold it now.
void forget_built(Library& l, std::uint64_t id) {
    std::erase_if(l.definitions, [id](const auto& kv) { return kv.second == nullptr || kv.first.first == id || kv.second->graph_id == id; });
}
}  // namespace
void register_graph(std::uint64_t id, const Graph& given) {
    Graph g = given;
    for (Layer& layer : g.layers) for (State& state : layer.states) keep_most(state.parts, "a state");
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    for (auto& world : l.worlds) world.second.state_graphs.erase(id);
    l.graphs[id] = std::move(g);
    forget_built(l, id);
}
void forget_graph(std::uint64_t id) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    for (auto& world : l.worlds) world.second.state_graphs.erase(id);
    l.graphs.erase(id);
    forget_built(l, id);
}
namespace {
// What stands where after an edit, worked out once for all figures that play the same.
struct Moved { std::shared_ptr<const Definition> from, to; detail::GraphPlaces places; };
const detail::GraphPlaces& places_between(std::list<Moved>& known, const std::shared_ptr<const Definition>& from, const std::shared_ptr<const Definition>& to) {
    for (const Moved& m : known) if (m.from == from && m.to == to) return m.places;
    known.push_back({from, to, detail::places_in(from->graph, to->graph)});
    return known.back().places;
}
// The Layer parts a figure plays, built from the library as it is now, each clock where its state stands now.
void renew_parts(Library& l, WorldState& ws, Instance& inst, MoveModifiers& m, const AnimatorState* state, bool matched, const detail::GraphEdit* own, std::list<Moved>& known) {
    const std::vector<Instance::PartLayer> before = inst.part_layers;
    std::vector<detail::StatePart> states;
    if (state != nullptr && inst.def->has_parts) state_parts(inst.def->graph, *state, matched, states);
    bind_moves(l, ws, &inst, m, states, nullptr, false);  // the legs of a gait are bound by the next tick or frame
    const auto part_at = [](const std::vector<Instance::PartLayer>& all, std::uint32_t serial, std::uint32_t part) -> std::shared_ptr<const Definition> {
        const auto it = std::ranges::find_if(all, [&](const Instance::PartLayer& p) { return p.serial == serial && p.part == part; });
        return it != all.end() ? it->def : nullptr;
    };
    std::vector<ModifierLayer> clocks;
    for (const ModifierLayer& was : m.layers) {
        ModifierLayer c = was;
        if (own != nullptr && c.serial == 0) c.part = detail::moved_key(*own, was.part, false);
        if (c.part == detail::kNoKey) continue;
        const std::shared_ptr<const Definition> a = part_at(before, was.serial, was.part), b = part_at(inst.part_layers, c.serial, c.part);
        if (a != nullptr && b != nullptr && a != b) {
            const detail::GraphPlaces& places = places_between(known, a, b);
            if (c.layer >= places.layers.size() || places.layers[c.layer] < 0 || !detail::move_states(c.state, places.states[c.layer])) continue;
            c.layer = static_cast<std::uint16_t>(places.layers[c.layer]);
        }
        clocks.push_back(c);
    }
    m.layers.clear();
    for (const ModifierLayer& c : clocks) m.layers.push_back(c);
    if (inst.played == nullptr) return;
    const auto played = std::ranges::find(before, inst.played, &Instance::PartLayer::def);
    const auto now = played != before.end() ? std::ranges::find_if(inst.part_layers, [&](const Instance::PartLayer& p) { return p.serial == played->serial && p.part == played->part; }) : inst.part_layers.end();
    inst.played = now != inst.part_layers.end() ? now->def : nullptr;
}
}  // namespace
void change_graph(ecs::World& world, std::uint64_t id, const Graph& given) {
    register_graph(id, given);
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const Graph& graph = l.graphs[id];
    WorldState& ws = l.worlds[world.id()];
    std::list<Moved> known;
    const detail::GraphPlaces none;
    for (auto& [entity, inst] : ws.instances) {
        if (!inst.def) continue;
        const bool own = inst.graph == id;
        if (!own && std::ranges::none_of(inst.part_layers, [id](const Instance::PartLayer& p) { return p.def->graph_id == id; })) continue;
        const ecs::Entity e = ecs::Entity::from_id(entity);
        const bool alive = world.alive(e);
        const std::shared_ptr<Definition> before = inst.def;
        if (own) {
            std::string error;
            std::set<std::string> reported;
            const Avatar* avatar = inst.avatar != 0 ? avatar_of(l, inst.avatar, error) : nullptr;
            inst.issues.clear();
            const std::vector<const Clip*> clips = clips_for(l, graph, inst.issues, reported);
            auto& shared = l.definitions[std::make_pair(id, inst.rig ^ (inst.avatar * 0x9E3779B97F4A7C15ull))];
            if (!shared) shared = define(l, graph, id, before->skeleton, avatar, clips, reported);
            inst.def = shared;
        }
        const detail::GraphPlaces& places = own ? places_between(known, before, inst.def) : none;
        const detail::GraphEdit edit{.id = id, .from = before->graph, .to = inst.def->graph, .places = places};
        const bool first = own && !before->has_parts && inst.def->has_parts && inst.ticks > 0;
        if (first && alive && !world.has<MoveModifiers>(e)) (void)world.add(e, ecs::type_id<MoveModifiers>());
        auto* s = alive ? world.get<AnimatorState>(e) : nullptr;
        if (own && s != nullptr && s->graph == id) detail::carry_state(edit.from, *inst.def, places, *s);
        auto* m = alive ? world.get<MoveModifiers>(e) : nullptr;
        if (m != nullptr && own && (m->states_of.id == id || (first && m->states_of.id == 0))) {
            detail::move_record(edit, *m);
            if (const auto told = ws.told.find(entity); told != ws.told.end() ? told->second.graph == id || (first && told->second.graph == 0) : first) detail::move_told(edit, ws.told[entity]);
        }
        if (m != nullptr) renew_parts(l, ws, inst, *m, s, matching(inst, world.get_read<MotionMatchState>(e)), own ? &edit : nullptr, known);
        else inst.played = nullptr;
        // the clips the last frame played, by their numbers now
        if (s != nullptr && !inst.playing.empty()) playing_clips(graph_played(inst), *s, 1, inst.playing);
        else inst.playing.clear();
    }
}
void register_clip(std::uint64_t id, const Clip& c) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.clips[id] = c; l.registered.insert(id); l.definitions.clear(); l.pose_db_bindings.clear(); l.crowd_bindings.clear(); l.crowd.clear(); }
void register_avatar(std::uint64_t id, const Avatar& a) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.avatars[id] = a; l.definitions.clear(); l.pose_db_bindings.clear(); }
void register_mask(std::uint64_t id, const AvatarMask& m) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.masks[id] = m; l.definitions.clear(); }
void register_modifier(std::uint64_t id, const MoveModifier& m) {
    auto kept = std::make_shared<MoveModifier>(m);
    keep_most(kept->parts, "a movement modifier");
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.modifiers[id] = std::move(kept);
}
void forget_modifier(std::uint64_t id) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.modifiers.erase(id); }
std::shared_ptr<const MoveModifier> modifier_asset(std::uint64_t id, std::string* error) {
    Library& l = lib();
    std::string why;
    const std::lock_guard lock(l.mutex);
    auto doc = modifier_of(l, id, why);
    if (error != nullptr) *error = std::move(why);
    return doc;
}
void register_skin(std::uint64_t mesh, std::vector<std::string> joints) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.skins[mesh] = std::move(joints); l.registered.insert(mesh); }
void unregister_avatar_skins(std::uint64_t avatar, std::span<const std::uint64_t> meshes) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    for (const auto id : meshes) { l.skins.erase(id); l.registered.erase(id); }
    l.avatars.erase(avatar);
    l.definitions.clear();
    std::erase_if(l.crowd_bindings, [avatar](const auto& item) { return item.first.second == avatar; });
}
void register_pose_database(std::uint64_t id, const PoseDatabase& db) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.pose_reads.erase(id); l.pose_errors.erase(id);
    l.pose_dbs[id] = std::make_shared<PoseDatabase>(db);
    l.registered.insert(id);
    std::erase_if(l.pose_db_bindings, [id](const auto& kv) { return kv.first.first == id; });
    for (auto& [w, ws] : l.worlds) for (auto& [eid, inst] : ws.instances) if (inst.mm_db_id == id) inst.mm_db_id = ~0ull;
}
std::array<float, 3> pose_horizons(std::uint64_t database) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto it = l.pose_dbs.find(database);
    return it != l.pose_dbs.end() ? it->second->horizons : PoseDatabase{}.horizons;
}
void set_name_resolver(NameOf n) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.name_of = std::move(n); }
NameOf name_resolver() { Library& l = lib(); const std::lock_guard lock(l.mutex); return l.name_of; }
void name_entities(const ecs::World& world, std::span<const ecs::Entity> entities, std::span<const std::string> names) {
    auto table = std::make_shared<EntityNames>();
    for (std::size_t i = 0; i < std::min(entities.size(), names.size()); ++i) table->insert_or_assign(entities[i].id(), names[i]);
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.worlds[world.id()].names = std::move(table);
}
void set_ground_probe(GroundProbe p) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.probe = std::move(p); }
void register_world_ground(WorldGround ground) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.world_ground = ground; }
void detail::register_foot_ground(DrawnGround ground, WorldGround statics) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.drawn_ground = ground;
    l.static_ground = statics;
}
void set_ground_relief(GroundReliefSource source) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.ground_relief = std::move(source); }
namespace {
bool probe_once(const ecs::World& world, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal, bool moving) {
    GroundProbe p;
    WorldGround own = nullptr;
    detail::DrawnGround drawn = nullptr;
    {
        Library& l = lib();
        const std::lock_guard lock(l.mutex);
        p = l.probe;
        own = l.world_ground;
        if (!own && !moving) own = l.static_ground;
        if (!own && moving) drawn = l.drawn_ground;
    }
    if (!p && own != nullptr) p = own(world);
    if (p) return p(from, to, hit, normal);
    if (!drawn) return false;
    const detail::FootArea area{mul(add(from, to), 0.5f), length(sub(to, from)) * 0.5f, {}};
    const auto frame = drawn(world, std::span(&area, 1), {});
    std::uint64_t body = 0;
    if (frame.probe) p = frame.probe({}, 0xffffffffu, body);
    return p && p(from, to, hit, normal);
}
}  // namespace
bool probe_ground(const ecs::World& world, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
    return probe_once(world, from, to, hit, normal, true);
}
bool detail::probe_static_ground(const ecs::World& world, Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
    return probe_once(world, from, to, hit, normal, false);
}
void set_preview_view(const ecs::World& world, LodProjector view) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.worlds[world.id()].preview = std::move(view);
}
void set_lod_view_source(LodViewSource source) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.lod_view = std::move(source); }
void set_viewer(Vec3 p) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.viewer = p; l.has_viewer = true; }
void set_voice_clock(VoiceClock clock) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.voice_clock = clock;
}

void set_shape_weight(BlendShapes& shapes, std::string_view name, float weight) {
    if (name.empty() || !std::isfinite(weight)) return;
    const auto id = schema::intern(name);
    for (auto& entry : shapes.weights) if (entry.name == id) { entry.weight = weight; return; }
    shapes.weights.push_back(ShapeWeight{id, weight});
}

float corrective_weight(const ShapeDriver& driver, Quat local, Quat rest) noexcept {
    const float degrees = qangle(qnormalize(qmul(qconj(rest), local))) * 57.295779513f;
    if (driver.start == driver.end) return degrees >= driver.end ? 1.0f : 0.0f;
    return std::clamp((degrees - driver.start) / (driver.end - driver.start), 0.0f, 1.0f);
}

void shape_weights(const ecs::World& w, ecs::Entity e, std::span<const schema::StringId> channels, std::span<float> weights) {
    if (channels.empty() || channels.size() != weights.size()) return;
    struct Owner { std::uint64_t id; const BlendShapes* shapes; };
    std::array<Owner, 64> owners;
    std::size_t count = 0;
    for (std::size_t i = 0; i < owners.size() && w.alive(e); ++i, e = ecs::parent_of(w, e)) {
        if (const auto* shapes = w.get_read<BlendShapes>(e)) owners[count++] = {e.id(), shapes};
    }
    if (!count) return;
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    auto apply = [&](const ShapeWeight& entry) {
        const auto it = std::ranges::find(channels, entry.name);
        if (it != channels.end()) weights[static_cast<std::size_t>(it - channels.begin())] = entry.weight;
    };
    while (count) {
        const auto& [id, shapes] = owners[--count];
        for (const auto& entry : shapes->animated) apply(entry);
        if (wi != l.worlds.end()) {
            const auto it = wi->second.shapes.find(id);
            if (it != wi->second.shapes.end()) for (const auto& entry : it->second.weights) apply(entry);
        }
        for (const auto& entry : shapes->weights) apply(entry);
    }
}

float shape_weight(const ecs::World& w, ecs::Entity e, std::string_view name, float initial) {
    const schema::StringId key{core::fnv1a64(name)};
    shape_weights(w, e, {&key, 1}, {&initial, 1});
    return initial;
}

void set_budget(const Budget& b) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.budget = b; }
Stats stats() noexcept { Library& l = lib(); const std::lock_guard lock(l.mutex); return l.stats; }
std::size_t kept_worlds() noexcept { Library& l = lib(); const std::lock_guard lock(l.mutex); return l.worlds.size(); }

void reset_system() {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.catalogs.clear();
    l.worlds.clear(); l.definitions.clear(); l.graphs.clear(); l.clips.clear(); l.avatars.clear(); l.masks.clear(); l.modifiers.clear(); l.skins.clear(); l.clip_rigs.clear(); l.warned.clear(); l.lost_tracks.clear();
    l.pose_dbs.clear(); l.pose_db_bindings.clear(); l.pose_reads.clear(); l.pose_errors.clear();
    l.crowd_bindings.clear(); l.crowd.clear();
    l.earlier_skins.clear(); l.registered.clear(); l.reloaded.clear();
    l.db.reset(); l.models.reset(); l.folder.clear(); l.stats = Stats{};
}

namespace {
void forget_world_id(std::uint64_t id) {
    if (Watcher* watcher = g_watcher.load(std::memory_order_acquire)) watcher->forget(id);
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    l.worlds.erase(id);
}
}  // namespace

void set_watcher(Watcher* watcher) noexcept { g_watcher.store(watcher, std::memory_order_release); }
void forget_world(const ecs::World& w) { forget_world_id(w.id()); }
static const schema::Registration g_world_hook{[] { ecs::on_world_destroy([](ecs::World& w) { forget_world(w); }); }};

std::shared_ptr<const Definition> definition_of(ecs::World& w, ecs::Entity e, std::vector<std::string>* issues) {
    Library& l = lib();
    const auto* a = w.get_read<Animator>(e);
    if (a == nullptr) { if (issues != nullptr) issues->push_back("no Animator"); return nullptr; }
    const auto* mm = w.get_read<MotionMatcher>(e);
    Rig rig;
    const auto lock = lock_to_bind(l, w, e, *a, mm, rig);
    Instance* inst = bind(l, w, l.worlds[w.id()], e, *a, mm, rig);
    if (issues != nullptr) { const Instance& i = l.worlds[w.id()].instances[e.id()]; issues->insert(issues->end(), i.issues.begin(), i.issues.end()); }
    return inst != nullptr ? inst->def : nullptr;
}

ecs::Entity bone_entity(ecs::World& w, ecs::Entity e, std::string_view slot) {
    Library& l = lib();
    const auto* a = w.get_read<Animator>(e);
    if (a == nullptr) return {};
    const auto* mm = w.get_read<MotionMatcher>(e);
    Rig rig;
    const auto lock = lock_to_bind(l, w, e, *a, mm, rig);
    Instance* inst = bind(l, w, l.worlds[w.id()], e, *a, mm, rig);
    if (inst == nullptr || !inst->entity_mode) return {};
    std::string bone(slot);
    std::string error;
    if (const Avatar* av = a->avatar.id != 0 ? avatar_of(l, a->avatar.id, error) : nullptr)
        for (const SlotBinding& sb : av->map) if (sb.slot == slot) { bone = sb.bone; break; }
    const int i = inst->def->skeleton.find(bone);
    return i >= 0 && static_cast<std::size_t>(i) < inst->bones.size() ? inst->bones[static_cast<std::size_t>(i)] : ecs::Entity{};
}

bool foot_contacts(ecs::World& w, ecs::Entity e, std::array<float, 2>& out) {
    out = {0, 0};
    const FootLock* lock = w.get_read<FootLock>(e);
    if (lock == nullptr) return false;
    if (lock->source == FootContactSource::Curves) { contacts_of(nullptr, {}, *lock, out); return true; }
    Library& l = lib();
    const std::lock_guard guard(l.mutex);
    const auto wi = l.worlds.find(w.id());
    if (wi == l.worlds.end()) return true;
    const auto it = wi->second.instances.find(e.id());
    if (it != wi->second.instances.end() && it->second.def) {
        const auto& inst = it->second;
        if (inst.last_mm_active) out = inst.mm_contacts;
        else contacts_of(&graph_played(inst), inst.playing, *lock, out, lock->enabled ? inst.stand_weight : 0.0f);
        for (std::size_t f = 0; f < 2; ++f) out[f] = out[f] * inst.legs.own_contact + inst.legs.contact[f];
    }
    return true;
}

Pose last_pose(const ecs::World& w, ecs::Entity e) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    if (wi == l.worlds.end()) return {};
    const auto it = wi->second.instances.find(e.id());
    if (it == wi->second.instances.end()) return {};
    const Instance& inst = it->second;
    const Pose& model = inst.samples->model;
    if (inst.ragdoll.empty() || model.size() != inst.samples->pose.size()) return inst.samples->pose;
    Pose out = model;  // physics moved the bones after the pose
    for (std::size_t b = 0; b < out.size(); ++b)
        if (const int parent = inst.def->skeleton.parents[b]; parent >= 0) out[b] = compose(inverse(model[static_cast<std::size_t>(parent)]), model[b]);
    return out;
}

namespace {
Bone world_bone_of(const Mat4& m) { return bone_of(m); }

// what hangs on a camera stays in its picture where it is
bool is_camera(const ecs::World& w, ecs::Entity e) { return w.has(e, core::fnv1a64("Camera")); }

// a motor keeps its capsule a skin above the ground, its picture and all below it stand on the ground: metres an entity is drawn lower
float gap_below(const WorldState& ws, const ecs::World& w, ecs::Entity e) {
    if (ws.gaps.empty()) return 0;
    float share = 1;
    for (int guard = 0; e.valid() && guard < 256 && !is_camera(w, e); ++guard, e = ecs::parent_of(w, e)) {
        if (const auto it = ws.lying.find(e.id()); it != ws.lying.end()) share *= it->second;
        if (const auto it = ws.gaps.find(e.id()); it != ws.gaps.end()) return it->second * share;
    }
    return 0;
}
// None before the first tick: in a scene being edited, and where a body still waits for its first step, it stands where it was placed.
void find_gaps(WorldState& ws) {
    ws.gaps.clear();
    ws.lying.clear();
    if (!ws.ticked) return;
    for (ecs::ChunkView& v : ws.queries->motors.chunks()) {
        const auto motors = v.get_read<physics::CharacterMotor>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) ws.gaps.emplace(v.entities()[r].id(), motors[r].drawn_on_ground ? std::max(0.0f, motors[r].skin) : 0.0f);
    }
}
Mat4 lower(Mat4 m, float gap) {
    m.m[13] -= gap;
    return m;
}
// what no pose, attachment or constraint placed below a motor
void lower_subtree(WorldState& ws, const ecs::World& w, ecs::Entity e, float gap) {
    if (const auto it = ws.lying.find(e.id()); it != ws.lying.end()) gap *= it->second;
    if (!ws.worlds.now.contains(e.id())) {
        if (ws.gaps.contains(e.id()) || is_camera(w, e)) return;
        ws.worlds.set(e.id(), lower(scene::world_of(w, e), gap));
        ws.lowered.emplace_back(e, gap);
    }
    for (const schema::EntityRef c : ecs::children_of(w, e)) lower_subtree(ws, w, ecs::Entity::from_id(c.id), gap);
}
void lower_bodies(WorldState& ws, const ecs::World& w) {
    JAGE_PROFILE_ZONE("animation.lower_bodies", "animation");
    for (const auto& [id, gap] : ws.gaps) {
        const auto e = ecs::Entity::from_id(id);
        if (gap == 0 || !w.alive(e)) continue;
        const float own = gap_below(ws, w, e);
        if (!ws.worlds.now.contains(id)) {
            ws.worlds.set(id, lower(scene::world_of(w, e), own));
            ws.lowered.emplace_back(e, own);
        }
        for (const schema::EntityRef c : ecs::children_of(w, e)) lower_subtree(ws, w, ecs::Entity::from_id(c.id), own);
    }
}

// the world matrix the frame shows: a presented one (a posed bone, an attachment, a constrained entity), else the transform's
Mat4 shown_world(const WorldState& ws, const ecs::World& w, ecs::Entity e) {
    if (const auto it = ws.worlds.now.find(e.id()); it != ws.worlds.now.end()) return it->second;
    return lower(scene::world_of(w, e), gap_below(ws, w, e));
}
Bone world_bone(const WorldState& ws, const ecs::World& w, ecs::Entity e) { return world_bone_of(shown_world(ws, w, e)); }

// "child/path:Component.field.x" below an animator: the entity by names, the field by the schema, an axis by its letter
Instance::Target resolve_target(const Naming& naming, const ecs::World& w, ecs::Entity root, std::string_view path) {
    Instance::Target t;
    const std::size_t colon = path.find(':');
    if (colon == std::string_view::npos) return t;
    ecs::Entity e = root;
    std::string_view rest = path.substr(0, colon);
    while (!rest.empty() && e.valid()) {
        const std::size_t slash = rest.find('/');
        const std::string_view name = rest.substr(0, slash);
        ecs::Entity found;
        for (const schema::EntityRef c : ecs::children_of(w, e)) if (name_of(naming, w, ecs::Entity::from_id(c.id)) == name) { found = ecs::Entity::from_id(c.id); break; }
        e = found;
        rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    }
    if (!e.valid()) return t;
    std::string_view spec = path.substr(colon + 1);
    const std::size_t dot = spec.find('.');
    const schema::Type* type = dot == std::string_view::npos ? nullptr : schema::find_type(spec.substr(0, dot));
    if (type == nullptr || !w.has(e, type->hash)) return t;
    t.e = e;
    t.type = type->hash;
    spec = spec.substr(dot + 1);
    const schema::Type* at = type;
    while (at != nullptr && !spec.empty()) {
        const std::size_t d = spec.find('.');
        const std::string_view part = spec.substr(0, d);
        spec = d == std::string_view::npos ? std::string_view() : spec.substr(d + 1);
        const schema::Field* f = nullptr;
        for (const schema::Field& x : at->fields) if (x.name == part) { f = &x; break; }
        if (f == nullptr) return t;
        t.offset += f->offset;
        t.kind = f->kind;
        at = f->kind == schema::Kind::Struct ? schema::find_type(f->type) : nullptr;
        if (at == nullptr && !spec.empty()) {
            // a component of a vector, quaternion or colour
            static constexpr std::string_view kAxes = "xyzw", kChannels = "rgba";
            const std::size_t i = spec.size() == 1 ? (kAxes.find(spec[0]) != std::string_view::npos ? kAxes.find(spec[0]) : kChannels.find(spec[0])) : std::string_view::npos;
            if (i == std::string_view::npos) return t;
            t.offset += static_cast<std::uint32_t>(i * 4);
            t.kind = schema::Kind::F32;
            t.ok = f->kind == schema::Kind::Vec2 || f->kind == schema::Kind::Vec3 || f->kind == schema::Kind::Vec4 || f->kind == schema::Kind::Quat || f->kind == schema::Kind::Color;
            return t;
        }
    }
    t.ok = at == nullptr && (t.kind == schema::Kind::F32 || t.kind == schema::Kind::F64 || t.kind == schema::Kind::Bool || t.kind == schema::Kind::I32 || t.kind == schema::Kind::U32 || t.kind == schema::Kind::I16 || t.kind == schema::Kind::U16 || t.kind == schema::Kind::I8 || t.kind == schema::Kind::U8);
    return t;
}

void write_value(void* base, const Instance::Target& t, float v) {
    auto* p = static_cast<std::uint8_t*>(base) + t.offset;
    switch (t.kind) {
        case schema::Kind::F32: std::memcpy(p, &v, 4); break;
        case schema::Kind::F64: { const double d = static_cast<double>(v); std::memcpy(p, &d, 8); break; }
        case schema::Kind::Bool: *reinterpret_cast<bool*>(p) = v > 0.5f; break;
        case schema::Kind::I32: case schema::Kind::U32: { const auto i = static_cast<std::int32_t>(jage::core::saturate_cast<long>(std::round(v))); std::memcpy(p, &i, 4); break; }
        case schema::Kind::I16: case schema::Kind::U16: { const auto i = static_cast<std::int16_t>(jage::core::saturate_cast<long>(std::round(v))); std::memcpy(p, &i, 2); break; }
        case schema::Kind::I8: case schema::Kind::U8: { const auto i = static_cast<std::int8_t>(jage::core::saturate_cast<long>(std::round(v))); std::memcpy(p, &i, 1); break; }
        default: break;
    }
}

// What a crowd member plays, for its group; false without a clip and an avatar.
bool crowd_member(Library& l, std::uint64_t entity, const CrowdMember& m, CrowdGroups::Member& out) {
    std::string error;
    const Clip* c = m.clip.id != 0 && m.avatar.id != 0 ? clip_of(l, m.clip.id, error) : nullptr;
    if (c == nullptr) return false;
    const long poses = jage::core::saturate_cast<long>(std::round(static_cast<double>(c->duration) * static_cast<double>(l.budget.crowd_pose_rate)));
    out = {entity, m.clip.id, m.avatar.id, m.phase, std::clamp<std::uint32_t>(static_cast<std::uint32_t>(poses), 1u, kMostPoses)};
    return true;
}
// The pose a member shows: its group's, before it has one the middle of its phase bucket.
CrowdGroups::Shown crowd_pose(const WorldState* ws, const CrowdGroups::Member& m) {
    CrowdGroups::Shown out;
    if (ws == nullptr || !ws->crowds.shown(m, out)) out = {crowd_key(m.clip, m.avatar, phase_bucket(m.phase, m.poses)), bucket_middle(m.phase, m.poses)};
    return out;
}

// the warp targets of an animator and its mover's Transform before the tick moves anything
WarpInput warp_input(ecs::World& w, ecs::Entity e) {
    WarpInput in;
    in.warp = w.get<MotionWarp>(e);
    if (in.warp == nullptr) return in;
    const ecs::Entity mover = in.warp->mover.id != 0 ? ecs::Entity::from_id(in.warp->mover.id) : e;
    if (!w.has<ecs::Parent>(mover)) in.origin = scene::find_scene_origin(w);
    if (const auto* t = w.alive(mover) ? w.get_read<scene::Transform>(mover) : nullptr) { in.position = t->position; in.rotation = t->rotation; in.scale = t->scale; }
    return in;
}

// Root motion: Apply moves the entity, Expose leaves the delta in RootMotion for a controller
void apply_root(const Animator& a, bool action, scene::Transform* t, const RootDelta& r) {
    // while a traversal action runs its systems alone move the character
    if (action || !a.apply_root_motion || a.root_motion_mode != RootMotionMode::Apply || t == nullptr) return;
    t->position = add(t->position, qrotate(t->rotation, mul(t->scale, r.position)));
    t->rotation = qnormalize(qmul(t->rotation, r.rotation));
}

void record_events(const Animator& a, AnimationEvents* events, std::uint32_t tick, const TickResult& r) {
    if (events == nullptr) return;
    events->events.clear();
    events->tick = tick;
    if (!a.fire_events) return;
    for (const FiredEvent& f : r.events) {
        AnimationEventRecord rec;
        rec.name = schema::intern(f.event->name);
        rec.float_value = f.event->float_value;
        rec.int_value = f.event->int_value;
        if (!f.event->string_value.empty()) rec.string_value = schema::intern(f.event->string_value);
        rec.layer = f.layer;
        rec.state = f.state;
        rec.time = f.clip_time;
        rec.weight = f.weight;
        events->events.push_back(rec);
    }
}

// the clips' property curves at the tick, written into the fields they name (tier A, in the work's order)
std::uint32_t write_properties(const Naming& naming, ecs::World& w, ecs::Entity e, Instance& inst, const AnimatorState& s, std::size_t start_layer) {
    evaluate_properties(*inst.def, s, inst.props, start_layer);
    constexpr std::string_view prefix = ":BlendShapes.";
    auto* shapes = w.get<BlendShapes>(e);
    if (shapes) shapes->animated.clear();
    auto animate = [&](std::string_view name, float weight) {
        if (!shapes) {
            (void)w.add(e, ecs::type_id<BlendShapes>());
            shapes = w.get<BlendShapes>(e);
        }
        if (!shapes) return;
        const auto id = schema::intern(name);
        for (auto& v : shapes->animated) if (v.name == id) { v.weight = weight; return; }
        shapes->animated.push_back(ShapeWeight{id, weight});
    };
    for (std::size_t i = 0; i < inst.def->graph.parameters.size(); ++i) {
        const std::string_view key = inst.def->graph.parameters[i].name;
        if (key.starts_with(prefix)) animate(key.substr(prefix.size()), parameter(*w.get_read<AnimatorState>(e), static_cast<int>(i)));
    }
    std::uint32_t written = 0;
    for (const PropertyValue& pv : inst.props) {
        const std::string_view path = *pv.path;
        if (path.starts_with(prefix)) { animate(path.substr(prefix.size()), pv.value); ++written; continue; }
        auto it = inst.targets.find(*pv.path);
        if (it == inst.targets.end()) {
            it = inst.targets.emplace(*pv.path, resolve_target(naming, w, e, *pv.path)).first;
            if (!it->second.ok) inst.issues.push_back("property " + *pv.path + ": no such entity or field");
        }
        const Instance::Target& t = it->second;
        if (!t.ok || !w.alive(t.e)) continue;
        void* base = w.get(t.e, t.type);
        if (base == nullptr) continue;
        write_value(base, t, pv.value);
        if (t.type == ecs::type_id<scene::Transform>()) if (auto* tr = w.get<scene::Transform>(t.e)) tr->rotation = qnormalize(tr->rotation);
        ++written;
    }
    // a contact curve the playing clips no longer carry reads as lifted, so a state without it lets a locked foot go
    if (auto* fl = w.get<FootLock>(e); fl != nullptr && fl->source == FootContactSource::Curves) {
        const std::size_t at[2] = {offsetof(FootLock, left_contact), offsetof(FootLock, right_contact)};
        auto side_of = [&](const Instance::Target& t) { return !t.ok || !(t.e == e) || t.type != ecs::type_id<FootLock>() ? -1 : t.offset == at[0] ? 0 : t.offset == at[1] ? 1 : -1; };
        bool owned[2] = {false, false}, fed[2] = {false, false};
        for (const auto& kv : inst.targets) if (const int side = side_of(kv.second); side >= 0) owned[side] = true;
        for (const PropertyValue& pv : inst.props) if (const auto it = inst.targets.find(*pv.path); it != inst.targets.end()) if (const int side = side_of(it->second); side >= 0) fed[side] = true;
        if (owned[0] && !fed[0]) fl->left_contact = 0;
        if (owned[1] && !fed[1]) fl->right_contact = 0;
    }
    return written;
}

std::uint32_t tag_bit(const PoseDatabase& db, schema::StringId tag) {
    for (std::size_t i = 0; i < std::min<std::size_t>(db.tags.size(), 32); ++i) if (!db.tags[i].empty() && core::fnv1a64(db.tags[i]) == tag.hash) return 1u << i;
    return 0;
}
struct MmTickCounters {
    std::atomic<std::uint32_t> active{0}, searches{0}, jumps{0}, pruned{0}, scanned{0};
    std::atomic<std::int64_t> search_ns{0};
};

DistanceInput distance_input(ecs::World& w, ecs::Entity e, double dt) {
    auto* match = w.get<DistanceMatch>(e);
    if (match == nullptr) return {};
    const auto* t = w.get_read<scene::Transform>(e);
    const auto* motion = w.get_read<CapsuleMotion>(e);
    const scene::SceneOrigin* origin = !w.has<ecs::Parent>(e) ? scene::find_scene_origin(w) : nullptr;
    return {match, t ? t->position : Vec3{}, motion ? motion->velocity : Vec3{}, static_cast<float>(dt), origin};
}

// Shared tier A step for Animator + optional MotionMatcher (used by both tick_world and step_animator).
void tick_animator_entity(Instance& inst, const Animator& anim, AnimatorState& anim_state, const MotionMatcher* matcher,
                          MotionMatchState* mm_state, double dt, TickResult& r, WarpInput* warp, MmTickCounters* counters, DistanceInput distance, bool action, SearchSeen* seen,
                          const MoveModifiers* moves = nullptr, const detail::ModifierDocs& docs = {}, float step_rate = 1) {
    const double dt_scaled = dt * static_cast<double>(anim.speed), base_rate = action ? 1 : static_cast<double>(step_rate);
    const bool has_graph = !inst.def->graph.layers.empty();
    const bool mm_enabled = !action && matcher != nullptr && mm_state != nullptr && matcher->enabled && inst.mm_db && !inst.mm_db->frames.empty();

    if (has_graph) tick(moves != nullptr ? take_of(inst, *moves, docs, 1).first : *inst.def, anim_state, dt_scaled, action || anim.apply_root_motion, r, warp, mm_enabled, distance, base_rate);
    else {
        if (distance.match != nullptr) distance.match->state = -1;
        ++anim_state.tick;
    }
    if (!mm_enabled || (distance.match != nullptr && distance.match->state >= 0)) {
        if (mm_state != nullptr && mm_state->active) {
            mm_state->active = false;
            ++mm_state->jump_serial;
        }
        return;
    }

    JAGE_PROFILE_ZONE("animation.motion_match", "animation");
    if (counters != nullptr) counters->active.fetch_add(1, std::memory_order_relaxed);
    const PoseDatabase& db = *inst.mm_db;

    // Reset state on database switch or re-entry from graph mode.
    if (mm_state->database != inst.mm_db_id || !mm_state->active) {
        mm_state->database = inst.mm_db_id;
        mm_state->clip_index = -1;
        mm_state->previous_clip_index = -1;
        mm_state->clip_time = LoopTime{};
        mm_state->previous_clip_time = LoopTime{};
        mm_state->search_cooldown = 0.0f;
        mm_state->active = true;
        ++mm_state->jump_serial;
    }

    const std::int32_t old_clip = mm_state->clip_index;
    const LoopTime old_time = mm_state->clip_time;
    mm_state->previous_clip_index = old_clip;
    mm_state->previous_clip_time = old_time;

    double remaining_s = 0.0;
    std::int32_t cur_frame = -1;
    bool run_out = false;
    if (old_clip >= 0 && static_cast<std::size_t>(old_clip) < db.clips.size()) {
        const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(old_clip)];
        const Clip& clip = db.clips[static_cast<std::size_t>(old_clip)];
        const double inv_dur = ci.duration > 1e-6f ? (1.0 / static_cast<double>(ci.duration)) : 0.0;
        LoopTime next_lt = advanced(old_time, loop_step(dt_scaled * base_rate * inv_dur));
        if (!ci.loop) {
            run_out = next_lt.loops < 0 || next_lt.loops >= 1;
            if (next_lt.loops < 0) next_lt = LoopTime{0, 0};
            else if (next_lt.loops >= 1) next_lt = LoopTime{1, 0};
        }
        mm_state->clip_time = next_lt;
        const double span = loop_difference(next_lt, old_time);
        const double u0 = local_time(old_time);
        const float t0 = static_cast<float>(u0 * static_cast<double>(ci.duration));
        const float t1 = static_cast<float>((u0 + span) * static_cast<double>(ci.duration));
        if (anim.apply_root_motion && !clip.motion.empty()) {
            const RootDelta rd = root_motion(clip, t0, t1);
            r.root.position = add(r.root.position, rd.position);
            r.root.rotation = qnormalize(qmul(r.root.rotation, rd.rotation));
        }
        std::vector<const ClipEvent*> evs;
        events_between(clip, t0, t1, evs);
        for (const ClipEvent* e : evs) r.events.push_back(FiredEvent{e, 0, static_cast<std::int16_t>(old_clip), e->time, 1.0f});
        const float cur_s = static_cast<float>(local_time(next_lt) * static_cast<double>(ci.duration));
        cur_frame = database_frame_at(db, old_clip, cur_s);
        run_out = run_out || (!ci.loop && cur_frame >= 0 && db.frames[static_cast<std::size_t>(cur_frame)].selectable == 0);
        remaining_s = ci.loop ? 1.0 : std::max(0.0, static_cast<double>(ci.duration) - static_cast<double>(cur_s));
    }

    mm_state->search_cooldown = std::max(0.0f, mm_state->search_cooldown - static_cast<float>(dt));
    const bool near_end = old_clip >= 0 && static_cast<std::size_t>(old_clip) < db.clip_infos.size()
                          && !db.clip_infos[static_cast<std::size_t>(old_clip)].loop && remaining_s < 0.10;
    // what the modifiers ask for, the highest first: one tag set each
    std::array<std::uint32_t, kMostModifiers> asked{};
    std::size_t asks = 0;
    std::uint32_t tags = matcher->tag_mask | matcher->playing_tags;
    if (moves != nullptr) {
        std::uint32_t serial = 0;
        for (const TakesAsk& ask : moves->takes) {
            const std::uint32_t bit = tag_bit(db, ask.tag);
            if (bit == 0) continue;
            if ((asks == 0 || ask.serial != serial) && asks < asked.size()) { serial = ask.serial; ++asks; }
            asked[asks - 1] |= bit;
            tags |= bit;
        }
    }
    PoseSearchParams sp;
    sp.tag_mask = matcher->tag_mask;
    sp.playing_tags = matcher->playing_tags;
    sp.kind_tags = matcher->kind_tags;
    sp.kinds_only = matcher->kinds_only;
    sp.from_start = matcher->from_start;
    sp.asked_turn = matcher->asked_turn;
    // the tags that let a take play have left with it: what follows is chosen by its pose too
    run_out = run_out && sp.takes(db.clip_infos[static_cast<std::size_t>(old_clip)].tag_mask, tags);
    const bool need_search = old_clip < 0 || tags != mm_state->last_tag_mask || near_end || mm_state->search_cooldown <= 0.0f;

    if (need_search) {
        const core::Nanoseconds t0 = core::now();
        std::array<float, kFeatureDim> query{};
        const std::span<const TrajectoryPoint> traj(matcher->trajectory.data(), matcher->trajectory.size());
        build_pose_query(db, cur_frame, traj, query);
        sp.pose_weight = matcher->pose_weight;
        sp.trajectory_weight = matcher->trajectory_weight;
        sp.continuing_bias = matcher->continuing_bias;
        sp.current_clip = old_clip;
        sp.current_frame = cur_frame;
        sp.run_out = run_out;
        if (seen != nullptr) *seen = {true, run_out, old_clip, cur_frame, sp.tag_mask, sp.playing_tags};
        PoseSearchResult res;
        for (std::size_t i = 0; i < asks && res.frame_index < 0; ++i) {
            PoseSearchParams own = sp;
            own.tag_mask = (sp.tag_mask & sp.kind_tags) | asked[i];
            own.playing_tags = 0;
            res = search_pose_database(db, query, own);
            if (!goes_the_way(db, query, res.frame_index)) res = {};
            else if (seen != nullptr) seen->tags = own.tag_mask, seen->playing_tags = 0;
        }
        if (res.frame_index < 0) res = search_pose_database(db, query, sp);
        if (counters != nullptr) {
            counters->searches.fetch_add(1, std::memory_order_relaxed);
            counters->pruned.fetch_add(res.blocks_pruned, std::memory_order_relaxed);
            counters->scanned.fetch_add(res.blocks_scanned, std::memory_order_relaxed);
            counters->search_ns.fetch_add(core::now() - t0, std::memory_order_relaxed);
        }
        if (res.frame_index >= 0 && res.clip_index >= 0) {
            const bool is_continuation = (res.clip_index == old_clip) && (cur_frame >= 0) && (std::abs(res.frame_index - cur_frame) <= 2);
            if (!is_continuation) {
                const PoseDbClipInfo& nci = db.clip_infos[static_cast<std::size_t>(res.clip_index)];
                const double norm = nci.duration > 1e-6f ? static_cast<double>(res.time) / static_cast<double>(nci.duration) : 0.0;
                mm_state->clip_index = res.clip_index;
                mm_state->clip_time = loop_time(norm);
                mm_state->previous_clip_index = res.clip_index;
                // a tick before its start for a take that begins here: the pose stage goes on backwards from the start
                mm_state->previous_clip_time = advanced(mm_state->clip_time, loop_step(nci.duration > 1e-6f ? -dt_scaled * base_rate / static_cast<double>(nci.duration) : 0.0));
                ++mm_state->jump_serial;
                if (counters != nullptr) counters->jumps.fetch_add(1, std::memory_order_relaxed);
            }
            mm_state->last_cost = res.cost;
        }
        mm_state->search_cooldown = std::clamp(matcher->search_interval, 0.0f, 1.0f);
        mm_state->last_tag_mask = tags;
    }

    if (mm_state->clip_index >= 0 && static_cast<std::size_t>(mm_state->clip_index) < db.clip_infos.size()) {
        const PoseDbClipInfo& ci = db.clip_infos[static_cast<std::size_t>(mm_state->clip_index)];
        const Clip& clip = db.clips[static_cast<std::size_t>(mm_state->clip_index)];
        const float cur_s = static_cast<float>(local_time(mm_state->clip_time) * static_cast<double>(ci.duration));
        const std::int32_t fi = database_frame_at(db, mm_state->clip_index, cur_s);
        const std::uint8_t fb = (fi >= 0 && static_cast<std::size_t>(fi) < db.frames.size()) ? db.frames[static_cast<std::size_t>(fi)].foot_contacts : 0u;
        bool has_l = false, has_r = false;
        const bool l_down = clip_marker_contact(clip, cur_s, "plant.L", "lift.L", has_l) > 0.5f;
        const bool r_down = clip_marker_contact(clip, cur_s, "plant.R", "lift.R", has_r) > 0.5f;
        const bool lp = has_l ? l_down : ((fb & 1u) != 0);
        const bool rp = has_r ? r_down : ((fb & 2u) != 0);
        mm_state->foot_contacts = static_cast<std::uint8_t>((lp ? 1u : 0u) | (rp ? 2u : 0u));
    } else {
        mm_state->foot_contacts = 0u;
    }
}
}  // namespace

// What this world simulates itself on a networked client: replication marks the ghost's root.
static bool simulated(const ecs::World& w, ecs::Entity e) {
    static constexpr ecs::TypeId mark = core::fnv1a64("Simulated");
    for (int guard = 0; e.valid() && guard < 64; ++guard, e = ecs::parent_of(w, e)) if (w.has(e, mark)) return true;
    return false;
}

namespace {
struct FramePlaced { std::uint32_t constraints = 0; bool new_cycles = false; };
bool end_past(WorldState& ws);
FramePlaced place_presented(Library& l, WorldState& ws, ecs::World& w, const Watcher* rewinds);
}  // namespace

static void map_leg(GroundState& g, std::size_t i, const auto& point, const auto& direction) {
    if (i < g.feet.size()) {
        auto& f = g.feet[i];
        f.point = point(f.point);
        f.from = point(f.from);
        f.normal = direction(f.normal);
    }
    if (i < g.steps.size()) {
        auto& s = g.steps[i];
        for (auto* v : {&s.at, &s.from, &s.probed, &s.point, &s.bare, &s.tread}) *v = point(*v);
        for (auto* v : {&s.normal, &s.bare_normal, &s.pace, &s.along, &s.fit, &s.want}) *v = direction(*v);
    }
}

void tick_world(ecs::World& w, double dt, bool replay) {
    JAGE_PROFILE_ZONE("animation.tick", "animation");
    Library& l = lib();
    const core::Nanoseconds start = core::now();
    Naming naming;
    WorldState* wsp = nullptr;
    {
        const std::lock_guard lock(l.mutex);
        take_pose_reads(l);
        wsp = &l.worlds[w.id()];
        wsp->ticked = true;
        naming = naming_of(l, *wsp);
        // instances of entities that went
        std::erase_if(wsp->instances, [&](const auto& kv) { return !w.alive(ecs::Entity::from_id(kv.first)); });
        std::erase_if(wsp->early, [&](const auto& kv) { return !w.alive(ecs::Entity::from_id(kv.first)) || w.has<AnimatorState>(ecs::Entity::from_id(kv.first)); });
    }
    WorldState& ws = *wsp;
    if (ws.rewound) {
        const std::lock_guard lock(l.mutex);
        if (end_past(ws)) {  // what reads the last frame in this tick finds the live one
            (void)place_presented(l, ws, w, nullptr);
            ws.worlds.end();
        }
    }
    ++ws.step;
    Watcher* const watcher = g_watcher.load(std::memory_order_acquire);
    if (dt > 0) ws.tick_seconds = static_cast<float>(dt);
    if (!ws.origin) ws.origin = std::make_unique<scene::OriginWatch>(w);
    const bool origin_moved = ws.origin->moved();
    if (origin_moved && watcher != nullptr) watcher->origin_moved(w.id(), *ws.origin);
    if (origin_moved)
        for (auto& [id, inst] : ws.instances) {
            inst.history.position = ws.origin->map(inst.history.position);
            inst.history.rotation = ws.origin->map_rotation(inst.history.rotation);
            for (SpringState& st : inst.springs) {
                for (Vec3& p : st.position) p = ws.origin->map(p);
                for (Vec3& p : st.previous) p = ws.origin->map(p);
                st.root.t = ws.origin->map(st.root.t);
                st.stepped.t = ws.origin->map(st.stepped.t);
            }
            if (inst.body) {
                for (auto& f : inst.body->fades) f.world.t = ws.origin->map(f.world.t);
                for (auto& h : inst.body->held) { h.world.t = ws.origin->map(h.world.t); h.bend = ws.origin->map(h.bend); }
            }
            auto& ground = inst.ik.ground;
            ground.root = ws.origin->map(ground.root);
            for (std::size_t i = 0; i < std::max(ground.feet.size(), ground.steps.size()); ++i)
                map_leg(ground, i, [&](Vec3 v) { return ws.origin->map(v); }, [&](Vec3 v) { return ws.origin->map_direction(v); });
            for (ArmSwing& s : inst.posture.swings) {
                s.elbow = ws.origin->map(s.elbow), s.hand = ws.origin->map(s.hand), s.shoulder = ws.origin->map(s.shoulder);
                s.elbow_speed = ws.origin->map_direction(s.elbow_speed), s.hand_speed = ws.origin->map_direction(s.hand_speed);
            }
            inst.gait.drawn.lead = ws.origin->map_direction(inst.gait.drawn.lead);
            for (Vec3& set : inst.gait.drawn.set) set = ws.origin->map_direction(set);
            for (Bone* b : {&inst.stood.body, &inst.stood.floor_at}) b->t = ws.origin->map(b->t), b->r = ws.origin->map_rotation(b->r);
            for (detail::FigureGait::Passed& p : inst.gait.passed) p.clips = ws.origin->map_direction(p.clips), p.way = ws.origin->map_direction(p.way);
            for (auto& support : inst.supports) if (support.body != 0) {
                support.at.t = ws.origin->map(support.at.t);
                support.at.r = ws.origin->map_rotation(support.at.r);
            }
            for (FootLockState& fl : inst.locks) {
                fl.position = ws.origin->map(fl.position);
                fl.rotation = ws.origin->map_rotation(fl.rotation);
                const Quat basis = ws.origin->map_rotation({});
                fl.turn = qmul(qmul(basis, fl.turn), qconj(basis));
                fl.offset = ws.origin->map_direction(fl.offset);
                fl.normal = ws.origin->map_direction(fl.normal);
                fl.toe = ws.origin->map(fl.toe);
                fl.ground = ws.origin->map(fl.ground);
            }
        }
    // dressing (tier A, on server and client alike): a character whose Appearance changed gets its part entities
    {
        std::erase_if(ws.dressed, [&](const auto& kv) {
            if (w.alive(ecs::Entity::from_id(kv.first))) return false;
            for (const ecs::Entity part : kv.second) if (w.alive(part)) ecs::destroy_subtree(w, part);
            return true;
        });
        ecs::Query aq(w, ecs::QueryDesc{{ecs::type_id<Appearance>()}, {}, {}, {}, false});
        ws.dress.clear();
        for (ecs::ChunkView& v : aq.chunks()) {
            const std::span<const Appearance> apps = v.get_read<Appearance>();
            for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && apps[r].applied != apps[r].revision + 1) ws.dress.push_back(v.entities()[r]);
        }
        for (const ecs::Entity e : ws.dress) {
            std::string error;
            if (!assemble_appearance(w, e, error)) core::emit(core::Severity::Warning, "animation", "appearance: " + error);
            if (auto* app = w.get<Appearance>(e)) app->applied = app->revision + 1;
            std::vector<ecs::Entity>& parts = ws.dressed[e.id()];
            parts.clear();
            for (const schema::EntityRef c : ecs::children_of(w, e)) {
                const auto* n = w.get_read<scene::EntityName>(ecs::Entity::from_id(c.id));
                if (n != nullptr && schema::intern_text(n->name).starts_with("part:")) parts.push_back(ecs::Entity::from_id(c.id));
            }
        }
    }
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<Animator>()}, {}, {}, {}, false});
    std::vector<ecs::Entity>& ents = ws.ents;
    ents.clear();
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && (!replay || simulated(w, v.entities()[r]))) ents.push_back(v.entities()[r]);
    // the tier A components an animator lacks are added before any job reads them
    for (const ecs::Entity e : ents) {
        if (!w.has<AnimatorState>(e)) (void)place_state(w, e);
        for (const ecs::TypeId t : {ecs::type_id<RootMotion>(), ecs::type_id<AnimationEvents>()}) if (!w.has(e, t)) (void)w.add(e, t);
        if (w.has<MotionMatcher>(e) && !w.has<MotionMatchState>(e)) (void)w.add(e, ecs::type_id<MotionMatchState>());
    }
    // the rigs of animators seen for the first time, named outside the library's lock (the name resolver takes the host's)
    std::map<std::uint64_t, Rig> rigs;  // new animators only: empty in the steady state
    {
        std::vector<ecs::Entity>& fresh = ws.fresh;
        fresh.clear();
        {
            const std::lock_guard lock(l.mutex);
            for (const ecs::Entity e : ents) {
                const auto* a = w.get_read<Animator>(e);
                const auto* mm = w.get_read<MotionMatcher>(e);
                if (a != nullptr && a->enabled && !bound(l, ws, e, *a, mm != nullptr ? mm->database.id : 0)) fresh.push_back(e);
            }
        }
        for (const ecs::Entity e : fresh) { Rig& r = rigs[e.id()]; collect_rig(naming, w, e, r.skeleton, r.bones); }
    }
    const auto moves_root = [](const Animator& a) { return a.apply_root_motion && a.root_motion_mode == RootMotionMode::Apply; };
    std::vector<Work>& work = ws.work;
    work.clear();
    {
        const std::lock_guard lock(l.mutex);
        take_parts(l);
        for (const ecs::Entity e : ents) {
            auto* a = w.get<Animator>(e);
            if (a == nullptr) continue;
            if (!a->enabled) {  // it fires none, and those of its last tick are not told again
                if (const auto* events = w.get_read<AnimationEvents>(e); events != nullptr && !events->events.empty()) w.get<AnimationEvents>(e)->events.clear();
                continue;
            }
            const auto* mm = w.get_read<MotionMatcher>(e);
            const auto rig = rigs.find(e.id());
            if (rig == rigs.end() && !bound(l, ws, e, *a, mm != nullptr ? mm->database.id : 0)) continue;  // dropped since by another thread: the next tick names it
            Rig none;
            Instance* inst = bind(l, w, ws, e, *a, mm, rig != rigs.end() ? rig->second : none);
            if (inst == nullptr) continue;
            if (moves_root(*a)) scene::lead_transform(w, e);
            const auto* moves = w.get_read<MoveModifiers>(e);
            if (!replay && inst->ticks < 2) ++inst->ticks;
            const float step_rate = moves != nullptr ? moves->step_rate : 1.0f;
            if (moves != nullptr && moves->active.empty()) moves = nullptr;
            if (moves != nullptr) bind_moves(l, ws, inst, *moves, {}, nullptr, false);
            work.push_back(Work{e, inst, a, w.get<AnimatorState>(e), mm, w.get<MotionMatchState>(e), w.get<RootMotion>(e), w.get<AnimationEvents>(e), w.get<scene::Transform>(e), warp_input(w, e), distance_input(w, e, dt), traversal_active(w, e), moves, step_rate});
        }
        l.stats.animators = static_cast<std::uint32_t>(ents.size());
    }
    std::atomic<std::uint32_t> fired{0};
    MmTickCounters mm_counters;
    auto run = [&](std::size_t begin, std::size_t end) {
        thread_local TickResult r;
        for (std::size_t i = begin; i < end; ++i) {
            Work& wk = work[i];
            r.root = RootDelta{};
            r.events.clear();
            tick_animator_entity(*wk.inst, *wk.animator, *wk.state, wk.matcher, wk.mm_state, dt, r, wk.warp.warp != nullptr ? &wk.warp : nullptr, &mm_counters, wk.distance, wk.action, watcher != nullptr ? &wk.search : nullptr, wk.moves, {&ws.modifier_docs}, wk.step_rate);
            if (wk.root != nullptr) { wk.root->delta_position = r.root.position; wk.root->delta_rotation = r.root.rotation; }
            record_events(*wk.animator, wk.events, wk.state->tick, r);
            fired.fetch_add(static_cast<std::uint32_t>(r.events.size()), std::memory_order_relaxed);
            apply_root(*wk.animator, wk.action, wk.transform, r.root);
        }
    };
    if (work.size() > 16 && jobs::started()) {
        jobs::ParallelForDesc pd;
        pd.name = "animation-tick";
        pd.subsystem = "animation";
        pd.count = work.size();
        pd.batch = 8;
        pd.fn = run;
        jobs::Counter done;
        pd.signal = &done;
        jobs::parallel_for(pd);
        jobs::wait(done);
    } else run(0, work.size());
    for (const Work& wk : work) if (moves_root(*wk.animator)) (void)scene::follow_transform(w, wk.e);
    for (const Work& wk : work) step_interactions(w, wk.e, dt);
    if (watcher != nullptr && watcher->ticks(w, ents, [&](ecs::Entity e) { return name_of(naming, w, e); }, replay)) {
        JAGE_PROFILE_ZONE("animation.rewind", "animation");
        for (const Work& wk : work) {
            if (!watcher->watches(w.id(), wk.e)) continue;
            const bool matching = wk.mm_state != nullptr && wk.mm_state->active;
            watcher->ticked(w.id(), TickSeen{wk.e, ws.step, ws.tick_seconds, wk.inst->def, *wk.state, matching ? wk.matcher : nullptr, matching ? wk.mm_state : nullptr, wk.inst->mm_db, wk.search, wk.events, w.get_read<MoveModifiers>(wk.e)});
        }
    }
    // property curves land in their fields on the main thread, in the animators' order
    std::uint32_t written = 0;
    for (Work& wk : work) if (wk.inst->def->has_properties || w.has<BlendShapes>(wk.e)) {
        const auto* mm = w.get_read<MotionMatchState>(wk.e);
        written += write_properties(naming, w, wk.e, *wk.inst, *w.get_read<AnimatorState>(wk.e), (mm && mm->active) ? 1u : 0u);
    }
    // crowd members advance their phase on the fixed step (tier A, hashed like any component)
    std::uint32_t crowd = 0;
    if (!replay) {
        ecs::Query cq(w, ecs::QueryDesc{{ecs::type_id<CrowdMember>()}, {}, {}, {}, false});
        const std::lock_guard lock(l.mutex);
        for (ecs::ChunkView& v : cq.chunks()) {
            const std::span<CrowdMember> members = v.get<CrowdMember>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r)) continue;
                CrowdMember& m = members[r];
                std::string error;
                const Clip* c = m.clip.id != 0 ? clip_of(l, m.clip.id, error) : nullptr;
                if (c == nullptr || c->duration <= 0) continue;
                m.phase = crowd_phase_after(m.phase, dt, m.speed, c->duration);
                ++crowd;
            }
        }
    }
    const std::lock_guard lock(l.mutex);
    l.stats.crowd = crowd;
    l.stats.properties = written;
    l.stats.ticked = static_cast<std::uint32_t>(work.size());
    l.stats.events = fired.load();
    l.stats.mm_active = mm_counters.active.load();
    l.stats.mm_searches = mm_counters.searches.load();
    l.stats.mm_jumps = mm_counters.jumps.load();
    l.stats.mm_blocks_pruned = mm_counters.pruned.load();
    l.stats.mm_blocks_scanned = mm_counters.scanned.load();
    l.stats.mm_search_ns = mm_counters.search_ns.load();
    l.stats.tick_ns = core::now() - start;
    core::counter("animators", "animation", l.stats.animators);
    core::counter("anim-tick-ns", "animation", l.stats.tick_ns);
    core::counter("animation.mm_searches", "animation", l.stats.mm_searches);
    core::counter("animation.mm_jumps", "animation", l.stats.mm_jumps);
    core::counter("animation.mm_blocks_pruned", "animation", l.stats.mm_blocks_pruned);
}

namespace {
float read_value(const void* base, const Instance::Target& t) {
    const auto* p = static_cast<const std::uint8_t*>(base) + t.offset;
    const auto as = [p]<class T>(T v) { std::memcpy(&v, p, sizeof v); return static_cast<float>(v); };
    switch (t.kind) {
        case schema::Kind::F32: return as(0.0f);
        case schema::Kind::F64: return as(0.0);
        case schema::Kind::Bool: return *reinterpret_cast<const bool*>(p) ? 1.0f : 0.0f;
        case schema::Kind::I32: return as(std::int32_t{});
        case schema::Kind::U32: return as(std::uint32_t{});
        case schema::Kind::I16: return as(std::int16_t{});
        case schema::Kind::U16: return as(std::uint16_t{});
        case schema::Kind::I8: return as(std::int8_t{});
        case schema::Kind::U8: return as(std::uint8_t{});
        default: return 0;
    }
}
// The strength the component field of a document holds on a figure, 0 to 1; 0 without the component.
float followed_strength(const Naming& naming, const ecs::World& w, ecs::Entity e, const StrengthSource& from) {
    const Instance::Target t = resolve_target(naming, w, e, ":" + from.component + "." + from.field);
    const void* base = t.ok ? w.get_read(e, t.type) : nullptr;
    const float share = base != nullptr ? (read_value(base, t) - from.from) / (from.to - from.from) : 0.0f;
    return std::isfinite(share) ? std::clamp(share, 0.0f, 1.0f) : 0.0f;
}

bool matching(const Instance& inst, const MotionMatchState* mm) {
    return mm != nullptr && mm->active && inst.mm_db && mm->clip_index >= 0 && static_cast<std::size_t>(mm->clip_index) < inst.mm_db->clips.size();
}
// What of the figure's own movement its modifiers go by: the feet on the ground, the place in a pair of steps and whose take plays.
void read_steps(const MoveWork& wk, const detail::ModifierDocs& docs, detail::FigureTick& in) {
    const Instance& inst = *wk.inst;
    double phase = 0;
    if (matching(inst, wk.mm_state)) {
        const auto clip = static_cast<std::size_t>(wk.mm_state->clip_index);
        const float seconds = static_cast<float>(local_time(wk.mm_state->clip_time) * static_cast<double>(inst.mm_db->clip_infos[clip].duration));
        in.feet = static_cast<std::uint8_t>(wk.mm_state->foot_contacts & 3u);
        if (detail::steps_at(inst.mm_db->clips[clip], seconds, in.speed, phase)) in.phase = static_cast<float>(phase);
        for (const TakesAsk& ask : wk.moves->takes)
            if ((inst.mm_db->clip_infos[clip].tag_mask & tag_bit(*inst.mm_db, ask.tag)) != 0) { in.recorded = ask.serial; break; }
        return;
    }
    thread_local std::vector<PlayingClip> playing;
    const auto [d, serial] = take_of(inst, *wk.moves, docs, 1);
    if (wk.state != nullptr) playing_clips(d, *wk.state, 1, playing);
    else playing.clear();
    if (wk.lock != nullptr && wk.lock->source == FootContactSource::Curves) in.feet = static_cast<std::uint8_t>((wk.lock->left_contact > 0.5f ? 1 : 0) | (wk.lock->right_contact > 0.5f ? 2 : 0));
    else in.feet = static_cast<std::uint8_t>((marker_contact(d, playing, "plant.L", "lift.L") > 0.5f ? 1 : 0) | (marker_contact(d, playing, "plant.R", "lift.R") > 0.5f ? 2 : 0));
    float most = 0;
    for (const PlayingClip& c : playing) if (c.weight > most && detail::steps_at(d.clips[static_cast<std::size_t>(c.clip)], c.time, in.speed, phase)) { most = c.weight; in.phase = static_cast<float>(phase); }
    if (serial == 0) return;
    float own = 0, all = 0;
    for (std::size_t m = 0; m < d.motion_clip.size(); ++m) if (d.graph.motions[m].clip != inst.def->graph.motions[m].clip)
        for (const PlayingClip& c : playing) if (c.clip == d.motion_clip[m]) own += c.weight;
    for (const PlayingClip& c : playing) all += c.weight;
    if (own > 0.5f * all) in.recorded = serial;
}

// The clips that move the figure's legs: the take that plays, or those of the graph's base layer.
void base_clips(const Definition& played, const Instance& inst, const AnimatorState* state, const MotionMatchState* mm, float matched_seconds, const DistanceMatch* distance, float alpha, float speed, std::vector<detail::BaseClip>& out) {
    out.clear();
    if (matching(inst, mm)) { out.push_back({&inst.mm_db->clips[static_cast<std::size_t>(mm->clip_index)], 1, matched_seconds, speed, false}); return; }
    if (state == nullptr) return;
    thread_local std::vector<PlayingClip> playing;
    playing_clips(played, *state, alpha, playing);
    const bool by_distance = distance != nullptr && distance->enabled && distance->state >= 0;
    for (const PlayingClip& c : playing) {
        const State* const s = by_distance ? &played.graph.layers[0].states[static_cast<std::size_t>(c.state)] : nullptr;
        out.push_back({&played.clips[static_cast<std::size_t>(c.clip)], c.weight, c.time, c.rate * speed, c.timed || (s != nullptr && (c.state == distance->state || !s->distance.empty()))});
    }
}
float matched_seconds(const Instance& inst, const MotionMatchState* mm) {
    return matching(inst, mm) ? static_cast<float>(local_time(mm->clip_time) * static_cast<double>(inst.mm_db->clip_infos[static_cast<std::size_t>(mm->clip_index)].duration)) : 0.0f;
}
// The foot falls of those clips, found once for all figures that play them; the caller holds the library.
void find_foot_falls(WorldState& ws, Instance& inst, const MoveModifiers& m, const AnimatorState* state, const MotionMatchState* mm) {
    detail::FigureGait& g = inst.gait;
    if (g.legs.empty()) return;
    const auto keep = [&](const std::shared_ptr<const void>& owner, const Clip& clip, const ClipBinding& binding, const Skeleton& sk, const std::vector<int>& feet) {
        auto& own = g.steps[&clip];
        if (own.steps != nullptr && !own.owner.owner_before(owner) && !owner.owner_before(own.owner)) return;
        WorldState::StepsOf& kept = ws.clip_steps[&clip];
        if (kept.steps == nullptr || kept.owner.lock() != owner || kept.feet != feet) kept = {owner, feet, std::make_shared<const ClipSteps>(find_steps(clip, binding, sk, feet))};
        own = {owner, kept.steps};
    };
    if (matching(inst, mm)) {
        const auto i = static_cast<std::size_t>(mm->clip_index);
        if (inst.mm_bindings != nullptr) keep(inst.mm_db, inst.mm_db->clips[i], (*inst.mm_bindings)[i], inst.mm_retarget ? inst.mm_db->skeleton : inst.def->skeleton, inst.mm_retarget ? g.source_feet : g.feet);
        return;
    }
    if (state == nullptr) return;
    const Definition& d = take_of(inst, m, {&ws.modifier_docs}, 1).first;
    std::shared_ptr<const Definition> owner = inst.def;
    for (const Instance::PartLayer& p : inst.part_layers) if (p.def.get() == &d) owner = p.def;
    thread_local std::vector<PlayingClip> playing;
    playing_clips(d, *state, 1, playing);
    for (const PlayingClip& c : playing) keep(owner, d.clips[static_cast<std::size_t>(c.clip)], d.bindings[static_cast<std::size_t>(c.clip)], d.skeleton, g.feet);
}

double wrapped(double v) { return v - std::floor(v); }
// The clocks of the layers go on; one in step keeps to the figure's foot falls and makes a difference up over a few ticks.
// The looped clip of a layer that goes by the figure's own foot falls; null: the layer has a clock of its own.
const Clip* clip_in_step(const LayerPart& p, const Definition& d, const MoveModifiers& m) {
    return p.in_step && p.graph.id == 0 && !d.clips.empty() && d.clips[0].settings.loop && m.phase >= 0 ? &d.clips[0] : nullptr;
}
// What the layers that move a leg by a clock of their own leave to a computed gait.
float left_to_gait(const Instance& inst, const MoveModifiers& m, std::span<const detail::WorkingPart> parts) {
    float left = 1;
    for (const detail::WorkingPart& w : parts) {
        if (w.part->kind != layer_kind() || w.weight <= 0) continue;
        const auto& p = *static_cast<const LayerPart*>(w.part->fields.get());
        const Definition* d = p.mode == LayerMode::Replace ? part_layer(inst, w) : nullptr;
        if (d == nullptr) continue;
        double at = 0;
        if (const Clip* clip = clip_in_step(p, *d, m); clip != nullptr && step_phase(*clip, 0, at)) continue;
        const bool all = d->masks.size() < 2 || d->masks[1].empty();
        float legs = all ? 1.0f : 0.0f;
        if (!all) for (const int foot : inst.gait.feet) if (foot >= 0) legs = std::max(legs, d->masks[1][static_cast<std::size_t>(foot)]);
        left *= 1 - std::clamp(w.weight * std::clamp(p.weight.at(w.strength), 0.0f, 1.0f) * legs, 0.0f, 1.0f);
    }
    return left;
}
void step_layers(const MoveWork& wk, const std::vector<detail::WorkingPart>& parts, float dt, float before) {
    MoveModifiers& m = *wk.moves;
    thread_local AnimatorState small;
    thread_local TickResult result;
    thread_local std::vector<ModifierLayer> kept;
    kept.clear();
    if (wk.inst == nullptr) {  // the clocks stand with the animator, those of parts that went are dropped
        for (const ModifierLayer& c : m.layers) if (std::ranges::any_of(parts, [&](const detail::WorkingPart& w) { return w.serial == c.serial && w.index == c.part; })) kept.push_back(c);
    } else for (const detail::WorkingPart& w : parts) {
        const Definition* d = w.part->kind == layer_kind() ? part_layer(*wk.inst, w) : nullptr;
        if (d == nullptr) continue;
        const auto& p = *static_cast<const LayerPart*>(w.part->fields.get());
        bool fresh = false;
        part_state(*d, m, w, *wk.inst->def, wk.state, wk.speed, small, fresh);
        result.events.clear();
        const Clip* clip = clip_in_step(p, *d, m);
        double own = 0;
        if (clip != nullptr && step_phase(*clip, static_cast<float>(local_time(small.layers[1].time) * static_cast<double>(clip->duration)), own)) {
            AnimatorLayerState& ls = small.layers[1];
            double go = before >= 0 && !fresh ? wrapped(static_cast<double>(m.phase) - static_cast<double>(before)) : 0;
            if (go > 0.5) go = 0;
            const double off = wrapped(static_cast<double>(m.phase) - own - go + 0.5) - 0.5;
            const float at = static_cast<float>(local_time(ls.time) * static_cast<double>(clip->duration));
            const float to = seconds_after(*clip, at, fresh ? wrapped(static_cast<double>(m.phase) - own) : std::max(0.0, go + off * 0.25));
            const LoopTime old = ls.time;
            ls.time = advanced(old, loop_step(static_cast<double>(to - at) / static_cast<double>(clip->duration)));
            ls.previous_time = fresh ? ls.time : old;
        } else {
            const float speed = wk.animator != nullptr ? wk.animator->speed : 1.0f;
            tick(*d, small, static_cast<double>(dt * speed * std::max(0.0f, p.speed.at(w.strength))), false, result, nullptr, true);
        }
        for (std::size_t i = 1; i < small.layers.size(); ++i) kept.push_back({w.serial, w.index, static_cast<std::uint16_t>(i), small.layers[i]});
        if (wk.events == nullptr || w.weight <= 0) continue;
        for (const FiredEvent& f : result.events) {
            AnimationEventRecord rec;
            rec.name = schema::intern(f.event->name);
            rec.float_value = f.event->float_value;
            rec.int_value = f.event->int_value;
            if (!f.event->string_value.empty()) rec.string_value = schema::intern(f.event->string_value);
            rec.time = f.clip_time;
            rec.weight = f.weight * w.weight;
            wk.events->events.push_back(rec);
        }
    }
    m.layers.clear();
    for (const ModifierLayer& c : kept) m.layers.push_back(c);
}
}  // namespace

namespace {
constexpr double kShownSeconds = 1;  // a signal stays for readers that come once a frame
// After a live tick: what this machine has said of its figures, brought to what works on them now.
void tell_shown(Library& l, const ecs::World& w, WorldState& ws, double dt) {
    ws.heard += dt;
    if (ws.told.empty() && ws.shown.empty() && ws.move_work.empty()) return;
    thread_local std::vector<PartEvent> events;
    thread_local std::vector<SignalShown> fresh_ones;
    events.clear();
    fresh_ones.clear();
    const auto show = [&](ecs::Entity e) {
        for (const PartEvent& ev : events) fresh_ones.push_back({0, e, ev.name, ev.value, ev.weight, ev.kind == AnimationEventKind::Start});
        events.clear();
    };
    for (const MoveWork& wk : ws.move_work) {
        const auto [it, fresh] = ws.told.try_emplace(wk.e.id());
        it->second.looked = true;
        const bool loud = wk.inst != nullptr && wk.animator->fire_events;
        detail::tell_parts(it->second, *wk.moves, {&ws.modifier_docs}, wk.states.get(), wk.state, loud, !fresh || (wk.inst != nullptr && wk.inst->ticks > 1), events);
        show(wk.e);
    }
    for (auto it = ws.told.begin(); it != ws.told.end();) {  // nothing lies on it any more, or it is not stepped, or gone
        const ecs::Entity e = ecs::Entity::from_id(it->first);
        if (!std::exchange(it->second.looked, false)) {
            detail::tell_ends(it->second, events);
            show(e);
        }
        it = w.alive(e) ? std::next(it) : ws.told.erase(it);
    }
    const std::lock_guard lock(l.mutex);
    ws.shown.erase(ws.shown.begin(), std::ranges::find_if(ws.shown, [&](const WorldState::Shown& s) { return s.until > ws.heard; }));
    for (SignalShown& s : fresh_ones) {
        s.number = ++l.signals;
        ws.shown.push_back({s, ws.heard + kShownSeconds});
    }
}
}  // namespace

std::vector<SignalShown> signals_shown(const ecs::World& w, std::uint64_t after) {
    Library& l = lib();
    std::vector<SignalShown> out;
    const std::lock_guard lock(l.mutex);
    const auto it = l.worlds.find(w.id());
    if (it == l.worlds.end()) return out;
    for (const WorldState::Shown& s : it->second.shown) if (s.signal.number > after) out.push_back(s.signal);
    return out;
}

void turn_with_floors(const ecs::World& w, MoveModifiers& m);
void against_floor(const ecs::World& w, ecs::Entity e, MoveModifiers& m, std::uint64_t id, float yaw);
void tick_modifiers(ecs::World& w, double dt, bool replay) {
    Library& l = lib();
    WorldState* wsp = nullptr;
    Naming naming;
    {
        const std::lock_guard lock(l.mutex);
        wsp = &l.worlds[w.id()];
        naming = naming_of(l, *wsp);
    }
    WorldState& ws = *wsp;
    for (const Work& wk : ws.work) if (wk.inst->def->has_parts && w.alive(wk.e) && !w.has<MoveModifiers>(wk.e)) (void)w.add(wk.e, ecs::type_id<MoveModifiers>());
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<MoveModifiers>()}, {}, {}, {}, false});
    std::vector<ecs::Entity>& ents = ws.ents;
    ents.clear();
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) ents.push_back(v.entities()[r]);
    std::vector<MoveWork>& work = ws.move_work;
    work.clear();
    if (ents.empty()) {
        if (!replay) tell_shown(l, w, ws, dt);
        return;
    }
    JAGE_PROFILE_ZONE("animation.modifiers", "animation");
    {
        const std::lock_guard lock(l.mutex);
        thread_local std::vector<detail::StatePart> states;
        for (const ecs::Entity e : ents) {
            const auto* m = w.get_read<MoveModifiers>(e);
            if (replay && !simulated(w, e)) continue;
            const auto it = ws.instances.find(e.id());
            const auto* animator = w.get_read<Animator>(e);
            // what a figure does follows from its components alone: an animator that is off leaves nothing here to go by after a load
            const bool works = animator != nullptr && animator->enabled && it != ws.instances.end() && it->second.def != nullptr;
            Instance* inst = works ? &it->second : nullptr;
            const bool parts = (works && inst->def->has_parts) || m->states_of.id != 0;
            if (m->active.empty() && m->follows.empty() && m->clock == 0 && m->step_rate == 1 && !parts) continue;
            const auto told = [](const auto& p) { return p.works != 0; };
            const auto* state = w.get_read<AnimatorState>(e);
            const auto* mm = w.get_read<MotionMatchState>(e);
            MoveWork wk{.e = e, .inst = inst, .animator = animator, .state = state, .mm_state = mm, .lock = w.get_read<FootLock>(e)};
            wk.graph = works ? (inst->def->has_parts ? inst->graph : 0) : state != nullptr && state->graph == m->states_of.id ? m->states_of.id : 0;
            wk.states = state_graph(l, ws, inst, wk.graph);
            wk.before = m->states_of.id == wk.graph ? wk.states : std::ranges::any_of(m->states, told) ? state_graph(l, ws, inst, m->states_of.id) : nullptr;
            wk.matching = works ? matching(*inst, mm) : mm != nullptr && mm->active && mm->clip_index >= 0;
            states.clear();
            if (wk.states != nullptr && state != nullptr) state_parts(*wk.states, *state, wk.matching, states);
            bind_moves(l, ws, inst, *m, states, w.get_read<FootPlacement>(e));
            if (inst != nullptr) find_foot_falls(ws, *inst, *m, state, mm);
            float most = 0;
            for (const auto& id : m->follows) {
                const auto doc = ws.modifier_docs.find(id.id);
                if (doc == ws.modifier_docs.end() || doc->second == nullptr || doc->second->strength_from.empty()) continue;
                wk.followed.push_back({id.id, followed_strength(naming, w, e, doc->second->strength_from)});
                most = std::max(most, wk.followed.back().strength);
            }
            if (m->active.empty() && m->clock == 0 && m->step_rate == 1 && !parts && most <= 0) continue;
            const bool ends = !works && animator != nullptr && (std::ranges::any_of(m->active, told) || std::ranges::any_of(m->states, told));
            if ((works || ends) && animator->fire_events) wk.events = w.get<AnimationEvents>(e);
            if (ends) wk.own = w.get<AnimatorState>(e);
            if (inst != nullptr && !inst->gait.legs.empty()) {
                const Bone stands = world_bone_of(scene::world_of(w, e));
                wk.scale = std::abs(stands.s.y), wk.facing = stands.r;
            }
            if (works && wk.states != nullptr && std::ranges::any_of(state->layers, [](const AnimatorLayerState& ls) { return ls.entries != ls.noted; })) wk.own = w.get<AnimatorState>(e);
            wk.moves = w.get<MoveModifiers>(e);
            wk.physical = w.get_read<PhysicalAnimation>(e);
            turn_with_floors(w, *wk.moves);
            const auto* motion = w.get_read<CapsuleMotion>(e);
            wk.moved = moved_by(animator, motion, traversal_active(w, e));
            wk.distance = w.get_read<DistanceMatch>(e);
            if (motion != nullptr) wk.speed = flat(motion->velocity), wk.velocity = motion->velocity;
            else if (const auto* root = w.get_read<RootMotion>(e); root != nullptr && dt > 0) wk.speed = flat(root->delta_position) / static_cast<float>(dt);
            work.push_back(std::move(wk));
        }
    }
    const auto run = [&](std::size_t begin, std::size_t end) {
        thread_local std::vector<detail::StatePart> states;
        thread_local std::vector<detail::WorkingPart> parts;
        thread_local std::vector<detail::LayerNow> layers;
        thread_local MoveEffect effect;
        for (std::size_t i = begin; i < end; ++i) {
            MoveWork& wk = work[i];
            detail::FigureTick in{.dt = static_cast<float>(dt), .speed = wk.speed, .works = wk.inst != nullptr, .graph = wk.graph, .before = wk.before.get(), .followed = wk.followed};
            in.falls = wk.physical != nullptr;
            in.lies = in.falls && (wk.physical->limp || wk.physical->rising);
            states.clear();
            layers.clear();
            if (wk.inst != nullptr) read_steps(wk, {&ws.modifier_docs}, in);
            if (wk.states != nullptr && wk.state != nullptr) {
                state_parts(*wk.states, *wk.state, wk.matching, states);
                layer_states(*wk.states, *wk.state, wk.matching, layers);
            }
            in.states = states;
            in.layers = layers;
            const float before = wk.moves->phase;
            parts.clear();
            detail::step_modifiers(*wk.moves, {&ws.modifier_docs, &ws.replaced_docs}, in, parts, effect);
            wk.puts = effect.puts;
            wk.fall = effect.fall;
            step_layers(wk, parts, in.dt, before);
            thread_local detail::FigureGait no_legs;
            if (wk.inst == nullptr || wk.inst->gait.legs.empty()) detail::step_clock(*wk.moves, no_legs, {}, {}, {.dt = in.dt, .moved = wk.moved});
            else {
                thread_local std::vector<detail::BaseClip> base;
                base_clips(take_of(*wk.inst, *wk.moves, {&ws.modifier_docs}, 1).first, *wk.inst, wk.state, wk.mm_state, matched_seconds(*wk.inst, wk.mm_state), wk.distance, 1, wk.animator != nullptr ? wk.animator->speed : 1.0f, base);
                float reach = 0;
                for (const GaitLeg& leg : wk.inst->gait.legs) reach = std::max(reach, leg.length);
                detail::step_clock(*wk.moves, wk.inst->gait, parts, base, {.dt = in.dt, .moved = wk.moved, .velocity = wk.velocity, .speed = wk.speed, .leg = reach * wk.scale, .share = left_to_gait(*wk.inst, *wk.moves, parts), .facing = wk.facing});
            }
            if (wk.inst != nullptr && wk.own != nullptr) for (AnimatorLayerState& ls : wk.own->layers) ls.noted = ls.entries;
            if (effect.events.empty()) continue;
            const bool ended = wk.inst == nullptr && wk.own != nullptr;
            if (ended) ++wk.own->tick;  // events or not: each machine chooses for itself whether the figure fires them
            if (wk.events == nullptr) continue;
            if (ended) wk.events->tick = wk.own->tick;
            for (const PartEvent& ev : effect.events) wk.events->events.push_back(record_of(ev));
        }
    };
    if (work.size() > 16 && jobs::started()) {
        jobs::ParallelForDesc pd;
        pd.name = "animation-modifiers";
        pd.subsystem = "animation";
        pd.count = work.size();
        pd.batch = 8;
        pd.fn = run;
        jobs::Counter done;
        pd.signal = &done;
        jobs::parallel_for(pd);
        jobs::wait(done);
    } else run(0, work.size());
    for (const MoveWork& wk : work) {
        for (const PutAsk& put : wk.puts)
            if (const auto doc = modifier_asset(put.modifier); doc != nullptr && detail::put_on(*wk.moves, put.modifier, *doc, {.strength = put.strength, .direction = put.direction, .seed = put.seed}, false))
                against_floor(w, wk.e, *wk.moves, put.modifier, put.direction);
        if (wk.fall.no_body)
            for (const ActiveModifier& a : wk.moves->active) {
                if (a.serial != wk.fall.serial) continue;
                if (const std::lock_guard lock(l.mutex); !l.no_bodies.insert(a.modifier.id).second) continue;
                core::emit(core::Severity::Warning, "animation", "movement modifier " + detail::asset_text(a.modifier.id) + " throws its figure down, but the figure has no physical assembly: it staggers and stays up. Give it a PhysicalAnimation, or leave the part \"fall\" out");
            }
        if (!wk.fall.drops && !wk.fall.rises) continue;
        auto& body = *w.get<PhysicalAnimation>(wk.e);
        if (wk.fall.drops) body.brace = wk.fall.brace, body.limp = true, body.get_up = false;
        else if (body.limp) body.get_up = true;
    }
    if (!replay) {
        tell_shown(l, w, ws, dt);
        ws.replaced_docs.clear();
    }
    core::counter("animation.modifiers", "animation", static_cast<std::int64_t>(work.size()));
}

std::vector<PartOnFigure> parts_on(const ecs::World& w, ecs::Entity e) {
    std::vector<PartOnFigure> out;
    const auto* m = w.alive(e) ? w.get_read<MoveModifiers>(e) : nullptr;
    if (m == nullptr) return out;
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto world = l.worlds.find(w.id());
    if (world == l.worlds.end()) return out;
    const WorldState& ws = world->second;
    const detail::ModifierDocs docs{&ws.modifier_docs};
    const auto of = ws.instances.find(e.id());
    const Instance* inst = of != ws.instances.end() && of->second.def ? &of->second : nullptr;
    std::vector<detail::StatePart> states;
    if (const auto* s = w.get_read<AnimatorState>(e); s != nullptr && inst != nullptr && inst->def->has_parts) state_parts(inst->def->graph, *s, matching(*inst, w.get_read<MotionMatchState>(e)), states);
    std::vector<detail::WorkingPart> parts, others;
    detail::working_parts(*m, docs, states, 1, parts);
    std::uint32_t plays = inst != nullptr ? take_of(*inst, *m, docs, 1).second : 0;
    for (const ActiveModifier& a : m->active) if (plays == 0 && a.recorded > 0.5f) plays = a.serial;
    const auto asset_of = [&](std::uint32_t serial) { const auto a = std::ranges::find(m->active, serial, &ActiveModifier::serial); return a != m->active.end() ? a->modifier.id : 0; };
    const auto share = [](const detail::WorkingPart& p) { return p.weight * std::clamp(static_cast<const LayerPart*>(p.part->fields.get())->weight.at(p.strength), 0.0f, 1.0f); };
    // every bone the lower one moves is the upper one's alone
    const auto hides = [&](const detail::WorkingPart& upper, const detail::WorkingPart& lower) {
        const Definition *over = part_layer(*inst, upper), *under = part_layer(*inst, lower);
        if (over == nullptr || under == nullptr || static_cast<const LayerPart*>(upper.part->fields.get())->mode != LayerMode::Replace || share(upper) < 0.99f) return false;
        const auto at = [](const Definition& d, std::size_t bone) { return d.masks.size() > 1 && !d.masks[1].empty() ? d.masks[1][bone] : 1.0f; };
        for (std::size_t b = 0; b < inst->def->skeleton.size(); ++b) if (at(*under, b) > 0 && at(*over, b) < 0.99f) return false;
        return true;
    };
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const detail::WorkingPart& p = parts[i];
        PartOnFigure row{.modifier = p.of, .part = p.index, .kind = p.part->kind, .strength = p.strength, .weight = p.weight, .rests = p.rests};
        const auto covered = [&](std::uint64_t by) { row.rests = PartRests::Covered; row.by = by; };
        if (p.rests == PartRests::BesideTake) row.by = p.of;
        if (p.rests == PartRests::WaitsInGroup) if (const MoveModifier* own = docs.find(p.of)) for (const ActiveModifier& a : m->active)
            if (const MoveModifier* doc = docs.find(a.modifier.id); doc != nullptr && a.modifier.id != p.of && !a.leaving && a.to > 0 && doc->group == own->group) row.by = a.modifier.id;
        if (p.rests == PartRests::Works && inst != nullptr) {
            if (p.part->kind == layer_kind()) for (std::size_t j = i + 1; j < parts.size() && row.by == 0; ++j)
                if (parts[j].part->kind == layer_kind() && hides(parts[j], p)) covered(parts[j].of);
            if (p.part->kind == takes_kind() && plays != 0 && plays != p.serial) covered(asset_of(plays));
            if (p.part->kind == gait_kind() && left_to_gait(*inst, *m, parts) < 0.01f) {
                for (const detail::WorkingPart& o : parts) if (o.part->kind == layer_kind() && left_to_gait(*inst, *m, {&o, 1}) < 0.01f) covered(o.of);
            } else if (p.part->kind == gait_kind()) {
                std::array<LegGait, kMostLegs> with, without;
                others.clear();
                for (const detail::WorkingPart& o : parts) if (&o != &p && o.part->kind == gait_kind() && o.weight > 0) others.push_back(o);
                if (!others.empty() && detail::legs_at_work(inst->gait, others, without)) {
                    others.push_back(p);
                    if (detail::legs_at_work(inst->gait, others, with) && with == without) covered(others.front().of);
                }
            }
        }
        out.push_back(row);
    }
    for (const ActiveModifier& a : m->active) if (const MoveModifier* doc = docs.find(a.modifier.id))
        for (std::size_t i = 0; i < doc->parts.size(); ++i)
            if (doc->parts[i].kind == nullptr || !doc->parts[i].enabled) out.push_back({.modifier = a.modifier.id, .part = static_cast<std::uint32_t>(i), .kind = doc->parts[i].kind, .rests = PartRests::Off});
    return out;
}

bool put_modifier(ecs::World& w, ecs::Entity e, std::uint64_t id, const PutOptions& options) {
    if (!w.alive(e) || !std::isfinite(options.strength) || !std::isfinite(options.direction)) return false;
    const auto doc = modifier_asset(id);
    if (doc == nullptr || (!w.has<MoveModifiers>(e) && !w.add(e, ecs::type_id<MoveModifiers>()))) return false;
    auto* m = w.get<MoveModifiers>(e);
    if (doc->strength_from.empty()) return detail::put_on(*m, id, *doc, options, false);
    if (std::ranges::none_of(m->follows, [id](const auto& f) { return f.id == id; })) m->follows.push_back({id});
    return true;
}
namespace {
std::atomic<FloorOf>& floors() { static std::atomic<FloorOf> f{nullptr}; return f; }
float yaw_of(const ecs::World& w, ecs::Entity e) {
    const Vec3 ahead = qrotate(world_bone_of(scene::world_of(w, e)).r, Vec3{0, 0, 1});
    return core::detmath::atan2f(ahead.x, ahead.z) * 57.2957795f;
}
// How far a floor has turned about the upright; one that tips over keeps what it had, for nobody stands on it.
float turn_of(const ecs::World& w, ecs::Entity floor, float before) {
    const Quat r = world_bone_of(scene::world_of(w, floor)).r;
    return qrotate(r, Vec3{0, 1, 0}).y > 0.5f ? 2 * core::detmath::atan2f(r.y, r.w) * 57.2957795f : before;
}
}  // namespace
void set_floor_of(FloorOf floor) noexcept { floors().store(floor, std::memory_order_release); }
void turn_with_floors(const ecs::World& w, MoveModifiers& m) {
    for (ActiveModifier& a : m.active)
        if (const ecs::Entity floor = ecs::Entity::from_id(a.on.id); a.on.id != 0 && w.alive(floor)) a.turned = turn_of(w, floor, a.turned);
}
// A way just given, `yaw` in the world, is kept against the moving floor its figure stands on.
void against_floor(const ecs::World& w, ecs::Entity e, MoveModifiers& m, std::uint64_t id, float yaw) {
    ActiveModifier* a = detail::find_active(m, id);
    if (a == nullptr || a->direction != yaw) return;  // `again` left what lay there
    const FloorOf floor_of = floors().load(std::memory_order_acquire);
    const ecs::Entity floor = floor_of != nullptr ? floor_of(w, e) : ecs::Entity{};
    a->on.id = floor.valid() ? floor.id() : 0;
    a->turned = floor.valid() ? turn_of(w, floor, 0) : 0;
    a->direction = yaw - a->turned;
}
bool react(ecs::World& w, ecs::Entity e, std::uint64_t id, const Vec3& way, const ReactOptions& options) {
    if (!w.alive(e) || !std::isfinite(way.x) || !std::isfinite(way.z)) return false;
    const float yaw = way.x != 0 || way.z != 0 ? core::detmath::atan2f(way.x, way.z) * 57.2957795f : yaw_of(w, e) + 180;
    if (!put_modifier(w, e, id, {.strength = options.strength, .direction = yaw, .seed = options.seed})) return false;
    auto& m = *w.get<MoveModifiers>(e);
    against_floor(w, e, m, id, yaw);
    return detail::find_active(m, id) != nullptr;
}
bool react_from(ecs::World& w, ecs::Entity e, std::uint64_t id, const Vec3& place, const ReactOptions& options) {
    if (!w.alive(e)) return false;
    constexpr float kNear = 0.05f;  // metres: under the figure
    Vec3 way = sub(world_bone_of(scene::world_of(w, e)).t, place);
    way.y = 0;
    return react(w, e, id, length(way) < kNear ? Vec3{} : way, options);
}
bool break_off(ecs::World& w, ecs::Entity e) {
    const auto* seen = w.get_read<MoveModifiers>(e);
    if (seen == nullptr) return true;
    if (!seen->pace.can(MoveAbility::Dodge)) return false;
    for (std::size_t i = 0; i < seen->active.size(); ++i) {
        const auto doc = !seen->active[i].leaving ? modifier_asset(seen->active[i].modifier.id) : nullptr;
        if (doc != nullptr && detail::ends_itself(*doc)) (void)detail::take_off(*w.get<MoveModifiers>(e), seen->active[i].modifier.id, *doc);
    }
    return true;
}
bool set_modifier_strength(ecs::World& w, ecs::Entity e, std::uint64_t id, float strength) {
    const auto* seen = w.get_read<MoveModifiers>(e);
    const ActiveModifier* a = seen != nullptr ? detail::find_active(*seen, id) : nullptr;
    if (a == nullptr || a->leaving || a->follows || !std::isfinite(strength)) return false;
    const float to = std::clamp(strength, 0.0f, 1.0f);
    if (a->strength != to) detail::find_active(*w.get<MoveModifiers>(e), id)->strength = to;
    return true;
}
bool take_modifier(ecs::World& w, ecs::Entity e, std::uint64_t id) {
    const auto* seen = w.get_read<MoveModifiers>(e);
    if (seen == nullptr) return false;
    const bool follows = std::ranges::any_of(seen->follows, [id](const auto& f) { return f.id == id; });
    if (!follows && detail::find_active(*seen, id) == nullptr) return false;
    auto* m = w.get<MoveModifiers>(e);
    for (std::size_t i = m->follows.size(); i-- > 0;) if (m->follows[i].id == id) (void)m->follows.erase(&m->follows[i]);
    const auto doc = modifier_asset(id);
    if (doc != nullptr) return detail::take_off(*m, id, *doc) || follows;
    for (std::size_t i = m->active.size(); i-- > 0;) if (m->active[i].modifier.id == id) (void)m->active.erase(&m->active[i]);
    return true;
}

bool step_animator(ecs::World& w, ecs::Entity e, double dt) {
    if (w.has<MotionMatcher>(e) && !w.has<MotionMatchState>(e)) (void)w.add(e, ecs::type_id<MotionMatchState>());
    Library& l = lib();
    Instance* inst = nullptr;
    Naming naming;
    {
        const auto* a = w.get_read<Animator>(e);
        if (a == nullptr) return false;
        const auto* mm = w.get_read<MotionMatcher>(e);
        Rig rig;
        const auto lock = lock_to_bind(l, w, e, *a, mm, rig);
        WorldState& ws = l.worlds[w.id()];
        inst = bind(l, w, ws, e, *a, mm, rig);
        naming = naming_of(l, ws);
    }
    auto* a = w.get<Animator>(e);
    auto* s = w.get<AnimatorState>(e);
    if (inst == nullptr || a == nullptr || s == nullptr) return false;
    if (a->apply_root_motion && a->root_motion_mode == RootMotionMode::Apply) scene::lead_transform(w, e);
    thread_local TickResult r;
    r.root = RootDelta{};
    r.events.clear();
    WarpInput warp = warp_input(w, e);
    const bool action = traversal_active(w, e);
    tick_animator_entity(*inst, *a, *s, w.get_read<MotionMatcher>(e), w.get<MotionMatchState>(e), dt, r, warp.warp != nullptr ? &warp : nullptr, nullptr, distance_input(w, e, dt), action, nullptr);
    if (auto* root = w.get<RootMotion>(e)) { root->delta_position = r.root.position; root->delta_rotation = r.root.rotation; }
    record_events(*a, w.get<AnimationEvents>(e), s->tick, r);
    apply_root(*a, action, w.get<scene::Transform>(e), r.root);
    if (a->apply_root_motion && a->root_motion_mode == RootMotionMode::Apply) (void)scene::follow_transform(w, e);
    if (inst->def->has_properties || w.has<BlendShapes>(e)) {
        const auto* mm = w.get_read<MotionMatchState>(e);
        (void)write_properties(naming, w, e, *inst, *s, mm && mm->active ? 1u : 0u);
    }
    step_interactions(w, e, dt);
    return true;
}

namespace {

// warp windows' pins: a hand or foot held on its target's edge while the window has the target
// The drawn body's turn from the entity's facing at a frame between two ticks, as a rotation.
Quat body_turn(const CapsuleMotion* motion, const PhysicalAnimation* physical, float alpha) {
    if (motion == nullptr || (motion->turn == 0 && motion->previous_turn == 0) || (physical != nullptr && (physical->limp || physical->rising))) return {};
    const float way = std::remainder(motion->turn - motion->previous_turn, 360.0f);
    return qaxis_angle({0, 1, 0}, (motion->previous_turn + way * alpha) * 0.01745329252f);
}

void turn_roots(const Skeleton& skeleton, Quat turn, Pose& pose) {
    if (turn.y == 0) return;
    for (std::size_t i = 0; i < pose.size(); ++i)
        if (skeleton.parents[i] < 0) pose[i] = compose(Bone{{}, turn, {1, 1, 1}}, pose[i]);
}

void pin_to_targets(const Definition& d, const AnimatorState& s, const MotionWarp& mw, const scene::SceneOrigin* origin, const Bone& to_model, const Bone& parent, float alpha, std::vector<PlayingClip>& playing, PoseSpace& ps, std::span<const JointLimit> limits) {
    playing_clips(d, s, alpha, playing);
    for (const PlayingClip& pc : playing) {
        if (pc.clip < 0 || pc.weight <= 0) continue;
        const Clip& clip = d.clips[static_cast<std::size_t>(pc.clip)];
        for (std::size_t i = 0; i < clip.warp.size(); ++i) {
            const WarpWindow& win = clip.warp[i];
            if (win.pin.empty() || pc.time < win.pin_start || pc.time > win.pin_end) continue;
            const std::uint64_t name = core::fnv1a64(win.target);
            for (const WarpTarget& t : mw.targets) {
                if (t.name.hash != name || !t.active || t.clip != pc.clip || t.window != static_cast<std::int16_t>(i) || (t.result != WarpResult::Warping && t.result != WarpResult::Landed)) continue;
                const float in = win.pin_blend > 0 ? std::clamp((pc.time - win.pin_start) / win.pin_blend, 0.0f, 1.0f) : 1.0f;
                const float out = win.pin_blend > 0 ? std::clamp((win.pin_end - pc.time) / win.pin_blend, 0.0f, 1.0f) : 1.0f;
                const float ramp = std::min(in, out);
                const float weight = pc.weight * ramp * ramp * (3 - 2 * ramp);
                // in the mover's parent space
                const scene::Transform at = scene::to_local(origin, {t.position, t.rotation});
                const Vec3 edge = add(at.position, qrotate(at.rotation, Vec3{win.pin_offset[0], win.pin_offset[1], win.pin_offset[2]}));
                pin_limb(ps, ps.skeleton->find(win.pin), compose(to_model, compose(parent, Bone{edge, {}, {1, 1, 1}})).t, weight, limits);
                break;
            }
        }
    }
}

bool places_feet(const PoseWork& pw);

// How far a rising character stands on his feet: 0 while the hips lie, 1 from three quarters of their height at rest.
float standing_share(const Skeleton& sk, const PoseSpace& ps, int body) {
    if (body < 0) return 1;
    Bone rest = sk.rest[static_cast<std::size_t>(body)];
    for (int b = sk.parents[static_cast<std::size_t>(body)]; b >= 0; b = sk.parents[static_cast<std::size_t>(b)]) rest = compose(sk.rest[static_cast<std::size_t>(b)], rest);
    if (!(rest.t.y > 1e-4f)) return 1;
    const float up = std::clamp((ps.model[static_cast<std::size_t>(body)].t.y / rest.t.y - 0.35f) / 0.4f, 0.0f, 1.0f);
    return up * up * (3 - 2 * up);
}

constexpr FootLock kSteps{.left_contact = 1, .right_contact = 1};  // of a character whose feet nobody plants, while a hit moves it
constexpr FootLock kLetsGo{};                                       // and as its feet stand under it again

// What a stagger's steps are led by: the rest of its way, as far as a leg reaches ahead of the body.
Vec3 staggers(const PoseWork& pw) {
    if (pw.moves == nullptr || !pw.inst->posture.rig || (pw.physical != nullptr && (pw.physical->limp || pw.physical->rising))) return {};
    const Vec3 way = pw.moves->pace.way;
    const float far = length(way), most = 0.45f * pw.inst->posture.rig->leg * std::abs(pw.to_world.s.y);
    return far > most ? mul(way, most / far) : way;
}
// The way a hit still moves the character, from where this frame shows it.
Vec3 pushed(const ecs::World& w, const PoseWork& pw) {
    if (const Vec3 way = staggers(pw); dot(way, way) > 0) return way;
    if (pw.physical == nullptr || pw.physical->limp || dot(pw.physical->push, pw.physical->push) == 0) return {};
    Vec3 way = add(pw.physical->push, sub(world_bone_of(scene::world_matrix(w, pw.e)).t, pw.to_world.t));
    way.y = 0;
    return way;
}

void forget_twists(Instance& inst) {
    for (TwistLimb& l : inst.twists) l.next_turn = l.own_turn = {};
}

// After the last solver of the frame: the solvers work in `space`, the pose they began from still stands in `samples`.
void turn_twists(PoseWork& pw, float dt) {
    Instance& inst = *pw.inst;
    if (pw.discontinuous || !pw.twist) forget_twists(inst);
    if (!pw.twist || inst.twists.empty()) return;
    JAGE_PROFILE_ZONE("animation.twist_bones", "animation");
    (void)follow_twists(inst.space, inst.samples->pose, inst.twists, dt);
}

// The moving floor under a figure and where this frame shows it.
Stood stands_on(const WorldState& ws, const ecs::World& w, const PoseWork& pw) {
    Stood now{.body = pw.to_world, .frame = ws.frame};
    const FloorOf floor_of = floors().load(std::memory_order_acquire);
    const ecs::Entity floor = floor_of != nullptr ? floor_of(w, pw.e) : ecs::Entity{};
    if (!floor.valid()) return now;
    const auto* shown = w.get_read<scene::LocalToWorld>(floor);
    now.floor = floor.id();
    now.floor_at = world_bone_of(shown != nullptr ? shown->value : scene::world_of(w, floor));
    return now;
}
// Held feet go with their floor, and a push that begins finds them where the last frame had them.
void hold_from_last_frame(const WorldState& ws, const ecs::World& w, PoseWork& pw, const detail::FootGround& drawn, bool lock) {
    Instance& inst = *pw.inst;
    if (inst.stood.frame + pw.gap != ws.frame) return;
    const Stood now = stands_on(ws, w, pw);
    Bone body = inst.stood.body;
    const auto changed = [](const Bone& at, const Bone& was) {
        return dot(sub(at.t, was.t), sub(at.t, was.t)) > 0 || at.r.x != was.r.x || at.r.y != was.r.y || at.r.z != was.r.z || at.r.w != was.r.w;
    };
    const auto motion = [](const Bone& at, const Bone& was) {
        return compose(Bone{at.t, at.r, {1, 1, 1}}, inverse(Bone{was.t, was.r, {1, 1, 1}}));
    };
    const bool rides = now.floor != 0 && now.floor == inst.stood.floor && changed(now.floor_at, inst.stood.floor_at);
    if (rides) body = compose(motion(now.floor_at, inst.stood.floor_at), body);
    auto& ground = inst.ik.ground;
    const Vec3 last_root = ground.root;
    bool carried = false;
    const auto count = std::max(inst.supports.size(), lock ? std::size_t{2} : std::size_t{0});
    for (std::size_t i = 0; i < count; ++i) {
        detail::FootSupport empty;
        auto& support = i < inst.supports.size() ? inst.supports[i] : empty;
        const bool held = lock && i < 2;
        if (support.sampled ? support.body == 0 : !held || !rides) continue;
        const Bone* at = support.sampled ? (drawn.pose ? drawn.pose(support.body) : nullptr) : &now.floor_at;
        const Bone& was = support.sampled ? support.at : inst.stood.floor_at;
        if (at && !changed(*at, was)) continue;
        const Bone moved = at ? motion(*at, was) : Bone{};
        const auto carry = [&](Vec3 v) { return compose(moved, Bone{v, {}, {1, 1, 1}}).t; };
        // A missing floor or one put beyond reach gives the foot back where the leg is.
        if (!at || length(sub(carry(inst.stood.body.t), pw.to_world.t)) > (held ? std::max(1.0f, pw.lock->max_distance) : 1.0f)) {
            if (held) {
                auto& fl = inst.locks[i];
                const bool step = fl.planted;
                fl = {};
                if (step) fl.stepping = true, fl.weight = 1;
            }
            support = {};
            if (i < ground.steps.size()) ground.steps[i] = {};
            if (i < ground.feet.size()) ground.feet[i] = {};
            continue;
        }
        if (support.sampled) {
            map_leg(ground, i, carry, [&](Vec3 v) { return qrotate(moved.r, v); });
            if (!carried || support.body == now.floor) ground.root = carry(last_root);
            carried = true;
            support.at = *at;
        }
        if (!held) continue;
        auto& fl = inst.locks[i];
        for (Vec3* v : {&fl.position, &fl.toe, &fl.ground}) *v = carry(*v);
        fl.offset = qrotate(moved.r, fl.offset);
        fl.turn = qmul(qmul(moved.r, fl.turn), qconj(moved.r));
        Quat rotation = moved.r;
        if (support.sampled) {
            // Placement applies the new slope after the lock. Carry the planted sole, then remove that slope once.
            const Vec3 normal = qrotate(moved.r, fl.normal);
            const Quat before = qfrom_to(qrotate(inst.stood.body.r, {0, 1, 0}), fl.normal);
            const Quat after = qfrom_to(qrotate(pw.to_world.r, {0, 1, 0}), normal);
            rotation = qmul(qconj(after), qmul(moved.r, before));
            fl.normal = normal;
        }
        fl.rotation = qnormalize(qmul(rotation, fl.rotation));
    }
    if (!lock || inst.catches != Catches::Steps || pw.discontinuous || inst.caught_for > 0) return;
    for (std::size_t i = 0; i < 2; ++i) {
        FootLockState& fl = inst.locks[i];
        if (inst.feet[i] < 0 || fl.planted || fl.stepping || fl.weight > 0) continue;
        const Bone& foot = inst.space.model[static_cast<std::size_t>(inst.feet[i])];
        const Bone here = compose(pw.to_world, foot), there = compose(body, foot);
        fl.offset = sub(there.t, here.t);
        fl.turn = qnormalize(qmul(there.r, qconj(here.r)));
        fl.weight = 1;
    }
}

// The relief asked with the places Transforms name: a Flat world's origin is added, and taken off the ground's height
GroundRelief relief_from(const ecs::World& w, GroundRelief world) {
    const scene::SceneOrigin* origin = world && scene::world_space(w) == scene::WorldSpace::Flat ? scene::find_scene_origin(w) : nullptr;
    if (origin == nullptr) return world;
    return [world = std::move(world), at = origin->ecef](double x, double z, float& ground, float& height) {
        if (!world(x + at.x, z + at.z, ground, height)) return false;
        ground = static_cast<float>(static_cast<double>(ground) - at.y);
        return true;
    };
}

// A sole: the way to the toes, the metres ahead of the ankle and behind it, the ankle's height
struct SoleAt { Vec3 along{0, 0, 1}; float front = 0.2f, back = 0.06f, height = 0.08f; };
// A foot's support on the terrain moved onto the drawn ground: the plane a stiff sole rests on there, loaded in its middle, two centimetres in the soil at most
void stand_on_relief(const GroundRelief& relief, float share, const SoleAt& sole, bool whole, Vec3& hit, Vec3& normal) {
    constexpr float kOn = 0.06f, kGives = 0.02f, kHalfWidth = 0.035f, kRoll = 0.3f, kSlope = 0.577f, kStiff = 0.14f;
    float ground = 0, middle = 0, unused = 0;
    // what stands on the terrain, a plank or a stone, keeps its own surface
    if (!relief(static_cast<double>(hit.x), static_cast<double>(hit.z), ground, middle) || std::fabs(hit.y - ground) > kOn) return;
    if (!whole) { hit.y += share * middle; return; }
    // the ground along the sole, and as far beyond it as a tilt moves the sole under its ankle
    constexpr std::size_t kPlaces = 7, kGround = 10;
    const float span = sole.front * 0.9f + sole.back, load = span * 0.5f - sole.back, beyond = sole.height * 0.5f, step = (span + 2 * beyond) / static_cast<float>(kGround - 1);
    float height[kGround] = {}, roll = 0;
    for (std::size_t k = 0; k < kGround; ++k) {
        const float at = step * static_cast<float>(k) - sole.back - beyond;
        float side[2] = {middle, middle};
        for (std::size_t e = 0; e < 2; ++e) {
            const float w = e == 0 ? -kHalfWidth : kHalfWidth;
            if (!relief(static_cast<double>(hit.x + sole.along.x * at + sole.along.z * w), static_cast<double>(hit.z + sole.along.z * at - sole.along.x * w), unused, side[e])) side[e] = middle;
        }
        height[k] = (side[0] + side[1]) * 0.5f;
        roll += (side[1] - side[0]) / (2 * kHalfWidth * static_cast<float>(kGround));
    }
    // how high the ankle's foot of the plumb line stands with this slope: the highest place of the sole carries it
    const auto stands = [&](float slope, float from, float& mean) {
        const float c = 1 / std::sqrt(1 + slope * slope);
        float top = -1e6f;
        mean = 0;
        for (std::size_t k = 0; k < kPlaces; ++k) {
            const float along = span * static_cast<float>(k) / static_cast<float>(kPlaces - 1) - sole.back;
            const float place = std::clamp(((sole.height * slope + along) * c + sole.back + beyond) / step, 0.0f, static_cast<float>(kGround - 1) - 0.001f);
            const std::size_t cell = static_cast<std::size_t>(place);
            const float h = height[cell] + (height[cell + 1] - height[cell]) * (place - static_cast<float>(cell)) - (along - from) * slope * c;
            top = std::max(top, h);
            mean += h / static_cast<float>(kPlaces);
        }
        return top;
    };
    // the slope that lets the load down most; little of one that lets it down by little
    float low = -kSlope, high = kSlope, mean = 0;
    for (int i = 0; i < 16; ++i) {
        const float third = (high - low) / 3, a = low + third, b = high - third;
        if (stands(a, load, mean) + kStiff * a * a < stands(b, load, mean) + kStiff * b * b) high = b; else low = a;
    }
    const float slope = (low + high) * 0.5f, top = stands(slope, 0, mean);
    roll = std::clamp(roll, -kRoll, kRoll);
    hit.y += share * (std::max(mean, top - kGives) + sole.height * (1 / std::sqrt(1 + slope * slope) - 1));
    if (normal.y < 0.2f) return;
    const Vec3 tilted{normal.x / normal.y - (slope * sole.along.x + roll * sole.along.z) * share, 1, normal.z / normal.y - (slope * sole.along.z - roll * sole.along.x) * share};
    normal = mul(tilted, 1.0f / length(tilted));
}

void run_modifiers(const GroundProbe& ground_probe, const detail::FootGround& floors_drawn, const GroundRelief& relief, const WorldState& ws, const ecs::World& w, PoseWork& pw, float alpha, float dt, std::atomic<std::uint32_t>& probes) {
    const Skeleton& sk = pw.inst->def->skeleton;
    Instance& inst = *pw.inst;
    PoseSpace& ps = inst.space;
    ps.skeleton = &sk;
    ps.local = inst.samples->pose;
    ps.build();
    const Bone to_model = inverse(pw.to_world);
    const bool stride = pw.stride != nullptr && pw.stride->enabled, orient = pw.orient != nullptr && pw.orient->enabled;
    // a body that lies has no feet to place, and one that rises takes them over as the hips come up
    const float stands = pw.physical != nullptr && pw.physical->rising ? standing_share(sk, ps, inst.ik.body.bone) : 1.0f;
    const bool lock = pw.lock != nullptr && pw.lock->enabled && stands > 0;
    const bool resumed = pw.discontinuous || inst.warp_frame + pw.gap != ws.frame;
    if (resumed) {
        inst.warp_angle = 0;
        inst.springs.clear();
        inst.ik.ground = {};
    }
    if (resumed || !stride || pw.motion == nullptr) { inst.stride_ratio = 1; inst.hips_level = -1; }
    if (resumed || !lock) inst.locks[0] = inst.locks[1] = FootLockState{};
    if (resumed || !places_feet(pw)) inst.supports.clear();
    if (lock || !inst.supports.empty()) hold_from_last_frame(ws, w, pw, floors_drawn, lock);
    inst.warp_frame = ws.frame;
    if (stride || orient || (lock && pw.lock->source == FootContactSource::Markers)) {
        if (!pw.mm_active && !inst.def->graph.layers.empty()) playing_clips(graph_played(inst), *pw.state, alpha, inst.playing);
        else inst.playing.clear();
    }
    if ((stride || orient) && pw.motion != nullptr && inst.hips >= 0) {
        // both velocities flat in the character's frame, in the units of the pose
        Vec3 clips = pw.motion->animation_velocity;
        if (pw.distance != nullptr && pw.distance->state >= 0) clips = pw.distance->clip_velocity;
        else if (dot(clips, clips) == 0) {
            if (pw.mm_active && inst.mm_db && pw.mm_state != nullptr && pw.mm_state->clip_index >= 0) {
                clips = clip_travel_velocity(inst.mm_db->clips[static_cast<std::size_t>(pw.mm_state->clip_index)], pw.mm_sample_s, pw.speed);
            } else {
                clips = mul(travel_velocity(graph_played(inst), inst.playing), pw.speed);
            }
            clips = add(mul(clips, inst.legs.own_travel), inst.legs.travel);
            if (dot(clips, clips) == 0 && inst.gait.live) clips = inst.gait.drawn.travel;  // clips in place: their standing feet tell
        }
        clips = qrotate(body_turn(pw.motion, pw.physical, alpha), clips);
        Vec3 capsule = mul(to_model.s, qrotate(to_model.r, pw.motion->velocity));
        clips.y = capsule.y = 0;
        constexpr float kMoving = 0.05f;
        const float clip_speed = length(clips), capsule_speed = length(capsule);
        constexpr float kPi = 3.14159265f;
        const Vec3 line = clip_speed > kMoving ? mul(clips, 1.0f / clip_speed) : Vec3{0, 0, 1};
        float turn = 0;
        bool circle = false;
        if (orient && clip_speed > kMoving && capsule_speed > kMoving) {
            float yaw = static_cast<float>(core::detmath::atan2(static_cast<double>(line.z * capsule.x - line.x * capsule.z), static_cast<double>(line.x * capsule.x + line.z * capsule.z)));
            const float limit = std::clamp(pw.orient->max_degrees, 0.0f, 180.0f) * kPi / 180.0f, share = std::clamp(pw.orient->weight, 0.0f, 1.0f);
            circle = limit * share >= kPi - 1e-4f;
            // past halfway from the limit to straight back the turn keeps its side, so a backpedal does not swing the legs across
            if (!circle && std::abs(yaw) > (limit + kPi) * 0.5f && inst.warp_angle != 0) yaw = std::copysign(limit, inst.warp_angle);
            turn = std::clamp(yaw, -limit, limit) * share;
        }
        const float reach = pw.orient != nullptr && pw.orient->rate > 0 && !resumed ? pw.orient->rate * kPi / 180.0f * std::max(0.0f, dt) : 7.0f;
        // a turn that may go all the way round takes the short way
        float diff = turn - inst.warp_angle;
        if (circle) diff = diff > kPi ? diff - 2 * kPi : diff < -kPi ? diff + 2 * kPi : diff;
        float angle = orient ? inst.warp_angle + std::clamp(diff, -reach, reach) : 0.0f;
        if (circle) angle = angle > kPi ? angle - 2 * kPi : angle < -kPi ? angle + 2 * kPi : angle;
        inst.warp_angle = angle;
        if (stride) {
            // Measure speed along the turned line, then stretch the unturned stride.
            if (clip_speed > kMoving) inst.stride_line = line;
            const Vec3 along = qrotate(qaxis_angle(Vec3{0, 1, 0}, inst.warp_angle), inst.stride_line);
            const float lo = std::clamp(pw.stride->min_ratio, 0.1f, 1.0f), hi = std::max(1.0f, pw.stride->max_ratio);
            const float want = clip_speed > kMoving ? 1.0f + (std::clamp(std::max(0.0f, dot(capsule, along)) / clip_speed, lo, hi) - 1.0f) * std::clamp(pw.stride->weight, 0.0f, 1.0f) : 1.0f;
            const float change = pw.stride->rate > 0 && !resumed ? pw.stride->rate * std::max(0.0f, dt) : 100.0f;
            inst.stride_ratio += std::clamp(want - inst.stride_ratio, -change, change);
            // short steps lift and lower the hips less, by the square of their length as legs of one length do
            float raise = 0;
            if (inst.hips >= 0) {
                constexpr float kSway = 0.35f, kMost = 0.07f;  // seconds, the share of the hips' height
                const float hips = ps.model[static_cast<std::size_t>(inst.hips)].t.y;
                inst.hips_level = inst.hips_level < 0 ? hips : inst.hips_level + (hips - inst.hips_level) * (1 - core::detmath::expf(-std::max(0.0f, dt) / kSway));
                const float ratio = std::min(1.0f, inst.stride_ratio), most = kMost * std::abs(hips);
                raise = std::clamp(inst.hips_level - hips, -most, most) * (1 - ratio * ratio);
            }
            stride_warp(ps, inst.hips, inst.feet, inst.stride_line, inst.stride_ratio, pw.stride->max_pelvis_drop, raise);
        }
        if (orient) orientation_warp(ps, inst.hips, inst.spine, inst.warp_angle, pw.orient->spine_counter);
    }
    const bool held = inst.posture.live && stands > 0;
    if (held) {
        PostureDrawn posture = inst.posture.drawn;
        const float feet = stands * inst.posture.stands;
        posture.trunk = mul(posture.trunk, stands), posture.head = mul(posture.head, stands), posture.sway = mul(posture.sway, feet), posture.lower *= feet;
        draw_posture(ps, *inst.posture.rig, posture, inst.ik.limits, body_turn(pw.motion, pw.physical, alpha));
    }
    if (inst.gait.live && stands > 0) {
        GaitDrawn gait;
        gait.add(inst.gait.drawn.shown, stands);
        std::array<Vec3, kMostLegs> beside = inst.gait.drawn.beside_clip;
        for (Vec3& b : beside) b = mul(b, stands);
        draw_gait(ps, inst.gait.rig(inst.head, inst.spine, inst.ik.limits), gait, beside, mul(inst.gait.drawn.ahead, stands), qrotate(body_turn(pw.motion, pw.physical, alpha), Vec3{0, 0, 1}));
    }
    if (pw.ik != nullptr) for (const TwoBoneIk& g : pw.ik->goals) {
        const int tip = sk.find(schema::intern_text(g.tip));
        if (tip < 0 || g.weight <= 0) continue;
        Vec3 target = g.position;
        Quat rot = g.rotation;
        if (g.target.id != 0) {
            const Bone tm = compose(to_model, world_bone(ws, w, ecs::Entity::from_id(g.target.id)));
            target = tm.t;
            rot = tm.r;
        }
        (void)limb_ik(ps, tip, ChainGoal{target, rot, g.weight, g.match_rotation ? 1.0f : 0.0f, g.pole}, inst.ik.limits);
    }
    if (pw.warp != nullptr && pw.warp->enabled) {
        const ecs::Entity mover = pw.warp->mover.id != 0 ? ecs::Entity::from_id(pw.warp->mover.id) : pw.e;
        const ecs::Entity above = ecs::parent_of(w, mover);
        pin_to_targets(graph_played(inst), *pw.state, *pw.warp, above.valid() ? nullptr : scene::find_scene_origin(w), to_model, above.valid() ? world_bone_of(scene::world_of(w, above)) : Bone{}, alpha, inst.playing, ps, inst.ik.limits);
    }
    if (pw.look != nullptr && pw.look->weight > 0 && inst.head >= 0) {
        // the chain: up the spine from the avatar's head, shares from the body, head and eye weights
        std::vector<int>& chain = inst.chain;
        chain.clear();
        for (int b = inst.head; b >= 0 && chain.size() < 4; b = sk.parents[static_cast<std::size_t>(b)]) chain.push_back(b);
        std::reverse(chain.begin(), chain.end());
        std::vector<float>& shares = inst.shares;
        shares.assign(chain.size(), pw.look->body_weight / std::max<float>(1, static_cast<float>(chain.size() - 1)));
        shares.back() = pw.look->head_weight;
        Vec3 target = pw.look->position;
        if (pw.look->target.id != 0) target = world_bone(ws, w, ecs::Entity::from_id(pw.look->target.id)).t;
        const Vec3 local_target = compose(to_model, Bone{target, {}, {1, 1, 1}}).t;
        look_at(ps, chain, shares, inst.body_rig->forward, local_target, pw.look->clamp_degrees * 3.14159265f / 180.0f, pw.look->weight);
    }
    const bool place = places_feet(pw) && stands > 0;
    if ((place || lock) && stands < 1) inst.unplaced = ps.local;
    std::array<float, 2> contact{};
    detail::FootLocks locks{};
    if (lock) {
        if (pw.lock->source == FootContactSource::Markers && pw.mm_active && inst.mm_db && pw.mm_state && pw.mm_state->clip_index >= 0) {
            const PoseDatabase& db = *inst.mm_db;
            const Clip& clip = db.clips[static_cast<std::size_t>(pw.mm_state->clip_index)];
            const std::int32_t fi = database_frame_at(db, pw.mm_state->clip_index, pw.mm_sample_s);
            const std::uint8_t bits = (fi >= 0 && static_cast<std::size_t>(fi) < db.frames.size()) ? db.frames[static_cast<std::size_t>(fi)].foot_contacts : pw.mm_state->foot_contacts;
            bool has_l = false, has_r = false;
            const float cl = clip_marker_contact(clip, pw.mm_sample_s, "plant.L", "lift.L", has_l);
            const float cr = clip_marker_contact(clip, pw.mm_sample_s, "plant.R", "lift.R", has_r);
            contact[0] = has_l ? cl : ((bits & 1u) != 0 ? 1.0f : 0.0f);
            contact[1] = has_r ? cr : ((bits & 2u) != 0 ? 1.0f : 0.0f);
            inst.mm_contacts = contact;
        } else {
            inst.stand_weight = pw.lock->source == FootContactSource::Markers ? standing_weight(inst) : 0.0f;
            contacts_of(&graph_played(inst), inst.playing, *pw.lock, contact, inst.stand_weight);
        }
        if (pw.lock->source == FootContactSource::Markers) for (std::size_t f = 0; f < 2; ++f) contact[f] = contact[f] * inst.legs.own_contact + inst.legs.contact[f];
        constexpr float kRadians = 3.14159265f / 180.0f;
        FootLockSettings fl{pw.lock->blend_in, pw.lock->blend_out, pw.lock->max_distance, std::clamp(pw.lock->max_turn, 0.0f, 180.0f) * kRadians,
                                  pw.lock->step_distance, std::clamp(pw.lock->step_turn, 0.0f, 180.0f) * kRadians, pw.lock->step_seconds, pw.lock->step_height, pw.lock->release_height, pushed(w, pw)};
        fl.across = qrotate(pw.to_world.r, inst.across);
        if (const Vec3 way = staggers(pw); dot(way, way) > 0) {
            // step after step, the quicker the faster it goes, and each foot stands until the leg is stretched
            constexpr float kQuickest = 0.1f, kBetween = 0.1f;
            const float leg = inst.posture.rig->leg * std::abs(pw.to_world.s.y), speed = length(pw.moves->pace.push);
            fl.max_distance = std::max(fl.max_distance, 0.9f * leg);
            fl.step_distance = fl.step_distance > 0 ? std::min(fl.step_distance, kBetween) : kBetween;
            fl.step_seconds = std::clamp(speed > 0 ? 0.4f * leg / speed : fl.step_seconds, kQuickest, std::max(kQuickest, fl.step_seconds));
            fl.stand = 0;
        }
        if (inst.catches == Catches::Steps && dot(fl.ahead, fl.ahead) == 0) {
            // the way is over: each foot steps back under the body, then the animation has them again
            constexpr float kHome = 0.01f, kLongest = 1.2f, kWalks = 0.1f;  // metres, seconds, metres a second
            fl.step_distance = kHome;
            inst.caught_for += dt;
            const auto off = [&](std::size_t i) {
                if (inst.feet[i] < 0) return false;
                const Vec3 at = compose(pw.to_world, ps.model[static_cast<std::size_t>(inst.feet[i])]).t;
                return inst.locks[i].stepping || length(sub({at.x, 0, at.z}, {inst.locks[i].position.x, 0, inst.locks[i].position.z})) > kHome;
            };
            const bool walks = pw.motion != nullptr && length(Vec3{pw.motion->velocity.x, 0, pw.motion->velocity.z}) > kWalks;
            if (walks || inst.caught_for > kLongest || (!off(0) && !off(1))) inst.catches = Catches::LetsGo;
        } else if (inst.catches == Catches::LetsGo) {
            contact = {};
            if (inst.locks[0].weight <= 0 && inst.locks[1].weight <= 0) inst.catches = Catches::No;
        }
        if (inst.feet[0] >= 0 && inst.feet[1] >= 0) {
            const std::array<Bone, 2> pose{ps.model[static_cast<std::size_t>(inst.feet[0])], ps.model[static_cast<std::size_t>(inst.feet[1])]};
            foot_step(inst.locks, pose, contact, pw.to_world, fl, dt);
        }
        if (place) {
            locks = {inst.locks, contact, fl, dt};
        } else {
            for (int side = 0; side < 2; ++side) foot_lock(ps, inst.locks[side], inst.feet[side], contact[static_cast<std::size_t>(side)] > 0.5f, pw.to_world, fl, dt, inst.toes[side]);
        }
    }
    if (place) {
        std::uint64_t last_hit = 0;
        GroundProbe probe = ground_probe;
        if (floors_drawn.probe) {
            probe = floors_drawn.probe(pw.e, pw.feet->layers, last_hit);
            inst.supports.resize(inst.ik.feet.size());
            locks.supports = inst.supports;
            locks.last_hit = &last_hit;
        } else inst.supports.clear();
        std::vector<SoleAt> soles;
        GroundRest rest;
        const float ground = pw.to_world.t.y;
        if (!probe) probe = [ground](Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
            if (from.y < ground || to.y > ground) return false;
            hit = {from.x, ground, from.z};
            normal = {0, 1, 0};
            return true;
        };
        if (relief) {
            // known at once after a cut; what arrives later comes in over a quarter of a second
            float at = 0, over = 0;
            const bool known = relief(static_cast<double>(pw.to_world.t.x), static_cast<double>(pw.to_world.t.z), at, over);
            inst.relief = resumed ? (known ? 1.0f : 0.0f) : std::clamp(inst.relief + (known ? dt : -dt) * 4.0f, 0.0f, 1.0f);
            const Vec3 ahead = qrotate(pw.to_world.r, Vec3{0, 0, 1});
            soles.resize(inst.ik.feet.size());
            for (std::size_t i = 0; i < soles.size(); ++i) {
                if (inst.ik.feet[i] < 0) continue;
                SoleAt& sole = soles[i];
                sole.height = pw.feet->foot_height;
                Vec3 way{ahead.x, 0, ahead.z};
                if (i < inst.ik.soles.size() && inst.ik.soles[i].toes >= 0) {
                    const Vec3 toes = sub(compose(pw.to_world, ps.model[static_cast<std::size_t>(inst.ik.soles[i].toes)]).t, compose(pw.to_world, ps.model[static_cast<std::size_t>(inst.ik.feet[i])]).t);
                    if (toes.x * toes.x + toes.z * toes.z > 1e-4f) way = {toes.x, 0, toes.z};
                    sole.front = inst.ik.soles[i].front * pw.to_world.s.y;
                    sole.back = inst.ik.soles[i].back * pw.to_world.s.y;
                }
                if (dot(way, way) > 1e-6f) sole.along = normalize(way);
            }
            if (known && inst.relief > 0) rest = [&relief, &soles, share = inst.relief](std::size_t foot, bool whole, Vec3& hit, Vec3& normal) { stand_on_relief(relief, share, soles[foot], whole, hit, normal); };
        }
        const FootSettings fs{pw.feet->probe_height, pw.feet->probe_depth, pw.feet->max_step, pw.feet->foot_height, pw.feet->body_tilt, pw.feet->max_tilt * 3.14159265f / 180.0f, pw.feet->settle};
        IkBinds& ik = inst.ik;
        ik.support.assign(ik.feet.size(), 0.0f);
        probes.fetch_add(detail::place_feet(ps, ik.body.bone, ik.feet, pw.to_world, probe, fs, pw.probe_allowance, {}, locks, ik.support, GroundRig{ik.leg_chains, ik.limits, &ik.ground, dt, pw.ahead_allowance, ik.soles, rest ? &rest : nullptr}), std::memory_order_relaxed);
        for (auto& support : locks.supports) if (support.body != 0)
            if (const Bone* pose = floors_drawn.pose(support.body)) support.at = *pose;
        for (std::size_t i = 0; i < 2; ++i) pw.contacts[i] = ik.support[i];
    } else inst.ik.ground = {};
    if (lock) for (std::size_t i = 0; i < 2; ++i)
        pw.contacts[i] = std::max(pw.contacts[i], inst.locks[i].influence());
    if ((place || lock) && stands < 1) {
        blend(ps.local, inst.unplaced, ps.local, stands);
        ps.build();
        for (float& c : pw.contacts) c *= stands;
    }
    if (held && (inst.posture.drawn.held > 0 || inst.posture.drawn.hang[0] > 0 || inst.posture.drawn.hang[1] > 0)) {
        std::array<float, 2> kept{stands, stands};  // a goal of the game goes first
        if (pw.ik != nullptr) for (const TwoBoneIk& g : pw.ik->goals) for (std::size_t i = 0; i < 2; ++i)
            if (const int hand = inst.posture.rig->arms[i].hand; hand >= 0 && sk.find(schema::intern_text(g.tip)) == hand) kept[i] *= 1 - std::clamp(g.weight, 0.0f, 1.0f);
        if (resumed || inst.posture.frame + pw.gap != ws.frame) inst.posture.swings = {};
        draw_arms(ps, *inst.posture.rig, inst.posture.drawn, inst.posture.swings, pw.to_world, dt, kept, inst.ik.limits);
        inst.posture.frame = ws.frame;
    }
    if (pw.body == nullptr && pw.chains == nullptr) turn_twists(pw, dt);
    inst.samples->pose.swap(ps.local);
    inst.samples->model.swap(ps.model);
}

// the held finger poses: each hand's clip at its time over the bones below the hand, by its weight and the IK grip's fade
void apply_hand_pose(PoseWork& pw) {
    JAGE_PROFILE_ZONE("animation.hand_pose", "animation");
    Instance& inst = *pw.inst;
    PoseSpace& ps = inst.space;
    const Skeleton& sk = inst.def->skeleton;
    std::array<bool, 2> done{};
    for (const HandGrip& g : pw.hands->hands) {
        const std::size_t i = g.hand == Hand::Right ? 1 : 0;
        if (done[i]) continue;
        done[i] = true;
        const Clip* clip = pw.hand_clips[i];
        const Instance::HandBind& hb = inst.hands[i];
        if (clip == nullptr || hb.bones.empty()) continue;
        float weight = std::clamp(g.weight, 0.0f, 1.0f);
        if (g.follow_ik) weight *= pw.body != nullptr && inst.body ? inst.body->hands[i] : 0.0f;
        if (weight <= 0) continue;
        if (inst.hand_pose.size() != sk.size()) inst.hand_pose = sk.rest;
        // the clip's rotations over the animated bones: translation, scale and bones it leaves out stay as animated
        for (const int b : hb.bones) inst.hand_pose[static_cast<std::size_t>(b)] = ps.local[static_cast<std::size_t>(b)];
        sample(*clip, hb.binding, g.time, inst.hand_pose);
        for (const int b : hb.bones) {
            const auto u = static_cast<std::size_t>(b);
            ps.local[u].r = weight >= 1 ? inst.hand_pose[u].r : qnlerp(ps.local[u].r, inst.hand_pose[u].r, weight);
        }
        for (const int b : hb.below) {
            const auto u = static_cast<std::size_t>(b);
            ps.model[u] = compose(ps.model[static_cast<std::size_t>(sk.parents[u])], ps.local[u]);
        }
    }
}

// a HandPose's clips, loaded and bound before the pose jobs start
void resolve_hand_clips(Library& l, PoseWork& pw) {
    Instance& inst = *pw.inst;
    const Skeleton& sk = inst.def->skeleton;
    std::array<bool, 2> seen{};
    for (const HandGrip& g : pw.hands->hands) {
        const std::size_t i = g.hand == Hand::Right ? 1 : 0;
        if (seen[i]) {
            const std::string line = "HandPose of entity " + std::to_string(pw.e.id()) + ": a second grip on the " + (i == 0 ? "left" : "right") + " hand is left out, the first one plays";
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
            continue;
        }
        seen[i] = true;
        if (g.clip.id == 0) continue;
        std::string error;
        const Clip* clip = clip_of(l, g.clip.id, error);
        if (clip == nullptr) {
            const std::string line = "hand pose clip " + std::to_string(g.clip.id) + ": " + error;
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
            continue;
        }
        Instance::HandBind& hb = inst.hands[i];
        if (hb.clip != g.clip.id || hb.skeleton != inst.rig) {
            hb = Instance::HandBind{};
            hb.clip = g.clip.id;
            hb.skeleton = inst.rig;
            hb.hand = inst.body_rig ? inst.body_rig->bones[i] : -1;
            if (hb.hand < 0) hb.hand = sk.find(i == 0 ? "hand_l" : "hand_r");
            hb.binding = bind_clip(*clip, sk);
            if (hb.hand >= 0) {
                std::vector<bool> inside(sk.size(), false);
                inside[static_cast<std::size_t>(hb.hand)] = true;
                for (std::size_t b = static_cast<std::size_t>(hb.hand) + 1; b < sk.size(); ++b)
                    if (sk.parents[b] >= 0 && inside[static_cast<std::size_t>(sk.parents[b])]) { inside[b] = true; hb.below.push_back(static_cast<int>(b)); }
                for (const int b : hb.binding.bones) if (b > hb.hand && inside[static_cast<std::size_t>(b)]) hb.bones.push_back(b);
                std::sort(hb.bones.begin(), hb.bones.end());
                hb.bones.erase(std::unique(hb.bones.begin(), hb.bones.end()), hb.bones.end());
            }
        }
        pw.hand_clips[i] = clip;
    }
}

// a bone a component names: looked up when the name changes, a name the rig lacks told once
int bone_named(Library& l, const PoseWork& pw, IkBinds::Named& n, schema::StringId name, const char* component) {
    if (n.name == name) return n.bone;
    const std::string_view text = schema::intern_text(name);
    n = {name, pw.inst->def->skeleton.find(text)};
    if (n.bone < 0) {
        const std::string line = std::string(component) + " of entity " + std::to_string(pw.e.id()) + ": the rig has no bone '" + std::string(text) + "'";
        if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
    }
    return n.bone;
}

Vec3 rest_at(const Skeleton& sk, int bone) {
    Bone m = sk.rest[static_cast<std::size_t>(bone)];
    for (int up = sk.parents[static_cast<std::size_t>(bone)]; up >= 0; up = sk.parents[static_cast<std::size_t>(up)]) m = compose(sk.rest[static_cast<std::size_t>(up)], m);
    return m.t;
}

// the sole of a shoe around the bones: from half the length between ankle and ball behind the ankle to 1.65 of it ahead
Sole sole_of(const Skeleton& sk, int foot, int toes) {
    if (toes < 0 || sk.parents[static_cast<std::size_t>(toes)] != foot) return {};
    const Vec3 way = sub(rest_at(sk, toes), rest_at(sk, foot));
    const float ball = std::sqrt(way.x * way.x + way.z * way.z);
    return {toes, 1.65f * ball, 0.5f * ball};
}

// a foot_height that is not the ankles' in the rest pose, told once for an avatar that stands on its base: both feet level, the toes near the ground
void check_foot_height(Library& l, const PoseWork& pw) {
    constexpr float kLevel = 0.01f;  // metres
    const Skeleton& sk = pw.inst->def->skeleton;
    std::array<float, 2> ankle{};
    for (std::size_t i = 0; i < 2; ++i) {
        const int foot = pw.inst->feet[i];
        if (foot < 0 || pw.inst->ik.soles[i].toes < 0) return;
        const float toes = rest_at(sk, pw.inst->ik.soles[i].toes).y * pw.to_world.s.y;
        ankle[i] = rest_at(sk, foot).y * pw.to_world.s.y;
        if (toes < -kLevel || toes > ankle[i] - toes) return;
    }
    if (std::abs(ankle[0] - ankle[1]) > kLevel || std::abs(ankle[0] - pw.feet->foot_height) <= kLevel) return;
    std::array<char, 160> text{};
    std::snprintf(text.data(), text.size(), ": FootPlacement.foot_height is %.3f m, the avatar's ankles stand %.3f m above its base in the rest pose; set foot_height to %.3f",
                  static_cast<double>(pw.feet->foot_height), static_cast<double>(ankle[0]), static_cast<double>(ankle[0]));
    const std::string line = "animator " + pw.inst->def->graph.name + text.data();
    if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
}

void bind_legs(Library& l, PoseWork& pw) {
    IkBinds& ik = pw.inst->ik;
    const Skeleton& sk = pw.inst->def->skeleton;
    const auto& legs = pw.feet->legs;
    const auto same = [](const GroundLeg& a, const GroundLeg& b) { return a.foot == b.foot && a.root == b.root; };
    if (pw.feet->body.empty()) ik.body = {{}, pw.inst->hips};
    else (void)bone_named(l, pw, ik.body, pw.feet->body, "FootPlacement");
    if (ik.legs_bound && std::equal(ik.legs.begin(), ik.legs.end(), legs.begin(), legs.end(), same)) return;
    ik.legs_bound = true;
    ik.legs.assign(legs.begin(), legs.end());
    ik.ground = {};
    pw.inst->supports.clear();
    ik.feet.assign({-1, -1});
    ik.leg_chains.assign(2, {});
    if (legs.empty()) ik.feet.assign({pw.inst->feet[0], pw.inst->feet[1]});
    for (const GroundLeg& g : legs) {
        IkBinds::Named foot, root;
        if (bone_named(l, pw, foot, g.foot, "FootPlacement") < 0) continue;
        std::vector<int> chain;
        if (!g.root.empty() && bone_named(l, pw, root, g.root, "FootPlacement") >= 0) {
            chain_bones(sk, root.bone, foot.bone, chain);
            if (chain.size() == 3 || chain.size() < 2) chain.clear();  // knee and hip: the closed form
        }
        // the avatar's feet keep their places, which FootLock and FullBodyIk read
        const std::size_t at = foot.bone == pw.inst->feet[0] ? 0 : foot.bone == pw.inst->feet[1] ? 1 : ik.feet.size();
        if (at == ik.feet.size()) { ik.feet.push_back(foot.bone); ik.leg_chains.push_back(std::move(chain)); }
        else { ik.feet[at] = foot.bone; ik.leg_chains[at] = std::move(chain); }
    }
    ik.reach = 0;
    for (const int foot : ik.feet) {
        float reach = 0;
        for (int b = foot; b >= 0 && b != ik.body.bone; b = sk.parents[static_cast<std::size_t>(b)])
            reach += length(sk.rest[static_cast<std::size_t>(b)].t);
        ik.reach = std::max(ik.reach, reach);
    }
    ik.soles.assign(ik.feet.size(), {});
    for (std::size_t i = 0; i < 2; ++i) if (ik.feet[i] >= 0) ik.soles[i] = sole_of(sk, ik.feet[i], pw.inst->toes[i]);
    check_foot_height(l, pw);
}

bool places_feet(const PoseWork& pw) {
    const IkBinds& ik = pw.inst->ik;
    return pw.feet != nullptr && pw.feet->enabled && ik.body.bone >= 0 && std::any_of(ik.feet.begin(), ik.feet.end(), [](int foot) { return foot >= 0; });
}

// in every tier: the proportions of a character stay the same at any distance
void bind_adjustments(Library& l, PoseWork& pw) {
    IkBinds& ik = pw.inst->ik;
    ik.adjustments.clear();
    if (pw.adjuster != nullptr && pw.adjuster->enabled) {
        ik.adjusted.resize(pw.adjuster->bones.size());
        for (std::size_t i = 0; i < ik.adjusted.size(); ++i) {
            const BoneSpace& b = pw.adjuster->bones[i];
            const int bone = bone_named(l, pw, ik.adjusted[i], b.bone, "BoneSpaceAdjuster");
            if (bone >= 0) ik.adjustments.push_back({bone, b.offset, qnormalize(b.rotation), b.scale, b.scale_children});
        }
    }
}

// the bones the IK components name, before the pose jobs start
void bind_ik(Library& l, PoseWork& pw) {
    IkBinds& ik = pw.inst->ik;
    constexpr float kRad = 3.14159265f / 180.0f;
    ik.limits.clear();
    if (pw.limits != nullptr && pw.limits->enabled) {
        ik.limited.resize(pw.limits->joints.size());
        for (std::size_t i = 0; i < ik.limited.size(); ++i) {
            const RotationLimit& r = pw.limits->joints[i];
            const int bone = bone_named(l, pw, ik.limited[i], r.bone, "RotationLimits");
            if (bone >= 0) ik.limits.push_back({bone, normalize(r.axis), std::clamp(r.swing, 0.0f, 180.0f) * kRad, std::clamp(r.twist_min, -180.0f, 0.0f) * kRad, std::clamp(r.twist_max, 0.0f, 180.0f) * kRad});
        }
    }
    if (pw.chains != nullptr) {
        ik.chains.resize(pw.chains->chains.size());
        for (std::size_t i = 0; i < ik.chains.size(); ++i) {
            const IkChain& c = pw.chains->chains[i];
            IkBinds::Chain& b = ik.chains[i];
            if (b.root == c.root && b.tip == c.tip) continue;
            b = {c.root, c.tip, {}};
            IkBinds::Named root, tip;
            if (bone_named(l, pw, root, c.root, "IkChains") < 0 || bone_named(l, pw, tip, c.tip, "IkChains") < 0) continue;
            chain_bones(pw.inst->def->skeleton, root.bone, tip.bone, b.bones);
            if (!b.bones.empty()) continue;
            const std::string line = "IkChains of entity " + std::to_string(pw.e.id()) + ": '" + std::string(schema::intern_text(c.tip)) + "' is not below '" + std::string(schema::intern_text(c.root)) + "'";
            if (l.warned.insert(line).second) core::emit(core::Severity::Warning, "animation", line);
        }
    }
    if (pw.feet != nullptr && pw.feet->enabled) bind_legs(l, pw);
}

void solve_chains(PoseWork& pw) {
    JAGE_PROFILE_ZONE("animation.ik_chains", "animation");
    IkBinds& ik = pw.inst->ik;
    PoseSpace& ps = pw.inst->space;
    for (std::size_t i = 0; i < pw.chains->chains.size(); ++i) {
        if (!ik.targets[i].live) continue;
        const IkChain& c = pw.chains->chains[i];
        const Bone& at = ik.targets[i].model;
        const ChainGoal goal{at.t, at.r, std::clamp(c.weight, 0.0f, 1.0f), c.rotation_weight, c.pole, std::clamp<std::uint32_t>(c.iterations, 1, 64)};
        switch (c.solver) {
        case ChainSolver::Fabrik: (void)fabrik_ik(ps, ik.chains[i].bones, goal, ik.limits); break;
        case ChainSolver::Ccd: (void)ccd_ik(ps, ik.chains[i].bones, goal, ik.limits); break;
        case ChainSolver::Aim: (void)aim_ik(ps, ik.chains[i].bones, c.aim_axis, c.up_axis, goal, ik.limits); break;
        }
    }
}

void finish_pose(PoseWork& pw, float dt) {
    Instance& inst = *pw.inst;
    const Skeleton& sk = inst.def->skeleton;
    PoseSpace& ps = inst.space;
    ps.local.swap(inst.samples->pose);
    ps.model.swap(inst.samples->model);
    if (pw.chains != nullptr) solve_chains(pw);
    if (pw.body) {
        std::span<const float> contacts;
        if ((pw.lock && pw.lock->enabled) || (pw.feet && pw.feet->enabled)) contacts = pw.contacts;
        full_body_ik(ps, *inst.body_rig, *pw.body, inst.body->targets, contacts, pw.simulated, &inst.body->bends);
    }
    if (pw.body != nullptr || pw.chains != nullptr) turn_twists(pw, dt);
    if (pw.hands != nullptr) apply_hand_pose(pw);
    if (pw.springs != nullptr) {
        std::vector<SpringCapsule>& caps = inst.capsules;
        caps.clear();
        if (pw.colliders != nullptr) for (const SpringCollider& c : pw.colliders->colliders) {
            const int b = sk.find(schema::intern_text(c.bone));
            if (b < 0) continue;
            const Bone& mb = ps.model[static_cast<std::size_t>(b)];
            caps.push_back(SpringCapsule{add(mb.t, qrotate(mb.r, c.offset)), add(mb.t, qrotate(mb.r, c.offset_end)), c.radius});
        }
        inst.springs.resize(pw.springs->chains.size());
        for (std::size_t i = 0; i < pw.springs->chains.size(); ++i) {
            const SpringChain& c = pw.springs->chains[i];
            SpringState& st = inst.springs[i];
            if (st.bones.empty()) spring_chain_bones(sk, sk.find(schema::intern_text(c.root)), st.bones);
            SpringParams sp{c.stiffness, c.damping, c.gravity, c.drag, c.radius, c.max_angle * 3.14159265f / 180.0f};
            spring_step(ps, st, sp, caps, pw.to_world, dt);
        }
    }
    inst.samples->pose.swap(ps.local);
    inst.samples->model.swap(ps.model);
}

// the presented world of an entity and the entities below it that have a Transform
void present_subtree(WorldState& ws, const ecs::World& w, ecs::Entity e, const Mat4& world) {
    ws.worlds.set(e.id(), world);
    for (const schema::EntityRef c : ecs::children_of(w, e)) {
        const ecs::Entity ce = ecs::Entity::from_id(c.id);
        const auto* t = w.get_read<scene::Transform>(ce);
        present_subtree(ws, w, ce, t != nullptr ? world * scene::local_matrix(*t) : world);
    }
}

// The constrained entities in the order they place: after the constraints of their sources, up object and the ancestors
// of all three, by id; a cycle places each of its constraints once; true when the changed set of cycles is worth a warning
bool constraint_order(WorldState& ws, const ecs::World& w) {
    std::vector<ecs::Entity>& order = ws.constrained;
    std::sort(order.begin(), order.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    auto& state = ws.constraint_state;  // 1 listed, 2 visiting, 3 placed
    state.clear();
    for (const ecs::Entity e : order) state[e.id()] = 1;
    std::vector<ecs::Entity>& out = ws.constraint_out;
    out.clear();
    auto& stack = ws.constraint_stack;
    stack.clear();
    std::vector<std::uint64_t>& d = ws.constraint_deps;
    std::vector<std::uint64_t>& cycles = ws.constraint_cycles;
    cycles.clear();
    auto with_ancestors = [&](std::uint64_t id) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (id == 0 || !w.alive(e)) return;
        d.push_back(id);
        for (ecs::Entity p = ecs::parent_of(w, e); w.alive(p); p = ecs::parent_of(w, p)) d.push_back(p.id());
    };
    auto deps = [&](ecs::Entity e) {
        d.clear();
        const TransformConstraint* c = w.get_read<TransformConstraint>(e);
        for (const ConstraintSource& s : c->sources) with_ancestors(s.entity.id);
        with_ancestors(c->up_object.id);
        for (ecs::Entity p = ecs::parent_of(w, e); w.alive(p); p = ecs::parent_of(w, p)) d.push_back(p.id());
    };
    for (const ecs::Entity root : order) {
        if (state[root.id()] != 1) continue;
        stack.emplace_back(root, 0);
        state[root.id()] = 2;
        while (!stack.empty()) {
            const ecs::Entity e = stack.back().first;
            deps(e);
            bool pushed = false;
            while (stack.back().second < d.size()) {
                const std::uint64_t id = d[stack.back().second++];
                const auto it = state.find(id);
                if (it == state.end() || it->second == 3) continue;  // not constrained, or placed
                if (it->second == 2) {  // a cycle: the stack from that entity up
                    for (std::size_t k = stack.size(); k-- > 0;) { cycles.push_back(stack[k].first.id()); if (stack[k].first.id() == id) break; }
                    continue;
                }
                it->second = 2;
                stack.emplace_back(ecs::Entity::from_id(id), 0);
                pushed = true;
                break;
            }
            if (pushed) continue;
            state[e.id()] = 3;
            out.push_back(e);
            stack.pop_back();
        }
    }
    order.swap(out);
    std::sort(cycles.begin(), cycles.end());
    cycles.erase(std::unique(cycles.begin(), cycles.end()), cycles.end());
    std::uint64_t key = 0;
    for (const std::uint64_t id : cycles) key = (key ^ id) * 1099511628211ull + 1;
    if (key == ws.constraint_cycle_key) return false;
    ws.constraint_cycle_key = key;
    return !cycles.empty();
}

void warn_cycles(const WorldState& ws, const ecs::World& w, const Naming& naming) {
    std::string names;
    for (const std::uint64_t id : ws.constraint_cycles) {
        const std::string n = name_of(naming, w, ecs::Entity::from_id(id));
        names += (names.empty() ? "" : ", ") + (n.empty() ? "entity " + std::to_string(id) : n);
    }
    core::emit(core::Severity::Warning, "animation", "transform constraints depend on each other in a cycle, each placed once from the frame so far: " + names);
}

int attachment_pose(const WorldState& ws, const Attachment& at, Bone& local) {
    const auto it = ws.instances.find(at.character.id);
    if (it == ws.instances.end() || !it->second.def) return -1;
    const int bone = it->second.def->skeleton.find(schema::intern_text(at.bone));
    const Pose& model = drawn_pose(it->second);
    if (bone < 0 || static_cast<std::size_t>(bone) >= model.size()) return -1;
    local = compose(model[static_cast<std::size_t>(bone)], Bone{at.position, at.rotation});
    return bone;
}

// The bones of a rewound figure and its root where they were then, over what this frame placed.
void place_past(WorldState& ws, const ecs::World& w, ecs::Entity e, const Instance& inst, const PastFrame& past) {
    present_subtree(ws, w, e, past.root);
    if (inst.entity_mode) for (std::size_t b = 0; b < inst.bones.size() && b < inst.rel.size(); ++b) ws.worlds.set(inst.bones[b].id(), past.root * inst.rel[b]);
}

void place_by_drawn(Instance& inst) {
    if (!inst.entity_mode) return;
    const Pose& model = drawn_pose(inst);
    inst.rel.resize(model.size());
    for (std::size_t b = 0; b < model.size(); ++b) inst.rel[b] = matrix(model[b]);
}
// Takes a watcher's past frames into the instances, and the live pose back where one ends; true when a figure is shown as it was.
bool take_past(WorldState& ws, const ecs::World& w, const Watcher& watcher) {
    bool any = false;
    for (auto& [id, inst] : ws.instances) {
        const PastFrame* past = inst.def ? watcher.past(w.id(), ecs::Entity::from_id(id)) : nullptr;
        const bool shows = past != nullptr && past->model.size() == inst.def->skeleton.size();
        if (!shows && !inst.rewound) continue;
        if (shows) inst.past.assign(past->model.begin(), past->model.end());
        inst.rewound = shows;
        any = any || shows;
        place_by_drawn(inst);
    }
    ws.rewound = any;
    return any;
}
// The live pose back in every figure a past frame stood in for; true when one did.
bool end_past(WorldState& ws) {
    if (!ws.rewound) return false;
    for (auto& [id, inst] : ws.instances) {
        if (!inst.rewound) continue;
        inst.rewound = false;
        place_by_drawn(inst);
    }
    ws.rewound = false;
    return true;
}
template <class Each> void each_past(WorldState& ws, const ecs::World& w, const Watcher& watcher, Each each) {
    for (auto& [id, inst] : ws.instances) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (!inst.rewound || !w.alive(e)) continue;
        if (const PastFrame* past = watcher.past(w.id(), e)) each(e, inst, *past);
    }
}

void place_bones_and_attachments(WorldState& ws, ecs::World& w, const Watcher* watcher) {
    ws.worlds.begin();
    ws.lowered.clear();
    for (auto& [id, layer] : ws.layers) {
        const auto e = ecs::Entity::from_id(id);
        if (!w.enabled(e)) continue;
        const auto it = ws.instances.find(id);
        const bool unticked = layer.graph && it != ws.instances.end() && !w.has<AnimatorState>(e);
        if (layer.frame != ws.frame) {
            if (unticked) {
                it->second.samples = std::make_shared<PoseSamples>();
                it->second.rel.clear();
            }
            continue;
        }
        Mat4 root = lower(scene::world_of(w, e), gap_below(ws, w, e));
        if (layer.move_root) {
            root = root * matrix(layer.root);
            present_subtree(ws, w, e, root);
        }
        if (!layer.graph) {
            // a frame may be placed twice, so the pose that came in stays
            if (layer.weight < 1) blend(layer.scratch, layer.skeleton.rest, layer.local, layer.weight);
            layer.skeleton.to_model(layer.weight < 1 ? layer.scratch : layer.local, layer.model);
            place_take(root, layer.bones, layer.model, [&](std::uint64_t bone, const Mat4& world) { ws.worlds.set(bone, world); });
        }
    }
    if (watcher != nullptr) each_past(ws, w, *watcher, [&](ecs::Entity e, const Instance&, const PastFrame& past) { present_subtree(ws, w, e, past.root); });
    for (auto& [id, inst] : ws.instances) {
        if (!inst.entity_mode || inst.rel.size() != inst.bones.size()) continue;
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (!w.alive(e)) continue;
        const Mat4 root = shown_world(ws, w, e);
        for (std::size_t b = 0; b < inst.bones.size(); ++b) ws.worlds.set(inst.bones[b].id(), root * inst.rel[b]);
    }
    for (ecs::ChunkView& v : ws.queries->attachments.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        const ecs::Entity e = v.entities()[r];
        const Attachment* at = w.get_read<Attachment>(e);
        Bone local;
        if (attachment_pose(ws, *at, local) < 0) continue;
        const Bone world = compose(world_bone(ws, w, ecs::Entity::from_id(at->character.id)), local);
        present_subtree(ws, w, e, matrix(world));
    }
}

// the presented rotation a bone has under its parent, and its rest
struct Joint { Quat turn, rest; };
std::optional<Joint> joint_of(const Skeleton& sk, const Pose& model, std::string_view name, int& bone) {
    if (bone < 0 || static_cast<std::size_t>(bone) >= sk.names.size() || sk.names[static_cast<std::size_t>(bone)] != name) bone = sk.find(name);
    if (bone < 0 || static_cast<std::size_t>(bone) >= model.size()) return {};
    const auto b = static_cast<std::size_t>(bone);
    const int parent = sk.parents[b];
    return Joint{parent < 0 ? model[b].r : qmul(qconj(model[static_cast<std::size_t>(parent)].r), model[b].r), sk.rest[b].r};
}

// presentation-only shape weights: correctives from the presented pose, visemes from the voice's clock
void present_shapes(Library& l, WorldState& ws, ecs::World& w) {
    JAGE_PROFILE_ZONE("animation.shapes", "animation");
    for (ecs::ChunkView& chunk : ws.queries->shapes.chunks()) for (std::uint32_t row = 0; row < chunk.count; ++row) {
        if (!chunk.enabled(row)) continue;
        const auto e = chunk.entities()[row];
        const auto& shapes = chunk.get_read<BlendShapes>()[row];
        auto& shown = ws.shapes[e.id()];
        shown.weights.clear();
        shown.frame = ws.frame;
        // a garment's drivers read the character it hangs under
        const Skeleton* skeleton = nullptr;
        const Pose* model = nullptr;
        ecs::Entity a = e;
        for (int guard = 0; !shapes.drivers.empty() && !model && a.valid() && guard < 64; ++guard, a = ecs::parent_of(w, a)) {
            if (const auto layer = ws.layers.find(a.id()); layer != ws.layers.end() && layer->second.frame == ws.frame && !layer->second.graph) {
                skeleton = &layer->second.skeleton;
                model = &layer->second.model;
            } else if (const auto it = ws.instances.find(a.id()); it != ws.instances.end() && it->second.def && !it->second.samples->model.empty()) {
                skeleton = &it->second.def->skeleton;
                model = &drawn_pose(it->second);
            }
        }
        shown.bones.resize(shapes.drivers.size(), -1);
        if (model) for (std::size_t d = 0; d < shapes.drivers.size(); ++d) {
            const auto& driver = shapes.drivers[d];
            if (const auto joint = joint_of(*skeleton, *model, schema::intern_text(driver.bone), shown.bones[d])) shown.weights.push_back({driver.name, corrective_weight(driver, joint->turn, joint->rest)});
        }
        const std::uint64_t track = shapes.lip_track.id;
        if (!track || !l.voice_clock || (l.lost_tracks.contains(track) && !l.clips.contains(track))) continue;
        const double t = l.voice_clock(w, shapes.voice.id ? shapes.voice.id : e.id());
        if (!(t >= 0) || !std::isfinite(t)) continue;
        std::string error;
        const Clip* lip = clip_of(l, track, error);
        if (!lip) {
            l.lost_tracks.insert(track);
            core::emit(core::Severity::Warning, "animation", "lip track " + assets::AssetId{track}.str() + ": " + error);
            continue;
        }
        shown.visemes.resize(lip->properties.size());
        if (t > static_cast<double>(lip->duration)) continue;
        for (std::size_t k = 0; k < lip->properties.size(); ++k) {
            const std::string_view path = lip->properties[k].path;
            constexpr std::string_view prefix = ":BlendShapes.";
            if (!path.starts_with(prefix)) continue;
            const std::string_view name = path.substr(prefix.size());
            if (schema::intern_text(shown.visemes[k]) != name) shown.visemes[k] = schema::intern(name);
            shown.weights.push_back({shown.visemes[k], sample_property(*lip, k, static_cast<float>(t))});
        }
    }
    std::erase_if(ws.shapes, [&](const auto& entry) { return entry.second.frame != ws.frame; });
}

// The frame's presented worlds from the instances' poses: bones, then attachments, then constraints, then what else stands below a motor.
FramePlaced place_presented(Library& l, WorldState& ws, ecs::World& w, const Watcher* rewinds) {
    FramePlaced out;
    place_bones_and_attachments(ws, w, rewinds);
    present_shapes(l, ws, w);
    std::vector<ecs::Entity>& order = ws.constrained;
    order.clear();
    for (ecs::ChunkView& v : ws.queries->constraints.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) {
        if (!v.enabled(r)) continue;
        const TransformConstraint* c = w.get_read<TransformConstraint>(v.entities()[r]);
        if (c->active && c->weight > 0 && !c->sources.empty()) order.push_back(v.entities()[r]);
    }
    out.new_cycles = constraint_order(ws, w);
    for (const ecs::Entity e : order) {
        const TransformConstraint* c = w.get_read<TransformConstraint>(e);
        Bone src[4];
        const Bone* srcp[4] = {nullptr, nullptr, nullptr, nullptr};
        const std::size_t n = std::min<std::size_t>(c->sources.size(), 4);
        for (std::size_t i = 0; i < n; ++i) {
            const ecs::Entity s = ecs::Entity::from_id(c->sources[i].entity.id);
            if (c->sources[i].entity.id == 0 || !w.alive(s)) continue;
            src[i] = world_bone(ws, w, s);
            srcp[i] = &src[i];
        }
        Bone up;
        const bool has_up = c->up_object.id != 0 && w.alive(ecs::Entity::from_id(c->up_object.id));
        if (has_up) up = world_bone(ws, w, ecs::Entity::from_id(c->up_object.id));
        ConstraintInputs in{world_bone(ws, w, e), std::span<const Bone* const>(srcp, n), has_up ? &up : nullptr};
        Bone want;
        if (!constraint_place(*c, in, want)) continue;
        present_subtree(ws, w, e, matrix(want));
        ++out.constraints;
    }
    lower_bodies(ws, w);
    return out;
}

float body_weight(const ecs::World& w, ecs::Entity e) {
    if (!e.valid()) return 0;
    const auto* drive = w.get_read<RagdollDrive>(e);
    return drive ? drive->blend : 1.0f;
}

// The body where the modifiers would show it: its way from the plain pose, put onto the modified one.
Bone carry_body(const Bone& body, const Bone& plain, const Bone& shown, float share) {
    const Bone there{add(body.t, sub(shown.t, plain.t)), qmul(qmul(body.r, qconj(plain.r)), shown.r), body.s};
    return share >= 1 ? there : lerp(body, there, share);
}

// The bodies of a limp character, or of one with loose hips, lie on the ground themselves; others follow the capsule.
bool lies(const ecs::World& w, const PoseWork& pw) {
    if (pw.physical) return pw.physical->limp;
    const int hips = pw.inst->hips;
    const auto body = hips >= 0 && static_cast<std::size_t>(hips) < pw.inst->ragdoll.size() ? pw.inst->ragdoll[static_cast<std::size_t>(hips)] : ecs::Entity{};
    const auto* rigid = body.valid() ? w.get_read<physics::RigidBody>(body) : nullptr;
    return rigid != nullptr && rigid->motion == physics::MotionType::Dynamic;
}
// One that lies is drawn where its bodies are; it goes over in a quarter of a second, so neither the fall nor the rise shows a jump.
void share_gaps(WorldState& ws, const ecs::World& w) {
    if (ws.gaps.empty()) return;
    for (PoseWork& pw : ws.pose_work) {
        Instance& inst = *pw.inst;
        const float dt = pw.delta;
        const float want = !inst.ragdoll.empty() && lies(w, pw) ? 0.0f : 1.0f;
        inst.lowered = inst.lowered < 0 ? want : inst.lowered + std::clamp(want - inst.lowered, -4 * dt, 4 * dt);
        if (inst.lowered >= 1) continue;
        const float share = inst.lowered * inst.lowered * (3 - 2 * inst.lowered);
        ws.lying[pw.e.id()] = share;
        pw.to_world.t.y += pw.gap_below * (1 - share);
        pw.gap_below *= share;
    }
}

const FullBodyIk* active_body_ik(const ecs::World& w, PoseWork& pw) {
    static const FullBodyIk defaults;
    const bool held = pw.interactions != nullptr && !pw.interactions->active.empty();
    const auto* body = w.get_read<FullBodyIk>(pw.e);
    if (!body && held) body = &defaults;
    if (!body || !body->enabled || !pw.inst->body_rig || (body->effectors.empty() && !held && !pw.inst->body)) return nullptr;
    const auto* control = w.get_read<PhysicalAnimation>(pw.e);
    if (control && (control->limp || control->rising)) return nullptr;
    if (!pw.inst->ragdoll.empty()) {
        const auto& bones = pw.inst->body_rig->bones;
        for (std::size_t j = 0; j < bones.size(); ++j)
            if (bones[j] >= 0) pw.simulated[j] = body_weight(w, pw.inst->ragdoll[static_cast<std::size_t>(bones[j])]) > 0;
        if (pw.simulated[FullBodyRig::Hips]) return nullptr;
    }
    return body;
}

void interpolate(Instance& inst) {
    auto& h = inst.history;
    const float t = static_cast<float>(h.span + 1 - h.remaining) / static_cast<float>(h.span);
    blend(inst.samples->pose, inst.samples->previous, inst.samples->current, t);
    --h.remaining;
    inst.def->skeleton.to_model(inst.samples->pose, inst.samples->model);
}

void publish_pose(const ecs::World& w, PoseWork& pw) {
    Instance& inst = *pw.inst;
    if (pw.evaluate && (pw.body || pw.chains || (pw.modifiers && (pw.springs || pw.hands)))) finish_pose(pw, pw.elapsed);
    if (!inst.ragdoll.empty()) {
        JAGE_PROFILE_ZONE("animation.ragdoll", "animation");
        const Bone to_model = inverse(pw.to_world);
        const Pose animated = inst.samples->model;
        constexpr float carry_seconds = 0.25f;
        inst.carried = pw.physical && pw.physical->limp ? std::max(0.0f, inst.carried - pw.delta / carry_seconds) : 1.0f;
        const float carried = inst.carried * inst.carried * (3 - 2 * inst.carried);
        for (std::size_t b = 0; b < inst.samples->model.size(); ++b) {
            const int parent = inst.def->skeleton.parents[b];
            if (inst.ragdoll[b].valid()) {
                const float weight = body_weight(w, inst.ragdoll[b]);
                if (weight <= 0) continue;
                const auto body = world_bone_of(lower(scene::world_of(w, inst.ragdoll[b]), pw.gap_below));
                Bone target = compose(to_model, body);
                target.s = animated[b].s;
                const auto* drive = w.get_read<RagdollDrive>(inst.ragdoll[b]);
                const float share = drive && inst.plain.size() == animated.size() ? carried * (1 - std::clamp(drive->weight, 0.0f, 1.0f)) : 0.0f;
                if (share > 0) target = carry_body(target, inst.plain[b], animated[b], share);
                inst.samples->model[b] = weight >= 1 ? target : lerp(animated[b], target, weight);
            } else if (parent >= 0) {
                const auto p = static_cast<std::size_t>(parent);
                const Bone local = compose(inverse(animated[p]), animated[b]);
                inst.samples->model[b] = compose(inst.samples->model[p], local);
            }
        }
    }
    if (pw.evaluate && pw.smooth) {
        inst.samples->pose.swap(inst.samples->current);
        inst.history.remaining = inst.history.span;
    }
    if (inst.history.remaining) interpolate(inst);
    if (!inst.entity_mode) return;
    inst.rel.resize(inst.samples->model.size());
    for (std::size_t b = 0; b < inst.samples->model.size(); ++b) inst.rel[b] = matrix(inst.samples->model[b]);
}

// Resolve just the requested entity from this frame's samples, before publishing any worlds.
Mat4 sampled_world(const WorldState& ws, const ecs::World& w, ecs::Entity e) {
    for (auto root = ecs::parent_of(w, e); w.alive(root); root = ecs::parent_of(w, root)) {
        const auto it = ws.instances.find(root.id());
        if (it == ws.instances.end() || !it->second.entity_mode) continue;
        const auto& inst = it->second;
        const auto found = std::find(inst.bones.begin(), inst.bones.end(), e);
        if (found == inst.bones.end()) continue;
        const auto b = static_cast<std::size_t>(found - inst.bones.begin());
        if (b < inst.samples->model.size()) return lower(scene::world_of(w, root), gap_below(ws, w, root)) * matrix(inst.samples->model[b]);
    }
    return lower(scene::world_of(w, e), gap_below(ws, w, e));
}

Bone target_world(const WorldState& ws, const ecs::World& w, ecs::Entity target, ecs::Entity actor, int& anchor) {
    Mat4 offset;
    for (auto e = target; w.alive(e); e = ecs::parent_of(w, e)) {
        const auto* t = w.get_read<scene::Transform>(e);
        if (!t) continue;
        const auto* at = w.get_read<Attachment>(e);
        if (at && w.enabled(e)) {
            Bone local;
            const int bone = attachment_pose(ws, *at, local);
            if (bone >= 0) {
                if (at->character.id == actor.id()) anchor = bone;
                const Bone root = world_bone_of(sampled_world(ws, w, ecs::Entity::from_id(at->character.id)));
                return world_bone_of(matrix(compose(root, local)) * offset);
            }
        }
        offset = scene::local_matrix(*t) * offset;
    }
    return world_bone_of(sampled_world(ws, w, target));
}

bool target_frame(const WorldState& ws, const ecs::World& w, ecs::Entity actor, schema::EntityRef target, schema::StringId socket, Bone& frame, int& anchor) {
    if (target.id == 0) return socket.empty();
    const auto e = ecs::Entity::from_id(target.id);
    if (!w.alive(e)) return false;
    frame = target_world(ws, w, e, actor, anchor);
    if (socket.empty()) return true;
    const auto it = ws.instances.find(e.id());
    if (it == ws.instances.end() || !it->second.def) return false;
    const Instance& source = it->second;
    const int bone = source.def->skeleton.find(schema::intern_text(socket));
    if (bone < 0 || static_cast<std::size_t>(bone) >= source.samples->model.size()) return false;
    frame = compose(frame, source.samples->model[static_cast<std::size_t>(bone)]);
    return true;
}

Bone in_frame(const Bone& frame, const Bone& world) {
    const Bone inv = inverse(frame);
    return {mul(inv.s, qrotate(inv.r, sub(world.t, frame.t))), qmul(inv.r, world.r), mul(inv.s, world.s)};
}

void capture_chains(const WorldState& ws, const ecs::World& w, PoseWork& pw) {
    IkBinds& ik = pw.inst->ik;
    ik.targets.assign(pw.chains->chains.size(), {});
    for (std::size_t i = 0; i < ik.targets.size(); ++i) {
        const IkChain& c = pw.chains->chains[i];
        if (c.weight <= 0 || ik.chains[i].bones.empty()) continue;
        Bone frame{};
        int anchor = -1;
        if (!target_frame(ws, w, pw.e, c.target, c.socket, frame, anchor)) continue;
        ik.targets[i] = {in_frame(pw.to_world, compose(frame, Bone{c.position, qnormalize(c.rotation)})), true};
    }
}

// a goal over the one below it: the shares combine, and at full weight the upper goal alone counts
void layer_goal(IkTarget& t, const Bone& goal, float position, float rotation) {
    const float p = 1 - (1 - t.position_weight) * (1 - position), r = 1 - (1 - t.rotation_weight) * (1 - rotation);
    if (p > 0) t.model.t = lerp(t.model.t, goal.t, position / p);
    if (r > 0) t.model.r = qnlerp(t.model.r, goal.r, rotation / r);
    t.position_weight = p;
    t.rotation_weight = r;
}

void capture_goals(const WorldState& ws, const ecs::World& w, PoseWork& pw, float alpha, float dt) {
    Instance& inst = *pw.inst;
    if (!inst.body) inst.body = std::make_unique<BodyState>();
    BodyState& state = *inst.body;
    const bool resumed = state.frame != 0 && (pw.discontinuous || state.frame + pw.gap != ws.frame);
    state.frame = ws.frame;
    if (resumed) state.bends = {};
    state.bends.seconds = dt;
    // a grip on what the other hand carries follows that hand through the solve
    const auto ride_other_hand = [&](IkTarget& t, std::size_t slot, int anchor) {
        if (slot > 1 || anchor < 0) return;
        const int hand = inst.body_rig->bones[1 - slot];
        if (hand < 0) return;
        while (anchor > hand) anchor = inst.def->skeleton.parents[static_cast<std::size_t>(anchor)];
        if (anchor != hand) return;
        t.on_other_hand = true;
        t.offset = in_frame(inst.samples->model[static_cast<std::size_t>(hand)], t.model);
    };
    std::array<const IkEffector*, std::tuple_size_v<IkTargets>> inputs{};
    for (const auto& g : pw.body->effectors) {
        const auto i = static_cast<std::size_t>(g.slot);
        if (i < inputs.size()) inputs[i] = &g;
    }
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto* g = inputs[i];
        auto& f = state.fades[i];
        Bone frame{};
        int anchor = -1;
        const bool active = g && g->active && target_frame(ws, w, pw.e, g->target, g->socket, frame, anchor);
        if (active) {
            f.world = compose(frame, Bone{g->position, qnormalize(g->rotation)});
            f.position = std::clamp(g->position_weight, 0.0f, 1.0f);
            f.rotation = std::clamp(g->rotation_weight, 0.0f, 1.0f);
            f.release = g->blend_out;
            f.weight = !resumed && g->blend_in > 0 ? std::min(1.0f, f.weight + dt / g->blend_in) : 1;
        } else {
            f.weight = !resumed && f.release > 0 ? std::max(0.0f, f.weight - dt / f.release) : 0;
        }
        auto& t = state.targets[i];
        t = {in_frame(pw.to_world, f.world), f.position * f.weight, f.rotation * f.weight};
        if (i < state.hands.size()) state.hands[i] = f.weight;
        if (active) ride_other_hand(t, i, anchor);
    }
    // interactions over the authored goals, in their order
    if (pw.interactions == nullptr) { state.held.clear(); return; }
    const auto& holds = pw.interactions->active;
    std::erase_if(state.held, [&](const BodyState::Held& h) { return std::none_of(holds.begin(), holds.end(), [&](const Interaction& x) { return x.target.id == h.target && x.slot == h.slot; }); });
    for (const Interaction& x : holds) {
        const auto i = static_cast<std::size_t>(x.slot);
        if (i >= state.targets.size()) continue;
        auto h = std::find_if(state.held.begin(), state.held.end(), [&](const BodyState::Held& k) { return k.target == x.target.id && k.slot == x.slot; });
        if (h == state.held.end()) h = state.held.insert(h, BodyState::Held{x.target.id, x.slot, {}, 0, 0, {}, 0});
        const auto e = ecs::Entity::from_id(x.target.id);
        const auto* grip = w.alive(e) ? w.get_read<InteractionTarget>(e) : nullptr;
        Bone frame{};
        int anchor = -1;
        if (grip != nullptr && target_frame(ws, w, pw.e, x.target, {}, frame, anchor)) {
            h->world = compose(frame, Bone{grip->position, qnormalize(grip->rotation)});
            h->position = std::clamp(grip->position_weight, 0.0f, 1.0f);
            h->rotation = std::clamp(grip->rotation_weight, 0.0f, 1.0f);
            h->bend = compose(frame, Bone{grip->bend_position}).t;
            h->bend_weight = std::clamp(grip->bend_weight, 0.0f, 1.0f);
        }
        const float weight = x.previous_weight + (x.weight - x.previous_weight) * std::clamp(alpha, 0.0f, 1.0f);
        if (weight <= 0) continue;
        IkTarget& t = state.targets[i];
        const bool alone = t.position_weight <= 0 && t.rotation_weight <= 0;
        layer_goal(t, in_frame(pw.to_world, h->world), h->position * weight, h->rotation * weight);
        t.on_other_hand = false;
        if (alone) ride_other_hand(t, i, anchor);
        if (i < std::size(state.bends.limbs) && h->bend_weight > 0) layer_goal(state.targets[static_cast<std::size_t>(IkSlot::LeftElbow) + i], in_frame(pw.to_world, Bone{h->bend}), h->bend_weight * weight, 0);
        if (i < state.hands.size()) state.hands[i] = 1 - (1 - state.hands[i]) * (1 - weight);
    }
}

template<class Fn>
void pose_jobs(const char* name, std::size_t count, Fn run) {
    if (count > 8 && jobs::started()) {
        jobs::ParallelForDesc pd;
        pd.name = name;
        pd.subsystem = "animation";
        pd.count = count;
        pd.batch = 4;
        pd.fn = run;
        jobs::Counter done;
        pd.signal = &done;
        jobs::parallel_for(pd);
        jobs::wait(done);
    } else run(0, count);
}

void sample_mm_pose(Instance& inst, std::int32_t clip_idx, float sample_s, bool strip, Pose& out) {
    const PoseDatabase& db = *inst.mm_db;
    const Clip& clip = db.clips[static_cast<std::size_t>(clip_idx)];
    const ClipBinding& binding = (*inst.mm_bindings)[static_cast<std::size_t>(clip_idx)];
    if (inst.mm_retarget) {
        inst.mm_rt_src = db.skeleton.rest;
        sample(clip, binding, sample_s, inst.mm_rt_src);
        if (strip) strip_root(clip, binding, sample_s, inst.mm_rt_src);
        out = inst.def->skeleton.rest;
        retarget(inst.mm_rt, db.skeleton, inst.def->skeleton, inst.mm_rt_src, out);
    } else {
        out = inst.def->skeleton.rest;
        sample(clip, binding, sample_s, out);
        if (strip) strip_root(clip, binding, sample_s, out);
    }
}

// The matched pose at a time that may lie before a take's start, where it goes on backwards as the take starts.
void matched_pose(Instance& inst, std::int32_t clip_idx, float sample_s, bool strip, Pose& out) {
    const PoseDbClipInfo& ci = inst.mm_db->clip_infos[static_cast<std::size_t>(clip_idx)];
    sample_mm_pose(inst, clip_idx, sample_s, strip, out);
    const float over = std::min(1.0f / 60, 0.5f * ci.duration);
    if (ci.loop || !(sample_s < 0) || !(over > 0)) return;
    sample_mm_pose(inst, clip_idx, over, strip, inst.mm_early[0]);
    sample_mm_pose(inst, clip_idx, 2 * over, strip, inst.mm_early[1]);
    step_before_start(out, inst.mm_early[0], inst.mm_early[1], std::min(2.0f, -sample_s / over));
}

}  // namespace

TurnAhead turn_ahead(const ecs::World& w, ecs::Entity e) {
    const auto* actor = w.get_read<Animator>(e);
    const auto* state = w.get_read<AnimatorState>(e);
    if (actor == nullptr || !actor->enabled || !actor->apply_root_motion) return {};
    const auto* mm = w.get_read<MotionMatchState>(e);
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    if (wi == l.worlds.end()) return {};
    const auto it = wi->second.instances.find(e.id());
    if (it == wi->second.instances.end() || !it->second.def) return {};
    const Instance& inst = it->second;
    const auto left = [](const Clip& clip, float from, float to) { return TurnAhead{root_turn(clip, from, to), true}; };
    if (mm != nullptr && mm->active && inst.mm_db && mm->clip_index >= 0 && static_cast<std::size_t>(mm->clip_index) < inst.mm_db->clips.size()) {
        const auto& ci = inst.mm_db->clip_infos[static_cast<std::size_t>(mm->clip_index)];
        const Clip& clip = inst.mm_db->clips[static_cast<std::size_t>(mm->clip_index)];
        if (ci.loop) return {0, false, ci.tag_mask};
        std::uint32_t last = ci.first_frame + ci.frame_count;
        while (last > ci.first_frame && inst.mm_db->frames[last - 1].selectable == 0) --last;
        if (last == ci.first_frame || clip.motion.empty()) return {0, true, ci.tag_mask};
        const float now = static_cast<float>(local_time(mm->clip_time) * static_cast<double>(ci.duration)), end = inst.mm_db->frames[last - 1].time;
        TurnAhead ahead = left(clip, std::min(now, end), end);
        ahead.tags = ci.tag_mask;
        return ahead;
    }
    if (state == nullptr || inst.def->graph.layers.empty()) return {};
    thread_local std::vector<PlayingClip> playing;
    playing_clips(*inst.def, *state, 1, playing);
    if (playing.size() != 1) return {};
    const Clip& clip = inst.def->clips[static_cast<std::size_t>(playing[0].clip)];
    if (clip.settings.loop) return {};
    if (clip.motion.empty()) return {0, true};
    return left(clip, std::clamp(playing[0].time, 0.0f, clip.duration), clip.duration);
}

void capture_get_up(ecs::World& w, ecs::Entity e, Pose model) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    auto& inst = l.worlds[w.id()].instances[e.id()];
    if (!inst.def || inst.def->skeleton.size() != model.size()) return;
    for (std::size_t i = model.size(); i-- > 0;) {
        const int parent = inst.def->skeleton.parents[i];
        if (parent >= 0) model[i] = compose(inverse(model[static_cast<std::size_t>(parent)]), model[i]);
    }
    inst.resting = std::move(model);
}

bool body_roles(ecs::World& w, ecs::Entity e, std::array<int, FullBodyRig::Count>& bones, Vec3& forward) {
    Library& l = lib();
    const auto* actor = w.get_read<Animator>(e);
    if (!actor) return false;
    const auto* matcher = w.get_read<MotionMatcher>(e);
    Rig rig;
    const auto lock = lock_to_bind(l, w, e, *actor, matcher, rig);
    const auto* inst = bind(l, w, l.worlds[w.id()], e, *actor, matcher, rig);
    if (!inst || !inst->body_rig) return false;
    bones = inst->body_rig->bones;
    forward = inst->body_rig->forward;
    return true;
}

bool fixed_model_pose(ecs::World& w, ecs::Entity e, Pose& model) {
    Library& l = lib();
    const auto* actor = w.get_read<Animator>(e);
    const auto* state = w.get_read<AnimatorState>(e);
    if (!actor || !actor->enabled || !state) return false;
    const auto* matcher = w.get_read<MotionMatcher>(e);
    Rig rig;
    const auto lock = lock_to_bind(l, w, e, *actor, matcher, rig);
    auto* inst = bind(l, w, l.worlds[w.id()], e, *actor, matcher, rig);
    if (!inst || !inst->def) return false;
    Pose pose;
    const auto* mm = w.get_read<MotionMatchState>(e);
    if (mm && mm->active && inst->mm_db && inst->mm_bindings && mm->clip_index >= 0 &&
        static_cast<std::size_t>(mm->clip_index) < inst->mm_db->clips.size()) {
        const auto& ci = inst->mm_db->clip_infos[static_cast<std::size_t>(mm->clip_index)];
        sample_mm_pose(*inst, mm->clip_index, static_cast<float>(local_time(mm->clip_time) * static_cast<double>(ci.duration)), root_motion_on(w, e, *actor), pose);
        if (inst->def->graph.layers.size() > 1) evaluate(*inst->def, *state, 1, false, pose, 1);
    } else {
        if (inst->def->graph.layers.empty()) return false;
        evaluate(*inst->def, *state, 1, root_motion_on(w, e, *actor), pose);
    }
    turn_roots(inst->def->skeleton, body_turn(w.get_read<CapsuleMotion>(e), w.get_read<PhysicalAnimation>(e), 1), pose);
    inst->def->skeleton.to_model(pose, model);
    return true;
}

namespace {
const AnimationBudget* active_budget(const ecs::World& w, ecs::Query& q) {
    ecs::Entity first{};
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) {
        const auto e = v.entities()[r];
        if (v.enabled(r) && (!first.valid() || e.id() < first.id())) first = e;
    }
    return first.valid() ? w.get_read<AnimationBudget>(first) : nullptr;
}

bool focused(const ecs::World& w, ecs::Entity e, const AnimationBudget& budget) {
    if (budget.local_player.id == 0 && budget.camera_target.id == 0) return false;
    const auto contains_target = [&](schema::EntityRef ref) {
        auto target = ecs::Entity::from_id(ref.id);
        for (int i = 0; i < 64 && w.alive(target); ++i, target = ecs::parent_of(w, target))
            if (target == e) return true;
        return false;
    };
    if (contains_target(budget.local_player) || contains_target(budget.camera_target)) return true;
    for (int i = 0; i < 64 && e.valid(); ++i, e = ecs::parent_of(w, e))
        if (e.id() == budget.local_player.id || e.id() == budget.camera_target.id) return true;
    return false;
}

LodProjection project_bounds(const LodProjector& project, const Library& l, const AnimationLod& lod, const Bone& world) {
    const Vec3 center = add(world.t, qrotate(world.r, mul(lod.center, world.s)));
    const float scale = std::max({std::abs(world.s.x), std::abs(world.s.y), std::abs(world.s.z)});
    LodProjection result;
    if (project) result = project(center, std::max(0.001f, lod.radius * scale));
    else if (l.has_viewer) result.distance = length(sub(world.t, l.viewer));
    if (!std::isfinite(result.distance) || !std::isfinite(result.height)) return {};
    return result;
}

Tier tier_for(const AnimationBudget& budget, const LodProjection& p, Tier last) {
    if (!p.visible) return Tier::Distant;
    const float close = last == Tier::None ? 0 : last == Tier::Close ? 0.1f : -0.1f;
    if (p.distance <= budget.full_distance * (1 + close) ||
        (budget.full_height > 0 && p.height >= budget.full_height * (1 - close))) return Tier::Close;
    const float far = last == Tier::None ? 0 : last == Tier::Distant ? 0.1f : -0.1f;
    const bool distant = p.height > 0 && budget.far_height > 0 ? p.height < budget.far_height * (1 + far)
                                                              : p.distance > budget.far_distance * (1 - far);
    return distant ? Tier::Distant : Tier::Medium;
}

AnimationLodTier limits(const AnimationLod& lod, Tier tier) {
    return tier == Tier::Close ? lod.close : tier == Tier::Medium ? lod.medium : lod.distant;
}

void reserve_crowds(ecs::World& w, Library& l, WorldState& ws, const AnimationBudget* budget, const LodProjector& project) {
    ws.shares.begin();
    ws.crowd_costs.clear();
    ws.crowd_members.clear();
    for (ecs::ChunkView& v : ws.queries->crowd.chunks()) {
        const auto members = v.get_read<CrowdMember>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (CrowdGroups::Member m; v.enabled(r) && crowd_member(l, v.entities()[r].id(), members[r], m)) ws.crowd_members.push_back(m);
    }
    ws.crowds.seat(ws.crowd_members);
    for (const CrowdGroups::Member& m : ws.crowd_members) {
        const auto e = ecs::Entity::from_id(m.id);
        const std::uint64_t key = crowd_pose(&ws, m).key;
        ws.shares.set(m.id, key);
        if (!budget) continue;
        const auto* lod = w.get_read<AnimationLod>(e);
        if (lod && !focused(w, e, *budget)) {
            const auto p = project_bounds(project, l, *lod, world_bone_of(scene::world_of(w, e)));
            auto& history = ws.crowd_tiers[e.id()];
            history.tier = tier_for(*budget, p, history.tier);
            history.frame = ws.frame;
            const auto cap = limits(*lod, history.tier).influences;
            if (cap) ws.skin_limits.set(e.id(), std::min(cap, 8u));
        }
        auto& bucket = ws.crowd_costs[key];
        if (lod && lod->cost_us) bucket.cost = std::max<std::int64_t>(bucket.cost, lod->cost_us);
        else if (!bucket.estimated) {
            std::string error;
            const auto* avatar = avatar_of(l, m.avatar, error);
            const auto estimate = avatar ? 1 + static_cast<std::int64_t>((avatar->skeleton.size() + 15) / 16) : 1;
            bucket.cost = std::max(bucket.cost, estimate);
            bucket.estimated = true;
        }
    }
    ws.shares.end();
    std::erase_if(ws.crowd_tiers, [&](const auto& entry) { return entry.second.frame != ws.frame; });
    for (const auto& entry : ws.crowd_costs) l.stats.reserved_us += entry.second.cost;
}

bool has_modifiers(const PoseWork& pw) {
    return pw.modifiers && (pw.body || pw.chains || pw.ik || pw.look || pw.feet || pw.springs || pw.stride || pw.orient || pw.lock || pw.warp || pw.hands || (pw.moves && (!pw.inst->gait.legs.empty() || pw.inst->posture.live)));
}

std::uint64_t pose_key(const PoseWork& pw) {
    std::uint64_t key = pw.layers;
    for (const auto& layer : pw.state->layers) {
        key = core::hash_combine(key, static_cast<std::uint16_t>(layer.state));
        key = core::hash_combine(key, static_cast<std::uint16_t>(layer.next));
        key = core::hash_combine(key, static_cast<std::uint16_t>(layer.transition));
    }
    if (pw.mm_state != nullptr && pw.mm_state->active) {
        key = core::hash_combine(key, pw.mm_state->jump_serial);
        key = core::hash_combine(key, static_cast<std::uint32_t>(pw.mm_state->clip_index));
    }
    return core::hash_combine(key, pw.modifiers ? 1u : 0u);
}

template<class T>
const T* optional_column(const ecs::ChunkView& chunk) {
    return static_cast<const T*>(chunk.column_read(ecs::type_id<T>()));
}

float simulated_seconds(const WorldState& ws, const PoseWork& pw, float alpha, float first) {
    const auto& inst = *pw.inst;
    if (!inst.has_drawn) return first;
    const auto ticks = static_cast<std::int64_t>(pw.state->tick) - static_cast<std::int64_t>(inst.drawn_tick);
    return std::max(0.0f, (static_cast<float>(ticks) + alpha - inst.drawn_alpha) * ws.tick_seconds);
}

void schedule_poses(ecs::World& w, Library& l, WorldState& ws, const AnimationBudget* budget, const LodProjector& project, float alpha) {
    JAGE_PROFILE_ZONE("animation.budget", "animation");
    Stats& stats = l.stats;
    stats.budget_us = budget ? budget->frame_us : 0;
    stats.reserved_us = 0;
    stats.hidden = stats.postponed = stats.interpolated = stats.protected_poses = stats.evaluated = 0;
    ws.skin_limits.begin();
    std::uint32_t probe_budget = l.budget.probes_per_frame;
    std::int64_t stand_checks = 0;
    ws.solving.clear();
    ws.posing.clear();
    ws.candidates.clear();
    reserve_crowds(w, l, ws, budget, project);
    const AnimationLod defaults;
    for (std::size_t i = 0; i < ws.pose_work.size(); ++i) {
        PoseWork& pw = ws.pose_work[i];
        Instance& inst = *pw.inst;
        if (pw.paused && inst.posed_frame && !inst.samples->pose.empty() && inst.drawn_tick == pw.state->tick) {
            // Keep the published samples and the age of every solver through a pause.
            ++inst.posed_frame;
            if (inst.history.valid) ++inst.history.frame, ++inst.history.due;
            if (inst.warp_frame != ~0ull) ++inst.warp_frame;
            if (inst.inertial_frame != ~0ull) ++inst.inertial_frame;
            if (inst.stood.frame != ~0ull) ++inst.stood.frame;
            if (inst.gait.frame != ~0ull) ++inst.gait.frame;
            if (inst.posture.frame != ~0ull) ++inst.posture.frame;
            if (inst.body && inst.body->frame) ++inst.body->frame;
            continue;
        }
        // A paused step already spans every tick since the last evaluation, including skipped pictures.
        if (pw.paused) inst.pending_seconds = static_cast<double>(pw.delta);
        else inst.pending_seconds += static_cast<double>(pw.delta);
        pw.driven = pw.directed || !inst.ragdoll.empty() || inst.was_driven || (pw.physical && pw.physical->rising);
        inst.was_driven = !inst.ragdoll.empty();
        if (!budget) {
            const float distance = l.has_viewer ? length(sub(pw.to_world.t, l.viewer)) : 0;
            ws.candidates.push_back({i, pw.e.id(), std::isfinite(distance) ? distance : 0.0f});
            continue;
        }
        const AnimationLod& lod = pw.lod ? *pw.lod : defaults;
        const bool pinned = pw.driven || pw.e.id() == budget->local_player.id || pw.e.id() == budget->camera_target.id ||
                            (pw.related && focused(w, pw.e, *budget));
        const LodProjection p = project_bounds(project, l, lod, pw.to_world);
        auto& history = inst.history;
        if (!p.visible && !p.shadow && !pinned && !pw.always) {
            history.tier = Tier::None;
            ++stats.hidden;
            history.waiting = false;
            history.remaining = 0;
            history.valid = false;
            continue;
        }
        history.tier = pinned ? Tier::None : tier_for(*budget, p, history.tier);
        const AnimationLodTier tier = pinned ? AnimationLodTier{} : limits(lod, history.tier);
        pw.period = std::clamp(tier.period, 1u, 60u);
        pw.modifiers = tier.modifiers;
        if (tier.layers != 0) pw.layers = tier.layers;
        if (tier.influences != 0) ws.skin_limits.set(pw.e.id(), std::min(tier.influences, 8u));
        const std::uint64_t key = pose_key(pw);
        const LoopTime phase = pw.mm_state && pw.mm_state->active ? pw.mm_state->clip_time :
                              pw.state->layers.empty() ? LoopTime{} : pw.state->layers[0].time;
        const Vec3 displacement = sub(pw.to_world.t, history.position);
        const float jump = std::max(1.0f, 2 * lod.radius);
        pw.ticks_per_frame = static_cast<float>(pw.state->tick - history.tick) + (alpha - history.alpha);
        pw.discontinuous = history.frame + 1 != ws.frame || pw.state->tick < history.tick ||
                           dot(displacement, displacement) > jump * jump ||
                           std::abs(qdot(history.rotation, pw.to_world.r)) < 0.707107f;
        if (!history.valid || pw.discontinuous || key != history.key || pw.period != history.period ||
            pw.ticks_per_frame <= 0 || std::abs(loop_difference(phase, history.phase)) > 0.25) {
            history.valid = false;
            history.remaining = 0;
        }
        history.phase = phase;
        history.frame = ws.frame;
        history.key = key;
        history.position = pw.to_world.t;
        history.rotation = pw.to_world.r;
        history.tick = pw.state->tick;
        history.alpha = alpha;
        history.period = pw.period;
        if (history.valid && ws.frame < history.due) {
            if (history.remaining != 0) ws.posing.push_back(i);
            continue;
        }
        const std::size_t bones = inst.def->skeleton.size();
        const auto layers = std::max<std::size_t>(1, std::min(pw.layers, inst.def->graph.layers.size()));
        const auto estimate = 1 + (bones * (layers + 1) + 31) / 32 + (pw.modifiers ? 2 : 0);
        const auto cost = lod.cost_us == 0 ? static_cast<std::int64_t>(estimate) : lod.cost_us;
        const float priority = std::isfinite(lod.priority) ? std::clamp(lod.priority, 0.0f, 100.0f) : 1;
        const float value = priority * (1 + std::clamp(p.height, 0.0f, 1.0f) * 10) / (1 + std::max(0.0f, p.distance) * 0.05f);
        const auto age = history.waiting ? ws.frame - inst.posed_frame : 0;
        ws.candidates.push_back({i, pw.e.id(), value, cost, pinned, inst.posed_frame == 0, age});
    }
    ws.skin_limits.end();
    std::sort(ws.candidates.begin(), ws.candidates.end(), [budget](const Candidate& a, const Candidate& b) {
        if (a.pinned != b.pinned) return a.pinned;
        if (a.first != b.first) return a.first;
        if (a.age != b.age) return a.age > b.age;
        if (a.rank != b.rank) return budget ? a.rank > b.rank : a.rank < b.rank;
        return a.id < b.id;
    });
    bool granted = false;
    for (std::size_t i = 0; i < ws.candidates.size(); ++i) {
        const Candidate& c = ws.candidates[i];
        PoseWork& pw = ws.pose_work[c.index];
        Instance& inst = *pw.inst;
        auto& history = inst.history;
        if (!budget) {
            history.tier = Tier::None;
            history.valid = false;
            history.remaining = 0;
            pw.modifiers = !l.budget.lod_enabled || (i < l.budget.full_characters && c.rank <= l.budget.full_distance);
            const std::uint64_t every = pw.modifiers ? 1 : c.rank <= l.budget.far_distance ? 2 : 4;
            if (!pw.driven && inst.posed_frame != 0 && (ws.frame + pw.e.index) % every != 0) continue;
        } else {
            if (!c.pinned && !c.first && granted && stats.budget_us && stats.reserved_us + c.cost > stats.budget_us) {
                ++stats.postponed;
                history.waiting = true;
                if (history.remaining != 0) ws.posing.push_back(c.index);
                continue;
            }
            stats.reserved_us += c.cost;
            if (c.pinned) ++stats.protected_poses;
            else if (!c.first) granted = true;
            history.waiting = false;
            const auto interval = history.valid ? pw.period : 1 + pw.e.index % pw.period;
            history.due = ws.frame + interval;
            if (history.valid) pw.gap = ws.frame - inst.posed_frame;
            const auto gap = static_cast<std::uint32_t>(std::min<std::uint64_t>(60, pw.gap));
            history.span = c.pinned ? 1u : std::max(gap, pw.period);
            pw.smooth = history.valid && history.span > 1;
            history.remaining = 0;
            history.valid = true;
        }
        pw.elapsed = pw.gap == 1 ? pw.delta : static_cast<float>(inst.pending_seconds);
        inst.pending_seconds = 0;
        inst.posed_frame = ws.frame;
        bind_adjustments(l, pw);
        if (pw.modifiers) {
            pw.chains = pw.chain_set;
            bind_ik(l, pw);
            if (pw.lock && pw.lock->enabled && pw.lock->source == FootContactSource::Markers) {
                stand_checks += check_stands(*inst.def, inst.feet);
                for (const auto& layer : inst.part_layers) stand_checks += check_stands(*layer.def, inst.feet);
            }
            if (places_feet(pw)) {
                const auto feet = static_cast<std::uint32_t>(std::count_if(inst.ik.feet.begin(), inst.ik.feet.end(), [](int foot) { return foot >= 0; }));
                pw.probe_allowance = std::min(probe_budget, feet);
                // the way ahead of each foot and of its toes, the riser before them, the place it lands on, and for one that is about to land the risers around its sole
                pw.ahead_allowance = (pw.feet->settle > 0 ? 4 : 3) * feet;
                for (const GroundState::Step& s : inst.ik.ground.steps) if (s.landing) pw.ahead_allowance += 5;
                probe_budget -= pw.probe_allowance;
            }
            pw.body = active_body_ik(w, pw);
            if (pw.body || pw.chains) ws.solving.push_back(c.index);
            if (!pw.body) inst.body.reset();
            if (pw.hands) resolve_hand_clips(l, pw);
        } else pw.hands = nullptr;
        pw.evaluate = true;
        ws.posing.push_back(c.index);
        ++stats.evaluated;
    }
    core::counter("anim-stand-checks", "animation", stand_checks);
    // the look ahead of a swinging foot takes what every character's own probes left
    for (const auto i : ws.posing) {
        PoseWork& pw = ws.pose_work[i];
        pw.ahead_allowance = std::min(probe_budget, pw.ahead_allowance);
        probe_budget -= pw.ahead_allowance;
    }
    stats.interpolated = static_cast<std::uint32_t>(ws.posing.size()) - stats.evaluated;
    stats.reduced = static_cast<std::uint32_t>(ws.pose_work.size()) - stats.evaluated;
}

// What the solvers of a figure drew it to, in the world.
void solver_targets(const WorldState& ws, const ecs::World& w, const PoseWork& pw, std::vector<SolverTarget>& out) {
    out.clear();
    const Instance& inst = *pw.inst;
    const Skeleton& sk = inst.def->skeleton;
    const auto add_target = [&](SolverKind kind, int bone, float weight, Vec3 position) {
        if (weight > 0) out.push_back({kind, static_cast<std::int16_t>(bone), std::min(weight, 1.0f), position});
    };
    const auto world_of_model = [&](const Bone& b) { return compose(pw.to_world, b).t; };
    if (pw.lock != nullptr && pw.lock->enabled) for (std::size_t i = 0; i < 2; ++i) add_target(SolverKind::FootLock, inst.feet[i], inst.locks[i].planted ? 1.0f : 0.0f, inst.locks[i].position);
    if (pw.ik != nullptr) for (const TwoBoneIk& g : pw.ik->goals)
        add_target(SolverKind::IkGoal, sk.find(schema::intern_text(g.tip)), g.weight, g.target.id != 0 ? world_bone(ws, w, ecs::Entity::from_id(g.target.id)).t : world_of_model(Bone{g.position}));
    if (pw.look != nullptr) add_target(SolverKind::LookAt, inst.head, pw.look->weight, pw.look->target.id != 0 ? world_bone(ws, w, ecs::Entity::from_id(pw.look->target.id)).t : pw.look->position);
    if (pw.body != nullptr && inst.body != nullptr && inst.body_rig) for (std::size_t i = 0; i < inst.body->targets.size(); ++i)
        add_target(SolverKind::FullBody, inst.body_rig->bones[i], inst.body->targets[i].position_weight, world_of_model(inst.body->targets[i].model));
    if (pw.chains != nullptr) for (std::size_t i = 0; i < inst.ik.targets.size() && i < inst.ik.chains.size() && i < pw.chains->chains.size(); ++i)
        if (inst.ik.targets[i].live && !inst.ik.chains[i].bones.empty()) add_target(SolverKind::IkChain, inst.ik.chains[i].bones.back(), pw.chains->chains[i].weight, world_of_model(inst.ik.targets[i].model));
    if (pw.warp != nullptr && pw.warp->enabled) {
        const ecs::Entity mover = pw.warp->mover.id != 0 ? ecs::Entity::from_id(pw.warp->mover.id) : pw.e, above = ecs::parent_of(w, mover);
        const scene::SceneOrigin* origin = above.valid() ? nullptr : scene::find_scene_origin(w);
        for (const WarpTarget& t : pw.warp->targets)
            if (const Vec3 at = scene::to_local(origin, {t.position, t.rotation}).position; t.active && t.result == WarpResult::Warping)
                add_target(SolverKind::WarpTarget, -1, 1, above.valid() ? scene::world_of(w, above).transform_point(at) : at);
    }
}

// The drawn frame of every watched figure, once everything that moves its bones is through.
void hand_over_poses(Watcher& watcher, const WorldState& ws, const ecs::World& w, float alpha) {
    JAGE_PROFILE_ZONE("animation.rewind", "animation");
    std::vector<SolverTarget> targets;
    Pose moved;
    for (const PoseWork& pw : ws.pose_work) {
        const Instance& inst = *pw.inst;
        const Pose* model = &inst.samples->model;
        if (model->size() != inst.def->skeleton.size() || !watcher.watches(w.id(), pw.e)) continue;
        const Mat4 root = shown_world(ws, w, pw.e);
        // a constraint may have moved a bone entity after the pose
        if (inst.entity_mode && !ws.constrained.empty()) {
            moved = *model;
            const Mat4 to_root = root.inverse();
            for (std::size_t b = 0; b < inst.bones.size() && b < inst.rel.size(); ++b)
                if (const Mat4 shown = shown_world(ws, w, inst.bones[b]), posed = root * inst.rel[b]; std::memcmp(&shown, &posed, sizeof shown) != 0) moved[b] = world_bone_of(to_root * shown);
            model = &moved;
        }
        solver_targets(ws, w, pw, targets);
        const std::array<float, 2> contacts = pw.mm_active && pw.mm_state != nullptr && (pw.lock == nullptr || !pw.lock->enabled)
            ? std::array<float, 2>{(pw.mm_state->foot_contacts & 1u) != 0 ? 1.0f : 0.0f, (pw.mm_state->foot_contacts & 2u) != 0 ? 1.0f : 0.0f} : pw.contacts;
        std::array<float, 2> ground{};
        if (const auto& probed = inst.ik.ground.feet; places_feet(pw) && probed.size() >= 2) {
            const Mat4 to_root = root.inverse();
            for (std::size_t side = 0; side < 2; ++side) if (probed[side].found) ground[side] = to_root.transform_point(probed[side].point).y;
        }
        watcher.drawn(w.id(), PoseSeen{pw.e, ws.step, alpha, root, inst.def->skeleton, *model, {inst.feet[0], inst.feet[1]}, contacts, ground, targets});
    }
}

float sample_alpha(const PoseWork& pw, float alpha) {
    if (!pw.smooth || has_modifiers(pw) || pw.moves != nullptr) return alpha;
    // Sample the clip at the end of the blend, without advancing the controller.
    float ahead = std::min(4.0f, pw.ticks_per_frame * static_cast<float>(pw.inst->history.span - 1));
    for (const auto& layer : pw.state->layers) {
        if (layer.next >= 0 || layer.frozen_weight > 0) return alpha;
        const double step = loop_difference(layer.time, layer.previous_time);
        if (step <= 0) return alpha;
        ahead = std::min(ahead, static_cast<float>(0.125 / step));
    }
    return alpha + ahead;
}

bool carries_legs(const Instance& inst, const Definition& d) {
    if (inst.feet[0] < 0 || inst.feet[1] < 0) return false;
    const std::span<const float> mask = d.masks.size() > 1 ? std::span<const float>(d.masks[1]) : std::span<const float>();
    return mask.empty() || (mask[static_cast<std::size_t>(inst.feet[0])] > 0.5f && mask[static_cast<std::size_t>(inst.feet[1])] > 0.5f);
}
// The foot falls and the travel of a layer on the legs, over those below it.
void lay_legs(const Definition& d, const AnimatorState& s, float alpha, float tick_seconds, float weight, Instance::Legs& legs) {
    thread_local std::vector<PlayingClip> playing;
    playing_clips(d, s, alpha, playing, 1);
    if (playing.empty()) return;
    const AnimatorLayerState& ls = s.layers[1];
    // a clip in step goes on as the figure does, not at its own rate
    if (playing.size() == 1 && ls.next < 0 && tick_seconds > 0) if (const double gone = loop_difference(ls.time, ls.previous_time); gone >= 0) playing[0].rate = static_cast<float>(gone) * d.clips[static_cast<std::size_t>(playing[0].clip)].duration / tick_seconds;
    legs.own_travel *= 1 - weight;
    legs.travel = add(mul(legs.travel, 1 - weight), mul(travel_velocity(d, playing), weight));
    if (std::ranges::none_of(playing, [&](const PlayingClip& c) { return std::ranges::any_of(d.clips[static_cast<std::size_t>(c.clip)].markers, [](const ClipMarker& m) { return m.name.starts_with("plant."); }); })) return;
    legs.own_contact *= 1 - weight;
    const std::array<float, 2> own{marker_contact(d, playing, "plant.L", "lift.L"), marker_contact(d, playing, "plant.R", "lift.R")};
    for (std::size_t f = 0; f < 2; ++f) legs.contact[f] = legs.contact[f] * (1 - weight) + own[f] * weight;
}

// How much of a working Layer part shows.
float layer_share(const detail::WorkingPart& w) { return w.weight * std::clamp(static_cast<const LayerPart*>(w.part->fields.get())->weight.at(w.strength), 0.0f, 1.0f); }
// The parts of a figure on its pose, `alpha` of the way through the last tick: layers by rank, then posture, then gait.
void pose_parts(const WorldState& ws, const PoseWork& pw, float alpha) {
    pw.inst->played = nullptr;
    pw.inst->legs = {};
    detail::FigurePosture& held = pw.inst->posture;
    held.live = false;
    if (pw.moves == nullptr) { pw.inst->gait.live = false; return; }
    held.drawn = {};
    JAGE_PROFILE_ZONE("animation.modifiers", "animation");
    thread_local std::vector<detail::StatePart> states;
    thread_local std::vector<detail::WorkingPart> parts;
    thread_local AnimatorState small;
    const Instance& inst = *pw.inst;
    const MoveModifiers& m = *pw.moves;
    Pose& pose = inst.samples->pose;
    states.clear();
    if (inst.def->has_parts) state_parts(inst.def->graph, *pw.state, pw.mm_active, states);
    detail::working_parts(m, {&ws.modifier_docs}, states, alpha, parts);
    thread_local Pose other;
    if (!pw.mm_active) for (const detail::WorkingPart& p : parts) {
        const Definition* d = p.part->kind == takes_kind() && p.weight > 0 ? part_layer(inst, p) : nullptr;
        if (d == nullptr) continue;
        evaluate(*d, *pw.state, alpha, pw.strip, other, 0, pw.layers);
        blend(pose, pose, other, p.weight);
        if (p.weight >= 0.5f) for (const Instance::PartLayer& l : inst.part_layers) if (l.def.get() == d) pw.inst->played = l.def;
    }
    const float clock = (static_cast<float>(m.clock) - 1 + alpha) * m.tick_seconds;
    const float speed = pw.motion != nullptr ? flat(pw.motion->velocity) : 0.0f;
    for (const PosePlace place : {PosePlace::Layers, PosePlace::Posture, PosePlace::Gait}) {
        if (place != PosePlace::Layers && !pw.modifiers) break;  // the budget's: a far figure keeps its layers
        for (const detail::WorkingPart& p : parts) {
            const MovePartKind& kind = *p.part->kind;
            if (kind.place != place || p.weight <= 0) continue;
            if (kind.pose != nullptr) {
                kind.pose({.fields = p.part->fields.get(), .strength = p.strength, .weight = p.weight, .seconds = clock, .direction = p.direction, .seed = p.seed, .skeleton = &inst.def->skeleton}, pose);
                continue;
            }
            if (&kind == posture_kind()) add_posture(held.drawn, *static_cast<const PosturePart*>(p.part->fields.get()), p.strength, p.weight);
            if (&kind == balance_kind()) add_sway(held.drawn, *static_cast<const BalancePart*>(p.part->fields.get()), p.strength, p.weight, static_cast<double>(clock), p.seed);
            if ((&kind == flinch_kind() || &kind == stagger_kind()) && held.rig) {
                const float since = (static_cast<float>(p.age) - 1 + alpha) * m.tick_seconds;
                const Vec3 way = qrotate(qconj(pw.to_world.r), way_of(p.direction)), front = qrotate(body_turn(pw.motion, pw.physical, alpha), held.rig->front);
                if (&kind == flinch_kind()) add_flinch(held.drawn, *static_cast<const FlinchPart*>(p.part->fields.get()), p.strength, p.weight, since, way, front);
                else add_stagger(held.drawn, *static_cast<const StaggerPart*>(p.part->fields.get()), p.strength, p.weight, since, way, front);
            }
            const Definition* d = &kind == layer_kind() ? part_layer(inst, p) : nullptr;
            const float weight = d != nullptr ? layer_share(p) : 0.0f;
            if (weight <= 0) continue;
            bool fresh = false;
            part_state(*d, m, p, *inst.def, pw.state, speed, small, fresh);
            if (static_cast<const LayerPart*>(p.part->fields.get())->mode == LayerMode::Replace && carries_legs(inst, *d)) lay_legs(*d, small, alpha, m.tick_seconds + (clip_in_step(*static_cast<const LayerPart*>(p.part->fields.get()), *d, m) != nullptr ? m.beside - m.beside_before : 0.0f), weight, pw.inst->legs);
            for (std::size_t i = 1; i < small.layers.size(); ++i) small.layers[i].weight *= weight;
            evaluate(*d, small, alpha, true, pose, 1);
        }
    }
    if (const Vec3 way = staggers(pw); dot(way, way) > 0) {
        // the hips go down as far as legs that reach out ask for
        const float leg = held.rig->leg * std::abs(pw.to_world.s.y), reach = std::min(0.45f, leg > 0 ? length(way) / leg : 0.0f);
        held.drawn.lower = std::max(held.drawn.lower, 1 - std::sqrt(1 - reach * reach));
    }
    held.live = held.rig && !held.drawn.nothing();
    constexpr float kLetGo = 0.15f;  // seconds an action takes its stance over in
    const float stands = pw.moved == detail::Moved::Acts ? 0.0f : 1.0f, step = pw.since / kLetGo;
    held.stands = pw.discontinuous ? stands : std::clamp(stands, held.stands - step, held.stands + step);
    detail::FigureGait& g = pw.inst->gait;
    if (g.legs.empty()) return;
    thread_local std::vector<detail::BaseClip> base;
    base_clips(graph_played(inst), inst, pw.state, pw.mm_active ? pw.mm_state : nullptr, pw.mm_sample_s, pw.distance, alpha, pw.speed, base);
    const detail::GaitFrame f{.seconds = pw.since, .moved = pw.moved, .velocity = pw.motion != nullptr ? pw.motion->velocity : Vec3{}, .to_world = pw.to_world,
                              .jump = pw.mm_state != nullptr ? pw.mm_state->jump_serial : 0u, .fresh = pw.discontinuous || (g.frame != ~0ull && g.frame + pw.gap != ws.frame), .alpha = alpha, .share = left_to_gait(inst, m, parts)};
    g.frame = ws.frame;
    detail::gait_frame(g, m, parts, base, f);
}

bool same_pose(const PoseWork& a, const PoseWork& b) {
    const auto& x = *a.inst;
    const auto& y = *b.inst;
    if (x.def != y.def || a.evaluate != b.evaluate || a.smooth != b.smooth) return false;
    if (!a.evaluate || a.smooth) {
        if (x.samples != y.samples || x.history.span != y.history.span || x.history.remaining != y.history.remaining) return false;
        if (!a.evaluate) return true;
    }
    if (a.strip != b.strip || a.layers != b.layers || a.ticks_per_frame != b.ticks_per_frame) return false;
    const auto& u = *a.state;
    const auto& v = *b.state;
    if (u.layers.size() != v.layers.size() || u.parameters.size() != v.parameters.size()) return false;
    for (std::size_t i = 0; i < u.layers.size(); ++i) {
        const auto& l = u.layers[i];
        const auto& r = v.layers[i];
        if (l.next >= 0 || r.next >= 0 || l.frozen_weight > 0 || r.frozen_weight > 0 || l.state != r.state ||
            l.time != r.time || l.previous_time != r.previous_time || l.weight != r.weight) return false;
    }
    return u.parameters.empty() || std::memcmp(u.parameters.data(), v.parameters.data(), u.parameters.size() * sizeof(float)) == 0;
}

void group_poses(WorldState& ws, bool budgeted) {
    // A hit needs equal inputs and, for blends, the very same endpoints.
    std::array<PoseWork*, 128> recent{};
    std::size_t count = 0;
    for (const auto i : ws.posing) {
        auto& pw = ws.pose_work[i];
        auto& inst = *pw.inst;
        if (budgeted && !inst.entity_mode && !pw.driven && !pw.physical && !pw.matcher && !pw.adjuster && !pw.moves && !has_modifiers(pw)) {
            auto& h = inst.history;
            const auto key = pw.evaluate ? (h.phase.fraction >> 57) + h.period + h.span : 64 + h.remaining * 7 + h.span;
            auto& match = recent[key % recent.size()];
            if (match && same_pose(pw, *match)) {
                ++match->owners;
                pw.shared = match->shared;
                match->shared = &pw;
                h.remaining = pw.evaluate ? (pw.smooth ? h.span - 1 : 0) : h.remaining - 1;
                continue;
            }
            match = &pw;
        }
        ws.posing[count++] = i;
    }
    ws.posing.resize(count);
    for (const auto i : ws.posing) {
        auto& pw = ws.pose_work[i];
        auto& samples = pw.inst->samples;
        // Split a shared pose before a writer can change another group's endpoints.
        const bool keep = !pw.evaluate || pw.smooth;
        if (samples.use_count() > (keep ? pw.owners : 1))
            samples = keep ? std::make_shared<PoseSamples>(*samples) : std::make_shared<PoseSamples>();
        for (auto* other = pw.shared; other; other = other->shared) other->inst->samples = samples;
    }
}

// Whose layers show on the parts of the body, the highest first; one row where it is the same all over.
void body_rows(const Instance& inst, const MoveModifiers& m, const Avatar* avatar, bool matches, std::span<const detail::WorkingPart> parts, std::vector<TogetherRow>& out) {
    struct Lies { std::uint64_t modifier = 0; const Definition* def = nullptr; float share = 0; bool covers = false; };
    std::vector<Lies> lies;
    float open = 1;
    for (std::size_t i = parts.size(); i-- > 0;) {
        const detail::WorkingPart& w = parts[i];
        const bool layer = w.part->kind == layer_kind(), swaps = w.part->kind == takes_kind() && !matches;
        const Definition* d = w.weight > 0 && (layer || swaps) ? part_layer(inst, w) : nullptr;
        if (d == nullptr) continue;
        const std::uint64_t by = detail::modifier_by(m, w.serial);
        if (layer) {
            if (const float share = layer_share(w); share > 0) lies.push_back({by, d, share, static_cast<const LayerPart*>(w.part->fields.get())->mode == LayerMode::Replace});
            continue;
        }
        for (const TakeSwap& swap : static_cast<const TakesPart*>(w.part->fields.get())->replace)
            out.push_back({.what = TogetherWhat::Clip, .name = detail::asset_text(swap.with.id), .value = open * w.weight, .causes = {{by, open * w.weight}}});
        open *= 1 - w.weight;
    }
    if (lies.empty()) return;
    const Skeleton& skeleton = inst.def->skeleton;
    std::vector<TogetherRow> rows;
    const auto add = [&](std::string_view name, std::span<const float> bones) {
        TogetherRow row{.what = TogetherWhat::Body, .name = std::string(name), .value = 0, .causes = {}};
        float own = 1;
        for (const Lies& l : lies) {
            float on = 0;
            for (std::size_t li = 1; li < l.def->masks.size(); ++li) {
                const std::vector<float>& mask = l.def->masks[li];
                for (std::size_t b = 0; b < bones.size(); ++b) if (bones[b] > 0) on = std::max(on, b < mask.size() ? mask[b] : mask.empty() ? 1.0f : 0.0f);
            }
            if (on <= 0) continue;
            if (row.causes.empty() || row.causes.back().modifier != l.modifier) row.causes.push_back({l.modifier, 0});
            row.causes.back().value += own * l.share * on;
            if (l.covers) own *= 1 - l.share * on;
        }
        row.value = 1 - own;
        rows.push_back(std::move(row));
    };
    Avatar found;
    avatar = body_avatar(skeleton, avatar, found);
    if (avatar != nullptr) for (const std::string_view part : body_parts()) {
        const std::string name(part);
        const std::vector<float> bones = body_weights(skeleton, *avatar, {&name, 1});
        if (std::ranges::any_of(bones, [](float w) { return w > 0; })) add(part, bones);
    }
    if (rows.empty()) add("body", std::vector<float>(skeleton.size(), 1.0f));
    const auto same = [&](const TogetherRow& r) {
        return std::ranges::equal(r.causes, rows.front().causes, [](const TogetherCause& a, const TogetherCause& b) { return a.modifier == b.modifier && a.value == b.value; });
    };
    if (std::ranges::all_of(rows, same)) {
        rows.resize(1);
        rows.front().name = "body";
    }
    for (TogetherRow& r : rows) if (!r.causes.empty()) out.push_back(std::move(r));
}
}  // namespace

std::vector<TogetherRow> together_on(const ecs::World& w, ecs::Entity e) {
    std::vector<TogetherRow> out;
    const auto* m = w.alive(e) ? w.get_read<MoveModifiers>(e) : nullptr;
    if (m == nullptr) return out;
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto world = l.worlds.find(w.id());
    if (world == l.worlds.end()) return out;
    const WorldState& ws = world->second;
    const auto found = ws.instances.find(e.id());
    const Instance* inst = found != ws.instances.end() && found->second.def ? &found->second : nullptr;
    const auto* state = w.get_read<AnimatorState>(e);
    const bool matches = inst != nullptr && matching(*inst, w.get_read<MotionMatchState>(e));
    std::vector<detail::StatePart> states;
    std::vector<detail::WorkingPart> parts;
    if (inst != nullptr && inst->def->has_parts && state != nullptr) state_parts(inst->def->graph, *state, matches, states);
    detail::working_parts(*m, {&ws.modifier_docs}, states, 1, parts);
    detail::together(*m, parts, out);
    std::string error;
    if (inst != nullptr) body_rows(*inst, *m, inst->avatar != 0 ? avatar_of(l, inst->avatar, error) : nullptr, matches, parts, out);
    return out;
}

LodProjection combine_views(LodProjection a, LodProjection b) noexcept {
    if (a.visible != b.visible) return a.visible ? a : b;
    return {std::min(a.distance, b.distance), std::max(a.height, b.height), a.visible, a.shadow || b.shadow};
}

// An unscaled menu graph plays on a private clock. No events, root motion or writes to the step's state.
static const AnimatorState* real_pose(Instance& inst, const AnimatorState* state, float speed, float dt, bool full_speed) {
    const auto& def = *inst.def;
    const bool ready = state && state->graph == def.graph_id && state->layers.size() == def.graph.layers.size()
                       && state->parameters.size() == def.graph.parameters.size();
    if (!inst.real_clock || inst.real_clock->state.graph != def.graph_id) {
        inst.real_clock = std::make_unique<RealClock>();
        if (ready) inst.real_clock->state = *state;
        else reset(def, inst.real_clock->state);
    }
    auto& clock = inst.real_clock->state;
    if (ready && state->parameters.size() == clock.parameters.size() && state->layers.size() == clock.layers.size()) {
        // A consumed trigger stays consumed until the source lowers and raises it again.
        auto& seen = inst.real_clock->seen;
        const bool first = seen.size() != state->parameters.size();
        if (first) seen.resize(state->parameters.size());
        for (std::size_t i = 0; i < seen.size(); ++i) {
            const float value = state->parameters[i];
            if (first || seen[i] != value) clock.parameters[i] = value;
            seen[i] = value;
        }
        // The step can consume a trigger before presentation sees it. Play and cross-fade also write the layer directly.
        auto& layers = inst.real_clock->layers;
        layers.resize(clock.layers.size());
        bool together = full_speed;
        const auto destination = [](const AnimatorLayerState& layer) { return layer.next >= 0 ? layer.next : layer.state; };
        for (std::size_t i = 0; i < layers.size(); ++i) {
            const auto& source = state->layers[i];
            auto& drawn = clock.layers[i];
            auto& last = layers[i];
            const auto target = destination(source);
            const bool entered = target != last.destination || source.entries != last.entries
                                 || (source.next >= 0 && source.transition != last.transition);
            const bool restarted = target == last.destination && source.entries != last.entries;
            // Do not replay an exit that the faster clock has already reached.
            if (entered && (target != destination(drawn) || restarted)) drawn = source;
            last = {target, source.transition, source.entries};
            drawn.weight = source.weight;
            if (source.state != drawn.state || source.next != drawn.next || source.transition != drawn.transition) together = false;
        }
        if (together) {
            inst.real_clock.reset();
            inst.has_drawn = false;
            inst.history.valid = false;
            inst.history.tick = state->tick;
            return state;
        }
    }
    if (dt > 0) {
        TickResult ignored;
        tick(def, clock, static_cast<double>(dt) * static_cast<double>(speed), false, ignored);
        for (auto& layer : clock.layers) {
            layer.previous_time = layer.time;
            layer.previous_next_time = layer.next_time;
            layer.previous_progress = layer.progress;
        }
    }
    return &clock;
}

static void present_frame(ecs::World& w, float alpha, float real, double time_scale) {
    JAGE_PROFILE_ZONE("animation.pose", "animation");
    Library& l = lib();
    const core::Nanoseconds start = core::now();
    bind_outdated(l, w);
    PoseQueries* queries = nullptr;
    {
        const std::lock_guard lock(l.mutex);
        auto& kept = l.worlds[w.id()].queries;
        if (kept == nullptr) kept = std::make_unique<PoseQueries>(w);
        queries = kept.get();
    }
    // A menu can open before the first simulation step.
    if (time_scale != 1) for (auto& v : queries->animators.chunks()) {
        if (optional_column<AnimatorState>(v)) continue;
        const auto animators = v.get_read<Animator>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r) && animators[r].enabled && animators[r].update_mode == AnimatorUpdate::UnscaledTime)
                (void)definition_of(w, v.entities()[r]);
    }
    const AnimationBudget* budget = active_budget(w, queries->budgets);
    LodProjector project;
    if (budget) {
        LodViewSource source;
        LodProjector preview;
        {
            const std::lock_guard lock(l.mutex);
            if (!l.budget.lod_enabled) budget = nullptr;
            source = l.lod_view;
            if (const auto it = l.worlds.find(w.id()); it != l.worlds.end()) preview = it->second.preview;
        }
        if (budget && source) project = source(w);
        if (preview) {
            project = [screen = std::move(project), scene_view = std::move(preview)](Vec3 center, float radius) {
                const auto scene = scene_view(center, radius);
                return screen ? combine_views(scene, screen(center, radius)) : scene;
            };
        }
    }
    WorldState* wsp = nullptr;
    {
        const std::lock_guard lock(l.mutex);
        WorldState& ws = l.worlds[w.id()];
        wsp = &ws;
        ++ws.frame;
        std::erase_if(ws.layers, [&](const auto& row) { return row.second.frame + 1 < ws.frame || !w.alive(ecs::Entity::from_id(row.first)); });
        l.stats.pose_layers = static_cast<std::uint32_t>(ws.layers.size());
        l.stats.crowd_poses = 0;
        ws.pose_work.clear();
        find_gaps(ws);
        std::vector<detail::StatePart> carried;
        for (ecs::ChunkView& v : queries->animators.chunks()) {
            const auto animators = v.get_read<Animator>();
            const auto* states = optional_column<AnimatorState>(v);
            const auto entities = v.entities();
            const bool related = optional_column<ecs::Parent>(v) || optional_column<ecs::Children>(v);
            const auto* matcher_column = optional_column<MotionMatcher>(v);
            const auto* mm_state_column = optional_column<MotionMatchState>(v);
            const auto* ik_column = optional_column<IkGoals>(v);
            const auto* look_column = optional_column<LookAt>(v);
            const auto* feet_column = optional_column<FootPlacement>(v);
            const auto* physical_column = optional_column<PhysicalAnimation>(v);
            const auto* distance_column = optional_column<DistanceMatch>(v);
            const auto* motion_column = optional_column<CapsuleMotion>(v);
            const auto* stride_column = optional_column<StrideWarp>(v);
            const auto* orient_column = optional_column<OrientationWarp>(v);
            const auto* lock_column = optional_column<FootLock>(v);
            const auto* warp_column = optional_column<MotionWarp>(v);
            const auto* springs_column = optional_column<SpringChains>(v);
            const auto* colliders_column = optional_column<SpringColliders>(v);
            const auto* hands_column = optional_column<HandPose>(v);
            const auto* chains_column = optional_column<IkChains>(v);
            const auto* limits_column = optional_column<RotationLimits>(v);
            const auto* adjuster_column = optional_column<BoneSpaceAdjuster>(v);
            const auto* twist_column = optional_column<TwistBones>(v);
            const auto* interactions_column = optional_column<Interactions>(v);
            const auto* moves_column = optional_column<MoveModifiers>(v);
            const auto* lod_column = optional_column<AnimationLod>(v);
            const auto* action_column = optional_column<TraversalState>(v);
            const auto* worlds_column = optional_column<scene::LocalToWorld>(v);
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r) || !animators[r].enabled) continue;
                const auto e = entities[r];
                const auto it = ws.instances.find(e.id());
                if (it == ws.instances.end() || !it->second.def || it->second.hold_pose) continue;
                const auto layer = ws.layers.find(e.id());
                const bool layered = layer != ws.layers.end();
                const bool directed = layered && layer->second.frame == ws.frame && layer->second.graph;
                const bool unscaled = animators[r].update_mode == AnimatorUpdate::UnscaledTime;
                const bool own_clock = unscaled && !directed && !matcher_column && (time_scale != 1 || it->second.real_clock);
                if (!states && !directed && !own_clock) continue;
                auto& pw = ws.pose_work.emplace_back();
                pw.e = e;
                pw.inst = &it->second;
                if (directed) pw.layer = &layer->second;
                pw.directed = directed || (layered && layer->second.frame + 1 == ws.frame);
                pw.delta = unscaled ? real : static_cast<float>(static_cast<double>(real) * time_scale);
                pw.paused = !unscaled && !pw.directed && time_scale == 0;
                if (!own_clock) pw.inst->real_clock.reset();
                if (own_clock) {
                    const auto early = states ? ws.early.end() : ws.early.find(e.id());
                    const auto* source = states ? &states[r] : early != ws.early.end() ? &early->second : nullptr;
                    pw.state = real_pose(*pw.inst, source, animators[r].speed, real, time_scale == 1);
                } else if (states) pw.state = &states[r];
                else {
                    auto& initial = layer->second.initial;
                    if (initial.graph != pw.inst->def->graph_id) reset(*pw.inst->def, initial);
                    pw.state = &initial;
                }
                if (pw.paused && pw.inst->drawn_tick != pw.state->tick) pw.delta = simulated_seconds(ws, pw, alpha, 0);
                pw.speed = animators[r].speed;
                // an action's warp windows hold its contacts: no gait warp, foot lock or ground placement beside them
                const bool action = action_column != nullptr && action_column[r].active;
                pw.strip = action || animators[r].apply_root_motion;
                pw.moved = moved_by(&animators[r], motion_column != nullptr ? &motion_column[r] : nullptr, action);
                pw.always = animators[r].culling_mode == AnimatorCulling::AlwaysAnimate;
                pw.related = related;
                pw.gap_below = gap_below(ws, w, e);
                pw.to_world = world_bone_of(lower(worlds_column ? worlds_column[r].value : scene::world_of(w, e), pw.gap_below));
                if (matcher_column) pw.matcher = &matcher_column[r];
                if (mm_state_column) pw.mm_state = &mm_state_column[r];
                if (ik_column) pw.ik = &ik_column[r];
                if (look_column) pw.look = &look_column[r];
                if (feet_column && !action) pw.feet = &feet_column[r];
                if (physical_column) pw.physical = &physical_column[r];
                if (distance_column) pw.distance = &distance_column[r];
                if (motion_column) pw.motion = &motion_column[r];
                if (stride_column && !action) pw.stride = &stride_column[r];
                if (orient_column && !action) pw.orient = &orient_column[r];
                if (lock_column && !action) pw.lock = &lock_column[r];
                bool moved = pw.physical && dot(pw.physical->push, pw.physical->push) > 0;  // by somebody else than its player
                if (warp_column) pw.warp = &warp_column[r];
                if (springs_column) pw.springs = &springs_column[r];
                if (colliders_column) pw.colliders = &colliders_column[r];
                if (hands_column && hands_column[r].enabled && !hands_column[r].hands.empty()) pw.hands = &hands_column[r];
                if (chains_column && chains_column[r].enabled && !chains_column[r].chains.empty()) pw.chain_set = &chains_column[r];
                if (limits_column) pw.limits = &limits_column[r];
                if (adjuster_column) pw.adjuster = &adjuster_column[r];
                if (twist_column) pw.twist = twist_column[r].enabled;
                if (interactions_column) pw.interactions = &interactions_column[r];
                if (moves_column && (moves_column[r].clock != 0 || pw.inst->gait.settles())) {
                    pw.moves = &moves_column[r];
                    carried.clear();
                    if (pw.inst->def->has_parts) state_parts(pw.inst->def->graph, *pw.state, matching(*pw.inst, pw.mm_state), carried);
                    bind_moves(l, ws, pw.inst, *pw.moves, carried, feet_column ? &feet_column[r] : nullptr);
                    find_foot_falls(ws, *pw.inst, *pw.moves, pw.state, pw.mm_state);
                    moved = moved || dot(pw.moves->pace.way, pw.moves->pace.way) > 0;
                }
                if (action || (pw.lock && (!pw.lock->enabled || tells_of_feet(*pw.inst, *pw.lock, matching(*pw.inst, pw.mm_state))))) pw.inst->catches = Catches::No;
                else if (moved) pw.inst->catches = Catches::Steps, pw.inst->caught_for = 0;
                pw.stands = pw.inst->feet[0] >= 0 || pw.inst->feet[1] >= 0;  // a push that begins asks where the last frame had them
                if (pw.inst->catches != Catches::No) pw.lock = pw.inst->catches == Catches::Steps ? &kSteps : &kLetsGo;
                if (lod_column) pw.lod = &lod_column[r];
            }
        }
        for (auto& pw : ws.pose_work) pw.inst->ragdoll.clear();
        for (ecs::ChunkView& v : queries->bodies.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const auto body = v.entities()[r];
            const auto* binding = w.get_read<RagdollBone>(body);
            const auto it = ws.instances.find(binding->character.id);
            if (it == ws.instances.end() || !it->second.def) continue;
            auto& inst = it->second;
            const auto& skeleton = inst.def->skeleton;
            const int index = skeleton.find(schema::intern_text(binding->bone));
            if (index < 0) continue;
            if (inst.ragdoll.empty()) inst.ragdoll.resize(skeleton.size());
            auto& target = inst.ragdoll[static_cast<std::size_t>(index)];
            if (!target.valid() || body.id() < target.id()) target = body;
        }
        share_gaps(ws, w);
        schedule_poses(w, l, ws, budget, project, alpha);
        group_poses(ws, budget != nullptr);
    }
    WorldState& ws = *wsp;
    Watcher* const watcher = g_watcher.load(std::memory_order_acquire);
    std::atomic<std::uint32_t> probes{0};
    GroundProbe ground = l.probe;
    if (!ground && l.world_ground != nullptr) ground = l.world_ground(w);
    detail::FootGround floors_drawn;
    if (!ground && !l.world_ground && l.drawn_ground) {
        std::vector<detail::FootArea> areas;
        std::vector<std::uint64_t> carriers;
        const FloorOf floor_of = floors().load(std::memory_order_acquire);
        for (const auto i : ws.posing) {
            const auto& pw = ws.pose_work[i];
            if (!pw.evaluate || !pw.modifiers || !places_feet(pw)) continue;
            const auto scale = pw.to_world.s;
            const float size = std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)});
            const float span = pw.feet->probe_height + pw.feet->probe_depth;
            areas.push_back({pw.to_world.t, span * std::max(size, 1.0f) + pw.inst->ik.reach * size, pw.e});
            if (floor_of) {
                const auto floor = floor_of(w, pw.e);
                if (floor.valid()) carriers.push_back(floor.id());
            }
            for (const auto& support : pw.inst->supports) if (support.body) carriers.push_back(support.body);
        }
        if (!areas.empty()) floors_drawn = l.drawn_ground(w, areas, carriers);
    }
    const GroundRelief relief = l.ground_relief ? relief_from(w, l.ground_relief(w)) : GroundRelief{};
    auto evaluate_pose = [&](PoseWork& pw, Instance& inst) {
        const float elapsed = pw.elapsed;
        const bool has_mm = pw.mm_state != nullptr && pw.matcher != nullptr;
        const float simulated = simulated_seconds(ws, pw, alpha, elapsed);
        inst.drawn_tick = pw.state->tick, inst.drawn_alpha = alpha, inst.has_drawn = true;
        pw.since = inst.real_clock ? elapsed : simulated;
        const bool mm_active = has_mm && pw.mm_state->active && inst.mm_db && inst.mm_bindings != nullptr
                               && pw.mm_state->clip_index >= 0 && static_cast<std::size_t>(pw.mm_state->clip_index) < inst.mm_db->clips.size();
        pw.mm_active = mm_active;
        if (has_mm) {
            JAGE_PROFILE_ZONE("animation.inertialize", "animation");
            const bool skipped_frame = pw.discontinuous || inst.inertial_frame + pw.gap != ws.frame;
            inst.inertial_frame = ws.frame;
            if (skipped_frame) {
                inst.inertial.reset();
                inst.has_last_sample = false;
            }
            bool jumped = false;
            LoopTime now_lt{};
            const std::int32_t clip = pw.mm_state->clip_index;
            // a time on a take: the loops' whole turns do not matter, a take that ends counts from its start
            const auto seconds_of = [&](std::int32_t i, LoopTime t) {
                const PoseDbClipInfo& ci = inst.mm_db->clip_infos[static_cast<std::size_t>(i)];
                return static_cast<float>((ci.loop ? core::fraction_of(t.fraction) : local_time(t)) * static_cast<double>(ci.duration));
            };
            if (mm_active) {
                const PoseDbClipInfo& ci = inst.mm_db->clip_infos[static_cast<std::size_t>(clip)];
                if (pw.mm_state->previous_clip_index == clip) {
                    const double step = loop_difference(pw.mm_state->clip_time, pw.mm_state->previous_clip_time);
                    now_lt = step >= 0.0 ? advanced(pw.mm_state->previous_clip_time, loop_step(step * static_cast<double>(alpha))) : pw.mm_state->clip_time;
                } else {
                    now_lt = pw.mm_state->clip_time;
                }
                const float sample_s = seconds_of(clip, now_lt);
                pw.mm_sample_s = std::max(0.0f, sample_s);
                matched_pose(inst, clip, sample_s, pw.strip, inst.samples->pose);
                bool time_jump = false;
                if (inst.has_last_sample && inst.last_mm_active && inst.last_clip_index == clip && ci.duration > 1e-6f) {
                    const double expected_delta = static_cast<double>(simulated * pw.speed) / static_cast<double>(ci.duration);
                    const double actual_delta = loop_difference(now_lt, inst.last_sample_lt);
                    time_jump = std::abs(actual_delta - expected_delta) * static_cast<double>(ci.duration) > 0.12;
                }
                jumped = inst.last_jump_serial != pw.mm_state->jump_serial || !inst.last_mm_active || inst.last_clip_index != clip || time_jump;
            } else {
                if (!inst.def->graph.layers.empty()) evaluate(*inst.def, *pw.state, alpha, pw.strip, inst.samples->pose, 0, 1);
                else inst.samples->pose = inst.def->skeleton.rest;
                jumped = inst.last_jump_serial != pw.mm_state->jump_serial || inst.last_mm_active;
            }
            jumped = jumped && inst.inertial.initialized;
            const Inertializer::Feet feet{&inst.def->skeleton, {inst.feet[0], inst.feet[1]}, {inst.toes[0], inst.toes[1]}};
            if (jumped) {
                // the speeds of both sources over one tick from `behind` this frame's time, where a graph can be read too, or from the new take's start
                const float tick = ws.tick_seconds, behind = alpha * tick;
                const float seconds = tick * std::clamp(elapsed / std::max(simulated, 1e-6f), 1e-3f, 1e3f);  // a tick lasts as many of the frame's
                float from_seconds = seconds;
                auto& [from, from_begin, from_end, to_begin, to_end] = inst.cut;
                const auto graph = [&](Pose& now, Pose& begin, Pose& end) {
                    evaluate(*inst.def, *pw.state, alpha, pw.strip, now, 0, 1);
                    evaluate(*inst.def, *pw.state, 0, pw.strip, begin, 0, 1);
                    evaluate(*inst.def, *pw.state, 1, pw.strip, end, 0, 1);
                };
                float later = 0;
                const auto take = [&](std::int32_t i, float at, Pose& begin, Pose& end) {
                    matched_pose(inst, i, at + later - behind * pw.speed, pw.strip, begin);
                    matched_pose(inst, i, at + later + (tick - behind) * pw.speed, pw.strip, end);
                };
                const float now_s = mm_active ? seconds_of(clip, now_lt) : 0;
                if (mm_active && !inst.mm_db->clip_infos[static_cast<std::size_t>(clip)].loop) later = std::max(0.0f, behind * pw.speed - now_s);
                if (mm_active) take(clip, now_s, to_begin, to_end);
                else if (!inst.def->graph.layers.empty()) graph(to_end, to_begin, to_end);
                else to_begin = to_end = inst.samples->pose;
                if (inst.last_mm_active && inst.has_last_sample && inst.last_mm_db == inst.mm_db_id && inst.last_clip_index >= 0
                    && static_cast<std::size_t>(inst.last_clip_index) < inst.mm_db->clips.size()) {
                    const float at = seconds_of(inst.last_clip_index, inst.last_sample_lt) + simulated * pw.speed;
                    matched_pose(inst, inst.last_clip_index, at, pw.strip, from);
                    take(inst.last_clip_index, at, from_begin, from_end);
                } else if (!inst.last_mm_active && mm_active && !inst.def->graph.layers.empty()) {
                    graph(from, from_begin, from_end);
                } else {
                    from_seconds = tick;
                    inst.inertial.carry_on(elapsed - behind, from_begin);
                    inst.inertial.carry_on(elapsed - behind + tick, from_end);
                    inst.inertial.carry_on(elapsed, from);
                }
                const Inertializer::Cut cut{from, from_begin, from_end, to_begin, to_end, seconds, from_seconds};
                inst.inertial.step(inst.samples->pose, elapsed, pw.matcher->blend_seconds, &cut, &feet);
            } else {
                inst.inertial.step(inst.samples->pose, elapsed, pw.matcher->blend_seconds, nullptr, &feet);
            }
            inst.last_mm_db = inst.mm_db_id;
            inst.last_jump_serial = pw.mm_state->jump_serial;
            inst.last_mm_active = mm_active;
            inst.last_clip_index = mm_active ? clip : -1;
            inst.last_sample_lt = now_lt;
            inst.has_last_sample = mm_active;
            // Compose animator upper layers 1..N (such as Armed, Carry, Aim, Recoil, Hit) on top of the inertialized base pose.
            if (inst.def->graph.layers.size() > 1) evaluate(*inst.def, *pw.state, alpha, false, inst.samples->pose, 1, pw.layers);
        } else {
            evaluate(*inst.def, *pw.state, sample_alpha(pw, alpha), pw.strip, inst.samples->pose, 0, pw.layers);
        }
        pose_parts(ws, pw, alpha);
        const auto* control = pw.physical;
        if (control && control->rising) {
            if (!inst.resting.empty()) {
                // this frame shows the body at rest; the next one starts from it with the speed the clip then has
                inst.get_up.reset();
                inst.get_up.step(inst.resting, elapsed, control->blend_seconds);
                inst.risen = inst.samples->pose;
                inst.samples->pose.swap(inst.resting);
                inst.resting.clear();
            } else if (inst.get_up.active || !inst.risen.empty()) {
                constexpr float half_life_fraction = 0.42f;  // leaves a hundredth of the way at blend_seconds
                const float blend = control->blend_seconds * half_life_fraction;
                if (!inst.risen.empty() && !(elapsed > 0)) {
                    inst.samples->pose = inst.get_up.prev_pose;
                } else if (!inst.risen.empty()) {
                    const Pose& rest = inst.get_up.prev_pose;
                    const Inertializer::Cut cut{rest, rest, rest, inst.risen, inst.samples->pose, elapsed, elapsed};
                    inst.get_up.step(inst.samples->pose, elapsed, blend, &cut);
                    inst.risen.clear();
                } else {
                    inst.get_up.step(inst.samples->pose, elapsed, blend);
                }
            }
        } else if (inst.get_up.initialized || !inst.resting.empty()) {
            inst.get_up.reset();
            inst.resting.clear();
            inst.risen.clear();
        }
        turn_roots(inst.def->skeleton, body_turn(pw.motion, pw.physical, alpha), inst.samples->pose);
        if (pw.layer) {
            blend(inst.samples->pose, inst.samples->pose, pw.layer->local, pw.layer->weight);
            if (pw.layer->move_root) pw.to_world = compose(pw.to_world, pw.layer->root);
        }
        if (!inst.ik.adjustments.empty()) adjust_bones(inst.def->skeleton, inst.samples->pose, inst.ik.adjustments, pw.adjuster->weight);
        if (!inst.ragdoll.empty()) inst.def->skeleton.to_model(inst.samples->pose, inst.plain);
        if (has_modifiers(pw)) {
            run_modifiers(ground, floors_drawn, relief, ws, w, pw, alpha, elapsed, probes);
        } else {
            forget_twists(inst);
            if (inst.gait.live) {  // of a far figure's gait its place over the feet stays
                for (std::size_t b = 0; b < inst.samples->pose.size(); ++b)
                    if (inst.def->skeleton.parents[b] < 0) inst.samples->pose[b].t = add(inst.samples->pose[b].t, inst.gait.drawn.ahead);
            }
            if (!pw.smooth) inst.def->skeleton.to_model(inst.samples->pose, inst.samples->model);
        }
        inst.stood = pw.stands ? stands_on(ws, w, pw) : Stood{.body = pw.to_world, .frame = ws.frame};
    };
    auto run = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            PoseWork& pw = ws.pose_work[ws.posing[i]];
            Instance& inst = *pw.inst;
            if (pw.evaluate) {
                if (pw.smooth) inst.samples->pose.swap(inst.samples->previous);
                evaluate_pose(pw, inst);
            }
            if (!pw.body && !pw.chains) publish_pose(w, pw);
        }
    };
    pose_jobs("animation-pose", ws.posing.size(), run);
    std::int64_t bodies = 0;
    if (!ws.solving.empty()) {
        // Freeze socket and attachment targets before any solver moves their source rig.
        {
            const std::lock_guard lock(l.mutex);
            for (const auto k : ws.solving) {
                auto& pw = ws.pose_work[k];
                if (pw.chains) capture_chains(ws, w, pw);
                if (pw.body) { capture_goals(ws, w, pw, alpha, pw.elapsed); ++bodies; }
            }
        }
        pose_jobs("animation-ik", ws.solving.size(), [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                auto& pw = ws.pose_work[ws.solving[i]];
                publish_pose(w, pw);
            }
        });
    }
    // presented worlds (presentation-only state: no component changes): bones, then attachments, then constraints
    std::uint32_t constraints = 0;
    std::optional<Naming> cycle_names;
    {
        const std::lock_guard lock(l.mutex);
        const Watcher* rewinds = watcher != nullptr && take_past(ws, w, *watcher) ? watcher : nullptr;
        if (watcher == nullptr) (void)end_past(ws);
        const FramePlaced placed = place_presented(l, ws, w, rewinds);
        constraints = placed.constraints;
        if (placed.new_cycles) cycle_names = naming_of(l, ws);
        if (rewinds != nullptr) each_past(ws, w, *rewinds, [&](ecs::Entity e, const Instance& inst, const PastFrame& past) { place_past(ws, w, e, inst, past); });
        else if (watcher != nullptr) hand_over_poses(*watcher, ws, w, alpha);
        ws.worlds.end();
        l.stats.constraints = constraints;
        l.stats.probes = probes.load();
        l.stats.pose_ns = core::now() - start;
        core::counter("anim-full-body-ik", "animation", bodies);
        core::counter("animators-posed", "animation", l.stats.evaluated);
        core::counter("anim-pose-ns", "animation", l.stats.pose_ns);
        core::counter("anim-budget-us", "animation", l.stats.budget_us);
        core::counter("anim-reserved-us", "animation", l.stats.reserved_us);
        core::counter("anim-interpolated", "animation", l.stats.interpolated);
        core::counter("anim-hidden", "animation", l.stats.hidden);
        core::counter("anim-postponed", "animation", l.stats.postponed);
        core::counter("anim-protected", "animation", l.stats.protected_poses);
    }
    if (cycle_names) warn_cycles(*wsp, w, *cycle_names);
}

void present_world(ecs::World& w, float alpha, float dt) {
    present_frame(w, alpha, dt, 1);
}

Mat4 drawn_world(const ecs::World& w, ecs::Entity e) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    return lower(scene::world_of(w, e), wi != l.worlds.end() ? gap_below(wi->second, w, e) : 0);
}

// The frame's last transform pass moved what a system of the frame wrote after the pose stage: the lowered picture follows it.
void follow_transforms(const ecs::World& w) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    if (wi == l.worlds.end()) return;
    for (const auto& [e, gap] : wi->second.lowered)
        if (const auto it = wi->second.worlds.now.find(e.id()); it != wi->second.worlds.now.end() && w.alive(e)) it->second = lower(scene::world_of(w, e), gap);
}

Presented presented(const ecs::World& w) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    if (wi == l.worlds.end()) return {};
    return Presented{&wi->second.worlds.now, &wi->second.shares.now, &wi->second.skin_limits.now};
}

std::uint64_t crowd_share_key(const ecs::World& w, ecs::Entity e) {
    const auto* m = w.get_read<CrowdMember>(e);
    if (m == nullptr) return 0;
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    CrowdGroups::Member member;
    if (!crowd_member(l, e.id(), *m, member)) return 0;
    const auto wi = l.worlds.find(w.id());
    return crowd_pose(wi != l.worlds.end() ? &wi->second : nullptr, member).key;
}

bool model_bones(const ecs::World& w, ecs::Entity skinned, std::uint64_t mesh, std::span<Mat4> out) {
    Library& l = lib();
    const std::lock_guard lock(l.mutex);
    const auto wi = l.worlds.find(w.id());
    // a crowd member: its group's pose, sampled once per frame
    if (const auto* m = w.get_read<CrowdMember>(skinned)) {
        CrowdGroups::Member member;
        if (!crowd_member(l, skinned.id(), *m, member)) return false;
        const CrowdGroups::Shown group = crowd_pose(wi != l.worlds.end() ? &wi->second : nullptr, member);
        const std::uint64_t frame = wi != l.worlds.end() ? wi->second.frame : 0;
        CrowdPose& cp = l.crowd[group.key ^ (w.id() * 0x94D049BB133111EBull)];
        if (cp.frame != frame || cp.model.empty()) {
            std::string error;
            const Clip* clip = clip_of(l, m->clip.id, error);
            const Avatar* avatar = avatar_of(l, m->avatar.id, error);
            if (clip == nullptr || avatar == nullptr) return false;
            auto bit = l.crowd_bindings.find({m->clip.id, m->avatar.id});
            if (bit == l.crowd_bindings.end()) bit = l.crowd_bindings.emplace(std::make_pair(m->clip.id, m->avatar.id), bind_clip(*clip, avatar->skeleton)).first;
            cp.local = avatar->skeleton.rest;
            sample(*clip, bit->second, static_cast<float>(fraction_of(group.phase)) * clip->duration, cp.local);
            avatar->skeleton.to_model(cp.local, cp.pose);
            cp.model.resize(cp.pose.size());
            for (std::size_t b = 0; b < cp.pose.size(); ++b) cp.model[b] = matrix(cp.pose[b]);
            cp.skeleton = &avatar->skeleton;
            cp.frame = frame;
            ++l.stats.crowd_poses;
        }
        const std::vector<std::string>* joints = drawn_skin_of(l, mesh, out.size());
        if (joints == nullptr || cp.skeleton == nullptr) return false;
        // the joints' bones by name, found once per group and mesh
        if (cp.mesh != mesh || cp.joint_bones.size() != joints->size()) {
            cp.mesh = mesh;
            cp.joint_bones.resize(joints->size());
            for (std::size_t j = 0; j < joints->size(); ++j) cp.joint_bones[j] = cp.skeleton->find((*joints)[j]);
        }
        for (std::size_t j = 0; j < out.size(); ++j) {
            const int b = j < cp.joint_bones.size() ? cp.joint_bones[j] : -1;
            out[j] = b >= 0 ? cp.model[static_cast<std::size_t>(b)] : Mat4{};
        }
        return true;
    }
    if (wi == l.worlds.end()) return false;
    // the nearest animator up the hierarchy with a pose
    ecs::Entity a = skinned;
    const Instance* inst = nullptr;
    for (int guard = 0; a.valid() && guard < 64; ++guard, a = ecs::parent_of(w, a)) {
        const auto it = wi->second.instances.find(a.id());
        if (it != wi->second.instances.end() && it->second.def && !it->second.samples->model.empty()) { inst = &it->second; break; }
    }
    if (inst == nullptr) return false;
    const std::vector<std::string>* joints = drawn_skin_of(l, mesh, out.size());
    if (joints == nullptr) return false;
    const Mat4 relative = shown_world(wi->second, w, skinned).inverse() * shown_world(wi->second, w, a);
    const Skeleton& sk = inst->def->skeleton;
    const Pose& model = drawn_pose(*inst);
    for (std::size_t j = 0; j < out.size(); ++j) {
        const int b = j < joints->size() ? sk.find((*joints)[j]) : -1;
        out[j] = b >= 0 ? relative * matrix(model[static_cast<std::size_t>(b)]) : relative;
    }
    return true;
}

namespace {
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System t = sim::declared("animation.tick");
    t.user = &simulation;
    t.main = [](ecs::World& w, const sim::Tick& tick, void* user) {
        if (g_watcher.load(std::memory_order_acquire) != nullptr) { Library& l = lib(); const std::lock_guard lock(l.mutex); l.worlds[w.id()].step = tick.step - 1; }
        tick_world(w, tick.dt, static_cast<const sim::Simulation*>(user)->predicting());
    };
    sim::System m = sim::declared("animation.modifiers");
    m.user = &simulation;
    m.main = [](ecs::World& w, const sim::Tick& tick, void* user) { tick_modifiers(w, tick.dt, static_cast<const sim::Simulation*>(user)->predicting()); };
    sim::System p = sim::declared("animation.pose");
    p.user = &simulation;
    p.main = [](ecs::World& w, const sim::Tick& tick, void* user) {
        present_frame(w, static_cast<float>(tick.alpha), static_cast<float>(tick.dt), static_cast<const sim::Simulation*>(user)->time_scale());
    };
    sim::System f = sim::declared("animation.lowered");
    f.main = [](ecs::World& w, const sim::Tick&, void*) { follow_transforms(w); };
    std::string error;
    if (simulation.add(std::move(t), &error) == sim::kNoSystem || simulation.add(std::move(m), &error) == sim::kNoSystem || simulation.add(std::move(p), &error) == sim::kNoSystem || simulation.add(std::move(f), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "animation", "the animation systems do not attach: " + error); return nullptr; }
    struct Detach { std::uint64_t world = 0; ~Detach() { forget_world_id(world); } };
    auto d = std::make_shared<Detach>();
    d->world = simulation.world().id();
    return d;
}
const bool g_registered = [] { sim::register_world_systems(&attach); return true; }();
}  // namespace

}  // namespace jage::animation
