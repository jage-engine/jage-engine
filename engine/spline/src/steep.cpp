// Steep stretches of a curve and the level line of the water on it (manual 36, "Steep stretches").
#include "jage/spline/steep.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "detail.hpp"

namespace jage::spline {
namespace {

constexpr std::uint32_t kPerSegment = 64;

struct Samples {
    std::vector<double> at, raw, line;
    std::vector<std::uint32_t> segment;
    std::vector<std::uint8_t> held;
    [[nodiscard]] std::size_t size() const noexcept { return at.size(); }
    void add(double d, double curve_y, double y, std::size_t s, bool holds) {
        at.push_back(d);
        raw.push_back(curve_y);
        line.push_back(y);
        segment.push_back(static_cast<std::uint32_t>(s));
        held.push_back(holds ? 1 : 0);
    }
};

Samples sample(const Curve& curve, const SplineCorridor* c) {
    Samples s;
    const double length = curve.length();
    const double from = c != nullptr ? std::clamp(static_cast<double>(c->start), 0.0, length) : 0.0;
    const double to = c != nullptr && c->end > c->start ? std::min(static_cast<double>(c->end), length) : length;
    const std::size_t points = curve.points().size();
    for (std::size_t j = 0; j < curve.segment_count(); ++j) {
        const double d0 = curve.distance_at_segment(j), span = curve.distance_at_segment(j + 1) - d0, middle = d0 + span * 0.5;
        const bool falls = c != nullptr && !c->drops.empty() && c->drops[std::min(j, c->drops.size() - 1)] != 0 && middle > from && middle < to;
        const double before = curve.points()[j].y, after = curve.points()[(j + 1) % points].y;
        for (std::uint32_t k = j == 0 ? 0 : 1; k <= kPerSegment; ++k) {
            const double d = d0 + span * (static_cast<double>(k) / kPerSegment), y = curve.evaluate(d).position.y;
            if (falls && k == kPerSegment / 2) s.add(d, y, before, j, true);
            s.add(d, y, !falls ? y : k < kPerSegment / 2 ? before : after, j, falls);
        }
    }
    return s;
}

// how steeply the line drops from sample i to the next
double slope(const Samples& s, std::size_t i) noexcept {
    const double down = s.line[i] - s.line[i + 1], along = s.at[i + 1] - s.at[i];
    return along > 0 ? down / along : down > 0 ? 1e300 : 0.0;
}

struct Run { std::size_t a, b; };  // samples, both included
std::vector<Run> steep_runs(const Samples& s) {
    std::vector<Run> runs;
    for (std::size_t i = 0; i + 1 < s.size(); ++i) {
        if (!(slope(s, i) > kSteepSlope)) continue;
        if (!runs.empty() && s.at[i] - s.at[runs.back().b] <= kSteepGap) runs.back().b = i + 1;
        else runs.push_back({i, i + 1});
    }
    return runs;
}

}  // namespace

LevelLine LevelLine::of(const Curve& curve, const SplineCorridor* corridor) {
    LevelLine out;
    if (curve.empty() || curve.closed()) return out;
    Samples s = sample(curve, corridor);
    const std::vector<Run> runs = steep_runs(s);
    if (runs.empty()) return out;
    const auto index_at = [&](double d, bool last) {
        const auto it = last ? std::upper_bound(s.at.begin(), s.at.end(), d) - 1 : std::lower_bound(s.at.begin(), s.at.end(), d);
        return static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(it - s.at.begin(), 0, static_cast<std::ptrdiff_t>(s.size()) - 1));
    };
    std::size_t done = 0;  // the foot of the stretch before
    for (std::size_t r = 0; r < runs.size(); ++r) {
        const auto [a, b] = runs[r];
        if (a < done) continue;
        const std::size_t first = s.segment[a], last = s.segment[b - 1];
        // two points each way, as far as the curve bulges for the drop; two drops share the ledge between them
        const auto ledge = [&](std::size_t before) { return index_at((s.at[runs[before].b] + s.at[runs[before + 1].a]) * 0.5, false); };
        const std::size_t from = std::max(r > 0 ? std::max(done, ledge(r - 1)) : done, index_at(curve.distance_at_segment(first > 1 ? first - 2 : 0), false));
        const std::size_t limit = r + 1 < runs.size() ? ledge(r) : s.size() - 1;
        const std::size_t to = std::max(b, std::min(limit, index_at(curve.distance_at_segment(std::min(last + 3, curve.segment_count())), true)));
        const std::vector<double> kept(s.line.begin() + static_cast<std::ptrdiff_t>(from), s.line.begin() + static_cast<std::ptrdiff_t>(to) + 1);
        for (std::size_t i = from + 1; i <= b; ++i) s.line[i] = std::min(s.line[i], s.line[i - 1]);
        for (std::size_t i = to; i-- > a;) s.line[i] = std::max(s.line[i], s.line[i + 1]);
        std::size_t lip = a, foot = b;
        if (slope(s, lip) > kLevelSlope) while (lip > from && slope(s, lip - 1) > kLevelSlope) --lip;
        else while (lip + 1 < b && !(slope(s, lip) > kLevelSlope)) ++lip;
        if (slope(s, foot - 1) > kLevelSlope) while (foot < to && slope(s, foot) > kLevelSlope) ++foot;
        else while (foot > lip + 1 && !(slope(s, foot - 1) > kLevelSlope)) --foot;
        if (s.line[lip] - s.line[foot] < kSteepDrop) {
            std::copy(kept.begin(), kept.end(), s.line.begin() + static_cast<std::ptrdiff_t>(from));
            continue;
        }
        out.steep_.push_back({s.at[from], s.at[lip], s.at[foot], s.at[to], s.line[lip], s.line[foot], s.at[lip] == s.at[foot]});
        done = foot;
    }
    if (out.steep_.empty()) return out;
    out.change_.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        out.change_.push_back(s.line[i] - s.raw[i]);
        if (out.change_.back() != 0) s.held[i] = 1;
    }
    out.at_ = std::move(s.at);
    out.height_ = std::move(s.line);
    out.held_ = std::move(s.held);
    return out;
}

