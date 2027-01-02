// Localisation panel and loc.* editor commands for project string tables (manual 12, "The editor: Localisation panel").
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "held_prefabs.hpp"
#include "edit_step.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/language.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/loc_tools.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kTermTypes[] = {"text", "font", "image", "audio", "prefab", "material", "mesh", "video", "child", "object"};

bool single_segment(std::string_view raw, std::string& folded, std::string& error) {
    std::string fold_err;
    if (!platform::fold_relative(raw, folded, fold_err) || folded.empty() || folded == "." || folded == ".." ||
        folded.find('/') != std::string::npos || folded.find('\\') != std::string::npos) {
        error = "invalid localisation source name: " + std::string(raw);
        return false;
    }
    return true;
}

bool check_project_loc_setting(Session& s, std::string& default_source, std::string& error) {
    default_source.clear();
    if (!s.has_project()) { error = "no project open"; return false; }
    if (s.project() == nullptr) return true;
    const Value* v = s.project()->settings().find("localization");
    if (v == nullptr || v->type() != Type::String || v->as_string().empty()) return true;
    std::string folded, fold_err;
    if (!platform::fold_relative(v->as_string(), folded, fold_err)) {
        error = "the setting localization names " + v->as_string() + ", but the runtime and build load only localization/ and direct localization/<name>/ sources";
        return false;
    }
    if (folded == "localization") return true;
    if (folded.starts_with("localization/")) {
        const std::string_view sub = std::string_view(folded).substr(13);
        if (!sub.empty() && sub.find('/') == std::string_view::npos) {
            default_source = std::string(sub);
            return true;
        }
    }
    error = "the setting localization names " + v->as_string() + ", but the runtime and build load only localization/ and direct localization/<name>/ sources";
    return false;
}

bool resolve_loc_source(Session& s, std::string_view source_arg, std::string& source_name, std::string& folder_rel, std::string& folder_abs, std::string& error) {
    std::string default_source;
    if (!check_project_loc_setting(s, default_source, error)) return false;
    source_name.clear();
    if (!source_arg.empty()) {
        if (!single_segment(source_arg, source_name, error)) return false;
    } else {
        source_name = default_source;
    }
    folder_rel = source_name.empty() ? "localization" : "localization/" + source_name;
    const auto root = s.resolved_root();
    if (root == nullptr || !root->inside(folder_rel, folder_abs, error)) {
        error = folder_rel + " is not inside the project: " + error;
        return false;
    }
    return true;
}

std::vector<std::string> discover_loc_sources(const platform::ResolvedRoot& root) {
    std::vector<std::string> sources;
    std::string root_abs, ignore_err;
    if (!root.inside("localization", root_abs, ignore_err) || !platform::is_directory(root_abs)) return sources;
    std::string root_file;
    if (root.inside("localization/source.json", root_file, ignore_err) && platform::exists(root_file)) sources.emplace_back("");
    std::vector<platform::FileInfo> entries;
    std::vector<std::string> subs;
    if (platform::list_directory(root_abs, entries)) {
        for (const platform::FileInfo& e : entries) {
            if (!e.directory) continue;
            std::string sub_src;
            if (root.inside("localization/" + e.name + "/source.json", sub_src, ignore_err) && platform::exists(sub_src))
                subs.push_back(e.name);
        }
    }
    std::sort(subs.begin(), subs.end());
    for (std::string& sub : subs) sources.push_back(std::move(sub));
    return sources;
}

bool valid_language_code(std::string_view raw, std::string& norm, std::string& error) {
    norm = text::language_normalize(raw);
    if (norm.empty()) { error = "language code is empty"; return false; }
    std::string folded, fold_err;
    if (!platform::fold_relative(norm, folded, fold_err) || folded != norm || norm.find('/') != std::string::npos || norm.find('\\') != std::string::npos) {
        error = "invalid language code: " + std::string(raw);
        return false;
    }
    return true;
}

bool load_source_bounded(const platform::ResolvedRoot& root, std::string_view folder_rel, text::LocalizationSource& out, std::string& error) {
    std::string folder_abs, src_abs;
    if (!root.inside(folder_rel, folder_abs, error)) return false;
    if (!root.inside(std::string(folder_rel) + "/source.json", src_abs, error)) return false;
    if (!out.load(folder_abs, error)) return false;
    for (const text::LanguageDefinition& l : out.languages) {
        std::string lang_abs, lang_err;
        if (!root.inside(std::string(folder_rel) + "/" + l.code + ".json", lang_abs, lang_err)) {
            error = "refused " + std::string(folder_rel) + "/" + l.code + ".json: " + lang_err;
            return false;
        }
    }
    return true;
}

std::vector<std::string> project_scan_paths(const platform::ResolvedRoot& root) {
    std::vector<std::string> paths;
    for (const char* sub : {"assets", "scenes", "prefabs", "source", "ui"}) {
        std::string abs, err;
        if (root.inside(sub, abs, err) && platform::is_directory(abs)) paths.push_back(std::move(abs));
    }
    return paths;
}

// Merge term definitions across all discovered project sources so usage validation sees sub-folder terms.
text::LocalizationSource merged_project_terms(const platform::ResolvedRoot& root, const text::LocalizationSource& active, std::string_view active_source) {
    text::LocalizationSource merged;
    merged.terms = active.terms;
    std::string err;
    for (const std::string& name : discover_loc_sources(root)) {
        if (name == active_source) continue;
        const std::string rel = name.empty() ? "localization" : "localization/" + name;
        text::LocalizationSource other;
        if (!load_source_bounded(root, rel, other, err)) continue;
        for (const text::TermDefinition& td : other.terms) {
            if (merged.term(td.key) == nullptr) merged.terms.push_back(td);
        }
    }
    return merged;
}

std::string to_lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

Value issues_json(const std::vector<ui::ValidationIssue>& issues, int& error_count, int& warning_count) {
    Array arr;
    error_count = 0;
    warning_count = 0;
    for (const ui::ValidationIssue& i : issues) {
        if (i.severity > 1) ++error_count;
        else ++warning_count;
        arr.emplace_back(Object{{"term", Value(i.term)}, {"language", Value(i.language)}, {"message", Value(i.message)}, {"severity", Value(i.severity > 1 ? "error" : "warning")}});
    }
    return Value(std::move(arr));
}

void add_usages(Object& out, const text::LocalizationSource& src, const std::string& source_name, const platform::ResolvedRoot& root) {
    const text::LocalizationSource merged = merged_project_terms(root, src, source_name);
    const ui::UsageReport report = ui::scan_usages(merged, project_scan_paths(root));
    Array usages, missing, unused;
    for (const ui::TermUsage& u : report.usages)
        usages.emplace_back(Object{{"term", Value(u.term)}, {"file", Value(u.file)}, {"line", Value(static_cast<std::int64_t>(u.line))}, {"kind", Value(u.kind)}});
    for (const std::string& m : report.missing) missing.emplace_back(m);
    for (const std::string& u : report.unused) unused.emplace_back(u);
    out.emplace_back("usages", Value(std::move(usages)));
    out.emplace_back("missing_terms", Value(std::move(missing)));
    out.emplace_back("unused_terms", Value(std::move(unused)));
}

Value source_status_json(const text::LocalizationSource& src, const std::string& source_name, const std::string& folder_rel, bool include_validate, bool include_scan, const platform::ResolvedRoot& root) {
    Array langs;
    for (const text::LanguageDefinition& l : src.languages) {
        std::size_t missing = 0;
        const text::LanguageTable* t = src.table(l.code);
        for (const text::TermDefinition& td : src.terms) {
            const text::TermEntry* e = t != nullptr ? t->find(td.key) : nullptr;
            if (e == nullptr || !e->has_content()) ++missing;
        }
        Array fb;
        for (const std::string& f : l.fallbacks) fb.emplace_back(f);
        langs.emplace_back(Object{
            {"code", Value(l.code)},
            {"name", Value(l.name)},
            {"native_name", Value(l.native_name)},
            {"right_to_left", Value(l.right_to_left)},
            {"enabled", Value(l.enabled)},
            {"fallbacks", Value(std::move(fb))},
            {"missing", Value(static_cast<std::uint64_t>(missing))},
        });
    }
    Array terms;
    for (const text::TermDefinition& td : src.terms) {
        Object vals, clips;
        for (const text::LanguageDefinition& l : src.languages) {
            const text::LanguageTable* t = src.table(l.code);
            const text::TermEntry* e = t != nullptr ? t->find(td.key) : nullptr;
            vals.emplace_back(l.code, Value(e != nullptr ? e->value : std::string()));
            if (e != nullptr && !e->voice.clip.empty()) clips.emplace_back(l.code, Value(e->voice.clip));
        }
        terms.emplace_back(Object{
            {"key", Value(td.key)},
            {"type", Value(std::string(text::term_type_name(td.type)))},
            {"description", Value(td.description)},
            {"category", Value(td.category)},
            {"max_length", Value(static_cast<std::int64_t>(td.max_length))},
            {"translations", Value(std::move(vals))},
            {"voiced", Value(td.voiced || !clips.empty())},
            {"speaker", Value(td.speaker)},
            {"voices", Value(std::move(clips))},
        });
    }
    Array sources_arr;
    for (const std::string& d : discover_loc_sources(root)) sources_arr.emplace_back(d);
    Object out{
        {"exists", Value(true)},
        {"source", Value(source_name)},
        {"folder", Value(folder_rel)},
        {"sources", Value(std::move(sources_arr))},
        {"base_language", Value(src.base_language)},
        {"languages", Value(std::move(langs))},
        {"terms", Value(std::move(terms))},
    };
    if (include_validate) {
        int errors = 0, warnings = 0;
        out.emplace_back("issues", issues_json(ui::validate_source(src), errors, warnings));
        out.emplace_back("errors", Value(static_cast<std::int64_t>(errors)));
        out.emplace_back("warnings", Value(static_cast<std::int64_t>(warnings)));
    }
    if (include_scan) {
        add_usages(out, src, source_name, root);
    }
    return Value(std::move(out));
}

