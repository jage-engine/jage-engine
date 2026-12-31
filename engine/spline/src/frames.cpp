// Rotation-minimising frames by double reflection (Wang, Juettler, Zheng, Liu 2008) and what stands on them (manual 36, "Frames").
#include <algorithm>
#include <cmath>
#include <limits>

#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::spline {
namespace detail {

Vec3d seed_normal(Vec3d tangent, Vec3d up) noexcept {
    const Vec3d t = normalize(tangent);
    if (is_zero(t)) return {0, 1, 0};
    Vec3d ref = up;
    if (std::fabs(dot(t, normalize(ref))) > 0.9999) ref = std::fabs(dot(t, Vec3d{1, 0, 0})) > 0.9999 ? Vec3d{0, 1, 0} : Vec3d{1, 0, 0};
    const double d = dot(ref, t);
    const Vec3d n = normalize(ref - t * d);
    return is_zero(n) ? Vec3d{0, 1, 0} : n;
}

Vec3d reorthogonalize(Vec3d n, Vec3d t) noexcept {
    const double d = dot(n, t);
    const Vec3d p = normalize(n - t * d);
    return is_zero(p) ? seed_normal(t, {0, 1, 0}) : p;
}

Frame make_frame(double distance, Vec3d position, Vec3d tangent, Vec3d normal) noexcept {
    Frame f;
    f.distance = distance;
    f.position = position;
    f.tangent = tangent;
    f.normal = normal;
    f.binormal = cross(tangent, normal);
    return f;
}

namespace {
// Rodrigues rotation of v about the unit axis by angle radians.
Vec3d rotate_about(Vec3d v, Vec3d axis, double angle) noexcept {
    const double s = core::detmath::sin(angle), c = core::detmath::cos(angle);
    const Vec3d k = cross(axis, v);
    const double d = dot(axis, v) * (1 - c);
    return v * c + k * s + axis * d;
}
}  // namespace

void close_holonomy(std::vector<Frame>& frames) noexcept {
    const Frame first = frames.front(), last = frames.back();
    // a sample list that does not return to the start tangent did not span the loop, and a correction would be wrong
    if (dot(first.tangent, last.tangent) < 0.999) return;
    const double residual = core::detmath::atan2(dot(cross(last.normal, first.normal), last.tangent), dot(last.normal, first.normal));
    if (std::fabs(residual) < 1e-9) return;
    const double span = last.distance - first.distance;
    if (!(span > 0)) return;
    for (std::size_t i = 1; i < frames.size(); ++i) {
        const Frame f = frames[i];
        const double angle = residual * (f.distance - first.distance) / span;
        frames[i] = make_frame(f.distance, f.position, f.tangent, reorthogonalize(rotate_about(f.normal, f.tangent, angle), f.tangent));
    }
}

}  // namespace detail

using namespace detail;

Vec3d transport_normal(Vec3d pos_a, Vec3d tan_a, Vec3d normal, Vec3d pos_b, Vec3d tan_b) noexcept {
    const Vec3d v1 = pos_b - pos_a;
    const double c1 = dot(v1, v1);
    // coincident samples have nothing to transport through: the normal stays
    Vec3d r_l = normal, t_l = tan_a;
    if (c1 > 1e-24) {
        const double f1 = (2 / c1) * dot(v1, normal);
        r_l = normal - v1 * f1;
        const double f2 = (2 / c1) * dot(v1, tan_a);
        t_l = tan_a - v1 * f2;
    }
    const Vec3d v2 = tan_b - t_l;
    const double c2 = dot(v2, v2);
    // the reflected tangent already is the target: the second reflection is the identity
    if (c2 <= 1e-24) return reorthogonalize(r_l, tan_b);
    const double f3 = (2 / c2) * dot(v2, r_l);
    return reorthogonalize(r_l - v2 * f3, tan_b);
}

std::vector<double> ring_distances(const Curve& curve, double step, double from, double to) {
    std::vector<double> out;
    const double length = curve.length();
    const double a = std::clamp(from, 0.0, length);
    const double raw_to = to > from ? to : length;
    const double b = std::clamp(raw_to, a, length);
    if (!(step > 0) || !(b > a)) return out;
    const double epsilon = step * 1e-9;
    for (std::uint32_t k = 0; out.size() < kMaxSweepRings; ++k) {
        const double d = a + static_cast<double>(k) * step;
        if (!(d < b - epsilon)) break;
        out.push_back(d);
    }
    if (out.size() < kMaxSweepRings) out.push_back(b);
    return out;
}

