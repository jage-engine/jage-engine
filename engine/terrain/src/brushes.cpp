#include "edit_internal.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <limits>
#include <span>

#include "jage/core/detmath.hpp"

namespace jage::terrain {
namespace {
double ramp_t(const Stroke& s, double x, double z) {
    const double dx = s.end_x - s.x, dz = s.end_z - s.z;
    const double length2 = dx * dx + dz * dz;
    return length2 > 0 ? std::clamp(((x - s.x) * dx + (z - s.z) * dz) / length2, 0.0, 1.0) : 0;
}
std::uint32_t noise_hash(std::uint32_t x, std::uint32_t z, std::uint32_t seed) {
    std::uint32_t h = seed ^ (x * 0x9e3779b9u) ^ (z * 0x85ebca6bu);
    h ^= h >> 16; h *= 0x7feb352du; h ^= h >> 15; h *= 0x846ca68bu; h ^= h >> 16;
    return h;
}
double lattice_noise_at(double x, double z, std::uint32_t seed) {
    static constexpr double d = 0.70710678118654752;
    static constexpr double kDirections[8][2] = {{1, 0}, {d, d}, {0, 1}, {-d, d}, {-1, 0}, {-d, -d}, {0, -1}, {d, -d}};
    const double fx = std::floor(x), fz = std::floor(z), tx = x - fx, tz = z - fz;
    const auto ix = static_cast<std::uint32_t>(static_cast<std::int64_t>(fx)), iz = static_cast<std::uint32_t>(static_cast<std::int64_t>(fz));
    const auto corner = [&](std::uint32_t ox, std::uint32_t oz) {
        const double* g = kDirections[noise_hash(ix + ox, iz + oz, seed) >> 29];
        return g[0] * (tx - ox) + g[1] * (tz - oz);
    };
    const auto fade = [](double t) { return t * t * t * (t * (t * 6 - 15) + 10); };
    const double u = fade(tx), v = fade(tz);
    const double a = corner(0, 0), b = corner(1, 0), c = corner(0, 1), e = corner(1, 1);
    const double low = a + (b - a) * u, high = c + (e - c) * u;
    return (low + (high - low) * v) * 1.4142135623730951;
}
// The noise brush's value at a global sample: white without a scale, octaves of gradient noise with one.
float noise_at(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing) {
    if (s.scale == 0) return static_cast<float>(noise_hash(x, z, s.seed) >> 8) * 0x1p-23f - 1.0f;
    double sum = 0, height = 1, heights = 0, width = static_cast<double>(s.scale) / static_cast<double>(spacing);
    for (std::uint32_t o = 0; o < s.octaves; ++o) {
        sum += lattice_noise_at(static_cast<double>(x) / width, static_cast<double>(z) / width, s.seed + o * 0x9e3779b9u) * height;
        heights += height;
        height *= 0.5;
        width *= 0.5;
    }
    return static_cast<float>(sum / heights);
}
bool blend(Brush brush) { return brush == Brush::Smooth || brush == Brush::Flatten || brush == Brush::Ramp || brush == Brush::Stamp || brush == Brush::Paint || brush == Brush::Hole; }

std::string ring_name(int ring) { return ring < 0 ? "outline" : "hole " + std::to_string(ring); }

double orient(const Point2& a, const Point2& b, const Point2& c) noexcept {
    return (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x);
}
bool on_segment(const Point2& a, const Point2& b, const Point2& p) noexcept {
    return p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) && p.z >= std::min(a.z, b.z) && p.z <= std::max(a.z, b.z);
}
bool segments_intersect(const Point2& a, const Point2& b, const Point2& c, const Point2& d) noexcept {
    if (std::max(a.x, b.x) < std::min(c.x, d.x) || std::max(c.x, d.x) < std::min(a.x, b.x) ||
        std::max(a.z, b.z) < std::min(c.z, d.z) || std::max(c.z, d.z) < std::min(a.z, b.z)) return false;
    const double o1 = orient(a, b, c), o2 = orient(a, b, d), o3 = orient(c, d, a), o4 = orient(c, d, b);
    if (((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0)) && ((o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0))) return true;
    return (o1 == 0 && on_segment(a, b, c)) || (o2 == 0 && on_segment(a, b, d)) ||
           (o3 == 0 && on_segment(c, d, a)) || (o4 == 0 && on_segment(c, d, b));
}

bool point_in_ring(double px, double pz, std::span<const Point2> ring) noexcept {
    bool inside = false;
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Point2& a = ring[i];
        const Point2& b = ring[(i + 1) % n];
        if ((a.z > pz) != (b.z > pz)) {
            const double x_int = a.x + (pz - a.z) * (b.x - a.x) / (b.z - a.z);
            if (px < x_int) inside = !inside;
        }
    }
    return inside;
}

