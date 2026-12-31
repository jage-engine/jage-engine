#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace js = jage::core::json;

namespace {
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
const a::NodeData* node(const a::Model& m, std::string_view name) { for (const a::NodeData& n : m.nodes) if (n.name == name) return &n; return nullptr; }
const a::MeshData* mesh(const a::Model& m, std::string_view name) { for (const a::MeshData& n : m.meshes) if (n.name == name) return &n; return nullptr; }
bool near(float x, float y, float eps = 1e-4f) { return std::fabs(x - y) <= eps; }
bool load_fixture(const char* name, a::Model& m, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!p::read_file(p::join(fixtures(), std::string("model/") + name), bytes)) { error = std::string("cannot read ") + name; return false; }
    return a::load_gltf(bytes, p::join(fixtures(), "model"), m, error);
}
// Sets a source's stamp and returns it as a stat and a listing both read it back, -1 when they differ or fail.
std::int64_t force_stamp(const std::string& file, std::int64_t ns) {
    if (!p::set_modified_time(file, ns)) return -1;
    p::FileInfo st;
    std::vector<p::FileInfo> listed;
    if (!p::stat(file, st) || !p::list_directory(std::string(p::parent_path(file)), listed)) return -1;
    for (const p::FileInfo& f : listed) if (f.name == p::file_name(file)) return f.modified_ns == st.modified_ns && f.size == st.size ? st.modified_ns : -1;
    return -1;
}
// One hour ahead of the wall clock, whole seconds: a stamp that cannot settle, whatever the load.
std::int64_t stamp_ahead() { return (jage::platform::wall_ns() / 1'000'000'000 + 3600) * 1'000'000'000; }
bool load_fbx_text(const std::string& text, a::Model& m, std::string& error) {
    return a::load_fbx(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), m, error);
}
bool check_scene(const a::Model& m, const char* image = "crate_albedo.png") {
    bool ok = true;
    ok &= m.meshes.size() == 3 && m.materials.size() == 1 && m.nodes.size() == 6 && m.skins.size() == 1 && m.clips.size() == 1 && m.images.size() == 1;
    const a::MeshData* cube = mesh(m, "Cube");
    ok &= cube != nullptr && cube->primitives.size() == 1 && cube->primitives[0].positions.size() == 24 && cube->primitives[0].indices.size() == 36 && cube->primitives[0].material == 0;
    ok &= cube != nullptr && cube->primitives[0].tangents.size() == 24 && cube->primitives[0].normals.size() == 24 && cube->primitives[0].uv0.size() == 24;
    const a::MeshData* plane = mesh(m, "Plane");
    ok &= plane != nullptr && plane->primitives[0].joints.size() == 16 && plane->primitives[0].weights.size() == 16;
    const a::NodeData *ball = node(m, "Ball"), *crate = node(m, "Crate"), *tip = node(m, "Tip"), *root = node(m, "Root"), *flag = node(m, "Flag");
    ok &= ball != nullptr && crate != nullptr && ball->parent >= 0 && m.nodes[static_cast<std::size_t>(ball->parent)].name == "Crate";
    ok &= tip != nullptr && root != nullptr && tip->parent >= 0 && m.nodes[static_cast<std::size_t>(tip->parent)].name == "Root";
    ok &= flag != nullptr && flag->skin == 0 && m.skins[0].joints.size() == 2 && m.skins[0].inverse_bind.size() == 2;
    ok &= m.materials[0].name == "CrateMaterial" && m.materials[0].base_color_texture.image == image && std::fabs(m.materials[0].roughness - 0.6f) < 0.01f && std::fabs(m.materials[0].metallic - 0.1f) < 0.01f;
    const a::ClipData& clip = m.clips[0];
    ok &= clip.name == "Wave" && clip.duration > 0.9f && clip.duration < 1.1f;
    bool rotation_linear = false;
    for (const a::AnimationChannel& c : clip.channels) if (c.path == a::AnimationChannel::Path::Rotation && c.interpolation == a::AnimationChannel::Interpolation::Linear && c.node >= 0 && m.nodes[static_cast<std::size_t>(c.node)].name == "Tip" && c.values.size() == c.times.size() * 4) rotation_linear = true;
    ok &= rotation_linear;
    return ok;
}
}  // namespace

JAGE_TEST(gltf, separate_and_glb_files_load_the_same_scene_and_round_trip) {
    std::vector<std::uint8_t> bytes;
    a::Model m;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.gltf"), bytes));
    const bool loaded = a::load_gltf(bytes, p::join(fixtures(), "model"), m, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    if (!check_scene(m)) std::printf("    scene.gltf: %zu meshes %zu materials %zu nodes %zu skins %zu clips\n", m.meshes.size(), m.materials.size(), m.nodes.size(), m.skins.size(), m.clips.size());
    JAGE_CHECK(check_scene(m));
    a::Model glb;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.glb"), bytes) && a::load_gltf(bytes, p::join(fixtures(), "model"), glb, error));
    JAGE_CHECK(check_scene(glb, "embedded:0"));  // the GLB carries its image in the binary chunk
    JAGE_CHECK(glb.embedded_images.size() == 1 && glb.embedded_images[0].size() > 8 && glb.embedded_images[0][1] == 'P');
    JAGE_CHECK(glb.meshes[1].primitives[0].positions.size() == m.meshes[1].primitives[0].positions.size());
    // the intermediate round-trips every stream
    const std::vector<std::uint8_t> ser = a::serialize_model(m);
    a::Model back;
    JAGE_CHECK(a::deserialize_model(ser, back));
    JAGE_CHECK(check_scene(back));
    JAGE_CHECK(back.meshes[1].primitives[0].indices == m.meshes[1].primitives[0].indices && back.clips[0].channels.size() == m.clips[0].channels.size() && back.clips[0].channels[1].values.size() == m.clips[0].channels[1].values.size());
    JAGE_CHECK(a::serialize_model(back) == ser);
    // a data-URI glTF without tangents or normals gets both generated
    const std::string tri = "{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"byteLength\":60,\"uri\":\"data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/\"}],\"bufferViews\":[{\"buffer\":0,\"byteLength\":36},{\"buffer\":0,\"byteOffset\":36,\"byteLength\":24}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\"},{\"bufferView\":1,\"componentType\":5126,\"count\":3,\"type\":\"VEC2\"}],\"meshes\":[{\"name\":\"Tri\",\"primitives\":[{\"attributes\":{\"POSITION\":0,\"TEXCOORD_0\":1}}]}],\"nodes\":[{\"mesh\":0}],\"scenes\":[{\"nodes\":[0]}]}";
    a::Model t;
    JAGE_CHECK(a::load_gltf(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(tri.data()), tri.size()), "", t, error));
    JAGE_CHECK(t.meshes.size() == 1 && t.meshes[0].primitives[0].positions.size() == 3 && t.meshes[0].primitives[0].normals.size() == 3 && t.meshes[0].primitives[0].tangents.size() == 3 && t.meshes[0].primitives[0].indices.size() == 3);
    JAGE_CHECK(std::fabs(t.meshes[0].primitives[0].normals[0].z - 1.0f) < 1e-5f);
    // broken input is refused with a reason
    JAGE_CHECK(!a::load_gltf(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>("{\"asset\":{\"version\":\"1.0\"}}"), 27), "", t, error) && !error.empty());
}

JAGE_TEST(fbx, binary_fbx_matches_the_gltf_scene) {
    std::vector<std::uint8_t> bytes;
    a::Model m;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.fbx"), bytes));
    const bool loaded = a::load_fbx(bytes, m, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    JAGE_CHECK(m.meshes.size() == 3 && m.materials.size() == 1 && m.nodes.size() == 6 && m.skins.size() == 1 && m.clips.size() == 1 && m.images.size() == 1);
    // an FBX mesh is named after its node: the geometry Cube of the node Crate is the mesh Crate
    const a::MeshData* cube = mesh(m, "Crate");
    JAGE_CHECK(cube != nullptr && cube->primitives.size() == 1 && cube->primitives[0].positions.size() == 24 && cube->primitives[0].indices.size() == 36 && cube->primitives[0].material == 0);
    // Blender writes root models with scale 100 (cm) and the up-axis rotation; the world-space cube is 2 m wide.
    const a::NodeData* crate = node(m, "Crate");
    JAGE_CHECK(crate != nullptr && crate->mesh >= 0 && m.meshes[static_cast<std::size_t>(crate->mesh)].name == "Crate" && mesh(m, "Cube") == nullptr);
    JAGE_CHECK(cube != nullptr && crate != nullptr && std::fabs(cube->primitives[0].bounds_max.x * crate->scale.x - 1.0f) < 1e-3f && std::fabs(cube->primitives[0].bounds_min.y * crate->scale.y + 1.0f) < 1e-3f);
    JAGE_CHECK(cube != nullptr && cube->primitives[0].normals.size() == 24 && cube->primitives[0].uv0.size() == 24 && cube->primitives[0].tangents.size() == 24);
    const a::MeshData* plane = mesh(m, "Flag");
    JAGE_CHECK(plane != nullptr && plane->primitives[0].joints.size() == 16 && std::fabs(plane->primitives[0].weights[0] + plane->primitives[0].weights[1] - 1.0f) < 1e-4f);
    JAGE_CHECK(m.materials[0].name == "CrateMaterial" && m.materials[0].base_color_texture.image.find("crate_albedo.png") != std::string::npos && std::fabs(m.materials[0].base_color.x - 0.8f) < 0.01f);
    const a::NodeData *ball = node(m, "Ball"), *tip = node(m, "Tip");
    JAGE_CHECK(ball != nullptr && ball->parent >= 0 && m.nodes[static_cast<std::size_t>(ball->parent)].name == "Crate" && std::fabs(ball->translation.x * crate->scale.x - 3.0f) < 1e-3f);
    JAGE_CHECK(tip != nullptr && tip->parent >= 0 && m.nodes[static_cast<std::size_t>(tip->parent)].name == "Root");
    JAGE_CHECK(m.skins[0].joints.size() == 2 && m.skins[0].inverse_bind.size() == 2);
    const a::ClipData& clip = m.clips[0];
    JAGE_CHECK(clip.duration > 0.9f && clip.duration < 1.1f && clip.channels.size() >= 3);
    bool tip_rotation = false;
    for (const a::AnimationChannel& c : clip.channels) if (c.path == a::AnimationChannel::Path::Rotation && m.nodes[static_cast<std::size_t>(c.node)].name == "Tip" && c.values.size() == c.times.size() * 4 && c.times.size() >= 2) tip_rotation = true;
    JAGE_CHECK(tip_rotation);
    JAGE_CHECK(!a::load_fbx(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>("; FBX 7.4.0 project file"), 24), m, error) && !error.empty());
}

JAGE_TEST(tangents, quad_tangent_follows_u_and_handedness_flips_with_mirrored_uvs) {
    a::MeshPrimitive q;
    q.positions = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
    q.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    q.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    q.indices = {0, 1, 2, 0, 2, 3};
    a::generate_tangents(q);
    // the bitangent cross(n, t) * w points up the image (towards v = 0; v grows with y here): -y
    JAGE_CHECK(q.tangents.size() == 4 && std::fabs(q.tangents[0].x - 1.0f) < 1e-4f && std::fabs(q.tangents[0].y) < 1e-4f && q.tangents[0].w == -1.0f);
    q.uv0 = {{1, 0}, {0, 0}, {0, 1}, {1, 1}};  // mirrored in u
    a::generate_tangents(q);
    JAGE_CHECK(std::fabs(q.tangents[0].x + 1.0f) < 1e-4f && q.tangents[0].w == 1.0f);
}

JAGE_TEST(model_db, gltf_imports_with_sub_assets_and_dependencies) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_1("assets-model", false);
    const std::string& root = root_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png", "scene.glb", "scene.fbx", "scene_ascii.fbx"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "model"), f), bytes) && p::write_file(p::join(p::join(root, "assets/props"), f), bytes));
    }
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/scene.gltf");
    JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Model);
    JAGE_CHECK(r->metadata.find("meshes") != nullptr && r->metadata.find("meshes")->as_int() == 3 && r->metadata.find("clips")->as_int() == 1);
    bool mesh_sub = false, clip_sub = false, mat_sub = false;
    for (const a::SubAsset& s : r->subassets) { if (s.name == "mesh:Cube") mesh_sub = s.id == a::AssetId::sub(r->id, "mesh:Cube"); if (s.name == "clip:Wave") clip_sub = true; if (s.name == "material:CrateMaterial") mat_sub = true; }
    a::MeshSkin skin;
    std::string skin_error;
    JAGE_CHECK(a::load_model_skin(db, a::AssetId::sub(r->id, "mesh:Plane"), skin, skin_error));
    JAGE_CHECK(skin.joints.size() == 2 && skin.joints[0] == "Root" && skin.joints[1] == "Tip");
    JAGE_CHECK(skin.parents.size() == 2 && skin.parents[0] == -1 && skin.parents[1] == 0);
    JAGE_CHECK(mesh_sub && clip_sub && mat_sub);
    JAGE_CHECK(db.manifest().find(r->id) != nullptr && db.manifest().find(r->id)->subassets.size() == r->subassets.size());
    const auto glb = db.find_path("props/scene.glb");
    JAGE_CHECK(glb != nullptr && glb->imported);
    const auto fbx = db.find_path("props/scene.fbx");
    JAGE_CHECK(fbx != nullptr && fbx->imported && fbx->kind == a::Kind::Model && fbx->metadata.find("meshes")->as_int() == 3);
    const auto ascii = db.find_path("props/scene_ascii.fbx");
    JAGE_CHECK(ascii != nullptr && ascii->imported && ascii->kind == a::Kind::Model && ascii->metadata.find("meshes")->as_int() == 3 && ascii->metadata.find("triangles")->as_int() == fbx->metadata.find("triangles")->as_int());
    const auto tex = db.find_path("props/crate_albedo.png");
    JAGE_CHECK(tex != nullptr && tex->imported && tex->kind == a::Kind::Texture);
    std::vector<std::uint8_t> inter;
    a::Model m;
    JAGE_CHECK(p::read_file(p::join(r->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m) && m.meshes.size() == 3);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// An FBX opacity map (TransparencyFactor, as Blender writes it) goes into the base colour map's alpha at import, as an OBJ's map_d does
JAGE_TEST(model_db, an_fbx_opacity_map_goes_into_the_base_colour_maps_alpha) {
    jage::jobs::start();
    const jage::test::TempDir tmp("assets-model-opacity", false);
    const std::string& root = tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/scene_ascii.fbx"), text));
    const std::size_t video = text.find("\tVideo: 919354061"), conn = text.find("\tC: \"OP\", 481907618, 215969200, \"DiffuseColor\"");
    JAGE_CHECK(video != std::string::npos && conn != std::string::npos);
    if (video == std::string::npos || conn == std::string::npos) { jage::jobs::stop(); return; }
    text.insert(conn, "\tC: \"OP\", 481907699, 215969200, \"TransparencyFactor\"\n");
    text.insert(video, "\tTexture: 481907699, \"Texture::opacity\", \"\" {\n\t\tType: \"TextureVideoClip\"\n\t\tRelativeFilename: \"crate_mask.png\"\n\t}\n");
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/cutout.fbx"), text));
    for (const char* f : {"crate_albedo.png", "crate_mask.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(fixtures(), std::string("model/") + f), bytes) && p::write_file(p::join(root, std::string("assets/props/") + f), bytes));
    }
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/cutout.fbx");
    std::vector<std::uint8_t> inter, mask_bytes;
    a::Model m;
    std::string error;
    JAGE_CHECK(r != nullptr && r->imported && p::read_file(p::join(r->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m) && m.materials.size() == 1);
    if (m.materials.size() != 1) { jage::jobs::stop(); return; }
    JAGE_CHECK(m.materials[0].base_color_texture.image == "embedded:material0.base_color" && m.materials[0].alpha == a::MaterialData::Alpha::Mask);
    a::Image base, mask;
    std::size_t slot = 0;
    for (const std::string& n : m.images) { if (n == "embedded:material0.base_color") break; if (n.starts_with("embedded:")) ++slot; }
    JAGE_CHECK(slot < m.embedded_images.size() && a::decode_image_rgba8(m.embedded_images[slot], base, error) && p::read_file(p::join(fixtures(), "model/crate_mask.png"), mask_bytes) && a::decode_image_rgba8(mask_bytes, mask, error));
    JAGE_CHECK(base.width == 8 && base.pixels.size() == 256 && base.pixels[3] == mask.pixels[0] && base.pixels[(7 * 8 + 7) * 4 + 3] == mask.pixels[3 * 4]);
    jage::jobs::stop();
}

JAGE_TEST(model_db, an_fbx_import_with_a_number_no_float_holds_warns_naming_it_and_writes_the_model) {
    jage::jobs::start();
    const jage::test::TempDir project("jage-model-numbers", false);
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/scene_ascii.fbx"), text));
    const std::string moved = R"("Lcl Translation", "", "A", 3.0, 0.0, 0.0)";
    const std::size_t at = text.find(moved);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, moved.size(), R"("Lcl Translation", "", "A", 1e39, 0.0, 0.0)");
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/far.fbx"), text));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    auto r = db.find_path("props/far.fbx");
    JAGE_CHECK(r != nullptr && r->imported && r->error.empty());
    const js::Value* warnings = r != nullptr ? r->metadata.find("warnings") : nullptr;
    bool named = false;
    if (warnings != nullptr) for (const js::Value& w : warnings->as_array()) named = named || w.as_string() == "node Ball: translation holds a value that is no finite float; the default stays";
    JAGE_CHECK(named);
    jage::jobs::stop();
}

JAGE_TEST(model_db, a_number_the_settings_carry_beyond_the_float_range_warns_and_the_import_writes_the_model) {
    jage::jobs::start();
    const jage::test::TempDir project("jage-model-numbers", false);
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/scene_ascii.fbx"), text));
    const std::string moved = R"("Lcl Translation", "", "A", 3.0, 0.0, 0.0)";
    const std::size_t at = text.find(moved);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, moved.size(), R"("Lcl Translation", "", "A", 3e38, 0.0, 0.0)");
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/far.fbx"), text));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    auto r = db.find_path("props/far.fbx");
    JAGE_CHECK(r != nullptr && r->imported);
    if (r == nullptr) return;
    const a::AssetId id = r->id;
    js::Value settings;
    js::ParseError pe;
    JAGE_CHECK(js::parse(R"({"scale_factor": 10000})", settings, pe));
    JAGE_CHECK(db.set_entry_settings(id, settings));
    db.scan();
    r = db.find(id);
    JAGE_CHECK(r != nullptr && r->imported && r->error.empty());
    if (r != nullptr && !r->error.empty()) std::printf("    %s\n", r->error.c_str());
    const js::Value* warnings = r != nullptr ? r->metadata.find("warnings") : nullptr;
    bool named = false;
    if (warnings != nullptr) for (const js::Value& w : warnings->as_array()) named = named || w.as_string() == "node Ball: translation holds a value that is no finite float; the default stays";
    JAGE_CHECK(named);
    jage::jobs::stop();
}

JAGE_TEST(fbx_ascii, a_number_no_float_holds_warns_with_its_node_or_material_and_the_import_writes_the_model) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/scene_ascii.fbx"), text));
    for (const auto& [from, to] : {std::pair<std::string_view, std::string_view>{"\"Lcl Translation\", \"Lcl Translation\", \"\", \"A\", 3.0, 0.0, 0.0", "\"Lcl Translation\", \"Lcl Translation\", \"\", \"A\", 1e39, 0.0, 0.0"},
                                   {"\"DiffuseColor\", \"Color\", \"\", \"A\", 0.800000011920929, 0.4000000059604645, 0.20000000298023224", "\"DiffuseColor\", \"Color\", \"\", \"A\", 1e39, 0.4, 0.2"},
                                   {"Vertices: *126 {\n\t\t\ta: 0.0,", "Vertices: *126 {\n\t\t\ta: 1e39,"}, {"KeyValueFloat: *2 {\n\t\t\ta: 0.0,0.0", "KeyValueFloat: *2 {\n\t\t\ta: 1e39,0.0"}}) {
        const std::size_t at = text.find(from);
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) text.replace(at, from.size(), to);
    }
    a::Model m;
    JAGE_CHECK(load_fbx_text(text, m, error));
    for (const std::string& i : m.issues) std::printf("    %s\n", i.c_str());
    const a::NodeData* ball = node(m, "Ball");
    JAGE_CHECK(ball != nullptr && ball->translation.x == 0 && ball->translation.y == 0 && ball->translation.z == 0);
    JAGE_CHECK(m.materials.size() == 1 && m.materials[0].base_color.x == a::MaterialData{}.base_color.x && m.materials[0].base_color.w == a::MaterialData{}.base_color.w);
    const auto has = [&](std::string_view line) { for (const std::string& i : m.issues) if (i == line) return true; return false; };
    JAGE_CHECK(has("node Ball: translation holds a value that is no finite float; the default stays"));
    JAGE_CHECK(has("material " + m.materials[0].name + ": base colour holds a value that is no finite float; the default stays"));
    const auto starts = [&](std::string_view head, std::string_view tail) { for (const std::string& i : m.issues) if (i.starts_with(head) && i.ends_with(tail)) return true; return false; };
    JAGE_CHECK(starts("mesh ", ": a vertex position holds a value that is no finite float; it reads as 0"));
    JAGE_CHECK(starts("take ", " holds a value that is no finite float; it reads as 0"));
    bool box = true;
    for (const a::MeshData& md : m.meshes) for (const a::MeshPrimitive& pr : md.primitives) box = box && pr.bounds_min.x <= pr.bounds_max.x && std::isfinite(pr.bounds_max.x);
    JAGE_CHECK(box);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(a::serialize_model_checked(m, bytes, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}


JAGE_TEST(model_db, a_repaired_gltf_imports_with_its_issues_as_warnings_in_the_metadata) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_3("assets-model-issues", false);
    const std::string& root = root_tmp_3.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/flat.gltf"), R"({"asset":{"version":"2.0"},"nodes":[{"name":"Tail","matrix":[0,1,0,0, 0,0,0,0, 0,0,1,0, 0,0,0,1]}]})"));
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/flat.gltf");
    const jage::core::json::Value* w = r != nullptr ? r->metadata.find("warnings") : nullptr;
    JAGE_CHECK(r != nullptr && r->imported && w != nullptr && w->as_array().size() == 1 && w->as_array()[0].as_string().find("node Tail") != std::string::npos);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

namespace {
// A ball of `rows` x `columns` faces with its normals outwards; `turned` winds every triangle inwards.
a::MeshPrimitive ball(const char* name, int material, bool turned, bool twice = false) {
    a::MeshPrimitive out;
    out.name = name;
    out.material = material;
    constexpr std::uint32_t rows = 6, columns = 8;
    for (std::uint32_t r = 0; r <= rows; ++r)
        for (std::uint32_t c = 0; c <= columns; ++c) {
            const float polar = 3.14159265f * static_cast<float>(r) / rows, around = 6.2831853f * static_cast<float>(c) / columns;
            const a::Vec3 n{std::sin(polar) * std::sin(around), std::cos(polar), std::sin(polar) * std::cos(around)};
            out.positions.push_back(n);
            out.normals.push_back(n);
        }
    const auto add = [&](std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        if (!turned || twice) out.indices.insert(out.indices.end(), {x, y, z});
        if (turned || twice) out.indices.insert(out.indices.end(), {x, z, y});
    };
    for (std::uint32_t r = 0; r < rows; ++r)
        for (std::uint32_t c = 0; c < columns; ++c) {
            const std::uint32_t at = r * (columns + 1) + c, below = at + columns + 1;
            if (r + 1 < rows) add(at, below, below + 1);
            if (r > 0) add(at, below + 1, at + 1);
        }
    return out;
}
}  // namespace

JAGE_TEST(model_db, a_mesh_wound_against_its_normals_is_named_with_its_share_and_correct_content_is_not) {
    jage::jobs::start();
    const jage::test::TempDir project("jage-model-winding", false);
    const std::string& root = project.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    a::Model m;
    m.materials.resize(2);
    m.materials[0].name = "Plain";
    m.materials[1].name = "Leaves";
    m.materials[1].double_sided = true;
    a::MeshPrimitive line = ball("Line", 0, true);
    for (a::Vec3& v : line.positions) v = a::Vec3{v.x, 0, 0};
    m.meshes = {{"Turned", {ball("Turned", 0, true)}},
                {"Mixed", {ball("Mixed.0", 0, false), ball("Mixed.1", 0, true)}},
                {"Outwards", {ball("Outwards", 0, false)}},
                {"Mirrored", {ball("Mirrored", 0, false)}},
                {"BothWays", {ball("BothWays", 0, false, true)}},
                {"TwoSided", {ball("TwoSided", 1, true)}},
                {"Line", {line}}};
    for (std::size_t i = 0; i < m.meshes.size(); ++i) {
        a::NodeData n;
        n.name = m.meshes[i].name;
        n.mesh = static_cast<int>(i);
        if (n.name == "Mirrored") n.scale = a::Vec3{-1, 1, 1};
        m.nodes.push_back(n);
        m.roots.push_back(static_cast<int>(i));
    }
    const std::vector<std::uint8_t> glb = a::save_glb(m);
    JAGE_CHECK(!glb.empty() && p::write_file(p::join(root, "assets/props/balls.glb"), glb));
    a::Database db(root);
    JAGE_CHECK(db.open());
    struct Said { std::mutex lock; std::string text; } said;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        Said& s = *static_cast<Said*>(user);
        const std::lock_guard hold(s.lock);
        s.text += std::string(d.message) + "\n";
    }, &said);
    db.scan();
    jage::core::replace_diagnostic_sink(prev, prev_user);
    const auto r = db.find_path("props/balls.glb");
    JAGE_CHECK(r != nullptr && r->imported);
    const js::Value* warnings = r != nullptr ? r->metadata.find("warnings") : nullptr;
    std::vector<std::string> lines;
    if (warnings != nullptr) for (const js::Value& w : warnings->as_array()) lines.push_back(w.as_string());
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(lines.size() == 2);
    JAGE_CHECK(lines.size() == 2 && lines[0].starts_with("mesh Turned: 100 % of its triangles (80 of 80) wind against their normals"));
    JAGE_CHECK(lines.size() == 2 && lines[1].starts_with("mesh Mixed: 50 % of its triangles (80 of 160) wind against their normals"));
    JAGE_CHECK(said.text.find("props/balls.glb: mesh Turned: 100 %") != std::string::npos);
    JAGE_CHECK(lines.size() == 2 && lines[0].find("set the model's import setting faces to match_normals") != std::string::npos);
    const js::Value* count = r != nullptr ? r->metadata.find("reversed_meshes") : nullptr;
    JAGE_CHECK(count != nullptr && count->as_int() == 2);
    // the setting the warning names turns both and leaves nothing to warn of
    if (r == nullptr) { jage::jobs::stop(); return; }
    JAGE_CHECK(db.set_entry_settings(r->id, js::Value(js::Object{{"faces", js::Value("match_normals")}})));
    db.scan();
    const auto turned = db.find_path("props/balls.glb");
    JAGE_CHECK(turned != nullptr && turned->imported && turned->metadata.find("warnings") == nullptr && turned->metadata.find("reversed_meshes") == nullptr);
    JAGE_CHECK(turned != nullptr && turned->metadata.find("applied") != nullptr && turned->metadata.find("applied")->find("faces")->as_string() == "match_normals");
    jage::jobs::stop();
}

