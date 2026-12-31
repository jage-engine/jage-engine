// The mesh's state shared by its tile bookkeeping and its queries (manual 47, "The mesh and the order of arrival").
#pragma once
#include <map>
#include <tuple>

#include "recast.hpp"

namespace jage::navigation {

struct Mesh::Impl {
    struct Tile {
        std::vector<std::uint64_t> copy;  // the bytes when the mesh owns them
        std::uint8_t* data = nullptr;
        std::size_t size = 0;
        dtTileRef ref = 0;
        double area = 0;  // the xz area of its walkable polygons
    };
    using Key = std::tuple<std::int32_t, std::int32_t, std::uint32_t>;  // z, x, layer
    // One directed edge of the link table: its polygons, its ends on them, half its width across, what it costs.
    struct Link {
        std::uint64_t from = 0, to = 0;
        float a[3] = {0, 0, 0}, b[3] = {0, 0, 0}, axis[3] = {0, 0, 0};
        float cost = -1;    // as authored: below 0 the length times its area's cost
        float length = 0;   // from a to b
        float edge = 0;     // what the search pays at the current area costs
        std::uint64_t stable = 0, entity = 0, ordinal = 0;
        std::uint8_t area = kWalkableArea;
        NavLinkKind kind = NavLinkKind::Custom;
        NavLinkTraverse traverse = NavLinkTraverse::Auto;
    };

    NavProfile profile;
    float costs[64] = {};
    float min_cost = 1;
    std::uint32_t max_nodes = 2048;
    std::uint32_t index = 0;  // the profile's number in the settings
    std::uint64_t revision = 0;
    std::uint64_t serial = 0;  // tells the per-thread query scratch which mesh it was made for
    dtNavMesh* nav = nullptr;
    std::map<Key, Tile> tiles;  // in (z, x, layer) order
    std::vector<Link> links;    // by (from, to, edge, stable, entity, ordinal)
    std::vector<std::uint32_t> shortcuts;  // links cheaper than walking the distance between their ends

    ~Impl();
    void set_costs(const NavSettings& settings);
    // The links' edge costs at the current area costs, their order and the shortcuts among them.
    void update_links();
    [[nodiscard]] StableId stable(dtPolyRef ref) const;
    [[nodiscard]] dtPolyRef ref_of(StableId id) const;  // 0 when its tile is not resident
    [[nodiscard]] float cost_of(std::uint32_t area) const noexcept { return costs[area & 63u]; }
};

namespace detail {

// What a query may walk: allowed areas, never area 0, and the poly flag the bake sets on walkable polygons.
class AreaFilter final : public dtQueryFilter {
public:
    AreaFilter(const Mesh::Impl& mesh, std::uint64_t areas);
    bool passFilter(const dtPolyRef ref, const dtMeshTile* tile, const dtPoly* poly) const override;
    [[nodiscard]] bool allows(std::uint32_t area) const noexcept { return area != 0 && (mask_ == 0 || ((mask_ >> area) & 1u) != 0); }

private:
    std::uint64_t mask_;
};

// A shortcut as the search's bound sees it: its ends and what taking it costs.
struct Shortcut {
    float a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    float edge = 0;
};
// The least each shortcut's exit can cost to `goal`: the straight distance times `cmin`, or less through other shortcuts, by Dijkstra over
// their ends alone (ties to the lower index).
void shortcut_bounds(std::span<const Shortcut> links, const float* goal, float cmin, std::vector<float>& bounds, std::vector<std::uint8_t>& done);

// The two ends of the portal a link crosses, as Detour's own getPortalPoints finds them.
void portal_points(const dtMeshTile* tile, const dtPoly* poly, const dtLink& link, float* left, float* right) noexcept;

}  // namespace detail
}  // namespace jage::navigation
