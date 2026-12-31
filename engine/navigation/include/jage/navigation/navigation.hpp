#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Navigation (manual 47): tiles baked by Recast from collision triangles, a mesh per agent profile with link chains in a stable order,
// and own queries ordered by stable polygon ids, so every answer is the same bits on every machine and for every order tiles arrive in.
namespace jage::navigation {

using schema::Vec3;

inline constexpr std::uint32_t kMaxProfiles = 8;
inline constexpr std::uint8_t kNullArea = 0;       // not walkable
inline constexpr std::uint8_t kWalkableArea = 63;  // the default walkable area; 1 to 62 are the named areas
inline constexpr std::uint32_t kMaxTilePolygons = 4095;
inline constexpr std::uint32_t kMaxTileCells = 255;  // a tile's cells plus both borders
inline constexpr std::uint32_t kLinksPerBorderEdge = 8;
inline constexpr std::uint32_t kTileSetVersion = 1;
inline constexpr std::uint32_t kMaxSearchNodes = 65535;  // a search's node budget is clamped to this
inline constexpr std::uint32_t kLayersPerStack = 64;       // a grid cell's stack holds layers 0 to 63; graph chunk g's starts at (g + 1) x 64
inline constexpr std::uint32_t kMaxGraphChunks = 16382;    // graph chunks a world's stable ids hold

// One agent class: its size, what it climbs, the voxels of its bake and the tile edge.
struct NavProfile {
    schema::StringId name{};
    float height = 2.0f;        // metres
    float radius = 0.4f;        // metres
    float climb = 0.9f;         // metres of step
    float slope = 45.0f;        // degrees
    float cell = 0.25f;         // metres of voxel edge
    float cell_height = 0.1f;   // metres of voxel height
    float tile = 32.0f;         // metres of tile edge; divides the world's cell size
    Vec3 snap{2, 4, 2};         // half extents of the nearest-polygon box
    float max_water_depth = 0;  // ground deeper than this under a water surface has no polygon; 0: no rule
    std::uint32_t layers = 0xffffffffu;  // collider layers the bake reads
    float edge_error = 1.3f;    // voxels a contour may stray from the region border
};

// A named area and its cost per profile.
struct NavArea {
    std::uint32_t id = kWalkableArea;  // 1 to 63
    schema::StringId name{};
    float cost[kMaxProfiles] = {1, 1, 1, 1, 1, 1, 1, 1};
};

// The navigation settings: a singleton of scene.json or of the world document.
struct NavSettings {
    schema::Buffer<NavProfile, kMaxProfiles> profiles;  // empty: one profile of the defaults above
    schema::Buffer<NavArea, 16> areas;                  // an area not listed costs 1
    std::uint32_t paths_per_tick = 64;
    std::uint32_t max_nodes = 2048;
    std::uint32_t carves_per_tick = 4;
};

enum class NavVolumeShape : std::uint8_t { Box = 0, Prism = 1 };

// A bake input on an entity: its colliders get this area, are left out of the bake, or are a water surface the swim depth is measured from.
struct NavModifier {
    std::uint32_t area = kWalkableArea;
    bool ignore = false;
    bool water = false;
};

// A bake input: the walkable ground inside the volume gets its area (0: none). A box of `size` about the entity, or a prism over up to
// eight points of the entity's xz plane from its origin `height` up.
struct NavModifierVolume {
    NavVolumeShape shape = NavVolumeShape::Box;
    Vec3 size{4, 4, 4};
    schema::Buffer<schema::Vec2, 8> points;
    float height = 4;
    std::uint32_t area = 1;
};

void link_navigation_components() noexcept;
// `jage nav bake`, which reads projects: registered by jage_navigation_assets; null in the server profile.
using BakeCommand = int (*)(std::span<const std::string_view> args);
void set_bake_command(BakeCommand command) noexcept;

[[nodiscard]] std::uint32_t profile_count(const NavSettings& settings) noexcept;
[[nodiscard]] NavProfile profile_of(const NavSettings& settings, std::uint32_t profile) noexcept;
[[nodiscard]] float area_cost(const NavSettings& settings, std::uint32_t profile, std::uint32_t area) noexcept;
// The hash a tile set carries: profiles and the bake version; areas and budgets change no tile.
[[nodiscard]] std::uint64_t settings_hash(const NavSettings& settings) noexcept;
// False with the reason when a profile cannot bake: a tile that does not divide `cell_size`, more cells than a tile holds, a value out of range.
[[nodiscard]] bool validate(const NavSettings& settings, double cell_size, std::string& error);
[[nodiscard]] const char* recast_version() noexcept;

// A polygon's id that is the same for every order tiles arrive in: tile z and x (signed 16 bits), stack layer (20 bits), polygon (12 bits).
// Ordering by value orders by (z, x, layer, polygon).
struct StableId {
    std::uint64_t value = 0;
    [[nodiscard]] static StableId make(std::int32_t x, std::int32_t z, std::uint32_t layer, std::uint32_t polygon) noexcept {
        return StableId{(static_cast<std::uint64_t>(static_cast<std::uint16_t>(z + 32768)) << 48) | (static_cast<std::uint64_t>(static_cast<std::uint16_t>(x + 32768)) << 32) |
                        (static_cast<std::uint64_t>(layer & 0xfffffu) << 12) | (polygon & 0xfffu)};
    }
    [[nodiscard]] std::int32_t z() const noexcept { return static_cast<std::int32_t>(value >> 48) - 32768; }
    [[nodiscard]] std::int32_t x() const noexcept { return static_cast<std::int32_t>((value >> 32) & 0xffffu) - 32768; }
    [[nodiscard]] std::uint32_t layer() const noexcept { return static_cast<std::uint32_t>((value >> 12) & 0xfffffu); }
    [[nodiscard]] std::uint32_t polygon() const noexcept { return static_cast<std::uint32_t>(value & 0xfffu); }
    [[nodiscard]] bool valid() const noexcept { return value != 0; }
    friend bool operator==(StableId a, StableId b) noexcept { return a.value == b.value; }
    friend bool operator<(StableId a, StableId b) noexcept { return a.value < b.value; }
};

// ---- the bake ------------------------------------------------------------------------------------------------------------------

// A modifier volume in world space: a convex footprint (x and z of each point) from `bottom` to `top`.
struct BakeVolume {
    std::vector<Vec3> footprint;
    float bottom = 0, top = 0;
    std::uint8_t area = 1;
};

// Triangles in world space and an area per triangle (kNullArea blocks without being walkable; empty: all kWalkableArea).
struct BakeTriangles {
    std::vector<Vec3> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint8_t> areas;
    std::vector<BakeVolume> volumes;  // marked after erosion, in order
    std::vector<Vec3> water;          // water surfaces, three vertices a triangle: the profile's max_water_depth rule reads them
};

struct TileKey {
    std::int32_t x = 0, z = 0;
    friend bool operator==(TileKey a, TileKey b) noexcept { return a.x == b.x && a.z == b.z; }
};

// One layer of one tile: the run-length coded TileCache layer (what a carve rebuilds from) and the Detour tile with its link pool.
struct BakedTile {
    std::int32_t x = 0, z = 0;
    std::uint32_t layer = 0;
    std::uint32_t polygons = 0;
    std::vector<std::uint8_t> layer_data;
    std::vector<std::uint8_t> mesh_data;
};

// A tile that could not be baked, and why.
struct MissingTile {
    TileKey tile;
    std::uint32_t profile = 0;
    std::string reason;
};

// The tiles whose grid squares the geometry's bounds touch, in (z, x) order.
[[nodiscard]] std::vector<TileKey> tiles_touched(const NavProfile& profile, const BakeTriangles& geometry);
// Bakes each tile's layers in (z, x, layer) order, numbered from `layer_base` (graph chunk g: (g + 1) x kLayersPerStack), alike for any
// `workers` (0: the job system's). With `missing` a tile that cannot be baked goes there, else the first refuses all. `stop` set: it ends, false.
[[nodiscard]] bool bake_tiles(const NavSettings& settings, std::uint32_t profile, const BakeTriangles& geometry, std::span<const TileKey> tiles, std::vector<BakedTile>& out,
                              std::string& error, std::uint32_t workers = 1, std::vector<MissingTile>* missing = nullptr, std::uint32_t layer_base = 0, const std::atomic<bool>* stop = nullptr);
enum class NavObstacleShape : std::uint8_t { Cylinder = 0, Box = 1 };
// An obstacle's footprint in world space: a cylinder (half.x its radius, half.y half its height) or a box turned by `yaw` degrees about +y.
struct Carve {
    NavObstacleShape shape = NavObstacleShape::Cylinder;
    Vec3 center{};
    Vec3 half{};
    float yaw = 0;
};
// The Detour tile of a coded layer, the bake's own last step; a carve runs it on the layer with the carves' cells made not walkable.
[[nodiscard]] bool build_mesh_tile(const NavProfile& profile, std::span<const std::uint8_t> layer_data, std::vector<std::uint8_t>& mesh_data, std::uint32_t& polygons, std::string& error,
                                   std::span<const Carve> carves = {});

// A tile set: the format of `nav/<scene>.jagenav` and of section 7 of a server chunk package (manual 47, "Formats").
struct TileSetProfile {
    NavProfile profile;
    std::vector<BakedTile> tiles;  // in (z, x, layer) order
};
struct TileSet {
    std::uint64_t settings_hash = 0;
    std::vector<TileSetProfile> profiles;
};
[[nodiscard]] std::vector<std::uint8_t> write_tile_set(const TileSet& set);
[[nodiscard]] bool read_tile_set(std::span<const std::uint8_t> bytes, TileSet& out, std::string& error);
[[nodiscard]] std::uint64_t tile_set_digest(const TileSet& set);  // xxh64 over the written bytes
// The tiles of a tile set in place: `bytes` 8-byte aligned and alive as long as the view; the mesh spans are what Mesh::add_tile takes.
struct TileView {
    std::int32_t x = 0, z = 0;
    std::uint32_t layer = 0;
    std::uint32_t polygons = 0;
    std::span<std::uint8_t> layer_data;
    std::span<std::uint8_t> mesh_data;
};
struct TileSetViewProfile {
    NavProfile profile;
    std::vector<TileView> tiles;
};
struct TileSetView {
    std::uint64_t settings_hash = 0;
    std::vector<TileSetViewProfile> profiles;
};
// The settings a tile set was baked with, for a tool that reads a file alone: its profiles, default areas and budgets.
[[nodiscard]] NavSettings settings_of(const TileSet& set);
[[nodiscard]] bool view_tile_set(std::span<std::uint8_t> bytes, TileSetView& out, std::string& error);

// ---- the mesh and its queries ----------------------------------------------------------------------------------------------------

enum class NavStatus : std::uint8_t { Pending = 0, Complete = 1, NoPath = 2, NoMesh = 3 };
enum class NavLinkKind : std::uint8_t { Jump = 0, Ladder = 1, Teleport = 2, Custom = 3 };
// Auto: navigation carries the agent over the link; Script: the game does and calls complete_link.
enum class NavLinkTraverse : std::uint8_t { Auto = 0, Script = 1 };

// A link of a path: the polygons and points it joins, the NavLink entity (none for a door link) and the corner the path enters it at;
// the corner after it is where the path leaves it.
struct NavPathLink {
    std::uint64_t from = 0;    // StableId of the polygon it leaves
    std::uint64_t to = 0;      // StableId of the polygon it reaches
    Vec3 start{};
    Vec3 end{};
    schema::EntityRef link{};
    std::uint32_t corner = 0;
    NavLinkKind kind = NavLinkKind::Custom;
    NavLinkTraverse traverse = NavLinkTraverse::Auto;
};

// A link in world space as a mesh takes it (manual 47, "Links"): a NavLink row through its entity's Transform, or a door link. Each end
// resolves to the nearest polygon within the profile's snap box, on the layers [first, last) of its stack when they are not 0, 0.
struct LinkDesc {
    Vec3 start{}, end{};
    float width = 0;            // metres across, perpendicular to start and end in xz
    float cost = -1;            // what taking it costs; below 0: the distance between its ends times its area's cost
    std::uint8_t area = kWalkableArea;
    NavLinkKind kind = NavLinkKind::Custom;
    NavLinkTraverse traverse = NavLinkTraverse::Auto;
    bool bidirectional = true;
    std::uint64_t stable = 0;   // the entity's ecs::StableId
    std::uint64_t entity = 0;   // 0 for a door link
    std::uint64_t ordinal = 0;  // a door link's portal and point
    std::uint32_t start_layers[2] = {0, 0};
    std::uint32_t end_layers[2] = {0, 0};
};

// What a query may use: the profile, the nearest-polygon box (zero: the profile's snap), the allowed areas (bit a for area a; 0: all) and
// the search's nodes (0: the settings').
struct NavQuery {
    std::uint32_t profile = 0;
    Vec3 extents{};
    std::uint64_t areas = 0;
    std::uint32_t max_nodes = 0;
};

struct NavHit {
    Vec3 point{};
    StableId polygon{};
};

struct PathResult {
    NavStatus status = NavStatus::NoMesh;
    bool partial = false;    // the goal was not reached: the path ends nearest to it
    bool truncated = false;  // more corners than the span holds
    std::uint32_t corners = 0;
    std::uint32_t polygons = 0;
    std::uint32_t links = 0;  // links the path takes
};

struct RayResult {
    bool hit = false;   // the ray left the mesh before its end
    float t = 1;        // fraction of the segment walked
    Vec3 point{};
    Vec3 normal{};      // the wall's normal at a hit
    StableId polygon{}; // the last polygon walked
};

// What a painter draws of a mesh: tile bounds, polygons in stable id order with their corners, and each edge's kind.
enum class NavEdge : std::uint8_t { Wall = 0, Inner = 1, Joined = 2, Open = 3 };  // Open: a tile border edge without a neighbour
struct OutlineTile {
    std::int32_t x = 0, z = 0;
    std::uint32_t layer = 0;
    Vec3 min{}, max{};
};
struct OutlinePolygon {
    StableId id{};
    std::uint8_t area = kWalkableArea;
    std::uint32_t first = 0, count = 0;  // its corners and edges: corners[first, first + count)
};
struct MeshOutline {
    std::vector<OutlineTile> tiles;        // in (z, x, layer) order
    std::vector<OutlinePolygon> polygons;  // in stable id order
    std::vector<Vec3> corners;
    std::vector<NavEdge> edges;            // edge k runs from corner k to the next corner of its polygon
};

struct MeshStats {
    std::uint32_t tiles = 0;
    std::uint32_t polygons = 0;
    std::uint64_t tile_bytes = 0;
    std::uint32_t full_link_pools = 0;
    std::uint32_t links = 0;  // active directed edges of the link table
};

// One profile's navigation mesh. Tiles enter and leave on one thread; queries run on any thread between such changes.
class Mesh {
public:
    [[nodiscard]] static std::unique_ptr<Mesh> create(const NavSettings& settings, std::uint32_t profile, std::uint32_t max_tiles, std::string& error);
    ~Mesh();
    Mesh(const Mesh&) = delete;
    Mesh& operator=(const Mesh&) = delete;

