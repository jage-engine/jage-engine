// The project's files as a person edits them: move, rename, new folder, duplicate, delete, import (manual 14, "Editing files").
#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "asset_text.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/natural.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
// an asset path that names a file below assets/, as Database::file checks it
bool on_disk(const assets::Database& db, const std::string& path) { std::string full, error; return db.file(path, full, error) && platform::exists(full); }
using namespace text_refs;
using namespace file_steps;

std::string parent_of(std::string_view path) { const std::size_t slash = path.rfind('/'); return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash)); }
std::string name_of(std::string_view path) { return std::string(path.substr(path.rfind('/') + 1)); }
std::string below(const std::string& folder, const std::string& name) { return folder.empty() ? name : folder + "/" + name; }
bool inside(std::string_view path, std::string_view folder) { return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/'; }
std::string folded(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32); return s; }
Array names(const std::vector<std::string>& paths) { Array a; for (const std::string& p : paths) a.emplace_back(p); return a; }

std::string name_error(std::string_view name) {
    if (name.empty()) return "a name is needed";
    if (name.front() == '.' || name.back() == '.' || name.front() == ' ' || name.back() == ' ') return "a name does not start or end with a dot or a space";
    for (const char c : name) if (static_cast<unsigned char>(c) < 0x20 || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos) return "a name holds none of / \\ : * ? \" < > |";
    return {};
}

// The ending a name keeps: ".png", and ".material.json" of a JSON file, whose kind stands before it.
std::string ending_of(std::string_view name) {
    std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    if (name.substr(dot) == ".json") if (const std::size_t kind = name.substr(0, dot).rfind('.'); kind != std::string_view::npos && kind != 0) dot = kind;
    return std::string(name.substr(dot));
}

// ---- what the moves change in a text ----
struct Moves {
    std::vector<assets::SourceMove> list;
    std::shared_ptr<const PathSet> paths;  // what lay below assets/ before the moves
    std::set<std::string> keys;            // Resources keys that change with the folder
    bool back = false;                     // the way back: `list` is turned round
    std::set<std::string> documents;       // the folders of the scenes and prefabs below assets/
    [[nodiscard]] bool scene(const std::string& path) const { return scene_file(path) || documents.contains(document_of(path)); }
    // The path after the moves, empty when the text names no asset or folder that moves.
    [[nodiscard]] std::string now(std::string_view path) const {
        if (path.empty() || (!back && !paths->contains(path))) return {};
        std::string to = assets::moved_path(list, path);
        return to == path || (back && !paths->contains(to)) ? std::string() : to;
    }
    [[nodiscard]] Moves reversed() const {
        Moves out{list, paths, {}, !back, documents};
        for (assets::SourceMove& m : out.list) std::swap(m.from, m.to);
        return out;
    }
};
enum class Bare : std::uint8_t { No, Files, Words };  // whether a path without assets/ in front counts, and a folder's bare word too
// A string that names a moved place, as it reads afterwards; `maybe` when it only looks like one.
std::string follow(std::string_view text, const Moves& m, Bare bare, bool& maybe) {
    std::size_t head = 0;
    if (const std::size_t colon = text.find(':'); colon != std::string_view::npos && colon < text.find('/')) head = colon + 1;
    bool rooted = text.starts_with("asset:");
    if (text.substr(head).starts_with("assets/")) { head += 7; rooted = true; }
    const std::size_t end = std::min(text.find('#', head), text.size());
    const std::string_view path = text.substr(head, end - head);
    const std::string now = m.now(path);
    if (now.empty()) return {};
    const bool word = path.find('/') == std::string_view::npos && path.find('.') == std::string_view::npos;
    if (!rooted && (bare == Bare::No || (word && bare == Bare::Files))) { maybe = true; return {}; }
    return std::string(text.substr(0, head)) + now + std::string(text.substr(end));
}
// Every value of a JSON text that names a moved place, by its pointer.
struct Walk {
    const Moves& m;
    bool scene = false;                 // a scene's or prefab's file: bare paths count in its components alone, prefab.path never
    std::vector<ValueChange> changes;
    std::vector<std::string> maybe;     // strings that look like one
    void value(const Value& v, const std::string& pointer, Bare bare) {
        if (v.type() == Type::String) {
            bool looks = false;
            if (std::string now = follow(v.as_string(), m, bare, looks); !now.empty()) changes.push_back({pointer, v, Value(std::move(now))});
            else if (looks) maybe.push_back(v.as_string());
        } else if (v.type() == Type::Array) {
            for (std::size_t i = 0; i < v.as_array().size(); ++i) value(v.as_array()[i], pointer + "/" + std::to_string(i), bare);
        } else if (v.type() == Type::Object) {
            for (const auto& [k, x] : v.as_object()) {
                const bool holds = scene && bare == Bare::No && (k == "components" || k == "singletons" || k == "overrides");
                if (scene && bare == Bare::No && k == "path") continue;  // of a prefab instance: below the project, not below assets/
                if (bool looks = false; !follow(k, m, bare, looks).empty()) maybe.push_back(k);
                value(x, pointer + pointer_part(k), holds ? Bare::Files : bare);
            }
        }
    }
};
std::string relative_to(const std::string& folder, const std::string& target) {
    std::string from = folder, up;
    while (!from.empty() && !inside(target, from)) { up += "../"; from = parent_of(from); }
    return up + (from.empty() ? target : target.substr(from.size() + 1));
}
std::string encoded(const std::string& text) {
    std::string out;
    for (const char c : text) switch (c) { case '&': out += "&amp;"; break; case '<': out += "&lt;"; break; case '>': out += "&gt;"; break; case '"': out += "&quot;"; break; case '\'': out += "&apos;"; break; default: out.push_back(c); }
    return out;
}
// The src attributes and url() of a markup or stylesheet that go from folder `was` to `is`, each through its format's escaping.
bool follow_links(const std::string& text, const std::string& was, const std::string& is, bool markup, const Moves& m, std::string& out, std::string& error) {
    std::size_t copied = 0;
    out.clear();
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool src = text.compare(i, 4, "src=") == 0;
        if (!src && text.compare(i, 4, "url(") != 0) continue;
        std::size_t start = i + 4;
        const char quote = start < text.size() && (text[start] == '"' || text[start] == '\'') ? text[start] : '\0';
        if (quote != '\0') ++start; else if (src) continue;
        const std::size_t end = text.find(quote != '\0' ? quote : ')', start);
        if (end == std::string::npos) break;
        const std::string raw = text.substr(start, end - start), link = markup ? decoded(raw) : raw;
        const bool rooted = link.starts_with("asset:");
        const std::string target = rooted ? link.substr(6) : resolved_in(was, link);
        i = end;
        if (target.empty() || !m.paths->contains(target)) continue;
        const std::string moved = assets::moved_path(m.list, target), now = rooted ? "asset:" + moved : relative_to(is, moved);
        if (now == link || (!rooted && resolved_in(is, link) == moved)) continue;
        if (!src && now.find_first_of(quote != '\0' ? std::string("\\\r\n") + quote : std::string("()'\"\\ \t\r\n")) != std::string::npos) { error = "its url(" + raw + ") cannot hold the name " + now; return false; }
        out += text.substr(copied, start - copied) + (markup ? encoded(now) : now);
        copied = end;
    }
    if (copied != 0) out += text.substr(copied);
    return true;
}

// ---- states in memory that go with the files ----
// A value in memory with every place that moved as it reads afterwards; how many strings changed.
std::size_t follow_value(Value& v, const Moves& m, Bare bare) {
    Walk w{m, false, {}, {}};
    w.value(v, {}, bare);
    if (!w.changes.empty()) apply_values(v, w.changes, true);
    return w.changes.size();
}
// The Project window's index built beside the frame from the database as a step left it, for the window's part of the step.
struct NextIndex {
    std::unique_ptr<AssetIndex> index;
    std::uint64_t database = 0, folders = 0;
    void build(Session& s) {
        const auto hold = s.asset_lock();
        index = std::make_unique<AssetIndex>();
        index->rebuild(*s.assets());
        database = s.assets()->revision();
        folders = s.assets()->folders_revision();
    }
    void adopt(Session& s) {
        if (index != nullptr) adopt_asset_index(s, std::move(*index), database, folders);
        index.reset();
    }
};

