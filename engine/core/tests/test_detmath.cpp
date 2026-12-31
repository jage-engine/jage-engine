#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

#include "jage/core/detmath.hpp"
#include "jage/test/test.hpp"

namespace dm = jage::core::detmath;

namespace {
constexpr double kInf = std::numeric_limits<double>::infinity(), kNan = std::numeric_limits<double>::quiet_NaN();
std::uint64_t bits(double v) { return std::bit_cast<std::uint64_t>(v); }
}  // namespace

JAGE_TEST(detmath, agrees_with_the_platform_libm_within_a_few_ulps) {
    double worst = 0;
    for (int i = -20000; i <= 20000; ++i) {
        const double x = static_cast<double>(i) * 0.0173;  // about +-346 rad
        worst = std::max({worst, std::fabs(dm::sin(x) - std::sin(x)), std::fabs(dm::cos(x) - std::cos(x))});
    }
    for (int i = -2000; i <= 2000; ++i) {
        const double x = static_cast<double>(i) * 0.00077;  // |x| < 1.54, away from the pole of tan
        worst = std::max({worst, std::fabs(dm::tan(x) - std::tan(x)) / std::max(1.0, std::fabs(std::tan(x))), std::fabs(dm::atan(x * 40) - std::atan(x * 40))});
        const double a = static_cast<double>(i) / 2000.0;
        worst = std::max(worst, std::fabs(dm::acos(a) - std::acos(a)));
    }
    for (int i = -50; i <= 50; ++i) for (int j = -50; j <= 50; ++j) {
        if (i == 0 && j == 0) continue;
        worst = std::max(worst, std::fabs(dm::atan2(i * 0.37, j * 0.91) - std::atan2(i * 0.37, j * 0.91)));
    }
    std::printf("detmath worst difference to libm: %.3g\n", worst);
    JAGE_CHECK(worst < 1e-15);
}

JAGE_TEST(detmath, special_values_and_quadrants) {
    JAGE_CHECK(dm::sin(0) == 0 && dm::cos(0) == 1 && dm::atan2(0, 1) == 0 && dm::acos(1) == 0);
    JAGE_CHECK(std::fabs(dm::atan2(1, 0) - 1.5707963267948966) < 1e-16 && std::fabs(dm::atan2(-1, 0) + 1.5707963267948966) < 1e-16);
    JAGE_CHECK(std::fabs(dm::atan2(0, -1) - 3.141592653589793) < 1e-15 && std::fabs(dm::atan2(-1, -1) + 2.356194490192345) < 1e-15);
    JAGE_CHECK(std::fabs(dm::acos(-1) - 3.141592653589793) < 1e-15 && std::fabs(dm::acos(0) - 1.5707963267948966) < 1e-15);
    JAGE_CHECK(std::fabs(dm::sin(3.141592653589793 / 6) - 0.5) < 2e-16 && std::fabs(dm::cos(3.141592653589793 / 3) - 0.5) < 2e-16);
    JAGE_CHECK(std::fabs(dm::atan(kInf) - 1.5707963267948966) < 1e-15);
    JAGE_CHECK(dm::sin(kInf) == 0 && dm::cos(kNan) == 0 && dm::acos(2) == 0 && dm::atan2(kNan, 1) == 0);
}

// The bits of a few results are pinned: the same on Apple arm64 and Linux x86-64, because only IEEE add, multiply, divide and
// square root are involved and contraction is off.
JAGE_TEST(detmath, results_are_pinned_bit_for_bit) {
    JAGE_CHECK(bits(dm::sin(1.0)) == 0x3feaed548f090ceeULL && bits(dm::cos(1.0)) == 0x3fe14a280fb5068cULL && bits(dm::tan(0.5)) == 0x3fe17b4f5bf3474aULL);
    JAGE_CHECK(bits(dm::atan2(1.0, 2.0)) == 0x3fddac670561bb4fULL && bits(dm::acos(0.3)) == 0x3ff441f5ecbeef58ULL);
    JAGE_CHECK(bits(dm::sin(12345.678)) == 0xbfe687d5890974a5ULL && bits(dm::cos(-7.5)) == 0x3fd62f45e66f5c2fULL);
}

JAGE_TEST(detmath, huge_arguments_reduce_exactly) {
    // beyond the three-part pi/2 the reduction is exact: results stay in [-1, 1] and agree with a correctly rounded libm
    for (const double x : {1.0e6, 1.0e7, 3.0e9, 1.0e15, 9007199254740993.0, 1.0e22, 1.7e36, 1.0e100, 1.0e300, 1.7e308, -1.0e22, -1.7e36, -1.0e300}) {
        const double s = dm::sin(x), c = dm::cos(x);
        JAGE_CHECK(s >= -1 && s <= 1 && c >= -1 && c <= 1);
        JAGE_CHECK(std::fabs(s - std::sin(x)) < 2e-16 * 4 && std::fabs(c - std::cos(x)) < 2e-16 * 4);
        JAGE_CHECK(std::fabs(s * s + c * c - 1) < 1e-15);
    }
    JAGE_CHECK(std::fabs(dm::sin(1.0e22) + 0.8522008497671888) < 1e-15 && std::fabs(dm::cos(1.0e22) - 0.5232147853951389) < 1e-15);  // the classic reduction test
    JAGE_CHECK(dm::sin(-1.7e36) == -dm::sin(1.7e36) && dm::cos(-1.7e36) == dm::cos(1.7e36));
    JAGE_CHECK(bits(dm::sin(1.0e22)) == 0xbfeb453ab76bf397ULL && bits(dm::sin(1.7e36)) == 0xbfefdd53eaf4c6edULL && bits(dm::cos(1.0e300)) == 0xbfe2699022adc4c1ULL);
}

// The hash of sin and cos over arguments from 2^20 to 2^1023, most of them in the range of a water epoch (omega times seconds up to 1e8).
JAGE_TEST(detmath, the_exact_reduction_is_pinned_over_a_sweep_of_large_arguments) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL, hash = 0xcbf29ce484222325ULL;
    const auto next = [&state] { state ^= state >> 12; state ^= state << 25; state ^= state >> 27; return state * 0x2545F4914F6CDD1DULL; };
    const auto mix = [&hash](double v) { hash = (hash ^ bits(v)) * 0x100000001b3ULL; };
    for (int i = 0; i < 900; ++i) {
        const std::uint64_t r = next();
        const int exponent = i < 700 ? 20 + static_cast<int>(r % 8) : 20 + static_cast<int>(r % 1004);
        const double x = std::ldexp(1.0 + static_cast<double>(next() >> 11) * 0x1p-53, exponent);
        mix(dm::sin(x)); mix(dm::cos(x));
        if (i % 4 == 0) { mix(dm::sin(-x)); mix(dm::cos(-x)); }
    }
    for (std::int64_t k = 1000000; k < 1000000 + 120; ++k) {  // whole numbers around 1e8
        const double x = std::nearbyint(static_cast<double>(k) * 1.5707963267948966 * 64.0);
        mix(dm::sin(x)); mix(dm::cos(x));
    }
    std::printf("detmath large-argument hash: 0x%016llx\n", static_cast<unsigned long long>(hash));
    JAGE_CHECK(hash == 0x5d78bcbf168404f8ULL);
}

