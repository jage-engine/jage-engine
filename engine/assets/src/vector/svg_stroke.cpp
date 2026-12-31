#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "jage/core/detmath.hpp"
#include "svg_internal.hpp"

// The SVG 2 painting 13.5 stroke shape as same-winding polygons; `arcs` per the editor's draft; no fused multiply-adds.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets::svgx {
namespace {
namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxArcSteps = 4096;          // chords per round join, cap or arc: the 0.1 px bound holds up to a stroke half-width of about 3.4e5 units
constexpr std::size_t kMaxDashFragments = std::size_t{1} << 16;  // per contour; a finer pattern is drawn solid

struct P { double x = 0, y = 0; };
P operator+(P a, P b) { return {a.x + b.x, a.y + b.y}; }
P operator-(P a, P b) { return {a.x - b.x, a.y - b.y}; }
P operator*(P a, double k) { return {a.x * k, a.y * k}; }
double dot(P a, P b) { return a.x * b.x + a.y * b.y; }
double cross(P a, P b) { return a.x * b.y - a.y * b.x; }
double length(P a) { return std::sqrt(a.x * a.x + a.y * a.y); }
P left_normal(P d) { return {-d.y, d.x}; }  // the direction turned a quarter counter-clockwise (in the sense of the coordinates)
struct Curv { double in = 0, out = 0; P tin, tout; };  // curvature and unit tangent (zero: use the chord) of the segment that ends and of the one that starts at a point
P rotate(P a, double angle) { const double c = dm::cos(angle), s = dm::sin(angle); return {a.x * c - a.y * s, a.x * s + a.y * c}; }

struct Stroker {
    const StrokeParams& prm;
    std::size_t* budget;
    VecPolylines& out;
    double hw;  // half of the stroke width
    bool exhausted = false;

    void emit(std::vector<P>& poly) {
        if (exhausted || poly.size() < 3) return;
        if (budget != nullptr) {
            if (*budget < poly.size()) { *budget = 0; exhausted = true; return; }
            *budget -= poly.size();
        }
        double area = 0;
        for (std::size_t i = 0; i < poly.size(); ++i) { const P& a = poly[i]; const P& b = poly[(i + 1) % poly.size()]; area += a.x * b.y - b.x * a.y; }
        if (!std::isfinite(area) || std::fabs(area) < 1e-18) return;
        std::vector<VecPoint> pts;
        pts.reserve(poly.size());
        if (area > 0) for (const P& q : poly) pts.push_back(VecPoint{static_cast<float>(q.x), static_cast<float>(q.y)});
        else for (std::size_t i = poly.size(); i-- > 0;) pts.push_back(VecPoint{static_cast<float>(poly[i].x), static_cast<float>(poly[i].y)});
        out.contours.push_back(std::move(pts));
        out.closed.push_back(true);
    }

    // the number of chords for an arc of `angle` radians on the circle of radius hw
    int arc_steps(double angle, double radius) const {
        const double r = radius, tol = static_cast<double>(prm.tolerance) > 0 ? static_cast<double>(prm.tolerance) : 0.1;
        const double step = r > tol ? 2.0 * dm::acos(std::max(-1.0, 1.0 - tol / r)) : kPi / 2.0;
        const double n = std::ceil(std::fabs(angle) / std::max(step, 1e-6));
        return !(n >= 1) ? 1 : n > kMaxArcSteps ? kMaxArcSteps : static_cast<int>(n);
    }
    // points on the circle around `c` from the vector `from` (of length hw) turned by `angle`, both ends included
    void arc(std::vector<P>& poly, P c, P from, double angle) const {
        const int n = arc_steps(angle, length(from));
        for (int k = 0; k <= n; ++k) poly.push_back(c + rotate(from, angle * static_cast<double>(k) / n));
    }

    void rect(P a, P b, P d) {  // the rectangle around the segment a to b of direction d
        const P n = left_normal(d) * hw;
        std::vector<P> poly{a + n, b + n, b - n, a - n};
        emit(poly);
    }

