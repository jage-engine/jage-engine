// The sky the weather tests hold the tables against: a backward Monte Carlo of a clear atmosphere with haze and a fog layer over a round matt
// ground. It shares nothing with the tables but the job system (manual 38, "The reference"). Arguments are name=value, see main.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"

namespace {
constexpr double kPi = 3.14159265358979323846, kDegree = kPi / 180;
struct Dir { double x, y, z; };
Dir operator+(Dir a, Dir b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Dir operator*(Dir a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(Dir a, Dir b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Dir unit(Dir a) { return a * (1 / std::sqrt(dot(a, a))); }

// xoshiro256**, seeded by splitmix64
struct Random {
    std::array<std::uint64_t, 4> s{};
    explicit Random(std::uint64_t seed) {
        for (std::uint64_t& v : s) {
            seed += 0x9E3779B97F4A7C15ull;
            std::uint64_t z = seed;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            v = z ^ (z >> 31);
        }
    }
    double operator()() {
        const auto turned = [](std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); };
        const std::uint64_t r = turned(s[1] * 5, 7) * 9, t = s[1] << 17;
        s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3]; s[2] ^= t; s[3] = turned(s[3], 45);
        return (static_cast<double>(r >> 11) + 0.5) * 0x1.0p-53;
    }
};

// metres, and per metre at sea level; haze and air fall off by e over their heights, ozone is a tent about 25 km
struct Air {
    double planet = 6360000, top = 100000, g = 0.8;
    std::array<double, 3> rayleigh{5.802e-6, 13.558e-6, 33.1e-6}, ozone{0.650e-6, 1.881e-6, 0.085e-6};
    double air_height = 8000, haze = 0, haze_all = 0, haze_height = 1200, fog = 0, fog_height = 80, fog_albedo = 0.99, ground = 0.3;
};
struct Medium { double air, haze, fog, all; };

class Scene {
public:
    Air a;
    Dir sun{0, 1, 0};

    void make() {
        edges_ = {0, 20, 40, 60, 80, 110, 140, 180, 230, 300, 400, 550, 750, 1000, 1400, 2000, 2800, 4000, 5600, 8000, 11000, 15000, 20000, 27000, 35000, 45000, 60000, 80000, a.top};
        for (std::size_t i = 0; i < kHeights; ++i) heights_[i] = a.top * std::pow(static_cast<double>(i) / (kHeights - 1), 3.0);
        for (std::size_t c = 0; c < 3; ++c) depth_[c].assign(kHeights * kCosines, 0.0);
        jage::jobs::Counter done;
        jage::jobs::parallel_for(jage::jobs::ParallelForDesc{"weather.sky_reference", "weather", kHeights, 10, [&](std::size_t b, std::size_t e) {
            for (std::size_t n = b * kCosines; n < e * kCosines; ++n) {
                const std::size_t i = n / kCosines, j = n % kCosines;
                const double mu = std::pow((static_cast<double>(j) + 0.5) / kCosines, 2.0), r = a.planet + heights_[i], length = to_top(r, mu);
                double before = 0;
                constexpr int kSteps = 600;
                for (int k = 1; k <= kSteps; ++k) {
                    const double end = length * std::pow(static_cast<double>(k) / kSteps, 3.0), h = height_at(r, mu, 0.5 * (before + end));
                    for (std::size_t c = 0; c < 3; ++c) depth_[c][n] += medium(h, c).all * (end - before);
                    before = end;
                }
            }
        }, &done, nullptr, false});
        jage::jobs::wait(done);
    }
    double to_top(double r, double mu) const { return -r * mu + std::sqrt(r * r * (mu * mu - 1) + (a.planet + a.top) * (a.planet + a.top)); }
    double height_at(double r, double mu, double s) const { return std::sqrt(r * r + s * s + 2 * r * mu * s) - a.planet; }
    static double tent(double h) { return std::max(0.0, 1 - std::fabs(h - 25000) / 15000); }
    Medium medium(double h, std::size_t c) const {
        const double air = a.rayleigh[c] * std::exp(-h / a.air_height), hazy = std::exp(-h / a.haze_height), fog = a.fog > 0 ? a.fog * std::exp(-h / a.fog_height) : 0;
        return {air, a.haze * hazy, fog * a.fog_albedo, air + a.haze_all * hazy + fog + a.ozone[c] * tent(h)};
    }
    // what is left of the sun's light at a point
    double lit(Dir p, std::size_t c) const {
        const double r = std::sqrt(dot(p, p)), mu = dot(p, sun) / r, h = r - a.planet;
        if (mu <= 0) return 0;
        const double x = std::cbrt(std::clamp(h / a.top, 0.0, 1.0)) * (kHeights - 1), y = std::clamp(std::sqrt(mu) * kCosines - 0.5, 0.0, kCosines - 1.000001);
        const std::size_t i = std::min(static_cast<std::size_t>(x), kHeights - 2), j = static_cast<std::size_t>(y);
        const double fx = std::clamp((h - heights_[i]) / (heights_[i + 1] - heights_[i]), 0.0, 1.0), fy = y - static_cast<double>(j);
        const auto row = [&](std::size_t n) { return depth_[c][n * kCosines + j] * (1 - fy) + depth_[c][n * kCosines + j + 1] * fy; };
        return std::exp(-(row(i) * (1 - fx) + row(i + 1) * fx));
    }
    static double air_phase(double c) { return 3 / (16 * kPi) * (1 + c * c); }
    double haze_phase(double c) const {
        const double d = 1 + a.g * a.g - 2 * a.g * c;
        return 3 / (8 * kPi) * (1 - a.g * a.g) / (2 + a.g * a.g) * (1 + c * c) / (d * std::sqrt(d));
    }
    static Dir turned(Dir w, double c, double phi) {
        const double s = std::sqrt(std::max(0.0, 1 - c * c));
        const Dir e = unit(std::fabs(w.y) < 0.9 ? Dir{w.z, 0, -w.x} : Dir{0, -w.z, w.y}), f = {w.y * e.z - w.z * e.y, w.z * e.x - w.x * e.z, w.x * e.y - w.y * e.x};
        return unit(w * c + e * (s * std::cos(phi)) + f * (s * std::sin(phi)));
    }
    double air_cosine(Random& q) const {
        for (;;) { const double c = 2 * q() - 1; if (2 * q() < 1 + c * c) return c; }
    }
    double haze_cosine(Random& q) const {
        for (;;) {
            const double t = (1 - a.g * a.g) / (1 - a.g + 2 * a.g * q()), c = std::clamp((1 + a.g * a.g - t * t) / (2 * a.g), -1.0, 1.0);
            if (2 * q() < 1 + c * c) return c;
        }
    }
    enum class End { Space, Air, Ground };
    // a free flight from p, shell by shell against each one's densest air
    End fly(Dir& p, Dir w, std::size_t c, Random& q) const {
        std::size_t k = 0;
        const double start = std::sqrt(dot(p, p)) - a.planet;
        while (k + 2 < edges_.size() && start >= edges_[k + 1]) ++k;
        for (;;) {
            const double r = std::sqrt(dot(p, p)), mu = dot(p, w) / r, low = a.planet + edges_[k], high = a.planet + edges_[k + 1], under = r * r * (mu * mu - 1) + low * low;
            double far = -r * mu + std::sqrt(std::max(0.0, r * r * (mu * mu - 1) + high * high));
            bool down = false;
            if (mu < 0 && under > 0 && -r * mu - std::sqrt(under) >= 0) { far = -r * mu - std::sqrt(under); down = true; }
            far = std::max(far, 0.0);
            const Medium m = medium(edges_[k], c);
            const double most = m.all - a.ozone[c] * tent(edges_[k]) + a.ozone[c] * tent(std::clamp(25000.0, edges_[k], edges_[k + 1]));
            for (double s = -std::log(q()) / most; s < far; s -= std::log(q()) / most)
                if (q() * most < medium(height_at(r, mu, s), c).all) { p = p + w * s; return End::Air; }
            p = p + w * far;
            if (down && k == 0) return End::Ground;
            if (!down && k + 2 == edges_.size()) return End::Space;
            k = down ? k - 1 : k + 1;
        }
    }
    // the light a point of the air (or of the ground) sends back along the way we came, w our direction there
    double sent(Dir p, Dir w, End at, std::size_t c, Random& q) const {
        double sum = 0, weight = 1;
        while (at != End::Space) {
            const Dir up = unit(p);
            if (at == End::Air) {
                const Medium m = medium(std::max(std::sqrt(dot(p, p)) - a.planet, 0.0), c);
                const double scattered = m.air + m.haze + m.fog, cosine = dot(w, sun);
                weight *= scattered / m.all;
                sum += weight * (m.air * air_phase(cosine) + (m.haze + m.fog) * haze_phase(cosine)) / scattered * lit(p, c);
                w = turned(w, q() * scattered < m.air ? air_cosine(q) : haze_cosine(q), 2 * kPi * q());
            } else {
                weight *= a.ground;
                sum += weight / kPi * std::max(0.0, dot(up, sun)) * lit(p, c);
                w = turned(up, std::sqrt(q()), 2 * kPi * q());
            }
            if (weight < 0.05) { if (q() > weight / 0.2) break; weight = 0.2; }
            at = fly(p, w, c, q);
        }
        return sum;
    }
    // luminance along w from height h per unit of the sun's light; the first scattering always lies on the ray
    struct Ray { double h; Dir w; std::array<std::vector<double>, 3> way, depth; bool meets = false; };
    Ray ray(double h, Dir w) const {
        Ray out{h, w, {}, {}, false};
        const double r = a.planet + h, under = r * r * (w.y * w.y - 1) + a.planet * a.planet;
        out.meets = w.y < 0 && under > 0;
        const double length = out.meets ? -r * w.y - std::sqrt(under) : to_top(r, w.y);
        constexpr int kSteps = 6000;
        for (std::size_t c = 0; c < 3; ++c) {
            out.way[c] = {0}; out.depth[c] = {0};
            for (int k = 1; k <= kSteps; ++k) {
                const double end = length * std::pow(static_cast<double>(k) / kSteps, 2.0), before = out.way[c].back();
                out.depth[c].push_back(out.depth[c].back() + medium(std::max(height_at(r, w.y, 0.5 * (before + end)), 0.0), c).all * (end - before));
                out.way[c].push_back(end);
            }
        }
        return out;
    }
    double look(const Ray& along, std::size_t c, Random& q) const {
        const Dir eye{0, a.planet + along.h, 0};
        const std::vector<double>&depth = along.depth[c], &way = along.way[c];
        const double whole = depth.back(), lost = 1 - std::exp(-whole), at = -std::log(1 - q() * lost);
        const auto i = std::clamp<std::size_t>(static_cast<std::size_t>(std::upper_bound(depth.begin(), depth.end(), at) - depth.begin()), 1, depth.size() - 1);
        const double s = way[i - 1] + (way[i] - way[i - 1]) * (at - depth[i - 1]) / std::max(depth[i] - depth[i - 1], 1e-300);
        const double air = lost * sent(eye + along.w * s, along.w, End::Air, c, q);
        return along.meets ? air + std::exp(-whole) * sent(unit(eye + along.w * way.back()) * a.planet, along.w, End::Ground, c, q) : air;
    }
    // light on a level face at height h from above (side 1) or below (-1), without the sun's own beam
    double onto(double h, double side, std::size_t c, Random& q) const {
        Dir p{0, a.planet + h, 0};
        const Dir w = turned({0, side, 0}, std::sqrt(q()), 2 * kPi * q());
        const End at = fly(p, w, c, q);
        return kPi * sent(p, w, at, c, q);
    }

private:
    static constexpr std::size_t kHeights = 700, kCosines = 300;
    std::vector<double> edges_;
    std::array<double, kHeights> heights_{};
    std::array<std::vector<double>, 3> depth_;  // to space towards the sun, by height and its local cosine
};

struct Figure { double value, noise; };
Figure mean(int paths, const std::function<double(std::size_t, Random&)>& one) {
    constexpr std::array<double, 3> kWeight{0.2126, 0.7152, 0.0722};
    constexpr std::size_t kParts = 8;  // the seeds and the sum go by the part, so the figure does not depend on the machine
    double value = 0, noise = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        std::array<double, kParts> sum{}, square{};
        const int each = paths / static_cast<int>(kParts);
        jage::jobs::Counter done;
        jage::jobs::parallel_for(jage::jobs::ParallelForDesc{"weather.sky_reference", "weather", kParts, 1, [&](std::size_t b, std::size_t e) {
            for (std::size_t t = b; t < e; ++t) {
                Random q(1000003ull * (t + 1) + 7919ull * (c + 1));
                for (int i = 0; i < each; ++i) { const double v = one(c, q); sum[t] += v; square[t] += v * v; }
            }
        }, &done, nullptr, false});
        jage::jobs::wait(done);
        double s = 0, s2 = 0;
        for (std::size_t t = 0; t < kParts; ++t) { s += sum[t]; s2 += square[t]; }
        const double n = static_cast<double>(each) * kParts, m = s / n;
        value += kWeight[c] * m;
        noise += kWeight[c] * kWeight[c] * std::max(0.0, s2 / n - m * m) / n;
    }
    return {value, std::sqrt(noise)};
}
}  // namespace

