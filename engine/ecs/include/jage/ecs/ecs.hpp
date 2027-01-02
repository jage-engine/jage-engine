#pragma once
#include <functional>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <array>
#include <span>
#include <unordered_map>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core { class ThreadErrorScope; }

namespace jage::ecs {

// The entity component system (manual chapter 06).

constexpr std::size_t kChunkSize = 16 * 1024;
// Address space reserved per archetype: 256 MiB, or 256 KiB where every archetype and the graphics driver share 4 GiB.
[[nodiscard]] constexpr std::uint32_t reserved_slots(std::size_t pointer_bytes) noexcept { return pointer_bytes >= 8 ? 16384 : 16; }
constexpr std::uint32_t kReservedSlots = reserved_slots(sizeof(void*));

// The largest row in bytes of an archetype with `columns` components (columns are 16-byte aligned).
[[nodiscard]] constexpr std::size_t max_row_bytes(std::size_t columns) noexcept {
    const std::size_t padding = 16 * (columns + 1);
    return padding >= kChunkSize ? 0 : kChunkSize - padding;
}
// Rows per chunk, 0 when not even one row fits.
[[nodiscard]] constexpr std::uint32_t chunk_capacity(std::size_t columns, std::size_t row_bytes) noexcept {
    if (row_bytes == 0) return 1024u;
    return static_cast<std::uint32_t>(max_row_bytes(columns) / row_bytes);
}

struct Entity {
    std::uint32_t index = 0;
    std::uint32_t generation = 0;
    [[nodiscard]] bool valid() const noexcept { return generation != 0; }
    [[nodiscard]] std::uint64_t id() const noexcept { return (static_cast<std::uint64_t>(generation) << 32) | index; }
    static Entity from_id(std::uint64_t id) noexcept { return Entity{static_cast<std::uint32_t>(id), static_cast<std::uint32_t>(id >> 32)}; }
    friend bool operator==(Entity a, Entity b) noexcept { return a.index == b.index && a.generation == b.generation; }
};
constexpr Entity kNullEntity{};

using TypeId = std::uint64_t;  // schema::Type::hash

// A component type id from a C++ type declared with JAGE_COMPONENT.
template <typename T>
[[nodiscard]] constexpr TypeId type_id() noexcept { return core::fnv1a64(schema::StructTraits<T>::name); }

// A shared component value: the archetype splits by (type, value hash); the value is stored once
// per archetype, never per entity (render batching keys: mesh, material, layer).
struct SharedValue {
    TypeId type = 0;
    std::uint64_t value = 0;
};

// What brought rows to an archetype or took them from it (Query::rows_changed); type 0 for a whole entity.
enum class RowChangeKind : std::uint8_t { Create, Destroy, Add, Remove, SetShared, RemoveShared, Instantiate, Load, Replace };
struct RowChange {
    RowChangeKind kind = RowChangeKind::Create;
    TypeId type = 0;
    Entity entity;
};

class World;
class Archetype;
struct SystemDesc;
struct CommandOrder;
struct WorldHasher;
struct SnapshotIo;
struct Relayout;
struct BakedIo;

// A function every World's destructor calls first, for the state a subsystem keeps by a world's address or id (physics, csg, spline,
// audio, vfx, the C# scene flows); static initialisation only, the same function once, at most kMaxWorldDestroyHooks (one more is Fatal).
using WorldDestroyHook = void (*)(World&);
inline constexpr unsigned kMaxWorldDestroyHooks = 48;
void on_world_destroy(WorldDestroyHook hook);
// Called by every World::playback on the main thread after its records (static initialisation only); it may change the world.
using WorldPlaybackHook = void (*)(World&);
inline constexpr unsigned kMaxWorldPlaybackHooks = 8;
void on_world_playback(WorldPlaybackHook hook);

// True when `ptr` is the address of a currently live World without dereferencing `ptr`.
[[nodiscard]] bool world_alive(const void* ptr) noexcept;
// Immortal atomic live-id slot of a live World (holds world.id() while alive, 0 once destroyed), writing id to id_out; null and 0 otherwise.
// The word after it is the world's count of row changes (World::row_changes), which goes up once more when the world is destroyed.
[[nodiscard]] const std::atomic<std::uint64_t>* world_live_slot(const void* ptr, std::uint64_t* id_out = nullptr) noexcept;

// Non-ECS lifecycle observers (prefab visual-hold propagation across every clone path; zero ECS mutation).
using EntityInstantiateHook = void (*)(World& world, Entity source, Entity copy);
using EntityDestroyHook = void (*)(World& world, Entity entity);
inline constexpr unsigned kMaxEntityHooks = 16;
void on_entity_instantiate(EntityInstantiateHook hook);
void on_entity_destroy(EntityDestroyHook hook);

// A component that comes with another on create and add (Transform brings LocalToWorld); static initialisation only.
void imply_component(TypeId when, TypeId also);
// `types` plus the components they imply, each once and only while the row still fits one chunk.
void add_implied(std::vector<TypeId>& types);
// Every entity reference in a value of a schema type, nested structs and buffers included.
void visit_entity_refs(const schema::Type& type, void* value, const std::function<void(schema::EntityRef&)>& visit);
// A component that marks a prefab (replication's NetGhostPrefab): instantiate leaves it out and enables the copy; static initialisation only.
void mark_prefab_component(TypeId type);
[[nodiscard]] bool is_prefab_component(TypeId type) noexcept;
// A prefab marker whose presence makes the instance start disabled (a template's hidden entity); static initialisation only.
void mark_prefab_disabled_component(TypeId type);
[[nodiscard]] bool is_prefab_disabled_component(TypeId type) noexcept;
// Baked chunks (manual 06): mapped in place when the layout, references and buffers allow, migrated when a layout moved.
[[nodiscard]] std::vector<std::uint8_t> bake(const World& w);
struct BakedLoad {
    std::vector<Entity>* created = nullptr;           // the live entities in baked row order
    std::vector<std::uint8_t>* rewritten = nullptr;   // after a migration: this registry's bake of the rows, mapped like the input
    bool migrated = false;                            // out: a stored layout differed and the rows went through the ladder
};
// False, with an Error and nothing loaded, on a damaged file or a row the migration cannot read.
[[nodiscard]] bool load_baked(World& w, std::span<const std::uint8_t> bytes, BakedLoad& io);
[[nodiscard]] bool load_baked(World& w, std::span<const std::uint8_t> bytes, std::vector<Entity>* created = nullptr);

// A query's enable-bit conditions on one archetype (manual 06, "Enableable components"): component bit slots that must be
// on, that must be off, and of which one must be on.
struct RowFilter {
    std::vector<std::uint32_t> on, off, any;
    [[nodiscard]] bool empty() const noexcept { return on.empty() && off.empty() && any.empty(); }
};

// A chunk view handed to systems: column pointers are valid for the duration of the iteration.
struct ChunkView {
    Archetype* archetype = nullptr;
    std::uint32_t chunk_index = 0;
    std::uint32_t count = 0;
    const RowFilter* filter = nullptr;  // the query's component conditions on this archetype; null: the entity bit alone
    bool include_disabled = false;      // the query's: a disabled entity's row is one of its rows
    [[nodiscard]] std::span<const Entity> entities() const noexcept;
    [[nodiscard]] void* column(TypeId type) noexcept;             // nullptr when the archetype lacks it
    [[nodiscard]] const void* column_read(TypeId type) const noexcept;
    template <typename T> [[nodiscard]] std::span<T> get() noexcept {
        auto* p = static_cast<T*>(column(type_id<T>()));
        return {p, p != nullptr ? count : 0u};
    }
    template <typename T> [[nodiscard]] std::span<const T> get_read() const noexcept {
        const auto* p = static_cast<const T*>(column_read(type_id<T>()));
        return {p, p != nullptr ? count : 0u};
    }
    // The row's entity is enabled and its enable bits meet the query's component conditions.
    [[nodiscard]] bool enabled(std::uint32_t row) const noexcept;
    // The row is one of the query's: as `enabled`, the entity bit left out when the query includes disabled entities.
    [[nodiscard]] bool matches(std::uint32_t row) const noexcept { return ((row_word(row / 64) >> (row % 64)) & 1u) != 0; }
    // Rows 64 * word to 64 * word + 63 as `matches` answers them, rows past the count 0.
    [[nodiscard]] std::uint64_t row_word(std::uint32_t word) const noexcept;
    [[nodiscard]] bool entity_enabled(std::uint32_t row) const noexcept;  // the entity's bit alone
    // An enableable component's bit; false when the archetype lacks the component, true for a component that is not enableable.
    [[nodiscard]] bool component_enabled(std::uint32_t row, TypeId type) const noexcept;
    // Flips the bit in place (no structural change) and stamps the column's change version; false when the column has no bit.
    bool set_component_enabled(std::uint32_t row, TypeId type, bool enabled) noexcept;
    [[nodiscard]] std::uint32_t change_version(TypeId type) const noexcept;  // last world tick that wrote this column
    // Per-column write count within this chunk_serial (starts at 1 in new/restored chunks; row removal leaves it unchanged); 0 if absent.
    [[nodiscard]] std::uint64_t write_stamp(TypeId type) const noexcept;
    // Never-reused identity of this chunk (a process-wide serial): caches of derived chunk data key by it.
    [[nodiscard]] std::uint64_t chunk_serial() const noexcept;
    // World tick of the last `set_enabled` on a row of this chunk (or of its creation): enable bits are no column,
    // so a cache of rows read through `enabled` compares this next to the column versions.
    [[nodiscard]] std::uint32_t enabled_version() const noexcept;
    // Enable and row-change count within this chunk_serial (starts at 1 in new/restored chunks; advances on row removal and enable toggles).
    [[nodiscard]] std::uint64_t enabled_stamp() const noexcept;
    void mark_changed(TypeId type) noexcept;                                   // stamps the current world tick
    [[nodiscard]] std::uint64_t shared_value(TypeId type) const noexcept;
};

// A query (manual 06, "Queries"); matched archetypes are cached and refreshed when archetypes are added. An enableable
// component in `all` or `any` counts only while its bit is on, one in `none` excludes a row only while its bit is on.
struct QueryDesc {
    std::vector<TypeId> all{};
    std::vector<TypeId> none{};
    std::vector<TypeId> any{};
    std::vector<SharedValue> shared{};  // archetype must carry exactly this shared value
    bool include_disabled = false;    // rows of disabled entities too
    std::vector<TypeId> disabled{};     // present with the enable bit off
    std::vector<TypeId> present{};      // present whatever its enable bit
    std::vector<TypeId> shared_types{};  // the archetype carries a shared value of each type, any value
    std::vector<TypeId> absent{};       // the archetype lacks it, whatever an enable bit would say
};

class Query {
public:
    Query(World& world, QueryDesc desc);
    [[nodiscard]] std::size_t entity_count();  // a popcount per 64 rows
    [[nodiscard]] bool any();                  // stops at the first row
    // Replaces filters for the named types and rematches archetypes. Empty clears all exact filters.
    void set_shared_filter(std::span<const SharedValue> values);
    // Main thread, outside a phase: the entity bit, or a component's bit, of every row the query holds; no structural change.
    void set_enabled(bool enabled);
    std::size_t set_component_enabled(TypeId type, bool enabled);  // the rows that carry the bit
    // Main thread, outside a phase: destroys every row the query holds, an archetype whose rows all match at once; the count.
    std::size_t destroy_entities();
    // Rows of this query's archetypes came or went after `since`, a value World::row_changes had; `out` is what did it first, of the
    // last changes the archetypes keep.
    [[nodiscard]] bool rows_changed(std::uint64_t since, RowChange& out);
    // Visits every chunk; `fn(ChunkView&)` iterates rows. Disabled rows are skipped by `enabled`.
    template <typename Fn> void each_chunk(Fn&& fn) { refresh(); for (ChunkView& v : views_) fn(v); }
    [[nodiscard]] std::span<ChunkView> chunks() JAGE_LIFETIMEBOUND { refresh(); return views_; }
    [[nodiscard]] const QueryDesc& desc() const noexcept JAGE_LIFETIMEBOUND { return desc_; }
    [[nodiscard]] std::vector<TypeId> read_set() const;   // for the job scheduler: all, any, present, disabled and enableable none types
    [[nodiscard]] std::vector<TypeId> write_set() const;  // declared by the system, see System
private:
    void match();    // the archetypes, when one was added or the world's were replaced
    void refresh();  // the archetypes and their chunks
    World& world_;
    QueryDesc desc_;
    std::uint32_t archetype_count_seen_ = 0;
    std::uint64_t structure_seen_ = 0;  // World::structure_ when matched_ was built (a snapshot restore replaces every archetype)
    std::vector<Archetype*> matched_;
    std::vector<RowFilter> filters_;  // per matched archetype
    [[nodiscard]] bool between_steps(const char* op) const;  // an Error when called from a worker or inside a CommandScope
    std::vector<ChunkView> views_;
};

// Deferred structural changes: keyed command buffers played back in key order (manual chapter 06).
struct CommandKey {
    std::uint32_t epoch = 0;
    std::uint32_t group = 0;
    std::uint64_t item = 0;
    friend constexpr auto operator<=>(const CommandKey&, const CommandKey&) = default;
};

class CommandBuffer {
public:
    CommandBuffer(const CommandBuffer&) = delete;
    CommandBuffer& operator=(const CommandBuffer&) = delete;
    // Placeholder generation: kPlaceholder | slot << kScopeBits | scope; real ones stay below.
    static constexpr std::uint32_t kPlaceholder = 0x80000000u;
    static constexpr unsigned kScopeBits = 21;
    static constexpr std::uint32_t kMaxScopes = 1u << kScopeBits;  // per job worker between two playbacks
    static constexpr unsigned kMaxSlots = 1u << (31 - kScopeBits);  // job workers a world records from (1024)
    static constexpr std::uint32_t kLooseGroup = 0xFFFFFFFFu;        // the key group of a job worker outside every scope
    Entity create(std::span<const TypeId> types = {});  // returns a placeholder resolved at playback
    template <typename... Ts> Entity create() {
        if constexpr (sizeof...(Ts) == 0) return create(std::span<const TypeId>{});
        else { const TypeId t[] = {type_id<Ts>()...}; return create(t); }
    }
    void destroy(Entity e);
    void add(Entity e, TypeId type);
    void remove(Entity e, TypeId type);
    void set(Entity e, TypeId type, const void* value, std::size_t size);
    template <typename T> void set(Entity e, const T& value) {
        if constexpr (std::is_trivially_copyable_v<T>) set_trivial(e, type_id<T>(), &value, sizeof(T));
        else set(e, type_id<T>(), &value, sizeof(T));
    }
    void set_enabled(Entity e, bool enabled);
    void set_component_enabled(Entity e, TypeId type, bool enabled);
    void set_shared(Entity e, SharedValue sv);
    void remove_shared(Entity e, TypeId type);
    void note_instantiated(Entity placeholder, Entity source);
    // A value of a type with buffers, default-constructed, set at playback: the caller fills it until then (Unity's SetBuffer).
    // nullptr for an unknown or trivial type (its bytes live in the record stream, which moves).
    void* set_in_place(Entity e, TypeId type) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool empty() const noexcept { return ops_.empty(); }
    void clear() noexcept;
    ~CommandBuffer() { clear(); }
private:
    friend class World;
    friend class CommandScope;
    friend class Query;
    friend struct CommandOrder;
    friend struct WorldHasher;
    friend struct SnapshotIo;
    CommandBuffer(World& w, unsigned slot) : world_(&w), slot_(slot) {}
    enum class Op : std::uint8_t { Create, Destroy, Add, Remove, Set, Enable, Shared, EnableComponent };  // Shared with flag: removed
    // Set: bytes in data_ or (flag) an owned block index; Create: TypeId array in data_.
    struct Record { Op op; bool flag; Entity e; TypeId type; std::uint32_t data_offset; std::uint32_t data_size; std::uint64_t shared; };
    struct Owned { const schema::Type* type; std::unique_ptr<std::uint8_t[]> bytes; };
    void set_trivial(Entity e, TypeId type, const void* value, std::size_t size);
    struct Segment { CommandKey key; std::uint32_t scope; std::uint32_t first; };  // records [first, next segment's first)
    static constexpr std::uint32_t kNoScope = 0xFFFFFFFFu;
    std::uint32_t current_scope();   // the scope recordings go to now (allocated on first use)
    [[nodiscard]] CommandKey current_key() const noexcept;
    void push(const Record& r);      // opens a segment when the key or the scope changed
    void open_segment();
    std::uint32_t append(const void* bytes, std::size_t size);
    std::vector<Record> ops_;
    std::vector<std::uint8_t> data_;
    std::vector<Owned> owned_;
    std::vector<Segment> segments_;
    std::vector<std::uint32_t> scope_placeholders_;  // placeholders created per scope
    std::unordered_map<std::uint64_t, Entity> instantiated_sources_;  // placeholder id -> source prefab for cmd_instantiate
    World* world_ = nullptr;
    unsigned slot_ = 0;                // the job worker this buffer belongs to (0: the main thread)
    [[nodiscard]] bool scoped() const noexcept { return scoped_.load(std::memory_order_relaxed); }
    void set_scoped(bool open) noexcept { scoped_.store(open, std::memory_order_relaxed); }
    std::atomic<bool> scoped_{false};  // inside a CommandScope; the main thread's checks read it while the worker writes it
    CommandKey key_{};                 // the CommandScope's key while scoped_
    std::uint32_t scope_ = kNoScope;   // the current scope's index while scoped_
    std::uint32_t loose_scope_ = kNoScope;  // the scope of recordings outside every CommandScope
    bool open_ = false;                // the last segment carries the current key and scope
    std::uint32_t last_types_ = kNoScope;   // data offset of the last create's types, shared by an equal next create
    std::uint32_t last_types_size_ = 0;
};

// Keys this thread's recordings with (epoch, group, item); the previous key returns on destruction.
class CommandScope {
public:
    CommandScope(World& world, std::uint32_t group, std::uint64_t item);
    ~CommandScope();
    CommandScope(const CommandScope&) = delete;
    CommandScope& operator=(const CommandScope&) = delete;
private:
    CommandBuffer* buffer_;
    CommandKey saved_key_;
    std::uint32_t saved_scope_;
    bool saved_scoped_;
};

// How run_systems executes a phase; the result is the same bits either way.
enum class PhaseExecution : std::uint8_t {
    Auto,      // on the calling thread unless the job pool is estimated to finish the phase sooner (the threshold below)
    Inline,    // every chunk call on the calling thread, systems in span order, chunks in query order
    Parallel,  // through the job pool whatever the size (the worker-count runs of the determinism harness)
};
[[nodiscard]] std::string_view phase_execution_name(PhaseExecution m) noexcept;  // "auto", "inline", "parallel"
[[nodiscard]] bool parse_phase_execution(std::string_view text, PhaseExecution& out) noexcept;
// Auto runs a phase inline while its estimated work is at most its estimated time on the pool.
inline constexpr std::uint32_t kDefaultDispatchCostNs = 50'000;
// The clock run_systems reads around a system's chunk calls, in nanoseconds; a test sets its own to make the Auto decision exact.
using PhaseClock = std::int64_t (*)() noexcept;
struct PhaseStats {
    std::uint64_t inline_phases = 0;    // run_systems calls executed on the calling thread
    std::uint64_t parallel_phases = 0;  // run_systems calls executed on the job pool
};

// Makes the calling job worker the thread that drives the world (manual chapter 06, "Many worlds").
class WorldDriver {
public:
    explicit WorldDriver(World& w) noexcept;
    ~WorldDriver();
    WorldDriver(const WorldDriver&) = delete;
    WorldDriver& operator=(const WorldDriver&) = delete;
private:
    World& world_;
    bool outer_ = false;  // not nested inside another driver of this thread
};

class World {
public:
    World();
    ~World();
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    // Never-reused identity of this world (a process-wide counter): caches that outlive a world key by it.
    [[nodiscard]] std::uint64_t id() const noexcept { return id_; }

