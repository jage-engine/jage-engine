// Top-right Scene view orientation gizmo: depth-sorted world axes and rotating centre cube.
#include "jage/editor/orientation_gizmo.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "jage/editor/viewport.hpp"

namespace jage::editor {
namespace {

constexpr float kMinCanvasWidth = 160.0f;
constexpr float kMinCanvasHeight = 140.0f;
constexpr float kCenterOffsetX = 54.0f;
constexpr float kCenterOffsetY = 44.0f;
constexpr float kArmRadius = 24.0f;
constexpr float kBackdropRadius = 36.0f;
constexpr float kCenterHalf = 6.5f;
constexpr float kCenterHitRadius = 9.0f;
constexpr float kPosCapRadius = 7.5f;
constexpr float kNegCapRadius = 5.5f;
constexpr float kAxialHideLimit = 0.25f;

struct AxisSpec {
    OrientationHit hit;
    float dir[3];
    bool positive;
    int channel;
};

constexpr AxisSpec kAxes[6] = {
    {OrientationHit::PosX, {1, 0, 0}, true, 0},
    {OrientationHit::NegX, {-1, 0, 0}, false, 0},
    {OrientationHit::PosY, {0, 1, 0}, true, 1},
    {OrientationHit::NegY, {0, -1, 0}, false, 1},
    {OrientationHit::PosZ, {0, 0, 1}, true, 2},
    {OrientationHit::NegZ, {0, 0, -1}, false, 2},
};

struct ProjectedAxis {
    AxisSpec spec;
    float vx = 0;
    float vy = 0;
    float vz = 0;
    float sx = 0;
    float sy = 0;
    float planar = 0;
};

float dot3(const float a[3], const float b[3]) noexcept { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

ui::Color axis_color(int channel, float alpha) noexcept {
    if (channel == 0) return ui::Color::rgba(0.95f, 0.33f, 0.37f, alpha);
    if (channel == 1) return ui::Color::rgba(0.44f, 0.81f, 0.43f, alpha);
    return ui::Color::rgba(0.36f, 0.66f, 1.0f, alpha);
}

std::array<ProjectedAxis, 6> project_axes(const Camera& cam, const OrientationGizmoGeometry& g) noexcept {
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    std::array<ProjectedAxis, 6> out{};
    for (std::size_t i = 0; i < 6; ++i) {
        const AxisSpec& sp = kAxes[i];
        const float vx = dot3(sp.dir, rt);
        const float vy = dot3(sp.dir, up);
        const float vz = dot3(sp.dir, fw);
        out[i] = ProjectedAxis{sp, vx, vy, vz, g.cx + vx * g.radius, g.cy - vy * g.radius, std::hypot(vx, vy)};
    }
    return out;
}

void draw_axis_glyph(ui::DrawList& out, int channel, float cx, float cy, const ui::Color& col) {
    constexpr float w = 1.55f;
    if (channel == 0) {
        out.line(cx - 2.6f, cy - 3.0f, cx + 2.6f, cy + 3.0f, w, col);
        out.line(cx + 2.6f, cy - 3.0f, cx - 2.6f, cy + 3.0f, w, col);
    } else if (channel == 1) {
        out.line(cx - 2.7f, cy - 3.1f, cx, cy + 0.1f, w, col);
        out.line(cx + 2.7f, cy - 3.1f, cx, cy + 0.1f, w, col);
        out.line(cx, cy, cx, cy + 3.3f, w, col);
    } else {
        out.line(cx - 2.6f, cy - 3.0f, cx + 2.6f, cy - 3.0f, w, col);
        out.line(cx + 2.6f, cy - 3.0f, cx - 2.6f, cy + 3.0f, w, col);
        out.line(cx - 2.6f, cy + 3.0f, cx + 2.6f, cy + 3.0f, w, col);
    }
}

void draw_center_cube(const Camera& cam, const OrientationGizmoGeometry& g, ui::DrawList& out, bool hot) {
    float rt[3], up[3], fw[3];
    camera_axes(cam, rt, up, fw);
    struct Face { float n[3]; float u[3]; float v[3]; float shade; };
    constexpr Face kFaces[6] = {
        {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}, 1.00f},
        {{0, -1, 0}, {1, 0, 0}, {0, 0, -1}, 0.62f},
        {{1, 0, 0}, {0, 1, 0}, {0, 0, -1}, 0.86f},
        {{-1, 0, 0}, {0, 1, 0}, {0, 0, 1}, 0.72f},
        {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}, 0.78f},
        {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}, 0.68f},
    };
    const float base_r = hot ? (cam.orthographic ? 0.56f : 0.96f) : (cam.orthographic ? 0.36f : 0.60f);
    const float base_g = hot ? (cam.orthographic ? 0.80f : 0.84f) : (cam.orthographic ? 0.64f : 0.63f);
    const float base_b = hot ? (cam.orthographic ? 1.00f : 0.36f) : (cam.orthographic ? 0.96f : 0.68f);
    const ui::Color edge = hot ? ui::Color::rgba(1.0f, 1.0f, 1.0f, 0.92f) : ui::Color::rgba(0.11f, 0.13f, 0.16f, 0.88f);
    const float s = hot ? kCenterHalf + 0.7f : kCenterHalf;
    for (const Face& f : kFaces) {
        if (dot3(f.n, fw) >= -0.02f) continue;
        float poly[8];
        constexpr float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int k = 0; k < 4; ++k) {
            const float p[3] = {
                (f.n[0] + corners[k][0] * f.u[0] + corners[k][1] * f.v[0]) * s,
                (f.n[1] + corners[k][0] * f.u[1] + corners[k][1] * f.v[1]) * s,
                (f.n[2] + corners[k][0] * f.u[2] + corners[k][1] * f.v[2]) * s,
            };
            poly[k * 2] = g.cx + dot3(p, rt);
            poly[k * 2 + 1] = g.cy - dot3(p, up);
        }
        out.polygon(poly, ui::Color::rgba(base_r * f.shade, base_g * f.shade, base_b * f.shade, 0.98f));
        out.polyline(poly, 1.0f, edge, true);
    }
}

