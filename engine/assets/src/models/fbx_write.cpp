// Binary FBX 7.4 writer, own code (the Autodesk FBX SDK is not used): the bytes depend only on the model; load_fbx and Blender's importer read them back.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>

#include "export_common.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/detmath.hpp"

namespace jage::assets {
namespace {

static_assert(std::endian::native == std::endian::little);

constexpr std::uint32_t kFbxVersion = 7400;
constexpr double kMetresToCentimetres = 100.0;
constexpr double kRadiansToDegrees = 180.0 / 3.14159265358979323846;
constexpr std::size_t kNullRecordBytes = 13;

void warn(const std::string& message) { core::emit(core::Severity::Warning, "assets", "fbx export: " + message); }

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
void put64(std::vector<std::uint8_t>& out, std::uint64_t v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }

// One node record: its property bytes are encoded as they are added.
struct FbxNode {
    std::string name;
    std::vector<std::uint8_t> props;
    std::uint32_t count = 0;
    std::vector<std::unique_ptr<FbxNode>> children;

    FbxNode& add(std::string_view child) { children.push_back(std::make_unique<FbxNode>()); children.back()->name = child; return *children.back(); }
    FbxNode& tag(char type) { props.push_back(static_cast<std::uint8_t>(type)); ++count; return *this; }
    FbxNode& i32(std::int32_t v) { tag('I'); put32(props, static_cast<std::uint32_t>(v)); return *this; }
    FbxNode& i64(std::int64_t v) { tag('L'); put64(props, static_cast<std::uint64_t>(v)); return *this; }
    FbxNode& f64(double v) { tag('D'); put64(props, std::bit_cast<std::uint64_t>(v)); return *this; }
    FbxNode& boolean(bool v) { tag('C'); props.push_back(v ? 1 : 0); return *this; }
    FbxNode& str(std::string_view s) { tag('S'); put32(props, static_cast<std::uint32_t>(s.size())); props.insert(props.end(), s.begin(), s.end()); return *this; }
    FbxNode& raw(const std::uint8_t* data, std::size_t size) { tag('R'); put32(props, static_cast<std::uint32_t>(size)); props.insert(props.end(), data, data + size); return *this; }
    FbxNode& array(char type, const void* data, std::size_t elements, std::size_t element_size) {
        tag(type);
        const std::size_t bytes = elements * element_size;
        const auto* p = static_cast<const std::uint8_t*>(data);
        std::vector<std::uint8_t> packed;
        if (bytes >= 32) packed = zlib_deflate(std::span<const std::uint8_t>(p, bytes));
        put32(props, static_cast<std::uint32_t>(elements));
        if (!packed.empty() && packed.size() < bytes) {
            put32(props, 1);
            put32(props, static_cast<std::uint32_t>(packed.size()));
            props.insert(props.end(), packed.begin(), packed.end());
        } else {
            put32(props, 0);
            put32(props, static_cast<std::uint32_t>(bytes));
            props.insert(props.end(), p, p + bytes);
        }
        return *this;
    }
    FbxNode& ints(const std::vector<std::int32_t>& v) { return array('i', v.data(), v.size(), sizeof(std::int32_t)); }
    FbxNode& doubles(const std::vector<double>& v) { return array('d', v.data(), v.size(), sizeof(double)); }
};

// A node without properties and children, like References, is followed by a null record unless it is the last of its list.
void write_node(std::vector<std::uint8_t>& out, const FbxNode& n, bool last) {
    const std::size_t head = out.size();
    put32(out, 0);
    put32(out, n.count);
    put32(out, static_cast<std::uint32_t>(n.props.size()));
    out.push_back(static_cast<std::uint8_t>(n.name.size()));
    out.insert(out.end(), n.name.begin(), n.name.end());
    out.insert(out.end(), n.props.begin(), n.props.end());
    if (!n.children.empty()) {
        for (const auto& c : n.children) write_node(out, *c, c == n.children.back());
        out.insert(out.end(), kNullRecordBytes, 0);
    } else if (n.props.empty() && !last) {
        out.insert(out.end(), kNullRecordBytes, 0);
    }
    const std::uint32_t end = static_cast<std::uint32_t>(out.size());
    for (int i = 0; i < 4; ++i) out[head + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(end >> (8 * i));
}

// "Name\0\1Class", the label every object carries
std::string label(std::string name, const char* cls) {
    std::replace(name.begin(), name.end(), '\0', '_');
    name.push_back('\0');
    name.push_back('\1');
    name += cls;
    return name;
}

FbxNode& prop_header(FbxNode& p70, const char* name, const char* type, const char* kind, const char* flags) {
    FbxNode& p = p70.add("P");
    p.str(name).str(type).str(kind).str(flags);
    return p;
}
void prop_int(FbxNode& p70, const char* name, int v) { prop_header(p70, name, "int", "Integer", "").i32(v); }
void prop_number(FbxNode& p70, const char* name, double v) { prop_header(p70, name, "Number", "", "A").f64(v); }
void prop_vector(FbxNode& p70, const char* name, const char* type, double x, double y, double z) { prop_header(p70, name, type, "", "A").f64(x).f64(y).f64(z); }

// Rotation as FBX Euler angles in degrees, order XYZ (R = Rz * Ry * Rx, the order load_fbx and Blender apply)
void euler_xyz_degrees(Vec4 q, double out[3]) {
    double x = static_cast<double>(q.x), y = static_cast<double>(q.y), z = static_cast<double>(q.z), w = static_cast<double>(q.w);
    const double len = std::sqrt(x * x + y * y + z * z + w * w);
    if (len < 1e-12) { out[0] = out[1] = out[2] = 0; return; }
    x /= len; y /= len; z /= len; w /= len;
    const double r10 = 2 * (x * y + z * w), r11 = 1 - 2 * (x * x + z * z), r12 = 2 * (y * z - x * w);
    const double r00 = 1 - 2 * (y * y + z * z), r20 = 2 * (x * z - y * w), r21 = 2 * (y * z + x * w), r22 = 1 - 2 * (x * x + y * y);
    double a, b, c;
    b = jage::core::detmath::asin(std::clamp(-r20, -1.0, 1.0));
    if (std::fabs(r20) < 0.9999999) { a = jage::core::detmath::atan2(r21, r22); c = jage::core::detmath::atan2(r10, r00); }
    else { a = jage::core::detmath::atan2(-r12, r11); c = 0; }
    out[0] = a * kRadiansToDegrees;
    out[1] = b * kRadiansToDegrees;
    out[2] = c * kRadiansToDegrees;
}

struct ExportNode {
    std::string name;
    Vec3 translation;
    Vec4 rotation{0, 0, 0, 1};
    Vec3 scale{1, 1, 1};
    int mesh = -1;
    int parent = -1;
};

struct MeshPlan {
    std::vector<int> slots;      // material index per slot, -1 for a primitive without a material
    std::vector<int> prim_slot;  // slot per primitive, -1 for a primitive without a triangle
    bool geometry = false;
    bool materials = false;      // slots carry materials; false for the single unassigned slot
    std::int64_t id = 0;
};

using Bits3 = std::array<std::uint32_t, 3>;
using Bits4 = std::array<std::uint32_t, 4>;
std::uint32_t bits_of(float f) { return f == 0.0f ? 0u : std::bit_cast<std::uint32_t>(f); }

// distinct values in first-use order: the data array and one index per corner
struct Indexed {
    std::vector<double> data;
    std::vector<std::int32_t> index;
    std::map<Bits4, std::int32_t> seen;
    void add(const Bits4& key, std::initializer_list<double> values) {
        const auto it = seen.find(key);
        if (it != seen.end()) { index.push_back(it->second); return; }
        const std::int32_t at = static_cast<std::int32_t>(seen.size());
        seen.emplace(key, at);
        index.push_back(at);
        data.insert(data.end(), values);
    }
};

void write_geometry(FbxNode& objects, const MeshData& mesh, const MeshPlan& plan) {
    FbxNode& g = objects.add("Geometry");
    g.i64(plan.id).str(label(mesh.name, "Geometry")).str("Mesh");
    g.add("GeometryVersion").i32(124);
    bool want_normals = false, want_colors = false;
    bool want_uv[4] = {false, false, false, false};
    for (std::size_t pi = 0; pi < mesh.primitives.size(); ++pi) {
        const MeshPrimitive& p = mesh.primitives[pi];
        if (plan.prim_slot[pi] < 0) continue;
        const std::size_t n = p.positions.size();
        want_normals |= detail::has_per_vertex(p.normals.size(), n);
        want_uv[0] |= detail::has_per_vertex(p.uv0.size(), n);
        want_uv[1] |= detail::has_per_vertex(p.uv1.size(), n);
        want_uv[2] |= detail::has_per_vertex(p.uv2.size(), n);
        want_uv[3] |= detail::has_per_vertex(p.uv3.size(), n);
        want_colors |= detail::has_per_vertex(p.colors.size(), n);
    }
    std::vector<double> points, normals;
    std::vector<std::int32_t> polygon_index, polygon_slot;
    std::map<Bits3, std::int32_t> point_of;
    Indexed uv[4], colors;
    for (std::size_t pi = 0; pi < mesh.primitives.size(); ++pi) {
        const MeshPrimitive& p = mesh.primitives[pi];
        if (plan.prim_slot[pi] < 0) continue;
        const std::size_t n = p.positions.size();
        const bool has_normals = detail::has_per_vertex(p.normals.size(), n), has_colors = detail::has_per_vertex(p.colors.size(), n);
        const std::vector<Vec2>* uv_src[4] = {&p.uv0, &p.uv1, &p.uv2, &p.uv3};
        const bool has_uv[4] = {detail::has_per_vertex(p.uv0.size(), n), detail::has_per_vertex(p.uv1.size(), n), detail::has_per_vertex(p.uv2.size(), n), detail::has_per_vertex(p.uv3.size(), n)};
        for (std::size_t t = 0; t + 2 < p.indices.size(); t += 3) {
            polygon_slot.push_back(plan.prim_slot[pi]);
            Vec3 face{0, 0, 1};
            if (want_normals && !has_normals) {
                const Vec3 &a = p.positions[p.indices[t]], &b = p.positions[p.indices[t + 1]], &c = p.positions[p.indices[t + 2]];
                const Vec3 e1{b.x - a.x, b.y - a.y, b.z - a.z}, e2{c.x - a.x, c.y - a.y, c.z - a.z};
                const Vec3 cr{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                const float len = std::sqrt(cr.x * cr.x + cr.y * cr.y + cr.z * cr.z);
                if (len > 1e-12f) face = Vec3{cr.x / len, cr.y / len, cr.z / len};
            }
            for (std::size_t k = 0; k < 3; ++k) {
                const std::uint32_t v = p.indices[t + k];
                const Vec3& pos = p.positions[v];
                const Bits3 key{bits_of(pos.x), bits_of(pos.y), bits_of(pos.z)};
                auto found = point_of.find(key);
                if (found == point_of.end()) {
                    found = point_of.emplace(key, static_cast<std::int32_t>(point_of.size())).first;
                    points.push_back(static_cast<double>(pos.x) * kMetresToCentimetres);
                    points.push_back(static_cast<double>(pos.y) * kMetresToCentimetres);
                    points.push_back(static_cast<double>(pos.z) * kMetresToCentimetres);
                }
                polygon_index.push_back(k == 2 ? ~found->second : found->second);
                if (want_normals) {
                    const Vec3& nr = has_normals ? p.normals[v] : face;
                    normals.insert(normals.end(), {static_cast<double>(nr.x), static_cast<double>(nr.y), static_cast<double>(nr.z)});
                }
                for (int c = 0; c < 4; ++c) {
                    if (!want_uv[c]) continue;
                    const Vec2 u = has_uv[c] ? (*uv_src[c])[v] : Vec2{};
                    uv[c].add({bits_of(u.x), bits_of(u.y), 0, 0}, {static_cast<double>(u.x), 1.0 - static_cast<double>(u.y)});
                }
                if (want_colors) { const Vec4 c = has_colors ? p.colors[v] : Vec4{}; colors.add({bits_of(c.x), bits_of(c.y), bits_of(c.z), bits_of(c.w)}, {static_cast<double>(c.x), static_cast<double>(c.y), static_cast<double>(c.z), static_cast<double>(c.w)}); }
            }
        }
    }
    g.add("Vertices").doubles(points);
    g.add("PolygonVertexIndex").ints(polygon_index);
    int typed_normal = -1, typed_material = -1, typed_color = -1;
    int typed_uv[4] = {-1, -1, -1, -1};
    auto layer_element = [&](const char* type, int typed, const char* name, const char* mapping, const char* reference) -> FbxNode& {
        FbxNode& e = g.add(type);
        e.i32(typed);
        e.add("Version").i32(101);
        e.add("Name").str(name);
        e.add("MappingInformationType").str(mapping);
        e.add("ReferenceInformationType").str(reference);
        return e;
    };
    if (want_normals) {
        typed_normal = 0;
        layer_element("LayerElementNormal", 0, "", "ByPolygonVertex", "Direct").add("Normals").doubles(normals);
    }
    constexpr const char* kUvNames[4] = {"UVMap", "UVMap1", "UVMap2", "UVMap3"};
    for (int c = 0; c < 4; ++c) {
        if (!want_uv[c]) continue;
        typed_uv[c] = c;
        FbxNode& e = layer_element("LayerElementUV", c, kUvNames[c], "ByPolygonVertex", "IndexToDirect");
        e.add("UV").doubles(uv[c].data);
        e.add("UVIndex").ints(uv[c].index);
    }
    if (want_colors) {
        typed_color = 0;
        FbxNode& e = layer_element("LayerElementColor", 0, "Col", "ByPolygonVertex", "IndexToDirect");
        e.add("Colors").doubles(colors.data);
        e.add("ColorIndex").ints(colors.index);
    }
    if (plan.materials) {
        typed_material = 0;
        layer_element("LayerElementMaterial", 0, "", "ByPolygon", "IndexToDirect").add("Materials").ints(polygon_slot);
    }
    auto element = [](FbxNode& layer, const char* type, int typed) {
        if (typed < 0) return;
        FbxNode& e = layer.add("LayerElement");
        e.add("Type").str(type);
        e.add("TypedIndex").i32(typed);
    };
    FbxNode& layer0 = g.add("Layer");
    layer0.i32(0);
    layer0.add("Version").i32(100);
    element(layer0, "LayerElementNormal", typed_normal);
    element(layer0, "LayerElementMaterial", typed_material);
    element(layer0, "LayerElementUV", typed_uv[0]);
    element(layer0, "LayerElementColor", typed_color);
    for (int c = 1; c < 4; ++c) {
        if (typed_uv[c] < 0) continue;
        FbxNode& layer = g.add("Layer");
        layer.i32(c);
        layer.add("Version").i32(100);
        element(layer, "LayerElementUV", typed_uv[c]);
    }
}

struct TextureLink {
    int material;
    std::string image;
    const char* property;
};

}  // namespace

std::vector<std::uint8_t> save_fbx(const Model& m, const ExportOptions&) {
    detail::ExportPlan plan;
    std::string error;
    if (!detail::plan_export(m, plan, error)) { core::emit(core::Severity::Error, "assets", "fbx export: " + error); return {}; }
    if (!m.skins.empty() || !m.clips.empty()) warn("skins and clips are not written");

    std::vector<MeshPlan> meshes(m.meshes.size());
    bool need_default = false;
    for (std::size_t i = 0; i < m.meshes.size(); ++i) {
        MeshPlan& mp = meshes[i];
        for (const MeshPrimitive& p : m.meshes[i].primitives) {
            if (detail::triangle_count(p) == 0) { mp.prim_slot.push_back(-1); continue; }
            auto at = std::find(mp.slots.begin(), mp.slots.end(), p.material);
            if (at == mp.slots.end()) at = mp.slots.insert(mp.slots.end(), p.material);
            mp.prim_slot.push_back(static_cast<int>(at - mp.slots.begin()));
        }
        mp.geometry = !mp.slots.empty();
        mp.materials = mp.geometry && !(mp.slots.size() == 1 && mp.slots[0] < 0);
        if (mp.materials && std::find(mp.slots.begin(), mp.slots.end(), -1) != mp.slots.end()) need_default = true;
    }

    std::vector<ExportNode> nodes;
    if (!m.nodes.empty()) {
        for (std::size_t i = 0; i < m.nodes.size(); ++i) {
            const NodeData& nd = m.nodes[i];
            nodes.push_back(ExportNode{nd.name, nd.translation, nd.rotation, nd.scale, nd.mesh, plan.parent[i]});
        }
    } else {
        for (std::size_t i = 0; i < m.meshes.size(); ++i) if (meshes[i].geometry) nodes.push_back(ExportNode{m.meshes[i].name, {}, {0, 0, 0, 1}, {1, 1, 1}, static_cast<int>(i), -1});
    }

    std::vector<TextureLink> links;
    for (std::size_t i = 0; i < m.materials.size(); ++i) {
        const MaterialData& md = m.materials[i];
        const struct { const TextureRef& ref; const char* property; } refs[] = {{md.base_color_texture, "DiffuseColor"}, {md.normal_texture, "NormalMap"}, {md.emissive_texture, "EmissiveColor"}, {md.metallic_roughness_texture, "ReflectionFactor"}};
        for (const auto& r : refs) {
            if (r.ref.image.empty()) continue;
            const std::string& img = r.ref.image;
            if (img.compare(0, 9, "embedded:") == 0) { warn("material '" + md.name + "': the embedded image '" + img + "' is left out, FBX textures are files"); continue; }
            if (img[0] == '/' || img[0] == '\\' || (img.size() > 1 && img[1] == ':') || img.find("://") != std::string::npos) { warn("material '" + md.name + "': image '" + img + "' is not a relative path, texture left out"); continue; }
            links.push_back(TextureLink{static_cast<int>(i), img, r.property});
        }
        if (!md.occlusion_texture.image.empty()) warn("material '" + md.name + "': the occlusion texture is left out, FBX has no occlusion slot");
    }

    std::int64_t next_id = 1000000;
    std::vector<std::int64_t> node_id, material_id;
    std::map<std::string, std::int64_t> texture_id;
    for (std::size_t i = 0; i < nodes.size(); ++i) node_id.push_back(next_id++);
    std::size_t geometry_count = 0;
    for (MeshPlan& mp : meshes) if (mp.geometry) { mp.id = next_id++; ++geometry_count; }
    for (std::size_t i = 0; i < m.materials.size(); ++i) material_id.push_back(next_id++);
    const std::int64_t default_material = need_default ? next_id++ : 0;
    for (const TextureLink& l : links) if (!texture_id.contains(l.image)) texture_id.emplace(l.image, next_id++);
    std::vector<std::string> texture_order;
    for (const TextureLink& l : links) if (std::find(texture_order.begin(), texture_order.end(), l.image) == texture_order.end()) texture_order.push_back(l.image);

    FbxNode top;
    FbxNode& header = top.add("FBXHeaderExtension");
    header.add("FBXHeaderVersion").i32(1003);
    header.add("FBXVersion").i32(static_cast<std::int32_t>(kFbxVersion));
    FbxNode& stamp = header.add("CreationTimeStamp");
    stamp.add("Version").i32(1000);
    struct Field { const char* name; int value; };
    for (const Field& f : {Field{"Year", 1970}, Field{"Month", 1}, Field{"Day", 1}, Field{"Hour", 10}, Field{"Minute", 0}, Field{"Second", 0}, Field{"Millisecond", 0}}) stamp.add(f.name).i32(f.value);
    header.add("Creator").str("JAGE");
    FbxNode& scene_info = header.add("SceneInfo");
    scene_info.str(label("GlobalInfo", "SceneInfo")).str("UserData");
    scene_info.add("Type").str("UserData");
    scene_info.add("Version").i32(100);
    FbxNode& meta = scene_info.add("MetaData");
    meta.add("Version").i32(100);
    for (const char* field : {"Title", "Subject", "Author", "Keywords", "Revision", "Comment"}) meta.add(field).str("");
    static constexpr std::uint8_t kFileId[16] = {0x28, 0xb3, 0x2a, 0xeb, 0xb6, 0x24, 0xcc, 0xc2, 0xbf, 0xc8, 0xb0, 0x2a, 0xa9, 0x2b, 0xfc, 0xf1};
    top.add("FileId").raw(kFileId, sizeof kFileId);
    top.add("CreationTime").str("1970-01-01 10:00:00:000");
    top.add("Creator").str("JAGE");

    FbxNode& settings = top.add("GlobalSettings");
    settings.add("Version").i32(1000);
    FbxNode& gp = settings.add("Properties70");
    prop_int(gp, "UpAxis", 1);
    prop_int(gp, "UpAxisSign", 1);
    prop_int(gp, "FrontAxis", 2);
    prop_int(gp, "FrontAxisSign", 1);
    prop_int(gp, "CoordAxis", 0);
    prop_int(gp, "CoordAxisSign", 1);
    prop_int(gp, "OriginalUpAxis", -1);
    prop_int(gp, "OriginalUpAxisSign", 1);
    prop_header(gp, "UnitScaleFactor", "double", "Number", "").f64(1.0);
    prop_header(gp, "OriginalUnitScaleFactor", "double", "Number", "").f64(1.0);

    FbxNode& documents = top.add("Documents");
    documents.add("Count").i32(1);
    FbxNode& document = documents.add("Document");
    document.i64(next_id).str("").str("Scene");
    FbxNode& dp = document.add("Properties70");
    prop_header(dp, "SourceObject", "object", "", "");
    prop_header(dp, "ActiveAnimStackName", "KString", "", "").str("");
    document.add("RootNode").i64(0);
    top.add("References");

    const std::size_t material_objects = m.materials.size() + (need_default ? 1 : 0);
    FbxNode& definitions = top.add("Definitions");
    definitions.add("Version").i32(100);
    definitions.add("Count").i32(static_cast<std::int32_t>(1 + nodes.size() + geometry_count + material_objects + texture_id.size()));
    auto object_type = [&](const char* type, std::size_t count) {
        if (count == 0) return;
        FbxNode& t = definitions.add("ObjectType");
        t.str(type);
        t.add("Count").i32(static_cast<std::int32_t>(count));
    };
    object_type("GlobalSettings", 1);
    object_type("Model", nodes.size());
    object_type("Geometry", geometry_count);
    object_type("Material", material_objects);
    object_type("Texture", texture_id.size());

    FbxNode& objects = top.add("Objects");
    for (std::size_t i = 0; i < m.meshes.size(); ++i) if (meshes[i].geometry) write_geometry(objects, m.meshes[i], meshes[i]);
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const ExportNode& nd = nodes[i];
        const bool has_mesh = nd.mesh >= 0 && meshes[static_cast<std::size_t>(nd.mesh)].geometry;
        FbxNode& model = objects.add("Model");
        model.i64(node_id[i]).str(label(nd.name, "Model")).str(has_mesh ? "Mesh" : "Null");
        model.add("Version").i32(232);
        FbxNode& p70 = model.add("Properties70");
        prop_int(p70, "InheritType", 1);
        double euler[3];
        euler_xyz_degrees(nd.rotation, euler);
        prop_vector(p70, "Lcl Translation", "Lcl Translation", static_cast<double>(nd.translation.x) * kMetresToCentimetres, static_cast<double>(nd.translation.y) * kMetresToCentimetres, static_cast<double>(nd.translation.z) * kMetresToCentimetres);
        prop_vector(p70, "Lcl Rotation", "Lcl Rotation", euler[0], euler[1], euler[2]);
        prop_vector(p70, "Lcl Scaling", "Lcl Scaling", static_cast<double>(nd.scale.x), static_cast<double>(nd.scale.y), static_cast<double>(nd.scale.z));
        model.add("Shading").boolean(true);
        model.add("Culling").str("CullingOff");
    }
    auto write_material = [&](std::int64_t id, const MaterialData& md) {
        FbxNode& mat = objects.add("Material");
        mat.i64(id).str(label(md.name, "Material")).str("");
        mat.add("Version").i32(102);
        mat.add("ShadingModel").str("phong");
        mat.add("MultiLayer").i32(0);
        FbxNode& p70 = mat.add("Properties70");
        const double rough = std::clamp(static_cast<double>(md.roughness), 0.0, 1.0);
        const double shininess = (10.0 * (1.0 - rough)) * (10.0 * (1.0 - rough));
        prop_vector(p70, "DiffuseColor", "Color", static_cast<double>(md.base_color.x), static_cast<double>(md.base_color.y), static_cast<double>(md.base_color.z));
        prop_vector(p70, "EmissiveColor", "Color", static_cast<double>(md.emissive.x), static_cast<double>(md.emissive.y), static_cast<double>(md.emissive.z));
        prop_number(p70, "EmissiveFactor", 1.0);
        prop_header(p70, "Opacity", "double", "Number", "").f64(static_cast<double>(md.base_color.w));
        prop_number(p70, "ReflectionFactor", static_cast<double>(md.metallic));
        prop_number(p70, "ShininessExponent", shininess);
        // the layout of the map on ReflectionFactor, which load_fbx prefers over the creator rule: a grayscale map survives the round trip
        if (!md.metallic_roughness_texture.image.empty()) prop_header(p70, "JAGEMetallicMapGray", "bool", "", "").i32(md.metallic_map_gray ? 1 : 0);
    };
    for (std::size_t i = 0; i < m.materials.size(); ++i) write_material(material_id[i], m.materials[i]);
    if (need_default) { MaterialData fallback; fallback.name = "Default"; fallback.base_color = Vec4{0.8f, 0.8f, 0.8f, 1.0f}; fallback.metallic = 0; fallback.roughness = 1; write_material(default_material, fallback); }
    for (const std::string& image : texture_order) {
        FbxNode& tex = objects.add("Texture");
        tex.i64(texture_id[image]).str(label(image, "Texture")).str("");
        tex.add("Type").str("TextureVideoClip");
        tex.add("Version").i32(202);
        tex.add("TextureName").str("Texture::" + image);
        tex.add("Media").str("");
        std::string path = image;
        std::replace(path.begin(), path.end(), '\\', '/');
        tex.add("FileName").str(path);
        tex.add("RelativeFilename").str(path);
    }

    FbxNode& connections = top.add("Connections");
    auto connect = [&](std::int64_t child, std::int64_t parent) { connections.add("C").str("OO").i64(child).i64(parent); };
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const ExportNode& nd = nodes[i];
        connect(node_id[i], nd.parent >= 0 ? node_id[static_cast<std::size_t>(nd.parent)] : 0);
        if (nd.mesh < 0 || !meshes[static_cast<std::size_t>(nd.mesh)].geometry) continue;
        const MeshPlan& mp = meshes[static_cast<std::size_t>(nd.mesh)];
        connect(mp.id, node_id[i]);
        if (!mp.materials) continue;
        for (const int slot_material : mp.slots) connect(slot_material >= 0 ? material_id[static_cast<std::size_t>(slot_material)] : default_material, node_id[i]);
    }
    for (const TextureLink& l : links) connections.add("C").str("OP").i64(texture_id[l.image]).i64(material_id[static_cast<std::size_t>(l.material)]).str(l.property);
    top.add("Takes").add("Current").str("");

