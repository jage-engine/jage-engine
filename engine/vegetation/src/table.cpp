#include <algorithm>
#include <iterator>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/vegetation/vegetation.hpp"

using VegetationClass = jage::vegetation::VegetationClass;
using VegetationPlant = jage::vegetation::VegetationPlant;
using VegetationPlantLevel = jage::vegetation::VegetationPlantLevel;
using VegetationCover = jage::vegetation::VegetationCover;
using VegetationTable = jage::vegetation::VegetationTable;
using VegetationTint = jage::vegetation::VegetationTint;
using VegetationContactShadows = jage::vegetation::VegetationContactShadows;

JAGE_ENUM(VegetationTint, {"Surface", 0}, {"LayerMean", 1});
JAGE_ENUM(VegetationContactShadows, {"Auto", 0}, {"On", 1}, {"Off", 2});
JAGE_STRUCT_IMPL(VegetationClass, 1) {
    JAGE_FIELD(material).doc("a graph material of the vegetation domain");
    JAGE_FIELD(arrays).doc("the graph's texture-array properties, one layer a plant; an empty name ends the list");
    JAGE_FIELD(array_texels).range(16, 4096).doc("the side of every array layer in texels, a power of two");
    JAGE_FIELD(tint).doc("Surface: the terrain under the root, LayerMean: the mean colour of its layer");
    JAGE_FIELD(contact_shadows).doc("whether the forward pass reads contact shadows; Auto: off for a two-sided cutout class");
}
JAGE_STRUCT_IMPL(VegetationPlantLevel, 1) {
    JAGE_FIELD(mesh).doc("the level's own mesh; an empty one ends the list");
    JAGE_FIELD(from).min(0).doc("metres at which it follows the level before; 0: where that one's triangles fall under four pixels");
    JAGE_FIELD(share).range(1, 256).doc("one of N places by rank, 8 for a clump that stands for eight");
}
JAGE_STRUCT_IMPL(VegetationPlant, 1) {
    JAGE_FIELD(name).doc("the plant's name in reports");
    JAGE_FIELD(class_row).range(0, 1022).doc("the class row it draws in");
    JAGE_FIELD(mesh).doc("any mesh asset; its first `levels` levels are the plant's keys");
    JAGE_FIELD(levels).range(1, 4).doc("mesh levels drawn, nearest first");
    JAGE_FIELD(min_height).min(0).doc("metres at growth 255, the smallest hashed size");
    JAGE_FIELD(max_height).min(0).doc("metres at growth 255, the greatest hashed size");
    JAGE_FIELD(mesh_height).min(0).doc("the mesh's own height in metres");
    JAGE_FIELD(sink).min(0).doc("metres the root lies below the ground");
    JAGE_FIELD(full).min(0).doc("metres to which every place is kept");
    JAGE_FIELD(reach).min(0).doc("metres to which it draws, at most 15/16 of a chunk's side");
    JAGE_FIELD(fade).min(0).doc("the last metres before the reach in which it shrinks");
    JAGE_FIELD(far_share).range(0, 1).doc("the share of places kept where the fade starts");
    JAGE_FIELD(wind).min(0).doc("sway strength");
    JAGE_FIELD(caster_reach).min(0).doc("metres to which it casts sun shadows, 0 none");
    JAGE_FIELD(variation).range(0, 1).doc("the graph's Value is 1 plus or minus this");
    JAGE_FIELD(lean).range(0, 1).doc("0 Upright: grows against gravity, its foot on the slope; 1: leans down the slope by its height, its foot level; what lies on the ground takes 0");
    JAGE_FIELD(textures).doc("one texture per class array, its layer");
    JAGE_FIELD(values).doc("the graph's eight plant values");
    JAGE_FIELD(sway_period).range(0, 20).doc("seconds of its own swing in the gusts; 0: 0.9 times the root of its height in metres");
    JAGE_FIELD(own_levels).inspector("table").doc("the levels after `mesh`, each with a mesh of its own; with one here `levels` does not count");
}
JAGE_STRUCT_IMPL(VegetationCover, 1) {
    JAGE_FIELD(places).range(1, 16).doc("places per cell");
    JAGE_FIELD(plants).doc("plant rows; a share of 0 ends the list");
    JAGE_FIELD(shares).doc("each plant's share of the places, summing to 1 at most");
    JAGE_FIELD(layers).doc("the world layers it grows on, layer i at bit i % 32 of word i / 32; all 0: every layer");
}
JAGE_STRUCT_IMPL(VegetationTable, 1) {
    JAGE_FIELD(wavelength).min(0).doc("metres of the wind's wave");
    JAGE_FIELD(gust_share).range(0, 1).doc("the gust's share of the sway");
    JAGE_FIELD(classes).doc("graph materials of the vegetation domain, one indirect draw each");
    JAGE_FIELD(plants).doc("meshes with their levels, heights, range, wind and textures");
    JAGE_FIELD(covers).doc("cell type t reads row t - 1: places and up to 7 plants with shares");
}

