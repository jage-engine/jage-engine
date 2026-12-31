// The navigation settings, their schema and the helpers every bake and query reads them through (manual 47).
#include <cmath>
#include <cstring>

#include "recast.hpp"
#include "jage/core/hash.hpp"
#include "jage/scene/components.hpp"

// the schema macros specialise jage::schema traits, so they live at global scope on aliases
using NavProfile = jage::navigation::NavProfile;
using NavArea = jage::navigation::NavArea;
using NavSettings = jage::navigation::NavSettings;
using NavModifier = jage::navigation::NavModifier;
using NavModifierVolume = jage::navigation::NavModifierVolume;
using NavVolumeShape = jage::navigation::NavVolumeShape;

JAGE_ENUM(NavVolumeShape, {"Box", 0}, {"Prism", 1});

JAGE_STRUCT_IMPL(NavProfile, 1) {
    JAGE_FIELD(name).doc("the profile's name, which queries and agents may show");
    JAGE_FIELD(height).range(0.1, 100).doc("metres an agent needs above the ground");
    JAGE_FIELD(radius).range(0.05, 50).doc("metres of agent radius: the mesh keeps this far from walls");
    JAGE_FIELD(climb).range(0, 50).doc("metres of step an agent walks up");
    JAGE_FIELD(slope).range(0, 89).doc("degrees of the steepest walkable ground");
    JAGE_FIELD(cell).range(0.02, 10).doc("metres of voxel edge");
    JAGE_FIELD(cell_height).range(0.01, 10).doc("metres of voxel height");
    JAGE_FIELD(tile).range(1, 4096).doc("metres of tile edge on the world grid; divides the world's cell size, at most 255 voxels with both borders");
    JAGE_FIELD(snap).range(0.01, 1000).doc("half extents in metres of the box the nearest polygon is searched in");
    JAGE_FIELD(max_water_depth).range(0, 1000).doc("metres: ground deeper than this under a water surface gets no polygon; 0 switches the rule off");
    JAGE_FIELD(layers).doc("the collider layers the bake reads");
    JAGE_FIELD(edge_error).range(0.1, 100).doc("voxels a polygon border may stray from the walkable region's border");
}
JAGE_STRUCT_IMPL(NavArea, 1) {
    JAGE_FIELD(id).range(1, 63).doc("the area's number: 63 is the default walkable area, 1 to 62 are named areas");
    JAGE_FIELD(name).doc("the area's name");
    JAGE_FIELD(cost).range(0.001, 1000000).doc("cost per metre for each profile");
}
JAGE_COMPONENT_IMPL(NavSettings, 1) {
    JAGE_FIELD(profiles).doc("agent profiles, up to 8; none: one profile of the defaults (2 m high, radius 0.4 m, climb 0.9 m, 45 degrees, 0.25 m voxels, 32 m tiles)");
    JAGE_FIELD(areas).doc("named areas and their cost per profile; an area not listed costs 1");
    JAGE_FIELD(paths_per_tick).range(1, 65536).doc("path requests served each tick, in request order");
    JAGE_FIELD(max_nodes).range(16, 65535).doc("polygons a search may open before it returns its partial path");
    JAGE_FIELD(carves_per_tick).range(0, 1024).doc("obstacles carved each tick, in stable order");
}

JAGE_COMPONENT_IMPL(NavModifier, 2) {
    b.bake_input();
    b.doc("a bake input: the entity's colliders get an area, stay out of the navigation bake or are a water surface (manual 47)");
    JAGE_FIELD(area).range(0, 63).doc("the area of the walkable ground on these colliders: 0 none, 63 the default, 1 to 62 named areas");
    JAGE_FIELD(ignore).doc("the colliders are left out of the bake: neither ground nor obstacle");
    JAGE_FIELD(water).doc("the colliders are a water surface, triggers and every layer included: neither ground nor obstacle, and max_water_depth is measured from them");
}
JAGE_MIGRATION(NavModifier, 1)(jage::core::json::Value&) {}
JAGE_COMPONENT_IMPL(NavModifierVolume, 1) {
    b.bake_input();
    b.doc("a bake input: the walkable ground inside the volume gets an area (manual 47)");
    JAGE_FIELD(shape).doc("Box: size about the entity; Prism: the points from the entity's origin height up");
    JAGE_FIELD(size).range(0.01, 100000).doc("Box: the full extent in the entity's space");
    JAGE_FIELD(points).doc("Prism: up to 8 points of a convex footprint in the entity's xz plane");
    JAGE_FIELD(height).range(0.01, 100000).doc("Prism: metres up from the entity's origin");
    JAGE_FIELD(area).range(0, 63).doc("the area inside: 0 removes the ground, 63 the default, 1 to 62 named areas");
}

