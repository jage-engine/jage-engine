#include "jage/roads/line.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <limits>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"

namespace jage::roads {
namespace {
namespace dm = core::detmath;
constexpr double pi = std::numbers::pi;
XZ operator+(XZ a, XZ b) { return {a.x + b.x, a.z + b.z}; }
XZ operator-(XZ a, XZ b) { return {a.x - b.x, a.z - b.z}; }
XZ operator*(XZ a, double s) { return {a.x * s, a.z * s}; }
double dot(XZ a, XZ b) { return a.x * b.x + a.z * b.z; }
XZ left(XZ v) { return {v.z, -v.x}; }
double norm(XZ v) { return dm::hypot(v.x, v.z); }
XZ unit(XZ v) {
    const double n = norm(v);
    return n > 0 ? v * (1 / n) : XZ{std::numeric_limits<double>::quiet_NaN(),0};
}
XZ mirror(XZ v, XZ axis) { return axis * (2 * dot(axis, v)) - v; }

Sample evaluate(XZ start, XZ dir, double bend, double t) {
    if (bend == 0) return {start + dir * t, dir};
    double s = 0, c = 0;
    dm::sincos(t * bend, s, c);
    const double rise = c > 0 ? s * s / (1 + c) : 1 - c;
    return {start + dir * (s / bend) + left(dir) * (rise / bend), dir * c + left(dir) * s, bend};
}

template<class T>
std::size_t interval(const std::vector<T>& list, double m) {
    const auto it = std::upper_bound(list.begin(), list.end(), m, [](double v, const T& p) { return v < p.metre; });
    return it == list.begin() ? 0 : static_cast<std::size_t>(it - list.begin() - 1);
}
}  // namespace

Line Line::build(const Way& way, const Kind& kind, const Ground& ground, Problems& problems) {
    JAGE_PROFILE_ZONE("roads.build", "roads");
    Line out;
    out.rounding_ = kind.rounding;
    const auto& points = way.points;
    const std::size_t count = points.size();
    auto fail = [&](const std::string& id, const char* field, const char* reason) {
        problems.push_back({id, field, id + "." + field + " " + reason + "."});
        return Line{};
    };
    if (count < 2) return fail(way.id, "points", "needs at least two resolved positions");
    std::vector<XZ> directions(count);
    out.marks_.reserve(count);
    out.pieces_.reserve(2 * (count - 1));
    for (std::size_t i = 0; i < count; ++i) {
        const Point& p = points[i];
        if (i && norm(p.at - points[i - 1].at) < 1e-8) return fail(p.id, "at", "must differ from its neighbour");
        if (!p.y && !ground) return fail(p.id, p.lift ? "lift" : "y", "needs a ground source or a fixed height");
        const double y = p.y ? *p.y : ground(p.at) + p.lift.value_or(0);
        if (!std::isfinite(y)) return fail(p.id, "y", "needs a finite height");
        out.marks_.push_back({p.id, 0, y, 0, 0, p.y.has_value() || p.lift.has_value()});
    }
    const auto tangent = [&](std::size_t i) {
        const XZ a = points[i].at - points[i - 1].at, b = points[i + 1].at - points[i].at;
        return unit(a * (1 / dot(a, a)) + b * (1 / dot(b, b)));
    };
    for (std::size_t i = 0; i < count; ++i) {
        if (points[i].dir) {
            dm::sincos(*points[i].dir * (pi / 180), directions[i].x, directions[i].z);
        } else if (count == 2) directions[i] = unit(points[1].at - points[0].at);
        else if (i == 0) directions[i] = mirror(tangent(1), unit(points[1].at - points[0].at));
        else if (i + 1 == count) directions[i] = mirror(tangent(i - 1), unit(points[i].at - points[i - 1].at));
        else directions[i] = tangent(i);
        if (!std::isfinite(norm(directions[i]))) return fail(points[i].id, "dir", "needs a direction at a reversal");
    }
    double m = 0;
    const auto append = [&](XZ a, XZ b, XZ dir) {
        const XZ chord = b - a;
        const double n = norm(chord);
        if (!(n > 1e-10)) return false;
        const double across = dot(chord, left(dir)), along = dot(chord, dir);
        double bend = 2 * across / (n * n);
        double len = n;
        if (along >= 0 && std::abs(across) * n < 0.002 * (n + along)) {
            bend = 0;
            dir = unit(chord);
        } else {
            if (bend == 0) return false;
            len = 2 * dm::atan2(across, along) / bend;
        }
        if (!(len > 0 && len < 1e10 && m + len > m)) return false;
        out.pieces_.push_back({a, dir, m, len, bend});
        m += len;
        return true;
    };
    for (std::size_t i = 1; i < count; ++i) {
        const XZ start = points[i - 1].at, end = points[i].at, chord = end - start;
        const XZ a = directions[i - 1], b = directions[i];
        // Equal tangent lengths give a common tangent at the midpoint of the two tangent tips.
        const double u = dot(a - b, a - b), v = dot(chord, a + b), w = dot(chord, chord);
        const double root = std::sqrt(v * v + u * w);
        if (u == 0 && v <= 0) return fail(points[i].id, "dir", "cannot join the preceding tangent");
        const double d = v >= 0 ? w / (root + v) : (root - v) / u;
        const XZ mid = start + (chord + (a - b) * d) * 0.5;
        if (!append(start, mid, a) || !append(mid, end, mirror(b, unit(end - mid))))
            return fail(points[i].id, "dir", "cannot form a finite pair of arcs");
        out.marks_[i].metre = m;
    }
    auto& marks = out.marks_;
    const auto limit = [&](std::size_t i, std::size_t j) {
        if (points[i].y || points[i].lift) return;
        const double step = kind.max_climb * std::abs(marks[i].metre - marks[j].metre);
        marks[i].height = std::clamp(marks[i].height, marks[j].height - step, marks[j].height + step);
    };
    for (std::size_t i = 1; i < count; ++i) limit(i, i - 1);
    for (std::size_t i = count - 1; i > 0; --i) limit(i - 1, i);
    double half = 0;
    for (const Strip& strip : kind.strips) half += strip.width * 0.5;
    const auto widths = [&](auto field, auto side) {
        std::size_t prev = 0;
        double width = half;
        for (std::size_t i = 0; i < count; ++i) {
            if (!(points[i].*field)) continue;
            const double next = *(points[i].*field);
            if (!(points[prev].*field)) width = next;
            for (std::size_t j = prev; j < i; ++j) {
                const double t = (marks[j].metre - marks[prev].metre) / (marks[i].metre - marks[prev].metre);
                marks[j].*side = width + (next - width) * t;
            }
            width = next;
            prev = i;
        }
        for (std::size_t j = prev; j < count; ++j) marks[j].*side = width;
    };
    widths(&Point::l, &Mark::left);
    widths(&Point::r, &Mark::right);
    return out;
}

double Line::length() const noexcept { return marks_.empty() ? 0 : marks_.back().metre; }

Sample Line::at(double metre) const noexcept {
    if (pieces_.empty()) return {};
    const double m = std::clamp(metre, 0.0, length());
    const Piece& p = pieces_[interval(pieces_, m)];
    Sample s = evaluate(p.start, p.direction, p.bend, m - p.metre);
    const auto i = std::min(interval(marks_, m), marks_.size() - 2);
    const Mark& a = marks_[i];
    const Mark& b = marks_[i + 1];
    const double span = b.metre - a.metre, t = (m - a.metre) / span;
    s.left = a.left + (b.left - a.left) * t;
    s.right = a.right + (b.right - a.right) * t;
    s.height = a.height + (b.height - a.height) * t;
    s.climb = (b.height - a.height) / span;
    const auto round_grade = [&](double distance, double other, double sign, double neighbour, bool fixed) {
        const double width = 0.5 * std::min({rounding_, span, neighbour});
        if (distance >= width) return;
        const double u = distance / width, delta = (other - s.climb) * 0.5;
        // Blend ground grades without overshoot. A fixed height needs a correction that vanishes at the mark.
        if (!fixed) {
            s.height -= sign * delta * width * 0.5 * (1 - u) * (1 - u);
            s.climb += delta * (1 - u);
            return;
        }
        s.height += sign * delta * distance * (1 - u) * (1 - u);
        s.climb += delta * (1 - u) * (1 - 3 * u);
    };
    if (i) {
        const Mark& prev = marks_[i - 1];
        round_grade(m - a.metre, (a.height - prev.height) / (a.metre - prev.metre), 1, a.metre - prev.metre, a.fixed);
    }
    if (i + 2 < marks_.size()) {
        const Mark& next = marks_[i + 2];
        round_grade(b.metre - m, (next.height - b.height) / (next.metre - b.metre), -1, next.metre - b.metre, b.fixed);
    }
    return s;
}

std::optional<double> Line::metres(const Place& place) const noexcept {
    for (const Mark& mark : marks_) if (mark.id == place.point) return mark.metre + place.offset;
    return {};
}

Place Line::place(double metre) const {
    if (marks_.empty()) return {};
    auto i = interval(marks_, metre);
    if (i + 1 < marks_.size() && marks_[i + 1].metre - metre < metre - marks_[i].metre) ++i;
    if (marks_[i].id == ".from" && i + 1 < marks_.size()) ++i;
    if (marks_[i].id == ".to" && i) --i;
    return {marks_[i].id, metre - marks_[i].metre};
}

Nearest Line::nearest(XZ point) const noexcept {
    Nearest best{};
    if (pieces_.empty()) return best;
    best.distance = norm(point - pieces_.front().start) + 1;
    for (const Piece& p : pieces_) {
        const XZ v = point - p.start;
        const double u = dot(v, p.direction);
        double t = u;
        if (p.bend != 0) {
            double angle = dm::atan2(p.bend * u, 1 - p.bend * dot(v, left(p.direction)));
            if (angle * p.bend < 0) angle += p.bend > 0 ? 2 * pi : -2 * pi;
            t = angle / p.bend;
        }
        for (double d : {0.0, std::clamp(t, 0.0, p.length), p.length}) {
            const Sample s = evaluate(p.start, p.direction, p.bend, d);
            const XZ delta = point - s.position;
            const double distance = norm(delta);
            if (distance < best.distance) best = {p.metre + d, dot(delta, left(s.direction)), distance};
        }
    }
    return best;
}

Line Line::parallel(double offset, Problems& problems) const {
    Line out = *this;
    double m = 0;
    std::size_t mark = 0;
    for (Piece& p : out.pieces_) {
        const double factor = 1 - offset * p.bend;
        if (!(factor > 0) || !std::isfinite(offset) || !(m + p.length * factor > m)) {
            problems.push_back({"line", "offset", "line.offset must stay inside the radius of every inside bend."});
            return {};
        }
        if (mark < marks_.size() && marks_[mark].metre == p.metre) out.marks_[mark++].metre = m;
        p.start = p.start + left(p.direction) * offset;
        p.bend /= factor;
        p.length *= factor;
        p.metre = m;
        m += p.length;
    }
    if (!out.marks_.empty()) out.marks_.back().metre = m;
    return out;
}

std::vector<XZ> Line::points(double error) const {
    std::vector<XZ> result;
    if (!(error > 0) || pieces_.empty()) return result;
    for (const Piece& p : pieces_) {
        const double k = std::abs(p.bend);
        const double angle = k == 0 ? pi : 2 * dm::acos(std::max(0.0, 1 - error * k));
        if (!(angle > 0)) return {};
        const double n = std::max(1.0, std::ceil(k * p.length / angle));
        if (n > 1000000 - static_cast<double>(result.size())) return {};
        const auto count = static_cast<std::size_t>(n);
        for (std::size_t i = 0; i < count; ++i)
            result.push_back(evaluate(p.start, p.direction, p.bend, p.length * (static_cast<double>(i) / n)).position);
    }
    result.push_back(at(length()).position);
    return result;
}

}  // namespace jage::roads
