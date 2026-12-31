#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "standing.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

namespace {
std::atomic<bool> recording{false};
std::mutex load_mutex;
std::set<std::string, std::less<>> named_loads;
}  // namespace

void begin_load_recording() {
    const std::lock_guard lock(load_mutex);
    named_loads.clear();
    recording.store(true);
}

bool recording_loads() noexcept { return recording.load(std::memory_order_relaxed); }

void record_load(std::string_view path) {
    if (!recording_loads()) return;
    const std::lock_guard lock(load_mutex);
    if (recording_loads() && !named_loads.contains(path)) named_loads.emplace(path);
}

std::vector<std::string> end_load_recording() {
    const std::lock_guard lock(load_mutex);
    recording.store(false);
    std::vector<std::string> paths(named_loads.begin(), named_loads.end());
    named_loads.clear();
    return paths;
}

std::string AssetId::str() const {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(value));
    return buf;
}
AssetId AssetId::parse(std::string_view s) noexcept {
    if (s.size() != 16) return {};
    std::uint64_t v = 0;
    for (const char c : s) {
        v <<= 4;
        if (c >= '0' && c <= '9') v |= static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint64_t>(c - 'A' + 10);
        else return {};
    }
    return AssetId{v};
}
AssetId AssetId::random() noexcept {
    static thread_local std::mt19937_64 rng{static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^ std::random_device{}()};
    std::uint64_t v = 0;
    while (v == 0 || core::is_script_local_id(v)) v = rng();
    return AssetId{v};
}
AssetId AssetId::sub(AssetId parent, std::string_view name) noexcept {
    std::uint64_t h = core::hash_combine(core::fnv1a64(parent.str()), core::fnv1a64(name));
    while (h == 0 || core::is_script_local_id(h)) h = core::hash_combine(h, 0x9e3779b97f4a7c15ULL);
    return AssetId{h};
}

core::json::Value Manifest::to_json(const ManifestEntry& e) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("id", Value(e.id.str()));
    o.emplace_back("path", Value(e.path));
    if (!e.legacy_id.empty()) o.emplace_back("legacy_id", Value(e.legacy_id));
    if (!e.provenance.library.empty() || !e.provenance.entry.empty() || !e.provenance.revision.empty()) {
        core::json::Object p;
        p.emplace_back("library", Value(e.provenance.library));
        p.emplace_back("entry", Value(e.provenance.entry));
        p.emplace_back("revision", Value(e.provenance.revision));
        o.emplace_back("provenance", Value(std::move(p)));
    }
    o.emplace_back("licence", Value(e.licence));
    if (!e.settings.is_null()) o.emplace_back("settings", e.settings);
    if (!e.subassets.empty()) {
        core::json::Array subs;
        for (const SubAsset& s : e.subassets) { core::json::Object so; so.emplace_back("name", Value(s.name)); so.emplace_back("id", Value(s.id.str())); subs.emplace_back(std::move(so)); }
        o.emplace_back("subassets", Value(std::move(subs)));
    }
    if (!e.aliases.empty()) {
        core::json::Array as;
        for (const SubAssetAlias& a : e.aliases) { core::json::Object ao; ao.emplace_back("name", Value(a.name)); ao.emplace_back("id", Value(a.id.str())); ao.emplace_back("of", Value(a.of)); as.emplace_back(std::move(ao)); }
        o.emplace_back("aliases", Value(std::move(as)));
    }
    if (e.missing) o.emplace_back("missing", Value(true));
    return Value(std::move(o));
}

