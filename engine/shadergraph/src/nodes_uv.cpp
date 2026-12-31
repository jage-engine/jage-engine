// source: tatarchuk2005, own, manual 21 "Construction of node bodies"

// UV nodes of the shader graph node library (manual chapter 21).
#include <string>

#include "jage/shadergraph/library.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;

std::string_view by_setting(const Node& n, std::string_view key, std::initializer_list<std::pair<std::string_view, std::string_view>> choices) {
    const std::string v = n.setting(key);
    for (const auto& [name, fn] : choices) if (v == name) return fn;
    return choices.begin()->second;
}
int channel_index(const Node& n, int fallback) {
    const std::string c = n.setting("channel");
    return c == "red" ? 0 : c == "green" ? 1 : c == "blue" ? 2 : c == "alpha" ? 3 : fallback;
}

void flipbook(NodeContext& ctx) {
    ctx.function("sg_flipbook", R"(float2 sg_flipbook(float2 p, float2 grid, float frame, bool2 reverseAxis)
{
    grid = max(floor(grid), 1.0);
    float row = floor(floor(frame) / grid.x);
    float2 tile = float2(floor(frame), row) - grid * float2(row, floor(row / grid.y));
    return (p + select(reverseAxis, grid - 1.0 - tile, tile)) / grid;
})");
    const auto& n = ctx.node();
    const std::string flags = std::string(n.setting_flag("invert_x", false) ? "true" : "false") + (n.setting_flag("invert_y", true) ? ", true" : ", false");
    ctx.line("float2 " + ctx.var(4) + " = sg_flipbook(" + ctx.input(0) + ", float2(" + ctx.input(1) + ", " + ctx.input(2) + "), " + ctx.input(3) + ", bool2(" + flags + "));");
}

std::string sampled_map(NodeContext& ctx, const std::string& texture, int sampler_port) {
    const auto sampler = ctx.connected(sampler_port) ? object_input(ctx, sampler_port) : texture;
    return texture + ".handle, " + sampler + ".sampler";
}

void parallax_mapping(NodeContext& ctx) {
    const std::string map = object_input(ctx, 1), uv = map + ".transformed_uv(" + ctx.input(4) + ")";
    const auto bias = float_text(static_cast<float>(ctx.node().setting_number("bias", 1)));
    const auto channel = std::to_string(channel_index(ctx.node(), 1));
    ctx.line("float2 " + ctx.var(0) + " = " + uv + " + sg_parallax_mapping_channel(" + sampled_map(ctx, map, 2) +
             ", inputs.tangent_view_direction, (" + ctx.input(3) + ") / 100.0, " + uv + ", " + channel + ", " + bias + ");");
}

void parallax_occlusion(NodeContext& ctx) {
    ctx.function("sg_parallax_occlusion_mapping", R"(float3 sg_parallax_occlusion_mapping(uint map, uint samplerId, int channel, float2 start,
    float3 ray, float2 repeatUV, float2 size, float cm, float steps, float level, float last)
{
    float rise = cm / (100.0 * max(1.0, 0.5 * (abs(repeatUV.x) + abs(repeatUV.y))));
    float2 axes = float2(length(sg_matrix_world_to_object[0].xyz), length(sg_matrix_world_to_object[2].xyz));
    float path = rise / max(ray.z, max(abs(rise), kSGFloatMin));
    float2 travel = -ray.xy * axes * repeatUV * path / max(abs(size), 1.0 / 8388608.0);
    int layers = int(clamp(steps, 1.0, 256.0));
    float2 a = float2(0.0, 1.0);
    float2 b = float2(0.0, 0.0);
    for (int i = 0; i <= layers; ++i) {
        float t = float(i) / float(layers);
        float h = sg_sample_texture2d_lod(map, samplerId, start + t * travel, level)[channel];
        b = float2(t, 1.0 - t - saturate(h));
        if (b.y <= 0.0) break;
        a = b;
    }
    float hit = lerp(a.x, b.x, a.y / max(a.y - b.y, kSGFloatMin));
    float depth = hit * saturate(1.0 + last - level);
    return float3(start + depth * travel, depth * path);
})");
    const auto map = object_input(ctx, 2), uv = map + ".transformed_uv((" + ctx.input(6) + ") * (" + ctx.input(10) + ") + " + ctx.input(11) + ")";
    const auto hit = ctx.node_name() + "_hit";
    ctx.line("float3 " + hit + " = sg_parallax_occlusion_mapping(" + sampled_map(ctx, map, 3) + ", " + std::to_string(channel_index(ctx.node(), 0)) +
             ", " + uv + ", inputs.tangent_view_direction, " + ctx.input(10) + ", " + ctx.input(12) + ", " + ctx.input(4) + ", " +
             ctx.input(5) + ", " + ctx.input(7) + ", " + ctx.input(8) + ");");
    ctx.line("float " + ctx.var(0) + " = " + hit + ".z;");
    ctx.line("float2 " + ctx.var(1) + " = " + hit + ".xy;");
}

