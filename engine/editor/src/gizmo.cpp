// The transform gizmos: frame, hit test, drawing, the drag and the transform commands.
#include "jage/editor/gizmo.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/transform.hpp"
#include "calm_numbers.hpp"
#include "gizmo_batches.hpp"
#include "scene_2d_overlay.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using scene::Mat4;

constexpr float kPi = 3.14159265f;
constexpr int kRingSamples = 64;

struct V3 { float x = 0, y = 0, z = 0; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float length(V3 a) { return std::sqrt(dot(a, a)); }
V3 normalized(V3 a) { const float l = length(a); return l > 1e-12f ? a * (1 / l) : V3{0, 0, 0}; }
V3 v3(const float p[3]) { return {p[0], p[1], p[2]}; }

struct Q { float x = 0, y = 0, z = 0, w = 1; };
Q mul(Q a, Q b) { return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; }
Q axis_angle(V3 axis, float angle) { const V3 a = normalized(axis); const float s = std::sin(angle / 2); return {a.x * s, a.y * s, a.z * s, std::cos(angle / 2)}; }
Q unit(Q q) { const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w); return l > 1e-12f ? Q{q.x / l, q.y / l, q.z / l, q.w / l} : Q{}; }
V3 rotate(Q q, V3 v) { const V3 u{q.x, q.y, q.z}; return u * (2 * dot(u, v)) + v * (q.w * q.w - dot(u, u)) + cross(u, v) * (2 * q.w); }

// The rotation of a matrix whose columns may carry scale.
Q quat_of(const Mat4& m) {
    V3 c[3];
    for (int i = 0; i < 3; ++i) c[i] = normalized(V3{m.at(0, i), m.at(1, i), m.at(2, i)});
    const float r00 = c[0].x, r11 = c[1].y, r22 = c[2].z, trace = r00 + r11 + r22;
    Q q;
    if (trace > 0) { const float s = std::sqrt(trace + 1) * 2; q = {(c[1].z - c[2].y) / s, (c[2].x - c[0].z) / s, (c[0].y - c[1].x) / s, s / 4}; }
    else if (r00 > r11 && r00 > r22) { const float s = std::sqrt(1 + r00 - r11 - r22) * 2; q = {s / 4, (c[1].x + c[0].y) / s, (c[2].x + c[0].z) / s, (c[1].z - c[2].y) / s}; }
    else if (r11 > r22) { const float s = std::sqrt(1 + r11 - r00 - r22) * 2; q = {(c[1].x + c[0].y) / s, s / 4, (c[2].y + c[1].z) / s, (c[2].x - c[0].z) / s}; }
    else { const float s = std::sqrt(1 + r22 - r00 - r11) * 2; q = {(c[2].x + c[0].z) / s, (c[2].y + c[1].z) / s, s / 4, (c[0].y - c[1].x) / s}; }
    return unit(q);
}

bool numbers(const Value* v, std::size_t n, float* out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = static_cast<float>(v->as_array()[i].as_double()); }
    return true;
}
bool numbers(const Value* v, std::size_t n, double* out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
    return true;
}
Value array_of_d(const double* v, std::size_t n) { Array a; for (std::size_t i = 0; i < n; ++i) a.emplace_back(v[i]); return Value(std::move(a)); }
struct Qd { double x = 0, y = 0, z = 0, w = 1; };
Qd mul(const Qd& a, const Qd& b) { return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; }
Qd unit(const Qd& q) { const double l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w); return l > 1e-12 ? Qd{q.x / l, q.y / l, q.z / l, q.w / l} : Qd{}; }
Qd wide(Q q) { return unit(Qd{static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z), static_cast<double>(q.w)}); }
Value array_of(std::initializer_list<float> values) { Array a; for (const float f : values) a.emplace_back(static_cast<double>(f)); return Value(std::move(a)); }
Value array_of_d12(const double m[12]) { Array a; a.reserve(12); for (int i = 0; i < 12; ++i) a.emplace_back(m[i]); return Value(std::move(a)); }
struct AffD { double m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}; };
AffD affd_mul(const AffD& a, const AffD& b) {
    AffD r;
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row)
            r.m[col * 3 + row] = a.m[0 * 3 + row] * b.m[col * 3 + 0] + a.m[1 * 3 + row] * b.m[col * 3 + 1] + a.m[2 * 3 + row] * b.m[col * 3 + 2];
    }
    for (int row = 0; row < 3; ++row)
        r.m[9 + row] = a.m[0 * 3 + row] * b.m[9] + a.m[1 * 3 + row] * b.m[10] + a.m[2 * 3 + row] * b.m[11] + a.m[9 + row];
    return r;
}
AffD affd_inverse(const AffD& a) {
    const double c00 = a.m[4] * a.m[8] - a.m[5] * a.m[7];
    const double c01 = a.m[5] * a.m[6] - a.m[3] * a.m[8];
    const double c02 = a.m[3] * a.m[7] - a.m[4] * a.m[6];
    const double det = a.m[0] * c00 + a.m[1] * c01 + a.m[2] * c02;
    if (std::fabs(det) <= 1e-18) return AffD{};
    const double inv = 1.0 / det;
    AffD r;
    r.m[0] = c00 * inv;
    r.m[1] = (a.m[2] * a.m[7] - a.m[1] * a.m[8]) * inv;
    r.m[2] = (a.m[1] * a.m[5] - a.m[2] * a.m[4]) * inv;
    r.m[3] = c01 * inv;
    r.m[4] = (a.m[0] * a.m[8] - a.m[2] * a.m[6]) * inv;
    r.m[5] = (a.m[2] * a.m[3] - a.m[0] * a.m[5]) * inv;
    r.m[6] = c02 * inv;
    r.m[7] = (a.m[1] * a.m[6] - a.m[0] * a.m[7]) * inv;
    r.m[8] = (a.m[0] * a.m[4] - a.m[1] * a.m[3]) * inv;
    for (int row = 0; row < 3; ++row)
        r.m[9 + row] = -(r.m[0 * 3 + row] * a.m[9] + r.m[1 * 3 + row] * a.m[10] + r.m[2 * 3 + row] * a.m[11]);
    return r;
}
AffD affd_translation(double x, double y, double z) {
    AffD r;
    r.m[9] = x; r.m[10] = y; r.m[11] = z;
    return r;
}
AffD affd_rotation(Q f) {
    AffD r;
    const Qd q = wide(f);
    const double x = q.x, y = q.y, z = q.z, w = q.w;
    r.m[0] = 1.0 - 2.0 * (y * y + z * z); r.m[1] = 2.0 * (x * y + z * w);       r.m[2] = 2.0 * (x * z - y * w);
    r.m[3] = 2.0 * (x * y - z * w);       r.m[4] = 1.0 - 2.0 * (x * x + z * z); r.m[5] = 2.0 * (y * z + x * w);
    r.m[6] = 2.0 * (x * z + y * w);       r.m[7] = 2.0 * (y * z - x * w);       r.m[8] = 1.0 - 2.0 * (x * x + y * y);
    return r;
}
AffD affd_from_trs_json(const Value& v) {
    double pos[3] = {0, 0, 0}, rot[4] = {0, 0, 0, 1}, scl[3] = {1, 1, 1};
    const auto read_d = [](const Value* a, int n, double* o) {
        if (a == nullptr || a->type() != core::json::Type::Array || a->as_array().size() < static_cast<std::size_t>(n)) return;
        for (int i = 0; i < n; ++i) if (a->as_array()[static_cast<std::size_t>(i)].is_number()) o[i] = a->as_array()[static_cast<std::size_t>(i)].as_double();
    };
    read_d(v.find("position"), 3, pos);
    read_d(v.find("rotation"), 4, rot);
    read_d(v.find("scale"), 3, scl);
    const double x = rot[0], y = rot[1], z = rot[2], w = rot[3];
    AffD r;
    r.m[0] = (1.0 - 2.0 * (y * y + z * z)) * scl[0]; r.m[1] = (2.0 * (x * y + z * w)) * scl[0];       r.m[2] = (2.0 * (x * z - y * w)) * scl[0];
    r.m[3] = (2.0 * (x * y - z * w)) * scl[1];       r.m[4] = (1.0 - 2.0 * (x * x + z * z)) * scl[1]; r.m[5] = (2.0 * (y * z + x * w)) * scl[1];
    r.m[6] = (2.0 * (x * z + y * w)) * scl[2];       r.m[7] = (2.0 * (y * z - x * w)) * scl[2];       r.m[8] = (1.0 - 2.0 * (x * x + y * y)) * scl[2];
    r.m[9] = pos[0]; r.m[10] = pos[1]; r.m[11] = pos[2];
    return r;
}
AffD document_world_affine_d(Session& s, const scene::Document& doc, scene::LocalId id) {
    std::vector<const scene::Entity*> chain;
    for (const scene::Entity* e = doc.find(id); e != nullptr && chain.size() < 256; e = e->parent.valid() ? doc.find(e->parent) : nullptr) chain.push_back(e);
    AffD r;
    std::map<std::string, Value> room;
    for (std::size_t i = chain.size(); i-- > 0;) {
        const std::map<std::string, Value>& placed = placed_components(s, *chain[i], room);
        if (const auto af = placed.find("AffineTransform"); af != placed.end()) {
            AffD a;
            if (scene::read_affine_json(af->second, a.m)) { r = affd_mul(r, a); continue; }
        }
        if (const auto tr = placed.find("Transform"); tr != placed.end()) r = affd_mul(r, affd_from_trs_json(tr->second));
    }
    return r;
}

// The document gizmo edits act on: the play document while playing, else the active one.
const scene::Document* edited(Session& s) {
    if (s.playing()) return s.play_document();
    const OpenDocument* d = s.active();
    return d != nullptr ? d->doc.get() : nullptr;
}

// The selected entities with a Transform whose ancestors are not selected too: a selected parent carries its children.
std::vector<scene::LocalId> movable(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& ids) {
    std::vector<scene::LocalId> out;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr || (!e->components.contains("Transform") && !e->components.contains("AffineTransform"))) continue;
        bool carried = false;
        for (const scene::Entity* p = e->parent.valid() ? doc.find(e->parent) : nullptr; p != nullptr && !carried; p = p->parent.valid() ? doc.find(p->parent) : nullptr)
            carried = std::find(ids.begin(), ids.end(), p->id) != ids.end();
        if (!carried && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    (void)s;
    return out;
}

bool project(Session& s, float w, float h, V3 p, float& x, float& y) { const float pt[3] = {p.x, p.y, p.z}; float d = 0; return world_to_view(effective_scene_camera(s, w, h), w, h, pt, x, y, d); }

float segment_distance(float px, float py, float ax, float ay, float bx, float by) {
    const float dx = bx - ax, dy = by - ay, l = dx * dx + dy * dy;
    const float t = l > 1e-9f ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l, 0.0f, 1.0f) : 0.0f;
    const float cx = ax + dx * t - px, cy = ay + dy * t - py;
    return std::sqrt(cx * cx + cy * cy);
}

bool inside(const std::array<float, 8>& quad, float x, float y) {
    bool in = false;
    for (int i = 0, j = 3; i < 4; j = i++) {
        const float xi = quad[static_cast<std::size_t>(i) * 2], yi = quad[static_cast<std::size_t>(i) * 2 + 1], xj = quad[static_cast<std::size_t>(j) * 2], yj = quad[static_cast<std::size_t>(j) * 2 + 1];
        if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
    }
    return in;
}

bool moves(const std::string& t) { return t == "move" || t == "transform" || t == "spline" || t == "ground"; }
bool rotates(const std::string& t) { return t == "rotate" || t == "transform" || t == "ground"; }
float arrow_length(const std::string& t) { return t == "transform" || t == "ground" ? 0.75f : 1.0f; }
std::string handles_of(const Session& s, const GizmoFrame& f) { return f.ground ? "ground" : s.tool; }
bool has_axis(const Session& s, const std::string& t, int axis) {
    if (s.camera.mode_2d) return axis == 2;  // XY plane and Z rotation only in 2D
    return t != "ground" || axis == 1;
}
bool has_linear_axis(const Session& s, int axis) { return !s.camera.mode_2d || axis < 2; }

// A ring of the rotate gizmo about axis `a`: points in the world, and which face the camera.
void ring(Session& s, const GizmoFrame& f, int a, float w, float h, std::array<V3, kRingSamples>& pts, std::array<bool, kRingSamples>& front) {
    const V3 o = v3(f.origin), b = v3(f.axes[(a + 1) % 3]), c = v3(f.axes[(a + 2) % 3]);
    const Camera cam = effective_scene_camera(s, w, h);
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    const V3 to_cam = cam.orthographic ? v3(fw) * -1.0f : V3{cam.x, cam.y, cam.z} - o;
    const float thresh = -0.05f * length(to_cam);
    for (int i = 0; i < kRingSamples; ++i) {
        const float t = 2 * kPi * static_cast<float>(i) / kRingSamples;
        const V3 r = b * std::cos(t) + c * std::sin(t);
        pts[static_cast<std::size_t>(i)] = o + r * f.size;
        front[static_cast<std::size_t>(i)] = f.ground || dot(r, to_cam) >= thresh;  // the one ring lies flat: nothing of the gizmo stands before its far side
    }
}

V3 grabbed_ring(Session& s, const GizmoFrame& f, GizmoHandle handle, float w, float h, float x, float y) {
    std::array<V3, kRingSamples> pts;
    std::array<bool, kRingSamples> front;
    ring(s, f, static_cast<int>(handle) - static_cast<int>(GizmoHandle::RotateX), w, h, pts, front);
    float best = 1e30f;
    std::size_t at = 0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        float px = 0, py = 0;
        if (!front[i] || !project(s, w, h, pts[i], px, py)) continue;
        if (const float d = (px - x) * (px - x) + (py - y) * (py - y); d < best) { best = d; at = i; }
    }
    return pts[at];
}

V3 rect_corner(const GizmoFrame& f, float u, float v) { return v3(f.centre) + v3(f.axes[f.u]) * u + v3(f.axes[f.v]) * v; }
}  // namespace

std::string_view handle_name(GizmoHandle h) noexcept {
    switch (h) {
        case GizmoHandle::None: return "";
        case GizmoHandle::MoveX: return "move-x";
        case GizmoHandle::MoveY: return "move-y";
        case GizmoHandle::MoveZ: return "move-z";
        case GizmoHandle::MoveXY: return "move-xy";
        case GizmoHandle::MoveYZ: return "move-yz";
        case GizmoHandle::MoveXZ: return "move-xz";
        case GizmoHandle::MoveView: return "move-view";
        case GizmoHandle::RotateX: return "rotate-x";
        case GizmoHandle::RotateY: return "rotate-y";
        case GizmoHandle::RotateZ: return "rotate-z";
        case GizmoHandle::RotateView: return "rotate-view";
        case GizmoHandle::RotateFree: return "rotate-free";
        case GizmoHandle::ScaleX: return "scale-x";
        case GizmoHandle::ScaleY: return "scale-y";
        case GizmoHandle::ScaleZ: return "scale-z";
        case GizmoHandle::ScaleUniform: return "scale-uniform";
        case GizmoHandle::RectLeft: return "rect-left";
        case GizmoHandle::RectRight: return "rect-right";
        case GizmoHandle::RectBottom: return "rect-bottom";
        case GizmoHandle::RectTop: return "rect-top";
        case GizmoHandle::RectBottomLeft: return "rect-bottom-left";
        case GizmoHandle::RectBottomRight: return "rect-bottom-right";
        case GizmoHandle::RectTopLeft: return "rect-top-left";
        case GizmoHandle::RectTopRight: return "rect-top-right";
        case GizmoHandle::RectMove: return "rect-move";
        case GizmoHandle::RectRotate: return "rect-rotate";
        case GizmoHandle::Vertex: return "vertex";
        case GizmoHandle::ZoneFaceXNeg: return "zone-face-x-";
        case GizmoHandle::ZoneFaceXPos: return "zone-face-x+";
        case GizmoHandle::ZoneFaceYNeg: return "zone-face-y-";
        case GizmoHandle::ZoneFaceYPos: return "zone-face-y+";
        case GizmoHandle::ZoneFaceZNeg: return "zone-face-z-";
        case GizmoHandle::ZoneFaceZPos: return "zone-face-z+";
        case GizmoHandle::ZoneRadius: return "zone-radius";
        case GizmoHandle::PortalEdgeLeft: return "portal-edge-left";
        case GizmoHandle::PortalEdgeRight: return "portal-edge-right";
        case GizmoHandle::PortalEdgeTop: return "portal-edge-top";
        case GizmoHandle::PortalEdgeBottom: return "portal-edge-bottom";
        case GizmoHandle::AuditionListener: return "audition-listener";
        case GizmoHandle::Light2DRange: return "light2d-range";
        case GizmoHandle::Light2DDirection: return "light2d-direction";
        case GizmoHandle::Light2DConePos: return "light2d-cone+";
        case GizmoHandle::Light2DConeNeg: return "light2d-cone-";
        case GizmoHandle::Occluder2DA: return "occluder2d-a";
        case GizmoHandle::Occluder2DB: return "occluder2d-b";
        case GizmoHandle::Camera2DFrameLeft: return "camera2d-frame-left";
        case GizmoHandle::Camera2DFrameRight: return "camera2d-frame-right";
        case GizmoHandle::Camera2DFrameBottom: return "camera2d-frame-bottom";
        case GizmoHandle::Camera2DFrameTop: return "camera2d-frame-top";
        case GizmoHandle::Camera2DOffset: return "camera2d-offset";
        case GizmoHandle::Camera2DMarginLeft: return "camera2d-margin-left";
        case GizmoHandle::Camera2DMarginRight: return "camera2d-margin-right";
        case GizmoHandle::Camera2DMarginBottom: return "camera2d-margin-bottom";
        case GizmoHandle::Camera2DMarginTop: return "camera2d-margin-top";
    }
    return "";
}

bool parse_handle(std::string_view name, GizmoHandle& out) noexcept {
    for (int i = 1; i <= static_cast<int>(GizmoHandle::Camera2DMarginTop); ++i) if (handle_name(static_cast<GizmoHandle>(i)) == name) { out = static_cast<GizmoHandle>(i); return true; }
    return false;
}

bool component_handle(GizmoHandle h) noexcept { return h >= GizmoHandle::ZoneFaceXNeg && h <= GizmoHandle::Camera2DMarginTop; }
bool component_2d_handle(GizmoHandle h) noexcept { return h >= GizmoHandle::Light2DRange && h <= GizmoHandle::Camera2DMarginTop; }

