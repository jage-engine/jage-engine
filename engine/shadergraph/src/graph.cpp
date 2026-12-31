// source: own, manual 21 "The graph document"

// The shader graph document: the model, its deterministic JSON and the name tables of its enums.
#include "jage/shadergraph/graph.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <set>
#include <tuple>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"

namespace jage::shadergraph {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

template <typename E, std::size_t N>
std::string_view enum_name(const std::array<std::string_view, N>& names, E e) noexcept {
    const auto i = static_cast<std::size_t>(e);
    return i < N ? names[i] : std::string_view{};
}
template <typename E, std::size_t N>
bool enum_from(const std::array<std::string_view, N>& names, std::string_view s, E& out) noexcept {
    for (std::size_t i = 0; i < N; ++i) if (names[i] == s) { out = static_cast<E>(i); return true; }
    return false;
}

constexpr std::array<std::string_view, 19> kValueTypes = {"float", "vector2", "vector3", "vector4", "boolean", "matrix2", "matrix3", "matrix4", "texture2d", "texture2d_array", "texture3d", "cubemap", "sampler_state", "gradient", "virtual_texture", "property_connection_state", "dynamic_vector", "dynamic_matrix", "dynamic_value"};
constexpr std::array<std::string_view, 5> kSpaces = {"object", "view", "world", "tangent", "absolute_world"};
constexpr std::array<std::string_view, 6> kScreenModes = {"default", "raw", "center", "tiled", "pixel", "clip"};
constexpr std::array<std::string_view, 6> kTextureDefaults = {"white", "black", "grey", "normal_map", "linear_grey", "red"};
constexpr std::array<std::string_view, 16> kPropertyTypes = {"float", "vector2", "vector3", "vector4", "color", "boolean", "texture2d", "texture2d_array", "texture3d", "cubemap", "matrix2", "matrix3", "matrix4", "sampler_state", "gradient", "virtual_texture"};
constexpr std::array<std::string_view, 4> kFloatModes = {"default", "slider", "integer", "enum"};
constexpr std::array<std::string_view, 4> kDeclarations = {"do_not_declare", "global", "per_material", "hybrid_per_instance"};
constexpr std::array<std::string_view, 3> kFilters = {"linear", "point", "trilinear"};
constexpr std::array<std::string_view, 4> kWraps = {"repeat", "clamp", "mirror", "mirror_once"};
constexpr std::array<std::string_view, 2> kKeywordKinds = {"boolean", "enum"};
constexpr std::array<std::string_view, 4> kKeywordDefinitions = {"shader_feature", "multi_compile", "predefined", "dynamic_branch"};
constexpr std::array<std::string_view, 2> kKeywordScopes = {"local", "global"};
constexpr std::array<std::string_view, 2> kMaterials = {"lit", "unlit"};
constexpr std::array<std::string_view, 2> kWorkflows = {"specular", "metallic"};
constexpr std::array<std::string_view, 2> kSurfaces = {"opaque", "transparent"};
constexpr std::array<std::string_view, 4> kAlphaModes = {"alpha", "premultiply", "additive", "multiply"};
constexpr std::array<std::string_view, 3> kRenderFaces = {"both", "back", "front"};
constexpr std::array<std::string_view, 3> kZWrites = {"auto", "force_enabled", "force_disabled"};
constexpr std::array<std::string_view, 9> kZTests = {"disabled", "never", "less", "equal", "less_equal", "greater", "not_equal", "greater_equal", "always"};
constexpr std::array<std::string_view, 8> kStencilOps = {"keep", "zero", "replace", "inc_clamp", "dec_clamp", "invert", "inc_wrap", "dec_wrap"};
constexpr std::array<std::string_view, 3> kNormalSpaces = {"tangent", "object", "world"};
constexpr std::array<std::string_view, 2> kShadowReceiverPlanes = {"geometric", "shading_normal"};
constexpr std::array<std::string_view, 4> kSubsurfaces = {"none", "skin", "transmission", "leaf"};

Value floats(std::span<const float> v, std::size_t min_count) {
    std::size_t n = v.size();
    while (n > min_count && v[n - 1] == 0.0f) --n;
    Array a;
    for (std::size_t i = 0; i < n; ++i) a.push_back(float_value(v[i]));
    return Value(std::move(a));
}
bool read_floats(const Value* v, float* out, std::size_t max) {
    if (v == nullptr) return true;
    if (v->is_number()) { out[0] = static_cast<float>(v->as_double()); return true; }
    if (v->type() != Type::Array) return false;
    const Array& a = v->as_array();
    if (a.size() > max) return false;
    for (std::size_t i = 0; i < a.size(); ++i) { if (!a[i].is_number()) return false; out[i] = static_cast<float>(a[i].as_double()); }
    return true;
}
std::string str(const Value& o, std::string_view key, std::string_view fallback = {}) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(fallback);
}
bool flag(const Value& o, std::string_view key, bool fallback) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == Type::Bool ? v->as_bool() : fallback;
}
double num(const Value& o, std::string_view key, double fallback) {
    const Value* v = o.find(key);
    return v != nullptr && v->is_number() ? v->as_double() : fallback;
}
template <typename E, std::size_t N>
bool read_enum(const Value& o, std::string_view key, const std::array<std::string_view, N>& names, E& out, std::string& error) {
    const Value* v = o.find(key);
    if (v == nullptr) return true;
    if (v->type() != Type::String || !enum_from(names, v->as_string(), out)) { error = std::string(key) + ": unknown value"; return false; }
    return true;
}

