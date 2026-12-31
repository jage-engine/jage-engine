// The clock and value arithmetic of the tracks: integer 64.64 phases, IEEE operations, detmath for every angle.
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::tween::detail {
namespace {

namespace dm = core::detmath;
constexpr double kPi = 3.14159265358979311600e+00;
constexpr double kTwo32 = 4294967296.0;
constexpr std::uint64_t kMaxWhole = std::uint64_t{1} << 62;
constexpr double D(float f) noexcept { return static_cast<double>(f); }

std::uint64_t magnitude(std::int64_t v) noexcept { return v < 0 ? 0 - static_cast<std::uint64_t>(v) : static_cast<std::uint64_t>(v); }

double snap_double(double v, bool snap) noexcept { return snap ? std::round(v) : v; }

schema::Quat from_doubles(const double q[4]) noexcept { return {static_cast<float>(q[0]), static_cast<float>(q[1]), static_cast<float>(q[2]), static_cast<float>(q[3])}; }

template <typename T> void store(void* p, T v) noexcept { std::memcpy(p, &v, sizeof(T)); }
template <typename T> T load(const void* p) noexcept { T v; std::memcpy(&v, p, sizeof(T)); return v; }

void write_number(std::uint8_t* p, schema::Kind kind, double x, bool snap) noexcept {
    switch (kind) {
        case schema::Kind::F32: store(p, snap_value(static_cast<float>(x), snap)); break;
        case schema::Kind::F64: store(p, snap_double(x, snap)); break;
        case schema::Kind::I8: store(p, core::saturate_cast<std::int8_t>(std::round(x))); break;
        case schema::Kind::I16: store(p, core::saturate_cast<std::int16_t>(std::round(x))); break;
        case schema::Kind::I32: store(p, core::saturate_cast<std::int32_t>(std::round(x))); break;
        case schema::Kind::U8: store(p, core::saturate_cast<std::uint8_t>(std::round(x))); break;
        case schema::Kind::U16: store(p, core::saturate_cast<std::uint16_t>(std::round(x))); break;
        case schema::Kind::U32: store(p, core::saturate_cast<std::uint32_t>(std::round(x))); break;
        case schema::Kind::Bool: store(p, x >= 0.5); break;
        default: break;
    }
}

// Base steps of `seconds` at `hz`; a count within one part per million of a whole number is that number.
double steps_of(double seconds, std::uint32_t hz) noexcept {
    const double d = seconds * static_cast<double>(hz);
    const double r = std::round(d);
    return r >= 1 && std::fabs(d - r) <= 1e-6 * d ? r : d;
}

void mul_mat4_d(const double a[16], const double b[16], double out[16]) noexcept {
    double r[16];
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] = a[0 * 4 + row] * b[c * 4 + 0] + a[1 * 4 + row] * b[c * 4 + 1] +
                             a[2 * 4 + row] * b[c * 4 + 2] + a[3 * 4 + row] * b[c * 4 + 3];
        }
    }
    std::memcpy(out, r, sizeof r);
}

void trs_d(const scene::Transform& t, double out[16]) noexcept {
    const double x = D(t.rotation.x), y = D(t.rotation.y), z = D(t.rotation.z), w = D(t.rotation.w);
    const double r00 = 1.0 - 2.0 * (y * y + z * z), r01 = 2.0 * (x * y - z * w), r02 = 2.0 * (x * z + y * w);
    const double r10 = 2.0 * (x * y + z * w), r11 = 1.0 - 2.0 * (x * x + z * z), r12 = 2.0 * (y * z - x * w);
    const double r20 = 2.0 * (x * z - y * w), r21 = 2.0 * (y * z + x * w), r22 = 1.0 - 2.0 * (x * x + y * y);
    const double sx = D(t.scale.x), sy = D(t.scale.y), sz = D(t.scale.z);
    out[0] = r00 * sx; out[1] = r10 * sx; out[2] = r20 * sx; out[3] = 0.0;
    out[4] = r01 * sy; out[5] = r11 * sy; out[6] = r21 * sy; out[7] = 0.0;
    out[8] = r02 * sz; out[9] = r12 * sz; out[10] = r22 * sz; out[11] = 0.0;
    out[12] = D(t.position.x); out[13] = D(t.position.y); out[14] = D(t.position.z); out[15] = 1.0;
}

float safe_div(float num, float den) noexcept {
    return std::fabs(den) > 1e-12f ? static_cast<float>(D(num) / D(den)) : num;
}

}  // namespace

