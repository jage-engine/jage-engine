// The asset service: the project's asset manifest (chapter 10) by id, legacy id, Resources.Load key or path, and the source bytes.
#include <algorithm>
#include <cctype>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/load_recording.hpp"
#include "jage/assets/texture_table.hpp"
#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scripting/managed_call.hpp"

namespace jage::scripting::bindings::detail {
namespace {

struct Store {
    std::string folder;
    std::shared_ptr<assets::Manifest> manifest;
    std::uint64_t cached = 0;
    std::vector<std::uint8_t> bytes;
    std::uint64_t generation = 1;
    std::uint64_t revision = 0;  // of the mount the manifest was read below
    std::set<std::pair<std::string, std::string>> warned_refusals;
    std::set<std::string, std::less<>> told_models;  // models a read asked the file of that the package lacks, told once each
    std::set<std::pair<std::uint32_t, std::string>> warned_lookups;  // keys that found nothing, told once each
};

Store& store() {
    static auto* s = new Store();
    return *s;
}

void warn_refused(std::string_view path, std::string_view reason) {
    const std::string r = reason.empty() ? std::string("invalid asset path") : std::string(reason);
    if (store().warned_refusals.emplace(std::string(path), r).second)
        core::emit(core::Severity::Warning, "script-ui", "asset path refused (" + r + "): " + std::string(path));
}

void clear_refusal_warnings(std::string_view path) {
    auto& w = store().warned_refusals;
    for (auto it = w.begin(); it != w.end();) it = it->first == path ? w.erase(it) : std::next(it);
}

std::shared_ptr<const platform::ResolvedRoot> lookup_root();

std::shared_ptr<const assets::Manifest> resolve_manifest(std::string* missing_path) {
    if (missing_path != nullptr) missing_path->clear();
    Store& s = store();
    if (assets::Database* live = host().assets) {
        s.folder = std::string(live->root());
        std::shared_ptr<const assets::Manifest> m = live->manifest_snapshot();
        const std::string path = (m && !m->file().empty()) ? std::string(m->file()) : platform::join(s.folder, "assets.manifest.json");
        if (!m) {
            if (missing_path != nullptr) *missing_path = path;
            return nullptr;
        }
        if (missing_path != nullptr && !core::on_frame_thread() && !path.empty() && !platform::exists(path)) *missing_path = path;
        return m;
    }
    const std::string folder = project_folder();
    const std::uint64_t revision = platform::mount_revision(folder);
    if (s.manifest && s.folder == folder && s.revision == revision) return s.manifest;
    if (s.manifest && s.folder == folder) ++s.generation;  // a grown mount: what keys on asset_stamp reads again
    s.folder = folder;
    s.revision = revision;
    s.cached = 0;
    s.bytes.clear();
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    std::string file, error;
    if (root == nullptr) file = platform::join(folder, "assets.manifest.json");
    else if (!assets::manifest_file(*root, file, error)) file.clear();
    const std::string fallback = !file.empty() ? file : platform::join(folder, "assets.manifest.json");
    if (file.empty() || !platform::exists(file)) {
        s.manifest.reset();
        if (missing_path != nullptr) *missing_path = fallback;
        return nullptr;
    }
    s.manifest = std::make_shared<assets::Manifest>();
    if (!s.manifest->load(file)) {
        s.manifest.reset();
        if (missing_path != nullptr) *missing_path = fallback;
        return nullptr;
    }
    std::vector<std::string> taken;
    if (!platform::read_only_root(file).empty() && !assets::add_manifest_parts(platform::parent_path(file), *s.manifest, taken, error)) core::emit(core::Severity::Error, "script-assets", error);
    return s.manifest;
}

std::shared_ptr<const assets::Manifest> manifest() {
    return resolve_manifest(nullptr);
}

// The bound project's resolved root, shared with its holder (the live database's, else the bound project's); null with none bound.
std::shared_ptr<const platform::ResolvedRoot> lookup_root() {
    if (assets::Database* live = host().assets) return live->resolved_root();
    return host().project_root;
}

bool is_font_extension(std::string_view ext) noexcept {
    if (ext.size() != 4 || ext[0] != '.') return false;
    auto lo = [](char c) noexcept { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); };
    const char a = lo(ext[1]), b = lo(ext[2]), c = lo(ext[3]);
    return (a == 't' && b == 't' && c == 'f') || (a == 'o' && b == 't' && c == 'f');
}

bool safe_asset_relative(std::string_view relative, std::string& out, std::string& reason) {
    out.clear();
    reason.clear();
    if (relative.empty()) { reason = "empty path"; return false; }
    for (const char ch : relative) {
        if (static_cast<unsigned char>(ch) < 0x20u) { reason = "control character in path"; return false; }
    }
    if (relative.front() == '/' || relative.front() == '\\' ||
        (relative.size() >= 2 && std::isalpha(static_cast<unsigned char>(relative[0])) != 0 && relative[1] == ':')) {
        reason = "absolute path leaves assets root";
        return false;
    }
    std::string norm(relative);
    for (char& ch : norm) if (ch == '\\') ch = '/';
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= norm.size()) {
        const std::size_t slash = norm.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos ? std::string_view(norm).substr(pos) : std::string_view(norm).substr(pos, slash - pos);
        if (seg == "..") {
            reason = "parent traversal leaves assets root";
            return false;
        }
        if (!seg.empty() && seg != ".") parts.push_back(seg);
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    if (parts.empty()) { reason = "empty path"; return false; }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) out += '/';
        out += parts[i];
    }
    return true;
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
        const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
        if (la != lb) return false;
    }
    return true;
}

