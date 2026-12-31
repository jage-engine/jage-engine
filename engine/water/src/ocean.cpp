// The sea state, the spectrum (TMA, Hasselmann spreading, counter-hash Gaussians) and the deterministic CPU sampler (manual 37), after
// 2Retr0/GodotOceanWaves (MIT) by way of JAGE: band-limited cascades, draws indexed by the reference lattice so every table size agrees.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water {

namespace dm = core::detmath;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kG = 9.81;

struct PresetRow { float wind_speed, fetch_km, depth, swell, spread, detail, choppiness; };
constexpr PresetRow kPresets[6] = {
    {4, 60, 60, 0.4f, 0.35f, 0.8f, 0.6f},       // Calm
    {6.5f, 120, 18, 0.3f, 0.45f, 1, 0.85f},     // Tropical
    {7, 900, 300, 1.8f, 0.1f, 0.35f, 0.7f},     // Moonlit
    {11, 800, 200, 1.4f, 0.15f, 1, 1},          // Swell
    {24, 550, 100, 0.7f, 0.3f, 1, 1.4f},        // Storm
    {33, 420, 90, 0.5f, 0.4f, 1, 1.7f},         // Hurricane
};
// the weather's wind speed to the wind half of the sea state: the graded Calm, Swell, Storm and Hurricane seas as anchors
constexpr PresetRow kWeatherAnchors[4] = {kPresets[0], kPresets[3], kPresets[4], kPresets[5]};

// floor(u) as a lattice index, saturated beyond the int64 range: one answer for every double on every machine
[[nodiscard]] inline std::uint64_t lattice_index(double floored) noexcept {
    return static_cast<std::uint64_t>(core::saturate_cast<std::int64_t>(floored));
}
// the signed mode number as a factor modulo 2^64
[[nodiscard]] inline std::uint64_t mode_factor(std::int32_t m) noexcept { return static_cast<std::uint64_t>(static_cast<std::int64_t>(m)); }

double det_tanh(double x) {
    const double a = std::fabs(x);
    if (a > 20) return x < 0 ? -1.0 : 1.0;
    const double e = dm::exp(2.0 * a);
    const double t = (e - 1.0) / (e + 1.0);
    return x < 0 ? -t : t;
}

std::uint32_t squirrel3(std::uint32_t position, std::uint32_t seed) {
    std::uint32_t m = position * 0xB5297A4Du;
    m += seed;
    m ^= m >> 8;
    m += 0x68E31DA4u;
    m ^= m << 8;
    m *= 0x1B56C4E9u;
    m ^= m >> 8;
    return m;
}
// (seed, index, channel) to (0, 1]: safe for log
double draw(std::uint32_t seed, std::uint32_t index, std::uint32_t channel) {
    const std::uint32_t position = index ^ ((channel + 1u) * 0x9E3779B9u);
    return (static_cast<double>(squirrel3(position, seed)) + 1.0) / 4294967296.0;
}

double dispersion_derivative(double k, double depth) {
    const double a = k * depth;
    const double b = det_tanh(a);
    const double w = std::sqrt(kG * k * b);
    return w == 0 ? 0.0 : 0.5 * kG * (b + a * (1.0 - b * b)) / w;
}
double tma(double w, double wp, double alpha, double depth) {
    if (w <= 0) return 0;
    const double sigma = w <= wp ? 0.07 : 0.09;
    const double dw = w - wp;
    const double r = dm::exp(-(dw * dw) / (2.0 * sigma * sigma * wp * wp));
    const double w5 = w * w * w * w * w;
    const double wpw = wp / w;
    const double wpw4 = wpw * wpw * wpw * wpw;
    const double jonswap = alpha * kG * kG / w5 * dm::exp(-1.25 * wpw4) * dm::pow(3.3, r);
    const double wh = std::min(w * std::sqrt(depth / kG), 2.0);
    const double attenuation = wh <= 1 ? 0.5 * wh * wh : 1.0 - 0.5 * (2.0 - wh) * (2.0 - wh);
    return jonswap * attenuation;
}
// The JONSWAP shape's energy set to the fetch-limited growth law (gHs/U2 = 0.0016 sqrt(gF/U2), at most 0.243 fully developed):
// the factor on alpha, from the deep-water spectrum's zeroth moment integrated in fixed steps.
double energy_scale(double wind, double fetch, double wp, double alpha) {
    const double u2g = wind * wind / kG;
    const double hs = std::min(0.0016 * std::sqrt(fetch / u2g), 0.243) * u2g;
    constexpr int kN = 4096;
    const double lo = 0.2 * wp, hi = 12.0 * wp, dw = (hi - lo) / kN;
    double m0 = 0;
    for (int i = 0; i < kN; ++i) m0 += tma(lo + (static_cast<double>(i) + 0.5) * dw, wp, alpha, 1e6) * dw;
    return m0 > 0 ? (hs * hs / 16.0) / m0 : 1.0;
}
double longuet_higgins(double s, double theta) {
    double norm = 0;
    if (s < 0.4) norm = 0.5 / kPi + s * (0.220636 + s * (-0.109 + s * 0.09));
    else { const double a = std::sqrt(s); norm = 1.0 / std::sqrt(kPi) * (a * 0.5 + 1.0 / a * 0.0625); }
    return norm * dm::pow(std::fabs(dm::cos(theta * 0.5)), 2.0 * s);
}
double hasselmann(double w, double wp, double wind, double theta, double swell) {
    const double p = w / wp;
    const double s = w <= wp ? 6.97 * dm::pow(std::fabs(p), 4.06) : 9.77 * dm::pow(std::fabs(p), -2.33 - 1.45 * (wind * wp / kG - 1.17));
    const double s_xi = 16.0 * det_tanh(wp / w) * swell * swell;
    return longuet_higgins(s + s_xi, theta);
}
}  // namespace

double dispersion(double k, double depth) { return std::sqrt(kG * k * det_tanh(k * depth)); }

