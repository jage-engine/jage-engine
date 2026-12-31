// Sweeps: a cross-section extruded along the rotation-minimising frames, with metre-accurate UVs and the dirty-range rebuild (manual 36, "Sweeps").
#include <algorithm>
#include <cmath>

#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::spline {
namespace {

using namespace detail;
namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979323846;

struct EVertex {
    double x = 0, y = 0;     // position in the section plane
    double nx = 0, ny = 1;   // unit normal
    double tx = 1, ty = 0;   // unit direction of increasing U
    double u = 0;            // metres along the profile
    std::uint32_t at = 0;    // its place in the profile's cumulative lengths, for a ring with a scaled profile
};
struct Expanded {
    std::vector<EVertex> vertices;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> segments;
    double perimeter = 0;
    bool flip = false;       // the winding that faces the vertex normals is the reverse one (a closed profile authored counter-clockwise)
    bool ccw = false;
    std::vector<std::pair<double, double>> loop;  // caps: the corner positions in order
    std::vector<std::pair<double, double>> points;  // the profile, the closing copy of point 0 last on a closed one
    double span = 0;                                // the profile's x extent
};

std::vector<Vec2> effective_profile(const SweepParams& p, bool& closed) {
    if (!p.profile.empty()) {
        closed = p.closed;
        return p.profile;
    }
    closed = false;
    const float h = static_cast<float>(kFlatRibbonWidth / 2);
    return {Vec2{-h, 0}, Vec2{h, 0}};
}

// Authored points to ring vertices: smooth corners share one vertex with the averaged normal, creased corners and the ends of an open profile get one per segment.
Expanded expand_profile(const SweepParams& params) {
    Expanded e;
    bool closed = false;
    const std::vector<Vec2> pts = effective_profile(params, closed);
    const std::size_t n = pts.size();
    const std::size_t seg_count = closed ? n : n - 1;
    if (n < 2 || seg_count < 1) return e;
    std::vector<double> u_at(1, 0.0);
    std::vector<double> dx(seg_count), dy(seg_count);
    double area = 0;
    for (std::size_t s = 0; s < seg_count; ++s) {
        const Vec2 a = pts[s], b = pts[(s + 1) % n];
        const double ex = static_cast<double>(b.x) - static_cast<double>(a.x), ey = static_cast<double>(b.y) - static_cast<double>(a.y);
        const double len = std::sqrt(ex * ex + ey * ey);
        u_at.push_back(u_at[s] + len);
        dx[s] = len > 1e-12 ? ex / len : 1;
        dy[s] = len > 1e-12 ? ey / len : 0;
        area += static_cast<double>(a.x) * static_cast<double>(b.y) - static_cast<double>(b.x) * static_cast<double>(a.y);
    }
    e.perimeter = u_at[seg_count];
    for (std::size_t k = 0; k <= seg_count; ++k) e.points.push_back({static_cast<double>(pts[k % n].x), static_cast<double>(pts[k % n].y)});
    e.span = profile_span(params);
    e.ccw = closed && area > 0;
    e.flip = e.ccw;
    // an open profile faces the left of its travel (authored left to right it faces up); a closed one faces outward, which is the right of a counter-clockwise walk
    const double side = e.ccw ? -1.0 : 1.0;
    auto seg_normal = [&](std::size_t s) { return std::pair<double, double>{-dy[s] * side, dx[s] * side}; };
    const double cos_crease = dm::cos(std::clamp(params.crease_angle, 0.0, 180.0) * kPi / 180.0);
    std::vector<std::uint32_t> idx_prev(n, 0), idx_next(n, 0);
    for (std::size_t p = 0; p < n; ++p) {
        const bool has_prev = closed ? true : p > 0, has_next = closed ? true : p + 1 < n;
        const std::size_t prev_seg = closed ? (p + seg_count - 1) % seg_count : p - 1, next_seg = closed ? p % seg_count : p;
        const double x = static_cast<double>(pts[p].x), y = static_cast<double>(pts[p].y);
        const bool wraps = closed && p == 0;  // the closing copy of point 0 ends the loop at u = perimeter
        const bool smooth = has_prev && has_next && dx[prev_seg] * dx[next_seg] + dy[prev_seg] * dy[next_seg] >= cos_crease;
        auto push = [&](std::pair<double, double> nrm, double tx, double ty, double u) {
            EVertex v;
            v.x = x; v.y = y; v.nx = nrm.first; v.ny = nrm.second; v.tx = tx; v.ty = ty; v.u = u;
            v.at = static_cast<std::uint32_t>(u == e.perimeter && wraps ? seg_count : p);
            e.vertices.push_back(v);
            return static_cast<std::uint32_t>(e.vertices.size() - 1);
        };
        if (smooth) {
            const auto a = seg_normal(prev_seg), b = seg_normal(next_seg);
            double mx = a.first + b.first, my = a.second + b.second;
            double len = std::sqrt(mx * mx + my * my);
            const std::pair<double, double> nrm = len > 1e-12 ? std::pair<double, double>{mx / len, my / len} : a;
            double tx = dx[prev_seg] + dx[next_seg], ty = dy[prev_seg] + dy[next_seg];
            len = std::sqrt(tx * tx + ty * ty);
            if (len > 1e-12) { tx /= len; ty /= len; } else { tx = dx[next_seg]; ty = dy[next_seg]; }
            if (wraps) idx_prev[p] = push(nrm, tx, ty, e.perimeter);
            idx_next[p] = push(nrm, tx, ty, wraps ? 0.0 : u_at[p]);
            if (!wraps) idx_prev[p] = idx_next[p];
            continue;
        }
        if (has_prev) idx_prev[p] = push(seg_normal(prev_seg), dx[prev_seg], dy[prev_seg], wraps ? e.perimeter : u_at[p]);
        if (has_next) idx_next[p] = push(seg_normal(next_seg), dx[next_seg], dy[next_seg], u_at[p]);
    }
    for (std::size_t s = 0; s < seg_count; ++s) e.segments.push_back({idx_next[s], idx_prev[(s + 1) % n]});
    for (const auto& [a, b] : e.segments) {
        (void)b;
        e.loop.push_back({e.vertices[a].x, e.vertices[a].y});
    }
    return e;
}

// A ring whose profile x is scaled by `scale`: normals and tangents through the scale, U the metres along the scaled profile.
void write_scaled_ring(SweepMesh& m, const Expanded& ex, const Frame& f, std::uint32_t ring, const SweepParams& p, double scale) {
    const std::uint32_t stride = static_cast<std::uint32_t>(ex.vertices.size());
    const double v = f.distance / (p.v_scale != 0 ? p.v_scale : 1.0);
    const double us = p.u_scale != 0 ? p.u_scale : 1.0;
    std::vector<double> u_at(ex.points.size(), 0.0);
    for (std::size_t k = 1; k < ex.points.size(); ++k) {
        const double dx = (ex.points[k].first - ex.points[k - 1].first) * scale, dy = ex.points[k].second - ex.points[k - 1].second;
        u_at[k] = u_at[k - 1] + std::sqrt(dx * dx + dy * dy);
    }
    auto unit = [](double x, double y, double fx, double fy) {
        const double len = std::sqrt(x * x + y * y);
        return len > 1e-12 ? std::pair<double, double>{x / len, y / len} : std::pair<double, double>{fx, fy};
    };
    for (std::uint32_t i = 0; i < stride; ++i) {
        const EVertex& e = ex.vertices[i];
        const std::size_t o = static_cast<std::size_t>(ring) * stride + i;
        const auto [nx, ny] = unit(e.nx, e.ny * scale, e.nx, e.ny);
        const auto [tx, ty] = unit(e.tx * scale, e.ty, e.tx, e.ty);
        const Vec3d pos = f.position + f.binormal * (e.x * scale) + f.normal * e.y;
        const Vec3d nrm = f.binormal * nx + f.normal * ny;
        const Vec3d tan = f.binormal * tx + f.normal * ty;
        m.positions[o] = to_float(pos);
        m.normals[o] = to_float(nrm);
        m.tangents[o] = Vec4{static_cast<float>(tan.x), static_cast<float>(tan.y), static_cast<float>(tan.z), ex.flip ? -1.0f : 1.0f};
        m.downstream[o] = to_float(f.tangent);
        m.uvs[o] = Vec2{static_cast<float>(u_at[e.at] / us), static_cast<float>(v)};
    }
}

void write_ring_at(SweepMesh& m, const Expanded& ex, const Frame& f, std::uint32_t ring, const SweepParams& p) {
    if (!m.ring_widths.empty()) { write_scaled_ring(m, ex, f, ring, p, m.ring_widths[ring] / ex.span); return; }
    const std::uint32_t stride = static_cast<std::uint32_t>(ex.vertices.size());
    const double v = f.distance / (p.v_scale != 0 ? p.v_scale : 1.0);
    const double us = p.u_scale != 0 ? p.u_scale : 1.0;
    for (std::uint32_t i = 0; i < stride; ++i) {
        const EVertex& e = ex.vertices[i];
        const std::size_t o = static_cast<std::size_t>(ring) * stride + i;
        const Vec3d pos = f.position + f.binormal * e.x + f.normal * e.y;
        const Vec3d nrm = f.binormal * e.nx + f.normal * e.ny;
        const Vec3d tan = f.binormal * e.tx + f.normal * e.ty;
        m.positions[o] = to_float(pos);
        m.normals[o] = to_float(nrm);
        m.tangents[o] = Vec4{static_cast<float>(tan.x), static_cast<float>(tan.y), static_cast<float>(tan.z), ex.flip ? -1.0f : 1.0f};
        m.downstream[o] = to_float(f.tangent);
        m.uvs[o] = Vec2{static_cast<float>(e.u / us), static_cast<float>(v)};
    }
}

// A ring with its roll: the frame turned about the tangent before the section is laid into it.
void write_ring(SweepMesh& m, const Expanded& ex, const Frame& f, std::uint32_t ring, const SweepParams& p) {
    if (m.ring_rolls.empty() || m.ring_rolls[ring] == 0) { write_ring_at(m, ex, f, ring, p); return; }
    write_ring_at(m, ex, rolled(f, m.ring_rolls[ring]), ring, p);
}

// Ear clipping of the simple polygon of the profile corners: triangles in the polygon's own winding, so a concave section (a rail) is capped without overlap.
std::vector<std::uint32_t> triangulate(const std::vector<std::pair<double, double>>& loop) {
    const std::size_t n = loop.size();
    std::vector<std::uint32_t> out;
    double area = 0;
    for (std::size_t i = 0; i < n; ++i) area += loop[i].first * loop[(i + 1) % n].second - loop[(i + 1) % n].first * loop[i].second;
    const double sign = area >= 0 ? 1.0 : -1.0;
    auto turn = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        return ((loop[b].first - loop[a].first) * (loop[c].second - loop[b].second) - (loop[b].second - loop[a].second) * (loop[c].first - loop[b].first)) * sign;
    };
    std::vector<std::uint32_t> idx(n);
    for (std::size_t i = 0; i < n; ++i) idx[i] = static_cast<std::uint32_t>(i);
    while (idx.size() > 3) {
        bool clipped = false;
        const std::size_t m = idx.size();
        for (std::size_t i = 0; i < m && !clipped; ++i) {
            const std::uint32_t a = idx[(i + m - 1) % m], b = idx[i], c = idx[(i + 1) % m];
            if (!(turn(a, b, c) > 1e-12)) continue;
            bool empty = true;
            for (std::size_t k = 0; k < m && empty; ++k) {
                const std::uint32_t q = idx[k];
                if (q == a || q == b || q == c) continue;
                empty = !(turn(a, b, q) >= 0 && turn(b, c, q) >= 0 && turn(c, a, q) >= 0);
            }
            if (!empty) continue;
            out.insert(out.end(), {a, b, c});
            idx.erase(idx.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
        }
        if (!clipped) break;  // a degenerate polygon: the rest as a fan
    }
    for (std::size_t i = 1; i + 1 < idx.size(); ++i) out.insert(out.end(), {idx[0], idx[i], idx[i + 1]});
    return out;
}

void write_caps(SweepMesh& m, const Expanded& ex, const std::vector<Frame>& frames, const SweepParams& p, std::vector<std::uint32_t>& indices) {
    const std::size_t corners = ex.loop.size();
    if (corners < 3) return;
    const std::vector<std::uint32_t> fan = triangulate(ex.loop);
    const double us = p.u_scale != 0 ? p.u_scale : 1.0;
    for (int cap = 0; cap < 2; ++cap) {
        const std::size_t end = cap == 0 ? 0 : frames.size() - 1;
        const Frame f = m.ring_rolls.empty() ? frames[end] : rolled(frames[end], m.ring_rolls[end]);
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        const double facing = cap == 0 ? -1.0 : 1.0;
        const double scale = m.ring_widths.empty() ? 1.0 : (cap == 0 ? m.ring_widths.front() : m.ring_widths.back()) / ex.span;
        for (const auto& [authored_x, y] : ex.loop) {
            const double x = m.ring_widths.empty() ? authored_x : authored_x * scale;
            m.positions.push_back(to_float(f.position + f.binormal * x + f.normal * y));
            m.normals.push_back(to_float(f.tangent * facing));
            m.tangents.push_back(Vec4{static_cast<float>(f.binormal.x), static_cast<float>(f.binormal.y), static_cast<float>(f.binormal.z), 1.0f});
            m.downstream.push_back(to_float(f.tangent));
            m.uvs.push_back(Vec2{static_cast<float>(x / us), static_cast<float>(y / us)});
        }
        // a counter-clockwise loop in (right, up) faces backwards along the tangent: the start cap keeps the polygon's order, the end cap reverses it
        const bool keep = (cap == 0) == ex.ccw;
        for (std::size_t t = 0; t + 2 < fan.size(); t += 3) {
            indices.push_back(base + fan[t]);
            indices.push_back(base + (keep ? fan[t + 1] : fan[t + 2]));
            indices.push_back(base + (keep ? fan[t + 2] : fan[t + 1]));
        }
    }
}

void write_indices(SweepMesh& m, const Expanded& ex, std::uint32_t rings) {
    const std::uint32_t stride = static_cast<std::uint32_t>(ex.vertices.size());
    m.indices.reserve(static_cast<std::size_t>(ex.segments.size()) * (rings - 1) * 6);
    for (std::uint32_t r = 0; r + 1 < rings; ++r) {
        const std::uint32_t base0 = r * stride, base1 = (r + 1) * stride;
        for (const auto& [a, b] : ex.segments) {
            const std::uint32_t v00 = base0 + a, v01 = base0 + b, v10 = base1 + a, v11 = base1 + b;
            if (ex.flip) { m.indices.insert(m.indices.end(), {v00, v11, v01, v00, v10, v11}); }
            else { m.indices.insert(m.indices.end(), {v00, v01, v11, v00, v11, v10}); }
        }
    }
}

bool same(const Frame& a, const Frame& b) noexcept {
    return a.distance == b.distance && a.position.x == b.position.x && a.position.y == b.position.y && a.position.z == b.position.z && a.tangent.x == b.tangent.x && a.tangent.y == b.tangent.y && a.tangent.z == b.tangent.z
           && a.normal.x == b.normal.x && a.normal.y == b.normal.y && a.normal.z == b.normal.z;
}

bool spans_whole(const Curve& curve, const std::vector<double>& distances) noexcept { return curve.closed() && !distances.empty() && distances.front() == 0 && distances.back() == curve.length(); }

// Widths apply when there are some and the profile has an x extent to scale.
bool scales(const SweepParams& p) { return !p.widths.empty() && profile_span(p) > 0; }

std::vector<double> rolls_at(const Curve& curve, const SweepParams& p, const std::vector<double>& distances) {
    std::vector<double> out;
    if (p.rolls.empty()) return out;
    out.reserve(distances.size());
    for (const double d : distances) out.push_back(sweep_roll_at(curve, p, d));
    return out;
}

std::vector<double> widths_at(const Curve& curve, const SweepParams& p, const std::vector<double>& distances) {
    std::vector<double> out;
    if (!scales(p)) return out;
    out.reserve(distances.size());
    for (const double d : distances) out.push_back(sweep_width_at(curve, p, d));
    return out;
}

}  // namespace

