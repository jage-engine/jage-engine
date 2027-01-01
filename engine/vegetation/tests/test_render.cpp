#include "jage/renderer/impostor_scene.hpp"
#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <set>

#include "../../renderer/tests/probe_reader.hpp"
#include "../../renderer/tests/velocity_reader.hpp"
#include "../../rhi/tests/pausable_device.hpp"
#include "jage/core/frame_thread.hpp"
#include "front_bend.hpp"
#include "gpu_stage.hpp"
#include "render_scene.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace vg = jage::vegetation;
namespace sd = jage::vegetation::scene_detail;
namespace rn = jage::renderer;

namespace {

struct Gpu {
    std::unique_ptr<jage::rhi::Device> dev;
    bool start(const char* what) {
        dev = jage::test::try_create_native_device("vegetation-render-tests");
        if (!jage::test::require_graphics_device(dev != nullptr, what)) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        return true;
    }
    ~Gpu() { if (jage::jobs::started()) jage::jobs::stop(); }
};

// The plants' pixels: those the frame with cells draws otherwise than the frame without them
std::vector<bool> plant_mask(rn::Renderer& r, jage::ecs::World& world, vg::VegetationRenderer& cells, const rn::RenderSettings& s, std::vector<std::uint8_t>& with) {
    std::string error;
    std::vector<std::uint8_t> without;
    JAGE_CHECK(r.render_to_image(world, s, with, error));
    cells.set_drawn(false);
    JAGE_CHECK(r.render_to_image(world, s, without, error));
    cells.set_drawn(true);
    std::vector<bool> mask(std::min(with.size(), without.size()) / 4);
    for (std::size_t i = 0; i < mask.size(); ++i) mask[i] = with[i * 4] != without[i * 4] || with[i * 4 + 1] != without[i * 4 + 1] || with[i * 4 + 2] != without[i * 4 + 2];
    return mask;
}
std::vector<bool> plant_mask(rn::Renderer& r, sd::Meadow& m, const rn::RenderSettings& s, std::vector<std::uint8_t>& with) { return plant_mask(r, m.stage.world, *m.cells, s, with); }

// Frames until every block in reach grew (the GPU stage grows 8 a frame past a spawn); false when they never do
bool grow_all(rn::Renderer& r, sd::Meadow& m, const rn::RenderSettings& s) {
    std::string error;
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 64; ++f) {
        if (!r.render_to_image(m.stage.world, s, px, error)) return false;
        if (m.cells->stats().waiting_blocks == 0) return true;
    }
    return false;
}


// A project world of one chunk painted with two layers at the large-world game's grid corner, its table at streaming.client.terrain_layers
constexpr double kProjectX = 4096, kProjectZ = -16384;
bool painted_project(const jage::test::TempDir& root, std::string& error) {
    namespace j = jage::core::json;
    namespace p = jage::platform;
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 1;
    spec.cell = 128;
    spec.entities = jage::scene::Distribution{1, 1, 1, 1, 1};
    spec.colliders = jage::scene::Distribution{1, 1, 1, 1, 1};
    spec.terrain = 129;
    spec.paint = 2;
    spec.origin_x = kProjectX;
    spec.origin_z = kProjectZ;
    jage::scene::WorldReport report;
    if (!jage::scene::generate_synthetic_world(root.path(), spec, report, error)) return false;
    const std::string dir = p::join(root.path(), "assets/terrain");
    if (!p::create_directories(dir)) { error = "cannot make " + dir; return false; }
    // 32 texels over 4 m: checks of half a metre, finer than a quad and coarser than a plant's place
    const std::uint8_t tones[2][2][3] = {{{230, 60, 50}, {120, 30, 25}}, {{50, 70, 230}, {25, 35, 120}}};
    for (int l = 0; l < 2; ++l) {
        jage::assets::Image img;
        img.width = img.height = 32;
        img.pixels.resize(32 * 32 * 4);
        for (std::size_t i = 0; i < 1024; ++i) {
            const std::uint8_t* c = tones[l][((i % 32) / 4 + (i / 128)) % 2];
            img.pixels[i * 4] = c[0]; img.pixels[i * 4 + 1] = c[1]; img.pixels[i * 4 + 2] = c[2]; img.pixels[i * 4 + 3] = 255;
        }
        if (!p::write_file(p::join(dir, "layer" + std::to_string(l) + ".png"), jage::assets::encode_png(img))) { error = "cannot write a layer"; return false; }
    }
    if (!p::write_text(p::join(dir, "layers.json"), R"({"layers": [{"index": 0, "albedo": "layer0.png", "tile_x": 4, "tile_z": 4}, {"index": 1, "albedo": "layer1.png", "tile_x": 4, "tile_z": 4}]})")) { error = "cannot write the layer table"; return false; }
    std::string text;
    j::Value project;
    j::ParseError pe;
    if (!p::read_text(p::join(root.path(), "project.json"), text) || !j::parse(text, project, pe)) { error = "project.json does not read"; return false; }
    j::Value* settings = project.find("settings");
    if (settings == nullptr) { project.as_object().emplace_back("settings", j::Value(j::Object{})); settings = project.find("settings"); }
    settings->as_object().emplace_back("streaming", j::Value(j::Object{{"client", j::Value(j::Object{{"terrain_layers", j::Value("assets/terrain/layers.json")}})}}));
    if (!p::write_text(p::join(root.path(), "project.json"), j::write(project))) { error = "cannot write project.json"; return false; }
    jage::scene::Project opened;
    std::string scene_dir;
    if (!opened.open(root.path(), error) || !opened.scene_path("world", "", scene_dir, error)) return false;
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = 1;
    t.classes = {k};
    vg::VegetationPlant a;
    a.mesh.id = sd::kMeadowMesh;
    a.min_height = 0.4f; a.max_height = 0.6f;
    a.full = 30; a.reach = 60; a.fade = 12; a.far_share = 0.5f;
    t.plants = {a};
    vg::VegetationCover c;
    c.places = 3;
    c.plants[0] = 0;
    c.shares[0] = 1;
    t.covers = {c};
    if (!p::create_directories(p::join(scene_dir, "vegetation")) || !p::write_text(p::join(scene_dir, "vegetation/t.vegtable.json"), j::write(vg::table_to_json(t)))) { error = "cannot write the table"; return false; }
    jage::scene::Document w;
    std::vector<jage::scene::Issue> issues;
    if (!w.load(scene_dir, issues)) { error = "the world does not load"; return false; }
    w.set_vegetation_table("vegetation/t.vegtable.json");
    if (!w.save(issues)) { error = issues.empty() ? "the world does not save" : issues.back().message; return false; }
    jage::scene::Project tabled;
    vg::WorldCells cells;
    if (!tabled.open(root.path(), error) || !vg::open_world(tabled, "world", cells, error)) return false;
    const std::vector<std::uint32_t> words(128u * 128u, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    return vg::write_chunk(tabled, cells, 0, 0, words, error);
}

}  // namespace

JAGE_TEST(table, two_primitives_from_one_model_keep_their_own_prepared_chains) {
    Gpu g;
    if (!g.start("prepared plant levels")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    const jage::test::TempDir root("prepared-plants");
    jage::assets::Database db(root.path());
    JAGE_CHECK(r.init(error) && db.open());
    vg::VegetationTable t;
    vg::VegetationClass material;
    material.material.id = 1;
    t.classes = {material};
    vg::PreparedTable prepared;
    for (std::uint64_t id : {21u, 22u}) {
        vg::VegetationPlant plant;
        plant.mesh.id = id;
        plant.levels = 2;
        t.plants.push_back(plant);
        auto& m = prepared.meshes[id];
        m.hash = jage::core::sha256("one model");
        m.levels = sd::card_levels(3);
        if (id == 22) m.levels.lods.erase(m.levels.lods.begin());
        m.primitive = m.levels.lods.front().mesh;
        m.primitive.name = id == 21 ? "Tuft" : "Fern";
    }
    vg::Table table;
    vg::BakeSources sources;
    JAGE_CHECK(vg::compile_table(t, 128, table, error) && vg::project_bake_sources(r, db, table, sources, error, &prepared));
    for (const auto& [id, m] : prepared.meshes) {
        const rn::GpuMesh* mesh = r.meshes().mesh(r.bound_mesh(id));
        JAGE_CHECK(mesh && mesh->lods.size() == 2);
        if (!mesh || mesh->lods.size() != 2) return;
        for (std::size_t l = 0; l < 2; ++l) JAGE_CHECK(mesh->lods[l].index_count == m.levels.lods[l].mesh.indices.size());
    }
}

JAGE_TEST(table, the_257th_layer_and_a_second_vertex_layout_are_refused) {
    vg::Table t;
    vg::VegetationClass k;
    k.material.id = 1;
    k.arrays[0] = jage::schema::intern("_Leaves");
    t.source.classes = {k};
    vg::VegetationPlant a, b;
    a.mesh.id = 2;
    b.mesh.id = 3;
    t.source.plants = {a, b};
    t.plants = {vg::CompiledPlant{0, 0, 1, {}}, vg::CompiledPlant{1, 0, 1, {}}};
    t.keys = 2;
    t.layers.assign(vg::kClassArrays, {});
    t.layers[0].resize(256);
    std::string error;
    const std::uint32_t one_layout[] = {0, 0}, two_layouts[] = {0, 3};
    JAGE_CHECK(vg::check_class_limits(t, one_layout, false, error));
    t.layers[0].resize(257);
    JAGE_CHECK(!vg::check_class_limits(t, one_layout, false, error) && error.find("257th") != std::string::npos && error.find("_Leaves") != std::string::npos);
    std::printf("    %s\n", error.c_str());
    t.layers[0].resize(256);
    JAGE_CHECK(!vg::check_class_limits(t, two_layouts, false, error) && error.find("vertex layout") != std::string::npos && error.find("class 0") != std::string::npos);
    std::printf("    %s\n", error.c_str());
    // a texture slots device gives a class three arrays
    for (std::uint32_t i = 1; i < vg::kClassArrays; ++i) t.source.classes[0].arrays[i] = jage::schema::intern("_Array" + std::to_string(i));
    JAGE_CHECK(vg::check_class_limits(t, one_layout, false, error));
    JAGE_CHECK(!vg::check_class_limits(t, one_layout, true, error) && error.find("3") != std::string::npos);
}

// A new plant grows upright; one of a table written before the field follows the ground as it was drawn.
JAGE_TEST(table, a_plant_without_the_lean_field_keeps_the_ground_and_a_new_one_stands_upright) {
    vg::VegetationTable t, back;
    t.plants.resize(2);
    t.plants[1].lean = 0.25f;
    std::string error;
    JAGE_CHECK(t.plants[0].lean == 0 && vg::table_from_json(vg::table_to_json(t), back, error) && back.plants.size() == 2 && back.plants[0].lean == 0 && back.plants[1].lean == 0.25f);
    jage::core::json::Value old;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(R"({"plants": [{"name": "fern"}, {"name": "pine", "lean": 0}]})", old, pe) && vg::table_from_json(old, back, error));
    JAGE_CHECK(back.plants.size() == 2 && back.plants[0].lean == 1 && back.plants[1].lean == 0);
}

// The large-world game's island table (fixture: each cover's layers from its cover classes) keeps grass off rock, sand and road; a table
// without masks grows on every layer; the stages' masks are over array layers through the material's remap.
JAGE_TEST(table, a_cover_grows_only_on_its_layers_and_the_island_keeps_grass_off_rock_sand_and_road) {
    std::string text, error;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(JAGE_VEGETATION_FIXTURES, "large-island.vegtable.json"), text));
    jage::core::json::Value v;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(text, v, pe));
    vg::VegetationTable t;
    vg::Table c;
    JAGE_CHECK(vg::table_from_json(v, t, error) && vg::compile_table(t, 512, c, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    // dry grass (cover 1) on Beach_Grass_1 (90), the rock cover (5) on Starter_Area_rock (136); nothing on sand, road and asphalt
    std::size_t bare = 0;
    for (const std::uint32_t l : {5u, 6u, 16u, 74u, 75u, 77u, 80u, 85u, 86u, 87u, 88u, 110u, 182u, 190u})
        for (std::uint32_t k = 1; k <= c.covers.size(); ++k) bare += vg::cover_grows_on(c, k, l) ? 1u : 0u;
    std::printf("    grass on 90 %d, on 136 %d; rock cover on 136 %d; covers on sand, road and asphalt %zu\n", vg::cover_grows_on(c, 1, 90), vg::cover_grows_on(c, 1, 136), vg::cover_grows_on(c, 5, 136), bare);
    JAGE_CHECK(c.covers.size() == 8 && vg::cover_grows_on(c, 1, 90) && !vg::cover_grows_on(c, 1, 136) && vg::cover_grows_on(c, 5, 136) && bare == 0);
    // one cover on layer 136 alone: bit 136 in its row, bit 3 where the remap draws 136 as array layer 3
    vg::VegetationTable one = t;
    for (vg::VegetationCover& k : one.covers) std::fill(std::begin(k.layers), std::end(k.layers), 0u);
    one.covers[0].layers[136 / 32] = 1u << (136 % 32);
    JAGE_CHECK(vg::compile_table(one, 512, c, error) && vg::cover_grows_on(c, 1, 136) && !vg::cover_grows_on(c, 1, 90) && vg::cover_grows_on(c, 2, 90) && vg::cover_grows_on(c, 8, 254));
    std::array<std::uint8_t, 256> remap{};
    remap[136] = 3;
    remap[255] = 255;
    const vg::TableBuffer plain = vg::table_buffer(c, 128, 0), mapped = vg::table_buffer(c, 128, 0, remap);
    const std::uint32_t* row = plain.words.data() + plain.covers_at + vg::kCoverMaskAt;
    const std::uint32_t* row_mapped = mapped.words.data() + mapped.covers_at + vg::kCoverMaskAt;
    JAGE_CHECK(row[136 / 32] == 1u << (136 % 32) && row_mapped[0] == 1u << 3 && row_mapped[136 / 32] == 0);
    // the hole mark is no layer a cover can name
    one.covers[0].layers[7] = 1u << 31;
    JAGE_CHECK(!vg::compile_table(one, 512, c, error) && error.find("255") != std::string::npos);
}

JAGE_TEST(table, project_plant_sources_check_the_material_and_its_graph_when_loading) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    Gpu g;
    if (!g.start("plant material files")) return;
    rn::Renderer renderer(*g.dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const jage::test::TempDir tmp("plant-source");
    const std::string root = tmp.child("project"), plants = tmp.child("project/assets/plants"), outside = tmp.child("outside");
    JAGE_CHECK(p::create_directories(plants) && p::create_directories(outside));
    const auto sample = sg::new_graph("Leaf", sg::TargetMaterial::Unlit);
    JAGE_CHECK(sg::save_graph(tmp.child("project/assets/leaf.shadergraph.json"), sample, error));
    JAGE_CHECK(sg::save_graph(tmp.child("outside/leaf.shadergraph.json"), sample, error));
    const std::string file = p::join(plants, "leaf.material.json");
    const std::string good = R"({"shader":"ShaderGraph","graph":"leaf.shadergraph.json"})";
    JAGE_CHECK(p::write_text(file, good));
    jage::assets::Database db(root);
    db.scan();
    const auto record = db.find_path("plants/leaf.material.json");
    JAGE_CHECK(record != nullptr);
    vg::BakeSources sources;
    JAGE_CHECK(vg::project_bake_sources(renderer, db, vg::Table{}, sources, error));
    if (!record || !sources.material) return;
    const auto load = [&]() {
        jage::core::json::Value material;
        sg::Graph graph;
        std::string ref, dir;
        return sources.material(record->id.value, material, graph, ref, dir, error);
    };
    JAGE_CHECK(load());
    JAGE_CHECK(p::write_text(file, R"({"shader":"ShaderGraph","graph":"../../outside/leaf.shadergraph.json"})"));
    JAGE_CHECK(!load());
    JAGE_CHECK(p::write_text(p::join(outside, "leaf.material.json"), good));
    JAGE_CHECK(p::remove_directory(plants) && p::create_directory_link(outside, plants));
    JAGE_CHECK(!load());
}

// Bug: the plants' meshes, arrays and materials of a streamed world were all made in one frame of the window, and a graph's own texture was
// decoded there. In parts they are the same objects, one a step, and nothing of the project is read after the preparation.
JAGE_TEST(table, a_table_made_in_parts_is_the_one_made_at_once_and_reads_no_file) {
    namespace p = jage::platform;
    namespace a = jage::assets;
    Gpu g;
    if (!g.start("a plant table in parts")) return;
    const auto caps = g.dev->capabilities();
    jage::rhi::testing::PausableDevice dev(std::move(g.dev), caps);
    rn::Renderer r(dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    const jage::test::TempDir tmp("plant-parts");
    const std::string root = tmp.child("project"), plants = tmp.child("project/assets/plants");
    JAGE_CHECK(p::create_directories(plants));
    const std::string graph = R"({"format": "jage-shadergraph", "version": 1, "name": "Parts", "kind": "shader",
        "target": {"material": "lit", "surface": "opaque", "render_face": "both", "alpha_clip": true},
        "properties": [{"id": "p_leaves", "name": "Leaves", "reference": "_Leaves", "type": "texture2d_array"}, {"id": "p_own", "name": "Own", "reference": "_Own", "type": "texture2d"}],
        "fragment_blocks": ["b_base", "b_alpha"],
        "nodes": [{"id": "b_base", "kind": "Block", "position": [480.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
                  {"id": "b_alpha", "kind": "Block", "position": [480.0, 80.0], "settings": {"descriptor": "SurfaceDescription.Alpha"}},
                  {"id": "n_veg", "kind": "VegetationInstance", "position": [0.0, 0.0]},
                  {"id": "n_leaves", "kind": "Property", "position": [0.0, 160.0], "settings": {"property": "p_leaves"}},
                  {"id": "n_own", "kind": "Property", "position": [0.0, 240.0], "settings": {"property": "p_own"}},
                  {"id": "n_sample", "kind": "SampleTexture2DArray", "position": [240.0, 120.0]},
                  {"id": "n_colour", "kind": "SampleTexture2D", "position": [240.0, 240.0]}],
        "edges": [{"from": ["n_own", 0], "to": ["n_colour", 1]}, {"from": ["n_colour", 0], "to": ["b_base", 0]}, {"from": ["n_leaves", 0], "to": ["n_sample", 1]},
                  {"from": ["n_veg", 5], "to": ["n_sample", 8]}, {"from": ["n_sample", 7], "to": ["b_alpha", 0]}]})";
    JAGE_CHECK(p::write_text(p::join(plants, "parts.shadergraph.json"), graph));
    a::Image image;
    image.width = image.height = 32;
    for (int i = 0; i < 4; ++i) {
        image.pixels.assign(32 * 32 * 4, static_cast<std::uint8_t>(60 + 40 * i));
        JAGE_CHECK(p::write_file(p::join(plants, "t" + std::to_string(i) + ".png"), a::encode_png(image)));
    }
    for (int c = 0; c < 2; ++c)
        JAGE_CHECK(p::write_text(p::join(plants, "c" + std::to_string(c) + ".material.json"),
                                 R"({"shader": "ShaderGraph", "graph": "plants/parts.shadergraph.json", "textures": {"_Own": "plants/t)" + std::to_string(2 + c) + ".png\"}}"));
    a::MeshPrimitive quad;
    quad.positions = {{-0.5f, 0, 0}, {0.5f, 0, 0}, {0.5f, 1, 0}, {-0.5f, 1, 0}};
    quad.normals.assign(4, {0, 0, 1});
    quad.tangents.assign(4, {1, 0, 0, 1});
    quad.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    quad.indices = {0, 1, 2, 0, 2, 3};
    quad.bounds_min = {-0.5f, 0, 0};
    quad.bounds_max = {0.5f, 1, 0};
    a::Model model;
    a::MeshData mesh;
    mesh.name = "Leaf";
    mesh.primitives = {quad};
    model.meshes = {mesh};
    for (int i = 0; i < 2; ++i) JAGE_CHECK(p::write_file(p::join(plants, "m" + std::to_string(i) + ".glb"), a::save_glb(model)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto id = [&](const std::string& file) { const auto rec = db.find_path("plants/" + file); return rec != nullptr ? rec->id.value : 0; };
    vg::VegetationTable t;
    for (int c = 0; c < 2; ++c) {
        vg::VegetationClass k;
        k.material.id = id("c" + std::to_string(c) + ".material.json");
        k.array_texels = 32;
        k.arrays[0] = jage::schema::intern("_Leaves");
        t.classes.push_back(k);
        vg::VegetationPlant plant;
        plant.class_row = static_cast<std::uint16_t>(c);
        if (const auto rec = db.find_path("plants/m" + std::to_string(c) + ".glb"); rec != nullptr)
            for (const a::SubAsset& s : rec->subassets) if (s.name == "mesh:Leaf") plant.mesh.id = s.id.value;
        plant.textures[0].id = id("t" + std::to_string(c) + ".png");
        t.plants.push_back(plant);
    }
    vg::VegetationCover cover;
    cover.plants[1] = 1;
    cover.shares[0] = cover.shares[1] = 0.5f;
    t.covers = {cover};
    vg::Table table;
    vg::PreparedTable prepared;
    JAGE_CHECK(vg::compile_table(t, 128, table, error) && vg::prepare_project_table(db, table, prepared, error));
    JAGE_CHECK(p::remove_directory(plants));
    vg::TableBake parts, whole;
    int made = 0, waits = 0;
    {
        vg::TableStart start(r, db, table, prepared, "parts");
        for (; made < 2; ++made) JAGE_CHECK(start.step(error) == vg::TableStart::Step::Made);
        for (const jage::test::HangDeadline wait; wait.open() && !start.laid_out();) p::sleep_ns(1'000'000);
        JAGE_CHECK(start.laid_out());
        const auto before = jage::core::frame_load_waits().count;
        dev.pause_for_checks(2);
        {
            const jage::core::FrameThread frame("starting vegetation");
            JAGE_CHECK(!start.run(4'000'000, error) && error.empty());
        }
        dev.resume();
        const auto blocked = jage::core::frame_load_waits().count - before;
        std::printf("    vegetation during a pause: %llu frame waits, %llu refused submits\n", static_cast<unsigned long long>(blocked), static_cast<unsigned long long>(dev.refused_submits()));
        JAGE_CHECK(blocked == 0 && dev.refused_submits() == 0);
        for (const jage::test::HangDeadline wait; wait.open();) {
            const vg::TableStart::Step step = start.step(error);
            if (step == vg::TableStart::Step::Made) ++made;
            else if (step == vg::TableStart::Step::Waits) { ++waits; p::sleep_ns(1'000'000); }
            else { JAGE_CHECK(step == vg::TableStart::Step::Done); break; }
        }
        parts = start.take();
    }
    std::printf("    %d parts, %d steps that waited for the job%s%s\n", made, waits, error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(made == 6 && r.textures().find("plants/t2.png") != 0 && r.textures().find("plants/t3.png") != 0);  // two meshes, arrays and materials
    vg::BakeSources none;
    JAGE_CHECK(vg::bake_table(r, table, none, "whole", whole, error, &prepared));
    JAGE_CHECK(parts.keys.size() == whole.keys.size() && parts.classes.size() == 2 && whole.classes.size() == 2);
    for (std::size_t k = 0; k < parts.keys.size() && k < whole.keys.size(); ++k)
        JAGE_CHECK(parts.keys[k].mesh == whole.keys[k].mesh && parts.keys[k].level == whole.keys[k].level && parts.keys[k].page == whole.keys[k].page && parts.keys[k].class_row == whole.keys[k].class_row);
    for (std::size_t c = 0; c < parts.classes.size() && c < whole.classes.size(); ++c) {
        const vg::ClassBake &x = parts.classes[c], &y = whole.classes[c];
        JAGE_CHECK(x.material != 0 && x.arrays[0] != 0 && x.layout == y.layout && x.contact == y.contact && x.surface == y.surface);
        const std::string name = "/class" + std::to_string(c) + "/_Leaves";
        JAGE_CHECK(r.textures().size("parts" + name) == r.textures().size("whole" + name) && r.textures().format("parts" + name) == r.textures().format("whole" + name));
    }
}

// Bug: a class looked for its graph's custom function files in the assets root, so its shader did not compile and its plants were drawn white.
JAGE_TEST(table, a_class_finds_its_graphs_function_file_beside_the_graph) {
    namespace p = jage::platform;
    namespace a = jage::assets;
    Gpu g;
    if (!g.start("a plant class with a function file")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    const jage::test::TempDir tmp("plant-function-file");
    const std::string root = tmp.child("project"), graphs = tmp.child("project/assets/graphs");
    JAGE_CHECK(p::create_directories(graphs));
    JAGE_CHECK(p::write_text(p::join(graphs, "tint.slang"), "void PlantTint_float(float Share, out float3 Out) { Out = float3(0.2, 0.6, 0.1) * Share; }\n"));
    JAGE_CHECK(p::write_text(p::join(graphs, "tint.shadergraph.json"), R"({"format": "jage-shadergraph", "version": 1, "name": "Tint", "kind": "shader",
        "target": {"material": "lit", "surface": "opaque"}, "fragment_blocks": ["b_base"],
        "nodes": [{"id": "b_base", "kind": "Block", "position": [480.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
                  {"id": "n_tint", "kind": "CustomFunction", "position": [0.0, 0.0], "settings": {"function": "PlantTint", "source_type": "file", "file": "tint.slang",
                   "inputs": [{"id": 0, "name": "Share", "type": "float"}], "outputs": [{"id": 1, "name": "Out", "type": "vector3"}]}, "inputs": {"0": {"value": [1.0]}}}],
        "edges": [{"from": ["n_tint", 1], "to": ["b_base", 0]}]})"));
    JAGE_CHECK(p::write_text(tmp.child("project/assets/tint.material.json"), R"({"shader": "ShaderGraph", "graph": "graphs/tint.shadergraph.json"})"));
    a::MeshPrimitive quad;
    quad.positions = {{-0.5f, 0, 0}, {0.5f, 0, 0}, {0.5f, 1, 0}, {-0.5f, 1, 0}};
    quad.normals.assign(4, {0, 0, 1});
    quad.indices = {0, 1, 2, 0, 2, 3};
    quad.bounds_min = {-0.5f, 0, 0};
    quad.bounds_max = {0.5f, 1, 0};
    a::MeshData mesh;
    mesh.name = "Leaf";
    mesh.primitives = {quad};
    a::Model model;
    model.meshes = {mesh};
    JAGE_CHECK(p::write_file(tmp.child("project/assets/leaf.glb"), a::save_glb(model)));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    vg::VegetationClass k;
    if (const auto rec = db.find_path("tint.material.json"); rec != nullptr) k.material.id = rec->id.value;
    vg::VegetationPlant plant;
    if (const auto rec = db.find_path("leaf.glb"); rec != nullptr)
        for (const a::SubAsset& s : rec->subassets) if (s.name == "mesh:Leaf") plant.mesh.id = s.id.value;
    vg::VegetationCover cover;
    cover.shares[0] = 1;
    vg::VegetationTable t;
    t.classes = {k};
    t.plants = {plant};
    t.covers = {cover};
    vg::Table table;
    vg::PreparedTable prepared;
    { const bool held = vg::compile_table(t, 128, table, error) && vg::prepare_project_table(db, table, prepared, error); JAGE_CHECK(held); if (!held) { std::printf("  %s\n", error.c_str()); return; } }
    struct Heard { std::string text; } heard;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) { if (d.message.find("cannot read") != std::string_view::npos) static_cast<Heard*>(to)->text = d.message; }, &heard);
    vg::TableStart::Step step = vg::TableStart::Step::Waits;
    {
        vg::TableStart start(r, db, table, prepared, "tint");
        for (const jage::test::HangDeadline wait; wait.open();) {
            step = start.step(error);
            if (step == vg::TableStart::Step::Waits) p::sleep_ns(1'000'000);
            else if (step != vg::TableStart::Step::Made) break;
        }
    }
    jage::core::replace_diagnostic_sink(before, user);
    if (!heard.text.empty() || !error.empty()) std::printf("  %s%s\n", heard.text.c_str(), error.c_str());
    JAGE_CHECK(step == vg::TableStart::Step::Done && error.empty() && heard.text.empty());
}

// Bug: every bake of a renderer had the same keys, so a table changed between two plays of an editor drew the arrays of the first.
JAGE_TEST(table, a_changed_table_has_arrays_of_its_own_and_they_go_with_their_renderer) {
    Gpu g;
    if (!g.start("two plant tables")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::MeadowOptions o;
    o.cards = true;
    JAGE_CHECK(r.init(error));
    std::vector<std::string> arrays, materials;
    const auto note = [&](const sd::Meadow& m) {
        if (m.cells == nullptr) return;
        const vg::ClassBake& c = m.cells->bake().classes[0];
        arrays.emplace_back(r.textures().key_of(c.arrays[0]));
        materials.emplace_back(r.materials().key_of(c.material));
    };
    {
        sd::Meadow changed;
        {
            sd::Meadow before;
            JAGE_CHECK(sd::build_meadow(r, o, before, error));
            ++o.plants_per_class;
            JAGE_CHECK(sd::build_meadow(r, o, changed, error));
            note(before);
            note(changed);
        }
        JAGE_CHECK(arrays.size() == 2 && arrays[0] != arrays[1] && materials[0] != materials[1]);
        if (arrays.size() == 2) JAGE_CHECK(r.textures().find(arrays[0]) == 0 && r.textures().find(arrays[1]) != 0 && r.materials().find(materials[1]) != 0xFFFFFFFFu);
    }
    for (const std::string& key : arrays) JAGE_CHECK(!key.empty() && r.textures().find(key) == 0);
    for (const std::string& key : materials) JAGE_CHECK(!key.empty() && r.materials().find(key) == 0xFFFFFFFFu);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}

JAGE_TEST(table, a_normal_array_is_linear_and_a_colour_array_srgb) {
    Gpu g;
    if (!g.start("the class arrays' formats")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    constexpr std::uint64_t kColour = 0x56454700301ull, kNormal = 0x56454700302ull, kMask = 0x56454700303ull;
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = 1;
    k.array_texels = 32;
    k.arrays[0] = jage::schema::intern("_Leaves");
    k.arrays[1] = jage::schema::intern("_LeavesNormal");
    t.classes = {k};
    vg::VegetationPlant a;
    a.mesh.id = sd::kMeadowMesh;
    a.textures[0].id = kColour;
    a.textures[1].id = kNormal;
    t.plants = {a};
    vg::VegetationCover c;
    c.places = 1;
    c.shares[0] = 1;
    t.covers = {c};
    vg::Table table;
    JAGE_CHECK(vg::compile_table(t, 128, table, error));
    sd::MeadowOptions o;
    vg::BakeSources src = sd::meadow_sources(r, o);
    src.texture = [&](std::uint64_t id, jage::assets::Image& image, vg::PlantTexture& import, std::string&) {
        image.width = image.height = 32;
        image.pixels.assign(32 * 32 * 4, 128);
        if (id != kColour) { import.role = id == kNormal ? jage::assets::TextureRole::Normal : jage::assets::TextureRole::Mask; import.srgb = false; }
        return true;
    };
    vg::TableBake bake;
    JAGE_CHECK(vg::bake_table(r, table, src, "roles", bake, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const auto colour = r.textures().format("roles/class0/_Leaves"), normal = r.textures().format("roles/class0/_LeavesNormal");
    std::printf("    colour array format %u, normal array format %u\n", static_cast<unsigned>(colour), static_cast<unsigned>(normal));
    JAGE_CHECK(colour == jage::rhi::Format::RGBA8Srgb && normal == jage::rhi::Format::RGBA8Unorm);
    // a second plant whose layer of the normal array is a mask map: one array, two roles, refused by name
    vg::VegetationPlant b = a;
    b.textures[1].id = kMask;
    t.plants = {a, b};
    t.covers[0].plants[1] = 1;
    t.covers[0].shares[0] = t.covers[0].shares[1] = 0.5f;
    JAGE_CHECK(vg::compile_table(t, 128, table, error));
    JAGE_CHECK(!vg::bake_table(r, table, src, "roles-mixed", bake, error) && error.find("_LeavesNormal") != std::string::npos && error.find("mask, linear") != std::string::npos);
    std::printf("    %s\n", error.c_str());
}

// A mesh a scene bound before the plants: the plants claim it, so no release of the scenes' assets takes it from them.
JAGE_TEST(render, a_plant_mesh_a_scene_bound_first_is_the_plants_to_keep) {
    Gpu g;
    if (!g.start("a plant's mesh a scene bound first")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    constexpr std::uint64_t kMesh = 0x56454700401ull;
    vg::VegetationTable t;
    vg::VegetationClass k;
    k.material.id = 1;
    t.classes = {k};
    vg::VegetationPlant a;
    a.mesh.id = kMesh;
    t.plants = {a};
    vg::VegetationCover c;
    c.places = 1;
    c.shares[0] = 1;
    t.covers = {c};
    vg::Table table;
    JAGE_CHECK(vg::compile_table(t, 128, table, error));
    r.bind_mesh(kMesh, 1);
    r.own_asset(kMesh, rn::Renderer::AssetOwner::Scenes);
    const auto a_scenes = [&] { for (const std::uint64_t id : r.scene_asset_ids()) if (id == kMesh) return true; return false; };
    JAGE_CHECK(a_scenes());
    const vg::PrimitiveLoader load = [](std::uint64_t, jage::assets::MeshPrimitive&, jage::core::Sha256&, std::string&) { return false; };
    const vg::LevelDeriver derive = [](const jage::assets::MeshPrimitive&, const jage::core::Sha256&, const jage::assets::MeshTarget&, jage::assets::MeshBlob&, std::string&) { return false; };
    JAGE_CHECK(vg::bind_plant_meshes(r, table, load, derive, error));
    JAGE_CHECK(!a_scenes() && r.bound_mesh(kMesh) != 0);
}

JAGE_TEST(render, camera_blocks_follow_a_door_turns_cuts_and_wind_with_matching_pixels) {
    Gpu g;
    if (!g.start("camera blocks") || !rn::occlusion_capable(g.dev->capabilities())) return;
    for (unsigned mode : {1u, 4u, 0u}) {
        if (mode == 0 && !g.dev->capabilities().independent_blend) continue;
        auto s = sd::check_settings(192, 108);
        s.msaa = mode ? mode : 1;
        s.post = mode == 0;
        s.aa_method = mode ? rn::AaMethod::None : rn::AaMethod::Temporal;
        s.shadows = false;
        s.depth_normals_prepass = true;
        s.occlusion = rn::Occlusion::On;
        s.occlusion_depth_normals = rn::Occlusion::On;
        sd::MeadowOptions o;
        o.occlusion_view = "house";
        o.cards = true;
        o.reach = 120;
        o.min_height = 1;
        o.max_height = 3;
        o.places = 1;
        std::string error;
        std::vector<std::vector<std::uint8_t>> reference;
        std::vector<std::uint64_t> instances;
        for (bool filter : {false, true}) {
            rn::Renderer r(*g.dev);
            sd::Meadow m;
            const bool ready = r.init(error) && sd::build_meadow(r, o, m, error);
            JAGE_CHECK(ready);
            if (!ready) return;
            m.stage.world.get<rn::Camera>(m.stage.camera)->msaa = s.msaa;
            m.cells->set_stage(vg::StageMode::Gpu);
            m.filter_blocks(filter);
            s.time_seconds = 0;
            JAGE_CHECK(grow_all(r, m, s));
            jage::weather::Weather wind;
            wind.preset = jage::weather::WeatherPreset::Custom;
            wind.wind_speed = 12; wind.wind_direction = 90; wind.gustiness = 0.8f;
            auto& air = r.frame_override();
            air.wind = true;
            air.wind_velocity[0] = 12;
            std::uint64_t skipped = 0, closed = 0;
            for (unsigned i = 0; i < 12; ++i) {
                if (i == 0 || i == 6 || i == 9) r.cut_camera();
                sd::move_door(m, i >= 2 && i < 8);
                const float x = i < 4 ? 64.0f : 64.0f + static_cast<float>(i - 4) * 0.4f;
                const float z = i < 6 ? 118.0f : i < 9 ? 86.0f : 60.0f;
                sd::aim(m.stage, {x, 4, z}, {i == 5 ? 105.0f : 64.0f, 2, i >= 9 ? 122.0f : 36.0f});
                m.stage.world.advance_tick();
                s.time_seconds = 20 + i / 30.0;
                air.gusts = jage::weather::gust_field(jage::weather::resolve(wind, 0, 60), s.time_seconds);
                std::vector<std::uint8_t> image;
                JAGE_CHECK(r.render_to_image(m.stage.world, s, image, error));
                const auto& c = m.cells->stats();
                JAGE_CHECK(c.gpu && r.stats().occlusion && !image.empty());
                JAGE_CHECK(r.stats().aa_method == static_cast<std::uint32_t>(s.aa_method));
                if (!filter) {
                    JAGE_CHECK(c.occlusion_tested_blocks == 0);
                    reference.push_back(std::move(image));
                    instances.push_back(c.instances);
                } else {
                    // a software device reads a border pixel at what the depth test leaves of it (manual 07, "Centroid inputs")
                    JAGE_CHECK(jage::rhi::compare_reference(image, reference[i], mode > 1 && g.dev->capabilities().software ? 1 : 0) == 0);
                    JAGE_CHECK(c.occlusion_tested_blocks == c.blocks && c.occluded_blocks <= c.blocks);
                    JAGE_CHECK(instances[i] == c.instances + c.occluded_instances);
                    skipped += c.occluded_instances;
                    if (i == 1) closed = c.occluded_instances;
                    if (i == 2) JAGE_CHECK(c.occluded_instances < closed);
                }
            }
            if (filter) JAGE_CHECK(skipped > 0);
        }
    }
}

JAGE_TEST(render, dense_plants_ask_for_the_pyramid_below_the_mesh_gate_and_pause_in_the_open) {
    Gpu g;
    if (!g.start("vegetation probe") || !rn::occlusion_capable(g.dev->capabilities())) return;
    for (bool hill : {false, true}) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.occlusion_view = hill ? "hill" : "open";
        o.reach = 120;
        o.card_width = 0.4f;
        o.lean = 0;
        o.places = 1;
        std::string error;
        const bool ready = r.init(error) && sd::build_meadow(r, o, m, error);
        JAGE_CHECK(ready);
        if (!ready) return;
        auto s = sd::check_settings(128, 72);
        s.shadows = false;
        s.depth_normals_prepass = false;
        s.occlusion = rn::Occlusion::Off;
        m.cells->set_stage(vg::StageMode::Gpu);
        JAGE_CHECK(grow_all(r, m, s));
        std::vector<std::uint8_t> off, on;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, off, error));
        JAGE_CHECK(m.feedback().triangles >= rn::kOcclusionAutoTriangles);
        s.occlusion = rn::Occlusion::Auto;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, on, error));
        JAGE_CHECK(on == off && r.stats().store_records < rn::kOcclusionAutoRecords && r.stats().occlusion);
        JAGE_CHECK(m.cells->stats().occlusion_tested_blocks > 0);
        JAGE_CHECK((m.feedback().hidden >= rn::kOcclusionAutoTriangles) == hill);
        JAGE_CHECK(r.render_to_image(m.stage.world, s, on, error));
        JAGE_CHECK(on == off && r.stats().occlusion == hill && r.stats().occlusion_paused != hill);
        s.occlusion = rn::Occlusion::Off;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, on, error));
        JAGE_CHECK(on == off && !m.cells->stats().occlusion_tested_blocks);
        m.filter_blocks(false);
        s.occlusion = rn::Occlusion::On;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, on, error));
        JAGE_CHECK(on == off && r.stats().occlusion && !m.cells->stats().occlusion_tested_blocks);
        JAGE_CHECK(r.stats().occlusion_buckets == 0 && r.stats().occlusion_prepass_draws > 0 && r.stats().occlusion_pyramid_levels > 0);
    }
}

JAGE_TEST(render, the_only_plants_are_hidden_and_their_shadows_still_reach_the_street) {
    Gpu g;
    if (!g.start("hidden casters") || !rn::occlusion_capable(g.dev->capabilities())) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.occlusion_view = "house";
    o.reach = 120;
    o.caster_reach = 110;
    o.min_height = o.max_height = 6;
    o.wind = o.lean = 0;
    o.places = 1;
    o.density = 0;
    std::string error;
    const bool ready = r.init(error) && sd::build_meadow(r, o, m, error);
    JAGE_CHECK(ready);
    if (!ready) return;
    m.cells->set_stage(vg::StageMode::Gpu);
    std::vector<std::uint32_t> block(32, vg::cell_word(vg::Cell{1, 255, 255, 0}));
    JAGE_CHECK(m.cells->set_cells(0, 0, vg::CellRect{52, 60, 8, 4}, block, error));
    sd::aim(m.stage, {64, 12, 118}, {64, 2, 79});
    auto s = sd::check_settings(320, 180);
    s.shadows = s.vegetation_shadows = true;
    s.sun_shadow_cache = false;
    s.shadow_atlas = 1024;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.occlusion = rn::Occlusion::On;
    m.filter_blocks(false);
    JAGE_CHECK(grow_all(r, m, s));
    std::vector<std::uint8_t> off, on, bare;
    JAGE_CHECK(r.render_to_image(m.stage.world, s, off, error));
    const auto visible = m.cells->stats().instances;
    const auto casters = m.cells->stats().casters;
    m.filter_blocks(true);
    JAGE_CHECK(r.render_to_image(m.stage.world, s, on, error));
    const auto& c = m.cells->stats();
    JAGE_CHECK(visible > 0 && c.instances == 0 && c.occluded_instances == visible);
    JAGE_CHECK(casters > 0 && c.casters == casters && on == off);
    m.cells->set_casters(false);
    JAGE_CHECK(r.render_to_image(m.stage.world, s, bare, error));
    JAGE_CHECK(!bare.empty() && bare != on);
    m.cells->set_stage(vg::StageMode::Cpu);
    JAGE_CHECK(r.render_to_image(m.stage.world, s, bare, error));
    JAGE_CHECK(!c.gpu && !c.occlusion_tested_blocks && c.instances == visible);
}

JAGE_TEST(render, twelve_plants_in_two_classes_record_two_commands) {
    Gpu g;
    if (!g.start("vegetation draws")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.lit = true;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 40, 30, 4, 64, 70);
    rn::RenderSettings s = sd::check_settings(160, 90);
    s.shadows = false;
    s.depth_normals_prepass = false;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    if (const char* out = std::getenv("JAGE_VEGETATION_STILL"); out != nullptr) {
        jage::assets::Image img;
        img.width = 160; img.height = 90; img.format = jage::assets::PixelFormat::RGBA8; img.pixels = px;
        (void)jage::platform::write_file(out, jage::assets::encode_png(img));
    }
    const bool counts = g.dev->capabilities().draw_count;
    // each stage the device runs: the CPU stage's lists and the GPU stage's, one command a class
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        m.cells->set_stage(stage);
        JAGE_CHECK(grow_all(r, m, s) && r.render_to_image(m.stage.world, s, px, error));
        vg::StageLists lists;
        JAGE_CHECK(m.cells->read_lists(lists, error));
        std::uint32_t drawn_keys = 0;
        for (const std::uint32_t c : lists.camera.counts) drawn_keys += c != 0 ? 1u : 0u;
        std::printf("    %s stage: %u keys drawn of %zu, %llu instances, %u camera draws, %u commands (draw counts %s)\n", m.cells->stats().gpu ? "GPU" : "CPU", drawn_keys, lists.camera.counts.size(),
                    static_cast<unsigned long long>(m.cells->stats().instances), r.stats().vegetation_draws, r.stats().vegetation_commands, counts ? "on" : "off");
        JAGE_CHECK(m.cells->stats().gpu == (stage == vg::StageMode::Gpu));
        JAGE_CHECK(lists.camera.counts.size() == 12 && drawn_keys == 12 && m.cells->stats().instances == lists.camera.instances.size());
        s.view_work = true;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        const auto row = r.take_view_work(1);
        s.view_work = false;
        JAGE_CHECK(row.find("error") == nullptr && row.find("plants") && row.find("plants")->find("total")->as_uint() == lists.camera.instances.size());
        std::uint64_t keys = 0, places = 0, terrain_nodes = 0;
        if (row.find("passes")) for (const auto& pass : row.find("passes")->as_array()) {
            const auto& name = pass.find("pass")->as_string();
            if (!name.starts_with("forward") || name == "forward-coverage") continue;
            if (pass.find("source")->as_string() == "terrain") terrain_nodes += pass.find("instances")->as_uint();
            if (pass.find("source")->as_string() != "plants") continue;
            keys += pass.find("draws")->as_uint();
            places += pass.find("instances")->as_uint();
        }
        JAGE_CHECK(keys == 12 && places == lists.camera.instances.size() && terrain_nodes > 0);
        JAGE_CHECK(r.stats().vegetation_draws == 2);
        JAGE_CHECK(r.stats().vegetation_commands == (counts ? 2u : 12u));
    }
    m.cells->set_stage(vg::StageMode::Auto);
    // the prepass, which the ambient occlusion reads, draws the same two classes, one command each
    r.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
    s.depth_normals_prepass = true;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    std::printf("    with the prepass: %u commands, %u depth-normals draws, prepass %s\n", r.stats().vegetation_commands, r.stats().depth_normals_draws, r.stats().depth_normals ? "on" : "off");
    JAGE_CHECK(r.stats().depth_normals && r.stats().vegetation_commands == (counts ? 4u : 24u));
}

