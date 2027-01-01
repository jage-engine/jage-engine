#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::vegetation {

bool open_world(const scene::Project& project, std::string_view world, WorldCells& out, std::string& error) {
    out = WorldCells{};
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (project.document(world) == nullptr || !project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = "no world named " + std::string(world); return false; }
    for (const scene::Issue& i : issues)
        if (i.field == "vegetation" || i.field == "terrain") { error = i.text(); return false; }
    return open_world(project, world, doc, out, error);
}
bool open_world(const scene::Project& project, std::string_view world, const scene::Document& doc, WorldCells& out, std::string& error) {
    out = WorldCells{};
    if (doc.kind() != scene::DocumentKind::World) { error = "no world named " + std::string(world); return false; }
    if (!project.scene_path(world, "", out.dir, error) || (!doc.vegetation_table().empty() && !project.scene_path(world, doc.vegetation_table(), out.table_file, error))) return false;
    out.name = std::string(world);
    out.count_x = doc.grid().count_x;
    out.count_z = doc.grid().count_z;
    out.grid = doc.grid();
    out.quads = doc.terrain().set ? doc.terrain().samples - 1 : 0;
    if (!load_world_table(project, doc, out.dir, out.table, out.table_present, error)) return false;
    if (out.table_present && out.quads == 0) { error = "world " + out.name + " names a vegetation table and has no terrain block: a cell is a terrain quad"; return false; }
    return true;
}

namespace {
bool chunk_file(const scene::Project& project, const WorldCells& world, std::uint32_t x, std::uint32_t z, std::string& path, std::string& error) {
    const scene::WorldGrid& g = world.grid;
    if (x >= world.count_x || z >= world.count_z) { error = "chunk (" + std::to_string(x) + ", " + std::to_string(z) + ") is outside the grid"; return false; }
    return project.scene_path(world.name + "/" + g.key_of(x, z), kCellsFile, path, error);
}
}  // namespace

bool read_chunk(const scene::Project& project, const WorldCells& world, std::uint32_t x, std::uint32_t z, std::vector<std::uint32_t>& cells, bool& present, std::string& error) {
    std::string path;
    present = false;
    cells.assign(static_cast<std::size_t>(world.quads) * world.quads, 0);
    if (!chunk_file(project, world, x, z, path, error)) return false;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) return true;
    present = true;
    if (!check_cells(bytes, world.quads, static_cast<std::uint32_t>(world.table.covers.size()), cells, error)) { error = path + ": " + error; return false; }
    return true;
}

bool write_chunk(const scene::Project& project, const WorldCells& world, std::uint32_t x, std::uint32_t z, std::span<const std::uint32_t> cells, std::string& error) {
    std::string path;
    if (!chunk_file(project, world, x, z, path, error)) return false;
    if (!check_cell_words(cells, world.quads, world.table_present ? static_cast<std::uint32_t>(world.table.covers.size()) : 0u, error)) return false;
    if (!platform::create_directories(platform::parent_path(path)) || !platform::write_file(path, cells_bytes(world.quads, cells))) { error = "cannot write " + path; return false; }
    return true;
}

bool validate_cells(const scene::Project& project, std::string_view world_name, ValidateReport& out, std::string& error) {
    out = ValidateReport{};
    WorldCells world;
    if (!open_world(project, world_name, world, error)) return false;
    out.chunks = world.count_x * world.count_z;
    out.per_cover.assign(world.table.covers.size() + 1, 0);
    if (world.quads == 0) return true;
    std::vector<std::uint32_t> cells;
    const scene::WorldGrid& g = world.grid;
    for (std::uint32_t k = 0; k < out.chunks; ++k) {
        bool present = false;
        std::string why;
        const std::uint32_t x = k % world.count_x, z = k / world.count_x;
        if (!read_chunk(project, world, x, z, cells, present, why)) { out.errors.push_back(g.key_of(x, z) + ": " + why); continue; }
        if (!present) continue;
        if (!world.table_present) { out.errors.push_back(g.key_of(x, z) + ": cells in a world without a vegetation table"); continue; }
        ++out.with_cells;
        for (const std::uint32_t w : cells) {
            const Cell c = cell_of(w);
            ++out.cells;
            ++out.per_cover[c.type];
            out.covered += c.type != 0 && c.density != 0 && c.growth != 0 ? 1u : 0u;
            out.still += (c.bits & kStillBit) != 0 ? 1u : 0u;
        }
    }
    return true;
}

