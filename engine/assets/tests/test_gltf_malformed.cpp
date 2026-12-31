#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
using Bytes = std::vector<std::uint8_t>;

std::string base64(const Bytes& in) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::uint32_t n = static_cast<std::uint32_t>(in[i]) << 16 | (i + 1 < in.size() ? static_cast<std::uint32_t>(in[i + 1]) << 8 : 0) | (i + 2 < in.size() ? in[i + 2] : 0u);
        out += k[n >> 18 & 63];
        out += k[n >> 12 & 63];
        out += i + 1 < in.size() ? k[n >> 6 & 63] : '=';
        out += i + 2 < in.size() ? k[n & 63] : '=';
    }
    return out;
}
void put_floats(Bytes& b, std::initializer_list<float> fs) { for (const float f : fs) { std::uint8_t q[4]; std::memcpy(q, &f, 4); b.insert(b.end(), q, q + 4); } }

bool load(const std::string& json, a::Model& m, std::string& error, std::string_view base_dir = "", std::size_t max_elements = a::kMaxGltfElements) {
    m = a::Model{};
    error.clear();
    return a::load_gltf(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(json.data()), json.size()), base_dir, m, error, max_elements);
}

// one triangle: positions at 0, normals at 36, then the sparse blocks the test appends; `accessors` replaces the two attribute accessors
std::string triangle(const Bytes& tail, const std::string& views, const std::string& accessors, const std::string& attributes = R"("POSITION":0,"NORMAL":1)") {
    Bytes b;
    put_floats(b, {0, 0, 0, 1, 0, 0, 0, 1, 0});
    put_floats(b, {0, 0, 1, 0, 1, 0, 1, 0, 0});
    b.insert(b.end(), tail.begin(), tail.end());
    return R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":)" + std::to_string(b.size()) + R"(,"uri":"data:application/octet-stream;base64,)" + base64(b) + R"("}],)"
           R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":36})" + views + "],"
           R"("accessors":[)" + accessors + R"(],"meshes":[{"primitives":[{"attributes":{)" + attributes + "}}]}]}";
}
const char* kPlainPosition = R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"})";
const char* kPlainNormal = R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"})";
bool is(const a::Vec3& v, float x, float y, float z) { return v.x == x && v.y == y && v.z == z; }
}  // namespace

JAGE_TEST(gltf_malformed, sparse_accessor_does_not_change_the_next_attribute) {
    a::Model m;
    std::string error;
    // sparse POSITION (element 1 becomes 9,9,9), plain NORMAL: the normals are the buffer's
    Bytes tail{1, 0, 0, 0};
    put_floats(tail, {9, 9, 9});
    const std::string sparse_views = R"(,{"buffer":0,"byteOffset":72,"byteLength":1},{"buffer":0,"byteOffset":76,"byteLength":12})";
    const std::string sparse_position = R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","sparse":{"count":1,"indices":{"bufferView":2,"componentType":5121},"values":{"bufferView":3}}})";
    JAGE_CHECK(load(triangle(tail, sparse_views, sparse_position + "," + kPlainNormal), m, error));
    bool one = m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].normals.size() == 3;
    JAGE_CHECK(one);
    if (one) {
        const a::MeshPrimitive& p = m.meshes[0].primitives[0];
        JAGE_CHECK(is(p.positions[1], 9, 9, 9) && is(p.positions[2], 0, 1, 0));
        JAGE_CHECK(is(p.normals[0], 0, 0, 1) && is(p.normals[1], 0, 1, 0) && is(p.normals[2], 1, 0, 0));
    }
    // two sparse attributes of different counts (2 and 1) read their own values
    Bytes tail2{0, 2, 1, 0};
    put_floats(tail2, {5, 5, 5, 6, 6, 6, 7, 7, 7});
    const std::string views2 = R"(,{"buffer":0,"byteOffset":72,"byteLength":2},{"buffer":0,"byteOffset":74,"byteLength":1},{"buffer":0,"byteOffset":76,"byteLength":24},{"buffer":0,"byteOffset":100,"byteLength":12})";
    const std::string pos2 = R"({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","sparse":{"count":2,"indices":{"bufferView":2,"componentType":5121},"values":{"bufferView":4}}})";
    const std::string nrm2 = R"({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3","sparse":{"count":1,"indices":{"bufferView":3,"componentType":5121},"values":{"bufferView":5}}})";
    JAGE_CHECK(load(triangle(tail2, views2, pos2 + "," + nrm2), m, error));
    one = m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].normals.size() == 3;
    JAGE_CHECK(one);
    if (one) {
        const a::MeshPrimitive& p = m.meshes[0].primitives[0];
        JAGE_CHECK(is(p.positions[0], 5, 5, 5) && is(p.positions[1], 1, 0, 0) && is(p.positions[2], 6, 6, 6));
        JAGE_CHECK(is(p.normals[0], 0, 0, 1) && is(p.normals[1], 7, 7, 7) && is(p.normals[2], 1, 0, 0));
    }
    // a sparse index at or past the count is refused by name
    Bytes tail3{3, 0, 0, 0};
    put_floats(tail3, {9, 9, 9});
    JAGE_CHECK(!load(triangle(tail3, sparse_views, sparse_position + "," + kPlainNormal), m, error) && error.find("sparse index 3 out of range") != std::string::npos);
}

