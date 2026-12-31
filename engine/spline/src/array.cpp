// Arrays: a module repeated along the curve by interval, an exact count or surveyed positions, with the plausible-spacing validation (manual 36, "Arrays").
#include <algorithm>
#include <cmath>

#include "detail.hpp"
#include "jage/core/profiler.hpp"

namespace jage::spline {
namespace {

using namespace detail;

constexpr std::size_t kMaxPlacements = std::size_t{1} << 20;

std::pair<double, double> window_of(const ArrayParams& p, double length) {
    const double from = std::clamp(p.start, 0.0, length);
    const double raw_to = p.end > p.start ? p.end : length;
    return {from, std::clamp(raw_to, from, length)};
}

}  // namespace

ArrayParams array_params(const SplineArray& a) {
    ArrayParams p;
    p.placement = a.placement;
    p.interval = static_cast<double>(a.interval);
    p.count = a.count;
    p.positions.reserve(a.positions.size());
    for (const float d : a.positions) p.positions.push_back(static_cast<double>(d));
    p.start = static_cast<double>(a.start);
    p.end = static_cast<double>(a.end);
    p.offset = to_double(a.offset);
    p.align = a.align;
    p.anchor = a.anchor;
    p.min_spacing = static_cast<double>(a.min_spacing);
    p.max_spacing = static_cast<double>(a.max_spacing);
    p.has_module = a.mesh.id != 0 || !a.prefab.empty();
    return p;
}

double count_spacing(double span, std::uint32_t count, CountAnchor anchor) noexcept {
    if (!(span > 0) || count < 1) return 0;
    const double n = static_cast<double>(count);
    if (anchor == CountAnchor::Between) return span / (n + 1);
    if (anchor == CountAnchor::Start) return span / n;
    return count > 1 ? span / (n - 1) : span / 2;
}

std::vector<double> array_distances(const Curve& curve, const ArrayParams& p) {
    std::vector<double> out;
    const double length = curve.length();
    if (!(length > 0)) return out;
    const auto [from, to] = window_of(p, length);
    const double span = to - from;
    if (p.placement == ArrayPlacement::Positions) {
        for (const double d : p.positions) if (std::isfinite(d) && d >= 0 && d <= length) out.push_back(d);
        std::sort(out.begin(), out.end());
        if (out.size() > kMaxPlacements) out.resize(kMaxPlacements);
        return out;
    }
    if (p.placement == ArrayPlacement::Count) {
        // exactly count entries whatever the length: the count is authored data and the spacing is what gets solved
        if (p.count < 1 || !(span > 0)) return out;
        const double spacing = count_spacing(span, p.count, p.anchor);
        const double first = p.anchor == CountAnchor::Between ? from + spacing : from;
        const std::uint32_t n = std::min<std::uint32_t>(p.count, static_cast<std::uint32_t>(kMaxPlacements));
        for (std::uint32_t k = 0; k < n; ++k) out.push_back(first + static_cast<double>(k) * spacing);
        return out;
    }
    if (!(p.interval > 0) || !(span >= 0)) return out;
    // a window that is an exact multiple of the interval keeps its last instance through the float error
    const double epsilon = p.interval * 1e-9;
    for (std::size_t k = 0; out.size() < kMaxPlacements; ++k) {
        const double d = from + static_cast<double>(k) * p.interval;
        if (d > to + epsilon) break;
        out.push_back(std::min(d, to));
    }
    return out;
}

std::vector<Placement> array_placements(const Curve& curve, const ArrayParams& p) {
    JAGE_PROFILE_ZONE("spline.array", "spline");
    std::vector<Placement> out;
    const std::vector<double> distances = array_distances(curve, p);
    if (distances.empty()) return out;
    FrameOptions fo;
    fo.close_seam = false;
    const std::vector<Frame> frames = build_frames(curve, distances, fo);
    out.reserve(frames.size());
    for (std::size_t k = 0; k < frames.size(); ++k) {
        const Frame& f = frames[k];
        Placement pl;
        pl.index = static_cast<std::uint32_t>(k);
        pl.distance = f.distance;
        // the offset is in frame space, so half a metre to the right of the rail stays half a metre through every bend
        pl.position = to_float(f.position + f.binormal * p.offset.x + f.normal * p.offset.y + f.tangent * p.offset.z);
        pl.rotation = p.align == ArrayAlign::Upright ? yaw_only_quat(f.tangent) : frame_quat(f);
        pl.frame = f;
        out.push_back(pl);
    }
    return out;
}

std::vector<Validation> validate_array(const Curve& curve, const ArrayParams& p) {
    std::vector<Validation> out;
    if (curve.empty()) {
        out.push_back({"spline-empty", "SplineArray: the spline has zero length (fewer than two points, or all points coincide), so nothing can be placed along it."});
        return out;
    }
    const double length = curve.length();
    const auto [from, to] = window_of(p, length);
    const double span = to - from;
    if (!p.has_module) out.push_back({"ref-missing", "SplineArray: neither a mesh nor a prefab is set, so there is nothing to repeat; pick a mesh for drawn modules or a prefab for interactable ones."});
    if (p.placement != ArrayPlacement::Positions && !(span > 0))
        out.push_back({"window-empty", format("SplineArray: the window [%g, %g] m is empty on a %.2f m spline; set end beyond start, or leave end at 0 to run to the end.", p.start, p.end, length)});
    if (p.placement == ArrayPlacement::Interval) {
        if (!(p.interval > 0)) out.push_back({"interval-not-positive", format("SplineArray: interval is %g m and must be greater than 0; an interval of 0 would place an unbounded number of modules at one point.", p.interval)});
        else if ((span / p.interval) + 1 > static_cast<double>(kMaxPlacements)) out.push_back({"placement-budget-exceeded", format("SplineArray: %.1f m at a %g m interval places more than %zu modules; raise the interval.", span, p.interval, kMaxPlacements)});
    }
    if (p.placement == ArrayPlacement::Count) {
        if (p.count < 1) out.push_back({"count-not-positive", "SplineArray: count is 0 and Count places exactly that many modules, so it must be at least 1."});
        else if (span > 0 && (p.min_spacing > 0 || p.max_spacing > 0)) {
            const double spacing = count_spacing(span, p.count, p.anchor);
            const double lo = p.min_spacing > 0 ? p.min_spacing : -1e300, hi = p.max_spacing > 0 ? p.max_spacing : 1e300;
            if (spacing < lo || spacing > hi)
                out.push_back({"spacing-out-of-band", format("SplineArray: count %u over %.2f m solves to %.2f m spacing, outside the plausible band [%g, %g] m. The count is authored data and stayed; the spline moved. Check the length, or author the count for the new geometry.", p.count, span, spacing, p.min_spacing, p.max_spacing)});
        }
    }
    if (p.placement == ArrayPlacement::Positions) {
        if (p.positions.empty()) out.push_back({"positions-empty", "SplineArray: Positions with an empty list places nothing; add arc lengths in metres from the start of the spline."});
        for (const double d : p.positions)
            if (!std::isfinite(d) || d < 0 || d > length) out.push_back({"position-out-of-range", format("SplineArray: position %g m is outside the spline's 0 to %.2f m and was dropped.", d, length)});
    }
    return out;
}

}  // namespace jage::spline