bool Manifest::from_json(const core::json::Value& v, ManifestEntry& e) {
    const core::json::Value* id = v.find("id");
    const core::json::Value* path = v.find("path");
    if (id == nullptr || path == nullptr) return false;
    e.id = AssetId::parse(id->as_string());
    if (!e.id.valid()) return false;
    e.path = path->as_string();
    if (const auto* l = v.find("legacy_id")) e.legacy_id = l->as_string();
    if (const auto* p = v.find("provenance")) {
        if (const auto* x = p->find("library")) e.provenance.library = x->as_string();
        if (const auto* x = p->find("entry")) e.provenance.entry = x->as_string();
        if (const auto* x = p->find("revision")) e.provenance.revision = x->as_string();
    }
    if (const auto* l = v.find("licence")) e.licence = l->as_string();
    if (const auto* s = v.find("settings")) e.settings = *s;
    if (const auto* subs = v.find("subassets")) {
        for (const core::json::Value& s : subs->as_array()) {
            const auto* n = s.find("name");
            const auto* i = s.find("id");
            // a name is one sub-asset: a list that repeats one keeps its first
            if (n != nullptr && i != nullptr && std::ranges::none_of(e.subassets, [&](const SubAsset& x) { return x.name == n->as_string(); })) e.subassets.push_back(SubAsset{n->as_string(), AssetId::parse(i->as_string())});
        }
    }
    if (const auto* as = v.find("aliases")) {
        for (const core::json::Value& a : as->as_array()) {
            const auto* n = a.find("name");
            const auto* i = a.find("id");
            const auto* of = a.find("of");
            if (n != nullptr && i != nullptr && of != nullptr) e.aliases.push_back(SubAssetAlias{n->as_string(), AssetId::parse(i->as_string()), of->as_string()});
        }
    }
    if (const auto* m = v.find("missing")) e.missing = m->as_bool();
    return true;
}

std::string resource_key(std::string_view path) {
    std::size_t pos = 0;
    while (pos < path.size()) {
        const std::size_t slash = path.find('/', pos);
        if (slash == std::string_view::npos) break;
        if (path.substr(pos, slash - pos) == "Resources") {
            std::string_view rest = path.substr(slash + 1);
            rest.remove_suffix(platform::extension(rest).size());
            return std::string(rest);
        }
        pos = slash + 1;
    }
    return {};
}

namespace {
void check_reserved_entry_ids(const ManifestEntry& e) {
    if (core::is_script_local_id(e.id.value))
        core::emit(core::Severity::Error, "assets", "manifest: asset " + e.path + " (" + e.id.str() + ") uses the reserved script-local id range (53464c...); reassign its id");
    for (const SubAsset& s : e.subassets)
        if (core::is_script_local_id(s.id.value))
            core::emit(core::Severity::Error, "assets", "manifest: sub-asset " + s.name + " of " + e.path + " (" + s.id.str() + ") uses the reserved script-local id range (53464c...); reassign its id");
    for (const SubAssetAlias& a : e.aliases)
        if (core::is_script_local_id(a.id.value))
            core::emit(core::Severity::Error, "assets", "manifest: alias " + a.name + " of " + e.path + " (" + a.id.str() + ") uses the reserved script-local id range (53464c...)");
}
bool read_manifest_file(std::string_view file, std::string& default_licence, std::vector<ManifestEntry>& entries, std::vector<core::json::Value>* raw, std::string* text_out = nullptr,
                        std::map<std::string, std::string, std::less<>>* omitted = nullptr) {
    std::string text;
    if (!platform::read_text(file, text)) return false;
    detail::count_list_read();
    if (text_out != nullptr) *text_out = text;
    core::json::Value root;
    core::json::ParseError err;
    if (!core::json::parse(text, root, err)) { core::emit(core::Severity::Error, "assets", "manifest: malformed JSON"); return false; }
    if (std::string newer; core::newer_format(root, "jage-asset-manifest", newer)) { core::emit(core::Severity::Error, "assets", std::string(file) + ": " + newer); return false; }
    if (const auto* l = root.find("default_licence")) default_licence = l->as_string();
    if (const auto* rows = root.find("omitted_shaders"); omitted && rows && rows->type() == core::json::Type::Object)
        for (const auto& [name, path] : rows->as_object()) if (path.type() == core::json::Type::String) omitted->emplace(name, path.as_string());
    if (const auto* es = root.find("entries")) {
        for (const core::json::Value& v : es->as_array()) {
            ManifestEntry e;
            if (Manifest::from_json(v, e)) { check_reserved_entry_ids(e); entries.push_back(std::move(e)); if (raw != nullptr) raw->push_back(v); }
        }
    }
    return true;
}
std::string write_manifest_text(std::string_view default_licence, const std::vector<ManifestEntry>& entries) {
    std::vector<const ManifestEntry*> sorted;
    for (const ManifestEntry& e : entries) sorted.push_back(&e);
    std::sort(sorted.begin(), sorted.end(), [](const ManifestEntry* a, const ManifestEntry* b) { return a->path < b->path || (a->path == b->path && a->id.value < b->id.value); });
    core::json::Object root;
    root.emplace_back("version", core::json::Value(1));
    root.emplace_back("default_licence", core::json::Value(std::string(default_licence)));
    core::json::Array arr;
    for (const ManifestEntry* e : sorted) arr.emplace_back(Manifest::to_json(*e));
    root.emplace_back("entries", core::json::Value(std::move(arr)));
    return core::json::write(core::json::Value(std::move(root))) + "\n";
}
// every id two assets share, in entry order
template <class Entries> std::vector<IdClash> id_clashes(const Entries& entries, bool first_only) {
    struct Owner { std::string_view path, part; };
    std::vector<IdClash> out;
    std::unordered_map<std::uint64_t, Owner> owners;
    const auto claim = [&](AssetId id, const Owner& owner) {
        const auto [it, fresh] = owners.emplace(id.value, owner);
        if (!fresh) out.push_back({id, std::string(it->second.path), std::string(owner.path), std::string(it->second.part), std::string(owner.part)});
        return first_only && !out.empty();
    };
    for (const ManifestEntry& e : entries) if (claim(e.id, Owner{e.path, {}})) return out;
    for (const ManifestEntry& e : entries) for (const SubAsset& sub : e.subassets) if (claim(sub.id, Owner{e.path, sub.name})) return out;
    return out;
}
template <class Entries> std::string first_clash(const Entries& entries) {
    const std::vector<IdClash> clashes = id_clashes(entries, true);
    return clashes.empty() ? std::string() : clashes.front().text();
}
constexpr const char* kSettle = "give one of the two a new id, New Id in the Project window or jage edit asset.new_id --project <folder> path=<file>";
std::shared_ptr<const std::vector<IdClash>> told_clashes(const auto& entries) {
    auto clashes = std::make_shared<const std::vector<IdClash>>(id_clashes(entries, false));
    for (const IdClash& c : *clashes) core::emit(core::Severity::Error, "assets", "manifest: " + c.text() + "; new assets are not kept until it is settled: " + kSettle);
    return clashes;
}
std::atomic<std::uint64_t> g_compared{0}, g_lists_read{0};

struct MountedManifest {
    std::mutex mutex;  // held over the read: a second reader waits for the first one's entries
    std::string file;
    std::weak_ptr<const platform::MountedTree> tree;
    std::weak_ptr<const Manifest> whole;
};

struct HeldLists {
    std::mutex mutex;
    std::size_t holds = 0;
    std::vector<std::shared_ptr<const void>> lists;
};
HeldLists& held_lists() {
    static auto* const held = new HeldLists();
    return *held;
}
}  // namespace

