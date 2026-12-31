#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "jage/assets/vector.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "svg_internal.hpp"

// The shared path tessellator: canvas paths, a band sweep with fill rules, an antialiasing fringe on the region's outline.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace {
namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979323846;
constexpr double kTau = 2.0 * kPi;
constexpr std::size_t kMaxBands = std::size_t{1} << 22;  // band slices one sweep may make (crossings included)
constexpr std::size_t kMaxSweepWork = std::size_t{1} << 26;  // active edges summed over a sweep's bands
constexpr double kMiterClamp = 4.0;                      // a fringe vertex moves at most this many half fringes from its corner
constexpr double kRingGap = 0.05;                        // outline points closer than this many fringes merge: no strip folds on a split corner

bool finite(float v) noexcept { return std::isfinite(v); }
VecPoint pt(double x, double y) noexcept { return VecPoint{static_cast<float>(x), static_cast<float>(y)}; }
}  // namespace

// ---- VecPathBuilder

VecContour& VecPathBuilder::open_contour(float x, float y) {
    if (used_ == contours_.size()) contours_.emplace_back();
    VecContour& c = contours_[used_++];
    c.start = VecPoint{x, y};
    c.segments.clear();
    c.closed = false;
    open_ = true;
    has_point_ = true;
    point_ = start_ = c.start;
    return c;
}

void VecPathBuilder::segment(const VecSegment& s) {
    if (!open_) open_contour(point_.x, point_.y);
    contours_[used_ - 1].segments.push_back(s);
    point_ = s.end;
}

void VecPathBuilder::move_to(float x, float y) {
    if (!finite(x) || !finite(y)) return;
    open_contour(x + dx_, y + dy_);
}

void VecPathBuilder::line_to(float x, float y) {
    if (!finite(x) || !finite(y)) return;
    if (!has_point_) { move_to(x, y); return; }
    VecSegment s;
    s.kind = VecSegKind::Line;
    s.end = VecPoint{x + dx_, y + dy_};
    segment(s);
}

void VecPathBuilder::quad_to(float cx, float cy, float x, float y) {
    if (!finite(cx) || !finite(cy) || !finite(x) || !finite(y)) return;
    if (!has_point_) move_to(cx, cy);
    VecSegment s;
    s.kind = VecSegKind::Quad;
    s.c1 = VecPoint{cx + dx_, cy + dy_};
    s.end = VecPoint{x + dx_, y + dy_};
    segment(s);
}

void VecPathBuilder::cubic_to(float c1x, float c1y, float c2x, float c2y, float x, float y) {
    if (!finite(c1x) || !finite(c1y) || !finite(c2x) || !finite(c2y) || !finite(x) || !finite(y)) return;
    if (!has_point_) move_to(c1x, c1y);
    VecSegment s;
    s.kind = VecSegKind::Cubic;
    s.c1 = VecPoint{c1x + dx_, c1y + dy_};
    s.c2 = VecPoint{c2x + dx_, c2y + dy_};
    s.end = VecPoint{x + dx_, y + dy_};
    segment(s);
}

void VecPathBuilder::arc(float cx, float cy, float radius, float start, float end, bool counter_clockwise) {
    if (!finite(cx) || !finite(cy) || !finite(radius) || !finite(start) || !finite(end) || radius < 0) return;
    const double a0 = static_cast<double>(start), a1 = static_cast<double>(end), r = static_cast<double>(radius);
    double sweep = 0;
    if (!counter_clockwise) sweep = a1 - a0 >= kTau ? kTau : std::fmod(std::fmod(a1 - a0, kTau) + kTau, kTau);
    else sweep = a0 - a1 >= kTau ? -kTau : -std::fmod(std::fmod(a0 - a1, kTau) + kTau, kTau);
    const double ox = static_cast<double>(cx) + static_cast<double>(dx_), oy = static_cast<double>(cy) + static_cast<double>(dy_);
    const VecPoint first = pt(ox + r * dm::cos(a0), oy + r * dm::sin(a0));
    if (!has_point_) open_contour(first.x, first.y);
    else { VecSegment s; s.end = first; segment(s); }
    if (r == 0 || sweep == 0) return;
    // a cubic of angle d deviates by about 2.7e-4 r (d / (pi / 2))^6 from the circle
    const double tol = static_cast<double>(tolerance_) * 0.5;
    int n = core::saturate_cast<int>(std::ceil(std::fabs(sweep) / (kPi / 2) - 1e-9));
    n = std::max(n, 1);
    for (; n < 1024; ++n) {
        const double q = std::fabs(sweep) / n / (kPi / 2), q2 = q * q;
        if (2.7e-4 * r * q2 * q2 * q2 <= tol) break;
    }
    const double step = sweep / n, k = 4.0 / 3.0 * dm::tan(step / 4);
    double c0 = dm::cos(a0), s0 = dm::sin(a0);
    for (int i = 1; i <= n; ++i) {
        const double a = i == n ? a0 + sweep : a0 + step * i;
        const double c1 = dm::cos(a), s1 = dm::sin(a);
        VecSegment s;
        s.kind = VecSegKind::Cubic;
        s.c1 = pt(ox + r * (c0 - k * s0), oy + r * (s0 + k * c0));
        s.c2 = pt(ox + r * (c1 + k * s1), oy + r * (s1 - k * c1));
        s.end = pt(ox + r * c1, oy + r * s1);
        segment(s);
        c0 = c1;
        s0 = s1;
    }
}

