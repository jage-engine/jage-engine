// source: w3c2026, own, manual 21 "Construction of node bodies"

// Input nodes of the shader graph node library (manual chapter 21).
#include <algorithm>
#include <cstdio>
#include <numbers>
#include <string>

#include "jage/core/saturate.hpp"
#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

std::string_view by_setting(const Node& n, std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> choices) {
    const std::string v = n.setting(key);
    for (const auto& [name, fn] : choices) if (v == name) return fn;
    return choices.begin()->second;
}
const char* space_word(Space s) {
    switch (s) { case Space::Object: return "object"; case Space::View: return "view"; case Space::Tangent: return "tangent"; case Space::AbsoluteWorld: return "absolute_world"; default: return "world"; }
}
Space space_setting(const Node& n, Space fallback = Space::World) {
    Space s = fallback;
    (void)space_from_name(n.setting("space"), s);
    return s;
}
std::array<float, 4> floats(const Node& n, std::string_view key, std::array<float, 4> fallback = {0, 0, 0, 0}) {
    const core::json::Value* v = n.settings.find(key);
    if (v == nullptr || v->type() != core::json::Type::Array) return fallback;
    std::array<float, 4> out = fallback;
    for (std::size_t i = 0; i < v->as_array().size() && i < 4; ++i) out[i] = static_cast<float>(v->as_array()[i].as_double());
    return out;
}
NodeKind kind(std::string_view name, std::string_view title, std::string_view category, std::string_view doc) {
    NodeKind k;
    k.name = name; k.title = title; k.category = category; k.doc = doc;
    return k;
}

// ---- Basic --------------------------------------------------------------------------------------

std::string node_var(NodeContext& ctx) { return ctx.node_name(); }

// constants are one declaration under the node's own name; Boolean slots carry 1 or 0
void boolean_node(NodeContext& ctx) {
    ctx.line("float " + node_var(ctx) + " = " + (ctx.node().setting_flag("value") ? "1.0" : "0.0") + ";");
}
void color_node(NodeContext& ctx) {
    const auto& n = ctx.node();
    const auto c = floats(n, "color");
    std::string rgb = "float3(" + float_text(c[0]) + ", " + float_text(c[1]) + ", " + float_text(c[2]) + ")";
    if (n.setting_number("version", 1) < 1 || n.setting("mode") != "hdr") rgb = "sg_srgb_to_linear(" + rgb + ")";
    ctx.line("float4 " + node_var(ctx) + " = float4(" + rgb + ", " + float_text(c[3]) + ");");
}
void constant_node(NodeContext& ctx) {
    using namespace std::numbers;
    const auto key = ctx.node().setting("constant", "pi");
    const double value = key == "tau" ? 2 * pi : key == "phi" ? phi : key == "e" ? e : key == "sqrt2" ? sqrt2 : pi;
    ctx.line("float " + node_var(ctx) + " = " + float_text(static_cast<float>(value)) + ";");
}
void integer_node(NodeContext& ctx) {
    ctx.line("float " + node_var(ctx) + " = " + std::to_string(static_cast<long long>(ctx.node().setting_number("value", 0))) + ".0;");
}
void slider_node(NodeContext& ctx) {
    ctx.line("float " + node_var(ctx) + " = " + float_text(static_cast<float>(ctx.node().setting_number("value", 0))) + ";");
}
// the vector nodes assemble their output from the component inputs
void vector_node(NodeContext& ctx, int width) {
    const std::string type = width == 1 ? "float" : "float" + std::to_string(width);
    std::string args;
    for (int i = 1; i <= width; ++i) args += (i > 1 ? ", " : "") + ctx.input(i);
    ctx.line(type + " " + ctx.var(0) + " = " + (width == 1 ? args : type + "(" + args + ")") + ";");
}
void vector1_node(NodeContext& ctx) { vector_node(ctx, 1); }
void vector2_node(NodeContext& ctx) { vector_node(ctx, 2); }
void vector3_node(NodeContext& ctx) { vector_node(ctx, 3); }
void vector4_node(NodeContext& ctx) { vector_node(ctx, 4); }

// ---- Geometry -----------------------------------------------------------------------------------

// a mesh value in the node's space, read from the graph's inputs: inputs.<space>_<what>
std::string geometry_var(const Node& n, std::string_view what) {
    return std::string("inputs.") + space_word(space_setting(n)) + "_" + std::string(what);
}

// ---- Gradient -----------------------------------------------------------------------------------

// a gradient document as an sg_gradient call with its mode, key counts and two arrays of eight keys
std::string gradient_value(const core::json::Value* g) {
    using core::json::Type;
    std::vector<std::array<float, 4>> colors;
    std::vector<std::array<float, 2>> alphas;
    int mode = 0;
    if (g != nullptr && g->type() == Type::Object) {
        if (const core::json::Value* m = g->find("mode"); m != nullptr) {
            if (m->is_number()) mode = core::saturate_cast<int>(m->as_double());
            else if (m->type() == Type::String) mode = m->as_string() == "fixed" ? 1 : m->as_string() == "perceptual" ? 2 : 0;
        }
        auto keys = [&](std::string_view key, std::size_t width, auto&& add) {
            const core::json::Value* list = g->find(key);
            if (list == nullptr || list->type() != Type::Array) return;
            for (const core::json::Value& k : list->as_array()) {
                if (k.type() != Type::Array) continue;
                std::array<float, 4> v{};
                for (std::size_t i = 0; i < width && i < k.as_array().size(); ++i) v[i] = static_cast<float>(k.as_array()[i].as_double());
                add(v);
            }
        };
        keys("colors", 4, [&](const std::array<float, 4>& v) { if (colors.size() < 8) colors.push_back(v); });
        keys("alphas", 2, [&](const std::array<float, 4>& v) { if (alphas.size() < 8) alphas.push_back({v[0], v[1]}); });
    }
    if (colors.empty() || alphas.empty()) {
        // the default gradient, white from start to end and opaque
        mode = 0;
        colors = {{1, 1, 1, 0}, {1, 1, 1, 1}};
        alphas = {{1, 0}, {1, 1}};
    }
    // the keys as one array constructor of eight, unused keys zero
    auto key_array = [](std::string_view type, std::size_t width, std::size_t count, auto&& key) {
        std::string text = std::string(type) + "[8](";
        for (std::size_t i = 0; i < 8; ++i) {
            text += (i > 0 ? ", " : "") + std::string(type) + "(";
            for (std::size_t c = 0; c < width; ++c) text += (c > 0 ? ", " : "") + float_text(i < count ? key(i, c) : 0.0f);
            text += ")";
        }
        return text + ")";
    };
    return "sg_gradient(" + std::to_string(mode) + ", " + std::to_string(colors.size()) + ", " + std::to_string(alphas.size()) + ", " +
           key_array("float4", 4, colors.size(), [&](std::size_t i, std::size_t c) { return colors[i][c]; }) + ", " +
           key_array("float2", 2, alphas.size(), [&](std::size_t i, std::size_t c) { return alphas[i][c]; }) + ")";
}

// ---- Matrices -----------------------------------------------------------------------------------

// a constant matrix from its rows; missing entries are the identity's
void matrix_node(NodeContext& ctx, int n) {
    const core::json::Value* rows = ctx.node().settings.find("rows");
    const std::string type = "float" + std::to_string(n) + "x" + std::to_string(n);
    std::string text = type + "(";
    for (int r = 0; r < n; ++r)
        for (int c = 0; c < n; ++c) {
            float v = r == c ? 1.0f : 0.0f;
            if (rows != nullptr && rows->type() == core::json::Type::Array && static_cast<std::size_t>(r) < rows->as_array().size()) {
                const core::json::Value& row = rows->as_array()[static_cast<std::size_t>(r)];
                if (row.type() == core::json::Type::Array && static_cast<std::size_t>(c) < row.as_array().size()) v = static_cast<float>(row.as_array()[static_cast<std::size_t>(c)].as_double());
            }
            text += (r + c > 0 ? ", " : "") + float_text(v);
        }
    ctx.line(type + " " + node_var(ctx) + " = " + text + ");");
}