std::string IdClash::text() const {
    const auto owner = [](const std::string& path, const std::string& part) { return part.empty() ? path : path + " (" + part + ")"; };
    return id.str() + " is the id of " + owner(first, first_part) + " and of " + owner(second, second_part);
}

ListsHold::ListsHold() {
    HeldLists& h = held_lists();
    const std::lock_guard lock(h.mutex);
    ++h.holds;
}
ListsHold::~ListsHold() {
    std::vector<std::shared_ptr<const void>> let_go;  // freed after the lock
    HeldLists& h = held_lists();
    const std::lock_guard lock(h.mutex);
    if (--h.holds == 0) let_go.swap(h.lists);
}
void detail::keep_list(std::shared_ptr<const void> list) {
    HeldLists& h = held_lists();
    const std::lock_guard lock(h.mutex);
    if (h.holds != 0) h.lists.push_back(std::move(list));
}

void detail::count_list_read() noexcept { g_lists_read.fetch_add(1, std::memory_order_relaxed); }
std::uint64_t asset_lists_read() noexcept { return g_lists_read.load(std::memory_order_relaxed); }

std::string duplicate_manifest_id(const ManifestEntries& entries) { return first_clash(entries); }
std::uint64_t Manifest::entries_compared() noexcept { return g_compared.load(std::memory_order_relaxed); }

void Manifest::note_disk(std::string_view text) {
    platform::FileInfo fi;
    disk_state_ = platform::stat(file_, fi) ? std::to_string(fi.size) + ":" + std::to_string(fi.modified_ns) : std::string();
    disk_hash_ = core::file_hash(text);
}

bool Manifest::changed_on_disk() {
    if (file_.empty()) return false;
    platform::FileInfo fi;
    if (!platform::stat(file_, fi)) return false;  // a manifest that went: this process's entries stay until it saves
    const std::string state = std::to_string(fi.size) + ":" + std::to_string(fi.modified_ns);
    if (!disk_state_.empty() && state == disk_state_) return false;
    std::string text;
    if (!platform::read_text(file_, text)) return false;
    if (!disk_state_.empty() && core::file_hash(text) == disk_hash_) { disk_state_ = state; return false; }
    return true;
}

