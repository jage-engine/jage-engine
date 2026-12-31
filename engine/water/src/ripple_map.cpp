#include "ripple_map.hpp"

#include "fall_render.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/spline/spline.hpp"

namespace jage::water::detail {
namespace {

struct Point { float x = 0, z = 0; };
using Triangle = std::array<Point, 3>;
struct Edge { Point a, b; };

// an outline edge as its start, its run and one over its squared length
struct Segment { Point from; float dx = 0, dz = 0, inverse = 0; };

float distance2(Point p, const Segment& s) {
    const float t = std::clamp(((p.x - s.from.x) * s.dx + (p.z - s.from.z) * s.dz) * s.inverse, 0.0f, 1.0f);
    const float x = p.x - (s.from.x + s.dx * t), z = p.z - (s.from.z + s.dz * t);
    return x * x + z * z;
}

// grows lo and hi by the part of a triangle inside the box from -half to half; false when none is
bool grow(const Triangle& t, const float (&half)[2], float (&lo)[2], float (&hi)[2]) {
    std::array<Point, 8> polygon{t[0], t[1], t[2]};
    std::size_t count = 3;
    for (int side = 0; side < 4 && count > 0; ++side) {
        const auto within = [&](Point p) { return side == 0 ? half[0] + p.x : side == 1 ? half[0] - p.x : side == 2 ? half[1] + p.z : half[1] - p.z; };
        std::array<Point, 8> cut{};
        std::size_t kept = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const Point a = polygon[i], b = polygon[(i + 1) % count];
            const float da = within(a), db = within(b);
            if (da >= 0) cut[kept++] = a;
            if ((da >= 0) != (db >= 0)) cut[kept++] = {a.x + (b.x - a.x) * (da / (da - db)), a.z + (b.z - a.z) * (da / (da - db))};
        }
        polygon = cut;
        count = kept;
    }
    for (std::size_t i = 0; i < count; ++i) {
        lo[0] = std::min(lo[0], polygon[i].x);
        lo[1] = std::min(lo[1], polygon[i].z);
        hi[0] = std::max(hi[0], polygon[i].x);
        hi[1] = std::max(hi[1], polygon[i].z);
    }
    return count > 0;
}

// a river's surface as it is drawn, in the lake's box and as far as it lies about the lake's surface: its triangles and its outline
struct Ribbons { std::vector<Triangle> triangles; std::vector<Edge> outline; };

// points of a river in the lake's box, and how far each stands over the lake's surface, metres
class Placed {
public:
    Placed(const Neighbours::Body& lake, std::size_t count) : l_(*lake.transform), half_(lake.water->size.y / 2), box_(scene::Mat4::trs(l_.position, l_.rotation, l_.scale)),
                                                              back_(scene::Mat4::rotation(schema::Quat{-l_.rotation.x, -l_.rotation.y, -l_.rotation.z, l_.rotation.w})) {
        at_.reserve(count);
        over_.reserve(count);
    }
    void add(Vec3 p) {
        const Vec3 r = back_.transform_point({p.x - l_.position.x, p.y - l_.position.y, p.z - l_.position.z});
        const Point q{r.x / l_.scale.x, r.z / l_.scale.z};
        at_.push_back(q);
        over_.push_back(p.y - box_.transform_point({q.x, half_, q.z}).y);
        lo_ = {std::min(lo_.x, q.x), std::min(lo_.z, q.z)};
        hi_ = {std::max(hi_.x, q.x), std::max(hi_.z, q.z)};
    }
    [[nodiscard]] bool reaches(const float (&inner)[2]) const { return hi_.x >= -inner[0] && lo_.x <= inner[0] && hi_.z >= -inner[1] && lo_.z <= inner[1]; }
    [[nodiscard]] Point operator[](std::size_t i) const { return at_[i]; }
    void triangle(std::size_t a, std::size_t b, std::size_t c, Ribbons& out) const { if (seen({a, b, c})) out.triangles.push_back({at_[a], at_[b], at_[c]}); }
    void edge(std::size_t a, std::size_t b, Ribbons& out) const { if (seen({a, b})) out.outline.push_back({at_[a], at_[b]}); }

private:
    // a ribbon may lie 5 cm under and a metre over the lake's surface to be seen on it
    [[nodiscard]] bool seen(std::initializer_list<std::size_t> of) const {
        float low = over_[*of.begin()], high = low;
        for (const std::size_t i : of) { low = std::min(low, over_[i]); high = std::max(high, over_[i]); }
        return high >= -0.05f && low <= 1.0f;
    }
    const scene::Transform& l_;
    float half_;
    scene::Mat4 box_, back_;
    std::vector<Point> at_;
    std::vector<float> over_;
    Point lo_{std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()}, hi_{-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};
};

// a sweep's ribbon; none when it lies outside `inner`
void add_ribbon(const spline::SweepMesh& m, const scene::Transform& t, const Neighbours::Body& lake, const float (&inner)[2], Ribbons& out) {
    const std::uint32_t stride = m.ring_stride, rings = m.ring_count;
    const std::size_t body = m.body_vertices > 0 ? m.body_vertices : m.positions.size();
    if (stride < 2 || rings < 2 || body < std::size_t{stride} * rings || m.positions.size() < body || m.uvs.size() < body) return;
    const scene::Mat4 river = scene::Mat4::trs(t.position, t.rotation, t.scale);
    Placed at(lake, body);
    for (std::size_t i = 0; i < body; ++i) at.add(river.transform_point(m.positions[i]));
    if (!at.reaches(inner)) return;
    for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3)
        if (const std::size_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2]; a < body && b < body && c < body) at.triangle(a, b, c, out);
    // the outline: the banks at the least and greatest u, and the first and last ring unless the ribbon closes
    std::size_t least = 0, most = 0;
    for (std::size_t k = 1; k < stride; ++k) {
        if (m.uvs[k].x < m.uvs[least].x) least = k;
        if (m.uvs[k].x > m.uvs[most].x) most = k;
    }
    for (std::size_t r = 0; r + 1 < rings; ++r)
        for (const std::size_t k : {least, most}) at.edge(r * stride + k, (r + 1) * stride + k, out);
    const std::size_t last = std::size_t{rings - 1} * stride;
    if (std::fabs(at[least].x - at[last + least].x) + std::fabs(at[least].z - at[last + least].z) < 1e-3f) return;
    for (const std::size_t ring : {std::size_t{0}, last})
        for (std::size_t k = 0; k + 1 < stride; ++k) at.edge(ring + k, ring + k + 1, out);
}