// assets/<name> checked below the project's resolved root, then exact case; `full` is empty when there is no assets folder.
// `listed`: a database that lists the folder spelled the name, so no folder is read for its case.
bool loose_asset_file(const platform::ResolvedRoot* root, std::string_view rel, std::string& full, std::string& reason, bool listed = false) {
    reason.clear();
    if (root == nullptr) { full.clear(); return true; }
    full = platform::join(platform::join(root->as_given(), "assets"), rel);
    if (!platform::read_only_root(full).empty()) return true;
    std::string folded, error;
    if (!platform::fold_relative(rel, folded, error)) { reason = error; full.clear(); return false; }
    platform::PathRefusal why = platform::PathRefusal::None;
    if (!root->inside("assets/" + folded, full, error, platform::FolderItself::Refused, &why)) {
        full.clear();
        if (why == platform::PathRefusal::RootMissing) return true;
        reason = why == platform::PathRefusal::RootUnresolved ? "the project folder " + root->as_given() + " cannot be resolved: it is there and does not resolve, or the system cannot hold its name" : "leaves the project: " + error;
        return false;
    }
    if (listed) return true;
    // the walk starts at the assets folder as the same root checks it, never at a spelling cut out of `full`
    std::string cur;
    if (!root->inside("assets", cur, error) || !platform::is_directory(cur)) { full.clear(); return true; }
    std::string real_rel;
    bool mismatched = false;
    std::size_t pos = 0;
    while (pos < folded.size()) {
        const std::size_t slash = folded.find('/', pos);
        const std::string_view seg = slash == std::string::npos ? std::string_view(folded).substr(pos) : std::string_view(folded).substr(pos, slash - pos);
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(cur, entries)) break;
        const platform::FileInfo* exact = nullptr;
        const platform::FileInfo* other_case = nullptr;
        for (const platform::FileInfo& f : entries) {
            if (f.name == seg) { exact = &f; break; }
            if (other_case == nullptr && ascii_iequals(f.name, seg)) other_case = &f;
        }
        const platform::FileInfo* match = exact != nullptr ? exact : other_case;
        if (match == nullptr) break;
        if (exact == nullptr) mismatched = true;
        if (!real_rel.empty()) real_rel += '/';
        real_rel += match->name;
        cur = platform::join(cur, match->name);
        std::string checked;
        if (mismatched && platform::is_link(cur) && !root->inside("assets/" + real_rel, checked, error)) {
            reason = "leaves the project: " + error;
            full.clear();
            return false;
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    if (mismatched) {
        reason = "case mismatch, real name is " + real_rel;
        full.clear();
        return false;
    }
    return true;
}

bool entry(std::uint64_t id, std::shared_ptr<const assets::Manifest>& keep, const assets::ManifestEntry*& out) {
    keep = manifest();
    out = keep ? keep->find(assets::AssetId{id}) : nullptr;
    return out != nullptr;
}

// A built client that shipped a material-only texture without its source answers every byte read of it with one Error.
bool source_not_shipped(std::string_view path) {
    const std::shared_ptr<const assets::Manifest> m = manifest();
    if (!m) return false;
    static auto* said = new std::set<std::string, std::less<>>();
    static std::uint64_t said_generation = 0;
    if (const std::uint64_t g = assets::project_texture_table(store().folder, *m).generation; g != said_generation) { said->clear(); said_generation = g; }
    std::string message;
    if (!assets::texture_source_stripped(store().folder, *m, path, message)) return false;
    if (said->insert(std::string(path)).second) core::emit(core::Severity::Error, "script-assets", message);
    return true;
}

// A package holds a model as its import and its takes: a byte read of the model's file, which it lacks, says once what ships it.
void model_file_not_shipped(const assets::ManifestEntry& e, const std::string& full) {
    const assets::Importer* importer = assets::importer_for(e.path);
    if (importer == nullptr || importer->kind != assets::Kind::Model || platform::read_only_root(store().folder).empty() || platform::exists(full)) return;
    if (store().told_models.insert(e.path).second)
        core::emit(core::Severity::Error, "script-assets", "assets/" + e.path + ": the model's own file was not shipped, a built game draws and plays its import; set keep_source in its asset settings to ship it");
}

const std::vector<std::uint8_t>* bytes_of(std::uint64_t id, std::string_view member) {
    if (core::is_script_local_id(id)) return nullptr;
    Store& s = store();
    if (s.cached == id && id != 0) return &s.bytes;
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (!entry(id, keep, e) || e->missing) {
        if (id != 0 && host().assets != nullptr) host().assets->report_missing(assets::AssetId{id}, assets::AssetRequester::script(member));
        return nullptr;
    }
    std::string rel, reason;
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    std::string full;
    if (!safe_asset_relative(e->path, rel, reason) || !loose_asset_file(root.get(), rel, full, reason, asset_folder_known())) {
        warn_refused(e->path, reason);
        return nullptr;
    }
    if (source_not_shipped(e->path)) return nullptr;
    std::vector<std::uint8_t> data;
    if (!platform::read_file(full, data)) { model_file_not_shipped(*e, full); return nullptr; }
    clear_refusal_warnings(e->path);
    s.bytes = std::move(data);
    s.cached = id;
    return &s.bytes;
}

std::string_view find_name(std::uint32_t by) noexcept {
    switch (by) {
        case JAGE_ASSET_BY_ID: return "Assets.Find";
        case JAGE_ASSET_BY_LEGACY: return "Assets.FindLegacy";
        case JAGE_ASSET_BY_RESOURCE: return "Assets.FindResource";
        case JAGE_ASSET_BY_PATH: return "Assets.FindPath";
        default: return "Assets.Find";
    }
}

std::uint64_t lookup_asset(const assets::Manifest& m, std::string_view k, std::uint32_t by) {
    const assets::ManifestEntry* e = nullptr;
    switch (by) {
        case JAGE_ASSET_BY_ID: e = m.find(assets::AssetId::parse(k)); break;
        case JAGE_ASSET_BY_LEGACY: e = m.find_legacy(k); break;
        case JAGE_ASSET_BY_RESOURCE: { const auto all = m.find_resources(k); if (!all.empty()) e = all.front(); break; }
        case JAGE_ASSET_BY_PATH: e = m.find_path(k); break;
        default: break;
    }
    if (e && !e->missing) assets::record_load(e->path);
    return e != nullptr ? e->id.value : 0;
}

std::uint64_t find(const char* key, std::uint32_t n, std::uint32_t by) {
    const std::string_view k = view(key, n);
    std::string missing_path;
    const std::shared_ptr<const assets::Manifest> m = resolve_manifest(&missing_path);
    if (!m) {
        core::emit(core::Severity::Warning, "assets",
                   std::string(find_name(by)) + "(\"" + std::string(k) + "\"): no manifest at " + missing_path);
        return 0;
    }
    const std::uint64_t id = lookup_asset(*m, k, by);
    auto& warned = store().warned_lookups;
    if (id != 0) {
        if (!warned.empty()) warned.erase({by, std::string(k)});
        return id;
    }
    if (!warned.emplace(by, std::string(k)).second) return 0;
    std::string reason = !missing_path.empty() ? "no manifest at " + missing_path : std::string("key not in the manifest"), rel, full, refused;
    if (by == JAGE_ASSET_BY_PATH && missing_path.empty() && safe_asset_relative(k, rel, refused) && loose_asset_file(lookup_root().get(), rel, full, refused) && !full.empty() && platform::exists(full))
        reason += ", but the file is there: `jage assets scan` registers it";
    core::emit(core::Severity::Warning, "assets", std::string(find_name(by)) + "(\"" + std::string(k) + "\"): " + reason);
    return 0;
}
std::uint64_t size(std::uint64_t id) {
    const std::vector<std::uint8_t>* b = bytes_of(id, "Assets.Size");
    return b != nullptr ? b->size() : 0;
}
std::uint64_t read(std::uint64_t id, void* out, std::uint64_t cap) {
    const std::vector<std::uint8_t>* b = bytes_of(id, "Assets.Read");
    if (b == nullptr) return 0;
    if (out != nullptr && cap != 0 && !b->empty()) std::memcpy(out, b->data(), b->size() < cap ? b->size() : static_cast<std::size_t>(cap));
    return b->size();
}
std::uint32_t path(scripting::TextOutput out, std::uint64_t id) {
    if (core::is_script_local_id(id)) return 0;
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    // a mesh, material or sprite of a file answers with that file
    if (!entry(id, keep, e) && (keep == nullptr || (e = keep->find_part(assets::AssetId{id}).first) == nullptr)) {
        if (id != 0 && host().assets != nullptr) host().assets->report_missing(assets::AssetId{id}, assets::AssetRequester::script("Assets.Path"));
        return 0;
    }
    return copy_out(e->path, out);
}
std::string_view name_of_path(std::string_view p) noexcept {
    const std::size_t slash = p.find_last_of("/\\");
    std::string_view file = slash == std::string_view::npos ? p : p.substr(slash + 1);
    if (file.size() >= 5) {
        const std::string_view tail = file.substr(file.size() - 5);
        if (tail[0] == '.' && (tail[1] == 'j' || tail[1] == 'J') && (tail[2] == 's' || tail[2] == 'S') &&
            (tail[3] == 'o' || tail[3] == 'O') && (tail[4] == 'n' || tail[4] == 'N')) {
            file = file.substr(0, file.size() - 5);
        }
    }
    const std::size_t dot = file.rfind('.');
    return dot != std::string_view::npos && dot > 0 ? file.substr(0, dot) : file;
}
std::string_view part_own_name(std::string_view sub_name) noexcept {
    for (const std::string_view prefix : {"material:", "texture:", "mesh:", "skeleton:", "clip:", "sprite:"}) {
        if (sub_name.starts_with(prefix)) return sub_name.substr(prefix.size());
    }
    return sub_name;
}
std::uint32_t name(scripting::TextOutput out, std::uint64_t id) {
    if (core::is_script_local_id(id)) return 0;
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (entry(id, keep, e)) return copy_out(name_of_path(e->path), out);
    if (keep != nullptr) {
        if (const assets::AssetId resolved = keep->resolve(assets::AssetId{id}); resolved != assets::AssetId{id}) {
            if (const assets::ManifestEntry* re = keep->find(resolved)) return copy_out(name_of_path(re->path), out);
        }
        if (const auto [owner, part] = keep->find_part(assets::AssetId{id}); owner != nullptr && part != nullptr) {
            const std::string_view own = part_own_name(part->name);
            return copy_out(own.empty() ? name_of_path(owner->path) : own, out);
        }
    }
    if (id != 0 && host().assets != nullptr) host().assets->report_missing(assets::AssetId{id}, assets::AssetRequester::script("Assets.Name"));
    return 0;
}

// the game's key provider for encrypted packs (manual 28): the C function and its user pointer
void pack_key_provider(JagePackKeyFn fn, void* user) {
    if (fn == nullptr) { build::set_pack_key_provider(nullptr); return; }
    build::set_pack_key_provider([fn, user](std::string_view pack, build::PackKey& key) { return scripting::managed_call(fn, user, pack.data(), static_cast<std::uint32_t>(pack.size()), key.data()) == 1; });
}

std::uint64_t asset_read_snapshot(std::uint64_t id, void** data) {
    const auto* bytes = bytes_of(id, "Assets.Bytes");
    return owned_array<std::uint8_t>(bytes != nullptr ? std::span<const std::uint8_t>(*bytes) : std::span<const std::uint8_t>(), data);
}

}  // namespace