JAGE_TEST(detmath, atan2_follows_fdlibm_for_zeros_and_infinities) {
    const double pi = 3.141592653589793;
    JAGE_CHECK(dm::atan2(-0.0, -1) == -pi && dm::atan2(0.0, -1) == pi && dm::atan2(0.0, -0.0) == pi && dm::atan2(-0.0, -0.0) == -pi);
    JAGE_CHECK(dm::atan2(0.0, 1) == 0 && !std::signbit(dm::atan2(0.0, 1)) && std::signbit(dm::atan2(-0.0, 1)) && dm::atan2(0.0, 0.0) == 0);
    JAGE_CHECK(std::fabs(dm::atan2(kInf, kInf) - pi / 4) < 1e-16 && std::fabs(dm::atan2(-kInf, kInf) + pi / 4) < 1e-16);
    JAGE_CHECK(std::fabs(dm::atan2(kInf, -kInf) - 3 * pi / 4) < 1e-15 && std::fabs(dm::atan2(-kInf, -kInf) + 3 * pi / 4) < 1e-15);
    JAGE_CHECK(dm::atan2(1, kInf) == 0 && dm::atan2(1, -kInf) == pi && dm::atan2(-1, -kInf) == -pi);
    JAGE_CHECK(std::fabs(dm::atan2(kInf, 5) - pi / 2) < 1e-16 && std::fabs(dm::atan2(-kInf, -5) + pi / 2) < 1e-16);
    JAGE_CHECK(bits(dm::atan2(-0.0, -1)) == bits(-pi) && bits(dm::atan2(kInf, -kInf)) == bits(2.356194490192345));
}

// ---- exp, log, pow and cbrt
JAGE_TEST(detmath, powers_and_logarithms_agree_with_the_platform_libm) {
    double worst = 0;
    auto rel = [](double a, double b) { return std::fabs(a - b) / std::max(1e-300, std::fabs(b)); };
    for (int i = -7000; i <= 7000; ++i) {
        const double x = static_cast<double>(i) * 0.1;  // -700 .. 700
        worst = std::max(worst, rel(dm::exp(x), std::exp(x)));
    }
    for (int i = 1; i <= 20000; ++i) {
        const double x = static_cast<double>(i) * 0.0173;
        worst = std::max(worst, std::fabs(dm::log(x) - std::log(x)) / std::max(1.0, std::fabs(std::log(x))));
        worst = std::max(worst, rel(dm::cbrt(x), std::cbrt(x)));
        worst = std::max(worst, rel(dm::cbrt(-x), std::cbrt(-x)));
        const double u = static_cast<double>(i) / 20000.0;  // the sRGB transfer function exponents
        worst = std::max({worst, rel(dm::pow(u, 2.4), std::pow(u, 2.4)), rel(dm::pow(u, 1.0 / 2.4), std::pow(u, 1.0 / 2.4)), rel(dm::pow(u, 563.0 / 256.0), std::pow(u, 563.0 / 256.0))});
    }
    std::printf("detmath worst relative difference of exp, log, pow, cbrt: %.3g\n", worst);
    JAGE_CHECK(worst < 1e-14);
    // tiny and huge magnitudes
    JAGE_CHECK(rel(dm::log(1e-300), std::log(1e-300)) < 1e-14 && rel(dm::log(1e300), std::log(1e300)) < 1e-14 && rel(dm::cbrt(1e-300), std::cbrt(1e-300)) < 1e-14 && rel(dm::cbrt(8e300), std::cbrt(8e300)) < 1e-14);
}

JAGE_TEST(detmath, powers_and_logarithms_special_values) {
    JAGE_CHECK(dm::exp(0) == 1 && dm::exp(710) == kInf && dm::exp(-746) == 0 && dm::exp(kNan) == 0 && dm::exp(kInf) == kInf && dm::exp(-kInf) == 0);
    JAGE_CHECK(dm::log(1) == 0 && dm::log(0) == 0 && dm::log(-1) == 0 && dm::log(kNan) == 0 && dm::log(kInf) == kInf);
    JAGE_CHECK(dm::pow(5, 0) == 1 && dm::pow(0, 3) == 0 && dm::pow(0, -1) == kInf && dm::pow(-2, 3) == -8 && dm::pow(-2, 4) == 16 && dm::pow(-2, 0.5) == 0);
    JAGE_CHECK(dm::pow(2, 10) == 1024 && dm::pow(10, -2) == 0.01 && dm::pow(kNan, 2) == 0 && dm::pow(2, kNan) == 0 && dm::pow(kInf, 2) == kInf && dm::pow(kInf, -2) == 0);
    JAGE_CHECK(dm::pow(2, kInf) == kInf && dm::pow(2, -kInf) == 0 && dm::pow(0.5, kInf) == 0 && dm::pow(0.5, -kInf) == kInf && dm::pow(1, kInf) == 0 && dm::pow(-kInf, 3) == -kInf && dm::pow(-kInf, 2) == kInf);
    JAGE_CHECK(dm::pow(1, 1e300) == 1 && dm::pow(1.5, 1e300) == kInf && dm::pow(1.5, -1e300) == 0 && dm::pow(0.5, 1e300) == 0 && dm::pow(1e300, 1e-300) == 1 && dm::pow(10, 400) == kInf && dm::pow(10, -400) == 0);
    JAGE_CHECK(dm::pow(5e-324, 1) == 5e-324 && dm::pow(5e-324, 0.5) == 0x1p-537 && dm::pow(-0x1.fffffffffffffp1023, 1) == -0x1.fffffffffffffp1023 && dm::pow(2, -1075) == 0 && dm::pow(2, 1024) == kInf);
    JAGE_CHECK(dm::cbrt(0) == 0 && dm::cbrt(27) > 2.9999999999 && dm::cbrt(27) < 3.0000000001 && dm::cbrt(-27) < -2.9999999999 && dm::cbrt(kNan) == 0 && dm::cbrt(kInf) == kInf);
    JAGE_CHECK(std::fabs(dm::cbrt(-8) + 2) < 1e-15 && std::fabs(dm::cbrt(0.125) - 0.5) < 1e-16);
}