// ---- PBR ----------------------------------------------------------------------------------------

void dielectric_specular(NodeContext& ctx) {
    const auto& node = ctx.node();
    const auto material = node.setting("material", "common");
    double f0 = 0.04;
    if (material == "common") f0 = 0.03 + 0.02 * std::clamp(node.setting_number("range", 0.5), 0.0, 1.0);
    else if (material == "custom") {
        const double n = std::max(node.setting_number("ior", 1), 0.0);
        const double amplitude = (n - 1.0) / (n + 1.0);
        f0 = amplitude * amplitude;
    } else if (material == "ice" || material == "water") f0 = 0.02;
    else if (material == "rusted_metal") f0 = 0.03;
    ctx.line("float " + ctx.var(0) + " = " + float_text(static_cast<float>(f0)) + ";");
}

void metal_reflectance(NodeContext& ctx) {
    struct Swatch { std::string_view name; int red, green, blue; };
    static constexpr Swatch palette[] = {
        {"iron", 56, 57, 58}, {"copper", 95, 64, 54}, {"gold", 100, 71, 29}, {"aluminium", 91, 92, 92}, {"silver", 95, 93, 88},
        {"chromium", 56, 56, 56}, {"nickel", 66, 62, 58}, {"titanium", 52, 50, 48}, {"cobalt", 60, 62, 64}, {"platinum", 70, 68, 66},
    };
    const auto material = ctx.node().setting("material", "iron");
    const auto* colour = &palette[0];
    for (const auto& entry : palette) if (material == entry.name) colour = &entry;
    const auto percent = [](int v) { return float_text(static_cast<float>(v) / 100.0f); };
    ctx.line("float3 " + ctx.var(0) + " = float3(" + percent(colour->red) + ", " + percent(colour->green) + ", " + percent(colour->blue) + ");");
}

// ---- Property -----------------------------------------------------------------------------------

std::vector<PortDef> property_ports(const Node& n, const Graph& g) {
    const Property* p = g.find_property(n.setting("property"));
    PortDef out = out_port(0, p != nullptr ? p->name : "Out", p != nullptr ? property_value_type(p->type) : V::Float);
    out.shader_name = "Out";  // PropertyNode: the slot shows the property name, its shaderOutputName is Out
    return {out};
}
// a property's value; in a sub-graph the property is the function's parameter of that name, in a shader graph the static load_graph_properties fills (texture properties as texture objects)
void property_node(NodeContext& ctx) {
    const Property* p = ctx.property();
    const ValueType t = ctx.type(0);
    if (p == nullptr) { ctx.issue("the node's property is missing"); ctx.line(type_text(t) + " " + ctx.var(0) + " = (" + type_text(t) + ")0;"); return; }
    const bool sub = ctx.graph().kind == GraphKind::SubGraph;
    std::string rhs = p->reference;
    if (!sub) {
        switch (p->type) {
            case PropertyType::Texture2D: case PropertyType::Texture2DArray: case PropertyType::Texture3D: case PropertyType::Cubemap: case PropertyType::SamplerState:
                rhs = texture_object(p->type, p->reference, p->use_tiling_offset); break;
            case PropertyType::Gradient: rhs = p->reference + "_gradient()"; break;
            case PropertyType::VirtualTexture: rhs = "(" + type_text(t) + ")0"; break;
            default: break;
        }
    }
    if (p->type == PropertyType::Texture2DArray) ctx.require(kNeedsTextureArrays);
    if (p->type == PropertyType::Cubemap) ctx.require(kNeedsCubemaps);
    if (p->type == PropertyType::Texture3D) ctx.require(kNeedsTexture3D);
    ctx.line(type_text(t) + " " + ctx.var(0) + " = " + rhs + ";");
    // a custom-binding property of a sub-graph also carries whether the parent node's input is connected
    if (sub && p->custom_binding) ctx.line("bool " + ctx.var(0) + "_connected = " + p->reference + "_" + p->id + "_connected;");
}

// ---- Custom interpolators -----------------------------------------

std::vector<PortDef> custom_interpolator_ports(const Node& n, const Graph&) {
    const int w = static_cast<int>(n.setting_number("width", 4));
    PortDef p = out_port(0, "Out", w == 1 ? V::Float : w == 2 ? V::Vector2 : w == 3 ? V::Vector3 : V::Vector4);
    p.stage = StageMask::Fragment;
    return {p};
}
// a custom interpolator block's varying (CustomInterpolator0 to 3 in stack order) at the node's width
void custom_interpolator(NodeContext& ctx) {
    const ValueType t = ctx.type(0);
    const std::string block = ctx.node().setting("block");
    const int slot = custom_interpolator_slot(ctx.graph(), block);
    if (slot < 0 || slot > 3) {
        ctx.issue("custom interpolator " + block + " has no varying (no such vertex block, or past the fourth): it reads zero");
        ctx.line(type_text(t) + " " + ctx.var(0) + " = " + (t == V::Float ? std::string("0.0") : "(" + type_text(t) + ")0") + ";");
        return;
    }
    static const char* const masks[] = {"x", "x", "xy", "xyz", "xyzw"};
    ctx.line(type_text(t) + " " + ctx.var(0) + " = inputs.custom" + std::to_string(slot) + "." + masks[std::min<std::uint32_t>(4, channel_count(t))] + ";");
}

// ---- Textures -----------------------------------------------------------------------------------

