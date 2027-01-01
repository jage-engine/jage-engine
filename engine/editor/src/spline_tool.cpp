// The spline tool of the Scene view (manual 14, "Spline tool"): picks, drags and draws; the edits are spline.* commands.
#include "spline_tool.hpp"
#include "corridor_follow.hpp"
#include "jage/editor/scene_handles.hpp"
#include "terrain_edit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/components.hpp"
#include "jage/water/lake.hpp"
#include "jage/spline/spline.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
namespace sp = jage::spline;

constexpr float kPointPoints = 8;    // a control point is hit this close, in viewport points
constexpr float kCurvePoints = 6;    // the curve between points
constexpr float kDragPoints = 3;     // travel before a press is a drag
constexpr float kRayReach = 100000;  // metres
constexpr double kGroundFrom = 1000; // a point looks for the ground from this far above it
constexpr std::size_t kCurveSamples = 4096;

constexpr double wide(float v) noexcept { return static_cast<double>(v); }
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value whole(std::size_t v) { return Value(static_cast<std::int64_t>(v)); }
Value vec(sp::Vec3d p) { return Value(Array{Value(p.x), Value(p.y), Value(p.z)}); }
Value list(const std::vector<std::size_t>& v) { Array a; for (const std::size_t i : v) a.emplace_back(whole(i)); return Value(std::move(a)); }

template <class T> bool read_component(const scene::Entity& e, std::string_view type, T& out) {
    const auto it = e.components.find(std::string(type));
    const schema::Type* st = schema::find_type(type);
    if (it == e.components.end() || st == nullptr) return false;
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*st, it->second, &out, issues, scene::scene_ref_codec());
    return true;
}

// The selected points, the press and the drag; kept for the entity they were chosen on.
struct ToolState final : CommandState {
    std::size_t ring = 0;
    scene::LocalId entity;
    water::LakeShape preview;
    std::uint64_t preview_revision = 0;
    scene::LocalId preview_entity;
    const scene::Document* preview_doc = nullptr;
    const void* doc = nullptr;
    std::vector<std::size_t> points;
    bool ground = false;
    SplineToolHit hot;
    bool pressed = false, moved = false, shift = false, ctrl = false, snap = false;
    SplineToolHit grab;
    float x0 = 0, y0 = 0, width = 0, height = 0;
    std::vector<sp::Vec3> start;  // the points at the press, in the entity's space
    GizmoFrame frame;
    std::uint64_t updates = 0;
    bool refused = false;      // the drag's edit was refused: said once, and the drag stands still
    Session::EditMark began;   // the undo history at the press: the drag and the corridor after it become one step, and Escape takes them back
    bool raises = false;       // the corridor under a grabbed depth handle lies above its curve
    float last_x = 0, last_y = 0;  // where the pointer last was over the canvas
    bool over = false;             // the pointer is over the canvas: the tool's keys apply
};
ToolState& state(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state("editor.spline_tool");
    if (st == nullptr) st = std::make_unique<ToolState>();
    return static_cast<ToolState&>(*st);
}

const scene::Document* active_doc(Session& s) { const OpenDocument* d = s.active(); return s.playing() || d == nullptr ? nullptr : d->doc.get(); }

// The primary's spline in its own space and in the world.
struct Target {
    bool shore = false;
    scene::LocalId id;
    sp::Spline spline;
    bool has_sweep = false;
    sp::SplineSweep sweep;
    scene::Mat4 m, inv;
    sp::Curve curve;  // in the entity's space
    [[nodiscard]] sp::Vec3d world(sp::Vec3d p) const {
        auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * p.x + static_cast<double>(m.at(r, 1)) * p.y + static_cast<double>(m.at(r, 2)) * p.z + static_cast<double>(m.at(r, 3)); };
        return {row(0), row(1), row(2)};
    }
    [[nodiscard]] sp::Vec3d world_dir(sp::Vec3d v) const {
        auto row = [&](int r) { return static_cast<double>(m.at(r, 0)) * v.x + static_cast<double>(m.at(r, 1)) * v.y + static_cast<double>(m.at(r, 2)) * v.z; };
        return {row(0), row(1), row(2)};
    }
    [[nodiscard]] sp::Vec3d local(sp::Vec3d p) const {
        auto row = [&](int r) { return static_cast<double>(inv.at(r, 0)) * p.x + static_cast<double>(inv.at(r, 1)) * p.y + static_cast<double>(inv.at(r, 2)) * p.z + static_cast<double>(inv.at(r, 3)); };
        return {row(0), row(1), row(2)};
    }
    [[nodiscard]] sp::Vec3d point(std::size_t i) const { const sp::Vec3& p = spline.points[i]; return world({static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)}); }
};

bool target(Session& s, Target& t) {
    const scene::Document* doc = active_doc(s);
    if (doc == nullptr || s.tool != "spline" || !s.primary().valid()) return false;
    const scene::Entity* e = doc->find(s.primary());
    if (!e) return false;
    std::size_t ring = 0;
    t.shore = lake_control_points(s, *e, t.spline, ring);
    if ((!t.shore && !read_component(*e, "Spline", t.spline)) || t.spline.points.empty()) return false;
    t.id = s.primary();
    t.has_sweep = read_component(*e, "SplineSweep", t.sweep);
    t.m = document_matrix(s, *doc, t.id);
    t.inv = t.m.inverse();
    t.curve = sp::Curve::from(t.spline);
    // points chosen on another entity or document are not this one's
    ToolState& st = state(s);
    if (st.entity != t.id || st.doc != static_cast<const void*>(doc)) { st.entity = t.id; st.doc = doc; st.ring = 0; st.points.clear(); st.pressed = false; }
    std::erase_if(st.points, [&](std::size_t i) { return i >= t.spline.points.size(); });
    return true;
}

bool screen(Session& s, float width, float height, sp::Vec3d p, float& x, float& y) {
    const float w[3] = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    float depth = 0;
    return world_to_view(s.camera, width, height, w, x, y, depth);
}
float segment_distance(float px, float py, float ax, float ay, float bx, float by, float& u) {
    const float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    u = l2 > 0 ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
    const float qx = ax + dx * u - px, qy = ay + dy * u - py;
    return std::sqrt(qx * qx + qy * qy);
}

// The selection's centre in the world: where the move gizmo stands.
GizmoFrame points_frame(Session& s, const Target& t, const std::vector<std::size_t>& points, float height) {
    if (points.empty()) return {};
    sp::Vec3d c{};
    for (const std::size_t i : points) { const sp::Vec3d p = t.point(i); c = sp::Vec3d{c.x + p.x, c.y + p.y, c.z + p.z}; }
    const double n = static_cast<double>(points.size());
    const float origin[3] = {static_cast<float>(c.x / n), static_cast<float>(c.y / n), static_cast<float>(c.z / n)};
    if (!s.space_local) return gizmo_frame_at(s, origin, nullptr, height);
    float axes[3][3];
    for (int a = 0; a < 3; ++a) {
        const float l = std::sqrt(t.m.at(0, a) * t.m.at(0, a) + t.m.at(1, a) * t.m.at(1, a) + t.m.at(2, a) * t.m.at(2, a));
        for (int k = 0; k < 3; ++k) axes[a][k] = l > 0 ? t.m.at(k, a) / l : (a == k ? 1.0f : 0.0f);
    }
    return gizmo_frame_at(s, origin, axes, height);
}

