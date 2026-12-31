// source: cie2019, cie2020, w3c2026, w3c2024, barrebrisebois2012, own, manual 21 "Construction of node bodies"

// JAGE's node functions (manual 21, "Node functions").
#include <algorithm>
#include <cctype>

#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/planck.hpp"

namespace jage::shadergraph {
namespace {

using V = ValueType;
using S = FunctionSlot;

S in(int id, std::string_view name, V type, float x = 0, float y = 0, float z = 0, float w = 0) { return S{.id = id, .name = name, .type = type, .value = {x, y, z, w}}; }
S out(int id, std::string_view name, V type, StageMask stage = StageMask::All) { return S{.id = id, .name = name, .type = type, .output = true, .stage = stage}; }
S colour(S s) { s.color = true; return s; }
S bound(int id, std::string_view name, V type, Binding binding, Space space = Space::World, bool hidden = false) { return S{.id = id, .name = name, .type = type, .binding = binding, .space = space, .hidden = hidden}; }
S screen(int id, std::string_view name, V type) { return bound(id, name, type, Binding::ScreenPosition); }
S uv(int id) { return bound(id, "UV", V::Vector2, Binding::UV); }

constexpr V F = V::Float, V2 = V::Vector2, V3 = V::Vector3, V4 = V::Vector4, B = V::Boolean, DV = V::DynamicVector, DM = V::DynamicMatrix;

// One-input and two-input functions of the dynamic vector type.
NodeFunction unary(std::string_view name, std::string_view body, float default_in = 0) {
    return {name, {in(0, "In", DV, default_in, default_in, default_in, default_in), out(1, "Out", DV)}, body};
}
NodeFunction binary(std::string_view name, std::string_view body, float default_a, float default_b) {
    return {name, {in(0, "A", DV, default_a, default_a, default_a, default_a), in(1, "B", DV, default_b, default_b, default_b, default_b), out(2, "Out", DV)}, body};
}
// Blend: Out = lerp(Base, r, Opacity) with the mode's result r.
NodeFunction blend(std::string_view name, std::string_view body) {
    return {name, {in(0, "Base", DV), in(1, "Blend", DV), in(3, "Opacity", F, 1, 1, 1, 1), out(2, "Out", DV)}, body};
}
NodeFunction colour_conversion(std::string_view name, std::string_view body) {
    return {name, {in(0, "In", V3), out(1, "Out", V3)}, body};
}
NodeFunction comparison(std::string_view name, std::string_view body) {
    return {name, {in(0, "A", F), in(1, "B", F), out(2, "Out", B)}, body};
}

std::string blackbody_body() {
    std::string code = "{\n    static const float3 filters[98] = {\n";
    for (const auto& sample : detail::kCct) {
        const auto channel = [](double x) { return float_text(static_cast<float>(x)); };
        code += "        float3(" + channel(sample.r) + ", " + channel(sample.g) + ", " + channel(sample.b) + "),\n";
    }
    code.resize(code.size() - 2);
    return code + R"(
    };
    float row = clamp(100.0 - 100000.0 / max(Temperature, 1000.0), 0.0, 97.0);
    int left = min(int(row), 96);
    Out = saturate(Temperature / 1000.0) * lerp(filters[left], filters[left + 1], row - float(left));
})";
}

std::string hue_body(std::string_view rgb, std::string_view shift) {
    std::string code = "{\n    float3 c = " + std::string(rgb) + R"(;
    float top = max(max(c.x, c.y), c.z);
    float bottom = min(min(c.x, c.y), c.z);
    float span = top - bottom;
    float sector = top == c.x ? 0.0 : (top == c.y ? 2.0 : 4.0);
    float delta = top == c.x ? c.y - c.z : (top == c.y ? c.z - c.x : c.x - c.y);
    float turns = (sector + delta / (span > 0.0 ? span : 1.0)) / 6.0;
)";
    if (shift.empty()) return code + "    Out = float3(frac(turns), top == 0.0 ? 0.0 : span / top, top);\n}";
    return code + "    float h = frac(turns + " + std::string(shift) + R"() * 6.0;
    float3 primary = saturate(float3(abs(h - 3.0) - 1.0, 2.0 - abs(h - 2.0), 2.0 - abs(h - 4.0)));
    Out = bottom + primary * span;
})";
}

std::string from_hsv_body(bool linear) {
    std::string code = R"({
    float sector = frac(In.x) * 6.0;
    float3 loss = saturate(float3(2.0 - abs(sector - 3.0), abs(sector - 2.0) - 1.0, abs(sector - 4.0) - 1.0));
    float3 rgb = In.z * (1.0 - loss * In.y);
)";
    return code + (linear ? "    Out = sg_srgb_to_linear(rgb);\n}" : "    Out = rgb;\n}");
}

std::string gradient_body(bool encoded) {
    std::string code = R"({
    int last = max(Gradient.color_count - 1, 0);
    int right = 0;
    while (right < last && Gradient.colors[right].w < Time) ++right;
    float4 a = Gradient.colors[max(right - 1, 0)];
    float4 b = Gradient.colors[right];
    float t = b.w > a.w ? saturate((Time - a.w) / (b.w - a.w)) : 1.0;
    int end = max(Gradient.alpha_count - 1, 0);
    int next = 0;
    while (next < end && Gradient.alphas[next].y < Time) ++next;
    float2 l = Gradient.alphas[max(next - 1, 0)];
    float2 r = Gradient.alphas[next];
    float u = r.y > l.y ? saturate((Time - l.y) / (r.y - l.y)) : 1.0;
    if (Gradient.type == 1) {
        t = t > 0.0 ? 1.0 : 0.0;
        u = u > 0.0 ? 1.0 : 0.0;
    }
    Out.a = lerp(l.x, r.x, u);
)";
    if (encoded) return code + "    Out.rgb = lerp(sg_srgb_to_linear(a.rgb), sg_srgb_to_linear(b.rgb), t);\n}";
    return code + R"(    if (Gradient.type == 2)
        Out.rgb = sg_oklab_to_linear(lerp(sg_linear_to_oklab(a.rgb), sg_linear_to_oklab(b.rgb), t));
    else
        Out.rgb = lerp(a.rgb, b.rgb, t);
})";
}

