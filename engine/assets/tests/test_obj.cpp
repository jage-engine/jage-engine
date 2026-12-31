#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace js = jage::core::json;

namespace {
std::string& error_of_test() { static std::string e; return e; }
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
std::span<const std::uint8_t> bytes_of(const std::string& s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }
// An OBJ from text, its libraries from `files`; `asked` lists every path the reader was asked for.
bool load(const std::string& obj, a::Model& m, std::string& error, const std::map<std::string, std::string>& files = {}, std::vector<std::string>* asked = nullptr) {
    error.clear();
    const a::ObjFileReader read = [&](const std::string& rel, std::vector<std::uint8_t>& out) {
        if (asked != nullptr) asked->push_back(rel);
        const auto it = files.find(rel);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    };
    return a::load_obj(bytes_of(obj), read, m, error);
}
bool load_crate(a::Model& m, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!p::read_file(p::join(fixtures(), "model/crate.obj"), bytes)) { error = "cannot read crate.obj"; return false; }
    return a::load_obj(bytes, p::join(fixtures(), "model"), m, error);
}
bool same(const a::Vec3& x, const a::Vec3& y) { return x.x == y.x && x.y == y.y && x.z == y.z; }
bool near(float x, float y, float eps = 1e-5f) { return std::fabs(x - y) <= eps; }
bool has_issue(const a::Model& m, std::string_view text) { for (const std::string& i : m.issues) if (i.find(text) != std::string::npos) return true; return false; }
// twice the signed area of a triangle seen along +y, and whether all of a primitive's triangles face +y
double area_y(const a::MeshPrimitive& q, std::size_t t) {
    const a::Vec3 &u = q.positions[q.indices[t * 3]], &v = q.positions[q.indices[t * 3 + 1]], &w = q.positions[q.indices[t * 3 + 2]];
    const auto d = [](float x) { return static_cast<double>(x); };
    return -((d(v.x) - d(u.x)) * (d(w.z) - d(u.z)) - (d(v.z) - d(u.z)) * (d(w.x) - d(u.x)));
}
double total_area_facing_up(const a::MeshPrimitive& q, bool& all_up) {
    double sum = 0;
    all_up = true;
    for (std::size_t t = 0; t * 3 < q.indices.size(); ++t) { const double ar = area_y(q, t); all_up = all_up && ar > 0; sum += ar / 2; }
    return sum;
}
}  // namespace

