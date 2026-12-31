#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// Sprite sub-assets of a texture in sprite mode (manual 46, "Sprite sub-assets").
namespace jage::assets {

inline constexpr std::uint32_t kSpriteTableVersion = 1;
inline constexpr std::size_t kMaxSpriteName = 64;
inline constexpr std::size_t kMaxSprites = 65536;  // sprites of one texture
inline constexpr float kMaxPivot = 1000.0f;        // a pivot's coordinates lie within -kMaxPivot..kMaxPivot
inline constexpr float kMinPixelsPerUnit = 0.01f, kMaxPixelsPerUnit = 10000.0f;
enum class SpriteMode : std::uint8_t { None, Single, Multiple };
struct SpriteRect {
    std::uint32_t x = 0, y = 0, width = 0, height = 0;  // source texels, origin bottom-left
    bool operator==(const SpriteRect&) const = default;
};
struct SpriteDef {
    std::string name;
    SpriteRect rect;
    Vec2 pivot{0.5f, 0.5f};
    std::uint16_t border[4] = {0, 0, 0, 0};  // left, bottom, right, top
};
struct SpriteImport { SpriteMode mode = SpriteMode::None; float pixels_per_unit = 100; std::vector<SpriteDef> sprites; };

[[nodiscard]] std::string_view sprite_mode_name(SpriteMode mode) noexcept;  // "none", "single", "multiple"
// The mode the import settings name; None for no settings, no key or a value that is no mode.
[[nodiscard]] SpriteMode sprite_mode_of(const core::json::Value* settings) noexcept;
// The settings a texture imports under: a sprite-mode texture's defaults filled in (no mips, clamp, the colour role, compression
// none under point filtering), any other texture's as they are; a reader of a texture's import settings takes these.
[[nodiscard]] core::json::Value texture_effective_settings(const core::json::Value* settings);
// Whether a sprite may be cut from the file: a texture's, no .hdr or .exr.
[[nodiscard]] bool sprite_picture(std::string_view path);
// The import settings a new picture starts with, settings.sprites.new_pictures of a project's settings (manual 46, "New pictures");
// null without them, and with `error` when they do not read.
[[nodiscard]] core::json::Value new_picture_settings(const core::json::Value& project_settings, std::string& error);
// Whether a new file takes them: a sprite's picture whose name fits a sprite and says no other role than colour.
[[nodiscard]] bool takes_new_picture_settings(std::string_view path);
// Sprite part of the texture import key version, zero outside sprite mode.
[[nodiscard]] std::uint32_t sprite_key_version(const core::json::Value* settings) noexcept;
// "sprite:<name>", the sub-asset a sprite is.
[[nodiscard]] std::string sprite_subasset_name(std::string_view name);
// 1 to kMaxSpriteName bytes without '#', '/', '\', ':' or control characters.
[[nodiscard]] bool sprite_name_ok(std::string_view name) noexcept;
// The manifest keys of a `width` x `height` texture; a Single sprite is named `stem`. False with `error` naming the key.
[[nodiscard]] bool parse_sprite_import(const core::json::Value& settings, std::uint32_t width, std::uint32_t height, SpriteImport& out, std::string& error, std::string_view stem = "sprite");
// The table into an import's metadata under "sprites".
void write_sprite_import(const SpriteImport& in, core::json::Object& metadata);
// The table an import wrote; false with `error` when it is absent or malformed.
[[nodiscard]] bool read_sprite_table(const core::json::Value& metadata, SpriteImport& out, std::string& error);

struct SpriteInfo { AssetId id, texture; SpriteDef def; float pixels_per_unit = 100; std::uint32_t texture_width = 0, texture_height = 0; };
// A sprite by its sub-asset id (an alias resolves) or a Single texture by its own id.
[[nodiscard]] bool read_sprite(const Database& db, AssetId sprite, SpriteInfo& out);
// The sprite a UI source names after "sprite:" (manual 13, "Sprite images"): <path>#<name>, a Single texture's <path>, or a sprite's
// 16-digit id; the path is looked up whole first. An id read_sprite takes, else none.
[[nodiscard]] AssetId find_sprite(const Database& db, std::string_view spec);

// The grid of sprite.slice: cells, offset and spacing in texels from the top-left corner.
struct SpriteGrid {
    std::uint32_t cell_width = 0, cell_height = 0, offset_x = 0, offset_y = 0, spacing_x = 0, spacing_y = 0;
    Vec2 pivot{0.5f, 0.5f};
    bool skip_empty = true;  // a cell whose texels all have alpha 0 is left out
};
// The cells of `image` named <stem>_<n> in row order, top-left first; false with `error` when no cell fits or the grid has over kMaxSprites cells.
[[nodiscard]] bool slice_sprite_grid(const Image& image, std::string_view stem, const SpriteGrid& grid, std::vector<SpriteDef>& out, std::string& error);

struct SpriteAlpha {
    std::uint8_t threshold = 1;  // inclusive in 1..255
    bool diagonals = true;
    Vec2 pivot{0.5f, 0.5f};
};
// Tight bounds per connected region, ordered by the first foreground texel in top-down row order.
[[nodiscard]] bool slice_sprite_alpha(const Image& image, std::string_view stem, const SpriteAlpha& options, std::vector<SpriteDef>& out, std::string& error);

// The settings of a Multiple table of `sprites` written into a manifest entry's settings; other keys stay.
void write_sprite_settings(SpriteMode mode, const std::vector<SpriteDef>& sprites, core::json::Value& settings);
// The entry `from` of a Multiple table in manifest settings renamed `to`; false with `error` for a missing, taken or invalid name.
[[nodiscard]] bool rename_sprite_in_settings(core::json::Value& settings, std::string_view from, std::string_view to, std::string& error);

}  // namespace jage::assets

JAGE_FP_STRICT_END
