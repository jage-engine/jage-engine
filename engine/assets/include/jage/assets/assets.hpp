#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/work.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/registry.hpp"
#include "jage/core/sha256.hpp"
#include "jage/assets/source_stamp.hpp"
#include "jage/assets/packages.hpp"
#include "jage/assets/shared_list.hpp"
#include "jage/platform/file.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform { class ResolvedRoot; }

namespace jage::jobs { class Counter; }

namespace jage::assets {

struct Standing;  // src/standing.hpp
class IntermediateFolders;
class SetWrites;

// A short random id recorded in the manifest at first sight; never a path, never a content hash.
struct AssetId {
    std::uint64_t value = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return value != 0; }
    [[nodiscard]] constexpr bool operator==(const AssetId&) const noexcept = default;
    [[nodiscard]] std::string str() const;                 // 16 hex digits
    [[nodiscard]] static AssetId parse(std::string_view s) noexcept;
    [[nodiscard]] static AssetId random() noexcept;
    [[nodiscard]] static AssetId sub(AssetId parent, std::string_view name) noexcept;  // deterministic sub-asset id
};

struct Provenance {
    std::string library;   // shared library host or vendor
    std::string entry;     // library entry or pack name
    std::string revision;
};

struct SubAsset { std::string name; AssetId id; };
// A sub-asset name a re-import renamed, kept so references saved against it bind: `id` reaches the sub-asset named `of`.
struct SubAssetAlias { std::string name; AssetId id; std::string of; };

struct ManifestEntry {
    AssetId id;
    std::string path;        // relative to assets/, forward slashes
    std::string legacy_id;   // immutable source ids
    Provenance provenance;
    std::string licence;     // required: the import refuses without one
    core::json::Value settings;  // import settings, importer-specific
    std::vector<SubAsset> subassets;
    std::vector<SubAssetAlias> aliases;  // former sub-asset names or a package id with empty of targeting this entry
    bool missing = false;    // the source is gone; the entry stays until `prune`
};

template <> struct SharedListHeap<ManifestEntry> { [[nodiscard]] static std::uint64_t of(const ManifestEntry& e); };
using ManifestEntries = SharedList<ManifestEntry, 16>;

// One id that two sources give, or parts of them: which of the two a reference means, nobody can tell.
struct IdClash {
    AssetId id;
    std::string first, second;            // the sources, relative to assets/
    std::string first_part, second_part;  // their sub-assets that give it; empty for the source itself
    [[nodiscard]] std::string text() const;  // "<id> is the id of <first> and of <second>"
    [[nodiscard]] bool operator==(const IdClash&) const = default;
};

// Git-tracked text with one writer per process; `save` rebases onto the file field by field. A copy shares its entries: it costs no entry.
class Manifest {
public:
    [[nodiscard]] bool load(std::string_view file);
    [[nodiscard]] bool save() { return save(nullptr); }  // rebase and write
    // With `project`, the write goes through write_manifest_file.
    [[nodiscard]] bool save(const platform::ResolvedRoot* project);
    [[nodiscard]] std::string_view file() const noexcept JAGE_LIFETIMEBOUND { return file_; }
    // `copy` is a copy of this one that save() has just written: its file counts as this one's own write, later changes stay unsaved.
    void took(Manifest& copy);
    // Whether the file differs from what this object last loaded or saved: its size or time moved and its bytes are others.
    [[nodiscard]] bool changed_on_disk();
    void forget_disk() noexcept { disk_state_.clear(); disk_hash_ = 0; }
    // Whether `copy`, a copy of this one, still stands for it: neither was changed since.
    [[nodiscard]] bool same_as(const Manifest& copy) const noexcept;
    // `copy` looked at the file and found this one's text under another time.
    void saw_file(const Manifest& copy) { if (copy.disk_hash_ == disk_hash_) disk_state_ = copy.disk_state_; }
    // Takes the file's entries as save() would merge them, without writing; this process's unsaved fields stay its own.
    [[nodiscard]] bool reload();
    [[nodiscard]] std::string_view default_licence() const noexcept JAGE_LIFETIMEBOUND { return default_licence_; }
    void set_default_licence(std::string_view licence) { default_licence_ = std::string(licence); dirty_header_ = true; }

    [[nodiscard]] const ManifestEntry* find(AssetId id) const noexcept JAGE_LIFETIMEBOUND;
    // The entry for a change of any field but its id and its path (move()); an entry a copy shares is made this one's own first.
    [[nodiscard]] ManifestEntry* find(AssetId id) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const ManifestEntry* find_path(std::string_view path) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::pair<const ManifestEntry*, const SubAsset*> find_part(AssetId id) const noexcept JAGE_LIFETIMEBOUND;  // the file a mesh, material or sprite is a part of, and the part
    [[nodiscard]] const ManifestEntry* find_legacy(std::string_view legacy_id) const noexcept JAGE_LIFETIMEBOUND;  // the first entry carrying this legacy id (source id, Unity guid)
    [[nodiscard]] std::vector<const ManifestEntry*> find_resources(std::string_view key) const JAGE_LIFETIMEBOUND;  // every entry with this Resources.Load key, in manifest order; a glTF's .bin buffer is part of its model
    [[nodiscard]] const ManifestEntries& entries() const noexcept JAGE_LIFETIMEBOUND { return entries_; }
    [[nodiscard]] const auto& omitted_shaders() const noexcept JAGE_LIFETIMEBOUND { return loaded_->omitted_shaders; }
    // The ids the file gives twice, as it was last read; while there is one, save() writes nothing.
    [[nodiscard]] const std::vector<IdClash>& clashes() const noexcept JAGE_LIFETIMEBOUND { return *clashes_; }
    // The alias a re-import left under `id` and its entry; nullptr when `id` is no former sub-asset id.
    [[nodiscard]] const SubAssetAlias* find_alias(AssetId id, const ManifestEntry** entry = nullptr) const noexcept JAGE_LIFETIMEBOUND;
    // The id a reference reaches: an alias's sub-asset, its entry when of is empty, else id itself.
    [[nodiscard]] AssetId resolve(AssetId id) const noexcept;
    [[nodiscard]] bool has_aliases() const noexcept;
    // Every alias id `value` names (16 hex digits anywhere in it), each once, in order of appearance.
    void collect_aliased(const core::json::Value& value, std::vector<AssetId>& out) const;
    ManifestEntry& add(ManifestEntry entry) JAGE_LIFETIMEBOUND;           // id must be new
    void move(AssetId id, std::string_view path);       // the entry's source is at `path` now
    // The entries of a sealed part of the manifest (part_files) after the clear ones, all parts' in path order; an id or path (ASCII case folded on macOS and Windows) it shares with them refuses the whole part.
    [[nodiscard]] bool add_part(std::string_view file, std::string& error);
    bool remove(AssetId id);                            // explicit prune
    std::size_t remove(std::span<const AssetId> ids);   // how many of them it had
    void touch(AssetId id);                             // marks every field of the entry as this process's (overrides concurrent edits of that entry)
    void refresh_part_indices();                        // rebuilds alias and sub-asset indices after mutations through mutable find()
    [[nodiscard]] static core::json::Value to_json(const ManifestEntry& e);
    [[nodiscard]] static bool from_json(const core::json::Value& v, ManifestEntry& e);
    // Entries every look-up by id or path of any manifest has compared so far, for the lookup cost tests.
    [[nodiscard]] static std::uint64_t entries_compared() noexcept;

private:
    std::string file_;
    std::string default_licence_ = "proprietary";
    bool dirty_header_ = false;
    ManifestEntries entries_;
    std::size_t parts_ = 0;  // the last entries of entries_ came from parts (add_part)
    SharedIndex ids_, paths_;  // positions in entries_ by id and by path_key
    SharedIndex aliases_, subassets_index_;  // positions in entries_ by alias id and sub-asset id
    std::size_t alias_count_ = 0;
    bool extra_indexed_ = true;
    void set_entries(std::vector<ManifestEntry> entries);
    [[nodiscard]] bool read(std::string_view file);
    std::shared_ptr<const Manifest> whole_;  // as a mounted build's file gave it: the next load of that file shares it while any copy lives
    [[nodiscard]] std::size_t position(AssetId id) const noexcept;
    struct Loaded {  // the entries as loaded or saved last
        std::map<std::string, std::string, std::less<>> omitted_shaders;
        std::vector<core::json::Value> values;
        std::vector<AssetId> ids;
        core::MemoryShare held = core::MemoryShare(asset_index_bytes());
    };
    void set_loaded(Loaded loaded);
    std::shared_ptr<const Loaded> loaded_ = std::make_shared<const Loaded>();
    std::shared_ptr<const std::vector<IdClash>> clashes_ = std::make_shared<const std::vector<IdClash>>();
    std::vector<AssetId> touched_;  // entries every field of which counts as this process's
    std::vector<AssetId> removed_;
    std::string disk_state_;  // size and time of the file as last loaded or saved
    std::uint64_t disk_hash_ = 0;
    bool merged_foreign_ = false;  // the last save() found a file this object had not seen
    void note_disk(std::string_view text);
    // The file's entries with this process's changes since load laid over them field by field.
    void merge_onto(const std::vector<ManifestEntry>& disk, const std::vector<core::json::Value>& disk_raw, const platform::ResolvedRoot* project, std::vector<ManifestEntry>& merged) const;
};
// Asset manifests and index files this process has parsed: a start of a built game parses one of each, whoever asks for them (manual 26, "Startup").
[[nodiscard]] std::uint64_t asset_lists_read() noexcept;
// While one lives, the parsed lists of a mounted build stay for the next reader after the last one closed; a start holds one until its game runs.
class ListsHold {
public:
    ListsHold();
    ~ListsHold();
    ListsHold(const ListsHold&) = delete;
    ListsHold& operator=(const ListsHold&) = delete;
};
// The first id two entries or sub-assets share in `entries` as "<id> is the id of <a> and of <b>"; empty when every id is one asset's.
[[nodiscard]] std::string duplicate_manifest_id(const ManifestEntries& entries);