// The reference: the crate's cube written out by its face list (one vertex per corner, a fan per quad), its L-shaped lid as four up-facing triangles.
JAGE_TEST(obj, a_crate_with_an_object_a_group_normals_uvs_and_a_material_library_imports_as_its_reference) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_crate(m, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(m.meshes.size() == 2 && m.nodes.size() == 2 && m.roots == std::vector<int>({0, 1}) && m.materials.size() == 2);
    if (m.meshes.size() != 2 || m.materials.size() != 2) return;
    JAGE_CHECK(m.meshes[0].name == "Crate" && m.meshes[1].name == "Lid" && m.nodes[0].name == "Crate" && m.nodes[0].mesh == 0 && m.nodes[1].mesh == 1);
    JAGE_CHECK(m.external_files == std::vector<std::string>({"crate.mtl"}) && m.issues.empty());
    const a::Vec3 v[8] = {{-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}};
    const a::Vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    const int faces[6][4] = {{1, 2, 3, 4}, {6, 5, 8, 7}, {2, 6, 7, 3}, {5, 1, 4, 8}, {4, 3, 7, 8}, {5, 6, 2, 1}};
    const a::Vec2 uv[4] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};  // OBJ's v grows up the image, JAGE's down
    a::MeshPrimitive ref;
    for (int f = 0; f < 6; ++f) {
        const std::uint32_t base = static_cast<std::uint32_t>(ref.positions.size());
        for (int k = 0; k < 4; ++k) { ref.positions.push_back(v[faces[f][k] - 1]); ref.normals.push_back(n[f]); ref.uv0.push_back(uv[k]); }
        for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) ref.indices.push_back(base + i);
    }
    const a::MeshPrimitive& crate = m.meshes[0].primitives[0];
    bool streams = m.meshes[0].primitives.size() == 1 && crate.positions.size() == 24 && crate.normals.size() == 24 && crate.uv0.size() == 24 && crate.indices == ref.indices && crate.material == 0 && crate.name == "Crate";
    for (std::size_t i = 0; streams && i < 24; ++i) streams = same(crate.positions[i], ref.positions[i]) && same(crate.normals[i], ref.normals[i]) && crate.uv0[i].x == ref.uv0[i].x && crate.uv0[i].y == ref.uv0[i].y;
    JAGE_CHECK(streams && crate.tangents.size() == 24 && crate.colors.empty() && same(crate.bounds_min, {-0.5f, -0.5f, -0.5f}) && same(crate.bounds_max, {0.5f, 0.5f, 0.5f}));
    // the lid: no normals in the file, so calculated ones, all up; the concave L clipped into four triangles covering its area of 3
    const a::MeshPrimitive& lid = m.meshes[1].primitives[0];
    bool up = false;
    const double area = total_area_facing_up(lid, up);
    JAGE_CHECK(lid.material == 1 && lid.positions.size() == 6 && lid.indices.size() == 12 && lid.uv0.empty() && up && std::fabs(area - 3.0) < 1e-9);
    bool normals_up = lid.normals.size() == 6;
    for (const a::Vec3& q : lid.normals) normals_up = normals_up && near(q.x, 0) && near(q.y, 1) && near(q.z, 0);
    JAGE_CHECK(normals_up && lid.smoothing_groups.size() == 4);
    // Wood: Ns 225 is roughness 0.5 on the curve of Blender's exporter, the albedo tiled twice, a normal map at half strength
    const a::MaterialData& wood = m.materials[0];
    JAGE_CHECK(wood.name == "Wood" && near(wood.base_color.x, 0.8f) && near(wood.base_color.y, 0.6f) && near(wood.base_color.z, 0.4f) && wood.base_color.w == 1 && wood.alpha == a::MaterialData::Alpha::Opaque);
    JAGE_CHECK(wood.metallic == 0 && wood.roughness == 0.5f && wood.base_color_texture.image == "crate_albedo.png" && wood.base_color_texture.uv_scale.x == 2 && wood.base_color_texture.uv_scale.y == 2 && wood.base_color_texture.uv_offset.y == -1);
    JAGE_CHECK(wood.normal_texture.image == "crate_normal.png" && wood.normal_scale == 0.5f && wood.metallic_roughness_texture.image.empty() && wood.emissive_texture.image.empty());
    JAGE_CHECK(wood.opacity_texture.image == "crate_mask.png");  // its own image: the import puts it into the albedo's alpha
    // Metal: Pm wins over Ns, map_Pr makes the roughness factor 1, d 0.5 blends, Ke tints the emission map; map_Ks is no metallic-roughness data and is left out
    const a::MaterialData& metal = m.materials[1];
    JAGE_CHECK(metal.name == "Metal" && metal.roughness == 1 && metal.metallic == 1 && metal.base_color.w == 0.5f && metal.alpha == a::MaterialData::Alpha::Blend);
    JAGE_CHECK(metal.metallic_roughness_texture.image == "crate_mask.png" && metal.metallic_map_gray && metal.roughness_texture.image == "crate_rough.png");
    JAGE_CHECK(same(metal.emissive, {1, 0.5f, 0}) && metal.emissive_texture.image == "glow.png");
    JAGE_CHECK(m.images == std::vector<std::string>({"crate_albedo.png", "crate_normal.png", "crate_mask.png", "glow.png", "crate_rough.png"}));
    // the intermediate is the same bytes on every machine
    a::apply_model_import_settings(m, a::ModelImportSettings{});
    std::vector<std::uint8_t> bin;
    JAGE_CHECK(a::serialize_model_checked(m, bin, error));
    const std::string hash = jage::core::sha256(bin).hex();
    std::printf("    intermediate sha256 %s\n", hash.c_str());
    JAGE_CHECK(hash == "1ea1444e19ec88b9a01cfaa30cc1e3f3c4066b8dd403b1911044b2694ed49b5a");
    a::Model again;
    std::vector<std::uint8_t> bin2;
    JAGE_CHECK(load_crate(again, error));
    a::apply_model_import_settings(again, a::ModelImportSettings{});
    JAGE_CHECK(a::serialize_model_checked(again, bin2, error) && bin2 == bin);
}