JAGE_TEST(detmath, pow_answers_unlike_c_where_the_manual_says_so) {
    JAGE_CHECK(bits(dm::pow(-0.0, 3)) == 0 && dm::pow(-0.0, -3) == kInf);  // C: -0 and -inf
    JAGE_CHECK(bits(dm::pow(kNan, 0)) == 0 && bits(dm::pow(1, kNan)) == 0);  // C: 1
    JAGE_CHECK(bits(dm::pow(1, kInf)) == 0 && bits(dm::pow(1, -kInf)) == 0 && bits(dm::pow(-1, kInf)) == 0 && bits(dm::pow(-1, -kInf)) == 0);  // C: 1
    JAGE_CHECK(bits(dm::pow(-kInf, 0.5)) == 0);  // C: +inf
    JAGE_CHECK(bits(dm::pow(-2, 0.5)) == 0 && bits(dm::pow(-2, kInf)) == 0);  // C: NaN and +inf
}

JAGE_TEST(detmath, powers_and_logarithms_are_pinned_bit_for_bit) {
    JAGE_CHECK(bits(dm::exp(1.0)) == 0x4005bf0a8b14576aULL && bits(dm::log(10.0)) == 0x40026bb1bbb55516ULL);
    JAGE_CHECK(bits(dm::pow(0.5, 2.4)) == 0x3fc8406003b2ae5dULL && bits(dm::cbrt(0.3)) == 0x3fe56bfea66ef78dULL);
}

// Bug: pow(5, 2) was 24.999999999999996, so a cast to int gave 24.
JAGE_TEST(detmath, a_power_a_double_holds_is_that_power) {
    std::uint32_t cases = 0, off = 0;
    for (std::uint32_t x = 1; x <= 1000; ++x) {
        std::uint64_t whole = 1;
        for (int n = 1; n <= 9 && whole <= (std::uint64_t{1} << 53) / x; ++n) {
            whole *= x;
            ++cases;
            const double value = static_cast<double>(whole);
            if (dm::pow(x, n) != value || dm::pow(-static_cast<double>(x), n) != (n % 2 != 0 ? -value : value)) ++off;
        }
        if (dm::pow(static_cast<double>(x) * x, 0.5) != x) ++off;
    }
    for (int k = -1074; k <= 1023; ++k) if (dm::pow(2, k) != std::ldexp(1.0, k)) ++off;
    double ten = 1;
    for (int k = 1; k <= 22; ++k) { ten *= 10; if (dm::pow(10, k) != ten || dm::pow(10, -k) != 1 / ten) ++off; }
    std::printf("    %u off among %u whole powers with either sign, 1000 roots, 2098 powers of two and 44 of ten\n", off, cases);
    JAGE_CHECK(cases == 5803 && off == 0);
}

JAGE_TEST(detmath, hypot_and_asin_agree_with_libm_and_handle_extremes) {
    double worst_hypot = 0, worst_asin = 0;
    for (int i = -300; i <= 300; ++i) for (int j = -300; j <= 300; ++j) {
        const double x = i * 0.731, y = j * 1.377e3;
        if (x == 0 && y == 0) continue;
        worst_hypot = std::max(worst_hypot, std::fabs(dm::hypot(x, y) - std::hypot(x, y)) / std::hypot(x, y));
    }
    for (int i = -20000; i <= 20000; ++i) {
        const double a = static_cast<double>(i) / 20000.0;
        worst_asin = std::max(worst_asin, std::fabs(dm::asin(a) - std::asin(a)));
    }
    std::printf("detmath worst hypot relative %.3g, asin absolute %.3g\n", worst_hypot, worst_asin);
    JAGE_CHECK(worst_hypot < 4.5e-16 && worst_asin < 4.5e-16);
    JAGE_CHECK(dm::hypot(3, 4) == 5 && dm::hypot(0, 0) == 0 && dm::hypot(-5, 0) == 5 && dm::hypot(0, -7) == 7);
    JAGE_CHECK(dm::hypot(kInf, kNan) == 0 && dm::hypot(kNan, 1) == 0 && dm::hypot(-kInf, 2) == kInf);
    JAGE_CHECK(std::isfinite(dm::hypot(1e300, 1e300)) && std::isfinite(dm::hypot(1e-300, 1e-300)) && dm::hypot(1e-300, 1e-300) > 0);
    JAGE_CHECK(dm::asin(0) == 0 && std::fabs(dm::asin(1) - 1.5707963267948966) < 1e-15 && std::fabs(dm::asin(-1) + 1.5707963267948966) < 1e-15);
    JAGE_CHECK(dm::asin(2) == 0 && dm::asin(kNan) == 0);
    JAGE_CHECK(bits(dm::hypot(1234.5, 678.9)) == 0x40960373e5762fe1ULL && bits(dm::asin(0.3)) == 0x3fd380159e14f6ffULL);
}

