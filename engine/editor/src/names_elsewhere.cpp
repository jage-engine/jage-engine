// Who names a deleted object outside its own scene or world: a look over the files of the project's documents (manual 14, "Names in other files").
#include "names_elsewhere.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_set>

#include "asset_text.hpp"
#include "held_prefabs.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sequencer/document.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kDeleteLook = "names-of-deleted", kProjectLook = "dead-names";  // background jobs
constexpr std::string_view kDirector = "SequenceDirector";
constexpr std::int64_t kSecondNs = 1'000'000'000;
constexpr std::int64_t kLookSeconds = 20;    // a delete's look gives up then and says so
constexpr std::int64_t kAnswerSeconds = 10;  // how long a caller's answer waits for it
constexpr int kDeepest = 8;                  // nested sequences
constexpr int kDeepestPrefab = 16;           // as scene::expand_prefabs goes
constexpr std::string_view kCopies = "cache/recovery/documents";  // unsaved work of each session, a folder for each (unsaved_work.cpp)
constexpr std::string_view kEmptiesThem = "Tools > Empty Names of Deleted Objects (scene.empty_dead_names)";

std::string text_of(const Value& v, std::string_view key) {
    const Value* const x = v.type() == Type::Object ? v.find(key) : nullptr;
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
const Array& list_of(const Value& v, std::string_view key) {
    static const Array none;
    const Value* const x = v.type() == Type::Object ? v.find(key) : nullptr;
    return x != nullptr && x->type() == Type::Array ? x->as_array() : none;
}
std::string counted(std::size_t n, std::string_view one, std::string_view many) { return std::to_string(n) + " " + std::string(n == 1 ? one : many); }
std::string some_of(const std::vector<std::string>& all, std::size_t shown = 3) {
    std::string out;
    for (std::size_t i = 0; i < std::min(all.size(), shown); ++i) out += (i == 0 ? "" : ", ") + all[i];
    return all.size() > shown ? out + " and " + std::to_string(all.size() - shown) + " more" : out;
}

struct Deleted {
    std::uint64_t number = 0;
    std::string document, world, prefab;           // prefab: the document's path when it is one
    std::uint64_t opened = 0;                      // which opening of the document it was made in
    std::map<std::uint64_t, std::string> names;    // the objects by their stable ids
    std::vector<std::pair<scene::LocalId, std::uint64_t>> places;  // where they stood
    std::map<std::uint64_t, std::uint64_t> parts;  // what an instance among them held, and the instance
    std::vector<DirectorRow> rows;
    [[nodiscard]] bool loads_with(std::string_view name) const {
        return name == document || (!world.empty() && (name == world || (name.size() > world.size() && name.starts_with(world) && name[world.size()] == '/')));
    }
};

// What a look reads, taken on the window's thread.
struct Snapshot {
    std::string project;
    std::shared_ptr<text_refs::TextSearchCache> cache;
    std::shared_ptr<const assets::Manifest> manifest;
    std::map<std::string, std::shared_ptr<const scene::Document>, std::less<>> unsaved;  // documents that stand otherwise in the editor than on the disk
    std::set<std::string, std::less<>> open;
    std::map<std::string, std::vector<std::uint64_t>, std::less<>> open_ids;  // of the objects in the open ones without unsaved changes
    std::shared_ptr<std::atomic<bool>> stop;
    std::int64_t deadline_ns = 0;
    std::size_t threads = 2;
};
// An object by its id and by what it stood in: its world, or a document outside every world.
struct ObjectAt {
    std::uint64_t id = 0;
    std::string in;
    bool operator==(const ObjectAt&) const = default;
};
// Ids that a command replaced, by what their objects stood in, and the new ones.
using NewIds = std::map<std::uint64_t, std::map<std::string, ObjectAt>>;
const std::map<std::string, ObjectAt>& new_ids_of(const NewIds& all, std::uint64_t id) {
    static const std::map<std::string, ObjectAt> none;
    const auto it = all.find(id);
    return it != all.end() ? it->second : none;
}
std::string stands_in(Session& s, const std::string& document) {
    std::string world = s.world_of(document);
    return world.empty() ? document : world;
}
using Revisions = std::map<std::string, std::uint64_t>;
Revisions unsaved_revisions(Session& s) {
    Revisions out;
    for (const auto& d : s.documents()) if (d->dirty) out.emplace(d->name, core::hash_combine(d->opened, d->revision));
    return out;
}

// One run of scene.empty_dead_names: the look, the question, the look again, the write.
struct ProjectLook {
    std::string document;  // the active one
    Snapshot at;
    Deleted here;  // the open scene or world
    std::vector<std::shared_ptr<const Deleted>> deletes;  // those that count
    NewIds renamed;
    Revisions revisions;                // the unsaved documents at the look
    std::vector<std::string> folders;   // what the look walked
    std::string own_copies;             // this session's recovery copies, older than the documents it has open: not looked at
    std::uint64_t digest = 0, now = 0;  // of the files there, at the look and before the write
    std::string stopped;                // why the second look did not end
    NamesFound found;
    DeadNames dead;      // as the question listed it
    std::string said;    // the Console's line once they are empty
    CommandResult done;  // the command's answer then
    CommandResult answer;
    bool listed = false, ended = false, answered = false;
};

struct LookState : CommandState {
    std::string project;
    std::vector<std::shared_ptr<const Deleted>> waiting, deletes;  // deletes: all of this session's
    std::map<std::uint64_t, std::shared_ptr<const NamesFound>> found;
    std::set<std::uint64_t> undone, saved;           // the numbers of those that an undo or a reload took back, and of those that a save wrote
    NewIds renamed;
    DeleteStep newest;
    bool unmarked = false;  // the command that made `newest` still runs
    std::shared_ptr<ProjectLook> ready;  // scene.empty_dead_names runs again with it
    std::uint64_t noted = 0;
    std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
};
void forget(LookState& st, std::string project) {
    st.stop->store(true, std::memory_order_release);
    LookState fresh;
    fresh.noted = st.noted;  // no number twice: a caller may still wait for one
    fresh.project = std::move(project);
    st = std::move(fresh);
}
LookState& state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("scene.names_elsewhere");
    if (slot == nullptr) slot = std::make_unique<LookState>();
    auto& st = static_cast<LookState&>(*slot);
    if (std::string now = s.project_folder(); st.project != now) forget(st, std::move(now));
    return st;
}

Snapshot snapshot(Session& s, const std::function<bool(const std::string&)>& left_out) {
    Snapshot at;
    at.project = s.project_folder();
    at.cache = text_refs::text_search_cache(s);
    if (s.assets() != nullptr) at.manifest = s.assets()->manifest_snapshot();
    for (const auto& d : s.documents()) {
        at.open.insert(d->name);
        if (left_out(d->name)) continue;
        if (d->dirty) at.unsaved.emplace(d->name, std::make_shared<const scene::Document>(d->doc->copy()));
        else for (const scene::LocalId id : d->doc->all()) at.open_ids[d->name].push_back(d->doc->find(id)->stable);
    }
    at.stop = state(s).stop;
    return at;
}