    // The result of the arcs construction for one join.
    enum class ArcsResult { Done, Round, MiterClip };

    // Keeps the part of `poly` on the side of the line through `q` with the normal `t` where dot(y - q, t) <= 0.
    static void clip_half_plane(std::vector<P>& poly, P q, P t) {
        std::vector<P> res;
        const std::size_t n = poly.size();
        for (std::size_t i = 0; i < n; ++i) {
            const P a = poly[i], b = poly[(i + 1) % n];
            const double da = dot(a - q, t), db = dot(b - q, t);
            if (da <= 0) res.push_back(a);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) res.push_back(a + (b - a) * (da / (da - db)));
        }
        poly.swap(res);
    }

    // An edge of the stroke at a join, extended past its segment: a line (`p`, `dir`) or a circle (centre `c`, radius `r`).
    struct EdgeCurve { bool line = true; P p, dir, c, q; double r = 0; double sense = 0; };

    // Moves the centre of a circle so that it keeps its tangent point and gets the radius r (SVG 2 ED 13.5.9).
    static void set_radius(EdgeCurve& e, double r) { e.c = e.p + e.q * r; e.r = r; }

    // The arcs join (SVG 2 ED 13.5.5, 13.5.7 to 13.5.9); sets `poly` to the join region, clipped at the miter limit.
    ArcsResult arcs_join(P v, P c0, P c1, double s_chord, const Curv& kc, std::vector<P>& poly) {
        // both curvatures zero: miter-clip (13.5.7); a curvature above 2 / stroke-width: round
        const double k0 = kc.in, k1 = kc.out;
        if (k0 == 0 && k1 == 0) return ArcsResult::MiterClip;
        if (std::fabs(k0) * hw > 1.0 || std::fabs(k1) * hw > 1.0) return ArcsResult::Round;
        // the tangents of the curves at the join (the chord of a flattened curve is a few degrees off); a line's chord is exact
        const P d0 = length(kc.tin) > 0.5 ? kc.tin : c0, d1 = length(kc.tout) > 0.5 ? kc.tout : c1;
        const double cr = cross(d0, d1), dt = dot(d0, d1);
        if (std::fabs(cr) < 1e-9 && dt > 0) return ArcsResult::MiterClip;  // the same tangent: the chords' small corner is filled like a miter-clip
        const double s = (std::fabs(cr) < 1e-9) ? 1.0 : (cr > 0 ? -1.0 : 1.0);
        const P n0 = left_normal(d0), n1 = left_normal(d1);
        const double limit = static_cast<double>(prm.miter_limit);
        const double reach = limit * hw;
        auto rectangle = [&] {  // 13.5.9: parallel tangents, a rectangle of the stroke width and half the miter limit times it
            const P p1 = v + n0 * (s * hw), p2 = v + n1 * (s * hw);
            poly = {p1, p1 + d0 * reach, p2 + d0 * reach, p2};
        };
        const bool parallel = std::fabs(cr) < 1e-9;
        EdgeCurve e0, e1;
        e0.p = v + n0 * (s * hw); e0.dir = d0;
        e1.p = v + n1 * (s * hw); e1.dir = d1;
        if (k0 != 0) {
            e0.line = false;
            const double rad = 1.0 / k0 - s * hw;  // signed distance from the edge point to the centre along n0
            e0.r = std::fabs(rad);
            if (!(e0.r > 1e-9 * hw)) return ArcsResult::Round;
            e0.q = n0 * (rad > 0 ? 1.0 : -1.0);
            e0.c = e0.p + e0.q * e0.r;
            e0.sense = k0 > 0 ? 1.0 : -1.0;
        }
        if (k1 != 0) {
            e1.line = false;
            const double rad = 1.0 / k1 - s * hw;
            e1.r = std::fabs(rad);
            if (!(e1.r > 1e-9 * hw)) return ArcsResult::Round;
            e1.q = n1 * (rad > 0 ? 1.0 : -1.0);
            e1.c = e1.p + e1.q * e1.r;
            e1.sense = k1 > 0 ? 1.0 : -1.0;
        }
        // the intersection nearest to v; the circles are adjusted until they touch when they do not meet
        P x;
        auto nearest = [&](P a, P b) { return length(a - v) <= length(b - v) ? a : b; };
        auto line_circle = [&](const EdgeCurve& ln, const EdgeCurve& ci, P& out) {  // true when the line meets the circle
            const P w = ln.p - ci.c;
            const double bq = dot(ln.dir, w), cq = dot(w, w) - ci.r * ci.r, disc = bq * bq - cq;
            if (disc < 0) return false;
            const double sq = std::sqrt(disc);
            out = nearest(ln.p + ln.dir * (-bq - sq), ln.p + ln.dir * (-bq + sq));
            return true;
        };
        // the radius a circle must have to touch the line (the other edge), the nearer one of the two sides
        auto touch_radius = [&](const EdgeCurve& ln, const EdgeCurve& ci, double& r_out) {
            const double c0 = cross(ln.dir, ci.p - ln.p), cq = cross(ln.dir, ci.q);
            bool ok = false;
            double best = 0;
            for (const double sg : {-1.0, 1.0}) {
                const double den = cq - sg;
                if (std::fabs(den) < 1e-12) continue;
                const double r = -c0 / den;
                if (!(r > 0) || !std::isfinite(r)) continue;
                if (!ok || std::fabs(r - ci.r) < std::fabs(best - ci.r)) { best = r; ok = true; }
            }
            r_out = best;
            return ok;
        };
        if (e0.line != e1.line) {
            EdgeCurve& ln = e0.line ? e0 : e1;
            EdgeCurve& ci = e0.line ? e1 : e0;
            if (!line_circle(ln, ci, x)) {
                double r;
                if (!touch_radius(ln, ci, r)) { if (parallel) { rectangle(); return ArcsResult::Done; } return ArcsResult::MiterClip; }
                set_radius(ci, r);
                x = ln.p + ln.dir * dot(ln.dir, ci.c - ln.p);
            }
        } else {
            // two circles: the nearest intersection, or the touching point of the adjusted circles
            const P dc = e1.c - e0.c;
            const double dist = length(dc);
            const double r0 = e0.r, r1 = e1.r;
            if (dist > 1e-12 && dist <= r0 + r1 && dist >= std::fabs(r0 - r1)) {
                const double a = (dist * dist + r0 * r0 - r1 * r1) / (2.0 * dist), h2 = r0 * r0 - a * a;
                const P u = dc * (1.0 / dist), m = e0.c + u * a, hv = left_normal(u) * std::sqrt(std::max(0.0, h2));
                x = nearest(m + hv, m - hv);
            } else {
                const bool external = dist > r0 + r1;
                const P w = e0.c - e1.c;
                // one circle encloses the other: the larger shrinks and the smaller grows; else both grow, by the same amount a
                const int big = r0 >= r1 ? 0 : 1;
                const double s0 = external ? 1.0 : (big == 0 ? -1.0 : 1.0), s1 = external ? 1.0 : (big == 1 ? -1.0 : 1.0);
                const P z = e0.q * s0 - e1.q * s1;
                const double e = external ? r0 + r1 : std::fabs(r0 - r1);
                const double sgn = external ? 1.0 : -1.0;  // the centres' distance must equal e + sgn * 2 a
                const double qa = dot(z, z) - 4.0, qb = 2.0 * dot(w, z) - sgn * 4.0 * e, qc = dot(w, w) - e * e;
                double best = -1;
                auto consider = [&](double a) {
                    if (!(a >= 0) || !std::isfinite(a)) return;
                    if (!external && e - 2.0 * a < -1e-9) return;
                    if (best < 0 || a < best) best = a;
                };
                if (std::fabs(qa) < 1e-12) { if (std::fabs(qb) > 1e-12) consider(-qc / qb); }
                else {
                    const double disc = qb * qb - 4.0 * qa * qc;
                    if (disc >= 0) { const double sq = std::sqrt(disc); consider((-qb - sq) / (2.0 * qa)); consider((-qb + sq) / (2.0 * qa)); }
                }
                if (best < 0) { if (parallel) { rectangle(); return ArcsResult::Done; } return ArcsResult::MiterClip; }
                set_radius(e0, r0 + s0 * best);
                set_radius(e1, r1 + s1 * best);
                const P dd = e1.c - e0.c;
                const double dl = length(dd);
                if (!(dl > 1e-12)) { if (parallel) { rectangle(); return ArcsResult::Done; } return ArcsResult::MiterClip; }
                x = (external || big == 0) ? e0.c + dd * (e0.r / dl) : e1.c - dd * (e1.r / dl);
            }
        }
        if (!std::isfinite(x.x) || !std::isfinite(x.y)) return ArcsResult::MiterClip;
        // the join region: v, the incoming edge extended from its point to x, the outgoing edge from x to its point
        poly.clear();
        poly.push_back(v);
        // the corners of the rectangles around the chords, when the tangents are not the chords: the join starts there
        const bool chords = s == s_chord && (length(kc.tin) > 0.5 || length(kc.tout) > 0.5);
        if (chords) poly.push_back(v + left_normal(c0) * (s * hw));
        poly.push_back(e0.p);
        auto sweep_of = [&](P c, P from, P to, double sense) {  // the angle from `from` to `to` around c, in the sense of travel
            double a = dm::atan2(cross(from - c, to - c), dot(from - c, to - c));
            if (sense > 0 && a < -1e-9) a += 2.0 * kPi;
            if (sense < 0 && a > 1e-9) a -= 2.0 * kPi;
            return a;
        };
        if (!e0.line) {
            const double a = sweep_of(e0.c, e0.p, x, e0.sense);
            if (std::fabs(a) > 1e-12) { std::vector<P> pts; arc(pts, e0.c, e0.p - e0.c, a); for (std::size_t i = 1; i < pts.size(); ++i) poly.push_back(pts[i]); }
        }
        poly.push_back(x);
        if (!e1.line) {
            const double a = sweep_of(e1.c, x, e1.p, e1.sense);
            if (std::fabs(a) > 1e-12) { std::vector<P> pts; arc(pts, e1.c, x - e1.c, a); for (std::size_t i = 1; i + 1 < pts.size(); ++i) poly.push_back(pts[i]); }
        }
        poly.push_back(e1.p);
        if (chords) poly.push_back(v + left_normal(c1) * (s * hw));
        // the miter limit is measured along the arc tangent to the bisector at v through x; a part beyond half the limit is cut
        const P bis = n0 + n1;
        const P bd = length(bis) > 1e-9 ? bis * (s / length(bis)) : d0;
        const P rel = x - v;
        const double along = dot(rel, bd), lat = cross(bd, rel), alat = std::fabs(lat);
        double arc_len, rho = 0;
        if (alat < 1e-12 * std::max(1.0, std::fabs(along))) arc_len = std::max(along, 0.0);
        else {
            rho = (along * along + lat * lat) / (2.0 * alat);
            arc_len = rho * 2.0 * dm::atan2(alat, along);
        }
        if (arc_len > reach) {
            if (rho == 0) {
                clip_half_plane(poly, v + bd * reach, bd);
            } else {
                const double tq = reach / rho;
                if (tq < kPi) {
                    const P lu = left_normal(bd) * (lat >= 0 ? 1.0 : -1.0);
                    const P q = v + bd * (rho * dm::sin(tq)) + lu * (rho * (1.0 - dm::cos(tq)));
                    clip_half_plane(poly, q, bd * dm::cos(tq) + lu * dm::sin(tq));
                }
            }
        }
        return ArcsResult::Done;
    }