// The asset database, open documents and the project's settings after a move. What is open when the step turns follows by value, the way the
// files do: a document opened since it was made, and a component no schema knows, go along.
class MovedState final : public FileParticipant {
public:
    MovedState(Session& session, Moves moves) : s(session), m(std::move(moves)), writes(session.resolved_root()) {}
    std::optional<FileProblem> refuse(bool) const override { return s.assets() == nullptr ? std::optional<FileProblem>({"assets", "no asset database is open", false}) : std::nullopt; }
    bool turn_beside(bool forward, std::string& error) override {
        const Moves way = forward ? m : m.reversed();
        database(way);
        if (!settle_files(s, false, error)) { database(way.reversed()); return false; }
        writes.read(forward);
        if (s.step_beside()) next.build(s);
        return true;
    }
    bool turn(bool forward, OnChange, std::string&) override {
        const Moves way = forward ? m : m.reversed();
        writes.note(s, forward);
        for (const std::unique_ptr<OpenDocument>& d : s.documents()) document(*d, way);
        if (scene::Project* project = s.project(); project != nullptr) {
            (void)follow_value(project->settings(), way, Bare::No);
            for (scene::Profile& p : project->profiles()) (void)follow_value(p.settings, way, Bare::No);
        }
        s.asset_selection = assets::moved_path(way.list, s.asset_selection);
        s.touch("assets");
        s.check_prefab_files(true);  // a closed prefab's file names the new path too
        next.adopt(s);
        return true;
    }
    Session& s;
    Moves m;
    NextIndex next;
    std::map<std::string, std::vector<ValueChange>> files;  // the scene files the step rewrites, below the project
    OwnWrites writes;

private:
    void database(const Moves& way) {
        const auto hold = s.asset_lock();
        s.assets()->sources_moved(way.list, false);
        const auto manifest = s.assets()->manifest_snapshot();
        for (const assets::ManifestEntry& e : manifest->entries()) {
            if (e.settings.is_null()) continue;
            Value now = e.settings;
            if (follow_value(now, way, Bare::Files) != 0) (void)s.assets()->set_entry_settings(e.id, std::move(now));
        }
    }
    void document(OpenDocument& d, const Moves& way) {
        std::size_t turned = 0, in_files = 0;
        for (auto& [name, v] : d.doc->singletons()) turned += follow_value(v, way, Bare::Files);
        for (const scene::LocalId id : d.doc->all()) {
            scene::Entity& e = *d.doc->find(id);
            for (auto& [name, v] : e.components) turned += follow_value(v, way, Bare::Files);
            if (e.prefab != nullptr) for (scene::Override& o : e.prefab->overrides) turned += follow_value(o.value, way, Bare::Files);
        }
        if (turned == 0) return;
        ++d.revision;
        std::string folder, error;
        if (s.project()->scene_relative(d.name, folder, error)) for (const auto& [path, values] : files) if (document_of(path) == folder) in_files += values.size();
        // its files did not change alike: an edit that names the place is unsaved, or was saved since
        if (d.dirty || turned != in_files) s.mark_unsaved(d);
    }
};
// The asset database after files came or went; copies get the import settings of their originals.
class ScannedState final : public FileParticipant {
public:
    ScannedState(Session& session, const FilePlan& plan) : s(session), only(plan.touched("assets/")) {}
    std::optional<FileProblem> refuse(bool) const override { return s.assets() == nullptr ? std::optional<FileProblem>({"assets", "no asset database is open", false}) : std::nullopt; }
    bool turn(bool, OnChange, std::string&) override {
        s.touch("assets");
        next.adopt(s);
        return true;
    }
    bool turn_beside(bool forward, std::string& error) override {
        if (!settle(forward, error)) return false;
        if (s.step_beside()) next.build(s);
        return true;
    }
    Session& s;
    std::vector<std::pair<std::string, std::string>> copies;
    std::vector<assets::ManifestEntry> made;  // the entries the files of this step got
    std::vector<assets::ManifestEntry> gone;  // the entries of the files it removes

private:
    NextIndex next;
    std::vector<std::string> only;  // what the step touches: the pass looks at nothing else
    bool settle(bool forward, std::string& error) {
        const auto entries = [this] { const auto hold = s.asset_lock(); return s.assets()->manifest_snapshot(); };
        std::set<std::uint64_t> known;
        if (forward) {
            const auto before = entries();
            for (const assets::ManifestEntry& e : before->entries()) known.insert(e.id.value);
            const auto hold = s.asset_lock();
            s.assets()->put_entries(made);
        } else {
            const auto hold = s.asset_lock();
            s.assets()->put_entries(gone);
        }
        if (!settle_files(s, true, error, only)) return false;
        const auto manifest = entries();
        if (!forward) {
            // what the step brought leaves the manifest with its files, and keeps its ids for a redo
            std::vector<assets::AssetId> ids;
            for (const assets::ManifestEntry& e : made) ids.push_back(e.id);
            { const auto hold = s.asset_lock(); made = s.assets()->take_entries(ids); }
            return made.empty() || settle_files(s, true, error, only);
        }
        made.clear();
        for (const assets::ManifestEntry& e : manifest->entries()) if (!known.contains(e.id.value)) made.push_back(e);
        if (!gone.empty()) {
            // what went leaves no entry: a later file of its name is a new asset
            std::vector<assets::AssetId> ids;
            for (const assets::ManifestEntry& e : gone) ids.push_back(e.id);
            { const auto hold = s.asset_lock(); (void)s.assets()->take_entries(ids); }
            return settle_files(s, true, error, only);
        }
        if (copies.empty()) return true;
        {
            const auto hold = s.asset_lock();
            for (const auto& [from, to] : copies)
                if (const assets::ManifestEntry *a = manifest->find_path(from), *b = manifest->find_path(to); a != nullptr && b != nullptr && !a->settings.is_null()) (void)s.assets()->set_entry_settings(b->id, a->settings);
        }
        return settle_files(s, true, error, only);
    }
};

}  // namespace

namespace file_steps {
void run_plan(Session& s, FilePlan plan, Object out, Done done, bool beside) {
    plan.beside = beside;
    s.run_files(std::move(plan), std::nullopt, [out = std::move(out), done = std::move(done)](Session& in, const scene::Result& r, const FileResult&) {
        if (!r.ok) { done(in, CommandResult::fail(r.reason)); return; }
        Object answer(out);
        answer.emplace_back("undo", Value(true));
        done(in, CommandResult::success(Value(std::move(answer))));
    });
}
}  // namespace file_steps