// A control point's frame on the curve in the entity's space, and its width and roll as the sweep has them there.
struct PointFrame { sp::Frame frame; double width = 0, roll = 0; };
bool point_frame(const Target& t, std::size_t i, PointFrame& out) {
    if (t.curve.empty() || i >= t.spline.points.size()) return false;
    const double at = i < t.curve.segment_count() ? t.curve.distance_at_segment(i) : t.curve.length();
    const double distances[1] = {at};
    const std::vector<sp::Frame> f = sp::build_frames(t.curve, distances);
    if (f.empty()) return false;
    out.frame = f.front();
    out.frame.position = sp::Vec3d{static_cast<double>(t.spline.points[i].x), static_cast<double>(t.spline.points[i].y), static_cast<double>(t.spline.points[i].z)};
    if (!t.has_sweep) return true;
    const sp::SweepParams p = sp::sweep_params(t.sweep);
    out.width = p.widths.empty() ? sp::profile_span(p) : (i < p.widths.size() ? p.widths[i] : p.widths.back());
    out.roll = i < p.rolls.size() ? p.rolls[i] : 0;
    if (out.roll != 0) out.frame = sp::rolled(out.frame, out.roll);
    return true;
}
// The two ends of a point's width handle in the world.
bool width_handles(const Target& t, std::size_t i, sp::Vec3d& left, sp::Vec3d& right) {
    PointFrame pf;
    if (!t.has_sweep || !point_frame(t, i, pf) || !(pf.width > 0)) return false;
    const double h = pf.width / 2;
    const sp::Frame& f = pf.frame;
    left = t.world({f.position.x - f.binormal.x * h, f.position.y - f.binormal.y * h, f.position.z - f.binormal.z * h});
    right = t.world({f.position.x + f.binormal.x * h, f.position.y + f.binormal.y * h, f.position.z + f.binormal.z * h});
    return true;
}

// The corridor's handles at a point, in the world: the bed's two edges, the bed's deepest line and the outer ends of the banks.
struct CorridorHandles { sp::Vec3d centre, across, bed[2], deep, bank[2]; sp::CorridorSection section; bool own_width = true, own_depth = true; };
bool corridor_handles(Session& s, const Target& t, std::size_t i, CorridorHandles& out) {
    const scene::Document* doc = active_doc(s);
    const scene::Entity* e = doc != nullptr ? doc->find(t.id) : nullptr;
    sp::SplineCorridor corridor;
    if (e == nullptr || i >= t.spline.points.size() || !read_component(*e, "SplineCorridor", corridor)) return false;
    std::vector<sp::Vec3d> world;
    for (std::size_t k = 0; k < t.spline.points.size(); ++k) world.push_back(t.point(k));
    const sp::Curve curve = sp::Curve::build(world, t.spline.closed, static_cast<double>(t.spline.tension), t.spline.samples_per_segment);
    if (curve.empty()) return false;
    const sp::Vec3d along = curve.evaluate(i < curve.segment_count() ? curve.distance_at_segment(i) : curve.length()).tangent;
    const double h = std::sqrt(along.x * along.x + along.z * along.z);
    if (!(h > 1e-9)) return false;
    out.section = sp::corridor_section_at(curve, corridor, t.has_sweep ? &t.sweep : nullptr, i);
    out.own_width = !(t.has_sweep && corridor.width == 0 && corridor.widths.empty());
    out.own_depth = corridor.mode != sp::CorridorMode::Flatten;
    out.centre = world[i];
    out.across = {-along.z / h, 0, along.x / h};
    out.deep = {out.centre.x, out.centre.y + out.section.depth, out.centre.z};
    const double bed = out.section.width / 2, bank = bed + out.section.shoulder, edge = out.centre.y + out.section.depth * (1 - out.section.bowl);
    for (int k = 0; k < 2; ++k) {
        const double side = k == 0 ? -1 : 1;
        out.bed[k] = {out.centre.x + out.across.x * bed * side, edge, out.centre.z + out.across.z * bed * side};
        out.bank[k] = {out.centre.x + out.across.x * bank * side, out.centre.y, out.centre.z + out.across.z * bank * side};
    }
    return true;
}
std::uint32_t handle_id(const SplineToolHit& h) { return static_cast<std::uint32_t>(h.index * 32 + static_cast<std::size_t>(h.kind) * 4) + static_cast<std::uint32_t>(h.side + 1); }
// The chosen points' handles and what each of them is: the sweep's width, the corridor's bed, banks and depth.
struct ToolHandles { std::vector<SceneHandle> handles; std::vector<SplineToolHit> hits; };
ToolHandles tool_handles(Session& s, const Target& t, const std::vector<std::size_t>& points) {
    ToolHandles out;
    const auto add = [&](SplineToolHit::Kind kind, std::size_t i, int side, const sp::Vec3d& at, const sp::Vec3d& origin, const sp::Vec3d& axis, const ui::Color& colour) {
        SplineToolHit hit;
        hit.kind = kind; hit.index = i; hit.side = side;
        out.handles.push_back({handle_id(hit), SceneHandle::Kind::Axis, at, origin, axis, colour});
        out.hits.push_back(hit);
    };
    for (const std::size_t i : points) {
        // at one distance the first of the list wins: the depth's, the bed's and the bank's before the sweep's
        if (CorridorHandles c; corridor_handles(s, t, i, c)) {
            const ui::Color colour = ui::Color::rgba(0.95f, 0.65f, 0.25f, 1);
            // at depth 0 the handle lies on the point: the point wins, the bar's number starts it
            if (c.own_depth && c.section.depth != 0) add(SplineToolHit::Kind::Depth, i, 0, c.deep, c.centre, {0, 1, 0}, colour);
            for (int k = 0; k < 2; ++k) {
                if (c.own_width) add(SplineToolHit::Kind::Bed, i, k == 0 ? -1 : 1, c.bed[k], {c.centre.x, c.bed[k].y, c.centre.z}, c.across, colour);
                add(SplineToolHit::Kind::Bank, i, k == 0 ? -1 : 1, c.bank[k], c.centre, c.across, colour);
            }
        }
        sp::Vec3d ends[2];
        if (!width_handles(t, i, ends[0], ends[1])) continue;
        const sp::Vec3d o = t.point(i), w{ends[1].x - ends[0].x, ends[1].y - ends[0].y, ends[1].z - ends[0].z};
        const double length = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z);
        for (int k = 0; k < 2 && length > 0; ++k) add(SplineToolHit::Kind::Width, i, k == 0 ? -1 : 1, ends[k], o, {w.x / length, w.y / length, w.z / length}, ui::Color::rgba(0.3f, 0.85f, 0.95f, 1));
    }
    return out;
}
bool corridor_kind(SplineToolHit::Kind k) { return k == SplineToolHit::Kind::Bed || k == SplineToolHit::Kind::Depth || k == SplineToolHit::Kind::Bank; }

