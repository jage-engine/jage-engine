#include <cmath>

#include "edit_detail.hpp"
#include "jage/core/profiler.hpp"

namespace jage::terrain {
bool prepare_quad_stroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                         const Stroke& stroke, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.quad_stroke", "terrain");
    out = {}; error.clear();
    if (!terrain.set) { error = "the world has no terrain block"; return false; }
    if (!terrain.valid(error) || !grid.valid(error) || !check_stroke(stroke, error)) return false;
    const bool paint = stroke.brush == Brush::Paint;
    if (!paint && stroke.brush != Brush::Hole) { error = "a quad stroke needs paint or hole"; return false; }
    if (paint && stroke.layer >= terrain.layers.size()) { error = "layer is outside the world's terrain palette"; return false; }
    const std::uint32_t q = terrain.samples - 1;
    const float spacing = static_cast<float>(grid.cell) / static_cast<float>(q);
    if (!std::isfinite(spacing) || spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    const double radius = static_cast<double>(stroke.radius) / static_cast<double>(spacing);
    const double min_x = std::ceil(stroke.x - radius - 0.5) - 1, max_x = std::floor(stroke.x + radius - 0.5) + 1;
    const double min_z = std::ceil(stroke.z - radius - 0.5) - 1, max_z = std::floor(stroke.z + radius - 0.5) + 1;
    const std::uint32_t last_x = grid.count_x * q - 1, last_z = grid.count_z * q - 1;
    if (max_x < 0 || max_z < 0 || min_x > last_x || min_z > last_z || min_x > max_x || min_z > max_z) {
        error = "stroke touches no global quads"; return false;
    }
    const auto bound = [](double v, std::uint32_t last) { return static_cast<std::uint32_t>(std::clamp(v, 0.0, static_cast<double>(last))); };
    const std::uint32_t x0 = bound(min_x, last_x), x1 = bound(max_x, last_x), z0 = bound(min_z, last_z), z1 = bound(max_z, last_z);
    std::string chunks;
    if (!platform::checked_child(root, world_directory, "chunks", chunks, error)) return false;
    struct Loaded { std::string directory; EditTile tile; std::vector<std::uint8_t> values; std::vector<std::uint16_t> blend; };
    std::map<std::uint32_t, Loaded> loaded;
    const std::uint8_t value = paint ? static_cast<std::uint8_t>(stroke.layer) : static_cast<std::uint8_t>(stroke.cut ? 1 : 0);
    for (std::uint32_t z = z0; z <= z1; ++z)
        for (std::uint32_t x = x0; x <= x1; ++x) {
            const float weight = paint ? quad_weight(stroke, x, z, spacing) : brush_quad(stroke, x, z, spacing) ? 1.0f : 0.0f;
            if (!(weight > 0)) continue;
            const std::uint32_t cx = x / q, cz = z / q, key = cz * grid.count_x + cx;
            auto it = loaded.find(key);
            if (it == loaded.end()) {
                Loaded tile;
                if (!platform::checked_child(root, chunks, grid.key_of(cx, cz), tile.directory, error)) return false;
                if (!read_edit_tile(tile.directory, terrain, grid, cx, cz, tile.tile, error, root)) return false;
                tile.values = paint ? tile.tile.paint : tile.tile.holes;
                if (tile.values.empty()) tile.values.resize(static_cast<std::size_t>(q) * q, 0);
                tile.blend = tile.tile.blend;
                if (paint) tile.blend.resize(static_cast<std::size_t>(q) * q, 0);
                it = loaded.emplace(key, std::move(tile)).first;
            }
            const std::size_t i = static_cast<std::size_t>(z % q) * q + x % q;
            if (!paint) { it->second.values[i] = value; continue; }
            const QuadLayers laid = lay_over(detail::quad_of(it->second.tile, i), value, weight);
            it->second.values[i] = laid.first;
            it->second.blend[i] = laid.blend;
        }
    StrokeEdit edit;
    edit.samples = terrain.samples;
    for (const auto& [key, tile] : loaded) {
        (void)key;
        if (paint) detail::paint_diff(tile.directory, q, tile.tile, tile.values, tile.blend, edit);
        else detail::quad_diff(tile.directory, EditLayer::Holes, q, tile.tile.holes, tile.values, edit);
    }
    out = std::move(edit);
    return true;
}
}  // namespace jage::terrain
