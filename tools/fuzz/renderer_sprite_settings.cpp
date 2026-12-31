// A project's settings.sprites (manual 46, "Sorting layers"): parse_sprite_settings on any JSON, and what it accepts writes back the same.
#include <cstdint>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/core/json.hpp"
#include "jage/renderer/sorting_layers.hpp"

namespace {

namespace rn = jage::renderer;
namespace j = jage::core::json;

// the bounds every reader of the table relies on, checked here and not through the reader's own helpers
void require_sane(const rn::SpriteSettings& s) {
    JAGE_FUZZ_REQUIRE(!s.sorting_layers.empty() && s.sorting_layers.size() <= rn::kMaxSortingLayers);
    bool has_default = false;
    for (std::size_t i = 0; i < s.sorting_layers.size(); ++i) {
        const rn::SortingLayer& l = s.sorting_layers[i];
        JAGE_FUZZ_REQUIRE(!l.name.empty() && l.name.size() <= rn::kMaxSortingLayerName);
        if (l.id == 0) { JAGE_FUZZ_REQUIRE(l.name == "Default"); has_default = true; }
        for (std::size_t k = 0; k < i; ++k) JAGE_FUZZ_REQUIRE(s.sorting_layers[k].id != l.id && s.sorting_layers[k].name != l.name);
        JAGE_FUZZ_REQUIRE(s.rank_of(l.id) == i);
        JAGE_FUZZ_REQUIRE(l.id < s.next_sorting_layer_id);
    }
    JAGE_FUZZ_REQUIRE(s.next_sorting_layer_id >= 1 && s.next_sorting_layer_id <= 0x100000000ull);
    JAGE_FUZZ_REQUIRE(has_default);
    const jage::schema::Vec3& a = s.transparency_sort_axis;
    JAGE_FUZZ_REQUIRE(a.x == a.x && a.y == a.y && a.z == a.z && (a.x != 0.0f || a.y != 0.0f || a.z != 0.0f));
}

int run(std::span<const std::uint8_t> input) {
    j::Value v;
    j::ParseError parse_error;
    if (!j::parse(jage::fuzz::text_of(input), v, parse_error)) return 0;
    rn::SpriteSettings s;
    std::string error;
    if (!rn::parse_sprite_settings(&v, s, error)) { JAGE_FUZZ_REQUIRE(!error.empty()); return 0; }
    require_sane(s);
    const std::string text = j::write(rn::write_sprite_settings(s));
    j::Value again;
    rn::SpriteSettings back;
    JAGE_FUZZ_REQUIRE(j::parse(text, again, parse_error) && rn::parse_sprite_settings(&again, back, error) && back == s);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(R"({"sorting_layers": [{"id": 0, "name": "Default"}, {"id": 1, "name": "Foreground"}], "next_sorting_layer_id": 5, "transparency_sort": "default", "transparency_sort_axis": [0, 1, 0]})"),
            jage::fuzz::bytes_of(R"({"sorting_layers": [{"id": 7, "name": "Background"}, {"id": 0, "name": "Default"}, {"id": 3, "name": "UI"}], "transparency_sort": "custom_axis", "transparency_sort_axis": [0, 1, -0.25]})"),
            jage::fuzz::bytes_of(R"({"transparency_sort": "perspective"})"),
            jage::fuzz::bytes_of(R"({"sorting_layers": [{"id": 4294967295, "name": "Top"}, {"id": 0, "name": "Default"}], "transparency_sort": "orthographic"})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(renderer_sprite_settings, run, seeds);