SeaState sea_state(const Ocean& o) {
    SeaState s;
    s.seed = o.seed;
    s.wind_direction = o.wind_direction;
    s.tiles[0] = o.tiles.x; s.tiles[1] = o.tiles.y; s.tiles[2] = o.tiles.z;
    s.sampler_modes = std::clamp<std::uint32_t>(o.sampler_modes, 1, 4096);
    if (o.preset == OceanPreset::Custom) {
        s.wind_speed = o.wind_speed; s.fetch_km = o.fetch_km; s.depth = o.depth; s.swell = o.swell; s.spread = o.spread; s.detail = o.detail; s.choppiness = o.choppiness;
    } else {
        const PresetRow& p = kPresets[std::min<std::size_t>(static_cast<std::size_t>(o.preset), 5)];
        s.wind_speed = p.wind_speed; s.fetch_km = p.fetch_km; s.depth = p.depth; s.swell = p.swell; s.spread = p.spread; s.detail = p.detail; s.choppiness = p.choppiness;
    }
    return s;
}

SeaState sea_state(const Ocean& o, const weather::ResolvedWeather& w) {
    SeaState s = sea_state(o);
    if (o.weather == WeatherLink::Manual || !w.present) return s;
    const float v = std::max(0.0f, w.wind_speed);
    PresetRow r = kWeatherAnchors[0];
    if (v >= kWeatherAnchors[3].wind_speed) r = kWeatherAnchors[3];
    else if (v > kWeatherAnchors[0].wind_speed) {
        for (int i = 1; i < 4; ++i) {
            if (v > kWeatherAnchors[i].wind_speed) continue;
            const PresetRow& a = kWeatherAnchors[i - 1];
            const PresetRow& b = kWeatherAnchors[i];
            const float t = (v - a.wind_speed) / (b.wind_speed - a.wind_speed);
            const auto l = [t](float x, float y) { return x + (y - x) * t; };
            r = PresetRow{v, l(a.fetch_km, b.fetch_km), 0, l(a.swell, b.swell), l(a.spread, b.spread), l(a.detail, b.detail), l(a.choppiness, b.choppiness)};
            break;
        }
    }
    s.wind_speed = v; s.wind_direction = w.wind_direction;
    s.fetch_km = r.fetch_km; s.swell = r.swell; s.spread = r.spread; s.detail = r.detail; s.choppiness = r.choppiness;
    return s;
}

float growth_law_wave_height(const SeaState& s) {
    // the arithmetic of build_spectrum's fetch and energy_scale's Hs
    const double wind = std::max(1e-4, static_cast<double>(s.wind_speed));
    const double fetch = std::min(std::max(1e-4, static_cast<double>(s.fetch_km)) * 1e3, 22000.0 * wind * wind / kG);
    const double u2g = wind * wind / kG;
    return static_cast<float>(std::min(0.0016 * std::sqrt(fetch / u2g), 0.243) * u2g);
}

float whitecap_share(float wind_speed) {
    const double u = std::max(0.0, static_cast<double>(wind_speed));
    return static_cast<float>(std::min(1.0, 3.84e-6 * dm::pow(u, 3.41)));
}

std::uint64_t fingerprint(const SeaState& s) {
    std::uint64_t h = core::xxh64(&s.seed, sizeof s.seed, 0x0CEA);
    const float f[11] = {s.wind_speed, s.wind_direction, s.fetch_km, s.depth, s.swell, s.spread, s.detail, s.choppiness, s.tiles[0], s.tiles[1], s.tiles[2]};
    h = core::xxh64(f, sizeof f, h);
    return core::xxh64(&s.sampler_modes, sizeof s.sampler_modes, h);
}

double peak_period(const SeaState& s) {
    const double wind = std::max(1e-4, static_cast<double>(s.wind_speed));
    const double fetch = std::min(std::max(1e-4, static_cast<double>(s.fetch_km)) * 1e3, 22000.0 * wind * wind / kG);
    return 2.0 * kPi / (22.0 * dm::pow(kG * kG / (wind * fetch), 1.0 / 3.0));
}

Spectrum build_spectrum(const SeaState& s, std::uint32_t cascade, std::uint32_t size, std::uint32_t band, std::uint32_t larger) {
    JAGE_PROFILE_ZONE("water.spectrum", "water");
    Spectrum out;
    out.size = size;
    cascade = std::min<std::uint32_t>(cascade, 2);
    const double tile = std::max(0.5, static_cast<double>(s.tiles[cascade]));
    out.tile = static_cast<float>(tile);
    // the band: the larger sibling's Nyquist up to this cascade's
    const double k_max = kPi * band / tile;
    const double k_min = cascade == 0 ? 0.0 : kPi * (larger != 0 ? larger : band) / std::max(0.5, static_cast<double>(s.tiles[cascade - 1]));
    out.k_min = static_cast<float>(k_min);
    out.k_max = static_cast<float>(k_max);
    const double wind = std::max(1e-4, static_cast<double>(s.wind_speed));
    const double fetch_given = std::max(1e-4, static_cast<double>(s.fetch_km)) * 1e3;
    // a sea grows with its fetch only up to full development (Pierson-Moskowitz, gF/U2 about 22000)
    const double fetch = std::min(fetch_given, 22000.0 * wind * wind / kG);
    const double wp = 22.0 * dm::pow(kG * kG / (wind * fetch), 1.0 / 3.0);
    const double alpha = 0.076 * dm::pow(wind * wind / (fetch * kG), 0.22) * energy_scale(wind, fetch, wp, 0.076 * dm::pow(wind * wind / (fetch * kG), 0.22));
    const double depth = std::max(0.1, static_cast<double>(s.depth));
    const double wind_dir = static_cast<double>(s.wind_direction) * kPi / 180.0;
    const std::uint32_t seed = squirrel3(cascade + 1u, s.seed);
    const double dk = 2.0 * kPi / tile;
    const std::uint32_t n = size;
    std::vector<double> amp(std::size_t{n} * n * 2, 0.0);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"water.spectrum", "water", n, 4, [&](std::size_t b, std::size_t e) {
        for (std::size_t j = b; j < e; ++j) {
            for (std::uint32_t i = 0; i < n; ++i) {
                double* a = &amp[(j * n + i) * 2];
                // the Nyquist rows alias between table sizes: zeroed
                if (i == 0 || j == 0) continue;
                const auto li = static_cast<std::int32_t>(i) - static_cast<std::int32_t>(n / 2);
                const auto lj = static_cast<std::int32_t>(j) - static_cast<std::int32_t>(n / 2);
                const double kx = li * dk, kz = lj * dk;
                const double k = std::sqrt(kx * kx + kz * kz);
                if (k < k_min || k >= k_max || k < 1e-6) continue;
                const double theta = dm::atan2(kx, kz) - wind_dir;
                const double w = dispersion(k, depth);
                const double w_norm = dispersion_derivative(k, depth) / k * dk * dk;
                const double sp = tma(w, wp, alpha, depth);
                const double dir = hasselmann(w, wp, wind, theta, static_cast<double>(s.swell));
                const double detail = 1.0 - static_cast<double>(s.detail);
                const double d = (0.5 / kPi * static_cast<double>(s.spread) + dir * (1.0 - static_cast<double>(s.spread))) * dm::exp(-detail * detail * k * k);
                const double amplitude = 0.5 * std::sqrt(std::max(0.0, sp * d * w_norm));
                const std::uint32_t index = (static_cast<std::uint32_t>(li) & 0xFFFFu) | ((static_cast<std::uint32_t>(lj) & 0xFFFFu) << 16);
                const double u = draw(seed, index, 0), v = draw(seed, index, 1);
                const double r = std::sqrt(-2.0 * dm::log(u));
                const double angle = 2.0 * kPi * v;
                a[0] = r * dm::cos(angle) * amplitude;
                a[1] = r * dm::sin(angle) * amplitude;
            }
        }
    }, &done, nullptr, false});
    jobs::wait(done);
    out.data.assign(std::size_t{n} * n * 4, 0.0f);
    for (std::uint32_t j = 0; j < n; ++j) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t mi = (n - i) % n, mj = (n - j) % n;
            const double* a = &amp[(std::size_t{j} * n + i) * 2];
            const double* m = &amp[(std::size_t{mj} * n + mi) * 2];
            float* d = &out.data[(std::size_t{j} * n + i) * 4];
            d[0] = static_cast<float>(a[0]); d[1] = static_cast<float>(a[1]);
            d[2] = static_cast<float>(m[0]); d[3] = static_cast<float>(-m[1]);
        }
    }
    return out;
}

