#include "jage/core/detmath.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

// No fused multiply-adds: every operation rounds on its own, so the result is the same on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::core::detmath {
namespace {

constexpr double kPio2Hi = 1.57079632673412561417e+00;  // pi/2 in three parts (fdlibm pio2_1, pio2_2, pio2_3)
constexpr double kPio2Mid = 6.07710050630396597660e-11;
constexpr double kPio2Lo = 2.02226624871116645580e-21;
constexpr double kPio2 = 1.57079632679489655800e+00;
constexpr double kPi = 3.14159265358979311600e+00;
constexpr double kTwoOverPi = 6.36619772367581382433e-01;

// fdlibm __kernel_sin and __kernel_cos on |x| <= pi/4
double kernel_sin(double x) noexcept {
    constexpr double s1 = -1.66666666666666324348e-01, s2 = 8.33333333332248946124e-03, s3 = -1.98412698298579493134e-04;
    constexpr double s4 = 2.75573137070700676789e-06, s5 = -2.50507602534068634195e-08, s6 = 1.58969099521155010221e-10;
    const double z = x * x, w = z * z;
    const double r = s2 + z * (s3 + z * s4) + z * w * (s5 + z * s6);
    return x + z * x * (s1 + z * r);
}
double kernel_cos(double x) noexcept {
    constexpr double c1 = 4.16666666666666019037e-02, c2 = -1.38888888888741095749e-03, c3 = 2.48015872894767294178e-05;
    constexpr double c4 = -2.75573143513906633035e-07, c5 = 2.08757232129817482790e-09, c6 = -1.13596475577881948265e-11;
    const double z = x * x, w = z * z;
    const double r = z * (c1 + z * (c2 + z * c3)) + w * w * (c4 + z * (c5 + z * c6));
    return 1.0 - (0.5 * z - z * r);
}

// ---- beyond the Cody-Waite range: exact reduction with fixed-point big integers (pi/2 from Machin's formula)
constexpr int kLimbs = 48;
constexpr int kFrac = 1408;       // fractional bits of pi/2 (P)
constexpr int kGuard = 64;        // extra bits while computing pi
constexpr int kPlain = kFrac - 53;  // doublings of a 53-bit mantissa that stay below pi/2 and subtract nothing
using Big = std::array<std::uint32_t, kLimbs>;
// the reduction's limbs are 64 bits: pi/2's leading bit is the lowest of limb kTop, which also holds a remainder shifted up by 32
constexpr std::size_t kTop = kFrac / 64, kWide = kTop + 1;
static_assert(kFrac % 64 == 0 && kPlain / 64 == kTop - 1 && kPlain % 64 + 53 <= 64 && kWide * 2 <= kLimbs);
using Wide = std::array<std::uint64_t, kWide>;

void big_div(Big& a, std::uint32_t d) noexcept {
    std::uint64_t rem = 0;
    for (int i = kLimbs - 1; i >= 0; --i) {
        const std::uint64_t cur = (rem << 32) | a[static_cast<std::size_t>(i)];
        a[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(cur / d);
        rem = cur % d;
    }
}
void big_mul(Big& a, std::uint32_t m) noexcept {
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t cur = static_cast<std::uint64_t>(a[i]) * m + carry;
        a[i] = static_cast<std::uint32_t>(cur);
        carry = cur >> 32;
    }
}
void big_add(Big& a, const Big& b) noexcept {
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t cur = static_cast<std::uint64_t>(a[i]) + b[i] + carry;
        a[i] = static_cast<std::uint32_t>(cur);
        carry = cur >> 32;
    }
}
void big_sub(Big& a, const Big& b) noexcept {  // a >= b
    std::int64_t borrow = 0;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        std::int64_t cur = static_cast<std::int64_t>(a[i]) - static_cast<std::int64_t>(b[i]) - borrow;
        borrow = cur < 0 ? 1 : 0;
        if (cur < 0) cur += std::int64_t{1} << 32;
        a[i] = static_cast<std::uint32_t>(cur);
    }
}
bool big_zero(const Big& a) noexcept {
    for (const std::uint32_t v : a) if (v != 0) return false;
    return true;
}
void big_shr(Big& a, int bits) noexcept {
    const std::size_t limbs = static_cast<std::size_t>(bits / 32);
    const int rest = bits % 32;
    for (std::size_t i = 0; i < kLimbs; ++i) {
        const std::uint64_t lo = i + limbs < kLimbs ? a[i + limbs] : 0, hi = i + limbs + 1 < kLimbs ? a[i + limbs + 1] : 0;
        a[i] = static_cast<std::uint32_t>(((hi << 32) | lo) >> rest);
    }
}