Value port_value_json(const PortValue& p) {
    Object o;
    o.emplace_back("value", floats(p.value, 1));
    if (p.channel != 0) o.emplace_back("channel", Value(static_cast<int>(p.channel)));
    if (p.space != Space::World) o.emplace_back("space", Value(space_name(p.space)));
    if (p.screen != ScreenMode::Default) o.emplace_back("screen", Value(screen_mode_name(p.screen)));
    if (!p.texture.empty()) o.emplace_back("texture", Value(p.texture));
    return Value(std::move(o));
}
bool port_value_from(const Value& v, PortValue& p, std::string& error) {
    if (v.type() != Type::Object) { error = "input value is not an object"; return false; }
    if (!read_floats(v.find("value"), p.value.data(), 16)) { error = "input value: numbers expected"; return false; }
    p.channel = static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(num(v, "channel", 0)), 0, 7));
    if (const Value* s = v.find("space"); s != nullptr && (s->type() != Type::String || !space_from_name(s->as_string(), p.space))) { error = "input space: unknown"; return false; }
    if (const Value* s = v.find("screen"); s != nullptr && (s->type() != Type::String || !screen_mode_from_name(s->as_string(), p.screen))) { error = "input screen mode: unknown"; return false; }
    p.texture = str(v, "texture");
    return true;
}
}  // namespace

// ---- enum names ----------------------------------------------------------------------------

std::string_view value_type_name(ValueType t) noexcept { return enum_name(kValueTypes, t); }
bool value_type_from_name(std::string_view n, ValueType& out) noexcept { return enum_from(kValueTypes, n, out); }
std::uint32_t channel_count(ValueType t) noexcept {
    switch (t) {
        case ValueType::Float: case ValueType::Boolean: return 1;
        case ValueType::Vector2: return 2;
        case ValueType::Vector3: return 3;
        case ValueType::Vector4: case ValueType::DynamicVector: return 4;
        case ValueType::Matrix2: return 4;
        case ValueType::Matrix3: return 9;
        case ValueType::Matrix4: case ValueType::DynamicMatrix: case ValueType::DynamicValue: return 16;
        default: return 0;
    }
}
bool is_vector(ValueType t) noexcept { return t == ValueType::Float || t == ValueType::Vector2 || t == ValueType::Vector3 || t == ValueType::Vector4; }
bool is_matrix(ValueType t) noexcept { return t == ValueType::Matrix2 || t == ValueType::Matrix3 || t == ValueType::Matrix4; }
bool is_dynamic(ValueType t) noexcept { return t == ValueType::DynamicVector || t == ValueType::DynamicMatrix || t == ValueType::DynamicValue; }
ValueType vector_of(std::uint32_t c) noexcept { return c <= 1 ? ValueType::Float : c == 2 ? ValueType::Vector2 : c == 3 ? ValueType::Vector3 : ValueType::Vector4; }
std::string_view space_name(Space s) noexcept { return enum_name(kSpaces, s); }
bool space_from_name(std::string_view n, Space& out) noexcept { return enum_from(kSpaces, n, out); }
std::string_view screen_mode_name(ScreenMode s) noexcept { return enum_name(kScreenModes, s); }
bool screen_mode_from_name(std::string_view n, ScreenMode& out) noexcept { return enum_from(kScreenModes, n, out); }
std::string_view texture_default_name(TextureDefault d) noexcept { return enum_name(kTextureDefaults, d); }
bool texture_default_from_name(std::string_view n, TextureDefault& out) noexcept { return enum_from(kTextureDefaults, n, out); }
std::string_view property_type_name(PropertyType t) noexcept { return enum_name(kPropertyTypes, t); }
bool property_type_from_name(std::string_view n, PropertyType& out) noexcept { return enum_from(kPropertyTypes, n, out); }
// the slot type a property node outputs; a colour is a four-component vector
ValueType property_value_type(PropertyType t) noexcept {
    switch (t) {
        case PropertyType::Float: return ValueType::Float;
        case PropertyType::Vector2: return ValueType::Vector2;
        case PropertyType::Vector3: return ValueType::Vector3;
        case PropertyType::Vector4: case PropertyType::Color: return ValueType::Vector4;
        case PropertyType::Boolean: return ValueType::Boolean;
        case PropertyType::Texture2D: return ValueType::Texture2D;
        case PropertyType::Texture2DArray: return ValueType::Texture2DArray;
        case PropertyType::Texture3D: return ValueType::Texture3D;
        case PropertyType::Cubemap: return ValueType::Cubemap;
        case PropertyType::Matrix2: return ValueType::Matrix2;
        case PropertyType::Matrix3: return ValueType::Matrix3;
        case PropertyType::Matrix4: return ValueType::Matrix4;
        case PropertyType::SamplerState: return ValueType::SamplerState;
        case PropertyType::Gradient: return ValueType::Gradient;
        case PropertyType::VirtualTexture: return ValueType::VirtualTexture;
    }
    return ValueType::Float;
}