namespace {

// detmath's sine and cosine, the GPU spectrum's turn; a time that is not finite gives NaN terms, as a position that is not finite does
void det_sincos(double x, double& s, double& c) {
    if (!std::isfinite(x)) { s = c = std::numeric_limits<double>::quiet_NaN(); return; }
    dm::sincos(x, s, c);
}

// the 256th roots of unity: a mode's phase at a texel of the reference lattice (index m i + n j modulo 256)
struct Roots {
    double re[kReferenceSize], im[kReferenceSize];
    Roots() noexcept { for (std::uint32_t q = 0; q < kReferenceSize; ++q) det_sincos(2.0 * kPi * q / kReferenceSize, im[q], re[q]); }
};
const Roots& roots() { static const Roots r; return r; }

// The modes of the first `cascades` tables, most energetic first by the energy the texels' bilinear filter keeps ((2 + cos) / 3 per
// axis at the mode's phase step from texel to texel), ties by cascade and index; a mode and its mirror counted once with weight 2.
std::vector<Sampler::Mode> select_modes(const SeaState& s, std::uint32_t cascades, std::uint32_t count) {
    const Roots& w = roots();
    const double depth = static_cast<double>(std::max(0.1f, s.depth));
    struct Candidate { std::uint32_t cascade, index; double energy; };
    std::vector<Candidate> c;
    std::vector<Spectrum> tables;
    for (std::uint32_t cascade = 0; cascade < cascades; ++cascade) {
        tables.push_back(build_spectrum(s, cascade, kReferenceSize));
        const Spectrum& t = tables.back();
        const std::uint32_t n = t.size;
        for (std::uint32_t j = 0; j < n; ++j) {
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t index = j * n + i, mirror = ((n - j) % n) * n + (n - i) % n;
                if (mirror < index) continue;
                const float* d = &t.data[std::size_t{index} * 4];
                const double d0 = static_cast<double>(d[0]), d1 = static_cast<double>(d[1]), d2 = static_cast<double>(d[2]), d3 = static_cast<double>(d[3]);
                // the phase step of the mode at table index i is 2 pi (i - 128) / 256
                const double gain = (2.0 + w.re[(i + kReferenceSize / 2) & (kReferenceSize - 1)]) / 3.0 * ((2.0 + w.re[(j + kReferenceSize / 2) & (kReferenceSize - 1)]) / 3.0);
                const double e = (d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3) * gain;
                if (e > 0) c.push_back({cascade, index, e});
            }
        }
    }
    std::sort(c.begin(), c.end(), [](const Candidate& a, const Candidate& b) {
        return a.energy != b.energy ? a.energy > b.energy : a.cascade != b.cascade ? a.cascade < b.cascade : a.index < b.index;
    });
    if (c.size() > count) c.resize(count);
    // grouped by cascade for the evaluation, by energy within a cascade
    std::stable_sort(c.begin(), c.end(), [](const Candidate& a, const Candidate& b) { return a.cascade < b.cascade; });
    std::vector<Sampler::Mode> modes;
    for (const Candidate& cd : c) {
        const Spectrum& t = tables[cd.cascade];
        const std::uint32_t n = t.size, i = cd.index % n, j = cd.index / n;
        const double dk = 2.0 * kPi / static_cast<double>(t.tile);
        const std::int32_t m = static_cast<std::int32_t>(i) - static_cast<std::int32_t>(n / 2), l = static_cast<std::int32_t>(j) - static_cast<std::int32_t>(n / 2);
        const double kx = m * dk, kz = l * dk;
        const double k = std::sqrt(kx * kx + kz * kz);
        if (k < 1e-6) continue;
        const float* d = &t.data[std::size_t{cd.index} * 4];
        const std::uint32_t mirror = ((n - j) % n) * n + (n - i) % n;
        modes.push_back(Sampler::Mode{kx, kz, dispersion(k, depth), kx / k, kz / k, static_cast<double>(d[0]), static_cast<double>(d[1]), static_cast<double>(d[2]),
                                      static_cast<double>(d[3]), mirror == cd.index ? 1.0 : 2.0, cd.cascade, m, l});
    }
    return modes;
}

}  // namespace

struct Sampler::PhaseCache {
    std::mutex mutex;
    double seconds = 0;
    std::shared_ptr<const std::vector<double>> phase;
};

