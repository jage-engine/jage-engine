// Two files with one id, as a merge of two renames leaves them: one gets a new id and the chosen documents go with it (manual 14, "Two files with one id").
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "asset_text.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {
namespace {
using assets::AssetId;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using namespace text_refs;
using namespace file_steps;

constexpr std::string_view kManifest = "assets.manifest.json";
using IdMap = std::unordered_map<std::uint64_t, AssetId>;

// The ids one file gives, and what each becomes.
struct NewIds {
    std::string path;
    std::vector<std::string> keeps;            // the files that keep the old id
    AssetId was, now;
    IdMap to, back;
    std::unordered_set<std::uint64_t> shared;  // of the old ones: another file gives it too, so what still names it reaches that one
    std::vector<assets::SubAsset> parts;
    std::vector<assets::SubAssetAlias> aliases;  // an old id nobody else gives stays this file's
};

bool new_ids(Session& s, const std::string& path, NewIds& out, std::string& error) {
    if (s.assets() == nullptr) { error = "no asset database"; return false; }
    const AssetIndex& index = asset_index(s);
    const std::uint32_t at = index.item(path);
    if (at == AssetIndex::kNone) { error = "no asset at " + path + " below assets/"; return false; }
    out.path = path;
    out.keeps = index.items()[at].same_id;
    if (out.keeps.empty()) { error = path + " shares its id with no other file"; return false; }
    if (s.assets()->package_asset(path)) { error = "assets/" + path + " belongs to a package and is read-only: give " + out.keeps.front() + " the new id"; return false; }
    const auto manifest = s.assets()->manifest_snapshot();
    const assets::ManifestEntry* e = manifest->find_path(path);
    if (e == nullptr) { error = "the manifest does not list " + path; return false; }
    out.was = e->id;
    do out.now = AssetId::random(); while (manifest->find(out.now) != nullptr);
    const auto record = s.assets()->find_path(path);
    out.parts = record != nullptr && !record->subassets.empty() ? record->subassets : e->subassets;
    out.to.emplace(out.was.value, out.now);
    const auto follow = [&](AssetId id, const std::string& name) { const AssetId next = AssetId::sub(out.now, name); return out.to.emplace(id.value, next).first->second == next; };
    std::vector<assets::SubAsset> old = out.parts;
    old.insert(old.end(), e->subassets.begin(), e->subassets.end());
    for (const assets::SubAsset& x : old) (void)follow(x.id, x.name);
    for (const assets::SubAssetAlias& a : e->aliases) if (follow(a.id, a.name)) out.aliases.push_back({a.name, AssetId::sub(out.now, a.name), a.of});
    for (const auto& [from, id] : out.to) out.back.emplace(id.value, AssetId{from});
    const auto given = [&](AssetId id) { if (out.to.contains(id.value)) out.shared.insert(id.value); };
    for (const assets::ManifestEntry& o : manifest->entries()) {
        if (o.path == path) continue;
        given(o.id);
        for (const assets::SubAsset& x : o.subassets) given(x.id);
        for (const assets::SubAssetAlias& a : o.aliases) given(a.id);
    }
    for (const std::string& k : out.keeps) if (const auto r = s.assets()->find_path(k); r != nullptr) for (const assets::SubAsset& x : r->subassets) given(x.id);
    std::set<std::uint64_t> named;
    const auto stay = [&](AssetId id, const std::string& name, const std::string& of) {
        if (!out.shared.contains(id.value) && named.insert(id.value).second) out.aliases.push_back({(name.empty() ? "" : name + " ") + id.str(), id, of});
    };
    stay(out.was, {}, {});
    for (const assets::SubAsset& x : old) stay(x.id, x.name, x.name);
    for (const assets::SubAssetAlias& a : e->aliases) stay(a.id, a.name, a.of);
    for (assets::SubAsset& x : out.parts) x.id = AssetId::sub(out.now, x.name);
    return true;
}

// Every run of sixteen hex digits, as a search takes an id out of a text.
template <class Visit> void each_id(std::string_view text, const Visit& visit) {
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    for (std::size_t i = 0; i < text.size();) {
        if (!hex(text[i])) { ++i; continue; }
        std::size_t end = i;
        while (end < text.size() && hex(text[end])) ++end;
        if (end - i == 16) visit(i, AssetId::parse(text.substr(i, 16)));
        i = end;
    }
}
// The text with its ids as they read afterwards; empty when it names none of them.
std::string followed(std::string_view text, const IdMap& ids) {
    std::string out;
    each_id(text, [&](std::size_t at, AssetId id) {
        const auto it = ids.find(id.value);
        if (it == ids.end()) return;
        if (out.empty()) out = std::string(text);
        out.replace(at, 16, it->second.str());
    });
    return out;
}
// Every value of a JSON text that names one, by its pointer; `keys`: a key does, which only the text itself can follow.
struct Follow {
    const IdMap& ids;
    std::vector<ValueChange> changes;
    bool keys = false;
    void value(const Value& v, const std::string& pointer) {
        if (v.type() == Type::String) { if (std::string now = followed(v.as_string(), ids); !now.empty()) changes.push_back({pointer, v, Value(std::move(now))}); }
        else if (v.type() == Type::Array) { for (std::size_t i = 0; i < v.as_array().size(); ++i) value(v.as_array()[i], pointer + "/" + std::to_string(i)); }
        else if (v.type() == Type::Object) for (const auto& [k, x] : v.as_object()) { keys = keys || !followed(k, ids).empty(); value(x, pointer + pointer_part(k)); }
    }
};
std::size_t follow_value(Value& v, const IdMap& ids) {
    Follow f{ids, {}};
    f.value(v, {});
    if (!f.changes.empty()) apply_values(v, f.changes, true);
    return f.changes.size();
}
std::set<std::uint64_t> ids_named(const std::string& text, const IdMap& ids) {
    std::set<std::uint64_t> out;
    each_id(text, [&](std::size_t, AssetId id) { if (ids.contains(id.value)) out.insert(id.value); });
    return out;
}

// What the look found: who names the ids, and the files that say it.
struct Found {
    NewIds ids;
    SearchOutcome outcome;
    std::string manifest;                                          // the file's text
    std::map<std::string, std::set<std::uint64_t>> documents;      // below the project, with the ids each names
    std::map<std::string, std::vector<const FileRefs*>> files;     // the files of a document
    std::vector<UncheckedFile> unchecked;
};

void look_at(const std::string& path, const ParsedFile& parsed, const IdMap& ids, const std::string* text, FileRefs& f) {
    for (const std::uint64_t id : parsed.ids) if (ids.contains(id)) f.uses.insert(AssetId{id}.str());
    if (f.uses.empty() || text == nullptr) return;
    Value v;
    core::json::ParseError error;
    Follow w{ids, {}};
    const bool json = text_kind(path) == TextKind::Data && core::json::parse(platform::without_utf8_bom(*text), v, error);
    if (json) w.value(v, {});
    if (json && !w.keys) f.changes = std::move(w.changes); else f.text = followed(*text, ids);
    f.scene_hash = scene::file_hash(*text);
}

// The window's part of the look: whose files they are, and what only memory holds.
void sort_out(Session& s, Found& found) {
    const IdMap& ids = found.ids.to;
    const scene::Project* project = s.project();
    const auto add = [&](const std::string& document, const std::set<std::uint64_t>& named) { if (!named.empty()) found.documents[document].insert(named.begin(), named.end()); };
    for (const FileRefs& f : found.outcome.files) {
        if (!f.problem.empty()) found.unchecked.push_back({f.path.empty() ? std::string("the project's folder") : f.path, f.problem});
        if (f.uses.empty()) continue;
        const std::string folder = document_of(f.path), document = scene_file(f.path) || (project != nullptr && project->document_by_path(folder) != nullptr) ? folder : f.path;
        found.files[document].push_back(&f);
        std::set<std::uint64_t> named;
        for (const std::string& id : f.uses) named.insert(AssetId::parse(id).value);
        add(document, named);
    }
    if (found.outcome.project_json) add("project.json", ids_named(*found.outcome.project_json, ids));
    else if (!found.outcome.project_json_problem.empty()) found.unchecked.push_back({"project.json", found.outcome.project_json_problem});
    const auto manifest = s.assets()->manifest_snapshot();
    for (const assets::ManifestEntry& e : manifest->entries()) if (!e.settings.is_null()) add("assets/" + e.path, ids_named(core::json::write(e.settings), ids));
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (!d->dirty) continue;
        const std::string document = document_user_path(s, *d);
        for (const auto& [name, v] : d->doc->singletons()) add(document, ids_named(core::json::write(v), ids));
        for (const scene::LocalId id : d->doc->roots()) add(document, ids_named(core::json::write(d->doc->entity_json(id)), ids));
    }
    found.documents.erase("assets/" + found.ids.path);  // what the file says of itself goes with it
}

