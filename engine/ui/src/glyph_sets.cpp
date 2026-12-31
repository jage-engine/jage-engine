#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/text_layout.hpp"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"
#include "jage/text/rtl.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"

namespace jage::ui {
namespace {

bool common_script(std::string_view s) noexcept { return s == "Zyyy" || s == "Zinh" || s == "Zzzz"; }

// One string as the layout shapes it: bidi shaping and mirroring applied, cut into runs of one script.
void add_runs(std::string_view s, const char* language, std::set<std::tuple<std::u32string, std::string, std::string>>& out) {
    if (s.empty()) return;
    text::RtlTextProcessor proc;
    proc.options.rich_text = true;
    proc.prepare(s);
    std::u32string run;
    std::string script = "Zyyy";
    const auto flush = [&] {
        if (!run.empty()) out.emplace(run, common_script(script) ? std::string("DFLT") : script, language);
        run.clear();
        script = "Zyyy";
    };
    for (int u = 0; u < proc.unit_count(); ++u) {
        if (proc.unit_deleted(u)) continue;
        char32_t cp = proc.unit_code_point(u);
        if (cp == '\n' || cp == '\r' || text::is_directional_formatting(cp)) continue;
        if ((proc.unit_level(u) & 1) != 0) cp = text::mirror(cp);
        const std::string_view sc = text::script_code(cp);
        if (!common_script(sc) && !common_script(script) && sc != script) flush();
        if (!common_script(sc)) script = std::string(sc);
        run.push_back(cp);
    }
    flush();
}

void source_runs(const text::LocalizationSource& source, std::set<std::tuple<std::u32string, std::string, std::string>>& out) {
    for (const auto& [code, table] : source.tables) {
        const char* language = text::opentype_language(code);
        for (const auto& [key, e] : table.entries()) {
            add_runs(e.value, language, out);
            for (const text::PluralForm& f : e.plurals) add_runs(f.text, language, out);
            for (const text::PluralForm& f : e.ordinals) add_runs(f.text, language, out);
            for (const text::SpecializedValue& v : e.specializations) {
                add_runs(v.value, language, out);
                for (const text::PluralForm& f : v.plurals) add_runs(f.text, language, out);
                for (const text::PluralForm& f : v.ordinals) add_runs(f.text, language, out);
            }
        }
    }
}

}  // namespace

std::vector<std::string> localization_folders(const std::string& project_root) {
    const std::string dir = platform::join(project_root, "localization");
    std::vector<std::string> folders;
    if (platform::exists(platform::join(dir, "source.json"))) folders.push_back("localization");
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(dir, entries)) {
        std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
        for (const platform::FileInfo& e : entries) if (e.directory && platform::exists(platform::join(platform::join(dir, e.name), "source.json"))) folders.push_back("localization/" + e.name);
    }
    return folders;
}

std::vector<assets::GlyphRun> localization_glyph_runs(const std::string& project_root) {
    std::set<std::tuple<std::u32string, std::string, std::string>> runs;
    for (const std::string& f : localization_folders(project_root)) {
        text::LocalizationSource source;
        std::string error;
        if (source.load(platform::join(project_root, f), error)) source_runs(source, runs);
    }
    std::vector<assets::GlyphRun> out;
    out.reserve(runs.size());
    for (const auto& [t, script, language] : runs) out.push_back(assets::GlyphRun{t, script, language, script != "Arab"});
    return out;
}

std::vector<std::string> localization_languages(const std::string& project_root) {
    std::set<std::string> codes;
    for (const std::string& f : localization_folders(project_root)) {
        text::LocalizationSource source;
        std::string error;
        if (!source.load(platform::join(project_root, f), error)) continue;
        for (const text::LanguageDefinition& l : source.languages) if (l.enabled && !l.code.empty()) codes.insert(l.code);
    }
    return {codes.begin(), codes.end()};
}

std::vector<LocalizedString> localization_strings(const std::string& project_root) {
    std::vector<LocalizedString> out;
    for (const std::string& f : localization_folders(project_root)) {
        text::LocalizationSource source;
        std::string error;
        if (!source.load(platform::join(project_root, f), error)) continue;
        for (const auto& [code, table] : source.tables) {
            if (const text::LanguageDefinition* l = source.language(code); l != nullptr && !l->enabled) continue;
            for (const auto& [key, e] : table.entries()) {
                const auto add = [&](const std::string& t) { if (!t.empty()) out.push_back(LocalizedString{f, code, key, t}); };
                add(e.value);
                for (const text::PluralForm& p : e.plurals) add(p.text);
                for (const text::PluralForm& p : e.ordinals) add(p.text);
                for (const text::SpecializedValue& v : e.specializations) {
                    add(v.value);
                    for (const text::PluralForm& p : v.plurals) add(p.text);
                    for (const text::PluralForm& p : v.ordinals) add(p.text);
                }
            }
        }
    }
    return out;
}

ProjectGlyphSets::ProjectGlyphSets(std::string project_root, std::string default_fonts_dir)
    : root_(std::move(project_root)), fonts_(std::move(default_fonts_dir)), made_(platform::folder_time()) {}

