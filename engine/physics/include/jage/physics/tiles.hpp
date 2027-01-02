#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::scene { class Document; }

// Tile layers (manual 26, "Streaming a tile layer"): tileset assets, 16x16 blocks, rules, chunks and merged XY bodies.
namespace jage::physics {

constexpr int kTileSide = 16;
constexpr std::uint16_t kMaxTileId = 8191;
inline constexpr const char* kTileSetFormat = "jage-tileset";
inline constexpr std::int64_t kTileSetVersion = 1;

struct TileSpriteTag { static constexpr std::string_view name = "sprite"; };  // the renderer's sprite asset tag
struct TileSetAssetTag { static constexpr std::string_view name = "tileset"; };  // a *.tileset.json asset

// Packed 16-bit cell: low 13 bits = tile id (0 empty, 1..8191), high 3 bits = dihedral turn (0..7).
using TileBlockCells = std::array<std::uint16_t, kTileSide * kTileSide>;
static_assert(sizeof(TileBlockCells) == 512, "a 16x16 tile block is 512 bytes in memory");

[[nodiscard]] constexpr std::uint16_t pack_tile_cell(std::uint16_t id, std::uint8_t turn = 0) noexcept {
    if (id == 0 || id > kMaxTileId) return 0;
    return static_cast<std::uint16_t>((id & 0x1FFFu) | ((static_cast<std::uint16_t>(turn) & 7u) << 13));
}
[[nodiscard]] constexpr std::uint16_t tile_cell_id(std::uint16_t cell) noexcept { return static_cast<std::uint16_t>(cell & 0x1FFFu); }
[[nodiscard]] constexpr std::uint8_t tile_cell_turn(std::uint16_t cell) noexcept { return static_cast<std::uint8_t>((cell >> 13) & 7u); }

// Dihedral group D4 on cell local XY: bit 2 = mirror X before rotation, bits 0..1 = CCW 90-degree steps.
[[nodiscard]] constexpr std::uint8_t tile_turn_rotate_ccw(std::uint8_t turn) noexcept {
    return static_cast<std::uint8_t>((turn & 4u) | (((turn & 3u) + 1u) & 3u));
}
[[nodiscard]] constexpr std::uint8_t tile_turn_rotate_cw(std::uint8_t turn) noexcept {
    return static_cast<std::uint8_t>((turn & 4u) | (((turn & 3u) + 3u) & 3u));
}
[[nodiscard]] constexpr std::uint8_t tile_turn_mirror_x(std::uint8_t turn) noexcept {
    // Post-multiply by F_x: F_x * R_r * F_x^f = R_{-r} * F_x^{f^1}.
    const std::uint8_t r = static_cast<std::uint8_t>((4u - (turn & 3u)) & 3u);
    return static_cast<std::uint8_t>(((turn & 4u) ^ 4u) | r);
}
[[nodiscard]] constexpr std::uint8_t tile_turn_mirror_y(std::uint8_t turn) noexcept {
    // F_y = R_2 * F_x.
    const std::uint8_t m = tile_turn_mirror_x(turn);
    return static_cast<std::uint8_t>((m & 4u) | (((m & 3u) + 2u) & 3u));
}
[[nodiscard]] constexpr std::uint8_t tile_turn_compose(std::uint8_t outer, std::uint8_t inner) noexcept {
    const std::uint8_t ro = static_cast<std::uint8_t>(outer & 3u), fo = static_cast<std::uint8_t>((outer >> 2) & 1u);
    const std::uint8_t ri = static_cast<std::uint8_t>(inner & 3u), fi = static_cast<std::uint8_t>((inner >> 2) & 1u);
    const std::uint8_t r = fo ? static_cast<std::uint8_t>((ro + 4u - ri) & 3u) : static_cast<std::uint8_t>((ro + ri) & 3u);
    return static_cast<std::uint8_t>(((fo ^ fi) << 2) | r);
}
[[nodiscard]] constexpr schema::Vec2 tile_turn_point(std::uint8_t turn, float x, float y) noexcept {
    if ((turn & 4u) != 0) x = -x;
    switch (turn & 3u) {
        case 1: return {-y, x};
        case 2: return {-x, -y};
        case 3: return {y, -x};
        default: return {x, y};
    }
}
[[nodiscard]] constexpr schema::Quat tile_turn_quat(std::uint8_t turn) noexcept {
    constexpr float kHalf = 0.7071067811865475244f;
    switch (turn & 3u) {
        case 1: return {0.0f, 0.0f, kHalf, kHalf};
        case 2: return {0.0f, 0.0f, 1.0f, 0.0f};
        case 3: return {0.0f, 0.0f, -kHalf, kHalf};
        default: return {0.0f, 0.0f, 0.0f, 1.0f};
    }
}

// 16-row line-mergeable block encoding: 16 space-separated tokens per row ("." empty, "<id>" or "<id>:<turn>").
[[nodiscard]] std::string encode_tile_row(std::span<const std::uint16_t, kTileSide> row);
[[nodiscard]] bool decode_tile_row(std::string_view text, std::span<std::uint16_t, kTileSide> out, std::string& error);
[[nodiscard]] bool decode_tile_rows(std::span<const schema::StringId> rows, TileBlockCells& out, std::string& error);

enum class TileShapeKind : std::uint8_t { Full = 0, None = 1, Box = 2, Polygon = 3 };

struct TileShape {
    TileShapeKind kind = TileShapeKind::Full;
    std::string preset;  // "full", "none", "half_bottom", "half_top", "half_left", "half_right", "quarter_bl", "slope_bl", "slope_br", or empty for custom
    float rect[4] = {-0.5f, -0.5f, 0.5f, 0.5f};  // Box: [min_x, min_y, max_x, max_y] in [-0.5, 0.5]^2
    std::array<schema::Vec2, 8> points{};        // Polygon: 3..8 convex vertices in [-0.5, 0.5]^2
    std::uint8_t point_count = 0;
};

struct TileDef {
    std::uint16_t id = 0;
    std::string name;
    std::uint64_t sprite = 0;
    std::uint64_t prefab = 0;
    std::string prefab_path;
    std::shared_ptr<const scene::Document> prefab_doc;
    std::uint64_t prefab_preview_sprite = 0;
    std::uint64_t prefab_hash = 0;
    std::string prefab_error;
    bool solid = false;
    TileShape shape{};
    std::int32_t order = 0;
};

struct TileStamp {
    std::string name;
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint16_t> cells;  // row 0 = bottom, left to right
};

struct TileSetData {
    std::string name;
    std::uint32_t columns = 8;
    std::vector<TileDef> tiles;
    std::vector<TileStamp> stamps;
    std::uint64_t content_hash = 0;
    [[nodiscard]] const TileDef* find(std::uint16_t id) const noexcept;
};

[[nodiscard]] bool parse_tile_shape(std::string_view preset, TileShape& out) noexcept;
[[nodiscard]] bool parse_tileset(std::string_view text, TileSetData& out, std::string& error);
[[nodiscard]] std::string write_tileset_json(const TileSetData& data);

// Bound tilesets: id 0 is none; a re-bind bumps tileset_revision() so TileStreamer refreshes chunks.
void bind_tileset(std::uint64_t asset_id, std::shared_ptr<const TileSetData> data);
void unbind_tileset(std::uint64_t asset_id);
void clear_bound_tilesets();
void set_tileset_binder(std::function<bool(std::uint64_t asset_id)> binder);
[[nodiscard]] bool tileset_bound(std::uint64_t asset_id);
[[nodiscard]] std::shared_ptr<const TileSetData> tileset_data(std::uint64_t asset_id);
[[nodiscard]] std::uint64_t tileset_revision() noexcept;

struct TileLayer2D {
    schema::EntityRef focus{};
    schema::EntityRef tileset{};                   // legacy shared TileRule2D entity; empty uses this entity
    schema::AssetRef<TileSetAssetTag> tile_set{};  // *.tileset.json asset; empty uses TileRule2D children on tileset or this entity
    schema::Vec2 origin{}, center{};              // in the scene's authored frame
    float cell_size = 1, depth = 0;
    std::uint32_t radius = 1, sorting_layer = 0;
    std::int16_t order = 0;
};
struct TileChunk2D {
    std::int32_t x = 0, y = 0;
    schema::StringId cells{};                     // legacy 256-char string; empty when rows is used
    schema::Buffer<schema::StringId, kTileSide> rows{};  // 16 lines of 16 space-separated entries (bottom to top)
};
struct TileRule2D {
    schema::StringId symbol{};
    std::uint16_t mask = 256;
    schema::AssetRef<TileSpriteTag> sprite{};
    schema::EntityRef prefab{};
    bool solid = false;
    std::uint8_t turn = 0;                        // 0..7 dihedral turn passed to the tile dresser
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
    std::uint32_t sources = 0, resident = 0, loaded = 0, unloaded = 0, pending = 0;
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