bool apply_translation_entry(text::LocalizationSource& src, const std::string& key, const std::string& lang_code, const std::string& text_value, bool skip_empty_absent, std::string& error) {
    if (skip_empty_absent && text_value.empty()) {
        text::LanguageTable* existing_table = src.table(lang_code);
        if (existing_table == nullptr) return true;
        const auto it = existing_table->entries().find(key);
        if (it == existing_table->entries().end()) return true;
        if (it->second.plurals.empty() && it->second.ordinals.empty() && it->second.specializations.empty() && it->second.voice.clip.empty()) {
            existing_table->entries().erase(it);
        } else {
            it->second.value.clear();
        }
        return true;
    }
    if (src.language(lang_code) == nullptr) (void)src.add_language(lang_code);
    text::LanguageTable* table = src.table(lang_code);
    if (table == nullptr) { error = "missing table for language " + lang_code; return false; }
    table->entry(key).value = text_value;
    return true;
}

// ---- the source a command works on ---------------------------------------------

// Read and changed without the session, so a window does it beside its frames.
struct Texts {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string name, rel, project;
    text::LocalizationSource src;
    std::string title, gone;  // of an edit: its undo step, none without a title, and a language file that goes with it
    struct File { std::string path, bytes; std::optional<core::ContentHash> was; };
    std::vector<File> files;  // what the edit writes: the files whose text it changes
    bool makes_step = true;
};
using TextWork = std::function<CommandResult(Texts&)>;

std::shared_ptr<Texts> texts_of(Session& s, const CommandArgs& a, std::string& error) {
    auto t = std::make_shared<Texts>();
    std::string abs;
    if (!resolve_loc_source(s, a.str("source"), t->name, t->rel, abs, error)) return nullptr;
    t->root = s.resolved_root();
    t->project = s.project_folder();
    if (t->root != nullptr) return t;
    error = "no project open";
    return nullptr;
}

bool stage_file(Texts& t, std::string path, std::string bytes, std::string& error) {
    std::string full, now;
    if (!t.root->inside(path, full, error)) return false;
    std::optional<core::ContentHash> was;
    if (platform::exists(full)) {
        if (!platform::read_text(full, now)) { error = "cannot read " + path; return false; }
        if (now == bytes) return true;
        was = core::content_hash(now);
    }
    t.files.push_back({std::move(path), std::move(bytes), was});
    return true;
}

std::string table_file_code(const text::LocalizationSource& src, std::string_view code) {
    const text::LanguageDefinition* def = src.language(code);
    return def != nullptr && !def->code.empty() ? def->code : std::string(code);
}

bool stage_source(Texts& t, std::string& error) {
    for (const auto& [code, table] : t.src.tables) {
        std::string norm;
        if (!valid_language_code(table_file_code(t.src, code), norm, error)) return false;
    }
    bool staged = stage_file(t, t.rel + "/source.json", core::json::write(t.src.to_json()) + "\n", error);
    for (const auto& [code, table] : t.src.tables) {
        const std::string file_code = table_file_code(t.src, code);
        staged = staged && stage_file(t, t.rel + "/" + file_code + ".json", core::json::write(table.to_json()) + "\n", error);
    }
    return staged;
}

using TextThen = std::function<CommandResult(Session&)>;
// The staged files as one undo step, then `then`; in a window they are written beside the frames.
CommandResult write_texts(Session& s, const CommandArgs& a, const std::shared_ptr<Texts>& t, TextThen then) {
    if (t->files.empty() && t->gone.empty()) return then(s);
    if (!s.saves_beside()) {
        std::string error;
        EditStep step(s, t->title);
        for (const Texts::File& f : t->files) if (!step.write(f.path, f.bytes, f.was, error)) return CommandResult::fail("refused " + f.path + ": " + error);
        if (!t->gone.empty()) {
            std::string prev;
            std::optional<core::ContentHash> gone_hash;
            if (!read_guarded_file(s, t->gone, prev, gone_hash, error)) return CommandResult::fail(error);
            if (gone_hash.has_value() && !step.remove(t->gone, gone_hash, error)) return CommandResult::fail(error);
        }
        step.follow([](Session& at, bool) { at.touch("localisation"); });
        if (!t->makes_step) { if (!step.keep(error)) return CommandResult::fail(error); }
        else if (!step.done(error)) return CommandResult::fail(error);
        s.touch("localisation");
        return then(s);
    }
    FilePlan plan(t->title);
    for (Texts::File& f : t->files) plan.write(f.path, std::move(f.bytes), f.was);
    if (!t->gone.empty()) plan.remove(t->gone);
    plan.passing = !t->makes_step;
    return files_first(s, a.command, a, std::move(plan), [then = std::move(then)](Session& to, const scene::Result& r) {
        if (!r.ok) return CommandResult::fail(r.reason);
        to.touch("localisation");
        return then(to);
    });
}

CommandResult read_texts(Session& s, const CommandArgs& a, std::string title, TextWork work, std::function<CommandResult(Session&, CommandResult)> then = {}) {
    std::string error;
    const std::shared_ptr<Texts> t = texts_of(s, a, error);
    if (t == nullptr) return CommandResult::fail(error);
    return answer_beside(s, a, std::move(title), [t, work = std::move(work)] {
        std::string why;
        return load_source_bounded(*t->root, t->rel, t->src, why) ? work(*t) : CommandResult::fail(why);
    }, std::move(then));
}

// `change` edits the source and names the step; its answer is the command's once the files are in place.
CommandResult edit_texts(Session& s, const CommandArgs& a, TextWork change, bool fresh = false) {
    std::string error;
    const std::shared_ptr<Texts> t = texts_of(s, a, error);
    if (t == nullptr) return CommandResult::fail(error);
    const auto made = std::make_shared<CommandResult>();
    return looked_first(s, a.command, a, "Read " + t->rel, [t, made, fresh, change = std::move(change)] {
        std::string why;
        *made = fresh || load_source_bounded(*t->root, t->rel, t->src, why) ? change(*t) : CommandResult::fail(why);
        if (made->ok && !t->title.empty() && !stage_source(*t, why)) *made = CommandResult::fail(why);
    }, [t, made, a](Session& to) { return made->ok ? write_texts(to, a, t, [made](Session&) { return *made; }) : *made; });
}

CommandResult status_of(const Texts& t) { return CommandResult::success(source_status_json(t.src, t.name, t.rel, false, false, *t.root)); }

// ---- commands -----------------------------------------------------------------

CommandResult loc_status(Session& s, const CommandArgs& a) {
    std::string error;
    const std::shared_ptr<Texts> t = texts_of(s, a, error);
    if (t == nullptr) return CommandResult::fail(error);
    return answer_beside(s, a, "Read " + t->rel, [t, validate = a.flag("validate"), scan = a.flag("scan")] {
        std::string src_file, why;
        if (!t->root->inside(t->rel + "/source.json", src_file, why) || !platform::exists(src_file)) {
            Array sources_arr;
            for (const std::string& d : discover_loc_sources(*t->root)) sources_arr.emplace_back(d);
            return CommandResult::success(Value(Object{
                {"exists", Value(false)},
                {"source", Value(t->name)},
                {"folder", Value(t->rel)},
                {"sources", Value(std::move(sources_arr))},
                {"languages", Value(Array{})},
                {"terms", Value(Array{})},
            }));
        }
        if (!load_source_bounded(*t->root, t->rel, t->src, why)) return CommandResult::fail(why);
        return CommandResult::success(source_status_json(t->src, t->name, t->rel, validate, scan, *t->root));
    });
}

CommandResult loc_create(Session& s, const CommandArgs& a) {
    std::string base, error;
    if (!valid_language_code(a.str("base_language", "en"), base, error)) return CommandResult::fail(error);
    return edit_texts(s, a, [base, name = a.str("name")](Texts& t) {
        std::string src_file, ignored;
        if (t.root->inside(t.rel + "/source.json", src_file, ignored) && platform::exists(src_file)) return CommandResult::fail("localisation source already exists at " + t.rel);
        t.src.base_language = base;
        (void)t.src.add_language(base, name);
        t.title = "New Localisation Source";
        return status_of(t);
    }, true);
}

CommandResult loc_add_language(Session& s, const CommandArgs& a) {
    std::string error;
    std::string code;
    if (!valid_language_code(a.str("code"), code, error)) return CommandResult::fail(error);
    return edit_texts(s, a, [a, code](Texts& t) {
        std::string error;
        text::LocalizationSource& src = t.src;
        if (src.language(code) != nullptr) return CommandResult::fail("language " + code + " already exists");
        text::LanguageDefinition& lang = src.add_language(code, a.str("name"));
        if (const std::string native = a.str("native_name"); !native.empty()) lang.native_name = native;
        if (a.get("right_to_left") != nullptr) lang.right_to_left = a.flag("right_to_left");
        t.title = "Add Language " + code;
        return status_of(t);
    });
}

CommandResult loc_remove_language(Session& s, const CommandArgs& a) {
    std::string error;
    std::string code;
    if (!valid_language_code(a.str("code"), code, error)) return CommandResult::fail(error);
    return edit_texts(s, a, [a, code](Texts& t) {
        std::string error;
        text::LocalizationSource& src = t.src;
        if (text::language_equal(code, src.base_language)) return CommandResult::fail("cannot remove base language " + src.base_language);
        const auto it = std::find_if(src.languages.begin(), src.languages.end(), [&](const text::LanguageDefinition& l) { return text::language_equal(l.code, code); });
        if (it == src.languages.end()) return CommandResult::fail("unknown language " + code);
        const std::string exact = it->code;
        std::string lang_file;
        if (!t.root->inside(t.rel + "/" + exact + ".json", lang_file, error))
            return CommandResult::fail("refused " + t.rel + "/" + exact + ".json: " + error);
        src.languages.erase(it);
        std::erase_if(src.tables, [&](const auto& kv) { return text::language_equal(kv.first, exact); });
        for (text::LanguageDefinition& other : src.languages) {
            std::erase_if(other.fallbacks, [&](const std::string& fb) { return text::language_equal(fb, exact); });
        }
        t.title = "Remove Language " + exact;
        t.gone = t.rel + "/" + exact + ".json";
        return status_of(t);
    });
}

