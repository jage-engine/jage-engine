#pragma once
#include <cstdint>
#include <functional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/package.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The client package of a chunk, client/<key>.jagechunk (manual 41, "Client packages"): its render entities as a baked ECS chunk with
// static mesh renderers grouped by a shared render key, and the asset ids the client binds before the chunk enters the world.
namespace jage::streaming {

inline constexpr char kClientPackageMagic[8] = {'J', 'A', 'G', 'E', 'C', 'P', 'K', 'G'};
inline constexpr std::uint32_t kClientPackageVersion = 5;  // 3: section 6 carries the terrain, section 5 colliders alone; 5: section 6 adds the terrain layers' materials and paint
inline constexpr std::uint32_t kClientFlowPackageVersion = 8;  // section 9 carries the water flow fields, sections 7 and 8 are empty without cells or soft borders
inline constexpr std::uint32_t kClientPackageVersionCells = 6;  // 4 (6 with the materials): section 7 carries the vegetation cells; a chunk without them stays version 5
inline constexpr std::uint32_t kClientPackageVersionBlend = 7;  // section 8 carries the second layers of soft paint borders, section 7 is empty without cells; a chunk without them stays version 5 or 6
inline constexpr std::uint32_t kClientGroupPackageVersion = 10;
inline constexpr std::uint32_t kClientBakeVersion = 6;  // 5: the statics name no server schema; 4: section 6 carries the neighbours' cut quads of the physics apron
// The shared value of a static mesh renderer's row: (mesh, material, layers) hashed, so each archetype chunk is one instance table.
inline constexpr ecs::TypeId kRenderBatchKey = core::fnv1a64("RenderBatch");

enum class ClientSection : std::uint32_t { Entities = 1, Assets = 2, StableIds = 3, Referrers = 4, Statics = 5, Terrain = 6, Vegetation = 7, SoftBorders = 8, Flows = 9, Members = 11 };

struct ClientPackageHeader {
    char magic[8] = {'J', 'A', 'G', 'E', 'C', 'P', 'K', 'G'};
    std::uint32_t version = kClientPackageVersion;
    std::uint32_t sections = 6;
    std::uint16_t x = 0, z = 0;
    std::uint32_t rows = 0;          // baked rows, external targets included
    std::uint32_t assets = 0;        // asset ids to bind before the commit
    std::uint32_t stable = 0;
    std::uint32_t externals = 0;
    std::uint32_t batched = 0;       // rows carrying kRenderBatchKey
    std::uint32_t dropped = 0;       // document entities that are no render entity and hold none
    std::uint32_t zero = 0;
    std::uint64_t schema = 0;        // the first 8 bytes of client_schema_fingerprint() at the bake
    std::uint64_t zero2 = 0;
};
static_assert(sizeof(ClientPackageHeader) == 64);

// Section 6: the tile's codes on the world's u16 grid with the physics apron, and its surface map (manual 41, "Client packages").
struct ClientTerrainHead {
    scene::HeightsHead heights;         // the tile's head as the server package's section 3 holds it
    double base = 0, quantum = 0;       // the world's u16 grid
    std::uint32_t samples = 0, apron = 0, hole_quads = 0;  // apron: terrain::kApron
    std::uint32_t ring_bytes = 0;       // the apron_holes bits after the surface map (terrain::apron_holes), 0: none cut
};
static_assert(sizeof(ClientTerrainHead) == 96);
struct ClientTerrain {
    const ClientTerrainHead* head = nullptr;  // null: no terrain
    std::span<const std::uint16_t> codes;     // (samples + 2 apron)^2 world codes, rows along +z, the physics apron's ring around the tile
    std::span<const std::uint8_t> quads;      // (samples + 1)^2, terrain::surface_quads of the tile and its 8 neighbours' paint and holes
    std::span<const std::uint8_t> apron_holes;  // physics::StaticTerrain::apron_holes as the server bakes it; empty: none cut
    std::span<const physics::TerrainLayerMaterial> layers;  // after the ring, 8-aligned, behind a TerrainLayersHead: as the server package's
    std::span<const std::uint8_t> paint;
    std::span<const std::uint16_t> blend = {};  // section 8: (samples + 1)^2, terrain::surface_blend; empty: no soft border
};

// Section 7 (version 4): the chunk's vegetation.cells as its file holds them after the head (manual 48).
struct ClientVegetationHead {
    std::uint32_t quads = 0;          // per axis, the tile's quads
    std::uint32_t stream = 0;         // bytes of the raw deflate after the head
    std::uint32_t zero[2]{};
};
static_assert(sizeof(ClientVegetationHead) == 16);
struct ClientVegetation {
    const ClientVegetationHead* head = nullptr;  // null: no cells
    std::span<const std::uint8_t> stream;        // the raw deflate of quads^2 cells at z * quads + x
};

struct ClientMember {
    std::uint64_t mesh, material;
    std::uint32_t group, level, levels, zero;
    float x, y, z, size;
};
static_assert(sizeof(ClientMember) == 48);

struct ClientPackage {
    std::span<const ClientMember> members;
    ClientPackageHeader header;
    scene::SceneBinding flows;
    std::span<const std::uint8_t> entities;   // JAGECHNK
    bool names_taken = false;                      // the decode job had ecs::read_baked_names take their names: the commit looks at none
    std::span<const std::uint64_t> assets;    // ascending
    std::span<const StableEntry> stable;      // kinds Row and External
    std::span<const std::uint32_t> referrers;
    std::span<const std::uint8_t> statics;    // a server package of the chunk's static colliders alone; empty: none
    ClientTerrain terrain;
    ClientVegetation vegetation;
    std::size_t bytes = 0, terrain_bytes = 0;
};

// The client package carries presentation, client-only and shared chunk components. A prefab template named by a type both sides
// simulate (schema::Type::both_sides) is carried whole, its server components included.
[[nodiscard]] bool is_client_component(const schema::Type& type) noexcept;
[[nodiscard]] core::Sha256 client_schema_fingerprint();

struct ClientStats {
    std::vector<LeftOut> left_out;
    std::uint32_t rows = 0, assets = 0, stable = 0, externals = 0, batched = 0, dropped = 0, archetypes = 0, statics = 0, samples = 0, unregistered = 0;
    std::uint32_t cell_quads = 0;     // section 7's quads per axis, 0: no cells
    std::uint64_t entity_bytes = 0, static_bytes = 0, terrain_bytes = 0, vegetation_bytes = 0, blend_bytes = 0, bytes = 0;
};

// Bakes an expanded chunk document, which it consumes (manual 41), each row owned by `slot.chunk`; `terrain` is section 6, `vegetation`
// section 7 (bake_client_vegetation), which makes the package version 4; without it the package is version 3 byte for byte.
[[nodiscard]] bool bake_client_package(scene::Document& expanded, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, ClientStats& stats,
                                       std::vector<scene::Issue>& issues, std::span<const std::uint8_t> statics = {}, std::span<const std::uint8_t> terrain = {},
                                       std::span<const std::uint8_t> vegetation = {}, std::span<const std::uint16_t> blend = {});
// Section 8: terrain::surface_blend of the chunk's and its neighbours' terrain.blend and holes; `out` empty without a soft border.
[[nodiscard]] bool bake_client_blend(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint16_t>& out, std::vector<scene::Issue>& issues);
// Section 7: the chunk's vegetation.cells checked (head, size, bits) against the tile's quads; `out` empty without the file.
[[nodiscard]] bool bake_client_vegetation(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, std::vector<scene::Issue>& issues);
// Puts `blend` into a baked package as its section 8, or takes the section out when empty: the bytes a bake of the chunk gives.
[[nodiscard]] bool set_client_blend(std::vector<std::uint8_t>& package, std::span<const std::uint16_t> blend, std::string& error);
// Section 6: the server package's aproned heights as world codes (one off the grid is an issue) and the surface map of the chunk's
// and its neighbours' paint and holes; `out` empty without terrain.heights, which needs the slot's world terrain block and grid.
[[nodiscard]] bool bake_client_terrain(std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, std::vector<scene::Issue>& issues);
// The colliders a client's prediction stands on: the chunk's static colliders (none of a body with state), baked as the server
// bakes them into a package of no rows and no terrain; `out` empty without one. Consumes `expanded`.
[[nodiscard]] bool bake_client_statics(scene::Document& expanded, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, PackageStats& stats,
                                       std::vector<scene::Issue>& issues);
// Loads the chunk directory, expands its prefabs from the project's registered prefabs and bakes it.
[[nodiscard]] bool bake_client_chunk(const scene::Project& project, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out, ClientStats& stats,
                                     std::vector<scene::Issue>& issues);
[[nodiscard]] bool bake_client_chunk(const scene::Project& project, std::string_view chunk_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z,
                                     std::vector<std::uint8_t>& out, ClientStats& stats, std::vector<scene::Issue>& issues);
// A chunk's statics kept between bakes of its document while its colliders, their ancestors and its terrain files stay as they were.
struct ClientStaticsCache {
    core::Sha256 key{};
    bool set = false;
    std::vector<std::uint8_t> bytes;
    std::uint64_t baked = 0, reused = 0;
    core::Sha256 terrain_key{};                 // the terrain files of the chunk and its neighbours by size and time
    bool terrain_set = false;
    std::vector<std::uint8_t> terrain;
    std::vector<LeftOut> left_out;              // of the kept statics
    std::set<std::string> said;                 // what the last bake reported
    std::vector<std::uint64_t> meshes;          // the mesh assets its colliders name, ascending
    core::Sha256 mesh_digest{};                 // what those held, by collider_mesh_digests
};
// An open chunk document baked as bake_client_chunk bakes its directory (terrain read from `chunk_dir`, section 6 with a slot that
// names the world's terrain); the editor's re-bake.
[[nodiscard]] bool bake_client_document(const scene::Project& project, const scene::Document& doc, std::string_view chunk_dir, const ChunkSlot& slot, std::vector<std::uint8_t>& out,
                                        ClientStats& stats, std::vector<scene::Issue>& issues, ClientStaticsCache* cache = nullptr,
                                        const scene::PrefabLoader* prefab_loader = nullptr);
enum class RowUpdate : std::uint8_t { Same, Written, Rebake };
// Writes an edited entity of a chunk's document (`e`, expanded) into the row its package made, as a new bake would; the statics stay as baked.
// Rebake, with nothing written: other components, a lost reference, another mirroring or an asset beyond the package's own (`assets`, ascending).
[[nodiscard]] RowUpdate update_client_row(ecs::World& world, std::uint32_t unit, const scene::Entity& e, const std::function<std::uint64_t(scene::LocalId)>& stable_of,
                                          std::span<const std::uint64_t> assets);
// The derivation context of the client packages: bake and package versions, the grid, the client schema and the prefabs.
[[nodiscard]] core::Sha256 client_bake_context(const scene::WorldGrid& grid, const core::Sha256& schema);

// Checks header, sections, sort orders and indices; views into `bytes`, which must outlive it and start on 8 bytes. Reads version 3
// (six sections) and version 4 (seven, the cells' deflate inflated when the chunk enters the vegetation ring).
[[nodiscard]] bool decode_client_package(std::span<const std::uint8_t> bytes, ClientPackage& out, std::string& error);
// Section 6 as physics takes it: the heights decoded from the codes to the floats the server package holds, the holes from the cut
// quads inside the tile in scene::holes_bytes order, the world's range; the spans point into `heights`, `holes` and the package.
void client_terrain_desc(const ClientTerrain& terrain, std::vector<float>& heights, std::vector<std::uint8_t>& holes, physics::StaticTerrain& out);
// The decode job's static block: section 5 restored for this physics format or built otherwise, with terrain from section 6; false without either.
// frame_ecef tags package coordinates with their authored SceneOrigin for a commit after that origin moved.
[[nodiscard]] bool prepare_client_block(const ClientPackage& package, const ServerPackage& statics, std::uint32_t chunk, physics::PreparedBlock& out, bool& restored, std::string& error,
                                        std::span<const std::uint64_t> excluded = {}, const schema::Vec3d* frame_ecef = nullptr);
// The rows enter the world through load_baked (`rows` in baked order), external targets resolved to the always-loaded objects.
[[nodiscard]] bool commit_client_package(ecs::World& world, const ClientPackage& package, std::vector<ecs::Entity>& rows, std::string& error);

// The client's activate ring holds every chunk a ghost in its interest can stand in when it reaches ceil(leave radius / cell) cells
// around the source's cell, and on a world with doors the interest's door hops beyond them (manual 41, "The client ring and the server's interest").
[[nodiscard]] std::int32_t cells_for_radius(double radius_m, double cell_m) noexcept;
// The sources' entities and activate radii as one key: a source replaced or its radius changed gives another key at the same count.
[[nodiscard]] std::uint64_t sources_key(ecs::Query& sources);
[[nodiscard]] bool client_ring_covers_interest(std::int32_t activate_radius, double cell_m, double leave_radius_m, std::uint32_t door_hops, std::string& error);

}  // namespace jage::streaming

JAGE_FP_STRICT_END
