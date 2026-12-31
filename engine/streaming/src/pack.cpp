// A world's packages for a run on the project folder: indexed, baked per target, reused by derivation key (manual 41).
#include "jage/streaming/pack.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <cstring>
#include <utility>
#include <vector>

#include "jage/schema/schema.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/work.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/step_times.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "jage/streaming/parallel.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/streaming/proxy_package.hpp"
#include "rows.hpp"

namespace jage::streaming {
namespace {

// per chunk in <target>.keys: the derivation key, the package's SHA-256, its bytes and its file's time; bytes 0: no package to reuse.
// `schema`: the server schema of a bake that met a component nobody registered, 0 for one that knew them all.
struct KeyRecord {
    std::uint8_t key[32]{};
    std::uint8_t sha256[32]{};
    std::uint64_t bytes = 0;
    std::int64_t modified_ns = 0;
    std::uint64_t schema = 0;
    bool operator==(const KeyRecord&) const = default;
};
static_assert(sizeof(KeyRecord) == 88);

// behind the records
constexpr std::string_view kKeysMark = "JAGEKEY2";

bool read_keys(const std::string& path, std::size_t units, std::vector<KeyRecord>& out) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) return false;
    const std::size_t size = units * sizeof(KeyRecord);
    if (bytes.size() != size + kKeysMark.size() || std::memcmp(bytes.data() + size, kKeysMark.data(), kKeysMark.size()) != 0) return false;
    out.resize(units);
    if (size != 0) std::memcpy(out.data(), bytes.data(), size);
    return true;
}
bool write_keys(const std::string& path, const std::vector<KeyRecord>& records, std::string& error) {
    std::vector<std::uint8_t> bytes(records.size() * sizeof(KeyRecord) + kKeysMark.size());
    if (!records.empty()) std::memcpy(bytes.data(), records.data(), records.size() * sizeof(KeyRecord));
    std::memcpy(bytes.data() + records.size() * sizeof(KeyRecord), kKeysMark.data(), kKeysMark.size());
    if (platform::write_file(path, bytes)) return true;
    error = "cannot write " + path;
    return false;
}

bool save_index(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::vector<std::uint8_t> previous;
    if (platform::read_file_bounded(path, bytes.size(), previous) && previous == bytes) return true;
    return platform::write_file(path, bytes);
}

std::uint64_t schema_word() {
    const core::Sha256 fingerprint = server_schema_fingerprint();
    std::uint64_t word = 0;
    std::memcpy(&word, fingerprint.bytes.data(), sizeof word);
    return word;
}

// Whether the file at `path` is the package `previous` recorded under `key`; one of another time is read and its hash compared. A file
// that is not the recorded one names itself in `replaced`.
bool reuse(const std::vector<KeyRecord>& previous, std::size_t unit, const core::Sha256& key, const std::string& name, const std::string& path, KeyRecord& out, std::vector<std::string>& replaced) {
    if (previous.empty()) return false;
    KeyRecord r = previous[unit];
    if (r.bytes == 0 || std::memcmp(r.key, key.bytes.data(), 32) != 0) return false;
    if (r.schema != 0 && r.schema != schema_word()) return false;  // baked without the game's code, which is loaded now
    platform::FileInfo info;
    if (!platform::stat(path, info)) { replaced.push_back(name + " (no file)"); return false; }
    if (info.size != r.bytes) { replaced.push_back(name + " (" + std::to_string(info.size) + " bytes instead of " + std::to_string(r.bytes) + ")"); return false; }
    if (info.modified_ns != r.modified_ns) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(path, bytes) || std::memcmp(core::sha256(bytes).bytes.data(), r.sha256, 32) != 0) { replaced.push_back(name + " (another time and another hash)"); return false; }
        r.modified_ns = info.modified_ns;
    }
    out = r;
    return true;
}

void warn_replaced(std::string_view world, std::string_view kind, const std::vector<std::string>& replaced) {
    if (replaced.empty()) return;
    std::string names;
    for (std::size_t i = 0; i < std::min<std::size_t>(replaced.size(), 8); ++i) names += (i == 0 ? "" : ", ") + replaced[i];
    if (replaced.size() > 8) names += " and " + std::to_string(replaced.size() - 8) + " more";
    core::emit(core::Severity::Warning, "streaming", "world " + std::string(world) + ": " + std::to_string(replaced.size()) + " " + std::string(kind) + " packages in the cache are not the ones recorded, made again: " + names);
}

bool write_package(const std::string& path, const std::vector<std::uint8_t>& bytes, KeyRecord& r) {
    platform::FileInfo info;
    if (!platform::write_file(path, bytes) || !platform::stat(path, info)) return false;
    std::memcpy(r.sha256, core::sha256(bytes).bytes.data(), 32);
    r.bytes = bytes.size();
    r.modified_ns = info.modified_ns;
    return true;
}

// The locks PendingBakes of this process hold. A thread outside the job pool waits for those: their jobs end without it.
struct OwnLocks {
    std::mutex mutex;
    std::vector<std::string> paths;
};
OwnLocks& own_locks() { static OwnLocks held; return held; }

bool held_by_own_bakes(const std::string& path) {
    OwnLocks& o = own_locks();
    const std::lock_guard hold(o.mutex);
    return std::ranges::find(o.paths, path) != o.paths.end();
}

