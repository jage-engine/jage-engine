// The terrain tool's commands (manual 14, "Terrain tool"): the brush, its cursor, a drag in viewport points.
#include <algorithm>
#include <cmath>

#include "jage/editor/commands.hpp"
#include "jage/editor/pen_width.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/time.hpp"
#include "terrain_panel.hpp"
#include "terrain_tool.hpp"
#include "terrain_unsaved.hpp"

namespace jage::editor {
namespace {
namespace tr = jage::terrain;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

Value brush_state(Session& s) {
    const TerrainBrush& b = terrain_brush(s);
    Object o;
    o.emplace_back("brush", Value(std::string(kTerrainBrushNames[static_cast<std::size_t>(b.brush)])));
    o.emplace_back("radius", Value(static_cast<double>(b.radius)));
    o.emplace_back("strength", Value(static_cast<double>(b.strength[static_cast<std::size_t>(b.brush)])));
    o.emplace_back("falloff", Value(std::string(kTerrainFalloffNames[static_cast<std::size_t>(b.falloff)])));
    o.emplace_back("height", Value(static_cast<double>(b.height)));
    o.emplace_back("height_from_ground", Value(b.height_from_ground));
    o.emplace_back("seed", Value(static_cast<std::int64_t>(b.seed)));
    o.emplace_back("scale", Value(static_cast<double>(b.noise_scale)));
    o.emplace_back("octaves", Value(static_cast<std::int64_t>(b.noise_octaves)));
    o.emplace_back("layer", Value(static_cast<std::int64_t>(terrain_layer_choice(s).layer)));
    return Value(std::move(o));
}

template <std::size_t N>
bool one_of(const CommandArgs& a, const char* key, const std::array<std::string_view, N>& names, std::size_t& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (v->type() == Type::String)
        for (std::size_t i = 0; i < N; ++i) if (names[i] == v->as_string()) { out = i; return true; }
    error = std::string(key) + ":";
    for (const std::string_view n : names) error += " " + std::string(n);
    return false;
}
bool within(const CommandArgs& a, const char* key, double low, double high, float& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (!v->is_number() || !(v->as_double() >= low) || !(v->as_double() <= high)) { error = std::string(key) + ": a number from " + std::to_string(low) + " to " + std::to_string(high); return false; }
    out = static_cast<float>(v->as_double());
    return true;
}

CommandResult brush(Session& s, const CommandArgs& a) {
    TerrainBrush& b = terrain_brush(s);
    std::size_t kind = static_cast<std::size_t>(b.brush), falloff = static_cast<std::size_t>(b.falloff);
    std::string error;
    if (!one_of(a, "brush", kTerrainBrushNames, kind, error) || !one_of(a, "falloff", kTerrainFalloffNames, falloff, error)) return CommandResult::fail(error);
    const bool metres = kind == 0 || kind == 1 || kind == 5;
    float radius = b.radius, strength = b.strength[kind], height = b.height;
    std::uint64_t seed = b.seed, octaves = b.noise_octaves, layer = terrain_layer_choice(s).layer;
    float scale = b.noise_scale;
    if (!within(a, "radius", 0.5, 1024, radius, error) || !within(a, "strength", 0, metres ? 1000 : 1, strength, error) || !within(a, "height", -1e9, 1e9, height, error) ||
        !a.whole("seed", b.seed, 0, 0xffffffffu, seed, error) || !within(a, "scale", 1, 1024, scale, error) || !a.whole("octaves", b.noise_octaves, 1, 8, octaves, error) ||
        !a.whole("layer", layer, 0, 254, layer, error)) return CommandResult::fail(error);
    const Value* from_ground = a.get("height_from_ground");
    if (from_ground != nullptr && from_ground->type() != Type::Bool) return CommandResult::fail("height_from_ground: true or false");
    b.brush = static_cast<tr::Brush>(kind);
    if (TerrainEditing* editing = a.get("brush") != nullptr ? scene_view(s).terrain_editing() : nullptr; editing != nullptr) editing->copy_leave();
    b.falloff = static_cast<tr::Falloff>(falloff);
    b.radius = radius;
    b.strength[kind] = strength;
    b.height = height;
    b.seed = static_cast<std::uint32_t>(seed);
    b.noise_scale = scale;
    b.noise_octaves = static_cast<std::uint32_t>(octaves);
    if (a.get("layer") != nullptr) choose_terrain_layer(s, static_cast<std::uint32_t>(layer));
    if (a.get("height") != nullptr) b.height_from_ground = false;
    if (from_ground != nullptr) b.height_from_ground = from_ground->as_bool();
    s.touch("tool");
    return CommandResult::success(brush_state(s));
}

// The brush a step wider or narrower, stronger or weaker: a tenth, the strength at least a hundredth of its range.
CommandResult resize(Session& s, float factor) {
    TerrainBrush& b = terrain_brush(s);
    b.radius = std::clamp(b.radius * factor, 0.5f, 1024.0f);
    s.touch("tool");
    return CommandResult::success(brush_state(s));
}
CommandResult strengthen(Session& s, float sign) {
    TerrainBrush& b = terrain_brush(s);
    float& v = b.strength[static_cast<std::size_t>(b.brush)];
    const bool metres = b.brush == tr::Brush::Raise || b.brush == tr::Brush::Lower || b.brush == tr::Brush::Noise;
    const float most = metres ? 1000.0f : 1.0f;
    v = std::clamp(v + sign * (metres ? std::max(v * 0.1f, 0.1f) : 0.05f), 0.0f, most);
    s.touch("tool");
    return CommandResult::success(brush_state(s));
}
CommandResult narrower(Session& s, const CommandArgs&) { return resize(s, 1 / 1.1f); }
CommandResult wider(Session& s, const CommandArgs&) { return resize(s, 1.1f); }
CommandResult weaker(Session& s, const CommandArgs&) { return strengthen(s, -1); }
CommandResult stronger(Session& s, const CommandArgs&) { return strengthen(s, 1); }

CommandResult tool(Session& s, const CommandArgs&) {
    s.tool = "terrain";
    s.touch("tool");
    return CommandResult::success(brush_state(s));
}

struct View { TerrainEditing* editing = nullptr; float width = 0, height = 0; };
bool view_of(Session& s, const CommandArgs& a, View& out, std::string& error) {
    SceneView& v = scene_view(s);
    out.editing = v.terrain_editing();
    if (out.editing == nullptr) { error = "no streamed world with terrain is open: world.open"; return false; }
    out.width = static_cast<float>(a.num("width", static_cast<double>(static_cast<float>(v.width()) / v.scale())));
    out.height = static_cast<float>(a.num("height", static_cast<double>(static_cast<float>(v.height()) / v.scale())));
    return true;
}

CommandResult cursor(Session& s, const CommandArgs& a) {
    View v;
    std::string error;
    if (!view_of(s, a, v, error)) return CommandResult::fail(error);
    TerrainPoint p;
    if (!v.editing->point_at(static_cast<float>(a.num("x")), static_cast<float>(a.num("y")), v.width, v.height, p)) return CommandResult::fail("no loaded terrain under the point");
    return CommandResult::success(Value(Object{{"x", Value(static_cast<double>(p.x))}, {"y", Value(static_cast<double>(p.y))}, {"z", Value(static_cast<double>(p.z))}}));
}

// The layer under a viewport point, else under the cursor, becomes the one the paint brush paints.
CommandResult pick(Session& s, const CommandArgs& a) {
    View v;
    std::string error;
    if (!view_of(s, a, v, error)) return CommandResult::fail(error);
    TerrainPoint p = terrain_brush(s).at;
    const bool point = a.get("x") != nullptr || a.get("y") != nullptr;
    if (point ? !v.editing->point_at(static_cast<float>(a.num("x")), static_cast<float>(a.num("y")), v.width, v.height, p) : !terrain_brush(s).hover) return CommandResult::fail("no loaded terrain under the point");
    std::uint32_t layer = 0;
    if (!v.editing->layer_at(p, layer, error)) return CommandResult::fail(error);
    choose_terrain_layer(s, layer);
    return CommandResult::success(Value(Object{{"layer", Value(static_cast<std::int64_t>(layer))}, {"name", Value(terrain_layer_name(s, layer))}}));
}

CommandResult drag(Session& s, const CommandArgs& a) {
    View v;
    std::string error;
    if (!view_of(s, a, v, error)) return CommandResult::fail(error);
    const Value* points = a.get("points");
    if (points == nullptr || points->type() != Type::Array || points->as_array().empty()) return CommandResult::fail("points: [[x, y], ...] in viewport points, the press first");
    std::uint64_t dabs = 1;
    if (!a.whole("dabs", 1, 1, 32, dabs, error)) return CommandResult::fail(error);
    const Value* inverse = a.get("inverse");
    const bool frames = a.flag("frames");
    SceneView& view = scene_view(s);
    std::vector<double> times;
    std::int64_t from = 0, painted = 0;
    Object worst;
    double worst_ms = -1;
    // from a pointer event to its frame drawn and done on the GPU
    const auto draw = [&] {
        painted = platform::monotonic_ns();
        if (!view.render_now(error)) return false;
        const std::int64_t done = platform::monotonic_ns();
        const double ms = static_cast<double>(done - from) / 1e6;
        if (ms > worst_ms) {
            worst_ms = ms;
            const ViewportStats& vs = view.stats();
            worst = Object{{"point", Value(static_cast<std::int64_t>(times.size()))}, {"paint_ms", Value(static_cast<double>(painted - from) / 1e6)}, {"draw_ms", Value(static_cast<double>(done - painted) / 1e6)}, {"draw_cpu_ms", Value(vs.cpu_ms)}, {"draw_gpu_ms", Value(vs.gpu_ms)}};
        }
        times.push_back(ms);
        return true;
    };
    TerrainPoint at;
    bool begun = false;
    for (const Value& p : points->as_array()) {
        from = platform::monotonic_ns();
        const bool pressed = p.type() == Type::Array && p.as_array().size() == 3 && p.as_array()[2].is_number();
        if (p.type() != Type::Array || (p.as_array().size() != 2 && !pressed) || !p.as_array()[0].is_number() || !p.as_array()[1].is_number()) { v.editing->cancel(); return CommandResult::fail("points: [[x, y], ...] in viewport points, the press first"); }
        const bool hit = v.editing->point_at(static_cast<float>(p.as_array()[0].as_double()), static_cast<float>(p.as_array()[1].as_double()), v.width, v.height, at);
        const float width = pressed ? pen_width(static_cast<float>(p.as_array()[2].as_double())) : 1.0f;
        if (!begun) {
            if (!hit) return CommandResult::fail("no loaded terrain under the first point");
            if (!v.editing->begin_drag(at, inverse != nullptr && inverse->type() == Type::Bool && inverse->as_bool(), error, width)) return CommandResult::fail(error);
            begun = true;
            if (frames && !draw()) { v.editing->cancel(); return CommandResult::fail(error); }
            continue;
        }
        if (hit) v.editing->aim(at, width);
        v.editing->advance(static_cast<std::uint32_t>(dabs));
        if (!frames) { v.editing->settle(); continue; }  // the next point meets the ground as this one left it
        if (!draw()) { v.editing->cancel(); return CommandResult::fail(error); }
    }
    if (!frames) {
        CommandResult r = v.editing->end_drag();
        v.editing->settle();
        if (r.ok) if (TerrainUnsaved* kept = terrain_unsaved(s); kept != nullptr && !kept->settle(error)) return CommandResult::fail(error);
        return r;
    }
    // how many frames the physics ground is behind the last one
    std::int64_t behind = 0;
    for (; v.editing->ground_behind() && behind < 600; ++behind) if (!view.render_now(error)) return CommandResult::fail(error);
    from = platform::monotonic_ns();
    CommandResult r = v.editing->end_drag();
    if (!r.ok) return r;
    const double commit = static_cast<double>(platform::monotonic_ns() - from) / 1e6;
    v.editing->settle();
    if (TerrainUnsaved* kept = terrain_unsaved(s); kept != nullptr && !kept->settle(error)) return CommandResult::fail(error);
    std::sort(times.begin(), times.end());
    const auto share = [&](double q) { return times[std::min(times.size() - 1, static_cast<std::size_t>(q * static_cast<double>(times.size())))]; };
    r.value.set("frames", Value(static_cast<std::int64_t>(times.size())));
    r.value.set("event_to_frame_ms", Value(Object{{"p50", Value(share(0.5))}, {"p95", Value(share(0.95))}, {"max", Value(times.back())}}));
    r.value.set("worst_frame", Value(std::move(worst)));
    r.value.set("ground_frames_behind", Value(behind));
    const std::array<double, 3>& part = v.editing->end_ms();
    r.value.set("release_ms", Value(Object{{"all", Value(commit)}, {"edit", Value(part[0])}, {"command", Value(part[1])}, {"packages", Value(part[2])}}));
    return r;
}

bool outline_ring(const Value& v, std::vector<std::array<double, 2>>& out) {
    if (v.type() != Type::Array || v.as_array().size() < 3 || v.as_array().size() > tr::kMaxPolygonPoints) return false;
    for (const Value& p : v.as_array()) {
        if (p.type() != Type::Array || p.as_array().size() != 2 || !p.as_array()[0].is_number() || !p.as_array()[1].is_number()) return false;
        out.push_back({p.as_array()[0].as_double(), p.as_array()[1].as_double()});
    }
    return true;
}

Value outline_state(Session& s) {
    const TerrainOutline& o = terrain_brush(s).outline;
    static constexpr std::string_view kModes[] = {"both", "cut", "fill"};
    Array rings;
    for (const TerrainRing& r : o.rings) {
        Array ring;
        for (const std::array<double, 2>& p : r.points) ring.emplace_back(Value(Array{Value(p[0]), Value(p[1])}));
        rings.emplace_back(Value(std::move(ring)));
    }
    Object out{{"drawing", Value(o.drawing)}, {"rings", Value(std::move(rings))}, {"open_corners", Value(static_cast<std::int64_t>(o.open.points.size()))},
               {"falloff_in", Value(static_cast<double>(o.falloff_in))}, {"falloff_out", Value(static_cast<double>(o.falloff_out))},
               {"mode", Value(std::string(kModes[static_cast<std::size_t>(o.mode)]))}, {"plane", Value(o.plane)}, {"passes", Value(static_cast<std::int64_t>(o.passes))}};
    if (!o.issue.empty()) out.emplace_back("issue", Value(o.issue));
    return Value(std::move(out));
}

CommandResult outline(Session& s, const CommandArgs& a) {
    TerrainOutline& o = terrain_brush(s).outline;
    static constexpr std::array<std::string_view, 3> kModes{"both", "cut", "fill"};
    std::size_t mode = static_cast<std::size_t>(o.mode);
    float in = o.falloff_in, out = o.falloff_out;
    std::uint64_t passes = o.passes;
    std::string error;
    if (!one_of(a, "mode", kModes, mode, error) || !within(a, "falloff_in", 0, 1024, in, error) || !within(a, "falloff_out", 0, 1024, out, error) || !a.whole("passes", o.passes, 1, 256, passes, error)) return CommandResult::fail(error);
    for (const char* key : {"drawing", "plane"}) if (const Value* v = a.get(key); v != nullptr && v->type() != Type::Bool) return CommandResult::fail(std::string(key) + ": true or false");
    std::vector<std::vector<std::array<double, 2>>> rings;
    const Value* holes = a.get("holes");
    if (const Value* line = a.get("outline"); line != nullptr) {
        rings.emplace_back();
        if (!outline_ring(*line, rings.back())) return CommandResult::fail("outline: 3 to 200 [x, z] corners in global samples");
        if (holes != nullptr && holes->type() != Type::Array) return CommandResult::fail("holes: rings of 3 to 200 [x, z] corners");
        if (holes != nullptr) for (const Value& h : holes->as_array()) { rings.emplace_back(); if (!outline_ring(h, rings.back())) return CommandResult::fail("holes: rings of 3 to 200 [x, z] corners"); }
    } else if (holes != nullptr) {
        return CommandResult::fail("holes belong to an outline: pass both");
    }
    TerrainEditing* editing = scene_view(s).terrain_editing();
    if (editing == nullptr && (!rings.empty() || a.flag("clear"))) return CommandResult::fail("no streamed world with terrain is open: world.open");
    const float was_in = std::exchange(o.falloff_in, in), was_out = std::exchange(o.falloff_out, out);
    if (!rings.empty() && !editing->outline_set(std::move(rings), error)) { o.falloff_in = was_in; o.falloff_out = was_out; return CommandResult::fail(error); }
    o.mode = static_cast<tr::FlattenMode>(mode);
    o.passes = static_cast<std::uint32_t>(passes);
    if (const Value* v = a.get("drawing"); v != nullptr) o.drawing = v->as_bool();
    if (const Value* v = a.get("plane"); v != nullptr) o.plane = v->as_bool();
    if (a.flag("clear")) editing->outline_clear();
    if (editing != nullptr) { if (a.get("drawing") != nullptr || o.rings.empty()) editing->copy_leave(); else editing->copy_place(); }
    s.touch("tool");
    return CommandResult::success(outline_state(s));
}
CommandResult outline_apply(Session& s, const CommandArgs&) {
    TerrainEditing* editing = scene_view(s).terrain_editing();
    return editing != nullptr ? editing->outline_apply() : CommandResult::fail("no streamed world with terrain is open: world.open");
}

constexpr CommandParam kOutlineParams[] = {
    {"outline", "array", "[[x, z], ...] in global samples, 3 to 200 corners: the outline a region brush fills"},
    {"holes", "array", "rings inside the outline that stay as they are"},
    {"falloff_in", "number", "metres the edge fades inward, 0 to 1024"},
    {"falloff_out", "number", "metres the edge fades outward, 0 to 1024"},
    {"mode", "string", "flatten: both, cut (only lowers) or fill (only raises)"},
    {"plane", "bool", "flatten onto the plane through the ground under the outline's corners"},
    {"passes", "number", "passes of the smooth brush, 1 to 256"},
    {"drawing", "bool", "a left click in the viewport sets a corner and a left drag draws a lasso instead of painting"},
    {"clear", "bool", "drops the outline"},
};
constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kBrushParams[] = {
    {"brush", "string", "raise, lower, smooth, flatten, ramp, noise, stamp, restore, paint or hole"},
    {"radius", "number", "metres, 0.5 to 1024"},
    {"strength", "number", "of this brush: metres a second for raise, lower and noise, a share in [0, 1] for the others"},
    {"falloff", "string", "constant, linear or smooth"},
    {"height", "number", "flatten's target in metres; turns height_from_ground off"},
    {"height_from_ground", "bool", "flatten takes the ground's height where the drag starts"},
    {"seed", "number", "of the noise, paint and hole brushes"},
    {"scale", "number", "metres between the noise's hills, 1 to 1024"},
    {"octaves", "number", "layers of the noise, 1 to 8"},
    {"layer", "number", "the world layer the paint brush paints, 0 to 254"},
};
constexpr CommandParam kCursorParams[] = {
    {"x", "number", "viewport point", true},
    {"y", "number", "viewport point", true},
    {"width", "number", "the viewport's points, default its size"},
    {"height", "number", "the viewport's points, default its size"},
};
constexpr CommandParam kPickParams[] = {
    {"x", "number", "viewport point, default the cursor's place on the ground"},
    {"y", "number", "viewport point"},
    {"width", "number", "the viewport's points, default its size"},
    {"height", "number", "the viewport's points, default its size"},
};
constexpr CommandParam kDragParams[] = {
    {"points", "array", "[[x, y], ...] in viewport points: the press, the moves, the release; [x, y, pressure] as a pen, pressure 0 to 1", true},
    {"dabs", "number", "the least dabs a move paints, 1 to 32, default 1; a long move paints one each quarter radius"},
    {"frames", "bool", "draws a frame after every point and answers the time from the point to its finished frame, how many frames the physics ground is behind and the release's time"},
    {"inverse", "bool", "as a drag with Shift: raise lowers and lower raises, paint takes the layer under the press, hole closes"},
    {"width", "number", "the viewport's points, default its size"},
    {"height", "number", "the viewport's points, default its size"},
};
}  // namespace
void link_terrain_tool_commands() noexcept {}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("tool.terrain", "Terrain Tool", "View", "B", "a left drag in the viewport paints the open streamed world's terrain with the brush (terrain.brush)", jage::editor::kNoParams, &jage::editor::tool, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.brush", "Terrain Brush", "Terrain", "", "sets the brush a drag paints with; without parameters it answers the brush", jage::editor::kBrushParams, &jage::editor::brush, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.cursor", "Terrain Under Point", "Terrain", "", "the terrain under a viewport point, through the physics query", jage::editor::kCursorParams, &jage::editor::cursor, true, true, false, None);
JAGE_EDITOR_COMMAND("terrain.drag", "Drag Terrain Brush", "Terrain", "", "a drag of the brush over viewport points as the mouse makes it: one terrain command, one undo step", jage::editor::kDragParams, &jage::editor::drag, true, true, false, None);
JAGE_EDITOR_COMMAND("terrain.brush_narrower", "Narrower Terrain Brush", "Terrain", "[", "the brush's radius a tenth less", jage::editor::kNoParams, &jage::editor::narrower, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.brush_wider", "Wider Terrain Brush", "Terrain", "]", "the brush's radius a tenth more", jage::editor::kNoParams, &jage::editor::wider, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.brush_weaker", "Weaker Terrain Brush", "Terrain", "Shift+[", "the brush's strength a step less", jage::editor::kNoParams, &jage::editor::weaker, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.brush_stronger", "Stronger Terrain Brush", "Terrain", "Shift+]", "the brush's strength a step more", jage::editor::kNoParams, &jage::editor::stronger, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.outline", "Terrain Outline", "Terrain", "", "sets the outline with holes a region brush fills and how it fills it; without parameters it answers the outline", jage::editor::kOutlineParams, &jage::editor::outline, false, false, false, None);
JAGE_EDITOR_COMMAND("terrain.outline.apply", "Apply Terrain Outline", "Terrain", "", "the brush over the outline as one terrain command, one undo step", jage::editor::kNoParams, &jage::editor::outline_apply, true, true, false, None);
JAGE_EDITOR_COMMAND("terrain.layer.pick", "Pick Terrain Layer", "Terrain", "I", "takes the layer under the cursor, or under a viewport point, as the one the paint brush paints", jage::editor::kPickParams, &jage::editor::pick, true, true, false, None);