// `assets/<relative>` checked below the project's resolved root right before a file call (manual 10, "Paths of assets").
[[nodiscard]] bool project_file(const platform::ResolvedRoot& project, std::string_view relative, std::string& full, std::string& error, platform::PathRefusal* why = nullptr);
// The project's assets.manifest.json, checked the same way.
[[nodiscard]] bool manifest_file(const platform::ResolvedRoot& project, std::string& full, std::string& error);
// `<root>/<relative>`, then `<root>/sealed/<pack>/<relative>` for every pack of platform::sealed_parts: the files a reader of one list merges (manual 28, "Sealed parts").
[[nodiscard]] std::vector<std::string> part_files(std::string_view root, std::string_view relative);
// Adds every manifest part of `root` whose pack `taken` lacks and appends its pack to `taken`; false names the first part refused, the others still added.
[[nodiscard]] bool add_manifest_parts(std::string_view root, Manifest& manifest, std::vector<std::string>& taken, std::string& error);
namespace detail {
// A frame owner watches just the imports its operation requested. Readers run under the database's read lock.
struct ImportWait {
    using Resume = std::function<void(bool)>;
    struct Flight {
        std::vector<Resume> readers;
        std::string error;
        std::atomic<bool> done{false};
        void finish(std::string reason) {
            error = std::move(reason);
            for (auto& read : readers) read(error.empty());
            readers.clear();
            done.store(true, std::memory_order_release);
        }
    };
    Resume resume;
    std::shared_ptr<void> lifetime;  // a temporary database must outlive the reader lock
    std::vector<std::shared_ptr<Flight>> sources;
    bool requested() const { return !sources.empty(); }
    bool ready() const {
        for (const auto& source : sources) if (!source->done.load(std::memory_order_acquire)) return false;
        return true;
    }
    std::string failure() const {
        for (const auto& source : sources)
            if (source->done.load(std::memory_order_acquire) && !source->error.empty()) return source->error;
        return {};
    }
    inline static thread_local ImportWait* current = nullptr;
    struct Watch {
        ImportWait* previous = current;
        explicit Watch(ImportWait& wait) { current = &wait; }
        ~Watch() { current = previous; }
    };
};
inline std::atomic<void (*)(std::string_view)> import_pause{nullptr};

struct SessionState;  // of DerivationCache::UseSession
void count_list_read() noexcept;  // of asset_lists_read
void keep_list(std::shared_ptr<const void> list);  // while a ListsHold lives
// Test seam invoked in Database::save() after releasing records_mutex_ and before taking index_write_mutex_.
void set_save_index_pause(void (*fn)(void*), void* user);
// The same in a lookup-path import, before its record is merged into index.json.
void set_merge_index_pause(void (*fn)(void*), void* user);
// Test seam invoked in Database::open() after it read the sealed parts and before its mount watcher registers.
void set_open_parts_pause(void (*fn)(void*), void* user);
}  // namespace detail
// project_file, then ResolvedRoot::write_file (folder handles from the root), so a swap after the check cannot lead out.
[[nodiscard]] bool write_project_file(const platform::ResolvedRoot& project, std::string_view relative, std::span<const std::uint8_t> data, std::string& error, platform::PathRefusal* why = nullptr, bool make_folders = false);
// manifest_file, then the same write.
[[nodiscard]] bool write_manifest_file(const platform::ResolvedRoot& project, std::string_view text, std::string& error);

// The key Resources.Load takes: the path below the outermost Resources folder without extension; empty outside.
[[nodiscard]] std::string resource_key(std::string_view path);

// One warning per document and process naming the old and the new name of every alias in `ids` (from collect_aliased); false when it was said already or `ids` holds none.
bool warn_aliased_references(const Manifest& manifest, std::string_view document, std::span<const AssetId> ids);

// Importers: by extension, with a version that keys every intermediate they produce.
enum class Kind : std::uint8_t { Unknown, Model, Texture, Audio, Font, Vector, Document, Source, Other };
struct Issue { AssetId id; std::string path; std::string reason; };
struct ImportInput {
    AssetId id;
    std::string path;             // absolute source path
    std::string relative;         // relative to assets/
    core::Sha256 content_hash;
    std::span<const std::uint8_t> bytes;
    const core::json::Value* settings = nullptr;
    std::string intermediate_dir; // where to write intermediate files (cache/intermediate/<hash>/)
};
struct DependencyObservation {
    std::string path;  // project-relative path matching dependencies
    enum class Mode : std::uint8_t { Content, Presence } mode = Mode::Content;
    bool present = false;
    core::Sha256 hash;  // SHA-256 of the exact bytes read when mode == Content && present
};
struct ImportOutput {
    Kind kind = Kind::Other;
    std::vector<std::string> files;        // intermediate files written, relative to intermediate_dir
    std::vector<std::string> subassets;    // names; ids derive from the parent id
    std::vector<std::pair<std::string, std::string>> renamed;  // a sub-asset name an earlier importer version gave and the name it has now
    std::vector<std::string> dependencies; // other source paths (relative) this import read
    std::vector<DependencyObservation> dependency_hashes;  // exact dependency bytes or presence observed during import
    bool dependency_read_failed = false;   // a found dependency vanished or failed to read during import
    core::json::Value metadata;            // importer-specific, lands in the database index
    std::vector<std::string> warnings;     // the import ran with something missing (a texture): an issue of the asset, kept in metadata "warnings"
    std::string error;                     // non-empty: the import failed, a placeholder shows
};
using ImportFn = std::function<void(const ImportInput&, ImportOutput&)>;
using DependenciesFn = std::vector<std::string> (*)(std::string_view relative);
struct Importer {
    std::string name;
    std::vector<std::string> extensions;  // lowercase, with the dot
    std::uint32_t version = 1;
    Kind kind = Kind::Other;
    ImportFn fn;
    DependenciesFn dependencies = nullptr;    // the files an import of this path reads besides its source, present or not: they key the first import before it has run
    bool path_in_key = false;                 // the project-relative path is an input of the import (a name taken from the file name)
    std::vector<std::string> settings_files = {};  // file names, anywhere in the assets folder, that only configure imports: dependencies, never assets
    std::uint32_t (*key_version)(const core::json::Value* settings, std::string_view path) = nullptr;  // not 0: a version of what these settings and the name make, mixed into the import key
    std::uint32_t (*path_key_version)(std::string_view path) = nullptr;         // the same for what the path alone decides, for an importer without key_version
};
// The importer's key_version for these settings and this path; 0 without a hook.
[[nodiscard]] std::uint32_t import_key_version(const Importer& importer, const core::json::Value* settings, std::string_view path = {}) noexcept;
// The mark of a published intermediate, part of every import key: another container never answers for this one.
inline constexpr std::string_view kIntermediateMark = "JAGEIMP1";
// The key of an import: source, importer, version, settings, the key_version when not 0, and the path when the importer names it or key_version is not 0.
[[nodiscard]] core::Sha256 import_key(const Importer& importer, const core::Sha256& content, const core::json::Value& settings, std::string_view path);
void register_importer(Importer importer);
// A material or skybox document: `.material.json`, `.skybox.json`.
[[nodiscard]] bool is_material_path(std::string_view path) noexcept;
// What the renderer adds to a material's import: a warning per name its shader does not know, the files read as dependencies (manual 15,
// "Names a shader does not know"). `version` changes with the names; it is the document importer's key_version for these paths.
using MaterialFileCheck = void (*)(const core::json::Value& material, const ImportInput& input, ImportOutput& out);
void register_material_file_check(MaterialFileCheck check, std::uint32_t (*version)()) noexcept;
[[nodiscard]] MaterialFileCheck registered_material_file_check() noexcept;
[[nodiscard]] std::uint32_t material_file_check_version() noexcept;  // 0 without a check
// A stylesheet or a file that can hold markup: `.uss`, `.uxml`, `.xml`, in any case.
[[nodiscard]] bool is_ui_text_path(std::string_view path) noexcept;
// What the UI adds to the import of such a file: a warning per line that has no effect (manual 13, "A fault in a sheet").
// `version` changes with what the parsers read and is the key_version of these paths.
using UiTextCheck = void (*)(const ImportInput& input, ImportOutput& out);
void register_ui_text_check(UiTextCheck check, std::uint32_t (*version)()) noexcept;
[[nodiscard]] UiTextCheck registered_ui_text_check() noexcept;
[[nodiscard]] std::uint32_t ui_text_check_version() noexcept;  // 0 without a check
void register_basic_importers();  // documents and sources; `Database::open` calls it, other modules add theirs
[[nodiscard]] bool engine_reads_ending(std::string_view ending);  // whether one of those importers lists it, as ".png", or the engine names its own files so, as ".material.json"
[[nodiscard]] const Importer* importer_for(std::string_view path) noexcept;
// True when no importer lists the file's extension and the raw importer takes it (a typo such as `model.glbb` ends here).
[[nodiscard]] bool tracked_by_fallback(std::string_view path) noexcept;
// The names the scan leaves out unless `assets/.ignore` says otherwise (manual 10, "Ignored files").
[[nodiscard]] std::span<const std::string_view> default_ignored_names() noexcept;
// A name or project-relative path against one pattern: `*` and `?`, ASCII case folded; a pattern with a slash matches the path, one without the name.
[[nodiscard]] bool ignore_matches(std::string_view pattern, std::string_view relative) noexcept;
[[nodiscard]] std::span<const Importer> importers() noexcept;