void VecPathBuilder::arc_to(float x1, float y1, float x2, float y2, float radius) {
    if (!finite(x1) || !finite(y1) || !finite(x2) || !finite(y2) || !finite(radius) || radius < 0) return;
    if (!has_point_) { move_to(x1, y1); line_to(x1, y1); return; }  // the canvas's path: a subpath at (x1, y1) with a line to itself
    const double px = static_cast<double>(point_.x) - static_cast<double>(dx_), py = static_cast<double>(point_.y) - static_cast<double>(dy_);
    const double qx = static_cast<double>(x1), qy = static_cast<double>(y1);
    const double ax = px - qx, ay = py - qy, bx = static_cast<double>(x2) - qx, by = static_cast<double>(y2) - qy;
    const double la = std::sqrt(ax * ax + ay * ay), lb = std::sqrt(bx * bx + by * by);
    const double cr = ax * by - ay * bx;
    if (radius == 0 || la == 0 || lb == 0 || std::fabs(cr) <= 1e-12 * la * lb) { line_to(x1, y1); return; }
    const double ux = ax / la, uy = ay / la, vx = bx / lb, vy = by / lb;
    const double cos_phi = std::clamp(ux * vx + uy * vy, -1.0, 1.0);
    const double half = dm::acos(cos_phi) / 2;  // half the angle at the corner
    const double r = static_cast<double>(radius), d = r / dm::tan(half);
    const double t1x = qx + ux * d, t1y = qy + uy * d, t2x = qx + vx * d, t2y = qy + vy * d;
    double mx = ux + vx, my = uy + vy;
    const double lm = std::sqrt(mx * mx + my * my);
    mx /= lm;
    my /= lm;
    const double h = r / dm::sin(half), ccx = qx + mx * h, ccy = qy + my * h;
    const double a0 = dm::atan2(t1y - ccy, t1x - ccx), a1 = dm::atan2(t2y - ccy, t2x - ccx);
    // the corner turns left (cross < 0 on a y-down canvas means counter-clockwise on screen) or right
    line_to(static_cast<float>(t1x), static_cast<float>(t1y));
    double sweep = a1 - a0;
    while (sweep > kPi) sweep -= kTau;
    while (sweep < -kPi) sweep += kTau;
    arc(static_cast<float>(ccx), static_cast<float>(ccy), radius, static_cast<float>(a0), static_cast<float>(a0 + sweep), sweep < 0);
}

void VecPathBuilder::close() {
    if (!open_ || used_ == 0) return;
    contours_[used_ - 1].closed = true;
    open_ = false;
    point_ = start_;  // the next segment starts a subpath at the closed one's start
}

// ---- the band sweep

bool VecTessellator::edges_from(const VecPolylines& polygons) {
    edges_.clear();
    for (const std::vector<VecPoint>& poly : polygons.contours) {
        const std::size_t n = poly.size();
        if (n < 2) continue;
        for (std::size_t i = 0; i < n; ++i) {
            const VecPoint& a = poly[i];
            const VecPoint& b = poly[(i + 1) % n];
            if (!finite(a.x) || !finite(a.y) || !finite(b.x) || !finite(b.y)) return false;
            if (a.y == b.y) continue;
            Edge e;
            const bool down = a.y < b.y;
            const VecPoint& t = down ? a : b;
            const VecPoint& u = down ? b : a;
            e.x0 = static_cast<double>(t.x); e.y0 = static_cast<double>(t.y); e.x1 = static_cast<double>(u.x); e.y1 = static_cast<double>(u.y);
            e.dxdy = (e.x1 - e.x0) / (e.y1 - e.y0);
            e.dir = down ? 1 : -1;
            e.id = static_cast<std::uint32_t>(edges_.size());
            edges_.push_back(e);
        }
    }
    return true;
}

namespace {
double x_at(const VecTessellator::Edge& e, double y) noexcept {
    if (y <= e.y0) return e.x0;
    if (y >= e.y1) return e.x1;
    return e.x0 + (y - e.y0) * e.dxdy;
}
}  // namespace

bool VecTessellator::sweep(Rule rule) {
    spans_.clear();
    bands_.clear();
    ys_.clear();
    negative_ = false;
    std::size_t work = 0;
    for (const Edge& e : edges_) { ys_.push_back(e.y0); ys_.push_back(e.y1); }
    std::sort(ys_.begin(), ys_.end());
    ys_.erase(std::unique(ys_.begin(), ys_.end()), ys_.end());
    order_.resize(edges_.size());
    for (std::uint32_t i = 0; i < order_.size(); ++i) order_[i] = i;
    std::sort(order_.begin(), order_.end(), [&](std::uint32_t a, std::uint32_t b) { return edges_[a].y0 < edges_[b].y0 || (edges_[a].y0 == edges_[b].y0 && a < b); });
    active_.clear();
    std::size_t next = 0;
    const auto inside = [rule](std::int32_t w) { return rule == Rule::NonZero ? w != 0 : rule == Rule::EvenOdd ? (w & 1) != 0 : w > 0; };
    std::vector<std::uint32_t>& act = active_;
    for (std::size_t k = 0; k + 1 < ys_.size(); ++k) {
        const double y_end = ys_[k + 1];
        double ya = ys_[k];
        std::erase_if(act, [&](std::uint32_t i) { return edges_[i].y1 <= ya; });
        while (next < order_.size() && edges_[order_[next]].y0 <= ya) { if (edges_[order_[next]].y1 > ya) act.push_back(order_[next]); ++next; }
        while (ya < y_end) {
            work += act.size();
            if (bands_.size() >= kMaxBands || work > kMaxSweepWork || spans_.size() > kVecMeshVertexBudget / 2) return false;
            // order at the band's top, ties by the x each edge reaches at the band's end; the last band's order is nearly this one
            keys_.resize(act.size());
            for (std::size_t i = 0; i < act.size(); ++i) keys_[i] = Key{x_at(edges_[act[i]], ya), x_at(edges_[act[i]], y_end), act[i]};
            const auto before = [](const Key& p, const Key& q) { return p.xa < q.xa || (p.xa == q.xa && (p.xb < q.xb || (p.xb == q.xb && p.id < q.id))); };
            for (std::size_t i = 1; i < keys_.size(); ++i) {
                const Key key = keys_[i];
                std::size_t j = i;
                while (j > 0 && before(key, keys_[j - 1])) { keys_[j] = keys_[j - 1]; --j; }
                keys_[j] = key;
            }
            // the band ends at the first crossing of two neighbours; a pair crossing at the top itself runs swapped below it
            double yb = y_end;
            for (std::size_t i = 0; i + 1 < keys_.size();) {
                if (!(keys_[i].xb > keys_[i + 1].xb)) { ++i; continue; }
                const double xp = keys_[i].xa, xq = keys_[i + 1].xa, ds = edges_[keys_[i].id].dxdy - edges_[keys_[i + 1].id].dxdy;
                const double yc = ds > 0 ? ya + (xq - xp) / ds : ya;
                if (yc > ya) {
                    yb = std::min(yb, yc);
                    ++i;
                    continue;
                }
                std::swap(keys_[i], keys_[i + 1]);
                if (i > 0) --i;
            }
            for (std::size_t i = 0; i < act.size(); ++i) act[i] = keys_[i].id;
            Band band;
            band.y0 = ya;
            band.y1 = yb;
            band.first = static_cast<std::uint32_t>(spans_.size());
            std::int32_t w = 0;
            std::uint32_t open_edge = 0;
            for (const std::uint32_t i : act) {
                const bool was = inside(w);
                w += edges_[i].dir;
                if (w < 0) negative_ = true;
                const bool now = inside(w);
                if (!was && now) open_edge = i;
                else if (was && !now) {
                    Span s;
                    s.left = open_edge;
                    s.right = i;
                    s.xl0 = x_at(edges_[open_edge], ya); s.xl1 = x_at(edges_[open_edge], yb);
                    s.xr0 = x_at(edges_[i], ya); s.xr1 = x_at(edges_[i], yb);
                    if (!(s.xr0 > s.xl0 || s.xr1 > s.xl1)) continue;
                    // a span that starts where the last one ended (within the merge gap) is the same region: one span, no seam in the outline
                    if (spans_.size() > band.first && s.xl0 - spans_.back().xr0 <= merge_gap_ && s.xl1 - spans_.back().xr1 <= merge_gap_) { spans_.back().right = s.right; spans_.back().xr0 = s.xr0; spans_.back().xr1 = s.xr1; continue; }
                    spans_.push_back(s);
                }
            }
            band.count = static_cast<std::uint32_t>(spans_.size()) - band.first;
            bands_.push_back(band);
            ya = yb;
        }
    }
    return true;
}

