#include "jage/core/geo.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "jage/core/detmath.hpp"

// Contraction off: every operation rounds on its own, bit-identical on every compiler and CPU.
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
double sq(double x) noexcept { return x * x; }
}  // namespace

Vec3d add(const Vec3d& a, const Vec3d& b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3d sub(const Vec3d& a, const Vec3d& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3d scale(const Vec3d& a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
double dot(const Vec3d& a, const Vec3d& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3d cross(const Vec3d& a, const Vec3d& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length(const Vec3d& a) noexcept { return std::sqrt(dot(a, a)); }

Vec3d mul(const Mat3d& m, const Vec3d& v) noexcept {
    const double* r = m.m;
    return {r[0] * v.x + r[1] * v.y + r[2] * v.z, r[3] * v.x + r[4] * v.y + r[5] * v.z, r[6] * v.x + r[7] * v.y + r[8] * v.z};
}
Vec3d mul_transposed(const Mat3d& m, const Vec3d& v) noexcept {
    const double* r = m.m;
    return {r[0] * v.x + r[3] * v.y + r[6] * v.z, r[1] * v.x + r[4] * v.y + r[7] * v.z, r[2] * v.x + r[5] * v.y + r[8] * v.z};
}
Mat3d mul(const Mat3d& a, const Mat3d& b) noexcept {
    Mat3d out;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
    return out;
}
Mat3d transpose(const Mat3d& m) noexcept {
    Mat3d out;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out.m[i * 3 + j] = m.m[j * 3 + i];
    return out;
}
Quatd mul(const Quatd& a, const Quatd& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
Quatd normalize(const Quatd& q) noexcept {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!(n > 0)) return {};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
Mat3d to_matrix(const Quatd& q) noexcept {
    const double x = q.x, y = q.y, z = q.z, w = q.w;
    Mat3d r;
    r.m[0] = 1 - 2 * (y * y + z * z); r.m[1] = 2 * (x * y - z * w); r.m[2] = 2 * (x * z + y * w);
    r.m[3] = 2 * (x * y + z * w); r.m[4] = 1 - 2 * (x * x + z * z); r.m[5] = 2 * (y * z - x * w);
    r.m[6] = 2 * (x * z - y * w); r.m[7] = 2 * (y * z + x * w); r.m[8] = 1 - 2 * (x * x + y * y);
    return r;
}
Vec3d rotate(const Quatd& q, const Vec3d& v) noexcept {
    // v + 2 w (u x v) + 2 u x (u x v), u = (x, y, z)
    const Vec3d u{q.x, q.y, q.z};
    const Vec3d t = scale(cross(u, v), 2);
    return add(add(v, scale(t, q.w)), cross(u, t));
}
Quatd to_quat(const Mat3d& m) noexcept {
    // Shepperd: pick the largest of 4w^2, 4x^2, 4y^2, 4z^2 to divide by
    const double* r = m.m;
    const double trace = r[0] + r[4] + r[8];
    Quatd q;
    if (trace >= r[0] && trace >= r[4] && trace >= r[8]) {
        const double s = std::sqrt(1 + trace) * 2;  // 4w
        q = {(r[7] - r[5]) / s, (r[2] - r[6]) / s, (r[3] - r[1]) / s, s / 4};
    } else if (r[0] >= r[4] && r[0] >= r[8]) {
        const double s = std::sqrt(1 + r[0] - r[4] - r[8]) * 2;  // 4x
        q = {s / 4, (r[1] + r[3]) / s, (r[2] + r[6]) / s, (r[7] - r[5]) / s};
    } else if (r[4] >= r[8]) {
        const double s = std::sqrt(1 + r[4] - r[0] - r[8]) * 2;  // 4y
        q = {(r[1] + r[3]) / s, s / 4, (r[5] + r[7]) / s, (r[2] - r[6]) / s};
    } else {
        const double s = std::sqrt(1 + r[8] - r[0] - r[4]) * 2;  // 4z
        q = {(r[2] + r[6]) / s, (r[5] + r[7]) / s, s / 4, (r[3] - r[1]) / s};
    }
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    return normalize(q);
}

void sincosd(double deg, double& s, double& c) noexcept {
    // GeographicLib's order: a non-finite angle must not reach the int conversion below
    if (!std::isfinite(deg)) {
        s = c = std::numeric_limits<double>::quiet_NaN();
        return;
    }
    // exact: fmod is exact, q is a whole number of quadrants, r - 90 q is exact
    double r = std::fmod(deg, 360.0);
    const double q = std::round(r / 90);
    r -= 90 * q;
    r *= kDegree;
    const double sr = dm::sin(r), cr = dm::cos(r);
    const int quadrant = ((static_cast<int>(q) % 4) + 4) % 4;
    switch (quadrant) {
        case 0: s = sr; c = cr; break;
        case 1: s = cr; c = -sr; break;
        case 2: s = -sr; c = -cr; break;
        default: s = -cr; c = sr; break;
    }
    c += 0;  // -0 to +0
    if (s == 0) s = std::copysign(s, deg);
}

double atan2d(double y, double x) noexcept {
    int q = 0;
    if (std::fabs(y) > std::fabs(x)) { std::swap(x, y); q = 2; }
    if (std::signbit(x)) { x = -x; ++q; }
    double ang = dm::atan2(y, x) / kDegree;
    switch (q) {
        case 1: ang = std::copysign(180.0, y) - ang; break;
        case 2: ang = 90 - ang; break;
        case 3: ang = -90 + ang; break;
        default: break;
    }
    return ang;
}

double normalize_angle(double deg) noexcept {
    double r = std::fmod(deg, 360.0);
    if (r > 180) r -= 360;
    else if (r < -180) r += 360;
    return std::fabs(r) == 180 ? std::copysign(180.0, deg) : r;
}

Vec3d to_ecef(const Geodetic& g, const Ellipsoid& e) noexcept {
    double sphi = 0, cphi = 0, slam = 0, clam = 0;
    sincosd(std::clamp(g.lat, -90.0, 90.0), sphi, cphi);
    sincosd(g.lon, slam, clam);
    const double e2 = e.e2();
    const double n = e.a / std::sqrt(1 - e2 * sq(sphi));
    const double z = ((1 - e2) * n + g.height) * sphi;
    const double r = (n + g.height) * cphi;
    return {r * clam, r * slam, z};
}

Geodetic to_geodetic(const Vec3d& ecef, const Ellipsoid& e) noexcept {
    if (std::isnan(ecef.x) || std::isnan(ecef.y) || std::isnan(ecef.z)) {
        const double nan = std::numeric_limits<double>::quiet_NaN();  // detmath maps NaN to 0: propagate it here instead
        return {nan, nan, nan};
    }
    // Vermeille (2002, 2011) as rearranged by Karney (arXiv:1102.1215 appendix B)
    const double X = ecef.x, Y = ecef.y, Z = ecef.z;
    const double f = e.f, a = e.a, e2 = e.e2(), e2m = sq(1 - f), e2a = std::fabs(e2), e4a = sq(e2);
    const double maxrad = 2 * a / std::numeric_limits<double>::epsilon();
    double R = dm::hypot(X, Y);
    double slam = R != 0 ? Y / R : 0, clam = R != 0 ? X / R : 1;
    double h = dm::hypot(R, Z);  // distance to the centre
    double sphi = 0, cphi = 0;
    if (h > maxrad) {
        // far away: the earth is a point
        R = dm::hypot(X / 2, Y / 2);
        slam = R != 0 ? (Y / 2) / R : 0;
        clam = R != 0 ? (X / 2) / R : 1;
        const double H = dm::hypot(Z / 2, R);
        sphi = (Z / 2) / H;
        cphi = R / H;
    } else if (e4a == 0) {
        // a sphere; the centre maps to the north pole as with an ellipsoid
        const double H = dm::hypot(h == 0 ? 1 : Z, R);
        sphi = (h == 0 ? 1 : Z) / H;
        cphi = R / H;
        h -= a;
    } else {
        // oblate (WGS84); prolate spheroids swap p and q
        double p = sq(R / a), q = e2m * sq(Z / a);
        const double r = (p + q - e4a) / 6;
        if (f < 0) std::swap(p, q);
        if (!(e4a * q == 0 && r <= 0)) {
            const double S = e4a * p * q / 4;  // S = r^3 s
            const double r2 = sq(r), r3 = r * r2;
            const double disc = S * (2 * r3 + S);
            double u = r;
            if (disc >= 0) {
                double T3 = S + r3;
                T3 += T3 < 0 ? -std::sqrt(disc) : std::sqrt(disc);  // T3 = (r t)^3, sign chosen against cancellation
                const double T = dm::cbrt(T3);                      // T = r t
                u += T + (T != 0 ? r2 / T : 0);
            } else {
                const double ang = dm::atan2(std::sqrt(-disc), -(S + r3));  // T complex, u real
                u += 2 * r * dm::cos(ang / 3);
            }
            const double v = std::sqrt(sq(u) + e4a * q);                      // positive
            const double uv = u < 0 ? e4a * q / (v - u) : u + v;             // u + v, positive
            const double w = std::fmax(0.0, e2a * (uv - q) / (2 * v));
            const double k = uv / (std::sqrt(uv + sq(w)) + w);
            const double k1 = f >= 0 ? k : k - e2, k2 = f >= 0 ? k + e2 : k;
            const double d = k1 * R / k2;
            const double H = dm::hypot(Z / k1, R / k2);
            sphi = (Z / k1) / H;
            cphi = (R / k2) / H;
            h = (1 - e2m / k1) * dm::hypot(d, Z);
        } else {
            // on the equatorial plane inside the evolute: the limits of the general formulas
            const double zz = std::sqrt((f >= 0 ? e4a - p : p) / e2m), xx = std::sqrt(f < 0 ? e4a - p : p);
            const double H = dm::hypot(zz, xx);
            sphi = zz / H;
            cphi = xx / H;
            if (Z < 0) sphi = -sphi;
            h = -a * (f >= 0 ? e2m : 1) * H / e2a;
        }
    }
    return {atan2d(sphi, cphi), atan2d(slam, clam), h};
}

double meridional_radius(double lat, const Ellipsoid& e) noexcept {
    double s = 0, c = 0;
    sincosd(lat, s, c);
    const double w2 = 1 - e.e2() * sq(s);
    return e.a * (1 - e.e2()) / (w2 * std::sqrt(w2));
}
double prime_vertical_radius(double lat, const Ellipsoid& e) noexcept {
    double s = 0, c = 0;
    sincosd(lat, s, c);
    return e.a / std::sqrt(1 - e.e2() * sq(s));
}
double radius_along(double lat, double azimuth, const Ellipsoid& e) noexcept {
    double sa = 0, ca = 0;
    sincosd(azimuth, sa, ca);
    return 1 / (sq(ca) / meridional_radius(lat, e) + sq(sa) / prime_vertical_radius(lat, e));
}
double gaussian_radius(double lat, const Ellipsoid& e) noexcept { return std::sqrt(meridional_radius(lat, e) * prime_vertical_radius(lat, e)); }

LocalFrame enu_frame(const Geodetic& origin, const Ellipsoid& e) noexcept {  // NaN rows and origin for a non-finite point
    double sphi = 0, cphi = 0, slam = 0, clam = 0;
    sincosd(std::clamp(origin.lat, -90.0, 90.0), sphi, cphi);
    sincosd(origin.lon, slam, clam);
    LocalFrame f;
    f.origin = to_ecef(origin, e);
    f.enu.m[0] = -slam; f.enu.m[1] = clam; f.enu.m[2] = 0;                           // east
    f.enu.m[3] = -sphi * clam; f.enu.m[4] = -sphi * slam; f.enu.m[5] = cphi;         // north
    f.enu.m[6] = cphi * clam; f.enu.m[7] = cphi * slam; f.enu.m[8] = sphi;           // up
    return f;
}
LocalFrame enu_frame_at(const Vec3d& origin_ecef, const Ellipsoid& e) noexcept {
    LocalFrame f = enu_frame(to_geodetic(origin_ecef, e), e);
    f.origin = origin_ecef;  // exactly the point, not its round trip
    return f;
}
Vec3d to_enu(const LocalFrame& f, const Vec3d& ecef) noexcept { return mul(f.enu, sub(ecef, f.origin)); }
Vec3d from_enu(const LocalFrame& f, const Vec3d& enu) noexcept { return add(f.origin, mul_transposed(f.enu, enu)); }
Vec3d enu_to_engine(const Vec3d& enu) noexcept { return {enu.x, enu.z, -enu.y}; }
Vec3d engine_to_enu(const Vec3d& local) noexcept { return {local.x, -local.z, local.y}; }
Mat3d engine_rotation(const LocalFrame& f) noexcept {
    const double* r = f.enu.m;
    Mat3d m;
    m.m[0] = r[0]; m.m[1] = r[1]; m.m[2] = r[2];     // x: east
    m.m[3] = r[6]; m.m[4] = r[7]; m.m[5] = r[8];     // y: up
    m.m[6] = -r[3]; m.m[7] = -r[4]; m.m[8] = -r[5];  // z: south
    return m;
}
Vec3d to_local(const LocalFrame& f, const Vec3d& ecef) noexcept { return enu_to_engine(to_enu(f, ecef)); }
Vec3d from_local(const LocalFrame& f, const Vec3d& local) noexcept { return from_enu(f, engine_to_enu(local)); }
Vec3d transfer(const LocalFrame& from, const LocalFrame& to, const Vec3d& local) noexcept { return to_local(to, from_local(from, local)); }
Quatd transfer_rotation(const LocalFrame& from, const LocalFrame& to) noexcept {
    return to_quat(mul(engine_rotation(to), transpose(engine_rotation(from))));
}

double effective_radius(double radius, double k) noexcept { return radius * k; }
double refraction_k(double gradient_n_per_km, double radius) noexcept {
    // 1 / (k a) = 1 / a + dn/dh, dn/dh = gradient * 1e-6 per 1000 m
    return 1 / (1 + radius * gradient_n_per_km * 1e-9);
}
namespace {
double horizon_angle(double height, double re) noexcept {
    // tangent angle: cos = re / (re + h), sin = sqrt(h (2 re + h)) / (re + h)
    if (!(height > 0)) return 0;
    return dm::atan2(std::sqrt(height * (2 * re + height)), re);
}
}  // namespace
double horizon_distance(double height, double k, double radius) noexcept {
    const double re = effective_radius(radius, k);
    return re * horizon_angle(height, re);
}
double radar_horizon(double antenna_height, double target_height, double k, double radius) noexcept {
    return horizon_distance(antenna_height, k, radius) + horizon_distance(target_height, k, radius);
}
double horizon_dip(double height, double k, double radius) noexcept {
    return horizon_angle(height, effective_radius(radius, k)) / kDegree;
}
double hidden_height(double height, double distance, double k, double radius) noexcept {
    const double re = effective_radius(radius, k);
    const double beyond = distance - re * horizon_angle(height, re);
    if (!(beyond > 0)) return 0;
    // ray height past the tangent at central angle x:re (sec x - 1) = 2 re sin^2(x/2) / cos x
    const double x = beyond / re;
    return 2 * re * sq(dm::sin(x / 2)) / dm::cos(x);
}

LineOfSight line_of_sight(const Geodetic& a, const Geodetic& b, double k) noexcept {
    LineOfSight out;
    const GeodesicInverse g = geodesic_inverse(a.lat, a.lon, b.lat, b.lon);
    out.distance = g.s12;
    // radius of curvature along the geodesic at its midpoint
    const GeodesicDirect mid = geodesic_direct(a.lat, a.lon, g.azi1, g.s12 / 2);
    out.radius = effective_radius(radius_along(mid.lat2, mid.azi2), k);
    const double re = out.radius;
    const double h1 = std::fmax(a.height, 0.0), h2 = std::fmax(b.height, 0.0);
    out.horizon = re * (horizon_angle(h1, re) + horizon_angle(h2, re));
    // the straight segment between the two points over the sphere: its lowest radius
    const double theta = out.distance / re;
    const double r1 = re + a.height, r2 = re + b.height;
    const Vec3d p1{r1, 0, 0}, p2{r2 * dm::cos(theta), r2 * dm::sin(theta), 0};
    const Vec3d d = sub(p2, p1);
    const double len2 = dot(d, d);
    double t = len2 > 0 ? -dot(p1, d) / len2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const Vec3d closest = add(p1, scale(d, t));
    out.clearance = length(closest) - re;
    out.visible = out.clearance >= 0;
    return out;
}

namespace {
// 0 counts as 1; kMaxTileRows keeps 2 rows cos(lat) columns below 2^31
std::int32_t rows_of(const TileGrid& g) noexcept { return static_cast<std::int32_t>(std::clamp<std::uint32_t>(g.rows, 1u, kMaxTileRows)); }
double band_height(const TileGrid& g) noexcept { return 180.0 / static_cast<double>(rows_of(g)); }
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
}  // namespace

std::int32_t tile_rows(const TileGrid& g) noexcept { return rows_of(g); }

bool tile_valid(const TileGrid& g, const TileKey& k) noexcept {
    return k.row >= 0 && k.row < rows_of(g) && k.col >= 0 && k.col < tile_columns(g, k.row);
}

std::int32_t tile_columns(const TileGrid& g, std::int32_t row) noexcept {
    const std::int32_t rows = rows_of(g);
    row = std::clamp(row, 0, rows - 1);
    const double centre = -90 + (static_cast<double>(row) + 0.5) * band_height(g);
    double s = 0, c = 0;
    sincosd(centre, s, c);
    const double cols = std::round(2 * static_cast<double>(rows) * c);
    return cols < 1 ? 1 : static_cast<std::int32_t>(cols);
}

TileKey tile_of(const TileGrid& g, double lat, double lon) noexcept {
    if (!std::isfinite(lat) || !std::isfinite(lon)) return TileKey{-1, -1};  // no tile: the casts below need finite values
    const std::int32_t rows = rows_of(g);
    const double band = band_height(g);
    double row = std::floor((std::clamp(lat, -90.0, 90.0) + 90) / band);
    row = std::clamp(row, 0.0, static_cast<double>(rows - 1));
    TileKey k;
    k.row = static_cast<std::int32_t>(row);
    const std::int32_t cols = tile_columns(g, k.row);
    double from_west = normalize_angle(lon) + 180;  // [0, 360]
    if (from_west >= 360) from_west -= 360;
    const double col = std::floor(from_west * static_cast<double>(cols) / 360);
    k.col = static_cast<std::int32_t>(std::clamp(col, 0.0, static_cast<double>(cols - 1)));
    return k;
}

TileBounds tile_bounds(const TileGrid& g, const TileKey& k) noexcept {
    if (!tile_valid(g, k)) return TileBounds{kNaN, kNaN, kNaN, kNaN};
    const double band = band_height(g);
    const std::int32_t cols = tile_columns(g, k.row);
    const double width = 360.0 / static_cast<double>(cols);
    TileBounds b;
    b.lat0 = -90 + static_cast<double>(k.row) * band;
    b.lat1 = -90 + static_cast<double>(k.row + 1) * band;
    b.lon0 = -180 + static_cast<double>(k.col) * width;
    b.lon1 = -180 + static_cast<double>(k.col + 1) * width;
    return b;
}

Geodetic tile_center(const TileGrid& g, const TileKey& k) noexcept {
    const TileBounds b = tile_bounds(g, k);
    return {(b.lat0 + b.lat1) / 2, (b.lon0 + b.lon1) / 2, 0};
}

LocalFrame tile_frame(const TileGrid& g, const TileKey& k, const Ellipsoid& e) noexcept { return enu_frame(tile_center(g, k), e); }

}  // namespace jage::core::geo
