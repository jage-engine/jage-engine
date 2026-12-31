// Karney (2013), doi 10.1007/s00190-012-0578-z; the structure of GeographicLib's geodesic.c (MIT).
#include <algorithm>
#include <cmath>
#include <limits>

#include "jage/core/detmath.hpp"
#include "jage/core/geo.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::core::geo {
namespace dm = detmath;

namespace {

constexpr double kPi = 3.14159265358979311600e+00;
constexpr double kDegree = kPi / 180;
constexpr int kOrder = 6;                         // GEOGRAPHICLIB_GEODESIC_ORDER
constexpr int nA1 = kOrder, nC1 = kOrder, nC1p = kOrder, nA2 = kOrder, nC2 = kOrder, nA3 = kOrder, nA3x = nA3, nC3 = kOrder;  // c3x_ holds nC3 (nC3 - 1) / 2 = 15
constexpr int nC = kOrder + 1;
constexpr int kMaxit1 = 20;
constexpr int kMaxit2 = kMaxit1 + std::numeric_limits<double>::digits + 10;
const double kTiny = std::sqrt(std::numeric_limits<double>::min());
constexpr double kTol0 = std::numeric_limits<double>::epsilon();
constexpr double kTol1 = 200 * kTol0;
const double kTol2 = std::sqrt(kTol0);
constexpr double kTolb = kTol0;
const double kXthresh = 1000 * kTol2;

double sq(double x) noexcept { return x * x; }

double polyval(int n, const double* p, double x) noexcept {
    double y = n < 0 ? 0 : *p++;
    while (--n >= 0) y = y * x + *p++;
    return y;
}

// error-free sum: u + v = s + t exactly
double sum_exact(double u, double v, double& t) noexcept {
    const double s = u + v;
    double up = s - v, vpp = s - up;
    up -= u;
    vpp -= v;
    t = s != 0 ? 0 - (up + vpp) : s;
    return s;
}

double rem360(double x) noexcept {  // exact, [-180, 180]
    double r = std::fmod(x, 360.0);
    if (r > 180) r -= 360;
    else if (r < -180) r += 360;
    return r;
}

double ang_round(double x) noexcept {
    // rounds tiny values so that 1/16 - (1/16 - x) is exact: avoids underflow and makes small angles near zero exact
    constexpr double z = 1.0 / 16.0;
    double y = std::fabs(x);
    const double w = z - y;
    y = w > 0 ? z - w : y;
    return std::copysign(y, x);
}

double ang_diff(double x, double y, double& e) noexcept {
    double t = 0;
    double d = sum_exact(rem360(-x), rem360(y), t);
    d = sum_exact(rem360(d), t, t);
    if (d == 0 || std::fabs(d) == 180) d = std::copysign(d, t == 0 ? y - x : -t);
    e = t;
    return d;
}

double lat_fix(double x) noexcept { return std::clamp(x, -90.0, 90.0); }

const double kNaN = std::numeric_limits<double>::quiet_NaN();
// NaN as in GeographicLib, not detmath's 0; an infinite latitude is clamped to a pole
bool nonfinite_angle(double lat_a, double lat_b, double angle_a, double angle_b) noexcept {
    return std::isnan(lat_a) || std::isnan(lat_b) || !std::isfinite(angle_a) || !std::isfinite(angle_b);
}

// sin and cos of x + t degrees with x reduced exactly first
void sincosde(double x, double t, double& s, double& c) noexcept {
    if (!std::isfinite(x) || !std::isfinite(t)) {  // before the quadrant's conversion to int
        s = c = std::numeric_limits<double>::quiet_NaN();
        return;
    }
    double r = std::fmod(x, 360.0);
    const double q = std::round(r / 90);
    r -= 90 * q;
    r = ang_round(r + t) * kDegree;
    const double sr = dm::sin(r), cr = dm::cos(r);
    switch (((static_cast<int>(q) % 4) + 4) % 4) {
        case 0: s = sr; c = cr; break;
        case 1: s = cr; c = -sr; break;
        case 2: s = -sr; c = -cr; break;
        default: s = -cr; c = sr; break;
    }
    c += 0;
    if (s == 0) s = std::copysign(s, x);
}

void norm2(double& s, double& c) noexcept {
    const double r = dm::hypot(s, c);
    s /= r;
    c /= r;
}

// Clenshaw summation: sinp ? sum c[i] sin(2 i x), i = 1..n : sum c[i] cos((2 i + 1) x), i = 0..n-1
double sincos_series(bool sinp, double sinx, double cosx, const double c[], int n) noexcept {
    c += (n + (sinp ? 1 : 0));
    const double ar = 2 * (cosx - sinx) * (cosx + sinx);  // 2 cos(2x)
    double y0 = (n & 1) ? *--c : 0, y1 = 0;
    n /= 2;
    while (n--) {
        y1 = ar * y0 - y1 + *--c;
        y0 = ar * y1 - y0 + *--c;
    }
    return sinp ? 2 * sinx * cosx * y0 : cosx * (y0 - y1);
}

// Karney (2013) eqs. 17, 18, 21, 24, 25 to order 6; polynomials in eps^2, common denominator last
double a1m1f(double eps) noexcept {
    static const double coeff[] = {1, 4, 64, 0, 256};
    const int m = nA1 / 2;
    const double t = polyval(m, coeff, sq(eps)) / coeff[m + 1];
    return (t + eps) / (1 - eps);
}
void c1f(double eps, double c[]) noexcept {
    static const double coeff[] = {
        -1, 6, -16, 32,     // C1[1]/eps^1, order 2 in eps^2
        -9, 64, -128, 2048, // C1[2]/eps^2
        9, -16, 768,        // C1[3]/eps^3
        3, -5, 512,         // C1[4]/eps^4
        -7, 1280,           // C1[5]/eps^5
        -7, 2048,           // C1[6]/eps^6
    };
    const double eps2 = sq(eps);
    double d = eps;
    int o = 0;
    for (int l = 1; l <= nC1; ++l) {
        const int m = (nC1 - l) / 2;
        c[l] = d * polyval(m, coeff + o, eps2) / coeff[o + m + 1];
        o += m + 2;
        d *= eps;
    }
}
void c1pf(double eps, double c[]) noexcept {
    static const double coeff[] = {
        205, -432, 768, 1536,      // C1p[1]/eps^1
        4005, -4736, 3840, 12288,  // C1p[2]/eps^2
        -225, 116, 384,            // C1p[3]/eps^3
        -7173, 2695, 7680,         // C1p[4]/eps^4
        3467, 7680,                // C1p[5]/eps^5
        38081, 61440,              // C1p[6]/eps^6
    };
    const double eps2 = sq(eps);
    double d = eps;
    int o = 0;
    for (int l = 1; l <= nC1p; ++l) {
        const int m = (nC1p - l) / 2;
        c[l] = d * polyval(m, coeff + o, eps2) / coeff[o + m + 1];
        o += m + 2;
        d *= eps;
    }
}
double a2m1f(double eps) noexcept {
    static const double coeff[] = {-11, -28, -192, 0, 256};
    const int m = nA2 / 2;
    const double t = polyval(m, coeff, sq(eps)) / coeff[m + 1];
    return (t - eps) / (1 + eps);
}
void c2f(double eps, double c[]) noexcept {
    static const double coeff[] = {
        1, 2, 16, 32,       // C2[1]/eps^1
        35, 64, 384, 2048,  // C2[2]/eps^2
        15, 80, 768,        // C2[3]/eps^3
        7, 35, 512,         // C2[4]/eps^4
        63, 1280,           // C2[5]/eps^5
        77, 2048,           // C2[6]/eps^6
    };
    const double eps2 = sq(eps);
    double d = eps;
    int o = 0;
    for (int l = 1; l <= nC2; ++l) {
        const int m = (nC2 - l) / 2;
        c[l] = d * polyval(m, coeff + o, eps2) / coeff[o + m + 1];
        o += m + 2;
        d *= eps;
    }
}

// k^4 + 2 k^3 - (x^2 + y^2 - 1) k^2 - 2 y^2 k - y^2 = 0 for the positive root (Karney 2013 eq. 55)
double astroid(double x, double y) noexcept {
    const double p = sq(x), q = sq(y), r = (p + q - 1) / 6;
    if (q == 0 && r <= 0) return 0;
    const double S = p * q / 4, r2 = sq(r), r3 = r * r2;
    const double disc = S * (S + 2 * r3);
    double u = r;
    if (disc >= 0) {
        double T3 = S + r3;
        T3 += T3 < 0 ? -std::sqrt(disc) : std::sqrt(disc);
        const double T = dm::cbrt(T3);
        u += T + (T != 0 ? r2 / T : 0);
    } else {
        const double ang = dm::atan2(std::sqrt(-disc), -(S + r3));
        u += 2 * r * dm::cos(ang / 3);
    }
    const double v = std::sqrt(sq(u) + q);
    const double uv = u < 0 ? q / (v - u) : u + v;
    const double w = (uv - q) / (2 * v);
    return uv / (std::sqrt(uv + sq(w)) + w);
}

}  // namespace