// A Flat world's plants 700 km out grow in the same cells and draw the same frame as at the world's zero, wherever its origin stands
JAGE_TEST(render, a_meadow_at_700_km_in_a_flat_world_draws_as_at_zero) {
    Gpu g;
    if (!g.start("vegetation far out")) return;
    std::string error;
    constexpr double kFarX = 684.0 * 1024, kFarZ = 391.0 * 1024;
    struct Run { double x, z, off_x, off_z; std::vector<std::uint8_t> px; std::uint32_t blocks; std::uint64_t instances; };
    Run runs[3] = {{0, 0, 0, 0, {}, 0, 0}, {kFarX, kFarZ, 0, 0, {}, 0, 0}, {kFarX, kFarZ, 300.5, -200.25, {}, 0, 0}};
    for (Run& run : runs) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.origin_x = run.x;
        o.origin_z = run.z;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::FrameOverride calm;
        calm.wind = true;
        r.set_frame_override(calm);
        jage::ecs::World& w = m.stage.world;
        if (run.x != 0) {
            jage::scene::SceneOrigin& at = *w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
            at.space = jage::scene::WorldSpace::Flat;
            at.ecef = {run.x + run.off_x, 0, run.z + run.off_z};
        }
        sd::look_over(m, 40, 30, 4, 64, 70);
        jage::scene::Transform& camera = *w.get<jage::scene::Transform>(m.stage.camera);
        camera.position.x -= static_cast<float>(run.off_x);
        camera.position.z -= static_cast<float>(run.off_z);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        JAGE_CHECK(grow_all(r, m, s) && r.render_to_image(w, s, run.px, error));
        vg::StageLists lists;
        JAGE_CHECK(m.cells->read_lists(lists, error));
        run.blocks = m.cells->stats().blocks;
        run.instances = lists.camera.instances.size();
    }
    std::size_t apart[3] = {};
    for (int k = 1; k < 3; ++k)
        for (std::size_t i = 0; i < runs[0].px.size() && i < runs[k].px.size(); ++i) apart[k] += runs[0].px[i] != runs[k].px[i] ? 1u : 0u;
    std::printf("    %llu plants of %u blocks at zero; at 700 km %llu of %u, %zu bytes apart; with the origin beside the grid %llu of %u, %zu apart\n", static_cast<unsigned long long>(runs[0].instances), runs[0].blocks,
                static_cast<unsigned long long>(runs[1].instances), runs[1].blocks, apart[1], static_cast<unsigned long long>(runs[2].instances), runs[2].blocks, apart[2]);
    JAGE_CHECK(runs[0].instances > 0 && runs[1].instances == runs[0].instances && runs[2].instances == runs[0].instances);
    JAGE_CHECK(runs[1].blocks == runs[0].blocks && runs[2].blocks == runs[0].blocks);
    JAGE_CHECK(runs[1].px.size() == runs[0].px.size() && runs[2].px.size() == runs[0].px.size() && apart[1] == 0 && apart[2] == 0);
}

JAGE_TEST(render, a_panning_camera_writes_its_motion_and_the_sway) {
    Gpu g;
    if (!g.start("vegetation motion")) return;
    std::string error;
    // three runs of the same pan: the scene wind, no wind, the scene wind over still cells
    struct Run { bool wind, still; std::vector<float> motion; std::vector<bool> plants; };
    Run runs[3] = {{true, false, {}, {}}, {false, false, {}, {}}, {true, true, {}, {}}};
    for (Run& run : runs) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.still = run.still;
        o.wind = 3;
        o.min_height = 0.8f;
        o.max_height = 1.2f;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::FrameOverride calm;
        calm.wind = true;
        if (!run.wind) r.set_frame_override(calm);
        rn::RenderSettings s = sd::check_settings(320, 180);
        s.shadows = false;
        s.aa_method = rn::AaMethod::Temporal;
        std::vector<std::uint8_t> px;
        for (std::uint32_t f = 0; f < 4; ++f) {
            sd::look_over(m, 40.0f + 0.4f * static_cast<float>(f), 30, 1.5f, 64.0f + 0.4f * static_cast<float>(f), 70);
            s.time_seconds = static_cast<double>(f) / 30.0;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        }
        sd::look_over(m, 41.6f, 30, 1.5f, 65.6f, 70);
        s.time_seconds = 4.0 / 30.0;
        rn::RenderSettings view = s;
        view.debug_view = rn::kMotionDebugView;
        JAGE_CHECK(r.render_to_float(m.stage.world, view, run.motion, error));
    }
    std::size_t moving = 0, sway = 0, still_apart = 0;
    float largest = 0;
    for (std::size_t i = 0; i < runs[0].motion.size() && i < runs[1].motion.size(); ++i) if (i % 4 < 2) largest = std::max(largest, std::fabs(runs[0].motion[i] - runs[1].motion[i]));
    std::printf("    the sway's largest motion difference %.6f\n", static_cast<double>(largest));
    for (std::size_t i = 0; i + 3 < runs[1].motion.size() && i + 3 < runs[0].motion.size() && i + 3 < runs[2].motion.size(); i += 4) {
        const float cam = std::fabs(runs[1].motion[i] - 0.5f) + std::fabs(runs[1].motion[i + 1] - 0.5f);
        moving += cam > 0.002f ? 1u : 0u;
        sway += std::fabs(runs[0].motion[i] - runs[1].motion[i]) + std::fabs(runs[0].motion[i + 1] - runs[1].motion[i + 1]) > 0.002f ? 1u : 0u;
        still_apart += std::fabs(runs[2].motion[i] - runs[1].motion[i]) + std::fabs(runs[2].motion[i + 1] - runs[1].motion[i + 1]) > 0.0005f ? 1u : 0u;
    }
    std::printf("    %zu pixels move with the camera, %zu more with the sway, %zu of the still cells' apart from the calm frame\n", moving, sway, still_apart);
    JAGE_CHECK(moving > runs[1].motion.size() / 8 && sway > 20);
}

// Acceptance (bug): a wind that rises an hour in moves the plants from frame to frame no faster than the strong wind does when it blows steadily
JAGE_TEST(render, a_rising_wind_an_hour_in_does_not_make_the_plants_tremble) {
    Gpu g;
    if (!g.start("vegetation rising wind")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.wind = 1;
    o.min_height = 0.8f;
    o.max_height = 1.2f;
    o.reach = 40;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    auto feature = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = feature.get();
    r.add_feature(std::move(feature));
    rn::RenderSettings s = sd::check_settings(320, 180);
    s.shadows = false;
    sd::look_over(m, 40, 30, 1.8f, 64, 42);
    constexpr double kHour = 3600, kFrame = 1.0 / 60.0, kLow = 4, kHigh = 12, kRise = 60;
    std::vector<std::uint8_t> px;
    // the wind an hour in: steady, or rising over a minute, with the way it has blown
    const auto largest = [&](bool rising) {
        double most = 0;
        for (int k = 0; k < 48; ++k) {
            const double t = (k / 4) * 4.0 + (k % 4) * kFrame, speed = rising ? kLow + (kHigh - kLow) * t / kRise : kHigh;
            rn::FrameOverride& f = r.frame_override();
            f.wind = true;
            f.wind_velocity[0] = static_cast<float>(speed); f.wind_velocity[1] = f.wind_velocity[2] = 0;
            f.wind_way = rising ? kLow * kHour + kLow * t + 0.5 * (kHigh - kLow) * t * t / kRise : kHigh * (kHour + t);
            s.time_seconds = kHour + t;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
            if (k % 4 < 2) continue;  // four frames at each of twelve moments: the first two only lead in
            const std::vector<float> v = velocity->pixels();
            for (std::size_t i = 0; i + 1 < v.size(); i += 2) most = std::max(most, static_cast<double>(std::hypot(v[i], v[i + 1])));
        }
        return most;
    };
    const double steady = largest(false), rising = largest(true);
    std::printf("    the plants move at most %.3f pixels a frame in a steady wind of 12 m/s, %.3f while it rises from 4 to 12\n", steady, rising);
    JAGE_CHECK(steady > 0.02 && rising <= 1.1 * steady);
}

// Acceptance of the gust fronts' motion: the velocity of a plant a front bends brings the last frame's picture onto this one
JAGE_TEST(render, a_gust_front_bends_the_plants_and_their_motion_says_so) {
    Gpu g;
    if (!g.start("vegetation gusts")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.wind = 1;
    o.min_height = 0.8f;
    o.max_height = 1.2f;
    o.reach = 40;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    auto feature = std::make_unique<rn::test::VelocityReader>(*g.dev);
    rn::test::VelocityReader* velocity = feature.get();
    r.add_feature(std::move(feature));
    jage::weather::Weather we;
    we.preset = jage::weather::WeatherPreset::Custom;
    we.wind_speed = 12; we.wind_direction = 90; we.gustiness = 0.8f;
    const jage::weather::ResolvedWeather air = jage::weather::resolve(we, 0, 60);
    rn::RenderSettings s = sd::check_settings(480, 270);
    s.shadows = false;
    sd::look_over(m, 40, 30, 1.8f, 64, 42);
    std::vector<std::uint8_t> last, now;
    double plain = 0, warped = 0, largest = 0;
    std::size_t moving = 0;
    const auto frame = [&](double at, std::vector<std::uint8_t>& px) {
        rn::FrameOverride& f = r.frame_override();
        f.wind = true;
        f.wind_velocity[0] = air.wind_speed; f.wind_velocity[1] = f.wind_velocity[2] = 0;
        f.gusts = jage::weather::gust_field(air, at);
        s.time_seconds = at;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    };
    for (int k = 0; k < 24; ++k) {
        frame(20.0 + k / 30.0, now);
        const std::vector<float> v = k > 0 ? velocity->pixels() : std::vector<float>{};
        for (std::uint32_t y = 1; k > 1 && y + 1 < s.height; ++y)
            for (std::uint32_t x = 1; x + 1 < s.width; ++x) {
                const std::size_t i = std::size_t{y} * s.width + x;
                const float vx = v[i * 2], vy = v[i * 2 + 1], length = std::hypot(vx, vy);
                largest = std::max(largest, static_cast<double>(length));
                if (length < 1.0f) continue;
                const long bx = std::lround(static_cast<float>(x) - vx), by = std::lround(static_cast<float>(y) - vy);
                if (bx < 0 || by < 0 || bx >= static_cast<long>(s.width) || by >= static_cast<long>(s.height)) continue;
                ++moving;
                for (std::size_t c = 0; c < 3; ++c) {
                    const int here = now[i * 4 + c];
                    plain += std::abs(here - static_cast<int>(last[i * 4 + c]));
                    warped += std::abs(here - static_cast<int>(last[(static_cast<std::size_t>(by) * s.width + static_cast<std::size_t>(bx)) * 4 + c]));
                }
            }
        last = now;
    }
    std::printf("    %zu pixels moved a pixel or more, at most %.1f; against the last frame they differ by %.2f where they stand and %.2f where their motion points\n", moving, largest,
                plain / static_cast<double>(std::max<std::size_t>(moving, 1) * 3), warped / static_cast<double>(std::max<std::size_t>(moving, 1) * 3));
    JAGE_CHECK(moving > 2000 && warped < 0.7 * plain);
    // the same moment again: nothing moves
    frame(20.0 + 23.0 / 30.0, now);
    double rest = 0;
    for (const float c : velocity->pixels()) rest = std::max(rest, static_cast<double>(std::fabs(c)));
    std::printf("    the same moment again: at most %.4f pixels\n", rest);
    JAGE_CHECK(rest < 0.01 && now == last);
}

// Every plant roots left of a block's edge, and the picture begins right of it: what it shows are the tops a front lays over the edge. The same
// rays drawn from a wider view, whose blocks are all in it, show the same; without the boxes' way over the edge none of them is drawn.
JAGE_TEST(render, a_plant_a_front_lays_into_the_picture_is_drawn) {
    Gpu g;
    if (!g.start("vegetation culled fronts")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.bend = true;
    o.min_height = 2.2f;
    o.max_height = 2.6f;
    o.card_width = 0.05f;
    o.wind = 3;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const std::vector<std::uint32_t> bare(64 * 128, vg::cell_word(vg::Cell{}));
    JAGE_CHECK(m.cells->set_cells(0, 0, vg::CellRect{64, 0, 64, 128}, bare, error));
    jage::weather::Weather we;
    we.preset = jage::weather::WeatherPreset::Custom;
    we.wind_speed = 18; we.wind_direction = 90; we.gustiness = 1; we.gust_size = 30;
    const jage::weather::ResolvedWeather air = jage::weather::resolve(we, 0, 60);
    // a level view turned by half its width: its left side is an upright plane along the edge, whatever the ground's height
    const jage::schema::Vec3 eye{64.4f, sd::ground_height(m, 64.4f, 30) + 1.5f, 30};
    sd::aim(m.stage, eye, {eye.x + 0.2498f, eye.y, eye.z + 1});
    const auto lies = [](const std::uint8_t* p) { return p[0] >= 24 && p[0] == p[1] && p[0] == p[2]; };
    std::size_t missing = 0, laid = 0;
    std::uint32_t blocks[2] = {};
    for (int k = 0; k < 4; ++k) {
        // the strongest front along the edge in two minutes, and the plants behind it
        const double now = 95.3 + 0.3 * k;
        rn::FrameOverride& f = r.frame_override();
        f.wind = true;
        f.wind_velocity[0] = 18; f.wind_velocity[1] = f.wind_velocity[2] = 0;
        f.gusts = jage::weather::gust_field(air, now);
        // three times the angle's tangent at three times the size: the middle ninth has the narrow view's pixels
        std::vector<std::uint8_t> narrow, wide;
        for (const bool whole : {false, true}) {
            rn::RenderSettings s = sd::check_settings(whole ? 480 : 160, whole ? 270 : 90);
            s.shadows = false;
            s.time_seconds = now;
            m.stage.world.get<rn::Camera>(m.stage.camera)->fov = whole ? 45.7207f : 16.0f;
            JAGE_CHECK(grow_all(r, m, s) && r.render_to_image(m.stage.world, s, whole ? wide : narrow, error));
            blocks[whole ? 1 : 0] += m.cells->stats().blocks;
        }
        for (std::size_t y = 0; y < 90; ++y)
            for (std::size_t x = 0; x < 160; ++x) {
                const bool there = lies(&wide[((y + 90) * 480 + x + 160) * 4]);
                laid += there ? 1 : 0;
                missing += there && !lies(&narrow[(y * 160 + x) * 4]) ? 1 : 0;
            }
    }
    std::printf("    %zu of %zu pixels of plants laid over the edge are missing, %u blocks drawn beside the wider view's %u\n", missing, laid, blocks[0], blocks[1]);
    JAGE_CHECK(laid > 5000 && missing < laid / 100 && blocks[0] < blocks[1]);
}

// The GPU stage bends every plant once a frame, the vertex stage under the CPU stage's lists by itself: one picture and one shadow. What the same
// stage drawn again at the same moment differs by is the shadows' grain, which goes on from frame to frame; the stages differ by no more.
JAGE_TEST(render, both_stages_bend_the_plants_alike_in_the_gusts) {
    Gpu g;
    if (!g.start("vegetation bent by both stages")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.min_height = 0.8f;
    o.max_height = 1.6f;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    jage::weather::Weather we;
    we.preset = jage::weather::WeatherPreset::Custom;
    we.wind_speed = 12; we.wind_direction = 40; we.gustiness = 0.8f;
    rn::FrameOverride& f = r.frame_override();
    f.wind = true;
    f.wind_velocity[0] = 12 * std::sin(40.0f * 0.01745329f); f.wind_velocity[2] = 12 * std::cos(40.0f * 0.01745329f);
    struct Shot { std::vector<std::uint8_t> px; bool gpu = false; std::uint64_t blocks = 0; };
    const auto shot = [&](bool cpu, bool gusts, bool shadows, double at) {
        Shot out;
        m.cells->set_stage(cpu ? jage::vegetation::StageMode::Cpu : jage::vegetation::StageMode::Gpu);
        for (int k = 0; k < 6; ++k) {
            const double seconds = at + (gusts ? k / 60.0 : 0.0);
            sd::look_over(m, 40 + (gusts ? 0.02f * static_cast<float>(k) : 0.0f), 30, 2.2f, 64, 42);
            f.gusts = gusts ? jage::weather::gust_field(jage::weather::resolve(we, 0, 60), seconds) : jage::weather::GustField{};
            rn::RenderSettings s = sd::check_settings(480, 270);
            s.shadows = shadows;
            s.time_seconds = seconds;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, out.px, error));
        }
        out.gpu = m.cells->stats().gpu;
        out.blocks = m.cells->stats().blocks;
        return out;
    };
    // the pixels two pictures differ in by more than `over`, their three channels together
    const auto apart = [](const Shot& a, const Shot& b, int over) {
        std::size_t n = a.px.size() == b.px.size() && !a.px.empty() ? 0 : 1000000;
        for (std::size_t i = 0; n < 1000000 && i + 3 < a.px.size(); i += 4) n += std::abs(a.px[i] - b.px[i]) + std::abs(a.px[i + 1] - b.px[i + 1]) + std::abs(a.px[i + 2] - b.px[i + 2]) > over ? 1u : 0u;
        return n;
    };
    for (const bool shadows : {false, true}) {
        const Shot even = shot(false, false, shadows, 20), even_again = shot(false, false, shadows, 20), even_cpu = shot(true, false, shadows, 20);
        if (!even.gpu) return;
        const std::size_t still = apart(even, even_again, 0), still_stage = apart(even, even_cpu, 0);
        const Shot gusty = shot(false, true, shadows, 20), again = shot(false, true, shadows, 20), cpu = shot(true, true, shadows, 20), later = shot(false, true, shadows, 20.25);
        const std::size_t floor = apart(gusty, again, 24), stage = apart(gusty, cpu, 24), moved = apart(gusty, later, 24);
        std::printf("    %s shadows, even wind: %zu pixels differ in the same stage again, %zu in the other; gusts: %zu and %zu, %zu after a quarter of a second, of %zu\n",
                    shadows ? "with" : "without", still, still_stage, floor, stage, moved, gusty.px.size() / 4);
        JAGE_CHECK(!even_cpu.gpu && !cpu.gpu && gusty.blocks == cpu.blocks && moved > 2000);
        if (shadows) JAGE_CHECK(still_stage < still + still / 2 + 20 && stage < floor + floor / 2 + 20);
        else JAGE_CHECK(still == 0 && still_stage == 0 && floor == 0 && stage < 20);
    }
}

// Bend tells a surface graph how far a front lays its plant down: nothing in an even wind, more and less over the meadow in a gusty one
// what a box or a kept shadow is told of a plant's bend is never less than the bend the stage makes
JAGE_TEST(render, no_plant_bends_further_or_faster_than_its_bound) {
    Gpu g;
    if (!g.start("vegetation bend bound")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.min_height = o.max_height = 1.2f;
    o.caster_reach = 30;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    jage::weather::Weather we;
    we.preset = jage::weather::WeatherPreset::Custom;
    we.wind_speed = 12; we.wind_direction = 90; we.gustiness = 0.8f;
    const jage::weather::ResolvedWeather air = jage::weather::resolve(we, 0, 60);
    rn::FrameOverride& f = r.frame_override();
    f.wind = true;
    f.wind_velocity[0] = air.wind_speed;
    rn::RenderSettings s = sd::check_settings(240, 136);
    sd::look_over(m, 40, 30, 2.2f, 64, 42);
    float angle = 0, rate = 0;
    std::size_t bends = 0;
    std::vector<std::uint8_t> px;
    for (int k = 0; k < 16; ++k)
        for (int step = 0; step < 2; ++step) {
            s.time_seconds = 20.0 + 0.7 * k + step / 60.0;
            f.gusts = jage::weather::gust_field(air, s.time_seconds);
            JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
            jage::vegetation::StageLists lists;
            if (step == 0) continue;
            JAGE_CHECK(m.cells->read_lists(lists, error));
            const std::vector<std::uint32_t>& words = lists.camera_bends;
            const auto& listed = lists.camera.instances;
            JAGE_CHECK(words.size() == listed.size());
            for (std::size_t i = 0; i < words.size(); ++i) {
                const float now = static_cast<float>(static_cast<std::int16_t>(words[i] & 0xFFFFu)) * 1.5f / 32767.0f, last = static_cast<float>(static_cast<std::int16_t>(words[i] >> 16u)) * 1.5f / 32767.0f;
                angle = std::max(angle, std::fabs(now));
                // whole plants near the eye: one that shrinks away swings faster on a shorter way
                const float x = static_cast<float>(jage::vegetation::record_x(listed[i])) / 128.0f - 40.0f, z = static_cast<float>(jage::vegetation::record_z(listed[i])) / 128.0f - 30.0f;
                if (x * x + z * z < 400.0f && jage::vegetation::record_rank(listed[i]) < 230) rate = std::max(rate, std::fabs(now - last) * 60.0f * static_cast<float>(listed[i].w[3] & 0xFFu) / 255.0f);
            }
            bends += words.size();
        }
    if (!m.cells->stats().gpu) return;
    const jage::vegetation::FrontBend most = jage::vegetation::front_bend(m.table.source.plants[0], m.table.source.gust_share, f.gusts, 1.0f);
    std::printf("    %zu bends: %.3f rad of at most %.3f, %.2f rad a second of at most %.2f\n", bends, static_cast<double>(angle), static_cast<double>(most.angle), static_cast<double>(rate), static_cast<double>(most.rate));
    JAGE_CHECK(bends > 1000 && angle <= most.angle && rate <= most.rate && angle > 0.5f * most.angle && rate > 0.15f * most.rate);
}

JAGE_TEST(render, a_surface_graph_reads_how_far_a_front_lays_its_plant_down) {
    Gpu g;
    if (!g.start("vegetation bend")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.bend = true;
    o.min_height = 0.8f;
    o.max_height = 1.2f;
    o.reach = 60;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::RenderSettings s = sd::check_settings(480, 270);
    s.shadows = false;
    s.time_seconds = 20;
    sd::look_over(m, 40, 30, 3.0f, 64, 42);
    std::size_t laid[2] = {};
    int least = 255, most = 0;
    for (const int gusty : {0, 1}) {
        jage::weather::Weather we;
        we.preset = jage::weather::WeatherPreset::Custom;
        we.wind_speed = 12; we.wind_direction = 90; we.gustiness = gusty != 0 ? 0.8f : 0.0f;
        rn::FrameOverride& f = r.frame_override();
        f.wind = true;
        f.wind_velocity[0] = 12;
        f.gusts = jage::weather::gust_field(jage::weather::resolve(we, 0, 60), 20.0);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] != px[i + 1] || px[i] != px[i + 2] || px[i] < 24) continue;
            ++laid[gusty];
            if (gusty != 0) { least = std::min<int>(least, px[i]); most = std::max<int>(most, px[i]); }
        }
    }
    std::printf("    pixels of plants laid down: %zu in the even wind, %zu in the gusts, from %d to %d\n", laid[0], laid[1], least, most);
    JAGE_CHECK(laid[0] < laid[1] / 50 && laid[1] > 5000 && most > 2 * least);
}

static void split_sway(bool fsr) {
    Gpu g;
    if (!g.start("vegetation split motion")) return;
    if (fsr && !rn::upscaler_refusal(g.dev->capabilities(), rn::UpscalerBackend::Fsr).empty()) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.wind = 3;
    o.min_height = 0.8f;
    o.max_height = 1.2f;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 40, 30, 1.5f, 64, 70);
    // two still cameras of one pose side by side: the right half is the frame camera's, the left one the lower camera's
    jage::ecs::World& world = m.stage.world;
    rn::Camera* frame = world.get<rn::Camera>(m.stage.camera);
    frame->viewport = {0.5f, 0, 0.5f, 1};
    frame->priority = 1;
    const rn::Camera copy = *frame;
    const jage::scene::Transform pose = *world.get<jage::scene::Transform>(m.stage.camera);
    const jage::ecs::Entity lower = world.create<jage::scene::Transform, rn::Camera>();
    *world.get<jage::scene::Transform>(lower) = pose;
    *world.get<rn::Camera>(lower) = copy;
    world.get<rn::Camera>(lower)->viewport = {0, 0, 0.5f, 1};
    world.get<rn::Camera>(lower)->priority = 0;
    world.get<rn::Camera>(lower)->main = false;
    world.advance_tick();
    rn::RenderSettings s = sd::check_settings(640, 180);
    s.shadows = false;
    s.aa_method = rn::AaMethod::Temporal;
    if (fsr) {
        s.upscaler = rn::UpscalerBackend::Fsr;
        s.upscaler_mode = rn::UpscalerMode::NativeAa;
    }
    std::vector<std::uint8_t> px;
    for (std::uint32_t f = 0; f < 4; ++f) {
        s.time_seconds = static_cast<double>(f) / 30.0;
        JAGE_CHECK(r.render_to_image(world, s, px, error));
    }
    if (fsr) JAGE_CHECK(r.upscaler_status().active == rn::UpscalerBackend::Fsr);
    s.time_seconds = 4.0 / 30.0;
    s.debug_view = rn::kMotionDebugView;
    std::vector<float> motion;
    JAGE_CHECK(r.render_to_float(world, s, motion, error));
    if (motion.size() < static_cast<std::size_t>(s.width) * s.height * 4) return;
    std::size_t sways[2] = {0, 0}, apart = 0;
    for (std::uint32_t y = 0; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width / 2; ++x) {
            const float* l = &motion[(static_cast<std::size_t>(y) * s.width + x) * 4];
            const float* f = l + static_cast<std::size_t>(s.width / 2) * 4;
            sways[0] += std::fabs(l[0] - 0.5f) + std::fabs(l[1] - 0.5f) > 0.002f ? 1u : 0u;
            sways[1] += std::fabs(f[0] - 0.5f) + std::fabs(f[1] - 0.5f) > 0.002f ? 1u : 0u;
            apart += std::fabs(l[0] - f[0]) + std::fabs(l[1] - f[1]) > 0.0005f ? 1u : 0u;
        }
    std::printf("    swaying pixels: lower camera %zu, frame camera %zu, %zu apart\n", sways[0], sways[1], apart);
    JAGE_CHECK(sways[1] > 20 && apart == 0);
}