double segment_distance_sq(double px, double pz, const Point2& a, const Point2& b, double spacing) noexcept {
    const double abx = (b.x - a.x) * spacing, abz = (b.z - a.z) * spacing;
    const double apx = (px - a.x) * spacing, apz = (pz - a.z) * spacing;
    const double len2 = abx * abx + abz * abz;
    double t = 0.0;
    if (len2 > 0.0) t = std::clamp((apx * abx + apz * abz) / len2, 0.0, 1.0);
    const double rx = apx - abx * t, rz = apz - abz * t;
    return rx * rx + rz * rz;
}

double ring_distance_sq(double px, double pz, std::span<const Point2> ring, double spacing) noexcept {
    double best = std::numeric_limits<double>::infinity();
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i) {
        const double d2 = segment_distance_sq(px, pz, ring[i], ring[(i + 1) % n], spacing);
        if (d2 < best) best = d2;
    }
    return best;
}

double falloff_curve(Falloff falloff, double t) noexcept {
    if (t <= 0.0) return 0.0;
    if (falloff == Falloff::Constant) return 1.0;
    if (t >= 1.0) return 1.0;
    return falloff == Falloff::Linear ? t : (t * t) * (3.0 - 2.0 * t);
}

bool check_ring(std::span<const Point2> ring, int ring_index, PolygonIssue& issue) {
    const std::string name = ring_name(ring_index);
    if (ring.size() < 3 || ring.size() > kMaxPolygonPoints) {
        issue = PolygonIssue{ring_index, -1, -1, -1, name + " needs 3 to " + std::to_string(kMaxPolygonPoints) + " points"};
        return false;
    }
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isfinite(ring[i].x) || !std::isfinite(ring[i].z) || std::abs(ring[i].x) > 1073741824.0 || std::abs(ring[i].z) > 1073741824.0) {
            issue = PolygonIssue{ring_index, static_cast<int>(i), -1, -1, name + " vertex " + std::to_string(i) + " must be finite global sample coordinates within 2^30"};
            return false;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const Point2& a = ring[i];
        const Point2& b = ring[(i + 1) % n];
        const double dx = b.x - a.x, dz = b.z - a.z;
        if (dx * dx + dz * dz <= 1e-18) {
            issue = PolygonIssue{ring_index, static_cast<int>(i), -1, -1, name + " edge " + std::to_string(i) + " is degenerate (zero length)"};
            return false;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = (i + 1) % n, k = (i + 2) % n;
        const double ux = ring[j].x - ring[i].x, uz = ring[j].z - ring[i].z;
        const double vx = ring[k].x - ring[j].x, vz = ring[k].z - ring[j].z;
        const double cross = ux * vz - uz * vx;
        const double dot = ux * vx + uz * vz;
        const double scale = std::sqrt((ux * ux + uz * uz) * (vx * vx + vz * vz));
        if (dot < 0.0 && std::abs(cross) <= 1e-12 * scale) {
            issue = PolygonIssue{ring_index, static_cast<int>(i), ring_index, static_cast<int>(j),
                                 name + " edges " + std::to_string(i) + " and " + std::to_string(j) + " fold back on each other"};
            return false;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const Point2& a = ring[i];
        const Point2& b = ring[(i + 1) % n];
        for (std::size_t j = i + 2; j < n; ++j) {
            if (i == 0 && j + 1 == n) continue;
            if (segments_intersect(a, b, ring[j], ring[(j + 1) % n])) {
                issue = PolygonIssue{ring_index, static_cast<int>(i), ring_index, static_cast<int>(j),
                                     name + " edges " + std::to_string(i) + " and " + std::to_string(j) + " cross"};
                return false;
            }
        }
    }
    double area2 = 0.0;
    const Point2& p0 = ring[0];
    for (std::size_t i = 0; i < n; ++i) {
        const Point2& a = ring[i];
        const Point2& b = ring[(i + 1) % n];
        area2 += (a.x - p0.x) * (b.z - p0.z) - (b.x - p0.x) * (a.z - p0.z);
    }
    if (std::abs(area2) <= 1e-9) {
        issue = PolygonIssue{ring_index, 0, -1, -1, name + " edge 0 is degenerate (zero area)"};
        return false;
    }
    return true;
}

bool check_rings_disjoint(std::span<const Point2> a, int ring_a, std::span<const Point2> b, int ring_b, PolygonIssue& issue) {
    const std::size_t na = a.size(), nb = b.size();
    for (std::size_t i = 0; i < na; ++i)
        for (std::size_t j = 0; j < nb; ++j)
            if (segments_intersect(a[i], a[(i + 1) % na], b[j], b[(j + 1) % nb])) {
                issue = PolygonIssue{ring_a, static_cast<int>(i), ring_b, static_cast<int>(j),
                                     ring_name(ring_a) + " edge " + std::to_string(i) + " crosses " + ring_name(ring_b) + " edge " + std::to_string(j)};
                return false;
            }
    return true;
}

float polygon_weight(const Polygon& r, Falloff falloff, double px, double pz, double spacing) noexcept {
    const double fin = static_cast<double>(r.falloff_in), fout = static_cast<double>(r.falloff_out);
    double t_hole = 1.0;
    if (!r.holes.empty()) {
        double hole_d2 = std::numeric_limits<double>::infinity();
        for (const auto& hole : r.holes) {
            const double d2 = ring_distance_sq(px, pz, hole, spacing);
            if (d2 == 0.0 || point_in_ring(px, pz, hole)) return 0.0f;
            if (d2 < hole_d2) hole_d2 = d2;
        }
        if (fin > 0.0) t_hole = std::clamp(std::sqrt(hole_d2) / fin, 0.0, 1.0);
    }
    const double out_d2 = ring_distance_sq(px, pz, r.outline, spacing);
    const bool in_out = out_d2 == 0.0 ? true : point_in_ring(px, pz, r.outline);
    const double d_out = std::sqrt(out_d2);
    if (!in_out && d_out > fout) return 0.0f;
    if (falloff == Falloff::Constant) return 1.0f;
    const double band = fin + fout;
    double t_out = 0.0;
    if (band > 0.0) {
        const double sd_out = in_out ? d_out : -d_out;
        t_out = std::clamp((sd_out + fout) / band, 0.0, 1.0);
    } else {
        t_out = in_out ? 1.0 : 0.0;
    }
    return static_cast<float>(falloff_curve(falloff, std::min(t_out, t_hole)));
}

void build_ring_data(std::span<const Point2> ring, detail::RingData& out) {
    out = detail::RingData{};
    const std::size_t n = ring.size();
    out.edges.reserve(n);
    out.min_x = out.max_x = ring[0].x;
    out.min_z = out.max_z = ring[0].z;
    for (std::size_t i = 0; i < n; ++i) {
        const Point2& a = ring[i];
        const Point2& b = ring[(i + 1) % n];
        detail::Edge e{a, b, std::min(a.x, b.x), std::max(a.x, b.x), std::min(a.z, b.z), std::max(a.z, b.z)};
        out.min_x = std::min(out.min_x, e.min_x); out.max_x = std::max(out.max_x, e.max_x);
        out.min_z = std::min(out.min_z, e.min_z); out.max_z = std::max(out.max_z, e.max_z);
        out.edges.push_back(e);
    }
}

void prepare_ring_row(detail::RingData& ring, double z, double pad) {
    ring.crossings.clear();
    ring.active.clear();
    const std::size_t n = ring.edges.size();
    for (std::size_t i = 0; i < n; ++i) {
        const detail::Edge& e = ring.edges[i];
        if ((e.a.z > z) != (e.b.z > z)) ring.crossings.push_back(e.a.x + (z - e.a.z) * (e.b.x - e.a.x) / (e.b.z - e.a.z));
        if (z >= e.min_z - pad && z <= e.max_z + pad) ring.active.push_back(i);
    }
    std::sort(ring.crossings.begin(), ring.crossings.end());
}

bool row_inside(const detail::RingData& ring, double x) noexcept {
    const auto it = std::upper_bound(ring.crossings.begin(), ring.crossings.end(), x);
    return (static_cast<std::size_t>(ring.crossings.end() - it) & 1u) != 0u;
}
std::uint32_t bound_sample(double v, std::uint32_t last) noexcept {
    return static_cast<std::uint32_t>(std::clamp(v, 0.0, static_cast<double>(last)));
}
}  // namespace