JAGE_TEST(gltf_malformed, a_joint_index_outside_the_16_bit_range_selects_joint_zero) {
    a::Model m;
    std::string error;
    // a JOINTS_0 value of -128: the cast of a float outside the type's range is undefined
    Bytes tail;
    put_floats(tail, {-1, 1e30f, std::numeric_limits<float>::quiet_NaN(), 3, 70000, 65535, 0, 7, -128, 0, 0, 0});
    const std::string joints = R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC4"})";
    JAGE_CHECK(load(triangle(tail, R"(,{"buffer":0,"byteOffset":72,"byteLength":48})", std::string(kPlainPosition) + "," + kPlainNormal + "," + joints, R"("POSITION":0,"NORMAL":1,"JOINTS_0":2)"), m, error));
    const bool one = m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].joints.size() == 12;
    JAGE_CHECK(one);
    if (one) {
        const std::vector<std::uint16_t>& j = m.meshes[0].primitives[0].joints;
        JAGE_CHECK(j[0] == 0 && j[1] == 0 && j[2] == 0 && j[3] == 3 && j[4] == 0 && j[5] == 65535 && j[6] == 0 && j[7] == 7 && j[8] == 0);
    }
}

JAGE_TEST(gltf_malformed, accessor_count_is_bounded_by_its_data) {
    a::Model m;
    std::string error;
    auto viewless = [](const std::string& count) { return std::string(R"({"componentType":5126,"count":)") + count + R"(,"type":"VEC3"})"; };
    // the audit's 175 bytes: a view-less POSITION of 1e15 elements
    JAGE_CHECK(!load(triangle({}, "", viewless("1000000000000000") + "," + kPlainNormal), m, error) && error.find("gltf: accessor out of range") != std::string::npos);
    JAGE_CHECK(!load(triangle({}, "", viewless("16777217") + "," + kPlainNormal), m, error) && error.find("gltf: accessor out of range") != std::string::npos);
    JAGE_CHECK(!load(triangle({}, "", viewless("1e300") + "," + kPlainNormal), m, error) && error.find("gltf: accessor out of range") != std::string::npos);
    // three zeros are a view-less accessor within the limit
    JAGE_CHECK(load(triangle({}, "", std::string(kPlainPosition) + "," + viewless("3")), m, error) && m.meshes.size() == 1 && m.meshes[0].primitives[0].positions.size() == 3);
}

JAGE_TEST(gltf_malformed, accessor_elements_are_bounded_per_file) {
    a::Model m;
    std::string error;
    const std::string plain = triangle({}, "", std::string(kPlainPosition) + "," + kPlainNormal);
    // the triangle reads 3 positions and 3 normals: a budget of 5 refuses it by its limit, 6 loads it
    JAGE_CHECK(!load(plain, m, error, "", 5) && error == "gltf: more than 5 accessor elements in one file");
    JAGE_CHECK(load(plain, m, error, "", 6) && m.meshes.size() == 1 && m.meshes[0].primitives[0].normals.size() == 3);
    JAGE_CHECK(a::kMaxGltfElements == std::size_t{1} << 28 && load(plain, m, error));
}