std::string rotate_body(bool axis, bool degrees) {
    const std::string start = std::string("{\n    float angle = ") + (degrees ? "radians(Rotation)" : "Rotation") + ";\n";
    if (axis) return start + R"(    float3 n = sg_safe_normalize(Axis);
    float3 sideways = cross(n, In);
    Out = In + sin(angle) * sideways + (1.0 - cos(angle)) * cross(n, sideways);
})";
    return start + R"(    float2 p = UV - Center;
    Out = Center + cos(angle) * p + sin(angle) * float2(p.y, -p.x);
})";
}

std::string view_body(std::string_view expression) {
    return std::string(R"({
    float3 ray = sg_camera_position - WorldSpacePosition;
    float3 back = sg_matrix_world_to_view[2].xyz;
    float3 view = sg_is_perspective() ? ray : back * dot(ray, back);
    Out = )") + std::string(expression) + ";\n}";
}

std::string wave_body(std::string_view hash, std::uint32_t width) {
    std::string body = R"({
    $vector left = floor(In);
    $vector noise;
)";
    for (std::uint32_t i = 0; i < width; ++i) {
        const std::string lane = width == 1 ? "" : std::string(".") + "xyzw"[i];
        const std::string sample = std::string(hash) + "(float2(left" + lane;
        body += "    {\n        float a, b;\n        " + sample + ", 0.0), a);\n        " + sample + " + 1.0, 0.0), b);\n" +
                "        noise" + lane + " = lerp(a, b, frac(In" + lane + "));\n    }\n";
    }
    return body + "    Out = sin(In) + MinMax.x + (MinMax.y - MinMax.x) * noise;\n}";
}