std::string asset_file(std::uint64_t id) {
    if (core::is_script_local_id(id)) return {};
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (!entry(id, keep, e) || e->missing) return {};
    std::string rel, full, reason;
    if (!safe_asset_relative(e->path, rel, reason) || !loose_asset_file(lookup_root().get(), rel, full, reason, asset_folder_known())) return {};
    return full;
}

bool asset_canonical_relative(std::string_view relative, std::string& out) {
    std::string reason;
    return safe_asset_relative(relative, out, reason);
}

bool asset_id_of_path(std::string_view canonical, std::uint64_t& id) {
    const std::shared_ptr<const assets::Manifest> m = manifest();
    if (!m) return false;
    const assets::ManifestEntry* e = m->find_path(canonical);
    if (e == nullptr || e->missing) return false;
    id = e->id.value;
    if (id != 0) assets::record_load(e->path);
    return id != 0;
}

bool asset_path_of_id(std::uint64_t id, std::string& path) {
    if (id == 0 || core::is_script_local_id(id)) return false;
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (!entry(id, keep, e) || e->missing) return false;
    path = e->path;
    return true;
}

void asset_forget_bytes() noexcept {
    store().cached = 0;
    store().bytes.clear();
}

AssetStamp asset_stamp() noexcept {
    const assets::Database* live = host().assets;
    return AssetStamp{store().generation, live, live != nullptr ? live->revision() : 0};
}

