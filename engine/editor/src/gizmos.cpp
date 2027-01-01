#include "jage/editor/gizmos.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace jage::editor {
namespace {
using Point = GizmoWriter::Point;
constexpr float kPi = std::numbers::pi_v<float>;
constexpr int kSides = 32;
Point operator+(Point a, Point b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Point operator-(Point a, Point b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Point operator*(Point a, float k) { return {a.x * k, a.y * k, a.z * k}; }
Point cross(Point a, Point b) { return {a.y*b.z - a.z*b.y, a.z*b.x - a.x*b.z, a.x*b.y - a.y*b.x}; }
Point unit(Point v) {
    const float l = std::sqrt(v.x*v.x + v.y*v.y + v.z*v.z);
    return l > 0 ? v * (1 / l) : Point{0, 1, 0};
}
Point around(Point u, Point v, float t) { return u * std::cos(t) + v * std::sin(t); }
void quad(GizmoWriter& w, Point a, Point b, Point c, Point d) {
    w.triangle(a, b, c);
    w.triangle(a, c, d);
}

// Join two rings normal to the axis. A zero radius closes the end with a fan.
void band(GizmoWriter& w, Point a, Point b, Point u, Point v, float r, float s, GizmoFill fill, bool ribs) {
    Point p = u;
    for (int i = 1; i <= kSides; ++i) {
        const Point q = i == kSides ? u : around(u, v, 2 * kPi * static_cast<float>(i) / kSides);
        if (fill == GizmoFill::Wire) {
            if (r > 0) w.line(a + p * r, a + q * r);
            if (s > 0) w.line(b + p * s, b + q * s);
            if (ribs && i % (kSides / 4) == 0) w.line(a + q * r, b + q * s);
        } else {
            if (r > 0) w.triangle(a + p * r, a + q * r, b + p * s);
            if (s > 0) w.triangle(b + q * s, b + p * s, a + q * r);
        }
        p = q;
    }
}
enum class Ends { Flat, Pointed, Round };
void lathe(GizmoWriter& w, Point a, Point b, float r, GizmoFill fill, Ends ends) {
    if (!(r > 0)) return;
    const Point n = unit(b - a), u = unit(cross(n, std::abs(n.x) < 0.9f ? Point{1, 0, 0} : Point{0, 0, 1})), v = cross(n, u);
    const bool sphere = ends == Ends::Round && a.x == b.x && a.y == b.y && a.z == b.z;
    if (!sphere) band(w, a, b, u, v, r, ends == Ends::Pointed ? 0 : r, fill, true);
    if (ends != Ends::Round) {
        if (fill == GizmoFill::Solid) {
            band(w, a, a, u, v, 0, r, fill, false);
            if (ends == Ends::Flat) band(w, b, b, u, v, r, 0, fill, false);
        }
        return;
    }
    if (fill == GizmoFill::Wire) {
        if (sphere) w.arc(a, u*r, v*r, 0, 2*kPi);
        for (Point axis : {u, v}) {
            w.arc(a, axis*r, n*r, kPi, kPi);
            w.arc(b, axis*r, n*r, 0, kPi);
        }
        return;
    }
    float h = 0, radius = r;
    for (int i = 1; i <= kSides/4; ++i) {
        const float angle = 2*kPi*static_cast<float>(i)/kSides;
        const float next = r*std::sin(angle), rim = i == kSides/4 ? 0 : r*std::cos(angle);
        band(w, a - n*next, a - n*h, u, v, rim, radius, fill, false);
        band(w, b + n*h, b + n*next, u, v, radius, rim, fill, false);
        h = next;
        radius = rim;
    }
}
}  // namespace

void GizmoWriter::label(Point at, std::string_view value) noexcept {
    if (value.empty()) return;
    if (value.size() > UINT32_MAX - used) { used = UINT32_MAX; return; }
    const auto length = static_cast<std::uint32_t>(value.size());
    if (used + length <= bytes) std::memcpy(text + used, value.data(), length);
    add(GizmoKind::Label, at, {}, {}, used, length);
    used += length;
}

void GizmoWriter::frustum(std::span<const Point, 8> p, GizmoFill fill) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
        const std::size_t j = (i + 1) % 4;
        if (fill == GizmoFill::Wire) {
            line(p[i], p[j]);
            line(p[i+4], p[j+4]);
            line(p[i], p[i+4]);
        } else quad(*this, p[i], p[j], p[j+4], p[i+4]);
    }
    if (fill == GizmoFill::Solid) {
        quad(*this, p[3], p[2], p[1], p[0]);
        quad(*this, p[4], p[5], p[6], p[7]);
    }
}

void GizmoWriter::box(Point center, Point half, GizmoFill fill) noexcept {
    Point p[8];
    for (int i = 0; i < 8; ++i) {
        const int x = i % 4;
        p[i] = center + Point{x == 1 || x == 2 ? half.x : -half.x, x >= 2 ? half.y : -half.y, i >= 4 ? half.z : -half.z};
    }
    frustum(p, fill);
}

void GizmoWriter::sphere(Point center, float radius, GizmoFill fill) noexcept { lathe(*this, center, center, radius, fill, Ends::Round); }
void GizmoWriter::capsule(Point a, Point b, float radius, GizmoFill fill) noexcept { lathe(*this, a, b, radius, fill, Ends::Round); }
void GizmoWriter::cylinder(Point a, Point b, float radius, GizmoFill fill) noexcept { lathe(*this, a, b, radius, fill, Ends::Flat); }
void GizmoWriter::cone(Point base, Point tip, float radius, GizmoFill fill) noexcept { lathe(*this, base, tip, radius, fill, Ends::Pointed); }

void GizmoWriter::arc(Point center, Point u, Point v, float start, float sweep, GizmoFill fill) noexcept {
    if (!std::isfinite(sweep) || sweep == 0) return;
    const auto n = static_cast<int>(std::clamp(std::ceil(std::abs(sweep) * (kSides / (2*kPi))), 1.0f, 256.0f));
    Point p = center + around(u, v, start);
    for (int i = 1; i <= n; ++i) {
        const Point q = center + around(u, v, start + sweep * (static_cast<float>(i) / static_cast<float>(n)));
        if (fill == GizmoFill::Wire) line(p, q);
        else triangle(center, p, q);
        p = q;
    }
}

bool GizmoWriter::mesh(std::span<const Point> vertices, std::span<const std::uint32_t> indices, GizmoFill fill) noexcept {
    if (indices.size() % 3 != 0 || std::any_of(indices.begin(), indices.end(), [&](auto i) { return i >= vertices.size(); })) return false;
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        const Point a = vertices[indices[i]], b = vertices[indices[i+1]], c = vertices[indices[i+2]];
        if (fill == GizmoFill::Wire) { line(a, b); line(b, c); line(c, a); }
        else triangle(a, b, c);
    }
    return true;
}
}  // namespace jage::editor
