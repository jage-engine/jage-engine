// source: ucsd2022, own, manual 21 "Construction of node bodies"

// Math nodes of the shader graph node library (manual chapter 21).
#include <algorithm>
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

std::uint32_t matrix_size(ValueType t) { return t == V::Matrix2 ? 2 : t == V::Matrix3 ? 3 : 4; }
// a connected matrix read at a smaller concrete size (two matrices of different sizes): its upper left block
std::string matrix_input(NodeContext& ctx, int port) {
    const std::string in = ctx.input(port);
    const ValueType want = ctx.type(port), from = ctx.source_type(port);
    return ctx.connected(port) && is_matrix(from) && from != want ? "((" + type_text(want) + ")" + in + ")" : in;
}

// with one matrix the matrix keeps its size and the other slot and the output take its vector width; two matrices multiply at the smaller size
void multiply_concretize(NodeContext& ctx) {
    std::vector<ValueType> vectors, matrices;
    for (const int port : {0, 1}) {
        if (!ctx.connected(port)) continue;
        const ValueType t = ctx.source_type(port);
        (is_matrix(t) ? matrices : vectors).push_back(t);
    }
    if (matrices.empty()) {
        const ValueType v = dynamic_vector_type(vectors);
        for (const int port : {0, 1, 2}) ctx.set_type(port, v);
        return;
    }
    if (matrices.size() == 2) {
        const ValueType m = dynamic_matrix_type(matrices);
        for (const int port : {0, 1, 2}) ctx.set_type(port, m);
        return;
    }
    for (const int port : {0, 1}) {
        if (!ctx.connected(port) || !is_matrix(ctx.source_type(port))) continue;
        const ValueType m = ctx.source_type(port), v = vector_of(matrix_size(m));
        ctx.set_type(port, m);
        ctx.set_type(1 - port, v);  // a Vector3 into a Matrix4 reads (x, y, z, 1)
        ctx.set_type(2, v);
    }
}
void multiply_generate(NodeContext& ctx) {
    const ValueType a = ctx.type(0), b = ctx.type(1), out = ctx.type(2);
    const std::string x = is_matrix(a) ? matrix_input(ctx, 0) : ctx.input(0), y = is_matrix(b) ? matrix_input(ctx, 1) : ctx.input(1);
    ctx.line(type_text(out) + " " + ctx.var(2) + " = " + (is_matrix(a) || is_matrix(b) ? "mul(" + x + ", " + y + ")" : x + " * " + y) + ";");
}

// the screen-space derivatives of the input (fragment stage only): `expression` with In replaced
void derivative(NodeContext& ctx, std::string_view expression) {
    std::string text(expression);
    const std::string in = "(" + ctx.input(0) + ")";
    for (std::size_t p = text.find("In"); p != std::string::npos; p = text.find("In", p + in.size())) text.replace(p, 2, in);
    ctx.line(type_text(ctx.type(1)) + " " + ctx.var(1) + " = " + text + ";");
}
NodeKind derivative_kind(std::string_view name, std::string_view title, void (*generate)(NodeContext&), std::string_view doc) {
    NodeKind k;
    k.name = name; k.title = title; k.category = "Math/Derivative"; k.doc = doc;
    k.ports = {in_port(0, "In", V::DynamicVector), out_port(1, "Out", V::DynamicVector)};
    k.ports[1].stage = StageMask::Fragment;
    k.stages = StageMask::Fragment;
    k.generate = generate;
    return k;
}

// the 4x4, 3x3 and 2x2 matrices from four vectors as rows or columns (the smaller ones the upper left block); a matrix constructor takes rows, so columns build the transpose
void matrix_construction(NodeContext& ctx) {
    const bool columns = ctx.node().setting("axis", "row") == "column";
    const std::string m[4] = {ctx.input(0), ctx.input(1), ctx.input(2), ctx.input(3)};
    static const char* const parts[] = {"", "", ".xy", ".xyz", ""};
    for (const int n : {4, 3, 2}) {
        const std::string type = "float" + std::to_string(n) + "x" + std::to_string(n);
        std::string rows = type + "(";
        for (int r = 0; r < n; ++r) rows += std::string(r > 0 ? ", " : "") + "(" + m[r] + ")" + parts[n];
        rows += ")";
        const int port = n == 4 ? 4 : n == 3 ? 5 : 6;
        ctx.line(type + " " + ctx.var(port) + " = " + (columns ? "transpose(" + rows + ")" : rows) + ";");
    }
}

