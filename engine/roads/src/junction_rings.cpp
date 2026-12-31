#include "junction_rings.hpp"

#include <limits>
#include <map>
#include <numbers>

#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace dm = core::detmath;
namespace {

struct Dir {
    std::int64_t x, y;
};
[[nodiscard]] Dir between(Pt a, Pt b) noexcept { return {std::int64_t{b.x} - a.x, std::int64_t{b.y} - a.y}; }
[[nodiscard]] std::int64_t cross(Dir a, Dir b) noexcept { return a.x * b.y - a.y * b.x; }
[[nodiscard]] std::int64_t dot(Dir a, Dir b) noexcept { return a.x * b.x + a.y * b.y; }

// 0 for a clockwise angle in (0, pi), 1 for pi, 2 for (pi, 2 pi), 3 for none at all
[[nodiscard]] int clockwise_part(Dir from, Dir to) noexcept {
    const std::int64_t c = cross(from, to);
    if (c < 0) return 0;
    if (c > 0) return 2;
    return dot(from, to) < 0 ? 1 : 3;
}
[[nodiscard]] bool clockwise_before(Dir from, Dir a, Dir b) noexcept {
    const int pa = clockwise_part(from, a), pb = clockwise_part(from, b);
    return pa != pb ? pa < pb : cross(a, b) < 0;
}

// The raw path of a ring moved outward by `by` (inward when negative), sound under Op::positive.
void offset_ring(const Ring& ring, double by, Rings& out) {
    const std::size_t n = ring.size();
    if (n < 3) return;
    Ring path;
    path.reserve(n + 16);
    std::vector<V2> fan;
    const double r = std::fabs(by);
    for (std::size_t i = 0; i < n; ++i) {
        const V2 p = to_v(ring[(i + n - 1) % n]), v = to_v(ring[i]), q = to_v(ring[(i + 1) % n]);
        const V2 d0 = unit(v - p), d1 = unit(q - v), m0 = right_of(d0) * by, m1 = right_of(d1) * by;
        const double c = area::cross(d0, d1), d = area::dot(d0, d1);
        const double room = std::min(length(v - p), length(q - v));
        const bool open = c * by > 0 || (c == 0 && d < 0);
        // a small turn takes the one point where both moved edges meet
        if (d > 0.965 && (open || r * std::fabs(c) < room)) {
            path.push_back(to_pt(v + (m0 + m1) * (1.0 / (1.0 + d))));
        } else if (open) {
            fan.clear();
            arc(v, m0, r, r, dm::atan2(c, d) * (c == 0 && by < 0 ? -1.0 : 1.0), fan);
            for (const V2 f : fan) path.push_back(to_pt(f));
        } else {
            path.push_back(to_pt(v + m0));
            path.push_back(ring[i]);
            path.push_back(to_pt(v + m1));
        }
    }
    out.push_back(std::move(path));
}

[[nodiscard]] bool narrow_anywhere(const Rings& rings, double r, bool exterior) {
    const SegmentGrid grid(rings);
    for (const SegmentGrid::Segment& s : grid.segments()) {
        const V2 a = to_v(s.a), b = to_v(s.b), d = unit(b - a), n = exterior ? right_of(d) : left_of(d);
        const double l = length(b - a);
        const int count = 1 + static_cast<int>(l / 0.5);
        for (int k = 0; k <= count; ++k) {
            const V2 c = a + d * (l * static_cast<double>(k) / static_cast<double>(count)) + n * r;
            bool hit = false;
            grid.near(c, r, [&](const SegmentGrid::Segment& o) {
                if (hit) return;
                const V2 oa = to_v(o.a), ob = to_v(o.b);
                if (dot(unit(ob - oa), d) < -0.3 && distance(c, oa, ob) < r - std::min(0.02, r * 0.3)) hit = true;
            });
            if (hit) return true;
        }
    }
    return false;
}

// What lies in `a` and not in `b`, above `least` square metres. Along lines both share the raster's rounding is no piece,
// and what is left overlaps them, so no slit stays.
[[nodiscard]] bool pieces(const Rings& a, const Rings& b, double least, Rings& out) {
    Rings wide, rest, kept;
    out.clear();
    if (!grow(b, 1.6 * kStep, wide) || !clip(Op::subtract, a, wide, rest)) return false;
    for (const Ring& ring : rest)
        if (std::fabs(ring_area(ring)) > least) kept.push_back(ring);
    return kept.empty() || grow(kept, 4.6 * kStep, out);
}

}  // namespace

