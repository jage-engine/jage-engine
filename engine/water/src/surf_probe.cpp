// The shore surf in WaterSampler over a beach of static bodies, in every profile: the dedicated server's case.
#include <algorithm>
#include <cmath>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/water/water.hpp"

namespace jage::water {
namespace {
// how far the sampled surface moves over a period at `x`, a metre up the beach for every ten
float moves(ecs::World& world, float x) {
    float low = 1e9f, high = -1e9f;
    for (int k = 0; k < 32; ++k) {
        set_surface_time(world, 0.25 * k);
        SurfaceSample s;
        if (!sample_water(world, {x, 0, 3}, 600, 60, s)) return -1;
        low = std::min(low, s.height);
        high = std::max(high, s.height);
    }
    return high - low;
}

bool probe_shore_surf() {
    const auto fail = [](const std::string& why) { core::emit(core::Severity::Error, "water", "the shore surf in the sampler: " + why); return false; };
    physics::link_physics_components();
    link_water_components();
    ecs::World world;
    const float half = 0.5f * std::atan(0.1f);
    const ecs::Entity beach = world.create<scene::Transform, physics::Collider>();
    world.get<scene::Transform>(beach)->position = {0.5f * std::sin(2 * half), -0.5f * std::cos(2 * half), 0};
    world.get<scene::Transform>(beach)->rotation = {0, 0, std::sin(half), std::cos(half)};
    world.get<physics::Collider>(beach)->shape = physics::ShapeKind::Box;
    world.get<physics::Collider>(beach)->size = {120, 1, 200};
    physics::sync(world);
    const ecs::Entity lake = world.create<scene::Transform, Water>();
    world.get<scene::Transform>(lake)->position = {0, -1, 0};
    world.get<Water>(lake)->size = {200, 2, 200};
    const float still = moves(world, -8);
    world.get<Water>(lake)->surf_height = 1;
    const float sea = moves(world, -8), sand = moves(world, 3), hill = moves(world, 30);
    physics::release(world);
    if (still != 0) return fail("a lake without surf moves");
    if (!(sea > 0.4f) || !(sand > 0.1f)) return fail("no wave in the band or no sheet on the sand");
    if (hill != 0) return fail("a wave past the swash's reach");
    return true;
}
}  // namespace
}  // namespace jage::water

JAGE_TEST_SCENE_PROBE("shore_surf", "water", &jage::water::probe_shore_surf);