Geodesic::Geodesic(const Ellipsoid& e) noexcept : e_(e) {
    a_ = e.a;
    f_ = e.f;
    f1_ = 1 - f_;
    e2_ = f_ * (2 - f_);
    ep2_ = e2_ / sq(f1_);
    n_ = f_ / (2 - f_);
    b_ = a_ * f1_;
    etol2_ = 0.1 * kTol2 / std::sqrt(std::fmax(0.001, std::fabs(f_)) * std::fmin(1.0, 1 - f_ / 2) / 2);
    // A3 (Karney 2013 eq. 24), coefficients of eps^5 .. eps^0 as polynomials in n
    static const double a3[] = {
        -3, 128,
        -2, -3, 64,
        -1, -3, -1, 16,
        3, -1, -2, 8,
        1, -1, 2,
        1, 1,
    };
    int o = 0, k = 0;
    for (int j = nA3 - 1; j >= 0; --j) {
        const int m = std::min(nA3 - j - 1, j);
        a3x_[k++] = polyval(m, a3 + o, n_) / a3[o + m + 1];
        o += m + 2;
    }
    // C3 (Karney 2013 eq. 25)
    static const double c3[] = {
        3, 128,          // C3[1], eps^5
        2, 5, 128,       // C3[1], eps^4
        -1, 3, 3, 64,    // C3[1], eps^3
        -1, 0, 1, 8,     // C3[1], eps^2
        -1, 1, 4,        // C3[1], eps^1
        5, 256,          // C3[2], eps^5
        1, 3, 128,       // C3[2], eps^4
        -3, -2, 3, 64,   // C3[2], eps^3
        1, -3, 2, 32,    // C3[2], eps^2
        7, 512,          // C3[3], eps^5
        -10, 9, 384,     // C3[3], eps^4
        5, -9, 5, 192,   // C3[3], eps^3
        7, 512,          // C3[4], eps^5
        -14, 7, 512,     // C3[4], eps^4
        21, 2560,        // C3[5], eps^5
    };
    o = 0;
    k = 0;
    for (int l = 1; l < nC3; ++l) {
        for (int j = nC3 - 1; j >= l; --j) {
            const int m = std::min(nC3 - j - 1, j);
            c3x_[k++] = polyval(m, c3 + o, n_) / c3[o + m + 1];
            o += m + 2;
        }
    }
}