schema::Quat slerp_quat(schema::Quat a, schema::Quat b, float e) noexcept {
    double ax = D(a.x), ay = D(a.y), az = D(a.z), aw = D(a.w), bx = D(b.x), by = D(b.y), bz = D(b.z), bw = D(b.w);
    double d = ax * bx + ay * by + az * bz + aw * bw;
    if (d < 0) { bx = -bx; by = -by; bz = -bz; bw = -bw; d = -d; }
    double wa = 1.0 - static_cast<double>(e), wb = static_cast<double>(e);
    if (d < 0.9999999) {
        const double theta = dm::acos(d > 1 ? 1.0 : d);
        const double s = dm::sin(theta);
        wa = dm::sin((1.0 - static_cast<double>(e)) * theta) / s;
        wb = dm::sin(static_cast<double>(e) * theta) / s;
    }
    double x = wa * ax + wb * bx, y = wa * ay + wb * by, z = wa * az + wb * bz, w = wa * aw + wb * bw;
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (n > 0) { x = x / n; y = y / n; z = z / n; w = w / n; }
    return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z), static_cast<float>(w)};
}

core::LoopStep scaled_step(core::LoopTime step, std::int64_t rate) noexcept {
    if (rate == kTimeScaleOne) return core::LoopStep{step.loops, step.fraction};
    if (rate == 0) return core::LoopStep{};
    const std::uint64_t r = magnitude(rate);
    const std::uint64_t loops = step.loops < 0 ? 0 : static_cast<std::uint64_t>(step.loops);
    const core::Mul128 f = core::mul128(step.fraction, r);
    const core::Mul128 l = core::mul128(loops, r);
    const std::uint64_t mid = l.lo + f.hi;
    const std::uint64_t top = l.hi + (mid < l.lo ? 1u : 0u);
    std::uint64_t whole = (top << 32) | (mid >> 32);
    std::uint64_t frac = (mid << 32) | (f.lo >> 32);
    // rounded up, as the step itself: a whole number of scaled steps still ends the loop on its last step
    if ((f.lo & 0xffffffffull) != 0) { frac = frac + 1; if (frac == 0) whole = whole + 1; }
    if ((top >> 32) != 0 || whole > kMaxWhole) { whole = kMaxWhole; frac = 0; }
    const core::LoopStep up{static_cast<std::int64_t>(whole), frac};
    if (rate > 0) return up;
    return core::LoopStep{-up.whole - (frac != 0 ? 1 : 0), 0 - frac};
}

std::int64_t to_scale(double rate) noexcept {
    constexpr double kLimit = 2147483647.0;
    const double r = rate > kLimit ? kLimit : rate < -kLimit ? -kLimit : rate;
    return core::saturate_cast<std::int64_t>(std::round(r * kTwo32));
}

double from_scale(std::int64_t rate) noexcept { return static_cast<double>(rate) / kTwo32; }

std::int64_t combine_scales(std::int64_t own, std::int64_t group) noexcept {
    if (group == kTimeScaleOne) return own;
    if (own == kTimeScaleOne) return group;
    const core::Mul128 p = core::mul128(magnitude(own), magnitude(group));
    std::uint64_t m = (p.hi << 32) | (p.lo >> 32);
    if ((p.hi >> 32) != 0 || m > (std::uint64_t{1} << 62)) m = std::uint64_t{1} << 62;
    const auto v = static_cast<std::int64_t>(m);
    return (own < 0) != (group < 0) ? -v : v;
}

std::uint64_t hold_steps(double seconds, std::uint32_t base_hz) noexcept {
    if (!(seconds > 0) || base_hz == 0) return 0;
    const double k = steps_of(seconds, base_hz);
    constexpr double kLimit = 2147483647.0;
    const double clamped = k > kLimit ? kLimit : k;
    return core::saturate_cast<std::uint64_t>(std::round(clamped * kTwo32));
}

std::uint32_t next_serial(std::uint32_t tick, std::uint32_t previous, std::uint64_t entity, std::uint32_t lane) noexcept {
    std::uint64_t z = (static_cast<std::uint64_t>(tick) << 32 | previous) ^ (entity * 0x9E3779B97F4A7C15ull) ^ (static_cast<std::uint64_t>(lane) * 0xC2B2AE3D27D4EB4Full);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z = z ^ (z >> 31);
    auto s = static_cast<std::uint32_t>(z >> 32);
    if (s == previous) s = s + 1;
    if (s == 0) s = previous == 1 ? 2u : 1u;
    return s;
}

