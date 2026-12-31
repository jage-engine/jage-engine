#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/animation/modifiers.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Chain solvers and rotation limits (manual chapter 32). A chain is every bone from its root down to its tip, root first.
namespace jage::animation {

// The local rotation inside the limit nearest to `local`, twist and lean each clamped.
[[nodiscard]] Quat limited(const JointLimit& limit, Quat rest, Quat local) noexcept;

struct ChainGoal {
    Vec3 position{};                 // model space
    Quat rotation{};                 // the tip's, by rotation_weight
    float weight = 1, rotation_weight = 0;
    Vec3 pole{};                     // model space: the side a straight chain bends to, or where an aim turns its up axis; zero: none
    std::uint32_t passes = 16;
    float tolerance = 0.0002f;       // metres, or radians for an aim
};
struct ChainResult { std::uint32_t passes = 0; float error = 0; };  // metres or radians left at full weight

// The bones from `root` to `tip`; empty when the tip is not below the root.
void chain_bones(const Skeleton& s, int root, int tip, std::vector<int>& out);
// Position solvers. They start from the animated pose, hold the limits in every pass and blend the result in by the weight.
ChainResult fabrik_ik(PoseSpace& p, std::span<const int> chain, const ChainGoal& goal, std::span<const JointLimit> limits = {});
ChainResult ccd_ik(PoseSpace& p, std::span<const int> chain, const ChainGoal& goal, std::span<const JointLimit> limits = {});
// Turns the chain, each bone an equal share, until `axis` of the tip points at the goal's position and `up_axis` leans to the pole.
ChainResult aim_ik(PoseSpace& p, std::span<const int> chain, Vec3 axis, Vec3 up_axis, const ChainGoal& goal, std::span<const JointLimit> limits = {});
// two_bone_ik; where a limit holds one of its three bones, ccd_ik goes on from the closed form inside the limits.
ChainResult limb_ik(PoseSpace& p, int tip, const ChainGoal& goal, std::span<const JointLimit> limits = {});

}  // namespace jage::animation

JAGE_FP_STRICT_END