namespace {
// Registered scene or prefab documents below assets/ keep their paths in project.json; plain asset steps refuse them.
std::string registered_doc_conflict(const Session& s, const std::vector<std::string>& paths) {
    const scene::Project* proj = s.project();
    if (proj == nullptr) return {};
    for (std::string raw : paths) {
        while (!raw.empty() && raw.back() == '/') raw.pop_back();
        const std::string proj_p = raw.empty() ? std::string("assets") : ("assets/" + raw);
        const std::string pf = text::fold_for_search(proj_p);
        for (const scene::DocumentEntry& d : proj->documents()) {
            const std::string df = text::fold_for_search(d.path);
            if (df == pf || df.starts_with(pf + "/") || pf.starts_with(df + "/")) {
                return proj_p + " contains registered " + d.kind + " document " + d.name + " (" + d.path + "): asset.document.rename renames scenes and prefabs, asset.document.delete removes them";
            }
        }
    }
    return {};
}

// What a move changes in one file, or names there without changing it.
void look_at_json(const std::string& path, const std::string& text, const Moves& m, FileRefs& f) {
    const bool asset = path.starts_with("assets/");
    Value v;
    core::json::ParseError error;
    if (!core::json::parse(platform::without_utf8_bom(text), v, error)) {
        bool names = false;
        each_string(text, [&](std::string_view x) { bool maybe = false; names = names || !follow(x, m, Bare::Words, maybe).empty() || maybe; });
        if (names) f.problem = "is no JSON and may name it";
        return;
    }
    const bool scene = m.scene(path);
    Walk w{m, scene, {}, {}};
    w.value(v, {}, !asset || scene ? Bare::No : path.ends_with(".spriteatlas.json") ? Bare::Words : Bare::Files);
    f.named = std::move(w.maybe);
    f.changes = std::move(w.changes);
    if (!f.changes.empty() && scene) f.scene_hash = scene::file_hash(text);
}

bool look_cached(const std::string& path, const ParsedFile& parsed, const Moves& m, const std::string* loaded_text, FileRefs& f) {
    const bool asset = path.starts_with("assets/");
    const std::string inner = asset ? path.substr(7) : path;
    const std::optional<TextKind> kind = text_kind(path);
    if (kind == TextKind::Code) {  // code stays its author's
        const bool loads = parsed.has_resources && !m.keys.empty();
        for (const std::string& x : parsed.strings) {
            bool maybe = false;
            if (!follow(x, m, Bare::Files, maybe).empty() || (loads && m.keys.contains(x))) { f.named.push_back(x); break; }
        }
        return true;
    }
    if (path.ends_with(".prefab")) return true;  // it names a document, never a file
    if (kind != TextKind::Data) {
        if (!asset) return true;
        const std::string was = parent_of(inner), is = parent_of(assets::moved_path(m.list, inner));
        bool needs_text = false;
        for (const std::string& link : parsed.raw_links) {
            const bool rooted = link.starts_with("asset:");
            const std::string target = rooted ? link.substr(6) : resolved_in(was, link);
            if (target.empty() || !m.paths->contains(target)) continue;
            const std::string moved = assets::moved_path(m.list, target);
            if (moved != target || (!rooted && resolved_in(is, link) != moved)) { needs_text = true; break; }
        }
        if (!needs_text) return true;
        if (loaded_text == nullptr) return false;
        std::string after;
        if (!follow_links(*loaded_text, was, is, kind == TextKind::Markup, m, after, f.refusal)) return true;
        if (!after.empty()) f.text = std::move(after);
        return true;
    }
    bool needs_text = false;
    for (const std::string& x : parsed.strings) {
        bool maybe = false;
        if (!follow(x, m, Bare::Words, maybe).empty() || maybe) { needs_text = true; break; }
    }
    if (!needs_text) return true;
    if (loaded_text == nullptr) return false;
    look_at_json(path, *loaded_text, m, f);
    return true;
}

// The second half of a move, on the window's thread: what the files say, what the editor holds, then the step.
void move_found(Session& s, const Moves& m, const SearchOutcome& outcome, bool force, const std::string& title, const Ask& ask, Done done) {
    FilePlan plan(title);
    const auto state = std::make_shared<MovedState>(s, m);
    std::vector<std::string> rewritten;
    Readers broken, unchecked;  // who names a moved file in a way that is not rewritten, and how
    for (const assets::SourceMove& x : m.list) {
        for (const std::string* p : {&x.from, &x.to}) if (s.assets()->package_asset(*p)) plan.refuse("assets/" + *p, "belongs to a package and is read-only");
        plan.move("assets/" + x.from, "assets/" + x.to);
    }
    std::set<std::string> written;
    for (const FileRefs& f : outcome.files) {
        const bool asset = f.path.starts_with("assets/");
        const std::string inner = asset ? f.path.substr(7) : f.path, now = asset ? assets::moved_path(m.list, inner) : f.path, to = asset ? "assets/" + now : f.path;
        if (asset && s.assets()->package_asset(inner)) continue;
        if (!f.problem.empty()) unchecked.emplace_back(f.path.empty() ? std::string("the project's folder") : f.path, f.problem);
        if (!f.refusal.empty()) plan.refuse(to, f.refusal);
        for (const std::string& x : f.named) broken.emplace_back(f.path, "names " + x);
        if (f.text) plan.write(to, *f.text, f.hash); else if (!f.changes.empty()) plan.change(to, f.changes); else continue;
        rewritten.push_back(to);
        written.insert(now);
        if (m.scene(f.path)) { state->files.emplace(f.path, f.changes); state->writes.add(f.path, f.path, f.scene_hash); }
    }
    if (outcome.project_json) {
        Value v;
        core::json::ParseError error;
        if (core::json::parse(platform::without_utf8_bom(*outcome.project_json), v, error)) {
            Walk w{m, false, {}, {}};
            for (const char* key : {"settings", "profiles"}) if (const Value* x = v.find(key); x != nullptr) w.value(*x, std::string("/") + key, Bare::No);
            for (const std::string& x : w.maybe) broken.emplace_back("project.json", "names " + x);
            if (!w.changes.empty()) { plan.change("project.json", w.changes); rewritten.emplace_back("project.json"); }
        } else unchecked.emplace_back("project.json", "is no JSON and may name it");
    } else unchecked.emplace_back("project.json", outcome.project_json_problem.empty() ? std::string("cannot be read") : outcome.project_json_problem);
    // Unsaved edits of open documents are counted here so an edit made before or during the search is never missed.
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (!d->dirty) continue;
        const std::string user = document_user_path(s, *d);
        Walk w{m, true, {}, {}};
        for (const auto& [name, v] : d->doc->singletons()) w.value(v, {}, Bare::Files);
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity& e = *d->doc->find(id);
            for (const auto& [name, v] : e.components) w.value(v, {}, Bare::Files);
            if (e.prefab != nullptr) for (const scene::Override& o : e.prefab->overrides) w.value(o.value, {}, Bare::Files);
        }
        for (const std::string& x : w.maybe) broken.emplace_back(user, "names " + x);
    }
    // a source another one reads by its place beside it: a glTF's buffer, an FBX's texture
    for (const assets::AssetRecord& r : s.assets()->records()) {
        if (r.dependencies.empty()) continue;
        const std::string reader = assets::moved_path(m.list, r.path);
        if (written.contains(reader)) continue;
        for (const std::string& d : r.dependencies) {
            const std::string file = assets::moved_path(m.list, d);
            if ((reader == r.path && file == d) || !m.paths->contains(d)) continue;
            const std::string was = parent_of(r.path), is = parent_of(reader);
            if ((was.empty() || inside(d, was)) && (is.empty() || inside(file, is)) && d.substr(was.empty() ? 0 : was.size() + 1) == file.substr(is.empty() ? 0 : is.size() + 1)) continue;  // both went along
            broken.emplace_back("assets/" + r.path, "names " + d);
        }
    }
    broken.insert(broken.end(), unchecked.begin(), unchecked.end());
    if (!broken.empty() && !force) {
        const CommandResult no = refused_readers(broken);
        if (!ask) { done(s, no); return; }
        if (!ask(broken)) { done(s, CommandResult::fail({})); return; }
    }
    plan.with(state);
    Array moved;
    for (const assets::SourceMove& x : m.list) moved.emplace_back(Value(Object{{"from", Value(x.from)}, {"to", Value(x.to)}}));
    run_plan(s, std::move(plan), Object{{"moved", Value(std::move(moved))}, {"rewritten", Value(names(rewritten))}}, std::move(done));
}

// The search runs beside the frame of a window, where no save and no other file step comes in between; the step compares what it changes again.
void move_all(Session& s, std::vector<assets::SourceMove> moves, bool force, const std::string& what, Ask ask, Done done) {
    if (std::string why = owned_elsewhere(s); !why.empty()) { done(s, CommandResult::fail(std::move(why))); return; }
    const AssetIndex& index = asset_index(s);
    const auto m = std::make_shared<Moves>(Moves{std::move(moves), asset_paths(s), {}, false, {}});
    if (s.project() != nullptr) for (const scene::DocumentEntry& d : s.project()->documents()) if (d.path.starts_with("assets/")) m->documents.insert(d.path);
    std::size_t count = 0;
    for (const AssetItem& it : index.items())
        if (const std::string now = assets::moved_path(m->list, it.path); now != it.path) {
            ++count;
            if (const std::string key = assets::resource_key(it.path); !key.empty() && key != assets::resource_key(now)) m->keys.insert(key);
        }
    const std::string title = what + " " + (count == 1 ? std::string("1 asset") : std::to_string(count) + " assets");
    const std::shared_ptr<TextSearchCache> cache = text_search_cache(s);
    const auto outcome = std::make_shared<SearchOutcome>();
    std::string error;
    const auto search = [m, cache, outcome, project = std::string(s.project_folder())](core::Work& work) {
        search_texts(project, cache, [&](const std::string& path, const ParsedFile& parsed, const core::ContentHash&, const std::string* loaded_text, FileRefs& f) {
            return look_cached(path, parsed, *m, loaded_text, f);
        }, work, *outcome);
    };
    const auto then = [m, outcome, force, title, ask = std::move(ask), done, seen = index.rebuilds()](Session& in, bool cancelled) {
        if (cancelled) { done(in, CommandResult::fail("cancelled, nothing was changed")); return; }
        if (outcome->changed_during_search) { done(in, CommandResult::fail("files in the project changed during the search, nothing was moved: do it again")); return; }
        if (in.assets() == nullptr || asset_index(in).rebuilds() != seen) { done(in, CommandResult::fail("the project's assets changed during the search, nothing was moved: do it again")); return; }
        move_found(in, *m, *outcome, force, title, ask, done);
    };
    if (!s.look_beside_frame(title, search, then, error)) done(s, CommandResult::fail(error));
}

constexpr CommandParam kMove[] = {
    {"paths", "array", "the assets and folders, relative to assets/", false},
    {"path", "string", "one asset or folder instead of paths", false},
    {"to", "string", "the folder they go into, relative to assets/ ('' the assets folder itself)", true},
    {"force", "bool", "also when a model, C# code or a text names one of the files in a way that is not rewritten (default false: refused with the readers)", false}};
bool moves_into(Session& s, const std::vector<std::string>& paths, const std::string& to, std::vector<assets::SourceMove>& moves, std::string& error) {
    if (error = registered_doc_conflict(s, paths); !error.empty()) return false;
    if (asset_index(s).folder(to) == AssetIndex::kNone) { error = "no folder " + to + " below assets/"; return false; }
    for (const std::string& p : paths) if (parent_of(p) != to) moves.push_back({p, below(to, name_of(p))});
    if (moves.empty()) error = "already in assets/" + to;
    return !moves.empty();
}
CommandResult asset_move(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::vector<assets::SourceMove> moves;
    std::string error, to = a.str("to");
    while (to.ends_with('/')) to.pop_back();
    if (!read_paths(s, a, paths, error) || !moves_into(s, paths, to, moves, error)) return CommandResult::fail(error);
    return answer_of("Move Assets", [&](Done done) { move_all(s, moves, a.flag("force"), "Move", {}, std::move(done)); });
}

constexpr CommandParam kRename[] = {
    {"path", "string", "the asset or folder, relative to assets/", true},
    {"name", "string", "its new name; without an ending an asset keeps its own", true},
    {"force", "bool", "also when a model, C# code or a text names the file in a way that is not rewritten (default false: refused with the readers)", false},
    {"paths", "array", "path as older logs gave it, one entry", false}};
// The one move a new name makes; none when it is the old one.
bool renames_to(Session& s, const std::string& path, std::string name, std::vector<assets::SourceMove>& moves, std::string& error) {
    if (error = registered_doc_conflict(s, {path}); !error.empty()) return false;
    error = name_error(name);
    if (!error.empty()) return false;
    const std::string old = name_of(path);
    if (asset_index(s).item(path) != AssetIndex::kNone && name.find('.') == std::string::npos) name += ending_of(old);
    if (name != old) moves.push_back({path, below(parent_of(path), name)});
    return true;
}
CommandResult asset_rename(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::vector<assets::SourceMove> moves;
    std::string error;
    if (!read_paths(s, a, paths, error) || !renames_to(s, paths.front(), a.str("name"), moves, error)) return CommandResult::fail(error);
    if (moves.empty()) return CommandResult::success(Value(Object{{"moved", Value(Array{})}}));
    return answer_of("Rename Asset", [&](Done done) { move_all(s, moves, a.flag("force"), "Rename", {}, std::move(done)); });
}