bool inside(std::string_view path, std::string_view folder) { return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/'; }

// The project's documents for one look: an unsaved one as the editor holds it, the others from their files, each read once.
class Reader {
public:
    using Issues = std::vector<scene::Issue>;
    explicit Reader(const Snapshot& at) : at_(at) {}
    [[nodiscard]] bool open(std::string& why) { return project_.open(at_.project, why); }
    [[nodiscard]] const scene::Project& project() const { return project_; }
    [[nodiscard]] const scene::Document* document(const std::string& name) {
        if (const auto held = at_.unsaved.find(name); held != at_.unsaved.end()) return held->second.get();
        auto [it, fresh] = read_.try_emplace(name);
        if (fresh) {
            const core::LoadWait wait("a document looked through for names", name);
            const schema::ReadScope scope("editor");
            auto doc = std::make_unique<scene::Document>();
            std::string why;
            if (project_.load_document(name, *doc, it->second.second, why)) it->second.first = std::move(doc);
        }
        return it->second.first.get();
    }
    // The folder's document as its files are, listed in project.json or not.
    [[nodiscard]] std::unique_ptr<scene::Document> load(const std::string& folder) const {
        const core::LoadWait wait("a document looked through for names", folder);
        const schema::ReadScope scope("editor");
        const bool copy = inside(folder, kCopies);
        auto doc = std::make_unique<scene::Document>();
        Issues issues;
        if (!doc->load(copy ? project_.cache_root() : project_.resolved_root(), copy ? folder.substr(folder.find('/') + 1) : folder, issues)) doc.reset();
        return doc;
    }
    [[nodiscard]] const scene::Document* prefab(std::string_view path) {
        if (const scene::DocumentEntry* const entry = project_.document_by_path(path); entry != nullptr && at_.unsaved.contains(entry->name)) return document(entry->name);
        const auto [it, fresh] = prefabs_.try_emplace(std::string(path));
        if (fresh) it->second = load(it->first);
        return it->second.get();
    }
    [[nodiscard]] scene::PrefabLoader loader() { return [this](std::string_view path) { return prefab(path); }; }
    // Every id the objects of `doc` answer to, those inside its instances among them; `doubts` gets why they may not be all.
    void ids_of(const scene::Document& doc, std::set<std::string>& doubts, const std::function<void(std::uint64_t)>& take, int depth = 0) {
        for (const scene::LocalId id : doc.all()) {
            const scene::Entity* const e = doc.find(id);
            take(e->stable);
            if (e->prefab != nullptr) for (const std::uint64_t part : parts(e->prefab->path, doubts, depth)) take(scene::instance_stable_id(e->stable, part));
        }
    }
    [[nodiscard]] auto take(const std::string& name) { return std::move(read_[name]); }
    void drop(const std::string& name) { read_.erase(name); }

    // The stable ids of the prefab's objects as an instance derives its own from them.
    const std::vector<std::uint64_t>& parts(const std::string& path, std::set<std::string>& doubts, int depth) {
        const auto [it, fresh] = parts_.try_emplace(path);
        if (!fresh) return it->second;
        if (depth > kDeepestPrefab) { doubts.insert("prefab " + path + " is nested deeper than " + std::to_string(kDeepestPrefab)); return it->second; }
        const scene::DocumentEntry* const entry = project_.document_by_path(path);
        const scene::Document* const doc = prefab(path);
        if (doc == nullptr) { doubts.insert("prefab " + path + " is missing or does not read"); return it->second; }
        if (!doc->unread().empty()) doubts.insert("prefab " + path + " has an object file that does not read");
        if (entry != nullptr && at_.unsaved.contains(entry->name)) doubts.insert("prefab " + path + " is open with unsaved changes");
        std::vector<std::uint64_t> all;
        ids_of(*doc, doubts, [&](std::uint64_t id) { all.push_back(id); }, depth + 1);
        return parts_[path] = std::move(all);
    }

private:
    const Snapshot& at_;
    scene::Project project_;
    std::map<std::string, std::pair<std::unique_ptr<scene::Document>, Issues>> read_;
    std::map<std::string, std::unique_ptr<scene::Document>> prefabs_;
    std::map<std::string, std::vector<std::uint64_t>> parts_;
};

// Why the look ends before it has seen every document; empty while it goes on.
std::string ends_early(const Snapshot& at, const core::Work& work) {
    if (work.cancelled() || at.stop->load(std::memory_order_acquire)) return "the look was cancelled";
    return at.deadline_ns != 0 && platform::monotonic_ns() > at.deadline_ns ? "the look took longer than " + std::to_string(kLookSeconds) + " s" : std::string();
}
std::string folder_of(const scene::Project& project, const std::string& name) {
    std::string folder, error;
    return project.scene_relative(name, folder, error) ? folder : name;
}

// Which ids the files of a folder give: those of its objects, and every other.
struct FolderIds {
    std::vector<std::uint64_t> held, others;
    std::set<std::string> prefabs;         // paths of project.json's prefabs it has instances of
    std::set<std::string> listed, files;   // the object files its scene.json names, and those that are there
    bool directors = false, unsaved = false;  // unsaved: `others` is not filled, its fields are looked at
    bool derives = false;                  // its objects have ids that only a load gives
    std::string document;                  // of a folder in Index::asides: the open document with unsaved changes that these are the files of
};
struct Index {
    std::map<std::string, FolderIds> documents;  // by name, as they stand in the editor
    std::map<std::string, FolderIds> asides;     // by folder: files of unsaved documents, recovery copies, folders project.json does not list
    std::vector<UncheckedFile> unread;
    std::string stopped;
    std::uint64_t digest = 0;
};

// The document whose own file `path` is, else empty.
std::string document_at(const std::vector<scene::DocumentEntry>& entries, std::string_view path) {
    const scene::DocumentEntry* best = nullptr;
    for (const scene::DocumentEntry& e : entries) if (inside(path, e.path) && (best == nullptr || e.path.size() > best->path.size())) best = &e;
    if (best == nullptr) return {};
    std::string_view rest = path.substr(best->path.size() + 1);
    std::string name = best->name;
    if (constexpr std::string_view kChunks = "chunks/"; best->kind == "world" && rest.starts_with(kChunks)) {
        rest.remove_prefix(kChunks.size());
        const std::size_t end = rest.find('/');
        if (end == std::string_view::npos) return {};
        name += "/" + std::string(rest.substr(0, end));
        rest.remove_prefix(end + 1);
    }
    constexpr std::string_view kObjects = "objects/";
    const bool own = rest == "scene.json" || rest == "chunk.json" || (rest.starts_with(kObjects) && rest.find('/', kObjects.size()) == std::string_view::npos);
    return own ? name : std::string();
}

// The folder of the document a scene file belongs to, and whether the file is one of its objects.
std::pair<std::string, bool> folder_at(std::string_view path) {
    constexpr std::string_view kObjects = "/objects/";
    const std::size_t slash = path.rfind('/'), at = path.rfind(kObjects);
    const bool object = at != std::string_view::npos && at + kObjects.size() == slash + 1;
    return {std::string(path.substr(0, object ? at : slash == std::string_view::npos ? 0 : slash)), object};
}

// Why the files of `folders` were not all looked at; empty when they were.
std::string search(const Snapshot& at, std::vector<std::string> folders, const text_refs::CachedLook& look, core::Work& work, text_refs::SearchOutcome& outcome, const std::string& left_out = {}) {
    std::erase_if(folders, [&](const std::string& f) { return !platform::exists(platform::join(at.project, f)); });
    if (folders.empty()) return {};
    const text_refs::SearchScope scope{std::move(folders), left_out, at.threads, at.deadline_ns, "Looking through the project's scenes and prefabs", at.stop};
    text_refs::search_texts(at.project, at.cache, look, work, outcome, scope);
    if (outcome.changed_during_search) return "files of the project changed during the look";
    return outcome.out_of_time || work.cancelled() ? ends_early(at, work) : std::string();
}

Index index_of(const Snapshot& at, const scene::Project& project, std::vector<std::string> folders, core::Work& work, const std::string& left_out = {}) {
    Index out;
    const std::vector<scene::DocumentEntry>& entries = project.documents();
    std::unordered_set<std::string_view> prefabs;
    for (const scene::DocumentEntry& e : entries) if (e.kind == "prefab") prefabs.insert(e.path);
    std::mutex mutex;
    const auto look = [&](const std::string& path, const text_refs::ParsedFile& parsed, const core::ContentHash&, const std::string*, text_refs::FileRefs&) {
        const std::string name = inside(path, kCopies) ? std::string() : document_at(entries, path);
        const bool unsaved = !name.empty() && at.unsaved.contains(name);
        const auto [folder, object] = folder_at(path);
        bool director = false;
        std::vector<std::string> made_of;
        for (const std::string& x : parsed.strings) {
            if (prefabs.contains(x)) made_of.push_back(x);
            else director = director || x.find(kDirector) != std::string::npos;
        }
        const std::lock_guard lock(mutex);
        FolderIds& d = name.empty() || unsaved ? out.asides[folder] : out.documents[name];
        if (unsaved) d.document = name;
        d.held.insert(d.held.end(), parsed.stables.begin(), parsed.stables.end());
        std::set_difference(parsed.ids.begin(), parsed.ids.end(), parsed.stables.begin(), parsed.stables.end(), std::back_inserter(d.others));
        d.prefabs.insert(made_of.begin(), made_of.end());
        d.directors = d.directors || director;
        d.derives = d.derives || (object && (parsed.derives || parsed.stables.empty()));
        if (object) d.files.insert(std::string(platform::file_name(path)));
        else if (const std::string_view file = platform::file_name(path); file == "scene.json" || file == "chunk.json") for (const std::string& id : parsed.objects) d.listed.insert(id + ".json");
        return true;
    };
    text_refs::SearchOutcome outcome;
    out.stopped = search(at, std::move(folders), look, work, outcome, left_out);
    out.digest = outcome.digest;
    for (const text_refs::FileRefs& f : outcome.files) if (!f.problem.empty()) out.unread.push_back({f.path, f.problem});
    for (const auto& [name, doc] : at.unsaved) {
        FolderIds& d = out.documents[name];
        d.unsaved = d.directors = d.derives = true;
        for (const scene::LocalId id : doc->all()) {
            const scene::Entity* const e = doc->find(id);
            d.held.push_back(e->stable);
            if (e->prefab != nullptr) d.prefabs.insert(e->prefab->path);
        }
    }
    return out;
}

// What a document's own load left out: a name in such a file stays, and so does what its objects answer to.
void add_unread(const scene::Project& project, const std::string& name, const scene::Document* doc, NamesFound& out) {
    const std::string folder = folder_of(project, name);
    const auto add = [&](std::string file) {
        if (std::ranges::none_of(out.unread, [&](const UncheckedFile& u) { return u.path == file; })) out.unread.push_back({std::move(file), "does not read, as in a merge conflict: a name in it stays"});
    };
    if (doc == nullptr) add(folder);
    else for (const std::string& file : doc->unread()) add(folder + "/" + file);
}
// The components no loaded code knows: nobody can say which of their values are names.
void add_unknown(const scene::Project& project, const std::string& name, const scene::Document& doc, const std::function<bool(std::uint64_t)>& wanted, NamesFound& out) {
    const schema::ReadScope scope("editor");
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity* const e = doc.find(id);
        for (const auto& [type, value] : e->components) {
            if (schema::find_type(type) != nullptr) continue;
            bool names = false;
            const std::string text = core::json::write_line(value);
            text_refs::each_string(text, [&](std::string_view x) { std::uint64_t stable = 0; names = names || (scene::parse_stable_ref(x, stable) && wanted(stable)); });
            if (names) out.unread.push_back({folder_of(project, name), "the component " + type + " of " + e->name + " is not known to the editor, so a name in it stays"});
        }
    }
}

// The field with the file it is in, and why that cannot be written when nothing else holds it back.
OutsideName outside(const scene::Project& project, const std::string& name, const scene::Document& doc, scene::NamedField field, std::string why) {
    std::string in = doc.file_name(), full;
    if (field.entity.valid()) {
        scene::LocalId root = field.entity;
        for (const scene::Entity* e = doc.find(root); e != nullptr && e->parent.valid(); e = doc.find(root)) root = e->parent;
        in = "objects/" + root.str() + ".json";
    }
    if (why.empty()) {
        if (!project.scene_path(name, in, full, why)) why = why.empty() ? "its file has no place in the project" : why;
        else if (platform::exists(full) && !platform::writable(full)) why = "the file is read-only";
    }
    return {name, folder_of(project, name) + "/" + in, std::move(field), std::move(why)};
}

// The rows of the entity's director, or of those in its prefab instance, whose object `nobody` says is none; `row`: its place in the list.
using NobodysRow = std::function<bool(std::size_t row, std::string_view target)>;
void rows_of(const std::string& document, const scene::Document& doc, scene::LocalId id, const scene::PrefabLoader& load, const NobodysRow& nobody, std::vector<DirectorRow>& out) {
    const scene::Entity* const e = doc.find(id);
    if (e == nullptr) return;
    const schema::ReadScope scope("editor");
    const auto take = [&](const scene::Entity& at) {
        const auto it = at.components.find(std::string(kDirector));
        if (it == at.components.end()) return;
        const std::uint64_t sequence = assets::AssetId::parse(text_of(it->second, "sequence")).value;
        std::size_t place = 0;
        for (const Value& row : list_of(it->second, "bindings")) {
            DirectorRow r{document, id, e->name, sequence, text_of(row, "name"), {}, {}, {}, {}};
            if (!nobody(place++, text_of(row, "entity")) || sequence == 0 || r.binding.empty()) continue;
            if (std::ranges::none_of(out, [&](const DirectorRow& o) { return o.document == r.document && o.director == r.director && o.sequence == r.sequence && o.binding == r.binding; })) out.push_back(std::move(r));
        }
    };
    if (e->prefab == nullptr) { take(*e); return; }
    scene::Document expanded;
    std::vector<scene::Issue> issues;
    (void)scene::expand_entity(doc, id, load, expanded, issues);
    for (const scene::LocalId part : expanded.all()) take(*expanded.find(part));
}