// The search runs beside the frame of a window, where no save and no other file step comes in between.
void look(Session& s, const std::string& path, std::function<void(Session&, const std::shared_ptr<Found>&, const std::string& error)> then) {
    const auto found = std::make_shared<Found>();
    std::string error;
    if (!new_ids(s, path, found->ids, error)) { then(s, nullptr, error); return; }
    const auto search = [found, cache = text_search_cache(s), project = std::string(s.project_folder())](core::Work& work) {
        search_texts(project, cache, [&](const std::string& file, const ParsedFile& parsed, const core::ContentHash&, const std::string* text, FileRefs& f) {
            look_at(file, parsed, found->ids.to, text, f);
            return f.uses.empty() || text != nullptr;
        }, work, found->outcome);
        (void)platform::read_text(platform::join(project, kManifest), found->manifest);
    };
    const auto end = [found, then, seen = asset_index(s).rebuilds()](Session& in, bool cancelled) {
        if (cancelled) { then(in, nullptr, "cancelled, nothing was changed"); return; }
        if (found->outcome.changed_during_search) { then(in, nullptr, "files in the project changed during the search: do it again"); return; }
        if (in.assets() == nullptr || asset_index(in).rebuilds() != seen) { then(in, nullptr, "the project's assets changed during the search: do it again"); return; }
        sort_out(in, *found);
        then(in, found, {});
    };
    if (!s.look_beside_frame("New id for " + path, search, end, error)) then(s, nullptr, error);
}