// atan(1/n) in fixed point with kFrac + kGuard fractional bits
Big atan_inverse(std::uint32_t n) noexcept {
    constexpr int frac = kFrac + kGuard;
    Big one{}, sum{}, term{};
    one[static_cast<std::size_t>(frac / 32)] = std::uint32_t{1} << (frac % 32);
    term = one;
    big_div(term, n);
    const std::uint32_t n2 = n * n;
    for (std::uint32_t k = 0; !big_zero(term); ++k) {
        Big t = term;
        big_div(t, 2 * k + 1);
        if (k % 2 == 0) big_add(sum, t); else big_sub(sum, t);
        big_div(term, n2);
    }
    return sum;
}

// pi/2 with kFrac fractional bits: pi = 16 atan(1/5) - 4 atan(1/239)
const Wide& half_pi() noexcept {
    static const Wide value = [] {
        Big a = atan_inverse(5), b = atan_inverse(239);
        big_mul(a, 16);
        big_mul(b, 4);
        big_sub(a, b);
        big_shr(a, kGuard + 1);
        Wide w{};
        for (std::size_t i = 0; i < kWide; ++i) w[i] = (static_cast<std::uint64_t>(a[2 * i + 1]) << 32) | a[2 * i];
        return w;
    }();
    return value;
}

// r = (r << s) mod p for r < p and 1 <= s <= 32; returns the quotient, which is below 2^s
std::uint32_t shift_mod(Wide& r, int s, const Wide& p) noexcept {
    // from the leading 53 bits rounded up: the quotient or one above it, so at most 2^32
    const std::uint64_t lead = (r[kTop] << 52) | (r[kTop - 1] >> 12);
    const auto q = static_cast<std::uint64_t>(static_cast<double>(lead + 1) * kTwoOverPi * (static_cast<double>(std::uint64_t{1} << s) * 0x1p-52));
    std::uint64_t carry = 0, borrow = 0, low = 0;
    for (std::size_t i = 0; i < kWide; ++i) {
        const std::uint64_t shifted = (r[i] << s) | low;
        low = r[i] >> (64 - s);
        // p[i] * q in 96 bits from two 32-bit products, then the carry of the limb below
        const std::uint64_t a = (p[i] & 0xFFFFFFFFu) * q, b = (p[i] >> 32) * q;
        const std::uint64_t lo = a + (b << 32), hi = (b >> 32) + (lo < a ? 1u : 0u);
        const std::uint64_t product = lo + carry;
        carry = hi + (product < lo ? 1u : 0u);
        const std::uint64_t d = shifted - product;
        r[i] = d - borrow;
        borrow = (shifted < product ? 1u : 0u) | (d < borrow ? 1u : 0u);
    }
    if (borrow == 0) return static_cast<std::uint32_t>(q);
    // the estimate was one above: p goes back in, and the carry out of the top cancels the borrow
    carry = 0;
    for (std::size_t i = 0; i < kWide; ++i) {
        const std::uint64_t sum = r[i] + p[i];
        r[i] = sum + carry;
        carry = (sum < p[i] ? 1u : 0u) | (r[i] < sum ? 1u : 0u);
    }
    return static_cast<std::uint32_t>(q - 1);
}

// 2r >= p for r < p, from the top limb down
bool twice_ge(const Wide& r, const Wide& p) noexcept {
    for (std::size_t i = kWide; i-- > 0;) {
        const std::uint64_t twice = (r[i] << 1) | (i > 0 ? r[i - 1] >> 63 : 0u);
        if (twice != p[i]) return twice > p[i];
    }
    return true;
}