JAGE_TEST(render, the_lower_camera_of_a_split_screen_writes_the_sway) { split_sway(false); }
JAGE_TEST(render, the_lower_camera_keeps_its_sway_when_fsr_resolves_the_frame) { split_sway(true); }

JAGE_TEST(render, ground_cover_cells_under_a_pan_converge_at_both_temporal_qualities) {
    Gpu g;
    if (!g.start("vegetation temporal convergence")) return;
    if (!rn::temporal_capable(g.dev->capabilities())) return;
    using Frames = std::vector<std::vector<float>>;
    const auto setup = [&](rn::Renderer& r, sd::Meadow& m, std::string& error) {
        sd::MeadowOptions options;
        options.cards = true;
        options.wind = 3;
        options.min_height = 0.8f;
        options.max_height = 1.2f;
        return r.init(error) && sd::build_meadow(r, options, m, error);
    };
    const auto pose = [](sd::Meadow& m, rn::RenderSettings& settings, std::uint32_t frame) {
        const float shift = 0.05f * static_cast<float>(frame);
        sd::look_over(m, 40.0f + shift, 30, 1.5f, 64.0f + shift, 70);
        settings.time_seconds = static_cast<double>(frame) / 30.0;
    };
    const auto settings_for = [](rn::AaMethod method, rn::AaTemporalQuality quality) {
        rn::RenderSettings s = sd::check_settings(320, 180);
        s.shadows = false;
        s.post = true;
        s.aa_method = method;
        s.aa_temporal_quality = quality;
        s.aa_sharpness = 0;
        return s;
    };
    const auto run = [&](rn::AaMethod method, rn::AaTemporalQuality quality, Frames& output) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        std::string error;
        JAGE_CHECK(setup(r, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return false; }
        rn::RenderSettings settings = settings_for(method, quality);
        if (!grow_all(r, m, settings)) return false;
        for (std::uint32_t frame = 1; frame <= 64; ++frame) {
            pose(m, settings, frame);
            std::vector<float> image;
            if (!r.render_to_float(m.stage.world, settings, image, error)) return false;
            if (frame >= 49) output.push_back(std::move(image));
        }
        if (method == rn::AaMethod::Temporal) JAGE_CHECK(r.stats().aa_method == static_cast<std::uint32_t>(method) && r.stats().history_valid);
        return true;
    };
    Frames truth, plain, high, low;
    std::vector<std::vector<bool>> plants;
    JAGE_CHECK(run(rn::AaMethod::None, rn::AaTemporalQuality::High, plain));
    JAGE_CHECK(run(rn::AaMethod::Temporal, rn::AaTemporalQuality::High, high));
    JAGE_CHECK(run(rn::AaMethod::Temporal, rn::AaTemporalQuality::Low, low));
    for (std::uint32_t judged = 49; judged <= 64; ++judged) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        std::string error;
        JAGE_CHECK(setup(r, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::RenderSettings settings = settings_for(rn::AaMethod::None, rn::AaTemporalQuality::High);
        JAGE_CHECK(grow_all(r, m, settings));
        std::vector<float> image;
        for (std::uint32_t frame = 1; frame <= judged; ++frame) {
            pose(m, settings, frame);
            JAGE_CHECK(r.render_to_float(m.stage.world, settings, image, error));
        }
        std::vector<double> total(image.size(), 0.0);
        settings.reference_offset = true;
        settings.mip_bias = rn::kMipBiasMin;  // each offset with the texture levels of four times the size
        for (std::uint32_t y = 0; y < 4; ++y) for (std::uint32_t x = 0; x < 4; ++x) {
            settings.reference_offset_pixels[0] = (static_cast<float>(x) + 0.5f) * 0.25f - 0.5f;
            settings.reference_offset_pixels[1] = (static_cast<float>(y) + 0.5f) * 0.25f - 0.5f;
            std::vector<float> offset;
            JAGE_CHECK(r.render_to_float(m.stage.world, settings, offset, error) && offset.size() == total.size());
            if (offset.size() != total.size()) return;
            for (std::size_t i = 0; i < total.size(); ++i) total[i] += static_cast<double>(offset[i]) / 16.0;
        }
        truth.emplace_back(total.size());
        for (std::size_t i = 0; i < total.size(); ++i) truth.back()[i] = static_cast<float>(total[i]);
        settings.reference_offset = false;
        settings.mip_bias = rn::kMipBiasAuto;
        std::vector<std::uint8_t> pixels;
        plants.push_back(plant_mask(r, m, settings, pixels));
    }
    JAGE_CHECK(truth.size() == 16 && plain.size() == truth.size() && high.size() == truth.size() && low.size() == truth.size() && plants.size() == truth.size());
    if (truth.size() != 16 || plain.size() != truth.size() || high.size() != truth.size() || low.size() != truth.size() || plants.size() != truth.size()) return;
    double e_none = 0, e_high = 0, e_low = 0;
    std::size_t counted = 0;
    for (std::size_t f = 0; f < truth.size(); ++f) {
        JAGE_CHECK(plain[f].size() == truth[f].size() && high[f].size() == truth[f].size() && low[f].size() == truth[f].size());
        if (plain[f].size() != truth[f].size() || high[f].size() != truth[f].size() || low[f].size() != truth[f].size()) return;
        for (std::size_t i = 0; i < plants[f].size(); ++i) {
            if (!plants[f][i]) continue;
            ++counted;
            for (std::size_t c = 0; c < 3; ++c) {
                const std::size_t at = i * 4 + c;
                const double target = rn::aa_level(static_cast<double>(truth[f][at]));
                e_none += std::fabs(rn::aa_level(static_cast<double>(plain[f][at])) - target);
                e_high += std::fabs(rn::aa_level(static_cast<double>(high[f][at])) - target);
                e_low += std::fabs(rn::aa_level(static_cast<double>(low[f][at])) - target);
            }
        }
    }
    JAGE_CHECK(counted > 16000 && e_none > 0);
    if (counted == 0) return;
    const double samples = 3.0 * static_cast<double>(counted);
    std::printf("    vegetation E: none %.3f, high %.3f, low %.3f over %zu plant pixels\n", e_none / samples, e_high / samples, e_low / samples, counted);
    JAGE_CHECK(e_high <= 0.95 * e_none && e_low <= 0.95 * e_none);
}

// The temporal method's contract (manual 15): a cut-out card that states nothing is a surface, its motion and a reactive value of 0
JAGE_TEST(render, cut_out_cells_write_the_response_their_material_states) {
    Gpu g;
    if (!g.start("vegetation's temporal response")) return;
    if (!g.dev->capabilities().independent_blend) { std::printf("    the device runs no temporal method\n"); return; }
    struct Run { std::string_view response; bool still; std::vector<float> motion, marker, reactive; };
    Run runs[4] = {{"", false, {}, {}, {}}, {"surface_reactive", false, {}, {}, {}}, {"none", false, {}, {}, {}}, {"", true, {}, {}, {}}};
    float jittered = 0;
    for (Run& run : runs) {
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.cards = true;
        o.still = run.still;
        o.response = run.response;
        o.wind = 3;
        o.min_height = 0.8f;
        o.max_height = 1.2f;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        rn::test::VelocityReader* velocity = reader.get();
        r.add_feature(std::move(reader));
        rn::RenderSettings s = sd::check_settings(320, 180);
        s.shadows = false;
        s.aa_method = rn::AaMethod::Temporal;
        JAGE_CHECK(grow_all(r, m, s));
        sd::look_over(m, 40, 30, 1.5f, 64, 70);
        std::vector<std::uint8_t> px;
        for (std::uint32_t f = 0; f < 8; ++f) {
            s.time_seconds = static_cast<double>(f) / 30.0;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
            if (run.still && f > 0) for (const float v : velocity->pixels()) jittered = std::max(jittered, std::fabs(v));
        }
        JAGE_CHECK(velocity->saw_velocity && velocity->channels() == 4);
        run.motion = velocity->pixels();
        run.marker = velocity->marker();
        run.reactive = velocity->reactive();
    }
    const std::size_t pixels = runs[1].reactive.size();
    JAGE_CHECK(pixels == 320u * 180u);
    for (const Run& run : runs) JAGE_CHECK(run.reactive.size() == pixels && run.marker.size() == pixels && run.motion.size() == pixels * 2);
    if (pixels != 320u * 180u || runs[1].marker.size() != pixels || runs[0].motion.size() != pixels * 2 || runs[2].motion.size() != pixels * 2) return;
    // the plants' pixels are those the stated scale marks
    std::size_t plants = 0, off_scale = 0, sways = 0, apart = 0, reactive = 0, none_moves = 0, marker_misses = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        reactive += runs[0].reactive[i] != 0 || runs[2].reactive[i] != 0 ? 1u : 0u;
        none_moves += std::fabs(runs[2].motion[i * 2]) + std::fabs(runs[2].motion[i * 2 + 1]) > 0.01f ? 1u : 0u;
        apart += runs[0].motion[i * 2] != runs[1].motion[i * 2] || runs[0].motion[i * 2 + 1] != runs[1].motion[i * 2 + 1] ? 1u : 0u;
        const bool plant = runs[1].reactive[i] != 0;
        marker_misses += runs[1].marker[i] != (plant ? 1.0f : 0.0f) ? 1u : 0u;
        if (!plant) continue;
        ++plants;
        off_scale += std::fabs(runs[1].reactive[i] - 0.25f) > 0.003f ? 1u : 0u;
        sways += std::fabs(runs[0].motion[i * 2]) + std::fabs(runs[0].motion[i * 2 + 1]) > 0.05f ? 1u : 0u;
    }
    std::printf("    %zu plant pixels, %zu sway past 0.05 pixels a frame; stated scale missed on %zu, marker mismatches %zu, reactive without one on %zu, motion of the two surfaces apart on %zu, of `none` on %zu; still cells under jitter at most %.5f pixels\n",
                plants, sways, off_scale, marker_misses, reactive, apart, none_moves, static_cast<double>(jittered));
    JAGE_CHECK(plants > 1000 && sways > plants / 4 && off_scale == 0 && marker_misses == 0 && reactive == 0 && apart == 0 && none_moves == 0 && jittered < 0.01f);
}

JAGE_TEST(render, a_still_cell_writes_the_cameras_motion_alone) {
    Gpu g;
    if (!g.start("vegetation still cells")) return;
    std::string error;
    std::vector<float> motion[2];
    for (int k = 0; k < 2; ++k) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.still = k == 0;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        rn::FrameOverride calm;
        calm.wind = true;
        if (k == 1) r.set_frame_override(calm);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        s.aa_method = rn::AaMethod::Temporal;
        std::vector<std::uint8_t> px;
        for (std::uint32_t f = 0; f < 4; ++f) {
            sd::look_over(m, 40.0f + 0.4f * static_cast<float>(f), 30, 3, 64.0f + 0.4f * static_cast<float>(f), 70);
            s.time_seconds = static_cast<double>(f) / 30.0;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        }
        rn::RenderSettings view = s;
        view.debug_view = rn::kMotionDebugView;
        JAGE_CHECK(r.render_to_float(m.stage.world, view, motion[k], error));
    }
    // still cells under the scene wind against every cell under no wind: the camera's motion alone in both
    float largest = 0;
    for (std::size_t i = 0; i < motion[0].size() && i < motion[1].size(); ++i) if (i % 4 < 2) largest = std::max(largest, std::fabs(motion[0][i] - motion[1][i]));
    std::printf("    still cells under the wind differ from the calm frame by at most %.6f\n", static_cast<double>(largest));
    JAGE_CHECK(!motion[0].empty() && largest < 0.0005f);
}

// Cells swaying in the scene wind move with the shader time alone: the contact shadows never hold while they draw.
JAGE_TEST(render, cells_in_the_wind_keep_their_contact_shadow_following_the_time) {
    Gpu g;
    if (!g.start("vegetation contact shadows")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.wind = 3;
    o.min_height = 0.8f;
    o.max_height = 1.2f;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 40, 30, 1.5f, 64, 70);
    rn::RenderSettings s = sd::check_settings(320, 180);
    s.contact_shadows = rn::ContactShadowsTier::High;
    s.debug_view = 21;
    s.time_seconds = 1.0;
    auto apart = [](const std::vector<float>& a, const std::vector<float>& b, float& largest) {
        std::size_t n = 0;
        largest = 0;
        for (std::size_t i = 0; i < a.size() && i < b.size(); i += 4) { const float d = std::fabs(a[i] - b[i]); largest = std::max(largest, d); n += d > 0.1f ? 1u : 0u; }
        return n;
    };
    std::vector<float> held, moved, fresh;
    r.reset_history();
    for (int f = 0; f < 17; ++f) JAGE_CHECK(r.render_to_float(m.stage.world, s, held, error));
    JAGE_CHECK(r.stats().vegetation_draws > 0);
    s.time_seconds = 1.7;
    for (int f = 0; f < 16; ++f) JAGE_CHECK(r.render_to_float(m.stage.world, s, moved, error));
    r.reset_history();
    for (int f = 0; f < 16; ++f) JAGE_CHECK(r.render_to_float(m.stage.world, s, fresh, error));
    float largest_stale = 0, largest_behind = 0;
    const std::size_t stale = apart(held, fresh, largest_stale), behind = apart(moved, fresh, largest_behind);
    std::printf("    cells in the wind: changed px=%zu, behind px=%zu, largest behind %.4f\n", stale, behind, static_cast<double>(largest_behind));
    JAGE_CHECK(stale >= 20u);
    JAGE_CHECK(behind * 10u <= stale);
}

JAGE_TEST(render, casters_reach_the_moving_tiles_with_nothing_else_moving) {
    Gpu g;
    if (!g.start("vegetation casters")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.caster_reach = 40;
    o.wind = 3;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // a point light beside the cells: no cell gives it a moving layer
    const jage::ecs::Entity lamp = m.stage.world.create<jage::scene::Transform, rn::Light>();
    rn::Light* l = m.stage.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point;
    l->range = 12;
    l->shadows = true;
    rn::set_reference_intensity(*l, 2.0f);
    m.stage.world.get<jage::scene::Transform>(lamp)->position = {50, sd::ground_height(m, 50, 45) + 3, 45};
    sd::look_over(m, 40, 30, 4, 64, 70);
    rn::RenderSettings s = sd::check_settings(160, 90);
    s.sun_shadow_cache = true;
    s.local_shadow_cache = true;
    std::vector<std::uint8_t> px;
    std::uint32_t caster_draws = 0, moving_levels = 0, lamp_moving = 0;
    for (std::uint32_t f = 0; f < 6; ++f) {
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        if (f < 3) continue;
        caster_draws += r.stats().vegetation_shadow_draws;
        for (const rn::SunShadowLightState& sun : r.sun_shadow_state().suns) for (const rn::SunShadowLevelState& lv : sun.levels) moving_levels += lv.moving ? 1u : 0u;
        for (const rn::LocalShadowLightState& ll : r.local_shadow_state().lights) lamp_moving += ll.moving_faces;
    }
    std::printf("    frames 3 to 5: %u caster draws, %u moving sun tiles, %u moving faces of the lamp; %llu casters in the list\n", caster_draws, moving_levels, lamp_moving,
                static_cast<unsigned long long>(m.cells->stats().casters));
    JAGE_CHECK(m.cells->stats().casters > 0 && caster_draws > 0 && moving_levels > 0 && lamp_moving == 0);
    // the switch: no caster, no caster draw
    m.cells->set_casters(false);
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    JAGE_CHECK(r.stats().vegetation_shadow_draws == 0 && m.cells->stats().casters == 0);
}

namespace {
// The meadow's plants casting under a sun whose levels are kept over frames
struct Shade {
    rn::Renderer r;
    sd::Meadow m;
    rn::RenderSettings s = sd::check_settings(160, 90);
    std::string error;
    std::vector<std::uint8_t> px;
    explicit Shade(Gpu& g) : r(*g.dev) {}
    bool open(const sd::MeadowOptions& o, float wind, vg::StageMode stage) {
        if (!r.init(error) || !sd::build_meadow(r, o, m, error)) { std::printf("    %s\n", error.c_str()); return false; }
        blow(wind);
        m.cells->set_stage(stage);
        s.sun_shadow_cache = true;
        s.contact_shadows = rn::ContactShadowsTier::Off;  // they keep a history over frames and shade the plants once more
        sd::look_over(m, 40, 30, 4, 64, 70);
        return grow_all(r, m, s) && run(4);
    }
    void blow(float speed, double way = -1) { rn::FrameOverride f; f.wind = true; f.wind_velocity[0] = speed; f.wind_way = way; r.set_frame_override(f); }
    bool run(int frames) {
        for (int f = 0; f < frames; ++f) { s.time_seconds += 1.0 / 60.0; if (!r.render_to_image(m.stage.world, s, px, error)) return false; }
        return true;
    }
    [[nodiscard]] std::vector<rn::SunShadowLevelState> levels() const { const rn::SunShadowState st = r.sun_shadow_state(); return st.suns.empty() ? std::vector<rn::SunShadowLevelState>{} : st.suns.front().levels; }
    // the last frame again with every level drawn from the casters there are
    std::vector<std::uint8_t> whole() {
        rn::RenderSettings u = s;
        u.sun_shadow_cache = false;
        std::vector<std::uint8_t> out;
        JAGE_CHECK(r.render_to_image(m.stage.world, u, out, error));
        return out;
    }
    std::vector<std::uint8_t> without_casters() {
        m.cells->set_casters(false);
        const std::vector<std::uint8_t> out = whole();
        m.cells->set_casters(true);
        return out;
    }
};
// The height of each plant in the static tiles, in the thinning's steps, every level drawn anew.
using Stands = std::map<std::array<std::uint32_t, 3>, std::uint32_t>;
Stands stands(Shade& t) {
    t.r.empty_sun_shadow_cache();
    JAGE_CHECK(t.run(1));
    Stands out;
    for (const vg::CasterList& l : t.m.cells->caster_lists())
        for (const vg::Record& r : l.plants.instances) out[{r.w[0], r.w[1], r.w[2] & 0x3FFFu}] = ((r.w[2] >> 14) & 0xFFu) + 1;
    return out;
}
// how much two pictures differ, over every channel
std::uint64_t amount(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) n += static_cast<std::uint64_t>(std::abs(a[i] - b[i]));
    return n;
}
// pixels a channel of which differs by more than `by`
std::size_t apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int by = 0) {
    std::size_t n = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) n += std::abs(a[i] - b[i]) > by || std::abs(a[i + 1] - b[i + 1]) > by || std::abs(a[i + 2] - b[i + 2]) > by ? 1u : 0u;
    return n;
}
std::vector<vg::StageMode> stages(Gpu& g) {
    std::vector<vg::StageMode> out{vg::StageMode::Cpu};
    if (vg::gpu::capable(g.dev->capabilities())) out.push_back(vg::StageMode::Gpu);
    return out;
}
const char* stage_name(vg::StageMode m) { return m == vg::StageMode::Gpu ? "GPU" : "CPU"; }
}  // namespace

JAGE_TEST(render, the_highest_ranks_cast_at_full_height_near_the_eye) {
    Gpu g;
    if (!g.start("full density shadows")) return;
    Shade t(g);
    sd::MeadowOptions o;
    o.caster_reach = 40;
    t.s.vegetation_density = t.s.vegetation_reach = 1;
    if (!t.open(o, 0, vg::StageMode::Cpu)) { JAGE_CHECK(false); return; }
    const auto shadows = stands(t);
    for (const auto rank : {245u, 255u}) {
        std::uint32_t found = 0, full = 0;
        for (const auto& r : t.m.cells->camera_lists().instances) {
            if (vg::record_rank(r) != rank) continue;
            const float dx = static_cast<float>(vg::record_x(r)) / 128 - 40, dz = static_cast<float>(vg::record_z(r)) / 128 - 30;
            if (dx * dx + dz * dz > 25 * 25) continue;
            const auto at = shadows.find({r.w[0], r.w[1], r.w[2] & 0x3FFFu});
            if (at == shadows.end()) continue;
            ++found;
            full += at->second == 26 ? 1u : 0u;
        }
        std::printf("    rank %u: %u of %u shadows at full height\n", rank, full, found);
        JAGE_CHECK(found > 0 && full == found);
    }
}

// The bars shade both the ground and the plants. Only the cut-out plants keep the fixed filter's pixels.
JAGE_TEST(render, a_cut_out_plant_takes_the_plain_filter_of_a_soft_sun) {
    Gpu g;
    if (!g.start("plants under a soft sun")) return;
    for (const bool cards : {true, false}) {
        Shade t(g);
        sd::MeadowOptions o;
        o.cards = cards;
        o.lit = true;
        o.occlusion_view = "open";
        o.still = true;
        o.min_height = 0.8f;
        o.max_height = 1.2f;
        t.s.depth_normals_prepass = false;
        t.s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
        if (!t.open(o, 0, vg::StageMode::Cpu)) { JAGE_CHECK(false); return; }
        sd::look_over(t.m, 64, 64, 4, 58, 58);
        auto& world = t.m.stage.world;
        world.get<rn::Camera>(t.m.stage.camera)->clear_color = {0, 0, 0, 1};
        world.get<rn::Light>(t.m.stage.sun)->source_angle = 3;
        t.r.bind_mesh(1, t.r.meshes().add_primitive("meadow/bar", rn::make_cube(1)));
        const auto material = t.r.create_material("meadow/bar", rn::RuntimeMaterial("Lit"));
        for (int z = 36; z <= 66; z += 2) {
            const auto bar = world.create<jage::scene::Transform, rn::MeshRenderer>();
            auto& tr = *world.get<jage::scene::Transform>(bar);
            tr.position = {56, 5, static_cast<float>(z)};
            tr.scale = {40, 0.1f, 1};
            auto& mr = *world.get<rn::MeshRenderer>(bar);
            mr.mesh.id = 1;
            mr.material.id = material;
            mr.shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        }
        world.advance_tick();
        t.s.debug_view = 2;  // the plants have the ground's colour but different normals
        const auto mask = plant_mask(t.r, t.m, t.s, t.px);
        t.s.debug_view = 0;
        t.s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
        const auto plain = t.whole();
        t.s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        const auto lit = t.whole();
        t.s.debug_view = 28;
        const auto width = t.whole();
        if (plain.size() != mask.size() * 4 || lit.size() != plain.size() || width.size() != plain.size()) { JAGE_CHECK(false); return; }
        std::size_t plants = 0, searched = 0, ground = 0, changed = 0, changed_ground = 0;
        for (std::size_t p = 0; p < mask.size(); ++p) {
            const std::size_t i = p * 4;
            plants += mask[p] ? 1u : 0u;
            if (width[i] + width[i + 1] + width[i + 2] > 6) ++(mask[p] ? searched : ground);
            if (std::memcmp(&plain[i], &lit[i], 3) != 0) ++(mask[p] ? changed : changed_ground);
        }
        std::printf("    %s plants: %zu pixels, %zu with a soft edge, %zu of the ground, %zu plant and %zu ground pixels differ from the fixed filter\n",
                    cards ? "cut-out" : "solid", plants, searched, ground, changed, changed_ground);
        JAGE_CHECK(plants > 200 && ground > 20 && changed_ground > 20);
        JAGE_CHECK(cards ? searched == 0 && changed == 0 : searched > 20 && changed > 20);
    }
}