namespace jage::navigation {

void link_navigation_components() noexcept { scene::link_builtin_components(); }

namespace {

constexpr std::uint32_t kBakeVersion = 1;

template <typename T> std::uint64_t mix(std::uint64_t h, const T& v) noexcept { return core::xxh64(&v, sizeof v, h); }

bool finite_positive(float v) { return std::isfinite(v) && v > 0; }

}  // namespace

std::uint32_t profile_count(const NavSettings& settings) noexcept { return settings.profiles.size() == 0 ? 1u : static_cast<std::uint32_t>(settings.profiles.size()); }

NavProfile profile_of(const NavSettings& settings, std::uint32_t profile) noexcept {
    if (profile < settings.profiles.size()) return settings.profiles.data()[profile];
    return NavProfile{};
}

float area_cost(const NavSettings& settings, std::uint32_t profile, std::uint32_t area) noexcept {
    if (profile >= kMaxProfiles) return 1;
    for (std::size_t i = 0; i < settings.areas.size(); ++i)
        if (settings.areas.data()[i].id == area) return settings.areas.data()[i].cost[profile];
    return 1;
}

std::uint64_t settings_hash(const NavSettings& settings) noexcept {
    std::uint64_t h = core::fnv1a64("jage-nav-settings");
    h = mix(h, kBakeVersion);
    h = core::xxh64(JAGE_RECAST_VERSION_STRING, std::strlen(JAGE_RECAST_VERSION_STRING), h);
    const std::uint32_t n = profile_count(settings);
    h = mix(h, n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const NavProfile p = profile_of(settings, i);
        const float f[] = {p.height, p.radius, p.climb, p.slope, p.cell, p.cell_height, p.tile, p.snap.x, p.snap.y, p.snap.z, p.max_water_depth, p.edge_error};
        h = core::xxh64(f, sizeof f, h);
        h = mix(h, p.layers);
    }
    return h;
}

bool validate(const NavSettings& settings, double cell_size, std::string& error) {
    if (settings.profiles.size() > kMaxProfiles) { error = "more than 8 navigation profiles"; return false; }
    for (std::uint32_t i = 0; i < profile_count(settings); ++i) {
        const NavProfile p = profile_of(settings, i);
        const std::string name = "profile " + std::to_string(i);
        for (const float v : {p.height, p.radius, p.cell, p.cell_height, p.tile, p.snap.x, p.snap.y, p.snap.z, p.edge_error})
            if (!finite_positive(v)) { error = name + ": a size is not a finite positive number"; return false; }
        if (!std::isfinite(p.climb) || p.climb < 0 || !std::isfinite(p.slope) || p.slope < 0 || p.slope >= 90 || !std::isfinite(p.max_water_depth) || p.max_water_depth < 0) {
            error = name + ": climb, slope or max_water_depth is out of range";
            return false;
        }
        const double cells = static_cast<double>(p.tile) / static_cast<double>(p.cell);
        const double rounded = std::floor(cells + 0.5);
        if (rounded < 1) { error = name + ": the tile edge must span at least one voxel"; return false; }
        if (std::fabs(cells - rounded) > 1e-6) { error = name + ": the tile of " + std::to_string(p.tile) + " m is not a whole number of " + std::to_string(p.cell) + " m voxels"; return false; }
        // Bound both terms before adding the two borders in integer voxels.
        if (rounded > kMaxTileCells || static_cast<double>(p.radius) / static_cast<double>(p.cell) > kMaxTileCells) {
            error = name + ": the tile with both borders is more than 255 voxels";
            return false;
        }
        if (!(p.snap.x / p.tile < 0x1p31f && p.snap.z / p.tile < 0x1p31f)) {
            error = name + ": the snap box exceeds Detour's signed tile coordinates";
            return false;
        }
        const detail::Voxels vx = detail::voxels_of(p);
        if (vx.size > static_cast<int>(kMaxTileCells)) {
            error = name + ": a tile of " + std::to_string(vx.tile) + " voxels and two borders of " + std::to_string(vx.border) + " is " + std::to_string(vx.size) + " voxels, more than 255";
            return false;
        }
        if (vx.height < 3 || vx.height > 255 || vx.climb > 255) { error = name + ": height or climb does not fit the voxel height"; return false; }
        if (cell_size > 0) {
            const double per = cell_size / static_cast<double>(p.tile);
            if (std::fabs(per - std::floor(per + 0.5)) > 1e-9 || per < 1) { error = name + ": the tile of " + std::to_string(p.tile) + " m does not divide the world's cell of " + std::to_string(cell_size) + " m"; return false; }
        }
    }
    for (std::size_t i = 0; i < settings.areas.size(); ++i) {
        const NavArea& a = settings.areas.data()[i];
        if (a.id < 1 || a.id > 63) { error = "area " + std::to_string(a.id) + " is not 1 to 63"; return false; }
        for (const float c : a.cost)
            if (!finite_positive(c)) { error = "area " + std::to_string(a.id) + ": a cost is not a finite positive number"; return false; }
    }
    return true;
}

const char* recast_version() noexcept { return JAGE_RECAST_VERSION_STRING; }

}  // namespace jage::navigation