// ---- exp2, log2 and fmod
namespace {
// Correctly rounded results from Python's decimal module at 80 digits: {input bits, result bits}
constexpr std::uint64_t kExp2Reference[][2] = {
    {0xc090c80000000000ULL, 0x0000000000000001ULL}, {0xc090913333333333ULL, 0x00000000000033fcULL}, {0xc08ff40000000000ULL, 0x000b504f333f9de6ULL},
    {0xc085e20000000000ULL, 0x142ae89f995ad3adULL}, {0xc059066666666666ULL, 0x39addb680117ab33ULL}, {0xc025000000000000ULL, 0x3f46a09e667f3bcdULL},
    {0xbff0000000000000ULL, 0x3fe0000000000000ULL}, {0xbfe8000000000000ULL, 0x3fe306fe0a31b715ULL}, {0xbfe0000000000000ULL, 0x3fe6a09e667f3bcdULL},
    {0xbfd3333333333333ULL, 0x3fe9fdf8bcce533eULL}, {0xbddb7cdfd9d7bdbbULL, 0x3feffffffff67935ULL}, {0x0000000000000000ULL, 0x3ff0000000000000ULL},
    {0x3e45798ee2308c3aULL, 0x3ff0000001dc53beULL}, {0x3fb999999999999aULL, 0x3ff125fbee250664ULL}, {0x3fd0000000000000ULL, 0x3ff306fe0a31b715ULL},
    {0x3fdffe5c91d14e3cULL, 0x3ff6a0379dce057cULL}, {0x3fe0000000000000ULL, 0x3ff6a09e667f3bcdULL}, {0x3fe6666666666666ULL, 0x3ff9fdf8bcce533dULL},
    {0x3ff0000000000000ULL, 0x4000000000000000ULL}, {0x3ff8000000000000ULL, 0x4006a09e667f3bcdULL}, {0x400a666666666666ULL, 0x4023b2c47bff8328ULL},
    {0x4024000000000000ULL, 0x4090000000000000ULL}, {0x403fe66666666666ULL, 0x41eddb680117ab0aULL}, {0x404a400000000000ULL, 0x4336a09e667f3bcdULL},
    {0x40592ccccccccccdULL, 0x4639fdf8bcce534cULL}, {0x407f41f7ced91687ULL, 0x5f316c882264f667ULL}, {0x408f473333333333ULL, 0x7e7ddb680117aa8eULL},
    {0x408fffeb851eb852ULL, 0x7fefc769e9b9c396ULL}, {0xbfd6e55ff4ce3080ULL, 0x3fe8f8e105dd1283ULL}, {0xbfefcaf73513b160ULL, 0x3fe0126bee52c414ULL},
    {0x3fe77c9c5cb3a250ULL, 0x3ffa9c77232f724dULL}, {0x3fd1e3e9a1240e20ULL, 0x3ff36bbdebdd6831ULL}, {0x3fb61c8564b8cee0ULL, 0x3ff0fcb676071ed6ULL},
    {0x3fed931fa6c5b272ULL, 0x3ffe5cc00a50d1dcULL}, {0x3fed3de767d0e054ULL, 0x3ffe24e7aeb55e03ULL}, {0x3fe6852936a0c446ULL, 0x3ffa0f501d59ede6ULL},
    {0x3fece52328418c02ULL, 0x3ffdeb29827cc911ULL}, {0xbfaf03824a1e4760ULL, 0x3feeaf2aebfcc69aULL}, {0x3fe6d22dbed588e0ULL, 0x3ffa3aee0047e133ULL},
    {0xbfe22ac136914cceULL, 0x3fe5970004a1ce9cULL}, {0x3fdde9f9f04a4c90ULL, 0x3ff61f373c66ae69ULL}, {0xbfe899228d959c46ULL, 0x3fe2c849051f8495ULL},
    {0xbfeb54d5bd764118ULL, 0x3fe1b3e176ea0950ULL}, {0xbfe6f78fd657440eULL, 0x3fe3753557903ee9ULL}, {0xbfec25c5592f5acaULL, 0x3fe164779fef82c7ULL},
    {0x3fe0211a4815be22ULL, 0x3ff6b0ddb6df7b06ULL}, {0xbfd980c775de3ec8ULL, 0x3fe846e5d43db15fULL}, {0xbfe6c391450bcb46ULL, 0x3fe38b2bc05e2898ULL},
    {0xbfe9632e2ad700e2ULL, 0x3fe276c8897247e8ULL}, {0x3fc76d8fa7aee9f0ULL, 0x3ff22a0d3c3336ecULL}, {0x3fe5c76c3227cb4cULL, 0x3ff9a510a517f620ULL},
    {0xbfd0203071771c98ULL, 0x3feadf3fb35c75b1ULL}, {0xbfe4ea5f1fda9a28ULL, 0x3fe4578dd50d034bULL}, {0xbfcdc92b05494fd0ULL, 0x3feb3bb79bcc2f91ULL},
    {0xbfe16ed604733aeaULL, 0x3fe5ef955e5dbeb9ULL}, {0xbfda1bc946850674ULL, 0x3fe81e4670b8e752ULL}, {0xbfeca47b08c7db98ULL, 0x3fe134fc7b10d276ULL},
    {0x3fe55e7787f3836aULL, 0x3ff96b0581507bcaULL}, {0xbfe488aebe6a109eULL, 0x3fe482c6d2409a9bULL}, {0xbfadcddd98872520ULL, 0x3feebc0a79977dfbULL},
    {0x3fb37295cdbcbdc0ULL, 0x3ff0dd75d327b996ULL}, {0x3fdad14e02a8cebcULL, 0x3ff56472dfb48c77ULL}, {0x3fd1d37c1e0fd2ccULL, 0x3ff36849a837b6b4ULL},
    {0x3fcfba3fd592e088ULL, 0x3ff2ffcf8d3b652fULL}, {0x3f6d94c589246e00ULL, 0x3ff00a43cf55d199ULL}, {0x3fdd93b46a7031c0ULL, 0x3ff60a956935e164ULL},
    {0xbfe667db2acabc0eULL, 0x3fe3b22570ea77a7ULL}, {0x3fc3c028dbf39220ULL, 0x3ff1ce5e421c989bULL}, {0x406146b99817a898ULL, 0x4892824e3b3be82bULL},
    {0x406ec116e1c84660ULL, 0x4f5061cd70fe1c82ULL}, {0x405cb7e3e91539b0ULL, 0x471d4f2ce1315cfcULL}, {0xc070bc006af7dfe4ULL, 0x2f3306a5de960642ULL},
    {0x405873963057bd70ULL, 0x460bf97a8f0a4457ULL}, {0xc0878b6d9075f4a0ULL, 0x10d7c6f10c18cee3ULL}, {0x408a5a96c11aa34cULL, 0x74a405f965b506e2ULL},
    {0x405afc4ed8efb970ULL, 0x46aebee5cc324097ULL}, {0xc077ed035e434bf4ULL, 0x280235d1fff47eefULL}, {0x408a3fb885df9880ULL, 0x746f3c338e94ab2fULL},
    {0xc06c5f32760d652cULL, 0x31c047db7cb64b56ULL}, {0xc08895a2aaec3710ULL, 0x0ec3a350b095ea76ULL}, {0x405017811990ce50ULL, 0x43f4a369e01bd6dcULL},
    {0x4083abf411d57c86ULL, 0x67468946bb05671bULL}, {0xc08306fe6a20e9b9ULL, 0x19e1751dfba957f8ULL}, {0x408212e8884303f2ULL, 0x641495d4e491746aULL},
    {0xc054af721e6cf380ULL, 0x3ac324517a1c4b15ULL}, {0x408c4beda74cbc88ULL, 0x78867cc2f8c9ea18ULL}, {0x4049398dbac5ae60ULL, 0x4315d9e567185f24ULL},
    {0xc08e705854b1ce2aULL, 0x030f0eb831496488ULL}, {0x40777fedecab6014ULL, 0x576fe6faf56dd5d1ULL}, {0xc07b7d01162488faULL, 0x2472379ee67561baULL},
    {0x408301693b3bc102ULL, 0x65f214abf18c9a21ULL}, {0x408c26468882b690ULL, 0x783b8f0c22891e41ULL}, {0x407adcc016a9cbd0ULL, 0x5acbcc39db08ae99ULL},
    {0xc07b0f6fb3b091aeULL, 0x24e065404189dc7fULL}, {0xc07688fc43ae8c32ULL, 0x2965ae89d7b0c7caULL}, {0x4065c2093fb7b5b8ULL, 0x4ad0b8b1ae15b28bULL},
};
constexpr std::uint64_t kLog2Reference[][2] = {
    {0x0000000000000001ULL, 0xc090c80000000000ULL}, {0x000012688b70e62bULL, 0xc0901730dabca5f6ULL}, {0x0010000000000000ULL, 0xc08ff00000000000ULL},
    {0x01a56e1fc2f8f359ULL, 0xc08f24a09f1a8b89ULL}, {0x3bc79ca10c924223ULL, 0xc0509c1165ec0627ULL}, {0x3f50624dd2f1a9fcULL, 0xc023ee7b471b3a95ULL},
    {0x3fb999999999999aULL, 0xc00a934f0979a371ULL}, {0x3fe0000000000000ULL, 0xbff0000000000000ULL}, {0x3fe6a09e667f3bcdULL, 0xbfdffffffffffffeULL},
    {0x3fe8000000000000ULL, 0xbfda8ff971810a5eULL}, {0x3feccccccccccccdULL, 0xbfc374d65d9e608dULL}, {0x3feffffde7210be9ULL, 0xbeb83454c4167fe4ULL},
    {0x3ff0000000000000ULL, 0x0000000000000000ULL}, {0x3ff000010c6f7a0bULL, 0x3eb834532df5d30eULL}, {0x3ff199999999999aULL, 0x3fc199b728cb9d0cULL},
    {0x3ff6a09e667f3bcdULL, 0x3fe0000000000001ULL}, {0x3ff8000000000000ULL, 0x3fe2b803473f7ad1ULL}, {0x4000000000000000ULL, 0x3ff0000000000000ULL},
    {0x4008000000000000ULL, 0x3ff95c01a39fbd68ULL}, {0x4024000000000000ULL, 0x400a934f0979a371ULL}, {0x408f400000000000ULL, 0x4023ee7b471b3a95ULL},
    {0x4415af1d78b58c40ULL, 0x40509c1165ec0627ULL}, {0x7e37e43c8800759cULL, 0x408f24a09f1a8b89ULL}, {0x7fefffffffffffffULL, 0x4090000000000000ULL},
    {0x3fe87c9d1ddc1b49ULL, 0xbfd8b55bec875e75ULL}, {0x3ff1bd979841df4eULL, 0x3fc311db507bc35eULL}, {0x3ff5bec434d63d82ULL, 0x3fdc53f2ee09be3aULL},
    {0x3ff51742b9c78ddfULL, 0x3fd981c7b4a43e04ULL}, {0x3ff1aec13f2db286ULL, 0x3fc27728eadaf07fULL}, {0x3fe75726c11a35c0ULL, 0xbfdd22a8d767d799ULL},
    {0x3fee050ae6ebdfafULL, 0xbfb797f5831e0f34ULL}, {0x3ff42996040cf552ULL, 0x3fd559ae6cb8bbe6ULL}, {0x3ff01dd6565789f5ULL, 0x3f8571ec98887338ULL},
    {0x3ff581c65e2bf294ULL, 0x3fdb4f8af30c3b2fULL}, {0x3fe8d5575836e619ULL, 0xbfd76923ad333cddULL}, {0x3fed7bf10206604cULL, 0xbfbe3dee3b9b10f6ULL},
    {0x3ff2524e5c6ad6daULL, 0x3fc9050ab2ef7159ULL}, {0x3ff39596239f8d66ULL, 0x3fd2aa05853b7253ULL}, {0x3ff6029bfa08e0f4ULL, 0x3fdd7246adbed093ULL},
    {0x3fe9c0018a81065cULL, 0xbfd4105a912ea00eULL}, {0x3febff995d63f853ULL, 0xbfc8ab3cf54ddab3ULL}, {0x3ff0904c0cdde9a5ULL, 0x3fa992ff5bd7ad7aULL},
    {0x3ff58f96247b6341ULL, 0x3fdb8ac38d27459aULL}, {0x3ff44304a8ecbab0ULL, 0x3fd5cddc3e52cd14ULL}, {0x3fe8670097110a14ULL, 0xbfd906fd8344d76bULL},
    {0x3ff50baa781262c6ULL, 0x3fd94ef72bd08e6bULL}, {0x3ff3e847b644eeb6ULL, 0x3fd42cb5afd9aa75ULL}, {0x3feadd1f0cf46a9cULL, 0xbfd0278026c69040ULL},
    {0x3ff64e9c0a7def18ULL, 0x3fdeaef716d90db5ULL}, {0x3fe7fbf95aed5262ULL, 0xbfda9f77d37e20aaULL}, {0x3fee67c3b8da4b81ULL, 0xbfb2e1203179ae3fULL},
    {0x3ff0390f36a9d9c6ULL, 0x3f94701470fce45aULL}, {0x3fe9157068fa0de7ULL, 0xbfd67c02f14721a6ULL}, {0x3ff2c1ab71cac011ULL, 0x3fcd5a5f61555d1cULL},
    {0x3ff666c689312c6aULL, 0x3fdf12c7f0d6ca0dULL}, {0x3fed35d2777a4206ULL, 0xbfc0d8305641d865ULL}, {0x3ff33297fd264fe2ULL, 0x3fd0d2a3ce847cbfULL},
    {0x3febdb13f57a0d87ULL, 0xbfc99cbb084f277aULL}, {0x3fe9458ba6a55db8ULL, 0xbfd5cb97e33474c6ULL}, {0x3ff13f3e3f9a877eULL, 0x3fbbb80d97d02441ULL},
    {0x3ff1751dfa87d407ULL, 0x3fc0195de56df313ULL}, {0x3fed277a2366562fULL, 0xbfc132f6d1a18308ULL}, {0x3ff262ba51cb55d0ULL, 0x3fc9aa44f663a433ULL},
    {0x3ff61562a6b33acdULL, 0x3fddc0e918bb1271ULL}, {0x3ffe2fa66def84efULL, 0x3fed4e5949473ed4ULL}, {0x611db70ed1c276b8ULL, 0x408097251d9a37baULL},
    {0x47ee96e813d07282ULL, 0x405ffbd671a3495aULL}, {0x619d172a5b60d2f7ULL, 0x4080d6e659a84f4bULL}, {0x650d08d17aac8218ULL, 0x40828ee0a70c9effULL},
    {0x3202d30d06b80014ULL, 0xc06bd87eb3fb19e9ULL}, {0x4af16af23cc865eaULL, 0x406603eb6a0be432ULL}, {0x7447dfabe5e068eeULL, 0x408a2c9e6a591780ULL},
    {0x5a49ce23928d89caULL, 0x407a5b089133c086ULL}, {0x127784d9b7df93f4ULL, 0xc086bb8dd21ed7adULL}, {0x5c4efa8587ec9953ULL, 0x407c5f404eb00f6eULL},
    {0x1ccbe1660a8cd4b4ULL, 0xc08191972d8fd8f3ULL}, {0x71b935bd8545441eULL, 0x4088e53f52e2feaeULL}, {0x7b8a67d58628b1dcULL, 0x408dcdc83cbfda3aULL},
    {0x0267cfcfe077612dULL, 0xc08ec36942fd0173ULL}, {0x46207c0dc9738814ULL, 0x4058c2c142bb0c53ULL}, {0x4d0d0c24050c2984ULL, 0x406a3b87e44c2dd1ULL},
    {0x12e8d890acf8acfdULL, 0xc08682eba4f9c907ULL}, {0x2dbbdaab5d00e2e8ULL, 0xc0723333ee0e6a8eULL}, {0x782df584fdfcf49aULL, 0x408c1f3d46f2cb6aULL},
    {0x1edc8c97875523c4ULL, 0xc080895125766f22ULL}, {0x4ac42a52bef7d116ULL, 0x4065aaae8751d2b9ULL}, {0x6e66ba1d8dc4fd7eULL, 0x40873c0cf9ff66a5ULL},
    {0x09ddcd654cb307e2ULL, 0xc08b08d2388d0530ULL}, {0x064b14ef2c9f392cULL, 0xc08cd1ed0e2496a3ULL}, {0x0069ccd92ba17d9aULL, 0xc08fc27c4b3017b0ULL},
    {0x6f3aef67753cebdeULL, 0x4087a602e82bcec8ULL}, {0x0ecff6cb9c1ca52aULL, 0xc0889003525dae4dULL}, {0x25e9b84a7641eb61ULL, 0xc07a050b02336e73ULL},
    {0x5738e0301a7326feULL, 0x40774a2fc9ef85a0ULL}, {0x2a72c407e6853528ULL, 0xc0757c51cc5f9be2ULL}, {0x5f609d45fb0b1c71ULL, 0x407f70dea65a89e1ULL},
};
// x, y and the correctly rounded x^y (Python decimal, 60 digits): transfer curves, middle and wide ranges, bases near 1, subnormal results and bases
constexpr std::uint64_t kPowReference[96][3] = {
    {0x3fe66675d18b4a4bULL, 0x4003333333333333ULL, 0x3fdb30e9a209a8c5ULL}, {0x3fe019ee2bece37aULL, 0x3fdaaaaaaaaaaaabULL, 0x3fe8093963c3e8dcULL},
    {0x3fd151d8597d1948ULL, 0x400199999999999aULL, 0x3facdefffd25342bULL}, {0x3fc5d91e7a647484ULL, 0x3fdd1745d1745d17ULL, 0x3fdca75dd14545a1ULL},
    {0x3fcd565c00ad5e90ULL, 0x3ffccccccccccccdULL, 0x3fb20e501b439a4aULL}, {0x3fe2997d7523438eULL, 0x3fd5555555555555ULL, 0x3feab49ca21e7750ULL},
    {0x3faf3f853aaa4fa0ULL, 0x4003333333333333ULL, 0x3f53f0ed66951b13ULL}, {0x3fc07b6569538db0ULL, 0x3fdaaaaaaaaaaaabULL, 0x3fdb3e5850307aaaULL},
    {0x3fe1796536f01dfbULL, 0x400199999999999aULL, 0x3fd0e8c40a3747b0ULL}, {0x3fd36510dbd0e37eULL, 0x3fdd1745d1745d17ULL, 0x3fe299226145696dULL},
    {0x3fdc053055767f6eULL, 0x3ffccccccccccccdULL, 0x3fccf148276071b6ULL}, {0x3fd61dd6d2587afaULL, 0x3fd5555555555555ULL, 0x3fe674b17c727094ULL},
    {0x3feabbfa4d660eecULL, 0x4003333333333333ULL, 0x3fe4c9047e3e994bULL}, {0x3fe18286bd532446ULL, 0x3fdaaaaaaaaaaaabULL, 0x3fe8e40ad807f831ULL},
    {0x3fcc87ce806d5208ULL, 0x400199999999999aULL, 0x3fa2d71fd4c65c81ULL}, {0x3fc9ff8023b3dba8ULL, 0x3fdd1745d1745d17ULL, 0x3fdf02bff41c9e3aULL},
    {0x3fb27c42b8283740ULL, 0x3ffccccccccccccdULL, 0x3f82102026ca006fULL}, {0x3fce8c6173af5030ULL, 0x3fd5555555555555ULL, 0x3fe3d9640b262d28ULL},
    {0x3fe23eab6c723807ULL, 0x4003333333333333ULL, 0x3fd09df756efeb0fULL}, {0x3fed114222ec6815ULL, 0x3fdaaaaaaaaaaaabULL, 0x3feebe665824ac59ULL},
    {0x3fdd1d0f35202d44ULL, 0x400199999999999aULL, 0x3fc6a072b6259429ULL}, {0x3feb7c08d601568dULL, 0x3fdd1745d1745d17ULL, 0x3feddcb929111ec5ULL},
    {0x3fc1081e038b125cULL, 0x3ffccccccccccccdULL, 0x3f9b237891126cbaULL}, {0x3fd4a08cda5545baULL, 0x3fd5555555555555ULL, 0x3fe5f0a311df9d9bULL},
    {0x40194bfbbc41f546ULL, 0xc03ac238d42fc10eULL, 0x3b7bd300027d440dULL}, {0x40d8dd94c5522730ULL, 0xc0168320ddeaf308ULL, 0x3ac8b737a7aced13ULL},
    {0x3eeeed203b45b172ULL, 0xc0358fcc8fbc891eULL, 0x55908dda01c75b49ULL}, {0x3f75d739a96c1206ULL, 0xc03c6dcc6baf1446ULL, 0x4d596c632323bad4ULL},
    {0x3ec7efeabefcf566ULL, 0xc031648d19b6b887ULL, 0x53f474a784044c2cULL}, {0x3f59dd7eb99e6e84ULL, 0xc0134d9f7be72af0ULL, 0x42be2625116871bbULL},
    {0x3f083438d8422b56ULL, 0xc0329d229491097eULL, 0x50b10c188032cee8ULL}, {0x403791dd69898084ULL, 0x40344ddfe6a90b2eULL, 0x45b7a7eb6b8be6acULL},
    {0x4082a6dfa05d7ddcULL, 0x402e132e9d96e954ULL, 0x48995ac7f1fb10a7ULL}, {0x3fe88c7cbed016b0ULL, 0xc01c98ba3f3da660ULL, 0x401a9c901be16e25ULL},
    {0x3f557b4599aea34fULL, 0x403894406c337d08ULL, 0x3139348bb755c99aULL}, {0x4054e178ea129fe2ULL, 0x4031d42201559496ULL, 0x470c3e7b2b8e9dadULL},
    {0x3ebe9df9055fed32ULL, 0x402a8d3ecbecb174ULL, 0x301e1d0a4ca884e4ULL}, {0x4066db907e8f346eULL, 0xc011dc1fb4aa9c78ULL, 0x3dd5d1cb1dacc1c2ULL},
    {0x3ed47a72628451a7ULL, 0x4038283baf973a9eULL, 0x254b50c7a930080dULL}, {0x40dc75f9cc30dfeaULL, 0x403d9c79dd78442eULL, 0x5b61e5027c707b5dULL},
    {0x40bb1657b21acb9bULL, 0xc032f995bb262ce0ULL, 0x30cd9e49838c57e8ULL}, {0x4108283ca20f6862ULL, 0x402eafbe0c539860ULL, 0x50cf03f169b10425ULL},
    {0x3f6282cb3967ea1cULL, 0xc01bbbe469cc45d8ULL, 0x43bec40a9c4a3423ULL}, {0x3fa4085823934ed6ULL, 0xc023fb439cc76c28ULL, 0x42da3ebf45a5e860ULL},
    {0x4034bbe4a6eb9ebcULL, 0xc034d3053d6aa1a4ULL, 0x3a3e3139944fed0eULL}, {0x40f1fd6cccf95adaULL, 0x401b2bc6dace4e60ULL, 0x46cc7f81c6bdd2f5ULL},
    {0x3fd476ec26dea1beULL, 0x40270c9d4d506ffcULL, 0x3ec07abe99a48549ULL}, {0x3ec5638a5cd44532ULL, 0xc038a0193eb27168ULL, 0x5c87bec1da34d3b7ULL},
    {0x3ff00a58b39849ccULL, 0x40b9601f6800a0ddULL, 0x4168fef15588daaeULL}, {0x3ff0008262d06668ULL, 0xc145f08a2377f275ULL, 0x1fb1d79febcf0cfaULL},
    {0x3fefe227ca15f871ULL, 0xc0d00df4a1ce1b03ULL, 0x4557a919b6145036ULL}, {0x3feffff5208c9d23ULL, 0x418cf98ad1d19f9dULL, 0x238689ea028cc9f0ULL},
    {0x3ff00dba6bc70210ULL, 0xc104b34d6c2ea073ULL, 0x0cc526c4f0c8ff5fULL}, {0x3fefeccd77c18b1cULL, 0x410bb63e7878ef32ULL, 0x0fe81af807f09116ULL},
    {0x3ff0065e58c7c9feULL, 0xc0e03d3d3f65b2b1ULL, 0x3b45f2ef8a548a9bULL}, {0x3ff002a8783c6b28ULL, 0xc12fa43fa612838dULL, 0x03483fe0f074f712ULL},
    {0x3ff005aaa76a5bfeULL, 0xc119eb7ca23e2672ULL, 0x0affac915867c0d9ULL}, {0x3ff00877b37b1d34ULL, 0x4112560c6a6708fbULL, 0x77e0b372795b6325ULL},
    {0x3ff0086af5c4ecbfULL, 0xc0f94ea77d34bff5ULL, 0x2cbf772e0a534e45ULL}, {0x3fefeb7ad777e337ULL, 0xc0d12f0536ee60d9ULL, 0x43e96ee70a528c4aULL},
    {0x3fefe9fe031735ffULL, 0xc108aecdb8e835c9ULL, 0x70fad80268814698ULL}, {0x3fefe2db757d3c45ULL, 0x40fe32f59161417cULL, 0x18303f7d544816daULL},
    {0x3fefea28d434e1fcULL, 0x40e96131a8625ac8ULL, 0x336c0c2d1bec89e6ULL}, {0x3feff17d4bed026eULL, 0x411116fa20c5b3adULL, 0x132ca92d57aee498ULL},
    {0x476f5d49b5b06890ULL, 0x4019ab3a3d1c7460ULL, 0x700d721872de4d23ULL}, {0x12c01f40181e0d61ULL, 0x3fdc085276d0153fULL, 0x2c240b21126923a6ULL},
    {0x5a215bd319859158ULL, 0x3ff3c7b3e7386181ULL, 0x6051964a5f478fa0ULL}, {0x0c639e54d957b6d4ULL, 0x3ff0ca825f0a8d0aULL, 0x09d6f1c983c0e7e0ULL},
    {0x5db8bf2c12023054ULL, 0x3ff9f521f2e4492dULL, 0x704321772662a3d4ULL}, {0x3dd6a086c39ccd9cULL, 0xc0246d4652e4aca2ULL, 0x5551c0efcc2b60c4ULL},
    {0x7069cafd28eba2b4ULL, 0xbfe867fb0ddd32acULL, 0x1af4ee38e1af5de8ULL}, {0x70cad58e273a4cb3ULL, 0xbfd74ea45f725115ULL, 0x2e23cdc41c9f7641ULL},
    {0x3bbb45f27646f406ULL, 0x402bca0e576e1a3cULL, 0x058cf181a2632ce9ULL}, {0x78ee271999ab831fULL, 0xbfdc909e17c7a46cULL, 0x267fbdc26241698dULL},
    {0x56cbed6e7f01d267ULL, 0x400545b3050039ecULL, 0x7cb9b3caf727e2c0ULL}, {0x2996a429e578ecaaULL, 0xbff7a698c5d424dcULL, 0x60f5ca18640ff7a6ULL},
    {0x696f5cf62d6bafb8ULL, 0x3ff2a4de7f804b35ULL, 0x7049ddef601ffb97ULL}, {0x62e354145cb7e368ULL, 0x3ff8f236b852c8c8ULL, 0x766f958bcf9028cbULL},
    {0x1262f6c6ae4d2c6cULL, 0x3fe379185fd0e96dULL, 0x243717648d4274bdULL}, {0x3201bd806c133d52ULL, 0xc0024ccfaa3bfb2aULL, 0x5fcb5741f8081e80ULL},
    {0x32b3c39d279521f0ULL, 0x4013badf3fba78eaULL, 0x00000000384d66f6ULL}, {0x52698b7084859da0ULL, 0xc00c99cb0ff20c4fULL, 0x000000000001e928ULL},
    {0x3561d07540a883aaULL, 0x4018fc253800b6eaULL, 0x00000000000a39b9ULL}, {0x370dd5b6e66a440eULL, 0x401e285c3edea42fULL, 0x0000000000000006ULL},
    {0x2d870f3fd7d56c97ULL, 0x400c9438142b97ccULL, 0x000000000041841aULL}, {0x36f9e5b85c3be9b7ULL, 0x401d726a4aba145eULL, 0x0000000000082381ULL},
    {0x30484734db25b4a2ULL, 0x4010fe8601f224ddULL, 0x000000000000047eULL}, {0x4ac90cd9ff8478b5ULL, 0xc01824651e20c8f0ULL, 0x0000000003db9384ULL},
    {0x00093a19eeee9b1eULL, 0x3f9da06f013238e0ULL, 0x3e153b7d71dcb424ULL}, {0x000a78e74df604d0ULL, 0xbfe6ab47a59c6adaULL, 0x6d358059a3c03204ULL},
    {0x000a6da1341a047eULL, 0x3fd0fbf99e6255e6ULL, 0x2ef8902bb8054db5ULL}, {0x000ebc88f3549ac2ULL, 0x3fe87520e29ef8b7ULL, 0x0f1bcbe67cc98ec2ULL},
    {0x00074f8f2c66dfcdULL, 0xbf80edc3be730a80ULL, 0x4075f743ecb4e480ULL}, {0x0008b2545c95c550ULL, 0x3fd1c3187ec4dcf2ULL, 0x2e315b80ae5dd2ddULL},
    {0x0006645e5a6b607eULL, 0x3fe93693410917c3ULL, 0x0d8a30aa00a82ef2ULL}, {0x000c5277e224e4caULL, 0xbfec342c1f5f07d7ULL, 0x78410a736cc986cbULL},
};
std::int64_t ordered(double v) { const std::uint64_t b = bits(v); return (b >> 63) != 0 ? -static_cast<std::int64_t>(b & ~(std::uint64_t{1} << 63)) : static_cast<std::int64_t>(b); }
std::int64_t ulps(double got, std::uint64_t want) { const std::int64_t d = ordered(got) - ordered(std::bit_cast<double>(want)); return d < 0 ? -d : d; }
}  // namespace

