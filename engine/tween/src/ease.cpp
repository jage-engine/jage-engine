#include "jage/tween/ease.hpp"

#include "hermite.hpp"

#include <cmath>
#include <cstring>

#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"

// No fused multiply-adds: the table and every evaluation round each operation on its own, the same bits on every compiler.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::tween {
namespace {

namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979311600e+00;
constexpr double kLn2 = 6.93147180559945286227e-01;
constexpr double kBack = 1.70158;
constexpr double kBackInOut = kBack * 1.525;
constexpr double kElastic = 2.0 * kPi / 3.0;
constexpr double kElasticInOut = 2.0 * kPi / 4.5;
constexpr double kBounceN = 7.5625;
constexpr double kBounceD = 2.75;

constexpr std::string_view kNames[kEaseCount] = {
    "Linear",
    "InSine", "OutSine", "InOutSine",
    "InQuad", "OutQuad", "InOutQuad",
    "InCubic", "OutCubic", "InOutCubic",
    "InQuart", "OutQuart", "InOutQuart",
    "InQuint", "OutQuint", "InOutQuint",
    "InExpo", "OutExpo", "InOutExpo",
    "InCirc", "OutCirc", "InOutCirc",
    "InBack", "OutBack", "InOutBack",
    "InElastic", "OutElastic", "InOutElastic",
    "InBounce", "OutBounce", "InOutBounce",
};

double pow2(double x) noexcept { return dm::exp(x * kLn2); }
double ipow(double x, int n) noexcept {
    double r = 1;
    for (int i = 0; i < n; ++i) r = r * x;
    return r;
}

double bounce_out(double t) noexcept {
    if (t < 1.0 / kBounceD) return kBounceN * t * t;
    if (t < 2.0 / kBounceD) { const double u = t - 1.5 / kBounceD; return kBounceN * u * u + 0.75; }
    if (t < 2.5 / kBounceD) { const double u = t - 2.25 / kBounceD; return kBounceN * u * u + 0.9375; }
    const double u = t - 2.625 / kBounceD;
    return kBounceN * u * u + 0.984375;
}
double bounce_out_slope(double t) noexcept {
    if (t < 1.0 / kBounceD) return 2.0 * kBounceN * t;
    if (t < 2.0 / kBounceD) return 2.0 * kBounceN * (t - 1.5 / kBounceD);
    if (t < 2.5 / kBounceD) return 2.0 * kBounceN * (t - 2.25 / kBounceD);
    return 2.0 * kBounceN * (t - 2.625 / kBounceD);
}
// sqrt of a share that rounding may push below 0
double root(double x) noexcept { return x > 0 ? std::sqrt(x) : 0.0; }
// a / b where b is a root that reaches 0 at a circle's end: no slope there
double ratio(double a, double b) noexcept { return b > 0 ? a / b : 0.0; }

// The closed form inside (0, 1), without the endpoint cases of Expo and Elastic (the table's samples are its limits there).
double interior(Ease e, double t) noexcept {
    const int p = static_cast<int>(e) <= static_cast<int>(Ease::InOutQuint) ? (static_cast<int>(e) - 1) / 3 + 1 : 0;  // 2 Quad .. 5 Quint
    switch (e) {
        case Ease::Linear: return t;
        case Ease::InSine: return 1.0 - dm::cos(t * kPi / 2.0);
        case Ease::OutSine: return dm::sin(t * kPi / 2.0);
        case Ease::InOutSine: return (1.0 - dm::cos(kPi * t)) / 2.0;
        case Ease::InQuad: case Ease::InCubic: case Ease::InQuart: case Ease::InQuint: return ipow(t, p);
        case Ease::OutQuad: case Ease::OutCubic: case Ease::OutQuart: case Ease::OutQuint: return 1.0 - ipow(1.0 - t, p);
        case Ease::InOutQuad: case Ease::InOutCubic: case Ease::InOutQuart: case Ease::InOutQuint:
            return t < 0.5 ? ipow(2.0, p - 1) * ipow(t, p) : 1.0 - ipow(2.0 - 2.0 * t, p) / 2.0;
        case Ease::InExpo: return pow2(10.0 * t - 10.0);
        case Ease::OutExpo: return 1.0 - pow2(-10.0 * t);
        case Ease::InOutExpo: return t < 0.5 ? pow2(20.0 * t - 10.0) / 2.0 : (2.0 - pow2(-20.0 * t + 10.0)) / 2.0;
        case Ease::InCirc: return 1.0 - root(1.0 - t * t);
        case Ease::OutCirc: return root(1.0 - (t - 1.0) * (t - 1.0));
        case Ease::InOutCirc: return t < 0.5 ? (1.0 - root(1.0 - 4.0 * t * t)) / 2.0 : (root(1.0 - (2.0 - 2.0 * t) * (2.0 - 2.0 * t)) + 1.0) / 2.0;
        case Ease::InBack: return (kBack + 1.0) * t * t * t - kBack * t * t;
        case Ease::OutBack: { const double u = t - 1.0; return 1.0 + (kBack + 1.0) * u * u * u + kBack * u * u; }
        case Ease::InOutBack: {
            if (t < 0.5) { const double s = 2.0 * t; return s * s * ((kBackInOut + 1.0) * s - kBackInOut) / 2.0; }
            const double s = 2.0 * t - 2.0;
            return (s * s * ((kBackInOut + 1.0) * s + kBackInOut) + 2.0) / 2.0;
        }
        case Ease::InElastic: return -pow2(10.0 * t - 10.0) * dm::sin((10.0 * t - 10.75) * kElastic);
        case Ease::OutElastic: return pow2(-10.0 * t) * dm::sin((10.0 * t - 0.75) * kElastic) + 1.0;
        case Ease::InOutElastic: {
            const double g = dm::sin((20.0 * t - 11.125) * kElasticInOut);
            return t < 0.5 ? -(pow2(20.0 * t - 10.0) * g) / 2.0 : pow2(-20.0 * t + 10.0) * g / 2.0 + 1.0;
        }
        case Ease::InBounce: return 1.0 - bounce_out(1.0 - t);
        case Ease::OutBounce: return bounce_out(t);
        case Ease::InOutBounce: return t < 0.5 ? (1.0 - bounce_out(1.0 - 2.0 * t)) / 2.0 : (1.0 + bounce_out(2.0 * t - 1.0)) / 2.0;
    }
    return t;
}

// d/dt of `interior`; the sample at a node of a piecewise ease is the right-hand slope, which equals the left one where tabled.
double slope(Ease e, double t) noexcept {
    const int p = static_cast<int>(e) <= static_cast<int>(Ease::InOutQuint) ? (static_cast<int>(e) - 1) / 3 + 1 : 0;
    switch (e) {
        case Ease::Linear: return 1.0;
        case Ease::InSine: return kPi / 2.0 * dm::sin(t * kPi / 2.0);
        case Ease::OutSine: return kPi / 2.0 * dm::cos(t * kPi / 2.0);
        case Ease::InOutSine: return kPi / 2.0 * dm::sin(kPi * t);
        case Ease::InQuad: case Ease::InCubic: case Ease::InQuart: case Ease::InQuint: return static_cast<double>(p) * ipow(t, p - 1);
        case Ease::OutQuad: case Ease::OutCubic: case Ease::OutQuart: case Ease::OutQuint: return static_cast<double>(p) * ipow(1.0 - t, p - 1);
        case Ease::InOutQuad: case Ease::InOutCubic: case Ease::InOutQuart: case Ease::InOutQuint:
            return t < 0.5 ? static_cast<double>(p) * ipow(2.0, p - 1) * ipow(t, p - 1) : static_cast<double>(p) * ipow(2.0 - 2.0 * t, p - 1);
        case Ease::InExpo: return 10.0 * kLn2 * pow2(10.0 * t - 10.0);
        case Ease::OutExpo: return 10.0 * kLn2 * pow2(-10.0 * t);
        case Ease::InOutExpo: return t < 0.5 ? 10.0 * kLn2 * pow2(20.0 * t - 10.0) : 10.0 * kLn2 * pow2(-20.0 * t + 10.0);
        case Ease::InCirc: return ratio(t, root(1.0 - t * t));
        case Ease::OutCirc: return ratio(1.0 - t, root(1.0 - (t - 1.0) * (t - 1.0)));
        case Ease::InOutCirc: return t < 0.5 ? ratio(2.0 * t, root(1.0 - 4.0 * t * t)) : ratio(2.0 - 2.0 * t, root(1.0 - (2.0 - 2.0 * t) * (2.0 - 2.0 * t)));
        case Ease::InBack: return 3.0 * (kBack + 1.0) * t * t - 2.0 * kBack * t;
        case Ease::OutBack: { const double u = t - 1.0; return 3.0 * (kBack + 1.0) * u * u + 2.0 * kBack * u; }
        case Ease::InOutBack: {
            if (t < 0.5) { const double s = 2.0 * t; return 3.0 * (kBackInOut + 1.0) * s * s - 2.0 * kBackInOut * s; }
            const double s = 2.0 * t - 2.0;
            return 3.0 * (kBackInOut + 1.0) * s * s + 2.0 * kBackInOut * s;
        }
        case Ease::InElastic: {
            const double a = (10.0 * t - 10.75) * kElastic, k = pow2(10.0 * t - 10.0);
            double s = 0, c = 0;
            dm::sincos(a, s, c);
            return -(10.0 * kLn2 * k * s + k * c * 10.0 * kElastic);
        }
        case Ease::OutElastic: {
            const double b = (10.0 * t - 0.75) * kElastic, k = pow2(-10.0 * t);
            double s = 0, c = 0;
            dm::sincos(b, s, c);
            return -10.0 * kLn2 * k * s + k * c * 10.0 * kElastic;
        }
        case Ease::InOutElastic: {
            const double g = (20.0 * t - 11.125) * kElasticInOut;
            double s = 0, c = 0;
            dm::sincos(g, s, c);
            if (t < 0.5) { const double k = pow2(20.0 * t - 10.0); return -(20.0 * kLn2 * k * s + k * c * 20.0 * kElasticInOut) / 2.0; }
            const double k = pow2(-20.0 * t + 10.0);
            return (-20.0 * kLn2 * k * s + k * c * 20.0 * kElasticInOut) / 2.0;
        }
        case Ease::InBounce: return bounce_out_slope(1.0 - t);
        case Ease::OutBounce: return bounce_out_slope(t);
        case Ease::InOutBounce: return t < 0.5 ? bounce_out_slope(1.0 - 2.0 * t) : bounce_out_slope(2.0 * t - 1.0);
    }
    return 1.0;
}

struct Tables {
    std::array<EaseTable, kEaseCount> tables{};
    std::uint64_t digest = 0;
    Tables() noexcept {
        for (std::uint16_t e = 0; e < kEaseCount; ++e)
            for (std::uint32_t i = 0; i <= kEaseSegments; ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(kEaseSegments);
                tables[e][i].value = static_cast<float>(interior(static_cast<Ease>(e), t));
                tables[e][i].slope = static_cast<float>(slope(static_cast<Ease>(e), t) / static_cast<double>(kEaseSegments));
            }
        digest = core::xxh64(tables.data(), sizeof(tables));
    }
};
const Tables& built() noexcept {
    static const Tables t;
    return t;
}

}  // namespace