    // Whether the calling thread records inside a CommandScope, a system's chunk call; the main thread or a job worker only.
    [[nodiscard]] bool in_command_scope() const;
    // Direct structural changes: main thread, outside the system schedule.
    Entity create(std::span<const TypeId> types = {});  // kNullEntity when the row fits no chunk
    template <typename... Ts> Entity create() {
        if constexpr (sizeof...(Ts) == 0) return create(std::span<const TypeId>{});
        else { const TypeId t[] = {type_id<Ts>()...}; return create(t); }
    }
    void destroy(Entity e);
    void destroy_entities(std::vector<Entity> entities);
    [[nodiscard]] std::uint64_t destroy_links_examined() const noexcept { return destroy_links_examined_; }
    [[nodiscard]] bool alive(Entity e) const noexcept;
    bool add(Entity e, TypeId type);  // true when the entity has the component afterwards, false when not alive or the row fits no chunk
    [[nodiscard]] bool can_add(Entity e, TypeId type) const noexcept;  // false when not alive or the row would fit no chunk
    void remove(Entity e, TypeId type);
    [[nodiscard]] bool has(Entity e, TypeId type) const noexcept;
    template <typename T> [[nodiscard]] bool has(Entity e) const noexcept { return has(e, type_id<T>()); }
    [[nodiscard]] void* get(Entity e, TypeId type) noexcept JAGE_LIFETIMEBOUND;           // nullptr without the component
    [[nodiscard]] const void* get_read(Entity e, TypeId type) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint32_t change_version(Entity e, TypeId type) const noexcept;     // 0 without the component
    template <typename T> [[nodiscard]] T* get(Entity e) noexcept JAGE_LIFETIMEBOUND { return static_cast<T*>(get(e, type_id<T>())); }
    template <typename T> [[nodiscard]] const T* get_read(Entity e) const noexcept JAGE_LIFETIMEBOUND { return static_cast<const T*>(get_read(e, type_id<T>())); }
    template <typename T> bool set(Entity e, const T& v) {
        if (!has<T>(e) && !add(e, type_id<T>())) return false;
        T* p = get<T>(e);
        if (p == nullptr) return false;
        *p = v;
        return true;
    }
    // Change one entity. The saved Enabled field applies to a subtree at scene or prefab creation.
    // To hide a group, save the enabled members, disable them and restore only those members (manual 11).
    void set_enabled(Entity e, bool enabled);
    [[nodiscard]] bool enabled(Entity e) const noexcept;
    // An enableable component's bit: no move, the column's change version stamped; an Error for a type without one.
    void set_component_enabled(Entity e, TypeId type, bool enabled);
    [[nodiscard]] bool component_enabled(Entity e, TypeId type) const noexcept;  // present and on (true for a type without a bit)
    void set_shared(Entity e, SharedValue sv);  // moves the entity to the archetype with that value
    void remove_shared(Entity e, TypeId type);   // moves it to the archetype without a value of the type
    [[nodiscard]] std::uint64_t shared_value(Entity e, TypeId type) const noexcept;
    [[nodiscard]] bool has_shared(Entity e, TypeId type) const noexcept;
    void destroy_all();
    // The archetype holding `e`, null when it is not alive.
    [[nodiscard]] const Archetype* archetype_of(Entity e) const noexcept JAGE_LIFETIMEBOUND { return alive(e) ? locations_[e.index].archetype : nullptr; }
    // The chunk that holds `e`, disabled or not; a view without an archetype when it is not alive.
    [[nodiscard]] ChunkView chunk_of(Entity e) const noexcept;
    // The entity's chunk still maps the bytes load_baked gave it: nothing in that chunk was written, added or removed since.
    [[nodiscard]] bool unwritten(Entity e) const noexcept;
    // A new entity with the components, shared values and enabled state of `prefab`, values copied; null when it is not alive.
    Entity instantiate(Entity prefab);

