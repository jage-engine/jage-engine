#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"

// The Terrain panel (manual 14, "Terrain panel"): the world's layers with their textures, and the objects whose ground moved.
namespace jage::editor {

// The layer a paint drag and the panel share.
struct TerrainLayerChoice final : CommandState {
    std::uint32_t layer = 0;
    std::vector<std::string> recent;  // layer names, the last painted first
    std::uint32_t changes = 0;        // moves with every choice, so the panel shows one made elsewhere
};
[[nodiscard]] TerrainLayerChoice& terrain_layer_choice(Session& s);
[[nodiscard]] std::string terrain_layer_name(Session& s, std::uint32_t layer);  // empty beyond the table
void choose_terrain_layer(Session& s, std::uint32_t layer);
void note_painted_layer(Session& s, std::uint32_t layer);  // into the recent ones

struct TerrainLayerRow {
    std::uint32_t index = 0;
    std::string name, texture;  // the albedo below assets/, empty without one
    bool favourite = false;
};
// The layers a search finds in their name, texture or index; without one favourites first, then the recent ones, then the table's order.
[[nodiscard]] std::vector<TerrainLayerRow> terrain_layer_rows(Session& s, std::string_view search, const std::vector<std::string>& favourites);

// Vegetation cells whose cover does not grow on the layer painted under them, in the chunks the scene view draws.
struct SuppressedRow { std::string chunk, layer_name; std::uint32_t type = 0, layer = 0, cells = 0; };
[[nodiscard]] std::vector<SuppressedRow> suppressed_cells(Session& s);
[[nodiscard]] std::uint64_t cells_grown(Session& s);  // the drawn cells' blocks grown so far, 0 without cells: moves with every regrow

[[nodiscard]] std::unique_ptr<Panel> make_terrain_panel();

}  // namespace jage::editor
