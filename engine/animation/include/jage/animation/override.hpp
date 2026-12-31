#pragma once
#include <cstdint>
#include <span>

#include "jage/ecs/ecs.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::animation {

struct Clip;
[[nodiscard]] bool copy_clip(std::uint64_t id, Clip& clip);
// A take of one world's pose overrides alone: it hides the clip of the same id there and goes with the world.
void bind_pose_clip(ecs::World& world, std::uint64_t id, Clip clip);

struct PoseClip {
    std::uint64_t clip = 0;
    float seconds = 0, weight = 1;
    bool mirror = false;
    bool presented_root = false;
    bool world_root = false;  // the world has moved the figure by the take's root motion already
};

// Whether a mirrored clip can pose `root`: its Animator's avatar pairs left and right bones of its rig.
[[nodiscard]] bool can_mirror(ecs::World& world, ecs::Entity root);
// One presentation only. The graph and its events stay on their simulation clock; a mirrored clip needs can_mirror.
[[nodiscard]] bool set_pose_override(ecs::World& world, ecs::Entity root, std::span<const PoseClip> clips, float weight = 1);

}  // namespace jage::animation
JAGE_FP_STRICT_END