// Manual 48, "Sun shadows": plants no wind moves rest in the levels' static tiles as any caster at rest does, and a frame that changes nothing draws none.
JAGE_TEST(render, plants_at_rest_stand_in_the_suns_kept_tiles) {
    Gpu g;
    if (!g.start("plants at rest under a sun")) return;
    for (const vg::StageMode stage : stages(g))
        for (const bool windy : {false, true}) {
            Shade t(g);
            sd::MeadowOptions o;
            o.caster_reach = 40;
            o.wind = 3;
            o.still = windy;  // the wind blows over still cells, or nowhere
            JAGE_CHECK(t.open(o, windy ? 6.0f : 0.0f, stage));
            std::uint32_t draws = 0, drawn = 0, moving = 0;
            for (int f = 0; f < 6; ++f) {
                JAGE_CHECK(t.run(1));
                draws += t.r.stats().vegetation_shadow_draws;
                for (const rn::SunShadowLevelState& l : t.levels()) { drawn += l.draw != rn::SunLevelDraw::Kept || l.rects != 0 ? 1u : 0u; moving += l.moving ? 1u : 0u; }
            }
            const std::uint64_t casters = t.m.cells->stats().casters;
            const std::vector<std::uint8_t> stood = t.px;
            // a camera that turns by a quarter of the circle in a frame finds every shadow there
            constexpr float kAt[4][2] = {{64, 70}, {80, 6}, {16, 2}, {6, 54}};
            std::vector<std::uint8_t> turned[4];
            for (int k = 0; k < 4; ++k) { sd::look_over(t.m, 40, 30, 4, kAt[k][0], kAt[k][1]); JAGE_CHECK(t.run(1)); draws += t.r.stats().vegetation_shadow_draws; for (const rn::SunShadowLevelState& l : t.levels()) drawn += l.draw != rn::SunLevelDraw::Kept || l.rects != 0 ? 1u : 0u; turned[k] = t.px; }
            std::size_t off = 0, shaded = 0;
            for (int k = 0; k < 4; ++k) { sd::look_over(t.m, 40, 30, 4, kAt[k][0], kAt[k][1]); off += apart(turned[k], t.whole()); }
            sd::look_over(t.m, 40, 30, 4, 64, 70);
            off += apart(stood, t.whole());
            shaded = apart(stood, t.without_casters());
            std::printf("    %s stage, %s: %llu casters; ten frames, four of them turning: %u caster draws, %u levels drawn, %u moving tiles; %zu pixels off the frames drawn whole, %zu under their shadows\n", stage_name(stage),
                        windy ? "wind over still cells" : "no wind", static_cast<unsigned long long>(casters), draws, drawn, moving, off, shaded);
            JAGE_CHECK(casters > 100 && draws == 0 && drawn == 0 && moving == 0 && off == 0 && shaded > 200);
        }
}

// The levels hold the same depths whether the sun has a size or none: a plant's mask is read once in both.
JAGE_TEST(render, a_plants_mask_is_read_once_in_a_soft_sun) {
    Gpu g;
    if (!g.start("cut-out plants under a soft sun")) return;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.cards = true;
        o.caster_reach = 40;
        t.s.shadow_penumbra = rn::ShadowPenumbraTier::High;
        t.s.shadow_straight_edges = false;
        JAGE_CHECK(t.open(o, 0, stage));
        std::vector<float> depths[3];
        std::uint32_t side = 0;
        for (int k = 0; k < 3; ++k) {  // a point, a disc, no plants
            t.m.stage.world.get<rn::Light>(t.m.stage.sun)->source_angle = k == 1 ? 0.53f : 0.0f;
            t.m.stage.world.advance_tick();
            (void)(k == 2 ? t.without_casters() : t.whole());
            JAGE_CHECK(t.r.read_shadow_atlas(depths[k], side));
        }
        std::size_t apart = 0, plants = 0;
        for (std::size_t i = 0; i < depths[0].size() && i < depths[1].size() && i < depths[2].size(); ++i) { apart += depths[0][i] != depths[1][i] ? 1u : 0u; plants += depths[0][i] != depths[2][i] ? 1u : 0u; }
        std::printf("    %s stage: %zu texels of plants, %zu of them other under the soft sun\n", stage_name(stage), plants, apart);
        JAGE_CHECK(plants > 200 && apart == 0);
    }
}

// A block whose cells are cleared takes its shadows with it in that frame, one that is painted brings them, and each draws its place of the levels alone.
JAGE_TEST(render, a_block_that_leaves_or_appears_draws_its_place_alone_in_the_same_frame) {
    Gpu g;
    if (!g.start("a painted block under a sun")) return;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.caster_reach = 40;
        JAGE_CHECK(t.open(o, 0, stage));
        const std::vector<std::uint8_t> before = t.px;
        const std::vector<std::uint32_t> all = sd::meadow_cells(o, 128), none(256, 0u);
        std::vector<std::uint32_t> block(256);
        for (std::uint32_t z = 0; z < 16; ++z) std::copy_n(all.begin() + (48 + z) * 128 + 48, 16, block.begin() + z * 16);
        for (const bool clear : {true, false}) {
            JAGE_CHECK(t.m.cells->set_cells(0, 0, vg::CellRect{48, 48, 16, 16}, clear ? none : block, t.error) && t.run(1));
            const rn::SunShadowState st = t.r.sun_shadow_state();
            const std::vector<std::uint8_t> frame = t.px;
            const std::size_t off = apart(frame, t.whole()), changed = apart(frame, before);
            std::printf("    %s stage, the block %s: %u rects, %u levels drawn whole, %u moving tiles; %zu pixels off the frame drawn whole, %zu off the frame before the edit\n", stage_name(stage),
                        clear ? "cleared" : "painted again", st.rects, st.drawn, st.moving + st.moving_kept, off, changed);
            JAGE_CHECK(st.rects > 0 && st.drawn == 0 && st.moving + st.moving_kept == 0 && off == 0 && (clear ? changed > 50 : changed == 0));
            JAGE_CHECK(t.run(3));
        }
    }
}

// The blocks at the rim of the casters' reach change as the eye walks, each once the eye has walked an eighth of its distance: no level draws whole for them,
// most frames draw none, the shadows of a standing eye grow and shrink bit by bit until they stand, and a jump or a cut is right in its first frame.
JAGE_TEST(render, a_walking_eye_draws_no_level_whole_for_its_plants) {
    Gpu g;
    if (!g.start("a walk among plants under a sun")) return;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.caster_reach = 40;
        JAGE_CHECK(t.open(o, 0, stage));
        struct Walk { std::uint32_t whole = 0, changed = 0; } walks[2];
        for (int w = 0; w < 2; ++w) {
            t.m.cells->set_casters(w == 0);
            sd::look_over(t.m, 40, 30, 4, 64, 70);
            JAGE_CHECK(t.run(4));
            for (int f = 1; f <= 120; ++f) {
                const float x = 5.0f / 60.0f * static_cast<float>(f);
                sd::look_over(t.m, 40 + x, 30, 4, 64 + x, 70);
                JAGE_CHECK(t.run(1));
                const rn::SunShadowState st = t.r.sun_shadow_state();
                walks[w].whole += st.drawn;
                walks[w].changed += st.rects != 0 ? 1u : 0u;
            }
        }
        t.m.cells->set_casters(true);
        std::printf("    %s stage, 120 frames at 5 m/s: %u levels drawn whole and %u without plants, %u frames with a changed block\n", stage_name(stage), walks[0].whole, walks[1].whole, walks[0].changed);
        JAGE_CHECK(walks[0].whole == walks[1].whole && walks[0].changed > 0 && walks[0].changed < 60);
        for (const float speed : {1.4f, 20.0f}) {
            // what each eye on the way sees at once
            std::vector<Stands> seen;
            for (int f = 0; f <= 60; ++f) {
                const float at = speed / 60.0f * static_cast<float>(f);
                sd::look_over(t.m, 40 + at, 30, 4, 64 + at, 70);
                t.r.cut_camera();
                seen.push_back(stands(t));
            }
            sd::look_over(t.m, 40, 30, 4, 64, 70);
            t.r.cut_camera();
            JAGE_CHECK(t.run(2));
            float x = 0;
            for (int f = 1; f <= 60; ++f) { x = speed / 60.0f * static_cast<float>(f); sd::look_over(t.m, 40 + x, 30, 4, 64 + x, 70); JAGE_CHECK(t.run(1)); }
            int late = 0;
            for (int f = 1; f <= 124; ++f) {
                JAGE_CHECK(t.run(1));
                if (t.r.stats().vegetation_shadow_draws != 0) late = f;
            }
            // a block may keep what an eye saw that stood within an eighth of its distance: every plant stands as one of those eyes had it
            Stands held = stands(t);
            for (const Stands& eye : {seen.back(), seen.front()}) for (const auto& [place, height] : eye) held.try_emplace(place, 0u);
            std::size_t kept = 0, strange = 0;
            for (const auto& [place, height] : held) {
                const float dx = static_cast<float>(place[0] & 0xFFFFu) / 128.0f - 40 - x, dz = static_cast<float>(place[0] >> 16) / 128.0f - 30, reach = std::sqrt(dx * dx + dz * dz) / 7 + 0.02f;
                bool known = false;
                for (std::size_t f = 0; f < seen.size() && !known; ++f) {
                    const auto at = seen[f].find(place);
                    known = x - speed / 60.0f * static_cast<float>(f) <= reach && (at == seen[f].end() ? 0u : at->second) == height;
                }
                const auto now = seen.back().find(place);
                kept += (now == seen.back().end() ? 0u : now->second) != height ? 1u : 0u;
                strange += known ? 0u : 1u;
            }
            const std::size_t off = apart(t.px, t.whole()), shaded = apart(t.px, t.without_casters());
            t.r.cut_camera();
            JAGE_CHECK(t.run(1));
            const std::size_t cut = apart(t.px, t.whole());
            std::printf("    %s stage, standing after %.1f m/s: the last plants drew in frame %d; %zu of %zu pixels in the shadows off the frame drawn whole, %zu after a cut; %zu of %zu plants stand as an eye before had them, %zu as none within an eighth\n", stage_name(stage),
                        static_cast<double>(speed), late, off, shaded, cut, kept, held.size(), strange);
            // a change begins within 8 frames, takes 50 and may be followed by the one it held up
            JAGE_CHECK(late <= 2 * 58 && strange == 0 && (speed > 2 || kept > 0) && cut == 0);
        }
        // an eye that goes 20 m in five frames and stands sees the whole change: no frame brings an eighth of it, three of its 26 steps
        sd::look_over(t.m, 40, 30, 4, 64, 70);
        t.r.cut_camera();
        JAGE_CHECK(t.run(2));
        for (int f = 1; f <= 5; ++f) { const float x = 3.9f * static_cast<float>(f); sd::look_over(t.m, 40 + x, 30, 4, 64 + x, 70); JAGE_CHECK(t.run(1)); }
        std::uint64_t most = 0, changed = 0;
        int when = 0;
        for (int f = 1; f <= 124; ++f) {
            const std::vector<std::uint8_t> last = t.px;
            JAGE_CHECK(t.run(1));
            const std::uint64_t by = amount(t.px, last);
            if (by > most) { most = by; when = f; }
            changed += by;
        }
        std::printf("    %s stage, standing after 20 m in five frames: the picture changed by %llu in all, by at most %llu in a frame, the %dth\n", stage_name(stage), static_cast<unsigned long long>(changed), static_cast<unsigned long long>(most), when);
        JAGE_CHECK(changed > 0 && most * 8 <= changed);
        sd::look_over(t.m, 90, 80, 4, 64, 60);
        JAGE_CHECK(t.run(1));
        const std::size_t jumped = apart(t.px, t.whole());
        JAGE_CHECK(t.run(2));
        // two metres, and the game says that it is a cut
        sd::look_over(t.m, 88, 78, 4, 62, 58);
        t.r.cut_camera();
        JAGE_CHECK(t.run(1));
        const std::uint32_t at_cut = t.r.stats().vegetation_shadow_draws;
        const std::size_t cut = apart(t.px, t.whole());
        JAGE_CHECK(t.run(2));
        std::printf("    %s stage, the first frame after a jump: %zu pixels off, after a cut: %zu, %u caster draws and %u two frames on\n", stage_name(stage), jumped, cut, at_cut, t.r.stats().vegetation_shadow_draws);
        JAGE_CHECK(jumped == 0 && cut == 0 && at_cut > 0 && t.r.stats().vegetation_shadow_draws == 0);
    }
}

// Where a walking eye brings a plant into the casters' reach its shadow grows from nothing, where it leaves it shrinks, and no height changes by more than a step a frame.
JAGE_TEST(render, a_shadow_at_the_rim_of_the_casters_reach_grows_from_nothing) {
    Gpu g;
    if (!g.start("plants at the rim of the casters' reach")) return;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.caster_reach = 40;
        JAGE_CHECK(t.open(o, 0, stage));
        using Place = std::array<std::uint32_t, 3>;
        std::map<Place, int> last;  // the height of each place that grows or shrinks, in steps, the frame before
        std::uint32_t fading = 0, leaps = 0, steps = 0, risen = 0, begun = 0;
        for (int f = 1; f <= 180; ++f) {
            const float x = 5.0f / 60.0f * static_cast<float>(f);
            sd::look_over(t.m, 40 + x, 30, 4, 64 + x, 70);
            JAGE_CHECK(t.run(1));
            std::map<Place, int> now;
            for (const vg::CasterList& l : t.m.cells->caster_lists()) {
                if (l.layer != 2) continue;
                for (const vg::Record& r : l.plants.instances) now[Place{r.w[0], r.w[1], r.w[2] & 0x3FFFu}] = static_cast<int>((r.w[2] >> 14) & 0xFFu) + 1;
            }
            for (const auto& [place, height] : now) {
                const auto at = last.find(place);
                ++fading;
                if (at == last.end()) { begun += height == 1 ? 1u : 0u; continue; }
                steps += height != at->second ? 1u : 0u;
                risen += height > at->second ? 1u : 0u;
                leaps += std::abs(height - at->second) > 1 ? 1u : 0u;
            }
            last = std::move(now);
        }
        std::printf("    %s stage, 180 frames at 5 m/s: %u plants drawn while they grow or shrink, %u from the first step, %u steps, %u of them upwards, %u of more than one\n", stage_name(stage), fading, begun, steps, risen, leaps);
        JAGE_CHECK(fading > 0 && begun > 0 && risen > 0 && leaps == 0);
    }
}

// Plants in the wind: the near levels, whose texels their way crosses, draw them every frame; the far ones a band at a time, so no frame draws them all;
// the shadows stay beside those of a frame drawn whole, and when the air stands they are its own again.
JAGE_TEST(render, plants_in_the_wind_move_in_the_near_levels_and_turn_in_the_far_ones) {
    Gpu g;
    if (!g.start("plants in the wind under a sun")) return;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.caster_reach = 40;
        o.wind = 3;
        o.min_height = 0.8f;
        o.max_height = 1.2f;
        JAGE_CHECK(t.open(o, 3, stage));
        const std::size_t n = t.levels().size();
        std::vector<std::uint32_t> moving(n, 0), whole(n, 0), turning(n, 0);
        std::uint64_t most = 0, all = 0;
        for (const rn::SunShadowLevelState& l : t.levels()) all += std::uint64_t{l.size} * l.size;
        std::size_t worst = 0, shaded = 0;
        JAGE_CHECK(t.run(16));
        for (int f = 0; f < 24; ++f) {
            JAGE_CHECK(t.run(1));
            const std::vector<rn::SunShadowLevelState> levels = t.levels();
            for (std::size_t k = 0; k < n && k < levels.size(); ++k) { moving[k] += levels[k].moving_drawn ? 1u : 0u; whole[k] += levels[k].draw == rn::SunLevelDraw::Drawn ? 1u : 0u; turning[k] += levels[k].rects == 1 ? 1u : 0u; }
            most = std::max<std::uint64_t>(most, t.r.sun_shadow_state().texels);
        }
        for (int k = 0; k < 4; ++k) {
            JAGE_CHECK(t.run(12));
            const std::vector<std::uint8_t> frame = t.px;
            worst = std::max(worst, apart(frame, t.whole(), 40));
            shaded = std::max(shaded, apart(frame, t.without_casters(), 40));
            JAGE_CHECK(t.run(9));
        }
        for (std::size_t k = 0; k < n; ++k) std::printf("    %s stage, level %zu over 24 frames: %u moving tiles drawn, %u bands, %u drawn whole\n", stage_name(stage), k, moving[k], turning[k], whole[k]);
        std::printf("    at most %llu of the levels' %llu texels a frame; at worst %zu pixels far off the frame drawn whole, %zu under the shadows\n", static_cast<unsigned long long>(most), static_cast<unsigned long long>(all), worst, shaded);
        JAGE_CHECK(n >= 2 && moving.front() == 24 && moving.back() == 0 && turning.back() > 0 && std::count(whole.begin(), whole.end(), 0u) == static_cast<std::ptrdiff_t>(n));
        JAGE_CHECK(most > 0 && most < all && shaded > 20 && worst * 20 < shaded);
        // the shadow resolved once a pixel reads the same two tiles, in the wind and at rest
        t.s.sun_visibility = t.s.depth_normals_prepass = true;
        JAGE_CHECK(t.run(12));
        const bool resolved = t.r.stats().sun_visibility;
        const std::vector<std::uint8_t> once = t.px;
        const std::size_t far = apart(once, t.whole(), 40), under = apart(once, t.without_casters(), 40);
        std::printf("    the shadow resolved once a pixel%s: %zu pixels far off the frame drawn whole, %zu under the shadows\n", resolved ? "" : ", which this device does not do", far, under);
        JAGE_CHECK(under > 20 && far * 20 < under);
        t.blow(0);
        JAGE_CHECK(t.run(640));
        const std::uint32_t draws = t.r.stats().vegetation_shadow_draws;
        const std::size_t off = apart(t.px, t.whole());
        std::printf("    ten seconds after the wind: %u caster draws, %zu pixels off the frame drawn whole\n", draws, off);
        JAGE_CHECK(draws == 0 && off == 0);
    }
}

// The far level draws its plants as seldom as their way allows, and no sooner or later than that: whether the wind is even, leaps to a storm in one frame, rises
// to it or comes and goes, an hour in, no tip stands more than a texel from its shadow for longer than the bands take to go round at once, and only a leap draws the level whole.
JAGE_TEST(render, no_tips_shadow_stands_still_while_the_wind_moves_it_by_more_than_a_texel) {
    Gpu g;
    if (!g.start("plants in a changing wind under a sun")) return;
    constexpr double kTurn = 6.283185307179586, kHour = 3600;
    sd::MeadowOptions o;
    o.caster_reach = 40;
    o.wind = 2;
    o.min_height = 1.2f;
    o.max_height = 1.2f;
    // the tip of a plant along the wind, metres, by the metres that has blown, its root at a share of the waves' cycles (shadergraph_vegetation.slang, veg_blown)
    const vg::VegetationTable defaults;
    const auto tip = [&](double speed, double blown, double wave, double gust) {
        const double cycles = 0.5 / static_cast<double>(defaults.wavelength) * blown, w = std::sin(kTurn * (cycles + wave)), s = std::sin(kTurn * (0.37 * cycles + gust)) * 0.5 + 0.5, share = static_cast<double>(defaults.gust_share);
        return static_cast<double>(o.wind * o.max_height) * 0.02 * speed * (1 + (1 - share) * w + share * s * w);
    };
    enum { Even, Leap, Rise, Gusts, Kinds };
    constexpr const char* kNames[Kinds] = {"an even wind", "a storm in one frame", "a storm that rises for two seconds", "gusts"};
    for (const vg::StageMode stage : stages(g))
        for (int kind = 0; kind < Kinds; ++kind) {
            Shade t(g);
            JAGE_CHECK(t.open(o, 0, stage));
            const std::vector<rn::SunShadowLevelState> at_start = t.levels();
            JAGE_CHECK(at_start.size() >= 2);
            if (at_start.size() < 2) return;
            const auto far = static_cast<std::uint32_t>(at_start.size() - 1);
            const double texel = static_cast<double>(at_start.back().texel), lever = static_cast<double>(o.wind * o.max_height) * 0.02;
            // the weakest and the strongest wind in which the plants turn in the far level
            double light = 0, storm = 0;
            for (const double w : {0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 4.0, 6.0, 8.0, 12.0, 16.0, 20.0}) {
                const double way = lever * w * std::min(2.0, kTurn * 1.2 * 0.5 * w / static_cast<double>(defaults.wavelength) * 8 / 60);
                if (2 * lever * w <= texel || way > texel) continue;
                light = light == 0 ? w : light;
                storm = w;
            }
            JAGE_CHECK(storm > light && light > 0);
            struct Drawn { double speed = 0, blown = 0; bool bent = false; };
            std::vector<Drawn> frames{{0, 0, false}};
            constexpr std::uint32_t kSide = 64;
            std::vector<std::size_t> cells(std::size_t{kSide} * kSide, 0);  // per cell of the level the frame that last drew all of it
            double worst = 0, sum = 0, blown = kHour * storm;  // an hour of play before it
            t.s.time_seconds += kHour;
            std::uint32_t bands = 0, whole = 0;
            for (int f = 1; f <= 160; ++f) {
                const double speed = kind == Even ? light : kind == Leap ? (f < 20 ? 0.0 : storm) : kind == Rise ? storm * std::min(f / 120.0, 1.0) : storm * (0.6 + 0.4 * std::sin(f * 0.1));
                blown += speed / 60;
                t.blow(static_cast<float>(speed), blown);
                JAGE_CHECK(t.run(1));
                frames.push_back({speed, blown, true});
                bool moving = false;
                const std::span<const rn::ShadowView> views = t.r.shadow_views();
                for (std::uint32_t k = 0; k < views.size(); ++k) {
                    const rn::ShadowView& v = views[k];
                    if (v.kind != 0 || v.level != far || !v.render) continue;
                    if (v.layer == 2) { moving = true; continue; }
                    if (v.strip && !v.rect) continue;
                    for (const vg::CasterList& l : t.m.cells->caster_lists()) if (l.view == k && !l.plants.instances.empty()) frames.back().bent = ((l.plants.instances.front().w[2] >> 30) & 1u) == 0;
                    const std::uint32_t r0 = v.rect ? v.clip_y : 0, r1 = v.rect ? v.clip_y + v.clip_h : v.size, c0 = v.rect ? v.clip_x : 0, c1 = v.rect ? v.clip_x + v.clip_w : v.size;
                    for (std::uint32_t r = (r0 * kSide + v.size - 1) / v.size; r < r1 * kSide / v.size; ++r)
                        for (std::uint32_t c = (c0 * kSide + v.size - 1) / v.size; c < c1 * kSide / v.size; ++c) cells[std::size_t{r} * kSide + c] = frames.size() - 1;
                    ++(v.rect ? bands : whole);
                }
                double error = 0;
                if (!moving)
                    for (const std::size_t at : std::set<std::size_t>(cells.begin(), cells.end()))
                        for (int a = 0; a < 16; ++a)
                            for (int b = 0; b < 4; ++b) error = std::max(error, std::fabs(tip(speed, blown, a / 16.0, b / 4.0) - (frames[at].bent ? tip(frames[at].speed, frames[at].blown, a / 16.0, b / 4.0) : 0.0)));
                worst = std::max(worst, error / texel);
                sum += error / texel;
            }
            std::printf("    %s stage, %s to %.1f m/s: the far level of %.1f cm a texel drew %u bands and %u times whole in 160 frames; a tip was at most %.2f texels from its shadow, %.2f in the mean\n", stage_name(stage), kNames[kind],
                        kind == Even ? light : storm, texel * 100, bands, whole, worst, sum / 160);
            JAGE_CHECK(worst <= 1.25 && sum / 160 <= 1.0 && bands > 0 && whole <= 1 && (kind != Even || bands < 80));
        }
}

// A plant the even wind leaves at rest in a far level moves there once gust fronts pass in the same mean wind, and rests again behind them.
JAGE_TEST(render, a_plant_at_rest_in_an_even_wind_moves_in_the_far_level_under_gust_fronts) {
    Gpu g;
    if (!g.start("plants under a sun in gust fronts")) return;
    sd::MeadowOptions o;
    o.caster_reach = 40;
    o.wind = 0.5f;
    o.min_height = o.max_height = 1.2f;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        JAGE_CHECK(t.open(o, 0, stage));
        const std::vector<rn::SunShadowLevelState> levels = t.levels();
        JAGE_CHECK(levels.size() >= 2);
        if (levels.size() < 2) return;
        const float texel = levels.back().texel;
        // the strongest wind the plants are held for that sways a tip by less than a texel
        float speed = 0;
        for (const float w : {0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f, 8.0f, 12.0f, 16.0f, 20.0f}) if (2.0f * 0.02f * o.wind * o.max_height * w <= texel) speed = w;
        const auto far = static_cast<std::uint32_t>(levels.size() - 1);
        jage::weather::Weather we;
        we.preset = jage::weather::WeatherPreset::Custom;
        we.wind_speed = speed; we.wind_direction = 90;
        // the plants the last frames listed for the far level, at rest and bent
        const auto listed = [&](float gustiness, std::uint32_t frames, std::uint64_t (&n)[2]) {
            we.gustiness = gustiness;
            const jage::weather::ResolvedWeather air = jage::weather::resolve(we, 0, 60);
            n[0] = n[1] = 0;
            for (std::uint32_t f = 0; f < frames; ++f) {
                t.blow(speed);
                t.r.frame_override().gusts = jage::weather::gust_field(air, t.s.time_seconds);
                if (f + 1 == frames) t.r.empty_sun_shadow_cache();
                JAGE_CHECK(t.run(1));
            }
            for (const vg::CasterList& l : t.m.cells->caster_lists())
                if (l.level == far) for (const vg::Record& r : l.plants.instances) ++n[((r.w[2] >> 30) & 1u) == 0 ? 1 : 0];
        };
        std::uint64_t even[2], gusty[2], after[2];
        listed(0, 20, even);
        listed(0.8f, 20, gusty);
        listed(0, 20, after);
        const vg::FrontBend front = vg::front_bend(t.m.table.source.plants[0], t.m.table.source.gust_share, jage::weather::gust_field([&] { we.gustiness = 0.8f; return jage::weather::resolve(we, 0, 60); }(), 20.0), 1.0f);
        std::printf("    %s stage, %.1f m/s, a texel of %.1f cm: at rest and bent %llu and %llu in an even wind, %llu and %llu in fronts that lay a tip down by up to %.1f cm, %llu and %llu after them\n", stage_name(stage), static_cast<double>(speed), static_cast<double>(texel) * 100,
                    static_cast<unsigned long long>(even[0]), static_cast<unsigned long long>(even[1]), static_cast<unsigned long long>(gusty[0]), static_cast<unsigned long long>(gusty[1]), 0.5 * static_cast<double>(o.max_height * front.angle) * 100,
                    static_cast<unsigned long long>(after[0]), static_cast<unsigned long long>(after[1]));
        JAGE_CHECK(0.5f * o.max_height * front.angle > texel);
        JAGE_CHECK(even[0] > 0 && even[1] == 0 && gusty[0] == 0 && gusty[1] > 0 && after[0] == even[0] && after[1] == 0);
    }
}