void Sampler::build(const SeaState& s, std::uint32_t count, std::uint32_t cascades) {
    JAGE_PROFILE_ZONE("water.sampler.build", "water");
    state_ = s;
    cache_ = std::make_shared<PhaseCache>();
    modes_ = select_modes(s, cascades, count);
    double variance = 0, sum = 0;
    bool seen[3] = {false, false, false};
    for (const Mode& m : modes_) {
        variance += (m.ar * m.ar + m.ai * m.ai + m.br * m.br + m.bi * m.bi) * m.weight;
        // a mode's height is Re(h e) with |h| <= (|a| + |b|) weight and |e| <= 1 (a bilinear blend of unit phasors)
        sum += (std::sqrt(m.ar * m.ar + m.ai * m.ai) + std::sqrt(m.br * m.br + m.bi * m.bi)) * m.weight;
        const std::uint32_t c = m.cascade;
        if (!seen[c]) { m_lo_[c] = m_hi_[c] = m.m; n_lo_[c] = n_hi_[c] = m.n; seen[c] = true; }
        m_lo_[c] = std::min(m_lo_[c], m.m); m_hi_[c] = std::max(m_hi_[c], m.m);
        n_lo_[c] = std::min(n_lo_[c], m.n); n_hi_[c] = std::max(n_hi_[c], m.n);
    }
    for (std::uint32_t c = 0; c < 3; ++c) {
        std::uint32_t end = 0;
        for (std::uint32_t i = 0; i < modes_.size(); ++i) if (modes_[i].cascade <= c) end = i + 1;
        group_end_[c] = end;
    }
    hs_ = static_cast<float>(4.0 * std::sqrt(variance));
    amplitude_sum_ = sum;
}

Sampler::Sampler(const SeaState& s) { build(s, s.sampler_modes, kSampledCascades); }

Sampler Sampler::full_band(const SeaState& s) {
    Sampler out;
    out.build(s, 3 * kReferenceSize * kReferenceSize, 3);
    return out;
}

std::vector<double> Sampler::phase(double t) const {
    // per mode h(k, t) = a e^{iwt} + b e^{-iwt} and dh/dt = iw (a e^{iwt} - b e^{-iwt}): one sine and cosine per mode per time
    std::vector<double> p(modes_.size() * 4);
    for (std::size_t i = 0; i < modes_.size(); ++i) {
        const Mode& m = modes_[i];
        double sw = 0, cw = 0;
        det_sincos(m.omega * t, sw, cw);
        const double ar = m.ar * cw - m.ai * sw, ai = m.ar * sw + m.ai * cw;
        const double br = m.br * cw + m.bi * sw, bi = m.bi * cw - m.br * sw;
        p[i * 4 + 0] = (ar + br) * m.weight;
        p[i * 4 + 1] = (ai + bi) * m.weight;
        p[i * 4 + 2] = -m.omega * (ai - bi) * m.weight;
        p[i * 4 + 3] = m.omega * (ar - br) * m.weight;
    }
    return p;
}

std::shared_ptr<const std::vector<double>> Sampler::phase_at(double seconds) const {
    std::lock_guard lock(cache_->mutex);
    if (!cache_->phase || std::bit_cast<std::uint64_t>(cache_->seconds) != std::bit_cast<std::uint64_t>(seconds)) {
        cache_->phase = std::make_shared<const std::vector<double>>(phase(seconds));
        cache_->seconds = seconds;
    }
    return cache_->phase;
}

// out: height, x and z displacement, x and z slope, vertical velocity, x and z velocity. A mode's phase at texel (i, j) is root
// (m i + n j) mod 256; its bilinear blend separates per axis into ((1 - a) + a e^{2 pi i m / 256}), tabulated per cascade and point.
void Sampler::field(const std::vector<double>& p, double x, double z, double out[8], bool all) const {
    const Roots& w = roots();
    double h = 0, dx = 0, dz = 0, sx = 0, sz = 0, vy = 0, vx = 0, vz = 0;
    double fxr[kReferenceSize], fxi[kReferenceSize], fzr[kReferenceSize], fzi[kReferenceSize];
    constexpr std::uint64_t kMask = kReferenceSize - 1;
    std::uint32_t begin = 0;
    for (std::uint32_t c = 0; c < 3; ++c) {
        const std::uint32_t end = group_end_[c];
        if (end <= begin) continue;
        const double cell = static_cast<double>(state_.tiles[c]) / kReferenceSize;
        const double u = x / cell, v = z / cell, fu = std::floor(u), fv = std::floor(v), a = u - fu, b = v - fv;
        const std::uint64_t i0 = lattice_index(fu), j0 = lattice_index(fv);
        for (std::int32_t m = m_lo_[c]; m <= m_hi_[c]; ++m) {
            const std::size_t q = static_cast<std::size_t>((mode_factor(m) * i0) & kMask), r = static_cast<std::size_t>(static_cast<std::uint64_t>(m) & kMask);
            const double br = (1.0 - a) + a * w.re[r], bi = a * w.im[r];
            const auto at = static_cast<std::size_t>(m - m_lo_[c]);
            fxr[at] = w.re[q] * br - w.im[q] * bi;
            fxi[at] = w.re[q] * bi + w.im[q] * br;
        }
        for (std::int32_t n = n_lo_[c]; n <= n_hi_[c]; ++n) {
            const std::size_t q = static_cast<std::size_t>((mode_factor(n) * j0) & kMask), r = static_cast<std::size_t>(static_cast<std::uint64_t>(n) & kMask);
            const double br = (1.0 - b) + b * w.re[r], bi = b * w.im[r];
            const auto at = static_cast<std::size_t>(n - n_lo_[c]);
            fzr[at] = w.re[q] * br - w.im[q] * bi;
            fzi[at] = w.re[q] * bi + w.im[q] * br;
        }
        for (std::uint32_t i = begin; i < end; ++i) {
            const Mode& md = modes_[i];
            const auto mx = static_cast<std::size_t>(md.m - m_lo_[c]), nz = static_cast<std::size_t>(md.n - n_lo_[c]);
            const double er = fxr[mx] * fzr[nz] - fxi[mx] * fzi[nz], ei = fxr[mx] * fzi[nz] + fxi[mx] * fzr[nz];
            const double hr = p[i * 4 + 0], hi = p[i * 4 + 1];
            const double zi = hr * ei + hi * er;
            dx += md.ux * zi;
            dz += md.uz * zi;
            if (!all) continue;
            const double tr = p[i * 4 + 2], ti = p[i * 4 + 3];
            const double zr = hr * er - hi * ei;
            const double vr = tr * er - ti * ei, vi = tr * ei + ti * er;
            h += zr;
            sx -= md.kx * zi;
            sz -= md.kz * zi;
            vy += vr;
            vx += md.ux * vi;
            vz += md.uz * vi;
        }
        begin = end;
    }
    const double chop = static_cast<double>(state_.choppiness);
    out[0] = h; out[1] = dx * chop; out[2] = dz * chop; out[3] = sx; out[4] = sz; out[5] = vy; out[6] = vx * chop; out[7] = vz * chop;
}