CommandResult loc_set(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string key = a.str("term");
    if (key.empty()) return CommandResult::fail("term is required");
    return edit_texts(s, a, [a, key](Texts& t) {
        std::string error;
        text::LocalizationSource& src = t.src;
        text::TermDefinition& def = src.define(key);
        if (const std::string type = a.str("type"); !type.empty()) {
            text::TermType parsed = text::TermType::Text;
            if (!text::parse_term_type(type, parsed)) return CommandResult::fail("unknown term type " + type);
            def.type = parsed;
        }
        if (a.get("description") != nullptr) def.description = a.str("description");
        if (a.get("category") != nullptr) def.category = a.str("category");
        if (a.get("max_length") != nullptr) {
            std::uint64_t ml = 0;
            if (!a.whole("max_length", 0, 0, 100000, ml, error)) return CommandResult::fail(error);
            def.max_length = static_cast<int>(ml);
        }
        if (const Value* translations = a.get("translations"); translations != nullptr) {
            if (translations->type() != Type::Object) return CommandResult::fail("translations must be a JSON object");
            for (const auto& [raw_lang, val] : translations->as_object()) {
                if (val.type() != Type::String) return CommandResult::fail("translation value must be text: " + raw_lang);
                std::string lang_code;
                if (!valid_language_code(raw_lang, lang_code, error)) return CommandResult::fail(error);
                if (!apply_translation_entry(src, key, lang_code, val.as_string(), true, error)) return CommandResult::fail(error);
            }
        }
        const bool has_text = a.get("text") != nullptr;
        const Value* plurals = a.get("plurals");
        if (has_text || plurals != nullptr || !a.str("language").empty()) {
            std::string lang_code;
            const std::string raw_lang = a.str("language", src.base_language);
            if (!valid_language_code(raw_lang, lang_code, error)) return CommandResult::fail(error);
            if (has_text && plurals == nullptr) {
                if (!apply_translation_entry(src, key, lang_code, a.str("text"), false, error)) return CommandResult::fail(error);
            } else {
                if (src.language(lang_code) == nullptr) (void)src.add_language(lang_code);
                text::LanguageTable* table = src.table(lang_code);
                if (table == nullptr) return CommandResult::fail("missing table for language " + lang_code);
                text::TermEntry& entry = table->entry(key);
                if (has_text) entry.value = a.str("text");
                if (plurals != nullptr) {
                    if (plurals->type() != Type::Object) return CommandResult::fail("plurals must be a JSON object");
                    entry.plurals.clear();
                    for (const auto& [pk, pv] : plurals->as_object()) {
                        if (pv.type() != Type::String) return CommandResult::fail("plural value must be text: " + pk);
                        entry.plurals.push_back({pk, pv.as_string()});
                    }
                }
            }
        }
        t.title = "Set Term " + key;
        return status_of(t);
    });
}

CommandResult loc_remove(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string key = a.str("term");
    if (key.empty()) return CommandResult::fail("term is required");
    return edit_texts(s, a, [a, key](Texts& t) {
        std::string error;
        text::LocalizationSource& src = t.src;
        if (!src.remove_term(key)) return CommandResult::fail("unknown term " + key);
        t.title = "Remove Term " + key;
        return status_of(t);
    });
}

struct TermRename {
    TermRename(std::string was, std::string is) : from(std::move(was)), to(std::move(is)) {}
    std::string from, to, error;
    std::vector<std::string> places;  // the files that use the term, below the project
    Array files;                      // the same by their full path
};

// The rename staged in the source and in the files that use the term; why not, when it cannot be.
std::string look_for_uses(Texts& t, TermRename& rename, bool update_refs) {
    const std::string &from = rename.from, &to = rename.to;
    text::LocalizationSource& src = t.src;
    std::string error;
    if (!load_source_bounded(*t.root, t.rel, src, error)) return error;
    if (src.term(from) == nullptr || src.term(to) != nullptr)
        return "cannot rename " + from + " to " + to + " (missing or taken)";

    struct Use { std::string path, text; };
    std::vector<Use> uses;

    if (update_refs) {
        const ui::UsageReport before = ui::scan_usages(src, project_scan_paths(*t.root));
        std::vector<std::string> candidate_files;
        for (const ui::TermUsage& u : before.usages) {
            if (u.kind == "speaker") continue;  // in the source itself, whose rename takes it along
            if (u.term == from && std::find(candidate_files.begin(), candidate_files.end(), u.file) == candidate_files.end())
                candidate_files.push_back(u.file);
        }
        const std::string patterns[] = {"loc=\"" + from + "\"", "\"loc:" + from + "\"", "\"$" + from + "\"", "(\"" + from + "\""};
        const std::string replacements[] = {"loc=\"" + to + "\"", "\"loc:" + to + "\"", "\"$" + to + "\"", "(\"" + to + "\""};
        for (const std::string& f : candidate_files) {
            std::string file_rel, verified;
            if (!t.root->relative_of(f, file_rel, error) || !t.root->inside(file_rel, verified, error))
                return "refused reference rewrite outside project (" + f + "): " + error;
            std::string text;
            if (!platform::read_text(verified, text)) continue;
            bool any = false;
            for (int i = 0; i < 4; ++i) {
                std::size_t pos = 0;
                while ((pos = text.find(patterns[i], pos)) != std::string::npos) {
                    text.replace(pos, patterns[i].size(), replacements[i]);
                    pos += replacements[i].size();
                    any = true;
                }
            }
            if (!any) continue;
            rename.places.push_back(file_rel);
            rename.files.emplace_back(verified);
            uses.push_back({std::move(file_rel), std::move(text)});
        }
    }

    if (!src.rename_term(from, to)) return "cannot rename " + from + " to " + to;
    t.title = "Rename Term " + from;
    if (!stage_source(t, error)) return error;
    for (Use& u : uses) if (!stage_file(t, std::move(u.path), std::move(u.text), error)) return error;
    return {};
}

CommandResult rename_term(Session& s, const CommandArgs& a, const std::shared_ptr<Texts>& t, const std::shared_ptr<TermRename>& rename) {
    std::vector<std::string> reload_docs;
    for (const std::string& file_rel : rename->places) {
        if (s.project() == nullptr) break;
        for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
            if (d == nullptr) continue;
            std::string doc_rel, doc_err;
            if (!s.project()->scene_relative(d->name, doc_rel, doc_err)) continue;
            if (file_rel == doc_rel || file_rel.starts_with(doc_rel + "/")) {
                if (d->dirty)
                    return CommandResult::fail("cannot rename term while open document " + d->name + " has unsaved edits; save or revert it first");
                if (std::find(reload_docs.begin(), reload_docs.end(), d->name) == reload_docs.end())
                    reload_docs.push_back(d->name);
            }
        }
    }
    // an open scene is read again, which ends its undo history: the way back is the rename the other way round
    t->makes_step = reload_docs.empty();
    const auto renamed = [reload_docs, rename](Session& in, const ReloadsRefused& refused) {
        const std::string &from = rename->from, &to = rename->to;
        if (!refused.empty()) return CommandResult::fail(refused.begin()->second);
        Object done{{"from", Value(from)}, {"to", Value(to)}, {"files_updated", Value(rename->files)}, {"undo", Value(reload_docs.empty())}};
        if (!reload_docs.empty()) {
            std::string scenes;
            for (const std::string& name : reload_docs) scenes += (scenes.empty() ? "" : ", ") + name;
            const std::string note = "Undo does not take this rename back, because it rewrote the open scene " + scenes + " and read it again. Rename " + to + " to " + from + " to go back.";
            done.emplace_back("undo_note", Value(note));
            in.log(core::Severity::Warning, "localisation", note);
        }
        return CommandResult::success(Value(std::move(done)));
    };
    return write_texts(s, a, t, [reload_docs, renamed, a](Session& in) {
        std::vector<std::string> open;
        for (const std::string& doc_name : reload_docs) {
            const OpenDocument* const d = in.document(doc_name);
            if (d != nullptr && d->dirty) in.log(core::Severity::Warning, "localisation", doc_name + " was edited while the rename ran, so its open version stays: its save asks which one to keep");
            else if (d != nullptr) open.push_back(doc_name);
        }
        return reloaded_first(in, "loc.rename", a, std::move(open), renamed);
    });
}

CommandResult loc_rename(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string from = a.str("from");
    const std::string to = a.str("to");
    if (from.empty() || to.empty()) return CommandResult::fail("from and to are required");
    const std::shared_ptr<Texts> t = texts_of(s, a, error);
    if (t == nullptr) return CommandResult::fail(error);
    const bool update_refs = a.get("update_references") == nullptr ? true : a.flag("update_references");
    const auto rename = std::make_shared<TermRename>(from, to);
    return looked_first(s, "loc.rename", a, "Look for the uses of " + from, [t, rename, update_refs] { rename->error = look_for_uses(*t, *rename, update_refs); },
                        [t, rename, a](Session& in) { return rename->error.empty() ? rename_term(in, a, t, rename) : CommandResult::fail(rename->error); });
}

CommandResult loc_validate(Session& s, const CommandArgs& a) {
    return read_texts(s, a, "Validate the texts", [scan = a.get("scan") == nullptr || a.flag("scan")](Texts& t) {
        int errors = 0, warnings = 0;
        Object out{
            {"source", Value(t.name)},
            {"folder", Value(t.rel)},
            {"issues", issues_json(ui::validate_source(t.src), errors, warnings)},
            {"errors", Value(static_cast<std::int64_t>(errors))},
            {"warnings", Value(static_cast<std::int64_t>(warnings))},
        };
        if (scan) {
            add_usages(out, t.src, t.name, *t.root);
        }
        return CommandResult::success(Value(std::move(out)));
    });
}