namespace {
constexpr float kWoodSpeed = 4, kWoodGustiness = 0.35f;
// Trees of 20 to 36 m every 8 m over 512 m of ground under a low sun, between them an undergrowth that answers the wind in a fraction of their time
bool plant_wood(Shade& t, bool undergrowth) {
    if (!t.r.init(t.error)) return false;
    auto tree = rn::make_impostor_tree().mesh;
    const float unit = 1.0f / tree.bounds_max.y;
    tree = jage::assets::scaled_primitive(std::move(tree), {unit, unit, unit}, {});
    tree.bounds_min = tree.bounds_max = tree.positions.front();
    for (const auto& p : tree.positions) {
        tree.bounds_min = {std::min(tree.bounds_min.x, p.x), std::min(tree.bounds_min.y, p.y), std::min(tree.bounds_min.z, p.z)};
        tree.bounds_max = {std::max(tree.bounds_max.x, p.x), std::max(tree.bounds_max.y, p.y), std::max(tree.bounds_max.z, p.z)};
    }
    t.r.bind_mesh(sd::kMeadowMesh, t.r.meshes().add_primitive("vegetation/tree", tree));
    sd::MeadowOptions o;
    o.chunks = 2;
    o.chunk_side = 512;
    o.classes = 2;
    o.plants_per_class = o.places = 1;
    o.min_height = 20;
    o.max_height = 36;
    o.wind = 0.03f;
    o.lean = 0;
    o.reach = 440;
    o.caster_reach = 260;
    o.low_height = undergrowth ? 0.55f : 0.0f;
    if (!sd::build_meadow(t.r, o, t.m, t.error)) return false;
    std::vector<std::uint32_t> cells(128 * 128);
    for (std::size_t z = 0; z < 128; z += 2)
        for (std::size_t x = 0; x < 128; x += 2) {
            cells[z * 128 + x] = vg::cell_word(vg::Cell{1, 255, 255, 0});
            if (undergrowth) cells[(z + 1) * 128 + x + 1] = vg::cell_word(vg::Cell{2, 255, 255, 0});
        }
    for (std::int32_t z = 0; z < 2; ++z)
        for (std::int32_t x = 0; x < 2; ++x)
            if (!t.m.cells->set_cells(x, z, vg::CellRect{0, 0, 128, 128}, cells, t.error)) return false;
    // the sun 26 degrees over the ground
    const float yaw = 0.5f * 1.2f, pitch = 0.5f * -0.4538f;
    t.m.stage.world.get<jage::scene::Transform>(t.m.stage.sun)->rotation = {std::cos(yaw) * std::sin(pitch), std::sin(yaw) * std::cos(pitch), -std::sin(yaw) * std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    t.s.sun_shadow_cache = true;
    t.s.contact_shadows = rn::ContactShadowsTier::Off;
    t.s.shadow_atlas = 4096;
    t.s.shadow_level_resolution = 2048;
    t.s.shadow_distance = 200;
    sd::look_over(t.m, 512, 512, 2, 556, 556);
    return true;
}
bool blow_fronts(Shade& t, float gustiness, int frames) {
    jage::weather::Weather we;
    we.preset = jage::weather::WeatherPreset::Custom;
    we.wind_speed = kWoodSpeed; we.wind_direction = 90; we.gustiness = gustiness;
    const jage::weather::ResolvedWeather air = jage::weather::resolve(we, 0, 60);
    for (int f = 0; f < frames; ++f) {
        t.blow(kWoodSpeed);
        t.r.frame_override().gusts = jage::weather::gust_field(air, t.s.time_seconds);
        if (!t.run(1)) return false;
    }
    return true;
}
}  // namespace

// The bands of a level follow the plants that sway in it: a low plant in the table, which answers a gust sooner, hurries no tree
JAGE_TEST(render, a_low_plant_hurries_no_band_of_a_wood) {
    Gpu g;
    if (!g.start("the bands of a wood")) return;
    std::array<std::uint32_t, 4> bands{};
    std::array<std::uint64_t, 4> plants{};
    std::uint32_t whole = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        const bool undergrowth = c != 0;
        Shade t(g);
        t.s.view_work = true;
        t.s.vegetation_shadow_sway = c == 2 ? 2.0f : 1.0f;
        JAGE_CHECK(plant_wood(t, undergrowth) && grow_all(t.r, t.m, t.s) && blow_fronts(t, kWoodGustiness, 40));
        if (!t.error.empty()) { std::printf("    %s\n", t.error.c_str()); return; }
        const auto count = [&](std::size_t at, int f) {
            // the last case walks at 1.4 m/s and turns once around
            if (at == 3) {
                const float way = 1.4f / 60.0f * static_cast<float>(f + 1), turn = 6.2831853f / 64.0f * static_cast<float>(f + 1);
                sd::look_over(t.m, 512 + way, 512, 2, 512 + way + 60 * std::cos(turn), 512 + 60 * std::sin(turn));
            }
            JAGE_CHECK(blow_fronts(t, kWoodGustiness, 1));
            const auto row = t.r.take_view_work(1);
            JAGE_CHECK(!row.is_null());
            for (const auto& ring : row.find("sun")->as_array()) {
                if (ring.find("level")->as_uint() != 3) continue;
                bands[at] += static_cast<std::uint32_t>(ring.find("wind_bands")->as_uint());
                plants[at] += ring.find("tiles")->find("rects")->find("plants")->as_uint();
                whole += static_cast<std::uint32_t>(ring.find("tiles")->find("whole")->find("drawn")->as_uint());
            }
        };
        for (int f = 0; f < 64; ++f) count(c, f);
        for (int f = 0; f < 64 && c == 1; ++f) count(3, f);
    }
    std::printf("    the widest level over 64 frames: %u bands and %llu plants with trees alone, %u and %llu with undergrowth, %u and %llu where a tip may stand two texels from its shadow\n", bands[0], static_cast<unsigned long long>(plants[0]), bands[1], static_cast<unsigned long long>(plants[1]),
                bands[2], static_cast<unsigned long long>(plants[2]));
    std::printf("    the same on a walk and a turn: %u bands and %llu plants; %u levels drawn whole in all\n", bands[3], static_cast<unsigned long long>(plants[3]), whole);
    JAGE_CHECK(bands[0] >= 4 && bands[1] <= bands[0] + 1 && bands[2] == 0 && bands[3] <= bands[0] + 1 && whole == 0);
}

namespace {
using Rings = std::array<rn::Renderer::PlantShadow, 4>;
Rings submitted(Shade& t) {
    Rings expected{};
    for (const vg::CasterList& l : t.m.cells->caster_lists()) {
        if (l.level >= expected.size()) { JAGE_CHECK(false); continue; }
        auto& ring = expected[l.level];
        ring.plants += l.plants.instances.size();
        ring.bytes += sizeof(vg::Record) * l.plants.instances.size();
        for (std::size_t k = 0; k < l.plants.counts.size(); ++k) {
            if (l.plants.counts[k] == 0) continue;
            const vg::KeyBake& key = t.m.cells->bake().keys[k];
            const rn::GpuMesh* mesh = t.r.meshes().mesh(key.mesh);
            ring.triangles += std::uint64_t{l.plants.counts[k]} * (mesh->lods[key.level].index_count / 3);
        }
    }
    const Rings actual = t.r.plant_shadow_counts();
    for (std::size_t i = 0; i < actual.size(); ++i) {
        JAGE_CHECK(actual[i].plants == expected[i].plants && actual[i].bytes == expected[i].bytes);
        JAGE_CHECK(actual[i].triangles == expected[i].triangles);
    }
    return actual;
}

void same_lists(const std::vector<vg::CasterList>& a, const std::vector<vg::CasterList>& b) {
    JAGE_CHECK(a.size() == b.size());
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        JAGE_CHECK(a[i].level == b[i].level && a[i].view == b[i].view && a[i].layer == b[i].layer && a[i].strip == b[i].strip);
        JAGE_CHECK(a[i].plants.counts == b[i].plants.counts && a[i].plants.offsets == b[i].plants.offsets);
        JAGE_CHECK(a[i].plants.instances == b[i].plants.instances);
    }
}

// Texels of a level that differ between two pictures, those by more than a texel along the light, and the squares of four of those.
struct TileDifference { std::uint32_t any = 0, deep = 0, squares = 0; };
TileDifference tile_difference(const rn::ShadowView& v, std::uint32_t side, const std::vector<float>& a, const std::vector<float>& b) {
    TileDifference out;
    if (v.x + v.size > side || v.y + v.size > side || a.size() != b.size() || a.size() != std::size_t{side} * side) return {~0u, ~0u, ~0u};
    const float* m = v.view_projection.m;
    const float texel = v.texel_world * std::sqrt(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
    const auto deep = [&](std::uint32_t x, std::uint32_t y) { return std::fabs(a[y * side + x] - b[y * side + x]) > texel; };
    for (std::uint32_t y = v.y; y < v.y + v.size; ++y)
        for (std::uint32_t x = v.x; x < v.x + v.size; ++x) {
            if (a[y * side + x] != b[y * side + x]) ++out.any;
            if (!deep(x, y)) continue;
            ++out.deep;
            if (x + 1 < v.x + v.size && y + 1 < v.y + v.size && deep(x + 1, y) && deep(x, y + 1) && deep(x + 1, y + 1)) ++out.squares;
        }
    return out;
}
}  // namespace

// A plant is drawn in the sun levels whose volume it meets and in no other: two beds draw what each draws alone, and the one the near levels do not reach is not in them.
JAGE_TEST(render, a_plant_outside_a_sun_level_is_in_no_draw_of_it) {
    Gpu g;
    if (!g.start("two beds under a sun")) return;
    std::vector<vg::CasterList> cpu;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.classes = 1;
        o.caster_reach = 60;
        JAGE_CHECK(t.open(o, 0, stage));
        const std::vector<std::uint32_t> all = sd::meadow_cells(o, 128);
        std::uint64_t plants = 0;
        Rings near_bed{}, far_bed{};
        // the plants in the draws of every level, each level drawn whole
        const auto drawn = [&](bool at_eye, bool away) {
            std::vector<std::uint32_t> cells(all.size(), 0u);
            const auto bed = [&](std::uint32_t x, std::uint32_t z) { for (std::uint32_t i = 0; i < 64; ++i) { const std::size_t at = (z + i / 8) * 128 + x + i % 8; cells[at] = all[at]; } };
            if (at_eye) bed(36, 26);
            if (away) bed(60, 60);
            JAGE_CHECK(t.m.cells->set_cells(0, 0, vg::CellRect{0, 0, 128, 128}, cells, t.error) && t.run(6));
            t.r.empty_sun_shadow_cache();
            JAGE_CHECK(t.run(1));
            plants = t.m.cells->stats().casters;
            const Rings rings = submitted(t);
            if (!at_eye && !away) for (const auto& ring : rings) JAGE_CHECK(ring.plants == 0);
            if (at_eye && !away) near_bed = rings;
            if (!at_eye && away) far_bed = rings;
            if (at_eye && away) {
                JAGE_CHECK(near_bed[0].plants > 0 && far_bed[0].plants == 0);
                for (std::size_t i = 0; i < rings.size(); ++i) {
                    JAGE_CHECK(rings[i].plants == near_bed[i].plants + far_bed[i].plants);
                    JAGE_CHECK(rings[i].triangles == near_bed[i].triangles + far_bed[i].triangles);
                }
                if (stage == vg::StageMode::Cpu) cpu = t.m.cells->caster_lists();
                else same_lists(cpu, t.m.cells->caster_lists());
            }
            return std::uint64_t{t.r.stats().shadow_casters};
        };
        const std::uint64_t ground = drawn(false, false), at_eye = drawn(true, false) - ground, away = drawn(false, true) - ground, away_plants = plants, both = drawn(true, true) - ground;
        const std::size_t levels = t.levels().size();
        std::printf("    %s stage, %zu levels: %llu plants drawn of the bed at the eye, %llu of the other's %llu, %llu of both\n", stage_name(stage), levels, static_cast<unsigned long long>(at_eye),
                    static_cast<unsigned long long>(away), static_cast<unsigned long long>(away_plants), static_cast<unsigned long long>(both));
        JAGE_CHECK(at_eye > 0 && away > 0 && away < away_plants * levels && both == at_eye + away);
        JAGE_CHECK(t.run(2) && t.m.cells->caster_lists().empty());
        for (const auto& ring : submitted(t)) JAGE_CHECK(ring.plants == 0 && ring.triangles == 0 && ring.bytes == 0);
    }
}

// Every level of a sun draws a plant at the mesh level its own texels need, the coarsest whose error stays within one of them; the nearest draws it as the
// camera shows it, so no plant shadows itself with the edges of another mesh.
JAGE_TEST(render, a_sun_level_draws_its_plants_at_the_mesh_level_its_texels_need) {
    Gpu g;
    if (!g.start("the plants' mesh levels under a sun")) return;
    std::vector<vg::CasterList> cpu;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.caster_reach = 40;
        o.project_levels = true;
        o.min_height = 1.8f;
        o.max_height = 2.0f;
        t.s.shadow_distance = 40;
        t.s.shadow_atlas = 2048;
        JAGE_CHECK(t.open(o, 0, stage));
        t.s.shadow_lod_threshold = 0;
        (void)t.whole();
        const vg::TableBake& bake = t.m.cells->bake();
        vg::StageLists shown;
        JAGE_CHECK(t.m.cells->read_lists(shown, t.error));
        const auto place = [](const vg::Record& r) { return std::array<std::uint32_t, 3>{r.w[0], r.w[1], r.w[2] & 0x3FFFu}; };
        std::map<std::array<std::uint32_t, 3>, std::uint32_t> on_screen;  // per place in the picture its mesh level
        for (std::uint32_t k = 0; k < shown.camera.counts.size(); ++k)
            for (std::uint32_t i = 0; i < shown.camera.counts[k]; ++i) on_screen[place(shown.camera.instances[shown.camera.offsets[k] + i])] = bake.keys[k].level;
        Stands camera;
        std::uint32_t mismatches = 0;
        for (const vg::CasterList& l : t.m.cells->caster_lists())
            for (std::size_t k = 0; k < l.plants.counts.size(); ++k)
                for (std::uint32_t i = 0; i < l.plants.counts[k]; ++i) {
                    const auto id = place(l.plants.instances[l.plants.offsets[k] + i]);
                    const auto [it, added] = camera.emplace(id, bake.keys[k].level);
                    if (!added && it->second != bake.keys[k].level) ++mismatches;
                    if (const auto at = on_screen.find(id); at != on_screen.end() && at->second != it->second) ++mismatches;
                }
        JAGE_CHECK(!camera.empty() && mismatches == 0);
        const Rings before = submitted(t);
        std::vector<float> reference, current, bare;
        std::uint32_t side = 0, size = 0;
        JAGE_CHECK(t.r.read_shadow_atlas(reference, side));
        (void)t.without_casters();
        JAGE_CHECK(t.r.read_shadow_atlas(bare, size) && side == size);
        t.s.shadow_lod_threshold = 1;
        (void)t.whole();
        JAGE_CHECK(t.r.read_shadow_atlas(current, size) && side == size);
        // an outline that moves by less than a texel changes a line one texel wide, never a square of four
        for (const rn::ShadowView& v : t.r.shadow_views()) {
            if (v.kind != 0) continue;
            const TileDifference d = tile_difference(v, side, reference, current), lost = tile_difference(v, side, reference, bare);
            std::printf("    %s stage, level %u: %u texels of the two pictures differ, %u by more than a texel along the light, %u squares of those; %u squares without the plants\n", stage_name(stage), v.level, d.any, d.deep, d.squares, lost.squares);
            JAGE_CHECK((v.level == 0 ? d.any == 0 : d.squares == 0) && lost.squares > 0);
        }
        const Rings after = submitted(t);
        bool reduced = false;
        for (std::size_t i = 0; i < before.size(); ++i) {
            JAGE_CHECK(before[i].plants == after[i].plants && before[i].triangles >= after[i].triangles);
            reduced = reduced || before[i].triangles > after[i].triangles;
        }
        JAGE_CHECK(reduced && before[0].triangles == after[0].triangles);
        if (stage == vg::StageMode::Cpu) cpu = t.m.cells->caster_lists();
        else same_lists(cpu, t.m.cells->caster_lists());
        std::set<std::uint32_t> used, near_used;
        std::uint32_t lists = 0, wrong = 0, near_same = 0, near_apart = 0;
        std::uint64_t triangles = 0, full = 0;
        for (const vg::CasterList& l : t.m.cells->caster_lists()) {
            const float texel = t.r.shadow_views()[l.view].texel_world;
            ++lists;
            for (std::uint32_t k = 0; k < l.plants.counts.size(); ++k) {
                if (l.plants.counts[k] == 0) continue;
                const vg::KeyBake& key = bake.keys[k];
                const rn::GpuMesh* mesh = t.r.meshes().mesh(key.mesh);
                if (l.level == 0) {
                    for (std::uint32_t i = 0; i < l.plants.counts[k]; ++i)
                        if (const auto at = on_screen.find(place(l.plants.instances[l.plants.offsets[k] + i])); at != on_screen.end()) { ++(at->second == key.level ? near_same : near_apart); near_used.insert(key.level); }
                    continue;
                }
                for (std::uint32_t i = 0; i < l.plants.counts[k]; ++i) {
                    // the card's diagonal at the next sixteenth of its own height over 1080 lines at the level's screen fraction
                    const float share = 0.9f + 0.1f * static_cast<float>(vg::record_size(l.plants.instances[l.plants.offsets[k] + i])) / 255;
                    const float across = std::sqrt(0.5f * 0.5f + 1.0f + 0.5f * 0.5f) * 2.0f * std::ceil(share * 16) / 16;
                    const auto error = [&](std::uint32_t level) { return level == 0 ? 0.0f : across / (1080.0f * mesh->lods[level].screen_fraction); };
                    std::uint32_t allowed = 0;
                    while (allowed + 1 < mesh->lods.size() && error(allowed + 1) < texel) ++allowed;
                    const auto at = camera.find(place(l.plants.instances[l.plants.offsets[k] + i]));
                    if (at == camera.end() || key.level != std::max(at->second, allowed)) ++wrong;
                }
                used.insert(key.level);
                triangles += static_cast<std::uint64_t>(mesh->lods[key.level].index_count / 3) * l.plants.counts[k];
                full += static_cast<std::uint64_t>(mesh->lods[0].index_count / 3) * l.plants.counts[k];
            }
            std::printf("    %s stage, level %u at %.2f cm a texel: %zu plants\n", stage_name(stage), l.level, static_cast<double>(texel) * 100, l.plants.instances.size());
        }
        std::printf("    %zu mesh levels used, %u of them not the level's own; %llu triangles, %llu at the full level\n", used.size(), wrong, static_cast<unsigned long long>(triangles), static_cast<unsigned long long>(full));
        std::printf("    the nearest level draws %u plants of the picture at its mesh level, at %zu of them, %u at another\n", near_same, near_used.size(), near_apart);
        JAGE_CHECK(near_same > 0 && near_apart == 0 && lists >= 2 && used.size() >= 2 && wrong == 0 && triangles > 0 && triangles * 2 < full);
        JAGE_CHECK(t.r.stats().shadow_triangles >= triangles);
        JAGE_CHECK(t.run(2));
        const auto held = t.px;
        JAGE_CHECK(t.r.stats().vegetation_shadow_draws == 0 && apart(held, t.whole()) == 0);
    }
}

namespace {
bool plant_forest(Shade& t) {
    if (!t.r.init(t.error)) return false;
    auto tree = rn::make_impostor_tree().mesh;
    const float unit = 1.0f / tree.bounds_max.y;
    tree = jage::assets::scaled_primitive(std::move(tree), {unit, unit, unit}, {});
    t.r.bind_mesh(sd::kMeadowMesh, t.r.meshes().add_primitive("vegetation/tree", tree));
    sd::MeadowOptions o;
    o.classes = o.plants_per_class = o.places = 1;
    o.min_height = 5;
    o.max_height = 8;
    o.caster_reach = o.reach = 120;
    o.lean = o.wind = 0;
    if (!sd::build_meadow(t.r, o, t.m, t.error)) return false;
    std::vector<std::uint32_t> cells(128 * 128);
    for (std::size_t z = 0; z < 20; ++z)
        for (std::size_t x = 0; x < 20; ++x)
            cells[(34 + 3 * z) * 128 + 34 + 3 * x] = vg::cell_word(vg::Cell{1, 255, 255, 0});
    sd::look_over(t.m, 64, 54, 3, 64, 90);
    return t.m.cells->set_cells(0, 0, vg::CellRect{0, 0, 128, 128}, cells, t.error) && grow_all(t.r, t.m, t.s);
}
}  // namespace

JAGE_TEST(render, four_hundred_trees_cast_only_into_the_sun_levels_they_reach) {
    Gpu g;
    if (!g.start("four hundred trees")) return;
    Shade t(g);
    JAGE_CHECK(plant_forest(t) && t.run(4));
    (void)t.whole();
    for (const rn::ShadowView& v : t.r.shadow_views()) {
        if (v.kind != 0 || v.level != 0) continue;
        rn::ProceduralShadowView view;
        view.view = &v;
        view.frustum = rn::Frustum::from(v.view_projection);
        const auto d = v.forward;
        const auto c = v.sphere_centre;
        const float r = v.sphere_radius;
        const jage::schema::Vec3 sunward{c.x - 2 * r * d.x, c.y - 2 * r * d.y, c.z - 2 * r * d.z};
        JAGE_CHECK(view.casts(sunward, sunward));
        const float span = (r + 0.25f) / std::hypot(d.x, d.z);
        const jage::schema::Vec3 edge{c.x + span * d.z, c.y, c.z - span * d.x};
        JAGE_CHECK(!view.casts(edge, edge));
        const jage::schema::Vec3 lo{edge.x - 0.5f, edge.y, edge.z - 0.5f}, hi{edge.x + 0.5f, edge.y, edge.z + 0.5f};
        JAGE_CHECK(view.casts(lo, hi));
    }
    const Rings rings = submitted(t);
    JAGE_CHECK(t.m.cells->stats().casters == 400 && rings[0].plants > 0 && rings[0].plants < 400);
    JAGE_CHECK(rings.back().plants > rings[0].plants);
    for (const auto& ring : rings) JAGE_CHECK(ring.plants <= 400 && ring.triangles == ring.plants * 46);
}

namespace {
// Mesh counterparts to the cell forest and meadow, with the same eye and sun.
bool mesh_field(Shade& t, bool forest) {
    if (!t.r.init(t.error)) return false;
    sd::stage_view(t.m.stage, 50, 400);
    const auto blob = forest ? jage::assets::build_lod_chain(rn::make_impostor_tree().mesh, jage::assets::MeshTarget::with_levels(4)) : sd::card_levels(4);
    t.r.bind_mesh(1, t.r.meshes().add("shadow-field/mesh", blob));
    rn::GpuMaterial mat;
    mat.sampler = t.r.textures().sampler();
    t.r.bind_material(2, t.r.materials().add("shadow-field/material", mat, "Lit", false, false));
    auto& w = t.m.stage.world;
    const std::uint32_t n = forest ? 20u : 60u;
    const float step = forest ? 3.0f : 1.0f;
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t x = 0; x < n; ++x) {
            const auto e = w.create<jage::scene::Transform, rn::MeshRenderer>();
            auto& tr = *w.get<jage::scene::Transform>(e);
            tr.position = {34 + step * static_cast<float>(x), 0, 34 + step * static_cast<float>(z)};
            const float scale = forest ? 2.5f : 1.0f;
            tr.scale = {scale, scale, scale};
            auto& mr = *w.get<rn::MeshRenderer>(e);
            mr.mesh.id = 1;
            mr.material.id = 2;
        }
    w.advance_tick();
    return true;
}

bool shadow_samples(Shade& t, bool plain, bool walk) {
    namespace rg = jage::rendergraph;
    namespace rh = jage::rhi;
    auto& dev = t.r.device();
    if (!dev.capabilities().timestamps) return false;
    rh::TextureDesc desc;
    desc.width = t.s.width;
    desc.height = t.s.height;
    desc.format = rh::Format::RGBA16Float;
    desc.usage = rh::TextureUsage::CopyDest | rh::TextureUsage::CopySource;
    desc.name = "plant-shadow-target";
    const auto target = dev.create_texture(desc);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    auto& stage = t.m.stage;
    const auto start = stage.world.get<jage::scene::Transform>(stage.camera)->position;
    struct Sample { std::uint64_t triangles; Rings rings; };
    std::map<std::uint64_t, Sample> pending;
    constexpr std::uint32_t warm = 32, frames = 120;
    std::uint32_t done = 0;
    for (std::uint32_t f = 0; f < warm + frames + 64 && done < frames; ++f) {
        const float offset = walk ? 0.05f * static_cast<float>(f) : 0;
        if (plain) stage.world.get<jage::scene::Transform>(stage.camera)->position.x = start.x + offset;
        else if (t.m.cells) sd::look_over(t.m, 64 + offset, 54, 3, 64 + offset, 90);
        else sd::aim(stage, {64 + offset, 3, 54}, {64 + offset, 0, 90});
        stage.world.advance_tick();
        t.s.time_seconds = static_cast<double>(f) / 60.0;
        dev.begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, rh::ResourceState::Common, "plant-shadow-target");
        t.r.render(stage.world, graph, id, t.s);
        graph.export_resource(id, rh::ResourceState::Common);
        if (!graph.compile()) { dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        const auto& data = graph.frame_data();
        if (f >= warm && f < warm + frames) pending.emplace(data.frame, Sample{t.r.stats().shadow_triangles, t.r.plant_shadow_counts()});
        const auto it = pending.find(data.timed_frame);
        if (data.timed.empty() || it == pending.end()) continue;
        std::map<std::string, std::uint64_t> times;
        for (const auto& pass : data.timed) times[pass.name] += pass.gpu_ns;
        std::printf("sample,%llu,%llu", static_cast<unsigned long long>(data.timed_frame), static_cast<unsigned long long>(it->second.triangles));
        for (const auto& ring : it->second.rings)
            std::printf(",%llu,%llu,%llu", static_cast<unsigned long long>(ring.plants), static_cast<unsigned long long>(ring.triangles), static_cast<unsigned long long>(ring.bytes));
        for (const char* name : {"shadows", "shadow-reset", "shadow-scroll-out", "shadow-scroll-back", "local-shadows", "local-shadow-reset"})
            std::printf(",%.6f", static_cast<double>(times[name]) / 1e6);
        std::printf("\n");
        pending.erase(it);
        ++done;
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    return done == frames;
}
}  // namespace

JAGE_TEST(render, shadow_work_at_rest_and_on_a_walk) {
    const char* scene = std::getenv("JAGE_SHADOW_SCENE");
    if (scene == nullptr) return;
    const char* tier = std::getenv("JAGE_SHADOW_TIER");
    const char* threshold = std::getenv("JAGE_SHADOW_TEXELS");
    if (!tier || !threshold) { JAGE_CHECK(false); return; }
    Gpu g;
    if (!g.start("shadow work")) return;
    Shade t(g);
    t.s = rn::RenderSettings{};
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::quality_preset(tier), t.s, issues);
    JAGE_CHECK(issues.empty());
    t.s.width = 1920;
    t.s.height = 1080;
    t.s.shadow_lod_threshold = std::string_view(threshold) == "0.5" ? 0.5f : std::string_view(threshold) == "1" ? 1.0f : 0.0f;
    t.s.cull_stage = rn::CullStage::Cpu;
    t.s.sun_shadow_cache = std::getenv("JAGE_SHADOW_WHOLE") == nullptr;
    const std::string_view name(scene);
    rn::TestScene plain;
    bool ok = false;
    if (name == "forest") ok = plant_forest(t);
    if (name == "mesh-forest" || name == "mesh-meadow") ok = mesh_field(t, name == "mesh-forest");
    if (name == "plain") {
        ok = t.r.init(t.error) && rn::build_test_scene(t.r, t.m.stage.world, plain, t.error);
        t.m.stage.camera = plain.camera;
    }
    if (name == "meadow") {
        sd::MeadowOptions o;
        o.project_levels = true;
        o.places = 1;
        o.caster_reach = 40;
        o.wind = 0;
        ok = t.r.init(t.error) && sd::build_meadow(t.r, o, t.m, t.error);
        if (ok) { sd::look_over(t.m, 64, 54, 3, 64, 90); ok = grow_all(t.r, t.m, t.s); }
    }
    if (!ok) std::printf("    %s\n", t.error.c_str());
    JAGE_CHECK(ok && shadow_samples(t, name == "plain", std::getenv("JAGE_SHADOW_WALK") != nullptr));
}

// A cut-out that follows the time stands in no kept tile, in still air too.
JAGE_TEST(render, plants_whose_cut_out_reads_the_time_never_rest) {
    Gpu g;
    if (!g.start("plants with a moving cut-out")) return;
    Shade t(g);
    sd::MeadowOptions o;
    o.caster_reach = 40;
    o.cards = true;
    o.pulse = true;
    JAGE_CHECK(t.open(o, 0, vg::StageMode::Cpu));
    std::uint32_t moving = 0;
    for (int f = 0; f < 4; ++f) { JAGE_CHECK(t.run(1)); moving += t.levels().empty() || !t.levels().front().moving_drawn ? 0u : 1u; }
    const std::size_t off = apart(t.px, t.whole());
    std::printf("    %u of 4 frames draw the nearest level's moving tile, %zu pixels off the frame drawn whole\n", moving, off);
    JAGE_CHECK(moving == 4 && off == 0);
}

// A probe over a meadow holds the plants the camera has grown unless it leaves them out, and the camera's picture, lists and uploads
// stay those of a frame without a capture, at both stages.
JAGE_TEST(render, a_probe_holds_the_grown_plants_and_leaves_the_camera_its_own) {
    Gpu g;
    if (!g.start("plants in a probe")) return;
    const std::pair<vg::StageMode, bool> runs[] = {{vg::StageMode::Cpu, false}, {vg::StageMode::Gpu, false}, {vg::StageMode::Gpu, true}};
    for (const auto& [mode, gusty] : runs) {
        if (mode == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) { std::printf("    the device's compute writes no buffers that draws read: no GPU stage here\n"); continue; }
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.caster_reach = 20;
        o.min_height = 1; o.max_height = 1.5f;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(mode);
        jage::ecs::World& w = m.stage.world;
        const jage::ecs::Entity p = w.create<jage::scene::Transform, rn::ReflectionProbe>();
        w.get<jage::scene::Transform>(p)->position = {60, sd::ground_height(m, 60, 60) + 3, 60};
        rn::ReflectionProbe& pr = *w.get<rn::ReflectionProbe>(p);
        pr.type = rn::ReflectionProbeType::Realtime; pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; pr.resolution = 64;
        pr.box_size = {1, 1, 1}; pr.blend_distance = 0;
        w.advance_tick();
        sd::look_over(m, 40, 30, 4, 64, 70);
        std::vector<std::uint8_t> before, during;
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.contact_shadows = rn::ContactShadowsTier::Off;  // their history changes from frame to frame
        if (gusty) {
            // one moment of a front, so that two frames are the same
            jage::weather::Weather we;
            we.preset = jage::weather::WeatherPreset::Custom;
            we.wind_speed = 12; we.wind_direction = 90; we.gustiness = 0.8f;
            rn::FrameOverride& f = r.frame_override();
            f.wind = true;
            f.wind_velocity[0] = 12;
            f.gusts = jage::weather::gust_field(jage::weather::resolve(we, 0, 60), 20.0);
            s.time_seconds = 20.0;
        }
        JAGE_CHECK(grow_all(r, m, s));
        // the kept shadow levels take the grown plants in part by part, over a course of frames
        for (int k = 0; k < 64 && (k < 4 || r.stats().sun_shadow_rects != 0); ++k) JAGE_CHECK(r.render_to_image(w, s, before, error));
        const auto kept = [&] { return r.stats().sun_shadow_rects == 0 && r.stats().sun_shadow_views_rendered == 0; };
        JAGE_CHECK(kept());
        const vg::RenderStats own = m.cells->stats();
        vg::StageLists lists[2];
        JAGE_CHECK(m.cells->read_lists(lists[0], error));
        const auto capture = [&] {
            (void)r.render_reflection_probe(p.id());
            JAGE_CHECK(r.render_to_image(w, s, during, error) && r.stats().probe_faces == 6);
            rn::ReflectionProbeReadback read;
            JAGE_CHECK(r.read_reflection_probe(p.id(), read) && read.has_content);
            return read;
        };
        const rn::ReflectionProbeReadback with = capture();
        JAGE_CHECK(kept());
        const vg::RenderStats& after = m.cells->stats();
        JAGE_CHECK(m.cells->read_lists(lists[1], error));
        const bool cast = std::ranges::equal(lists[0].casters, lists[1].casters, [](const vg::CasterList& a, const vg::CasterList& b) { return a.view == b.view && a.level == b.level && a.plants.instances == b.plants.instances; });
        const bool same = before == during && cast && lists[0].camera.instances == lists[1].camera.instances && lists[0].draw_words == lists[1].draw_words &&
                          lists[0].camera_bends == lists[1].camera_bends && lists[0].camera_bends.empty() != gusty;
        const bool figures = own.instances == after.instances && own.casters == after.casters && own.draws == after.draws && own.blocks == after.blocks && own.caster_blocks == after.caster_blocks &&
                             own.class_instances == after.class_instances && after.frame_pages == 0 && after.frame_grown == 0 && own.slots == after.slots;
        pr.exclude_vegetation = true;
        const rn::ReflectionProbeReadback without = capture();
        pr.exclude_vegetation = false;
        m.cells->set_casters(false);
        const bool shaded = capture().chain != with.chain;
        m.cells->set_casters(true);
        // the plants are on the first layer
        pr.culling_mask = ~1u;
        const rn::ReflectionProbeReadback masked = capture();
        pr.exclude_vegetation = true;
        const bool left_out = masked.chain == capture().chain;
        JAGE_CHECK(left_out && shaded);
        std::uint32_t covered = 0, all = 0;
        for (std::uint32_t y = 0; y < with.layout.size[0]; ++y)
            for (std::uint32_t x = 0; x < with.layout.size[0]; ++x, ++all) {
                const std::size_t i = (std::size_t{y} * with.layout.width + x) * 4;
                covered += with.chain[i] != without.chain[i] || with.chain[i + 1] != without.chain[i + 1] || with.chain[i + 2] != without.chain[i + 2] ? 1u : 0u;
            }
        std::printf("    %s stage%s: plants on %u of %u texels of the probe; the camera's %llu instances and %llu casters %s, its picture and lists %s\n", mode == vg::StageMode::Cpu ? "CPU" : "GPU", gusty ? " in a gust" : "", covered, all,
                    static_cast<unsigned long long>(own.instances), static_cast<unsigned long long>(own.casters), figures ? "stay" : "differ", same ? "stay" : "differ");
        JAGE_CHECK(covered * 20 > all && covered * 2 < all * 3 / 2 && own.instances > 0 && own.casters > 0 && same && figures && before == during);
        g.dev->wait_idle();
    }
}

