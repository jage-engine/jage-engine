// The sorted assets behind the Project window and the pickers, and the window's kept view (manual 14, "Project window").
#include "jage/editor/asset_index.hpp"

#include <algorithm>
#include <numeric>
#include <utility>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/natural.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kSortNames[] = {"name", "type", "date", "size"};

std::string type_of(const assets::AssetRecord& r, std::string_view name) {
    if (name.ends_with(".json")) {
        const std::string_view stem = name.substr(0, name.size() - 5);
        if (const std::size_t dot = stem.rfind('.'); dot != std::string_view::npos && dot > 0 && dot + 1 < stem.size()) return std::string(stem.substr(dot + 1));
        return "json";
    }
    if (name.ends_with(".xml")) return "markup";
    if (name.ends_with(".uss")) return "stylesheet";
    return std::string(assets::kind_name(r.kind));
}

struct IndexState : CommandState {
    AssetIndex index;
    std::uint64_t project = 0, assets = 0, database = 0, folders = 0;
    std::uint64_t building = 0, builds = 0;  // the project revision a job builds the next one for
    bool built = false;
};
IndexState& index_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("assets.index");
    if (slot == nullptr) slot = std::make_unique<IndexState>();
    return static_cast<IndexState&>(*slot);
}
bool current(const IndexState& st, const Session& s, const assets::Database& db) {
    return st.built && st.project == s.project_revision() && (!s.files_running().empty() || (st.assets == s.assets_revision() && st.database == db.revision() && st.folders == db.folders_revision()));
}
}  // namespace

std::string_view asset_sort_name(AssetSort sort) noexcept { return kSortNames[static_cast<std::size_t>(sort)]; }
bool parse_asset_sort(std::string_view text, AssetSort& out) noexcept {
    for (std::size_t i = 0; i < std::size(kSortNames); ++i) if (kSortNames[i] == text) { out = static_cast<AssetSort>(i); return true; }
    return false;
}

void AssetIndex::clear() {
    items_.clear();
    folders_.clear();
    clashes_.clear();
    folder_at_.clear();
    item_at_.clear();
}

std::uint32_t AssetIndex::add_folder(std::string_view path) {
    if (const auto it = folder_at_.find(path); it != folder_at_.end()) return it->second;
    const std::size_t slash = path.rfind('/');
    const std::uint32_t parent = path.empty() ? 0 : add_folder(slash == std::string_view::npos ? std::string_view() : path.substr(0, slash));
    const auto at = static_cast<std::uint32_t>(folders_.size());
    AssetFolder f;
    f.path = std::string(path);
    f.name = path.empty() ? std::string("Assets") : std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
    f.name_key = text::natural_key(f.name);
    f.parent = parent;
    f.depth = path.empty() ? 0 : folders_[parent].depth + 1;
    folders_.push_back(std::move(f));
    if (at != 0) folders_[parent].folders.push_back(at);
    folder_at_.emplace(std::string(path), at);
    return at;
}

void AssetIndex::rebuild(const assets::Database::Contents& of) {
    JAGE_PROFILE_ZONE("editor.asset-index", "editor");
    clear();
    ++rebuilds_;
    (void)add_folder({});
    for (const std::string& f : *of.folders) (void)add_folder(f);
    items_.reserve(of.records.size());
    item_at_.reserve(of.records.size());
    for (const std::shared_ptr<const assets::AssetRecord>& record : of.records) {
        const assets::AssetRecord& r = *record;
        AssetItem i;
        const std::size_t slash = r.path.rfind('/');
        i.path = r.path;
        i.name = slash == std::string::npos ? r.path : r.path.substr(slash + 1);
        i.type = type_of(r, i.name);
        i.name_key = text::natural_key(i.name);
        i.fold = text::fold_for_search(r.path);
        i.fold_name = static_cast<std::uint32_t>(i.fold.rfind('/') + 1);
        i.folder = add_folder(slash == std::string::npos ? std::string_view() : std::string_view(r.path).substr(0, slash));
        i.id = r.id;
        i.kind = r.kind;
        i.size = r.size;
        i.modified_ns = r.modified_ns;
        i.imported = r.imported;
        i.in_flight = r.in_flight;
        i.error = r.error;
        if (const assets::ToolFile tool = of.tools != nullptr ? assets::tool_file_of(*of.tools, r.path) : assets::ToolFile{}) {
            i.type = tool.kind->name;
            i.module = tool.package->name;
            i.module_held = tool.package->held;
        }
        const auto at = static_cast<std::uint32_t>(items_.size());
        folders_[i.folder].assets.push_back(at);
        item_at_.emplace(i.path, at);
        items_.push_back(std::move(i));
    }
    if (of.manifest != nullptr) clashes_ = of.manifest->clashes();
    std::erase_if(clashes_, [&](const assets::IdClash& c) { return c.first == c.second || !item_at_.contains(c.first) || !item_at_.contains(c.second); });
    for (const assets::IdClash& c : clashes_)
        for (const auto& [path, other] : {std::pair(&c.first, &c.second), std::pair(&c.second, &c.first)})
            if (std::vector<std::string>& same = items_[item_at_.find(*path)->second].same_id; std::find(same.begin(), same.end(), *other) == same.end()) same.push_back(*other);
    for (AssetFolder& f : folders_) {
        std::sort(f.folders.begin(), f.folders.end(), [&](std::uint32_t a, std::uint32_t b) { return folders_[a].name_key < folders_[b].name_key; });
        sort(f.assets, AssetSort::Name, false);
    }
}