JAGE_TEST(model_db, a_mesh_without_normals_has_no_side_to_wind_against) {
    a::Model m;
    m.meshes = {{"Bare", {ball("Bare", -1, true)}}};
    m.meshes[0].primitives[0].normals.clear();
    JAGE_CHECK(a::report_reversed_meshes(m, "bare.glb") == 0 && m.issues.empty());
    m.meshes[0].primitives[0] = ball("Bare", -1, true);
    JAGE_CHECK(a::report_reversed_meshes(m, "bare.glb") == 1 && m.issues.size() == 1);
}

// With `faces: match_normals` a mesh wound inwards imports as the bytes of the same mesh wound outwards.
JAGE_TEST(model_db, faces_that_match_the_normals_make_a_turned_mesh_the_one_wound_outwards) {
    // every seventh edge is hard; a turned triangle runs its edges backwards
    const auto one = [](bool turned, int coord_sign) {
        a::Model m;
        m.axes.coord_sign = coord_sign;
        m.meshes = {{"Ball", {ball("Ball", -1, turned)}}};
        a::MeshPrimitive& p = m.meshes[0].primitives[0];
        for (std::size_t t = 0; t * 3 < p.indices.size(); ++t) {
            std::array<std::uint8_t, 3> hard{};
            for (std::size_t k = 0; k < 3; ++k) hard[k] = (t * 3 + k) % 7 == 0;
            if (turned) std::swap(hard[0], hard[2]);
            p.hard_edges.insert(p.hard_edges.end(), hard.begin(), hard.end());
            p.smoothing_groups.push_back(1);
        }
        a::NodeData n;
        n.name = "Ball";
        n.mesh = 0;
        m.nodes = {n};
        m.roots = {0};
        return m;
    };
    for (const int coord_sign : {1, -1})
        for (const a::NormalMode normals : {a::NormalMode::Import, a::NormalMode::Calculate, a::NormalMode::None}) {
            a::ModelImportSettings as_stored, matched;
            as_stored.normals = matched.normals = normals;
            matched.faces = a::ModelFaces::MatchNormals;
            a::Model outwards = one(false, coord_sign), kept = outwards, turned = one(true, coord_sign), inwards = turned;
            a::apply_model_import_settings(outwards, as_stored);
            a::apply_model_import_settings(kept, matched);
            a::apply_model_import_settings(turned, matched);
            a::apply_model_import_settings(inwards, as_stored);
            const std::vector<std::uint8_t> want = a::serialize_model(outwards);
            JAGE_CHECK(a::serialize_model(kept) == want);
            JAGE_CHECK(a::serialize_model(turned) == want);
            JAGE_CHECK(a::serialize_model(inwards) != want);
        }
}

JAGE_TEST(model_db, faces_that_match_the_normals_leave_right_doubled_and_bare_meshes_and_every_right_triangle) {
    a::ModelImportSettings matched;
    matched.faces = a::ModelFaces::MatchNormals;
    a::Model m;
    m.materials.resize(1);
    m.materials[0].name = "Leaves";
    m.materials[0].double_sided = true;
    a::MeshPrimitive bare = ball("Bare", -1, true), mostly = ball("Mostly", -1, true);
    bare.normals.clear();
    const std::vector<std::uint32_t> outwards = ball("Mostly", -1, false).indices;
    std::copy_n(outwards.begin(), 30, mostly.indices.begin());
    m.meshes = {{"Outwards", {ball("Outwards", -1, false)}}, {"BothWays", {ball("BothWays", 0, false, true)}}, {"Bare", {bare}}, {"Mostly", {mostly}}, {"TwoSided", {ball("TwoSided", 0, true)}}};
    const a::Model before = m;
    a::apply_model_import_settings(m, matched);
    for (std::size_t i = 0; i < 3; ++i) JAGE_CHECK(m.meshes[i].primitives[0].indices == before.meshes[i].primitives[0].indices);
    JAGE_CHECK(m.meshes[3].primitives[0].indices == outwards && m.meshes[4].primitives[0].indices == outwards);
    a::ModelImportSettings s;
    std::string error;
    js::Value v;
    js::ParseError pe;
    JAGE_CHECK(js::parse(R"({"faces": "outwards"})", v, pe) && !a::parse_model_import_settings(v, s, error) && error == "model import setting faces is not one of file, match_normals");
    JAGE_CHECK(js::parse(R"({"faces": "match_normals"})", v, pe) && a::parse_model_import_settings(v, s, error) && s.faces == a::ModelFaces::MatchNormals);
}

// Bug: a manifest that lost an entry's sub-asset list (a tool rewrote it from its entries) kept it lost while the cache was warm, so every
// mesh reference bound to nothing; a scan restores the names and ids from the cache's record without importing and saves them.
JAGE_TEST(model_db, a_warm_scan_restores_the_sub_assets_a_manifest_lost) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_4("assets-model-subs", false);
    const std::string& root = root_tmp_4.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.glb"), bytes) && p::write_file(p::join(root, "assets/props/scene.glb"), bytes));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_albedo.png"), bytes) && p::write_file(p::join(root, "assets/props/crate_albedo.png"), bytes));
    std::vector<std::pair<std::string, std::string>> first;
    a::AssetId id, tex;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("props/scene.glb");
        const auto t = db.find_path("props/crate_albedo.png");
        JAGE_CHECK(r != nullptr && r->imported && t != nullptr && t->imported && t->subassets.empty());
        if (r == nullptr || t == nullptr) return;
        for (const a::SubAsset& s : r->subassets) first.emplace_back(s.name, s.id.str());
        id = r->id;
        tex = t->id;
        JAGE_CHECK(first.size() >= 4 && db.save());
    }
    auto strip = [&] {
        a::Manifest m;
        JAGE_CHECK(m.load(p::join(root, "assets.manifest.json")) && m.find(id) != nullptr);
        if (m.find(id) != nullptr) m.find(id)->subassets.clear();
        JAGE_CHECK(m.save());
    };
    auto names = [](const std::vector<a::SubAsset>& subs) {
        std::vector<std::pair<std::string, std::string>> out;
        for (const a::SubAsset& s : subs) out.emplace_back(s.name, s.id.str());
        return out;
    };
    strip();
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find(id);
        JAGE_CHECK(r != nullptr && r->imported && db.imports_run() == 0 && db.subassets_restored() == 1);
        if (r == nullptr) return;
        JAGE_CHECK(names(r->subassets) == first);
        JAGE_CHECK(db.manifest().find(id) != nullptr && names(db.manifest().find(id)->subassets) == first);
        // an entry whose import named nothing stays empty
        JAGE_CHECK(db.find(tex) != nullptr && db.find(tex)->subassets.empty() && db.manifest().find(tex) != nullptr && db.manifest().find(tex)->subassets.empty());
        JAGE_CHECK(db.save());
    }
    a::Manifest saved;
    JAGE_CHECK(saved.load(p::join(root, "assets.manifest.json")) && saved.find(id) != nullptr && names(saved.find(id)->subassets) == first);
    // an index written before it kept the names: the model imports once and names them again
    strip();
    std::string text;
    js::Value index;
    js::ParseError perr;
    JAGE_CHECK(p::read_text(p::join(root, "cache/index.json"), text) && js::parse(text, index, perr) && index.find("records") != nullptr);
    js::Array records;
    for (const js::Value& rec : index.find("records")->as_array()) {
        js::Object o;
        for (const auto& [k, val] : rec.as_object()) if (k != "subassets") o.emplace_back(k, val);
        records.emplace_back(std::move(o));
    }
    JAGE_CHECK(p::write_text(p::join(root, "cache/index.json"), js::write(js::Value(js::Object{{"version", js::Value(1)}, {"records", js::Value(std::move(records))}}))));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find(id);
        JAGE_CHECK(r != nullptr && r->imported && db.imports_run() == 1 && db.subassets_restored() == 0);
        JAGE_CHECK(r != nullptr && names(r->subassets) == first && names(db.manifest().find(id)->subassets) == first);
        JAGE_CHECK(db.save());
    }
    // a source replaced after the strip imports, and the import's names win over the restored ones
    strip();
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/meshopt_plain.glb"), bytes) && p::write_file(p::join(root, "assets/props/scene.glb"), bytes));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find(id);
        JAGE_CHECK(r != nullptr && r->imported && db.imports_run() == 1);
        if (r == nullptr) return;
        const std::vector<std::pair<std::string, std::string>> now = names(r->subassets);
        auto has = [&now](const char* n) { return std::any_of(now.begin(), now.end(), [n](const auto& s) { return s.first == n; }); };
        JAGE_CHECK(has("mesh:Strip") && has("clip:Turn") && !has("mesh:Cube") && !has("material:CrateMaterial"));
        JAGE_CHECK(std::all_of(r->subassets.begin(), r->subassets.end(), [&](const a::SubAsset& s) { return s.id == a::AssetId::sub(id, s.name); }));
        JAGE_CHECK(db.manifest().find(id) != nullptr && names(db.manifest().find(id)->subassets) == now);
    }
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// Bug: a model's import setting changed in the manifest (by hand, by asset.settings.set) imported nothing again, and the mesh LOD
// chain was keyed by the source file, so even a new import drew the old normals. A scan imports exactly that asset again.
JAGE_TEST(model_db, a_changed_import_setting_imports_that_asset_again_and_keys_its_mesh_derivations) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_5("assets-model-settings", false);
    const std::string& root = root_tmp_5.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.glb"), bytes) && p::write_file(p::join(root, "assets/props/scene.glb"), bytes) && p::write_file(p::join(root, "assets/props/other.glb"), bytes));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_albedo.png"), bytes) && p::write_file(p::join(root, "assets/props/crate_albedo.png"), bytes));
    // the first primitive's normals, the key its LOD chain derives under, and that chain's LOD 0 normals
    struct Seen { std::size_t normals = 0; jage::core::Sha256 key; std::size_t derived_normals = 0; };
    auto look = [&](a::Database& db, a::AssetId id) {
        Seen s;
        std::vector<a::MeshPrimitive> prims;
        std::string error;
        JAGE_CHECK(a::load_model_primitives(db, id, prims, s.key, error) && !prims.empty());
        if (prims.empty()) return s;
        s.normals = prims[0].normals.size();
        a::MeshBlob blob;
        JAGE_CHECK(a::derive_mesh(db.derivations(), prims[0], s.key, a::MeshTarget{}, blob, error) && !blob.lods.empty());
        if (!blob.lods.empty()) s.derived_normals = blob.lods[0].mesh.normals.size();
        return s;
    };
    a::AssetId id;
    Seen before;
    js::Value original;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("props/scene.glb");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r == nullptr) return;
        id = r->id;
        before = look(db, id);
        JAGE_CHECK(before.normals > 0 && before.derived_normals == before.normals && db.save());
    }
    // an index from before the settings were recorded: its imports stand, nothing imports again
    {
        std::string index;
        JAGE_CHECK(p::read_text(p::join(root, "cache/index.json"), index) && index.find("\"settings\"") != std::string::npos);
        js::Value v;
        js::ParseError pe;
        JAGE_CHECK(js::parse(index, v, pe));
        if (js::Value* records = v.find("records"); records != nullptr && records->type() == js::Type::Array)
            for (js::Value& rec : records->as_array()) if (rec.type() == js::Type::Object) std::erase_if(rec.as_object(), [](const auto& kv) { return kv.first == "settings"; });
        JAGE_CHECK(p::write_text(p::join(root, "cache/index.json"), js::write(v)));
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0 && db.save());
    }
    // the manifest edited by hand: no normals
    {
        a::Manifest m;
        JAGE_CHECK(m.load(p::join(root, "assets.manifest.json")) && m.find(id) != nullptr);
        js::Value settings;
        js::ParseError pe;
        JAGE_CHECK(js::parse(R"({"normals": "none"})", settings, pe));
        if (m.find(id) != nullptr) { original = m.find(id)->settings; m.find(id)->settings = settings; }
        JAGE_CHECK(m.save());
    }
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1);
        const Seen after = look(db, id);
        JAGE_CHECK(after.normals == 0 && after.derived_normals == 0 && !(after.key == before.key));
        // the way asset.settings.set goes: the entry changed in the open database, then a scan
        db.manifest().find(id)->settings = original;
        db.scan();
        JAGE_CHECK(db.imports_run() == 2);
        const Seen back = look(db, id);
        JAGE_CHECK(back.normals == before.normals && back.key == before.key && back.derived_normals == before.normals);
        db.scan();
        JAGE_CHECK(db.imports_run() == 2 && db.save());
    }
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// Bug: a setting changed while the asset imported (asset.settings.set during an import) was taken as imported and kept the old normals.
JAGE_TEST(model_db, a_setting_changed_while_the_asset_imports_imports_it_again) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_6("assets-model-settings-race", false);
    const std::string& root = root_tmp_6.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.glb"), bytes) && p::write_file(p::join(root, "assets/props/scene.glb"), bytes));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_albedo.png"), bytes) && p::write_file(p::join(root, "assets/props/crate_albedo.png"), bytes));
    const auto normals = [](a::Database& db, a::AssetId id) {
        std::vector<a::MeshPrimitive> prims;
        jage::core::Sha256 key;
        std::string error;
        JAGE_CHECK(a::load_model_primitives(db, id, prims, key, error) && !prims.empty());
        return prims.empty() ? std::size_t{0} : prims[0].normals.size();
    };
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/scene.glb");
    JAGE_CHECK(r != nullptr && r->imported);
    if (r == nullptr) return;
    const a::AssetId id = r->id;
    JAGE_CHECK(normals(db, id) > 0);
    // an import in flight under the old settings, then the entry changes and a scan runs, as asset.settings.set does
    const std::size_t imports = db.imports_run();
    db.retry(id);
    js::Value settings;
    js::ParseError pe;
    JAGE_CHECK(js::parse(R"({"normals": "none"})", settings, pe));
    db.manifest().find(id)->settings = settings;
    db.scan();
    JAGE_CHECK(db.imports_run() == imports + 2 && normals(db, id) == 0);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

// Bug: a glTF buffer changed while its model imported was consumed by that scan, and the model kept the old positions.
JAGE_TEST(model_db, a_buffer_changed_while_its_model_imports_imports_the_model_again) {
    const jage::test::TempDir root_tmp_7("assets-model-buffer-race", false);
    const std::string& root = root_tmp_7.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes, bin;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.gltf"), bytes) && p::write_file(p::join(root, "assets/props/scene.gltf"), bytes));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.bin"), bin) && bin.size() > 16 && p::write_file(p::join(root, "assets/props/scene.bin"), bin));
    // equal size and equal stamp by construction: the rewrite below carries the stamp the first scan recorded
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(p::join(root, "assets/props/scene.gltf"), ahead) == ahead && force_stamp(p::join(root, "assets/props/scene.bin"), ahead) == ahead);
    const auto hash = [](a::Database& db, a::AssetId id) {
        std::vector<a::MeshPrimitive> prims;
        jage::core::Sha256 key;
        std::string error;
        JAGE_CHECK(a::load_model_primitives(db, id, prims, key, error));
        return key;
    };
    a::AssetId id;
    jage::core::Sha256 late;
    {
        // jobs not started: the import runs inside retry and stays in flight until a poll applies it
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("props/scene.gltf");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r == nullptr) return;
        id = r->id;
        db.retry(id);
        float x = 0;
        std::memcpy(&x, bin.data(), 4);
        x += 0.25f;
        std::memcpy(bin.data(), &x, 4);
        JAGE_CHECK(p::write_file(p::join(root, "assets/props/scene.bin"), bin));
        JAGE_CHECK(force_stamp(p::join(root, "assets/props/scene.bin"), ahead) == ahead);
        const auto rec = db.find_path("props/scene.bin");
        JAGE_CHECK(rec != nullptr && rec->size == bin.size() && rec->modified_ns == ahead);
        db.scan();
        late = hash(db, id);
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(p::remove_directory(p::join(root, "cache")));
    a::Database fresh(root);
    JAGE_CHECK(fresh.open());
    fresh.scan();
    JAGE_CHECK(late == hash(fresh, id));
    (void)p::remove_directory(root);
}

// Bug: a buffer rewritten under its recorded size and stamp and retried before any scan was imported under its old hash without a
// change, so its model kept the old positions (manual 10, "Watched folder").
JAGE_TEST(model_db, a_buffer_changed_before_its_own_retry_still_imports_its_model_again) {
    const jage::test::TempDir root_tmp("assets-model-buffer-retry", false);
    const std::string& root = root_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    std::vector<std::uint8_t> bytes, bin;
    const std::string gltf_file = p::join(root, "assets/props/scene.gltf"), bin_file = p::join(root, "assets/props/scene.bin");
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.gltf"), bytes) && p::write_file(gltf_file, bytes));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.bin"), bin) && bin.size() > 16 && p::write_file(bin_file, bin));
    const std::int64_t ahead = stamp_ahead();
    JAGE_CHECK(force_stamp(gltf_file, ahead) == ahead && force_stamp(bin_file, ahead) == ahead);
    const auto hash = [](a::Database& db, a::AssetId id) {
        std::vector<a::MeshPrimitive> prims;
        jage::core::Sha256 key;
        std::string error;
        JAGE_CHECK(a::load_model_primitives(db, id, prims, key, error));
        return key;
    };
    a::AssetId id;
    jage::core::Sha256 late;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto model = db.find_path("props/scene.gltf");
        const auto buffer = db.find_path("props/scene.bin");
        JAGE_CHECK(model != nullptr && model->imported && buffer != nullptr);
        if (model == nullptr || buffer == nullptr) return;
        id = model->id;
        float x = 0;
        std::memcpy(&x, bin.data(), 4);
        x += 0.5f;
        std::memcpy(bin.data(), &x, 4);
        JAGE_CHECK(p::write_file(bin_file, bin) && force_stamp(bin_file, ahead) == ahead);
        db.retry(buffer->id);
        db.scan();
        late = hash(db, id);
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(p::remove_directory(p::join(root, "cache")));
    a::Database fresh(root);
    JAGE_CHECK(fresh.open());
    fresh.scan();
    JAGE_CHECK(late == hash(fresh, id));
    (void)p::remove_directory(root);
}