    // Inside the fixed groups of this world's simulation step (a count: steps nest); any thread may read it.
    [[nodiscard]] bool in_step() const noexcept { return step_depth_.load(std::memory_order_acquire) != 0; }
    void enter_step() noexcept { step_depth_.fetch_add(1, std::memory_order_release); }
    void leave_step() noexcept { step_depth_.fetch_sub(1, std::memory_order_release); }

    // Ticks and change tracking: systems compare a column's change version with the tick they last ran.
    [[nodiscard]] std::uint32_t tick() const noexcept { return tick_; }
    void advance_tick() noexcept { ++tick_; }
    // Counts chunks that changed address (a mapped chunk copied on its first write, a slab grown under owned chunks).
    [[nodiscard]] std::uint64_t chunk_moves() const noexcept { return chunk_moves_; }
    // Bumped when a snapshot restore or a relayout replaces archetypes, their chunks and their change versions.
    [[nodiscard]] std::uint64_t structure() const noexcept { return structure_; }
    // Goes up with every row that comes to an archetype or leaves one, and with every bump of structure().
    [[nodiscard]] std::uint64_t row_changes() const noexcept { return row_changes_->load(std::memory_order_relaxed); }
    // Bumped by every snapshot restore: the components hold the snapshot's values, side tables kept beside them do not.
    [[nodiscard]] std::uint64_t restores() const noexcept { return restores_; }
    // Moves when a type is written after the last arm_writes (the first stamp of its change version since, any row added or
    // removed); 0 for a type never stored. A reader arms after its run, then keeps the counts: no shared write per row.
    [[nodiscard]] std::uint64_t writes(TypeId type) const noexcept;
    void arm_writes() noexcept { write_epoch_.fetch_add(1, std::memory_order_relaxed); }
    // A reader of the counts marks the types it reads while it runs; builds with assertions name a write to one of them.
    void guard_writes(std::span<const TypeId> types) noexcept;
    void unguard_writes() noexcept { guarded_count_.store(0, std::memory_order_relaxed); }
    // A type's write count and the arm it last counted under.
    struct WriteCount {
        std::atomic<std::uint64_t> count{0}, epoch{0};
        void note(std::uint64_t now) noexcept {
            if (epoch.load(std::memory_order_relaxed) == now) return;
            epoch.store(now, std::memory_order_relaxed);
            count.fetch_add(1, std::memory_order_relaxed);
        }
    };