namespace {
// A component handle: where it stands and the world axis its drag moves along (the listener's: none, it moves in the view plane).
struct ComponentHandle { GizmoHandle handle = GizmoHandle::None; V3 at, axis; float scale = 1; };

// The component handles in pick order: the zone's faces x- to z+ or its radius, the portal's edges, then the audition's listener.
std::vector<ComponentHandle> component_handles(Session& s, float width, float height) {
    std::vector<ComponentHandle> out;
    ZoneShape z;
    if (selected_zone(s, z)) {
        const V3 o{z.world.at(0, 3), z.world.at(1, 3), z.world.at(2, 3)};
        if (z.shape == 0) {
            const GizmoHandle faces[6] = {GizmoHandle::ZoneFaceXNeg, GizmoHandle::ZoneFaceXPos, GizmoHandle::ZoneFaceYNeg, GizmoHandle::ZoneFaceYPos, GizmoHandle::ZoneFaceZNeg, GizmoHandle::ZoneFaceZPos};
            for (int k = 0; k < 6; ++k) {
                const int a = k / 2;
                const float sign = (k % 2) != 0 ? 1.0f : -1.0f;
                const V3 column{z.world.at(0, a), z.world.at(1, a), z.world.at(2, a)};
                const float len = length(column);
                if (!(len > 1e-8f)) continue;
                ComponentHandle ch;
                ch.handle = faces[k];
                ch.axis = column * (sign / len);
                ch.at = o + column * (sign * z.size[a] / 2);
                ch.scale = len;
                out.push_back(ch);
            }
        } else if (z.shape == 1) {
            const Camera cam = effective_scene_camera(s, width, height);
            float rt[3], up[3], fw[3];
            camera_axes(cam, rt, up, fw);
            float scale = 0;
            for (int a = 0; a < 3; ++a) scale = std::max(scale, length(V3{z.world.at(0, a), z.world.at(1, a), z.world.at(2, a)}));
            ComponentHandle ch;
            ch.handle = GizmoHandle::ZoneRadius;
            ch.axis = normalized(v3(rt));
            ch.at = o + ch.axis * (z.radius * scale);
            ch.scale = scale > 1e-8f ? scale : 1;
            out.push_back(ch);
        }
    }
    PortalShape p;
    if (selected_portal(s, p)) {
        const V3 o{p.world.at(0, 3), p.world.at(1, 3), p.world.at(2, 3)};
        const GizmoHandle edges[4] = {GizmoHandle::PortalEdgeLeft, GizmoHandle::PortalEdgeRight, GizmoHandle::PortalEdgeTop, GizmoHandle::PortalEdgeBottom};
        for (int k = 0; k < 4; ++k) {
            const int a = k / 2;
            const float sign = k == 1 || k == 2 ? 1.0f : -1.0f;
            const V3 column{p.world.at(0, a), p.world.at(1, a), p.world.at(2, a)};
            const float len = length(column);
            if (!(len > 1e-8f)) continue;
            ComponentHandle h;
            h.handle = edges[k];
            h.axis = column * (sign / len);
            h.at = o + column * (sign * p.size[a] / 2);
            h.scale = len;
            out.push_back(h);
        }
    }
    float listener[3];
    if (audition_listener(s, listener, true)) {
        ComponentHandle h;
        h.handle = GizmoHandle::AuditionListener;
        h.at = v3(listener);
        out.push_back(h);
    }
    return out;
}
}  // namespace

namespace {
// The middle of what the last frame drew of `ids` with all below them, else the mean of their origins.
V3 centre_of(Session& s, const scene::Document& d, const std::vector<scene::LocalId>& ids, bool selected) {
    float lo[3], hi[3];
    SceneView& view = scene_view(s);
    if (selected ? view.selection_bounds(lo, hi) : view.drawn_bounds(view.world_entities(ids), lo, hi)) return {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
    V3 sum;
    for (const scene::LocalId id : ids) { float q[3]; entity_position(s, d, id, q); sum = sum + v3(q); }
    return sum * (1.0f / static_cast<float>(ids.size()));
}

// The frame of a tool for entities `ids` (movable ones), along the primary's axes when `local`, at their centre when `center`.
// An axis out of a 32 bit matrix: a part below a millionth is rounding, which 10 m along it would write onto the other axes.
V3 clean_axis(V3 a) {
    double v[3] = {static_cast<double>(a.x), static_cast<double>(a.y), static_cast<double>(a.z)};
    drop_noise(v);
    if ((v[0] != 0) + (v[1] != 0) + (v[2] != 0) == 1) for (double& c : v) if (c != 0) c = std::copysign(1.0, c);
    return {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])};
}