SweepParams sweep_params(const SplineSweep& s) {
    SweepParams p;
    p.profile.assign(s.profile.begin(), s.profile.end());
    p.closed = s.profile_closed;
    p.step = static_cast<double>(s.step);
    p.u_scale = static_cast<double>(s.u_scale);
    p.v_scale = static_cast<double>(s.v_scale);
    p.start = static_cast<double>(s.start);
    p.end = static_cast<double>(s.end);
    p.crease_angle = static_cast<double>(s.crease_angle);
    p.caps = s.caps;
    for (const float w : s.widths) p.widths.push_back(static_cast<double>(w));
    for (const float r : s.rolls) p.rolls.push_back(static_cast<double>(r));
    return p;
}

double profile_span(const SweepParams& params) {
    bool closed = false;
    const std::vector<Vec2> pts = effective_profile(params, closed);
    if (pts.empty()) return 0;
    double lo = static_cast<double>(pts[0].x), hi = lo;
    for (const Vec2& v : pts) { lo = std::min(lo, static_cast<double>(v.x)); hi = std::max(hi, static_cast<double>(v.x)); }
    return hi - lo;
}

namespace {
template <class List> double width_at(const Curve& curve, const List& widths, double distance) {
    const std::size_t n = curve.points().size();
    if (widths.empty() || n == 0) return 0;
    // a list shorter than the points holds its last width; extra widths are ignored (spline.info names both)
    auto width = [&](std::size_t i) { return static_cast<double>(widths[std::min(i, widths.size() - 1)]); };
    const std::size_t knots = curve.closed() ? n + 1 : n;
    double prev_d = curve.distance_at_segment(0), prev_w = width(0);
    if (!(distance > prev_d)) return prev_w;
    for (std::size_t k = 1; k < knots; ++k) {
        const double d = k < n ? curve.distance_at_segment(k) : curve.length();
        const double w = width(k % n);
        if (distance <= d) {
            const double span = d - prev_d;
            return span > 0 ? prev_w + (w - prev_w) * ((distance - prev_d) / span) : w;
        }
        prev_d = d;
        prev_w = w;
    }
    return prev_w;
}
}  // namespace