// The tracks of the sequence, and of those nested in it, that play on the binding; its kind as the sequence declares it, empty without one.
std::string tracks_of(const Snapshot& at, const scene::Project& project, std::uint64_t sequence, const std::string& binding, int depth, DirectorRow& row) {
    const auto problem = [&](std::string why) { if (row.problem.empty()) row.problem = std::move(why); return std::string(); };
    const assets::ManifestEntry* const entry = at.manifest != nullptr ? at.manifest->find(at.manifest->resolve(assets::AssetId{sequence})) : nullptr;
    if (entry == nullptr) return problem("the project has no asset " + assets::AssetId{sequence}.str());
    const std::string file = "assets/" + entry->path;
    if (depth == 0) row.file = file;
    std::string full, bytes, error;
    Value root;
    core::json::ParseError parse;
    if (project.resolved_root() == nullptr || !assets::project_file(*project.resolved_root(), entry->path, full, error) || !sequencer::read_source(full, bytes, error)) return problem(file + " does not read: " + error);
    if (!core::json::parse(platform::without_utf8_bom(bytes), root, parse)) return problem(file + " does not read: it is no JSON, as in a merge conflict");
    std::string kind;
    for (const Value& b : list_of(root, "bindings")) if (text_of(b, "name") == binding) kind = text_of(b, "kind");
    for (const Value& track : list_of(root, "tracks")) {
        const Value* const number = track.type() == Type::Object ? track.find("id") : nullptr;
        std::string id = number != nullptr ? core::json::write_line(*number) : std::string();
        if (!id.empty()) id.pop_back();  // the line's end
        const std::string type = text_of(track, "type");
        const auto plays = [&](const std::string& use) {
            if (std::ranges::none_of(row.tracks, [&](const SequenceTrack& t) { return t.file == file && t.id == id && t.use == use; })) row.tracks.push_back({file, id, type, use});
        };
        if (text_of(track, "target") == binding) plays("target");
        if (type == "transform" && text_of(track, "path") == binding) plays("path");
        for (const Value& clip : list_of(track, "clips")) {
            if (type == "camera" && text_of(clip, "camera") == binding) plays("camera");
            if (type == "wait" && text_of(clip, "condition") == "chunks_resident" && text_of(clip, "binding") == binding) plays("wait");
            if (type == "action") {
                const Value* const args = clip.type() == Type::Object ? clip.find("args") : nullptr;
                const schema::ReadScope scope("editor");
                const schema::Type* const known = schema::find_type(text_of(clip, "args_type"));
                if (args != nullptr && known != nullptr) {
                    Value values = *args;
                    scene::visit_entity_refs(*known, values, [&](std::string_view field, Value& cell) { if (cell.as_string() == binding) plays("args." + std::string(field)); });
                }
            }
            if (type != "sequence" || depth >= kDeepest) continue;
            const Value* const inner = clip.type() == Type::Object ? clip.find("bindings") : nullptr;
            const std::uint64_t child = assets::AssetId::parse(text_of(clip, "sequence")).value;
            if (inner == nullptr || inner->type() != Type::Object || child == 0) continue;
            for (const auto& [name, parent] : inner->as_object()) if (parent.type() == Type::String && parent.as_string() == binding) (void)tracks_of(at, project, child, name, depth + 1, row);
        }
    }
    return kind;
}
// `scene_only`: rows of bindings that a scene's object fills; a runtime one is code's, a spawned one the sequence's.
void find_tracks(const Snapshot& at, const scene::Project& project, bool scene_only, std::vector<DirectorRow>& rows) {
    for (DirectorRow& r : rows) if (const std::string kind = tracks_of(at, project, r.sequence, r.binding, 0, r); scene_only && kind != "scene" && r.problem.empty()) r.tracks.clear();
    std::erase_if(rows, [](const DirectorRow& r) { return r.tracks.empty() && r.problem.empty(); });
}

// The ids by which others name what went: its own, or, when it stood in a prefab, the one each instance of that prefab gave it. Not all of them once `stopped` says so.
std::map<std::uint64_t, std::uint64_t> wanted_ids(const Deleted& d, const Index& index, Reader& reader, const std::function<bool()>& stopped) {
    std::map<std::uint64_t, std::uint64_t> wanted;
    using Lost = std::vector<std::pair<std::uint64_t, std::uint64_t>>;
    Lost base;
    for (const auto& [id, name] : d.names) base.emplace_back(id, id);
    for (const auto& [part, owner] : d.parts) base.emplace_back(part, owner);
    if (d.prefab.empty()) { wanted.insert(base.begin(), base.end()); return wanted; }
    std::map<std::string, Lost> lost{{d.prefab, std::move(base)}};
    const std::function<const Lost&(const std::string&, int)> lost_in = [&](const std::string& path, int depth) -> const Lost& {
        const auto [it, fresh] = lost.try_emplace(path);
        const scene::DocumentEntry* const entry = reader.project().document_by_path(path);
        const auto ids = entry != nullptr ? index.documents.find(entry->name) : index.documents.end();
        if (!fresh || depth > kDeepestPrefab || ids == index.documents.end() || ids->second.prefabs.empty() || stopped()) return it->second;
        Lost inner;
        if (const scene::Document* const doc = reader.document(entry->name))
            for (const scene::LocalId id : doc->all())
                if (const scene::Entity* const e = doc->find(id); e->prefab != nullptr) for (const auto& [part, owner] : lost_in(e->prefab->path, depth + 1)) inner.emplace_back(scene::instance_stable_id(e->stable, part), owner);
        return lost[path] = std::move(inner);
    };
    for (const auto& [name, ids] : index.documents) {
        if (std::ranges::all_of(ids.prefabs, [&](const std::string& path) { return lost_in(path, 0).empty(); })) continue;
        if (stopped()) return wanted;
        const scene::Document* const doc = reader.document(name);
        if (doc == nullptr) continue;
        for (const scene::LocalId id : doc->all())
            if (const scene::Entity* const e = doc->find(id); e->prefab != nullptr) for (const auto& [part, owner] : lost_in(e->prefab->path, 0)) wanted.emplace(scene::instance_stable_id(e->stable, part), owner);
    }
    return wanted;
}

// The name of the world a chunk is of, else the document's own: what loads together.
std::string group_of(const scene::Project& project, const std::string& name) {
    std::string_view key;
    const scene::DocumentEntry* const world = project.document(name) == nullptr ? project.world_of_chunk(name, key) : nullptr;
    return world != nullptr ? world->name : name;
}

void find_names_of(const Deleted& d, const Snapshot& at, const Index& index, Reader& reader, core::Work& work, NamesFound& out) {
    const std::map<std::uint64_t, std::uint64_t> wanted = wanted_ids(d, index, reader, [&] { return !(out.stopped = ends_early(at, work)).empty(); });
    const auto asked = [&](std::uint64_t id) { return wanted.contains(id); };
    out.rows = d.rows;
    for (const auto& [name, ids] : index.documents) {
        if (d.loads_with(name) || (!ids.unsaved && std::ranges::none_of(ids.others, asked))) continue;
        if (out.stopped = ends_early(at, work); !out.stopped.empty()) break;
        const scene::Document* const doc = reader.document(name);
        add_unread(reader.project(), name, doc, out);
        if (doc == nullptr) continue;
        add_unknown(reader.project(), name, *doc, asked, out);
        std::vector<scene::Command> unused;
        std::set<scene::LocalId> directors;
        for (scene::NamedField& f : scene::empty_names(*doc, [&](const scene::Entity*, std::string_view target) { std::uint64_t id = 0; return scene::parse_stable_ref(target, id) && asked(id); }, unused)) {
            std::uint64_t id = 0;
            (void)scene::parse_stable_ref(f.target, id);
            const std::uint64_t object = wanted.at(id);
            // what loads with the field answers first; another scene's object may be meant as well as the one that went
            const std::string group = group_of(reader.project(), name);
            std::vector<std::string> holders;
            bool own = false;
            if (d.prefab.empty()) for (const auto& [other, held] : index.documents) {
                if (d.loads_with(other) || std::ranges::find(held.held, object) == held.held.end()) continue;
                own = own || group_of(reader.project(), other) == group;
                holders.push_back(other);
            }
            if (own) continue;
            if (holders.empty() && f.field.find(kDirector) != std::string::npos) directors.insert(f.entity);
            out.fields.push_back(outside(reader.project(), name, *doc, std::move(f), holders.empty() ? std::string() : some_of(holders) + (holders.size() == 1 ? " has" : " have") + " an object with the same id, which it may name as well"));
        }
        for (const scene::LocalId id : directors)
            rows_of(name, *doc, id, reader.loader(), [&](std::size_t, std::string_view target) { std::uint64_t stable = 0; return scene::parse_stable_ref(target, stable) && asked(stable); }, out.rows);
    }
    find_tracks(at, reader.project(), false, out.rows);
}