// The curve's nearest point on screen: metres along it in the entity's space.
bool curve_hit(Session& s, const Target& t, float width, float height, float x, float y, double& distance) {
    if (t.curve.empty()) return false;
    const double length = t.curve.length();
    const std::size_t n = std::clamp<std::size_t>(static_cast<std::size_t>(length / 0.25), 16, kCurveSamples);
    float best = kCurvePoints, px = 0, py = 0;
    bool have = false, found = false;
    for (std::size_t k = 0; k <= n; ++k) {
        const double d = length * static_cast<double>(k) / static_cast<double>(n);
        float qx = 0, qy = 0;
        const bool on = screen(s, width, height, t.world(t.curve.evaluate(d).position), qx, qy);
        if (on && have) {
            float u = 0;
            const float dist = segment_distance(x, y, px, py, qx, qy, u);
            if (dist <= best) { best = dist; distance = length * (static_cast<double>(k - 1) + static_cast<double>(u)) / static_cast<double>(n); found = true; }
        }
        have = on; px = qx; py = qy;
    }
    return found;
}

// The surfaces come from the view's last frame: an edit since then draws first.
void settle(Session& s) {
    SceneView& view = scene_view(s);
    std::string error;
    if (view.available() && !view.edits_drawn() && !view.render_now(error)) s.log(core::Severity::Warning, "viewport", error);
}

// The world point under a viewport point: what the view draws there, else the plane at the height of `near`.
bool ground_under(Session& s, const Target& t, float width, float height, float x, float y, sp::Vec3d near, sp::Vec3d& out) {
    settle(s);
    float eye[3], dir[3];
    view_ray(s.camera, width, height, x, y, eye, dir);
    std::vector<std::uint64_t> own = scene_view(s).world_entities(std::vector<scene::LocalId>{t.id});
    std::sort(own.begin(), own.end());
    SurfaceHit hit;
    if (surface_ray(s, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, kRayReach, own, hit)) { out = {wide(hit.point.x), wide(hit.point.y), wide(hit.point.z)}; return true; }
    if (std::fabs(dir[1]) < 1e-6f) return false;
    const double k = (near.y - static_cast<double>(eye[1])) / static_cast<double>(dir[1]);
    if (k <= 0) return false;
    out = {static_cast<double>(eye[0]) + static_cast<double>(dir[0]) * k, near.y, static_cast<double>(eye[2]) + static_cast<double>(dir[2]) * k};
    return true;
}
// The surface straight below a world point (from high above it), leaving the spline's own drawing out.
bool ground_below(Session& s, std::span<const std::uint64_t> own, sp::Vec3d p, double& y, bool* terrain = nullptr) {
    SurfaceHit hit;
    if (!surface_ray(s, {static_cast<float>(p.x), static_cast<float>(p.y + kGroundFrom), static_cast<float>(p.z)}, {0, -1, 0}, kRayReach, own, hit)) return false;
    y = wide(hit.point.y);
    if (terrain != nullptr) *terrain = hit.entity == 0;
    return true;
}

CommandResult select_points(Session& s, const std::vector<std::size_t>& points, const char* mode) {
    return s.run("spline.point.select", obj({{"indices", list(points)}, {"mode", Value(mode)}}));
}

// One update of the drag: the whole move from the press, as one spline.* command that joins the drag's first one.
bool drag_to(Session& s, float x, float y, std::string& error) {
    ToolState& st = state(s);
    Target t;
    if (!target(s, t) || st.start.size() != t.spline.points.size()) { error = "the spline changed under the drag"; return false; }
    const Value merge(st.updates > 0);
    // a drag's updates leave a streamed world's re-home for its end (manual 14, "Streamed worlds")
    const DeferWorldRehomeScope defer(s, true);
    s.set_pointer_drag_active(true);
    if (st.grab.kind == SplineToolHit::Kind::Width) {
        PointFrame pf;
        if (!point_frame(t, st.grab.index, pf)) { error = "the point has no frame"; return false; }
        float eye[3], dir[3];
        view_ray(s.camera, st.width, st.height, x, y, eye, dir);
        // the pointer's ray against the plane of the section through the point, measured along its right axis in the entity's space
        const sp::Vec3d e = t.local({wide(eye[0]), wide(eye[1]), wide(eye[2])}), far = t.local({wide(eye[0]) + wide(dir[0]), wide(eye[1]) + wide(dir[1]), wide(eye[2]) + wide(dir[2])});
        const sp::Vec3d d{far.x - e.x, far.y - e.y, far.z - e.z}, n = pf.frame.normal, o = pf.frame.position, b = pf.frame.binormal;
        const double den = d.x * n.x + d.y * n.y + d.z * n.z;
        if (std::fabs(den) < 1e-9) { error = "the section is edge-on to the view"; return false; }
        const double k = ((o.x - e.x) * n.x + (o.y - e.y) * n.y + (o.z - e.z) * n.z) / den;
        const sp::Vec3d h{e.x + d.x * k - o.x, e.y + d.y * k - o.y, e.z + d.z * k - o.z};
        double w = std::max(0.05, 2 * std::fabs(h.x * b.x + h.y * b.y + h.z * b.z));
        if (s.snap.enabled != st.snap && s.snap.move > 0) w = std::max(static_cast<double>(s.snap.move), std::round(w / static_cast<double>(s.snap.move)) * static_cast<double>(s.snap.move));
        const CommandResult r = s.run("spline.point.width", obj({{"id", Value(t.id.str())}, {"index", whole(st.grab.index)}, {"width", Value(w)}, {"merge", merge}}));
        if (!r.ok) { error = r.error; st.refused = true; return false; }
        ++st.updates;
        return true;
    }
    if (corridor_kind(st.grab.kind)) {
        const bool deep = st.grab.kind == SplineToolHit::Kind::Depth;
        CorridorHandles c;
        if (!corridor_handles(s, t, st.grab.index, c)) { error = "the point has no corridor"; return false; }
        const ToolHandles now = tool_handles(s, t, {st.grab.index});
        const auto grabbed = std::find_if(now.handles.begin(), now.handles.end(), [&](const SceneHandle& h) { return h.id == handle_id(st.grab); });
        SceneHandle handle = grabbed != now.handles.end() ? *grabbed : SceneHandle{};
        if (grabbed == now.handles.end()) { handle.kind = SceneHandle::Kind::Axis; handle.origin = c.centre; handle.axis = {0, 1, 0}; }  // the depth passes 0
        SceneHandleDrag drag;
        if (!scene_handle_drag(s, handle, st.width, st.height, x, y, drag, error)) return false;
        const double along = drag.value;
        const char* key = deep ? "depth" : st.grab.kind == SplineToolHit::Kind::Bed ? "width" : "shoulder";
        double v = deep ? std::max(0.0, st.raises ? along : -along) : st.grab.kind == SplineToolHit::Kind::Bed ? std::max(0.1, 2 * std::fabs(along)) : std::max(0.0, std::fabs(along) - c.section.width / 2);
        if (s.snap.enabled != st.snap && s.snap.move > 0) v = std::max(key[0] == 'w' ? static_cast<double>(s.snap.move) : 0.0, std::round(v / static_cast<double>(s.snap.move)) * static_cast<double>(s.snap.move));
        const CommandResult r = s.run("spline.corridor.point", obj({{"id", Value(t.id.str())}, {"indices", list(st.points)}, {key, Value(v)}, {"merge", merge}}));
        if (!r.ok) { error = r.error; st.refused = true; return false; }
        ++st.updates;
        return true;
    }
    float delta[3] = {0, 0, 0};
    if (!gizmo_move(s, st.frame, st.grab.kind == SplineToolHit::Kind::Gizmo ? st.grab.handle : GizmoHandle::MoveView, st.width, st.height, st.x0, st.y0, x, y, s.snap.enabled != st.snap, delta, error)) return false;
    std::vector<std::uint64_t> own;
    if (st.ground) { own = scene_view(s).world_entities(std::vector<scene::LocalId>{t.id}); std::sort(own.begin(), own.end()); }
    Array positions;
    for (const std::size_t i : st.points) {
        const sp::Vec3& p0 = st.start[i];
        sp::Vec3d w = t.world({static_cast<double>(p0.x), static_cast<double>(p0.y), static_cast<double>(p0.z)});
        w = {w.x + wide(delta[0]), w.y + wide(delta[1]), w.z + wide(delta[2])};
        if (double ground = 0; st.ground && ground_below(s, own, w, ground)) w.y = ground;
        positions.emplace_back(vec(t.local(w)));
    }
    const CommandResult r = s.run("spline.point.move", obj({{"id", Value(t.id.str())}, {"indices", list(st.points)}, {"positions", Value(std::move(positions))}, {"merge", merge}}));
    if (!r.ok) { error = r.error; st.refused = true; return false; }
    ++st.updates;
    return true;
}