double sweep_width_at(const Curve& curve, const SweepParams& params, double distance) { return width_at(curve, params.widths, distance); }
double sweep_width_at(const Curve& curve, const SplineSweep& sweep, double distance) { return width_at(curve, sweep.widths, distance); }
double sweep_roll_at(const Curve& curve, const SweepParams& params, double distance) { return width_at(curve, params.rolls, distance); }
double sweep_roll_at(const Curve& curve, const SplineSweep& sweep, double distance) { return width_at(curve, sweep.rolls, distance); }

Frame rolled(const Frame& f, double degrees) noexcept {
    double sn = 0, cs = 1;
    dm::sincos(degrees * (3.141592653589793 / 180.0), sn, cs);
    Frame g = f;
    g.binormal = f.binormal * cs + f.normal * sn;
    g.normal = f.normal * cs - f.binormal * sn;
    return g;
}

std::vector<double> sweep_ring_distances(const Curve& curve, const SweepParams& params) {
    std::vector<double> d = ring_distances(curve, params.step, params.start, params.end);
    if ((!scales(params) && params.rolls.empty()) || d.size() < 2 || d.size() > kMaxSweepRings) return d;
    const std::size_t n = curve.points().size();
    std::vector<double> knots;
    for (std::size_t k = 0; k < n && k < curve.segment_count(); ++k) knots.push_back(curve.distance_at_segment(k));
    const double lo = d.front(), hi = d.back();
    for (const double c : knots) {
        if (!(c > lo) || !(c < hi)) continue;
        const auto it = std::lower_bound(d.begin(), d.end(), c);
        const bool near = (it != d.end() && *it - c < 1e-6) || (it != d.begin() && c - *(it - 1) < 1e-6);
        if (!near) d.insert(it, c);
    }
    return d;
}

