#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/test/test.hpp"

// The oracle's kernels round as detmath.cpp's do: no fused multiply-adds.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace dm = jage::core::detmath;

namespace {
std::uint64_t bits(double v) { return std::bit_cast<std::uint64_t>(v); }

// The oracle: sin and cos of |x| >= 1e6 by a long division of one doubling a pass, compare and subtract; pi/2 from Machin's formula.
namespace oracle {
constexpr int kLimbs = 48, kFrac = 1408, kGuard = 64, kPlain = kFrac - 53;
using Big = std::array<std::uint32_t, kLimbs>;

double kernel_sin(double x) {
    constexpr double s1 = -1.66666666666666324348e-01, s2 = 8.33333333332248946124e-03, s3 = -1.98412698298579493134e-04;
    constexpr double s4 = 2.75573137070700676789e-06, s5 = -2.50507602534068634195e-08, s6 = 1.58969099521155010221e-10;
    const double z = x * x, w = z * z;
    const double r = s2 + z * (s3 + z * s4) + z * w * (s5 + z * s6);
    return x + z * x * (s1 + z * r);
}
double kernel_cos(double x) {
    constexpr double c1 = 4.16666666666666019037e-02, c2 = -1.38888888888741095749e-03, c3 = 2.48015872894767294178e-05;
    constexpr double c4 = -2.75573143513906633035e-07, c5 = 2.08757232129817482790e-09, c6 = -1.13596475577881948265e-11;
    const double z = x * x, w = z * z;
    const double r = z * (c1 + z * (c2 + z * c3)) + w * w * (c4 + z * (c5 + z * c6));
    return 1.0 - (0.5 * z - z * r);
}
void div(Big& a, std::uint32_t d) {
    std::uint64_t rem = 0;
    for (std::size_t i = kLimbs; i-- > 0;) {
        const std::uint64_t cur = (rem << 32) | a[i];
        a[i] = static_cast<std::uint32_t>(cur / d);
        rem = cur % d;
    }
}
void mul(Big& a, std::uint32_t m) {
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t cur = static_cast<std::uint64_t>(a[i]) * m + carry;
        a[i] = static_cast<std::uint32_t>(cur);
        carry = cur >> 32;
    }
}
void add(Big& a, const Big& b) {
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t cur = static_cast<std::uint64_t>(a[i]) + b[i] + carry;
        a[i] = static_cast<std::uint32_t>(cur);
        carry = cur >> 32;
    }
}
void sub(Big& a, const Big& b) {
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t cur = static_cast<std::uint64_t>(a[i]) - b[i] - borrow;
        a[i] = static_cast<std::uint32_t>(cur);
        borrow = cur >> 63;
    }
}
bool ge(const Big& a, const Big& b) {
    for (std::size_t i = kLimbs; i-- > 0;) if (a[i] != b[i]) return a[i] > b[i];
    return true;
}
bool zero(const Big& a) {
    for (const std::uint32_t v : a) if (v != 0) return false;
    return true;
}
void shl1(Big& a) {
    std::uint32_t carry = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint32_t next = a[i] >> 31;
        a[i] = (a[i] << 1) | carry;
        carry = next;
    }
}
void shr(Big& a, int count) {
    const std::size_t limbs = static_cast<std::size_t>(count / 32);
    const int rest = count % 32;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t lo = i + limbs < kLimbs ? a[i + limbs] : 0, hi = i + limbs + 1 < kLimbs ? a[i + limbs + 1] : 0;
        a[i] = static_cast<std::uint32_t>(((hi << 32) | lo) >> rest);
    }
}
Big atan_inverse(std::uint32_t n) {
    constexpr int frac = kFrac + kGuard;
    Big sum{}, term{};
    term[static_cast<std::size_t>(frac / 32)] = std::uint32_t{1} << (frac % 32);
    div(term, n);
    for (std::uint32_t k = 0; !zero(term); ++k) {
        Big t = term;
        div(t, 2 * k + 1);
        if (k % 2 == 0) add(sum, t); else sub(sum, t);
        div(term, n * n);
    }
    return sum;
}
const Big& half_pi() {
    static const Big value = [] {
        Big a = atan_inverse(5), b = atan_inverse(239);
        mul(a, 16);
        mul(b, 4);
        sub(a, b);
        shr(a, kGuard + 1);
        return a;
    }();
    return value;
}
// |x| = y + n * pi/2 with y in [-pi/4, pi/4]; returns n mod 4
unsigned reduce(double ax, double& y) {
    int ex = 0;
    const double f = std::frexp(ax, &ex);
    const auto m = static_cast<std::uint64_t>(std::ldexp(f, 53));
    const Big& p = half_pi();
    // the first kPlain doublings of a 53-bit mantissa stay below pi/2: one shift
    Big r{};
    r[kPlain / 32] = static_cast<std::uint32_t>(m << (kPlain % 32));
    r[kPlain / 32 + 1] = static_cast<std::uint32_t>((m << (kPlain % 32)) >> 32);
    unsigned q = 0;
    for (int i = kPlain; i < ex - 53 + kFrac; ++i) {
        shl1(r);
        unsigned bit = 0;
        if (ge(r, p)) { sub(r, p); bit = 1; }
        q = (2 * q + bit) & 3u;
    }
    Big twice = r;
    shl1(twice);
    bool negative = false;
    if (ge(twice, p)) {
        Big d = p;
        sub(d, r);
        r = d;
        negative = true;
        q = (q + 1) & 3u;
    }
    int top = kLimbs * 32 - 1;
    while (top >= 0 && ((r[static_cast<std::size_t>(top / 32)] >> (top % 32)) & 1u) == 0) --top;
    if (top < 0) { y = 0; return q; }
    std::uint64_t mant = 0;
    for (int k = 0; k < 64; ++k) {
        const int bit = top - k;
        mant = (mant << 1) | (bit >= 0 ? (r[static_cast<std::size_t>(bit / 32)] >> (bit % 32)) & 1u : 0u);
    }
    y = std::ldexp(static_cast<double>(mant), top - 63 - kFrac);
    if (negative) y = -y;
    return q;
}
// the class of the reduction, 0 to 7: the quadrant and whether the angle folded
unsigned sincos(double x, double& s, double& c) {
    double y;
    unsigned n = reduce(std::fabs(x), y);
    const unsigned kind = n * 2 + (y < 0 ? 1u : 0u);
    if (x < 0) { y = -y; n = (4 - n) & 3u; }
    const double sy = kernel_sin(y), cy = kernel_cos(y);
    s = n == 0 ? sy : n == 1 ? cy : n == 2 ? -sy : -cy;
    c = n == 0 ? cy : n == 1 ? -sy : n == 2 ? -cy : sy;
    return kind;
}
}  // namespace oracle

