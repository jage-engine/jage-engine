// source: mikkelsen2010, own, manual 21 "Construction of node bodies"

// Artistic nodes of the shader graph node library (manual chapter 21).
#include <algorithm>
#include <array>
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
// a weight setting [r, g, b] as a float3 literal
std::string weights(const Node& n, std::string_view key, std::array<float, 3> fallback) {
    const core::json::Value* v = n.settings.find(key);
    if (v != nullptr && v->type() == core::json::Type::Array)
        for (std::size_t i = 0; i < 3 && i < v->as_array().size(); ++i) fallback[i] = static_cast<float>(v->as_array()[i].as_double());
    return "float3(" + float_text(fallback[0]) + ", " + float_text(fallback[1]) + ", " + float_text(fallback[2]) + ")";
}
// a constant of a vector type with one value per channel
std::string per_channel(ValueType t, const std::array<std::string, 4>& v) {
    const std::uint32_t n = std::max(1u, channel_count(t));
    if (n == 1) return v[0];
    std::string out = type_text(t) + "(";
    for (std::uint32_t i = 0; i < n; ++i) out += (i > 0 ? ", " : "") + v[i];
    return out + ")";
}

void channel_mixer(NodeContext& ctx) {
    const auto& n = ctx.node();
    const auto matrix = "float3x3(" + weights(n, "red", {1, 0, 0}) + ", " + weights(n, "green", {0, 1, 0}) + ", " + weights(n, "blue", {0, 0, 1}) + ")";
    ctx.line("float3 " + ctx.var(1) + " = mul(" + matrix + ", " + ctx.input(0) + ");");
}

void invert_colors(NodeContext& ctx) {
    const auto type = ctx.type(1);
    const char* names[] = {"red", "green", "blue", "alpha"};
    std::array<std::string, 4> components;
    for (std::size_t i = 0; i < components.size(); ++i) {
        const auto value = "(" + ctx.input(0) + ")" + (channel_count(type) > 1 ? std::string(".") + "rgba"[i] : "");
        components[i] = ctx.node().setting_flag(names[i]) ? "1.0 - " + value : value;
    }
    ctx.line(type_text(type) + " " + ctx.var(1) + " = " + per_channel(type, components) + ";");
}

void fade_transition(NodeContext& ctx) {
    const auto f = "saturate(" + ctx.input(2) + ")";
    const auto bias = "(2.0 * saturate(" + ctx.input(1) + ") - 1.0)";
    ctx.line("float " + ctx.var(0) + " = saturate(" + f + " + " + bias + " * " + f + " * (1.0 - " + f + ") * max(0.0, " + ctx.input(3) + "));");
}

// the channels of the mask (bit 1 red, 2 green, 4 blue, 8 alpha) are kept, the others are zero
void channel_mask(NodeContext& ctx) {
    const ValueType t = ctx.type(1);
    const int mask = static_cast<int>(ctx.node().setting_number("mask", -1));
    const std::string in = "(" + ctx.input(0) + ")";
    static const char* const channels[] = {".x", ".y", ".z", ".w"};
    std::array<std::string, 4> v;
    for (int i = 0; i < 4; ++i) v[static_cast<std::size_t>(i)] = (mask & (1 << i)) != 0 ? in + (channel_count(t) > 1 ? channels[i] : "") : "0.0";
    if (channel_count(t) <= 1) v[0] = (mask & 15) != 0 ? in : "0.0";  // a scalar passes whenever the mask selects any channel
    ctx.line(type_text(t) + " " + ctx.var(1) + " = " + per_channel(t, v) + ";");
}

void normal_from_height(NodeContext& ctx) {
    ctx.function("sg_normal_from_height", R"(float3 sg_normal_from_height(float h, float gain, float3 p, float3 n)
{
    float3 x = ddx(p), y = ddy(p);
    float3 dual = cross(y, n);
    float area = dot(x, dual);
    float3 slope = ddx(h) * dual + ddy(h) * cross(n, x);
    return sg_safe_normalize(n * abs(area) - slope * (gain * sign(area)) + (area == 0.0 ? n : float3(0.0)));
})");
    const auto value = "sg_normal_from_height(" + ctx.input(0) + ", " + ctx.input(2) + ", inputs.world_position, inputs.world_normal)";
    const bool world = ctx.node().setting("space", "tangent") == "world";
    ctx.line("float3 " + ctx.var(1) + " = " + (world ? value : "sg_transform_world_to_tangent(" + value + ", float3x3(inputs.world_tangent, inputs.world_bitangent, inputs.world_normal))") + ";");
}