    // Command buffers: playback applies every buffer's records in key order (manual chapter 06).
    [[nodiscard]] CommandBuffer& commands() JAGE_LIFETIMEBOUND;
    // Main thread: starts a new command epoch and sizes the per-worker storage for the job pool.
    void command_barrier();
    [[nodiscard]] std::uint32_t command_epoch() const noexcept { return epoch_; }
    void playback();
    // The records a playback would apply, over every buffer.
    [[nodiscard]] std::size_t pending_command_count() const noexcept;
    // A subsystem with records of its own (applied by its playback hook) asks for the next playback; the playback clears it.
    void request_playback() noexcept { playback_requested_ = true; }
    [[nodiscard]] bool playback_requested() const noexcept { return playback_requested_; }

    // Phase execution of run_systems and the dispatch cost per system that Auto uses; main thread.
    void set_phase_execution(PhaseExecution m) noexcept { execution_ = m; }
    [[nodiscard]] PhaseExecution phase_execution() const noexcept { return execution_; }
    void set_dispatch_cost_ns(std::uint32_t ns) noexcept { dispatch_cost_ns_ = ns; }
    [[nodiscard]] std::uint32_t dispatch_cost_ns() const noexcept { return dispatch_cost_ns_; }
    // The cost measurement's clock (null: the platform's monotonic clock); every job worker calls it.
    void set_phase_clock(PhaseClock clock) noexcept { phase_clock_ = clock; }
    [[nodiscard]] PhaseClock phase_clock() const noexcept { return phase_clock_; }
    [[nodiscard]] const PhaseStats& phase_stats() const noexcept JAGE_LIFETIMEBOUND { return phase_stats_; }
    // every chunk call of this world reports its errors into this scope, whatever thread runs it
    void set_error_scope(core::ThreadErrorScope* s) noexcept { error_scope_ = s; }
    [[nodiscard]] core::ThreadErrorScope* error_scope() const noexcept { return error_scope_; }