void triplanar(NodeContext& ctx) {
    const auto& n = ctx.node();
    const bool normals = n.setting("type") == "normal";
    const std::string fn = normals ? "sg_triplanar_normal" : "sg_triplanar";
    std::string code = "float4 " + fn + R"((uint map, uint samplerId, uint flags, float3 p, float3 n, float exponent)
{
    float3 axis = abs(n);
    float dominant = max(axis.x, max(axis.y, axis.z));
    float3 w = pow(max(axis / max(dominant, kSGFloatMin), kSGFloatMin), max(0.0, exponent));
    w = dominant > 0.0 ? w / dot(w, float3(1.0)) : float3(0.0, 0.0, 1.0);
    float4 x = sg_sample_texture2d(map, samplerId, p.zy);
    float4 y = sg_sample_texture2d(map, samplerId, p.xz);
    float4 z = sg_sample_texture2d(map, samplerId, p.xy);
)";
    if (normals) code += R"(    float3 a = sg_unpack_normal(x), b = sg_unpack_normal(y), c = sg_unpack_normal(z);
    float3 slopes = float3(0.0, a.y, a.x) * w.x + float3(b.x, 0.0, b.y) * w.y + float3(c.xy, 0.0) * w.z;
    float3 relief = 1.0 + w * (abs(float3(a.z, b.z, c.z)) - 1.0);
    return float4(sg_safe_normalize(n * relief + slopes), 1.0);
})";
    else code += "    return w.x * sg_straight(x, flags) + w.y * sg_straight(y, flags) + w.z * sg_straight(z, flags);\n}";
    ctx.function(fn, code);
    const auto out = ctx.var(0), map = object_input(ctx, 1);
    ctx.line("float4 " + out + " = " + fn + "(" + sampled_map(ctx, map, 2) + ", " + map + ".flags, (" +
             ctx.input(3) + ") * (" + ctx.input(5) + "), " + ctx.input(4) + ", " + ctx.input(6) + ");");
    if (normals) {
        const auto src = transform_space_index(n.setting("input_space", "absolute_world"));
        const auto dst = transform_space_index(n.setting("normal_output_space", "tangent"));
        transform_statement(ctx, src, dst, 2, true, 2, out + ".xyz", out + ".xyz");
    }
}

std::vector<PortDef> triplanar_ports(const Node& n, const Graph&) {
    Space s = Space::AbsoluteWorld;
    (void)space_from_name(n.setting("input_space", "absolute_world"), s);
    PortDef out = out_port(0, "Out", V::Vector4);
    out.stage = StageMask::Fragment;
    PortDef tex = in_port(1, "Texture", V::Texture2D);
    if (n.setting("type", "default") == "normal") tex.texture_default = TextureDefault::NormalMap;
    return {out, tex, in_port(2, "Sampler", V::SamplerState), bound_port(3, "Position", V::Vector3, Binding::Position, s), bound_port(4, "Normal", V::Vector3, Binding::Normal, s), in_port(5, "Tile", V::Float, 1), in_port(6, "Blend", V::Float, 1)};
}

}  // namespace

