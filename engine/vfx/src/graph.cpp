// The VFX graph document: the model, its canonical JSON, the structural checks and the flow rules (manual 49).
#include "jage/vfx/graph.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <set>
#include <tuple>

#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/vfx/graph_library.hpp"

static_assert(jage::core::format_version("jage-vfxgraph") == jage::vfx::graph::kVersion, "core/file_format.hpp names the version this file reads and writes");

namespace jage::vfx::graph {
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
    for (std::size_t i = 0; i < N; ++i)
        if (names[i] == s) { out = static_cast<E>(i); return true; }
    return false;
}

constexpr std::array<std::string_view, 28> kPortTypes = {"float", "int", "uint", "bool", "vector2", "vector3", "vector4", "color", "position", "direction", "vector", "matrix4",
    "curve", "gradient", "texture2d", "texture3d", "cubemap", "mesh", "point_cache", "sphere", "box", "oriented_box", "cone", "torus", "line", "plane", "circle", "dynamic"};
constexpr std::array<std::string_view, 4> kSpaces = {"none", "local", "world", "view"};
constexpr std::array<std::string_view, 15> kPropertyTypes = {"float", "int", "uint", "bool", "vector2", "vector3", "vector4", "color", "texture2d", "texture3d", "cubemap", "mesh", "curve", "gradient", "point_cache"};
constexpr std::array<std::string_view, 7> kAttributeTypes = {"float", "int", "uint", "bool", "vector2", "vector3", "vector4"};
constexpr std::array<std::string_view, 3> kGraphKinds = {"effect", "operator", "block"};
constexpr std::array<std::string_view, 4> kIssueKinds = {"error", "unsupported", "no_cpu_form", "warning"};

Value number_value(double v) {
    const double c = canonical_number(v);
    if (c == std::floor(c) && std::fabs(c) <= 9007199254740992.0) return Value(static_cast<std::int64_t>(c));
    return Value(c);
}
Value number_value(float v) { return number_value(static_cast<double>(v)); }
bool finite_number(const Value& v, double& out) {
    if (!v.is_number()) return false;
    out = v.as_double();
    return std::isfinite(out);
}
bool read_number_list(const Value& v, std::vector<double>& out, std::size_t max) {
    if (v.type() != Type::Array || v.as_array().size() > max) return false;
    for (const Value& e : v.as_array()) {
        double d = 0;
        if (!finite_number(e, d)) return false;
        out.push_back(canonical_number(d));
    }
    return true;
}
std::string str(const Value& o, std::string_view key) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
}
// a string member: absent gives the fallback, another type is an error
bool read_string(const Value& o, std::string_view key, std::string& out, std::string& error) {
    const Value* v = o.find(key);
    if (v == nullptr) return true;
    if (v->type() != Type::String) { error = std::string(key) + ": a string expected"; return false; }
    out = v->as_string();
    return true;
}
bool read_bool(const Value& o, std::string_view key, bool& out, std::string& error) {
    const Value* v = o.find(key);
    if (v == nullptr) return true;
    if (v->type() != Type::Bool) { error = std::string(key) + ": true or false expected"; return false; }
    out = v->as_bool();
    return true;
}
const Array* array_member(const Value& o, std::string_view key, std::string& error, bool& ok) {
    ok = true;
    const Value* v = o.find(key);
    if (v == nullptr) return nullptr;
    if (v->type() != Type::Array) { error = std::string(key) + ": an array expected"; ok = false; return nullptr; }
    return &v->as_array();
}
// a key the version does not know is refused: an addition is a version step
bool only_keys(const Value& o, std::initializer_list<std::string_view> allowed, const std::string& what, std::string& error) {
    if (o.type() != Type::Object) { error = what + ": an object expected"; return false; }
    std::set<std::string_view> seen;
    for (const auto& [k, v] : o.as_object()) {
        if (std::find(allowed.begin(), allowed.end(), k) == allowed.end()) { error = what + ": unknown key '" + k + "'"; return false; }
        if (!seen.insert(k).second) { error = what + ": key '" + k + "' twice"; return false; }
    }
    return true;
}
bool id_valid(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    for (const char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}
bool identifier_valid(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64 || (name[0] >= '0' && name[0] <= '9')) return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}
// a port reference [node, key] or [node, key, field]
bool read_ref(const Value& v, PortRef& out) {
    if (v.type() != Type::Array || (v.as_array().size() != 2 && v.as_array().size() != 3)) return false;
    const Array& a = v.as_array();
    if (a[0].type() != Type::String || a[1].type() != Type::String || !port_key_valid(a[1].as_string())) return false;
    out.node = a[0].as_string();
    out.port = a[1].as_string();
    out.field = -1;
    if (a.size() == 3) {
        if (a[2].type() != Type::Int || a[2].as_int() < 0 || a[2].as_int() >= 64) return false;
        out.field = static_cast<int>(a[2].as_int());
    }
    return true;
}
Value ref_json(const PortRef& r) {
    Array a;
    a.emplace_back(r.node);
    a.emplace_back(r.port);
    if (r.field >= 0) a.emplace_back(static_cast<std::int64_t>(r.field));
    return Value(std::move(a));
}
bool read_slot(const Value& v, std::string& node, int& slot) {
    if (v.type() != Type::Array || v.as_array().size() != 2) return false;
    const Array& a = v.as_array();
    if (a[0].type() != Type::String || a[1].type() != Type::Int || a[1].as_int() < 0 || a[1].as_int() >= 16) return false;
    node = a[0].as_string();
    slot = static_cast<int>(a[1].as_int());
    return true;
}
Value slot_json(const std::string& node, int slot) {
    Array a;
    a.emplace_back(node);
    a.emplace_back(static_cast<std::int64_t>(slot));
    return Value(std::move(a));
}
}  // namespace

// ---- names ----------------------------------------------------------------------------

std::string_view port_type_name(PortType t) noexcept { return enum_name(kPortTypes, t); }
bool port_type_from_name(std::string_view n, PortType& out) noexcept { return enum_from(kPortTypes, n, out); }
std::string_view space_name(Space s) noexcept { return enum_name(kSpaces, s); }
bool space_from_name(std::string_view n, Space& out) noexcept { return enum_from(kSpaces, n, out); }
std::string_view property_type_name(PropertyType t) noexcept { return enum_name(kPropertyTypes, t); }
bool property_type_from_name(std::string_view n, PropertyType& out) noexcept { return enum_from(kPropertyTypes, n, out); }
std::string_view attribute_type_name(AttributeType t) noexcept { return enum_name(kAttributeTypes, t); }
bool attribute_type_from_name(std::string_view n, AttributeType& out) noexcept { return enum_from(kAttributeTypes, n, out); }
std::string_view issue_kind_name(IssueKind k) noexcept { return enum_name(kIssueKinds, k); }

PortType property_port_type(PropertyType t) noexcept {
    switch (t) {
        case PropertyType::Float: return PortType::Float;
        case PropertyType::Int: return PortType::Int;
        case PropertyType::Uint: return PortType::Uint;
        case PropertyType::Bool: return PortType::Bool;
        case PropertyType::Vector2: return PortType::Vector2;
        case PropertyType::Vector3: return PortType::Vector3;
        case PropertyType::Vector4: return PortType::Vector4;
        case PropertyType::Color: return PortType::Color;
        case PropertyType::Texture2D: return PortType::Texture2D;
        case PropertyType::Texture3D: return PortType::Texture3D;
        case PropertyType::Cubemap: return PortType::Cubemap;
        case PropertyType::Mesh: return PortType::Mesh;
        case PropertyType::Curve: return PortType::Curve;
        case PropertyType::Gradient: return PortType::Gradient;
        case PropertyType::PointCache: return PortType::PointCache;
    }
    return PortType::Float;
}
PortType attribute_port_type(AttributeType t) noexcept {
    switch (t) {
        case AttributeType::Float: return PortType::Float;
        case AttributeType::Int: return PortType::Int;
        case AttributeType::Uint: return PortType::Uint;
        case AttributeType::Bool: return PortType::Bool;
        case AttributeType::Vector2: return PortType::Vector2;
        case AttributeType::Vector3: return PortType::Vector3;
        case AttributeType::Vector4: return PortType::Vector4;
    }
    return PortType::Float;
}

