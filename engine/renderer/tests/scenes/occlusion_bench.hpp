// source: own, manual 15 "Measure the street"
#pragma once
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/renderer/renderer.hpp"

namespace jage::renderer::street {

inline constexpr std::uint32_t houses = 40, walls = 5 * houses, props = 150, most_props = 250, most_lists = 500;
// the props take `lists` materials by turns, and with them as many draws
void build(Renderer& renderer, ecs::World& world, bool above, std::uint32_t per_house, std::uint32_t lists = 1);
[[nodiscard]] int bench(std::span<const std::string_view> args);

}  // namespace jage::renderer::street