// One pack of a world at a time: the packages, their keys and the index of two processes would not belong together. The system drops the
// lock of a process that ended, however it did, so the next one takes it.
bool lock_pack(const scene::Project& project, std::string_view world, double wait_seconds, const std::atomic<bool>* stop, platform::FileLock& lock, PackResult& out, std::string& error) {
    constexpr double kTellEverySeconds = 30;
    std::string path;
    if (!streaming_cache_path(project, world, "pack.lock", path, error)) return false;
    if (!platform::create_directories(std::string(platform::parent_path(path)))) { error = "cannot create the folder of " + path; return false; }
    const auto holder = [&path] {
        std::string note;
        std::uint32_t pid = 0;
        if (platform::FileLock::read_note(path, note)) (void)std::from_chars(note.data(), note.data() + note.size(), pid);
        return pid != 0 && platform::process_alive(pid) ? "process " + std::to_string(pid) : std::string("another process");  // an ended one's note stays in the file
    };
    const std::int64_t start = platform::monotonic_ns();
    double told = -kTellEverySeconds;
    for (;; platform::sleep_ns(20'000'000)) {
        bool busy = false;
        if (lock.acquire(path, &busy)) { (void)lock.write_note(std::to_string(platform::current_process_id())); return true; }
        if (!busy) { error = "cannot open the lock " + path + (platform::exists(path) ? ": it exists, so another user made it or its file system has no locks" : ""); return false; }
        if (stop != nullptr && stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
        if (jobs::current_worker() == ~0u && held_by_own_bakes(path)) continue;
        const double waited = static_cast<double>(platform::monotonic_ns() - start) / 1e9;
        if (waited >= wait_seconds) {
            out.busy = true;
            error = holder() + " packs world " + std::string(world) + (wait_seconds > 0 ? ", waited " + std::to_string(static_cast<std::int64_t>(waited)) + " s for it" : "") + "; try again when it has ended (" + path + ")";
            return false;
        }
        if (waited - told < kTellEverySeconds) continue;
        told = waited;
        core::emit(core::Severity::Warning, "streaming", "world " + std::string(world) + ": " + holder() + " packs it, waiting until that pack ends (" + path + ")");
    }
}

struct Task {
    PackageTarget target = PackageTarget::Client;
    const scene::Project* project = nullptr;
    const WorldIndex* index = nullptr;
    const std::vector<std::uint32_t>* stale = nullptr;
    const std::vector<std::string>* dirs = nullptr;   // per stale entry
    const std::vector<std::string>* paths = nullptr;  // per stale entry
    std::vector<KeyRecord>* records = nullptr;        // per unit
    std::vector<std::string>* errors = nullptr;       // per stale entry
    std::vector<std::vector<LeftOut>>* left_out = nullptr;  // per stale entry
    const scene::WorldGrid* grid = nullptr;
    const BuildResult* built = nullptr;
    const BakeWorld* bake_world = nullptr;
    const std::atomic<bool>* stop = nullptr;
};

void bake_one(Task& t, std::size_t i) {
    if (t.stop != nullptr && t.stop->load(std::memory_order_acquire)) { (*t.errors)[i] = "stopped"; return; }
    const std::uint32_t k = (*t.stale)[i];
    const ChunkSlot slot = unit_slot(*t.index, k, *t.grid, *t.built);
    std::vector<std::uint8_t> bytes;
    std::vector<scene::Issue> issues;
    PackageStats server;
    ClientStats client;
    const bool baked = t.target == PackageTarget::Client ? bake_client_chunk(*t.project, (*t.dirs)[i], slot, bytes, client, issues)
                                                         : bake_server_chunk(*t.project, (*t.dirs)[i], slot, bytes, server, issues, t.bake_world);
    if (!baked) { (*t.errors)[i] = issues.empty() ? "the chunk did not bake" : issues.front().text(); return; }
    if (!write_package((*t.paths)[i], bytes, (*t.records)[k])) { (*t.errors)[i] = "cannot write " + (*t.paths)[i]; return; }
    if ((t.target == PackageTarget::Client ? client.unregistered : server.unregistered) != 0) (*t.records)[k].schema = schema_word();
    std::vector<LeftOut>& left_out = (*t.left_out)[i];
    left_out = std::move(t.target == PackageTarget::Client ? client.left_out : server.left_out);
    for (LeftOut& l : left_out) l.chunk = t.index->unit_name(k);
    if (server.incomplete || !left_out.empty()) std::memset((*t.records)[k].key, 0, sizeof (*t.records)[k].key);  // no key: the next pack bakes it again
}

bool world_dir(const scene::Project& project, std::string_view world, std::string_view relative, std::string& path, std::string& error) { return streaming_cache_path(project, world, relative, path, error); }

// The client pack's proxy packages: each unit's far-field folder packed when its index.json changed, reused by that key.
bool pack_proxies(const scene::Project& project, std::string_view world, const std::string& world_directory, const WorldIndex& index, const BuildResult& r, PackResult& out,
                  TargetPackages& t, std::string& error) {
    const std::uint32_t n = index.unit_count();
    std::string keys_path, packages;
    if (!world_dir(project, world, std::string(target_name(PackageTarget::Proxy)) + ".keys", keys_path, error) || !world_dir(project, world, target_name(PackageTarget::Proxy), packages, error)) return false;
    if (!platform::create_directories(packages)) { error = "cannot create " + packages; return false; }
    std::vector<KeyRecord> previous, records(n);
    const bool current = read_keys(keys_path, n, previous);
    std::vector<std::string> replaced;
    t.target = PackageTarget::Proxy;
    t.chunks.assign(n, PackageEntry{});
    for (std::uint32_t k = 0; k < n; ++k) {
        const ChunkRecord& rec = index.record(index.unit_chunk(k));
        if ((rec.flags & (flags::kAbsent | flags::kFailed)) != 0 || !index.unit_present(k) || r.unit_dirs[k].empty()) continue;
        const std::string name = index.unit_name(k);
        // the far-field bake names a unit's folder after its chunk directory
        std::string folder, index_file;
        if (!project.below(world_directory, "hlod/" + r.unit_dirs[k], folder, error) || !project.below(folder, "index.json", index_file, error)) return false;
        std::vector<std::uint8_t> json;
        if (!platform::read_file(index_file, json)) { ++out.proxies_absent; continue; }
        // the key: the chunk's digest and its index.json, which carries every cell file's input digest
        core::Sha256Stream h;
        h.update("jage-proxy-package");
        h.update(std::span<const std::uint8_t>(r.digests[k].bytes.data(), 32));
        h.update(json);
        const core::Sha256 key = h.finish();
        std::memcpy(records[k].key, key.bytes.data(), 32);
        std::string path;
        if (!packed_package_path(project, world, PackageTarget::Proxy, name, path, error)) return false;
        if (reuse(previous, k, key, name, path, records[k], replaced)) {
            ++out.proxies_reused;
        } else {
            std::vector<std::uint8_t> bytes;
            ProxyFolderState state = ProxyFolderState::Absent;
            if (!pack_proxy_package(folder, rec.x, rec.z, r.digests[k], bytes, state, error, project.resolved_root().get())) { error = "world " + std::string(world) + ": chunk " + name + ": " + error; return false; }
            if (state == ProxyFolderState::Stale) {
                ++out.proxies_stale;
                out.stale.push_back(name);
                records[k] = KeyRecord{};
                continue;
            }
            // a pack that ends before its last record leaves none for what it overwrote
            if (out.proxies_packed == 0 && platform::exists(keys_path) && !platform::remove_file(keys_path)) { error = "cannot remove " + keys_path; return false; }
            if (!write_package(path, bytes, records[k])) { error = "cannot write " + path; return false; }
            ++out.proxies_packed;
        }
        if (records[k].bytes == 0) continue;
        ++out.proxies;
        out.proxy_bytes += records[k].bytes;
        std::memcpy(t.chunks[k].sha256, records[k].sha256, 32);
        t.chunks[k].stored = records[k].bytes;
    }
    warn_replaced(world, "proxy", replaced);
    if (current && out.proxies_packed == 0 && records == previous) return true;
    return write_keys(keys_path, records, error);
}

}  // namespace

