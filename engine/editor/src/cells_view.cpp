#include "cells_view.hpp"

#include <vector>

#include "jage/core/diagnostics.hpp"

namespace jage::editor {

std::unique_ptr<CellsView> CellsView::open(const scene::Project& project, std::string_view world, renderer::Renderer& r, terrain::TerrainRenderer& tiles, std::string& error) {
    auto v = std::make_unique<CellsView>();
    v->project = &project;
    if (!vegetation::open_world(project, world, v->world, error)) return nullptr;
    if (!v->world.table_present || v->world.quads == 0) { error.clear(); return nullptr; }
    v->db = std::make_unique<assets::Database>(project.resolved_root());
    if (!v->db->open()) { error = "the project's asset database does not open"; return nullptr; }
    v->db->ensure_indexed();
    vegetation::BakeSources src;
    if (!vegetation::project_bake_sources(r, *v->db, v->world.table, src, error)) return nullptr;
    v->cells = vegetation::VegetationRenderer::create(r, tiles, v->world.grid, v->world.table, src, error);
    if (v->cells == nullptr) return nullptr;
    return v;
}

std::unique_ptr<CellsView> CellsView::open(const scene::Project& project, vegetation::WorldCells&& world, std::unique_ptr<assets::Database> db, const vegetation::PreparedTable& table,
                                           renderer::Renderer& r, terrain::TerrainRenderer& tiles, std::string& error) {
    auto v = std::make_unique<CellsView>();
    v->project = &project;
    v->world = std::move(world);
    v->db = std::move(db);
    vegetation::BakeSources src;
    if (!vegetation::project_bake_sources(r, *v->db, v->world.table, src, error, &table)) return nullptr;
    v->cells = vegetation::VegetationRenderer::create(r, tiles, v->world.grid, v->world.table, src, error, &table);
    if (v->cells == nullptr) return nullptr;
    return v;
}

void CellsView::admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream) {
    if (changed.erase({x, z}) != 0) return load(x, z);
    std::string error;
    if (cells->admit(x, z, stream, error)) resident.insert({x, z});
    else core::emit(core::Severity::Warning, "editor", "vegetation: chunk (" + std::to_string(x) + ", " + std::to_string(z) + "): " + error);
}

void CellsView::load(std::int32_t x, std::int32_t z) {
    std::vector<std::uint32_t> words;
    bool present = false;
    std::string error;
    if (!vegetation::read_chunk(*project, world, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z), words, present, error) ||
        !cells->admit(x, z, vegetation::deflate_cells(words), error)) {
        core::emit(core::Severity::Warning, "editor", "vegetation: chunk (" + std::to_string(x) + ", " + std::to_string(z) + "): " + error);
        return;
    }
    resident.insert({x, z});
}

void CellsView::evict(std::int32_t x, std::int32_t z) {
    if (resident.erase({x, z}) != 0) cells->evict(x, z);
}

void CellsView::reload(std::int32_t x, std::int32_t z) {
    if (resident.contains({x, z})) load(x, z);
    else changed.insert({x, z});
}

}  // namespace jage::editor