JAGE_TEST(detmath, exp2_and_log2_stay_within_their_bounds_of_the_correctly_rounded_result) {
    std::int64_t worst_exp2 = 0, worst_log2 = 0;
    for (const auto& r : kExp2Reference) worst_exp2 = std::max(worst_exp2, ulps(dm::exp2(std::bit_cast<double>(r[0])), r[1]));
    for (const auto& r : kLog2Reference) worst_log2 = std::max(worst_log2, ulps(dm::log2(std::bit_cast<double>(r[0])), r[1]));
    std::printf("detmath worst ulps against the correctly rounded result: exp2 %lld, log2 %lld\n", static_cast<long long>(worst_exp2), static_cast<long long>(worst_log2));
    JAGE_CHECK(worst_exp2 <= 1 && worst_log2 <= 1);
    for (int k = -1074; k <= 1023; ++k) JAGE_CHECK(dm::exp2(static_cast<double>(k)) == std::ldexp(1.0, k) && dm::log2(std::ldexp(1.0, k)) == static_cast<double>(k));
}

JAGE_TEST(detmath, pow_gives_the_correctly_rounded_result_of_its_references) {
    std::int64_t worst = 0;
    std::uint32_t unlike = 0;
    for (const auto& r : kPowReference) {
        const std::int64_t d = ulps(dm::pow(std::bit_cast<double>(r[0]), std::bit_cast<double>(r[1])), r[2]);
        worst = std::max(worst, d);
        if (d != 0) ++unlike;
    }
    std::printf("detmath pow: at most %lld ulps from the correctly rounded result, %u of 96 unlike it\n", static_cast<long long>(worst), unlike);
    JAGE_CHECK(worst == 0 && unlike == 0);
}