double Geodesic::a3f(double eps) const noexcept { return polyval(nA3x - 1, a3x_, eps); }

void Geodesic::c3f(double eps, double c[]) const noexcept {
    double mult = 1;
    int o = 0;
    for (int l = 1; l < nC3; ++l) {
        const int m = nC3 - l - 1;
        mult *= eps;
        c[l] = mult * polyval(m, c3x_ + o, eps);
        o += m + 1;
    }
}

void Geodesic::lengths(double eps, double sig12, double ssig1, double csig1, double dn1, double ssig2, double csig2, double dn2,
                       double* s12b, double* m12b, double ca[], double* m0out) const noexcept {
    // s12b = distance / b, m12b = reduced length / b (Karney 2013 eqs. 7, 38), m0 the coefficient of the secular term
    double cb[nC];
    double m0 = 0, j12 = 0, a1 = 0, a2 = 0;
    const bool redlp = m12b != nullptr || m0out != nullptr;
    a1 = a1m1f(eps);
    c1f(eps, ca);
    if (redlp) {
        a2 = a2m1f(eps);
        c2f(eps, cb);
        m0 = a1 - a2;
        a2 = 1 + a2;
    }
    a1 = 1 + a1;
    if (s12b != nullptr) {
        const double b1 = sincos_series(true, ssig2, csig2, ca, nC1) - sincos_series(true, ssig1, csig1, ca, nC1);
        *s12b = a1 * (sig12 + b1);
        if (redlp) {
            const double b2 = sincos_series(true, ssig2, csig2, cb, nC2) - sincos_series(true, ssig1, csig1, cb, nC2);
            j12 = m0 * sig12 + (a1 * b1 - a2 * b2);
        }
    } else if (redlp) {
        for (int l = 1; l <= nC2; ++l) cb[l] = a1 * ca[l] - a2 * cb[l];
        j12 = m0 * sig12 + (sincos_series(true, ssig2, csig2, cb, nC2) - sincos_series(true, ssig1, csig1, cb, nC2));
    }
    if (m0out != nullptr) *m0out = m0;
    if (m12b != nullptr) *m12b = dn2 * (csig1 * ssig2) - dn1 * (ssig1 * csig2) - csig1 * csig2 * j12;
}

