#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/index.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The server package of a chunk, <key>.jagechunk (manual 41, "Server packages"): baked by the pack builder, decoded on the
// streaming I/O thread, committed into the live world.
namespace jage::platform { class ResolvedRoot; }

namespace jage::streaming {

class BakeWorld;

inline constexpr char kPackageMagic[8] = {'J', 'A', 'G', 'E', 'S', 'P', 'K', 'G'};
inline constexpr std::uint32_t kPackageVersion = 7;  // 3: section 3 adds the terrain head, the holes and the apron; 4: the apron's ring of holes; 5: statics and the terrain corner from the block's origin; 6: section 7, the navigation tiles; 7: physics materials of the records and the terrain's layers with its paint
inline constexpr std::uint32_t kFlowPackageVersion = 8;
inline constexpr std::uint32_t kOldestPackageVersion = 4;  // 4: world translations, read as before
inline constexpr std::uint32_t kBakeVersion = 4;     // the bake's own rules (4: the rows' names come with their texts; 3: holes cut by no-collision samples; 2: every row owned by its chunk); part of every derivation key
inline constexpr std::uint32_t kEnabledRules = 1;    // the bake's rules for Enabled; part of the key of a unit that holds one, so the others keep their packages
inline constexpr std::size_t kPackageAlign = 64;

enum class PackageSection : std::uint32_t { Entities = 1, Statics = 2, Heightfield = 3, StableIds = 4, Referrers = 5, Shapes = 6, Navigation = 7, Flows = 8 };
enum class StableKind : std::uint32_t { Row = 0, Static = 1, External = 2, Terrain = 3 };

struct PackageHeader {
    char magic[8] = {'J', 'A', 'G', 'E', 'S', 'P', 'K', 'G'};
    std::uint32_t version = kPackageVersion;
    std::uint32_t sections = 7;      // 6 below version 6
    std::uint16_t x = 0, z = 0;       // the chunk's cell
    std::uint32_t rows = 0;           // baked entity rows, external targets included
    std::uint32_t statics = 0;        // static records
    std::uint32_t samples = 0;        // heightfield samples per axis, 0 without terrain
    std::uint32_t stable = 0;         // stable-id entries
    std::uint32_t externals = 0;      // rows standing in for always-loaded objects the chunk references
    std::uint32_t dropped = 0;        // document entities with no simulation state and no static collider
    std::uint32_t zero = 0;
    std::uint64_t schema = 0;         // the first 8 bytes of server_schema_fingerprint() at the bake
    std::uint64_t zero2 = 0;
};
static_assert(sizeof(PackageHeader) == 64);

// The static block (manual 41, "Static block"): exactly what physics::StaticBlockDesc takes.
struct StaticHead {
    double origin[3]{};           // the chunk's cell corner: StaticBlockDesc::origin
    std::uint32_t count = 0;
    std::uint32_t record_bytes = 128;
    std::uint8_t zero[32]{};
};
static_assert(sizeof(StaticHead) == 64);
struct StaticRecord {
    std::uint64_t stable = 0;
    std::uint64_t mesh = 0;       // Collider.mesh of a Convex or Mesh shape
    float matrix[12]{};           // 3 x 4 by columns: x, y and z axes times scale, then the translation from the f32 value of StaticHead::origin (version 4: world), metres
    float size[3]{};
    float center[3]{};
    float rotation[4]{};          // x, y, z, w
    float friction = 0, restitution = 0;  // resolved from the material at the bake
    std::uint8_t shape = 0;       // physics::ShapeKind 0 to 5
    std::uint8_t layer = 0;
    std::uint16_t collides_with = 0;
    std::uint32_t material[2]{};  // version 7: the physics material's id, low word first; 0 the default
    std::uint8_t zero[4]{};
    [[nodiscard]] std::uint64_t material_id() const noexcept { return material[0] | (std::uint64_t{material[1]} << 32); }
    void set_material(std::uint64_t id) noexcept { material[0] = static_cast<std::uint32_t>(id); material[1] = static_cast<std::uint32_t>(id >> 32); }
};
static_assert(sizeof(StaticRecord) == 128);

// Section 3 after the terrain file's head: the world's grid the 16-bit shape codes against, the apron and the holes (manual 41).
struct TerrainHead {
    double base = 0, quantum = 0;     // the world's u16 grid; quantum 0 without a terrain block
    std::uint32_t apron = 0;          // samples beyond each edge, copied from the neighbours: 0 or terrain::kApron
    std::uint32_t hole_quads = 0;     // cut quads
    std::uint32_t hole_bytes = 0;     // the holes' bits, one per quad, after this head; 0 without holes
    std::uint32_t apron_hole_bytes = 0;  // the neighbours' cut quads in the ring beyond the apron, after the holes; 0 without
};
static_assert(sizeof(TerrainHead) == 32 && sizeof(scene::HeightsHead) % 8 == 0);
// Version 7, after the holes in section 3 (padded to 8 bytes): the world layers' materials as physics steps them, then the paint of the height field's
// quads with the apron's ring ((samples + 2 apron - 1)^2 bytes, padded to 4); both empty when no layer names a material.
struct TerrainLayersHead {
    std::uint32_t layers = 0;       // physics::TerrainLayerMaterial entries of 16 bytes
    std::uint32_t paint_bytes = 0;
};
static_assert(sizeof(TerrainLayersHead) == 8);
static_assert(sizeof(physics::TerrainLayerMaterial) == 16 && offsetof(physics::TerrainLayerMaterial, friction) == 8);

struct StableEntry {
    std::uint64_t stable = 0;
    std::uint32_t kind = 0;       // StableKind
    std::uint32_t index = 0;      // the row in baked order, or the static record
};
static_assert(sizeof(StableEntry) == 16);

// Section eight is decoded while the chunk is still on the worker.
struct FlowSection {
    bool (*bake)(const platform::ResolvedRoot*, const scene::Document&, std::vector<std::uint8_t>&, std::string&) = nullptr;
    bool (*decode)(std::span<const std::uint8_t>, scene::SceneBinding&, std::string&) = nullptr;
};
void set_flow_section(FlowSection section) noexcept;
[[nodiscard]] FlowSection flow_section() noexcept;

// A decoded package: views into the caller's bytes, which must outlive it and start on 8 bytes; on 16 its ECS images map in place.
struct ServerPackage {
    PackageHeader header;
    scene::SceneBinding flows;
    std::span<const std::uint8_t> entities;        // JAGECHNK
    bool names_taken = false;                      // the decode job had ecs::read_baked_names take their names: the commit looks at none
    StaticHead statics_head;
    std::span<const StaticRecord> statics;
    scene::HeightsHead heights_head;               // samples 0 without terrain
    TerrainHead terrain_head;
    std::span<const std::uint8_t> holes;           // one bit per quad, empty without holes
    std::span<const std::uint8_t> apron_holes;  // physics::StaticTerrain::apron_holes: the rim cast at a border reads them
    std::span<const physics::TerrainLayerMaterial> layers;  // version 7: per world layer its material and values; empty: none names one
    std::span<const std::uint8_t> paint;           // version 7: one world layer per quad of the height field and its apron's ring
    std::span<const float> heights;                // (samples + 2 apron)^2; empty when the saved shapes carry the terrain
    std::span<const StableEntry> stable;
    std::span<const std::uint32_t> referrers;
    std::span<const std::uint8_t> shapes;          // physics::save_static_block of the static block, empty without one
    std::uint64_t shapes_format = 0;               // the physics::static_block_format() they were saved in
    std::span<const std::uint8_t> navigation;      // section 7: the navigation tile set (manual 47), empty when the world bakes none
    std::size_t bytes = 0;
    // binary search over the stable-id table; null when the chunk holds no such id
    [[nodiscard]] const StableEntry* find(std::uint64_t id) const noexcept JAGE_LIFETIMEBOUND;
};

// Reads versions kOldestPackageVersion to kPackageVersion. Checks the header, the section table, every section's size, the sort orders, the indices,
// the terrain's heads and hole bits; the heights' values are prepare_static_block's to check. O(size of the tables).
[[nodiscard]] bool decode_server_package(std::span<const std::uint8_t> bytes, ServerPackage& out, std::string& error);

// A part of an object that does not bake: the bake goes on without it, the object's file keeps its data.
struct LeftOut {
    std::string chunk, entity;
    std::uint64_t stable = 0;  // 0: no one object is at fault
    std::string part, reason;  // no part: the object itself
    bool kept = false;         // reported only: nothing of the object is left out
    std::string group{};       // what it counts with where the reason names an id of its own; empty: the reason
    bool names_nothing = false;  // a field whose object was not found: a Warning, the files keep the name
    bool waits = false;          // for the import of a listed asset: the part comes with it
    std::uint32_t objects = 0;  // of a component no loaded code declares: how many objects have it, this the first
    [[nodiscard]] std::string object() const;  // the chunk and the object
    [[nodiscard]] std::string text() const;
};
// One Error per component type and reason, a Warning where a field names nothing: the first object's line, with more than one their number and the next two.
// Those that wait for an import are one Warning together.
void report_left_out(std::span<const LeftOut> parts);
// The collider meshes of an expanded chunk bound for a bake; one that is not to be read is left out by name.
void bind_chunk_colliders(const scene::Project& project, scene::Document& expanded, std::string_view chunk_dir, std::vector<LeftOut>& left_out);

// What the bake made of one chunk, and the size of each part.
struct PackageStats {
    std::vector<LeftOut> left_out;
    std::uint32_t rows = 0, statics = 0, samples = 0, externals = 0, dropped = 0, stable = 0;
    std::uint64_t entity_bytes = 0, static_bytes = 0, heightfield_bytes = 0, table_bytes = 0, shape_bytes = 0, navigation_bytes = 0, bytes = 0;
    std::uint32_t unregistered = 0;  // components the bake did not know: the game's code was not loaded, and with it the bytes can differ
    bool incomplete = false;         // the section baker left something out: shipped, and baked again next time
};

// The rule of the bake: a component is server-side unless it is presentation state, declared by a library the server profile
// leaves out (schema::Type::client) or a bake input (schema::Type::bake_input). An entity with a server component besides Transform and a static, non-trigger Collider carries state.
[[nodiscard]] bool is_server_component(const schema::Type& type) noexcept;
// Whether the entity carries state, the one rule of both targets' bakes: a component nobody registered is none and counts in `unregistered`.
[[nodiscard]] bool carries_state(const scene::Entity& e, std::uint32_t& unregistered);
// Over the server components by name: name, version and layout fingerprint.
[[nodiscard]] core::Sha256 server_schema_fingerprint();

// Bakes an expanded chunk document (prefabs expanded), which it consumes, and the chunk's terrain.heights in `chunk_dir`; the meshes
// its static colliders name are bound (physics::bind_mesh). `chunk` is the chunk's index in the world index.
[[nodiscard]] bool bake_server_package(scene::Document& expanded, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z,
                                       std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues);
// Where a package sits: its chunk index, its cell (kGraphCoordinate for a graph chunk) and its static block's origin (the cell's corner,
// or a graph chunk's bounds minimum).
struct ChunkSlot {
    std::uint32_t chunk = 0;
    std::uint16_t x = 0, z = 0;
    double origin[3]{};
    const scene::WorldGrid* grid = nullptr;        // with `terrain`: the apron is copied from the neighbours under the chunk's parent directory
    const scene::WorldTerrain* terrain = nullptr;  // the world's terrain block; null or unset: the heights' own range, no apron
    bool heights = true;                           // false: the chunk's terrain.heights stays out (a client package's statics)
    const platform::ResolvedRoot* root = nullptr;  // a project's chunk: every file below the chunk's folder is checked below it at its read
    [[nodiscard]] static ChunkSlot cell(const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z) noexcept;
};
[[nodiscard]] ChunkSlot chunk_slot(const WorldIndex& index, std::uint32_t chunk) noexcept;
[[nodiscard]] bool bake_server_package(scene::Document& expanded, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues);
// The same with section 7, the navigation tiles a section baker made (empty: none).
[[nodiscard]] bool bake_server_package(scene::Document& expanded, std::string_view chunk_dir, const ChunkSlot& slot, std::span<const std::uint8_t> navigation, std::vector<std::uint8_t>& out,
                                       PackageStats& stats, std::vector<scene::Issue>& issues);
// Binds the meshes a chunk's colliders name before its bake, issues by text; the pack builder registers one over the project's
// asset database. Without one (the server profile has no asset database) a Convex or Mesh record's mesh must be bound already.
using MeshBinder = bool (*)(const scene::Project& project, const scene::Document& chunk, std::vector<std::string>& issues);
void set_bake_mesh_binder(MeshBinder binder) noexcept;
[[nodiscard]] MeshBinder bake_mesh_binder() noexcept;
// What mesh assets hold now, one digest each in the order given, zero for one the project does not have; registered beside the binder.
using MeshDigester = void (*)(const scene::Project& project, std::span<const std::uint64_t> meshes, std::vector<core::Sha256>& out);
void set_bake_mesh_digester(MeshDigester digester) noexcept;
[[nodiscard]] MeshDigester bake_mesh_digester() noexcept;
// Binds the physics materials a chunk's colliders and the world's terrain layers name from the project's documents (those not bound
// yet), so the bake writes their values (manual 41, "Static block").
void bind_chunk_materials(const scene::Project& project, const scene::Document& chunk, const scene::WorldTerrain* terrain);
// Loads the chunk directory, expands its prefabs from the project, binds its collider meshes through the binder and bakes it.
[[nodiscard]] bool bake_server_chunk(const scene::Project& project, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z,
                                     std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues);
// With `world` and a registered section baker, section 7 is the baker's for the slot's unit.
[[nodiscard]] bool bake_server_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, PackageStats& stats, std::vector<scene::Issue>& issues,
                                     const BakeWorld* world = nullptr);