JAGE_TEST(obj, the_import_settings_scale_and_turn_an_obj_as_they_do_an_fbx) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load_crate(m, error));
    js::Value settings;
    js::ParseError pe;
    JAGE_CHECK(js::parse(R"({"unit":"cm","scale_factor":2,"axes":"z_up"})", settings, pe));
    a::ModelImportSettings s;
    JAGE_CHECK(a::parse_model_import_settings(settings, s, error));
    a::apply_model_import_settings(m, s);
    // a Z-up file's (2, 1, 0) is JAGE's (2, 0, -1), in centimetres twice: (0.04, 0, -0.02); its up (0, 0, 1) is JAGE's +Y
    const a::MeshPrimitive& lid = m.meshes.size() == 2 ? m.meshes[1].primitives[0] : a::MeshPrimitive{};
    JAGE_CHECK(lid.positions.size() == 6 && std::any_of(lid.positions.begin(), lid.positions.end(), [](const a::Vec3& q) { return near(q.x, 0.04f) && near(q.y, 0) && near(q.z, -0.02f); }));
    const a::MeshPrimitive& crate = m.meshes.size() == 2 ? m.meshes[0].primitives[0] : a::MeshPrimitive{};
    JAGE_CHECK(crate.normals.size() == 24 && near(crate.normals[0].x, 0) && near(crate.normals[0].y, 1) && near(crate.normals[0].z, 0));
}

JAGE_TEST(obj, vertex_colours_tint_a_default_material_and_a_corner_without_uv_reads_zero) {
    a::Model m;
    std::string error;
    JAGE_CHECK(load("v 0 0 0 1 0 0\nv 1 0 0 0 1 0\nv 0 0 -1\nv 1 0 -1 0 0 1 0.5\nvt 0.25 0.75\nf 1/1 2/1 3/1\nf 2 4 3\n", m, error));
    JAGE_CHECK(m.meshes.size() == 1 && m.meshes[0].name == "default" && m.materials.size() == 1 && m.materials[0].name == "default" && m.materials[0].vertex_colors);
    if (m.meshes.size() != 1) return;
    const a::MeshPrimitive& q = m.meshes[0].primitives[0];
    JAGE_CHECK(q.material == 0 && q.positions.size() == 6 && q.colors.size() == 6 && q.uv0.size() == 6);
    // the corners 1/1, 2/1, 3/1, then 2, 4 without a texture coordinate: OBJ's (0, 0) is JAGE's (0, 1)
    JAGE_CHECK(q.colors[0].x == 1 && q.colors[0].y == 0 && q.colors[2].x == 1 && q.colors[2].y == 1 && q.colors[2].w == 1 && q.colors[4].z == 1 && q.colors[4].w == 0.5f);
    JAGE_CHECK(q.uv0[0].x == 0.25f && q.uv0[0].y == 0.25f && q.uv0[3].x == 0 && q.uv0[3].y == 1);
    // an uncoloured file keeps faces without usemtl on no material
    a::Model plain;
    JAGE_CHECK(load("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n", plain, error) && plain.materials.empty() && plain.meshes.size() == 1 && plain.meshes[0].primitives[0].material == -1);
}

JAGE_TEST(obj, missing_normals_smooth_by_the_files_smoothing_groups_else_by_the_angle) {
    // two faces folded by 90 degrees along the edge 1-2
    const std::string body = "v 0 0 0\nv 1 0 0\nv 1 0 -1\nv 0 0 -1\nv 0 -1 0\nv 1 -1 0\n";
    const auto normal_at_edge = [&](const std::string& groups1, const std::string& groups2, a::Vec3& out) {
        a::Model m;
        std::string error;
        if (!load(body + groups1 + "f 1 2 3 4\n" + groups2 + "f 5 6 2 1\n", m, error) || m.meshes.size() != 1) return false;
        const a::MeshPrimitive& q = m.meshes[0].primitives[0];
        for (std::size_t i = 0; i < q.positions.size(); ++i) if (same(q.positions[i], {0, 0, 0}) && q.normals[i].y > 0.5f) { out = q.normals[i]; return true; }
        return false;
    };
    a::Vec3 shared, split, by_angle;
    JAGE_CHECK(normal_at_edge("s 1\n", "", shared) && near(shared.y, std::sqrt(0.5f)) && near(shared.z, std::sqrt(0.5f)));
    JAGE_CHECK(normal_at_edge("s 1\n", "s 2\n", split) && near(split.y, 1) && near(split.z, 0));
    JAGE_CHECK(normal_at_edge("", "", by_angle) && near(by_angle.y, 1) && near(by_angle.z, 0));  // 90 degrees is above the 60 degrees of the rule
    a::Model off;
    std::string error;
    JAGE_CHECK(load(body + "s 1\nf 1 2 3 4\ns off\nf 5 6 2 1\n", off, error) && off.meshes[0].primitives[0].positions.size() == 8);
}