bool asset_read_by_id(std::uint64_t id, std::vector<std::uint8_t>& out, std::string* label) {
    if (core::is_script_local_id(id)) return false;
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (!entry(id, keep, e) || e->missing) return false;
    std::string rel, reason;
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    std::string full;
    if (!safe_asset_relative(e->path, rel, reason) || !loose_asset_file(root.get(), rel, full, reason, asset_folder_known())) {
        if (label != nullptr) label->clear();
        warn_refused(e->path, reason);
        return false;
    }
    if (label != nullptr) *label = full;
    if (source_not_shipped(e->path)) return false;
    if (!platform::read_file(full, out)) return false;
    clear_refusal_warnings(e->path);
    return true;
}

bool asset_read_by_path(std::string_view relative, std::vector<std::uint8_t>& out, std::string* label) {
    std::string rel, reason;
    if (!safe_asset_relative(relative, rel, reason)) {
        if (label != nullptr) label->clear();
        warn_refused(relative, reason);
        return false;
    }
    if (const std::shared_ptr<const assets::Manifest> m = manifest()) {
        if (const assets::ManifestEntry* e = m->find_path(rel); e != nullptr) {
            if (e->missing) {
                if (label != nullptr) label->clear();
                return false;
            }
            const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
            std::string full;
            if (!loose_asset_file(root.get(), e->path, full, reason, asset_folder_known())) {
                if (label != nullptr) label->clear();
                warn_refused(relative, reason);
                return false;
            }
            if (label != nullptr) *label = full;
            if (source_not_shipped(e->path)) return false;
            if (platform::read_file(full, out)) {
                assets::record_load(e->path);
                clear_refusal_warnings(relative);
                return true;
            }
        }
    }
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    if (root == nullptr) return false;
    std::string full;
    if (!loose_asset_file(root.get(), rel, full, reason)) {
        if (label != nullptr) label->clear();
        warn_refused(relative, reason);
        return false;
    }
    if (label != nullptr) *label = full;
    if (!platform::read_file(full, out)) return false;
    assets::record_load(rel);
    clear_refusal_warnings(relative);
    return true;
}