// Bug: a plant's vertex colour was read at the pixel's centre, which a blade seen from its edge misses by many times its own width, and the blade flashed for one frame.
JAGE_TEST(render, a_walk_over_cells_of_thin_blades_lit_through_by_their_vertex_colour_shows_no_flash_at_four_samples) {
    Gpu g;
    if (!g.start("vegetation thin blades")) return;
    std::string error;
    rn::Renderer r(*g.dev);
    JAGE_CHECK(r.init(error));
    // a tuft one metre high in the mesh: 60 bent blades about a hundredth of that wide, which the cells draw 15 to 25 cm high
    jage::assets::MeshPrimitive tuft;
    tuft.name = "vegetation-tuft";
    for (std::uint32_t k = 0; k < 60; ++k) {
        const float turn = 2.399963f * static_cast<float>(k), far = 0.9f * std::sqrt(static_cast<float>(k) / 60), ax = std::cos(3 * turn), az = std::sin(3 * turn), wide = 0.004f + 0.00007f * static_cast<float>(k);
        const std::uint32_t base = static_cast<std::uint32_t>(tuft.positions.size());
        for (std::uint32_t i = 0; i < 9; ++i) {
            const float t = static_cast<float>(i / 2) / 4, side = i == 8 ? 0.0f : i % 2 == 0 ? -1.0f : 1.0f, out = 0.5f * t * t;
            tuft.positions.push_back({far * std::cos(turn) + ax * wide * side * (1 - t) - az * out, t, far * std::sin(turn) + az * wide * side * (1 - t) + ax * out});
            tuft.normals.push_back({az, 0, -ax});
            tuft.tangents.push_back({ax, 0, az, 1});
            tuft.uv0.push_back({0.5f + 0.5f * side, t});
            tuft.colors.push_back({t, 1, 1, 1});
        }
        for (std::uint32_t i = 0; i < 3; ++i) for (const std::uint32_t v : {0u, 1u, 3u, 0u, 3u, 2u}) tuft.indices.push_back(base + i * 2 + v);
        for (const std::uint32_t v : {6u, 7u, 8u}) tuft.indices.push_back(base + v);
    }
    tuft.bounds_min = {-1.5f, 0, -1.5f};
    tuft.bounds_max = {1.5f, 1, 1.5f};
    r.bind_mesh(sd::kMeadowMesh, r.meshes().add_primitive("vegetation/tuft", tuft));
    sd::Meadow m;
    sd::MeadowOptions o;
    o.through = true;
    o.min_height = 0.15f;
    o.max_height = 0.25f;
    o.reach = 20;
    o.wind = 0;
    JAGE_CHECK(sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::RenderSettings s = sd::check_settings(960, 540);
    s.shadows = false;
    s.msaa = 4;
    m.stage.world.get<rn::Camera>(m.stage.camera)->msaa = 4;
    sd::look_over(m, 40, 30, 1.1f, 40, 33);
    JAGE_CHECK(grow_all(r, m, s));
    std::size_t flashes = 0, bright = 0;
    double most = 0;
    std::vector<float> px;
    for (std::uint32_t f = 0; f < 120; ++f) {
        const float z = 30 + 0.021f * static_cast<float>(f);
        sd::look_over(m, 40 + 0.004f * static_cast<float>(f), z, 1.1f, 40, z + 3);
        if (!r.render_to_float(m.stage.world, s, px, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
            const double light = (static_cast<double>(px[i]) + static_cast<double>(px[i + 1]) + static_cast<double>(px[i + 2])) / 3;
            most = std::max(most, light);
            flashes += light > 4 ? 1u : 0u;
            bright += light > 1.5 ? 1u : 0u;
        }
    }
    std::printf("    %zu pixels over 4 and %zu over 1.5 in 120 frames, the brightest %.2f\n", flashes, bright, most);
    JAGE_CHECK(flashes == 0);
}

JAGE_TEST(render, a_far_field_keeps_its_coverage_at_four_samples) {
    Gpu g;
    if (!g.start("vegetation coverage")) return;
    std::string error;
    std::size_t covered[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.cards = true;
        o.preserve_coverage = k == 0;
        o.reach = 90;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.stage.world.get<rn::Camera>(m.stage.camera)->msaa = 4;
        sd::look_over(m, 10, 10, 2, 100, 100);
        rn::RenderSettings s = sd::check_settings(192, 108);
        s.msaa = 4;
        s.shadows = false;
        std::vector<std::uint8_t> px;
        const std::vector<bool> mask = plant_mask(r, m, s, px);
        // the far half: the upper rows of the frame above the horizon's band
        std::size_t all = 0;
        for (std::size_t i = 0; i < mask.size(); ++i) { all += mask[i] ? 1u : 0u; if (i / 192 >= 30 && i / 192 < 60) covered[k] += mask[i] ? 1u : 0u; }
        std::printf("    %zu plant pixels in the frame\n", all);
    }
    std::printf("    far-field plant pixels at 4 samples: %zu with coverage-preserving mips, %zu without\n", covered[0], covered[1]);
    JAGE_CHECK(covered[0] > 0 && covered[0] * 10 >= covered[1] * 12);
}

JAGE_TEST(render, the_tint_is_the_grounds_surface_and_the_layer_mean_without_a_sample_block) {
    Gpu g;
    if (!g.start("vegetation tint")) return;
    std::string error;
    // the distinct colours of the plants' pixels: the ground's own samples vary, the layer means are two
    const auto colours = [&](bool surface, rn::TerrainSample sample) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        o.layers = 2;
        o.surface_tint = surface;
        std::set<std::uint32_t> seen;
        if (!r.init(error) || !sd::build_meadow(r, o, m, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return seen; }
        sd::look_over(m, 40, 30, 4, 64, 70);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        s.terrain_sample = sample;
        std::vector<std::uint8_t> px;
        const std::vector<bool> mask = plant_mask(r, m, s, px);
        s.debug_view = 30;  // the base colour alone: light differs from plant to plant in every mode
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        for (std::size_t i = 0; i < mask.size(); ++i) if (mask[i]) seen.insert(static_cast<std::uint32_t>(px[i * 4]) | static_cast<std::uint32_t>(px[i * 4 + 1]) << 8 | static_cast<std::uint32_t>(px[i * 4 + 2]) << 16);
        return seen;
    };
    const std::set<std::uint32_t> surface = colours(true, rn::TerrainSample::Full), fallback = colours(true, rn::TerrainSample::Off), mean = colours(false, rn::TerrainSample::Full);
    for (const std::uint32_t c : surface) { std::printf("    surface colour %06X\n", c); break; }
    for (const std::uint32_t c : fallback) { std::printf("    fallback colour %06X\n", c); break; }
    std::printf("    plant colours: %zu with the sample block, %zu without it, %zu in layer_mean mode\n", surface.size(), fallback.size(), mean.size());
    JAGE_CHECK(!fallback.empty() && fallback == mean && surface.size() > 2 * fallback.size());
}

JAGE_TEST(cullgpu, both_stages_list_alike) {
    Gpu g;
    if (!g.start("the GPU stage's lists")) return;
    if (!vg::gpu::capable(g.dev->capabilities())) { std::printf("    the device's compute writes no buffers that draws read: no GPU stage here\n"); return; }
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.chunks = 3;
    o.caster_reach = 30;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::RenderSettings s = sd::check_settings(96, 54);
    s.depth_normals_prepass = false;
    s.sun_shadow_cache = false;  // every level of the sun draws its casters in every frame
    // eyes in the centre chunk, at a chunk's border, at the world's corner, and one whose reach ends past the far share's band
    struct Eye { float ex, ez, above, tx, tz; const char* what; };
    const Eye eyes[] = {{192, 192, 3, 230, 220, "the centre chunk"}, {255, 140, 2, 300, 200, "a chunk border"}, {6, 8, 4, 60, 70, "the world's corner"},
                        {300, 330, 1.5f, 200, 200, "the reach's limit over the far share band"}};
    for (const Eye& e : eyes) {
        sd::look_over(m, e.ex, e.ez, e.above, e.tx, e.tz);
        vg::StageLists lists[2];
        for (int k = 0; k < 2; ++k) {
            m.cells->set_stage(k == 0 ? vg::StageMode::Cpu : vg::StageMode::Gpu);
            JAGE_CHECK(grow_all(r, m, s));
            JAGE_CHECK(m.cells->read_lists(lists[k], error));
            JAGE_CHECK(m.cells->stats().gpu == (k == 1));
        }
        const bool camera = lists[0].camera.counts == lists[1].camera.counts && lists[0].camera.offsets == lists[1].camera.offsets && lists[0].camera.instances == lists[1].camera.instances;
        std::size_t casters[2] = {0, 0};
        for (int k = 0; k < 2; ++k) for (const vg::CasterList& c : lists[k].casters) casters[k] += c.plants.instances.size();
        const bool caster = std::equal(lists[0].casters.begin(), lists[0].casters.end(), lists[1].casters.begin(), lists[1].casters.end(), [](const vg::CasterList& x, const vg::CasterList& y) {
            return x.view == y.view && x.level == y.level && x.plants.counts == y.plants.counts && x.plants.offsets == y.plants.offsets && x.plants.instances == y.plants.instances;
        });
        const bool records = lists[0].draw_words == lists[1].draw_words;
        std::printf("    %s: %zu camera instances, %zu casters, %zu draw words; camera %s, casters %s, records %s\n", e.what, lists[0].camera.instances.size(), casters[0],
                    lists[0].draw_words.size(), camera ? "alike" : "apart", caster ? "alike" : "apart", records ? "alike" : "apart");
        if (!camera || !records) {
            std::size_t key = 0;
            while (key < lists[0].camera.counts.size() && key < lists[1].camera.counts.size() && lists[0].camera.counts[key] == lists[1].camera.counts[key]) ++key;
            std::size_t word = 0;
            while (word < lists[0].draw_words.size() && word < lists[1].draw_words.size() && lists[0].draw_words[word] == lists[1].draw_words[word]) ++word;
            std::printf("    GPU stage: %zu camera instances, %zu casters, %zu keys; first count apart at key %zu (%u against %u), first record word apart %zu\n", lists[1].camera.instances.size(), casters[1],
                        lists[1].camera.counts.size(), key, key < lists[0].camera.counts.size() ? lists[0].camera.counts[key] : 0u, key < lists[1].camera.counts.size() ? lists[1].camera.counts[key] : 0u, word);
        }
        JAGE_CHECK(!lists[0].camera.instances.empty() && casters[0] > 0 && camera && caster && records);
    }
}

// Bug: every tree of a row switched where the row's tallest did, and neither the view's lines nor lod.mesh_threshold moved a cell plant's switch.
JAGE_TEST(cullgpu, each_tree_of_a_row_switches_by_its_own_height_the_views_lines_and_the_threshold) {
    Gpu g;
    if (!g.start("a wood of low and tall trees")) return;
    std::vector<vg::Record> cpu;
    std::vector<vg::CasterList> cpu_casters;
    for (const vg::StageMode stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.project_levels = true;
        o.min_height = o.max_height = 4;
        o.wind = 0.2f;
        o.caster_reach = 40;
        t.s.shadow_distance = 40;
        t.s.shadow_atlas = 2048;
        JAGE_CHECK(t.open(o, 0, stage));
        std::vector<std::uint32_t> cells = sd::meadow_cells(o, 128);
        constexpr std::array<std::uint32_t, 3> kGrowth{64, 128, 255};
        for (std::size_t i = 0; i < cells.size(); ++i) cells[i] = vg::cell_word(vg::Cell{static_cast<std::uint8_t>(i % 128 < 64 ? 1 : 2), 255, static_cast<std::uint8_t>(kGrowth[(i % 128 + i / 128) % 3]), 0});
        JAGE_CHECK(t.m.cells->set_cells(0, 0, vg::CellRect{0, 0, 128, 128}, cells, t.error));
        sd::look_over(t.m, 64, 30, 3, 64, 70);
        t.s.shadow_lod_threshold = 1;
        const vg::TableBake& bake = t.m.cells->bake();
        const auto wrong = [&](double finer) {
            vg::StageLists lists;
            JAGE_CHECK(grow_all(t.r, t.m, t.s) && t.m.cells->read_lists(lists, t.error));
            std::uint32_t off = 0, all = 0;
            std::array<std::uint32_t, 3> coarser{};
            for (std::uint32_t k = 0; k < lists.camera.counts.size(); ++k)
                for (std::uint32_t i = 0; i < lists.camera.counts[k]; ++i) {
                    const vg::Record& r = lists.camera.instances[lists.camera.offsets[k] + i];
                    const rn::GpuMesh* mesh = t.r.meshes().mesh(bake.keys[k].mesh);
                    const double x = vg::record_x(r) / 128.0 - 64, z = vg::record_z(r) / 128.0 - 30, d = std::sqrt(x * x + z * z);
                    std::uint32_t level = 0;
                    bool beside = false;
                    for (std::uint32_t l = 1; l < mesh->lods.size(); ++l) {
                        const double at = 4.0 * vg::record_growth(r) / 255 * finer / (2 * std::tan(25 * 3.14159265 / 180) * static_cast<double>(mesh->lods[l].screen_fraction));
                        level += d > at ? 1u : 0u;
                        beside = beside || std::fabs(d - at) < 0.02;
                    }
                    if (beside) continue;
                    ++all;
                    off += bake.keys[k].level != level ? 1u : 0u;
                    coarser[vg::record_growth(r) == 64 ? 0 : vg::record_growth(r) == 128 ? 1 : 2] += bake.keys[k].level != 0 ? 1u : 0u;
                }
            std::printf("    %s stage, switches at %.2f of the distance of 1080 lines: %u of %u places at another level than their size asks; past level 0 %u low, %u middle, %u tall\n", stage_name(stage), finer, off, all,
                        coarser[0], coarser[1], coarser[2]);
            JAGE_CHECK(all > 1000 && coarser[0] > 0 && coarser[2] > 0);
            return off;
        };
        const float threshold = t.s.mesh_lod_threshold;
        t.s.mesh_lod_threshold = threshold * 2;
        JAGE_CHECK(wrong(0.5) == 0);
        t.s.mesh_lod_threshold = threshold / 2;
        JAGE_CHECK(wrong(2) == 0);
        t.s.mesh_lod_threshold = threshold;
        JAGE_CHECK(wrong(1) == 0);
        // in a light wind the low trees rest in a sun level where the tall ones move, and each takes the mesh its own height allows
        t.blow(3);
        (void)t.whole();
        std::uint32_t rests[2] = {}, moves[2] = {}, off = 0;
        for (const vg::CasterList& l : t.m.cells->caster_lists()) {
            const float texel = t.r.shadow_views()[l.view].texel_world;
            for (std::uint32_t k = 0; k < l.plants.counts.size(); ++k)
                for (std::uint32_t i = 0; i < l.plants.counts[k]; ++i) {
                    const vg::Record& r = l.plants.instances[l.plants.offsets[k] + i];
                    const float top = std::ceil(static_cast<float>(vg::record_growth(r)) / 255 * 16) / 16;
                    const bool rest = 2 * 0.2f * 4 * 3 * 0.02f * top <= texel;
                    off += rest != (((r.w[2] >> 30) & 1u) != 0) ? 1u : 0u;
                    if (vg::record_growth(r) == 128) continue;
                    ++(rest ? rests : moves)[vg::record_growth(r) == 255 ? 1 : 0];
                    if (l.level == 0) continue;
                    const rn::GpuMesh* mesh = t.r.meshes().mesh(bake.keys[k].mesh);
                    const float across = std::sqrt(0.5f * 0.5f + 1.0f + 0.5f * 0.5f) * 4.0f * top;
                    if (const std::uint32_t next = bake.keys[k].level + 1; next < mesh->lods.size() && across / (1080.0f * mesh->lods[next].screen_fraction) < texel) ++off;
                }
        }
        std::printf("    %s stage: in the sun's levels %u low plants rest and %u move, %u tall ones rest and %u move; %u otherwise than their height asks\n", stage_name(stage), rests[0], moves[0], rests[1], moves[1], off);
        JAGE_CHECK(rests[0] > 0 && moves[1] > 0 && off == 0);
        vg::StageLists lists;
        JAGE_CHECK(t.m.cells->read_lists(lists, t.error));
        if (stage == vg::StageMode::Cpu) { cpu = lists.camera.instances; cpu_casters = t.m.cells->caster_lists(); }
        else { JAGE_CHECK(cpu == lists.camera.instances); same_lists(cpu_casters, t.m.cells->caster_lists()); }
    }
}

namespace {
void two_meadow_views(bool overlap) {
    Gpu g;
    if (!g.start("plants in two cameras")) return;
    for (const auto mode : stages(g)) {
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.chunks = 5;
        o.occlusion_view = "open";
        o.still = true;
        o.min_height = 1;
        o.max_height = 1.5f;
        const bool ready = r.init(error) && sd::build_meadow(r, o, m, error);
        JAGE_CHECK(ready);
        if (!ready) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(mode);
        auto& world = m.stage.world;
        using Transform = jage::scene::Transform;
        const float second = overlap ? 216.0f : 536.0f;
        sd::look_over(m, second, 280, 9, overlap ? 184.0f : second, 312);
        const Transform pose = *world.get<Transform>(m.stage.camera);
        sd::look_over(m, 152, 280, 9, overlap ? 184.0f : 152.0f, 312);
        auto s = sd::check_settings(320, 180);
        s.shadows = false;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.depth_normals_prepass = false;
        std::vector<std::uint8_t> solo, screen;
        JAGE_CHECK(grow_all(r, m, s) && r.render_to_image(world, s, solo, error));
        const auto count = m.cells->stats().instances;
        JAGE_CHECK(!solo.empty() && count > 0 && m.cells->stats().gpu == (mode == vg::StageMode::Gpu));

        const auto texture = r.create_render_texture("meadow/second", 160, 90);
        JAGE_CHECK(texture != 0);
        const auto camera = world.create<Transform, rn::Camera>();
        *world.get<Transform>(camera) = pose;
        auto& target = *world.get<rn::Camera>(camera);
        target = *world.get<rn::Camera>(m.stage.camera);
        target.main = false;
        target.target_texture.id = texture;
        world.advance_tick();
        for (int i = 0; i < 3; ++i) JAGE_CHECK(r.render_to_image(world, s, screen, error));
        const auto warm = m.cells->stats();
        jage::assets::Image first, last;
        JAGE_CHECK(r.read_render_texture(texture, first) && !first.pixels.empty());
        std::array<double, 10> times{};
        unsigned changed = 0;
        for (double& ms : times) {
            const auto start = jage::platform::monotonic_ns();
            const bool ok = r.render_to_image(world, s, screen, error);
            ms = static_cast<double>(jage::platform::monotonic_ns() - start) * 1e-6;
            JAGE_CHECK(ok);
            if (screen != solo || m.cells->stats().instances != count) ++changed;
        }
        const auto after = m.cells->stats();
        JAGE_CHECK(r.read_render_texture(texture, last));
        std::sort(times.begin(), times.end());
        std::printf("    two views %s %s 10 frames: median %.3f ms, instances %llu solo %llu, changed %u, pages %llu, grown %llu, texture stable %d\n",
                    stage_name(mode), overlap ? "overlap" : "apart", (times[4] + times[5]) * 0.5,
                    static_cast<unsigned long long>(after.instances), static_cast<unsigned long long>(count), changed,
                    static_cast<unsigned long long>(after.pages_uploaded - warm.pages_uploaded), static_cast<unsigned long long>(after.grown_blocks - warm.grown_blocks),
                    first.pixels == last.pixels ? 1 : 0);
        JAGE_CHECK(after.frames == warm.frames + 2 * times.size() && changed == 0 && first.pixels == last.pixels);
        JAGE_CHECK(after.pages_uploaded == warm.pages_uploaded && after.grown_blocks == warm.grown_blocks);

        // Mow one page under the target, seen by the screen camera only where their windows meet.
        const std::vector<std::uint32_t> bare(vg::kBlockCells);
        const auto x = overlap ? 1 : 4;
        const vg::CellRect patch{overlap ? 48u : 16u, 48, 16, 16};
        JAGE_CHECK(m.cells->set_cells(x, 2, patch, bare, error));
        JAGE_CHECK(r.render_to_image(world, s, screen, error) && r.read_render_texture(texture, last));
        const auto& cut = m.cells->stats();
        JAGE_CHECK(first.pixels != last.pixels && (screen != solo) == overlap && (cut.instances < count) == overlap);
        JAGE_CHECK(cut.pages_uploaded - after.pages_uploaded == (cut.gpu ? (overlap ? 2u : 1u) : 0u));
        JAGE_CHECK(cut.grown_blocks - after.grown_blocks == (overlap ? 2u : 1u));
        std::vector<std::uint32_t> read;
        JAGE_CHECK(m.cells->get_cells(x, 2, patch, read, error) && read == bare);
        world.destroy(camera);
        world.advance_tick();
        for (int i = 0; i < 2; ++i) JAGE_CHECK(r.render_to_image(world, s, screen, error));
        JAGE_CHECK(m.cells->get_cells(x, 2, patch, read, error) && read == bare);
        JAGE_CHECK((screen != solo) == overlap && m.cells->stats().frame_pages == 0);
    }
}
}  // namespace

JAGE_TEST(render, a_texture_camera_three_chunks_away_keeps_its_own_plants) { two_meadow_views(false); }
JAGE_TEST(render, two_eyes_in_one_chunk_keep_both_reaches_and_see_one_edit) { two_meadow_views(true); }

JAGE_TEST(render, reference_offsets_reuse_the_frame_cameras_plants) {
    Gpu g;
    if (!g.start("plants under reference offsets")) return;
    for (const auto mode : stages(g)) {
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        const bool ready = r.init(error) && sd::build_meadow(r, sd::MeadowOptions{}, m, error);
        JAGE_CHECK(ready);
        if (!ready) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(mode);
        sd::look_over(m, 40, 30, 4, 64, 70);
        auto s = sd::check_settings(160, 90);
        s.shadows = false;
        JAGE_CHECK(grow_all(r, m, s));
        const auto before = m.cells->stats();
        JAGE_CHECK(before.instances > 0 && before.gpu == (mode == vg::StageMode::Gpu));
        s.reference_offset = true;
        std::vector<std::uint8_t> pixels;
        for (const float x : {-0.25f, 0.25f}) {
            s.reference_offset_pixels[0] = x;
            JAGE_CHECK(r.render_to_image(m.stage.world, s, pixels, error) && m.cells->stats().instances > 0);
        }
        const auto& after = m.cells->stats();
        std::printf("    reference offsets %s: pages %llu, grown %llu\n", stage_name(mode),
                    static_cast<unsigned long long>(after.pages_uploaded - before.pages_uploaded),
                    static_cast<unsigned long long>(after.grown_blocks - before.grown_blocks));
        JAGE_CHECK(after.frames == before.frames + 2);
        JAGE_CHECK(after.pages_uploaded == before.pages_uploaded && after.grown_blocks == before.grown_blocks);
    }
}

JAGE_TEST(render, one_changed_cell_uploads_one_page) {
    Gpu g;
    if (!g.start("the GPU stage's uploads")) return;
    if (!vg::gpu::capable(g.dev->capabilities())) { std::printf("    the device's compute writes no buffers that draws read: no GPU stage here\n"); return; }
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    m.cells->set_stage(vg::StageMode::Gpu);
    sd::look_over(m, 40, 30, 4, 64, 70);
    rn::RenderSettings s = sd::check_settings(96, 54);
    s.shadows = false;
    s.depth_normals_prepass = false;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    const vg::RenderStats first = m.cells->stats();
    std::printf("    the spawn: %u pages, %llu bytes uploaded, %u blocks grown\n", first.frame_pages, static_cast<unsigned long long>(first.frame_bytes), first.frame_grown);
    JAGE_CHECK(first.gpu && first.frame_pages == 64 && first.frame_bytes == 64u * 1024u && first.waiting_blocks == 0);
    // a frame that changed nothing dispatches nothing
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    JAGE_CHECK(m.cells->stats().frame_pages == 0 && m.cells->stats().frame_grown == 0 && !m.cells->stats().dispatched);
    const std::uint32_t one = vg::cell_word(vg::Cell{1, 200, 255, 0});
    JAGE_CHECK(m.cells->set_cells(0, 0, vg::CellRect{45, 40, 1, 1}, std::span(&one, 1), error));
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
    const vg::RenderStats& v = m.cells->stats();
    std::printf("    one changed cell: %u page, %llu bytes uploaded, %u block grown, dispatched %s\n", v.frame_pages, static_cast<unsigned long long>(v.frame_bytes), v.frame_grown, v.dispatched ? "yes" : "no");
    JAGE_CHECK(v.frame_pages == 1 && v.frame_bytes == 1024 && v.frame_grown == 1 && v.dispatched);

    m.cells->set_upload_budget(1024);
    const std::vector<std::uint32_t> two_pages(32 * 16, one);
    JAGE_CHECK(m.cells->set_cells(0, 0, vg::CellRect{32, 32, 32, 16}, two_pages, error));
    for (const auto limit : {2147483647u, 0u}) {
        s.triangle_budget = limit;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        JAGE_CHECK(v.frame_pages == 1 && v.frame_bytes == 1024);
    }
    JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error) && v.frame_pages == 0);
}

// Heights changed in place under grown cells, as a terrain stroke does: every plant stands on the new ground, the blocks it left alone stay.
JAGE_TEST(render, plants_follow_the_ground_changed_in_place) {
    Gpu g;
    if (!g.start("cells over edited ground")) return;
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, sd::MeadowOptions{}, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(stage);
        sd::look_over(m, 40, 30, 4, 64, 70);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        JAGE_CHECK(grow_all(r, m, s));
        const std::uint64_t grown = m.cells->stats().grown_blocks;
        // a hill of 9 x 9 samples inside the block from (48, 48) to (63, 63)
        std::vector<std::uint16_t> codes = m.terrain->tile(0, 0)->codes;
        const std::uint32_t side = m.terrain->tile(0, 0)->samples + 2;
        for (std::uint32_t z = 51; z < 60; ++z) for (std::uint32_t x = 51; x < 60; ++x) { std::uint16_t& c = codes[static_cast<std::size_t>(z + 1) * side + x + 1]; c = static_cast<std::uint16_t>(std::min(65535, c + 900)); }
        JAGE_CHECK(m.terrain->update(0, 0, jage::terrain::TileRect{51, 51, 59, 59}, codes, 1, error));
        JAGE_CHECK(grow_all(r, m, s));
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
        vg::StageLists lists;
        JAGE_CHECK(m.cells->read_lists(lists, error));
        const jage::terrain::RenderTile& tile = *m.terrain->tile(0, 0);
        std::size_t on_hill = 0, off_ground = 0;
        for (const vg::Record& p : lists.camera.instances) {
            const int qx = static_cast<int>(vg::record_x(p) / 128), qz = static_cast<int>(vg::record_z(p) / 128), fx = static_cast<int>(vg::record_x(p) % 128), fz = static_cast<int>(vg::record_z(p) % 128);
            const int c00 = tile.code(qx, qz), c10 = tile.code(qx + 1, qz), c01 = tile.code(qx, qz + 1), c11 = tile.code(qx + 1, qz + 1);
            const int rise = fx >= fz ? (c10 - c00) * fx + (c11 - c10) * fz : (c11 - c01) * fx + (c01 - c00) * fz;
            off_ground += vg::record_height(p) != static_cast<std::uint32_t>(std::clamp(c00 * 256 + rise * 2, 0, 0xFFFFFF)) ? 1u : 0u;
            on_hill += qx >= 51 && qx < 59 && qz >= 51 && qz < 59 ? 1u : 0u;
        }
        const std::uint64_t again = m.cells->stats().grown_blocks - grown;
        std::printf("    %s stage: %zu plants, %zu on the hill, %zu off the ground, %llu blocks grown again\n", m.cells->stats().gpu ? "GPU" : "CPU", lists.camera.instances.size(), on_hill, off_ground, static_cast<unsigned long long>(again));
        JAGE_CHECK(on_hill > 50 && off_ground == 0 && again == 1);
    }
}

// One plant on ground that rises along x, seen level along the contour; x in metres up the slope from its root
struct SlopePicture {
    static constexpr int kWidth = 320, kHeight = 180;
    static constexpr double kHalf = 0.46630766, kAspect = 320.0 / 180.0;  // the tangent of half the camera's 50 degrees
    std::vector<bool> mask;
    double slope = 0, away = 0, up = 0, s = 0, c = 1;  // the camera behind and over the root, the yaw of the plant's first card
    double ray(int column) const { return ((2 * column + 1) / static_cast<double>(kWidth) - 1) * kHalf * kAspect; }
    double depth(double at) const { return away * c / (c - at * s); }
    bool plant(int column, int row) const { return mask[static_cast<std::size_t>(row) * kWidth + static_cast<std::size_t>(column)]; }
    int column_of(double x) const { return std::clamp(static_cast<int>((-x * c / (away * c - x * s) / (kHalf * kAspect) + 1) * kWidth / 2), 0, kWidth - 1); }
    int row_at(double x, bool top) const {  // of the plant's upper or lower edge, -1 where it does not show
        for (int i = 0; i < kHeight; ++i) if (const int row = top ? i : kHeight - 1 - i; plant(column_of(x), row)) return row;
        return -1;
    }
    double over_ground(double x, int row) const { return up + (1 - (2 * row + 1) / static_cast<double>(kHeight)) * kHalf * depth(ray(column_of(x))) - slope * x; }
};
bool draw_on_slope(Gpu& g, sd::MeadowOptions o, double slope, double away, double up, SlopePicture& out) {
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    o.classes = o.plants_per_class = o.places = 1;
    o.wind = 0;
    o.density = 0;
    const bool built = r.init(error) && sd::build_meadow(r, o, m, error);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    if (!built) return false;
    std::vector<std::uint16_t> codes = m.terrain->tile(0, 0)->codes;
    const int side = static_cast<int>(m.terrain->tile(0, 0)->samples) + 2;
    for (int z = 0; z < side; ++z)
        for (int x = 0; x < side; ++x) codes[static_cast<std::size_t>(z * side + x)] = static_cast<std::uint16_t>(std::clamp(32768 + (x - 65) * slope / m.tiles.terrain().quantum, 0.0, 65535.0));
    const std::uint32_t one = vg::cell_word(vg::Cell{1, 255, 255, 0});
    if (!m.terrain->update(0, 0, jage::terrain::TileRect{0, 0, 128, 128}, codes, 1, error) || !m.cells->set_cells(0, 0, vg::CellRect{64, 64, 1, 1}, std::span(&one, 1), error)) return false;
    const float ground = sd::ground_height(m, 64, 64);
    sd::aim(m.stage, {64.5f, ground + 4, 58}, {64.5f, ground, 64.5f});
    rn::RenderSettings s = sd::check_settings(SlopePicture::kWidth, SlopePicture::kHeight);
    s.shadows = false;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    std::vector<std::uint8_t> px;
    vg::StageLists lists;
    if (!grow_all(r, m, s) || !r.render_to_image(m.stage.world, s, px, error) || !m.cells->read_lists(lists, error) || lists.camera.instances.size() != 1) return false;
    const vg::Record& p = lists.camera.instances[0];
    const double yaw = vg::record_yaw(p) * 6.283185307 / 256, x = vg::record_x(p) / 128.0, z = vg::record_z(p) / 128.0;
    const double y = m.tiles.terrain().base + vg::record_height(p) / 256.0 * m.tiles.terrain().quantum;
    const auto at = [](double ax, double ay, double az) { return jage::schema::Vec3{static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(az)}; };
    sd::aim(m.stage, at(x, y + up, z - away), at(x, y + up, z));
    out = {plant_mask(r, m, s, px), slope, away, up, std::sin(yaw), std::cos(yaw)};
    return true;
}