double Geodesic::inverse_start(double sbet1, double cbet1, double dn1, double sbet2, double cbet2, double dn2, double lam12,
                               double slam12, double clam12, double& salp1, double& calp1, double& salp2, double& calp2,
                               double& dnm, double ca[]) const noexcept {
    // Karney 2013 section 4 (short lines, eq. 49 onwards) and section 5 (the astroid for nearly antipodal points)
    double sig12 = -1;
    const double sbet12 = sbet2 * cbet1 - cbet2 * sbet1, cbet12 = cbet2 * cbet1 + sbet2 * sbet1;
    const double sbet12a = sbet2 * cbet1 + cbet2 * sbet1;
    const bool shortline = cbet12 >= 0 && sbet12 < 0.5 && cbet2 * lam12 < 0.5;
    double somg12 = 0, comg12 = 0;
    if (shortline) {
        double sbetm2 = sq(sbet1 + sbet2);
        sbetm2 /= sbetm2 + sq(cbet1 + cbet2);
        dnm = std::sqrt(1 + ep2_ * sbetm2);
        const double omg12 = lam12 / (f1_ * dnm);
        somg12 = dm::sin(omg12);
        comg12 = dm::cos(omg12);
    } else {
        somg12 = slam12;
        comg12 = clam12;
    }
    salp1 = cbet2 * somg12;
    calp1 = comg12 >= 0 ? sbet12 + cbet2 * sbet1 * sq(somg12) / (1 + comg12) : sbet12a - cbet2 * sbet1 * sq(somg12) / (1 - comg12);
    const double ssig12 = dm::hypot(salp1, calp1), csig12 = sbet1 * sbet2 + cbet1 * cbet2 * comg12;
    if (shortline && ssig12 < etol2_) {
        salp2 = cbet1 * somg12;
        calp2 = sbet12 - cbet1 * sbet2 * (comg12 >= 0 ? sq(somg12) / (1 + comg12) : 1 - comg12);
        norm2(salp2, calp2);
        sig12 = dm::atan2(ssig12, csig12);
    } else if (std::fabs(n_) > 0.1 || csig12 >= 0 || ssig12 >= 6 * std::fabs(n_) * kPi * sq(cbet1)) {
        // the zeroth order spherical estimate is good enough
    } else {
        double x = 0, y = 0, lamscale = 0, betscale = 0;
        const double lam12x = dm::atan2(-slam12, -clam12);  // lam12 - pi
        if (f_ >= 0) {
            const double k2 = sq(sbet1) * ep2_, eps = k2 / (2 * (1 + std::sqrt(1 + k2)) + k2);
            lamscale = f_ * cbet1 * a3f(eps) * kPi;
            betscale = lamscale * cbet1;
            x = lam12x / lamscale;
            y = sbet12a / betscale;
        } else {
            const double cbet12a = cbet2 * cbet1 - sbet2 * sbet1, bet12a = dm::atan2(sbet12a, cbet12a);
            double m12b = 0, m0 = 0;
            lengths(n_, kPi + bet12a, sbet1, -cbet1, dn1, sbet2, cbet2, dn2, nullptr, &m12b, ca, &m0);
            x = -1 + m12b / (cbet1 * cbet2 * m0 * kPi);
            betscale = x < -0.01 ? sbet12a / x : -f_ * sq(cbet1) * kPi;
            lamscale = betscale / cbet1;
            y = lam12x / lamscale;
        }
        if (y > -kTol1 && x > -1 - kXthresh) {
            if (f_ >= 0) {
                salp1 = std::fmin(1.0, -x);
                calp1 = -std::sqrt(1 - sq(salp1));
            } else {
                calp1 = std::fmax(x > -kTol1 ? 0.0 : -1.0, x);
                salp1 = std::sqrt(1 - sq(calp1));
            }
        } else {
            const double k = astroid(x, y);
            const double omg12a = lamscale * (f_ >= 0 ? -x * k / (1 + k) : -y * (1 + k) / k);
            somg12 = dm::sin(omg12a);
            comg12 = -dm::cos(omg12a);
            salp1 = cbet2 * somg12;
            calp1 = sbet12a - cbet2 * sbet1 * sq(somg12) / (1 - comg12);
        }
    }
    if (!(salp1 <= 0)) norm2(salp1, calp1);
    else { salp1 = 1; calp1 = 0; }
    return sig12;
}

double Geodesic::lambda12(double sbet1, double cbet1, double dn1, double sbet2, double cbet2, double dn2, double salp1, double calp1,
                          double slam120, double clam120, double& salp2, double& calp2, double& sig12, double& ssig1, double& csig1,
                          double& ssig2, double& csig2, double& eps, double& domg12, bool diffp, double& dlam12,
                          double ca[]) const noexcept {
    // the longitude difference as a function of alpha1 and its derivative (Karney 2013 eqs. 5, 8, 46)
    if (sbet1 == 0 && calp1 == 0) calp1 = -kTiny;  // the equatorial line is handled before
    const double salp0 = salp1 * cbet1, calp0 = dm::hypot(calp1, salp1 * sbet1);
    ssig1 = sbet1;
    const double somg1 = salp0 * sbet1;
    csig1 = calp1 * cbet1;
    const double comg1 = csig1;
    norm2(ssig1, csig1);
    salp2 = cbet2 != cbet1 ? salp0 / cbet2 : salp1;
    calp2 = cbet2 != cbet1 || std::fabs(sbet2) != -sbet1
                ? std::sqrt(sq(calp1 * cbet1) + (cbet1 < -sbet1 ? (cbet2 - cbet1) * (cbet1 + cbet2) : (sbet1 - sbet2) * (sbet1 + sbet2))) / cbet2
                : std::fabs(calp1);
    ssig2 = sbet2;
    const double somg2 = salp0 * sbet2;
    csig2 = calp2 * cbet2;
    const double comg2 = csig2;
    norm2(ssig2, csig2);
    sig12 = dm::atan2(std::fmax(0.0, csig1 * ssig2 - ssig1 * csig2) + 0.0, csig1 * csig2 + ssig1 * ssig2);
    const double somg12 = std::fmax(0.0, comg1 * somg2 - somg1 * comg2) + 0.0;
    const double comg12 = comg1 * comg2 + somg1 * somg2;
    const double eta = dm::atan2(somg12 * clam120 - comg12 * slam120, comg12 * clam120 + somg12 * slam120);
    const double k2 = sq(calp0) * ep2_;
    eps = k2 / (2 * (1 + std::sqrt(1 + k2)) + k2);
    c3f(eps, ca);
    const double b312 = sincos_series(true, ssig2, csig2, ca, nC3 - 1) - sincos_series(true, ssig1, csig1, ca, nC3 - 1);
    domg12 = -f_ * a3f(eps) * salp0 * (sig12 + b312);
    const double lam12 = eta + domg12;
    if (diffp) {
        if (calp2 == 0) {
            dlam12 = -2 * f1_ * dn1 / sbet1;
        } else {
            lengths(eps, sig12, ssig1, csig1, dn1, ssig2, csig2, dn2, nullptr, &dlam12, ca, nullptr);
            dlam12 *= f1_ / (calp2 * cbet2);
        }
    }
    return lam12;
}

