#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {

float dist3(const a::Vec3& x, const a::Vec3& y) { return std::max({std::fabs(x.x - y.x), std::fabs(x.y - y.y), std::fabs(x.z - y.z)}); }
float dist2(const a::Vec2& x, const a::Vec2& y) { return std::max(std::fabs(x.x - y.x), std::fabs(x.y - y.y)); }
float dist4(const a::Vec4& x, const a::Vec4& y) { return std::max({std::fabs(x.x - y.x), std::fabs(x.y - y.y), std::fabs(x.z - y.z), std::fabs(x.w - y.w)}); }
float rotation_distance(const a::Vec4& x, const a::Vec4& y) { return std::min(dist4(x, y), dist4(x, a::Vec4{-y.x, -y.y, -y.z, -y.w})); }

// A unit cube, 24 vertices: the side faces use "Concrete", top and bottom "Marker"; a root with a rotated, scaled child and an empty pivot.
a::Model greybox(bool transforms) {
    a::Model m;
    a::MaterialData concrete;
    concrete.name = "Concrete";
    concrete.base_color = {0.5f, 0.5f, 0.55f, 1.0f};
    concrete.metallic = 0.0f;
    concrete.roughness = 0.9f;
    a::MaterialData marker;
    marker.name = "Marker";
    marker.base_color = {0.9f, 0.4f, 0.1f, 1.0f};
    marker.metallic = 0.25f;
    marker.roughness = 0.3f;
    marker.emissive = {0.2f, 0.1f, 0.0f};
    marker.double_sided = true;
    m.materials = {concrete, marker};
    struct Face { a::Vec3 n, u, v; };
    const Face sides[] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}, {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}}, {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}}};
    const Face caps[] = {{{0, 1, 0}, {0, 0, 1}, {1, 0, 0}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}};
    auto build = [](const Face* faces, std::size_t count, int material) {
        a::MeshPrimitive prim;
        prim.name = "Cube";
        prim.material = material;
        for (std::size_t f = 0; f < count; ++f) {
            const Face& face = faces[f];
            const std::uint32_t base = static_cast<std::uint32_t>(prim.positions.size());
            const float cu[4] = {-1, 1, 1, -1}, cv[4] = {-1, -1, 1, 1};
            for (int k = 0; k < 4; ++k) {
                prim.positions.push_back({0.5f * (face.n.x + cu[k] * face.u.x + cv[k] * face.v.x), 0.5f * (face.n.y + cu[k] * face.u.y + cv[k] * face.v.y), 0.5f * (face.n.z + cu[k] * face.u.z + cv[k] * face.v.z)});
                prim.normals.push_back(face.n);
                prim.uv0.push_back({0.5f + 0.5f * cu[k], 0.5f + 0.5f * cv[k]});
                prim.uv1.push_back({0.25f * (cu[k] + 1.0f) + 0.1f * static_cast<float>(f), 0.125f * (cv[k] + 1.0f)});
                if (material == 0) prim.colors.push_back({0.2f, 0.4f, 0.6f, 1.0f});
            }
            for (const std::uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) prim.indices.push_back(base + k);
        }
        prim.bounds_min = {-0.5f, -0.5f, -0.5f};
        prim.bounds_max = {0.5f, 0.5f, 0.5f};
        a::generate_tangents(prim);
        return prim;
    };
    a::MeshData cube;
    cube.name = "Cube";
    cube.primitives = {build(sides, 4, 0), build(caps, 2, 1)};
    m.meshes.push_back(std::move(cube));
    a::NodeData root, body, pivot;
    root.name = "Greybox";
    root.children = {1, 2};
    body.name = "Cube";
    body.parent = 0;
    body.mesh = 0;
    pivot.name = "Pivot";
    pivot.parent = 0;
    if (transforms) {
        root.translation = {1.0f, 2.0f, 3.0f};
        root.rotation = {0.0f, std::sin(0.2617994f), 0.0f, std::cos(0.2617994f)};
        body.translation = {0.5f, 0.0f, -2.0f};
        const float s = std::sin(0.34906585f) / std::sqrt(14.0f);
        body.rotation = {1.0f * s, 2.0f * s, 3.0f * s, std::cos(0.34906585f)};
        body.scale = {1.0f, 2.0f, 0.5f};
        pivot.translation = {0.0f, 1.0f, 0.0f};
    } else {
        root.translation = {2.0f, 1.0f, -3.0f};
        body.translation = {0.0f, 0.5f, 0.0f};
        pivot.translation = {0.0f, 2.0f, 0.0f};
    }
    m.nodes = {root, body, pivot};
    m.roots = {0};
    return m;
}

bool same_node_tree(const a::Model& x, const a::Model& y, float eps) {
    bool ok = x.nodes.size() == y.nodes.size() && x.roots == y.roots;
    for (std::size_t i = 0; ok && i < x.nodes.size(); ++i) {
        const a::NodeData &nx = x.nodes[i], &ny = y.nodes[i];
        ok &= nx.name == ny.name && nx.parent == ny.parent && nx.children == ny.children && (nx.mesh < 0) == (ny.mesh < 0);
        ok &= dist3(nx.translation, ny.translation) <= eps && dist3(nx.scale, ny.scale) <= eps && rotation_distance(nx.rotation, ny.rotation) <= eps;
    }
    return ok;
}

bool same_materials(const a::Model& x, const a::Model& y, float eps) {
    bool ok = x.materials.size() == y.materials.size();
    for (std::size_t i = 0; ok && i < x.materials.size(); ++i) {
        const a::MaterialData &mx = x.materials[i], &my = y.materials[i];
        ok &= mx.name == my.name && dist4(mx.base_color, my.base_color) <= eps && std::fabs(mx.metallic - my.metallic) <= eps && std::fabs(mx.roughness - my.roughness) <= eps && dist3(mx.emissive, my.emissive) <= eps;
    }
    return ok;
}

const a::MeshPrimitive* with_material(const a::Model& m, const std::string& name) {
    for (const a::MeshData& md : m.meshes) for (const a::MeshPrimitive& pr : md.primitives) if (pr.material >= 0 && m.materials[static_cast<std::size_t>(pr.material)].name == name) return &pr;
    return nullptr;
}

bool contains(const std::vector<std::uint8_t>& bytes, std::string_view text) { return std::search(bytes.begin(), bytes.end(), text.begin(), text.end()) != bytes.end(); }
std::uint32_t u32_at(const std::vector<std::uint8_t>& b, std::size_t at) { std::uint32_t v; std::memcpy(&v, b.data() + at, 4); return v; }

}  // namespace