void draw_axis_arm(const ProjectedAxis& a, const OrientationGizmoGeometry& g, ui::DrawList& out, bool hot) {
    if (a.planar < kAxialHideLimit) return;
    const bool back = a.vz > 0.18f;
    const float fade = back ? 0.58f : 1.0f;
    const float cap_r = (a.spec.positive ? kPosCapRadius : kNegCapRadius) + (hot ? 1.0f : 0.0f);
    const float dx = a.sx - g.cx, dy = a.sy - g.cy, len = std::hypot(dx, dy);
    const float start = std::min(len, kCenterHalf * 0.85f);
    const float stop = std::max(start, len - cap_r + 1.0f);
    if (len > 1.0f && stop > start) {
        const float ux = dx / len, uy = dy / len;
        const ui::Color stem = axis_color(a.spec.channel, (a.spec.positive ? 0.92f : 0.55f) * fade);
        out.line(g.cx + ux * start, g.cy + uy * start, g.cx + ux * stop, g.cy + uy * stop, a.spec.positive ? 2.1f : 1.5f, stem);
    }
    const ui::Rect box{a.sx - cap_r, a.sy - cap_r, cap_r * 2.0f, cap_r * 2.0f};
    const float radii[4] = {cap_r, cap_r, cap_r, cap_r};
    const ui::Color col = axis_color(a.spec.channel, hot ? 1.0f : fade);
    if (a.spec.positive) {
        out.rect(box, col, radii);
        if (hot) {
            const float bw[4] = {1.5f, 1.5f, 1.5f, 1.5f};
            out.border(box, ui::Color::rgba(1.0f, 1.0f, 1.0f, 0.95f), bw, radii);
        }
        draw_axis_glyph(out, a.spec.channel, a.sx, a.sy, ui::Color::rgba(0.09f, 0.10f, 0.12f, hot ? 1.0f : 0.92f));
    } else {
        out.rect(box, hot ? col : ui::Color::rgba(0.13f, 0.15f, 0.18f, 0.94f), radii);
        const float bw[4] = {1.6f, 1.6f, 1.6f, 1.6f};
        out.border(box, hot ? ui::Color::rgba(1.0f, 1.0f, 1.0f, 0.95f) : col, bw, radii);
        if (hot) out.line(a.sx - 2.3f, a.sy, a.sx + 2.3f, a.sy, 1.5f, ui::Color::rgba(0.09f, 0.10f, 0.12f, 1.0f));
    }
}

}  // namespace

OrientationGizmoGeometry orientation_gizmo_geometry(const ui::Rect& canvas) noexcept {
    if (canvas.width < kMinCanvasWidth || canvas.height < kMinCanvasHeight) return {};
    return OrientationGizmoGeometry{canvas.x + canvas.width - kCenterOffsetX, canvas.y + kCenterOffsetY, kArmRadius, true};
}

