// source: perlin2002, worley1996, own, manual 21 "Node library"

// source: perlin2002, worley1996, own, manual 21 "Node library"
#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

// source: jarzynski2020, xxhash-spec, own, manual 21 "Noise hashes"
bool fast_hash(const Node& n) {
    return n.setting("hash", "deterministic") == "legacy";
}

// Perlin's gradient noise with a quintic fade.
void gradient_noise(NodeContext& ctx) {
    const bool fast = fast_hash(ctx.node());
    const std::string name = fast ? "sg_gradient_noise_fast" : "sg_gradient_noise";
    ctx.function(name + "_gradient", "float2 " + name + "_gradient(float h)\n{\n"
                 "    return normalize(float2(h - floor(h + 0.5), abs(h) - 0.5));\n}");
    ctx.function(name, "float " + name + "(float2 p)\n{\n"
                 "    float4 h = sg_noise_corners(floor(p), " + (fast ? "true" : "false") + ");\n    float2 f = frac(p);\n"
                 "    float d00 = dot(" + name + "_gradient(h.x), f);\n"
                 "    float d10 = dot(" + name + "_gradient(h.y), f - float2(1.0, 0.0));\n"
                 "    float d01 = dot(" + name + "_gradient(h.z), f - float2(0.0, 1.0));\n"
                 "    float d11 = dot(" + name + "_gradient(h.w), f - float2(1.0, 1.0));\n"
                 "    float2 w = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);\n"
                 "    return lerp(lerp(d00, d10, w.x), lerp(d01, d11, w.x), w.y) + 0.5;\n}");
    ctx.line("float " + ctx.var(2) + " = " + name + "(" + ctx.input(0) + " * " + ctx.input(1) + ");");
}
// Value noise with a smoothstep fade over three octaves.
void simple_noise(NodeContext& ctx) {
    const bool fast = fast_hash(ctx.node());
    const std::string name = fast ? "sg_simple_noise_fast" : "sg_simple_noise";
    ctx.function(name + "_value", "float " + name + "_value(float2 p)\n{\n"
                 "    float4 h = sg_noise_corners(floor(p), " + (fast ? "true" : "false") + ");\n"
                 "    float2 f = frac(p);\n    f = f * f * (3.0 - 2.0 * f);\n"
                 "    return lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y);\n}");
    ctx.function(name, "float " + name + "(float2 uv, float scale)\n{\n    float sum = 0.0;\n"
                 "    for (int octave = 0; octave < 3; ++octave)\n    {\n"
                 "        float frequency = exp2(float(octave));\n"
                 "        sum += " + name + "_value(uv * scale / frequency) * exp2(float(octave) - 3.0);\n    }\n    return sum;\n}");
    ctx.line("float " + ctx.var(2) + " = " + name + "(" + ctx.input(0) + ", " + ctx.input(1) + ");");
}
// Worley's 3 x 3 neighbourhood, first feature in row order on a tie.
void voronoi(NodeContext& ctx) {
    const bool fast = fast_hash(ctx.node());
    const std::string name = fast ? "sg_voronoi_fast" : "sg_voronoi";
    ctx.function(name, "void " + name + "(float2 uv, float angle, float density, out float Out, out float Cells)\n{\n"
                 "    float2 cell = floor(uv * density);\n    float2 f = frac(uv * density);\n"
                 "    Out = 8.0;\n    Cells = 0.0;\n"
                 "    for (int y = -1; y <= 1; ++y)\n    {\n"
                 "        float3 a, b;\n        sg_noise_row(cell, y, " + (fast ? "true" : "false") + ", a, b);\n"
                 "        float3 feature = 0.5 * sin(b * angle) + 0.5;\n"
                 "        float3 dx = float3(-1.0, 0.0, 1.0) + feature - f.x;\n"
                 "        float3 dy = float(y) + (0.5 * cos(a * angle) + 0.5) - f.y;\n"
                 "        float3 d = sqrt(dx * dx + dy * dy);\n"
                 "        float nearest = min(d.x, min(d.y, d.z));\n"
                 "        if (nearest < Out)\n        {\n            Out = nearest;\n"
                 "            Cells = d.x == nearest ? feature.x : (d.y == nearest ? feature.y : feature.z);\n        }\n    }\n}");
    ctx.line("float " + ctx.var(3) + ";");
    ctx.line("float " + ctx.var(4) + ";");
    ctx.line(name + "(" + ctx.input(0) + ", " + ctx.input(1) + ", " + ctx.input(2) + ", " + ctx.var(3) + ", " + ctx.var(4) + ");");
}

