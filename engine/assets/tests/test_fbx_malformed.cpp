#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;

namespace {
using Bytes = std::vector<std::uint8_t>;

void put32(Bytes& b, std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
void set32(Bytes& b, std::size_t at, std::uint32_t v) { for (int i = 0; i < 4; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); }

// a binary FBX 7400 header: the magic, 0x1A 0x00 and the version
Bytes fbx_header() {
    Bytes b;
    const char magic[] = "Kaydara FBX Binary  ";
    b.insert(b.end(), magic, magic + 21);
    b.push_back(0x1A);
    b.push_back(0x00);
    put32(b, 7400);
    return b;
}

// opens a record named `name` with `nprops` properties of `props`; returns its end field's offset
std::size_t open_record(Bytes& b, const std::string& name, std::uint32_t nprops = 0, const Bytes& props = {}) {
    const std::size_t at = b.size();
    put32(b, 0);
    put32(b, nprops);
    put32(b, static_cast<std::uint32_t>(props.size()));
    b.push_back(static_cast<std::uint8_t>(name.size()));
    b.insert(b.end(), name.begin(), name.end());
    b.insert(b.end(), props.begin(), props.end());
    return at;
}
void close_record(Bytes& b, std::size_t at, bool with_children) {
    if (with_children) b.insert(b.end(), 13, 0);
    set32(b, at, static_cast<std::uint32_t>(b.size()));
}

bool load(const Bytes& bytes, a::Model& m, std::string& error) { m = a::Model{}; error.clear(); return a::load_fbx(bytes, m, error); }
bool load_text(const std::string& text, a::Model& m, std::string& error) {
    m = a::Model{};
    error.clear();
    return a::load_fbx(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), m, error);
}
bool corrupt(const std::string& error, const char* why) { return error.find("fbx: corrupt node record") != std::string::npos && error.find(why) != std::string::npos; }

Bytes nested(int levels) {
    Bytes b = fbx_header();
    std::vector<std::size_t> open;
    for (int i = 0; i < levels; ++i) open.push_back(open_record(b, "N"));
    for (std::size_t i = open.size(); i-- > 0;) close_record(b, open[i], i + 1 < open.size());
    b.insert(b.end(), 13, 0);
    return b;
}

// one triangle; `layers` goes into the geometry, `objects` beside it, `connections` into Connections
std::string triangle_fbx(const std::string& layers, const std::string& objects = "", const std::string& connections = "") {
    return "; FBX 7.4.0 project file\nObjects:  {\n" + objects +
           "\tGeometry: 100, \"Geometry::g\", \"Mesh\" {\n\t\tVertices: *9 {\n\t\t\ta: 0,0,0,1,0,0,0,1,0\n\t\t}\n\t\tPolygonVertexIndex: *3 {\n\t\t\ta: 0,1,-3\n\t\t}\n" + layers +
           "\t}\n}\nConnections:  {\n" + connections + "}\n";
}
}  // namespace

JAGE_TEST(fbx_malformed, binary_node_offsets_only_move_forward_and_nest_at_most_32_deep) {
    a::Model m;
    std::string error;
    // 32 levels parse (the file then lacks Objects), 33 are refused
    JAGE_CHECK(!load(nested(32), m, error) && error.find("no Objects or Connections") != std::string::npos);
    JAGE_CHECK(!load(nested(33), m, error) && corrupt(error, "nested deeper than 32 levels"));
    // a child whose end lies past its parent's end
    Bytes outside = fbx_header();
    const std::size_t parent = open_record(outside, "P");
    const std::size_t child = open_record(outside, "C");
    close_record(outside, child, false);
    close_record(outside, parent, true);
    set32(outside, child, static_cast<std::uint32_t>(outside.size() + 4));
    outside.insert(outside.end(), 30, 0);
    const bool outside_refused = !load(outside, m, error) && corrupt(error, "end offset outside its record or its parent");
    JAGE_CHECK(outside_refused);
    if (!outside_refused) return;  // the cases below loop without end in a reader that moves backwards
    // the audit's 41 bytes: a node at offset 27 whose end offset is 27
    Bytes self = fbx_header();
    const std::size_t at = open_record(self, "A");
    set32(self, at, static_cast<std::uint32_t>(at));
    JAGE_CHECK(self.size() == 41 && !load(self, m, error) && corrupt(error, "end offset outside its record or its parent"));
    // an end inside the record's own header and properties
    Bytes inside = fbx_header();
    Bytes props{'I'};
    put32(props, 7);
    const std::size_t rec = open_record(inside, "B", 1, props);
    set32(inside, rec, static_cast<std::uint32_t>(rec + 14));
    inside.insert(inside.end(), 13, 0);
    JAGE_CHECK(!load(inside, m, error) && corrupt(error, "end offset outside its record or its parent"));
}

JAGE_TEST(fbx_malformed, zlib_array_is_bounded_by_its_element_count) {
    auto with_array = [](std::uint32_t count, const Bytes& values) {
        Bytes b = fbx_header();
        Bytes props{'i'};
        const Bytes z = a::zlib_store(values);
        put32(props, count);
        put32(props, 1);
        put32(props, static_cast<std::uint32_t>(z.size()));
        props.insert(props.end(), z.begin(), z.end());
        const std::size_t at = open_record(b, "X", 1, props);
        close_record(b, at, false);
        b.insert(b.end(), 13, 0);
        return b;
    };
    const Bytes eight(8, 1);
    a::Model m;
    std::string error;
    JAGE_CHECK(!load(with_array(2, eight), m, error) && error.find("no Objects or Connections") != std::string::npos);
    JAGE_CHECK(!load(with_array(1, eight), m, error) && corrupt(error, "zlib array that does not inflate to its element count"));
    JAGE_CHECK(!load(with_array(3, eight), m, error) && corrupt(error, "array shorter than its element count"));
}

