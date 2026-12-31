// The voices of a localisation source: which clip speaks a line in which language, and what is missing (manual 12, "Voices").
#include <algorithm>
#include <set>

#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/text/language.hpp"
#include "jage/text/parameters.hpp"
#include "jage/ui/loc_tools.hpp"

namespace jage::ui {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using text::LanguageTable;
using text::LocalizationSource;
using text::TermEntry;

constexpr std::string_view kSoundEndings[] = {".wav", ".flac", ".ogg", ".mp3"};

std::string replaced(std::string text, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) text.replace(at, from.size(), to);
    return text;
}
std::string file_of(std::string_view pattern, std::string_view language, std::string_view term) {
    std::string flat(term);
    std::ranges::replace(flat, '/', '_');
    return replaced(replaced(replaced(std::string(pattern), "{language}", language), "{term}", term), "{name}", flat);
}
// the pattern's folder before its first placeholder, below assets/
std::string folder_of(std::string_view pattern) {
    const std::string_view fixed = pattern.substr(0, std::min(pattern.find('{'), pattern.size()));
    const std::size_t slash = fixed.rfind('/');
    return slash == std::string_view::npos ? std::string() : std::string(fixed.substr(0, slash));
}
bool sound_file(std::string_view path) {
    std::string ending(platform::extension(path));
    for (char& c : ending) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return std::ranges::find(kSoundEndings, ending) != std::end(kSoundEndings);
}
// the pattern as a path below the project's assets/, folded; false for one that climbs out, is absolute or goes through a link that leads out
bool checked_pattern(const platform::ResolvedRoot& root, std::string_view pattern, std::string& folded, std::string& error) {
    std::string full;
    if (assets::project_file(root, pattern, full, error) && platform::fold_relative(pattern, folded, error, platform::FolderItself::Refused)) return true;
    error = "the pattern is a path below assets/: " + error;
    return false;
}
// The files clips lie in: an asset id through the manifest, a path below assets/. Nothing outside the project is looked at.
struct ClipFiles {
    explicit ClipFiles(std::string_view project) : root(std::string(project)) {
        std::string full, ignored;
        has_manifest = assets::manifest_file(root, full, ignored) && manifest.load(full);
    }
    [[nodiscard]] std::string path(const std::string& clip) const {
        const assets::AssetId id = assets::AssetId::parse(clip);
        if (!id.valid()) return clip;
        const assets::ManifestEntry* e = has_manifest ? manifest.find(id) : nullptr;
        return e != nullptr && !e->missing ? e->path : std::string();
    }
    [[nodiscard]] std::string file(const std::string& relative) const {  // empty: it has none
        std::string full, ignored;
        return !relative.empty() && assets::project_file(root, relative, full, ignored) && platform::exists(full) ? full : std::string();
    }
    platform::ResolvedRoot root;
    assets::Manifest manifest;
    bool has_manifest = false;
};
// every sound file below assets/<folder>, by its path under assets/
void collect_sounds(const std::string& assets, const std::string& folder, std::set<std::string, std::less<>>& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder.empty() ? assets : platform::join(assets, folder), entries)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string path = folder.empty() ? e.name : folder + "/" + e.name;
        if (e.directory) { if (!e.link) collect_sounds(assets, path, out); }
        else if (sound_file(path)) out.insert(path);
    }
}

const TermEntry* entry_of(const LocalizationSource& source, std::string_view language, std::string_view term) {
    const LanguageTable* t = source.table(language);
    return t != nullptr ? t->find(term) : nullptr;
}
// a text term somebody speaks: marked so, or with a clip in any language
bool line(const LocalizationSource& source, const text::TermDefinition& term) {
    if (term.type != text::TermType::Text) return false;
    return term.voiced || std::ranges::any_of(source.languages, [&](const text::LanguageDefinition& l) { const TermEntry* e = entry_of(source, l.code, term.key); return e != nullptr && !e->voice.clip.empty(); });
}
}  // namespace

bool voice_report(const LocalizationSource& source, std::string_view project, VoiceReport& report, std::string& error, std::string_view language, std::string_view pattern) {
    report = {};
    const ClipFiles files(project);
    std::string folded;
    if (!checked_pattern(files.root, pattern, folded, error)) return false;
    std::set<std::string, std::less<>> sounds, named;
    collect_sounds(platform::join(project, "assets"), folder_of(folded), sounds);
    std::vector<const text::TermDefinition*> lines;
    for (const text::TermDefinition& t : source.terms) if (line(source, t)) lines.push_back(&t);
    for (const text::LanguageDefinition& l : source.languages) {
        std::vector<VoiceIssue> issues;
        VoiceCoverage c{l.code, lines.size(), 0, 0, 0, 0, 0};
        for (const text::TermDefinition* t : lines) {
            const TermEntry* e = entry_of(source, l.code, t->key);
            const std::string clip = e != nullptr ? e->voice.clip : std::string();
            if (clip.empty()) {
                ++c.no_clip;
                issues.push_back({"no_clip", t->key, l.code, ""});
                continue;
            }
            ++c.bound;
            const std::string path = files.path(clip);
            if (!path.empty()) named.insert(path);
            if (files.file(path).empty()) {
                ++c.no_file;
                issues.push_back({"no_file", t->key, l.code, clip});
            }
            if (e->value.empty()) {
                ++c.no_text;
                issues.push_back({"no_text", t->key, l.code, clip});
            } else if (!e->voice.text.empty() && e->voice.text != text::voice_text_hash(e->value)) {
                ++c.outdated;
                issues.push_back({"outdated", t->key, l.code, clip});
            }
            if (!text::parameter_referenced_names(e->value).empty()) issues.push_back({"parameters", t->key, l.code, clip});
        }
        if (!l.enabled || (!language.empty() && !text::language_equal(l.code, language))) continue;
        // a language nobody recorded is one row of the summary, its lines are listed when it is asked for
        if (c.bound != 0 || !language.empty()) report.issues.insert(report.issues.end(), std::make_move_iterator(issues.begin()), std::make_move_iterator(issues.end()));
        report.languages.push_back(std::move(c));
    }
    if (language.empty())
        for (const std::string& s : sounds) if (!named.contains(s)) report.issues.push_back({"no_line", "", "", s});
    return true;
}