// the input's matrix size decides the width of the four outputs
void matrix_split_concretize(NodeContext& ctx) {
    std::vector<ValueType> m;
    if (ctx.connected(0) && is_matrix(ctx.source_type(0))) m.push_back(ctx.source_type(0));
    const ValueType t = dynamic_matrix_type(m);
    ctx.set_type(0, t);
    for (int port = 1; port <= 4; ++port) ctx.set_type(port, vector_of(matrix_size(t)));
}
// rows or columns of the matrix; outputs past its size are zero
void matrix_split(NodeContext& ctx) {
    const ValueType t = ctx.type(0);
    const std::uint32_t n = matrix_size(t);
    const bool columns = ctx.node().setting("axis", "row") == "column";
    const std::string in = ctx.node_name() + "_In", vec = type_text(vector_of(n));
    ctx.line(type_text(t) + " " + in + " = " + matrix_input(ctx, 0) + ";");
    for (std::uint32_t k = 0; k < 4; ++k) {
        std::string value = "(" + vec + ")0";
        if (k < n) {
            value = vec + "(";
            for (std::uint32_t i = 0; i < n; ++i) value += (i > 0 ? ", " : "") + in + "[" + std::to_string(columns ? i : k) + "][" + std::to_string(columns ? k : i) + "]";
            value += ")";
        }
        ctx.line(vec + " " + ctx.var(static_cast<int>(k) + 1) + " = " + value + ";");
    }
}

void refract(NodeContext& ctx) {
    const bool reflect = ctx.node().setting("mode", "safe") == "critical_angle";
    const std::string fn = reflect ? "sg_refract_critical_angle" : "sg_refract_safe";
    std::string code = "void " + fn + R"((float3 ray, float3 n, float source, float medium, out float3 direction, out float intensity)
{
    float eta = max(source, 1.0) / max(medium, 1.0);
    float cosine = -dot(n, ray);
    float3 tangent = (ray + cosine * n) * eta;
    float discriminant = 1.0 - eta * eta * (1.0 - cosine * cosine);
    direction = tangent - n * sqrt(max(0.0, discriminant));
    if (eta <= 1.0) intensity = saturate(sg_fresnel_transmission_schlick(sg_ior_to_f0(eta), cosine));
    else if (discriminant >= 0.0) intensity = 1.0 - sg_fresnel_dielectric(rcp(eta), cosine);
)";
    code += reflect ? "    else { direction = reflect(ray, n); intensity = 1.0; }\n}" : "    else intensity = 0.0;\n}";
    ctx.function(fn, code);
    ctx.line("float3 " + ctx.var(4) + ";");
    ctx.line("float " + ctx.var(5) + ";");
    ctx.line(fn + "(" + ctx.input(0) + ", " + ctx.input(1) + ", " + ctx.input(2) + ", " + ctx.input(3) + ", " + ctx.var(4) + ", " + ctx.var(5) + ");");
}

}  // namespace

