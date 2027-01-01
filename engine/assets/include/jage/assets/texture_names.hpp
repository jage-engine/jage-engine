#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/assets/image.hpp"

// The output names of painting programs and what a file of that name holds: roles, texture sets and export read this one table (manual 10, "Names of maps").
namespace jage::assets {

enum class TextureMap : std::uint8_t { Color, Normal, Metallic, Roughness, Smoothness, Occlusion, Height, Emissive, Opacity, Packed, Extra, None };
[[nodiscard]] std::string_view texture_map_name(TextureMap map) noexcept;  // "color", "normal", ... "none"
[[nodiscard]] bool parse_texture_map(std::string_view name, TextureMap& out) noexcept;
// Where a normal map's green points: toward the upper edge of the picture, as JAGE reads it, or the lower.
enum class NormalGreen : std::uint8_t { Unknown, Up, Down };

using TextureChannels = std::array<TextureMap, 4>;
inline constexpr TextureChannels kNoChannels{TextureMap::None, TextureMap::None, TextureMap::None, TextureMap::None};
// JAGE's own mask: red metallic, green occlusion, blue height, alpha smoothness.
inline constexpr TextureChannels kMaskChannels{TextureMap::Metallic, TextureMap::Occlusion, TextureMap::Height, TextureMap::Smoothness};

struct TextureName {
    std::string_view ending;  // lowercase with its underscore; a later underscore also stands for a space, a hyphen
    TextureMap map = TextureMap::Color;
    TextureRole role = TextureRole::Color;
    TextureChannels channels = kNoChannels;  // what r, g, b and a of a packed map hold
    NormalGreen green = NormalGreen::Unknown;
    bool was_color = false;  // texture importer 10 took the ending for colour at first: its textures have a key of their own
};
[[nodiscard]] std::span<const TextureName> texture_names() noexcept;

struct TextureNameMatch {
    const TextureName* name = nullptr;  // null: no ending of the table
    std::string_view stem;              // the file name before the ending and the tile's number
    std::uint32_t tile = 0;             // the UV tile's number (1001 to 1999), 0 for none
    bool tile_last = false;             // the number stands behind the ending: crate_Normal.1001.png
    bool respelled = false;             // a space or a hyphen stands for an underscore: crate_Base Color.png
};
// The longest ending that fits a path's file name, small and capital letters alike.
[[nodiscard]] TextureNameMatch match_texture_name(std::string_view path) noexcept;
// Whether importer 10 took the name for colour before the table knew it.
[[nodiscard]] bool texture_name_was_color(std::string_view path) noexcept;

}  // namespace jage::assets
