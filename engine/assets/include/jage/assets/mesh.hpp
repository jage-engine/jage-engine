#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// Mesh derivations: LOD chains by error target (quadric edge collapse) and meshlet clusters for the desktop profile.

struct LodLevel {
    MeshPrimitive mesh;
    float error = 0;            // how far the level departs from the full one, in mesh units (manual 10, "Mesh derivations"); never less than a finer level's
    float screen_fraction = 1;  // the fraction of the screen height at which this level switches in
};
struct Meshlet {
    std::uint32_t vertex_offset = 0, vertex_count = 0;    // into `meshlet_vertices`
    std::uint32_t triangle_offset = 0, triangle_count = 0; // into `meshlet_triangles` (3 bytes per triangle, local indices)
    float center[3] = {0, 0, 0};
    float radius = 0;
    float cone_axis[3] = {0, 0, 1};
    float cone_cutoff = 1;  // cos of the cone half angle plus the apex offset; 1 means no culling
};
struct MeshletSet {
    std::vector<Meshlet> meshlets;
    std::vector<std::uint32_t> meshlet_vertices;  // mesh vertex indices
    std::vector<std::uint8_t> meshlet_triangles;
};
// The meshlets lie inside their arrays: vertex ranges and triangle bytes in bounds, local indices below the meshlet's vertex count, vertex indices below `vertices`.
[[nodiscard]] bool meshlets_consistent(const MeshletSet& set, std::size_t vertices) noexcept;
inline constexpr std::uint32_t kMaxLodLevels = 16;  // what a level table of the renderer holds
struct MeshTarget {
    std::uint32_t lod_levels = 4;       // including LOD 0
    std::uint32_t dense_triangles = 2000;  // a mesh whose last level has more gets further levels, kMaxLodLevels at most; 0: lod_levels alone
    float lod_ratio = 0.5f;             // triangle fraction per level
    float max_error = 0.05f;            // fraction of the bounds diagonal a vertex may move per level
    bool meshlets = true;
    std::uint32_t max_meshlet_vertices = 64, max_meshlet_triangles = 124;
    [[nodiscard]] static MeshTarget with_levels(std::uint32_t count) { MeshTarget t; t.lod_levels = count; t.dense_triangles = 0; return t; }  // that many and no further ones
};
struct MeshBlob {
    std::vector<LodLevel> lods;
    MeshletSet meshlets;  // of LOD 0
};

// Reduces to `target_triangles` (or until `max_error` would be exceeded); a corner that moves keeps to its side of an edge or a seam (manual 10, "Mesh derivations").
// `kept`: per input vertex the output vertex it collapsed into (0xFFFFFFFF when none is left), the far-field proxies' footprints.
[[nodiscard]] MeshPrimitive simplify(const MeshPrimitive& in, std::uint32_t target_triangles, float max_error, float& error_out, std::vector<std::uint32_t>* kept = nullptr);
[[nodiscard]] MeshletSet build_meshlets(const MeshPrimitive& in, std::uint32_t max_vertices, std::uint32_t max_triangles);
[[nodiscard]] std::vector<std::uint8_t> serialize_mesh_blob(const MeshBlob& blob);
[[nodiscard]] bool deserialize_mesh_blob(std::span<const std::uint8_t> bytes, MeshBlob& out);
constexpr std::uint32_t kMeshEncoderVersion = 17;
// The primitive scaled per axis, then moved: positions p * scale + offset, normals divided by the scale and renormalised.
[[nodiscard]] MeshPrimitive scaled_primitive(MeshPrimitive primitive, Vec3 scale, Vec3 offset);
// The LOD chain derive_mesh stores: LOD 0, up to lod_levels - 1 simplified levels and those below a dense last one, with their screen fractions, the meshlets.
[[nodiscard]] MeshBlob build_lod_chain(const MeshPrimitive& primitive, const MeshTarget& target);
[[nodiscard]] core::Sha256 mesh_derivation_key(const core::Sha256& intermediate_hash, std::string_view primitive, const MeshTarget& target);
[[nodiscard]] bool mesh_derived(const DerivationCache& cache, const core::Sha256& intermediate_hash, std::string_view primitive, const MeshTarget& target);  // what derive_mesh stores is there
[[nodiscard]] bool derive_mesh(DerivationCache& cache, const MeshPrimitive& primitive, const core::Sha256& intermediate_hash, const MeshTarget& target, MeshBlob& out, std::string& error);
[[nodiscard]] bool meshes_derived(const DerivationCache& cache, const core::Sha256& intermediate_hash, std::span<const MeshPrimitive> primitives, const MeshTarget& target);  // mesh_derived of all
[[nodiscard]] MeshBlob full_level(MeshPrimitive primitive);  // the mesh at its full level alone, the bytes its chain begins with

// The primitive a mesh reference names: a model id takes its first mesh, "mesh:<name>" the first mesh with that name.
// `intermediate_hash` is the hash of the model's intermediate (source, settings, dependencies imported): what derive_mesh keys by.
[[nodiscard]] bool load_model_primitive(Database& db, AssetId mesh, MeshPrimitive& out, core::Sha256& intermediate_hash, std::string& error, AssetRequester requester = {});
// Every primitive of that mesh in the model's order: a MeshRenderer draws primitive i with its materials[i] (Unity's submeshes).
// How a mesh begins its error while the manifest lists it and no import has made it yet: the next one does.
inline constexpr std::string_view kMeshNotImported = "mesh asset not imported yet";
[[nodiscard]] bool load_model_primitives(Database& db, AssetId mesh, std::vector<MeshPrimitive>& out, core::Sha256& intermediate_hash, std::string& error, AssetRequester requester = {});
// The skin of the node that draws a mesh reference: joint names and inverse bind matrices in the mesh's joint order.
struct MeshSkin {
    std::vector<std::string> joints;
    std::vector<Mat4> inverse_bind;
    std::vector<int> parents;  // nearest ancestor in palette order, -1 for a root
};
[[nodiscard]] bool load_model_skin(Database& db, AssetId mesh, MeshSkin& out, std::string& error, AssetRequester requester = {});
// The same from the files an import wrote, on any thread: `record` and `sub_asset` are what Database::ensure_imported answered for the mesh.
[[nodiscard]] bool load_model_primitives(const AssetRecord& record, std::string_view sub_asset, std::vector<MeshPrimitive>& out, core::Sha256& intermediate_hash, std::string& error);
// Every whole skin of the model by its mesh's sub-asset name; the empty name is the model's first mesh.
[[nodiscard]] bool load_model_skins(const AssetRecord& record, std::map<std::string, MeshSkin, std::less<>>& out, std::string& error);

}  // namespace jage::assets

JAGE_FP_STRICT_END
