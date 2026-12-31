#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/render.hpp"

namespace jage::vegetation::scene_detail {

struct Stage {
    ecs::World world;
    ecs::Entity camera, sun;
};
void stage_view(Stage& s, float fov, float far_plane, std::uint32_t msaa = 1);
void aim(Stage& s, const schema::Vec3& eye, const schema::Vec3& target);
[[nodiscard]] renderer::RenderSettings check_settings(std::uint32_t width, std::uint32_t height);

schema::Vec3 unit(const schema::Vec3& v);
schema::Quat look(const schema::Vec3& forward, const schema::Vec3& up);

struct BlockControl {
    static void filter(VegetationRenderer& cells, bool enabled);
    static renderer::VegetationFeedback feedback(const VegetationRenderer& cells);
};

// A project world's terrain tiles, cells and table, the terrain in the project's own layer material (terrain::project_material).
struct ProjectScene {
    jage::scene::Project project;
    terrain::WorldTiles tiles;
    WorldCells world;
    std::unique_ptr<assets::Database> db;
    std::unique_ptr<terrain::TerrainRenderer> terrain;
    std::unique_ptr<VegetationRenderer> cells;
    Stage stage;
    bool staged = false;
    schema::Vec3 eye{};
    terrain::TerrainMaterial material;
};
// `layers` a layer table below the project over streaming.client.terrain_layers; the eye 30 m over the grid's middle.
[[nodiscard]] bool open_project(const std::string& folder, const std::string& world, std::string_view layers, ProjectScene& ps, std::string& error);
// The terrain and cells of the 3 x 3 chunks around `eye` under `table`, the camera aimed at `target`; `sources` null: the project's assets.
[[nodiscard]] bool draw_project(renderer::Renderer& r, ProjectScene& ps, const schema::Vec3& eye, const schema::Vec3& target, const Table& table, const BakeSources* sources, std::string& error);

}  // namespace jage::vegetation::scene_detail