// The press: what it grabbed, the points as they were and the gizmo it moves with.
void press(Session& s, const Target& t, const SplineToolHit& hit, float x, float y, float width, float height, bool shift, bool ctrl) {
    ToolState& st = state(s);
    st.pressed = true; st.moved = false; st.shift = shift; st.ctrl = ctrl;
    st.snap = ctrl;  // Command or Ctrl at the press inverts snapping for the drag, as with the move gizmo
    st.grab = hit;
    st.x0 = x; st.y0 = y; st.width = width; st.height = height;
    st.start.assign(t.spline.points.begin(), t.spline.points.end());
    st.updates = 0;
    st.refused = false;
    st.began = s.edit_mark();
    if (hit.kind == SplineToolHit::Kind::Depth) { CorridorHandles c; st.raises = corridor_handles(s, t, hit.index, c) && c.section.depth > 0; }
    if (hit.kind == SplineToolHit::Kind::Point) {
        const sp::Vec3d p = t.point(hit.index);
        const float at[3] = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        st.frame = gizmo_frame_at(s, at, nullptr, height);
    } else {
        st.frame = points_frame(s, t, st.points, height);
    }
}

// A SplineCorridor's band where the terrain will follow: the bed's edges and the shoulder's at the curve's height, while the points move.
void paint_corridor(Session& s, const Target& t, ui::DrawList& out, const ui::Rect& r) {
    const scene::Document* doc = active_doc(s);
    const scene::Entity* e = doc != nullptr ? doc->find(t.id) : nullptr;
    sp::SplineCorridor corridor;
    if (e == nullptr || !read_component(*e, "SplineCorridor", corridor)) return;
    std::vector<sp::Vec3d> world;
    for (std::size_t i = 0; i < t.spline.points.size(); ++i) world.push_back(t.point(i));
    const sp::Curve curve = sp::Curve::build(world, t.spline.closed, static_cast<double>(t.spline.tension), t.spline.samples_per_segment);
    if (curve.empty()) return;
    sp::SplineSweep sweep;
    corridor.step = static_cast<float>(std::max(curve.length() / 1024, 2.0));
    const std::vector<sp::CorridorSample> centre = sp::corridor_centreline(curve, corridor, read_component(*e, "SplineSweep", sweep) ? &sweep : nullptr);
    const ui::Color bed_colour = ui::Color::rgba(0.95f, 0.65f, 0.25f, 0.9f), edge_colour = ui::Color::rgba(0.95f, 0.65f, 0.25f, 0.45f);
    for (const double side : {-1.0, 1.0}) {
        for (const bool bed : {true, false}) {
            std::vector<float> line;
            const auto flush = [&] { if (line.size() >= 4) out.polyline(line, bed ? 1.5f : 1.0f, bed ? bed_colour : edge_colour); line.clear(); };
            for (const sp::CorridorSample& c : centre) {
                const sp::Vec3d along = curve.evaluate(c.distance).tangent;
                const double reach = c.section.width / 2 + (bed ? 0.0 : c.section.shoulder);
                // across the curve in the horizontal plane, as the corridor measures its band
                const double h = std::sqrt(along.x * along.x + along.z * along.z);
                if (!(h > 1e-9)) { flush(); continue; }
                const sp::Vec3d at{c.position.x - along.z / h * reach * side, c.position.y, c.position.z + along.x / h * reach * side};
                float x = 0, y = 0;
                if (!screen(s, r.width, r.height, at, x, y)) { flush(); continue; }
                line.push_back(r.x + x);
                line.push_back(r.y + y);
            }
            flush();
        }
    }
}

}  // namespace

void edit_lake_ring(Session& s, scene::LocalId id, std::size_t ring) {
    auto& st = state(s);
    st.entity = id;
    st.doc = active_doc(s);
    st.ring = ring;
    st.points.clear();
    st.pressed = false;
    s.select({id}, id);
    s.tool = "spline";
    s.touch("tool");
}

bool lake_control_points(Session& s, const scene::Entity& e, spline::Spline& points, std::size_t& ring) {
    water::LakeOutline outline;
    water::Water body;
    if (!read_component(e, "LakeOutline", outline) || !read_component(e, "Water", body) || body.kind != water::WaterKind::Lake) return false;
    const auto& st = state(s);
    ring = st.doc == active_doc(s) && st.entity == e.id && st.ring <= outline.islands.size() ? st.ring : 0;
    const std::size_t first = ring ? outline.islands[ring - 1] : 0;
    const std::size_t end = ring < outline.islands.size() ? outline.islands[ring] : outline.points.size();
    if (end > outline.points.size() || end < first + 3) return false;
    points.closed = true;
    points.tension = ring < outline.smooth.size() && outline.smooth[ring] ? 0.5f : 0;
    for (std::size_t i = first; i < end; ++i) points.points.push_back({outline.points[i].x, body.size.y / 2, outline.points[i].y});
    return true;
}

bool spline_tool_active(Session& s) { Target t; return target(s, t); }
std::vector<std::size_t> spline_tool_points(Session& s) { Target t; return target(s, t) ? state(s).points : std::vector<std::size_t>{}; }
bool spline_tool_ground(Session& s) { return state(s).ground; }
bool spline_tool_dragging(Session& s) { return state(s).pressed && s.tool == "spline" && spline_tool_active(s); }

bool spline_tool_values(Session& s, SplineToolValues& out) {
    Target t;
    if (!target(s, t)) return false;
    out.points = t.spline.points.size();
    out.tension = static_cast<double>(t.spline.tension);
    out.sweep = t.has_sweep;
    const std::vector<std::size_t>& points = state(s).points;
    PointFrame pf;
    if (!points.empty() && point_frame(t, points.front(), pf)) { out.width = pf.width; out.roll = pf.roll; }
    if (CorridorHandles c; !points.empty() && corridor_handles(s, t, points.front(), c)) {
        out.corridor = true;
        out.carves = c.own_depth;
        out.bed = c.section.width; out.depth = std::fabs(c.section.depth); out.bank = c.section.shoulder; out.bowl = c.section.bowl;
        sp::SplineCorridor corridor;
        (void)read_component(*active_doc(s)->find(t.id), "SplineCorridor", corridor);
        out.drop = !corridor.drops.empty() && corridor.drops[std::min(points.front(), corridor.drops.size() - 1)] != 0;
    }
    return true;
}