double LevelLine::height(double distance, double y, bool after) const noexcept {
    if (steep_.empty()) return y;
    const auto next = after ? std::upper_bound(at_.begin(), at_.end(), distance) : std::lower_bound(at_.begin(), at_.end(), distance);
    if (next == at_.end()) return y + change_.back();
    const std::size_t i = static_cast<std::size_t>(next - at_.begin());
    if (i == 0) return y + change_.front();
    const double span = at_[i] - at_[i - 1], t = span > 0 ? std::clamp((distance - at_[i - 1]) / span, 0.0, 1.0) : 0.0;
    if (held_[i - 1] != 0 && held_[i] != 0) return height_[i - 1] + (height_[i] - height_[i - 1]) * t;
    return y + change_[i - 1] + (change_[i] - change_[i - 1]) * t;
}

std::vector<Frame> level_frames(const Curve& curve, const LevelLine& line, std::span<const double> distances) {
    using namespace detail;
    constexpr double kReach = 0.25;
    std::vector<Frame> out;
    out.reserve(distances.size());
    Vec3d ahead{0, 0, -1};
    // the way level at a distance, through a stretch that falls plumb by the curve's chord
    const auto level_way = [&](double d) {
        for (const double reach : {0.0, 0.5, 2.0, 8.0}) {
            const Vec3d v = reach > 0 ? curve.evaluate(d + reach).position - curve.evaluate(d - reach).position : curve.evaluate(d).tangent;
            if (const double l = std::sqrt(v.x * v.x + v.z * v.z); l > 0.05) return Vec3d{v.x / l, 0, v.z / l};
        }
        return ahead;
    };
    for (std::size_t i = 0; i < distances.size(); ++i) {
        const double d = distances[i];
        const bool after = i > 0 && distances[i - 1] == d, before = i + 1 < distances.size() && distances[i + 1] == d;
        const Curve::Sample at = curve.evaluate(d);
        Frame f;
        f.distance = d;
        f.position = {at.position.x, line.height(d, at.position.y, after), at.position.z};
        ahead = level_way(d);
        const double lo = std::max(0.0, after ? d : d - kReach), hi = std::min(curve.length(), before ? d : d + kReach);
        const Vec3d a = curve.evaluate(lo).position, b = curve.evaluate(hi).position;
        const double run = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.z - a.z) * (b.z - a.z));
        const double rise = line.height(hi, b.y, after) - line.height(lo, a.y, after && lo == d);
        f.tangent = normalize(Vec3d{ahead.x * run, rise, ahead.z * run});
        if (is_zero(f.tangent)) f.tangent = ahead;
        f.binormal = {-ahead.z, 0, ahead.x};
        f.normal = cross(f.binormal, f.tangent);
        out.push_back(f);
    }
    return out;
}

}  // namespace jage::spline
