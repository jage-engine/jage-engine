#pragma once
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <set>

#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::terrain::detail {
inline void include(SampleRect& r, std::uint32_t x, std::uint32_t z, bool first) {
    if (first) r = {x, z, x + 1, z + 1};
    else {
        r.x0 = std::min(r.x0, x); r.z0 = std::min(r.z0, z);
        r.x1 = std::max(r.x1, x + 1); r.z1 = std::max(r.z1, z + 1);
    }
}
// What a sample's sculpt may become over its base: finite, and a height the world's grid holds.
inline bool sculpt_fits(const scene::WorldTerrain& terrain, float base, float after) {
    const float height = after == 0 ? base : base + after;
    return std::isfinite(after) && after != FLT_MAX && std::isfinite(height) && height != FLT_MAX &&
           static_cast<double>(height) >= terrain.base - terrain.quantum * 0.5 && static_cast<double>(height) <= terrain.base + terrain.quantum * 65535.5;
}
inline void sculpt_diff(std::string directory, const SampleRect& region, const Sculpt& before, Sculpt& after, StrokeEdit& edit) {
    after.prune();
    TileDiff diff;
    diff.directory = std::move(directory);
    diff.region = region;
    diff.before_hash = core::sha256(sculpt_bytes(before));
    diff.after_hash = core::sha256(sculpt_bytes(after));
    std::set<std::uint32_t> blocks;
    for (const auto& b : before.blocks) blocks.insert(b.first);
    for (const auto& b : after.blocks) blocks.insert(b.first);
    for (const std::uint32_t index : blocks) {
        const auto a = before.blocks.find(index);
        const auto b = after.blocks.find(index);
        const bool had = a != before.blocks.end(), has = b != after.blocks.end();
        if (had && has && a->second == b->second) continue;
        BlockDiff block;
        block.index = index; block.had_before = had; block.has_after = has;
        if (had) block.before = a->second;
        if (has) block.after = b->second;
        diff.blocks.push_back(std::move(block));
    }
    edit.tiles.push_back(std::move(diff));
}
inline std::vector<std::uint8_t> quad_bytes(EditLayer, std::uint32_t q, const std::vector<std::uint16_t>& v) { return scene::blend_bytes(q, v); }
inline std::vector<std::uint8_t> quad_bytes(EditLayer layer, std::uint32_t q, const std::vector<std::uint8_t>& v) { return layer == EditLayer::Paint ? scene::paint_bytes(q, v) : scene::holes_bytes(q, v); }
template <typename T>
void quad_diff(std::string directory, EditLayer layer, std::uint32_t q, const std::vector<T>& before, const std::vector<T>& after, StrokeEdit& edit) {
    TileDiff diff;
    diff.directory = std::move(directory); diff.layer = layer;
    diff.had_file = !before.empty();
    diff.has_file = layer == EditLayer::Paint || std::any_of(after.begin(), after.end(), [](T v) { return v != 0; });
    for (std::size_t i = 0; i < after.size(); ++i) {
        const T old = before.empty() ? T{0} : before[i];
        if (old == after[i]) continue;
        const auto index = static_cast<std::uint32_t>(i);
        include(diff.region, index % q, index / q, diff.quads.empty());
        diff.quads.push_back({index, old, after[i]});
    }
    if (diff.quads.empty()) return;
    const auto bytes = [layer, q](const std::vector<T>& v, bool present) { return present ? quad_bytes(layer, q, v) : std::vector<std::uint8_t>{}; };
    diff.before_hash = core::sha256(bytes(before, diff.had_file));
    diff.after_hash = core::sha256(bytes(after, diff.has_file));
    edit.changed += diff.quads.size();
    edit.tiles.push_back(std::move(diff));
}
// Both files of a tile's paint; a quad that changes in both counts once.
inline void paint_diff(const std::string& directory, std::uint32_t q, const EditTile& before, const std::vector<std::uint8_t>& paint, const std::vector<std::uint16_t>& blend, StrokeEdit& edit) {
    quad_diff(directory, EditLayer::Paint, q, before.paint, paint, edit);
    quad_diff(directory, EditLayer::Blend, q, before.blend, blend, edit);
    for (std::size_t i = 0; i < paint.size() && i < blend.size(); ++i)
        if (paint[i] != (before.paint.empty() ? std::uint8_t{0} : before.paint[i]) && blend[i] != (before.blend.empty() ? std::uint16_t{0} : before.blend[i])) --edit.changed;
}
inline QuadLayers quad_of(const EditTile& t, std::size_t i) { return {t.paint.empty() ? std::uint8_t{0} : t.paint[i], t.blend.empty() ? std::uint16_t{0} : t.blend[i]}; }
inline bool file_diff(std::string path, std::vector<std::uint8_t> after, StrokeEdit& edit, std::string& error) {
    FileDiff diff;
    diff.path = std::move(path); diff.has_file = true;
    diff.had_file = platform::exists(diff.path);
    if (diff.had_file && !platform::read_file(diff.path, diff.before)) { error = "cannot read " + diff.path; return false; }
    diff.after = std::move(after);
    if (!diff.had_file || diff.before != diff.after) edit.files.push_back(std::move(diff));
    return true;
}
inline std::vector<std::uint8_t> json_bytes(const core::json::Value& value) {
    const std::string text = core::json::write(value) + "\n";
    return {text.begin(), text.end()};
}
}

JAGE_FP_STRICT_END
