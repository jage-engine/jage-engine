#include "corridor_plants.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/vegetation/vegetation.hpp"

namespace jage::editor {

bool PlantCells::read(std::string_view world, const scene::WorldTerrain& block, const scene::WorldGrid& grid, const std::uint32_t r[4], std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("editor.corridor.plants", "editor");
    std::copy_n(r, 4, rect);
    quads = block.samples - 1;
    chunks.clear();
    words.assign(std::size_t{r[2] - r[0] + 1} * (r[3] - r[1] + 1), 0);
    const std::size_t wide = r[2] - r[0] + 1;
    std::string folder;
    if (!platform::checked_child(root, world, "chunks", folder, error)) return false;
    for (std::uint32_t cz = r[1] / quads; cz <= r[3] / quads; ++cz)
        for (std::uint32_t cx = r[0] / quads; cx <= r[2] / quads; ++cx) {
            Chunk c;
            c.x = cx; c.z = cz;
            std::string directory;
            if (!platform::checked_child(root, folder, grid.key_of(cx, cz), directory, error) || !platform::checked_child(root, directory, vegetation::kCellsFile, c.path, error)) return false;
            c.had_file = platform::exists(c.path);
            if (c.had_file && !platform::read_file(c.path, c.before)) { error = "cannot read " + c.path; return false; }
            if (c.had_file && !vegetation::check_cells(c.before, quads, 0, c.cells, error)) { error = c.path + ": " + error; return false; }
            if (!c.had_file) c.cells.assign(std::size_t{quads} * quads, 0);
            for (std::uint32_t z = std::max(r[1], cz * quads); z <= std::min(r[3], cz * quads + quads - 1); ++z)
                for (std::uint32_t x = std::max(r[0], cx * quads); x <= std::min(r[2], cx * quads + quads - 1); ++x)
                    words[(z - r[1]) * wide + (x - r[0])] = c.cells[std::size_t{z % quads} * quads + x % quads];
            chunks.push_back(std::move(c));
        }
    return true;
}

void PlantCells::add_to(terrain::StrokeEdit& edit) {
    const std::size_t wide = rect[2] - rect[0] + 1;
    for (Chunk& c : chunks) {
        std::vector<std::uint32_t> cells = c.cells;
        for (std::uint32_t z = std::max(rect[1], c.z * quads); z <= std::min(rect[3], c.z * quads + quads - 1); ++z)
            for (std::uint32_t x = std::max(rect[0], c.x * quads); x <= std::min(rect[2], c.x * quads + quads - 1); ++x)
                cells[std::size_t{z % quads} * quads + x % quads] = words[(z - rect[1]) * wide + (x - rect[0])];
        if (cells == c.cells) continue;
        terrain::FileDiff file;
        file.path = c.path;
        file.had_file = c.had_file;
        file.has_file = true;
        file.before = std::move(c.before);
        file.after = vegetation::cells_bytes(quads, cells);
        edit.files.push_back(std::move(file));
    }
}

}  // namespace jage::editor