bool import_cells(const scene::Project& project, std::string_view world_name, std::string_view folder, std::string_view ext, ImportReport& out, std::string& error) {
    out = ImportReport{};
    WorldCells world;
    if (!open_world(project, world_name, world, error)) return false;
    if (world.quads == 0) { error = "world " + world.name + " has no terrain block: a cell is a terrain quad"; return false; }
    const scene::WorldGrid& g = world.grid;
    const std::string suffix = ext.empty() ? std::string(".cells.raw") : std::string(ext);
    const std::size_t want = static_cast<std::size_t>(world.quads) * world.quads * 4;
    std::vector<std::uint32_t> cells;
    for (std::uint32_t k = 0; k < world.count_x * world.count_z; ++k) {
        const std::uint32_t x = k % world.count_x, z = k / world.count_x;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(folder, g.key_of(x, z) + suffix), bytes)) { ++out.absent; continue; }
        if (bytes.size() != want) { error = g.key_of(x, z) + suffix + ": " + std::to_string(bytes.size()) + " bytes, expected " + std::to_string(want) + " for " + std::to_string(world.quads) + " quads per axis"; return false; }
        cells.resize(want / 4);
        std::memcpy(cells.data(), bytes.data(), want);
        if (!write_chunk(project, world, x, z, cells, error)) { error = g.key_of(x, z) + suffix + ": " + error; return false; }
        ++out.grids;
        out.bytes += want;
    }
    return true;
}

