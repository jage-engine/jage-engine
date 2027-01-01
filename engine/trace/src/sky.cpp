// How much of the sky a place sees.
// source: duff2017, own, manual 62 "Sky visibility"
#include "jage/trace/sky.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"

namespace jage::trace {
namespace {
constexpr double kTwoPi = 6.283185307179586;

// Two numbers of [0, 1) from a place alone.
std::array<double, 2> numbers_of(Vec3 p) noexcept {
    const auto bits = [](double v) { return std::bit_cast<std::uint64_t>(v == 0 ? 0.0 : v); };
    core::Rng rng = core::Rng::stream(bits(p.x), "trace.sky", bits(p.y), bits(p.z));
    const double a = rng.uniform();
    return {a, rng.uniform()};
}
}  // namespace

SkyRays::SkyRays(std::uint32_t rays) {
    turns_.resize(std::max(rays, 1u));
    for (std::size_t i = 0; i < turns_.size(); ++i) {
        const double turn = static_cast<double>(i) * 0.6180339887498949;
        core::detmath::sincos(kTwoPi * (turn - std::floor(turn)), turns_[i][1], turns_[i][0]);
    }
}

SkyLight sky_at(const Scene& scene, const Receiver& receiver, const SkySettings& settings, const SkyRays& rays) {
    const Vec3 n = receiver.normal;
    const bool probe = n.x == 0 && n.y == 0 && n.z == 0;
    const auto [offset, angle] = numbers_of(receiver.at);
    double s0 = 0, c0 = 1;
    core::detmath::sincos(kTwoPi * angle, s0, c0);
    // a frame about the normal (Duff et al. 2017)
    const double sign = n.z >= 0 ? 1.0 : -1.0, a = probe ? 0 : -1.0 / (sign + n.z), b = n.x * n.y * a;
    const Vec3 side{1 + sign * n.x * n.x * a, sign * b, -sign * n.x}, up{b, sign + n.y * n.y * a, -n.y};
    const Vec3 from = receiver.at + n * settings.lift;
    const double count = static_cast<double>(rays.turns().size());
    double seen = 0, flat = 0;
    Vec3 toward;
    std::uint64_t backs = 0;
    for (std::size_t i = 0; i < rays.turns().size(); ++i) {
        const double s = (static_cast<double>(i) + offset) / count, z = probe ? 1 - 2 * s : s, r = std::sqrt(std::max(0.0, 1 - z * z));
        const auto [c1, s1] = rays.turns()[i];
        const double x = r * (c0 * c1 - s0 * s1), y = r * (s0 * c1 + c0 * s1);
        const Vec3 d = probe ? Vec3{x, y, z} : side * x + up * y + n * z;
        Light light{};
        if (probe) {
            Hit hit;
            if (scene.nearest_solid(from, d, settings.reach, hit, light)) { light = {}; backs += hit.at.front ? 0u : 1u; }
        } else light = scene.passes(from, d, settings.reach);
        const double part = 0.2126 * static_cast<double>(light[0]) + 0.7152 * static_cast<double>(light[1]) + 0.0722 * static_cast<double>(light[2]);
        if (!(part > 0)) continue;
        seen += part;
        flat += part * z;
        toward = toward + d * part;
    }
    SkyLight out;
    out.open = static_cast<float>(std::min(1.0, probe ? seen / count : 2 * flat / count));
    if (seen > 0) out.toward = {static_cast<float>(toward.x / seen), static_cast<float>(toward.y / seen), static_cast<float>(toward.z / seen)};
    out.back = static_cast<float>(static_cast<double>(backs) / count);
    return out;
}

void trace_sky(const Scene& scene, std::span<const Receiver> receivers, const SkySettings& settings, std::span<SkyLight> out, jobs::Counter& done) {
    const auto rays = std::make_shared<const SkyRays>(settings.rays);
    const std::size_t count = std::min(receivers.size(), out.size());
    constexpr std::size_t kBatch = 16;
    for (std::size_t from = 0; from < count; from += kBatch) {
        jobs::JobDesc job;
        job.name = "trace.sky";
        job.subsystem = "trace";
        job.background = true;
        job.signal = &done;
        job.fn = [&scene, receivers, settings, out, rays, from, to = std::min(count, from + kBatch)] {
            for (std::size_t i = from; i < to; ++i) out[i] = sky_at(scene, receivers[i], settings, *rays);
        };
        jobs::run(std::move(job));
    }
}

}  // namespace jage::trace
