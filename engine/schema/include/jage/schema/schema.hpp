#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/loop_time.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::schema {

// The component schema: the single source for layout, serialisation, inspector, docs and the C# surface (manual 03).

enum class Kind : std::uint8_t {
    Bool, I8, I16, I32, I64, U8, U16, U32, U64, F32, F64,
    Vec2, Vec3, Vec4, Quat, Color, StringId, Enum, EntityRef, AssetRef, Struct, Buffer,
    Vec3d, Quatd,  // double precision, appended so the values of the kinds before them stay
    LocalizedString, LocalizedAsset  // a localisation term key, appended likewise
};
[[nodiscard]] std::string_view kind_name(Kind k) noexcept;

// A replication hint: the field travels with `bits` bits per component over [lo, hi], or in steps of `precision` without a range (kStep:
// a position in metres to the millimetre). Part of the declaration, not of the stored value.
struct Quantisation {
    std::uint32_t bits = 0;      // 0: no hint
    double min = 0, max = 0;     // the encoded range of each component
    double precision = 0;        // the smallest step: (max - min) / (2^bits - 1), or the step of a kStep hint
    static constexpr std::uint32_t kInvalid = 0xFFFFu;  // bits of a hint the declaration got wrong; reported and dropped when the type registers
    static constexpr std::uint32_t kStep = 0xFFFEu;     // bits of a hint in steps of `precision` over any value
    [[nodiscard]] bool active() const noexcept { return bits != 0; }
    [[nodiscard]] bool stepped() const noexcept { return bits == kStep; }
};

// Who receives a replicated field (manual 27 "Schema-declared replication").
enum class ReplicateTo : std::uint8_t { All = 0, Owner = 1, NonOwner = 2 };

struct Field {
    std::string_view name;
    Kind kind{};
    std::uint32_t offset = 0;      // bytes from the start of the owning struct
    std::uint32_t size = 0;        // bytes of one element
    std::uint32_t count = 1;       // fixed array length, 1 for a scalar
    std::uint64_t type = 0;        // Enum, Struct: hash of the nested type; AssetRef: hash of the asset type name
    Kind element{};                // Buffer: the element kind (Struct elements name their type in `type`)
    std::uint32_t element_size = 0;
    double min = 0, max = 0, step = 0;
    bool has_min = false, has_max = false, has_step = false;
    bool replicated = false, predicted = false, hidden = false, read_only = false;
    bool interpolated = false;     // replicated: remote clients interpolate it between snapshots (manual 27)
    bool not_sent = false;         // an input's field that stays on the client: its command leaves it out, the server sees the default
    std::string_view ledger;
    bool not_saved = false;        // a component's field no save record holds: a restore keeps the entity's value
    ReplicateTo send_to = ReplicateTo::All;  // replicated: to every client, only the ghost's owner, or everyone but the owner
    bool loop_fraction = false;    // U64 displayed in loops at a resolution of 2^-64
    bool ecef = false;             // Vec3d: an ECEF position in metres; the inspector also shows and edits it as latitude, longitude, height
    double period = 0;             // an angle-like float: values a whole period apart are equal (reconciliation compares modulo it)
    Quantisation quant;            // replicated fields: bits and range on the wire
    std::string_view doc;
    std::string_view group;  // optional inspector group header for consecutive fields
    // Buffer: entry 0 is always the value of this field of the same kind (from_json and to_json write it, read-only in the inspector).
    std::string_view first_is;
    std::int32_t first_is_field = -1;  // its index in the type's fields, set when the type registers
    std::string_view keyed;        // Buffer of structs: the field that identifies an entry
    std::string_view choices;      // a whole number valued by a named project table ("sorting_layers"): the inspector lists its names
    bool mask = false;             // with choices: a bit mask whose bits the table names ("render_layers"); the inspector lists them as checks
    std::string_view shown_when;   // "kind=Point|Spot": the inspector shows the field only while that field of the same struct holds one of the values
    std::string_view inspector;    // inspector attributes "key=value;key" (groups, tabs, conditions, tables; manual 14, "Inspector attributes")
    std::uint32_t inline_capacity = 0;  // Buffer: elements stored inline after the BufferHeader, 0 for a heap-only script buffer
    // Buffer access, type-erased: set by the builder for Buffer fields.
    std::size_t (*buffer_size)(const void* field) = nullptr;
    void (*buffer_resize)(void* field, std::size_t n) = nullptr;
    void* (*buffer_data)(void* field) = nullptr;
};

using MigrationFn = void (*)(core::json::Value& object);  // transforms the JSON of version n into n+1
using MigrationStepFn = bool (*)(core::json::Value& object, void* context);  // false on failure; for a step registered with a context

struct Migration {
    std::uint32_t from;
    MigrationFn fn;
    MigrationStepFn step;  // set instead of fn for a step with a context
    void* context;
    std::uint64_t owner;   // the unit whose code the step is; 0: the declaring binary, never removed
};

struct EnumEntry {
    std::string_view name;
    std::int64_t value;
};

// Where a discrete event goes. Local stays in the process; the others cross the network reliable and exactly once.
enum class EventRoute : std::uint8_t { Local = 0, ServerToClients = 1, ServerToOwner = 2, ClientToServer = 3 };
[[nodiscard]] std::string_view event_route_name(EventRoute r) noexcept;  // "local", "server-to-clients", "server-to-owner", "client-to-server"

// Consent category gating a versioned telemetry event declaration (manual 51).
enum class TelemetryCategory : std::uint8_t { Usage = 0, Crash = 1 };
[[nodiscard]] std::string_view telemetry_category_name(TelemetryCategory c) noexcept;  // "usage", "crash"

enum class WidgetKind : std::uint8_t { Default, Curve, Gradient };