JAGE_TEST(obj, polygons_triangulate_concave_by_ear_clipping_convex_as_a_fan_and_long_or_crossed_ones_as_a_fan) {
    // a U of eight corners in the plane y = 0, area 5
    a::Model u;
    std::string error;
    JAGE_CHECK(load("v 0 0 0\nv 3 0 0\nv 3 0 -2\nv 2 0 -2\nv 2 0 -1\nv 1 0 -1\nv 1 0 -2\nv 0 0 -2\nf 1 2 3 4 5 6 7 8\n", u, error));
    bool up = false;
    JAGE_CHECK(u.meshes.size() == 1 && u.meshes[0].primitives[0].indices.size() == 18 && std::fabs(total_area_facing_up(u.meshes[0].primitives[0], up) - 5.0) < 1e-9 && up);
    // a circle of 200 corners is fanned, and a crossed bowtie gives two triangles and no failure
    std::string circle;
    for (int i = 0; i < 200; ++i) { char line[96]; std::snprintf(line, sizeof line, "v %.6f 0 %.6f\n", std::cos(i * 6.283185307179586 / 200), -std::sin(i * 6.283185307179586 / 200)); circle += line; }
    circle += "f";
    for (int i = 1; i <= 200; ++i) circle += " " + std::to_string(i);
    a::Model c, bow;
    JAGE_CHECK(load(circle + "\n", c, error) && c.meshes[0].primitives[0].indices.size() == 198 * 3);
    JAGE_CHECK(load("v 0 0 0\nv 1 0 -1\nv 1 0 0\nv 0 0 -1\nf 1 2 3 4\n", bow, error) && bow.meshes[0].primitives[0].indices.size() == 6);
}

JAGE_TEST(obj, groups_and_objects_split_meshes_a_name_given_again_continues_its_mesh_and_materials_split_primitives) {
    const std::string lib = "newmtl A\nKd 1 0 0\nnewmtl B\nKd 0 1 0\n";
    a::Model m;
    std::string error;
    JAGE_CHECK(load("mtllib m.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\ng Left\nusemtl A\nf 1 2 3\ng Right\nf 1 2 3\ng Left\nusemtl B\nf 1 2 3\nusemtl Missing\nf 1 2 3\n", m, error, {{"m.mtl", lib}}));
    JAGE_CHECK(m.meshes.size() == 2 && m.meshes[0].name == "Left" && m.meshes[1].name == "Right" && m.materials.size() == 3);
    if (m.meshes.size() != 2 || m.materials.size() != 3) return;
    JAGE_CHECK(m.meshes[0].primitives.size() == 3 && m.meshes[0].primitives[0].name == "Left.0" && m.meshes[0].primitives[2].name == "Left.2" && m.meshes[0].primitives[1].material == 1 && m.meshes[1].primitives.size() == 1 && m.meshes[1].primitives[0].material == 0);
    JAGE_CHECK(m.materials[0].base_color.x == 1 && m.materials[1].base_color.y == 1 && m.materials[2].name == "Missing" && m.materials[2].base_color.x == 1 && has_issue(m, "material Missing is in no material library"));
}