core::LoopTime loops_per_step(double duration, std::uint32_t hz) noexcept {
    const double d = steps_of(duration, hz);
    if (!(d > 0) || !std::isfinite(d)) return core::LoopTime{};
    int e = 0;
    const double f = std::frexp(d, &e);
    const auto m = static_cast<std::uint64_t>(std::ldexp(f, 53));
    const int full = 64 - (e - 53);
    if (full < 0) return core::LoopTime{0, 1};
    if (full - 127 > 63) return core::LoopTime{static_cast<std::int64_t>(kMaxWhole), 0};
    const int shift = full < 127 ? full : 127;
    // 2^shift / m, rounded up: a whole number of steps per loop ends the loop on its last step
    std::uint64_t hi = 0, lo = 0, rem = 0;
    for (int bit = 127; bit >= 0; --bit) {
        rem = (rem << 1) | (bit == shift ? 1u : 0u);
        hi = (hi << 1) | (lo >> 63);
        lo = lo << 1;
        if (rem >= m) { rem -= m; lo |= 1u; }
    }
    if (rem != 0) { lo = lo + 1; if (lo == 0) hi = hi + 1; }
    for (int extra = full - shift; extra > 0; --extra) {
        if (hi > kMaxWhole) break;
        hi = (hi << 1) | (lo >> 63);
        lo = lo << 1;
    }
    if (hi > kMaxWhole) return core::LoopTime{static_cast<std::int64_t>(kMaxWhole), 0};
    return core::LoopTime{static_cast<std::int64_t>(hi), lo};
}

void resolve_step(TweenClock& c, const TweenSpec& sp, std::uint32_t base_hz) noexcept {
    const core::LoopStep s = scaled_step(loops_per_step(static_cast<double>(sp.duration), base_hz), sp.time_scale);
    c.per_step = core::LoopTime{s.whole, s.fraction};
    c.step_hz = base_hz;
    if (sp.time_scale < 0) c.flags = static_cast<std::uint8_t>(c.flags | kFlagReverse);
    else c.flags = static_cast<std::uint8_t>(c.flags & ~kFlagReverse);
}

void rescale(TweenClock& c, const TweenSpec& sp) noexcept {
    if (sp.time_scale < 0) c.flags = static_cast<std::uint8_t>(c.flags | kFlagReverse);
    else c.flags = static_cast<std::uint8_t>(c.flags & ~kFlagReverse);
    if (c.step_hz != 0) resolve_step(c, sp, c.step_hz);
}

void refresh_step(TweenClock& c, const TweenSpec& sp, std::uint32_t base_hz) noexcept {
    const std::uint32_t old_hz = c.step_hz;
    const bool fresh = old_hz == 0 && c.phase == start_phase(c, sp);
    resolve_step(c, sp, base_hz);
    if (fresh) c.phase = start_phase(c, sp);
    if ((c.channel_flags & (kChanHoldingLoop | kChanHoldingEnd)) != 0) {
        if (old_hz == 0) {
            c.phase.fraction = hold_steps((c.channel_flags & kChanHoldingEnd) != 0 ? static_cast<double>(sp.end_delay) : static_cast<double>(sp.loop_delay), base_hz);
        } else if (old_hz != base_hz) {
            const double secs = static_cast<double>(c.phase.fraction) / (kTwo32 * static_cast<double>(old_hz));
            c.phase.fraction = hold_steps(secs, base_hz);
        }
    }
}

core::LoopTime start_phase(const TweenClock& c, const TweenSpec& sp) noexcept {
    if ((c.flags & kFlagInstant) != 0 || !(sp.delay > 0) || !(sp.duration > 0)) return core::LoopTime{};
    if (c.step_hz != 0) {
        const double k = steps_of(static_cast<double>(sp.delay), c.step_hz);
        if (k == std::round(k) && k <= 1099511627776.0) {
            // minus k whole steps, exactly
            const auto n = static_cast<std::uint64_t>(k);
            const core::LoopTime step = loops_per_step(static_cast<double>(sp.duration), c.step_hz);
            const core::Mul128 f = core::mul128(step.fraction, n);
            const std::uint64_t whole = static_cast<std::uint64_t>(step.loops) * n + f.hi;
            const core::LoopStep up{static_cast<std::int64_t>(whole > kMaxWhole ? kMaxWhole : whole), f.lo};
            return core::LoopTime{-up.whole - (up.fraction != 0 ? 1 : 0), 0 - up.fraction};
        }
    }
    return core::loop_time(-static_cast<double>(sp.delay) / static_cast<double>(sp.duration));
}

