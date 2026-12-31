#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/sha256.hpp"

JAGE_FP_STRICT_BEGIN

// The sprite table of a built client (manual 46, "Builds"; manual 28, "Sprite atlases"): per atlas its blob's key, per sprite its
// place in its page, so a built player binds a sprite without its member's source.
namespace jage::assets {

inline constexpr std::string_view kSpriteBuildTablePath = "cache/sprites/atlases.json";
// A mobile client's sprite table per texture format (manual 28, "Texture packs"): the first listed format's at kSpriteBuildTablePath,
// another's at cache/sprites/atlases-<format>.json.
[[nodiscard]] std::string sprite_format_table_path(const TexturePacks& packs, std::string_view format);
// The sprite table that goes with a texture table: derived.json's is kSpriteBuildTablePath, derived-<format>.json's atlases-<format>.json.
[[nodiscard]] std::string sprite_table_of_texture_table(std::string_view texture_table);
inline constexpr std::int64_t kSpriteBuildTableFormat = 1;
inline constexpr std::size_t kMaxSpriteBuildAtlases = 65536;
inline constexpr std::size_t kMaxSpriteBuildSprites = std::size_t{1} << 20;

struct SpriteBuildAtlas {
    AssetId id;                       // the atlas document's id
    std::string path;                 // below assets/, ending in .spriteatlas.json
    std::uint32_t layer_size = 0;     // a power of two up to 8192
    std::uint32_t layer_count = 0;    // 1 to 256
    core::Sha256 key;                 // the JAGESPA1 blob's derivation key
};
struct SpriteBuildSprite {
    AssetId id, atlas, texture;       // atlas 0: a loose sprite, drawn from its texture's derivation
    bool single = false;              // the only sprite of a Single texture: the texture's id binds it too
    std::uint16_t layer = 0;
    std::uint16_t x = 0, y = 0, width = 0, height = 0;  // the trimmed rect in page texels, origin top-left
    std::uint16_t trim_x = 0, trim_y = 0, untrimmed_width = 0, untrimmed_height = 0;
    std::uint16_t page_width = 0, page_height = 0;
    std::uint16_t border[4] = {0, 0, 0, 0};             // left, bottom, right, top
    Vec2 pivot{0.5f, 0.5f};
    float pixels_per_unit = 100;
    core::Sha256 texture_key;         // a loose sprite's texture derivation; zero: the profile has no block format, the source ships
    bool has_texture_key = false;
};
struct SpriteBuildTable {
    std::string profile;
    std::vector<SpriteBuildAtlas> atlases;    // ascending id
    std::vector<SpriteBuildSprite> sprites;   // ascending id
    std::vector<std::pair<std::uint64_t, std::uint32_t>> singles;  // a Single texture's id and its sprite's row, ascending; the reader fills it
    [[nodiscard]] const SpriteBuildAtlas* atlas(AssetId id) const noexcept;
    // A sprite by its id, or a Single texture's own id through `singles`; nullptr when the table has neither.
    [[nodiscard]] const SpriteBuildSprite* sprite(AssetId id) const noexcept;
};
// Every member in a fixed order, numbers as the parser reads them back: the same table writes the same bytes.
[[nodiscard]] std::string sprite_build_table_json(const SpriteBuildTable& table);
// Refuses bad formats, profiles, id orders, paths, keys, layers, rects, trims, borders, atlases, values and counts, two Single rows
// of one texture and a Single texture id that is another sprite's (manual 46, "The sprite table").
[[nodiscard]] bool parse_sprite_build_table(std::string_view text, SpriteBuildTable& out, std::string& error);

enum class SpriteBuildTableState : std::uint8_t { Absent, Read, Refused };
struct SpriteBuildTableView {
    SpriteBuildTableState state = SpriteBuildTableState::Absent;
    std::shared_ptr<const SpriteBuildTable> table;
    std::string error;
};
// A built client's table with its sealed parts, read once per mounted content tree and revision: the one of the active texture table (set_active_texture_table); Absent
// for a project folder that is no mount (jage play, the editor).
[[nodiscard]] SpriteBuildTableView project_sprite_table(std::string_view project_root);

}  // namespace jage::assets

JAGE_FP_STRICT_END