std::vector<Frame> build_frames(const Curve& curve, std::span<const double> distances, const FrameOptions& options) {
    JAGE_PROFILE_ZONE("spline.frames", "spline");
    std::vector<Frame> frames;
    if (distances.empty()) return frames;
    frames.reserve(distances.size());
    // a curve without length has no tangent: a world-aligned frame instead of zero vectors
    Curve::Sample first = curve.evaluate(distances[0]);
    Vec3d tangent = normalize(first.tangent);
    // a stalled tangent (a control point of a tension 0 curve) continues the seed's, as it continues the previous frame's inside a chain
    if (is_zero(tangent)) tangent = options.seed != nullptr ? options.seed->tangent : Vec3d{0, 0, -1};
    const Vec3d normal = options.seed == nullptr ? seed_normal(tangent, options.up)
                                                 : transport_normal(options.seed->position, options.seed->tangent, options.seed->normal, first.position, tangent);
    frames.push_back(make_frame(distances[0], first.position, tangent, normal));
    for (std::size_t i = 1; i < distances.size(); ++i) {
        const Frame& prev = frames[i - 1];
        const Curve::Sample s = curve.evaluate(distances[i]);
        Vec3d t = normalize(s.tangent);
        if (is_zero(t)) t = prev.tangent;
        frames.push_back(make_frame(distances[i], s.position, t, transport_normal(prev.position, prev.tangent, prev.normal, s.position, t)));
    }
    if (options.close_seam && curve.closed() && frames.size() > 2 && curve.length() > 0) close_holonomy(frames);
    return frames;
}

std::vector<Frame> build_frames(const Curve& curve, double step, const FrameOptions& options) {
    const std::vector<double> distances = ring_distances(curve, step);
    return build_frames(curve, distances, options);
}

std::vector<double> frame_twists(std::span<const Frame> frames) {
    std::vector<double> out;
    for (std::size_t i = 1; i < frames.size(); ++i) {
        const Frame& a = frames[i - 1];
        const Frame& b = frames[i];
        // the shortest rotation taking a's tangent to b's, applied to a's normal: parallel transport, independent of the double reflection
        const Vec3d axis = cross(a.tangent, b.tangent);
        const double axis_len = length(axis);
        Vec3d moved = a.normal;
        if (axis_len > 1e-12) {
            const Vec3d unit = axis * (1 / axis_len);
            const double angle = core::detmath::atan2(axis_len, dot(a.tangent, b.tangent));
            const double s = core::detmath::sin(angle), c = core::detmath::cos(angle);
            moved = a.normal * c + cross(unit, a.normal) * s + unit * (dot(unit, a.normal) * (1 - c));
        }
        const Vec3d p = reorthogonalize(moved, b.tangent);
        out.push_back(core::detmath::atan2(dot(cross(p, b.normal), b.tangent), dot(p, b.normal)));
    }
    return out;
}

namespace {
Quat basis_quat(Vec3d x, Vec3d y, Vec3d z) noexcept {
    const double m00 = x.x, m10 = x.y, m20 = x.z, m01 = y.x, m11 = y.y, m21 = y.z, m02 = z.x, m12 = z.y, m22 = z.z;
    const double trace = m00 + m11 + m22;
    double q[4];
    if (trace > 0) {
        const double s = 0.5 / std::sqrt(trace + 1);
        q[0] = (m21 - m12) * s; q[1] = (m02 - m20) * s; q[2] = (m10 - m01) * s; q[3] = 0.25 / s;
    } else if (m00 > m11 && m00 > m22) {
        const double s = 2 * std::sqrt(1 + m00 - m11 - m22);
        q[0] = 0.25 * s; q[1] = (m01 + m10) / s; q[2] = (m02 + m20) / s; q[3] = (m21 - m12) / s;
    } else if (m11 > m22) {
        const double s = 2 * std::sqrt(1 + m11 - m00 - m22);
        q[0] = (m01 + m10) / s; q[1] = 0.25 * s; q[2] = (m12 + m21) / s; q[3] = (m02 - m20) / s;
    } else {
        const double s = 2 * std::sqrt(1 + m22 - m00 - m11);
        q[0] = (m02 + m20) / s; q[1] = (m12 + m21) / s; q[2] = 0.25 * s; q[3] = (m10 - m01) / s;
    }
    return Quat{static_cast<float>(q[0]), static_cast<float>(q[1]), static_cast<float>(q[2]), static_cast<float>(q[3])};
}
}  // namespace

Quat frame_quat(const Frame& frame) noexcept { return basis_quat(frame.binormal, frame.normal, frame.tangent * -1.0); }

Quat yaw_only_quat(Vec3d tangent) noexcept {
    const double yaw = core::detmath::atan2(-tangent.x, -tangent.z);
    return Quat{0, static_cast<float>(core::detmath::sin(yaw * 0.5)), 0, static_cast<float>(core::detmath::cos(yaw * 0.5))};
}

