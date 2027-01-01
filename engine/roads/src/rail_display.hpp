#pragma once
#include "jage/roads/rail_render.hpp"

namespace jage::roads::detail {
struct RailDisplayStats {
    std::size_t cells = 0, builds = 0, car_builds = 0;
    bool pending = false;
    ecs::Entity distant{};
    std::uint64_t mesh = 0, version = 0;
};
renderer::ProceduralSource& rail_source(renderer::Renderer& renderer);
RailDisplayStats rail_stats(renderer::Renderer& renderer, std::uint64_t world);
void rail_view(ecs::World& world, std::uint64_t id, RailPoint eye, double seconds);
}  // namespace jage::roads::detail
