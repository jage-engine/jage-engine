// asset.document.rename and asset.document.delete: a scene's or prefab's folder, its row in project.json and what the project's files say about it (manual 14, "Renaming a scene or prefab").
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "asset_text.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/natural.hpp"

namespace jage::editor {
namespace {
using namespace file_steps;
using namespace text_refs;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr const char* kTitle = "Rename Scene or Prefab";
constexpr const char* kDeleteTitle = "Delete Scene or Prefab";
constexpr std::string_view kPrefabs = "prefabs/", kScenes = "scenes/";

bool inside(std::string_view path, std::string_view folder) { return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/'; }
std::string_view last_part(std::string_view key) { return key.substr(key.find_last_of("/.") + 1); }

// ---- how a text names the document ----
struct Names {
    std::string name, path, name_now, path_now;
    bool prefab = false;
    std::set<std::string, std::less<>> others;  // the names of the project's other documents

    [[nodiscard]] Names back() const { return {name_now, path_now, name, path, prefab, others}; }
    // A place below the project as it reads afterwards, empty for one that stays.
    [[nodiscard]] std::string moved(std::string_view text) const {
        return text == path ? path_now : inside(text, path) ? path_now + std::string(text.substr(path.size())) : std::string();
    }
    // The text of a value under `key` as it reads afterwards, empty when it does not name the document; `maybe` when it may.
    [[nodiscard]] std::string follow(std::string_view text, std::string_view key, bool& maybe) const {
        if (text.starts_with(kPrefabs)) {  // the engine takes a prefab by its document's name, prefabs/ in front
            const std::string_view rest = text.substr(kPrefabs.size());
            if (prefab && rest == name) return std::string(kPrefabs) + name_now;
            if (others.contains(rest)) return {};
        }
        if (std::string to = moved(text); !to.empty()) return to;
        if (text != name || name == name_now) return {};
        if (key == "scene" || key == "scenes" || (prefab && key == "prefab")) return name_now;
        maybe = key != "name";
        return {};
    }
    [[nodiscard]] bool named(std::string_view text) const {
        bool maybe = false;
        return !follow(text, {}, maybe).empty() || maybe;
    }
};
// Every value of a JSON text that names it, by its pointer.
struct NameWalk {
    const Names& m;
    std::vector<ValueChange> changes;
    std::set<std::string> maybe;  // strings that may name it, and keys that do: nobody rewrites those

    void value(const Value& v, const std::string& pointer, std::string_view key) {
        if (v.type() == Type::String) {
            const std::string& text = v.as_string();
            bool looks = false;
            if (std::string now = m.follow(text, key, looks); !now.empty() && now != text) changes.push_back({pointer, v, Value(std::move(now))});
            else if (looks) maybe.insert(text);
        } else if (v.type() == Type::Array) {
            for (std::size_t i = 0; i < v.as_array().size(); ++i) value(v.as_array()[i], pointer + "/" + std::to_string(i), key);
        } else if (v.type() == Type::Object) {
            for (const auto& [k, x] : v.as_object()) {
                if (bool looks = false; k.find('/') != std::string::npos && !m.follow(k, {}, looks).empty()) maybe.insert(k);
                value(x, pointer + pointer_part(k), last_part(k));
            }
        }
    }
    // A scene's or prefab's file: an instance names its prefab by the folder, everything else stands in values.
    void entity(const Value& v, const std::string& pointer) {
        if (v.type() != Type::Object) return;
        if (const Value* prefab = v.find("prefab"); prefab != nullptr && prefab->type() == Type::Object) {
            if (const Value* at = prefab->find("path"); at != nullptr && at->type() == Type::String)
                if (std::string now = m.moved(at->as_string()); !now.empty()) changes.push_back({pointer + "/prefab/path", *at, Value(std::move(now))});
            if (const Value* o = prefab->find("overrides")) value(*o, pointer + "/prefab/overrides", {});
        }
        for (const char* held : {"components", "singletons"}) if (const Value* x = v.find(held)) value(*x, pointer + "/" + held, {});
        if (const Value* children = v.find("children"); children != nullptr && children->type() == Type::Array)
            for (std::size_t i = 0; i < children->as_array().size(); ++i) entity(children->as_array()[i], pointer + "/children/" + std::to_string(i));
    }
};
// A value in memory as it reads afterwards; how many strings changed.
std::size_t follow_value(Value& v, const Names& m, std::string_view key) {
    NameWalk w{m, {}, {}};
    w.value(v, {}, key);
    if (!w.changes.empty()) apply_values(v, w.changes, true);
    return w.changes.size();
}
void walk_document(const scene::Document& doc, NameWalk& w) {
    for (const auto& [type, v] : doc.singletons()) w.value(v, {}, type);
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity& e = *doc.find(id);
        for (const auto& [type, v] : e.components) w.value(v, {}, type);
        if (e.prefab != nullptr) for (const scene::Override& o : e.prefab->overrides) w.value(o.value, {}, last_part(o.path));
    }
}

// ---- the state in memory ----
class RenamedDocument final : public FileParticipant {
public:
    RenamedDocument(Session& session, Names names) : writes(session.resolved_root()), s_(session), m_(std::move(names)) {}
    std::optional<FileProblem> refuse(bool forward) const override {
        const Names way = forward ? m_ : m_.back();
        if (!s_.has_project()) return FileProblem{way.path_now, "no project is open", false};
        const scene::DocumentEntry* is = s_.project()->document(way.name);
        if (is == nullptr || is->path != way.path) return FileProblem{way.path, "the project no longer has " + way.name + " there", false};
        if (way.name != way.name_now && s_.project()->document(way.name_now) != nullptr) return FileProblem{way.path_now, "document already exists: " + way.name_now, false};
        return std::nullopt;
    }
    bool turn_beside(bool forward, std::string&) override { writes.read(forward); return true; }
    bool turn(bool forward, OnChange, std::string& error) override {
        const Names way = forward ? m_ : m_.back();
        scene::Project* project = s_.project();
        const auto row = project == nullptr ? std::vector<scene::DocumentEntry>::iterator{} : std::ranges::find_if(project->documents(), [&](const scene::DocumentEntry& d) { return d.name == way.name && d.path == way.path; });
        if (project == nullptr || row == project->documents().end()) { error = "the project no longer has " + way.name + " in " + way.path; return false; }
        const OpenDocument* open = s_.document(way.name);
        const std::string title(open != nullptr ? open->doc->name() : std::string_view());
        row->name = way.name_now;
        row->path = way.path_now;
        s_.rename_document(way.name, way.name_now);
        if (OpenDocument* now = s_.document(way.name_now); now != nullptr) {
            if (forward) title_ = title; else if (title_) now->doc->set_name(*title_);
        }
        writes.note(s_, forward);
        (void)follow_value(project->settings(), way, {});
        for (scene::Profile& p : project->profiles()) (void)follow_value(p.settings, way, {});
        for (const std::unique_ptr<OpenDocument>& d : s_.documents()) document(*d, way);
        if (const std::string at = way.moved("assets/" + s_.asset_selection); at.starts_with("assets/")) s_.asset_selection = at.substr(7);
        s_.touch("project");
        if (way.prefab) {
            if (const scene::Document* const was = s_.in_window() ? s_.held_prefabs().held(way.path) : nullptr) s_.hold_prefab(way.path_now, std::make_unique<scene::Document>(was->copy()));
            s_.touch_prefabs(way.path_now);
        }
        s_.renew_recovery_copy();
        return true;
    }
    OwnWrites writes;
    std::map<std::string, std::size_t> in_files;  // how many strings the step rewrites in the files of a document, by its folder before it

private:
    void document(OpenDocument& d, const Names& way) {
        std::size_t turned = 0;
        for (auto& [type, v] : d.doc->singletons()) turned += follow_value(v, way, type);
        for (const scene::LocalId id : d.doc->all()) {
            scene::Entity& e = *d.doc->find(id);
            for (auto& [type, v] : e.components) turned += follow_value(v, way, type);
            if (e.prefab == nullptr) continue;
            if (std::string at = way.moved(e.prefab->path); !at.empty()) { e.prefab->path = std::move(at); ++turned; }
            for (scene::Override& o : e.prefab->overrides) turned += follow_value(o.value, way, last_part(o.path));
        }
        if (turned == 0) return;
        ++d.revision;
        std::string folder, error;
        (void)s_.project()->scene_relative(d.name, folder, error);
        const auto written = in_files.find(folder == way.path_now ? m_.path : folder);
        // its files did not change alike: an edit that names the document is unsaved, or was saved since
        if (d.dirty || turned != (written != in_files.end() ? written->second : 0)) s_.mark_unsaved(d);
    }
    Session& s_;
    Names m_;
    std::optional<std::string> title_;  // what the open document's file called it
};

// ---- the search and the step ----
struct Rename {
    Names names;
    std::set<std::string> documents;  // the folder of every document
    std::string kind;
    bool force = false, client = false;
    Ask ask;
    SearchOutcome found;
};

// A document as a person or a script names it: by its folder, with or without assets/, or by its name. Null for a world and for none.
const scene::DocumentEntry* document_named(const scene::Project& project, const std::string& given) {
    const scene::DocumentEntry* entry = project.document_by_path(given);
    if (entry == nullptr) entry = project.document(given);
    if (entry == nullptr && !given.starts_with("assets/")) entry = project.document_by_path("assets/" + given);
    return entry != nullptr && (entry->kind == "scene" || entry->kind == "prefab") ? entry : nullptr;
}
bool read_project(const SearchOutcome& found, Value& v, std::string& error) {
    core::json::ParseError unreadable;
    if (!found.project_json) { error = "project.json " + (found.project_json_problem.empty() ? std::string("cannot be read") : found.project_json_problem); return false; }
    if (!core::json::parse(platform::without_utf8_bom(*found.project_json), v, unreadable)) { error = "project.json is no JSON"; return false; }
    return true;
}
// The place of its row among the documents of project.json; false with the reason without one.
bool row_of(const Value& project, const Names& m, std::size_t& at, std::string& error) {
    const Value* rows = project.find("documents");
    const auto is = [](const Value& row, const char* key, const std::string& text) { const Value* x = row.find(key); return x != nullptr && x->type() == Type::String && x->as_string() == text; };
    at = 0;
    if (rows != nullptr && rows->type() == Type::Array) while (at < rows->as_array().size() && !(is(rows->as_array()[at], "name", m.name) && is(rows->as_array()[at], "path", m.path))) ++at;
    if (rows != nullptr && rows->type() == Type::Array && at < rows->as_array().size()) return true;
    error = "project.json on the disk has no " + m.name + " in " + m.path + ": save the project first";
    return false;
}

bool look(const Rename& r, const std::string& path, const ParsedFile& parsed, const std::string* text, FileRefs& f) {
    const std::optional<TextKind> kind = text_kind(path);
    const auto names_it = [&](const std::string& x) { return r.names.named(x); };
    if (kind == TextKind::Code) {  // code stays its author's
        if (const auto x = std::ranges::find_if(parsed.strings, names_it); x != parsed.strings.end()) f.named.push_back(*x);
        return true;
    }
    if (kind != TextKind::Data) return true;
    const bool own = path == r.names.path + "/scene.json";
    if (!own && std::ranges::none_of(parsed.strings, names_it)) return true;
    if (text == nullptr) return false;
    Value v;
    core::json::ParseError error;
    if (!core::json::parse(platform::without_utf8_bom(*text), v, error)) { f.problem = "is no JSON and may name it"; return true; }
    NameWalk w{r.names, {}, {}};
    const bool scene = scene_file(path) || r.documents.contains(document_of(path));
    if (scene) w.entity(v, {}); else w.value(v, {}, {});
    if (own) {
        const Value* title = v.find("name");
        if (title == nullptr || title->type() != Type::String || title->as_string() != r.names.name_now) w.changes.push_back({"/name", title != nullptr ? std::optional<Value>(*title) : std::nullopt, Value(r.names.name_now)});
    }
    f.changes = std::move(w.changes);
    f.named.assign(w.maybe.begin(), w.maybe.end());
    if (scene && !f.changes.empty()) f.scene_hash = scene::file_hash(*text);
    return true;
}

// Its row in project.json and what the settings say about it; false with the reason when the file does not have it.
bool plan_project(const Rename& r, FilePlan& plan, Readers& readers, bool& named, std::string& error) {
    Value v;
    std::size_t at = 0;
    if (!read_project(r.found, v, error) || !row_of(v, r.names, at, error)) return false;
    const std::string row = "/documents/" + std::to_string(at);
    std::vector<ValueChange> changes{{row + "/path", Value(r.names.path), Value(r.names.path_now)}};
    if (r.names.name != r.names.name_now) changes.push_back({row + "/name", Value(r.names.name), Value(r.names.name_now)});
    NameWalk w{r.names, {}, {}};
    for (const char* key : {"settings", "profiles"}) if (const Value* x = v.find(key); x != nullptr) w.value(*x, std::string("/") + key, {});
    for (const std::string& x : w.maybe) readers.emplace_back("project.json", "names " + x);
    named = !w.changes.empty();
    changes.insert(changes.end(), std::make_move_iterator(w.changes.begin()), std::make_move_iterator(w.changes.end()));
    plan.change("project.json", std::move(changes));
    return true;
}

// The second half, on the window's thread: what the files say, what the editor holds, then the step.
void rename_found(Session& s, const Rename& r, const Done& done) {
    if (r.found.changed_during_search) { done(s, CommandResult::fail("files in the project changed during the search, nothing was renamed: do it again")); return; }
    const scene::DocumentEntry* now = s.project() != nullptr && !s.playing() ? s.project()->document(r.names.name) : nullptr;
    std::string error;
    if (now == nullptr || now->path != r.names.path) { done(s, CommandResult::fail("the project changed while its files were read: " + r.names.name)); return; }
    if (project_doc_clash(*s.project(), r.names.name_now, r.names.path_now, error, r.names.path)) { done(s, CommandResult::fail(error)); return; }
    FilePlan plan("Rename " + r.names.name);
    plan.beside = true;
    plan.move(r.names.path, r.names.path_now);
    const auto state = std::make_shared<RenamedDocument>(s, r.names);
    Readers readers, unchecked;
    Array rewritten;
    bool in_project = false, in_assets = r.names.path.starts_with("assets/");
    if (!plan_project(r, plan, readers, in_project, error)) { done(s, CommandResult::fail(error)); return; }
    if (in_project) rewritten.emplace_back("project.json");
    for (const FileRefs& f : r.found.files) {
        if (s.assets() != nullptr && f.path.starts_with("assets/") && s.assets()->package_asset(f.path.substr(7))) continue;
        if (!f.problem.empty()) unchecked.emplace_back(f.path.empty() ? std::string("the project's folder") : f.path, f.problem);
        for (const std::string& x : f.named) readers.emplace_back(f.path, "names " + x);
        if (f.changes.empty()) continue;
        const std::string to = inside(f.path, r.names.path) ? r.names.moved(f.path) : f.path;
        const std::size_t values = static_cast<std::size_t>(std::ranges::count_if(f.changes, [](const ValueChange& c) { return c.pointer != "/name"; }));
        plan.change(to, f.changes);
        if (values != 0) rewritten.emplace_back(to);
        in_assets = in_assets || to.starts_with("assets/");
        if (f.scene_hash == 0) continue;
        state->writes.add(f.path, to, f.scene_hash);
        if (values != 0) state->in_files[document_of(f.path)] += values;
    }
    // Unsaved edits of open documents are counted here, so an edit made before or during the search is never missed.
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (!d->dirty) continue;
        NameWalk w{r.names, {}, {}};
        walk_document(*d->doc, w);
        for (const std::string& x : w.maybe) if (std::pair<std::string, std::string> reader{document_user_path(s, *d), "names " + x}; std::ranges::find(readers, reader) == readers.end()) readers.push_back(std::move(reader));
    }
    readers.insert(readers.end(), unchecked.begin(), unchecked.end());
    if (!readers.empty() && !r.force) {
        const CommandResult no = refused_readers(readers);
        if (!r.ask) { done(s, no); return; }
        if (!r.ask(readers)) { done(s, CommandResult::fail({})); return; }
    }
    plan.with(state);
    if (in_assets && s.assets() != nullptr) plan.with(scanned_state(s, plan));
    Object out{{"name", Value(r.names.name_now)}, {"path", Value(r.names.path_now)}, {"old_name", Value(r.names.name)}, {"old_path", Value(r.names.path)}, {"rewritten", Value(std::move(rewritten))}};
    auto end = [out = std::move(out), done](Session& in, const scene::Result& made, const FileResult& files) {
        if (!made.ok) { done(in, CommandResult::fail(files.problems.empty() ? made.reason : files.text())); return; }
        Object answer(out);
        answer.emplace_back("undo", Value(true));
        done(in, CommandResult::success(Value(std::move(answer))));
    };
    if (r.client) s.run_client_files(std::move(plan), std::move(end)); else s.run_files(std::move(plan), std::nullopt, std::move(end));
}

// The search runs beside the frame of a window, where no save and no other file step comes in between; the step compares what it changes again.
void rename_document(Session& s, const std::string& given, const std::string& name, bool force, Ask ask, const Done& done) {
    const auto refuse = [&](std::string why) { done(s, CommandResult::fail(std::move(why))); };
    std::string error;
    if (s.playing()) { refuse("asset.document.rename refuses while in play mode: stop play mode first"); return; }
    if (!check_writable_project(s, error)) { refuse(error); return; }
    if (given.empty()) { refuse("path is required"); return; }
    if (std::string why = doc_name_error(name); !why.empty()) { refuse(std::move(why)); return; }
    const scene::Project& project = *s.project();
    const scene::DocumentEntry* entry = document_named(project, given);
    if (entry == nullptr) { refuse("scene or prefab document not found: " + given); return; }
    const auto r = std::make_shared<Rename>();
    Names& m = r->names;
    m.name = entry->name;
    m.path = entry->path;
    m.prefab = entry->kind == "prefab";
    const std::string parent(platform::parent_path(m.path));
    m.path_now = below_rel(parent, name);
    if (m.path_now == m.path) {
        done(s, CommandResult::success(Value(Object{{"name", Value(m.name)}, {"path", Value(m.path)}, {"old_path", Value(m.path)}, {"rewritten", Value(Array{})}, {"undo", Value(false)}})));
        return;
    }
    if (std::string why = owned_elsewhere(s); !why.empty()) { refuse(std::move(why)); return; }
    std::string parent_full;
    if (!s.resolved_root()->inside(parent.empty() ? std::string(".") : parent, parent_full, error)) { refuse(error); return; }
    if (text::fold_for_search(name) != text::fold_for_search(platform::file_name(m.path)) && name_taken(platform::join(parent_full, name))) { refuse("target folder already exists: " + m.path_now); return; }
    // a name that is its folder's path below scenes/ or prefabs/ stays that
    const std::string_view root = m.prefab ? kPrefabs : kScenes;
    const bool by_path = m.path.starts_with(root) && m.name == std::string_view(m.path).substr(root.size());
    m.name_now = unique_doc_key(project, by_path ? std::string_view(m.path_now).substr(root.size()) : std::string_view(name), m.path);
    if (project_doc_clash(project, m.name_now, m.path_now, error, m.path)) { refuse(error); return; }
    for (const scene::DocumentEntry& d : project.documents()) {
        r->documents.insert(d.path);
        if (d.name != m.name) m.others.insert(d.name);
    }
    r->force = force;
    r->client = s.client_beside();
    r->ask = std::move(ask);
    const auto search = [r, cache = text_search_cache(s), folder = std::string(s.project_folder())](core::Work& work) {
        search_texts(folder, cache, [&](const std::string& path, const ParsedFile& parsed, const core::ContentHash&, const std::string* text, FileRefs& f) { return look(*r, path, parsed, text, f); }, work, r->found);
    };
    const auto then = [r, done](Session& in, bool cancelled) {
        if (cancelled) { done(in, CommandResult::fail("cancelled, nothing was changed")); return; }
        rename_found(in, *r, done);
    };
    if (!s.look_beside_frame(kTitle, search, then, error, r->client)) refuse(error);
}

// A step's answer: at once, beside the frame of a window, or for a client at the step's end.
CommandResult answer_step(Session& s, const char* title, const char* command, const CommandArgs& a, const std::function<void(Session&, const Done&)>& start) {
    if (!s.client_beside()) return answer_of(title, [&](const Done& done) { start(s, done); });
    // a client hears of the end; the search and the files wait for a step or a save that runs
    struct Beside { bool begun = false, over = false; CommandResult made; };
    const auto run = std::make_shared<Beside>();
    const auto begin = [run, start](Session& to) {
        if (!to.files_running().empty() || to.saving()) return;
        run->begun = true;
        start(to, [run](Session&, const CommandResult& r) { run->over = true; run->made = r; });
    };
    begin(s);
    if (run->over) return run->made;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(title)}}));
    r.later = [run, begin, command, args = a.params](Session& to, CommandResult& out) {
        if (!run->begun) begin(to);
        if (!run->over) return false;
        if (run->made.ok) to.record_command(command, args);
        out = run->made;
        return true;
    };
    return r;
}

