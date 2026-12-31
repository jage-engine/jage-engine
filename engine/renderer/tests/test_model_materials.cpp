// A model's own materials draw through its material: sub-assets (manual 15, "Model materials").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {


// A quad facing +z from x0 to x1, one metre either side of y 0.
a::MeshData quad(const std::string& name, float x0, float x1, int material) {
    a::MeshPrimitive q;
    q.name = name;
    q.positions = {{x0, -1, 0}, {x1, -1, 0}, {x1, 1, 0}, {x0, 1, 0}};
    q.normals.assign(4, a::Vec3{0, 0, 1});
    q.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    q.indices = {0, 1, 2, 0, 2, 3};
    q.material = material;
    q.bounds_min = {x0, -1, 0};
    q.bounds_max = {x1, 1, 0};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

std::vector<std::uint8_t> png(std::uint32_t size, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    a::Image img;
    img.width = img.height = size;
    for (std::uint32_t i = 0; i < size * size; ++i) img.pixels.insert(img.pixels.end(), {r, g, b, 255});
    return a::encode_png(img);
}

// The emission lights each quad in its own colour whatever the light does.
a::MaterialData material(const std::string& name, a::Vec4 base, a::Vec3 emissive) {
    a::MaterialData m;
    m.name = name;
    m.base_color = base;
    m.metallic = 0;
    m.roughness = 1;
    m.emissive = emissive;
    m.double_sided = true;
    return m;
}

std::string sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) if (s.name == name) return s.id.str();
    return {};
}

j::Value json(const std::string& text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}

