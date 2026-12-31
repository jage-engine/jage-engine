#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "jage/animation/skeleton.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The pose-modifier stage (manual chapter 32, "Pose modifiers"): IK, look-at, foot placement, spring bones and transform
// constraints on a pose in the character's model space; each writes back the local transforms of the bones it moves.
namespace jage::animation {

// A joint's freedom about its rest: the turn splits into a twist about `axis` and the lean of that axis.
struct JointLimit {
    int bone = -1;
    Vec3 axis{0, 1, 0};          // unit, in the frame of the bone at rest
    float swing = 3.14159265f;   // radians the axis may lean; 0 makes a hinge about it
    float twist_min = -3.14159265f, twist_max = 3.14159265f;
};

// A pose in both forms; `sync` recomputes the local transform of a bone (and model transforms below it) after a model edit.
struct PoseSpace {
    const Skeleton* skeleton = nullptr;
    Pose local, model;
    void build();                               // model from local
    void build_from(int bone);                  // the same after an edit of `bone`'s local transform: bones before it stand
    void set_model(int bone, const Bone& model_bone);   // the bone's model transform, its descendants follow
    void set_model_rotation(int bone, Quat rotation);
};

// Rotates the tip's grandparent and parent so the tip reaches `target` (model space), bending towards `pole`.
void two_bone_ik(PoseSpace& p, int tip, Vec3 target, const Quat* tip_rotation, Vec3 pole, float weight);
// Where a leg's knee points: off the line from the hip to the foot, so a solve keeps the plane it bends in.
[[nodiscard]] Vec3 knee_pole(const PoseSpace& p, int foot);
// Holds a hand or foot on `target` (model space) by two-bone IK, the limb bending in its animated plane.
void pin_limb(PoseSpace& p, int tip, Vec3 target, float weight, std::span<const JointLimit> limits);
// A bone moved (in its parent's frame), turned and scaled before the solvers run; its children keep their own size unless `scale_children`.
struct BoneAdjustment { int bone = -1; Vec3 offset{}; Quat rotation{}; Vec3 scale{1, 1, 1}; bool scale_children = false; };
void adjust_bones(const Skeleton& skeleton, Pose& local, std::span<const BoneAdjustment> bones, float weight);
// Turns a chain (root first, the head last) towards `target`, each bone its share, the whole turn clamped.
void look_at(PoseSpace& p, std::span<const int> chain, std::span<const float> shares, Vec3 forward_axis, Vec3 target, float clamp_radians, float weight);

// A ray down from `from` to `to`; true with the hit point and normal (world space).
using GroundProbe = std::function<bool(Vec3 from, Vec3 to, Vec3& hit, Vec3& normal)>;
// Ground that is drawn apart from the probed one: moves a probed point onto it, for the whole sole of a foot with its ankle there or for the point alone.
using GroundRest = std::function<void(std::size_t foot, bool sole, Vec3& hit, Vec3& normal)>;
struct FootSettings {
    float probe_height = 0.5f, probe_depth = 0.6f, max_step = 0.4f, foot_height = 0.08f;
    float body_tilt = 0;       // the share of the slope under the feet the body leans with
    float max_tilt = 0.5236f;  // radians
    float settle = 0;          // seconds the body takes to follow the ground (time constant), in the world and not against the character's own steps; 0: at once
};
// What the feet of a character stood on and how its body followed, kept from frame to frame.
struct GroundState {
    // the last support and where the character stood then (world space), for the frames the probe budget skips
    struct Foot { Vec3 point{}, normal{0, 1, 0}, from{}; bool found = false; };
    // a swinging foot goes over a step of the ground instead of jumping by it: what the shown ground still lacks of the probed one
    struct Step {
        Vec3 at{}, from{}, point{}, normal{0, 1, 0}, probed{};
        Vec3 bare{}, bare_normal{0, 1, 0};  // the probed ground without what GroundRest moved it by
        float raise = 0, offset = 0, speed = 0, lift = 0, ride = 0;
        bool seen = false, landing = false;
        bool keeps = false;           // on the tread it stood on, until its heel is past the edge
        bool flies = false, knows = false;  // `knows` the tread its landing is fitted to
        float air = 0, took = 0;      // seconds of this swing and of the last one
        Vec3 place{}, tread{};        // where the last one landed, from the character; the tread of this one
        Vec3 pace{};                  // the foot's way over the ground in the last frame
        Vec3 along{}, fit{}, want{};  // the sole's way, how far the foot is moved off the clip to stand clear of a riser, and how far it lands
        float on = 0;                 // metres along the sole from the ankle to the tread that carries it
    };
    std::vector<Foot> feet;
    std::vector<Step> steps;
    Quat tilt{};               // model space
    float drop = 0, fall = 0;  // metres along the character's up, and its speed in the world
    Vec3 root{};               // where the character stood
    bool primed = false;
};
// The legs beyond two bones and the memory of the ground: `legs` holds per foot its chain, first bone first (empty: knee and hip).
struct Sole { int toes = -1; float front = 0, back = 0; };  // the toes' bone, metres ahead of the ankle and behind it
struct GroundRig {
    std::span<const std::vector<int>> legs{};
    std::span<const JointLimit> limits{};
    GroundState* state = nullptr;
    float dt = 0;
    std::uint32_t ahead = 0;   // probes beyond the budget for the risers a swinging foot comes to
    std::span<const Sole> soles{};
    const GroundRest* rest = nullptr;
};
// Drops `hips`, the bone the legs hang from, so all feet reach the ground (it leans by `body_tilt`), then puts each foot over it by IK, as high as the animation
// lifts it above `foot_height` (`heights`: per foot the model height to read that from, else the pose's), aligned to the slope; returns the probes spent.
std::uint32_t foot_placement(PoseSpace& p, int hips, std::span<const int> feet, const Bone& to_world, const GroundProbe& probe, const FootSettings& s, std::uint32_t budget, std::span<const float> heights = {}, std::span<float> support = {}, const GroundRig& rig = {});

// Locomotion warps for a capsule the game moves (manual chapter 32, "Locomotion warping"); model space, y up.
// Turns the hips by `radians` about the vertical through them and the spine chain back by `spine_counter` of it in equal shares.
void orientation_warp(PoseSpace& p, int hips, std::span<const int> spine, float radians, float spine_counter);
// Scales each foot's offset from the character's origin along `direction` by `ratio` and lowers the hips so the legs keep
// their reach, `max_pelvis_drop` at most, a foot high in the air not counted; returns the drop. `raise` moves the hips alone.
float stride_warp(PoseSpace& p, int hips, std::span<const int> feet, Vec3 direction, float ratio, float max_pelvis_drop, float raise = 0);
struct FootLockSettings {
    float blend_in = 0, blend_out = 0.15f, max_distance = 0.35f, max_turn = 1.0471976f, step_distance = 0, step_turn = 0, step_seconds = 0.25f, step_height = 0.06f, release_height = 0;
    Vec3 ahead{};  // world space, from the character to where it comes to rest: a step lands under it there
    float stand = 0.15f;  // seconds both feet stand between two steps
    Vec3 across{};        // world space, unit: the way from one leg of the figure to the other, which no step crosses; {}: a step does not mind the other foot
};
struct FootLockState {
    Vec3 position{};      // where the foot was planted, world space
    Quat rotation{};
    Vec3 offset{};        // after the lift: the lock from the animated foot, world space, fading with `weight`
    Quat turn{};
    float weight = 0;     // the lock's share of the shown foot, before smoothing
    [[nodiscard]] float influence() const noexcept;
    bool planted = false;
    bool broken = false;  // the animated foot left `max_distance` or `max_turn`: the lock arms again at the next plant
    // under foot placement: the lift shown and the clip's lift on the last placed frame, and what a plant or release carries
    float lift = 0;
    float clip_lift = 0;
    float carry = 0;
    float carry_weight = 0;
    bool placed = false;
    Vec3 ground{};        // the last probed support under the foot, world space, for frames the probe budget skips
    Vec3 normal{0, 1, 0};
    bool grounded = false;
    Vec3 pose{};          // where the clip had the foot on the last frame, model space
    float still = 0;      // seconds the foot has been planted while the clip held it still
    bool stepping = false;
    Vec3 beside{};        // world space: what the other foot keeps a step from its place, until the next step goes there
    bool rolling = false;  // the clip lifted the heel and still has the toes on the ground: `toe` stays where it stood
    Vec3 toe{};           // world space
    float toe_height = 0;  // of the clip's toes, of its ankle without them, above the character's base while the foot was planted
    float toe_low = 0;    // the lowest the clip has had them since the plant
    float rolled = 0;     // seconds
    float cleared = 0;    // metres a released foot is lifted on its way back
    [[nodiscard]] float step_lift(const FootLockSettings& s) const noexcept;
};
// Sends a foot the body has left behind on a step back under it, while both feet stand; one foot at a time, each on its own side of the other. Call before the locks.
void foot_step(std::span<FootLockState> feet, std::span<const Bone> pose, std::span<const float> contacts, const Bone& to_world, const FootLockSettings& s, float dt);
// Holds a foot in contact where it was planted in the world, lets it come flat with the clip, and lets it go over `blend_out` seconds after its lift or break; with its `toes` it rolls over them first.
void foot_lock(PoseSpace& p, FootLockState& st, int foot, bool contact, const Bone& to_world, const FootLockSettings& s, float dt, int toes = -1);

// Spring bones: per chain bone a particle that follows the animated pose, pulled back by stiffness, slowed by damping,
// pushed out of capsule colliders; fixed sub-steps keep it deterministic.
struct SpringCapsule { Vec3 a{}, b{}; float radius = 0; };  // model space
struct SpringParams { float stiffness = 0.6f, damping = 0.2f, gravity = 0, drag = 0.05f, radius = 0.03f, max_angle = 1.3f; };
struct SpringState {
    std::vector<int> bones;            // the chain's bones, parent first
    std::vector<Vec3> position, previous;  // tips in world space
    std::vector<Vec3> animated;          // the frame's animated positions (scratch)
    std::vector<std::size_t> parent;     // each bone's parent in the chain (scratch)
    std::uint32_t carry = 0;             // the part of a sub-step not yet stepped, in 2^-32 of it: the next frame takes it
    Bone root{}, stepped{};              // the animated root in the world: at the last frame, and at the last sub-step
    bool primed = false;
};
void spring_chain_bones(const Skeleton& s, int root, std::vector<int>& out);
void spring_step(PoseSpace& p, SpringState& st, const SpringParams& params, std::span<const SpringCapsule> colliders, const Bone& to_world, float dt);
// The fixed 1/60 s sub-steps a frame of dt seconds takes (eight at most, a longer frame drops the rest); exact over any number of frames.
[[nodiscard]] std::uint32_t spring_substeps(SpringState& st, float dt) noexcept;

}  // namespace jage::animation

JAGE_FP_STRICT_END