constexpr CommandParam kDocumentRename[] = {
    {"path", "string", "scene or prefab document path or name (default: the active scene)", false},
    {"name", "string", "new folder and document name", true},
    {"force", "bool", "also when C# code or a value names it in a way that is not rewritten, or a file cannot be read (default false: refused with the readers)", false},
};
CommandResult asset_document_rename(Session& s, const CommandArgs& a) {
    std::string path = a.str("path");
    if (path.empty() && s.active() != nullptr) path = s.active()->name;
    return answer_step(s, kTitle, "asset.document.rename", a, [path, name = a.str("name"), force = a.flag("force")](Session& in, const Done& done) { rename_document(in, path, name, force, {}, done); });
}

// ---- delete ----
class RemovedDocuments final : public FileParticipant {
public:
    struct Row { scene::DocumentEntry entry; std::size_t at = 0; };  // `at`: its place once the rows before it here are gone
    RemovedDocuments(Session& session, std::vector<Row> rows) : s_(session), rows_(std::move(rows)) {}
    std::optional<FileProblem> refuse(bool forward) const override {
        if (!s_.has_project()) return FileProblem{rows_.front().entry.path, "no project is open", false};
        for (const Row& r : rows_) {
            const scene::DocumentEntry* is = s_.project()->document(r.entry.name);
            if (!forward && (is != nullptr || s_.project()->document_by_path(r.entry.path) != nullptr)) return FileProblem{r.entry.path, "the project has another " + r.entry.name + " by now", false};
            if (forward && (is == nullptr || is->path != r.entry.path)) return FileProblem{r.entry.path, "the project no longer has " + r.entry.name + " there", false};
            const OpenDocument* open = s_.document(r.entry.name);
            if (forward && open != nullptr && (open->dirty || turned_)) return FileProblem{r.entry.path, r.entry.name + (open->dirty ? " has unsaved edits: save it or close it first" : " is open: close it first"), false};
        }
        return std::nullopt;
    }
    bool turn(bool forward, OnChange, std::string& error) override {
        scene::Project* project = s_.project();
        if (project == nullptr) { error = "no project is open"; return false; }
        std::vector<scene::DocumentEntry>& all = project->documents();
        if (forward) {
            for (const Row& r : rows_) {
                if (s_.document(r.entry.name) != nullptr) s_.close_scene(r.entry.name);
                std::erase_if(all, [&](const scene::DocumentEntry& d) { return d.name == r.entry.name && d.path == r.entry.path; });
                if (const std::string at = "assets/" + s_.asset_selection; at == r.entry.path || inside(at, r.entry.path)) s_.asset_selection.clear();
            }
        } else {
            for (auto r = rows_.rbegin(); r != rows_.rend(); ++r) all.insert(all.begin() + static_cast<std::ptrdiff_t>(std::min(r->at, all.size())), r->entry);
        }
        turned_ = true;
        s_.touch("project");
        for (const Row& r : rows_) if (r.entry.kind == "prefab") s_.touch_prefabs(r.entry.path);
        return true;
    }

private:
    Session& s_;
    std::vector<Row> rows_;
    bool turned_ = false;
};