bool Manifest::same_as(const Manifest& copy) const noexcept {
    return loaded_ == copy.loaded_ && touched_ == copy.touched_ && removed_ == copy.removed_ && dirty_header_ == copy.dirty_header_ && default_licence_ == copy.default_licence_ && entries_.shares(copy.entries_);
}

bool Manifest::reload() {
    std::string disk_licence = default_licence_, text;
    std::vector<ManifestEntry> disk;
    std::vector<core::json::Value> disk_raw;
    if (!read_manifest_file(file_, disk_licence, disk, &disk_raw, &text)) return false;
    clashes_ = told_clashes(disk);
    std::vector<ManifestEntry> merged;
    merge_onto(disk, disk_raw, nullptr, merged);
    set_entries(std::move(merged));
    if (!dirty_header_) default_licence_ = disk_licence;
    Loaded loaded;
    loaded.values = std::move(disk_raw);
    for (const ManifestEntry& e : disk) loaded.ids.push_back(e.id);
    set_loaded(std::move(loaded));
    touched_.clear();
    note_disk(text);
    return true;
}

bool Manifest::load(std::string_view file) {
    const platform::detail::MountHit mount = platform::detail::mounted(file);
    if (!mount) return read(file);
    static auto* const kept = new MountedManifest();
    const std::lock_guard one(kept->mutex);
    std::shared_ptr<const Manifest> whole = kept->file == file && kept->tree.lock() == mount.tree ? kept->whole.lock() : nullptr;
    if (whole == nullptr) {
        auto fresh = std::make_shared<Manifest>();
        if (!fresh->read(file)) { *this = std::move(*fresh); return false; }
        whole = std::move(fresh);
        // a file that is not there may come with a later part of the tree
        if (!whole->disk_state_.empty()) {
            kept->file = std::string(file);
            kept->tree = mount.tree;
            kept->whole = whole;
            detail::keep_list(whole);
        }
    }
    *this = *whole;
    whole_ = std::move(whole);
    return true;
}

bool Manifest::read(std::string_view file) {
    whole_.reset();
    file_ = std::string(file);
    set_entries({});
    parts_ = 0;
    loaded_ = std::make_shared<const Loaded>();
    clashes_ = std::make_shared<const std::vector<IdClash>>();
    touched_.clear();
    removed_.clear();
    dirty_header_ = false;
    disk_state_.clear();
    disk_hash_ = 0;
    if (!platform::exists(file_)) return true;  // a new project
    std::string text;
    std::vector<ManifestEntry> entries;
    Loaded loaded;
    if (!read_manifest_file(file_, default_licence_, entries, &loaded.values, &text, &loaded.omitted_shaders)) return false;
    note_disk(text);
    for (const ManifestEntry& e : entries) loaded.ids.push_back(e.id);
    set_loaded(std::move(loaded));
    set_entries(std::move(entries));
    // one id on two entries or sub-assets binds two assets to it
    clashes_ = told_clashes(entries_);
    return true;
}

bool Manifest::add_part(std::string_view file, std::string& error) {
    std::string licence;
    std::vector<ManifestEntry> part;
    if (!read_manifest_file(file, licence, part, nullptr)) { error = std::string(file) + " does not read"; return false; }
    std::vector<ManifestEntry> all(entries_.begin(), entries_.end());
    all.insert(all.end(), part.begin(), part.end());
    const std::vector<IdClash> before = id_clashes(entries_, false);
    for (const IdClash& clash : id_clashes(all, false))
        if (std::ranges::find(before, clash) == before.end()) { error = std::string(file) + ": " + clash.text(); return false; }
    // ASCII case folded where the file system folds it, as the database's folded index compares paths
    const auto folded = [](std::string_view p) {
        std::string out(p);
#if defined(_WIN32) || defined(__APPLE__)
        for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
        return out;
    };
    std::unordered_set<std::string> paths;
    for (const ManifestEntry& e : entries_) paths.insert(folded(e.path));
    for (const ManifestEntry& e : part)
        if (!paths.insert(folded(e.path)).second) { error = std::string(file) + ": assets/" + e.path + " is listed twice"; return false; }
    // the entries of parts follow the clear ones in path order, whichever part came first
    const std::size_t clear = entries_.size() - std::min(parts_, entries_.size());
    parts_ = all.size() - clear;
    std::ranges::stable_sort(all.begin() + static_cast<std::ptrdiff_t>(clear), all.end(), [](const ManifestEntry& a, const ManifestEntry& b) { return a.path < b.path; });
    set_entries(std::move(all));
    return true;
}