Advance advance_with_delays(TweenClock& c, const TweenSpec& sp, std::uint32_t base_hz) noexcept {
    Advance a;
    const bool is_world = (c.channel_flags & kChanWorld) != 0;
    const std::uint64_t dec = sp.time_scale > 0 ? static_cast<std::uint64_t>(sp.time_scale) : 0;
    if ((c.channel_flags & kChanHoldingLoop) != 0) {
        if (c.phase.fraction <= dec) {
            c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~kChanHoldingLoop);
            c.phase.fraction = 0;
            a.write = true;
        } else {
            c.phase.fraction -= dec;
            if (is_world) {
                a.write_end = true;
                a.end_loop = c.phase.loops > 0 ? c.phase.loops : 1;
            }
        }
        return a;
    }
    if ((c.channel_flags & kChanHoldingEnd) != 0) {
        if (c.phase.fraction <= dec) {
            c.channel_flags = static_cast<std::uint8_t>(c.channel_flags & ~kChanHoldingEnd);
            c.phase.fraction = 0;
            a.completed = true;
            a.end_loop = end_loops(c, c.phase);
        } else {
            c.phase.fraction -= dec;
            if (is_world) {
                a.write_end = true;
                a.end_loop = end_loops(c, c.phase);
            }
        }
        return a;
    }
    const core::LoopTime prev = c.phase;
    const Advance base = advance(c);
    if (base.completed) {
        if ((c.channel_flags & kChanHasEndDelay) != 0 && sp.end_delay > 0) {
            c.phase = core::LoopTime{(c.flags & kFlagInstant) != 0 ? 1 : c.loops, hold_steps(static_cast<double>(sp.end_delay), base_hz)};
            c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanHoldingEnd);
            a.started = base.started;
            a.write_end = true;
            a.end_loop = end_loops(c, c.phase);
            return a;
        }
        a = base;
        a.end_loop = end_loops(c, c.phase);
        return a;
    }
    if (base.loop_done && (c.flags & kFlagReverse) == 0 && (c.channel_flags & kChanHasLoopDelay) != 0 && sp.loop_delay > 0) {
        const std::int64_t next_loop = prev.loops >= 0 ? prev.loops + 1 : 1;
        c.phase = core::LoopTime{next_loop, hold_steps(static_cast<double>(sp.loop_delay), base_hz)};
        c.channel_flags = static_cast<std::uint8_t>(c.channel_flags | kChanHoldingLoop);
        a.started = base.started;
        a.loop_done = true;
        a.loop = static_cast<std::int32_t>(next_loop > 0x7fffffff ? 0x7fffffff : next_loop);
        a.write_end = true;
        a.end_loop = next_loop;
        return a;
    }
    return base;
}

std::int64_t end_loops(const TweenClock& c, core::LoopTime phase) noexcept {
    if (c.loops > 0) return c.loops;
    return (phase.loops < 0 ? 0 : phase.loops) + 1;
}

schema::Vec3 vec_end(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, std::int64_t loops) noexcept {
    const bool snap = (c.flags & kFlagSnap) != 0;
    schema::Vec3 v = to;
    if (c.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (loops & 1) == 0) v = from;
    else if (c.loop == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1) {
        const auto n = static_cast<float>(loops - 1);
        v = {to.x + (to.x - from.x) * n, to.y + (to.y - from.y) * n, to.z + (to.z - from.z) * n};
    }
    return {snap_value(v.x, snap), snap_value(v.y, snap), snap_value(v.z, snap)};
}