void detail::PolygonScan::init(const Polygon& polygon, Falloff curve, double sample_spacing) {
    falloff = curve;
    spacing = sample_spacing;
    fin = static_cast<double>(polygon.falloff_in);
    fout = static_cast<double>(polygon.falloff_out);
    pad_in = fin / spacing + 1e-6;
    pad_out = fout / spacing + 1e-6;
    pad_max = std::max(pad_in, pad_out);
    build_ring_data(polygon.outline, outline);
    holes.resize(polygon.holes.size());
    for (std::size_t i = 0; i < polygon.holes.size(); ++i) build_ring_data(polygon.holes[i], holes[i]);
    active_holes.clear();
}

void detail::PolygonScan::begin_row(double z) {
    prepare_ring_row(outline, z, pad_max);
    active_holes.clear();
    for (std::size_t i = 0; i < holes.size(); ++i) {
        if (z < holes[i].min_z - pad_in || z > holes[i].max_z + pad_in) continue;
        prepare_ring_row(holes[i], z, pad_in);
        active_holes.push_back(i);
    }
}

float detail::PolygonScan::weight(double x, double z) const noexcept {
    double t_hole = 1.0;
    if (!active_holes.empty()) {
        double hole_d2 = std::numeric_limits<double>::infinity();
        for (const std::size_t hi : active_holes) {
            const RingData& h = holes[hi];
            if (x < h.min_x - pad_in || x > h.max_x + pad_in) continue;
            if (row_inside(h, x)) return 0.0f;
            for (const std::size_t ei : h.active) {
                const Edge& e = h.edges[ei];
                if (x < e.min_x - pad_in || x > e.max_x + pad_in) continue;
                const double d2 = segment_distance_sq(x, z, e.a, e.b, spacing);
                if (d2 == 0.0) return 0.0f;
                if (d2 < hole_d2) hole_d2 = d2;
            }
        }
        if (fin > 0.0 && hole_d2 < fin * fin) t_hole = std::clamp(std::sqrt(hole_d2) / fin, 0.0, 1.0);
    }
    const bool in_ray = row_inside(outline, x);
    if (in_ray && fin == 0.0) {
        if (falloff == Falloff::Constant) return 1.0f;
        return static_cast<float>(falloff_curve(falloff, t_hole));
    }
    const double need = in_ray ? pad_in : pad_out;
    double out_d2 = std::numeric_limits<double>::infinity();
    for (const std::size_t ei : outline.active) {
        const Edge& e = outline.edges[ei];
        if (x < e.min_x - need || x > e.max_x + need) continue;
        const double d2 = segment_distance_sq(x, z, e.a, e.b, spacing);
        if (d2 < out_d2) out_d2 = d2;
    }
    const bool in_out = out_d2 == 0.0 ? true : in_ray;
    if (!in_out) {
        if (!std::isfinite(out_d2)) return 0.0f;
        const double d_out = std::sqrt(out_d2);
        if (d_out > fout) return 0.0f;
        if (falloff == Falloff::Constant) return 1.0f;
        const double band = fin + fout;
        const double t_out = band > 0.0 ? std::clamp((-d_out + fout) / band, 0.0, 1.0) : 0.0;
        return static_cast<float>(falloff_curve(falloff, std::min(t_out, t_hole)));
    }
    if (falloff == Falloff::Constant) return 1.0f;
    const double band = fin + fout;
    double t_out = 1.0;
    if (band > 0.0 && out_d2 < fin * fin) {
        const double d_out = std::sqrt(out_d2);
        t_out = std::clamp((d_out + fout) / band, 0.0, 1.0);
    }
    return static_cast<float>(falloff_curve(falloff, std::min(t_out, t_hole)));
}