// Bug: model importer version 7 renames FBX meshes whose node and geometry names differ, and a scene saved against the old
// mesh:<geometry> id failed at bind; the re-import keeps the old name as an alias, a binding warns once per document, the scan lists it
JAGE_TEST(model_db, a_scene_saved_against_a_renamed_mesh_binds_through_its_alias) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_8("assets-model-alias", false);
    const std::string& root = root_tmp_8.path();
    const std::string tri = "\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n";
    const std::string fbx =
        "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n"
        "\tGeometry: 100, \"Geometry::Part\", \"Mesh\" {\n" + tri +
        "\tGeometry: 101, \"Geometry::Part\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n"
        "\tGeometry: 102, \"Geometry::Decal\", \"Mesh\" {\n" + tri +
        "\tModel: 200, \"Model::Part_LOD0\", \"Mesh\" {\n\t}\n\tModel: 201, \"Model::Part_LOD1\", \"Mesh\" {\n\t}\n\tModel: 202, \"Model::Decal_B\", \"Mesh\" {\n\t}\n}\n"
        "Connections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",101,201\n\tC: \"OO\",102,202\n\tC: \"OO\",200,0\n\tC: \"OO\",201,0\n\tC: \"OO\",202,0\n}\n";
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")) && p::write_text(p::join(root, "assets/models/Parts.fbx"), fbx));
    // the manifest as importer version 6 left it, and a scene and a prefab saved against its mesh names
    const a::AssetId model = a::AssetId::parse("00000000000a11a5"), old_part = a::AssetId::sub(model, "mesh:Part"), old_decal = a::AssetId::sub(model, "mesh:Decal");
    // version 6 named mesh:Part twice; a save refuses one id twice, so the file is written as that version left it
    JAGE_CHECK(p::write_text(p::join(root, "assets.manifest.json"), "{\"version\": 1, \"default_licence\": \"proprietary\", \"entries\": [{\"id\": \"" + model.str() +
        "\", \"path\": \"models/Parts.fbx\", \"licence\": \"proprietary\", \"subassets\": [{\"name\": \"mesh:Part\", \"id\": \"" + old_part.str() + "\"}, {\"name\": \"mesh:Part\", \"id\": \"" + old_part.str() +
        "\"}, {\"name\": \"mesh:Decal\", \"id\": \"" + old_decal.str() + "\"}]}]}\n"));
    JAGE_CHECK(p::create_directories(p::join(root, "scenes/Main/objects")) && p::create_directories(p::join(root, "prefabs/Sign/objects")));
    JAGE_CHECK(p::write_text(p::join(root, "scenes/Main/objects/aaaaab.json"), "{\"id\": \"aaaaab\", \"components\": {\"MeshRenderer\": {\"mesh\": \"" + old_part.str() + "\"}}}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "prefabs/Sign/objects/aaaaab.json"), "{\"id\": \"aaaaab\", \"components\": {\"MeshRenderer\": {\"mesh\": \"" + old_decal.str() + "\"}}}\n"));
    auto first_indices = [](a::Database& db, a::AssetId id) { a::MeshPrimitive prim; jage::core::Sha256 hash; std::string err; return a::load_model_primitive(db, id, prim, hash, err) ? prim.indices.size() : std::size_t{0}; };
    struct Seen { std::vector<std::string> warnings; } seen;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const a::ManifestEntry* e = db.manifest().find(model);
        JAGE_CHECK(e != nullptr && e->aliases.size() == 2);
        if (e == nullptr || e->aliases.size() != 2) { jage::jobs::stop(); return; }
        // the old id reaches the first mesh its name named, the triangle of Part_LOD0
        JAGE_CHECK(e->aliases[0].name == "mesh:Part" && e->aliases[0].id == old_part && e->aliases[0].of == "mesh:Part_LOD0" && e->aliases[1].name == "mesh:Decal" && e->aliases[1].of == "mesh:Decal_B");
        JAGE_CHECK(db.manifest().resolve(old_part) == a::AssetId::sub(model, "mesh:Part_LOD0") && first_indices(db, old_part) == 3 && first_indices(db, old_decal) == 3);
        const std::vector<a::AliasedReference> refs = a::aliased_references(db);
        JAGE_CHECK(refs.size() == 2);
        if (refs.size() == 2) {
            JAGE_CHECK(refs[0].document == "scenes/Main" && refs[0].asset == "models/Parts.fbx" && refs[0].old_name == "mesh:Part" && refs[0].new_name == "mesh:Part_LOD0");
            JAGE_CHECK(refs[1].document == "prefabs/Sign" && refs[1].old_name == "mesh:Decal" && refs[1].new_name == "mesh:Decal_B");
        }
        // once per document: a second binding of the same document says nothing
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Seen*>(user)->warnings.emplace_back(d.message); }, &seen);
        const std::string scene = root + "/scenes/Main", prefab = root + "/prefabs/Sign";
        const std::vector<a::AssetId> part{old_part}, decal{old_decal};
        const bool said = a::warn_aliased_references(db.manifest(), scene, part), again = a::warn_aliased_references(db.manifest(), scene, part), other = a::warn_aliased_references(db.manifest(), prefab, decal);
        jage::test::install_sink();
        JAGE_CHECK(said && !again && other && seen.warnings.size() == 2);
        JAGE_CHECK(seen.warnings.size() == 2 && seen.warnings[0] == scene + " reaches renamed sub-assets through their aliases (mesh:Part of models/Parts.fbx is mesh:Part_LOD0 now): re-point its references, jage assets scan lists them");
        JAGE_CHECK(db.save());
    }
    // the aliases stay in the manifest over a reopen and a re-import of a changed source
    JAGE_CHECK(p::write_text(p::join(root, "assets/models/Parts.fbx"), fbx + "; changed\n"));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1 && db.manifest().find(model) != nullptr && db.manifest().find(model)->aliases.size() == 2 && first_indices(db, old_part) == 3);
    }
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(gltf_ext, quantized_attributes_keep_their_raw_values_and_the_node_dequantises) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fixture("ext_materials.gltf", m, error) && m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1);
    if (m.meshes.size() != 1 || m.meshes[0].primitives.size() != 1) return;
    const a::MeshPrimitive& q = m.meshes[0].primitives[0];
    JAGE_CHECK(q.positions.size() == 4 && q.normals.size() == 4 && q.tangents.size() == 4 && q.uv0.size() == 4 && q.uv1.size() == 4 && q.colors.size() == 4 && q.indices.size() == 6);
    if (q.positions.size() != 4 || q.normals.size() != 4 || q.tangents.size() != 4 || q.uv0.size() != 4 || q.uv1.size() != 4 || q.colors.size() != 4 || q.indices.size() != 6) return;
    // SHORT positions stay raw integers; the scale and translation of the node dequantise them
    JAGE_CHECK(q.positions[0].x == -100 && q.positions[0].y == -100 && q.positions[1].x == 100 && q.positions[3].y == 100 && q.positions[3].z == 300);
    JAGE_CHECK(q.bounds_min.x == -100 && q.bounds_max.x == 100 && q.bounds_max.z == 300);
    JAGE_CHECK(m.nodes.size() == 1 && near(m.nodes[0].scale.x, 0.01f) && near(m.nodes[0].translation.z, 3));
    // BYTE normalized: 127 is 1, and -128 clamps to -1
    JAGE_CHECK(near(q.normals[0].z, 1) && near(q.normals[1].y, 1) && near(q.normals[2].x, -1) && near(q.normals[3].y, -1));
    JAGE_CHECK(near(q.tangents[0].x, 1) && near(q.tangents[0].w, 1) && near(q.tangents[1].w, -1) && near(q.tangents[2].y, 1) && near(q.tangents[3].z, 1));
    // UNSIGNED_SHORT normalized and BYTE not normalized texture coordinates
    JAGE_CHECK(near(q.uv0[1].x, 1) && near(q.uv0[3].y, 32768.0f / 65535.0f) && near(q.uv0[0].x, 0));
    JAGE_CHECK(q.uv1[0].x == 2 && q.uv1[0].y == 3 && q.uv1[2].x == 6 && q.uv1[2].y == 9);
    JAGE_CHECK(near(q.colors[0].x, 1) && near(q.colors[1].y, 1) && near(q.colors[1].w, 128.0f / 255.0f) && near(q.colors[3].w, 0));
    JAGE_CHECK(q.indices[0] == 0 && q.indices[4] == 2 && q.indices[5] == 3);
}

namespace {
struct Glb { std::string json; std::vector<std::uint8_t> bin; };
bool split_glb(const std::vector<std::uint8_t>& b, Glb& g) {
    std::size_t pos = 12;
    while (b.size() >= 12 && pos + 8 <= b.size()) {
        std::uint32_t len, type;
        std::memcpy(&len, b.data() + pos, 4);
        std::memcpy(&type, b.data() + pos + 4, 4);
        pos += 8;
        if (pos + len > b.size()) return false;
        if (type == 0x4E4F534Au) g.json.assign(reinterpret_cast<const char*>(b.data() + pos), len);
        else if (type == 0x004E4942u) g.bin.assign(b.data() + pos, b.data() + pos + len);
        pos += len;
    }
    return !g.json.empty() && !g.bin.empty();
}
std::vector<std::uint8_t> join_glb(std::string json, std::vector<std::uint8_t> bin) {
    while (json.size() % 4 != 0) json += ' ';
    while (bin.size() % 4 != 0) bin.push_back(0);
    std::vector<std::uint8_t> out(12 + 8 + json.size() + 8 + bin.size());
    const std::uint32_t version = 2, total = static_cast<std::uint32_t>(out.size()), jl = static_cast<std::uint32_t>(json.size()), jt = 0x4E4F534Au, bl = static_cast<std::uint32_t>(bin.size()), bt = 0x004E4942u;
    std::memcpy(out.data(), "glTF", 4);
    std::memcpy(out.data() + 4, &version, 4);
    std::memcpy(out.data() + 8, &total, 4);
    std::memcpy(out.data() + 12, &jl, 4);
    std::memcpy(out.data() + 16, &jt, 4);
    std::memcpy(out.data() + 20, json.data(), json.size());
    std::memcpy(out.data() + 20 + json.size(), &bl, 4);
    std::memcpy(out.data() + 24 + json.size(), &bt, 4);
    std::memcpy(out.data() + 28 + json.size(), bin.data(), bin.size());
    return out;
}
// meshopt.glb with the document and the binary chunk edited in memory
template <typename Edit>
bool load_edited_meshopt(Edit&& edit, a::Model& m, std::string& error) {
    std::vector<std::uint8_t> bytes;
    Glb g;
    jage::core::json::Value doc;
    jage::core::json::ParseError perr;
    if (!p::read_file(p::join(fixtures(), "model/meshopt.glb"), bytes) || !split_glb(bytes, g) || !jage::core::json::parse(g.json, doc, perr)) { error = "cannot prepare meshopt.glb"; return true; }
    edit(doc, g.bin);
    return a::load_gltf(join_glb(jage::core::json::write_line(doc), g.bin), "", m, error);
}
jage::core::json::Value* meshopt_view_extension(jage::core::json::Value& doc, std::size_t view) {
    return doc.find("bufferViews")->as_array()[view].find("extensions")->find("EXT_meshopt_compression");
}
}  // namespace

JAGE_TEST(meshopt, every_codec_and_filter_reproduces_the_reference_decoder) {
    a::Model packed, plain;
    std::string error;
    // meshopt.glb: compressed views and a fallback buffer without data; meshopt_plain.glb: the reference decoder's bytes in plain views
    const bool loaded = load_fixture("meshopt.glb", packed, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    JAGE_CHECK(load_fixture("meshopt_plain.glb", plain, error));
    JAGE_CHECK(packed.meshes.size() == 3 && packed.nodes.size() == 4 && packed.clips.size() == 1);
    if (packed.meshes.size() != 3 || packed.nodes.size() != 4 || packed.clips.size() != 1 || packed.meshes[0].primitives.empty() || packed.meshes[1].primitives.empty() || packed.meshes[2].primitives.empty() || packed.clips[0].channels.empty()) return;
    JAGE_CHECK(a::serialize_model(packed) == a::serialize_model(plain));
    // the streams really decoded: ATTRIBUTES none, octahedral and exponential, TRIANGLES 16 and 32 bit, INDICES, quaternion
    const a::MeshPrimitive& sphere = packed.meshes[0].primitives[0];
    if (sphere.positions.size() != 425 || sphere.normals.size() != 425 || sphere.tangents.size() != 425 || sphere.uv0.size() != 425 || packed.meshes[1].primitives[0].positions.size() != 121 || packed.meshes[2].primitives[0].positions.size() != 16 || packed.clips[0].channels[0].values.size() != 48) return;
    JAGE_CHECK(sphere.positions.size() == 425 && sphere.indices.size() == 2304 && sphere.positions[0].x == 0 && sphere.positions[0].y == 1000 && sphere.positions[400].y == -1000);
    JAGE_CHECK(near(sphere.normals[0].y, 1) && near(sphere.tangents[0].w, 1) && sphere.uv0[1].x > 0);
    const a::MeshPrimitive& plane = packed.meshes[1].primitives[0];
    JAGE_CHECK(plane.positions.size() == 121 && plane.indices.size() == 600 && near(plane.positions[0].x, -1.85f, 1e-3f) && near(plane.positions[120].y, 1.85f, 1e-3f));
    const a::MeshPrimitive& strip = packed.meshes[2].primitives[0];
    JAGE_CHECK(strip.positions.size() == 16 && strip.indices.size() == 16 * 3 && near(strip.positions[15].x, 3.5f));
    const a::AnimationChannel& rotation = packed.clips[0].channels[0];
    JAGE_CHECK(rotation.times.size() == 12 && rotation.values.size() == 48 && near(rotation.times[11], 2.0f, 1e-5f));
    const float* q = &rotation.values[4 * 6];
    JAGE_CHECK(near(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3], 1.0f, 1e-3f));
}

JAGE_TEST(meshopt, damaged_and_malformed_streams_are_errors_not_crashes) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_edited_meshopt([](jage::core::json::Value&, std::vector<std::uint8_t>&) {}, m, error));  // the edit harness itself keeps the file valid
    // every compressed view, cut by one byte and by half
    for (std::size_t view = 0; view < 12; ++view) {
        for (const bool half : {false, true}) {
            error.clear();
            const bool ok = load_edited_meshopt([&](jage::core::json::Value& doc, std::vector<std::uint8_t>&) {
                jage::core::json::Value* ext = meshopt_view_extension(doc, view);
                const std::int64_t len = ext->find("byteLength")->as_int();
                ext->set("byteLength", jage::core::json::Value(half ? len / 2 : len - 1));
            }, m, error);
            if (ok || error.find("bufferView " + std::to_string(view) + ": meshopt:") == std::string::npos) std::printf("    view %zu %s: ok=%d error=%s\n", view, half ? "halved" : "cut", ok ? 1 : 0, error.c_str());
            JAGE_CHECK(!ok && error.find("bufferView " + std::to_string(view) + ": meshopt:") != std::string::npos);
        }
    }
    // another vertex codec version is refused with its version byte
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>& bin) { bin[static_cast<std::size_t>(meshopt_view_extension(doc, 0)->find("byteOffset")->as_int())] = 0xA1; }, m, error));
    JAGE_CHECK(error.find("0xa1") != std::string::npos && error.find("not supported") != std::string::npos);
    // a triangle stream with the old index codec header
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>& bin) { bin[static_cast<std::size_t>(meshopt_view_extension(doc, 4)->find("byteOffset")->as_int())] = 0xE0; }, m, error));
    JAGE_CHECK(error.find("0xe0") != std::string::npos && error.find("0xe1") != std::string::npos);
    // unknown mode and filter names, and an element count that no stream can fill
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>&) { meshopt_view_extension(doc, 0)->set("mode", jage::core::json::Value("STRIP")); }, m, error) && error.find("STRIP") != std::string::npos);
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>&) { meshopt_view_extension(doc, 0)->set("filter", jage::core::json::Value("SPHERICAL")); }, m, error) && error.find("SPHERICAL") != std::string::npos);
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>&) { meshopt_view_extension(doc, 0)->set("count", jage::core::json::Value(static_cast<std::int64_t>(1) << 40)); }, m, error) && error.find("meshopt:") != std::string::npos);
    // a filter that does not fit the stride is refused by the decoder
    JAGE_CHECK(!load_edited_meshopt([](jage::core::json::Value& doc, std::vector<std::uint8_t>&) { meshopt_view_extension(doc, 9)->set("filter", jage::core::json::Value("QUATERNION")); }, m, error) && error.find("QUATERNION needs byteStride 8") != std::string::npos);
}

JAGE_TEST(fbx_ascii, imports_the_same_scene_as_its_binary_twin) {
    std::vector<std::uint8_t> bytes;
    a::Model binary, ascii;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene.fbx"), bytes) && a::load_fbx(bytes, binary, error));
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/scene_ascii.fbx"), bytes) && bytes.size() > 6 && std::memcmp(bytes.data(), "; FBX 7", 7) == 0);
    const bool loaded = a::load_fbx(bytes, ascii, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    if (!loaded) return;
    JAGE_CHECK(ascii.meshes.size() == 3 && ascii.materials.size() == 1 && ascii.nodes.size() == 6 && ascii.skins.size() == 1 && ascii.clips.size() == 1 && ascii.images.size() == 1);
    const a::NodeData* ball = node(ascii, "Ball");
    JAGE_CHECK(ball != nullptr && ball->parent >= 0 && ascii.nodes[static_cast<std::size_t>(ball->parent)].name == "Crate");
    JAGE_CHECK(ascii.materials[0].name == "CrateMaterial" && ascii.materials[0].base_color_texture.image.find("crate_albedo.png") != std::string::npos);
    // every mesh, node, material, skin and clip stream is the one the binary file gives
    JAGE_CHECK(a::serialize_model(ascii) == a::serialize_model(binary));
}

// Bug: a mesh took its geometry's name, so LOD nodes sharing one geometry name (Leartes' SM_AirC5) were one sub-asset id
namespace {
// A strip of three 1 m faces bent by 45 degrees at P1 and by 90 degrees at P2, faceted normals, extra layers appended to the geometry.
std::string bent_strip_fbx(const std::string& layers) {
    const double r = 70.71067811865476;
    const double px[4] = {0, 100, 100 + r, 100}, py[4] = {0, 0, r, 2 * r};
    std::string v, n;
    char b[96];
    for (int i = 0; i < 4; ++i) for (int z = 0; z < 2; ++z) { std::snprintf(b, sizeof b, "%s%.9g,%.9g,%d", v.empty() ? "" : ",", px[i], py[i], z * 100); v += b; }
    for (int i = 0; i < 3; ++i) {
        const double dx = px[i + 1] - px[i], dy = py[i + 1] - py[i], l = std::sqrt(dx * dx + dy * dy);
        for (int k = 0; k < 4; ++k) { std::snprintf(b, sizeof b, "%s%.9g,%.9g,0", n.empty() ? "" : ",", dy / l, -dx / l); n += b; }
    }
    return "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n\tGeometry: 100, \"Geometry::Strip\", \"Mesh\" {\n"
           "\t\tVertices: *24 {\n\t\t\ta: " + v + "\n\t\t}\n\t\tPolygonVertexIndex: *12 {\n\t\t\ta: 0,2,3,-2,2,4,5,-4,4,6,7,-6\n\t\t}\n"
           "\t\tLayerElementNormal: 0 {\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tNormals: *36 {\n\t\t\t\ta: " + n + "\n\t\t\t}\n\t\t}\n" + layers +
           "\t}\n\tModel: 200, \"Model::Strip\", \"Mesh\" {\n\t}\n}\nConnections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",200,0\n}\n";
}
// the distinct normals of the vertices at (x, y), any z
std::vector<a::Vec3> normals_at(const a::MeshPrimitive& p, float x, float y) {
    std::vector<a::Vec3> out;
    for (std::size_t i = 0; i < p.positions.size() && i < p.normals.size(); ++i) {
        if (!near(p.positions[i].x, x) || !near(p.positions[i].y, y)) continue;
        const a::Vec3& nn = p.normals[i];
        if (std::none_of(out.begin(), out.end(), [&](const a::Vec3& o) { return near(o.x, nn.x) && near(o.y, nn.y) && near(o.z, nn.z); })) out.push_back(nn);
    }
    return out;
}
}  // namespace

JAGE_TEST(fbx, calculated_normals_smooth_over_welded_positions_by_angle_or_by_the_files_smoothing_groups_and_edges) {
    const float r = 0.70710678f, x2 = 1 + r;
    auto run = [&](const std::string& layers, const char* settings, a::Model& m) {
        std::string error;
        js::Value v;
        js::ParseError pe;
        a::ModelImportSettings s;
        const bool ok = load_fbx_text(bent_strip_fbx(layers), m, error) && js::parse(settings, v, pe) && a::parse_model_import_settings(v, s, error);
        if (ok) a::apply_model_import_settings(m, s);
        return ok && m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1;
    };
    auto is = [](const std::vector<a::Vec3>& ns, std::initializer_list<a::Vec3> want) {
        if (ns.size() != want.size()) return false;
        for (const a::Vec3& w : want) if (std::none_of(ns.begin(), ns.end(), [&](const a::Vec3& o) { return near(o.x, w.x) && near(o.y, w.y) && near(o.z, w.z); })) return false;
        return true;
    };
    const a::Vec3 n1{0, -1, 0}, n2{r, -r, 0}, n3{r, r, 0};
    const float bl = std::sqrt(r * r + (1 + r) * (1 + r));
    const a::Vec3 bisector{r / bl, -(1 + r) / bl, 0};
    // imported: the file's faceted normals stay
    a::Model m;
    JAGE_CHECK(run("", R"({"normals": "import"})", m) && is(normals_at(m.meshes[0].primitives[0], 1, 0), {n1, n2}) && is(normals_at(m.meshes[0].primitives[0], x2, r), {n2, n3}));
    // calculated at 60 degrees: the 45 degree edge is smooth, area and angle weights equal, the 90 degree edge stays hard; tangents follow
    a::Model c;
    JAGE_CHECK(run("", R"({"normals": "calculate", "smoothing_angle": 60, "tangents": "calculate"})", c));
    const a::MeshPrimitive& cp = c.meshes[0].primitives[0];
    JAGE_CHECK(is(normals_at(cp, 1, 0), {bisector}) && is(normals_at(cp, x2, r), {n2, n3}) && is(normals_at(cp, 0, 0), {n1}) && cp.tangents.size() == cp.positions.size() && cp.indices.size() == 18);
    JAGE_CHECK(a::serialize_model(c) == [&] { a::Model again; (void)run("", R"({"normals": "calculate", "smoothing_angle": 60})", again); return a::serialize_model(again); }());
    // smoothing groups 1, 2, 2 win over the angle: P1 hard, P2 smooth; no hard-edge source leaves both smooth
    const std::string groups = "\t\tLayerElementSmoothing: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tSmoothing: *3 {\n\t\t\t\ta: 1,2,2\n\t\t\t}\n\t\t}\n";
    a::Model g;
    JAGE_CHECK(run(groups, R"({"normals": "calculate", "smoothing": "prefer_groups"})", g) && is(normals_at(g.meshes[0].primitives[0], 1, 0), {n1, n2}) && is(normals_at(g.meshes[0].primitives[0], x2, r), {a::Vec3{1, 0, 0}}));
    JAGE_CHECK(g.meshes[0].primitives[0].smoothing_groups.empty());
    a::Model angle;
    JAGE_CHECK(run(groups, R"({"normals": "calculate", "smoothing": "angle"})", angle) && is(normals_at(angle.meshes[0].primitives[0], 1, 0), {bisector}));
    a::Model none;
    JAGE_CHECK(run("", R"({"normals": "calculate", "smoothing": "none"})", none) && normals_at(none.meshes[0].primitives[0], 1, 0).size() == 1 && normals_at(none.meshes[0].primitives[0], x2, r).size() == 1);
    // by edge: the edges at P1 (2-3) and P2 (4-5) are hard, the others smooth
    const std::string edges = "\t\tEdges: *10 {\n\t\t\ta: 0,1,2,3,4,5,6,8,9,10\n\t\t}\n\t\tLayerElementSmoothing: 0 {\n\t\t\tMappingInformationType: \"ByEdge\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tSmoothing: *10 {\n\t\t\t\ta: 1,0,1,1,1,0,1,1,1,1\n\t\t\t}\n\t\t}\n";
    a::Model e;
    JAGE_CHECK(run(edges, R"({"normals": "calculate", "smoothing": "groups"})", e) && is(normals_at(e.meshes[0].primitives[0], 1, 0), {n1, n2}) && is(normals_at(e.meshes[0].primitives[0], x2, r), {n2, n3}));
    // no normals and no tangents; a setting that is not one of its names is refused
    a::Model dropped;
    JAGE_CHECK(run("", R"({"normals": "none"})", dropped) && dropped.meshes[0].primitives[0].normals.empty() && dropped.meshes[0].primitives[0].tangents.empty());
    js::Value bad;
    js::ParseError pe;
    a::ModelImportSettings s;
    std::string error;
    JAGE_CHECK(js::parse(R"({"normals": "smooth"})", bad, pe) && !a::parse_model_import_settings(bad, s, error) && js::parse(R"({"smoothing_angle": 400})", bad, pe) && !a::parse_model_import_settings(bad, s, error));
}

// an Edges entry naming a corner of a trailing polygon that never ends (no negative index) is skipped, not read past the polygons
JAGE_TEST(fbx, an_edge_smoothing_entry_on_a_trailing_polygon_without_its_terminator_is_skipped) {
    // tools/fuzz/seeds/assets_fbx/trailing-polygon-edge.fbx
    const std::string text = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n\tGeometry: 100, \"Geometry::Open\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,2\n\t\t}\n\t\tEdges: *1 {\n\t\t\ta: 0\n\t\t}\n\t\tLayerElementSmoothing: 0 {\n\t\t\tMappingInformationType: \"ByEdge\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tSmoothing: *1 {\n\t\t\t\ta: 1\n\t\t\t}\n\t\t}\n\t}\n\tModel: 200, \"Model::Open\", \"Mesh\" {\n\t}\n}\nConnections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",200,0\n}\n";
    std::string error;
    a::Model m;
    const bool loaded = load_fbx_text(text, m, error);
    a::ModelImportSettings s;
    s.normals = a::NormalMode::Calculate;
    if (loaded) a::apply_model_import_settings(m, s);
    JAGE_CHECK(!loaded || m.meshes.empty() || m.meshes[0].primitives.empty() || m.meshes[0].primitives[0].indices.empty());
}