// every bit pattern as a base, whole and broken exponents: the same results on every compiler and CPU
JAGE_TEST(detmath, pow_is_pinned_bit_for_bit_over_a_sweep) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL, hash = 0xcbf29ce484222325ULL;
    const auto next = [&state] { state ^= state >> 12; state ^= state << 25; state ^= state >> 27; return state * 0x2545F4914F6CDD1DULL; };
    for (int i = 0; i < 200000; ++i) {
        const std::uint64_t any = next(), near = (any & 0x000FFFFFFFFFFFFFULL) | (std::uint64_t{0x3F8} + next() % 16) << 52;
        const double x = std::bit_cast<double>(i % 2 == 0 ? any : near), whole = static_cast<double>(next() % 41) - 20.0;
        double y = whole;
        if (i % 3 != 0) {
            const double mantissa = static_cast<double>(next() >> 11) * 0x1p-53 - 0.5;
            const int exponent = static_cast<int>(next() % 24) - 8;
            y = std::ldexp(mantissa, exponent);
        }
        hash = (hash ^ bits(dm::pow(x, y))) * 0x100000001b3ULL;
    }
    std::printf("    pow over 200000 pairs: %016llx\n", static_cast<unsigned long long>(hash));
    JAGE_CHECK(hash == 0xc8db8cf8f0106e59ULL);
}