std::uint32_t AssetIndex::folder(std::string_view path) const { const auto it = folder_at_.find(path); return it == folder_at_.end() ? kNone : it->second; }
std::uint32_t AssetIndex::item(std::string_view path) const { const auto it = item_at_.find(path); return it == item_at_.end() ? kNone : it->second; }
std::uint32_t AssetIndex::nearest_folder(std::string_view path) const {
    while (!path.empty()) {
        if (const std::uint32_t f = folder(path); f != kNone) return f;
        const std::size_t slash = path.rfind('/');
        path = slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
    }
    return 0;
}

bool AssetIndex::before(const AssetItem& a, const AssetItem& b, AssetSort by) const {
    switch (by) {
        case AssetSort::Type: if (a.type != b.type) return a.type < b.type; break;
        case AssetSort::Date: if (a.modified_ns != b.modified_ns) return a.modified_ns < b.modified_ns; break;
        case AssetSort::Size: if (a.size != b.size) return a.size < b.size; break;
        case AssetSort::Name: break;
    }
    if (const int c = a.name_key.compare(b.name_key); c != 0) return c < 0;
    return a.path < b.path;
}

void AssetIndex::sort(std::vector<std::uint32_t>& items, AssetSort by, bool descending) const {
    std::sort(items.begin(), items.end(), [&](std::uint32_t a, std::uint32_t b) { return descending ? before(items_[b], items_[a], by) : before(items_[a], items_[b], by); });
}

std::vector<std::uint32_t> AssetIndex::search(std::string_view query, std::string_view kind, AssetSort by, bool descending) const {
    std::vector<std::string> words, types;
    for (std::size_t start = 0; start < query.size();) {
        std::size_t end = query.find(' ', start);
        if (end == std::string_view::npos) end = query.size();
        std::string word = text::fold_for_search(query.substr(start, end - start));
        if (word.starts_with("t:")) { if (word.size() > 2) types.push_back(word.substr(2)); }
        else if (!word.empty()) words.push_back(std::move(word));
        start = end + 1;
    }
    // a word with * or ? is a pattern: of the whole name, or of the whole path when it holds a slash
    const auto pattern = [](std::string_view w) { return w.find_first_of("*?") != std::string_view::npos; };
    const auto in_name = [&](std::string_view w, std::string_view name) { return pattern(w) ? w.find('/') == std::string_view::npos && assets::ignore_matches(w, name) : name.find(w) != std::string_view::npos; };
    const auto in_path = [&](std::string_view w, std::string_view path) { return pattern(w) ? assets::ignore_matches(w, path) : path.find(w) != std::string_view::npos; };
    // 0 the name starts with the first word or matches it as a pattern, 1 every word in the name, 2 some only in the path
    std::vector<std::uint32_t> ranked[3];
    for (std::uint32_t i = 0; i < items_.size(); ++i) {
        const AssetItem& it = items_[i];
        const std::string_view kind_text = assets::kind_name(it.kind);
        if (!kind.empty() && kind_text != kind) continue;
        if (!types.empty() && std::none_of(types.begin(), types.end(), [&](const std::string& t) { return (it.module.empty() ? it.type.starts_with(t) : text::fold_for_search(it.type).starts_with(t)) || kind_text.starts_with(t); })) continue;
        const std::string_view path = it.fold, name = path.substr(it.fold_name);
        std::size_t rank = words.empty() || (pattern(words.front()) ? in_name(words.front(), name) : name.starts_with(words.front())) ? 0 : 1;
        bool found = true;
        for (const std::string& w : words) {
            if (in_name(w, name)) continue;
            if (!in_path(w, path)) { found = false; break; }
            rank = 2;
        }
        if (found) ranked[rank].push_back(i);
    }
    std::vector<std::uint32_t> out;
    for (std::vector<std::uint32_t>& r : ranked) { sort(r, by, descending); out.insert(out.end(), r.begin(), r.end()); }
    return out;
}