struct Removal {
    std::vector<Names> documents;       // each leads nowhere: name_now and path_now are no place
    std::set<std::string> all;          // the folder of every document of the project
    bool client = false, force = false;
    bool person = false;                // somebody at the window is asked; else what is in use is refused
    SearchOutcome found;
    std::set<std::string> missing;      // folders nobody has any more: only their rows go
    std::string problem;                // why a folder does not go, empty when each is its document's own

    [[nodiscard]] bool goes(std::string_view path) const { return std::ranges::any_of(documents, [&](const Names& m) { return path == m.path || inside(path, m.path); }); }
};
void add_names(const NameWalk& w, std::set<std::string>& out) {
    for (const ValueChange& c : w.changes) if (c.before && c.before->type() == Type::String) out.insert(c.before->as_string());
    out.insert(w.maybe.begin(), w.maybe.end());
}
bool look_for_users(const Removal& r, const std::string& path, const ParsedFile& parsed, const std::string* text, FileRefs& f) {
    const std::optional<TextKind> kind = text_kind(path);
    if (r.goes(path) || (kind != TextKind::Code && kind != TextKind::Data)) return true;
    std::set<std::string> uses;
    if (kind == TextKind::Code) {
        for (const std::string& x : parsed.strings) if (std::ranges::any_of(r.documents, [&](const Names& m) { return m.named(x); })) uses.insert(x);
    } else {
        if (std::ranges::none_of(parsed.strings, [&](const std::string& x) { return std::ranges::any_of(r.documents, [&](const Names& m) { return m.named(x); }); })) return true;
        if (text == nullptr) return false;
        Value v;
        core::json::ParseError error;
        if (!core::json::parse(platform::without_utf8_bom(*text), v, error)) { f.problem = "is no JSON and may name it"; return true; }
        for (const Names& m : r.documents) {
            NameWalk w{m, {}, {}};
            if (scene_file(path) || r.all.contains(document_of(path))) w.entity(v, {}); else w.value(v, {}, {});
            add_names(w, uses);
        }
    }
    f.named.assign(uses.begin(), uses.end());
    return true;
}

