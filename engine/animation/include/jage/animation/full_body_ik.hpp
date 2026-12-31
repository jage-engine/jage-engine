#pragma once
#include <array>
#include <bitset>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/modifiers.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::animation {

struct FullBodyRig {
    enum Joint : std::size_t {
        LeftHand, RightHand, LeftFoot, RightFoot, Hips, Head, Spine, Chest, UpperChest, Neck,
        LeftShoulder, RightShoulder, LeftUpperArm, RightUpperArm, LeftLowerArm, RightLowerArm,
        LeftUpperLeg, RightUpperLeg, LeftLowerLeg, RightLowerLeg, Count
    };
    using JointMask = std::bitset<Count>;
    struct Link { std::size_t bone; std::uint32_t ancestors; };
    std::array<int, Count> bones;
    std::vector<Link> chain;
    Vec3 forward{0,0,1};
    explicit FullBodyRig(const Skeleton& rig, const Avatar* avatar = nullptr);
};

struct IkTarget {
    Bone model;
    float position_weight = 0, rotation_weight = 0;
    bool on_other_hand = false;
    Bone offset{};
};
using IkTargets = std::array<IkTarget, 10>;

// What a limb with a bend goal keeps between solves: a goal that crosses the limb's line swings its joint round over some frames.
struct BendMemory {
    // side: the bend in the upper bone's frame; held: the turn within the joint's limit; rounds: what a stiff tip went on beyond it;
    // tip, asked: its turn from the rest pose with and without its limit; cut: the limit held it, or it was on its way to the other end
    struct Limb { Vec3 line, aim, side; float turn = 0, held = 0, rounds = 0; Quat tip, asked; bool live = false, cut = false; };
    std::array<Limb, 4> limbs{};
    float seconds = 0;   // since the last solve
};

// Model-space goals by IkSlot. Without left/right contact weights the feet hold their animated positions.
void full_body_ik(PoseSpace& pose, const FullBodyRig& rig, const FullBodyIk& settings, const IkTargets& targets,
                  std::span<const float> contacts = {}, FullBodyRig::JointMask simulated = {}, BendMemory* memory = nullptr);

}  // namespace jage::animation

JAGE_FP_STRICT_END
