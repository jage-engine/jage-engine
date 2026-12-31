#include <cstddef>
#include <cstdio>
#include <numeric>

#include "edit_detail.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/profiler.hpp"

namespace jage::terrain {
namespace {
bool read_table(const std::string& path, std::vector<std::uint8_t>& bytes, core::json::Value& table, std::string& error) {
    if (!platform::read_file(path, bytes)) { error = "cannot read the layer table " + path; return false; }
    core::json::ParseError parse;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), table, parse) || table.find("layers") == nullptr ||
        table.find("layers")->type() != core::json::Type::Array) { error = path + ": not a layer table"; return false; }
    return true;
}
// A texture table's entries carry the world's indices: moved with a remap, the removed index's entry dropped.
bool remap_table(const std::string& path, const std::vector<std::uint32_t>& remap, std::uint32_t removed, StrokeEdit& edit, std::string& error) {
    std::vector<std::uint8_t> bytes;
    core::json::Value table;
    if (!read_table(path, bytes, table, error)) return false;
    core::json::Array kept;
    for (core::json::Value& entry : table.find("layers")->as_array()) {
        const core::json::Value* at = entry.find("index");
        if (at == nullptr || !at->is_number() || !(at->as_double() >= 0)) { error = path + ": a layer without an index"; return false; }
        const double index = at->as_double();
        if (index == static_cast<double>(removed)) continue;
        if (index < static_cast<double>(remap.size())) entry.set("index", core::json::Value(static_cast<std::int64_t>(remap[static_cast<std::size_t>(index)])));
        kept.push_back(std::move(entry));
    }
    table.set("layers", core::json::Value(std::move(kept)));
    return detail::file_diff(path, detail::json_bytes(table), edit, error);
}
}

bool prepare_layer_mask(const std::string& path, std::uint32_t index, std::optional<std::string_view> mask, std::optional<double> blend, std::optional<double> depth,
                        std::optional<double> level, LayerMaskSettings& result, StrokeEdit& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.layer.mask", "terrain");
    out = {}; result = {}; error.clear();
    FileDiff diff;
    core::json::Value table;
    if (!read_table(path, diff.before, table, error)) return false;
    core::json::Value* layer = nullptr;
    for (auto& entry : table.find("layers")->as_array()) {
        const auto* at = entry.find("index");
        if (!at || !at->is_number() || at->as_double() != static_cast<double>(index)) continue;
        if (layer) { error = path + ": duplicate terrain layer index " + std::to_string(index); return false; }
        layer = &entry;
    }
    const auto* albedo = layer ? layer->find("albedo") : nullptr;
    if (!albedo || albedo->type() != core::json::Type::String || albedo->as_string().empty() || index >= kCutQuad) {
        error = path + ": layer " + std::to_string(index) + " needs an albedo entry";
        return false;
    }
    const auto* old_blend = table.find("height_blend");
    const auto* old_depth = layer->find("depth");
    const auto* old_level = layer->find("level");
    const auto* old_mask = layer->find("mask");
    if (old_blend && !old_blend->is_number()) { error = path + ": height_blend must be a number"; return false; }
    if (old_depth && !old_depth->is_number()) { error = path + ": depth must be metres"; return false; }
    if (old_level && !old_level->is_number()) { error = path + ": level must be a mask height"; return false; }
    if (old_mask && old_mask->type() != core::json::Type::String) { error = path + ": mask must name an image"; return false; }
    const double current = old_blend ? old_blend->as_double() : 0, current_depth = old_depth ? old_depth->as_double() : 0, current_level = old_level ? old_level->as_double() : -1;
    result.height_blend = blend.value_or(current);
    result.depth = depth.value_or(current_depth);
    result.level = level.value_or(current_level);
    if (result.level < 0) result.level = -1;
    if (!(result.level <= 1)) { error = "level must be a mask height from 0 to 1, or below 0 for the image's mean"; return false; }
    if (!(result.depth >= 0 && result.depth <= 1)) { error = "depth must be metres from 0 to 1"; return false; }
    if (!(result.height_blend >= 0 && result.height_blend <= 1)) { error = "height_blend must be between 0 and 1"; return false; }
    if (old_mask) result.mask = old_mask->as_string();
    const bool change_mask = mask && (*mask != result.mask || (old_mask && mask->empty()));
    if (mask && !mask->empty()) {
        const platform::ResolvedRoot dir{std::string(platform::parent_path(path))};
        std::string file;
        if (!dir.inside(*mask, file, error)) return false;
        std::vector<std::uint8_t> bytes;
        assets::Image image;
        if (!platform::read_file(file, bytes) || !assets::decode_image(bytes, image, error) || image.format != assets::PixelFormat::RGBA8) {
            error = file + ": expected an 8-bit terrain mask image";
            return false;
        }
    }
    if (!change_mask && result.height_blend == current && result.depth == current_depth && result.level == current_level) return true;
    if (change_mask) {
        result.mask = *mask;
        if (result.mask.empty()) layer->erase("mask");
        else layer->set("mask", core::json::Value(result.mask));
    }
    if (result.height_blend != current) table.set("height_blend", core::json::Value(result.height_blend));
    if (result.depth != current_depth) {
        if (result.depth > 0) layer->set("depth", core::json::Value(result.depth));
        else layer->erase("depth");
    }
    if (result.level != current_level) {
        if (result.level >= 0) layer->set("level", core::json::Value(result.level));
        else layer->erase("level");
    }
    diff.path = path;
    diff.had_file = diff.has_file = true;
    diff.after = detail::json_bytes(table);
    out.files.push_back(std::move(diff));
    return true;
}

