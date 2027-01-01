// Handles over the Scene view for tools of the editor and of projects (manual 14, "Scene handles").
#include "jage/editor/scene_handles.hpp"

#include <cmath>

#include "jage/editor/viewport.hpp"

namespace jage::editor {
namespace {
using core::Vec3d;
constexpr double wide(float v) noexcept { return static_cast<double>(v); }
double dot(const Vec3d& a, const Vec3d& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3d less(const Vec3d& a, const Vec3d& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3d along(const Vec3d& a, const Vec3d& d, double t) noexcept { return {a.x + d.x * t, a.y + d.y * t, a.z + d.z * t}; }

bool on_screen(const Session& s, float width, float height, const Vec3d& p, float& x, float& y) {
    const float at[3] = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    float depth = 0;
    return world_to_view(s.camera, width, height, at, x, y, depth);
}
}  // namespace

int scene_handle_hit(const Session& s, std::span<const SceneHandle> handles, float width, float height, float x, float y, float* distance) {
    int found = -1;
    float best = kSceneHandlePoints;
    for (std::size_t i = 0; i < handles.size(); ++i) {
        float hx = 0, hy = 0;
        if (!on_screen(s, width, height, handles[i].position, hx, hy)) continue;
        const float d = std::hypot(hx - x, hy - y);
        if (d > best || (d == best && found >= 0)) continue;
        best = d;
        found = static_cast<int>(i);
    }
    if (distance != nullptr) *distance = best;
    return found;
}

bool scene_handle_drag(const Session& s, const SceneHandle& h, float width, float height, float x, float y, SceneHandleDrag& out, std::string& error) {
    float eye[3], dir[3];
    view_ray(s.camera, width, height, x, y, eye, dir);
    const Vec3d e{wide(eye[0]), wide(eye[1]), wide(eye[2])}, d{wide(dir[0]), wide(dir[1]), wide(dir[2])};
    const double dd = dot(d, d);
    if (h.kind == SceneHandle::Kind::Axis) {
        const Vec3d w = less(e, h.origin);
        const double dl = dot(d, h.axis), den = dd - dl * dl;
        if (den < 1e-6 * dd) { error = "the view looks along the handle's line: turn it"; return false; }
        out.value = (dd * dot(w, h.axis) - dl * dot(w, d)) / den;
        out.position = along(h.origin, h.axis, out.value);
        return true;
    }
    if (h.kind == SceneHandle::Kind::Direction) {
        const Vec3d arm = less(h.position, h.origin);
        const double radius = std::sqrt(dot(arm, arm)), t = dot(less(h.origin, e), d) / dd;
        Vec3d to = less(along(e, d, t), h.origin);  // the ray's nearest point; within the sphere the ray meets its near side
        const double off = dot(to, to);
        if (off < radius * radius) to = less(along(e, d, t - std::sqrt((radius * radius - off) / dd)), h.origin);
        const double length = std::sqrt(dot(to, to));
        if (!(length > 0)) { error = "the handle has no length"; return false; }
        out.direction = {to.x / length, to.y / length, to.z / length};
        out.position = along(h.origin, out.direction, radius);
        return true;
    }
    // the plane through the handle that faces the camera
    float right[3], up[3], forward[3];
    camera_axes(s.camera, right, up, forward);
    const Vec3d n{wide(forward[0]), wide(forward[1]), wide(forward[2])};
    const double den = dot(d, n);
    if (std::fabs(den) < 1e-9) { error = "the pointer is beside the view"; return false; }
    out.position = along(e, d, dot(less(h.position, e), n) / den);
    return true;
}

void paint_scene_handles(const Session& s, std::span<const SceneHandle> handles, std::int64_t hot, std::int64_t grabbed, ui::DrawList& out, const ui::Rect& r) {
    for (const SceneHandle& h : handles) {
        float x = 0, y = 0;
        if (!on_screen(s, r.width, r.height, h.position, x, y)) continue;
        x += r.x; y += r.y;
        const bool lit = hot == static_cast<std::int64_t>(h.id) || grabbed == static_cast<std::int64_t>(h.id);
        const float corner[8] = {x - 5, y, x, y - 5, x + 5, y, x, y + 5};
        out.polygon(corner, lit ? ui::Color::rgba(1, 0.9f, 0.45f, 1) : h.colour);
    }
}

}  // namespace jage::editor
