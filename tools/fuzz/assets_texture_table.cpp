// A built client's texture table (cache/textures/derived.json): parse_texture_table on any text, and a table it reads writes back the same.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/texture_table.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::TextureTable table;
    std::string error;
    if (!jage::assets::parse_texture_table(jage::fuzz::text_of(input), table, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    jage::assets::TextureTable again;
    JAGE_FUZZ_REQUIRE(jage::assets::parse_texture_table(jage::assets::texture_table_json(table), again, error));
    JAGE_FUZZ_REQUIRE(again.profile == table.profile && again.textures.size() == table.textures.size() && again.model_textures.size() == table.model_textures.size() && again.terrain_arrays.size() == table.terrain_arrays.size());
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string key(64, 'a'), other(64, '0');
    return {jage::fuzz::bytes_of("{\"format\": 2, \"model_textures\": {}, \"profile\": \"mobile\", \"textures\": {}}\n"),
            jage::fuzz::bytes_of("{\"format\": 2, \"model_textures\": {\"m/ship.glb\": {\"color:embedded:0\": \"" + key + "\", \"mr:embedded:1@65535,32768\": \"" + other +
                                 "\"}}, \"profile\": \"desktop\", \"terrain_arrays\": {\"m/t.material.json\": {\"splat\": {\"format\": \"rgba8-srgb\", \"height\": 16, \"keys\": [\"" + key +
                                 "\"], \"width\": 16}}}, \"textures\": {\"t/a.png\": {\"by_path\": \"" + key + "\", \"keys\": [\"" + key + "\", \"" + other +
                                 "\"], \"source\": false}, \"t/b.png\": {\"keys\": [\"" + other + "\"], \"source\": true}}}\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_texture_table, run, seeds);