    std::vector<std::uint8_t> out;
    static constexpr char kMagic[] = "Kaydara FBX Binary  ";
    out.insert(out.end(), kMagic, kMagic + 20);
    out.push_back(0x00);
    out.push_back(0x1A);
    out.push_back(0x00);
    put32(out, kFbxVersion);
    for (const auto& c : top.children) write_node(out, *c, c == top.children.back());
    out.insert(out.end(), kNullRecordBytes, 0);
    static constexpr std::uint8_t kFooterId[16] = {0xfa, 0xbc, 0xab, 0x09, 0xd0, 0xc8, 0xd4, 0x66, 0xb1, 0x76, 0xfb, 0x83, 0x1c, 0xf7, 0x26, 0x7e};
    static constexpr std::uint8_t kFooterMagic[16] = {0xf8, 0x5a, 0x8c, 0x6a, 0xde, 0xf5, 0xd9, 0x7e, 0xec, 0xe9, 0x0c, 0xe3, 0x75, 0x8f, 0x29, 0x0b};
    out.insert(out.end(), kFooterId, kFooterId + sizeof kFooterId);
    put32(out, 0);
    const std::size_t pad = 16 - (out.size() % 16);
    out.insert(out.end(), pad, 0);
    put32(out, kFbxVersion);
    out.insert(out.end(), 120, 0);
    out.insert(out.end(), kFooterMagic, kFooterMagic + sizeof kFooterMagic);
    if (out.size() > 0xFFFFFFFFu) { core::emit(core::Severity::Error, "assets", "fbx export: the model does not fit the 32-bit offsets of FBX 7.4"); return {}; }
    return out;
}

}  // namespace jage::assets