bool profile_preset(std::string_view name, std::vector<Vec2>& points, bool& closed) {
    points.clear();
    closed = false;
    if (name == "river") { points = {Vec2{-2, 0}, Vec2{2, 0}}; return true; }
    if (name == "road") { points = {Vec2{-4.5f, -0.2f}, Vec2{-4, 0}, Vec2{4, 0}, Vec2{4.5f, -0.2f}}; return true; }
    if (name == "pipe") {
        closed = true;
        for (int i = 0; i < 16; ++i) {
            const double a = 2 * kPi * static_cast<double>(i) / 16.0;
            points.push_back(Vec2{static_cast<float>(0.5 * dm::cos(a)), static_cast<float>(0.5 * dm::sin(a))});
        }
        return true;
    }
    if (name == "rail") {
        closed = true;
        // a flat-bottom rail of 172 mm: foot, web and head, counter-clockwise
        points = {Vec2{-0.075f, 0}, Vec2{0.075f, 0}, Vec2{0.075f, 0.015f}, Vec2{0.0125f, 0.03f}, Vec2{0.0125f, 0.13f}, Vec2{0.04f, 0.14f}, Vec2{0.04f, 0.172f},
                  Vec2{-0.04f, 0.172f}, Vec2{-0.04f, 0.14f}, Vec2{-0.0125f, 0.13f}, Vec2{-0.0125f, 0.03f}, Vec2{-0.075f, 0.015f}};
        return true;
    }
    return false;
}