namespace {
// a crafted non-manifold edge shared by many faces pairs each face with a bounded number of others: the calculation stays linear
double edge_fan_normals_seconds(int faces) {
    a::Model m;
    a::MeshData md;
    a::MeshPrimitive p;
    p.positions = {{0, 0, 0}, {0, 0, 1}};
    for (int i = 0; i < faces; ++i) {
        const float ang = static_cast<float>(i) * 0.0001f;
        p.positions.push_back({1.0f - ang * ang * 0.5f, ang, 0.5f});
        p.indices.insert(p.indices.end(), {0u, 1u, static_cast<std::uint32_t>(2 + i)});
    }
    md.primitives.push_back(std::move(p));
    m.meshes.push_back(std::move(md));
    a::ModelImportSettings s;
    s.normals = a::NormalMode::Calculate;
    s.smoothing = a::SmoothingSource::Angle;
    const auto t0 = std::chrono::steady_clock::now();
    a::apply_model_import_settings(m, s);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    JAGE_CHECK(m.meshes[0].primitives[0].normals.size() == m.meshes[0].primitives[0].positions.size());
    return seconds;
}
}  // namespace

JAGE_TEST(fbx, calculated_normals_on_an_edge_shared_by_thousands_of_faces_stay_linear) {
    // a tenth of the faces sets the scale of the host: linear costs 10 times it, quadratic 100 times
    const double tenth = edge_fan_normals_seconds(6000);
    const double seconds = edge_fan_normals_seconds(60000);
    (void)jage::test::hang_guard("fbx.normals 60000 faces on one edge (0.04 s bounded, 7 s quadratic, 30 times 6000 faces)", seconds, std::max(5.0, 30 * tenth), "s");
}

JAGE_TEST(fbx_ascii, concave_faces_tile_the_original_boundary_and_quads_use_a_valid_short_diagonal) {
    using Point = std::array<int, 2>;
    const auto face = [](const std::vector<Point>& points, int tilt) {
        std::string xyz, indices;
        for (std::size_t i = 0; i < points.size(); ++i) {
            const auto [x, y] = points[i];
            const int z = tilt == 2 ? static_cast<int>(i == 2) : tilt * (x + 2 * y);
            if (i) { xyz += ','; indices += ','; }
            xyz += std::to_string(x * 100) + "," + std::to_string(y * 100) + "," + std::to_string(z * 100);
            indices += i + 1 == points.size() ? "-" + std::to_string(points.size()) : std::to_string(i);
        }
        const std::string text = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n FBXVersion: 7400\n}\nObjects:  {\n"
            " Geometry: 100, \"Geometry::Piece\", \"Mesh\" {\n  Vertices: *" + std::to_string(points.size() * 3) +
            " {\n   a: " + xyz + "\n  }\n  PolygonVertexIndex: *" + std::to_string(points.size() + 3) +
            " {\n   a: " + indices + ",0,0,-1\n  }\n }\n}\nConnections:  {\n}\n";
        a::Model model;
        std::string error;
        JAGE_CHECK(load_fbx_text(text, model, error));
        const auto report = a::model_report(model);
        JAGE_CHECK(report.find("dropped_polygons") && report.find("dropped_polygons")->as_int() == 1);
        if (model.meshes.empty() || model.meshes[0].primitives.empty()) return std::vector<std::uint32_t>{};
        return model.meshes[0].primitives[0].indices;
    };
    const std::vector<Point> outlines[] = {
        {{0, 0}, {4, 0}, {4, 1}, {1, 1}, {1, 4}, {0, 4}},
        {{0, 0}, {5, 0}, {5, 5}, {4, 5}, {4, 1}, {1, 1}, {1, 5}, {0, 5}},
        {{0, 5}, {-1, 2}, {-5, 2}, {-2, -1}, {-3, -5}, {0, -3}, {3, -5}, {2, -1}, {5, 2}, {1, 2}}};
    for (const auto& poly : outlines) for (int tilt : {0, 1}) {
        const auto indices = face(poly, tilt);
        JAGE_CHECK(indices.size() == 3 * (poly.size() - 2));
        std::map<std::pair<std::size_t, std::size_t>, int> edges;
        const auto edge = [&](std::size_t i, std::size_t j) {
            ++edges[{i, j}]; --edges[{j, i}];
            return poly[i][0] * poly[j][1] - poly[i][1] * poly[j][0];
        };
        int area = 0;
        for (std::size_t i = 0; i < poly.size(); ++i) area += edge((i + 1) % poly.size(), i);
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
            const auto x = indices[i], y = indices[i + 1], z = indices[i + 2];
            if (std::max({x, y, z}) >= poly.size()) { JAGE_CHECK(false); return; }
            const int triangle = edge(x, y) + edge(y, z) + edge(z, x);
            JAGE_CHECK(triangle > 0);
            area += triangle;
        }
        JAGE_CHECK(area == 0 && std::all_of(edges.begin(), edges.end(), [](const auto& e) { return e.second == 0; }));
    }
    JAGE_CHECK(face({{0, 0}, {2, 0}, {6, 3}, {1, 3}}, 2) == (std::vector<std::uint32_t>{0, 1, 3, 1, 2, 3}));
    JAGE_CHECK(face({{0, 0}, {1, 0}, {1, 0}, {2, 0}, {2, 2}, {0, 2}}, 0).size() == 9);
}

JAGE_TEST(fbx, a_bridge_keeps_its_hole_and_a_crossing_keeps_its_fan) {
    const auto read = [](std::string_view polygon, std::size_t count) {
        const std::string text = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n FBXVersion: 7400\n}\nObjects:  {\n"
            " Geometry: 100, \"Geometry::Bridge\", \"Mesh\" {\n  Vertices: *24 {\n"
            "   a: 0,0,0,600,0,0,600,600,0,0,600,0,400,200,0,200,200,0,200,400,0,400,400,0\n  }\n"
            "  PolygonVertexIndex: *" + std::to_string(count + 2) + " {\n   a: 0,-2," + std::string(polygon) + "\n  }\n }\n}\nConnections:  {\n}\n";
        a::Model model;
        std::string error;
        JAGE_CHECK(load_fbx_text(text, model, error));
        JAGE_CHECK(model.dropped_polygons == 0);
        return model;
    };
    const auto bridge = read("0,1,4,5,6,7,4,1,2,-4", 10);
    if (bridge.meshes.empty() || bridge.meshes[0].primitives.empty()) { JAGE_CHECK(false); return; }
    const auto& prim = bridge.meshes[0].primitives[0];
    JAGE_CHECK(prim.indices.size() == 24);
    double twice_area = 0;
    for (std::size_t i = 0; i + 2 < prim.indices.size(); i += 3) {
        const auto& x = prim.positions[prim.indices[i]];
        const auto& y = prim.positions[prim.indices[i + 1]];
        const auto& z = prim.positions[prim.indices[i + 2]];
        const double area = static_cast<double>(y.x - x.x) * static_cast<double>(z.y - x.y) - static_cast<double>(z.x - x.x) * static_cast<double>(y.y - x.y);
        JAGE_CHECK(area > 0);
        twice_area += area;
    }
    JAGE_CHECK(std::abs(twice_area - 64.0) < 0.001);
    const auto crossing = read("0,2,1,-4", 4);
    JAGE_CHECK(!crossing.meshes.empty() && !crossing.meshes[0].primitives.empty() && crossing.meshes[0].primitives[0].indices.size() == 6);
    JAGE_CHECK(std::any_of(crossing.issues.begin(), crossing.issues.end(), [](const auto& issue) { return issue.find("triangle fan") != std::string::npos; }));
}

namespace {
std::string keyed_skin(int mesh_scale, int parent_scale, bool coherent, int first_y) {
    const auto matrix = [](int scale, int y) {
        const std::string s = std::to_string(scale);
        return "*16 {\n a: " + s + ",0,0,0,0," + s + ",0,0,0,0," + s + ",0,0," + std::to_string(y) + ",0,1\n }\n";
    };
    const auto scaling = [](int scale) {
        const std::string s = std::to_string(scale);
        return "Properties70: {\n P: \"Lcl Scaling\", \"Lcl Scaling\", \"\", \"A\"," + s + "," + s + "," + s + "\n }\n";
    };
    std::string text = "; FBX 7.4.0 project file\nObjects: {\n"
        "Geometry: 1, \"Geometry::Strip\", \"Mesh\" {\n Vertices: *9 {\n a: 0,0,0,1,1,0,0,2,0\n }\n PolygonVertexIndex: *3 {\n a: 0,1,-3\n }\n}\n"
        "Model: 2, \"Model::Strip\", \"Mesh\" {\n" + scaling(mesh_scale) + "}\nModel: 3, \"Model::Rig\", \"Null\" {\n" + scaling(parent_scale) +
        "}\nDeformer: 4, \"Deformer::Skin\", \"Skin\" {\n}\n";
    std::string pose = "Pose: 5, \"Pose::Bind\", \"BindPose\" {\nPoseNode: {\n Node: 2\n Matrix: " + matrix(mesh_scale, 0) +
                       "}\nPoseNode: {\n Node: 3\n Matrix: " + matrix(1, 0) + "}\n";
    std::string links = "Connections: {\n C: \"OO\",1,2\n C: \"OO\",4,1\n";
    for (int i = 0; i < 3; ++i) {
        const std::string id = std::to_string(10 + i), cluster = std::to_string(20 + i);
        const int y = 100 + 100 * i;
        text += "Model: " + id + ", \"Model::J" + id + "\", \"LimbNode\" {\n Properties70: {\n P: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",0," +
                std::to_string(i == 0 ? 20 : 100) + ",0\n }\n}\nDeformer: " + cluster + ", \"SubDeformer::J\", \"Cluster\" {\n Indexes: *1 {\n a: " +
                std::to_string(i) + "\n }\n Weights: *1 {\n a: 1\n }\n TransformLink: " + matrix(1, y) + " Transform: " +
                matrix(mesh_scale, !coherent && i == 2 ? 0 : -y) + "}\n";
        pose += "PoseNode: {\n Node: " + id + "\n Matrix: " + matrix(1, i == 2 ? 500 : y) + "}\n";
        links += " C: \"OO\"," + id + "," + std::to_string(i == 0 ? 3 : 9 + i) + "\n C: \"OO\"," + cluster + ",4\n C: \"OO\"," + id + "," + cluster + "\n";
    }
    return text + pose + "}\nAnimationStack: 30, \"AnimStack::Walk\", \"\" {\n}\nAnimationLayer: 31, \"AnimLayer::L\", \"\" {\n}\n"
        "AnimationCurveNode: 32, \"AnimCurveNode::T\", \"\" {\n}\nAnimationCurve: 33, \"AnimCurve::Y\", \"\" {\n KeyTime: *2 {\n a: 0,46186158000\n }\n"
        " KeyValueFloat: *2 {\n a: " + std::to_string(first_y) + ",110\n }\n}\n}\n" + links +
        " C: \"OO\",31,30\n C: \"OO\",32,31\n C: \"OP\",32,10,\"Lcl Translation\"\n C: \"OP\",33,32,\"d|Y\"\n}\n";
}
}  // namespace

JAGE_TEST(fbx_ascii, the_first_colour_layer_follows_skin_weights_by_vertex_or_corner) {
    const std::string source = keyed_skin(1, 1, true, 100);
    const auto at = source.find(" PolygonVertexIndex:");
    if (at == std::string::npos) { JAGE_CHECK(false); return; }
    const auto layer = [](int slot, const std::string& mapping, bool indexed) {
        return " LayerElementColor: " + std::to_string(slot) + " {\n MappingInformationType: \"" + mapping +
               "\"\n ReferenceInformationType: \"" + (indexed ? "IndexToDirect" : "Direct") +
               "\"\n Colors: *12 {\n a: 1,0,0,0.25,0,1,0,0.5,0,0,1,0.75\n }\n" +
               (indexed ? " ColorIndex: *3 {\n a: 2,1,0\n }\n" : "") + "}\n";
    };
    for (const char* mapping : {"ByVertice", "ByControlPoint", "ByPolygonVertex"}) for (const bool indexed : {false, true}) {
        a::Model m;
        std::string error;
        auto text = source;
        text.insert(at, layer(0, mapping, indexed) + layer(1, mapping, !indexed));
        if (indexed && std::string_view(mapping) == "ByControlPoint") {
            text.replace(text.find("ColorIndex:"), 10, "ColorsIndex");
            text.replace(text.find("IndexToDirect"), 13, "Index");
        }
        JAGE_CHECK(load_fbx_text(text, m, error));
        JAGE_CHECK(std::count_if(m.issues.begin(), m.issues.end(), [](const auto& issue) { return issue.find("first layer") != std::string::npos; }) == 1);
        if (m.skins.size() != 1 || m.meshes.empty() || m.meshes.front().primitives.empty()) { JAGE_CHECK(false); return; }
        const auto& mesh = m.meshes.front().primitives.front();
        if (mesh.colors.size() != 3 || mesh.weights.size() != 12) { JAGE_CHECK(false); return; }
        JAGE_CHECK(mesh.colors[0].w == (indexed ? 0.75f : 0.25f) && mesh.colors[1].y == 1 && mesh.colors[2].w == (indexed ? 0.25f : 0.75f));
        JAGE_CHECK(mesh.colors[0].z == (indexed ? 1 : 0) && mesh.colors[2].x == (indexed ? 1 : 0));
    }
}

JAGE_TEST(fbx_ascii, coherent_cluster_offsets_follow_the_clip_instead_of_a_stale_pose) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fbx_text(keyed_skin(1, 1, true, 100), m, error));
    if (m.skins.size() != 1 || m.skins[0].inverse_bind.size() != 3 || m.clips.empty()) { JAGE_CHECK(false); return; }
    const auto& binds = m.skins[0].inverse_bind;
    JAGE_CHECK(std::fabs(binds[0].m[13] + 1.0f) < 1e-5f && std::fabs(binds[2].m[13] + 3.0f) < 1e-5f);
    const auto& keys = m.clips[0].channels.front().values;
    JAGE_CHECK(keys.size() == 6 && std::fabs(keys[4] + binds[0].m[13] - 0.1f) < 1e-5f);
}

JAGE_TEST(fbx_ascii, a_scaled_rig_keeps_the_mesh_scale_of_the_cluster) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fbx_text(keyed_skin(100, 2, true, 100), m, error));
    JAGE_CHECK(m.skins.size() == 1 && m.skins[0].inverse_bind.size() == 3 && m.skins[0].inverse_bind[0].m[0] == 100);
}

JAGE_TEST(fbx_ascii, one_bad_cluster_or_keys_at_rest_keep_the_rest_fallback) {
    for (bool valid : {false, true}) {
        a::Model m;
        std::string error;
        JAGE_CHECK(load_fbx_text(keyed_skin(1, 1, valid, valid ? 20 : 100), m, error));
        JAGE_CHECK(m.skins.size() == 1 && m.skins[0].inverse_bind.size() == 3 && std::fabs(m.skins[0].inverse_bind[0].m[13] + 0.2f) < 1e-5f);
    }
}

JAGE_TEST(fbx_ascii, a_mesh_is_named_after_its_node) {
    const std::string tri = "\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n";
    const std::string text =
        "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n"
        "\tGeometry: 100, \"Geometry::Part\", \"Mesh\" {\n" + tri +
        "\tGeometry: 101, \"Geometry::Part\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n"
        "\tGeometry: 102, \"Geometry::Decal\", \"Mesh\" {\n" + tri + "\tGeometry: 103, \"Geometry::Loose\", \"Mesh\" {\n" + tri + "\tGeometry: 104, \"Geometry::Same\", \"Mesh\" {\n" + tri +
        "\tModel: 200, \"Model::Part_LOD0\", \"Mesh\" {\n\t}\n\tModel: 201, \"Model::Part_LOD1\", \"Mesh\" {\n\t}\n\tModel: 202, \"Model::Decal\tB\", \"Mesh\" {\n\t}\n\tModel: 203, \"Model::Same\", \"Mesh\" {\n\t}\n}\n"
        "Connections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",101,201\n\tC: \"OO\",102,202\n\tC: \"OO\",104,203\n\tC: \"OO\",200,0\n\tC: \"OO\",201,0\n\tC: \"OO\",202,0\n\tC: \"OO\",203,0\n}\n";
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fbx_text(text, m, error));
    const a::MeshData *lod0 = mesh(m, "Part_LOD0"), *lod1 = mesh(m, "Part_LOD1");
    JAGE_CHECK(lod0 != nullptr && lod1 != nullptr && lod0->primitives[0].indices.size() == 3 && lod1->primitives[0].indices.size() == 6 && mesh(m, "Part") == nullptr);
    // the tab in a node's name is _; a geometry no node holds keeps its own name
    JAGE_CHECK(node(m, "Decal_B") != nullptr && mesh(m, "Decal_B") != nullptr && mesh(m, "Loose") != nullptr);
    // a node and geometry of one name keep the name and so the sub-asset id; the renamed ones are listed with their former name
    JAGE_CHECK(mesh(m, "Same") != nullptr && mesh(m, "Same")->primitives[0].name == "Same");
    using Renamed = std::vector<std::pair<std::string, std::string>>;
    JAGE_CHECK(m.renamed_meshes == (Renamed{{"Part", "Part_LOD0"}, {"Part", "Part_LOD1"}, {"Decal", "Decal_B"}}));
}

// Bug: two nodes of one name on different geometries (a Maya export with pCube1 under two parents) gave two meshes of one name, so
// their sub-asset ids and mesh derivations were one and the second renderer drew the first geometry without a word
JAGE_TEST(fbx_ascii, nodes_of_one_name_on_different_geometries_keep_their_meshes_apart) {
    const std::string text =
        "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nObjects:  {\n"
        "\tGeometry: 100, \"Geometry::Panel_A\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n"
        "\tGeometry: 101, \"Geometry::Panel_B\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n"
        "\tModel: 200, \"Model::Panel\", \"Mesh\" {\n\t}\n\tModel: 201, \"Model::Door\", \"Null\" {\n\t}\n\tModel: 202, \"Model::Panel\", \"Mesh\" {\n\t}\n}\n"
        "Connections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",101,202\n\tC: \"OO\",200,0\n\tC: \"OO\",201,0\n\tC: \"OO\",202,201\n}\n";
    struct Seen { std::vector<std::string> warnings; } seen;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Seen*>(user)->warnings.emplace_back(d.message); }, &seen);
    a::Model m;
    std::string error;
    const bool loaded = load_fbx_text(text, m, error);
    jage::test::install_sink();
    JAGE_CHECK(loaded && m.meshes.size() == 2);
    const a::MeshData *first = mesh(m, "Panel"), *second = mesh(m, "Panel 2");
    JAGE_CHECK(first != nullptr && second != nullptr && first->primitives[0].indices.size() == 3 && second->primitives[0].indices.size() == 6 && second->primitives[0].name == "Panel 2");
    // the node under Door draws its own geometry
    int under_door = -1;
    for (const a::NodeData& n : m.nodes) if (n.name == "Panel" && n.parent >= 0) under_door = n.mesh;
    JAGE_CHECK(under_door >= 0 && m.meshes[static_cast<std::size_t>(under_door)].name == "Panel 2");
    JAGE_CHECK(seen.warnings.size() == 1 && seen.warnings[0] == "fbx: 2 nodes named Panel hold different geometries: their meshes are Panel, Panel 2");
    using Renamed = std::vector<std::pair<std::string, std::string>>;
    JAGE_CHECK(m.renamed_meshes == (Renamed{{"Panel_A", "Panel"}, {"Panel_B", "Panel 2"}}));
}

// A take loops when it ends on its first pose unless its import setting says otherwise; the settings travel in the intermediate.
JAGE_TEST(model_db, a_take_loops_when_it_is_a_cycle_unless_its_import_setting_says_otherwise) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fixture("scene.glb", m, error) && m.clips.size() == 1);
    if (m.clips.size() != 1) { std::printf("    %s\n", error.c_str()); return; }
    const std::string take = m.clips[0].name;
    a::Model cycle = m;
    std::vector<std::string> warnings;
    a::apply_model_import_settings(cycle, a::ModelImportSettings{}, &warnings);
    JAGE_CHECK(a::take_is_cycle(cycle, cycle.clips[0]) && cycle.clips[0].settings.loop && warnings.empty());
    // the last key moved: no cycle, so the take plays once
    a::Model once = m;
    for (a::AnimationChannel& c : once.clips[0].channels) if (c.times.size() > 1 && c.interpolation == a::AnimationChannel::Interpolation::Linear && c.path == a::AnimationChannel::Path::Rotation) { c.values[c.values.size() - 4] += 0.5f; break; }
    a::apply_model_import_settings(once, a::ModelImportSettings{});
    JAGE_CHECK(!a::take_is_cycle(once, once.clips[0]) && !once.clips[0].settings.loop && once.clips[0].decision.reason.starts_with("plays once: its ends differ at "));
    std::printf("    edited take: %s\n", once.clips[0].decision.reason.c_str());
    // explicit settings win over the cycle; a take the file lacks is a warning
    js::Value v;
    js::ParseError pe;
    a::ModelImportSettings s;
    const std::string text = R"({"clips": {")" + take + R"(": {"loop": false, "loop_pose": true, "cycle_offset": 0.25, "speed": 0.5, "bake_height": true}, "Missing": {"loop": true}}})";
    JAGE_CHECK(js::parse(text, v, pe) && a::parse_model_import_settings(v, s, error) && s.takes.size() == 2);
    a::Model set = m;
    a::apply_model_import_settings(set, s, &warnings);
    const a::TakeSettings& ts = set.clips[0].settings;
    JAGE_CHECK(!ts.loop && ts.loop_pose && ts.cycle_offset == 0.25f && ts.speed == 0.5f && ts.bake_height && !ts.bake_xz);
    JAGE_CHECK(warnings.size() == 1 && warnings[0] == "the import settings name a take Missing the file does not have");
    a::Model back;
    JAGE_CHECK(a::deserialize_model(a::serialize_model(set), back) && back.clips.size() == 1 && !back.clips[0].settings.loop && back.clips[0].settings.speed == 0.5f && back.clips[0].settings.loop_pose);
    js::Object o;
    a::write_model_import_settings(s, o);
    const js::Value written(std::move(o));
    JAGE_CHECK(written.find("clips") != nullptr && written.find("clips")->find("Missing")->find("loop")->as_bool() && written.find("clips")->find(take)->find("speed")->as_double() == 0.5);
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"loop": "yes"}}})", v, pe) && !a::parse_model_import_settings(v, s, error) && error == "model import setting clips.Walk.loop takes auto, true or false");
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"spin": 1}}})", v, pe) && !a::parse_model_import_settings(v, s, error) && error.find("clips.Walk has no key spin") != std::string::npos);
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"speed": 0}}})", v, pe) && !a::parse_model_import_settings(v, s, error));
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"speed": -1}}})", v, pe) && !a::parse_model_import_settings(v, s, error) && error == "model import setting clips.Walk.speed is no number above 0 and up to 100");
}

JAGE_TEST(model_db, a_model_rate_can_be_overridden_or_reset_to_the_source_per_take) {
    js::Value v;
    js::ParseError pe;
    a::ModelImportSettings s;
    std::string error;
    const auto parse = [&](const std::string& text) {
        return js::parse(text, v, pe) && a::parse_model_import_settings(v, s, error);
    };
    JAGE_CHECK(parse(R"({"sample_rate":48,"clips":{"First":{"sample_rate":0},"Second":{"sample_rate":240},"Third":{"loop":true}}})"));
    js::Object out;
    a::write_model_import_settings(s, out);
    const js::Value written(std::move(out));
    JAGE_CHECK(written.find("sample_rate") && written.find("sample_rate")->as_int() == 48);
    JAGE_CHECK(a::parse_model_import_settings(written, s, error));
    a::Model m;
    for (const char* name : {"First", "Second", "Third"}) m.clips.emplace_back().name = name;
    a::apply_model_import_settings(m, s);
    a::Model back;
    JAGE_CHECK(a::deserialize_model(a::serialize_model(m), back) && back.clips.size() == 3);
    if (back.clips.size() != 3) return;
    JAGE_CHECK(back.clips[0].settings.sample_rate == 0 && back.clips[1].settings.sample_rate == 240);
    JAGE_CHECK(!back.clips[2].settings.sample_rate && back.clips[2].settings.model_sample_rate == 48);
    for (const std::string value : {"-1", "241", "30.5", "true", "\"60\""}) {
        JAGE_CHECK(!parse("{\"sample_rate\":" + value + "}") && error.find("sample_rate") != std::string::npos);
        JAGE_CHECK(!parse("{\"clips\":{\"Turn\":{\"sample_rate\":" + value + "}}}") && error.find("clips.Turn.sample_rate") != std::string::npos);
    }
}