const std::vector<NodeFunction>& table() {
    static const std::string blackbody = blackbody_body();
    static const std::string degrees = hue_body("In", "Offset / 360.0"), turns = hue_body("In", "Offset");
    static const std::string hsv = hue_body("In", ""), linear_hsv = hue_body("sg_linear_to_srgb(In)", "");
    static const std::string rgb = from_hsv_body(false), linear = from_hsv_body(true);
    static const std::string gradient0 = gradient_body(true), gradient1 = gradient_body(false);
    static const std::string axis_rad = rotate_body(true, false), axis_deg = rotate_body(true, true);
    static const std::string uv_rad = rotate_body(false, false), uv_deg = rotate_body(false, true);
    static const std::string world_ray = view_body("view"), object_ray = view_body("sg_transform_world_to_object_dir(view, false)");
    static const std::string tangent_ray = view_body("mul(float3x3(WorldSpaceTangent, WorldSpaceBitangent, WorldSpaceNormal), view)");
    static const std::vector<NodeFunction> functions = {
        // ---- Artistic: adjustment ---------------------------------------------------------------
        {"sg_contrast", {in(0, "In", V3), in(1, "Contrast", F, 1, 1, 1, 1), out(2, "Out", V3)},
         "{\n    Out = lerp(sg_srgb_to_linear(0.5).xxx, In, Contrast);\n}"},
        {"sg_hue_degrees", {in(0, "In", V3), in(1, "Offset", F), out(2, "Out", V3)},
         degrees},
        {"sg_hue_normalized", {in(0, "In", V3), in(1, "Offset", F, 0.5f, 0.5f, 0.5f, 0.5f), out(2, "Out", V3)},
         turns},
        {"sg_replace_color", {in(0, "In", V3), colour(in(1, "From", V3)), colour(in(2, "To", V3)), in(3, "Range", F), in(5, "Fuzziness", F), out(4, "Out", V3)},
         R"({
    float outside = length(In - From) - Range;
    float coverage = Fuzziness > 0.0 ? saturate(1.0 - outside / Fuzziness) : step(outside, 0.0);
    Out = lerp(In, To, coverage);
})"},
        {"sg_saturation", {in(0, "In", V3), in(1, "Saturation", F, 1, 1, 1, 1), out(2, "Out", V3)},
         "{\n    Out = lerp(float3(dot(In, float3(0.212639006, 0.715168679, 0.0721923154))), In, Saturation);\n}"},
        {"sg_white_balance", {in(0, "In", V3), in(1, "Temperature", F), in(2, "Tint", F), out(3, "Out", V3)},
         R"({
    float2 control = clamp(float2(Temperature, Tint) / 100.0, -1.0, 1.0);
    float y = 0.3290 + dot(control, float2(0.0295, -0.0330));
    float3 shift = control.x * float3(0.0209415235, -0.00691534188, -0.0892256791)
                 + control.y * float3(0.0511110337, -0.0424951973, 0.0394340842);
    float3 response = mul(float3x3(0.422658041, 0.491356641, 0.0273644971,
                                   0.055690800, 0.961556208, 0.0231893749,
                                   0.0213792411, 0.0876439216, 0.980743433), In);
    Out = In + mul(float3x3(2.53844797, -1.29348257, -0.0402432469,
                           -0.146000365, 1.11662241, -0.0223285197,
                           -0.0422883757, -0.0715900700, 1.02250731), response * (shift / y));
})"},

        // ---- Artistic: blend (every mode mixes its result over Base by Opacity) -----------
        blend("sg_blend_burn", "{\n    Out = lerp(Base, 1.0 - (1.0 - Blend) / max(Base, 1.0 / 65504.0), Opacity);\n}"),
        blend("sg_blend_darken", "{\n    Out = lerp(Base, min(Base, Blend), Opacity);\n}"),
        blend("sg_blend_difference", "{\n    Out = lerp(Base, abs(Base - Blend), Opacity);\n}"),
        blend("sg_blend_dodge", "{\n    Out = lerp(Base, Base / max(1.0 - Blend, 1.0 / 65504.0), Opacity);\n}"),
        blend("sg_blend_divide", "{\n    Out = lerp(Base, Base / max(Blend, 1.0 / 65504.0), Opacity);\n}"),
        blend("sg_blend_exclusion", "{\n    Out = lerp(Base, Base + Blend * (1.0 - 2.0 * Base), Opacity);\n}"),
        blend("sg_blend_hard_light", "{\n    Out = lerp(Base, select(Blend <= 0.5, 2.0 * Blend * Base, Base + (2.0 * Blend - 1.0) * (1.0 - Base)), Opacity);\n}"),
        blend("sg_blend_hard_mix", "{\n    Out = lerp(Base, step(1.0, Base + Blend), Opacity);\n}"),
        blend("sg_blend_lighten", "{\n    Out = lerp(Base, max(Base, Blend), Opacity);\n}"),
        blend("sg_blend_linear_burn", "{\n    Out = lerp(Base, Base + Blend - 1.0, Opacity);\n}"),
        blend("sg_blend_linear_dodge", "{\n    Out = lerp(Base, Base + Blend, Opacity);\n}"),
        blend("sg_blend_linear_light", "{\n    Out = lerp(Base, saturate(Base + 2.0 * (Blend - 0.5)), Opacity);\n}"),
        blend("sg_blend_linear_light_add_sub", "{\n    Out = lerp(Base, Blend + 2.0 * (Base - 0.5), Opacity);\n}"),
        blend("sg_blend_multiply", "{\n    Out = lerp(Base, Base * Blend, Opacity);\n}"),
        blend("sg_blend_negation", "{\n    Out = lerp(Base, 1.0 - abs((Base + Blend) - 1.0), Opacity);\n}"),
        blend("sg_blend_screen", "{\n    Out = lerp(Base, Base + (1.0 - Base) * Blend, Opacity);\n}"),
        blend("sg_blend_overlay", "{\n    Out = lerp(Base, select(Base <= 0.5, 2.0 * Base * Blend, Blend + (2.0 * Base - 1.0) * (1.0 - Blend)), Opacity);\n}"),
        blend("sg_blend_pin_light", "{\n    Out = lerp(Base, select(Blend < 0.5, min(Blend, Base + Base), max(Blend, Base + Base - 1.0)), Opacity);\n}"),
        blend("sg_blend_soft_light", "{\n    Out = lerp(Base, Base + abs(2.0 * Blend - 1.0) * (select(Blend < 0.5, Base * Base, sqrt(max(Base, 0.0))) - Base), Opacity);\n}"),
        blend("sg_blend_vivid_light", "{\n    Out = lerp(Base, select(Base < 0.5, 1.0 - (1.0 - Blend) / max(2.0 * Base, 1.0 / 65504.0), Blend / max(2.0 - 2.0 * Base, 1.0 / 65504.0)), Opacity);\n}"),
        blend("sg_blend_subtract", "{\n    Out = lerp(Base, Base - Blend, Opacity);\n}"),
        blend("sg_blend_overwrite", "{\n    Out = lerp(Base, Blend, Opacity);\n}"),

        // ---- Artistic: filter and mask ----------------------------
        {"sg_dither", {in(0, "In", DV), screen(1, "ScreenPosition", V2), out(2, "Out", DV)},
         R"({
    uint2 p = uint2(ScreenPosition * sg_screen_params.xy);
    uint pair = p.x ^ p.y;
    uint rank = (pair & 1u) * 8u + (p.x & 1u) * 4u + (pair & 2u) + ((p.x >> 1u) & 1u);
    Out = In - float(rank + 1u) / 17.0;
})"},
        {"sg_color_mask", {in(0, "In", V3), colour(in(1, "MaskColor", V3)), in(2, "Range", F), in(4, "Fuzziness", F), out(3, "Out", F)},
         R"({
    float outside = length(In - MaskColor) - Range;
    float coverage = Fuzziness > 0.0 ? saturate(1.0 - outside / Fuzziness) : step(outside, 0.0);
    Out = coverage;
})"},

        // ---- Artistic: normal --------------------------------------------------------------------------
        {"sg_normal_blend", {in(0, "A", V3, 0, 0, 1, 0), in(1, "B", V3, 0, 0, 1, 0), out(2, "Out", V3)},
         "{\n    Out = sg_safe_normalize(float3(A.xy + B.xy, A.z * B.z));\n}"},
        {"sg_normal_blend_reoriented", {in(0, "A", V3, 0, 0, 1, 0), in(1, "B", V3, 0, 0, 1, 0), out(2, "Out", V3)},
         R"({
    float alignment = dot(A.xy, B.xy);
    float2 tilt = B.xy + A.xy * (B.z - alignment / max(1.0 + A.z, kSGFloatMin));
    Out = A.z <= -1.0 ? float3(B.x, -B.y, -B.z) : float3(tilt, A.z * B.z - alignment);
})"},
        {"sg_normal_reconstruct_z", {in(0, "In", V2), out(2, "Out", V3)},
         "{\n    Out = normalize(float3(In, sqrt(saturate(1.0 - dot(In, In)))));\n}"},
        {"sg_normal_strength", {in(0, "In", V3, 0, 0, 1, 0), in(1, "Strength", F, 1, 1, 1, 1), out(2, "Out", V3)},
         "{\n    Out = float3(In.xy * Strength, 1.0 + saturate(Strength) * (In.z - 1.0));\n}"},
        {"sg_normal_unpack_tangent", {in(0, "In", V4), out(1, "Out", V3)}, "{\n    Out = sg_unpack_normal(In);\n}"},
        {"sg_normal_unpack_object", {in(0, "In", V4), out(1, "Out", V3)}, "{\n    Out = In.rgb * 2.0 - 1.0;\n}"},

        // ---- Artistic: colour space conversion ------------------
        colour_conversion("sg_colorspace_rgb_to_rgb", "{\n    Out = In;\n}"),
        colour_conversion("sg_colorspace_rgb_to_linear", "{\n    Out = sg_srgb_to_linear(In);\n}"),
        colour_conversion("sg_colorspace_rgb_to_hsv", hsv),
        colour_conversion("sg_colorspace_linear_to_rgb", "{\n    Out = sg_linear_to_srgb(In);\n}"),
        colour_conversion("sg_colorspace_linear_to_linear", "{\n    Out = In;\n}"),
        colour_conversion("sg_colorspace_linear_to_hsv", linear_hsv),
        colour_conversion("sg_colorspace_hsv_to_rgb", rgb),
        colour_conversion("sg_colorspace_hsv_to_linear", linear),
        colour_conversion("sg_colorspace_hsv_to_hsv", "{\n    Out = In;\n}"),

        // ---- Channel ----------------------------------------------------------------------------------
        {"sg_combine", {in(0, "R", F), in(1, "G", F), in(2, "B", F), in(3, "A", F), out(4, "RGBA", V4), out(5, "RGB", V3), out(6, "RG", V2)},
         "{\n    RGBA = float4(R, G, B, A);\n    RGB = float3(R, G, B);\n    RG = float2(R, G);\n}"},

        // ---- Input: geometry, gradient, lighting, scene ---------------------------------------------------
        {"sg_view_vector_object", {bound(3, "WorldSpacePosition", V3, Binding::Position, Space::World, true), out(0, "Out", V3)},
         object_ray},
        {"sg_view_vector_view", {bound(2, "ViewSpacePosition", V3, Binding::Position, Space::View, true), out(0, "Out", V3)},
         "{\n    Out = -float3(sg_is_perspective() ? ViewSpacePosition.xy : float2(0.0), ViewSpacePosition.z);\n}"},
        {"sg_view_vector_world", {bound(3, "WorldSpacePosition", V3, Binding::Position, Space::World, true), out(0, "Out", V3)},
         world_ray},
        {"sg_view_vector_tangent",
         {bound(3, "WorldSpacePosition", V3, Binding::Position, Space::World, true), bound(4, "WorldSpaceTangent", V3, Binding::Tangent, Space::World, true),
          bound(5, "WorldSpaceBitangent", V3, Binding::Bitangent, Space::World, true), bound(6, "WorldSpaceNormal", V3, Binding::Normal, Space::World, true), out(0, "Out", V3)},
         tangent_ray},
        {"sg_blackbody", {in(0, "Temperature", F, 512, 512, 512, 512), out(1, "Out", V3)},
         blackbody},
        {"sg_sample_gradient_v0", {in(0, "Gradient", V::Gradient), in(1, "Time", F), out(2, "Out", V4)},
         gradient0},
        {"sg_sample_gradient_v1", {in(0, "Gradient", V::Gradient), in(1, "Time", F), out(2, "Out", V4)},
         gradient1},
        {"sg_main_light_direction", {out(0, "Direction", V3)}, "{\n    Direction = sg_main_light_forward();\n}"},
        {"sg_reflection_probe", {bound(0, "ViewDir", V3, Binding::ViewDirection, Space::Object), bound(1, "Normal", V3, Binding::Normal, Space::Object), in(2, "LOD", F), out(3, "Out", V3)},
         "{\n    Out = sg_reflection_probe_sample(ViewDir, Normal, LOD);\n}"},
        {"sg_eye_index", {out(0, "Out", F)}, "{\n    Out = float(sg_stereo_eye);\n}"},
        {"sg_fog", {bound(2, "Position", V3, Binding::Position, Space::Object), out(0, "Color", V4), out(1, "Density", F)},
         "{\n    sg_fog_color_density(Position, Color, Density);\n}"},
        {"sg_scene_color", {screen(0, "UV", V4), out(1, "Out", V3, StageMask::Fragment)}, "{\n    Out = sg_sample_scene_color(UV.xy);\n}"},
        {"sg_scene_depth_difference_linear01",
         {out(0, "Out", F, StageMask::Fragment), screen(1, "SceneUV", V2), bound(2, "PositionVS", V2, Binding::Position, Space::View)},
         R"({
    float eye = length(PositionVS);
    float fraction = (eye - sg_projection_params.y) / (sg_projection_params.z - sg_projection_params.y);
    Out = sg_linear01_depth(sg_sample_scene_depth(SceneUV), sg_depth_params) - fraction;
})"},
        {"sg_scene_depth_difference_raw",
         {out(0, "Out", F, StageMask::Fragment), screen(1, "SceneUV", V2), bound(2, "PositionVS", V3, Binding::Position, Space::View)},
         "{\n    Out = sg_sample_scene_depth(SceneUV) - sg_ndc_with_depth(PositionVS, sg_matrix_view_to_clip).z;\n}"},
        {"sg_scene_depth_difference_eye",
         {out(0, "Out", F, StageMask::Fragment), screen(1, "SceneUV", V2), bound(2, "PositionVS", V3, Binding::Position, Space::View)},
         "{\n    Out = sg_linear_eye_depth(sg_sample_scene_depth(SceneUV), sg_depth_params) - length(PositionVS);\n}"},
        {"sg_scene_depth_linear01", {screen(0, "UV", V4), out(1, "Out", F, StageMask::Fragment)},
         "{\n    Out = sg_linear01_depth(sg_sample_scene_depth(UV.xy), sg_depth_params);\n}"},
        {"sg_scene_depth_raw", {screen(0, "UV", V4), out(1, "Out", F, StageMask::Fragment)},
         "{\n    Out = sg_sample_scene_depth(UV.xy);\n}"},
        {"sg_scene_depth_eye", {screen(0, "UV", V4), out(1, "Out", F, StageMask::Fragment)},
         R"({
    float device = sg_sample_scene_depth(UV.xy);
    Out = sg_is_perspective() ? sg_linear_eye_depth(device, sg_depth_params)
                              : sg_linear_eye_depth(sg_world_position_from_ndc(UV.xy, device, sg_matrix_clip_to_world), sg_matrix_world_to_view);
})"},

        // ---- Math: advanced ------------------------------------------------------------------------------
        unary("sg_absolute", "{\n    Out = abs(In);\n}"),
        unary("sg_exponential", "{\n    Out = exp(In);\n}"),
        unary("sg_exponential2", "{\n    Out = exp2(In);\n}"),
        {"sg_length", {in(0, "In", DV), out(1, "Out", F)}, "{\n    Out = length(In);\n}"},
        unary("sg_log", "{\n    Out = log(In);\n}", 1),
        unary("sg_log2", "{\n    Out = log2(In);\n}", 1),
        unary("sg_log10", "{\n    Out = log10(In);\n}", 1),
        binary("sg_modulo", "{\n    $vector d = abs(B);\n"
               "    $vector r = abs(A) - round(abs(A) / d) * d;\n"
               "    r = select(r < 0.0, r + d, r);\n"
               "    Out = select(A < 0.0, -r, r);\n}", 0, 1),
        unary("sg_negate", "{\n    Out = -In;\n}"),
        unary("sg_normalize", "{\n    Out = normalize(In);\n}"),
        {"sg_posterize", {in(0, "In", DV), in(1, "Steps", DV, 4, 4, 4, 4), out(2, "Out", DV)}, "{\n    Out = floor(In * Steps) / Steps;\n}"},
        unary("sg_reciprocal", "{\n    Out = 1.0 / In;\n}", 1),
        unary("sg_reciprocal_fast", "{\n    Out = rcp(In);\n}", 1),
        unary("sg_reciprocal_square_root", "{\n    Out = rsqrt(In);\n}", 1),

        // ---- Math: basic ---------------------------------------------------------------------------------
        binary("sg_add", "{\n    Out = A + B;\n}", 0, 0),
        binary("sg_divide", "{\n    Out = A / B;\n}", 0, 2),
        binary("sg_power", "{\n    Out = pow(A, B);\n}", 0, 2),
        unary("sg_square_root", "{\n    Out = sqrt(In);\n}"),
        binary("sg_subtract", "{\n    Out = A - B;\n}", 1, 1),

        // ---- Math: interpolation -------------------------------------------------------------------------
        {"sg_inverse_lerp", {in(0, "A", DV), in(1, "B", DV, 1, 1, 1, 1), in(2, "T", DV), out(3, "Out", DV)}, "{\n    Out = (T - A) / (B - A);\n}"},
        {"sg_lerp", {in(0, "A", DV), in(1, "B", DV, 1, 1, 1, 1), in(2, "T", DV), out(3, "Out", DV)}, "{\n    Out = lerp(A, B, T);\n}"},
        {"sg_smoothstep", {in(0, "Edge1", DV), in(1, "Edge2", DV, 1, 1, 1, 1), in(2, "In", DV), out(3, "Out", DV)}, "{\n    Out = smoothstep(Edge1, Edge2, In);\n}"},

        // ---- Math: matrix ---------------------------------------------------------------------------------
        {"sg_matrix_determinant", {in(0, "In", DM), out(1, "Out", F)}, "{\n    Out = determinant(In);\n}"},
        {"sg_matrix_transpose", {in(0, "In", DM), out(1, "Out", DM)}, "{\n    Out = transpose(In);\n}"},

        // ---- Math: range ----------------------------------------------------------------------------------
        {"sg_clamp", {in(0, "In", DV), in(1, "Min", DV), in(2, "Max", DV, 1, 1, 1, 1), out(3, "Out", DV)}, "{\n    Out = clamp(In, Min, Max);\n}"},
        unary("sg_fraction", "{\n    Out = frac(In);\n}"),
        binary("sg_maximum", "{\n    Out = max(A, B);\n}", 0, 0),
        binary("sg_minimum", "{\n    Out = min(A, B);\n}", 0, 1),
        unary("sg_one_minus", "{\n    Out = 1.0 - In;\n}", 1),
        {"sg_random_range", {in(0, "Seed", V2), in(1, "Min", F), in(2, "Max", F, 1, 1, 1, 1), out(3, "Out", F)},
         R"({
    uint word;
    sg_hash_fold_2_1_uint(asuint(Seed), word);
    Out = lerp(Min, Max, float(word >> 8u) / 16777216.0);
})"},
        {"sg_remap", {in(0, "In", DV, -1, -1, -1, -1), in(1, "InMinMax", V2, -1, 1, 0, 0), in(2, "OutMinMax", V2, 0, 1, 0, 0), out(3, "Out", DV)},
         "{\n    Out = OutMinMax.x + (In - InMinMax.x) * (OutMinMax.y - OutMinMax.x) / (InMinMax.y - InMinMax.x);\n}"},
        unary("sg_saturate", "{\n    Out = saturate(In);\n}"),

        // ---- Math: round ----------------------------------------------------------------------------------
        unary("sg_ceiling", "{\n    Out = ceil(In);\n}"),
        unary("sg_floor", "{\n    Out = floor(In);\n}"),
        unary("sg_round", "{\n    Out = round(In);\n}"),
        unary("sg_sign", "{\n    Out = select(In > 0.0, ($vector)1.0, select(In < 0.0, ($vector)-1.0, ($vector)0.0));\n}"),
        {"sg_step", {in(0, "Edge", DV, 1, 1, 1, 1), in(1, "In", DV), out(2, "Out", DV)}, "{\n    Out = step(Edge, In);\n}"},
        unary("sg_truncate", "{\n    Out = trunc(In);\n}"),

        // ---- Math: trigonometry ----------------------------------------------------------------------------
        unary("sg_arccosine", "{\n    Out = acos(In);\n}", 1),
        unary("sg_arcsine", "{\n    Out = asin(In);\n}"),
        binary("sg_arctangent2", "{\n    Out = atan2(A, B);\n}", 0, 0),
        unary("sg_arctangent", "{\n    Out = atan(In);\n}"),
        unary("sg_cosine", "{\n    Out = cos(In);\n}"),
        unary("sg_degrees_to_radians", "{\n    Out = radians(In);\n}"),
        unary("sg_hyperbolic_cosine", "{\n    Out = cosh(In);\n}"),
        unary("sg_hyperbolic_sine", "{\n    Out = sinh(In);\n}"),
        unary("sg_hyperbolic_tangent", "{\n    Out = tanh(In);\n}"),
        unary("sg_radians_to_degrees", "{\n    Out = degrees(In);\n}"),
        unary("sg_sine", "{\n    Out = sin(In);\n}"),
        unary("sg_tangent", "{\n    Out = tan(In);\n}"),

        // ---- Math: vector -----------------------------------------------------------------------------------
        {"sg_cross_product", {in(0, "A", V3), in(1, "B", V3, 0, 1, 0, 0), out(2, "Out", V3)}, "{\n    Out = cross(A, B);\n}"},
        {"sg_distance", {in(0, "A", DV), in(1, "B", DV), out(2, "Out", F)}, "{\n    Out = distance(A, B);\n}"},
        {"sg_dot_product", {in(0, "A", DV), in(1, "B", DV, 0, 1, 0, 0), out(2, "Out", F)}, "{\n    Out = dot(A, B);\n}"},
        {"sg_fresnel_effect", {bound(0, "Normal", V3, Binding::Normal), bound(1, "ViewDir", V3, Binding::ViewDirection), in(2, "Power", F, 1, 1, 1, 1), out(3, "Out", F)},
         "{\n    Out = pow(1.0 - saturate(dot(sg_safe_normalize(Normal), ViewDir)), Power);\n}"},
        {"sg_projection", {in(0, "A", DV), in(1, "B", DV, 0, 1, 0, 0), out(2, "Out", DV)},
         "{\n    Out = dot(B, A) * B / max(dot(B, B), kSGFloatMin);\n}"},
        {"sg_reflection", {in(0, "In", DV), in(1, "Normal", DV, 0, 1, 0, 0), out(2, "Out", DV)}, "{\n    Out = reflect(In, Normal);\n}"},
        {"sg_rejection", {in(0, "A", DV), in(1, "B", DV, 0, 1, 0, 0), out(2, "Out", DV)},
         "{\n    Out = A - dot(B, A) * B / max(dot(B, B), kSGFloatMin);\n}"},
        {"sg_rotate_about_axis_degrees", {in(0, "In", V3), in(1, "Axis", V3), in(2, "Rotation", F), out(3, "Out", V3)},
         axis_deg},
        {"sg_rotate_about_axis_radians", {in(0, "In", V3), in(1, "Axis", V3), in(2, "Rotation", F), out(3, "Out", V3)},
         axis_rad},
        {"sg_sphere_mask", {in(0, "Coords", DV), in(1, "Center", DV, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Radius", F, 0.1f, 0.1f, 0.1f, 0.1f), in(3, "Hardness", F, 0.8f, 0.8f, 0.8f, 0.8f), out(4, "Out", F)},
         R"({
    float gap = distance(Coords, Center) - Radius;
    Out = Hardness >= 1.0 ? step(gap, 0.0) : 1.0 - saturate(gap / (1.0 - Hardness));
})"},

        // ---- Math: wave ---------------------------------------------------------------------------------------
        {"sg_noise_sine_wave_v0", {in(0, "In", DV), in(1, "MinMax", V2, -0.5f, 0.5f, 1, 1), out(2, "Out", DV)},
         "sg_hash_fast_2_1_float"},
        {"sg_noise_sine_wave_v1", {in(0, "In", DV), in(1, "MinMax", V2, -0.5f, 0.5f, 1, 1), out(2, "Out", DV)},
         "sg_hash_fold_2_1_float"},
        unary("sg_sawtooth_wave", "{\n    Out = frac(In + 0.5) * 2.0 - 1.0;\n}"),
        unary("sg_square_wave", "{\n    Out = 1.0 - 2.0 * step(0.5, frac(In));\n}"),
        unary("sg_triangle_wave", "{\n    Out = 1.0 - 4.0 * abs(frac(In) - 0.5);\n}"),

        // ---- Procedural ----------------------------------------------------------------------------------------
        {"sg_checkerboard", {uv(0), colour(in(1, "ColorA", V3, 0.2f, 0.2f, 0.2f, 1)), colour(in(2, "ColorB", V3, 0.7f, 0.7f, 0.7f, 1)), in(3, "Frequency", V2, 1, 1, 1, 1), out(4, "Out", V3, StageMask::Fragment)},
         R"({
    float2 cycle = Frequency * (UV + 0.5);
    float2 width = max(fwidth(cycle), 1.0 / 4096.0);
    float2 phase = frac(cycle);
    float2 lo = abs(frac(phase - 0.5 * width) - 0.5);
    float2 hi = abs(frac(phase + 0.5 * width) - 0.5);
    float2 mean = clamp((hi - lo) / width, -1.0, 1.0);
    Out = lerp(ColorA, ColorB, 0.5 + 0.5 * mean.x * mean.y);
})"},
        {"sg_ellipse", {uv(0), in(2, "Width", F, 0.5f), in(3, "Height", F, 0.5f), out(4, "Out", F, StageMask::Fragment)},
         R"({
    float2 p = (2.0 * UV - 1.0) / max(abs(float2(Width, Height)), 1.0 / 8388608.0);
    float distanceToEdge = length(p) - 1.0;
    Out = saturate(0.5 - distanceToEdge / max(fwidth(distanceToEdge), kSGFloatMin));
})"},
        {"sg_polygon", {uv(0), in(1, "Sides", F, 6), in(2, "Width", F, 0.5f), in(3, "Height", F, 0.5f), out(4, "Out", DV, StageMask::Fragment)},
         R"({
    float2 p = (2.0 * UV - 1.0) / max(abs(float2(Width, Height)), 1.0 / 8388608.0);
    float wedge = radians(180.0) / max(3.0, Sides);
    float theta = any(p != 0.0) ? atan2(abs(p.x), -p.y) : 0.0;
    float local = theta - (2.0 * wedge) * round(theta / (2.0 * wedge));
    float apothem = cos(wedge);
    float distanceToEdge = length(p) * cos(local) - apothem;
    Out = saturate(0.5 - distanceToEdge / max(fwidth(distanceToEdge), kSGFloatMin));
})"},
        {"sg_rectangle_fastest", {uv(0), in(1, "Width", F, 0.5f), in(2, "Height", F, 0.5f), out(3, "Out", F, StageMask::Fragment)},
         R"({
    float2 q = abs(UV - 0.5);
    float2 extent = abs(float2(Width, Height)) * 0.5;
    float2 span = max(fwidth(UV), kSGFloatMin);
    float2 fill = saturate(0.5 + (extent - q) / span);
    Out = min(fill.x, fill.y);
})"},
        {"sg_rectangle_nicest", {uv(0), in(1, "Width", F, 0.5f), in(2, "Height", F, 0.5f), out(3, "Out", F, StageMask::Fragment)},
         R"({
    float2 q = abs(UV - 0.5);
    float2 extent = abs(float2(Width, Height)) * 0.5;
    float2 span = max(fwidth(UV), kSGFloatMin);
    float2 fill = saturate(0.5 + (extent - q) / span);
    fill = min(fill, (2.0 * extent) / span);
    Out = fill.x * fill.y;
})"},
        {"sg_rounded_polygon", {uv(0), in(1, "Width", F, 0.5f), in(2, "Height", F, 0.5f), in(3, "Sides", F, 5), in(4, "Roundness", F, 0.3f), out(5, "Out", F)},
         R"({
    float2 p = (2.0 * UV - 1.0) / max(abs(float2(Width, Height)), 1.0 / 8388608.0);
    float wedge = radians(180.0) / max(3.0, Sides);
    float theta = any(p != 0.0) ? atan2(abs(p.x), -p.y) : 0.0;
    float local = theta - (2.0 * wedge) * round(theta / (2.0 * wedge));
    float apothem = cos(wedge);
    float inner = 1.0 - saturate(Roundness);
    float radius = apothem * (1.0 - inner);
    float2 side = length(p) * float2(cos(local), abs(sin(local)));
    float2 delta = side - inner * float2(apothem, sin(wedge));
    float distanceToEdge = (delta.y > 0.0 ? length(delta) : delta.x) - radius;
    Out = saturate(0.5 - distanceToEdge / max(fwidth(distanceToEdge), kSGFloatMin));
})"},
        {"sg_rounded_rectangle", {uv(0), in(1, "Width", F, 0.5f), in(2, "Height", F, 0.5f), in(3, "Radius", F, 0.1f), out(4, "Out", F, StageMask::Fragment)},
         R"({
    float2 q = abs(UV - 0.5);
    float2 extent = abs(float2(Width, Height)) * 0.5;
    float radius = min(abs(Radius), min(extent.x, extent.y));
    float2 delta = q - (extent - radius);
    float distanceToEdge = length(max(delta, 0.0)) + min(max(delta.x, delta.y), 0.0) - radius;
    Out = saturate(0.5 - distanceToEdge / max(fwidth(distanceToEdge), kSGFloatMin));
})"},

        // ---- UV --------------------------------------------------------------------------------------------------
        {"sg_polar_coordinates", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "RadialScale", F, 1, 1, 1, 1), in(3, "LengthScale", F, 1, 1, 1, 1), out(4, "Out", V2)},
         R"({
    float2 v = UV - Center;
    float theta = any(v != 0.0) ? atan2(v.x, v.y) : 0.0;
    Out = float2(2.0 * length(v) * RadialScale, theta * (LengthScale / radians(360.0)));
})"},
        {"sg_radial_shear", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Strength", V2, 10, 10, 10, 10), in(3, "Offset", V2), out(4, "Out", V2)},
         R"({
    float2 p = UV - Center;
    Out = (UV + Offset) + dot(p, p) * float2(p.y, -p.x) * Strength;
})"},
        {"sg_rotate_radians", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Rotation", F), out(3, "Out", V2)},
         uv_rad},
        {"sg_rotate_degrees", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Rotation", F), out(3, "Out", V2)},
         uv_deg},
        {"sg_spherize", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Strength", V2, 10, 10, 10, 10), in(3, "Offset", V2), out(4, "Out", V2)},
         R"({
    float2 p = UV - Center;
    Out = (UV + Offset) + Strength * p * sg_square(dot(p, p));
})"},
        {"sg_tiling_and_offset", {uv(0), in(1, "Tiling", V2, 1, 1, 1, 1), in(2, "Offset", V2), out(3, "Out", V2)}, "{\n    Out = UV * Tiling + Offset;\n}"},
        {"sg_twirl", {uv(0), in(1, "Center", V2, 0.5f, 0.5f, 0.5f, 0.5f), in(2, "Strength", F, 10), in(3, "Offset", V2), out(4, "Out", V2)},
         R"({
    float2 p = UV - Center;
    float angle = length(p) * Strength;
    Out = (Center + Offset) + p * cos(angle) + float2(-p.y, p.x) * sin(angle);
})"},

        // ---- Utility ----------------------------------------------------------------------------------------------
        unary("sg_preview", "{\n    Out = In;\n}"),
        {"sg_split_texture_transform", {in(0, "In", V::Texture2D), out(1, "Tiling", V2), out(2, "Offset", V2), out(3, "TextureOnly", V::Texture2D)},
         "{\n    Tiling = In.tiling_offset.xy;\n    Offset = In.tiling_offset.zw;\n    TextureOnly = In;\n    TextureOnly.tiling_offset = float4(1.0, 1.0, 0.0, 0.0);\n}"},
        {"sg_all", {in(0, "In", DV), out(1, "Out", B)}, "{\n    Out = all(In != 0.0) ? 1.0 : 0.0;\n}"},
        {"sg_and", {in(0, "A", B), in(1, "B", B), out(2, "Out", B)}, "{\n    Out = (A != 0.0 && B != 0.0) ? 1.0 : 0.0;\n}"},
        {"sg_any", {in(0, "In", DV), out(1, "Out", B)}, "{\n    Out = any(In != 0.0) ? 1.0 : 0.0;\n}"},
        {"sg_branch", {in(0, "Predicate", B), in(1, "True", DV, 1, 1, 1, 1), in(2, "False", DV), out(3, "Out", DV)}, "{\n    Out = Predicate != 0.0 ? True : False;\n}"},
        comparison("sg_comparison_equal", "{\n    Out = A == B ? 1.0 : 0.0;\n}"),
        comparison("sg_comparison_not_equal", "{\n    Out = A != B ? 1.0 : 0.0;\n}"),
        comparison("sg_comparison_less", "{\n    Out = A < B ? 1.0 : 0.0;\n}"),
        comparison("sg_comparison_less_or_equal", "{\n    Out = A <= B ? 1.0 : 0.0;\n}"),
        comparison("sg_comparison_greater", "{\n    Out = A > B ? 1.0 : 0.0;\n}"),
        comparison("sg_comparison_greater_or_equal", "{\n    Out = A >= B ? 1.0 : 0.0;\n}"),
        {"sg_is_infinite", {in(0, "In", F), out(1, "Out", B)}, "{\n    Out = isinf(In) ? 1.0 : 0.0;\n}"},
        {"sg_is_nan", {in(0, "In", F), out(1, "Out", B)}, "{\n    Out = (asuint(In) & 0x7fffffffu) > 0x7f800000u ? 1.0 : 0.0;\n}"},
        {"sg_nand", {in(0, "A", B), in(1, "B", B), out(2, "Out", B)}, "{\n    Out = (A != 0.0 && B != 0.0) ? 0.0 : 1.0;\n}"},
        {"sg_not", {in(0, "In", B), out(1, "Out", B)}, "{\n    Out = In != 0.0 ? 0.0 : 1.0;\n}"},
        {"sg_or", {in(0, "A", B), in(1, "B", B), out(2, "Out", B)}, "{\n    Out = (A != 0.0 || B != 0.0) ? 1.0 : 0.0;\n}"},
    };
    return functions;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    std::size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) { s.replace(p, from.size(), to); p += to.size(); }
    return s;
}

}  // namespace