// A document's own folder is the one with its scene.json, however the rows of project.json spell the way there.
void check_folders(Removal& r, const std::string& root) {
    const auto scene_of = [&](std::string_view folder, platform::FileIdentity& id) { return platform::file_identity(platform::join(platform::join(root, folder), "scene.json"), id); };
    for (const Names& m : r.documents) {
        platform::FileIdentity own, other;
        if (!platform::exists(platform::join(root, m.path))) { r.missing.insert(m.path); continue; }
        if (!scene_of(m.path, own)) { r.problem = m.path + " has no scene.json, so it is not the folder of " + m.name + ": correct its row in project.json"; return; }
        for (const std::string& d : r.all) {
            if (r.goes(d)) continue;
            for (std::string at = d; !at.empty(); at = std::string(platform::parent_path(at)))
                if (scene_of(at, other) && other.volume == own.volume && other.file == own.file) { r.problem = m.path + " is on the drive the folder of " + d + " as well, or holds it: correct their rows in project.json"; return; }
        }
    }
}

std::string delete_question(const std::vector<std::string>& paths, const Readers& users, const Readers& unchecked) {
    std::string text = "Move to the trash?";
    const auto list = [&text](const auto& all, const auto& line) {
        for (std::size_t i = 0; i < std::min<std::size_t>(all.size(), 12); ++i) text += "\n" + line(all[i]);
        if (all.size() > 12) text += "\nand " + std::to_string(all.size() - 12) + " more";
    };
    const auto pair = [](const std::pair<std::string, std::string>& x) { return x.first + " " + x.second; };
    list(paths, [](const std::string& x) { return x; });
    if (!users.empty()) { text += "\n\nStill in use:"; list(users, pair); text += "\n\nThey find nothing there after the delete."; }
    if (!unchecked.empty()) { text += "\n\nNobody could look into these, they may use them too:"; list(unchecked, pair); }
    return text;
}