bool VecTessellator::emit_plain(float coverage, VecMesh& out) {
    // spans that keep their edge pair across neighbouring bands merge into one trapezoid
    std::vector<Open>& prev = open_prev_;
    std::vector<Open>& cur = open_cur_;
    prev.clear();
    const auto flush = [&](const Open& o) {
        if (out.vertices.size() + 4 > kVecMeshVertexBudget) return false;
        const std::uint32_t base = static_cast<std::uint32_t>(out.vertices.size());
        out.vertices.push_back(VecMeshVertex{static_cast<float>(o.xl0), static_cast<float>(o.y0), coverage});
        out.vertices.push_back(VecMeshVertex{static_cast<float>(o.xr0), static_cast<float>(o.y0), coverage});
        out.vertices.push_back(VecMeshVertex{static_cast<float>(o.xr1), static_cast<float>(o.y1), coverage});
        out.vertices.push_back(VecMeshVertex{static_cast<float>(o.xl1), static_cast<float>(o.y1), coverage});
        const std::uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
        out.indices.insert(out.indices.end(), idx, idx + 6);
        return true;
    };
    double last_y = std::numeric_limits<double>::quiet_NaN();
    for (const Band& b : bands_) {
        cur.clear();
        const bool touches = b.y0 == last_y;
        for (std::uint32_t i = 0; i < b.count; ++i) {
            const Span& s = spans_[b.first + i];
            Open o{s.left, s.right, b.y0, s.xl0, s.xr0, b.y1, s.xl1, s.xr1};
            if (touches) {
                for (Open& p : prev) {
                    if (p.left == s.left && p.right == s.right) { o.y0 = p.y0; o.xl0 = p.xl0; o.xr0 = p.xr0; p.left = p.right = 0xFFFFFFFFu; break; }
                }
            }
            cur.push_back(o);
        }
        for (const Open& p : prev) if (p.left != 0xFFFFFFFFu && !flush(p)) return false;
        prev.swap(cur);
        last_y = b.y1;
    }
    for (const Open& p : prev) if (!flush(p)) return false;
    return true;
}

namespace {
// Pieces of [a] minus [b] (both sorted, disjoint intervals as x0 x1 pairs) into `out`.
void subtract(const std::vector<double>& a, const std::vector<double>& b, std::vector<double>& out) {
    out.clear();
    std::size_t j = 0;
    for (std::size_t i = 0; i + 1 < a.size(); i += 2) {
        double x = a[i];
        const double end = a[i + 1];
        while (j + 1 < b.size() && b[j + 1] <= x) j += 2;
        std::size_t k = j;
        while (x < end) {
            if (k + 1 >= b.size() || b[k] >= end) { out.push_back(x); out.push_back(end); break; }
            if (b[k] > x) { out.push_back(x); out.push_back(b[k]); }
            x = std::max(x, b[k + 1]);
            k += 2;
        }
    }
}
}  // namespace

namespace {
// A loop without the points of a straight run, of a spike that doubles back on itself, or closer than `gap` to the one before:
// every corner left has two real directions.
void clean_ring(const std::vector<VecPoint>& in, std::vector<VecPoint>& out, double gap) {
    const auto len = [](const VecPoint& a, const VecPoint& b) {
        const double dx = static_cast<double>(b.x) - static_cast<double>(a.x), dy = static_cast<double>(b.y) - static_cast<double>(a.y);
        return std::sqrt(dx * dx + dy * dy);
    };
    const auto flat = [&](const VecPoint& a, const VecPoint& b, const VecPoint& c) {
        const double lu = len(a, b), lv = len(b, c);
        if (lu <= gap || lv <= gap) return true;
        const double ux = static_cast<double>(b.x) - static_cast<double>(a.x), uy = static_cast<double>(b.y) - static_cast<double>(a.y);
        const double vx = static_cast<double>(c.x) - static_cast<double>(b.x), vy = static_cast<double>(c.y) - static_cast<double>(b.y);
        return std::fabs(ux * vy - uy * vx) <= 1e-9 * lu * lv;
    };
    out.clear();
    for (const VecPoint& q : in) {
        if (!out.empty() && len(out.back(), q) <= gap) continue;
        while (out.size() >= 2 && flat(out[out.size() - 2], out.back(), q)) out.pop_back();
        out.push_back(q);
    }
    for (bool changed = true; changed && out.size() >= 3;) {
        const std::size_t n = out.size();
        changed = true;
        if (len(out[n - 1], out[0]) <= gap || flat(out[n - 2], out[n - 1], out[0])) out.pop_back();
        else if (flat(out[n - 1], out[0], out[1])) out.erase(out.begin());
        else changed = false;
    }
}
}  // namespace