// The contacts setting and a take's markers: read, written back, carried in the intermediate, absent when nothing was set, refused by name.
JAGE_TEST(model_db, a_model_says_how_its_takes_keep_contacts_and_carries_their_markers) {
    a::Model m;
    m.nodes.resize(1);
    m.nodes[0].name = "Hips";
    a::ClipData walk;
    walk.name = "Walk";
    walk.duration = 1;
    a::AnimationChannel bob;
    bob.node = 0;
    bob.times = {0, 1};
    bob.values = {0, 1, 0, 0, 1, 0};
    walk.channels.push_back(bob);
    m.clips.push_back(walk);
    js::Value v;
    js::ParseError pe;
    a::ModelImportSettings s;
    std::string error;
    JAGE_CHECK(js::parse("{}", v, pe) && a::parse_model_import_settings(v, s, error) && s.contacts == a::ModelContacts::Off);
    const std::string plain = std::string(reinterpret_cast<const char*>(a::serialize_model(m).data()), a::serialize_model(m).size());
    JAGE_CHECK(plain.find("contacts") == std::string::npos && plain.find("markers") == std::string::npos);

    JAGE_CHECK(js::parse(R"({"contacts": "solve", "clips": {"Walk": {"markers": [{"time": 0.1, "name": "plant.L"}, {"time": 0.6, "name": "lift.L"}]}}})", v, pe) && a::parse_model_import_settings(v, s, error));
    JAGE_CHECK(s.contacts == a::ModelContacts::Solve && s.takes.size() == 1);
    a::Model set = m;
    a::apply_model_import_settings(set, s, nullptr);
    a::Model back;
    JAGE_CHECK(a::deserialize_model(a::serialize_model(set), back) && back.clips.size() == 1);
    JAGE_CHECK(back.clips.size() == 1 && back.clips[0].settings.markers.size() == 2 && back.clips[0].settings.markers[1].name == "lift.L" && back.clips[0].settings.markers[1].time == 0.6f);
    js::Object o;
    a::write_model_import_settings(s, o);
    const js::Value written(std::move(o));
    JAGE_CHECK(written.find("contacts") != nullptr && written.find("contacts")->as_string() == "solve" && written.find("clips")->find("Walk")->find("markers")->as_array().size() == 2);

    // a take's own answer goes before the model's, and is written only where it was given
    a::ModelImportSettings one;
    JAGE_CHECK(js::parse(R"({"contacts": "solve", "clips": {"Walk": {"contacts": "off"}, "Run": {"loop": true}}})", v, pe) && a::parse_model_import_settings(v, one, error));
    JAGE_CHECK(a::contacts_of_take(one, "Walk") == a::ModelContacts::Off && a::contacts_of_take(one, "Run") == a::ModelContacts::Solve && a::contacts_of_take(one, "Turn") == a::ModelContacts::Solve);
    js::Object again;
    a::write_model_import_settings(one, again);
    const js::Value both(std::move(again));
    JAGE_CHECK(both.find("clips")->find("Walk")->find("contacts")->as_string() == "off" && both.find("clips")->find("Run")->find("contacts") == nullptr);
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"contacts": "maybe"}}})", v, pe) && !a::parse_model_import_settings(v, one, error) && error.find("clips.Walk.contacts") != std::string::npos);
    JAGE_CHECK(js::parse(R"({"contacts": "sometimes"})", v, pe) && !a::parse_model_import_settings(v, s, error) && error.find("contacts") != std::string::npos && error.find("solve") != std::string::npos);
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"markers": [{"time": -1, "name": "plant.L"}]}}})", v, pe) && !a::parse_model_import_settings(v, s, error) && error.find("Walk") != std::string::npos);
    std::string many = R"({"clips": {"Walk": {"markers": [)";
    for (int i = 0; i < 4097; ++i) many += std::string(i ? "," : "") + R"({"time": 0, "name": "a"})";
    JAGE_CHECK(js::parse(many + "]}}}", v, pe) && !a::parse_model_import_settings(v, s, error));
}

// A walk that travels: its ends match except the root's translation, so auto loops it; by default the travel is removed, root_motion keeps it.
JAGE_TEST(model_db, a_travelling_take_loops_in_place_unless_it_keeps_its_root_motion) {
    a::Model m;
    m.nodes.resize(2);
    m.nodes[0].name = "Hips";
    m.nodes[0].children = {1};
    m.nodes[1].name = "Leg";
    m.nodes[1].parent = 0;
    a::ClipData walk;
    walk.name = "Walk";
    walk.duration = 1;
    a::AnimationChannel travel;
    travel.node = 0;
    travel.times = {0, 0.5f, 1};
    travel.values = {0, 1, 0, 0, 1.1f, 0.6f, 0, 1, 1.2f};
    a::AnimationChannel swing;
    swing.node = 1;
    swing.path = a::AnimationChannel::Path::Rotation;
    swing.times = {0, 0.5f, 1};
    swing.values = {0, 0, 0, 1, 0.3826834f, 0, 0, 0.9238795f, 0, 0, 0, 1};
    walk.channels = {travel, swing};
    m.clips = {walk};
    JAGE_CHECK(a::take_root(m, m.clips[0]) == 0 && a::take_is_cycle(m, m.clips[0]));
    a::Model in_place = m;
    a::apply_model_import_settings(in_place, a::ModelImportSettings{});
    const a::ClipData& c = in_place.clips[0];
    const std::vector<float>& t = c.channels[0].values;
    std::printf("    %s\n", c.decision.reason.c_str());
    JAGE_CHECK(c.settings.loop && c.decision.travel_removed && std::fabs(c.decision.travel.z - 1.2f) < 1e-6f);
    JAGE_CHECK(c.decision.reason == "loops: its ends match except the root, Hips travels 1.200 m; the travel is removed (in place)");
    JAGE_CHECK(std::fabs(t[6] - t[0]) < 1e-6f && std::fabs(t[8] - t[2]) < 1e-6f && std::fabs(t[4] - 1.1f) < 1e-6f && std::fabs(t[5] - 0.0f) < 1e-6f);
    js::Value v;
    js::ParseError pe;
    a::ModelImportSettings s;
    std::string error;
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"root_travel": "root_motion"}}})", v, pe) && a::parse_model_import_settings(v, s, error));
    a::Model kept = m;
    a::apply_model_import_settings(kept, s);
    JAGE_CHECK(kept.clips[0].settings.loop && kept.clips[0].settings.root_motion && !kept.clips[0].decision.travel_removed && kept.clips[0].channels[0].values == m.clips[0].channels[0].values);
    JAGE_CHECK(kept.clips[0].decision.reason == "loops: its ends match except the root, Hips travels 1.200 m; the travel stays for root motion");
    // the decision survives the intermediate; a take that only moves its root compares that move
    a::Model back;
    JAGE_CHECK(a::deserialize_model(a::serialize_model(in_place), back) && back.clips[0].decision.reason == c.decision.reason && back.clips[0].decision.travel_removed);
    a::Model slide = m;
    slide.clips[0].channels.pop_back();
    a::apply_model_import_settings(slide, a::ModelImportSettings{});
    JAGE_CHECK(!slide.clips[0].settings.loop && slide.clips[0].decision.reason == "plays once: its ends differ at Hips translation");
    JAGE_CHECK(js::parse(R"({"clips": {"Walk": {"root_travel": "drift"}}})", v, pe) && !a::parse_model_import_settings(v, s, error) && error == "model import setting clips.Walk.root_travel is in_place or root_motion");
}
// A take on a shared timeline: its clip starts at the stack's LocalStart and lasts to its LocalStop, keys outside left out.
JAGE_TEST(fbx_ascii, a_take_plays_its_span_of_the_files_timeline) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/scene_ascii.fbx"), text));
    a::Model base;
    JAGE_CHECK(load_fbx_text(text, base, error) && base.clips.size() == 1);
    if (base.clips.size() != 1) return;
    // every key two seconds later, as the second take of a file whose first ends at 2 s
    constexpr std::int64_t kSecond = 46186158000;
    std::string moved;
    std::size_t at = 0;
    for (std::size_t k; (k = text.find("KeyTime: *", at)) != std::string::npos;) {
        const std::size_t a0 = text.find("a: ", k) + 3, a1 = text.find('\n', a0);
        moved += text.substr(at, a0 - at);
        std::string list;
        for (std::size_t i = a0; i < a1;) {
            const std::size_t j = std::min(text.find(',', i), a1);
            std::int64_t v = 0;
            (void)std::from_chars(text.data() + i, text.data() + j, v);
            list += (list.empty() ? "" : ",") + std::to_string(v + 2 * kSecond);
            i = j + 1;
        }
        moved += list;
        at = a1;
    }
    moved += text.substr(at);
    const auto with_span = [&](std::int64_t from, std::int64_t to) {
        std::string t = moved;
        const std::string stop = "P: \"LocalStop\", \"KTime\", \"Time\", \"\", 46186158000";
        const std::size_t i = t.find(stop);
        JAGE_CHECK(i != std::string::npos);
        if (i != std::string::npos) t.replace(i, stop.size(), "P: \"LocalStart\", \"KTime\", \"Time\", \"\", " + std::to_string(from) + "\n\t\t\tP: \"LocalStop\", \"KTime\", \"Time\", \"\", " + std::to_string(to));
        return t;
    };
    a::Model whole, half;
    JAGE_CHECK(load_fbx_text(with_span(2 * kSecond, 3 * kSecond), whole, error) && whole.clips.size() == 1);
    JAGE_CHECK(load_fbx_text(with_span(2 * kSecond, 2 * kSecond + kSecond / 2), half, error) && half.clips.size() == 1);
    if (whole.clips.size() != 1 || half.clips.size() != 1) return;
    std::printf("    lengths: %.3f s on its own timeline, %.3f s two seconds on, %.3f s for half the span\n", static_cast<double>(base.clips[0].duration), static_cast<double>(whole.clips[0].duration), static_cast<double>(half.clips[0].duration));
    JAGE_CHECK(std::fabs(whole.clips[0].duration - base.clips[0].duration) < 1e-5f && std::fabs(half.clips[0].duration - 0.5f) < 1e-5f);
    bool same = whole.clips[0].channels.size() == base.clips[0].channels.size(), inside = true;
    for (std::size_t c = 0; same && c < base.clips[0].channels.size(); ++c) {
        const a::AnimationChannel &x = base.clips[0].channels[c], &y = whole.clips[0].channels[c];
        same = x.times.size() == y.times.size() && x.values.size() == y.values.size();
        for (std::size_t i = 0; same && i < x.times.size(); ++i) same = std::fabs(x.times[i] - y.times[i]) < 1e-5f;
        for (std::size_t i = 0; same && i < x.values.size(); ++i) same = std::fabs(x.values[i] - y.values[i]) < 1e-4f;
    }
    for (const a::AnimationChannel& ch : half.clips[0].channels) inside = inside && !ch.times.empty() && ch.times.front() == 0 && std::fabs(ch.times.back() - 0.5f) < 1e-5f;
    JAGE_CHECK(same && inside);
    // a span from between two keys to between two keys: every channel covers it, its ends the mix of their neighbours
    const auto value_at = [](const a::AnimationChannel& ch, float t, std::size_t c) {
        const std::size_t n = ch.path == a::AnimationChannel::Path::Rotation ? 4 : 3;
        std::size_t i = 0;
        while (i + 1 < ch.times.size() && ch.times[i + 1] <= t) ++i;
        if (i + 1 >= ch.times.size()) return ch.values[i * n + c];
        const float f = (t - ch.times[i]) / (ch.times[i + 1] - ch.times[i]);
        if (n == 3) return ch.values[i * n + c] + (ch.values[(i + 1) * n + c] - ch.values[i * n + c]) * f;
        float q[4], len = 0, dot = 0;
        for (std::size_t k = 0; k < 4; ++k) dot += ch.values[i * 4 + k] * ch.values[(i + 1) * 4 + k];
        for (std::size_t k = 0; k < 4; ++k) { const float b = dot < 0 ? -ch.values[(i + 1) * 4 + k] : ch.values[(i + 1) * 4 + k]; q[k] = ch.values[i * 4 + k] + (b - ch.values[i * 4 + k]) * f; len += q[k] * q[k]; }
        return q[c] / std::sqrt(len);
    };
    a::Model between;
    const std::int64_t from = 2 * kSecond + kSecond / 48, to = 2 * kSecond + kSecond * 51 / 100;
    JAGE_CHECK(load_fbx_text(with_span(from, to), between, error) && between.clips.size() == 1);
    if (between.clips.size() != 1) return;
    const float t0 = static_cast<float>(1.0 / 48.0), t1 = 0.51f, length = t1 - t0;
    bool covered = std::fabs(between.clips[0].duration - length) < 1e-5f, mixed = between.clips[0].channels.size() == base.clips[0].channels.size();
    for (std::size_t c = 0; mixed && c < base.clips[0].channels.size(); ++c) {
        const a::AnimationChannel &x = base.clips[0].channels[c], &y = between.clips[0].channels[c];
        covered = covered && y.times.front() == 0 && std::fabs(y.times.back() - length) < 1e-5f;
        const std::size_t n = y.path == a::AnimationChannel::Path::Rotation ? 4 : 3;
        for (std::size_t k = 0; k < n; ++k) mixed = mixed && std::fabs(y.values[k] - value_at(x, t0, k)) < 1e-4f && std::fabs(y.values[y.values.size() - n + k] - value_at(x, t1, k)) < 1e-4f;
    }
    std::printf("    a span between keys: %.4f s, every channel over it %s, its ends the mix of their neighbours %s\n", static_cast<double>(between.clips[0].duration), covered ? "yes" : "no", mixed ? "yes" : "no");
    JAGE_CHECK(covered && mixed);
    // the span from the Takes entry when the stack names none
    std::string from_takes = moved;
    const std::string stop_line = "\t\t\tP: \"LocalStop\", \"KTime\", \"Time\", \"\", 46186158000\n";
    const std::size_t sl = from_takes.find(stop_line);
    JAGE_CHECK(sl != std::string::npos);
    if (sl != std::string::npos) from_takes.erase(sl, stop_line.size());
    const std::string local_time = "LocalTime: 0, 46186158000";
    const std::size_t lt = from_takes.find(local_time);
    JAGE_CHECK(lt != std::string::npos);
    if (lt != std::string::npos) from_takes.replace(lt, local_time.size(), "LocalTime: " + std::to_string(2 * kSecond) + ", " + std::to_string(3 * kSecond));
    a::Model taken;
    JAGE_CHECK(load_fbx_text(from_takes, taken, error) && taken.clips.size() == 1 && std::fabs(taken.clips[0].duration - 1.0f) < 1e-5f);
    // no span: a stop before the start plays the keys where they lie; keys all past the span hold their first value over it
    a::Model reversed, outside;
    JAGE_CHECK(load_fbx_text(with_span(3 * kSecond, 2 * kSecond), reversed, error) && reversed.clips.size() == 1 && std::fabs(reversed.clips[0].duration - 3.0f) < 1e-5f);
    JAGE_CHECK(load_fbx_text(with_span(0, kSecond), outside, error) && outside.clips.size() == 1 && std::fabs(outside.clips[0].duration - 1.0f) < 1e-5f);
    bool held = !outside.clips.empty();
    for (const a::AnimationChannel& ch : outside.clips[0].channels) {
        const std::size_t n = ch.path == a::AnimationChannel::Path::Rotation ? 4 : 3;
        held = held && ch.times.size() == 2 && ch.times[1] == 1.0f;
        for (std::size_t k = 0; held && k < n; ++k) held = ch.values[k] == ch.values[n + k];
    }
    JAGE_CHECK(held);
    // a constant key (KeyAttrFlags 0x2) holds its value to the next key, also at a sampled end
    std::string stepped = with_span(from, to);
    const std::size_t many = stepped.find("KeyTime: *25");
    const std::size_t flags = many != std::string::npos ? stepped.find("KeyAttrFlags: *1 {\n\t\t\ta: ", many) : std::string::npos;
    JAGE_CHECK(flags != std::string::npos);
    if (flags == std::string::npos) return;
    const std::size_t v0 = flags + std::string("KeyAttrFlags: *1 {\n\t\t\ta: ").size(), v1 = stepped.find('\n', v0);
    std::int64_t bits = 0;
    (void)std::from_chars(stepped.data() + v0, stepped.data() + v1, bits);
    stepped.replace(v0, v1 - v0, std::to_string((bits & ~std::int64_t{0xE}) | 0x2));
    a::Model step;
    JAGE_CHECK(load_fbx_text(stepped, step, error) && step.clips.size() == 1);
    bool holds = false;
    for (std::size_t c = 0; c < step.clips[0].channels.size() && c < base.clips[0].channels.size(); ++c) {
        const a::AnimationChannel &x = base.clips[0].channels[c], &y = step.clips[0].channels[c];
        if (x.times.size() != 25) continue;
        holds = true;
        const std::size_t n = y.path == a::AnimationChannel::Path::Rotation ? 4 : 3;
        for (std::size_t k = 0; k < n; ++k) holds = holds && std::fabs(y.values[k] - x.values[k]) < 1e-5f;
    }
    JAGE_CHECK(holds);
}

namespace {
std::string texture_of(const std::shared_ptr<const a::AssetRecord>& r) {
    const jage::core::json::Value* t = r != nullptr ? r->metadata.find("textures") : nullptr;
    return t != nullptr && t->type() == jage::core::json::Type::Array && !t->as_array().empty() ? t->as_array()[0].find("file")->as_string() : std::string("?");
}
std::string base64(const std::vector<std::uint8_t>& b) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (std::size_t i = 0; i < b.size(); i += 3) {
        const std::uint32_t v = (static_cast<std::uint32_t>(b[i]) << 16) | (i + 1 < b.size() ? static_cast<std::uint32_t>(b[i + 1]) << 8 : 0u) | (i + 2 < b.size() ? b[i + 2] : 0u);
        o += k[(v >> 18) & 63]; o += k[(v >> 12) & 63]; o += i + 1 < b.size() ? k[(v >> 6) & 63] : '='; o += i + 2 < b.size() ? k[v & 63] : '=';
    }
    return o;
}
}  // namespace

JAGE_TEST(model_db, nearest_case_match_beats_separator_and_distant_case_matches) {
    const jage::test::TempDir tmp("jage-model-case");
    const std::vector<std::string> recorded{"albedo_map.png"};
    for (const char* folder : {"models/images", "shared"}) JAGE_CHECK(p::create_directories(p::join(tmp.path(), folder)));
    for (const char* file : {"models/images/Albedo_map.png", "shared/ALBEDO_MAP.PNG", "models/albedo-map.png"})
        JAGE_CHECK(p::write_text(p::join(tmp.path(), file), "image"));
    JAGE_CHECK(a::find_model_image(tmp.path(), "models/scene.fbx", recorded) == "models/images/Albedo_map.png");
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "albedo_map.png"), "image"));
    JAGE_CHECK(a::find_model_image(tmp.path(), "models/scene.fbx", recorded) == "albedo_map.png");
}

JAGE_TEST(model_db, loose_texture_names_must_be_unique_and_report_every_candidate) {
    jage::jobs::start();
    std::vector<std::uint8_t> fbx, png;
    const auto model = p::join(fixtures(), "model");
    JAGE_CHECK(p::read_file(p::join(model, "scene.fbx"), fbx));
    JAGE_CHECK(p::read_file(p::join(model, "crate_albedo.png"), png));
    for (int count : {0, 1, 2}) {
        const jage::test::TempDir tmp("model-spelling", false);
        const auto dir = p::join(tmp.path(), "assets");
        const std::string first = count == 0 ? "CRATE_Albedo.png" : "CRATE-Albedo.png";
        const std::string other = "maps/crate-albedo.png";
        JAGE_CHECK(p::create_directories(p::join(dir, "maps")));
        JAGE_CHECK(p::write_file(p::join(dir, "scene.fbx"), fbx));
        JAGE_CHECK(p::write_file(p::join(dir, first), png));
        if (count == 2) JAGE_CHECK(p::write_file(p::join(dir, other), png));
        a::Database db(tmp.path());
        JAGE_CHECK(db.open());
        db.scan();
        const auto record = db.find_path("scene.fbx");
        const auto expected = count == 2 ? std::string{} : first;
        JAGE_CHECK(record && texture_of(record) == expected);
        jage::core::Sha256 identity;
        JAGE_CHECK(a::model_texture_identity(db, "scene.fbx#color:scene.fbm/crate_albedo.png", identity) == (count != 2));
        JAGE_CHECK(a::model_image_file(db, "scene.fbx", "scene.fbm/crate_albedo.png") == expected);
        if (count == 0) { JAGE_CHECK(db.issues().empty()); continue; }
        const auto issues = db.issues();
        JAGE_CHECK(issues.size() == 1);
        if (!issues.empty()) {
            const auto& reason = issues.front().reason;
            JAGE_CHECK(reason.find(first) != std::string::npos);
            JAGE_CHECK(reason.find(count == 2 ? other : "using") != std::string::npos);
        }
        if (count == 2) {
            JAGE_CHECK(p::rename(p::join(dir, other), p::join(dir, "maps/different.png")));
            db.scan();
            JAGE_CHECK(texture_of(db.find_path("scene.fbx")) == first);
        }
    }
    jage::jobs::stop();
}

