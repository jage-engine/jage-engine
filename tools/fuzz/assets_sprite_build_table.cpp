// A built client's sprite table (cache/sprites/atlases.json, manual 46): parse_sprite_build_table on any text, and a table it reads writes back the same.
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/sprite_build.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::SpriteBuildTable table;
    std::string error;
    if (!jage::assets::parse_sprite_build_table(jage::fuzz::text_of(input), table, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    for (const jage::assets::SpriteBuildSprite& s : table.sprites) {
        JAGE_FUZZ_REQUIRE(s.width > 0 && s.height > 0 && s.x + s.width <= s.page_width && s.y + s.height <= s.page_height);
        if (s.atlas.valid()) JAGE_FUZZ_REQUIRE(table.atlas(s.atlas) != nullptr && s.layer < table.atlas(s.atlas)->layer_count);
    }
    jage::assets::SpriteBuildTable again;
    const std::string text = jage::assets::sprite_build_table_json(table);
    JAGE_FUZZ_REQUIRE(jage::assets::parse_sprite_build_table(text, again, error) && jage::assets::sprite_build_table_json(again) == text && again.sprites.size() == table.sprites.size());
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string key(64, 'a'), other(64, '0');
    return {jage::fuzz::bytes_of("{\"atlases\": [], \"format\": 1, \"profile\": \"mobile-astc\", \"sprites\": []}\n"),
            jage::fuzz::bytes_of("{\"atlases\": [{\"id\": \"00000000000000a1\", \"key\": \"" + key + "\", \"layer_count\": 2, \"layer_size\": 512, \"path\": \"sprites/main.spriteatlas.json\", \"profile\": \"desktop\"}], "
                                 "\"format\": 1, \"profile\": \"desktop\", \"sprites\": ["
                                 "{\"atlas\": \"00000000000000a1\", \"border\": [1, 2, 3, 4], \"id\": \"00000000000000b1\", \"layer\": 1, \"page\": [512, 512], \"pivot\": [0.5, 0.25], \"pixels_per_unit\": 16, "
                                 "\"rect\": [4, 8, 30, 20], \"single\": false, \"size\": [32, 24], \"texture\": \"00000000000000c1\", \"trim\": [1, 2]}, "
                                 "{\"atlas\": \"0000000000000000\", \"border\": [0, 0, 0, 0], \"id\": \"00000000000000b2\", \"layer\": 0, \"page\": [64, 32], \"pivot\": [0.5, 0.5], \"pixels_per_unit\": 100, "
                                 "\"rect\": [0, 0, 64, 32], \"single\": true, \"size\": [64, 32], \"texture\": \"00000000000000c2\", \"texture_key\": \"" + other + "\", \"trim\": [0, 0]}]}\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_sprite_build_table, run, seeds);