scene::WorldGrid index_grid(const WorldIndex& index) {
    scene::WorldGrid grid;
    grid.origin_x = index.grid().origin_x;
    grid.origin_z = index.grid().origin_z;
    grid.cell = index.grid().cell;
    grid.count_x = static_cast<std::uint32_t>(index.grid().nx);
    grid.count_z = static_cast<std::uint32_t>(index.grid().nz);
    grid.key = std::string(index.key_pattern());
    return grid;
}

namespace {
// a grid chunk's own unit: the one whose package carries the chunk's terrain with its apron
bool terrain_unit(const WorldIndex& index, std::uint32_t unit, const BuildResult& built) {
    return built.terrain.terrain && unit < index.chunk_count() && !index.is_graph(index.unit_chunk(unit)) && !built.terrain.aprons.empty();
}
}  // namespace

ChunkSlot unit_slot(const WorldIndex& index, std::uint32_t unit, const scene::WorldGrid& grid, const BuildResult& built) noexcept {
    ChunkSlot slot = chunk_slot(index, index.unit_chunk(unit));
    slot.chunk = unit;
    if (terrain_unit(index, unit, built)) { slot.grid = &grid; slot.terrain = &built.terrain.block; }
    return slot;
}

void digest_collider_meshes(const scene::Project& project, BuildResult& built) {
    built.mesh_digests = collider_mesh_digests(project, built.meshes);
    built.csg_mesh_digests = collider_mesh_digests(project, built.csg_meshes);
}

std::vector<core::Sha256> collider_mesh_digests(const scene::Project& project, std::span<const std::vector<std::uint64_t>> units) {
    JAGE_PROFILE_ZONE("streaming.mesh-digests", "streaming");
    std::vector<core::Sha256> out(units.size());
    std::vector<std::uint64_t> ids;
    for (const std::vector<std::uint64_t>& m : units) ids.insert(ids.end(), m.begin(), m.end());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    const MeshDigester digester = bake_mesh_digester();
    if (ids.empty() || digester == nullptr) return out;
    std::vector<core::Sha256> digests;
    digester(project, ids, digests);
    for (std::size_t u = 0; u < units.size(); ++u) {
        if (units[u].empty()) continue;
        core::Sha256Stream h;
        for (const std::uint64_t id : units[u]) {
            const auto at = static_cast<std::size_t>(std::lower_bound(ids.begin(), ids.end(), id) - ids.begin());
            h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&id), sizeof id));
            h.update(std::span<const std::uint8_t>(digests[at].bytes));
        }
        out[u] = h.finish();
    }
    return out;
}

core::Sha256 unit_package_key(const core::Sha256& context, const WorldIndex& index, std::uint32_t unit, const BuildResult& built, PackageTarget target, const BakeWorld* world) {
    const std::string name = index.unit_name(unit);
    // a graph chunk's and a later layer's unit carry the unit in the key
    core::Sha256 key = package_key(context, index.is_graph(index.unit_chunk(unit)) || unit >= index.chunk_count() ? name + "#" + std::to_string(unit) : name, built.digests[unit]);
    if (unit < built.uses.size() && !(built.uses[unit] == core::Sha256{})) key = package_key(key, "uses", built.uses[unit]);
    if (unit < built.mesh_digests.size() && !built.meshes[unit].empty()) key = package_key(key, "collider-meshes", built.mesh_digests[unit]);
    if (unit < built.enabled.size() && built.enabled[unit] != 0) key = package_key(key, "enabled " + std::to_string(kEnabledRules), built.digests[unit]);
    // a unit with a flow field is a package of its own version, which the context does not name
    if (unit < built.flows.size() && built.flows[unit] != 0) key = package_key(key, "flow " + std::to_string(target == PackageTarget::Client ? kClientFlowPackageVersion : kFlowPackageVersion), built.digests[unit]);
    // the section baker's tiles read other units: their key is part of the package's
    if (const SectionBaker baker = section_baker(); world != nullptr && target == PackageTarget::Server && baker.key != nullptr) key = package_key(key, "section7", baker.key(*world, unit));
    if (!terrain_unit(index, unit, built)) return key;
    // the package codes its terrain on the world's grid and copies its neighbours' apron rows, so both are part of its key
    const scene::WorldTerrain& t = built.terrain.block;
    std::string block = "apron";
    const double grid[2] = {t.base, t.quantum};
    block.append(reinterpret_cast<const char*>(&t.samples), sizeof t.samples).append(reinterpret_cast<const char*>(grid), sizeof grid);
    // the layers' materials step in physics
    for (const std::uint64_t m : t.layer_materials) block.append(reinterpret_cast<const char*>(&m), sizeof m);
    if (!(built.ground_materials == core::Sha256{})) key = package_key(key, "ground materials", built.ground_materials);
    const ChunkRecord& c = index.record(index.unit_chunk(unit));
    const std::size_t nx = static_cast<std::size_t>(index.grid().nx), nz = static_cast<std::size_t>(index.grid().nz);
    key = package_key(key, block, built.terrain.aprons[static_cast<std::size_t>(c.z) * nx + c.x]);
    // the server package holds paint only for layers with a material
    const bool painted = target == PackageTarget::Client || std::any_of(t.layer_materials.begin(), t.layer_materials.end(), [](std::uint64_t m) { return m != 0; });
    if (!painted || built.terrain.files.size() != nx * nz) return key;
    // both packages read the paint and holes of the chunk and its eight neighbours: the client's surface map, the ring physics steps on
    core::Sha256Stream surface, soft;
    bool any_soft = false;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const std::int64_t ax = static_cast<std::int64_t>(c.x) + dx, az = static_cast<std::int64_t>(c.z) + dz;
            terrain::ValidateReport::TileFiles f;
            if (ax >= 0 && az >= 0 && ax < static_cast<std::int64_t>(nx) && az < static_cast<std::int64_t>(nz)) f = built.terrain.files[static_cast<std::size_t>(az) * nx + static_cast<std::size_t>(ax)];
            const bool tile = f.heights != core::Sha256{};
            surface.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&tile), 1));
            surface.update(std::span<const std::uint8_t>(f.paint.bytes));
            surface.update(std::span<const std::uint8_t>(f.holes.bytes));
            soft.update(std::span<const std::uint8_t>(f.blend.bytes));
            any_soft = any_soft || f.blend != core::Sha256{};
        }
    key = package_key(key, "surface", surface.finish());
    if (target != PackageTarget::Client) return key;
    // a chunk without a soft border in reach keeps the key it had
    if (any_soft) key = package_key(key, "blend " + std::to_string(kClientPackageVersionBlend), soft.finish());
    // a chunk with cells bakes section 7 into a version 4 package; one without keeps version 3 and its key
    const terrain::ValidateReport::TileFiles& own = built.terrain.files[static_cast<std::size_t>(c.z) * nx + c.x];
    if (own.cells == core::Sha256{}) return key;
    return package_key(key, "vegetation " + std::to_string(kClientPackageVersionCells), own.cells);
}