    // Uses the bytes in place (8-byte aligned, alive until removed); Detour writes the tile's links into them.
    [[nodiscard]] bool add_tile(std::span<std::uint8_t> mesh_data, std::string& error);
    [[nodiscard]] bool add_tile_copy(std::span<const std::uint8_t> mesh_data, std::string& error);
    bool remove_tile(std::int32_t x, std::int32_t z, std::uint32_t layer);
    [[nodiscard]] bool has_tile(std::int32_t x, std::int32_t z, std::uint32_t layer) const;
    [[nodiscard]] MeshStats stats() const;
    // xxh64 over the tiles in (z, x, layer) order: polygons, vertices, areas and link chains in stable ids.
    [[nodiscard]] std::uint64_t state_hash() const;
    [[nodiscard]] const NavProfile& profile() const noexcept JAGE_LIFETIMEBOUND;
    // The area costs and the node budget of `settings` for this mesh's profile: they change no tile. Between queries only.
    void set_costs(const NavSettings& settings);

    // The nearest polygon within the query's box: least squared distance, then least stable id.
    [[nodiscard]] bool sample(Vec3 point, const NavQuery& query, NavHit& out) const;
    // A path of corners from `from` to `to`: NoMesh when `from` has no polygon within the box; a goal without one gives a partial path.
    // The links it takes go into `links`, each with the corner it enters at.
    [[nodiscard]] PathResult find_path(Vec3 from, Vec3 to, const NavQuery& query, std::span<Vec3> corners, std::span<StableId> polygons = {}, std::span<NavPathLink> links = {}) const;
    // Walks the mesh's surface along the segment from the polygon under `from`.
    [[nodiscard]] bool raycast(Vec3 from, Vec3 to, const NavQuery& query, RayResult& out) const;
    // An area-weighted point over the resident polygons in stable order, numbers from the caller's generator; also on ground no walk reaches.
    [[nodiscard]] bool random_point(const NavQuery& query, core::Rng& rng, NavHit& out) const;
    // An area-weighted point within `radius` metres (xz) of `from`, on ground a walk from the polygon under `from` reaches without leaving
    // that circle, over portals and links: the polygons in stable order, numbers from the caller's generator. False without such ground.
    [[nodiscard]] bool random_reachable_point(Vec3 from, float radius, const NavQuery& query, core::Rng& rng, NavHit& out) const;

