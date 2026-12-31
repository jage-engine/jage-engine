#pragma once
#include <cstdint>
#include <map>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/persist/kv.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"

// Live operations (manual 33): the override journal per chunk and the chunk swap of a content patch while the world runs.
namespace jage::persist {

enum class EditKind : std::uint8_t { Set = 1, Remove = 2, Destroy = 3, Spawn = 4, Enable = 5 };
[[nodiscard]] std::string_view edit_kind_name(EditKind k) noexcept;
[[nodiscard]] bool parse_edit_kind(std::string_view text, EditKind& out) noexcept;

struct Edit {
    std::string chunk;
    std::uint64_t sequence = 0;          // per chunk from 1, assigned on append
    std::uint64_t stable = 0;            // the object; Spawn assigns a new one when 0
    EditKind kind = EditKind::Set;
    std::string component;               // Set, Remove: the schema name
    std::string field;                   // Set: a dotted field path, empty for the whole component
    core::json::Value value;             // Set: the field's or component's JSON; Spawn: {"components": {...}}; Enable: a bool
    std::string author;
    std::int64_t utc = 0;
    std::uint32_t component_version = 0;  // Set with field: component schema version when written (0: unstamped legacy)
    std::uint32_t field_version = 0;      // Set with nested field: owning struct schema version when written (0: none)
};

[[nodiscard]] std::string encode_edit(const Edit& e);   // the stored and replicated form, about 40 to 100 bytes for a field
[[nodiscard]] bool decode_edit(std::string_view bytes, Edit& out, std::string& error);
[[nodiscard]] core::json::Value edit_json(const Edit& e);
[[nodiscard]] bool parse_edit(const core::json::Value& v, Edit& out, std::string& error);
// Applies one edit to the world's object of that stable id; false with the reason when the object or the field is not there.
[[nodiscard]] bool apply_edit(ecs::World& w, const Edit& e, std::string& error);
// A client-authored edit against the schema: a known, editable component, a field it has, every value of its kind, finite and in range.
[[nodiscard]] bool validate_client_edit(const Edit& e, std::string& error);
// Stamps current schema versions (including version 1) onto a Set or Spawn edit before size checking and storage.
void stamp_edit(Edit& e);

// Every chunk's journal in one store, under journal/<chunk>/<sequence>.
class Journal {
public:
    explicit Journal(KvStore& store) : store_(store) {}
    [[nodiscard]] std::uint64_t sequence(std::string_view chunk) const;
    // On a store with a writer the edit is in the view at once and durable when `done` runs on the writer thread.
    using Appended = std::function<void(bool ok, const Edit& e, const std::string& error)>;
    [[nodiscard]] bool append(Edit& e, std::string& error, Appended done = {});
    [[nodiscard]] bool deferred() const noexcept;  // the store has a writer: appends complete later
    [[nodiscard]] bool retract(const Edit& e, std::string& error);  // the appended edit again, when it did not apply
    [[nodiscard]] std::vector<Edit> edits(std::string_view chunk, std::uint64_t after = 0) const;
    [[nodiscard]] std::vector<std::string> chunks() const;
    [[nodiscard]] std::uint64_t bytes(std::string_view chunk) const;
private:
    KvStore& store_;
    mutable std::map<std::string, std::uint64_t, std::less<>> heads_;  // each chunk's newest sequence, read from the store once
};

struct ChunkState {
    std::string name;
    scene::SceneHandle handle;
    std::string content;                 // SHA-256 of the document's files as the world loaded them
    std::uint64_t sequence = 0;          // the newest edit applied
    std::uint32_t swaps = 0;
    std::uint32_t entities = 0;
    std::vector<std::uint64_t> loaded_stables;  // sorted StableIds created by the document itself
};

// The chunks of one world with their journals; a server owns the journal, a client applies what the server sends.
class LiveWorld {
public:
    LiveWorld(ecs::World& world, scene::Project project, KvStore* store);
    ~LiveWorld();
    LiveWorld(const LiveWorld&) = delete;
    LiveWorld& operator=(const LiveWorld&) = delete;

    [[nodiscard]] bool load(std::string_view chunk, std::string& error);
    // Server: appends the edit to the chunk's journal, applies it and announces it (on_edit). On a store with a writer and a `post`,
    // edit returns at the append and the apply, the announcement and `settled` follow on the world's thread once the frame synced.
    using Settled = std::function<void(bool ok, const Edit& e, const std::string& error)>;
    [[nodiscard]] bool edit(Edit& e, std::string& error, Settled settled = {});
    // Client: applies an edit the server announced; an edit out of sequence or of a chunk not loaded is kept until it fits.
    [[nodiscard]] bool receive(const Edit& e, std::string& error);
    // Reloads a chunk from its files (through the current content mount) and applies its journal again.
    [[nodiscard]] bool swap(std::string_view chunk, std::string& error);
    // Swaps every loaded chunk whose files changed; their names go to `swapped`.
    [[nodiscard]] bool swap_changed(std::vector<std::string>& swapped, std::string& error);
    // A streamed chunk the residency committed: its journal's edits after `after` applied (the rest are in its captured state).
    [[nodiscard]] bool activated(std::string_view chunk, std::uint64_t after, std::string& issues);
    // The chunk leaves the world: a scene chunk is unloaded, a streamed one forgotten (the residency destroys its rows); its journal stays.
    [[nodiscard]] bool unload(std::string_view chunk, std::string& error);

    [[nodiscard]] const std::vector<ChunkState>& chunks() const noexcept JAGE_LIFETIMEBOUND { return chunks_; }
    [[nodiscard]] const ChunkState* chunk(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
    // Document name when e's non-zero StableId belongs to a loaded document's own content; empty for game spawns.
    [[nodiscard]] std::string_view document_of(ecs::Entity e) const noexcept;
    [[nodiscard]] Journal* journal() noexcept JAGE_LIFETIMEBOUND { return journal_.get(); }
    [[nodiscard]] ecs::World& world() noexcept { return world_; }
    [[nodiscard]] const scene::Project& project() const noexcept JAGE_LIFETIMEBOUND { return project_; }
    std::function<void(const Edit&)> on_edit;
    // Runs a completion on the world's thread; who hosts the server posts it to its step.
    std::function<void(std::function<void(LiveWorld&)>)> post;
    // A streamed world's chunk names: an edit of one that is not activated is journalled and applied at its activation.
    std::function<bool(std::string_view chunk)> streamed;
    // An edit of an object that is no entity: a static object of an activated chunk made one (manual 41, "Promotion").
    std::function<ecs::Entity(const Edit&, std::string&)> promote;
    // A spawn edit's new entity, for the chunk to take it.
    std::function<void(const Edit&, ecs::Entity)> spawned;

private:
    bool apply(const Edit& e, std::string& error);
    void settle(const Edit& e, bool ok, const std::string& written, const Settled& settled);
    bool apply_journal(ChunkState& c, std::string& error, std::uint64_t after = 0);
    ecs::World& world_;
    scene::Project project_;
    std::unique_ptr<scene::SceneManager> scenes_;
    std::unique_ptr<Journal> journal_;
    std::vector<ChunkState> chunks_;
    std::vector<Edit> waiting_, applied_;  // a client's edits: out of sequence, and applied (again after a swap)
};

// directory_digest in hex: a listed link counts only when `root` accepts it.
[[nodiscard]] std::string document_hash(std::string_view directory, const platform::ResolvedRoot* root = nullptr);

}  // namespace jage::persist
