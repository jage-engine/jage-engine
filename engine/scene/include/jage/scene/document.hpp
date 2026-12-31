#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform { class ResolvedRoot; struct FileInfo; }

namespace jage::scene {

// A scene is a directory and an object a file; entities carry a local id and a stable 64-bit id.

struct LocalId {
    std::uint32_t value = 0;  // scene-local, 1-based; written as six base32 characters
    [[nodiscard]] constexpr bool valid() const noexcept { return value != 0; }
    [[nodiscard]] constexpr bool operator==(const LocalId&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const LocalId& o) const noexcept { return value < o.value; }
    [[nodiscard]] std::string str() const;
    [[nodiscard]] static LocalId parse(std::string_view s) noexcept;
};

constexpr std::uint32_t kLastLocalId = (1u << 30) - 1;  // what six base32 characters write
constexpr std::uint32_t kSceneFormatVersion = 5;  // 2: lighting overrides in version 2 units (manual 15); 3: ReverbZone as AudioZone (manual 30); 4: Collider overrides name a physics material (manual 35); 5: a Weather override to Custom names its cloud form (manual 38)

// A reference by stable id: 16 hex digits in the file, any value from 2^30 up (local ids stay below).
constexpr std::uint64_t kFirstStableRef = std::uint64_t{1} << 30;
[[nodiscard]] bool parse_stable_ref(std::string_view text, std::uint64_t& id) noexcept;
[[nodiscard]] std::string stable_ref_text(std::uint64_t id);

// The space a WorldOrigin or a WorldSpaceConfig says in a file, as its component reads it: Flat or Geodetic, nullopt for neither.
[[nodiscard]] std::optional<WorldSpace> said_space(const core::json::Value& component) noexcept;

// scene.json holds a scene, a prefab or a world (its objects are the always-loaded set); chunk.json a chunk of a world.
enum class DocumentKind : std::uint8_t { Scene, Prefab, World, Chunk };
[[nodiscard]] std::string_view kind_name(DocumentKind kind) noexcept;

// The XZ grid of a world: cell (x, z) spans origin + index * cell up to the next index, half-open.
struct WorldGrid {
    double origin_x = 0, origin_z = 0;
    double cell = 512;
    std::uint32_t count_x = 1, count_z = 1;
    std::string key = "{x:03}_{z:03}";  // chunk directory name: {x} and {z}, zero-padded with {x:0N}
    [[nodiscard]] std::string key_of(std::uint32_t x, std::uint32_t z) const;
    [[nodiscard]] bool parse_key(std::string_view name, std::uint32_t& x, std::uint32_t& z) const;  // only the canonical form
    [[nodiscard]] bool valid(std::string& error) const;
    [[nodiscard]] bool operator==(const WorldGrid&) const = default;
};
inline constexpr std::uint32_t kMaxGridCount = 0xFFFE;  // the index stores cell coordinates in 16 bits, 0xFFFF marks a graph chunk

// Optional 3D bounds of a chunk in world space.
struct ChunkBounds {
    bool set = false;
    double min[3]{}, max[3]{};
    [[nodiscard]] bool operator==(const ChunkBounds&) const = default;
};

// A portal of a chunk into another (manual 41, "Portals"): a door both sides declare, or a one-way teleporter with a destination.
enum class PortalKind : std::uint8_t { Door = 0, Teleporter = 1 };
struct ChunkPortal {
    std::string to;                                  // the other chunk's name: a grid key or a graph chunk's directory name
    PortalKind kind = PortalKind::Door;
    double position[3]{};                            // the frame's origin in world space
    double rotation[4]{0, 0, 0, 1};                  // the frame's orientation, x y z w; the aperture lies in its x-y plane
    std::vector<std::pair<double, double>> aperture; // the opening, 3 or more points in the frame's x and y, metres
    double destination[3]{};                         // a teleporter's arrival point in world space
    [[nodiscard]] bool operator==(const ChunkPortal&) const = default;
};

struct Override { std::string path; core::json::Value value; };  // "<child local id>/<component>/<field>" or "<component>/<field>"

struct PrefabInstance {
    std::string path;                 // prefab document directory relative to the project, e.g. "prefabs/crate"
    std::vector<Override> overrides;  // sorted by path
};

struct Entity {
    LocalId id;
    std::uint64_t stable = 0;         // random 64-bit, survives re-bakes and renames
    std::string name;
    LocalId parent;
    std::vector<LocalId> children;    // order matters
    std::map<std::string, core::json::Value> components;  // type name -> schema-ordered object; alphabetical by type
    std::vector<std::string> component_order;             // optional display order; empty means alphabetical
    std::unique_ptr<PrefabInstance> prefab;
};

// The files a document owns, scene.json or chunk.json and objects/<id>.json, each with the file_hash of its bytes (manual 11, "Files of a document").
using FileHashes = std::map<std::string, std::uint64_t>;
using core::file_hash;
struct DocumentFile {
    std::string name;  // relative to the document's folder
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
};
// `others` gets the names it leaves out and a save may still write or remove: linked object files, and a second document file. `whole` false: objects/ cannot be read to its end.
[[nodiscard]] std::vector<DocumentFile> document_files(std::string_view directory, std::vector<std::string>* others = nullptr, bool* whole = nullptr);
// One file a save changes: its new text, or `removed`. `before` is the hash of what is there, 0 for nothing, a link or what cannot be read.
struct FileChange {
    std::string name;  // relative to the document's folder
    std::string text;
    std::uint64_t before = 0;
    bool removed = false;
};
// Object files whose bytes are not what a save writes for the same content (another program's, an older engine's), with both hashes.
struct OlderForm { std::uint64_t file = 0, text = 0; };
using OlderForms = std::map<std::string, OlderForm>;

// `dropped`: the load left something of the file out, so what the file held is not in the document.
struct Issue {
    std::string file, entity, component, field, expected, message;
    bool unknown_type = false;
    bool of_object = false;     // one object is at fault, whether it has a name or not; false: the document or the world
    std::uint64_t stable = 0;   // that object's stable id, 0 when the file gives none
    bool dropped = false;       // set by name, never by place: left_out and dropped_object
    bool newer = false;         // a newer engine wrote the file, so the document is neither loaded nor saved; by name too: of_newer_engine
    bool unknown_field = false; // a warning: no loaded code declares this field of a known component, and a save keeps its value
    [[nodiscard]] std::string text() const;
};
[[nodiscard]] inline Issue object_issue(std::uint64_t stable, Issue issue) { issue.of_object = true; issue.stable = stable; return issue; }
[[nodiscard]] inline Issue left_out(Issue issue) { issue.dropped = true; return issue; }
[[nodiscard]] inline Issue of_newer_engine(Issue issue) { issue.newer = true; return issue; }
[[nodiscard]] inline Issue dropped_object(std::uint64_t stable, Issue issue) { issue.dropped = true; return object_issue(stable, std::move(issue)); }
// Takes the components no loaded code declares out of `issues`: a line per type with its count and its first object. A save keeps their data.
[[nodiscard]] std::vector<std::string> take_unknown_components(std::vector<Issue>& issues);
// Takes the unknown fields out: one issue per component and field with its first object and their count, the first 20 fields and a line for the rest.
[[nodiscard]] std::vector<Issue> take_unknown_fields(std::vector<Issue>& issues);
// The first issue from `from` on that is a fault and no unknown field, the reason of a failed load; nullptr without one.
[[nodiscard]] const Issue* first_fault(std::span<const Issue> issues, std::size_t from = 0);

// The texts of a document folder's files, by path.
// What reading a document's folder cost, in wall time.
struct FolderReadTimes {
    std::uint64_t files = 0, bytes = 0;
    std::uint32_t threads = 0;  // the most that read the object files at once
    std::int64_t read_ns = 0;   // the files' bytes
    std::int64_t parse_ns = 0;  // their text to values
    std::int64_t build_ns = 0;  // the values to the document's objects, listing included
};
struct FolderTexts { std::unordered_map<std::string, std::string> files; };

class Document {
public:
    Document() = default;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    [[nodiscard]] Document copy() const;  // whole and by name, for a job that reads it while this one is edited
    Document(Document&&) noexcept = default;
    Document& operator=(Document&&) noexcept = default;

