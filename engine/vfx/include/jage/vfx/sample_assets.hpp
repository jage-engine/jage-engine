#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/schema/types.hpp"
#include "jage/vfx/simulate.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets { class Database; struct TextureFile; struct MeshPrimitive; }

// The VFX graph's sample assets (manual 49, "Samplers"): point cache files, the bakes of point caches and signed distance fields
// from a mesh, and the binding of a mesh or point cache by asset id, which both forms sample.
namespace jage::vfx {

// A ".pointcache" file "JAGEPCH1": positions, and normals and linear colours where it has them.
struct PointCache {
    std::vector<schema::Vec3> positions, normals;
    std::vector<schema::Color> colors;
};
inline constexpr std::uint32_t kPointCacheMaxPoints = 1u << 24;
// false with `error` for a cache the reader would refuse; `out` then stays empty
[[nodiscard]] bool serialize_point_cache(const PointCache& cache, std::vector<std::uint8_t>& out, std::string& error);
// false with `error` naming the defect; the length is checked against the header before anything is allocated
[[nodiscard]] bool deserialize_point_cache(std::span<const std::uint8_t> bytes, PointCache& out, std::string& error);
[[nodiscard]] bool read_point_cache(std::string_view path, PointCache& out, std::string& error);
// A cache as the sample set both forms read: its points as vertices, no triangles.
[[nodiscard]] ShapeMesh point_cache_mesh(PointCache cache);

// A model primitive's vertices, normals, colours, first uv set and triangles (its skin is the caller's).
[[nodiscard]] ShapeMesh shape_mesh_of(const assets::MeshPrimitive& p);
// Every mesh a node of a source model file (glTF, FBX, OBJ) places, by the node's world matrix, merged with its colours and uvs.
[[nodiscard]] bool load_model_meshes(std::string_view path, ShapeMesh& out, std::string& error);

// `count` points on the mesh's surface, each triangle chosen by its area, with the surface's normal and colour; the seed picks them.
[[nodiscard]] PointCache bake_point_cache(const ShapeMesh& mesh, std::uint32_t count, std::uint32_t seed);
// The box a baked field covers: the graph's field input takes its center and size.
struct SdfBox { schema::Vec3 center{}, size{1, 1, 1}; };
// A signed distance field of the mesh (negative inside, by the winding number) in its bounds grown by `padding` metres, `resolution`
// texels along the largest side, each texel the distance in largest sides as 16 bits in red and green (encode_sdf_texel).
[[nodiscard]] bool bake_sdf(const ShapeMesh& mesh, std::uint32_t resolution, float padding, assets::TextureFile& out, SdfBox& box, std::string& error);
// A distance in the box's largest sides, clamped to [-1, 1], as a texel (red the high byte, green the low byte, blue 0, alpha 255).
[[nodiscard]] std::array<std::uint8_t, 4> encode_sdf_texel(float distance) noexcept;
[[nodiscard]] float decode_sdf_texel(std::uint8_t red, std::uint8_t green) noexcept;

// A mesh (a model or its mesh sub-asset, with its skin when it has one) or a ".pointcache" by id from the database, bound for both forms;
// the same source bound again keeps its binding.
[[nodiscard]] bool bind_sample_asset(assets::Database& db, std::uint64_t id, std::string& error);
// Binds a mesh or point cache a script set that no scene named: the script services register one that reads their database.
using GraphSampleBinder = bool (*)(std::uint64_t id, std::string& error);
void set_graph_sample_binder(GraphSampleBinder binder) noexcept;
[[nodiscard]] GraphSampleBinder graph_sample_binder() noexcept;

}  // namespace jage::vfx

JAGE_FP_STRICT_END