// Where a module's library goes (jage_module, manual 01): both players, one of them, or the editor alone.
enum class LibraryPlace : std::uint8_t { Everywhere, Client, Server, Editor };

struct Type {
    std::string_view name;
    std::uint64_t hash = 0;        // fnv1a64(name): stable across modules, builds and years
    std::uint32_t version = 1;
    std::uint32_t size = 0, align = 0;
    bool is_component = false;     // false for nested structs and events
    bool is_event = false;         // an event payload (JAGE_EVENT): serialised, migrated and validated like a struct
    bool is_telemetry = false;     // a versioned telemetry event payload (JAGE_TELEMETRY_EVENT)
    TelemetryCategory telemetry_category = TelemetryCategory::Usage;  // telemetry events only
    bool presentation = false;     // presentation state (VFX): outside the world hash; Presentation systems may write it
    bool enableable = false;       // a per-row enable bit beside the column (manual 06, "Enableable components")
    bool not_saved = false;        // a component no save record holds: a restore never adds it (manual 33)
    bool client_chunk = false;     // also keep this simulation component in streamed client chunks
    bool carry_on_handover = false;
    bool bake_input = false;       // read from documents by bakes, written into no server package (navigation modifiers, manual 47)
    bool both_sides = false;       // simulated by server and client: the chunk packages of both carry it (tile layers, manual 41)
    EventRoute route = EventRoute::Local;  // events only
    bool admission = false;        // a client-to-server event its sender's open admission does not hold (manual 27)
    std::string_view doc;          // events; components document their fields
    std::string_view inspector;    // the type's inspector attributes: buttons and its window (manual 14, "Inspector attributes")
    std::vector<Field> fields;
    std::vector<Migration> migrations;
    std::vector<EnumEntry> enum_entries;  // for enum types
    // A pair: copy both together; set `defaults` with the owner that holds it, or reset the owner; a moved-from Type's `defaults` is not read.
    const void* defaults = nullptr;       // a default-constructed instance, size bytes
    std::shared_ptr<const void> defaults_owner;  // holds a declare<T> instance; empty when the registrant keeps `defaults` alive
    void (*copy)(void* dst, const void* src) = nullptr;     // placement copy-construct, for types with buffers
    void (*destroy)(void* p) = nullptr;                      // destructor
    bool trivial = true;                                     // memcpy-copyable: no Buffer fields
    bool relocatable = true;                                 // memcpy moves a value: trivial, or only inline Buffers beside plain fields
    // Test fixture: registered like any type, hidden from the docs, the C# surface and the inspector.
    bool internal = false;
    WidgetKind widget = WidgetKind::Default;
    // State the engine sets (identity, ownership, residency): never written by a peer's edit (manual 33, live edits from a game master).
    bool engine_owned = false;
    // Declaring module (jage_module sets JAGE_SCHEMA_MODULE); empty for engine types.
    std::string_view module;
    // Declared by a library the server profile leaves out (JAGE_SCHEMA_CLIENT): a server package carries none of it (manual 41).
    bool client = false;
    LibraryPlace place = LibraryPlace::Everywhere;
    // Monotonic revision bumped whenever this type's registration changes; unchanged re-registrations keep it.
    std::uint64_t revision = 1;
};

// Registry: lookups by name or hash and types() read only names and hashes, safe on any thread at any time. A definition
// is read on the owner thread, inside a ReadScope or FrameScope, or in a job a thread waits for (manual 03).
[[nodiscard]] std::span<const Type* const> types() noexcept;
[[nodiscard]] const Type* find_type(std::string_view name) noexcept;
[[nodiscard]] const Type* find_type(std::uint64_t hash) noexcept;
[[nodiscard]] std::uint64_t registration_revision() noexcept;
// False when the type is refused: the registry is full, its hash is not fnv1a64(name), or a changed definition could not drain its readers.
bool register_type(Type&& t);
// The same for a type compiled into this binary: a name another module or the engine declares is refused, naming both.
bool register_linked_type(Type&& t);

// One inspector attribute: "group=Stats" is {group, Stats}, "table" is {table, ""} (manual 14, "Inspector attributes").
struct InspectorItem {
    std::string_view key, value;
};
[[nodiscard]] std::vector<InspectorItem> inspector_items(std::string_view text);
// Empty when the item is valid on that field (or on the type with field null), else the reason.
[[nodiscard]] std::string inspector_item_issue(const Type& type, const Field* field, const InspectorItem& item);