std::atomic<std::uint64_t>& asset_index_bytes() noexcept {
    static constinit std::atomic<std::uint64_t> bytes{0};
    return bytes;
}
JAGE_MEMORY_POOL("asset-index", "assets", "the manifests, records and path indices of every open asset database, a block two copies share once", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return asset_index_bytes().load(std::memory_order_relaxed); });

std::uint64_t SharedListHeap<ManifestEntry>::of(const ManifestEntry& e) {
    std::uint64_t bytes = core::held_bytes(e.path) + core::held_bytes(e.legacy_id) + core::held_bytes(e.licence) + core::held_bytes(e.provenance.library) + core::held_bytes(e.provenance.entry) +
                          core::held_bytes(e.provenance.revision) + e.settings.held_bytes() + core::held_bytes(e.subassets) + core::held_bytes(e.aliases);
    for (const SubAsset& s : e.subassets) bytes += core::held_bytes(s.name);
    for (const SubAssetAlias& a : e.aliases) bytes += core::held_bytes(a.name) + core::held_bytes(a.of);
    return bytes;
}

void Manifest::set_loaded(Loaded loaded) {
    std::uint64_t bytes = core::held_bytes(loaded.values) + core::held_bytes(loaded.ids);
    for (const core::json::Value& v : loaded.values) bytes += v.held_bytes();
    for (const auto& [name, path] : loaded.omitted_shaders) bytes += core::held_bytes(name) + core::held_bytes(path);
    loaded.held.set(bytes);
    loaded_ = std::make_shared<const Loaded>(std::move(loaded));
}

