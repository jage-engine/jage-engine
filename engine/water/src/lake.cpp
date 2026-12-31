#include "jage/water/lake.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::water {
namespace {
using Edge = LakeShape::Edge;
constexpr std::size_t kMaxEdges = 65536;

double cross(Vec2 a, Vec2 b, Vec2 p) {
    return (double(b.x) - double(a.x)) * (double(p.y) - double(a.y)) - (double(b.y) - double(a.y)) * (double(p.x) - double(a.x));
}

bool on(Vec2 a, Vec2 b, Vec2 p) {
    return cross(a, b, p) == 0 && p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) &&
           p.y >= std::min(a.y, b.y) && p.y <= std::max(a.y, b.y);
}

bool meets(Edge e, Edge f) {
    if (on(e.a, e.b, f.a) || on(e.a, e.b, f.b) || on(f.a, f.b, e.a) || on(f.a, f.b, e.b)) return true;
    return (cross(e.a, e.b, f.a) > 0) != (cross(e.a, e.b, f.b) > 0) &&
           (cross(f.a, f.b, e.a) > 0) != (cross(f.a, f.b, e.b) > 0);
}

struct Point { double x, z; };
Point wide(Vec2 p) { return {double(p.x), double(p.y)}; }
Point midway(Point a, Point b) { return {(a.x + b.x) * 0.5, (a.z + b.z) * 0.5}; }
Point handle(Point a, Point b, Point c) { return {a.x + (b.x - c.x) / 6, a.z + (b.z - c.z) / 6}; }
double distance2(Point p, Point a, Point b, Vec2 scale) {
    const double x = (p.x - a.x) * double(scale.x), z = (p.z - a.z) * double(scale.y);
    const double dx = (b.x - a.x) * double(scale.x), dz = (b.z - a.z) * double(scale.y);
    const double d = dx * dx + dz * dz;
    const double t = d > 0 ? std::clamp((x * dx + z * dz) / d, 0.0, 1.0) : 0;
    return (x - t * dx) * (x - t * dx) + (z - t * dz) * (z - t * dz);
}

// The two inner controls bound the whole cubic's distance to its chord.
bool flatten(std::vector<Vec2>& ring, Point a, Point b, Point c, Point d, Vec2 scale, double tolerance2, int depth) {
    if (ring.size() >= kMaxEdges) return false;
    if (std::max(distance2(b, a, d, scale), distance2(c, a, d, scale)) <= tolerance2) {
        ring.push_back({static_cast<float>(a.x), static_cast<float>(a.z)});
        return true;
    }
    if (!depth) return false;
    const Point ab = midway(a, b), bc = midway(b, c), cd = midway(c, d);
    const Point l = midway(ab, bc), r = midway(bc, cd), m = midway(l, r);
    return flatten(ring, a, ab, l, m, scale, tolerance2, depth - 1) && flatten(ring, m, r, cd, d, scale, tolerance2, depth - 1);
}

bool inside(std::span<const Edge> ring, Vec2 p) {
    bool wet = false;
    for (const auto& [a, b] : ring)
        if ((a.y > p.y) != (b.y > p.y) && (cross(a, b, p) > 0) == (b.y > a.y)) wet = !wet;
    return wet;
}

struct Entry {
    std::uint64_t serial = 0, stamp = 0;
    std::shared_ptr<const LakeShape> shape;
};
struct Shapes {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unordered_map<std::uint64_t, Entry>> worlds;
};
Shapes& shapes() {
    static Shapes* cache = new Shapes;
    return *cache;
}
const schema::Registration g_lake_hooks{[] {
    ecs::on_world_destroy(+[](ecs::World& world) {
        auto& cache = shapes();
        const std::lock_guard lock(cache.mutex);
        cache.worlds.erase(&world);
    });
    ecs::on_entity_destroy(+[](ecs::World& world, ecs::Entity e) {
        auto& cache = shapes();
        const std::lock_guard lock(cache.mutex);
        const auto it = cache.worlds.find(&world);
        if (it != cache.worlds.end()) it->second.erase(e.id());
    });
}};
}  // namespace

std::shared_ptr<const LakeShape> lake_shape_of(const ecs::World& world, const ecs::ChunkView& chunk, std::uint32_t row, Vec3 scale) {
    const auto type = ecs::type_id<LakeOutline>();
    const auto* outlines = static_cast<const LakeOutline*>(chunk.column_read(type));
    if (!outlines) return {};
    auto& cache = shapes();
    const auto serial = chunk.chunk_serial(), stamp = chunk.write_stamp(type), id = chunk.entities()[row].id();
    {
        const std::lock_guard lock(cache.mutex);
        const auto& entry = cache.worlds[&world][id];
        if (entry.shape && entry.serial == serial && entry.stamp == stamp && entry.shape->scale.x == scale.x && entry.shape->scale.y == scale.z)
            return entry.shape;
    }
    auto shape = std::make_shared<LakeShape>(lake_shape(outlines[row], {scale.x, scale.z}));
    const std::lock_guard lock(cache.mutex);
    cache.worlds[&world][id] = {serial, stamp, shape};
    return shape;
}