// With lean 0 the top stands over the root and a tuft's foot falls with the ground, with lean 1 the top leans aside and the foot is level.
JAGE_TEST(render, a_plant_without_lean_stands_upright_on_a_slope) {
    Gpu g;
    if (!g.start("a plant on a slope")) return;
    for (const float lean : {0.0f, 1.0f}) {
        sd::MeadowOptions o;
        o.lean = lean;
        SlopePicture tree, tuft;
        o.min_height = o.max_height = 8;
        JAGE_CHECK(draw_on_slope(g, o, 0.8391, 24, 4, tree));
        o.min_height = o.max_height = 0.4f;
        JAGE_CHECK(draw_on_slope(g, o, 0.8391, 0.6, 0.15, tuft));
        if (tree.mask.empty() || tuft.mask.empty()) return;
        double aside = 0, count = 0;
        for (int row = 0, last = SlopePicture::kHeight; row < last; ++row)
            for (int column = 0; column < SlopePicture::kWidth; ++column)
                if (tree.plant(column, row)) { last = std::min(last, row + 3); aside -= tree.ray(column) * tree.depth(tree.ray(column)); count += 1; }
        aside = std::fabs(aside / std::max(count, 1.0));
        const int low = tuft.row_at(-0.05, false), high = tuft.row_at(0.05, false);
        const double line = static_cast<double>(low - high) / (tuft.column_of(-0.05) - tuft.column_of(0.05));
        std::printf("    lean %.0f: the top %.2f m beside the root, a tuft's foot %.2f rows a column\n", static_cast<double>(lean), aside, line);
        JAGE_CHECK(count > 0 && (lean > 0 ? aside > 4 : aside < 0.5));
        JAGE_CHECK(low >= 0 && high >= 0 && (lean > 0 ? line < 0.55 : line > 0.65));
    }
}

// A cushion keeps its height across its width, neither folded into the rising ground nor drawn out over the falling one; no air under a trunk.
JAGE_TEST(render, a_low_cushion_and_a_wide_trunk_stand_on_the_slope_across_their_width) {
    Gpu g;
    if (!g.start("wide plants on a slope")) return;
    struct Case { const char* name; float height, width; double slope, away, up, least, most; };
    for (const Case& k : {Case{"cushion", 0.15f, 0.5f, 0.8391, 1.2, 0.3, 0.05, 0.25}, Case{"trunk", 8, 2, 1, 4.5, 1, 1, 9}}) {
        sd::MeadowOptions o;
        o.lean = 0;
        o.min_height = o.max_height = k.height;
        o.card_width = k.width / k.height;
        SlopePicture seen;
        JAGE_CHECK(draw_on_slope(g, o, k.slope, k.away, k.up, seen));
        if (seen.mask.empty()) return;
        double air = -1, least = 99, most = -99;
        for (int i = -9; i <= 9; i += 2) {
            const double x = i * 0.05 * static_cast<double>(k.width);
            const int foot = seen.row_at(x, false), top = seen.row_at(x, true);
            if (foot >= 0) air = std::max(air, seen.over_ground(x, foot));
            least = std::min(least, top < 0 ? 0 : seen.over_ground(x, top));
            most = std::max(most, top < 0 ? 0 : seen.over_ground(x, top));
        }
        std::printf("    %s: at most %.3f m of air under its foot, %.2f to %.2f m over the ground\n", k.name, air, least, most);
        JAGE_CHECK(air > -1 && air <= 0.05);
        JAGE_CHECK(least >= k.least && most <= k.most);
    }
}

// The terrain's drawn relief (manual 42, "Relief"): ground pressed 0.4 m down takes the plants on it along, on both stages and in no list.
JAGE_TEST(render, plants_stand_on_the_drawn_relief) {
    Gpu g;
    if (!g.start("cells on a relief")) return;
    if (g.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, sd::MeadowOptions{}, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(stage);
        // looks down, so that all it sees lies where the relief has its full height
        const auto stand = [&](float up) {
            const float eye = sd::ground_height(m, 50, 50) + 2 + up, at = sd::ground_height(m, 51.5f, 51.5f) + up;
            sd::aim(m.stage, {50, eye, 50}, {51.5f, at, 51.5f});
        };
        stand(0);
        rn::RenderSettings s = sd::check_settings(320, 180);
        s.shadows = false;
        JAGE_CHECK(grow_all(r, m, s));
        const std::vector<std::uint8_t> black(4 * 4 * 4, 0);
        rn::GpuMaterial mat;
        mat.sampler = r.textures().sampler();
        mat.parallax_map = r.textures().add_rgba8("pressed-height", 4, 4, black, false);
        rn::GroundPatchDraw d;
        d.material = r.materials().add("pressed", mat, "lit.slang", false, false);
        d.depth = 0.4f; d.level = 1; d.edge = 0.5f; d.repeat = 4;
        const std::vector<jage::schema::Vec3d> way{{30, 0, 30}, {100, 0, 100}};
        d.cuts = rn::ground_patch_cuts(way, 60);
        r.set_ground_patches({d});
        const auto plants = [&](bool relief, float up, vg::StageLists& lists) {
            s.terrain_relief = relief;
            stand(up);
            std::vector<std::uint8_t> px;
            for (int f = 0; f < 600 && (f < 2 || !m.terrain->relief_settled()); ++f) JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error));
            std::vector<bool> mask = plant_mask(r, m, s, px);
            JAGE_CHECK(m.cells->read_lists(lists, error));
            return mask;
        };
        const auto apart = [](const std::vector<bool>& a, const std::vector<bool>& b) {
            std::size_t n = 0;
            for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) n += a[i] != b[i] ? 1u : 0u;
            return n;
        };
        // ground 0.4 m lower looks as the flat one does to an eye 0.4 m higher
        vg::StageLists on_flat, on_lower, from_above;
        const std::vector<bool> flat = plants(false, 0, on_flat), lower = plants(true, 0, on_lower), above = plants(false, 0.4f, from_above);
        const std::size_t off = apart(lower, above), moved = apart(flat, above);
        std::printf("    %s stage: %zu pixels of the plants apart from the same ground seen 0.4 m higher, %zu on the flat patch\n", stage == vg::StageMode::Gpu ? "GPU" : "CPU", off, moved);
        JAGE_CHECK(moved > 2000 && off * 20 < moved && on_flat.camera.instances.size() == on_lower.camera.instances.size());
        r.set_ground_patches({});
    }
}

// The surface map changed in place, as the paint and hole brushes do: painted plants carry the new layer, none stands in the hole.
JAGE_TEST(render, plants_follow_the_surface_painted_and_cut_in_place) {
    Gpu g;
    if (!g.start("cells over a painted and cut surface")) return;
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.layers = 4;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(stage);
        sd::look_over(m, 40, 30, 4, 64, 70);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        JAGE_CHECK(grow_all(r, m, s));
        const std::uint64_t grown = m.cells->stats().grown_blocks;
        // inside the block from (48, 48) to (63, 63): quads 50 to 57 painted with another layer, 58 to 61 cut
        const jage::terrain::RenderTile& before = *m.terrain->tile(0, 0);
        std::vector<std::uint8_t> quads = before.surface;
        const std::uint32_t side = before.samples + 1, old_layer = before.quad(50, 50), new_layer = (old_layer + 1) % o.layers;
        for (std::uint32_t z = 50; z < 58; ++z)
            for (std::uint32_t x = 50; x < 62; ++x) quads[static_cast<std::size_t>(z + 1) * side + x + 1] = x < 58 ? static_cast<std::uint8_t>(new_layer) : jage::terrain::kCutQuad;
        std::vector<std::uint8_t> px;
        vg::StageLists lists;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error) && m.cells->read_lists(lists, error));
        std::uint32_t painted_before = 0xFFFFFFFFu;
        for (const vg::Record& p : lists.camera.instances)
            if (vg::record_x(p) / 128 == 50 && vg::record_z(p) / 128 >= 50 && vg::record_z(p) / 128 < 58) painted_before = vg::record_layer(p);
        JAGE_CHECK(m.terrain->update_surface(0, 0, jage::terrain::TileRect{50, 50, 61, 57}, quads, error));
        JAGE_CHECK(grow_all(r, m, s));
        JAGE_CHECK(r.render_to_image(m.stage.world, s, px, error) && m.cells->read_lists(lists, error));
        std::size_t painted = 0, old_layered = 0, in_hole = 0;
        std::uint32_t painted_after = 0xFFFFFFFFu;
        for (const vg::Record& p : lists.camera.instances) {
            const std::uint32_t qx = vg::record_x(p) / 128, qz = vg::record_z(p) / 128;
            if (qz < 50 || qz >= 58 || qx < 50 || qx >= 62) continue;
            if (qx >= 58) { ++in_hole; continue; }
            ++painted;
            if (painted_after == 0xFFFFFFFFu) painted_after = vg::record_layer(p);
            old_layered += vg::record_layer(p) != painted_after || vg::record_layer(p) == painted_before ? 1u : 0u;
        }
        const std::uint64_t again = m.cells->stats().grown_blocks - grown;
        std::printf("    %s stage: %zu plants on the painted quads, %zu of them on another layer than %u (was %u), %zu in the hole, %llu blocks grown again\n",
                    m.cells->stats().gpu ? "GPU" : "CPU", painted, old_layered, painted_after, painted_before, in_hole, static_cast<unsigned long long>(again));
        JAGE_CHECK(painted_before != 0xFFFFFFFFu && painted > 20 && old_layered == 0 && in_hole == 0 && again == 1);
    }
}

// Rock painted over grass where the grass cover does not grow on rock: its plants leave the painted quads alone, the block grows
// again, the rest stay; painting the old layer back brings them back.
JAGE_TEST(render, a_cover_leaves_a_layer_painted_over_it_that_it_does_not_grow_on) {
    Gpu g;
    if (!g.start("cells over a layer their cover does not grow on")) return;
    std::uint32_t old_layer = 0;
    {
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.layers = 4;
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        old_layer = m.terrain->tile(0, 0)->quad(50, 50);
    }
    const std::uint32_t rock = (old_layer + 1) % 4;
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        rn::Renderer r(*g.dev);
        std::string error;
        sd::Meadow m;
        sd::MeadowOptions o;
        o.layers = 4;
        o.cover_layers[0] = 0xFu & ~(1u << rock);  // every cover grows on the generated layers but the rock one
        JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        m.cells->set_stage(stage);
        sd::look_over(m, 40, 30, 4, 64, 70);
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        const auto count = [&](std::size_t& inside, std::size_t& outside) {
            std::vector<std::uint8_t> px;
            vg::StageLists lists;
            JAGE_CHECK(grow_all(r, m, s) && r.render_to_image(m.stage.world, s, px, error) && m.cells->read_lists(lists, error));
            inside = outside = 0;
            for (const vg::Record& p : lists.camera.instances) {
                const std::uint32_t qx = vg::record_x(p) / 128, qz = vg::record_z(p) / 128;
                (qx >= 50 && qx < 58 && qz >= 50 && qz < 58 ? inside : outside) += 1;
            }
        };
        std::size_t in0 = 0, out0 = 0, in1 = 0, out1 = 0, in2 = 0, out2 = 0;
        count(in0, out0);
        const std::uint64_t grown = m.cells->stats().grown_blocks;
        const std::vector<std::uint8_t> before = m.terrain->tile(0, 0)->surface;
        std::vector<std::uint8_t> quads = before;
        const std::uint32_t side = m.terrain->tile(0, 0)->samples + 1;
        for (std::uint32_t z = 50; z < 58; ++z) for (std::uint32_t x = 50; x < 58; ++x) quads[static_cast<std::size_t>(z + 1) * side + x + 1] = static_cast<std::uint8_t>(rock);
        JAGE_CHECK(m.terrain->update_surface(0, 0, jage::terrain::TileRect{50, 50, 57, 57}, quads, error));
        count(in1, out1);
        const std::uint64_t again = m.cells->stats().grown_blocks - grown;
        JAGE_CHECK(m.terrain->update_surface(0, 0, jage::terrain::TileRect{50, 50, 57, 57}, before, error));
        count(in2, out2);
        std::printf("    %s stage: %zu plants on the quads, %zu once rock is painted there (%llu block grown again), %zu painted back; %zu, %zu and %zu elsewhere\n",
                    m.cells->stats().gpu ? "GPU" : "CPU", in0, in1, static_cast<unsigned long long>(again), in2, out0, out1, out2);
        JAGE_CHECK(in0 > 20 && in1 == 0 && again == 1 && in2 == in0 && out1 == out0 && out2 == out0);
    }
}

JAGE_TEST(cullgpu, a_cut_into_dense_cells_prices_the_new_view_before_the_first_gpu_totals) {
    Gpu g;
    if (!g.start("plants under a frame budget")) return;
    std::vector<std::uint32_t> cpu;
    for (const auto stage : stages(g)) {
        Shade t(g);
        sd::MeadowOptions o;
        o.project_levels = true;
        o.layers = 2;
        o.min_height = 3.6f;
        o.max_height = 4;
        o.caster_reach = 40;
        t.s.shadow_distance = 40;
        t.s.shadows = false;
        JAGE_CHECK(t.open(o, 0, stage));
        // Look over the opaque cards so a walk reveals different samples of the ground tint.
        const auto forward = [&](float advance) { sd::look_over(t.m, 64, 30 + advance, 6, 64, 70 + advance); };
        forward(0);
        JAGE_CHECK(t.run(2));
        const auto plain = t.px;
        const auto full = t.r.stats().camera_triangles_drawn;
        if (full <= 1 || full >= 2147483647) {
            std::printf("    %s stage, full camera cost %llu triangles\n", stage_name(stage), static_cast<unsigned long long>(full));
            JAGE_CHECK(false);
            return;
        }
        t.s.triangle_budget = 2147483647;
        JAGE_CHECK(t.run(1) && t.px == plain && t.r.stats().triangle_error == 1);
        t.s.triangle_budget = static_cast<std::uint32_t>(full - 1);
        // The return from z = 16 brings eight blocks into reach, one frame of GPU growth.
        sd::look_over(t.m, 64, 16, 6, 64, -24);
        JAGE_CHECK(t.run(2));
        forward(0);
        t.r.cut_camera();
        JAGE_CHECK(t.run(1));
        const auto& st = t.r.stats();
        vg::StageLists shown;
        JAGE_CHECK(t.m.cells->read_lists(shown, t.error));
        std::uint64_t drawn = 0;
        for (std::size_t k = 0; k < shown.camera.counts.size(); ++k) {
            const auto& key = t.m.cells->bake().keys[k];
            const auto& lod = t.r.meshes().mesh(key.mesh)->lods[key.level];
            drawn += static_cast<std::uint64_t>(shown.camera.counts[k]) * (lod.index_count / 3);
        }
        const auto& cells = t.m.cells->stats();
        std::printf("    %s cut, full %llu, asked %llu, limit %u, drawn %llu, plants %llu, other %llu, error %.6f, blocks %u, grown %u, waiting %u\n",
                    stage_name(stage), static_cast<unsigned long long>(full), static_cast<unsigned long long>(st.camera_triangles_asked), t.s.triangle_budget,
                    static_cast<unsigned long long>(st.camera_triangles_drawn), static_cast<unsigned long long>(drawn), static_cast<unsigned long long>(st.triangles),
                    static_cast<double>(st.triangle_error), cells.blocks, cells.frame_grown, cells.waiting_blocks);
        JAGE_CHECK(cells.waiting_blocks == 0);
        JAGE_CHECK(st.triangle_error > 1 && st.camera_triangles_asked == full && st.camera_triangles_drawn <= t.s.triangle_budget);
        JAGE_CHECK(drawn > 0 && st.camera_triangles_drawn == drawn + st.triangles);
        if (stage == vg::StageMode::Cpu) cpu = shown.camera.counts;
        else {
            if (cpu != shown.camera.counts) {
                std::printf("    keys CPU %zu GPU %zu\n", cpu.size(), shown.camera.counts.size());
                for (std::size_t k = 0; k < std::min(cpu.size(), shown.camera.counts.size()); ++k)
                    if (cpu[k] != shown.camera.counts[k]) std::printf("    key %zu CPU %u GPU %u\n", k, cpu[k], shown.camera.counts[k]);
            }
            JAGE_CHECK(cpu == shown.camera.counts);
        }

        using Place = std::array<std::uint32_t, 3>;
        const auto levels = [&]() {
            vg::StageLists now;
            JAGE_CHECK(t.m.cells->read_lists(now, t.error));
            std::map<Place, unsigned> result;
            for (std::size_t k = 0; k < now.camera.counts.size(); ++k) {
                for (std::uint32_t i = 0; i < now.camera.counts[k]; ++i) {
                    const auto& rec = now.camera.instances[now.camera.offsets[k] + i];
                    result[{rec.w[0], rec.w[1], rec.w[2] & 0x3FFFu}] = t.m.cells->bake().keys[k].level;
                }
            }
            return result;
        };
        const auto still = levels();
        unsigned sways = 0;
        for (int i = 0; i < 8; ++i) {
            const float sway = i % 2 == 0 ? 0.09f : 0.0f;
            forward(sway);
            JAGE_CHECK(t.run(1) && t.r.stats().triangle_error > 1);
            for (const auto& [place, level] : levels()) {
                const auto it = still.find(place);
                if (it != still.end() && it->second != level) ++sways;
            }
        }
        if (still.empty() || sways != 0) std::printf("    %s stage, %zu places, %u level changes on sways\n", stage_name(stage), still.size(), sways);
        JAGE_CHECK(!still.empty() && sways == 0);

        // Compare both the mean change and flashes in individual channels at the same point on the walk.
        std::vector<std::uint8_t> baseline;
        const auto walk = [&](std::uint32_t limit) {
            std::size_t channel = 0;
            t.s.triangle_budget = limit;
            t.r.cut_camera();
            JAGE_CHECK(t.run(2));
            float previous = t.r.stats().triangle_error, earlier = previous;
            std::uint64_t peak = 0;
            unsigned reversals = 0, changes = 0;
            auto last = levels();
            std::set<Place> switched;
            unsigned repeated = 0, switches = 0;
            for (int i = 1; i <= 24; ++i) {
                if (i == 13) switched.clear();
                const auto before = t.px;
                const float advance = static_cast<float>(std::min(i, 24 - i)) / 12;
                forward(advance);
                JAGE_CHECK(t.run(1) && t.px.size() == before.size());
                const float now = t.r.stats().triangle_error;
                changes += now != previous ? 1u : 0u;
                const bool over = limit != 0 && st.camera_triangles_drawn > limit;
                if (now != previous || over) {
                    std::printf("    %s walk, frame %d, error %.6f to %.6f, asked %llu, drawn %llu, limit %u\n", stage_name(stage), i,
                                static_cast<double>(previous), static_cast<double>(now), static_cast<unsigned long long>(st.camera_triangles_asked),
                                static_cast<unsigned long long>(st.camera_triangles_drawn), limit);
                }
                JAGE_CHECK(!over);
                reversals += i != 13 && now == earlier && previous != now ? 1u : 0u;
                for (const auto& [place, level] : levels()) {
                    auto [it, added] = last.try_emplace(place, level);
                    if (added || it->second == level) continue;
                    it->second = level;
                    ++switches;
                    if (!switched.insert(place).second) ++repeated;
                }
                earlier = previous;
                previous = now;
                std::uint64_t delta = 0;
                for (std::size_t k = 0; k < std::min(before.size(), t.px.size()); ++k) {
                    if (k % 4 == 3) continue;
                    const auto change = static_cast<std::uint8_t>(std::abs(static_cast<int>(before[k]) - t.px[k]));
                    delta += change;
                    if (limit == 0) baseline.push_back(change);
                    else if (change == 255) JAGE_CHECK(channel < baseline.size() && baseline[channel] != 0);
                    ++channel;
                }
                peak = std::max(peak, delta);
            }
            JAGE_CHECK(channel == baseline.size());
            const double mean = static_cast<double>(peak) / (3 * t.s.width * t.s.height);
            std::printf("    %s stage, limit %u, %u changes, %u reversals, peak mean RGB change %.6f\n", stage_name(stage), limit, changes, reversals, mean);
            std::printf("    %u plant switches, %u repeated in one direction, %u on sways\n", switches, repeated, sways);
            JAGE_CHECK(reversals == 0 && switches > 0 && repeated == 0);
            return mean;
        };
        const double normal = walk(0);
        const double limited = walk(static_cast<std::uint32_t>(full - 1));
        JAGE_CHECK(normal > 0);
        JAGE_CHECK(limited <= normal + 1);

        t.s.shadows = true;
        t.s.sun_shadow_cache = false;
        t.s.shadow_lod_threshold = 1;
        t.s.triangle_budget = 0;
        JAGE_CHECK(t.run(2));
        const auto all = st.camera_triangles_drawn + st.shadow_triangles_drawn;
        JAGE_CHECK(all > 1 && all < 2147483647);
        t.s.triangle_budget = static_cast<std::uint32_t>(all - 1);
        JAGE_CHECK(t.run(3));
        std::uint64_t rings = 0;
        for (const auto& ring : submitted(t)) rings += ring.triangles;
        JAGE_CHECK(rings > 0 && st.shadow_triangles_drawn >= rings);
        JAGE_CHECK(st.triangle_error > 1 && st.camera_triangles_drawn + st.shadow_triangles_drawn <= t.s.triangle_budget);
    }
}

namespace {
bool replace_field(rn::Renderer& r, sd::Meadow& m, const sd::MeadowOptions& o, const vg::VegetationTable& source, std::string& error) {
    m.cells.reset();
    if (!vg::compile_table(source, 128, m.table, error)) return false;
    m.cells = vg::VegetationRenderer::create(r, *m.terrain, m.tiles.grid(), m.table, sd::meadow_sources(r, o), error);
    return m.cells && m.cells->admit(0, 0, vg::deflate_cells(sd::meadow_cells(o, 128)), error);
}

bool tuft_field(rn::Renderer& r, sd::Meadow& m, sd::MeadowOptions& o, std::string& error) {
    o.classes = o.plants_per_class = o.places = 1;
    o.wind = 0;
    o.caster_reach = 45;
    o.min_height = o.max_height = 2;
    if (!r.init(error) || !sd::build_meadow(r, o, m, error)) return false;
    vg::VegetationTable source = m.table.source;
    auto& tuft = source.plants[0];
    const auto cards = sd::card_levels(4);
    tuft.mesh.id = 101;
    tuft.own_levels[0] = {{102}, 8, 1};
    tuft.own_levels[1] = {{sd::kMeadowMesh}, 20, 8};
    r.bind_mesh(101, r.meshes().add_primitive("field/near", cards.lods[2].mesh));
    r.bind_mesh(102, r.meshes().add_primitive("field/middle", cards.lods[3].mesh));
    return replace_field(r, m, o, source, error);
}
}  // namespace

JAGE_TEST(cullgpu, a_smaller_budget_charges_the_remaining_clumps_and_drops_the_other_places) {
    Gpu g;
    if (!g.start("one clump under a frame budget")) return;
    std::vector<std::uint32_t> cpu;
    for (const auto stage : stages(g)) {
        rn::Renderer r(*g.dev);
        sd::Meadow m;
        sd::MeadowOptions o;
        std::string error;
        const bool ready = tuft_field(r, m, o, error);
        JAGE_CHECK(ready);
        if (!ready) return;
        m.cells->set_stage(stage);
        sd::look_over(m, 64, 30, 3, 64, 70);
        auto s = sd::check_settings(160, 90);
        s.shadows = false;
        s.vegetation_density = s.vegetation_reach = 1;
        s.triangle_budget = 2147483647;
        vg::StageLists before, after;
        JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(before, error));
        const auto full = r.stats().camera_triangles_drawn;
        const auto fixed = r.stats().triangles;
        JAGE_CHECK(full > fixed && full < 2147483647);
        if (full <= fixed) return;
        s.triangle_budget = static_cast<std::uint32_t>(fixed + (full - fixed) / 2);
        r.cut_camera();
        JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(after, error));
        const auto& counts = after.camera.counts;
        JAGE_CHECK(counts.size() == 3 && after.camera.instances.size() < before.camera.instances.size());
        if (counts.size() != 3) return;
        const auto& stats = r.stats();
        JAGE_CHECK(stats.triangle_error > 1 && stats.camera_triangles_asked == full && stats.camera_triangles_drawn <= s.triangle_budget);
        JAGE_CHECK(counts[2] > 0 && stats.camera_triangles_drawn == stats.triangles + 64u * counts[0] + 16u * counts[1] + 4u * counts[2]);
        if (stage == vg::StageMode::Cpu) cpu = counts;
        else JAGE_CHECK(counts == cpu);
    }
}

JAGE_TEST(cullgpu, both_stages_spread_short_switches_across_the_band) {
    Gpu g;
    if (!g.start("short switch bands") || !vg::gpu::capable(g.dev->capabilities())) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    std::string error;
    if (!tuft_field(r, m, o, error)) { JAGE_CHECK(false); return; }
    auto source = m.table.source;
    source.plants[0].own_levels[0].from = 24.0f / 256;
    if (!replace_field(r, m, o, source, error)) { JAGE_CHECK(false); return; }
    auto s = sd::check_settings(96, 54);
    s.shadows = false;
    s.vegetation_density = s.vegetation_reach = 1;
    struct Example { int x, z; std::uint32_t size, level; };
    for (const Example e : {Example{47, 79, 0, 1}, Example{66, 54, 255, 0}}) {
        const auto pose = vg::hash(e.x, e.z, 0, vg::kSaltPose);
        const float x = static_cast<float>(e.x) + static_cast<float>(pose & 127u) / 128;
        const float z = static_cast<float>(e.z) + static_cast<float>((pose >> 7) & 127u) / 128;
        std::vector<std::uint32_t> one(128 * 128);
        one[static_cast<std::size_t>(e.z * 128 + e.x)] = vg::cell_word({1, 255, 255, 0});
        JAGE_CHECK(m.cells->set_cells(0, 0, {0, 0, 128, 128}, one, error));
        sd::look_over(m, x, z - 19.0f / 256, 3, x, z);
        for (const auto stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
            m.cells->set_stage(stage);
            vg::StageLists lists;
            JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(lists, error));
            JAGE_CHECK(m.cells->stats().gpu == (stage == vg::StageMode::Gpu));
            const auto& camera = lists.camera;
            JAGE_CHECK(camera.instances.size() == 1 && vg::record_size(camera.instances[0]) == e.size);
            JAGE_CHECK(camera.counts.size() == 3 && camera.counts[e.level] == 1);
        }
    }
}

JAGE_TEST(render, plant_keys_follow_authored_numbers_as_finer_levels_arrive) {
    Gpu g;
    if (!g.start("plants with two coarse levels")) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.classes = o.plants_per_class = o.places = 1;
    std::string error;
    if (!r.init(error) || !sd::build_meadow(r, o, m, error)) { JAGE_CHECK(false); return; }
    auto source = m.table.source;
    source.plants[0].mesh.id = 103;
    source.plants[0].levels = 4;
    const auto data = rn::MeshStore::prepare(sd::card_levels(4));
    const std::span<const rn::MeshStore::PreparedLod> levels(data);
    const auto mesh = r.meshes().add_prepared("field/coarse", levels.last(2));
    r.bind_mesh(103, mesh);
    if (!replace_field(r, m, o, source, error)) { JAGE_CHECK(false); return; }
    sd::look_over(m, 64, 30, 3, 64, 70);
    auto s = sd::check_settings(160, 90);
    const auto check = [&](std::uint32_t first) {
        const auto& keys = m.cells->bake().keys;
        JAGE_CHECK(keys.size() == 4);
        for (std::uint32_t i = 0; i < keys.size(); ++i) {
            const auto slot = std::max(first, i) - first;
            JAGE_CHECK(keys[i].mesh == mesh && keys[i].level == slot);
            JAGE_CHECK(keys[i].page == r.meshes().mesh(mesh)->lods[slot].page);
        }
    };
    check(2);
    for (const auto first : {2u, 1u, 0u}) {
        if (first < 2) JAGE_CHECK(r.meshes().add_levels(mesh, levels.subspan(first, 1)));
        for (const auto stage : stages(g)) {
            m.cells->set_stage(stage);
            JAGE_CHECK(grow_all(r, m, s));
            check(first);
        }
    }
}

JAGE_TEST(render, a_missing_plant_mesh_uses_the_next_key_for_camera_and_sun) {
    Gpu g;
    if (!g.start("plant level arrival")) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    std::string error;
    if (!tuft_field(r, m, o, error)) { JAGE_CHECK(false); return; }
    auto source = m.table.source;
    source.plants[0].mesh.id = 103;
    sd::look_over(m, 64, 30, 3, 64, 70);
    auto s = sd::check_settings(160, 90);
    s.shadows = true;
    s.sun_shadow_cache = false;
    s.vegetation_density = s.vegetation_reach = 1;
    for (const auto stage : stages(g)) {
        r.bind_mesh(103, 0);
        if (!replace_field(r, m, o, source, error)) { JAGE_CHECK(false); return; }
        m.cells->set_stage(stage);
        for (const auto id : {102u, 101u}) {
            if (id == 101) r.bind_mesh(103, r.bound_mesh(101));
            vg::StageLists lists;
            if (!grow_all(r, m, s) || !m.cells->read_lists(lists, error)) { JAGE_CHECK(false); return; }
            const auto& keys = m.cells->bake().keys;
            JAGE_CHECK(keys.size() == 3 && keys[0].mesh == r.bound_mesh(id) && keys[1].mesh == r.bound_mesh(102));
            if (id == 102) {
                const auto plans = m.cells->stats().plan_builds;
                const auto other = r.meshes().add_primitive("field/other", sd::card_levels(4).lods[1].mesh);
                JAGE_CHECK(other != 0 && grow_all(r, m, s));
                JAGE_CHECK(plans > 0 && m.cells->stats().plan_builds == plans);
                JAGE_CHECK(r.meshes().remove("field/other"));
            }
            JAGE_CHECK(lists.camera.counts.size() == 3 && lists.camera.counts[0] != 0);
            JAGE_CHECK(std::ranges::any_of(lists.casters, [](const auto& c) { return !c.plants.counts.empty() && c.plants.counts[0] != 0; }));
        }
    }
}

