#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/schema/types.hpp"

// Sorting layers and the transparency sort of a project: project.json settings.sprites (manual 46, "Sorting layers").
namespace jage::renderer {

struct SortingLayer {
    std::uint32_t id = 0;
    std::string name;
    bool operator==(const SortingLayer&) const = default;
};
// The metric every transparent unit of a camera sorts by, larger first.
enum class TransparencySort : std::uint8_t { Default = 0, Perspective = 1, Orthographic = 2, CustomAxis = 3 };
inline constexpr std::size_t kMaxSortingLayers = 255;
inline constexpr std::size_t kMaxSortingLayerName = 64;

struct SpriteSettings {
    std::vector<SortingLayer> sorting_layers{{0, "Default"}};  // in draw order: a layer's rank is its index
    TransparencySort transparency_sort = TransparencySort::Default;
    schema::Vec3 transparency_sort_axis{0, 1, 0};
    // The id the next added layer takes: above every id ever listed, so a removed layer's id is never given again; 2^32 when none is left.
    std::uint64_t next_sorting_layer_id = 1;
    // The rank of a layer id; an unknown id draws as Default (`known` false).
    [[nodiscard]] std::uint32_t rank_of(std::uint32_t id, bool* known = nullptr) const noexcept;
    [[nodiscard]] const SortingLayer* find(std::uint32_t id) const noexcept;
    [[nodiscard]] bool operator==(const SpriteSettings& o) const noexcept {
        const schema::Vec3 &a = transparency_sort_axis, &b = o.transparency_sort_axis;
        return sorting_layers == o.sorting_layers && next_sorting_layer_id == o.next_sorting_layer_id && transparency_sort == o.transparency_sort && a.x == b.x && a.y == b.y && a.z == b.z;
    }
};

// settings.sprites (null: the defaults); false with `error` naming the key. Accepted settings hold Default (id 0, its name),
// at most 255 layers of unique ids and unique names of 1 to 64 bytes, next_sorting_layer_id above every id, a non-zero axis.
[[nodiscard]] bool parse_sprite_settings(const core::json::Value* sprites, SpriteSettings& out, std::string& error);
[[nodiscard]] core::json::Value write_sprite_settings(const SpriteSettings& settings);
// A project's settings object's sprites; the defaults with one line in `issues` when it does not read.
[[nodiscard]] SpriteSettings project_sprite_settings(const core::json::Value& project_settings, std::vector<std::string>* issues = nullptr);
[[nodiscard]] std::string_view transparency_sort_name(TransparencySort sort) noexcept;

}  // namespace jage::renderer