GizmoFrame make_frame(Session& s, const scene::Document& d, const std::vector<scene::LocalId>& ids, scene::LocalId want_primary, bool local, bool center, const std::string& t, float width, float height, bool selected = false, const float* held = nullptr) {
    GizmoFrame f;
    const scene::Document* doc = &d;
    if (ids.empty()) return f;
    const scene::LocalId primary = std::find(ids.begin(), ids.end(), want_primary) != ids.end() ? want_primary : ids.front();
    float p[3];
    entity_position(s, *doc, primary, p);
    if (held != nullptr) {
        for (int i = 0; i < 3; ++i) p[i] = held[i];
    } else if (center) {
        const V3 c = centre_of(s, *doc, ids, selected);
        p[0] = c.x; p[1] = c.y; p[2] = c.z;
    }
    for (int i = 0; i < 3; ++i) f.origin[i] = p[i];
    if (local) {
        const ecs::Entity pe = s.playing() ? s.play_entity(primary) : ecs::kNullEntity;
        const Mat4 m = pe.valid() && s.world() != nullptr ? scene::world_of(*s.world(), pe) : document_matrix(s, *doc, primary);
        for (int a = 0; a < 3; ++a) { const V3 c = clean_axis(normalized(V3{m.at(0, a), m.at(1, a), m.at(2, a)})); f.axes[a][0] = c.x; f.axes[a][1] = c.y; f.axes[a][2] = c.z; }
    }
    const Camera cam = effective_scene_camera(s, width, height);
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    if (t == "rect") {
        // the axis plane that faces the camera most, around the selection's bounds
        if (cam.mode_2d) {
            f.n = 2;
            f.u = 0;
            f.v = 1;
        } else {
            float best = -1;
            for (int a = 0; a < 3; ++a) { const float facing = std::fabs(dot(v3(f.axes[a]), v3(fw))); if (facing > best) { best = facing; f.n = a; } }
            f.u = f.n == 0 ? 2 : 0;
            f.v = f.n == 1 ? 2 : 1;
        }
        float lo[3], hi[3];
        if (!scene_view(s).selection_bounds(lo, hi)) {
            for (int c = 0; c < 3; ++c) { lo[c] = 1e30f; hi[c] = -1e30f; }
            for (const scene::LocalId id : ids) {
                float q[3];
                entity_position(s, *doc, id, q);
                double slo[2], shi[2], spiv[2];
                if (cam.mode_2d && sprite_world_bounds_2d(s, *doc, id, slo, shi, spiv)) {
                    lo[0] = std::min(lo[0], static_cast<float>(slo[0])); hi[0] = std::max(hi[0], static_cast<float>(shi[0]));
                    lo[1] = std::min(lo[1], static_cast<float>(slo[1])); hi[1] = std::max(hi[1], static_cast<float>(shi[1]));
                    lo[2] = std::min(lo[2], q[2]); hi[2] = std::max(hi[2], q[2]);
                } else {
                    for (int c = 0; c < 3; ++c) { lo[c] = std::min(lo[c], q[c] - 0.5f); hi[c] = std::max(hi[c], q[c] + 0.5f); }
                }
            }
        }
        const V3 mid{(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
        float r[4] = {1e30f, 1e30f, -1e30f, -1e30f};
        for (int k = 0; k < 8; ++k) {
            const V3 c{(k & 1) != 0 ? hi[0] : lo[0], (k & 2) != 0 ? hi[1] : lo[1], (k & 4) != 0 ? hi[2] : lo[2]};
            const float cu = dot(c - mid, v3(f.axes[f.u])), cv = dot(c - mid, v3(f.axes[f.v]));
            r[0] = std::min(r[0], cu); r[1] = std::min(r[1], cv); r[2] = std::max(r[2], cu); r[3] = std::max(r[3], cv);
        }
        for (int i = 0; i < 4; ++i) f.rect[i] = r[i];
        f.centre[0] = mid.x; f.centre[1] = mid.y; f.centre[2] = mid.z;
    }
    float eye[3];
    camera_render_eye(cam, eye);
    const float depth = std::max(0.05f, dot(v3(f.origin) - v3(eye), v3(fw)));
    f.size = cam.orthographic ? 2.0f * cam.ortho_size * kGizmoPoints / std::max(1.0f, height) : depth * 2 * std::tan(cam.fov * kPi / 360) * kGizmoPoints / std::max(1.0f, height);
    f.valid = true;
    return f;
}
}  // namespace

namespace { bool held_centre(Session& s, const scene::Document& doc, float out[3]); }

GizmoFrame gizmo_frame(Session& s, float width, float height, bool dragging) {
    const std::string& t = s.tool;
    const scene::Document* doc = edited(s);
    GizmoFrame f;
    if (doc != nullptr && (t == "move" || t == "rotate" || t == "scale" || t == "rect" || t == "transform"))
    {
        float at[3];
        const bool held = dragging && s.pivot_center && held_centre(s, *doc, at);
        f = make_frame(s, *doc, movable(s, *doc, s.selection()), s.primary(), s.space_local, s.pivot_center, t, width, height, true, held ? at : nullptr);
    }
    ZoneShape z;
    const bool zone = doc != nullptr && selected_zone(s, z);
    PortalShape p;
    const bool portal = !zone && doc != nullptr && selected_portal(s, p);
    float listener[3];
    const bool audition = audition_listener(s, listener, true);
    const bool has_2d_comp = doc != nullptr && selected_has_2d_component_handles(s);
    if (f.valid && s.camera.mode_2d && t == "rect" && has_2d_comp && !selection_has_2d_visual_bounds(s)) f.tool = false;
    if (!zone && !portal && !audition && !has_2d_comp) return f;
    if (!f.valid) {
        if (zone) f = make_frame(s, *doc, {z.id}, z.id, false, false, "select", width, height);
        else if (portal) f = make_frame(s, *doc, {p.id}, p.id, false, false, "select", width, height);
        else if (has_2d_comp && !s.selection().empty()) f = make_frame(s, *doc, {s.selection().front()}, s.selection().front(), false, false, "select", width, height);
        else f = gizmo_frame_at(s, listener, nullptr, height);
        f.tool = false;
    }
    f.components = true;
    return f;
}

GizmoFrame gizmo_frame_at(Session& s, const float origin[3], const float axes[3][3], float height) {
    GizmoFrame f;
    for (int i = 0; i < 3; ++i) { f.origin[i] = origin[i]; for (int k = 0; k < 3; ++k) f.axes[i][k] = axes != nullptr ? axes[i][k] : (i == k ? 1.0f : 0.0f); }
    const SceneView& v = scene_view(s);
    const float width = v.width() > 0 ? static_cast<float>(v.width()) / std::max(0.5f, v.scale()) : height;
    const Camera cam = effective_scene_camera(s, width, height);
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    float eye[3];
    camera_render_eye(cam, eye);
    const float depth = std::max(0.05f, dot(v3(f.origin) - v3(eye), v3(fw)));
    f.size = cam.orthographic ? 2.0f * cam.ortho_size * kGizmoPoints / std::max(1.0f, height) : depth * 2 * std::tan(cam.fov * kPi / 360) * kGizmoPoints / std::max(1.0f, height);
    f.valid = true;
    return f;
}

namespace {
GizmoHandle pick_tool(Session& s, const GizmoFrame& f, float width, float height, float x, float y, float tolerance) {
    const std::string t = handles_of(s, f);
    float ox = 0, oy = 0;
    const bool origin = project(s, width, height, v3(f.origin), ox, oy);
    const float centre_dist = std::sqrt((x - ox) * (x - ox) + (y - oy) * (y - oy));
    if (t == "rect") {
        float cx[4], cy[4];
        const float us[4] = {f.rect[0], f.rect[2], f.rect[2], f.rect[0]}, vs[4] = {f.rect[1], f.rect[1], f.rect[3], f.rect[3]};
        for (int i = 0; i < 4; ++i) if (!project(s, width, height, rect_corner(f, us[i], vs[i]), cx[i], cy[i])) return GizmoHandle::None;
        const GizmoHandle corners[4] = {GizmoHandle::RectBottomLeft, GizmoHandle::RectBottomRight, GizmoHandle::RectTopRight, GizmoHandle::RectTopLeft};
        const GizmoHandle edges[4] = {GizmoHandle::RectBottom, GizmoHandle::RectRight, GizmoHandle::RectTop, GizmoHandle::RectLeft};
        float best = tolerance;
        GizmoHandle hit = GizmoHandle::None;
        for (int i = 0; i < 4; ++i) { const float d = std::sqrt((x - cx[i]) * (x - cx[i]) + (y - cy[i]) * (y - cy[i])); if (d <= best) { best = d; hit = corners[i]; } }
        if (hit != GizmoHandle::None) return hit;
        for (int i = 0; i < 4; ++i) { const int j = (i + 1) % 4; const float d = segment_distance(x, y, cx[i], cy[i], cx[j], cy[j]); if (d <= best) { best = d; hit = edges[i]; } }
        if (hit != GizmoHandle::None) return hit;
        const std::array<float, 8> quad{cx[0], cy[0], cx[1], cy[1], cx[2], cy[2], cx[3], cy[3]};
        if (inside(quad, x, y)) return GizmoHandle::RectMove;
        for (int i = 0; i < 4; ++i) { const float d = std::sqrt((x - cx[i]) * (x - cx[i]) + (y - cy[i]) * (y - cy[i])); if (d <= tolerance * 3) return GizmoHandle::RectRotate; }
        return GizmoHandle::None;
    }
    if (!origin) return GizmoHandle::None;
    // the centre: uniform scale (scale, transform) or the view plane (move)
    if (centre_dist <= tolerance) {
        if (t == "scale" || t == "transform") return GizmoHandle::ScaleUniform;
        if (t == "move" || t == "spline") return s.camera.mode_2d ? GizmoHandle::MoveXY : GizmoHandle::MoveView;
        if (t == "rotate" && !s.camera.mode_2d) return GizmoHandle::RotateFree;  // an edge-on ring crosses the centre: the centre turns freely
    }
    if (moves(t)) {
        const GizmoHandle planes[3] = {GizmoHandle::MoveYZ, GizmoHandle::MoveXZ, GizmoHandle::MoveXY};
        for (int n = 0; n < 3; ++n) {
            if (!has_axis(s, t, n)) continue;
            const V3 a = v3(f.axes[(n + 1) % 3]) * f.size, b = v3(f.axes[(n + 2) % 3]) * f.size, o = v3(f.origin);
            std::array<float, 8> quad{};
            const V3 corners[4] = {o + a * 0.2f + b * 0.2f, o + a * 0.45f + b * 0.2f, o + a * 0.45f + b * 0.45f, o + a * 0.2f + b * 0.45f};
            bool ok = true;
            for (std::size_t i = 0; i < 4; ++i) ok = ok && project(s, width, height, corners[i], quad[i * 2], quad[i * 2 + 1]);
            if (ok && inside(quad, x, y)) return planes[n];
        }
    }
    if (moves(t) || t == "scale") {
        const GizmoHandle axes_move[3] = {GizmoHandle::MoveX, GizmoHandle::MoveY, GizmoHandle::MoveZ}, axes_scale[3] = {GizmoHandle::ScaleX, GizmoHandle::ScaleY, GizmoHandle::ScaleZ};
        float best = tolerance;
        GizmoHandle hit = GizmoHandle::None;
        for (int a = 0; a < 3; ++a) {
            if (!has_linear_axis(s, a)) continue;
            float ex = 0, ey = 0;
            if (!project(s, width, height, v3(f.origin) + v3(f.axes[a]) * (f.size * arrow_length(t)), ex, ey)) continue;
            const float d = segment_distance(x, y, ox, oy, ex, ey);
            if (d <= best && std::sqrt((x - ox) * (x - ox) + (y - oy) * (y - oy)) > tolerance * 0.5f) { best = d; hit = t == "scale" ? axes_scale[a] : axes_move[a]; }
        }
        if (hit != GizmoHandle::None) return hit;
    }
    if (rotates(t)) {
        const GizmoHandle rings[3] = {GizmoHandle::RotateX, GizmoHandle::RotateY, GizmoHandle::RotateZ};
        float best = tolerance;
        GizmoHandle hit = GizmoHandle::None;
        for (int a = 0; a < 3; ++a) {
            if (!has_axis(s, t, a)) continue;
            std::array<V3, kRingSamples> pts;
            std::array<bool, kRingSamples> front;
            ring(s, f, a, width, height, pts, front);
            for (int i = 0; i < kRingSamples; ++i) {
                const int j = (i + 1) % kRingSamples;
                if (!front[static_cast<std::size_t>(i)] || !front[static_cast<std::size_t>(j)]) continue;
                float ax = 0, ay = 0, bx = 0, by = 0;
                if (!project(s, width, height, pts[static_cast<std::size_t>(i)], ax, ay) || !project(s, width, height, pts[static_cast<std::size_t>(j)], bx, by)) continue;
                const float d = segment_distance(x, y, ax, ay, bx, by);
                if (d <= best) { best = d; hit = rings[a]; }
            }
        }
        if (hit != GizmoHandle::None) return hit;
        const float view_ring = kGizmoPoints * 1.15f;
        if (t != "ground" && !s.camera.mode_2d && std::fabs(centre_dist - view_ring) <= tolerance) return GizmoHandle::RotateView;
        if (t == "rotate" && !s.camera.mode_2d && centre_dist < kGizmoPoints) return GizmoHandle::RotateFree;
    }
    return GizmoHandle::None;
}
}  // namespace

GizmoHandle gizmo_pick(Session& s, const GizmoFrame& f, float width, float height, float x, float y, float tolerance) {
    if (!f.valid) return GizmoHandle::None;
    if (f.components) {
        float best_2d = tolerance;
        GizmoHandle hit_2d = GizmoHandle::None;
        for (const Scene2DHandle& h : scene_2d_component_handles(s, width, height)) {
            float hx = 0, hy = 0;
            if (!project(s, width, height, v3(h.at), hx, hy)) continue;
            const float d = std::sqrt((x - hx) * (x - hx) + (y - hy) * (y - hy));
            if (d < best_2d || (d <= best_2d && hit_2d == GizmoHandle::None)) { best_2d = d; hit_2d = h.handle; }
        }
        if (hit_2d != GizmoHandle::None) return hit_2d;
    }
    if (f.tool) {
        const GizmoHandle hit = pick_tool(s, f, width, height, x, y, tolerance);
        if (hit != GizmoHandle::None || !f.components) return hit;
    }
    if (!f.components) return GizmoHandle::None;
    // the nearest component handle within the tolerance; equals keep the first in list order
    float best = tolerance;
    GizmoHandle hit = GizmoHandle::None;
    for (const ComponentHandle& h : component_handles(s, width, height)) {
        float hx = 0, hy = 0;
        if (!project(s, width, height, h.at, hx, hy)) continue;
        const float d = std::sqrt((x - hx) * (x - hx) + (y - hy) * (y - hy));
        if (d < best || (d <= best && hit == GizmoHandle::None)) { best = d; hit = h.handle; }
    }
    return hit;
}

namespace {
void paint_tool(Session& s, const GizmoFrame& f, ui::DrawList& out, const ui::Rect& r, GizmoHandle hot) {
    const std::string t = handles_of(s, f);
    const float w = r.width, h = r.height;
    const auto at = [&](V3 p, float& x, float& y) { if (!project(s, w, h, p, x, y)) return false; x += r.x; y += r.y; return true; };
    const UserPreferences& up = user_preferences(s);
    const ui::Color axis_colours[3] = {ui::Color::rgba(up.gizmo_x[0], up.gizmo_x[1], up.gizmo_x[2], 1), ui::Color::rgba(up.gizmo_y[0], up.gizmo_y[1], up.gizmo_y[2], 1), ui::Color::rgba(up.gizmo_z[0], up.gizmo_z[1], up.gizmo_z[2], 1)};
    const ui::Color highlight = ui::Color::rgba(1, 0.85f, 0.2f, 1), neutral = ui::Color::rgba(0.85f, 0.85f, 0.85f, 0.9f);
    const auto colour = [&](GizmoHandle handle, const ui::Color& c) { return handle == hot ? highlight : c; };
    float ox = 0, oy = 0;
    if (t == "rect") {
        float cx[4], cy[4];
        const float us[4] = {f.rect[0], f.rect[2], f.rect[2], f.rect[0]}, vs[4] = {f.rect[1], f.rect[1], f.rect[3], f.rect[3]};
        for (int i = 0; i < 4; ++i) if (!at(rect_corner(f, us[i], vs[i]), cx[i], cy[i])) return;
        const GizmoHandle corners[4] = {GizmoHandle::RectBottomLeft, GizmoHandle::RectBottomRight, GizmoHandle::RectTopRight, GizmoHandle::RectTopLeft};
        const GizmoHandle edges[4] = {GizmoHandle::RectBottom, GizmoHandle::RectRight, GizmoHandle::RectTop, GizmoHandle::RectLeft};
        if (hot == GizmoHandle::RectMove) { const float poly[8] = {cx[0], cy[0], cx[1], cy[1], cx[2], cy[2], cx[3], cy[3]}; out.polygon(poly, ui::Color::rgba(1, 0.85f, 0.2f, 0.12f)); }
        for (int i = 0; i < 4; ++i) { const int j = (i + 1) % 4; out.line(cx[i], cy[i], cx[j], cy[j], 1.5f, colour(edges[i], neutral)); }
        for (int i = 0; i < 4; ++i) { const float radii[4] = {4, 4, 4, 4}; out.rect(ui::Rect{cx[i] - 4, cy[i] - 4, 8, 8}, colour(corners[i], ui::Color::rgba(0.3f, 0.55f, 1, 1)), radii); }
        float px = 0, py = 0;
        if (at(v3(f.centre), px, py)) { const float radii[4] = {3, 3, 3, 3}; out.rect(ui::Rect{px - 3, py - 3, 6, 6}, colour(GizmoHandle::RectRotate, neutral), radii); }
        return;
    }
    if (!at(v3(f.origin), ox, oy)) return;
    if (rotates(t)) {
        const GizmoHandle rings[3] = {GizmoHandle::RotateX, GizmoHandle::RotateY, GizmoHandle::RotateZ};
        for (int a = 0; a < 3; ++a) {
            if (!has_axis(s, t, a)) continue;
            std::array<V3, kRingSamples> pts;
            std::array<bool, kRingSamples> front;
            ring(s, f, a, w, h, pts, front);
            std::vector<float> line;
            const auto flush = [&] { if (line.size() >= 4) out.polyline(line, 2, colour(rings[a], axis_colours[a])); line.clear(); };
            for (int i = 0; i <= kRingSamples; ++i) {
                const std::size_t k = static_cast<std::size_t>(i % kRingSamples);
                float x = 0, y = 0;
                if (!front[k] || !at(pts[k], x, y)) { flush(); continue; }
                line.push_back(x); line.push_back(y);
            }
            flush();
        }
        std::vector<float> view;
        for (int i = 0; i <= kRingSamples; ++i) { const float a = 2 * kPi * static_cast<float>(i) / kRingSamples; view.push_back(ox + std::cos(a) * kGizmoPoints * 1.15f); view.push_back(oy + std::sin(a) * kGizmoPoints * 1.15f); }
        if (t != "ground" && !s.camera.mode_2d) out.polyline(view, 1.5f, colour(GizmoHandle::RotateView, neutral));
        if (t == "rotate" && !s.camera.mode_2d && hot == GizmoHandle::RotateFree) {
            std::vector<float> disc;
            for (int i = 0; i < kRingSamples; ++i) { const float a = 2 * kPi * static_cast<float>(i) / kRingSamples; disc.push_back(ox + std::cos(a) * kGizmoPoints); disc.push_back(oy + std::sin(a) * kGizmoPoints); }
            out.polygon(disc, ui::Color::rgba(1, 1, 1, 0.08f));
        }
    }
    if (moves(t)) {
        const GizmoHandle planes[3] = {GizmoHandle::MoveYZ, GizmoHandle::MoveXZ, GizmoHandle::MoveXY};
        for (int n = 0; n < 3; ++n) {
            if (!has_axis(s, t, n)) continue;
            const V3 a = v3(f.axes[(n + 1) % 3]) * f.size, b = v3(f.axes[(n + 2) % 3]) * f.size, o = v3(f.origin);
            const V3 corners[4] = {o + a * 0.2f + b * 0.2f, o + a * 0.45f + b * 0.2f, o + a * 0.45f + b * 0.45f, o + a * 0.2f + b * 0.45f};
            float poly[8];
            bool ok = true;
            for (int i = 0; i < 4; ++i) ok = ok && at(corners[i], poly[i * 2], poly[i * 2 + 1]);
            if (!ok) continue;
            ui::Color c = colour(planes[n], axis_colours[n]);
            c.a = planes[n] == hot ? 0.6f : 0.35f;
            out.polygon(poly, c);
        }
    }
    if (moves(t) || t == "scale") {
        const GizmoHandle move_axes[3] = {GizmoHandle::MoveX, GizmoHandle::MoveY, GizmoHandle::MoveZ}, scale_axes[3] = {GizmoHandle::ScaleX, GizmoHandle::ScaleY, GizmoHandle::ScaleZ};
        for (int a = 0; a < 3; ++a) {
            if (!has_linear_axis(s, a)) continue;
            float ex = 0, ey = 0;
            if (!at(v3(f.origin) + v3(f.axes[a]) * (f.size * arrow_length(t)), ex, ey)) continue;
            const GizmoHandle handle = t == "scale" ? scale_axes[a] : move_axes[a];
            const ui::Color c = colour(handle, axis_colours[a]);
            out.line(ox, oy, ex, ey, 2, c);
            if (t == "scale") { out.rect(ui::Rect{ex - 4, ey - 4, 8, 8}, c); continue; }
            // the arrow's head: a triangle along the screen direction of the axis
            const float dx = ex - ox, dy = ey - oy, l = std::sqrt(dx * dx + dy * dy);
            if (l < 1) continue;
            const float ux = dx / l, uy = dy / l;
            const float head[6] = {ex + ux * 12, ey + uy * 12, ex - uy * 5, ey + ux * 5, ex + uy * 5, ey - ux * 5};
            out.polygon(head, c);
        }
    }
    if (t == "move" || t == "spline") { const float w4[4] = {1.5f, 1.5f, 1.5f, 1.5f}; out.border(ui::Rect{ox - 6, oy - 6, 12, 12}, colour(GizmoHandle::MoveView, neutral), w4); }
    if (t == "scale" || t == "transform") out.rect(ui::Rect{ox - 5, oy - 5, 10, 10}, colour(GizmoHandle::ScaleUniform, neutral));
}
}  // namespace

void paint_gizmo(Session& s, const GizmoFrame& f, ui::DrawList& out, const ui::Rect& r, GizmoHandle hot) {
    if (!f.valid) return;
    if (f.tool) paint_tool(s, f, out, r, hot);
    if (!f.components) return;
    const ui::Color handle = theme_colour("--audio-zone-handle"), lit = theme_colour("--audio-handle-hot"), listener = theme_colour("--audio-listener");
    for (const ComponentHandle& h : component_handles(s, r.width, r.height)) {
        float x = 0, y = 0;
        if (!project(s, r.width, r.height, h.at, x, y)) continue;
        x += r.x;
        y += r.y;
        const bool hot_one = h.handle == hot;
        if (h.handle == GizmoHandle::AuditionListener) {
            std::vector<float> ring;
            for (int i = 0; i <= 24; ++i) { const float a = 2 * kPi * static_cast<float>(i) / 24; ring.push_back(x + std::cos(a) * 7); ring.push_back(y + std::sin(a) * 7); }
            out.polyline(ring, 2, hot_one ? lit : listener);
            const float radii[4] = {2, 2, 2, 2};
            out.rect(ui::Rect{x - 2, y - 2, 4, 4}, hot_one ? lit : listener, radii);
            continue;
        }
        const float half = h.handle == GizmoHandle::ZoneRadius ? 4.5f : 4.0f;
        const float radii[4] = {h.handle == GizmoHandle::ZoneRadius ? half : 1.0f, h.handle == GizmoHandle::ZoneRadius ? half : 1.0f, h.handle == GizmoHandle::ZoneRadius ? half : 1.0f, h.handle == GizmoHandle::ZoneRadius ? half : 1.0f};
        out.rect(ui::Rect{x - half, y - half, half * 2, half * 2}, hot_one ? lit : handle, radii);
    }
    const ui::Color lit_2d = ui::Color::rgba(1.0f, 0.85f, 0.20f, 1.0f);
    for (const Scene2DHandle& h : scene_2d_component_handles(s, r.width, r.height)) {
        float sx = 0.0f, sy = 0.0f;
        if (!project(s, r.width, r.height, v3(h.at), sx, sy)) continue;
        sx += r.x;
        sy += r.y;
        const bool is_hot = h.handle == hot;
        ui::Color fill = ui::Color::rgba(0.98f, 0.82f, 0.34f, 0.96f);
        float half = 4.5f;
        float radius = 4.5f;
        if (h.handle >= GizmoHandle::Light2DRange && h.handle <= GizmoHandle::Light2DConeNeg) {
            fill = h.handle == GizmoHandle::Light2DDirection ? ui::Color::rgba(0.45f, 0.88f, 1.0f, 0.96f) : ui::Color::rgba(1.0f, 0.90f, 0.42f, 0.96f);
            radius = h.handle == GizmoHandle::Light2DDirection ? 1.5f : half;
        } else if (h.handle == GizmoHandle::Occluder2DA || h.handle == GizmoHandle::Occluder2DB) {
            fill = ui::Color::rgba(0.98f, 0.56f, 0.24f, 0.96f);
            radius = 1.5f;
        } else if (h.handle == GizmoHandle::Camera2DOffset) {
            fill = ui::Color::rgba(0.95f, 0.55f, 0.92f, 0.96f);
            radius = half;
        } else if (h.handle >= GizmoHandle::Camera2DMarginLeft && h.handle <= GizmoHandle::Camera2DMarginTop) {
            fill = ui::Color::rgba(0.35f, 0.85f, 0.96f, 0.96f);
            half = 4.0f;
            radius = 1.0f;
        } else {
            radius = 1.5f;
        }
        const float radii[4] = {radius, radius, radius, radius};
        out.rect(ui::Rect{sx - half, sy - half, half * 2.0f, half * 2.0f}, is_hot ? lit_2d : fill, radii);
    }
}

// ---- the drag and the transform commands ---------------------------------------------------------

namespace {
struct Start {
    scene::LocalId id;
    Mat4 parent;          // the parent's world matrix (identity at the root)
    AffD parent_d;        // the parent's double-precision world affine matrix
    Q parent_rotation;
    V3 world;             // the entity's world position
    double world_d[3] = {0, 0, 0};
    Q world_rotation;
    float t[3], q[4], s[3];  // the local Transform
    double at[3] = {0, 0, 0};  // the position a step is added to: td in its short form
    double td[3] = {0, 0, 0}, qd[4] = {0, 0, 0, 1}, sd[3] = {1, 1, 1};  // as the document writes it
    bool has_affine = false;
    bool has_transform = false;
    double affine[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
};

// A step in 64 bit: it is added to the document's own numbers.
struct Step {
    double x = 0, y = 0, z = 0;
    Step() = default;
    Step(double sx, double sy, double sz) : x(sx), y(sy), z(sz) {}
    Step(V3 v) : x(static_cast<double>(v.x)), y(static_cast<double>(v.y)), z(static_cast<double>(v.z)) {}  // NOLINT(google-explicit-constructor)
};
Step operator+(Step a, Step b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Step along(V3 axis, double v) { return {static_cast<double>(axis.x) * v, static_cast<double>(axis.y) * v, static_cast<double>(axis.z) * v}; }
V3 narrow(Step v) { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }

struct Edit {
    Step translate;             // world delta
    Q rotation;                 // world rotation about `pivot`
    bool rotates = false;
    V3 pivot;
    bool own_pivot = false;     // each entity turns or scales about its own position
    float factors[3] = {1, 1, 1};  // scale along `basis`
    bool scales = false;
    V3 basis[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    V3 anchor;                  // what a scale keeps in place (with own_pivot: each entity's position)
};

bool snapshot(Session& s, const scene::Document& doc, const std::vector<scene::LocalId>& ids, std::vector<Start>& out, std::string& error) {
    out.clear();
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        if (s.playing()) {
            for (const auto* part = e; part; part = part->parent.valid() ? doc.find(part->parent) : nullptr) s.refresh_play_transform(part->id);
        }
        const auto tr = e->components.find("Transform");
        const auto af = e->components.find("AffineTransform");
        if (tr == e->components.end() && af == e->components.end()) continue;
        Start st;
        st.id = id;
        st.has_transform = tr != e->components.end();
        if (af != e->components.end()) {
            scene::AffineTransform at;
            if (!scene::read_affine_json(af->second, at.matrix)) { error = e->name + ": its AffineTransform lacks a 12-number matrix"; return false; }
            st.has_affine = true;
            for (int i = 0; i < 12; ++i) st.affine[i] = at.matrix[i];
            const scene::Transform approx = scene::nearest_trs(at.matrix);
            st.t[0] = approx.position.x; st.t[1] = approx.position.y; st.t[2] = approx.position.z;
            st.q[0] = approx.rotation.x; st.q[1] = approx.rotation.y; st.q[2] = approx.rotation.z; st.q[3] = approx.rotation.w;
            st.s[0] = approx.scale.x; st.s[1] = approx.scale.y; st.s[2] = approx.scale.z;
        }
        if (!st.has_affine && tr != e->components.end()) {
            if (!numbers(tr->second.find("position"), 3, st.t) || !numbers(tr->second.find("rotation"), 4, st.q) || !numbers(tr->second.find("scale"), 3, st.s)) {
                error = e->name + ": its Transform lacks a position, rotation or scale";
                return false;
            }
        }
        if (tr != e->components.end()) { (void)numbers(tr->second.find("position"), 3, st.td); (void)numbers(tr->second.find("rotation"), 4, st.qd); (void)numbers(tr->second.find("scale"), 3, st.sd); }
        for (int i = 0; i < 3; ++i) st.at[i] = short_form(st.td[i]);
        st.parent = e->parent.valid() ? prefab_world_matrix(s, doc, e->parent) : Mat4::identity();
        st.parent_d = e->parent.valid() ? document_world_affine_d(s, doc, e->parent) : AffD{};
        st.parent_rotation = quat_of(st.parent);
        float p[3];
        entity_position(s, doc, id, p);
        st.world = v3(p);
        if (st.has_affine) {
            AffD loc;
            for (int i = 0; i < 12; ++i) loc.m[i] = st.affine[i];
            const AffD wd = affd_mul(st.parent_d, loc);
            st.world_d[0] = wd.m[9]; st.world_d[1] = wd.m[10]; st.world_d[2] = wd.m[11];
        } else {
            const double* const m = st.parent_d.m;
            for (int i = 0; i < 3; ++i) st.world_d[i] = m[i] * st.at[0] + m[3 + i] * st.at[1] + m[6 + i] * st.at[2] + m[9 + i];
        }
        st.world_rotation = unit(mul(st.parent_rotation, Q{st.q[0], st.q[1], st.q[2], st.q[3]}));
        out.push_back(st);
    }
    if (out.empty()) { error = "nothing selected carries a Transform"; return false; }
    return true;
}

// The offset of a point from what an edit turns or scales about.
void offset_from(const Start& st, bool own, V3 about, double out[3]) {
    out[0] = own ? 0 : static_cast<double>(st.world.x) - static_cast<double>(about.x);
    out[1] = own ? 0 : static_cast<double>(st.world.y) - static_cast<double>(about.y);
    out[2] = own ? 0 : static_cast<double>(st.world.z) - static_cast<double>(about.z);
}

// The step of the entity's origin under `e` in its parent's space.
void local_step(const Start& st, const Edit& e, double out[3]) {
    double step[3] = {e.translate.x, e.translate.y, e.translate.z};
    if (e.rotates) {
        double off[3];
        offset_from(st, e.own_pivot, e.pivot, off);
        for (int i = 0; i < 3 && !e.own_pivot; ++i) off[i] += step[i];
        const AffD r = affd_rotation(e.rotation);
        for (int i = 0; i < 3; ++i) step[i] += r.m[i] * off[0] + r.m[3 + i] * off[1] + r.m[6 + i] * off[2] - off[i];
    }
    if (e.scales) {
        double off[3], add[3] = {0, 0, 0};
        offset_from(st, e.own_pivot, e.anchor, off);
        for (int i = 0; i < 3 && !e.own_pivot; ++i) off[i] += step[i];
        for (int k = 0; k < 3; ++k) {
            const double b[3] = {static_cast<double>(e.basis[k].x), static_cast<double>(e.basis[k].y), static_cast<double>(e.basis[k].z)};
            const double grown = (off[0] * b[0] + off[1] * b[1] + off[2] * b[2]) * (static_cast<double>(e.factors[k]) - 1);
            for (int i = 0; i < 3; ++i) add[i] += b[i] * grown;
        }
        for (int i = 0; i < 3; ++i) step[i] += add[i];
    }
    const AffD inv = affd_inverse(st.parent_d);
    for (int i = 0; i < 3; ++i) out[i] = inv.m[i] * step[0] + inv.m[3 + i] * step[1] + inv.m[6 + i] * step[2];
    // a parent that turns nothing leaves no rounding on the other axes: a centimetre beside 20 km stays
    const bool straight = inv.m[1] == 0 && inv.m[2] == 0 && inv.m[3] == 0 && inv.m[5] == 0 && inv.m[6] == 0 && inv.m[7] == 0;
    if (e.rotates || e.scales || !straight) drop_noise(out);
}

// What a 32 bit world position lost of the document's: a step from `at` onto a target starts at the number the document holds.
Step onto(const std::vector<Start>& starts, V3 at, Step step) {
    const Start* from = starts.size() == 1 ? &starts.front() : nullptr;
    for (const Start& st : starts) if (from == nullptr && st.world.x == at.x && st.world.y == at.y && st.world.z == at.z) from = &st;
    if (from == nullptr) return step;
    const auto rest = [](double v, float world, double exact) { return v == 0 ? 0 : v + (static_cast<double>(world) - exact); };
    return {rest(step.x, from->world.x, from->world_d[0]), rest(step.y, from->world.y, from->world_d[1]), rest(step.z, from->world.z, from->world_d[2])};
}
// a ray finds a surface to a micrometre at best: 9.5e-9 is a ground at 0
double hit_at(float v) { return std::round(static_cast<double>(v) * 1e6) / 1e6; }
Step difference(V3 to, V3 from) { return Step(to) + along(from, -1); }

// The batch that sets what `e` changes, from the state at its start: an axis that does not move keeps its number, so a drag's updates merge.
// `wrote`: what a drag's updates before wrote per entity, kept written when this one leaves it at the start.
scene::Command build(const std::vector<Start>& starts, const Edit& e, Array& report, std::vector<std::array<bool, 3>>* wrote = nullptr) {
    std::vector<scene::Command> batch;
    if (wrote != nullptr) wrote->resize(starts.size());
    for (std::size_t n = 0; n < starts.size(); ++n) {
        const Start& st = starts[n];
        double step[3];
        local_step(st, e, step);
        const bool turned = e.rotates && (e.rotation.x != 0 || e.rotation.y != 0 || e.rotation.z != 0);
        const bool scaled = e.scales && (e.factors[0] != 1 || e.factors[1] != 1 || e.factors[2] != 1);
        const auto moves = [&](bool own, V3 about) { return !own && (st.world.x != about.x || st.world.y != about.y || st.world.z != about.z); };
        const bool places = (!e.rotates && !e.scales) || e.translate.x != 0 || e.translate.y != 0 || e.translate.z != 0 || (e.rotates && moves(e.own_pivot, e.pivot)) || (e.scales && moves(e.own_pivot, e.anchor));
        double t[3], q[4], sc[3];
        for (int i = 0; i < 3; ++i) { t[i] = st.td[i]; sc[i] = st.sd[i]; }
        for (int i = 0; i < 4; ++i) q[i] = st.qd[i];
        if (st.has_affine) {
            AffD local;
            for (int i = 0; i < 12; ++i) local.m[i] = st.affine[i];
            if (turned || scaled) {
                AffD w = affd_mul(st.parent_d, local);
                const V3 about = e.rotates ? e.pivot : e.anchor;
                const double px = e.own_pivot ? st.world_d[0] : static_cast<double>(about.x), py = e.own_pivot ? st.world_d[1] : static_cast<double>(about.y), pz = e.own_pivot ? st.world_d[2] : static_cast<double>(about.z);
                if (turned) w = affd_mul(affd_rotation(e.rotation), affd_mul(affd_translation(-px, -py, -pz), w));
                else w = affd_mul(affd_translation(-px, -py, -pz), w);
                if (scaled) {
                    AffD b, bt, f;
                    for (int c = 0; c < 3; ++c) {
                        const double bx = static_cast<double>(e.basis[c].x), by = static_cast<double>(e.basis[c].y), bz = static_cast<double>(e.basis[c].z);
                        b.m[c * 3 + 0] = bx; b.m[c * 3 + 1] = by; b.m[c * 3 + 2] = bz;
                        bt.m[0 * 3 + c] = bx; bt.m[1 * 3 + c] = by; bt.m[2 * 3 + c] = bz;
                        f.m[c * 3 + c] = static_cast<double>(e.factors[c]);
                    }
                    w = affd_mul(b, affd_mul(f, affd_mul(bt, w)));
                }
                const AffD turned_local = affd_mul(affd_inverse(st.parent_d), affd_mul(affd_translation(px, py, pz), w));
                for (int i = 0; i < 9; ++i) local.m[i] = turned_local.m[i];
            }
            for (int i = 0; i < 3; ++i) local.m[9 + i] += step[i];
            batch.push_back(scene::cmd_set_property(st.id, "AffineTransform", "matrix", array_of_d12(local.m)));
            const scene::Transform trs = scene::nearest_trs(local.m);
            const float near_t[3] = {trs.position.x, trs.position.y, trs.position.z}, near_q[4] = {trs.rotation.x, trs.rotation.y, trs.rotation.z, trs.rotation.w}, near_s[3] = {trs.scale.x, trs.scale.y, trs.scale.z};
            for (int i = 0; i < 3; ++i) if (!st.has_transform || static_cast<float>(t[i]) != near_t[i]) t[i] = tidy(static_cast<double>(near_t[i]));
            if (turned || scaled || !st.has_transform) {
                for (int i = 0; i < 4; ++i) q[i] = tidy(static_cast<double>(near_q[i]));
                for (int i = 0; i < 3; ++i) sc[i] = tidy(static_cast<double>(near_s[i]));
            }
        } else {
            for (int i = 0; i < 3; ++i) if (step[i] != 0) t[i] = tidy(st.at[i] + step[i]);
            if (turned) {
                const Qd parent = wide(st.parent_rotation), back{-parent.x, -parent.y, -parent.z, parent.w};
                Qd turn = mul(back, mul(wide(e.rotation), parent));
                double about[3] = {turn.x, turn.y, turn.z};
                drop_noise(about);
                const Qd now = unit(mul(Qd{about[0], about[1], about[2], turn.w}, unit(Qd{st.qd[0], st.qd[1], st.qd[2], st.qd[3]})));
                q[0] = tidy(now.x); q[1] = tidy(now.y); q[2] = tidy(now.z); q[3] = tidy(now.w);
            }
            // each local axis takes the factor of the gizmo axis it lies along most
            for (int j = 0; j < 3 && scaled; ++j) {
                const V3 axis = rotate(st.world_rotation, V3{j == 0 ? 1.0f : 0.0f, j == 1 ? 1.0f : 0.0f, j == 2 ? 1.0f : 0.0f});
                int k = 0;
                for (int c = 1; c < 3; ++c) if (std::fabs(dot(axis, e.basis[c])) > std::fabs(dot(axis, e.basis[k]))) k = c;
                if (e.factors[k] != 1) sc[j] = tidy(st.sd[j] * static_cast<double>(e.factors[k]));
            }
        }
        if (st.has_transform) {
            std::array<bool, 3> writes{places, e.rotates || (st.has_affine && e.scales), e.scales || (st.has_affine && e.rotates)};
            if (wrote != nullptr) {
                for (std::size_t i = 0; i < 3; ++i) writes[i] = writes[i] || (*wrote)[n][i];
                (*wrote)[n] = writes;
            }
            if (writes[0]) batch.push_back(scene::cmd_set_property(st.id, "Transform", "position", array_of_d(t, 3)));
            if (writes[1]) batch.push_back(scene::cmd_set_property(st.id, "Transform", "rotation", array_of_d(q, 4)));
            if (writes[2]) batch.push_back(scene::cmd_set_property(st.id, "Transform", "scale", array_of_d(sc, 3)));
        }
        report.emplace_back(Value(Object{{"id", Value(st.id.str())}, {"position", array_of_d(t, 3)}, {"rotation", array_of_d(q, 4)}, {"scale", array_of_d(sc, 3)}}));
    }
    return scene::cmd_batch(std::move(batch));
}

float snap_to(float v, float step) { return step > 0 ? std::round(v / step) * step : v; }
double snap_exact(double v, float step) { return step > 0 ? std::round(v / tidy(static_cast<double>(step))) * tidy(static_cast<double>(step)) : v; }
// A move of `delta` from `from` along one axis: whole steps, or onto the world's grid.
bool on_grid(const Session& s) { return s.snap.world && !s.space_local; }
double snap_move(const Session& s, float from, float delta) {
    const double at = static_cast<double>(from), by = static_cast<double>(delta);
    return on_grid(s) ? snap_exact(at + by, s.snap.move) - at : snap_exact(by, s.snap.move);
}

constexpr float kRayReach = 100000;  // metres
constexpr float kVertexPoints = 24;  // how far from the pointer a vertex is taken, in viewport points

// kVertexPoints as metres off a ray per metre along it.
float vertex_spread(const Camera& cam, float height) { return cam.orthographic ? kVertexPoints * 2.0f * cam.ortho_size / std::max(1.0f, height) : kVertexPoints * 2 * std::tan(cam.fov * kPi / 360) / std::max(1.0f, height); }

// A drag in progress: what the entities were when it began, so every update applies the whole drag from there and merges into one step.
struct DragState final : CommandState {
    std::optional<FieldHandle> bound;
    std::uint64_t opened = 0, revision = 0;
    GizmoHandle handle = GizmoHandle::None;
    float x0 = 0, y0 = 0, width = 0, height = 0;
    std::vector<std::array<float, 10>> written;  // each entity's Transform after this drag's last update
    std::vector<std::array<bool, 3>> fields;     // each entity's position, rotation and scale: written by an update of this drag
    const void* doc = nullptr;
    GizmoFrame frame;
    std::vector<Start> starts;
    V3 moved;                   // how far the last update moved the handle
    V3 grab;                    // the ring point a rotate handle was grabbed at
    bool wait = true;           // finish the meshes a snap meets; a pointer's move takes their bounds until they are read
    bool pending = false;       // the last update stands on such bounds
    bool on_vertex = false;     // the vertex drag stands on another vertex
    V3 base;                    // the middle of the selection's underside, what a surface snap sets down
    std::vector<std::uint64_t> moving;  // the world entities of the selection: no surface to itself
    // a component handle's drag: the zone's field from its start, or the audition's listener in the view plane
    bool component = false;
    scene::LocalId target;
    std::string type, field;
    V3 axis, at;
    float scale = 1, t0 = 0, size0[3] = {0, 0, 0}, radius0 = 0;
    Value wrote;                // the field after the last update
    V3 listener0, plane0, normal;
    Scene2DHandle handle_2d;
    V3 plane_hit0;
    bool has_bounds_2d = false;
    double lo0_2d[2] = {0.0, 0.0}, hi0_2d[2] = {0.0, 0.0}, pivot0_2d[2] = {0.0, 0.0};
    std::vector<Neighbour2D> neighbours_2d;
    bool neighbours_2d_ready = false;
    std::vector<SnapGuide2D> guides_2d;
};

DragState& drag_state(Session& s) {
    const std::string key = s.seat() != nullptr ? "editor.gizmo:" + s.seat()->name : std::string("editor.gizmo");
    std::unique_ptr<CommandState>& st = s.command_state(key);
    if (st == nullptr) st = std::make_unique<DragState>();
    return static_cast<DragState&>(*st);
}

}  // namespace

void warm_surface(Session& s, float width, float height, float x, float y) {
    if (s.selection().empty() || (s.tool != "move" && s.tool != "transform")) return;
    const Camera cam = effective_scene_camera(s, width, height);
    float eye[3], dir[3];
    view_ray(cam, width, height, x, y, eye, dir);
    SurfaceHit hit;
    (void)surface_ray(s, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, kRayReach, {}, hit, false);
}

void finish_field_drag(Session& s) {
    auto& d = drag_state(s);
    if (d.bound) d = DragState{};
}

bool drag_pending(Session& s) { return drag_state(s).pending; }

VertexMarks vertex_marks(Session& s, float width, float height, float x, float y, bool dragging) {
    VertexMarks m;
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return m;
    const Camera cam = effective_scene_camera(s, width, height);
    float eye[3], dir[3];
    view_ray(cam, width, height, x, y, eye, dir);
    const schema::Vec3 from{eye[0], eye[1], eye[2]}, along{dir[0], dir[1], dir[2]};
    const float spread = vertex_spread(cam, height);
    const std::vector<scene::LocalId> ids = movable(s, *doc, s.selection());
    const std::vector<std::uint64_t> own = scene_view(s).world_entities(ids);
    VertexHit at, to;
    const DragState& d = drag_state(s);
    const bool holds = dragging && d.handle == GizmoHandle::Vertex && d.doc == static_cast<const void*>(doc);
    if (holds) {
        m.held = true;
        m.target = d.on_vertex && nearest_vertex(s, from, along, spread, own, false, to, false, cam.orthographic);
        // what the drag holds: where its vertex stands now
        const V3 now = m.target ? V3{to.point.x, to.point.y, to.point.z} : V3{eye[0], eye[1], eye[2]} + V3{dir[0], dir[1], dir[2]} * dot(d.grab - V3{eye[0], eye[1], eye[2]}, V3{dir[0], dir[1], dir[2]});
        m.at[0] = now.x; m.at[1] = now.y; m.at[2] = now.z;
    } else if (!own.empty() && nearest_vertex(s, from, along, spread, own, true, at, false, cam.orthographic)) {
        m.held = true;
        m.at[0] = at.point.x; m.at[1] = at.point.y; m.at[2] = at.point.z;
    }
    if (m.target) { m.to[0] = to.point.x; m.to[1] = to.point.y; m.to[2] = to.point.z; }
    return m;
}

void gizmo_document_moved(Session& s, const void* from, const void* to, const std::map<scene::LocalId, scene::LocalId>& ids) {
    DragState& d = drag_state(s);
    if (d.doc != from) return;
    d.doc = to;
    for (Start& st : d.starts) if (const auto it = ids.find(st.id); it != ids.end()) st.id = it->second;
}

namespace {
// An entity's position, rotation and scale as the document holds them.
bool read_transform(const scene::Document& doc, scene::LocalId id, std::array<float, 10>& out) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    if (const auto af = e->components.find("AffineTransform"); af != e->components.end()) {
        scene::AffineTransform at;
        if (scene::read_affine_json(af->second, at.matrix)) {
            const scene::Transform trs = scene::nearest_trs(at.matrix);
            out = {trs.position.x, trs.position.y, trs.position.z, trs.rotation.x, trs.rotation.y, trs.rotation.z, trs.rotation.w, trs.scale.x, trs.scale.y, trs.scale.z};
            return true;
        }
    }
    if (const auto tr = e->components.find("Transform"); tr != e->components.end() && numbers(tr->second.find("position"), 3, &out[0]) && numbers(tr->second.find("rotation"), 4, &out[3]) && numbers(tr->second.find("scale"), 3, &out[7])) return true;
    return false;
}

// The entities still stand where this drag's last update put them: the next update continues the drag.
bool continues(const DragState& d, const scene::Document& doc) {
    if (d.written.size() != d.starts.size() || d.written.empty()) return false;
    for (std::size_t i = 0; i < d.starts.size(); ++i) { std::array<float, 10> now{}; if (!read_transform(doc, d.starts[i].id, now) || now != d.written[i]) return false; }
    return true;
}

// Where the handle of the running drag stands: the drawn middle of a turned object wanders, the point it turns about does not.
bool held_centre(Session& s, const scene::Document& doc, float out[3]) {
    const DragState& d = drag_state(s);
    if (d.component || d.doc != static_cast<const void*>(&doc) || !d.frame.valid || !continues(d, doc)) return false;
    out[0] = d.frame.origin[0] + d.moved.x; out[1] = d.frame.origin[1] + d.moved.y; out[2] = d.frame.origin[2] + d.moved.z;
    return true;
}

bool ray_plane(V3 origin, V3 dir, V3 point, V3 normal, V3& hit) {
    const float d = dot(dir, normal);
    if (std::fabs(d) < 1e-6f) return false;
    const float t = dot(point - origin, normal) / d;
    if (t < 0) return false;
    hit = origin + dir * t;
    return true;
}

// The parameter along the axis line (point o, unit a) closest to the ray.
float ray_axis(V3 origin, V3 dir, V3 o, V3 a) {
    const V3 w = o - origin;
    const float b = dot(a, dir), d = dot(a, w), e = dot(dir, w), denom = 1 - b * b;
    if (std::fabs(denom) < 1e-6f) return 0;
    return (b * e - d) / denom;
}

CommandResult apply_edit(Session& s, const std::vector<Start>& starts, const Edit& e, bool merge, Value extra = Value(), std::vector<std::array<bool, 3>>* wrote = nullptr) {
    Array report;
    const scene::Command cmd = build(starts, e, report, wrote);
    const scene::Result r = s.apply(cmd, merge);
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o;
    if (extra.type() == core::json::Type::Object) for (auto& [k, v] : extra.as_object()) o.emplace_back(k, v);
    if (!r.warning.empty()) o.emplace_back("warning", Value(r.warning));
    o.emplace_back("entities", Value(std::move(report)));
    return CommandResult::success(Value(std::move(o)));
}



// The shortest turn from one unit vector to another.
Q turn_between(V3 from, V3 to) {
    const float c = dot(from, to);
    if (c < -0.9999f) return axis_angle(std::fabs(from.x) < 0.9f ? cross(from, V3{1, 0, 0}) : cross(from, V3{0, 0, 1}), kPi);
    const V3 a = cross(from, to);
    return unit(Q{a.x, a.y, a.z, 1 + c});
}

// Draws and waits until the frame's depth asked for is on the CPU.
bool settle_drawn(Session& s, std::string& error) {
    SceneView& view = scene_view(s);
    if (s.client_beside()) return true;  // the window's view stands elsewhere: its depth says nothing of the client's
    for (int i = 0; i < 8 && view.drawn_pending(); ++i) {
        view.redraw();
        if (!view.render_now(error)) return false;
        view.take_drawn();
    }
    return view.render_now(error);
}

// The selection's base on the surface under the pointer, upright or along its normal.
bool surface_edit(Session& s, DragState& d, float x, float y, Edit& e, std::string& error) {
    const Camera cam = effective_scene_camera(s, d.width, d.height);
    float eye[3], dir[3];
    view_ray(cam, d.width, d.height, x, y, eye, dir);
    SurfaceHit hit;
    if (!surface_ray(s, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, kRayReach, d.moving, hit, d.wait)) { error = "no surface under the pointer"; return false; }
    d.pending = hit.pending || scene_view(s).drawn_pending();
    e.translate = onto(d.starts, d.base, Step{hit_at(hit.point.x), hit_at(hit.point.y), hit_at(hit.point.z)} + along(d.base, -1));
    e.pivot = V3{hit.point.x, hit.point.y, hit.point.z};
    if (s.snap.align) { e.rotation = turn_between(V3{0, 1, 0}, V3{hit.normal.x, hit.normal.y, hit.normal.z}); e.rotates = true; }
    return true;
}

// The middle of the underside of what entities drew; their first position when they drew nothing.
V3 base_of(Session& s, const std::vector<Start>& starts, std::span<const std::uint64_t> entities, float lo[3], float hi[3]) {
    if (scene_view(s).drawn_bounds(entities, lo, hi)) return {(lo[0] + hi[0]) / 2, lo[1], (lo[2] + hi[2]) / 2};
    const V3 p = starts.empty() ? V3{} : starts.front().world;
    lo[0] = hi[0] = p.x; lo[1] = hi[1] = p.y; lo[2] = hi[2] = p.z;
    return p;
}

constexpr float kNeighbourSnapPoints = 10.0f;

void ensure_neighbours_2d(Session& s, DragState& d) {
    if (d.neighbours_2d_ready || !s.camera.mode_2d || !s.snap.neighbour) return;
    d.neighbours_2d_ready = true;
    d.neighbours_2d.clear();
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return;
    const Camera cam = effective_scene_camera(s, d.width, d.height);
    const double aspect = static_cast<double>(std::max(1.0f, d.width)) / static_cast<double>(std::max(1.0f, d.height));
    const double half_h = static_cast<double>(cam.ortho_size);
    const double half_w = half_h * aspect;
    const double view_lo[2] = {static_cast<double>(cam.x) - half_w, static_cast<double>(cam.y) - half_h};
    const double view_hi[2] = {static_cast<double>(cam.x) + half_w, static_cast<double>(cam.y) + half_h};
    std::vector<scene::LocalId> excluded;
    excluded.reserve(d.starts.size());
    for (const Start& st : d.starts) excluded.push_back(st.id);
    collect_sprite_neighbours_2d(s, *doc, excluded, view_lo, view_hi, d.neighbours_2d);
}

// Applies 2D plane snapping (neighbour edges/centres/pivots, tile cell, artwork pixel) in double precision.
bool apply_2d_move_snap(Session& s, DragState& d, double raw_dx, double raw_dy, bool snap_x, bool snap_y, bool snap_invert, double& out_dx, double& out_dy, std::vector<SnapGuide2D>& guides) {
    guides.clear();
    if (!s.camera.mode_2d || snap_invert || d.starts.empty() || (!s.snap.pixel && !s.snap.cell && !s.snap.neighbour)) return false;
    out_dx = raw_dx;
    out_dy = raw_dy;

    bool snapped_axis[2] = {false, false};
    const bool want[2] = {snap_x, snap_y};
    double delta[2] = {raw_dx, raw_dy};
    const double base[2] = {d.pivot0_2d[0], d.pivot0_2d[1]};
    const double ref[2] = {d.has_bounds_2d ? d.lo0_2d[0] : base[0], d.has_bounds_2d ? d.lo0_2d[1] : base[1]};

    if (s.snap.neighbour) {
        ensure_neighbours_2d(s, d);
        const Camera cam = effective_scene_camera(s, d.width, d.height);
        const double thresh = static_cast<double>(kNeighbourSnapPoints) * (2.0 * static_cast<double>(cam.ortho_size) / std::max(1.0, static_cast<double>(d.height)));
        struct Feat { double val; const char* name; bool edge; };
        std::vector<Feat> src[2];
        double src_lo[2] = {base[0] + delta[0], base[1] + delta[1]}, src_hi[2] = {base[0] + delta[0], base[1] + delta[1]};
        if (d.has_bounds_2d) {
            for (int ax = 0; ax < 2; ++ax) {
                src_lo[ax] = d.lo0_2d[ax] + delta[ax];
                src_hi[ax] = d.hi0_2d[ax] + delta[ax];
                src[ax].push_back({src_lo[ax], ax == 0 ? "left edge" : "bottom edge", true});
                src[ax].push_back({(src_lo[ax] + src_hi[ax]) * 0.5, "centre", false});
                src[ax].push_back({d.pivot0_2d[ax] + delta[ax], "pivot", false});
                src[ax].push_back({src_hi[ax], ax == 0 ? "right edge" : "top edge", true});
            }
        } else {
            src[0].push_back({base[0] + delta[0], "pivot", false});
            src[1].push_back({base[1] + delta[1], "pivot", false});
        }
        double best_dist[2] = {thresh + 1.0, thresh + 1.0};
        double best_shift[2] = {0.0, 0.0};
        bool best_edge[2] = {false, false};
        SnapGuide2D best_guide[2];
        bool found[2] = {false, false};
        for (const Neighbour2D& nb : d.neighbours_2d) {
            for (int ax = 0; ax < 2; ++ax) {
                if (!want[ax]) continue;
                const Feat dsts[4] = {
                    {nb.lo[ax], ax == 0 ? "left edge" : "bottom edge", true},
                    {(nb.lo[ax] + nb.hi[ax]) * 0.5, "centre", false},
                    {nb.pivot[ax], "pivot", false},
                    {nb.hi[ax], ax == 0 ? "right edge" : "top edge", true},
                };
                const int other = 1 - ax;
                for (const Feat& sf : src[ax]) {
                    for (const Feat& df : dsts) {
                        const double dist = std::fabs(df.val - sf.val);
                        if (dist > thresh) continue;
                        const bool edge_pair = sf.edge && df.edge;
                        if (dist < best_dist[ax] - 1e-9 || (std::fabs(dist - best_dist[ax]) <= 1e-9 && edge_pair && !best_edge[ax])) {
                            best_dist[ax] = dist;
                            best_shift[ax] = df.val - sf.val;
                            best_edge[ax] = edge_pair;
                            found[ax] = true;
                            best_guide[ax].axis = ax;
                            best_guide[ax].at = static_cast<float>(df.val);
                            best_guide[ax].lo = static_cast<float>(std::min(src_lo[other], nb.lo[other]));
                            best_guide[ax].hi = static_cast<float>(std::max(src_hi[other], nb.hi[other]));
                            best_guide[ax].target_name = nb.name;
                            best_guide[ax].target_feature = df.name;
                            best_guide[ax].source_feature = sf.name;
                            best_guide[ax].label = nb.name + ": " + df.name;
                        }
                    }
                }
            }
        }
        for (int ax = 0; ax < 2; ++ax) {
            if (!found[ax]) continue;
            delta[ax] += best_shift[ax];
            snapped_axis[ax] = true;
            guides.push_back(best_guide[ax]);
        }
    }

    if (s.snap.cell) {
        float origin[2] = {0.0f, 0.0f};
        float cell_size = 1.0f;
        (void)active_tile_layer_grid(s, origin, cell_size, false);
        const double cs = std::max(0.001, static_cast<double>(cell_size));
        for (int ax = 0; ax < 2; ++ax) {
            if (!want[ax] || snapped_axis[ax]) continue;
            const double orig = static_cast<double>(origin[ax]);
            const double snapped = orig + std::round((ref[ax] + delta[ax] - orig) / cs) * cs;
            delta[ax] = snapped - ref[ax];
            snapped_axis[ax] = true;
        }
    }

    if (s.snap.pixel) {
        const double ppu = static_cast<double>(scene_2d_camera_info(s).ppu);
        for (int ax = 0; ax < 2; ++ax) {
            if (!want[ax] || snapped_axis[ax]) continue;
            const double snapped = std::round((ref[ax] + delta[ax]) * ppu) / ppu;
            delta[ax] = snapped - ref[ax];
            snapped_axis[ax] = true;
        }
    }

    out_dx = delta[0];
    out_dy = delta[1];
    return true;
}

// Snaps movement strictly along a rotated 2D arrow axis in the XY plane.
bool apply_2d_arrow_snap(Session& s, DragState& d, V3 axis, double raw_t, double& out_t, std::vector<SnapGuide2D>& guides) {
    guides.clear();
    out_t = raw_t;
    const double dir[2] = {static_cast<double>(axis.x), static_cast<double>(axis.y)};
    const double base[2] = {d.pivot0_2d[0], d.pivot0_2d[1]};
    if (s.snap.neighbour) {
        ensure_neighbours_2d(s, d);
        const Camera cam = effective_scene_camera(s, d.width, d.height);
        const double thresh = static_cast<double>(kNeighbourSnapPoints) * (2.0 * static_cast<double>(cam.ortho_size) / std::max(1.0, static_cast<double>(d.height)));
        struct Feat { double val; const char* name; bool edge; };
        std::vector<Feat> src[2];
        double src_lo[2] = {base[0] + dir[0] * raw_t, base[1] + dir[1] * raw_t}, src_hi[2] = {src_lo[0], src_lo[1]};
        if (d.has_bounds_2d) {
            for (int ax = 0; ax < 2; ++ax) {
                src_lo[ax] = d.lo0_2d[ax] + dir[ax] * raw_t;
                src_hi[ax] = d.hi0_2d[ax] + dir[ax] * raw_t;
                src[ax].push_back({src_lo[ax], ax == 0 ? "left edge" : "bottom edge", true});
                src[ax].push_back({(src_lo[ax] + src_hi[ax]) * 0.5, "centre", false});
                src[ax].push_back({d.pivot0_2d[ax] + dir[ax] * raw_t, "pivot", false});
                src[ax].push_back({src_hi[ax], ax == 0 ? "right edge" : "top edge", true});
            }
        } else {
            src[0].push_back({src_lo[0], "pivot", false});
            src[1].push_back({src_lo[1], "pivot", false});
        }
        double best_dist = thresh + 1.0, best_dt = 0.0;
        bool best_edge = false, found = false;
        SnapGuide2D best_guide;
        for (const Neighbour2D& nb : d.neighbours_2d) {
            for (int ax = 0; ax < 2; ++ax) {
                if (std::fabs(dir[ax]) < 1e-4) continue;
                const Feat dsts[4] = {
                    {nb.lo[ax], ax == 0 ? "left edge" : "bottom edge", true},
                    {(nb.lo[ax] + nb.hi[ax]) * 0.5, "centre", false},
                    {nb.pivot[ax], "pivot", false},
                    {nb.hi[ax], ax == 0 ? "right edge" : "top edge", true},
                };
                const int other = 1 - ax;
                for (const Feat& sf : src[ax]) {
                    for (const Feat& df : dsts) {
                        const double dt = (df.val - sf.val) / dir[ax];
                        const double dist = std::fabs(dt);
                        if (dist > thresh) continue;
                        const bool edge_pair = sf.edge && df.edge;
                        if (dist < best_dist - 1e-9 || (std::fabs(dist - best_dist) <= 1e-9 && edge_pair && !best_edge)) {
                            best_dist = dist;
                            best_dt = dt;
                            best_edge = edge_pair;
                            found = true;
                            best_guide.axis = ax;
                            best_guide.at = static_cast<float>(df.val);
                            best_guide.lo = static_cast<float>(std::min(src_lo[other] + dir[other] * dt, nb.lo[other]));
                            best_guide.hi = static_cast<float>(std::max(src_hi[other] + dir[other] * dt, nb.hi[other]));
                            best_guide.target_name = nb.name;
                            best_guide.target_feature = df.name;
                            best_guide.source_feature = sf.name;
                            best_guide.label = nb.name + ": " + df.name;
                        }
                    }
                }
            }
        }
        if (found) {
            out_t = raw_t + best_dt;
            guides.push_back(best_guide);
            return true;
        }
    }
    if (s.snap.cell) {
        float origin[2] = {0.0f, 0.0f};
        float cell_size = 1.0f;
        (void)active_tile_layer_grid(s, origin, cell_size, false);
        const double cs = std::max(0.001, static_cast<double>(cell_size));
        out_t = std::round(raw_t / cs) * cs;
        return true;
    }
    if (s.snap.pixel) {
        const double ppu = static_cast<double>(scene_2d_camera_info(s).ppu);
        out_t = std::round(raw_t * ppu) / ppu;
        return true;
    }
    return false;
}

// The drag from (x0, y0) to (x, y), in viewport points, as an edit of the entities as they were at (x0, y0).
bool drag_edit(Session& s, DragState& d, float x, float y, bool snap, bool snap_invert, bool symmetric, Edit& e, std::string& error) {
    d.guides_2d.clear();
    if (d.handle == GizmoHandle::MoveView && s.snap.surface != symmetric) return surface_edit(s, d, x, y, e, error);
    const GizmoFrame& f = d.frame;
    const V3 o = v3(f.origin);
    V3 a[3];
    for (int i = 0; i < 3; ++i) a[i] = v3(f.axes[i]);
    const Camera cam = effective_scene_camera(s, d.width, d.height);
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    float c0[3], r0[3], c1[3], r1[3];
    view_ray(cam, d.width, d.height, d.x0, d.y0, c0, r0);
    view_ray(cam, d.width, d.height, x, y, c1, r1);
    const bool move_snap = snap && !(s.camera.mode_2d && snap_invert && (s.snap.pixel || s.snap.cell || s.snap.neighbour));
    // from the handle, not the world's origin: 14 km out a float holds a millimetre at best
    const V3 dir0 = v3(r0), dir1 = v3(r1), at_o{}, eye0 = v3(c0) - o, eye1 = v3(c1) - o;
    float ox = 0, oy = 0;
    (void)project(s, d.width, d.height, o, ox, oy);
    const float size_px = kGizmoPoints;
    e.pivot = o;
    e.anchor = o;
    e.own_pivot = !s.pivot_center && d.starts.size() > 1;
    for (int i = 0; i < 3; ++i) e.basis[i] = a[i];
    const auto plane_move = [&](V3 normal, int pa, int pb) {
        V3 h0, h1;
        if (!ray_plane(eye0, dir0, at_o, normal, h0) || !ray_plane(eye1, dir1, at_o, normal, h1)) { error = "the plane is edge-on to the view"; return false; }
        V3 delta = h1 - h0;
        double sdx = 0.0, sdy = 0.0;
        if (apply_2d_move_snap(s, d, static_cast<double>(delta.x), static_cast<double>(delta.y), true, true, snap_invert, sdx, sdy, d.guides_2d)) {
            e.translate = Step{sdx, sdy, 0.0};
            return true;
        }
        if (pa >= 0 && !move_snap) delta = a[pa] * dot(delta, a[pa]) + a[pb] * dot(delta, a[pb]);
        e.translate = delta;
        if (move_snap) {
            Step snapped;
            for (int i = 0; i < 3; ++i) if (pa < 0 || i == pa || i == pb) snapped = snapped + along(a[i], snap_move(s, dot(o, a[i]), dot(delta, a[i])));
            e.translate = on_grid(s) ? onto(d.starts, o, snapped) : snapped;
        }
        return true;
    };
    const auto turn = [&](V3 axis, float angle) {
        if (snap) angle = snap_to(angle * 180 / kPi, s.snap.rotate) * kPi / 180;
        e.rotation = axis_angle(axis, angle);
        e.rotates = true;
        e.own_pivot = !s.pivot_center && d.starts.size() > 1;
        return true;
    };
    const auto screen_angle = [&]() { const float ax = d.x0 - ox, ay = d.y0 - oy, bx = x - ox, by = y - oy; return std::atan2(ax * by - ay * bx, ax * bx + ay * by); };
    switch (d.handle) {
        case GizmoHandle::MoveX: case GizmoHandle::MoveY: case GizmoHandle::MoveZ: {
            const int k = static_cast<int>(d.handle) - static_cast<int>(GizmoHandle::MoveX);
            float t = ray_axis(eye1, dir1, at_o, a[k]) - ray_axis(eye0, dir0, at_o, a[k]);
            if (s.camera.mode_2d && k < 2 && !snap_invert && !d.starts.empty() && (s.snap.pixel || s.snap.cell || s.snap.neighbour)) {
                const bool on_x = std::fabs(a[k].y) < 1e-4f && std::fabs(a[k].z) < 1e-4f && std::fabs(a[k].x) > 0.9999f;
                const bool on_y = std::fabs(a[k].x) < 1e-4f && std::fabs(a[k].z) < 1e-4f && std::fabs(a[k].y) > 0.9999f;
                if (on_x || on_y) {
                    double sdx = 0.0, sdy = 0.0;
                    const double rdx = on_x ? static_cast<double>(a[k].x) * static_cast<double>(t) : 0.0;
                    const double rdy = on_y ? static_cast<double>(a[k].y) * static_cast<double>(t) : 0.0;
                    if (apply_2d_move_snap(s, d, rdx, rdy, on_x, on_y, snap_invert, sdx, sdy, d.guides_2d)) {
                        e.translate = Step{on_x ? sdx : 0.0, on_y ? sdy : 0.0, 0.0};
                        return true;
                    }
                } else if (std::fabs(a[k].z) < 1e-4f) {
                    double snapped_t = static_cast<double>(t);
                    if (apply_2d_arrow_snap(s, d, a[k], static_cast<double>(t), snapped_t, d.guides_2d)) {
                        e.translate = along(a[k], snapped_t);
                        return true;
                    }
                }
            }
            e.translate = a[k] * t;
            if (move_snap) { e.translate = along(a[k], snap_move(s, dot(o, a[k]), t)); if (on_grid(s)) e.translate = onto(d.starts, o, e.translate); }
            return true;
        }
        case GizmoHandle::MoveYZ: return plane_move(a[0], 1, 2);
        case GizmoHandle::MoveXZ: return plane_move(a[1], 0, 2);
        case GizmoHandle::MoveXY: return plane_move(a[2], 0, 1);
        case GizmoHandle::MoveView: return plane_move(v3(fw), -1, -1);
        case GizmoHandle::RotateX: case GizmoHandle::RotateY: case GizmoHandle::RotateZ: {
            const int k = static_cast<int>(d.handle) - static_cast<int>(GizmoHandle::RotateX);
            // along the ring's tangent at the grabbed point: a gizmo radius of pointer travel is a radian
            const V3 tangent = normalized(cross(a[k], d.grab - o));
            float gx = 0, gy = 0, tx = 0, ty = 0;
            if (!project(s, d.width, d.height, d.grab, gx, gy) || !project(s, d.width, d.height, d.grab + tangent * (f.size * 0.1f), tx, ty)) { error = "the ring is behind the camera"; return false; }
            const float sx = tx - gx, sy = ty - gy, sl = std::sqrt(sx * sx + sy * sy);
            if (sl < 1e-4f) { error = "the ring is edge-on at the grabbed point"; return false; }
            return turn(a[k], ((x - d.x0) * sx + (y - d.y0) * sy) / sl / size_px);
        }
        case GizmoHandle::RotateView: return turn(v3(fw) * -1, -screen_angle());
        case GizmoHandle::RotateFree: {
            const float ax = (x - d.x0) * 0.01f, ay = (y - d.y0) * 0.01f;
            const V3 vertical = s.space_local ? a[1] : V3{0, 1, 0};
            Q r = axis_angle(vertical, ax);
            if (std::fabs(ay) > 0) r = mul(axis_angle(v3(rt), ay), r);
            if (snap) { (void)turn(vertical, ax); return true; }
            e.rotation = r;
            e.rotates = true;
            return true;
        }
        case GizmoHandle::ScaleX: case GizmoHandle::ScaleY: case GizmoHandle::ScaleZ: {
            const int k = static_cast<int>(d.handle) - static_cast<int>(GizmoHandle::ScaleX);
            float ex = 0, ey = 0;
            if (!project(s, d.width, d.height, o + a[k] * f.size, ex, ey)) { error = "the axis is behind the camera"; return false; }
            const float sx = ex - ox, sy = ey - oy, l2 = sx * sx + sy * sy;
            if (l2 < 1) { error = "the axis points at the camera"; return false; }
            float factor = 1 + ((x - d.x0) * sx + (y - d.y0) * sy) / l2;
            if (snap) factor = 1 + snap_to(factor - 1, s.snap.scale);
            e.factors[k] = std::max(0.01f, factor);
            e.scales = true;
            return true;
        }
        case GizmoHandle::ScaleUniform: {
            float factor = std::exp(((x - d.x0) - (y - d.y0)) * 0.01f);
            if (snap) factor = std::max(s.snap.scale, 1 + snap_to(factor - 1, s.snap.scale));
            e.factors[0] = e.factors[1] = e.factors[2] = factor;
            e.scales = true;
            return true;
        }
        case GizmoHandle::RectMove: case GizmoHandle::RectLeft: case GizmoHandle::RectRight: case GizmoHandle::RectBottom: case GizmoHandle::RectTop:
        case GizmoHandle::RectBottomLeft: case GizmoHandle::RectBottomRight: case GizmoHandle::RectTopLeft: case GizmoHandle::RectTopRight: {
            const V3 n = a[f.n], u = a[f.u], v = a[f.v], c = v3(f.centre);
            V3 h0, h1;
            if (!ray_plane(eye0, dir0, c - o, n, h0) || !ray_plane(eye1, dir1, c - o, n, h1)) { error = "the rect's plane is edge-on to the view"; return false; }
            float du = dot(h1 - h0, u), dv = dot(h1 - h0, v);
            if (d.handle == GizmoHandle::RectMove) {
                const V3 world_delta = u * du + v * dv;
                double sdx = 0.0, sdy = 0.0;
                if (apply_2d_move_snap(s, d, static_cast<double>(world_delta.x), static_cast<double>(world_delta.y), true, true, snap_invert, sdx, sdy, d.guides_2d)) {
                    e.translate = Step{sdx, sdy, 0.0};
                    return true;
                }
                if (move_snap) { du = snap_to(du, s.snap.move); dv = snap_to(dv, s.snap.move); }
                e.translate = u * du + v * dv;
                return true;
            }
            const GizmoHandle h = d.handle;
            const bool left = h == GizmoHandle::RectLeft || h == GizmoHandle::RectBottomLeft || h == GizmoHandle::RectTopLeft;
            const bool right = h == GizmoHandle::RectRight || h == GizmoHandle::RectBottomRight || h == GizmoHandle::RectTopRight;
            const bool bottom = h == GizmoHandle::RectBottom || h == GizmoHandle::RectBottomLeft || h == GizmoHandle::RectBottomRight;
            const bool top = h == GizmoHandle::RectTop || h == GizmoHandle::RectTopLeft || h == GizmoHandle::RectTopRight;
            const float u0 = f.rect[0], v0 = f.rect[1], u1 = f.rect[2], v1 = f.rect[3];
            if (s.camera.mode_2d && !snap_invert && (s.snap.neighbour || s.snap.cell || s.snap.pixel)) {
                const auto axis_info = [](V3 dir, int& out_ax, double& out_sgn) {
                    if (std::fabs(dir.y) < 1e-4f && std::fabs(dir.z) < 1e-4f && std::fabs(dir.x) > 0.9999f) { out_ax = 0; out_sgn = dir.x > 0.0f ? 1.0 : -1.0; return; }
                    if (std::fabs(dir.x) < 1e-4f && std::fabs(dir.z) < 1e-4f && std::fabs(dir.y) > 0.9999f) { out_ax = 1; out_sgn = dir.y > 0.0f ? 1.0 : -1.0; return; }
                    out_ax = -1; out_sgn = 1.0;
                };
                int u_ax = -1, v_ax = -1;
                double u_sgn = 1.0, v_sgn = 1.0;
                axis_info(u, u_ax, u_sgn);
                axis_info(v, v_ax, v_sgn);
                double rect_wlo[2] = {1e30, 1e30}, rect_whi[2] = {-1e30, -1e30};
                const float us[4] = {u0, u1, u1, u0}, vs[4] = {v0, v0, v1, v1};
                for (int i = 0; i < 4; ++i) {
                    const V3 pt = rect_corner(f, us[i], vs[i]);
                    rect_wlo[0] = std::min(rect_wlo[0], static_cast<double>(pt.x)); rect_whi[0] = std::max(rect_whi[0], static_cast<double>(pt.x));
                    rect_wlo[1] = std::min(rect_wlo[1], static_cast<double>(pt.y)); rect_whi[1] = std::max(rect_whi[1], static_cast<double>(pt.y));
                }
                const double thresh = static_cast<double>(kNeighbourSnapPoints) * (2.0 * static_cast<double>(cam.ortho_size) / std::max(1.0, static_cast<double>(d.height)));
                const auto snap_edge = [&](int ax, double edge_world, double delta_world, double other_lo, double other_hi, const char* src_feat) -> double {
                    const double cand = edge_world + delta_world;
                    if (s.snap.neighbour) {
                        ensure_neighbours_2d(s, d);
                        struct Feat { double val; const char* name; bool edge; };
                        double best_dist = thresh + 1.0, best_val = cand;
                        bool best_edge = false, found = false;
                        SnapGuide2D best_guide;
                        const int other = 1 - ax;
                        for (const Neighbour2D& nb : d.neighbours_2d) {
                            const Feat dsts[4] = {
                                {nb.lo[ax], ax == 0 ? "left edge" : "bottom edge", true},
                                {(nb.lo[ax] + nb.hi[ax]) * 0.5, "centre", false},
                                {nb.pivot[ax], "pivot", false},
                                {nb.hi[ax], ax == 0 ? "right edge" : "top edge", true},
                            };
                            for (const Feat& df : dsts) {
                                const double dist = std::fabs(df.val - cand);
                                if (dist > thresh) continue;
                                if (dist < best_dist - 1e-9 || (std::fabs(dist - best_dist) <= 1e-9 && df.edge && !best_edge)) {
                                    best_dist = dist;
                                    best_val = df.val;
                                    best_edge = df.edge;
                                    found = true;
                                    best_guide.axis = ax;
                                    best_guide.at = static_cast<float>(df.val);
                                    best_guide.lo = static_cast<float>(std::min(other_lo, nb.lo[other]));
                                    best_guide.hi = static_cast<float>(std::max(other_hi, nb.hi[other]));
                                    best_guide.target_name = nb.name;
                                    best_guide.target_feature = df.name;
                                    best_guide.source_feature = src_feat;
                                    best_guide.label = nb.name + ": " + df.name;
                                }
                            }
                        }
                        if (found) {
                            d.guides_2d.push_back(best_guide);
                            return best_val - edge_world;
                        }
                    }
                    if (s.snap.cell) {
                        float origin[2] = {0.0f, 0.0f};
                        float cs = 1.0f;
                        (void)active_tile_layer_grid(s, origin, cs, false);
                        const double step = std::max(0.001, static_cast<double>(cs));
                        const double orig = static_cast<double>(origin[ax]);
                        const double snapped = orig + std::round((cand - orig) / step) * step;
                        return snapped - edge_world;
                    }
                    if (s.snap.pixel) {
                        const double ppu = static_cast<double>(scene_2d_camera_info(s).ppu);
                        const double snapped = std::round(cand * ppu) / ppu;
                        return snapped - edge_world;
                    }
                    return delta_world;
                };
                if (u_ax >= 0 && (left || right)) {
                    const float u_edge = left ? u0 : u1;
                    const double edge_w = static_cast<double>(u_ax == 0 ? c.x : c.y) + u_sgn * static_cast<double>(u_edge);
                    const bool is_low = (left && u_sgn > 0.0) || (right && u_sgn < 0.0);
                    const char* feat = u_ax == 0 ? (is_low ? "left edge" : "right edge") : (is_low ? "bottom edge" : "top edge");
                    du = static_cast<float>(snap_edge(u_ax, edge_w, u_sgn * static_cast<double>(du), rect_wlo[1 - u_ax], rect_whi[1 - u_ax], feat) * u_sgn);
                }
                if (v_ax >= 0 && (bottom || top)) {
                    const float v_edge = bottom ? v0 : v1;
                    const double edge_w = static_cast<double>(v_ax == 0 ? c.x : c.y) + v_sgn * static_cast<double>(v_edge);
                    const bool is_low = (bottom && v_sgn > 0.0) || (top && v_sgn < 0.0);
                    const char* feat = v_ax == 0 ? (is_low ? "left edge" : "right edge") : (is_low ? "bottom edge" : "top edge");
                    dv = static_cast<float>(snap_edge(v_ax, edge_w, v_sgn * static_cast<double>(dv), rect_wlo[1 - v_ax], rect_whi[1 - v_ax], feat) * v_sgn);
                }
            } else if (move_snap) {
                du = snap_to(du, s.snap.move);
                dv = snap_to(dv, s.snap.move);
            }
            float fu = 1, fv = 1, au = 0, av = 0;
            const auto side = [&](bool low, bool high, float lo, float hi, float delta, float& factor, float& anchor) {
                if (!low && !high) return;
                const float mid = (lo + hi) / 2, span = hi - lo;
                if (span < 1e-6f) return;
                if (symmetric) { anchor = mid; factor = ((high ? hi + delta : mid - (lo + delta) + mid) - mid) / (hi - mid); return; }
                anchor = high ? lo : hi;
                factor = high ? (hi + delta - lo) / span : (hi - (lo + delta)) / span;
            };
            side(left, right, u0, u1, du, fu, au);
            side(bottom, top, v0, v1, dv, fv, av);
            e.basis[0] = u; e.basis[1] = v; e.basis[2] = n;
            e.factors[0] = std::max(0.01f, fu); e.factors[1] = std::max(0.01f, fv); e.factors[2] = 1;
            e.anchor = c + u * au + v * av;
            e.scales = true;
            e.own_pivot = false;
            return true;
        }
        case GizmoHandle::RectRotate: {
            float cx = 0, cy = 0;
            if (!project(s, d.width, d.height, v3(f.centre), cx, cy)) { error = "the rect is behind the camera"; return false; }
            const float ax = d.x0 - cx, ay = d.y0 - cy, bx = x - cx, by = y - cy;
            const float angle = std::atan2(ax * by - ay * bx, ax * bx + ay * by);
            const V3 n = a[f.n];
            const bool r = turn(n, angle * (dot(n, v3(fw)) > 0 ? 1.0f : -1.0f));
            e.pivot = s.pivot_center ? v3(f.centre) : o;
            return r;
        }
        case GizmoHandle::Vertex: {
            VertexHit to;
            d.on_vertex = nearest_vertex(s, {c1[0], c1[1], c1[2]}, {r1[0], r1[1], r1[2]}, vertex_spread(cam, d.height), d.moving, false, to, d.wait, cam.orthographic);
            d.pending = to.pending;
            if (d.on_vertex) { e.translate = onto(d.starts, d.grab, difference(V3{to.point.x, to.point.y, to.point.z}, d.grab)); return true; }
            V3 h0, h1;
            if (!ray_plane(eye0, dir0, d.grab - o, v3(fw), h0) || !ray_plane(eye1, dir1, d.grab - o, v3(fw), h1)) { error = "the vertex is behind the camera"; return false; }
            e.translate = h1 - h0;
            return true;
        }
        case GizmoHandle::ZoneFaceXNeg: case GizmoHandle::ZoneFaceXPos: case GizmoHandle::ZoneFaceYNeg: case GizmoHandle::ZoneFaceYPos:
        case GizmoHandle::ZoneFaceZNeg: case GizmoHandle::ZoneFaceZPos: case GizmoHandle::ZoneRadius: case GizmoHandle::AuditionListener:
        case GizmoHandle::PortalEdgeLeft: case GizmoHandle::PortalEdgeRight: case GizmoHandle::PortalEdgeTop: case GizmoHandle::PortalEdgeBottom:
        case GizmoHandle::Light2DRange: case GizmoHandle::Light2DDirection: case GizmoHandle::Light2DConePos: case GizmoHandle::Light2DConeNeg:
        case GizmoHandle::Occluder2DA: case GizmoHandle::Occluder2DB:
        case GizmoHandle::Camera2DFrameLeft: case GizmoHandle::Camera2DFrameRight: case GizmoHandle::Camera2DFrameBottom: case GizmoHandle::Camera2DFrameTop:
        case GizmoHandle::Camera2DOffset:
        case GizmoHandle::Camera2DMarginLeft: case GizmoHandle::Camera2DMarginRight: case GizmoHandle::Camera2DMarginBottom: case GizmoHandle::Camera2DMarginTop:
            error = "a component handle edits its component, not the Transform";
            return false;
        case GizmoHandle::None: break;
    }
    error = "no handle";
    return false;
}

}  // namespace

bool gizmo_move(Session& s, const GizmoFrame& f, GizmoHandle handle, float width, float height, float x0, float y0, float x, float y, bool snap, float out[3], std::string& error) {
    const bool moving = handle == GizmoHandle::MoveX || handle == GizmoHandle::MoveY || handle == GizmoHandle::MoveZ || handle == GizmoHandle::MoveXY || handle == GizmoHandle::MoveYZ || handle == GizmoHandle::MoveXZ || handle == GizmoHandle::MoveView;
    if (!f.valid || !moving) { error = "not a move handle"; return false; }
    DragState d;
    d.handle = handle; d.frame = f; d.x0 = x0; d.y0 = y0; d.width = width; d.height = height;
    const bool surface = s.snap.surface;
    s.snap.surface = false;  // the centre moves in the view plane here; a caller sets points onto a surface itself
    Edit e;
    const bool ok = drag_edit(s, d, x, y, snap, !snap, false, e, error);
    s.snap.surface = surface;
    if (!ok) return false;
    const V3 step = narrow(e.translate);
    out[0] = step.x; out[1] = step.y; out[2] = step.z;
    return true;
}

bool gizmo_turn(Session& s, const GizmoFrame& f, GizmoHandle handle, float width, float height, float x0, float y0, float x, float y, bool snap, float& degrees, std::string& error) {
    if (!f.valid || (handle != GizmoHandle::RotateX && handle != GizmoHandle::RotateY && handle != GizmoHandle::RotateZ)) { error = "not a rotate handle"; return false; }
    DragState d;
    d.handle = handle; d.frame = f; d.x0 = x0; d.y0 = y0; d.width = width; d.height = height;
    d.grab = grabbed_ring(s, f, handle, width, height, x0, y0);
    Edit e;
    if (!drag_edit(s, d, x, y, snap, !snap, false, e, error)) return false;
    const V3 axis = v3(f.axes[static_cast<int>(handle) - static_cast<int>(GizmoHandle::RotateX)]);
    degrees = 2 * std::atan2(dot(V3{e.rotation.x, e.rotation.y, e.rotation.z}, axis), e.rotation.w) * 180 / kPi;
    return true;
}

namespace {
constexpr float kMinZoneExtent = 0.01f;  // metres

const Value* component_field(const scene::Document& doc, scene::LocalId id, const std::string& type, const std::string& field) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return nullptr;
    const auto it = e->components.find(type);
    return it != e->components.end() ? it->second.find(field) : nullptr;
}
bool portal_handle(GizmoHandle h) noexcept { return h >= GizmoHandle::PortalEdgeLeft && h <= GizmoHandle::PortalEdgeBottom; }

// The zone still holds what this drag's last update wrote: the next update continues the drag.
bool component_continues(const DragState& d, const scene::Document& doc) {
    if (d.handle == GizmoHandle::AuditionListener) return true;
    const Value* now = component_field(doc, d.target, d.type, d.field);
    return now != nullptr && d.wrote.type() != core::json::Type::Null && core::json::write_line(*now) == core::json::write_line(d.wrote);
}

CommandResult component_update(Session& s, DragState& d, float x, float y, bool merge, bool snap_invert) {
    const Camera cam = effective_scene_camera(s, d.width, d.height);
    float eye[3], dir[3];
    view_ray(cam, d.width, d.height, x, y, eye, dir);
    Object o;
    o.emplace_back("handle", Value(handle_name(d.handle)));
    if (d.handle == GizmoHandle::AuditionListener) {
        V3 hit;
        if (!ray_plane(v3(eye), v3(dir), d.listener0, d.normal, hit)) return CommandResult::fail("the pointer's ray misses the listener's plane");
        const V3 p = d.listener0 + (hit - d.plane0);
        const CommandResult r = s.run("audio.audition", Value(Object{{"action", Value("listener")}, {"position", array_of({p.x, p.y, p.z})}}));
        if (!r.ok) return r;
        o.emplace_back("listener", array_of({p.x, p.y, p.z}));
        return CommandResult::success(Value(std::move(o)));
    }
    Value value;
    if (component_2d_handle(d.handle)) {
        const Scene2DHandle& h2 = d.handle_2d;
        V3 hit;
        if (!ray_plane(v3(eye), v3(dir), V3{0.0f, 0.0f, h2.at[2]}, V3{0.0f, 0.0f, 1.0f}, hit))
            return CommandResult::fail("the pointer's ray is parallel to the XY plane");
        const auto inv_xy = [&](double wx, double wy, double& lx, double& ly) {
            const double m0 = h2.world_xy[0], m1 = h2.world_xy[1], m2 = h2.world_xy[2], m3 = h2.world_xy[3];
            const double det = m0 * m3 - m2 * m1;
            if (std::fabs(det) > 1e-12) {
                lx = (m3 * wx - m2 * wy) / det;
                ly = (-m1 * wx + m0 * wy) / det;
            } else {
                lx = wx;
                ly = wy;
            }
        };
        if (d.handle == GizmoHandle::Light2DRange) {
            const double dx = static_cast<double>(hit.x) - static_cast<double>(h2.origin[0]);
            const double dy = static_cast<double>(hit.y) - static_cast<double>(h2.origin[1]);
            const double r = h2.kind == 2 ? (dx * static_cast<double>(h2.axis[0]) + dy * static_cast<double>(h2.axis[1])) : std::hypot(dx, dy);
            value = Value(tidy(std::clamp(r, 0.001, 10000.0)));
        } else if (d.handle == GizmoHandle::Light2DDirection) {
            const double wx = static_cast<double>(hit.x) - static_cast<double>(h2.origin[0]);
            const double wy = static_cast<double>(hit.y) - static_cast<double>(h2.origin[1]);
            double lx = h2.values[2], ly = h2.values[3];
            inv_xy(wx, wy, lx, ly);
            const double len = std::hypot(lx, ly);
            if (len > 1e-6) { lx /= len; ly /= len; }
            else { lx = h2.values[2]; ly = h2.values[3]; }
            const double out_dir[2] = {tidy(lx), tidy(ly)};
            value = array_of_d(out_dir, 2);
        } else if (d.handle == GizmoHandle::Light2DConePos || d.handle == GizmoHandle::Light2DConeNeg) {
            const double wx = static_cast<double>(hit.x) - static_cast<double>(h2.origin[0]);
            const double wy = static_cast<double>(hit.y) - static_cast<double>(h2.origin[1]);
            const double len = std::hypot(wx, wy);
            double cone = h2.values[1];
            if (len > 1e-6) {
                const double cs = std::clamp((wx / len) * static_cast<double>(h2.axis[0]) + (wy / len) * static_cast<double>(h2.axis[1]), -1.0, 1.0);
                cone = std::clamp(2.0 * std::acos(cs) * 180.0 / 3.14159265358979323846, 1.0, 179.0);
            }
            value = Value(tidy(cone));
        } else if (d.handle == GizmoHandle::Occluder2DA || d.handle == GizmoHandle::Occluder2DB) {
            double wx = static_cast<double>(hit.x), wy = static_cast<double>(hit.y);
            if (s.camera.mode_2d && !snap_invert && (s.snap.pixel || s.snap.cell)) snap_point_2d(s, wx, wy);
            double lx = 0.0, ly = 0.0;
            inv_xy(wx - h2.world_xy[4], wy - h2.world_xy[5], lx, ly);
            const double pt[2] = {tidy(lx), tidy(ly)};
            value = array_of_d(pt, 2);
        } else if (d.handle == GizmoHandle::Camera2DFrameLeft || d.handle == GizmoHandle::Camera2DFrameRight) {
            const double sgn = d.handle == GizmoHandle::Camera2DFrameRight ? 1.0 : -1.0;
            const double ppu = std::max(0.01, h2.values[2]);
            const double new_hw = std::max(0.5 / ppu, h2.extra[0] + (static_cast<double>(hit.x) - static_cast<double>(d.plane_hit0.x)) * sgn);
            const auto rw = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::round(2.0 * new_hw * ppu)), 1, 16384);
            value = Value(rw);
        } else if (d.handle == GizmoHandle::Camera2DFrameBottom || d.handle == GizmoHandle::Camera2DFrameTop) {
            const double sgn = d.handle == GizmoHandle::Camera2DFrameTop ? 1.0 : -1.0;
            const double ppu = std::max(0.01, h2.values[2]);
            const double new_hh = std::max(0.5 / ppu, h2.extra[1] + (static_cast<double>(hit.y) - static_cast<double>(d.plane_hit0.y)) * sgn);
            const auto rh = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::round(2.0 * new_hh * ppu)), 1, 16384);
            value = Value(rh);
        } else if (d.handle == GizmoHandle::Camera2DOffset) {
            const double off[2] = {
                tidy(h2.values[0] + (static_cast<double>(hit.x) - static_cast<double>(d.plane_hit0.x))),
                tidy(h2.values[1] + (static_cast<double>(hit.y) - static_cast<double>(d.plane_hit0.y))),
            };
            value = array_of_d(off, 2);
        } else {
            double m[4] = {h2.values[0], h2.values[1], h2.values[2], h2.values[3]};
            if (d.handle == GizmoHandle::Camera2DMarginLeft) m[0] = tidy(std::max(0.0, h2.values[0] + (static_cast<double>(d.plane_hit0.x) - static_cast<double>(hit.x))));
            else if (d.handle == GizmoHandle::Camera2DMarginRight) m[1] = tidy(std::max(0.0, h2.values[1] + (static_cast<double>(hit.x) - static_cast<double>(d.plane_hit0.x))));
            else if (d.handle == GizmoHandle::Camera2DMarginBottom) m[2] = tidy(std::max(0.0, h2.values[2] + (static_cast<double>(d.plane_hit0.y) - static_cast<double>(hit.y))));
            else if (d.handle == GizmoHandle::Camera2DMarginTop) m[3] = tidy(std::max(0.0, h2.values[3] + (static_cast<double>(hit.y) - static_cast<double>(d.plane_hit0.y))));
            value = array_of_d(m, 4);
        }
    } else {
        const float delta = (ray_axis(v3(eye), v3(dir), d.at, d.axis) - d.t0) / d.scale;
        if (d.handle == GizmoHandle::ZoneRadius) {
            value = Value(static_cast<double>(std::max(kMinZoneExtent, d.radius0 + delta)));
        } else if (portal_handle(d.handle)) {
            const int a = (static_cast<int>(d.handle) - static_cast<int>(GizmoHandle::PortalEdgeLeft)) / 2;
            float size[2] = {d.size0[0], d.size0[1]};
            size[a] = std::max(kMinZoneExtent, d.size0[a] + 2 * delta);
            value = array_of({size[0], size[1]});
        } else {
            const int a = (static_cast<int>(d.handle) - static_cast<int>(GizmoHandle::ZoneFaceXNeg)) / 2;
            float size[3] = {d.size0[0], d.size0[1], d.size0[2]};
            size[a] = std::max(kMinZoneExtent, d.size0[a] + 2 * delta);
            value = array_of({size[0], size[1], size[2]});
        }
    }
    const CommandResult r = s.run("property.set", Value(Object{{"id", Value(d.target.str())}, {"type", Value(d.type)}, {"field", Value(d.field)}, {"value", value}, {"merge", Value(merge)}}));
    if (!r.ok) return r;
    const scene::Document* doc = edited(s);
    const Value* now = doc != nullptr ? component_field(*doc, d.target, d.type, d.field) : nullptr;
    d.wrote = now != nullptr ? *now : Value();
    o.emplace_back("entities", Value(Array{Value(Object{{"id", Value(d.target.str())}, {d.field, d.wrote}})}));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult start_component_drag(Session& s, DragState& d, const scene::Document* doc, GizmoHandle handle, float x, float y, bool snap_invert) {
    d.component = true;
    d.handle = handle;
    d.doc = doc;
    d.wrote = Value();
    d.starts.clear();
    const Camera cam = effective_scene_camera(s, d.width, d.height);
    float eye[3], dir[3];
    view_ray(cam, d.width, d.height, d.x0, d.y0, eye, dir);
    if (component_2d_handle(handle)) {
        Scene2DHandle found;
        for (const Scene2DHandle& h2 : scene_2d_component_handles(s, d.width, d.height)) if (h2.handle == handle) { found = h2; break; }
        if (found.handle == GizmoHandle::None) {
            d.component = false;
            return CommandResult::fail("no " + std::string(handle_name(handle)) + " handle stands: select one unlocked entity with that 2D component and keep its overlay on");
        }
        if (!ray_plane(v3(eye), v3(dir), V3{0.0f, 0.0f, found.at[2]}, V3{0.0f, 0.0f, 1.0f}, d.plane_hit0)) {
            d.component = false;
            return CommandResult::fail("the pointer's ray is parallel to the XY plane");
        }
        d.handle_2d = found;
        d.target = found.target;
        if (handle >= GizmoHandle::Light2DRange && handle <= GizmoHandle::Light2DConeNeg) {
            d.type = "Light2D";
            d.field = handle == GizmoHandle::Light2DRange ? "range" : (handle == GizmoHandle::Light2DDirection ? "direction" : "cone");
        } else if (handle == GizmoHandle::Occluder2DA || handle == GizmoHandle::Occluder2DB) {
            d.type = "Occluder2D";
            d.field = handle == GizmoHandle::Occluder2DA ? "a" : "b";
        } else {
            d.type = "Camera2D";
            if (handle == GizmoHandle::Camera2DFrameLeft || handle == GizmoHandle::Camera2DFrameRight) d.field = "reference_width";
            else if (handle == GizmoHandle::Camera2DFrameBottom || handle == GizmoHandle::Camera2DFrameTop) d.field = "reference_height";
            else if (handle == GizmoHandle::Camera2DOffset) d.field = "offset";
            else d.field = "margins";
        }
        return component_update(s, d, x, y, false, snap_invert);
    }
    ComponentHandle at;
    for (const ComponentHandle& h : component_handles(s, d.width, d.height)) if (h.handle == handle) at = h;
    if (at.handle == GizmoHandle::None) { d.component = false; return CommandResult::fail("no " + std::string(handle_name(handle)) + " handle stands: select one entity with an AudioZone or an AudioPortal, or start the audition"); }
    if (handle == GizmoHandle::AuditionListener) {
        float rt[3], up[3], fw[3];
        camera_axes(cam, rt, up, fw);
        d.listener0 = at.at;
        d.normal = v3(fw);
        if (!ray_plane(v3(eye), v3(dir), d.listener0, d.normal, d.plane0)) { d.component = false; return CommandResult::fail("the pointer's ray misses the listener's plane"); }
        return component_update(s, d, x, y, false, snap_invert);
    }
    if (portal_handle(handle)) {
        PortalShape p;
        if (!selected_portal(s, p)) { d.component = false; return CommandResult::fail("select one entity with an AudioPortal"); }
        d.target = p.id;
        d.type = "AudioPortal";
        d.field = "size";
        d.axis = at.axis;
        d.at = at.at;
        d.scale = at.scale > 1e-8f ? at.scale : 1;
        d.t0 = ray_axis(v3(eye), v3(dir), d.at, d.axis);
        d.size0[0] = p.size[0];
        d.size0[1] = p.size[1];
        d.size0[2] = 0;
        return component_update(s, d, x, y, false, snap_invert);
    }
    ZoneShape z;
    if (!selected_zone(s, z)) { d.component = false; return CommandResult::fail("select one entity with an AudioZone"); }
    d.target = z.id;
    d.type = "AudioZone";
    d.field = handle == GizmoHandle::ZoneRadius ? "radius" : "size";
    d.axis = at.axis;
    d.at = at.at;
    d.scale = at.scale > 1e-8f ? at.scale : 1;
    d.t0 = ray_axis(v3(eye), v3(dir), d.at, d.axis);
    for (int i = 0; i < 3; ++i) d.size0[i] = z.size[i];
    d.radius0 = z.radius;
    return component_update(s, d, x, y, false, snap_invert);
}