constexpr CommandParam kFolder[] = {
    {"folder", "string", "the folder it goes into, relative to assets/ (default: the assets folder itself)", false},
    {"name", "string", "its name (default New Folder, numbered when taken)", false}};
CommandResult asset_folder_new(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    const std::string folder = a.str("folder");
    std::string name = a.str("name"), full, error;
    if (asset_index(s).folder(folder) == AssetIndex::kNone) return CommandResult::fail("no folder " + folder + " below assets/");
    if (s.assets()->package_asset(below(folder, "x"))) return CommandResult::fail("assets/" + folder + " belongs to a package and is read-only");
    if (name.empty()) {
        name = "New Folder";
        for (int n = 2; asset_full(s, below(folder, name), full, error) && name_taken(full); ++n) name = "New Folder " + std::to_string(n);
    }
    if (std::string why = name_error(name); !why.empty()) return CommandResult::fail(why);
    FilePlan plan("New folder " + below(folder, name));
    plan.make_new_folder("assets/" + below(folder, name));
    plan.with(std::make_shared<ScannedState>(s, plan));
    return answer_of("New Folder", [&](Done done) { run_plan(s, std::move(plan), Object{{"folder", Value(below(folder, name))}}, std::move(done), false); });
}

// The files below a folder, or the file itself, by their paths below it; a link is named, not followed.
bool list_files(const std::string& full, const std::string& rel, std::vector<std::string>& out, std::vector<std::string>& folders, std::string& error) {
    const std::string at = rel.empty() ? full : platform::join(full, rel);
    if (platform::is_link(at)) { error = at + " is a link"; return false; }
    if (!platform::is_directory(at)) { out.push_back(rel); return true; }
    folders.push_back(rel);
    std::vector<platform::FileInfo> all;
    if (folders.size() > 100'000 || !platform::list_directory(at, all)) { error = at + " cannot be read"; return false; }
    return std::all_of(all.begin(), all.end(), [&](const platform::FileInfo& f) { return list_files(full, rel.empty() ? f.name : rel + "/" + f.name, out, folders, error); });
}
// The name a number goes behind: "Tree 2" goes on with "Tree 3".
std::string without_number(const std::string& stem) {
    std::size_t digits = stem.size();
    while (digits > 0 && stem[digits - 1] >= '0' && stem[digits - 1] <= '9') --digits;
    return digits > 1 && digits < stem.size() && stem[digits - 1] == ' ' ? stem.substr(0, digits - 1) : stem;
}
// "Tree 2.png" for a taken "Tree.png": the next number neither the disk nor this plan has.
std::string numbered(Session& s, const std::string& folder, const std::string& name, bool is_folder, const std::set<std::string>& taken) {
    const std::string end = is_folder ? std::string() : ending_of(name), base = without_number(name.substr(0, name.size() - end.size()));
    std::string path, full, error;
    for (int n = 2;; ++n) {
        path = below(folder, base + " " + std::to_string(n) + end);
        if (!taken.contains(folded(path)) && (!asset_full(s, path, full, error) || !name_taken(full))) return path;
    }
}

// The pictures and the file of one texture set that come under taken names: one number for all of them, in front of what their names say they hold
// ("crate 2_Normal.png"). By the file on disk.
std::map<std::string, std::string> numbered_sets(Session& s, const std::string& folder, const std::vector<std::string>& files) {
    struct Group { std::string base; std::vector<std::pair<std::string, std::string>> files; bool named = false, clash = false; };  // a file and its name behind the stem
    std::map<std::string, Group> groups;
    std::string full, error;
    for (const std::string& f : files) {
        const std::string name = name_of(f);
        const assets::Importer* importer = assets::importer_for(name);
        if (importer == nullptr || importer->kind != assets::Kind::Texture || platform::is_directory(f)) continue;
        const bool set = assets::is_texture_set_path(name);
        const assets::TextureNameMatch match = assets::match_texture_name(name);
        const std::string stem = set ? name.substr(0, name.size() - assets::kTextureSetEnding.size()) : std::string(match.stem);
        Group& g = groups[folded(stem)];
        g.base = without_number(stem);
        g.files.emplace_back(f, name.substr(stem.size()));
        g.named = g.named || set || match.name != nullptr;
        g.clash = g.clash || (asset_full(s, below(folder, name), full, error) && name_taken(full));
    }
    std::map<std::string, std::string> out;
    for (const auto& [stem, g] : groups) {
        if (!g.named || !g.clash || stem.empty()) continue;
        std::string base;
        int n = 2;
        const auto used = [&](const auto& file) { return asset_full(s, below(folder, base + file.second), full, error) && name_taken(full); };
        do base = g.base + " " + std::to_string(n++); while (std::ranges::any_of(g.files, used));
        for (const auto& [file, rest] : g.files) out.emplace(file, below(folder, base + rest));
    }
    return out;
}

constexpr CommandParam kDuplicate[] = {
    {"paths", "array", "the assets and folders, relative to assets/", false},
    {"path", "string", "one asset or folder instead of paths", false},
    {"to", "string", "the folder the copies go into (default: each beside its original)", false}};
// Each beside its original, or into the folder `to` names.
void copy_all(Session& s, const std::vector<std::string>& paths, const std::optional<std::string>& to, Done done) {
    if (std::string why = registered_doc_conflict(s, paths); !why.empty()) { done(s, CommandResult::fail(std::move(why))); return; }
    std::vector<std::string> copies;
    std::string error;
    const bool elsewhere = to.has_value();
    const std::string folder = to.value_or(std::string());
    if (elsewhere && asset_index(s).folder(folder) == AssetIndex::kNone) { done(s, CommandResult::fail("no folder " + folder + " below assets/")); return; }
    FilePlan plan("Duplicate " + (paths.size() == 1 ? paths.front() : std::to_string(paths.size()) + " items"));
    std::vector<std::pair<std::string, std::string>> pairs;
    std::set<std::string> taken;
    for (const std::string& p : paths) {
        if (elsewhere && (folder == p || inside(folder, p))) { done(s, CommandResult::fail("assets/" + p + " cannot be copied into itself")); return; }
        std::string from, full;
        if (!asset_full(s, p, from, error)) { done(s, CommandResult::fail(error)); return; }
        const std::string into = elsewhere ? folder : parent_of(p);
        std::string copy = below(into, name_of(p));
        if (!asset_full(s, copy, full, error)) { done(s, CommandResult::fail(error)); return; }
        if (name_taken(full) || taken.contains(folded(copy))) copy = numbered(s, into, name_of(p), platform::is_directory(from), taken);
        taken.insert(folded(copy));
        copies.push_back(copy);
        std::vector<std::string> files, folders;
        if (!list_files(from, {}, files, folders, error)) { done(s, CommandResult::fail(error)); return; }
        for (const std::string& f : folders) plan.make_folder("assets/" + (f.empty() ? copy : copy + "/" + f));
        for (const std::string& f : files) {
            const std::string rest = f.empty() ? std::string() : "/" + f;
            plan.copy(from + rest, "assets/" + copy + rest);
            pairs.emplace_back(p + rest, copy + rest);
        }
    }
    const auto state = std::make_shared<ScannedState>(s, plan);
    state->copies = std::move(pairs);
    plan.with(state);
    run_plan(s, std::move(plan), Object{{"created", Value(names(copies))}}, std::move(done));
}
CommandResult asset_duplicate(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::string error;
    if (!read_paths(s, a, paths, error)) return CommandResult::fail(error);
    return answer_of("Duplicate Assets", [&](Done done) { copy_all(s, paths, a.get("to") != nullptr ? std::optional<std::string>(a.str("to")) : std::nullopt, std::move(done)); });
}

constexpr CommandParam kDelete[] = {
    {"paths", "array", "the assets and folders, relative to assets/", false},
    {"path", "string", "one asset or folder instead of paths", false},
    {"force", "bool", "also when scenes, prefabs, code or other assets use them (default false: refused with the users)", false}};
void delete_found(Session& s, const std::vector<std::string>& paths, Done done) {
    FilePlan plan("Delete " + (paths.size() == 1 ? paths.front() : std::to_string(paths.size()) + " items"));
    plan_delete(s, paths, plan);
    run_plan(s, std::move(plan), Object{{"deleted", Value(names(paths))}}, std::move(done));
}
void delete_all(Session& s, std::vector<std::string> paths, std::function<bool(const AssetUsers&)> ask, Done done) {
    if (std::string why = owned_elsewhere(s); !why.empty()) { done(s, CommandResult::fail(std::move(why))); return; }
    if (std::string why = registered_doc_conflict(s, paths); !why.empty()) { done(s, CommandResult::fail(std::move(why))); return; }
    if (!ask) { delete_found(s, paths, std::move(done)); return; }
    const std::uint64_t seen = asset_index(s).rebuilds();
    find_asset_users(s, paths, true, [paths, ask = std::move(ask), done = std::move(done), seen](Session& in, const AssetUsers& users) {
        if (users.cancelled) { done(in, CommandResult::fail("cancelled, nothing was deleted")); return; }
        if (!users.error.empty()) { done(in, CommandResult::fail(users.error)); return; }
        if (in.assets() == nullptr || asset_index(in).rebuilds() != seen) { done(in, CommandResult::fail("the project's assets changed during the search, nothing was deleted: do it again")); return; }
        if (!users.users.empty() || !users.unchecked.empty()) {
            std::string list;
            Array out, unchecked;
            for (const AssetUser& u : users.users) { if (out.size() < 8) list += (list.empty() ? "" : ", ") + u.user + " uses " + u.asset; out.emplace_back(Value(Object{{"asset", Value(u.asset)}, {"user", Value(u.user)}})); }
            for (const UncheckedFile& f : users.unchecked) { if (unchecked.size() < 8) list += (list.empty() ? "" : ", ") + f.path + " " + f.why; unchecked.emplace_back(Value(Object{{"file", Value(f.path)}, {"why", Value(f.why)}})); }
            if (!ask(users)) {
                CommandResult r = CommandResult::fail(list + (users.users.size() > 8 || users.unchecked.size() > 8 ? " and more" : "") + "; pass force=true to delete all the same");
                r.value = Value(Object{{"users", Value(std::move(out))}, {"unchecked", Value(std::move(unchecked))}});
                done(in, r);
                return;
            }
        } else if (!ask(users)) { done(in, CommandResult::fail({})); return; }
        delete_found(in, paths, done);
    });
}
CommandResult asset_delete(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::string error;
    if (!read_paths(s, a, paths, error)) return CommandResult::fail(error);
    const auto unused = [](const AssetUsers& users) { return users.users.empty() && users.unchecked.empty(); };
    return answer_of("Delete Assets", [&](Done done) { delete_all(s, paths, a.flag("force") ? std::function<bool(const AssetUsers&)>() : unused, std::move(done)); });
}

constexpr CommandParam kExport[] = {
    {"paths", "array", "the assets and folders, relative to assets/", false},
    {"path", "string", "one asset or folder instead of paths", false},
    {"to", "string", "an existing folder outside the project, which gets the copies under their names", true}};
// One asset or folder on its way out: copied whole under a name of its own beside the target, then given the target's name.
struct Leaving { std::string from, target; std::vector<std::string> inner, folders; };
bool copy_out(const Leaving& item, core::Work& work, std::size_t& files, std::string& error) {
    const std::vector<std::string>& inner = item.inner;
    const std::vector<std::string>& folders = item.folders;
    const std::string part = platform::temp_sibling(item.target);
    if (platform::exists(part) || platform::is_link(part)) { error = part + " is in the way"; return false; }
    const bool folder = !folders.empty();
    bool ok = true;
    work.step(name_of(item.target), 0, inner.size());
    for (const std::string& f : folders) if (ok && !platform::create_directories(f.empty() ? part : platform::join(part, f))) { ok = false; error = "cannot make a folder in " + std::string(platform::parent_path(item.target)); }
    for (std::size_t i = 0; ok && i < inner.size(); ++i) {
        if (work.cancelled()) { ok = false; error = "cancelled"; break; }
        const std::string& f = inner[i];
        if (!platform::copy_file(f.empty() ? item.from : platform::join(item.from, f), f.empty() ? part : platform::join(part, f))) { ok = false; error = "cannot copy " + (f.empty() ? item.from : platform::join(item.from, f)); }
        work.advance(i + 1);
    }
    bool taken = false;
    if (ok && !platform::rename_new(part, item.target, &taken, &error)) { ok = false; if (taken || error.empty()) error = item.target + (taken ? " exists since the check" : " cannot be named"); }
    // what did not arrive whole is this call's own copy under its own name
    if (!ok) (void)(folder ? platform::remove_directory(part) : platform::remove_file(part));
    if (ok) files += inner.size();
    return ok;
}
CommandResult asset_export(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::string error;
    if (!read_paths(s, a, paths, error)) return CommandResult::fail(error);
    const std::string given_to = a.str("to");
    std::string checked_to;
    if (!given_to.empty() && !caller_path(s, "to", given_to, Reach::Write, checked_to, error)) return CommandResult::fail(error);
    const std::string to = platform::resolved_path(platform::absolute_path(checked_to));
    if (to.empty() || !platform::is_directory(to)) return CommandResult::fail("no folder " + given_to);
    if (const std::string project = platform::resolved_path(s.project_folder()); to == project || inside(to, project)) return CommandResult::fail(given_to + " is inside the project: asset.duplicate copies there");
    if (!platform::writable(to)) return CommandResult::fail(to + " takes no files");
    struct Out { std::vector<Leaving> items; std::vector<std::string> copied; std::size_t files = 0; std::string error; };
    const auto out = std::make_shared<Out>();
    std::set<std::string> seen;
    std::string clash;
    for (const std::string& p : paths) {
        Leaving item;
        if (!asset_full(s, p, item.from, error)) return CommandResult::fail(error);
        if (!platform::exists(item.from)) return CommandResult::fail("assets/" + p + " has no file of its own on disk");
        item.target = platform::join(to, name_of(p));
        if (!seen.insert(folded(name_of(p))).second) clash += (clash.empty() ? "" : ", ") + name_of(p) + " is named twice";
        else if (platform::exists(item.target) || platform::is_link(item.target)) clash += (clash.empty() ? "" : ", ") + item.target + " exists";
        out->items.push_back(std::move(item));
    }
    if (!clash.empty()) return CommandResult::fail(clash + "; nothing was copied");
    const std::string title = "Export " + (paths.size() == 1 ? paths.front() : std::to_string(paths.size()) + " items");
    return answer_of("Export Assets", [&](Done done) {
        const auto copy = [out](core::Work& work) {
            // every item is listed before the first is copied: a link or a folder nobody can read anywhere refuses them all
            work.step("Reading");
            for (Leaving& item : out->items) if (!list_files(item.from, {}, item.inner, item.folders, out->error)) return;
            for (const Leaving& item : out->items) {
                if (!copy_out(item, work, out->files, out->error)) return;
                out->copied.push_back(item.target);
            }
        };
        const auto then = [out, done](Session& in, bool) {
            Object answer{{"copied", Value(names(out->copied))}, {"files", Value(static_cast<std::int64_t>(out->files))}};
            if (out->error.empty()) { done(in, CommandResult::success(Value(std::move(answer)))); return; }
            CommandResult r = CommandResult::fail(out->error + (out->copied.empty() ? "; nothing was copied" : "; " + std::to_string(out->copied.size()) + " of " + std::to_string(out->items.size()) + " arrived whole and stay"));
            r.value = Value(std::move(answer));
            done(in, r);
        };
        if (std::string refusal; !s.look_beside_frame(title, copy, then, refusal)) done(s, CommandResult::fail(refusal));
    });
}

constexpr CommandParam kImport[] = {
    {"files", "array", "files and folders on disk", true},
    {"folder", "string", "the folder they go into, relative to assets/ (default: the assets folder itself)", false},
    {"overwrite", "bool", "replace files of the same names; the old ones are kept for the undo (default false: refused with the files in clash)", false},
    {"rename", "bool", "copy under the next free number when a name is taken (default false)", false},
    {"sets", "bool", "pictures whose names say that they belong to one material become a texture set and its material (default true)", false}};
bool model_file(const std::string& name) { const std::string n = folded(name); return n.ends_with(".fbx") || n.ends_with(".glb") || n.ends_with(".gltf") || n.ends_with(".obj"); }
// asset.import: what the files become is found first, beside the frame of a window, then they are copied as one step.
struct FilesImport {
    explicit FilesImport(std::string title) : plan(std::move(title)) {}
    std::vector<std::string> files, paths, clash, warnings;
    std::string folder, error;
    OnClash on_clash = OnClash::Refuse;
    FilePlan plan;
    std::uint64_t project = 0;
    bool client = false, planned = false, over = false;
    bool make_sets = false;
    TextureSetRequest request;
    TextureSetStep sets;
    std::string scene;  // that holds the request's objects
    CommandResult answer;
};
bool plan_files(Session& s, FilesImport& m) {
    std::string error;
    const auto refuse = [&](std::string why) { m.error = std::move(why); return false; };
    const std::string root = platform::normalize(s.assets()->assets_dir()), project = platform::normalize(s.project_folder());
    std::set<std::string> taken, brought;
    ListedNames listed;
    // the models first: what one brings along is not copied beside it as well
    std::vector<std::size_t> order(m.files.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_partition(order.begin(), order.end(), [&](std::size_t i) { return model_file(name_of(m.files[i])) && !platform::is_directory(m.files[i]); });
    std::vector<std::string> became(m.files.size());
    const std::map<std::string, std::string> sets = m.on_clash == OnClash::Number ? numbered_sets(s, m.folder, m.files) : std::map<std::string, std::string>{};
    for (const std::size_t i : order) {
        std::string f = m.files[i];
        while (f.size() > 1 && f.ends_with('/')) f.pop_back();
        if (!platform::exists(f)) return refuse("no file " + f);
        const std::string at = platform::normalize(f);
        if (at == root || at.starts_with(root + "/")) return refuse(f + " is in the project: move it there");
        if (project == at || project.starts_with(at + "/")) return refuse(f + " holds this project");
        const bool is_folder = platform::is_directory(f);
        if (!is_folder && model_file(name_of(f))) {  // a model brings the textures and buffers it names along
            ModelImport model;
            if (!plan_model_import(s, f, m.folder.empty() ? std::string(".") : m.folder, m.on_clash, taken, m.plan, model, m.warnings, error)) return refuse(error);
            for (const std::string& c : model.clash) m.clash.push_back("assets/" + c);
            brought.insert(model.sources.begin(), model.sources.end());
            became[i] = model.target;
            continue;
        }
        if (brought.contains(at)) continue;
        std::string to = below(m.folder, name_of(f)), full;
        if (!asset_full(s, to, full, error)) return refuse(error);
        const std::string was = to;
        if (const auto set = sets.find(f); set != sets.end()) to = set->second;
        else if (name_taken(full) && m.on_clash == OnClash::Number) to = numbered(s, m.folder, name_of(f), is_folder, taken);
        if (taken.contains(folded(to))) to = numbered(s, m.folder, name_of(f), is_folder, taken);
        // a name the folder lists in other letter case is that file: the place every volume that folds case writes to
        to = listed.as_listed(root, to);
        taken.insert(folded(to));
        became[i] = to;
        std::vector<std::string> inner, folders;
        if (!list_files(f, {}, inner, folders, error)) return refuse(error);
        for (const std::string& x : folders) m.plan.make_folder("assets/" + (x.empty() ? to : listed.as_listed(root, to + "/" + x)));
        for (const std::string& x : inner) {
            const std::string rest = x.empty() ? std::string() : "/" + x, dest = x.empty() ? to : listed.as_listed(root, to + rest);
            if (!asset_full(s, dest, full, error)) return refuse(error);
            std::vector<std::uint8_t> now, next;
            const assets::Importer* importer = m.make_sets && !is_folder ? assets::importer_for(dest) : nullptr;
            const bool picture = importer != nullptr && importer->kind == assets::Kind::Texture, set_file = picture && assets::is_texture_set_path(dest);
            if (picture) m.request.paths.push_back(dest);
            if (!platform::exists(full)) {
                if (picture) m.request.brought[dest] = {f + rest, std::nullopt, dest != was ? was : std::string()};
                if (!set_file) m.plan.copy(f + rest, "assets/" + dest);  // plan_texture_sets writes the set files
                continue;
            }
            if (!platform::read_file(full, now) || !platform::read_file(f + rest, next)) return refuse("cannot read " + full);
            if (now == next) continue;
            if (m.on_clash == OnClash::Refuse) m.clash.push_back("assets/" + dest);
            if (picture) m.request.brought[dest] = {f + rest, core::content_hash(std::span<const std::uint8_t>(now)), {}};
            if (set_file) continue;
            m.plan.copy(f + rest, "assets/" + dest, core::content_hash(std::span<const std::uint8_t>(now)));
        }
    }
    for (std::string& path : became) if (!path.empty()) m.paths.push_back(std::move(path));
    if (!m.clash.empty() || m.request.paths.empty()) return true;
    return plan_texture_sets(s, m.request, m.plan, m.sets, error) || refuse(error);
}
void copy_files(Session& s, FilesImport& m, Done done) {
    for (const std::string& w : m.warnings) s.log(core::Severity::Warning, "editor", w);
    if (!m.planned) { done(s, CommandResult::fail(m.error)); return; }
    if (!m.clash.empty()) {
        CommandResult r = CommandResult::fail("the folder holds other files of these names: " + m.clash.front() + (m.clash.size() > 1 ? " and " + std::to_string(m.clash.size() - 1) + " more" : "") + "; pass overwrite=true to replace them or rename=true to keep both");
        r.value = Value(Object{{"clash", Value(names(m.clash))}});
        done(s, r);
        return;
    }
    Object out{{"imported", Value(names(m.paths))}};
    // plan_texture_sets reads the parts of the objects into its own copy: the command needs their number alone
    const auto made = std::make_shared<const TextureSetStep>(m.sets);
    const auto objects = std::make_shared<const std::vector<TextureSetObject>>(m.request.objects);
    if (!made->sets.empty()) out.emplace_back("sets", Value(texture_set_answer(*made, *objects)));
    if (m.request.single && !made->left.empty()) out.emplace_back("left", Value(names(made->left)));
    const auto answered = [out, made, green = m.request.green, last = m.paths.empty() ? std::string() : m.paths.back(), done = std::move(done)](Session& in, const scene::Result& r, bool undo) {
        if (!r.ok) { done(in, CommandResult::fail(r.reason)); return; }
        std::string why;
        for (const std::string& tool : made->answered) if (!keep_green(in, tool, green, why)) in.log(core::Severity::Warning, "editor", why);
        if (!last.empty()) in.asset_selection = last;
        in.touch("assets");
        Object answer(out);
        answer.emplace_back("undo", Value(undo));
        done(in, CommandResult::success(Value(std::move(answer))));
    };
    const auto ended = [answered](Session& in, const scene::Result& r, const FileResult&) { answered(in, r, true); };
    const auto dress = [made, objects](const scene::Document& now) { return texture_set_command(now, *made, *objects); };
    if (m.files.empty() && m.plan.weight() == 0 && made->settings.empty()) {  // the set stands: the object takes its material
        const OpenDocument* d = s.document(m.scene);
        const std::optional<scene::Command> command = d != nullptr ? dress(*d->doc) : std::nullopt;
        scene::Result r;
        r.ok = d != nullptr || objects->empty();
        if (!r.ok) r.reason = "the scene " + m.scene + " was closed";
        if (command) r = s.apply_in(m.scene, *command);  // another scene may be shown by now
        answered(s, r, command.has_value());
        return;
    }
    if (auto settings = texture_set_settings(s, *made)) m.plan.with(std::move(settings));
    m.plan.with(scanned_state(s, m.plan, made->entries));
    m.plan.beside = true;
    if (objects->empty()) s.run_files(std::move(m.plan), std::nullopt, ended); else s.run_files(std::move(m.plan), m.scene, dress, ended);
}
CommandResult asset_import(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> files;
    std::string error;
    const auto read_file_arg = [&](std::string_view key, const std::string& given) {
        std::string checked;
        if (!caller_path(s, key, given, Reach::Read, checked, error)) return false;
        files.push_back(std::move(checked));
        return true;
    };
    if (const Value* list = a.get("files"); list != nullptr && list->type() == Type::Array) {
        for (const Value& v : list->as_array())
            if (v.type() == Type::String && !read_file_arg("files[" + std::to_string(files.size()) + "]", v.as_string())) return CommandResult::fail(error);
    } else if (list != nullptr && list->type() == Type::String && !read_file_arg("files", list->as_string())) {
        return CommandResult::fail(error);
    }
    if (files.empty()) return CommandResult::fail("pass files: what to copy into the project");
    const std::string folder = a.str("folder");
    const std::string title = "Import " + (files.size() == 1 ? name_of(files.front()) : std::to_string(files.size()) + " items");
    BringIn what;
    what.files = std::move(files);
    what.folder = folder;
    what.overwrite = a.flag("overwrite");
    what.rename = a.flag("rename");
    what.sets = a.flag("sets", true);
    return file_steps::bring_in(s, std::move(what), title);
}
}  // namespace

CommandResult file_steps::bring_in(Session& s, BringIn what, const std::string& title) {
    if (what.overwrite && what.rename) return CommandResult::fail("overwrite and rename exclude each other");
    if (!what.files.empty() && asset_index(s).folder(what.folder) == AssetIndex::kNone) return CommandResult::fail("no folder " + what.folder + " below assets/");
    std::string error;
    const auto run = std::make_shared<FilesImport>(title);
    run->files = std::move(what.files);
    run->folder = std::move(what.folder);
    run->on_clash = what.overwrite ? OnClash::Replace : what.rename ? OnClash::Number : OnClash::Refuse;
    run->make_sets = what.sets;
    run->request = std::move(what.request);
    run->request.known_green = known_greens(s);
    if (s.active() != nullptr) run->scene = s.active()->name;
    run->project = s.project_revision();
    run->client = s.unattended();
    if (const Session::Beside beside(s); s.beside_frame() && !s.answers_now()) {
        const auto end = [run](Session& in, const CommandResult& r) {
            run->over = true;
            run->answer = r;
            if (!r.ok) in.log(core::Severity::Warning, "editor", "asset.import: " + r.error);
        };
        if (!s.look_beside_frame(title, [run, session = &s](core::Work&) { run->planned = plan_files(*session, *run); }, [run, end](Session& in, bool cancelled) {
                std::optional<Session::Unattended> nobody;
                if (run->client) nobody.emplace(in);
                const Session::Beside also(in);
                if (cancelled || in.project_revision() != run->project) end(in, CommandResult::fail("cancelled, nothing was imported")); else copy_files(in, *run, end);
            }, error)) return CommandResult::fail(error);
        CommandResult r = CommandResult::success(Value(Object{{"running", Value(title)}}));
        r.later = [run](Session&, CommandResult& out) { if (run->over) out = run->answer; return run->over; };
        return r;
    }
    run->planned = plan_files(s, *run);
    return answer_of("Import Files", [&](Done done) { copy_files(s, *run, std::move(done)); });
}

namespace {
JAGE_EDITOR_COMMAND("asset.move", "Move Assets", "Asset", "", "moves assets and folders into a folder; ids and import settings stay, references by path in JSON files, markup and stylesheets follow", kMove, &asset_move, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.rename", "Rename Asset", "Asset", "", "renames an asset or a folder where it is; ids stay and references follow", kRename, &asset_rename, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.folder.new", "New Folder", "Asset", "", "makes a folder below assets/", kFolder, &asset_folder_new, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.duplicate", "Duplicate Assets", "Asset", "", "copies assets and folders beside themselves under a numbered name, or into another folder, with their import settings and ids of their own", kDuplicate, &asset_duplicate, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.delete", "Delete Assets", "Asset", "", "moves assets and folders to the system's trash and keeps a copy for the undo; what scenes, prefabs, code or other assets use is refused with its users", kDelete, &asset_delete, true, false, true, None);
JAGE_EDITOR_COMMAND("asset.export", "Export Assets", "Asset", "", "copies assets and folders whole into a folder outside the project, as a drag from the Project window into Finder or Explorer does; the project keeps its own", kExport, &asset_export, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.import", "Import Files", "Asset", "", "copies files and folders into a folder below assets/ and imports them, a model with the textures it names; pictures that belong together by name become a texture set and its material (sets=false: no)", kImport, &asset_import, true, false, true, None);

// ---- questions ----
platform::MessageResult ask(const std::string& title, const std::string& text, platform::MessageButtons buttons) {
    platform::MessageBoxDesc box;
    box.title = title;
    box.text = text;
    box.kind = platform::MessageKind::Question;
    box.buttons = buttons;
    return platform::message_box(box);
}
std::string listed(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size() && i < 10; ++i) out += "\n  " + lines[i];
    if (lines.size() > 10) out += "\n  and " + std::to_string(lines.size() - 10) + " more";
    return out;
}
// A person's own gesture: nothing is said when they chose to stop.
Done told_then(const char* title, const char* command, Value args, AssetsDone then) {
    args.set("force", Value(true));  // a replay asks nobody
    return [title, command, args = std::move(args), then = std::move(then)](Session& s, const CommandResult& r) {
        if (r.ok) s.record_command(command, args);
        const bool ok = r.ok || (!r.error.empty() && told(title, r));
        if (then) then(s, ok);
    };
}
}  // namespace

namespace file_steps {
bool told(const std::string& title, const CommandResult& r) {
    if (!r.ok) {
        platform::MessageBoxDesc box;
        box.title = title;
        box.text = r.error;
        box.kind = platform::MessageKind::Warning;
        (void)platform::message_box(box);
    }
    return r.ok;
}
CommandResult answer_of(const std::string& title, const std::function<void(Done)>& work) {
    struct End { bool over = false, waited = false; CommandResult made; };
    const auto end = std::make_shared<End>();
    work([end, title](Session& in, const CommandResult& r) {
        end->over = true;
        end->made = r;
        if (!end->waited || r.ok) return;
        end->made.refused = true;
        in.log(core::Severity::Warning, "editor", title + ": " + r.error);
        (void)told(title, r);
    });
    end->waited = !end->over;
    if (end->over) return end->made;
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(title)}}));
    r.made = true;
    r.later = [end](Session&, CommandResult& out) { if (end->over) out = end->made; return end->over; };
    return r;
}
bool go_on(const char* title, const char* doing, const Readers& readers) {
    std::vector<std::string> lines;
    for (const auto& [reader, what] : readers) lines.push_back(reader + " " + what);
    return ask(title, "These files name others by their place and JAGE Engine does not change it in them, or nobody could read them:" + listed(lines) + "\n\n" + doing + " all the same? They may no longer find them.", platform::MessageButtons::OkCancel) == platform::MessageResult::Ok;
}
CommandResult refused_readers(const Readers& broken) {
    std::string list;
    Array readers;
    for (const auto& [reader, file] : broken) { if (readers.size() < 8) list += (list.empty() ? "" : ", ") + reader + " " + file; readers.emplace_back(Value(Object{{"reader", Value(reader)}, {"file", Value(file)}})); }
    CommandResult r = CommandResult::fail(list + (broken.size() > 8 ? " and more" : "") + "; nothing there is changed: take both along, change it yourself, or pass force=true");
    r.value = Value(Object{{"readers", Value(std::move(readers))}});
    return r;
}
std::string owned_elsewhere(Session& s) { return s.assets() == nullptr || s.assets()->hold_owner() ? std::string() : std::string("another editor has this project open: do it there, or close it first"); }

