#include <cstring>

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

}  // namespace jage::vegetation