CommandResult drag_field(Session& s, DragState& d, const FieldHandle& bound, float w, float h,
                         float x0, float y0, float x, float y, bool invert) {
    const auto& p = bound.control;
    const bool point = p.kind == GizmoKind::Point;
    const bool merge = d.bound && d.bound->name == bound.name && d.opened == s.active()->opened && d.revision == s.active()->revision &&
        d.x0 == x0 && d.y0 == y0 && d.width == w && d.height == h;
    if (!merge) {
        d = DragState{};
        d.x0 = x0; d.y0 = y0; d.width = w; d.height = h;
        d.bound = bound;
        d.opened = s.active()->opened;
        d.handle = point ? GizmoHandle::MoveView : GizmoHandle::MoveX;
        const auto origin = bound.world.transform_point(p.a);
        d.frame.origin[0] = origin.x; d.frame.origin[1] = origin.y; d.frame.origin[2] = origin.z;
        d.frame.valid = true;
        auto& start = d.starts.emplace_back();
        start.id = bound.id;
        start.world = v3(d.frame.origin);
        for (int i = 0; i < 3; ++i) start.world_d[i] = static_cast<double>(d.frame.origin[i]);
        d.pivot0_2d[0] = start.world_d[0];
        d.pivot0_2d[1] = start.world_d[1];
        if (!point) {
            const auto v = bound.world.transform({p.c.x, p.c.y, p.c.z, 0});
            const V3 axis = normalized(V3{v.x, v.y, v.z});
            float eye[3], dir[3];
            view_ray(effective_scene_camera(s, w, h), w, h, x0, y0, eye, dir);
            if (length(cross(axis, v3(dir))) < 0.001f) {
                d.bound.reset();
                return CommandResult::fail("Turn the view to see the handle axis and check the object's scale.");
            }
            d.frame.axes[0][0] = axis.x; d.frame.axes[0][1] = axis.y; d.frame.axes[0][2] = axis.z;
        }
    }
    Edit move;
    std::string error;
    if (!drag_edit(s, d, x, y, s.snap.enabled != invert, invert, s.snap.surface, move, error)) return CommandResult::fail(error);
    if (s.camera.mode_2d) set_scene_2d_snap_guides(s, d.guides_2d);
    const auto& initial = d.bound->control;
    const auto world_delta = narrow(move.translate);
    const auto delta = d.bound->world.inverse().transform({world_delta.x, world_delta.y, world_delta.z, 0});
    const auto b = initial.b;
    Value value;
    if (point) {
        value = array_of({b.x + delta.x, b.y + delta.y, b.z + delta.z});
    } else {
        const auto axis = initial.c;
        const float amount = delta.x * axis.x + delta.y * axis.y + delta.z * axis.z;
        if (p.kind == GizmoKind::Box) {
            float half[] = {b.x, b.y, b.z};
            const int i = axis.x != 0 ? 0 : axis.y != 0 ? 1 : 2;
            half[i] = std::max(0.0f, half[i] + amount);
            value = array_of({half[0], half[1], half[2]});
        } else value = Value(static_cast<double>(p.kind == GizmoKind::Radius ? std::max(0.0f, b.x + amount) : b.x + amount));
    }
    const DeferWorldRehomeScope defer_rehome(s, true);
    const auto result = s.run("property.set", Value(Object{{"id", Value(bound.id.str())}, {"type", Value(bound.type)},
                                  {"field", Value(bound.field)}, {"value", value}, {"merge", Value(merge)}}));
    if (!result.ok) { d.bound.reset(); return result; }
    d.revision = s.active()->revision;
    return CommandResult::success(Value(Object{{"handle", Value(bound.name)}, {"field", Value(bound.field)}, {"value", std::move(value)}}));
}

