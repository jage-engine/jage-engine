#pragma once
#include <string_view>

#include "jage/physics/physics.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::physics {

using RagdollAuthority = bool (*)(const ecs::World&, ecs::Entity);
void set_ragdoll_authority(RagdollAuthority fn) noexcept;
[[nodiscard]] bool has_ragdoll_authority(const ecs::World& world, ecs::Entity character) noexcept;
[[nodiscard]] bool apply_hit(ecs::World& world, ecs::Entity character, std::string_view bone, Vec3 point, Vec3 impulse);
// The step_angle of its PhysicalAnimation as its movement modifiers leave it: a lean beyond it is more than a step can catch.
[[nodiscard]] float step_angle_of(const ecs::World& world, ecs::Entity character) noexcept;
void drive_ragdolls(ecs::World& world, double dt);

}  // namespace jage::physics
JAGE_FP_STRICT_END
