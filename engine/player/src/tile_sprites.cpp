#include "jage/player/tiles.hpp"

#include <cstddef>

#include "jage/ecs/hierarchy.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/components.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"

namespace jage::player {

bool draw_tile_chunk(ecs::World& world, ecs::Entity root, const physics::TileLayer2D& layer, std::span<const physics::TileRule2D> cells, physics::TileStats& stats) {
    constexpr std::size_t side = physics::kTileSide;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (cells[i].sprite.id == 0) continue;
        const auto e = world.create<scene::Transform, renderer::SpriteRenderer>();
        if (!e.valid()) return false;
        auto& tr = *world.get<scene::Transform>(e);
        tr.position = {static_cast<float>(i % side) + 0.5f, static_cast<float>(i / side) + 0.5f, 0};
        if (cells[i].turn != 0) tr.rotation = physics::tile_turn_quat(cells[i].turn);
        auto& sprite = *world.get<renderer::SpriteRenderer>(e);
        sprite.sprite.id = cells[i].sprite.id;
        sprite.flip_x = (cells[i].turn & 4u) != 0;
        sprite.sorting_layer = layer.sorting_layer;
        sprite.order_in_layer = layer.order;
        if (!ecs::set_parent(world, e, root)) { ecs::destroy_subtree(world, e); return false; }
        ++stats.sprites;
    }
    return true;
}

bool draws_tile_sprites(const ecs::World& world) { return replication::role_of(world) != replication::NetRole::Server || presented_world() == &world; }

namespace {
const schema::Registration registered{[] { physics::set_tile_dresser(&draw_tile_chunk, &draws_tile_sprites); }};
}  // namespace
}  // namespace jage::player