CommandResult loc_export(Session& s, const CommandArgs& a) {
    const std::string file = a.str("file");
    if (file.empty()) return CommandResult::fail("file is required (.csv, .tsv or .xlsx)");
    std::string error;
    const auto write = project_output_writer(s, file, error, true);
    if (!write) return CommandResult::fail(error);
    return read_texts(s, a, "Export the texts", [file, write](Texts& t) {
        std::vector<std::uint8_t> bytes;
        if (file.ends_with(".xlsx")) {
            bytes = ui::export_xlsx(t.src);
        } else {
            const std::string text = ui::export_table(t.src, file.ends_with(".tsv") ? '\t' : ',');
            bytes.assign(reinterpret_cast<const std::uint8_t*>(text.data()), reinterpret_cast<const std::uint8_t*>(text.data()) + text.size());
        }
        std::string written, why;
        if (!write(bytes, written, why)) return CommandResult::fail(why);
        return CommandResult::success(Value(Object{{"file", Value(written)}, {"terms", Value(static_cast<std::uint64_t>(t.src.terms.size()))}}));
    });
}

CommandResult loc_import(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string file = a.str("file");
    if (file.empty()) return CommandResult::fail("file is required (.csv, .tsv or .xlsx)");
    std::string resolved;
    if (!project_file(s, file, resolved, error)) return CommandResult::fail("file: " + error);
    return edit_texts(s, a, [resolved, dry = a.flag("dry_run")](Texts& t) {
        std::string error;
        ui::ImportDiff diff;
        bool ok = false;
        if (resolved.ends_with(".xlsx")) {
            std::vector<std::uint8_t> data;
            if (!platform::read_file(resolved, data)) return CommandResult::fail("cannot read " + resolved);
            ok = ui::import_xlsx(t.src, data, diff, error, !dry);
        } else {
            std::string text;
            if (!platform::read_text(resolved, text)) return CommandResult::fail("cannot read " + resolved);
            ok = ui::import_table(t.src, text, resolved.ends_with(".tsv") ? '\t' : ',', diff, error, !dry);
        }
        if (!ok) return CommandResult::fail(error);
        if (!dry) t.title = "Import Localisation";
        Array added, changed, removed;
        for (const std::string& term : diff.added) added.emplace_back(term);
        for (const std::string& term : diff.changed) changed.emplace_back(term);
        for (const std::string& term : diff.removed) removed.emplace_back(term);
        return CommandResult::success(Value(Object{
            {"file", Value(resolved)},
            {"dry_run", Value(dry)},
            {"added", Value(std::move(added))},
            {"changed", Value(std::move(changed))},
            {"removed", Value(std::move(removed))},
            {"cells", Value(static_cast<std::uint64_t>(diff.cells))},
        }));
    });
}

// ---- voices -------------------------------------------------------------------

CommandResult loc_voice_report(Session& s, const CommandArgs& a) {
    return read_texts(s, a, "Look for the voices", [language = a.str("language"), pattern = a.str("pattern", std::string(ui::kVoicePattern))](Texts& t) {
        if (!language.empty() && t.src.language(language) == nullptr) return CommandResult::fail("no language " + language);
        ui::VoiceReport report;
        std::string error;
        if (!ui::voice_report(t.src, t.project, report, error, language, pattern)) return CommandResult::fail(error);
        return CommandResult::success(ui::voice_report_json(report));
    });
}

CommandResult loc_voice_scan(Session& s, const CommandArgs& a) {
    return edit_texts(s, a, [pattern = a.str("pattern", std::string(ui::kVoicePattern)), accept = a.flag("accept")](Texts& t) {
        std::string error;
        ui::VoiceScan scan;
        if (!ui::scan_voices(t.src, t.project, pattern, accept, scan, error)) return CommandResult::fail(error);
        ui::VoiceReport report;
        if (!ui::voice_report(t.src, t.project, report, error, {}, pattern)) return CommandResult::fail(error);
        if (!scan.bound.empty()) t.title = "Bind Voice Files";
        Array bound;
        for (const ui::VoiceScan::Binding& b : scan.bound) bound.emplace_back(Object{{"term", Value(b.term)}, {"language", Value(b.language)}, {"clip", Value(b.clip)}});
        return CommandResult::success(Value(Object{{"bound", Value(std::move(bound))}, {"kept", Value(static_cast<std::int64_t>(scan.kept))}, {"report", ui::voice_report_json(report)}}));
    });
}

CommandResult loc_voice_bind(Session& s, const CommandArgs& a) {
    const bool names_speaker = a.get("speaker") != nullptr, names_clip = a.get("clip") != nullptr;
    return edit_texts(s, a, [a, names_speaker, names_clip](Texts& t) {
        std::string error;
        const std::string term = a.str("term"), language = a.str("language");
        if (t.src.term(term) == nullptr) return CommandResult::fail("no term " + term);
        if (!names_speaker && !names_clip) return CommandResult::fail("loc.voice.bind needs a clip with its language, a speaker, or both");
        if (names_clip && !ui::bind_voice(t.src, t.project, term, language, a.str("clip"), error)) return CommandResult::fail(error);
        text::TermDefinition& def = t.src.define(term);
        if (names_speaker) {
            def.speaker = a.str("speaker");
            def.voiced = def.voiced || !def.speaker.empty();
        }
        t.title = "Set Voice " + term;
        return CommandResult::success(Value(Object{{"term", Value(def.key)}, {"speaker", Value(def.speaker)}, {"language", Value(language)}, {"clip", Value(a.str("clip"))}}));
    });
}

CommandResult loc_voice_track(Session& s, const CommandArgs& a) {
    return read_texts(s, a, "Read a line's voice", [term = a.str("term"), named = a.str("language")](Texts& t) {
        const std::string language = named.empty() ? t.src.base_language : named;
        const text::LanguageTable* table = t.src.table(language);
        const text::TermEntry* entry = table != nullptr ? table->find(term) : nullptr;
        if (entry == nullptr || entry->voice.clip.empty()) return CommandResult::fail(term + " has no clip in " + language);
        assets::SpeechTrack track;
        std::string error;
        if (!ui::voice_track(*entry, language, t.project, track, error)) return CommandResult::fail(error);
        return CommandResult::success(assets::speech_track_json(track));
    });
}

// says a line as the game would, the language's fallbacks included; without a term: what is said now
CommandResult loc_voice_play(Session& s, const CommandArgs& a) {
    const auto src = std::make_shared<text::LocalizationSource>();
    return read_texts(s, a, "Read the texts", [src](Texts& t) { *src = std::move(t.src); return CommandResult::success(); }, [src, a](Session& to, CommandResult read) {
        std::string error;
        if (!read.ok) return read;
        if (!audio::ensure_started(error)) return CommandResult::fail("audio: " + error);
        audio::VoiceOver& voices = audio::engine().voice_over();
        if (a.flag("stop")) voices.stop_all();
        if (const std::string term = a.str("term"); !term.empty()) {
            text::LocalizationManager words;
            const std::string language = a.str("language", src->base_language);
            words.add_source(src);
            audio::SpokenLine line;
            if (!words.set_language(language)) return CommandResult::fail("no language " + language);
            if (!audio::spoken_line(words, term, line)) return CommandResult::fail("no line " + term + " in " + language);
            audio::LineOptions how;
            how.project = to.project_folder();
            if (const std::string bus = a.str("bus"); !bus.empty()) how.bus = bus;
            (void)voices.say(line, how);
        }
        return CommandResult::success(Value(Object{{"lines", audio::lines_value(voices)}}));
    });
}

// ---- panel --------------------------------------------------------------------

class LocalisationPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "localisation"; }

    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) {
            add_child(root, "Label", "loc-no-project", "jage-hint", "Open a project to edit localisation tables.");
            return;
        }
        if (project_rev_ != s.project_revision()) {
            project_rev_ = s.project_revision();
            active_source_.clear();
            active_source_chosen_ = false;
            selected_term_.clear();
            filter_.clear();
            draft_term_.clear();
            draft_dirty_ = false;
            refresh_armed_ = false;
            action_error_.clear();
            status_note_.clear();
            show_report_ = false;
            report_ = Value();
            voice_report_ = Value();
        }

        std::string setting, err;
        if (!check_project_loc_setting(s, setting, err)) {
            add_child(root, "Label", "loc-error", "jage-console--error", err);
            return;
        }
        const std::shared_ptr<const Tables> tables = tables_now(s, setting);
        if (tables == nullptr) {
            add_child(root, "Label", "loc-reading", "jage-hint", "Reading the localisation tables");
            return;
        }
        const std::vector<std::string>& discovered = tables->discovered;
        const std::string &source_name = tables->name, &rel = tables->rel;
        const text::LocalizationSource& src = tables->src;
        if (tables->asked == active_source_) {
            active_source_ = tables->active;
            active_source_chosen_ = !discovered.empty();
        }
        if (!tables->error.empty()) {
            add_child(root, "Label", "loc-error", "jage-console--error", tables->error);
            return;
        }
        if (!tables->exists) {
            build_empty(s, root, rel);
            return;
        }

        // Top toolbar: optional source picker, filter, Validate, Scan Usages, Refresh.
        ui::Element& top = add_child(root, "VisualElement", "loc-toolbar", "jage-toolbar");
        if (discovered.size() > 1) {
            ui::Element& src_dd = add_child(top, "Dropdown", "loc-source-select", "");
            std::string choices;
            std::size_t idx = 0;
            for (std::size_t i = 0; i < discovered.size(); ++i) {
                ui::append_choice(choices, discovered[i].empty() ? "localization" : "localization/" + discovered[i]);
                if (discovered[i] == source_name) idx = i;
            }
            src_dd.set_attribute("choices", choices);
            src_dd.set_selected_index(idx);
            src_dd.on_change = [this, discovered](ui::Element& e) {
                const std::size_t i = e.selected_index();
                if (i < discovered.size()) {
                    active_source_ = discovered[i];
                    active_source_chosen_ = true;
                    selected_term_.clear();
                    draft_term_.clear();
                    draft_dirty_ = false;
                    refresh_armed_ = false;
                    dirty = true;
                }
            };
        } else {
            add_child(top, "Label", "loc-folder", "jage-meta", rel);
        }
        ui::Element& filter = add_child(top, "TextField", "loc-filter", "jage-grow", filter_);
        filter.set_attribute("placeholder", "Filter terms");
        filter.set_attribute("tooltip", "Filter by term key or text");
        filter.on_text_changed = [this](ui::Element& e) { filter_ = e.text(); dirty = true; };

        ui::Element& val_btn = add_child(top, "Button", "loc-validate-btn", "", "Validate");
        val_btn.on_click = [this, &s, source_name](ui::Element&) {
            when_answered(s, s.run("loc.validate", Value(Object{{"source", Value(source_name)}, {"scan", Value(false)}})), [this](Session&, const CommandResult& r) {
                if (r.ok) {
                    report_ = r.value;
                    show_report_ = true;
                    action_error_.clear();
                    const std::int64_t errs = r.value.find("errors") != nullptr ? r.value.find("errors")->as_int() : 0;
                    const std::int64_t warns = r.value.find("warnings") != nullptr ? r.value.find("warnings")->as_int() : 0;
                    status_note_ = std::to_string(errs) + " errors, " + std::to_string(warns) + " warnings.";
                } else {
                    action_error_ = r.error;
                }
                dirty = true;
            });
        };

        ui::Element& scan_btn = add_child(top, "Button", "loc-scan-btn", "", "Scan Usages");
        scan_btn.on_click = [this, &s, source_name](ui::Element&) {
            when_answered(s, s.run("loc.validate", Value(Object{{"source", Value(source_name)}, {"scan", Value(true)}})), [this](Session&, const CommandResult& r) {
                if (r.ok) {
                    report_ = r.value;
                    show_report_ = true;
                    action_error_.clear();
                    const std::size_t miss = r.value.find("missing_terms") != nullptr ? r.value.find("missing_terms")->as_array().size() : 0;
                    const std::size_t un = r.value.find("unused_terms") != nullptr ? r.value.find("unused_terms")->as_array().size() : 0;
                    status_note_ = std::to_string(miss) + " missing, " + std::to_string(un) + " unused.";
                } else {
                    action_error_ = r.error;
                }
                dirty = true;
            });
        };

        ui::Element& voices_btn = add_child(top, "Button", "loc-voices-btn", "", "Voices");
        voices_btn.set_attribute("tooltip", "Which lines have a clip in which language, and what is missing");
        voices_btn.on_click = [this, &s, source_name](ui::Element&) {
            when_answered(s, s.run("loc.voice.report", Value(Object{{"source", Value(source_name)}})), [this](Session&, const CommandResult& r) {
                action_error_ = r.ok ? std::string() : r.error;
                if (r.ok) voice_report_ = r.value;
                dirty = true;
            });
        };

        ui::Element& ref_btn = add_child(top, "Button", "loc-refresh-btn", "", "Refresh");
        ref_btn.on_click = [this](ui::Element&) {
            if (draft_dirty_ && !refresh_armed_) {
                refresh_armed_ = true;
                status_note_ = "Unsaved edits kept; click Save Term to write or click Refresh again to discard.";
                dirty = true;
                return;
            }
            draft_term_.clear();
            draft_dirty_ = false;
            refresh_armed_ = false;
            action_error_.clear();
            status_note_.clear();
            tables_stamp_.clear();
            dirty = true;
        };

        // Language bar: badges with missing counts + Add Language controls.
        ui::Element& lang_bar = add_child(root, "VisualElement", "loc-languages", "jage-toolbar");
        for (const text::LanguageDefinition& l : src.languages) {
            std::size_t missing = 0;
            const text::LanguageTable* t = src.table(l.code);
            for (const text::TermDefinition& td : src.terms) {
                const text::TermEntry* e = t != nullptr ? t->find(td.key) : nullptr;
                if (e == nullptr || !e->has_content()) ++missing;
            }
            const bool is_base = text::language_equal(l.code, src.base_language);
            std::string badge = l.code;
            if (!l.name.empty() && l.name != l.code) badge += " (" + l.name + ")";
            if (is_base) badge += " [base]";
            if (missing > 0) badge += " - " + std::to_string(missing) + " missing";
            add_child(lang_bar, "Label", "loc-lang-" + l.code, "jage-meta", badge);
            if (!is_base) {
                ui::Element& rm = add_child(lang_bar, "Button", "loc-remove-lang-" + l.code, "", "Remove " + l.code);
                const std::string code = l.code;
                rm.on_click = [this, &s, source_name, code](ui::Element&) {
                    run_action(s, "loc.remove_language", Value(Object{{"source", Value(source_name)}, {"code", Value(code)}}), "Removed language " + code + ".");
                };
            }
        }
        ui::Element& add_code = add_child(lang_bar, "TextField", "loc-add-lang-code", "", new_lang_code_);
        add_code.set_attribute("placeholder", "Code (de)");
        add_code.set_attribute("tooltip", "Language code, for example de");
        add_code.on_text_changed = [this](ui::Element& e) { new_lang_code_ = e.text(); };
        ui::Element& add_name = add_child(lang_bar, "TextField", "loc-add-lang-name", "", new_lang_name_);
        add_name.set_attribute("placeholder", "Name");
        add_name.set_attribute("tooltip", "Language name, for example German");
        add_name.on_text_changed = [this](ui::Element& e) { new_lang_name_ = e.text(); };
        ui::Element& add_lang_btn = add_child(lang_bar, "Button", "loc-add-lang-btn", "", "Add Language");
        add_lang_btn.on_click = [this, &s, source_name](ui::Element&) {
            Object args{{"source", Value(source_name)}, {"code", Value(new_lang_code_)}};
            if (!new_lang_name_.empty()) args.emplace_back("name", Value(new_lang_name_));
            run_action(s, "loc.add_language", Value(std::move(args)), "Added language " + new_lang_code_ + ".", [this] {
                new_lang_code_.clear();
                new_lang_name_.clear();
            });
        };

        // Add term bar.
        ui::Element& term_bar = add_child(root, "VisualElement", "loc-add-term-bar", "jage-toolbar");
        ui::Element& new_key = add_child(term_bar, "TextField", "loc-new-term", "", new_term_key_);
        new_key.set_attribute("placeholder", "Term key");
        new_key.set_attribute("tooltip", "New term key, for example hud.hint");
        new_key.on_text_changed = [this](ui::Element& e) { new_term_key_ = e.text(); };
        ui::Element& new_txt = add_child(term_bar, "TextField", "loc-new-text", "jage-grow", new_term_text_);
        new_txt.set_attribute("placeholder", "Base text (" + src.base_language + ")");
        new_txt.on_text_changed = [this](ui::Element& e) { new_term_text_ = e.text(); };
        ui::Element& add_term_btn = add_child(term_bar, "Button", "loc-add-term-btn", "", "Add Term");
        add_term_btn.on_click = [this, &s, source_name, base = src.base_language](ui::Element&) {
            const std::string key = new_term_key_;
            run_action(s, "loc.set", Value(Object{{"source", Value(source_name)}, {"term", Value(key)}, {"language", Value(base)}, {"text", Value(new_term_text_)}}), "Added term " + key + ".", [this, key] {
                selected_term_ = key;
                draft_term_.clear();
                draft_dirty_ = false;
                refresh_armed_ = false;
                new_term_key_.clear();
                new_term_text_.clear();
            });
        };

        if (!action_error_.empty()) add_child(root, "Label", "loc-error", "jage-console--error", action_error_);
        else if (!status_note_.empty()) add_child(root, "Label", "loc-status", "jage-meta", status_note_);

        // Filter terms.
        const std::string q = to_lower_ascii(filter_);
        std::vector<const text::TermDefinition*> visible;
        for (const text::TermDefinition& td : src.terms) {
            bool match = q.empty() || to_lower_ascii(td.key).find(q) != std::string::npos || to_lower_ascii(td.description).find(q) != std::string::npos;
            if (!match) {
                for (const text::LanguageDefinition& l : src.languages) {
                    const text::LanguageTable* t = src.table(l.code);
                    const text::TermEntry* e = t != nullptr ? t->find(td.key) : nullptr;
                    if (e != nullptr && to_lower_ascii(e->value).find(q) != std::string::npos) { match = true; break; }
                }
            }
            if (match) visible.push_back(&td);
        }

        // Split view: term list + selected term detail.
        ui::Element& body = add_child(root, "VisualElement", "loc-body", "jage-browser jage-grow");
        ui::Element& list = add_child(body, "ScrollView", "loc-term-list", "jage-browser__list jage-grow");
        ui::Element& detail = add_child(body, "ScrollView", "loc-detail", "jage-browser__detail");

        const text::TermDefinition* hidden_draft = nullptr;
        if (draft_dirty_ && !selected_term_.empty()) {
            const bool in_visible = std::any_of(visible.begin(), visible.end(), [&](const text::TermDefinition* td) { return td->key == selected_term_; });
            if (!in_visible) hidden_draft = src.term(selected_term_);
        }

        if (visible.empty()) {
            add_child(list, "Label", "loc-list-empty", "jage-hint", src.terms.empty() ? "No terms yet. Add a term above." : "No terms match the filter.");
            if (hidden_draft != nullptr) {
                add_child(detail, "Label", "loc-draft-warning", "jage-console--warning", "Unsaved edits for " + hidden_draft->key + " (hidden by filter).");
                build_detail(s, detail, src, source_name, *hidden_draft);
            } else {
                add_child(detail, "Label", "loc-detail-empty", "jage-hint", "Select a term to edit its translations.");
            }
        } else {
            const text::TermDefinition* selected = hidden_draft;
            if (selected == nullptr) {
                selected = visible.front();
                for (const text::TermDefinition* td : visible) {
                    if (td->key == selected_term_) { selected = td; break; }
                }
                selected_term_ = selected->key;
                sync_draft(src, *selected);
            }

            const text::LanguageTable* base_table = src.table(src.base_language);
            for (const text::TermDefinition* td : visible) {
                const bool is_sel = td->key == selected_term_;
                ui::Element& row = add_child(list, "VisualElement", "loc-term-" + td->key, is_sel ? "jage-row jage-row--selected" : "jage-row");
                row.set_picking(true);
                add_child(row, "Label", "", "jage-row__name", td->key);
                const text::TermEntry* base_entry = base_table != nullptr ? base_table->find(td->key) : nullptr;
                add_child(row, "Label", "", "jage-meta jage-grow", base_entry != nullptr ? base_entry->value : std::string());
                std::size_t filled = 0;
                for (const text::LanguageDefinition& l : src.languages) {
                    const text::LanguageTable* t = src.table(l.code);
                    const text::TermEntry* e = t != nullptr ? t->find(td->key) : nullptr;
                    if (e != nullptr && e->has_content()) ++filled;
                }
                add_child(row, "Label", "", "jage-meta", std::to_string(filled) + "/" + std::to_string(src.languages.size()));
                const std::string key = td->key;
                row.on_click = [this, key](ui::Element&) {
                    selected_term_ = key;
                    draft_term_.clear();
                    draft_dirty_ = false;
                    refresh_armed_ = false;
                    dirty = true;
                };
            }
            if (hidden_draft != nullptr) {
                add_child(detail, "Label", "loc-draft-warning", "jage-console--warning", "Unsaved edits for " + hidden_draft->key + " (hidden by filter).");
            }
            build_detail(s, detail, src, source_name, *selected);
        }

        if (show_report_ && report_.type() == Type::Object) build_report(root);
        if (voice_report_.type() == Type::Object) build_voice_report(s, root, source_name);
    }