const AssetIndex& asset_index(Session& s JAGE_LIFETIMEBOUND) {
    IndexState& st = index_state(s);
    assets::Database* db = s.assets();
    if (db == nullptr) { st.index.clear(); st.built = false; return st.index; }
    if (current(st, s, *db)) return st.index;
    const auto hold = s.asset_lock();
    if (!st.built || st.project != s.project_revision() || st.assets != s.assets_revision() || st.database != db->revision() || st.folders != db->folders_revision()) {
        st.index.rebuild(*db);
        st.built = true;
        st.project = s.project_revision();
        st.assets = s.assets_revision();
        st.database = db->revision();
        st.folders = db->folders_revision();
    }
    return st.index;
}

// The one it held goes into `built`: a large one is freed where its caller wants.
void AssetIndex::take(AssetIndex&& built) {
    const std::uint64_t next = rebuilds_ + 1;
    std::swap(*this, built);
    rebuilds_ = next;
}

const AssetIndex& asset_index_shown(Session& s JAGE_LIFETIMEBOUND) {
    IndexState& st = index_state(s);
    assets::Database* db = s.assets();
    if (db == nullptr || !s.in_window() || !jobs::started() || !st.built || st.project != s.project_revision()) return asset_index(s);
    if (st.building == st.project || current(st, s, *db)) return st.index;
    struct Next { AssetIndex index; assets::Database::Contents of; std::uint64_t project = 0, assets = 0; };
    const auto next = std::make_shared<Next>();
    next->of = db->contents();
    next->project = s.project_revision();
    next->assets = s.assets_revision();
    const auto build = [next] { next->index.rebuild(next->of); next->of.records.clear(); };
    const auto take = [next](Session& to) {
        IndexState& now = index_state(to);
        if (now.building == next->project) now.building = 0;
        if (to.assets() != nullptr && now.project == next->project && to.project_revision() == next->project) {
            now.index.take(std::move(next->index));
            now.assets = next->assets;
            now.database = next->of.revision;
            now.folders = next->of.folders_revision;
            to.touch("asset-index");
        }
        jobs::run(jobs::JobDesc{"free-asset-index", "editor", [old = next]() mutable { old.reset(); }});
    };
    std::string error;
    if (!s.start_background("asset-index-view-" + std::to_string(++st.builds), {}, build, take, error, Session::JobPanels::Leave)) return asset_index(s);
    st.building = st.project;
    return st.index;
}

void adopt_asset_index(Session& s, AssetIndex&& built, std::uint64_t database, std::uint64_t folders) {
    assets::Database* db = s.assets();
    if (db == nullptr) return;
    IndexState& st = index_state(s);
    const auto hold = s.asset_lock();
    if (db->revision() != database || db->folders_revision() != folders) return;
    st.index.take(std::move(built));
    st.built = true;
    st.project = s.project_revision();
    st.assets = s.assets_revision();
    st.database = database;
    st.folders = folders;
}

bool AssetView::open(std::string_view path) const { return path.empty() || std::find(unfolded.begin(), unfolded.end(), path) != unfolded.end(); }
void AssetView::set_open(std::string_view path, bool on) {
    const auto it = std::find(unfolded.begin(), unfolded.end(), path);
    if (on && it == unfolded.end() && !path.empty()) unfolded.emplace_back(path);
    else if (!on && it != unfolded.end()) unfolded.erase(it);
}
void AssetView::reveal(std::string_view path) {
    for (std::size_t slash = path.rfind('/'); slash != std::string_view::npos; slash = path.rfind('/')) {
        path = path.substr(0, slash);
        set_open(path, true);
    }
}