double ring_area(const Ring& ring) noexcept {
    std::int64_t twice = 0;
    for (std::size_t i = 0, n = ring.size(); i < n; ++i) {
        const Pt a = ring[i], b = ring[(i + 1) % n];
        twice += std::int64_t{a.x} * b.y - std::int64_t{a.y} * b.x;
    }
    return static_cast<double>(twice) * 0.5 * kStep * kStep;
}

bool inside(const Ring& ring, Pt p) noexcept {
    bool in = false;
    for (std::size_t i = 0, n = ring.size(); i < n; ++i) {
        const Pt a = ring[i], b = ring[(i + 1) % n];
        if ((a.y > p.y) == (b.y > p.y)) continue;
        const std::int64_t t = turn(a, b, p);
        if ((b.y > a.y) == (t > 0)) in = !in;
    }
    return in;
}

bool inside(const Rings& rings, Pt p) noexcept {
    bool in = false;
    for (const Ring& ring : rings) in ^= inside(ring, p);
    return in;
}

std::vector<Edge> sorted_edges(const Rings& rings) {
    std::vector<Edge> edges;
    for (const Ring& ring : rings)
        for (std::size_t i = 0, n = ring.size(); i < n; ++i) edges.emplace_back(ring[i], ring[(i + 1) % n]);
    std::sort(edges.begin(), edges.end());
    return edges;
}

void canonical(Rings& rings) {
    struct Way {
        Pt low, high;
        std::int32_t net;
    };
    std::vector<Way> ways;
    for (const Ring& ring : rings)
        for (std::size_t i = 0, n = ring.size(); i < n; ++i) {
            const Pt a = ring[i], b = ring[(i + 1) % n];
            if (a == b) continue;
            ways.push_back(a < b ? Way{a, b, 1} : Way{b, a, -1});
        }
    std::sort(ways.begin(), ways.end(), [](const Way& a, const Way& b) { return std::tie(a.low, a.high, a.net) < std::tie(b.low, b.high, b.net); });
    std::vector<Edge> edges;
    for (std::size_t i = 0; i < ways.size();) {
        std::int32_t net = 0;
        std::size_t k = i;
        for (; k < ways.size() && ways[k].low == ways[i].low && ways[k].high == ways[i].high; ++k) net += ways[k].net;
        if (net > 0) edges.emplace_back(ways[i].low, ways[i].high);
        if (net < 0) edges.emplace_back(ways[i].high, ways[i].low);
        i = k;
    }
    rings = trace(std::move(edges));
}

Rings trace(std::vector<Edge> edges) {
    std::sort(edges.begin(), edges.end());
    std::vector<char> used(edges.size(), 0);
    Rings rings;
    const auto first_from = [&](Pt p) { return static_cast<std::size_t>(std::lower_bound(edges.begin(), edges.end(), Edge{p, Pt{std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::min()}}) - edges.begin()); };
    for (std::size_t s = 0; s < edges.size(); ++s) {
        if (used[s]) continue;
        Ring ring;
        std::size_t at = s;
        for (;;) {
            used[at] = 1;
            ring.push_back(edges[at].first);
            const Pt from = edges[at].first, v = edges[at].second;
            const Dir back = between(v, from);
            std::size_t next = edges.size();
            for (std::size_t k = first_from(v); k < edges.size() && edges[k].first == v; ++k)
                if ((!used[k] || k == s) && (next == edges.size() || clockwise_before(back, between(v, edges[k].second), between(v, edges[next].second)))) next = k;
            if (next == edges.size() || next == s) break;
            at = next;
        }
        // a ring that comes back to a point falls into simple ones that touch there
        Ring open;
        std::map<Pt, std::size_t> at_point;
        for (const Pt p : ring) {
            if (const auto it = at_point.find(p); it != at_point.end()) {
                const std::size_t from = it->second;
                Ring loop(open.begin() + static_cast<std::ptrdiff_t>(from), open.end());
                for (std::size_t k = from + 1; k < open.size(); ++k) at_point.erase(open[k]);
                open.resize(from + 1);
                if (loop.size() >= 3) rings.push_back(std::move(loop));
            } else {
                at_point.emplace(p, open.size());
                open.push_back(p);
            }
        }
        if (open.size() >= 3) rings.push_back(std::move(open));
    }
    return rings;
}

