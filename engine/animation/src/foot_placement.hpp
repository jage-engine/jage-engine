#pragma once

#include "jage/animation/modifiers.hpp"

namespace jage::animation::detail {

struct FootSupport {
    Bone at{};
    std::uint64_t body = 0;
    bool sampled = false;
};

struct FootLocks {
    std::span<FootLockState> states;
    std::span<const float> contacts;
    FootLockSettings settings;
    float dt = 0;
    std::span<FootSupport> supports{};
    const std::uint64_t* last_hit = nullptr;
};

std::uint32_t place_feet(PoseSpace& p, int hips, std::span<const int> feet, const Bone& to_world, const GroundProbe& probe,
                         const FootSettings& settings, std::uint32_t budget, std::span<const float> heights, const FootLocks& locks,
                         std::span<float> support = {}, const GroundRig& rig = {});

}  // namespace jage::animation::detail
