#pragma once
#include <span>

#include "jage/ecs/ecs.hpp"
#include "jage/physics/tiles.hpp"

namespace jage::player {

// The sprites of a tile chunk below its root: the dresser of every process that links the player (manual 26, "Streaming a tile layer").
[[nodiscard]] bool draw_tile_chunk(ecs::World& world, ecs::Entity root, const physics::TileLayer2D& layer, std::span<const physics::TileRule2D> cells, physics::TileStats& stats);

// Whether a world's tile chunks get sprites: every world but a server's, and a server's while the player presents it.
[[nodiscard]] bool draws_tile_sprites(const ecs::World& world);

}  // namespace jage::player