void Manifest::refresh_part_indices() {
    if (extra_indexed_) return;
    aliases_.clear();
    subassets_index_.clear();
    alias_count_ = 0;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const ManifestEntry& e = entries_[i];
        for (const SubAssetAlias& a : e.aliases) { aliases_.add(a.id.value, i); ++alias_count_; }
        for (const SubAsset& sub : e.subassets) subassets_index_.add(sub.id.value, i);
    }
    extra_indexed_ = true;
}
void Manifest::set_entries(std::vector<ManifestEntry> entries) {
    entries_ = ManifestEntries(std::move(entries));
    ids_.clear();
    paths_.clear();
    aliases_.clear();
    subassets_index_.clear();
    alias_count_ = 0;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const ManifestEntry& e = entries_[i];
        ids_.add(e.id.value, i);
        paths_.add(path_key(e.path), i);
        for (const SubAssetAlias& a : e.aliases) { aliases_.add(a.id.value, i); ++alias_count_; }
        for (const SubAsset& sub : e.subassets) subassets_index_.add(sub.id.value, i);
    }
    extra_indexed_ = true;
}
std::size_t Manifest::position(AssetId id) const noexcept {
    return ids_.find(id.value, [](std::size_t) { g_compared.fetch_add(1, std::memory_order_relaxed); return true; });
}
const ManifestEntry* Manifest::find(AssetId id) const noexcept JAGE_LIFETIMEBOUND {
    const std::size_t at = position(id);
    return at == SharedIndex::npos ? nullptr : &entries_[at];
}
ManifestEntry* Manifest::find(AssetId id) noexcept JAGE_LIFETIMEBOUND {
    const std::size_t at = position(id);
    if (at == SharedIndex::npos) return nullptr;
    extra_indexed_ = false;
    return &entries_.edit(at);
}
const ManifestEntry* Manifest::find_path(std::string_view path) const noexcept JAGE_LIFETIMEBOUND {
    const std::size_t at = paths_.find(path_key(path), [&](std::size_t i) { g_compared.fetch_add(1, std::memory_order_relaxed); return entries_[i].path == path; });
    return at == SharedIndex::npos ? nullptr : &entries_[at];
}
std::pair<const ManifestEntry*, const SubAsset*> Manifest::find_part(AssetId id) const noexcept JAGE_LIFETIMEBOUND {
    const AssetId resolved = resolve(id);
    if (!resolved.valid()) return {nullptr, nullptr};
    if (extra_indexed_) {
        const std::size_t at = subassets_index_.find(resolved.value, [&](std::size_t i) {
            g_compared.fetch_add(1, std::memory_order_relaxed);
            return std::ranges::any_of(entries_[i].subassets, [&](const SubAsset& s) { return s.id == resolved; });
        });
        if (at == SharedIndex::npos) return {nullptr, nullptr};
        for (const SubAsset& s : entries_[at].subassets) if (s.id == resolved) return {&entries_[at], &s};
        return {nullptr, nullptr};
    }
    for (const ManifestEntry& e : entries_) {
        g_compared.fetch_add(1, std::memory_order_relaxed);
        for (const SubAsset& s : e.subassets) if (s.id == resolved) return {&e, &s};
    }
    return {nullptr, nullptr};
}
const ManifestEntry* Manifest::find_legacy(std::string_view legacy_id) const noexcept JAGE_LIFETIMEBOUND {
    if (legacy_id.empty()) return nullptr;
    for (const ManifestEntry& e : entries_) if (e.legacy_id == legacy_id) return &e;
    return nullptr;
}
std::vector<const ManifestEntry*> Manifest::find_resources(std::string_view key) const JAGE_LIFETIMEBOUND {
    std::vector<const ManifestEntry*> out;
    if (key.empty()) return out;
    for (const ManifestEntry& e : entries_) if (resource_key(e.path) == key) out.push_back(&e);
    // a .bin beside a .gltf and an .mtl beside an .obj of the same name are that model's files, not assets of their own
    const auto buffer_of_model = [&](const ManifestEntry* b) {
        const bool bin = b->path.ends_with(".bin");
        if (!bin && !b->path.ends_with(".mtl")) return false;
        const std::string model = b->path.substr(0, b->path.size() - 4) + (bin ? ".gltf" : ".obj");
        return std::ranges::any_of(out, [&](const ManifestEntry* e) { return e->path == model; });
    };
    std::erase_if(out, buffer_of_model);
    return out;
}
const SubAssetAlias* Manifest::find_alias(AssetId id, const ManifestEntry** entry) const noexcept JAGE_LIFETIMEBOUND {
    if (extra_indexed_) {
        if (alias_count_ == 0) return nullptr;
        const std::size_t at = aliases_.find(id.value, [&](std::size_t i) {
            g_compared.fetch_add(1, std::memory_order_relaxed);
            return std::ranges::any_of(entries_[i].aliases, [&](const SubAssetAlias& a) { return a.id == id; });
        });
        if (at == SharedIndex::npos) return nullptr;
        for (const SubAssetAlias& a : entries_[at].aliases) if (a.id == id) { if (entry != nullptr) *entry = &entries_[at]; return &a; }
        return nullptr;
    }
    for (const ManifestEntry& e : entries_) {
        g_compared.fetch_add(1, std::memory_order_relaxed);
        for (const SubAssetAlias& a : e.aliases) if (a.id == id) { if (entry != nullptr) *entry = &e; return &a; }
    }
    return nullptr;
}
AssetId Manifest::resolve(AssetId id) const noexcept {
    const ManifestEntry* e = nullptr;
    const SubAssetAlias* a = find_alias(id, &e);
    return a == nullptr ? id : a->of.empty() ? e->id : AssetId::sub(e->id, a->of);
}
bool Manifest::has_aliases() const noexcept { return extra_indexed_ ? alias_count_ > 0 : std::ranges::any_of(entries_, [](const ManifestEntry& e) { return !e.aliases.empty(); }); }
void Manifest::collect_aliased(const core::json::Value& value, std::vector<AssetId>& out) const {
    switch (value.type()) {
        case core::json::Type::String: {
            const AssetId id = value.as_string().size() == 16 ? AssetId::parse(value.as_string()) : AssetId{};
            if (id.valid() && find_alias(id) != nullptr && std::ranges::find(out, id) == out.end()) out.push_back(id);
            break;
        }
        case core::json::Type::Array: for (const core::json::Value& v : value.as_array()) collect_aliased(v, out); break;
        case core::json::Type::Object: for (const auto& [key, v] : value.as_object()) collect_aliased(v, out); break;
        default: break;
    }
}