std::size_t LakeShape::band(double z) const {
    if (bands.empty() || !std::isfinite(z)) return 0;
    const double t = std::clamp((z - double(lo.y)) / (double(hi.y) - double(lo.y)), 0.0, 1.0);
    return std::min(bands.size() - 1, static_cast<std::size_t>(t * double(bands.size())));
}

bool LakeShape::covers(double x, double z, std::size_t* tested) const {
    if (tested) *tested = 0;
    if (!error.empty() || !(x >= double(lo.x) && x <= double(hi.x) && z >= double(lo.y) && z <= double(hi.y)) || bands.empty()) return false;
    const auto& ids = bands[band(z)];
    if (tested) *tested = ids.size();
    bool wet = false;
    for (const auto id : ids) {
        const auto& [a, b] = edges[id];
        const double side = (double(b.x) - double(a.x)) * (z - double(a.y)) - (double(b.y) - double(a.y)) * (x - double(a.x));
        if (side == 0 && x >= std::min(double(a.x), double(b.x)) && x <= std::max(double(a.x), double(b.x)) && z >= std::min(double(a.y), double(b.y)) && z <= std::max(double(a.y), double(b.y))) return true;
        if ((double(a.y) > z) != (double(b.y) > z) && (side > 0) == (double(b.y) > double(a.y))) wet = !wet;
    }
    return wet;
}

float LakeShape::shore_distance(Vec2 p, float reach) const {
    if (bands.empty() || !(reach > 0)) return 0;
    const double dz = double(reach) / std::fabs(double(scale.y));
    double best = double(reach) * double(reach);
    const std::size_t last = band(double(p.y) + dz);
    for (std::size_t i = band(double(p.y) - dz); i <= last; ++i) {
        for (const auto id : bands[i]) {
            const auto& [a, b] = edges[id];
            best = std::min(best, distance2(wide(p), wide(a), wide(b), scale));
        }
    }
    return static_cast<float>(std::sqrt(best));
}

LakeShape lake_shape(const LakeOutline& outline, Vec2 scale) {
    JAGE_PROFILE_ZONE("water.lake-outline", "water");
    LakeShape lake;
    lake.scale = scale;
    const auto fail = [&](std::string message) {
        LakeShape invalid;
        invalid.error = std::move(message);
        invalid.scale = scale;
        return invalid;
    };
    if (!std::isfinite(scale.x) || !std::isfinite(scale.y) || scale.x == 0 || scale.y == 0) return fail("lake scale must be finite and nonzero");
    if (!(outline.chord_error >= 0.001f && outline.chord_error <= 10)) return fail("chord_error must be between 0.001 and 10 metres");
    if (outline.smooth.size() > outline.islands.size() + 1) return fail("more smooth flags than rings");
    if (outline.points.size() > kMaxEdges) return fail("too many lake points");
    for (const Vec2 p : outline.points) if (!std::isfinite(p.x) || !std::isfinite(p.y)) return fail("a lake point is not finite");
    std::vector<std::size_t> starts{0};
    for (std::size_t k = 0; k <= outline.islands.size(); ++k) {
        const std::size_t first = k ? outline.islands[k - 1] : 0, end = k < outline.islands.size() ? outline.islands[k] : outline.points.size();
        if (end > outline.points.size() || end < first + 3) return fail("each lake ring needs at least three points");
        const auto at = [&](std::size_t i) { return outline.points[first + i % (end - first)]; };
        const auto smooth = k < outline.smooth.size() ? outline.smooth[k] : 0;
        if (smooth > 1) return fail("smooth must be 0 or 1");
        std::vector<Vec2> ring;
        for (std::size_t i = 0; i < end - first; ++i) {
            const Point a = wide(at(i)), b = wide(at(i + 1));
            if (a.x == b.x && a.z == b.z) return fail("repeated lake point");
            if (!smooth) ring.push_back(at(i));
            else if (!flatten(ring, a, handle(a, b, wide(at(i + end - first - 1))), handle(b, a, wide(at(i + 2))), b,
                              scale, double(outline.chord_error) * double(outline.chord_error), 24)) return fail("increase chord_error for this lake");
        }
        if (lake.edges.size() + ring.size() > kMaxEdges) return fail("a lake may have at most 65536 segments");
        double area = 0;
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const Vec2 p = ring[i], q = ring[(i + 1) % ring.size()], r = ring[(i + 2) % ring.size()];
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || on(p, q, r) || on(q, r, p)) return fail("a lake edge folds back on itself");
            area += cross(ring.front(), p, q);
        }
        if (area == 0) return fail("a lake ring has no area");
        if ((area < 0) != (k != 0)) std::reverse(ring.begin(), ring.end());
        for (std::size_t i = 0; i < ring.size(); ++i) lake.edges.push_back({ring[i], ring[(i + 1) % ring.size()]});
        starts.push_back(lake.edges.size());
    }
    lake.lo = lake.hi = lake.edges.front().a;
    for (const auto& e : lake.edges) {
        lake.lo = {std::min(lake.lo.x, e.a.x), std::min(lake.lo.y, e.a.y)};
        lake.hi = {std::max(lake.hi.x, e.a.x), std::max(lake.hi.y, e.a.y)};
    }
    lake.bands.resize(std::clamp<std::size_t>(lake.edges.size() / 4, 8, 1024));
    for (std::size_t k = 1; k < starts.size(); ++k) {
        const auto first = starts[k - 1], end = starts[k];
        for (std::size_t i = first; i < end; ++i) {
            const Edge& e = lake.edges[i];
            const auto begin_band = lake.band(double(std::min(e.a.y, e.b.y))), last = lake.band(double(std::max(e.a.y, e.b.y)));
            for (std::size_t j = begin_band; j <= last; ++j) {
                for (const std::size_t other : lake.bands[j]) {
                    if ((i > first && other == i - 1) || (other == first && i == end - 1)) continue;
                    if (meets(e, lake.edges[other])) return fail("lake edges touch or cross at segment " + std::to_string(i));
                }
                lake.bands[j].push_back(static_cast<std::uint32_t>(i));
            }
        }
        if (k == 1) continue;
        for (std::size_t j = 1; j + 1 < starts.size(); ++j) {
            if (j == k) continue;
            const auto ring = std::span<const Edge>(lake.edges).subspan(starts[j - 1], starts[j] - starts[j - 1]);
            if (inside(ring, lake.edges[first].a) != (j == 1)) return fail("islands must be inside the shore and outside one another");
        }
    }
    lake.key = core::xxh64(lake.edges.data(), lake.edges.size() * sizeof(Edge), 0x1A4E);
    return lake;
}