// The names of nobody in the documents that do not load with `l.here`, and what is known of every id that fields name and nobody has.
void find_names_of_nobody(ProjectLook& l, const Index& index, Reader& reader, core::Work& work) {
    NamesFound& out = l.found;
    const scene::Project& project = reader.project();
    const auto own = [&](std::string_view name) { return l.here.loads_with(name); };
    const auto stopped = [&] { return !(out.stopped = ends_early(l.at, work)).empty(); };
    // a world's names answer to the world alone: its bake finds no object of another document, the scene it was converted from among them
    const bool world = !l.here.world.empty();
    std::unordered_set<std::uint64_t> held, here, known;
    const auto hold = [&](std::string_view name, const std::vector<std::uint64_t>& ids) {
        held.insert(ids.begin(), ids.end());
        if (world && own(name)) here.insert(ids.begin(), ids.end());
    };
    for (const auto& [name, ids] : l.at.open_ids) hold(name, ids);
    for (const auto& [name, ids] : index.documents) hold(name, ids.held);
    if (l.at.manifest != nullptr) for (const assets::ManifestEntry& e : l.at.manifest->entries()) {
        known.insert(e.id.value);
        for (const assets::SubAsset& part : e.subassets) known.insert(part.id.value);
        for (const assets::SubAssetAlias& alias : e.aliases) known.insert(alias.id.value);
    }
    std::vector<std::pair<std::string, scene::NamedField>> fields;
    std::set<std::string> naming;
    std::set<std::uint64_t> targets;
    for (const auto& [name, ids] : index.documents) {
        const auto nobodys = [&holds = world && own(name) ? here : held](std::uint64_t id) { return !holds.contains(id); };
        if (!ids.unsaved && std::ranges::none_of(ids.others, [&](std::uint64_t id) { return nobodys(id) && !known.contains(id); })) continue;
        if (stopped()) return;
        const scene::Document* const doc = reader.document(name);
        if (!own(name)) add_unread(project, name, doc, out);
        if (doc == nullptr) continue;
        if (!own(name)) add_unknown(project, name, *doc, [&](std::uint64_t id) { return nobodys(id) && !known.contains(id); }, out);
        std::vector<scene::Command> unused;
        for (scene::NamedField& f : scene::empty_names(*doc, [&](const scene::Entity*, std::string_view target) { std::uint64_t id = 0; return scene::parse_stable_ref(target, id) && nobodys(id); }, unused)) {
            std::uint64_t id = 0;
            (void)scene::parse_stable_ref(f.target, id);
            targets.insert(id);
            naming.insert(name);
            fields.emplace_back(name, std::move(f));
        }
    }
    for (const std::shared_ptr<const Deleted>& d : l.deletes) {
        for (const auto& [id, name] : d->names) out.gone.insert_or_assign(id, id);
        for (const auto& [part, object] : d->parts) out.gone.insert_or_assign(part, object);
        if (targets.empty() || d->prefab.empty()) continue;
        for (const auto& [id, object] : wanted_ids(*d, index, reader, stopped)) out.gone.insert_or_assign(id, object);
        if (stopped()) return;
    }
    // what is asked of every document: the ids that are named, and the deleted objects they were of
    std::set<std::uint64_t> asked = targets, alive, alive_here;
    std::set<std::uint64_t> newer;                             // the ids that replaced named ones
    std::set<std::pair<std::uint64_t, std::string>> standing;  // those that an object has, with what it stands in
    std::vector<std::uint64_t> replaced(targets.begin(), targets.end());
    while (!replaced.empty()) {
        const std::uint64_t id = replaced.back();
        replaced.pop_back();
        for (const auto& [in, now] : new_ids_of(l.renamed, id)) if (newer.insert(now.id).second) replaced.push_back(now.id);
    }
    if (!newer.empty()) for (const auto& [name, ids] : index.documents) for (const std::uint64_t id : ids.held) if (newer.contains(id)) standing.emplace(id, group_of(project, name));
    for (const std::uint64_t id : targets) if (const auto taken = out.gone.find(id); taken != out.gone.end()) asked.insert(taken->second);
    for (const std::uint64_t id : asked) {
        if (held.contains(id)) alive.insert(id);
        if (here.contains(id)) alive_here.insert(id);
    }
    std::set<std::string> doubts;
    for (const UncheckedFile& u : index.unread) doubts.insert(u.path + " " + u.why);
    for (const scene::DocumentEntry& e : project.documents()) if (!index.documents.contains(e.name)) doubts.insert(e.path + " of project.json has no file here");
    const auto whole = [&](const std::string& at, const FolderIds& ids, const scene::Document* doc) {
        if (doc == nullptr || !doc->unread().empty()) doubts.insert(at + (doc == nullptr ? " does not read" : " has an object file that does not read"));
        else if (!std::ranges::includes(ids.files, ids.listed)) doubts.insert(at + " lacks an object file that it lists");
    };
    if (!targets.empty()) for (const auto& [name, ids] : index.documents) {
        const bool lacks = !std::ranges::includes(ids.files, ids.listed);
        if (!ids.derives && !lacks) continue;
        if (stopped()) return;
        const scene::Document* const doc = reader.document(name);
        whole(name, ids, doc);
        if (doc != nullptr) reader.ids_of(*doc, doubts, [&](std::uint64_t id) {
            if (newer.contains(id)) standing.emplace(id, group_of(project, name));
            if (!asked.contains(id)) return;
            alive.insert(id);
            if (world && own(name)) alive_here.insert(id);
        });
        if (!ids.directors && !naming.contains(name)) reader.drop(name);
    }
    std::map<std::uint64_t, std::string> asides, asides_here;
    if (!targets.empty()) for (const auto& [folder, ids] : index.asides) {
        const bool unsaved = !ids.document.empty();
        const std::string why = unsaved ? ids.document + " still has its object in the files: save " + ids.document + ", then do this again"
                                : inside(folder, kCopies) ? "a recovery copy of unsaved work has an object with this id: " + folder
                                                          : folder + " has an object with this id, and project.json does not list it";
        const auto take = [&](std::uint64_t id) {
            if (!asked.contains(id)) return;
            if (unsaved) { asides.insert_or_assign(id, why); return; }
            asides.emplace(id, why);
            asides_here.emplace(id, why);
        };
        for (const std::uint64_t id : ids.held) take(id);
        const bool lacks = !std::ranges::includes(ids.files, ids.listed);
        if (!ids.derives && !lacks) continue;
        if (stopped()) return;
        const std::unique_ptr<scene::Document> doc = reader.load(folder);
        whole(folder, ids, doc.get());
        if (doc != nullptr) reader.ids_of(*doc, doubts, take);
    }
    std::string doubt;
    for (const std::string& d : doubts) doubt += (doubt.empty() ? "" : "; ") + d;
    // Empty when no command replaced the id in the world `in`, or in any document when `in` is empty.
    const auto new_id = [&](std::uint64_t id, const std::string& in) {
        const std::map<std::string, ObjectAt>& places = new_ids_of(l.renamed, id);
        const auto first = in.empty() ? places.begin() : places.find(in);
        if (first == places.end()) return std::string();
        ObjectAt now = first->second;
        // a note whose old id stands again is of an undone command
        for (std::size_t i = 0; i < l.renamed.size() && !standing.contains({now.id, now.in}); ++i) {
            const std::map<std::string, ObjectAt>& next = new_ids_of(l.renamed, now.id);
            const auto it = next.find(now.in);
            if (it == next.end()) break;
            now = it->second;
        }
        return "its object has the id " + scene::stable_ref_text(now.id) + " now";
    };
    std::map<std::uint64_t, std::string> lost;  // why a name stays that no new id is meant for
    for (const std::uint64_t id : targets) {
        const bool elsewhere = alive.contains(id);
        if (elsewhere && (!world || alive_here.contains(id))) continue;
        NamesFound::Nobody& n = out.nobody[id];
        n.elsewhere = elsewhere;
        const auto taken = out.gone.find(id);
        const std::uint64_t object = taken != out.gone.end() ? taken->second : id;
        const auto may_be = [&](const std::map<std::uint64_t, std::string>& at) {
            const auto by_id = at.find(id), by_object = at.find(object);
            return by_id != at.end() ? by_id->second : by_object != at.end() ? by_object->second : doubts.empty() ? std::string() : "its object may be there: " + doubt;
        };
        std::string& why = lost[id] = may_be(asides);
        if (why.empty() && (taken == out.gone.end() || alive.contains(object))) why = "nothing in the project has this id, but this session did not delete its object";
        n.here = new_id(id, l.here.world);
        if (n.here.empty()) n.here = may_be(asides_here);
        n.why = new_id(id, {});
        if (n.why.empty()) n.why = why;
    }
    for (auto& [name, f] : fields) {
        std::uint64_t id = 0;
        (void)scene::parse_stable_ref(f.target, id);
        const auto n = out.nobody.find(id);
        if (own(name) || n == out.nobody.end() || n->second.elsewhere) continue;
        std::string why = n->second.why;
        const std::string group = group_of(project, name);
        if (const scene::DocumentEntry* const entry = project.document(group); entry != nullptr && entry->kind == "world") {
            why = new_id(id, group);
            if (why.empty()) why = lost.at(id);
        }
        out.fields.push_back(outside(project, name, *reader.document(name), std::move(f), std::move(why)));
    }
    for (const auto& [name, ids] : index.documents) {
        if (!ids.directors) continue;
        if (stopped()) return;
        const scene::Document* const doc = reader.document(name);
        if (doc == nullptr) continue;
        for (const scene::LocalId id : doc->all()) {
            const scene::Entity* const e = doc->find(id);
            const bool director = e->components.contains(std::string(kDirector)) || (e->prefab != nullptr && std::ranges::any_of(e->prefab->overrides, [](const scene::Override& o) { return o.path.find(kDirector) != std::string::npos; }));
            if (director) rows_of(name, *doc, id, reader.loader(), [&](std::size_t, std::string_view target) {
                std::uint64_t stable = 0;
                if (target.empty() || !scene::parse_stable_ref(target, stable)) return target.empty();
                const auto n = out.nobody.find(stable);
                return n != out.nobody.end() && (!n->second.elsewhere || own(name));
            }, out.rows);
        }
    }
    find_tracks(l.at, project, true, out.rows);
    for (const OutsideName& n : out.fields) if (n.why.empty() && !l.at.open.contains(n.document) && !out.read.contains(n.document)) out.read.emplace(n.document, reader.take(n.document));
}