// Which files a document's ids reach while it keeps them.
std::vector<std::string> reached(const NewIds& ids, const std::set<std::uint64_t>& named) {
    std::vector<std::string> out;
    if (std::any_of(named.begin(), named.end(), [&](std::uint64_t id) { return ids.shared.contains(id); })) out = ids.keeps;
    if (std::any_of(named.begin(), named.end(), [&](std::uint64_t id) { return !ids.shared.contains(id); })) out.push_back(ids.path);
    return out;
}

// The database, the open documents and the project's settings after the step, by value as the files change.
class NewIdState final : public FileParticipant {
public:
    NewIdState(Session& session, NewIds of, std::set<std::string> with) : s(session), ids(std::move(of)), chosen(std::move(with)), writes(session.resolved_root()) {}
    std::optional<FileProblem> refuse(bool) const override { return s.assets() == nullptr ? std::optional<FileProblem>({"assets", "no asset database is open", false}) : std::nullopt; }
    bool turn_beside(bool forward, std::string& error) override {
        if (s.assets() != nullptr) s.assets()->forget_manifest_disk();
        if (!settle_files(s, true, error, {}, false)) return false;
        settings(forward);
        // plan_manifest writes assets.manifest.json for this step, so only the cache index is written here
        if (!s.assets()->save_index()) { settings(!forward); error = "cannot write the asset index"; return false; }
        writes.read(forward);
        return true;
    }
    bool turn(bool forward, OnChange, std::string&) override {
        writes.note(s, forward);
        const IdMap& way = forward ? ids.to : ids.back;
        for (const std::unique_ptr<OpenDocument>& d : s.documents()) if (goes(forward, document_user_path(s, *d))) document(*d, way);
        if (scene::Project* project = s.project(); project != nullptr && goes(forward, "project.json")) {
            (void)follow_value(project->settings(), way);
            for (scene::Profile& p : project->profiles()) (void)follow_value(p.settings, way);
        }
        s.touch("assets");
        s.touch_prefabs();
        return true;
    }
    std::map<std::string, std::size_t> values;  // how many values of each scene file change, by its document
    Session& s;
    NewIds ids;
    std::set<std::string> chosen;
    OwnWrites writes;

private:
    // the way back takes every one along: the new id is nobody's then
    [[nodiscard]] bool goes(bool forward, const std::string& document) const { return !forward || chosen.contains(document); }
    void settings(bool forward) {
        const auto hold = s.asset_lock();
        const auto manifest = s.assets()->manifest_snapshot();
        for (const assets::ManifestEntry& e : manifest->entries()) {
            if (e.settings.is_null() || manifest->find(e.id)->path != e.path || !(e.path == ids.path || goes(forward, "assets/" + e.path))) continue;
            Value now = e.settings;
            if (follow_value(now, forward ? ids.to : ids.back) != 0) (void)s.assets()->set_entry_settings(e.id, std::move(now));
        }
    }
    void document(OpenDocument& d, const IdMap& way) {
        std::size_t turned = 0;
        for (auto& [name, v] : d.doc->singletons()) turned += follow_value(v, way);
        for (const scene::LocalId id : d.doc->all()) {
            scene::Entity& e = *d.doc->find(id);
            for (auto& [name, v] : e.components) turned += follow_value(v, way);
            if (e.prefab != nullptr) for (scene::Override& o : e.prefab->overrides) turned += follow_value(o.value, way);
        }
        if (turned == 0) return;
        ++d.revision;
        const auto in_files = values.find(document_user_path(s, d));
        // its files did not change alike: an edit that names the id is unsaved, or was saved since
        if (d.dirty || in_files == values.end() || in_files->second != turned) s.mark_unsaved(d);
    }
};

