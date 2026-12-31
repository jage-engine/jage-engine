#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/sha256.hpp"

// The glyph page sets of a project's fonts at run time (manual 13, "Glyph pages").
namespace jage::ui {

class FontSet;

// The strings of a project's localisation tables as runs per script, each with its table's OpenType language, without repeats.
[[nodiscard]] std::vector<assets::GlyphRun> localization_glyph_runs(const std::string& project_root);
// The project's localisation sources: localization/ when it holds a source.json, then each folder below it that does, in name order.
[[nodiscard]] std::vector<std::string> localization_folders(const std::string& project_root);
// The enabled languages of those sources, sorted, each once.
[[nodiscard]] std::vector<std::string> localization_languages(const std::string& project_root);
// Every text of an enabled language's table: values, plural and ordinal forms and specialisations, with source folder and key.
struct LocalizedString { std::string source, language, key, text; };
[[nodiscard]] std::vector<LocalizedString> localization_strings(const std::string& project_root);

// A face's set from a built client's glyph table, else derived through the project's cache/derived. Any thread.
class ProjectGlyphSets {
public:
    ProjectGlyphSets(std::string project_root, std::string default_fonts_dir);
    // False when the face has no set (a pixel face, a table without it, a derivation that fails, a project closed since: its glyphs are made on demand).
    [[nodiscard]] bool set_for(const std::string& path, const assets::Font& font, const core::Sha256& hash, assets::GlyphPageSet& out, const assets::GlyphPageParams& params);
    [[nodiscard]] std::uint64_t derived();  // the sets this object made because the cache lacked them
    [[nodiscard]] bool built() const;  // a built client's table answers
    // A built client's default faces not read yet learn their file hash from the table, so a per-user record of one starts its read.
    void name_default_faces(FontSet& set);
private:
    void prepare();
    void read_texts();
    void read_built_table();  // the table and its sealed parts at the mount's revision
    std::mutex mutex_;
    bool prepared_ = false, built_ = false, read_only_ = false;
    std::uint64_t table_revision_ = 0;
    std::string root_, fonts_;
    std::uint64_t made_;  // when, among the closings of projects
    std::unique_ptr<assets::DerivationCache> cache_;
    assets::GlyphTable table_;
    std::once_flag texts_;  // what the next two hold is read once and only read after that
    std::vector<assets::GlyphUse> recorded_;
    std::vector<assets::GlyphRun> runs_;
};

}  // namespace jage::ui