// The main scene: a camera 5 m out on +z, a light, the `first` entities (name, component, JSON), and an entity per name with its MeshRenderer.
void save_scene(const std::string& dir, const std::vector<std::pair<std::string, std::string>>& renderers, const std::vector<std::array<std::string, 3>>& first = {}, const std::map<std::string, std::string>& transforms = {}) {
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    jage::scene::Entity& camera = doc.create("Camera", jage::scene::LocalId{});
    camera.components["Camera"] = json(R"({"fov": 60.0, "near_plane": 0.1, "far_plane": 100.0, "clear_flags": "SolidColor", "clear_color": [0.0, 0.0, 0.0, 1.0], "main": true, "post_processing": false})");
    camera.components["Transform"] = json(R"({"position": [0.0, 0.0, 5.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    jage::scene::Entity& light = doc.create("Light", jage::scene::LocalId{});
    light.components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.0})");
    light.components["Transform"] = json(R"({"position": [0.0, 3.0, 0.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
    for (const auto& [name, component, value] : first) {
        jage::scene::Entity& e = doc.create(name, jage::scene::LocalId{});
        e.components["Transform"] = json(R"({"position": [0.0, 0.0, -50.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        e.components[component] = json(value);
    }
    for (const auto& [name, renderer] : renderers) {
        jage::scene::Entity& e = doc.create(name, jage::scene::LocalId{});
        const auto at = transforms.find(name);
        e.components["Transform"] = json(at != transforms.end() ? at->second : R"({"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        e.components["MeshRenderer"] = json(renderer);
    }
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
}

// models/pair.glb and the files beside it, scanned; the ids of the sub-assets named.
std::vector<std::string> make_model_project(const std::string& dir, const a::Model& model, const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& beside, const std::vector<std::string>& names) {
    (void)p::remove_directory(dir);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ModelMaterials", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::write_file(p::join(dir, "assets/models/pair.glb"), a::save_glb(model)));
    for (const auto& [name, bytes] : beside) JAGE_CHECK(p::write_file(p::join(dir, "assets/models/" + name), bytes));
    std::vector<std::string> ids;
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    for (const std::string& n : names) ids.push_back(sub_id(db, n));
    JAGE_CHECK(db.save());
    for (const std::string& id : ids) JAGE_CHECK(!id.empty());
    return ids;
}

// "Left" and "Right" in their materials.
void make_project(const std::string& dir, const a::Model& model, const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& beside, const std::string& left, const std::string& right) {
    const std::vector<std::string> ids = make_model_project(dir, model, beside, {"mesh:Left", "material:" + left, "mesh:Right", "material:" + right});
    save_scene(dir, {{"Left", "{\"mesh\": \"" + ids[0] + "\", \"material\": \"" + ids[1] + "\"}"}, {"Right", "{\"mesh\": \"" + ids[2] + "\", \"material\": \"" + ids[3] + "\"}"}});
}

// `jage render` of the main scene at 64 x 36: the pixel in the middle of each quad, and what the binding reported.
struct Frame { a::Image img; std::string out; };
Frame render_frame(const std::string& dir) {
    Frame f;
    const std::string out = p::join(dir, "frame.png");
    const std::string_view args[] = {"render", dir, "main", "--out", out, "--size", "64x36"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    f.out = res.stdout_text + res.stderr_text;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(out, bytes) && a::decode_image(bytes, f.img, error) && f.img.width == 64 && f.img.height == 36);
    if (f.img.pixels.size() != 64u * 36u * 4u) f.img.pixels.assign(64u * 36u * 4u, 0);
    return f;
}

struct Rendered { std::uint8_t left[3] = {}, right[3] = {}; std::string out; };
Rendered render(const std::string& dir) {
    const Frame f = render_frame(dir);
    Rendered r;
    r.out = f.out;
    for (int c = 0; c < 3; ++c) { r.left[c] = f.img.pixels[(18u * 64u + 24u) * 4u + static_cast<unsigned>(c)]; r.right[c] = f.img.pixels[(18u * 64u + 40u) * 4u + static_cast<unsigned>(c)]; }
    std::printf("    left %u %u %u, right %u %u %u\n", r.left[0], r.left[1], r.left[2], r.right[0], r.right[1], r.right[2]);
    return r;
}

// The pixel of a point on the z = 0 plane, seen by the scene's camera 5 m out on +z at 60 degrees: 6.235 pixels to the metre of a 64 x 36 frame.
std::array<unsigned, 3> pixel_at(const Frame& f, double x, double y) {
    const unsigned px = static_cast<unsigned>(32.0 + x * 6.235), py = static_cast<unsigned>(18.0 - y * 6.235);
    const std::size_t i = (static_cast<std::size_t>(py) * 64u + px) * 4u;
    return {f.img.pixels[i], f.img.pixels[i + 1], f.img.pixels[i + 2]};
}

}  // namespace

// One project, one render: model materials on meshes, a mesh a particle bound first, an unlit material's base colour alone.
JAGE_TEST(modelmaterials, a_model_material_draws_in_its_mesh_after_a_particle_and_unlit_keeps_its_base_colour) {
    a::Model model;
    a::MeshData pair = quad("Pair", -2.0f, -0.1f, 0);
    pair.primitives.push_back(quad("Pair", 0.1f, 2.0f, 1).primitives[0]);
    model.meshes = {quad("Left", -2.0f, -0.1f, 0), quad("Right", 0.1f, 2.0f, 1), pair};
    a::MaterialData flat = material("Flat", {0, 1, 0, 1}, {1, 0, 0});
    flat.unlit = true;
    model.materials = {material("Red", {1, 0, 0, 1}, {1, 0, 0}), material("Blue", {0, 0, 1, 1}, {0, 0, 1}), flat};
    const jage::test::TempDir dir_tmp_1("model-materials-scene", false);
    const std::string& dir = dir_tmp_1.path();
    const std::vector<std::string> ids = make_model_project(dir, model, {}, {"mesh:Left", "mesh:Right", "mesh:Pair", "material:Red", "material:Blue", "material:Flat"});
    auto row = [](double y) { return "{\"position\": [0.0, " + std::to_string(y) + ", 0.0], \"rotation\": [0.0, 0.0, 0.0, 1.0], \"scale\": [0.6, 0.6, 0.6]}"; };
    auto mesh = [&](int m, int mat) { return "{\"mesh\": \"" + ids[static_cast<std::size_t>(m)] + "\", \"material\": \"" + ids[static_cast<std::size_t>(mat)] + "\"}"; };
    // top row: Left in Red and Right in Blue; middle: one mesh of two primitives in [Red, Blue] after a mesh particle bound it first; bottom: Left unlit
    save_scene(dir,
               {{"Left", mesh(0, 3)}, {"Right", mesh(1, 4)},
                {"Pair", "{\"mesh\": \"" + ids[2] + "\", \"material\": \"" + ids[3] + "\", \"materials\": [\"" + ids[3] + "\", \"" + ids[4] + "\"]}"},
                {"Flat", mesh(0, 5)}},
               {{"Debris", "ParticleRenderer", "{\"render_mode\": \"Mesh\", \"mesh\": \"" + ids[2] + "\", \"material\": \"" + ids[3] + "\"}"}},
               {{"Left", row(1.8)}, {"Right", row(1.8)}, {"Pair", row(0.0)}, {"Flat", row(-1.8)}});
    {
        // the unlit flag survives the GLB and the import
        a::Database db(dir);
        JAGE_CHECK(db.open());
        a::ModelMaterial mm;
        std::string error;
        JAGE_CHECK(a::load_model_material(db, a::AssetId::parse(sub_id(db, "material:Flat")), mm, error) && mm.material.unlit && mm.model != nullptr);
    }
    if (!jage::test::require_native_backend("model material rendering")) return;
    const Frame f = render_frame(dir);
    JAGE_CHECK(f.out.find("material asset missing") == std::string::npos && f.out.find("mesh asset missing") == std::string::npos && f.out.find("did not load") == std::string::npos);
    const std::array<unsigned, 3> top_left = pixel_at(f, -0.63, 1.8), top_right = pixel_at(f, 0.63, 1.8), mid_left = pixel_at(f, -0.63, 0.0), mid_right = pixel_at(f, 0.63, 0.0), unlit = pixel_at(f, -0.63, -1.8);
    std::printf("    top %u %u %u | %u %u %u, middle %u %u %u | %u %u %u, unlit %u %u %u\n", top_left[0], top_left[1], top_left[2], top_right[0], top_right[1], top_right[2],
                mid_left[0], mid_left[1], mid_left[2], mid_right[0], mid_right[1], mid_right[2], unlit[0], unlit[1], unlit[2]);
    JAGE_CHECK(top_left[0] > 180 && top_left[1] < 90 && top_left[2] < 90);
    JAGE_CHECK(top_right[2] > 180 && top_right[0] < 90 && top_right[1] < 90);
    JAGE_CHECK(mid_left[0] > 180 && mid_left[1] < 90 && mid_left[2] < 90);
    JAGE_CHECK(mid_right[2] > 180 && mid_right[0] < 90 && mid_right[1] < 90);
    JAGE_CHECK(unlit[1] > 180 && unlit[0] < 90 && unlit[2] < 90);
    (void)p::remove_directory(dir);
}

namespace {
// One mesh "Pair": primitive 0 the left quad in Red, primitive 1 the right quad in Blue.
a::Model pair_model() {
    a::Model model;
    a::MeshData pair = quad("Pair", -2.0f, -0.1f, 0);
    pair.primitives.push_back(quad("Pair", 0.1f, 2.0f, 1).primitives[0]);
    model.meshes = {pair};
    model.materials = {material("Red", {1, 0, 0, 1}, {1, 0, 0}), material("Blue", {0, 0, 1, 1}, {0, 0, 1})};
    return model;
}
}  // namespace

// Acceptance: the impostor bake takes each drawn slot's primitive with its material; an empty slot bakes nothing, as it draws nothing.
JAGE_TEST(modelmaterials, an_impostor_bakes_every_submesh_its_renderer_draws) {
    const jage::test::TempDir dir_tmp_2("model-materials-impostor", false);
    const std::string& dir = dir_tmp_2.path();
    const std::vector<std::string> ids = make_model_project(dir, pair_model(), {}, {"mesh:Pair", "material:Red", "material:Blue"});
    if (!jage::test::require_native_backend("model material baking")) return;
    save_scene(dir, {{"Pair", "{\"mesh\": \"" + ids[0] + "\", \"material\": \"" + ids[1] + "\"}"}});
    // the bake's bounds: x of the centre, the radius, the blob's hash
    struct Baked { double x = 0, radius = 0; std::string sha; };
    auto bake = [&](const std::string& list) {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues) && doc.find_name("Pair") != nullptr);
        if (doc.find_name("Pair") == nullptr) return Baked{};
        jage::scene::Entity& pair = *doc.find(doc.find_name("Pair")->id);
        pair.components["MeshRenderer"] = json("{\"mesh\": \"" + ids[0] + "\", \"material\": \"" + ids[1] + "\", \"materials\": [" + list + "]}");
        pair.components["Impostor"] = json(R"({"layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32})");
        JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
        const std::string report = p::join(dir, "impostors.json");
        const std::string_view args[] = {"impostor", "bake", dir, "main", "--report", report};
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
        std::string text;
        j::Value v;
        j::ParseError e;
        const bool read = p::read_text(report, text) && j::parse(text, v, e) && v.type() == j::Type::Array && v.as_array().size() == 1 && v.as_array()[0].find("center") != nullptr;
        JAGE_CHECK(read);
        if (!read) return Baked{};
        const j::Value& f = v.as_array()[0];
        return Baked{f.find("center")->as_array()[0].as_double(), f.find("radius")->as_double(), f.find("sha256")->as_string()};
    };
    // the left quad spans x -2 to -0.1, the right one 0.1 to 2
    const Baked both = bake("\"" + ids[1] + "\", \"" + ids[2] + "\""), first = bake(""), holed = bake("\"" + ids[1] + "\", \"\"");
    std::printf("    centre x and radius: %.3f %.3f with both submeshes, %.3f %.3f with the first, %.3f %.3f with an empty second entry\n", both.x, both.radius, first.x, first.radius, holed.x, holed.radius);
    JAGE_CHECK(std::fabs(both.x) < 0.1 && std::fabs(first.x) > 0.9 && both.radius > first.radius * 1.5);
    JAGE_CHECK(holed.sha == first.sha && !first.sha.empty());
    (void)p::remove_directory(dir);
}

