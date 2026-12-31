// The navigation world of an ecs::World, shared by the queries in a world, the residency listener and the systems (manual 47).
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <tuple>
#include <vector>

#include "jage/navigation/navigation.hpp"
#include "jage/scene/origin.hpp"

namespace jage::streaming {
class WorldIndex;
}  // namespace jage::streaming

namespace jage::navigation::detail {

struct UnitTile {
    std::uint32_t profile = 0;
    std::int32_t x = 0, z = 0;
    std::uint32_t layer = 0;
};

// Where a resident tile came from: its coded layer (what a carve rebuilds from) and its baked bytes.
struct TileSource {
    std::span<std::uint8_t> layer;
    std::span<std::uint8_t> mesh;
    bool in_place = false;  // the bytes are a package's, alive while its chunk is resident: added again in place
    bool carved = false;    // the mesh holds a rebuilt copy
};
using SourceKey = std::tuple<std::uint32_t, std::int32_t, std::int32_t, std::uint32_t>;  // profile, z, x, layer

// A carved obstacle as the meshes hold it, derived from its row (rebuilt from the rows after a restore).
struct CarvedObstacle {
    Carve carve;
};

struct SceneTiles;  // scene_tiles.cpp
struct NavWorld {
    NavSettings settings;
    std::uint64_t settings_hash = 0;
    std::uint64_t costs_key = ~0ull;  // the area costs and node budget the meshes hold
    std::vector<std::unique_ptr<Mesh>> meshes;  // per profile
    std::map<std::uint32_t, std::vector<UnitTile>> unit_tiles;  // the tiles each resident unit brought
    const void* residency = nullptr;  // the residency whose package bytes those tiles live in
    std::atomic<bool> changing{false};  // a tile entering, leaving or being carved: queries, which run on any thread, are refused
    std::atomic<bool> warned_no_mesh{false};
    std::uint64_t searches = 0;
    std::uint64_t refused_steps = 0;  // steps a query answered beyond an agent's speed (manual 47, "Agents")
    std::vector<NavPathReady> ready;  // the events of the last run of nav.requests
    std::uint32_t queued = 0;
    std::uint64_t next_tick = 0;  // the step nav.requests runs next: a request of kCurrentTick takes it
    std::map<SourceKey, TileSource> sources;            // every resident tile
    std::map<std::uint64_t, CarvedObstacle> carved;     // by entity id
    TileSet loaded;                                     // the tile set of load_tile_set or of a run-time bake
    std::uint32_t scene = 0;                            // the scene whose tiles `loaded` holds, while of_scene
    bool of_scene = false;
    std::shared_ptr<SceneTiles> ahead;                  // what a job read for the scene that enters next
    bool runtime = false;                               // `loaded` came from bake_world: the snapshot section holds it
    const streaming::WorldIndex* index = nullptr;       // the residency's index: its doors join the resident chunks
    std::uint64_t links_key = 0;                        // the NavLink rows the link tables were resolved from
    bool links_valid = false;
    std::unique_ptr<ecs::Query> link_rows;              // the NavLink rows, and what refresh_links makes of them
    std::vector<LinkDesc> link_descs;
    std::set<std::uint64_t> warned_links;               // entities with an end off the mesh, each named once until it resolves
    std::vector<NavLinkEntered> entered;                // the events of the last tick
    std::vector<NavLinkLeft> left;
};

[[nodiscard]] NavWorld* find_world(const ecs::World& world);
[[nodiscard]] NavWorld& world_of(ecs::World& world);
// The world's NavSettings row (the lowest entity id of several; none: the defaults) gives every mesh its area costs and node budget.
void apply_world_settings(ecs::World& world);
void apply_world_settings(NavWorld& w, ecs::Query& rows);  // a system's own query of the NavSettings rows
[[nodiscard]] bool install(NavWorld& w, const NavSettings& settings, std::span<const std::uint32_t> max_tiles, std::string& error);
// Converts between Transform local space and the navmesh authored GridFrame (identity without a moved SceneOrigin).
struct MeshFrame {
    bool shifted = false;
    bool rotated = false;
    scene::OriginMap to_mesh{};
    scene::OriginMap to_local{};
    [[nodiscard]] Vec3 to_mesh_point(Vec3 p) const noexcept { return shifted ? to_mesh.point(p) : p; }
    [[nodiscard]] Vec3 to_local_point(Vec3 p) const noexcept { return shifted ? to_local.point(p) : p; }
    [[nodiscard]] Vec3 to_mesh_direction(Vec3 d) const noexcept { return rotated ? to_mesh.direction(d) : d; }
    [[nodiscard]] Vec3 to_local_direction(Vec3 d) const noexcept { return rotated ? to_local.direction(d) : d; }
};
[[nodiscard]] MeshFrame mesh_frame(const ecs::World& world) noexcept;
[[nodiscard]] const Mesh* query_mesh(ecs::World& world, std::uint32_t profile);
// Agents whose polygon or corridor lies on a tile that left forget them and ask again; with `arrived` a partial or failed path asks again.
void tiles_changed(ecs::World& world, std::uint32_t profile, std::span<const UnitTile> left, bool arrived);
// Every agent forgets its polygon and corridor: the meshes were made anew.
void meshes_replaced(ecs::World& world);
// Rebuilds the tiles of `keys` (sorted here) from their layers with every carve reaching them, on jobs, and swaps them in; with `notify`
// agents crossing them ask again. A tile that cannot hold its carves refuses the `fresh` ones, else all: one Error, their rows say it.
void carve_tiles(ecs::World& world, NavWorld& w, std::vector<SourceKey>& keys, std::span<const std::uint64_t> fresh, bool notify);
// The keys of the resident tiles a carve reaches, grown by each profile's radius.
void tiles_of(const NavWorld& w, const Carve& carve, std::vector<SourceKey>& out);
// A whole tile set as the world's meshes (they run on copies; its tiles are the sources and the snapshot's clean bytes), `runtime` when bake_world made it.
[[nodiscard]] bool install_set(ecs::World& world, TileSet set, bool runtime, std::string& error, bool notify = true);
// Every carved tile goes back to its source, then the rows' carved fields carve again (a restore, new meshes).
void recarve_from_rows(ecs::World& world, bool notify = true);
// Every mesh's link table from the NavLink rows and the door links of the resident chunks: again when a row changed, always with `force`
// (tiles entered, left or were carved).
void refresh_links(ecs::World& world, NavWorld& w, bool force);
// The door links of the index's doors whose two chunks are resident, one each agent diameter along the aperture's floor edge.
void door_links(const NavWorld& w, const NavProfile& profile, std::vector<LinkDesc>& out);

}  // namespace jage::navigation::detail