bool warn_aliased_references(const Manifest& manifest, std::string_view document, std::span<const AssetId> ids) {
    static std::mutex mutex;
    static std::set<std::string, std::less<>> warned;
    std::string names;
    for (const AssetId id : ids) {
        const ManifestEntry* e = nullptr;
        const SubAssetAlias* a = manifest.find_alias(id, &e);
        if (a != nullptr) names += (names.empty() ? "" : "; ") + a->name + " of " + e->path + " is " + a->of + " now";
    }
    if (names.empty()) return false;
    {
        const std::scoped_lock lock(mutex);
        if (!warned.emplace(document).second) return false;
    }
    core::emit(core::Severity::Warning, "assets", std::string(document) + " reaches renamed sub-assets through their aliases (" + names + "): re-point its references, jage assets scan lists them");
    return true;
}

ManifestEntry& Manifest::add(ManifestEntry entry) JAGE_LIFETIMEBOUND {
    std::erase(removed_, entry.id);
    const std::size_t at = entries_.size();
    ids_.add(entry.id.value, at);
    paths_.add(path_key(entry.path), at);
    if (extra_indexed_) {
        for (const SubAssetAlias& a : entry.aliases) { aliases_.add(a.id.value, at); ++alias_count_; }
        for (const SubAsset& sub : entry.subassets) subassets_index_.add(sub.id.value, at);
    }
    entries_.push_back(std::move(entry));
    return entries_.edit(at);
}
void Manifest::move(AssetId id, std::string_view path) {
    const std::size_t at = position(id);
    if (at == SharedIndex::npos || entries_[at].path == path) return;
    paths_.remove(path_key(entries_[at].path), at);
    paths_.add(path_key(path), at);
    entries_.edit(at).path = std::string(path);
}
bool Manifest::remove(AssetId id) { return remove(std::span<const AssetId>(&id, 1)) != 0; }
std::size_t Manifest::remove(std::span<const AssetId> ids) {
    std::unordered_set<std::size_t> gone;
    for (const AssetId id : ids) if (const std::size_t at = position(id); at != SharedIndex::npos && gone.insert(at).second) removed_.push_back(id);
    if (gone.empty()) return 0;
    std::vector<ManifestEntry> left;
    left.reserve(entries_.size() - gone.size());
    const std::size_t clear = entries_.size() - std::min(parts_, entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!gone.contains(i)) left.push_back(entries_[i]);
        else if (i >= clear) --parts_;
    }
    set_entries(std::move(left));
    return gone.size();
}
void Manifest::touch(AssetId id) { if (std::ranges::find(touched_, id) == touched_.end()) touched_.push_back(id); }