JAGE_TEST(gltf_malformed, buffer_uri_outside_the_models_folder_is_refused) {
    const jage::test::TempDir dir("gltf-uri", false);
    const std::string folder = dir.path();
    JAGE_CHECK(p::create_directories(folder));
    a::Model m;
    std::string error;
    const auto json_of = [](const char* uri) { return std::string(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4,"uri":")") + uri + R"("}]})"; };
    for (const char* uri : {"../x.bin", "/etc/hosts", "%2e%2e/x.bin", "a/../../x.bin"
#if defined(_WIN32)
                            , "C:\\\\x.bin", "..\\\\x.bin", "file:x.bin"
#endif
         }) {
        const bool refused = !load(json_of(uri), m, error, folder) && error.find("gltf: buffer uri leaves the model's folder") != std::string::npos;
        if (!refused) std::printf("    %s: %s\n", uri, error.c_str());
        JAGE_CHECK(refused);
    }
#if !defined(_WIN32)
    // on POSIX a backslash and a colon are bytes of a name below the folder: the file is only missing
    for (const char* uri : {"C:\\\\x.bin", "..\\\\x.bin", "file:x.bin"}) JAGE_CHECK(!load(json_of(uri), m, error, folder) && error.find("cannot read buffer") != std::string::npos);
#endif
    // a path that returns into the folder is not refused for its form (the file is missing)
    JAGE_CHECK(!load(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4,"uri":"sub/../jage-missing.bin"}]})", m, error, folder) && error.find("cannot read buffer") != std::string::npos);
}

JAGE_TEST(gltf_malformed, nodes_form_trees_and_name_existing_elements) {
    a::Model m;
    std::string error;
    const std::string head = R"({"asset":{"version":"2.0"},"nodes":)";
    // the audit's cycle: 0 -> 1 -> 2 -> 1
    JAGE_CHECK(!load(head + R"([{"children":[1]},{"children":[2]},{"children":[1]}]})", m, error) && error.find("child of two nodes") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"children":[1]},{"children":[0]}]})", m, error) && error.find("is its own ancestor") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"children":[0]}]})", m, error) && error.find("is its own ancestor") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"children":[7]}]})", m, error) && error.find("lists a missing child") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"children":[4294967296]},{}]})", m, error) && error.find("lists a missing child") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"mesh":0}]})", m, error) && error.find("names a missing mesh") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{"skin":2}]})", m, error) && error.find("names a missing skin") != std::string::npos);
    JAGE_CHECK(!load(head + R"([{}],"skins":[{"joints":[3]}]})", m, error) && error.find("names a missing joint") != std::string::npos);
    JAGE_CHECK(load(head + R"([{"children":[1,2]},{},{"children":[3]},{}]})", m, error) && m.roots.size() == 1 && m.nodes[3].parent == 2);
}

namespace {
struct Warnings { std::vector<std::string> lines; };
void keep_warnings(const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Warnings*>(user)->lines.emplace_back(d.message); }
bool said(const Warnings& w, const std::string& a, const std::string& b) {
    for (const std::string& l : w.lines) if (l.find(a) != std::string::npos && l.find(b) != std::string::npos) return true;
    return false;
}
}  // namespace