// An FBX's texture (recorded as scene.fbm/crate_albedo.png with the authoring machine's absolute FileName) is found beside the model,
// in its Textures folder, by name elsewhere in assets/ (the nearest folder first), or embedded as the file's Video Content; one not found is an issue of the model.
JAGE_TEST(model_db, fbx_textures_are_found_where_artists_keep_them_and_a_missing_one_is_an_issue) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_textures("assets-model-textures", false);
    const std::string& root = root_tmp_textures.path();
    std::vector<std::uint8_t> fbx, ascii, png;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "model"), "scene.fbx"), fbx) && p::read_file(p::join(p::join(fixtures(), "model"), "scene_ascii.fbx"), ascii) && p::read_file(p::join(p::join(fixtures(), "model"), "crate_albedo.png"), png));
    const auto put = [&](const std::string& rel, const std::vector<std::uint8_t>& bytes) { JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(p::join(root, "assets"), rel)))) && p::write_file(p::join(p::join(root, "assets"), rel), bytes)); };
    put("beside/scene.fbx", fbx);
    put("beside/crate_albedo.png", png);
    put("folder/scene.fbx", fbx);
    put("folder/Textures/crate_albedo.png", png);
    put("shared/models/scene.fbx", fbx);
    put("shared/maps/crate_albedo.png", png);
    put("cased/scene.fbx", fbx);
    put("cased/Textures/CRATE_Albedo.png", png);
    put("fbm/scene.fbx", fbx);
    put("fbm/scene.fbm/crate_albedo.png", png);
    // the ASCII twin with the image as its Video's Content, as an exporter that embeds media writes it
    std::string text(ascii.begin(), ascii.end());
    const std::size_t video = text.find("\tVideo: 919354061");
    const std::size_t close = video == std::string::npos ? std::string::npos : text.find("\t\tRelativeFilename:", video);
    JAGE_CHECK(close != std::string::npos);
    if (close != std::string::npos) text.insert(close, "\t\tContent: , \"" + base64(png) + "\"\n");
    put("embedded/scene_ascii.fbx", std::vector<std::uint8_t>(text.begin(), text.end()));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(texture_of(db.find_path("beside/scene.fbx")) == "beside/crate_albedo.png");
        JAGE_CHECK(texture_of(db.find_path("folder/scene.fbx")) == "folder/Textures/crate_albedo.png");
        JAGE_CHECK(texture_of(db.find_path("shared/models/scene.fbx")) == "shared/maps/crate_albedo.png");
        JAGE_CHECK(texture_of(db.find_path("embedded/scene_ascii.fbx")) == "embedded:scene.fbm/crate_albedo.png");
        // an exporter's .fbm folder holds a texture item of its own; an embedded image is a sub-asset of its model
        const std::shared_ptr<const a::AssetRecord> fbm = db.find_path("fbm/scene.fbm/crate_albedo.png"), emb = db.find_path("embedded/scene_ascii.fbx");
        JAGE_CHECK(texture_of(db.find_path("fbm/scene.fbx")) == "fbm/scene.fbm/crate_albedo.png" && fbm != nullptr && fbm->kind == a::Kind::Texture);
        JAGE_CHECK(emb != nullptr && std::ranges::any_of(emb->subassets, [](const a::SubAsset& s) { return s.name == "texture:scene.fbm/crate_albedo.png"; }));
        // the build asks by the recorded name and gets the file the import found
        JAGE_CHECK(a::model_image_file(db, "shared/models/scene.fbx", "scene.fbm/crate_albedo.png") == "shared/maps/crate_albedo.png");
        JAGE_CHECK(texture_of(db.find_path("cased/scene.fbx")) == "cased/Textures/CRATE_Albedo.png");
        const std::shared_ptr<const a::AssetRecord> shared = db.find_path("shared/models/scene.fbx");
        const jage::core::json::Value* t = shared != nullptr ? shared->metadata.find("textures") : nullptr;
        JAGE_CHECK(t != nullptr && !t->as_array().empty() && t->as_array()[0].find("found_by_name") != nullptr && t->as_array()[0].find("found_by_name")->as_string() == "shared/maps");
        JAGE_CHECK(db.issues().empty());
        // the material's image loads from where it was found (the renderer's path) and from the embedded bytes
        for (const char* model : {"shared/models/scene.fbx", "embedded/scene_ascii.fbx"}) {
            const std::shared_ptr<const a::AssetRecord> r = db.find_path(model);
            std::vector<std::uint8_t> inter;
            a::Model m;
            JAGE_CHECK(r != nullptr && p::read_file(p::join(r->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m) && !m.materials.empty());
            a::Image img;
            std::string error;
            if (r != nullptr && !m.materials.empty()) JAGE_CHECK(a::load_model_texture(db, std::string(model) + "#color:" + m.materials[0].base_color_texture.image, img, error) && img.width > 0);
            if (!error.empty()) std::printf("    %s: %s\n", model, error.c_str());
        }
    }
    // nowhere: an issue of the model that names where the import looked and what to do
    (void)p::remove_directory(root);
    put("animals/scene.fbx", fbx);
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const std::shared_ptr<const a::AssetRecord> r = db.find_path("animals/scene.fbx");
    JAGE_CHECK(r != nullptr && r->imported && texture_of(r).empty());
    JAGE_CHECK(db.issues().size() == 1);
    if (!db.issues().empty()) {
        std::printf("    %s\n", db.issues()[0].reason.c_str());
        JAGE_CHECK(db.issues()[0].reason.find("animals/scene.fbm/crate_albedo.png") != std::string::npos && db.issues()[0].reason.find("animals/Textures") != std::string::npos);
    }
    // the file put beside the model imports it again and the issue goes
    put("animals/crate_albedo.png", png);
    db.scan();
    JAGE_CHECK(texture_of(db.find_path("animals/scene.fbx")) == "animals/crate_albedo.png" && db.issues().empty());
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

namespace {
// a triangle (0,0,0), (100,0,0), (0,0,100) on a node at (0,0,100), in centimetres, under the given GlobalSettings
std::string axes_fbx(const std::string& global) {
    return "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nGlobalSettings:  {\n\tProperties70:  {\n" + global + "\t}\n}\n"
           "Objects:  {\n\tGeometry: 100, \"Geometry::Tri\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,100,0,0,0,0,100\n\t\t}\n"
           "\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n\t}\n"
           "\tModel: 200, \"Model::Tri\", \"Mesh\" {\n\t\tProperties70:  {\n\t\t\tP: \"Lcl Translation\", \"Lcl Translation\", \"\", \"A\",0,0,100\n\t\t}\n\t}\n}\n"
           "Connections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",200,0\n}\n";
}
std::string axes_props(int up, int up_sign, int front, int front_sign, int coord, int coord_sign) {
    std::string o;
    const std::pair<const char*, int> v[] = {{"UpAxis", up}, {"UpAxisSign", up_sign}, {"FrontAxis", front}, {"FrontAxisSign", front_sign}, {"CoordAxis", coord}, {"CoordAxisSign", coord_sign}};
    for (const auto& [k, x] : v) o += std::string("\t\tP: \"") + k + "\", \"int\", \"Integer\", \"\"," + std::to_string(x) + "\n";
    return o;
}
a::Vec3 rotate(const a::Vec4& q, const a::Vec3& v) {
    const a::Vec3 u{q.x, q.y, q.z};
    const auto cross = [](const a::Vec3& a, const a::Vec3& b) { return a::Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const a::Vec3 t = cross(u, v), t2{2 * t.x, 2 * t.y, 2 * t.z};
    const a::Vec3 c = cross(u, t2);
    return a::Vec3{v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}
// the triangle's corners in world space (one node, scale 1) in vertex order and its face normal by its winding
struct Placed { a::Vec3 corner[3]; a::Vec3 normal; a::Vec4 rotation; };
bool place(const std::string& global, const char* settings, Placed& out) {
    a::Model m;
    std::string error;
    js::Value v;
    js::ParseError pe;
    a::ModelImportSettings s;
    if (!load_fbx_text(axes_fbx(global), m, error) || !js::parse(settings, v, pe) || !a::parse_model_import_settings(v, s, error)) { std::printf("    %s\n", error.c_str()); return false; }
    a::apply_model_import_settings(m, s);
    if (m.nodes.size() != 1 || m.meshes.size() != 1 || m.meshes[0].primitives[0].indices.size() != 3) return false;
    const a::MeshPrimitive& p = m.meshes[0].primitives[0];
    const a::NodeData& n = m.nodes[0];
    if (p.positions.size() != 3) return false;
    out.rotation = n.rotation;
    for (std::size_t i = 0; i < 3; ++i) {
        const a::Vec3 r = rotate(n.rotation, p.positions[i]);
        out.corner[i] = a::Vec3{r.x + n.translation.x, r.y + n.translation.y, r.z + n.translation.z};
    }
    const a::Vec3& c0 = out.corner[p.indices[0]];
    const a::Vec3& c1 = out.corner[p.indices[1]];
    const a::Vec3& c2 = out.corner[p.indices[2]];
    const a::Vec3 e1{c1.x - c0.x, c1.y - c0.y, c1.z - c0.z};
    const a::Vec3 e2{c2.x - c0.x, c2.y - c0.y, c2.z - c0.z};
    const a::Vec3 c{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
    const float len = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
    out.normal = a::Vec3{c.x / len, c.y / len, c.z / len};
    return true;
}
bool at(const a::Vec3& v, float x, float y, float z, float eps = 1e-4f) { return near(v.x, x, eps) && near(v.y, y, eps) && near(v.z, z, eps); }
}  // namespace

// Bug: the FBX loader ignored GlobalSettings' axes, so a Z-up file (Max, Maya Z-up) lay on its back. The declared up, front and
// coord axes convert into +Y up, +Z front, baked into every node, vertex, skin and key; a left-handed file mirrored, its winding turned.
JAGE_TEST(fbx, declared_up_and_front_axes_convert_into_jages_space) {
    Placed t;
    // Y up, +Z front (the default): as stored, the far corner at z 2 m
    JAGE_CHECK(place(axes_props(1, 1, 2, 1, 0, 1), "{}", t) && at(t.corner[2], 0, 0, 2) && at(t.normal, 0, -1, 0));
    // Z up, -Y front: the corner the file puts up is up, the face that looked down -Y looks to +Z
    JAGE_CHECK(place(axes_props(2, 1, 1, -1, 0, 1), "{}", t) && at(t.corner[2], 0, 2, 0) && at(t.corner[1], 1, 1, 0) && at(t.normal, 0, 0, 1) && near(t.rotation.w, 1));
    // left-handed (-X coord): mirrored in x, the face keeps looking where it looked
    JAGE_CHECK(place(axes_props(1, 1, 2, 1, 0, -1), "{}", t) && at(t.corner[1], -1, 0, 1) && at(t.normal, 0, -1, 0));
    // a file whose axes repeat one axis is refused by model_axes_of and imports as stored
    a::Model bad;
    std::string error;
    a::ModelAxes axes;
    JAGE_CHECK(load_fbx_text(axes_fbx(axes_props(1, 1, 1, 1, 0, 1)), bad, error) && !a::model_axes_of(bad, a::ModelAxesMode::File, axes) && a::model_axes_of(bad, a::ModelAxesMode::ZUp, axes));
    // every node's keys and the inverse binds change basis, so the root keeps no turn; a mirror reaches the skins and the rotation keys
    a::Model m;
    m.nodes.resize(2);
    m.nodes[1].parent = 0;
    m.nodes[0].children = {1};
    m.nodes[1].translation = a::Vec3{0, 0, 1};
    a::SkinData skin;
    skin.joints = {1};
    skin.inverse_bind.resize(1);
    skin.inverse_bind[0].m[12] = 1; skin.inverse_bind[0].m[13] = 2; skin.inverse_bind[0].m[14] = 3;
    m.skins.push_back(skin);
    a::ClipData clip;
    a::AnimationChannel tr, rot, child;
    tr.node = 0; tr.times = {0}; tr.values = {0, 0, 1};
    rot.node = 0; rot.path = a::AnimationChannel::Path::Rotation; rot.times = {0}; rot.values = {0, 0, 0, 1};
    child.node = 1; child.times = {0}; child.values = {0, 0, 1};
    clip.channels = {tr, rot, child};
    m.clips.push_back(clip);
    a::Model z = m;
    a::convert_model_space(z, a::ModelAxes{2, 1, 1, -1, 0, 1}, 1.0);
    const std::vector<float>& zt = z.clips[0].channels[0].values;
    const std::vector<float>& zr = z.clips[0].channels[1].values;
    JAGE_CHECK(near(zt[1], 1) && near(zt[2], 0) && near(zr[0], 0) && near(zr[3], 1));
    JAGE_CHECK(near(z.clips[0].channels[2].values[1], 1) && at(z.nodes[1].translation, 0, 1, 0) && near(z.skins[0].inverse_bind[0].m[13], 3) && near(z.skins[0].inverse_bind[0].m[14], -2));
    a::Model mirror = m;
    a::convert_model_space(mirror, a::ModelAxes{1, 1, 2, 1, 0, -1}, 2.0);
    JAGE_CHECK(near(mirror.skins[0].inverse_bind[0].m[12], -2) && near(mirror.skins[0].inverse_bind[0].m[13], 4) && near(mirror.clips[0].channels[2].values[2], 2));
}

// A model's import settings for lengths and axes: the file's unit replaced, a scale factor, the axes taken as Y up or Z up.
JAGE_TEST(fbx, the_unit_scale_factor_and_axes_settings_override_what_the_file_declares) {
    Placed t;
    JAGE_CHECK(place(axes_props(1, 1, 2, 1, 0, 1), R"({"axes": "z_up"})", t) && at(t.corner[2], 0, 2, 0) && at(t.normal, 0, 0, 1));
    JAGE_CHECK(place(axes_props(1, 1, 2, 1, 0, 1), R"({"unit": "m", "scale_factor": 0.5})", t) && at(t.corner[2], 0, 0, 100, 1e-3f) && at(t.corner[1], 50, 0, 50, 1e-3f));
    JAGE_CHECK(place(axes_props(2, 1, 1, -1, 0, 1), R"({"axes": "y_up", "unit": "mm"})", t) && at(t.corner[2], 0, 0, 0.2f));
    a::ModelImportSettings s;
    std::string error;
    js::Value v;
    js::ParseError pe;
    JAGE_CHECK(js::parse(R"({"unit": "yard"})", v, pe) && !a::parse_model_import_settings(v, s, error) && error == "model import setting unit is not one of file, m, cm, mm, in, ft");
    JAGE_CHECK(js::parse(R"({"scale_factor": -1})", v, pe) && !a::parse_model_import_settings(v, s, error) && error.find("above 0") != std::string::npos);
    js::Object o;
    a::write_model_import_settings(a::ModelImportSettings{}, o);
    const js::Value written(std::move(o));
    JAGE_CHECK(written.find("scale_factor") != nullptr && written.find("scale_factor")->as_double() == 1.0 && written.find("unit")->as_string() == "file" && written.find("axes")->as_string() == "file");
}

namespace {
using M4 = std::array<float, 16>;
M4 trs(const a::NodeData& n) {
    const float x = n.rotation.x, y = n.rotation.y, z = n.rotation.z, w = n.rotation.w;
    return M4{(1 - 2 * (y * y + z * z)) * n.scale.x, 2 * (x * y + z * w) * n.scale.x, 2 * (x * z - y * w) * n.scale.x, 0,
              2 * (x * y - z * w) * n.scale.y, (1 - 2 * (x * x + z * z)) * n.scale.y, 2 * (y * z + x * w) * n.scale.y, 0,
              2 * (x * z + y * w) * n.scale.z, 2 * (y * z - x * w) * n.scale.z, (1 - 2 * (x * x + y * y)) * n.scale.z, 0,
              n.translation.x, n.translation.y, n.translation.z, 1};
}
M4 mul(const M4& l, const M4& r) {
    M4 o{};
    for (std::size_t c = 0; c < 4; ++c) for (std::size_t row = 0; row < 4; ++row) for (std::size_t k = 0; k < 4; ++k) o[c * 4 + row] += l[k * 4 + row] * r[c * 4 + k];
    return o;
}
M4 world_of(const a::Model& m, int i) {
    M4 w = trs(m.nodes[static_cast<std::size_t>(i)]);
    for (int q = m.nodes[static_cast<std::size_t>(i)].parent; q >= 0; q = m.nodes[static_cast<std::size_t>(q)].parent) w = mul(trs(m.nodes[static_cast<std::size_t>(q)]), w);
    return w;
}
a::Vec3 point(const float* w, const a::Vec3& v) { return a::Vec3{w[0] * v.x + w[4] * v.y + w[8] * v.z + w[12], w[1] * v.x + w[5] * v.y + w[9] * v.z + w[13], w[2] * v.x + w[6] * v.y + w[10] * v.z + w[14]}; }
int node_index(const a::Model& m, std::string_view name) { for (std::size_t i = 0; i < m.nodes.size(); ++i) if (m.nodes[i].name == name) return static_cast<int>(i); return -1; }
bool unturned(const a::Vec4& q) { return std::fabs(q.w) > 1 - 1e-6f; }
// a fixture as an import with the default settings makes it
bool imported_fbx(const char* name, a::Model& m) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!p::read_file(p::join(fixtures(), std::string("model/") + name), bytes) || !a::load_fbx(bytes, m, error)) { std::printf("    %s: %s\n", name, error.c_str()); return false; }
    a::apply_model_import_settings(m, a::ModelImportSettings{});
    return true;
}
bool unit_scale(const a::NodeData& n) { return at(n.scale, 1, 1, 1, 1e-5f); }
// where the node puts its mesh's first primitive, as world bounds
void world_bounds(const a::Model& m, int node, a::Vec3& lo, a::Vec3& hi) {
    const M4 w = world_of(m, node);
    lo = a::Vec3{1e9f, 1e9f, 1e9f};
    hi = a::Vec3{-1e9f, -1e9f, -1e9f};
    for (const a::Vec3& v : m.meshes[static_cast<std::size_t>(m.nodes[static_cast<std::size_t>(node)].mesh)].primitives[0].positions) {
        const a::Vec3 p = point(w.data(), v);
        lo = a::Vec3{std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = a::Vec3{std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
}
// the skin of the node's mesh binds every vertex where the node puts it
bool binds_at_rest(const a::Model& m, int node) {
    const a::NodeData& n = m.nodes[static_cast<std::size_t>(node)];
    if (n.mesh < 0 || n.skin < 0) return false;
    const a::MeshPrimitive& prim = m.meshes[static_cast<std::size_t>(n.mesh)].primitives[0];
    const a::SkinData& sk = m.skins[static_cast<std::size_t>(n.skin)];
    const M4 wb = world_of(m, node);
    bool skinned = prim.joints.size() == prim.positions.size() * 4 && prim.weights.size() == prim.joints.size();
    for (std::size_t v = 0; skinned && v < prim.positions.size(); ++v) {
        a::Vec3 sum{};
        for (std::size_t k = 0; k < 4; ++k) {
            const float wt = prim.weights[v * 4 + k];
            if (wt <= 0) continue;
            const std::size_t j = prim.joints[v * 4 + k];
            M4 ib;
            std::memcpy(ib.data(), sk.inverse_bind[j].m, sizeof ib);
            const a::Vec3 q = point(mul(world_of(m, sk.joints[j]), ib).data(), prim.positions[v]);
            sum = a::Vec3{sum.x + wt * q.x, sum.y + wt * q.y, sum.z + wt * q.z};
        }
        const a::Vec3 rest = point(wb.data(), prim.positions[v]);
        skinned &= at(sum, rest.x, rest.y, rest.z, 1e-4f);
    }
    return skinned;
}
}  // namespace

// Bug: a Blender rig kept a quarter turn on its armature and mesh nodes, from the exporter (Y up) or from the import (Z up).
// Both exports of blender_axis_rigs.py import to the same nodes, meshes and inverse binds, and no root holds a turn.
JAGE_TEST(fbx, a_blender_rig_exported_y_up_and_z_up_imports_to_the_same_meshes_and_skeleton) {
    a::Model y, z;
    JAGE_CHECK(imported_fbx("blender_rig_yup.fbx", y) && imported_fbx("blender_rig_zup.fbx", z));
    if (y.nodes.size() != z.nodes.size() || y.meshes.size() != 1 || z.meshes.size() != 1 || y.skins.size() != 1 || z.skins.size() != 1) { JAGE_CHECK(false); return; }
    bool nodes = true, roots = true;
    for (std::size_t i = 0; i < y.nodes.size(); ++i) {
        const a::NodeData &a1 = y.nodes[i], &b1 = z.nodes[i];
        const float dot = a1.rotation.x * b1.rotation.x + a1.rotation.y * b1.rotation.y + a1.rotation.z * b1.rotation.z + a1.rotation.w * b1.rotation.w;
        nodes &= a1.name == b1.name && a1.parent == b1.parent && at(a1.translation, b1.translation.x, b1.translation.y, b1.translation.z, 1e-5f) && std::fabs(dot) > 1 - 1e-6f && at(a1.scale, b1.scale.x, b1.scale.y, b1.scale.z, 1e-3f);
        if (a1.parent < 0) roots &= unturned(a1.rotation) && unturned(b1.rotation);
    }
    JAGE_CHECK(nodes && roots);
    const a::MeshPrimitive &py = y.meshes[0].primitives[0], &pz = z.meshes[0].primitives[0];
    bool same = py.positions.size() == pz.positions.size() && py.indices == pz.indices && py.normals.size() == pz.normals.size() && py.tangents.size() == pz.tangents.size();
    for (std::size_t i = 0; same && i < py.positions.size(); ++i)
        same &= at(py.positions[i], pz.positions[i].x, pz.positions[i].y, pz.positions[i].z, 1e-6f) && at(py.normals[i], pz.normals[i].x, pz.normals[i].y, pz.normals[i].z, 1e-5f) &&
                at(a::Vec3{py.tangents[i].x, py.tangents[i].y, py.tangents[i].z}, pz.tangents[i].x, pz.tangents[i].y, pz.tangents[i].z, 1e-5f) && py.tangents[i].w == pz.tangents[i].w;
    JAGE_CHECK(same);
    bool binds = y.skins[0].joints == z.skins[0].joints && y.skins[0].inverse_bind.size() == z.skins[0].inverse_bind.size();
    for (std::size_t j = 0; binds && j < y.skins[0].inverse_bind.size(); ++j) for (std::size_t k = 0; k < 16; ++k) binds &= near(y.skins[0].inverse_bind[j].m[k], z.skins[0].inverse_bind[j].m[k], 1e-4f);
    JAGE_CHECK(binds);
}

// A character from Blender's default export (Y up, -Z forward) stands on +Y, faces +Z, its armature and mesh nodes hold no turn,
// its root bone keeps the rotation the file gives it, its skin binds every vertex where the mesh node puts it, its walk runs to +Z.
JAGE_TEST(fbx, a_blender_default_axis_character_stands_upright_facing_plus_z_with_no_root_turn) {
    a::Model m;
    JAGE_CHECK(imported_fbx("blender_rig_yup.fbx", m));
    const int arm = node_index(m, "Armature"), body = node_index(m, "Body"), pelvis = node_index(m, "pelvis"), spine = node_index(m, "spine_01");
    if (arm < 0 || body < 0 || pelvis < 0 || spine < 0 || m.meshes.size() != 1 || m.skins.size() != 1) { JAGE_CHECK(false); return; }
    JAGE_CHECK(unturned(m.nodes[static_cast<std::size_t>(arm)].rotation) && unturned(m.nodes[static_cast<std::size_t>(body)].rotation));
    // the pelvis bone stands up from the armature: the file's 90 degrees about x, nothing added
    const a::Vec4 r = m.nodes[static_cast<std::size_t>(pelvis)].rotation;
    JAGE_CHECK(near(std::fabs(r.x), 0.70710678f, 1e-5f) && near(std::fabs(r.w), 0.70710678f, 1e-5f) && r.x * r.w > 0 && near(r.y, 0, 1e-5f) && near(r.z, 0, 1e-5f));
    const M4 wp = world_of(m, pelvis), ws = world_of(m, spine);
    JAGE_CHECK(at(a::Vec3{wp[12], wp[13], wp[14]}, 0, 0.9f, 0, 1e-4f) && at(a::Vec3{ws[12], ws[13], ws[14]}, 0, 1.1f, 0, 1e-4f));
    a::Vec3 lo, hi;
    world_bounds(m, body, lo, hi);
    // 1.8 m up +Y from the ground, the nose 0.25 m out on +Z, the back 0.1 m behind
    JAGE_CHECK(at(lo, -0.2f, 0, -0.1f, 1e-4f) && at(hi, 0.2f, 1.8f, 0.25f, 1e-4f));
    JAGE_CHECK(binds_at_rest(m, body));
    // the walk is a cycle whose pelvis travels 1.2 m forward along +Z and 0.05 m up in its parent's axes; the import takes it out
    const a::Vec3 d = m.clips.size() == 1 ? m.clips[0].decision.travel : a::Vec3{};
    std::printf("    travel %.4f %.4f %.4f m\n", static_cast<double>(d.x), static_cast<double>(d.y), static_cast<double>(d.z));
    JAGE_CHECK(m.clips.size() == 1 && m.clips[0].decision.root == pelvis && m.clips[0].decision.travel_removed && near(d.z, 1.2f, 1e-3f) && std::fabs(d.x) < 1e-6f && near(d.y, 0.05f, 1e-3f));
}

// Bug: the exporter's scale 100 stayed on the armature and mesh nodes, so the bones' keys and the root motion read in centimetres.
// The default export's roots hold scale 1 and their subtrees are in metres.
JAGE_TEST(fbx, a_blender_default_export_keeps_no_scale_100_on_its_roots) {
    a::Model m;
    JAGE_CHECK(imported_fbx("blender_rig_yup.fbx", m));
    const int arm = node_index(m, "Armature"), body = node_index(m, "Body"), spine = node_index(m, "spine_01");
    if (arm < 0 || body < 0 || spine < 0) { JAGE_CHECK(false); return; }
    JAGE_CHECK(unit_scale(m.nodes[static_cast<std::size_t>(arm)]) && unit_scale(m.nodes[static_cast<std::size_t>(body)]));
    // the spine starts 0.2 m above the pelvis
    JAGE_CHECK(near(std::sqrt(m.nodes[static_cast<std::size_t>(spine)].translation.x * m.nodes[static_cast<std::size_t>(spine)].translation.x + m.nodes[static_cast<std::size_t>(spine)].translation.y * m.nodes[static_cast<std::size_t>(spine)].translation.y + m.nodes[static_cast<std::size_t>(spine)].translation.z * m.nodes[static_cast<std::size_t>(spine)].translation.z), 0.2f, 1e-4f));
}

// Bug: a Blender prop exported with "Apply Transform" (no turn on its node, data Y up) gained a quarter turn and lay on its back.
// The prop exported both ways imports to the same node and the same upright mesh.
JAGE_TEST(fbx, a_blender_apply_transform_prop_imports_upright_like_its_default_export) {
    a::Model baked, plain;
    JAGE_CHECK(imported_fbx("blender_prop_apply_transform.fbx", baked) && imported_fbx("blender_prop_default.fbx", plain));
    const int bn = node_index(baked, "Post"), pn = node_index(plain, "Post");
    if (bn < 0 || pn < 0 || baked.meshes.size() != 1 || plain.meshes.size() != 1) { JAGE_CHECK(false); return; }
    for (const a::Model* m : {&baked, &plain}) {
        const a::NodeData& n = m->nodes[static_cast<std::size_t>(m == &baked ? bn : pn)];
        JAGE_CHECK(unturned(n.rotation) && unit_scale(n) && at(n.translation, 1, 0, 0, 1e-5f));
        // upright in the mesh's own frame: 1.8 m up +Y, the nose out on +Z
        const a::MeshPrimitive& prim = m->meshes[0].primitives[0];
        JAGE_CHECK(at(prim.bounds_min, -0.1f, 0, -0.1f, 1e-4f) && at(prim.bounds_max, 0.1f, 1.8f, 0.25f, 1e-4f));
    }
}

// A rig exported with "Apply Transform" holds both frames: the mesh data baked into the declared axes, the armature in Blender's.
// Each root keeps no turn, the character stands as the default export does and its skin binds at rest across the two frames.
JAGE_TEST(fbx, a_blender_apply_transform_rig_stands_upright_with_its_skin_bound_across_both_frames) {
    a::Model m;
    JAGE_CHECK(imported_fbx("blender_rig_apply_transform.fbx", m));
    const int arm = node_index(m, "Armature"), body = node_index(m, "Body"), pelvis = node_index(m, "pelvis");
    if (arm < 0 || body < 0 || pelvis < 0 || m.meshes.size() != 1 || m.skins.size() != 1) { JAGE_CHECK(false); return; }
    JAGE_CHECK(unturned(m.nodes[static_cast<std::size_t>(arm)].rotation) && unturned(m.nodes[static_cast<std::size_t>(body)].rotation));
    const M4 wp = world_of(m, pelvis);
    JAGE_CHECK(at(a::Vec3{wp[12], wp[13], wp[14]}, 0, 0.9f, 0, 1e-4f));
    a::Vec3 lo, hi;
    world_bounds(m, body, lo, hi);
    JAGE_CHECK(at(lo, -0.2f, 0, -0.1f, 1e-4f) && at(hi, 0.2f, 1.8f, 0.25f, 1e-4f));
    JAGE_CHECK(binds_at_rest(m, body));
}

// A left-handed Z-up file (coord -X) whose windings agree with its normals: the tetrahedron is mirrored and turned, each triangle's
// winding still agrees with its normals and faces out, and the node holds no turn.
JAGE_TEST(fbx, a_left_handed_z_up_file_keeps_its_winding_with_no_turn_on_its_node) {
    const std::string normals = "0,0,-1,0,0,-1,0,0,-1,0,-1,0,0,-1,0,0,-1,0,-1,0,0,-1,0,0,-1,0,0,0.57735027,0.57735027,0.57735027,0.57735027,0.57735027,0.57735027,0.57735027,0.57735027,0.57735027";
    const std::string text = "; FBX 7.4.0 project file\nFBXHeaderExtension:  {\n\tFBXVersion: 7400\n}\nGlobalSettings:  {\n\tProperties70:  {\n" + axes_props(2, 1, 1, -1, 0, -1) + "\t}\n}\n"
        "Objects:  {\n\tGeometry: 100, \"Geometry::Tet\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,100,0,0,0,100,0,0,0,100\n\t\t}\n"
        "\t\tPolygonVertexIndex: *12 {\n\t\t\ta: 0,2,-2,0,1,-4,0,3,-3,1,2,-4\n\t\t}\n"
        "\t\tLayerElementNormal: 0 {\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"Direct\"\n\t\t\tNormals: *36 {\n\t\t\t\ta: " + normals + "\n\t\t\t}\n\t\t}\n\t}\n"
        "\tModel: 200, \"Model::Tet\", \"Mesh\" {\n\t}\n}\nConnections:  {\n\tC: \"OO\",100,200\n\tC: \"OO\",200,0\n}\n";
    a::Model m;
    std::string error;
    JAGE_CHECK(load_fbx_text(text, m, error));
    a::apply_model_import_settings(m, a::ModelImportSettings{});
    if (m.nodes.size() != 1 || m.meshes.size() != 1 || m.meshes[0].primitives[0].indices.size() != 12) { JAGE_CHECK(false); return; }
    JAGE_CHECK(unturned(m.nodes[0].rotation));
    const a::MeshPrimitive& pr = m.meshes[0].primitives[0];
    a::Vec3 mid{};
    for (const a::Vec3& v : pr.positions) mid = a::Vec3{mid.x + v.x / static_cast<float>(pr.positions.size()), mid.y + v.y / static_cast<float>(pr.positions.size()), mid.z + v.z / static_cast<float>(pr.positions.size())};
    bool outward = true;
    for (std::size_t i = 0; i + 2 < pr.indices.size(); i += 3) {
        const a::Vec3 &c0 = pr.positions[pr.indices[i]], &c1 = pr.positions[pr.indices[i + 1]], &c2 = pr.positions[pr.indices[i + 2]];
        const a::Vec3 e1{c1.x - c0.x, c1.y - c0.y, c1.z - c0.z}, e2{c2.x - c0.x, c2.y - c0.y, c2.z - c0.z};
        const a::Vec3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
        const a::Vec3 out{(c0.x + c1.x + c2.x) / 3 - mid.x, (c0.y + c1.y + c2.y) / 3 - mid.y, (c0.z + c1.z + c2.z) / 3 - mid.z};
        outward &= n.x * out.x + n.y * out.y + n.z * out.z > 0;
        for (std::size_t k = 0; k < 3; ++k) { const a::Vec3& vn = pr.normals[pr.indices[i + k]]; outward &= vn.x * n.x + vn.y * n.y + vn.z * n.z > 0; }
    }
    JAGE_CHECK(outward);
    // the file's up (z) is JAGE's up, its front (-y) JAGE's +z, its right (-x) JAGE's +x
    JAGE_CHECK(at(pr.bounds_max, 0, 1, 0, 1e-5f) && at(pr.bounds_min, -1, 0, -1, 1e-5f));
}

JAGE_TEST(fbx, a_prefab_with_a_yaw_wrapper_rebases_its_saved_mesh_rotation) {
    a::Model rig;
    JAGE_CHECK(imported_fbx("blender_rig_yup.fbx", rig) && rig.skins.size() == 1 && rig.clips.size() == 1);
    JAGE_CHECK(!rig.clips[0].channels.empty());
    js::Value rebased, prefab;
    js::ParseError error;
    const std::string source = R"({"roots":[{"node":"Hull","basis":[1,-0.7071067811865475,0,0,0.7071067811865476],"transform":{"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}}]})";
    const std::string placed = R"({"name":"Hull","components":{"Transform":{"rotation":[0,0,0,1]}},"children":[{"name":"Hull","components":{"Transform":{"rotation":[0,1,0,0]}},"children":[{"name":"Hull","components":{"Transform":{"rotation":[0,0.7071067811865476,0.7071067811865475,0]},"MeshRenderer":{"mesh":"mesh-hull"}},"children":[]}]}]})";
    JAGE_CHECK(js::parse(source, rebased, error) && js::parse(placed, prefab, error));
    const std::vector<std::string> ids = {"mesh-hull"};
    const a::PlacedRebase changed = a::rebase_placed_model(prefab, rebased, ids);
    JAGE_CHECK(changed.nodes == 1);
    const js::Value& mesh_entity = prefab.find("children")->as_array()[0].find("children")->as_array()[0];
    const js::Value& q = *mesh_entity.find("components")->find("Transform")->find("rotation");
    JAGE_CHECK(near(static_cast<float>(q.as_array()[0].as_double()), 0) && near(static_cast<float>(q.as_array()[1].as_double()), 1) &&
               near(static_cast<float>(q.as_array()[2].as_double()), 0) && near(static_cast<float>(q.as_array()[3].as_double()), 0));
    const a::Vec4 mesh_turn{static_cast<float>(q.as_array()[0].as_double()), static_cast<float>(q.as_array()[1].as_double()),
                            static_cast<float>(q.as_array()[2].as_double()), static_cast<float>(q.as_array()[3].as_double())};
    JAGE_CHECK(at(rotate(a::Vec4{0, 1, 0, 0}, rotate(mesh_turn, a::Vec3{0, 1, 0})), 0, 1, 0));
    JAGE_CHECK(a::rebase_placed_model(prefab, rebased, ids).nodes == 0);
    js::Value current;
    JAGE_CHECK(js::parse(R"({"name":"Hull","components":{"Transform":{"rotation":[0,0,0,1]}},"children":[{"name":"Hull","components":{"Transform":{"rotation":[0,1,0,0]},"MeshRenderer":{"mesh":"mesh-hull"}},"children":[]}]})", current, error));
    const std::string before = js::write(current);
    JAGE_CHECK(a::rebase_placed_model(current, rebased, ids).nodes == 0 && js::write(current) == before);
    js::Value rig_prefab;
    JAGE_CHECK(js::parse(R"({"name":"Body","components":{"Transform":{}},"children":[{"name":"Body","components":{"Transform":{"rotation":[0,1,0,0]}},"children":[{"name":"Body","components":{"Transform":{"rotation":[0,0.7071067811865476,0.7071067811865475,0],"scale":[100,100,100]},"MeshRenderer":{"mesh":"rig-mesh"}},"children":[]}]}]})", rig_prefab, error));
    const std::vector<std::string> rig_ids = {"rig-mesh"};
    const a::PlacedRebase rig_changed = a::rebase_placed_model(rig_prefab, a::rebased_roots(rig), rig_ids);
    JAGE_CHECK(rig_changed.nodes == 1 && rig_changed.left.empty());
    const js::Value& rig_transform = *rig_prefab.find("children")->as_array()[0].find("children")->as_array()[0].find("components")->find("Transform");
    JAGE_CHECK(near(static_cast<float>(rig_transform.find("rotation")->as_array()[1].as_double()), 1) &&
               near(static_cast<float>(rig_transform.find("rotation")->as_array()[2].as_double()), 0) &&
               near(static_cast<float>(rig_transform.find("scale")->as_array()[0].as_double()), 1));
}