bool prepare_palette(const scene::Document& world, const PaletteEdit& palette, StrokeEdit& out, std::string& error,
                     const platform::ResolvedRoot* root, std::span<const std::string> tables) {
    JAGE_PROFILE_ZONE("terrain.palette", "terrain");
    out = {}; error.clear();
    const auto& terrain = world.terrain();
    const auto& grid = world.grid();
    if (world.kind() != scene::DocumentKind::World || !terrain.set) { error = "palette edits need a world with terrain"; return false; }
    if (!terrain.valid(error) || !grid.valid(error)) return false;
    const auto count = static_cast<std::uint32_t>(terrain.layers.size());
    auto next = terrain;
    std::vector<std::uint32_t> remap(count);
    std::iota(remap.begin(), remap.end(), 0u);
    if (palette.action == PaletteAction::Add || palette.action == PaletteAction::Rename) {
        if (palette.name.empty()) { error = "a terrain layer needs a nonempty name"; return false; }
    }
    if (palette.action == PaletteAction::Add) {
        if (count == 255) { error = "the terrain palette already has 255 entries"; return false; }
        next.layers.push_back(palette.name);
    } else if (palette.action == PaletteAction::Remove || palette.action == PaletteAction::Rename || palette.action == PaletteAction::Material) {
        if (palette.index >= count) { error = "layer is outside the world's terrain palette"; return false; }
        if (palette.action == PaletteAction::Rename) next.layers[palette.index] = palette.name;
        else if (palette.action == PaletteAction::Material) {
            if (next.layer_materials.size() <= palette.index) next.layer_materials.resize(palette.index + 1, 0);
            next.layer_materials[palette.index] = palette.material;
        } else {
            next.layers.erase(next.layers.begin() + static_cast<std::ptrdiff_t>(palette.index));
            if (palette.index < next.layer_materials.size()) next.layer_materials.erase(next.layer_materials.begin() + static_cast<std::ptrdiff_t>(palette.index));
            for (std::uint32_t i = palette.index + 1; i < count; ++i) remap[i] = i - 1;
        }
    } else if (palette.action == PaletteAction::Reorder) {
        if (palette.order.size() != count) { error = "order must name each old layer index exactly once"; return false; }
        std::vector<bool> seen(count, false);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t old = palette.order[i];
            if (old >= count || seen[old]) { error = "order must name each old layer index exactly once"; return false; }
            seen[old] = true; remap[old] = i; next.layers[i] = terrain.layers[old];
        }
        next.layer_materials.assign(count, 0);
        for (std::uint32_t i = 0; i < count; ++i) next.layer_materials[i] = palette.order[i] < terrain.layer_materials.size() ? terrain.layer_materials[palette.order[i]] : 0;
    } else { error = "unknown terrain palette action"; return false; }
    // trailing layers without a material leave the list, so a world whose layers name none writes none
    while (!next.layer_materials.empty() && next.layer_materials.back() == 0) next.layer_materials.pop_back();
    if (!next.valid(error)) return false;
    bool remapped = false;
    for (std::uint32_t i = 0; i < count; ++i) if (remap[i] != i) remapped = true;
    if (next.layers == terrain.layers && next.layer_materials == terrain.layer_materials && !remapped) return true;
    StrokeEdit edit;
    edit.samples = terrain.samples; edit.palette_before = terrain; edit.palette_after = next;
    core::json::Array names;
    for (const auto& name : next.layers) names.emplace_back(name);
    std::uint64_t used_quads = 0, used_tiles = 0;
    const std::uint32_t q = terrain.samples - 1;
    std::string chunks, world_file;
    if (!platform::checked_child(root, world.directory(), "chunks", chunks, error) || !platform::checked_child(root, world.directory(), world.file_name(), world_file, error)) return false;
    for (std::uint32_t z = 0; z < grid.count_z; ++z)
        for (std::uint32_t x = 0; x < grid.count_x; ++x) {
            if (palette.action != PaletteAction::Remove && !remapped) continue;
            std::string directory, heights;
            if (!platform::checked_child(root, chunks, grid.key_of(x, z), directory, error) || !platform::checked_child(root, directory, scene::kTerrainFile, heights, error)) return false;
            if (!platform::exists(heights)) continue;
            EditTile tile;
            if (!read_edit_tile(directory, terrain, grid, x, z, tile, error, root)) return false;
            std::vector<std::uint8_t> values = tile.paint;
            if (values.empty()) values.resize(static_cast<std::size_t>(q) * q, 0);
            if (palette.action == PaletteAction::Remove) {
                const auto used = static_cast<std::uint64_t>(std::count(values.begin(), values.end(), static_cast<std::uint8_t>(palette.index)));
                const auto soft = static_cast<std::uint64_t>(std::count_if(tile.blend.begin(), tile.blend.end(), [&](std::uint16_t v) { return (v >> 8) != 0 && (v & 0xFFu) == palette.index; }));
                used_quads += used + soft; if (used + soft != 0) ++used_tiles;
            }
            if (remapped) {
                for (auto& v : values) v = static_cast<std::uint8_t>(remap[v]);
                std::vector<std::uint16_t> blend = tile.blend;
                blend.resize(static_cast<std::size_t>(q) * q, 0);
                for (auto& v : blend) if ((v >> 8) != 0) v = static_cast<std::uint16_t>((v & 0xFF00u) | remap[v & 0xFFu]);
                detail::paint_diff(directory, q, tile, values, blend, edit);
            }
        }
    if (used_quads != 0) {
        error = "layer " + std::to_string(palette.index) + " is used by " + std::to_string(used_quads) + " quads in " + std::to_string(used_tiles) + " tiles";
        return false;
    }
    core::json::Value json = world.scene_json();
    json.find("terrain")->set("layers", core::json::Value(std::move(names)));
    if (next.layer_materials.empty()) json.find("terrain")->erase("layer_materials");
    else {
        core::json::Array materials;
        for (const std::uint64_t m : next.layer_materials) {
            char text[17] = {};
            if (m != 0) std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(m));
            materials.emplace_back(std::string(text));
        }
        json.find("terrain")->set("layer_materials", core::json::Value(std::move(materials)));
    }
    if (!detail::file_diff(world_file, detail::json_bytes(json), edit, error)) return false;
    if (remapped || palette.action == PaletteAction::Remove)
        for (const std::string& table : tables)
            if (!remap_table(table, remap, palette.action == PaletteAction::Remove ? palette.index : count, edit, error)) return false;
    out = std::move(edit);
    return true;
}
}  // namespace jage::terrain
