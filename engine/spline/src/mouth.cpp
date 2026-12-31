// River mouths and joins (manual 36, "Mouths and joins").
#include "jage/spline/mouth.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace jage::spline {
namespace {
struct Flat { double x = 0, z = 0; };
double length_of(Flat v) noexcept { return std::sqrt(v.x * v.x + v.z * v.z); }
Flat unit(Flat v) noexcept { const double l = length_of(v); return l > 1e-12 ? Flat{v.x / l, v.z / l} : Flat{}; }
double square(double x, double z, const Vec3d& p) noexcept { return (p.x - x) * (p.x - x) + (p.z - z) * (p.z - z); }

bool check(const Curve& river, double width, std::string& error) {
    if (river.empty() || river.points().size() < 2) { error = "the river has no length"; return false; }
    if (river.closed()) { error = "a closed spline has no end"; return false; }
    if (!(width > 0) || !std::isfinite(width)) { error = "the river has no width at its end"; return false; }
    return true;
}
// The end's banks across the river, and its bank lines on a straight edge through the end along `edge`.
bool banks(const Curve& river, double width, const Vec3d& end, MouthEnd& out, Flat& across, std::string& error) {
    const Curve ended = with_end(river, end);
    if (ended.empty()) { error = "the river has no length up to the water it ends in"; return false; }
    const Vec3d t = ended.evaluate(ended.length()).tangent;
    const Flat d = unit({t.x, t.z});
    if (length_of(d) < 0.5) { error = "the river falls straight down at its end"; return false; }
    across = {-d.z, d.x};
    out.level = end.y;
    out.end = end;
    out.downstream = {d.x, 0, d.z};
    out.left = {end.x - across.x * width / 2, end.y, end.z - across.z * width / 2};
    out.right = {end.x + across.x * width / 2, end.y, end.z + across.z * width / 2};
    return true;
}
// Metres along an edge from the end to the right bank line, signed; a river almost along the edge is cut at five times its width.
double along_edge(const MouthEnd& m, Flat across, Flat edge, double width) noexcept {
    const double cross = std::fabs(m.downstream.x * edge.z - m.downstream.z * edge.x);
    return (across.x * edge.x + across.z * edge.z < 0 ? -1.0 : 1.0) * width / 2 / std::max(cross, 0.2);
}
}  // namespace

Curve with_end(const Curve& river, const Vec3d& end) {
    std::vector<Vec3d> points(river.points().begin(), river.points().end());
    if (points.empty()) return {};
    points.back() = end;
    return Curve::build(points, false, river.tension(), river.samples_per_segment());
}

double nearest_distance(const Curve& curve, double x, double z) {
    const double length = curve.length();
    const std::size_t n = static_cast<std::size_t>(std::clamp(std::ceil(length), 16.0, 65536.0));
    const double step = length / static_cast<double>(n);
    double best = 1e300, at = 0;
    for (std::size_t i = 0; i <= n;) {
        const double d = length * static_cast<double>(i) / static_cast<double>(n), s = square(x, z, curve.evaluate(d).position);
        if (s < best) { best = s; at = d; }
        // no place comes nearer faster than the metres along the curve; half of them leaves room for the arc table's error
        const double spare = (std::sqrt(s) - std::sqrt(best)) / 2;
        i += spare > step ? static_cast<std::size_t>(spare / step) : 1;
    }
    double lo = std::max(0.0, at - step), hi = std::min(length, at + step);
    for (int i = 0; i < 60; ++i) {
        const double a = lo + (hi - lo) / 3, b = hi - (hi - lo) / 3;
        if (square(x, z, curve.evaluate(a).position) <= square(x, z, curve.evaluate(b).position)) hi = b; else lo = a;
    }
    return (lo + hi) / 2;
}

bool river_mouth(const Curve& river, double width, const Curve& target, const SplineSweep& target_sweep, MouthEnd& out, std::string& error) {
    if (!check(river, width, error)) return false;
    if (target.empty()) { error = "the river it ends in has no length"; return false; }
    const Vec3d last = river.points().back(), before = river.points()[river.points().size() - 2];
    const double at = nearest_distance(target, last.x, last.z);
    const auto lateral = [&](double d) { const Vec3d t = target.evaluate(d).tangent; const Flat f = unit({t.x, t.z}); return Flat{-f.z, f.x}; };
    // the side the river comes from
    const Flat here = lateral(at);
    const Vec3d middle = target.evaluate(at).position;
    if (length_of(here) < 0.5) { error = "the river it ends in falls straight down there"; return false; }
    const double side = (before.x - middle.x) * here.x + (before.z - middle.z) * here.z < 0 ? -1 : 1;
    const auto edge = [&](double d) {
        d = std::clamp(d, 0.0, target.length());
        const Vec3d c = target.evaluate(d).position;
        const Flat l = lateral(d);
        const double half = (target_sweep.widths.empty() ? profile_span(sweep_params(target_sweep)) : sweep_width_at(target, target_sweep, d)) / 2 * side;
        return Vec3d{c.x + l.x * half, middle.y, c.z + l.z * half};
    };
    Flat across;
    if (!banks(river, width, edge(at), out, across, error)) return false;
    const double span = along_edge(out, across, {here.z, -here.x}, width);
    out.edge_left = edge(at - span);
    out.edge_right = edge(at + span);
    return true;
}