// The second half, on the window's thread: who uses them, then the step.
void remove_found(Session& s, const Removal& r, const AssetUsers& inside_assets, const Done& done) {
    const auto refuse = [&](std::string why) { done(s, CommandResult::fail(std::move(why))); };
    if (r.found.changed_during_search) { refuse("files in the project changed during the search, nothing was deleted: do it again"); return; }
    if (s.project() == nullptr || s.playing()) { refuse("the project changed while its files were read"); return; }
    std::string error;
    Value project;
    if (!read_project(r.found, project, error)) { refuse(error); return; }
    Readers users, unchecked;
    std::vector<ValueChange> gone;
    std::vector<RemovedDocuments::Row> rows;
    std::vector<std::string> paths, in_assets;
    std::set<std::string> said;
    for (const Names& m : r.documents) {
        const scene::DocumentEntry* now = s.project()->document(m.name);
        if (now == nullptr || now->path != m.path) { refuse("the project changed while its files were read: " + m.name); return; }
        std::size_t at = 0;
        if (!row_of(project, m, at, error)) { refuse(error); return; }
        // both lists are put back in the opposite order, so each place counts without the rows before it
        const auto rest = [&](std::size_t place, const auto& taken) { return place - static_cast<std::size_t>(std::ranges::count_if(taken, [&](std::size_t t) { return t < place; })); };
        std::vector<std::size_t> on_disk, in_memory;
        for (const Names& before : r.documents) {
            if (&before == &m) break;
            std::size_t place = 0;
            if (row_of(project, before, place, error)) on_disk.push_back(place);
            in_memory.push_back(static_cast<std::size_t>(s.project()->document(before.name) - s.project()->documents().data()));
        }
        gone.push_back({"/documents" + entry_part("name", m.name), project.find("documents")->as_array()[at], std::nullopt, rest(at, on_disk)});
        rows.push_back({*now, rest(static_cast<std::size_t>(now - s.project()->documents().data()), in_memory)});
        paths.push_back(m.path);
        if (m.path.starts_with("assets/") && !r.missing.contains(m.path)) in_assets.push_back(m.path.substr(7));
        NameWalk w{m, {}, {}};
        for (const char* key : {"settings", "profiles"}) if (const Value* x = project.find(key); x != nullptr) w.value(*x, std::string("/") + key, {});
        add_names(w, said);
    }
    for (const std::string& x : said) users.emplace_back("project.json", "names " + x);
    for (const FileRefs& f : r.found.files) {
        if (!f.problem.empty()) unchecked.emplace_back(f.path.empty() ? std::string("the project's folder") : f.path, f.problem);
        for (const std::string& x : f.named) users.emplace_back(f.path, "names " + x);
    }
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (!d->dirty || std::ranges::any_of(r.documents, [&](const Names& m) { return m.name == d->name; })) continue;
        std::set<std::string> uses;
        for (const Names& m : r.documents) { NameWalk w{m, {}, {}}; walk_document(*d->doc, w); add_names(w, uses); }
        for (const scene::LocalId id : d->doc->all()) if (const scene::Entity& e = *d->doc->find(id); e.prefab != nullptr && r.goes(e.prefab->path)) uses.insert(e.prefab->path);
        for (const std::string& x : uses) if (std::pair<std::string, std::string> user{document_user_path(s, *d), "names " + x}; std::ranges::find(users, user) == users.end()) users.push_back(std::move(user));
    }
    // what else lies in a folder below assets/ may be used without the document
    for (const AssetUser& u : inside_assets.users)
        if (!r.goes(u.user) && std::ranges::none_of(r.documents, [&](const Names& m) { return "assets/" + u.asset == m.path + "/scene.json"; })) users.emplace_back(u.user, "uses assets/" + u.asset);
    if (r.person) {
        if (!s.ask_delete_documents || !s.ask_delete_documents(delete_question(paths, users, unchecked))) { done(s, CommandResult::fail({})); return; }
    } else if (!r.force && !(users.empty() && unchecked.empty())) {
        Readers all = users;
        all.insert(all.end(), unchecked.begin(), unchecked.end());
        Array out;
        std::string list;
        for (const auto& [user, what] : all) { if (out.size() < 8) list += (list.empty() ? "" : ", ") + user + " " + what; out.emplace_back(Value(Object{{"user", Value(user)}, {"what", Value(what)}})); }
        CommandResult no = CommandResult::fail(list + (all.size() > 8 ? " and more" : "") + "; they would find nothing there: change them first, or pass force=true");
        no.value = Value(Object{{"users", Value(std::move(out))}});
        done(s, no);
        return;
    }
    FilePlan plan("Delete " + (paths.size() == 1 ? r.documents.front().name : std::to_string(paths.size()) + " scenes and prefabs"));
    plan.beside = true;
    plan.trash = true;
    for (const std::string& p : paths) if (!p.starts_with("assets/") && !r.missing.contains(p)) plan.remove(p);
    if (!in_assets.empty()) plan_delete(s, in_assets, plan);  // with their rows in the manifest
    plan.change("project.json", std::move(gone));
    plan.with(std::make_shared<RemovedDocuments>(s, std::move(rows)));
    Array names, folders;
    for (const Names& m : r.documents) { names.emplace_back(m.name); folders.emplace_back(m.path); }
    auto end = [out = Object{{"deleted", Value(std::move(names))}, {"paths", Value(std::move(folders))}, {"undo", Value(true)}}, done](Session& in, const scene::Result& made, const FileResult& files) {
        done(in, made.ok ? CommandResult::success(Value(out)) : CommandResult::fail(files.problems.empty() ? made.reason : files.text()));
    };
    if (r.client) s.run_client_files(std::move(plan), std::move(end)); else s.run_files(std::move(plan), std::nullopt, std::move(end));
}