CommandResult gizmo_pick_command(Session& s, const CommandArgs& a) {
    SceneView& view = scene_view(s);
    const float w = static_cast<float>(a.num("width", static_cast<double>(static_cast<float>(view.width()) / view.scale()))), h = static_cast<float>(a.num("height", static_cast<double>(static_cast<float>(view.height()) / view.scale())));
    if (a.get("x") == nullptr || a.get("y") == nullptr) return CommandResult::fail("x and y name the point");
    if (const std::string entity_str = a.str("entity"); !entity_str.empty()) {
        const scene::Document* doc = edited(s);
        const scene::LocalId want = scene::LocalId::parse(entity_str);
        if (doc == nullptr || !want.valid() || doc->find(want) == nullptr) return CommandResult::fail("no entity " + entity_str);
        s.select({want}, want);
    }
    const GizmoFrame f = gizmo_frame(s, w, h);
    const auto x = static_cast<float>(a.num("x")), y = static_cast<float>(a.num("y"));
    const GizmoHandle hit = f.valid ? gizmo_pick(s, f, w, h, x, y, static_cast<float>(a.num("tolerance", static_cast<double>(kGizmoTolerance)))) : GizmoHandle::None;
    if (hit == GizmoHandle::None) {
        if (const auto bound = field_handle_at(s, w, h, x, y)) {
            return CommandResult::success(Value(Object{{"handle", Value(bound->name)}, {"entity", Value(bound->id.str())},
                {"type", Value(bound->type)}, {"field", Value(bound->field)}, {"origin", array_of({bound->x, bound->y})}}));
        }
    }
    const auto miss = [&] {
        if (!f.valid) return CommandResult::fail("no gizmo here: pick a visible primitive or select an entity with a handle");
        float ox = 0, oy = 0;
        (void)project(s, w, h, v3(f.origin), ox, oy);
        Object o;
        o.emplace_back("handle", Value(handle_name(hit)));
        o.emplace_back("origin", array_of({ox, oy}));
        o.emplace_back("size", Value(static_cast<double>(f.size)));
        o.emplace_back("points", Value(static_cast<double>(kGizmoPoints)));
        return CommandResult::success(Value(std::move(o)));
    };
    if (hit == GizmoHandle::None && w > 0 && h > 0 && x >= 0 && x < w && y >= 0 && y < h) {
        if (s.client_beside()) return pick_gizmo_beside(s, w, h, x, y, miss());
        std::vector<std::uint32_t> words;
        std::uint32_t one = 1, high = 1;
        std::string error;
        if (!s.in_window() && w * view.scale() <= 8192 && h * view.scale() <= 8192)
            view.set_size(static_cast<std::uint32_t>(w * view.scale()), static_cast<std::uint32_t>(h * view.scale()));
        const auto px = static_cast<std::uint32_t>(x/w * static_cast<float>(view.width()));
        const auto py = static_cast<std::uint32_t>(y/h * static_cast<float>(view.height()));
        if (view.read_ids(px, py, one, high, words, error) && !words.empty() && (words[0] & 0x80000000u)) {
            std::vector<scene::LocalId> hits;
            std::string document, opening;
            if (view.resolve_ids(view.drawn_entities(words), hits, false, document, &opening) && !hits.empty()) {
                return CommandResult::success(Value(Object{{"handle", Value("none")}, {"entity", Value(hits.front().str())}, {"document", Value(document)}}));
            }
        }
        if (!f.valid && !error.empty()) return CommandResult::fail(error);
        const auto markers = pick_markers(s, w, h, x, y, 1, 1, 10);
        if (!markers.empty() && s.active()) {
            return CommandResult::success(Value(Object{{"handle", Value("none")}, {"entity", Value(markers.front().str())}, {"document", Value(s.active()->name)}}));
        }
    }
    return miss();
}

