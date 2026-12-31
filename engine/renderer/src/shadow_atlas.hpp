// source: own, manual 15 "Shadow levels"

// The shadow atlas's side from the views' tile sizes, without packing them.
#pragma once
#include <cstdint>
#include <span>

#include "jage/renderer/renderer.hpp"

namespace jage::renderer::shadow_atlas {

// Whether the tiles fit the square, or just its top half when reserving the moving layer.
[[nodiscard]] bool fits(std::span<const ShadowView> views, std::uint32_t side, bool reserve_moving = false) noexcept;
// The smallest power of two from 256 that the views fit in, at most `cap`; `cap` when none does.
[[nodiscard]] std::uint32_t side(std::span<const ShadowView> views, std::uint32_t cap, bool reserve_moving) noexcept;

}  // namespace jage::renderer::shadow_atlas