std::string far_terrain_path(std::string_view index_path) { return platform::join(platform::parent_path(index_path), kFarTerrainFile); }

bool far_terrain_path(const scene::Project& project, std::string_view world, std::string& path, std::string& error) { return world_dir(project, world, kFarTerrainFile, path, error); }
std::string far_terrain_path(const scene::Project& project, std::string_view world) {
    std::string path, error;
    return far_terrain_path(project, world, path, error) ? path : std::string();
}

bool packed_index_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string& path, std::string& error) {
    return world_dir(project, world, std::string(target_name(target)) + ".jageworld", path, error);
}
std::string packed_index_path(const scene::Project& project, std::string_view world, PackageTarget target) {
    std::string path, error;
    return packed_index_path(project, world, target, path, error) ? path : std::string();
}

bool packed_package_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string_view chunk, std::string& path, std::string& error) {
    return world_dir(project, world, std::string(target_name(target)) + "/" + std::string(chunk) + ".jagechunk", path, error);
}
std::string packed_package_path(const scene::Project& project, std::string_view world, PackageTarget target, std::string_view chunk) {
    std::string path, error;
    return packed_package_path(project, world, target, chunk, path, error) ? path : std::string();
}

bool pack_running(const scene::Project& project, std::string_view world) {
    std::string path, error;
    platform::FileLock lock;
    bool busy = false;
    return streaming_cache_path(project, world, "pack.lock", path, error) && platform::exists(path) && !lock.acquire(path, &busy) && busy;
}

void add_object_issues(std::string_view world, const BuildResult& built, std::vector<LeftOut>& left_out) {
    // objects of one name are apart by their stable ids
    const auto object = [](std::uint64_t stable, const std::string& name) { return stable != 0 ? scene::stable_ref_text(stable) : "\n" + name; };
    std::set<std::tuple<std::string, std::string, std::string>> named;
    for (const LeftOut& l : left_out) named.emplace(l.chunk, object(l.stable, l.entity), l.part.substr(0, l.part.find('.')));
    std::map<std::string, std::size_t> unknown;  // per component no loaded code declares its one entry
    for (const BuildIssue& i : built.issues) {
        if (!i.error || !i.issue.of_object) continue;
        const std::string chunk = i.chunk.size() > world.size() ? i.chunk.substr(world.size() + 1) : std::string();
        if (named.contains({chunk, object(i.issue.stable, i.issue.entity), i.issue.component.empty() ? i.issue.field : i.issue.component})) continue;
        if (i.issue.unknown_type) {
            if (const auto [at, first] = unknown.emplace(i.issue.component, left_out.size()); !first) {
                // the object it names is the first by chunk and id, in whatever order the chunks were built
                LeftOut& l = left_out[at->second];
                ++l.objects;
                if (std::tie(chunk, i.issue.stable, i.issue.entity) < std::tie(l.chunk, l.stable, l.entity)) { l.chunk = chunk; l.stable = i.issue.stable; l.entity = i.issue.entity; }
                continue;
            }
        }
        const std::string part = i.issue.component + (i.issue.component.empty() || i.issue.field.empty() ? "" : ".") + i.issue.field;
        left_out.push_back(LeftOut{chunk, i.issue.entity, i.issue.stable, part, i.issue.message, true, i.issue.expected, i.names_nothing});
        if (i.issue.unknown_type) left_out.back().objects = 1;
    }
}

struct PendingBakes::Impl : std::enable_shared_from_this<PendingBakes::Impl> {
    enum class State : std::uint8_t { Waits, Bakes, Made, Failed };
    std::string world, state_path, keys_path, index_path;
    scene::Project project;
    WorldIndex index;
    BuildResult built;
    scene::WorldGrid grid;
    std::vector<std::uint32_t> stale;
    std::vector<std::string> dirs, paths, errors;
    std::vector<std::vector<LeftOut>> left_out;
    std::vector<KeyRecord> records;
    std::vector<TargetPackages> targets;  // the client's first
    std::unique_ptr<platform::FileLock> lock;
    platform::detail::FolderClose on_close;
    std::string lock_path;                    // in own_locks while `lock` is held
    std::map<std::uint32_t, std::size_t> at;  // a unit's place in `stale`
    std::vector<std::array<double, 2>> centres;
    std::unique_ptr<core::Work> work;
    Task task;
    std::atomic<bool> stop{false}, abandoned{false};
    std::atomic<double> x{0}, z{0};
    std::atomic<std::uint32_t> left{0};
    mutable std::mutex mutex;  // over what follows
    std::condition_variable moved;
    std::vector<State> states;
    std::vector<std::uint32_t> made;
    std::vector<LeftOut> told;
    unsigned active = 0;  // turns, and bakes a reader asked for
    unsigned running = 0;  // only work inside bake or keep, never a queued job
    bool started = false, ended = false;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    ~Impl() { unlock(); }
    void hold_lock(std::unique_ptr<platform::FileLock> held, std::string path) {
        OwnLocks& o = own_locks();
        const std::lock_guard hold(o.mutex);
        o.paths.push_back(path);
        lock_path = std::move(path);
        lock = std::move(held);
    }
    void unlock() {
        if (lock == nullptr) return;
        lock.reset();  // first: a pack that finds the lock taken still finds its path here
        OwnLocks& o = own_locks();
        const std::lock_guard hold(o.mutex);
        if (const auto it = std::ranges::find(o.paths, lock_path); it != o.paths.end()) o.paths.erase(it);
    }

    void finish_locked() {
        unlock();
        work.reset();
        ended = true;
    }
    void folder_closed() {
        {
            const std::lock_guard hold(mutex);
            if (ended) return;
            abandoned = true;
            stop.store(true, std::memory_order_release);
            if (running == 0) finish_locked();
        }
        moved.notify_all();
    }
    bool enter() {
        const std::lock_guard hold(mutex);
        if (abandoned || ended) return false;
        ++running;
        return true;
    }