static bool join_lake(const Curve& river, double width, std::span<const LakeEdge> edges, bool inside_before, bool inside_last, bool shaped, MouthEnd& out, std::string& error) {
    const Vec3d last = river.points().back(), before = river.points()[river.points().size() - 2];
    if (inside_before) { error = "more than the river's last point lies in the lake: remove the points beyond its edge"; return false; }
    // the way in from the point before, or the nearest place of the edge
    double best = 1e300;
    Vec3d end{};
    Flat along{};
    for (const auto& [a, b] : edges) {
        const Flat e{b.x - a.x, b.z - a.z}, w{last.x - before.x, last.z - before.z};
        const double den = w.x * e.z - w.z * e.x, side = length_of(e);
        if (!(side > 1e-9)) continue;
        double t = ((last.x - a.x) * e.x + (last.z - a.z) * e.z) / (side * side), key;
        if (inside_last) {
            if (std::fabs(den) <= 1e-12) continue;
            const double s = ((a.x - before.x) * e.z - (a.z - before.z) * e.x) / den;
            t = ((a.x - before.x) * w.z - (a.z - before.z) * w.x) / den;
            if (s < 0 || s > 1 || t < 0 || t > 1) continue;
            key = s;
        } else {
            t = std::clamp(t, 0.0, 1.0);
            key = square(last.x, last.z, {a.x + e.x * t, 0, a.z + e.z * t});
        }
        if (key < best) { best = key; end = {a.x + e.x * t, a.y + (b.y - a.y) * t, a.z + e.z * t}; along = unit(e); }
    }
    if (best >= 1e300) { error = "the river does not reach the lake's edge"; return false; }
    Flat across;
    if (!banks(river, width, end, out, across, error)) return false;
    const double span = along_edge(out, across, along, width);
    out.edge_left = {end.x - along.x * span, end.y, end.z - along.z * span};
    out.edge_right = {end.x + along.x * span, end.y, end.z + along.z * span};
    if (shaped) {
        const auto join = [&](Vec3d bank, Vec3d& point) {
            double nearest = width * 5;
            for (const auto& [a, b] : edges) {
                const double dx = b.x - a.x, dz = b.z - a.z;
                const double den = out.downstream.x * dz - out.downstream.z * dx;
                if (std::fabs(den) <= 1e-12) continue;
                const double u = ((a.x - bank.x) * out.downstream.z - (a.z - bank.z) * out.downstream.x) / den;
                if (u < 0 || u > 1) continue;
                const Vec3d candidate{a.x + u * dx, end.y, a.z + u * dz};
                const double d = std::sqrt(square(bank.x, bank.z, candidate));
                if (d < nearest) { nearest = d; point = candidate; }
            }
        };
        join(out.left, out.edge_left);
        join(out.right, out.edge_right);
    }
    return true;
}

bool lake_mouth(const Curve& river, double width, std::span<const Vec3d, 4> sheet, MouthEnd& out, std::string& error) {
    if (!check(river, width, error)) return false;
    const Vec3d last = river.points().back(), before = river.points()[river.points().size() - 2];
    double area = 0;
    for (std::size_t i = 0; i < 4; ++i) { const Vec3d &a = sheet[i], &b = sheet[(i + 1) % 4]; area += a.x * b.z - b.x * a.z; }
    if (!(std::fabs(area) > 1e-9)) { error = "the lake has no surface"; return false; }
    const auto inside = [&](const Vec3d& p) {
        for (std::size_t i = 0; i < 4; ++i) {
            const Vec3d &a = sheet[i], &b = sheet[(i + 1) % 4];
            if (((b.x - a.x) * (p.z - a.z) - (b.z - a.z) * (p.x - a.x)) * area < 0) return false;
        }
        return true;
    };
    const LakeEdge edges[] = {{sheet[0], sheet[1]}, {sheet[1], sheet[2]}, {sheet[2], sheet[3]}, {sheet[3], sheet[0]}};
    return join_lake(river, width, edges, inside(before), inside(last), false, out, error);
}

bool lake_mouth(const Curve& river, double width, std::span<const LakeEdge> edges, MouthEnd& out, std::string& error) {
    if (!check(river, width, error)) return false;
    const auto inside = [&](Vec3d p) {
        bool wet = false;
        for (const auto& [a, b] : edges) {
            const double side = (b.x - a.x) * (p.z - a.z) - (b.z - a.z) * (p.x - a.x);
            if (side == 0 && p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) && p.z >= std::min(a.z, b.z) && p.z <= std::max(a.z, b.z)) return true;
            if ((a.z > p.z) != (b.z > p.z) && (side > 0) == (b.z > a.z)) wet = !wet;
        }
        return wet;
    };
    return join_lake(river, width, edges, inside(river.points()[river.points().size() - 2]), inside(river.points().back()), true, out, error);
}

bool sea_mouth(const Curve& river, double width, double level, MouthEnd& out, std::string& error) {
    if (!check(river, width, error)) return false;
    Vec3d end = river.points().back();
    end.y = level;
    Flat across;
    if (!banks(river, width, end, out, across, error)) return false;
    out.edge_left = out.left;
    out.edge_right = out.right;
    return true;
}

}  // namespace jage::spline
