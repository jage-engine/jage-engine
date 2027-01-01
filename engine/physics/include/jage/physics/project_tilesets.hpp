#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/physics/tiles.hpp"

namespace jage::scene { class Project; }

// Project tileset documents (*.tileset.json) from assets.manifest.json, in jage::physics_assets beside project_materials.
namespace jage::physics {

struct ProjectTileSet {
    std::uint64_t id = 0;
    std::string path;
    std::shared_ptr<const TileSetData> data;
    std::string error;
};

[[nodiscard]] std::vector<ProjectTileSet> project_tilesets(const scene::Project& project);
std::size_t bind_project_tilesets(const scene::Project& project, std::vector<std::string>& problems);
[[nodiscard]] std::function<bool(std::uint64_t)> project_tileset_binder(const scene::Project& project);
void use_project_tilesets(const scene::Project& project);
void resolve_tileset_prefabs(const scene::Project& project, TileSetData& data, std::string_view manifest_path = {});
[[nodiscard]] std::uint64_t tileset_file_reads() noexcept;

}  // namespace jage::physics