Value float_value(float f) {
    if (!std::isfinite(f)) return Value(0.0);
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, f);
    return Value(std::strtod(std::string(buf, r.ptr).c_str(), nullptr));
}
std::string float_text(float f) {
    if (std::isnan(f)) return "0.0";
    if (std::isinf(f)) return f > 0 ? "3.402823466e+38" : "-3.402823466e+38";
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, f);
    std::string s(buf, r.ptr);
    if (s.find_first_of(".e") == std::string::npos) s += ".0";
    return s;
}

// ---- nodes ----------------------------------------------------------------------------

std::string Node::setting(std::string_view key, std::string_view fallback) const {
    const Value* v = settings.find(key);
    if (v == nullptr) return std::string(fallback);
    if (v->type() == Type::String) return v->as_string();
    if (v->type() == Type::Bool) return v->as_bool() ? "true" : "false";
    if (v->is_number()) return float_text(static_cast<float>(v->as_double()));
    return std::string(fallback);
}
double Node::setting_number(std::string_view key, double fallback) const {
    const Value* v = settings.find(key);
    if (v == nullptr) return fallback;
    if (v->is_number()) return v->as_double();
    if (v->type() == Type::Bool) return v->as_bool() ? 1 : 0;
    return fallback;
}
bool Node::setting_flag(std::string_view key, bool fallback) const {
    const Value* v = settings.find(key);
    if (v == nullptr) return fallback;
    if (v->type() == Type::Bool) return v->as_bool();
    if (v->is_number()) return v->as_double() != 0;
    return fallback;
}

// ---- graph ----------------------------------------------------------------------------

Node* Graph::find_node(std::string_view id) noexcept JAGE_LIFETIMEBOUND { for (Node& n : nodes) if (n.id == id) return &n; return nullptr; }
const Node* Graph::find_node(std::string_view id) const noexcept JAGE_LIFETIMEBOUND { for (const Node& n : nodes) if (n.id == id) return &n; return nullptr; }
const Property* Graph::find_property(std::string_view k) const noexcept JAGE_LIFETIMEBOUND { for (const Property& p : properties) if (p.id == k || p.reference == k) return &p; return nullptr; }
Property* Graph::find_property(std::string_view k) noexcept JAGE_LIFETIMEBOUND { for (Property& p : properties) if (p.id == k || p.reference == k) return &p; return nullptr; }
const Keyword* Graph::find_keyword(std::string_view k) const noexcept JAGE_LIFETIMEBOUND { for (const Keyword& p : keywords) if (p.id == k || p.reference == k) return &p; return nullptr; }
const Dropdown* Graph::find_dropdown(std::string_view k) const noexcept JAGE_LIFETIMEBOUND { for (const Dropdown& p : dropdowns) if (p.id == k || p.reference == k) return &p; return nullptr; }
const Edge* Graph::input_edge(std::string_view node, int port) const noexcept JAGE_LIFETIMEBOUND { for (const Edge& e : edges) if (e.to_node == node && e.to_port == port) return &e; return nullptr; }
std::string Graph::new_node_id() {
    for (;;) {
        std::string id = "n" + std::to_string(next_id++);
        if (find_node(id) == nullptr) return id;
    }
}

void Graph::canonicalise() {
    std::stable_sort(nodes.begin(), nodes.end(), [](const Node& a, const Node& b) { return a.id < b.id; });
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return std::tie(a.to_node, a.to_port, a.from_node, a.from_port) < std::tie(b.to_node, b.to_port, b.from_node, b.from_port); });
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
}