double arc_step(double radius) noexcept { return 2.0 * dm::acos(1.0 - std::min(0.25, 0.004 / std::max(radius, 0.001))); }

void arc(V2 centre, V2 from, double r0, double r1, double sweep, std::vector<V2>& out) {
    const V2 u = unit(from);
    const int n = std::max(1, core::saturate_cast<int>(std::ceil(std::fabs(sweep) / arc_step(std::max(r0, r1)))));
    for (int k = 0; k <= n; ++k) {
        const double f = static_cast<double>(k) / static_cast<double>(n);
        double s = 0, c = 0;
        dm::sincos(sweep * f, s, c);
        const double r = r0 + (r1 - r0) * f;
        out.push_back(centre + V2{u.x * c - u.y * s, u.x * s + u.y * c} * r);
    }
}

Ring circle(V2 centre, double radius) {
    std::vector<V2> points;
    arc(centre, {1, 0}, radius, radius, 2.0 * std::numbers::pi, points);
    points.pop_back();
    Ring ring;
    for (const V2 p : points) ring.push_back(to_pt(p));
    return ring;
}

Ring grown_convex(std::span<const V2> outline, double by) {
    std::vector<V2> points;
    const std::size_t n = outline.size();
    for (std::size_t i = 0; i < n; ++i) {
        const V2 d0 = unit(outline[i] - outline[(i + n - 1) % n]), d1 = unit(outline[(i + 1) % n] - outline[i]);
        arc(outline[i], right_of(d0), by, by, dm::atan2(cross(d0, d1), dot(d0, d1)), points);
    }
    Ring ring;
    for (const V2 p : points)
        if (const Pt q = to_pt(p); ring.empty() || ring.back() != q) ring.push_back(q);
    return ring;
}

Ring hull(std::vector<Pt> points) {
    std::sort(points.begin(), points.end());
    points.erase(std::unique(points.begin(), points.end()), points.end());
    if (points.size() < 3) return points;
    Ring ring;
    for (int pass = 0; pass < 2; ++pass) {
        const std::size_t base = ring.size();
        for (const Pt p : points) {
            while (ring.size() >= base + 2 && turn(ring[ring.size() - 2], ring.back(), p) <= 0) ring.pop_back();
            ring.push_back(p);
        }
        ring.pop_back();
        std::reverse(points.begin(), points.end());
    }
    return ring;
}

bool grow(const Rings& in, double by, Rings& out) {
    Rings raw;
    for (const Ring& ring : in) offset_ring(ring, by, raw);
    return clip(Op::positive, raw, {}, out);
}

bool close_narrow(Rings& rings, double r, double least) {
    if (!narrow_anywhere(rings, r, true)) return true;
    Rings a, b;
    if (!grow(rings, r, a) || !grow(a, -r, b) || !pieces(b, rings, least, a)) return false;
    return a.empty() || clip(Op::unite, rings, a, rings);
}

bool open_narrow(Rings& rings, double r, double least) {
    if (!narrow_anywhere(rings, r, false)) return true;
    Rings a, b;
    if (!grow(rings, -r, a) || !grow(a, r, b) || !pieces(rings, b, least, a)) return false;
    return a.empty() || clip(Op::subtract, rings, a, rings);
}

