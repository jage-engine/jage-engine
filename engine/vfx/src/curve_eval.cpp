#include <algorithm>
#include <cmath>

#include "jage/vfx/curves.hpp"

// The curve functions the strict stop rule shares with the simulation (manual 31, "Stop actions").
namespace jage::vfx {

float evaluate_keys(const CurveKey* keys, std::uint32_t count, float t) noexcept {
    if (count == 0) return 0;
    if (count == 1 || t <= keys[0].time) return keys[0].value;
    if (t >= keys[count - 1].time) return keys[count - 1].value;
    std::uint32_t i = 0;
    while (i + 2 < count && keys[i + 1].time < t) ++i;
    const CurveKey& a = keys[i];
    const CurveKey& b = keys[i + 1];
    if (!std::isfinite(a.out_tangent) || !std::isfinite(b.in_tangent)) return a.value;
    const float dt = b.time - a.time;
    if (dt <= 0) return b.value;
    const float s = (t - a.time) / dt, s2 = s * s, s3 = s2 * s;
    return (2 * s3 - 3 * s2 + 1) * a.value + (s3 - 2 * s2 + s) * a.out_tangent * dt + (-2 * s3 + 3 * s2) * b.value + (s3 - s2) * b.in_tangent * dt;
}

float evaluate(const ParticleCurve& c, float t, float r) noexcept {
    switch (c.mode) {
        case ParticleCurveMode::Constant: return c.constant;
        case ParticleCurveMode::TwoConstants: return c.constant_min + (c.constant - c.constant_min) * r;
        case ParticleCurveMode::Curve: return evaluate_keys(c.keys, std::min<std::uint32_t>(c.count, kCurveKeys), t) * c.multiplier;
        case ParticleCurveMode::TwoCurves: {
            const float hi = evaluate_keys(c.keys, std::min<std::uint32_t>(c.count, kCurveKeys), t), lo = evaluate_keys(c.keys_min, std::min<std::uint32_t>(c.count_min, kCurveKeys), t);
            return (lo + (hi - lo) * r) * c.multiplier;
        }
    }
    return c.constant;
}

namespace {

// The Hermite segment at s in [0, 1], as evaluate_keys computes it
float hermite(const CurveKey& a, const CurveKey& b, float dt, float s) noexcept {
    const float s2 = s * s, s3 = s2 * s;
    return (2 * s3 - 3 * s2 + 1) * a.value + (s3 - 2 * s2 + s) * a.out_tangent * dt + (-2 * s3 + 3 * s2) * b.value + (s3 - s2) * b.in_tangent * dt;
}

}  // namespace

// the largest absolute value evaluate_keys gives for t in [0, 1]: the keys, each segment's ends in [0, 1] and its extrema between
float keys_bound(const CurveKey* keys, std::uint32_t count) noexcept {
    if (count == 0) return 0;
    float m = 0;
    for (std::uint32_t k = 0; k < count; ++k) m = std::max(m, std::fabs(keys[k].value));
    for (std::uint32_t i = 0; i + 1 < count; ++i) {
        const CurveKey& a = keys[i];
        const CurveKey& b = keys[i + 1];
        if (!std::isfinite(a.out_tangent) || !std::isfinite(b.in_tangent)) continue;  // the segment is a.value
        const float dt = b.time - a.time;
        if (!(dt > 0)) continue;  // b.value
        const float lo_t = std::max(a.time, 0.0f), hi_t = std::min(b.time, 1.0f);
        if (!(lo_t <= hi_t)) continue;
        const double ta = static_cast<double>(a.time), span = static_cast<double>(dt);
        const double s_lo = (static_cast<double>(lo_t) - ta) / span, s_hi = (static_cast<double>(hi_t) - ta) / span;
        m = std::max({m, std::fabs(hermite(a, b, dt, static_cast<float>(s_lo))), std::fabs(hermite(a, b, dt, static_cast<float>(s_hi)))});
        // h'(s) = A s^2 + B s + C
        const double m0 = static_cast<double>(a.out_tangent) * span, m1 = static_cast<double>(b.in_tangent) * span;
        const double va = static_cast<double>(a.value), vb = static_cast<double>(b.value);
        const double qa = 6.0 * (va - vb) + 3.0 * (m0 + m1);
        const double qb = 6.0 * (vb - va) - 4.0 * m0 - 2.0 * m1;
        const double qc = m0;
        double roots[2];
        int n = 0;
        if (qa == 0) {
            if (qb != 0) roots[n++] = -qc / qb;
        } else {
            const double disc = qb * qb - 4.0 * qa * qc;
            if (disc >= 0) {
                const double r = std::sqrt(disc);
                roots[n++] = (-qb - r) / (2.0 * qa);
                roots[n++] = (-qb + r) / (2.0 * qa);
            }
        }
        for (int k = 0; k < n; ++k)
            if (roots[k] > s_lo && roots[k] < s_hi) m = std::max(m, std::fabs(hermite(a, b, dt, static_cast<float>(roots[k]))));
    }
    return m;
}


float curve_bound(const ParticleCurve& c) noexcept {
    switch (c.mode) {
        case ParticleCurveMode::Constant: return std::fabs(c.constant);
        case ParticleCurveMode::TwoConstants: return std::max(std::fabs(c.constant), std::fabs(c.constant_min));
        case ParticleCurveMode::Curve: return keys_bound(c.keys, std::min<std::uint32_t>(c.count, kCurveKeys)) * std::fabs(c.multiplier);
        case ParticleCurveMode::TwoCurves:
            return std::max(keys_bound(c.keys, std::min<std::uint32_t>(c.count, kCurveKeys)), keys_bound(c.keys_min, std::min<std::uint32_t>(c.count_min, kCurveKeys))) * std::fabs(c.multiplier);
    }
    return std::fabs(c.constant);
}

}  // namespace jage::vfx
