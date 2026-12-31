#include "brush_stroke.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/editor/viewport.hpp"

namespace jage::editor {
namespace {
using schema::Vec3;
Vec3 sub(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(const Vec3& a, const Vec3& b, float s) { return {a.x + b.x * s, a.y + b.y * s, a.z + b.z * s}; }
float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(const Vec3& a) { return std::sqrt(dot(a, a)); }
Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
}  // namespace

int stroke_steps(const Camera& camera, const SurfaceHit* under, float radius, float width, float height, float dx, float dy) noexcept {
    float step = 4;
    if (under != nullptr) {
        float right[3], up[3], forward[3], ax = 0, ay = 0, bx = 0, by = 0, depth = 0;
        camera_axes(camera, right, up, forward);
        const float p[3] = {under->point.x, under->point.y, under->point.z}, q[3] = {p[0] + right[0] * radius, p[1] + right[1] * radius, p[2] + right[2] * radius};
        if (world_to_view(camera, width, height, p, ax, ay, depth) && world_to_view(camera, width, height, q, bx, by, depth)) step = std::max(step, std::hypot(bx - ax, by - ay) / 5);
    }
    return std::clamp(core::saturate_cast<int>(std::ceil(std::hypot(dx, dy) / step)), 1, 64);
}

StrokeRun::Step StrokeRun::next(const Vec3& position, const Vec3& normal, float radius) {
    const Point p{position, normal};
    if (since_.empty()) { since_.push_back(p); return Step::Starts; }
    const float gone = length(sub(position, since_.back().position));
    if (gone < 0.25f * radius) return Step::None;
    // past an edge the pointer meets another surface far behind
    if (gone > 6 * radius) { since_.assign(1, p); tip_ = false; return Step::Starts; }
    const Point& from = since_.front();
    const Vec3 along = sub(position, from.position);
    const float run = length(along);
    bool straight = tip_ && run <= 3 * radius && dot(from.normal, normal) > 0.94f;
    for (std::size_t i = 1; straight && i < since_.size(); ++i) straight = length(cross(sub(since_[i].position, from.position), along)) <= 0.08f * radius * run;
    if (!straight && tip_) { const Point last = since_.back(); since_.assign(1, last); }
    tip_ = true;
    since_.push_back(p);
    return straight ? Step::Replaces : Step::Adds;
}

void paint_brush_ring(Session& s, ui::DrawList& out, const ui::Rect& r, const Vec3& centre, const Vec3& normal, float radius, const ui::Color& colour) {
    Vec3 u = cross(normal, std::fabs(normal.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0});
    const float l = length(u);
    u = l > 1e-12f ? Vec3{u.x / l, u.y / l, u.z / l} : Vec3{1, 0, 0};
    const Vec3 v = cross(normal, u);
    float px = 0, py = 0;
    bool have = false;
    for (int i = 0; i <= 48; ++i) {
        const float a = static_cast<float>(i) * (6.2831853f / 48);
        const Vec3 p = add(add(centre, u, std::cos(a) * radius), v, std::sin(a) * radius);
        const float w[3] = {p.x, p.y, p.z};
        float x = 0, y = 0, depth = 0;
        const bool on = world_to_view(s.camera, r.width, r.height, w, x, y, depth);
        x += r.x;
        y += r.y;
        if (on && have) out.line(px, py, x, y, 1.5f, colour);
        have = on;
        px = x;
        py = y;
    }
}

}  // namespace jage::editor