JAGE_TEST(render, one_clump_for_eight_places_in_the_camera_and_every_sun_level) {
    Gpu g;
    if (!g.start("one clump for eight places")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    const bool ready = tuft_field(r, m, o, error);
    JAGE_CHECK(ready);
    if (!ready) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 64, 30, 3, 64, 70);
    auto s = sd::check_settings(160, 90);
    s.shadows = true;
    s.sun_shadow_cache = false;
    s.vegetation_density = s.vegetation_reach = 1;
    vg::FrameInputs in;
    in.eye_x = 64;
    in.eye_z = 30;
    in.chunk_side = 128;
    vg::Lists cpu;
    for (const auto stage : stages(g)) {
        m.cells->set_stage(stage);
        vg::StageLists lists;
        JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(lists, error));
        const auto levels = m.cells->levels(0);
        const auto& camera = lists.camera;
        JAGE_CHECK(levels.size() == 3 && camera.counts.size() == 3);
        if (levels.size() != 3 || camera.counts.size() != 3) return;
        JAGE_CHECK(levels[2].from == 20 && levels[2].share == 8);
        const auto f = vg::cull_frame(m.table, m.cells->resident(), in);
        const std::uint32_t triangles[] = {64, 16, 4};
        std::map<std::uint32_t, std::uint32_t> shown;
        for (std::uint32_t k = 0; k < 3; ++k) {
            JAGE_CHECK(camera.counts[k] > 0 && levels[k].triangles == triangles[k] && levels[k].places == camera.counts[k]);
            std::printf("    %s level %u: %u places, %u triangles\n", stage_name(stage), k, camera.counts[k], triangles[k] * camera.counts[k]);
            for (std::uint32_t i = 0; i < camera.counts[k]; ++i) {
                const auto& rec = camera.instances[camera.offsets[k] + i];
                JAGE_CHECK(vg::place_key(f, rec) == k && shown.emplace(rec.w[0], k).second);
                if (k == 2) JAGE_CHECK(vg::record_rank(rec) < 32);
            }
        }
        if (stage == vg::StageMode::Cpu) cpu = camera;
        else JAGE_CHECK(camera.instances == cpu.instances && camera.counts == cpu.counts);
        std::uint32_t clumps = 0;
        for (const auto& caster : lists.casters) {
            const auto& plants = caster.plants;
            for (std::uint32_t k = 0; k < plants.counts.size(); ++k)
                for (std::uint32_t i = 0; i < plants.counts[k]; ++i) {
                    const auto& rec = plants.instances[plants.offsets[k] + i];
                    const auto at = shown.find(rec.w[0]);
                    if (at == shown.end()) continue;
                    JAGE_CHECK(k == at->second);
                    if (k == 2) ++clumps;
                }
        }
        JAGE_CHECK(clumps > 0);
        sd::look_over(m, 64, 30, 3, 74, 70);
        vg::StageLists turned;
        JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(turned, error));
        std::size_t common = 0;
        for (std::size_t k = 0; k < turned.camera.counts.size(); ++k)
            for (std::uint32_t i = 0; i < turned.camera.counts[k]; ++i) {
                const auto& rec = turned.camera.instances[turned.camera.offsets[k] + i];
                const auto at = shown.find(rec.w[0]);
                if (at == shown.end()) continue;
                ++common;
                JAGE_CHECK(k == at->second && vg::place_key(f, rec) == k);
            }
        JAGE_CHECK(common > 0);
        sd::look_over(m, 64, 30, 3, 64, 70);
    }
}

JAGE_TEST(render, automatic_distances_follow_each_preceding_mesh_and_the_reach_lever) {
    Gpu g;
    if (!g.start("plant triangles on screen")) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    std::string error;
    const bool ready = tuft_field(r, m, o, error);
    JAGE_CHECK(ready);
    if (!ready) return;
    auto source = m.table.source;
    auto& tuft = source.plants[0];
    tuft.min_height = tuft.max_height = 0.25f;
    tuft.own_levels[0].from = tuft.own_levels[1].from = 0;
    JAGE_CHECK(replace_field(r, m, o, source, error));
    if (!m.cells) return;
    sd::look_over(m, 64, 30, 3, 64, 70);
    auto s = sd::check_settings(160, 90);
    s.shadows = false;
    for (float scale : {1.0f, 0.5f}) {
        s.vegetation_reach = scale;
        JAGE_CHECK(grow_all(r, m, s));
        const auto levels = m.cells->levels(0);
        JAGE_CHECK(levels.size() == 3);
        if (levels.size() != 3) return;
        const float first = 1080.0f * 0.25f * scale / (2 * std::tan(25.0f * 3.14159265f / 180) * std::sqrt(8.0f * 64));
        JAGE_CHECK(std::abs(levels[1].from - first) < 0.001f && std::abs(levels[2].from - first * 2) < 0.001f);
    }
}

JAGE_TEST(render, walking_across_a_switch_changes_one_silhouette_through_zero_pixels) {
    Gpu g;
    if (!g.start("a place at its switch")) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    std::string error;
    const bool ready = tuft_field(r, m, o, error);
    JAGE_CHECK(ready);
    if (!ready) return;
    m.cells->set_stage(vg::StageMode::Cpu);
    auto s = sd::check_settings(320, 180);
    s.shadows = false;
    s.vegetation_reach = s.vegetation_density = 1;
    sd::look_over(m, 64, 30, 3, 64, 70);
    JAGE_CHECK(grow_all(r, m, s));
    const auto& all = m.cells->camera_lists().instances;
    const auto it = std::find_if(all.begin(), all.end(), [](const vg::Record& rec) {
        return vg::record_rank(rec) < 32 && vg::record_size(rec) >= 96 && vg::record_size(rec) <= 160 && vg::record_z(rec) > 40 * 128;
    });
    JAGE_CHECK(it != all.end());
    if (it == all.end()) return;
    const auto plant = *it;
    const float x = static_cast<float>(vg::record_x(plant)) / 128, z = static_cast<float>(vg::record_z(plant)) / 128;
    std::vector<std::uint32_t> one(128 * 128);
    one[vg::record_z(plant) / 128 * 128 + vg::record_x(plant) / 128] = vg::cell_word({1, 255, 255, 0});
    JAGE_CHECK(m.cells->set_cells(0, 0, {0, 0, 128, 128}, one, error));
    const float y = sd::ground_height(m, x, z);
    const float at = std::sqrt(225.0f + 175.0f * static_cast<float>(vg::record_size(plant)) / 256.0f);
    std::vector<bool> last;
    std::size_t largest = 0, change = 0, middle = 0;
    std::uint32_t switches = 0, previous = 1;
    for (int step = -12; step <= 12; ++step) {
        sd::aim(m.stage, {x, y + 3, z - (at + static_cast<float>(step) / 12)}, {x, y + 1, z});
        std::vector<std::uint8_t> image;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, image, error));
        const auto& list = m.cells->camera_lists();
        JAGE_CHECK(list.instances.size() == 1 && list.instances[0] == plant);
        if (list.counts.size() != 3) return;
        const std::uint32_t level = list.counts[1] ? 1u : 2u;
        switches += level != previous ? 1u : 0u;
        previous = level;
        m.cells->set_drawn(false);
        std::vector<std::uint8_t> ground;
        JAGE_CHECK(r.render_to_image(m.stage.world, s, ground, error));
        m.cells->set_drawn(true);
        if (image.size() != ground.size()) { JAGE_CHECK(false); return; }
        std::vector<bool> mask(image.size() / 4);
        std::size_t count = 0, delta = 0;
        for (std::size_t i = 0; i < mask.size(); ++i) {
            for (std::size_t c = i * 4; c < i * 4 + 3; ++c) if (std::abs(image[c] - ground[c]) > 3) mask[i] = true;
            if (mask[i]) ++count;
            if (!last.empty() && mask[i] != last[i]) ++delta;
        }
        if (step == 0) middle = count;
        largest = std::max(largest, count);
        change = std::max(change, delta);
        last = std::move(mask);
    }
    std::printf("    %u switches, %zu pixels at full size, %zu at the switch, at most %zu change in a step\n", switches, largest, middle, change);
    JAGE_CHECK(switches == 1 && largest > 20 && middle <= 2 && change * 2 < largest);
}

JAGE_TEST(render, omitting_the_level_list_keeps_the_picture_and_the_derived_keys) {
    Gpu g;
    if (!g.start("the table without a level list")) return;
    rn::Renderer r(*g.dev);
    sd::Meadow m;
    sd::MeadowOptions o;
    o.project_levels = true;
    o.wind = 0;
    std::string error;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!m.cells) return;
    auto s = sd::check_settings(128, 72);
    s.shadows = false;
    sd::look_over(m, 64, 30, 3, 64, 70);
    m.cells->set_stage(vg::StageMode::Cpu);
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(r.render_to_image(m.stage.world, s, before, error));
    const auto camera = m.cells->camera_lists();
    const auto digest = m.table.digest;
    const auto file = vg::table_to_json(m.table.source);
    JAGE_CHECK(jage::core::json::write(file).find("own_levels") == std::string::npos);
    vg::VegetationTable read;
    JAGE_CHECK(vg::table_from_json(file, read, error) && replace_field(r, m, o, read, error));
    if (!m.cells) return;
    m.cells->set_stage(vg::StageMode::Cpu);
    JAGE_CHECK(r.render_to_image(m.stage.world, s, after, error));
    JAGE_CHECK(digest == m.table.digest && !camera.instances.empty() && camera.instances == m.cells->camera_lists().instances);
    const auto& caps = g.dev->capabilities();
    const auto backend = caps.backend;
    const auto stem = backend == jage::rhi::Backend::Vulkan && !caps.software ? "legacy-meadow-hardware" : "legacy-meadow";
    const auto path = std::string(JAGE_VEGETATION_REFS) + "/" + stem + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> reference;
    if (backend == jage::rhi::Backend::D3D12) std::printf("    no D3D12 file (no_d3d12 in tools/ci/check_references.py): the two frames are compared with each other alone\n");
    else if (jage::test::load_reference(path, after, reference, rn::owns_reference(backend))) {
        std::printf("    meadow reference %s, %zu bytes\n", path.c_str(), reference.size());
        JAGE_CHECK(after == reference);
    }
    JAGE_CHECK(camera.counts == m.cells->camera_lists().counts && before == after);
}

JAGE_TEST(render, project_plants_draw_two_and_four_levels) {
    Gpu g;
    if (!g.start("plant levels")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.project_levels = true;
    o.min_height = 1.8f;
    o.max_height = 2.0f;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // every key of both classes is a mesh level of its plant
    JAGE_CHECK(m.table.keys == 6 * 2 + 6 * 4);
    for (const vg::KeyBake& k : m.cells->bake().keys) {
        const rn::GpuMesh* mesh = r.meshes().mesh(k.mesh);
        JAGE_CHECK(mesh != nullptr && k.level < mesh->lods.size() && mesh->lods.size() == (k.class_row == 0 ? 2u : 4u));
    }
    // over the border of the two classes' cells, so both draw every level within its switch distance
    sd::look_over(m, 64, 30, 3, 64, 70);
    rn::RenderSettings s = sd::check_settings(96, 54);
    s.shadows = false;
    s.depth_normals_prepass = false;
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        m.cells->set_stage(stage);
        JAGE_CHECK(grow_all(r, m, s));
        vg::StageLists lists;
        JAGE_CHECK(m.cells->read_lists(lists, error));
        std::uint32_t drawn[2] = {0, 0};
        for (std::uint32_t k = 0; k < lists.camera.counts.size() && k < m.cells->bake().keys.size(); ++k) drawn[m.cells->bake().keys[k].class_row] += lists.camera.counts[k] != 0 ? 1u : 0u;
        std::printf("    %s stage: %u of 12 levels of the two-level plants, %u of 24 of the four-level plants drawn, %u commands\n", m.cells->stats().gpu ? "GPU" : "CPU", drawn[0], drawn[1], r.stats().vegetation_commands);
        JAGE_CHECK(drawn[0] == 12 && drawn[1] == 24 && r.stats().vegetation_draws >= 2);
    }
}

// Manual 15, "Levels beside the frames": plants whose levels are still derived stand at their full level over their whole reach, and
// the frame after the levels came draws all of them as in the test above.
JAGE_TEST(render, plants_stand_at_their_full_level_until_their_levels_came) {
    Gpu g;
    if (!g.start("plants before their levels")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.project_levels = true;
    o.min_height = 1.8f;
    o.max_height = 2.0f;
    r.set_levels_beside(true);
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 64, 30, 3, 64, 70);
    rn::RenderSettings s = sd::check_settings(96, 54);
    s.shadows = false;
    s.depth_normals_prepass = false;
    const auto drawn = [&](std::uint64_t& plants) {
        std::vector<std::uint32_t> of_level(4, 0);
        vg::StageLists lists;
        JAGE_CHECK(grow_all(r, m, s) && m.cells->read_lists(lists, error));
        plants = lists.camera.instances.size();
        for (std::uint32_t k = 0; k < lists.camera.counts.size() && k < m.cells->bake().keys.size(); ++k) of_level[m.cells->bake().keys[k].level] += lists.camera.counts[k] != 0 ? 1u : 0u;
        return of_level;
    };
    std::uint64_t before = 0, after = 0;
    const std::vector<std::uint32_t> one = drawn(before);
    std::vector<rn::Renderer::WantedLevels> wanted = r.take_wanted_levels();
    JAGE_CHECK(wanted.size() == 2 && r.levels_left() == 2);
    for (const rn::Renderer::WantedLevels& w : wanted) {
        JAGE_CHECK(r.meshes().find(w.key) == w.parts[0] && r.meshes().add_levels(w.parts[0], rn::MeshStore::prepare(sd::card_levels(w.levels), 1)));
        r.end_levels(1);
    }
    const std::vector<std::uint32_t> all = drawn(after);
    std::printf("    keys drawn by level: %u %u %u %u, then %u %u %u %u; %llu plants, then %llu\n", one[0], one[1], one[2], one[3], all[0], all[1], all[2], all[3],
                static_cast<unsigned long long>(before), static_cast<unsigned long long>(after));
    JAGE_CHECK(one == (std::vector<std::uint32_t>{12, 0, 0, 0}) && all == (std::vector<std::uint32_t>{12, 12, 6, 6}) && before == after && before > 0);
}

namespace {
// levels that arrive in another geometry page while the view stands still, for plants of `tallest` metres
void levels_in_another_page(float tallest, bool beyond_reach) {
    Gpu g;
    if (!g.start("the GPU stage's records as levels arrive")) return;
    if (!vg::gpu::capable(g.dev->capabilities())) { std::printf("    the device's compute writes no buffers that draws read: no GPU stage here\n"); return; }
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.project_levels = true;
    o.min_height = 0.9f * tallest;
    o.max_height = tallest;
    r.set_levels_beside(true);
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    sd::look_over(m, 64, 30, 3, 64, 70);
    const rn::RenderSettings s = sd::check_settings(96, 54);
    vg::StageLists before, lists[2];
    m.cells->set_stage(vg::StageMode::Gpu);
    JAGE_CHECK(grow_all(r, m, s) && m.cells->stats().gpu && m.cells->read_lists(before, error));
    // the page of the full levels filled by ever smaller cards, so what comes next lies in another
    const std::vector<rn::Renderer::WantedLevels> wanted = r.take_wanted_levels();
    JAGE_CHECK(wanted.size() == 2);
    if (wanted.size() != 2) return;
    const auto page_of = [&](std::uint32_t mesh, std::size_t level) { return r.meshes().mesh(mesh)->lods[level].page; };
    const std::uint32_t first = page_of(wanted[0].parts[0], 0);
    std::uint32_t fillers = 0;
    for (const jage::assets::LodLevel& card : sd::card_levels(5).lods) {
        jage::assets::MeshBlob one;
        one.lods.push_back(card);
        while (page_of(r.meshes().add("filler" + std::to_string(fillers++), one), 0) == first && fillers < 4096) {}
    }
    for (const rn::Renderer::WantedLevels& w : wanted) {
        JAGE_CHECK(r.meshes().add_levels(w.parts[0], rn::MeshStore::prepare(sd::card_levels(w.levels), 1)) && page_of(w.parts[0], 1) != first);
        r.end_levels(1);
    }
    for (int k = 0; k < 2; ++k) {
        m.cells->set_stage(k == 0 ? vg::StageMode::Gpu : vg::StageMode::Cpu);
        JAGE_CHECK(grow_all(r, m, s) && m.cells->stats().gpu == (k == 0) && m.cells->read_lists(lists[k], error));
    }
    std::printf("    %u fillers, %zu draw words with the full levels, %zu with all on the GPU stage and %zu on the CPU stage\n", fillers, before.draw_words.size(), lists[0].draw_words.size(), lists[1].draw_words.size());
    JAGE_CHECK(lists[0].draw_words.size() > before.draw_words.size() && lists[0].draw_words == lists[1].draw_words && lists[0].camera.counts == lists[1].camera.counts && !lists[0].camera.instances.empty());
    JAGE_CHECK((lists[0].camera.counts == before.camera.counts) == beyond_reach);
}
}  // namespace

JAGE_TEST(cullgpu, a_view_holds_the_draws_of_levels_that_arrive_in_another_page) { levels_in_another_page(2, false); }

// every level switch lies past the plants' reach, so the levels change the plan and nothing else of the frame
JAGE_TEST(cullgpu, a_view_that_stands_still_draws_the_plan_of_levels_it_shows_nowhere) { levels_in_another_page(60, true); }

// vegetation.density thins the cells by rank past 24 m on both stages; tier low (the low and deck profiles, the mobile family) draws them in its forms
JAGE_TEST(render, the_lever_halves_the_cells_and_low_draws_its_forms) {
    Gpu g;
    if (!g.start("the density lever and tier low")) return;
    rn::Renderer r(*g.dev);
    std::string error;
    sd::Meadow m;
    sd::MeadowOptions o;
    o.cards = true;
    JAGE_CHECK(r.init(error) && sd::build_meadow(r, o, m, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const double ex = 20, ez = 20;
    sd::look_over(m, 20, 20, 3, 100, 100);
    rn::RenderSettings s = sd::check_settings(160, 90);
    s.shadows = false;
    s.depth_normals_prepass = false;
    const jage::scene::WorldGrid& grid = m.tiles.grid();
    const double spacing = grid.cell / 128.0;
    // the camera list's instances within 12 m and past 24 m of the eye
    const auto bands = [&](const vg::StageLists& lists, std::uint64_t& close, std::uint64_t& distant) {
        close = distant = 0;
        for (const vg::Record& rec : lists.camera.instances) {
            const vg::Slot& sl = m.cells->resident().slot(vg::record_slot(rec));
            const double x = grid.origin_x + sl.x * grid.cell + vg::record_x(rec) / 128.0 * spacing - ex, z = grid.origin_z + sl.z * grid.cell + vg::record_z(rec) / 128.0 * spacing - ez;
            const double d = std::sqrt(x * x + z * z);
            close += d < 12.0 ? 1u : 0u;
            distant += d > 24.0 ? 1u : 0u;
        }
    };
    for (const vg::StageMode stage : {vg::StageMode::Cpu, vg::StageMode::Gpu}) {
        if (stage == vg::StageMode::Gpu && !vg::gpu::capable(g.dev->capabilities())) continue;
        m.cells->set_stage(stage);
        std::uint64_t close[2] = {0, 0}, distant[2] = {0, 0};
        for (int k = 0; k < 2; ++k) {
            s.vegetation_density = k == 0 ? 1.0f : 0.5f;
            JAGE_CHECK(grow_all(r, m, s));
            vg::StageLists lists;
            JAGE_CHECK(m.cells->read_lists(lists, error));
            bands(lists, close[k], distant[k]);
        }
        const double ratio = distant[0] != 0 ? static_cast<double>(distant[1]) / static_cast<double>(distant[0]) : 0.0;
        std::printf("    %s stage: within 12 m %llu and %llu, past 24 m %llu and %llu at density 1 and 0.5 (%.3f)\n", m.cells->stats().gpu ? "GPU" : "CPU", static_cast<unsigned long long>(close[0]),
                    static_cast<unsigned long long>(close[1]), static_cast<unsigned long long>(distant[0]), static_cast<unsigned long long>(distant[1]), ratio);
        JAGE_CHECK(m.cells->stats().gpu == (stage == vg::StageMode::Gpu));
        JAGE_CHECK(close[0] > 100 && close[1] == close[0] && distant[0] > 1000 && ratio > 0.42 && ratio < 0.58);
    }
    // tier low: no depth-normals prepass, one sample and so the hard clip, the low forms, render scale 0.75, the tint from the colour map
    m.cells->set_stage(vg::StageMode::Auto);
    rn::RenderSettings low = s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::quality_preset("low"), low, issues);
    low.width = 160;
    low.height = 90;
    JAGE_CHECK(issues.empty() && low.low_forms && !low.depth_normals_prepass && low.msaa == 1 && low.render_scale == 0.75f && low.terrain_sample == rn::TerrainSample::Colour && low.vegetation_cells);
    JAGE_CHECK(grow_all(r, m, low));
    std::vector<std::uint8_t> px;
    const std::vector<bool> mask = plant_mask(r, m, low, px);
    std::size_t plants = 0;
    for (const bool b : mask) plants += b ? 1u : 0u;
    JAGE_CHECK(r.render_to_image(m.stage.world, low, px, error));
    const bool gpu = vg::gpu::capable(g.dev->capabilities());
    std::printf("    tier low: %zu plant pixels of %zu, %u draws, %u commands, prepass %s, %s stage\n", plants, mask.size(), r.stats().vegetation_draws, r.stats().vegetation_commands,
                r.stats().depth_normals ? "on" : "off", m.cells->stats().gpu ? "GPU" : "CPU");
    JAGE_CHECK(plants > mask.size() / 50 && r.stats().vegetation_draws == 2 && r.stats().vegetation_commands >= 2 && !r.stats().depth_normals && m.cells->stats().gpu == gpu);
    // vegetation.cells off: nothing grows, culls or draws
    low.vegetation_cells = false;
    JAGE_CHECK(r.render_to_image(m.stage.world, low, px, error));
    JAGE_CHECK(r.stats().vegetation_draws == 0 && m.cells->stats().blocks == 0 && m.cells->stats().instances == 0);
}
// Bug: a class whose graph's shader did not compile drew its meshes white at other instances' places.
JAGE_TEST(render, a_class_whose_shader_does_not_compile_draws_nothing_and_says_so) {
    Gpu g;
    if (!g.start("a plant class without a shader")) return;
    const jage::test::TempDir root("vegetation-refused-shader", false);
    std::string error;
    { const bool made = painted_project(root, error); if (!made) std::printf("    %s\n", error.c_str()); JAGE_CHECK(made); if (!made) return; }
    const auto at = [&](float x, float z, float above) {
        return jage::schema::Vec3{static_cast<float>(kProjectX + static_cast<double>(x)), jage::scene::synthetic_terrain_height(static_cast<std::int64_t>(x), static_cast<std::int64_t>(z), 1) + above, static_cast<float>(kProjectZ + static_cast<double>(z))};
    };
    struct Heard { std::mutex guard; std::set<std::string> texts; int classes = 0; } heard;
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    const auto pixels = [&](bool broken) {
        rn::Renderer r(*g.dev);
        sd::ProjectScene ps;
        if (!r.init(error) || !sd::open_project(root.path(), "world", {}, ps, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return std::size_t{0}; }
        vg::BakeSources src = sd::meadow_sources(r, sd::MeadowOptions{});
        src.material = [inner = src.material, broken](std::uint64_t id, jage::core::json::Value& json, jage::shadergraph::Graph& graph, std::string& reference, std::string& dir, std::string& why) {
            if (!inner(id, json, graph, reference, dir, why)) return false;
            jage::core::json::Value v;
            jage::core::json::ParseError pe;
            const std::string text = std::string(R"({"format": "jage-shadergraph", "version": 1, "name": "Refused", "kind": "shader", "target": {"material": "unlit", "surface": "opaque", "render_face": "both"},
                "fragment_blocks": ["b_base"], "nodes": [{"id": "b_base", "kind": "Block", "position": [320.0, 0.0], "settings": {"descriptor": "SurfaceDescription.BaseColor"}},
                {"id": "n_own", "kind": "CustomFunction", "position": [0.0, 0.0], "settings": {"function": "Own", "source_type": "string", "body": ")") + (broken ? "Out = missing_name;" : "Out = float3(0.9, 0.1, 0.8);") +
                R"(", "inputs": [], "outputs": [{"id": 0, "name": "Out", "type": "vector3"}]}}], "edges": [{"from": ["n_own", 0], "to": ["b_base", 0]}]})";
            reference = "vegetation/refused.shadergraph.json";
            return jage::core::json::parse(text, v, pe) && graph.from_json(v, why);
        };
        if (!sd::draw_project(r, ps, at(40, 30, 4), at(64, 70, 0), ps.world.table, &src, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return std::size_t{0}; }
        const rn::RenderSettings s = sd::check_settings(160, 90);
        std::vector<std::uint8_t> px;
        for (int f = 0; f < 64 && (f < 2 || ps.cells->stats().waiting_blocks != 0); ++f) JAGE_CHECK(r.render_to_image(ps.stage.world, s, px, error));
        const std::vector<bool> mask = plant_mask(r, ps.stage.world, *ps.cells, s, px);
        return static_cast<std::size_t>(std::count(mask.begin(), mask.end(), true));
    };
    const std::size_t whole = pixels(false);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        if (d.message.find("refused.shadergraph.json") == std::string_view::npos) return;
        Heard& h = *static_cast<Heard*>(to);
        const std::lock_guard<std::mutex> hold(h.guard);
        h.texts.insert(std::string(d.message.substr(0, 160)));
        h.classes += d.severity == jage::core::Severity::Warning && d.message.find("class 0 is not drawn") != std::string_view::npos ? 1 : 0;
    }, &heard);
    const std::size_t refused = pixels(true);
    jage::core::replace_diagnostic_sink(before, user);
    for (const std::string& h : heard.texts) std::printf("    %s\n", h.c_str());
    std::printf("    plants' pixels: %zu with the shader, %zu without\n", whole, refused);
    JAGE_CHECK(whole > 500 && refused == 0 && heard.classes == 1);
}

JAGE_TEST(render, a_project_world_tints_from_its_layer_table_by_surface_and_layer_mean) {
    Gpu g;
    if (!g.start("vegetation project tint")) return;
    const jage::test::TempDir root("vegetation-project-tint", false);
    std::string error;
    { const bool made = painted_project(root, error); if (!made) std::printf("    %s\n", error.c_str()); JAGE_CHECK(made); if (!made) return; }
    const auto ground = [](float x, float z) { return jage::scene::synthetic_terrain_height(static_cast<std::int64_t>(x), static_cast<std::int64_t>(z), 1); };
    const auto at = [&](float x, float z, float above) { return jage::schema::Vec3{static_cast<float>(kProjectX + static_cast<double>(x)), ground(x, z) + above, static_cast<float>(kProjectZ + static_cast<double>(z))}; };
    // each pixel's plant colour under the meadow's unlit tint graph (kNone off the plants): the project's layer material, or the default one
    constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    const auto colours = [&](bool surface, bool project_layers) {
        std::vector<std::uint32_t> out;
        rn::Renderer r(*g.dev);
        sd::ProjectScene ps;
        if (!r.init(error) || !sd::open_project(root.path(), "world", {}, ps, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return out; }
        if (!project_layers) ps.material = jage::terrain::TerrainMaterial{};
        vg::Table table = ps.world.table;
        for (vg::VegetationClass& k : table.source.classes) k.tint = surface ? vg::VegetationTint::Surface : vg::VegetationTint::LayerMean;
        const vg::BakeSources src = sd::meadow_sources(r, sd::MeadowOptions{});
        if (!sd::draw_project(r, ps, at(40, 30, 4), at(64, 70, 0), table, &src, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return out; }
        rn::RenderSettings s = sd::check_settings(160, 90);
        s.shadows = false;
        std::vector<std::uint8_t> px;
        for (int f = 0; f < 64 && (f == 0 || ps.cells->stats().waiting_blocks != 0); ++f) JAGE_CHECK(r.render_to_image(ps.stage.world, s, px, error));
        const std::vector<bool> mask = plant_mask(r, ps.stage.world, *ps.cells, s, px);
        out.assign(mask.size(), kNone);
        for (std::size_t i = 0; i < mask.size(); ++i) if (mask[i]) out[i] = static_cast<std::uint32_t>(px[i * 4]) | static_cast<std::uint32_t>(px[i * 4 + 1]) << 8 | static_cast<std::uint32_t>(px[i * 4 + 2]) << 16;
        return out;
    };
    const auto distinct = [&](const std::vector<std::uint32_t>& v) { std::set<std::uint32_t> d(v.begin(), v.end()); d.erase(kNone); return d; };
    const std::vector<std::uint32_t> fallback_px = colours(true, false), surface_px = colours(true, true), mean_px = colours(false, true);
    const std::set<std::uint32_t> fallback = distinct(fallback_px), surface = distinct(surface_px), mean = distinct(mean_px);
    const auto apart = [](const std::set<std::uint32_t>& a, const std::set<std::uint32_t>& b) { return std::none_of(a.begin(), a.end(), [&](std::uint32_t c) { return b.contains(c); }); };
    // a plant's surface tint against its layer's mean: the checks under its root, not the mean of a whole quad
    std::size_t both = 0, off_mean = 0;
    for (std::size_t i = 0; i < std::min(surface_px.size(), mean_px.size()); ++i) {
        if (surface_px[i] == kNone || mean_px[i] == kNone) continue;
        ++both;
        int d = 0;
        for (int c = 0; c < 3; ++c) d += std::abs(static_cast<int>((surface_px[i] >> (8 * c)) & 0xFFu) - static_cast<int>((mean_px[i] >> (8 * c)) & 0xFFu));
        off_mean += d > 24 ? 1u : 0u;
    }
    for (const std::uint32_t c : fallback) { std::printf("    default material colour %06X\n", c); break; }
    std::printf("    plant colours: %zu surface, %zu layer_mean, %zu under the default material; %zu of %zu plant pixels more than 24 levels off their layer's mean\n", surface.size(), mean.size(), fallback.size(), off_mean, both);
    JAGE_CHECK(!fallback.empty() && !mean.empty() && apart(surface, fallback) && apart(mean, fallback) && surface.size() > 2 * mean.size() && both > 0 && off_mean * 2 > both);
}