// The maps load from the GLB and from beside it; metallic-roughness and occlusion come out in the Lit material's channels through the cache.
JAGE_TEST(modelmaterials, textured_model_materials_sample_their_own_images) {
    a::Model model;
    model.meshes = {quad("Left", -2.0f, -0.1f, 0), quad("Right", 0.1f, 2.0f, 1)};
    a::MaterialData green = material("Green", {1, 1, 1, 1}, {1, 1, 1});
    green.base_color_texture.image = green.emissive_texture.image = "embedded:0";
    green.metallic_roughness_texture.image = green.occlusion_texture.image = "embedded:1";
    green.metallic = 0.5f;
    green.roughness = 0.5f;
    a::MaterialData yellow = material("Yellow", {1, 1, 1, 1}, {1, 1, 1});
    yellow.base_color_texture.image = yellow.emissive_texture.image = "yellow.png";
    model.materials = {green, yellow};
    model.images = {"embedded:0", "embedded:1", "yellow.png"};
    model.embedded_images = {png(4, 0, 255, 0), png(2, 10, 128, 255)};
    const jage::test::TempDir dir_tmp_3("model-materials-textured", false);
    const std::string& dir = dir_tmp_3.path();
    make_project(dir, model, {{"yellow.png", png(4, 255, 255, 0)}}, "Green", "Yellow");
    {
        // metallic 0.5 times blue 255 in red, 1 - 0.5 times green 128 in alpha; occlusion's red 10 in green; the second load is a cache hit
        a::Database db(dir);
        JAGE_CHECK(db.open());
        a::Image mr, occlusion, again;
        std::string error;
        const std::string mr_ref = a::model_texture_reference("models/pair.glb", a::ModelTextureRole::MetallicRoughness, a::metallic_roughness_source(green));
        JAGE_CHECK(a::load_model_texture(db, mr_ref, mr, error) && mr.width == 2 && !mr.srgb);
        JAGE_CHECK(mr.pixels.size() == 16 && mr.pixels[0] == 128 && mr.pixels[1] == 128 && mr.pixels[2] == 128 && mr.pixels[3] == 191);
        JAGE_CHECK(a::load_model_texture(db, a::model_texture_reference("models/pair.glb", a::ModelTextureRole::Occlusion, "embedded:1"), occlusion, error) && occlusion.pixels.size() == 16 && occlusion.pixels[1] == 10);
        const std::uint64_t hits = db.derivations().hits();
        JAGE_CHECK(a::load_model_texture(db, mr_ref, again, error) && again.pixels == mr.pixels && db.derivations().hits() == hits + 1);
        JAGE_CHECK(!a::load_model_texture(db, a::model_texture_reference("models/pair.glb", a::ModelTextureRole::Color, "missing.png"), again, error) && error == "image models/missing.png of models/pair.glb did not load");
    }
    if (!jage::test::require_native_backend("model material rendering")) return;
    const Rendered r = render(dir);
    JAGE_CHECK(r.out.find("material asset missing") == std::string::npos && r.out.find("did not load") == std::string::npos);
    JAGE_CHECK(r.left[1] > 180 && r.left[0] < 90 && r.left[2] < 90);
    JAGE_CHECK(r.right[0] > 180 && r.right[1] > 180 && r.right[2] < 90);
    (void)p::remove_directory(dir);
}