    // Whether a file the load left out has this id: no new object takes it, and an object the load did have may not be a `root`, whose file it would be.
    [[nodiscard]] bool unread_object(LocalId id, bool root) const;
    // For a writer of new files: what these issues of the load say did not read becomes what its type reads, the default where it reads nothing.
    void take_read_forms(std::span<const Issue> issues);
    // The object files `disk`, a load of the same folder, left out, for a document that came from a copy of it; a root's file is that root's.
    void leave_unread(const Document& disk);
    // After a save into the document's own folder: the files of its roots are its own, also where the load found none.
    void own_root_files() const { own_root_files(*this); }
    void own_root_files(const Document& saved) const;  // the copy that was written
    // The directory holds scene.json and objects/<id>.json; `load` migrates old format versions once.
    [[nodiscard]] bool load(std::string_view directory, std::vector<Issue>& issues);
    // The same, with `step(files read, object files)` before the first and after each object file (a load's progress).
    [[nodiscard]] bool load(std::string_view directory, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step);
    // `written` follows every file as it is written or removed, so it names what is on disk after a save that stopped half way.
    [[nodiscard]] bool save(std::string_view directory, std::vector<Issue>& issues, bool durable = true, FileHashes* written = nullptr) const;  // byte-identical for an unchanged document; durable=false skips the flush of each file (bulk generation)
    // For a migration: until the next load a save writes every object whole, not the edited values alone (manual 11, "What a save leaves alone").
    void rewrite_every_object() noexcept { whole_ = true; }
    // What a save writes for a root whose file, and whose document's scene.json or chunk.json, have these texts.
    [[nodiscard]] std::string object_text(LocalId root, std::string_view scene_file, std::string_view object_file) const;
    // Bounded forms for a document below a root (manual 11, "Paths of a project"); the forms above are for folders outside a project.
    [[nodiscard]] bool load(std::shared_ptr<const platform::ResolvedRoot> root, std::string_view relative, std::vector<Issue>& issues);
    // `read`: texts directory_digest has just read of this folder, which are not read again.
    [[nodiscard]] bool load(std::shared_ptr<const platform::ResolvedRoot> root, std::string_view relative, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const FolderTexts* texts = nullptr);
    [[nodiscard]] bool save(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view relative, std::vector<Issue>& issues, bool durable = true, FileHashes* written = nullptr) const;
    [[nodiscard]] bool save() const;  // where it was loaded from; a bounded load saves bounded again
    [[nodiscard]] bool save(std::vector<Issue>& issues) const;  // the same, with the reason of a refusal
    [[nodiscard]] std::string_view directory() const noexcept JAGE_LIFETIMEBOUND { return directory_; }
    // What a save into `directory`, which holds the files `on_disk`, has to change: an object of `older` whose content is still the loaded one stays.
    // False: none of it may be written, `out` is empty and the last issue names the file and why.
    [[nodiscard]] bool changed_files(std::string_view directory, const FileHashes& on_disk, const OlderForms& older, std::vector<FileChange>& out, std::vector<Issue>& issues) const;
    [[nodiscard]] OlderForms older_forms() const;  // right after a load; empty when the load changed objects itself (an older scene format, derived stable ids)
    [[nodiscard]] const FileHashes& files() const noexcept JAGE_LIFETIMEBOUND { return files_; }                  // as the last load read them
    [[nodiscard]] const FolderReadTimes& read_times() const noexcept JAGE_LIFETIMEBOUND { return read_times_; }  // of the last load
    [[nodiscard]] const std::vector<DocumentFile>& files_read() const noexcept JAGE_LIFETIMEBOUND { return files_read_; }  // the object files among them, as listed before they were read
    [[nodiscard]] const std::vector<std::string>& unread() const noexcept JAGE_LIFETIMEBOUND { return unread_; }  // object files that load left out: missing, no JSON, or outside
    // After a save into `directory` (empty: the document's own): the object files there that are none of its roots', links included. The save left them as they are.
    [[nodiscard]] std::vector<std::string> kept_files(std::string_view directory = {}) const;
    [[nodiscard]] std::string kept_text() const;  // the same as one sentence, empty when none stayed
    [[nodiscard]] std::vector<std::string> lost() const;  // those of them whose object is nowhere in the document
    [[nodiscard]] std::string_view name() const noexcept JAGE_LIFETIMEBOUND { return name_; }
    void set_name(std::string_view n) { name_ = std::string(n); }
    [[nodiscard]] bool is_prefab() const noexcept { return kind_ == DocumentKind::Prefab; }
    void set_prefab(bool p) noexcept { kind_ = p ? DocumentKind::Prefab : DocumentKind::Scene; }
    [[nodiscard]] DocumentKind kind() const noexcept { return kind_; }
    void set_kind(DocumentKind k) noexcept { kind_ = k; }
    [[nodiscard]] WorldSpace space() const noexcept { return space_; }
    void set_space(WorldSpace s) noexcept { space_ = space_in_file_ = s; space_explicit_ = true; }
    [[nodiscard]] bool names_space() const noexcept { return space_explicit_; }  // the file says one; false: local, or that of a WorldOrigin
    [[nodiscard]] const char* file_name() const noexcept { return kind_ == DocumentKind::Chunk ? "chunk.json" : "scene.json"; }

