#pragma once

#include "jage/core/fp_strict.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/water/water.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::water {

// Current scene coordinates into the wave phase frame (manual 37, "The wave phase frame"); false for an origin without a frame.
[[nodiscard]] bool surface_phase_frame(ecs::World& world, core::geo::Mat3d& rotation, core::Vec3d& height, core::Vec3d& offset);

[[nodiscard]] bool wake_flow(ecs::World& world, const OceanBinding& ocean, schema::Vec3 point, ecs::Entity own, schema::Vec2& current);

[[nodiscard]] std::vector<WakeTrack> picture_wakes(const ecs::World& world, double behind);

// sample_surface with the lakes that reach `under` metres below their floor.
[[nodiscard]] bool sample_surface_in(ecs::World& world, const OceanBinding& ocean, schema::Vec3 point, double seconds, float under, SurfaceSample& out);

// The index of a world's dry volumes goes with the world.
[[nodiscard]] std::uint64_t dry_field_revision() noexcept;
void release_dry_volumes(const ecs::World& world);

}  // namespace jage::water

JAGE_FP_STRICT_END