bool VecTessellator::emit_antialiased(double fringe, VecMesh& out) {
    // the outline of the filled region, oriented so the outward normal of a direction (dx, dy) is (-dy, dx)
    segs_.clear();
    std::vector<double>& above = above_;
    std::vector<double>& below = below_;
    std::vector<double>& diff = diff_;
    above.clear();
    double last_y = std::numeric_limits<double>::quiet_NaN();
    const auto horizontal = [&](double y, bool bottom) {
        for (std::size_t i = 0; i + 1 < diff.size(); i += 2) {
            if (!(diff[i + 1] - diff[i] > merge_gap_)) continue;  // a piece of rounding size is no edge
            if (bottom) segs_.push_back(Seg{diff[i], y, diff[i + 1], y});
            else segs_.push_back(Seg{diff[i + 1], y, diff[i], y});
        }
    };
    for (const Band& b : bands_) {
        below.clear();
        for (std::uint32_t i = 0; i < b.count; ++i) { const Span& s = spans_[b.first + i]; below.push_back(s.xl0); below.push_back(s.xr0); }
        if (b.y0 != last_y) {  // a gap: what was above ends at last_y
            subtract(above, {}, diff);
            horizontal(last_y, true);
            above.clear();
        }
        subtract(above, below, diff);
        horizontal(b.y0, true);
        subtract(below, above, diff);
        horizontal(b.y0, false);
        above.clear();
        for (std::uint32_t i = 0; i < b.count; ++i) {
            const Span& s = spans_[b.first + i];
            segs_.push_back(Seg{s.xl0, b.y0, s.xl1, b.y1});
            segs_.push_back(Seg{s.xr1, b.y1, s.xr0, b.y0});
            above.push_back(s.xl1);
            above.push_back(s.xr1);
        }
        last_y = b.y1;
    }
    subtract(above, {}, diff);
    horizontal(last_y, true);
    std::erase_if(segs_, [](const Seg& s) { return s.x0 == s.x1 && s.y0 == s.y1; });

    // chain the pieces into loops: the end points share their band's y exactly, x within the merge gap
    seg_order_.resize(segs_.size());
    for (std::uint32_t i = 0; i < seg_order_.size(); ++i) seg_order_[i] = i;
    std::sort(seg_order_.begin(), seg_order_.end(), [&](std::uint32_t a, std::uint32_t b) {
        if (segs_[a].y0 != segs_[b].y0) return segs_[a].y0 < segs_[b].y0;
        if (segs_[a].x0 != segs_[b].x0) return segs_[a].x0 < segs_[b].x0;
        return a < b;
    });
    seg_used_.assign(segs_.size(), 0);
    std::size_t loop_count = 0;
    bool open = false;
    for (std::uint32_t first = 0; first < segs_.size(); ++first) {
        if (seg_used_[first] != 0) continue;
        if (loop_count == loops_.contours.size()) loops_.contours.emplace_back();
        std::vector<VecPoint>& ring = loops_.contours[loop_count++];
        ring.clear();
        std::uint32_t cur = first;
        double ex = 0, ey = 0;
        while (true) {
            seg_used_[cur] = 1;
            ring.push_back(pt(segs_[cur].x0, segs_[cur].y0));
            ex = segs_[cur].x1;
            ey = segs_[cur].y1;
            auto it = std::lower_bound(seg_order_.begin(), seg_order_.end(), 0u, [&](std::uint32_t a, std::uint32_t) {
                return segs_[a].y0 < ey || (segs_[a].y0 == ey && segs_[a].x0 < ex - merge_gap_);
            });
            std::uint32_t found = 0xFFFFFFFFu;
            double best = 0;
            for (; it != seg_order_.end() && segs_[*it].y0 == ey && segs_[*it].x0 <= ex + merge_gap_; ++it) {
                const double d = std::fabs(segs_[*it].x0 - ex);
                if (seg_used_[*it] == 0 && (found == 0xFFFFFFFFu || d < best)) { found = *it; best = d; }
            }
            if (found == 0xFFFFFFFFu) break;
            cur = found;
        }
        if (!(ey == segs_[first].y0 && std::fabs(ex - segs_[first].x0) <= merge_gap_)) open = true;
    }
    loops_.contours.resize(loop_count);
    // an outline that does not close (a crossing lost in rounding): the region is drawn without its fringe
    if (open) return emit_plain(1.0f, out);

    rings_.contours.resize(loops_.contours.size());
    ring_base_.clear();
    std::size_t kept = 0, total = 0;
    for (const std::vector<VecPoint>& loop : loops_.contours) {
        clean_ring(loop, rings_.contours[kept], fringe * kRingGap);
        if (rings_.contours[kept].size() < 3) continue;
        ring_base_.push_back(static_cast<std::uint32_t>(total));
        total += rings_.contours[kept++].size();
    }
    rings_.contours.resize(kept);
    if (out.vertices.size() + total * 2 > kVecMeshVertexBudget) return false;
    normals_.resize(total * 2);
    for (std::size_t r = 0; r < kept; ++r) ring_normals(rings_.contours[r], normals_.data() + std::size_t{ring_base_[r]} * 2);
    const double h = fringe / 2;
    inset_d_.assign(total, h);
    inset_c_.assign(total, 1.0);
    const auto insets = [&](bool vanish) {
        stroked_.contours.resize(kept);
        for (std::size_t r = 0; r < kept; ++r) {
            const std::vector<VecPoint>& ring = rings_.contours[r];
            std::vector<VecPoint>& in = stroked_.contours[r];
            in.clear();
            for (std::size_t i = 0; i < ring.size(); ++i) {
                const std::size_t g = ring_base_[r] + i;
                in.push_back(pt(static_cast<double>(ring[i].x) - normals_[g * 2] * inset_d_[g], static_cast<double>(ring[i].y) - normals_[g * 2 + 1] * inset_d_[g]));
            }
            if (vanish) vanish_reversed(ring, in, fringe);
        }
    };
    // the core: the inset rings under the positive rule; negative winding there means a thin part or a fold, settled in a second pass
    insets(false);
    if (!edges_from(stroked_) || !sweep(Rule::Positive)) return false;
    if (negative_) {
        // rays leave from a vertex every fringe along the outline, so a thin bar between two corners far apart is found too
        total = densify(fringe, total, (kVecMeshVertexBudget - out.vertices.size()) / 2);
        if (out.vertices.size() + total * 2 > kVecMeshVertexBudget) return false;
        if (!thin_widths(fringe)) return false;
        insets(true);
        if (!edges_from(stroked_) || !sweep(Rule::Positive)) return false;
    }
    for (std::size_t r = 0; r < kept; ++r) {
        const std::size_t g = ring_base_[r];
        emit_strip(rings_.contours[r], normals_.data() + g * 2, stroked_.contours[r].data(), inset_c_.data() + g, h, out);
    }
    return emit_plain(1.0f, out);
}