SplineToolHit spline_tool_hit(Session& s, float width, float height, float x, float y) {
    SplineToolHit hit;
    Target t;
    if (!target(s, t)) return hit;
    const std::vector<std::size_t>& points = state(s).points;
    if (!points.empty()) {
        // the handles first: small targets the gizmo's arrows may cross
        const ToolHandles all = tool_handles(s, t, points);
        if (const int at = scene_handle_hit(s, all.handles, width, height, x, y); at >= 0) return all.hits[static_cast<std::size_t>(at)];
        const GizmoFrame f = points_frame(s, t, points, height);
        hit.handle = gizmo_pick(s, f, width, height, x, y);
        // the centre square of one point is the point itself: a press there drags it in the view plane
        if (hit.handle != GizmoHandle::None && !(hit.handle == GizmoHandle::MoveView && points.size() == 1)) { hit.kind = SplineToolHit::Kind::Gizmo; return hit; }
        hit.handle = GizmoHandle::None;
    }
    float best = kPointPoints;
    for (std::size_t i = 0; i < t.spline.points.size(); ++i) {
        float px = 0, py = 0;
        if (!screen(s, width, height, t.point(i), px, py)) continue;
        const float d = std::hypot(px - x, py - y);
        if (d <= best) { best = d; hit.kind = SplineToolHit::Kind::Point; hit.index = i; }
    }
    if (hit.kind != SplineToolHit::Kind::None) return hit;
    if (curve_hit(s, t, width, height, x, y, hit.distance)) hit.kind = SplineToolHit::Kind::Curve;
    return hit;
}

bool spline_tool_pointer(Session& s, const ui::PointerEventRef& ev, float x, float y, float width, float height) {
    ToolState& st = state(s);
    Target t;
    if (!target(s, t)) { st.pressed = false; st.over = false; return false; }
    st.over = ev.kind != "leave" && ev.kind != "cancel";
    // a press whose release never comes (the window lost the focus, the canvas left it) ends as a release where the pointer last was
    if (ev.kind == "cancel") {
        if (!st.pressed) return false;
        ui::PointerEventRef up = ev;
        up.kind = "up";
        up.x = st.last_x; up.y = st.last_y;
        return spline_tool_pointer(s, up, st.last_x, st.last_y, width, height);
    }
    if (ev.kind != "up") { st.last_x = x; st.last_y = y; }
    if (ev.kind == "down") {
        if (ev.button != 1 || ev.alt) return false;
        const SplineToolHit hit = spline_tool_hit(s, width, height, x, y);
        switch (hit.kind) {
            case SplineToolHit::Kind::None: {
                if (ev.ctrl) {
                    // Ctrl-click appends at the nearer end, on what the view draws there
                    const std::size_t last = t.spline.points.size() - 1;
                    sp::Vec3d at{};
                    if (!ground_under(s, t, width, height, x, y, t.point(last), at)) return true;
                    const sp::Vec3d a = t.point(0), b = t.point(last);
                    const double da = (a.x - at.x) * (a.x - at.x) + (a.z - at.z) * (a.z - at.z), db = (b.x - at.x) * (b.x - at.x) + (b.z - at.z) * (b.z - at.z);
                    const bool front = !t.spline.closed && da < db;
                    const std::size_t index = front ? 0 : t.spline.points.size();
                    const CommandResult r = s.run("spline.point.add", obj({{"id", Value(t.id.str())}, {"position", vec(t.local(at))}, {"index", whole(index)}}));
                    if (r.ok) (void)select_points(s, {index}, "replace");
                    st.pressed = true; st.grab = SplineToolHit{}; st.updates = 0; st.moved = true;
                    return true;
                }
                if (st.points.empty()) return false;  // the press picks entities as with the select tool
                (void)select_points(s, {}, "clear");
                st.pressed = true; st.grab = SplineToolHit{}; st.updates = 0; st.moved = true;
                return true;
            }
            case SplineToolHit::Kind::Point: {
                const bool chosen = std::find(st.points.begin(), st.points.end(), hit.index) != st.points.end();
                if (ev.shift || ev.ctrl) (void)select_points(s, {hit.index}, chosen ? "remove" : "add");
                else if (!chosen) (void)select_points(s, {hit.index}, "replace");
                if (!target(s, t)) return true;
                press(s, t, hit, x, y, width, height, ev.shift, ev.ctrl);
                if (std::find(st.points.begin(), st.points.end(), hit.index) == st.points.end()) st.grab = SplineToolHit{};  // a point taken out of the selection does not move
                return true;
            }
            default:
                press(s, t, hit, x, y, width, height, ev.shift, ev.ctrl);
                return true;
        }
    }
    if (ev.kind == "move" && !st.pressed) {
        const SplineToolHit hot = spline_tool_hit(s, width, height, x, y);
        if (hot == st.hot) return false;
        st.hot = hot;
        return true;
    }
    if (!st.pressed) return false;
    if (ev.kind == "move" || ev.kind == "up") {
        if (std::fabs(x - st.x0) + std::fabs(y - st.y0) > kDragPoints) st.moved = true;
        const bool drags = st.grab.kind == SplineToolHit::Kind::Gizmo || st.grab.kind == SplineToolHit::Kind::Point || st.grab.kind == SplineToolHit::Kind::Width || corridor_kind(st.grab.kind);
        if (drags && st.moved && !st.refused) {
            std::string error;
            if (!drag_to(s, x, y, error)) s.log(core::Severity::Warning, "editor", "spline tool: " + error);
        }
        if (ev.kind == "up") {
            if (st.updates > 0) { s.set_pointer_drag_active(false); s.flush_world_rehome(true); s.join_own(st.began); }
            else if (drags) s.set_pointer_drag_active(false);
            // a click on the curve inserts a point there
            if (st.grab.kind == SplineToolHit::Kind::Curve && !st.moved) {
                const CommandResult r = s.run("spline.point.add", obj({{"id", Value(t.id.str())}, {"distance", Value(st.grab.distance)}}));
                if (r.ok && r.value.find("index") != nullptr) {
                    const std::size_t index = static_cast<std::size_t>(r.value.find("index")->as_double());
                    (void)select_points(s, {index}, "replace");
                }
            }
            if (st.updates > 0) corridor_follow_end(s);
            st.pressed = false;
            st.grab = SplineToolHit{};
        }
        return true;
    }
    return true;
}

bool spline_tool_pointer_over(Session& s) { return state(s).over; }

