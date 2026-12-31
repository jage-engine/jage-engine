// The mesh derivation a cache server hands back (LOD chain and meshlets): deserialize_mesh_blob on any bytes returns the blob or false.
#include "blob_checks.hpp"
#include "fuzz.hpp"
#include "jage/assets/mesh.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::MeshBlob blob;
    if (!jage::assets::deserialize_mesh_blob(input, blob)) return 0;
    for (const jage::assets::LodLevel& lod : blob.lods) jage::fuzz::blob_checks::require_primitive(lod.mesh);
    // the meshlets lie inside their arrays and name vertices of LOD 0; the reader's own rule adds its vertex cap
    const std::size_t vertices = blob.lods.empty() ? 0 : blob.lods[0].mesh.positions.size();
    for (const std::uint32_t v : blob.meshlets.meshlet_vertices) JAGE_FUZZ_REQUIRE(v < vertices);
    for (const jage::assets::Meshlet& m : blob.meshlets.meshlets) {
        JAGE_FUZZ_REQUIRE(std::uint64_t{m.vertex_offset} + m.vertex_count <= blob.meshlets.meshlet_vertices.size());
        JAGE_FUZZ_REQUIRE(std::uint64_t{m.triangle_offset} + std::uint64_t{m.triangle_count} * 3 <= blob.meshlets.meshlet_triangles.size());
        for (std::uint64_t i = 0; i < std::uint64_t{m.triangle_count} * 3; ++i) JAGE_FUZZ_REQUIRE(blob.meshlets.meshlet_triangles[m.triangle_offset + i] < m.vertex_count);
    }
    JAGE_FUZZ_REQUIRE(jage::assets::meshlets_consistent(blob.meshlets, vertices));
    const jage::fuzz::Bytes written = jage::assets::serialize_mesh_blob(blob);
    jage::assets::MeshBlob again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_mesh_blob(written, again) && jage::assets::serialize_mesh_blob(again) == written);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::MeshBlob blob;
    jage::assets::LodLevel level;
    level.error = 0.01f;
    level.screen_fraction = 0.5f;
    level.mesh.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    level.mesh.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    level.mesh.indices = {0, 1, 2};
    blob.lods = {level, level};
    jage::assets::Meshlet meshlet;
    meshlet.vertex_count = 3;
    meshlet.triangle_count = 1;
    blob.meshlets.meshlets = {meshlet};
    blob.meshlets.meshlet_vertices = {0, 1, 2};
    blob.meshlets.meshlet_triangles = {0, 1, 2};
    return {jage::assets::serialize_mesh_blob(blob), jage::assets::serialize_mesh_blob(jage::assets::MeshBlob{})};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_mesh, run, seeds);