void OwnWrites::add(std::string before, std::string after, std::uint64_t hash) { files_.push_back({std::move(before), std::move(after), hash, hash, hash}); }
void OwnWrites::read(bool forward) {
    for (File& f : files_) {
        std::string full, refusal, text;
        f.next = root_ != nullptr && root_->inside(forward ? f.after : f.before, full, refusal) && platform::read_text(full, text) ? scene::file_hash(text) : 0;
    }
    read_ = true;
}
void OwnWrites::note(Session& s, bool forward) {
    if (files_.empty()) return;
    std::map<std::string, std::string, std::less<>> open;  // by the document's folder below the project: the project's path may run through a link
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) if (std::string folder, error; s.project()->scene_relative(d->name, folder, error)) open.emplace(std::move(folder), d->name);
    const bool fresh = std::exchange(read_, false);  // a step that failed puts the files back and reads none
    for (File& f : files_) {
        const std::uint64_t last = f.now;
        f.now = fresh ? f.next : f.was;
        f.was = last;
        const std::string& path = forward ? f.after : f.before;
        const std::string folder = text_refs::document_of(path);
        if (const auto d = open.find(folder); d != open.end()) s.note_own_write(d->second, std::string_view(path).substr(folder.size() + 1), last, f.now);
    }
}
}  // namespace file_steps