AssetView asset_view(const Session& s) {
    AssetView v;
    const Value& o = s.project_window;
    if (o.type() != Type::Object) return v;
    if (const Value* x = o.find("folder"); x != nullptr && x->type() == Type::String) v.folder = x->as_string();
    if (const Value* x = o.find("unfolded"); x != nullptr && x->type() == Type::Array)
        for (const Value& f : x->as_array()) if (f.type() == Type::String) v.set_open(f.as_string(), true);
    if (const Value* x = o.find("sort"); x != nullptr && x->type() == Type::String) (void)parse_asset_sort(x->as_string(), v.sort);
    if (const Value* x = o.find("descending"); x != nullptr && x->type() == Type::Bool) v.descending = x->as_bool();
    if (const Value* x = o.find("thumbnails"); x != nullptr && x->type() == Type::Bool) v.thumbnails = x->as_bool();
    if (const Value* x = o.find("thumb"); x != nullptr && x->is_number()) v.thumb = std::clamp(static_cast<float>(x->as_double()), kThumbSmallest, kThumbLargest);
    if (const Value* x = o.find("tree_width"); x != nullptr && x->is_number()) v.tree_width = std::clamp(static_cast<float>(x->as_double()), kTreeNarrowest, kTreeWidest);
    return v;
}

namespace {
Value view_json(const AssetView& v) {
    Array unfolded;
    for (const std::string& f : v.unfolded) unfolded.emplace_back(f);
    return Value(Object{{"folder", Value(v.folder)}, {"unfolded", Value(std::move(unfolded))}, {"sort", Value(std::string(asset_sort_name(v.sort)))}, {"descending", Value(v.descending)},
                        {"thumbnails", Value(v.thumbnails)}, {"thumb", Value(static_cast<double>(v.thumb))}, {"tree_width", Value(static_cast<double>(v.tree_width))}});
}
}  // namespace

void store_asset_view(Session& s, const AssetView& view, bool save) {
    s.project_window = view_json(view);
    std::string error;
    if (save && s.has_project() && !s.save_preferences(error)) s.log(core::Severity::Warning, "editor", error);
}