namespace {
// the points field_many evaluates side by side: each lane is one point's arithmetic of field, in its order
constexpr std::size_t kLanes = 4;
}  // namespace

void Sampler::fields_many(const std::vector<double>& p, std::span<const double> xs, std::span<const double> zs, std::span<double> out, bool all) const {
    const Roots& w = roots();
    constexpr std::uint64_t kMask = kReferenceSize - 1;
    std::size_t span = 1;
    for (std::uint32_t c = 0; c < 3; ++c)
        span = std::max({span, static_cast<std::size_t>(std::max(0, m_hi_[c] - m_lo_[c] + 1)), static_cast<std::size_t>(std::max(0, n_hi_[c] - n_lo_[c] + 1))});
    // the per-axis tables of a group, lane-minor: entry (m - m_lo) of lane l at (m - m_lo) * kLanes + l
    std::vector<double> scratch(span * kLanes * 4);
    double* const fxr = scratch.data();
    double* const fxi = fxr + span * kLanes;
    double* const fzr = fxi + span * kLanes;
    double* const fzi = fzr + span * kLanes;
    const std::size_t count = std::min(xs.size(), zs.size());
    for (std::size_t g = 0; g < count; g += kLanes) {
        const std::size_t lanes = std::min(kLanes, count - g);
        // a lone point costs a quarter through field (the same bits)
        if (lanes == 1) { field(p, xs[g], zs[g], &out[g * 8], all); continue; }
        double x[kLanes], z[kLanes];
        for (std::size_t l = 0; l < kLanes; ++l) { x[l] = xs[g + std::min(l, lanes - 1)]; z[l] = zs[g + std::min(l, lanes - 1)]; }
        double h[kLanes] = {}, dx[kLanes] = {}, dz[kLanes] = {}, sx[kLanes] = {}, sz[kLanes] = {}, vy[kLanes] = {}, vx[kLanes] = {}, vz[kLanes] = {};
        std::uint32_t begin = 0;
        for (std::uint32_t c = 0; c < 3; ++c) {
            const std::uint32_t end = group_end_[c];
            if (end <= begin) continue;
            const double cell = static_cast<double>(state_.tiles[c]) / kReferenceSize;
            double a[kLanes], b[kLanes];
            std::uint64_t i0[kLanes], j0[kLanes];
            for (std::size_t l = 0; l < kLanes; ++l) {
                const double u = x[l] / cell, v = z[l] / cell, fu = std::floor(u), fv = std::floor(v);
                a[l] = u - fu;
                b[l] = v - fv;
                i0[l] = lattice_index(fu);
                j0[l] = lattice_index(fv);
            }
            for (std::int32_t m = m_lo_[c]; m <= m_hi_[c]; ++m) {
                const std::size_t r = static_cast<std::size_t>(static_cast<std::uint64_t>(m) & kMask), at = static_cast<std::size_t>(m - m_lo_[c]) * kLanes;
                for (std::size_t l = 0; l < kLanes; ++l) {
                    const std::size_t q = static_cast<std::size_t>((mode_factor(m) * i0[l]) & kMask);
                    const double br = (1.0 - a[l]) + a[l] * w.re[r], bi = a[l] * w.im[r];
                    fxr[at + l] = w.re[q] * br - w.im[q] * bi;
                    fxi[at + l] = w.re[q] * bi + w.im[q] * br;
                }
            }
            for (std::int32_t n = n_lo_[c]; n <= n_hi_[c]; ++n) {
                const std::size_t r = static_cast<std::size_t>(static_cast<std::uint64_t>(n) & kMask), at = static_cast<std::size_t>(n - n_lo_[c]) * kLanes;
                for (std::size_t l = 0; l < kLanes; ++l) {
                    const std::size_t q = static_cast<std::size_t>((mode_factor(n) * j0[l]) & kMask);
                    const double br = (1.0 - b[l]) + b[l] * w.re[r], bi = b[l] * w.im[r];
                    fzr[at + l] = w.re[q] * br - w.im[q] * bi;
                    fzi[at + l] = w.re[q] * bi + w.im[q] * br;
                }
            }
            for (std::uint32_t i = begin; i < end; ++i) {
                const Mode& md = modes_[i];
                const double* const pxr = fxr + static_cast<std::size_t>(md.m - m_lo_[c]) * kLanes;
                const double* const pxi = fxi + static_cast<std::size_t>(md.m - m_lo_[c]) * kLanes;
                const double* const pzr = fzr + static_cast<std::size_t>(md.n - n_lo_[c]) * kLanes;
                const double* const pzi = fzi + static_cast<std::size_t>(md.n - n_lo_[c]) * kLanes;
                const double hr = p[i * 4 + 0], hi = p[i * 4 + 1];
                if (!all) {
                    for (std::size_t l = 0; l < kLanes; ++l) {
                        const double er = pxr[l] * pzr[l] - pxi[l] * pzi[l], ei = pxr[l] * pzi[l] + pxi[l] * pzr[l];
                        const double zi = hr * ei + hi * er;
                        dx[l] += md.ux * zi;
                        dz[l] += md.uz * zi;
                    }
                    continue;
                }
                const double tr = p[i * 4 + 2], ti = p[i * 4 + 3];
                for (std::size_t l = 0; l < kLanes; ++l) {
                    const double er = pxr[l] * pzr[l] - pxi[l] * pzi[l], ei = pxr[l] * pzi[l] + pxi[l] * pzr[l];
                    const double zi = hr * ei + hi * er;
                    dx[l] += md.ux * zi;
                    dz[l] += md.uz * zi;
                    const double zr = hr * er - hi * ei;
                    const double vr = tr * er - ti * ei, vi = tr * ei + ti * er;
                    h[l] += zr;
                    sx[l] -= md.kx * zi;
                    sz[l] -= md.kz * zi;
                    vy[l] += vr;
                    vx[l] += md.ux * vi;
                    vz[l] += md.uz * vi;
                }
            }
            begin = end;
        }
        const double chop = static_cast<double>(state_.choppiness);
        for (std::size_t l = 0; l < lanes; ++l) {
            double* const o = &out[(g + l) * 8];
            o[0] = h[l]; o[1] = dx[l] * chop; o[2] = dz[l] * chop; o[3] = sx[l]; o[4] = sz[l]; o[5] = vy[l]; o[6] = vx[l] * chop; o[7] = vz[l] * chop;
        }
    }
}

