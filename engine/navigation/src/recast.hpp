// The one include of Recast, Detour and DetourTileCache; no public header names their types (manual 47).
#pragma once
#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"
#include "DetourNavMeshQuery.h"
#include "DetourStatus.h"
#include "DetourTileCacheBuilder.h"
#include "Recast.h"
#include "RecastAlloc.h"

#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/navigation/navigation.hpp"

namespace jage::navigation::detail {

static_assert(sizeof(dtPolyRef) == 8, "navigation needs DT_POLYREF64");

// PackBits behind Detour's compressor interface: the same bytes on every platform, no dependency.
struct RunLengthCoder final : dtTileCacheCompressor {
    int maxCompressedSize(const int bufferSize) override;
    dtStatus compress(const unsigned char* buffer, const int bufferSize, unsigned char* compressed, const int maxCompressedSize, int* compressedSize) override;
    dtStatus decompress(const unsigned char* compressed, const int compressedSize, unsigned char* buffer, const int maxBufferSize, int* bufferSize) override;
};

// Voxel counts of a profile, as Recast takes them.
struct Voxels {
    int height = 0, climb = 0, radius = 0, tile = 0, border = 0, size = 0;
};
[[nodiscard]] Voxels voxels_of(const NavProfile& p) noexcept;

// One layer of a tile as dtBuildTileCacheLayer takes it: a byte a cell for the height over hmin, the area, and the connections (low four
// bits inside the layer, high four to another layer or tile).
struct LayerGrid {
    int width = 0, height = 0, hmin = 0, hmax = 0;
    float bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0};
    std::vector<unsigned char> heights, areas, cons;
};
// The layers of a tile's compact heightfield, as rcBuildHeightfieldLayers makes them: no two grounds over each other in one.
[[nodiscard]] std::vector<LayerGrid> build_layers(const rcCompactHeightfield& chf, int border, int walkable_height);
// A layer's regions per cell (~0: no ground), as dtBuildTileCacheRegions makes them; their number.
[[nodiscard]] std::uint32_t build_regions(const LayerGrid& g, int climb, std::vector<std::uint32_t>& region);
// Regions a layer's outlines can tell apart: a byte whose top eight values mean a portal's side or no ground.
inline constexpr std::uint32_t kMaxLayerRegions = 248;
// build_layers, each layer of more regions than that cut in two until it has fewer; kLayersPerStack or more: too many to bake.
[[nodiscard]] std::vector<LayerGrid> tile_layers(const rcCompactHeightfield& chf, const Voxels& vx);
// Moves the second half of the regions into the returned layer; steps between the halves become portals.
[[nodiscard]] LayerGrid split_layer(LayerGrid& g, const std::vector<std::uint32_t>& region, std::uint32_t count);

// Maximum absolute coordinate (m) for vertices and query points: 2 * (2B)^2 = 8 * B^2 = 8e30 < FLT_MAX keeps dtDistancePtSegSqr2D finite.
inline constexpr float kMaxDistanceCoord = 1.0e15f;
[[nodiscard]] inline bool coord_in_distance_range(float v) noexcept { return std::isfinite(v) && std::fabs(v) <= kMaxDistanceCoord; }
[[nodiscard]] inline bool point_in_distance_range(const float* p) noexcept {
    return coord_in_distance_range(p[0]) && coord_in_distance_range(p[1]) && coord_in_distance_range(p[2]);
}

// The tile's Detour bytes with a link pool of kLinksPerBorderEdge links a border edge and 8-byte aligned links.
[[nodiscard]] std::vector<std::uint8_t> relayout_links(std::span<const std::uint8_t> tile);
// Checks Detour tile section bounds, indices, 16-bit box quantization, detail-mesh boundary triangles and vertex coordinate range; nullptr when valid.
[[nodiscard]] const char* tile_mesh_defect(std::span<const std::uint8_t> mesh_data);
// Replaces any polygon detail submesh with zero triangles or no boundary edge by Detour's fan triangulation; writes repaired count.
[[nodiscard]] bool repair_detail_meshes(const dtTileCachePolyMesh& pmesh, rcPolyMeshDetail& detail, std::uint32_t& repaired);

}  // namespace jage::navigation::detail