    [[nodiscard]] std::size_t nearest() const {
        std::size_t best = stale.size();
        double least = 0;
        const double fx = x.load(std::memory_order_relaxed), fz = z.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < stale.size(); ++i) {
            if (states[i] != State::Waits) continue;
            const double dx = centres[i][0] - fx, dz = centres[i][1] - fz, d = dx * dx + dz * dz;
            if (best == stale.size() || d < least) { best = i; least = d; }
        }
        return best;
    }
    void bake(std::size_t i) {
        if (!enter()) return;
        JAGE_PROFILE_ZONE("streaming.bake-later", "streaming");
        const schema::ReadScope types("streaming");
        bake_one(task, i);
        report_left_out(left_out[i]);
        if (!errors[i].empty() && !left_alone()) core::emit(core::Severity::Error, "streaming", "world " + world + ": chunk " + index.unit_name(stale[i]) + " does not bake: " + errors[i]);
        {
            const std::lock_guard hold(mutex);
            states[i] = errors[i].empty() ? State::Made : State::Failed;
            made.push_back(stale[i]);
            told.insert(told.end(), std::make_move_iterator(left_out[i].begin()), std::make_move_iterator(left_out[i].end()));
            const std::uint32_t now = left.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (work != nullptr) work->advance(stale.size() - now);
            if (--running == 0 && abandoned) finish_locked();
        }
        moved.notify_all();
    }
    // Nobody waits for more of it: stopped, or its project has closed.
    [[nodiscard]] bool left_alone() const { return stop.load(std::memory_order_acquire) || platform::closed_to_this_job(index_path); }
    // One chunk a job, so that other background work comes between.
    void turn() {
        std::size_t i = stale.size();
        {
            const std::lock_guard hold(mutex);
            if (!left_alone()) i = nearest();
            if (i != stale.size()) states[i] = State::Bakes;
        }
        if (i == stale.size()) { leave(); return; }
        bake(i);
        if (stop.load(std::memory_order_acquire)) leave();
        else post(&Impl::turn);
    }
    void leave() {
        {
            const std::lock_guard hold(mutex);
            if (--active != 0 || !started || abandoned) return;
            stop.store(true, std::memory_order_release);  // no reader can start a bake beside the final index
        }
        post(&Impl::end);
    }
    void post(void (Impl::*part)()) {
        jobs::run(jobs::JobDesc{.name = "jage-chunk-bake", .subsystem = "streaming", .fn = [self = shared_from_this(), part] { (*self.*part)(); }, .top_level = true, .background = true});
    }
    // Behind the last bake. The world is indexed again: a chunk whose files, prefabs or materials changed since the pack took its key keeps no record.
    void keep() {
        const schema::ReadScope types("streaming");
        std::string error;
        BuildOptions so;
        so.state = state_path;
        so.stop = &abandoned;
        BuildResult r;
        WorldIndex next;
        std::vector<core::Sha256> keys;
        scene::Project now;
        if (now.open(std::string(project.folder()), error) && build_world_index(now, world, so, r, error) && WorldIndex::parse(r.bytes, next, error) && next.unit_count() == records.size()) {
            if (abandoned) return;
            digest_collider_meshes(now, r);
            const core::Sha256 context = client_bake_context(index_grid(next), client_schema_fingerprint());
            keys.resize(records.size());
            for (const std::uint32_t k : stale) {
                if (abandoned) return;
                if (next.unit_present(k) && !r.unit_dirs[k].empty()) keys[k] = unit_package_key(context, next, k, r, PackageTarget::Client);
            }
        }
        if (abandoned) return;
        bool same_world = !keys.empty();
        for (std::uint32_t k = 0; same_world && k < next.unit_count(); ++k) same_world = next.unit_name(k) == index.unit_name(k);
        bool whole = same_world && r.bytes == built.bytes;
        for (std::size_t i = 0; i < stale.size(); ++i) {
            KeyRecord& record = records[stale[i]];
            const bool unkeyed = std::ranges::all_of(record.key, [](std::uint8_t b) { return b == 0; });  // it left something out
            if (same_world && states[i] == State::Made && (unkeyed || std::memcmp(record.key, keys[stale[i]].bytes.data(), 32) == 0)) continue;
            record = KeyRecord{};
            whole = false;
        }
        error.clear();
        if (whole) {
            for (const std::uint32_t k : stale) {
                std::memcpy(targets.front().chunks[k].sha256, records[k].sha256, 32);
                targets.front().chunks[k].stored = records[k].bytes;
            }
            std::vector<std::uint8_t> bytes;
            if (!index_with_packages(built.bytes, targets, bytes, error) || !save_index(index_path, bytes)) core::emit(core::Severity::Warning, "streaming", "cannot write " + index_path + ": " + error);
        }
        if (!abandoned && !write_keys(keys_path, records, error)) core::emit(core::Severity::Warning, "streaming", error + "; the next pack bakes the chunks again");
    }
    void end() {
        if (!enter()) return;
        if (!platform::closed_to_this_job(index_path)) keep();
        {
            const std::lock_guard hold(mutex);
            --running;
            finish_locked();
        }
        moved.notify_all();
    }
};

PendingBakes::~PendingBakes() { stop(); }

void PendingBakes::stop() noexcept { impl_->stop.store(true, std::memory_order_release); }

void PendingBakes::start() {
    const unsigned turns = std::max(1u, jobs::worker_count());
    {
        const std::lock_guard hold(impl_->mutex);
        if (impl_->started || impl_->abandoned) return;
        impl_->started = true;
        impl_->active += turns;
        impl_->work = std::make_unique<core::Work>("Baking chunks of " + impl_->world);
        impl_->work->step("The nearest first", impl_->stale.size() - impl_->left.load(std::memory_order_acquire), impl_->stale.size());
    }
    for (unsigned i = 0; i < turns; ++i) impl_->post(&Impl::turn);
}

void PendingBakes::look_from(double x, double z) noexcept {
    impl_->x.store(x, std::memory_order_relaxed);
    impl_->z.store(z, std::memory_order_relaxed);
}

bool PendingBakes::ensure(std::uint32_t unit, std::string& error) {
    const auto it = impl_->at.find(unit);
    if (it == impl_->at.end()) return true;
    const std::size_t i = it->second;
    Impl& p = *impl_;
    std::unique_lock hold(p.mutex);
    if (p.states[i] == Impl::State::Waits) {
        if (p.stop.load(std::memory_order_acquire)) { error = "stopped"; return false; }
        p.states[i] = Impl::State::Bakes;
        ++p.active;
        hold.unlock();
        if (jobs::started() && jobs::current_worker() == ~0u) {  // a thread outside the pool bakes in a job
            jobs::Counter done;
            jobs::run(jobs::JobDesc{.name = "jage-chunk-bake", .subsystem = "streaming", .fn = [&p, i] { p.bake(i); }, .signal = &done, .top_level = true, .background = true, .ahead = true});
            jobs::wait(done);
        } else {
            p.bake(i);
        }
        p.leave();
        hold.lock();
    }
    p.moved.wait(hold, [&] { return p.abandoned || p.states[i] != Impl::State::Bakes; });
    if (p.states[i] == Impl::State::Bakes) { error = "stopped"; return false; }
    if (p.states[i] == Impl::State::Made) return true;
    error = "the chunk does not bake: " + p.errors[i];
    return false;
}