GeodesicInverse Geodesic::inverse(double lat1, double lon1, double lat2, double lon2) const noexcept {
    GeodesicInverse out;
    if (nonfinite_angle(lat1, lat2, lon1, lon2)) {  // GeographicLib's GeodSolve14 and 55: NaN in, NaN out
        out.s12 = out.azi1 = out.azi2 = out.a12 = out.m12 = kNaN;
        return out;
    }
    double ca[nC];
    double lon12s = 0;
    double lon12 = ang_diff(lon1, lon2, lon12s);
    // canonical form: 0 <= lon12 <= 180, -90 <= lat1 <= -0, lat1 <= lat2 <= -lat1
    int lonsign = std::signbit(lon12) ? -1 : 1;
    lon12 *= lonsign;
    lon12s *= lonsign;
    const double lam12 = lon12 * kDegree;
    double slam12 = 0, clam12 = 0;
    sincosde(lon12, lon12s, slam12, clam12);
    lon12s = (180 - lon12) - lon12s;  // the supplementary longitude difference
    lat1 = ang_round(lat_fix(lat1));
    lat2 = ang_round(lat_fix(lat2));
    const int swapp = std::fabs(lat1) < std::fabs(lat2) ? -1 : 1;
    if (swapp < 0) {
        lonsign *= -1;
        std::swap(lat1, lat2);
    }
    const int latsign = std::signbit(lat1) ? 1 : -1;
    lat1 *= latsign;
    lat2 *= latsign;

    double sbet1 = 0, cbet1 = 0, sbet2 = 0, cbet2 = 0;
    sincosd(lat1, sbet1, cbet1);
    sbet1 *= f1_;
    norm2(sbet1, cbet1);
    cbet1 = std::fmax(kTiny, cbet1);
    sincosd(lat2, sbet2, cbet2);
    sbet2 *= f1_;
    norm2(sbet2, cbet2);
    cbet2 = std::fmax(kTiny, cbet2);
    // force bet2 = +-bet1 exactly when the measures of the difference vanish
    if (cbet1 < -sbet1) {
        if (cbet2 == cbet1) sbet2 = std::copysign(sbet1, sbet2);
    } else if (std::fabs(sbet2) == -sbet1) {
        cbet2 = cbet1;
    }
    const double dn1 = std::sqrt(1 + ep2_ * sq(sbet1)), dn2 = std::sqrt(1 + ep2_ * sq(sbet2));

    double a12 = 0, sig12 = 0, calp1 = 0, salp1 = 0, calp2 = 0, salp2 = 0, s12x = 0, m12x = 0;
    bool meridian = lat1 == -90 || slam12 == 0;
    if (meridian) {
        // both ends on one full meridian: the geodesic may lie on it
        calp1 = clam12; salp1 = slam12;  // head to the target longitude
        calp2 = 1; salp2 = 0;            // at the target heading north
        const double ssig1 = sbet1, csig1 = calp1 * cbet1, ssig2 = sbet2, csig2 = calp2 * cbet2;
        sig12 = dm::atan2(std::fmax(0.0, csig1 * ssig2 - ssig1 * csig2) + 0.0, csig1 * csig2 + ssig1 * ssig2);
        lengths(n_, sig12, ssig1, csig1, dn1, ssig2, csig2, dn2, &s12x, &m12x, ca, nullptr);
        // sig12 < tol2 as in GeographicLib: sig12 < 1 fails on strongly prolate ellipsoids
        if (sig12 < kTol2 || m12x >= 0) {
            if (sig12 < 3 * kTiny || (sig12 < kTol0 && (s12x < 0 || m12x < 0))) sig12 = m12x = s12x = 0;
            m12x *= b_;
            s12x *= b_;
            a12 = sig12 / kDegree;
        } else {
            meridian = false;  // m12 < 0: prolate and too close to antipodal
        }
    }
    if (!meridian && sbet1 == 0 && (f_ <= 0 || lon12s >= f_ * 180)) {
        // along the equator
        calp1 = calp2 = 0;
        salp1 = salp2 = 1;
        s12x = a_ * lam12;
        sig12 = lam12 / f1_;
        m12x = b_ * dm::sin(sig12);
        a12 = lon12 / f1_;
    } else if (!meridian) {
        double dnm = 0;
        sig12 = inverse_start(sbet1, cbet1, dn1, sbet2, cbet2, dn2, lam12, slam12, clam12, salp1, calp1, salp2, calp2, dnm, ca);
        if (sig12 >= 0) {
            // short line: the start is the solution
            s12x = sig12 * b_ * dnm;
            m12x = sq(dnm) * b_ * dm::sin(sig12 / dnm);
            a12 = sig12 / kDegree;
        } else {
            // Newton's method on alpha1 with a bracket (Karney 2013 section 6)
            double ssig1 = 0, csig1 = 0, ssig2 = 0, csig2 = 0, eps = 0, domg12 = 0;
            double salp1a = kTiny, calp1a = 1, salp1b = kTiny, calp1b = -1;
            bool tripn = false, tripb = false;
            for (int numit = 0;; ++numit) {
                double dv = 0;
                const double v = lambda12(sbet1, cbet1, dn1, sbet2, cbet2, dn2, salp1, calp1, slam12, clam12, salp2, calp2, sig12,
                                          ssig1, csig1, ssig2, csig2, eps, domg12, numit < kMaxit1, dv, ca);
                if (tripb || !(std::fabs(v) >= (tripn ? 8 : 1) * kTol0) || numit == kMaxit2) break;
                if (v > 0 && (numit > kMaxit1 || calp1 / salp1 > calp1b / salp1b)) { salp1b = salp1; calp1b = calp1; }
                else if (v < 0 && (numit > kMaxit1 || calp1 / salp1 < calp1a / salp1a)) { salp1a = salp1; calp1a = calp1; }
                if (numit < kMaxit1 && dv > 0) {
                    const double dalp1 = -v / dv;
                    if (std::fabs(dalp1) < kPi) {
                        const double sdalp1 = dm::sin(dalp1), cdalp1 = dm::cos(dalp1);
                        const double nsalp1 = salp1 * cdalp1 + calp1 * sdalp1;
                        if (nsalp1 > 0) {
                            calp1 = calp1 * cdalp1 - salp1 * sdalp1;
                            salp1 = nsalp1;
                            norm2(salp1, calp1);
                            tripn = std::fabs(v) <= 16 * kTol0;
                            continue;
                        }
                    }
                }
                // bisection of the bracket
                salp1 = (salp1a + salp1b) / 2;
                calp1 = (calp1a + calp1b) / 2;
                norm2(salp1, calp1);
                tripn = false;
                tripb = std::fabs(salp1a - salp1) + (calp1a - calp1) < kTolb || std::fabs(salp1 - salp1b) + (calp1 - calp1b) < kTolb;
            }
            lengths(eps, sig12, ssig1, csig1, dn1, ssig2, csig2, dn2, &s12x, &m12x, ca, nullptr);
            m12x *= b_;
            s12x *= b_;
            a12 = sig12 / kDegree;
        }
    }
    out.s12 = 0 + s12x;
    out.m12 = 0 + m12x;
    out.a12 = a12;
    if (swapp < 0) {
        std::swap(salp1, salp2);
        std::swap(calp1, calp2);
    }
    salp1 *= swapp * lonsign; calp1 *= swapp * latsign;
    salp2 *= swapp * lonsign; calp2 *= swapp * latsign;
    out.azi1 = atan2d(salp1, calp1);
    out.azi2 = atan2d(salp2, calp2);
    return out;
}

