// source: own, manual 21 "Node library"

// The node library's shared parts: the registry, the slot value rules and the node function generator.
#include "jage/shadergraph/library.hpp"

#include <algorithm>
#include <cstdio>

namespace jage::shadergraph {
namespace {

// JAGE's spelling of a constant: the type, then its values separated by ", "
std::string vector_word(std::uint32_t n) { return n <= 1 ? std::string("float") : "float" + std::to_string(n); }
std::string matrix_word(std::uint32_t n) { return "float" + std::to_string(n) + "x" + std::to_string(n); }
std::uint32_t matrix_order(ValueType t) { return t == ValueType::Matrix2 ? 2 : t == ValueType::Matrix3 ? 3 : 4; }
std::string literal(const std::string& type, std::span<const float> v) {
    std::string s = type + "(";
    for (std::size_t i = 0; i < v.size(); ++i) s += (i > 0 ? ", " : "") + float_text(v[i]);
    return s + ")";
}
// a vector slot's value at its width; a scalar is the number itself
std::string slot_vector_text(ValueType t, const std::array<float, 16>& v) {
    const std::uint32_t n = std::clamp(channel_count(t), 1u, 4u);
    return n == 1 ? float_text(v[0]) : literal(vector_word(n), std::span<const float>(v.data(), n));
}
// a square matrix from the row-major value array (four floats per row), or the identity
std::string matrix_text(ValueType t, const std::array<float, 16>* v) {
    const std::uint32_t n = matrix_order(t);
    std::vector<float> m;
    for (std::uint32_t r = 0; r < n; ++r)
        for (std::uint32_t c = 0; c < n; ++c) m.push_back(v != nullptr ? (*v)[r * 4 + c] : (r == c ? 1.0f : 0.0f));
    return literal(matrix_word(n), m);
}
const char* space_word(Space s) {
    switch (s) { case Space::Object: return "object"; case Space::View: return "view"; case Space::Tangent: return "tangent"; case Space::AbsoluteWorld: return "absolute_world"; default: return "world"; }
}
}  // namespace

PortDef in_port(int id, std::string_view name, ValueType type, float x, float y, float z, float w) {
    PortDef p;
    p.id = id; p.name = std::string(name); p.shader_name = std::string(name); p.type = type;
    p.value[0] = x; p.value[1] = y; p.value[2] = z; p.value[3] = w;
    return p;
}
PortDef out_port(int id, std::string_view name, ValueType type) {
    PortDef p;
    p.id = id; p.name = std::string(name); p.shader_name = std::string(name); p.type = type; p.output = true;
    return p;
}
PortDef bound_port(int id, std::string_view name, ValueType type, Binding binding, Space space, std::uint8_t channel) {
    PortDef p = in_port(id, name, type);
    p.binding = binding; p.space = space; p.channel = channel;
    return p;
}

// the Slang type of a slot; Boolean slots carry 0 or 1 in a float, textures and samplers are the runtime's texture objects (shadergraph.slang), unresolved dynamic slots their widest form
std::string type_text(ValueType t) {
    if (t == ValueType::Boolean || is_vector(t)) return vector_word(channel_count(t));
    if (is_matrix(t)) return matrix_word(matrix_order(t));
    switch (t) {
        case ValueType::DynamicMatrix: return matrix_word(4);
        case ValueType::Texture2D: return "SGTexture2D";
        case ValueType::Texture2DArray: return "SGTexture2DArray";
        case ValueType::Texture3D: return "SGTexture3D";
        case ValueType::Cubemap: return "SGTextureCube";
        case ValueType::SamplerState: return "SGSamplerState";
        case ValueType::Gradient: return "SGGradient";
        case ValueType::PropertyConnectionState: return "bool";
        default: return vector_word(4);  // dynamic vectors and values, virtual textures
    }
}

// the suffix a type's width gives a function name ("3", "4x4"); scalars and objects have none
std::string dimension_text(ValueType t) {
    if (is_matrix(t)) return std::to_string(matrix_order(t)) + "x" + std::to_string(matrix_order(t));
    return is_vector(t) && channel_count(t) > 1 ? std::to_string(channel_count(t)) : std::string();
}

std::string default_value_text(const PortDef& def, ValueType concrete, const PortValue* value) {
    const std::array<float, 16>& v = value != nullptr ? value->value : def.value;
    const std::uint8_t channel = value != nullptr ? value->channel : def.channel;
    const Space space = value != nullptr ? value->space : def.space;
    const ScreenMode screen = value != nullptr ? value->screen : def.screen;
    switch (def.binding) {
        case Binding::UV: return "inputs.uv" + std::to_string(channel) + ".xy";
        case Binding::Position: return std::string("inputs.") + space_word(space) + "_position";
        case Binding::Normal: return std::string("inputs.") + space_word(space) + "_normal";
        case Binding::Tangent: return std::string("inputs.") + space_word(space) + "_tangent";
        case Binding::Bitangent: return std::string("inputs.") + space_word(space) + "_bitangent";
        case Binding::ViewDirection: return std::string("inputs.") + space_word(space) + "_view_direction";
        case Binding::VertexColor: return "inputs.vertex_color";
        case Binding::ScreenPosition: {
            // the screen position modes: normalised, raw, centred, tiled, pixel and clip
            const std::string part = concrete == ValueType::Vector2 ? ".xy" : "";
            switch (screen) {
                case ScreenMode::Raw: return "inputs.screen_position" + part;
                case ScreenMode::Center: return "float4(2.0 * inputs.ndc_position - 1.0, 0.0, 0.0)" + part;
                case ScreenMode::Tiled: return "float4(frac(float2(sg_screen_params.x / sg_screen_params.y, 1.0) * (2.0 * inputs.ndc_position - 1.0)), 0.0, 0.0)" + part;
                case ScreenMode::Pixel: return "float4(inputs.pixel_position, 0.0, 0.0)" + part;
                case ScreenMode::Clip: return "float4(inputs.clip_position, 0.0, 0.0)" + part;
                default: return "float4(inputs.ndc_position, 0.0, 0.0)" + part;
            }
        }
        case Binding::None: break;
    }
    if (def.color && concrete == ValueType::Vector3) {
        // a colour slot in the default colour mode holds sRGB values, read linear in JAGE's linear project
        const std::string c = literal(vector_word(3), std::span<const float>(v.data(), 3));
        return "sg_is_gamma_space() ? " + c + " : sg_srgb_to_linear(" + c + ")";
    }
    if (def.color && concrete == ValueType::Vector4) {
        // the same with alpha, which stays as it is
        return "sg_is_gamma_space() ? " + literal(vector_word(4), std::span<const float>(v.data(), 4)) + " : " + vector_word(4) + "(sg_srgb_to_linear(" + literal(vector_word(3), std::span<const float>(v.data(), 3)) + "), " + float_text(v[3]) + ")";
    }
    switch (def.type) {
        case ValueType::Boolean: return v[0] != 0 ? "1" : "0";
        case ValueType::Float: case ValueType::Vector2: case ValueType::Vector3: case ValueType::Vector4: return slot_vector_text(def.type, v);
        case ValueType::Matrix2: case ValueType::Matrix3: case ValueType::Matrix4: return matrix_text(def.type, nullptr);
        case ValueType::DynamicVector: return slot_vector_text(vector_of(std::max(1u, channel_count(concrete))), v);
        case ValueType::DynamicMatrix: return is_matrix(concrete) ? matrix_text(concrete, &v) : matrix_text(ValueType::Matrix4, nullptr);
        case ValueType::DynamicValue: return is_matrix(concrete) ? matrix_text(concrete, &v) : slot_vector_text(vector_of(std::max(1u, channel_count(concrete))), v);
        default: return "0";
    }
}

ValueType dynamic_vector_type(std::span<const ValueType> inputs) {
    std::vector<ValueType> distinct;
    for (const ValueType t : inputs) if (std::find(distinct.begin(), distinct.end(), t) == distinct.end()) distinct.push_back(t);
    if (distinct.empty()) return ValueType::Float;
    if (distinct.size() == 1) return is_vector(distinct[0]) ? distinct[0] : ValueType::Float;
    // the smallest connected width other than 1 (Vector2 before Vector3 before Vector4); only scalars: Float
    std::uint32_t best = 0;
    for (const ValueType t : distinct) {
        if (t == ValueType::Float || t == ValueType::Boolean || !is_vector(t)) continue;
        const std::uint32_t c = channel_count(t);
        if (best == 0 || c < best) best = c;
    }
    return best == 0 ? ValueType::Float : vector_of(best);
}

ValueType dynamic_matrix_type(std::span<const ValueType> inputs) {
    std::uint32_t best = 0;
    for (const ValueType t : inputs) {
        if (!is_matrix(t)) continue;
        const std::uint32_t n = t == ValueType::Matrix2 ? 2 : t == ValueType::Matrix3 ? 3 : 4;
        if (best == 0 || n < best) best = n;  // the smallest connected matrix: Matrix2 before Matrix3 before Matrix4
    }
    return best == 3 ? ValueType::Matrix3 : best == 4 ? ValueType::Matrix4 : ValueType::Matrix2;
}

std::string adapt(std::string_view raw, ValueType from, ValueType to) {
    const std::string r(raw);
    if (from == to) return r;
    switch (to) {
        case ValueType::Boolean:
            if (from == ValueType::Float) return "((bool) " + r + ")";
            if (from == ValueType::Vector2 || from == ValueType::Vector3 || from == ValueType::Vector4) return "((bool) " + r + ".x)";
            return r;
        case ValueType::Float:
            if (from == ValueType::Boolean) return "((float) " + r + ")";
            return "(" + r + ").x";
        case ValueType::Vector2:
            if (from == ValueType::Boolean) return "(((float) " + r + ").xx)";
            if (from == ValueType::Float) return "(" + r + ".xx)";
            return "(" + r + ".xy)";
        case ValueType::Vector3:
            if (from == ValueType::Boolean) return "(((float) " + r + ").xxx)";
            if (from == ValueType::Float) return "(" + r + ".xxx)";
            if (from == ValueType::Vector2) return "(float3(" + r + ", 0.0))";
            return "(" + r + ".xyz)";
        case ValueType::Vector4:
            if (from == ValueType::Boolean) return "(((float) " + r + ").xxxx)";
            if (from == ValueType::Float) return "(" + r + ".xxxx)";
            if (from == ValueType::Vector2) return "(float4(" + r + ", 0.0, 1.0))";
            if (from == ValueType::Vector3) return "(float4(" + r + ", 1.0))";
            return r;
        default: return r;
    }
}

std::string texture_object(PropertyType type, const std::string& r, bool tiling_offset) {
    switch (type) {
        case PropertyType::Texture2D: return "sg_texture2d(" + r + ", " + r + "_sampler, " + r + "_texel_size, " + (tiling_offset ? r + "_tiling_offset" : std::string("float4(1, 1, 0, 0)")) + ", float4(0, 0, 0, 0), " + r + "_flags)";
        case PropertyType::Texture2DArray: return "sg_texture2d_array(" + r + ", " + r + "_sampler, " + r + "_texel_size)";
        case PropertyType::Texture3D: return "sg_texture3d(" + r + ", " + r + "_sampler)";
        case PropertyType::Cubemap: return "sg_texture_cube(" + r + ", " + r + "_sampler)";
        case PropertyType::SamplerState: return "sg_sampler_state(" + r + ")";
        default: return r;
    }
}

std::vector<std::string> texture_references(const Graph& graph) {
    std::vector<std::string> out;
    for (const Property& p : graph.properties)
        if (p.type == PropertyType::Texture2D || p.type == PropertyType::Texture2DArray || p.type == PropertyType::Texture3D || p.type == PropertyType::Cubemap) out.push_back(p.reference);
    return out;
}

std::string object_input(NodeContext& ctx, int port) {
    const std::string in = ctx.input(port);
    const bool plain = !in.empty() && std::all_of(in.begin(), in.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
    if (plain) return in;
    const PortDef* def = ctx.port(port);
    std::string name = ctx.node_name() + "_";
    for (const char c : def != nullptr ? def->shader_name : std::to_string(port)) if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) name += c;
    ctx.line(type_text(ctx.type(port)) + " " + name + " = " + in + ";");
    return name;
}

void generate_node_function(NodeContext& ctx, const NodeFunction& f) {
    ValueType vector = ValueType::Float, matrix = ValueType::Matrix4;
    for (const FunctionSlot& s : f.slots) if (s.type == ValueType::DynamicVector) { vector = ctx.type(s.id); break; }
    for (const FunctionSlot& s : f.slots) if (s.type == ValueType::DynamicMatrix) { matrix = ctx.type(s.id); break; }
    std::string name;
    const std::string text = node_function_text(f, vector, matrix, name);
    ctx.function(name, text);
    std::vector<const FunctionSlot*> sorted;
    for (const FunctionSlot& s : f.slots) sorted.push_back(&s);
    std::stable_sort(sorted.begin(), sorted.end(), [](const FunctionSlot* a, const FunctionSlot* b) { return a->id < b->id; });
    for (const FunctionSlot& s : f.slots) if (s.output) ctx.line(type_text(ctx.type(s.id)) + " " + ctx.var(s.id) + ";");
    std::string call = name + "(";
    bool first = true;
    for (const FunctionSlot* s : sorted) {
        if (!first) call += ", ";
        first = false;
        call += s->output ? ctx.var(s->id) : ctx.input(s->id);
    }
    ctx.line(call + ");");
}

namespace {
std::vector<PortDef> ports_of(const NodeFunction& f) {
    std::vector<PortDef> ports;
    for (const FunctionSlot& s : f.slots) {
        PortDef p;
        p.id = s.id;
        // the display name: a space before each capital that follows a lower-case letter ("UV" stays, "EdgeA" -> "Edge A")
        std::string display;
        for (std::size_t i = 0; i < s.name.size(); ++i) {
            const char c = s.name[i];
            if (i > 0 && c >= 'A' && c <= 'Z' && s.name[i - 1] >= 'a' && s.name[i - 1] <= 'z') display += ' ';
            display += c;
        }
        p.name = display;
        p.shader_name = std::string(s.name);
        p.type = s.type;
        p.output = s.output;
        p.binding = s.output ? Binding::None : s.binding;
        p.space = s.space;
        p.channel = s.channel;
        p.screen = s.screen;
        p.value = {s.value[0], s.value[1], s.value[2], s.value[3]};
        p.stage = s.stage;
        p.hidden = s.hidden;
        p.color = s.color;
        ports.push_back(std::move(p));
    }
    return ports;
}
}  // namespace

NodeKind function_kind(std::string_view name, std::string_view title, std::string_view category, std::vector<std::string_view> functions, std::string_view doc) {
    NodeKind k;
    k.name = name; k.title = title; k.category = category; k.doc = doc;
    k.functions = std::move(functions);
    if (!k.functions.empty()) {
        if (const NodeFunction* f = find_node_function(k.functions[0])) {
            k.ports = ports_of(*f);
            for (const FunctionSlot& s : f->slots) if (s.output && s.stage == StageMask::Fragment) k.stages = StageMask::Fragment;
        }
    }
    k.generate = [](NodeContext& ctx) {
        const NodeKind* kind = find_node_kind(ctx.node().kind);
        if (kind == nullptr || kind->functions.empty()) return;
        const std::string_view fn = kind->select != nullptr ? kind->select(ctx.node()) : kind->functions[0];
        const NodeFunction* f = find_node_function(fn);
        if (f == nullptr) { ctx.issue("node function " + std::string(fn) + " is missing"); return; }
        generate_node_function(ctx, *f);
    };
    return k;
}

std::vector<PortDef> node_ports(const NodeKind& kind, const Node& node, const Graph& graph) {
    if (kind.dynamic_ports != nullptr) return kind.dynamic_ports(node, graph);
    if (kind.select != nullptr && !kind.functions.empty()) {
        // a function kind whose modes differ in their slots: the selected function's ports
        if (const NodeFunction* f = find_node_function(kind.select(node))) return ports_of(*f);
    }
    return kind.ports;
}

std::span<const NodeKind> node_kinds() {
    static const std::vector<NodeKind> kinds = [] {
        std::vector<NodeKind> k;
        add_master_nodes(k);
        add_input_nodes(k);
        add_math_nodes(k);
        add_artistic_nodes(k);
        add_channel_nodes(k);
        add_uv_nodes(k);
        add_procedural_nodes(k);
        add_utility_nodes(k);
        std::sort(k.begin(), k.end(), [](const NodeKind& a, const NodeKind& b) { return a.name < b.name; });
        return k;
    }();
    return kinds;
}

const NodeKind* find_node_kind(std::string_view name) {
    const std::span<const NodeKind> kinds = node_kinds();
    const auto it = std::lower_bound(kinds.begin(), kinds.end(), name, [](const NodeKind& k, std::string_view n) { return k.name < n; });
    return it != kinds.end() && it->name == name ? &*it : nullptr;
}

}  // namespace jage::shadergraph