CommandResult gizmo_drag_command(Session& s, const CommandArgs& a) {
    SceneView& view = scene_view(s);
    const float w = static_cast<float>(a.num("width", static_cast<double>(static_cast<float>(view.width()) / view.scale()))), h = static_cast<float>(a.num("height", static_cast<double>(static_cast<float>(view.height()) / view.scale())));
    for (const char* k : {"x0", "y0", "x", "y"}) if (a.get(k) == nullptr || !a.get(k)->is_number()) return CommandResult::fail("x0, y0, x and y are the drag's points");
    const float x0 = static_cast<float>(a.num("x0")), y0 = static_cast<float>(a.num("y0")), x = static_cast<float>(a.num("x")), y = static_cast<float>(a.num("y"));
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return CommandResult::fail("no active scene");
    const std::string entity_str = a.str("entity");
    scene::LocalId entity_id{};
    if (!entity_str.empty()) {
        entity_id = scene::LocalId::parse(entity_str);
        if (!entity_id.valid() || doc->find(entity_id) == nullptr) return CommandResult::fail("no entity " + entity_str);
        if (s.selection().size() != 1 || s.selection().front() != entity_id) s.select({entity_id}, entity_id);
    }
    DragState& d = drag_state(s);
    GizmoHandle handle = GizmoHandle::None;
    const std::string name = a.str("handle");
    if (name.starts_with("field:") || entity_id.valid()) {
        const scene::LocalId id = entity_id.valid() ? entity_id : scene::LocalId::parse(name.substr(6, name.find(':', 6) - 6));
        if (name.starts_with("field:")) {
            if (!id.valid() || !doc->find(id) || s.playing()) return CommandResult::fail("Select a field handle in the active scene.");
            if (std::ranges::find(s.selection(), id) == s.selection().end()) s.select({id}, id);
            const auto bound = field_handle_at(s, w, h, x0, y0, name);
            if (!bound || bound->id != id) return CommandResult::fail("No editable field handle here. Check gizmo.list and View > Overlays.");
            return drag_field(s, d, *bound, w, h, x0, y0, x, y, a.flag("snap"));
        }
        if (!s.playing() && name.empty()) {
            if (const auto bound = field_handle_at(s, w, h, x0, y0, name); bound && bound->id == id)
                return drag_field(s, d, *bound, w, h, x0, y0, x, y, a.flag("snap"));
        }
    }
    if (name.empty()) {
        if (d.bound && d.x0 == x0 && d.y0 == y0 && d.width == w && d.height == h && s.active() &&
            d.opened == s.active()->opened && d.revision == s.active()->revision) {
            if (const auto bound = field_handle_at(s, w, h, x0, y0, d.bound->name))
                return drag_field(s, d, *bound, w, h, x0, y0, x, y, a.flag("snap"));
        }
        if (const auto bound = field_handle_at(s, w, h, x0, y0)) {
            if (gizmo_pick(s, gizmo_frame(s, w, h), w, h, x0, y0) == GizmoHandle::None)
                return drag_field(s, d, *bound, w, h, x0, y0, x, y, a.flag("snap"));
        }
    }
    finish_field_drag(s);
    if (!name.empty() && !parse_handle(name, handle)) return CommandResult::fail("unknown handle " + name);
    if (d.component) {
        if (d.doc == static_cast<const void*>(doc) && d.x0 == x0 && d.y0 == y0 && d.width == w && d.height == h && (handle == GizmoHandle::None || handle == d.handle) && component_continues(d, *doc))
            return component_update(s, d, x, y, true, a.flag("snap"));
        d.component = false;
        d.wrote = Value();
    }
    const std::vector<scene::LocalId> cur_moving = movable(s, *doc, s.selection());
    const bool same_sel = d.starts.size() == cur_moving.size() && std::equal(d.starts.begin(), d.starts.end(), cur_moving.begin(), [](const Start& st, scene::LocalId id) { return st.id == id; });
    const bool same = d.doc == static_cast<const void*>(doc) && same_sel && continues(d, *doc) && d.x0 == x0 && d.y0 == y0 && d.width == w && d.height == h && (handle == GizmoHandle::None || handle == d.handle);
    if (!same) {
        if (s.has_deferred_world_rehome()) {
            s.flush_world_rehome(true);
            doc = edited(s);
            if (doc == nullptr) return CommandResult::fail("no active scene");
        }
        // a centre comes from the last render: an edit since then draws first
        if (std::string late; s.pivot_center && view.available() && !view.edits_drawn() && !view.render_now(late)) s.log(core::Severity::Warning, "viewport", late);
        d.frame = gizmo_frame(s, w, h);
        if (!d.frame.valid && handle != GizmoHandle::Vertex) return CommandResult::fail("no gizmo: select an entity with a Transform and pick the move, rotate, scale, rect or transform tool, select one AudioZone or AudioPortal, or start the audition");
        if (handle == GizmoHandle::None) handle = gizmo_pick(s, d.frame, w, h, x0, y0);
        if (handle == GizmoHandle::None) return CommandResult::fail("no handle at the drag's start");
        if (component_handle(handle)) {
            d.x0 = x0; d.y0 = y0; d.width = w; d.height = h;
            d.written.clear();
            return start_component_drag(s, d, doc, handle, x, y, a.flag("snap"));
        }
        std::string error;
        if (!snapshot(s, *doc, movable(s, *doc, s.selection()), d.starts, error)) return CommandResult::fail(error);
        d.written.clear();
        d.fields.clear();
        d.handle = handle; d.x0 = x0; d.y0 = y0; d.width = w; d.height = h; d.doc = doc;
        d.has_bounds_2d = false;
        d.neighbours_2d.clear();
        d.neighbours_2d_ready = false;
        if (s.camera.mode_2d && !d.starts.empty()) {
            const Start* lead = &d.starts.front();
            for (const Start& st : d.starts) if (st.id == s.primary()) { lead = &st; break; }
            d.pivot0_2d[0] = lead->world_d[0];
            d.pivot0_2d[1] = lead->world_d[1];
            double slo[2], shi[2], spiv[2];
            if (sprite_world_bounds_2d(s, *doc, lead->id, slo, shi, spiv)) {
                d.has_bounds_2d = true;
                d.lo0_2d[0] = slo[0]; d.lo0_2d[1] = slo[1];
                d.hi0_2d[0] = shi[0]; d.hi0_2d[1] = shi[1];
            }
            if (s.snap.neighbour) ensure_neighbours_2d(s, d);
        }
        std::vector<scene::LocalId> ids;
        for (const Start& st : d.starts) ids.push_back(st.id);
        // the bounds and the vertices come from the last render: an edit since then draws first
        if ((handle == GizmoHandle::MoveView || handle == GizmoHandle::Vertex) && view.available() && !view.edits_drawn() && !view.render_now(error)) s.log(core::Severity::Warning, "viewport", error);
        if ((handle == GizmoHandle::MoveView || handle == GizmoHandle::Vertex) && view.available()) view.want_drawn();
        d.moving = view.world_entities(ids);
        float lo[3], hi[3];
        d.base = base_of(s, d.starts, d.moving, lo, hi);
        if (handle == GizmoHandle::Vertex) {
            const Camera cam = effective_scene_camera(s, w, h);
            float eye[3], dir[3];
            view_ray(cam, w, h, x0, y0, eye, dir);
            VertexHit own;
            if (!nearest_vertex(s, {eye[0], eye[1], eye[2]}, {dir[0], dir[1], dir[2]}, vertex_spread(cam, h), d.moving, true, own, true, cam.orthographic)) { d.doc = nullptr; return CommandResult::fail("no vertex of the selection at the drag's start"); }
            d.grab = V3{own.point.x, own.point.y, own.point.z};
        }
        // a ring is grabbed at its point nearest to the pointer
        if (handle == GizmoHandle::RotateX || handle == GizmoHandle::RotateY || handle == GizmoHandle::RotateZ) d.grab = grabbed_ring(s, d.frame, handle, w, h, x0, y0);
    }
    const auto moving = [&] { std::vector<scene::LocalId> ids; for (const Start& st : d.starts) ids.push_back(st.id); return view.world_entities(ids); };
    d.wait = !a.flag("live");
    if (d.wait && view.drawn_pending()) { std::string failed; if (!settle_drawn(s, failed)) s.log(core::Severity::Warning, "viewport", failed); }
    view.take_drawn();
    d.moving = moving();  // an edit of a streamed chunk makes its entities anew: what moves is never its own ground
    d.pending = false;
    const bool snap = s.snap.enabled != a.flag("snap");
    Edit e;
    std::string error;
    if (!drag_edit(s, d, x, y, snap, a.flag("snap"), a.flag("symmetric"), e, error)) return CommandResult::fail(error);
    set_scene_2d_snap_guides(s, d.guides_2d);
    d.moved = narrow(e.translate);
    const DeferWorldRehomeScope defer_rehome(s, a.flag("live"));
    Object extra{{"handle", Value(handle_name(d.handle))}};
    if (!d.guides_2d.empty()) {
        Array gl;
        for (const SnapGuide2D& g : d.guides_2d) {
            gl.emplace_back(Value(Object{
                {"axis", Value(g.axis == 0 ? "x" : "y")},
                {"at", Value(static_cast<double>(g.at))},
                {"target", Value(g.target_name)},
                {"target_feature", Value(g.target_feature)},
                {"source_feature", Value(g.source_feature)},
                {"label", Value(g.label)},
            }));
        }
        extra.emplace_back("guides", Value(std::move(gl)));
    }
    CommandResult r = apply_edit(s, d.starts, e, same, Value(std::move(extra)), &d.fields);
    const scene::Document* now_in = edited(s);
    if (r.ok && now_in != nullptr && d.doc == static_cast<const void*>(now_in)) { d.written.clear(); for (const Start& st : d.starts) { std::array<float, 10> now{}; if (read_transform(*now_in, st.id, now)) d.written.push_back(now); } }
    return r;
}