GeodesicDirect Geodesic::direct(double lat1, double lon1, double azi1, double s12) const noexcept {
    // the geodesic line through point 1 with azimuth azi1 (Karney 2013 section 3), evaluated at distance s12
    GeodesicDirect out;
    if (nonfinite_angle(lat1, lat1, lon1, azi1) || std::isnan(s12)) {
        out.lat2 = out.lon2 = out.azi2 = out.a12 = out.m12 = kNaN;
        return out;
    }
    azi1 = ang_round(normalize_angle(azi1));
    double salp1 = 0, calp1 = 0;
    sincosd(azi1, salp1, calp1);
    lat1 = lat_fix(lat1);
    double sbet1 = 0, cbet1 = 0;
    sincosd(ang_round(lat1), sbet1, cbet1);
    sbet1 *= f1_;
    norm2(sbet1, cbet1);
    cbet1 = std::fmax(kTiny, cbet1);
    const double dn1 = std::sqrt(1 + ep2_ * sq(sbet1));
    const double salp0 = salp1 * cbet1, calp0 = dm::hypot(calp1, salp1 * sbet1);
    double ssig1 = sbet1;
    const double somg1 = salp0 * sbet1;
    double csig1 = sbet1 != 0 || calp1 != 0 ? cbet1 * calp1 : 1;
    const double comg1 = csig1;
    norm2(ssig1, csig1);
    const double k2 = sq(calp0) * ep2_;
    const double eps = k2 / (2 * (1 + std::sqrt(1 + k2)) + k2);
    double c1a[nC], c1pa[nC], c2a[nC], c3a[nC];
    const double a1m1 = a1m1f(eps);
    c1f(eps, c1a);
    const double b11 = sincos_series(true, ssig1, csig1, c1a, nC1);
    const double s11 = dm::sin(b11), c11 = dm::cos(b11);
    const double stau1 = ssig1 * c11 + csig1 * s11, ctau1 = csig1 * c11 - ssig1 * s11;
    c1pf(eps, c1pa);
    const double a2m1 = a2m1f(eps);
    c2f(eps, c2a);
    const double b21 = sincos_series(true, ssig1, csig1, c2a, nC2);
    c3f(eps, c3a);
    const double a3c = -f_ * salp0 * a3f(eps);
    const double b31 = sincos_series(true, ssig1, csig1, c3a, nC3 - 1);

    // distance to sigma by the reverted series (Karney 2013 eq. 20)
    const double tau12 = s12 / (b_ * (1 + a1m1));
    const double s = dm::sin(tau12), c = dm::cos(tau12);
    double b12 = -sincos_series(true, stau1 * c + ctau1 * s, ctau1 * c - stau1 * s, c1pa, nC1p);
    double sig12 = tau12 - (b12 - b11);
    double ssig12 = dm::sin(sig12), csig12 = dm::cos(sig12);
    double ssig2 = 0, csig2 = 0;
    if (std::fabs(f_) > 0.01) {
        // the reverted series is inaccurate for |f| > 1/100: one Newton step
        ssig2 = ssig1 * csig12 + csig1 * ssig12;
        csig2 = csig1 * csig12 - ssig1 * ssig12;
        b12 = sincos_series(true, ssig2, csig2, c1a, nC1);
        const double serr = (1 + a1m1) * (sig12 + (b12 - b11)) - s12 / b_;
        sig12 = sig12 - serr / std::sqrt(1 + k2 * sq(ssig2));
        ssig12 = dm::sin(sig12);
        csig12 = dm::cos(sig12);
    }
    ssig2 = ssig1 * csig12 + csig1 * ssig12;
    csig2 = csig1 * csig12 - ssig1 * ssig12;
    const double dn2 = std::sqrt(1 + k2 * sq(ssig2));
    if (std::fabs(f_) > 0.01) b12 = sincos_series(true, ssig2, csig2, c1a, nC1);
    const double ab1 = (1 + a1m1) * (b12 - b11);
    const double sbet2 = calp0 * ssig2;
    double cbet2 = dm::hypot(salp0, calp0 * csig2);
    if (cbet2 == 0) cbet2 = csig2 = kTiny;  // salp0 = 0 and csig2 = 0
    const double somg2 = salp0 * ssig2, comg2 = csig2;
    const double salp2 = salp0, calp2 = calp0 * csig2;
    const double omg12 = dm::atan2(somg2 * comg1 - comg2 * somg1, comg2 * comg1 + somg2 * somg1);
    const double lam12 = omg12 + a3c * (sig12 + (sincos_series(true, ssig2, csig2, c3a, nC3 - 1) - b31));
    const double lon12 = lam12 / kDegree;
    out.lon2 = normalize_angle(normalize_angle(lon1) + normalize_angle(lon12));
    out.lat2 = atan2d(sbet2, f1_ * cbet2);
    out.azi2 = atan2d(salp2, calp2);
    out.a12 = sig12 / kDegree;
    const double b22 = sincos_series(true, ssig2, csig2, c2a, nC2);
    const double ab2 = (1 + a2m1) * (b22 - b21);
    const double j12 = (a1m1 - a2m1) * sig12 + (ab1 - ab2);
    out.m12 = b_ * ((dn2 * (csig1 * ssig2) - dn1 * (ssig1 * csig2)) - csig1 * csig2 * j12);
    return out;
}

