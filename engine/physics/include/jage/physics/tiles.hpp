#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "jage/ecs/ecs.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Tile layers (manual 26, "Streaming a tile layer"): rules, chunks around the focuses and their merged XY bodies, for server and client.
namespace jage::physics {

constexpr int kTileSide = 16;
struct TileSpriteTag { static constexpr std::string_view name = "sprite"; };  // the renderer's sprite asset tag

struct TileLayer2D {
    schema::EntityRef focus{}, tileset{};
    schema::Vec2 origin{}, center{};  // in the scene's authored frame
    float cell_size = 1, depth = 0;
    std::uint32_t radius = 1, sorting_layer = 0;
    std::int16_t order = 0;
};
struct TileChunk2D {
    std::int32_t x = 0, y = 0;
    schema::StringId cells{};
};
struct TileRule2D {
    schema::StringId symbol{};
    std::uint16_t mask = 256;
    schema::AssetRef<TileSpriteTag> sprite{};
    schema::EntityRef prefab{};
    bool solid = false;
};
// An entity tile layers stream around beside their own focus: one per player of a host.
struct TileFocus2D {
    schema::EntityRef layer{};
};
struct TileResident2D {
    schema::EntityRef layer{};
    std::int32_t x = 0, y = 0;
    std::uint64_t signature = 0;
};
struct TileStats {
    std::uint32_t sources = 0, resident = 0, loaded = 0, unloaded = 0;
    std::uint32_t sprites = 0, boxes = 0, instances = 0;
    std::uint32_t planned = 0, blocks = 0;  // layers whose window or content changed, blocks whose cells were read for it
    std::uint32_t templates = 0;            // prefab templates whose values were read
    std::uint64_t hash = 0;
};

struct TileViewRect {
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
};
// Resolves the sprite asset id to show in Edit Mode for a tile rule that places a prefab without its own sprite.
using TilePrefabSprite = std::uint64_t (*)(const ecs::World& world, ecs::Entity prefab);

// The tile layers of one world, kept from step to step: a block is planned again only when its rules, a template or a page beside it changed.
class TileStreamer {
public:
    explicit TileStreamer(ecs::World& world);
    ~TileStreamer();
    TileStreamer(const TileStreamer&) = delete;
    TileStreamer& operator=(const TileStreamer&) = delete;

    [[nodiscard]] bool wanted();  // the world holds a tile layer or a chunk of one
    // False with the first error: a layer without rules or a focus keeps the chunks it has, a page or focus that does not read is left out, the rest streams on.
    [[nodiscard]] bool update(TileStats& stats, std::string& error);
    // Streams only visible sprites around `view` for Edit Mode: runs the registered tile dresser without bodies, scripts or prefab instances.
    [[nodiscard]] bool update_view(const TileViewRect& view, TileStats& stats, std::string& error, TilePrefabSprite prefab_sprite = nullptr);
    // Destroys all edit-mode residents previously streamed by update_view.
    void clear_view(TileStats& stats);

private:
    struct State;
    std::unique_ptr<State> state_;
};

// One update that keeps nothing: every layer is planned.
[[nodiscard]] bool stream_tiles(ecs::World& world, TileStats& stats, std::string& error);
[[nodiscard]] std::uint8_t tile_mask(const char (&cells)[9]) noexcept;

// What a client adds below a chunk's root, 256 cells from bottom left with an empty rule for an empty cell; false: the chunk is taken back.
using TileDresser = bool (*)(ecs::World& world, ecs::Entity root, const TileLayer2D& layer, std::span<const TileRule2D> cells, TileStats& stats);
using TileDrawn = bool (*)(const ecs::World& world);  // whether anybody draws the world; another answer builds its chunks anew
// A null dresser, as on a dedicated server, or a world nobody draws: collision and prefabs alone. A null `drawn` means every world.
void set_tile_dresser(TileDresser dresser, TileDrawn drawn = nullptr) noexcept;

}  // namespace jage::physics

JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TileLayer2D, "TileLayer2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TileChunk2D, "TileChunk2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TileRule2D, "TileRule2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TileFocus2D, "TileFocus2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::physics::TileResident2D, "TileResident2D");

JAGE_FP_STRICT_END
