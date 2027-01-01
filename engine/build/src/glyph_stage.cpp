#include "glyph_stage.hpp"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <tuple>

#include "jage/assets/assets.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/font_subset.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/language.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::build::detail {
namespace {

struct Face {
    std::string file, path;
    bool project = false;
    const ui::DefaultFace* defaults = nullptr;  // a default face: it draws only the scripts it serves
};

// Whether the runtime takes a character from this face: a project face for every script, a default face for its own.
bool face_serves(const Face& f, char32_t cp) {
    if (f.defaults == nullptr) return true;
    const std::string_view script = text::script_code(cp);
    if (std::find(f.defaults->scripts.begin(), f.defaults->scripts.end(), script) != f.defaults->scripts.end()) return true;
    return f.defaults->file == "NotoSansSC-Regular.otf" && (script == "Latn" || script == "Grek" || script == "Cyrl");  // as the script UI sets it up
}

// A character drawn by no face: format, joiners and selectors are not looked up.
bool needs_glyph(char32_t cp) noexcept {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || cp == 0xAD || cp == 0xFEFF || text::is_directional_formatting(cp)) return false;
    if ((cp >= 0x200B && cp <= 0x200F) || (cp >= 0x2060 && cp <= 0x206F) || (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xE0000 && cp <= 0xE0FFF)) return false;
    return true;
}

std::string code_point_name(char32_t cp) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string digits;
    for (std::uint32_t v = static_cast<std::uint32_t>(cp); v != 0 || digits.size() < 4; v >>= 4) digits.insert(digits.begin(), hex[v & 0xF]);
    return "U+" + digits;
}

}  // namespace

bool choose_fonts(const std::string& root, const core::json::Value* build_settings, FontChoice& out, std::string& error) {
    using core::json::Type;
    using core::json::Value;
    out = FontChoice{};
    std::vector<std::string> languages;
    for (const std::string& l : ui::localization_languages(root)) languages.push_back(text::language_normalize(l));
    if (const Value* fonts = build_settings != nullptr && build_settings->type() == Type::Object ? build_settings->find("fonts") : nullptr) {
        if (fonts->type() != Type::Object) { error = "build.fonts is not an object"; return false; }
        if (const Value* list = fonts->find("languages")) {
            if (list->type() != Type::Array) { error = "build.fonts.languages is not an array of language codes"; return false; }
            for (const Value& l : list->as_array()) {
                if (l.type() != Type::String || l.as_string().empty()) { error = "build.fonts.languages holds a value that is no language code"; return false; }
                const std::string code = text::language_normalize(l.as_string());
                if (ui::default_face_of_language(code) == nullptr)
                    out.warnings.push_back("build.fonts.languages: \"" + l.as_string() + "\" adds no face (Japanese is ja, Korean ko, Chinese zh-Hans or zh-Hant, Thai th, Arabic ar, fa or ckb, Hebrew he; a language Noto Sans SC or Noto Sans draws needs no entry)");
                languages.push_back(code);
            }
        }
        for (const auto& [name, flag] : {std::pair<const char*, bool*>{"emoji", &out.emoji}, std::pair<const char*, bool*>{"players_type_text", &out.typed_text}}) {
            const Value* v = fonts->find(name);
            if (v == nullptr) continue;
            if (v->type() != Type::Bool) { error = std::string("build.fonts.") + name + " is not true or false"; return false; }
            *flag = v->as_bool();
        }
    }
    std::sort(languages.begin(), languages.end());
    languages.erase(std::unique(languages.begin(), languages.end()), languages.end());
    out.languages = languages;
    bool sc_for_language = false;
    for (const ui::DefaultFace& f : ui::default_faces()) {
        bool by_lang = false;
        for (const std::string& l : languages) by_lang = by_lang || ui::default_face_of_language(l) == &f;
        if (f.file == "NotoSansSC-Regular.otf") sc_for_language = by_lang;
        const bool ship = out.typed_text || f.always || (f.emoji && out.emoji) || by_lang;
        if (!ship) continue;
        out.faces.emplace_back(f.file);
        if (!f.bold_file.empty()) out.faces.emplace_back(f.bold_file);
    }
    out.subset_sc = !out.typed_text && !sc_for_language;
    return true;
}

