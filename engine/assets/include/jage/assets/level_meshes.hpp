#pragma once
// Meshes a maker named <name>_LOD0, <name>_LOD1, ...: the levels of one thing (manual 10, "Meshes named as levels").
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"

namespace jage::assets {

struct LevelMeshes {
    std::string name;             // without the ending
    std::vector<AssetId> meshes;  // from _LOD0 on, without a gap
};
// The sets of a model in the order of their first meshes; a mesh without a next level is none.
[[nodiscard]] std::vector<LevelMeshes> level_meshes(const AssetRecord& model);
// The set a mesh lies in: its model's, else the files <name>_LOD0, <name>_LOD1, ... beside its own, each with its first mesh; no mesh when there is none.
[[nodiscard]] LevelMeshes level_meshes_of(const Database& db, AssetId mesh);
// Full mesh triangles from the published import report, zero when unavailable.
[[nodiscard]] std::uint64_t mesh_triangles(const Database& db, AssetId mesh);
// "Tuft_LOD0 to Tuft_LOD2, Fern_LOD0 to Fern_LOD1"; empty without a set.
[[nodiscard]] std::string level_meshes_text(const AssetRecord& model);

}  // namespace jage::assets
