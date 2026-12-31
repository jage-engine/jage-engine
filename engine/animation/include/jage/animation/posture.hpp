#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/gait.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// How a figure holds itself (manual chapter 32, "Posture and balance"): a bent trunk, lower hips, an arm that hangs, a hand held to a
// place of the body, a body that sways. The feet stay where they are.
namespace jage::animation {

enum class BodySide : std::uint8_t { None = 0, Left = 1, Right = 2, Both = 3 };
enum class BodyPlace : std::uint8_t {
    Belly = 0, Chest = 1, LeftSide = 2, RightSide = 3, LowerBack = 4, Neck = 5, Head = 6, LeftShoulder = 7, RightShoulder = 8,
    LeftUpperArm = 9, RightUpperArm = 10, LeftThigh = 11, RightThigh = 12, LeftKnee = 13, RightKnee = 14
};
inline constexpr std::size_t kBodyPlaces = 15;
[[nodiscard]] std::string_view body_place_name(BodyPlace place) noexcept;

// Every value leaves the figure as it is at its default.
struct PosturePart {
    StrengthValue forward{.low = 0, .high = 0, .keys = {}}, side{.low = 0, .high = 0, .keys = {}}, turn{.low = 0, .high = 0, .keys = {}};
    StrengthValue head_forward{.low = 0, .high = 0, .keys = {}}, head_side{.low = 0, .high = 0, .keys = {}}, head_turn{.low = 0, .high = 0, .keys = {}};
    StrengthValue head_level{.low = 0, .high = 0, .keys = {}};
    StrengthValue hips_lower{.low = 0, .high = 0, .keys = {}};
    BodySide hangs = BodySide::None;
    StrengthValue hang{.low = 0, .high = 1, .keys = {}};
    BodySide hand = BodySide::None;
    BodyPlace to = BodyPlace::Belly;
    StrengthValue hold;
    schema::Vec3 offset{};                // of the leg's length: to its right, up, forward
};
struct BalancePart {
    StrengthValue sway{.low = 0, .high = 0, .keys = {}};
    float sway_seconds = 2.6f;
    StrengthValue footing;
    schema::Buffer<BodyPart, 4> body;     // whose muscles; none: every one
    StrengthValue muscles;
};

// The posture of a frame as numbers; those of several parts add up.
struct PostureDrawn {
    Vec3 trunk{}, head{};                 // radians: forward, to its right, turned to its right
    float level = 0;                      // 0 to 1: how much of the trunk's bend the head takes back
    float lower = 0;                      // of the leg's length
    Vec3 sway{};                          // radians the body tips about its feet: x forward, y to its right
    std::array<float, 2> hang{};          // 0 to 1, left and right
    struct Hold { std::uint8_t arm = 0; BodyPlace to = BodyPlace::Belly; float weight = 0; Vec3 offset{}; };
    std::array<Hold, 4> holds{};          // the later one lies over the earlier one
    std::uint8_t held = 0;
    [[nodiscard]] bool nothing() const noexcept { return !bends() && hang[0] <= 0 && hang[1] <= 0 && held == 0; }
    [[nodiscard]] bool bends() const noexcept;
};
void add_posture(PostureDrawn& out, const PosturePart& part, float strength, float weight) noexcept;
// `seconds`: the clock the body sways by, the same on every machine.
void add_sway(PostureDrawn& out, const BalancePart& part, float strength, float weight, double seconds, std::uint32_t seed) noexcept;

// The bones of a figure's body in its rest pose, -1 for what it has not.
struct BodyArm { int shoulder = -1, upper = -1, lower = -1, hand = -1; float length = 0, palm = 0, thick = 0; Quat hand_axes{}; };  // `thick`: from the bones to the palm's skin, 0 not measured
struct BodyRig {
    int hips = -1, neck = -1, head = -1;
    std::vector<int> spine;               // from the hips up
    std::vector<GaitLeg> legs;            // the left one first when it walks on two
    std::array<BodyArm, 2> arms;          // left, right
    Pose rest;                            // model space
    float leg = 0;                        // the length of a leg, by which the places of a body are measured
    Vec3 front{0, 0, 1};
    struct Skin { int bone = -1; std::array<float, 2> out{}; };  // for the left and the right hand: metres out to it, 0 not measured; `bone` below 0: the place's own
    std::array<std::vector<Skin>, kBodyPlaces> skin;
};
struct FullBodyRig;
[[nodiscard]] BodyRig body_rig(const Skeleton& skeleton, const FullBodyRig& roles, std::span<const GaitLeg> legs, std::span<const SkinPlace> skin = {});
// Where a hand is held, in the rest pose: a point on the bones, the way out to the skin and the way the fingers lie. `out`: metres to the skin, by the
// avatar's measure or taken from the length of the legs.
struct BodySpot { int on = -1; Vec3 base{}, normal{}, along{}; float out = 0; };
[[nodiscard]] bool body_spot(const Skeleton& skeleton, const BodyRig& rig, std::size_t arm, BodyPlace place, BodySpot& out);
// A body's skin in its rest pose: corners in model space, three indices a triangle, and of each corner the bone it follows most.
struct BodySkin { std::vector<Vec3> corners; std::vector<std::uint32_t> triangles; std::vector<int> bones; std::size_t skinned = 0; };  // of `triangles` those before `skinned` bend with the body, the others hang on a bone
[[nodiscard]] BodySkin skin_of_model(const assets::Model& model, const Skeleton& skeleton);
// Avatar::skin from it; a place without skin in front of it is left out.
void measure_skin(const BodySkin& skin, Avatar& avatar);

// The part of the body a bone belongs to: that of the nearest joint above it, `roles` as FullBodyRig finds them.
[[nodiscard]] BodyPart body_part_of(const Skeleton& skeleton, std::span<const int> roles, int bone);

// The hanging arms' own swing, in the world.
struct ArmSwing { Vec3 elbow{}, hand{}, elbow_speed{}, hand_speed{}, shoulder{}; float left_over = 0; bool on = false, fresh = false; };  // as they were `left_over` seconds ago

// Trunk, head, hips and sway, each joint within its limit; the legs are solved again. Before the gait.
// `turned`: how the drawn body stands to the way its rig faces.
void draw_posture(PoseSpace& pose, const BodyRig& rig, const PostureDrawn& posture, std::span<const JointLimit> limits = {}, Quat turned = {});
// The arms, after the feet are placed: they hang by their weight in the world, then the hands go to their places. `kept`: of each arm
// what a goal of the game leaves to the posture.
void draw_arms(PoseSpace& pose, const BodyRig& rig, const PostureDrawn& posture, std::array<ArmSwing, 2>& swings, const Bone& to_world, float seconds,
               std::array<float, 2> kept = {1, 1}, std::span<const JointLimit> limits = {});
// Where a hand lies on the body: its wrist and how it is turned. False on a body without that place.
[[nodiscard]] bool place_on_body(const PoseSpace& pose, const BodyRig& rig, std::size_t arm, BodyPlace place, Vec3 offset, Bone& out);

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::PosturePart, "PosturePart");
JAGE_SCHEMA_TRAITS_NAMED(jage::animation::BalancePart, "BalancePart");

JAGE_FP_STRICT_END