namespace {
// a position that is not finite has no lattice texel (casting it to an integer differs between platforms): NaN everywhere
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
}  // namespace

namespace {
constexpr OceanSample kNotFinite{kNaN, {kNaN, kNaN, kNaN}, {kNaN, kNaN, kNaN}, {kNaN, kNaN, kNaN}};
// the sample of the fields at the rest position the iterations found
OceanSample sample_of(const double f[8]) {
    OceanSample s;
    s.height = static_cast<float>(f[0]);
    const double nx = -f[3], nz = -f[4];
    const double inv = 1.0 / std::sqrt(nx * nx + 1.0 + nz * nz);
    s.normal = {static_cast<float>(nx * inv), static_cast<float>(inv), static_cast<float>(nz * inv)};
    s.velocity = {static_cast<float>(f[6]), static_cast<float>(f[5]), static_cast<float>(f[7])};
    s.displacement = {static_cast<float>(f[1]), static_cast<float>(f[0]), static_cast<float>(f[2])};
    return s;
}
core::Vec3d current_direction(const OceanBinding& o, core::Vec3d phase) {
    return core::geo::mul(core::geo::transpose(o.phase_rotation), phase);
}
bool phase_frame_is_identity(const OceanBinding& o) {
    static constexpr double kIdentity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    return std::equal(o.phase_rotation.m, o.phase_rotation.m + 9, kIdentity) && o.phase_offset.x == 0 && o.phase_offset.y == 0 && o.phase_offset.z == 0;
}
OceanSample sample_of(const OceanBinding& o, const double f[8]) {
    if (phase_frame_is_identity(o)) return sample_of(f);
    // the slope is a gradient: the transpose turns it into current axes and keeps a calm sea level
    const core::Vec3d n = current_direction(o, {-f[3], 1.0, -f[4]});
    const double inv = 1.0 / std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    const core::Vec3d velocity = current_direction(o, {f[6], f[5], f[7]});
    const core::Vec3d displacement = current_direction(o, {f[1], f[0], f[2]});
    OceanSample s;
    s.height = static_cast<float>(displacement.y);
    s.normal = {static_cast<float>(n.x * inv), static_cast<float>(n.y * inv), static_cast<float>(n.z * inv)};
    s.velocity = {static_cast<float>(velocity.x), static_cast<float>(velocity.y), static_cast<float>(velocity.z)};
    s.displacement = {static_cast<float>(displacement.x), static_cast<float>(displacement.y), static_cast<float>(displacement.z)};
    return s;
}
core::Vec3d field_displacement(const OceanBinding& o, const double f[8]) {
    return current_direction(o, {f[1], f[0], f[2]});
}
}  // namespace

OceanSample Sampler::sample(const std::vector<double>& p, double x, double z) const {
    if (!std::isfinite(x) || !std::isfinite(z)) return kNotFinite;
    // the displaced surface is u + D(u): find the rest position u whose displaced x and z land on the query point, two fixed
    // iterations of the horizontal displacement (the count is part of the determinism contract), then every field there
    double f[8];
    double ux = x, uz = z;
    for (int i = 0; i < 2; ++i) {
        field(p, ux, uz, f, false);
        ux = x - f[1];
        uz = z - f[2];
    }
    field(p, ux, uz, f, true);
    return sample_of(f);
}

void Sampler::sample_many(const std::vector<double>& p, std::span<const double> xs, std::span<const double> zs, std::span<OceanSample> out) const {
    const std::size_t n = std::min({xs.size(), zs.size(), out.size()});
    // a point that is not finite has no lattice texel: it is evaluated at the origin and answers NaN
    std::vector<double> ux(n), uz(n), f(n * 8);
    std::vector<std::uint8_t> finite(n);
    for (std::size_t i = 0; i < n; ++i) {
        finite[i] = std::isfinite(xs[i]) && std::isfinite(zs[i]) ? 1 : 0;
        ux[i] = finite[i] != 0 ? xs[i] : 0.0;
        uz[i] = finite[i] != 0 ? zs[i] : 0.0;
    }
    // sample's two fixed iterations of the rest position, every point at once, then every field there
    for (int k = 0; k < 2; ++k) {
        fields_many(p, ux, uz, f, false);
        for (std::size_t i = 0; i < n; ++i) if (finite[i] != 0) { ux[i] = xs[i] - f[i * 8 + 1]; uz[i] = zs[i] - f[i * 8 + 2]; }
    }
    fields_many(p, ux, uz, f, true);
    for (std::size_t i = 0; i < n; ++i) out[i] = finite[i] != 0 ? sample_of(&f[i * 8]) : kNotFinite;
}

void sea_weights(const OceanBinding& o, double x, double z, std::span<double> out) {
    std::fill(out.begin(), out.end(), 0.0);
    if (out.empty()) return;
    out[0] = 1.0;
    const double y = static_cast<double>(o.level) + o.scene_zero.y;
    for (std::size_t i = 0; i < o.zones.size(); ++i) {
        const double w = weather::zone_weight(o.zones[i], x, y, z);
        if (!(w > 0)) continue;
        for (double& c : out) c *= 1.0 - w;
        out[std::min<std::size_t>(o.zone_sea[i], out.size() - 1)] += w;
    }
}

std::vector<std::shared_ptr<const std::vector<double>>> sea_phases(const OceanBinding& o, double seconds) {
    std::vector<std::shared_ptr<const std::vector<double>>> out;
    for (const std::shared_ptr<const Sampler>& s : o.samplers) out.push_back(s ? s->phase_at(seconds) : nullptr);
    return out;
}