private:
    // The tables as they are on the disk, read without the session.
    struct Tables {
        std::vector<std::string> discovered;
        std::string asked, active, name, rel, error;  // active: the source shown, the first one when the one asked for is gone
        bool exists = false;
        text::LocalizationSource src;
    };
    static Tables read_tables(const platform::ResolvedRoot& root, std::string active, bool chosen, const std::string& setting) {
        Tables t;
        t.discovered = discover_loc_sources(root);
        t.asked = active;
        if (!chosen || (!t.discovered.empty() && std::ranges::find(t.discovered, active) == t.discovered.end())) active = t.discovered.empty() ? std::string() : t.discovered.front();
        t.active = std::move(active);
        t.name = t.active;
        if (t.active.empty()) t.name = setting; else if (!single_segment(t.active, t.name, t.error)) return t;
        t.rel = t.name.empty() ? "localization" : "localization/" + t.name;
        std::string file, why;
        if (!root.inside(t.rel, file, why)) { t.error = t.rel + " is not inside the project: " + why; return t; }
        t.exists = root.inside(t.rel + "/source.json", file, why) && platform::exists(file);
        if (t.exists && !load_source_bounded(root, t.rel, t.src, why)) t.error = "Could not load " + t.rel + ": " + why;
        return t;
    }
    // What tells that the files changed: the entries of the source's folder and of the one its neighbours stand in.
    static std::string stamp_of(const platform::ResolvedRoot& root, const std::string& rel) {
        std::string out = rel;
        std::set<std::string> folders{"localization", rel};
        for (const std::string& folder : folders) {
            std::string at, ignored;
            std::vector<platform::FileInfo> entries;
            if (!root.inside(folder, at, ignored) || !platform::list_directory(at, entries)) continue;
            for (const platform::FileInfo& e : entries) out += "|" + e.name + ":" + (e.directory ? std::string("/") : std::to_string(e.size) + ":" + std::to_string(e.modified_ns));
        }
        return out;
    }
    // In a window a job reads them, and the ones shown stay until it has; null before the first are there.
    std::shared_ptr<const Tables> tables_now(Session& s, const std::string& setting) {
        const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
        if (!s.saves_beside()) return std::make_shared<Tables>(read_tables(*root, active_source_, active_source_chosen_, setting));
        if (tables_of_ != s.project_revision()) { tables_ = nullptr; tables_stamp_.clear(); after_read_.clear(); tables_of_ = s.project_revision(); }
        std::string stamp = std::to_string(tables_of_) + "|" + active_source_ + "|" + setting + "|" + stamp_of(*root, tables_ != nullptr ? tables_->rel : "localization");
        if (stamp == tables_stamp_ || s.background_running(kReadJob)) return tables_;
        const auto read = std::make_shared<Tables>();
        std::string busy;
        if (!s.start_background(kReadJob, "", [read, root, active = active_source_, chosen = active_source_chosen_, setting] { *read = read_tables(*root, active, chosen, setting); },
                                [this, read, then = after_read_, of = tables_of_](Session& to) {
                                    dirty = true;
                                    if (to.project_revision() != of) return;
                                    tables_ = read;
                                    if (!draft_dirty_) draft_term_.clear();
                                    for (const std::function<void()>& f : then) f();
                                }, busy)) return tables_;
        after_read_.clear();
        tables_stamp_ = std::move(stamp);
        return tables_;
    }

    void run_action(Session& s, std::string_view cmd, const Value& args, std::string ok_note, std::function<void()> done = {}) {
        when_answered(s, s.run(cmd, args), [this, ok_note = std::move(ok_note), done = std::move(done)](Session&, const CommandResult& r) {
            action_error_ = r.ok ? std::string() : r.error;
            if (r.ok) status_note_ = ok_note;
            // in a window the next read shows what the command wrote
            if (r.ok && done && tables_ != nullptr) { after_read_.push_back(done); tables_stamp_.clear(); }
            else if (r.ok && done) done();
            dirty = true;
        });
    }

    void sync_draft(const text::LocalizationSource& src, const text::TermDefinition& td) {
        if (draft_term_ == td.key) return;
        draft_term_ = td.key;
        draft_dirty_ = false;
        refresh_armed_ = false;
        rename_to_ = td.key;
        draft_type_ = std::string(text::term_type_name(td.type));
        draft_desc_ = td.description;
        draft_cat_ = td.category;
        draft_max_len_ = td.max_length > 0 ? std::to_string(td.max_length) : std::string();
        draft_values_.clear();
        draft_clips_.clear();
        for (const text::LanguageDefinition& l : src.languages) {
            const text::LanguageTable* t = src.table(l.code);
            const text::TermEntry* e = t != nullptr ? t->find(td.key) : nullptr;
            draft_values_[l.code] = e != nullptr ? e->value : std::string();
            draft_clips_[l.code] = e != nullptr ? e->voice.clip : std::string();
        }
        draft_speaker_ = td.speaker;
    }

    void build_detail(Session& s, ui::Element& detail, const text::LocalizationSource& src, const std::string& source_name, const text::TermDefinition& td) {
        add_child(detail, "Label", "loc-detail-title", "jage-title", td.key);

        // Rename & delete controls.
        ui::Element& ops = add_child(detail, "VisualElement", "loc-detail-ops", "jage-toolbar");
        ui::Element& ren_field = add_child(ops, "TextField", "loc-rename-to", "jage-grow", rename_to_);
        ren_field.set_attribute("placeholder", "New key name");
        ren_field.on_text_changed = [this](ui::Element& e) { rename_to_ = e.text(); };
        ui::Element& ren_btn = add_child(ops, "Button", "loc-rename-btn", "", "Rename");
        const std::string cur_key = td.key;
        ren_btn.on_click = [this, &s, source_name, cur_key](ui::Element&) {
            const std::string to = rename_to_;
            run_action(s, "loc.rename", Value(Object{{"source", Value(source_name)}, {"from", Value(cur_key)}, {"to", Value(to)}, {"update_references", Value(true)}}), "Renamed " + cur_key + " to " + to + ".", [this, to] {
                selected_term_ = to;
                draft_term_.clear();
                draft_dirty_ = false;
                refresh_armed_ = false;
            });
        };
        ui::Element& del_btn = add_child(ops, "Button", "loc-delete-btn", "", "Delete Term");
        del_btn.on_click = [this, &s, source_name, cur_key](ui::Element&) {
            run_action(s, "loc.remove", Value(Object{{"source", Value(source_name)}, {"term", Value(cur_key)}}), "Removed term " + cur_key + ".", [this] {
                selected_term_.clear();
                draft_term_.clear();
                draft_dirty_ = false;
                refresh_armed_ = false;
            });
        };

        // Metadata fields.
        ui::Element& type_row = add_child(detail, "VisualElement", "", "jage-field");
        add_child(type_row, "Label", "", "jage-field__label", "Type");
        ui::Element& type_dd = add_child(type_row, "Dropdown", "loc-meta-type", "jage-field__value jage-grow");
        std::string type_choices;
        std::size_t type_idx = 0;
        for (std::size_t i = 0; i < std::size(kTermTypes); ++i) {
            ui::append_choice(type_choices, kTermTypes[i]);
            if (kTermTypes[i] == draft_type_) type_idx = i;
        }
        type_dd.set_attribute("choices", type_choices);
        type_dd.set_selected_index(type_idx);
        type_dd.on_change = [this](ui::Element& e) {
            const std::size_t idx = e.selected_index();
            if (idx < std::size(kTermTypes)) { draft_type_ = std::string(kTermTypes[idx]); draft_dirty_ = true; refresh_armed_ = false; }
        };

        ui::Element& desc_row = add_child(detail, "VisualElement", "", "jage-field");
        add_child(desc_row, "Label", "", "jage-field__label", "Description");
        ui::Element& desc_field = add_child(desc_row, "TextField", "loc-meta-desc", "jage-field__value jage-grow", draft_desc_);
        desc_field.on_text_changed = [this](ui::Element& e) { draft_desc_ = e.text(); draft_dirty_ = true; refresh_armed_ = false; };

        ui::Element& cat_row = add_child(detail, "VisualElement", "", "jage-field");
        add_child(cat_row, "Label", "", "jage-field__label", "Category");
        ui::Element& cat_field = add_child(cat_row, "TextField", "loc-meta-category", "jage-field__value jage-grow", draft_cat_);
        cat_field.on_text_changed = [this](ui::Element& e) { draft_cat_ = e.text(); draft_dirty_ = true; refresh_armed_ = false; };

        ui::Element& max_row = add_child(detail, "VisualElement", "", "jage-field");
        add_child(max_row, "Label", "", "jage-field__label", "Max length");
        ui::Element& max_field = add_child(max_row, "TextField", "loc-meta-max-length", "jage-field__value jage-grow", draft_max_len_);
        max_field.set_attribute("placeholder", "0 (unlimited)");
        max_field.on_text_changed = [this](ui::Element& e) { draft_max_len_ = e.text(); draft_dirty_ = true; refresh_armed_ = false; };

        // Per-language translation rows: edits stay in the draft buffer until Save Term.
        for (const text::LanguageDefinition& l : src.languages) {
            ui::Element& row = add_child(detail, "VisualElement", "", "jage-field");
            std::string lbl = l.code;
            if (!l.name.empty() && l.name != l.code) lbl += " (" + l.name + ")";
            add_child(row, "Label", "", "jage-field__label", lbl);
            const std::string code = l.code;
            ui::Element& tf = add_child(row, "TextField", "loc-value-" + code, "jage-field__value jage-grow", draft_values_[code]);
            tf.set_attribute("placeholder", "Translation for " + code);
            tf.on_text_changed = [this, code](ui::Element& e) { draft_values_[code] = e.text(); draft_dirty_ = true; refresh_armed_ = false; };
        }

        ui::Element& save_bar = add_child(detail, "VisualElement", "", "jage-toolbar");
        ui::Element& save_btn = add_child(save_bar, "Button", "loc-save-btn", "", "Save Term");
        std::vector<std::string> lang_codes;
        for (const text::LanguageDefinition& l : src.languages) lang_codes.push_back(l.code);
        save_btn.on_click = [this, &s, source_name, cur_key, lang_codes](ui::Element&) {
            std::int64_t ml = 0;
            if (!draft_max_len_.empty()) {
                char* end = nullptr;
                const long parsed = std::strtol(draft_max_len_.c_str(), &end, 10);
                if (end == nullptr || *end != '\0' || parsed < 0) {
                    action_error_ = "max length must be a non-negative integer";
                    dirty = true;
                    return;
                }
                ml = static_cast<std::int64_t>(parsed);
            }
            Object translations;
            for (const std::string& code : lang_codes) translations.emplace_back(code, Value(draft_values_[code]));
            const Object args{
                {"source", Value(source_name)},
                {"term", Value(cur_key)},
                {"type", Value(draft_type_)},
                {"description", Value(draft_desc_)},
                {"category", Value(draft_cat_)},
                {"max_length", Value(ml)},
                {"translations", Value(std::move(translations))},
            };
            run_action(s, "loc.set", Value(args), "Saved " + cur_key + ".", [this] {
                draft_term_.clear();
                draft_dirty_ = false;
                refresh_armed_ = false;
            });
        };
        if (td.type == text::TermType::Text) build_voices(s, detail, src, source_name, td);
    }

    // the speaker of a line and its clip per language: Bind takes the clip for the text the language has now
    void build_voices(Session& s, ui::Element& detail, const text::LocalizationSource& src, const std::string& source_name, const text::TermDefinition& td) {
        const std::string term = td.key;
        add_child(detail, "Label", "loc-voice-title", "jage-section__title", "Voices");
        ui::Element& who = add_child(detail, "VisualElement", "", "jage-field");
        add_child(who, "Label", "", "jage-field__label", "Speaker");
        ui::Element& speaker = add_child(who, "TextField", "loc-voice-speaker", "jage-field__value jage-grow", draft_speaker_);
        speaker.set_attribute("placeholder", "Name");
        speaker.set_attribute("tooltip", "Speaker name or the term key for that name");
        speaker.on_text_changed = [this](ui::Element& e) { draft_speaker_ = e.text(); };
        ui::Element& set = add_child(who, "Button", "loc-voice-speaker-btn", "", "Set Speaker");
        set.on_click = [this, &s, source_name, term](ui::Element&) {
            run_action(s, "loc.voice.bind", Value(Object{{"source", Value(source_name)}, {"term", Value(term)}, {"speaker", Value(draft_speaker_)}}), "Set the speaker of " + term + ".");
        };
        for (const text::LanguageDefinition& l : src.languages) {
            const std::string code = l.code;
            const text::LanguageTable* table = src.table(code);
            const text::TermEntry* entry = table != nullptr ? table->find(term) : nullptr;
            const bool outdated = entry != nullptr && !entry->voice.clip.empty() && !entry->voice.text.empty() && entry->voice.text != text::voice_text_hash(entry->value);
            ui::Element& row = add_child(detail, "VisualElement", "", "jage-field");
            add_child(row, "Label", "loc-voice-label-" + code, "jage-field__label", outdated ? code + ", text changed" : code);
            ui::Element& clip = add_child(row, "TextField", "loc-voice-" + code, "jage-field__value jage-grow", draft_clips_[code]);
            clip.set_attribute("placeholder", "Clip path");
            clip.set_attribute("tooltip", "voice/" + code + "/" + term + ".wav");
            clip.on_text_changed = [this, code](ui::Element& e) { draft_clips_[code] = e.text(); };
            ui::Element& bind = add_child(row, "Button", "loc-voice-bind-" + code, "", "Bind");
            bind.on_click = [this, &s, source_name, term, code](ui::Element&) {
                const std::string file = draft_clips_[code];
                run_action(s, "loc.voice.bind", Value(Object{{"source", Value(source_name)}, {"term", Value(term)}, {"language", Value(code)}, {"clip", Value(file)}}), (file.empty() ? "Took the clip away from " : "Bound the clip of ") + term + " [" + code + "].");
            };
            ui::Element& play = add_child(row, "Button", "loc-voice-play-" + code, "", "Play");
            play.on_click = [this, &s, source_name, term, code](ui::Element&) {
                run_action(s, "loc.voice.play", Value(Object{{"source", Value(source_name)}, {"term", Value(term)}, {"language", Value(code)}}), "Playing " + term + " [" + code + "].");
            };
        }
    }

    void build_voice_report(Session& s, ui::Element& root, const std::string& source_name) {
        constexpr std::size_t kShown = 200;
        ui::Element& box = add_child(root, "ScrollView", "loc-voice-report", "jage-section");
        ui::Element& bar = add_child(box, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "", "jage-section__title jage-grow", "Voices");
        ui::Element& scan = add_child(bar, "Button", "loc-voice-scan-btn", "", "Bind Files");
        scan.set_attribute("tooltip", "Binds every sound file below assets/ that is named " + std::string(ui::kVoicePattern));
        scan.on_click = [this, &s, source_name](ui::Element&) {
            when_answered(s, s.run("loc.voice.scan", Value(Object{{"source", Value(source_name)}})), [this](Session&, const CommandResult& r) {
                action_error_ = r.ok ? std::string() : r.error;
                if (r.ok) {
                    status_note_ = std::to_string(r.value.find("bound")->as_array().size()) + " clips bound, " + std::to_string(r.value.find("kept")->as_int()) + " kept.";
                    voice_report_ = *r.value.find("report");
                    draft_term_.clear();
                }
                dirty = true;
            });
        };
        const auto count = [](const Value& row, const char* name) { const Value* v = row.find(name); return v != nullptr ? v->as_int() : 0; };
        const auto text_of = [](const Value& row, const char* name) { const Value* v = row.find(name); return v != nullptr ? v->as_string() : std::string(); };
        if (const Value* languages = voice_report_.find("languages"); languages != nullptr)
            for (const Value& l : languages->as_array()) {
                std::string row = text_of(l, "language") + ": " + std::to_string(count(l, "bound")) + " of " + std::to_string(count(l, "lines")) + " lines have a clip";
                if (count(l, "no_file") != 0) row += ", " + std::to_string(count(l, "no_file")) + " files missing";
                if (count(l, "outdated") != 0) row += ", " + std::to_string(count(l, "outdated")) + " recorded for another text";
                add_child(box, "Label", "loc-voice-language-" + text_of(l, "language"), "jage-meta", row);
            }
        const Value* issues = voice_report_.find("issues");
        if (issues == nullptr) return;
        const auto& all = issues->as_array();
        for (std::size_t i = 0; i < std::min(all.size(), kShown); ++i) {
            const std::string kind = text_of(all[i], "kind"), clip = text_of(all[i], "clip"), term = text_of(all[i], "term");
            const std::string why = kind == "no_clip" ? "no clip" : kind == "no_file" ? "the file is missing" : kind == "no_text" ? "a clip without a text" : kind == "outdated" ? "the text changed since the recording"
                                  : kind == "parameters" ? "the text has parameters a recording cannot speak" : "no line names this file";
            add_child(box, "Label", "", kind == "no_file" ? "jage-console--error" : "jage-console--warning", (term.empty() ? clip : term + " [" + text_of(all[i], "language") + "]" + (clip.empty() ? "" : " " + clip)) + ": " + why);
        }
        if (all.size() > kShown) add_child(box, "Label", "loc-voice-more", "jage-meta", std::to_string(all.size() - kShown) + " more: jage loc voice localization report lists them all.");
    }

    void build_empty(Session& s, ui::Element& root, const std::string& rel) {
        add_child(root, "Label", "loc-empty-title", "jage-title", "No localisation tables yet");
        add_child(root, "Label", "loc-empty-hint", "jage-hint", "Create string tables in " + rel + " to translate UI labels and gameplay texts.");
        ui::Element& bar = add_child(root, "VisualElement", "loc-create-bar", "jage-toolbar");
        ui::Element& base_tf = add_child(bar, "TextField", "loc-create-lang", "", create_lang_);
        base_tf.set_attribute("placeholder", "Base language (en)");
        base_tf.on_text_changed = [this](ui::Element& e) { create_lang_ = e.text(); };
        ui::Element& name_tf = add_child(bar, "TextField", "loc-create-name", "", create_name_);
        name_tf.set_attribute("placeholder", "Display name (English)");
        name_tf.on_text_changed = [this](ui::Element& e) { create_name_ = e.text(); };
        ui::Element& create_btn = add_child(bar, "Button", "loc-create-btn", "", "Create Localisation Tables");
        create_btn.on_click = [this, &s](ui::Element&) {
            Object args{{"base_language", Value(create_lang_.empty() ? "en" : create_lang_)}};
            if (!create_name_.empty()) args.emplace_back("name", Value(create_name_));
            run_action(s, "loc.create", Value(std::move(args)), "Created localisation tables.", [this] {
                active_source_.clear();
                active_source_chosen_ = true;
            });
        };
        if (!action_error_.empty()) add_child(root, "Label", "loc-error", "jage-console--error", action_error_);
    }

    void build_report(ui::Element& root) {
        ui::Element& box = add_child(root, "VisualElement", "loc-report", "jage-section");
        add_child(box, "Label", "loc-report-title", "jage-section__title", "Validation & Usages");
        if (const Value* issues = report_.find("issues"); issues != nullptr && issues->type() == Type::Array) {
            if (issues->as_array().empty()) add_child(box, "Label", "loc-report-ok", "jage-meta", "No validation issues.");
            for (const Value& item : issues->as_array()) {
                const std::string sev = item.find("severity") != nullptr ? item.find("severity")->as_string() : "warning";
                const std::string term = item.find("term") != nullptr ? item.find("term")->as_string() : "";
                const std::string lang = item.find("language") != nullptr ? item.find("language")->as_string() : "";
                const std::string msg = item.find("message") != nullptr ? item.find("message")->as_string() : "";
                add_child(box, "Label", "", sev == "error" ? "jage-console--error" : "jage-console--warning", term + " [" + lang + "]: " + msg);
            }
        }
        if (const Value* miss = report_.find("missing_terms"); miss != nullptr && miss->type() == Type::Array && !miss->as_array().empty()) {
            std::string joined;
            for (const Value& m : miss->as_array()) joined += (joined.empty() ? "" : ", ") + m.as_string();
            add_child(box, "Label", "loc-missing-terms", "jage-console--warning", "Missing terms referenced in project: " + joined);
        }
        if (const Value* un = report_.find("unused_terms"); un != nullptr && un->type() == Type::Array && !un->as_array().empty()) {
            std::string joined;
            for (const Value& u : un->as_array()) joined += (joined.empty() ? "" : ", ") + u.as_string();
            add_child(box, "Label", "loc-unused-terms", "jage-meta", "Unused terms: " + joined);
        }
    }

    static constexpr std::string_view kReadJob = "localisation.read";
    std::shared_ptr<const Tables> tables_;
    std::string tables_stamp_;
    std::vector<std::function<void()>> after_read_;
    std::uint64_t tables_of_ = ~std::uint64_t{0};
    std::uint64_t project_rev_ = ~std::uint64_t{0};
    std::string active_source_;
    bool active_source_chosen_ = false;
    std::string create_lang_ = "en";
    std::string create_name_;
    std::string filter_;
    std::string new_lang_code_;
    std::string new_lang_name_;
    std::string new_term_key_;
    std::string new_term_text_;
    std::string selected_term_;
    std::string draft_term_;
    bool draft_dirty_ = false;
    bool refresh_armed_ = false;
    std::string rename_to_;
    std::string draft_type_ = "text";
    std::string draft_desc_;
    std::string draft_cat_;
    std::string draft_max_len_;
    std::map<std::string, std::string> draft_values_, draft_clips_;
    std::string draft_speaker_;
    Value voice_report_;
    std::string action_error_;
    std::string status_note_;
    bool show_report_ = false;
    Value report_;
};

