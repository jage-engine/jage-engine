#pragma once
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::streaming {

// world.jageworld (manual 41): header, section table, records, adjacency, names, strings, SHA-256 footer; little endian.
inline constexpr char kIndexMagic[8] = {'J', 'A', 'G', 'E', 'W', 'R', 'L', 'D'};
inline constexpr std::uint32_t kIndexVersion = 7;        // the newest this engine reads: 2..5 earlier sections, 6 section 8 flipped materials, 7 section 9 navigation
inline constexpr std::uint32_t kIndexVersionPlain = 1;   // a grid without portals; index_with_packages makes a version 2 of it
inline constexpr std::uint32_t kIndexVersionGraph = 3;   // graph chunks or explicit portals, with or without section 5
inline constexpr std::uint32_t kIndexVersionLayers = 4;  // a chunk with content outside the first layer: section 5 holds one entry per unit
inline constexpr std::uint32_t kIndexVersionMaterials = 5;  // adds section 7: deduplicated (material_id, layout_hash) uses and HLOD/terrain flags
inline constexpr std::uint32_t kIndexVersionFlippedMaterials = 6;  // adds section 8: deduplicated flipped (det < 0) MaterialUse entries
inline constexpr std::uint32_t kIndexVersionNavigation = 7;  // adds section 9: per navigation profile the settings hash and the world's tile count
inline constexpr std::uint32_t kMaxLayers = 32;
inline constexpr std::uint64_t kMaxPackageBytes = std::uint64_t{1} << 40;  // a package's length at most: the budgets add them in 64 bits
inline constexpr std::uint64_t kMaxCellEntries = std::uint64_t{1} << 24;  // per derived list: cells the covers and the graph chunks' bounds name
inline constexpr std::uint32_t kNoChunk = 0xFFFFFFFFu;
inline constexpr std::uint16_t kGraphCoordinate = 0xFFFF;
inline constexpr std::size_t kHeaderBytes = 64;
inline constexpr std::size_t kSectionEntryBytes = 16;

enum class IndexKind : std::uint32_t { Grid = 0, Graph = 1 };
enum class Section : std::uint32_t { Records = 1, Adjacency = 2, Names = 3, Strings = 4, Packages = 5, Portals = 6, Materials = 7, FlippedMaterials = 8, Navigation = 9 };

// Section 9: one entry per navigation profile, summed from the server packages' section 7 heads (manual 47).
struct NavigationEntry {
    std::uint64_t settings_hash = 0;
    std::uint32_t profile = 0;
    std::uint32_t tiles = 0;
};
static_assert(sizeof(NavigationEntry) == 16);

namespace material_flags {
inline constexpr std::uint32_t kHasHlod = 1u << 0;          // world has baked far-field proxies (hlod/<chunk>/index.json)
inline constexpr std::uint32_t kHasTerrainCdlod = 1u << 1;  // world declares a CDLOD terrain block
inline constexpr std::uint32_t kHasFlipped = 1u << 2;       // world has mirrored (det < 0) MeshRenderer placements
}  // namespace material_flags

// Section 7, one material and stable vertex-layout hash pair used by the world, sorted ascending by (material_id, layout_hash).
struct MaterialUse {
    std::uint64_t material_id = 0;
    std::uint64_t layout_hash = 0;  // 0 = standard 64-byte GpuVertex; non-zero = FNV-1a 64-bit hash of the vertex layout description
};
static_assert(sizeof(MaterialUse) == 16);
// A build target of the chunk packages in section 5; a proxy package holds a chunk's far-field proxies (manual 41, "Far ring").
enum class PackageTarget : std::uint32_t { Server = 1, Client = 2, Proxy = 3 };

namespace flags {
inline constexpr std::uint32_t kAlwaysLoaded = 1u << 0;   // chunk.json always_loaded
inline constexpr std::uint32_t kFailed = 1u << 1;         // did not load at build: counts are zero, the cover is its own cell
inline constexpr std::uint32_t kAbsent = 1u << 2;         // no directory for this cell
inline constexpr std::uint32_t kExplicitBounds = 1u << 3; // chunk.json bounds joined the content bounds
inline constexpr std::uint32_t kOutlier = 1u << 4;        // an object lies outside the grid
inline constexpr std::uint32_t kFarReaching = 1u << 5;    // the cover leaves the 3 x 3 cells around the chunk
inline constexpr std::uint32_t kGraph = 1u << 6;          // a graph chunk: its declared 3D bounds are its space, it is no grid cell
}  // namespace flags

// One chunk, 64 bytes.
struct ChunkRecord {
    std::uint32_t name = 0;          // byte offset into the name strings
    std::uint16_t x = 0, z = 0;      // grid cell; kGraphCoordinate for a graph chunk
    std::uint32_t flags = 0;
    std::uint32_t layers = 0;        // bit i: the world's layer i
    float min[3]{}, max[3]{};        // content bounds in world space, rounded outward
    std::uint16_t cover[4]{};        // covered cells x0, z0, x1, z1, inclusive
    std::uint32_t entities = 0;      // the chunk document's entities
    std::uint32_t shapes = 0;        // its entities with a Collider
    std::uint8_t digest[8]{};        // the first bytes of the chunk directory's SHA-256
};
static_assert(sizeof(ChunkRecord) == 64);

enum class PortalKind : std::uint16_t { TerrainEdge = 1, Door = 2, Teleporter = 3 };
// side: a terrain edge's side of the neighbour (0 -x, 1 +x, 2 -z, 3 +z), or an explicit portal's record in section 6
struct Neighbour {
    std::uint32_t chunk = 0;
    std::uint16_t kind = 0;
    std::uint16_t side = 0;
};
static_assert(sizeof(Neighbour) == 8);

// Section 5, per target and chunk: the package's SHA-256 (of its plain bytes, the content table's hash) and its stored bytes in
// its pack; zero for a chunk without a package (absent).
struct PackageEntry {
    std::uint8_t sha256[32]{};
    std::uint64_t stored = 0;
    [[nodiscard]] bool present() const noexcept { return stored != 0; }
};
static_assert(sizeof(PackageEntry) == 40);

// Section 6, one explicit portal, 64 bytes: a door between two chunks (both list it) or a teleporter (its `from` lists it).
struct PortalRecord {
    std::uint32_t from = 0, to = 0;  // chunk indices; a door has from < to
    std::uint16_t kind = 0;          // PortalKind Door or Teleporter
    std::uint16_t vertices = 0;      // aperture points, in the vertex list from `first`
    std::uint32_t first = 0;
    float position[3]{};             // the frame's origin in world space
    float rotation[4]{};             // x y z w; the aperture lies in the frame's x-y plane
    float destination[3]{};          // a teleporter's arrival point
    std::uint8_t zero[8]{};
};
static_assert(sizeof(PortalRecord) == 64);

// Where a position is: its chunk, or kNoChunk beyond the grid and every graph chunk; x and z are its grid cell, unbounded.
struct Place {
    std::uint32_t chunk = kNoChunk;
    std::int32_t x = 0, z = 0;
};

// A chunk the walk reached: its hops (the fewest over the cells its cover holds) and the hops to its own place, which order the queue.
struct Reach {
    std::uint32_t chunk = 0;
    std::int32_t hops = 0, own = 0;
};
// The walk's memory, one per caller; sized on first use.
struct WalkScratch {
    std::vector<std::uint32_t> stamp, chunk_stamp;
    std::vector<std::int32_t> hops, chunk_hops;
    std::vector<std::vector<std::uint32_t>> levels;
    std::vector<std::uint32_t> touched;
    std::uint32_t generation = 0;
};

struct CellRange {
    std::int32_t x0 = 0, z0 = 0, x1 = -1, z1 = -1;  // inclusive
    [[nodiscard]] bool contains(std::int32_t x, std::int32_t z) const noexcept { return x >= x0 && x <= x1 && z >= z0 && z <= z1; }
};

// The cell math of a grid: concrete, no table, no virtual call.
struct GridLookup {
    double origin_x = 0, origin_z = 0, cell = 1, inv_cell = 1;
    std::int32_t nx = 0, nz = 0;
    // the cell of one axis, -1 outside; cell i spans origin + i * cell <= p < origin + (i + 1) * cell
    [[nodiscard]] static std::int32_t axis(double p, double origin, double cell, double inv, std::int32_t n) noexcept {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
        const double t = (p - origin) * inv;
        if (!(t > -2.0 && t < static_cast<double>(n) + 2.0)) return -1;
        auto i = jage::core::saturate_cast<std::int32_t>(std::floor(t));
        if (p < origin + static_cast<double>(i) * cell) --i;
        else if (p >= origin + static_cast<double>(i + 1) * cell) ++i;
        return static_cast<std::uint32_t>(i) < static_cast<std::uint32_t>(n) ? i : -1;
    }
    [[nodiscard]] std::uint32_t cell_of(double x, double z) const noexcept {
        const std::int32_t cx = axis(x, origin_x, cell, inv_cell, nx);
        const std::int32_t cz = axis(z, origin_z, cell, inv_cell, nz);
        return (cx | cz) < 0 ? kNoChunk : static_cast<std::uint32_t>(cz) * static_cast<std::uint32_t>(nx) + static_cast<std::uint32_t>(cx);
    }
    // the cell coordinate without the range check (a source outside the grid still has a cell)
    [[nodiscard]] std::int64_t unbounded(double p, double origin) const noexcept {
        const double t = (p - origin) * inv_cell;
        if (!(t > -9.0e15 && t < 9.0e15)) return t > 0 ? INT64_MAX / 2 : INT64_MIN / 2;
        auto i = jage::core::saturate_cast<std::int64_t>(std::floor(t));
        if (p < origin + static_cast<double>(i) * cell) --i;
        else if (p >= origin + static_cast<double>(i + 1) * cell) ++i;
        return i;
    }
};

// A graph chunk's record from its declared bounds: rounded outward, over the cells they reach.
void graph_space(ChunkRecord& record, const GridLookup& grid, const double min[3], const double max[3]) noexcept;
[[nodiscard]] float round_down(double v) noexcept;  // the nearest float not above, not below it
[[nodiscard]] float round_up(double v) noexcept;

class WorldIndex {
public:
    // Checks magic, version, footer hash and every section; on failure `out` is unchanged and `error` says why.
    [[nodiscard]] static bool parse(std::span<const std::uint8_t> bytes, WorldIndex& out, std::string& error);
    [[nodiscard]] static bool read(std::string_view path, WorldIndex& out, std::string& error);

    [[nodiscard]] std::uint32_t version() const noexcept { return version_; }
    [[nodiscard]] IndexKind kind() const noexcept { return kind_; }
    [[nodiscard]] const GridLookup& grid() const noexcept JAGE_LIFETIMEBOUND { return grid_; }
    [[nodiscard]] std::uint32_t chunk_count() const noexcept { return static_cast<std::uint32_t>(records_.size()); }
    [[nodiscard]] const ChunkRecord& record(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND { return records_[chunk]; }
    [[nodiscard]] std::span<const ChunkRecord> records() const noexcept JAGE_LIFETIMEBOUND { return records_; }

    // The chunk holding a world position, kNoChunk outside the grid: records are in the order z * nx + x.
    [[nodiscard]] std::uint32_t cell_of(double x, double z) const noexcept { return grid_.cell_of(x, z); }
    [[nodiscard]] std::uint32_t chunk_at(std::int32_t x, std::int32_t z) const noexcept {
        return x < 0 || z < 0 || x >= grid_.nx || z >= grid_.nz ? kNoChunk : static_cast<std::uint32_t>(z) * static_cast<std::uint32_t>(grid_.nx) + static_cast<std::uint32_t>(x);
    }
    [[nodiscard]] std::span<const Neighbour> neighbours(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
        return std::span<const Neighbour>(neighbours_).subspan(offsets_[chunk], offsets_[chunk + 1] - offsets_[chunk]);
    }
    // terrain edges (each listed by both cells) and explicit portals
    [[nodiscard]] std::uint32_t portal_count() const noexcept { return terrain_edges_ / 2 + static_cast<std::uint32_t>(portals_.size()); }
    [[nodiscard]] std::uint32_t terrain_edge_count() const noexcept { return terrain_edges_ / 2; }
    [[nodiscard]] std::span<const PortalRecord> portals() const noexcept JAGE_LIFETIMEBOUND { return portals_; }
    [[nodiscard]] std::span<const float> portal_vertices(const PortalRecord& p) const noexcept JAGE_LIFETIMEBOUND {
        return std::span<const float>(vertices_).subspan(static_cast<std::size_t>(p.first) * 2, static_cast<std::size_t>(p.vertices) * 2);
    }
    // the explicit portals of a chunk, after its terrain edges
    [[nodiscard]] std::span<const Neighbour> explicit_neighbours(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND {
        return std::span<const Neighbour>(neighbours_).subspan(explicit_[chunk], offsets_[chunk + 1] - explicit_[chunk]);
    }
    [[nodiscard]] std::uint32_t grid_chunk_count() const noexcept { return grid_chunks_; }
    [[nodiscard]] bool is_graph(std::uint32_t chunk) const noexcept { return chunk >= grid_chunks_; }
    // graph chunks whose bounds overlap a grid cell's column, ascending; those whose bounds reach beyond the grid
    [[nodiscard]] std::span<const std::uint32_t> overlay(std::uint32_t cell) const noexcept JAGE_LIFETIMEBOUND {
        return std::span<const std::uint32_t>(overlay_).subspan(overlay_start_[cell], overlay_start_[cell + 1] - overlay_start_[cell]);
    }
    [[nodiscard]] std::span<const std::uint32_t> graph_outside() const noexcept JAGE_LIFETIMEBOUND { return outside_; }
    // The chunk holding a 3D position: a graph chunk whose bounds hold it (min <= p < max), else the grid cell, else kNoChunk.
    [[nodiscard]] std::uint32_t locate(double x, double y, double z) const noexcept;
    [[nodiscard]] Place place_of(double x, double y, double z) const noexcept;
    // Another space for a graph chunk while its document is edited; false when the cell lists would pass their limit, and nothing changed.
    // A residency over this index looks again with places_changed.
    [[nodiscard]] bool set_space(std::uint32_t chunk, const double min[3], const double max[3], std::string& error);
    // Every chunk within `radius` hops of `from`, ascending (manual 41, "The walk"): a hop crosses a portal, a corner of two terrain
    // edges is one hop, a grid chunk is as near as the nearest cell its cover holds, a graph chunk only through its portals.
    void walk(const Place& from, std::int32_t radius, WalkScratch& scratch, std::vector<Reach>& out) const;
    [[nodiscard]] CellRange covered(std::uint32_t chunk) const noexcept {
        const ChunkRecord& r = records_[chunk];
        return CellRange{r.cover[0], r.cover[1], r.cover[2], r.cover[3]};
    }
    // Chunks whose covered range, grown by `radius` cells, holds cell (x, z): ascending, each once.
    void chunks_wanted(std::int32_t x, std::int32_t z, std::int32_t radius, std::vector<std::uint32_t>& out) const;
    // Chunks whose cover leaves the 3 x 3 cells around them, ascending.
    [[nodiscard]] std::span<const std::uint32_t> far_reaching() const noexcept JAGE_LIFETIMEBOUND { return far_; }

    [[nodiscard]] std::string_view name(std::uint32_t chunk) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint32_t find(std::string_view name) const noexcept;  // binary search over the sorted name table
    [[nodiscard]] std::string_view key_pattern() const noexcept JAGE_LIFETIMEBOUND { return key_; }
    [[nodiscard]] const std::vector<std::string>& layer_names() const noexcept JAGE_LIFETIMEBOUND { return layers_; }
    // A unit is one layer of one chunk, `layer * chunk_count + chunk` (manual 41, "Runtime layers"); when no chunk holds content
    // outside the first layer (or below version 4) every chunk is one unit on its record's layer and the units are the chunks.
    [[nodiscard]] std::uint32_t unit_layers() const noexcept { return has_layer_units_ ? static_cast<std::uint32_t>(layers_.size()) : 1u; }
    [[nodiscard]] std::uint32_t unit_count() const noexcept { return chunk_count() * unit_layers(); }
    [[nodiscard]] std::uint32_t unit_chunk(std::uint32_t unit) const noexcept { return unit % chunk_count(); }
    [[nodiscard]] std::uint32_t unit_layer(std::uint32_t unit) const noexcept;  // the world's layer index of the unit
    [[nodiscard]] bool unit_present(std::uint32_t unit) const noexcept;         // its chunk holds content on its layer
    [[nodiscard]] std::string unit_name(std::uint32_t unit) const;              // the chunk's name, and "@<layer>" for a unit past the first layer
    [[nodiscard]] std::uint32_t find_unit(std::string_view name) const noexcept;  // the unit of a unit_name, kNoChunk for none
    [[nodiscard]] std::uint32_t unit_of(std::uint32_t chunk, std::uint32_t layer) const noexcept { return unit_layers() == 1 ? chunk : layer * chunk_count() + chunk; }
    // The parent of each layer: the layer whose name is this one's up to its last '.', kNoChunk for a top-level layer.
    [[nodiscard]] std::span<const std::uint32_t> layer_parents() const noexcept JAGE_LIFETIMEBOUND { return layer_parents_; }

    // Section 5: the package of a unit (a chunk when unit_layers() is 1) for `target`, null when the index names no packages for it.
    [[nodiscard]] const PackageEntry* package(PackageTarget target, std::uint32_t unit) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool has_target(PackageTarget target) const noexcept;

    // Section 7 (version 5): deduplicated (material_id, layout_hash) uses and HLOD/CDLOD terrain presence flags.
    [[nodiscard]] bool has_materials() const noexcept { return has_materials_; }
    [[nodiscard]] std::uint32_t material_flags() const noexcept { return material_flags_; }
    [[nodiscard]] bool has_hlod() const noexcept { return (material_flags_ & material_flags::kHasHlod) != 0; }
    [[nodiscard]] bool has_terrain_cdlod() const noexcept { return (material_flags_ & material_flags::kHasTerrainCdlod) != 0; }
    [[nodiscard]] bool has_flipped() const noexcept { return (material_flags_ & material_flags::kHasFlipped) != 0; }
    [[nodiscard]] std::span<const MaterialUse> materials() const noexcept JAGE_LIFETIMEBOUND { return materials_; }
    [[nodiscard]] std::span<const MaterialUse> flipped_materials() const noexcept JAGE_LIFETIMEBOUND { return flipped_materials_; }
    // Section 9 (version 7): per navigation profile the settings hash and the tile count of the world's server packages; empty without one.
    [[nodiscard]] std::span<const NavigationEntry> navigation() const noexcept JAGE_LIFETIMEBOUND { return navigation_; }

    [[nodiscard]] const core::Sha256& hash() const noexcept JAGE_LIFETIMEBOUND { return hash_; }  // the footer
    [[nodiscard]] std::size_t file_bytes() const noexcept { return file_bytes_; }
    [[nodiscard]] std::size_t resident_bytes() const noexcept;  // every heap block this object holds plus itself

private:
    [[nodiscard]] bool derive(std::string& error);  // the overlay, the graph chunks beyond the grid and the cover lists, from the records
    std::uint32_t version_ = 0;
    IndexKind kind_ = IndexKind::Grid;
    GridLookup grid_;
    std::vector<ChunkRecord> records_;
    std::vector<std::uint32_t> offsets_;
    std::vector<Neighbour> neighbours_;
    std::vector<std::uint32_t> sorted_;  // record indices by name
    std::vector<std::uint32_t> far_;
    std::string names_;                  // NUL-terminated names
    std::string key_;
    std::vector<std::string> layers_;
    std::vector<std::uint32_t> layer_parents_;
    std::vector<std::pair<PackageTarget, std::vector<PackageEntry>>> packages_;  // by target, in file order
    std::vector<PortalRecord> portals_;
    std::vector<float> vertices_;
    std::vector<std::uint32_t> explicit_;                  // per chunk: its first explicit neighbour
    std::vector<std::uint32_t> overlay_start_, overlay_;  // per grid cell, the graph chunks over it
    std::vector<std::uint32_t> outside_;                  // graph chunks reaching beyond the grid
    std::vector<std::uint32_t> covering_start_, covering_; // per grid cell, the other grid chunks whose cover holds it
    std::uint32_t grid_chunks_ = 0, terrain_edges_ = 0;
    bool has_layer_units_ = false;
    bool has_materials_ = false;
    std::uint32_t material_flags_ = 0;
    std::vector<MaterialUse> materials_;
    std::vector<MaterialUse> flipped_materials_;
    std::vector<NavigationEntry> navigation_;
    core::Sha256 hash_;
    std::size_t file_bytes_ = 0;
};

// Replaces section 5 with one entry per unit per target (none: removed); below version 3 gives 2, or 1 without targets.
struct TargetPackages {
    PackageTarget target = PackageTarget::Server;
    std::vector<PackageEntry> chunks;  // by unit (WorldIndex::unit_count), the chunks when unit_layers() is 1
    std::vector<NavigationEntry> navigation;  // the server target's section 9, by profile; empty: none (navigation_summary sums it)
};
[[nodiscard]] bool index_with_packages(std::span<const std::uint8_t> index, std::span<const TargetPackages> targets, std::vector<std::uint8_t>& out, std::string& error);
[[nodiscard]] std::string_view target_name(PackageTarget target) noexcept;  // "server", "client", "proxy"



// The JSON twin of an index (jage streaming info --json): every header field, record, neighbour list and the hash.
[[nodiscard]] core::json::Value index_json(const WorldIndex& index);
[[nodiscard]] std::string flag_names(std::uint32_t flags);  // "failed,outlier", empty for none
[[nodiscard]] std::string_view portal_kind_name(std::uint16_t kind) noexcept;  // "terrain_edge", "door", "teleporter"

namespace detail {
// A package section of `bytes` holds `targets` lists of `per_target` bytes, one per target.
[[nodiscard]] bool package_section_holds(std::uint64_t targets, std::uint64_t bytes, std::uint64_t per_target) noexcept;
}  // namespace detail

}  // namespace jage::streaming

JAGE_FP_STRICT_END