std::uint32_t PendingBakes::left() const noexcept { return impl_->left.load(std::memory_order_acquire); }

std::vector<std::uint32_t> PendingBakes::made() const {
    const std::lock_guard hold(impl_->mutex);
    return impl_->made;
}

std::vector<LeftOut> PendingBakes::take_left_out() {
    const std::lock_guard hold(impl_->mutex);
    return std::exchange(impl_->told, {});
}

bool PendingBakes::closed() const {
    const std::lock_guard hold(impl_->mutex);
    return (!impl_->started && impl_->running == 0) || impl_->ended;
}

void PendingBakes::wait() {
    std::unique_lock hold(impl_->mutex);
    impl_->moved.wait(hold, [&] { return impl_->ended; });
}

bool pack_world(const scene::Project& project, std::string_view world, PackageTarget target, unsigned workers, PackResult& out, std::string& error, double wait_seconds, const std::atomic<bool>* stop, bool later, bool leave_out_newer) {
    JAGE_PROFILE_ZONE("streaming.pack", "streaming");
    const std::uint64_t submitted = platform::folder_time();
    const std::int64_t t0 = platform::monotonic_ns();
    platform::StepTimes times;
    out = PackResult{};
    const auto doc = std::find_if(project.documents().begin(), project.documents().end(), [&](const scene::DocumentEntry& d) { return d.kind == "world" && d.name == world; });
    if (doc == project.documents().end()) { error = "the project has no world " + std::string(world); return false; }
    std::string world_folder;
    if (!project.document_path(*doc, "", world_folder, error)) return false;
    if (terrain::has_pending_tile_files(world_folder)) { error = "world " + std::string(world) + " has terrain writes still pending on disk"; return false; }
    auto lock = std::make_unique<platform::FileLock>();
    if (!lock_pack(project, world, wait_seconds, stop, *lock, out, error)) return false;
    const schema::ReadScope types("streaming");  // not while it waits: the bakes that hold the lock open scopes too
    times.lap("another pack");
    std::string packages, index_path;
    if (!world_dir(project, world, target_name(target), packages, error) || !default_index_path(project, world, index_path, error)) return false;
    if (!platform::create_directories(packages)) { error = "cannot create " + packages; return false; }
    BuildOptions so;
    so.workers = workers;
    so.state = index_path + ".state";
    so.stop = stop;
    BuildResult r;
    if (!build_world_index(project, world, so, r, error)) return false;
    times.lap("index");
    if (!r.newer.empty()) {
        const auto found = std::find_if(r.issues.begin(), r.issues.end(), [](const BuildIssue& i) { return i.issue.newer; });
        out.newer = "world " + std::string(world) + ": " + found->issue.message;
        if (!leave_out_newer) { error = std::exchange(out.newer, {}); return false; }
        r.issues.erase(found);
    }
    if (r.refusals() != 0) {
        error = "world " + std::string(world) + " does not validate, " + std::to_string(r.refusals()) + " errors (jage streaming validate)";
        for (const BuildIssue& i : r.issues) if (i.error && !i.issue.of_object) { error += ": " + i.text(); break; }
        return false;
    }
    digest_collider_meshes(project, r);
    times.lap("collider meshes");
    WorldIndex index;
    if (!WorldIndex::parse(r.bytes, index, error)) return false;
    const scene::WorldGrid grid = index_grid(index);
    const core::Sha256 context = target == PackageTarget::Client ? client_bake_context(grid, client_schema_fingerprint()) : bake_context(grid, server_schema_fingerprint());
    const std::uint32_t n = index.unit_count();
    const BakeWorld bake_world(project, world, index, r);
    const BakeWorld* server_world = target == PackageTarget::Server ? &bake_world : nullptr;
    std::string keys_path;
    if (!world_dir(project, world, std::string(target_name(target)) + ".keys", keys_path, error)) return false;
    std::vector<KeyRecord> previous, records(n);
    const bool current = read_keys(keys_path, n, previous);
    std::vector<std::uint32_t> stale;
    std::vector<std::string> dirs, paths, replaced;
    std::string chunks_dir;
    if (!project.document_path(*doc, "chunks", chunks_dir, error)) return false;
    for (std::uint32_t k = 0; k < n; ++k) {
        if (!index.unit_present(k) || r.unit_dirs[k].empty() || (index.record(index.unit_chunk(k)).flags & (flags::kAbsent | flags::kFailed)) != 0) continue;
        ++out.chunks;
        const std::string name = index.unit_name(k);
        const core::Sha256 key = unit_package_key(context, index, k, r, target, server_world);
        std::memcpy(records[k].key, key.bytes.data(), 32);
        std::string path;
        if (!packed_package_path(project, world, target, name, path, error)) return false;
        if (reuse(previous, k, key, name, path, records[k], replaced)) {
            ++out.reused;
            continue;
        }
        stale.push_back(k);
        std::string unit_dir;
        if (!project.below(chunks_dir, r.unit_dirs[k], unit_dir, error)) return false;
        dirs.push_back(std::move(unit_dir));
        paths.push_back(path);
    }
    warn_replaced(world, target_name(target), replaced);
    times.lap("package keys");
    std::vector<std::string> errors(stale.size());
    std::vector<std::vector<LeftOut>> left_out(stale.size());
    const bool beside = later && target == PackageTarget::Client && !stale.empty() && jobs::started();
    if (!stale.empty()) {
        // the stale chunks' records go before their packages are overwritten: a pack that ends early leaves no record of another's bytes
        if (!write_keys(keys_path, records, error)) return false;
    }
    if (!stale.empty() && !beside) {
        Task task;
        task.target = target;
        task.project = &project;
        task.index = &index;
        task.stale = &stale;
        task.dirs = &dirs;
        task.paths = &paths;
        task.records = &records;
        task.errors = &errors;
        task.left_out = &left_out;
        task.grid = &grid;
        task.built = &r;
        task.bake_world = server_world;
        task.stop = stop;
        for_each_chunk(stale.size(), workers, "jage-chunk-bake", [&task](std::size_t i) { bake_one(task, i); });
    }
    if (stop != nullptr && stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
    for (std::size_t i = 0; i < stale.size(); ++i)
        if (!errors[i].empty()) { error = "world " + std::string(world) + ": chunk " + index.unit_name(stale[i]) + " does not bake: " + errors[i]; return false; }
    times.lap("bake");
    out.baked = static_cast<std::uint32_t>(stale.size());
    for (std::vector<LeftOut>& l : left_out) out.left_out.insert(out.left_out.end(), std::make_move_iterator(l.begin()), std::make_move_iterator(l.end()));
    add_object_issues(world, r, out.left_out);
    report_left_out(out.left_out);
    for (const BuildIssue& i : r.issues) if (i.issue.unknown_field) core::emit(core::Severity::Warning, "streaming", "world " + std::string(world) + ": " + i.issue.text());
    for (const BuildIssue& i : r.issues) if (!i.error && i.issue.field == "bounds") out.outside.push_back(i.chunk + ": " + i.issue.message);
    if (target == PackageTarget::Client) for (const std::string& line : out.outside) core::emit(core::Severity::Warning, "streaming", line);
    TargetPackages t;
    t.target = target;
    t.chunks.assign(n, PackageEntry{});
    for (std::uint32_t k = 0; k < n; ++k) {
        if (records[k].bytes == 0) continue;
        std::memcpy(t.chunks[k].sha256, records[k].sha256, 32);
        t.chunks[k].stored = records[k].bytes;
        out.bytes += records[k].bytes;
    }
    if (beside) {
        constexpr std::uint64_t kGuess = 64 * 1024;
        for (const std::uint32_t k : stale) t.chunks[k].stored = !previous.empty() && previous[k].bytes != 0 ? previous[k].bytes : kGuess;
    }
    if (target == PackageTarget::Server && section_baker().bake != nullptr) {
        for (std::uint32_t k = 0; k < n; ++k) {
            if (records[k].bytes == 0) continue;
            std::string path;
            std::vector<std::uint8_t> bytes;
            if (!packed_package_path(project, world, target, index.unit_name(k), path, error)) return false;
            if (!platform::read_file(path, bytes)) { error = "cannot read " + path; return false; }
            if (!add_navigation_summary(bytes, t.navigation, error)) { error = "world " + std::string(world) + ": chunk " + index.unit_name(k) + ": " + error; return false; }
        }
    }
    std::vector<TargetPackages> targets{std::move(t)};
    if (target == PackageTarget::Client) {
        TargetPackages proxies;
        std::string world_dir;
        if (!project.document_path(*doc, "", world_dir, error) || !pack_proxies(project, world, world_dir, index, r, out, proxies, error)) return false;
        if (out.proxies != 0 || out.proxies_stale != 0) targets.push_back(std::move(proxies));
        std::string far_path;
        times.lap("proxies");
        if (!far_terrain_path(project, world, far_path, error) || !write_far_terrain(chunks_dir, grid, r.terrain, far_path, workers, out.far, error, project.resolved_root().get(), far_path + ".tiles", stop)) {
            if (stop == nullptr || !stop->load(std::memory_order_acquire)) error = "world " + std::string(world) + ": the far terrain: " + error;
            return false;
        }
        times.lap("far terrain");
    }
    std::vector<std::uint8_t> bytes;
    if (!index_with_packages(r.bytes, targets, bytes, error)) return false;
    if (!packed_index_path(project, world, target, out.index, error) || (!beside && !save_index(out.index, bytes))) { error = "cannot write " + out.index + ": " + error; return false; }
    if (!beside && (!current || !stale.empty() || records != previous) && !write_keys(keys_path, records, error)) return false;
    out.names = std::move(r.names);
    out.collider_meshes = std::move(r.meshes);
    out.mesh_digests = std::move(r.mesh_digests);
    if (beside) {
        auto p = std::make_shared<PendingBakes::Impl>();
        if (!p->project.open(std::string(project.folder()), error)) return false;
        p->world = std::string(world);
        p->state_path = so.state;
        p->keys_path = keys_path;
        p->index_path = out.index;
        p->grid = grid;
        for (std::size_t i = 0; i < stale.size(); ++i) {
            p->at.emplace(stale[i], i);
            const ChunkRecord& rec = index.record(index.unit_chunk(stale[i]));
            p->centres.push_back({(static_cast<double>(rec.min[0]) + static_cast<double>(rec.max[0])) / 2, (static_cast<double>(rec.min[2]) + static_cast<double>(rec.max[2])) / 2});
        }
        p->states.assign(stale.size(), PendingBakes::Impl::State::Waits);
        p->left.store(static_cast<std::uint32_t>(stale.size()), std::memory_order_relaxed);
        p->index = std::move(index);
        p->built = std::move(r);
        p->stale = std::move(stale);
        p->dirs = std::move(dirs);
        p->paths = std::move(paths);
        p->errors = std::move(errors);
        p->left_out = std::move(left_out);
        p->records = std::move(records);
        p->targets = std::move(targets);
        std::string lock_path;
        if (!streaming_cache_path(project, world, "pack.lock", lock_path, error)) return false;
        p->hold_lock(std::move(lock), std::move(lock_path));
        p->task = Task{.target = target, .project = &p->project, .index = &p->index, .stale = &p->stale, .dirs = &p->dirs, .paths = &p->paths, .records = &p->records, .errors = &p->errors,
                       .left_out = &p->left_out, .grid = &p->grid, .built = &p->built, .stop = &p->stop};
        out.index_bytes = std::move(bytes);
        p->on_close = platform::detail::on_folder_close(project.folder(), submitted, [weak = p->weak_from_this()] {
            if (const auto pack = weak.lock()) pack->folder_closed();
        });
        out.pending = std::make_shared<PendingBakes>(std::move(p));
    }
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    times.lap("write");
    out.times = times.text();
    return true;
}

namespace {

std::atomic<core::Sha256 (*)(const BakeWorld&, std::uint32_t)> g_section_key{nullptr};
std::atomic<bool (*)(const BakeWorld&, std::uint32_t, std::vector<std::uint8_t>&, std::string&)> g_section_bake{nullptr};

template <typename T> T head_value(std::span<const std::uint8_t> b, std::size_t at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

}  // namespace

void set_section_baker(SectionBaker baker) noexcept {
    g_section_key.store(baker.key);
    g_section_bake.store(baker.bake);
}

SectionBaker section_baker() noexcept { return SectionBaker{g_section_key.load(), g_section_bake.load()}; }

bool add_navigation_summary(std::span<const std::uint8_t> package, std::vector<NavigationEntry>& out, std::string& error) {
    std::vector<std::uint64_t> aligned((package.size() + 7) / 8);
    if (!package.empty()) std::memcpy(aligned.data(), package.data(), package.size());
    ServerPackage view;
    if (!decode_server_package(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(aligned.data()), package.size()), view, error)) return false;
    const std::span<const std::uint8_t> n = view.navigation;
    if (n.empty()) return true;
    // the tile set's head (manual 47, "Formats"): settings hash at 8, profiles at 16, then 64 bytes per profile with its tile count at 4
    const std::uint64_t hash = head_value<std::uint64_t>(n, 8);
    const std::uint32_t profiles = head_value<std::uint32_t>(n, 16);
    if (profiles > 8 || n.size() < 64 + static_cast<std::size_t>(profiles) * 64) { error = "section 7's head names more profiles than it holds"; return false; }
    if (!out.empty() && (out.front().settings_hash != hash || out.size() != profiles)) { error = "section 7 was baked with other navigation settings than another chunk's: bake the world again"; return false; }
    if (out.empty()) for (std::uint32_t p = 0; p < profiles; ++p) out.push_back(NavigationEntry{hash, p, 0});
    for (std::uint32_t p = 0; p < profiles; ++p) out[p].tiles += head_value<std::uint32_t>(n, 64 + static_cast<std::size_t>(p) * 64 + 4);
    return true;
}

bool navigation_summary(std::span<const std::vector<std::uint8_t>> packages, std::vector<NavigationEntry>& out, std::string& error) {
    out.clear();
    // a package that does not decode is the residency's to refuse at its load; it adds no tiles
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const std::vector<std::uint8_t>& p = packages[i];
        if (p.empty()) continue;
        std::vector<std::uint64_t> aligned((p.size() + 7) / 8);
        std::memcpy(aligned.data(), p.data(), p.size());
        ServerPackage view;
        std::string why;
        if (!decode_server_package(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(aligned.data()), p.size()), view, why)) {
            core::emit(core::Severity::Error, "streaming", "the package of unit " + std::to_string(i) + " adds no navigation tiles, it does not decode: " + why);
            continue;
        }
        if (!add_navigation_summary(p, out, error)) return false;
    }
    return true;
}