std::size_t VecTessellator::densify(double fringe, std::size_t total, std::size_t room) {
    const auto pieces = [fringe](const VecPoint& a, const VecPoint& b) {
        const double dx = static_cast<double>(b.x) - static_cast<double>(a.x), dy = static_cast<double>(b.y) - static_cast<double>(a.y);
        return std::max<std::int64_t>(1, core::saturate_cast<std::int32_t>(std::ceil(std::sqrt(dx * dx + dy * dy) / fringe)));
    };
    // past the room left in the mesh the rings stay as they are: thin parts between far corners then keep their full fringe
    std::size_t need = 0;
    for (const std::vector<VecPoint>& ring : rings_.contours)
        for (std::size_t i = 0; i < ring.size(); ++i) need += static_cast<std::size_t>(pieces(ring[i], ring[(i + 1) % ring.size()]));
    if (need > room) return total;
    total = 0;
    ring_base_.clear();
    for (std::vector<VecPoint>& ring : rings_.contours) {
        ring_.clear();
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const VecPoint& a = ring[i];
            const VecPoint& b = ring[(i + 1) % ring.size()];
            const double ax = static_cast<double>(a.x), ay = static_cast<double>(a.y), bx = static_cast<double>(b.x), by = static_cast<double>(b.y);
            const std::int64_t n = pieces(a, b);
            ring_.push_back(a);
            for (std::int64_t k = 1; k < n; ++k) {
                const double t = static_cast<double>(k) / static_cast<double>(n);
                ring_.push_back(pt(ax + (bx - ax) * t, ay + (by - ay) * t));
            }
        }
        ring.assign(ring_.begin(), ring_.end());
        ring_base_.push_back(static_cast<std::uint32_t>(total));
        total += ring.size();
    }
    normals_.resize(total * 2);
    for (std::size_t r = 0; r < rings_.contours.size(); ++r) ring_normals(rings_.contours[r], normals_.data() + std::size_t{ring_base_[r]} * 2);
    inset_d_.assign(total, fringe / 2);
    inset_c_.assign(total, 1.0);
    return total;
}

void VecTessellator::ring_normals(const std::vector<VecPoint>& ring, double* normals) const {
    const std::size_t m = ring.size();
    for (std::size_t i = 0; i < m; ++i) {
        const VecPoint& a = ring[(i + m - 1) % m];
        const VecPoint& b = ring[i];
        const VecPoint& c = ring[(i + 1) % m];
        double ux = static_cast<double>(b.x) - static_cast<double>(a.x), uy = static_cast<double>(b.y) - static_cast<double>(a.y), vx = static_cast<double>(c.x) - static_cast<double>(b.x), vy = static_cast<double>(c.y) - static_cast<double>(b.y);
        const double lu = std::sqrt(ux * ux + uy * uy), lv = std::sqrt(vx * vx + vy * vy);
        ux /= lu; uy /= lu; vx /= lv; vy /= lv;
        const double n0x = -uy, n0y = ux, n1x = -vy, n1y = vx;
        const double den = 1 + n0x * n1x + n0y * n1y;
        double mx = 0, my = 0;
        if (den > 1e-6) { mx = (n0x + n1x) / den; my = (n0y + n1y) / den; }
        else { mx = n0x; my = n0y; }
        const double len = std::sqrt(mx * mx + my * my);
        if (len > kMiterClamp) { mx *= kMiterClamp / len; my *= kMiterClamp / len; }
        normals[i * 2] = mx;
        normals[i * 2 + 1] = my;
    }
}

void VecTessellator::emit_strip(const std::vector<VecPoint>& ring, const double* normals, const VecPoint* inset, const double* coverage, double h, VecMesh& out) {
    const std::size_t m = ring.size();
    const std::uint32_t base = static_cast<std::uint32_t>(out.vertices.size());
    for (std::size_t i = 0; i < m; ++i) {
        const double x = static_cast<double>(ring[i].x), y = static_cast<double>(ring[i].y), mx = normals[i * 2], my = normals[i * 2 + 1];
        const float c = coverage != nullptr ? static_cast<float>(coverage[i]) : 1.0f;
        if (inset != nullptr) out.vertices.push_back(VecMeshVertex{inset[i].x, inset[i].y, c});
        else out.vertices.push_back(VecMeshVertex{static_cast<float>(x - mx * h), static_cast<float>(y - my * h), c});
        out.vertices.push_back(VecMeshVertex{static_cast<float>(x + mx * h), static_cast<float>(y + my * h), 0.0f});
    }
    for (std::size_t i = 0; i < m; ++i) {
        const std::uint32_t a = base + static_cast<std::uint32_t>(i * 2), b = base + static_cast<std::uint32_t>(((i + 1) % m) * 2);
        const std::uint32_t idx[6] = {a, a + 1, b + 1, a, b + 1, b};
        out.indices.insert(out.indices.end(), idx, idx + 6);
    }
}

void VecTessellator::vanish_reversed(const std::vector<VecPoint>& ring, std::vector<VecPoint>& in, double fringe) const {
    // an edge whose inset runs backwards vanishes in a true offset: its two ends meet where its neighbours' inset lines cross
    const std::size_t m = ring.size();
    if (m < 4) return;
    const auto d = [](const VecPoint& p) { return std::pair<double, double>{static_cast<double>(p.x), static_cast<double>(p.y)}; };
    for (std::size_t pass = 0, changed = 1; changed != 0 && pass < 8; ++pass) {
        changed = 0;
        for (std::size_t i = 0; i < m; ++i) {
            const std::size_t k = (i + 1) % m;
            const auto [rx0, ry0] = d(ring[i]);
            const auto [rx1, ry1] = d(ring[k]);
            const auto [ix0, iy0] = d(in[i]);
            const auto [ix1, iy1] = d(in[k]);
            if (!((rx1 - rx0) * (ix1 - ix0) + (ry1 - ry0) * (iy1 - iy0) < 0)) continue;
            const auto [ax, ay] = d(in[(i + m - 1) % m]);
            const auto [bx, by] = d(in[(k + 1) % m]);
            const double ux = ix0 - ax, uy = iy0 - ay, vx = bx - ix1, vy = by - iy1;
            const double den = ux * vy - uy * vx;
            double px = (ix0 + ix1) / 2, py = (iy0 + iy1) / 2;
            if (std::fabs(den) > 1e-12 * (std::fabs(ux) + std::fabs(uy)) * (std::fabs(vx) + std::fabs(vy))) {
                const double t = ((ix1 - ax) * vy - (iy1 - ay) * vx) / den;
                const double qx = ax + ux * t, qy = ay + uy * t;
                if ((qx - px) * (qx - px) + (qy - py) * (qy - py) <= fringe * fringe * kMiterClamp) { px = qx; py = qy; }
            }
            in[i] = in[k] = pt(px, py);
            changed = 1;
        }
    }
}