JAGE_TEST(model_db, a_cached_prefab_with_an_old_rig_rotation_is_rebased_on_reimport) {
    jage::jobs::start();
    const jage::test::TempDir tmp("assets-rig-prefab-rebase", false);
    const std::string& root = tmp.path();
    const std::string source = p::join(root, "assets/models/rig.fbx");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::create_directories(p::join(root, "assets/models")) &&
               p::read_file(p::join(fixtures(), "model/blender_rig_yup.fbx"), bytes) && p::write_file(source, bytes));
    std::string mesh_id;
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        const auto record = db.find_path("models/rig.fbx");
        JAGE_CHECK(record != nullptr && record->imported && record->metadata.find("clips") != nullptr && record->metadata.find("clips")->as_int() == 1);
        if (record != nullptr) for (const a::SubAsset& sub : record->subassets) if (sub.name == "mesh:Body") mesh_id = sub.id.str();
        JAGE_CHECK(!mesh_id.empty() && db.save());
    }
    const std::string prefab_dir = p::join(root, "prefabs/ship/objects");
    JAGE_CHECK(p::create_directories(prefab_dir));
    const std::string old_file = p::join(prefab_dir, "old.json"), current_file = p::join(prefab_dir, "current.json");
    const std::string old_text = R"({"name":"Body","components":{"Transform":{}},"children":[{"name":"Body","components":{"Transform":{"rotation":[0,1,0,0]}},"children":[{"name":"Body","components":{"Transform":{"rotation":[0,0.7071067811865476,0.7071067811865475,0],"scale":[100,100,100]},"MeshRenderer":{"mesh":")" + mesh_id + R"("}},"children":[]}]}]})";
    const std::string current_text = R"({"name":"Body","components":{"Transform":{}},"children":[{"name":"Body","components":{"Transform":{"rotation":[0,1,0,0]},"MeshRenderer":{"mesh":")" + mesh_id + R"("}},"children":[]}]})";
    JAGE_CHECK(p::write_text(old_file, old_text) && p::write_text(current_file, current_text));
    const std::string index_path = p::join(root, "cache/index.json");
    std::string index;
    JAGE_CHECK(p::read_text(index_path, index));
    const std::string current_version = "\"importer_version\": " + std::to_string(a::kModelImporterVersion);
    const std::size_t at_version = index.find(current_version);
    JAGE_CHECK(at_version != std::string::npos);
    if (at_version != std::string::npos) index.replace(at_version, current_version.size(), "\"importer_version\": 17");
    JAGE_CHECK(p::write_text(index_path, index));
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 1 && db.save());
    }
    std::string migrated, untouched;
    JAGE_CHECK(p::read_text(old_file, migrated) && p::read_text(current_file, untouched) && migrated != old_text && untouched == current_text);
    js::Value prefab;
    js::ParseError error;
    JAGE_CHECK(js::parse(migrated, prefab, error));
    const js::Value& transform = *prefab.find("children")->as_array()[0].find("children")->as_array()[0].find("components")->find("Transform");
    JAGE_CHECK(near(static_cast<float>(transform.find("rotation")->as_array()[1].as_double()), 1) &&
               near(static_cast<float>(transform.find("rotation")->as_array()[2].as_double()), 0) &&
               near(static_cast<float>(transform.find("scale")->as_array()[0].as_double()), 1));
    jage::jobs::stop();
}

// Bug: a still curve on the node above the hips was taken for the way, so a walk lost its cycle and its root motion.
JAGE_TEST(model_db, a_still_curve_above_the_bones_is_not_the_way_of_a_take) {
    enum Node : std::size_t { kProp, kArmature, kRoot, kHips, kSpine };
    a::Model m;
    m.nodes.resize(5);
    const char* names[] = {"Prop", "Armature", "root", "hips", "spine"};
    const int parents[] = {-1, -1, 1, 2, 3};
    for (std::size_t i = 0; i < 5; ++i) m.nodes[i].name = names[i], m.nodes[i].parent = parents[i];
    const auto way = [](Node node, float metres, float lift = 0) {
        a::AnimationChannel c;
        c.node = static_cast<int>(node);
        c.times = {0, 0.5f, 1};
        c.values = {0, 1, 0, 0, 1 + lift, metres / 2, 0, 1, metres};
        return c;
    };
    a::AnimationChannel turn;
    turn.node = static_cast<int>(kSpine);
    turn.path = a::AnimationChannel::Path::Rotation;
    turn.times = {0, 0.5f, 1};
    turn.values = {0, 0, 0, 1, 0.3826834f, 0, 0, 0.9238795f, 0, 0, 0, 1};
    const auto check = [&](const char* what, std::vector<a::AnimationChannel> channels, Node root, bool cycle) {
        channels.push_back(turn);
        a::ClipData clip;
        clip.duration = 1;
        clip.channels = std::move(channels);
        const int got = a::take_root(m, clip);
        const bool loops = a::take_is_cycle(m, clip);
        std::printf("    %s: the way is on %s, %s\n", what, got >= 0 ? names[got] : "no node", loops ? "a cycle" : "no cycle");
        JAGE_CHECK(got == static_cast<int>(root) && loops == cycle);
    };
    const auto still = [&](Node node) { return way(node, 0); };
    const auto straight = [](Node node, float metres) {
        a::AnimationChannel c;
        c.node = static_cast<int>(node);
        c.times = {0, 1};
        c.values = {0, 1, 0, 0, 1, metres};
        return c;
    };
    check("a file without bones, the hips travel", {still(kArmature), way(kHips, 1.3f)}, kHips, true);
    check("a file without bones, nothing moves", {still(kArmature), still(kHips)}, kArmature, true);
    for (const std::size_t i : {std::size_t{kRoot}, std::size_t{kHips}, std::size_t{kSpine}}) m.nodes[i].bone = true;
    check("the hips travel below a still armature", {still(kArmature), way(kHips, 1.3f)}, kHips, true);
    check("a still root bone says the take stays", {still(kArmature), still(kRoot), way(kHips, 0.4f)}, kRoot, false);
    check("the armature travels itself", {way(kArmature, 1.3f), way(kHips, 0, 0.1f)}, kArmature, true);
    check("the armature travels along z in two keys", {straight(kArmature, 1.3f), way(kHips, 0, 0.1f)}, kArmature, true);
    check("a thing beside the figure moves too", {way(kProp, 2), way(kHips, 1.3f)}, kHips, false);
    a::Model back;
    JAGE_CHECK(a::deserialize_model(a::serialize_model(m), back) && back.nodes.size() == 5 && back.nodes[kHips].bone && !back.nodes[kArmature].bone);
}

// Model material textures can be skipped or remapped per model or per folder (model.settings.json) so missing author paths scan clean.
JAGE_TEST(model_db, model_material_textures_can_be_skipped_or_remapped_per_model_and_per_folder) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp("assets-model-tex-settings", false);
    const std::string& root = root_tmp.path();
    std::vector<std::uint8_t> fbx, png;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "model"), "scene.fbx"), fbx) && p::read_file(p::join(p::join(fixtures(), "model"), "crate_albedo.png"), png));
    const auto put = [&](const std::string& rel, const std::vector<std::uint8_t>& bytes) {
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(p::join(root, "assets"), rel)))) && p::write_file(p::join(p::join(root, "assets"), rel), bytes));
    };
    const auto put_text = [&](const std::string& rel, std::string_view text) {
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(p::join(root, "assets"), rel)))) && p::write_text(p::join(p::join(root, "assets"), rel), text));
    };

    // 1. Per-model skip and per-model remap (by filename, empty skip, missing target, and validation)
    put("per_model/skip.fbx", fbx);
    put("per_model/remap.fbx", fbx);
    put("per_model/remap_empty.fbx", fbx);
    put("per_model/remap_missing.fbx", fbx);
    put("custom/albedo.png", png);
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.issues().size() == 4);
        const auto r_skip = db.find_path("per_model/skip.fbx");
        const auto r_remap = db.find_path("per_model/remap.fbx");
        const auto r_empty = db.find_path("per_model/remap_empty.fbx");
        const auto r_miss = db.find_path("per_model/remap_missing.fbx");
        JAGE_CHECK(r_skip != nullptr && r_remap != nullptr && r_empty != nullptr && r_miss != nullptr);
        if (r_skip != nullptr && r_remap != nullptr && r_empty != nullptr && r_miss != nullptr) {
            js::Value s_skip, s_remap, s_empty, s_miss;
            js::ParseError pe;
            JAGE_CHECK(js::parse(R"({"textures": "skip"})", s_skip, pe));
            JAGE_CHECK(js::parse(R"({"texture_remap": {"crate_albedo.png": "custom/albedo.png"}})", s_remap, pe));
            JAGE_CHECK(js::parse(R"({"texture_remap": {"crate_albedo.png": ""}})", s_empty, pe));
            JAGE_CHECK(js::parse(R"({"texture_remap": {"crate_albedo.png": "custom/later.png"}})", s_miss, pe));
            JAGE_CHECK(db.set_entry_settings(r_skip->id, std::move(s_skip)));
            JAGE_CHECK(db.set_entry_settings(r_remap->id, std::move(s_remap)));
            JAGE_CHECK(db.set_entry_settings(r_empty->id, std::move(s_empty)));
            JAGE_CHECK(db.set_entry_settings(r_miss->id, std::move(s_miss)));
            db.scan();
            JAGE_CHECK(db.save());
        }
        // Only remap_missing warns; skip, remap and remap_empty scan clean
        JAGE_CHECK(db.issues().size() == 1 && db.issues()[0].path == "per_model/remap_missing.fbx" && db.issues()[0].reason.find("remapped to custom/later.png not found") != std::string::npos);
        const auto rs = db.find_path("per_model/skip.fbx");
        const auto rr = db.find_path("per_model/remap.fbx");
        const auto re = db.find_path("per_model/remap_empty.fbx");
        JAGE_CHECK(rs != nullptr && rs->imported && texture_of(rs).empty());
        JAGE_CHECK(rr != nullptr && rr->imported && texture_of(rr) == "custom/albedo.png");
        JAGE_CHECK(re != nullptr && re->imported && texture_of(re).empty());
        // Skipped model clears external texture references on its intermediate materials
        if (rs != nullptr) {
            std::vector<std::uint8_t> inter;
            a::Model m;
            JAGE_CHECK(p::read_file(p::join(rs->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m) && !m.materials.empty());
            if (!m.materials.empty()) JAGE_CHECK(m.materials[0].base_color_texture.image.empty());
        }
        // Remapped model resolves and loads its texture through model_image_file and load_model_texture
        if (rr != nullptr) {
            JAGE_CHECK(a::model_image_file(db, "per_model/remap.fbx", "scene.fbm/crate_albedo.png") == "custom/albedo.png");
            a::Image img;
            std::string error;
            jage::core::Sha256 identity;
            JAGE_CHECK(a::model_texture_identity(db, "per_model/remap.fbx#color:scene.fbm/crate_albedo.png", identity));
            JAGE_CHECK(!a::model_texture_identity(db, "per_model/remap_missing.fbx#color:scene.fbm/crate_albedo.png", identity));
            JAGE_CHECK(a::load_model_texture(db, "per_model/remap.fbx#color:scene.fbm/crate_albedo.png", img, error) && img.width > 0);
        }
        // Creating the missing remapped target re-imports remap_missing cleanly
        put("custom/later.png", png);
        db.scan();
        JAGE_CHECK(db.issues().empty() && texture_of(db.find_path("per_model/remap_missing.fbx")) == "custom/later.png");
        JAGE_CHECK(db.save());
    }

    // 2. Per-folder model.settings.json: inheritance, override, not an asset, and zero re-imports on a clean reopen
    put("pack/sub/a.fbx", fbx);
    put("pack/sub/override.fbx", fbx);
    put_text("pack/model.settings.json", R"({"textures": "skip"})");
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.find_path("pack/model.settings.json") == nullptr && db.manifest().find_path("pack/model.settings.json") == nullptr);
        JAGE_CHECK(db.issues().empty());
        JAGE_CHECK(texture_of(db.find_path("pack/sub/a.fbx")).empty());
        // Subfolder model.settings.json overrides parent folder with a remap; per-model entry overrides subfolder
        put_text("pack/sub/model.settings.json", R"({"textures": "import", "texture_remap": {"crate_albedo.png": "custom/albedo.png"}})");
        const auto ro = db.find_path("pack/sub/override.fbx");
        JAGE_CHECK(ro != nullptr);
        if (ro != nullptr) {
            js::Value s_ov;
            js::ParseError pe;
            JAGE_CHECK(js::parse(R"({"textures": "skip"})", s_ov, pe) && db.set_entry_settings(ro->id, std::move(s_ov)));
        }
        db.scan();
        JAGE_CHECK(db.find_path("pack/sub/model.settings.json") == nullptr);
        JAGE_CHECK(db.issues().empty());
        JAGE_CHECK(texture_of(db.find_path("pack/sub/a.fbx")) == "custom/albedo.png");
        JAGE_CHECK(texture_of(db.find_path("pack/sub/override.fbx")).empty());
        JAGE_CHECK(db.save());
    }
    // Reopen without changes: zero re-imports even with external remapped textures and model.settings.json present
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() == 0 && db.issues().empty());
    }
    // Edit folder settings while closed: reopen detects the move and re-imports
    put_text("pack/sub/model.settings.json", R"({"textures": "skip"})");
    {
        a::Database db(root);
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.imports_run() >= 1 && db.issues().empty() && texture_of(db.find_path("pack/sub/a.fbx")).empty());
    }

    // 3. Parse validation rejects invalid textures mode, non-object texture_remap, empty key and parent-escaping target
    {
        a::ModelImportSettings s;
        std::string err;
        js::Value bad;
        js::ParseError pe;
        JAGE_CHECK(js::parse(R"({"textures": "drop"})", bad, pe) && !a::parse_model_import_settings(bad, s, err) && err.find("import, skip") != std::string::npos);
        JAGE_CHECK(js::parse(R"({"texture_remap": []})", bad, pe) && !a::parse_model_import_settings(bad, s, err));
        JAGE_CHECK(js::parse(R"({"texture_remap": {"": "custom/albedo.png"}})", bad, pe) && !a::parse_model_import_settings(bad, s, err));
        JAGE_CHECK(js::parse(R"({"texture_remap": {"a.png": "../outside.png"}})", bad, pe) && !a::parse_model_import_settings(bad, s, err));
        JAGE_CHECK(js::parse(R"({"texture_remap": {"a.png": "/abs/a.png"}})", bad, pe) && !a::parse_model_import_settings(bad, s, err));
    }
    jage::jobs::stop();
}