JAGE_TEST(obj, an_obj_in_a_project_imports_as_a_model_and_a_changed_material_library_imports_it_again) {
    jage::jobs::start();
    const jage::test::TempDir tmp("assets-obj", false);
    const std::string& root = tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/props")));
    for (const char* f : {"crate.obj", "crate.mtl", "crate_albedo.png", "crate_mask.png", "crate_rough.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "model"), f), bytes) && p::write_file(p::join(p::join(root, "assets/props"), f), bytes));
    }
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    const auto r = db.find_path("props/crate.obj");
    JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Model);
    if (r == nullptr || !r->imported) { if (r != nullptr) std::printf("    %s\n", r->error.c_str()); jage::jobs::stop(); return; }
    std::vector<std::string> subs;
    for (const a::SubAsset& s : r->subassets) subs.push_back(s.name);
    JAGE_CHECK(subs == std::vector<std::string>({"mesh:Crate", "mesh:Lid", "material:Wood", "material:Metal", "texture:material0.base_color", "texture:material1.metallic_roughness"}));
    const auto dep = [&](const std::string& d) { return std::find(r->dependencies.begin(), r->dependencies.end(), d) != r->dependencies.end(); };
    JAGE_CHECK(dep("props/crate.mtl") && dep("props/crate_albedo.png"));
    const js::Value* w = r->metadata.find("warnings");
    std::string warnings;
    if (w != nullptr) for (const js::Value& x : w->as_array()) warnings += x.as_string() + "\n";
    JAGE_CHECK(warnings.find("texture crate_normal.png not found") != std::string::npos && warnings.find("texture glow.png not found") != std::string::npos);
    // the combined maps: the albedo with the mask in its alpha, and the roughness map in green beside the grey metallic map in blue
    {
        std::vector<std::uint8_t> inter;
        a::Model im;
        JAGE_CHECK(p::read_file(p::join(r->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, im) && im.materials.size() == 2);
        std::vector<std::uint8_t> albedo_bytes, mask_bytes, rough_bytes;
        a::Image albedo, mask, rough, base, mr;
        JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_albedo.png"), albedo_bytes) && a::decode_image_rgba8(albedo_bytes, albedo, error_of_test()));
        JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_mask.png"), mask_bytes) && a::decode_image_rgba8(mask_bytes, mask, error_of_test()));
        JAGE_CHECK(p::read_file(p::join(fixtures(), "model/crate_rough.png"), rough_bytes) && a::decode_image_rgba8(rough_bytes, rough, error_of_test()));
        const auto embedded = [&](const std::string& name, a::Image& out) {
            std::size_t slot = 0;
            for (const std::string& n : im.images) { if (n == name) break; if (n.starts_with("embedded:")) ++slot; }
            return slot < im.embedded_images.size() && a::decode_image_rgba8(im.embedded_images[slot], out, error_of_test());
        };
        if (im.materials.size() == 2) {
            JAGE_CHECK(im.materials[0].base_color_texture.image == "embedded:material0.base_color" && im.materials[0].alpha == a::MaterialData::Alpha::Mask && im.materials[0].base_color_texture.uv_scale.x == 2);
            JAGE_CHECK(im.materials[1].metallic_roughness_texture.image == "embedded:material1.metallic_roughness" && !im.materials[1].metallic_map_gray && im.materials[1].metallic == 1 && im.materials[1].roughness == 1);
        }
        bool pixels = embedded("embedded:material0.base_color", base) && base.width == 8 && base.height == 8;
        for (std::uint32_t y = 0; pixels && y < 8; ++y)
            for (std::uint32_t x = 0; pixels && x < 8; ++x) {
                const std::size_t i = (y * 8 + x) * 4;
                pixels = base.pixels[i] == albedo.pixels[i] && base.pixels[i + 1] == albedo.pixels[i + 1] && base.pixels[i + 2] == albedo.pixels[i + 2] && base.pixels[i + 3] == mask.pixels[((y / 4) * 2 + x / 4) * 4];
            }
        JAGE_CHECK(pixels);
        bool packed = embedded("embedded:material1.metallic_roughness", mr) && mr.width == 2 && mr.height == 2;
        for (std::uint32_t y = 0; packed && y < 2; ++y)
            for (std::uint32_t x = 0; packed && x < 2; ++x) {
                const std::size_t i = (y * 2 + x) * 4;
                packed = mr.pixels[i + 1] == rough.pixels[((y * 2) * 4 + x * 2) * 4] && mr.pixels[i + 2] == mask.pixels[i] && mr.pixels[i] == 255 && mr.pixels[i + 3] == 255;
            }
        JAGE_CHECK(packed);
    }
    std::string mtl;
    JAGE_CHECK(p::read_text(p::join(root, "assets/props/crate.mtl"), mtl));
    const std::size_t kd = mtl.find("Kd 0.800000 0.600000 0.400000");
    JAGE_CHECK(kd != std::string::npos);
    if (kd != std::string::npos) mtl.replace(kd, 29, "Kd 0.100000 0.200000 0.300000");
    JAGE_CHECK(p::write_text(p::join(root, "assets/props/crate.mtl"), mtl));
    db.scan();
    const auto again = db.find_path("props/crate.obj");
    std::vector<std::uint8_t> inter;
    a::Model m;
    JAGE_CHECK(again != nullptr && again->imported && p::read_file(p::join(again->intermediate_dir, "model.bin"), inter) && a::deserialize_model(inter, m));
    JAGE_CHECK(m.materials.size() == 2 && near(m.materials[0].base_color.x, 0.1f) && near(m.materials[0].base_color.z, 0.3f));
    jage::jobs::stop();
}

JAGE_TEST(obj_malformed, a_malformed_statement_fails_the_load_naming_its_line) {
    const struct { const char* text; const char* says; } cases[] = {
        {"v 1 2\n", "obj: line 1: v needs"},
        {"v 0 0 0\nv 1 0 0\nf 1 2\n", "obj: line 3: a face of fewer than three corners"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 4\n", "obj: line 4: vertex index 4 of face corner 4 is outside the 3 defined before it"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 0 1 2\n", "obj: line 4: vertex index 0"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf -4 -2 -1\n", "obj: line 4: vertex index -4"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1/1 2/1 3/1\n", "obj: line 4: texture coordinate index 1"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1//2 2//1 3//1\n", "obj: line 4: normal index 2"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\n" "vn 0 0 1\nf 1/1/1/1 2 3\n", "obj: line 6: malformed face corner 1/1/1/1"},
        {"v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 x\n", "obj: line 4: malformed face corner x"},
        {"v 1e39 0 0\n", "obj: line 1: not a finite number: 1e39"},
        {"v nan 0 0\n", "obj: line 1: not a finite number: nan"},
        {"v 0x10 0 0\n", "obj: line 1: not a finite number: 0x10"},
        {"vt 0.5 abc\n", "obj: line 1: not a finite number in vt"},
        {"vn 0 1\n", "obj: line 1: vn needs x y z"},
        {"s smooth\n", "obj: line 1: s needs a group number or off"},
        {"mtllib\n", "obj: line 1: mtllib without a file name"},
        // a continued line counts as the lines it spans, CR LF ends a line
        {"# crate\r\nv 0 0 \\\r\n0\r\nv 1 0 0\r\nv 0 1\r\n", "obj: line 5: v needs"},
    };
    for (const auto& c : cases) {
        a::Model m;
        std::string error;
        const bool ok = load(c.text, m, error);
        JAGE_CHECK(!ok && error.find(c.says) != std::string::npos);
        if (ok || error.find(c.says) == std::string::npos) std::printf("    expected \"%s\", got \"%s\"\n", c.says, error.c_str());
    }
    a::Model m;
    std::string error;
    JAGE_CHECK(!load("mtllib m.mtl\n", m, error, {{"m.mtl", "newmtl A\nKd 1 1 1\nKd red\n"}}) && error == "mtl m.mtl: line 3: Kd needs one to three numbers");
    JAGE_CHECK(!load("mtllib m.mtl\n", m, error, {{"m.mtl", "newmtl A\nmap_Kd -o\n"}}) && error == "mtl m.mtl: line 2: the texture option -o without a number");
    JAGE_CHECK(!load("mtllib m.mtl\n", m, error, {{"m.mtl", "newmtl A\nmap_Kd -bm 0.5\n"}}) && error == "mtl m.mtl: line 2: a texture statement without a file name");
}

JAGE_TEST(obj_malformed, a_library_needs_a_file_name_even_after_the_fallback_to_a_sibling) {
    std::string input, error;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "model/parent-library.obj"), input));
    a::Model m;
    std::vector<std::string> asked;
    JAGE_CHECK(load(input, m, error, {}, &asked));
    JAGE_CHECK(asked.empty() && m.external_files.empty() && has_issue(m, "mtllib .."));
    JAGE_CHECK(load("mtllib .\nmtllib ../..\nmtllib mats/..\nmtllib ../\nmtllib C:\\pack\\.\nmtllib sub/../good.mtl\n",
                    m, error, {{"good.mtl", ""}}, &asked));
    JAGE_CHECK(asked == std::vector<std::string>({"good.mtl"}) && m.external_files == asked);
}