void ProjectGlyphSets::read_built_table() {
    table_revision_ = platform::mount_revision(root_);
    table_ = assets::GlyphTable{};
    built_ = false;
    // a built client: its table names every set; one that does not read is one Error and no set is taken from it
    for (const std::string& file : assets::part_files(root_, assets::kGlyphTablePath)) {
        std::string text, error;
        if (!platform::read_text(file, text)) continue;
        built_ = true;
        assets::GlyphTable part;
        if (!assets::parse_glyph_table(text, part, error)) {
            core::emit(core::Severity::Error, "ui", file.substr(std::min(file.size(), root_.size() + 1)) + " " + error + ": the fonts' glyphs are rasterised on demand");
            continue;
        }
        const auto twice = std::ranges::find_if(part.sets, [&](const assets::GlyphTableEntry& e) {
            return std::ranges::any_of(table_.sets, [&](const assets::GlyphTableEntry& t) { return t.file == e.file && t.face == e.face; });
        });
        if (twice != part.sets.end()) {
            core::emit(core::Severity::Error, "ui", file.substr(std::min(file.size(), root_.size() + 1)) + " holds the set of " + twice->file + " face " + std::to_string(twice->face) + " a second time: its sets are not taken");
            continue;
        }
        table_.sets.insert(table_.sets.end(), part.sets.begin(), part.sets.end());
    }
    std::ranges::stable_sort(table_.sets, [](const assets::GlyphTableEntry& a, const assets::GlyphTableEntry& b) { return a.file < b.file || (a.file == b.file && a.face < b.face); });
}

void ProjectGlyphSets::prepare() {
    if (prepared_) {
        if (read_only_ && platform::mount_revision(root_) != table_revision_) read_built_table();
        return;
    }
    prepared_ = true;
    cache_ = std::make_unique<assets::DerivationCache>(platform::join(root_, "cache/derived"), std::string_view(), assets::derivation_cache_max_bytes_for_project(root_));
    if (cache_->read_only()) {
        read_only_ = true;
        read_built_table();
        return;
    }
}

// The project's own texts and recorded glyphs: read by the first face that asks for its set, never by the set of fonts being made.
void ProjectGlyphSets::read_texts() {
    std::call_once(texts_, [this] {
        std::vector<std::uint8_t> bytes;
        std::string error;
        if (platform::read_file(platform::join(root_, std::string(assets::kGlyphListPath)), bytes) && !assets::read_glyph_list(bytes, recorded_, error)) recorded_.clear();
        runs_ = localization_glyph_runs(root_);
    });
}

std::uint64_t ProjectGlyphSets::derived() {
    std::lock_guard lock(mutex_);
    return cache_ != nullptr ? cache_->misses() : 0;
}

bool ProjectGlyphSets::built() const { return built_; }

void ProjectGlyphSets::name_default_faces(FontSet& set) {
    std::lock_guard lock(mutex_);
    prepare();
    if (!built_) return;
    for (std::size_t i = 0; i < set.count(); ++i) {
        FontFace& f = set.face(i);
        core::Sha256 known;
        if (f.source_path().empty() || f.font_hash(known)) continue;
        const std::string file = "fonts/" + std::string(platform::file_name(f.source_path()));
        const auto it = std::find_if(table_.sets.begin(), table_.sets.end(), [&](const assets::GlyphTableEntry& e) { return e.file == file && e.face == 0; });
        if (it != table_.sets.end()) f.set_font_hash(it->font);
    }
}

bool ProjectGlyphSets::set_for(const std::string& path, const assets::Font& font, const core::Sha256& hash, assets::GlyphPageSet& out, const assets::GlyphPageParams& params) {
    if (font.pixel_cell() > 0 || platform::closed_since(root_, made_)) return false;
    std::vector<std::uint16_t> glyphs;
    {
        std::lock_guard lock(mutex_);
        prepare();
        if (built_) {
            for (const assets::GlyphTableEntry& e : table_.sets) {
                if (e.font != hash || e.face != 0) continue;
                std::vector<std::uint8_t> bytes;
                std::string error;
                assets::GlyphPageSet candidate;
                if (!cache_->read(e.key, bytes) || !assets::read_glyph_pages(bytes, candidate, error) || !(candidate.font_hash == hash)) {
                    core::emit(core::Severity::Error, "ui", "the glyph pages of " + path + " (" + e.key.hex() + ") do not read" + (error.empty() ? std::string() : ": " + error));
                    continue;
                }
                if (candidate.page_size != params.page_size || candidate.sdf_size != params.sdf_size || candidate.radius != params.radius ||
                    (font.has_color() && candidate.color_size != params.color_size))
                    continue;
                out = std::move(candidate);
                return true;
            }
            return false;
        }
    }
    read_texts();
    const bool project = !(fonts_.size() > 0 && path.starts_with(fonts_));
    glyphs = assets::glyph_set_list(font, assets::glyph_font_id(hash), project && assets::glyph_set_whole(font), recorded_, runs_);
    std::string error;
    if (assets::derive_glyph_pages(*cache_, font, hash, 0, glyphs, params, out, error)) {
        if (out.records.size() < glyphs.size()) {
            assets::GlyphPageKind full = assets::GlyphPageKind::Sdf;
            (void)assets::glyph_set_cut(font, out, glyphs, params, full);
            core::emit(core::Severity::Warning, "ui", assets::glyph_cap_warning(path, out.records.size(), glyphs.size(), full));
        }
        return true;
    }
    core::emit(core::Severity::Warning, "ui", "the glyph pages of " + path + " do not derive: " + error);
    return false;
}

}  // namespace jage::ui