constexpr CommandParam kStatus[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"validate", "bool", "include validation issues", false}, {"scan", "bool", "include project usage scan", false}};
constexpr CommandParam kCreate[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"base_language", "string", "base language code (default en)", false}, {"name", "string", "display name of the base language", false}};
constexpr CommandParam kAddLang[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"code", "string", "language code (for example de or ja)", true}, {"name", "string", "display name", false}, {"native_name", "string", "native display name", false}, {"right_to_left", "bool", "override RTL flag", false}};
constexpr CommandParam kRemLang[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"code", "string", "non-base language code to remove", true}};
constexpr CommandParam kSet[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"term", "string", "term key", true}, {"language", "string", "language code (default base language)", false}, {"text", "string", "translation text", false}, {"translations", "object", "map of language codes to translation texts saved atomically (empty values skip absent entries)", false}, {"type", "string", "term type (text, font, image, audio, prefab, material, mesh, video, child, object)", false}, {"description", "string", "term description", false}, {"category", "string", "term category", false}, {"max_length", "number", "maximum character length (0 for unlimited)", false}, {"plurals", "object", "plural forms map (for example {\"one\":\"1 item\",\"other\":\"{n} items\"})", false}};
constexpr CommandParam kRemove[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"term", "string", "term key to remove", true}};
constexpr CommandParam kRename[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"from", "string", "existing term key", true}, {"to", "string", "new term key", true}, {"update_references", "bool", "rewrite UI, scene and code references in the project (default true)", false}};
constexpr CommandParam kValidate[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"scan", "bool", "scan project UI, scenes and code for missing and unused terms (default true)", false}};
constexpr CommandParam kExport[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"file", "string", "destination .csv, .tsv or .xlsx path (relative paths resolve below the project)", true}};
constexpr CommandParam kImport[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"file", "string", "source .csv, .tsv or .xlsx path (relative paths resolve below the project)", true}, {"dry_run", "bool", "preview diff without writing changes", false}};