JAGE_TEST(obj_malformed, a_library_outside_the_folder_is_read_by_its_name_beside_the_model_and_a_missing_one_imports_white) {
    a::Model m;
    std::string error;
    std::vector<std::string> asked;
    JAGE_CHECK(load("mtllib ../../secret.mtl\nmtllib C:\\pack\\mats.mtl\nmtllib gone.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl A\nf 1 2 3\n", m, error, {{"mats.mtl", "newmtl A\nKd 0 0 1\n"}}, &asked));
    JAGE_CHECK(asked == std::vector<std::string>({"secret.mtl", "mats.mtl", "gone.mtl"}) && m.external_files == asked);
    JAGE_CHECK(has_issue(m, "mtllib ../../secret.mtl leaves the model's folder") && has_issue(m, "material library gone.mtl not found") && has_issue(m, "material library secret.mtl not found"));
    JAGE_CHECK(m.materials.size() == 1 && m.materials[0].base_color.z == 1 && m.materials[0].base_color.x == 0);
    // a name with blanks is one file when it opens, else a list
    a::Model spaced, listed;
    JAGE_CHECK(load("mtllib my mats.mtl\n", spaced, error, {{"my mats.mtl", "newmtl A\n"}}) && spaced.external_files == std::vector<std::string>({"my mats.mtl"}));
    JAGE_CHECK(load("mtllib a.mtl b.mtl\n", listed, error, {{"a.mtl", ""}, {"b.mtl", ""}}) && listed.external_files == std::vector<std::string>({"a.mtl", "b.mtl"}) && listed.issues.empty());
}