// A thread that is not the owner reads definitions inside one; a changed definition waits until every open scope has closed.
class ReadScope {
public:
    explicit ReadScope(const char* subsystem) noexcept;  // a string with static storage, named when a reader holds a change back
    ~ReadScope() noexcept;
    ReadScope(const ReadScope&) = delete;
    ReadScope& operator=(const ReadScope&) = delete;

private:
    bool counted_ = false;
};
// A frame or a parallel job region: on the owner, changed registrations queue to its end; elsewhere it reads like a ReadScope.
class FrameScope {
public:
    FrameScope() noexcept;
    ~FrameScope() noexcept;
    FrameScope(const FrameScope&) = delete;
    FrameScope& operator=(const FrameScope&) = delete;
    [[nodiscard]] bool counted() const noexcept;  // it holds this thread's reader slot

private:
    bool counted_ = false;
};
// Around threads a caller starts and joins inside one call: their reads need no scope (off the owner it holds the gate).
class OwnerJoin {
public:
    OwnerJoin() noexcept;
    ~OwnerJoin() noexcept;
    OwnerJoin(const OwnerJoin&) = delete;
    OwnerJoin& operator=(const OwnerJoin&) = delete;

private:
    bool opened_ = false, counted_ = false;
};
// A batch of registrations applied whole or not at all: one drain for its changed types, room reserved for its new ones.
class BatchScope {
public:
    BatchScope(std::span<const Type* const> batch, const char* subsystem) noexcept;
    ~BatchScope() noexcept;
    BatchScope(const BatchScope&) = delete;
    BatchScope& operator=(const BatchScope&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] bool refused_by_drain() const noexcept { return drain_refused_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }

private:
    bool ok_ = true, drain_refused_ = false, drained_ = false;
    std::size_t reserved_ = 0;
    std::string error_;
};
// False when the owner may not change a definition now: a drain probe that waits for open scopes and holds nothing after.
[[nodiscard]] bool probe_drain(const char* subsystem, std::string& error);
void set_worker_thread(bool on) noexcept;
[[nodiscard]] bool is_worker_thread() noexcept;
void record_owner_thread() noexcept;
void set_owner_thread() noexcept;
[[nodiscard]] bool is_owner_thread() noexcept;
[[nodiscard]] bool in_frame() noexcept;  // this thread is inside a FrameScope
// Whether a job submitted from this thread now may read definitions while it runs; the job system stamps and applies it.
[[nodiscard]] bool read_cover_for_job() noexcept;
void set_job_read_cover(bool covered) noexcept;
// A job whose signal counter a thread waits on inside a counted frame: its scopes pass as nested, the waiter's slot covers them.
void set_job_waiter_cover(bool covered) noexcept;
// find_type and types() report a read on a thread that may race a change: on without NDEBUG and in tests (manual 03).
void set_read_check(bool on) noexcept;
[[nodiscard]] std::size_t pending_registration_count() noexcept;
[[nodiscard]] bool has_pending_registration(std::uint64_t hash) noexcept;
std::size_t apply_pending_registrations();

using SafePointHook = void (*)(std::span<const std::uint64_t> changed_types);
void add_safe_point_hook(SafePointHook hook);
[[nodiscard]] std::size_t retired_generation_count() noexcept;
[[nodiscard]] std::size_t retired_generation_count(std::uint64_t type_hash) noexcept;

// Systems (JAGE_SYSTEM): name, rate, group and access declared once; ecs::SystemDesc and sim::System are built from it. A step runs Input,
// Predicted, Simulation, LateSimulation, Presentation once per frame; Input and Predicted (manual 27) are appended so the values stay.
enum class SystemGroup : std::uint8_t { Simulation = 0, LateSimulation = 1, Presentation = 2, Input = 3, Predicted = 4 };
[[nodiscard]] std::string_view system_group_name(SystemGroup g) noexcept;  // "simulation", "late-simulation", "presentation", "input", "predicted"

struct SystemType {
    std::string_view name;
    std::uint64_t hash = 0;                      // fnv1a64(name): stable across modules, builds and years
    std::string_view subsystem;
    SystemGroup group = SystemGroup::Simulation;
    std::uint32_t hz = 0;                        // 0: every base step; otherwise a divisor of the base rate
    std::uint32_t phase = 0;                     // base-step offset inside the period
    std::int32_t order = 0;                      // inside the group: by order, then by registration
    std::vector<std::uint64_t> reads, writes;    // component type hashes in declaration order
    std::string_view doc;
    bool internal = false;                       // test or scenario fixture: registered, hidden from the docs and the C# surface
    bool script = false;                         // declared at run time by a loaded script unit: listed by system.list, left out of the generated docs
    std::string_view module;                     // the declaring module or script unit; a name belongs to one module
};
[[nodiscard]] std::span<const SystemType* const> systems() noexcept;  // sorted by name
[[nodiscard]] const SystemType* find_system(std::string_view name) noexcept;
[[nodiscard]] const SystemType* find_system(std::uint64_t hash) noexcept;
// The declaration of `name`; a missing one is a Fatal diagnostic (the declaring translation unit was not linked).
[[nodiscard]] const SystemType& declared_system(std::string_view name);
// A script unit's system (system_declare): false with the reason when the name or its hash belongs to another module; listed at once, or at the next safe point while a reader holds the drain, inside the owner's frame or off the owner. The unit's name is `module`.
[[nodiscard]] bool declare_system(SystemType&& t, std::string& error);
void undeclare_system(std::string_view name, std::string_view module);  // a unit leaving; nothing when the name is another module's

// The system changes of one script unit's leave or entry together: the declarations and removals made inside it are collected and
// apply() lists them with one drain, or, while a reader holds it, keeps them queued for a later safe point; never refused.
class SystemBatch {
public:
    SystemBatch() noexcept;
    ~SystemBatch() noexcept;                                // applies what apply() has not
    SystemBatch(const SystemBatch&) = delete;
    SystemBatch& operator=(const SystemBatch&) = delete;
    bool apply() noexcept;  // true when the table holds the changes now, false while they wait for a safe point
    struct Pending;         // the collected changes, the registry's

private:
    std::unique_ptr<Pending> pending_;
};

#ifndef JAGE_SCHEMA_MODULE
#define JAGE_SCHEMA_MODULE ""
#endif
#ifndef JAGE_SCHEMA_CLIENT
#define JAGE_SCHEMA_CLIENT false
#endif
#ifndef JAGE_SCHEMA_PLACE
#define JAGE_SCHEMA_PLACE Everywhere
#endif

// Field access on raw component memory.
[[nodiscard]] inline void* field_ptr(void* data JAGE_LIFETIMEBOUND, const Field& f) noexcept { return static_cast<char*>(data) + f.offset; }
[[nodiscard]] inline const void* field_ptr(const void* data JAGE_LIFETIMEBOUND, const Field& f) noexcept { return static_cast<const char*>(data) + f.offset; }