namespace {
// the seas' fields at a rest position, each by its share there (a share of 1 is that sea's own bits)
void blended_fields(const OceanBinding& o, std::span<const std::shared_ptr<const std::vector<double>>> phases, double x, double z, double f[8], bool all) {
    const std::size_t n = std::min({o.samplers.size(), phases.size(), kMaxSeas});
    double c[kMaxSeas];
    sea_weights(o, x, z, std::span<double>(c, n));
    const core::Vec3d phase = surface_phase_position(o, {x, 0, z});
    for (int k = 0; k < 8; ++k) f[k] = 0;
    for (std::size_t s = 0; s < n; ++s) {
        if (!(c[s] > 0) || !o.samplers[s] || !phases[s]) continue;
        double g[8];
        o.samplers[s]->fields(*phases[s], phase.x, phase.z, g, all);
        if (c[s] == 1.0) { for (int k = 0; k < 8; ++k) f[k] = g[k]; continue; }
        for (int k = 0; k < 8; ++k) f[k] += c[s] * g[k];
    }
}

}  // namespace

OceanSample sample_sea(const OceanBinding& o, std::span<const std::shared_ptr<const std::vector<double>>> phases, double x, double z) {
    if (o.samplers.size() <= 1 || phases.size() <= 1) {
        if (!o.sampler || phases.empty() || !phases[0]) return OceanSample{};
        if (phase_frame_is_identity(o)) return o.sampler->sample(*phases[0], x, z);
        if (!std::isfinite(x) || !std::isfinite(z)) return kNotFinite;
        double f[8];
        double ux = x, uz = z;
        for (int i = 0; i < 2; ++i) {
            const core::Vec3d phase = surface_phase_position(o, {ux, 0, uz});
            o.sampler->fields(*phases[0], phase.x, phase.z, f, false);
            const core::Vec3d d = field_displacement(o, f);
            ux = x - d.x;
            uz = z - d.z;
        }
        const core::Vec3d phase = surface_phase_position(o, {ux, 0, uz});
        o.sampler->fields(*phases[0], phase.x, phase.z, f, true);
        return sample_of(o, f);
    }
    if (!std::isfinite(x) || !std::isfinite(z)) return kNotFinite;
    // the rest position under the blended displacement, as the renderer's cascades displace each vertex by the seas' shares at its rest
    double f[8];
    double ux = x, uz = z;
    for (int i = 0; i < 2; ++i) {
        blended_fields(o, phases, ux, uz, f, false);
        const core::Vec3d d = field_displacement(o, f);
        ux = x - d.x;
        uz = z - d.z;
    }
    blended_fields(o, phases, ux, uz, f, true);
    return sample_of(o, f);
}

namespace {
// blended_fields for many rest positions: each sea's points with a share there through its sampler at once, combined per point in
// the order of the seas as blended_fields combines them
void blended_many(const OceanBinding& o, std::span<const std::shared_ptr<const std::vector<double>>> phases, std::span<const double> xs, std::span<const double> zs, std::span<double> f, bool all) {
    const std::size_t seas = std::min({o.samplers.size(), phases.size(), kMaxSeas}), n = std::min(xs.size(), zs.size());
    std::vector<double> c(n * seas);
    for (std::size_t i = 0; i < n; ++i) sea_weights(o, xs[i], zs[i], std::span<double>(&c[i * seas], seas));
    std::fill(f.begin(), f.end(), 0.0);
    std::vector<std::size_t> idx;
    std::vector<double> gx, gz, g;
    for (std::size_t s = 0; s < seas; ++s) {
        if (!o.samplers[s] || !phases[s]) continue;
        idx.clear(); gx.clear(); gz.clear();
        for (std::size_t i = 0; i < n; ++i)
            if (c[i * seas + s] > 0) {
                const core::Vec3d phase = surface_phase_position(o, {xs[i], 0, zs[i]});
                idx.push_back(i); gx.push_back(phase.x); gz.push_back(phase.z);
            }
        if (idx.empty()) continue;
        g.assign(idx.size() * 8, 0.0);
        o.samplers[s]->fields_many(*phases[s], gx, gz, g, all);
        for (std::size_t k = 0; k < idx.size(); ++k) {
            const double share = c[idx[k] * seas + s];
            double* const fi = &f[idx[k] * 8];
            const double* const gk = &g[k * 8];
            if (share == 1.0) { for (int j = 0; j < 8; ++j) fi[j] = gk[j]; continue; }
            for (int j = 0; j < 8; ++j) fi[j] += share * gk[j];
        }
    }
}
}  // namespace

void sample_sea_many(const OceanBinding& o, std::span<const std::shared_ptr<const std::vector<double>>> phases, std::span<const double> xs, std::span<const double> zs, std::span<OceanSample> out) {
    const std::size_t n = std::min({xs.size(), zs.size(), out.size()});
    if (o.samplers.size() <= 1 || phases.size() <= 1) {
        if (o.sampler && !phases.empty() && phases[0]) {
            if (phase_frame_is_identity(o)) {
                o.sampler->sample_many(*phases[0], xs.first(n), zs.first(n), out.first(n));
                return;
            }
            std::vector<double> ux(n), uz(n), px(n), pz(n), f(n * 8);
            std::vector<std::uint8_t> finite(n);
            for (std::size_t i = 0; i < n; ++i) {
                finite[i] = std::isfinite(xs[i]) && std::isfinite(zs[i]) ? 1 : 0;
                ux[i] = finite[i] != 0 ? xs[i] : 0.0;
                uz[i] = finite[i] != 0 ? zs[i] : 0.0;
            }
            for (int k = 0; k < 2; ++k) {
                for (std::size_t i = 0; i < n; ++i) {
                    const core::Vec3d phase = surface_phase_position(o, {ux[i], 0, uz[i]});
                    px[i] = phase.x; pz[i] = phase.z;
                }
                o.sampler->fields_many(*phases[0], px, pz, f, false);
                for (std::size_t i = 0; i < n; ++i) {
                    if (finite[i] == 0) continue;
                    const core::Vec3d d = field_displacement(o, &f[i * 8]);
                    ux[i] = xs[i] - d.x;
                    uz[i] = zs[i] - d.z;
                }
            }
            for (std::size_t i = 0; i < n; ++i) {
                const core::Vec3d phase = surface_phase_position(o, {ux[i], 0, uz[i]});
                px[i] = phase.x; pz[i] = phase.z;
            }
            o.sampler->fields_many(*phases[0], px, pz, f, true);
            for (std::size_t i = 0; i < n; ++i) out[i] = finite[i] != 0 ? sample_of(o, &f[i * 8]) : kNotFinite;
        }
        else std::fill(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n), OceanSample{});
        return;
    }
    // a point that is not finite has no lattice texel: it is evaluated at the origin and answers NaN
    std::vector<double> ux(n), uz(n), f(n * 8);
    std::vector<std::uint8_t> finite(n);
    for (std::size_t i = 0; i < n; ++i) {
        finite[i] = std::isfinite(xs[i]) && std::isfinite(zs[i]) ? 1 : 0;
        ux[i] = finite[i] != 0 ? xs[i] : 0.0;
        uz[i] = finite[i] != 0 ? zs[i] : 0.0;
    }
    for (int k = 0; k < 2; ++k) {
        blended_many(o, phases, ux, uz, f, false);
        for (std::size_t i = 0; i < n; ++i) {
            if (finite[i] == 0) continue;
            const core::Vec3d d = field_displacement(o, &f[i * 8]);
            ux[i] = xs[i] - d.x;
            uz[i] = zs[i] - d.z;
        }
    }
    blended_many(o, phases, ux, uz, f, true);
    for (std::size_t i = 0; i < n; ++i) out[i] = finite[i] != 0 ? sample_of(o, &f[i * 8]) : kNotFinite;
}

