#pragma once
#include <optional>

#include "jage/animation/components.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"

JAGE_FP_STRICT_BEGIN

// Interactions (manual chapter 32): a character's hand, foot, hips or head reaches for an entity's grip, holds it and lets go; its elbow or knee may bend towards a place.
namespace jage::animation {

// Starts one; false when the target has no InteractionTarget or the slot is busy and `interrupt` is off, which else lets the old one go.
bool start_interaction(ecs::World& w, ecs::Entity character, ecs::Entity target, std::optional<IkSlot> slot = {}, bool interrupt = false);
// Lets a slot go; false when it holds nothing.
bool stop_interaction(ecs::World& w, ecs::Entity character, IkSlot slot);
bool pause_interaction(ecs::World& w, ecs::Entity character, IkSlot slot, bool paused);
// The fixed step of a character's interactions, their events into its AnimationEvents (animation.tick runs it).
void step_interactions(ecs::World& w, ecs::Entity character, double dt);

}  // namespace jage::animation

JAGE_FP_STRICT_END