std::vector<ShapeField> port_fields(PortType t) {
    using P = PortType;
    switch (t) {
        case P::Vector2: return {{"x", P::Float}, {"y", P::Float}};
        case P::Vector3: case P::Position: case P::Direction: case P::Vector: return {{"x", P::Float}, {"y", P::Float}, {"z", P::Float}};
        case P::Vector4: return {{"x", P::Float}, {"y", P::Float}, {"z", P::Float}, {"w", P::Float}};
        case P::Color: return {{"r", P::Float}, {"g", P::Float}, {"b", P::Float}, {"a", P::Float}};
        case P::Sphere: return {{"center", P::Position}, {"radius", P::Float}};
        case P::Box: return {{"center", P::Position}, {"size", P::Vector3}};
        case P::OrientedBox: return {{"center", P::Position}, {"angles", P::Vector3}, {"size", P::Vector3}};
        case P::Cone: return {{"center", P::Position}, {"angles", P::Vector3}, {"base_radius", P::Float}, {"top_radius", P::Float}, {"height", P::Float}};
        case P::Torus: return {{"center", P::Position}, {"angles", P::Vector3}, {"major_radius", P::Float}, {"minor_radius", P::Float}};
        case P::Line: return {{"start", P::Position}, {"end", P::Position}};
        case P::Plane: return {{"position", P::Position}, {"normal", P::Direction}};
        case P::Circle: return {{"center", P::Position}, {"angles", P::Vector3}, {"radius", P::Float}};
        default: return {};
    }
}

std::uint32_t component_count(PortType t) noexcept {
    using P = PortType;
    switch (t) {
        case P::Float: case P::Int: case P::Uint: case P::Bool: return 1;
        case P::Vector2: return 2;
        case P::Vector3: case P::Position: case P::Direction: case P::Vector: return 3;
        case P::Vector4: case P::Color: return 4;
        case P::Matrix4: return 16;
        case P::Sphere: case P::Box: case P::OrientedBox: case P::Cone: case P::Torus: case P::Line: case P::Plane: case P::Circle: {
            std::uint32_t n = 0;
            for (const ShapeField& f : port_fields(t)) n += component_count(f.type);
            return n;
        }
        default: return 0;
    }
}
bool is_numeric(PortType t) noexcept { return t <= PortType::Matrix4; }
bool is_spaced(PortType t) noexcept { return t == PortType::Position || t == PortType::Direction || t == PortType::Vector; }
bool is_shape(PortType t) noexcept { return t >= PortType::Sphere && t <= PortType::Circle; }
bool is_asset(PortType t) noexcept { return t >= PortType::Texture2D && t <= PortType::PointCache; }

bool convertible(PortType from, PortType to) noexcept {
    if (from == to) return true;
    const bool from_num = is_numeric(from) && from != PortType::Matrix4;
    const bool to_num = is_numeric(to) && to != PortType::Matrix4;
    if (from == PortType::Dynamic) return to_num || to == PortType::Matrix4 || to == PortType::Dynamic;
    if (to == PortType::Dynamic) return from_num || from == PortType::Matrix4;
    return from_num && to_num;
}

// ---- canonical values -----------------------------------------------------------------

double canonical_number(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    if (v == std::floor(v) && std::fabs(v) <= 9007199254740992.0) return v == 0.0 ? 0.0 : v;
    constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
    const float f = static_cast<float>(std::clamp(v, -kMax, kMax));
    if (f == std::floor(f)) return static_cast<double>(f) == 0.0 ? 0.0 : static_cast<double>(f);
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof buf, f);
    double out = 0;
    if (!core::json::read_number(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)), out)) return static_cast<double>(f);
    return out;
}