const Geodesic& wgs84_geodesic() noexcept {
    static const Geodesic g(kWgs84);
    return g;
}
GeodesicInverse geodesic_inverse(double lat1, double lon1, double lat2, double lon2) noexcept { return wgs84_geodesic().inverse(lat1, lon1, lat2, lon2); }
GeodesicDirect geodesic_direct(double lat1, double lon1, double azi1, double s12) noexcept { return wgs84_geodesic().direct(lat1, lon1, azi1, s12); }
double distance(const Geodetic& a, const Geodetic& b) noexcept { return geodesic_inverse(a.lat, a.lon, b.lat, b.lon).s12; }
double bearing(const Geodetic& a, const Geodetic& b) noexcept {
    const double az = geodesic_inverse(a.lat, a.lon, b.lat, b.lon).azi1;
    return az < 0 ? az + 360 : az;
}

namespace {

// 10-point Gauss-Legendre nodes and weights on [-1, 1] (Abramowitz and Stegun table 25.4)
constexpr double kGlNodes[5] = {0.1488743389816312108848260, 0.4333953941292471907992659, 0.6794095682990244062343274,
                                0.8650633666889845107320967, 0.9739065285171717200779640};
constexpr double kGlWeights[5] = {0.2955242247147528701738930, 0.2692667193099963550912269, 0.2190863625159820439955349,
                                  0.1494513491505805931457763, 0.0666713443086881375935688};

// the integrands in latitude phi (radians): meridional radius M and dpsi/dphi = M / (N cos phi)
double merid(double phi, const Ellipsoid& e) noexcept {
    const double s = dm::sin(phi), w2 = 1 - e.e2() * sq(s);
    return e.a * (1 - e.e2()) / (w2 * std::sqrt(w2));
}
double dpsi(double phi, const Ellipsoid& e) noexcept {
    const double s = dm::sin(phi), c = dm::cos(phi);
    return (1 - e.e2()) / ((1 - e.e2() * sq(s)) * c);
}

// exact to round-off for intervals below 0.01 rad; the meridian arc uses 8 sub-intervals
void gl_means(double phi1, double phi2, const Ellipsoid& e, double& mean_m, double& mean_psi) noexcept {
    const double mid = (phi1 + phi2) / 2, half = (phi2 - phi1) / 2;
    mean_m = 0;
    mean_psi = 0;
    for (int i = 0; i < 5; ++i) {
        const double a = mid - half * kGlNodes[i], b = mid + half * kGlNodes[i];
        mean_m += kGlWeights[i] * (merid(a, e) + merid(b, e));
        mean_psi += kGlWeights[i] * (dpsi(a, e) + dpsi(b, e));
    }
    mean_m /= 2;
    mean_psi /= 2;
}

double meridian_arc_rad(double phi, const Ellipsoid& e) noexcept {
    constexpr int kPieces = 8;
    double sum = 0;
    for (int p = 0; p < kPieces; ++p) {
        const double a = phi * p / kPieces, b = phi * (p + 1) / kPieces;
        const double mid = (a + b) / 2, half = (b - a) / 2;
        double piece = 0;
        for (int i = 0; i < 5; ++i) piece += kGlWeights[i] * (merid(mid - half * kGlNodes[i], e) + merid(mid + half * kGlNodes[i], e));
        sum += piece * half;
    }
    return sum;
}

// isometric latitude psi = asinh(tan phi) - e atanh(e sin phi), from sin and cos of phi
double isometric(double s, double c, const Ellipsoid& e) noexcept {
    const double ecc = std::sqrt(e.e2());
    const double conformal = std::copysign(dm::log((1 + std::fabs(s)) / c), s);  // asinh(tan phi) for c > 0
    const double es = ecc * s;
    return conformal - ecc * 0.5 * dm::log((1 + es) / (1 - es));
}

// the divided difference dm / dpsi between two latitudes (radians) and dpsi itself
void rhumb_ratio(double phi1, double phi2, const Ellipsoid& e, double& ratio, double& dpsi_out, double& dm_out) noexcept {
    if (std::fabs(phi2 - phi1) < 0.01) {
        double mean_m = 0, mean_psi = 0;
        gl_means(phi1, phi2, e, mean_m, mean_psi);
        ratio = mean_m / mean_psi;
        dpsi_out = (phi2 - phi1) * mean_psi;
        dm_out = (phi2 - phi1) * mean_m;
    } else {
        dm_out = meridian_arc_rad(phi2, e) - meridian_arc_rad(phi1, e);
        dpsi_out = isometric(dm::sin(phi2), dm::cos(phi2), e) - isometric(dm::sin(phi1), dm::cos(phi1), e);
        ratio = dm_out / dpsi_out;
    }
}

}  // namespace

