#pragma once
#include "jage/physics/physics.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::physics {

enum class Shape2D : std::uint8_t { Box, Circle, Capsule };

[[nodiscard]] Collider collider_2d(Shape2D kind, schema::Vec2 size, schema::Vec2 center = {});
[[nodiscard]] bool raycast_2d(ecs::World& world, schema::Vec2 origin, schema::Vec2 direction, float distance, Hit& hit, QueryFilter filter = {});
[[nodiscard]] bool sweep_2d(ecs::World& world, Shape2D kind, schema::Vec2 size, schema::Vec2 origin, schema::Vec2 direction, float distance, Hit& hit, QueryFilter filter = {});
[[nodiscard]] std::vector<Hit> overlap_2d(ecs::World& world, Shape2D kind, schema::Vec2 size, schema::Vec2 center, QueryFilter filter = {});

struct PlatformReport {
    std::uint64_t hash = 0, job_steps = 0;
    float peak = 0, climb = 0;
    bool landed = false, dropped = false, slope = false, tile = false, constrained = true;
    [[nodiscard]] bool passed() const { return landed && dropped && slope && tile && constrained; }
};
[[nodiscard]] PlatformReport run_platform_scene(std::uint32_t parallel_bodies);

}  // namespace jage::physics
JAGE_FP_STRICT_END