    // A world: its grid and its layer names (the first is the default layer of a chunk).
    [[nodiscard]] const WorldGrid& grid() const noexcept JAGE_LIFETIMEBOUND { return grid_; }
    void set_grid(WorldGrid g) { grid_ = std::move(g); }
    [[nodiscard]] const std::vector<std::string>& layers() const noexcept JAGE_LIFETIMEBOUND { return layers_; }
    void set_layers(std::vector<std::string> l) { layers_ = std::move(l); }
    // A world's terrain block (manual 42); `set` false: the world has no terrain.
    [[nodiscard]] const WorldTerrain& terrain() const noexcept JAGE_LIFETIMEBOUND { return terrain_; }
    void set_terrain(WorldTerrain t) { terrain_ = std::move(t); }
    // A world's vegetation block (manual 48): the cover table's path below the world; empty: the world has no cells.
    [[nodiscard]] const std::string& vegetation_table() const noexcept JAGE_LIFETIMEBOUND { return vegetation_table_; }
    void set_vegetation_table(std::string_view path) { vegetation_table_ = std::string(path); }
    // A chunk: its layer (empty: the world's first), optional 3D bounds, and whether it stays loaded with the world.
    [[nodiscard]] const std::string& layer() const noexcept JAGE_LIFETIMEBOUND { return layer_; }
    void set_layer(std::string_view l) { layer_ = std::string(l); }
    [[nodiscard]] const ChunkBounds& bounds() const noexcept JAGE_LIFETIMEBOUND { return bounds_; }
    void set_bounds(const ChunkBounds& b) noexcept { bounds_ = b; }
    [[nodiscard]] bool always_loaded() const noexcept { return always_loaded_; }
    void set_always_loaded(bool a) noexcept { always_loaded_ = a; }
    [[nodiscard]] const std::vector<ChunkPortal>& portals() const noexcept JAGE_LIFETIMEBOUND { return portals_; }
    void set_portals(std::vector<ChunkPortal> p) { portals_ = std::move(p); }