// A derivation is keyed by every input hash, the tool version and the target settings.
struct DerivationKey {
    core::Sha256Stream stream;
    void input(std::string_view name, const core::Sha256& hash) { stream.update(name); stream.update(std::span<const std::uint8_t>(hash.bytes.data(), hash.bytes.size())); }
    void input(std::string_view name, std::string_view value) { stream.update(name); stream.update(value); }
    void input(std::string_view name, std::uint64_t value) { stream.update(name); stream.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&value), 8)); }
    [[nodiscard]] core::Sha256 finish() { return stream.finish(); }
};
// How a project reaches its cache server: URL, bearer token, a pinned certificate and the two waits of a request.
struct CacheServerClient {
    std::string url;       // empty: no server
    std::string token;     // sent as "Authorization: Bearer"; empty: none
    std::string tls_pin;   // lowercase hex SHA-256 of the server certificate; empty: the system trust store decides
    int connect_timeout_ms = 3000;   // a server that has not connected (https: handshaken) by then is unreachable for 30 s; below 1: the default
    int request_timeout_ms = 30000;  // a connection silent for this long fails the request; below 1: the default
    int shader_timeout_ms = 3000;    // the whole request for one compiled shader, connecting included (manual 07, "The shared cache")
};
// What one request to the server may take; a derivation's by default, whose size nobody knows before.
struct RemoteLimits {
    int total_ms = 0;  // the whole request; over it the server is left alone, as after any answer but the entry or a quick "not there"; 0: http::small_answer_deadline
    std::uint64_t max_bytes = std::uint64_t{4} << 30;
    const std::atomic<bool>* stop = nullptr;  // true gives the request up, which says nothing about the server
};
// A fingerprint as lowercase hex without separators ("AA:BB:..." is accepted).
[[nodiscard]] std::string normalize_fingerprint(std::string_view text);
// cache-server.txt: the first line is the URL, "pin <hex>" pins the certificate, "connect-timeout <ms>", "request-timeout <ms>" and "shader-timeout <ms>" set the waits
// (a value that is not a whole number of at least 1 is ignored); '#' lines are comments.
[[nodiscard]] CacheServerClient parse_cache_server_file(std::string_view text);
// The server a project uses: its own cache-server.txt when it has one (an empty file means none), else the machine's,
// JAGE_CACHE_SERVER (the same lines; off for none) or <user data>/JAGE/cache-server.txt; without any, no server.
[[nodiscard]] CacheServerClient cache_server_for_project(std::string_view root, std::string_view user_data_dir = {});
// The token from JAGE_CACHE_TOKEN, else the first line of <user data>/JAGE/cache-token; never in the project.
[[nodiscard]] std::string cache_token_from_environment();
// The bound of a project's derivation cache without settings.cache.derivation_max_bytes (0 there: none): 7.6 GiB (manual 10, "What a project uses").
inline constexpr std::uint64_t kDefaultDerivationCacheMaxBytes = std::uint64_t{7782} << 20;
// For a cache whose opener names no bound: that of the project the folder `<root>/cache/derived` lies in, 4 GiB in any other folder.
inline constexpr std::uint64_t kProjectDerivationBound = ~std::uint64_t{0};
// Parses a byte size: plain integer or K/M/G/T suffix ("512M", "4G"); returns false on overflow or malformed text.
[[nodiscard]] bool parse_byte_size(std::string_view text, std::uint64_t& out) noexcept;
// Reads settings.cache.derivation_max_bytes from <root>/project.json; returns kDefaultDerivationCacheMaxBytes when unset or invalid.
[[nodiscard]] std::uint64_t derivation_cache_max_bytes_for_project(std::string_view root);

// A built game's content mounted at `mount_root` was derived under `config` (identity.fp_config; empty: built before the id).
void set_pack_fp_config(std::string_view mount_root, std::string_view config);
void forget_pack_fp_config(std::string_view mount_root);

// Work done inside derivations, which a waiter takes as progress (manual 26, "The spawn hold").
void note_derivation_work() noexcept;
[[nodiscard]] std::uint64_t derivation_work() noexcept;

// A project's derived data on disk and what of it the last sessions used, read from the disk alone (jage doctor); `read`: the folder reads, or none is there.
struct DerivationCacheUse {
    std::uint64_t entries = 0, bytes = 0, used_entries = 0, used_bytes = 0;
    std::uint64_t limit = 0, free_bytes = 0;  // free_bytes only when `low_disk`
    bool low_disk = false, read = false;
};
[[nodiscard]] DerivationCacheUse derivation_cache_use(std::string_view root);

class DerivationCache {
public:
    // What one start, build or editor's session uses of this cache. It stands in a list beside the entries, so no eviction of this or another
    // process takes what the project's last sessions used (manual 10, "What a project uses").
    class UseSession {
    public:
        struct Use {
            std::uint64_t entries = 0, bytes = 0;            // of this session
            std::uint64_t kept_entries = 0, kept_bytes = 0;  // of the last sessions together, this one with them
            std::uint64_t limit = 0;                         // the cache's bound, 0 for none
            std::uint64_t made = 0, thrown_before = 0;       // entries made until started(), and those of them an eviction had thrown away before
            double made_seconds = 0;                         // wall time in which one of them was in the making
            [[nodiscard]] bool over() const noexcept { return limit != 0 && kept_bytes > limit; }
        };
        // `kind` names what runs and on what: a session takes the place of an older one of its kind. `tells`: a set over the bound is a Warning, once.
        UseSession(DerivationCache& cache, std::string_view kind, bool tells = true);
        ~UseSession();
        UseSession(const UseSession&) = delete;
        UseSession& operator=(const UseSession&) = delete;
        // The start is through: a job writes the list, which counts as a whole session's from then on, and hands the numbers to `told`.
        void started(std::function<void(const Use&)> told = {});
        void tick();   // as often as once a frame: a job writes what was used since the last one
        [[nodiscard]] std::int64_t quiet_ns() const noexcept;  // since the last entry this session had not used before
        Use finish();  // waits for the jobs and writes the rest; the cache still stands
        [[nodiscard]] static std::string made_text(const Use& use);  // "derived in this start: 12 entries in 3.4 s, 12 of them thrown away before"
        [[nodiscard]] static std::string over_text(const Use& use);  // what a set over the bound asks the person to do, in one line
    private:
        std::shared_ptr<detail::SessionState> state_;
        bool ended_ = false;
    };
    // Holds pinned derivation keys (or the whole cache when hold_all is true) against eviction for a running build or player.
    class PinScope {
    public:
        // `make_folder`: a project without a cache folder yet gets one, so other processes see the hold.
        explicit PinScope(DerivationCache& cache, bool hold_all = false, bool make_folder = false);
        ~PinScope();
        PinScope(const PinScope&) = delete;
        PinScope& operator=(const PinScope&) = delete;
        void pin(const core::Sha256& key);
        void release();
    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
    // The whole cache held while a world plays in a window: its lock file is made, and removed with the eviction, on jobs, so no frame waits
    // for the disk. The cache outlives it and waits for those jobs at its own end.
    class PlayHold {
    public:
        explicit PlayHold(DerivationCache& cache);
        ~PlayHold();
        PlayHold(const PlayHold&) = delete;
        PlayHold& operator=(const PlayHold&) = delete;
    private:
        struct State;
        DerivationCache& cache_;
        std::shared_ptr<State> state_;
    };
    void finish_holds();  // waits for the jobs of the play holds

    explicit DerivationCache(std::string_view directory, std::string_view server_url = {}, std::uint64_t max_bytes = kProjectDerivationBound);
    DerivationCache(std::string_view directory, CacheServerClient server, std::uint64_t max_bytes = kProjectDerivationBound, bool only_reads = false);
    ~DerivationCache();
    DerivationCache(const DerivationCache&) = delete;
    DerivationCache& operator=(const DerivationCache&) = delete;
    // Removes the hold files of processes that have ended (their lock can be taken); every constructor does this once. Returns how many.
    std::size_t reclaim_holds_of_ended_processes();
    // Removes this process's hold files without running destructors, for a path that ends the process at once (the quit watchdog).
    static void remove_process_hold_files() noexcept;
    [[nodiscard]] std::string path_of(const core::Sha256& key) const;
    [[nodiscard]] bool first_missing_report(const core::Sha256& key);
    [[nodiscard]] bool has(const core::Sha256& key) const;
    // Checks for a local entry and marks a writable hit used in LRU order and modification time without reading its bytes.
    [[nodiscard]] bool touch(const core::Sha256& key) const;
    [[nodiscard]] bool read_range(const core::Sha256& key, std::uint64_t offset, std::size_t count, std::vector<std::uint8_t>& out) const;
    [[nodiscard]] bool read(const core::Sha256& key, std::vector<std::uint8_t>& out) const;  // local, then the server (stored locally on a hit)
    [[nodiscard]] bool write(const core::Sha256& key, std::span<const std::uint8_t> bytes);   // local, then uploaded to the server
    // Produces on a miss and stores the output under the key; false when the producer failed.
    [[nodiscard]] bool derive(const core::Sha256& key, const std::function<bool(std::vector<std::uint8_t>&)>& produce, std::vector<std::uint8_t>& out);
    // The server alone, no local copy; remote_allowed: a server is named and not left alone after a failure.
    [[nodiscard]] bool remote_allowed() const;
    [[nodiscard]] bool read_remote(const core::Sha256& key, std::vector<std::uint8_t>& out, const RemoteLimits& limits = {}) const;
    [[nodiscard]] bool write_remote(const core::Sha256& key, std::span<const std::uint8_t> bytes, const RemoteLimits& limits = {}) const;
    [[nodiscard]] std::uint64_t max_bytes() const noexcept;
    void set_max_bytes(std::uint64_t max_bytes);
    [[nodiscard]] std::uint64_t bytes() const;
    [[nodiscard]] std::uint64_t entry_count() const;
    [[nodiscard]] std::uint64_t evictions() const noexcept { return evictions_.load(std::memory_order_acquire); }
    std::uint64_t evict();
    // `left`: files in use or not removable. `held`: a running build or player holds the whole cache, so nothing went.
    struct Cleared { std::uint64_t entries = 0, bytes = 0, left = 0; bool held = false; };
    // Removes every local entry nothing holds, and the folders `beside` with them; a build that begins meanwhile finds none of it.
    Cleared clear(std::span<const std::string> beside = {});
    void pin(const core::Sha256& key);
    void unpin(const core::Sha256& key);
    [[nodiscard]] std::uint64_t hits() const noexcept { return hits_; }
    [[nodiscard]] std::uint64_t misses() const noexcept { return misses_; }
    [[nodiscard]] std::uint64_t server_hits() const noexcept { return server_hits_; }
    [[nodiscard]] std::string_view server_url() const noexcept JAGE_LIFETIMEBOUND { return server_.url; }
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }  // below a read-only mount: derive keeps what it makes in memory
    // A key built in relaxed code, hashed with this cache's floating-point configuration (manual 10, "Floating-point configuration").
    [[nodiscard]] core::Sha256 relaxed_key(const core::Sha256& key) const;
    // The configuration relaxed keys carry: a built game's packs name their producer's, every other cache core::fp_config_id().
    [[nodiscard]] std::string fp_config() const;
    // True when the configuration is a manifest's: relaxed entries are then never uploaded.
    [[nodiscard]] bool manifest_fp_config() const;
    // Salts relaxed keys with a producer's configuration, as a built game's packs do (empty: no salt, a build from before the id).
    void set_manifest_fp_config(std::string config);
    [[nodiscard]] bool write_failed() const noexcept { return write_failed_.load(std::memory_order_acquire); }  // an entry did not get into the folder
    [[nodiscard]] bool closed() const noexcept { return closed_.load(std::memory_order_acquire); }              // the folder takes no file at all: nothing is stored any more
    [[nodiscard]] const std::string& directory() const noexcept JAGE_LIFETIMEBOUND { return dir_; }
    // The entries `directory` did not take in this process, whichever cache over it asked: sounds, clips and worlds open caches of their own.
    [[nodiscard]] static std::uint64_t lost_entries(std::string_view directory);
private:
    void note_write_failed(bool closes, const std::string& full = {}) const;  // said once a folder
    struct Entry { std::uint64_t size = 0, tick = 0; std::int64_t modified_ns = 0; std::uint32_t readers = 0; };
    struct Orphan { std::string hex; std::uint64_t size = 0; };
    void warn_server(const std::string& reason, const char* what) const;
    void server_failed(int status, const char* what) const;  // warns once; an unreachable server is left alone for a while
    [[nodiscard]] bool token_over_plain_http() const;
    [[nodiscard]] bool check_writable_locked() const;
    void ensure_indexed_locked() const;
    void sync_disk_locked() const;
    bool acquire_reader(const std::string& hex) const;
    void release_reader(const std::string& hex) const;
    void record_local_locked(const std::string& hex, std::uint64_t size) const;
    void retry_orphans_locked() const;
    [[nodiscard]] bool manifest_config(std::string& out) const;
    void forget_orphan_locked(const std::string& hex) const;
    std::uint64_t evict_locked(const std::string& keep_hex, std::uint64_t room = 0) const;  // `room`: bytes about to come
    [[nodiscard]] std::uint64_t bound_locked() const;
    [[nodiscard]] bool low_disk_locked(std::uint64_t coming) const;
    [[nodiscard]] bool room_for(const std::string& hex, std::uint64_t size, std::string& why) const;
    [[nodiscard]] bool whole_held_locked(std::set<std::string>& pinned, bool gated) const;
    std::string dir_;
    std::string hold_dir_key_;
    CacheServerClient server_;
    bool refused_ = false;  // a token with a plain http URL to another machine: no request is made
    bool read_only_ = false;  // the directory lies below a read-only mount (a built game's packs), or its owner only reads: nothing is stored
    std::string read_only_root_;
    bool manifest_set_ = false;
    std::string manifest_fp_config_;
    std::unordered_set<std::string> reported_missing_;
    mutable std::unordered_set<std::string> relaxed_hex_;  // relaxed keys of a cache with a manifest configuration: never uploaded
    mutable std::mutex mutex_;
    mutable std::unordered_map<std::string, Entry> index_;
    mutable std::map<std::uint64_t, std::string> by_tick_;
    mutable std::unordered_map<std::string, std::uint32_t> pins_;
    mutable std::vector<Orphan> orphans_;
    mutable std::set<std::string> own_locks_;
    std::unique_ptr<jobs::Counter> holds_;  // the jobs of the play holds
    mutable bool indexed_ = false;
    mutable bool writable_checked_ = false;
    mutable bool writable_ = false;
    mutable std::uint64_t tick_ = 0;
    mutable std::uint64_t bytes_ = 0;
    mutable std::uint64_t max_bytes_ = kProjectDerivationBound;
    mutable std::uint64_t low_bytes_ = ~std::uint64_t{0};  // what the cache held when its disk came under the floor
    mutable std::atomic<std::uint64_t> hits_{0}, misses_{0}, server_hits_{0}, evictions_{0};
    mutable std::atomic<std::int64_t> down_until_ns_{0};
    mutable std::atomic<bool> warned_{false};
    mutable std::atomic<bool> uploads_off_{false};  // an upload failed: no more uploads, reads go on
    mutable std::atomic<bool> write_failed_{false}, closed_{false};
};