bool asset_files_by_id(std::uint64_t id, std::vector<std::string>& files, std::string* label) {
    files.clear();
    std::shared_ptr<const assets::Manifest> keep;
    const assets::ManifestEntry* e = nullptr;
    if (!entry(id, keep, e) || e->missing) return false;
    std::string rel, reason;
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    std::string full;
    if (!safe_asset_relative(e->path, rel, reason) || !loose_asset_file(root.get(), rel, full, reason, asset_folder_known())) {
        if (label != nullptr) label->clear();
        warn_refused(e->path, reason);
        return false;
    }
    if (label != nullptr) *label = full;
    if (source_not_shipped(e->path)) return false;  // as the guarded read answers it
    if (full.empty()) return false;
    files.push_back(full);
    return true;
}

bool asset_files_by_path(std::string_view relative, std::vector<std::string>& files, std::string* label) {
    files.clear();
    std::string rel, reason;
    if (!safe_asset_relative(relative, rel, reason)) {
        if (label != nullptr) label->clear();
        warn_refused(relative, reason);
        return false;
    }
    if (const std::shared_ptr<const assets::Manifest> m = manifest()) {
        if (const assets::ManifestEntry* e = m->find_path(rel); e != nullptr) {
            if (e->missing) {
                if (label != nullptr) label->clear();
                return false;
            }
            const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
            std::string full;
            if (!loose_asset_file(root.get(), e->path, full, reason, asset_folder_known())) {
                if (label != nullptr) label->clear();
                warn_refused(relative, reason);
                return false;
            }
            if (source_not_shipped(e->path)) {
                if (label != nullptr) *label = full;
                return false;
            }
            if (!full.empty()) {
                files.push_back(full);
                assets::record_load(e->path);
            }
        }
    }
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    if (root != nullptr) {
        if (std::string full; loose_asset_file(root.get(), rel, full, reason)) {
            if (!full.empty()) files.push_back(full);
        } else if (files.empty()) {
            if (label != nullptr) label->clear();
            warn_refused(relative, reason);
            return false;
        }
    }
    if (label != nullptr) *label = files.empty() ? std::string() : files.front();
    return !files.empty();
}