// The entities of `ids` (default: the selection) that move, the frame of the requested space and whether they share one pivot;
// `about`: the edit turns or scales about the frame's point.
bool targets(Session& s, const CommandArgs& a, std::vector<Start>& starts, GizmoFrame& f, bool& center, std::string& error, bool about = false) {
    const scene::Document* doc = edited(s);
    if (doc == nullptr) { error = "no active scene"; return false; }
    std::vector<scene::LocalId> ids;
    if (const Value* v = a.get("ids"); v != nullptr && v->type() == core::json::Type::Array) {
        for (const Value& i : v->as_array()) { const scene::LocalId id = scene::LocalId::parse(i.as_string()); if (doc->find(id) == nullptr) { error = "no entity " + i.as_string(); return false; } ids.push_back(id); }
    } else {
        ids = s.selection();
    }
    const std::vector<scene::LocalId> moving = movable(s, *doc, ids);
    if (!snapshot(s, *doc, moving, starts, error)) return false;
    const std::string space = a.str("space"), pivot = a.str("pivot");
    if (!space.empty() && space != "global" && space != "local") { error = "space is global or local"; return false; }
    if (!pivot.empty() && pivot != "pivot" && pivot != "center") { error = "pivot is pivot or center"; return false; }
    const bool local = space.empty() ? s.space_local : space == "local";
    center = pivot.empty() ? s.pivot_center : pivot == "center";
    SceneView& view = scene_view(s);
    if (std::string late; about && center && view.available() && !view.edits_drawn() && !view.render_now(late)) s.log(core::Severity::Warning, "viewport", late);
    f = make_frame(s, *doc, moving, s.primary(), local, about && center, "transform", 1000, 1000, a.get("ids") == nullptr);
    return f.valid;
}