// Bug: an FBX ReflectionFactor map was read as glTF-packed; a grayscale one gives metallic from its gray and smoothness from the factor.
JAGE_TEST(modelmaterials, a_grayscale_metallic_map_keeps_its_gray_as_metallic_and_the_roughness_factor) {
    a::Model model;
    model.meshes = {quad("Left", -2.0f, -0.1f, 0), quad("Right", 0.1f, 2.0f, 1)};
    a::MaterialData gray = material("Gray", {1, 1, 1, 1}, {0, 0, 0});
    gray.metallic_roughness_texture.image = "embedded:0";
    gray.roughness = 0.5f;
    gray.metallic_map_gray = true;
    a::MaterialData packed = gray;
    packed.name = "Packed";
    packed.metallic = 1;
    packed.metallic_map_gray = false;
    model.materials = {gray, packed};
    model.images = {"embedded:0"};
    model.embedded_images = {png(2, 200, 200, 200)};
    const jage::test::TempDir dir_tmp_4("model-materials-gray", false);
    const std::string& dir = dir_tmp_4.path();
    make_project(dir, model, {}, "Gray", "Packed");
    a::Database db(dir);
    JAGE_CHECK(db.open());
    a::Image g, pk;
    std::string error;
    JAGE_CHECK(a::load_model_texture(db, a::model_texture_reference("models/pair.glb", a::ModelTextureRole::MetallicRoughness, a::metallic_roughness_source(gray)), g, error));
    JAGE_CHECK(g.pixels.size() == 16 && g.pixels[0] == 200 && g.pixels[3] == 127);
    // the same image packed: metallic from blue, smoothness from green, another derivation
    JAGE_CHECK(a::load_model_texture(db, a::model_texture_reference("models/pair.glb", a::ModelTextureRole::MetallicRoughness, a::metallic_roughness_source(packed)), pk, error));
    JAGE_CHECK(pk.pixels.size() == 16 && pk.pixels[0] == 200 && pk.pixels[3] == 155 && db.derivations().misses() >= 2);
    (void)p::remove_directory(dir);
}