void normal_from_texture(NodeContext& ctx) {
    ctx.function("sg_normal_from_texture", R"(float3 sg_normal_from_texture(SGTexture2D map, uint samplerId, float2 uv, float offset, float gain)
{
    float2 stride = (2.0 * offset) * map.texel_size.xy;
    float base = sg_sample_texture2d(map.handle, samplerId, uv).r;
    float2 adjacent = float2(sg_sample_texture2d(map.handle, samplerId, uv + float2(stride.x, 0.0)).r,
                             sg_sample_texture2d(map.handle, samplerId, uv + float2(0.0, stride.y)).r);
    return normalize(float3((base - adjacent) * gain, 1.0));
})");
    const auto map = object_input(ctx, 0);
    const auto sampler = ctx.connected(2) ? object_input(ctx, 2) : map;
    ctx.line("float3 " + ctx.var(5) + " = sg_normal_from_texture(" + map + ", " + sampler + ".sampler, " +
             map + ".transformed_uv(" + ctx.input(1) + "), " + ctx.input(3) + ", " + ctx.input(4) + ");");
}

}  // namespace

void add_artistic_nodes(std::vector<NodeKind>& k) {
    // Adjustment
    {
        NodeKind n;
        n.name = "ChannelMixer"; n.title = "Channel Mixer"; n.category = "Artistic/Adjustment";
        n.doc = "each output channel as a weighted sum of the input channels";
        n.ports = {in_port(0, "In", V::Vector3), out_port(1, "Out", V::Vector3)};
        n.settings = {{"red", "json", "the red output's weights [r, g, b]", ""}, {"green", "json", "the green output's weights", ""}, {"blue", "json", "the blue output's weights", ""}};
        n.generate = channel_mixer;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("Contrast", "Contrast", "Artistic/Adjustment", {"sg_contrast"}, "contrast around the mid grey"));
    {
        NodeKind n = function_kind("Hue", "Hue", "Artistic/Adjustment", {"sg_hue_degrees", "sg_hue_normalized"}, "the hue shifted by an offset in degrees or normalised");
        n.settings = {{"mode", "enum", "the offset's unit", "degrees,normalized"}};
        n.select = [](const Node& nd) { return by_setting(nd, "mode", {{"degrees", "sg_hue_degrees"}, {"normalized", "sg_hue_normalized"}}); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "InvertColors"; n.title = "Invert Colors"; n.category = "Artistic/Adjustment";
        n.doc = "inverts the selected channels";
        n.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "Out", V::DynamicVector)};
        n.settings = {{"red", "bool", "invert red", ""}, {"green", "bool", "invert green", ""}, {"blue", "bool", "invert blue", ""}, {"alpha", "bool", "invert alpha", ""}};
        n.generate = invert_colors;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("ReplaceColor", "Replace Color", "Artistic/Adjustment", {"sg_replace_color"}, "replaces a colour within a range and fuzziness"));
    k.push_back(function_kind("Saturation", "Saturation", "Artistic/Adjustment", {"sg_saturation"}, "the saturation scaled around the luminance"));
    k.push_back(function_kind("WhiteBalance", "White Balance", "Artistic/Adjustment", {"sg_white_balance"}, "white balance by temperature and tint"));
    // Blend
    {
        static const std::vector<std::string_view> modes = {"sg_blend_overlay", "sg_blend_burn", "sg_blend_darken", "sg_blend_difference", "sg_blend_dodge", "sg_blend_divide", "sg_blend_exclusion", "sg_blend_hard_light", "sg_blend_hard_mix", "sg_blend_lighten", "sg_blend_linear_burn", "sg_blend_linear_dodge", "sg_blend_linear_light", "sg_blend_linear_light_add_sub", "sg_blend_multiply", "sg_blend_negation", "sg_blend_pin_light", "sg_blend_screen", "sg_blend_soft_light", "sg_blend_subtract", "sg_blend_vivid_light", "sg_blend_overwrite"};
        NodeKind n = function_kind("Blend", "Blend", "Artistic/Blend", modes, "blends Blend over Base with a mode and opacity");
        n.settings = {{"mode", "enum", "the blend mode by name (Overlay is the default)", "Overlay,Burn,Darken,Difference,Dodge,Divide,Exclusion,HardLight,HardMix,Lighten,LinearBurn,LinearDodge,LinearLight,LinearLightAddSub,Multiply,Negation,PinLight,Screen,SoftLight,Subtract,VividLight,Overwrite"}};
        n.select = [](const Node& nd) -> std::string_view {
            // the mode's function: the settings' choices and `modes` share their order
            static const std::string_view names[] = {"Overlay", "Burn", "Darken", "Difference", "Dodge", "Divide", "Exclusion", "HardLight", "HardMix", "Lighten", "LinearBurn", "LinearDodge", "LinearLight", "LinearLightAddSub", "Multiply", "Negation", "PinLight", "Screen", "SoftLight", "Subtract", "VividLight", "Overwrite"};
            const std::string m = nd.setting("mode", "Overlay");
            for (std::size_t i = 0; i < modes.size(); ++i) if (names[i] == m) return modes[i];
            return modes[0];
        };
        k.push_back(std::move(n));
    }
    // Filter
    k.push_back(function_kind("Dither", "Dither", "Artistic/Filter", {"sg_dither"}, "ordered 4x4 dithering at the screen position"));
    {
        NodeKind n;
        n.name = "FadeTransition"; n.title = "Fade Transition"; n.category = "Artistic/Filter";
        n.doc = "a fade mask from a noise value";
        n.ports = {out_port(0, "Fade", V::Float), in_port(1, "NoiseValue", V::Float, 0.5f), in_port(2, "FadeValue", V::Float, 0.5f), in_port(3, "FadeContrast", V::Float, 1)};
        for (PortDef& p : n.ports) p.stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.generate = fade_transition;
        k.push_back(std::move(n));
    }
    // Mask
    {
        NodeKind n;
        n.name = "ChannelMask"; n.title = "Channel Mask"; n.category = "Artistic/Mask";
        n.doc = "keeps the selected channels, zeroes the rest";
        n.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "Out", V::DynamicVector)};
        n.settings = {{"mask", "number", "the channel bit mask: 1 red, 2 green, 4 blue, 8 alpha, -1 every channel", ""}};
        n.generate = channel_mask;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("ColorMask", "Color Mask", "Artistic/Mask", {"sg_color_mask"}, "a mask of the pixels near a colour"));
    // Normal
    {
        NodeKind n = function_kind("NormalBlend", "Normal Blend", "Artistic/Normal", {"sg_normal_blend", "sg_normal_blend_reoriented"}, "two tangent-space normals blended (whiteout or reoriented)");
        n.settings = {{"mode", "enum", "default (whiteout) or reoriented", "default,reoriented"}};
        n.select = [](const Node& nd) { return by_setting(nd, "mode", {{"default", "sg_normal_blend"}, {"reoriented", "sg_normal_blend_reoriented"}}); };
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "NormalFromHeight"; n.title = "Normal From Height"; n.category = "Artistic/Normal";
        n.doc = "a normal from the screen-space derivatives of a height";
        n.ports = {in_port(0, "In", V::Float), in_port(2, "Strength", V::Float, 0.01f), out_port(1, "Out", V::Vector3)};
        n.ports[2].stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.settings = {{"space", "enum", "the output space", "tangent,world"}};
        n.generate = normal_from_height;
        k.push_back(std::move(n));
    }
    {
        NodeKind n;
        n.name = "NormalFromTexture"; n.title = "Normal From Texture"; n.category = "Artistic/Normal";
        n.doc = "a normal from three samples of a height texture";
        PortDef tex = in_port(0, "Texture", V::Texture2D);
        n.ports = {tex, bound_port(1, "UV", V::Vector2, Binding::UV), in_port(2, "Sampler", V::SamplerState), in_port(3, "Offset", V::Float, 0.5f), in_port(4, "Strength", V::Float, 8), out_port(5, "Out", V::Vector3)};
        n.ports[5].stage = StageMask::Fragment;
        n.stages = StageMask::Fragment;
        n.generate = normal_from_texture;
        k.push_back(std::move(n));
    }
    k.push_back(function_kind("NormalReconstructZ", "Normal Reconstruct Z", "Artistic/Normal", {"sg_normal_reconstruct_z"}, "a unit normal from its x and y"));
    k.push_back(function_kind("NormalStrength", "Normal Strength", "Artistic/Normal", {"sg_normal_strength"}, "the normal's x and y scaled"));
    {
        NodeKind n = function_kind("NormalUnpack", "Normal Unpack", "Artistic/Normal", {"sg_normal_unpack_tangent", "sg_normal_unpack_object"}, "unpacks a normal map sample");
        n.settings = {{"space", "enum", "tangent (sg_unpack_normal) or object (sg_unpack_normal_rgb)", "tangent,object"}};
        n.select = [](const Node& nd) { return by_setting(nd, "space", {{"tangent", "sg_normal_unpack_tangent"}, {"object", "sg_normal_unpack_object"}}); };
        k.push_back(std::move(n));
    }
    // Utility
    {
        static const std::vector<std::string_view> conversions = {"sg_colorspace_rgb_to_rgb", "sg_colorspace_rgb_to_linear", "sg_colorspace_rgb_to_hsv", "sg_colorspace_linear_to_rgb", "sg_colorspace_linear_to_linear", "sg_colorspace_linear_to_hsv", "sg_colorspace_hsv_to_rgb", "sg_colorspace_hsv_to_linear", "sg_colorspace_hsv_to_hsv"};
        NodeKind n = function_kind("ColorspaceConversion", "Colorspace Conversion", "Artistic/Utility", conversions, "converts between RGB, linear and HSV");
        n.settings = {{"from", "enum", "the input's colour space", "RGB,Linear,HSV"}, {"to", "enum", "the output's colour space", "RGB,Linear,HSV"}};
        n.select = [](const Node& nd) -> std::string_view {
            // `conversions` runs from RGB, Linear, HSV and to them in that order
            auto index = [](const std::string& space) -> std::size_t { return space == "Linear" ? 1 : space == "HSV" ? 2 : 0; };
            return conversions[index(nd.setting("from", "RGB")) * 3 + index(nd.setting("to", "RGB"))];
        };
        k.push_back(std::move(n));
    }
}

}  // namespace jage::shadergraph