// RGBANodeOutput: RGBA at 0, R G B A from `first` (4 for Sample Texture 2D and its array twin, 5 for the others)
std::vector<PortDef> rgba_outputs(StageMask stage, int first = 4) {
    std::vector<PortDef> p = {out_port(0, "RGBA", V::Vector4), out_port(first, "R", V::Float), out_port(first + 1, "G", V::Float), out_port(first + 2, "B", V::Float), out_port(first + 3, "A", V::Float)};
    for (PortDef& d : p) d.stage = stage;
    return p;
}
PortDef texture_in(int id, std::string_view name, V type, TextureDefault d = TextureDefault::White, StageMask stage = StageMask::All) {
    PortDef p = in_port(id, name, type);
    p.texture_default = d;
    p.stage = stage;
    return p;
}
std::string mip_mode(const Node& n) { return n.setting("mip_mode", "standard"); }
std::vector<PortDef> sample2d_ports(const Node& n, const Graph&) {
    const std::string mode = mip_mode(n);
    const bool any_stage = mode == "lod" || mode == "gradient";
    std::vector<PortDef> p = rgba_outputs(any_stage ? StageMask::All : StageMask::Fragment);
    p.push_back(texture_in(1, "Texture", V::Texture2D, n.setting("type", "default") == "normal" ? TextureDefault::NormalMap : TextureDefault::White));
    p.push_back(bound_port(2, "UV", V::Vector2, Binding::UV));
    p.push_back(in_port(3, "Sampler", V::SamplerState));
    if (mode == "lod") p.push_back(in_port(9, "LOD", V::Float));
    if (mode == "bias") p.push_back(in_port(8, "Bias", V::Float));
    if (mode == "gradient") { p.push_back(in_port(10, "DDX", V::Vector2)); p.push_back(in_port(11, "DDY", V::Vector2)); }
    return p;
}
// the extra arguments of a mip mode: the level, the bias or the two uv derivatives (port ids per node)
std::string mip_args(NodeContext& ctx, const std::string& mode, int lod, int bias, int ddx, int ddy) {
    if (mode == "lod") return ", " + ctx.input(lod);
    if (mode == "bias") return ", " + ctx.input(bias);
    if (mode == "gradient") return ", " + ctx.input(ddx) + ", " + ctx.input(ddy);
    return {};
}
// the sampling function of a node's mip mode, the plain one where the node leaves the camera's bias out
std::string sampling_function(const Node& n, const std::string& mode, bool array) {
    std::string name = array ? "sg_sample_texture2d_array" : "sg_sample_texture2d";
    if (mode == "lod") return name + "_lod";
    if (!n.setting_flag("global_mip_bias", true)) name += "_plain";
    if (mode == "bias") name += "_bias";
    else if (mode == "gradient") name += "_grad";
    return name;
}
// a texture object that carries an HDR decode vector decodes its samples; JAGE's are zero, samples stay as stored
void hdr_decode(NodeContext& ctx, const std::string& var, const std::string& texture) {
    ctx.line("if (" + texture + ".hdr_decode.x != 0.0) " + var + " = sg_decode_hdr(" + var + ", " + texture + ".hdr_decode);");
}
// the sampler a sampling node uses: its Sampler input when connected, else the texture's own
std::string sampler_of(NodeContext& ctx, int port, const std::string& texture) {
    return (ctx.connected(port) ? object_input(ctx, port) : texture) + ".sampler";
}
// a texture node's R, G, B and A outputs from its RGBA variable
void split_rgba(NodeContext& ctx, const std::string& v, int first = 4) {
    static const char* const channels[] = {"r", "g", "b", "a"};
    for (int i = 0; i < 4; ++i) ctx.line("float " + ctx.var(first + i) + " = " + v + "." + channels[i] + ";");
}
// a normal-map sample unpacked in place: tangent maps by the platform unpack, object maps as RGB
void unpack_normal(NodeContext& ctx, const std::string& v) {
    const bool object = ctx.node().setting("space", "tangent") == "object";
    ctx.line(v + ".rgb = " + (object ? "sg_unpack_normal_rgb(" : "sg_unpack_normal(") + v + ");");
}
// a 2D texture sample at the texture's tiling and offset in the node's mip mode
void sample_texture_2d(NodeContext& ctx) {
    const Node& n = ctx.node();
    const std::string mode = mip_mode(n), tex = object_input(ctx, 1), v = ctx.var(0);
    const std::string uv = tex + ".transformed_uv(" + ctx.input(2) + ")";
    ctx.sheet_sample(tex, uv);
    const std::string raw = sampling_function(n, mode, false) + "(" + tex + ".handle, " + sampler_of(ctx, 3, tex) + ", " + uv + mip_args(ctx, mode, 9, 8, 10, 11) + ")";
    const bool normal = n.setting("type", "default") == "normal";
    ctx.line("float4 " + v + " = " + (normal ? raw : "sg_straight(" + raw + ", " + tex + ".flags)") + ";");
    if (normal) unpack_normal(ctx, v);
    split_rgba(ctx, v);
}
void sample_texture_2d_lod(NodeContext& ctx) {
    const std::string tex = object_input(ctx, 1), v = ctx.var(0);
    const std::string uv = tex + ".transformed_uv(" + ctx.input(2) + ")";
    ctx.sheet_sample(tex, uv);
    const std::string raw = "sg_sample_texture2d_lod(" + tex + ".handle, " + sampler_of(ctx, 3, tex) + ", " + uv + ", " + ctx.input(4) + ")";
    const bool normal = ctx.node().setting("type", "default") == "normal";
    ctx.line("float4 " + v + " = " + (normal ? raw : "sg_straight(" + raw + ", " + tex + ".flags)") + ";");
    if (normal) unpack_normal(ctx, v);
    split_rgba(ctx, v, 5);
}
std::vector<PortDef> sample2d_array_ports(const Node& n, const Graph&) {
    const std::string mode = mip_mode(n);
    const bool any_stage = mode == "lod" || mode == "gradient";
    std::vector<PortDef> p = rgba_outputs(any_stage ? StageMask::All : StageMask::Fragment);
    p.push_back(texture_in(1, "Texture Array", V::Texture2DArray));
    p.push_back(in_port(8, "Index", V::Float));
    p.push_back(bound_port(2, "UV", V::Vector2, Binding::UV));
    p.push_back(in_port(3, "Sampler", V::SamplerState));
    if (mode == "lod") p.push_back(in_port(10, "LOD", V::Float));
    if (mode == "bias") p.push_back(in_port(9, "Bias", V::Float));
    if (mode == "gradient") { p.push_back(in_port(11, "DDX", V::Vector2)); p.push_back(in_port(12, "DDY", V::Vector2)); }
    return p;
}
// a layer of a texture array (the layer index in the third coordinate)
void sample_texture_2d_array(NodeContext& ctx) {
    const Node& n = ctx.node();
    const std::string mode = mip_mode(n), tex = object_input(ctx, 1), v = ctx.var(0);
    ctx.require(kNeedsTextureArrays);
    ctx.sheet_sample(tex, ctx.input(2));
    ctx.line("float4 " + v + " = " + sampling_function(n, mode, true) + "(" + tex + ".handle, " + sampler_of(ctx, 3, tex) + ", " + ctx.input(2) + ", " + ctx.input(8) + mip_args(ctx, mode, 10, 9, 11, 12) + ");");
    split_rgba(ctx, v);
}
// a 3D texture sample through the bindless 3D view
void sample_texture_3d(NodeContext& ctx) {
    const std::string mode = mip_mode(ctx.node()), tex = object_input(ctx, 1), v = ctx.var(0);
    ctx.require(kNeedsTexture3D);
    const bool lod = mode == "lod";
    const std::string fn = lod ? "sg_sample_texture3d_lod" : "sg_sample_texture3d";
    const std::string args = lod ? ", " + ctx.input(4) : std::string();
    ctx.line("float4 " + v + " = " + fn + "(" + tex + ".handle, " + sampler_of(ctx, 3, tex) + ", " + ctx.input(2) + args + ");");
    split_rgba(ctx, v, 5);
}
// a cube map along the view direction reflected about the normal, at a mip level
void sample_cubemap(NodeContext& ctx) {
    const std::string cube = object_input(ctx, 1), v = ctx.var(0);
    ctx.require(kNeedsCubemaps);
    ctx.line("float4 " + v + " = sg_sample_texture_cube_lod(" + cube + ".handle, " + sampler_of(ctx, 5, cube) + ", reflect(-" + ctx.input(2) + ", " + ctx.input(3) + "), " + ctx.input(4) + ");");
    hdr_decode(ctx, v, cube);
}
// a cube map along a direction, at a mip level
void sample_raw_cubemap(NodeContext& ctx) {
    const std::string cube = object_input(ctx, 1), v = ctx.var(0);
    ctx.require(kNeedsCubemaps);
    ctx.line("float4 " + v + " = sg_sample_texture_cube_lod(" + cube + ".handle, " + sampler_of(ctx, 3, cube) + ", " + ctx.input(2) + ", " + ctx.input(4) + ");");
    hdr_decode(ctx, v, cube);
}
// the red channel of the four texels a bilinear sample reads, the uv moved by Offset texels
void gather_texture_2d(NodeContext& ctx) {
    const std::string tex = object_input(ctx, 1), v = ctx.var(0);
    ctx.line("float4 " + v + " = sg_gather_red_texture2d(" + tex + ".handle, " + sampler_of(ctx, 3, tex) + ", " + tex + ".transformed_uv(" + ctx.input(2) + ") + " + ctx.input(4) + " * " + tex + ".texel_size.xy);");
    split_rgba(ctx, v, 5);
}
void calculate_lod(NodeContext& ctx) {
    const auto map = object_input(ctx, 1);
    const auto uv = map + ".transformed_uv(" + ctx.input(2) + ")";
    std::string value;
    if (ctx.node().setting_flag("clamp", true)) value = "sg_texture2d_level_of_detail(" + map + ".handle, " + sampler_of(ctx, 3, map) + ", " + uv + ")";
    else {
        const auto p = ctx.var(0) + "_texels";
        ctx.line("float2 " + p + " = " + uv + " * " + map + ".texel_size.zw;");
        value = "0.5 * log2(max(kSGFloatMin, max(dot(ddx(" + p + "), ddx(" + p + ")), dot(ddy(" + p + "), ddy(" + p + ")))))";
    }
    ctx.line("float " + ctx.var(0) + " = " + value + ";");
}
// a texture's size in texels and the size of one texel (the texel size vector: 1 / w, 1 / h, w, h)
void texel_size(NodeContext& ctx) {
    const std::string tex = object_input(ctx, 1);
    ctx.line("float " + ctx.var(0) + " = " + tex + ".texel_size.z;");
    ctx.line("float " + ctx.var(2) + " = " + tex + ".texel_size.w;");
    ctx.line("float " + ctx.var(3) + " = " + tex + ".texel_size.x;");
    ctx.line("float " + ctx.var(4) + " = " + tex + ".texel_size.y;");
}
SamplerFilter filter_of(const Node& n) { const std::string f = n.setting("filter", "linear"); return f == "point" ? SamplerFilter::Point : f == "trilinear" ? SamplerFilter::Trilinear : SamplerFilter::Linear; }
SamplerWrap wrap_of(const Node& n) { const std::string w = n.setting("wrap", "repeat"); return w == "clamp" ? SamplerWrap::Clamp : w == "mirror" ? SamplerWrap::Mirror : w == "mirror_once" ? SamplerWrap::MirrorOnce : SamplerWrap::Repeat; }
// an inline sampler state is an implicit sampler property of its filter and wrap mode
void sampler_state_node(NodeContext& ctx) {
    const Node& n = ctx.node();
    if (n.setting("anisotropic", "none") != "none") ctx.issue("anisotropic filtering " + n.setting("anisotropic") + " is ignored: JAGE's samplers filter without anisotropy");
    ctx.line("SGSamplerState " + ctx.var(0) + " = " + texture_object(PropertyType::SamplerState, ctx.sampler_state(filter_of(n), wrap_of(n)), false) + ";");
}
// a node's own texture is an implicit property holding it, as a texture object without tiling
void texture_asset(NodeContext& ctx, PropertyType type) {
    const std::string ref = ctx.texture_property(0, type, ctx.node().setting("texture"), TextureDefault::White);
    if (type == PropertyType::Texture2DArray) ctx.require(kNeedsTextureArrays);
    if (type == PropertyType::Texture3D) ctx.require(kNeedsTexture3D);
    if (type == PropertyType::Cubemap) ctx.require(kNeedsCubemaps);
    ctx.line(type_text(ctx.type(0)) + " " + ctx.var(0) + " = " + texture_object(type, ref, false) + ";");
}

}  // namespace

