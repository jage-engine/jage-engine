// The exact count of what a surface must not have: ground covered twice, gaps, kerbs that cross, open faces.
#include <tuple>

#include "junction_rings.hpp"
#include "jage/roads/junction.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {
using namespace area;
namespace {

[[nodiscard]] int side(Pt a, Pt b, Pt c) noexcept {
    const std::int64_t t = turn(a, b, c);
    return t > 0 ? 1 : t < 0 ? -1 : 0;
}
[[nodiscard]] bool between(Pt a, Pt b, Pt p) noexcept {
    return std::min(a.x, b.x) <= p.x && p.x <= std::max(a.x, b.x) && std::min(a.y, b.y) <= p.y && p.y <= std::max(a.y, b.y);
}

// Two lines that share more than an end
[[nodiscard]] bool cross_each_other(const Edge& e, const Edge& f) noexcept {
    const auto [a, b] = e;
    const auto [c, d] = f;
    const int s1 = side(a, b, c), s2 = side(a, b, d), s3 = side(c, d, a), s4 = side(c, d, b);
    if (s1 * s2 < 0 && s3 * s4 < 0) return true;
    const auto ends = [](Pt p, const Edge& g) { return p == g.first || p == g.second; };
    if (s1 == 0 && between(a, b, c) && !ends(c, e)) return true;
    if (s2 == 0 && between(a, b, d) && !ends(d, e)) return true;
    if (s3 == 0 && between(c, d, a) && !ends(a, f)) return true;
    if (s4 == 0 && between(c, d, b) && !ends(b, f)) return true;
    return (a == c && b == d) || (a == d && b == c);
}

[[nodiscard]] std::uint32_t crossings(const std::vector<Edge>& lines) {
    const SegmentGrid grid(lines);
    std::uint32_t count = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> seen;
    for (const SegmentGrid::Segment& s : grid.segments()) {
        const V2 a = to_v(s.a), b = to_v(s.b), middle = (a + b) * 0.5;
        const double reach = std::max(std::fabs(b.x - a.x), std::fabs(b.y - a.y)) * 0.5 + 0.01;
        seen.clear();
        grid.near(middle, reach, [&](const SegmentGrid::Segment& o) {
            if (std::pair(o.ring, o.index) <= std::pair(s.ring, s.index)) return;
            if (cross_each_other({s.a, s.b}, {o.a, o.b})) seen.emplace_back(o.ring, o.index);
        });
        std::sort(seen.begin(), seen.end());
        count += static_cast<std::uint32_t>(std::unique(seen.begin(), seen.end()) - seen.begin());
    }
    return count;
}

}  // namespace