Quat tangent_quat(Vec3d tangent) noexcept {
    const double horizontal = std::sqrt(tangent.x * tangent.x + tangent.z * tangent.z);
    if (horizontal < 1e-9 && std::fabs(tangent.y) < 1e-9) return Quat{};
    const double half_yaw = 0.5 * core::detmath::atan2(-tangent.x, -tangent.z), half_pitch = 0.5 * core::detmath::atan2(tangent.y, horizontal);
    const double cy = core::detmath::cos(half_yaw), sy = core::detmath::sin(half_yaw), cp = core::detmath::cos(half_pitch), sp = core::detmath::sin(half_pitch);
    return Quat{static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
}

FrameTable build_frame_table(const Curve& curve) {
    FrameTable t;
    t.step = std::max(0.25, curve.length() / 8192.0);
    t.frames = build_frames(curve, ring_distances(curve, t.step));
    for (std::size_t from = 0; from < t.frames.size(); from += FrameTable::kBlock) {
        FrameTable::Box b{t.frames[from].position, t.frames[from].position};
        for (std::size_t i = from; i < std::min(from + FrameTable::kBlock, t.frames.size()); ++i) {
            const Vec3d p = t.frames[i].position;
            b.lo = {std::min(b.lo.x, p.x), std::min(b.lo.y, p.y), std::min(b.lo.z, p.z)};
            b.hi = {std::max(b.hi.x, p.x), std::max(b.hi.y, p.y), std::max(b.hi.z, p.z)};
        }
        t.boxes.push_back(b);
    }
    return t;
}

std::size_t nearest_ring(const FrameTable& table, Vec3d point) noexcept {
    const auto squared = [](double x, double y, double z) { return x * x + y * y + z * z; };
    const auto outside = [](double v, double lo, double hi) { return v < lo ? lo - v : v > hi ? v - hi : 0.0; };
    // no more than the squared distance to any ring in the box: each step rounds the same way for both
    const auto bound = [&](const FrameTable::Box& b) { return squared(outside(point.x, b.lo.x, b.hi.x), outside(point.y, b.lo.y, b.hi.y), outside(point.z, b.lo.z, b.hi.z)); };
    std::size_t best = 0;
    double least = std::numeric_limits<double>::infinity();
    const auto read = [&](std::size_t block) {
        for (std::size_t i = block * FrameTable::kBlock; i < std::min((block + 1) * FrameTable::kBlock, table.frames.size()); ++i) {
            const Vec3d f = table.frames[i].position;
            const double d = squared(point.x - f.x, point.y - f.y, point.z - f.z);
            if (d < least || (d == least && i < best)) { least = d; best = i; }
        }
    };
    std::size_t first = 0;
    double nearest = std::numeric_limits<double>::infinity();
    for (std::size_t k = 0; k < table.boxes.size(); ++k)
        if (const double d = bound(table.boxes[k]); d < nearest) { nearest = d; first = k; }
    read(first);
    for (std::size_t k = 0; k < table.boxes.size(); ++k)
        if (k != first && bound(table.boxes[k]) <= least) read(k);
    return best;
}

Frame frame_at(const Curve& curve, const FrameTable& table, double distance) {
    const double d = std::clamp(distance, 0.0, curve.length());
    if (table.frames.empty()) {
        const Curve::Sample s = curve.evaluate(d);
        const Vec3d t = is_zero(s.tangent) ? Vec3d{0, 0, -1} : s.tangent;
        return make_frame(d, s.position, t, seed_normal(t, {0, 1, 0}));
    }
    if (d >= table.frames.back().distance) return table.frames.back();
    const auto upper = std::upper_bound(table.frames.begin(), table.frames.end(), d, [](double v, const Frame& f) { return v < f.distance; });
    const Frame& base = *(upper == table.frames.begin() ? upper : upper - 1);
    if (base.distance == d) return base;
    const Curve::Sample s = curve.evaluate(d);
    Vec3d t = normalize(s.tangent);
    if (is_zero(t)) t = base.tangent;
    return make_frame(d, s.position, t, transport_normal(base.position, base.tangent, base.normal, s.position, t));
}

std::uint64_t frames_hash(std::span<const Frame> frames) noexcept {
    std::uint64_t h = 0;
    for (const Frame& f : frames) {
        const double v[13] = {f.distance, f.position.x, f.position.y, f.position.z, f.tangent.x, f.tangent.y, f.tangent.z, f.normal.x, f.normal.y, f.normal.z, f.binormal.x, f.binormal.y, f.binormal.z};
        h = core::xxh64(v, sizeof v, h);
    }
    return h;
}

}  // namespace jage::spline