    [[nodiscard]] std::size_t entity_count() const noexcept { return alive_; }
    [[nodiscard]] std::size_t archetype_count() const noexcept { return archetypes_.size(); }
    [[nodiscard]] std::size_t chunk_count() const noexcept;
    [[nodiscard]] std::span<const std::unique_ptr<Archetype>> archetypes() const noexcept JAGE_LIFETIMEBOUND { return archetypes_; }

private:
    friend class Query;
    friend class Archetype;
    friend struct ChunkView;
    friend class CommandBuffer;
    friend class CommandScope;
    friend class WorldDriver;
    friend struct CommandOrder;
    friend struct WorldHasher;
    friend void run_systems(World& w, std::span<SystemDesc> systems);
    friend struct SnapshotIo;
    friend struct Relayout;
    friend struct BakedIo;
    // the calling thread's buffer slot; a WorldDriver swaps the driver's and worker 0's
    [[nodiscard]] unsigned recording_slot() const;
    struct Location { Archetype* archetype = nullptr; std::uint32_t chunk = 0; std::uint32_t row = 0; };
    Archetype* archetype_for(std::span<const TypeId> types, std::span<const SharedValue> shared) JAGE_LIFETIMEBOUND;  // nullptr and an Error when a row fits no chunk
    bool move_entity(Entity e, Archetype* to);  // false and no change for a null target
    void place(Entity e, Archetype* a);
    Entity create_in(Archetype* a);  // a new entity with the archetype's defaults
    void unplace(Entity e);
    void destroy_row(Entity e);
    std::uint64_t next_row_change() noexcept {
        const std::uint64_t n = row_changes_->load(std::memory_order_relaxed) + 1;
        row_changes_->store(n, std::memory_order_relaxed);  // one writer: the world's main thread
        return n;
    }
    void archetypes_replaced() noexcept {
        ++structure_;
        change_ = RowChange{RowChangeKind::Replace, 0, kNullEntity};
        replaced_at_ = next_row_change();
    }

