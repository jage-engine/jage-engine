// The analysis of a ride recording: vibration bands of the motion samples and the offset of their clock against the frames' (manual 40, "Ride recordings").
#include "jage/core/saturate.hpp"
#include "jage/ar/inspect.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>

#include "jage/core/detmath.hpp"

namespace jage::ar {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kSegment = 512;

using Complex = std::complex<double>;

void fft(std::vector<Complex>& a) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; (j & bit) != 0; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double angle = -2 * kPi / static_cast<double>(len);
        for (std::size_t i = 0; i < n; i += len)
            for (std::size_t k = 0; k < len / 2; ++k) {
                const double t = angle * static_cast<double>(k);
                const Complex w(core::detmath::cos(t), core::detmath::sin(t));
                const Complex u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
    }
}

struct Series {
    std::vector<std::int64_t> t;
    std::vector<Vec3> v;
};

Series of_kind(std::span<const ImuSample> samples, ImuKind kind) {
    Series s;
    for (const ImuSample& x : samples)
        if (x.kind == kind) {
            s.t.push_back(x.timestamp_ns);
            s.v.push_back(x.value);
        }
    return s;
}

double component(const Vec3& v, int axis) { return axis == 0 ? static_cast<double>(v.x) : axis == 1 ? static_cast<double>(v.y) : static_cast<double>(v.z); }

}  // namespace

ImuTrack imu_track(std::span<const ImuSample> samples, ImuKind kind, std::span<const double> edges) {
    ImuTrack out;
    const Series s = of_kind(samples, kind);
    out.samples = s.t.size();
    for (std::size_t i = 0; i + 1 < edges.size(); ++i) out.bands.push_back({edges[i], edges[i + 1], 0, false});
    if (s.t.size() < 2 || s.t.back() <= s.t.front()) return out;
    for (std::size_t i = 1; i < s.t.size(); ++i)
        if (s.t[i] < s.t[i - 1]) return out;
    // ordered timestamps subtract in unsigned arithmetic without overflow
    const auto since = [](std::int64_t a, std::int64_t b) { return static_cast<std::uint64_t>(b) - static_cast<std::uint64_t>(a); };
    const std::uint64_t whole = since(s.t.front(), s.t.back());
    out.hz = static_cast<double>(s.t.size() - 1) * 1e9 / static_cast<double>(whole);
    std::vector<std::uint64_t> gaps;
    for (std::size_t i = 1; i < s.t.size(); ++i) gaps.push_back(since(s.t[i - 1], s.t[i]));
    std::nth_element(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2), gaps.end());
    const std::uint64_t step = std::max<std::uint64_t>(gaps[gaps.size() / 2], 1);
    const double fs = 1e9 / static_cast<double>(step);
    // the uniform grid's points between samples at most four intervals apart, in runs
    const std::uint64_t top = whole / step;
    struct Run {
        std::uint64_t first = 0;
        std::vector<double> v[3];
        std::uint64_t end() const { return first + v[0].size(); }
    };
    std::vector<Run> runs;
    bool open = false;
    for (std::size_t i = 0; i + 1 < s.t.size(); ++i) {
        const std::uint64_t span = since(s.t[i], s.t[i + 1]), at = since(s.t.front(), s.t[i]);
        const std::uint64_t lo = i == 0 ? 0 : at / step + 1, hi = since(s.t.front(), s.t[i + 1]) / step;
        if (lo > hi) continue;
        if (span == 0 || (step <= UINT64_MAX / 4 && span > 4 * step)) {
            open = false;
            continue;
        }
        if (!open || runs.back().end() != lo) runs.push_back({lo, {}});
        open = true;
        Run& r = runs.back();
        for (std::uint64_t j = lo; j <= hi; ++j) {
            const double f = static_cast<double>(j * step - at) / static_cast<double>(span);
            for (int a = 0; a < 3; ++a) r.v[a].push_back(component(s.v[i], a) * (1 - f) + component(s.v[i + 1], a) * f);
        }
    }
    std::size_t n = kSegment;
    while (n - 1 > top && n > 16) n >>= 1;
    if (n - 1 > top) return out;
    std::vector<double> window(n), power(n / 2 + 1, 0);
    double wsum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        window[i] = 0.5 - 0.5 * core::detmath::cos(2 * kPi * static_cast<double>(i) / static_cast<double>(n));
        wsum += window[i] * window[i];
    }
    std::size_t segments = 0;
    std::vector<Complex> buf(n);
    // the segments on the grid's lattice of half segments that lie inside one valid run
    const std::uint64_t half = n / 2;
    for (const Run& r : runs)
        for (std::uint64_t start = (r.first + half - 1) / half * half; start + n <= r.end(); start += half) {
            ++segments;
            const std::size_t from = static_cast<std::size_t>(start - r.first);
            for (int a = 0; a < 3; ++a) {
                double mean = 0;
                for (std::size_t i = 0; i < n; ++i) mean += r.v[a][from + i];
                mean /= static_cast<double>(n);
                for (std::size_t i = 0; i < n; ++i) buf[i] = Complex((r.v[a][from + i] - mean) * window[i], 0);
                fft(buf);
                for (std::size_t k = 0; k <= n / 2; ++k) power[k] += (k == 0 || k == n / 2 ? 1.0 : 2.0) * std::norm(buf[k]) / (static_cast<double>(n) * wsum);
            }
        }
    if (segments == 0) return out;
    for (ImuBand& b : out.bands) {
        b.covered = b.low_hz < fs / 2;
        double sum = 0;
        for (std::size_t k = 1; k <= n / 2; ++k) {
            const double f = static_cast<double>(k) * fs / static_cast<double>(n);
            const bool last = b.high_hz == edges.back();
            if (f >= b.low_hz && (f < b.high_hz || (last && f <= b.high_hz))) sum += power[k];
        }
        b.rms = std::sqrt(sum / static_cast<double>(segments));
    }
    return out;
}