void asset_read_succeeded(std::string_view relative) {
    assets::record_load(relative);
    clear_refusal_warnings(relative);
}

namespace {
bool record_image_size(const std::shared_ptr<const assets::AssetRecord>& rec, std::uint32_t& width, std::uint32_t& height) {
    if (rec == nullptr || !rec->imported || rec->kind != assets::Kind::Texture) return false;
    const core::json::Value* w = rec->metadata.find("width");
    const core::json::Value* h = rec->metadata.find("height");
    if (w == nullptr || h == nullptr || w->as_int() <= 0 || h->as_int() <= 0 || w->as_int() > 65536 || h->as_int() > 65536) return false;
    width = static_cast<std::uint32_t>(w->as_int());
    height = static_cast<std::uint32_t>(h->as_int());
    return true;
}
}  // namespace

bool asset_image_size_by_id(std::uint64_t id, std::uint32_t& width, std::uint32_t& height) {
    const assets::Database* db = host().assets;
    return db != nullptr && record_image_size(db->find(assets::AssetId{id}), width, height);
}

bool asset_image_size_by_path(std::string_view canonical, std::uint32_t& width, std::uint32_t& height) {
    const assets::Database* db = host().assets;
    if (db == nullptr || !record_image_size(db->find_path(canonical), width, height)) return false;
    assets::record_load(canonical);
    return true;
}