void plan_delete(Session& s, const std::vector<std::string>& paths, FilePlan& plan) {
    std::vector<assets::ManifestEntry> gone;
    Array note;
    for (const std::string& p : paths) {
        if (s.assets()->package_asset(p)) plan.refuse("assets/" + p, "belongs to a package and is read-only");
        plan.remove("assets/" + p);
    }
    const auto manifest = s.assets()->manifest_snapshot();
    for (const assets::ManifestEntry& e : manifest->entries())
        if (std::any_of(paths.begin(), paths.end(), [&](const std::string& p) { return e.path == p || inside(e.path, p); })) { gone.push_back(e); note.emplace_back(assets::Manifest::to_json(e)); }
    plan.note = Value(Object{{"entries", Value(std::move(note))}});
    plan.trash = true;
    const auto state = std::make_shared<ScannedState>(s, plan);
    state->gone = std::move(gone);
    plan.with(state);
}

std::vector<std::string> asset_files_on_disk(Session& s, const std::vector<std::string>& paths) {
    std::vector<std::string> files;
    for (std::string_view p : paths) {
        while (p.ends_with('/')) p.remove_suffix(1);
        std::string full, error;
        if (!asset_full(s, p, full, error) || platform::is_link(full) || !(platform::is_regular_file(full) || (platform::is_directory(full) && platform::read_only_root(full).empty()))) return {};
        files.push_back(std::move(full));
    }
    return files;
}