void remove_documents(Session& s, const std::vector<std::string>& given, bool force, bool person, const Done& done) {
    const auto refuse = [&](std::string why) { done(s, CommandResult::fail(std::move(why))); };
    std::string error;
    if (s.playing()) { refuse("asset.document.delete refuses while in play mode: stop play mode first"); return; }
    if (!check_writable_project(s, error)) { refuse(error); return; }
    if (given.empty()) { refuse("path or paths is required"); return; }
    if (std::string why = owned_elsewhere(s); !why.empty()) { refuse(std::move(why)); return; }
    const scene::Project& project = *s.project();
    const auto r = std::make_shared<Removal>();
    for (const std::string& one : given) {
        const scene::DocumentEntry* entry = document_named(project, one);
        if (entry == nullptr) { refuse("scene or prefab document not found: " + one); return; }
        if (r->goes(entry->path)) continue;
        std::string plain, why;
        if (!platform::fold_relative(entry->path, plain, why) || plain != entry->path || std::ranges::none_of(std::array{kScenes, kPrefabs, std::string_view("assets/")}, [&](std::string_view top) { return entry->path.size() > top.size() && entry->path.starts_with(top); })) {
            refuse(entry->name + " names " + entry->path + " in project.json, which is no folder below scenes, prefabs or assets: correct its row there");
            return;
        }
        if (entry->boot) { refuse(entry->name + " is the scene the game starts with: build.scenes boot=<another scene> first"); return; }
        if (const OpenDocument* open = s.document(entry->name); open != nullptr && (open->dirty || s.saving(entry->name))) { refuse(entry->name + (open->dirty ? " has unsaved edits: save it or close it first" : " is being saved")); return; }
        Names m;
        m.name = entry->name;
        m.path = entry->path;
        m.name_now = m.path_now = "\x1f";
        m.prefab = entry->kind == "prefab";
        r->documents.push_back(std::move(m));
    }
    for (const scene::DocumentEntry& d : project.documents()) {
        r->all.insert(d.path);
        const bool goes = std::ranges::any_of(r->documents, [&](const Names& m) { return m.path == d.path; });
        if (!goes && r->goes(d.path)) { refuse(d.name + " lies inside a folder that would go: move or delete it as well"); return; }
        for (Names& m : r->documents) if (d.name != m.name) m.others.insert(d.name);
    }
    r->client = s.client_beside();
    r->force = force;
    r->person = person;
    const auto search = [r, cache = text_search_cache(s), folder = std::string(s.project_folder())](core::Work& work) {
        search_texts(folder, cache, [&](const std::string& path, const ParsedFile& parsed, const core::ContentHash&, const std::string* text, FileRefs& f) { return look_for_users(*r, path, parsed, text, f); }, work, r->found);
        check_folders(*r, folder);
    };
    const auto then = [r, done](Session& in, bool cancelled) {
        if (cancelled || !r->problem.empty()) { done(in, CommandResult::fail(cancelled ? std::string("cancelled, nothing was changed") : r->problem)); return; }
        std::vector<std::string> folders;
        for (const Names& m : r->documents) if (m.path.starts_with("assets/") && !r->missing.contains(m.path)) folders.push_back(m.path.substr(7));
        if (r->force || folders.empty()) { remove_found(in, *r, {}, done); return; }
        find_asset_users(in, folders, true, [r, done](Session& at, const AssetUsers& users) {
            if (users.cancelled || !users.error.empty()) { done(at, CommandResult::fail(users.cancelled ? std::string("cancelled, nothing was changed") : users.error)); return; }
            remove_found(at, *r, users, done);
        });
    };
    if (!s.look_beside_frame(kDeleteTitle, search, then, error, r->client)) refuse(error);
}