void drop_spikes(Rings& rings) {
    constexpr double thin = 3.1 * kStep;
    for (Ring& ring : rings)
        for (std::size_t i = 0, calm = 0; ring.size() >= 3 && calm < ring.size();) {
            const std::size_t n = ring.size();
            i %= n;
            const V2 p = to_v(ring[(i + n - 1) % n]), v = to_v(ring[i]), q = to_v(ring[(i + 1) % n]);
            const bool near = length(p - v) < length(q - v);
            if (dot(p - v, q - v) > 0 && (near ? distance(p, v, q) : distance(q, v, p)) < thin) {
                ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(i));
                i = i == 0 ? ring.size() - 1 : i - 1;
                calm = 0;
            } else {
                ++i;
                ++calm;
            }
        }
    std::erase_if(rings, [](const Ring& ring) { return ring.size() < 3; });
}

void keep_greatest(Rings& rings, Rings* cut) {
    std::size_t best = rings.size();
    double most = 0;
    for (std::size_t i = 0; i < rings.size(); ++i)
        if (const double a = ring_area(rings[i]); a > most) most = a, best = i;
    if (best == rings.size()) return;
    Rings out{rings[best]};
    for (std::size_t i = 0; i < rings.size(); ++i) {
        if (i == best) continue;
        if (ring_area(rings[i]) > 0) {
            if (cut) cut->push_back(rings[i]);
        } else {
            // a hole may touch the outer ring in one point, so any of its points decides
            for (const Pt p : rings[i]) {
                if (std::find(out[0].begin(), out[0].end(), p) != out[0].end()) continue;
                if (inside(out[0], p)) out.push_back(rings[i]);
                break;
            }
        }
    }
    rings = std::move(out);
}

double farthest(const Rings& rings, const Rings& from, double most) {
    const SegmentGrid grid(from);
    double worst = 0;
    for (const Ring& ring : rings)
        for (const Pt p : ring) {
            double best = most;
            grid.near(to_v(p), most, [&](const SegmentGrid::Segment& s) { best = std::min(best, distance(to_v(p), to_v(s.a), to_v(s.b))); });
            worst = std::max(worst, best);
        }
    return worst;
}

double distance(V2 p, V2 a, V2 b, double* along) noexcept {
    const V2 d = b - a;
    const double l2 = dot(d, d), t = l2 > 0 ? std::clamp(dot(p - a, d) / l2, 0.0, 1.0) : 0.0;
    if (along) *along = t;
    return length(p - (a + d * t));
}

SegmentGrid::SegmentGrid(const Rings& rings) {
    for (std::size_t r = 0; r < rings.size(); ++r)
        for (std::size_t i = 0, n = rings[r].size(); i < n; ++i) segments_.push_back({rings[r][i], rings[r][(i + 1) % n], static_cast<std::uint32_t>(r), static_cast<std::uint32_t>(i)});
    sort_in();
}

SegmentGrid::SegmentGrid(const std::vector<Edge>& edges) {
    for (std::size_t i = 0; i < edges.size(); ++i) segments_.push_back({edges[i].first, edges[i].second, 0, static_cast<std::uint32_t>(i)});
    sort_in();
}

void SegmentGrid::sort_in() {
    V2 high{-1e30, -1e30};
    low_ = {1e30, 1e30};
    for (const Segment& s : segments_)
        for (const V2 v : {to_v(s.a), to_v(s.b)}) {
            low_ = {std::min(low_.x, v.x), std::min(low_.y, v.y)};
            high = {std::max(high.x, v.x), std::max(high.y, v.y)};
        }
    if (segments_.empty()) return;
    cell_ = std::max(2.0, std::max(high.x - low_.x, high.y - low_.y) / 250.0);
    columns_ = 1 + static_cast<std::int32_t>((high.x - low_.x) / cell_);
    rows_ = 1 + static_cast<std::int32_t>((high.y - low_.y) / cell_);
    const auto cells = [&](const Segment& s, auto&& visit) {
        V2 a = to_v(s.a), b = to_v(s.b);
        if (a.y > b.y) std::swap(a, b);
        for (std::int32_t y = row(a.y), end = row(b.y); y <= end; ++y) {
            const double y0 = std::max(a.y, low_.y + static_cast<double>(y) * cell_), y1 = std::min(b.y, low_.y + static_cast<double>(y + 1) * cell_);
            const double k = b.y > a.y ? (b.x - a.x) / (b.y - a.y) : 0;
            double x0 = b.y > a.y ? a.x + (y0 - a.y) * k : a.x, x1 = b.y > a.y ? a.x + (y1 - a.y) * k : b.x;
            if (x0 > x1) std::swap(x0, x1);
            for (std::int32_t x = column(x0 - 0.001), last = column(x1 + 0.001); x <= last; ++x) visit(static_cast<std::size_t>(y) * static_cast<std::size_t>(columns_) + static_cast<std::size_t>(x));
        }
    };
    starts_.assign(static_cast<std::size_t>(columns_) * static_cast<std::size_t>(rows_) + 1, 0);
    for (const Segment& s : segments_) cells(s, [&](std::size_t c) { ++starts_[c + 1]; });
    for (std::size_t c = 1; c < starts_.size(); ++c) starts_[c] += starts_[c - 1];
    items_.resize(starts_.back());
    std::vector<std::uint32_t> fill(starts_.begin(), starts_.end() - 1);
    for (std::size_t i = 0; i < segments_.size(); ++i) cells(segments_[i], [&](std::size_t c) { items_[fill[c]++] = static_cast<std::uint32_t>(i); });
}