void add_uv_nodes(std::vector<NodeKind>& k) {
    {
        NodeKind n;
        n.name = "Flipbook"; n.title = "Flipbook"; n.category = "UV";
        n.doc = "the UV of one tile of a flipbook sheet";
        n.ports = {bound_port(0, "UV", V::Vector2, Binding::UV), in_port(1, "Width", V::Float, 1), in_port(2, "Height", V::Float, 1), in_port(3, "Tile", V::Float), out_port(4, "Out", V::Vector2)};
        n.settings = {{"invert_x", "bool", "tiles run right to left", ""}, {"invert_y", "bool", "tiles run top to bottom", ""}};
        n.generate = flipbook;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "ParallaxMapping"; n.title = "Parallax Mapping"; n.category = "UV";
        n.doc = "UVs offset by one parallax step on a height map";
        PortDef tex = in_port(1, "Heightmap", V::Texture2D);
        tex.stage = StageMask::Fragment;
        n.ports = {out_port(0, "ParallaxUVs", V::Vector2), tex, in_port(2, "HeightmapSampler", V::SamplerState), in_port(3, "Amplitude", V::Float, 1), bound_port(4, "UVs", V::Vector2, Binding::UV)};
        for (PortDef& p : n.ports) p.stage = p.id == 2 ? StageMask::All : StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.settings = {{"channel", "enum", "the height channel", "green,red,blue,alpha"}, {"bias", "number", "added to the view's z in the parallax step: 1 (JAGE's, the offset stays within the height) unless set", ""}};
        n.generate = parallax_mapping;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "ParallaxOcclusionMapping"; n.title = "Parallax Occlusion Mapping"; n.category = "UV";
        n.doc = "UVs from a ray march through a height map, with the pixel depth offset";
        PortDef tex = in_port(2, "Heightmap", V::Texture2D);
        tex.texture_default = TextureDefault::Black;
        n.ports = {out_port(0, "PixelDepthOffset", V::Float), out_port(1, "ParallaxUVs", V::Vector2), tex, in_port(3, "HeightmapSampler", V::SamplerState), in_port(4, "Amplitude", V::Float, 1), in_port(5, "Steps", V::Float, 5),
                   bound_port(6, "UVs", V::Vector2, Binding::UV), in_port(10, "Tiling", V::Vector2, 1, 1), in_port(11, "Offset", V::Vector2), in_port(12, "PrimitiveSize", V::Vector2, 1, 1), in_port(7, "LOD", V::Float), in_port(8, "LODThreshold", V::Float)};
        for (PortDef& p : n.ports) if (p.id != 3) p.stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.settings = {{"channel", "enum", "the height channel", "red,green,blue,alpha"}};
        n.generate = parallax_occlusion;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("PolarCoordinates", "Polar Coordinates", "UV", {"sg_polar_coordinates"}, "the UV as radius and angle around a centre"));
    k.push_back(function_kind("RadialShear", "Radial Shear", "UV", {"sg_radial_shear"}, "a radial shear of the UV"));
    {
        NodeKind n = function_kind("Rotate", "Rotate", "UV", {"sg_rotate_radians", "sg_rotate_degrees"}, "the UV rotated around a centre");
        n.settings = {{"unit", "enum", "the rotation's unit", "radians,degrees"}};
        n.select = [](const Node& nd) { return by_setting(nd, "unit", {{"radians", "sg_rotate_radians"}, {"degrees", "sg_rotate_degrees"}}); };
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Spherize", "Spherize", "UV", {"sg_spherize"}, "a spherical distortion of the UV"));
    k.push_back(function_kind("TilingAndOffset", "Tiling And Offset", "UV", {"sg_tiling_and_offset"}, "UV * Tiling + Offset"));
    {
        NodeKind n;
        n.name = "Triplanar"; n.title = "Triplanar"; n.category = "UV";
        n.doc = "a texture projected along the three axes and blended by the normal";
        n.dynamic_ports = triplanar_ports;
        n.ports = triplanar_ports(Node{}, Graph{});
        n.stages = StageMask::Fragment;
        n.settings = {{"type", "enum", "default, or normal (whiteout blend of normal maps)", "default,normal"}, {"input_space", "enum", "the space of the position and normal inputs", "absolute_world,world,object,view,tangent"}, {"normal_output_space", "enum", "normal type: the output normal's space", "tangent,world,object,view,absolute_world"}};
        n.generate = triplanar;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Twirl", "Twirl", "UV", {"sg_twirl"}, "a twirl of the UV around a centre"));
}

}  // namespace jage::shadergraph
