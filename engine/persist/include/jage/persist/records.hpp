#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"

// Save records (manual 33): an entity's persistent components, each with its schema version, migrated forward on load.
namespace jage::persist {

constexpr std::uint32_t kRecordFormat = 1;

struct ComponentRecord {
    std::string type;                 // the schema name
    std::uint32_t version = 1;        // the schema version it was written with
    core::json::Value value;          // the fields as schema::to_json writes them, without "$v"
    bool enabled = true;              // an enableable component's bit ("enabled": false, written only when off)
};

struct EntityRecord {
    std::string key;                  // where it is stored: "character/42", "slot/manual/3/7"
    std::string prefab;               // the ghost prefab it was spawned from, empty for none
    std::uint64_t stable = 0;         // its stable id, 0 for a runtime entity
    std::uint32_t claim = 0;          // a character's: the claim it was written under, 0 without an account service
    std::int64_t saved_utc = 0;       // Unix seconds
    std::uint32_t authority_score = 0, authority_at = 0;
    std::string build;                // the build that wrote it
    std::vector<ComponentRecord> components;
    std::vector<ecs::SharedValue> shared;  // the entity's shared values ("shared", written only when it has some)
    std::string crossing;             // the handover whose carried state went beside this record ("crossing", written only then)
    // The origin its Transform coordinates stand under ("origin", of a world with a SceneOrigin), and whether it had a parent ("child").
    bool has_origin = false, child = false;
    schema::Vec3d origin{};
};

// The origin a record of this world names: the world's SceneOrigin; false for a world without one.
[[nodiscard]] bool named_origin(const ecs::World& w, schema::Vec3d& out) noexcept;
// What components `written` on an entity under the origin `from` keep in Transform coordinates, into this world's origin; `names` takes the
// fields, and false says that this world has no origin and they stay as they are.
bool map_places_from(ecs::World& w, ecs::Entity e, std::span<const ecs::TypeId> written, const schema::Vec3d& from, std::vector<std::string>& names);

[[nodiscard]] core::json::Value record_json(const EntityRecord& r);
// The stored form, one line; parse_record_text reads it and the indented form older builds wrote.
[[nodiscard]] std::string record_text(const EntityRecord& r);
// JSON as the store keeps it: one line, no trailing newline.
[[nodiscard]] std::string stored_json(const core::json::Value& v);
// Two stored texts of a record, a chunk state or a world record alike but for when and by which build they were captured.
[[nodiscard]] bool same_record(std::string_view a, std::string_view b) noexcept;
// A stored value for a reader: JSON indented, anything else as it is.
[[nodiscard]] std::string readable_text(std::string_view stored);
[[nodiscard]] bool parse_record(const core::json::Value& v, EntityRecord& out, std::string& error);
[[nodiscard]] bool parse_record_text(std::string_view text, EntityRecord& out, std::string& error);

// Engine components that are runtime state of a process, never saved and dropped from an older record: connections, ghost bookkeeping, inputs, events, derived transforms, streaming sources.
// A game's own runtime state is marked in its schema instead (`b.not_saved()`, `.not_saved()`, C# [NotSaved]); the capture reads both.
[[nodiscard]] bool transient_component(std::uint64_t type) noexcept;
// A removed component type: its saved values are dropped on load instead of refusing the record (the type's migration to nothing).
void retire_component(std::string_view type_name);

// The entity's persistent components; entity references become stable ids ("stable:<id>") or null.
[[nodiscard]] bool capture_entity(const ecs::World& w, ecs::Entity e, EntityRecord& out, std::string& error);
// record_text of capture_entity with r's key, prefab, stable, saved and build, written straight from the schema without a JSON tree.
[[nodiscard]] bool capture_text(const ecs::World& w, ecs::Entity e, const EntityRecord& header, std::string& out, std::string& error);
// capture_text of each entity on the job system (texts[i] empty and errors[i] set on a failure).
// Only where no system writes the world: a main-thread system, between steps.
void capture_records(const ecs::World& w, std::span<const ecs::Entity> es, std::span<const EntityRecord> rs, std::span<std::string> texts, std::span<std::string> errors);

struct MigrationStep {
    std::string type;
    std::uint32_t from = 0;
    std::uint32_t to = 0;
};

struct MigrationReport {
    std::uint32_t components = 0, migrated = 0, retired = 0;
    std::uint32_t kept_out = 0;          // components and fields a not_saved mark or the transient list dropped from an older record
    std::uint32_t kept_place = 0;        // records without a place this world reads, applied where their entity stood
    std::uint32_t mapped_places = 0;     // fields in Transform coordinates brought from the record's origin to the world's
    std::vector<std::string> unmapped;   // such fields left as written: "<key>: <Type.field>", each also a warning
    std::vector<MigrationStep> steps;    // migrated components and their version spans (C++ and C# alike)
    std::vector<std::string> issues;     // why a record does not load
};
// Every component to this build's version; refused: a newer version, a field dropped without a migration, an unknown type.
[[nodiscard]] bool migrate_record(EntityRecord& r, MigrationReport& report);
// migrate_record with references read against `w`, as apply_record reads them.
[[nodiscard]] bool migrate_record(const ecs::World& w, EntityRecord& r, MigrationReport& report);
// Migrates and writes the record's components onto the entity (adding missing ones); a not_saved field the entity has keeps its value.
// Refused: a record without the WorldPosition its entity has, in a Geodetic world; `keep_place` applies it where the entity stands.
[[nodiscard]] bool apply_record(ecs::World& w, ecs::Entity e, EntityRecord r, MigrationReport& report, bool keep_place = false);
// apply_record of a record migrate_record already brought to this build: no migration runs again. Both map the root and the places of
// a record written under another origin than the world's (manual 33, "Places in a record").
[[nodiscard]] bool apply_migrated_record(ecs::World& w, ecs::Entity e, const EntityRecord& migrated, MigrationReport& report, bool keep_place = false);
// Where a record's root stands in the world's coordinates: its WorldPosition, else its Transform through the origin of `w`. False when it
// holds neither. A Transform of a record that names its origin is read through that one.
[[nodiscard]] bool record_place(const ecs::World& w, const EntityRecord& r, schema::Vec3d& out);
// migrate_record calls since the start of the process.
[[nodiscard]] std::uint64_t migration_runs() noexcept;

}  // namespace jage::persist