Value Graph::to_json() const {
    Graph g = *this;
    g.canonicalise();
    Object o;
    o.emplace_back("format", Value("jage-shadergraph"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(g.name));
    o.emplace_back("kind", Value(g.kind == GraphKind::SubGraph ? "subgraph" : "shader"));
    if (!g.path.empty()) o.emplace_back("path", Value(g.path));
    if (g.precision != "single") o.emplace_back("precision", Value(g.precision));
    if (g.kind == GraphKind::Shader) {
        const Target& t = g.target;
        Object to;
        to.emplace_back("material", Value(enum_name(kMaterials, t.material)));
        to.emplace_back("allow_material_override", Value(t.allow_material_override));
        to.emplace_back("surface", Value(enum_name(kSurfaces, t.surface)));
        to.emplace_back("alpha_mode", Value(enum_name(kAlphaModes, t.alpha_mode)));
        to.emplace_back("render_face", Value(enum_name(kRenderFaces, t.render_face)));
        to.emplace_back("alpha_clip", Value(t.alpha_clip));
        to.emplace_back("cast_shadows", Value(t.cast_shadows));
        if (!t.depth_normals) to.emplace_back("depth_normals", Value(false));  // written when off only: the graphs saved before keep their bytes
        to.emplace_back("fog", Value(t.fog));
        to.emplace_back("receive_shadows", Value(t.receive_shadows));
        if (t.shadow_receiver_plane != ShadowReceiverPlane::Geometric) to.emplace_back("shadow_receiver_plane", Value(enum_name(kShadowReceiverPlanes, t.shadow_receiver_plane)));
        to.emplace_back("ztest", Value(enum_name(kZTests, t.ztest)));
        to.emplace_back("zwrite", Value(enum_name(kZWrites, t.zwrite)));
        to.emplace_back("workflow", Value(enum_name(kWorkflows, t.workflow)));
        to.emplace_back("normal_space", Value(enum_name(kNormalSpaces, t.normal_space)));
        to.emplace_back("clear_coat", Value(t.clear_coat));
        to.emplace_back("preserve_specular", Value(t.preserve_specular));
        to.emplace_back("alpha_to_mask", Value(t.alpha_to_mask));
        if (t.stencil_compare != StencilCompare::Disabled) to.emplace_back("stencil_compare", Value(enum_name(kZTests, t.stencil_compare)));
        if (t.stencil_ref != 0) to.emplace_back("stencil_ref", Value(static_cast<int>(t.stencil_ref)));
        if (t.stencil_read_mask != 255) to.emplace_back("stencil_read_mask", Value(static_cast<int>(t.stencil_read_mask)));
        if (t.stencil_write_mask != 255) to.emplace_back("stencil_write_mask", Value(static_cast<int>(t.stencil_write_mask)));
        if (t.stencil_pass != StencilOp::Keep) to.emplace_back("stencil_pass", Value(enum_name(kStencilOps, t.stencil_pass)));
        if (t.stencil_fail != StencilOp::Keep) to.emplace_back("stencil_fail", Value(enum_name(kStencilOps, t.stencil_fail)));
        if (t.stencil_depth_fail != StencilOp::Keep) to.emplace_back("stencil_depth_fail", Value(enum_name(kStencilOps, t.stencil_depth_fail)));
        if (t.gi_albedo != 0.5f) to.emplace_back("gi_albedo", float_value(t.gi_albedo));
        if (t.fog_max != 1.0f) to.emplace_back("fog_max", float_value(t.fog_max));
        if (t.subsurface != SubsurfaceMode::None) to.emplace_back("subsurface", Value(enum_name(kSubsurfaces, t.subsurface)));
        if (t.translucency_distance != 0.0f) to.emplace_back("translucency_distance", float_value(t.translucency_distance));
        o.emplace_back("target", Value(std::move(to)));
    }
    Array props;
    for (const Property& p : g.properties) {
        Object po;
        po.emplace_back("id", Value(p.id));
        po.emplace_back("name", Value(p.name));
        po.emplace_back("reference", Value(p.reference));
        po.emplace_back("type", Value(property_type_name(p.type)));
        const std::uint32_t n = std::max(1u, channel_count(property_value_type(p.type)));
        if (n > 0 && p.type != PropertyType::Texture2D && p.type != PropertyType::Texture2DArray && p.type != PropertyType::Texture3D && p.type != PropertyType::Cubemap && p.type != PropertyType::SamplerState && p.type != PropertyType::Gradient && p.type != PropertyType::VirtualTexture) {
            Array a;
            for (std::uint32_t i = 0; i < n; ++i) a.push_back(float_value(p.value[i]));
            po.emplace_back("value", Value(std::move(a)));
        }
        if (p.type == PropertyType::Float) {
            po.emplace_back("float_mode", Value(enum_name(kFloatModes, p.float_mode)));
            if (p.float_mode == FloatMode::Slider) { po.emplace_back("min", float_value(p.range_min)); po.emplace_back("max", float_value(p.range_max)); }
        }
        if (p.type == PropertyType::Color) po.emplace_back("hdr", Value(p.hdr));
        if (p.type == PropertyType::Texture2D || p.type == PropertyType::Texture2DArray || p.type == PropertyType::Texture3D || p.type == PropertyType::Cubemap) {
            po.emplace_back("texture", Value(p.texture));
            po.emplace_back("default", Value(texture_default_name(p.texture_default)));
            po.emplace_back("use_tiling_offset", Value(p.use_tiling_offset));
        }
        if (p.type == PropertyType::SamplerState) { po.emplace_back("filter", Value(enum_name(kFilters, p.filter))); po.emplace_back("wrap", Value(enum_name(kWraps, p.wrap))); }
        if (p.type == PropertyType::Gradient) po.emplace_back("gradient", p.gradient);
        po.emplace_back("exposed", Value(p.exposed));
        po.emplace_back("declaration", Value(enum_name(kDeclarations, p.declaration)));
        if (p.array_length > 0) po.emplace_back("array_length", Value(static_cast<std::int64_t>(p.array_length)));
        if (!p.category.empty()) po.emplace_back("category", Value(p.category));
        if (p.custom_binding) { po.emplace_back("custom_binding", Value(true)); po.emplace_back("custom_binding_label", Value(p.custom_binding_label)); }
        props.emplace_back(std::move(po));
    }
    o.emplace_back("properties", Value(std::move(props)));
    Array kws;
    for (const Keyword& k : g.keywords) {
        Object ko;
        ko.emplace_back("id", Value(k.id));
        ko.emplace_back("name", Value(k.name));
        ko.emplace_back("reference", Value(k.reference));
        ko.emplace_back("kind", Value(enum_name(kKeywordKinds, k.kind)));
        ko.emplace_back("definition", Value(enum_name(kKeywordDefinitions, k.definition)));
        ko.emplace_back("scope", Value(enum_name(kKeywordScopes, k.scope)));
        if (k.kind == KeywordKind::Enum) {
            Array es;
            for (const KeywordEntry& e : k.entries) { Object eo; eo.emplace_back("id", Value(e.id)); eo.emplace_back("name", Value(e.name)); eo.emplace_back("reference", Value(e.reference)); es.emplace_back(std::move(eo)); }
            ko.emplace_back("entries", Value(std::move(es)));
        }
        ko.emplace_back("value", Value(k.value));
        ko.emplace_back("exposed", Value(k.exposed));
        kws.emplace_back(std::move(ko));
    }
    o.emplace_back("keywords", Value(std::move(kws)));
    Array dds;
    for (const Dropdown& d : g.dropdowns) {
        Object dobj;
        dobj.emplace_back("id", Value(d.id));
        dobj.emplace_back("name", Value(d.name));
        dobj.emplace_back("reference", Value(d.reference));
        Array es;
        for (const KeywordEntry& e : d.entries) { Object eo; eo.emplace_back("id", Value(e.id)); eo.emplace_back("name", Value(e.name)); es.emplace_back(std::move(eo)); }
        dobj.emplace_back("entries", Value(std::move(es)));
        dobj.emplace_back("value", Value(d.value));
        dds.emplace_back(std::move(dobj));
    }
    o.emplace_back("dropdowns", Value(std::move(dds)));
    auto ids = [](const std::vector<std::string>& v) { Array a; for (const std::string& s : v) a.emplace_back(s); return Value(std::move(a)); };
    o.emplace_back("vertex_blocks", ids(g.vertex_blocks));
    o.emplace_back("fragment_blocks", ids(g.fragment_blocks));
    Array node_list;
    for (const Node& n : g.nodes) {
        Object no;
        no.emplace_back("id", Value(n.id));
        no.emplace_back("kind", Value(n.kind));
        Array pos;
        pos.push_back(float_value(n.x));
        pos.push_back(float_value(n.y));
        no.emplace_back("position", Value(std::move(pos)));
        if (!n.group.empty()) no.emplace_back("group", Value(n.group));
        if (n.settings.type() == Type::Object && !n.settings.as_object().empty()) no.emplace_back("settings", n.settings);
        if (!n.inputs.empty()) {
            Object in;
            for (const auto& [port, pv] : n.inputs) in.emplace_back(std::to_string(port), port_value_json(pv));
            no.emplace_back("inputs", Value(std::move(in)));
        }
        node_list.emplace_back(std::move(no));
    }
    o.emplace_back("nodes", Value(std::move(node_list)));
    Array edge_list;
    for (const Edge& e : g.edges) {
        Object eo;
        Array from, to;
        from.emplace_back(e.from_node); from.emplace_back(e.from_port);
        to.emplace_back(e.to_node); to.emplace_back(e.to_port);
        eo.emplace_back("from", Value(std::move(from)));
        eo.emplace_back("to", Value(std::move(to)));
        edge_list.emplace_back(std::move(eo));
    }
    o.emplace_back("edges", Value(std::move(edge_list)));
    o.emplace_back("next_id", Value(static_cast<std::int64_t>(g.next_id)));
    return Value(std::move(o));
}

std::string Graph::write() const { return core::json::write(to_json()); }

bool Graph::from_json(const Value& v, std::string& error) {
    *this = Graph{};
    if (v.type() != Type::Object || str(v, "format") != "jage-shadergraph") { error = "not a jage-shadergraph document"; return false; }
    if (core::newer_format(v, "jage-shadergraph", error)) return false;
    if (num(v, "version", 0) != 1) { error = "unsupported jage-shadergraph version"; return false; }
    name = str(v, "name");
    path = str(v, "path");
    precision = str(v, "precision").empty() ? std::string("single") : str(v, "precision");
    if (precision != "single" && precision != "switchable" && precision != "half") { error = "precision is single, switchable or half"; return false; }
    const std::string k = str(v, "kind", "shader");
    if (k == "subgraph") kind = GraphKind::SubGraph; else if (k == "shader") kind = GraphKind::Shader; else { error = "kind: shader or subgraph"; return false; }
    if (const Value* t = v.find("target"); t != nullptr && t->type() == Type::Object) {
        Target& tg = target;
        if (!read_enum(*t, "material", kMaterials, tg.material, error) || !read_enum(*t, "surface", kSurfaces, tg.surface, error) || !read_enum(*t, "alpha_mode", kAlphaModes, tg.alpha_mode, error) ||
            !read_enum(*t, "render_face", kRenderFaces, tg.render_face, error) || !read_enum(*t, "ztest", kZTests, tg.ztest, error) || !read_enum(*t, "zwrite", kZWrites, tg.zwrite, error) ||
            !read_enum(*t, "workflow", kWorkflows, tg.workflow, error) || !read_enum(*t, "normal_space", kNormalSpaces, tg.normal_space, error)) { error = "target " + error; return false; }
        tg.allow_material_override = flag(*t, "allow_material_override", false);
        tg.alpha_clip = flag(*t, "alpha_clip", false);
        tg.cast_shadows = flag(*t, "cast_shadows", true);
        tg.depth_normals = flag(*t, "depth_normals", true);
        tg.fog = flag(*t, "fog", false);
        tg.receive_shadows = flag(*t, "receive_shadows", true);
        if (!read_enum(*t, "shadow_receiver_plane", kShadowReceiverPlanes, tg.shadow_receiver_plane, error)) { error = "target " + error; return false; }
        tg.clear_coat = flag(*t, "clear_coat", false);
        tg.preserve_specular = flag(*t, "preserve_specular", true);
        tg.alpha_to_mask = flag(*t, "alpha_to_mask", false);
        if (!read_enum(*t, "subsurface", kSubsurfaces, tg.subsurface, error)) { error = "target " + error; return false; }
        if (!read_enum(*t, "stencil_compare", kZTests, tg.stencil_compare, error) || !read_enum(*t, "stencil_pass", kStencilOps, tg.stencil_pass, error) ||
            !read_enum(*t, "stencil_fail", kStencilOps, tg.stencil_fail, error) || !read_enum(*t, "stencil_depth_fail", kStencilOps, tg.stencil_depth_fail, error)) { error = "target " + error; return false; }
        tg.stencil_ref = static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(num(*t, "stencil_ref", 0)), 0, 255));
        tg.stencil_read_mask = static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(num(*t, "stencil_read_mask", 255)), 0, 255));
        tg.stencil_write_mask = static_cast<std::uint8_t>(std::clamp(core::saturate_cast<int>(num(*t, "stencil_write_mask", 255)), 0, 255));
        if (const Value* v0 = t->find("gi_albedo"); v0 != nullptr) {
            if (!v0->is_number() || !std::isfinite(v0->as_double()) || v0->as_double() < 0 || v0->as_double() > 1) {
                error = "target gi_albedo: a number in 0..1";
                return false;
            }
            tg.gi_albedo = v0->as_double() == 0 ? 0.0f : static_cast<float>(v0->as_double());
        }
        if (const Value* td = t->find("translucency_distance"); td != nullptr) {
            if (!td->is_number() || !(td->as_double() >= 0.0 && td->as_double() <= 1e6)) { error = "target translucency_distance: metres, 0 (everywhere) to 1000000"; return false; }
            tg.translucency_distance = td->as_double() == 0.0 ? 0.0f : static_cast<float>(td->as_double());
        }
        if (const Value* fm = t->find("fog_max"); fm != nullptr) {
            if (!fm->is_number() || !std::isfinite(fm->as_double()) || fm->as_double() < 0.0 || fm->as_double() > 1.0) {
                error = "target fog_max: a number in 0..1";
                return false;
            }
            const float fmv = static_cast<float>(fm->as_double());
            tg.fog_max = (fmv == 0.0f) ? 0.0f : fmv;
        }
    }
    std::set<std::string> property_ids;
    if (const Value* ps = v.find("properties"); ps != nullptr && ps->type() == Type::Array) {
        for (const Value& pv : ps->as_array()) {
            Property p;
            p.id = str(pv, "id");
            p.name = str(pv, "name");
            p.reference = str(pv, "reference");
            if (p.id.empty() || p.reference.empty()) { error = "property without id or reference"; return false; }
            if (p.reference == "gi_albedo") { error = "property reference 'gi_albedo' is reserved"; return false; }
            if (p.reference == "fog_max") { error = "property reference 'fog_max' is reserved"; return false; }
            if (!property_ids.insert(p.id).second) { error = "duplicate property id " + p.id; return false; }
            if (!read_enum(pv, "type", kPropertyTypes, p.type, error) || !read_enum(pv, "float_mode", kFloatModes, p.float_mode, error) || !read_enum(pv, "default", kTextureDefaults, p.texture_default, error) ||
                !read_enum(pv, "declaration", kDeclarations, p.declaration, error) || !read_enum(pv, "filter", kFilters, p.filter, error) || !read_enum(pv, "wrap", kWraps, p.wrap, error)) { error = "property " + p.reference + " " + error; return false; }
            if (!read_floats(pv.find("value"), p.value.data(), 16)) { error = "property " + p.reference + ": value"; return false; }
            p.range_min = static_cast<float>(num(pv, "min", 0));
            p.range_max = static_cast<float>(num(pv, "max", 1));
            p.hdr = flag(pv, "hdr", false);
            p.texture = str(pv, "texture");
            p.use_tiling_offset = flag(pv, "use_tiling_offset", false);
            p.exposed = flag(pv, "exposed", true);
            p.category = str(pv, "category");
            p.custom_binding = flag(pv, "custom_binding", false);
            p.custom_binding_label = str(pv, "custom_binding_label");
            const double length = num(pv, "array_length", 0);
            if (length < 0 || length > 1024 || (length > 0 && (p.type != PropertyType::Vector4 || p.declaration != Declaration::Global))) { error = "property " + p.reference + ": array_length needs a Global Vector4 of 1 to 1024 values"; return false; }
            p.array_length = static_cast<std::uint32_t>(length);
            if (const Value* gr = pv.find("gradient")) p.gradient = *gr;
            properties.push_back(std::move(p));
        }
    }
    if (const Value* ks = v.find("keywords"); ks != nullptr && ks->type() == Type::Array) {
        for (const Value& kv : ks->as_array()) {
            Keyword kw;
            kw.id = str(kv, "id");
            kw.name = str(kv, "name");
            kw.reference = str(kv, "reference");
            if (kw.reference.empty()) { error = "keyword without reference"; return false; }
            if (kw.reference == "gi_albedo") { error = "keyword reference 'gi_albedo' is reserved"; return false; }
            if (kw.reference == "fog_max") { error = "keyword reference 'fog_max' is reserved"; return false; }
            if (!read_enum(kv, "kind", kKeywordKinds, kw.kind, error) || !read_enum(kv, "definition", kKeywordDefinitions, kw.definition, error) || !read_enum(kv, "scope", kKeywordScopes, kw.scope, error)) { error = "keyword " + kw.reference + " " + error; return false; }
            if (const Value* es = kv.find("entries"); es != nullptr && es->type() == Type::Array)
                for (const Value& e : es->as_array()) kw.entries.push_back(KeywordEntry{core::saturate_cast<int>(num(e, "id", 0)), str(e, "name"), str(e, "reference")});
            kw.value = core::saturate_cast<int>(num(kv, "value", 0));
            kw.exposed = flag(kv, "exposed", true);
            keywords.push_back(std::move(kw));
        }
    }
    if (const Value* ds = v.find("dropdowns"); ds != nullptr && ds->type() == Type::Array) {
        for (const Value& dv : ds->as_array()) {
            Dropdown d;
            d.id = str(dv, "id"); d.name = str(dv, "name"); d.reference = str(dv, "reference");
            if (const Value* es = dv.find("entries"); es != nullptr && es->type() == Type::Array) for (const Value& e : es->as_array()) d.entries.push_back(KeywordEntry{core::saturate_cast<int>(num(e, "id", 0)), str(e, "name"), str(e, "reference")});
            d.value = core::saturate_cast<int>(num(dv, "value", 0));
            dropdowns.push_back(std::move(d));
        }
    }
    std::set<std::string> node_ids;
    if (const Value* ns = v.find("nodes"); ns != nullptr && ns->type() == Type::Array) {
        for (const Value& nv : ns->as_array()) {
            Node n;
            n.id = str(nv, "id");
            n.kind = str(nv, "kind");
            if (n.id.empty() || n.kind.empty()) { error = "node without id or kind"; return false; }
            if (!node_ids.insert(n.id).second) { error = "duplicate node id " + n.id; return false; }
            if (const Value* pos = nv.find("position"); pos != nullptr && pos->type() == Type::Array && pos->as_array().size() == 2) { n.x = static_cast<float>(pos->as_array()[0].as_double()); n.y = static_cast<float>(pos->as_array()[1].as_double()); }
            n.group = str(nv, "group");
            if (const Value* s = nv.find("settings"); s != nullptr && s->type() == Type::Object) n.settings = *s;
            if (const Value* in = nv.find("inputs"); in != nullptr && in->type() == Type::Object) {
                for (const auto& [key, pv] : in->as_object()) {
                    PortValue p;
                    if (!port_value_from(pv, p, error)) { error = "node " + n.id + " port " + key + ": " + error; return false; }
                    n.inputs[std::atoi(key.c_str())] = std::move(p);
                }
            }
            if (n.kind == "Property" && property_ids.count(n.setting("property")) == 0) { error = "node " + n.id + ": unknown property " + n.setting("property"); return false; }
            nodes.push_back(std::move(n));
        }
    }
    if (const Value* es = v.find("edges"); es != nullptr && es->type() == Type::Array) {
        for (const Value& ev : es->as_array()) {
            const Value* f = ev.find("from");
            const Value* t = ev.find("to");
            if (f == nullptr || t == nullptr || f->type() != Type::Array || t->type() != Type::Array || f->as_array().size() != 2 || t->as_array().size() != 2) { error = "edge: from and to are [node, port]"; return false; }
            Edge e{f->as_array()[0].as_string(), static_cast<int>(f->as_array()[1].as_int()), t->as_array()[0].as_string(), static_cast<int>(t->as_array()[1].as_int())};
            if (node_ids.count(e.from_node) == 0 || node_ids.count(e.to_node) == 0) { error = "edge names a missing node " + (node_ids.count(e.from_node) == 0 ? e.from_node : e.to_node); return false; }
            edges.push_back(std::move(e));
        }
    }
    auto read_blocks = [&](std::string_view key, std::vector<std::string>& out) {
        if (const Value* b = v.find(key); b != nullptr && b->type() == Type::Array)
            for (const Value& id : b->as_array()) {
                if (node_ids.count(id.as_string()) == 0) { error = std::string(key) + " names a missing node " + id.as_string(); return false; }
                out.push_back(id.as_string());
            }
        return true;
    };
    if (!read_blocks("vertex_blocks", vertex_blocks) || !read_blocks("fragment_blocks", fragment_blocks)) return false;
    next_id = std::clamp<std::uint64_t>(core::saturate_cast<std::uint64_t>(num(v, "next_id", 1)), 1, std::uint64_t{1} << 53);
    if (const Value* t = v.find("target"); t && kind == GraphKind::Shader && target.material == TargetMaterial::Unlit && !t->find("fog")) {
        const std::string label = path.empty() ? name : path + "/" + name;
        static std::mutex mutex;
        static std::set<std::string> warned;
        bool first;
        {
            const std::lock_guard lock(mutex);
            first = warned.insert(label).second;
        }
        if (first) core::emit(core::Severity::Warning, "shadergraph", label + " has no target.fog and keeps fog off. To follow scene fog, set \"fog\": true in target.");
    }
    return true;
}