// Serialisation. References are written and read through a codec the document layer provides;
// the default codec writes ids as decimal strings.
struct RefCodec {
    std::string (*entity_to_text)(std::uint64_t id) = nullptr;
    bool (*entity_from_text)(std::string_view text, std::uint64_t& id) = nullptr;
    std::string (*asset_to_text)(std::uint64_t id, std::uint64_t asset_type) = nullptr;
    bool (*asset_from_text)(std::string_view text, std::uint64_t asset_type, std::uint64_t& id) = nullptr;
};
[[nodiscard]] const RefCodec& default_ref_codec() noexcept;

// Writes the fields of `data` (a Type::size byte instance) in schema order; a version stamp "$v" is
// written only when the type's version is above 1.
[[nodiscard]] core::json::Value to_json(const Type& t, const void* data, const RefCodec& codec = default_ref_codec());

// A list entry or one of its members. The views refer to the caller's path.
struct KeyedPath {
    const Field* list = nullptr;
    core::json::Value key;
    std::string_view member;
};
[[nodiscard]] const Field* key_field(const Field& list);
[[nodiscard]] bool key_less(const Field& key, const core::json::Value& a, const core::json::Value& b);
[[nodiscard]] std::string entry_path(const Field& list, const core::json::Value& entry, std::string_view member = {});
[[nodiscard]] bool keyed_path(const Type& type, std::string_view path, KeyedPath& out);
[[nodiscard]] const core::json::Value* keyed_value(const core::json::Value& component, const KeyedPath& path);
[[nodiscard]] bool set_keyed(core::json::Value& component, const KeyedPath& path, const core::json::Value& value,
                             const RefCodec& codec, std::string& error);

struct Issue {
    std::string type;    // component or struct name
    std::string field;   // dotted path, empty for type-level issues
    std::string message;
    bool error = true;   // false for warnings (unknown field, kept data)
    bool unknown_field = false;  // the struct declares no field of this name; carry_unknown keeps its value
    bool duplicate_key = false;
};

// Puts what `from` holds and no field of the type reads into `to`, a later form of the same value: each name behind the one it followed, nested
// structs too, a list's elements where they stand now. `to` keeps what it has. The answer names what went with its element of a list.
std::vector<std::string> carry_unknown(const Type& t, const core::json::Value& from, core::json::Value& to);
// The same for the value of the field at `path` ("layers.0.time") of the type.
std::vector<std::string> carry_unknown_field(const Type& t, std::string_view path, const core::json::Value& from, core::json::Value& to);

// A FixedString struct: a U16 `length` and a U8 array `bytes`; from_json also reads it as one JSON string.
[[nodiscard]] bool fixed_text(const Type& t) noexcept;
// A fixed text field's value in a migration: its JSON string or its length and bytes; false for neither.
[[nodiscard]] bool fixed_text_of(const core::json::Value& v, std::string& out);

struct TextOptions {
    bool saved = false;               // the root leaves out "$v" and its not_saved fields, as a save record holds it
    bool fixed_text_strings = false;  // a fixed text whose bytes are UTF-8 and whose tail is zero as one JSON string
};
// Appends the text core::json::write_line(to_json(t, data, codec)) gives without its newline, building no Value.
void append_json(std::string& out, const Type& t, const void* data, const RefCodec& codec = default_ref_codec(), const TextOptions& options = {});

// Reads JSON into a constructed instance through the migration ladder; false on errors, warnings keep it usable.
[[nodiscard]] bool from_json(const Type& t, const core::json::Value& object, void* data, std::vector<Issue>& issues,
                             const RefCodec& codec = default_ref_codec());

// What a struct in JSON without "$v" is: First (1), Current (type version when above 1), or Stored (type version including 1).
enum class Unstamped : std::uint8_t { First, Current, Stored };
// Writes "$v" into every struct of `value` that names none, nested ones too; one that names an older version keeps its parts as they are. True when it wrote one.
bool stamp_version(const Type& t, core::json::Value& value, Unstamped as = Unstamped::Current);
// The same for the value of the field at `path` ("layers.0.time") of the type.
bool stamp_field_version(const Type& t, std::string_view path, core::json::Value& value, Unstamped as = Unstamped::Current);

// Validation without deserialising (inspector live checks). Appends issues, returns false on errors.
[[nodiscard]] bool validate(const Type& t, const void* data, std::vector<Issue>& issues);

// Typed telemetry serialisation and strict validation: stamps "$v", enforces ranges/enums/finiteness and rejects undeclared fields.
[[nodiscard]] bool telemetry_to_json(const Type& t, const void* data, core::json::Value& out, std::vector<Issue>& issues,
                                     const RefCodec& codec = default_ref_codec());
[[nodiscard]] bool telemetry_from_json(const Type& t, const core::json::Value& object, void* data, std::vector<Issue>& issues,
                                       const RefCodec& codec = default_ref_codec());

// Generated outputs, also registered as docs sections (`jage docs`).
void docs_components(std::string& out);
void docs_csharp(std::string& out);
// The same for the types and systems one module declares (jage_module), without the engine's; false when it declares none.
[[nodiscard]] bool csharp_module(std::string_view module, std::string& out);
void docs_systems(std::string& out);
void docs_events(std::string& out);
// Generated telemetry type reference, C++/C# recording surfaces and inspector metadata (sorted stably by event name).
void docs_telemetry_reference(std::string& out, bool include_internal = false);
void docs_telemetry_cpp(std::string& out, bool include_internal = false);
void docs_telemetry_csharp(std::string& out, bool include_internal = false);
[[nodiscard]] core::json::Value telemetry_inspector_json(bool include_internal = false);
void docs_telemetry_inspector(std::string& out, bool include_internal = false);
// Size, alignment, every field's name, kind, offset, size, count and nested layout, enum entries.
[[nodiscard]] std::uint64_t layout_fingerprint(const Type& t) noexcept;

// --- declaration helpers -------------------------------------------------------------------