schema::Quat quat_mul(schema::Quat a, schema::Quat b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

schema::Quat quat_conj(schema::Quat q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }

schema::Quat quat_normalize(schema::Quat q) noexcept {
    const double n = std::sqrt(D(q.x) * D(q.x) + D(q.y) * D(q.y) + D(q.z) * D(q.z) + D(q.w) * D(q.w));
    if (!(n > 0)) return {0, 0, 0, 1};
    return {static_cast<float>(D(q.x) / n), static_cast<float>(D(q.y) / n), static_cast<float>(D(q.z) / n), static_cast<float>(D(q.w) / n)};
}

schema::Quat quat_axis_angle(schema::Vec3 axis, double radians) noexcept {
    double s = 0, c = 1;
    dm::sincos(radians / 2.0, s, c);
    const auto sf = static_cast<float>(s);
    return {axis.x * sf, axis.y * sf, axis.z * sf, static_cast<float>(c)};
}

schema::Quat euler_quat(double x, double y, double z) noexcept {
    double sp = 0, cp = 1, sy = 0, cy = 1, sr = 0, cr = 1;
    dm::sincos(x * kPi / 360.0, sp, cp);
    dm::sincos(y * kPi / 360.0, sy, cy);
    dm::sincos(z * kPi / 360.0, sr, cr);
    return {static_cast<float>(sp * cy * cr + cp * sy * sr), static_cast<float>(cp * sy * cr - sp * cy * sr),
            static_cast<float>(cp * cy * sr - sp * sy * cr), static_cast<float>(cp * cy * cr + sp * sy * sr)};
}

schema::Vec3 quat_euler(schema::Quat q) noexcept {
    const double x = D(q.x), y = D(q.y), z = D(q.z), w = D(q.w);
    const double m12 = 2.0 * (y * z - w * x);
    const double s = -m12 > 1 ? 1.0 : -m12 < -1 ? -1.0 : -m12;
    const double ex = dm::asin(s);
    double ey = 0, ez = 0;
    if (s < 0.9999999 && s > -0.9999999) {
        ey = dm::atan2(2.0 * (x * z + w * y), 1.0 - 2.0 * (x * x + y * y));
        ez = dm::atan2(2.0 * (x * y + w * z), 1.0 - 2.0 * (x * x + z * z));
    } else {
        ey = dm::atan2(-2.0 * (x * z - w * y), 1.0 - 2.0 * (y * y + z * z));
    }
    const double k = 180.0 / kPi;
    return {static_cast<float>(ex * k), static_cast<float>(ey * k), static_cast<float>(ez * k)};
}

void shortest_turn(schema::Quat from, schema::Quat to, schema::Vec3& axis, float& angle) noexcept {
    const double d = D(from.x) * D(to.x) + D(from.y) * D(to.y) + D(from.z) * D(to.z) + D(from.w) * D(to.w);
    const schema::Quat t = d < 0 ? schema::Quat{-to.x, -to.y, -to.z, -to.w} : to;
    const schema::Quat delta = quat_mul(schema::Quat{-from.x, -from.y, -from.z, from.w}, t);
    const double w = delta.w > 1 ? 1.0 : delta.w < -1 ? -1.0 : D(delta.w);
    const double s = std::sqrt(1.0 - w * w);
    if (s < 1e-9) { axis = {0, 1, 0}; angle = 0; return; }
    axis = {static_cast<float>(D(delta.x) / s), static_cast<float>(D(delta.y) / s), static_cast<float>(D(delta.z) / s)};
    angle = static_cast<float>(2.0 * dm::acos(w));
}

schema::Vec3 euler_at(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, Sample p) noexcept {
    const bool incremental = c.loop == static_cast<std::uint8_t>(Loop::Incremental);
    const double e = static_cast<double>(p.eased) + (incremental ? static_cast<double>(p.loop) : 0.0);
    return {static_cast<float>(D(from.x) + (D(to.x) - D(from.x)) * e),
            static_cast<float>(D(from.y) + (D(to.y) - D(from.y)) * e),
            static_cast<float>(D(from.z) + (D(to.z) - D(from.z)) * e)};
}

schema::Vec3 euler_end(const TweenClock& c, schema::Vec3 from, schema::Vec3 to, std::int64_t loops) noexcept {
    const bool yoyo_home = c.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (loops & 1) == 0;
    const bool incremental = c.loop == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1;
    if (yoyo_home) return from;
    if (!incremental) return to;
    const auto n = static_cast<double>(loops);
    return {static_cast<float>(D(from.x) + (D(to.x) - D(from.x)) * n),
            static_cast<float>(D(from.y) + (D(to.y) - D(from.y)) * n),
            static_cast<float>(D(from.z) + (D(to.z) - D(from.z)) * n)};
}

schema::Quat rotation_at(const TweenRotation& r, Sample p) noexcept {
    const bool incremental = r.clock.loop == static_cast<std::uint8_t>(Loop::Incremental);
    if ((r.clock.flags & kFlagEuler) != 0) {
        const double e = static_cast<double>(p.eased) + (incremental ? static_cast<double>(p.loop) : 0.0);
        return euler_quat(D(r.from.x) + (D(r.to.x) - D(r.from.x)) * e, D(r.from.y) + (D(r.to.y) - D(r.from.y)) * e, D(r.from.z) + (D(r.to.z) - D(r.from.z)) * e);
    }
    const double total = static_cast<double>(r.angle) * (static_cast<double>(p.eased) + (incremental ? static_cast<double>(p.loop) : 0.0));
    double s = 0, c = 1;
    dm::sincos(total / 2.0, s, c);
    const auto sf = static_cast<float>(s);
    return quat_mul(r.from, schema::Quat{r.axis.x * sf, r.axis.y * sf, r.axis.z * sf, static_cast<float>(c)});
}

schema::Quat rotation_end(const TweenRotation& r, std::int64_t loops) noexcept {
    const bool yoyo_home = r.clock.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (loops & 1) == 0;
    const bool incremental = r.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1;
    if ((r.clock.flags & kFlagEuler) != 0) {
        if (yoyo_home) return euler_quat(D(r.from.x), D(r.from.y), D(r.from.z));
        if (!incremental) return euler_quat(D(r.to.x), D(r.to.y), D(r.to.z));
        const auto n = static_cast<double>(loops);
        return euler_quat(D(r.from.x) + (D(r.to.x) - D(r.from.x)) * n, D(r.from.y) + (D(r.to.y) - D(r.from.y)) * n, D(r.from.z) + (D(r.to.z) - D(r.from.z)) * n);
    }
    if (yoyo_home) return r.from;
    if (!incremental) return r.to;
    Sample p;
    p.eased = 0;
    p.loop = loops;
    return rotation_at(r, p);
}

ParentWorld parent_world_of(const ecs::World& w, ecs::Entity e) noexcept {
    ParentWorld pw;
    ecs::Entity stack[64];
    std::size_t count = 0;
    std::vector<ecs::Entity> overflow;
    for (ecs::Entity cur = ecs::parent_of(w, e); cur.valid() && count < 100000; cur = ecs::parent_of(w, cur), ++count) {
        if (count < 64) stack[count] = cur;
        else {
            if (overflow.empty()) overflow.assign(stack, stack + 64);
            overflow.push_back(cur);
        }
    }
    auto at = [&](std::size_t i) -> ecs::Entity { return overflow.empty() ? stack[i] : overflow[i]; };
    for (std::size_t i = count; i-- > 0;) {
        const scene::Transform* t = w.get_read<scene::Transform>(at(i));
        if (t == nullptr) continue;
        pw.has_parent = true;
        double lm[16];
        trs_d(*t, lm);
        mul_mat4_d(pw.m, lm, pw.m);
        pw.rotation = quat_normalize(quat_mul(pw.rotation, t->rotation));
        pw.scale = {pw.scale.x * t->scale.x, pw.scale.y * t->scale.y, pw.scale.z * t->scale.z};
    }
    return pw;
}

schema::Vec3 world_point(const ParentWorld& p, schema::Vec3 local) noexcept {
    if (!p.has_parent) return local;
    const double x = D(local.x), y = D(local.y), z = D(local.z);
    return {static_cast<float>(p.m[0] * x + p.m[4] * y + p.m[8] * z + p.m[12]),
            static_cast<float>(p.m[1] * x + p.m[5] * y + p.m[9] * z + p.m[13]),
            static_cast<float>(p.m[2] * x + p.m[6] * y + p.m[10] * z + p.m[14])};
}

schema::Vec3 local_point(const ParentWorld& p, schema::Vec3 world) noexcept {
    if (!p.has_parent) return world;
    const double a00 = p.m[0], a01 = p.m[4], a02 = p.m[8];
    const double a10 = p.m[1], a11 = p.m[5], a12 = p.m[9];
    const double a20 = p.m[2], a21 = p.m[6], a22 = p.m[10];
    const double c00 = a11 * a22 - a12 * a21, c01 = a02 * a21 - a01 * a22, c02 = a01 * a12 - a02 * a11;
    const double c10 = a12 * a20 - a10 * a22, c11 = a00 * a22 - a02 * a20, c12 = a02 * a10 - a00 * a12;
    const double c20 = a10 * a21 - a11 * a20, c21 = a01 * a20 - a00 * a21, c22 = a00 * a11 - a01 * a10;
    const double det = a00 * c00 + a01 * c10 + a02 * c20;
    if (std::fabs(det) < 1e-18) return world;
    const double dx = D(world.x) - p.m[12], dy = D(world.y) - p.m[13], dz = D(world.z) - p.m[14];
    const double inv = 1.0 / det;
    return {static_cast<float>((c00 * dx + c01 * dy + c02 * dz) * inv),
            static_cast<float>((c10 * dx + c11 * dy + c12 * dz) * inv),
            static_cast<float>((c20 * dx + c21 * dy + c22 * dz) * inv)};
}

schema::Quat world_rotation(const ParentWorld& p, schema::Quat local) noexcept {
    return p.has_parent ? quat_normalize(quat_mul(p.rotation, local)) : local;
}

schema::Quat local_rotation(const ParentWorld& p, schema::Quat world) noexcept {
    return p.has_parent ? quat_normalize(quat_mul(quat_conj(p.rotation), world)) : world;
}

schema::Vec3 world_scale(const ParentWorld& p, schema::Vec3 local) noexcept {
    return p.has_parent ? schema::Vec3{local.x * p.scale.x, local.y * p.scale.y, local.z * p.scale.z} : local;
}

schema::Vec3 local_scale(const ParentWorld& p, schema::Vec3 world) noexcept {
    return p.has_parent ? schema::Vec3{safe_div(world.x, p.scale.x), safe_div(world.y, p.scale.y), safe_div(world.z, p.scale.z)} : world;
}

namespace {
double wrap_deg_diff(double a, double b) noexcept {
    double d = std::fmod(a - b, 360.0);
    if (d > 180.0) d -= 360.0;
    else if (d < -180.0) d += 360.0;
    return std::fabs(d);
}
core::LoopTime sub_phase(core::LoopTime a, core::LoopTime b) noexcept {
    const std::uint64_t frac = a.fraction - b.fraction;
    const std::int64_t borrow = a.fraction < b.fraction ? 1 : 0;
    return core::LoopTime{a.loops - b.loops - borrow, frac};
}
schema::Vec3 prev_euler_ref(const TweenClock& c, schema::Vec3 from, schema::Vec3 to) noexcept {
    if ((c.flags & kFlagInstant) != 0) return from;
    const core::LoopTime prev = sub_phase(c.phase, c.per_step);
    if (prev.loops < 0) return from;
    if ((c.flags & kFlagReverse) == 0 && c.loops > 0 && prev.loops >= c.loops) return euler_end(c, from, to, c.loops);
    return euler_at(c, from, to, point_at(c, prev));
}
}  // namespace

// For Z, X, Y Euler order, (x, y, z) and (180 - x, y + 180, z + 180) are one rotation: keep the branch matching this track's prior masked angles.
schema::Vec3 merge_masked_euler(schema::Quat current_rot, schema::Vec3 ref_deg, schema::Vec3 deg, std::uint8_t mask) noexcept {
    const schema::Vec3 cur = quat_euler(current_rot);
    const schema::Vec3 alt{180.0f - cur.x, cur.y + 180.0f, cur.z + 180.0f};
    double d_cur = 0.0, d_alt = 0.0;
    if ((mask & kAxisX) != 0) { d_cur += wrap_deg_diff(D(cur.x), D(ref_deg.x)); d_alt += wrap_deg_diff(D(alt.x), D(ref_deg.x)); }
    if ((mask & kAxisY) != 0) { d_cur += wrap_deg_diff(D(cur.y), D(ref_deg.y)); d_alt += wrap_deg_diff(D(alt.y), D(ref_deg.y)); }
    if ((mask & kAxisZ) != 0) { d_cur += wrap_deg_diff(D(cur.z), D(ref_deg.z)); d_alt += wrap_deg_diff(D(alt.z), D(ref_deg.z)); }
    schema::Vec3 out = d_alt < d_cur ? alt : cur;
    write_vec_masked(out, deg, mask);
    return out;
}

void write_rot_local(scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, Sample p) noexcept {
    if ((c.flags & kFlagEuler) != 0 && c.axis_mask != kAxisXYZ) {
        const schema::Vec3 f{from.x, from.y, from.z}, t{to.x, to.y, to.z};
        const schema::Vec3 deg = euler_at(c, f, t, p);
        const schema::Vec3 cur = merge_masked_euler(tr.rotation, prev_euler_ref(c, f, t), deg, c.axis_mask);
        tr.rotation = euler_quat(D(cur.x), D(cur.y), D(cur.z));
        return;
    }
    TweenRotation r{c, from, to, axis, angle};
    tr.rotation = rotation_at(r, p);
}

void write_rot_local_end(scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, std::int64_t loops) noexcept {
    if ((c.flags & kFlagEuler) != 0 && c.axis_mask != kAxisXYZ) {
        const schema::Vec3 f{from.x, from.y, from.z}, t{to.x, to.y, to.z};
        const schema::Vec3 deg = euler_end(c, f, t, loops);
        const schema::Vec3 cur = merge_masked_euler(tr.rotation, prev_euler_ref(c, f, t), deg, c.axis_mask);
        tr.rotation = euler_quat(D(cur.x), D(cur.y), D(cur.z));
        return;
    }
    TweenRotation r{c, from, to, axis, angle};
    tr.rotation = rotation_end(r, loops);
}

void write_pos_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Vec3 v) noexcept {
    if (!pw.has_parent) { write_vec_masked(tr.position, v, c.axis_mask); return; }
    if (c.axis_mask == kAxisXYZ) { tr.position = local_point(pw, v); return; }
    schema::Vec3 cur = world_point(pw, tr.position);
    write_vec_masked(cur, v, c.axis_mask);
    tr.position = local_point(pw, cur);
}