// x = y + n * pi/2 for a finite x >= 1e6; y in [-pi/4, pi/4] to within 2^-64 relative; returns n mod 4
int reduce_large(double x, double& y) noexcept {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(x);
    const std::uint64_t m = (bits & ((std::uint64_t{1} << 52) - 1)) | (std::uint64_t{1} << 52);
    const int ex = static_cast<int>(bits >> 52) - 1022;  // x = m * 2^(ex - 53), the exponent frexp gives
    const Wide& p = half_pi();
    Wide r{};
    r[kTop - 1] = m << (kPlain % 64);
    // the ex doublings left are a long division by pi/2, up to 32 bits of quotient a step; the last step holds the quadrant
    const int first = (ex - 1) % 32 + 1;
    std::uint32_t q = shift_mod(r, first, p);
    for (int left = ex - first; left > 0; left -= 32) q = shift_mod(r, 32, p);
    // fold into [-pi/4, pi/4]: above pi/4 take the distance to the next multiple instead
    bool negative = false;
    if (twice_ge(r, p)) {
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < kWide; ++i) {
            const std::uint64_t d = p[i] - r[i], out = d - borrow;
            borrow = (p[i] < r[i] ? 1u : 0u) | (d < borrow ? 1u : 0u);
            r[i] = out;
        }
        negative = true;
        ++q;
    }
    // the top 64 bits of r from its leading limb and the one below
    std::size_t i = kTop;
    while (i > 0 && r[i] == 0) --i;
    const int zeros = std::min(std::countl_zero(r[i]), 63);
    const std::uint64_t below = i > 0 ? r[i - 1] : 0;
    const std::uint64_t mant = (r[i] << zeros) | ((below >> 1) >> (63 - zeros));
    y = std::ldexp(static_cast<double>(mant), static_cast<int>(i) * 64 - zeros - kFrac);
    if (negative) y = -y;
    return static_cast<int>(q & 3u);
}

// x = y + n * pi/2 with y in about [-pi/4, pi/4]; returns n mod 4
int reduce(double x, double& y) noexcept {
    const double ax = std::fabs(x);
    if (ax >= 1.0e6) {
        const int n = reduce_large(ax, y);
        if (x < 0) { y = -y; return (4 - n) & 3; }
        return n;
    }
    const double k = std::floor(x * kTwoOverPi + 0.5);
    y = ((x - k * kPio2Hi) - k * kPio2Mid) - k * kPio2Lo;
    const double m = k - 4.0 * std::floor(k / 4.0);
    return static_cast<int>(m);
}

}  // namespace

double sin(double x) noexcept {
    if (!std::isfinite(x)) return 0;
    double y;
    switch (reduce(x, y)) {
        case 0: return kernel_sin(y);
        case 1: return kernel_cos(y);
        case 2: return -kernel_sin(y);
        default: return -kernel_cos(y);
    }
}

double cos(double x) noexcept {
    if (!std::isfinite(x)) return 0;
    double y;
    switch (reduce(x, y)) {
        case 0: return kernel_cos(y);
        case 1: return -kernel_sin(y);
        case 2: return -kernel_cos(y);
        default: return kernel_sin(y);
    }
}

void sincos(double x, double& s, double& c) noexcept {
    s = c = 0;
    if (!std::isfinite(x)) return;
    double y;
    const int n = reduce(x, y);
    const double sy = kernel_sin(y), cy = kernel_cos(y);
    switch (n) {
        case 0: s = sy; c = cy; break;
        case 1: s = cy; c = -sy; break;
        case 2: s = -sy; c = -cy; break;
        default: s = -cy; c = sy; break;
    }
}

double tan(double x) noexcept {
    double s, c;
    sincos(x, s, c);
    return c == 0 ? 0 : s / c;
}

// fdlibm atan
double atan(double x) noexcept {
    if (std::isnan(x)) return 0;
    constexpr double atanhi[] = {4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01, 1.57079632679489655800e+00};
    constexpr double atanlo[] = {2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17, 6.12323399573676603587e-17};
    constexpr double at[] = {3.33333333333329318027e-01, -1.99999999998764832476e-01, 1.42857142725034663711e-01, -1.11111104054623557880e-01, 9.09088713343650656196e-02, -7.69187620504482999495e-02, 6.66107313738753120669e-02, -5.83357013379057348645e-02, 4.97687799461593236017e-02, -3.65315727442169155270e-02, 1.62858201153657823623e-02};
    const bool negative = x < 0;
    double a = negative ? -x : x;
    int id;
    if (a < 0.4375) id = -1;
    else if (a < 1.1875) {
        if (a < 0.6875) { id = 0; a = (2.0 * a - 1.0) / (2.0 + a); }
        else { id = 1; a = (a - 1.0) / (a + 1.0); }
    } else if (a < 2.4375) { id = 2; a = (a - 1.5) / (1.0 + 1.5 * a); }
    else { id = 3; a = -1.0 / a; }
    const double z = a * a, w = z * z;
    const double s1 = z * (at[0] + w * (at[2] + w * (at[4] + w * (at[6] + w * (at[8] + w * at[10])))));
    const double s2 = w * (at[1] + w * (at[3] + w * (at[5] + w * (at[7] + w * at[9]))));
    double r;
    if (id < 0) r = a - a * (s1 + s2);
    else r = atanhi[id] - ((a * (s1 + s2) - atanlo[id]) - a);
    return negative ? -r : r;
}

