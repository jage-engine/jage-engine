#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/modifiers.hpp"

JAGE_FP_STRICT_BEGIN

// The avatar's twist bones after the solvers (manual chapter 32, "Twist bones after a solver").
namespace jage::animation {

// A limb from one slot's bone to the next slot's, with the twist bones on it: below its bone, beside it or on the way to the next slot.
struct TwistLimb {
    struct Share {
        int bone = -1;
        float child = 0, undo = 0;  // of the roll the next slot's bone and the limb's own bone took on
        bool beside = false;        // under the limb bone's parent
        bool held = false;          // keeps its place on the limb: the first bone beside it, or what an in-line twist bone carries on to the next slot
    };
    int bone = -1, next = -1;
    std::vector<int> way;       // the bones below `bone` down to `next`
    Vec3 axis{0, 1, 0};         // along the limb, in its bone's frame
    Quat rest{};                // the next slot's bone at rest, in the limb bone's frame
    std::vector<Share> shares;  // parent first
    std::vector<int> carried;   // the shares' bones and every bone below them, parent first
    struct Turn { float angle = 0, rounds = 0; } next_turn, own_turn;  // since the clip: radians the short way, and the rounds carried on
    std::vector<Bone> places;           // scratch
};

// The twist entries of an avatar on `rig`, by the names of their bones; one that does not lie on its limb is left out.
[[nodiscard]] std::vector<TwistLimb> bind_twists(const Avatar& avatar, const Skeleton& rig);
// Gives the twist bones of every limb the solvers turned since `before` (a local pose) their shares of the new roll, `seconds` after the
// last time; returns how many limbs that were.
std::size_t follow_twists(PoseSpace& p, const Pose& before, std::span<TwistLimb> limbs, float seconds);

}  // namespace jage::animation

JAGE_FP_STRICT_END