// a river's baked sheet, the pairs of bands that are drawn; an end where the pair before or after is not
void add_sheet(const Neighbours::Body& river, const Neighbours::Body& lake, const float (&inner)[2], Ribbons& out) {
    const std::size_t bands = river.sheet.data->field.sheet.size();
    Placed at(lake, 4 * bands);
    std::vector<std::size_t> drawn;
    for (std::size_t k = 1; k < bands; ++k) {
        core::Vec3d corners[4];
        if (!sheet_corners(river.sheet, river.falls.get(), *river.transform, k, corners)) continue;
        drawn.push_back(k);
        for (const core::Vec3d& p : corners) at.add({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)});
    }
    if (!at.reaches(inner)) return;
    for (std::size_t n = 0; n < drawn.size(); ++n) {
        const std::size_t i = 4 * n;
        at.triangle(i, i + 1, i + 2, out);
        at.triangle(i + 3, i + 2, i + 1, out);
        at.edge(i, i + 2, out);
        at.edge(i + 1, i + 3, out);
        if (n == 0 || drawn[n - 1] + 1 != drawn[n]) at.edge(i, i + 1, out);
        if (n + 1 == drawn.size() || drawn[n] + 1 != drawn[n + 1]) at.edge(i + 2, i + 3, out);
    }
}

}  // namespace

