#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/ik.hpp"
#include "jage/animation/move_parts.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// An uneven gait worked out from an even one (manual chapter 32, "Gait"): the clock of the walk runs faster while a bad leg carries the
// weight, and the drawn body goes ahead of the character by just that much, so a foot on the ground stands still whatever the clip.
namespace jage::animation {

inline constexpr std::size_t kMostLegs = 10;  // the avatar's two, and eight a game names

// What a movement modifier changes about one leg. Every value leaves the leg as it is at its default.
struct GaitPart {
    schema::StringId leg{};               // left, right or the bone of a foot; none: every leg
    StrengthValue ground_time, step, lift;
    StrengthValue stiff{.low = 0, .high = 0, .keys = {}}, turned_out{.low = 0, .high = 0, .keys = {}}, sink{.low = 0, .high = 0, .keys = {}};
    StrengthValue hips_drop{.low = 0, .high = 0, .keys = {}}, trunk_over{.low = 0, .high = 0, .keys = {}};
};

// The values of one leg at work.
struct LegGait {
    float ground_time = 1;                // of its usual time on the ground
    float step = 1;                       // how far it steps past the other foot, of the usual length
    float lift = 1;                       // how high the foot comes off the ground
    float stiff = 0;                      // 0 to 1: the knee stays straight while the leg swings, which takes it round outside
    float turned_out = 0;                 // degrees
    float sink = 0;                       // the body goes down onto this leg, of the leg's length
    float hips_drop = 0;                  // degrees the hips tip down to the other side while it carries the weight
    float trunk_over = 0;                 // degrees the trunk leans over it meanwhile, below zero away from it
    [[nodiscard]] bool even() const noexcept { return *this == LegGait{}; }
    bool operator==(const LegGait&) const = default;
};
// Of two wounds in one leg the stronger counts, value by value; they do not add up.
void add_gait(LegGait& leg, const GaitPart& part, float strength, float weight) noexcept;

// When the feet of a clip stand on the ground, seconds from its start: the markers plant.L, lift.L, plant.R, lift.R (plant.<bone> for other
// feet), and for a foot without them the way it moves.
struct FootStand { float from = 0, to = 0; bool fell = true; };  // `fell`: it came down at `from`, else it stood as the clip began
struct ClipSteps {
    std::array<std::vector<FootStand>, kMostLegs> feet;
    std::size_t count = 0;
    float duration = 0;
    bool loop = false;
    Vec3 travel{};                        // lengths of its leg a second the body goes over a standing foot, in the character's frame
};
[[nodiscard]] ClipSteps find_steps(const Clip& clip, const ClipBinding& binding, const Skeleton& skeleton, std::span<const int> feet);

// The cycle a time of the clip lies in, from the first foot's fall to its next one.
struct FootFall { float down = 0, stays = 0; };  // of the cycle: where it comes down, how long it stands; `stays` 0: not known
struct StepCycle {
    double at = 0;                        // 0 to 1
    float seconds = 0;                    // of the clip
    std::array<FootFall, kMostLegs> feet{};
    std::size_t count = 0;
};
[[nodiscard]] bool step_cycle(const ClipSteps& steps, float seconds, StepCycle& out) noexcept;
// 0 to 1 and back while the foot carries the weight, 0 in the air; and how far it is into the air, 0 at both ends.
[[nodiscard]] float carries(const FootFall& foot, double at) noexcept;
// 0 to 1 on its way through the air, 0 on the ground.
[[nodiscard]] float aloft(const FootFall& foot, double at) noexcept;
[[nodiscard]] float swings(const FootFall& foot, double at) noexcept;

// The clock of a cycle that hurries over the bad legs: place = even + swing / (2 pi) sin(2 pi (even - middle)).
struct GaitClock { double swing = 0, middle = 0; };
// `stride`: metres of a cycle over the length of a leg. It bounds how far the body goes ahead of the character.
[[nodiscard]] GaitClock gait_clock(std::span<const LegGait> legs, const StepCycle& cycle, float stride) noexcept;
[[nodiscard]] double place_at(const GaitClock& clock, double even) noexcept;
[[nodiscard]] double even_at(const GaitClock& clock, double place) noexcept;

// What the gait does to a frame, as numbers a cut can blend out of.
struct GaitDrawn {
    float sink = 0;                       // model units down
    float hips = 0, trunk = 0;            // radians about the way the character faces
    struct Leg { float ahead = 0, low = 0, out = 0, turned = 0, air = 0; };  // `ahead`: along the way it goes, model units; `out`: of the way a stiff leg goes round
    std::array<Leg, kMostLegs> legs{};
    [[nodiscard]] bool nothing() const noexcept;
    void add(const GaitDrawn& other, float weight) noexcept;
};
// A leg in the rest pose: its length, its foot's bone above the ground and turned as the foot stands flat, and the side it is on, 1 left.
struct GaitLeg { int foot = -1, thigh = -1; float length = 0, flat = 0, side = 1; Quat rest{}; };
[[nodiscard]] GaitLeg gait_leg(const Skeleton& skeleton, int hips, int foot, std::span<const int> chain = {});
struct GaitRig {
    int hips = -1, head = -1;
    std::span<const GaitLeg> legs;
    std::span<const int> spine;
    std::span<const std::vector<int>> chains;   // per foot, the legs of more than two bones
    std::span<const JointLimit> limits;
};
// `stride`: model units of a cycle.
[[nodiscard]] GaitDrawn gait_of(const GaitRig& rig, std::span<const LegGait> legs, const StepCycle* cycle, float stride);
// Draws it: each foot is set `beside` its place in the clip and the body `ahead` of the character, level and in model units, the hips and
// the trunk move and the legs are solved again. `front` it faces: unit, level.
void draw_gait(PoseSpace& pose, const GaitRig& rig, const GaitDrawn& gait, std::span<const Vec3> beside = {}, Vec3 ahead = {}, Vec3 front = {0, 0, 1});

}  // namespace jage::animation

JAGE_SCHEMA_TRAITS_NAMED(jage::animation::GaitPart, "GaitPart");

JAGE_FP_STRICT_END