void write_scale_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Vec3 v) noexcept {
    if (!pw.has_parent) { write_vec_masked(tr.scale, v, c.axis_mask); return; }
    if (c.axis_mask == kAxisXYZ) { tr.scale = local_scale(pw, v); return; }
    schema::Vec3 cur = world_scale(pw, tr.scale);
    write_vec_masked(cur, v, c.axis_mask);
    tr.scale = local_scale(pw, cur);
}

void write_rot_world(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, Sample p) noexcept {
    if (!pw.has_parent) { write_rot_local(tr, c, from, to, axis, angle, p); return; }
    if ((c.flags & kFlagEuler) != 0 && c.axis_mask != kAxisXYZ) {
        const schema::Vec3 f{from.x, from.y, from.z}, t{to.x, to.y, to.z};
        const schema::Vec3 deg = euler_at(c, f, t, p);
        const schema::Vec3 cur = merge_masked_euler(world_rotation(pw, tr.rotation), prev_euler_ref(c, f, t), deg, c.axis_mask);
        tr.rotation = local_rotation(pw, euler_quat(D(cur.x), D(cur.y), D(cur.z)));
        return;
    }
    TweenRotation r{c, from, to, axis, angle};
    tr.rotation = local_rotation(pw, rotation_at(r, p));
}