// The texture through Voronoi cells with a random offset and turn (manual 21, "Stochastic Sample"; manual 15, "Stochastic sampling")
std::vector<PortDef> stochastic_ports(const Node& n, const Graph&) {
    std::vector<PortDef> p = {out_port(0, "RGBA", V::Vector4), out_port(4, "R", V::Float), out_port(5, "G", V::Float), out_port(6, "B", V::Float), out_port(7, "A", V::Float)};
    for (PortDef& d : p) d.stage = StageMask::Fragment;
    PortDef texture = in_port(1, "Texture", V::Texture2D);
    texture.texture_default = n.setting("type", "default") == "normal" ? TextureDefault::NormalMap : TextureDefault::White;
    p.push_back(texture);
    p.push_back(bound_port(2, "UV", V::Vector2, Binding::UV));
    p.push_back(in_port(3, "Sampler", V::SamplerState));
    p.push_back(in_port(8, "Band", V::Float, 0.15f));
    p.push_back(in_port(9, "Jitter", V::Float, 0.85f));
    p.push_back(in_port(10, "Scale", V::Float, 1.0f));
    if (n.setting("mean", "mip") == "input") p.push_back(in_port(11, "Mean", V::Vector4, 0.5f, 0.5f, 0.5f, 1.0f));
    return p;
}
void stochastic_sample(NodeContext& ctx) {
    const Node& n = ctx.node();
    const std::string tex = object_input(ctx, 1), v = ctx.var(0);
    const std::string sampler = (ctx.connected(3) ? object_input(ctx, 3) : tex) + ".sampler";
    const std::string rotation = n.setting("rotation", "free");
    const std::string mode = rotation == "none" ? "2u" : rotation == "quarter" ? "1u" : "0u";
    const bool normal = n.setting("type", "default") == "normal";
    const std::string mean = n.setting("mean", "mip") == "input" ? ctx.input(11) : std::string("float4(0.0, 0.0, 0.0, -1.0)");
    const std::string uv = tex + ".transformed_uv(" + ctx.input(2) + ")";
    ctx.sheet_sample(tex, uv);
    const std::string raw = "sg_stochastic_sample(" + tex + ".handle, " + sampler + ", " + uv + ", " + mode + ", " + ctx.input(8) + ", " +
                            ctx.input(9) + ", " + ctx.input(10) + ", " + mean + ", " + (normal ? "true" : "false") + ")";
    ctx.line("float4 " + v + " = " + (normal ? raw : "sg_straight(" + raw + ", " + tex + ".flags)") + ";");
    static const char* const channels[] = {"r", "g", "b", "a"};
    for (int i = 0; i < 4; ++i) ctx.line("float " + ctx.var(4 + i) + " = " + v + "." + channels[i] + ";");
}

std::string_view by_setting(const Node& n, std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> choices) {
    const std::string v = n.setting(key);
    for (const auto& [name, fn] : choices) if (v == name) return fn;
    return choices.begin()->second;
}

}  // namespace

void add_procedural_nodes(std::vector<NodeKind>& k) {
    k.push_back(function_kind("Checkerboard", "Checkerboard", "Procedural", {"sg_checkerboard"}, "an anti-aliased checkerboard of two colours"));
    const std::vector<SettingDef> hash = {{"hash", "enum", "deterministic folds high bits into low bits, legacy skips the fold", "deterministic,legacy"}};
    {
        NodeKind n;
        n.name = "GradientNoise"; n.title = "Gradient Noise"; n.category = "Procedural/Noise";
        n.doc = "Perlin-style gradient noise";
        n.ports = {bound_port(0, "UV", V::Vector2, Binding::UV), in_port(1, "Scale", V::Float, 10), out_port(2, "Out", V::Float)};
        n.settings = hash;
        n.generate = gradient_noise;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Noise"; n.title = "Simple Noise"; n.category = "Procedural/Noise";
        n.doc = "value noise in three octaves";
        n.ports = {bound_port(0, "UV", V::Vector2, Binding::UV), in_port(1, "Scale", V::Float, 500), out_port(2, "Out", V::Float)};
        n.settings = hash;
        n.generate = simple_noise;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "Voronoi"; n.title = "Voronoi"; n.category = "Procedural/Noise";
        n.doc = "Voronoi (Worley) noise: the distance and the cell value";
        n.ports = {bound_port(0, "UV", V::Vector2, Binding::UV), in_port(1, "AngleOffset", V::Float, 2), in_port(2, "CellDensity", V::Float, 5), out_port(3, "Out", V::Float), out_port(4, "Cells", V::Float)};
        n.settings = hash;
        n.generate = voronoi;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "StochasticSample"; n.title = "Stochastic Sample"; n.category = "Procedural/Texture";
        n.doc = "a 2D texture through Voronoi cells with a random offset and rotation, blended around its mean: tiling without visible repeats";
        n.dynamic_ports = stochastic_ports;
        n.ports = stochastic_ports(Node{}, Graph{});
        n.settings = {{"rotation", "enum", "the cells' rotation: any angle, quarter turns or none", "free,quarter,none"},
                      {"type", "enum", "default, or normal (each read unpacked and turned with its cell)", "default,normal"},
                      {"mean", "enum", "the blend's centre, for a normal map the lean taken out of every cell: the texture's last mip level (a texture of one level mixes plainly; give it the Mean input) or the Mean input", "mip,input"}};
        n.stages = StageMask::Fragment;
        n.generate = stochastic_sample;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Ellipse", "Ellipse", "Procedural/Shape", {"sg_ellipse"}, "an anti-aliased ellipse"));
    k.push_back(function_kind("Polygon", "Polygon", "Procedural/Shape", {"sg_polygon"}, "an anti-aliased regular polygon"));
    {
        NodeKind n = function_kind("Rectangle", "Rectangle", "Procedural/Shape", {"sg_rectangle_fastest", "sg_rectangle_nicest"}, "an anti-aliased rectangle");
        n.settings = {{"clamp", "enum", "the clamp mode", "fastest,nicest"}};
        n.select = [](const Node& nd) { return by_setting(nd, "clamp", {{"fastest", "sg_rectangle_fastest"}, {"nicest", "sg_rectangle_nicest"}}); };
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("RoundedPolygon", "Rounded Polygon", "Procedural/Shape", {"sg_rounded_polygon"}, "a regular polygon with rounded corners"));
    k.push_back(function_kind("RoundedRectangle", "Rounded Rectangle", "Procedural/Shape", {"sg_rounded_rectangle"}, "a rectangle with rounded corners"));
}

}  // namespace jage::shadergraph