bool ships_runtime_font(const FontChoice& choice, std::string_view runtime_file) {
    if (!runtime_file.starts_with("fonts/")) return true;
    const std::string_view name = runtime_file.substr(6);
    const auto chosen = [&](std::string_view face) { return std::find(choice.faces.begin(), choice.faces.end(), face) != choice.faces.end(); };
    for (const ui::DefaultFace& f : ui::default_faces()) {
        if (name == f.file || (!f.bold_file.empty() && name == f.bold_file)) return chosen(name);
        if (!f.licence.empty() && name == f.licence) return chosen(f.file);
    }
    return true;
}

bool glyph_stage(const GlyphStageInput& in, GlyphStageOutput& out, std::string& error) {
    out = GlyphStageOutput{};
    std::vector<Face> faces;
    for (const std::string& p : in.project_fonts) faces.push_back(Face{"assets/" + p, platform::join(platform::join(in.root, "assets"), p), true});
    const std::string library = in.fonts.empty() ? platform::join(in.runtime, "fonts") : in.fonts;
    for (const std::string& name : in.default_faces) {
        const std::string path = platform::join(library, name);
        if (platform::exists(path)) faces.push_back(Face{"fonts/" + name, path, false, ui::default_face_of_file(name)});
    }
    std::sort(faces.begin(), faces.end(), [](const Face& a, const Face& b) { return a.file < b.file; });
    const std::vector<ui::LocalizedString> loc_strings = ui::localization_strings(in.root);
    // the recorded list only grows; records of a font no longer in the build drop out
    std::vector<assets::GlyphUse> previous;
    std::vector<std::uint8_t> list_bytes;
    const std::string list_file = platform::join(in.root, std::string(assets::kGlyphListPath));
    if (platform::read_file(list_file, list_bytes)) {
        std::string why;
        if (!assets::read_glyph_list(list_bytes, previous, why)) { out.warnings.push_back("glyph pages: " + std::string(assets::kGlyphListPath) + " " + why + "; the build starts it again"); previous.clear(); }
    }
    std::vector<assets::GlyphUse> merged_uses = assets::merge_glyph_lists(previous, in.census);
    assets::DerivationCache cache(platform::join(in.root, "cache/derived"), std::string_view(), assets::derivation_cache_max_bytes_for_project(in.root));
    struct Loaded { const Face* face; assets::Font font; core::Sha256 hash; bool whole = false; };
    std::vector<Loaded> loaded;
    loaded.reserve(faces.size());
    std::vector<assets::Font> pixel_faces;  // no set, but they draw the characters they hold
    std::vector<std::uint64_t> ids;
    for (const Face& f : faces) {
        std::vector<std::uint8_t> bytes;
        Loaded l{&f, {}, {}, false};
        std::string why;
        if (!platform::read_file(f.path, bytes)) { out.warnings.push_back("glyph pages: " + f.file + " does not read"); continue; }
        if (!l.font.load(bytes, why)) { out.warnings.push_back("glyph pages: " + f.file + " is not a font the engine reads: " + why); continue; }
        if (l.font.pixel_cell() > 0) { pixel_faces.push_back(std::move(l.font)); continue; }  // a pixel face's bitmaps depend on the panel's scale: no set
        l.hash = core::sha256(bytes);
        if (in.subset_sc && !f.project && f.file == "fonts/NotoSansSC-Regular.otf") {
            if (!assets::font_subsetter_available()) {
                out.notes.push_back("fonts: ships the whole NotoSansSC-Regular.otf: this executable holds no font subsetter");
            } else {
                const std::uint64_t full_id = assets::glyph_font_id(l.hash);
                ids.push_back(full_id);  // keep census records of the whole face for jage play and the editor
                std::set<std::uint16_t> recorded_gids;
                for (const assets::GlyphUse& u : merged_uses) if (u.font == full_id) recorded_gids.insert(u.glyph);
                std::vector<std::uint32_t> keep;
                std::vector<std::uint32_t> recorded_cps;
                for (const auto& [lo, hi] : l.font.coverage()) {
                    for (std::uint32_t cp = lo; cp <= hi; ++cp) {
                        const std::string_view sc = text::script_code(static_cast<char32_t>(cp));
                        bool take = cp < 0x2E80u && (sc == "Latn" || sc == "Grek" || sc == "Cyrl" || sc == "Zyyy" || sc == "Zinh");
                        if (!recorded_gids.empty() && recorded_gids.count(l.font.glyph_index(cp)) != 0) {
                            take = true;
                            recorded_cps.push_back(cp);
                        }
                        if (take) keep.push_back(cp);
                        if (cp == hi) break;
                    }
                }
                std::vector<char32_t> cps;
                for (const ui::LocalizedString& s : loc_strings) {
                    cps.clear();
                    text::utf8_decode(s.text, cps);
                    for (const char32_t cp : cps) {
                        const std::uint32_t u = static_cast<std::uint32_t>(cp);
                        if (l.font.glyph_index(u) != 0) keep.push_back(u);
                    }
                }
                std::sort(keep.begin(), keep.end());
                keep.erase(std::unique(keep.begin(), keep.end()), keep.end());
                std::vector<std::uint8_t> cut_bytes;
                if (!assets::derive_font_subset(cache, bytes, l.hash, keep, cut_bytes, why)) {
                    error = "cannot subset " + f.file + ": " + why;
                    return false;
                }
                assets::Font cut_font;
                if (!cut_font.load(cut_bytes, why)) {
                    error = "the subset of " + f.file + " does not load: " + why;
                    return false;
                }
                const core::Sha256 cut_hash = core::sha256(cut_bytes);
                const std::uint64_t cut_id = assets::glyph_font_id(cut_hash);
                if (!recorded_cps.empty()) {
                    std::vector<assets::GlyphUse> remapped;
                    for (const std::uint32_t cp : recorded_cps)
                        if (const std::uint16_t g = cut_font.glyph_index(cp); g != 0) remapped.push_back(assets::GlyphUse{cut_id, g});
                    std::sort(remapped.begin(), remapped.end());
                    remapped.erase(std::unique(remapped.begin(), remapped.end()), remapped.end());
                    merged_uses = assets::merge_glyph_lists(merged_uses, remapped);
                }
                out.notes.push_back("fonts: cut NotoSansSC-Regular.otf from " + std::to_string(bytes.size()) + " to " +
                                    std::to_string(cut_bytes.size()) + " bytes (" + std::to_string(cut_font.glyph_count()) +
                                    " of " + std::to_string(l.font.glyph_count()) + " glyphs)");
                l.font = std::move(cut_font);
                l.hash = cut_hash;
                out.shipped_fonts.emplace_back(f.file, std::move(cut_bytes));
            }
        }
        l.whole = f.project && assets::glyph_set_whole(l.font);
        ids.push_back(assets::glyph_font_id(l.hash));
        loaded.push_back(std::move(l));
    }
    // each localised string whose characters no face of the client holds: the key and the characters, bounded
    if (!loaded.empty() || !pixel_faces.empty()) {
        std::size_t uncovered = 0;
        std::vector<char32_t> cps;
        for (const ui::LocalizedString& s : loc_strings) {
            cps.clear();
            text::utf8_decode(s.text, cps);
            std::vector<char32_t> missing;
            for (const char32_t cp : cps) {
                if (!needs_glyph(cp) || std::find(missing.begin(), missing.end(), cp) != missing.end()) continue;
                const auto holds = [cp](const assets::Font& f) { return f.glyph_index(static_cast<std::uint32_t>(cp)) != 0; };
                if (std::none_of(loaded.begin(), loaded.end(), [&](const Loaded& l) { return face_serves(*l.face, cp) && holds(l.font); }) && std::none_of(pixel_faces.begin(), pixel_faces.end(), holds)) missing.push_back(cp);
            }
            if (missing.empty()) continue;
            if (++uncovered > kUncoveredStringWarnings) continue;
            std::string list;
            for (std::size_t i = 0; i < missing.size() && i < 8; ++i) list += (i == 0 ? "" : ", ") + code_point_name(missing[i]);
            if (missing.size() > 8) list += " and " + std::to_string(missing.size() - 8) + " more";
            out.warnings.push_back("fonts: " + s.source + " " + s.language + " " + s.key + " needs " + list +
                                   ", which no shipped font holds: they draw as the missing-glyph box (declare the language in build.fonts.languages, set build.fonts.emoji, or add a font asset; manual 28, \"Fonts\")");
        }
        if (uncovered > kUncoveredStringWarnings)
            out.warnings.push_back("fonts: " + std::to_string(uncovered - kUncoveredStringWarnings) + " more localised strings need characters no shipped font holds");
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    out.list = assets::keep_glyph_fonts(merged_uses, ids);
    const std::vector<assets::GlyphRun> runs = ui::localization_glyph_runs(in.root);
    std::vector<std::string> unrecorded;
    std::vector<std::pair<std::string, std::uint64_t>> face_memory;
    for (const Loaded& l : loaded) {
        const std::uint64_t id = assets::glyph_font_id(l.hash);
        const std::vector<std::uint16_t> glyphs = assets::glyph_set_list(l.font, id, l.whole, out.list, runs);
        if (!l.whole && std::none_of(out.list.begin(), out.list.end(), [&](const assets::GlyphUse& u) { return u.font == id; })) unrecorded.push_back(l.face->file);
        assets::GlyphPageSet set;
        std::string why;
        assets::GlyphPageParams params = in.params;
        if (in.sdf_size > 0) {
            params.sdf_size = in.sdf_size;
            params.radius = ui::default_sdf_radius(in.sdf_size);
        } else if (!l.face->project && params.sdf_size == assets::kGlyphSdfSize && params.radius == assets::kGlyphSdfRadius) {
            params.sdf_size = ui::kDefaultFaceSdfSize;
            params.radius = ui::kDefaultFaceSdfRadius;
        }
        if (!assets::derive_glyph_pages(cache, l.font, l.hash, 0, glyphs, params, set, why)) { error = "the glyph pages of " + l.face->file + " do not derive: " + why; return false; }
        if (set.records.size() < glyphs.size()) {
            assets::GlyphPageKind full = assets::GlyphPageKind::Sdf;
            (void)assets::glyph_set_cut(l.font, set, glyphs, params, full);
            out.warnings.push_back(assets::glyph_cap_warning(l.face->file, set.records.size(), glyphs.size(), full));
        }
        std::uint64_t face_bytes = 0;
        for (const assets::GlyphPageData& d : set.pages) face_bytes += static_cast<std::uint64_t>(set.page_size) * set.page_size * d.bytes_per_pixel();
        out.adopted_bytes += face_bytes;
        if (face_bytes > 0) face_memory.emplace_back(l.face->file, face_bytes);
        const core::Sha256 key = assets::glyph_pages_key(l.hash, 0, l.font.has_color(), glyphs, params);
        std::vector<std::uint8_t> bytes;
        if (!cache.read(key, bytes)) bytes = assets::write_glyph_pages(set);
        out.set_bytes += bytes.size();
        const std::string hex = key.hex();
        out.sets.emplace_back("cache/derived/" + hex.substr(0, 2) + "/" + hex, std::move(bytes));
        out.table.sets.push_back(assets::GlyphTableEntry{l.face->file, 0, l.hash, key, static_cast<std::uint32_t>(set.records.size())});
    }
    if (in.process_budget > 0 && out.adopted_bytes > in.process_budget) {
        std::string list;
        for (const auto& [name, mem] : face_memory) {
            if (!list.empty()) list += ", ";
            list += name + " (" + std::to_string(mem) + " bytes)";
        }
        out.warnings.push_back("glyph pages: derived sets sum to " + std::to_string(out.adopted_bytes) +
                               " bytes in memory, over the process budget of " + std::to_string(in.process_budget) +
                               " bytes (" + list + "); sets past the budget at run time will rasterise on demand against the same budget, and glyphs past it draw as missing");
    }
    if (out.list.empty() && !unrecorded.empty()) {
        std::string names;
        for (const std::string& n : unrecorded) names += (names.empty() ? "" : ", ") + n;
        out.warnings.push_back("glyph pages: no recorded glyph list yet (a first build, or a census that drew no text): the sets of " + names +
                               " hold the localisation tables' characters and U+0020 to U+00FF; other glyphs are rasterised when the game first draws them (manual 28, \"Glyph pages\")");
    }
    std::sort(out.sets.begin(), out.sets.end());
    out.sets.erase(std::unique(out.sets.begin(), out.sets.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), out.sets.end());
    const std::string table_file = platform::join(in.root, std::string(assets::kGlyphTablePath));
    if (!platform::create_directories(std::string(platform::parent_path(table_file))) || !platform::write_text(table_file, assets::glyph_table_json(out.table))) { error = "cannot write the glyph table " + table_file; return false; }
    if (!platform::write_file(list_file, assets::write_glyph_list(out.list))) { error = "cannot write the glyph list " + list_file; return false; }
    return true;
}

}  // namespace jage::build::detail