void Manifest::merge_onto(const std::vector<ManifestEntry>& disk, const std::vector<core::json::Value>& disk_raw, const platform::ResolvedRoot* project, std::vector<ManifestEntry>& merged) const {
    std::unordered_map<std::uint64_t, std::size_t> loaded_at;
    loaded_at.reserve(loaded_->ids.size());
    bool loaded_twice = false;
    for (std::size_t i = 0; i < loaded_->ids.size(); ++i) loaded_twice = !loaded_at.emplace(loaded_->ids[i].value, i).second || loaded_twice;
    std::unordered_set<std::uint64_t> touched;  // nothing of them matches what was loaded
    for (const AssetId id : touched_) touched.insert(id.value);
    std::unordered_set<std::uint64_t> there, twice;
    there.reserve(disk.size());
    for (const ManifestEntry& d : disk) if (!there.insert(d.id.value).second) twice.insert(d.id.value);
    // an id two sources give, in the file or here, is matched by the source too: neither takes what the other's entry says
    const auto ours_of = [&](const ManifestEntry& d) -> const ManifestEntry* {
        const ManifestEntry* e = find(d.id);
        if (e == nullptr || e->path == d.path) return e;
        const ManifestEntry* there_too = find_path(d.path);
        if (there_too != nullptr && there_too->id == d.id) return there_too;
        return twice.contains(d.id.value) ? nullptr : e;
    };
    const auto was_loaded = [&](const ManifestEntry& d) -> const core::json::Value* {
        const auto at = loaded_at.find(d.id.value);
        if (at == loaded_at.end()) return nullptr;
        if (loaded_twice) for (std::size_t i = at->second; i < loaded_->ids.size(); ++i)
            if (const core::json::Value* path = loaded_->values[i].find("path"); loaded_->ids[i] == d.id && path != nullptr && path->as_string() == d.path) return &loaded_->values[i];
        return &loaded_->values[at->second];
    };
    for (std::size_t d = 0; d < disk.size(); ++d) {
        const AssetId id = disk[d].id;
        if (std::find(removed_.begin(), removed_.end(), id) != removed_.end()) continue;  // pruned by us
        const ManifestEntry* ours = ours_of(disk[d]);
        if (ours == nullptr) { merged.push_back(disk[d]); continue; }  // another writer added it
        // field-level merge: a field we changed since load wins, every other field comes from disk
        const core::json::Value* was = was_loaded(*ours);
        const core::json::Value snap = was != nullptr && !touched.contains(id.value) ? *was : core::json::Value();
        core::json::Value mine = to_json(*ours);
        core::json::Value result = disk_raw[d];
        for (const auto& [key, value] : mine.as_object()) {
            const core::json::Value* snap_field = snap.find(key);
            const bool changed_by_us = snap_field == nullptr ? true : core::json::write(*snap_field) != core::json::write(value);
            if (changed_by_us) result.set(key, value);
        }
        // fields we removed since load
        if (!snap.is_null()) for (const auto& [key, value] : snap.as_object()) if (mine.find(key) == nullptr) result.erase(key);
        ManifestEntry e;
        if (from_json(result, e)) merged.push_back(std::move(e));
    }
    std::unordered_map<std::string, AssetId> named;
    for (const ManifestEntry& e : merged) named.emplace(e.path, e.id);
    const std::string_view folder = platform::parent_path(file_);
    const platform::ResolvedRoot beside{std::string(folder.empty() ? std::string_view(".") : folder)};
    Standing standing(project != nullptr ? *project : beside);
    for (const ManifestEntry& ours : entries_) {
        if (there.contains(ours.id.value)) continue;
        // the file names the source under another id: that id is the asset's, ours is not written
        if (const auto it = named.find(ours.path); it != named.end()) {
            if (!loaded_at.contains(ours.id.value)) core::emit(core::Severity::Warning, "assets", "manifest: " + ours.path + " is " + it->second.str() + " in the file; " + ours.id.str() + " is not written");
            continue;
        }
        const bool loaded = loaded_at.contains(ours.id.value);
        // new to us: add; lost by another writer: comes back only while a folder lists its source
        if (!loaded || standing.holds_one(ours.path)) merged.push_back(ours);
    }
}

bool Manifest::save(const platform::ResolvedRoot* project) {
    // rebase: merge our entries onto the file's current entries field by field
    std::string disk_licence = default_licence_;
    std::vector<ManifestEntry> disk;
    std::vector<core::json::Value> disk_raw;
    std::string before;
    const bool had_file = platform::exists(file_) && read_manifest_file(file_, disk_licence, disk, &disk_raw, &before);
    merged_foreign_ = had_file && core::file_hash(before) != disk_hash_;
    std::vector<ManifestEntry> merged;
    if (had_file) merge_onto(disk, disk_raw, project, merged);
    else merged.assign(entries_.begin(), entries_.end());
    // two assets under one id: the file is never written so
    if (const std::string clash = first_clash(merged); !clash.empty()) {
        core::emit(core::Severity::Error, "assets", "manifest: " + clash + "; the manifest is not written: " + kSettle);
        return false;
    }
    const std::string licence = dirty_header_ ? default_licence_ : disk_licence;
    const std::string text = write_manifest_text(licence, merged);
    if (project != nullptr) {
        std::string error;
        if (!write_manifest_file(*project, text, error)) { core::emit(core::Severity::Error, "assets", error); return false; }
    } else if (!platform::write_text(file_, text)) {
        return false;
    }
    note_disk(text);
    set_entries(std::move(merged));
    default_licence_ = licence;
    Loaded loaded;
    for (const ManifestEntry& e : entries_) { loaded.values.push_back(to_json(e)); loaded.ids.push_back(e.id); }
    set_loaded(std::move(loaded));
    clashes_ = std::make_shared<const std::vector<IdClash>>();
    touched_.clear();
    removed_.clear();
    dirty_header_ = false;
    return true;
}

void Manifest::took(Manifest& copy) {
    if (copy.merged_foreign_) return;  // another program's fields are in the file: the next pass loads them
    loaded_ = copy.loaded_;
    touched_ = copy.touched_;
    clashes_ = copy.clashes_;
    disk_state_ = copy.disk_state_;
    disk_hash_ = copy.disk_hash_;
    std::erase_if(removed_, [&](AssetId id) { return std::as_const(copy).find(id) == nullptr; });
    if (default_licence_ == copy.default_licence_) dirty_header_ = false;
}

}  // namespace jage::assets