template <typename T> struct KindOf;  // specialised per value type below and by JAGE_ENUM / JAGE_STRUCT
template <> struct KindOf<bool> { static constexpr Kind kind = Kind::Bool; };
template <> struct KindOf<std::int8_t> { static constexpr Kind kind = Kind::I8; };
template <> struct KindOf<std::int16_t> { static constexpr Kind kind = Kind::I16; };
template <> struct KindOf<std::int32_t> { static constexpr Kind kind = Kind::I32; };
template <> struct KindOf<std::int64_t> { static constexpr Kind kind = Kind::I64; };
template <> struct KindOf<std::uint8_t> { static constexpr Kind kind = Kind::U8; };
template <> struct KindOf<std::uint16_t> { static constexpr Kind kind = Kind::U16; };
template <> struct KindOf<std::uint32_t> { static constexpr Kind kind = Kind::U32; };
template <> struct KindOf<std::uint64_t> { static constexpr Kind kind = Kind::U64; };
template <> struct KindOf<float> { static constexpr Kind kind = Kind::F32; };
template <> struct KindOf<double> { static constexpr Kind kind = Kind::F64; };
template <> struct KindOf<Vec2> { static constexpr Kind kind = Kind::Vec2; };
template <> struct KindOf<Vec3> { static constexpr Kind kind = Kind::Vec3; };
template <> struct KindOf<Vec4> { static constexpr Kind kind = Kind::Vec4; };
template <> struct KindOf<Quat> { static constexpr Kind kind = Kind::Quat; };
template <> struct KindOf<Color> { static constexpr Kind kind = Kind::Color; };
template <> struct KindOf<Vec3d> { static constexpr Kind kind = Kind::Vec3d; };
template <> struct KindOf<Quatd> { static constexpr Kind kind = Kind::Quatd; };
template <> struct KindOf<StringId> { static constexpr Kind kind = Kind::StringId; };
template <> struct KindOf<LocalizedString> { static constexpr Kind kind = Kind::LocalizedString; };
template <typename Tag> struct KindOf<LocalizedAsset<Tag>> {
    static constexpr Kind kind = Kind::LocalizedAsset;
    static constexpr std::uint64_t type = core::fnv1a64(Tag::name);
};
template <> struct KindOf<EntityRef> { static constexpr Kind kind = Kind::EntityRef; };
template <typename Tag> struct KindOf<AssetRef<Tag>> {
    static constexpr Kind kind = Kind::AssetRef;
    static constexpr std::uint64_t type = core::fnv1a64(Tag::name);
};
template <typename E> struct EnumTraits;  // defined by JAGE_ENUM: name, entries
template <typename S> struct StructTraits;  // defined by JAGE_STRUCT / JAGE_COMPONENT: name

template <typename T>
constexpr std::uint64_t type_hash_of() {
    if constexpr (std::is_enum_v<T>) return core::fnv1a64(EnumTraits<T>::name);
    else if constexpr (requires { KindOf<T>::type; }) return KindOf<T>::type;
    else if constexpr (requires { StructTraits<T>::name; }) return core::fnv1a64(StructTraits<T>::name);
    else return 0;
}
template <typename T>
constexpr Kind kind_of() {
    if constexpr (std::is_enum_v<T>) return Kind::Enum;
    else if constexpr (requires { KindOf<T>::kind; }) return KindOf<T>::kind;
    else return Kind::Struct;
}