// The fields of the open world, its closed chunks included, or of the open scene that name an object nobody has. Each document is read once.
void find_dead(ProjectLook& l, Reader& reader, core::Work& work) {
    DeadNames& out = l.dead;
    const std::string& world = l.here.world;
    std::set<std::string> doubts, reasons;  // of the whole world; of a single name
    std::vector<std::string> names{world.empty() ? l.here.document : world};
    if (!world.empty()) {
        std::string chunks, why;
        std::vector<platform::FileInfo> folders;
        if (!reader.project().scene_path(world, "chunks", chunks, why) || (platform::exists(chunks) && !platform::list_directory(chunks, folders))) doubts.insert("the chunks of " + world + " do not read");
        for (const platform::FileInfo& f : folders) if (f.directory) names.push_back(world + "/" + std::string(f.name));
        for (const std::string& name : l.at.open) if (inside(name, world) && std::ranges::find(names, name) == names.end()) names.push_back(name);
    }
    // a prefab as its files hold it whole: one that is missing, in a merge conflict or open with changes may have the object all the same
    const auto sure = [&](const std::string& path, const scene::Document*& prefab) {
        prefab = reader.prefab(path);
        const scene::DocumentEntry* const entry = reader.project().document_by_path(path);
        const char* const why = prefab == nullptr ? " is missing or does not read" : !prefab->unread().empty() ? " has an object file that does not read" : entry != nullptr && l.at.unsaved.contains(entry->name) ? " is open with unsaved changes" : nullptr;
        if (why != nullptr) doubts.insert("prefab " + path + why);
        return why == nullptr;
    };
    std::vector<DeadNames::In> found;  // fields whose object their document lacks
    std::unordered_set<std::uint64_t> living;
    std::map<std::string, std::vector<std::uint64_t>> instances;  // by prefab
    for (const std::string& name : names) {
        if (l.found.stopped = ends_early(l.at, work); !l.found.stopped.empty()) return;
        const scene::Document* const doc = reader.document(name);
        if (doc == nullptr) { doubts.insert(name + " does not read"); continue; }
        const schema::ReadScope scope("editor");
        std::unordered_set<std::uint64_t> own;
        for (const scene::LocalId id : doc->all()) {
            const scene::Entity* const e = doc->find(id);
            own.insert(e->stable);
            if (e->prefab != nullptr) instances[e->prefab->path].push_back(e->stable);
            for (const auto& [type, value] : e->components) if (schema::find_type(type) == nullptr) doubts.insert("the type " + type + " is not known, so its fields were not looked at");
        }
        const bool whole = doc->unread().empty();
        if (!whole) doubts.insert(name + " has an object file that does not read");
        std::vector<scene::Command> unused;
        DeadNames::In in{name, scene::empty_names(*doc, [&](const scene::Entity* holder, std::string_view target) {
            std::uint64_t stable = 0;
            if (scene::parse_stable_ref(target, stable)) return !own.contains(stable);
            const scene::LocalId local = scene::LocalId::parse(target);
            if (local.valid() && doc->find(local) != nullptr) return false;
            // an instance's own fields may name an object of its prefab
            const scene::Document* prefab = nullptr;
            const bool known = holder == nullptr || holder->prefab == nullptr || sure(holder->prefab->path, prefab);
            if (known && prefab != nullptr && prefab->find(local) != nullptr) return false;
            if (known && whole) return true;
            ++out.kept;
            return false;
        }, unused)};
        living.insert(own.begin(), own.end());
        if (!in.fields.empty()) found.push_back(std::move(in)); else reader.drop(name);
    }
    // an instance's own objects have ids that only its prefab gives: asked for a name nothing else answers to
    std::unordered_set<std::uint64_t> unheld;
    if (!world.empty()) for (const DeadNames::In& in : found) for (const scene::NamedField& f : in.fields) if (std::uint64_t id = 0; scene::parse_stable_ref(f.target, id) && !living.contains(id)) unheld.insert(id);
    if (!unheld.empty()) for (const auto& [path, holders] : instances) {
        if (l.found.stopped = ends_early(l.at, work); !l.found.stopped.empty()) return;
        for (const std::uint64_t part : reader.parts(path, doubts, 0)) for (const std::uint64_t holder : holders) if (const std::uint64_t id = scene::instance_stable_id(holder, part); unheld.contains(id)) living.insert(id);
    }
    for (DeadNames::In& in : found) {
        std::erase_if(in.fields, [&](const scene::NamedField& f) {
            std::uint64_t stable = 0;
            if (!scene::parse_stable_ref(f.target, stable)) return false;
            if (living.contains(stable)) return true;
            const auto nobody = l.found.nobody.find(stable);
            if (nobody == l.found.nobody.end()) return true;  // an object of another document
            const std::string& why = world.empty() ? nobody->second.why : nobody->second.here;
            if (why.empty() && doubts.empty()) return false;
            if (!why.empty()) reasons.insert(why);
            ++out.kept;
            return true;
        });
        if (in.fields.empty()) continue;
        out.fields += in.fields.size();
        if (!l.at.open.contains(in.document)) l.found.read.insert_or_assign(in.document, reader.take(in.document));
        out.documents.push_back(std::move(in));
    }
    reasons.merge(doubts);
    if (out.kept != 0) out.doubts.assign(reasons.begin(), reasons.end());
}

std::vector<std::string> folders_of(const scene::Project& project, const std::function<bool(const std::string&)>& left_out) {
    std::set<std::string> out;
    for (const scene::DocumentEntry& e : project.documents()) if (!left_out(e.name)) out.insert(e.path);
    return {out.begin(), out.end()};
}

void look_for(const Snapshot& at, const std::vector<std::shared_ptr<const Deleted>>& deleted, std::vector<NamesFound>& found) {
    core::Work work("Names of deleted objects", true);
    Reader reader(at);
    std::string why;
    const bool open = reader.open(why);
    const Index index = open ? index_of(at, reader.project(), folders_of(reader.project(), [&](const std::string& name) { return std::ranges::all_of(deleted, [&](const auto& d) { return d->loads_with(name); }); }), work) : Index{};
    for (std::size_t i = 0; i < deleted.size(); ++i) {
        found[i].project = at.project;
        found[i].stopped = open ? index.stopped : why;
        if (!open) continue;
        found[i].unopened = index.unread;
        if (index.stopped.empty()) find_names_of(*deleted[i], at, index, reader, work, found[i]); else find_tracks(at, reader.project(), false, found[i].rows = deleted[i]->rows);
    }
}

// Every document as project.json has them, and what else may hold an object: any folder of scenes/ and prefabs/, and other sessions' recovery copies.
void look_for_all(ProjectLook& l) {
    core::Work work("Names of deleted objects", true);
    Reader reader(l.at);
    l.found.project = l.at.project;
    if (!reader.open(l.found.stopped)) return;
    l.folders = folders_of(reader.project(), [](const std::string&) { return false; });
    for (const std::string_view f : {std::string_view("scenes"), std::string_view("prefabs"), kCopies}) l.folders.emplace_back(f);
    const Index index = index_of(l.at, reader.project(), l.folders, work, l.own_copies);
    l.digest = index.digest;
    l.found.stopped = index.stopped;
    l.found.unopened = index.unread;
    if (index.stopped.empty()) find_names_of_nobody(l, index, reader, work);
    if (l.found.stopped.empty()) find_dead(l, reader, work);
}
// The same files once more, right before the write.
void look_again(ProjectLook& l) {
    core::Work work("Names of deleted objects", true);
    text_refs::SearchOutcome outcome;
    l.stopped = search(l.at, l.folders, [](const std::string&, const text_refs::ParsedFile&, const core::ContentHash&, const std::string*, text_refs::FileRefs&) { return true; }, work, outcome, l.own_copies);
    l.now = outcome.digest;
}

std::string row_reason(const DirectorRow& r) {
    return r.problem.empty() ? "the sequence keeps its binding " + r.binding + ", which has no object in " + r.document + ": every director that plays it uses it. Bind another object, or remove the tracks" : r.problem;
}
Value row_json(const DirectorRow& r) {
    Array tracks;
    for (const SequenceTrack& t : r.tracks) tracks.emplace_back(Value(Object{{"file", Value(t.file)}, {"id", Value(t.id)}, {"type", Value(t.type)}, {"use", Value(t.use)}}));
    return Value(Object{{"file", Value(r.file)}, {"why", Value(row_reason(r))}, {"binding", Value(r.binding)}, {"document", Value(r.document)}, {"director", Value(r.director.str())}, {"entity", Value(r.name)}, {"tracks", Value(std::move(tracks))}});
}
// The files a look leaves alone, each with the reason and what of it names an object that is gone.
void add_left(const NamesFound& found, Array& left) {
    std::map<std::pair<std::string, std::string>, Array> kept;
    for (const OutsideName& n : found.fields) if (!n.why.empty()) kept[{n.file, n.why}].push_back(named_field_json(n.document, n.field));
    for (auto& [at, fields] : kept) left.emplace_back(Value(Object{{"file", Value(at.first)}, {"why", Value(at.second)}, {"fields", Value(std::move(fields))}}));
    for (const DirectorRow& r : found.rows) left.push_back(row_json(r));
    for (const std::vector<UncheckedFile>* const part : {&found.unread, &found.unopened}) for (const UncheckedFile& u : *part) left.emplace_back(Value(Object{{"file", Value(u.path)}, {"why", Value(u.why)}}));
}

std::string row_text(const DirectorRow& r) {
    if (!r.problem.empty()) return r.problem;
    std::vector<std::string> tracks;
    for (const SequenceTrack& t : r.tracks) tracks.push_back(t.type + " " + t.id + (t.file == r.file ? "" : " of " + t.file));
    return r.file + ", " + counted(r.tracks.size(), "track", "tracks") + " on " + r.binding + " (" + some_of(tracks, 6) + "), which " + r.name + " in " + r.document + " binds";
}

void say_elsewhere(Session& s, const Deleted& d, const NamesFound& found) {
    std::set<std::string> objects, documents;
    std::vector<std::string> fields, kept, rows;
    std::string why;
    for (const OutsideName& n : found.fields) {
        (n.why.empty() ? fields : kept).push_back(n.file + ": " + n.field.text());
        if (n.why.empty()) documents.insert(n.document); else if (why.empty()) why = n.why;
        std::uint64_t id = 0;
        (void)scene::parse_stable_ref(n.field.target, id);
        const auto part = d.parts.find(id);
        if (const auto it = d.names.find(part != d.parts.end() ? part->second : id); it != d.names.end()) objects.insert(it->second);
    }
    for (const DirectorRow& r : found.rows) {
        rows.push_back(row_text(r));
        if (!r.object.empty()) objects.insert(r.object);
    }
    const std::string what = objects.size() == 1 ? *objects.begin() : d.names.size() == 1 ? d.names.begin()->second : "a deleted object";
    if (!fields.empty())
        s.log(core::Severity::Warning, "editor", counted(fields.size(), "field of ", "fields of ") + counted(documents.size(), "other document", "other documents") + (fields.size() == 1 ? " names " : " name ") + what + ", which was deleted: " + some_of(fields) + ". " + "Save " + d.document + ", then " + std::string(kEmptiesThem) + " empties them; while the delete is the newest step one Undo then brings back both.");
    if (!kept.empty()) s.log(core::Severity::Info, "editor", counted(kept.size(), "field", "fields") + (kept.size() == 1 ? " with the id of " : " with the ids of ") + what + " may mean another object: " + some_of(kept) + ", because " + why + ".");
    if (!rows.empty()) s.log(core::Severity::Warning, "editor", "Tracks lost their object " + what + ": " + some_of(rows) + ". The sequence keeps the binding for its other directors: bind another object, or remove the tracks.");
    for (const auto& [part, severity] : {std::pair{&found.unread, core::Severity::Warning}, {&found.unopened, core::Severity::Info}})
        if (!part->empty()) s.log(severity, "editor", counted(part->size(), "file", "files") + " may still name " + what + ": " + part->front().path + ": " + part->front().why + (part->size() > 1 ? ", and more" : "") + ".");
    if (!found.stopped.empty()) s.log(core::Severity::Warning, "editor", "Not every other document was looked through for names of " + what + ": " + found.stopped + ". " + std::string(kEmptiesThem) + " looks again.");
}