JAGE_TEST(fbx_malformed, polygon_with_material_slot_minus_one_imports_without_a_material) {
    const std::string slot = "\t\tLayerElementMaterial: 0 {\n\t\t\tMappingInformationType: \"ByPolygon\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n\t\t\tMaterials: *1 {\n\t\t\t\ta: -1\n\t\t\t}\n\t\t}\n";
    const std::string material = "\tMaterial: 200, \"Material::mat\", \"\" {\n\t}\n";
    a::Model m;
    std::string error;
    // the audit's input: no model holds the geometry
    JAGE_CHECK(load_text(triangle_fbx(slot, material), m, error));
    JAGE_CHECK(m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].material == -1);
    // a model with one material: slot -1 is still no material, slot 0 is the material
    const std::string model = "\tModel: 300, \"Model::m\", \"Mesh\" {\n\t}\n";
    const std::string conns = "\tC: \"OO\",100,300\n\tC: \"OO\",200,300\n\tC: \"OO\",300,0\n";
    JAGE_CHECK(load_text(triangle_fbx(slot, material + model, conns), m, error));
    JAGE_CHECK(m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].material == -1);
    std::string slot0 = slot;
    slot0.replace(slot0.find("a: -1"), 5, "a: 0");
    JAGE_CHECK(load_text(triangle_fbx(slot0, material + model, conns), m, error));
    JAGE_CHECK(m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].material == 0);
}

JAGE_TEST(fbx_malformed, curve_with_fewer_values_than_key_times_is_sampled_inside_its_values) {
    auto curve = [](const char* times, const char* values) {
        return std::string("; FBX 7.4.0 project file\nObjects:  {\n\tModel: 1, \"Model::m\", \"Null\" {\n\t}\n\tAnimationStack: 2, \"AnimStack::s\", \"\" {\n\t}\n"
                           "\tAnimationLayer: 3, \"AnimLayer::l\", \"\" {\n\t}\n\tAnimationCurveNode: 4, \"AnimCurveNode::T\", \"\" {\n\t}\n"
                           "\tAnimationCurve: 5, \"AnimCurve::\", \"\" {\n\t\tKeyTime: ") + times + "\n\t\tKeyValueFloat: " + values + "\n\t}\n}\n"
               "Connections:  {\n\tC: \"OO\",3,2\n\tC: \"OO\",4,3\n\tC: \"OP\",4,1, \"Lcl Translation\"\n\tC: \"OP\",5,4, \"d|X\"\n}\n";
    };
    a::Model m;
    std::string error;
    // no values: the default
    JAGE_CHECK(load_text(curve("*1 {\n\t\t\ta: 0\n\t\t}", "*0 {\n\t\t\ta: \n\t\t}"), m, error));
    JAGE_CHECK(m.clips.size() == 1 && m.clips[0].channels.size() == 1 && m.clips[0].channels[0].values.size() == 3 && m.clips[0].channels[0].values[0] == 0.0f);
    // one value for two key times: the last value at both
    JAGE_CHECK(load_text(curve("*2 {\n\t\t\ta: 0,46186158000\n\t\t}", "*1 {\n\t\t\ta: 5\n\t\t}"), m, error));
    const bool two = m.clips.size() == 1 && m.clips[0].channels.size() == 1 && m.clips[0].channels[0].values.size() == 6;
    JAGE_CHECK(two);
    if (two) JAGE_CHECK(std::fabs(m.clips[0].channels[0].values[0] - 0.05f) < 1e-6f && std::fabs(m.clips[0].channels[0].values[3] - 0.05f) < 1e-6f);
}

JAGE_TEST(fbx_malformed, negative_layer_element_index_is_refused) {
    const std::string normals = "\t\tLayerElementNormal: 0 {\n\t\t\tMappingInformationType: \"ByPolygonVertex\"\n\t\t\tReferenceInformationType: \"IndexToDirect\"\n"
                                "\t\t\tNormals: *3 {\n\t\t\t\ta: 0.5,0.5,0.5\n\t\t\t}\n\t\t\tNormalsIndex: *3 {\n\t\t\t\ta: -1,-1,-1\n\t\t\t}\n\t\t}\n";
    a::Model m;
    std::string error;
    JAGE_CHECK(load_text(triangle_fbx(normals), m, error));
    const bool one = m.meshes.size() == 1 && m.meshes[0].primitives.size() == 1 && m.meshes[0].primitives[0].normals.size() == 3;
    JAGE_CHECK(one);
    if (!one) return;
    // no normal is read before the data: the corners take the generated face normal
    for (const a::Vec3& n : m.meshes[0].primitives[0].normals) JAGE_CHECK(n.x == 0.0f && n.y == 0.0f && n.z == 1.0f);
    // index 0 reads the one normal there is
    std::string zero = normals;
    zero.replace(zero.find("a: -1,-1,-1"), 11, "a: 0,0,0");
    JAGE_CHECK(load_text(triangle_fbx(zero), m, error) && m.meshes.size() == 1 && m.meshes[0].primitives[0].normals.size() == 3 && m.meshes[0].primitives[0].normals[0].x == 0.5f);
}
