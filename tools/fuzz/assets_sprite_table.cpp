// A texture's sprite keys and the sprite table of its import: parse_sprite_import and read_sprite_table on any JSON, and what they accept writes back the same.
#include <cstdint>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/json.hpp"

namespace {

namespace a = jage::assets;
namespace j = jage::core::json;

constexpr std::uint32_t kWidth = 256, kHeight = 128;

bool same(const a::SpriteImport& x, const a::SpriteImport& y) {
    if (x.mode != y.mode || x.pixels_per_unit != y.pixels_per_unit || x.sprites.size() != y.sprites.size()) return false;
    for (std::size_t i = 0; i < x.sprites.size(); ++i) {
        const a::SpriteDef& p = x.sprites[i];
        const a::SpriteDef& q = y.sprites[i];
        if (p.name != q.name || !(p.rect == q.rect) || p.pivot.x != q.pivot.x || p.pivot.y != q.pivot.y) return false;
        for (int b = 0; b < 4; ++b) if (p.border[b] != q.border[b]) return false;
    }
    return true;
}

// the bounds every reader of a table relies on, checked here and not through the reader's own helpers
void require_sane(const a::SpriteImport& t, bool inside_image) {
    JAGE_FUZZ_REQUIRE(t.pixels_per_unit >= a::kMinPixelsPerUnit && t.pixels_per_unit <= a::kMaxPixelsPerUnit);
    JAGE_FUZZ_REQUIRE(t.mode != a::SpriteMode::Single || t.sprites.size() == 1);
    JAGE_FUZZ_REQUIRE(t.sprites.size() <= a::kMaxSprites);
    for (std::size_t i = 0; i < t.sprites.size(); ++i) {
        const a::SpriteDef& d = t.sprites[i];
        JAGE_FUZZ_REQUIRE(!d.name.empty() && d.name.size() <= a::kMaxSpriteName && d.name.find_first_of("#/\\:") == std::string::npos);
        JAGE_FUZZ_REQUIRE(d.pivot.x >= -a::kMaxPivot && d.pivot.x <= a::kMaxPivot && d.pivot.y >= -a::kMaxPivot && d.pivot.y <= a::kMaxPivot);
        JAGE_FUZZ_REQUIRE(d.rect.width > 0 && d.rect.height > 0);
        JAGE_FUZZ_REQUIRE(std::uint64_t{d.border[0]} + d.border[2] <= d.rect.width && std::uint64_t{d.border[1]} + d.border[3] <= d.rect.height);
        if (inside_image) JAGE_FUZZ_REQUIRE(std::uint64_t{d.rect.x} + d.rect.width <= kWidth && std::uint64_t{d.rect.y} + d.rect.height <= kHeight);
        for (std::size_t k = 0; k < i; ++k) JAGE_FUZZ_REQUIRE(t.sprites[k].name != d.name);
    }
}

void round_trip(const a::SpriteImport& t) {
    j::Object meta;
    a::write_sprite_import(t, meta);
    const std::string text = j::write(j::Value(std::move(meta)));
    j::Value again;
    j::ParseError parse_error;
    std::string error;
    a::SpriteImport back;
    JAGE_FUZZ_REQUIRE(j::parse(text, again, parse_error) && a::read_sprite_table(again, back, error) && same(t, back));
}

int run(std::span<const std::uint8_t> input) {
    j::Value v;
    j::ParseError parse_error;
    if (!j::parse(jage::fuzz::text_of(input), v, parse_error)) return 0;
    std::string error;
    a::SpriteImport table;
    if (a::read_sprite_table(v, table, error)) {
        require_sane(table, false);
        round_trip(table);
    } else {
        JAGE_FUZZ_REQUIRE(!error.empty());
    }
    a::SpriteImport keys;
    error.clear();
    if (a::parse_sprite_import(v, kWidth, kHeight, keys, error, "sheet")) {
        if (keys.mode == a::SpriteMode::None) JAGE_FUZZ_REQUIRE(keys.sprites.empty());
        else {
            require_sane(keys, true);
            round_trip(keys);
        }
    } else {
        JAGE_FUZZ_REQUIRE(!error.empty());
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of(R"({"sprite_mode": "single", "pixels_per_unit": 32, "pivot": [0.5, 0], "border": [1, 2, 3, 4]})"),
            jage::fuzz::bytes_of(R"({"sprite_mode": "multiple", "sprites": [{"name": "a", "rect": [0, 16, 16, 16]}, {"name": "b", "rect": [16, 0, 32, 16], "pivot": [0.25, 0.75], "border": [4, 0, 4, 0]}]})"),
            jage::fuzz::bytes_of(R"({"sprites": {"version": 1, "mode": "multiple", "pixels_per_unit": 100, "entries": [{"name": "hero_0", "rect": [0, 0, 16, 16], "pivot": [0.5, 0.5], "border": [0, 0, 0, 0]}]}})"),
            jage::fuzz::bytes_of(R"({"sprites": {"version": 1, "mode": "single", "pixels_per_unit": 16, "entries": [{"name": "icon", "rect": [0, 0, 64, 32], "pivot": [0.5, 0], "border": [8, 8, 8, 8]}]}})")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_sprite_table, run, seeds);