std::span<const NodeFunction> node_functions() noexcept { return table(); }

const NodeFunction* find_node_function(std::string_view name) noexcept {
    for (const NodeFunction& f : table()) if (f.name == name) return &f;
    return nullptr;
}

std::string node_function_text(const NodeFunction& f, ValueType vector, ValueType matrix, std::string& name) {
    name = std::string(f.name);
    bool has_vector = false, has_matrix = false;
    for (const FunctionSlot& s : f.slots) { has_vector = has_vector || s.type == ValueType::DynamicVector; has_matrix = has_matrix || s.type == ValueType::DynamicMatrix; }
    if (has_vector) name += "_" + type_text(vector);
    if (has_matrix) name += "_" + type_text(matrix);
    auto concrete = [&](ValueType t) { return t == ValueType::DynamicVector ? vector : t == ValueType::DynamicMatrix ? matrix : t; };
    std::vector<const FunctionSlot*> sorted;
    for (const FunctionSlot& s : f.slots) sorted.push_back(&s);
    std::stable_sort(sorted.begin(), sorted.end(), [](const FunctionSlot* a, const FunctionSlot* b) { return a->id < b->id; });
    std::string text = "void " + name + "(";
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        if (i > 0) text += ", ";
        if (sorted[i]->output) text += "out ";
        text += type_text(concrete(sorted[i]->type)) + " " + std::string(sorted[i]->name);
    }
    text += ")\n";
    std::string body(f.body);
    if (f.name == "sg_noise_sine_wave_v0" || f.name == "sg_noise_sine_wave_v1") body = wave_body(f.body, channel_count(vector));
    body = replace_all(body, "$vector", type_text(vector));
    body = replace_all(body, "$matrix", type_text(matrix));
    return text + body;
}