constexpr CommandParam kDocumentDelete[] = {
    {"path", "string", "one scene or prefab by its folder or its name", false},
    {"paths", "array", "several of them, which go in one step", false},
    {"force", "bool", "also when scenes, data, settings or code name them, or a file cannot be read (default false: refused with the users)", false},
};
CommandResult asset_document_delete(Session& s, const CommandArgs& a) {
    std::vector<std::string> paths;
    if (std::string one = a.str("path"); !one.empty()) paths.push_back(std::move(one));
    if (const Value* all = a.get("paths"); all != nullptr) {
        if (all->type() != Type::Array) return CommandResult::fail("paths is a list of scenes and prefabs");
        for (const Value& p : all->as_array()) { if (p.type() != Type::String) return CommandResult::fail("paths is a list of scenes and prefabs"); paths.push_back(p.as_string()); }
    }
    const bool force = a.flag("force");
    if (!force && s.ask_delete_documents && !s.asks_nobody()) {  // the menu and the palette: asked as in the Project window, which records it at its end
        ask_and_delete_documents(s, paths, {});
        CommandResult r = CommandResult::success(Value(Object{{"running", Value(kDeleteTitle)}}));
        r.later = [](Session&, CommandResult&) { return true; };
        return r;
    }
    return answer_step(s, kDeleteTitle, "asset.document.delete", a, [paths, force](Session& in, const Done& done) { remove_documents(in, paths, force, false, done); });
}
}  // namespace