// Loads the chunk directory, expands its prefabs and binds its collider meshes: what bake_server_chunk bakes.
[[nodiscard]] bool load_server_chunk(const scene::Project& project, std::string_view chunk_dir, scene::Document& expanded, std::vector<scene::Issue>& issues, std::vector<LeftOut>* left_out = nullptr);

// A chunk's derivation key is its directory's digest under the bake context: bake and package versions, grid, server schema and
// physics::static_block_format().
[[nodiscard]] core::Sha256 bake_context(const scene::WorldGrid& grid, const core::Sha256& schema);
[[nodiscard]] core::Sha256 package_key(const core::Sha256& context, std::string_view key, const core::Sha256& chunk_digest);

// The commit: the rows enter the world through load_baked (`rows` in baked order), external targets resolve to the live
// always-loaded objects. False with nothing loaded when a target is missing or the bake does not load.
[[nodiscard]] bool commit_server_package(ecs::World& world, const ServerPackage& package, std::vector<ecs::Entity>& rows, std::string& error);

// The static block's records and terrain as physics takes them; the spans point into `package` and `records`.
void static_block_desc(const ServerPackage& package, std::uint32_t chunk, std::vector<physics::StaticRecord>& records, physics::StaticBlockDesc& out);
// A record's world translation as physics places it: the f32 origin plus the offset in double, or the stored value of version 4.
[[nodiscard]] core::Vec3d record_world_position(const ServerPackage& package, const StaticRecord& record) noexcept;
// The block for physics::commit_static_blocks, on any thread: restored from saved shapes of this physics format (`restored` true), else built; another format is refused.
// frame_ecef tags package coordinates with their authored SceneOrigin for a commit after that origin moved.
[[nodiscard]] bool prepare_package_block(const ServerPackage& package, std::uint32_t chunk, physics::PreparedBlock& out, bool& restored, std::string& error,
                                         const schema::Vec3d* frame_ecef = nullptr);
// Once the block is prepared: the package without its saved shapes (the last section) in a buffer of its own, `view` pointing into it.
void drop_saved_shapes(std::vector<std::uint8_t>& bytes, ServerPackage& view);
// Whether the block can be made from the records alone: a Convex or Mesh shape needs its saved shape or its bound mesh.
[[nodiscard]] bool made_from_records(const ServerPackage& package) noexcept;

}  // namespace jage::streaming

JAGE_FP_STRICT_END