    // d0 comes in, d1 goes out at v; `corner`: stroke-linejoin applies, else the point lies inside a flattened curve.
    void join(P v, P d0, P d1, bool corner, const Curv& kc = Curv{}) {
        const double cr = cross(d0, d1), dt = dot(d0, d1);
        if (std::fabs(cr) < 1e-9 && dt > 0) return;  // the same direction: nothing to fill
        VecJoin j = prm.join;
        if (!corner) j = dt > 0.5 ? VecJoin::Miter : VecJoin::Round;  // inside a flattened curve; a turn of more than 60 degrees is a cusp
        const bool u_turn = std::fabs(cr) < 1e-9 && dt < 0;
        const double s = u_turn ? 1.0 : (cr > 0 ? -1.0 : 1.0);  // which side of the path is the outside of the turn
        const double phi = u_turn ? -kPi : dm::atan2(cr, dt);
        const P n0 = left_normal(d0), n1 = left_normal(d1);
        const P p1 = v + n0 * (s * hw), p2 = v + n1 * (s * hw);
        std::vector<P> poly;
        if (j == VecJoin::Arcs) {
            switch (arcs_join(v, d0, d1, s, kc, poly)) {
                case ArcsResult::Done: emit(poly); return;
                case ArcsResult::Round: j = VecJoin::Round; break;
                case ArcsResult::MiterClip: j = VecJoin::MiterClip; break;
            }
            poly.clear();
        }
        if (j == VecJoin::Round) {
            poly.push_back(v);
            arc(poly, v, n0 * (s * hw), phi);
            emit(poly);
            return;
        }
        // miter: tip = v + s hw (n0 + n1) / (1 + dot); length over stroke width = 1 / sin(theta / 2) (SVG 2 ED 13.5.5)
        const double half = std::sqrt(std::max(0.0, (1.0 + dt) / 2.0));  // cos of half the turning angle = sin(theta / 2)
        if (half > 1e-9 && j != VecJoin::Bevel) {
            const double ratio = 1.0 / half;
            const double limit = corner ? static_cast<double>(prm.miter_limit) : 1e30;  // a point inside a flattened curve is not a corner of the path: the limit does not apply
            const P tip = v + (n0 + n1) * (s * hw / (1.0 + dt));
            if (ratio <= limit) { poly = {v, p1, tip, p2}; emit(poly); return; }
            if (j == VecJoin::MiterClip) {
                // clipped by the line perpendicular to the bisector at limit * hw from v (SVG 2 ED 13.5.5, miter-clip)
                const double reach = limit * hw, bevel_at = hw * half, tip_at = hw / half;
                if (reach > bevel_at && tip_at > bevel_at) {
                    const double t = (reach - bevel_at) / (tip_at - bevel_at);
                    poly = {v, p1, p1 + (tip - p1) * t, p2 + (tip - p2) * t, p2};
                    emit(poly);
                    return;
                }
            }
        } else if (half <= 1e-9 && j == VecJoin::MiterClip && corner) {
            // a U-turn: the miter has no end, so it is cut at the limit: a rectangle of the stroke width and half the limit times it
            const double reach = static_cast<double>(prm.miter_limit) * hw;
            if (reach > 0) { poly = {p1, p1 + d0 * reach, p2 + d0 * reach, p2}; emit(poly); return; }
        }
        poly = {v, p1, p2};  // bevel
        emit(poly);
    }

