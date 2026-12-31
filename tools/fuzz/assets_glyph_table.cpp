// A built client's glyph table (cache/glyphs/sets.json): parse_glyph_table on any text, and a table it reads writes back the same.
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "jage/assets/glyph_pages.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::GlyphTable table;
    std::string error;
    if (!jage::assets::parse_glyph_table(jage::fuzz::text_of(input), table, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    jage::assets::GlyphTable again;
    const std::string text = jage::assets::glyph_table_json(table);
    JAGE_FUZZ_REQUIRE(jage::assets::parse_glyph_table(text, again, error) && jage::assets::glyph_table_json(again) == text && again.sets.size() == table.sets.size());
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string key(64, 'a'), other(64, '0');
    return {jage::fuzz::bytes_of("{\"format\": 1, \"sets\": []}\n"),
            jage::fuzz::bytes_of("{\"format\": 1, \"sets\": [{\"face\": 0, \"file\": \"assets/ui/Title.ttf\", \"font\": \"" + key + "\", \"glyphs\": 412, \"key\": \"" + other +
                                 "\"}, {\"face\": 0, \"file\": \"fonts/NotoSansSC-Regular.otf\", \"font\": \"" + other + "\", \"glyphs\": 190, \"key\": \"" + key + "\"}]}\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_glyph_table, run, seeds);