JAGE_TEST(export_glb_round_trip, a_two_material_greybox_keeps_its_meshes_materials_and_nodes) {
    const a::Model src = greybox(true);
    const std::vector<std::uint8_t> glb = a::save_glb(src);
    JAGE_CHECK(!glb.empty());
    a::Model back;
    std::string error;
    const bool loaded = a::load_gltf(glb, "", back, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    JAGE_CHECK(back.meshes.size() == 1 && back.meshes[0].name == "Cube" && back.meshes[0].primitives.size() == 2 && back.materials.size() == 2);
    float worst_position = 0, worst_normal = 0, worst_uv = 0, worst_tangent = 0, worst_color = 0;
    bool counts = back.meshes.size() == 1;
    for (std::size_t k = 0; counts && k < 2; ++k) {
        const a::MeshPrimitive &s = src.meshes[0].primitives[k], &d = back.meshes[0].primitives[k];
        counts &= s.positions.size() == d.positions.size() && s.indices == d.indices && s.material == d.material;
        counts &= d.normals.size() == s.normals.size() && d.tangents.size() == s.tangents.size() && d.uv0.size() == s.uv0.size() && d.uv1.size() == s.uv1.size() && d.colors.size() == s.colors.size();
        for (std::size_t i = 0; counts && i < s.positions.size(); ++i) {
            worst_position = std::max(worst_position, dist3(s.positions[i], d.positions[i]));
            worst_normal = std::max(worst_normal, dist3(s.normals[i], d.normals[i]));
            worst_uv = std::max({worst_uv, dist2(s.uv0[i], d.uv0[i]), dist2(s.uv1[i], d.uv1[i])});
            worst_tangent = std::max(worst_tangent, dist4(s.tangents[i], d.tangents[i]));
            if (!s.colors.empty()) worst_color = std::max(worst_color, dist4(s.colors[i], d.colors[i]));
        }
    }
    JAGE_CHECK(counts);
    JAGE_CHECK(worst_position <= 1e-6f && worst_normal <= 1e-6f && worst_uv <= 1e-6f && worst_tangent <= 1e-6f && worst_color <= 1e-6f);
    JAGE_CHECK(same_materials(src, back, 1e-6f));
    JAGE_CHECK(back.materials[1].double_sided && !back.materials[0].double_sided && back.materials[0].alpha == a::MaterialData::Alpha::Opaque);
    JAGE_CHECK(same_node_tree(src, back, 1e-6f));
    JAGE_CHECK(back.nodes[1].mesh == 0 && back.nodes[0].mesh < 0 && back.nodes[2].mesh < 0);
    // tangents off leaves the attribute out and the loader derives them again
    a::ExportOptions plain;
    plain.tangents = false;
    const std::vector<std::uint8_t> no_tangents = a::save_glb(src, plain);
    JAGE_CHECK(!no_tangents.empty() && no_tangents.size() < glb.size());
    JAGE_CHECK(!contains(no_tangents, "TANGENT"));
    // a model that cannot be written is refused with an empty result
    a::Model broken = src;
    broken.meshes[0].primitives[0].indices[0] = 9999;
    JAGE_CHECK(a::save_glb(broken).empty() && a::save_fbx(broken).empty());
}

JAGE_TEST(export_glb_valid, header_chunks_accessors_and_buffer_views_are_well_formed) {
    const std::vector<std::uint8_t> glb = a::save_glb(greybox(true));
    JAGE_CHECK(glb.size() > 28 && std::memcmp(glb.data(), "glTF", 4) == 0 && u32_at(glb, 4) == 2 && u32_at(glb, 8) == glb.size() && glb.size() % 4 == 0);
    const std::uint32_t json_len = u32_at(glb, 12);
    JAGE_CHECK(u32_at(glb, 16) == 0x4E4F534Au && json_len % 4 == 0 && 20 + json_len + 8 <= glb.size());
    const std::string_view json_text(reinterpret_cast<const char*>(glb.data() + 20), json_len);
    JAGE_CHECK(json_text.back() == ' ' || json_text.back() == '}');
    const std::size_t bin_head = 20 + json_len;
    const std::uint32_t bin_len = u32_at(glb, bin_head);
    JAGE_CHECK(u32_at(glb, bin_head + 4) == 0x004E4942u && bin_len % 4 == 0 && bin_head + 8 + bin_len == glb.size());
    const std::uint8_t* bin = glb.data() + bin_head + 8;
    json::Value doc;
    json::ParseError perr;
    JAGE_CHECK(json::parse(json_text, doc, perr));
    JAGE_CHECK(doc.find("asset") != nullptr && doc.find("asset")->find("version")->as_string() == "2.0" && doc.find("asset")->find("generator")->as_string() == "JAGE");
    JAGE_CHECK(doc.find("buffers") != nullptr && doc.find("buffers")->as_array().size() == 1 && static_cast<std::uint32_t>(doc.find("buffers")->as_array()[0].find("byteLength")->as_int()) == bin_len);
    const json::Array& views = doc.find("bufferViews")->as_array();
    bool views_ok = !views.empty();
    for (const json::Value& v : views) {
        const std::int64_t off = v.find("byteOffset") != nullptr ? v.find("byteOffset")->as_int() : 0, len = v.find("byteLength")->as_int();
        views_ok &= v.find("buffer")->as_int() == 0 && off >= 0 && off % 4 == 0 && len > 0 && off + len <= static_cast<std::int64_t>(bin_len) && v.find("byteStride") == nullptr;
    }
    JAGE_CHECK(views_ok);
    const json::Array& accessors = doc.find("accessors")->as_array();
    bool accessors_ok = !accessors.empty();
    auto components = [](const std::string& t) { return t == "SCALAR" ? 1 : t == "VEC2" ? 2 : t == "VEC3" ? 3 : t == "VEC4" ? 4 : 0; };
    for (const json::Value& acc : accessors) {
        const json::Value& view = views[static_cast<std::size_t>(acc.find("bufferView")->as_int())];
        const int ct = static_cast<int>(acc.find("componentType")->as_int());
        const std::size_t csize = ct == 5126 || ct == 5125 ? 4 : ct == 5123 ? 2 : 0;
        const std::size_t count = static_cast<std::size_t>(acc.find("count")->as_int()), comps = static_cast<std::size_t>(components(acc.find("type")->as_string()));
        accessors_ok &= csize != 0 && comps != 0 && count > 0 && count * csize * comps <= static_cast<std::size_t>(view.find("byteLength")->as_int());
    }
    JAGE_CHECK(accessors_ok);
    // every POSITION accessor carries min and max that match its data
    std::size_t position_accessors = 0;
    bool minmax_ok = true;
    for (const json::Value& mesh : doc.find("meshes")->as_array()) {
        for (const json::Value& prim : mesh.find("primitives")->as_array()) {
            const json::Value& acc = accessors[static_cast<std::size_t>(prim.find("attributes")->find("POSITION")->as_int())];
            const json::Value& view = views[static_cast<std::size_t>(acc.find("bufferView")->as_int())];
            const std::size_t count = static_cast<std::size_t>(acc.find("count")->as_int());
            const float* data = reinterpret_cast<const float*>(bin + view.find("byteOffset")->as_int());
            minmax_ok &= acc.find("min") != nullptr && acc.find("max") != nullptr && acc.find("min")->as_array().size() == 3 && acc.find("max")->as_array().size() == 3;
            for (std::size_t c = 0; minmax_ok && c < 3; ++c) {
                float lo = data[c], hi = data[c];
                for (std::size_t i = 0; i < count; ++i) { lo = std::min(lo, data[i * 3 + c]); hi = std::max(hi, data[i * 3 + c]); }
                minmax_ok &= static_cast<float>(acc.find("min")->as_array()[c].as_double()) == lo && static_cast<float>(acc.find("max")->as_array()[c].as_double()) == hi;
            }
            const json::Value& idx = accessors[static_cast<std::size_t>(prim.find("indices")->as_int())];
            minmax_ok &= idx.find("componentType")->as_int() == 5123 && idx.find("count")->as_int() % 3 == 0;
            ++position_accessors;
        }
    }
    JAGE_CHECK(position_accessors == 2 && minmax_ok);
    // the scene lists the root, whose children exist
    const json::Array& nodes = doc.find("nodes")->as_array();
    const json::Array& scene_nodes = doc.find("scenes")->as_array()[0].find("nodes")->as_array();
    JAGE_CHECK(doc.find("scene")->as_int() == 0 && scene_nodes.size() == 1 && scene_nodes[0].as_int() == 0 && nodes.size() == 3 && nodes[0].find("children")->as_array().size() == 2);
    // a mesh past 65535 vertices indexes with unsigned int
    a::Model big;
    a::MeshData md;
    md.name = "Grid";
    a::MeshPrimitive prim;
    for (int y = 0; y < 300; ++y) for (int x = 0; x < 300; ++x) prim.positions.push_back({static_cast<float>(x), static_cast<float>(y), 0.0f});
    for (std::uint32_t y = 0; y < 299; ++y) for (std::uint32_t x = 0; x < 299; ++x) for (const std::uint32_t k : {0u, 1u, 300u, 1u, 301u, 300u}) prim.indices.push_back(y * 300 + x + k);
    md.primitives.push_back(std::move(prim));
    big.meshes.push_back(std::move(md));
    const std::vector<std::uint8_t> big_glb = a::save_glb(big);
    a::Model big_back;
    std::string error;
    JAGE_CHECK(!big_glb.empty() && a::load_gltf(big_glb, "", big_back, error));
    JAGE_CHECK(big_back.meshes.size() == 1 && big_back.meshes[0].primitives[0].positions.size() == 90000 && big_back.meshes[0].primitives[0].indices == big.meshes[0].primitives[0].indices && big_back.nodes.size() == 1 && big_back.nodes[0].mesh == 0);
    JAGE_CHECK(contains(big_glb, "\"componentType\":5125"));
    JAGE_CHECK(a::save_glb(greybox(true)) == glb);
}

JAGE_TEST(export_fbx_round_trip, glb_colours_and_alpha_survive_corner_seams_and_material_splits) {
    a::Model source = greybox(true);
    for (auto& part : source.meshes.front().primitives) {
        part.colors.clear();
        for (std::size_t i = 0; i < part.positions.size(); ++i)
            part.colors.push_back({static_cast<float>(i % 5) / 4, 0.1f, 0.9f, static_cast<float>(i % 7) / 6});
    }
    a::Model glb, fbx, back;
    std::string error;
    JAGE_CHECK(a::load_gltf(a::save_glb(source), "", glb, error));
    JAGE_CHECK(a::load_fbx(a::save_fbx(glb), fbx, error));
    JAGE_CHECK(a::load_gltf(a::save_glb(fbx), "", back, error));
    for (const char* name : {"Concrete", "Marker"}) {
        const auto* original = with_material(source, name);
        const auto* result = with_material(back, name);
        if (!original || !result || original->indices.size() != result->indices.size() || result->positions.size() != result->colors.size()) { JAGE_CHECK(false); return; }
        for (std::size_t i = 0; i < original->indices.size(); ++i)
            JAGE_CHECK(dist4(original->colors[original->indices[i]], result->colors[result->indices[i]]) <= 1.0f / 255);
    }
    for (auto& part : source.meshes.front().primitives) part.colors.clear();
    fbx = a::Model{};
    back = a::Model{};
    JAGE_CHECK(a::load_fbx(a::save_fbx(source), fbx, error));
    const auto bytes = a::serialize_model(fbx);
    for (const auto& mesh : fbx.meshes) for (const auto& part : mesh.primitives) JAGE_CHECK(part.colors.empty());
    JAGE_CHECK(a::load_fbx(a::save_fbx(source), back, error) && a::serialize_model(back) == bytes);
}

JAGE_TEST(export_fbx_round_trip, a_two_material_greybox_keeps_counts_positions_normals_uvs_materials_and_hierarchy) {
    const a::Model src = greybox(true);
    const std::vector<std::uint8_t> fbx = a::save_fbx(src);
    JAGE_CHECK(fbx.size() > 27 && std::memcmp(fbx.data(), "Kaydara FBX Binary  ", 20) == 0 && fbx[20] == 0 && fbx[21] == 0x1A && fbx[22] == 0 && u32_at(fbx, 23) == 7400);
    a::Model back;
    std::string error;
    const bool loaded = a::load_fbx(fbx, back, error);
    if (!loaded) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(loaded);
    JAGE_CHECK(back.meshes.size() == 1 && back.meshes[0].name == "Cube" && back.meshes[0].primitives.size() == 2 && back.materials.size() == 2);
    JAGE_CHECK(same_materials(src, back, 1e-5f));
    JAGE_CHECK(same_node_tree(src, back, 1e-5f));
    bool counts = true;
    float worst_position = 0, worst_normal = 0, worst_uv = 0;
    for (const char* name : {"Concrete", "Marker"}) {
        const a::MeshPrimitive* s = with_material(src, name);
        const a::MeshPrimitive* d = with_material(back, name);
        counts &= s != nullptr && d != nullptr;
        if (!counts) break;
        counts &= s->positions.size() == d->positions.size() && s->indices.size() == d->indices.size() && d->normals.size() == d->positions.size() && d->uv0.size() == d->positions.size();
        for (std::size_t i = 0; counts && i < s->indices.size(); ++i) {
            const std::uint32_t is = s->indices[i], id = d->indices[i];
            worst_position = std::max(worst_position, dist3(s->positions[is], d->positions[id]));
            worst_normal = std::max(worst_normal, dist3(s->normals[is], d->normals[id]));
            worst_uv = std::max(worst_uv, dist2(s->uv0[is], d->uv0[id]));
        }
    }
    JAGE_CHECK(counts);
    JAGE_CHECK(worst_position <= 1e-5f && worst_normal <= 1e-5f && worst_uv <= 1e-5f);
    JAGE_CHECK(back.nodes[1].mesh == 0 && back.nodes[0].mesh < 0 && back.nodes[2].mesh < 0);
    // the unit conversion: the cube is 1 m wide after centimetres become metres
    const a::MeshPrimitive* concrete = with_material(back, "Concrete");
    JAGE_CHECK(concrete != nullptr && std::fabs(concrete->bounds_max.x - concrete->bounds_min.x - 1.0f) <= 1e-5f);
    // a geometry without material layers: one unassigned slot keeps material -1
    a::Model plain;
    plain.meshes = {src.meshes[0]};
    plain.meshes[0].primitives.resize(1);
    plain.meshes[0].primitives[0].material = -1;
    a::Model plain_back;
    JAGE_CHECK(a::load_fbx(a::save_fbx(plain), plain_back, error) && plain_back.materials.empty() && plain_back.meshes.size() == 1 && plain_back.meshes[0].primitives.size() == 1 && plain_back.meshes[0].primitives[0].material == -1 && plain_back.nodes.size() == 1);
}

JAGE_TEST(export_fbx_deterministic, two_writes_of_one_model_are_byte_identical) {
    const a::Model src = greybox(true);
    const std::vector<std::uint8_t> first = a::save_fbx(src);
    const std::vector<std::uint8_t> second = a::save_fbx(src);
    const std::vector<std::uint8_t> third = a::save_fbx(greybox(true));
    JAGE_CHECK(!first.empty() && first == second && first == third);
    // the arrays use zlib, the creator is JAGE, and nothing names the machine or the time
    JAGE_CHECK(contains(first, "JAGE"));
    a::Model back;
    std::string error;
    JAGE_CHECK(a::load_fbx(first, back, error));
    JAGE_CHECK(a::save_glb(src) == a::save_glb(src));
}

// the input of tools.blender_export_import, written where JAGE_EXPORT_DIR points
JAGE_TEST(export_blender_input, writes_the_greybox_glb_for_the_blender_check) {
    std::string dir;
    if (!p::get_env("JAGE_EXPORT_DIR", dir) || dir.empty()) return;
    JAGE_CHECK(p::create_directories(dir));
    JAGE_CHECK(p::write_file(p::join(dir, "greybox_source.glb"), a::save_glb(greybox(false))));
    JAGE_CHECK(p::write_file(p::join(dir, "transformed_source.glb"), a::save_glb(greybox(true))));
}

JAGE_TEST(export_glb_round_trip, uv2_and_uv3_round_trip_through_gltf_fbx_and_mesh_blob) {
    // Two quads sharing an edge in position/normal/uv0/uv1 but splitting uv2 across the seam (8 vertices).
    a::Model src;
    a::MeshData md;
    md.name = "UvQuad";
    a::MeshPrimitive prim;
    prim.name = "UvQuad";
    prim.positions = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {1, 0, 0}, {2, 0, 0}, {2, 1, 0}, {1, 1, 0}};
    prim.normals.assign(8, {0, 0, 1});
    prim.uv0 = {{0.0f, 0.0f}, {0.5f, 0.0f}, {0.5f, 1.0f}, {0.0f, 1.0f}, {0.5f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.5f, 1.0f}};
    prim.uv1 = {{0.1f, 0.2f}, {0.2f, 0.2f}, {0.2f, 0.8f}, {0.1f, 0.8f}, {0.2f, 0.2f}, {0.3f, 0.2f}, {0.3f, 0.8f}, {0.2f, 0.8f}};
    prim.uv2 = {{0.15f, 0.25f}, {0.35f, 0.25f}, {0.35f, 0.45f}, {0.15f, 0.45f}, {0.65f, 0.25f}, {0.85f, 0.25f}, {0.85f, 0.45f}, {0.65f, 0.45f}};
    prim.uv3 = {{0.12f, 0.88f}, {0.22f, 0.78f}, {0.32f, 0.68f}, {0.42f, 0.58f}, {0.52f, 0.48f}, {0.62f, 0.38f}, {0.72f, 0.28f}, {0.82f, 0.18f}};
    prim.indices = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    prim.bounds_min = {0, 0, 0};
    prim.bounds_max = {2, 1, 0};
    a::generate_tangents(prim);
    md.primitives.push_back(prim);
    src.meshes.push_back(std::move(md));
    a::NodeData node;
    node.name = "UvQuad";
    node.mesh = 0;
    src.nodes.push_back(std::move(node));
    src.roots = {0};

    // glTF round-trip
    const std::vector<std::uint8_t> glb = a::save_glb(src);
    JAGE_CHECK(!glb.empty() && contains(glb, "TEXCOORD_2") && contains(glb, "TEXCOORD_3"));
    a::Model glb_back;
    std::string error;
    JAGE_CHECK(a::load_gltf(glb, "", glb_back, error));
    JAGE_CHECK(glb_back.meshes.size() == 1 && glb_back.meshes[0].primitives.size() == 1);
    {
        const a::MeshPrimitive& d = glb_back.meshes[0].primitives[0];
        JAGE_CHECK(d.positions.size() == 8 && d.uv2.size() == 8 && d.uv3.size() == 8 && d.indices == prim.indices);
        float worst = 0;
        for (std::size_t i = 0; i < 8; ++i) worst = std::max({worst, dist2(prim.uv0[i], d.uv0[i]), dist2(prim.uv1[i], d.uv1[i]), dist2(prim.uv2[i], d.uv2[i]), dist2(prim.uv3[i], d.uv3[i])});
        JAGE_CHECK(worst <= 1e-6f);
    }

    // FBX round-trip (must keep the uv2 seam split and preserve all 4 UV layers)
    const std::vector<std::uint8_t> fbx = a::save_fbx(src);
    JAGE_CHECK(!fbx.empty());
    a::Model fbx_back;
    JAGE_CHECK(a::load_fbx(fbx, fbx_back, error));
    JAGE_CHECK(fbx_back.meshes.size() == 1 && fbx_back.meshes[0].primitives.size() == 1);
    {
        const a::MeshPrimitive& d = fbx_back.meshes[0].primitives[0];
        JAGE_CHECK(d.positions.size() == 8 && d.indices.size() == prim.indices.size() && d.uv0.size() == 8 && d.uv1.size() == 8 && d.uv2.size() == 8 && d.uv3.size() == 8);
        float worst = 0;
        for (std::size_t i = 0; i < prim.indices.size(); ++i) {
            const std::uint32_t is = prim.indices[i], id = d.indices[i];
            worst = std::max({worst, dist2(prim.uv0[is], d.uv0[id]), dist2(prim.uv1[is], d.uv1[id]), dist2(prim.uv2[is], d.uv2[id]), dist2(prim.uv3[is], d.uv3[id])});
        }
        JAGE_CHECK(worst <= 1e-5f);
    }

    // Model intermediate round-trip; models without uv2/uv3 omit the keys
    const std::vector<std::uint8_t> mdl = a::serialize_model(src);
    a::Model mdl_back;
    JAGE_CHECK(a::deserialize_model(mdl, mdl_back, error) && mdl_back.meshes.size() == 1);
    JAGE_CHECK(mdl_back.meshes[0].primitives[0].uv2.size() == 8 && mdl_back.meshes[0].primitives[0].uv3.size() == 8);
    for (std::size_t i = 0; i < 8; ++i) JAGE_CHECK(dist2(prim.uv2[i], mdl_back.meshes[0].primitives[0].uv2[i]) == 0 && dist2(prim.uv3[i], mdl_back.meshes[0].primitives[0].uv3[i]) == 0);
    const std::vector<std::uint8_t> no_uv23_mdl = a::serialize_model(greybox(false));
    JAGE_CHECK(!contains(no_uv23_mdl, "\"uv2\"") && !contains(no_uv23_mdl, "\"uv3\""));

    // MeshBlob JAGEMSH3 round-trip across LOD simplification
    a::MeshPrimitive grid;
    for (int y = 0; y <= 16; ++y) for (int x = 0; x <= 16; ++x) {
        const float fx = static_cast<float>(x) / 16.0f, fy = static_cast<float>(y) / 16.0f;
        grid.positions.push_back({fx * 10.0f, fy * 10.0f, std::sin(fx * 3.0f) * 0.5f + std::cos(fy * 2.0f) * 0.5f});
        grid.normals.push_back({0, 0, 1});
        grid.uv0.push_back({fx, fy});
        grid.uv1.push_back({1.0f - fx, fy});
        grid.uv2.push_back({0.25f + 0.5f * fx, 0.1f + 0.8f * fy});
        grid.uv3.push_back({0.9f - 0.4f * fy, 0.3f + 0.6f * fx});
    }
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x)
        for (const std::uint32_t k : {0u, 1u, 17u, 1u, 18u, 17u}) grid.indices.push_back(y * 17 + x + k);
    grid.bounds_min = {0, 0, -1};
    grid.bounds_max = {10, 10, 1};
    a::MeshTarget target;
    target.lod_levels = 3;
    const a::MeshBlob chain = a::build_lod_chain(grid, target);
    JAGE_CHECK(chain.lods.size() >= 2);
    const std::vector<std::uint8_t> blob_bytes = a::serialize_mesh_blob(chain);
    JAGE_CHECK(blob_bytes.size() >= 8 && std::memcmp(blob_bytes.data(), "JAGEMSH3", 8) == 0);
    a::MeshBlob chain_back;
    JAGE_CHECK(a::deserialize_mesh_blob(blob_bytes, chain_back) && chain_back.lods.size() == chain.lods.size());
    for (std::size_t l = 0; l < chain_back.lods.size(); ++l) {
        const a::MeshPrimitive& lp = chain_back.lods[l].mesh;
        JAGE_CHECK(lp.uv2.size() == lp.positions.size() && lp.uv3.size() == lp.positions.size());
    }
    for (std::size_t i = 0; i < grid.positions.size(); ++i)
        JAGE_CHECK(dist2(grid.uv2[i], chain_back.lods[0].mesh.uv2[i]) == 0 && dist2(grid.uv3[i], chain_back.lods[0].mesh.uv3[i]) == 0);

    // FBX LayerElementUV with layer_idx >= 4 is ignored and must not fill unoccupied lower UV slots (1..3)
    {
        const char* fbx_hi =
            "; FBX 7.4.0 project file\n"
            "FBXHeaderExtension:  {\n}\n"
            "Objects:  {\n"
            "\tGeometry: 100, \"Geometry::G\", \"Mesh\" {\n"
            "\t\tVertices: *9 { a: 0,0,0, 1,0,0, 0,1,0 }\n"
            "\t\tPolygonVertexIndex: *3 { a: 0,1,-3 }\n"
            "\t\tLayerElementUV: 0 {\n"
            "\t\t\tMappingInformationType: \"ByPolygonVertex\"\n"
            "\t\t\tReferenceInformationType: \"Direct\"\n"
            "\t\t\tUV: *6 { a: 0,0, 1,0, 0,1 }\n"
            "\t\t}\n"
            "\t\tLayerElementUV: 4 {\n"
            "\t\t\tMappingInformationType: \"ByPolygonVertex\"\n"
            "\t\t\tReferenceInformationType: \"Direct\"\n"
            "\t\t\tUV: *6 { a: 0.2,0.3, 0.4,0.5, 0.6,0.7 }\n"
            "\t\t}\n"
            "\t}\n"
            "\tModel: 200, \"Model::M\", \"Mesh\" {}\n"
            "}\n"
            "Connections:  {\n"
            "\tC: \"OO\",100,200\n"
            "\tC: \"OO\",200,0\n"
            "}\n";
        const std::vector<std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(fbx_hi), reinterpret_cast<const std::uint8_t*>(fbx_hi) + std::strlen(fbx_hi));
        a::Model hi_model;
        JAGE_CHECK(a::load_fbx(bytes, hi_model, error) && hi_model.meshes.size() == 1 && hi_model.meshes[0].primitives.size() == 1);
        const a::MeshPrimitive& hp = hi_model.meshes[0].primitives[0];
        JAGE_CHECK(hp.uv0.size() == 3 && hp.uv1.empty() && hp.uv2.empty() && hp.uv3.empty());
    }

    // simplify tie-breaks seam attribute variants on uv1..uv3 when uv0 matches across a uv2-only seam
    {
        a::MeshPrimitive seam;
        // Two flat halves meeting at x=2 with colocated seam vertices sharing identical uv0=(0.5, y) and split uv2 (left 0.1, right 0.9)
        auto add_v = [&](float x, float y, float u2) -> std::uint32_t {
            const auto id = static_cast<std::uint32_t>(seam.positions.size());
            seam.positions.push_back({x, y, 0.0f});
            seam.normals.push_back({0, 0, 1});
            seam.uv0.push_back({x * 0.25f, y});
            seam.uv2.push_back({u2, y});
            return id;
        };
        const std::uint32_t l00 = add_v(0, 0, 0.1f), l01 = add_v(0, 1, 0.1f);
        const std::uint32_t l10 = add_v(1, 0, 0.1f), l11 = add_v(1, 1, 0.1f);
        const std::uint32_t l20 = add_v(2, 0, 0.1f), l21 = add_v(2, 1, 0.1f);
        const std::uint32_t r20 = add_v(2, 0, 0.9f), r21 = add_v(2, 1, 0.9f);
        const std::uint32_t r30 = add_v(3, 0, 0.9f), r31 = add_v(3, 1, 0.9f);
        const std::uint32_t r40 = add_v(4, 0, 0.9f), r41 = add_v(4, 1, 0.9f);
        auto quad = [&](std::uint32_t a0, std::uint32_t b0, std::uint32_t a1, std::uint32_t b1) {
            for (const std::uint32_t k : {a0, b0, b1, a0, b1, a1}) seam.indices.push_back(k);
        };
        quad(l00, l10, l01, l11);
        quad(l10, l20, l11, l21);
        quad(r20, r30, r21, r31);
        quad(r30, r40, r31, r41);
        seam.bounds_min = {0, 0, 0}; seam.bounds_max = {4, 1, 0};
        float simp_err = 0.0f;
        const a::MeshPrimitive simp = a::simplify(seam, 4u, 1.0f, simp_err);
        JAGE_CHECK(simp.indices.size() >= 6 && simp.indices.size() < seam.indices.size());
        JAGE_CHECK(simp.uv2.size() == simp.positions.size());
        bool saw_left = false, saw_right = false;
        for (std::size_t t = 0; t + 2 < simp.indices.size(); t += 3) {
            const float cx = (simp.positions[simp.indices[t]].x + simp.positions[simp.indices[t + 1]].x + simp.positions[simp.indices[t + 2]].x) / 3.0f;
            if (cx < 2.0f) {
                saw_left = true;
                for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(simp.uv2[simp.indices[t + k]].x < 0.5f);
            } else {
                saw_right = true;
                for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(simp.uv2[simp.indices[t + k]].x > 0.5f);
            }
        }
        JAGE_CHECK(saw_left && saw_right);
    }
}

