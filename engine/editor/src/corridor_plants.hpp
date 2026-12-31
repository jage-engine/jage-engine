#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/resolved_root.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/terrain/edit.hpp"

// The vegetation cells of a rectangle of quads across the chunks' files (manual 36, "Plants in the bed").
namespace jage::editor {

struct PlantCells {
    struct Chunk {
        std::uint32_t x = 0, z = 0;
        std::string path;
        bool had_file = false;
        std::vector<std::uint8_t> before;
        std::vector<std::uint32_t> cells;
    };
    std::uint32_t rect[4] = {0, 0, 0, 0};  // global quads x0 z0 x1 z1, inclusive
    std::uint32_t quads = 0;               // per chunk
    std::vector<Chunk> chunks;
    std::vector<std::uint32_t> words;      // of the rectangle, by rows

    [[nodiscard]] bool read(std::string_view world, const scene::WorldTerrain& block, const scene::WorldGrid& grid, const std::uint32_t r[4], std::string& error, const platform::ResolvedRoot* root);
    void add_to(terrain::StrokeEdit& edit);  // the files `words` changes
};

}  // namespace jage::editor