bool code_reads_time(std::string_view code) noexcept {
    return std::ranges::any_of(resource_names(), [code](const ResourceName& r) { return r.requirement == kNeedsTime && code.find(r.name) != std::string_view::npos; });
}

std::vector<NodeFunctionUse> node_function_uses(std::string_view code) {
    // a call names the function and, for dynamic slots, their concrete types ("sg_lerp_float3")
    static const ValueType kVectors[] = {ValueType::Float, ValueType::Vector2, ValueType::Vector3, ValueType::Vector4};
    static const ValueType kMatrices[] = {ValueType::Matrix2, ValueType::Matrix3, ValueType::Matrix4};
    auto ident = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
    std::vector<NodeFunctionUse> uses;
    for (std::size_t i = 0; i < code.size();) {
        if (!ident(code[i]) || (i > 0 && (ident(code[i - 1]) || code[i - 1] == '.'))) { ++i; continue; }
        std::size_t j = i;
        while (j < code.size() && ident(code[j])) ++j;
        const std::string_view word = code.substr(i, j - i);
        i = j;
        if (!word.starts_with("sg_") || std::any_of(uses.begin(), uses.end(), [&](const NodeFunctionUse& u) { return u.name == word; })) continue;
        for (const NodeFunction& f : table()) {
            if (!word.starts_with(f.name)) continue;
            bool has_vector = false, has_matrix = false;
            for (const FunctionSlot& s : f.slots) { has_vector = has_vector || s.type == ValueType::DynamicVector; has_matrix = has_matrix || s.type == ValueType::DynamicMatrix; }
            bool found = false;
            for (const ValueType v : kVectors) {
                for (const ValueType m : kMatrices) {
                    NodeFunctionUse use;
                    use.text = node_function_text(f, v, m, use.name);
                    if (use.name == word) { uses.push_back(std::move(use)); found = true; break; }
                    if (!has_matrix) break;
                }
                if (found || !has_vector) break;
            }
            if (found) break;
        }
    }
    return uses;
}

}  // namespace jage::shadergraph