bool load_graph(std::string_view path, Graph& out, std::string& error) {
    std::string text;
    if (!platform::read_utf8_text(path, text, error)) return false;
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = std::string(path) + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    return out.from_json(v, error);
}

std::uint64_t held_bytes(const Graph& g) {
    using core::held_bytes;
    std::uint64_t bytes = held_bytes(g.name) + held_bytes(g.path) + held_bytes(g.properties) + held_bytes(g.keywords) + held_bytes(g.dropdowns) + held_bytes(g.nodes) + held_bytes(g.edges) + held_bytes(g.vertex_blocks) + held_bytes(g.fragment_blocks);
    for (const Property& p : g.properties) bytes += held_bytes(p.id) + held_bytes(p.name) + held_bytes(p.reference) + held_bytes(p.texture) + held_bytes(p.category) + held_bytes(p.custom_binding_label) + p.gradient.held_bytes();
    const auto entries = [](const std::vector<KeywordEntry>& list) {
        std::uint64_t n = held_bytes(list);
        for (const KeywordEntry& e : list) n += held_bytes(e.name) + held_bytes(e.reference);
        return n;
    };
    for (const Keyword& k : g.keywords) bytes += held_bytes(k.id) + held_bytes(k.name) + held_bytes(k.reference) + entries(k.entries);
    for (const Dropdown& d : g.dropdowns) bytes += held_bytes(d.id) + held_bytes(d.name) + held_bytes(d.reference) + entries(d.entries);
    for (const Node& n : g.nodes) {
        bytes += held_bytes(n.id) + held_bytes(n.kind) + held_bytes(n.group) + n.settings.held_bytes() + n.inputs.size() * (sizeof(std::pair<const int, PortValue>) + 32);  // a map node's links
        for (const auto& [port, value] : n.inputs) bytes += held_bytes(value.texture);
    }
    for (const Edge& e : g.edges) bytes += held_bytes(e.from_node) + held_bytes(e.to_node);
    for (const std::string& b : g.vertex_blocks) bytes += held_bytes(b);
    for (const std::string& b : g.fragment_blocks) bytes += held_bytes(b);
    return bytes;
}

bool save_graph(std::string_view path, const Graph& g, std::string& error) {
    if (!platform::write_text(path, g.write())) { error = "cannot write " + std::string(path); return false; }
    return true;
}

}  // namespace jage::shadergraph
