// Welded edges (manual 35, "Static seams"): the polytopes of static Box and Convex leaves and the stretches of their edges that another
// leaf continues. Float geometry under the tree's floating-point policy; sqrt is the only math function.
#include "jolt.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace jage::physics::detail {
namespace {

// The part of the segment p0 + u dv, u in [lo, hi], where n . x <= lim.
void clip(F3 n, float lim, F3 p0, F3 dv, float& lo, float& hi) {
    const float a = dot(n, p0), den = dot(n, dv);
    if (den > 0) hi = std::min(hi, (lim - a) / den);
    else if (den < 0) lo = std::max(lo, (lim - a) / den);
    else if (a > lim) hi = -1;
}

// How far below x along -a the leaf s stands in front of the buried face b.
float depth_at(const Polytope& s, F3 x, F3 a, F3 b) {
    const F3 probe = x + b * kWeldOn;
    float h = FLT_MAX;
    for (std::size_t k = 0; k < s.normals.size(); ++k) {
        const float m = dot(s.normals[k], a);
        if (m < 0) h = std::min(h, (s.d[k] - dot(s.normals[k], probe)) / -m);
    }
    return h;
}

void edges_of(const Polytope& t, const Polytope& s, const std::uint32_t* coplanar, std::vector<WeldInterval>& out) {
    for (const Polytope::Edge& e : t.edges)
        for (int role = 0; role < 2; ++role) {
            const std::uint8_t fa = role == 0 ? e.f0 : e.f1, fb = role == 0 ? e.f1 : e.f0;
            if (coplanar[fa] == 0) continue;
            const F3 a = t.normals[fa], b = t.normals[fb], p0 = t.points[e.p0], dv = t.points[e.p1] - p0;
            const F3 off = (b - a) * kWeldOn;
            float lo = 0, hi = 1;
            for (std::size_t k = 0; k < s.normals.size() && hi >= lo; ++k) {
                clip(s.normals[k], s.d[k] + kWeldOn, p0, dv, lo, hi);
                clip(s.normals[k], s.d[k] - dot(s.normals[k], off), p0, dv, lo, hi);
            }
            if (!(hi > lo)) continue;
            const float len = std::sqrt(dot(dv, dv));
            if (!(len > 0) || (hi - lo) * len < kWeldShortest) continue;
            const F3 x0 = p0 + dv * lo, x1 = p0 + dv * hi;
            const float h = std::min(depth_at(s, x0, a, b), depth_at(s, x1, a, b));
            if (!(h >= kWeldReach)) continue;
            out.push_back(WeldInterval{x0, dv * (1.0f / len), (hi - lo) * len, a, b, h});
        }
}

F3 f3(JPH::Vec3Arg v) noexcept { return {v.GetX(), v.GetY(), v.GetZ()}; }

struct D3 { double x = 0, y = 0, z = 0; };
D3 cross(D3 a, D3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
D3 rotate(const double* q, D3 v) noexcept {
    const D3 u{q[0], q[1], q[2]};
    const D3 c = cross(u, v);
    const D3 t{2 * c.x, 2 * c.y, 2 * c.z};
    const D3 c2 = cross(u, t);
    return {v.x + q[3] * t.x + c2.x, v.y + q[3] * t.y + c2.y, v.z + q[3] * t.z + c2.z};
}
D3 d3(F3 v) noexcept { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
F3 f3(D3 v) noexcept { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }

}  // namespace

void polytope_bounds(Polytope& p) {
    p.lo = {FLT_MAX, FLT_MAX, FLT_MAX};
    p.hi = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const F3& v : p.points) {
        p.lo = {std::min(p.lo.x, v.x), std::min(p.lo.y, v.y), std::min(p.lo.z, v.z)};
        p.hi = {std::max(p.hi.x, v.x), std::max(p.hi.y, v.y), std::max(p.hi.z, v.z)};
    }
}

void weld_pair(const Polytope& t, const Polytope& s, std::vector<WeldInterval>& out_t, std::vector<WeldInterval>& out_s) {
    // coplanar faces are decided once, at the middle of the two leaves' common bounds, for both directions
    const F3 c{(std::max(t.lo.x, s.lo.x) + std::min(t.hi.x, s.hi.x)) * 0.5f, (std::max(t.lo.y, s.lo.y) + std::min(t.hi.y, s.hi.y)) * 0.5f,
               (std::max(t.lo.z, s.lo.z) + std::min(t.hi.z, s.hi.z)) * 0.5f};
    std::uint32_t t_rows[kWeldMaxPlanes] = {}, s_rows[kWeldMaxPlanes] = {};
    bool any = false;
    for (std::size_t i = 0; i < t.normals.size(); ++i)
        for (std::size_t j = 0; j < s.normals.size(); ++j) {
            if (dot(t.normals[i], s.normals[j]) < kWeldParallel) continue;
            if (std::fabs((dot(t.normals[i], c) - t.d[i]) - (dot(s.normals[j], c) - s.d[j])) > kWeldOn) continue;
            t_rows[i] |= 1u << j;
            s_rows[j] |= 1u << i;
            any = true;
        }
    if (!any) return;
    edges_of(t, s, t_rows, out_t);
    edges_of(s, t, s_rows, out_s);
}

WeldClause weld_clause(const WeldedEdge& e, F3 p, F3 n) noexcept {
    const F3 start{e.start[0], e.start[1], e.start[2]}, dir{e.dir[0], e.dir[1], e.dir[2]}, a{e.a[0], e.a[1], e.a[2]}, b{e.b[0], e.b[1], e.b[2]};
    const F3 rel = p - start;
    const float u = dot(rel, dir);
    if (!(u >= -kWeldOn && u <= e.length + kWeldOn)) return WeldClause::None;
    const float nb = dot(n, b);
    if (nb > kWeldLean) {
        const F3 off = rel - dir * u;
        if (dot(off, off) <= kWeldReach * kWeldReach) return WeldClause::Edge;
    }
    if (nb >= kWeldFace) {
        const float below = -dot(rel, a);
        const bool along = u >= kWeldOn && u <= e.length - kWeldOn;
        if (along && std::fabs(dot(rel, b)) <= kWeldReach && below >= -kWeldReach && below <= std::min(e.depth, kWeldSunk)) return WeldClause::Face;
    }
    return WeldClause::None;
}

float weld_reach(const WeldedEdge& e, F3 support) noexcept {
    const F3 start{e.start[0], e.start[1], e.start[2]}, a{e.a[0], e.a[1], e.a[2]};
    return dot(start - support, a);
}

bool leaf_polytope(const JPH::Shape& shape, JPH::Vec3Arg position, JPH::QuatArg rotation, std::uint32_t sub, Polytope& out, bool& over) {
    over = false;
    out = Polytope{};
    out.sub = sub;
    const float qx = rotation.GetX(), qy = rotation.GetY(), qz = rotation.GetZ(), qw = rotation.GetW();
    const F3 at = f3(position);
    if (shape.GetSubType() == JPH::EShapeSubType::Box) {
        const F3 h = f3(static_cast<const JPH::BoxShape&>(shape).GetHalfExtent());
        const float half[3] = {h.x, h.y, h.z};
        for (std::uint32_t i = 0; i < 8; ++i) out.points.push_back(rotate(qx, qy, qz, qw, F3{(i & 1u) != 0 ? h.x : -h.x, (i & 2u) != 0 ? h.y : -h.y, (i & 4u) != 0 ? h.z : -h.z}) + at);
        // face 2 k + 0 the +axis k, 2 k + 1 the -axis k
        for (std::uint32_t k = 0; k < 3; ++k)
            for (std::uint32_t sign = 0; sign < 2; ++sign) {
                const float s = sign == 0 ? 1.0f : -1.0f;
                const F3 n = rotate(qx, qy, qz, qw, F3{k == 0 ? s : 0.0f, k == 1 ? s : 0.0f, k == 2 ? s : 0.0f});
                out.normals.push_back(n);
                out.d.push_back(dot(n, at) + half[k]);
            }
        for (std::uint32_t i = 0; i < 8; ++i)
            for (std::uint32_t k = 0; k < 3; ++k) {
                if (((i >> k) & 1u) != 0) continue;
                const std::uint32_t k1 = (k + 1) % 3, k2 = (k + 2) % 3;
                Polytope::Edge e;
                e.p0 = static_cast<std::uint16_t>(i);
                e.p1 = static_cast<std::uint16_t>(i | (1u << k));
                e.f0 = static_cast<std::uint8_t>(2 * k1 + (((i >> k1) & 1u) != 0 ? 0 : 1));
                e.f1 = static_cast<std::uint8_t>(2 * k2 + (((i >> k2) & 1u) != 0 ? 0 : 1));
                out.edges.push_back(e);
            }
    } else if (shape.GetSubType() == JPH::EShapeSubType::ConvexHull) {
        const auto& hull = static_cast<const JPH::ConvexHullShape&>(shape);
        const JPH::Array<JPH::Plane>& planes = hull.GetPlanes();
        if (planes.size() > kWeldMaxPlanes || hull.GetNumFaces() != planes.size()) { over = planes.size() > kWeldMaxPlanes; return false; }
        for (JPH::uint i = 0; i < hull.GetNumPoints(); ++i) out.points.push_back(rotate(qx, qy, qz, qw, f3(hull.GetPoint(i))) + at);
        for (const JPH::Plane& pl : planes) {
            const F3 n = rotate(qx, qy, qz, qw, f3(pl.GetNormal()));
            out.normals.push_back(n);
            out.d.push_back(dot(n, at) - pl.GetConstant());
        }
        struct Side { std::uint32_t key; std::uint8_t face; };
        std::vector<Side> sides;
        JPH::uint vertices[256];
        for (JPH::uint f = 0; f < hull.GetNumFaces(); ++f) {
            const JPH::uint n = hull.GetFaceVertices(f, 256, vertices);
            for (JPH::uint k = 0; k < n; ++k) {
                const JPH::uint a = vertices[k], b = vertices[(k + 1) % n];
                sides.push_back(Side{(std::min(a, b) << 16) | std::max(a, b), static_cast<std::uint8_t>(f)});
            }
        }
        std::sort(sides.begin(), sides.end(), [](const Side& a, const Side& b) { return a.key != b.key ? a.key < b.key : a.face < b.face; });
        for (std::size_t i = 0; i + 1 < sides.size(); ++i) {
            if (sides[i].key != sides[i + 1].key || sides[i].face == sides[i + 1].face) continue;
            Polytope::Edge e;
            e.p0 = static_cast<std::uint16_t>(sides[i].key >> 16);
            e.p1 = static_cast<std::uint16_t>(sides[i].key & 0xFFFFu);
            e.f0 = sides[i].face;
            e.f1 = sides[i + 1].face;
            out.edges.push_back(e);
            ++i;
        }
    } else {
        return false;
    }
    for (const F3& v : out.points) if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
    polytope_bounds(out);
    return true;
}

WeldPlacement weld_placement(JPH::RVec3Arg to_c, JPH::QuatArg to_q, JPH::RVec3Arg from_c, JPH::QuatArg from_q) {
    const double a[4] = {-static_cast<double>(to_q.GetX()), -static_cast<double>(to_q.GetY()), -static_cast<double>(to_q.GetZ()), static_cast<double>(to_q.GetW())};
    const double b[4] = {static_cast<double>(from_q.GetX()), static_cast<double>(from_q.GetY()), static_cast<double>(from_q.GetZ()), static_cast<double>(from_q.GetW())};
    WeldPlacement r;
    r.q[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    r.q[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    r.q[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    r.q[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    const D3 t = rotate(a, D3{static_cast<double>(from_c.GetX()) - static_cast<double>(to_c.GetX()), static_cast<double>(from_c.GetY()) - static_cast<double>(to_c.GetY()),
                             static_cast<double>(from_c.GetZ()) - static_cast<double>(to_c.GetZ())});
    r.t[0] = t.x;
    r.t[1] = t.y;
    r.t[2] = t.z;
    return r;
}

void place(Polytope& p, const WeldPlacement& r) {
    const D3 t{r.t[0], r.t[1], r.t[2]};
    for (F3& v : p.points) {
        const D3 x = rotate(r.q, d3(v));
        v = f3(D3{x.x + t.x, x.y + t.y, x.z + t.z});
    }
    for (std::size_t k = 0; k < p.normals.size(); ++k) {
        const D3 n = rotate(r.q, d3(p.normals[k]));
        p.normals[k] = f3(n);
        p.d[k] = static_cast<float>(static_cast<double>(p.d[k]) + n.x * t.x + n.y * t.y + n.z * t.z);
    }
    polytope_bounds(p);
}

WeldInterval unplace(const WeldInterval& w, const WeldPlacement& r) {
    const double back[4] = {-r.q[0], -r.q[1], -r.q[2], r.q[3]};
    const D3 s = d3(w.start);
    WeldInterval out = w;
    out.start = f3(rotate(back, D3{s.x - r.t[0], s.y - r.t[1], s.z - r.t[2]}));
    out.dir = f3(rotate(back, d3(w.dir)));
    out.a = f3(rotate(back, d3(w.a)));
    out.b = f3(rotate(back, d3(w.b)));
    return out;
}

}  // namespace jage::physics::detail