bool detail::Footprint::init(std::uint32_t last_x, std::uint32_t last_z, std::string& error) {
    if (!stroke_bounds(stroke, spacing, last_x, last_z, x0, z0, x1, z1, error)) return false;
    if (stroke.polygon.active()) scan.init(stroke.polygon, stroke.falloff, static_cast<double>(spacing));
    return true;
}

float detail::brush_delta_with_weight(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing, float weight,
                                      float base, float delta, float smooth_height) noexcept {
    if (s.brush == Brush::Paint || s.brush == Brush::Hole) return delta;
    if (weight == 0 || s.strength == 0) return delta;
    if (s.brush == Brush::Restore) return 0;
    const float amount = weight * s.strength;
    if (s.brush == Brush::Raise) return delta + amount;
    if (s.brush == Brush::Lower) return delta - amount;
    if (s.brush == Brush::Noise) {
        return delta + amount * noise_at(s, x, z, spacing);
    }
    float target = s.height;
    if (s.brush == Brush::Flatten && s.plane.set) {
        const double dx = (static_cast<double>(x) - s.plane.x) * static_cast<double>(spacing);
        const double dz = (static_cast<double>(z) - s.plane.z) * static_cast<double>(spacing);
        target = static_cast<float>(static_cast<double>(s.plane.height) + static_cast<double>(s.plane.slope_x) * dx + static_cast<double>(s.plane.slope_z) * dz);
    }
    if (s.brush == Brush::Smooth) target = smooth_height;
    if (s.brush == Brush::Ramp) target = static_cast<float>(static_cast<double>(s.height) + (static_cast<double>(s.end_height) - static_cast<double>(s.height)) * ramp_t(s, x, z));
    if (s.brush == Brush::Stamp) {
        target = s.stamp.heights[static_cast<std::size_t>(z - s.stamp.z) * s.stamp.width + x - s.stamp.x];
        return stamp_delta(base, delta, target, s.stamp_blend, amount);
    }
    const float height = delta == 0 ? base : base + delta;
    if (s.brush == Brush::Flatten) {
        if (s.mode == FlattenMode::Cut && height <= target) return delta;
        if (s.mode == FlattenMode::Fill && height >= target) return delta;
    }
    const float result = amount == 1 ? target : height + (target - height) * amount;
    const float after = result - base;
    if (s.brush == Brush::Flatten) {
        const float composed = after == 0 ? base : base + after;
        if (s.mode == FlattenMode::Cut && composed > height) return delta;
        if (s.mode == FlattenMode::Fill && composed < height) return delta;
    }
    return after;
}