bool spline_tool_key(Session& s, platform::Key key) {
    ToolState& st = state(s);
    Target t;
    if (!target(s, t)) return false;
    if (key == platform::Key::Escape) {
        if (st.pressed) {
            s.set_pointer_drag_active(false);
            if (st.updates > 0) s.take_back(st.began);  // the points as they were
            corridor_follow_end(s);
            st.pressed = false;
            st.grab = SplineToolHit{};
            return true;
        }
        if (st.points.empty()) return false;
        (void)select_points(s, {}, "clear");
        return true;
    }
    if (st.points.empty() || st.pressed) return false;
    if (key == platform::Key::Delete || key == platform::Key::Backspace) { (void)spline_tool_remove(s); return true; }
    if (key == platform::Key::End) { (void)spline_tool_drop(s); return true; }
    return false;
}

bool spline_tool_remove(Session& s) {
    ToolState& st = state(s);
    Target t;
    if (!target(s, t) || st.points.empty()) return false;
    const CommandResult r = s.run("spline.point.remove", obj({{"id", Value(t.id.str())}, {"indices", list(st.points)}}));
    if (!r.ok) { s.log(core::Severity::Warning, "editor", "spline tool: " + r.error); return false; }
    (void)select_points(s, {}, "clear");
    return true;
}

bool spline_tool_drop(Session& s) {
    ToolState& st = state(s);
    Target t;
    if (!target(s, t) || st.points.empty()) return false;
    const CommandResult r = s.run("spline.point.drop", obj({{"id", Value(t.id.str())}, {"indices", list(st.points)}}));
    if (!r.ok) { s.log(core::Severity::Warning, "editor", "spline tool: " + r.error); return false; }
    return true;
}

double spline_tool_corridor_ms(Session& s) { return corridor_follow_ms(s); }