class FieldBuilder {
public:
    explicit FieldBuilder(Field& f) : f_(f) {}
    FieldBuilder& range(double lo, double hi) JAGE_LIFETIMEBOUND { f_.min = lo; f_.max = hi; f_.has_min = f_.has_max = true; return *this; }
    FieldBuilder& min(double lo) JAGE_LIFETIMEBOUND { f_.min = lo; f_.has_min = true; return *this; }
    FieldBuilder& max(double hi) JAGE_LIFETIMEBOUND { f_.max = hi; f_.has_max = true; return *this; }
    FieldBuilder& step(double s) JAGE_LIFETIMEBOUND { f_.step = s; f_.has_step = true; return *this; }
    FieldBuilder& doc(std::string_view d) JAGE_LIFETIMEBOUND { f_.doc = d; return *this; }
    FieldBuilder& group(std::string_view g) JAGE_LIFETIMEBOUND { f_.group = g; return *this; }
    FieldBuilder& replicated() JAGE_LIFETIMEBOUND { f_.replicated = true; return *this; }
    FieldBuilder& predicted() JAGE_LIFETIMEBOUND { f_.predicted = true; f_.replicated = true; return *this; }
    FieldBuilder& interpolated() JAGE_LIFETIMEBOUND { f_.interpolated = true; f_.replicated = true; return *this; }
    FieldBuilder& owner_only() JAGE_LIFETIMEBOUND { f_.send_to = ReplicateTo::Owner; f_.replicated = true; return *this; }
    FieldBuilder& non_owner_only() JAGE_LIFETIMEBOUND { f_.send_to = ReplicateTo::NonOwner; f_.replicated = true; return *this; }
    FieldBuilder& hidden() JAGE_LIFETIMEBOUND { f_.hidden = true; return *this; }
    FieldBuilder& not_sent() JAGE_LIFETIMEBOUND { f_.not_sent = true; return *this; }
    FieldBuilder& ledger(std::string_view name) JAGE_LIFETIMEBOUND { f_.ledger = name; return *this; }
    FieldBuilder& not_saved() JAGE_LIFETIMEBOUND { f_.not_saved = true; return *this; }
    FieldBuilder& read_only() JAGE_LIFETIMEBOUND { f_.read_only = true; return *this; }
    FieldBuilder& keyed(std::string_view name) JAGE_LIFETIMEBOUND { f_.keyed = name; return *this; }
    FieldBuilder& first_is(std::string_view field) JAGE_LIFETIMEBOUND { f_.first_is = field; return *this; }
    FieldBuilder& shown_when(std::string_view condition) JAGE_LIFETIMEBOUND { f_.shown_when = condition; return *this; }
    FieldBuilder& inspector(std::string_view attributes) JAGE_LIFETIMEBOUND { f_.inspector = attributes; return *this; }
    FieldBuilder& choices(std::string_view table) JAGE_LIFETIMEBOUND { f_.choices = table; return *this; }
    FieldBuilder& mask_of(std::string_view table) JAGE_LIFETIMEBOUND { f_.choices = table; f_.mask = true; return *this; }
    FieldBuilder& loop_fraction() JAGE_LIFETIMEBOUND { f_.loop_fraction = true; return *this; }
    FieldBuilder& ecef() JAGE_LIFETIMEBOUND { f_.ecef = true; return *this; }
    FieldBuilder& period(double p) JAGE_LIFETIMEBOUND { f_.period = p; return *this; }
    // Replication hints: `bits` per component over [lo, hi], or the fewest bits whose step is at most `precision` over [lo, hi]. Needs replicated().
    FieldBuilder& quantize(std::uint32_t bits, double lo, double hi) JAGE_LIFETIMEBOUND {
        if (bits == 0) {
            f_.quant = Quantisation{Quantisation::kInvalid, lo, hi, 0.0};  // reported when the type registers
            return *this;
        }
        const double steps = std::ldexp(1.0, static_cast<int>(bits > 1024 ? 1024 : bits)) - 1.0;
        f_.quant = Quantisation{bits, lo, hi, (hi - lo) / steps};
        return *this;
    }
    // Steps of `precision` over any value: the value travels as a multiple of it, a delta of a few bits per change.
    FieldBuilder& quantize_step(double precision) JAGE_LIFETIMEBOUND {
        const bool ok = precision > 0 && std::isfinite(precision);
        f_.quant = Quantisation{ok ? Quantisation::kStep : Quantisation::kInvalid, 0, 0, ok ? precision : 0.0};
        return *this;
    }
    FieldBuilder& quantize_to(double precision, double lo, double hi) JAGE_LIFETIMEBOUND {
        if (!(precision > 0) || !(hi > lo) || !std::isfinite(precision) || !std::isfinite(lo) || !std::isfinite(hi)) {
            f_.quant = Quantisation{Quantisation::kInvalid, lo, hi, 0.0};
            return *this;
        }
        std::uint32_t bits = 1;
        while (bits < 63 && (std::ldexp(1.0, static_cast<int>(bits)) - 1.0) * precision < hi - lo) ++bits;  // 63: no width meets it
        return quantize(bits, lo, hi);
    }
private:
    Field& f_;
};

template <typename T>
class Builder {
public:
    using value_type = T;
    Builder(Type& t, T& instance) : t_(t), inst_(instance) {}
    void widget(WidgetKind kind) { t_.widget = kind; }
    void internal() { t_.internal = true; }  // see Type::internal
    void engine_owned() { t_.engine_owned = true; }  // see Type::engine_owned
    void presentation() { t_.presentation = true; }  // see Type::presentation
    void enableable() { t_.enableable = true; }  // see Type::enableable
    void not_saved() { t_.not_saved = true; }  // see Type::not_saved
    void client_chunk() { t_.client_chunk = true; }
    void carry_on_handover() { t_.carry_on_handover = t_.not_saved = true; }
    void bake_input() { t_.bake_input = true; }  // see Type::bake_input
    void both_sides() { t_.both_sides = true; }  // see Type::both_sides
    void doc(std::string_view d) { t_.doc = d; }
    void inspector(std::string_view attributes) { t_.inspector = attributes; }  // see Type::inspector
    void route(EventRoute r) { t_.route = r; }  // events only
    void admission() { t_.admission = true; }  // see Type::admission
    void category(TelemetryCategory c) { t_.telemetry_category = c; }  // telemetry events only

    template <typename M>
    FieldBuilder field(std::string_view name, M T::*member) {
        Field f;
        f.name = name;
        f.offset = static_cast<std::uint32_t>(reinterpret_cast<const char*>(&(inst_.*member)) - reinterpret_cast<const char*>(&inst_));
        describe<M>(f);
        if constexpr (!std::is_trivially_copyable_v<std::remove_all_extents_t<M>> && !requires { M::inline_capacity; }) t_.relocatable = false;
        t_.fields.push_back(f);
        return FieldBuilder(t_.fields.back());
    }

private:
    template <typename M>
    static void describe(Field& f) {
        if constexpr (std::is_array_v<M>) {
            using E = std::remove_extent_t<M>;
            f.count = static_cast<std::uint32_t>(std::extent_v<M>);
            describe_scalar<E>(f);
        } else if constexpr (requires { typename M::value_type; M().data(); }) {
            using E = typename M::value_type;
            if constexpr (requires { M::inline_capacity; }) f.inline_capacity = M::inline_capacity;
            f.kind = Kind::Buffer;
            f.size = sizeof(M);
            f.element = kind_of<E>();
            f.element_size = sizeof(E);
            f.type = type_hash_of<E>();
            f.buffer_size = [](const void* p) { return static_cast<const M*>(p)->size(); };
            f.buffer_resize = [](void* p, std::size_t n) { static_cast<M*>(p)->resize(n); };
            f.buffer_data = [](void* p) -> void* { return static_cast<M*>(p)->data(); };
        } else {
            describe_scalar<M>(f);
        }
    }
    template <typename E>
    static void describe_scalar(Field& f) {
        f.kind = kind_of<E>();
        f.size = sizeof(E);
        f.type = type_hash_of<E>();
    }

    Type& t_;
    T& inst_;
};