bool check_polygon(const Polygon& polygon, PolygonIssue& issue) {
    issue = PolygonIssue{};
    if (!std::isfinite(polygon.falloff_in) || polygon.falloff_in < 0 || polygon.falloff_in > 1e9f) {
        issue.message = "region falloff_in must be finite metres in [0, 1e9]";
        return false;
    }
    if (!std::isfinite(polygon.falloff_out) || polygon.falloff_out < 0 || polygon.falloff_out > 1e9f) {
        issue.message = "region falloff_out must be finite metres in [0, 1e9]";
        return false;
    }
    if (polygon.holes.size() > kMaxPolygonHoles) {
        issue.message = "region accepts at most " + std::to_string(kMaxPolygonHoles) + " holes";
        return false;
    }
    if (!check_ring(polygon.outline, -1, issue)) return false;
    for (std::size_t h = 0; h < polygon.holes.size(); ++h) {
        const int hi = static_cast<int>(h);
        if (!check_ring(polygon.holes[h], hi, issue)) return false;
        if (!check_rings_disjoint(polygon.holes[h], hi, polygon.outline, -1, issue)) return false;
        if (!point_in_ring(polygon.holes[h][0].x, polygon.holes[h][0].z, polygon.outline)) {
            issue = PolygonIssue{hi, 0, -1, -1, ring_name(hi) + " lies outside outline"};
            return false;
        }
    }
    for (std::size_t a = 0; a < polygon.holes.size(); ++a) {
        for (std::size_t b = a + 1; b < polygon.holes.size(); ++b) {
            const int ai = static_cast<int>(a), bi = static_cast<int>(b);
            if (!check_rings_disjoint(polygon.holes[a], ai, polygon.holes[b], bi, issue)) return false;
            if (point_in_ring(polygon.holes[a][0].x, polygon.holes[a][0].z, polygon.holes[b])) {
                issue = PolygonIssue{ai, 0, bi, -1, ring_name(ai) + " lies inside " + ring_name(bi)};
                return false;
            }
            if (point_in_ring(polygon.holes[b][0].x, polygon.holes[b][0].z, polygon.holes[a])) {
                issue = PolygonIssue{bi, 0, ai, -1, ring_name(bi) + " lies inside " + ring_name(ai)};
                return false;
            }
        }
    }
    return true;
}