void paint_spline_tool(Session& s, ui::DrawList& out, const ui::Rect& r) {
    Target t;
    if (!target(s, t)) return;
    const ToolState& st = state(s);
    const auto at = [&](sp::Vec3d p, float& x, float& y) { if (!screen(s, r.width, r.height, p, x, y)) return false; x += r.x; y += r.y; return true; };
    const ui::Color point = ui::Color::rgba(0.95f, 0.95f, 0.95f, 1), chosen = ui::Color::rgba(1, 0.75f, 0.2f, 1), hot = ui::Color::rgba(1, 0.9f, 0.45f, 1);
    const ui::Color tangent = ui::Color::rgba(0.55f, 0.8f, 1, 1), width = ui::Color::rgba(0.3f, 0.85f, 0.95f, 1);
    const auto is_chosen = [&](std::size_t i) { return std::find(st.points.begin(), st.points.end(), i) != st.points.end(); };
    const std::size_t n = t.spline.points.size();
    paint_corridor(s, t, out, r);
    if (t.shore) {
        auto& cache = state(s);
        if (cache.preview_revision != s.active()->revision || cache.preview_entity != t.id || cache.preview_doc != active_doc(s)) {
            water::LakeOutline outline;
            const auto& m = t.m;
            (void)read_component(*active_doc(s)->find(t.id), "LakeOutline", outline);
            cache.preview = water::lake_shape(outline, {std::hypot(m.m[0], m.m[2]), std::hypot(m.m[8], m.m[10])});
            cache.preview_revision = s.active()->revision;
            cache.preview_doc = active_doc(s);
            cache.preview_entity = t.id;
        }
        const auto top = [&](schema::Vec2 p) { return t.world({double(p.x), double(t.spline.points.front().y), double(p.y)}); };
        for (const auto& edge : cache.preview.edges) {
            float ax = 0, ay = 0, bx = 0, by = 0;
            if (at(top(edge.a), ax, ay) && at(top(edge.b), bx, by)) out.line(ax, ay, bx, by, 2, width);
        }
    }
    for (const std::size_t i : st.points) {
        // the tangent the curve takes at the point: tension times the chord of its neighbours, shown a third each way as a Bezier handle would be
        const auto local = [&](std::ptrdiff_t k) {
            const sp::Vec3& p = t.spline.points[static_cast<std::size_t>(t.spline.closed ? (k + static_cast<std::ptrdiff_t>(n)) % static_cast<std::ptrdiff_t>(n) : std::clamp<std::ptrdiff_t>(k, 0, static_cast<std::ptrdiff_t>(n) - 1))];
            return sp::Vec3d{static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
        };
        const std::ptrdiff_t k = static_cast<std::ptrdiff_t>(i);
        sp::Vec3d prev = local(k - 1), next = local(k + 1);
        const sp::Vec3d here = local(k);
        if (!t.spline.closed && k == 0) prev = {2 * here.x - next.x, 2 * here.y - next.y, 2 * here.z - next.z};
        if (!t.spline.closed && k + 1 == static_cast<std::ptrdiff_t>(n)) next = {2 * here.x - prev.x, 2 * here.y - prev.y, 2 * here.z - prev.z};
        const double tension = static_cast<double>(t.spline.tension) / 3;
        const sp::Vec3d d{(next.x - prev.x) * tension, (next.y - prev.y) * tension, (next.z - prev.z) * tension};
        float ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;
        if (at(t.world({here.x - d.x, here.y - d.y, here.z - d.z}), ax, ay) && at(t.world(here), cx, cy) && at(t.world({here.x + d.x, here.y + d.y, here.z + d.z}), bx, by)) {
            out.line(ax, ay, bx, by, 1.5f, tangent);
            const float radii[4] = {3, 3, 3, 3};
            out.rect(ui::Rect{ax - 3, ay - 3, 6, 6}, tangent, radii);
            out.rect(ui::Rect{bx - 3, by - 3, 6, 6}, tangent, radii);
        }
        sp::Vec3d ends[2];
        if (width_handles(t, i, ends[0], ends[1])) {
            float lx = 0, ly = 0, rx = 0, ry = 0;
            if (at(ends[0], lx, ly) && at(ends[1], rx, ry)) out.line(lx, ly, rx, ry, 2, width);
        }
    }
    const ui::Color bed_colour = ui::Color::rgba(0.95f, 0.65f, 0.25f, 1);
    for (const std::size_t i : st.points) {
        CorridorHandles c;
        if (!corridor_handles(s, t, i, c)) continue;
        // the section as it is cut: bank, bed, the deepest line, bed, bank
        const sp::Vec3d line[5] = {c.bank[0], c.bed[0], c.deep, c.bed[1], c.bank[1]};
        std::vector<float> path;
        for (const sp::Vec3d& p : line) { float x = 0, y = 0; if (at(p, x, y)) { path.push_back(x); path.push_back(y); } }
        if (path.size() >= 4) out.polyline(path, 1.5f, bed_colour);
    }
    const auto id = [](const SplineToolHit& h) { return h.kind == SplineToolHit::Kind::Width || corridor_kind(h.kind) ? static_cast<std::int64_t>(handle_id(h)) : -1; };
    paint_scene_handles(s, tool_handles(s, t, st.points).handles, id(st.hot), st.pressed ? id(st.grab) : -1, out, r);
    for (std::size_t i = 0; i < n; ++i) {
        float px = 0, py = 0;
        if (!at(t.point(i), px, py)) continue;
        const bool lit = st.hot.kind == SplineToolHit::Kind::Point && st.hot.index == i;
        const float size = is_chosen(i) || lit ? 6.0f : 4.0f;
        out.rect(ui::Rect{px - size, py - size, size * 2, size * 2}, is_chosen(i) ? chosen : lit ? hot : point);
        const float edge[4] = {1, 1, 1, 1};
        out.border(ui::Rect{px - size, py - size, size * 2, size * 2}, ui::Color::rgba(0.1f, 0.1f, 0.12f, 1), edge, nullptr);
    }
    // where a click on the curve would insert a point
    if (st.hot.kind == SplineToolHit::Kind::Curve && !st.pressed) {
        float px = 0, py = 0;
        if (at(t.world(t.curve.evaluate(st.hot.distance).position), px, py)) {
            const float radii[4] = {5, 5, 5, 5};
            out.rect(ui::Rect{px - 5, py - 5, 10, 10}, hot, radii);
            out.line(px - 3, py, px + 3, py, 1.5f, ui::Color::rgba(0.1f, 0.1f, 0.12f, 1));
            out.line(px, py - 3, px, py + 3, 1.5f, ui::Color::rgba(0.1f, 0.1f, 0.12f, 1));
        }
    }
    if (!st.points.empty()) {
        const GizmoHandle lit = st.pressed && st.grab.kind == SplineToolHit::Kind::Gizmo ? st.grab.handle : st.hot.kind == SplineToolHit::Kind::Gizmo ? st.hot.handle : GizmoHandle::None;
        paint_gizmo(s, points_frame(s, t, st.points, r.height), out, r, lit);
    }
}

namespace {

// ---- commands ----------------------------------------------------------------------------------------------------------------

Value tool_value(Session& s) {
    const ToolState& st = state(s);
    return obj({{"tool", Value(s.tool)}, {"active", Value(spline_tool_active(s))}, {"id", Value(st.entity.valid() ? st.entity.str() : std::string())}, {"indices", list(st.points)}, {"ground", Value(st.ground)}});
}

CommandResult tool_spline(Session& s, const CommandArgs& a) {
    s.tool = "spline";
    if (a.get("ground") != nullptr) state(s).ground = a.flag("ground");
    s.touch("tool");
    return CommandResult::success(tool_value(s));
}

CommandResult point_select(Session& s, const CommandArgs& a) {
    const scene::Document* doc = active_doc(s);
    if (doc == nullptr) return CommandResult::fail("no open scene in edit mode");
    const scene::LocalId id = a.str("id").empty() || a.str("id") == "primary" ? s.primary() : scene::LocalId::parse(a.str("id"));
    const scene::Entity* e = doc->find(id);
    sp::Spline spline;
    std::size_t ring = 0;
    if (e == nullptr || (!lake_control_points(s, *e, spline, ring) && !read_component(*e, "Spline", spline)))
        return CommandResult::fail("entity " + id.str() + " has no Spline or lake outline");
    if (id != s.primary()) s.select({id}, id);
    ToolState& st = state(s);
    if (st.entity != id || st.doc != static_cast<const void*>(doc)) { st.entity = id; st.doc = doc; st.ring = 0; st.points.clear(); }
    const std::string mode = a.str("mode", "replace");
    std::vector<std::size_t> given;
    if (const Value* v = a.get("indices"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Array) return CommandResult::fail("indices: [i, ...]");
        for (const Value& i : v->as_array()) {
            if (!i.is_number() || i.as_double() < 0 || i.as_double() >= static_cast<double>(spline.points.size())) return CommandResult::fail("indices: 0 to " + std::to_string(spline.points.size() - 1));
            given.push_back(static_cast<std::size_t>(i.as_double()));
        }
    }
    std::vector<std::size_t>& p = st.points;
    if (mode == "replace") p = given;
    else if (mode == "add") p.insert(p.end(), given.begin(), given.end());
    else if (mode == "remove") std::erase_if(p, [&](std::size_t i) { return std::find(given.begin(), given.end(), i) != given.end(); });
    else if (mode == "toggle") for (const std::size_t i : given) { const auto it = std::find(p.begin(), p.end(), i); if (it != p.end()) p.erase(it); else p.push_back(i); }
    else if (mode == "clear") p.clear();
    else if (mode == "all") { p.clear(); for (std::size_t i = 0; i < spline.points.size(); ++i) p.push_back(i); }
    else return CommandResult::fail("mode: replace, add, remove, toggle, clear or all, not '" + mode + "'");
    std::sort(p.begin(), p.end());
    p.erase(std::unique(p.begin(), p.end()), p.end());
    s.touch("spline_tool");
    return CommandResult::success(obj({{"id", Value(id.str())}, {"indices", list(p)}}));
}

// Each point straight down onto what the view draws below it (meshes, greyboxes, terrain), one undo step through spline.point.move.
CommandResult point_drop(Session& s, const CommandArgs& a) {
    const scene::Document* doc = active_doc(s);
    if (doc == nullptr) return CommandResult::fail("no open scene in edit mode");
    const scene::LocalId id = a.str("id").empty() || a.str("id") == "primary" ? s.primary() : scene::LocalId::parse(a.str("id"));
    const scene::Entity* e = doc->find(id);
    Target t;
    if (e == nullptr || !read_component(*e, "Spline", t.spline)) return CommandResult::fail("entity " + id.str() + " has no Spline");
    t.id = id;
    t.m = document_matrix(s, *doc, id);
    t.inv = t.m.inverse();
    std::vector<std::size_t> indices;
    if (const Value* v = a.get("indices"); v != nullptr && !v->is_null()) {
        if (v->type() != Type::Array) return CommandResult::fail("indices: [i, ...]");
        for (const Value& i : v->as_array()) {
            if (!i.is_number() || i.as_double() < 0 || i.as_double() >= static_cast<double>(t.spline.points.size())) return CommandResult::fail("indices: 0 to " + std::to_string(t.spline.points.size() - 1));
            indices.push_back(static_cast<std::size_t>(i.as_double()));
        }
    } else if (state(s).entity == id && !state(s).points.empty()) {
        indices = state(s).points;
    } else {
        for (std::size_t i = 0; i < t.spline.points.size(); ++i) indices.push_back(i);
    }
    const double offset = a.num("offset", 0);
    if (!std::isfinite(offset)) return CommandResult::fail("offset: metres above the ground");
    settle(s);
    std::vector<std::uint64_t> own = scene_view(s).world_entities(std::vector<scene::LocalId>{id});
    std::sort(own.begin(), own.end());
    std::vector<std::size_t> moved;
    Array positions;
    std::int64_t left = 0;
    std::vector<sp::Vec3d> at;
    std::vector<double> xz;
    std::vector<std::uint8_t> on_terrain;
    for (const std::size_t i : indices) {
        sp::Vec3d w = t.point(i);
        double ground = 0;
        bool terrain = false;
        if (!ground_below(s, own, w, ground, &terrain)) { ++left; continue; }
        w.y = ground;
        moved.push_back(i);
        at.push_back(w);
        xz.insert(xz.end(), {w.x, w.z});
        on_terrain.push_back(terrain ? 1 : 0);
    }
    // on terrain a corridor clamped, the ground as it was before: a point set down twice lands where it landed once
    std::vector<double> original;
    std::vector<std::uint8_t> has;
    (void)corridor_originals(s, xz, original, has);
    for (std::size_t k = 0; k < at.size(); ++k) {
        if (on_terrain[k] != 0 && has[k] != 0) at[k].y = original[k];
        at[k].y += offset;
        positions.emplace_back(vec(t.local(at[k])));
    }
    if (moved.empty()) return CommandResult::fail("nothing lies below the points");
    CommandResult r = s.run("spline.point.move", obj({{"id", Value(id.str())}, {"indices", list(moved)}, {"positions", Value(std::move(positions))}}));
    if (!r.ok) return r;
    r.value.set("without_ground", Value(left));
    return r;
}

// The tool's drag from a list of viewport points (the press first), with `frames` a frame drawn after each and its time answered.
CommandResult spline_drag(Session& s, const CommandArgs& a) {
    SceneView& view = scene_view(s);
    const float w = static_cast<float>(a.num("width", static_cast<double>(static_cast<float>(view.width()) / view.scale()))), h = static_cast<float>(a.num("height", static_cast<double>(static_cast<float>(view.height()) / view.scale())));
    const Value* points = a.get("points");
    if (points == nullptr || points->type() != Type::Array || points->as_array().size() < 2) return CommandResult::fail("points: [[x, y], ...] in viewport points, the press first and the release last");
    if (!spline_tool_active(s)) return CommandResult::fail("the spline tool is not active: run tool.spline with a Spline entity selected");
    for (const Value& p : points->as_array())
        if (p.type() != Type::Array || p.as_array().size() != 2 || !p.as_array()[0].is_number() || !p.as_array()[1].is_number()) return CommandResult::fail("points: [[x, y], ...] in viewport points");
    const bool frames = a.flag("frames");
    std::string error;
    ecs::World* world = view.shown_world();
    const sp::SweepBuilds before = world != nullptr ? sp::sweep_builds(*world) : sp::SweepBuilds{};
    const std::uint64_t renders = view.stats().renders;
    const std::uint32_t drawn_w = view.stats().width, drawn_h = view.stats().height;
    std::vector<double> times, edit_ms;
    std::vector<Value> detail;
    const auto event = [&](const char* kind, std::size_t k) {
        const Array& p = points->as_array()[k].as_array();
        ui::PointerEventRef ev{kind, static_cast<float>(p[0].as_double()), static_cast<float>(p[1].as_double()), 1, 0, 0, a.flag("shift"), a.flag("ctrl"), false};
        const std::int64_t from = platform::monotonic_ns();
        (void)spline_tool_pointer(s, ev, ev.x, ev.y, w, h);
        edit_ms.push_back(static_cast<double>(platform::monotonic_ns() - from) / 1e6);
        const EditMirror::Stats m0 = edit_mirror(s).stats();
        if (frames && !view.render_now(error)) return false;
        times.push_back(static_cast<double>(platform::monotonic_ns() - from) / 1e6);
        const EditMirror::Stats m1 = edit_mirror(s).stats();
        const ViewportStats& vs = view.stats();
        detail.push_back(obj({{"draw_cpu_ms", Value(vs.cpu_ms)}, {"draw_gpu_ms", Value(vs.gpu_ms)}, {"mirror_rebuilds", whole(static_cast<std::size_t>(m1.rebuilds - m0.rebuilds))}}));
        return true;
    };
    const std::size_t n = points->as_array().size();
    for (std::size_t k = 0; k < n; ++k) if (!event(k == 0 ? "down" : k + 1 == n ? "up" : "move", k)) return CommandResult::fail(error);
    corridor_follow_finish(s);  // the command's result holds the ground
    world = view.shown_world();
    const sp::SweepBuilds after = world != nullptr ? sp::sweep_builds(*world) : sp::SweepBuilds{};
    Target t;
    Object o{{"indices", list(state(s).points)}, {"points", whole(target(s, t) ? t.spline.points.size() : 0)}, {"edits", Value(static_cast<std::int64_t>(s.edit_count()))}};
    o.emplace_back("corridor_ms", Value(spline_tool_corridor_ms(s)));
    o.emplace_back("view", obj({{"renders_before", whole(static_cast<std::size_t>(renders))}, {"width", whole(drawn_w)}, {"height", whole(drawn_h)}, {"width_after", whole(view.stats().width)}, {"height_after", whole(view.stats().height)}}));
    o.emplace_back("sweeps", obj({{"full", Value(static_cast<std::int64_t>(after.full - before.full))}, {"ranged", Value(static_cast<std::int64_t>(after.ranged - before.ranged))}, {"rings", Value(static_cast<std::int64_t>(after.rings - before.rings))}}));
    if (frames) {
        std::vector<double> sorted = times;
        std::sort(sorted.begin(), sorted.end());
        const auto share = [&](double q) { return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(q * static_cast<double>(sorted.size())))]; };
        o.emplace_back("frames", whole(times.size()));
        o.emplace_back("event_to_frame_ms", obj({{"p50", Value(share(0.5))}, {"p95", Value(share(0.95))}, {"max", Value(sorted.back())}}));
        o.emplace_back("release_ms", Value(times.back()));
        o.emplace_back("over_33_ms", whole(static_cast<std::size_t>(std::count_if(times.begin(), times.end(), [](double v) { return v > 33.0; }))));
        Array slow;
        for (std::size_t k = 0; k < times.size(); ++k) if (times[k] > 33.0) slow.emplace_back(obj({{"event", whole(k)}, {"ms", Value(times[k])}, {"edit_ms", Value(edit_ms[k])}, {"draw", detail[k]}}));
        o.emplace_back("slow", Value(std::move(slow)));
    }
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kTool[] = {{"ground", "bool", "moved points follow the surface below them", false}};
constexpr CommandParam kSelect[] = {{"id", "string", "the spline entity (default: the primary); it becomes the selection", false}, {"indices", "array", "control points", false},
                                    {"mode", "string", "replace (default), add, remove, toggle, clear or all", false}};
constexpr CommandParam kDrop[] = {{"id", "string", "the spline entity (default: the primary)", false}, {"indices", "array", "control points (default: the tool's selected points, else all)", false},
                                  {"offset", "number", "metres above the ground (0)", false}};
constexpr CommandParam kDrag[] = {{"points", "array", "[[x, y], ...] viewport points: the press, the moves, the release", true}, {"shift", "bool", "Shift held", false}, {"ctrl", "bool", "Command or Ctrl held", false},
                                  {"width", "number", "the viewport's width in points (the panel's)", false}, {"height", "number", "the viewport's height in points", false},
                                  {"frames", "bool", "draws a frame after every point and answers the time from the point to its finished frame", false}};
}  // namespace

void link_spline_tool() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("tool.spline", "Spline Tool", "View", "U", "edits the selected spline's control points in the Scene view: select, move, insert, append, delete, widths (manual 14)", kTool, &tool_spline, false, false, false, None);
JAGE_EDITOR_COMMAND("spline.point.select", "Select Spline Points", "Entity", "", "the spline tool's selected control points of a spline: replace, add, remove, toggle, clear or all", kSelect, &point_select, true, true, false, None);
JAGE_EDITOR_COMMAND("spline.point.drop", "Drop Spline Points to Ground", "Entity", "", "sets control points straight down onto the mesh, greybox or terrain below them; one undo step", kDrop, &point_drop, true, true, true, None);
JAGE_EDITOR_COMMAND("spline.drag", "Drag Spline Tool", "View", "", "the spline tool's mouse drag from viewport points (press, moves, release) through the same functions, with frame times", kDrag, &spline_drag, true, true, false, None);