SurfaceCheck check_surface(const JunctionSurface& surface) {
    SurfaceCheck out;
    const auto plan = [&](std::uint32_t v) { return Pt{surface.vertices[v].x, -surface.vertices[v].z}; };
    const auto upright = [](std::size_t s) { return static_cast<SurfaceStrip>(s) == SurfaceStrip::kerb_face || static_cast<SurfaceStrip>(s) == SurfaceStrip::wall; };
    std::vector<Edge> edges;
    for (std::size_t s = 0; s < kStripCount; ++s) {
        if (upright(s)) continue;
        const StripRange range = surface.strips[s];
        for (std::uint32_t t = range.first; t < range.first + range.count; ++t) {
            const std::array<Pt, 3> p{plan(surface.triangles[3 * t]), plan(surface.triangles[3 * t + 1]), plan(surface.triangles[3 * t + 2])};
            if (turn(p[0], p[1], p[2]) <= 0) ++out.flat;
            for (std::size_t i = 0; i < 3; ++i) edges.emplace_back(p[i], p[(i + 1) % 3]);
        }
    }
    std::sort(edges.begin(), edges.end());
    for (std::size_t i = 1; i < edges.size(); ++i) out.twice += edges[i] == edges[i - 1];
    // The open edges have to be the outline's rings, each point entered and left once: then every place lies under one triangle.
    std::vector<Edge> open;
    for (const auto& [a, b] : edges)
        if (!has_edge(edges, b, a)) open.emplace_back(a, b);
    Rings border;
    for (const auto& ring : surface.border) {
        Ring r;
        for (const auto& p : ring) r.push_back({p[0], -p[1]});
        border.push_back(std::move(r));
    }
    const std::vector<Edge> outline = sorted_edges(border);
    std::vector<Edge> differ;
    std::set_symmetric_difference(open.begin(), open.end(), outline.begin(), outline.end(), std::back_inserter(differ));
    out.gaps += static_cast<std::uint32_t>(differ.size());
    for (std::size_t i = 1; i < outline.size(); ++i) out.gaps += outline[i].first == outline[i - 1].first;
    std::uint32_t outer = 0;
    for (const Ring& ring : border) outer += ring_area(ring) > 0;
    out.gaps += outer == 1 ? 0 : 1;
    out.gaps += crossings(outline);
    // Kerbs: the front lines and the edges of the kerb's top do not cross and keep their width.
    std::vector<Edge> fronts;
    for (const KerbLine& kerb : surface.kerbs)
        for (std::size_t i = 0, n = kerb.low.size(); i + (kerb.closed ? 0 : 1) < n; ++i) fronts.emplace_back(plan(kerb.low[i]), plan(kerb.low[(i + 1) % n]));
    std::sort(fronts.begin(), fronts.end());
    for (std::size_t i = 1; i < fronts.size(); ++i) out.crossing_kerbs += fronts[i].first == fronts[i - 1].first;
    std::vector<Edge> tops;
    const StripRange top = surface.strips[static_cast<std::size_t>(SurfaceStrip::kerb_top)];
    for (std::uint32_t t = top.first; t < top.first + top.count; ++t)
        for (std::uint32_t i = 0; i < 3; ++i) tops.emplace_back(plan(surface.triangles[3 * t + i]), plan(surface.triangles[3 * t + (i + 1) % 3]));
    std::sort(tops.begin(), tops.end());
    for (const auto& [a, b] : fronts) out.crossing_kerbs += !has_edge(tops, b, a);
    std::vector<Edge> band;
    for (const auto& [a, b] : tops)
        if (!has_edge(tops, b, a)) band.emplace_back(a, b);
    out.crossing_kerbs += crossings(band);
    // Every edge in space runs once each way, but for the border.
    using Corner = std::tuple<std::int32_t, std::int32_t, float>;
    std::vector<std::pair<Corner, Corner>> space;
    const auto corner = [&](std::uint32_t v) { return Corner{surface.vertices[v].x, surface.vertices[v].z, surface.vertices[v].y}; };
    for (std::size_t t = 0; t < surface.triangles.size() / 3; ++t)
        for (std::size_t i = 0; i < 3; ++i) space.emplace_back(corner(surface.triangles[3 * t + i]), corner(surface.triangles[3 * t + (i + 1) % 3]));
    std::sort(space.begin(), space.end());
    std::uint32_t loose = 0;
    // where walls meet the upright edges of one line only have to cancel out
    using Upright = std::tuple<std::int32_t, std::int32_t, float, int>;
    std::vector<Upright> posts;
    for (const auto& [a, b] : space) {
        const auto [ax, az, ay] = a;
        const auto [bx, bz, by] = b;
        if (ax == bx && az == bz) {
            posts.emplace_back(ax, az, ay, 1);
            posts.emplace_back(ax, az, by, -1);
        } else {
            loose += !std::binary_search(space.begin(), space.end(), std::pair{b, a});
        }
    }
    std::sort(posts.begin(), posts.end());
    // a wall that runs out over the border ends in an upright edge there
    std::vector<Pt> ends;
    for (const Edge& e : outline) ends.push_back(e.first);
    int over = 0;
    for (std::size_t i = 0; i < posts.size(); ++i) {
        const auto [x, z, y, way] = posts[i];
        over += way;
        const bool last = i + 1 == posts.size() || std::get<0>(posts[i + 1]) != x || std::get<1>(posts[i + 1]) != z;
        if (last) over = 0;
        else if (over != 0 && std::get<2>(posts[i + 1]) != y && !std::binary_search(ends.begin(), ends.end(), Pt{x, -z})) ++loose;
    }
    out.open_faces = loose > open.size() ? loose - static_cast<std::uint32_t>(open.size()) : static_cast<std::uint32_t>(open.size()) - loose;
    return out;
}

}  // namespace jage::roads
JAGE_FP_STRICT_END