Value voice_report_json(const VoiceReport& report) {
    Array languages, issues;
    const auto count = [](std::size_t n) { return Value(static_cast<std::int64_t>(n)); };
    for (const VoiceCoverage& c : report.languages)
        languages.emplace_back(Object{{"language", Value(c.language)}, {"lines", count(c.lines)}, {"bound", count(c.bound)}, {"no_clip", count(c.no_clip)}, {"no_file", count(c.no_file)}, {"no_text", count(c.no_text)}, {"outdated", count(c.outdated)}});
    for (const VoiceIssue& i : report.issues) issues.emplace_back(Object{{"kind", Value(i.kind)}, {"term", Value(i.term)}, {"language", Value(i.language)}, {"clip", Value(i.clip)}});
    return Value(Object{{"languages", Value(std::move(languages))}, {"issues", Value(std::move(issues))}});
}

namespace {
void set_voice(LocalizationSource& source, const std::string& term, std::string_view language, std::string clip) {
    TermEntry& e = source.table(language)->entry(term);
    e.voice = {std::move(clip), e.value.empty() ? std::string() : text::voice_text_hash(e.value)};
    source.define(term).voiced = true;
}
}  // namespace

bool bind_voice(LocalizationSource& source, std::string_view project, std::string_view term, std::string_view language, std::string_view clip, std::string& error) {
    if (source.term(term) == nullptr) { error = "no term " + std::string(term); return false; }
    LanguageTable* table = source.table(language);
    if (table == nullptr) { error = "no language " + std::string(language); return false; }
    const text::TermDefinition& t = *source.term(term);
    if (t.type != text::TermType::Text) { error = t.key + " is no text term"; return false; }
    if (clip.empty()) {
        if (table->find(t.key) != nullptr) table->entry(t.key).voice = {};
        return true;
    }
    if (!assets::AssetId::parse(clip).valid()) {
        std::string full;
        if (!assets::project_file(platform::ResolvedRoot{std::string(project)}, clip, full, error)) { error = "the clip is an asset id or a path below assets/: " + error; return false; }
    }
    set_voice(source, std::string(t.key), language, std::string(clip));
    return true;
}

bool scan_voices(LocalizationSource& source, std::string_view project, std::string_view pattern, bool accept, VoiceScan& out, std::string& error) {
    if (pattern.find("{language}") == std::string_view::npos || (pattern.find("{term}") == std::string_view::npos && pattern.find("{name}") == std::string_view::npos)) {
        error = "the pattern " + std::string(pattern) + " needs {language} and {term} (or {name}, the term with _ for /)";
        return false;
    }
    const ClipFiles files(project);
    std::string folded;
    if (!checked_pattern(files.root, pattern, folded, error)) return false;
    std::set<std::string, std::less<>> sounds;
    collect_sounds(platform::join(project, "assets"), folder_of(folded), sounds);
    for (const text::TermDefinition& t : source.terms) {
        if (t.type != text::TermType::Text) continue;
        for (const text::LanguageDefinition& l : source.languages) {
            const std::string stem = file_of(folded, l.code, t.key);
            for (const std::string_view ending : kSoundEndings) {
                const std::string file = stem + std::string(ending);
                if (!sounds.contains(file)) continue;
                const std::string here = files.file(file);
                if (here.empty()) continue;
                const TermEntry* e = entry_of(source, l.code, t.key);
                const std::string has = e != nullptr ? files.file(files.path(e->voice.clip)) : std::string();
                // another file somebody chose stays; the same one, by path or by id, takes today's text only when told
                if (!has.empty() && (has != here || !accept)) { ++out.kept; break; }
                out.bound.push_back({t.key, l.code, has.empty() ? file : e->voice.clip});
                break;
            }
        }
    }
    for (const VoiceScan::Binding& b : out.bound) set_voice(source, b.term, b.language, b.clip);
    return true;
}

bool voice_track(const TermEntry& entry, std::string_view language, std::string_view project, assets::SpeechTrack& out, std::string& error) {
    const ClipFiles files(project);
    std::string path = entry.voice.clip, file;
    if (const assets::AssetId id = assets::AssetId::parse(path); id.valid()) {
        path = files.path(path);
        if (path.empty()) { error = "no asset " + entry.voice.clip; return false; }
    }
    if (!assets::project_file(files.root, path, file, error)) return false;
    assets::DerivationCache cache(platform::join(platform::join(project, "cache"), "derived"));
    return assets::derive_speech_file(file, {entry.value, language, entry.value, language}, cache, out, error);
}

}  // namespace jage::ui