CommandResult transform_move(Session& s, const CommandArgs& a) {
    std::vector<Start> starts;
    GizmoFrame f;
    bool center = false;
    std::string error;
    if (!targets(s, a, starts, f, center, error)) return CommandResult::fail(error);
    const double x = a.num("x"), y = a.num("y"), z = a.num("z");
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return CommandResult::fail("x, y and z are numbers");
    Edit e;
    e.translate = along(v3(f.axes[0]), x) + along(v3(f.axes[1]), y) + along(v3(f.axes[2]), z);
    return apply_edit(s, starts, e, false);
}

bool has_buoyant(const scene::Document& doc, scene::LocalId root) {
    std::vector<scene::LocalId> walk{root};
    while (!walk.empty()) {
        const scene::Entity* e = doc.find(walk.back());
        walk.pop_back();
        if (e == nullptr) continue;
        if (e->components.contains("Buoyant")) return true;
        walk.insert(walk.end(), e->children.begin(), e->children.end());
    }
    return false;
}

// Sets entities down onto what lies below: meshes, greyboxes, terrain, water and optional colliders, with optional surface-normal alignment.
CommandResult transform_drop(Session& s, const CommandArgs& a) {
    const std::int64_t t0 = platform::monotonic_ns();
    std::vector<Start> starts;
    GizmoFrame f;
    bool center = false;
    std::string error;
    if (!targets(s, a, starts, f, center, error)) return CommandResult::fail(error);

    const std::string water_raw = a.str("water", "auto");
    WaterDropMode water_mode = WaterDropMode::Auto;
    if (water_raw == "auto") water_mode = WaterDropMode::Auto;
    else if (water_raw == "surface") water_mode = WaterDropMode::Surface;
    else if (water_raw == "through") water_mode = WaterDropMode::Through;
    else return CommandResult::fail("water must be auto, surface or through");

    const scene::Document* doc = edited(s);
    if (doc == nullptr) return CommandResult::fail("no active scene");

    std::vector<Start> unlocked;
    unlocked.reserve(starts.size());
    Array locked_json;
    std::string locked_names;
    for (const Start& st : starts) {
        if (mark_of(s.edit_marks.locked, *doc, st.id) != Mark::None) {
            const scene::Entity* e = doc->find(st.id);
            const std::string name = e != nullptr ? e->name : st.id.str();
            if (!locked_names.empty()) locked_names += ", ";
            locked_names += name;
            Object entry;
            entry.emplace_back("id", Value(st.id.str()));
            entry.emplace_back("name", Value(name));
            locked_json.emplace_back(Value(std::move(entry)));
            continue;
        }
        unlocked.push_back(st);
    }
    if (unlocked.empty()) return CommandResult::fail("all selected entities are locked: " + locked_names);

    SceneView& view = scene_view(s);
    if (view.available()) {
        view.want_drawn();
        // a view whose renderer cannot start draws nothing: colliders, terrain and water are the ground then
        if (!settle_drawn(s, error) && view.available()) return CommandResult::fail(error);
    }

    const bool align = a.get("align") != nullptr ? a.flag("align") : s.snap.align;
    const bool colliders = a.get("colliders") != nullptr ? a.flag("colliders") : (view.renderer() == nullptr);
    const bool together = a.flag("together");

    std::vector<std::vector<Start>> groups;
    if (together) {
        groups.push_back(std::move(unlocked));
    } else {
        groups.reserve(unlocked.size());
        for (const Start& st : unlocked) groups.push_back({st});
    }

    EntityDrawnMap drawn_map;
    build_drawn_map(s, drawn_map);

    std::vector<std::uint64_t> moving;
    std::vector<DropQueryItem> queries(groups.size());
    std::vector<V3> bases(groups.size());
    std::vector<scene::LocalId> own;
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        own.clear();
        bool buoyant = false;
        for (const Start& st : groups[gi]) {
            own.push_back(st.id);
            if (!buoyant && has_buoyant(*doc, st.id)) buoyant = true;
        }
        float lo[3], hi[3];
        if (lookup_drawn_bounds(s, *doc, drawn_map, own, lo, hi, &moving)) {
            bases[gi] = {(lo[0] + hi[0]) * 0.5f, lo[1], (lo[2] + hi[2]) * 0.5f};
        } else {
            const V3 p = groups[gi].empty() ? V3{} : groups[gi].front().world;
            lo[0] = hi[0] = p.x; lo[1] = hi[1] = p.y; lo[2] = hi[2] = p.z;
            for (std::size_t k = 1; k < groups[gi].size(); ++k) {
                const V3 q = groups[gi][k].world;
                lo[0] = std::min(lo[0], q.x); hi[0] = std::max(hi[0], q.x);
                lo[1] = std::min(lo[1], q.y); hi[1] = std::max(hi[1], q.y);
                lo[2] = std::min(lo[2], q.z); hi[2] = std::max(hi[2], q.z);
            }
            bases[gi] = {(lo[0] + hi[0]) * 0.5f, lo[1], (lo[2] + hi[2]) * 0.5f};
        }
        queries[gi].lo = {lo[0], lo[1], lo[2]};
        queries[gi].hi = {hi[0], hi[1], hi[2]};
        queries[gi].buoyant = buoyant;
    }
    std::sort(moving.begin(), moving.end());
    moving.erase(std::unique(moving.begin(), moving.end()), moving.end());

    DropQueryOptions opts;
    opts.reach = kRayReach;
    opts.align = align;
    opts.water = water_mode;
    opts.colliders = colliders;
    opts.wait = true;

    std::vector<DropQueryResult> results;
    batch_drop_ground(s, moving, queries, opts, results);

    std::vector<scene::Command> batch;
    Array report;
    std::int64_t left = 0;
    std::int64_t on_water = 0;
    for (std::size_t gi = 0; gi < groups.size(); ++gi) {
        if (!results[gi].hit) { ++left; continue; }
        if (results[gi].on_water) ++on_water;
        Edit e;
        e.translate = onto({groups[gi].front()}, groups[gi].front().world, Step{0, hit_at(results[gi].ground) - static_cast<double>(bases[gi].y), 0});
        if (align) {
            const V3 up = groups[gi].size() == 1 ? normalized(rotate(groups[gi][0].world_rotation, V3{0, 1, 0})) : V3{0, 1, 0};
            const V3 target_n = normalized(V3{results[gi].normal.x, results[gi].normal.y, results[gi].normal.z});
            if (length(up) > 0.5f && length(target_n) > 0.5f) {
                e.pivot = V3{bases[gi].x, results[gi].ground, bases[gi].z};
                e.rotation = turn_between(up, target_n);
                e.rotates = true;
                e.own_pivot = false;
            }
        }
        for (auto command_group = build(groups[gi], e, report); scene::Command& c : command_group.batch) batch.push_back(std::move(c));
    }
    if (batch.empty()) return CommandResult::fail("nothing lies below");
    if (!locked_names.empty()) s.log(core::Severity::Warning, "editor", "transform.drop: skipped locked entities: " + locked_names);
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    return CommandResult::success(Value(Object{
        {"entities", Value(std::move(report))},
        {"without_ground", Value(left)},
        {"locked", Value(std::move(locked_json))},
        {"aligned", Value(align)},
        {"on_water", Value(on_water)},
        {"ms", Value(ms)},
    }));
}

// Each entity's position onto the world grid of the move step.
CommandResult transform_snap(Session& s, const CommandArgs& a) {
    std::vector<Start> starts;
    GizmoFrame f;
    bool center = false;
    std::string error;
    if (!targets(s, a, starts, f, center, error)) return CommandResult::fail(error);
    std::vector<scene::Command> batch;
    Array report;
    for (const Start& st : starts) {
        Edit e;
        const auto to_grid = [&](double v) { const double by = snap_exact(v, s.snap.move) - v; return std::fabs(by) > 1e-9 * std::fabs(v) ? by : 0.0; };
        e.translate = Step{to_grid(st.world_d[0]), to_grid(st.world_d[1]), to_grid(st.world_d[2])};
        for (auto command_group = build({st}, e, report); scene::Command& c : command_group.batch) batch.push_back(std::move(c));
    }
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"step", Value(static_cast<double>(s.snap.move))}, {"entities", Value(std::move(report))}}));
}

CommandResult transform_rotate(Session& s, const CommandArgs& a) {
    std::vector<Start> starts;
    GizmoFrame f;
    bool center = false;
    std::string error;
    if (!targets(s, a, starts, f, center, error, true)) return CommandResult::fail(error);
    const float deg = kPi / 180;
    Edit e;
    // x, then y, then z, each about the frame's axis
    e.rotation = unit(mul(axis_angle(v3(f.axes[2]), static_cast<float>(a.num("z")) * deg), mul(axis_angle(v3(f.axes[1]), static_cast<float>(a.num("y")) * deg), axis_angle(v3(f.axes[0]), static_cast<float>(a.num("x")) * deg))));
    e.rotates = true;
    e.pivot = v3(f.origin);
    e.own_pivot = !center && starts.size() > 1;
    return apply_edit(s, starts, e, false);
}

CommandResult transform_scale(Session& s, const CommandArgs& a) {
    std::vector<Start> starts;
    GizmoFrame f;
    bool center = false;
    std::string error;
    if (!targets(s, a, starts, f, center, error, true)) return CommandResult::fail(error);
    Edit e;
    const char* keys[3] = {"x", "y", "z"};
    for (int k = 0; k < 3; ++k) {
        const double v = a.num(keys[k], 1);
        if (!(v > 0) || !std::isfinite(v)) return CommandResult::fail("x, y and z are positive factors");
        e.factors[k] = static_cast<float>(v);
        e.basis[k] = v3(f.axes[k]);
    }
    e.scales = true;
    e.anchor = v3(f.origin);
    e.own_pivot = !center && starts.size() > 1;
    return apply_edit(s, starts, e, false);
}

constexpr CommandParam kGizmoPick[] = {{"x", "number", "viewport point from the left", true}, {"y", "number", "viewport point from the top", true},
    {"width", "number", "the viewport's width in points (the panel's)", false}, {"height", "number", "the viewport's height in points", false}, {"tolerance", "number", "hit distance in points (8)", false},
    {"entity", "string", "entity id to select before picking (default: the current selection)", false}};
constexpr CommandParam kGizmoDrag[] = {{"x0", "number", "where the drag began, viewport points from the left", true}, {"y0", "number", "from the top", true},
    {"x", "number", "where the pointer is now", true}, {"y", "number", "", true}, {"handle", "string", "the handle (gizmo.pick's name); empty: the one at x0 y0", false},
    {"width", "number", "the viewport's width in points (the panel's)", false}, {"height", "number", "the viewport's height in points", false},
    {"entity", "string", "entity id to select before dragging a bound field handle or gizmo handle at x0 y0 (default: the current selection)", false},
    {"snap", "bool", "inverts view.snap for this drag (Command or Ctrl held)", false}, {"symmetric", "bool", "rect handles resize about the centre (Alt held)", false},
    {"live", "bool", "a pointer still moving: meshes not read yet stand in by their bounds", false}};
constexpr CommandParam kMove[] = {{"x", "number", "metres along the frame's x", false}, {"y", "number", "metres along y", false}, {"z", "number", "metres along z", false},
    {"ids", "array", "entities (default: the selection; a selected parent carries its children)", false}, {"space", "string", "global or local (view.space)", false}};
constexpr CommandParam kDropDown[] = {
    {"ids", "array", "entities (default: the selection; a selected parent carries its children)", false},
    {"together", "bool", "all keep their places to each other (default: each for itself)", false},
    {"align", "bool", "tilt each entity's up axis to the hit surface normal (default: view.snap align)", false},
    {"water", "string", "water handling: auto (buoyant objects land on water, others drop through to the bed), surface or through (default auto)", false},
    {"colliders", "bool", "include static non-trigger physics colliders as ground (default: false when the viewport draws meshes, true headless)", false},
};
constexpr CommandParam kSnapToGrid[] = {{"ids", "array", "entities (default: the selection; a selected parent carries its children)", false}};
constexpr CommandParam kRotate[] = {{"x", "number", "degrees about the frame's x, applied first", false}, {"y", "number", "degrees about y", false}, {"z", "number", "degrees about z, applied last", false},
    {"ids", "array", "entities (default: the selection)", false}, {"space", "string", "global or local (view.space)", false}, {"pivot", "string", "pivot (each about its own) or center (view.pivot)", false}};
constexpr CommandParam kScale[] = {{"x", "number", "factor along the frame's x (1)", false}, {"y", "number", "factor along y (1)", false}, {"z", "number", "factor along z (1)", false},
    {"ids", "array", "entities (default: the selection)", false}, {"space", "string", "global or local (view.space)", false}, {"pivot", "string", "pivot or center (view.pivot)", false}};
}  // namespace

JAGE_EDITOR_COMMAND("gizmo.pick", "Pick Gizmo Handle", "View", "", "the handle under a viewport point with its origin and world size: a selected 2D light, shadow outline or 2D camera handle, the active tool's handles, an audio component handle, or the entity of a pickable Scene gizmo", kGizmoPick, &gizmo_pick_command, true, true, false, None);
JAGE_EDITOR_COMMAND("gizmo.drag", "Drag Gizmo Handle", "View", "", "drags a gizmo handle from x0 y0 to x y; updates of one drag apply from its start and merge into one undo step; component handles edit AudioZone, AudioPortal, Light2D, Occluder2D and Camera2D fields, a field handle sets its bound component property", kGizmoDrag, &gizmo_drag_command, true, true, false, None);
JAGE_EDITOR_COMMAND("transform.move", "Move By", "Entity", "", "moves the entities by metres along the world or the primary's axes; one undo step", kMove, &transform_move, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.drop", "Drop to Ground", "Entity", "End", "sets the entities down onto the mesh, greybox, terrain, water or collider below them, optionally aligned to the surface normal; one undo step", kDropDown, &transform_drop, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.snap", "Snap to Grid", "Entity", "", "moves each entity to the nearest point of the world grid of the move step (view.snap); one undo step", kSnapToGrid, &transform_snap, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.rotate", "Rotate By", "Entity", "", "turns the entities by degrees about the world or the primary's axes, about the selection's centre or each one's pivot; one undo step", kRotate, &transform_rotate, true, true, true, None);
JAGE_EDITOR_COMMAND("transform.scale", "Scale By", "Entity", "", "scales the entities by factors along the world or the primary's axes, about the centre or each pivot; one undo step", kScale, &transform_scale, true, true, true, None);

}  // namespace jage::editor
