#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The navigation bake of a world's units (manual 47, "Per chunk on streaming"): jage_navigation_assets, left out of the server profile.
namespace jage::navigation {

void link_navigation_assets() noexcept;
// The first-layer grid units whose cell or content reaches `unit`'s cell grown by `border` metres; a graph chunk reads itself alone.
[[nodiscard]] std::vector<std::uint32_t> reading_units(const streaming::BakeWorld& world, std::uint32_t unit, double border);
// A unit's colliders (statics, terrain, entity rows with a static collider) with their NavModifier areas, its water surfaces and volumes.
[[nodiscard]] bool gather_unit(const streaming::BakeUnit& unit, const NavProfile& profile, BakeTriangles& out, std::string& error);
// An expanded document's entity rows with a static collider (no trigger, a layer the profile reads, no moving body), its water surfaces
// and modifier volumes; rows whose stable id is in `statics` are the block's. The always-loaded set is the world document read this way.
void gather_document(const scene::Document& expanded, const std::set<std::uint64_t>& statics, const NavProfile& profile, BakeTriangles& out);
// The derivation key of a unit's tiles: the bake and Recast versions, the physics format, the settings, the grid, the world document,
// the prefabs and the folder digests of every unit it reads.
[[nodiscard]] core::Sha256 tile_key(const streaming::BakeWorld& world, std::uint32_t unit);
// The tiles of a unit at the world's NavSettings; `present` false (and no tiles) when the world document has none. A tile that cannot be
// baked is left out and listed in `missing`.
[[nodiscard]] bool bake_unit_tiles(const streaming::BakeWorld& world, std::uint32_t unit, TileSet& out, bool& present, std::vector<MissingTile>& missing, std::string& error);

// The rules both bakes' derivation keys start with; a change that gives other tiles names another number.
inline constexpr std::string_view kBakeRules = "jage-nav-tiles 10";
// The tiles of a scene outside a world as a tile set's bytes, at its NavSettings singleton (`present` false without one), from its expanded
// document: CSG built, transforms composed, collider meshes bound, through the derivation cache, keyed by what the bake reads of the scene alone. False soon after `stop` is set.
[[nodiscard]] bool bake_scene_tiles(const scene::Project& project, const scene::Document& expanded, std::vector<std::uint8_t>& bytes, bool& present, std::vector<MissingTile>& missing, std::string& error,
                                    const std::atomic<bool>* stop = nullptr);

}  // namespace jage::navigation

JAGE_FP_STRICT_END
