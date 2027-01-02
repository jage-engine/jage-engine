#pragma once
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_names.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// A texture set, `*.textureset.json`: the files that belong to one material and what each holds (manual 10, "Texture sets").
// As an asset the set is a texture, the mask JAGE packs from its maps; the files it names stay as they are.
namespace jage::assets {

inline constexpr std::string_view kTextureSetEnding = ".textureset.json";
inline constexpr std::string_view kTextureSetFormat = "jage-textureset";
inline constexpr std::int64_t kTextureSetVersion = 1;
[[nodiscard]] bool is_texture_set_path(std::string_view path) noexcept;

struct TextureSetMap {
    std::string file;  // relative to the set's folder, beside it or below
    TextureMap map = TextureMap::Color;
    TextureChannels channels = kNoChannels;    // Packed: what r, g, b and a hold
    NormalGreen green = NormalGreen::Unknown;  // Normal: Unknown waits for an answer
    std::string name;                          // Extra
    core::json::Value other;                   // fields this reader does not know, kept
};
struct TextureSet {
    std::string name, tool;
    std::vector<TextureSetMap> maps;
    std::optional<std::array<double, 2>> tile;            // width and height of one repeat in metres
    std::optional<std::array<double, 2>> depth;           // range in metres for height 0 to 1, the height that lies on the mesh
    std::optional<std::array<double, 2>> second_reading;  // x and y in tiles
    bool point_filter = false;
    core::json::Value document;        // the file as read: what it holds besides is written again
    std::vector<std::string> unknown;  // the names of fields this reader does not know
};
// False with `error`: no JSON, another format, a newer version (both numbers named) or a field of the wrong kind.
[[nodiscard]] bool parse_texture_set(std::string_view text, TextureSet& out, std::string& error);
[[nodiscard]] std::string texture_set_json(const TextureSet& set);

// What the set cannot decide by itself, one sentence each: two files of one map, a normal map without a direction of green. Empty: it is ready.
[[nodiscard]] std::vector<std::string> texture_set_questions(const TextureSet& set);
// The files of one map that exclude each other, as indices into set.maps.
struct TextureSetClaim { TextureMap map = TextureMap::None; std::vector<std::size_t> maps; };
[[nodiscard]] std::vector<TextureSetClaim> texture_set_rivals(const TextureSet& set);
// Gives every claimed map to the one of `files` that claims it: a rival loses the map, and its entry when it holds no other.
void settle_claims(TextureSet& set, std::span<const std::string> files);
// The first kind alone: while there is one, the set has no mask and no material.
[[nodiscard]] std::vector<std::string> texture_set_claims(const TextureSet& set);
// The entry that holds `map`, by itself or in a channel of a packed file; a file of its own comes first, null for none.
[[nodiscard]] const TextureSetMap* texture_set_map(const TextureSet& set, TextureMap map) noexcept;

// Where a channel of the mask comes from.
struct MaskSource { std::size_t map = 0; std::uint8_t channel = 0; bool inverted = false; bool given = false; };
struct MaskPlan {
    std::array<MaskSource, 4> channels;  // metallic, occlusion, height, smoothness
    std::optional<std::size_t> ready;    // a packed file that is in JAGE's order already: the material takes it and nothing is packed
    [[nodiscard]] bool any() const noexcept { return ready || channels[0].given || channels[1].given || channels[2].given || channels[3].given; }
};
[[nodiscard]] MaskPlan plan_mask(const TextureSet& set);
// The packed mask at the size of the largest source: 8 bits, linear. `sources` lies beside set.maps, an unused entry null. A channel
// nothing gives is metallic 0, occlusion 255, height 128, smoothness 255.
[[nodiscard]] Image pack_mask(const MaskPlan& plan, std::span<const Image* const> sources);
// The mask of a set file from the maps beside it; false while two files claim one map. `files`: every map of the set, `parsed`: the set.
[[nodiscard]] bool read_set_mask(const std::string& file, std::span<const std::uint8_t> bytes, Image& out, std::string& error, std::vector<PixelFile>* files = nullptr, TextureSet* parsed = nullptr);

// Puts the red of `alpha`, scaled to the picture's size, into the picture's alpha.
void take_alpha(Image& image, const Image& alpha);
// Turns a normal map whose green points down.
void turn_green(Image& image) noexcept;
// The direction of green by the slopes of a height map of the same surface; Unknown when the two do not speak clearly.
[[nodiscard]] NormalGreen green_by_height(const Image& normal, const Image& height);

// The sets that files of these paths make, by folder, name and UV tile, in the order of the paths. A file no set takes lands in `left`.
[[nodiscard]] std::vector<TextureSet> group_texture_files(std::span<const std::string> paths, std::vector<std::string>& folders, std::vector<std::string>& left);

}  // namespace jage::assets

JAGE_FP_STRICT_END