double seconds_now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

// Every exponent from 1e6 to DBL_MAX, the doubles around the multiples of pi/4 (a quadrant's edge and the fold) and the quotient
// estimate's two special cases (one too high, 2^32) give the bits of the long division by single doublings.
JAGE_TEST(detmath, the_chunked_reduction_is_the_bit_loop_at_every_exponent_and_quadrant_boundary) {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    const auto next = [&state] { state ^= state >> 12; state ^= state << 25; state ^= state >> 27; return state * 0x2545F4914F6CDD1DULL; };
    std::vector<double> xs;
    for (int ex = 20; ex <= 1024; ++ex) {
        for (const std::uint64_t m : {std::uint64_t{1} << 52, (std::uint64_t{1} << 53) - 1, (std::uint64_t{1} << 52) + 1}) xs.push_back(std::ldexp(static_cast<double>(m), ex - 53));
        for (int i = 0; i < (ex <= 64 ? 12 : 3); ++i) xs.push_back(std::ldexp(0.5 + static_cast<double>(next() >> 11) * 0x1p-54, ex));
    }
    // k * pi/4 in two parts lands within an ulp of the multiple: with two doubles either side the nearest ones are among them
    constexpr double quarter_hi = 7.85398163397448278999e-01, quarter_lo = 3.06161699786838301793e-17;
    for (int ex = 21; ex <= 52; ++ex) {
        for (int i = 0; i < 24; ++i) {
            const double k = std::floor(std::ldexp(0.5 + static_cast<double>(next() >> 11) * 0x1p-54, ex) / quarter_hi);
            const double b = k * quarter_hi + k * quarter_lo;
            double around[5] = {b, b, b, b, b};
            for (int s = 1; s <= 2; ++s) { around[2 * s - 1] = std::nextafter(around[s == 1 ? 0 : 1], 0.0); around[2 * s] = std::nextafter(around[s == 1 ? 0 : 2], 1e300); }
            // the same mantissa 32 t exponents up meets the same remainder in a later step of the division
            const int reach = (1024 - ex) / 32;
            for (const double x : around) for (const int t : {0, 1, static_cast<int>(next() % static_cast<std::uint64_t>(reach + 1))}) xs.push_back(std::ldexp(x, 32 * t));
        }
    }
    // the double below pi/2 times 2^32t: the first step leaves a remainder a hair under pi/2, so the next step's estimate is 2^32
    for (int t = 1; t <= 31; ++t) xs.push_back(std::ldexp(1.5707963267948966, 32 * t));
    for (const double x : {1.0e6, std::nextafter(1.0e6, 2.0e6), 0x1p20, 0x1p32, std::nextafter(0x1p32, 0.0), 0x1p33, std::numeric_limits<double>::max(), std::ldexp(6381956970095103.0, 797), 1.0e22, 1.7e36, 1.0e100, 1.0e300, 9007199254740993.0}) xs.push_back(x);

    std::uint32_t compared = 0, different = 0, kinds[8] = {};
    double first_bad = 0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        if (xs[i] < 1.0e6) continue;
        const double x = i % 4 == 3 ? -xs[i] : xs[i];
        double s = 0, c = 0, both_s = 0, both_c = 0;
        ++kinds[oracle::sincos(x, s, c)];
        dm::sincos(x, both_s, both_c);
        ++compared;
        if (bits(dm::sin(x)) == bits(s) && bits(dm::cos(x)) == bits(c) && bits(both_s) == bits(s) && bits(both_c) == bits(c)) continue;
        if (different++ == 0) first_bad = x;
    }
    std::printf("detmath reduction: %u arguments against the bit loop, %u different (first %a); quadrant and fold classes %u %u %u %u %u %u %u %u\n", compared, different, first_bad,
                kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], kinds[7]);
    JAGE_CHECK(compared > 17000 && different == 0);
    for (const std::uint32_t n : kinds) JAGE_CHECK(n > 1000);

    // what a call costs either way, over the arguments of a water epoch's size (exponents 21 to 27); printed, not asserted
    std::vector<double> small;
    for (const double x : xs) if (x >= 1.0e6 && x < 0x1p27) small.push_back(x);
    double sink = 0, s = 0, c = 0;
    const double t0 = seconds_now();
    for (const double x : small) { (void)oracle::sincos(x, s, c); sink += s + c; }
    const double t1 = seconds_now();
    for (const double x : small) { dm::sincos(x, s, c); sink += s + c; }
    const double t2 = seconds_now();
    std::printf("detmath reduction: sin and cos of %zu arguments from 1e6 to 2^27: %.0f ns a pair by the bit loop, %.0f ns by sincos (sum %.3f)\n", small.size(),
                (t1 - t0) * 1e9 / static_cast<double>(small.size()), (t2 - t1) * 1e9 / static_cast<double>(small.size()), sink);
}

// sincos is sin and cos bit for bit below the exact reduction too, and tan is their quotient.
JAGE_TEST(detmath, sincos_is_sin_and_cos_bit_for_bit) {
    std::uint32_t different = 0;
    for (int i = -20000; i <= 20000; ++i) {
        const double x = static_cast<double>(i) * 49.99;  // to about +-1e6, across the Cody-Waite range's end
        double s = 0, c = 0;
        dm::sincos(x, s, c);
        if (bits(s) != bits(dm::sin(x)) || bits(c) != bits(dm::cos(x))) ++different;
        if (c != 0 && bits(dm::tan(x)) != bits(s / c)) ++different;
    }
    JAGE_CHECK(different == 0);
    double s = 1, c = 1;
    dm::sincos(std::numeric_limits<double>::infinity(), s, c);
    JAGE_CHECK(s == 0 && c == 0);
    dm::sincos(std::numeric_limits<double>::quiet_NaN(), s, c);
    JAGE_CHECK(s == 0 && c == 0);
    dm::sincos(-0.0, s, c);
    JAGE_CHECK(bits(s) == bits(dm::sin(-0.0)) && c == 1);
}