void ask_and_rename_document(Session& s, const std::string& path, const std::string& name, std::function<void(Session&, const std::string& path)> then) {
    Value args(Object{{"path", Value(path)}, {"name", Value(name)}, {"force", Value(true)}});  // a replay asks nobody
    rename_document(s, path, name, false, [](const Readers& readers) { return go_on(kTitle, "Rename", readers); }, [args = std::move(args), then = std::move(then)](Session& in, const CommandResult& r) {
        if (r.ok && r.value.find("undo")->as_bool()) in.record_command("asset.document.rename", args);
        if (!r.ok && !r.error.empty()) { in.log(core::Severity::Warning, "assets", "rename: " + r.error); (void)told(kTitle, r); }
        if (then) then(in, r.ok ? r.value.find("path")->as_string() : std::string());
    });
}

void ask_and_delete_documents(Session& s, const std::vector<std::string>& paths, std::function<void(Session&)> then) {
    Array list;
    for (const std::string& p : paths) list.emplace_back(p);
    Value args(Object{{"paths", Value(std::move(list))}, {"force", Value(true)}});  // a replay asks nobody
    remove_documents(s, paths, false, true, [args = std::move(args), then = std::move(then)](Session& in, const CommandResult& r) {
        if (r.ok) in.record_command("asset.document.delete", args);
        if (!r.ok && !r.error.empty()) { in.log(core::Severity::Warning, "assets", "delete: " + r.error); (void)told(kDeleteTitle, r); }
        if (r.ok && then) then(in);
    });
}

JAGE_EDITOR_COMMAND("asset.document.rename", "Rename Scene or Prefab", "Asset", "", "renames a scene or prefab document as one undo step: its folder, project.json and what scenes, prefabs, data assets and settings say about it; refused with the readers when code or a value names it in a way that is not rewritten", kDocumentRename, &asset_document_rename, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.document.delete", "Delete Scene or Prefab", "Asset", "", "moves scenes and prefabs to the system's trash as one undo step, with their entries in project.json; what other scenes, data, settings or code name is refused with its users, and so are the scene the game starts with and one with unsaved edits", kDocumentDelete, &asset_document_delete, true, false, true, None);

}  // namespace jage::editor
