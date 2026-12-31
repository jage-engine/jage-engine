#include "jage/water/dry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <limits>
#include <map>
#include <numeric>
#include <utility>

namespace jage::water {
namespace {
using schema::Vec3;
using Index = std::uint32_t;
struct Point {
    double x, y;
    auto operator<=>(const Point&) const = default;
};
Point flat(Vec3 v) { return {static_cast<double>(v.x), static_cast<double>(v.z)}; }
double turn(Point a, Point b, Point c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }
bool crosses(Point a, Point b, Point c, Point d) {
    return std::max(std::min(a.x, b.x), std::min(c.x, d.x)) <= std::min(std::max(a.x, b.x), std::max(c.x, d.x)) &&
           std::max(std::min(a.y, b.y), std::min(c.y, d.y)) <= std::min(std::max(a.y, b.y), std::max(c.y, d.y)) &&
           turn(a, b, c) * turn(a, b, d) <= 0 && turn(c, d, a) * turn(c, d, b) <= 0;
}
bool valid(const HullMesh& src, std::string& error) {
    error.clear();
    if (src.indices.empty() || src.indices.size() % 3 != 0 || src.positions.size() > std::numeric_limits<Index>::max()) {
        error = "expected an indexed triangle mesh";
        return false;
    }
    for (Index i : src.indices) {
        if (i >= src.positions.size()) { error = "missing vertex " + std::to_string(i); return false; }
        const Vec3 v = src.positions[i];
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) { error = "non-finite vertex " + std::to_string(i); return false; }
    }
    return true;
}
std::string location(Vec3 p) {
    return " at (" + std::to_string(p.x) + ", " + std::to_string(p.y) + ", " + std::to_string(p.z) + ")";
}
}  // namespace

bool close_hull(const HullMesh& source, HullMesh& closed, std::string& error, bool allow_closed_parts) {
    if (!valid(source, error)) return false;
    HullMesh mesh;
    std::map<std::array<float, 3>, Index> welded;
    for (Index i : source.indices) {
        const Vec3 p = source.positions[i];
        const auto [it, added] = welded.emplace(std::array{p.x, p.y, p.z}, static_cast<Index>(mesh.positions.size()));
        if (added) mesh.positions.push_back(p);
        mesh.indices.push_back(it->second);
    }
    std::vector<std::size_t> parts(mesh.indices.size() / 3);
    std::iota(parts.begin(), parts.end(), std::size_t{0});
    const auto part = [&](std::size_t face) {
        while (parts[face] != face) {
            parts[face] = parts[parts[face]];
            face = parts[face];
        }
        return face;
    };
    struct Edge { Index from, to; std::size_t face; bool paired; };
    std::map<std::pair<Index, Index>, Edge> edges;
    const auto fail = [&](Index i, std::string why) {
        error = "mesh is not closed: " + why + location(mesh.positions[i]);
        return false;
    };
    for (std::size_t k = 0; k < mesh.indices.size(); k += 3) {
        for (std::size_t j = 0; j < 3; ++j) {
            const Index a = mesh.indices[k + j], b = mesh.indices[k + (j + 1) % 3];
            if (a == b) return fail(a, "collapsed edge");
            auto [it, added] = edges.emplace(std::minmax(a, b), Edge{a, b, k / 3, false});
            if (added) continue;
            if (it->second.paired) return fail(a, "more than two faces share an edge");
            if (it->second.from == a) return fail(a, "faces run the same way along an edge");
            parts[part(k / 3)] = part(it->second.face);
            it->second.paired = true;
        }
    }
    std::map<Index, Index> next;
    for (const auto& [key, edge] : edges) {
        if (!edge.paired && !next.emplace(edge.to, edge.from).second) return fail(edge.to, "branching hole");
    }
    if (!next.empty() || !allow_closed_parts) {
        for (std::size_t f = 1; f < parts.size(); ++f)
            if (part(f) != part(0)) return fail(mesh.indices[3 * f], "separate piece beside the hull");
    }
    if (next.empty()) { closed = std::move(mesh); return true; }
    std::vector<Index> rim;
    Index at = next.begin()->first;
    do {
        const auto it = next.find(at);
        if (it == next.end()) return fail(at, "broken rim");
        rim.push_back(at);
        at = it->second;
        next.erase(it);
    } while (at != rim.front());
    if (!next.empty()) return fail(next.begin()->first, "second hole beside the hole" + location(mesh.positions[at]));
    if (rim.size() > 1024) return fail(at, "more than 1024 rim edges");
    float bottom = mesh.positions.front().y, top = bottom;
    for (Vec3 v : mesh.positions) { bottom = std::min(bottom, v.y); top = std::max(top, v.y); }
    const auto point = [&](Index i) { return flat(mesh.positions[i]); };
    double area = 0;
    float highest = bottom;
    for (std::size_t j = 0; j < rim.size(); ++j) {
        const Index a = rim[j], b = rim[(j + 1) % rim.size()];
        highest = std::max(highest, mesh.positions[a].y);
        if (mesh.positions[a].y <= bottom || point(a) == point(b)) return fail(a, "hole reaches the floor or has a vertical edge");
        area += turn(point(at), point(a), point(b));
        for (std::size_t k = j + 2; k < rim.size(); ++k) {
            const Index c = rim[k], d = rim[(k + 1) % rim.size()];
            if (a != d && crosses(point(a), point(b), point(c), point(d))) return fail(a, "rim crosses another edge" + location(mesh.positions[c]));
        }
    }
    if (highest != top || area == 0) return fail(at, "hole is not a top rim");
    // Clip ears in boundary order, keeping the cap opposite every exposed edge.
    const double sign = area > 0 ? 1 : -1;
    while (rim.size() >= 3) {
        bool cut = false;
        for (auto it = rim.begin(); it != rim.end(); ++it) {
            const Index a = it == rim.begin() ? rim.back() : *(it - 1), b = *it, c = it + 1 == rim.end() ? rim.front() : *(it + 1);
            const Point x = point(a), y = point(b), z = point(c);
            if (sign * turn(x, y, z) <= 0) continue;
            if (std::any_of(rim.begin(), rim.end(), [&](Index i) {
                const Point p = point(i);
                return i != a && i != b && i != c && sign * turn(x, y, p) >= 0 && sign * turn(y, z, p) >= 0 && sign * turn(z, x, p) >= 0;
            })) continue;
            mesh.indices.insert(mesh.indices.end(), {a, b, c});
            rim.erase(it);
            cut = true;
            break;
        }
        if (!cut) return fail(rim.front(), "rim cannot be triangulated");
    }
    closed = std::move(mesh);
    return true;
}