bool check_polygon(const Polygon& polygon, std::string& error) {
    PolygonIssue issue;
    if (check_polygon(polygon, issue)) return true;
    error = issue.message;
    return false;
}

bool check_stroke(const Stroke& s, std::string& error) {
    if (s.brush > Brush::Hole || s.falloff > Falloff::Smooth || s.stamp_blend > StampBlend::Max || s.mode > FlattenMode::Fill) {
        error = "unknown terrain brush, falloff or flatten mode";
        return false;
    }
    if (s.brush != Brush::Flatten && (s.plane.set || s.mode != FlattenMode::Both)) { error = "plane and mode apply only to flatten"; return false; }
    if (s.polygon.active()) {
        if (s.brush == Brush::Stamp) { error = "stamp uses patch, not region"; return false; }
        if (s.brush == Brush::Paint || s.brush == Brush::Hole) { error = "paint and hole take x, z and radius, not region"; return false; }
        if (!check_polygon(s.polygon, error)) return false;
    } else if (!s.polygon.holes.empty() || s.polygon.falloff_in != 0 || s.polygon.falloff_out != 0) {
        error = "region holes and region falloff require an outline";
        return false;
    }
    if (!s.polygon.active() || s.brush == Brush::Ramp) {
        for (const double v : {s.x, s.z, s.end_x, s.end_z})
            if (!std::isfinite(v) || std::abs(v) > 1073741824.0) { error = "brush positions must be finite global sample coordinates within 2^30"; return false; }
    }
    if (!s.polygon.active() && (!std::isfinite(s.radius) || s.radius <= 0 || s.radius > 1e9f)) { error = "radius must be positive finite metres, at most 1e9"; return false; }
    if (!std::isfinite(s.strength) || s.strength < 0 || s.strength > 1e9f || (blend(s.brush) && s.strength > 1)) {
        error = blend(s.brush) ? "strength must be in [0, 1] for a blend brush" : "strength must be finite and in [0, 1e9]";
        return false;
    }
    if (!std::isfinite(s.height) || !std::isfinite(s.end_height) || std::abs(s.height) > 1e9f || std::abs(s.end_height) > 1e9f) { error = "brush heights must be finite metres within 1e9"; return false; }
    if (s.brush == Brush::Flatten && s.plane.set) {
        if (!std::isfinite(s.plane.x) || !std::isfinite(s.plane.z) || std::abs(s.plane.x) > 1073741824.0 || std::abs(s.plane.z) > 1073741824.0) {
            error = "plane x and z must be finite global sample coordinates within 2^30";
            return false;
        }
        if (!std::isfinite(s.plane.height) || std::abs(s.plane.height) > 1e9f) { error = "plane height must be finite metres within 1e9"; return false; }
        if (!std::isfinite(s.plane.slope_x) || !std::isfinite(s.plane.slope_z) || std::abs(s.plane.slope_x) > 1e6f || std::abs(s.plane.slope_z) > 1e6f) {
            error = "plane slope_x and slope_z must be finite metres per metre within 1e6";
            return false;
        }
    }
    if (!std::isfinite(s.scale) || s.scale < 0 || s.scale > 1e6f || (s.scale > 0 && s.scale < 0.01f)) { error = "noise scale must be 0 or metres in [0.01, 1e6]"; return false; }
    if (s.octaves == 0 || s.octaves > 8) { error = "noise octaves must be 1 to 8"; return false; }
    if (s.brush == Brush::Ramp && s.x == s.end_x && s.z == s.end_z) { error = "ramp endpoints must be distinct global samples"; return false; }
    if (s.brush == Brush::Stamp) {
        const Stamp& p = s.stamp;
        if (p.width == 0 || p.depth == 0 || p.width > scene::kMaxHeightSamples || p.depth > scene::kMaxHeightSamples ||
            p.heights.size() != static_cast<std::size_t>(p.width) * p.depth || p.x > 1073741824u || p.z > 1073741824u) {
            error = "stamp needs x, z, width, depth and width * depth heights in row order";
            return false;
        }
        for (const float h : p.heights) if (!std::isfinite(h) || std::abs(h) > 1e9f) { error = "stamp heights must be finite metres within 1e9"; return false; }
    }
    return true;
}