void put_elsewhere(CommandResult& r, const std::vector<std::shared_ptr<const NamesFound>>& all, bool finished) {
    Array fields, left;
    std::string stopped;
    for (const auto& found : all) {
        for (const OutsideName& n : found->fields) if (n.why.empty()) fields.push_back(named_field_json(n.document, n.field, n.file));
        add_left(*found, left);
        if (stopped.empty()) stopped = found->stopped;
    }
    if (!finished && stopped.empty()) stopped = "the other documents of the project are still looked through; the Console says what is found";
    if (fields.empty() && left.empty() && stopped.empty()) return;
    Object o{{"finished", Value(stopped.empty())}};
    if (!stopped.empty()) o.emplace_back("why", Value(std::move(stopped)));
    if (!fields.empty()) o.emplace_back("hint", Value("save the scene of the delete, then " + std::string(kEmptiesThem) + " empties the fields in the same session, on the command line in one jage edit replay; while the delete is the newest step one undo then brings back both"));
    o.emplace_back("fields", Value(std::move(fields)));
    o.emplace_back("left", Value(std::move(left)));
    r.value.set("elsewhere", Value(std::move(o)));
}

// The newest step as the deletion leaves it: a command that joins more to it gives it another number.
void mark_delete(Session& s, DeleteStep& at) {
    const OpenDocument* const d = s.document(at.document);
    at.step = d != nullptr ? d->undo->step_id(false, 0) : 0;
    const WorldEditing* const w = s.in_edited_world(at.document) ? s.world_editing() : nullptr;
    at.world_step = w != nullptr && !w->undo_ids.empty() ? w->undo_ids.back() : 0;
}

// Whether a delete is this session's still: not undone, and not given up by a close without a save.
bool counts(Session& s, const Deleted& d) {
    const LookState& st = state(s);
    const OpenDocument* const in = s.document(d.document);
    return !st.undone.contains(d.number) && (st.saved.contains(d.number) || (in != nullptr && in->opened == d.opened));
}

// Whether an edit since the look may have given a name its object back; what a save or another program changed is the second look's part.
bool edited_back(Session& s, const ProjectLook& l) {
    const Revisions now = unsaved_revisions(s);
    // closed without a save, its files hold again what was deleted in it
    if (std::ranges::any_of(l.revisions, [&](const auto& was) { return s.document(was.first) == nullptr; })) return true;
    std::set<std::uint64_t> asked, here;  // here: an object of the open world alone would answer
    for (const auto& [id, n] : l.found.nobody) {
        std::set<std::uint64_t>& in = n.elsewhere ? here : asked;
        in.insert(id);
        if (const auto taken = l.found.gone.find(id); taken != l.found.gone.end()) in.insert(taken->second);
    }
    const auto either = [&](std::uint64_t id) { return asked.contains(id) || here.contains(id); };
    const NewIds& renamed = state(s).renamed;
    if (std::ranges::any_of(asked, [&](std::uint64_t id) { return new_ids_of(renamed, id) != new_ids_of(l.renamed, id); })) return true;
    if (std::ranges::any_of(here, [&](std::uint64_t id) { return new_ids_of(renamed, id).contains(l.here.world) != new_ids_of(l.renamed, id).contains(l.here.world); })) return true;
    if (std::ranges::any_of(l.deletes, [&](const auto& d) { return !counts(s, *d) && std::ranges::any_of(d->names, [&](const auto& name) { return either(name.first); }); })) return true;
    const auto at = [](const Revisions& all, const std::string& name) { const auto it = all.find(name); return it != all.end() ? it->second : 0; };
    return std::ranges::any_of(s.documents(), [&](const auto& d) {
        if (at(now, d->name) == at(l.revisions, d->name)) return false;
        const bool own = l.here.loads_with(d->name);
        if (d->doc->is_prefab() || std::ranges::any_of(d->doc->all(), [&](scene::LocalId id) { const std::uint64_t stable = d->doc->find(id)->stable; return own ? either(stable) : asked.contains(stable); })) return true;
        return std::ranges::any_of(l.dead.documents, [&](const DeadNames::In& in) {
            return in.document == d->name && std::ranges::any_of(in.fields, [&](const scene::NamedField& f) { return d->doc->find(scene::LocalId::parse(f.target)) != nullptr; });
        });
    });
}

constexpr std::string_view kChanged = "files or open documents of the project changed since the look, so no field was emptied: do it again";

// What the look found, as the answer or as the question. Empty: there are fields to empty, and nobody said no.
std::optional<CommandResult> list_dead(Session& s, ProjectLook& l, bool dry) {
    NamesFound& found = l.found;
    if (s.project() == nullptr || s.project_folder() != found.project) return CommandResult::fail("the project was closed during the look, no field was emptied");
    if (edited_back(s, l)) return CommandResult::fail(std::string(kChanged));
    const bool whole = found.stopped.empty();
    if (!whole) l.dead = {};
    DeadNames& dead = l.dead;
    if (whole) for (const OutsideName& n : found.fields) {
        if (!n.why.empty()) continue;
        if (dead.outside.empty() || dead.outside.back().document != n.document) dead.outside.push_back({n.document, {}});
        dead.outside.back().fields.push_back(n.field);
        ++dead.fields;
    }
    Array fields, reasons, left;
    add_left(found, left);
    std::string listed, kept;
    constexpr std::size_t kShown = 12;  // lines of the question
    for (const std::vector<DeadNames::In>* const part : {&dead.documents, &dead.outside}) for (const DeadNames::In& in : *part) for (const scene::NamedField& f : in.fields) {
        if (fields.size() < kShown) listed += "\n" + in.document + ": " + f.text();
        fields.push_back(named_field_json(in.document, f));
    }
    if (dead.fields > kShown) listed += "\nand " + std::to_string(dead.fields - kShown) + " more";
    for (const std::string& d : dead.doubts) { kept += (kept.empty() ? "" : "; ") + d; reasons.emplace_back(d); }
    if (dead.kept != 0) kept = std::to_string(dead.kept) + (dead.kept == 1 ? " more field finds no object and stays, because it is in doubt: " : " more fields find no object and stay, because they are in doubt: ") + kept;
    std::vector<std::string> alone;
    for (const Value& at : left) alone.push_back(text_of(at, "file") + " (" + text_of(at, "why") + ")");
    if (!alone.empty()) kept += (kept.empty() ? "" : ". ") + counted(alone.size(), "file is", "files are") + " left alone: " + some_of(alone);
    if (!whole) kept += (kept.empty() ? "" : ". ") + std::string("Not every document was looked through: ") + found.stopped;
    const auto answer = [&](bool emptied) {
        Object o{{"emptied", Value(emptied)}, {"count", Value(static_cast<std::int64_t>(dead.fields))}, {"fields", Value(fields)}, {"kept", Value(static_cast<std::int64_t>(dead.kept))}, {"reasons", Value(reasons)}, {"left", Value(left)}, {"finished", Value(whole)}};
        if (!whole) o.emplace_back("why", Value(found.stopped));
        return CommandResult::success(Value(std::move(o)));
    };
    if (dead.fields == 0 || dry) {
        if (!dry) s.log(kept.empty() ? core::Severity::Info : core::Severity::Warning, "editor", kept.empty() ? std::string("no field names an object that is gone") : "nothing was emptied. " + kept);
        return answer(false);
    }
    const std::string count = std::to_string(dead.fields) + (dead.fields == 1 ? " field names an object that is gone" : " fields name objects that are gone");
    const std::string opened = dead.outside.empty() ? std::string() : " Scenes and prefabs among them that are not open are opened and stay unsaved until you save.";
    if (s.ask_empty_names && !s.asks_nobody() && !s.ask_empty_names(count + ":" + listed + "\n\nThey are emptied in one step, and one Undo brings all of them back." + opened + (kept.empty() ? "" : "\n\n" + kept))) return CommandResult::fail("cancelled, no field was emptied");
    l.said = count.substr(0, count.find(" name")) + (dead.fields == 1 ? " that named an object that is gone is empty now" : " that named objects that are gone are empty now") + (kept.empty() ? "" : ". " + kept);
    l.done = answer(true);
    return std::nullopt;
}

// All of what list_dead listed, or nothing: no field changes when a file is not as the look had it or an edit may have brought an object back.
CommandResult write_dead(Session& s, ProjectLook& l) {
    if (s.project() == nullptr || s.project_folder() != l.found.project) return CommandResult::fail("the project was closed during the look, no field was emptied");
    if (!l.stopped.empty()) return CommandResult::fail(l.stopped + ", so no field was emptied: do it again");
    if (l.now != l.digest || edited_back(s, l)) return CommandResult::fail(std::string(kChanged));
    for (auto& [name, read] : l.found.read) if (read.first != nullptr) s.keep_read(name, std::move(read.first), std::move(read.second));
    DeleteStep& newest = state(s).newest;
    for (const auto& [id, object] : l.found.gone) if (newest.ids.contains(object)) newest.ids.insert(id);
    if (const scene::Result r = s.empty_dead_names(l.dead); !r.ok) return CommandResult::fail(r.reason);
    s.log(core::Severity::Info, "editor", l.said);
    return std::move(l.done);
}

