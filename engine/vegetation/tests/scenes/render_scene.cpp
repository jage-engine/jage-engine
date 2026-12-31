#include <algorithm>
#include <cmath>

#include "render_scene.hpp"
#include "drawn_meadow.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scene/components.hpp"

namespace jage::vegetation::scene_detail {
namespace rn = renderer;

namespace {

// Two crossed cards one metre tall and half a metre wide, the root at the origin
assets::MeshPrimitive card_mesh() {
    assets::MeshPrimitive m;
    m.name = "vegetation-card";
    const float w = 0.25f;
    const schema::Vec3 corners[2][2] = {{{-w, 0, 0}, {w, 0, 0}}, {{0, 0, -w}, {0, 0, w}}};
    for (int c = 0; c < 2; ++c) {
        const schema::Vec3 a = corners[c][0], b = corners[c][1];
        const schema::Vec3 n = c == 0 ? schema::Vec3{0, 0, 1} : schema::Vec3{1, 0, 0};
        const schema::Vec3 t = unit({b.x - a.x, 0, b.z - a.z});
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        m.positions.push_back({a.x, 0, a.z}); m.positions.push_back({b.x, 0, b.z}); m.positions.push_back({b.x, 1, b.z}); m.positions.push_back({a.x, 1, a.z});
        for (int i = 0; i < 4; ++i) { m.normals.push_back({n.x, n.y, n.z}); m.tangents.push_back({t.x, t.y, t.z, 1}); }
        m.uv0.push_back({0, 1}); m.uv0.push_back({1, 1}); m.uv0.push_back({1, 0}); m.uv0.push_back({0, 0});
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    m.bounds_min = {-w, 0, -w};
    m.bounds_max = {w, 1, w};
    return m;
}

// A card of n x n quads a face: the levels of a project plant halve it, each switching in at half the screen fraction of the one before
assets::MeshPrimitive grid_card(std::uint32_t n, float w = 0.25f) {
    assets::MeshPrimitive m;
    m.name = "vegetation-grid-card";
    for (int c = 0; c < 2; ++c) {
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        for (std::uint32_t y = 0; y <= n; ++y)
            for (std::uint32_t x = 0; x <= n; ++x) {
                const float u = static_cast<float>(x) / static_cast<float>(n), v = static_cast<float>(y) / static_cast<float>(n);
                const float a = -w + 2.0f * w * u;
                if (c == 0) { m.positions.push_back({a, v, 0}); m.normals.push_back({0, 0, 1}); m.tangents.push_back({1, 0, 0, 1}); }
                else { m.positions.push_back({0, v, a}); m.normals.push_back({1, 0, 0}); m.tangents.push_back({0, 0, 1, 1}); }
                m.uv0.push_back({u, 1.0f - v});
            }
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x) {
                const std::uint32_t i = base + y * (n + 1) + x;
                m.indices.insert(m.indices.end(), {i, i + 1, i + n + 2, i, i + n + 2, i + n + 1});
            }
    }
    m.bounds_min = {-w, 0, -w};
    m.bounds_max = {w, 1, w};
    return m;
}

// The classes' graphs: the ground tint as the base colour, or a Lit card clipped by its array layer's alpha
constexpr std::string_view kTintGraph = R"({"format": "jage-shadergraph", "version": 1, "name": "VegetationTint", "kind": "shader",
 "target": {"material": "unlit", "surface": "opaque", "render_face": "both", "cast_shadows": true},
 "properties": [], "fragment_blocks": ["b_base"],
 "nodes": [{"id": "b_base", "kind": "Block", "position": [320.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
           {"id": "n_veg", "kind": "VegetationInstance", "position": [0.0, 0.0]}],
 "edges": [{"from": ["n_veg", 2], "to": ["b_base", 0]}]})";
constexpr std::string_view kCardGraph = R"({"format": "jage-shadergraph", "version": 1, "name": "VegetationCard", "kind": "shader",
 "target": {"material": "lit", "surface": "opaque", "render_face": "both", "alpha_clip": true, "alpha_to_mask": true, "cast_shadows": true},
 "properties": [{"id": "p_leaves", "name": "Leaves", "reference": "_Leaves", "type": "texture2d_array"}],
 "fragment_blocks": ["b_base", "b_alpha"],
 "nodes": [{"id": "b_base", "kind": "Block", "position": [480.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
           {"id": "b_alpha", "kind": "Block", "position": [480.0, 80.0], "settings": {"descriptor": "SurfaceDescription.Alpha"}},
           {"id": "n_veg", "kind": "VegetationInstance", "position": [0.0, 0.0]},
           {"id": "n_leaves", "kind": "Property", "position": [0.0, 160.0], "settings": {"property": "p_leaves"}},
           {"id": "n_sample", "kind": "SampleTexture2DArray", "position": [240.0, 120.0]}],
 "edges": [{"from": ["n_veg", 2], "to": ["b_base", 0]}, {"from": ["n_leaves", 0], "to": ["n_sample", 1]}, {"from": ["n_veg", 5], "to": ["n_sample", 8]},
           {"from": ["n_sample", 7], "to": ["b_alpha", 0]}]})";

// A blade's coverage: a tapering stem whose alpha falls off at its edge, so a coarse mip keeps a thin silhouette only by coverage
assets::Image blade(std::uint32_t seed) {
    assets::Image img;
    img.width = img.height = 64;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels.assign(64 * 64 * 4, 0);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const float v = static_cast<float>(y) / 63.0f, u = (static_cast<float>(x) + 0.5f) / 64.0f - 0.5f;
            const float half = 0.06f + 0.05f * v + 0.01f * static_cast<float>(seed % 3);
            const float a = std::clamp((half - std::fabs(u)) * 64.0f + 0.5f, 0.0f, 1.0f);
            std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4];
            p[0] = 90; p[1] = 160; p[2] = 60; p[3] = static_cast<std::uint8_t>(a * 255.0f);
        }
    return img;
}

}  // namespace