std::vector<Validation> validate_sweep(const Curve& curve, const SweepParams& p) {
    std::vector<Validation> out;
    if (curve.empty()) {
        out.push_back({"spline-empty", "SplineSweep: the spline has zero length (fewer than two points, or all points coincide), so there is nothing to sweep along."});
        return out;
    }
    const Expanded ex = expand_profile(p);
    bool closed = false;
    const std::vector<Vec2> pts = effective_profile(p, closed);
    if (pts.size() < 2) out.push_back({"profile-degenerate", format("SplineSweep: the profile has %zu point(s) and a sweep needs at least 2.", pts.size())});
    else if (!(ex.perimeter > 0)) out.push_back({"profile-degenerate", "SplineSweep: every profile point sits at the same place, so the section has no width and the sweep would be a zero-area sliver."});
    if (!(p.step > 0)) out.push_back({"step-not-positive", format("SplineSweep: step is %g m and the ring spacing must be greater than 0.", p.step)});
    const double from = std::clamp(p.start, 0.0, curve.length());
    const double to = std::clamp(p.end > p.start ? p.end : curve.length(), from, curve.length());
    if (!(to > from)) out.push_back({"window-empty", format("SplineSweep: the window [%g, %g] m is empty on a %.2f m spline; set end beyond start, or leave end at 0 to run to the end.", p.start, p.end, curve.length())});
    if (p.caps && !closed) out.push_back({"caps-need-closed-profile", "SplineSweep: caps are on but the profile is open, so there is no closed loop to cap; close the profile or turn caps off."});
    if (!p.widths.empty()) {
        const std::size_t n = curve.points().size();
        if (p.widths.size() != n) out.push_back({"widths-count", format("SplineSweep: widths has %zu value(s) and the spline %zu control point(s); give one width per point, or none.", p.widths.size(), n)});
        for (std::size_t i = 0; i < p.widths.size(); ++i)
            if (!(p.widths[i] > 0) || !std::isfinite(p.widths[i])) { out.push_back({"width-not-positive", format("SplineSweep: widths[%zu] is %g m; a width is metres greater than 0.", i, p.widths[i])}); break; }
        if (!(profile_span(p) > 0)) out.push_back({"profile-no-width", "SplineSweep: widths are set but every profile point has the same x, so there is no width to scale; widen the profile or clear widths."});
    }
    if (!p.rolls.empty()) {
        const std::size_t n = curve.points().size();
        if (p.rolls.size() != n) out.push_back({"rolls-count", format("SplineSweep: rolls has %zu value(s) and the spline %zu control point(s); give one roll per point, or none.", p.rolls.size(), n)});
        for (std::size_t i = 0; i < p.rolls.size(); ++i)
            if (!std::isfinite(p.rolls[i]) || std::fabs(p.rolls[i]) > 180) { out.push_back({"roll-out-of-range", format("SplineSweep: rolls[%zu] is %g degrees; a roll is -180 to 180 degrees.", i, p.rolls[i])}); break; }
    }
    if (p.step > 0 && to > from) {
        const double rings = std::floor((to - from) / p.step) + 2;
        if (rings > static_cast<double>(kMaxSweepRings)) out.push_back({"ring-budget-exceeded", format("SplineSweep: a %.1f m window at a %g m step needs %.0f rings, over the %u budget; raise the step or shorten the window.", to - from, p.step, rings, kMaxSweepRings)});
    }
    return out;
}