// What a tool such as the character cook reported for an asset: kept in the index, replaced by the tool's next report (manual 10, "Tool issues").
struct ToolIssues {
    std::string tool;
    std::vector<std::string> reasons;
    bool operator==(const ToolIssues&) const = default;
};

struct AssetRecord {
    AssetId id;
    std::string path;          // relative
    Kind kind = Kind::Unknown;
    core::Sha256 content_hash;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    std::int64_t changed_ns = 0;  // the source's change time when the hash was read or the record first met one, 0 for none
    bool stamp_settled = false;  // the hash was read after the volume's clock passed the stamp by kStampSettleNs: equal size and stamp are trusted
    std::uint32_t importer_version = 0;
    std::uint32_t key_version = 0;  // the importer's key_version the last import ran under
    std::string import_settings;  // the manifest settings the last import ran under (JSON text); empty and unknown in an index from before
    bool import_settings_known = false;
    std::string intermediate_dir;
    std::vector<std::string> intermediate_files;
    std::vector<std::string> dependencies;  // other sources (relative) the import read or names; a change to one re-imports this asset
    std::vector<SubAsset> subassets;
    core::json::Value metadata;
    std::vector<ToolIssues> tool_issues;  // by tool name, none empty
    bool imported = false;     // false: placeholder (missing, failed, or in flight)
    bool in_flight = false;
    std::string error;
    std::optional<std::uint32_t> rebases_from;  // the importer version its placed copies stand at, while they wait to be moved along: the index names it, so a program that ends before runs the import again
    bool missing_intermediates = false;  // observed on disk, never taken from the index
};
// Rebased: a model's import rebased its roots and the placed copies in scenes and prefabs on disk moved along (manual 10).
// `rewrites`: the project's files that rebase wrote, with their file_hash before and after.
struct FileRewrite { std::string path; std::uint64_t before = 0, after = 0; };
struct ChangeEvent { enum Type : std::uint8_t { Added, Modified, Removed, Imported, Failed, Rebased } type; AssetId id; std::string path; std::vector<FileRewrite> rewrites{}; };

// An id the index gave a source before the manifest named it another (manual 10, "Index and manifest"): references to it are stale.
struct ReplacedId { AssetId was; AssetId now; std::string path; std::vector<SubAsset> subassets; };  // subassets: the names under their former ids

// Who asked for an asset lookup (manual 10): passed down at lookup sites so a missing-asset warning names the requester.
struct AssetRequester {
    enum class Kind : std::uint8_t { Unknown, Component, Material, Script, Engine };
    Kind kind = Kind::Unknown;
    std::string_view document;   // scene or prefab document (Component), material asset (Material), subsystem (Engine)
    std::string_view entity;     // entity name or id (Component)
    std::string_view component;  // component type (Component)
    std::string_view field;      // field name (Component), texture slot (Material), C# member (Script), detail (Engine)

    [[nodiscard]] constexpr bool known() const noexcept { return kind != Kind::Unknown; }
    [[nodiscard]] std::string describe() const;

    [[nodiscard]] static constexpr AssetRequester component_field(std::string_view doc, std::string_view ent, std::string_view comp, std::string_view fld) noexcept {
        return {Kind::Component, doc, ent, comp, fld};
    }
    [[nodiscard]] static constexpr AssetRequester material_slot(std::string_view mat, std::string_view slot) noexcept {
        return {Kind::Material, mat, {}, {}, slot};
    }
    [[nodiscard]] static constexpr AssetRequester script(std::string_view member) noexcept {
        return {Kind::Script, {}, {}, {}, member};
    }
    [[nodiscard]] static constexpr AssetRequester engine(std::string_view subsystem, std::string_view detail = {}) noexcept {
        return {Kind::Engine, subsystem, {}, {}, detail};
    }
};

// Whether a poll may give a source new to the manifest an entry and an id (manual 10, "Listing").
enum class Listing : std::uint8_t { Assign, Refuse };

// What a pass reads of a source whose size and stamp equal its record's (manual 10, "Watched folder"): the editor's poll
// reads unsure records under a byte budget, a scan reads every unsure one, a verifying scan reads every source.
enum class ScanMode : std::uint8_t { Stamps, Unsure, Verify };
// A pass of the editor's poll reads unsure sources up to this many bytes; the first of a pass is read whatever its size.
inline constexpr std::uint64_t kPollVerifyBytes = std::uint64_t{32} << 20;
struct UnsurePending { std::size_t count = 0; std::uint64_t bytes = 0; };
// Stands in for the wall, monotonic and volume clocks of a database in tests; 0 leaves that clock real.
struct ClockSeam { std::int64_t wall_ns = 0; std::int64_t monotonic_ns = 0; std::int64_t volume_ns = 0; };

// A file or a folder below assets/ and its path after a move; a read of one source by another through its file path.
// `path` after `moves`: below a moved folder too, else unchanged.

// A project's asset database; imports run on the job system and are applied on the polling thread.
// A source or a folder of them that has another place now, both below assets/.
struct SourceMove { std::string from, to; };
// Where a path lies after the moves, itself when none takes it along.
[[nodiscard]] std::string moved_path(std::span<const SourceMove> moves, std::string_view path);