    // a cap at `pt` on the end of a subpath whose direction pointing out of the path is `d`
    void cap(P pt, P d) {
        if (prm.cap == VecCap::Butt) return;
        const P n = left_normal(d) * hw;
        std::vector<P> poly;
        if (prm.cap == VecCap::Square) {
            poly = {pt + n, pt + n + d * hw, pt - n + d * hw, pt - n};
        } else {
            arc(poly, pt, n, -kPi);  // from the left side through the tip to the right side
        }
        emit(poly);
    }

    // a subpath of zero length: round caps give a circle, square caps a square, butt caps nothing (SVG 2 13.5.3)
    void dot_at(P pt, P d) {
        if (prm.cap == VecCap::Butt) return;
        const P n = left_normal(d) * hw;
        std::vector<P> poly;
        if (prm.cap == VecCap::Square) poly = {pt + n + d * hw, pt - n + d * hw, pt - n - d * hw, pt + n - d * hw};
        else arc(poly, pt, n, -2.0 * kPi);
        emit(poly);
    }

    // One polyline: its segments, the joins between them and the caps at its ends (open) or around it (closed).
    void polyline(const std::vector<P>& pts, const std::vector<std::uint8_t>& corner, const std::vector<Curv>& curv, bool closed) {
        const std::size_t n = pts.size();
        if (n < 2) return;
        const std::size_t segs = closed ? n : n - 1;
        std::vector<P> dir(segs);
        for (std::size_t i = 0; i < segs; ++i) {
            const P d = pts[(i + 1) % n] - pts[i];
            const double l = length(d);
            dir[i] = l > 0 ? d * (1.0 / l) : P{1, 0};
            rect(pts[i], pts[(i + 1) % n], dir[i]);
            if (exhausted) return;
        }
        const Curv none;
        auto at = [&](std::size_t i) -> const Curv& { return i < curv.size() ? curv[i] : none; };
        for (std::size_t i = 1; i < segs; ++i) { join(pts[i], dir[i - 1], dir[i], i < corner.size() ? corner[i] != 0 : true, at(i)); if (exhausted) return; }
        if (closed) {
            join(pts[0], dir[segs - 1], dir[0], !corner.empty() ? corner[0] != 0 : true, at(0));
        } else {
            cap(pts[0], dir[0] * -1.0);
            cap(pts[n - 1], dir[segs - 1]);
        }
    }
};