std::uint64_t SweepMesh::hash() const noexcept {
    std::uint64_t h = 0;
    h = core::xxh64(positions.data(), positions.size() * sizeof(Vec3), h);
    h = core::xxh64(normals.data(), normals.size() * sizeof(Vec3), h);
    h = core::xxh64(tangents.data(), tangents.size() * sizeof(Vec4), h);
    h = core::xxh64(uvs.data(), uvs.size() * sizeof(Vec2), h);
    h = core::xxh64(indices.data(), indices.size() * sizeof(std::uint32_t), h);
    return h;
}

namespace {
// the rings of `m.frames` and the quads between them
void write_body(SweepMesh& m, const Expanded& ex, const Curve& curve, const SweepParams& p, const std::vector<double>& distances) {
    const std::uint32_t stride = static_cast<std::uint32_t>(ex.vertices.size()), rings = static_cast<std::uint32_t>(distances.size());
    m.ring_stride = stride;
    m.ring_count = rings;
    m.ring_distances = distances;
    m.ring_widths = widths_at(curve, p, distances);
    m.ring_rolls = rolls_at(curve, p, distances);
    m.body_vertices = stride * rings;
    const std::size_t body = m.body_vertices;
    m.positions.resize(body);
    m.normals.resize(body);
    m.downstream.resize(body);
    m.tangents.resize(body);
    m.uvs.resize(body);
    for (std::uint32_t r = 0; r < rings; ++r) write_ring(m, ex, m.frames[r], r, p);
    write_indices(m, ex, rings);
}
}  // namespace