// Eight vertices per section in the same angular order, no faces between neighbouring sections.
bool hull_outline(const HullMesh& source, HullMesh& closed, std::string& error) {
    if (!valid(source, error)) return false;
    Vec3 lo = source.positions[source.indices.front()], hi = lo;
    for (Index i : source.indices) {
        const Vec3 v = source.positions[i];
        lo.x = std::min(lo.x, v.x); hi.x = std::max(hi.x, v.x);
        lo.z = std::min(lo.z, v.z); hi.z = std::max(hi.z, v.z);
    }
    const bool along_z = hi.z - lo.z >= hi.x - lo.x;
    const auto along = [=](Vec3 p) -> double { return static_cast<double>(along_z ? p.z : p.x); };
    const auto across = [=](Vec3 p) -> double { return static_cast<double>(along_z ? p.x : -p.z); };
    const double length = along(hi) - along(lo);
    if (length <= 0) { error = "outline has no length"; return false; }
    HullMesh mesh;
    constexpr Index count = 8;
    for (Index s = 0; s < count; ++s) {
        const double t = static_cast<double>(s) / (count - 1);
        const double station = along(lo) + length * std::clamp(t, 0.001, 0.999);
        std::vector<Point> cuts;
        for (std::size_t k = 0; k < source.indices.size(); k += 3) {
            for (std::size_t j = 0; j < 3; ++j) {
                const Vec3 a = source.positions[source.indices[k + j]], b = source.positions[source.indices[k + (j + 1) % 3]];
                if ((along(a) < station) == (along(b) < station)) continue;
                const double u = (station - along(a)) / (along(b) - along(a));
                cuts.push_back({std::lerp(across(a), across(b), u), std::lerp(static_cast<double>(a.y), static_cast<double>(b.y), u)});
            }
        }
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        std::vector<Point> ring;
        for (int pass = 0; pass < 2; ++pass) {
            const std::size_t start = ring.size();
            for (Point p : cuts) {
                while (ring.size() >= start + 2 && turn(ring[ring.size() - 2], ring.back(), p) <= 0) ring.pop_back();
                ring.push_back(p);
            }
            if (!ring.empty()) ring.pop_back();
            std::reverse(cuts.begin(), cuts.end());
        }
        if (ring.size() < 3) { error = "outline has no area at section " + std::to_string(s + 1) + " at " + std::to_string(station); return false; }
        Point mid{};
        const double n = static_cast<double>(ring.size());
        for (Point p : ring) { mid.x += p.x / n; mid.y += p.y / n; }
        const auto place = [&](Point p) {
            const float a = static_cast<float>(along(lo) + length * t), b = static_cast<float>(p.x), y = static_cast<float>(p.y);
            mesh.positions.push_back(along_z ? Vec3{b, y, a} : Vec3{a, y, -b});
        };
        // Rays from the interior hit each convex section once.
        for (Point dir : {Point{1, 0}, Point{1, 1}, Point{0, 1}, Point{-1, 1}, Point{-1, 0}, Point{-1, -1}, Point{0, -1}, Point{1, -1}}) {
            double radius = std::numeric_limits<double>::max();
            for (std::size_t j = 0; j < ring.size(); ++j) {
                const Point a = ring[j], b = ring[(j + 1) % ring.size()];
                const double rate = (b.y - a.y) * dir.x - (b.x - a.x) * dir.y;
                if (rate > 0) radius = std::min(radius, turn(a, b, mid) / rate);
            }
            place({mid.x + radius * dir.x, mid.y + radius * dir.y});
        }
    }
    for (Index s = 0; s < count; ++s) {
        const Index base = s * 8;
        if (s == 0 || s == count - 1) {
            Vec3 mid{};
            for (Index j = 0; j < 8; ++j) {
                const Vec3 p = mesh.positions[base + j];
                mid.x += p.x / 8; mid.y += p.y / 8; mid.z += p.z / 8;
            }
            mesh.positions.push_back(mid);
        }
        for (Index j = 0; j < 8; ++j) {
            const Index a = base + j, b = base + (j + 1) % 8;
            if (s != 0) mesh.indices.insert(mesh.indices.end(), {a - 8, b - 8, b, a - 8, b, a});
            if (s == 0) mesh.indices.insert(mesh.indices.end(), {count * 8, b, a});
            if (s == count - 1) mesh.indices.insert(mesh.indices.end(), {count * 8 + 1, a, b});
        }
    }
    return close_hull(mesh, closed, error);
}
}  // namespace jage::water
