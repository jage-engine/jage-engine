#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/scene/project.hpp"
#include "jage/terrain/render.hpp"
#include "jage/vegetation/render.hpp"

// The scene view's vegetation cells (manual 48, "Editor"): a streamed world whose scene.json names a vegetation table draws them over
// the terrain the view streams, each chunk's from its file (a chunk without one as empty cells); a world without a table pays nothing.
namespace jage::editor {

struct CellsView {
    // null without error for a world that names no table or has no terrain block; `tiles` draws the world's tiles and outlives the view
    [[nodiscard]] static std::unique_ptr<CellsView> open(const scene::Project& project, std::string_view world, renderer::Renderer& r, terrain::TerrainRenderer& tiles, std::string& error);
    // the same over a table read, derived and encoded before (player::prepare_world)
    [[nodiscard]] static std::unique_ptr<CellsView> open(const scene::Project& project, vegetation::WorldCells&& world, std::unique_ptr<assets::Database> db, const vegetation::PreparedTable& table,
                                                         renderer::Renderer& r, terrain::TerrainRenderer& tiles, std::string& error);
    // a chunk whose terrain streams in or out: its cells file read into the ring, or out of it
    void load(std::int32_t x, std::int32_t z);
    void admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream);  // its cells read and deflated before
    void evict(std::int32_t x, std::int32_t z);
    // a chunk's cells file read again into the ring after an edit outside it (undo, redo)
    void reload(std::int32_t x, std::int32_t z);

    const scene::Project* project = nullptr;
    vegetation::WorldCells world;
    std::unique_ptr<assets::Database> db;
    std::unique_ptr<vegetation::VegetationRenderer> cells;
    std::set<std::pair<std::int32_t, std::int32_t>> resident, changed;  // changed: edited while its cells were on their way, read again at its admit
};

}  // namespace jage::editor
