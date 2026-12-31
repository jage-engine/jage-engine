// The VFX graph library: the kind table, the standard attributes, port resolution and setting checks (manual 49).
#include "jage/vfx/graph_library.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <map>

namespace jage::vfx::graph {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::array<std::string_view, 11> kContextNames = {"Event", "Spawn", "GPUEvent", "Initialize", "Update", "OutputQuad", "OutputMesh", "OutputStripQuad", "OutputEvent", "SubgraphBlocks", "None"};
constexpr std::array<std::string_view, 8> kSettingKinds = {"enum", "number", "integer", "bool", "text", "attribute", "property", "asset"};
constexpr std::array<std::string_view, 4> kRows = {"desktop", "low", "mobile", "web"};

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (start < s.size()) {
        const std::size_t end = std::min(s.find(sep, start), s.size());
        if (end > start) out.push_back(s.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

// a shader graph property's reference as a material names it: _BaseColor, Tint
bool shader_reference_valid(std::string_view r) noexcept {
    if (r.empty() || r.size() > 128 || (r[0] >= '0' && r[0] <= '9')) return false;
    return std::all_of(r.begin(), r.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
}

PortValue default_value(PortType t, std::string_view text) {
    PortValue v;
    if (t == PortType::Curve) {
        v.form = ValueForm::Curve;
        if (text == "one") v.curve = {CurveKey{0, 1, 0, 0}, CurveKey{1, 1, 0, 0}};
        else v.curve = {CurveKey{0, 0, 1, 1}, CurveKey{1, 1, 1, 1}};
        return v;
    }
    if (t == PortType::Gradient) {
        v.form = ValueForm::Gradient;
        v.gradient.colors = {ColorKey{0, schema::Color{1, 1, 1, 1}}, ColorKey{1, schema::Color{1, 1, 1, 1}}};
        v.gradient.alphas = {ParticleAlphaKey{0, 1}, ParticleAlphaKey{1, 1}};
        return v;
    }
    if (is_asset(t)) { v.form = ValueForm::Asset; return v; }
    for (const std::string_view n : split(text, ' ')) {
        double d = 0;
        (void)core::json::read_number(n, d);
        v.numbers.push_back(canonical_number(d));
    }
    const std::size_t count = t == PortType::Dynamic ? 1 : component_count(t);
    if (v.numbers.size() == 1 && count > 1 && !is_shape(t) && t != PortType::Matrix4) v.numbers.resize(count, v.numbers[0]);
    v.numbers.resize(count, 0.0);
    return v;
}

// "name:type=default;..."
std::vector<PortSpec> parse_ports(std::string_view text) {
    std::vector<PortSpec> out;
    for (const std::string_view item : split(text, ';')) {
        const std::size_t colon = item.find(':');
        const std::size_t eq = item.find('=');
        PortSpec p;
        p.name = std::string(item.substr(0, colon));
        p.key = p.name;
        const std::string_view type = item.substr(colon + 1, (eq == std::string_view::npos ? item.size() : eq) - colon - 1);
        if (!port_type_from_name(type, p.type)) { p.name.clear(); p.key.clear(); }
        p.value = default_value(p.type, eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1));
        out.push_back(std::move(p));
    }
    return out;
}

// "name:kind(choice|choice)=default;..."
std::vector<SettingSpec> parse_settings(std::string_view text) {
    std::vector<SettingSpec> out;
    for (const std::string_view item : split(text, ';')) {
        const std::size_t colon = item.find(':');
        const std::size_t eq = item.find('=');
        SettingSpec s;
        s.name = std::string(item.substr(0, colon));
        std::string_view kind = item.substr(colon + 1, (eq == std::string_view::npos ? item.size() : eq) - colon - 1);
        if (const std::size_t paren = kind.find('('); paren != std::string_view::npos) {
            for (const std::string_view c : split(kind.substr(paren + 1, kind.size() - paren - 2), '|')) s.choices.emplace_back(c);
            kind = kind.substr(0, paren);
        }
        for (std::size_t i = 0; i < kSettingKinds.size(); ++i) if (kSettingKinds[i] == kind) s.kind = static_cast<SettingKind>(i);
        const std::string_view def = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
        double number = 0;
        (void)core::json::read_number(def, number);
        switch (s.kind) {
            case SettingKind::Bool: s.value = Value(def == "true"); break;
            case SettingKind::Number: s.value = Value(canonical_number(number)); break;
            case SettingKind::Integer: s.value = Value(static_cast<std::int64_t>(number)); break;
            case SettingKind::Enum: case SettingKind::Text: case SettingKind::Attribute: s.value = Value(def); break;
            case SettingKind::Property: case SettingKind::Asset: s.value = eq == std::string_view::npos ? Value() : Value(def); break;
        }
        if (s.kind == SettingKind::Number) {
            const double d = s.value.as_double();
            if (d == std::floor(d)) s.value = Value(static_cast<std::int64_t>(d));
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::uint16_t context_mask(std::string_view letters) {
    std::uint16_t m = 0;
    for (const char c : letters) {
        switch (c) {
            case 'E': m |= context_bit(ContextKind::Event); break;
            case 'S': m |= context_bit(ContextKind::Spawn); break;
            case 'G': m |= context_bit(ContextKind::GPUEvent); break;
            case 'I': m |= context_bit(ContextKind::Initialize); break;
            case 'U': m |= context_bit(ContextKind::Update); break;
            case 'O': m |= kOutputContexts; break;
            case 'V': m |= context_bit(ContextKind::OutputEvent); break;
            default: break;
        }
    }
    return m;
}

struct Row {
    const char* kind;
    const char* title;
    const char* category;
    char node_class;       // c context, b block, o operator
    std::string where;     // contexts: its ContextKind name; blocks: context letters (E S G I U O V)
    std::string inputs, outputs, settings;
    int flow_in = 0, flow_out = 0;
    bool cpu = true;
    bool dynamic = false;
};

std::vector<Row> rows() {
    const std::string kComposition = "composition:enum(overwrite|add|multiply|blend)=overwrite";
    const std::string kShapeSettings = "placement:enum(surface|volume|thickness_absolute|thickness_relative)=surface;spawn:enum(random|custom)=random;" + kComposition;
    const std::string kSequential = "index_mode:enum(particle_id|custom)=particle_id;wrap:enum(wrap|clamp|mirror)=wrap;" + kComposition;
    const std::string kVelocity = "speed_mode:enum(constant|random)=constant;" + kComposition;
    const std::string kCollideIn = "bounce:float=0.1;friction:float=0;lifetime_loss:float=0;radius:float=0.1";
    const std::string kCollideSettings = "mode:enum(solid|inverted)=solid;radius_mode:enum(none|from_size|custom)=none;rough_surface:bool=false";
    const std::string kOutputIn = "soft_distance:float=0.5;min_size_on_screen:float=0;max_size_on_screen:float=1";
    const std::string kOutputSettings =
        "material:asset;blend:enum(alpha|additive|premultiplied|opaque)=alpha;sort:enum(auto|off|distance|youngest_first|oldest_first)=auto;soft:bool=false;"
        "orientation:enum(face_camera_plane|face_camera_position|along_velocity|fixed_axis|look_at_position|advanced)=face_camera_plane;"
        "flipbook_x:integer=1;flipbook_y:integer=1;flipbook_blend:bool=false;motion_vectors:bool=false;sorting_layer:text=Default;sorting_order:integer=0;"
        "shading:enum(unlit|lit|six_way)=unlit;texture:asset;normal_map:asset;positive_lightmap:asset;negative_lightmap:asset;brightness:number=1;smoothness:number=0.5;metallic:number=0;absorption:number=0;ambient:number=1";
    const std::string kNoise = "coordinate:vector3=0 0 0;frequency:float=1;octaves:int=1;roughness:float=0.5;lacunarity:float=2";
    const std::string kFieldBox = "field:oriented_box=0 0 0 0 0 0 1 1 1";
    std::vector<Row> r = {
        // contexts
        {"Event", "Event", "Context", 'c', "Event", "", "", "name:text=OnPlay", 0, 1},
        {"Spawn", "Spawn", "Context", 'c', "Spawn",
         "loop_duration:float=1;loop_duration_max:float=1;loop_count:int=1;loop_count_max:int=1;delay_before:float=0;delay_before_max:float=0;delay_after:float=0;delay_after_max:float=0", "",
         "loop_duration_mode:enum(infinite|constant|random)=infinite;loop_count_mode:enum(infinite|constant|random)=infinite;delay_before_mode:enum(none|constant|random)=none;delay_after_mode:enum(none|constant|random)=none", 2, 1},
        {"GPUEvent", "GPU Event", "Context", 'c', "GPUEvent", "count:uint=1", "", "", 1, 1},
        {"Initialize", "Initialize Particle", "Context", 'c', "Initialize", "bounds_center:position=0 0 0;bounds_size:vector3=1 1 1;max_lifetime:float=5", "",
         "system:text=;capacity:integer=1024;space:enum(local|world)=local;bounds:enum(fixed|recorded)=fixed;path:enum(auto|cpu|gpu)=auto;data:enum(particles|strips)=particles;"
         "strip_count:integer=1;points_per_strip:integer=64;max_lifetime_mode:enum(derived|authored)=derived", 1, 1},
        {"Update", "Update Particle", "Context", 'c', "Update", "", "", "update_position:bool=true;update_rotation:bool=true;age_particles:bool=true;reap_particles:bool=true", 1, 1},
        {"OutputQuad", "Output Particle Quad", "Context", 'c', "OutputQuad", kOutputIn, "", kOutputSettings, 1, 0},
        {"OutputMesh", "Output Particle Mesh", "Context", 'c', "OutputMesh", kOutputIn, "", kOutputSettings + ";mesh:asset", 1, 0},
        {"OutputStripQuad", "Output Particle Strip Quad", "Context", 'c', "OutputStripQuad", kOutputIn, "", kOutputSettings + ";texture_mode:enum(stretch|repeat_per_segment)=stretch", 1, 0},
        {"OutputEvent", "Output Event", "Context", 'c', "OutputEvent", "", "", "name:text=OnReceived", 1, 0},
        {"SubgraphBlocks", "Sub-graph Blocks", "Context", 'c', "SubgraphBlocks", "", "", "contexts:text=Initialize,Update", 0, 0},
        // attribute blocks
        {"SetAttribute", "Set Attribute", "Attribute", 'b', "IUO", "", "", "attribute:attribute=color;" + kComposition + ";random:enum(off|uniform|per_component)=off;source:enum(slot|source)=slot", 0, 0, true, true},
        {"AttributeFromCurve", "Attribute from Curve", "Attribute", 'b', "IUO", "", "", "attribute:attribute=size;" + kComposition + ";sample:enum(over_life|by_speed|random|random_per_particle|custom)=over_life", 0, 0, true, true},
        {"AttributeFromMap", "Attribute from Map", "Attribute", 'b', "IUO", "", "", "attribute:attribute=color;" + kComposition + ";sample:enum(index|index_relative|sequential|random|random_per_particle)=random", 0, 0, false, true},
        {"InheritSource", "Inherit Source Attribute", "Attribute", 'b', "I", "", "", "attribute:attribute=position"},
        // spawn blocks
        {"ConstantRate", "Constant Spawn Rate", "Spawn", 'b', "S", "rate:float=10", "", ""},
        {"VariableRate", "Variable Spawn Rate", "Spawn", 'b', "S", "rate:float=0;rate_max:float=10;period:float=0;period_max:float=1", "", ""},
        {"SingleBurst", "Single Burst", "Spawn", 'b', "S", "count:float=1;count_max:float=1;delay:float=0;delay_max:float=0", "", "count_mode:enum(constant|random)=constant;delay_mode:enum(constant|random)=constant"},
        {"PeriodicBurst", "Periodic Burst", "Spawn", 'b', "S", "count:float=1;count_max:float=1;period:float=1;period_max:float=1", "", "count_mode:enum(constant|random)=constant;period_mode:enum(constant|random)=constant"},
        {"SpawnOverDistance", "Spawn over Distance", "Spawn", 'b', "S", "position:position=0 0 0;rate_per_unit:float=1;velocity_threshold:float=0", "", ""},
        {"SetSpawnEventAttribute", "Set Spawn Event Attribute", "Spawn", 'b', "S", "", "", "attribute:attribute=color;random:enum(off|uniform|per_component)=off", 0, 0, true, true},
        // position shapes
        {"PositionSphere", "Position (Sphere)", "Position", 'b', "IU", "sphere:sphere=0 0 0 1;arc:float=6.2831855;thickness:float=0.1;arc_sequencer:float=0", "", kShapeSettings},
        {"PositionCircle", "Position (Circle)", "Position", 'b', "IU", "circle:circle=0 0 0 0 0 0 1;arc:float=6.2831855;thickness:float=0.1;arc_sequencer:float=0", "", kShapeSettings},
        {"PositionCone", "Position (Cone)", "Position", 'b', "IU", "cone:cone=0 0 0 0 0 0 1 0.1 1;arc:float=6.2831855;thickness:float=0.1;arc_sequencer:float=0;height_sequencer:float=0", "",
         kShapeSettings + ";height_mode:enum(base|volume)=base"},
        {"PositionBox", "Position (Box)", "Position", 'b', "IU", "box:box=0 0 0 1 1 1;thickness:float=0.1", "", kShapeSettings},
        {"PositionOrientedBox", "Position (Oriented Box)", "Position", 'b', "IU", "oriented_box:oriented_box=0 0 0 0 0 0 1 1 1;thickness:float=0.1", "", kShapeSettings},
        {"PositionLine", "Position (Line)", "Position", 'b', "IU", "line:line=0 0 0 1 0 0;line_sequencer:float=0", "", "spawn:enum(random|custom)=random;" + kComposition},
        {"PositionTorus", "Position (Torus)", "Position", 'b', "IU", "torus:torus=0 0 0 0 0 0 1 0.1;arc:float=6.2831855;thickness:float=0.1;arc_sequencer:float=0", "", kShapeSettings},
        {"PositionSequentialLine", "Position (Sequential Line)", "Position", 'b', "IU", "start:position=0 0 0;end:position=1 0 0;count:uint=64;index:uint=0", "", kSequential},
        {"PositionSequentialCircle", "Position (Sequential Circle)", "Position", 'b', "IU", "center:position=0 0 0;normal:direction=0 0 1;up:direction=0 1 0;radius:float=1;count:uint=64;index:uint=0", "", kSequential},
        {"PositionSequentialGrid", "Position (Sequential Grid)", "Position", 'b', "IU",
         "origin:position=0 0 0;axis_x:vector=1 0 0;axis_y:vector=0 1 0;axis_z:vector=0 0 1;count_x:uint=8;count_y:uint=8;count_z:uint=1;index:uint=0", "", kSequential},
        {"PositionMesh", "Position (Mesh)", "Position", 'b', "IU", "mesh:mesh;index:uint=0", "", "placement:enum(vertex|edge|surface)=vertex;spawn:enum(random|custom)=random;" + kComposition},
        {"PositionSkinnedMesh", "Position (Skinned Mesh)", "Position", 'b', "IU", "mesh:mesh;index:uint=0", "", "placement:enum(vertex|edge|surface)=vertex;spawn:enum(random|custom)=random;" + kComposition},
        {"PositionSdf", "Position (Signed Distance Field)", "Position", 'b', "IU", "sdf:texture3d;" + kFieldBox + ";thickness:float=0.1", "", kShapeSettings, 0, 0, false},
        {"PositionPointCache", "Position (Point Cache)", "Position", 'b', "IU", "point_cache:point_cache;index:uint=0", "", "spawn:enum(random|custom)=random;" + kComposition},
        {"PositionDepth", "Position (Depth Buffer)", "Position", 'b', "IU", "depth_offset:float=0;uv:vector2=0 0", "",
         "mode:enum(random|sequential|custom)=random;cull:enum(none|far_plane|far_and_near)=far_plane;" + kComposition, 0, 0, false},
        // velocity
        {"VelocityDirection", "Velocity from Direction and Speed", "Velocity", 'b', "IU", "direction:direction=0 1 0;speed:float=1;speed_max:float=1;direction_blend:float=0", "", kVelocity},
        {"VelocityRandom", "Velocity (Random Direction)", "Velocity", 'b', "IU", "speed:float=1;speed_max:float=1", "", kVelocity},
        {"VelocitySpherical", "Velocity (Spherical)", "Velocity", 'b', "IU", "center:position=0 0 0;speed:float=1;speed_max:float=1", "", kVelocity},
        {"VelocityTangent", "Velocity (Tangent)", "Velocity", 'b', "IU", "axis:line=0 0 0 0 1 0;speed:float=1;speed_max:float=1", "", kVelocity},
        // forces
        {"Gravity", "Gravity", "Force", 'b', "U", "force:vector=0 -9.81 0", "", ""},
        {"Force", "Force", "Force", 'b', "U", "force:vector=1 0 0;drag:float=1", "", "mode:enum(absolute|relative)=absolute"},
        {"LinearDrag", "Linear Drag", "Force", 'b', "U", "drag:float=0.5", "", "use_mass:bool=true;use_size:bool=false"},
        {"Turbulence", "Turbulence", "Force", 'b', "U", kFieldBox + ";intensity:float=1;drag:float=1;frequency:float=1;octaves:int=1;roughness:float=0.5;lacunarity:float=2", "",
         "noise:enum(value|gradient|cellular)=value;mode:enum(absolute|relative)=relative"},
        {"ConformToSphere", "Conform to Sphere", "Force", 'b', "U", "sphere:sphere=0 0 0 1;attraction_speed:float=5;attraction_force:float=20;stick_distance:float=0.1;stick_force:float=50", "", ""},
        {"ConformToSdf", "Conform to Signed Distance Field", "Force", 'b', "U", "sdf:texture3d;" + kFieldBox + ";attraction_speed:float=5;attraction_force:float=20;stick_distance:float=0.1;stick_force:float=50", "", "", 0, 0, false},
        {"VectorFieldForce", "Vector Field Force", "Force", 'b', "U", "field_texture:texture3d;" + kFieldBox + ";intensity:float=1;drag:float=1", "",
         "mode:enum(absolute|relative)=relative;encoding:enum(unsigned_normalized|signed)=signed", 0, 0, false},
        // collision and kill
        {"CollidePlane", "Collide with Plane", "Collision", 'b', "U", "plane:plane=0 0 0 0 1 0;" + kCollideIn, "", kCollideSettings},
        {"CollideSphere", "Collide with Sphere", "Collision", 'b', "U", "sphere:sphere=0 0 0 1;" + kCollideIn, "", kCollideSettings},
        {"CollideBox", "Collide with Box", "Collision", 'b', "U", "box:box=0 0 0 1 1 1;" + kCollideIn, "", kCollideSettings},
        {"CollideCone", "Collide with Cone", "Collision", 'b', "U", "cone:cone=0 0 0 0 0 0 1 0.1 1;" + kCollideIn, "", kCollideSettings},
        {"CollideSdf", "Collide with Signed Distance Field", "Collision", 'b', "U", "sdf:texture3d;" + kFieldBox + ";" + kCollideIn, "", kCollideSettings, 0, 0, false},
        {"CollideDepth", "Collide with Depth Buffer", "Collision", 'b', "U", "surface_thickness:float=1;" + kCollideIn, "", kCollideSettings},
        {"KillBox", "Kill (Box)", "Collision", 'b', "IU", "box:box=0 0 0 1 1 1", "", "mode:enum(solid|inverted)=solid"},
        {"KillSphere", "Kill (Sphere)", "Collision", 'b', "IU", "sphere:sphere=0 0 0 1", "", "mode:enum(solid|inverted)=solid"},
        // triggers
        {"TriggerEventOnDie", "Trigger Event on Die", "Trigger", 'b', "U", "count:uint=1", "", "", 0, 1},
        {"TriggerEventOnCollide", "Trigger Event on Collide", "Trigger", 'b', "U", "count:uint=1", "", "", 0, 1},
        {"TriggerEventRate", "Trigger Event Rate", "Trigger", 'b', "U", "rate:float=10", "", "mode:enum(over_time|over_distance)=over_time", 0, 1},
        {"TriggerEventAlways", "Trigger Event Always", "Trigger", 'b', "U", "count:uint=1", "", "", 0, 1},
        // output blocks
        {"Orient", "Orient", "Output", 'b', "O", "", "", "mode:enum(face_camera_plane|face_camera_position|along_velocity|fixed_axis|look_at_position|advanced)=face_camera_plane;axes:enum(zy|yz|zx|xz|xy|yx)=zy", 0, 0, true, true},
        {"CameraFade", "Camera Fade", "Output", 'b', "O", "fade_in_distance:float=0.5;fade_out_distance:float=0.1", "", "fade:enum(alpha|color|color_and_alpha)=alpha;cull:bool=true"},
        {"FlipbookPlayer", "Flipbook Player", "Output", 'b', "UO", "frame_rate:float=25;frame_curve:curve=ramp", "", "mode:enum(constant|curve)=constant"},
        {"ShaderGraphProperty", "Set Shader Graph Property", "Output", 'b', "O", "", "", "reference:text=_Color;type:enum(float|vector2|vector3|vector4|color|texture2d)=float", 0, 0, true, true},
        {"SubgraphBlock", "Sub-graph Block", "Sub-graph", 'b', "SIUO", "", "", "graph:asset", 0, 0, true, true},
        // operators: math
        {"Add", "Add", "Math/Arithmetic", 'o', "", "a:dynamic=0;b:dynamic=0", "out:dynamic", ""},
        {"Subtract", "Subtract", "Math/Arithmetic", 'o', "", "a:dynamic=0;b:dynamic=0", "out:dynamic", ""},
        {"Multiply", "Multiply", "Math/Arithmetic", 'o', "", "a:dynamic=1;b:dynamic=1", "out:dynamic", ""},
        {"Divide", "Divide", "Math/Arithmetic", 'o', "", "a:dynamic=1;b:dynamic=1", "out:dynamic", ""},
        {"Modulo", "Modulo", "Math/Arithmetic", 'o', "", "a:dynamic=0;b:dynamic=1", "out:dynamic", ""},
        {"Negate", "Negate", "Math/Arithmetic", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"OneMinus", "One Minus", "Math/Arithmetic", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Reciprocal", "Reciprocal", "Math/Arithmetic", 'o', "", "x:dynamic=1", "out:dynamic", ""},
        {"Power", "Power", "Math/Arithmetic", 'o', "", "base:dynamic=1;exponent:dynamic=1", "out:dynamic", ""},
        {"SquareRoot", "Square Root", "Math/Arithmetic", 'o', "", "x:dynamic=1", "out:dynamic", ""},
        {"Exponent", "Exponent", "Math/Arithmetic", 'o', "", "x:dynamic=0", "out:dynamic", "base:enum(e|two)=e"},
        {"Logarithm", "Logarithm", "Math/Arithmetic", 'o', "", "x:dynamic=1", "out:dynamic", "base:enum(e|two|ten)=e"},
        {"Minimum", "Minimum", "Math/Clamp", 'o', "", "a:dynamic=0;b:dynamic=0", "out:dynamic", ""},
        {"Maximum", "Maximum", "Math/Clamp", 'o', "", "a:dynamic=0;b:dynamic=0", "out:dynamic", ""},
        {"Clamp", "Clamp", "Math/Clamp", 'o', "", "x:dynamic=0;min:dynamic=0;max:dynamic=1", "out:dynamic", ""},
        {"Saturate", "Saturate", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Absolute", "Absolute", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Sign", "Sign", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Floor", "Floor", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Ceiling", "Ceiling", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Round", "Round", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Fraction", "Fraction", "Math/Clamp", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Lerp", "Lerp", "Math/Interpolation", 'o', "", "a:dynamic=0;b:dynamic=1;t:dynamic=0.5", "out:dynamic", ""},
        {"Smoothstep", "Smoothstep", "Math/Interpolation", 'o', "", "edge0:dynamic=0;edge1:dynamic=1;x:dynamic=0.5", "out:dynamic", ""},
        {"Remap", "Remap", "Math/Interpolation", 'o', "", "x:dynamic=0.5;old_min:dynamic=0;old_max:dynamic=1;new_min:dynamic=0;new_max:dynamic=1", "out:dynamic", "clamp:bool=false"},
        {"Sine", "Sine", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Cosine", "Cosine", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"Tangent", "Tangent", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"ArcSine", "Arc Sine", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"ArcCosine", "Arc Cosine", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"ArcTangent", "Arc Tangent", "Math/Trigonometry", 'o', "", "x:dynamic=0", "out:dynamic", ""},
        {"ArcTangent2", "Arc Tangent 2", "Math/Trigonometry", 'o', "", "y:dynamic=0;x:dynamic=1", "out:dynamic", ""},
        {"Pi", "Pi", "Math/Constants", 'o', "", "", "out:float", ""},
        {"Compare", "Compare", "Math/Logic", 'o', "", "left:float=0;right:float=0", "out:bool", "condition:enum(equal|not_equal|less|less_or_equal|greater|greater_or_equal)=equal"},
        {"Branch", "Branch", "Math/Logic", 'o', "", "predicate:bool=0;true:dynamic=1;false:dynamic=0", "out:dynamic", ""},
        {"And", "And", "Math/Logic", 'o', "", "a:bool=0;b:bool=0", "out:bool", ""},
        {"Or", "Or", "Math/Logic", 'o', "", "a:bool=0;b:bool=0", "out:bool", ""},
        {"Xor", "Xor", "Math/Logic", 'o', "", "a:bool=0;b:bool=0", "out:bool", ""},
        {"Not", "Not", "Math/Logic", 'o', "", "x:bool=0", "out:bool", ""},
        {"BitwiseAnd", "Bitwise And", "Math/Bitwise", 'o', "", "a:uint=0;b:uint=0", "out:uint", ""},
        {"BitwiseOr", "Bitwise Or", "Math/Bitwise", 'o', "", "a:uint=0;b:uint=0", "out:uint", ""},
        {"BitwiseXor", "Bitwise Xor", "Math/Bitwise", 'o', "", "a:uint=0;b:uint=0", "out:uint", ""},
        {"BitwiseComplement", "Bitwise Complement", "Math/Bitwise", 'o', "", "x:uint=0", "out:uint", ""},
        {"BitwiseLeftShift", "Bitwise Left Shift", "Math/Bitwise", 'o', "", "x:uint=0;n:uint=0", "out:uint", ""},
        {"BitwiseRightShift", "Bitwise Right Shift", "Math/Bitwise", 'o', "", "x:uint=0;n:uint=0", "out:uint", ""},
        {"Inline", "Inline Value", "Math/Constants", 'o', "", "", "", "type:enum(float|int|uint|bool|vector2|vector3|vector4|color|position|direction|vector|matrix4|curve|gradient)=float", 0, 0, true, true},
        // operators: vector
        {"Dot", "Dot Product", "Vector", 'o', "", "a:dynamic=0;b:dynamic=0", "out:float", ""},
        {"Cross", "Cross Product", "Vector", 'o', "", "a:vector3=1 0 0;b:vector3=0 1 0", "out:vector3", ""},
        {"Length", "Length", "Vector", 'o', "", "x:dynamic=0", "out:float", ""},
        {"Normalize", "Normalize", "Vector", 'o', "", "x:dynamic=1", "out:dynamic", ""},
        {"Distance", "Distance", "Vector", 'o', "", "a:dynamic=0;b:dynamic=0", "out:float", ""},
        {"Swizzle", "Swizzle", "Vector", 'o', "", "x:vector4=0 0 0 0", "", "mask:text=xyzw", 0, 0, true, true},
        {"Append", "Append Vector", "Vector", 'o', "", "a:dynamic=0;b:dynamic=0", "out:dynamic", ""},
        {"Split", "Split Vector", "Vector", 'o', "", "x:vector4=0 0 0 0", "x:float;y:float;z:float;w:float", ""},
        {"Rotate2D", "Rotate 2D", "Vector", 'o', "", "uv:vector2=0 0;center:vector2=0.5 0.5;angle:float=0", "out:vector2", ""},
        {"Rotate3D", "Rotate 3D", "Vector", 'o', "", "position:vector3=0 0 0;center:position=0 0 0;axis:direction=0 1 0;angle:float=0", "out:vector3", ""},
        {"LookAt", "Look At", "Vector", 'o', "", "from:position=0 0 0;to:position=0 0 1;up:direction=0 1 0", "out:matrix4", ""},
        {"ChangeSpace", "Change Space", "Vector", 'o', "", "x:vector=0 0 0", "out:vector", "space:enum(local|world|view)=world"},
        // operators: random and noise
        {"Random", "Random Number", "Random and Noise", 'o', "", "min:float=0;max:float=1;seed:uint=0", "out:float", "mode:enum(per_particle|per_component|constant|per_particle_strip)=per_particle"},
        {"Noise", "Noise", "Random and Noise", 'o', "", kNoise + ";range:vector2=-1 1", "noise:float;derivatives:vector3", "type:enum(value|gradient|cellular)=value;dimensions:enum(one|two|three)=three"},
        {"CurlNoise", "Curl Noise", "Random and Noise", 'o', "", kNoise + ";amplitude:float=1", "noise:vector3", "type:enum(value|gradient|cellular)=value;dimensions:enum(two|three)=three"},
        // operators: sampling
        {"SampleCurve", "Sample Curve", "Sampling", 'o', "", "curve:curve=ramp;time:float=0", "out:float", ""},
        {"SampleGradient", "Sample Gradient", "Sampling", 'o', "", "gradient:gradient=white;time:float=0", "out:color", ""},
        {"SampleTexture2D", "Sample Texture 2D", "Sampling", 'o', "", "texture:texture2d;uv:vector2=0 0;mip_level:float=0", "out:color", "", 0, 0, false},
        {"SampleTexture3D", "Sample Texture 3D", "Sampling", 'o', "", "texture:texture3d;uvw:vector3=0 0 0;mip_level:float=0", "out:color", "", 0, 0, false},
        {"SampleCubemap", "Sample Cubemap", "Sampling", 'o', "", "cubemap:cubemap;direction:direction=0 0 1;mip_level:float=0", "out:color", "", 0, 0, false},
        {"SampleMesh", "Sample Mesh", "Sampling", 'o', "", "mesh:mesh;index:uint=0", "position:position;normal:direction;color:color;uv:vector2", "placement:enum(vertex|edge|surface)=vertex"},
        {"SampleSkinnedMesh", "Sample Skinned Mesh", "Sampling", 'o', "", "mesh:mesh;index:uint=0", "position:position;normal:direction;color:color;uv:vector2", "placement:enum(vertex|edge|surface)=vertex"},
        {"SampleSdf", "Sample Signed Distance Field", "Sampling", 'o', "", "sdf:texture3d;" + kFieldBox + ";position:position=0 0 0", "distance:float;direction:direction", "", 0, 0, false},
        {"SamplePointCache", "Sample Point Cache", "Sampling", 'o', "", "point_cache:point_cache;index:uint=0", "position:position;color:color;count:uint", ""},
        {"SampleSceneDepth", "Sample Scene Depth", "Sampling", 'o', "", "uv:vector2=0 0", "depth:float;position:position", "", 0, 0, false},
        {"SampleSceneColor", "Sample Scene Colour", "Sampling", 'o', "", "uv:vector2=0 0", "color:color", "", 0, 0, false},
        // operators: context values
        {"AgeOverLifetime", "Age over Lifetime", "Context Values", 'o', "", "", "out:float", ""},
        {"DeltaTime", "Delta Time", "Context Values", 'o', "", "", "out:float", ""},
        {"TotalTime", "Total Time", "Context Values", 'o', "", "", "out:float", ""},
        {"ParticleTotalTime", "Particle Total Time", "Context Values", 'o', "", "", "out:float", ""},
        {"SceneWind", "Scene Wind", "Context Values", 'o', "", "position:position=0 0 0", "velocity:vector;gust:float", ""},
        {"MainCamera", "Main Camera", "Context Values", 'o', "", "", "position:position;forward:direction;up:direction;right:direction;field_of_view:float;near:float;far:float;aspect:float;pixel_size:vector2", ""},
        {"LocalToWorld", "Local to World", "Context Values", 'o', "", "", "out:matrix4", ""},
        {"WorldToLocal", "World to Local", "Context Values", 'o', "", "", "out:matrix4", ""},
        {"SystemSeed", "System Seed", "Context Values", 'o', "", "", "out:uint", ""},
        {"Property", "Property", "Context Values", 'o', "", "", "", "property:property", 0, 0, true, true},
        {"GetAttribute", "Get Attribute", "Context Values", 'o', "", "", "", "attribute:attribute=position;location:enum(current|source)=current", 0, 0, true, true},
        // operators: sub-graphs
        {"Subgraph", "Sub-graph Operator", "Sub-graph", 'o', "", "", "", "graph:asset", 0, 0, true, true},
        {"SubgraphOutput", "Sub-graph Output", "Sub-graph", 'o', "", "", "", "outputs:text=out:float", 0, 0, true, true},
        // canvas
        {"Note", "Note", "Canvas", 'o', "", "", "", "text:text=;width:number=240;height:number=120"},
    };
    return r;
}

std::vector<NodeKind> build_kinds() {
    std::vector<NodeKind> out;
    for (const Row& r : rows()) {
        NodeKind k;
        k.kind = r.kind;
        k.title = r.title;
        k.category = r.category;
        k.node_class = r.node_class == 'c' ? NodeClass::Context : r.node_class == 'b' ? NodeClass::Block : NodeClass::Operator;
        if (k.node_class == NodeClass::Context) {
            for (std::size_t i = 0; i < kContextNames.size(); ++i) if (kContextNames[i] == r.where) k.context = static_cast<ContextKind>(i);
        } else if (k.node_class == NodeClass::Block) {
            k.contexts = context_mask(r.where);
        }
        k.inputs = parse_ports(r.inputs);
        k.outputs = parse_ports(r.outputs);
        k.settings = parse_settings(r.settings);
        k.flow_inputs = r.flow_in;
        k.flow_outputs = r.flow_out;
        k.cpu_form = r.cpu;
        k.settings_shape_ports = r.dynamic || std::any_of(k.settings.begin(), k.settings.end(), [](const SettingSpec& sp) { return sp.name == "composition"; });
        out.push_back(std::move(k));
    }
    return out;
}

const std::vector<NodeKind>& kinds() {
    static const std::vector<NodeKind> k = build_kinds();
    return k;
}

// the standard attributes in table order
constexpr double kZero[] = {0, 0, 0};
constexpr double kOne[] = {1, 1, 1};
constexpr double kSizeDefault[] = {0.1};
constexpr double kAxisX[] = {1, 0, 0};
constexpr double kAxisY[] = {0, 1, 0};
constexpr double kAxisZ[] = {0, 0, 1};
constexpr double kTrue[] = {1};
constexpr std::uint16_t kAll = 0xffff;
constexpr std::uint16_t kInitOnly = context_bit(ContextKind::Initialize);
const std::array<AttributeInfo, 29> kAttributes = {{
    {"position", PortType::Position, false, kAll, kZero},
    {"targetPosition", PortType::Position, false, kAll, kZero},
    {"velocity", PortType::Vector, false, kAll, kZero},
    {"direction", PortType::Vector, false, kAll, kZero},
    {"age", PortType::Float, false, kAll, {kZero, 1}},
    {"lifetime", PortType::Float, false, kAll, {kOne, 1}},
    {"alive", PortType::Bool, false, kAll, kTrue},
    {"size", PortType::Float, false, kAll, kSizeDefault},
    {"scale", PortType::Vector3, false, kAll, kOne},
    {"pivot", PortType::Vector3, false, kAll, kZero},
    {"angle", PortType::Vector3, false, kAll, kZero},
    {"angularVelocity", PortType::Vector3, false, kAll, kZero},
    {"color", PortType::Vector3, false, kAll, kOne},
    {"alpha", PortType::Float, false, kAll, {kOne, 1}},
    {"texIndex", PortType::Float, false, kAll, {kZero, 1}},
    {"mass", PortType::Float, false, kAll, {kOne, 1}},
    {"axisX", PortType::Vector3, false, kAll, kAxisX},
    {"axisY", PortType::Vector3, false, kAll, kAxisY},
    {"axisZ", PortType::Vector3, false, kAll, kAxisZ},
    {"particleId", PortType::Uint, true, kAll, {kZero, 1}},
    {"seed", PortType::Uint, true, kAll, {kZero, 1}},
    {"spawnCount", PortType::Float, true, kInitOnly, {kZero, 1}},
    {"spawnTime", PortType::Float, true, kInitOnly, {kZero, 1}},
    {"spawnIndex", PortType::Uint, true, kInitOnly, {kZero, 1}},
    {"stripIndex", PortType::Uint, true, kAll, {kZero, 1}},
    {"particleIndexInStrip", PortType::Uint, true, kAll, {kZero, 1}},
    {"collisionCount", PortType::Uint, true, kAll, {kZero, 1}},
    {"collisionPosition", PortType::Position, true, kAll, kZero},
    {"collisionNormal", PortType::Direction, true, kAll, kAxisY},
}};
const std::array<AttributeInfo, 29>& attribute_table() noexcept { return kAttributes; }

PortValue attribute_default(const Graph& g, std::string_view name, PortType type) {
    PortValue v;
    if (const AttributeInfo* a = find_standard_attribute(name)) v.numbers.assign(a->value.begin(), a->value.end());
    (void)g;
    v.numbers.resize(component_count(type), 0.0);
    return v;
}

void add_port(std::vector<PortSpec>& ports, std::string key, std::string name, PortType type, PortValue value) { ports.push_back(PortSpec{std::move(key), std::move(name), type, std::move(value)}); }
PortValue zeros(PortType t) { return default_value(t, {}); }

bool parse_outputs(std::string_view text, std::vector<PortSpec>& out, std::string& error) {
    for (const std::string_view item : split(text, ';')) {
        const std::size_t colon = item.find(':');
        PortType t = PortType::Float;
        if (colon == std::string_view::npos || colon == 0 || !port_type_from_name(item.substr(colon + 1), t) || t == PortType::Dynamic) { error = "outputs: name:type entries, got '" + std::string(item) + "'"; return false; }
        const std::string name(item.substr(0, colon));
        if (!port_key_valid(name) || find_port(out, name) != nullptr) { error = "outputs: '" + name + "' is not a unique port key"; return false; }
        add_port(out, name, name, t, zeros(t));
    }
    return true;
}

}  // namespace

std::string_view context_kind_name(ContextKind k) noexcept { return kContextNames[std::min<std::size_t>(static_cast<std::size_t>(k), kContextNames.size() - 1)]; }

std::span<const NodeKind> node_kinds() { return kinds(); }
const PortSpec* find_port(const std::vector<PortSpec>& ports, std::string_view key) noexcept {
    for (const PortSpec& p : ports) if (p.key == key) return &p;
    return nullptr;
}

namespace {
constexpr PortRule kPortRules[] = {
    {"SetAttribute", "value", false, "attribute", "random=off source=slot"},
    {"SetAttribute", "min", false, "attribute", "random=uniform|per_component source=slot"},
    {"SetAttribute", "max", false, "attribute", "random=uniform|per_component source=slot"},
    {"SetAttribute", "blend", false, "float", "composition=blend"},
    {"SetSpawnEventAttribute", "value", false, "attribute", "random=off"},
    {"SetSpawnEventAttribute", "min", false, "attribute", "random=uniform|per_component"},
    {"SetSpawnEventAttribute", "max", false, "attribute", "random=uniform|per_component"},
    {"AttributeFromCurve", "gradient", false, "gradient", "attribute=color"},
    {"AttributeFromCurve", "curve", false, "curve", "attribute of one component"},
    {"AttributeFromCurve", "curve_x", false, "curve", "attribute of 2 to 4 components (curve_y, curve_z, curve_w for the further components)"},
    {"AttributeFromCurve", "curve_y", false, "curve", "attribute of 2 to 4 components"},
    {"AttributeFromCurve", "curve_z", false, "curve", "attribute of 3 or 4 components"},
    {"AttributeFromCurve", "curve_w", false, "curve", "attribute of 4 components"},
    {"AttributeFromCurve", "speed_range", false, "vector2", "sample=by_speed"},
    {"AttributeFromCurve", "sample_time", false, "float", "sample=custom"},
    {"AttributeFromCurve", "blend", false, "float", "composition=blend"},
    {"AttributeFromMap", "map", false, "texture2d", "always"},
    {"AttributeFromMap", "value_scale", false, "attribute", "always"},
    {"AttributeFromMap", "value_bias", false, "attribute", "always"},
    {"AttributeFromMap", "index", false, "uint", "sample=index"},
    {"AttributeFromMap", "relative", false, "float", "sample=index_relative"},
    {"AttributeFromMap", "blend", false, "float", "composition=blend"},
    {"GetAttribute", "value", true, "attribute", "always"},
    {"Property", "value", true, "property", "always (named after the property)"},
    {"Inline", "value", false, "setting type", "always"},
    {"Inline", "value", true, "setting type", "always"},
    {"ShaderGraphProperty", "value", false, "setting type", "always (named after the reference)"},
    {"Orient", "up", false, "direction", "mode=fixed_axis|advanced"},
    {"Orient", "position", false, "position", "mode=look_at_position"},
    {"Orient", "front", false, "direction", "mode=advanced"},
    {"Swizzle", "out", true, "float to vector4 by the mask's length", "always"},
    {"SubgraphOutput", "<name>", false, "the type its outputs setting names", "one per entry of outputs (name:type;...)"},
    {"Subgraph", "<property id>", false, "sub-graph", "one per exposed property of the sub-graph, named after it"},
    {"Subgraph", "<name>", true, "sub-graph", "one per entry of the sub-graph's SubgraphOutput"},
    {"SubgraphBlock", "<property id>", false, "sub-graph", "one per exposed property of the sub-graph, named after it"},
};
}  // namespace
std::span<const PortRule> port_rules() noexcept { return kPortRules; }
const NodeKind* find_kind(std::string_view kind) noexcept {
    for (const NodeKind& k : kinds()) if (k.kind == kind) return &k;
    return nullptr;
}
const SettingSpec* find_setting(const NodeKind& k, std::string_view name) noexcept {
    for (const SettingSpec& s : k.settings) if (s.name == name) return &s;
    return nullptr;
}

std::span<const AttributeInfo> standard_attributes() noexcept { return attribute_table(); }
const AttributeInfo* find_standard_attribute(std::string_view name) noexcept {
    for (const AttributeInfo& a : attribute_table()) if (a.name == name) return &a;
    return nullptr;
}
bool attribute_type(const Graph& g, std::string_view name, PortType& out) noexcept {
    if (const AttributeInfo* a = find_standard_attribute(name)) { out = a->type; return true; }
    if (const CustomAttribute* c = g.find_attribute(name)) { out = attribute_port_type(c->type); return true; }
    return false;
}

Value default_settings(const NodeKind& k) {
    Object o;
    for (const SettingSpec& s : k.settings) if (!s.value.is_null()) o.emplace_back(s.name, s.value);
    Value out;
    if (!canonical_json(Value(std::move(o)), out)) return Value(Object{});
    return out;
}

bool node_ports(const Graph& g, const Node& n, NodePorts& out, std::string& error, const SubgraphResolver* subgraphs) {
    out = NodePorts{};
    const NodeKind* k = find_kind(n.kind);
    if (k == nullptr) { error = "unknown kind " + n.kind; return false; }
    out.inputs = k->inputs;
    out.outputs = k->outputs;
    if (!k->settings_shape_ports) return true;
    auto setting = [&](std::string_view key) {
        const SettingSpec* s = find_setting(*k, key);
        return n.setting(key, s != nullptr && s->value.type() == Type::String ? std::string_view(s->value.as_string()) : std::string_view{});
    };
    const std::string attribute = setting("attribute");
    PortType at = PortType::Float;
    const bool attribute_known = !attribute.empty() && attribute_type(g, attribute, at);
    const bool blend = setting("composition") == "blend";
    if (n.kind == "SetAttribute" || n.kind == "SetSpawnEventAttribute") {
        if (!attribute_known) { error = "unknown attribute '" + attribute + "'"; return false; }
        if (setting("source") != "source") {
            if (setting("random") == "off") add_port(out.inputs, "value", attribute, at, attribute_default(g, attribute, at));
            else { add_port(out.inputs, "min", "min", at, zeros(at)); add_port(out.inputs, "max", "max", at, attribute_default(g, attribute, at)); }
        }
        if (blend) add_port(out.inputs, "blend", "blend", PortType::Float, default_value(PortType::Float, "0.5"));
    } else if (n.kind == "AttributeFromCurve") {
        if (!attribute_known) { error = "unknown attribute '" + attribute + "'"; return false; }
        if (attribute == "color") add_port(out.inputs, "gradient", "gradient", PortType::Gradient, default_value(PortType::Gradient, {}));
        else if (component_count(at) <= 1) add_port(out.inputs, "curve", "curve", PortType::Curve, default_value(PortType::Curve, "ramp"));
        else {
            static constexpr std::array<std::string_view, 4> kAxes = {"curve_x", "curve_y", "curve_z", "curve_w"};
            for (std::uint32_t i = 0; i < component_count(at) && i < 4; ++i) add_port(out.inputs, std::string(kAxes[i]), std::string(kAxes[i]), PortType::Curve, default_value(PortType::Curve, "ramp"));
        }
        const std::string sample = setting("sample");
        if (sample == "by_speed") add_port(out.inputs, "speed_range", "speed_range", PortType::Vector2, default_value(PortType::Vector2, "0 1"));
        if (sample == "custom") add_port(out.inputs, "sample_time", "sample_time", PortType::Float, zeros(PortType::Float));
        if (blend) add_port(out.inputs, "blend", "blend", PortType::Float, default_value(PortType::Float, "0.5"));
    } else if (n.kind == "AttributeFromMap") {
        if (!attribute_known) { error = "unknown attribute '" + attribute + "'"; return false; }
        add_port(out.inputs, "map", "map", PortType::Texture2D, zeros(PortType::Texture2D));
        add_port(out.inputs, "value_scale", "value_scale", at, default_value(at, "1"));
        add_port(out.inputs, "value_bias", "value_bias", at, zeros(at));
        const std::string sample = setting("sample");
        if (sample == "index") add_port(out.inputs, "index", "index", PortType::Uint, zeros(PortType::Uint));
        if (sample == "index_relative") add_port(out.inputs, "relative", "relative", PortType::Float, zeros(PortType::Float));
        if (blend) add_port(out.inputs, "blend", "blend", PortType::Float, default_value(PortType::Float, "0.5"));
    } else if (n.kind == "GetAttribute") {
        if (!attribute_known) { error = "unknown attribute '" + attribute + "'"; return false; }
        add_port(out.outputs, "value", attribute, at, zeros(at));
    } else if (n.kind == "Property") {
        const Property* p = g.find_property(n.setting("property"));
        if (p == nullptr) { error = "unknown property '" + n.setting("property") + "'"; return false; }
        add_port(out.outputs, "value", p->name, property_port_type(p->type), p->value);
    } else if (n.kind == "Inline") {
        PortType t = PortType::Float;
        if (!port_type_from_name(setting("type"), t)) { error = "type: unknown"; return false; }
        const PortValue v = default_value(t, t == PortType::Curve ? "ramp" : "");
        add_port(out.inputs, "value", "value", t, v);
        add_port(out.outputs, "value", "value", t, v);
    } else if (n.kind == "ShaderGraphProperty") {
        PortType t = PortType::Float;
        if (!port_type_from_name(setting("type"), t)) { error = "type: unknown"; return false; }
        add_port(out.inputs, "value", setting("reference"), t, default_value(t, t == PortType::Color ? "1 1 1 1" : ""));
    } else if (n.kind == "Orient") {
        const std::string mode = setting("mode");
        if (mode == "fixed_axis") add_port(out.inputs, "up", "up", PortType::Direction, default_value(PortType::Direction, "0 1 0"));
        if (mode == "look_at_position") add_port(out.inputs, "position", "position", PortType::Position, zeros(PortType::Position));
        if (mode == "advanced") {
            add_port(out.inputs, "front", "front", PortType::Direction, default_value(PortType::Direction, "0 0 1"));
            add_port(out.inputs, "up", "up", PortType::Direction, default_value(PortType::Direction, "0 1 0"));
        }
    } else if (n.kind == "Swizzle") {
        const std::string mask = setting("mask");
        if (mask.empty() || mask.size() > 4 || mask.find_first_not_of("xyzwrgba") != std::string::npos) { error = "mask: 1 to 4 of x y z w (or r g b a)"; return false; }
        static constexpr std::array<PortType, 4> kVec = {PortType::Float, PortType::Vector2, PortType::Vector3, PortType::Vector4};
        add_port(out.outputs, "out", "out", kVec[mask.size() - 1], zeros(kVec[mask.size() - 1]));
    } else if (n.kind == "SubgraphOutput") {
        if (!parse_outputs(setting("outputs"), out.inputs, error)) return false;
    } else if (n.kind == "Subgraph" || n.kind == "SubgraphBlock") {
        const std::string ref = n.setting("graph");
        const Graph* sub = subgraphs != nullptr && *subgraphs && !ref.empty() ? (*subgraphs)(ref) : nullptr;
        if (sub == nullptr) { error = ref.empty() ? "no sub-graph set" : "sub-graph '" + ref + "' not resolved"; return false; }
        const GraphKind want = n.kind == "Subgraph" ? GraphKind::Operator : GraphKind::Block;
        if (sub->kind != want) { error = "sub-graph '" + ref + "' is not a " + std::string(want == GraphKind::Operator ? "operator" : "block") + " sub-graph"; return false; }
        for (const Property& p : sub->properties)
            if (p.exposed) add_port(out.inputs, p.id, p.name, property_port_type(p.type), p.value);
        if (want == GraphKind::Operator)
            for (const Node& sn : sub->nodes)
                if (sn.kind == "SubgraphOutput" && !parse_outputs(sn.setting("outputs", "out:float"), out.outputs, error)) return false;
    }
    if (blend && find_port(out.inputs, "blend") == nullptr) add_port(out.inputs, "blend", "blend", PortType::Float, default_value(PortType::Float, "0.5"));
    return true;
}

bool setting_valid(const Graph& g, const NodeKind& k, std::string_view name, const Value& value, std::string& error) {
    if (name == "motion_vectors" && k.context != ContextKind::OutputQuad && value.type() == Type::Bool && value.as_bool()) {
        error = "motion_vectors requires a quad output";
        return false;
    }
    if (name == "shading" && k.context == ContextKind::OutputMesh && value.type() == Type::String && value.as_string() == "six_way") {
        error = "six_way requires a quad or strip output";
        return false;
    }
    const SettingSpec* s = find_setting(k, name);
    const std::string label = std::string(name);
    if (s == nullptr) { error = "setting " + label + ": " + k.kind + " has no such setting"; return false; }
    switch (s->kind) {
        case SettingKind::Enum: {
            if (value.type() != Type::String || std::find(s->choices.begin(), s->choices.end(), value.as_string()) == s->choices.end()) {
                std::string list;
                for (const std::string& c : s->choices) list += (list.empty() ? "" : ", ") + c;
                error = "setting " + label + ": one of " + list;
                return false;
            }
            return true;
        }
        case SettingKind::Number:
            if (!value.is_number() || !std::isfinite(value.as_double())) { error = "setting " + label + ": a number"; return false; }
            if (name == "brightness" && (value.as_double() < 0 || value.as_double() > 1000)) { error = "setting " + label + ": 0 to 1000"; return false; }
            if ((name == "smoothness" || name == "metallic" || name == "absorption") && (value.as_double() < 0 || value.as_double() > 1)) { error = "setting " + label + ": 0 to 1"; return false; }
            if (name == "ambient" && (value.as_double() < 0 || value.as_double() > 4)) { error = "setting " + label + ": 0 to 4"; return false; }
            return true;
        case SettingKind::Integer: {
            const double d = value.is_number() ? value.as_double() : 0.5;
            if (!value.is_number() || d != std::floor(d) || d < -2147483648.0 || d > 2147483647.0) { error = "setting " + label + ": an integer"; return false; }
            if ((name == "capacity" || name == "strip_count" || name == "flipbook_x" || name == "flipbook_y") && (d < 1 || d > 16777216)) { error = "setting " + label + ": 1 to 16777216"; return false; }
            if (name == "points_per_strip" && (d < 2 || d > 65536)) { error = "setting " + label + ": 2 to 65536"; return false; }
            return true;
        }
        case SettingKind::Bool:
            if (value.type() != Type::Bool) { error = "setting " + label + ": true or false"; return false; }
            return true;
        case SettingKind::Text:
            if (value.type() != Type::String || value.as_string().size() > 256) { error = "setting " + label + ": a text of at most 256 bytes"; return false; }
            if (name == "reference" && !shader_reference_valid(value.as_string())) { error = "setting " + label + ": 1 to 128 letters, digits and _, not starting with a digit"; return false; }
            return true;
        case SettingKind::Attribute: {
            PortType t = PortType::Float;
            if (value.type() != Type::String || !attribute_type(g, value.as_string(), t)) { error = "setting " + label + ": a standard or declared attribute"; return false; }
            return true;
        }
        case SettingKind::Property:
            if (value.type() != Type::String || g.find_property(value.as_string()) == nullptr || g.find_property(value.as_string())->id != value.as_string()) { error = "setting " + label + ": the id of a property of the graph"; return false; }
            return true;
        case SettingKind::Asset:
            if (value.type() != Type::String || (!value.as_string().empty() && !asset_reference_valid(value.as_string()))) { error = "setting " + label + ": a 16-hex asset id or a relative path inside the graph's folder"; return false; }
            return true;
    }
    return true;
}

bool value_fits(PortType type, const PortValue& v, std::string& error) {
    if (type == PortType::Curve) {
        if (v.form != ValueForm::Curve) { error = "a curve expected"; return false; }
        return true;
    }
    if (type == PortType::Gradient) {
        if (v.form != ValueForm::Gradient) { error = "a gradient expected"; return false; }
        return true;
    }
    if (is_asset(type)) {
        if (v.form != ValueForm::Asset) { error = std::string(port_type_name(type)) + ": an asset reference expected"; return false; }
        return true;
    }
    if (v.form != ValueForm::Numbers) { error = std::string(port_type_name(type)) + ": numbers expected"; return false; }
    const std::size_t count = type == PortType::Dynamic ? kMaxNumbers : component_count(type);
    if (type == PortType::Dynamic ? (v.numbers.empty() || v.numbers.size() > count) : v.numbers.size() != count) {
        error = std::string(port_type_name(type)) + ": " + (type == PortType::Dynamic ? std::string("1 to 16") : std::to_string(count)) + " numbers";
        return false;
    }
    if (v.space != Space::None && !is_spaced(type) && !is_shape(type) && type != PortType::Dynamic) { error = std::string(port_type_name(type)) + " takes no space"; return false; }
    for (const double d : v.numbers) {
        const bool integral = d == std::floor(d);
        if (type == PortType::Int && (!integral || d < -2147483648.0 || d > 2147483647.0)) { error = "int: integers"; return false; }
        if (type == PortType::Uint && (!integral || d < 0 || d > 4294967295.0)) { error = "uint: integers 0 to 4294967295"; return false; }
        if (type == PortType::Bool && d != 0 && d != 1) { error = "bool: 0 or 1"; return false; }
    }
    return true;
}

std::span<const std::string_view> budget_rows() noexcept { return kRows; }
bool row_has_gpu_path(std::string_view row) noexcept { return row != "mobile" && row != "web" && row != "ios" && row != "android"; }

bool tier_setting_valid(ContextKind context, std::string_view key, const Value& value, std::string& error) {
    const std::string label = std::string(key);
    if (key == "enabled") {
        if (value.type() != Type::Bool) { error = label + ": true or false"; return false; }
        return true;
    }
    if (context == ContextKind::Initialize) {
        if (key == "capacity") {
            const double d = value.is_number() ? value.as_double() : 0;
            if (!value.is_number() || d != std::floor(d) || d < 1 || d > 16777216) { error = label + ": an integer of 1 to 16777216"; return false; }
            return true;
        }
        if (key == "spawn_scale") {
            if (!value.is_number() || !(value.as_double() >= 0) || value.as_double() > 1000) { error = label + ": a number of 0 to 1000"; return false; }
            return true;
        }
        error = label + ": a system takes capacity, spawn_scale or enabled";
        return false;
    }
    if (is_output(context)) {
        if (key == "max_size_on_screen") {
            if (!value.is_number() || !(value.as_double() >= 0) || value.as_double() > 1) { error = label + ": a fraction of the screen, 0 to 1"; return false; }
            return true;
        }
        if (key == "soft" || (key == "motion_vectors" && context == ContextKind::OutputQuad)) {
            if (value.type() != Type::Bool) { error = label + ": true or false"; return false; }
            return true;
        }
        if (key == "sort") {
            const NodeKind* k = find_kind("OutputQuad");
            const SettingSpec* s = k != nullptr ? find_setting(*k, "sort") : nullptr;
            if (s == nullptr || value.type() != Type::String || std::find(s->choices.begin(), s->choices.end(), value.as_string()) == s->choices.end()) { error = label + ": auto, off, distance, youngest_first or oldest_first"; return false; }
            return true;
        }
        if (key == "flipbook_blend") {
            if (value.type() != Type::Bool) { error = label + ": true or false"; return false; }
            return true;
        }
        if (key == "shading") {
            if (value.type() != Type::String || (value.as_string() != "unlit" && value.as_string() != "lit" && value.as_string() != "six_way")) { error = label + ": unlit, lit or six_way"; return false; }
            if (context == ContextKind::OutputMesh && value.as_string() == "six_way") { error = "six_way requires a quad or strip output"; return false; }
            return true;
        }
        error = label + ": an output takes enabled, max_size_on_screen, sort, soft, flipbook_blend or shading";
        return false;
    }
    error = label + ": tiers override systems and outputs";
    return false;
}

Value library_json() {
    auto ports_json = [](const std::vector<PortSpec>& ports) {
        Array a;
        for (const PortSpec& p : ports) {
            Object o;
            o.emplace_back("key", Value(p.key));
            o.emplace_back("name", Value(p.name));
            o.emplace_back("type", Value(port_type_name(p.type)));
            o.emplace_back("value", port_value_json(p.value));
            a.emplace_back(std::move(o));
        }
        return Value(std::move(a));
    };
    Array contexts, blocks, operators;
    for (const NodeKind& k : kinds()) {
        Object o;
        o.emplace_back("kind", Value(k.kind));
        o.emplace_back("title", Value(k.title));
        o.emplace_back("category", Value(k.category));
        if (k.node_class == NodeClass::Block) {
            Array where;
            for (std::size_t i = 0; i + 1 < kContextNames.size(); ++i)
                if ((k.contexts & context_bit(static_cast<ContextKind>(i))) != 0) where.emplace_back(kContextNames[i]);
            o.emplace_back("contexts", Value(std::move(where)));
        }
        o.emplace_back("inputs", ports_json(k.inputs));
        o.emplace_back("outputs", ports_json(k.outputs));
        Array settings;
        for (const SettingSpec& s : k.settings) {
            Object so;
            so.emplace_back("name", Value(s.name));
            so.emplace_back("kind", Value(kSettingKinds[static_cast<std::size_t>(s.kind)]));
            if (!s.choices.empty()) {
                Array c;
                for (const std::string& ch : s.choices) c.emplace_back(ch);
                so.emplace_back("choices", Value(std::move(c)));
            }
            so.emplace_back("value", s.value);
            settings.emplace_back(std::move(so));
        }
        o.emplace_back("settings", Value(std::move(settings)));
        if (k.node_class != NodeClass::Operator) {
            o.emplace_back("flow_inputs", Value(k.flow_inputs));
            o.emplace_back("flow_outputs", Value(k.flow_outputs));
        }
        o.emplace_back("cpu_form", Value(k.cpu_form));
        o.emplace_back("ports_follow_settings", Value(k.settings_shape_ports));
        if (k.settings_shape_ports) {
            Array rules;
            bool blend_rule = false;
            for (const PortRule& r : kPortRules)
                if (r.kind == k.kind) {
                    rules.emplace_back(Object{{"key", Value(r.key)}, {"output", Value(r.output)}, {"type", Value(r.type)}, {"when", Value(r.when)}});
                    blend_rule = blend_rule || r.key == "blend";
                }
            if (!blend_rule && find_setting(k, "composition") != nullptr) rules.emplace_back(Object{{"key", Value("blend")}, {"output", Value(false)}, {"type", Value("float")}, {"when", Value("composition=blend")}});
            o.emplace_back("port_rules", Value(std::move(rules)));
        }
        (k.node_class == NodeClass::Context ? contexts : k.node_class == NodeClass::Block ? blocks : operators).emplace_back(std::move(o));
    }
    Array attrs;
    for (const AttributeInfo& a : attribute_table()) {
        Object o;
        o.emplace_back("name", Value(a.name));
        o.emplace_back("type", Value(port_type_name(a.type)));
        o.emplace_back("read_only", Value(a.read_only));
        if (a.readable_in == kInitOnly) o.emplace_back("contexts", Value(Array{Value("Initialize")}));
        Array v;
        for (const double d : a.value) v.emplace_back(d);
        o.emplace_back("value", Value(std::move(v)));
        attrs.emplace_back(std::move(o));
    }
    Array types;
    for (int t = 0; t <= static_cast<int>(PortType::Dynamic); ++t) {
        Object o;
        const auto pt = static_cast<PortType>(t);
        o.emplace_back("name", Value(port_type_name(pt)));
        o.emplace_back("components", Value(static_cast<std::int64_t>(component_count(pt))));
        Array fields;
        if (is_shape(pt))
            for (const ShapeField& f : port_fields(pt)) {
                Object fo;
                fo.emplace_back("name", Value(f.name));
                fo.emplace_back("type", Value(port_type_name(f.type)));
                fields.emplace_back(std::move(fo));
            }
        if (!fields.empty()) o.emplace_back("fields", Value(std::move(fields)));
        types.emplace_back(std::move(o));
    }
    Array rows_json;
    for (const std::string_view r : kRows) rows_json.emplace_back(r);
    Object out;
    out.emplace_back("format", Value("jage-vfxgraph-library"));
    out.emplace_back("version", Value(kVersion));
    out.emplace_back("port_types", Value(std::move(types)));
    out.emplace_back("attributes", Value(std::move(attrs)));
    out.emplace_back("contexts", Value(std::move(contexts)));
    out.emplace_back("blocks", Value(std::move(blocks)));
    out.emplace_back("operators", Value(std::move(operators)));
    out.emplace_back("budget_rows", Value(std::move(rows_json)));
    return Value(std::move(out));
}

}  // namespace jage::vfx::graph