constexpr CommandParam kVoiceReport[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"language", "string", "one language only, with every line that has no clip", false}, {"pattern", "string", "where the sound files lie below assets/ (default voice/{language}/{term})", false}};
constexpr CommandParam kVoiceScan[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"pattern", "string", "the files' names below assets/ without their ending (default voice/{language}/{term}; {name} is the term with _ for /)", false}, {"accept", "bool", "takes the recordings bound already for the texts of today", false}};
constexpr CommandParam kVoiceBind[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"term", "string", "term key of the line", true}, {"language", "string", "language of the clip", false}, {"clip", "string", "sound file below assets/ or its asset id; empty takes the clip away", false}, {"speaker", "string", "who says the line: a term with the name, or the name", false}};
constexpr CommandParam kVoiceTrack[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"term", "string", "term key of the line", true}, {"language", "string", "language of the clip (default the base language)", false}};
constexpr CommandParam kVoicePlay[] = {{"source", "string", "direct sub-folder source below localization/ (empty for root)", false}, {"term", "string", "term key of the line to say", false}, {"language", "string", "the player's language (default the base language)", false}, {"bus", "string", "bus it plays on (default voice, else the master)", false}, {"stop", "bool", "ends the lines that play first", false}};

}  // namespace

std::unique_ptr<Panel> make_localisation_panel() { return std::make_unique<LocalisationPanel>(); }

void link_localisation_editor_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("loc.status", "Localisation Tables", "Localisation", "", "lists the project localisation folder, languages, terms, translations and missing counts", jage::editor::kStatus, &jage::editor::loc_status, true, false, false, None);
JAGE_EDITOR_COMMAND("loc.create", "Create Localisation Tables", "Localisation", "", "creates source.json and the base language table in the project localisation folder", jage::editor::kCreate, &jage::editor::loc_create, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.add_language", "Add Localisation Language", "Localisation", "", "adds a language to the project localisation tables", jage::editor::kAddLang, &jage::editor::loc_add_language, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.remove_language", "Remove Localisation Language", "Localisation", "", "removes a non-base language and its table file from the project localisation folder", jage::editor::kRemLang, &jage::editor::loc_remove_language, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.set", "Set Localisation Term", "Localisation", "", "creates or updates a localisation term definition, metadata and translation text", jage::editor::kSet, &jage::editor::loc_set, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.remove", "Remove Localisation Term", "Localisation", "", "removes a term definition and every language entry for it", jage::editor::kRemove, &jage::editor::loc_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.rename", "Rename Localisation Term", "Localisation", "", "renames a localisation term and optionally rewrites references in project UI, scenes and source", jage::editor::kRename, &jage::editor::loc_rename, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.validate", "Validate Localisation Tables", "Localisation", "", "checks localisation tables for missing translations, parameter mismatches, length limits and project usages", jage::editor::kValidate, &jage::editor::loc_validate, true, false, false, None);
JAGE_EDITOR_COMMAND("loc.export", "Export Localisation Table", "Localisation", "", "exports the project localisation tables to a CSV, TSV or XLSX file", jage::editor::kExport, &jage::editor::loc_export, true, false, false, None);
JAGE_EDITOR_COMMAND("loc.import", "Import Localisation Table", "Localisation", "", "imports translations from a CSV, TSV or XLSX file into the project localisation tables", jage::editor::kImport, &jage::editor::loc_import, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.voice.report", "Voice Coverage", "Localisation", "", "which lines have a clip in which language: missing clips and files, recordings of a text that changed since, files no line names", jage::editor::kVoiceReport, &jage::editor::loc_voice_report, true, false, false, None);
JAGE_EDITOR_COMMAND("loc.voice.scan", "Bind Voice Files", "Localisation", "", "binds every sound file named after a term and a language to that line", jage::editor::kVoiceScan, &jage::editor::loc_voice_scan, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.voice.bind", "Bind Voice Clip", "Localisation", "", "sets the clip that speaks a line in a language, for the text it has now, and who says it", jage::editor::kVoiceBind, &jage::editor::loc_voice_bind, true, false, true, None);
JAGE_EDITOR_COMMAND("loc.voice.track", "Voice Track", "Localisation", "", "the subtitle cues and mouth shapes a game gets for a line's clip, in seconds", jage::editor::kVoiceTrack, &jage::editor::loc_voice_track, true, false, false, None);
JAGE_EDITOR_COMMAND("loc.voice.play", "Play Voice Line", "Localisation", "", "says a line as the game would in a language, with its fallbacks; without a term it lists the lines that play", jage::editor::kVoicePlay, &jage::editor::loc_voice_play, true, false, false, None);