// Bug: what Lit approximates (a map on UV set 1) failed the binding; it binds and is named once as approximated.
JAGE_TEST(modelmaterials, an_approximated_model_material_binds_and_is_named) {
    a::Model model;
    model.meshes = {quad("Left", -2.0f, -0.1f, 0), quad("Right", 0.1f, 2.0f, 1)};
    a::MaterialData red = material("Red", {1, 0, 0, 1}, {1, 0, 0});
    red.normal_texture.image = "embedded:0";
    red.normal_texture.texcoord = 1;
    model.materials = {red, material("Blue", {0, 0, 1, 1}, {0, 0, 1})};
    model.images = {"embedded:0"};
    model.embedded_images = {png(2, 128, 128, 255)};
    const jage::test::TempDir dir_tmp_5("model-materials-approximated", false);
    const std::string& dir = dir_tmp_5.path();
    make_project(dir, model, {}, "Red", "Blue");
    if (!jage::test::require_native_backend("model material rendering")) return;
    const Rendered r = render(dir);
    JAGE_CHECK(r.out.find("material models/pair.glb Red approximated: normal map reads UV set 1, Lit samples UV set 0") != std::string::npos);
    JAGE_CHECK(r.out.find("(models/pair.glb Red)") == std::string::npos && r.left[0] > 180 && r.right[2] > 180);
    (void)p::remove_directory(dir);
}

// A MagicaVoxel model draws in its palette colours through the lit material its import carries: the vertex colours tint the albedo (manual 10, "Voxel models").
JAGE_TEST(modelmaterials, a_vox_model_draws_in_its_palette_colours_through_the_lit_material) {
    const jage::test::TempDir dir_tmp_6("vox-materials-scene", false);
    const std::string& dir = dir_tmp_6.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "VoxMaterials", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(JAGE_ASSET_FIXTURES, "vox/plate.vox"), bytes) && p::write_file(p::join(dir, "assets/models/plate.vox"), bytes));
    const std::string settings = "{\"voxel_size\": 0.5}";
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/vox.settings.json"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(settings.data()), settings.size())));
    std::string mesh_id, material_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        mesh_id = sub_id(db, "mesh:plate");
        material_id = sub_id(db, "material:vox");
        JAGE_CHECK(db.save() && !mesh_id.empty() && !material_id.empty());
        a::ModelMaterial mm;
        JAGE_CHECK(a::load_model_material(db, a::AssetId::parse(material_id), mm, error) && mm.material.vertex_colors);
    }
    // turned a quarter about x, the plate's top faces the camera
    save_scene(dir, {{"Plate", "{\"mesh\": \"" + mesh_id + "\", \"material\": \"" + material_id + "\"}"}}, {},
               {{"Plate", R"({"position": [0.0, 0.0, 0.0], "rotation": [0.70710678, 0.0, 0.0, 0.70710678], "scale": [1.0, 1.0, 1.0]})"}});
    if (!jage::test::require_native_backend("model material rendering")) return;
    const Frame f = render_frame(dir);
    JAGE_CHECK(f.out.find("material asset missing") == std::string::npos && f.out.find("mesh asset missing") == std::string::npos && f.out.find("did not load") == std::string::npos);
    const std::array<unsigned, 3> red = pixel_at(f, -0.6, 0.0), green = pixel_at(f, 0.6, 0.0);
    std::printf("    plate left %u %u %u, right %u %u %u\n", red[0], red[1], red[2], green[0], green[1], green[2]);
    JAGE_CHECK(red[0] > 2 * red[1] && red[0] > 2 * red[2] && red[0] > 60);
    JAGE_CHECK(green[1] > 2 * green[0] && green[1] > 2 * green[2] && green[1] > 60);
    (void)p::remove_directory(dir);
}

