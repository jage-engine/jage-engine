// The curve: cardinal Hermite segments through the control points and the arc-length table that turns a distance into a position (manual 36).
#include <algorithm>
#include <cmath>

#include "detail.hpp"
#include "jage/core/profiler.hpp"

namespace jage::spline {
namespace {

using namespace detail;

constexpr std::uint32_t kMinSamples = 4;
constexpr std::uint32_t kMaxSamples = 512;

Vec3d reflect(Vec3d a, Vec3d b) noexcept { return b * 2.0 - a; }

// The four control points of a segment, from p1 to p2: closed curves wrap, open ones reflect the missing neighbour so the curve ends on its first and last point.
void controls(const std::vector<Vec3d>& p, bool closed, std::size_t seg, Vec3d out[4]) noexcept {
    const std::size_t n = p.size();
    if (closed) {
        out[0] = p[(seg + n - 1) % n];
        out[1] = p[seg % n];
        out[2] = p[(seg + 1) % n];
        out[3] = p[(seg + 2) % n];
        return;
    }
    out[1] = p[seg];
    out[2] = p[seg + 1];
    out[0] = seg >= 1 ? p[seg - 1] : reflect(out[2], out[1]);
    out[3] = seg + 2 <= n - 1 ? p[seg + 2] : reflect(out[1], out[2]);
}

Vec3d hermite(const Vec3d c[4], double tension, double t) noexcept {
    const double t2 = t * t, t3 = t2 * t;
    const double h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
    const Vec3d m1 = (c[2] - c[0]) * tension, m2 = (c[3] - c[1]) * tension;
    return c[1] * h00 + m1 * h10 + c[2] * h01 + m2 * h11;
}

Vec3d hermite_derivative(const Vec3d c[4], double tension, double t) noexcept {
    const double t2 = t * t;
    const double h00 = 6 * t2 - 6 * t, h10 = 3 * t2 - 4 * t + 1, h01 = -6 * t2 + 6 * t, h11 = 3 * t2 - 2 * t;
    const Vec3d m1 = (c[2] - c[0]) * tension, m2 = (c[3] - c[1]) * tension;
    return c[1] * h00 + m1 * h10 + c[2] * h01 + m2 * h11;
}

}  // namespace

Curve Curve::build(std::span<const Vec3d> points, bool closed, double tension, std::uint32_t samples_per_segment) {
    JAGE_PROFILE_ZONE("spline.curve", "spline");
    Curve c;
    c.points_.assign(points.begin(), points.end());
    c.closed_ = closed && points.size() >= 3;
    c.tension_ = std::isfinite(tension) ? tension : 0.5;
    c.per_segment_ = std::clamp(samples_per_segment, kMinSamples, kMaxSamples);
    const std::size_t n = c.points_.size();
    c.segments_ = n < 2 ? 0 : c.closed_ ? n : n - 1;
    c.cum_.reserve(c.segments_ * c.per_segment_ + 1);
    c.u_.reserve(c.segments_ * c.per_segment_ + 1);
    c.cum_.push_back(0);
    c.u_.push_back(0);
    double total = 0;
    Vec3d prev = n > 0 ? c.points_[0] : Vec3d{};
    for (std::size_t seg = 0; seg < c.segments_; ++seg) {
        Vec3d ctl[4];
        controls(c.points_, c.closed_, seg, ctl);
        // each segment starts where the last one ended, so the samples run from k = 1 and the control points land on exact table entries
        for (std::uint32_t k = 1; k <= c.per_segment_; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(c.per_segment_);
            const Vec3d pos = hermite(ctl, c.tension_, t);
            total += detail::length(pos - prev);
            c.cum_.push_back(total);
            c.u_.push_back(static_cast<double>(seg) + t);
            prev = pos;
        }
    }
    c.length_ = total;
    return c;
}

Curve Curve::from(const Spline& spline) {
    std::vector<Vec3d> points;
    points.reserve(spline.points.size());
    for (const Vec3& p : spline.points) points.push_back(to_double(p));
    return build(points, spline.closed, static_cast<double>(spline.tension), spline.samples_per_segment);
}

double Curve::distance_at_segment(std::size_t s) const noexcept {
    if (segments_ == 0) return 0;
    const std::size_t index = std::min(s, segments_) * per_segment_;
    return cum_[std::min(index, cum_.size() - 1)];
}

Curve::Sample Curve::evaluate_u(double u) const noexcept {
    if (segments_ == 0) return Sample{points_.empty() ? Vec3d{} : points_[0], Vec3d{}};
    double seg_f = std::floor(u);
    if (seg_f < 0) seg_f = 0;
    if (seg_f > static_cast<double>(segments_ - 1)) seg_f = static_cast<double>(segments_ - 1);
    const std::size_t seg = static_cast<std::size_t>(seg_f);
    const double t = std::clamp(u - seg_f, 0.0, 1.0);
    Vec3d ctl[4];
    controls(points_, closed_, seg, ctl);
    return Sample{hermite(ctl, tension_, t), normalize(hermite_derivative(ctl, tension_, t))};
}

Curve::Sample Curve::evaluate(double distance) const noexcept {
    if (!(length_ > 0)) return evaluate_u(0);
    const double d = std::clamp(distance, 0.0, length_);
    const auto upper = std::upper_bound(cum_.begin(), cum_.end(), d);
    const std::size_t j = static_cast<std::size_t>(upper - cum_.begin()) - 1;
    if (j + 1 >= cum_.size()) return evaluate_u(u_[j]);
    const double span = cum_[j + 1] - cum_[j];
    const double f = span > 0 ? (d - cum_[j]) / span : 0;
    return evaluate_u(u_[j] + (u_[j + 1] - u_[j]) * f);
}

}  // namespace jage::spline