bool stroke_bounds(const Stroke& s, float spacing, std::uint32_t last_x, std::uint32_t last_z,
                   std::uint32_t& x0, std::uint32_t& z0, std::uint32_t& x1, std::uint32_t& z1, std::string& error) {
    if (!std::isfinite(spacing) || spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    double min_x = 0, max_x = 0, min_z = 0, max_z = 0, pad = 0;
    const bool poly = s.polygon.active();
    if (poly) {
        min_x = max_x = s.polygon.outline[0].x;
        min_z = max_z = s.polygon.outline[0].z;
        for (const Point2& pt : s.polygon.outline) {
            min_x = std::min(min_x, pt.x); max_x = std::max(max_x, pt.x);
            min_z = std::min(min_z, pt.z); max_z = std::max(max_z, pt.z);
        }
        pad = static_cast<double>(s.polygon.falloff_out) / static_cast<double>(spacing);
    } else {
        pad = static_cast<double>(s.radius) / static_cast<double>(spacing);
        const bool ramp = s.brush == Brush::Ramp;
        min_x = ramp ? std::min(s.x, s.end_x) : s.x; max_x = ramp ? std::max(s.x, s.end_x) : s.x;
        min_z = ramp ? std::min(s.z, s.end_z) : s.z; max_z = ramp ? std::max(s.z, s.end_z) : s.z;
    }
    if (max_x + pad < 0 || max_z + pad < 0 || min_x - pad > last_x || min_z - pad > last_z) { error = "stroke misses the world sample grid"; return false; }
    x0 = bound_sample(poly ? std::floor(min_x - pad) : std::ceil(min_x - pad), last_x);
    x1 = bound_sample(poly ? std::ceil(max_x + pad) : std::floor(max_x + pad), last_x);
    z0 = bound_sample(poly ? std::floor(min_z - pad) : std::ceil(min_z - pad), last_z);
    z1 = bound_sample(poly ? std::ceil(max_z + pad) : std::floor(max_z + pad), last_z);
    return true;
}

float brush_weight(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing) noexcept {
    if (s.brush == Brush::Stamp && (x < s.stamp.x || z < s.stamp.z || x - s.stamp.x >= s.stamp.width || z - s.stamp.z >= s.stamp.depth)) return 0;
    if (s.polygon.active()) return polygon_weight(s.polygon, s.falloff, static_cast<double>(x), static_cast<double>(z), static_cast<double>(spacing));
    double cx = s.x, cz = s.z;
    if (s.brush == Brush::Ramp) {
        const double t = ramp_t(s, x, z);
        cx += (s.end_x - s.x) * t;
        cz += (s.end_z - s.z) * t;
    }
    const double distance = core::detmath::hypot((static_cast<double>(x) - cx) * static_cast<double>(spacing), (static_cast<double>(z) - cz) * static_cast<double>(spacing));
    if (distance > static_cast<double>(s.radius)) return 0;
    if (s.falloff == Falloff::Constant) return 1;
    const double t = std::clamp(1.0 - distance / static_cast<double>(s.radius), 0.0, 1.0);
    return static_cast<float>(s.falloff == Falloff::Linear ? t : (t * t) * (3.0 - 2.0 * t));
}

float brush_delta(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing, float base, float delta, float smooth_height) noexcept {
    if (s.brush == Brush::Paint || s.brush == Brush::Hole) return delta;
    const float weight = brush_weight(s, x, z, spacing);
    return detail::brush_delta_with_weight(s, x, z, spacing, weight, base, delta, smooth_height);
}

float quad_weight(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing) noexcept {
    Stroke centre;
    centre.x = s.x - 0.5; centre.z = s.z - 0.5;
    centre.radius = s.radius; centre.falloff = s.falloff;
    return brush_weight(centre, x, z, spacing) * s.strength;
}

QuadLayers lay_over(QuadLayers quad, std::uint8_t layer, float weight) noexcept {
    struct Part { std::uint8_t layer = 0; double share = 0; };
    const double over = std::clamp(static_cast<double>(weight), 0.0, 1.0), second = static_cast<double>(quad.blend >> 8) / 510.0;
    std::array<Part, 3> parts{Part{quad.first, (1.0 - second) * (1.0 - over)}, Part{static_cast<std::uint8_t>(quad.blend & 0xFFu), second * (1.0 - over)}, Part{layer, 0.0}};
    // the layer adds to the part it already holds
    if (quad.first == layer) parts[0].share += over;
    else if (second > 0 && parts[1].layer == layer) parts[1].share += over;
    else parts[2].share = over;
    std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.share > b.share; });
    const auto share = static_cast<std::uint32_t>(std::clamp(std::floor(parts[1].share / (parts[0].share + parts[1].share) * 510.0 + 0.5), 0.0, 255.0));
    return {parts[0].layer, static_cast<std::uint16_t>(share == 0 ? 0u : parts[1].layer | (share << 8))};
}