namespace {
// A project of one quad mesh and material files beside it, their ids by name.
struct QuadProject { std::optional<jage::test::TempDir> dir_owner; std::string dir, mesh; std::map<std::string, std::string> materials; };
QuadProject make_quad_project(const std::string& tag, const std::vector<std::pair<std::string, std::string>>& materials) {
    QuadProject qp;
    qp.dir_owner.emplace(tag, false);
    qp.dir = qp.dir_owner->path();
    a::Model model;
    model.meshes = {quad("Quad", -1.0f, 1.0f, 0)};
    model.materials = {material("Plain", {1, 1, 1, 1}, {0, 0, 0})};
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> beside;
    for (const auto& [name, json_text] : materials) beside.emplace_back(name + ".material.json", std::vector<std::uint8_t>(json_text.begin(), json_text.end()));
    qp.mesh = make_model_project(qp.dir, model, beside, {"mesh:Quad"}).front();
    a::Database db(qp.dir);
    JAGE_CHECK(db.open());
    for (const auto& [name, json_text] : materials) {
        const auto rec = db.find_path("models/" + name + ".material.json");
        JAGE_CHECK(rec != nullptr);
        if (rec != nullptr) qp.materials[name] = rec->id.str();
    }
    return qp;
}
std::string transform(const char* position, const char* rotation, const char* scale) { return std::string("{\"position\": ") + position + ", \"rotation\": " + rotation + ", \"scale\": " + scale + "}"; }
std::string mesh_renderer(const QuadProject& qp, const std::string& material) { return "{\"mesh\": \"" + qp.mesh + "\", \"material\": \"" + qp.materials.at(material) + "\"}"; }
// `jage render` of the main scene at 128 x 72
a::Image render_main(const std::string& dir, std::string& out) {
    a::Image img;
    const std::string png = p::join(dir, "frame.png");
    const std::string_view args[] = {"render", dir, "main", "--out", png, "--size", "128x72"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    out = res.stdout_text + res.stderr_text;
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(p::read_file(png, bytes) && a::decode_image(bytes, img, error) && img.width == 128 && img.height == 72);
    if (img.pixels.size() != 128u * 72u * 4u) img.pixels.assign(128u * 72u * 4u, 0);
    return img;
}
const std::uint8_t* at(const a::Image& img, int x, int y) { return &img.pixels[(static_cast<std::size_t>(y) * 128u + static_cast<std::size_t>(x)) * 4u]; }
double linear(std::uint8_t c) { const double v = c / 255.0; return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
}  // namespace

namespace {
// `user_cache`: the server's user cache folder, which outside a source tree no call may read; empty keeps this process's
std::string render_over_mcp(const std::string& folder, const std::string& args, int expected_exit, const std::string& user_cache) {
    p::Process server;
    std::vector<std::pair<std::string, std::string>> environment;
    if (!user_cache.empty()) environment = {{"JAGE_USER_CACHE_DIR", user_cache}};
    const std::string_view command[] = {"mcp", "--allow", folder};
    JAGE_CHECK(server.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, command, folder, false, environment));
    JAGE_CHECK(server.write(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})" "\n"));
    std::string request = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"cli.render","arguments":{"args":)";
    j::append_string(request, args);
    JAGE_CHECK(server.write(request + "}}}\n"));
    server.close_stdin();
    std::string buffer, output;
    bool replied = false;
    while (server.read_until(buffer, "\n", 120000)) {
        const auto end = buffer.find('\n');
        j::Value response;
        j::ParseError error;
        const bool parsed = j::parse(buffer.substr(0, end), response, error);
        buffer.erase(0, end + 1);
        if (!parsed || !response.find("id") || response.find("id")->as_int() != 2) continue;
        const auto* result = response.find("result");
        const auto* failed = result ? result->find("isError") : nullptr;
        JAGE_CHECK(failed && failed->type() == j::Type::Bool && failed->as_bool() == (expected_exit != 0));
        const auto* content = result ? result->find("content") : nullptr;
        const auto* text = content && content->type() == j::Type::Array && !content->as_array().empty() ? content->as_array().front().find("text") : nullptr;
        if (!text) break;
        const j::Value reply = json(text->as_string());
        JAGE_CHECK(reply.find("exit_code") && reply.find("exit_code")->as_int() == expected_exit);
        if (const auto* value = reply.find("output")) output = value->as_string();
        replied = true;
        break;
    }
    JAGE_CHECK(replied);
    JAGE_CHECK(server.wait(30000) == 0);
    return output;
}

void check_graph_capture(bool missing_texture, bool missing_mesh, bool preview = false) {
    if (!jage::test::require_native_backend("project capture")) return;
    namespace sg = jage::shadergraph;
    const auto qp = make_quad_project("jage-graph-capture", {{"paint",
        R"({"shader":"ShaderGraph","graph":"paint.shadergraph.json","textures":{"_Paint":"paint.png"},"properties":{}})"}});
    sg::Graph graph = sg::new_graph("Paint", sg::TargetMaterial::Unlit);
    std::string property, node, sample, error;
    JAGE_CHECK(sg::set_target(graph, "render_face", j::Value("both"), error));
    JAGE_CHECK(sg::add_property(graph, "texture2d", "Paint", "_Paint", property, error));
    JAGE_CHECK(sg::add_node(graph, "Property", 0, 0, j::Value(j::Object{{"property", property}}), node, error));
    JAGE_CHECK(sg::add_node(graph, "SampleTexture2D", 0, 0, j::Value(j::Object{}), sample, error));
    JAGE_CHECK(sg::connect(graph, node, 0, sample, 1, error));
    JAGE_CHECK(sg::connect(graph, sample, 0, graph.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::save_graph(p::join(qp.dir, "assets/paint.shadergraph.json"), graph, error));
    if (!missing_texture) JAGE_CHECK(p::write_file(p::join(qp.dir, "assets/paint.png"), png(8, 0, 255, 0)));
    a::Database db(qp.dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    std::vector<std::pair<std::string, std::string>> objects = {{"Panel", mesh_renderer(qp, "paint")}};
    if (missing_mesh) objects.emplace_back("Auxiliary", R"({"mesh":"0123456789abcdef"})");
    save_scene(qp.dir, objects);

    const int code = !preview && (missing_texture || missing_mesh) ? 1 : 0;
    const auto check = [&](const std::string& path, const std::string& output) {
        if (missing_texture) JAGE_CHECK(output.contains("paint.png") && output.contains("models/paint.material.json") && output.contains("_Paint"));
        if (missing_mesh) JAGE_CHECK(output.contains("0123456789abcdef") && output.contains("Auxiliary") && output.contains("MeshRenderer.mesh"));
        if (preview) JAGE_CHECK(output.contains("preview"));
        if (code != 0) { JAGE_CHECK(!p::exists(path)); return; }
        std::vector<std::uint8_t> bytes;
        a::Image image;
        JAGE_CHECK(p::read_file(path, bytes) && a::decode_image(bytes, image, error) && image.width == 64 && image.height == 36);
        if (!preview && image.pixels.size() == 64u * 36u * 4u) {
            const auto* pixel = image.pixels.data() + (18 * 64 + 32) * 4;
            JAGE_CHECK(pixel[1] > 180 && pixel[0] < 20 && pixel[2] < 20);
        }
    };
    const std::string cli = p::join(qp.dir, "cli.png"), mcp = p::join(qp.dir, "mcp.png");
    std::vector<std::string_view> args = {"render", qp.dir, "main", "--size", "64x36", "--out", cli};
    if (preview) args.push_back("--preview");
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result, code));
    check(cli, result.stdout_text);
    const jage::test::TempDir user("graph-capture-user");
    check(mcp, render_over_mcp(qp.dir, "\"" + qp.dir + "\" main --size 64x36 --out \"" + mcp + "\"" + (preview ? " --preview" : ""), code, missing_texture || missing_mesh ? std::string() : user.child("cache")));
}
}  // namespace

JAGE_TEST(cli, capture_refuses_a_missing_graph_texture) { check_graph_capture(true, false); }
JAGE_TEST(cli, capture_refuses_a_missing_mesh) { check_graph_capture(false, true); }
JAGE_TEST(cli, capture_reports_both_missing_inputs) { check_graph_capture(true, true); }
JAGE_TEST(cli, preview_names_missing_inputs_and_draws) { check_graph_capture(true, true, true); }
JAGE_TEST(cli, capture_draws_a_complete_graph_project) { check_graph_capture(false, false); }

// _AlphaGradient: a transparent quad shows the background through alpha lerp(_AlphaAtV0, _AlphaAtV1, v) * scale, on v of uv 0 whatever the map's tiling
JAGE_TEST(lit, an_alpha_gradient_runs_between_its_endpoints_on_untiled_v_and_shows_the_background) {
    const std::string ring = R"({"format": "jage-material", "version": 2, "name": "ring", "shader": "Unlit", "properties": {"_Surface": "transparent", "_Blend": "alpha", "_BaseColor": [0.0, 0.0, 1.0, 1.0], "_AlphaGradient": true, "_AlphaAtV0": 0.1, "_AlphaAtV1": 0.9, "_AlphaGradientScale": 1.0)";
    const QuadProject qp = make_quad_project("lit-alpha-gradient",
        {{"back", R"({"format": "jage-material", "version": 2, "name": "back", "shader": "Unlit", "properties": {"_BaseColor": [1.0, 0.0, 0.0, 1.0]}})"}, {"ring", ring + "}}"}, {"tiled", ring + R"(, "_BaseMap_ST": [1.0, 2.0, 0.0, 0.5]}})"}});
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(qp.dir, "scenes/main"), issues));
    auto add = [&](const char* name, const std::vector<std::array<std::string, 2>>& components) { jage::scene::Entity& e = doc.create(name, jage::scene::LocalId{}); for (const auto& [c, v] : components) e.components[c] = json(v); };
    const char* const identity = "[0.0, 0.0, 0.0, 1.0]";
    // an orthographic camera 1.5 m high at half height: 24 pixels to the metre, the quads 1 m square
    add("Camera", {{"Camera", R"({"orthographic": true, "ortho_size": 1.5, "near_plane": 0.1, "far_plane": 20.0, "clear_flags": "SolidColor", "clear_color": [0.0, 0.0, 0.0, 1.0], "main": true, "post_processing": false})"}, {"Transform", transform("[0.0, 0.0, 5.0]", identity, "[1.0, 1.0, 1.0]")}});
    add("Back", {{"MeshRenderer", mesh_renderer(qp, "back")}, {"Transform", transform("[0.0, 0.0, -1.0]", identity, "[4.0, 2.0, 1.0]")}});
    add("Ring", {{"MeshRenderer", mesh_renderer(qp, "ring")}, {"Transform", transform("[-0.7, 0.0, 0.0]", identity, "[0.5, 0.5, 1.0]")}});
    add("Tiled", {{"MeshRenderer", mesh_renderer(qp, "tiled")}, {"Transform", transform("[0.7, 0.0, 0.0]", identity, "[0.5, 0.5, 1.0]")}});
    JAGE_CHECK(doc.save(p::join(qp.dir, "scenes/main"), issues));
    if (!jage::test::require_native_backend("model material rendering")) return;
    std::string out;
    const a::Image img = render_main(qp.dir, out);
    JAGE_CHECK(out.find("material asset missing") == std::string::npos && out.find("mesh asset missing") == std::string::npos && out.find("did not load") == std::string::npos);
    // the background beside the quads stays red; in a quad the alpha is the blue share of the blend, red the rest
    const std::uint8_t* bg = at(img, 64, 10);
    JAGE_CHECK(bg[0] > 200 && bg[2] < 30);
    double previous = -1;
    for (const int y : {26, 31, 36, 41, 46}) {
        const double v = (y + 0.5 - 24.0) / 24.0, want = 0.1 + 0.8 * v;
        const std::uint8_t *u = at(img, 47, y), *t = at(img, 81, y);
        const double alpha = linear(u[2]), rest = linear(u[0]);
        std::printf("    row %d (v %.2f): alpha %.3f, red %.3f, wanted %.3f; tiled %u %u %u against %u %u %u\n", y, v, alpha, rest, want, t[0], t[1], t[2], u[0], u[1], u[2]);
        JAGE_CHECK(std::fabs(alpha - want) < 0.06 && std::fabs(alpha + rest - 1.0) < 0.06 && alpha > previous);
        // the tiled map leaves the gradient on v of uv 0: each row matches the untiled quad's
        JAGE_CHECK(std::abs(u[0] - t[0]) <= 3 && std::abs(u[2] - t[2]) <= 3);
        previous = alpha;
    }
    (void)p::remove_directory(qp.dir);
}