JAGE_TEST(gltf_malformed, a_matrix_scaling_an_axis_to_zero_keeps_the_node_with_an_identity_rotation_and_an_issue) {
    a::Model m;
    std::string error;
    Warnings w;
    jage::core::set_diagnostic_sink(&keep_warnings, &w);
    const bool flat = load(R"({"asset":{"version":"2.0"},"nodes":[{"name":"Paw","matrix":[0,0,0,0, 0,1,0,0, 0,0,1,0, 2,3,4,1]}]})", m, error);
    jage::test::install_sink();
    JAGE_CHECK(flat && m.nodes.size() == 1);
    if (m.nodes.size() != 1) return;
    const a::NodeData& n = m.nodes[0];
    JAGE_CHECK(n.rotation.x == 0 && n.rotation.y == 0 && n.rotation.z == 0 && n.rotation.w == 1 && is(n.scale, 0, 1, 1) && is(n.translation, 2, 3, 4));
    JAGE_CHECK(said(w, "node Paw", "scales an axis to zero"));
    // a quarter turn about z with y flattened keeps its turn; two flat axes leave nothing to turn
    JAGE_CHECK(load(R"({"asset":{"version":"2.0"},"nodes":[{"name":"Tail","matrix":[0,1,0,0, 0,0,0,0, 0,0,1,0, 0,0,0,1]},{"name":"Ear","matrix":[0,0,0,0, 0,0,0,0, 0,0,1,0, 0,0,0,1]}]})", m, error) && m.nodes.size() == 2);
    if (m.nodes.size() == 2) {
        JAGE_CHECK(std::fabs(m.nodes[0].rotation.z - 0.70710677f) < 1e-6f && std::fabs(m.nodes[0].rotation.w - 0.70710677f) < 1e-6f && is(m.nodes[0].scale, 1, 0, 1));
        JAGE_CHECK(m.nodes[1].rotation.w == 1 && m.nodes[1].rotation.z == 0 && is(m.nodes[1].scale, 0, 0, 1) && m.issues.size() == 2);
    }
    // a quarter turn about z still decomposes as before
    JAGE_CHECK(load(R"({"asset":{"version":"2.0"},"nodes":[{"name":"Head","matrix":[0,1,0,0, -1,0,0,0, 0,0,1,0, 0,0,0,1]}]})", m, error) && m.nodes.size() == 1);
    if (m.nodes.size() == 1) JAGE_CHECK(std::fabs(m.nodes[0].rotation.z - 0.70710677f) < 1e-6f && std::fabs(m.nodes[0].rotation.w - 0.70710677f) < 1e-6f && is(m.nodes[0].scale, 1, 1, 1));
}

JAGE_TEST(gltf_malformed, a_number_no_finite_float_holds_is_an_issue_and_that_value_keeps_its_default) {
    a::Model n, m;
    std::string error;
    Warnings w;
    jage::core::set_diagnostic_sink(&keep_warnings, &w);
    const bool nodes = load(R"({"asset":{"version":"2.0"},"nodes":[{"name":"Far","translation":[1e39,0,0]},{"name":"Wide","matrix":[1e39,0,0,0, 0,1,0,0, 0,0,1,0, 5,0,0,1]},{"name":"Huge","matrix":[3e38,3e38,0,0, 0,1,0,0, 0,0,1,0, 5,0,0,1]}]})", n, error);
    const bool eye = nodes && load(R"({"asset":{"version":"2.0"},"materials":[{"name":"Eye","emissiveFactor":[0,0,0],"extensions":{"KHR_materials_emissive_strength":{"emissiveStrength":1e39}}},{"name":"Glow","emissiveFactor":[3e38,0,0],"extensions":{"KHR_materials_emissive_strength":{"emissiveStrength":2}}},{"name":"Fur","pbrMetallicRoughness":{"baseColorFactor":[1,1,1,-1e39],"roughnessFactor":1e39}}]})", m, error);
    jage::test::install_sink();
    JAGE_CHECK(nodes && eye && n.nodes.size() == 3 && m.materials.size() == 3);
    if (n.nodes.size() == 3) JAGE_CHECK(is(n.nodes[0].translation, 0, 0, 0) && is(n.nodes[1].translation, 0, 0, 0) && is(n.nodes[1].scale, 1, 1, 1) && is(n.nodes[2].translation, 0, 0, 0));
    JAGE_CHECK(said(w, "node Far: translation", "default stays") && said(w, "node Wide: matrix", "default stays") && said(w, "node Huge", "beyond the float range"));
    JAGE_CHECK(said(w, "material Eye: emissiveStrength", "default stays") && said(w, "material Glow", "strength is left out") && said(w, "material Fur: baseColorFactor", "default stays") && said(w, "material Fur: roughnessFactor", "default stays"));
    if (m.materials.size() != 3) return;
    JAGE_CHECK(is(m.materials[0].emissive, 0, 0, 0) && is(m.materials[1].emissive, 3e38f, 0, 0) && m.materials[2].base_color.w == 1 && m.materials[2].roughness == 1);
    JAGE_CHECK(n.issues.size() == 3 && m.issues.size() == 4);
}