JAGE_TEST(gltf, named_targets_preserve_sparse_vectors_defaults_and_weight_tracks) {
    a::Model model, copy;
    std::string error;
    JAGE_CHECK(load_fixture("face.gltf", model, error));
    JAGE_CHECK(a::deserialize_model(a::serialize_model(model), copy));
    if (copy.meshes.empty() || copy.meshes[0].primitives.empty()) { JAGE_CHECK(false); return; }
    const auto& face = copy.meshes[0].primitives[0];
    a::MeshBlob blob;
    JAGE_CHECK(a::deserialize_mesh_blob(a::serialize_mesh_blob(a::build_lod_chain(face, {})), blob));
    if (blob.lods.empty()) { JAGE_CHECK(false); return; }
    const auto& s = blob.lods[0].mesh.shapes;
    JAGE_CHECK(s.size() == 2 && s[0].name == "Smile" && s[1].name == "Blink" && s[0].initial == 0.25f);
    if (s.empty()) return;
    JAGE_CHECK(s[0].deltas.size() == 1 && s[0].deltas[0].vertex == 1);
    if (s[0].deltas.empty()) return;
    const auto& d = s[0].deltas[0];
    JAGE_CHECK(near(d.position.y, 0.3f) && near(d.normal.x, 0.1f) && near(d.tangent.z, 0.2f));
    JAGE_CHECK(copy.clips.size() == 1 && copy.clips[0].channels.size() == 2 && copy.clips[0].channels[1].shape == "Blink");
    a::convert_model_space(copy, {1, 1, 2, 1, 0, -1}, 2);
    const auto& mirrored = copy.meshes[0].primitives[0].shapes[0].deltas[0];
    JAGE_CHECK(near(mirrored.position.y, 0.6f) && near(mirrored.normal.x, -0.1f) && near(mirrored.tangent.z, 0.2f));
}

JAGE_TEST(fbx, blend_shape_channel_preserves_in_betweens_and_deform_percent) {
    a::Model model;
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/face.fbx"), bytes));
    JAGE_CHECK(a::load_fbx(bytes, model, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    if (model.meshes.empty() || model.meshes[0].primitives.empty()) { JAGE_CHECK(false); return; }
    const auto& shapes = model.meshes[0].primitives[0].shapes;
    JAGE_CHECK(shapes.size() == 2 && shapes[0].name == "Smile" && shapes[1].name == "Smile");
    if (shapes.size() != 2) return;
    JAGE_CHECK(shapes[0].threshold == 0.5f && shapes[1].threshold == 1 && shapes[0].initial == 0.25f);
    JAGE_CHECK(shapes[0].deltas.size() == 1 && near(shapes[0].deltas[0].position.y, 0.1f));
    JAGE_CHECK(shapes[1].deltas.size() == 1 && near(shapes[1].deltas[0].position.y, 0.3f));
    JAGE_CHECK(model.clips.size() == 1 && model.clips[0].channels.size() == 1 && model.clips[0].channels[0].shape == "Smile" && model.clips[0].channels[0].values.back() == 1);
}

JAGE_TEST(gltf, repeated_target_names_keep_separate_curves_and_round_trip) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/face.gltf"), text));
    const auto at = text.find("Blink");
    if (at == std::string::npos) { JAGE_CHECK(false); return; }
    text.replace(at, 5, "Smile");
    a::Model model, copy;
    JAGE_CHECK(a::load_gltf({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, "", model, error));
    if (!a::deserialize_model(a::serialize_model(model), copy) || copy.meshes.empty() || copy.clips.empty()) { JAGE_CHECK(false); return; }
    const auto& frames = copy.meshes.front().primitives.front().shapes;
    const auto& channels = copy.clips.front().channels;
    JAGE_CHECK(frames.size() == 2 && frames[0].name == "Smile" && frames[1].name != frames[0].name);
    JAGE_CHECK(channels.size() == 2 && frames.size() == 2 && channels[1].shape == frames[1].name);
}

JAGE_TEST(fbx, duplicate_channels_keep_their_own_in_betweens_and_curves) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/face.fbx"), text));
    text.insert(text.find("    AnimationStack:"), R"(    Deformer: 11, "SubDeformer::Smile", "BlendShapeChannel" {
        FullWeights: *1 { a: 100 }
    }
)");
    text.insert(text.find("    C: \"OO\",8,7"), "    C: \"OO\",11,3\n    C: \"OO\",6,11\n");
    text.replace(text.find("9,4,"), 4, "9,11,");
    a::Model model;
    if (!load_fbx_text(text, model, error) || model.meshes.empty() || model.clips.empty()) { JAGE_CHECK(false); return; }
    const auto& frames = model.meshes.front().primitives.front().shapes;
    const auto& channels = model.clips.front().channels;
    JAGE_CHECK(frames.size() == 3 && frames[0].name == frames[1].name && frames[1].name != frames[2].name);
    JAGE_CHECK(frames.size() == 3 && channels.size() == 1 && channels.front().shape == frames[2].name);
}

// Blender's exporter writes one FullWeights value per moved vertex, the weight of the shape key's vertex group.
JAGE_TEST(fbx, a_shape_as_blender_writes_it_keeps_every_vertex) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/face.fbx"), text));
    const auto swap = [&](const std::string& from, const std::string& to) { JAGE_CHECK(text.find(from) != std::string::npos); text.replace(text.find(from), from.size(), to); };
    swap("    C: \"OO\",5,4\n", "");
    swap("*2 { a: 50,100 }", "*3 { a: 40,100,100 }");
    const auto full = text.find("Geometry::Full");
    text.replace(text.find("*1 { a: 1 }", full), 11, "*3 { a: 0,1,2 }");
    text.replace(text.find("*3 { a: 0,0.3,0 }", full), 17, "*9 { a: 0,1,0,0,0.3,0,0,0.2,0 }");
    text.replace(text.find("*3 { a: 0.1,0,0 }", full), 17, "*9 { a: 0,0,0,0.1,0,0,0,0,0 }");
    a::Model model;
    if (!load_fbx_text(text, model, error) || model.meshes.empty()) { JAGE_CHECK(false); return; }
    const auto& shapes = model.meshes.front().primitives.front().shapes;
    JAGE_CHECK(shapes.size() == 1 && shapes[0].name == "Smile" && shapes[0].threshold == 1 && shapes[0].initial == 0.25f && shapes[0].deltas.size() == 3);
    if (shapes.size() != 1 || shapes[0].deltas.size() != 3) return;
    std::array<float, 3> up{};
    for (const auto& d : shapes[0].deltas) up[static_cast<std::size_t>(d.position.y > 0.35f ? 0 : d.position.y > 0.25f ? 1 : 2)] = d.position.y;
    JAGE_CHECK(near(up[0], 0.4f) && near(up[1], 0.3f) && near(up[2], 0.2f));
    JAGE_CHECK(model.clips.size() == 1 && model.clips[0].channels.size() == 1);
}

JAGE_TEST(gltf, shape_weights_that_do_not_fit_are_left_out_and_the_file_loads) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/face.gltf"), text));
    const auto loaded = [&](const std::string& node, a::Model& model) {
        std::string with = text;
        const auto at = with.find("\"mesh\"");
        JAGE_CHECK(at != std::string::npos);
        with.insert(at, node);
        return a::load_gltf({reinterpret_cast<const std::uint8_t*>(with.data()), with.size()}, "", model, error) && !model.meshes.empty();
    };
    a::Model bad, same, own;
    JAGE_CHECK(loaded("\"weights\":[1],", bad) && bad.issues.size() == 1 && bad.meshes.size() == 1);
    JAGE_CHECK(loaded("\"weights\":[0.25,0],", same) && same.issues.empty() && same.meshes.size() == 1);
    JAGE_CHECK(loaded("\"weights\":[0.25,1],", own) && own.issues.empty() && own.meshes.size() == 2 && own.meshes[1].primitives[0].shapes[1].initial == 1);
}

JAGE_TEST(fbx, a_broken_in_between_drops_only_its_channel) {
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/face.fbx"), text));
    text.replace(text.find("50,100"), 6, "50,25");
    a::Model model;
    if (!load_fbx_text(text, model, error) || model.meshes.empty()) { JAGE_CHECK(false); return; }
    const auto& face = model.meshes.front().primitives.front();
    JAGE_CHECK(!face.indices.empty() && face.shapes.empty() && error.empty());
    for (const auto& clip : model.clips) JAGE_CHECK(clip.channels.empty());
}

JAGE_TEST(mesh_derive, static_proxy_scaling_discards_shape_frames) {
    a::Model model;
    std::string error;
    if (!load_fixture("face.gltf", model, error) || model.meshes.empty()) { JAGE_CHECK(false); return; }
    const auto proxy = a::scaled_primitive(model.meshes.front().primitives.front(), {2, 2, 2}, {});
    JAGE_CHECK(proxy.shapes.empty() && near(proxy.positions[1].x, 2));
}

namespace {
// An import's record of a model of `count` triangles, the first corner of the i-th at `at` + i.
a::AssetRecord stored_model(const std::string& folder, int count, float at) {
    a::Model model;
    a::AssetRecord r;
    r.path = "all.glb";
    r.id = a::AssetId{0x4000};
    r.imported = true;
    r.intermediate_dir = folder;
    r.intermediate_files = {"model.bin"};
    for (int i = 0; i < count; ++i) {
        a::MeshPrimitive t;
        const float x = at + static_cast<float>(i);
        t.positions = {{x, 0, 0}, {x + 1, 0, 0}, {x, 1, 0}};
        t.indices = {0, 1, 2};
        t.bounds_min = {x, 0, 0};
        t.bounds_max = {x + 1, 1, 0};
        const std::string name = "Mesh" + std::to_string(i);
        model.meshes.push_back(a::MeshData{name, {t}});
        r.subassets.push_back(a::SubAsset{"mesh:" + name, a::AssetId{0x5000 + static_cast<std::uint64_t>(i)}});
    }
    JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder, "model.bin"), a::serialize_model(model)));
    return r;
}
// Every mesh of the record, each asked for by its name: how many came with the corner `at` says.
int loaded_right(const a::AssetRecord& r, float at) {
    int right = 0;
    for (std::size_t i = 0; i < r.subassets.size(); ++i) {
        std::vector<a::MeshPrimitive> parts;
        jage::core::Sha256 hash;
        std::string error;
        right += a::load_model_primitives(r, r.subassets[i].name, parts, hash, error) && parts.size() == 1 && parts[0].positions[0].x == at + static_cast<float>(i) ? 1 : 0;
    }
    return right;
}
}  // namespace

// Bug: every mesh of a file read and parsed the whole file.
JAGE_TEST(model_reads, a_file_is_read_once_while_a_scope_lives_and_given_back_with_it) {
    const jage::test::TempDir tmp("model-reads", false);
    const a::AssetRecord r = stored_model(p::join(tmp.path(), "one"), 40, 0);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(r.intermediate_dir, "model.bin"), bytes));
    const std::uint64_t before = a::model_files_read();
    std::weak_ptr<const a::ParsedModel> held;
    {
        const a::KeepModels keep;
        JAGE_CHECK(loaded_right(r, 0) == 40);
        { const a::KeepModels inner; JAGE_CHECK(loaded_right(r, 0) == 40); }
        std::map<std::string, a::MeshSkin, std::less<>> skins;
        std::string error;
        JAGE_CHECK(a::load_model_skins(r, skins, error) && skins.empty());
        const auto model = a::read_model(r, error);
        JAGE_CHECK(model != nullptr && model->hash == jage::core::sha256(bytes) && model->bytes == bytes.size());
        held = model;
    }
    std::printf("    81 loads: %llu reads\n", static_cast<unsigned long long>(a::model_files_read() - before));
    JAGE_CHECK(a::model_files_read() - before == 1 && held.expired());
    JAGE_CHECK(loaded_right(r, 0) == 40 && a::model_files_read() - before == 41);  // nobody keeps it: nothing stays
}

JAGE_TEST(model_reads, a_file_written_again_is_read_anew_while_its_old_form_is_held) {
    const jage::test::TempDir tmp("model-reads-again", false);
    const std::string folder = p::join(tmp.path(), "one");
    const a::AssetRecord r = stored_model(folder, 4, 0);
    const a::KeepModels keep;
    std::string error;
    const auto old = a::read_model(r, error);
    JAGE_CHECK(old != nullptr && loaded_right(r, 0) == 4);
    p::sleep_ns(30'000'000);  // past the volume's clock step
    (void)stored_model(folder, 4, 8);
    JAGE_CHECK(loaded_right(r, 8) == 4 && a::read_model(r, error) != old && old->model.meshes[0].primitives[0].positions[0].x == 0);
}

JAGE_TEST(model_reads, threads_that_ask_at_once_share_a_read_and_two_projects_stay_apart) {
    const jage::test::TempDir tmp("model-reads-threads", false);
    const a::AssetRecord one = stored_model(p::join(tmp.path(), "one"), 40, 0), two = stored_model(p::join(tmp.path(), "two"), 40, 100);
    const std::uint64_t before = a::model_files_read();
    std::latch start(8), done(8);
    std::atomic<int> right{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back([&, t] {
        const a::KeepModels keep;
        start.arrive_and_wait();
        right += loaded_right(t % 2 == 0 ? one : two, t % 2 == 0 ? 0.0f : 100.0f);
        done.arrive_and_wait();
    });
    for (std::thread& t : threads) t.join();
    std::printf("    8 threads, two files: %llu reads, %d meshes right\n", static_cast<unsigned long long>(a::model_files_read() - before), right.load());
    JAGE_CHECK(right.load() == 8 * 40 && a::model_files_read() - before == 2);
}

// Bug, seen by the thread sanitizer: the clean-up looked at a file's model without the lock its last reader wrote it under.
JAGE_TEST(model_reads, threads_with_files_of_their_own_come_and_go) {
    const jage::test::TempDir tmp("model-reads-own", false);
    constexpr int kThreads = 4, kFiles = 7, kRounds = 40;
    std::vector<a::AssetRecord> records;
    for (int i = 0; i < kThreads * kFiles; ++i) records.push_back(stored_model(p::join(tmp.path(), "file" + std::to_string(i)), 2, static_cast<float>(i)));
    const std::uint64_t before = a::model_files_read();
    std::latch start(kThreads);
    std::atomic<int> right{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) threads.emplace_back([&, t] {
        start.arrive_and_wait();
        for (int round = 0; round < kRounds; ++round)
            for (int f = t * kFiles; f < (t + 1) * kFiles; ++f) right += loaded_right(records[static_cast<std::size_t>(f)], static_cast<float>(f));
    });
    for (std::thread& t : threads) t.join();
    const std::uint64_t reads = a::model_files_read() - before;
    std::printf("    %d threads with %d files each, no scope: %d meshes right, %llu reads\n", kThreads, kFiles, right.load(), static_cast<unsigned long long>(reads));
    JAGE_CHECK(right.load() == kThreads * kFiles * kRounds * 2 && reads == static_cast<std::uint64_t>(right.load()));
}

JAGE_TEST(model_reads, a_set_gives_back_what_no_mesh_is_wanted_of_and_holds_its_bytes_and_the_last_one) {
    const jage::test::TempDir tmp("model-reads-set", false);
    a::AssetRecord one = stored_model(p::join(tmp.path(), "one"), 3, 0), two = stored_model(p::join(tmp.path(), "two"), 3, 0), alone = stored_model(p::join(tmp.path(), "alone"), 1, 0);
    two.id = a::AssetId{0x4001};
    two.subassets[1].id = a::AssetId{0x6001};
    std::string error;
    a::KeptModels kept;
    std::weak_ptr<const a::ParsedModel> first, second, single;
    {
        const a::KeepModels keep(kept);
        first = a::read_model(one, error);
        second = a::read_model(two, error);
        single = a::read_model(alone, error);
        JAGE_CHECK(!first.expired() && !second.expired() && !single.expired());
    }
    JAGE_CHECK(!first.expired() && !second.expired() && single.expired());  // a file of one mesh has no next load
    JAGE_CHECK(kept.take_unwanted([](std::uint64_t mesh) { return mesh == 0x6001; }).size() == 1);
    JAGE_CHECK(first.expired() && !second.expired());
    JAGE_CHECK(kept.take_all().size() == 1);
    JAGE_CHECK(kept.empty() && second.expired());
    a::KeptModels small([](std::uint64_t bytes) { return bytes <= 1; });
    const a::KeepModels keep(small);
    first = a::read_model(one, error);
    JAGE_CHECK(!first.expired());
    JAGE_CHECK(small.fits(one) && small.fits(alone) && !small.fits(two) && small.holds(0x5002) && small.model_of(0x5002) == first.lock() && !small.holds(0x6001));
    second = a::read_model(two, error);
    JAGE_CHECK(first.expired() && !second.expired() && small.assets().size() == 4 && small.model_of(0x6001) == second.lock());
    // one on its way counts as held
    a::KeptModels coming([](std::uint64_t bytes) { return bytes <= 1; });
    JAGE_CHECK(coming.fits(two));
    coming.expect(one);
    JAGE_CHECK(!coming.fits(two) && coming.fits(one) && coming.fits(alone));
    coming.arrived(one.id.value);
    JAGE_CHECK(coming.fits(two));
    // Bug: two loaders asked for a place for two files before either read began, and both got one.
    JAGE_CHECK(coming.expect_if_fits(two) && !coming.expect_if_fits(one) && coming.expect_if_fits(two) && coming.expect_if_fits(alone));
    coming.arrived(two.id.value);
    JAGE_CHECK(coming.expect_if_fits(one));
}

namespace {
// a glTF with its buffer and a texture beside it, stamped two minutes back; the buffer's first vertex can be moved
struct ModelInParts {
    const jage::test::TempDir tmp{"assets-model-parts", false};
    const std::string root = tmp.path(), gltf = p::join(root, "assets/props/scene.gltf"), bin = p::join(root, "assets/props/scene.bin"), png = p::join(root, "assets/props/crate_albedo.png");
    std::vector<std::uint8_t> buffer;
    std::int64_t stamp = (p::wall_ns() / 1'000'000'000 - 120) * 1'000'000'000;

    ModelInParts() {
        JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
        for (const auto& [name, to] : {std::pair{"model/scene.gltf", gltf}, std::pair{"model/scene.bin", bin}, std::pair{"model/crate_albedo.png", png}}) {
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(fixtures(), name), bytes) && p::write_file(to, bytes) && force_stamp(to, stamp) == stamp);
            if (to == bin) buffer = std::move(bytes);
        }
    }
    void move_vertex(float x) {
        stamp += 1'000'000'000;
        std::memcpy(buffer.data(), &x, sizeof(float));
        JAGE_CHECK(p::write_file(bin, buffer) && force_stamp(bin, stamp) == stamp);
    }
    [[nodiscard]] static float first_x(a::Database& db, a::AssetId id) {
        std::vector<a::MeshPrimitive> prims;
        jage::core::Sha256 hash;
        std::string error;
        return a::load_model_primitives(db, id, prims, hash, error) && !prims.empty() && !prims[0].positions.empty() ? prims[0].positions[0].x : -1e9f;
    }
};
}  // namespace

JAGE_TEST(model_db, a_changed_buffer_or_texture_reaches_the_next_play) {
    ModelInParts m;
    a::AssetId id;
    float x = 0;
    {
        a::Database editor(m.root);
        JAGE_CHECK(editor.open());
        editor.scan();
        JAGE_CHECK(editor.save());
        const auto r = editor.find_path("props/scene.gltf");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r == nullptr) return;
        id = r->id;
        x = ModelInParts::first_x(editor, id);
    }
    // what a play shows, how often it imported and the import's folder
    struct Shown { float x; std::size_t imports; std::string folder; };
    const auto play = [&] {
        a::Database db(m.root);
        JAGE_CHECK(db.open());
        const float seen = ModelInParts::first_x(db, id);
        (void)ModelInParts::first_x(db, id);
        const auto r = db.find(id);
        return Shown{seen, db.imports_run(), r != nullptr ? r->intermediate_dir : std::string()};
    };
    const Shown same = play();
    JAGE_CHECK(near(same.x, x) && same.imports == 0);
    m.move_vertex(x + 0.5f);
    const Shown moved = play();
    JAGE_CHECK(near(moved.x, x + 0.5f) && moved.imports == 1 && moved.folder != same.folder);
    const Shown kept = play();
    JAGE_CHECK(near(kept.x, x + 0.5f) && kept.imports == 0 && kept.folder == moved.folder);
    m.move_vertex(x);  // the bytes of the first import: the index still says the buffer is what it was
    const Shown back = play();
    JAGE_CHECK(near(back.x, x) && back.folder == same.folder);
    std::vector<std::uint8_t> picture;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_albedo.png"), picture));
    picture.push_back(0);  // behind the last chunk: another file, the same picture
    JAGE_CHECK(p::write_file(m.png, picture));
    const Shown painted = play();
    JAGE_CHECK(painted.imports == 1 && painted.folder != back.folder);

    JAGE_CHECK(p::write_text(m.gltf, "{"));
    {
        a::Database db(m.root);
        JAGE_CHECK(db.open());
        a::AssetRecord r;
        JAGE_CHECK(!db.ensure_imported(id, r) && !r.imported && !r.error.empty());
    }
    JAGE_CHECK(p::remove_file(m.gltf));
    const Shown gone = play();
    JAGE_CHECK(gone.imports == 0 && gone.folder == painted.folder && near(gone.x, x));
}

JAGE_TEST(model_db, a_changed_buffer_the_project_ignores_reaches_the_editor) {
    ModelInParts m;
    JAGE_CHECK(p::write_text(p::join(m.root, "assets/.ignore"), "*.bin\n"));
    a::AssetId id;
    float x = 0;
    {
        a::Database editor(m.root);
        JAGE_CHECK(editor.open());
        editor.scan();
        const auto r = editor.find_path("props/scene.gltf");
        JAGE_CHECK(r != nullptr && r->imported && editor.find_path("props/scene.bin") == nullptr);
        if (r == nullptr) return;
        id = r->id;
        x = ModelInParts::first_x(editor, id);
        const std::size_t first = editor.imports_run();
        editor.scan();
        JAGE_CHECK(editor.imports_run() == first);
        m.move_vertex(x + 1);
        editor.scan();
        JAGE_CHECK(near(ModelInParts::first_x(editor, id), x + 1) && editor.imports_run() == first + 1);
        JAGE_CHECK(editor.save());
    }
    m.move_vertex(x + 2);  // while no editor watched
    a::Database editor(m.root);
    JAGE_CHECK(editor.open());
    editor.scan();
    JAGE_CHECK(near(ModelInParts::first_x(editor, id), x + 2) && editor.imports_run() == 1);
}