QuadLayers mix_layers(std::span<const QuadLayers> quads, std::span<const double> shares) noexcept {
    struct Part { std::uint8_t layer = 0; double share = 0; };
    std::array<Part, 8> parts;
    std::size_t n = 0;
    const auto add = [&](std::uint8_t layer, double share) {
        if (!(share > 0)) return;
        for (std::size_t i = 0; i < n; ++i) if (parts[i].layer == layer) { parts[i].share += share; return; }
        if (n < parts.size()) parts[n++] = {layer, share};
    };
    for (std::size_t i = 0; i < quads.size() && i < shares.size(); ++i) {
        const double second = static_cast<double>(quads[i].blend >> 8) / 510.0;
        add(quads[i].first, shares[i] * (1.0 - second));
        add(static_cast<std::uint8_t>(quads[i].blend & 0xFFu), shares[i] * second);
    }
    if (n == 0) return {};
    std::stable_sort(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(n), [](const Part& a, const Part& b) { return a.share > b.share; });
    if (n == 1) return {parts[0].layer, 0};
    const auto share = static_cast<std::uint32_t>(std::clamp(std::floor(parts[1].share / (parts[0].share + parts[1].share) * 510.0 + 0.5), 0.0, 255.0));
    return {parts[0].layer, static_cast<std::uint16_t>(share == 0 ? 0u : parts[1].layer | (share << 8))};
}

bool brush_quad(const Stroke& s, std::uint32_t x, std::uint32_t z, float spacing) noexcept {
    const float amount = quad_weight(s, x, z, spacing);
    return amount >= 1 || (amount > 0 && static_cast<float>(noise_hash(x, z, s.seed) >> 8) * 0x1p-24f < amount);
}

double lattice_noise(double x, double z, std::uint32_t seed) noexcept { return lattice_noise_at(x, z, seed); }

float stamp_delta(float base, float delta, float target, StampBlend blend, float amount) noexcept {
    if (amount == 0) return delta;
    const float height = delta == 0 ? base : base + delta;
    if (blend == StampBlend::Add) return delta + target * amount;
    if (blend == StampBlend::Min) target = std::min(height, target);
    if (blend == StampBlend::Max) target = std::max(height, target);
    if (target == height) return delta;
    return (amount == 1 ? target : height + (target - height) * amount) - base;
}

}  // namespace jage::terrain