SweepMesh sweep_mesh(const Curve& curve, const SweepParams& p) {
    JAGE_PROFILE_ZONE("spline.sweep", "spline");
    SweepMesh m;
    const std::vector<double> distances = sweep_ring_distances(curve, p);
    const Expanded ex = expand_profile(p);
    if (distances.size() < 2 || ex.vertices.empty() || ex.segments.empty()) return m;
    FrameOptions fo;
    fo.close_seam = spans_whole(curve, distances);
    m.frames = build_frames(curve, distances, fo);
    write_body(m, ex, curve, p, distances);
    bool closed = false;
    (void)effective_profile(p, closed);
    if (p.caps && closed) write_caps(m, ex, m.frames, p, m.indices);
    return m;
}

SweepMesh sweep_rings(const Curve& curve, const SweepParams& p, std::span<const Frame> frames) {
    SweepMesh m;
    const Expanded ex = expand_profile(p);
    if (frames.size() < 2 || ex.vertices.empty() || ex.segments.empty()) return m;
    m.frames.assign(frames.begin(), frames.end());
    std::vector<double> distances;
    distances.reserve(frames.size());
    for (const Frame& f : frames) distances.push_back(f.distance);
    write_body(m, ex, curve, p, distances);
    return m;
}

std::pair<double, double> point_window(const Curve& curve, std::size_t index) {
    if (curve.closed() || curve.segment_count() == 0) return {0.0, curve.length()};
    const std::size_t first = index >= 2 ? index - 2 : 0;
    const std::size_t last = std::min(curve.segment_count() - 1, index + 1);
    if (first > last) return {0.0, curve.length()};
    return {curve.distance_at_segment(first), curve.distance_at_segment(last + 1)};
}