void add_math_nodes(std::vector<NodeKind>& k) {
    // Advanced
    k.push_back(function_kind("Absolute", "Absolute", "Math/Advanced", {"sg_absolute"}, "the absolute value of each component"));
    {
        NodeKind e = function_kind("Exponential", "Exponential", "Math/Advanced", {"sg_exponential", "sg_exponential2"}, "e or 2 raised to the input");
        e.settings = {{"base", "enum", "the base: e or 2", "e,base2"}};
        e.select = [](const Node& n) { return by_setting(n, "base", {{"e", "sg_exponential"}, {"base2", "sg_exponential2"}}); };
        k.push_back(std::move(e));
    }
    k.push_back(function_kind("Length", "Length", "Math/Advanced", {"sg_length"}, "the vector's length"));
    {
        NodeKind e = function_kind("Log", "Log", "Math/Advanced", {"sg_log", "sg_log2", "sg_log10"}, "the logarithm in base e, 2 or 10");
        e.settings = {{"base", "enum", "the logarithm's base", "e,base2,base10"}};
        e.select = [](const Node& n) { return by_setting(n, "base", {{"e", "sg_log"}, {"base2", "sg_log2"}, {"base10", "sg_log10"}}); };
        k.push_back(std::move(e));
    }
    k.push_back(function_kind("Modulo", "Modulo", "Math/Advanced", {"sg_modulo"}, "fmod(A, B)"));
    k.push_back(function_kind("Negate", "Negate", "Math/Advanced", {"sg_negate"}, "-In"));
    k.push_back(function_kind("Normalize", "Normalize", "Math/Advanced", {"sg_normalize"}, "the unit vector"));
    k.push_back(function_kind("Posterize", "Posterize", "Math/Advanced", {"sg_posterize"}, "floor(In / (1 / Steps)) * (1 / Steps)"));
    {
        NodeKind e = function_kind("Reciprocal", "Reciprocal", "Math/Advanced", {"sg_reciprocal", "sg_reciprocal_fast"}, "1 / In, exact or rcp");
        e.settings = {{"method", "enum", "default (1.0 / In) or fast (rcp)", "default,fast"}};
        e.select = [](const Node& n) { return by_setting(n, "method", {{"default", "sg_reciprocal"}, {"fast", "sg_reciprocal_fast"}}); };
        k.push_back(std::move(e));
    }
    k.push_back(function_kind("ReciprocalSquareRoot", "Reciprocal Square Root", "Math/Advanced", {"sg_reciprocal_square_root"}, "rsqrt(In)"));
    // Basic
    k.push_back(function_kind("Add", "Add", "Math/Basic", {"sg_add"}, "A + B"));
    k.push_back(function_kind("Divide", "Divide", "Math/Basic", {"sg_divide"}, "A / B"));
    {
        NodeKind m;
        m.name = "Multiply"; m.title = "Multiply"; m.category = "Math/Basic";
        m.doc = "A * B for vectors, mul(A, B) for matrices";
        PortDef a = in_port(0, "A", V::DynamicValue), b = in_port(1, "B", V::DynamicValue, 2, 2, 2, 2);
        for (int i = 4; i < 16; ++i) b.value[static_cast<std::size_t>(i)] = 2;
        m.ports = {a, b, out_port(2, "Out", V::DynamicValue)};
        m.concretize = multiply_concretize;
        m.generate = multiply_generate;
        k.push_back(std::move(m));
    }
    k.push_back(function_kind("Power", "Power", "Math/Basic", {"sg_power"}, "pow(A, B)"));
    k.push_back(function_kind("SquareRoot", "Square Root", "Math/Basic", {"sg_square_root"}, "sqrt(In)"));
    k.push_back(function_kind("Subtract", "Subtract", "Math/Basic", {"sg_subtract"}, "A - B"));
    // Derivative
    k.push_back(derivative_kind("DDX", "DDX", [](NodeContext& c) { derivative(c, "ddx(In)"); }, "the screen-space x derivative"));
    k.push_back(derivative_kind("DDXY", "DDXY", [](NodeContext& c) { derivative(c, "abs(ddx(In)) + abs(ddy(In))"); }, "the sum of the absolute derivatives"));
    k.push_back(derivative_kind("DDY", "DDY", [](NodeContext& c) { derivative(c, "ddy(In)"); }, "the screen-space y derivative"));
    // Interpolation
    k.push_back(function_kind("InverseLerp", "Inverse Lerp", "Math/Interpolation", {"sg_inverse_lerp"}, "(T - A) / (B - A)"));
    k.push_back(function_kind("Lerp", "Lerp", "Math/Interpolation", {"sg_lerp"}, "lerp(A, B, T)"));
    k.push_back(function_kind("Smoothstep", "Smoothstep", "Math/Interpolation", {"sg_smoothstep"}, "smoothstep(Edge1, Edge2, In)"));
    // Matrix
    {
        NodeKind m;
        m.name = "MatrixConstruction"; m.title = "Matrix Construction"; m.category = "Math/Matrix";
        m.doc = "a matrix from four row or column vectors";
        m.ports = {in_port(0, "M0", V::Vector4), in_port(1, "M1", V::Vector4), in_port(2, "M2", V::Vector4), in_port(3, "M3", V::Vector4), out_port(4, "4x4", V::Matrix4), out_port(5, "3x3", V::Matrix3), out_port(6, "2x2", V::Matrix2)};
        m.settings = {{"axis", "enum", "the inputs are rows or columns", "row,column"}};
        m.generate = matrix_construction;
        k.push_back(std::move(m));
    }
    k.push_back(function_kind("MatrixDeterminant", "Matrix Determinant", "Math/Matrix", {"sg_matrix_determinant"}, "determinant(In)"));
    {
        NodeKind m;
        m.name = "MatrixSplit"; m.title = "Matrix Split"; m.category = "Math/Matrix";
        m.doc = "the rows or columns of a matrix";
        m.ports = {in_port(0, "In", V::DynamicMatrix), out_port(1, "M0", V::DynamicVector), out_port(2, "M1", V::DynamicVector), out_port(3, "M2", V::DynamicVector), out_port(4, "M3", V::DynamicVector)};
        m.settings = {{"axis", "enum", "split into rows or columns", "row,column"}};
        m.concretize = matrix_split_concretize;
        m.generate = matrix_split;
        k.push_back(std::move(m));
    }
    k.push_back(function_kind("MatrixTranspose", "Matrix Transpose", "Math/Matrix", {"sg_matrix_transpose"}, "transpose(In)"));
    // Range
    k.push_back(function_kind("Clamp", "Clamp", "Math/Range", {"sg_clamp"}, "clamp(In, Min, Max)"));
    k.push_back(function_kind("Fraction", "Fraction", "Math/Range", {"sg_fraction"}, "frac(In)"));
    k.push_back(function_kind("Maximum", "Maximum", "Math/Range", {"sg_maximum"}, "max(A, B)"));
    k.push_back(function_kind("Minimum", "Minimum", "Math/Range", {"sg_minimum"}, "min(A, B)"));
    k.push_back(function_kind("OneMinus", "One Minus", "Math/Range", {"sg_one_minus"}, "1 - In"));
    k.push_back(function_kind("RandomRange", "Random Range", "Math/Range", {"sg_random_range"}, "a pseudo-random value from a seed between Min and Max"));
    k.push_back(function_kind("Remap", "Remap", "Math/Range", {"sg_remap"}, "In from one range into another"));
    k.push_back(function_kind("Saturate", "Saturate", "Math/Range", {"sg_saturate"}, "saturate(In)"));
    // Round
    k.push_back(function_kind("Ceiling", "Ceiling", "Math/Round", {"sg_ceiling"}, "ceil(In)"));
    k.push_back(function_kind("Floor", "Floor", "Math/Round", {"sg_floor"}, "floor(In)"));
    k.push_back(function_kind("Round", "Round", "Math/Round", {"sg_round"}, "round(In)"));
    k.push_back(function_kind("Sign", "Sign", "Math/Round", {"sg_sign"}, "sign(In)"));
    k.push_back(function_kind("Step", "Step", "Math/Round", {"sg_step"}, "step(Edge, In)"));
    k.push_back(function_kind("Truncate", "Truncate", "Math/Round", {"sg_truncate"}, "trunc(In)"));
    // Trigonometry
    k.push_back(function_kind("Arccosine", "Arccosine", "Math/Trigonometry", {"sg_arccosine"}, "acos(In)"));
    k.push_back(function_kind("Arcsine", "Arcsine", "Math/Trigonometry", {"sg_arcsine"}, "asin(In)"));
    k.push_back(function_kind("Arctangent2", "Arctangent2", "Math/Trigonometry", {"sg_arctangent2"}, "atan2(A, B)"));
    k.push_back(function_kind("Arctangent", "Arctangent", "Math/Trigonometry", {"sg_arctangent"}, "atan(In)"));
    k.push_back(function_kind("Cosine", "Cosine", "Math/Trigonometry", {"sg_cosine"}, "cos(In)"));
    k.push_back(function_kind("DegreesToRadians", "Degrees To Radians", "Math/Trigonometry", {"sg_degrees_to_radians"}, "radians(In)"));
    k.push_back(function_kind("HyperbolicCosine", "Hyperbolic Cosine", "Math/Trigonometry", {"sg_hyperbolic_cosine"}, "cosh(In)"));
    k.push_back(function_kind("HyperbolicSine", "Hyperbolic Sine", "Math/Trigonometry", {"sg_hyperbolic_sine"}, "sinh(In)"));
    k.push_back(function_kind("HyperbolicTangent", "Hyperbolic Tangent", "Math/Trigonometry", {"sg_hyperbolic_tangent"}, "tanh(In)"));
    k.push_back(function_kind("RadiansToDegrees", "Radians To Degrees", "Math/Trigonometry", {"sg_radians_to_degrees"}, "degrees(In)"));
    k.push_back(function_kind("Sine", "Sine", "Math/Trigonometry", {"sg_sine"}, "sin(In)"));
    k.push_back(function_kind("Tangent", "Tangent", "Math/Trigonometry", {"sg_tangent"}, "tan(In)"));
    // Vector
    k.push_back(function_kind("CrossProduct", "Cross Product", "Math/Vector", {"sg_cross_product"}, "cross(A, B)"));
    k.push_back(function_kind("Distance", "Distance", "Math/Vector", {"sg_distance"}, "distance(A, B)"));
    k.push_back(function_kind("DotProduct", "Dot Product", "Math/Vector", {"sg_dot_product"}, "dot(A, B)"));
    k.push_back(function_kind("Fresnel", "Fresnel Effect", "Math/Vector", {"sg_fresnel_effect"}, "pow(1 - saturate(dot(normalize(Normal), ViewDir)), Power)"));
    k.push_back(function_kind("Projection", "Projection", "Math/Vector", {"sg_projection"}, "A projected onto B"));
    k.push_back(function_kind("Reflection", "Reflection", "Math/Vector", {"sg_reflection"}, "reflect(In, Normal)"));
    {
        NodeKind r;
        r.name = "Refract"; r.title = "Refract"; r.category = "Math/Vector";
        r.doc = "the refracted direction and the transmitted intensity between two media";
        r.ports = {in_port(0, "Incident", V::Vector3, 0, 0, 1), in_port(1, "Normal", V::Vector3, 0, 0, -1), in_port(2, "IORSource", V::Float, 1), in_port(3, "IORMedium", V::Float, 1.5f), out_port(4, "Refracted", V::Vector3), out_port(5, "Intensity", V::Float)};
        r.settings = {{"mode", "enum", "safe (no total internal reflection) or critical angle", "safe,critical_angle"}};
        r.generate = refract;
        k.push_back(std::move(r));
    }
    k.push_back(function_kind("Rejection", "Rejection", "Math/Vector", {"sg_rejection"}, "A minus its projection onto B"));
    {
        NodeKind t;
        t.name = "Transform"; t.title = "Transform"; t.category = "Math/Vector";
        t.doc = "a position, direction or normal from one space into another; world is measured from the render origin near the camera, absolute_world from the scene's zero point";
        t.ports = {in_port(0, "In", V::Vector3), out_port(1, "Out", V::Vector3)};
        t.settings = {{"from", "enum", "the space the input was made in, as the Position node names it", "object,view,world,tangent,absolute_world,screen"}, {"to", "enum", "the output space", "world,object,view,tangent,absolute_world,screen"},
                      {"conversion", "enum", "position, direction or normal", "position,direction,normal"}, {"normalize", "bool", "normalise directions and normals", ""}, {"version", "number", "the node's version (2: the current conversions)", ""}};
        t.generate = [](NodeContext& ctx) {
            const Node& n = ctx.node();
            const std::string c = n.setting("conversion", "position");
            const int type = c == "direction" ? 1 : c == "normal" ? 2 : 0;
            ctx.line("float3 " + ctx.var(1) + ";");
            transform_statement(ctx, transform_space_index(n.setting("from", "object")), transform_space_index(n.setting("to", "world")), type, n.setting_flag("normalize", true), static_cast<int>(n.setting_number("version", 2)), ctx.input(0) + ".xyz", ctx.var(1));
        };
        k.push_back(std::move(t));
    }
    {
        NodeKind r = function_kind("RotateAboutAxis", "Rotate About Axis", "Math/Vector", {"sg_rotate_about_axis_radians", "sg_rotate_about_axis_degrees"}, "In rotated around Axis by Rotation");
        r.settings = {{"unit", "enum", "the rotation's unit", "radians,degrees"}};
        r.select = [](const Node& n) { return by_setting(n, "unit", {{"radians", "sg_rotate_about_axis_radians"}, {"degrees", "sg_rotate_about_axis_degrees"}}); };
        k.push_back(std::move(r));
    }
    k.push_back(function_kind("SphereMask", "Sphere Mask", "Math/Vector", {"sg_sphere_mask"}, "1 inside a sphere around Center, fading by Hardness"));
    // Wave
    {
        NodeKind w = function_kind("NoiseSineWave", "Noise Sine Wave", "Math/Wave", {"sg_noise_sine_wave_v1", "sg_noise_sine_wave_v0"}, "sin(In) plus a pseudo-random offset in Min Max");
        w.settings = {{"version", "number", "the node's version (0: the original hash, 1: the deterministic one)", ""}};
        w.select = [](const Node& n) -> std::string_view { return n.setting_number("version", 1) == 0 ? "sg_noise_sine_wave_v0" : "sg_noise_sine_wave_v1"; };
        k.push_back(std::move(w));
    }
    k.push_back(function_kind("SawtoothWave", "Sawtooth Wave", "Math/Wave", {"sg_sawtooth_wave"}, "a sawtooth wave"));
    k.push_back(function_kind("SquareWave", "Square Wave", "Math/Wave", {"sg_square_wave"}, "a square wave"));
    k.push_back(function_kind("TriangleWave", "Triangle Wave", "Math/Wave", {"sg_triangle_wave"}, "a triangle wave"));
}

}  // namespace jage::shadergraph
