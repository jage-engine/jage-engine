#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// MagicaVoxel .vox (manual 10, "Voxel models"): the reader, the mesher and the settings of the importer. Own code from the public format description.

inline constexpr std::uint32_t kVoxMaxSize = 256;                     // voxels per axis of one model
inline constexpr std::uint32_t kVoxMaxModels = 65536;
inline constexpr std::uint32_t kVoxMaxNodes = 65536;                  // node ids and nodes of the scene graph
inline constexpr std::uint64_t kVoxMaxVolume = std::uint64_t{1} << 30;  // the sum of size.x * size.y * size.z over the models of one file
inline constexpr std::uint64_t kVoxMaxQuads = std::uint64_t{1} << 21;   // faces of all the meshes of one file, LODs included

struct VoxVoxel { std::uint8_t x = 0, y = 0, z = 0, index = 0; };  // index 1 to 255 into the palette
struct VoxModel {
    std::uint32_t size[3] = {1, 1, 1};
    std::vector<VoxVoxel> voxels;
};
// A transform node of the scene graph with the group nodes folded into it: world = rotation * (corner - floor(size / 2)) + translation for the model of a shape, rotation * local + translation for a group.
struct VoxNode {
    int parent = -1;  // an earlier node, -1 for a root
    bool hidden = false;  // the node or a node above it is hidden: it keeps its transform and draws nothing
    int model = -1;   // the model of the shape below this transform, -1 for a group
    std::string name;
    std::int32_t rotation[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // row-major, entries -1, 0 or 1, MagicaVoxel axes (x right, y forward, z up)
    std::int32_t translation[3] = {0, 0, 0};
};
struct VoxFile {
    std::uint32_t version = 0;
    std::vector<VoxModel> models;
    std::array<std::uint32_t, 256> palette{};  // 0xAABBGGRR, entry 0 is empty
    bool custom_palette = false;               // false: the default palette
    std::array<bool, 256> emit{};              // material chunks of type _emit, by colour index
    std::vector<VoxNode> nodes;                // empty without a scene graph
};

// The palette a file without an RGBA chunk uses.
[[nodiscard]] std::array<std::uint32_t, 256> vox_default_palette();
// Every count and size is bounded before it allocates; a malformed file is an error naming the chunk and its offset.
[[nodiscard]] bool load_vox(std::span<const std::uint8_t> bytes, VoxFile& out, std::string& error);

// One model as its voxel list, sorted by (z, y, x) with one voxel per cell: a lookup is a binary search and meshing never visits an empty cell.
struct VoxGrid {
    std::uint32_t sx = 0, sy = 0, sz = 0;
    std::vector<VoxVoxel> voxels;
    [[nodiscard]] std::uint8_t at(std::int64_t x, std::int64_t y, std::int64_t z) const noexcept;  // 0 for an empty cell and outside the size
};
// A visible face of the mesher: key is slice, row and column, so the sorted entries run in the order the quads are written.
struct VoxFaceEntry {
    std::uint32_t key = 0;
    std::uint8_t index = 0;
    std::uint8_t ao[4] = {3, 3, 3, 3};
    bool done = false;
    [[nodiscard]] bool flat() const noexcept { return ao[0] == ao[1] && ao[1] == ao[2] && ao[2] == ao[3]; }
};
// The work buffers of the grid and mesh functions: a caller that keeps one between calls allocates nothing for a grid no larger than an earlier one.
struct VoxScratch {
    std::vector<VoxVoxel> sorted;
    std::vector<std::pair<std::uint32_t, std::uint8_t>> cells;
    std::vector<VoxFaceEntry> entries;
    std::vector<MeshPrimitive> prims;
};
// A grid of a model's voxels; of two voxels in one cell the later wins.
[[nodiscard]] VoxGrid vox_grid(const VoxModel& model);
// The same into `out`, whose buffers it reuses.
void vox_grid(const VoxModel& model, VoxGrid& out, VoxScratch& scratch);
// Blocks of factor^3 voxels (2 or 4): a block stays when at least 2 of its 8 (factor 2) or 12 of its 64 (factor 4) voxels are filled, with its most frequent colour.
[[nodiscard]] VoxGrid vox_downsample(const VoxGrid& grid, std::uint32_t factor);
// The same into `out` (not `grid`), whose buffers it reuses; another factor copies the grid.
void vox_downsample(const VoxGrid& grid, std::uint32_t factor, VoxGrid& out, VoxScratch& scratch);

struct VoxSettings {
    float voxel_size = 0.1f;         // metres per voxel
    bool ao = true;                  // per-vertex ambient occlusion in the vertex colour
    float ao_strength = 1;           // 0 to 1: how much of the occlusion reaches the colour (1 darkens the most occluded corner to 53 percent)
    float bounds_padding = 0;        // voxels added on every side of each primitive's bounds
    bool greedy = false;             // merges equal faces whose four corners have one occlusion level
    std::uint32_t lods = 1;          // 1 to 3 meshes per model: voxels, 2x2x2 blocks, 4x4x4 blocks
    bool emissive_from_alpha = false;  // a palette alpha below 255 marks a glowing colour
    float emissive_strength = 3;     // the glow's factor on the colour
};
// Reads the import settings (an object, keys absent keep their value); false names the key.
[[nodiscard]] bool parse_vox_settings(const core::json::Value& settings, VoxSettings& out, std::string& error);

struct VoxMeshOptions {
    float voxel_size = 0.1f;
    bool ao = true;
    float ao_strength = 1;
    bool greedy = false;
    std::uint32_t factor = 1;          // the grid's blocks are factor voxels wide
    std::array<std::uint32_t, 3> full{1, 1, 1};  // the full model's size: the pivot is the bottom centre of its footprint at every factor
    std::array<bool, 256> glow{};      // colour indices that go to their own primitive, drawn without occlusion
    std::uint64_t max_quads = kVoxMaxQuads;  // the mesh stops and is refused beyond this many faces
    float bounds_padding = 0;                // voxels (of the full model) added on every side of each primitive's bounds
};
// What a meshing walked: the voxels of the grid and the neighbour cells it asked for, a count that follows the bytes of the file and never the size of a model.
struct VoxMeshStats { std::uint64_t cells = 0; };
// The mesh of a grid: Y up, origin at the bottom centre of the footprint, faces between a voxel and an empty cell only, linear vertex colours with the occlusion in them, no uv.
// `glowing` holds a primitive per glowing colour; false, both outputs empty, for a palette under 256 entries or over `max_quads` faces. A `scratch` takes the buffers of its last outputs back.
[[nodiscard]] bool mesh_vox_grid(const VoxGrid& grid, std::span<const std::uint32_t> palette, const VoxMeshOptions& options, MeshPrimitive& surface, std::vector<std::pair<std::uint8_t, MeshPrimitive>>& glowing, VoxMeshStats* stats = nullptr, VoxScratch* scratch = nullptr);

// The model of a file: a mesh per voxel model (and per extra LOD, `<name>.lod1`), the scene graph as nodes, a material for the surface and one per glowing colour.
// `stem` names a lone unnamed model. A mesh and its primitives carry their own name, which keys the derivations.
[[nodiscard]] bool build_vox_model(const VoxFile& file, const VoxSettings& settings, std::string_view stem, Model& out, std::string& error, VoxMeshStats* stats = nullptr);
// The import report: counts, the glowing colour indices, the settings that applied.
[[nodiscard]] core::json::Value vox_summary(const VoxFile& file, const VoxSettings& settings, const Model& model);
// The glowing colour indices of a file under settings, ascending.
[[nodiscard]] std::vector<std::uint8_t> vox_glowing(const VoxFile& file, const VoxSettings& settings);

}  // namespace jage::assets

JAGE_FP_STRICT_END