std::vector<std::uint32_t> meadow_cells(const MeadowOptions& o, std::uint32_t quads) {
    std::vector<std::uint32_t> cells(static_cast<std::size_t>(quads) * quads);
    for (std::uint32_t z = 0; z < quads; ++z)
        for (std::uint32_t x = 0; x < quads; ++x) {
            const std::uint32_t cover = o.classes == 0 ? 0u : 1u + std::min(x * o.classes / quads, o.classes - 1);
            cells[static_cast<std::size_t>(z) * quads + x] = cell_word(Cell{static_cast<std::uint8_t>(cover), o.density, 255, static_cast<std::uint8_t>(o.still ? kStillBit : 0u)});
        }
    return cells;
}

float ground_height(const Meadow& m, float x, float z) {
    const jage::scene::WorldGrid& g = m.tiles.grid();
    const jage::scene::WorldTerrain& t = m.tiles.terrain();
    const double ux = (static_cast<double>(x) - g.origin_x) / g.cell, uz = (static_cast<double>(z) - g.origin_z) / g.cell;
    const auto cx = static_cast<std::uint32_t>(std::clamp(ux, 0.0, static_cast<double>(g.count_x) - 1e-6)), cz = static_cast<std::uint32_t>(std::clamp(uz, 0.0, static_cast<double>(g.count_z) - 1e-6));
    const terrain::RenderTile* tile = m.terrain != nullptr ? m.terrain->tile(cx, cz) : nullptr;
    if (tile == nullptr) return 0;
    const double quads = tile->samples - 1;
    const int sx = static_cast<int>(std::clamp((ux - cx) * quads, 0.0, quads)), sz = static_cast<int>(std::clamp((uz - cz) * quads, 0.0, quads));
    return static_cast<float>(t.base + tile->code(sx, sz) * t.quantum);
}

void look_over(Meadow& m, float ex, float ez, float above, float tx, float tz) {
    aim(m.stage, {ex, ground_height(m, ex, ez) + above, ez}, {tx, ground_height(m, tx, tz), tz});
}