namespace {
constexpr CommandParam kView[] = {
    {"folder", "string", "the folder to show, relative to assets/ ('' the assets folder, '*' every asset, '#scripts' C# scripts, '#prefabs' prefabs)", false},
    {"unfold", "string", "a folder the tree opens", false},
    {"fold", "string", "a folder the tree closes", false},
    {"sort", "string", "name, type, date or size", false},
    {"descending", "bool", "the sort runs downwards", false},
    {"thumbnails", "bool", "pictures instead of rows", false},
    {"thumb", "number", "a picture's size in points, 48 to 192", false},
    {"tree_width", "number", "the folder tree's width in points, 80 to 800", false}};
// A session without frames has no pass that lists a project nobody scanned before.
void list_unscanned(Session& s) {
    if (s.frame_loop || s.assets() == nullptr || !s.assets()->records().empty()) return;
    const auto hold = s.asset_lock();
    const bool started = jobs::started();
    if (!started) jobs::start();
    s.assets()->scan();
    if (!s.assets()->save()) s.log(core::Severity::Warning, "assets", "cannot write the asset manifest");
    if (!started) jobs::stop();
}

CommandResult asset_view_set(Session& s, const CommandArgs& a) {
    list_unscanned(s);
    AssetView v = asset_view(s);
    const AssetIndex& index = asset_index(s);
    if (a.get("folder") != nullptr) {
        const std::string folder = a.str("folder");
        if (folder != "*" && folder != "#scripts" && folder != "#prefabs" && index.folder(folder) == AssetIndex::kNone) return CommandResult::fail("no folder " + folder + " below assets/");
        v.folder = folder;
        v.reveal(folder);
    }
    for (const char* key : {"unfold", "fold"}) {
        const std::string folder = a.str(key);
        if (folder.empty()) continue;
        if (index.folder(folder) == AssetIndex::kNone) return CommandResult::fail("no folder " + folder + " below assets/");
        v.set_open(folder, std::string_view(key) == "unfold");
    }
    if (a.get("sort") != nullptr && !parse_asset_sort(a.str("sort"), v.sort)) return CommandResult::fail("sort is name, type, date or size");
    v.descending = a.flag("descending", v.descending);
    v.thumbnails = a.flag("thumbnails", v.thumbnails);
    v.thumb = std::clamp(static_cast<float>(a.num("thumb", static_cast<double>(v.thumb))), kThumbSmallest, kThumbLargest);
    v.tree_width = std::clamp(static_cast<float>(a.num("tree_width", static_cast<double>(v.tree_width))), kTreeNarrowest, kTreeWidest);
    if (a.params.type() == Type::Object && !a.params.as_object().empty()) {
        store_asset_view(s, v);
        s.touch("project-window");
    }
    return CommandResult::success(view_json(v));
}

constexpr CommandParam kList[] = {
    {"folder", "string", "the folder to list, relative to assets/ (default: the assets folder)", false},
    {"query", "string", "search instead: words that all occur in the path, without case or accents; a word with * or ? is a pattern of the whole name (*.png), or of the whole path when it holds a slash (props/*table*); t:material keeps one type; names before paths", false},
    {"sort", "string", "name (default), type, date or size", false},
    {"descending", "bool", "the sort runs downwards", false}};
CommandResult asset_list(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    list_unscanned(s);
    AssetSort sort = AssetSort::Name;
    if (a.get("sort") != nullptr && !parse_asset_sort(a.str("sort"), sort)) return CommandResult::fail("sort is name, type, date or size");
    const AssetIndex& index = asset_index(s);
    const std::string query = a.str("query");
    std::vector<std::uint32_t> items;
    Array folders, list;
    if (!query.empty()) items = index.search(query, {}, sort, a.flag("descending"));
    else {
        const std::uint32_t at = index.folder(a.str("folder"));
        if (at == AssetIndex::kNone) return CommandResult::fail("no folder " + a.str("folder") + " below assets/");
        items = index.folders()[at].assets;
        index.sort(items, sort, a.flag("descending"));
        for (const std::uint32_t f : index.folders()[at].folders) folders.emplace_back(index.folders()[f].path);
    }
    for (const std::uint32_t i : items) {
        const AssetItem& it = index.items()[i];
        Object row{{"path", Value(it.path)}, {"id", Value(it.id.str())}, {"type", Value(it.type)}, {"size", Value(static_cast<std::int64_t>(it.size))}, {"modified_ns", Value(it.modified_ns)}};
        if (!it.same_id.empty()) row.emplace_back("same_id", Value(Array(it.same_id.begin(), it.same_id.end())));
        if (!it.module.empty()) { row.emplace_back("module", Value(it.module)); row.emplace_back("module_held", Value(it.module_held)); }
        list.emplace_back(std::move(row));
    }
    return CommandResult::success(Value(Object{{"folders", Value(std::move(folders))}, {"assets", Value(std::move(list))}}));
}

JAGE_EDITOR_COMMAND("asset.view", "Project Window View", "Asset", "", "sets how the Project window shows the assets (folder, folded folders, sort, pictures), kept per project, and answers it; without parameters it only answers", kView, &asset_view_set, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.list", "List Assets", "Asset", "", "lists a folder's folders and assets, or a search over all assets, in the Project window's order", kList, &asset_list, true, false, false, None);
}  // namespace

std::vector<std::string> assets_ending(Session& s, std::string_view ending, std::string_view below, bool packages) {
    std::vector<std::string> out;
    const assets::Database* const db = s.assets();
    const auto wanted = [&](std::string_view path) { return path.size() > ending.size() && path.ends_with(ending) && (below.empty() || (path.size() > below.size() && path.starts_with(below) && path[below.size()] == '/')); };
    const bool held = db != nullptr && s.saves_beside();
    if (held || (db != nullptr && packages)) {
        const auto manifest = db->manifest_snapshot();
        for (const assets::ManifestEntry& e : manifest->entries()) {
            if (!wanted(e.path)) continue;
            if (db->package_asset(e.path) ? packages : held && db->find_path(e.path) != nullptr) out.emplace_back(e.path);
        }
    }
    if (!held && s.has_project()) {
        const std::string root = db != nullptr ? std::string(db->assets_dir()) : platform::join(s.project_folder(), "assets");
        std::vector<std::string> folders{std::string(below)};
        while (!folders.empty()) {
            const std::string at = std::move(folders.back());
            folders.pop_back();
            std::vector<platform::FileInfo> entries;
            if (!platform::list_directory(at.empty() ? root : platform::join(root, at), entries)) continue;
            for (const platform::FileInfo& e : entries) {
                std::string path = at.empty() ? e.name : at + "/" + e.name, full, refused;
                if (db != nullptr && db->resolved_root() != nullptr && !assets::project_file(*db->resolved_root(), path, full, refused)) continue;
                if (e.directory) { if (!e.link) folders.push_back(std::move(path)); }
                else if (wanted(path)) out.push_back(std::move(path));
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::string> asset_files_ending(Session& s, std::string_view ending) {
    std::vector<std::string> out = assets_ending(s, ending);
    std::erase_if(out, [&](std::string& path) {
        std::string full, error;
        if (!assets_path(s, "path", path, full, error)) return true;
        path = std::move(full);
        return false;
    });
    return out;
}

}  // namespace jage::editor