JAGE_TEST(export_glb_round_trip, a_skin_keeps_its_joints_inverse_binds_and_eight_influences) {
    a::Model src;
    a::MeshPrimitive prim;
    prim.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    prim.normals.assign(3, {0, 0, 1});
    prim.indices = {0, 1, 2};
    prim.joints = {0, 1, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0};
    prim.weights = {0.5f, 0.3f, 0.1f, 0.05f, 1, 0, 0, 0, 0.6f, 0.4f, 0, 0};
    prim.joints1 = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    prim.weights1 = {0.05f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    src.meshes.push_back(a::MeshData{"Skinned", {prim}});
    a::NodeData root, hip, knee, body;
    root.name = "Armature";
    root.children = {1, 3};
    hip.name = "hip";
    hip.parent = 0;
    hip.children = {2};
    hip.translation = {0, 1, 0};
    knee.name = "knee";
    knee.parent = 1;
    knee.translation = {0, -0.5f, 0};
    body.name = "Body";
    body.parent = 0;
    body.mesh = 0;
    body.skin = 0;
    src.nodes = {root, hip, knee, body};
    a::SkinData skin;
    skin.name = "rig";
    skin.joints = {1, 2};
    skin.inverse_bind.resize(2);
    skin.inverse_bind[0].m[13] = -1;
    skin.inverse_bind[1].m[13] = -0.5f;
    skin.skeleton_root = 1;
    src.skins.push_back(skin);
    const std::vector<std::uint8_t> glb = a::save_glb(src);
    a::Model back;
    std::string error;
    JAGE_CHECK(!glb.empty() && a::load_gltf(glb, "", back, error));
    JAGE_CHECK(back.skins.size() == 1 && back.meshes.size() == 1);
    if (back.skins.size() != 1 || back.meshes.size() != 1) return;
    const a::SkinData& s = back.skins.front();
    JAGE_CHECK(s.joints.size() == 2 && s.inverse_bind.size() == 2 && back.nodes[static_cast<std::size_t>(s.joints[0])].name == "hip" && back.nodes[static_cast<std::size_t>(s.joints[1])].name == "knee");
    JAGE_CHECK(s.inverse_bind.size() == 2 && std::fabs(s.inverse_bind[0].m[13] + 1) < 1e-6f && std::fabs(s.inverse_bind[1].m[13] + 0.5f) < 1e-6f);
    const a::MeshPrimitive& q = back.meshes.front().primitives.front();
    JAGE_CHECK(q.joints == prim.joints && q.joints1 == prim.joints1 && q.weights.size() == 12 && q.weights1.size() == 12);
    for (std::size_t i = 0; i < q.weights.size() && i < 12; ++i) JAGE_CHECK(std::fabs(q.weights[i] - prim.weights[i]) < 1e-6f && std::fabs(q.weights1[i] - prim.weights1[i]) < 1e-6f);
    bool bound = false;
    for (const a::NodeData& n : back.nodes) bound = bound || (n.mesh >= 0 && n.skin == 0);
    JAGE_CHECK(bound);
}

JAGE_TEST(export_glb_clips, a_glb_keeps_the_clips_of_nodes_joints_and_morph_weights_in_every_interpolation) {
    using Channel = a::AnimationChannel;
    a::Model src = greybox(true);
    a::MeshPrimitive& shaped = src.meshes[static_cast<std::size_t>(src.nodes[1].mesh)].primitives[0];
    const a::ShapeDelta raise{2, {0, 0.5f, 0}, {0.25f, 0, 0}, {}}, sink{0, {0, -0.25f, 0}, {}, {}};
    shaped.shapes = {{"Raise", 1, 0.125f, {sink, raise}}, {"Sink", 1, 0, {sink}}};
    const auto channel = [](int node, Channel::Path path, Channel::Interpolation interpolation, std::vector<float> times, std::vector<float> values) {
        Channel c;
        c.node = node;
        c.path = path;
        c.interpolation = interpolation;
        c.times = std::move(times);
        c.values = std::move(values);
        return c;
    };
    const std::vector<float> keys{0.25f, 1.0f / 3.0f, 2.5f};
    std::vector<float> spline;  // in-tangent, value and out-tangent of three keys
    for (int i = 0; i < 27; ++i) spline.push_back(static_cast<float>(i) * 0.1f);
    a::ClipData walk, blink;
    walk.name = "Walk \"fast\"";
    walk.channels = {channel(0, Channel::Path::Translation, Channel::Interpolation::CubicSpline, keys, spline),
                     channel(2, Channel::Path::Rotation, Channel::Interpolation::Linear, keys, {0, 0, 0, 1, 0, 0.6f, 0, 0.8f, 0, 1, 0, 0}),
                     channel(2, Channel::Path::Scale, Channel::Interpolation::Step, {0, 1}, {1, 1, 1, 2, 3, 4})};
    walk.duration = 2.5f;
    blink.name = "Blink";
    blink.channels = {channel(1, Channel::Path::Weights, Channel::Interpolation::Linear, {0, 0.5f}, {0, 0.75f}),
                      channel(1, Channel::Path::Weights, Channel::Interpolation::Linear, {0, 0.5f}, {1, 0.25f})};
    blink.channels[0].shape = "Raise";
    blink.channels[1].shape = "Sink";
    blink.duration = 0.5f;
    const std::vector<std::uint8_t> still = a::save_glb(src);
    src.clips = {walk, blink};
    const std::vector<std::uint8_t> glb = a::save_glb(src);
    JAGE_CHECK(glb == a::save_glb(src));
    a::Model back;
    std::string error;
    JAGE_CHECK(a::load_gltf(glb, "", back, error) && back.issues.empty());
    JAGE_CHECK(back.clips.size() == src.clips.size());
    if (back.clips.size() != src.clips.size()) return;
    for (std::size_t i = 0; i < src.clips.size(); ++i) {
        const a::ClipData &s = src.clips[i], &d = back.clips[i];
        JAGE_CHECK(d.name == s.name && d.duration == s.duration && d.channels.size() == s.channels.size());
        for (std::size_t k = 0; k < std::min(s.channels.size(), d.channels.size()); ++k) {
            const Channel &x = s.channels[k], &y = d.channels[k];
            JAGE_CHECK(y.node == x.node && y.path == x.path && y.interpolation == x.interpolation && y.times == x.times && y.values == x.values && y.shape == x.shape);
        }
    }
    JAGE_CHECK(contains(glb, "\"targets\"") && contains(still, "\"targets\"") && !contains(still, "\"animations\""));
    const auto& frames = back.meshes[static_cast<std::size_t>(back.nodes[1].mesh)].primitives[0].shapes;
    JAGE_CHECK(frames.size() == 2);
    if (frames.size() != 2) return;
    JAGE_CHECK(frames[0].name == "Raise" && frames[0].initial == 0.125f && frames[0].deltas.size() == 2 && frames[1].name == "Sink" && frames[1].initial == 0 && frames[1].deltas.size() == 1);
    if (frames[0].deltas.size() != 2) return;
    const a::ShapeDelta& d = frames[0].deltas[1];
    JAGE_CHECK(d.vertex == 2 && d.position.y == 0.5f && d.normal.x == 0.25f && frames[0].deltas[0].position.y == -0.25f);
    // a clip that cannot be written is left out, the others stay
    a::Model partly = src;
    partly.clips[0].channels = {channel(2, Channel::Path::Rotation, Channel::Interpolation::Linear, keys, {0, 0, 0, 1})};
    std::vector<std::string> lost;
    JAGE_CHECK(a::load_gltf(a::save_glb(partly, {.lost_clips = &lost}), "", back, error) && back.clips.size() == 1 && back.clips[0].name == "Blink");
    JAGE_CHECK(lost == std::vector<std::string>{walk.name});
    lost.clear();
    partly.clips[0].channels = {channel(0, Channel::Path::Scale, Channel::Interpolation::Linear, {1, 1}, {1, 1, 1, 2, 2, 2})};
    partly.clips[1].channels = {channel(1, Channel::Path::Weights, Channel::Interpolation::Linear, {0}, {1})};
    partly.clips[1].channels[0].shape = "Unknown";
    JAGE_CHECK(!contains(a::save_glb(partly, {.lost_clips = &lost}), "\"animations\""));
    JAGE_CHECK(lost == std::vector<std::string>({walk.name, "Blink"}));
}

JAGE_TEST(export_glb_clips, weight_curves_of_other_keys_and_interpolations_share_one_channel_and_keep_their_course) {
    using Channel = a::AnimationChannel;
    using Mode = Channel::Interpolation;
    a::Model src = greybox(true);
    a::MeshPrimitive& prim = src.meshes[static_cast<std::size_t>(src.nodes[1].mesh)].primitives[0];
    const auto curve = [&](const char* name, Mode mode, std::vector<float> times, std::vector<float> values) {
        prim.shapes.push_back({name, 1, 0, {{0, {0, 0.1f, 0}, {}, {}}}});
        Channel c;
        c.node = 1;
        c.path = Channel::Path::Weights;
        c.interpolation = mode;
        c.shape = name;
        c.times = std::move(times);
        c.values = std::move(values);
        return c;
    };
    a::ClipData clip;
    clip.name = "Talk";
    clip.duration = 2;
    clip.channels = {curve("Ramp", Mode::Linear, {0, 1, 2}, {0, 1, 0.5f}), curve("Snap", Mode::Step, {0, 0.75f}, {0.25f, 1}), curve("Swell", Mode::CubicSpline, {0.5f, 1.5f}, {0, 0, 1, 1, 1, 0})};
    prim.shapes.push_back({"Still", 1, 0.5f, {{0, {0, 0.1f, 0}, {}, {}}}});
    prim.shapes.insert(prim.shapes.begin(), {"Ramp", 0.5f, 0, {{0, {0, 0.01f, 0}, {}, {}}}});
    src.clips = {clip};
    std::vector<std::string> lost_shapes, lost;
    a::Model back;
    std::string error;
    JAGE_CHECK(a::load_gltf(a::save_glb(src, {.lost_clips = &lost, .lost_shapes = &lost_shapes}), "", back, error) && back.issues.empty() && lost.empty());
    JAGE_CHECK(lost_shapes.empty());
    JAGE_CHECK(back.clips.size() == 1 && back.clips[0].channels.size() == 4);
    if (back.clips.size() != 1 || back.clips[0].channels.size() != 4) return;
    const auto at = [](const Channel& c, float t) {
        const std::size_t stride = c.interpolation == Mode::CubicSpline ? 3 : 1, mid = stride / 2;
        if (t <= c.times.front()) return c.values[mid];
        for (std::size_t k = 0; k + 1 < c.times.size(); ++k) {
            if (t >= c.times[k + 1]) continue;
            const float span = c.times[k + 1] - c.times[k], s = (t - c.times[k]) / span, a0 = c.values[k * stride + mid], b0 = c.values[(k + 1) * stride + mid];
            if (c.interpolation == Mode::Step) return a0;
            if (c.interpolation == Mode::Linear) return a0 + (b0 - a0) * s;
            return (2 * s * s * s - 3 * s * s + 1) * a0 + (s * s * s - 2 * s * s + s) * span * c.values[k * 3 + 2] + (3 * s * s - 2 * s * s * s) * b0 + (s * s * s - s * s) * span * c.values[(k + 1) * 3];
        }
        return c.values[(c.times.size() - 1) * stride + mid];
    };
    const char* names[] = {"Ramp", "Snap", "Swell", "Still"};
    float worst = 0;
    for (std::size_t j = 0; j < 4; ++j) {
        const Channel& got = back.clips[0].channels[j];
        JAGE_CHECK(got.shape == names[j] && got.times == back.clips[0].channels[0].times);
        for (int k = 0; k <= 210; ++k) {
            const float t = static_cast<float>(k) * 0.01f + 0.003f;
            worst = std::max(worst, std::fabs(at(got, t) - (j < 3 ? at(clip.channels[j], t) : 0.5f)));
        }
    }
    std::printf("    worst weight difference %.7f\n", static_cast<double>(worst));
    JAGE_CHECK(worst < 1e-5f);
}

JAGE_TEST(export_glb_clips, a_weight_track_finds_its_channel_after_a_three_frame_round_trip) {
    auto src = greybox(true);
    const auto mesh = static_cast<std::size_t>(src.nodes[1].mesh);
    auto& frames = src.meshes[mesh].primitives[0].shapes;
    frames = {{"Arc", 0.25f, 0.4f, {{0, {0.01f, 0.02f, 0}, {}, {}}}},
              {"Arc", 0.5f, 0.4f, {{0, {0.03f, 0.03f, 0}, {}, {}}}},
              {"Arc", 1, 0.4f, {{0, {0.06f, 0, 0}, {}, {}}}}};
    a::AnimationChannel c;
    c.node = 1;
    c.path = a::AnimationChannel::Path::Weights;
    c.shape = "Arc";
    c.times = {0, 0.25f, 0.5f, 0.75f, 1};
    c.values = c.times;
    a::ClipData clip;
    clip.name = "Sweep";
    clip.duration = 1;
    clip.channels.push_back(c);
    src.clips.push_back(clip);
    std::vector<std::string> lost;
    auto bytes = a::save_glb(src, {.lost_shapes = &lost});
    JAGE_CHECK(!bytes.empty() && bytes == a::save_glb(src) && lost.empty());
    std::string error;
    a::Model back;
    JAGE_CHECK(a::load_gltf(bytes, "", back, error));
    if (back.meshes.size() <= mesh || back.meshes[mesh].primitives.empty()) return;
    const auto& got = back.meshes[mesh].primitives[0].shapes;
    JAGE_CHECK(got.size() == frames.size());
    for (std::size_t i = 0; i < std::min(got.size(), frames.size()); ++i) {
        JAGE_CHECK(got[i].name == c.shape && got[i].threshold == frames[i].threshold && std::fabs(got[i].initial - 0.4f) < 1e-6f);
        JAGE_CHECK(got[i].deltas.size() == 1 && dist3(got[i].deltas[0].position, frames[i].deltas[0].position) < 1e-6f);
    }
    JAGE_CHECK(back.clips.size() == 1 && back.clips[0].channels.size() == 1 && back.clips[0].channels[0].shape == c.shape && back.clips[0].channels[0].values == c.values);
    const std::string tag = "jageShapeFrames";
    auto key = std::search(bytes.begin(), bytes.end(), tag.begin(), tag.end());
    JAGE_CHECK(key != bytes.end());
    if (key == bytes.end()) return;
    auto malformed = bytes;
    const std::string field = "threshold";
    auto where = std::search(malformed.begin(), malformed.end(), field.begin(), field.end());
    JAGE_CHECK(where != malformed.end());
    if (where == malformed.end()) return;
    *where = 'x';
    a::Model fallback;
    JAGE_CHECK(a::load_gltf(malformed, "", fallback, error) && !fallback.issues.empty());
    JAGE_CHECK(fallback.clips.size() == 1 && fallback.clips[0].channels.size() == 3);
    *key = 'x';
    a::Model plain;
    JAGE_CHECK(a::load_gltf(bytes, "", plain, error) && plain.issues.empty());
    JAGE_CHECK(plain.clips.size() == 1 && plain.clips[0].channels.size() == 3);
    if (plain.clips.empty() || plain.clips[0].channels.size() != 3) return;
    const auto& independent = plain.clips[0].channels;
    JAGE_CHECK(independent[0].shape != independent[1].shape && independent[1].shape != independent[2].shape);
    JAGE_CHECK(independent[0].values == std::vector<float>({0, 1, 0, 0, 0}));
    JAGE_CHECK(independent[1].values == std::vector<float>({0, 0, 1, 0.5f, 0}));
    JAGE_CHECK(independent[2].values == std::vector<float>({0, 0, 0, 0.5f, 1}));
}

JAGE_TEST(export_glb_round_trip, independent_targets_keep_their_import_bytes) {
    auto src = greybox(true);
    auto& frames = src.meshes[static_cast<std::size_t>(src.nodes[1].mesh)].primitives[0].shapes;
    frames = {{"Up", 1, 0.25f, {{0, {0, 0.2f, 0}, {}, {}}}}, {"Down", 1, 0, {{0, {0, -0.3f, 0}, {}, {}}}}};
    std::string error;
    a::Model back;
    JAGE_CHECK(a::load_gltf(a::save_glb(src), "", back, error));
    const auto bytes = a::serialize_model(back);
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto b : bytes) hash = (hash ^ b) * 1099511628211ULL;
    JAGE_CHECK(bytes.size() == 9408 && hash == 0x2915ed31b3c847b5ULL);
    std::printf("    independent targets %zu bytes, hash %016llx\n", bytes.size(), static_cast<unsigned long long>(hash));
}