std::string_view ease_name(Ease e) noexcept {
    const auto i = static_cast<std::uint16_t>(e);
    return i < kEaseCount ? kNames[i] : std::string_view("Linear");
}

bool parse_ease(std::string_view name, Ease& out) noexcept {
    for (std::uint16_t i = 0; i < kEaseCount; ++i)
        if (kNames[i] == name) { out = static_cast<Ease>(i); return true; }
    return false;
}

std::span<const EaseTable, kEaseCount> ease_tables() noexcept { return built().tables; }

std::uint64_t ease_table_digest() noexcept { return built().digest; }

float evaluate(Ease e, double t) noexcept {
    if (!(t > 0)) return 0.0f;
    if (t >= 1) return 1.0f;
    const auto i = static_cast<std::uint16_t>(e);
    if (i == 0 || i >= kEaseCount) return static_cast<float>(t);
    if (ease_is_closed_form(e)) return static_cast<float>(interior(e, t));
    return detail::ease_hermite(built().tables[i], static_cast<float>(t));
}

double reference(Ease e, double t) noexcept {
    if (!(t > 0)) return 0.0;
    if (t >= 1) return 1.0;
    return interior(e, t);
}

std::uint64_t evaluation_digest(Ease e, std::uint32_t samples) noexcept {
    constexpr std::uint32_t kBlock = 1024;
    float block[kBlock];
    std::uint64_t h = 0;
    for (std::uint32_t first = 0; first < samples; first += kBlock) {
        const std::uint32_t n = samples - first < kBlock ? samples - first : kBlock;
        for (std::uint32_t i = 0; i < n; ++i) block[i] = evaluate(e, static_cast<double>(first + i) / static_cast<double>(samples));
        h = core::xxh64(block, sizeof(float) * n, h);
    }
    return h;
}

}  // namespace jage::tween