// Cut at each vertex height. The intervals between sorted crossings alternate water and land, including islands.
std::vector<Vec2> LakeShape::triangles(std::uint32_t divisions) const {
    std::vector<Vec2> out;
    if (bands.empty()) return out;
    std::vector<float> rows;
    for (const Edge& e : edges) rows.push_back(e.a.y);
    for (std::uint32_t i = 1; i < divisions; ++i) rows.push_back(std::lerp(lo.y, hi.y, float(i) / float(divisions)));
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    const auto at = [](const Edge& e, float z) {
        if (z == e.a.y) return e.a.x;
        if (z == e.b.y) return e.b.x;
        const double t = (double(z) - double(e.a.y)) / (double(e.b.y) - double(e.a.y));
        return static_cast<float>(std::lerp(double(e.a.x), double(e.b.x), t));
    };
    // Share cuts on a row even where the next strip splits at an inlet.
    const auto line = [&](float z, std::vector<float>& cuts) {
        cuts.clear();
        for (auto id : bands[band(double(z))]) {
            const Edge& e = edges[id];
            if (e.a.y == z) cuts.push_back(e.a.x);
            if ((e.a.y > z) != (e.b.y > z)) cuts.push_back(at(e, z));
        }
        for (std::uint32_t i = 1; i < divisions; ++i) cuts.push_back(std::lerp(lo.x, hi.x, float(i) / float(divisions)));
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    };
    const auto points = [&](const std::vector<float>& cuts, float z, const Edge& left, const Edge& right, std::vector<Vec2>& side) {
        const float a = at(left, z), b = at(right, z);
        side.clear();
        side.push_back({a, z});
        for (auto it = std::upper_bound(cuts.begin(), cuts.end(), a); it != cuts.end() && *it < b; ++it) side.push_back({*it, z});
        if (b > a) side.push_back({b, z});
    };
    std::vector<float> low, high;
    std::vector<Vec2> a, b;
    std::vector<std::uint32_t> active;
    line(rows.front(), high);
    for (std::size_t k = 1; k < rows.size(); ++k) {
        const float z0 = rows[k - 1], z1 = rows[k];
        low.swap(high);
        line(z1, high);
        active.clear();
        for (auto id : bands[band((double(z0) + double(z1)) * 0.5)]) {
            const Edge& e = edges[id];
            if (std::min(e.a.y, e.b.y) <= z0 && std::max(e.a.y, e.b.y) >= z1) active.push_back(id);
        }
        const auto middle = [&](std::uint32_t i) { return double(at(edges[i], z0)) + double(at(edges[i], z1)); };
        std::sort(active.begin(), active.end(), [&](auto i, auto j) { return middle(i) < middle(j); });
        for (std::size_t s = 1; s < active.size(); s += 2) {
            const Edge& left = edges[active[s - 1]], &right = edges[active[s]];
            points(low, z0, left, right, a);
            points(high, z1, left, right, b);
            std::size_t i = 0, j = 0;
            while (i + 1 < a.size() || j + 1 < b.size()) {
                const bool advance = j + 1 == b.size() || (i + 1 < a.size() && std::fabs(a[i + 1].x - b[j].x) < std::fabs(b[j + 1].x - a[i].x));
                out.insert(out.end(), {a[i], b[j], advance ? a[i + 1] : b[j + 1]});
                if (advance) ++i;
                else ++j;
            }
        }
    }
    return out;
}

}  // namespace jage::water