BakeSources meadow_sources(rn::Renderer& r, const MeadowOptions& o) {
    if (r.bound_mesh(kMeadowMesh) == 0) r.bind_mesh(kMeadowMesh, r.meshes().add_primitive("vegetation/card", o.card_width > 0 ? grid_card(16, o.card_width * 0.5f) : card_mesh()));
    BakeSources src;
    const bool cards = o.cards, lit = o.lit, bend = o.bend, through = o.through, pulse = o.pulse;
    src.material = [cards, lit, bend, through, pulse, response = std::string(o.response)](std::uint64_t, core::json::Value& json, shadergraph::Graph& graph, std::string& reference, std::string& assets_dir, std::string& why) {
        core::json::Value g;
        core::json::ParseError pe;
        std::string text(cards ? kCardGraph : kTintGraph);
        if (bend && !cards) text.replace(text.find("\"n_veg\", 2"), 10, "\"n_veg\", 17");
        if (through && !cards) {
            const std::string_view edge = R"({"from": ["n_veg", 2], "to": ["b_base", 0]})", nodes = R"("nodes": [)";
            text.replace(text.find(edge), edge.size(), R"({"from": ["n_veg", 2], "to": ["n_add", 0]}, {"from": ["n_colour", 0], "to": ["n_add", 1]}, {"from": ["n_add", 2], "to": ["b_base", 0]})");
            text.insert(text.find(nodes) + nodes.size(), R"({"id": "n_colour", "kind": "VertexColor", "position": [0.0, 80.0]}, {"id": "n_add", "kind": "CustomFunction", "position": [160.0, 0.0], "settings": {"function": "VegetationThrough", "source_type": "string",
 "inputs": [{"id": 0, "name": "Tint", "type": "vector3"}, {"id": 1, "name": "Colour", "type": "vector4"}], "outputs": [{"id": 2, "name": "Out", "type": "vector3"}], "body": "Out = Tint + float3(0.20, 0.24, 0.08) * (Colour.r * Colour.r * Colour.r);"}}, )");
        }
        if (lit && !cards) text.replace(text.find("\"unlit\""), 7, "\"lit\"");
        if (cards && pulse) {
            const std::string_view leaves = R"(["n_sample", 7])", veg = R"({"id": "n_veg",)";
            text.replace(text.find(leaves), leaves.size(), R"(["n_time", 1])");
            text.insert(text.find(veg), R"({"id": "n_time", "kind": "Time", "position": [0.0, 80.0]}, )");
        }
        if (!core::json::parse(text, g, pe)) { why = "the meadow's graph does not parse"; return false; }
        if (!graph.from_json(g, why)) return false;
        json = core::json::Value(core::json::Object{{"shader", core::json::Value("ShaderGraph")}});
        if (!response.empty()) { json.as_object().emplace_back("temporal_response", core::json::Value(response)); json.as_object().emplace_back("reactive_scale", core::json::Value(0.25)); }
        reference = cards ? "vegetation/card.shadergraph.json" : "vegetation/tint.shadergraph.json";
        assets_dir.clear();
        return true;
    };
    const bool preserve = o.preserve_coverage;
    src.texture = [preserve](std::uint64_t id, assets::Image& image, PlantTexture& import, std::string&) {
        image = blade(static_cast<std::uint32_t>(id & 0xFF));
        import.mips.preserve_coverage = preserve;
        import.mips.alpha_cutoff = 0.5f;
        return true;
    };
    return src;
}

assets::MeshBlob card_levels(std::uint32_t levels) {
    assets::MeshBlob blob;
    for (std::uint32_t l = 0; l < levels; ++l) {
        assets::LodLevel& level = blob.lods.emplace_back();
        level.mesh = grid_card(16u >> l);
        level.screen_fraction = 1.0f / static_cast<float>(1u << l);
    }
    return blob;
}