// fdlibm signs and special cases: the sign of zero and of infinity picks the quadrant
double atan2(double y, double x) noexcept {
    constexpr double pi_lo = 1.2246467991473531772e-16, pi_4 = 7.85398163397448278999e-01, three_pi_4 = 2.35619449019234492885e+00;
    if (std::isnan(x) || std::isnan(y)) return 0;
    const bool yneg = std::signbit(y), xneg = std::signbit(x);
    if (y == 0) return xneg ? (yneg ? -kPi : kPi) : y;     // atan2(+-0, -x) = +-pi; atan2(+-0, +x) = +-0
    if (x == 0) return yneg ? -kPio2 : kPio2;
    if (std::isinf(x)) {
        if (std::isinf(y)) return xneg ? (yneg ? -three_pi_4 : three_pi_4) : (yneg ? -pi_4 : pi_4);
        return xneg ? (yneg ? -kPi : kPi) : (yneg ? -0.0 : 0.0);
    }
    if (std::isinf(y)) return yneg ? -kPio2 : kPio2;
    const double z = atan(std::fabs(y / x));
    if (!xneg) return yneg ? -z : z;
    return yneg ? (z - pi_lo) - kPi : kPi - (z - pi_lo);
}

double acos(double x) noexcept {
    if (!(x >= -1.0 && x <= 1.0)) return 0;
    return atan2(std::sqrt((1.0 - x) * (1.0 + x)), x);
}

// ---- exp, log, cbrt: series on reduced ranges, plain double arithmetic with contraction off (pow: detmath_pow.cpp)
namespace {
constexpr double kLn2Hi = 6.93147180369123816490e-01, kLn2Lo = 1.90821492927058770002e-10, kLog2e = 1.44269504088896338700e+00;
}

double exp(double x) noexcept {
    if (std::isnan(x)) return 0;
    if (x > 709.782712893384) return std::numeric_limits<double>::infinity();
    if (x < -745.1332191019412) return 0;
    const double k = std::floor(x * kLog2e + 0.5);
    const double r = (x - k * kLn2Hi) - k * kLn2Lo;
    // Taylor series of exp(r) for |r| <= 0.3466, Horner form with the exact 1/n! constants to n = 14 (error below 1e-17)
    constexpr double c[] = {1.0, 1.0, 0.5, 1.0 / 6.0, 1.0 / 24.0, 1.0 / 120.0, 1.0 / 720.0, 1.0 / 5040.0, 1.0 / 40320.0, 1.0 / 362880.0, 1.0 / 3628800.0, 1.0 / 39916800.0, 1.0 / 479001600.0, 1.0 / 6227020800.0, 1.0 / 87178291200.0};
    double p = c[14];
    for (int i = 13; i >= 0; --i) p = p * r + c[i];
    return std::ldexp(p, static_cast<int>(k));
}

double log(double x) noexcept {
    if (!(x > 0)) return 0;
    if (std::isinf(x)) return x;
    int e = 0;
    double m = std::frexp(x, &e);  // m in [0.5, 1)
    if (m < 0.70710678118654752440) { m *= 2.0; --e; }
    const double f = (m - 1.0) / (m + 1.0), f2 = f * f;
    double term = f, sum = 0;
    for (int k = 0; k < 18; ++k) { sum += term / static_cast<double>(2 * k + 1); term *= f2; }
    const double de = static_cast<double>(e);
    return de * kLn2Hi + (2.0 * sum + de * kLn2Lo);
}

double exp2(double x) noexcept {
    if (std::isnan(x)) return 0;
    if (x >= 1024.0) return std::numeric_limits<double>::infinity();
    if (x < -1075.0) return 0;
    const double k = std::floor(x + 0.5);
    return std::ldexp(exp((x - k) * 6.93147180559945286227e-01), static_cast<int>(k));
}