bool settle_assets(Session& s, bool now, std::string& error) {
    const bool saved = settle_files(s, now, error);
    s.touch("assets");
    return saved;
}

bool settle_files(Session& s, bool now, std::string& error, const std::vector<std::string>& only, bool save) {
    if (s.assets() == nullptr) { error = "no asset database is open"; return false; }
    assets::Database& db = *s.assets();
    const bool started = jobs::started();
    if (now && s.frame_loop && started) {
        // read before the lock a frame waits for; the imports run on jobs, save() writes the index
        assets::Database::Walk walk = only.empty() ? db.walker(assets::ScanMode::Unsure)() : db.walk_of(only);
        const auto hold = s.asset_lock();
        db.begin_scan(std::move(walk), assets::ScanMode::Unsure);
        (void)db.take_index_due();
    } else if (now || !s.frame_loop) {
        const auto hold = s.asset_lock();
        if (!started) jobs::start();
        db.scan();
        if (!started) jobs::stop();
    }
    // Save outside asset_lock() so disk writes never stall EditorApp device frames on the window thread.
    if (save && !db.save()) { error = "cannot write the asset manifest"; return false; }
    return true;
}

bool take_in(Session& s, const std::vector<std::string>& paths, std::string& error, bool imported) {
    if (s.assets() == nullptr) { error = "no asset database"; return false; }
    assets::Database& db = *s.assets();
    bool saved = true;
    {
        const auto hold = s.asset_lock();
        const bool started = jobs::started();
        if (s.in_window() && started) {
            if (imported || s.answers_now()) db.scan_of(paths); else (void)db.poll(db.walk_of(paths), false);
        } else {
            if (!started) jobs::start();
            db.scan();
            saved = db.save();
            if (!started) jobs::stop();
        }
    }
    s.touch("assets");
    if (!saved) error = "cannot write the asset manifest";
    return saved;
}

bool importing(Session& s, const std::vector<std::string>& paths) {
    if (s.assets() == nullptr) return false;
    const auto hold = s.asset_lock();
    s.take_imports();
    return std::ranges::any_of(paths, [&](const std::string& p) { const auto r = s.assets()->find_path(p); return r != nullptr && r->in_flight; });
}

CommandResult import_again(Session& s, std::vector<std::string> paths, CommandResult r, std::function<void(Session&, CommandResult&)> then) {
    const auto looked = std::make_shared<bool>(false);
    const Session::Beside beside(s);
    std::string error;
    if (!s.in_window() || !jobs::started() || s.answers_now() || !s.files_running().empty() ||
        !s.look_beside_frame("Import " + (paths.size() == 1 ? name_of(paths.front()) : std::to_string(paths.size()) + " assets"), [session = &s, paths](core::Work&) {
            assets::Database& db = *session->assets();
            assets::Database::Walk walk = db.walk_of(paths);
            const auto hold = session->asset_lock();
            (void)db.poll(std::move(walk), false);
        }, [looked](Session& in, bool) { *looked = true; in.touch("assets"); }, error))
    {
        if (!take_in(s, paths, error, then != nullptr)) return CommandResult::fail(error);
        if (then) then(s, r);
        return r;
    }
    r.later = [looked, paths = std::move(paths), project = s.project_revision(), answer = r, then = std::move(then)](Session& to, CommandResult& out) {
        const bool here = to.project_revision() == project;
        if (here && (!*looked || importing(to, paths))) return false;
        out = answer;
        if (here && then) then(to, out);
        return true;
    };
    return r;
}