namespace {
std::uint64_t cell_key(std::int64_t ix, std::int64_t iy) noexcept {
    const auto bias = [](std::int64_t v) { return static_cast<std::uint64_t>(std::clamp<std::int64_t>(v, INT32_MIN, INT32_MAX) - std::int64_t{INT32_MIN}); };
    return (bias(iy) << 32) | bias(ix);
}
std::int64_t cell_of(double v, double cell) noexcept { return core::saturate_cast<std::int32_t>(std::floor(v / cell)); }
}  // namespace

bool VecTessellator::thin_widths(double fringe) {
    // the outline's segments by grid cell, sampled no farther apart than a cell
    const double cell = 2 * fringe;
    cells_.clear();
    segs_.clear();
    for (std::size_t r = 0; r < rings_.contours.size(); ++r) {
        const std::vector<VecPoint>& ring = rings_.contours[r];
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const VecPoint& a = ring[i];
            const VecPoint& b = ring[(i + 1) % ring.size()];
            const double ax = static_cast<double>(a.x), ay = static_cast<double>(a.y), bx = static_cast<double>(b.x), by = static_cast<double>(b.y);
            const std::uint32_t id = static_cast<std::uint32_t>(segs_.size());
            segs_.push_back(Seg{ax, ay, bx, by});
            const double len = std::sqrt((bx - ax) * (bx - ax) + (by - ay) * (by - ay));
            const std::int64_t n = std::max<std::int64_t>(1, core::saturate_cast<std::int32_t>(std::ceil(len / cell)));
            if (cells_.size() + static_cast<std::size_t>(n) + 1 > kVecMeshVertexBudget) return false;
            std::uint64_t last = ~std::uint64_t{0};
            for (std::int64_t k = 0; k <= n; ++k) {
                const double t = static_cast<double>(k) / static_cast<double>(n);
                const std::uint64_t key = cell_key(cell_of(ax + (bx - ax) * t, cell), cell_of(ay + (by - ay) * t, cell));
                if (key != last) cells_.push_back(Cell{key, id});
                last = key;
            }
        }
    }
    std::sort(cells_.begin(), cells_.end(), [](const Cell& p, const Cell& q) { return p.key < q.key || (p.key == q.key && p.seg < q.seg); });
    // each vertex: the first boundary its inset meets along the miter, within 1.5 fringes (a sharp corner's long miter looks down its spike)
    for (std::size_t r = 0; r < rings_.contours.size(); ++r) {
        const std::vector<VecPoint>& ring = rings_.contours[r];
        const std::size_t m = ring.size();
        for (std::size_t i = 0; i < m; ++i) {
            const std::size_t g = ring_base_[r] + i, before = ring_base_[r] + (i + m - 1) % m;
            const double vx = static_cast<double>(ring[i].x), vy = static_cast<double>(ring[i].y), mx = normals_[g * 2], my = normals_[g * 2 + 1];
            const double reach = 1.5 * fringe / std::sqrt(mx * mx + my * my);
            double best = fringe;
            const std::int64_t cx = cell_of(vx, cell), cy = cell_of(vy, cell);
            for (std::int64_t dy = -2; dy <= 2; ++dy) {
                const std::uint64_t lo = cell_key(cx - 2, cy + dy), hi = cell_key(cx + 2, cy + dy);
                auto it = std::lower_bound(cells_.begin(), cells_.end(), lo, [](const Cell& c, std::uint64_t k) { return c.key < k; });
                for (; it != cells_.end() && it->key <= hi; ++it) {
                    if (it->seg == g || it->seg == before) continue;
                    const Seg& e = segs_[it->seg];
                    const double ex = e.x1 - e.x0, ey = e.y1 - e.y0, wx = vx - e.x0, wy = vy - e.y0;
                    const double den = mx * ey - my * ex;
                    if (std::fabs(den) <= 1e-12 * (std::fabs(ex) + std::fabs(ey))) continue;
                    const double s = (wx * ey - wy * ex) / den, u = (wy * mx - wx * my) / den;
                    if (u >= 0 && u <= 1 && s > 1e-9 * fringe && s < best && s <= reach) best = s;
                }
            }
            // a part w thinner than the fringe: both sides' insets meet in its middle, coverage 2w / (fringe + w) integrates to w
            if (best < fringe) { inset_d_[g] = best / 2; inset_c_[g] = 2 * best / (fringe + best); }
        }
    }
    return true;
}