bool plant_survey_trees(const scene::Project& project, std::string_view world_name, const SurveyPlantOptions& options, SurveyPlantReport& out, std::string& error) {
    out = SurveyPlantReport{};
    WorldCells world;
    if (!open_world(project, world_name, world, error)) return false;
    if (world.quads == 0) { error = "world " + world.name + " has no terrain block: a cell is a terrain quad"; return false; }
    if (options.cover_type == 0) { error = "cover_type must be at least 1"; return false; }
    if (world.table_present && options.cover_type > world.table.covers.size()) {
        error = "cover_type " + std::to_string(options.cover_type) + " exceeds the world's " + std::to_string(world.table.covers.size()) + " covers";
        return false;
    }
    if (!std::isfinite(options.min_confidence) || options.min_confidence < 0.0f || options.min_confidence > 1.0f) {
        error = "min_confidence must lie in [0, 1]";
        return false;
    }
    if (!std::isfinite(options.min_height) || !std::isfinite(options.max_height) || options.min_height < 0.0f || options.max_height <= options.min_height) {
        error = "min_height and max_height must be finite with 0 <= min_height < max_height";
        return false;
    }
    const scene::WorldGrid& g = world.grid;
    const double quad_m = g.cell / static_cast<double>(world.quads);
    const std::size_t cell_count = static_cast<std::size_t>(world.quads) * world.quads;
    std::vector<std::uint32_t> cells;
    std::vector<float> best_density, best_height;
    for (std::uint32_t k = 0; k < world.count_x * world.count_z; ++k) {
        const std::uint32_t cx = k % world.count_x, cz = k / world.count_x;
        const std::string key = g.key_of(cx, cz);
        std::string trees_path;
        if (!project.scene_path(world.name + "/" + key, scene::kSurveyTreesFile, trees_path, error)) return false;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(trees_path, bytes)) continue;
        std::vector<scene::SurveyTree> trees;
        if (!scene::check_survey_trees(bytes, g.cell, trees, error)) { error = trees_path + ": " + error; return false; }
        out.trees_read += trees.size();
        bool had_cells = false;
        if (options.clear_existing) {
            cells.assign(cell_count, 0);
        } else if (!read_chunk(project, world, cx, cz, cells, had_cells, error)) {
            return false;
        }
        best_density.assign(cell_count, 0.0f);
        best_height.assign(cell_count, 0.0f);
        std::uint64_t chunk_planted = 0;
        for (const scene::SurveyTree& tr : trees) {
            if (tr.confidence < options.min_confidence || tr.height < options.min_height) continue;
            ++chunk_planted;
            const double radius = std::max(0.5 * static_cast<double>(tr.crown), 0.5 * quad_m);
            const auto qx0 = core::saturate_cast<std::int64_t>(std::floor((static_cast<double>(tr.local_x) - radius) / quad_m));
            const auto qx1 = core::saturate_cast<std::int64_t>(std::floor((static_cast<double>(tr.local_x) + radius) / quad_m));
            const auto qz0 = core::saturate_cast<std::int64_t>(std::floor((static_cast<double>(tr.local_z) - radius) / quad_m));
            const auto qz1 = core::saturate_cast<std::int64_t>(std::floor((static_cast<double>(tr.local_z) + radius) / quad_m));
            const std::int64_t lo_x = std::clamp<std::int64_t>(qx0, 0, static_cast<std::int64_t>(world.quads) - 1);
            const std::int64_t hi_x = std::clamp<std::int64_t>(qx1, 0, static_cast<std::int64_t>(world.quads) - 1);
            const std::int64_t lo_z = std::clamp<std::int64_t>(qz0, 0, static_cast<std::int64_t>(world.quads) - 1);
            const std::int64_t hi_z = std::clamp<std::int64_t>(qz1, 0, static_cast<std::int64_t>(world.quads) - 1);
            const auto center_x = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::floor(static_cast<double>(tr.local_x) / quad_m)), 0, static_cast<std::int64_t>(world.quads) - 1);
            const auto center_z = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::floor(static_cast<double>(tr.local_z) / quad_m)), 0, static_cast<std::int64_t>(world.quads) - 1);
            for (std::int64_t qz = lo_z; qz <= hi_z; ++qz) {
                for (std::int64_t qx = lo_x; qx <= hi_x; ++qx) {
                    const double dx = (static_cast<double>(qx) + 0.5) * quad_m - static_cast<double>(tr.local_x);
                    const double dz = (static_cast<double>(qz) + 0.5) * quad_m - static_cast<double>(tr.local_z);
                    const double dist = core::detmath::hypot(dx, dz);
                    const bool is_center = qx == center_x && qz == center_z;
                    if (!is_center && dist > radius) continue;
                    const float score = is_center ? 1.0f : static_cast<float>(std::clamp(1.0 - dist / radius, 0.25, 1.0));
                    const std::size_t idx = static_cast<std::size_t>(qz) * world.quads + static_cast<std::size_t>(qx);
                    best_density[idx] = std::max(best_density[idx], score);
                    best_height[idx] = std::max(best_height[idx], tr.height);
                }
            }
        }
        if (chunk_planted == 0 && !options.clear_existing) continue;
        for (std::size_t idx = 0; idx < cell_count; ++idx) {
            if (best_density[idx] <= 0.0f) continue;
            const auto d = static_cast<std::uint8_t>(std::clamp<int>(core::saturate_cast<int>(std::round(best_density[idx] * 255.0f)), 1, 255));
            const float h_norm = std::clamp(best_height[idx] / options.max_height, 0.05f, 1.0f);
            const auto gr = static_cast<std::uint8_t>(std::clamp<int>(core::saturate_cast<int>(std::round(h_norm * 255.0f)), 1, 255));
            cells[idx] = cell_word(Cell{options.cover_type, d, gr, 0});
            ++out.cells_covered;
        }
        if (!write_chunk(project, world, cx, cz, cells, error)) return false;
        ++out.chunks_written;
        out.trees_planted += chunk_planted;
    }
    return true;
}

}  // namespace jage::vegetation