std::string gradient_text(const core::json::Value* gradient) { return gradient_value(gradient); }

void add_input_nodes(std::vector<NodeKind>& k) {
    {
        NodeKind n = kind("CustomInterpolator", "Custom Interpolator", "Input", "a custom interpolator block's value in the fragment stage");
        n.dynamic_ports = custom_interpolator_ports;
        n.settings = {{"block", "string", "the custom interpolator block's name (VertexDescription.<name>)", ""}, {"width", "number", "the block's width, 1 to 4", ""}};
        n.stages = StageMask::Fragment;
        n.generate = custom_interpolator;
        k.push_back(std::move(n));
    }
    // Basic
    { NodeKind n = kind("Boolean", "Boolean", "Input/Basic", "a constant boolean"); n.ports = {out_port(0, "Out", V::Boolean)}; n.settings = {{"value", "bool", "the value", ""}}; n.generate = boolean_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Color", "Color", "Input/Basic", "a constant colour (sRGB, or linear in HDR mode)"); n.ports = {out_port(0, "Out", V::Vector4)}; n.settings = {{"color", "json", "[r, g, b, a]", ""}, {"mode", "enum", "default (sRGB) or hdr (linear)", "default,hdr"}, {"version", "number", "the node's version", ""}}; n.generate = color_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Constant", "Constant", "Input/Basic", "pi, tau, phi, e or the square root of 2"); n.ports = {out_port(0, "Out", V::Float)}; n.settings = {{"constant", "enum", "the constant", "pi,tau,phi,e,sqrt2"}}; n.generate = constant_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Integer", "Integer", "Input/Basic", "a constant integer"); n.ports = {out_port(0, "Out", V::Float)}; n.settings = {{"value", "number", "the value", ""}}; n.generate = integer_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Slider", "Slider", "Input/Basic", "a constant from a slider"); n.ports = {out_port(0, "Out", V::Float)}; n.settings = {{"value", "number", "the value", ""}, {"min", "number", "slider minimum", ""}, {"max", "number", "slider maximum", ""}}; n.generate = slider_node; k.push_back(std::move(n)); }
    {
        NodeKind n = kind("Time", "Time", "Input/Basic", "the time, its sine and cosine, the frame's delta and smooth delta");
        n.ports = {out_port(0, "Time", V::Float), out_port(1, "Sine Time", V::Float), out_port(2, "Cosine Time", V::Float), out_port(3, "Delta Time", V::Float), out_port(4, "Smooth Delta", V::Float)};
        n.requirements = kNeedsTime;
        n.variable = [](const Node&, int port) -> std::string {
            // the graph's time values (t, sin t, cos t) and the frame's delta and smooth delta
            static const char* const values[] = {"inputs.time_parameters.x", "inputs.time_parameters.y", "inputs.time_parameters.z", "sg_delta_time.x", "sg_delta_time.z"};
            return port >= 0 && port < 5 ? values[port] : "inputs.time_parameters.x";
        };
        k.push_back(std::move(n));
    }
    { NodeKind n = kind("Vector1", "Float", "Input/Basic", "a float"); n.ports = {in_port(1, "X", V::Float), out_port(0, "Out", V::Float)}; n.settings = {{"int_mode", "bool", "literal integer mode", ""}}; n.generate = vector1_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Vector2", "Vector 2", "Input/Basic", "a 2-component vector"); n.ports = {in_port(1, "X", V::Float), in_port(2, "Y", V::Float), out_port(0, "Out", V::Vector2)}; n.generate = vector2_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Vector3", "Vector 3", "Input/Basic", "a 3-component vector"); n.ports = {in_port(1, "X", V::Float), in_port(2, "Y", V::Float), in_port(3, "Z", V::Float), out_port(0, "Out", V::Vector3)}; n.generate = vector3_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Vector4", "Vector 4", "Input/Basic", "a 4-component vector"); n.ports = {in_port(1, "X", V::Float), in_port(2, "Y", V::Float), in_port(3, "Z", V::Float), in_port(4, "W", V::Float), out_port(0, "Out", V::Vector4)}; n.generate = vector4_node; k.push_back(std::move(n)); }
    // nodes whose output is the node's own variable (<title>_<id>): the generator's "$node"
    for (const char* name : {"Boolean", "Color", "Constant", "Integer", "Slider"}) for (NodeKind& n : k) if (n.name == name) n.variable = [](const Node&, int) { return std::string("$node"); };

    // Geometry
    const std::vector<SettingDef> space_settings = {{"space", "enum", "the coordinate space", "world,object,view,tangent,absolute_world"}};
    {
        NodeKind n = kind("BitangentVector", "Bitangent Vector", "Input/Geometry", "the mesh bitangent in a space");
        n.ports = {out_port(0, "Out", V::Vector3)};
        n.settings = space_settings;
        n.variable = [](const Node& nd, int) { return geometry_var(nd, "bitangent"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("InstanceID", "Instance ID", "Input/Geometry", "the instance id of the draw");
        n.ports = {out_port(0, "Out", V::Float)};
        n.requirements = kNeedsInstanceId;
        n.variable = [](const Node&, int) -> std::string { return "((float)inputs.instance_id)"; };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("NormalVector", "Normal Vector", "Input/Geometry", "the mesh normal in a space");
        n.ports = {out_port(0, "Out", V::Vector3)};
        n.settings = space_settings;
        n.variable = [](const Node& nd, int) { return geometry_var(nd, "normal"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("Position", "Position", "Input/Geometry", "the vertex or fragment position in a space, before or after vertex displacement; world is measured from the render origin near the camera, absolute_world from the scene's zero point");
        n.ports = {out_port(0, "Out", V::Vector3)};
        n.settings = {{"space", "enum", "the coordinate space", "world,object,view,tangent,absolute_world"}, {"source", "enum", "default, or predisplacement (before the vertex blocks)", "default,predisplacement"}};
        n.variable = [](const Node& nd, int) {
            // before the vertex blocks displace it, or the current position
            return geometry_var(nd, nd.setting("source", "default") == "predisplacement" ? "position_predisplacement" : "position");
        };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("ScreenPosition", "Screen Position", "Input/Geometry", "the screen position: default, raw, center, tiled or pixel");
        n.ports = {out_port(0, "Out", V::Vector4)};
        n.settings = {{"mode", "enum", "the screen position mode", "default,raw,center,tiled,pixel"}};
        n.requirements = kNeedsScreenPosition;
        n.generate = [](NodeContext& ctx) {
            // the screen position in the node's mode, the same expressions as a Screen Position binding
            PortDef bound = out_port(0, "Out", V::Vector4);
            bound.binding = Binding::ScreenPosition;
            (void)screen_mode_from_name(ctx.node().setting("mode", "default"), bound.screen);
            ctx.line("float4 " + ctx.var(0) + " = " + default_value_text(bound, V::Vector4, nullptr) + ";");
        };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("TangentVector", "Tangent Vector", "Input/Geometry", "the mesh tangent in a space");
        n.ports = {out_port(0, "Out", V::Vector3)};
        n.settings = space_settings;
        n.variable = [](const Node& nd, int) { return geometry_var(nd, "tangent"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("UV", "UV", "Input/Geometry", "a mesh UV channel");
        n.ports = {out_port(0, "Out", V::Vector4)};
        n.settings = {{"channel", "number", "UV channel 0 to 7 (JAGE meshes carry 0 to 3, the rest read zero)", ""}};
        n.generate = [](NodeContext& ctx) {
            // a mesh channel as (u, v, 0, 1); JAGE meshes carry channels 0 to 3, the others read zero
            const int channel = std::clamp(static_cast<int>(ctx.node().setting_number("channel", 0)), 0, 7);
            if (channel == 2 || channel == 3) ctx.require(kNeedsUv23);
            ctx.line("float4 " + ctx.var(0) + " = inputs.uv" + std::to_string(channel) + ";");
        };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("VertexColor", "Vertex Color", "Input/Geometry", "the mesh vertex colour");
        n.ports = {out_port(0, "Out", V::Vector4)};
        n.variable = [](const Node&, int) -> std::string { return "inputs.vertex_color"; };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("VertexID", "Vertex ID", "Input/Geometry", "the vertex index (vertex stage)");
        n.ports = {out_port(0, "Out", V::Float)};
        n.ports[0].stage = StageMask::Vertex;
        n.stages = StageMask::Vertex;
        n.requirements = kNeedsVertexId;
        n.variable = [](const Node&, int) -> std::string { return "((float)inputs.vertex_id)"; };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("ViewDirection", "View Direction", "Input/Geometry", "the normalised direction towards the camera in a space");
        n.ports = {out_port(0, "Out", V::Vector3)};
        n.settings = space_settings;
        n.variable = [](const Node& nd, int) { return geometry_var(nd, "view_direction"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = function_kind("ViewVector", "View Vector", "Input/Geometry", {"sg_view_vector_world", "sg_view_vector_object", "sg_view_vector_view", "sg_view_vector_tangent"}, "the unnormalised vector towards the camera in a space");
        n.settings = space_settings;
        n.select = [](const Node& nd) { return by_setting(nd, "space", {{"world", "sg_view_vector_world"}, {"object", "sg_view_vector_object"}, {"view", "sg_view_vector_view"}, {"tangent", "sg_view_vector_tangent"}}); };
        k.push_back(std::move(n));
    }
    // Gradient
    k.push_back(function_kind("Blackbody", "Blackbody", "Input/Gradient", {"sg_blackbody"}, "the colour of a black body at a temperature in kelvin"));
    {
        NodeKind n = kind("Gradient", "Gradient", "Input/Gradient", "a constant gradient");
        n.ports = {out_port(0, "Out", V::Gradient)};
        n.settings = {{"gradient", "json", "{mode, colors: [[r, g, b, time]], alphas: [[alpha, time]]}", ""}};
        n.generate = [](NodeContext& ctx) { ctx.line("SGGradient " + ctx.var(0) + " = " + gradient_value(ctx.node().settings.find("gradient")) + ";"); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = function_kind("SampleGradient", "Sample Gradient", "Input/Gradient", {"sg_sample_gradient_v1", "sg_sample_gradient_v0"}, "the gradient's colour at a time");
        n.settings = {{"version", "number", "the node's version (0: linear blend only)", ""}};
        n.select = [](const Node& nd) -> std::string_view { return nd.setting_number("version", 1) == 0 ? "sg_sample_gradient_v0" : "sg_sample_gradient_v1"; };
        k.push_back(std::move(n));
    }
    // Lighting
    {
        NodeKind n = kind("Ambient", "Ambient", "Input/Lighting", "the ambient sky, equator and ground colours (JAGE: the ambient probe in those directions)");
        n.ports = {out_port(0, "Color/Sky", V::Vector3), out_port(1, "Equator", V::Vector3), out_port(2, "Ground", V::Vector3)};
        n.requirements = kNeedsLighting;
        n.variable = [](const Node&, int port) -> std::string {
            // the ambient probe towards the sky, the horizon and the ground
            return port == 1 ? "sg_ambient_equator()" : port == 2 ? "sg_ambient_ground()" : "sg_ambient_sky()";
        };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("BakedGI", "Baked GI", "Input/Lighting", "the baked diffuse lighting at a position and normal (JAGE: the ambient probe)");
        n.ports = {bound_port(0, "Normal", V::Vector3, Binding::Normal, Space::World), out_port(1, "Out", V::Vector3), bound_port(2, "Position", V::Vector3, Binding::Position, Space::World), bound_port(3, "Static UV", V::Vector2, Binding::UV, Space::World, 1), bound_port(4, "Dynamic UV", V::Vector2, Binding::UV, Space::World, 2)};
        n.settings = {{"apply_scaling", "bool", "apply the lightmap scale and offset to the UVs", ""}};
        n.requirements = kNeedsLighting;
        n.generate = [](NodeContext& ctx) {
            // the baked diffuse light at the position and normal (JAGE: the ambient probe)
            const std::string scaling = ctx.node().setting_flag("apply_scaling", true) ? "true" : "false";
            ctx.line("float3 " + ctx.var(1) + " = sg_baked_gi(" + ctx.input(2) + ", " + ctx.input(0) + ", uint2(inputs.pixel_position), " + ctx.input(3) + ", " + ctx.input(4) + ", " + scaling + ");");
        };
        k.push_back(std::move(n));
    }
    { NodeKind n = function_kind("MainLightDirection", "Main Light Direction", "Input/Lighting", {"sg_main_light_direction"}, "the direction the main light shines"); n.requirements = kNeedsLighting; k.push_back(std::move(n)); }
    { NodeKind n = function_kind("ReflectionProbe", "Reflection Probe", "Input/Lighting", {"sg_reflection_probe"}, "the environment reflection along a reflected view direction at a mip"); n.requirements = kNeedsLighting; k.push_back(std::move(n)); }
    // Matrix
    { NodeKind n = kind("Matrix2", "Matrix 2x2", "Input/Matrix", "a constant 2x2 matrix"); n.ports = {out_port(0, "Out", V::Matrix2)}; n.variable = [](const Node&, int) { return std::string("$node"); }; n.settings = {{"rows", "json", "[[m00, m01], [m10, m11]]", ""}}; n.generate = [](NodeContext& c) { matrix_node(c, 2); }; k.push_back(std::move(n)); }
    { NodeKind n = kind("Matrix3", "Matrix 3x3", "Input/Matrix", "a constant 3x3 matrix"); n.ports = {out_port(0, "Out", V::Matrix3)}; n.variable = [](const Node&, int) { return std::string("$node"); }; n.settings = {{"rows", "json", "three rows of three", ""}}; n.generate = [](NodeContext& c) { matrix_node(c, 3); }; k.push_back(std::move(n)); }
    { NodeKind n = kind("Matrix4", "Matrix 4x4", "Input/Matrix", "a constant 4x4 matrix"); n.ports = {out_port(0, "Out", V::Matrix4)}; n.variable = [](const Node&, int) { return std::string("$node"); }; n.settings = {{"rows", "json", "four rows of four", ""}}; n.generate = [](NodeContext& c) { matrix_node(c, 4); }; k.push_back(std::move(n)); }
    {
        NodeKind n = kind("TransformationMatrix", "Transformation Matrix", "Input/Matrix", "one of the transformation matrices");
        n.ports = {out_port(0, "Out", V::Matrix4)};
        n.settings = {{"matrix", "enum", "the transformation matrix", "model,inverse_model,view,inverse_view,projection,inverse_projection,view_projection,inverse_view_projection"}};
        n.variable = [](const Node& nd, int) -> std::string {
            // the draw's and the camera's matrices under their graph names
            const std::string m = nd.setting("matrix", "model");
            if (m == "inverse_model") return "sg_matrix_world_to_object";
            if (m == "view") return "sg_matrix_world_to_view";
            if (m == "inverse_view") return "sg_matrix_view_to_world";
            if (m == "projection") return "sg_matrix_view_to_clip";
            if (m == "inverse_projection") return "sg_matrix_clip_to_view";
            if (m == "view_projection") return "sg_matrix_world_to_clip";
            if (m == "inverse_view_projection") return "sg_matrix_clip_to_world";
            return "sg_matrix_object_to_world";
        };
        k.push_back(std::move(n));
    }
    // PBR
    { NodeKind n = kind("DielectricSpecular", "Dielectric Specular", "Input/PBR", "the specular reflectance of a dielectric material"); n.ports = {out_port(0, "Out", V::Float)}; n.settings = {{"material", "enum", "the material", "common,rusted_metal,water,ice,glass,custom"}, {"range", "number", "common: the reflectance range 0 to 1", ""}, {"ior", "number", "custom: the index of refraction", ""}}; n.generate = dielectric_specular; k.push_back(std::move(n)); }
    { NodeKind n = kind("MetalReflectance", "Metal Reflectance", "Input/PBR", "the reflectance colour of a metal"); n.ports = {out_port(0, "Out", V::Vector3)}; n.settings = {{"material", "enum", "the metal", "iron,silver,aluminium,gold,copper,chromium,nickel,titanium,cobalt,platinum"}}; n.generate = metal_reflectance; k.push_back(std::move(n)); }
    // Property
    { NodeKind n = kind("Property", "Property", "Input", "a blackboard property"); n.dynamic_ports = property_ports; n.settings = {{"property", "property", "the property's id", ""}}; n.generate = property_node; k.push_back(std::move(n)); }
    // Scene
    {
        NodeKind n = kind("Camera", "Camera", "Input/Scene", "the camera's position, direction, projection and planes");
        n.ports = {out_port(0, "Position", V::Vector3), out_port(1, "Direction", V::Vector3), out_port(2, "Orthographic", V::Float), out_port(3, "Near Plane", V::Float), out_port(4, "Far Plane", V::Float), out_port(5, "Z Buffer Sign", V::Float), out_port(6, "Width", V::Float), out_port(7, "Height", V::Float)};
        n.variable = [](const Node&, int port) -> std::string {
            // position, forward, orthographic flag, near and far planes, the z buffer sign (1: graph depth runs from near to far) and the orthographic size
            static const char* const values[] = {"sg_camera_position", "sg_view_forward()", "sg_ortho_params.w", "sg_projection_params.y", "sg_projection_params.z", "1.0", "sg_ortho_params.x", "sg_ortho_params.y"};
            return port >= 0 && port < 8 ? values[port] : "sg_camera_position";
        };
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("EyeIndex", "Eye Index", "Input/Scene", {"sg_eye_index"}, "the stereo eye (JAGE renders one eye: 0)"));
    k.push_back(function_kind("Fog", "Fog", "Input/Scene", {"sg_fog"}, "the fog colour and density at a position"));
    {
        NodeKind n = kind("Object", "Object", "Input/Scene", "the object's position, scale and renderer bounds");
        n.ports = {out_port(0, "Position", V::Vector3), out_port(1, "Scale", V::Vector3), out_port(2, "World Bounds Min", V::Vector3), out_port(3, "World Bounds Max", V::Vector3), out_port(4, "Bounds Size", V::Vector3)};
        n.variable = [](const Node&, int port) -> std::string {
            // the object's world position and scale (the lengths of the model matrix's axes) and the renderer's world bounds
            switch (port) {
                case 1: return "float3(length(transpose((float3x3)sg_matrix_object_to_world)[0]), length(transpose((float3x3)sg_matrix_object_to_world)[1]), length(transpose((float3x3)sg_matrix_object_to_world)[2]))";
                case 2: return "sg_renderer_bounds_min()";
                case 3: return "sg_renderer_bounds_max()";
                case 4: return "(sg_renderer_bounds_max() - sg_renderer_bounds_min())";
                default: return "sg_object_position()";
            }
        };
        k.push_back(std::move(n));
    }
    { NodeKind n = function_kind("SceneColor", "Scene Color", "Input/Scene", {"sg_scene_color"}, "the camera opaque texture at a screen position"); n.requirements = kNeedsSceneColor; k.push_back(std::move(n)); }
    {
        NodeKind n = function_kind("SceneDepthDifference", "Scene Depth Difference", "Input/Scene", {"sg_scene_depth_difference_linear01", "sg_scene_depth_difference_raw", "sg_scene_depth_difference_eye"}, "the depth between a position and the opaque scene behind it");
        n.settings = {{"mode", "enum", "linear01, raw or eye", "linear01,raw,eye"}};
        n.requirements = kNeedsSceneDepth;
        n.select = [](const Node& nd) { return by_setting(nd, "mode", {{"linear01", "sg_scene_depth_difference_linear01"}, {"raw", "sg_scene_depth_difference_raw"}, {"eye", "sg_scene_depth_difference_eye"}}); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = function_kind("SceneDepth", "Scene Depth", "Input/Scene", {"sg_scene_depth_linear01", "sg_scene_depth_raw", "sg_scene_depth_eye"}, "the camera depth texture at a screen position");
        n.settings = {{"mode", "enum", "linear01, raw or eye", "linear01,raw,eye"}};
        n.requirements = kNeedsSceneDepth;
        n.select = [](const Node& nd) { return by_setting(nd, "mode", {{"linear01", "sg_scene_depth_linear01"}, {"raw", "sg_scene_depth_raw"}, {"eye", "sg_scene_depth_eye"}}); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("Screen", "Screen", "Input/Scene", "the render target's width and height");
        n.ports = {out_port(0, "Width", V::Float), out_port(1, "Height", V::Float)};
        n.variable = [](const Node&, int port) -> std::string { return port == 1 ? "sg_screen_params.y" : "sg_screen_params.x"; };
        k.push_back(std::move(n));
    }
    // Terrain
    {
        NodeKind n = kind("TerrainSurface", "Terrain Surface", "Input/Terrain", "the CDLOD terrain's blended layer surface, normals, specular, planar coordinates, far blend and the layers' mask occlusion");
        n.stages = StageMask::Fragment;
        n.requirements = kNeedsTerrainSurface;
        n.ports = {out_port(0, "Albedo", V::Vector3), out_port(1, "NormalWS", V::Vector3), out_port(2, "NormalTS", V::Vector3), out_port(3, "HeightNormal", V::Vector3),
                   out_port(4, "Specular", V::Float), out_port(5, "Smoothness", V::Float), out_port(6, "Metallic", V::Float), out_port(7, "PlanarUV", V::Vector2), out_port(8, "FarBlend", V::Float),
                   out_port(9, "SpecularOff", V::Float), out_port(10, "Occlusion", V::Float)};
        n.variable = [](const Node&, int port) -> std::string {
            static const char* const values[] = {"sg_terrain.albedo", "sg_terrain.normal_ws", "sg_terrain.normal_ts", "sg_terrain.height_normal",
                                                 "sg_terrain.specular", "sg_terrain.smoothness", "sg_terrain.metallic", "sg_terrain.planar_uv", "sg_terrain.far_blend",
                                                 "sg_terrain.specular_off", "sg_terrain.occlusion"};
            return port >= 0 && port < 11 ? values[port] : "sg_terrain.albedo";
        };
        k.push_back(std::move(n));
    }
    {
        auto ports_fn = [](const Node& nd, const Graph&) {
            std::vector<PortDef> p = {
                out_port(0, "Height", V::Float), out_port(1, "Albedo", V::Vector3), out_port(2, "NormalWS", V::Vector3),
                out_port(3, "Smoothness", V::Float), out_port(4, "Valid", V::Float), out_port(5, "NormalTS", V::Vector3),
                out_port(6, "HeightNormal", V::Vector3), out_port(7, "Specular", V::Float), out_port(8, "Metallic", V::Float),
                out_port(9, "PlanarUV", V::Vector2), out_port(10, "FarBlend", V::Float), out_port(11, "SpecularOff", V::Float),
                out_port(12, "Terrain", V::Float),
                bound_port(13, "Position", V::Vector3, Binding::Position, Space::World),
                in_port(14, "Reach", V::Float, 0.0f),
            };
            if (nd.setting("footprint", "pixel") == "gradient") {
                p.push_back(in_port(15, "DDX", V::Vector2, 0.0f, 0.0f));
                p.push_back(in_port(16, "DDY", V::Vector2, 0.0f, 0.0f));
            }
            p.push_back(out_port(17, "Occlusion", V::Float));
            return p;
        };
        NodeKind n = kind("TerrainSurfaceAtPosition", "Terrain Surface At Position", "Input/Terrain", "the CDLOD terrain's height, blended surface, normals and validity at a world position");
        n.stages = StageMask::All;
        n.requirements = kNeedsTerrainSample;
        n.dynamic_ports = ports_fn;
        n.ports = ports_fn(Node{}, Graph{});
        n.settings = {{"footprint", "enum", "pixel (analytic ray-plane) or gradient (explicit world xz derivatives)", "pixel,gradient"}};
        n.generate = [](NodeContext& ctx) {
            const bool grad = ctx.node().setting("footprint", "pixel") == "gradient";
            const std::string v = ctx.node_name();
            if (grad) {
                ctx.line("SGTerrainAt " + v + " = sg_terrain_surface_at_position_gradient(" + ctx.input(13) + ", " + ctx.input(14) + ", " + ctx.input(15) + ", " + ctx.input(16) + ");");
            } else {
                ctx.line("SGTerrainAt " + v + " = sg_terrain_surface_at_position(" + ctx.input(13) + ", " + ctx.input(14) + ");");
            }
            struct Field { int id; const char* type; const char* member; };
            static constexpr Field kFields[] = {
                {0, "float", "height"}, {1, "float3", "albedo"}, {2, "float3", "normal_ws"},
                {3, "float", "smoothness"}, {4, "float", "valid"}, {5, "float3", "normal_ts"},
                {6, "float3", "height_normal"}, {7, "float", "specular"}, {8, "float", "metallic"},
                {9, "float2", "planar_uv"}, {10, "float", "far_blend"}, {11, "float", "specular_off"},
                {12, "float", "terrain"}, {17, "float", "occlusion"},
            };
            const std::string& nid = ctx.node().id;
            const auto& edges = ctx.graph().edges;
            for (const Field& f : kFields) {
                const bool used = std::any_of(edges.begin(), edges.end(), [&](const Edge& e) { return e.from_node == nid && e.from_port == f.id; });
                if (used) ctx.line(std::string(f.type) + " " + ctx.var(f.id) + " = " + v + "." + f.member + ";");
            }
        };
        k.push_back(std::move(n));
    }
    // Vegetation
    {
        NodeKind n = kind("VegetationInstance", "Vegetation Instance", "Input/Vegetation", "the vegetation domain's plant: its cell's raw growth, size share, ground tint, value, ground normal, class array layers, the plant's eight values and how far a gust front lays it down");
        n.stages = StageMask::Fragment;
        n.requirements = kNeedsVegetation;
        n.ports = {out_port(0, "Growth", V::Float), out_port(1, "Size", V::Float), out_port(2, "Tint", V::Vector3), out_port(3, "Value", V::Float), out_port(4, "GroundNormal", V::Vector3),
                   out_port(5, "Layer0", V::Float), out_port(6, "Layer1", V::Float), out_port(7, "Layer2", V::Float), out_port(8, "Layer3", V::Float)};
        for (int i = 0; i < 8; ++i) n.ports.push_back(out_port(9 + i, "PlantValue" + std::to_string(i), V::Float));
        n.ports.push_back(out_port(17, "Bend", V::Float));
        n.variable = [](const Node&, int port) -> std::string {
            static const char* const values[] = {"sg_veg.growth", "sg_veg.size", "sg_veg.tint", "sg_veg.value", "sg_veg.ground_normal", "sg_veg.layers.x", "sg_veg.layers.y", "sg_veg.layers.z", "sg_veg.layers.w"};
            if (port >= 0 && port < 9) return values[port];
            static const char* const plant[] = {"sg_veg.values0.x", "sg_veg.values0.y", "sg_veg.values0.z", "sg_veg.values0.w", "sg_veg.values1.x", "sg_veg.values1.y", "sg_veg.values1.z", "sg_veg.values1.w"};
            if (port >= 9 && port < 17) return plant[port - 9];
            if (port == 17) return "sg_veg.bend";
            return "sg_veg.growth";
        };
        k.push_back(std::move(n));
    }
    // Texture
    const std::vector<SettingDef> sample_settings = {{"type", "enum", "default, or normal (sg_unpack_normal)", "default,normal"}, {"space", "enum", "normal maps: tangent or object", "tangent,object"}, {"mip_mode", "enum", "the mip sampling mode", "standard,lod,gradient,bias"}, {"global_mip_bias", "bool", "add the camera's mip bias (render.mip_bias)", ""}};
    {
        NodeKind n = kind("SampleTexture2D", "Sample Texture 2D", "Input/Texture", "a 2D texture sample with tiling, normal unpacking and the mip modes");
        n.dynamic_ports = sample2d_ports;
        n.settings = sample_settings;
        n.generate = sample_texture_2d;
        n.ports = sample2d_ports(Node{}, Graph{});
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("SampleTexture2DLOD", "Sample Texture 2D LOD", "Input/Texture", "a 2D texture sample at a mip level (any stage)");
        n.ports = rgba_outputs(StageMask::All, 5);
        n.ports.push_back(texture_in(1, "Texture", V::Texture2D)); n.ports.push_back(bound_port(2, "UV", V::Vector2, Binding::UV)); n.ports.push_back(in_port(3, "Sampler", V::SamplerState)); n.ports.push_back(in_port(4, "LOD", V::Float));
        n.settings = {{"type", "enum", "default, or normal", "default,normal"}, {"space", "enum", "tangent or object", "tangent,object"}};
        n.generate = sample_texture_2d_lod;
        k.push_back(std::move(n));
    }
    { NodeKind n = kind("SampleTexture2DArray", "Sample Texture 2D Array", "Input/Texture", "a 2D texture array sample"); n.dynamic_ports = sample2d_array_ports; n.ports = sample2d_array_ports(Node{}, Graph{}); n.settings = {{"mip_mode", "enum", "the mip sampling mode", "standard,lod,gradient,bias"}, {"global_mip_bias", "bool", "add the camera's mip bias (render.mip_bias)", ""}}; n.generate = sample_texture_2d_array; k.push_back(std::move(n)); }
    {
        NodeKind n = kind("SampleTexture3D", "Sample Texture 3D", "Input/Texture", "a 3D texture sample");
        n.dynamic_ports = [](const Node& nd, const Graph&) {
            const bool lod = nd.setting("mip_mode", "standard") == "lod";
            std::vector<PortDef> p = rgba_outputs(lod ? StageMask::All : StageMask::Fragment, 5);
            p.push_back(texture_in(1, "Texture", V::Texture3D)); p.push_back(in_port(2, "UV", V::Vector3)); p.push_back(in_port(3, "Sampler", V::SamplerState));
            if (lod) p.push_back(in_port(4, "LOD", V::Float));
            return p;
        };
        n.settings = {{"mip_mode", "enum", "standard or lod", "standard,lod"}};
        n.generate = sample_texture_3d;
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("SampleCubemap", "Sample Cubemap", "Input/Texture", "a cubemap along the reflected view direction");
        n.ports = {out_port(0, "Out", V::Vector4), texture_in(1, "Cube", V::Cubemap), bound_port(2, "ViewDir", V::Vector3, Binding::ViewDirection, Space::Object), bound_port(3, "Normal", V::Vector3, Binding::Normal, Space::Object), in_port(5, "Sampler", V::SamplerState), in_port(4, "LOD", V::Float)};
        n.generate = sample_cubemap;
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("SampleRawCubemap", "Sample Reflected Cubemap", "Input/Texture", "a cubemap along a direction");
        n.ports = {out_port(0, "Out", V::Vector4), texture_in(1, "Cube", V::Cubemap), bound_port(2, "Dir", V::Vector3, Binding::Normal, Space::World), in_port(3, "Sampler", V::SamplerState), in_port(4, "LOD", V::Float)};
        n.generate = sample_raw_cubemap;
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("GatherTexture2D", "Gather Texture 2D", "Input/Texture", "the four texels a bilinear sample reads, red channel");
        n.ports = rgba_outputs(StageMask::All, 5);
        n.ports.push_back(texture_in(1, "Texture", V::Texture2D)); n.ports.push_back(bound_port(2, "UV", V::Vector2, Binding::UV)); n.ports.push_back(in_port(3, "Sampler", V::SamplerState)); n.ports.push_back(in_port(4, "Offset", V::Vector2));
        n.generate = gather_texture_2d;
        k.push_back(std::move(n));
    }
    {
        NodeKind n = kind("CalculateLevelOfDetailTexture2D", "Calculate Level Of Detail Texture 2D", "Input/Texture", "the mip level a sample would read");
        n.ports = {out_port(0, "LOD", V::Float), texture_in(1, "Texture", V::Texture2D), bound_port(2, "UV", V::Vector2, Binding::UV), in_port(3, "Sampler", V::SamplerState)};
        n.ports[0].stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.settings = {{"clamp", "bool", "clamp to the texture's mip range", ""}};
        n.generate = calculate_lod;
        k.push_back(std::move(n));
    }
    { NodeKind n = kind("Texture2DProperties", "Texel Size", "Input/Texture", "a texture's size and texel size"); n.ports = {out_port(0, "Width", V::Float), out_port(2, "Height", V::Float), out_port(3, "Texel Width", V::Float), out_port(4, "Texel Height", V::Float), texture_in(1, "Texture", V::Texture2D)}; n.generate = texel_size; k.push_back(std::move(n)); }
    { NodeKind n = kind("SamplerState", "Sampler State", "Input/Texture", "an inline sampler state"); n.ports = {out_port(0, "Out", V::SamplerState)}; n.settings = {{"filter", "enum", "the filter", "linear,point,trilinear"}, {"wrap", "enum", "the address mode", "repeat,clamp,mirror,mirror_once"}, {"anisotropic", "enum", "the anisotropy (JAGE filters without it)", "none,x2,x4,x8,x16"}}; n.generate = sampler_state_node; k.push_back(std::move(n)); }
    { NodeKind n = kind("Texture2DAsset", "Texture 2D Asset", "Input/Texture", "a fixed 2D texture"); n.ports = {out_port(0, "Out", V::Texture2D)}; n.settings = {{"texture", "string", "the texture reference", ""}}; n.generate = [](NodeContext& c) { texture_asset(c, PropertyType::Texture2D); }; k.push_back(std::move(n)); }
    { NodeKind n = kind("Texture2DArrayAsset", "Texture 2D Array Asset", "Input/Texture", "a fixed 2D texture array"); n.ports = {out_port(0, "Out", V::Texture2DArray)}; n.settings = {{"texture", "string", "the texture reference", ""}}; n.generate = [](NodeContext& c) { texture_asset(c, PropertyType::Texture2DArray); }; k.push_back(std::move(n)); }
    { NodeKind n = kind("Texture3DAsset", "Texture 3D Asset", "Input/Texture", "a fixed 3D texture"); n.ports = {out_port(0, "Out", V::Texture3D)}; n.settings = {{"texture", "string", "the texture reference", ""}}; n.generate = [](NodeContext& c) { texture_asset(c, PropertyType::Texture3D); }; k.push_back(std::move(n)); }
    { NodeKind n = kind("CubemapAsset", "Cubemap Asset", "Input/Texture", "a fixed cubemap"); n.ports = {out_port(0, "Out", V::Cubemap)}; n.settings = {{"texture", "string", "the cubemap reference", ""}}; n.generate = [](NodeContext& c) { texture_asset(c, PropertyType::Cubemap); }; k.push_back(std::move(n)); }
    k.push_back(function_kind("SplitTextureTransform", "Split Texture Transform", "Input/Texture", {"sg_split_texture_transform"}, "a texture's tiling and offset and the texture without them"));
}

}  // namespace jage::shadergraph