// An Unlit surface has no shadow caster: a transparent Unlit quad over a lit floor leaves the floor lit, an opaque Lit quad of the same size shadows it
JAGE_TEST(lit, a_transparent_unlit_quad_casts_no_shadow_where_an_opaque_lit_quad_does) {
    const QuadProject qp = make_quad_project("lit-unlit-no-shadow",
        {{"floor", R"({"format": "jage-material", "version": 2, "name": "floor", "shader": "Lit", "properties": {"_BaseColor": [0.8, 0.8, 0.8, 1.0]}})"},
         {"ring", R"({"format": "jage-material", "version": 2, "name": "ring", "shader": "Unlit", "properties": {"_Surface": "transparent", "_Blend": "alpha", "_BaseColor": [0.0, 0.0, 1.0, 0.5]}})"},
         {"slab", R"({"format": "jage-material", "version": 2, "name": "slab", "shader": "Lit", "properties": {"_BaseColor": [0.2, 0.8, 0.2, 1.0]}})"}});
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(qp.dir, "scenes/main"), issues));
    auto add = [&](const char* name, const std::vector<std::array<std::string, 2>>& components) { jage::scene::Entity& e = doc.create(name, jage::scene::LocalId{}); for (const auto& [c, v] : components) e.components[c] = json(v); };
    // faces up: a quarter turn about -x; seen from above, the image's top is -z
    const char* const up = "[-0.70710678, 0.0, 0.0, 0.70710678]";
    add("Camera", {{"Camera", R"({"orthographic": true, "ortho_size": 4.0, "near_plane": 0.1, "far_plane": 20.0, "clear_flags": "SolidColor", "clear_color": [0.0, 0.0, 0.0, 1.0], "main": true, "post_processing": false})"}, {"Transform", transform("[0.0, 8.0, 0.0]", up, "[1.0, 1.0, 1.0]")}});
    // the sun 60 degrees high, shining towards +x: an object 1 m up shadows the floor 0.577 m towards +x
    add("Sun", {{"Light", R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.0, "shadows": true})"}, {"Transform", transform("[0.0, 5.0, 0.0]", "[-0.35355339, -0.61237244, -0.35355339, 0.61237244]", "[1.0, 1.0, 1.0]")}});
    add("Floor", {{"MeshRenderer", mesh_renderer(qp, "floor")}, {"Transform", transform("[0.0, 0.0, 0.0]", up, "[8.0, 4.0, 1.0]")}});
    add("Ring", {{"MeshRenderer", mesh_renderer(qp, "ring")}, {"Transform", transform("[-3.0, 1.0, 0.0]", up, "[1.0, 1.0, 1.0]")}});
    add("Slab", {{"MeshRenderer", mesh_renderer(qp, "slab")}, {"Transform", transform("[3.0, 1.0, 0.0]", up, "[1.0, 1.0, 1.0]")}});
    JAGE_CHECK(doc.save(p::join(qp.dir, "scenes/main"), issues));
    if (!jage::test::require_native_backend("model material rendering")) return;
    std::string out;
    const a::Image img = render_main(qp.dir, out);
    JAGE_CHECK(out.find("material asset missing") == std::string::npos && out.find("mesh asset missing") == std::string::npos && out.find("did not load") == std::string::npos);
    // 9 pixels to the metre; the floor 0.3 m inside where each quad's shadow falls, and 2.5 m to either side of it
    auto floor_at = [&](double x, double z) { const std::uint8_t* c = at(img, static_cast<int>(64.0 + x * 9.0), static_cast<int>(36.0 + z * 9.0)); return c[0] + c[1] + c[2]; };
    const int ring_under = floor_at(-1.7, 0), ring_beside = std::min(floor_at(-1.7, 2.5), floor_at(-1.7, -2.5)), slab_under = floor_at(4.3, 0), slab_beside = std::min(floor_at(4.3, 2.5), floor_at(4.3, -2.5));
    std::printf("    floor under the ring's place %d, beside it at least %d; under the slab's shadow %d, beside it at least %d\n", ring_under, ring_beside, slab_under, slab_beside);
    JAGE_CHECK(ring_under + 6 >= ring_beside);
    JAGE_CHECK(slab_beside - slab_under > 60);
    (void)p::remove_directory(qp.dir);
}