double meridian_arc(double lat, const Ellipsoid& e) noexcept { return meridian_arc_rad(std::clamp(lat, -90.0, 90.0) * kDegree, e); }

RhumbInverse rhumb_inverse(double lat1, double lon1, double lat2, double lon2, const Ellipsoid& e) noexcept {
    RhumbInverse out;
    if (nonfinite_angle(lat1, lat2, lon1, lon2)) {
        out.s12 = out.azi12 = kNaN;
        return out;
    }
    lat1 = std::clamp(lat1, -90.0, 90.0);
    lat2 = std::clamp(lat2, -90.0, 90.0);
    double t = 0;
    const double dlon = ang_diff(lon1, lon2, t) + t;  // degrees, [-180, 180]
    const double phi1 = lat1 * kDegree, phi2 = lat2 * kDegree;
    if (std::fabs(lat1) == 90 || std::fabs(lat2) == 90) {
        // a pole: the rhumb line is the meridian
        const double dmer = meridian_arc_rad(phi2, e) - meridian_arc_rad(phi1, e);
        out.s12 = std::fabs(dmer);
        out.azi12 = dmer >= 0 ? 0 : 180;
        return out;
    }
    double ratio = 0, dpsi_v = 0, dm_v = 0;
    rhumb_ratio(phi1, phi2, e, ratio, dpsi_v, dm_v);
    const double dlam = dlon * kDegree;
    out.azi12 = atan2d(dlam, dpsi_v);
    out.s12 = dm::hypot(dlam, dpsi_v) * ratio;
    return out;
}

RhumbDirect rhumb_direct(double lat1, double lon1, double azi12, double s12, const Ellipsoid& e) noexcept {
    RhumbDirect out;
    if (nonfinite_angle(lat1, lat1, lon1, azi12) || std::isnan(s12)) {
        out.lat2 = out.lon2 = kNaN;
        return out;
    }
    lat1 = std::clamp(lat1, -90.0, 90.0);
    double sa = 0, ca = 0;
    sincosd(azi12, sa, ca);
    const double phi1 = lat1 * kDegree;
    const double m1 = meridian_arc_rad(phi1, e);
    const double quarter = meridian_arc_rad(kPi / 2, e);
    const double m2 = m1 + s12 * ca;
    if (std::fabs(m2) >= quarter) {
        out.lat2 = m2 > 0 ? 90 : -90;
        out.lon2 = normalize_angle(lon1);
        out.reaches_pole = std::fabs(m2) > quarter || std::fabs(lat1) != 90;
        return out;
    }
    // invert the meridian arc by Newton's method from the rectifying estimate
    double phi2 = m2 / quarter * (kPi / 2);
    for (int i = 0; i < 8; ++i) {
        const double step = (meridian_arc_rad(phi2, e) - m2) / merid(phi2, e);
        phi2 -= step;
        if (std::fabs(step) < 1e-15) break;
    }
    double ratio = 0, dpsi_v = 0, dm_v = 0;
    rhumb_ratio(phi1, phi2, e, ratio, dpsi_v, dm_v);
    const double dlam = s12 * sa / ratio;  // radians
    out.lat2 = phi2 / kDegree;
    out.lon2 = normalize_angle(normalize_angle(lon1) + dlam / kDegree);
    return out;
}

}  // namespace jage::core::geo