TimeOffset imu_time_offset(std::span<const PoseSample> poses, std::span<const ImuSample> imu, double search_ms) {
    TimeOffset out;
    struct Interval {
        std::int64_t a = 0, b = 0;
        double rate = 0;
    };
    std::vector<Interval> intervals;
    for (std::size_t k = 0; k + 1 < poses.size(); ++k) {
        const PoseSample& p = poses[k];
        const PoseSample& q = poses[k + 1];
        const std::int64_t dt = q.timestamp_ns - p.timestamp_ns;
        if (!p.tracking || !q.tracking || dt <= 0 || dt > 200000000) continue;
        const double a[4] = {static_cast<double>(p.rotation.x), static_cast<double>(p.rotation.y), static_cast<double>(p.rotation.z), static_cast<double>(p.rotation.w)};
        const double b[4] = {static_cast<double>(q.rotation.x), static_cast<double>(q.rotation.y), static_cast<double>(q.rotation.z), static_cast<double>(q.rotation.w)};
        const double d = std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
        const double pn = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2] + a[3] * a[3]);
        const double qn = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2] + b[3] * b[3]);
        if (pn <= 0 || qn <= 0) continue;
        const double angle = 2 * core::detmath::acos(std::min(1.0, d / (pn * qn)));
        intervals.push_back({p.timestamp_ns, q.timestamp_ns, angle * 1e9 / static_cast<double>(dt)});
    }
    out.intervals = static_cast<std::uint32_t>(intervals.size());
    double sum = 0, sq = 0;
    for (const Interval& i : intervals) {
        sum += i.rate;
        sq += i.rate * i.rate;
    }
    if (!intervals.empty()) out.pose_rate_rms = std::sqrt(sq / static_cast<double>(intervals.size()));
    const Series g = of_kind(imu, ImuKind::Gyroscope);
    if (intervals.size() < 30) { out.reason = "fewer than 30 intervals between tracked frames"; return out; }
    if (g.t.size() < 30) { out.reason = "fewer than 30 gyroscope samples"; return out; }
    const double mean = sum / static_cast<double>(intervals.size());
    if (std::sqrt(std::max(0.0, sq / static_cast<double>(intervals.size()) - mean * mean)) < 0.02) { out.reason = "too little change of rotation (under 0.02 rad/s)"; return out; }
    // the gyroscope's integral per axis at each sample (trapezoids), read between samples linearly
    std::vector<double> c[3];
    for (auto& v : c) v.assign(g.t.size(), 0);
    for (std::size_t i = 1; i < g.t.size(); ++i) {
        const double dt = static_cast<double>(g.t[i] - g.t[i - 1]) / 1e9;
        for (int a = 0; a < 3; ++a) c[a][i] = c[a][i - 1] + 0.5 * dt * (component(g.v[i - 1], a) + component(g.v[i], a));
    }
    const auto correlate = [&](double lag_ms, std::uint32_t& used) {
        const std::int64_t lag = jage::core::saturate_cast<std::int64_t>(std::round(lag_ms * 1e6));
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
        std::size_t at = 0, n = 0;
        const auto integral = [&](std::int64_t t, double (&v)[3]) {
            while (at + 1 < g.t.size() && g.t[at + 1] < t) ++at;
            const std::size_t j = std::min(at + 1, g.t.size() - 1);
            const double span = static_cast<double>(g.t[j] - g.t[at]);
            const double f = span > 0 ? static_cast<double>(t - g.t[at]) / span : 0;
            for (int a = 0; a < 3; ++a) v[a] = c[a][at] * (1 - f) + c[a][j] * f;
        };
        for (const Interval& i : intervals) {
            const std::int64_t a = i.a + lag, b = i.b + lag;
            if (a < g.t.front() || b > g.t.back()) continue;
            double va[3], vb[3];
            integral(a, va);
            integral(b, vb);
            const double dx = vb[0] - va[0], dy = vb[1] - va[1], dz = vb[2] - va[2];
            const double y = std::sqrt(dx * dx + dy * dy + dz * dz) * 1e9 / static_cast<double>(b - a);
            sx += i.rate;
            sy += y;
            sxx += i.rate * i.rate;
            syy += y * y;
            sxy += i.rate * y;
            ++n;
        }
        used = static_cast<std::uint32_t>(n);
        if (n < 30) return -2.0;
        const double nn = static_cast<double>(n);
        const double vx = sxx - sx * sx / nn, vy = syy - sy * sy / nn;
        return vx > 0 && vy > 0 ? (sxy - sx * sy / nn) / std::sqrt(vx * vy) : -2.0;
    };
    double best = -2, best_lag = 0;
    std::uint32_t used = 0, most = 0;
    const int steps = jage::core::saturate_cast<int>(std::ceil(search_ms));
    const auto search = [&](double centre) {
        for (int k = -steps; k <= steps; ++k) {
            const double r = correlate(centre + static_cast<double>(k), used);
            most = std::max(most, used);
            if (r > best) { best = r; best_lag = centre + static_cast<double>(k); }
        }
    };
    search(0);
    // clocks of different bases (one counting deep sleep) start apart: also around the first sample against the first frame
    const double apart = std::round((static_cast<double>(g.t.front()) - static_cast<double>(poses.front().timestamp_ns)) / 1e6);
    if (std::fabs(apart) > static_cast<double>(steps)) search(apart);
    if (most < 30) { out.reason = "the motion samples overlap fewer than 30 intervals at every offset searched"; return out; }
    const double coarse = best_lag;
    for (int k = -50; k <= 50; ++k) {
        const double lag = coarse + 0.02 * static_cast<double>(k);
        const double r = correlate(lag, used);
        if (r > best) { best = r; best_lag = lag; }
    }
    out.correlation = best > -2 ? best : 0;
    out.offset_ms = best_lag;
    if (best < 0.5) { out.reason = "no clear peak (correlation under 0.5)"; return out; }
    out.found = true;
    return out;
}

}  // namespace jage::ar