JAGE_TEST(detmath, fmod_is_the_exact_ieee_remainder_of_the_platform) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    const auto next = [&state] { state ^= state >> 12; state ^= state << 25; state ^= state >> 27; return state * 0x2545F4914F6CDD1DULL; };
    std::uint32_t unequal = 0;
    for (int i = 0; i < 200000; ++i) {
        double x = std::bit_cast<double>(next()), y = std::bit_cast<double>(next());
        if (i % 2 == 0) {
            const auto scaled = [&next](std::uint64_t exponents) {
                const double mantissa = static_cast<double>(next() >> 11) * 0x1p-53 - 0.5;
                return std::ldexp(mantissa, static_cast<int>(next() % exponents) - 1074);
            };
            x = scaled(1134);
            y = scaled(1084);
        }
        if (!std::isfinite(x) || !std::isfinite(y) || y == 0) continue;
        if (bits(dm::fmod(x, y)) != bits(std::fmod(x, y))) ++unequal;
    }
    JAGE_CHECK(unequal == 0);
    JAGE_CHECK(dm::fmod(kInf, 2) == 0 && dm::fmod(1, 0) == 0 && dm::fmod(kNan, 2) == 0 && dm::fmod(2, kNan) == 0 && dm::fmod(2.5, kInf) == 2.5);
    JAGE_CHECK(std::signbit(dm::fmod(-6.0, 3.0)) && dm::fmod(-6.0, 3.0) == 0 && dm::fmod(-0.0, 1.0) == 0 && std::signbit(dm::fmod(-0.0, 1.0)));
}