struct Fragment { std::vector<P> pts; std::vector<std::uint8_t> corner; std::vector<Curv> curv; bool closed = false; P dir{1, 0}; };

// Cuts one polyline into the dashes of SVG 2 13.5.6; false when the pattern is too fine (the caller strokes it solid).
bool dash_contour(const std::vector<P>& in, const std::vector<std::uint8_t>& in_corner, const std::vector<Curv>& in_curv, bool closed, const StrokeParams& prm, std::vector<Fragment>& fragments) {
    std::vector<P> pts = in;
    std::vector<std::uint8_t> corner = in_corner;
    corner.resize(pts.size(), 1);
    std::vector<Curv> curv = in_curv;
    curv.resize(pts.size());
    // the join at the start of a closed contour: the segment that arrives there is the one that ends at the appended copy
    const Curv at_start = curv[0];
    if (closed) { pts.push_back(pts[0]); corner.push_back(1); Curv closing; closing.in = curv[0].in; closing.tin = curv[0].tin; curv.push_back(closing); }
    const std::size_t n = pts.size();
    std::vector<double> cum(n, 0.0);
    for (std::size_t i = 1; i < n; ++i) cum[i] = cum[i - 1] + length(pts[i] - pts[i - 1]);
    const double total = cum[n - 1];
    double sum = 0;
    for (std::size_t k = 0; k < prm.dash_count; ++k) sum += static_cast<double>(prm.dashes[k]);
    if (!(sum > 0) || !(total > 0) || !std::isfinite(sum) || !std::isfinite(total)) return false;
    if (total / sum * static_cast<double>(prm.dash_count) > static_cast<double>(kMaxDashFragments)) return false;
    double offset = static_cast<double>(prm.dash_offset);
    if (!std::isfinite(offset)) offset = 0;
    offset = std::fmod(offset, sum);
    if (offset < 0) offset += sum;
    // the dash positions (SVG 2 13.5.6)
    std::size_t index = 0;
    double acc = static_cast<double>(prm.dashes[0]);
    while (acc < offset && index + 1 < prm.dash_count) { ++index; acc += static_cast<double>(prm.dashes[index]); }
    std::vector<std::pair<double, double>> positions;
    double dashlength = std::min(acc - offset, total);
    if (index % 2 == 0) positions.emplace_back(0.0, dashlength);
    double position = dashlength;
    std::size_t guard = 0;
    while (position < total && ++guard <= kMaxDashFragments * 2) {
        index = (index + 1) % prm.dash_count;
        dashlength = std::min(static_cast<double>(prm.dashes[index]), total - position);
        if (index % 2 == 0) positions.emplace_back(position, position + dashlength);
        position += dashlength;
    }
    if (positions.size() > kMaxDashFragments) return false;
    auto point_at = [&](double d, std::size_t& seg) {
        // the segment that holds distance d (cum is non-decreasing)
        std::size_t lo = 0, hi = n - 1;
        while (lo + 1 < hi) { const std::size_t mid = (lo + hi) / 2; if (cum[mid] <= d) lo = mid; else hi = mid; }
        seg = lo;
        const double len = cum[lo + 1] - cum[lo];
        const double t = len > 0 ? (d - cum[lo]) / len : 0.0;
        return pts[lo] + (pts[lo + 1] - pts[lo]) * std::clamp(t, 0.0, 1.0);
    };
    std::vector<Fragment> made;
    for (const auto& [d0, d1] : positions) {
        Fragment f;
        std::size_t s0 = 0, s1 = 0;
        const P a = point_at(d0, s0), b = point_at(d1, s1);
        const P seg_dir = pts[s0 + 1] - pts[s0];
        const double sl = length(seg_dir);
        f.dir = sl > 0 ? seg_dir * (1.0 / sl) : P{1, 0};
        f.pts.push_back(a);
        f.corner.push_back(0);
        f.curv.push_back(Curv{});
        for (std::size_t k = s0 + 1; k <= s1; ++k) if (cum[k] > d0 && cum[k] < d1) { f.pts.push_back(pts[k]); f.corner.push_back(corner[k]); f.curv.push_back(curv[k]); }
        f.pts.push_back(b);
        f.corner.push_back(0);
        f.curv.push_back(Curv{});
        made.push_back(std::move(f));
    }
    // a closed contour whose pattern is "on" at the start and at the end has one dash through the start point
    if (closed && made.size() >= 2 && positions.front().first == 0.0 && positions.back().second == total) {
        Fragment merged = std::move(made.back());
        const Fragment& first = made.front();
        merged.pts.pop_back();  // the end point of the last dash is the start point of the contour, which the first dash supplies
        merged.corner.pop_back();
        merged.curv.pop_back();
        const std::size_t join_at = merged.pts.size();
        merged.pts.insert(merged.pts.end(), first.pts.begin(), first.pts.end());
        merged.corner.insert(merged.corner.end(), first.corner.begin(), first.corner.end());
        merged.curv.insert(merged.curv.end(), first.curv.begin(), first.curv.end());
        merged.corner[join_at] = 1;  // a real corner of the contour: the stroke-linejoin applies
        merged.curv[join_at] = at_start;
        made.back() = std::move(merged);
        made.erase(made.begin());
    } else if (closed && made.size() == 1 && positions.front().first == 0.0 && positions.back().second == total) {
        made[0].pts.pop_back();  // one dash all the way around: a closed stroke without caps
        made[0].corner.pop_back();
        made[0].curv.pop_back();
        made[0].closed = true;
        made[0].corner[0] = 1;
        made[0].curv[0] = at_start;
    }
    for (Fragment& f : made) fragments.push_back(std::move(f));
    return true;
}

}  // namespace

