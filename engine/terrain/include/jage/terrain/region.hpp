#pragma once
#include "jage/terrain/edit.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Rectangles of global samples as heightmaps and stamps (manual 42, "Region heightmaps and stamps").
namespace jage::terrain {

struct Region {
    std::uint32_t x = 0, z = 0, width = 0, depth = 0;
};
// Layers of a rectangle of global quads, by rows.
struct QuadPatch {
    std::uint32_t x = 0, z = 0, width = 0, depth = 0;
    std::vector<QuadLayers> quads;
};
struct Heightmap {
    Region region;
    double base = 0, quantum = 1;
    std::vector<std::uint16_t> codes;
};
struct StampTransform {
    std::uint32_t x = 0, z = 0, rotation = 0;
    double scale = 1;
    StampBlend blend = StampBlend::Replace;
    float strength = 1;
};

[[nodiscard]] bool check_region_size(const Region& region, std::string& error);
[[nodiscard]] bool check_region(const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const Region& region, std::string& error);
[[nodiscard]] bool read_region(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                               const Region& region, Stamp& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
[[nodiscard]] bool prepare_patch(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                 const Stamp& patch, StampBlend blend, float strength, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// `out` names the rectangle; quads of a chunk without paint hold layer 0.
[[nodiscard]] bool read_quads(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, QuadPatch& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
// Joins `edit`, which may hold heights already: the paint and blend of every quad that differs from the files.
[[nodiscard]] bool add_quads(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const QuadPatch& patch, StrokeEdit& edit, std::string& error, const platform::ResolvedRoot* root = nullptr);
// Both formats carry <path>.json with the global sample rectangle and the height grid.
[[nodiscard]] bool read_heightmap(std::string_view path, TileFormat format, Heightmap& out, std::string& error);
[[nodiscard]] bool write_heightmap(std::string_view path, TileFormat format, const Heightmap& map, std::string& error);
[[nodiscard]] bool export_region(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                 const Region& region, std::string_view path, TileFormat format, std::uint64_t& off_grid, std::string& error, const platform::ResolvedRoot* root = nullptr);
[[nodiscard]] bool prepare_import(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                                  const Region& expected, const Heightmap& map, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root = nullptr);
[[nodiscard]] bool heightmap_stamp(const Heightmap& map, const StampTransform& transform, Stamp& out, std::string& error);

}  // namespace jage::terrain

JAGE_FP_STRICT_END