// A part of the command beside the frames. The command runs again with `look` when it has ended: a person's then, a client's in its own seat when it asks.
CommandResult beside(Session& s, const std::shared_ptr<ProjectLook>& look, const Value& params, std::function<void()> work) {
    const auto again = [look, params](Session& in) {
        CommandResult r = CommandResult::fail("the project was closed during the look, no field was emptied");
        if (!look->at.stop->load(std::memory_order_acquire)) {
            state(in).ready = look;
            r = in.run("scene.empty_dead_names", params);
            state(in).ready.reset();
        }
        if (r.later) return;  // the next part runs
        look->answer = std::move(r);
        look->answered = true;
    };
    const bool person = !s.asks_nobody();
    look->ended = false;
    const auto end = [look, again, person](Session& in) {
        look->ended = true;
        if (person) again(in);
    };
    std::string error;
    if (!s.start_background(kProjectLook, {}, std::move(work), end, error)) return CommandResult::fail(s.background_running(kProjectLook) ? "the project is looked through for such names already" : error);
    CommandResult r = CommandResult::success(Value(Object{{"running", Value("Names of deleted objects")}}));
    r.later = [look, again, person](Session& in, CommandResult& out) {
        if (!person && look->ended && !look->answered) again(in);
        if (!look->answered) return false;
        out = look->answer;
        return true;
    };
    return r;
}
}  // namespace

core::json::Value named_field_json(const std::string& document, const scene::NamedField& f, const std::string& file) {
    Object o{{"document", Value(document)}, {"id", Value(f.entity.valid() ? f.entity.str() : std::string())}, {"entity", Value(f.name)}, {"field", Value(f.field)}, {"named", Value(f.target)}, {"component_removed", Value(f.component_goes)}};
    if (!file.empty()) o.emplace_back("file", Value(file));
    return Value(std::move(o));
}

namespace { JAGE_EDITOR_SESSION_HOOK(.name = "names-elsewhere", .project_closing = &stop_names_look); }

void note_renamed(Session& s, const std::map<std::uint64_t, std::string>& stables, const std::string& from, const std::string& to) {
    const std::string in = stands_in(s, from), now_in = stands_in(s, to);
    for (const auto& [was, now] : stables) if (std::uint64_t id = 0; scene::parse_stable_ref(now, id)) state(s).renamed[was].insert_or_assign(in, ObjectAt{id, now_in});
}
void note_document_renamed(Session& s, const std::string& was, const std::string& now) {
    for (auto& [id, places] : state(s).renamed) {
        for (auto& [in, at] : places) if (at.in == was) at.in = now;
        if (auto place = places.extract(was); !place.empty()) places.insert_or_assign(now, std::move(place.mapped()));
    }
}

std::vector<std::uint64_t> ids_below(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& roots) {
    const PrefabsNow prefabs(s);
    return ids_below(prefabs.load, doc, roots);
}
std::vector<std::uint64_t> ids_below(const scene::PrefabLoader& load, const scene::Document& doc, const std::vector<scene::LocalId>& roots) {
    std::vector<std::uint64_t> out;
    std::vector<const scene::Entity*> instances;  // around the object, the outermost first
    const auto take = [&](const auto& self, const scene::Entity& e) -> void {
        std::uint64_t id = e.stable;
        for (auto it = instances.rbegin(); it != instances.rend(); ++it) id = scene::instance_stable_id((*it)->stable, id);
        out.push_back(id);
        if (e.prefab == nullptr || std::ranges::any_of(instances, [&](const scene::Entity* i) { return i->prefab->path == e.prefab->path; })) return;
        const scene::Document* const prefab = load(e.prefab->path);
        if (prefab == nullptr) return;
        instances.push_back(&e);
        for (const scene::LocalId part : prefab->all()) self(self, *prefab->find(part));
        instances.pop_back();
    };
    const auto walk = [&](const auto& self, scene::LocalId id) -> void {
        const scene::Entity* const e = doc.find(id);
        if (e == nullptr) return;
        take(take, *e);
        for (const scene::LocalId child : e->children) self(self, child);
    };
    for (const scene::LocalId id : roots) walk(walk, id);
    return out;
}

namespace {
// The numbers of the deletes whose objects stand in their document now.
std::set<std::uint64_t> standing_deletes(Session& s) {
    std::set<std::uint64_t> out;
    for (const auto& d : state(s).deletes) {
        const OpenDocument* const in = s.document(d->document);
        if (in != nullptr && std::ranges::any_of(d->places, [&](const auto& at) { const scene::Entity* const e = in->doc->find(at.first); return e != nullptr && e->stable == at.second; })) out.insert(d->number);
    }
    return out;
}
}  // namespace

DeletesTurn::DeletesTurn(Session& s, bool redo) : s_(s), redo_(redo), standing_(standing_deletes(s)) {}
DeletesTurn::~DeletesTurn() {
    const std::set<std::uint64_t> now = standing_deletes(s_);
    LookState& st = state(s_);
    if (!redo_) { for (const std::uint64_t n : now) if (!standing_.contains(n)) st.undone.insert(n); return; }
    // made again it is as unsaved as at first
    for (const std::uint64_t n : standing_) if (!now.contains(n) && st.undone.erase(n) != 0) st.saved.erase(n);
}

void note_saved(Session& s, const OpenDocument& saved) {
    LookState& st = state(s);
    for (const auto& d : st.deletes) if (d->document == saved.name && d->opened == saved.opened && !st.undone.contains(d->number)) st.saved.insert(d->number);
}

DeleteStep& newest_delete(Session& s) { return state(s).newest; }
std::uint64_t deletes_noted(Session& s) { return state(s).noted; }
void stop_names_look(Session& s) {
    LookState& st = state(s);
    forget(st, st.project);
}

void note_deleted(Session& s, const std::string& document, const std::string& world, const std::map<scene::LocalId, TakenObject>& taken, const std::set<std::uint64_t>& gone) {
    if (s.project() == nullptr || gone.empty()) return;
    Deleted d;
    d.document = document;
    d.world = world;
    if (const OpenDocument* const in = s.document(document); in != nullptr) d.opened = in->opened;
    if (const scene::DocumentEntry* const entry = s.project()->document(document); entry != nullptr && entry->kind == "prefab") d.prefab = entry->path;
    for (const auto& [id, t] : taken) {
        if (!gone.contains(t.stable)) continue;
        d.names.emplace(t.stable, t.name);
        d.places.emplace_back(id, t.stable);
        for (const std::uint64_t part : t.inner) d.parts.emplace(part, t.stable);
    }
    if (d.names.empty()) return;
    // the delete emptied the rows already: what they give the sequence plays on nothing now
    const PrefabsNow prefabs(s);
    const scene::PrefabLoader& load = prefabs.load;
    for (const EmptiedName& n : s.emptied_names()) {
        const OpenDocument* const in = n.field.field.find(kDirector) != std::string::npos ? s.document(n.document) : nullptr;
        if (in == nullptr) continue;
        // an override holds the whole list, a component's field names its row
        const std::string rows = std::string(kDirector) + ".bindings.";
        const std::string place = n.field.field.starts_with(rows) ? n.field.field.substr(rows.size(), n.field.field.find('.', rows.size()) - rows.size()) : std::string();
        const std::size_t before = d.rows.size();
        rows_of(n.document, *in->doc, n.field.entity, load, [&](std::size_t row, std::string_view target) { return target.empty() && (place.empty() || place == std::to_string(row)); }, d.rows);
        std::uint64_t stable = 0;
        const auto by_local = scene::parse_stable_ref(n.field.target, stable) ? taken.end() : taken.find(scene::LocalId::parse(n.field.target));
        const auto part = d.parts.find(stable);
        const auto name = d.names.find(by_local != taken.end() ? by_local->second.stable : part != d.parts.end() ? part->second : stable);
        for (std::size_t i = before; i < d.rows.size() && name != d.names.end(); ++i) d.rows[i].object = name->second;
    }
    LookState& st = state(s);
    d.number = ++st.noted;
    // an object with its old id again after an undo; what replaced the id in another document stays noted
    for (const std::uint64_t id : gone) if (const auto it = st.renamed.find(id); it != st.renamed.end()) it->second.erase(world.empty() ? document : world);
    st.newest = DeleteStep{document, 0, 0, gone};
    st.unmarked = true;
    st.deletes.push_back(std::make_shared<const Deleted>(std::move(d)));
    // nothing else could name it
    const Deleted& last = *st.deletes.back();
    if (!last.rows.empty() || std::ranges::any_of(s.project()->documents(), [&](const scene::DocumentEntry& e) { return !last.loads_with(e.name); })) st.waiting.push_back(st.deletes.back());
}

void look_for_noted_names(Session& s) {
    if (LookState& st = state(s); std::exchange(st.unmarked, false)) mark_delete(s, st.newest);
    if (s.project() == nullptr || state(s).waiting.empty() || s.background_running(kDeleteLook)) return;
    const auto deleted = std::make_shared<const std::vector<std::shared_ptr<const Deleted>>>(std::exchange(state(s).waiting, {}));
    const auto at = std::make_shared<Snapshot>(snapshot(s, [&](const std::string& name) { return std::ranges::all_of(*deleted, [&](const auto& d) { return d->loads_with(name); }); }));
    at->deadline_ns = platform::monotonic_ns() + kLookSeconds * kSecondNs;
    const auto found = std::make_shared<std::vector<NamesFound>>(deleted->size());
    const auto look = [at, deleted, found] { look_for(*at, *deleted, *found); };
    const auto end = [at, deleted, found](Session& in) {
        if (in.project() == nullptr || in.project_folder() != at->project || at->stop->load(std::memory_order_acquire)) return;
        for (std::size_t i = 0; i < deleted->size(); ++i) {
            const Deleted& d = *(*deleted)[i];
            NamesFound& f = (*found)[i];
            // an undo since the delete brought the object back: its names are names again
            const OpenDocument* const doc = in.document(d.document);
            if (doc != nullptr && std::ranges::any_of(doc->doc->all(), [&](scene::LocalId id) { return d.names.contains(doc->doc->find(id)->stable); })) f = NamesFound{};
            say_elsewhere(in, d, f);
            LookState& st = state(in);
            st.found[d.number] = std::make_shared<const NamesFound>(std::move(f));
            constexpr std::size_t kKept = 256;  // for callers that still wait
            if (st.found.size() > kKept) st.found.erase(st.found.begin());
        }
        look_for_noted_names(in);
    };
    if (!s.frame_loop) { look(); end(s); return; }
    std::string error;
    if (s.start_background(kDeleteLook, {}, look, end, error)) return;
    for (NamesFound& f : *found) f.stopped = error;
    end(s);
}