    std::unordered_map<TypeId, WriteCount> writes_;  // before archetypes_: their columns point into it
    std::atomic<std::uint64_t> write_epoch_{1};
    std::array<TypeId, 4> guarded_{};
    std::atomic<std::uint32_t> guarded_count_{0};
    std::atomic<bool> guard_reported_{false};
    void check_guarded_write(TypeId type, const schema::Type* schema) noexcept;
    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::unordered_map<std::uint64_t, Archetype*> archetype_index_;  // key: hash of sorted types and shared values
    std::vector<Location> locations_;
    std::vector<std::uint32_t> generations_;
    std::vector<std::uint32_t> free_;
    [[nodiscard]] CommandBuffer& command_slot(unsigned slot) JAGE_LIFETIMEBOUND;  // a job worker's buffer, never allocating off the main thread
    std::vector<std::unique_ptr<CommandBuffer>> buffers_;      // one per job worker, sized on the main thread
    std::uint32_t epoch_ = 0;
    bool playback_requested_ = false;
    std::size_t alive_ = 0;
    std::uint32_t tick_ = 1;
    std::uint64_t chunk_moves_ = 0;
    std::uint64_t destroy_links_examined_ = 0;
    std::mutex writable_mutex_;
    std::uint64_t id_ = 0;
    std::uint32_t live_slot_index_ = 0xFFFFFFFFu;
    PhaseExecution execution_ = PhaseExecution::Auto;
    std::uint32_t dispatch_cost_ns_ = kDefaultDispatchCostNs;
    PhaseClock phase_clock_ = nullptr;
    PhaseStats phase_stats_;
    // run_systems' storage, reused by every phase
    std::vector<ChunkView> phase_views_;
    std::vector<std::uint32_t> phase_spans_;
    struct PhasePlan { double work_ns = 0; double finish_ns = 0; std::size_t helpers = 0; };
    std::vector<PhasePlan> phase_plan_;
    std::uint64_t structure_ = 0;  // bumped when a snapshot restore replaces the archetypes: queries rebuild their matches
    std::atomic<std::uint64_t> own_row_changes_{0};
    std::atomic<std::uint64_t>* row_changes_ = &own_row_changes_;  // the word in the world's live slot, its own without one
    std::uint64_t replaced_at_ = 0;                                // row_changes() of the last bump of structure_
    RowChange change_;                                             // what the structural call that runs does
    std::uint64_t restores_ = 0;
    std::atomic<unsigned> driver_{0};  // 1 + the driving job worker, 0: none
    std::atomic<std::uint32_t> step_depth_{0};
    core::ThreadErrorScope* error_scope_ = nullptr;
};

// Archetype: the set of component types (sorted by id) plus shared values, and its chunks.
class Archetype {
public:
    // dense: fields cover every byte (hashed as one range); relocatable: memcpy moves a value; enable_slot: the bit array of an enableable type
    struct Column { TypeId type; const schema::Type* schema; std::uint32_t offset; std::uint32_t size; bool trivial; bool dense = false; bool relocatable = true; bool zero_default = false; std::int32_t enable_slot = -1; World::WriteCount* writes = nullptr; };
    [[nodiscard]] std::span<const Column> columns() const noexcept JAGE_LIFETIMEBOUND { return columns_; }
    [[nodiscard]] std::span<const SharedValue> shared() const noexcept JAGE_LIFETIMEBOUND { return shared_; }
    [[nodiscard]] bool has(TypeId type) const noexcept { return column_index(type) >= 0; }
    [[nodiscard]] int column_index(TypeId type) const noexcept;
    [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t chunk_count() const noexcept { return static_cast<std::uint32_t>(chunks_.size()); }
    [[nodiscard]] std::uint32_t chunk_rows(std::uint32_t chunk) const noexcept { return chunks_[chunk]->count; }
    [[nodiscard]] Entity entity_at(std::uint32_t chunk, std::uint32_t row) const noexcept { return chunks_[chunk]->entities[row]; }
    [[nodiscard]] std::size_t entity_count() const noexcept { return entities_; }
    [[nodiscard]] std::uint64_t row_change() const noexcept { return row_change_; }  // World::row_changes of the last row that came or went
    [[nodiscard]] bool trivial() const noexcept { return trivial_; }
    // Every column is relocatable: chunks bake as images and map in place unless a buffer overflowed.
    [[nodiscard]] bool relocatable() const noexcept { return relocatable_; }
    [[nodiscard]] bool has_entity_refs() const noexcept { return has_refs_; }
    [[nodiscard]] std::uint32_t enableable_count() const noexcept { return enableable_; }  // columns with an enable bit
    [[nodiscard]] std::uint32_t bit_words() const noexcept { return words_; }              // 64-bit words per bit array
    // The enable bits of enableable column `slot` in a chunk, bit_words() words.
    [[nodiscard]] const std::uint64_t* component_bits(std::uint32_t chunk, std::uint32_t slot) const noexcept JAGE_LIFETIMEBOUND {
        return chunks_[chunk]->component_bits.data() + std::size_t{slot} * words_;
    }
    [[nodiscard]] const std::uint64_t* entity_bits(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND { return chunks_[chunk]->enabled.data(); }

    // Owned chunk i lives at slab + i * kChunkSize in reserved address space (kReservedSlots slots); a slot is committed when
    // claimed. Growing past the reservation moves owned chunks like a structural change.
    [[nodiscard]] const std::uint8_t* chunk_data(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND { return chunks_[chunk]->data; }
    [[nodiscard]] bool chunk_owned(std::uint32_t chunk) const noexcept { return chunks_[chunk]->owned; }
    // Keeps the chunk's bytes allocated after the archetype moves or frees them; null for baked chunks.
    [[nodiscard]] std::shared_ptr<const void> chunk_storage(std::uint32_t chunk) const noexcept;
    [[nodiscard]] std::uint32_t slab_chunks() const noexcept { return slab_chunks_; }
    [[nodiscard]] std::uint32_t committed_slots() const noexcept { return committed_slots_; }
    [[nodiscard]] std::uint32_t mapped_chunks() const noexcept { return mapped_; }
    // Copies a mapped chunk into its slot (a no-op for an owned one); main thread, outside a phase.
    void make_writable(std::uint32_t chunk) { if (!chunks_[chunk]->owned) copy_to_slot(chunk); }
private:
    friend class World;
    friend class Query;
    friend struct ChunkView;
    friend struct WorldHasher;
    friend struct SnapshotIo;
    friend void run_systems(World& w, std::span<SystemDesc> systems);
    friend struct BakedIo;
    struct Chunk {
        std::uint64_t serial = 0;                   // process-wide allocation serial, never reused (ChunkView::chunk_serial)
        std::uint8_t* data = nullptr;              // the slab slot when owned, else mapped read-only
        bool owned = false;                         // `data` is this chunk's slot in the archetype's slab
        std::shared_ptr<const void> backing;        // keeps a forked snapshot alive while `data` maps its image
        std::vector<Entity> entities;               // one per row, outside the data block so mapped blocks stay untouched
        std::uint32_t count = 0;
        std::vector<std::uint32_t> versions;        // per column
        std::vector<std::uint64_t> write_stamps;    // per column: monotonic write count (not hashed or snapshotted)
        std::vector<std::uint64_t> enabled;         // bitmask, one bit per row
        void reset_unused_bits() noexcept {
            const auto reset = [this](std::uint64_t* bits) {
                std::size_t i = count / 64;
                if (count % 64 != 0) bits[i++] |= ~std::uint64_t{0} << (count % 64);
                for (; i < enabled.size(); ++i) bits[i] = ~std::uint64_t{0};
            };
            reset(enabled.data());
            for (std::size_t i = 0; i < component_bits.size(); i += enabled.size()) reset(component_bits.data() + i);
        }
        std::vector<std::uint64_t> component_bits;  // per enableable column (slot-major) words_ words, one bit per row
        std::uint32_t enabled_version = 0;          // world tick of the last set_enabled in this chunk
        std::uint64_t enabled_stamp = 0;            // monotonic enable and row change count (not hashed or snapshotted)
    };
    Chunk& new_chunk() JAGE_LIFETIMEBOUND;
    void start_chunk(Chunk& ch, std::uint32_t slot);         // as a new chunk, its slot zeroed
    std::uint32_t empty_chunk(std::uint32_t from);           // the lowest empty chunk from `from` on, started again, else a new one
    void copy_to_slot(std::uint32_t chunk);
    void reserve_slots(std::uint32_t chunks);
    void commit_slot(std::uint32_t chunk);
    [[nodiscard]] bool committed(std::uint32_t slot) const noexcept { return ((committed_[slot / 64] >> (slot % 64)) & 1u) != 0; }
    std::uint8_t* claim_slot(std::uint32_t chunk) JAGE_LIFETIMEBOUND;
    void zero_past_count(Chunk& ch) noexcept;
    Archetype(World& w, std::span<const TypeId> types, std::span<const SharedValue> shared);
    std::uint32_t add_row(Entity e);                    // returns chunk index << 16 | row
    void remove_row(std::uint32_t chunk, std::uint32_t row, Entity* moved);  // swap-remove, tells which entity moved into the slot
    void* cell(std::uint32_t chunk, int column, std::uint32_t row) noexcept JAGE_LIFETIMEBOUND;
    void note_rows() noexcept {
        row_change_ = world_.next_row_change();
        change_ = world_.change_;
    }
    World& world_;
    std::uint64_t row_change_ = 0;  // World::row_changes of the last row that came or went, and what did it
    RowChange change_;
    std::vector<Column> columns_;
    // A column's change version, monotonic write stamp and type write count, together.
    void stamp(Chunk& ch, std::size_t column, std::uint32_t tick) noexcept {
        ch.versions[column] = tick;
        ++ch.write_stamps[column];
        if (columns_[column].writes != nullptr) columns_[column].writes->note(world_.write_epoch_.load(std::memory_order_relaxed));
#if !defined(NDEBUG)
        if (world_.guarded_count_.load(std::memory_order_relaxed) != 0) world_.check_guarded_write(columns_[column].type, columns_[column].schema);
#endif
    }
    void stamp_enabled(Chunk& ch, std::uint32_t tick) noexcept {
        ch.enabled_version = tick;
        ++ch.enabled_stamp;
    }
    // Rows came or went without a stamp: every column's type counts a write.
    void count_row_change() noexcept {
        for (const Column& c : columns_)
            if (c.writes != nullptr) c.writes->count.fetch_add(1, std::memory_order_relaxed);
        note_rows();
    }
    std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> field_spans_;  // per column of a trivial type with padding: the bytes its fields cover
    std::vector<SharedValue> shared_;
    std::vector<std::unique_ptr<Chunk>> chunks_;
    std::shared_ptr<std::uint8_t> slab_;              // slab_chunks_ reserved slots of kChunkSize bytes
    std::shared_ptr<std::atomic<std::uint64_t>> slab_committed_;  // committed bytes of slab_, released with slab_
    std::uint32_t slab_chunks_ = 0;
    std::vector<std::uint64_t> committed_;           // one bit per slot: memory behind it
    std::uint32_t committed_slots_ = 0;
    std::uint32_t mapped_ = 0;                        // chunks with owned == false
    std::uint32_t capacity_ = 0;
    std::uint32_t words_ = 0;                         // (capacity_ + 63) / 64
    std::uint32_t enableable_ = 0;
    std::uint32_t free_hint_ = 0;                     // no chunk below it has a free row
    std::size_t entities_ = 0;
    bool trivial_ = true;
    bool relocatable_ = true;
    bool has_refs_ = false;
};

inline bool ChunkView::entity_enabled(std::uint32_t row) const noexcept {
    return ((archetype->chunks_[chunk_index]->enabled[row / 64] >> (row % 64)) & 1u) != 0;
}
// Inline without calls, so a loop over a view without a filter keeps its loads hoisted.
inline bool ChunkView::enabled(std::uint32_t row) const noexcept {
    const Archetype::Chunk& ch = *archetype->chunks_[chunk_index];
    const std::size_t w = row / 64;
    const std::uint64_t bit = std::uint64_t{1} << (row % 64);
    if ((ch.enabled[w] & bit) == 0) return false;
    if (filter == nullptr) return true;
    const std::uint64_t* bits = ch.component_bits.data();
    const std::size_t stride = archetype->words_;
    for (const std::uint32_t s : filter->on)
        if ((bits[s * stride + w] & bit) == 0) return false;
    for (const std::uint32_t s : filter->off)
        if ((bits[s * stride + w] & bit) != 0) return false;
    if (filter->any.empty()) return true;
    for (const std::uint32_t s : filter->any)
        if ((bits[s * stride + w] & bit) != 0) return true;
    return false;
}

struct SystemDesc {
    std::string_view name;
    std::string_view subsystem = "ecs";
    Query* query = nullptr;
    std::vector<TypeId> writes;
    void (*fn)(World&, ChunkView&, void* user) = nullptr;
    void* user = nullptr;
    std::vector<TypeId> reads;  // read outside the query (random access); the query's own types count anyway
    // Moving average of nanoseconds per row, kept by run_systems; 0 until the first run.
    float ns_per_row = 0;
    // Evaluated on the owner thread before a mapped chunk is made writable.
    bool (*select_chunk)(const ChunkView&, void* user) = nullptr;
};
// Runs the systems as one phase, inline or on the pool per PhaseExecution; main thread.
void run_systems(World& w, std::span<SystemDesc> systems);

// The runtime form of a JAGE_SYSTEM declaration: its name, subsystem, writes and reads; the caller supplies the query, the chunk function and the user data.
[[nodiscard]] SystemDesc system_desc(const schema::SystemType& declaration, Query* query, void (*fn)(World&, ChunkView&, void* user), void* user = nullptr);
[[nodiscard]] SystemDesc system_desc(std::string_view declared_name, Query* query, void (*fn)(World&, ChunkView&, void* user), void* user = nullptr);

// XXH64 over the whole state in a fixed order (manual chapter 06); `parts` names each contribution.
struct WorldHashPart {
    std::string_view name;
    TypeId type = 0;          // 0 for the non-component parts
    std::uint64_t hash = 0;
};
struct WorldHash {
    std::uint64_t value = 0;
    std::vector<WorldHashPart> parts;
};
[[nodiscard]] WorldHash hash_world(const World& w);
[[nodiscard]] std::uint64_t world_hash(const World& w);
// The world hash's walk over one value of a schema type: its fields and buffers, never its padding.
[[nodiscard]] std::uint64_t value_hash(const schema::Type& type, const void* value, std::uint64_t seed);

}  // namespace jage::ecs

JAGE_FP_STRICT_END