class Database {
public:
    using Published = SharedList<std::shared_ptr<const AssetRecord>, 64>;
    explicit Database(std::string_view project_root);
    // The project's resolved root, shared with its Project (manual 10); root() stays the folder as opened.
    explicit Database(std::shared_ptr<const platform::ResolvedRoot> project_root);
    ~Database();
    [[nodiscard]] bool open();                 // loads the manifest and the stamp index, scans without importing
    // Before open(): read no package, so a lock the reader refuses leaves the project's own assets open and the package entries as they are.
    void skip_packages() noexcept { skip_packages_ = true; }
    // Before open(): this object writes nothing below the project: no import runs, and no index, derivation or lock is stored.
    void only_reads() noexcept { only_reads_ = true; }
    // Reads the packages from now on, at once and in every poll after; false with package_refusal() set when the reader refuses them.
    [[nodiscard]] bool mount_packages();
    [[nodiscard]] std::string_view root() const noexcept JAGE_LIFETIMEBOUND { return root_; }
    [[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> resolved_root() const noexcept { return resolved_; }
    [[nodiscard]] const platform::ResolvedRoot& project() const noexcept { return *resolved_; }
    [[nodiscard]] std::string assets_dir() const;
    [[nodiscard]] std::string cache_dir() const;
    // project_file on this database's project: the full path of `assets/<relative>` for one file call.
    [[nodiscard]] bool file(std::string_view relative, std::string& full, std::string& error, platform::PathRefusal* why = nullptr) const;
    // file() without its error for one file call: empty when refused, so that call fails as on a missing file.
    [[nodiscard]] std::string checked_file(std::string_view relative) const;
    [[nodiscard]] bool package_asset(std::string_view path) const;
    // Tool-thread only: direct mutable manifest without locking; concurrent readers, and every reader of a database over a mount that grows, use manifest_snapshot() or resolve_id().
    [[nodiscard]] Manifest& manifest() noexcept JAGE_LIFETIMEBOUND { return manifest_; }
    [[nodiscard]] std::shared_ptr<const Manifest> manifest_snapshot() const;
    [[nodiscard]] bool set_entry_settings(AssetId id, core::json::Value settings);
    // Both as an undo gives them back: the settings and the former names of its sub-assets.
    [[nodiscard]] bool set_entry_import(AssetId id, core::json::Value settings, std::vector<SubAssetAlias> aliases);
    // set_entry_settings with the sub-asset `from` renamed `to`: an alias keeps `from`'s id reaching `to`, and aliases of `from` follow it;
    // false, changing nothing, when an alias named `to` reaches another sub-asset than `from`.
    [[nodiscard]] bool rename_subasset(AssetId id, core::json::Value settings, std::string_view from, std::string_view to);
    [[nodiscard]] bool set_entry_missing(AssetId id, bool missing);
    [[nodiscard]] AssetId resolve_id(AssetId id) const noexcept;
    [[nodiscard]] DerivationCache& derivations() noexcept JAGE_LIFETIMEBOUND { return *derivations_; }
    [[nodiscard]] bool read_only_content() const;  // a mounted tree or a cache nobody writes
    // Once open: a session that lists what this database's cache is used for until the database goes; none for a cache nobody writes.
    void begin_use(std::string_view kind);
    [[nodiscard]] DerivationCache::UseSession* use() const noexcept JAGE_LIFETIMEBOUND { return use_.get(); }

    // Assign (the default): a source new to the manifest gets an entry and an id. Refuse: such a source is left out whole. Set before the first poll or scan.
    void set_listing(Listing listing) noexcept { listing_.store(listing, std::memory_order_release); }
    // Sources below assets/ that no manifest entry names by path, sorted; walks the folder now.
    [[nodiscard]] std::vector<std::string> unlisted_sources() const;
    // The paths of the records of a kind, for any thread.
    [[nodiscard]] std::vector<std::string> paths_of(Kind kind) const;
    // Paths of entries whose source is not there, sorted. Here, in prune() and in take_entries() a source is there when every folder on its way
    // lists exactly its name, on a volume that ignores case too, or cannot be read.
    [[nodiscard]] std::vector<std::string> entries_without_source() const;
    // One watcher pass (ScanMode::Stamps); returns the number of events.
    std::size_t poll(bool write = true);  // `write` false: take_index_due() says when the index is to be written, for a caller under a lock a frame waits for
    void index_unwritten();  // the write take_index_due() asked for failed: it is due again
    [[nodiscard]] bool take_index_due();
    // The same pass in two parts: `walker` gives the look at the folder, its files and the records for any thread, and `poll` takes what it
    // found, unless another pass came between. What stands as its record says costs the pass nothing (manual 10, "Watched folder").
    struct SettingsStamp {
        bool present = false;
        std::uint64_t size = 0;
        std::int64_t modified_ns = 0, changed_ns = 0;
        bool settled = false;
        core::Sha256 hash;
        friend bool operator==(const SettingsStamp&, const SettingsStamp&) = default;
    };
    struct Walk {
        std::vector<std::pair<std::string, platform::FileInfo>> files;  // sorted by path, the packages' too
        std::vector<std::string> folders;
        std::vector<std::uint32_t> left;  // in `files`: new and changed sources past the walk's share, which the next one reads first
        // A source to look at: new, changed, to be verified, or one whose entry does not fit it. `readers`: the assets that read it when they imported.
        struct Source { std::uint32_t file = 0; bool read = false, settled = false; core::Sha256 hash; std::vector<std::uint8_t> bytes; std::string moved_from; std::vector<AssetId> readers; };  // `moved_from`: the path its entry names, when no file is there, or the name a new source had before a change of case
        struct Stray { std::string path, other; };  // a record whose entry has another id; `other`: the source its own id lists, when both files are there
        // not listed: there, but no entry names it and Listing::Refuse leaves it out; respelled: a file is there whose name differs in letter case or Unicode form only
        struct Gone { std::string path; bool listed = true, respelled = false; std::vector<AssetId> readers; };
        struct Settings { std::string path; SettingsStamp now; bool changed = false; std::vector<AssetId> readers; };
        std::vector<std::vector<std::string>> together;  // files of texture sets whose imports end as one
        std::vector<Source> sources;
        std::vector<Gone> gone;
        std::vector<Settings> settings;

    private:
        friend class Database;
        bool named = false;                                   // this walk looked at `only`, files and folders, and nothing else
        std::vector<std::string> only;
        std::uint64_t pass = 0, serial = 0, settings_asked = 0;  // the passes, the imports applied and the settings asked for when it began
        std::shared_ptr<const std::atomic<bool>> stop;        // the share's: the pass that takes the walk ends early too
        core::Sha256 packages;                                // the packages as it read them; zero: the project has none
        bool refused = false;                                 // they do not read
        std::shared_ptr<const Manifest> manifest_was, manifest;  // this object's, and the same after a look at its file
        bool reloaded = false;                                // the file had changed: `manifest` holds its entries
        bool folders_moved = false;
        bool compared = false, first_look = false;            // the records' settings against their entries', and against their settings files
        std::vector<AssetId> misfits, again;                  // to import again: the record no longer fits; a file it read moved on while nothing watched
        std::vector<std::shared_ptr<const AssetRecord>> incomplete;
        std::size_t at_incomplete = 0;
        std::vector<AssetId> learnt;                          // the import ran under the entry's settings, which the index did not say
        std::vector<Stray> strays;
        bool strays_in_flight = false;
        struct Place { std::string licence; Provenance provenance; };
        std::unordered_map<std::string, Place> places;        // by folder of a source or an asset it names
        core::json::Value new_pictures;                       // the settings a picture no entry names starts with
        std::unordered_multimap<std::uint64_t, std::string> gone_content;  // records without a source that a read one may have been, by the first bytes of their hash
        UnsurePending unsure;                                 // what it leaves unread of the records nothing vouches for
        UnsurePending moved;                                  // of them the settled ones beside another change time
        std::vector<std::uint32_t> met;                       // in `files`: settled sources whose record has no change time yet
        std::map<std::string, std::optional<core::Sha256>> others;  // files its imports read that are no source of the project, as they are
        std::uint64_t held = 0;                               // of queued imports when it read
        std::size_t took = 0;                                 // new and changed sources read
        // how the pass takes it, and how far it has come
        ScanMode mode = ScanMode::Stamps;
        bool write = false, begun = false;
        std::size_t at_stray = 0, at_source = 0, at_gone = 0, at_settings = 0, at_misfit = 0, at_again = 0, at_learnt = 0, at_met = 0, at_together = 0;
    };
    // `stop` ends a walk early, whose result then goes into no pass; `bytes` and `sources` are the most it reads of what is new or changed,
    // less what queued imports hold; `failed`: the pass that takes the walk asks for every import that failed once more.
    struct WalkShare { std::shared_ptr<const std::atomic<bool>> stop; std::uint64_t bytes = ~std::uint64_t{0}; std::size_t sources = ~std::size_t{0}; bool failed = false; std::vector<std::string> only = {}; };
    [[nodiscard]] std::function<Walk()> walker(ScanMode mode = ScanMode::Stamps) const;
    [[nodiscard]] std::function<Walk()> walker(ScanMode mode, WalkShare share) const;
    // For an owner that polls again and again: the changed files of a texture set wait in its walks of ScanMode::Stamps until the program that writes
    // them has ended, and their imports are taken over in one step (manual 10, "A set that is being written"). A scan and walk_of never wait.
    void wait_for_sets(bool on) noexcept { waits_for_sets_.store(on, std::memory_order_release); }
    [[nodiscard]] bool sets_written() const noexcept;
    // Beside the frame, several times a second while sets_written(): the files a walk with WalkShare::only then takes, none while every set waits.
    [[nodiscard]] std::function<std::vector<std::string>()> set_look() const;
    // The walk of a step that knows what it wrote: these files and folders below assets/, there or gone, read on the calling thread.
    // A pass leaves every other source as the last one knew it.
    [[nodiscard]] Walk walk_of(std::vector<std::string> paths) const;
    // scan() for these files and folders alone: over when their imports are.
    void scan_of(const std::vector<std::string>& paths);
    std::size_t poll(Walk walk, bool write = true);
    static constexpr std::int64_t kNoEnd = INT64_MAX;
    // For a thread that must not wait: a turn ends once `budget_ns` is over, after a whole source, and poll_on() goes on with the pass, applies
    // imports that ended and starts those due. kNoEnd never runs out.
    std::size_t poll(Walk walk, bool write, std::int64_t budget_ns);
    std::size_t poll_on(std::int64_t budget_ns);
    [[nodiscard]] bool pass_open() const noexcept { return pass_open_.load(std::memory_order_acquire); }  // poll_on() has more to take or to start now
    [[nodiscard]] std::size_t imports_ended() const noexcept { return imports_ended_.load(std::memory_order_acquire); }  // that no pass has applied
    // The queued imports hold as many bytes, or are as many, as one share: a walk would read nothing now.
    [[nodiscard]] bool imports_full(const WalkShare& share) const noexcept { return imports_queued_now_.load(std::memory_order_acquire) >= share.sources || queued_bytes() >= share.bytes; }
    [[nodiscard]] std::uint64_t queued_bytes() const noexcept { return queued_bytes_.load(std::memory_order_acquire); }  // of sources read for imports that have not ended
    // New and changed sources the last walk found and left unread.
    [[nodiscard]] std::size_t sources_left() const noexcept { return sources_left_.load(std::memory_order_acquire); }
    // Whether a walk made now would read on: sources are left, and the last one read some or an import has made room since.
    [[nodiscard]] bool reads_on(const WalkShare& share) const noexcept { return sources_left() != 0 && !imports_full(share) && queued_bytes() < left_beside_.load(std::memory_order_acquire); }
    // Polls until no import is in flight (CLI, CI, tests); ScanMode::Verify reads and hashes every source.
    void scan(ScanMode mode = ScanMode::Unsure);
    // scan() in parts for a caller that must not wait: a walk of walker(ScanMode::Unsure), begin_scan with it, scan_ended now and then until
    // it is true, then saver()'s function on any thread while this object lives; the next pass takes the written manifest.
    void begin_scan(Walk walk, ScanMode mode = ScanMode::Unsure);
    // The same in turns, as poll() takes them; false when the walk is of no use (another pass came between, or the packages changed): walk again.
    [[nodiscard]] bool begin_scan(Walk walk, ScanMode mode, std::int64_t budget_ns);
    [[nodiscard]] bool scan_ended(std::int64_t budget_ns = kNoEnd);
    // save() for a caller that must not wait: takes the state here, the function writes it on any thread while this object lives.
    enum class Written : std::uint8_t { Both, Index };
    [[nodiscard]] std::function<bool()> saver(Written what = Written::Both);
    // For a caller that lets this object go next: imports still queued end undone and run again at the next open, no pass takes a result any more.
    void drop_queued_imports() noexcept { dropping_.store(true, std::memory_order_release); }
    // Unsure records the poll has not read yet: what the editor's background verify has left.
    [[nodiscard]] UnsurePending unsure_pending() const;
    void set_poll_verify_budget(std::uint64_t bytes) noexcept { poll_verify_budget_ = bytes; }
    // Every read of a source's bytes by this database, and every hash of them.
    [[nodiscard]] std::uint64_t sources_read() const noexcept { return sources_read_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t sources_hashed() const noexcept { return sources_hashed_.load(std::memory_order_acquire); }
    // Whether `record`'s source still holds its content, for a reader that does not scan (derived textures at bind): reads
    // only an unsure source and notes it when its stamp settles; read-only content is never read.
    [[nodiscard]] SourceMatch source_current(const AssetRecord& record, std::vector<std::uint8_t>* bytes_out = nullptr, core::Sha256* hash_out = nullptr, bool* read_out = nullptr);
    [[nodiscard]] std::size_t verified_notes() const;
    // Marks in cache/index.json what source_current verified, under cache/index.lock, unless an editor holds cache/editor.lock; true when written.
    bool save_settled();
    // The editor's claim on the project's index (cache/editor.lock), held until the database goes; true while held.
    bool hold_owner();
    void set_clock_seam(const ClockSeam* seam) noexcept { seam_.store(seam, std::memory_order_release); }
    // Ensures the stamp index loaded or the manifest's existing sources are indexed once in memory; writes nothing.
    void ensure_indexed();
    [[nodiscard]] bool idle() const noexcept;
    [[nodiscard]] std::size_t in_flight() const noexcept;
    // Imports finished since open: run here, or restored from the cache server.
    [[nodiscard]] std::size_t imports_run() const noexcept { return imports_run_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t imports_restored() const noexcept { return imports_restored_.load(std::memory_order_acquire); }
    [[nodiscard]] std::size_t imports_repaired() const noexcept { return imports_repaired_.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::string> missing_intermediates() const;  // project check, without importing
    // Incremented whenever a scan runs or an asset finishes importing (lets callers invalidate cached misses).
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_.load(std::memory_order_acquire); }
    // Manifest entries that had lost their sub-asset list and got it back from the cache's index at open, without importing.
    [[nodiscard]] std::size_t subassets_restored() const noexcept { return subassets_restored_; }
    // Ids records gave up for their manifest entry's, kept in the index while a reference may still name them.
    [[nodiscard]] std::vector<ReplacedId> replaced_ids() const;
    // Drops the replaced ids no reference names any more (`named`: the former ids still referenced).
    void keep_replaced(std::span<const AssetId> named);
    // The files moved on disk: their entries, records and dependencies follow, so every id stays, the sprite of a single-sprite texture
    // through an alias, since its name is the file's (manual 10, "Moved sources"). `back` is the way back of the same moves.
    void sources_moved(std::span<const SourceMove> moves, bool back);
    void retry(AssetId id);                     // re-queues a failed import

    [[nodiscard]] std::shared_ptr<const AssetRecord> find(AssetId id) const noexcept;
    // The published file behind a reference, including its parts. False while the publisher holds the table.
    [[nodiscard]] bool try_published(AssetId id, std::shared_ptr<const AssetRecord>& out) const noexcept;
    [[nodiscard]] std::shared_ptr<const AssetRecord> find_path(std::string_view relative) const noexcept;
    // The record path a reference names: "." and ".." folded, then that record, else where the volume folds ASCII case (Apple,
    // Windows) the record of that path in another case; the folded path when no record matches.
    [[nodiscard]] std::string canonical_path(std::string_view reference) const;
    // Record paths find_path and canonical_path have compared (one per probe of the path index), for the lookup cost tests.
    [[nodiscard]] std::uint64_t part_records_compared() const noexcept { return part_records_compared_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t paths_compared() const noexcept { return paths_compared_.load(std::memory_order_relaxed); }
    // The asset that lists `id` (or what it resolves to) as a sub-asset; nullptr when none does, reporting nothing.
    [[nodiscard]] std::shared_ptr<const AssetRecord> find_subasset_owner(AssetId id) const noexcept;
    // Looks up an asset (or sub-asset when subasset_name is given) by id, indexing from the manifest once if needed; reports a miss once per (id, requester).
    [[nodiscard]] std::shared_ptr<const AssetRecord> lookup(AssetId id, std::string* subasset_name = nullptr, AssetRequester requester = {});
    // Count of live published and reader-held AssetRecord snapshots (for leak tests and diagnostics).
    [[nodiscard]] std::size_t live_snapshot_count() const noexcept { return live_snapshots_->load(std::memory_order_acquire); }
    // A frame gets false with in_flight while a worker imports or repairs. Other threads get the finished answer.
    [[nodiscard]] bool ensure_imported(AssetId id, AssetRecord& out, std::string* subasset_name = nullptr, AssetRequester requester = {});
    [[nodiscard]] bool ensure_imported_path(std::string_view relative, AssetRecord& out);
    // A read using a live database holds it open. Without one, the read opens its own on the worker.
    [[nodiscard]] static bool read_in_background(Database* live, std::function<void()> read);
    [[nodiscard]] std::string expected_path(AssetId id) const;
    [[nodiscard]] bool awaits_import(AssetId id) const;  // the manifest lists it, and no import made it or failed at it yet
    void report_missing(AssetId id, AssetRequester requester = {}) const;
    void report_missing_reference(std::string_view reference, AssetRequester requester = {}) const;
    // The database of one moment for a reader without a lock: shares the stores, so it costs their lists of blocks. An index gives positions in `records`.
    struct Contents {
        Published records;
        std::shared_ptr<const Manifest> manifest;
        SharedIndex by_path, by_id, by_folded;  // by_folded: only where the volume folds case
        std::shared_ptr<const std::vector<std::string>> folders;
        std::uint64_t revision = 0, folders_revision = 0;
        std::shared_ptr<const std::vector<PackageTools>> tools;
    };
    [[nodiscard]] Contents contents() const;
    // The packages that are needed for their tools alone, with the files those tools work on.
    [[nodiscard]] std::shared_ptr<const std::vector<PackageTools>> tools() const;
    // Tool-thread only: returns a direct view of the internal records without locking.
    [[nodiscard]] const std::deque<AssetRecord>& records() const noexcept JAGE_LIFETIMEBOUND { return records_; }
    // Tool-thread only: the folders below assets/ as the last pass saw them, the empty ones too, sorted by path.
    [[nodiscard]] const std::vector<std::string>& folders() const noexcept JAGE_LIFETIMEBOUND { return *folders_; }
    // Whether the manifest names every source below assets/: a pass that took them all in has ended since open(), or a build's content is mounted. Never for a database that refuses unnamed ones.
    [[nodiscard]] bool listed() const noexcept { return listed_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t folders_revision() const noexcept { return folders_revision_.load(std::memory_order_acquire); }
    [[nodiscard]] std::span<const Issue> issues() const noexcept JAGE_LIFETIMEBOUND { return issues_; }
    // Tool-thread only: replaces what `tool` (such as "surface") reported for the asset at `path`, none clears it; kept in the index, listed as "<tool>: <reason>".
    // False when no record has that path or the index could not be written.
    [[nodiscard]] bool set_issues(std::string_view path, std::string_view tool, std::span<const std::string> reasons);
    // The package reader's refusal that stopped open() (a stale or missing lock names jage package resolve); empty when none did.
    [[nodiscard]] std::string package_refusal() const;
    [[nodiscard]] std::vector<ChangeEvent> take_events();  // since the last call
    [[nodiscard]] bool save();                 // manifest and stamp index; without an index or a record it writes none and removes only one this object wrote
    // The manifest alone: Manifest::save and the published snapshot. The index is not written.
    [[nodiscard]] bool save_manifest();
    // The stamp index alone, without touching assets.manifest.json.
    [[nodiscard]] bool save_index();
    void forget_manifest_disk();
    std::size_t prune();                       // drops entries whose source is gone; returns the count
    [[nodiscard]] std::vector<AssetId> stale_entries() const;  // the entries prune() would drop now
    // The entries of `ids` whose source is gone, taken out of the manifest; put_entries brings them back with their ids before a scan finds the files again.
    [[nodiscard]] std::vector<ManifestEntry> take_entries(std::span<const AssetId> ids);
    void put_entries(std::span<const ManifestEntry> entries);

    // The licence of a folder: nearest assets/<folder>/.licence up the tree, else the default; empty refuses.
    [[nodiscard]] std::string licence_for(std::string_view relative) const;
    // Provenance from the nearest assets/<folder>/.provenance.json (written by library imports).
    [[nodiscard]] Provenance provenance_for(std::string_view relative) const;

private:
    struct Pending;
    struct InFlight;
    // Without `bytes` the import's job reads the source; `met` holds hashes of its dependencies newer than the records'; `licence` spares a look at the folder.
    struct ImportCall { std::vector<std::uint8_t>* bytes = nullptr; std::uint8_t attempt = 0; const std::map<std::string, std::optional<core::Sha256>>* met = nullptr; const std::string* licence = nullptr; };
    void queue_import(std::size_t at, const ImportCall& call);
    void queue_import(std::size_t at) { queue_import(at, ImportCall{}); }
    [[nodiscard]] std::map<std::string, std::optional<core::Sha256>> known_hashes_locked(const std::vector<std::string>& files, const std::map<std::string, std::optional<core::Sha256>>& met) const;
    // manifest_file again right before the manifest is written.
    [[nodiscard]] bool manifest_writable() const;
    bool apply_finished(std::int64_t until = kNoEnd, bool whole_sets = false);  // whole_sets: the imports of a texture set only all at once
    // What a walk looks at: the database's state of one moment, shared with it.
    struct View;
    [[nodiscard]] View view_locked() const;
    static void list_named(const platform::ResolvedRoot& root, const std::vector<GamePackage>& mounted, Walk& walk);
    static void look_at_sets(const View& view, const WalkShare& share, Walk& walk, std::set<std::string, std::less<>>& waits, std::set<std::string, std::less<>>& later, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& ready);
    static void look(const View& view, const WalkShare& share, ScanMode mode, Walk& walk);  // of a job's thread or this one: takes no lock
    std::size_t pass_locked(ScanMode mode, bool write);        // looks and takes on this thread
    std::size_t begin_pass_locked(Walk walk, ScanMode mode, bool write, std::int64_t until);
    std::size_t go_on_locked(std::int64_t until);
    [[nodiscard]] bool rests_locked(const Walk& w) const;      // the walk found nothing to take and nothing else is due
    bool take_walk_locked(Walk& w, std::int64_t until);        // false: its time is over
    [[nodiscard]] static std::vector<AssetId> stale_of(const Manifest& manifest, const platform::ResolvedRoot& project);
    [[nodiscard]] bool take_stray_locked(std::size_t at, const std::string* other, Standing* standing, std::size_t& adopted, std::size_t& dropped);  // `standing`: asks the disk; false: at the next walk
    void take_source_locked(Walk& w, Walk::Source& s);
    void take_gone_locked(const Walk& w, const Walk::Gone& g);
    void take_notes_locked();                                  // sources a bind verified
    bool take_due_locked(std::int64_t until);
    void end_walk_locked();
    void drop_walk_locked();
    [[nodiscard]] bool passes_stop(const Walk* w) const noexcept;
    [[nodiscard]] static const std::string* licence_in(const Walk& w, std::string_view path);
    // Records, their indexes and published_ change together, position by position.
    [[nodiscard]] std::size_t record_at_locked(std::string_view path) const;
    void index_parts_locked(std::size_t at, bool there);
    [[nodiscard]] std::size_t owner_of_locked(AssetId id) const;
    [[nodiscard]] std::size_t record_of_locked(AssetId id) const;
    AssetRecord& edit_record_locked(std::size_t at);
    std::size_t append_record_locked(AssetRecord r);
    void drop_record_locked(std::size_t at);                   // the last record takes its place
    void leave_import_locked(const AssetRecord& r);            // a record goes: what its import still brings is for no later one of that id
    void place_record_locked(std::size_t at, std::string path);
    void name_record_locked(std::size_t at, AssetId id);
    void publish_touched_locked();
    // `again`: whatever its record says; the licence of its folder where a walk has looked
    struct Due { bool again = false; std::optional<std::string> licence; };
    void ask_import_locked(AssetId id, bool again, const std::string* licence);
    void ask_readers_locked(const Walk& w, std::string_view path, const std::vector<AssetId>& readers);  // one in flight imports again when it ends
    [[nodiscard]] bool misfit_locked(const AssetRecord& r) const;  // its importer moved on, or it ran under other settings than its entry's
    std::unordered_map<std::uint64_t, Due> due_;  // assets to import again
    std::deque<AssetId> due_order_;
    std::unordered_map<std::uint64_t, std::uint64_t> together_;  // an asset of a written texture set, and the serial of what is taken over with it
    std::uint64_t together_serial_ = 0;
    std::shared_ptr<SetWrites> set_writes_;
    std::atomic<bool> waits_for_sets_{false};
    std::shared_ptr<Walk> under_way_;             // the walk the pass takes, over as many turns as it needs
    std::vector<std::uint32_t> touched_records_;  // positions whose published copy may be old
    bool records_moved_ = false;                  // one went
    bool manifest_touched_ = false;
    bool manifest_waits_ = false;                 // another program changed the manifest file while imports change this object's: nothing new starts until a walk's look at it stands
    std::size_t pass_events_ = 0;                 // raised by turns of a pass that is still open: the revision moves at its end
    struct Reader { std::uint64_t serial = 0; AssetId id; };
    std::unordered_multimap<std::string, Reader> fresh_readers_;  // by the file they read: imports applied that no taken walk has seen
    std::uint64_t applied_serial_ = 0;
    std::string read_from_;                       // the first source the last walk left
    std::optional<UnsurePending> unsure_left_;    // after the last walk
    UnsurePending moved_left_;                    // of them the settled records beside another change time
    std::atomic<bool> pass_open_{false};
    std::atomic<std::uint64_t> queued_bytes_{0};
    std::atomic<std::size_t> sources_left_{0}, imports_ended_{0};
    std::atomic<std::uint64_t> left_beside_{0};   // the bytes queued imports held when the last walk read nothing new; all ones: it read some
    void say_open_locked();                       // what poll_on() has to do
    // Issues by asset, so an asset without one costs no search.
    void raise_issue_locked(Issue issue);
    void note_issues_locked(const AssetRecord& r, bool warnings, bool tools = true);
    void clear_issues_locked(AssetId id);
    std::unordered_set<std::uint64_t> issue_ids_;
    // Scenes and prefabs that hold placed copies of models whose import rebased them: a job reads them once for all models that wait, the pass writes.
    struct Rebase { AssetId id; std::string path; core::json::Value roots; std::vector<std::string> ids; std::uint32_t previous = 0; bool stale = false; std::vector<FileRewrite> rewrites{}; };
    struct RebaseRun;
    std::vector<Rebase> rebases_;
    std::shared_ptr<RebaseRun> rebase_run_;
    void ask_rebase_locked(std::size_t at, std::uint32_t previous);
    [[nodiscard]] bool rebase_due_locked() const;
    bool step_rebase_locked(std::int64_t until);
    void end_rebase_locked(RebaseRun& run);
    void count_in_flight_locked();
    std::atomic<std::size_t> imports_queued_now_{0};
    std::atomic<std::uint64_t> pass_{0};  // counts the passes and moves
    std::atomic<bool> listed_{false};
    std::atomic<bool> dropping_{false};
    [[nodiscard]] UnsurePending pending_locked() const;
    [[nodiscard]] std::int64_t wall_now() const noexcept;
    [[nodiscard]] std::int64_t monotonic_now() const noexcept;
    [[nodiscard]] bool pass_clock(std::int64_t& out) const;
    [[nodiscard]] bool settle_clock(std::int64_t& out);
    void report_future(const std::string& relative, std::int64_t modified_ns);
    void publish_all_locked();
    void publish_manifest_locked();
    [[nodiscard]] bool write_manifest();  // under poll_mutex_
    [[nodiscard]] bool write_manifest_copy(Manifest& copy, std::uint64_t taken) const;
    [[nodiscard]] std::shared_ptr<const AssetRecord> make_snapshot(const AssetRecord& r);
    [[nodiscard]] std::string expected_path_locked(AssetId id) const;
    [[nodiscard]] std::string licence_for_with_default(std::string_view relative, std::string_view fallback) const;
    // `stale`: the folder of the import its files have moved on from, which is made again; empty: any import there is serves.
    bool import_single_flight(AssetId target_id, AssetRecord& out, const std::string& stale = {});
    bool ensure_record(const std::shared_ptr<const AssetRecord>& record, AssetRecord& out);
    void mark_imported(AssetId id);
    void invalidate_intermediates_locked(std::size_t at);
    void report_incomplete(const AssetRecord& record);
    struct Reads { std::shared_mutex mutex; std::atomic<std::size_t> pending{0}; bool closed = false; };
    std::shared_ptr<Reads> reads_ = std::make_shared<Reads>();
    // Whether the import is the one its source, the files it read and its settings give now; asked once a record.
    [[nodiscard]] bool import_stands(const AssetRecord& r);
    mutable std::mutex stood_mutex_;  // a leaf
    std::unordered_set<std::uint64_t> stood_, incomplete_reported_;
    std::unordered_map<std::uint64_t, std::shared_ptr<detail::ImportWait::Flight>> checking_;
    bool wait_closes_cycle_locked(std::thread::id self, std::thread::id target_owner) const;
    void pop_wait_locked(std::thread::id self, std::uint64_t asset_id);
    bool import_record_unlocked(AssetRecord& work, const core::json::Value& settings, const std::string& licence, bool& restored);
    bool load_index(std::string_view file, IntermediateFolders& folders);
    bool load_index_value(const core::json::Value& root);
    [[nodiscard]] bool read_lists();  // open()'s manifest, index and sealed parts, published
    // read_lists for a built game's mounted content, which stays as it is while it is mounted: the first database reads it, each further one shares its lists.
    struct Opened;
    [[nodiscard]] bool open_mounted(const std::shared_ptr<const platform::MountedTree>& tree);
    std::shared_ptr<const Opened> opened_;
    // The sealed parts of a built game not read yet (sealed_parts): each pack's manifest part, then its index part; true when one was new.
    // `announce` gives the new records their warnings and Added events, which open() gives every record itself.
    bool take_parts_locked(bool announce, IntermediateFolders& folders);
    // Why the index part `root` cannot join the records: an id or path a record already has; empty when it can.
    [[nodiscard]] std::string index_part_clash_locked(const core::json::Value& root) const;
    void refresh_parts();
    // Every record takes the id its source's manifest entry names; a record whose id is another source's entry goes.
    void reconcile_records_locked();
    void adopt_entry_locked(std::size_t at, const ManifestEntry& given);
    enum class IndexWrite : std::uint8_t { Wait, Skip };
    bool save_index_records(const Published& recs, std::span<const ReplacedId> replaced, IndexWrite how = IndexWrite::Wait) const;
    bool save_index_generation(const Published& recs, std::span<const ReplacedId> replaced, std::uint64_t generation, IndexWrite how = IndexWrite::Wait) const;
    // The two below and merged_after_locked hold index_write_mutex_.
    bool write_index_view_locked(const Published& recs, std::span<const ReplacedId> replaced, std::uint64_t generation, IndexWrite how) const;
    void index_view_written_locked(std::uint64_t generation) const;
    [[nodiscard]] bool merged_after_locked(std::uint64_t generation) const;  // whether a lookup-path merge is newer than the view of `generation`
    void merge_index_record(const AssetRecord& rec, const Published& view, std::span<const ReplacedId> replaced, std::uint64_t generation) const;
    [[nodiscard]] bool lock_index(platform::FileLock& lock, bool wait) const;
    [[nodiscard]] bool write_index_locked();  // under poll_mutex_
    bool refresh_packages();
    [[nodiscard]] std::vector<GamePackage> bare_packages() const;  // name and prefix alone: what a walk leaves out
    core::Sha256 packages_seen_;  // the packages, or their refusal, as of the last refresh
    void add_package_files(std::vector<std::pair<std::string, platform::FileInfo>>& files, const std::vector<std::string>& ignore) const;  // then sorted, each path once
    std::shared_ptr<PackageMounts> package_mounts_;
    bool skip_packages_ = false, only_reads_ = false;
    mutable std::mutex packages_mutex_;
    std::vector<GamePackage> packages_;
    std::string root_;
    std::shared_ptr<const platform::ResolvedRoot> resolved_;  // never null
    Manifest manifest_;
    std::shared_ptr<const Manifest> published_manifest_ = std::make_shared<const Manifest>();
    std::unique_ptr<DerivationCache> derivations_;
    std::unique_ptr<DerivationCache::UseSession> use_;
    std::deque<AssetRecord> records_;
    std::shared_ptr<const std::vector<std::string>> folders_ = std::make_shared<const std::vector<std::string>>();
    std::shared_ptr<const std::vector<PackageTools>> tools_ = std::make_shared<const std::vector<PackageTools>>();
    std::atomic<std::uint64_t> folders_revision_{0};
    std::shared_ptr<std::atomic<std::size_t>> live_snapshots_ = std::make_shared<std::atomic<std::size_t>>(0);
    Published published_;  // immutable snapshots returned by find/find_path/lookup
    // positions of the records by path_key, by path_key of the ASCII-folded path (Apple and Windows) and by id
    SharedIndex path_index_, folded_index_, id_index_, part_index_;
    void index_record_locked(std::size_t at, bool there);
    mutable std::atomic<std::uint64_t> paths_compared_{0}, part_records_compared_{0};
    std::vector<Issue> issues_;
    std::vector<ChangeEvent> events_;
    std::vector<std::unique_ptr<Pending>> pending_;
    std::atomic<std::size_t> in_flight_count_{0};
    void report_imports();  // the imports on the jobs as one core::Work, from the first queued to the last applied
    std::unique_ptr<core::Work> import_work_;
    std::uint64_t imports_queued_ = 0;
    std::atomic<std::size_t> imports_run_{0}, imports_restored_{0}, imports_repaired_{0};
    std::size_t subassets_restored_ = 0;
    std::atomic<std::uint64_t> revision_{0};
    std::vector<ReplacedId> replaced_;
    bool reconcile_due_ = false;  // a record in flight kept its id at the last reconcile
    using SettingsState = std::map<std::string, SettingsStamp, std::less<>>;
    SharedBlock<SettingsState> settings_state_{SettingsState{}};  // settings files an import read: stamp and content hash as of the last look
    bool settings_checked_ = false;
    std::uint64_t settings_asked_ = 1, settings_compared_ = 0;  // apart: the records' settings are due to be compared with their entries'
    std::atomic<bool> indexed_{false};
    std::atomic<bool> read_only_warned_{false};
    std::atomic<Listing> listing_{Listing::Assign};
    std::uint64_t index_generation_ = 1;                  // bumped under records_mutex_ whenever records_ or replaced_ changes
    mutable std::uint64_t written_index_generation_ = 0;  // newest whole view written to index.json, under index_write_mutex_
    mutable std::unordered_map<std::uint64_t, std::uint64_t> merged_index_generations_;  // by asset id: records merged alone since that view, under index_write_mutex_
    mutable std::atomic<bool> wrote_index_{false};  // an index file this object wrote is on disk
    mutable std::mutex poll_mutex_;            // lock order: poll_mutex_ -> manifest_write_mutex_ -> records_mutex_ -> inflight_mutex_ -> index_write_mutex_ (-> cache/index.lock) / missing_mutex_
    mutable std::shared_mutex records_mutex_;
    mutable std::mutex inflight_mutex_;
    std::condition_variable inflight_cv_;
    std::unordered_map<std::uint64_t, std::unique_ptr<InFlight>> inflight_;
    std::unordered_map<std::thread::id, std::vector<std::uint64_t>> waiting_for_;
    mutable std::mutex index_write_mutex_;
    mutable std::mutex manifest_write_mutex_;  // around the manifest file's read, merge and write
    mutable std::atomic<std::uint64_t> manifest_taken_{0};  // numbers the copies of manifest_ taken to be written, under records_mutex_
    mutable std::uint64_t manifest_written_ = 0;            // the newest copy written, under manifest_write_mutex_
    mutable std::mutex missing_mutex_;
    mutable std::set<std::pair<std::uint64_t, std::string>> missing_reported_;
    mutable std::set<std::pair<std::string, std::string>> missing_refs_reported_;
    struct Note { std::string path; std::uint64_t size = 0; std::int64_t modified_ns = 0, changed_ns = 0; core::Sha256 hash; };
    [[nodiscard]] static bool proves(const Note& n, const AssetRecord& r) noexcept;  // the record's bytes, and something of its stamp it does not say yet
    static void settle(AssetRecord& r, std::int64_t changed_ns) noexcept;
    SharedIndex checked_;  // ids of records this object has read: the poll reads an unsure one again only once it can settle
    void note_checked_locked(AssetId id, bool read);
    bool poll_save_due_ = false;      // the index holds unsettled records or older change times: the poll saves once when none is left to read
    bool settled_since_load_ = false;
    bool verify_announced_ = false;
    bool verify_finished_said_ = false;
    std::uint64_t poll_verify_budget_ = kPollVerifyBytes;
    std::set<std::string> future_reported_;
    std::atomic<std::uint64_t> sources_read_{0}, sources_hashed_{0};
    std::atomic<const ClockSeam*> seam_{nullptr};
    mutable std::mutex verified_mutex_;  // a leaf: binds note on job threads
    std::vector<Note> verified_;
    std::atomic<bool> reader_announced_{false};
    std::mutex probe_mutex_;  // a leaf: the kept probe of source_current
    bool kept_probe_valid_ = false;
    std::int64_t kept_probe_ = 0, kept_probe_wall_ = 0, kept_probe_monotonic_ = 0;
    platform::FileLock owner_lock_;  // taken by hold_owner, read by save_settled: an editor's database and a player's are different objects
    mutable std::atomic<bool> probed_{false};  // this object wrote the process's probe file in cache/
    std::vector<std::string> parts_taken_;  // the packs of sealed/ read into manifest_ and records_
    std::unordered_set<std::string> part_paths_;  // records of parts: after the clear ones, in path order
    platform::MountWatch parts_watch_;
    std::unordered_set<std::uint64_t> touched_in_flight_;  // records in flight when a source they read changed
    mutable std::shared_ptr<Walk> spent_;     // the last pass's walk: the next one's job frees it
    std::map<std::string, std::optional<core::Sha256>> others_;  // Walk::others of the last walk that had some
    [[nodiscard]] static bool is_settings_file(std::string_view relative);
    [[nodiscard]] std::vector<std::string> ignore_patterns() const;
    void note_settings(std::string_view relative);
    [[nodiscard]] static bool settings_moved(const platform::ResolvedRoot& project, const AssetRecord& r, const ManifestEntry* entry, std::map<std::string, std::optional<core::Sha256>>& known);  // `known`: file hashes by path, read ones added
    enum class Under : std::uint8_t { Same, Learnt, Other };  // Learnt: its key says so, the index did not
    [[nodiscard]] static Under under_settings(const platform::ResolvedRoot& project, const AssetRecord& r, const ManifestEntry* entry);
    [[nodiscard]] bool imported_under_settings(AssetRecord& r, const ManifestEntry* entry) const;
};
// The same lines of an open project, from the records a pass made (`listed()`): no file and no folder is read.
[[nodiscard]] std::vector<std::string> missing_tools_lines(const Database& database);

[[nodiscard]] std::string_view kind_name(Kind k) noexcept;

// A project document whose references reach a renamed sub-asset through its alias (`jage assets scan` lists them).
struct AliasedReference { std::string document; std::string asset; std::string old_name, new_name; };
// The documents below scenes/ and prefabs/ (a scene or prefab directory) and the JSON assets, by document and alias.
[[nodiscard]] std::vector<AliasedReference> aliased_references(Database& db);

// A scene, prefab, chunk or JSON asset that names an id a record gave up for its manifest entry's (`jage assets scan` lists them).
struct StaleReference { std::string file; AssetId was; AssetId now; std::string asset; std::string subasset; };
// The files below scenes/ and prefabs/ and the JSON assets, by file; keeps in the database only the replaced ids still named.
[[nodiscard]] std::vector<StaleReference> stale_references(Database& db);
[[nodiscard]] std::string stale_reference_text(const StaleReference& r);

// One reference to an asset id found in a project (`jage assets why <id>`, editor `asset.why`).
struct AssetReference { std::string kind; std::string file; std::string location; };
[[nodiscard]] std::vector<AssetReference> find_asset_references(Database& db, AssetId id);

// `jage assets ...` as a function: the CLI twin of the database.
int assets_command(std::span<const std::string_view> args);
// A word of `jage assets` that a subsystem above this one runs; `fn` takes the arguments after the word.
struct AssetsVerb { std::string_view name; int (*fn)(std::span<const std::string_view> args); };
extern core::Registry<AssetsVerb> assets_verb_registry;
// Advice after a scan depends on the project as well as the imported records, so stays outside the import cache.
struct ImportCheck { std::string_view name; void (*check)(const Database&, std::vector<std::string>& warnings); };
extern core::Registry<ImportCheck> import_checks;

// Empty when every source is listed; otherwise the refusal of a build or bake (manual 10, "Listing").
[[nodiscard]] std::string unlisted_refusal(const Database& db);
// The command the refusal names: jage assets scan --project <root>, the root quoted where a shell would split it (manual 10, "Listing").
[[nodiscard]] std::string listing_command(std::string_view root);
// A path as one word of a command line: bare where nothing needs quoting, in double quotes where cmd, PowerShell and a POSIX shell read them alike, else a POSIX single-quoted word.
[[nodiscard]] std::string shell_word(std::string_view text);
// True for a text unlisted_refusal made: the editor offers the listing step beside it.
[[nodiscard]] bool is_unlisted_refusal(std::string_view text) noexcept;

}  // namespace jage::assets
JAGE_FP_STRICT_END