SweepRebuild rebuild_sweep_range(const SweepMesh& previous, const Curve& curve, const SweepParams& p, double from, double to) {
    JAGE_PROFILE_ZONE("spline.sweep.rebuild", "spline");
    const std::vector<double> distances = sweep_ring_distances(curve, p);
    const Expanded ex = expand_profile(p);
    const std::uint32_t stride = static_cast<std::uint32_t>(ex.vertices.size());
    const std::uint32_t rings = static_cast<std::uint32_t>(distances.size());
    const std::vector<double> widths = widths_at(curve, p, distances);
    const std::vector<double> rolls = rolls_at(curve, p, distances);
    auto full = [&]() { SweepRebuild r; r.mesh = sweep_mesh(curve, p); r.rings_rebuilt = rings; r.full_rebuild = true; return r; };
    // a changed layout, a closed curve (its seam correction depends on every frame) or caps need the whole mesh
    if (stride == 0 || rings < 2 || previous.ring_stride != stride || previous.ring_count != rings || curve.closed() || p.caps || previous.ring_widths.size() != widths.size() || previous.ring_rolls.size() != rolls.size()) return full();
    const auto first_it = std::lower_bound(distances.begin(), distances.end(), from);
    if (first_it == distances.end()) { SweepRebuild r; r.mesh = previous; return r; }
    const std::uint32_t first = static_cast<std::uint32_t>(first_it - distances.begin());
    std::uint32_t last = first;
    for (std::uint32_t i = first; i < rings; ++i) if (distances[i] <= to) last = i;
    // outside the window nothing may differ: the ring distances (a changed length moves the last one) and the seed frame
    for (std::uint32_t i = 0; i < rings; ++i) if ((i < first || i > last) && distances[i] != previous.ring_distances[i]) return full();
    for (std::uint32_t i = 0; i < widths.size(); ++i) if ((i < first || i > last) && widths[i] != previous.ring_widths[i]) return full();
    for (std::uint32_t i = 0; i < rolls.size(); ++i) if ((i < first || i > last) && rolls[i] != previous.ring_rolls[i]) return full();
    const Frame* seed = first > 0 ? &previous.frames[first - 1] : nullptr;
    if (seed != nullptr) {
        const Curve::Sample at = curve.evaluate(distances[first - 1]);
        if (at.position.x != seed->position.x || at.position.y != seed->position.y || at.position.z != seed->position.z) return full();
    }
    // one ring past the window measures what the edit did downstream
    const std::uint32_t chain_end = std::min(rings, last + 2);
    const std::vector<double> chain(distances.begin() + static_cast<std::ptrdiff_t>(first), distances.begin() + static_cast<std::ptrdiff_t>(chain_end));
    FrameOptions fo;
    fo.seed = seed;
    fo.close_seam = false;
    const std::vector<Frame> frames = build_frames(curve, chain, fo);
    if (last + 1 < rings && !same(frames[last + 1 - first], previous.frames[last + 1])) return full();
    SweepRebuild r;
    r.mesh = previous;
    r.mesh.ring_widths = widths;
    r.mesh.ring_rolls = rolls;
    for (std::uint32_t i = first; i <= last; ++i) {
        r.mesh.frames[i] = frames[i - first];
        write_ring(r.mesh, ex, frames[i - first], i, p);
        ++r.rings_rebuilt;
    }
    return r;
}

}  // namespace jage::spline