void write_rot_world_end(const ParentWorld& pw, scene::Transform& tr, const TweenClock& c, schema::Quat from, schema::Quat to, schema::Vec3 axis, float angle, std::int64_t loops) noexcept {
    if (!pw.has_parent) { write_rot_local_end(tr, c, from, to, axis, angle, loops); return; }
    if ((c.flags & kFlagEuler) != 0 && c.axis_mask != kAxisXYZ) {
        const schema::Vec3 f{from.x, from.y, from.z}, t{to.x, to.y, to.z};
        const schema::Vec3 deg = euler_end(c, f, t, loops);
        const schema::Vec3 cur = merge_masked_euler(world_rotation(pw, tr.rotation), prev_euler_ref(c, f, t), deg, c.axis_mask);
        tr.rotation = local_rotation(pw, euler_quat(D(cur.x), D(cur.y), D(cur.z)));
        return;
    }
    TweenRotation r{c, from, to, axis, angle};
    tr.rotation = local_rotation(pw, rotation_end(r, loops));
}

void field_read(const void* component, std::uint32_t offset, schema::Kind kind, std::uint8_t components, double out[4]) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(component) + offset;
    out[0] = out[1] = out[2] = out[3] = 0;
    switch (kind) {
        case schema::Kind::F32: case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color:
            for (std::uint8_t i = 0; i < components; ++i) out[i] = static_cast<double>(load<float>(p + 4u * i));
            break;
        case schema::Kind::F64: out[0] = load<double>(p); break;
        case schema::Kind::I8: out[0] = load<std::int8_t>(p); break;
        case schema::Kind::I16: out[0] = load<std::int16_t>(p); break;
        case schema::Kind::I32: out[0] = load<std::int32_t>(p); break;
        case schema::Kind::U8: out[0] = load<std::uint8_t>(p); break;
        case schema::Kind::U16: out[0] = load<std::uint16_t>(p); break;
        case schema::Kind::U32: out[0] = load<std::uint32_t>(p); break;
        case schema::Kind::Bool: out[0] = load<bool>(p) ? 1.0 : 0.0; break;
        default: break;
    }
}