namespace jage::vegetation {

namespace {

bool finite_all(std::initializer_list<float> values) {
    for (const float v : values) if (!std::isfinite(v)) return false;
    return true;
}

std::string plant_name(const VegetationTable& t, std::size_t p) {
    const std::string_view n = schema::intern_text(t.plants[p].name);
    return "plant " + std::to_string(p) + (n.empty() ? std::string() : " (" + std::string(n) + ")");
}

std::string array_name(const VegetationClass& c, std::uint32_t a) {
    const std::string_view n = schema::intern_text(c.arrays[a]);
    return n.empty() ? "array " + std::to_string(a) : std::string(n);
}

// The levels with a mesh of their own: no gap, each a share of at most the one before, given distances that rise and stay within the reach.
bool check_own_levels(const VegetationPlant& v, const std::string& name, CompiledPlant& o, std::string& error) {
    std::uint32_t count = 0;
    float from = 0;
    std::uint16_t share = 1;
    for (std::uint32_t i = 0; i + 1 < kMaxLevels; ++i) {
        const VegetationPlantLevel& l = v.own_levels[i];
        const std::string level = name + "'s level " + std::to_string(i + 1);
        if (l.empty()) {
            if (l.from != 0 || l.share != 1) { error = level + " has a distance or a share and no mesh"; return false; }
            continue;
        }
        if (count != i) { error = level + " has a mesh and level " + std::to_string(i) + " has none"; return false; }
        if (!std::isfinite(l.from) || l.from < 0 || (l.from > 0 && (l.from <= from || l.from >= v.reach))) { error = level + " starts at " + std::to_string(l.from) + " m, expected 0 or more than the level before and less than the reach"; return false; }
        if (l.share < share || l.share > 256) {
            error = level + " has share " + std::to_string(l.share) + ", expected one of N with N from " + std::to_string(share) + " to 256";
            return false;
        }
        if (l.from > 0) from = l.from;
        share = l.share;
        ++count;
    }
    if (count == 0) return true;
    o.own = true;
    o.levels = static_cast<std::uint8_t>(count + 1);
    return true;
}

}  // namespace

std::vector<std::uint64_t> drawn_meshes(const Table& table) {
    std::vector<std::uint64_t> out;
    for (const KeyMesh& k : table.key_meshes) if (std::find(out.begin(), out.end(), k.mesh) == out.end()) out.push_back(k.mesh);
    return out;
}

std::uint32_t mesh_levels(const Table& table, std::uint64_t mesh) noexcept {
    std::uint32_t levels = 0;
    for (const KeyMesh& k : table.key_meshes) if (k.mesh == mesh) levels = std::max(levels, k.level + 1);
    return levels;
}

bool compile_table(const VegetationTable& t, double chunk_side, Table& out, std::string& error) {
    out = Table{};
    out.source = t;
    if (!finite_all({t.wavelength, t.gust_share}) || !(t.wavelength > 0) || t.gust_share < 0 || t.gust_share > 1) { error = "the wind's wavelength or gust share is out of range"; return false; }
    if (t.classes.size() == 0) { error = "the table has no class"; return false; }
    if (t.classes.size() > kMaxPlants) { error = std::to_string(t.classes.size()) + " classes, at most " + std::to_string(kMaxPlants); return false; }
    if (t.plants.size() > kMaxPlants) { error = std::to_string(t.plants.size()) + " plants, at most " + std::to_string(kMaxPlants); return false; }
    if (t.covers.size() > kMaxCovers) { error = std::to_string(t.covers.size()) + " covers, at most " + std::to_string(kMaxCovers); return false; }
    std::vector<std::uint32_t> arrays(t.classes.size(), 0);
    for (std::size_t c = 0; c < t.classes.size(); ++c) {
        const VegetationClass& k = t.classes[c];
        if (k.material.id == 0) { error = "class " + std::to_string(c) + " names no material"; return false; }
        while (arrays[c] < kClassArrays && !k.arrays[arrays[c]].empty()) ++arrays[c];
        for (std::uint32_t a = arrays[c]; a < kClassArrays; ++a)
            if (!k.arrays[a].empty()) { error = "class " + std::to_string(c) + " names array " + std::to_string(a) + " after an empty one"; return false; }
        if (k.array_texels < 16 || k.array_texels > 4096 || (k.array_texels & (k.array_texels - 1)) != 0) { error = "class " + std::to_string(c) + "'s array side " + std::to_string(k.array_texels) + " is no power of two from 16 to 4096"; return false; }
    }
    const double limit = chunk_side * 15.0 / 16.0;
    out.layers.assign(t.classes.size() * kClassArrays, {});
    out.plants.resize(t.plants.size());
    for (std::size_t p = 0; p < t.plants.size(); ++p) {
        const VegetationPlant& v = t.plants[p];
        CompiledPlant& o = out.plants[p];
        const std::string name = plant_name(t, p);
        if (v.class_row >= t.classes.size()) { error = name + " names class " + std::to_string(v.class_row) + ", the table has " + std::to_string(t.classes.size()); return false; }
        if (v.mesh.id == 0) { error = name + " names no mesh"; return false; }
        if (v.levels < 1 || v.levels > kMaxLevels) { error = name + " draws " + std::to_string(v.levels) + " levels, expected 1 to 4"; return false; }
        if (!finite_all({v.min_height, v.max_height, v.mesh_height, v.sink, v.full, v.reach, v.fade, v.far_share, v.wind, v.caster_reach, v.variation, v.lean, v.sway_period})) { error = name + " holds a value that is not finite"; return false; }
        for (const float g : v.values) if (!std::isfinite(g)) { error = name + " holds a graph value that is not finite"; return false; }
        if (!(v.min_height > 0) || v.max_height < v.min_height || !(v.mesh_height > 0) || v.sink < 0) { error = name + "'s heights are not 0 < least <= greatest with a mesh height above 0"; return false; }
        if (!(v.reach > 0) || v.full < 0 || v.full > v.reach || v.fade < 0 || v.fade > v.reach || v.far_share < 0 || v.far_share > 1) { error = name + "'s range is not 0 <= full <= reach, 0 <= fade <= reach, a far share of 0 to 1"; return false; }
        if (v.wind < 0 || v.caster_reach < 0 || v.caster_reach > v.reach || v.variation < 0 || v.variation >= 1) { error = name + "'s wind, caster reach (at most its reach) or variation (below 1) is out of range"; return false; }
        if (v.lean < 0 || v.lean > 1) { error = name + "'s lean is not 0 to 1"; return false; }
        if (v.sway_period < 0 || v.sway_period > 20) { error = name + "'s sway period is not 0 to 20 seconds"; return false; }
        if (chunk_side > 0 && static_cast<double>(v.reach) > limit) { error = name + " reaches " + std::to_string(v.reach) + " m, at most " + std::to_string(limit) + " m (15/16 of a chunk's side)"; return false; }
        o.class_row = v.class_row;
        o.levels = v.levels;
        if (!check_own_levels(v, name, o, error)) return false;
        o.first_key = static_cast<std::uint16_t>(out.keys);
        out.keys += o.levels;
        for (std::uint32_t l = 0; l < o.levels; ++l) out.key_meshes.push_back(o.own && l > 0 ? KeyMesh{v.own_levels[l - 1].mesh.id, 0} : KeyMesh{v.mesh.id, l});
        if (out.keys > kMaxKeys) { error = name + " takes the keys past " + std::to_string(kMaxKeys) + " (" + std::to_string(out.keys) + " requested, a key is one mesh level of a plant)"; return false; }
        out.greatest_reach = std::max(out.greatest_reach, v.reach);
        const VegetationClass& k = t.classes[v.class_row];
        for (std::uint32_t a = 0; a < kClassArrays; ++a) {
            if (a >= arrays[v.class_row]) {
                if (v.textures[a].id != 0) { error = name + " gives a texture for array " + std::to_string(a) + ", which its class does not declare"; return false; }
                continue;
            }
            if (v.textures[a].id == 0) { error = name + " gives no texture for its class's " + array_name(k, a); return false; }
            std::vector<std::uint64_t>& list = out.layers[static_cast<std::size_t>(v.class_row) * kClassArrays + a];
            auto it = std::find(list.begin(), list.end(), v.textures[a].id);
            if (it == list.end()) {
                if (list.size() == kMaxLayers) { error = "class " + std::to_string(v.class_row) + "'s " + array_name(k, a) + " takes its " + std::to_string(kMaxLayers + 1) + "th layer at " + name + ", at most " + std::to_string(kMaxLayers); return false; }
                list.push_back(v.textures[a].id);
                it = list.end() - 1;
            }
            o.layer[a] = static_cast<std::uint16_t>(it - list.begin());
        }
    }
    out.covers.resize(t.covers.size());
    for (std::size_t c = 0; c < t.covers.size(); ++c) {
        const VegetationCover& v = t.covers[c];
        CompiledCover& o = out.covers[c];
        const std::string name = "cover " + std::to_string(c + 1);
        if (v.places < 1 || v.places > kMaxPlaces) { error = name + " has " + std::to_string(v.places) + " places a cell, expected 1 to " + std::to_string(kMaxPlaces); return false; }
        o.places = v.places;
        double sum = 0;
        bool ended = false;
        for (std::uint32_t i = 0; i < kCoverPlants; ++i) {
            if (!std::isfinite(v.shares[i]) || v.shares[i] < 0) { error = name + "'s share " + std::to_string(i) + " is not a number of 0 or more"; return false; }
            if (v.shares[i] == 0) { ended = true; continue; }
            if (ended) { error = name + " gives plant " + std::to_string(i) + " a share after a share of 0"; return false; }
            if (v.plants[i] >= t.plants.size()) { error = name + " names plant " + std::to_string(v.plants[i]) + ", the table has " + std::to_string(t.plants.size()); return false; }
            sum += static_cast<double>(v.shares[i]);
            if (sum > 1.000001) { error = name + "'s shares sum past 1"; return false; }
            o.plant[o.count] = v.plants[i];
            o.cumulative[o.count] = core::saturate_cast<std::uint16_t>(std::round(std::min(sum, 1.0) * 65535.0));
            ++o.count;
        }
        out.max_places = std::max<std::uint32_t>(out.max_places, o.count != 0 ? o.places : 0u);
        if ((v.layers[kLayerMaskWords - 1] >> 31) != 0) { error = name + " names layer 255, the hole mark, which no cover grows on"; return false; }
        const bool masked = std::any_of(std::begin(v.layers), std::end(v.layers), [](std::uint32_t w) { return w != 0; });
        for (std::uint32_t i = 0; i < kLayerMaskWords; ++i) o.layers[i] = masked ? v.layers[i] : 0xFFFFFFFFu;
    }
    out.digest = core::sha256(core::json::write(table_to_json(t)));
    return true;
}

bool cover_grows_on(const Table& table, std::uint32_t type, std::uint32_t layer) noexcept {
    if (type == 0 || type > table.covers.size() || layer >= 255) return false;
    return ((table.covers[type - 1].layers[layer / 32] >> (layer % 32)) & 1u) != 0;
}

bool table_from_json(const core::json::Value& v, VegetationTable& out, std::string& error) {
    const schema::Type* type = schema::find_type("VegetationTable");
    if (type == nullptr) { error = "the VegetationTable type is not registered"; return false; }
    if (v.type() != core::json::Type::Object) { error = "the table is no JSON object"; return false; }
    out = VegetationTable{};
    std::vector<schema::Issue> issues;
    // a row names the levels it has, the schema wants every place of the list
    core::json::Value padded;
    if (const core::json::Value* plants = v.find("plants"); plants != nullptr && plants->type() == core::json::Type::Array)
        for (std::size_t i = 0; i < plants->as_array().size(); ++i) {
            const core::json::Value* own = plants->as_array()[i].type() == core::json::Type::Object ? plants->as_array()[i].find("own_levels") : nullptr;
            if (own == nullptr || own->type() != core::json::Type::Array) continue;
            const std::size_t levels = own->as_array().size() + 1;
            if (levels > kMaxLevels) { error = "plant " + std::to_string(i) + " has " + std::to_string(levels) + " levels, at most " + std::to_string(kMaxLevels); return false; }
            for (const auto& entry : own->as_array()) {
                if (entry.type() != core::json::Type::Object) continue;
                if (entry.find("class_row") || entry.find("material")) { error = "plant " + std::to_string(i) + " draws all levels with its material class"; return false; }
                if (const auto* n = entry.find("share"); n && (!n->is_number() || n->as_double() < 1 || n->as_double() > 256 || std::floor(n->as_double()) != n->as_double())) {
                    error = "plant " + std::to_string(i) + " needs share as one of N, a whole number from 1 to 256";
                    return false;
                }
            }
            if (levels == kMaxLevels) continue;
            if (padded.type() != core::json::Type::Object) padded = v;
            padded.find("plants")->as_array()[i].find("own_levels")->as_array().resize(kMaxLevels - 1, core::json::Value(core::json::Object{}));
        }
    const bool ok = schema::from_json(*type, padded.type() == core::json::Type::Object ? padded : v, &out, issues, scene::scene_ref_codec());
    for (const schema::Issue& i : issues)
        if (i.error) { error = (i.field.empty() ? i.type : i.field) + ": " + i.message; return false; }
    if (!ok) { error = "the table does not read"; return false; }
    // a table from before the field keeps the look it was drawn with
    if (const core::json::Value* plants = v.find("plants"); plants != nullptr && plants->type() == core::json::Type::Array)
        for (std::size_t i = 0; i < std::min(plants->as_array().size(), out.plants.size()); ++i)
            if (const core::json::Value& p = plants->as_array()[i]; p.type() == core::json::Type::Object && p.find("lean") == nullptr) out.plants[i].lean = 1;
    return true;
}

core::json::Value table_to_json(const VegetationTable& t, bool whole) {
    const schema::Type* type = schema::find_type("VegetationTable");
    if (type == nullptr) return {};
    core::json::Value out = schema::to_json(*type, &t, scene::scene_ref_codec());
    if (whole) return out;
    core::json::Value* plants = out.find("plants");
    for (std::size_t i = 0; plants != nullptr && i < plants->as_array().size() && i < t.plants.size(); ++i) {
        const VegetationPlantLevel* own = t.plants[i].own_levels;
        std::size_t n = kMaxLevels - 1;
        while (n && own[n - 1].empty() && own[n - 1].from == 0 && own[n - 1].share == 1) --n;
        core::json::Value& row = plants->as_array()[i];
        if (n == 0) std::erase_if(row.as_object(), [](const auto& e) { return e.first == "own_levels"; });
        else if (auto* levels = row.find("own_levels")) levels->as_array().resize(n);
    }
    return out;
}

bool load_world_table(const scene::Project& project, const scene::Document& world, std::string_view world_dir, Table& out, bool& present, std::string& error) {
    present = !world.vegetation_table().empty();
    out = Table{};
    if (!present) return true;
    std::string path, text;
    if (!project.below(world_dir, world.vegetation_table(), path, error)) { error = "the vegetation table " + world.vegetation_table() + ": " + error; return false; }
    if (!platform::read_text(path, text)) { error = "the vegetation table " + world.vegetation_table() + " does not read"; return false; }
    core::json::Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = world.vegetation_table() + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    VegetationTable t;
    if (!table_from_json(v, t, error)) { error = world.vegetation_table() + ": " + error; return false; }
    if (!compile_table(t, world.grid().cell, out, error)) { error = world.vegetation_table() + ": " + error; return false; }
    return true;
}

}  // namespace jage::vegetation