namespace {
// a * b = p + e exactly (Dekker's split; needs contraction off)
void two_product(double a, double b, double& p, double& e) noexcept {
    constexpr double kSplit = 134217729.0;
    p = a * b;
    const double ta = kSplit * a, ah = ta - (ta - a), al = a - ah;
    const double tb = kSplit * b, bh = tb - (tb - b), bl = b - bh;
    e = ((ah * bh - p) + ah * bl + al * bh) + al * bl;
}
}  // namespace

double log2(double x) noexcept {
    if (!(x > 0)) return 0;
    if (std::isinf(x)) return x;
    int e = 0;
    double m = std::frexp(x, &e);
    if (m < 0.70710678118654752440) { m *= 2.0; --e; }
    // f + fl = (m - 1) / (m + 1) to about 2^-106: m - 1 is exact, m + 1 is d + dl
    const double u = m - 1.0, d = m + 1.0, dl = m < 1.0 ? (1.0 - d) + m : (m - d) + 1.0;
    const double f = u / d;
    double ph = 0, pl = 0;
    two_product(f, d, ph, pl);
    const double fl = ((u - ph) - pl - f * dl) / d, f2 = f * f;
    double p = 1.0 / 37.0;
    for (int k = 17; k >= 1; --k) p = p * f2 + 1.0 / static_cast<double>(2 * k + 1);
    // ln(m) = 2f + t; times log2(e) in two parts
    const double s = 2.0 * f, t = 2.0 * f * f2 * p + 2.0 * fl;
    double hh = 0, hl = 0;
    two_product(s, 1.44269504088896338700e+00, hh, hl);
    return static_cast<double>(e) + (hh + (hl + (s * 2.03552737409310331e-17 + t * 1.44269504088896338700e+00)));
}

double fmod(double x, double y) noexcept {
    std::uint64_t ux = std::bit_cast<std::uint64_t>(x), uy = std::bit_cast<std::uint64_t>(y);
    const std::uint64_t sign = ux & (std::uint64_t{1} << 63);
    ux &= ~sign;
    uy &= ~(std::uint64_t{1} << 63);
    constexpr std::uint64_t kInfBits = 0x7FF0000000000000ULL, kHidden = std::uint64_t{1} << 52, kMant = kHidden - 1;
    if (ux >= kInfBits || uy > kInfBits || uy == 0) return 0;
    if (ux < uy) return x;
    if (ux == uy) return x * 0.0;
    // integer mantissas and exponents, subnormals normalised
    int ex = static_cast<int>(ux >> 52), ey = static_cast<int>(uy >> 52);
    std::uint64_t mx = ux & kMant, my = uy & kMant;
    if (ex == 0) { ex = 1; while ((mx & kHidden) == 0) { mx <<= 1; --ex; } } else mx |= kHidden;
    if (ey == 0) { ey = 1; while ((my & kHidden) == 0) { my <<= 1; --ey; } } else my |= kHidden;
    // long division one bit a step: mx stays below 2 * my
    for (; ex > ey; --ex) {
        if (mx >= my) mx -= my;
        mx <<= 1;
    }
    if (mx >= my) mx -= my;
    if (mx == 0) return x * 0.0;
    while ((mx & kHidden) == 0) { mx <<= 1; --ey; }
    std::uint64_t out;
    if (ey > 0) out = (mx & kMant) | (static_cast<std::uint64_t>(ey) << 52);
    else out = mx >> static_cast<unsigned>(1 - ey);
    return std::bit_cast<double>(out | sign);
}

double cbrt(double x) noexcept {
    if (x == 0 || !std::isfinite(x)) return std::isnan(x) ? 0 : x;
    const double a = std::fabs(x);
    double y = exp(log(a) / 3.0);
    for (int i = 0; i < 2; ++i) y = y - (y * y * y - a) / (3.0 * y * y);
    return x < 0 ? -y : y;
}

double hypot(double x, double y) noexcept {
    if (std::isnan(x) || std::isnan(y)) return 0;
    const double a = std::fabs(x), b = std::fabs(y);
    if (std::isinf(a) || std::isinf(b)) return std::numeric_limits<double>::infinity();
    const double m = a > b ? a : b, n = a > b ? b : a;
    if (m == 0) return 0;
    const double r = n / m;
    return m * std::sqrt(1.0 + r * r);
}

// atan2(x, sqrt((1 - x)(1 + x))), the same composition acos uses
double asin(double x) noexcept {
    if (!(x >= -1.0 && x <= 1.0)) return 0;
    return atan2(x, std::sqrt((1.0 - x) * (1.0 + x)));
}

}  // namespace jage::core::detmath