bool canonical_json(const Value& in, Value& out) {
    switch (in.type()) {
        case Type::Int: out = in; return true;
        case Type::Double: {
            if (!std::isfinite(in.as_double())) return false;
            out = number_value(in.as_double());
            return true;
        }
        case Type::Array: {
            Array a;
            a.reserve(in.as_array().size());
            for (const Value& e : in.as_array()) {
                Value c;
                if (!canonical_json(e, c)) return false;
                a.push_back(std::move(c));
            }
            out = Value(std::move(a));
            return true;
        }
        case Type::Object: {
            Object o;
            for (const auto& [k, e] : in.as_object()) {
                Value c;
                if (!canonical_json(e, c)) return false;
                o.emplace_back(k, std::move(c));
            }
            std::stable_sort(o.begin(), o.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (std::size_t i = 1; i < o.size(); ++i)
                if (o[i].first == o[i - 1].first) return false;
            out = Value(std::move(o));
            return true;
        }
        default: out = in; return true;
    }
}

bool port_key_valid(std::string_view key) noexcept {
    if (key.empty() || key.size() > 64) return false;
    return std::all_of(key.begin(), key.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'; });
}

bool asset_reference_valid(std::string_view ref) noexcept {
    if (ref.empty() || ref.size() > 512) return false;
    if (ref.size() == 16 && std::all_of(ref.begin(), ref.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return true;
    if (ref.front() == '/' || ref.find('\\') != std::string_view::npos || ref.find(':') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (start <= ref.size()) {
        const std::size_t end = std::min(ref.find('/', start), ref.size());
        const std::string_view part = ref.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

Value port_value_json(const PortValue& p) {
    Object o;
    switch (p.form) {
        case ValueForm::Numbers: {
            Array a;
            for (const double d : p.numbers) a.push_back(number_value(d));
            o.emplace_back("value", Value(std::move(a)));
            if (p.space != Space::None) o.emplace_back("space", Value(space_name(p.space)));
            break;
        }
        case ValueForm::Curve: {
            Array keys;
            for (const CurveKey& k : p.curve) {
                Array key;
                key.push_back(number_value(k.time));
                key.push_back(number_value(k.value));
                key.push_back(number_value(k.in_tangent));
                key.push_back(number_value(k.out_tangent));
                keys.emplace_back(std::move(key));
            }
            o.emplace_back("curve", Value(std::move(keys)));
            break;
        }
        case ValueForm::Gradient: {
            Object go;
            Array colors, alphas;
            for (const ColorKey& k : p.gradient.colors) {
                Array key;
                key.push_back(number_value(k.time));
                key.push_back(number_value(k.color.r));
                key.push_back(number_value(k.color.g));
                key.push_back(number_value(k.color.b));
                colors.emplace_back(std::move(key));
            }
            for (const ParticleAlphaKey& k : p.gradient.alphas) {
                Array key;
                key.push_back(number_value(k.time));
                key.push_back(number_value(k.alpha));
                alphas.emplace_back(std::move(key));
            }
            go.emplace_back("alphas", Value(std::move(alphas)));
            go.emplace_back("colors", Value(std::move(colors)));
            if (p.gradient.stepped) go.emplace_back("stepped", Value(true));
            o.emplace_back("gradient", Value(std::move(go)));
            break;
        }
        case ValueForm::Asset: o.emplace_back("asset", Value(p.asset)); break;
    }
    return Value(std::move(o));
}

bool port_value_from_json(const Value& v, PortValue& p, std::string& error) {
    p = PortValue{};
    if (v.type() != Type::Object) { error = "a value is an object with value, curve, gradient or asset"; return false; }
    if (!only_keys(v, {"value", "space", "curve", "gradient", "asset"}, "value", error)) return false;
    int forms = 0;
    if (const Value* n = v.find("value")) {
        ++forms;
        p.form = ValueForm::Numbers;
        if (!read_number_list(*n, p.numbers, kMaxNumbers)) { error = "value: at most 16 finite numbers"; return false; }
        if (const Value* s = v.find("space"); s != nullptr && (s->type() != Type::String || !space_from_name(s->as_string(), p.space))) { error = "space: none, local, world or view"; return false; }
    }
    if (const Value* c = v.find("curve")) {
        ++forms;
        p.form = ValueForm::Curve;
        if (c->type() != Type::Array || c->as_array().empty() || c->as_array().size() > kMaxCurveKeys) { error = "curve: 1 to 64 keys"; return false; }
        for (const Value& kv : c->as_array()) {
            std::vector<double> k;
            if (!read_number_list(kv, k, 4) || k.size() != 4) { error = "curve key: [time, value, in tangent, out tangent]"; return false; }
            if (!p.curve.empty() && k[0] < static_cast<double>(p.curve.back().time)) { error = "curve keys: times ascending"; return false; }
            p.curve.push_back(CurveKey{static_cast<float>(k[0]), static_cast<float>(k[1]), static_cast<float>(k[2]), static_cast<float>(k[3])});
        }
    }
    if (const Value* gr = v.find("gradient")) {
        ++forms;
        p.form = ValueForm::Gradient;
        if (!only_keys(*gr, {"colors", "alphas", "stepped"}, "gradient", error)) return false;
        bool ok = true;
        const Array* colors = array_member(*gr, "colors", error, ok);
        if (!ok) return false;
        const Array* alphas = array_member(*gr, "alphas", error, ok);
        if (!ok) return false;
        if (colors == nullptr || alphas == nullptr || colors->empty() || alphas->empty() || colors->size() > kGradientKeys || alphas->size() > kGradientKeys) { error = "gradient: 1 to 8 colour and 1 to 8 alpha keys"; return false; }
        float last = 0;
        if (colors != nullptr)
            for (const Value& kv : *colors) {
                std::vector<double> k;
                if (!read_number_list(kv, k, 4) || k.size() != 4 || k[0] < static_cast<double>(last) || k[0] > 1) { error = "gradient colour key: [time, r, g, b], times ascending in 0..1"; return false; }
                last = static_cast<float>(k[0]);
                p.gradient.colors.push_back(ColorKey{static_cast<float>(k[0]), schema::Color{static_cast<float>(k[1]), static_cast<float>(k[2]), static_cast<float>(k[3]), 1.0f}});
            }
        last = 0;
        if (alphas != nullptr)
            for (const Value& kv : *alphas) {
                std::vector<double> k;
                if (!read_number_list(kv, k, 2) || k.size() != 2 || k[0] < static_cast<double>(last) || k[0] > 1) { error = "gradient alpha key: [time, alpha], times ascending in 0..1"; return false; }
                last = static_cast<float>(k[0]);
                p.gradient.alphas.push_back(ParticleAlphaKey{static_cast<float>(k[0]), static_cast<float>(k[1])});
            }
        if (!read_bool(*gr, "stepped", p.gradient.stepped, error)) return false;
    }
    if (const Value* a = v.find("asset")) {
        ++forms;
        p.form = ValueForm::Asset;
        if (a->type() != Type::String || (!a->as_string().empty() && !asset_reference_valid(a->as_string()))) { error = "asset: a 16-hex id or a relative path inside the graph's folder"; return false; }
        p.asset = a->as_string();
    }
    if (forms != 1) { error = "a value has exactly one of value, curve, gradient or asset"; return false; }
    return true;
}

// ---- nodes and graph ------------------------------------------------------------------

std::string Node::setting(std::string_view key, std::string_view fallback) const {
    const Value* v = settings.find(key);
    if (v == nullptr) return std::string(fallback);
    if (v->type() == Type::String) return v->as_string();
    if (v->type() == Type::Bool) return v->as_bool() ? "true" : "false";
    if (v->is_number()) return core::json::shortest_number(v->as_double());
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

Node* Graph::find_node(std::string_view id) noexcept JAGE_LIFETIMEBOUND { for (Node& n : nodes) if (n.id == id) return &n; return nullptr; }
const Node* Graph::find_node(std::string_view id) const noexcept JAGE_LIFETIMEBOUND { for (const Node& n : nodes) if (n.id == id) return &n; return nullptr; }
Context* Graph::find_context(std::string_view node) noexcept JAGE_LIFETIMEBOUND { for (Context& c : contexts) if (c.node == node) return &c; return nullptr; }
const Context* Graph::find_context(std::string_view node) const noexcept JAGE_LIFETIMEBOUND { for (const Context& c : contexts) if (c.node == node) return &c; return nullptr; }
const Context* Graph::context_of(std::string_view block) const noexcept JAGE_LIFETIMEBOUND {
    for (const Context& c : contexts)
        if (std::find(c.blocks.begin(), c.blocks.end(), block) != c.blocks.end()) return &c;
    return nullptr;
}
const Property* Graph::find_property(std::string_view k) const noexcept JAGE_LIFETIMEBOUND {
    for (const Property& p : properties) if (p.id == k) return &p;
    for (const Property& p : properties) if (p.name == k) return &p;
    return nullptr;
}
Property* Graph::find_property(std::string_view k) noexcept JAGE_LIFETIMEBOUND { return const_cast<Property*>(static_cast<const Graph*>(this)->find_property(k)); }
const CustomAttribute* Graph::find_attribute(std::string_view attribute) const noexcept JAGE_LIFETIMEBOUND { for (const CustomAttribute& a : attributes) if (a.name == attribute) return &a; return nullptr; }
const Edge* Graph::input_edge(std::string_view node, std::string_view port, int field) const noexcept JAGE_LIFETIMEBOUND {
    for (const Edge& e : edges)
        if (e.to.node == node && e.to.port == port && e.to.field == field) return &e;
    return nullptr;
}
std::string Graph::new_node_id() {
    for (;;) {
        std::string id = "n" + std::to_string(next_id++);
        if (find_node(id) == nullptr) return id;
    }
}

void Graph::canonicalise() {
    std::stable_sort(nodes.begin(), nodes.end(), [](const Node& a, const Node& b) { return a.id < b.id; });
    std::stable_sort(attributes.begin(), attributes.end(), [](const CustomAttribute& a, const CustomAttribute& b) { return a.name < b.name; });
    std::stable_sort(contexts.begin(), contexts.end(), [](const Context& a, const Context& b) { return a.node < b.node; });
    auto key = [](const Edge& e) { return std::tie(e.to.node, e.to.port, e.to.field, e.from.node, e.from.port, e.from.field); };
    std::sort(edges.begin(), edges.end(), [&](const Edge& a, const Edge& b) { return key(a) < key(b); });
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    auto fkey = [](const FlowEdge& e) { return std::tie(e.from_node, e.from_slot, e.to_node, e.to_slot); };
    std::sort(flow.begin(), flow.end(), [&](const FlowEdge& a, const FlowEdge& b) { return fkey(a) < fkey(b); });
    flow.erase(std::unique(flow.begin(), flow.end()), flow.end());
    std::stable_sort(tiers.begin(), tiers.end(), [](const TierOverride& a, const TierOverride& b) { return std::tie(a.row, a.node) < std::tie(b.row, b.node); });
    for (Node& n : nodes) {
        Value c;
        if (canonical_json(n.settings, c)) n.settings = std::move(c);
        n.x = static_cast<float>(canonical_number(static_cast<double>(n.x)));
        n.y = static_cast<float>(canonical_number(static_cast<double>(n.y)));
    }
    for (TierOverride& t : tiers) {
        Value c;
        if (canonical_json(t.settings, c)) t.settings = std::move(c);
    }
}

Value Graph::to_json() const {
    Graph g = *this;
    g.canonicalise();
    Object o;
    o.emplace_back("format", Value(kFormat));
    o.emplace_back("version", Value(kVersion));
    o.emplace_back("name", Value(g.name));
    o.emplace_back("kind", Value(enum_name(kGraphKinds, g.kind)));
    Array props;
    for (const Property& p : g.properties) {
        Object po;
        po.emplace_back("id", Value(p.id));
        po.emplace_back("name", Value(p.name));
        po.emplace_back("type", Value(property_type_name(p.type)));
        po.emplace_back("value", port_value_json(p.value));
        if (p.has_range) {
            Array r;
            r.push_back(number_value(p.range_min));
            r.push_back(number_value(p.range_max));
            po.emplace_back("range", Value(std::move(r)));
        }
        if (p.hdr) po.emplace_back("hdr", Value(true));
        po.emplace_back("exposed", Value(p.exposed));
        if (!p.category.empty()) po.emplace_back("category", Value(p.category));
        props.emplace_back(std::move(po));
    }
    o.emplace_back("properties", Value(std::move(props)));
    Array attrs;
    for (const CustomAttribute& a : g.attributes) {
        Object ao;
        ao.emplace_back("name", Value(a.name));
        ao.emplace_back("type", Value(attribute_type_name(a.type)));
        attrs.emplace_back(std::move(ao));
    }
    o.emplace_back("attributes", Value(std::move(attrs)));
    Array node_list;
    for (const Node& n : g.nodes) {
        Object no;
        no.emplace_back("id", Value(n.id));
        no.emplace_back("kind", Value(n.kind));
        Array pos;
        pos.push_back(number_value(n.x));
        pos.push_back(number_value(n.y));
        no.emplace_back("position", Value(std::move(pos)));
        if (!n.group.empty()) no.emplace_back("group", Value(n.group));
        if (n.settings.type() == Type::Object && !n.settings.as_object().empty()) no.emplace_back("settings", n.settings);
        if (!n.inputs.empty()) {
            Object in;
            for (const auto& [port, pv] : n.inputs) in.emplace_back(port, port_value_json(pv));
            no.emplace_back("inputs", Value(std::move(in)));
        }
        node_list.emplace_back(std::move(no));
    }
    o.emplace_back("nodes", Value(std::move(node_list)));
    Array ctx;
    for (const Context& c : g.contexts) {
        Object co;
        co.emplace_back("node", Value(c.node));
        Array blocks;
        for (const std::string& b : c.blocks) blocks.emplace_back(b);
        co.emplace_back("blocks", Value(std::move(blocks)));
        ctx.emplace_back(std::move(co));
    }
    o.emplace_back("contexts", Value(std::move(ctx)));
    Array edge_list;
    for (const Edge& e : g.edges) {
        Object eo;
        eo.emplace_back("from", ref_json(e.from));
        eo.emplace_back("to", ref_json(e.to));
        edge_list.emplace_back(std::move(eo));
    }
    o.emplace_back("edges", Value(std::move(edge_list)));
    Array flow_list;
    for (const FlowEdge& f : g.flow) {
        Object fo;
        fo.emplace_back("from", slot_json(f.from_node, f.from_slot));
        fo.emplace_back("to", slot_json(f.to_node, f.to_slot));
        flow_list.emplace_back(std::move(fo));
    }
    o.emplace_back("flow", Value(std::move(flow_list)));
    Array tier_list;
    for (const TierOverride& t : g.tiers) {
        Object to;
        to.emplace_back("row", Value(t.row));
        to.emplace_back("node", Value(t.node));
        to.emplace_back("settings", t.settings);
        tier_list.emplace_back(std::move(to));
    }
    o.emplace_back("tiers", Value(std::move(tier_list)));
    o.emplace_back("next_id", Value(static_cast<std::int64_t>(g.next_id)));
    return Value(std::move(o));
}

std::string Graph::write() const { return core::json::write(to_json()); }

bool detail::parse_unchecked(const Value& v, Graph& g, std::string& error) {
    g = Graph{};
    if (v.type() != Type::Object || str(v, "format") != kFormat) { error = "not a jage-vfxgraph document"; return false; }
    const Value* ver = v.find("version");
    if (ver == nullptr || ver->type() != Type::Int) { error = "version: an integer expected"; return false; }
    const std::int64_t version = ver->as_int();
    if (core::newer_format(v, kFormat, error)) return false;
    if (version < 1) { error = "jage-vfxgraph version " + std::to_string(version) + " does not exist (this engine reads 1 to " + std::to_string(kVersion) + ")"; return false; }
    if (!only_keys(v, {"format", "version", "name", "kind", "properties", "attributes", "nodes", "contexts", "edges", "flow", "tiers", "next_id"}, "document", error)) return false;
    // Per-version refusals: each older document version refuses settings and enum values introduced later.
    if (version == 1) {
        if (const Value* nodes = v.find("nodes"); nodes != nullptr && nodes->type() == Type::Array)
            for (const Value& n : nodes->as_array()) {
                const Value* st = n.type() == Type::Object ? n.find("settings") : nullptr;
                if (st == nullptr || st->type() != Type::Object || !str(n, "kind").starts_with("Output")) continue;
                for (const std::string_view key : {"shading", "texture", "normal_map", "brightness", "smoothness", "metallic"})
                    if (st->find(key) != nullptr) { error = "setting " + std::string(key) + ": version 2, the document is version 1"; return false; }
            }
        if (const Value* tiers = v.find("tiers"); tiers != nullptr && tiers->type() == Type::Array)
            for (const Value& t : tiers->as_array()) {
                const Value* st = t.type() == Type::Object ? t.find("settings") : nullptr;
                if (st == nullptr || st->type() != Type::Object) continue;
                for (const std::string_view key : {"flipbook_blend", "shading"})
                    if (st->find(key) != nullptr) { error = "tier " + std::string(key) + ": version 2, the document is version 1"; return false; }
            }
    }
    if (version < 3) {
        if (const Value* tiers = v.find("tiers"); tiers != nullptr && tiers->type() == Type::Array)
            for (const Value& t : tiers->as_array())
                if (const Value* st = t.type() == Type::Object ? t.find("settings") : nullptr; st != nullptr && st->type() == Type::Object && st->find("motion_vectors") != nullptr) {
                    error = "tier motion_vectors requires version 3";
                    return false;
                }
    }
    if (version < 4) {
        if (const Value* nodes = v.find("nodes"); nodes != nullptr && nodes->type() == Type::Array)
            for (const Value& n : nodes->as_array()) {
                const Value* st = n.type() == Type::Object ? n.find("settings") : nullptr;
                if (st == nullptr || st->type() != Type::Object || !str(n, "kind").starts_with("Output")) continue;
                for (const std::string_view key : {"positive_lightmap", "negative_lightmap", "absorption", "ambient"})
                    if (st->find(key) != nullptr) { error = "setting " + std::string(key) + ": version 4, the document is version " + std::to_string(version); return false; }
                if (const Value* sh = st->find("shading"); sh != nullptr && sh->type() == Type::String && sh->as_string() == "six_way") {
                    error = "setting shading six_way: version 4, the document is version " + std::to_string(version);
                    return false;
                }
            }
        if (const Value* tiers = v.find("tiers"); tiers != nullptr && tiers->type() == Type::Array)
            for (const Value& t : tiers->as_array()) {
                const Value* st = t.type() == Type::Object ? t.find("settings") : nullptr;
                if (st == nullptr || st->type() != Type::Object) continue;
                if (const Value* sh = st->find("shading"); sh != nullptr && sh->type() == Type::String && sh->as_string() == "six_way") {
                    error = "tier shading six_way: version 4, the document is version " + std::to_string(version);
                    return false;
                }
            }
    }
    if (!read_string(v, "name", g.name, error)) return false;
    std::string k = "effect";
    if (!read_string(v, "kind", k, error)) return false;
    if (!enum_from(kGraphKinds, k, g.kind)) { error = "kind: effect, operator or block"; return false; }
    bool ok = true;
    if (const Array* ps = array_member(v, "properties", error, ok)) {
        for (const Value& pv : *ps) {
            Property p;
            std::string type;
            if (!only_keys(pv, {"id", "name", "type", "value", "range", "hdr", "exposed", "category"}, "property", error)) return false;
            if (!read_string(pv, "id", p.id, error) || !read_string(pv, "name", p.name, error) || !read_string(pv, "type", type, error) ||
                !read_bool(pv, "hdr", p.hdr, error) || !read_bool(pv, "exposed", p.exposed, error) || !read_string(pv, "category", p.category, error)) {
                error = "property " + p.id + ": " + error;
                return false;
            }
            if (!property_type_from_name(type, p.type)) { error = "property " + p.id + ": unknown type '" + type + "'"; return false; }
            const Value* val = pv.find("value");
            if (val == nullptr) { error = "property " + p.id + ": no value"; return false; }
            if (!port_value_from_json(*val, p.value, error)) { error = "property " + p.id + ": " + error; return false; }
            if (const Value* r = pv.find("range")) {
                std::vector<double> range;
                if (!read_number_list(*r, range, 2) || range.size() != 2) { error = "property " + p.id + ": range is [min, max]"; return false; }
                p.has_range = true;
                p.range_min = range[0];
                p.range_max = range[1];
            }
            g.properties.push_back(std::move(p));
        }
    }
    if (!ok) return false;
    if (const Array* as = array_member(v, "attributes", error, ok)) {
        for (const Value& av : *as) {
            CustomAttribute a;
            std::string type;
            if (!only_keys(av, {"name", "type"}, "attribute", error) || !read_string(av, "name", a.name, error) || !read_string(av, "type", type, error)) { error = "attribute: " + error; return false; }
            if (!attribute_type_from_name(type, a.type)) { error = "attribute " + a.name + ": unknown type '" + type + "'"; return false; }
            g.attributes.push_back(std::move(a));
        }
    }
    if (!ok) return false;
    if (const Array* ns = array_member(v, "nodes", error, ok)) {
        for (const Value& nv : *ns) {
            Node n;
            if (!only_keys(nv, {"id", "kind", "position", "group", "settings", "inputs"}, "node", error) || !read_string(nv, "id", n.id, error) || !read_string(nv, "kind", n.kind, error) ||
                !read_string(nv, "group", n.group, error)) {
                error = "node " + n.id + ": " + error;
                return false;
            }
            if (const Value* pos = nv.find("position")) {
                std::vector<double> xy;
                if (!read_number_list(*pos, xy, 2) || xy.size() != 2) { error = "node " + n.id + ": position is [x, y]"; return false; }
                n.x = static_cast<float>(xy[0]);
                n.y = static_cast<float>(xy[1]);
            }
            if (const Value* s = nv.find("settings")) {
                if (s->type() != Type::Object || !canonical_json(*s, n.settings)) { error = "node " + n.id + ": settings is an object of finite values with unique keys"; return false; }
            }
            if (const Value* in = nv.find("inputs")) {
                if (in->type() != Type::Object) { error = "node " + n.id + ": inputs is an object"; return false; }
                for (const auto& [key, pv] : in->as_object()) {
                    if (!port_key_valid(key)) { error = "node " + n.id + ": input key '" + key + "' is not a port key"; return false; }
                    PortValue p;
                    if (!port_value_from_json(pv, p, error)) { error = "node " + n.id + " input " + key + ": " + error; return false; }
                    if (!n.inputs.emplace(key, std::move(p)).second) { error = "node " + n.id + ": input " + key + " twice"; return false; }
                }
            }
            // Upgrade output nodes from versions 1, 2 or 3 to version 4 with the defaults of settings added later.
            if (const NodeKind* nk = version < 4 && n.kind.starts_with("Output") ? find_kind(n.kind) : nullptr; nk != nullptr && n.settings.type() == Type::Object) {
                Value with = n.settings;
                if (version == 2 && with.find("motion_vectors") != nullptr) { error = "setting motion_vectors: version 3, the document is version 2"; return false; }
                if (version == 1) std::erase_if(with.as_object(), [](const auto& kv) { return kv.first == "cast_shadows" || kv.first == "motion_vectors"; });
                const Value defaults = default_settings(*nk);
                if (version == 1)
                    for (const std::string_view key : {"shading", "texture", "normal_map", "brightness", "smoothness", "metallic"})
                        if (with.find(key) == nullptr)
                            if (const Value* d = defaults.find(key)) with.as_object().emplace_back(std::string(key), *d);
                if (version < 3)
                    if (with.find("motion_vectors") == nullptr)
                        if (const Value* d = defaults.find("motion_vectors")) with.as_object().emplace_back("motion_vectors", *d);
                for (const std::string_view key : {"positive_lightmap", "negative_lightmap", "absorption", "ambient"})
                    if (with.find(key) == nullptr)
                        if (const Value* d = defaults.find(key)) with.as_object().emplace_back(std::string(key), *d);
                if (!canonical_json(with, n.settings)) { error = "node " + n.id + ": settings"; return false; }
            }
            g.nodes.push_back(std::move(n));
        }
    }
    if (!ok) return false;
    if (const Array* cs = array_member(v, "contexts", error, ok)) {
        for (const Value& cv : *cs) {
            Context c;
            if (!only_keys(cv, {"node", "blocks"}, "context", error) || !read_string(cv, "node", c.node, error)) { error = "context: " + error; return false; }
            bool bok = true;
            if (const Array* bs = array_member(cv, "blocks", error, bok))
                for (const Value& b : *bs) {
                    if (b.type() != Type::String) { error = "context " + c.node + ": blocks are node ids"; return false; }
                    c.blocks.push_back(b.as_string());
                }
            if (!bok) return false;
            g.contexts.push_back(std::move(c));
        }
    }
    if (!ok) return false;
    if (const Array* es = array_member(v, "edges", error, ok)) {
        for (const Value& ev : *es) {
            Edge e;
            if (!only_keys(ev, {"from", "to"}, "edge", error)) return false;
            const Value* f = ev.find("from");
            const Value* t = ev.find("to");
            if (f == nullptr || t == nullptr || !read_ref(*f, e.from) || !read_ref(*t, e.to)) { error = "edge: from and to are [node, port key] or [node, port key, field 0 to 63]"; return false; }
            g.edges.push_back(std::move(e));
        }
    }
    if (!ok) return false;
    if (const Array* fs = array_member(v, "flow", error, ok)) {
        for (const Value& fv : *fs) {
            FlowEdge e;
            if (!only_keys(fv, {"from", "to"}, "flow", error)) return false;
            const Value* f = fv.find("from");
            const Value* t = fv.find("to");
            if (f == nullptr || t == nullptr || !read_slot(*f, e.from_node, e.from_slot) || !read_slot(*t, e.to_node, e.to_slot)) { error = "flow: from and to are [node, slot 0 to 15]"; return false; }
            g.flow.push_back(std::move(e));
        }
    }
    if (!ok) return false;
    if (const Array* ts = array_member(v, "tiers", error, ok)) {
        for (const Value& tv : *ts) {
            TierOverride t;
            if (!only_keys(tv, {"row", "node", "settings"}, "tier", error) || !read_string(tv, "row", t.row, error) || !read_string(tv, "node", t.node, error)) { error = "tier: " + error; return false; }
            if (const Value* s = tv.find("settings")) {
                if (s->type() != Type::Object || !canonical_json(*s, t.settings)) { error = "tier " + t.row + " " + t.node + ": settings is an object of finite values"; return false; }
            }
            g.tiers.push_back(std::move(t));
        }
    }
    if (!ok) return false;
    if (const Value* nid = v.find("next_id")) {
        if (nid->type() != Type::Int) { error = "next_id: an integer expected"; return false; }
        g.next_id = std::clamp<std::uint64_t>(core::saturate_cast<std::uint64_t>(nid->as_double()), 1, std::uint64_t{1} << 53);
    }
    g.canonicalise();
    return true;
}

bool Graph::from_json(const Value& v, std::string& error) {
    Graph g;
    if (!detail::parse_unchecked(v, g, error) || !check(g, error)) return false;
    *this = std::move(g);
    return true;
}

// ---- checks ---------------------------------------------------------------------------

namespace {

struct FlowNode {
    const Node* node = nullptr;
    const NodeKind* kind = nullptr;  // nullptr: unknown kind
    ContextKind context = ContextKind::None;
};

bool acyclic(const std::vector<std::string>& ids, const std::vector<std::pair<std::string, std::string>>& links, std::string& cycle_node) {
    std::map<std::string, std::vector<std::string>> out;
    std::map<std::string, int> indegree;
    for (const std::string& id : ids) indegree[id] = 0;
    for (const auto& [a, b] : links) {
        out[a].push_back(b);
        ++indegree[b];
        indegree.emplace(a, 0);
    }
    std::vector<std::string> ready;
    for (const auto& [id, d] : indegree) if (d == 0) ready.push_back(id);
    std::size_t done = 0;
    while (!ready.empty()) {
        const std::string id = ready.back();
        ready.pop_back();
        ++done;
        for (const std::string& next : out[id]) if (--indegree[next] == 0) ready.push_back(next);
    }
    if (done == indegree.size()) return true;
    for (const auto& [id, d] : indegree) if (d > 0) { cycle_node = id; break; }
    return false;
}

bool spawn_source(ContextKind k) noexcept { return k == ContextKind::Event || k == ContextKind::Spawn; }

// The flow rules of manual 49 over the graph's flow edges.
bool check_flow(const Graph& g, std::string& error) {
    auto info = [&](std::string_view id) {
        FlowNode f;
        f.node = g.find_node(id);
        if (f.node != nullptr) {
            f.kind = find_kind(f.node->kind);
            if (f.kind != nullptr) f.context = f.kind->context;
        }
        return f;
    };
    std::map<std::string, int> update_out, gpu_out, into;
    std::map<std::string, std::pair<bool, bool>> init_sources;  // cpu, gpu
    for (const FlowEdge& e : g.flow) {
        const FlowNode a = info(e.from_node), b = info(e.to_node);
        const std::string label = "flow " + e.from_node + " -> " + e.to_node;
        if (a.node == nullptr || b.node == nullptr) { error = label + ": names a missing node"; return false; }
        if (e.from_node == e.to_node) { error = label + ": a context does not feed itself"; return false; }
        if (b.kind != nullptr && b.kind->node_class != NodeClass::Context) { error = label + ": flow goes into a context"; return false; }
        if (a.kind != nullptr && a.kind->node_class == NodeClass::Operator) { error = label + ": an operator has no flow"; return false; }
        if (e.from_slot < 0 || e.to_slot < 0) { error = label + ": slots are 0 or more"; return false; }
        if (a.kind != nullptr && e.from_slot >= a.kind->flow_outputs) { error = label + ": " + a.node->kind + " has no flow output " + std::to_string(e.from_slot); return false; }
        if (b.kind != nullptr && e.to_slot >= b.kind->flow_inputs) { error = label + ": " + b.node->kind + " has no flow input " + std::to_string(e.to_slot); return false; }
        if (a.kind == nullptr || b.kind == nullptr) continue;
        const ContextKind to = b.context;
        if (a.kind->node_class == NodeClass::Block) {
            if (to != ContextKind::GPUEvent) { error = label + ": a trigger block feeds a GPUEvent"; return false; }
            const Context* c = g.context_of(e.from_node);
            const Node* cn = c != nullptr ? g.find_node(c->node) : nullptr;
            const NodeKind* ck = cn != nullptr ? find_kind(cn->kind) : nullptr;
            if (ck == nullptr || ck->context != ContextKind::Update) { error = label + ": a trigger block sits in an Update context"; return false; }
            continue;
        }
        const ContextKind from = a.context;
        if (spawn_source(from)) {
            if (to != ContextKind::Spawn && to != ContextKind::Initialize && to != ContextKind::OutputEvent) { error = label + ": an " + std::string(context_kind_name(from)) + " feeds Spawn, Initialize or OutputEvent"; return false; }
            if (to == ContextKind::Initialize) init_sources[e.to_node].first = true;
        } else if (from == ContextKind::GPUEvent) {
            if (to != ContextKind::Initialize) { error = label + ": a GPUEvent feeds one Initialize"; return false; }
            if (++gpu_out[e.from_node] > 1) { error = label + ": a GPUEvent feeds one Initialize"; return false; }
            init_sources[e.to_node].second = true;
        } else if (from == ContextKind::Initialize) {
            if (to != ContextKind::Update && !is_output(to)) { error = label + ": an Initialize feeds an Update or outputs"; return false; }
            if (to == ContextKind::Update && ++update_out[e.from_node] > 1) { error = label + ": an Initialize feeds one Update"; return false; }
        } else if (from == ContextKind::Update) {
            if (!is_output(to)) { error = label + ": an Update feeds outputs"; return false; }
        } else {
            error = label + ": " + a.node->kind + " feeds no context";
            return false;
        }
        if (to == ContextKind::GPUEvent) { error = label + ": a GPUEvent is fed by trigger blocks"; return false; }
        if ((to == ContextKind::Update || is_output(to)) && ++into[e.to_node] > 1) { error = label + ": " + std::string(context_kind_name(to)) + " has one parent"; return false; }
    }
    for (const auto& [init, src] : init_sources)
        if (src.first && src.second) { error = "Initialize " + init + " takes CPU spawn events or GPU events, never both"; return false; }
    // an output under an Initialize only when that system has no Update
    for (const FlowEdge& e : g.flow) {
        const FlowNode a = info(e.from_node), b = info(e.to_node);
        if (a.context == ContextKind::Initialize && is_output(b.context) && update_out.count(e.from_node) != 0) {
            error = "flow " + e.from_node + " -> " + e.to_node + ": outputs hang under the Update when the system has one";
            return false;
        }
    }
    std::vector<std::string> ids;
    std::vector<std::pair<std::string, std::string>> links;
    for (const FlowEdge& e : g.flow) links.emplace_back(e.from_node, e.to_node);
    for (const Context& c : g.contexts)
        for (const std::string& b : c.blocks) links.emplace_back(c.node, b);
    std::string at;
    if (!acyclic(ids, links, at)) { error = "flow: a cycle through " + at; return false; }
    return true;
}

}  // namespace

bool check(const Graph& g, std::string& error) {
    if (g.name.size() > kMaxNameBytes) { error = "name: at most 256 bytes"; return false; }
    if (g.nodes.size() > kMaxNodes || g.edges.size() > kMaxEdges || g.flow.size() > kMaxEdges || g.properties.size() > kMaxProperties || g.attributes.size() > kMaxAttributes || g.tiers.size() > kMaxEdges) {
        error = "at most 65536 nodes, 262144 edges, flow edges and tiers, 1024 properties and 256 attributes";
        return false;
    }
    std::set<std::string> ids;
    for (const Node& n : g.nodes) {
        if (!id_valid(n.id)) { error = "node id '" + n.id + "': 1 to 64 letters, digits, _ or -"; return false; }
        if (n.kind.empty() || n.kind.size() > kMaxKindBytes) { error = "node " + n.id + ": a kind of 1 to 64 bytes"; return false; }
        if (n.group.size() > kMaxGroupBytes) { error = "node " + n.id + ": a group of at most 256 bytes"; return false; }
        if (!ids.insert(n.id).second) { error = "duplicate node id " + n.id; return false; }
    }
    std::set<std::string> prop_ids, prop_names;
    for (const Property& p : g.properties) {
        if (!id_valid(p.id)) { error = "property id '" + p.id + "': 1 to 64 letters, digits, _ or -"; return false; }
        if (p.name.empty() || p.name.size() > kMaxPropertyText || p.category.size() > kMaxPropertyText) { error = "property " + p.id + ": a name of 1 to 128 bytes, a category of at most 128"; return false; }
        if (!prop_ids.insert(p.id).second) { error = "duplicate property id " + p.id; return false; }
        if (!prop_names.insert(p.name).second) { error = "duplicate property name " + p.name; return false; }
        if (!value_fits(property_port_type(p.type), p.value, error)) { error = "property " + p.id + ": " + error; return false; }
        if (p.has_range && p.range_min > p.range_max) { error = "property " + p.id + ": range min above max"; return false; }
        if (p.hdr && p.type != PropertyType::Color) { error = "property " + p.id + ": hdr is a colour's flag"; return false; }
    }
    for (const Property& p : g.properties)
        if (p.name != p.id && prop_ids.count(p.name) != 0) { error = "property " + p.id + ": its name " + p.name + " is another property's id"; return false; }
    std::set<std::string> attr_names;
    for (const CustomAttribute& a : g.attributes) {
        if (!identifier_valid(a.name)) { error = "attribute '" + a.name + "': an identifier of 1 to 64 characters"; return false; }
        if (find_standard_attribute(a.name) != nullptr) { error = "attribute " + a.name + " is a standard attribute"; return false; }
        if (!attr_names.insert(a.name).second) { error = "duplicate attribute " + a.name; return false; }
    }
    // contexts and blocks; a context of an unknown kind stays and validate reports it
    std::map<std::string, std::string> block_owner;
    std::set<std::string> context_nodes;
    int subgraph_blocks = 0;
    for (const Context& c : g.contexts) {
        const Node* n = g.find_node(c.node);
        if (n == nullptr) { error = "context names a missing node " + c.node; return false; }
        const NodeKind* k = find_kind(n->kind);
        if (k != nullptr && k->node_class != NodeClass::Context) { error = "context " + c.node + ": " + n->kind + " is not a context kind"; return false; }
        if (!context_nodes.insert(c.node).second) { error = "context " + c.node + " listed twice"; return false; }
        if (k != nullptr && k->context == ContextKind::SubgraphBlocks) ++subgraph_blocks;
        for (const std::string& b : c.blocks) {
            const Node* bn = g.find_node(b);
            if (bn == nullptr) { error = "context " + c.node + " names a missing block " + b; return false; }
            if (b == c.node || context_nodes.count(b) != 0) { error = "context " + c.node + ": " + b + " is a context"; return false; }
            if (!block_owner.emplace(b, c.node).second) { error = "block " + b + " sits in two contexts"; return false; }
            const NodeKind* bk = find_kind(bn->kind);
            if (bk == nullptr) continue;
            if (bk->node_class != NodeClass::Block) { error = "context " + c.node + ": " + b + " (" + bn->kind + ") is not a block"; return false; }
            if (k != nullptr && k->context != ContextKind::SubgraphBlocks && (bk->contexts & context_bit(k->context)) == 0) { error = "block " + b + ": " + bn->kind + " does not sit in " + n->kind; return false; }
        }
    }
    for (const auto& [b, owner] : block_owner)
        if (context_nodes.count(b) != 0) { error = "context " + b + " sits in context " + owner; return false; }
    if (g.kind == GraphKind::Block ? subgraph_blocks != 1 : subgraph_blocks != 0) { error = g.kind == GraphKind::Block ? "a block sub-graph has one SubgraphBlocks context" : "SubgraphBlocks belongs to block sub-graphs"; return false; }
    std::map<std::string, NodePorts> ports;
    for (const Node& n : g.nodes) {
        const NodeKind* k = find_kind(n.kind);
        if (k == nullptr) continue;
        if (k->node_class == NodeClass::Context && context_nodes.count(n.id) == 0) { error = "context node " + n.id + " is missing from contexts"; return false; }
        if (k->node_class == NodeClass::Block && block_owner.count(n.id) == 0) { error = "block " + n.id + " sits in no context"; return false; }
        if (k->node_class != NodeClass::Context && context_nodes.count(n.id) != 0) { error = "node " + n.id + ": " + n.kind + " is listed as a context"; return false; }
        if (g.kind == GraphKind::Operator && k->node_class != NodeClass::Operator) { error = "node " + n.id + ": an operator sub-graph holds operators"; return false; }
        for (const auto& [key, val] : n.settings.as_object()) {
            if (!setting_valid(g, *k, key, val, error)) { error = "node " + n.id + ": " + error; return false; }
        }
        NodePorts np;
        std::string ignored;
        if (!node_ports(g, n, np, ignored)) continue;
        for (const auto& [key, pv] : n.inputs) {
            const PortSpec* spec = find_port(np.inputs, key);
            if (spec == nullptr) { error = "node " + n.id + ": " + n.kind + " has no input " + key; return false; }
            if (!value_fits(spec->type, pv, error)) { error = "node " + n.id + " input " + key + ": " + error; return false; }
        }
        ports.emplace(n.id, std::move(np));
    }
    // data edges: one whole edge or one edge per field into an input, never both
    std::vector<std::pair<std::string, std::string>> links;
    for (std::size_t i = 0; i < g.edges.size(); ++i) {
        const Edge& e = g.edges[i];
        const std::string label = "edge " + e.from.node + "." + e.from.port + " -> " + e.to.node + "." + e.to.port;
        const Node* a = g.find_node(e.from.node);
        const Node* b = g.find_node(e.to.node);
        if (a == nullptr || b == nullptr) { error = label + ": names a missing node"; return false; }
        if (!port_key_valid(e.from.port) || !port_key_valid(e.to.port) || e.from.field < -1 || e.to.field < -1 || e.from.field >= 64 || e.to.field >= 64) { error = label + ": port keys and fields -1 to 63"; return false; }
        if (i > 0) {
            const Edge& prev = g.edges[i - 1];
            if (prev.to.node == e.to.node && prev.to.port == e.to.port && (prev.to.field == e.to.field || prev.to.field < 0 || e.to.field < 0)) { error = label + ": an input takes one edge, or one edge per field"; return false; }
        }
        if (const auto pa = ports.find(a->id); pa != ports.end()) {
            const PortSpec* spec = find_port(pa->second.outputs, e.from.port);
            if (spec == nullptr) { error = label + ": " + a->kind + " has no output " + e.from.port; return false; }
            if (e.from.field >= static_cast<int>(port_fields(spec->type).size())) { error = label + ": output " + e.from.port + " has no field " + std::to_string(e.from.field); return false; }
        }
        if (const auto pb = ports.find(b->id); pb != ports.end()) {
            const PortSpec* spec = find_port(pb->second.inputs, e.to.port);
            if (spec == nullptr) { error = label + ": " + b->kind + " has no input " + e.to.port; return false; }
            if (e.to.field >= static_cast<int>(port_fields(spec->type).size())) { error = label + ": input " + e.to.port + " has no field " + std::to_string(e.to.field); return false; }
        }
        links.emplace_back(e.from.node, e.to.node);
    }
    std::string at;
    if (!acyclic({}, links, at)) { error = "edges: a cycle through " + at; return false; }
    // tiers
    for (std::size_t i = 0; i < g.tiers.size(); ++i) {
        const TierOverride& t = g.tiers[i];
        const auto rows = budget_rows();
        if (std::find(rows.begin(), rows.end(), t.row) == rows.end()) { error = "tier row '" + t.row + "': desktop, low, mobile or web"; return false; }
        if (i > 0 && g.tiers[i - 1].row == t.row && g.tiers[i - 1].node == t.node) { error = "tier " + t.row + " " + t.node + " twice"; return false; }
        const Node* n = g.find_node(t.node);
        if (n == nullptr) { error = "tier " + t.row + ": no node " + t.node; return false; }
        if (t.settings.type() != Type::Object) { error = "tier " + t.row + " " + t.node + ": settings is an object"; return false; }
        const NodeKind* k = find_kind(n->kind);
        if (k == nullptr) continue;
        if (k->context != ContextKind::Initialize && !is_output(k->context)) { error = "tier " + t.row + ": " + t.node + " is not an Initialize or an output"; return false; }
        for (const auto& [key, val] : t.settings.as_object())
            if (!tier_setting_valid(k->context, key, val, error)) { error = "tier " + t.row + " " + t.node + ": " + error; return false; }
    }
    return check_flow(g, error);
}

bool read_graph(std::string_view text, Graph& out, std::string& error) {
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = "line " + std::to_string(pe.line) + ": " + pe.message; return false; }
    return out.from_json(v, error);
}

bool load_graph(std::string_view path, Graph& out, std::string& error) {
    std::string text;
    if (!platform::read_utf8_text(path, text, error)) return false;
    if (!read_graph(text, out, error)) { error = std::string(path) + ": " + error; return false; }
    return true;
}

bool save_graph(std::string_view path, const Graph& g, std::string& error) {
    if (!platform::write_text(path, g.write())) { error = "cannot write " + std::string(path); return false; }
    return true;
}

// ---- systems and validation -----------------------------------------------------------

std::vector<SystemInfo> systems(const Graph& g) {
    std::vector<SystemInfo> out;
    auto context = [&](std::string_view id) {
        const Node* n = g.find_node(id);
        const NodeKind* k = n != nullptr ? find_kind(n->kind) : nullptr;
        return k != nullptr ? k->context : ContextKind::None;
    };
    for (const Context& c : g.contexts) {
        if (context(c.node) != ContextKind::Initialize) continue;
        SystemInfo s;
        s.initialize = c.node;
        for (const FlowEdge& e : g.flow) {
            if (e.to_node == c.node) s.spawners.push_back(e.from_node);
            if (e.from_node == c.node && context(e.to_node) == ContextKind::Update) s.update = e.to_node;
        }
        const std::string& parent = s.update.empty() ? s.initialize : s.update;
        for (const FlowEdge& e : g.flow)
            if (e.from_node == parent && is_output(context(e.to_node))) s.outputs.push_back(e.to_node);
        std::sort(s.outputs.begin(), s.outputs.end());
        std::sort(s.spawners.begin(), s.spawners.end());
        s.spawners.erase(std::unique(s.spawners.begin(), s.spawners.end()), s.spawners.end());
        out.push_back(std::move(s));
    }
    return out;
}

bool has_errors(const std::vector<Issue>& issues) noexcept {
    return std::any_of(issues.begin(), issues.end(), [](const Issue& i) { return i.kind == IssueKind::Error || i.kind == IssueKind::Unsupported; });
}

Value issues_json(const std::vector<Issue>& issues) {
    Array a;
    for (const Issue& i : issues) {
        Object o;
        o.emplace_back("kind", Value(issue_kind_name(i.kind)));
        o.emplace_back("node", Value(i.node));
        o.emplace_back("message", Value(i.message));
        if (!i.port.empty()) o.emplace_back("port", Value(i.port));
        if (i.field >= 0) o.emplace_back("field", Value(i.field));
        if (!i.setting.empty()) o.emplace_back("setting", Value(i.setting));
        a.emplace_back(std::move(o));
    }
    return Value(std::move(a));
}

std::vector<Issue> validate(const Graph& g, const ValidateOptions& options) {
    std::vector<Issue> issues;
    std::string error;
    if (!check(g, error)) {
        issues.push_back(Issue{IssueKind::Error, {}, error, {}, -1, {}});
        return issues;
    }
    auto add = [&](IssueKind k, const std::string& node, std::string message, std::string port = {}, int field = -1, std::string setting = {}) {
        issues.push_back(Issue{k, node, std::move(message), std::move(port), field, std::move(setting)});
    };
    const bool cpu_row = !options.profile.empty() && !row_has_gpu_path(options.profile);
    std::set<std::string> cpu_contexts;
    for (const SystemInfo& s : systems(g)) {
        const Node* init = g.find_node(s.initialize);
        if (init != nullptr && init->setting("path", "auto") == "cpu") {
            cpu_contexts.insert(s.initialize);
            if (!s.update.empty()) cpu_contexts.insert(s.update);
            for (const std::string& o : s.outputs) cpu_contexts.insert(o);
        }
        if (s.spawners.empty()) add(IssueKind::Warning, s.initialize, "no Spawn, Event or GPUEvent feeds it: the system spawns nothing");
        if (s.outputs.empty()) add(IssueKind::Warning, s.initialize, "the system has no output: it draws nothing");
    }
    // the contexts each node's values reach: its own for a block or context, its consumers' for an operator
    std::map<std::string, std::set<std::string>> reach;
    std::function<const std::set<std::string>&(const std::string&, int)> contexts_of = [&](const std::string& id, int depth) -> const std::set<std::string>& {
        if (const auto it = reach.find(id); it != reach.end()) return it->second;
        std::set<std::string> out;
        if (g.find_context(id) != nullptr) out.insert(id);
        else if (const Context* c = g.context_of(id)) out.insert(c->node);
        else if (depth < 4096)
            for (const Edge& e : g.edges)
                if (e.from.node == id) {
                    const std::set<std::string>& next = contexts_of(e.to.node, depth + 1);
                    out.insert(next.begin(), next.end());
                }
        return reach[id] = std::move(out);
    };
    auto context_kind_of = [&](const std::string& id) {
        const Node* n = g.find_node(id);
        const NodeKind* k = n != nullptr ? find_kind(n->kind) : nullptr;
        return k != nullptr ? k->context : ContextKind::None;
    };
    std::map<std::string, NodePorts> ports;
    for (const Node& n : g.nodes) {
        const NodeKind* k = find_kind(n.kind);
        if (k == nullptr) {
            add(IssueKind::Unsupported, n.id, "unknown kind " + n.kind + ": its outputs read their defaults");
            continue;
        }
        NodePorts p;
        std::string why;
        if (node_ports(g, n, p, why, options.subgraphs)) ports.emplace(n.id, std::move(p));
        else add(options.subgraphs != nullptr ? IssueKind::Error : IssueKind::Warning, n.id, why);
        const std::set<std::string>& where = contexts_of(n.id, 0);
        if (!k->cpu_form) {
            if (cpu_row) add(IssueKind::NoCpuForm, n.id, n.kind + " has no CPU form: it does nothing on row " + std::string(options.profile));
            else if (std::any_of(where.begin(), where.end(), [&](const std::string& c) { return cpu_contexts.count(c) != 0; })) add(IssueKind::NoCpuForm, n.id, n.kind + " has no CPU form: it does nothing in a system with path cpu");
        }
        // a shader graph property is set on the material its output names, once per reference
        if (n.kind == "ShaderGraphProperty")
            if (const Context* c = g.context_of(n.id); c != nullptr)
                if (const Node* out = g.find_node(c->node); out != nullptr) {
                    const NodeKind* ok = find_kind(out->kind);
                    const std::string reference = n.setting("reference", "_Color");
                    if (ok != nullptr && is_output(ok->context) && out->setting("material").empty())
                        add(IssueKind::Warning, n.id, "the output names no material: the shader graph property " + reference + " sets nothing", {}, -1, "reference");
                    for (const std::string& b : c->blocks) {
                        if (b == n.id) break;
                        const Node* other = g.find_node(b);
                        if (other != nullptr && other->kind == "ShaderGraphProperty" && other->setting("reference", "_Color") == reference) {
                            add(IssueKind::Warning, n.id, "an earlier ShaderGraphProperty of this context sets " + reference + ": this block's value replaces it", {}, -1, "reference");
                            break;
                        }
                    }
                }
        if (n.kind == "OutputMesh" && n.setting("mesh").empty()) add(IssueKind::Warning, n.id, "OutputMesh names no mesh: it draws nothing", {}, -1, "mesh");
        if (k->node_class == NodeClass::Context && k->context != ContextKind::Event && k->context != ContextKind::SubgraphBlocks && g.kind == GraphKind::Effect) {
            const bool fed = std::any_of(g.flow.begin(), g.flow.end(), [&](const FlowEdge& e) { return e.to_node == n.id; });
            if (!fed && k->context != ContextKind::Initialize && k->context != ContextKind::Spawn) add(IssueKind::Warning, n.id, n.kind + " has no parent: it never runs");
        }
        // attribute access by the contexts the node's values reach
        const SettingSpec* attr_spec = find_setting(*k, "attribute");
        const std::string attribute = n.setting("attribute");
        if (attr_spec != nullptr && attr_spec->kind == SettingKind::Attribute && !attribute.empty()) {
            const AttributeInfo* info = find_standard_attribute(attribute);
            const bool writes = k->node_class == NodeClass::Block && n.kind != "InheritSource";
            if (info != nullptr && writes && info->read_only) add(IssueKind::Error, n.id, "attribute " + attribute + " is read only", {}, -1, "attribute");
            for (const std::string& c : where) {
                const ContextKind ck = context_kind_of(c);
                if (ck == ContextKind::None || ck == ContextKind::SubgraphBlocks) continue;
                if (info != nullptr && (info->readable_in & context_bit(ck)) == 0) add(IssueKind::Error, n.id, "attribute " + attribute + " is not available in " + std::string(context_kind_name(ck)) + " " + c, {}, -1, "attribute");
            }
        }
        const bool reads_source = (n.kind == "GetAttribute" && n.setting("location", "current") == "source") || n.kind == "InheritSource" || (n.kind == "SetAttribute" && n.setting("source", "slot") == "source");
        if (reads_source)
            for (const std::string& c : where)
                if (const ContextKind ck = context_kind_of(c); ck != ContextKind::Initialize && ck != ContextKind::None && ck != ContextKind::SubgraphBlocks)
                    add(IssueKind::Error, n.id, "source attributes exist only in an Initialize context, not in " + std::string(context_kind_name(ck)) + " " + c);
    }
    for (const Edge& e : g.edges) {
        const auto a = ports.find(e.from.node);
        const auto b = ports.find(e.to.node);
        if (a == ports.end() || b == ports.end()) continue;
        const PortSpec* fs = find_port(a->second.outputs, e.from.port);
        const PortSpec* ts = find_port(b->second.inputs, e.to.port);
        if (fs == nullptr || ts == nullptr) { add(IssueKind::Error, e.to.node, "edge from " + e.from.node + " names a port the node does not have", e.to.port, e.to.field); continue; }
        PortType from = fs->type, to = ts->type;
        if (e.from.field >= 0) {
            const auto f = port_fields(from);
            if (e.from.field >= static_cast<int>(f.size())) { add(IssueKind::Error, e.to.node, "edge from " + e.from.node + ": no field " + std::to_string(e.from.field), e.to.port, e.to.field); continue; }
            from = f[static_cast<std::size_t>(e.from.field)].type;
        }
        if (e.to.field >= 0) {
            const auto f = port_fields(to);
            if (e.to.field >= static_cast<int>(f.size())) { add(IssueKind::Error, e.to.node, "edge into input " + e.to.port + ": no field " + std::to_string(e.to.field), e.to.port, e.to.field); continue; }
            to = f[static_cast<std::size_t>(e.to.field)].type;
        }
        if (!convertible(from, to))
            add(IssueKind::Error, e.to.node, "input " + e.to.port + " takes " + std::string(port_type_name(to)) + ", the edge from " + e.from.node + " brings " + std::string(port_type_name(from)), e.to.port, e.to.field);
    }
    std::sort(issues.begin(), issues.end(), [](const Issue& a, const Issue& b) { return std::tie(a.node, a.kind, a.port, a.field, a.setting, a.message) < std::tie(b.node, b.kind, b.port, b.field, b.setting, b.message); });
    issues.erase(std::unique(issues.begin(), issues.end(), [](const Issue& a, const Issue& b) { return a.node == b.node && a.kind == b.kind && a.message == b.message && a.port == b.port && a.field == b.field && a.setting == b.setting; }), issues.end());
    return issues;
}

}  // namespace jage::vfx::graph