void stroke_polylines(const VecPolylines& flat, const StrokeParams& prm, std::size_t* budget, VecPolylines& out) {
    const double hw = static_cast<double>(prm.width) / 2.0;
    if (!(hw > 0) || !std::isfinite(hw)) return;
    Stroker st{prm, budget, out, hw, false};
    const double eps = std::max(hw * 1e-6, 1e-9);
    for (std::size_t ci = 0; ci < flat.contours.size() && !st.exhausted; ++ci) {
        const std::vector<VecPoint>& src = flat.contours[ci];
        if (src.empty()) continue;
        bool closed = ci < flat.closed.size() && flat.closed[ci];
        // the cleaned points: finite, and no two neighbours closer than eps
        std::vector<P> pts;
        std::vector<std::uint8_t> corner;
        std::vector<Curv> curv;
        bool finite = true;
        for (std::size_t k = 0; k < src.size(); ++k) {
            const VecPoint& q = src[k];
            if (!std::isfinite(q.x) || !std::isfinite(q.y)) { finite = false; break; }
            const bool is_corner = ci >= flat.corner.size() || k >= flat.corner[ci].size() || flat.corner[ci][k] != 0;
            const P p{static_cast<double>(q.x), static_cast<double>(q.y)};
            Curv kq;
            if (ci < flat.curvature.size() && k < flat.curvature[ci].size()) {
                const VecCurvature& fc = flat.curvature[ci][k];
                kq.in = fc.in; kq.out = fc.out;
                kq.tin = P{fc.tin[0], fc.tin[1]}; kq.tout = P{fc.tout[0], fc.tout[1]};
            }
            if (!pts.empty() && length(p - pts.back()) <= eps) {
                if (is_corner) {  // the zero-length segment between the two points is dropped: what arrives at the first, what leaves at the second
                    if (corner.back() == 0) { curv.back().in = kq.in; curv.back().tin = kq.tin; }
                    curv.back().out = kq.out;
                    curv.back().tout = kq.tout;
                    corner.back() = 1;
                }
                continue;
            }
            pts.push_back(p);
            corner.push_back(is_corner ? 1 : 0);
            curv.push_back(kq);
        }
        if (!finite) continue;
        if (closed && pts.size() >= 2 && length(pts.back() - pts.front()) <= eps) { curv.front().in = curv.back().in; curv.front().tin = curv.back().tin; pts.pop_back(); corner.pop_back(); curv.pop_back(); }
        if (pts.size() == 1) {  // a subpath of zero length
            st.dot_at(pts[0], P{1, 0});
            continue;
        }
        if (pts.empty()) continue;
        if (closed && pts.size() < 2) closed = false;
        if (prm.dash_count >= 2) {
            std::vector<Fragment> fragments;
            if (dash_contour(pts, corner, curv, closed, prm, fragments)) {
                for (Fragment& f : fragments) {
                    if (st.exhausted) break;
                    // clean the dash again: points closer than eps collapse
                    std::vector<P> dp;
                    std::vector<std::uint8_t> dc;
                    std::vector<Curv> dk;
                    for (std::size_t k = 0; k < f.pts.size(); ++k) {
                        if (!dp.empty() && length(f.pts[k] - dp.back()) <= eps) {
                            if (f.corner[k] != 0) { if (dc.back() == 0) { dk.back().in = f.curv[k].in; dk.back().tin = f.curv[k].tin; } dk.back().out = f.curv[k].out; dk.back().tout = f.curv[k].tout; dc.back() = 1; }
                            continue;
                        }
                        dp.push_back(f.pts[k]);
                        dc.push_back(f.corner[k]);
                        dk.push_back(f.curv[k]);
                    }
                    if (dp.size() < 2) { st.dot_at(f.pts[0], f.dir); continue; }  // a dash of zero length: only its caps
                    st.polyline(dp, dc, dk, f.closed);
                }
                continue;
            }
        }
        st.polyline(pts, corner, curv, closed);
    }
}

}  // namespace jage::assets::svgx