bool asset_folder_known() {
    const assets::Database* live = host().assets;
    return live != nullptr && (host().editor || live->listed());
}

std::vector<ProjectFont> asset_project_fonts() {
    JAGE_PROFILE_ZONE("ui.project_fonts", "script-ui");
    std::vector<ProjectFont> out;
    std::set<std::string> seen;
    if (const std::shared_ptr<const assets::Manifest> m = manifest()) {
        const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
        for (const assets::ManifestEntry& e : m->entries()) {
            if (e.missing) continue;
            if (!is_font_extension(platform::extension(e.path))) continue;
            std::string rel, reason, full;
            if (!safe_asset_relative(e.path, rel, reason) || !loose_asset_file(root.get(), rel, full, reason, asset_folder_known()) || full.empty()) continue;
            const std::string_view ext = platform::extension(rel);
            if (!seen.insert(full).second) continue;
            const std::string_view name = platform::file_name(rel);
            out.push_back({std::string(name.substr(0, name.size() - ext.size())), full, rel});
        }
    }
    if (asset_folder_known()) return out;
    const std::shared_ptr<const platform::ResolvedRoot> root = lookup_root();
    std::string assets_dir, assets_error;
    if (root != nullptr && root->inside("assets", assets_dir, assets_error)) {
        std::set<std::string> visited_dirs{platform::normalize(platform::resolved_path(assets_dir))};
        std::vector<std::pair<std::string, std::string>> folders{{assets_dir, std::string("assets")}};
        while (!folders.empty()) {
            const auto [folder, rel_folder] = folders.back();
            folders.pop_back();
            std::vector<platform::FileInfo> entries;
            if (!platform::list_directory(folder, entries)) continue;
            for (const platform::FileInfo& f : entries) {
                const std::string path = platform::join(folder, f.name);
                const std::string rel = platform::join(rel_folder, f.name);
                if (std::string checked, error; f.link && !root->inside(rel, checked, error)) continue;
                if (f.directory) {
                    const std::string rdir = platform::resolved_path(path);
                    if (!rdir.empty() && visited_dirs.insert(platform::normalize(rdir)).second) folders.emplace_back(path, rel);
                    continue;
                }
                const std::string_view ext = platform::extension(f.name);
                if (!is_font_extension(ext) || !seen.insert(path).second) continue;
                out.push_back({f.name.substr(0, f.name.size() - ext.size()), path, rel.substr(std::string_view("assets/").size())});
            }
        }
    }
    return out;
}

std::shared_ptr<const assets::Manifest> current_asset_manifest() { return resolve_manifest(nullptr); }

std::uint64_t asset_find_quiet(std::string_view key, std::uint32_t by) {
    const std::lock_guard lock(services_mutex());
    const std::shared_ptr<const assets::Manifest> m = resolve_manifest(nullptr);
    return m ? lookup_asset(*m, key, by) : 0;
}

void assets_reset() {
    Store& s = store();
    s.manifest.reset();
    s.cached = 0;
    s.bytes.clear();
    ++s.generation;
    s.warned_refusals.clear();
    s.warned_lookups.clear();
    s.told_models.clear();
}

void fill_assets(JageApi& t) {
    t.asset_find = serialized<&find>();
    t.asset_size = serialized<&size>();
    t.asset_read = serialized<&read>();
    t.asset_read_snapshot = serialized<&asset_read_snapshot>();
    t.asset_path = serialized<&scripting::TextCalls<&path>::copy>();
    t.asset_path_snapshot = serialized<&scripting::TextCalls<&path>::snapshot>();
    t.asset_name_snapshot = serialized<&scripting::TextCalls<&name>::snapshot>();
    t.pack_key_provider = &pack_key_provider;
}

}  // namespace jage::scripting::bindings::detail