    // Entities
    [[nodiscard]] const Entity* find(LocalId id) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] Entity* find(LocalId id) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Entity* find_name(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;  // the first match in tree order
    [[nodiscard]] std::vector<LocalId> roots() const;
    [[nodiscard]] std::vector<LocalId> all() const;                      // tree order
    [[nodiscard]] std::vector<LocalId> subtree(LocalId root) const;      // root first
    [[nodiscard]] std::size_t entity_count() const noexcept { return entities_.size(); }
    Entity& create(std::string_view name, LocalId parent, LocalId id = {}, std::uint64_t stable = 0) JAGE_LIFETIMEBOUND;  // id 0: next free
    bool destroy(LocalId id);                                            // the subtree
    bool reparent(LocalId id, LocalId parent, std::size_t index);         // index into the new parent's children
    [[nodiscard]] bool is_ancestor(LocalId ancestor, LocalId id) const noexcept;
    [[nodiscard]] LocalId next_id() const noexcept { return next_id_ <= kLastLocalId ? LocalId{next_id_} : free_id({}); }  // at the end of the range the lowest free one
    [[nodiscard]] LocalId free_id(LocalId after) const noexcept;         // the next one no object has, past the last one from the start; for several new objects in one edit
    void reserve_id(LocalId id) noexcept { if (id.value >= next_id_) next_id_ = id.value + 1; if (next_id_ > kept_next_id_) kept_next_id_ = next_id_; }
    [[nodiscard]] std::uint32_t saved_next_id() const noexcept;           // what the file gets: an object that came and went leaves no trace in it, unless something still names it

    // Singletons of scene.json (environment, navigation settings, ...): type name -> object.
    [[nodiscard]] const std::map<std::string, core::json::Value>& singletons() const noexcept JAGE_LIFETIMEBOUND { return singletons_; }
    [[nodiscard]] std::map<std::string, core::json::Value>& singletons() noexcept JAGE_LIFETIMEBOUND { return singletons_; }

    // Validation against the schema registry: unknown component types and wrong fields are issues.
    void validate(std::vector<Issue>& issues) const;
    // The content hash of the document as saved (the per-sequence document hash of sessions).
    [[nodiscard]] std::uint64_t content_hash() const;
    // JSON of one entity file (the subtree of a root) and the scene file, in the on-disk form.
    [[nodiscard]] core::json::Value entity_json(LocalId root) const;
    [[nodiscard]] core::json::Value scene_json() const;
    [[nodiscard]] static std::span<const std::string_view> header_fields() noexcept;  // every key scene_json writes for any kind, in its order
    // `as_held`: the components keep the text and version they have in `v`, as an undo wants the ones the document held.
    [[nodiscard]] bool entity_from_json(const core::json::Value& v, LocalId parent, std::string_view file, std::vector<Issue>& issues, bool as_held = false);

private:
    void collect(LocalId id, std::vector<LocalId>& out) const;
    enum class Hold { None, Stays, Refused };  // a file a save must not touch: it stays and the save goes on, or the document is refused
    [[nodiscard]] Hold hold(std::string_view name, const std::string& path, bool removes, std::vector<Issue>& issues) const;
    [[nodiscard]] bool read_folder(const platform::ResolvedRoot* root, std::string_view relative, std::string_view directory, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const FolderTexts* texts = nullptr);
    [[nodiscard]] bool write_folder(const platform::ResolvedRoot* root, std::string_view relative, std::string_view directory, std::vector<Issue>& issues, bool durable, FileHashes* written) const;
    void take_origin_space(const std::string& file);
    void read_kind_fields(const core::json::Value& scene, const std::string& file, std::vector<Issue>& issues);
    std::string directory_, name_;
    FileHashes files_;
    std::vector<DocumentFile> files_read_;
    FolderReadTimes read_times_;
    struct LeftOut { std::string file; LocalId id, object; bool there = false, held = false, lost = true; };  // the id it is named after, the one it holds
    void leave_out(const std::string& file, LocalId object, bool there);
    void point_at_new_ids(const std::vector<std::pair<LocalId, LocalId>>& ids);  // the old id and the new one
    std::vector<std::string> unread_;
    mutable std::vector<LeftOut> left_out_;  // one for each of `unread_`, less those a save made the document's own
    struct SkippedChild { LocalId parent; std::size_t index; core::json::Value value; std::string file; };
    std::vector<SkippedChild> skipped_children_;  // only while a load runs
    std::vector<LocalId> renamed_;  // roots the last load read from a file of another name: objects/<id>.json is not theirs
    std::shared_ptr<const platform::ResolvedRoot> root_;  // set by a bounded load, with the folder relative to it
    std::string relative_;
    DocumentKind kind_ = DocumentKind::Scene;
    WorldSpace space_ = WorldSpace::Local;
    WorldSpace space_in_file_ = WorldSpace::Local;  // the file's word, which a save keeps where a WorldOrigin counts instead
    bool space_explicit_ = false;
    WorldGrid grid_;
    std::vector<std::string> layers_;
    WorldTerrain terrain_;
    std::string vegetation_table_;
    std::string layer_;
    ChunkBounds bounds_;
    bool always_loaded_ = false;
    std::vector<ChunkPortal> portals_;
    std::map<LocalId, Entity> entities_;
    std::vector<LocalId> roots_;
    std::map<std::string, core::json::Value> singletons_;
    std::uint32_t next_id_ = 1;
    std::uint32_t kept_next_id_ = 1;  // of the file as read, or reserved since
    bool loading_ = false;      // entity_from_json runs inside load: a missing stable id is derived, never random
    std::uint64_t loaded_ = 0;  // entities read by this load, in file order
    bool rewrites_ = false;     // the load migrated the scene format, derived a stable id or gave a child an id
    bool whole_ = false;        // rewrite_every_object was called since the load
};

[[nodiscard]] std::uint64_t random_stable_id() noexcept;  // at least kFirstStableRef, so a reference can name it
// The objects of a folder in the order they load: those scene.json names, then every other .json file as listed. Its time grows with their number.
[[nodiscard]] std::vector<std::string> object_names(std::vector<std::string> order, std::span<const platform::FileInfo> files);
inline constexpr std::size_t kMaxDigestLinks = 64;
// SHA-256 over a document folder's file names (relative, sorted) and bytes, subfolders included; a listed link counts only when `root` accepts it,
// is no link to the folder or above it and is among the first kMaxDigestLinks folder links (more is a Warning).
[[nodiscard]] core::Sha256 directory_digest(std::string_view directory, const platform::ResolvedRoot* root = nullptr, FolderTexts* read = nullptr);  // `read` takes the .json files' texts, no link's
// SHA-256 over the same files' names, sizes, modification and change times, none read; `newest_ns` the latest time (a linked file never settles).
[[nodiscard]] core::Sha256 directory_stamps(std::string_view directory, const platform::ResolvedRoot* root, std::int64_t& newest_ns);
// Migration ladder of the scene format: registered per version, applied to scene.json and every object file.
using FormatMigration = void (*)(core::json::Value& file, bool is_scene_file);
void register_format_migration(std::uint32_t from, FormatMigration fn);

}  // namespace jage::scene

JAGE_FP_STRICT_END