template <typename T>
Type declare(std::string_view name, std::uint32_t version, bool is_component, bool is_event, void (*describe)(Builder<T>&), std::string_view module) {
    static_assert(std::is_default_constructible_v<T>, "schema types are default constructible");
    Type t;
    t.name = name;
    t.hash = core::fnv1a64(name);
    t.version = version;
    t.size = sizeof(T);
    t.align = alignof(T);
    t.is_component = is_component;
    t.is_event = is_event;
    t.module = module;
    const std::shared_ptr<T> owner = std::make_shared<T>();  // freed with the last Type or retired generation that holds it
    T* defaults = owner.get();
    t.defaults = defaults;
    t.defaults_owner = owner;
    t.copy = [](void* dst, const void* src) { new (dst) T(*static_cast<const T*>(src)); };
    t.destroy = [](void* p) { static_cast<T*>(p)->~T(); };
    t.trivial = std::is_trivially_copyable_v<T>;
    Builder<T> b(t, *defaults);
    describe(b);
    bool inline_buffers = false;
    for (const Field& f : t.fields) inline_buffers = inline_buffers || f.inline_capacity != 0;
    t.relocatable = t.trivial || (t.relocatable && inline_buffers);
    return t;
}

template <typename T>
void register_declared(std::string_view name, std::uint32_t version, bool is_component, void (*describe)(Builder<T>&),
                       std::string_view module = {}, bool client = false, LibraryPlace place = LibraryPlace::Everywhere) {
    Type t = declare<T>(name, version, is_component, false, describe, module);
    t.client = client;
    t.place = place;
    (void)register_linked_type(std::move(t));
}

template <typename T>
void register_event(std::string_view name, std::uint32_t version, void (*describe)(Builder<T>&), std::string_view module = {}, bool client = false, LibraryPlace place = LibraryPlace::Everywhere) {
    Type t = declare<T>(name, version, false, true, describe, module);
    t.client = client;
    t.place = place;
    (void)register_linked_type(std::move(t));
}

template <typename T>
void register_telemetry_event(std::string_view name, std::uint32_t version, void (*describe)(Builder<T>&), std::string_view module = {}) {
    Type t = declare<T>(name, version, false, false, describe, module);
    t.is_telemetry = true;
    register_type(std::move(t));
}

template <typename T>
[[nodiscard]] bool telemetry_to_json(const T& value, core::json::Value& out, std::vector<Issue>& issues,
                                     const RefCodec& codec = default_ref_codec()) {
    const Type* t = find_type(core::fnv1a64(StructTraits<T>::name));
    if (t == nullptr) {
        issues.push_back(Issue{std::string(StructTraits<T>::name), {}, "unregistered telemetry event type", true});
        return false;
    }
    return telemetry_to_json(*t, &value, out, issues, codec);
}

template <typename T>
[[nodiscard]] bool telemetry_from_json(const core::json::Value& object, T& out, std::vector<Issue>& issues,
                                       const RefCodec& codec = default_ref_codec()) {
    const Type* t = find_type(core::fnv1a64(StructTraits<T>::name));
    if (t == nullptr) {
        issues.push_back(Issue{std::string(StructTraits<T>::name), {}, "unregistered telemetry event type", true});
        return false;
    }
    return telemetry_from_json(*t, object, &out, issues, codec);
}

class SystemBuilder {
public:
    explicit SystemBuilder(SystemType& s) : s_(s) {}
    SystemBuilder& group(SystemGroup g) JAGE_LIFETIMEBOUND { s_.group = g; return *this; }
    SystemBuilder& hz(std::uint32_t rate) JAGE_LIFETIMEBOUND { s_.hz = rate; return *this; }
    SystemBuilder& phase(std::uint32_t p) JAGE_LIFETIMEBOUND { s_.phase = p; return *this; }
    SystemBuilder& order(std::int32_t o) JAGE_LIFETIMEBOUND { s_.order = o; return *this; }
    template <typename... T> SystemBuilder& reads() JAGE_LIFETIMEBOUND {
        static_assert((requires { StructTraits<T>::name; } && ...), "systems read declared components");
        (s_.reads.push_back(type_hash_of<T>()), ...);
        return *this;
    }
    template <typename... T> SystemBuilder& writes() JAGE_LIFETIMEBOUND {
        static_assert((requires { StructTraits<T>::name; } && ...), "systems write declared components");
        (s_.writes.push_back(type_hash_of<T>()), ...);
        return *this;
    }
    SystemBuilder& doc(std::string_view d) JAGE_LIFETIMEBOUND { s_.doc = d; return *this; }
    void internal() { s_.internal = true; }  // see SystemType::internal
private:
    SystemType& s_;
};

void register_system(std::string_view name, std::string_view subsystem, void (*describe)(SystemBuilder&), std::string_view module = {});

void register_migration(std::string_view type_name, std::uint32_t from, MigrationFn fn);
// A step of `owner` (a script unit, not 0) called with its context; false when refused (manual 03).
bool register_migration_step(std::string_view type_name, std::uint32_t from, MigrationStepFn fn, void* context, std::uint64_t owner);
// Takes every step of `owner` out, at once: on the owner thread outside its frame, after a drain; false with the reason, nothing removed, otherwise.
[[nodiscard]] bool remove_migrations(std::uint64_t owner, std::string& error);
// Marks a resident unit's steps replaceable by a later registration of the same type and version (manual 03).
void abandon_migrations(std::uint64_t owner);
// True while any registered, pending or queued migration step still belongs to `owner`.
[[nodiscard]] bool migration_owner_referenced(std::uint64_t owner) noexcept;
// Number of abandoned migration owners currently retained while at least one of their steps stays listed.
[[nodiscard]] std::size_t abandoned_migration_owners_count() noexcept;
void register_enum(std::string_view name, std::span<const EnumEntry> entries, std::string_view module = {});

struct Registration {
    template <typename F> explicit Registration(F f) { f(); }
};

}  // namespace jage::schema

