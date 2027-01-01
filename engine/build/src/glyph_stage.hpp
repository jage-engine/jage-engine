#pragma once
// jage build's glyph stage: the glyph page sets of a client's fonts, after the census (manual 28, "Glyph pages").
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/json.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::build::detail {

// The default faces a client ships (manual 28, "Fonts"): NotoSansSC always, the others by the project's languages and flags.
struct FontChoice {
    std::vector<std::string> languages;  // the localisation sources' enabled languages and build.fonts.languages, sorted
    bool emoji = false, typed_text = false;
    bool subset_sc = false;              // true when no declared language needs SC and players_type_text is false
    std::vector<std::string> faces;      // the default face files shipped, in the table's order
    std::vector<std::string> warnings;   // a build.fonts.languages entry that adds no face
};
// Reads build.fonts of the project's settings (null: none) and its localisation sources, every code normalised (ja_JP is ja-JP); false for a malformed setting.
[[nodiscard]] bool choose_fonts(const std::string& root, const core::json::Value* build_settings, FontChoice& out, std::string& error);
// False for a runtime file the choice leaves out: a default face not chosen, or the licence of faces none of which is.
[[nodiscard]] bool ships_runtime_font(const FontChoice& choice, std::string_view runtime_file);
// At most this many warnings name a localised string no shipped face covers; one more counts the rest.
inline constexpr std::size_t kUncoveredStringWarnings = 8;

[[nodiscard]] inline std::vector<std::string> all_default_faces() {
    std::vector<std::string> out;
    for (const ui::DefaultFace& f : ui::default_faces()) out.emplace_back(f.file);
    return out;
}
struct GlyphStageInput {
    std::string root;                        // the project
    std::string runtime;                     // the player runtime; its fonts/ folder holds the default faces
    std::string fonts;                       // the folder of the default faces instead of that one (empty: that one)
    std::vector<std::string> project_fonts;  // font assets, paths below assets/
    std::vector<std::string> default_faces = all_default_faces();  // the default face files the client ships
    bool subset_sc = false;                  // cut NotoSansSC-Regular.otf to Latin, Greek, Cyrillic, common punctuation and project glyphs
    std::vector<assets::GlyphUse> census;    // what the census runs drew, sorted
    float sdf_size = 0;
    assets::GlyphPageParams params;          // the sets' sizes: the defaults in a build; a test makes small pages
    std::size_t process_budget = ui::kGlyphPageProcessBudget;  // in-memory budget for the stage's warning (0: off)
};
struct GlyphStageOutput {
    assets::GlyphTable table;
    std::vector<assets::GlyphUse> list;                                    // the recorded list after this build (cache/glyphs.list)
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> sets;   // pack path (cache/derived/..) and bytes, by path
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> shipped_fonts;  // runtime font path ("fonts/...") and derived subset bytes
    std::vector<std::string> warnings;
    std::vector<std::string> notes;
    std::uint64_t set_bytes = 0;
    std::uint64_t adopted_bytes = 0;                                       // in-memory bytes of all derived pages written
};
// Derives every font's set through the project's derivation cache and writes the table and the list into the project's cache folder;
// warns for each localised string with a character no font of the client covers.
[[nodiscard]] bool glyph_stage(const GlyphStageInput& in, GlyphStageOutput& out, std::string& error);

}  // namespace jage::build::detail