    // Corridors of stable ids, what agents walk (manual 47, "Agents").
    [[nodiscard]] bool resident(StableId polygon) const;
    // Whether a step leads from one polygon into the other.
    [[nodiscard]] bool adjacent(StableId from, StableId to) const;
    // Walks from `from` on `start` towards `to` along the surface, stops at walls and ends no further from `to` than `from` (manual 47): the
    // end and the polygons walked from `start`, at most visited.size(); false when `start` is not resident.
    [[nodiscard]] bool move_along(StableId start, Vec3 from, Vec3 to, const NavQuery& query, Vec3& end, std::span<std::uint64_t> visited, std::uint32_t& count) const;
    // The corners from `from` (on the corridor's first polygon) to `to` (on its last), at most corners.size(); 0 when a polygon is not resident.
    [[nodiscard]] std::uint32_t corridor_corners(Vec3 from, Vec3 to, std::span<const std::uint64_t> corridor, std::span<Vec3> corners) const;
    // The polygon's height under the point and the polygon's point nearest a point; false when the polygon is not resident.
    [[nodiscard]] bool height(StableId polygon, Vec3 point, float& y) const;
    [[nodiscard]] bool closest_point(StableId polygon, Vec3 point, Vec3& out) const;

    // The link table (manual 47, "Links"): a link whose ends resolve is one directed edge, two when bidirectional; `off_mesh` gets the
    // entities with an end over a resident tile but no polygon in reach. Between queries only; call it again after tiles changed.
    void set_links(std::span<const LinkDesc> links, std::vector<std::uint64_t>* off_mesh = nullptr);
    // Every resident tile and its ground polygons as the editor's view draws them (manual 47, "Editor").
    void outline(MeshOutline& out) const;
    [[nodiscard]] std::uint64_t revision() const noexcept;  // another number after every tile that enters or leaves, unique in the process