void snap_points(Rings& rings, const Rings& to, double within) {
    std::vector<Pt> fixed;
    for (const Ring& ring : to) fixed.insert(fixed.end(), ring.begin(), ring.end());
    std::sort(fixed.begin(), fixed.end());
    const auto reach = static_cast<std::int32_t>(within);
    bool moved = false;
    for (Ring& ring : rings)
        for (Pt& p : ring) {
            if (std::binary_search(fixed.begin(), fixed.end(), p)) continue;
            Pt best = p;
            std::int64_t least = std::int64_t{reach} * reach + 1;
            for (auto it = std::lower_bound(fixed.begin(), fixed.end(), Pt{p.x - reach, std::numeric_limits<std::int32_t>::min()}); it != fixed.end() && it->x <= p.x + reach; ++it) {
                const std::int64_t dx = std::int64_t{it->x} - p.x, dy = std::int64_t{it->y} - p.y;
                if (dx * dx + dy * dy < least) least = dx * dx + dy * dy, best = *it;
            }
            if (best != p) p = best, moved = true;
        }
    if (moved) canonical(rings);
}

void take_points(Rings& rings, const Rings& from, double within) {
    struct Insert {
        std::uint32_t ring, index;
        std::int64_t along;
        Pt p;
    };
    std::vector<Pt> own;
    for (const Ring& ring : rings) own.insert(own.end(), ring.begin(), ring.end());
    std::sort(own.begin(), own.end());
    const SegmentGrid grid(rings);
    std::vector<Insert> found;
    for (const Ring& ring : from)
        for (const Pt p : ring) {
            if (std::binary_search(own.begin(), own.end(), p)) continue;
            double best = within;
            const SegmentGrid::Segment* at = nullptr;
            grid.near(to_v(p), within, [&](const SegmentGrid::Segment& s) {
                double t = 0;
                const double d = distance(to_v(p), to_v(s.a), to_v(s.b), &t);
                if (t > 0 && t < 1 && (d < best || (at && d == best && std::pair(s.ring, s.index) < std::pair(at->ring, at->index)))) best = d, at = &s;
            });
            if (at) found.push_back({at->ring, at->index, (std::int64_t{p.x} - at->a.x) * (std::int64_t{at->b.x} - at->a.x) + (std::int64_t{p.y} - at->a.y) * (std::int64_t{at->b.y} - at->a.y), p});
        }
    if (found.empty()) return;
    std::sort(found.begin(), found.end(), [](const Insert& a, const Insert& b) { return std::tie(a.ring, a.index, a.along, a.p) < std::tie(b.ring, b.index, b.along, b.p); });
    std::size_t f = 0;
    for (std::uint32_t r = 0; r < rings.size(); ++r) {
        if (f == found.size() || found[f].ring != r) continue;
        Ring out;
        for (std::uint32_t i = 0; i < rings[r].size(); ++i) {
            out.push_back(rings[r][i]);
            for (; f < found.size() && found[f].ring == r && found[f].index == i; ++f)
                if (out.back() != found[f].p) out.push_back(found[f].p);
        }
        rings[r] = std::move(out);
    }
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