OrientationHit orientation_gizmo_hit(const Camera& cam, const ui::Rect& canvas, float x, float y) noexcept {
    const OrientationGizmoGeometry g = orientation_gizmo_geometry(canvas);
    if (!g.visible) return OrientationHit::None;
    if (std::hypot(x - g.cx, y - g.cy) > kBackdropRadius + 4.0f) return OrientationHit::None;
    std::array<ProjectedAxis, 6> axes = project_axes(cam, g);
    std::sort(axes.begin(), axes.end(), [](const ProjectedAxis& a, const ProjectedAxis& b) { return a.vz < b.vz; });
    bool checked_center = false;
    const auto hit_center = [&]() { return std::hypot(x - g.cx, y - g.cy) <= kCenterHitRadius; };
    for (const ProjectedAxis& a : axes) {
        if (!checked_center && a.vz >= 0.0f) {
            checked_center = true;
            if (hit_center()) return OrientationHit::Center;
        }
        if (a.planar < kAxialHideLimit) continue;
        const float r = (a.spec.positive ? kPosCapRadius : kNegCapRadius) + 2.5f;
        if (std::hypot(x - a.sx, y - a.sy) <= r) return a.spec.hit;
    }
    if (!checked_center && hit_center()) return OrientationHit::Center;
    return OrientationHit::None;
}

bool orientation_gizmo_handle_point(const Camera& cam, const ui::Rect& canvas, OrientationHit target, float& x, float& y) noexcept {
    const OrientationGizmoGeometry g = orientation_gizmo_geometry(canvas);
    if (!g.visible || target == OrientationHit::None) return false;
    if (target == OrientationHit::Center) { x = g.cx; y = g.cy; return true; }
    for (const ProjectedAxis& a : project_axes(cam, g)) {
        if (a.spec.hit != target) continue;
        if (a.planar < kAxialHideLimit) return false;
        x = a.sx; y = a.sy;
        return true;
    }
    return false;
}

std::string_view orientation_hit_axis_name(OrientationHit hit) noexcept {
    switch (hit) {
        case OrientationHit::PosX: return "right";
        case OrientationHit::NegX: return "left";
        case OrientationHit::PosY: return "top";
        case OrientationHit::NegY: return "bottom";
        case OrientationHit::PosZ: return "front";
        case OrientationHit::NegZ: return "back";
        case OrientationHit::None:
        case OrientationHit::Center: return {};
    }
    return {};
}

std::string orientation_gizmo_label(const Camera& cam) {
    if (!cam.orthographic) return "Persp";
    switch (camera_axis(cam)) {
        case ViewAxis::Free: return "Iso";
        case ViewAxis::Front: return "Front Iso";
        case ViewAxis::Back: return "Back Iso";
        case ViewAxis::Right: return "Right Iso";
        case ViewAxis::Left: return "Left Iso";
        case ViewAxis::Top: return "Top Iso";
        case ViewAxis::Bottom: return "Bottom Iso";
    }
    return "Iso";
}

void paint_orientation_gizmo(const Camera& cam, const ui::Rect& canvas, ui::DrawList& out, OrientationHit hot) {
    const OrientationGizmoGeometry g = orientation_gizmo_geometry(canvas);
    if (!g.visible) return;
    const ui::Rect bg{g.cx - kBackdropRadius, g.cy - kBackdropRadius, kBackdropRadius * 2.0f, kBackdropRadius * 2.0f};
    const float bg_r[4] = {kBackdropRadius, kBackdropRadius, kBackdropRadius, kBackdropRadius};
    out.rect(bg, ui::Color::rgba(0.11f, 0.13f, 0.16f, hot != OrientationHit::None ? 0.78f : 0.62f), bg_r);
    const float bg_bw[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    out.border(bg, ui::Color::rgba(0.32f, 0.36f, 0.42f, hot != OrientationHit::None ? 0.75f : 0.48f), bg_bw, bg_r);
    std::array<ProjectedAxis, 6> axes = project_axes(cam, g);
    std::sort(axes.begin(), axes.end(), [](const ProjectedAxis& a, const ProjectedAxis& b) { return a.vz > b.vz; });
    bool drew_center = false;
    for (const ProjectedAxis& a : axes) {
        if (!drew_center && a.vz <= 0.0f) {
            draw_center_cube(cam, g, out, hot == OrientationHit::Center);
            drew_center = true;
        }
        draw_axis_arm(a, g, out, hot == a.spec.hit);
    }
    if (!drew_center) draw_center_cube(cam, g, out, hot == OrientationHit::Center);
}

}  // namespace jage::editor