void field_write_at(void* component, const TweenFieldTrack& t, Sample p) noexcept {
    if (field_write_floats(component, t, p)) return;
    auto* base = static_cast<std::uint8_t*>(component) + t.offset;
    const auto kind = static_cast<schema::Kind>(t.kind);
    const bool snap = (t.clock.flags & kFlagSnap) != 0;
    const bool incremental = t.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) && p.loop != 0;
    switch (kind) {
        case schema::Kind::Quat: store(base, slerp_quat(from_doubles(t.from), from_doubles(t.to), p.eased)); return;
        case schema::Kind::Bool: store(base, p.eased >= 0.5f ? t.to[0] >= 0.5 : t.from[0] >= 0.5); return;
        default: {
            const double d = t.to[0] - t.from[0];
            double v = t.from[0] + d * static_cast<double>(p.eased);
            if (incremental) v = v + d * static_cast<double>(p.loop);
            write_number(base, kind, v, snap);
            return;
        }
    }
}

void field_write_end(void* component, const TweenFieldTrack& t, std::int64_t loops) noexcept {
    auto* base = static_cast<std::uint8_t*>(component) + t.offset;
    const auto kind = static_cast<schema::Kind>(t.kind);
    const bool snap = (t.clock.flags & kFlagSnap) != 0;
    const bool home = t.clock.loop == static_cast<std::uint8_t>(Loop::Yoyo) && (loops & 1) == 0;
    const bool incremental = t.clock.loop == static_cast<std::uint8_t>(Loop::Incremental) && loops > 1;
    const double* end = home ? t.from : t.to;
    switch (kind) {
        case schema::Kind::Quat: store(base, from_doubles(end)); return;
        case schema::Kind::Bool: store(base, end[0] >= 0.5); return;
        case schema::Kind::F32: case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Color:
            for (std::uint8_t i = 0; i < t.components; ++i) {
                float v = static_cast<float>(end[i]);
                if (incremental) v = v + (static_cast<float>(t.to[i]) - static_cast<float>(t.from[i])) * static_cast<float>(loops - 1);
                store(base + 4u * i, snap_value(v, snap));
            }
            return;
        default: {
            double v = end[0];
            if (incremental) v = v + (t.to[0] - t.from[0]) * static_cast<double>(loops - 1);
            write_number(base, kind, v, snap);
            return;
        }
    }
}

}  // namespace jage::tween::detail
