// Corridors: the ground clamped against a road, river or trail along the curve, applied to height grids with seam agreement (manual 36, "Corridors").
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "detail.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/spline/steep.hpp"
#include "jage/terrain/edit.hpp"

namespace jage::spline {
namespace {

using namespace detail;

constexpr double kInf = std::numeric_limits<double>::infinity();

// The nearest point of the centreline polyline in plan (XZ), where the bed is horizontal.
struct Nearest {
    double distance = 0;  // XZ distance from the sample to the centreline
    double centre_y = 0;  // the centreline's height at the projected point
    std::size_t segment = 0;
    double t = 0;         // along it
    double side = 0;      // of the sample from the centreline: positive on its right
};

bool nearest_on_segment(const Vec3d& a, const Vec3d& b, double x, double z, Nearest& out) noexcept {
    const double dx = b.x - a.x, dz = b.z - a.z;
    const double len_sq = dx * dx + dz * dz;
    double t = 0;
    if (len_sq > 1e-18) t = std::clamp(((x - a.x) * dx + (z - a.z) * dz) / len_sq, 0.0, 1.0);
    const double ox = x - (a.x + dx * t), oz = z - (a.z + dz * t);
    out.distance = std::sqrt(ox * ox + oz * oz);
    out.centre_y = a.y + (b.y - a.y) * t;
    out.t = t;
    out.side = ox * -dz + oz * dx;
    return true;
}

// The slice of the centreline that can own the nearest point of a sample picked up by segment `seg`: three reaches along the arc each way, so the bed stays flat on the inside of a bend.
void arc_window(std::span<const CorridorSample> s, std::size_t seg, double reach, std::size_t& first, std::size_t& last) noexcept {
    const double centre = s[seg].distance, span = 3 * reach;
    first = seg;
    while (first > 0 && centre - s[first - 1].distance <= span) --first;
    last = seg + 1;
    while (last + 1 < s.size() && s[last + 1].distance - centre <= span) ++last;
}

bool nearest_on_range(std::span<const CorridorSample> s, std::size_t first, std::size_t last, double x, double z, Nearest& best) noexcept {
    bool found = false;
    for (std::size_t i = first; i < last; ++i) {
        Nearest hit;
        (void)nearest_on_segment(s[i].position, s[i + 1].position, x, z, hit);
        if (!found || hit.distance < best.distance) { best = hit; best.segment = i; found = true; }
    }
    return found;
}

double ease_band(double t, CorridorShape shape) noexcept {
    const double c = std::clamp(t, 0.0, 1.0);
    if (shape == CorridorShape::Linear) return c;
    if (shape == CorridorShape::Sharp) return std::sqrt(c);
    return c * c * (3 - 2 * c);
}

// How far the cut or fill envelope has risen from the bed at band position t: the authored side slope near the bed, opening out to the band's edge so the corridor daylights into the ground.
double envelope_rise(double t, double overshoot, double band, double side_slope, CorridorShape shape, double softness) noexcept {
    if (!(band > 0)) return kInf;
    const double u = ease_band(t, shape);
    if (u >= 1) return kInf;
    if (softness > 0) overshoot = overshoot < softness ? overshoot * overshoot / (2 * softness) : overshoot - softness / 2;
    return (side_slope * overshoot) / (1 - u);
}
// Where two slopes meet: the lower of the two, rounded over `round` metres of height.
double soft_lower(double a, double b, double round) noexcept {
    const double low = std::min(a, b), over = round - std::fabs(a - b);
    return round > 0 && over > 0 ? low - over * over / (4 * round) : low;
}
double wander_of(const SplineCorridor& c) noexcept { return c.noise > 0 && c.noise_scale > 0 ? static_cast<double>(c.noise) : 0.0; }
bool takes_sweep_width(const SplineCorridor& c) noexcept { return c.width == 0 && c.widths.empty(); }
// Metres the corridor's edges stand nearer to the curve at a place of the world; under a river's sheet never farther out than drawn,
// so the sheet ends in the bank.
double wander(const SplineCorridor& c, double x, double z) noexcept {
    const double scale = static_cast<double>(c.noise_scale);
    const double n = 0.65 * terrain::lattice_noise(x / scale, z / scale, 0x3f1d2a5bu) + 0.35 * terrain::lattice_noise(x / scale * 2.7, z / scale * 2.7, 0x9e3779b9u);
    return wander_of(c) * (takes_sweep_width(c) ? (n + 1) / 2 : n);
}

double lerp(double a, double b, double t) noexcept { return a + (b - a) * t; }
CorridorSection mix(const CorridorSection& a, const CorridorSection& b, double t) noexcept {
    return {lerp(a.width, b.width, t), lerp(a.shoulder, b.shoulder, t), lerp(a.depth, b.depth, t), lerp(a.side_slope, b.side_slope, t), lerp(a.bowl, b.bowl, t), lerp(a.lean, b.lean, t)};
}
double signed_depth(CorridorMode mode, double depth) noexcept { return mode == CorridorMode::Carve ? -depth : mode == CorridorMode::Raise ? depth : 0.0; }
CorridorSection section_of(const CorridorSample& s, const SplineCorridor& c) noexcept {
    if (s.section.width >= 0) return s.section;
    return {static_cast<double>(c.width), static_cast<double>(c.shoulder), signed_depth(c.mode, static_cast<double>(c.depth)), static_cast<double>(c.side_slope), 0, 0};
}
double reach_of(const CorridorSection& s) noexcept { return std::max(0.0, s.width) / 2 + std::max(0.0, s.shoulder); }

// The sections along a curve: each list between the two control points of a segment.
struct Sections {
    const Curve& curve;
    const SplineCorridor& c;
    std::vector<double> surface;  // the sweep's widths, when the corridor sets none
    LevelLine level;              // of a carved bed: a river's water keeps the same line
    Sections(const Curve& cv, const SplineCorridor& corridor, const SplineSweep* sweep) : curve(cv), c(corridor) {
        if (c.mode == CorridorMode::Carve) level = LevelLine::of(curve, &c);
        if (sweep == nullptr || !takes_sweep_width(c)) return;
        for (const float w : sweep->widths) surface.push_back(static_cast<double>(w));
        if (surface.empty()) surface.push_back(profile_span(sweep_params(*sweep)));
    }
    [[nodiscard]] std::size_t next(std::size_t point) const noexcept { return (point + 1) % std::max<std::size_t>(1, curve.points().size()); }
    template <class List> [[nodiscard]] double value(const List& list, std::size_t j, double t, double everywhere) const noexcept {
        if (list.empty()) return everywhere;
        const auto at = [&](std::size_t i) { return static_cast<double>(list[std::min(i, list.size() - 1)]); };
        return t <= 0 ? at(j) : t >= 1 ? at(next(j)) : lerp(at(j), at(next(j)), t);
    }
    [[nodiscard]] bool falls(std::size_t j) const noexcept { return value(c.drops, j, 0, 0) != 0; }
    [[nodiscard]] CorridorSection at(std::size_t j, double t) const noexcept {
        CorridorSection s;
        s.shoulder = value(c.shoulders, j, t, static_cast<double>(c.shoulder));
        s.depth = signed_depth(c.mode, value(c.depths, j, t, static_cast<double>(c.depth)));
        s.side_slope = value(c.side_slopes, j, t, static_cast<double>(c.side_slope));
        s.bowl = std::clamp(value(c.bowls, j, t, 0), 0.0, 1.0);
        s.lean = std::clamp(value(c.leans, j, t, 0), -1.0, 1.0);
        if (surface.empty()) s.width = std::max(0.0, value(c.widths, j, t, static_cast<double>(c.width)));
        else bed_under(std::max(0.0, value(surface, j, t, 0)), s);
        return s;
    }
    [[nodiscard]] double reach(std::size_t j, double t) const noexcept {
        return std::max(0.0, surface.empty() ? value(c.widths, j, t, static_cast<double>(c.width)) : value(surface, j, t, 0)) / 2 + std::max(0.0, value(c.shoulders, j, t, static_cast<double>(c.shoulder))) + wander_of(c);
    }
    // The bed whose banks stand `wide` metres apart at the curve's height. Banks too gentle for that within a quarter of the width
    // take the less of it the gentler they are, and begin on the edges of a rounder bed.
    void bed_under(double wide, CorridorSection& s) const noexcept {
        s.width = wide;
        const double depth = -s.depth, climb = depth * (1 - s.bowl), room = std::min(wide / 4, s.shoulder);
        if (!(climb > 0) || !(room > 0)) return;
        const auto risen = [&](double out) { return envelope_rise(out / s.shoulder, out, s.shoulder, s.side_slope, c.shape, static_cast<double>(c.softness)); };
        double lo = 0, hi = room;
        if (const double most = risen(room); most <= climb) {
            hi = room * most / climb;
            s.bowl = 1 - risen(hi) / depth;
        } else {
            for (int i = 0; i < 40; ++i) {
                const double mid = (lo + hi) / 2;
                if (risen(mid) < climb) lo = mid; else hi = mid;
            }
        }
        s.width = wide - 2 * hi;
    }
    // A place on segment `j` at `t` of its arc: on a drop's segment the height and the section of the point on its side.
    [[nodiscard]] CorridorSample sample(std::size_t j, double t, double distance, Vec3d position) const {
        if (!falls(j)) {
            position.y = level.height(distance, position.y);
            return {distance, position, at(j, t), static_cast<double>(j) + t};
        }
        const bool after = t >= 0.5;
        const double y = curve.evaluate_u(static_cast<double>(after ? j + 1 : j)).position.y;
        position.y = level.empty() ? y : std::min(y, level.height(distance, y, after));
        return {distance, position, at(j, after ? 1 : 0), static_cast<double>(after ? j + 1 : j)};
    }
};

bool same_layout(const HeightGrid& a, const HeightGrid& b) noexcept {
    return a.format == b.format && a.width == b.width && a.depth == b.depth && a.spacing == b.spacing && a.height_scale == b.height_scale && a.height_offset == b.height_offset;
}

bool near_equal(double a, double b, double tol) noexcept { return std::fabs(a - b) <= tol; }

void copy_sample(HeightGrid& to, std::size_t ti, const HeightGrid& from, std::size_t fi, GridRect& dirty, std::int32_t x, std::int32_t z) {
    bool differs;
    if (to.format == HeightGrid::Format::Unorm16) {
        differs = to.u16[ti] != from.u16[fi];
        to.u16[ti] = from.u16[fi];
    } else {
        differs = std::memcmp(&to.f32[ti], &from.f32[fi], sizeof(float)) != 0;
        to.f32[ti] = from.f32[fi];
    }
    if (differs) dirty.include(x, z);
}

}  // namespace

double HeightGrid::height(std::size_t index) const noexcept {
    if (format == Format::Float32) return static_cast<double>(f32[index]);
    return height_offset + static_cast<double>(u16[index]) / 65535.0 * height_scale;
}

void HeightGrid::set_height(std::size_t index, double y) noexcept {
    if (format == Format::Float32) { f32[index] = static_cast<float>(y); return; }
    const double normalized = height_scale != 0 ? (y - height_offset) / height_scale : 0;
    const double raw = std::floor(normalized * 65535.0 + 0.5);
    u16[index] = static_cast<std::uint16_t>(raw < 0 ? 0 : raw > 65535.0 ? 65535 : raw);
}

void GridRect::include(std::int32_t x, std::int32_t z) noexcept {
    if (empty()) { x0 = x1 = x; z0 = z1 = z; return; }
    x0 = std::min(x0, x); x1 = std::max(x1, x);
    z0 = std::min(z0, z); z1 = std::max(z1, z);
}

std::vector<CorridorSample> corridor_centreline(const Curve& curve, const SplineCorridor& c, const SplineSweep* sweep) {
    std::vector<CorridorSample> out;
    const double length = curve.length(), step = static_cast<double>(c.step);
    if (curve.empty() || !(step > 0)) return out;
    const double from = std::clamp(static_cast<double>(c.start), 0.0, length);
    const double to = std::clamp(c.end > c.start ? static_cast<double>(c.end) : length, from, length);
    if (!(to > from)) return out;
    const Sections sections(curve, c, sweep);
    const std::size_t segments = curve.segment_count();
    const auto anywhere = [&](double d, Vec3d position) {
        std::size_t j = 0;
        while (j + 1 < segments && curve.distance_at_segment(j + 1) <= d) ++j;
        const double d0 = curve.distance_at_segment(j), span = curve.distance_at_segment(j + 1) - d0;
        return sections.sample(j, span > 0 ? (d - d0) / span : 0, d, position);
    };
    // each segment in equal steps of its own parameter: a segment's samples follow from its four points alone, so an edit leaves
    // the samples of the segments it does not reach bit for bit as they were
    if (from > 0) out.push_back(anywhere(from, curve.evaluate(from).position));
    for (std::size_t j = 0; j < segments && out.size() < kMaxSweepRings; ++j) {
        const double d0 = curve.distance_at_segment(j), d1 = curve.distance_at_segment(j + 1), span = d1 - d0;
        const std::uint32_t n = static_cast<std::uint32_t>(std::clamp(std::ceil(span / step - 1e-9), 1.0, 65536.0));
        bool wall = sections.falls(j);
        for (std::uint32_t k = 0; k < n; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(n), d = d0 + span * t;
            if (wall && t >= 0.5) {
                // the wall: two samples at one place, so nothing between them is interpolated
                wall = false;
                const double m = d0 + span * 0.5;
                const Vec3d at = curve.evaluate(m).position;
                if (m >= from && m <= to) { out.push_back(sections.sample(j, 0, m, at)); out.push_back(sections.sample(j, 1, m, at)); }
            }
            if (d < from || d > to) continue;
            out.push_back(sections.sample(j, t, d, curve.evaluate_u(static_cast<double>(j) + t).position));
        }
        if (wall) {
            const double m = d0 + span * 0.5;
            const Vec3d at = curve.evaluate(m).position;
            if (m >= from && m <= to) { out.push_back(sections.sample(j, 0, m, at)); out.push_back(sections.sample(j, 1, m, at)); }
        }
    }
    if (to < length) out.push_back(anywhere(to, curve.evaluate(to).position));
    else out.push_back(sections.sample(segments - 1, 1, to, curve.evaluate_u(static_cast<double>(segments)).position));
    return out;
}

CorridorSection corridor_section_at(const Curve& curve, const SplineCorridor& c, const SplineSweep* sweep, std::size_t point) {
    return Sections(curve, c, sweep).at(std::min(point, curve.points().empty() ? 0 : curve.points().size() - 1), 0);
}

std::vector<CorridorDrop> corridor_drops(const Curve& curve, const SplineCorridor& c, const SplineSweep* sweep) {
    std::vector<CorridorDrop> out;
    const std::vector<CorridorSample> centre = corridor_centreline(curve, c, sweep);
    if (centre.empty()) return out;
    const Sections sections(curve, c, sweep);
    for (std::size_t j = 0; j < curve.segment_count(); ++j) {
        if (!sections.falls(j)) continue;
        const double d0 = curve.distance_at_segment(j), m = d0 + (curve.distance_at_segment(j + 1) - d0) * 0.5;
        // a corridor that begins or ends at the wall has one side of it only
        if (!(m > centre.front().distance) || !(m < centre.back().distance)) continue;
        const Vec3d at = curve.evaluate(m).position;
        const CorridorSample a = sections.sample(j, 0, m, at), b = sections.sample(j, 1, m, at);
        CorridorDrop d{j, m, {at.x, std::max(a.position.y, b.position.y), at.z}, a.position.y + a.section.depth, b.position.y + b.section.depth, a.position.y, b.position.y, a.section.width, b.section.width};
        if (std::fabs(d.before - d.after) < 1e-3 && std::fabs(d.surface_before - d.surface_after) < 1e-3) continue;
        out.push_back(d);
    }
    return out;
}

double corridor_reach(const Curve& curve, const SplineCorridor& c, const SplineSweep* sweep, double from, double to) {
    const Sections sections(curve, c, sweep);
    double reach = 0;
    for (std::size_t j = 0; j < curve.segment_count(); ++j) {
        const double d0 = curve.distance_at_segment(j), d1 = curve.distance_at_segment(j + 1);
        // both ends of every segment the stretch touches: between them the reach is never more
        if (d1 >= from && d0 <= to) reach = std::max({reach, sections.reach(j, 0), sections.reach(j, 1)});
    }
    return reach;
}

std::vector<Validation> validate_corridor_points(std::size_t points, const SplineCorridor& c, const SplineSweep* sweep) {
    std::vector<Validation> out;
    const auto check = [&](const char* name, const auto& list, double low, double high, const char* rule) {
        if (list.empty()) return;
        if (list.size() != points) out.push_back({"corridor-count", format("SplineCorridor: %s has %zu value(s) and the spline %zu control point(s); give one per point, or none.", name, list.size(), points)});
        for (std::size_t i = 0; i < list.size(); ++i)
            if (const double v = static_cast<double>(list[i]); !std::isfinite(v) || v < low || v > high) { out.push_back({"corridor-value", format("SplineCorridor: %s[%zu] is %g; %s.", name, i, v, rule)}); break; }
    };
    check("widths", c.widths, 1e-3, 1e6, "a width is metres greater than 0");
    check("depths", c.depths, 0, 1e6, "a depth is metres, 0 or more");
    check("shoulders", c.shoulders, 0, 1e6, "a shoulder is metres, 0 or more");
    check("side_slopes", c.side_slopes, 0, 1e6, "a side slope is metres of rise per metre, 0 or more");
    check("bowls", c.bowls, 0, 1, "a bowl is 0 (flat) to 1 (round)");
    check("leans", c.leans, -1, 1, "a lean is -1 (left) to 1 (right)");
    check("drops", c.drops, 0, 1, "a drop is 0 or 1");
    check("bed_blends", c.bed_blends, 0, 1e6, "a blend is metres, 0 or more");
    check("shoulder_blends", c.shoulder_blends, 0, 1e6, "a blend is metres, 0 or more");
    check("bank_blends", c.bank_blends, 0, 1e6, "a blend is metres, 0 or more");
    const auto named = [&](const char* name, const auto& list) { if (!list.empty() && list.size() != points) out.push_back({"corridor-count", format("SplineCorridor: %s has %zu name(s) and the spline %zu control point(s); give one per point, or none.", name, list.size(), points)}); };
    named("bed_layers", c.bed_layers);
    named("shoulder_layers", c.shoulder_layers);
    named("bank_layers", c.bank_layers);
    const auto one = [&](const char* name, float v, double low) { if (!std::isfinite(v) || static_cast<double>(v) < low || v > 1e6f) out.push_back({"corridor-value", format("SplineCorridor: %s is %g; it is metres, %g or more.", name, static_cast<double>(v), low)}); };
    one("softness", c.softness, 0);
    one("noise", c.noise, 0);
    one("noise_scale", c.noise_scale, 0.1);
    one("shoulder_strip", c.shoulder_strip, 0);
    one("bed_blend", c.bed_blend, 0);
    one("shoulder_blend", c.shoulder_blend, 0);
    one("bank_blend", c.bank_blend, 0);
    if (c.width == 0 && c.widths.empty() && sweep != nullptr && !sweep->widths.empty() && sweep->widths.size() != points)
        out.push_back({"corridor-count", format("SplineCorridor: the bed takes the SplineSweep's %zu width(s) and the spline has %zu control point(s).", sweep->widths.size(), points)});
    return out;
}

std::vector<Validation> validate_corridor(std::span<const CorridorSample> centreline, std::span<const HeightGrid> grids, const SplineCorridor& c) {
    std::vector<Validation> out;
    if (centreline.size() < 2) out.push_back({"no-centreline", "SplineCorridor: the spline gives fewer than two centreline samples (a zero-length curve, or a window shorter than the step), so there is no corridor."});
    if (grids.empty()) out.push_back({"no-grids", "SplineCorridor: no height grid is named; pass the heightmaps the corridor should run across."});
    double narrowest = centreline.empty() ? static_cast<double>(c.width) : kInf, reach = 0;
    for (const CorridorSample& s : centreline) { const CorridorSection at = section_of(s, c); narrowest = std::min(narrowest, at.width); reach = std::max(reach, reach_of(at)); }
    if (!(narrowest > 0)) out.push_back({"width-not-positive", format("SplineCorridor: width is %g m and the bed must be wider than 0 (0 takes the width of a SplineSweep, and there is none).", narrowest)});
    if (c.shoulder < 0) out.push_back({"shoulder-negative", format("SplineCorridor: shoulder is %g m and it is a distance, so it cannot be negative; 0 gives a hard edge.", static_cast<double>(c.shoulder))});
    if (!(c.side_slope >= 0)) out.push_back({"side-slope-negative", format("SplineCorridor: side_slope is %g and it is metres of rise per metre out from the bed, so it cannot be negative.", static_cast<double>(c.side_slope))});
    if (!(c.step > 0)) out.push_back({"step-not-positive", format("SplineCorridor: step is %g m and the centreline spacing must be greater than 0.", static_cast<double>(c.step))});
    if (centreline.size() >= 2 && !grids.empty() && narrowest > 0) {
        bool reaches = false;
        for (const HeightGrid& g : grids) {
            const double minx = g.origin_x - reach, maxx = g.origin_x + static_cast<double>(g.width > 0 ? g.width - 1 : 0) * g.spacing + reach;
            const double minz = g.origin_z - reach, maxz = g.origin_z + static_cast<double>(g.depth > 0 ? g.depth - 1 : 0) * g.spacing + reach;
            for (const CorridorSample& s : centreline) if (s.position.x >= minx && s.position.x <= maxx && s.position.z >= minz && s.position.z <= maxz) { reaches = true; break; }
            if (reaches) break;
        }
        if (!reaches) out.push_back({"misses-grid", "SplineCorridor: the corridor does not overlap any of the named height grids, so nothing would change."});
    }
    return out;
}

CorridorEdit apply_corridor(std::span<const HeightGrid> grids, std::span<const CorridorSample> centreline, const SplineCorridor& c, bool reconcile, double lower_from, std::vector<CorridorPlace>* places) {
    JAGE_PROFILE_ZONE("spline.corridor", "spline");
    CorridorEdit edit;
    edit.grids.assign(grids.begin(), grids.end());
    edit.dirty.assign(grids.size(), GridRect{});
    for (const HeightGrid& g : grids) edit.covered.emplace_back(g.size(), std::uint8_t{0});
    if (centreline.size() < 2) return edit;
    std::vector<CorridorSection> sections;
    sections.reserve(centreline.size());
    for (const CorridorSample& s : centreline) sections.push_back(section_of(s, c));
    for (std::size_t gi = 0; gi < grids.size(); ++gi) {
        const HeightGrid& base = grids[gi];
        HeightGrid& out = edit.grids[gi];
        GridRect& dirty = edit.dirty[gi];
        if (base.width == 0 || base.depth == 0 || !(base.spacing > 0)) continue;
        const std::int32_t w = static_cast<std::int32_t>(base.width), d = static_cast<std::int32_t>(base.depth);
        std::vector<std::uint8_t>& seen = edit.covered[gi];
        for (std::size_t s = 0; s + 1 < centreline.size(); ++s) {
            if (!(std::max(sections[s].width, sections[s + 1].width) > 0)) continue;
            const Vec3d a = centreline[s].position, b = centreline[s + 1].position;
            const double reach = std::max(reach_of(sections[s]), reach_of(sections[s + 1])) + wander_of(c);
            const double min_x = std::min(a.x, b.x) - reach, max_x = std::max(a.x, b.x) + reach, min_z = std::min(a.z, b.z) - reach, max_z = std::max(a.z, b.z) + reach;
            const double c0f = std::floor((min_x - base.origin_x) / base.spacing), c1f = std::ceil((max_x - base.origin_x) / base.spacing);
            const double r0f = std::floor((min_z - base.origin_z) / base.spacing), r1f = std::ceil((max_z - base.origin_z) / base.spacing);
            if (c1f < 0 || r1f < 0 || c0f > static_cast<double>(w - 1) || r0f > static_cast<double>(d - 1)) continue;
            const std::int32_t c0 = static_cast<std::int32_t>(std::max(0.0, c0f)), c1 = static_cast<std::int32_t>(std::min(static_cast<double>(w - 1), c1f));
            const std::int32_t r0 = static_cast<std::int32_t>(std::max(0.0, r0f)), r1 = static_cast<std::int32_t>(std::min(static_cast<double>(d - 1), r1f));
            std::size_t first = 0, last = 0;
            arc_window(centreline, s, reach, first, last);
            for (std::int32_t row = r0; row <= r1; ++row) {
                const double z = base.origin_z + static_cast<double>(row) * base.spacing;
                for (std::int32_t col = c0; col <= c1; ++col) {
                    const std::size_t texel = static_cast<std::size_t>(row) * base.width + static_cast<std::size_t>(col);
                    if (seen[texel] != 0) continue;
                    const double x = base.origin_x + static_cast<double>(col) * base.spacing;
                    Nearest near;
                    if (!nearest_on_range(centreline, first, last, x, z, near)) continue;
                    const CorridorSection here = mix(sections[near.segment], sections[near.segment + 1], near.t);
                    const double half = here.width / 2, band = std::max(0.0, here.shoulder);
                    // the middle of the bed stays where it is, its edge moves by a third of the way there at most, the bank's crest whole
                    if (const double most = wander_of(c); most > 0) {
                        const double inner = half > 0 ? std::min(1.0, near.distance / half) : 1.0, room = 0.35 * half * inner * inner * (3 - 2 * inner) + 0.5 * std::max(0.0, near.distance - half);
                        near.distance = std::max(0.0, near.distance + wander(c, x, z) * std::min(1.0, room / most));
                    }
                    if (near.distance > half + band) continue;
                    seen[texel] = 1;
                    const double overshoot = std::max(0.0, near.distance - half);
                    const double bed = near.centre_y + here.depth;
                    const double current = base.height(texel);
                    double target;
                    if (overshoot <= 0) {
                        target = bed;  // the bed is a defined surface, not a suggestion
                        if (here.bowl > 0 && half > 0) {
                            const double across = (near.side < 0 ? -near.distance : near.distance) / half, deepest = std::clamp(here.lean, -0.95, 0.95);
                            const double u = std::min(1.0, across > deepest ? (across - deepest) / (1 - deepest) : (deepest - across) / (1 + deepest));
                            target = bed - here.depth * here.bowl * u * u;
                        }
                    } else {
                        const double t = band > 0 ? overshoot / band : 1;
                        const double rise = envelope_rise(t, overshoot, band, here.side_slope, c.shape, static_cast<double>(c.softness)), edge = here.bowl > 0 ? bed - here.depth * here.bowl : bed;
                        // Carve only cuts, Raise only fills, Flatten does both
                        const double ceiling = c.mode == CorridorMode::Raise ? kInf : edge + rise;
                        const double floor = c.mode == CorridorMode::Carve ? -kInf : edge - rise;
                        target = current > ceiling ? ceiling : current < floor ? floor : current;
                        // the crest of the cut, rounded; at the bed the rounding is as small as the rise
                        if (const double round = std::min(static_cast<double>(c.softness) * here.side_slope, rise); round > 0 && std::isfinite(rise)) {
                            if (current >= (ceiling + floor) / 2 || floor == -kInf) target = std::isfinite(ceiling) ? soft_lower(current, ceiling, round) : target;
                            else target = -soft_lower(-current, -floor, round);
                        }
                    }
                    double share = 1;
                    if (const double along = lerp(centreline[near.segment].distance, centreline[near.segment + 1].distance, near.t); along > lower_from && current < target) {
                        share = 1 - std::min(1.0, (target - current) / 0.15);
                        const double t = std::min(1.0, (along - lower_from) / std::max(1e-6, (centreline.back().distance - lower_from) / 2));
                        target = lerp(target, current, t * t * (3 - 2 * t));
                    }
                    out.set_height(texel, target);
                    if (places != nullptr) places->push_back({texel, near.distance - half, band, here.side_slope, current, target, near.centre_y, lerp(centreline[near.segment].point, centreline[near.segment + 1].point, near.t), share});
                    dirty.include(col, row);
                }
            }
        }
    }
    // seam agreement can move samples the rasteriser never visited, so the rectangles and the count are finished after it
    if (reconcile) reconcile_seams(edit.grids, edit.dirty);
    for (std::size_t gi = 0; gi < grids.size(); ++gi) {
        const GridRect& r = edit.dirty[gi];
        if (r.empty()) continue;
        const HeightGrid &base = grids[gi], &out = edit.grids[gi];
        for (std::int32_t z = r.z0; z <= r.z1; ++z)
            for (std::int32_t x = r.x0; x <= r.x1; ++x) {
                const std::size_t i = static_cast<std::size_t>(z) * base.width + static_cast<std::size_t>(x);
                const bool differs = base.format == HeightGrid::Format::Unorm16 ? base.u16[i] != out.u16[i] : std::memcmp(&base.f32[i], &out.f32[i], sizeof(float)) != 0;
                if (differs) ++edit.changed;
            }
    }
    return edit;
}

void reconcile_seams(std::span<HeightGrid> edited, std::vector<GridRect>& dirty) {
    if (dirty.size() < edited.size()) dirty.resize(edited.size());
    for (std::size_t i = 0; i < edited.size(); ++i) {
        for (std::size_t j = i + 1; j < edited.size(); ++j) {
            HeightGrid& a = edited[i];
            HeightGrid& b = edited[j];
            if (!same_layout(a, b) || a.width == 0 || a.depth == 0) continue;
            const double tol = a.spacing * 1e-6;
            const std::int32_t w = static_cast<std::int32_t>(a.width), d = static_cast<std::int32_t>(a.depth);
            const double span_x = static_cast<double>(w - 1) * a.spacing, span_z = static_cast<double>(d - 1) * a.spacing;
            const bool same_z = near_equal(a.origin_z, b.origin_z, tol), same_x = near_equal(a.origin_x, b.origin_x, tol);
            // the grid earlier in the order wins the shared edge; the loser's rectangle grows over what was corrected
            if (same_z && near_equal(b.origin_x, a.origin_x + span_x, tol)) {
                for (std::int32_t z = 0; z < d; ++z) copy_sample(b, static_cast<std::size_t>(z) * a.width, a, static_cast<std::size_t>(z) * a.width + static_cast<std::size_t>(w - 1), dirty[j], 0, z);
            } else if (same_z && near_equal(a.origin_x, b.origin_x + span_x, tol)) {
                for (std::int32_t z = 0; z < d; ++z) copy_sample(b, static_cast<std::size_t>(z) * a.width + static_cast<std::size_t>(w - 1), a, static_cast<std::size_t>(z) * a.width, dirty[j], w - 1, z);
            } else if (same_x && near_equal(b.origin_z, a.origin_z + span_z, tol)) {
                for (std::int32_t x = 0; x < w; ++x) copy_sample(b, static_cast<std::size_t>(x), a, static_cast<std::size_t>(d - 1) * a.width + static_cast<std::size_t>(x), dirty[j], x, 0);
            } else if (same_x && near_equal(a.origin_z, b.origin_z + span_z, tol)) {
                for (std::int32_t x = 0; x < w; ++x) copy_sample(b, static_cast<std::size_t>(d - 1) * a.width + static_cast<std::size_t>(x), a, static_cast<std::size_t>(x), dirty[j], x, d - 1);
            }
        }
    }
}

bool read_height_png(std::string_view path, HeightGrid& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    assets::Image img;
    if (!assets::decode_png(bytes, img, error)) return false;
    if (img.format != assets::PixelFormat::RGBA16) { error = std::string(path) + ": a heightmap is a 16-bit PNG"; return false; }
    out.format = HeightGrid::Format::Unorm16;
    out.width = img.width;
    out.depth = img.height;
    out.u16.resize(out.size());
    out.f32.clear();
    const auto* px = reinterpret_cast<const std::uint16_t*>(img.pixels.data());
    for (std::size_t i = 0; i < out.size(); ++i) out.u16[i] = px[i * 4];
    return true;
}

std::vector<std::uint8_t> encode_height_png(const HeightGrid& grid) {
    assets::Image img;
    img.width = grid.width;
    img.height = grid.depth;
    img.format = assets::PixelFormat::RGBA16;
    img.srgb = false;
    img.pixels.resize(grid.size() * 8);
    auto* px = reinterpret_cast<std::uint16_t*>(img.pixels.data());
    for (std::size_t i = 0; i < grid.size(); ++i) {
        std::uint16_t v;
        if (grid.format == HeightGrid::Format::Unorm16) v = grid.u16[i];
        else {
            const double normalized = grid.height_scale != 0 ? (static_cast<double>(grid.f32[i]) - grid.height_offset) / grid.height_scale : 0;
            const double raw = std::floor(normalized * 65535.0 + 0.5);
            v = static_cast<std::uint16_t>(raw < 0 ? 0 : raw > 65535.0 ? 65535 : raw);
        }
        px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = v;
        px[i * 4 + 3] = 65535;
    }
    return assets::encode_png(img);
}

bool write_height_png(std::string_view path, const HeightGrid& grid, std::string& error) {
    if (!platform::write_file(path, encode_height_png(grid))) { error = "cannot write " + std::string(path); return false; }
    return true;
}

}  // namespace jage::spline
