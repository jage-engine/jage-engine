#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Sprite atlases: the .spriteatlas.json document, the packer and its JAGESPA1 blob (manual 46, "Sprite atlases").
namespace jage::assets {

inline constexpr std::uint32_t kSpriteAtlasFormat = 1;       // the blob's format version
inline constexpr std::uint32_t kSpriteAtlasPackerVersion = 1;  // bump when the packed bytes change
inline constexpr std::uint32_t kMaxSpriteAtlasLayers = 256;   // the GL ES 3.0 minimum of array layers
inline constexpr std::uint32_t kSpriteAtlasDesktopCap = 8192;
inline constexpr std::string_view kSpriteAtlasSuffix = ".spriteatlas.json";

struct SpriteAtlasDocument {
    std::vector<std::string> include, exclude;  // paths below assets/: a texture file or a folder
    std::uint32_t max_page_size = 2048;          // 256 to 8192, a power of two
    std::uint32_t padding = 2;                   // 0 to 16
    std::uint32_t extrude = 1;                   // 0 to padding / 2
    bool trim = true;
    bool mipmaps = false;
    std::uint32_t mip_levels = 4;                // 1 to 8, with mipmaps
    std::vector<std::pair<std::string, std::uint32_t>> scale_shift;  // profile and k of its scale 1 / 2^k, sorted by profile
    bool has_filter = false;
    TextureFilter filter = TextureFilter::Bilinear;
    bool has_compression = false;
    TextureCompression compression = TextureCompression::Normal;
    [[nodiscard]] std::uint32_t shift_for(std::string_view profile) const noexcept;
};
// The document; false with `error` naming the key.
[[nodiscard]] bool parse_sprite_atlas(std::string_view text, SpriteAtlasDocument& out, std::string& error);
// Every key written, in a fixed order: what parse_sprite_atlas reads back the same.
[[nodiscard]] std::string sprite_atlas_json(const SpriteAtlasDocument& doc);
[[nodiscard]] bool is_sprite_atlas_path(std::string_view relative) noexcept;

// One sprite to pack: its texture's whole RGBA8 image (rows top-down) and the sprite's untrimmed rect in it (origin bottom-left).
struct SpriteAtlasMember {
    AssetId sprite, texture;
    SpriteDef def;
    float pixels_per_unit = 100;
    const Image* image = nullptr;
    TextureFilter filter = TextureFilter::Bilinear;
    std::string label;  // how errors name it: <path>#<name>
};
struct SpriteAtlasInput { SpriteAtlasDocument doc; std::vector<SpriteAtlasMember> members; std::string label; };

// A packed sprite: its trimmed rect in its layer (texels, origin top-left), the trim offset in the untrimmed rect (origin bottom-left).
struct SpriteAtlasEntry {
    AssetId sprite;
    std::uint16_t layer = 0, x = 0, y = 0, width = 0, height = 0;
    std::uint16_t trim_x = 0, trim_y = 0, untrimmed_width = 0, untrimmed_height = 0;
    std::uint16_t border[4] = {0, 0, 0, 0};
    Vec2 pivot{0.5f, 0.5f};
    float pixels_per_unit = 100;
};
struct SpriteAtlasBlob {
    std::string profile;
    TextureFilter filter = TextureFilter::Bilinear;
    TextureCompression compression = TextureCompression::Normal;
    std::uint32_t mip_levels = 1, layer_size = 0, layer_count = 0;
    std::vector<SpriteAtlasEntry> entries;  // ascending sprite id
    std::vector<TextureBlob> layers;        // one JAGETEX3 texture a layer, layer_size square, mip_levels each
};

// The filter and compression an atlas takes on a profile (manual 46, "Filter and compression"), and the format it encodes.
struct SpriteAtlasFormat {
    TextureFilter filter = TextureFilter::Bilinear;
    TextureCompression compression = TextureCompression::Normal;
    rhi::Format format = rhi::Format::BC7Srgb;
    bool srgb = true;          // the members' colour space: linear members take the linear twin of the format
    int quality = 1;           // the encoders' ladder as for textures: high 2, low 0, otherwise 1
    std::uint32_t block = 1;   // B: the least common multiple of the format's block width and height
    std::string warning;       // members whose filters differ: the first two named
};
[[nodiscard]] SpriteAtlasFormat sprite_atlas_format(const SpriteAtlasInput& input, std::string_view profile);
// The format an atlas encodes on a profile at a compression, in the members' colour space.
[[nodiscard]] rhi::Format sprite_atlas_encoded_format(std::string_view profile, TextureCompression compression, bool srgb) noexcept;
// The compression a sprite-mode texture without a compression key takes from its filter: none for point, normal otherwise.
[[nodiscard]] TextureCompression sprite_compression_for(TextureFilter filter) noexcept;
// The layer cap of a profile: the format table's, 8192 where it has none.
[[nodiscard]] std::uint32_t sprite_atlas_layer_cap(std::string_view profile) noexcept;

// Every alpha-0 texel of the region takes the rgb of its nearest texel of alpha above 0 (Chebyshev distance, then the lowest y,
// then the lowest x, by an integer breadth-first sweep); alpha stays 0. Any pixel format; a region without such a texel stays as it is.
void dilate_alpha(Image& rgba8, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);

// Packs the members for one profile: integers only, one thread; false with `error` naming the sprite, profile or atlas.
[[nodiscard]] bool pack_sprite_atlas(const SpriteAtlasInput& input, std::string_view profile, SpriteAtlasBlob& out, std::string& error);
// Every profile's cells fit a layer: false with `error` naming the sprite, the profile and the size.
[[nodiscard]] bool check_sprite_atlas_profiles(const SpriteAtlasInput& input, std::string& error);

[[nodiscard]] std::vector<std::uint8_t> serialize_sprite_atlas(const SpriteAtlasBlob& blob);
// Whether `blob` matches `profile`: an uncompressed blob has an empty profile and matches any profile; a compressed one matches its own.
[[nodiscard]] bool sprite_atlas_matches_profile(const SpriteAtlasBlob& blob, std::string_view profile) noexcept;
// Refuses an unknown profile, an empty profile on a compressed atlas, entries out of order, a rect past its layer, a border past its
// untrimmed size, more than 256 layers, a non-power-of-two layer size, and layers whose metadata disagrees with the header.
[[nodiscard]] bool deserialize_sprite_atlas(std::span<const std::uint8_t> bytes, SpriteAtlasBlob& out);

// The members of an atlas document in a project, ascending sprite id; `images` holds their textures' images.
[[nodiscard]] bool collect_sprite_atlas(Database& db, std::string_view atlas_path, SpriteAtlasInput& out, std::vector<Image>& images, std::string& error);
// The atlas document (path below assets/) whose include and exclude lists take the texture, the first in path order; empty: none.
[[nodiscard]] std::string sprite_atlas_of(Database& db, std::string_view texture_path);
// Every sprite-mode texture an atlas takes, by path, with that atlas's path (sprite_atlas_of's rule for each).
[[nodiscard]] std::map<std::string, std::string, std::less<>> sprite_atlas_members(Database& db);
// The derivation key: document bytes, per-member source/settings/sprites/versions, layer cap, format/srgb, versions, and either
// the profile (block-compressed) or the resolved scale_shift without profile (uncompressed, format-neutral).
[[nodiscard]] core::Sha256 sprite_atlas_key(Database& db, std::string_view atlas_path, const SpriteAtlasInput& input, std::string_view profile);
// The atlas of a profile through the project's derivation cache (relaxed key): collect; on a miss check every profile and pack.
// `key`: the derivation's key, the one a built client's sprite table names.
[[nodiscard]] bool derive_sprite_atlas(Database& db, std::string_view atlas_path, std::string_view profile, SpriteAtlasBlob& out, std::string& error, std::string* warning = nullptr, core::Sha256* key = nullptr);

}  // namespace jage::assets

JAGE_FP_STRICT_END