JAGE_TEST(detmath, exp2_log2_and_fmod_are_pinned_bit_for_bit) {
    JAGE_CHECK(bits(dm::exp2(0.3)) == 0x3ff3b2c47bff8329ULL && bits(dm::exp2(-10.5)) == 0x3f46a09e667f3bccULL && bits(dm::exp2(1000.9)) == 0x7e7ddb680117aa8eULL);
    JAGE_CHECK(bits(dm::log2(10.0)) == 0x400a934f0979a371ULL && bits(dm::log2(0.3)) == 0xbffbca9c6f53897aULL && bits(dm::log2(1e-310)) == 0xc0901730dabca5f6ULL);
    JAGE_CHECK(bits(dm::fmod(1e300, 3.7)) == 0x3ffc408f4350ed98ULL && bits(dm::fmod(-7.25, 2.0)) == 0xbff4000000000000ULL);
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    const auto mix = [&hash](double v) { hash = (hash ^ bits(v)) * 0x100000001b3ULL; };
    for (int i = -20000; i <= 20000; ++i) {
        const double x = static_cast<double>(i) * 0.0517;
        mix(dm::exp2(x));
        if (x > 0) mix(dm::log2(x));
        mix(dm::fmod(x * 13.37, 0.731));
    }
    JAGE_CHECK(hash == 0x6131955a8b9e7a5bULL);
}