int main(int argc, char** argv) {
    jage::jobs::start(0);
    // the untouched Sky under a clear Weather; `check` 1 runs the energy check alone
    std::map<std::string, double> v{{"haze", 0.0002}, {"g", 0.8}, {"fog", 0}, {"fog_height", 80}, {"fog_albedo", 0.99}, {"ground", 0.3}, {"sun", 45}, {"eye", 2}, {"up", 1}, {"lux", 110000}, {"paths", 200000}, {"check", 0}};
    for (int i = 1; i < argc; ++i) {
        const std::string word = argv[i];
        const std::size_t at = word.find('=');
        if (at == std::string::npos || v.count(word.substr(0, at)) == 0) { std::fprintf(stderr, "sky_reference: %s is none of its names\n", word.c_str()); return 2; }
        v[word.substr(0, at)] = std::strtod(word.c_str() + at + 1, nullptr);
    }
    Scene s;
    s.a.haze = 3.996e-6 + v["haze"]; s.a.haze_all = 3.996e-6 + 4.4e-6 + v["haze"];
    s.a.g = v["g"]; s.a.fog = v["fog"]; s.a.fog_height = v["fog_height"]; s.a.fog_albedo = v["fog_albedo"]; s.a.ground = v["ground"];
    s.sun = {std::cos(v["sun"] * kDegree), std::sin(v["sun"] * kDegree), 0};
    const int paths = static_cast<int>(v["paths"]);
    const double lux = v["lux"];
    if (v["check"] > 0) {
        // nothing is taken and the planet is as good as flat: what leaves is what comes in
        s.a.haze = s.a.haze_all; s.a.fog_albedo = 1; s.a.ground = 1; s.a.ozone = {0, 0, 0}; s.a.planet *= 1000;
        s.make();
        const Figure up = mean(paths, [&](std::size_t c, Random& q) { return s.onto(99000, -1, c, q); });
        const double in = s.sun.y;
        std::printf("comes in %.1f lx, leaves %.1f +- %.1f lx\n", lux * in, lux * up.value, lux * up.noise);
        return std::fabs(up.value - in) < 4 * up.noise + 0.002 * in ? 0 : 1;
    }
    s.make();
    for (const int azimuth : {0, 30, 60, 90, 120, 150, 180}) {
        const double e = v["up"] * kDegree, z = azimuth * kDegree;
        const Scene::Ray ray = s.ray(v["eye"], {std::cos(e) * std::cos(z), std::sin(e), std::cos(e) * std::sin(z)});
        const Figure l = mean(paths, [&](std::size_t c, Random& q) { return s.look(ray, c, q); });
        std::printf("%g degrees up, %d from the sun: %.1f +- %.1f cd/m2\n", v["up"], azimuth, lux * l.value, lux * l.noise);
    }
    const Scene::Ray zenith = s.ray(v["eye"], {0, 1, 0});
    const Figure over = mean(paths, [&](std::size_t c, Random& q) { return s.look(zenith, c, q); }), sky = mean(paths, [&](std::size_t c, Random& q) { return s.onto(0.01, 1, c, q); });
    std::printf("zenith: %.1f +- %.1f cd/m2\nthe sky's light on the ground: %.1f +- %.1f lx\n", lux * over.value, lux * over.noise, lux * sky.value, lux * sky.noise);
    return 0;
}