// The changes of the manifest's own text: the file's ids, and the import settings that go along.
bool plan_manifest(const Found& found, const std::set<std::string>& chosen, FilePlan& plan, std::string& error) {
    Value file;
    core::json::ParseError parse_error;
    const Value* entries = core::json::parse(platform::without_utf8_bom(found.manifest), file, parse_error) ? file.find("entries") : nullptr;
    if (entries == nullptr || entries->type() != Type::Array) { error = std::string(kManifest) + " does not read"; return false; }
    const NewIds& ids = found.ids;
    assets::ManifestEntry after;
    after.id = ids.now;
    after.path = ids.path;
    after.subassets = ids.parts;
    after.aliases = ids.aliases;
    const Value written = assets::Manifest::to_json(after);
    std::vector<ValueChange> changes;
    std::size_t listed = 0;
    for (const Value& e : entries->as_array()) {
        const Value* path = e.find("path");
        if (path == nullptr || path->type() != Type::String) continue;
        const std::string place = "/entries" + entry_part("path", path->as_string());
        const bool own = path->as_string() == ids.path;
        if (own) {
            const Value* id = e.find("id");
            if (++listed > 1 || id == nullptr || AssetId::parse(id->as_string()) != ids.was) { error = std::string(kManifest) + (listed > 1 ? " lists " + ids.path + " twice: remove one of the two entries" : " changed: do it again"); return false; }
            for (const char* key : {"id", "subassets", "aliases"}) {
                const Value *was = e.find(key), *now = written.find(key);
                if (was == nullptr && now == nullptr) continue;
                changes.push_back({place + "/" + key, was != nullptr ? std::optional<Value>(*was) : std::nullopt, now != nullptr ? std::optional<Value>(*now) : std::nullopt});
            }
        }
        const Value* settings = e.find("settings");
        if (settings == nullptr || !(own || chosen.contains("assets/" + path->as_string()))) continue;
        Follow f{ids.to, {}};
        f.value(*settings, place + "/settings");
        changes.insert(changes.end(), f.changes.begin(), f.changes.end());
    }
    if (listed == 0) { error = std::string(kManifest) + " does not list " + ids.path; return false; }
    plan.change(std::string(kManifest), std::move(changes));
    return true;
}

// The documents a call names, by their path or a folder they lie in.
bool choose(const Found& found, const std::vector<std::string>& given, std::set<std::string>& chosen, std::string& error) {
    for (std::string g : given) {
        while (g.ends_with('/')) g.pop_back();
        bool any = false;
        for (const auto& [document, named] : found.documents)
            if (document == g || (document.starts_with(g) && document.size() > g.size() && document[g.size()] == '/')) { chosen.insert(document); any = true; }
        if (!any) { error = (g.empty() ? std::string("an empty name") : g) + " names no id of " + found.ids.path + ": the call with look=true lists who does"; return false; }
    }
    return true;
}

Value answer(const Found& found, const std::set<std::string>& chosen, bool done) {
    const auto strings = [](const std::vector<std::string>& of) { return Value(Array(of.begin(), of.end())); };
    Array documents, unchecked;
    for (const auto& [document, named] : found.documents) {
        const bool moved = chosen.contains(document);
        documents.emplace_back(Object{{"document", Value(document)}, {"uses", strings(moved ? std::vector<std::string>{found.ids.path} : reached(found.ids, named))}, {"moved", Value(moved)}});
    }
    for (const UncheckedFile& f : found.unchecked) unchecked.emplace_back(Object{{"file", Value(f.path)}, {"why", Value(f.why)}});
    Object out{{"path", Value(found.ids.path)}, {"was", Value(found.ids.was.str())}};
    if (done) out.emplace_back("id", Value(found.ids.now.str()));
    out.emplace_back("keeps", strings(found.ids.keeps));
    out.emplace_back("documents", Value(std::move(documents)));
    out.emplace_back("unchecked", Value(std::move(unchecked)));
    if (done) out.emplace_back("undo", Value(true));
    return Value(std::move(out));
}

