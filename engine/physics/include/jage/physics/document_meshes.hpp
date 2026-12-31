#pragma once
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/physics/physics.hpp"

namespace jage::assets { class Database; }
namespace jage::scene { class Document; class Project; }

// Collider meshes from a project's asset database (manual 35, "Shapes"): jage::physics_assets, which the server profile leaves out
// with the asset database.
namespace jage::physics {

// bind_mesh for the mesh asset of every Convex and Mesh collider of a document, all its primitives in one triangle list; an id
// joins `bound` once bound. False with no new issue means a reader is still importing a mesh.
[[nodiscard]] bool bind_document_meshes(assets::Database& db, const scene::Document& document, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner = MeshOwner::Caller);
// The same in three steps, so the reads run off the frame (the editor's Play): the meshes a document's colliders name that are not
// in `bound`, on the calling thread without a file read; their vertices, on any thread; their bind_mesh, on the binding thread.
struct ColliderMesh {
    std::uint64_t asset = 0;
    std::string text;  // the document's text of the id
    std::vector<Vec3> positions;
    std::vector<std::uint32_t> indices;
    std::string error;  // why the read failed; empty once read
    bool read = false;
};
[[nodiscard]] std::vector<ColliderMesh> collider_meshes_to_read(assets::Database& db, const scene::Document& document, const std::set<std::uint64_t>& bound);
void read_collider_meshes(assets::Database& db, std::string_view document_name, std::vector<ColliderMesh>& meshes);
[[nodiscard]] bool bind_collider_meshes(std::vector<ColliderMesh>& meshes, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner = MeshOwner::Caller);
// A test's fault: while on, read_collider_meshes waits before its first read.
void hold_collider_reads(bool on) noexcept;
// The same from the project's asset database on disk, opened only when the document names a mesh not in `bound`.
[[nodiscard]] bool bind_document_meshes(const scene::Project& project, const scene::Document& document, std::set<std::uint64_t>& bound, std::vector<std::string>& issues, MeshOwner owner = MeshOwner::Caller);

// The first two steps from disk. False if the database did not open or a mesh still imports.
[[nodiscard]] bool read_document_meshes(const scene::Project& project, const scene::Document& document, const std::set<std::uint64_t>& bound, std::vector<ColliderMesh>& out);

// What each mesh asset holds now, as a bake reads it: its source's content, import settings and importer version. A changed source is
// imported first; zero for an asset the project does not have or that does not import.
void mesh_asset_digests(const scene::Project& project, std::span<const std::uint64_t> meshes, std::vector<core::Sha256>& out);

}  // namespace jage::physics