// Declaration macros: JAGE_COMPONENT, JAGE_STRUCT, JAGE_FIELD, JAGE_ENUM, JAGE_MIGRATION, JAGE_EVENT, JAGE_SYSTEM (manual 03).
#define JAGE_SCHEMA_CONCAT2(a, b) a##b
#define JAGE_SCHEMA_CONCAT(a, b) JAGE_SCHEMA_CONCAT2(a, b)
// Traits in a header when a type is declared in one translation unit and used from others; the
// registration macros below define the traits themselves for the single-file case.
#define JAGE_SCHEMA_TRAITS(T)                                                                                 \
    template <> struct jage::schema::StructTraits<T> { static constexpr std::string_view name = #T; }
#define JAGE_SCHEMA_TRAITS_NAMED(T, Name)                                                                     \
    template <> struct jage::schema::StructTraits<T> { static constexpr std::string_view name = Name; }
#define JAGE_SCHEMA_IMPL(T, version, component)                                                               \
    static void jage_schema_describe_##T(::jage::schema::Builder<T>& b);                                     \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_schema_reg_, __LINE__){                \
        [] { ::jage::schema::register_declared<T>(#T, version, component, &jage_schema_describe_##T, JAGE_SCHEMA_MODULE, JAGE_SCHEMA_CLIENT, ::jage::schema::LibraryPlace::JAGE_SCHEMA_PLACE); }};    \
    static void jage_schema_describe_##T([[maybe_unused]] ::jage::schema::Builder<T>& b)
#define JAGE_SCHEMA_DECLARE(T, version, component) JAGE_SCHEMA_TRAITS(T); JAGE_SCHEMA_IMPL(T, version, component)
#define JAGE_COMPONENT(T, version) JAGE_SCHEMA_DECLARE(T, version, true)
#define JAGE_STRUCT(T, version) JAGE_SCHEMA_DECLARE(T, version, false)
#define JAGE_EVENT_IMPL(T, version)                                                                            \
    static void jage_schema_describe_##T(::jage::schema::Builder<T>& b);                                     \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_schema_reg_, __LINE__){                \
        [] { ::jage::schema::register_event<T>(#T, version, &jage_schema_describe_##T, JAGE_SCHEMA_MODULE, JAGE_SCHEMA_CLIENT, ::jage::schema::LibraryPlace::JAGE_SCHEMA_PLACE); }};    \
    static void jage_schema_describe_##T([[maybe_unused]] ::jage::schema::Builder<T>& b)
#define JAGE_EVENT(T, version) JAGE_SCHEMA_TRAITS(T); JAGE_EVENT_IMPL(T, version)
#define JAGE_TELEMETRY_EVENT_IMPL(T, version)                                                                  \
    static void jage_schema_describe_##T(::jage::schema::Builder<T>& b);                                       \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_schema_reg_, __LINE__){                  \
        [] { ::jage::schema::register_telemetry_event<T>(#T, version, &jage_schema_describe_##T, JAGE_SCHEMA_MODULE); }}; \
    static void jage_schema_describe_##T([[maybe_unused]] ::jage::schema::Builder<T>& b)
#define JAGE_TELEMETRY_EVENT(T, version) JAGE_SCHEMA_TRAITS(T); JAGE_TELEMETRY_EVENT_IMPL(T, version)
#define JAGE_COMPONENT_IMPL(T, version) JAGE_SCHEMA_IMPL(T, version, true)   // traits already in a header
#define JAGE_STRUCT_IMPL(T, version) JAGE_SCHEMA_IMPL(T, version, false)
#define JAGE_FIELD(member) b.field(#member, &std::remove_reference_t<decltype(b)>::value_type::member)
#define JAGE_ENUM(E, ...)                                                                                      \
    template <> struct jage::schema::EnumTraits<E> {                                                          \
        static constexpr std::string_view name = #E;                                                           \
        static inline const ::jage::schema::EnumEntry entries[] = {__VA_ARGS__};                             \
    };                                                                                                         \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_enum_reg_, __LINE__){                  \
        [] { ::jage::schema::register_enum(#E, ::jage::schema::EnumTraits<E>::entries, JAGE_SCHEMA_MODULE); }}
#define JAGE_MIGRATION(T, from)                                                                                \
    static void JAGE_SCHEMA_CONCAT(jage_migrate_##T##_, from)(::jage::core::json::Value&);                  \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_migration_reg_, __LINE__){             \
        [] { ::jage::schema::register_migration(#T, from, &JAGE_SCHEMA_CONCAT(jage_migrate_##T##_, from)); }}; \
    static void JAGE_SCHEMA_CONCAT(jage_migrate_##T##_, from)
// JAGE_SYSTEM("wind", "multirate") { s.group(jage::schema::SystemGroup::Simulation).hz(50).order(1).reads<Body>().writes<Body>().doc("pushes the bodies"); }
#define JAGE_SYSTEM(name, subsystem)                                                                           \
    static void JAGE_SCHEMA_CONCAT(jage_system_describe_, __LINE__)(::jage::schema::SystemBuilder& s);       \
    static const ::jage::schema::Registration JAGE_SCHEMA_CONCAT(jage_system_reg_, __LINE__){                \
        [] { ::jage::schema::register_system(name, subsystem, &JAGE_SCHEMA_CONCAT(jage_system_describe_, __LINE__), JAGE_SCHEMA_MODULE); }}; \
    static void JAGE_SCHEMA_CONCAT(jage_system_describe_, __LINE__)([[maybe_unused]] ::jage::schema::SystemBuilder& s)

JAGE_SCHEMA_TRAITS_NAMED(jage::core::ContentHash, "ContentHash");
JAGE_SCHEMA_TRAITS_NAMED(jage::core::LoopTime, "LoopTime");

JAGE_FP_STRICT_END