void give(Session& s, const std::shared_ptr<Found>& found, const std::vector<std::string>& given, const Done& done) {
    std::set<std::string> chosen;
    std::string error;
    if (!choose(*found, given, chosen, error)) { done(s, CommandResult::fail(error)); return; }
    FilePlan plan("New id for " + found->ids.path);
    if (!plan_manifest(*found, chosen, plan, error)) { done(s, CommandResult::fail(error)); return; }
    const auto state = std::make_shared<NewIdState>(s, found->ids, chosen);
    std::set<std::string> with = chosen;
    with.insert("assets/" + found->ids.path);
    for (const std::string& document : with) {
        const auto files = found->files.find(document);
        if (files == found->files.end()) continue;
        for (const FileRefs* f : files->second) {
            if (f->path.starts_with("assets/") && s.assets()->package_asset(std::string_view(f->path).substr(7))) { plan.refuse(f->path, "belongs to a package and is read-only"); continue; }
            if (f->text) plan.write(f->path, *f->text, f->hash); else plan.change(f->path, f->changes);
            if (document == f->path) continue;
            state->values[document] += f->changes.size();
            state->writes.add(f->path, f->path, f->scene_hash);
        }
    }
    if (chosen.contains("project.json")) {
        Value v;
        core::json::ParseError parse_error;
        Follow f{found->ids.to, {}};
        if (core::json::parse(platform::without_utf8_bom(*found->outcome.project_json), v, parse_error))
            for (const char* key : {"settings", "profiles"}) if (const Value* x = v.find(key); x != nullptr) f.value(*x, std::string("/") + key);
        if (!f.changes.empty()) plan.change("project.json", std::move(f.changes));
    }
    plan.with(state);
    plan.beside = true;
    s.run_files(std::move(plan), std::nullopt, [found, chosen, done](Session& in, const scene::Result& r, const FileResult&) {
        done(in, r.ok ? CommandResult::success(answer(*found, chosen, true)) : CommandResult::fail(r.reason));
    });
}

constexpr CommandParam kNewId[] = {
    {"path", "string", "the file that gets a new id, relative to assets/; without it the call lists the files that share one", false},
    {"documents", "array", "the scenes, prefabs, assets, code and project.json that name the old id and go to the new one, by the paths the call with look=true lists or a folder they lie in; the others mean the file that keeps the old id", false},
    {"look", "bool", "only lists who names the id and which file each means, and changes nothing", false}};
CommandResult asset_new_id(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    // no window watches the folder here: a merged file may be new to the database
    if (std::string unread; !s.frame_loop && !settle_files(s, false, unread, {}, false)) return CommandResult::fail(std::move(unread));
    std::string path = a.str("path");
    if (path.starts_with("assets/")) path.erase(0, 7);
    if (path.empty()) {
        Array shared;
        const std::vector<assets::IdClash>& clashes = asset_index(s).clashes();
        for (const assets::IdClash& c : clashes) shared.emplace_back(Object{{"id", Value(c.id.str())}, {"files", Value(Array{Value(c.first), Value(c.second)})}, {"text", Value(c.text())}});
        return CommandResult::success(Value(Object{{"shared", Value(std::move(shared))}}));
    }
    if (std::string why = owned_elsewhere(s); !why.empty()) return CommandResult::fail(std::move(why));
    std::vector<std::string> documents;
    if (const Value* list = a.get("documents"); list != nullptr && list->type() == Type::Array) for (const Value& v : list->as_array()) documents.push_back(v.as_string());
    return answer_of("New Id", [&](Done done) {
        look(s, path, [documents, only = a.flag("look"), done](Session& in, const std::shared_ptr<Found>& found, const std::string& error) {
            if (found == nullptr) done(in, CommandResult::fail(error));
            else if (only) done(in, CommandResult::success(answer(*found, {}, false)));
            else give(in, found, documents, done);
        });
    });
}

JAGE_EDITOR_COMMAND("asset.new_id", "New Id", "Asset", "", "gives one of two files that share an id a new one, its sub-assets with it, and moves the chosen documents to it in one undo step; the others mean the file that keeps the old id (a merge of two renames of one file leaves two such files)", kNewId, &asset_new_id, true, false, true, None);
}  // namespace

void find_shared_id_users(Session& s, const std::string& path, std::function<void(Session&, const SharedIdUsers&)> then) {
    look(s, path, [then = std::move(then)](Session& in, const std::shared_ptr<Found>& found, const std::string& error) {
        SharedIdUsers out;
        out.error = error;
        if (found != nullptr) {
            out.keeps = found->ids.keeps;
            out.unchecked = found->unchecked;
            for (const auto& [document, named] : found->documents) out.documents.push_back({document, reached(found->ids, named)});
        }
        then(in, out);
    });
}

}  // namespace jage::editor