RippleMapState ripple_map(ecs::World& world, std::span<const Neighbours::Body> bodies, const Neighbours::Body& lake, float edge, std::uint64_t& shape, RippleMap& out) {
    const std::uint64_t before = std::exchange(shape, 0);
    const Water& w = *lake.water;
    const scene::Transform& t = *lake.transform;
    const float half[2] = {std::fabs(w.size.x) / 2, std::fabs(w.size.z) / 2}, scale[2] = {std::fabs(t.scale.x), std::fabs(t.scale.z)};
    if (!(half[0] > 0) || !(half[1] > 0) || !(scale[0] > 1e-6f) || !(scale[1] > 1e-6f) || !(edge > 0)) return RippleMapState::None;
    // a ribbon ending on a side touches the box and is the sides' affair: it has to reach a centimetre in
    const float inner[2] = {half[0] - std::min(0.01f / scale[0], 0.25f * half[0]), half[1] - std::min(0.01f / scale[1], 0.25f * half[1])};
    std::vector<Ribbons> ribbons;
    const float box[5] = {half[0], half[1], scale[0], scale[1], edge};
    std::uint64_t key = core::xxh64(box, sizeof box);
    for (const Neighbours::Body& b : bodies) {
        const Water& o = *b.water;
        if (o.kind != WaterKind::River || (drawn_ripple_scale(o.ripple_scale) == drawn_ripple_scale(w.ripple_scale) && drawn_ripple_strength(o.ripple_strength) == drawn_ripple_strength(w.ripple_strength))) continue;
        Ribbons one;
        if (b.sheet.data) {
            add_sheet(b, lake, inner, one);
        } else if (b.falls) {
            // the reaches it is drawn in: no ribbon hangs down a drop
            const spline::SplineSweep* sweep = world.get_read<spline::SplineSweep>(b.entity);
            const spline::Curve* curve = sweep != nullptr ? spline::curve_of(world, b.entity) : nullptr;
            if (curve == nullptr) continue;
            const spline::SweepParams params = spline::sweep_params(*sweep);
            for (const std::vector<spline::Frame>& frames : river_reaches(*b.falls, *b.transform)) add_ribbon(spline::sweep_rings(*curve, params, frames), *b.transform, lake, inner, one);
        } else if (const std::shared_ptr<const spline::SweepMesh> mesh = spline::sweep_of(world, b.entity)) {
            add_ribbon(*mesh, *b.transform, lake, inner, one);
        }
        if (one.triangles.empty()) continue;
        key = core::xxh64(one.triangles.data(), one.triangles.size() * sizeof(Triangle), key);
        key = core::xxh64(one.outline.data(), one.outline.size() * sizeof(Edge), key);
        ribbons.push_back(std::move(one));
    }
    shape = key;
    if (key == before) return RippleMapState::Same;
    float lo[2] = {half[0], half[1]}, hi[2] = {-half[0], -half[1]};
    Ribbons all;
    for (const Ribbons& one : ribbons) {
        bool reaches = false;
        for (const Triangle& tri : one.triangles) reaches = grow(tri, inner, lo, hi) || reaches;
        if (!reaches) continue;
        all.triangles.insert(all.triangles.end(), one.triangles.begin(), one.triangles.end());
        all.outline.insert(all.outline.end(), one.outline.begin(), one.outline.end());
    }
    if (all.triangles.empty()) return RippleMapState::None;
    // the map covers the overlap and the widest band beside it; its corners are its first and last texels' centres
    const float reach = 1.5f * edge;
    constexpr float kLast = static_cast<float>(kRippleMapSize - 1);
    float from[2], step[2], packed[2];
    for (int k = 0; k < 2; ++k) {
        const float a = std::clamp((lo[k] - 1.6f * edge + half[k]) / (2 * half[k]), 0.0f, 1.0f), b = std::clamp((hi[k] + 1.6f * edge + half[k]) / (2 * half[k]), 0.0f, 1.0f);
        const float first = std::min(std::floor(a * 4095.0f), 4094.0f), last = std::clamp(std::ceil(b * 4095.0f), first + 1.0f, 4095.0f);
        packed[k] = first * 4096.0f + last;
        from[k] = (first / 4095.0f * 2 - 1) * half[k];
        step[k] = (last - first) / 4095.0f * 2 * half[k] / kLast;
    }
    out.range = {packed[0], packed[1]};
    std::vector<Segment> outline;
    outline.reserve(all.outline.size());
    for (const Edge& e : all.outline) {
        const float dx = e.b.x - e.a.x, dz = e.b.z - e.a.z, length2 = dx * dx + dz * dz;
        outline.push_back({e.a, dx, dz, length2 > 1e-12f ? 1 / length2 : 0.0f});
    }
    // every texel's nearest segment: true within a texel and a half of one, from there each texel takes the nearest of its neighbours',
    // forwards and back, and steps along the outline while that comes nearer
    constexpr std::uint32_t kNone = ~0u;
    constexpr int kSize = static_cast<int>(kRippleMapSize);
    std::vector<float> nearest(std::size_t{kRippleMapSize} * kRippleMapSize, reach * reach);
    std::vector<std::uint32_t> owner(nearest.size(), kNone);
    const auto index = [](int i, int j) { return static_cast<std::size_t>(j) * kRippleMapSize + static_cast<std::size_t>(i); };
    const auto centre = [&](int i, int j) { return Point{from[0] + static_cast<float>(i) * step[0], from[1] + static_cast<float>(j) * step[1]}; };
    // the texels from the first centre at or past `a` to the last at or before `b`, `wider` texels more at both ends; none for no number
    const auto whole = [](float v, int least, int most) { return !(v >= static_cast<float>(least)) ? least : v >= static_cast<float>(most) ? most : static_cast<int>(v); };
    const auto texels = [&](float a, float b, int k, float wider, int (&range)[2]) {
        range[0] = whole(std::ceil((a - from[k]) / step[k] - wider), 0, kSize);
        range[1] = whole(std::floor((b - from[k]) / step[k] + wider), -1, kSize - 1);
    };
    const auto take = [&](std::size_t to, Point p, std::uint32_t segment) {
        if (segment >= outline.size() || segment == owner[to]) return false;
        const float d = distance2(p, outline[segment]);
        if (!(d < nearest[to])) return false;
        nearest[to] = d;
        owner[to] = segment;
        return true;
    };
    int is[2], js[2];
    for (std::uint32_t s = 0; s < outline.size(); ++s) {
        const Edge& e = all.outline[s];
        texels(std::min(e.a.x, e.b.x), std::max(e.a.x, e.b.x), 0, 1.5f, is);
        texels(std::min(e.a.z, e.b.z), std::max(e.a.z, e.b.z), 1, 1.5f, js);
        for (int j = js[0]; j <= js[1]; ++j)
            for (int i = is[0]; i <= is[1]; ++i) (void)take(index(i, j), centre(i, j), s);
        // a segment beside the map is nearest to what lies behind the border facing it
        const float low[2] = {std::min(e.a.x, e.b.x), std::min(e.a.z, e.b.z)}, high[2] = {std::max(e.a.x, e.b.x), std::max(e.a.z, e.b.z)};
        for (int k = 0; k < 2; ++k)
            for (const int border : {0, kSize - 1}) {
                const float gap = border == 0 ? from[k] - high[k] : low[k] - (from[k] + kLast * step[k]);
                if (!(gap > 0 && gap < reach)) continue;
                for (int n = 0; n < kSize; ++n) {
                    const int i = k == 0 ? border : n, j = k == 0 ? n : border;
                    (void)take(index(i, j), centre(i, j), s);
                }
            }
    }
    for (const int way : {1, -1}) {
        const int first = way > 0 ? 0 : kSize - 1;
        for (int j = first; j >= 0 && j < kSize; j += way) {
            const bool above = j != first;
            for (int i = first; i >= 0 && i < kSize; i += way) {
                const std::size_t at = index(i, j);
                const Point p = centre(i, j);
                if (i != first) (void)take(at, p, owner[index(i - way, j)]);
                for (int k = -1; above && k <= 1; ++k)
                    if (i + k >= 0 && i + k < kSize) (void)take(at, p, owner[index(i + k, j - way)]);
            }
            for (int i = kSize - 1 - first - way; i >= 0 && i < kSize; i -= way) (void)take(index(i, j), centre(i, j), owner[index(i + way, j)]);
        }
    }
    for (int j = 0; j < kSize; ++j)
        for (int i = 0; i < kSize; ++i) {
            const std::size_t at = index(i, j);
            const Point p = centre(i, j);
            const auto along = [&] {  // the outline's edges run by banks in turn: a bank's next one is one or two on
                for (const int by : {1, 2, -1, -2})
                    if (take(at, p, owner[at] + static_cast<std::uint32_t>(by))) return true;
                return false;
            };
            while (owner[at] != kNone && along()) {}
        }
    // the texels on a ribbon, row by row through each triangle; a thousandth of a texel closes the seam between two
    std::vector<std::uint8_t> inside(nearest.size(), 0);
    for (const Triangle& tri : all.triangles) {
        const auto [z0, z1] = std::minmax({tri[0].z, tri[1].z, tri[2].z});
        texels(z0, z1, 1, 1.0f, js);
        for (int j = js[0]; j <= js[1]; ++j) {
            const float z = centre(0, j).z;
            float x0 = std::numeric_limits<float>::infinity(), x1 = -x0;
            for (std::size_t k = 0; k < 3; ++k) {
                const Point a = tri[k], b = tri[(k + 1) % 3];
                if (z < std::min(a.z, b.z) || z > std::max(a.z, b.z)) continue;
                const float xa = a.z == b.z ? a.x : a.x + (b.x - a.x) * ((z - a.z) / (b.z - a.z)), xb = a.z == b.z ? b.x : xa;
                x0 = std::min({x0, xa, xb});
                x1 = std::max({x1, xa, xb});
            }
            if (x0 > x1) continue;
            texels(x0, x1, 0, 1e-3f, is);
            for (int i = is[0]; i <= is[1]; ++i) inside[index(i, j)] = 1;
        }
    }
    out.texels.resize(nearest.size());
    for (std::size_t i = 0; i < nearest.size(); ++i) out.texels[i] = assets::half_from_float((inside[i] != 0 ? -1.0f : 1.0f) * std::sqrt(nearest[i]) / reach);
    return RippleMapState::Made;
}

}  // namespace jage::water::detail