struct BakeWorld::Impl {
    const scene::Project* project = nullptr;
    std::string world;
    const WorldIndex* index = nullptr;
    const BuildResult* built = nullptr;
    scene::WorldGrid grid;
    std::mutex mutex;
    bool world_loaded = false;
    std::unique_ptr<scene::Document> world_doc;
    core::Sha256 world_digest;
    std::mutex always_mutex;
    std::unique_ptr<scene::Document> always;
    struct Entry {
        std::mutex mutex;
        bool done = false;
        std::unique_ptr<BakeUnit> unit;
        std::string error;
    };
    std::map<std::uint32_t, std::unique_ptr<Entry>> units;
    void load_world() {
        if (world_loaded) return;
        world_loaded = true;
        std::string dir, error;
        std::vector<scene::Issue> issues;
        auto doc = std::make_unique<scene::Document>();
        if (!project->scene_path(world, "", dir, error) || !project->load_folder(dir, *doc, issues, error)) return;
        std::vector<std::uint8_t> bytes;
        if (platform::read_file(platform::join(dir, "scene.json"), bytes)) world_digest = core::sha256(bytes);
        world_doc = std::move(doc);
    }
};

BakeWorld::BakeWorld(const scene::Project& project, std::string_view world, const WorldIndex& index, const BuildResult& built) : impl_(std::make_unique<Impl>()) {
    impl_->project = &project;
    impl_->world = std::string(world);
    impl_->index = &index;
    impl_->built = &built;
    impl_->grid = index_grid(index);
}
BakeWorld::~BakeWorld() = default;
const scene::Project& BakeWorld::project() const noexcept { return *impl_->project; }
std::string_view BakeWorld::world() const noexcept { return impl_->world; }
const WorldIndex& BakeWorld::index() const noexcept { return *impl_->index; }
const BuildResult& BakeWorld::built() const noexcept { return *impl_->built; }
const scene::WorldGrid& BakeWorld::grid() const noexcept { return impl_->grid; }