JAGE_TEST(gltf_malformed, a_non_finite_float_in_an_accessor_reads_as_0_with_an_issue_naming_the_accessor) {
    Bytes tail;
    put_floats(tail, {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 0});
    const std::string views = R"(,{"buffer":0,"byteOffset":72,"byteLength":12})";
    const std::string accessors = std::string(kPlainPosition) + "," + kPlainNormal + R"(,{"bufferView":2,"componentType":5126,"count":3,"type":"SCALAR"})";
    std::string json = triangle(tail, views, accessors);
    json.insert(json.size() - 1, R"(,"nodes":[{}],"animations":[{"channels":[{"sampler":0,"target":{"node":0,"path":"scale"}}],"samplers":[{"input":2,"output":0}]}])");
    a::Model m;
    std::string error;
    Warnings w;
    jage::core::set_diagnostic_sink(&keep_warnings, &w);
    const bool ok = load(json, m, error);
    jage::test::install_sink();
    JAGE_CHECK(ok && m.clips.size() == 1 && said(w, "accessor 2", "reads as 0") && m.issues.size() == 1);
    if (m.clips.size() == 1 && !m.clips[0].channels.empty()) JAGE_CHECK(m.clips[0].channels[0].times.size() == 3 && m.clips[0].channels[0].times[0] == 0 && m.clips[0].channels[0].times[1] == 0 && std::isfinite(m.clips[0].duration));
}

// An attribute with fewer values than POSITION is refused at load, so whatever loads also writes as an intermediate.
JAGE_TEST(gltf_malformed, an_attribute_whose_count_differs_from_the_positions_is_refused) {
    a::Model m;
    std::string error;
    const bool loaded = load(triangle({}, "", std::string(kPlainPosition) + R"(,{"bufferView":1,"componentType":5126,"count":2,"type":"VEC2"})", R"("POSITION":0,"TEXCOORD_0":1)"), m, error);
    std::vector<std::uint8_t> written;
    std::string write_error;
    JAGE_CHECK(!loaded || a::serialize_model_checked(m, written, write_error));
    JAGE_CHECK(!loaded && error.find("TEXCOORD_0") != std::string::npos);
}

// A triangle list whose index count is no multiple of 3 is refused at load, with and without an indices accessor.
JAGE_TEST(gltf_malformed, a_triangle_list_whose_index_count_is_no_multiple_of_3_is_refused) {
    a::Model m;
    std::string error;
    std::vector<std::uint8_t> written;
    std::string write_error;
    const bool two_positions = load(triangle({}, "", R"({"bufferView":0,"componentType":5126,"count":2,"type":"VEC3"})", R"("POSITION":0)"), m, error);
    JAGE_CHECK(!two_positions || a::serialize_model_checked(m, written, write_error));
    JAGE_CHECK(!two_positions && error == "gltf: a triangle list holds 2 indices, no multiple of 3");
    const Bytes four{0, 0, 1, 0, 2, 0, 0, 0};
    std::string indexed = triangle(four, R"(,{"buffer":0,"byteOffset":72,"byteLength":8})", std::string(kPlainPosition) + R"(,{"bufferView":2,"componentType":5123,"count":4,"type":"SCALAR"})", R"("POSITION":0)");
    indexed.insert(indexed.size() - 5, R"(,"indices":1)");
    const bool four_indices = load(indexed, m, error);
    JAGE_CHECK(!four_indices || a::serialize_model_checked(m, written, write_error));
    JAGE_CHECK(!four_indices && error == "gltf: a triangle list holds 4 indices, no multiple of 3");
}

JAGE_TEST(gltf_malformed, a_buffer_reached_through_a_link_out_of_the_models_folder_is_refused) {
    const jage::test::TempDir dir("gltf-link-out", false);
    const std::string model = p::join(dir.path(), "model"), outside = p::join(dir.path(), "outside");
    JAGE_CHECK(p::create_directories(model) && p::create_directories(outside) && p::write_file(p::join(outside, "x.bin"), std::vector<std::uint8_t>(4, 0)));
    JAGE_CHECK(p::create_directory_link(outside, p::join(model, "sub")));
    a::Model m;
    std::string error;
    JAGE_CHECK(!load(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4,"uri":"sub/x.bin"}]})", m, error, model) && error.find("cannot read buffer") == std::string::npos && !error.empty());
}