bool VecTessellator::convex(const std::vector<VecPoint>& polygon, double fringe, VecMesh& out) {
    // a convex polygon (the tablet game's capsules and dots) needs no sweep: a fan of its inset ring and the fringe around it
    clean_ring(polygon, ring_, fringe > 0 ? fringe * kRingGap : merge_gap_);
    const std::size_t m = ring_.size();
    if (m < 3) return false;
    double area = 0;
    int sign = 0, x_turns = 0, y_turns = 0;
    double last_dx = 0, last_dy = 0;
    for (std::size_t i = 0; i <= m; ++i) {
        const VecPoint& a = ring_[i % m];
        const VecPoint& b = ring_[(i + 1) % m];
        const VecPoint& c = ring_[(i + 2) % m];
        const double ux = static_cast<double>(b.x) - static_cast<double>(a.x), uy = static_cast<double>(b.y) - static_cast<double>(a.y);
        const double vx = static_cast<double>(c.x) - static_cast<double>(b.x), vy = static_cast<double>(c.y) - static_cast<double>(b.y);
        if (i < m) {
            area += static_cast<double>(a.x) * static_cast<double>(b.y) - static_cast<double>(b.x) * static_cast<double>(a.y);
            const double cr = ux * vy - uy * vx;
            const int sg = cr > 0 ? 1 : -1;
            if (sign == 0) sign = sg; else if (sg != sign) return false;
        }
        // a convex polygon's edges change the sign of each coordinate at most twice; a star changes it more often
        if (ux != 0) { if (last_dx != 0 && (ux > 0) != (last_dx > 0)) ++x_turns; last_dx = ux; }
        if (uy != 0) { if (last_dy != 0 && (uy > 0) != (last_dy > 0)) ++y_turns; last_dy = uy; }
    }
    if (x_turns > 2 || y_turns > 2) return false;
    if (area > 0) std::reverse(ring_.begin(), ring_.end());  // the outline's orientation: outward normal (-dy, dx)
    if (!(fringe > 0)) {
        if (out.vertices.size() + m > kVecMeshVertexBudget) return false;
        const std::uint32_t base = static_cast<std::uint32_t>(out.vertices.size());
        for (const VecPoint& q : ring_) out.vertices.push_back(VecMeshVertex{q.x, q.y, 1.0f});
        for (std::uint32_t i = 1; i + 1 < m; ++i) { out.indices.push_back(base); out.indices.push_back(base + i); out.indices.push_back(base + i + 1); }
        return true;
    }
    if (out.vertices.size() + m * 2 > kVecMeshVertexBudget) return false;
    normals_.resize(m * 2);
    ring_normals(ring_, normals_.data());
    // the inset keeps every edge's direction, or the polygon is thinner than the fringe somewhere: the sweep takes it
    const double h = fringe / 2;
    for (std::size_t i = 0; i < m; ++i) {
        const std::size_t k = (i + 1) % m;
        const double ax = static_cast<double>(ring_[i].x) - normals_[i * 2] * h, ay = static_cast<double>(ring_[i].y) - normals_[i * 2 + 1] * h;
        const double bx = static_cast<double>(ring_[k].x) - normals_[k * 2] * h, by = static_cast<double>(ring_[k].y) - normals_[k * 2 + 1] * h;
        const double dot = (bx - ax) * (static_cast<double>(ring_[k].x) - static_cast<double>(ring_[i].x)) + (by - ay) * (static_cast<double>(ring_[k].y) - static_cast<double>(ring_[i].y));
        if (!(dot > 0)) return false;
    }
    const std::uint32_t base = static_cast<std::uint32_t>(out.vertices.size());
    emit_strip(ring_, normals_.data(), nullptr, nullptr, h, out);
    for (std::uint32_t i = 1; i + 1 < m; ++i) { out.indices.push_back(base); out.indices.push_back(base + i * 2); out.indices.push_back(base + (i + 1) * 2); }
    return true;
}

bool VecTessellator::fill_polylines(const VecPolylines& polygons, VecFillRule rule, float fringe, VecMesh& out) {
    return let_go(fill_core(polygons, rule, fringe, out));
}

bool VecTessellator::fill_core(const VecPolylines& polygons, VecFillRule rule, float fringe, VecMesh& out) {
    const std::size_t vertices = out.vertices.size(), indices = out.indices.size();
    // polygons that meet along an edge (a stroke's segments, joins and caps) leave gaps of rounding size: they close
    merge_gap_ = fringe > 0 && std::isfinite(fringe) ? static_cast<double>(fringe) * 1e-3 : 0.0;
    std::size_t rings = 0;
    const std::vector<VecPoint>* only = nullptr;
    for (const std::vector<VecPoint>& c : polygons.contours) if (c.size() >= 2) { ++rings; only = &c; }
    if (rings == 1 && only->size() >= 3 && convex(*only, fringe > 0 && std::isfinite(fringe) ? static_cast<double>(fringe) : 0.0, out)) return true;
    bool ok = edges_from(polygons) && sweep(rule == VecFillRule::EvenOdd ? Rule::EvenOdd : Rule::NonZero);
    if (ok) ok = fringe > 0 && std::isfinite(fringe) ? emit_antialiased(static_cast<double>(fringe), out) : emit_plain(1.0f, out);
    if (!ok) { out.vertices.resize(vertices); out.indices.resize(indices); }
    return ok;
}

bool VecTessellator::capsule(const VecStrokeStyle& style, float width, float tolerance, float fringe, VecMesh& out) {
    // one segment's stroke is one convex polygon: a rectangle with its caps
    const VecPoint a = flat_.contours[0][0], b = flat_.contours[0][1];
    double dx = static_cast<double>(b.x) - static_cast<double>(a.x), dy = static_cast<double>(b.y) - static_cast<double>(a.y);
    const double len = std::sqrt(dx * dx + dy * dy), hw = static_cast<double>(width) / 2;
    if (!(len > 1e-9 * (1 + hw)) || !(hw > 0)) return false;
    dx /= len;
    dy /= len;
    const double nx = -dy * hw, ny = dx * hw;
    const double ax = static_cast<double>(a.x), ay = static_cast<double>(a.y), bx = static_cast<double>(b.x), by = static_cast<double>(b.y);
    outline_.clear();
    if (style.cap == VecCap::Round) {
        const double tol = tolerance > 0 ? static_cast<double>(tolerance) : 0.1;
        const double step = hw > tol ? 2.0 * dm::acos(1.0 - tol / hw) : kPi / 2;
        const int n = std::clamp(core::saturate_cast<int>(std::ceil(kPi / std::max(step, 1e-6))), 1, 4096);
        // around b from its left side over the front to its right side, then around a back
        for (int k = 0; k <= n; ++k) {
            const double t = kPi * k / n, c = dm::cos(t), si = dm::sin(t);
            outline_.push_back(pt(bx + nx * c + dx * hw * si, by + ny * c + dy * hw * si));
        }
        for (int k = 0; k <= n; ++k) {
            const double t = kPi * k / n, c = dm::cos(t), si = dm::sin(t);
            outline_.push_back(pt(ax - nx * c - dx * hw * si, ay - ny * c - dy * hw * si));
        }
    } else {
        const double ex = style.cap == VecCap::Square ? dx * hw : 0, ey = style.cap == VecCap::Square ? dy * hw : 0;
        outline_.push_back(pt(ax - ex + nx, ay - ey + ny));
        outline_.push_back(pt(bx + ex + nx, by + ey + ny));
        outline_.push_back(pt(bx + ex - nx, by + ey - ny));
        outline_.push_back(pt(ax - ex - nx, ay - ey - ny));
    }
    return convex(outline_, fringe > 0 && std::isfinite(fringe) ? static_cast<double>(fringe) : 0.0, out);
}

