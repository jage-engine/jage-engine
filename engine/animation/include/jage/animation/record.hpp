#pragma once
#include <string>

#include "jage/animation/clip.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"

JAGE_FP_STRICT_BEGIN

// Recording what the pose stage shows as a clip (manual chapter 32, "Baking to a clip").
namespace jage::animation {

// Steps the world `rate` times a second for `seconds` and keys every bone the animator poses, modifiers included, at each step.
// `out` keeps its name, events, markers and settings; bones that stay at rest get no curves. The world has moved on afterwards.
[[nodiscard]] bool record_clip(ecs::World& world, ecs::Entity animator, float seconds, float rate, ClipSource& out, std::string& error);

}  // namespace jage::animation

JAGE_FP_STRICT_END