JAGE_TEST(obj_malformed, separate_maps_wait_for_the_import_lines_and_points_left_out_are_issues_and_texture_options_are_skipped_by_their_arity) {
    const std::string lib = "Kd 1 1 1\nnewmtl A\nmap_Kd -clamp on -mm 0 1 -o 0.5 0.25 -imfchan l my albedo.png\nbump -bm 2 height.png\nnorm -bm 0.5 normal.png\nmap_bump other.png\nmap_d mask.png\nmap_Pr rough.png\nmap_Pm metal.png\n"
                            "newmtl B\nmap_Kd leaf.png\nmap_d leaf.png\nTr 0.25\n";
    a::Model m;
    std::string error;
    JAGE_CHECK(load("mtllib m.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl A\nf 1 2 3\nl 1 2\np 1\nusemtl B\nf 1 2 3 # done\n", m, error, {{"m.mtl", lib}}));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(m.materials.size() == 2);
    if (m.materials.size() != 2) return;
    const a::MaterialData& x = m.materials[0];
    JAGE_CHECK(x.base_color_texture.image == "my albedo.png" && x.base_color_texture.uv_offset.x == 0.5f && x.base_color_texture.uv_offset.y == -0.25f);
    JAGE_CHECK(x.normal_texture.image == "normal.png" && x.normal_scale == 0.5f && x.metallic_roughness_texture.image == "metal.png" && x.metallic_map_gray && x.alpha == a::MaterialData::Alpha::Opaque);
    JAGE_CHECK(x.roughness_texture.image == "rough.png" && x.roughness == 1 && x.opacity_texture.image == "mask.png" && has_issue(m, "1 line elements (l) left out") && has_issue(m, "1 point elements (p) left out"));
    // the same image as the base colour map: its alpha cuts out; Tr is the opacity's complement
    JAGE_CHECK(m.materials[1].alpha == a::MaterialData::Alpha::Blend && m.materials[1].base_color.w == 0.75f);
    a::Model cut;
    JAGE_CHECK(load("mtllib m.mtl\nusemtl B\n", cut, error, {{"m.mtl", "newmtl B\nmap_Kd leaf.png\nmap_d leaf.png\n"}}) && cut.materials.size() == 1 && cut.materials[0].alpha == a::MaterialData::Alpha::Mask);
}