bool build_meadow(rn::Renderer& r, const MeadowOptions& o, Meadow& out, std::string& error) {
    const std::uint32_t kSamples = 129, kCell = o.chunk_side;
    if (o.occlusion_view.empty()) {
        if (!out.tiles.open_synthetic(o.chunks, o.chunks, kCell, kSamples, 7, error, o.layers)) return false;
    } else {
        scene::WorldTerrain wt;
        wt.set = true; wt.samples = kSamples; wt.quantum = 1.0 / 1024.0; wt.layers = {"ground"};
        scene::WorldGrid g;
        g.cell = kCell; g.count_x = g.count_z = o.chunks;
        const auto ridge = [](std::int64_t, std::int64_t z, const void*) {
            return std::clamp(24.0f - 1.5f * std::abs(static_cast<float>(z) - 82.0f), 0.0f, 20.0f);
        };
        const auto flat = [](std::int64_t, std::int64_t, const void*) { return 0.0f; };
        if (!out.tiles.open_function(wt, g, o.occlusion_view == "hill" ? +ridge : +flat, nullptr, error)) return false;
    }
    terrain::TerrainMaterial material;
    if (o.layers != 0) material.layers = terrain::synthetic_layers(o.layers, 64);
    jage::scene::WorldGrid grid = out.tiles.grid();
    grid.origin_x = o.origin_x;
    grid.origin_z = o.origin_z;
    out.terrain = terrain::TerrainRenderer::create(r, out.tiles.terrain(), grid, o.chunks * o.chunks, material, error);
    if (out.terrain == nullptr) return false;
    for (std::uint32_t z = 0; z < o.chunks; ++z)
        for (std::uint32_t x = 0; x < o.chunks; ++x) {
            terrain::RenderTile t;
            if (!out.tiles.bake(x, z, t, error) || !out.terrain->add(std::move(t), error)) return false;
        }
    constexpr std::uint64_t kMesh = kMeadowMesh, kMaterial = 0x56454700100ull, kTexture = 0x56454700200ull;
    constexpr std::uint64_t kMeshTwo = 0x56454700002ull, kMeshFour = 0x56454700004ull;
    VegetationTable t;
    std::vector<VegetationClass> classes(o.classes);
    for (std::uint32_t c = 0; c < o.classes; ++c) {
        classes[c].material.id = kMaterial + c;
        classes[c].tint = o.surface_tint ? VegetationTint::Surface : VegetationTint::LayerMean;
        classes[c].array_texels = 64;
        if (o.cards) classes[c].arrays[0] = schema::intern("_Leaves");
    }
    std::vector<VegetationPlant> plants(static_cast<std::size_t>(o.classes) * o.plants_per_class);
    std::vector<VegetationCover> covers(o.classes);
    for (std::uint32_t p = 0; p < plants.size(); ++p) {
        VegetationPlant& v = plants[p];
        v.name = schema::intern("plant-" + std::to_string(p));
        v.class_row = static_cast<std::uint16_t>(p / o.plants_per_class);
        v.mesh.id = o.project_levels ? (v.class_row == 0 ? kMeshTwo : kMeshFour) : kMesh;
        v.levels = static_cast<std::uint8_t>(o.project_levels ? (v.class_row == 0 ? 2 : 4) : 1);
        v.min_height = o.min_height; v.max_height = o.max_height;
        v.full = o.reach * 0.5f; v.reach = o.reach; v.fade = o.reach * 0.2f; v.far_share = 0.5f;
        v.wind = o.wind;
        v.lean = o.lean;
        v.caster_reach = o.caster_reach;
        if (o.low_height > 0 && v.class_row == 1) {
            v.min_height = v.max_height = o.low_height;
            v.wind = 1;
            v.caster_reach = std::min(o.caster_reach, 30.0f);
        }
        if (o.cards) v.textures[0].id = kTexture + p;
        for (std::uint32_t i = 0; i < kGraphValues; ++i) v.values[i] = static_cast<float>(p) * 0.125f + static_cast<float>(i);
    }
    for (std::uint32_t c = 0; c < o.classes; ++c) {
        covers[c].places = static_cast<std::uint8_t>(o.places);
        for (std::uint32_t i = 0; i < kLayerMaskWords; ++i) covers[c].layers[i] = o.cover_layers[i];
        const std::uint32_t n = std::min(o.plants_per_class, kCoverPlants);
        for (std::uint32_t i = 0; i < n; ++i) { covers[c].plants[i] = static_cast<std::uint16_t>(c * o.plants_per_class + i); covers[c].shares[i] = 1.0f / static_cast<float>(n); }
    }
    for (const VegetationClass& k : classes) t.classes.push_back(k);
    for (const VegetationPlant& v : plants) t.plants.push_back(v);
    for (const VegetationCover& c : covers) t.covers.push_back(c);
    if (!compile_table(t, kCell, out.table, error)) return false;
    if (o.project_levels) {
        const PrimitiveLoader load = [](std::uint64_t, assets::MeshPrimitive& prim, core::Sha256& hash, std::string&) { prim = grid_card(16); hash = core::Sha256{}; return true; };
        // beside the frames a project's cache without them gives the full level alone
        const LevelDeriver derive = [&r](const assets::MeshPrimitive&, const core::Sha256&, const assets::MeshTarget& target, assets::MeshBlob& blob, std::string&) {
            blob = card_levels(r.levels_beside() ? 1 : target.lod_levels);
            return true;
        };
        if (!bind_plant_meshes(r, out.table, load, derive, error)) return false;
    }
    const BakeSources src = meadow_sources(r, o);
    out.cells = VegetationRenderer::create(r, *out.terrain, grid, out.table, src, error);
    if (out.cells == nullptr) return false;
    const std::vector<std::uint32_t> cells = meadow_cells(o, kSamples - 1);
    const std::vector<std::uint8_t> stream = deflate_cells(cells);
    for (std::uint32_t z = 0; z < o.chunks; ++z)
        for (std::uint32_t x = 0; x < o.chunks; ++x)
            if (!out.cells->admit(static_cast<std::int32_t>(x), static_cast<std::int32_t>(z), stream, error)) return false;
    stage_view(out.stage, 50.0f, 400.0f);
    if (o.occlusion_view == "house") {
        out.stage.world.get<scene::Transform>(out.stage.sun)->rotation = look(unit({0, -0.14f, 1}), {0, 1, 0});
        constexpr std::uint64_t id = 0x56454701000ull;
        r.bind_mesh(id, r.meshes().add_primitive("meadow/wall", rn::make_cube(1)));
        const auto wall = r.create_material("meadow/wall", rn::RuntimeMaterial("Lit"));
        const auto box = [&](schema::Vec3 centre, schema::Vec3 size) {
            auto& w = out.stage.world;
            const auto part = w.create<scene::Transform, rn::MeshRenderer>();
            w.get<scene::Transform>(part)->position = centre;
            w.get<scene::Transform>(part)->scale = size;
            auto* mr = w.get<rn::MeshRenderer>(part);
            mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
            mr->mesh.id = id;
            mr->material.id = wall;
            return part;
        };
        box({40, 10, 88}, {40, 20, 1});
        box({88, 10, 88}, {40, 20, 1});
        box({64, 14, 88}, {8, 12, 1});
        box({20, 10, 76}, {1, 20, 24});
        box({108, 10, 76}, {1, 20, 24});
        box({64, 20, 76}, {89, 1, 25});
        out.door = box({64, 4, 88}, {8, 8, 1});
    }
    if (!o.occlusion_view.empty()) aim(out.stage, {64, 4, 118}, {64, 2, 36});
    return true;
}

void move_door(Meadow& m, bool open) {
    m.stage.world.get<scene::Transform>(m.door)->position.x = open ? 74.0f : 64.0f;
}

}  // namespace jage::vegetation::scene_detail

namespace jage::vegetation {

struct DrawnMeadow {
    scene_detail::Meadow meadow;
};

std::shared_ptr<DrawnMeadow> draw_test_meadow(renderer::Renderer& r, std::string& error) {
    auto d = std::make_shared<DrawnMeadow>();
    if (!scene_detail::build_meadow(r, scene_detail::MeadowOptions{}, d->meadow, error)) return nullptr;
    scene_detail::look_over(d->meadow, 40, 30, 4, 64, 70);
    renderer::RenderSettings s = scene_detail::check_settings(96, 54);
    s.shadows = false;
    std::vector<std::uint8_t> px;
    if (!r.render_to_image(d->meadow.stage.world, s, px, error)) return nullptr;
    return d;
}

}  // namespace jage::vegetation