const scene::Document* BakeWorld::world_document() const {
    const std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->load_world();
    return impl_->world_doc.get();
}

const scene::Document* BakeWorld::always_loaded() const {
    const scene::Document* doc = world_document();
    if (doc == nullptr) return nullptr;
    const std::lock_guard<std::mutex> lock(impl_->always_mutex);
    if (impl_->always != nullptr) return impl_->always.get();
    impl_->always = std::make_unique<scene::Document>();
    scene::PrefabCache prefabs;
    std::vector<scene::Issue> issues;
    (void)scene::expand_prefabs(*doc, scene::project_prefab_loader(*impl_->project, prefabs), *impl_->always, issues);
    const std::size_t set = impl_->index->unit_count();
    if (const MeshBinder binder = bake_mesh_binder(); binder != nullptr && set < impl_->built->csg.size() && impl_->built->csg[set] != 0) {
        std::vector<std::string> problems;
        (void)binder(*impl_->project, *impl_->always, problems);
        for (const std::string& p : problems) core::emit(core::Severity::Warning, "streaming", "world " + impl_->world + ": " + p);
    }
    return impl_->always.get();
}

core::Sha256 BakeWorld::world_digest() const {
    const std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->load_world();
    return impl_->world_digest;
}

const BakeUnit* BakeWorld::unit(std::uint32_t k, std::string& error) const {
    Impl& m = *impl_;
    Impl::Entry* e = nullptr;
    {
        const std::lock_guard<std::mutex> lock(m.mutex);
        auto& slot = m.units[k];
        if (slot == nullptr) slot = std::make_unique<Impl::Entry>();
        e = slot.get();
    }
    const std::lock_guard<std::mutex> lock(e->mutex);
    if (!e->done) {
        e->done = true;
        const WorldIndex& index = *m.index;
        if (k >= index.unit_count() || !index.unit_present(k) || k >= m.built->unit_dirs.size() || m.built->unit_dirs[k].empty()) {
            e->error = "unit " + std::to_string(k) + " holds nothing";
        } else {
            auto u = std::make_unique<BakeUnit>();
            u->unit = k;
            std::string dir;
            std::vector<scene::Issue> issues;
            PackageStats stats;
            ChunkSlot slot = unit_slot(index, k, m.grid, *m.built);
            slot.root = m.project->resolved_root().get();
            if (!m.project->scene_path(m.world, "chunks/" + m.built->unit_dirs[k], dir, e->error)) {
            } else if (!detail::bake_read_chunk(*m.project, dir, slot, {}, u->package, stats, issues, &u->expanded)) {
                e->error = issues.empty() ? "unit " + index.unit_name(k) + " does not bake" : issues.front().text();
            } else if (decode_server_package(u->package, u->view, e->error)) {
                e->unit = std::move(u);
            }
        }
    }
    if (e->unit == nullptr) error = e->error;
    return e->unit.get();
}

}  // namespace jage::streaming