    struct Impl;

private:
    explicit Mesh(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- the navigation world of an ecs::World ---------------------------------------------------------------------------------------

struct WorldStats {
    std::uint32_t profiles = 0, tiles = 0, polygons = 0, full_link_pools = 0, links = 0;
    std::uint64_t tile_bytes = 0, searches = 0;
    std::uint64_t refused_steps = 0;  // steps a query answered beyond an agent's speed, each one a Warning; the agent stood instead
};

// A whole tile set as the world's meshes (copied): a scene's `nav/<scene>.jagenav`, a test's bake.
[[nodiscard]] bool load_tile_set(ecs::World& world, const TileSet& set, std::string& error);
[[nodiscard]] bool has_mesh(const ecs::World& world);
[[nodiscard]] const Mesh* mesh(const ecs::World& world JAGE_LIFETIMEBOUND, std::uint32_t profile);
// The queries on the world's mesh of the query's profile: NoMesh (false) without one, warned once, and with one Error while tiles change.
[[nodiscard]] bool sample(ecs::World& world, Vec3 point, const NavQuery& query, NavHit& out);
[[nodiscard]] PathResult find_path(ecs::World& world, Vec3 from, Vec3 to, const NavQuery& query, std::span<Vec3> corners, std::span<StableId> polygons = {},
                                   std::span<NavPathLink> links = {});
[[nodiscard]] bool raycast(ecs::World& world, Vec3 from, Vec3 to, const NavQuery& query, RayResult& out);
[[nodiscard]] bool random_point(ecs::World& world, const NavQuery& query, core::Rng& rng, NavHit& out);
[[nodiscard]] bool random_reachable_point(ecs::World& world, Vec3 from, float radius, const NavQuery& query, core::Rng& rng, NavHit& out);
[[nodiscard]] WorldStats stats(const ecs::World& world);
// Over every profile's mesh state hash in profile order.
[[nodiscard]] std::uint64_t state_hash(const ecs::World& world);

// ---- path requests as rows ---------------------------------------------------------------------------------------------------------

inline constexpr std::uint32_t kMaxPathCorners = 256;
inline constexpr std::uint64_t kCurrentTick = ~0ull;  // a request's tick: the step nav.requests serves next  // corners a NavPath row keeps; more set `truncated`

// A path request and its answer on its entity: nav.requests serves NavSettings::paths_per_tick rows a tick in (tick, StableId, entity)
// order and writes the status, the bits, the corners and the stable polygon ids. The answer stays until the next request.
struct NavPath {
    Vec3 from{};
    Vec3 to{};
    NavQuery query{};
    std::uint64_t tick = 0;  // the tick of the request
    NavStatus status = NavStatus::NoMesh;  // a row nothing was asked through yet is no request
    bool partial = false;
    bool truncated = false;
    schema::Buffer<Vec3, 8> corners;
    schema::Buffer<std::uint64_t, 8> polygons;  // StableId values of the path's polygons
    schema::Buffer<NavPathLink, 2> links;        // the links the path takes, in order
};

// Recorded for each row nav.requests served, in the order it served them, and polled through path_events.
struct NavPathReady {
    schema::EntityRef entity{};
    NavStatus status = NavStatus::NoMesh;
    bool partial = false;
    bool truncated = false;
    std::uint32_t corners = 0;
};

// The entity's NavPath as a pending request of `tick` (kCurrentTick: the step nav.requests serves next), replacing a pending one; adds the row when the entity has none (not from a chunk
// call). False for an entity that is not alive.
bool request_path(ecs::World& world, ecs::Entity entity, Vec3 from, Vec3 to, const NavQuery& query, std::uint64_t tick);
// Copies a served row's corners (and polygon ids and links) into the spans: false while it is Pending or without a row; `truncated` when
// the row holds more corners than `corners` or the row itself was cut.
[[nodiscard]] bool take_path(const ecs::World& world, ecs::Entity entity, std::span<Vec3> corners, PathResult& out, std::span<StableId> polygons = {},
                             std::span<NavPathLink> links = {});
// The NavPathReady events of the last run of nav.requests, in the order it served the rows.
[[nodiscard]] std::vector<NavPathReady> path_events(const ecs::World& world);
// The rows the last run of nav.requests left Pending.
[[nodiscard]] std::uint32_t queued_requests(const ecs::World& world);

// ---- obstacles and run-time bakes --------------------------------------------------------------------------------------------------

// An obstacle carved into the tiles under it (manual 47, "Obstacles"): nav.tiles carves, in (StableId, entity) order and up to
// NavSettings::carves_per_tick a tick, each one that appeared, went or moved more than move_threshold from its carved pose.
struct NavObstacle {
    NavObstacleShape shape = NavObstacleShape::Cylinder;
    Vec3 center{};                 // offset from the entity's origin in its space
    Vec3 size{1, 2, 1};            // Box: the full extents; Cylinder: x the diameter, y the height
    float move_threshold = 0.1f;   // metres a footprint's point moves before it is carved again
    bool carved = false;           // written by navigation, as the fields below
    bool refused = false;          // a tile under it could not hold this carve; tried again when it moves
    Vec3 carved_center{};
    Vec3 carved_half{};
    float carved_yaw = 0;
};

// Run-time tiles from the world's static colliders, modifiers and Water at its NavSettings row, replacing its meshes (a snapshot holds
// them); false with the reason: tiles that ride a residency, nothing to bake, a profile that does not validate.
[[nodiscard]] bool bake_world(ecs::World& world, std::string& error);
// The tiles bake_world installs, without installing them, and those that cannot be baked: the editor's bake of a scene (manual 47, "Editor").
[[nodiscard]] bool bake_world_tiles(ecs::World& world, TileSet& out, std::vector<MissingTile>& missing, std::string& error);
// The same in two parts: what the bake reads of a world, then the bake, which needs the world no more and runs on any thread.
struct WorldGeometry {
    NavSettings settings;
    std::vector<BakeTriangles> profiles;
};
[[nodiscard]] bool read_world_geometry(ecs::World& world, WorldGeometry& out, std::string& error);
[[nodiscard]] bool bake_world_tiles(const WorldGeometry& geometry, TileSet& out, std::vector<MissingTile>& missing, std::string& error, const std::atomic<bool>* stop = nullptr);

// ---- links -------------------------------------------------------------------------------------------------------------------------

// A link the search may take between two points of the mesh (manual 47, "Links"): a row of the link table, never a Detour connection.
// Its ends are in the entity's space (world space without a Transform) and resolve again whenever the tiles under them change.
struct NavLink {
    Vec3 start{};
    Vec3 end{0, 0, 2};
    float width = 0;                  // metres across, perpendicular to start and end in xz; 0: a point at each end
    float cost = -1;                  // below 0: the distance between its ends times its area's cost
    bool bidirectional = true;
    std::uint32_t area = kWalkableArea;
    NavLinkKind kind = NavLinkKind::Jump;
    bool enabled = true;
    NavLinkTraverse traverse = NavLinkTraverse::Auto;
};

// Recorded when an agent enters a link and when it leaves one, polled through links_entered and links_left.
struct NavLinkEntered {
    schema::EntityRef entity{};
    schema::EntityRef link{};  // none for a door link
    NavLinkKind kind = NavLinkKind::Custom;
    NavLinkTraverse traverse = NavLinkTraverse::Auto;
    Vec3 start{};
    Vec3 end{};
};
struct NavLinkLeft {
    schema::EntityRef entity{};
    schema::EntityRef link{};
    NavLinkKind kind = NavLinkKind::Custom;
    Vec3 end{};
};

// The events of the last tick's nav.follow and nav.move in (StableId, entity) order.
[[nodiscard]] std::vector<NavLinkEntered> links_entered(const ecs::World& world);
[[nodiscard]] std::vector<NavLinkLeft> links_left(const ecs::World& world);
// Ends the Script traversal of the agent's link: it lands at the link's end in the next nav.move, which records NavLinkLeft; false when
// the agent is not on a Script link.
bool complete_link(ecs::World& world, ecs::Entity entity);

// ---- agents ------------------------------------------------------------------------------------------------------------------------

// Transform: navigation moves the entity along the mesh; Velocity: navigation writes desired_velocity and the game's motor moves the body.
enum class NavDrive : std::uint8_t { Transform = 0, Velocity = 1 };
enum class NavAgentState : std::uint8_t { Idle = 0, Waiting = 1, Moving = 2, Arrived = 3, NoPath = 4, OffMesh = 5, OnLink = 6 };


// A follower's slot relative to its leader's position and rotation.
struct NavFormation {
    schema::EntityRef leader{};
    Vec3 offset{};
};

// An agent that walks to its destination: its own NavPath row asks for the path, nav.follow keeps a corridor of stable polygon ids and
// pulls its corners each tick, nav.steer avoids the other agents, nav.move moves it (manual 47, "Agents"). Fields after `destination` are written by navigation.
struct NavAgent {
    std::uint32_t profile = 0;
    std::uint64_t areas = 0;
    float speed = 3.5f;              // metres per second
    float acceleration = 8;          // metres per second squared
    float angular_speed = 360;       // degrees per second of turn
    float stopping_distance = 0;     // metres short of the destination it stops
    float repath_distance = 0.5f;    // metres the destination moves before a new path is asked for
    bool auto_brake = true;
    bool rotate = true;
    bool avoidance = true;           // steers round the other agents
    std::uint8_t priority = 50;      // a lower number yields nothing to a higher one
    float time_horizon = 2;          // seconds ahead it avoids
    NavDrive drive = NavDrive::Transform;
    bool hold = false;               // the game holds it (a root, a stun, a swing): it stands, keeps its path and never counts as stuck
    bool has_destination = false;
    Vec3 destination{};
    NavAgentState state = NavAgentState::Idle;
    bool partial = false;            // the path ends short of the destination
    bool replan = false;             // a tile under the corridor changed or the path ended partial and tiles arrived
    bool waiting = false;            // a request of path_tick is pending
    std::uint64_t path_tick = 0;
    Vec3 path_goal{};
    Vec3 mesh_position{};            // the agent's point on the mesh, kept while it has a destination
    std::uint64_t polygon = 0;       // the StableId of the polygon under it
    Vec3 corner{};                   // the next corner
    float remaining = 0;             // metres in xz along every corner to the path's end
    Vec3 preferred_velocity{};       // towards the next corner, braked
    Vec3 desired_velocity{};         // after steering: what the agent moves with, or what a Velocity drive's motor applies
    Vec3 velocity{};                 // the last step's motion over its time
    float yaw = 0;                   // degrees about +y from +z towards +x
    schema::Buffer<std::uint64_t, 16> corridor;  // StableIds from the polygon under it to the path's end
    double stuck_time = 0;           // seconds it has gained less than a quarter of the way it wants to go
    bool passing = false;            // held back for a second: it goes through the agents that stand until it is clear of them
    schema::Buffer<NavPathLink, 2> links;        // the links ahead on the corridor, the one it is on first
    double link_time = 0;            // seconds on the link it is on
    bool link_done = false;          // complete_link ended its Script traversal
};

// Gives the entity a destination: adds NavAgent and NavPath when it has none (not from a chunk call); false for an
// entity not alive or without authority here and for a point that is not finite.
bool set_destination(ecs::World& world, ecs::Entity entity, Vec3 point);
// Puts the agent on the nearest polygon within its profile's snap box of `point` at once, forgets its corridor and keeps its destination;
// false without such a polygon, without NavAgent or authority, and for a point that is not finite.
bool warp(ecs::World& world, ecs::Entity entity, Vec3 point);
// Clears the destination and the corridor and stops the agent where it stands; false without NavAgent or authority.
bool stop(ecs::World& world, ecs::Entity entity);

// Whether this world simulates `entity`: replication answers false for a ghost in a client world, so a shared prefab is not simulated
// twice. Null: every entity. nav.follow, nav.steer and nav.move skip an entity without authority.
using AuthorityFn = bool (*)(const ecs::World& world, ecs::Entity entity);
void set_authority(AuthorityFn fn) noexcept;
[[nodiscard]] bool has_authority(const ecs::World& world, ecs::Entity entity) noexcept;

}  // namespace jage::navigation

JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavProfile, "NavProfile");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavArea, "NavArea");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavSettings, "NavSettings");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavModifier, "NavModifier");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavModifierVolume, "NavModifierVolume");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavQuery, "NavQuery");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavPath, "NavPath");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavPathReady, "NavPathReady");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavFormation, "NavFormation");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavAgent, "NavAgent");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavObstacle, "NavObstacle");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavPathLink, "NavPathLink");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavLink, "NavLink");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavLinkEntered, "NavLinkEntered");
JAGE_SCHEMA_TRAITS_NAMED(jage::navigation::NavLinkLeft, "NavLinkLeft");

JAGE_FP_STRICT_END