Vec3 sea_displacement(const OceanBinding& o, std::span<const std::shared_ptr<const std::vector<double>>> phases, double x, double z) {
    if (!std::isfinite(x) || !std::isfinite(z)) return {kNaN, kNaN, kNaN};
    double f[8];
    blended_fields(o, phases, x, z, f, true);
    const core::Vec3d d = field_displacement(o, f);
    return {static_cast<float>(d.x), static_cast<float>(d.y), static_cast<float>(d.z)};
}

OceanSample Sampler::sample(double x, double z, double seconds) const { return sample(*phase_at(seconds), x, z); }

Vec3 Sampler::displacement(const std::vector<double>& p, double x, double z) const {
    if (!std::isfinite(x) || !std::isfinite(z)) return {kNaN, kNaN, kNaN};
    double f[8];
    field(p, x, z, f, true);
    return {static_cast<float>(f[1]), static_cast<float>(f[0]), static_cast<float>(f[2])};
}

namespace {
std::mutex g_samplers_mutex;
struct CachedSampler { std::shared_ptr<const Sampler> sampler; std::uint64_t used = 0; };
std::map<std::uint64_t, CachedSampler> g_samplers;
std::uint64_t g_sampler_use = 0;
std::atomic<std::uint64_t> g_sampler_builds{0}, g_sampler_stalls{0};
// a sampler building on a prefetch job: kept until a call finds it done, so the job's counter outlives the job
struct PendingSampler { SeaState state; jobs::Counter done; std::shared_ptr<const Sampler> built; };
std::map<std::uint64_t, std::shared_ptr<PendingSampler>> g_pending;

std::shared_ptr<const Sampler> build_sampler(const SeaState& s, std::uint64_t key) {
    auto built = std::make_shared<const Sampler>(s);
    g_sampler_builds.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(g_samplers_mutex);
    // full: the least recently used goes (by fingerprint order it was any, a sampler in use among them)
    if (g_samplers.size() >= 32 && g_samplers.find(key) == g_samplers.end())
        g_samplers.erase(std::min_element(g_samplers.begin(), g_samplers.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; }));
    g_samplers[key] = CachedSampler{built, ++g_sampler_use};
    return built;
}
}  // namespace

std::shared_ptr<const Sampler> sampler_for(const SeaState& s) {
    const std::uint64_t key = fingerprint(s);
    std::shared_ptr<PendingSampler> pending;
    {
        std::lock_guard lock(g_samplers_mutex);
        const auto it = g_samplers.find(key);
        if (it != g_samplers.end() && it->second.sampler->state() == s) {
            it->second.used = ++g_sampler_use;
            return it->second.sampler;
        }
        const auto p = g_pending.find(key);
        if (p != g_pending.end() && p->second->state == s) pending = p->second;
    }
    // inside a job a top-level prefetch may not run here: an unfinished one is built again rather than waited for
    if (pending != nullptr && pending->done.done()) return pending->built;
    g_sampler_stalls.fetch_add(1, std::memory_order_relaxed);
    if (pending != nullptr && jobs::can_run_top_level()) {
        jobs::wait(pending->done);
        return pending->built;
    }
    return build_sampler(s, key);
}

void prefetch_sampler(const SeaState& s) {
    const std::uint64_t key = fingerprint(s);
    auto p = std::make_shared<PendingSampler>();
    {
        std::lock_guard lock(g_samplers_mutex);
        for (auto it = g_pending.begin(); it != g_pending.end();) it = it->second->done.done() ? g_pending.erase(it) : std::next(it);
        const auto it = g_samplers.find(key);
        if (it != g_samplers.end() && it->second.sampler->state() == s) { it->second.used = ++g_sampler_use; return; }
        if (g_pending.find(key) != g_pending.end()) return;
        p->state = s;
        g_pending[key] = p;
    }
    jobs::JobDesc job;
    job.name = "water.sampler-prefetch";
    job.subsystem = "water";
    job.signal = &p->done;
    job.background = true;
    job.fn = [p, key] { p->built = build_sampler(p->state, key); };
    jobs::run(std::move(job));
}

std::uint64_t sampler_builds() noexcept { return g_sampler_builds.load(std::memory_order_relaxed); }
std::uint64_t sampler_stalls() noexcept { return g_sampler_stalls.load(std::memory_order_relaxed); }

std::vector<float> displacement_mask(const SeaState& s, std::uint32_t size) {
    const std::size_t n2 = std::size_t{size} * size;
    if (size != kReferenceSize) return std::vector<float>(n2 * 3, 1.0f);
    std::vector<float> mask(n2 * 3, 0.0f);
    std::fill(mask.begin() + static_cast<std::ptrdiff_t>(n2 * 2), mask.end(), 1.0f);
    const auto half = static_cast<std::int32_t>(size / 2);
    const std::shared_ptr<const Sampler> sampler = sampler_for(s);
    for (const Sampler::Mode& m : sampler->modes()) {
        if (m.cascade >= Sampler::kSampledCascades) continue;
        const auto i = static_cast<std::uint32_t>(m.m + half), j = static_cast<std::uint32_t>(m.n + half);
        float* table = mask.data() + n2 * m.cascade;
        table[std::size_t{j} * size + i] = 1.0f;
        table[std::size_t{(size - j) % size} * size + (size - i) % size] = 1.0f;
    }
    return mask;
}

}  // namespace jage::water