CommandResult with_names_elsewhere(Session& s, CommandResult r, std::uint64_t before) {
    const std::uint64_t last = deletes_noted(s);
    if (!r.ok || last == before) return r;
    look_for_noted_names(s);
    if (r.value.type() != Type::Object) r.value = Value(Object{});
    struct Asked { std::string project; std::uint64_t first, last; std::int64_t until_ns; };
    const Asked asked{s.project_folder(), before + 1, last, platform::monotonic_ns() + kAnswerSeconds * kSecondNs};
    const auto fill = [asked](Session& in, CommandResult& out, bool wait) {
        std::vector<std::shared_ptr<const NamesFound>> all;
        bool finished = true;
        if (in.project_folder() == asked.project) for (std::uint64_t n = asked.first; n <= asked.last; ++n) {
            LookState& st = state(in);
            if (const auto it = st.found.find(n); it != st.found.end()) all.push_back(it->second);
            else if (in.background_running(kDeleteLook) || !st.waiting.empty()) finished = false;
        }
        if (!finished && wait) return false;
        put_elsewhere(out, all, finished);
        return true;
    };
    if (fill(s, r, true)) return r;
    CommandResult later = r;
    put_elsewhere(r, {}, false);
    r.made = true;
    r.later = [asked, fill, later = std::move(later)](Session& in, CommandResult& out) {
        CommandResult now = later;
        if (!fill(in, now, platform::monotonic_ns() < asked.until_ns)) return false;
        out = std::move(now);
        return true;
    };
    return r;
}

CommandResult empty_dead_names_command(Session& s, const CommandArgs& a) {
    const OpenDocument* const active = s.active();
    if (active == nullptr) return CommandResult::fail("no scene open");
    const bool dry = a.flag("dry_run");
    if (const std::shared_ptr<ProjectLook> look = std::exchange(state(s).ready, nullptr)) {
        if (look->document != active->name) return CommandResult::fail("another scene is open since the look began, no field was emptied");
        if (look->listed) return write_dead(s, *look);
        if (std::optional<CommandResult> ended = list_dead(s, *look, dry)) return std::move(*ended);
        look->listed = true;
        return beside(s, look, a.params, [look] { look_again(*look); });
    }
    const auto look = std::make_shared<ProjectLook>();
    look->document = look->here.document = active->name;
    look->here.world = s.world_of(active->name);
    look->at = snapshot(s, [](const std::string&) { return false; });
    look->at.threads = 8;
    look->revisions = unsaved_revisions(s);
    for (const auto& d : state(s).deletes) if (counts(s, *d)) look->deletes.push_back(d);
    look->renamed = state(s).renamed;
    look->own_copies = std::string(kCopies) + "/" + s.recovery_name();
    if (s.frame_loop) return beside(s, look, a.params, [look] { look_for_all(*look); });
    look_for_all(*look);
    if (std::optional<CommandResult> ended = list_dead(s, *look, dry)) return std::move(*ended);
    look_again(*look);
    return write_dead(s, *look);
}

OpenDocument* NamesStep::open(const std::string& name) {
    if (OpenDocument* d = s_.document(name)) return d;
    std::string error;
    OpenDocument* const d = s_.load_scene(name, false, error);
    if (d == nullptr) s_.log(core::Severity::Warning, "editor", name + " was closed since this step and does not open, so its part of it stays as the file has it: " + error);
    return d;
}

void NamesStep::change(OpenDocument& d, scene::Command all) {
    if (all.batch.empty()) return;
    if (const scene::Result r = scene::apply(*d.doc, all); !r.ok) { s_.log(core::Severity::Warning, "editor", d.name + " keeps its fields as they are: " + r.reason); return; }
    s_.mark_unsaved(d);
    ++d.revision;
    s_.touch("edit");
    if (!d.doc->is_prefab()) return;
    const scene::DocumentEntry* const entry = s_.project() != nullptr ? s_.project()->document(d.name) : nullptr;
    s_.touch_prefabs(entry != nullptr ? std::string_view(entry->path) : std::string_view{});
}

namespace {
// The list the field is an entry of, as "<component>.<list>"; empty for a field of none.
std::string list_with(const scene::NamedField& f) {
    const std::string_view all = f.field;
    for (std::size_t dot = all.find('.'); dot != std::string_view::npos; dot = all.find('.', dot + 1)) {
        const std::string_view part = all.substr(dot + 1, std::min(all.find('.', dot + 1), all.size()) - dot - 1);
        if (!part.empty() && part.find_first_not_of("0123456789") == std::string_view::npos) return std::string(all.substr(0, dot));
    }
    return {};
}
// The value at "<component>.<field>" of the object, or of the scene's settings.
const Value* value_in(const scene::Document& doc, scene::LocalId id, std::string_view path) {
    const scene::Entity* const e = doc.find(id);
    if (id.valid() && e == nullptr) return nullptr;
    const auto& all = e != nullptr ? e->components : doc.singletons();
    const auto it = all.find(std::string(path.substr(0, path.find('.'))));
    const Value* v = it != all.end() ? &it->second : nullptr;
    for (std::size_t dot = path.find('.'); v != nullptr && dot != std::string_view::npos; dot = path.find('.', dot + 1))
        v = v->type() == Type::Object ? v->find(path.substr(dot + 1, std::min(path.find('.', dot + 1), path.size()) - dot - 1)) : nullptr;
    return v;
}
// What a NamesStep keeps whole of a field: the override it is in, or the Joint that goes; empty for a component's own field.
std::string whole_of(const scene::NamedField& f) { return f.component_goes ? f.field.substr(0, f.field.find('.')) : f.field.find('/') != std::string::npos ? f.field : std::string(); }
const Value* value_at(const scene::Document& doc, scene::LocalId id, const std::string& key) {
    const scene::Entity* const e = doc.find(id);
    if (e == nullptr) return nullptr;
    if (const auto it = e->components.find(key); it != e->components.end()) return &it->second;
    if (e->prefab != nullptr) for (const scene::Override& o : e->prefab->overrides) if (o.path == key) return &o.value;
    return nullptr;
}
}  // namespace

bool NamesStep::redo(std::string&) {
    for (Part& p : parts_) {
        OpenDocument* const d = open(p.document);
        if (d == nullptr) continue;
        std::set<std::pair<scene::LocalId, std::string>> names;
        for (const scene::NamedField& f : p.fields) names.emplace(f.entity, f.target);
        std::vector<scene::Command> commands;
        p.fields = scene::empty_names(*d->doc, [&](const scene::Entity* holder, std::string_view target) { return names.contains({holder != nullptr ? holder->id : scene::LocalId{}, std::string(target)}); }, commands);
        p.whole.clear();
        for (const scene::NamedField& f : p.fields) if (const std::string key = whole_of(f); !key.empty()) if (const Value* const v = value_at(*d->doc, f.entity, key)) p.whole.try_emplace({f.entity, key}, Part::Whole{*v, {}});
        change(*d, scene::cmd_batch(std::move(commands)));
        for (auto& [at, w] : p.whole) if (const Value* const v = value_at(*d->doc, at.first, at.second)) w.after = *v;
        p.lists.clear();
        for (const scene::NamedField& f : p.fields) if (const std::string list = list_with(f); whole_of(f).empty() && !list.empty()) if (const Value* const v = value_in(*d->doc, f.entity, list)) p.lists.try_emplace({f.entity, list}, *v);
    }
    return true;
}

bool NamesStep::undo(std::string&) {
    for (auto p = parts_.rbegin(); p != parts_.rend(); ++p) {
        OpenDocument* const d = open(p->document);
        if (d == nullptr) continue;
        std::vector<scene::Command> commands;
        std::vector<scene::NamedField> plain;
        // a field of a list has its place in it: that is only sure while the list is as this step left it
        const auto stands = [&](const scene::NamedField& f) {
            const std::string list = list_with(f);
            const auto then = p->lists.find({f.entity, list});
            const Value* const now = list.empty() ? nullptr : value_in(*d->doc, f.entity, list);
            return list.empty() || (now != nullptr && then != p->lists.end() && core::json::write_line(*now) == core::json::write_line(then->second));
        };
        for (const scene::NamedField& f : p->fields) if (whole_of(f).empty() && stands(f)) plain.push_back(f);
        std::size_t back = scene::fill_names(*d->doc, plain, commands);
        for (const auto& [at, w] : p->whole) {
            const scene::Entity* const e = d->doc->find(at.first);
            const Value* const now = value_at(*d->doc, at.first, at.second);
            if (e == nullptr || (now == nullptr) != w.after.is_null() || (now != nullptr && core::json::write_line(*now) != core::json::write_line(w.after))) continue;
            scene::Command c = w.after.is_null() ? scene::cmd_set_component(at.first, at.second, w.before) : scene::cmd_put_override(at.first, at.second, w.before);
            c.as_is = true;
            commands.push_back(std::move(c));
            back += static_cast<std::size_t>(std::ranges::count_if(p->fields, [&](const scene::NamedField& f) { return f.entity == at.first && whole_of(f) == at.second; }));
        }
        change(*d, scene::cmd_batch(std::move(commands)));
        if (back < p->fields.size()) s_.log(core::Severity::Warning, "editor", counted(p->fields.size() - back, "field", "fields") + " of " + p->document + " changed since and " + (p->fields.size() - back == 1 ? "keeps" : "keep") + " what is there now");
    }
    return true;
}

std::size_t NamesStep::emptied() const noexcept {
    std::size_t all = 0;
    for (const Part& p : parts_) all += p.fields.size();
    return all;
}

std::size_t NamesStep::bytes() const noexcept {
    std::size_t all = 0;
    for (const Part& p : parts_) {
        all += p.document.size();
        for (const scene::NamedField& f : p.fields) all += sizeof f + f.name.size() + f.field.size() + f.target.size();
        for (const auto& [at, w] : p.whole) all += at.second.size() + core::json::write_line(w.before).size() + core::json::write_line(w.after).size();
        for (const auto& [at, list] : p.lists) all += at.second.size() + core::json::write_line(list).size();
    }
    return all;
}

}  // namespace jage::editor