std::shared_ptr<FileParticipant> scanned_state(Session& s, const FilePlan& plan) { return scanned_state(s, plan, {}); }
std::shared_ptr<FileParticipant> scanned_state(Session& s, const FilePlan& plan, std::vector<assets::ManifestEntry> made) {
    auto state = std::make_shared<ScannedState>(s, plan);
    state->made = std::move(made);
    return state;
}

void entries_recovered(Session& s, const std::vector<FileTransaction::Recovered>& recovered) {
    assets::Database* db = s.assets();
    if (db == nullptr || recovered.empty()) return;
    const auto hold = s.asset_lock();
    const auto inner = [](const std::string& path) { return path.starts_with("assets/") ? path.substr(7) : std::string(); };
    bool changed = false;
    for (const FileTransaction::Recovered& r : recovered) {
        const auto manifest = db->manifest_snapshot();
        std::vector<assets::SourceMove> moves;
        std::vector<assets::AssetId> ids;
        for (const auto& [from, to] : r.moves) {
            const assets::SourceMove m{inner(from), inner(to)};
            const auto holds = [&](const std::string& at) { return std::any_of(manifest->entries().begin(), manifest->entries().end(), [&](const assets::ManifestEntry& e) { return e.path == at || inside(e.path, at); }); };
            // an entry of the old place says the manifest had not followed yet
            if (!m.from.empty() && !m.to.empty() && on_disk(*db, m.from) && holds(m.to) && !holds(m.from)) moves.push_back(m);
        }
        for (const std::string& path : r.made) if (const assets::ManifestEntry* e = manifest->find_path(inner(path))) ids.push_back(e->id);
        if (!moves.empty()) db->sources_moved(moves, true);
        changed = !db->take_entries(ids).empty() || !moves.empty() || changed;
        // what a delete had taken out of the manifest, for the files that are back
        std::vector<assets::ManifestEntry> back;
        if (const Value* list = r.note.find("entries"); list != nullptr && list->type() == Type::Array)
            for (const Value& v : list->as_array()) if (assets::ManifestEntry e; assets::Manifest::from_json(v, e) && manifest->find(e.id) == nullptr && on_disk(*db, e.path)) back.push_back(std::move(e));
        if (!back.empty()) { db->put_entries(back); changed = true; }
    }
    if (changed && !db->save_manifest()) s.log(core::Severity::Warning, "assets", "cannot write the asset manifest");
}

void ask_and_move(Session& s, const std::vector<std::string>& given, const std::string& to, AssetsDone then) {
    std::vector<assets::SourceMove> moves;
    std::vector<std::string> paths;
    std::string error;
    const Done done = told_then("Move Assets", "asset.move", Value(Object{{"paths", Value(names(given))}, {"to", Value(to)}}), std::move(then));
    if (s.assets() == nullptr || !tidy_paths(s, given, paths, error) || !moves_into(s, paths, to, moves, error)) { done(s, CommandResult::fail(error)); return; }
    move_all(s, std::move(moves), false, "Move", [](const auto& readers) { return go_on("Move Assets", "Move", readers); }, done);
}
void ask_and_rename(Session& s, const std::string& path, const std::string& name, AssetsDone then) {
    std::vector<assets::SourceMove> moves;
    std::string error;
    const Done done = told_then("Rename Asset", "asset.rename", Value(Object{{"path", Value(path)}, {"name", Value(name)}}), std::move(then));
    if (s.assets() == nullptr || !renames_to(s, path, name, moves, error)) { done(s, CommandResult::fail(error)); return; }
    if (moves.empty()) { done(s, CommandResult::success()); return; }
    move_all(s, std::move(moves), false, "Rename", [](const auto& readers) { return go_on("Rename Asset", "Rename", readers); }, done);
}
void copy_assets(Session& s, const std::vector<std::string>& given, const std::optional<std::string>& to, std::function<void(Session&, const std::vector<std::string>& created)> then) {
    std::vector<std::string> paths;
    std::string error;
    if (s.assets() == nullptr || !tidy_paths(s, given, paths, error)) return;
    Value args = Value(Object{{"paths", Value(names(paths))}});
    if (to) args.set("to", Value(*to));
    copy_all(s, paths, to, [args = std::move(args), then = std::move(then)](Session& in, const CommandResult& r) {
        if (!told("Duplicate Assets", r)) return;
        in.record_command("asset.duplicate", args);
        std::vector<std::string> created;
        for (const Value& p : r.value.find("created")->as_array()) created.push_back(p.as_string());
        then(in, created);
    });
}
void ask_and_delete(Session& s, const std::vector<std::string>& given, AssetsDone then) {
    std::vector<std::string> paths;
    std::string error;
    const Done done = told_then("Delete Assets", "asset.delete", Value(Object{{"paths", Value(names(given))}}), std::move(then));
    if (s.assets() == nullptr || !tidy_paths(s, given, paths, error)) { done(s, CommandResult::fail(error)); return; }
    const auto answer = std::make_shared<bool>(false);
    delete_all(s, paths, [paths, answer](const AssetUsers& users) {
        std::vector<std::string> lines, shown, unread;
        for (const AssetUser& u : users.users) lines.push_back(u.user + " uses " + u.asset);
        for (const UncheckedFile& f : users.unchecked) unread.push_back(f.path + " " + f.why);
        for (const std::string& p : paths) shown.push_back("assets/" + p);
        std::string text = "Move to the trash?" + listed(shown);
        if (!lines.empty()) text += "\n\nStill in use:" + listed(lines) + "\n\nThese references stay empty after the delete.";
        if (!unread.empty()) text += "\n\nNobody could look into these, they may use them too:" + listed(unread);
        return *answer = ask("Delete Assets", text, platform::MessageButtons::OkCancel) == platform::MessageResult::Ok;
    }, [done, answer](Session& in, const CommandResult& r) { done(in, r.ok || *answer ? r : CommandResult::fail({})); });
}
void when_answered(Session& s, CommandResult r, std::function<void(Session&, const CommandResult&)> then) {
    if (!r.later) { then(s, r); return; }
    s.until([later = std::move(r.later), then = std::move(then)](Session& to, bool closing) {
        CommandResult out;
        if (later(to, out)) { then(to, out); return true; }
        return closing;
    });
}
const CommandResult* HeldAnswer::now(Session& s, std::string_view command, const Value& params, std::string_view turn, std::function<void()> changed) {
    const std::string of = std::to_string(s.project_revision()) + " " + std::string(command) + core::json::write(params);
    std::string asked = of + " " + std::string(turn);
    if (asked == asked_) return answer_ ? &*answer_ : nullptr;
    // an older answer to the same question stays shown until the new one is there, one to another question does not
    if (of != of_) answer_.reset();
    of_ = of;
    asked_ = asked;
    CommandResult r = s.run(command, params);
    if (!r.later) { answer_ = std::move(r); return &*answer_; }
    when_answered(s, std::move(r), [this, asked = std::move(asked), changed = std::move(changed)](Session&, const CommandResult& end) {
        if (asked != asked_) return;
        answer_ = end;
        changed();
    });
    return answer_ ? &*answer_ : nullptr;
}
namespace {
// An import of the window: a name that is taken is asked once, then the questions of the texture sets it made.
void import_asking(Session& s, const char* command, const char* title, Value args, Value sets_args) {
    when_answered(s, s.run(command, args), [command, title, args, sets_args](Session& in, const CommandResult& r) {
        const auto sets = [title, sets_args](Session& on, const CommandResult& end) { if (told(title, end)) ask_texture_sets(on, end.value, sets_args); };
        const Value* clash = r.ok ? nullptr : r.value.find("clash");
        if (clash == nullptr) { sets(in, r); return; }
        std::vector<std::string> lines;
        for (const Value& v : clash->as_array()) lines.push_back(v.as_string());
        const platform::MessageResult answer = ask(title, "These files exist with other content:" + listed(lines) + "\n\nYes replaces them and keeps the old ones for Undo, No keeps both, Cancel imports nothing.", platform::MessageButtons::YesNoCancel);
        if (answer != platform::MessageResult::Yes && answer != platform::MessageResult::No) return;
        Value again = args;
        again.set(answer == platform::MessageResult::Yes ? "overwrite" : "rename", Value(true));
        when_answered(in, in.run(command, again), sets);
    });
}
}  // namespace

void ask_and_import(Session& s, const std::vector<std::string>& files, const std::string& folder) {
    import_asking(s, "asset.import", "Import Files", Value(Object{{"files", Value(names(files))}, {"folder", Value(folder)}}), Value(Object{}));
}
void ask_and_bring_in(Session& s, Value args) {
    Value later(Object{});
    for (const char* key : {"on", "slot"}) if (const Value* v = args.find(key)) later.set(key, *v);
    import_asking(s, "textureset.import", "Bring In Texture Set", std::move(args), std::move(later));
}

}  // namespace jage::editor