bool VecTessellator::fill(std::span<const VecContour> contours, VecFillRule rule, float tolerance, float fringe, VecMesh& out) {
    flatten_contours(contours, tolerance, flat_, nullptr, true);
    return fill_polylines(flat_, rule, fringe, out);
}

bool VecTessellator::stroke(std::span<const VecContour> contours, const VecStrokeStyle& style, float tolerance, float fringe, VecMesh& out, float& alpha) {
    alpha = 1;
    if (!(style.width > 0) || !std::isfinite(style.width)) return true;
    flatten_contours(contours, tolerance, flat_, nullptr, true);
    // a subpath of a lone move is not stroked (a zero-length segment is, with its caps)
    std::size_t keep = 0;
    for (std::size_t i = 0; i < contours.size(); ++i) {
        if (contours[i].segments.empty()) continue;
        if (keep != i) { flat_.contours[keep].swap(flat_.contours[i]); flat_.corner[keep].swap(flat_.corner[i]); flat_.curvature[keep].swap(flat_.curvature[i]); flat_.closed[keep] = flat_.closed[i]; }
        ++keep;
    }
    flat_.contours.resize(keep); flat_.corner.resize(keep); flat_.curvature.resize(keep); flat_.closed.resize(keep);
    svgx::StrokeParams prm;
    prm.width = style.width;
    if (fringe > 0 && style.width < fringe) { prm.width = fringe; alpha = style.width / fringe; }
    merge_gap_ = fringe > 0 && std::isfinite(fringe) ? static_cast<double>(fringe) * 1e-3 : 0.0;
    if (flat_.contours.size() == 1 && flat_.contours[0].size() == 2 && !flat_.closed[0] && capsule(style, prm.width, tolerance, fringe, out)) return let_go(true);
    prm.cap = style.cap;
    prm.join = style.join;
    prm.miter_limit = style.miter_limit >= 1 && std::isfinite(style.miter_limit) ? style.miter_limit : 1;
    prm.tolerance = tolerance;
    std::size_t budget = kVecMeshVertexBudget;
    stroked_.contours.clear();
    stroked_.closed.clear();
    stroked_.corner.clear();
    stroked_.curvature.clear();
    svgx::stroke_polylines(flat_, prm, &budget, stroked_);
    if (budget == 0) return let_go(false);
    // stroked_ doubles as the inset rings of the fringe pass: tessellate from a copy of the outline polygons
    loops_.contours.swap(stroked_.contours);
    VecPolylines& outline = flat_;
    outline.contours.swap(loops_.contours);
    outline.closed.assign(outline.contours.size(), true);
    outline.corner.clear();
    outline.curvature.clear();
    return fill_polylines(outline, VecFillRule::NonZero, fringe, out);
}

bool VecTessellator::let_go(bool ok) {
    if (kept_bytes() > kVecKeptBytes) *this = VecTessellator{};
    return ok;
}

std::size_t VecTessellator::kept_bytes() const noexcept {
    std::size_t n = edges_.capacity() * sizeof(Edge) + ys_.capacity() * sizeof(double) + (active_.capacity() + order_.capacity() + seg_order_.capacity()) * sizeof(std::uint32_t);
    n += spans_.capacity() * sizeof(Span) + bands_.capacity() * sizeof(Band) + segs_.capacity() * sizeof(Seg) + seg_used_.capacity() + (ring_.capacity() + outline_.capacity()) * sizeof(VecPoint) + keys_.capacity() * sizeof(Key);
    n += (normals_.capacity() + inset_d_.capacity() + inset_c_.capacity() + above_.capacity() + below_.capacity() + diff_.capacity()) * sizeof(double);
    n += (open_prev_.capacity() + open_cur_.capacity()) * sizeof(Open) + cells_.capacity() * sizeof(Cell) + ring_base_.capacity() * sizeof(std::uint32_t);
    for (const VecPolylines* p : {&flat_, &stroked_, &loops_, &rings_}) {
        n += p->contours.capacity() * sizeof(std::vector<VecPoint>) + p->corner.capacity() * sizeof(std::vector<std::uint8_t>);
        n += p->curvature.capacity() * sizeof(std::vector<VecCurvature>) + p->closed.capacity() / 8;
        for (const auto& c : p->contours) n += c.capacity() * sizeof(VecPoint);
        for (const auto& c : p->corner) n += c.capacity() * sizeof(std::uint8_t);
        for (const auto& c : p->curvature) n += c.capacity() * sizeof(VecCurvature);
    }
    return n;
}

// ---- clipping

void clip_mesh(const VecMesh& in, float x0, float y0, float x1, float y1, VecMesh& out) {
    out.clear();
    VecMeshVertex a[9], b[9];
    for (std::size_t t = 0; t + 2 < in.indices.size(); t += 3) {
        if (in.indices[t] >= in.vertices.size() || in.indices[t + 1] >= in.vertices.size() || in.indices[t + 2] >= in.vertices.size()) continue;
        int n = 3;
        for (int k = 0; k < 3; ++k) a[k] = in.vertices[in.indices[t + static_cast<std::size_t>(k)]];
        const float bound[4] = {x0, y0, x1, y1};
        for (int side = 0; side < 4 && n > 0; ++side) {
            const auto dist = [&](const VecMeshVertex& v) { return side == 0 ? v.x - bound[0] : side == 1 ? v.y - bound[1] : side == 2 ? bound[2] - v.x : bound[3] - v.y; };
            int m = 0;
            for (int i = 0; i < n; ++i) {
                const VecMeshVertex& p = a[i];
                const VecMeshVertex& q = a[(i + 1) % n];
                const float dp = dist(p), dq = dist(q);
                if (dp >= 0) b[m++] = p;
                if ((dp >= 0) != (dq >= 0)) {
                    const float s = dp / (dp - dq);
                    b[m++] = VecMeshVertex{p.x + (q.x - p.x) * s, p.y + (q.y - p.y) * s, p.coverage + (q.coverage - p.coverage) * s};
                }
            }
            n = m;
            std::copy(b, b + m, a);
        }
        if (n < 3) continue;
        const std::uint32_t base = static_cast<std::uint32_t>(out.vertices.size());
        for (int i = 0; i < n; ++i) out.vertices.push_back(a[i]);
        for (int i = 1; i + 1 < n; ++i) { out.indices.push_back(base); out.indices.push_back(base + static_cast<std::uint32_t>(i)); out.indices.push_back(base + static_cast<std::uint32_t>(i + 1)); }
    }
}

}  // namespace jage::assets
