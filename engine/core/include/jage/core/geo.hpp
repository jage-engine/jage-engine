#pragma once
#include <cstdint>

#include "jage/core/lifetime.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Angles in degrees (azimuth clockwise from north), lengths in metres.
namespace jage::core::geo {

// m[row * 3 + column]
struct Mat3d { double m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; };

[[nodiscard]] Vec3d add(const Vec3d& a, const Vec3d& b) noexcept;
[[nodiscard]] Vec3d sub(const Vec3d& a, const Vec3d& b) noexcept;
[[nodiscard]] Vec3d scale(const Vec3d& a, double s) noexcept;
[[nodiscard]] double dot(const Vec3d& a, const Vec3d& b) noexcept;
[[nodiscard]] Vec3d cross(const Vec3d& a, const Vec3d& b) noexcept;
[[nodiscard]] double length(const Vec3d& a) noexcept;
[[nodiscard]] Vec3d mul(const Mat3d& m, const Vec3d& v) noexcept;             // m v
[[nodiscard]] Vec3d mul_transposed(const Mat3d& m, const Vec3d& v) noexcept;  // m^T v
[[nodiscard]] Mat3d mul(const Mat3d& a, const Mat3d& b) noexcept;             // a b
[[nodiscard]] Mat3d transpose(const Mat3d& m) noexcept;
[[nodiscard]] Quatd mul(const Quatd& a, const Quatd& b) noexcept;             // the rotation b, then a
[[nodiscard]] Quatd normalize(const Quatd& q) noexcept;                        // the identity for a zero quaternion
[[nodiscard]] Vec3d rotate(const Quatd& q, const Vec3d& v) noexcept;
[[nodiscard]] Mat3d to_matrix(const Quatd& q) noexcept;                        // of a unit quaternion
[[nodiscard]] Quatd to_quat(const Mat3d& m) noexcept;                          // of a rotation matrix (Shepperd's method), w >= 0

struct Ellipsoid {
    double a = 6378137.0;
    double f = 1.0 / 298.257223563;
    [[nodiscard]] constexpr double b() const noexcept { return a * (1 - f); }        // polar radius
    [[nodiscard]] constexpr double e2() const noexcept { return f * (2 - f); }       // first eccentricity squared
    [[nodiscard]] constexpr double ep2() const noexcept { return e2() / ((1 - f) * (1 - f)); }  // second eccentricity squared
    [[nodiscard]] constexpr double n() const noexcept { return f / (2 - f); }        // third flattening
};
// NGA.STND.0036 / NIMA TR8350.2
inline constexpr Ellipsoid kWgs84{6378137.0, 1.0 / 298.257223563};

// degrees, degrees, metres above the ellipsoid
struct Geodetic {
    double lat = 0;
    double lon = 0;
    double height = 0;
};

// Vermeille (2002) as changed by Karney (arXiv:1102.1215 B); 7 nm within 5000 km of the surface.
[[nodiscard]] Vec3d to_ecef(const Geodetic& g, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] Geodetic to_geodetic(const Vec3d& ecef, const Ellipsoid& e = kWgs84) noexcept;

// radius_along: Euler, 1 / R = cos^2 az / M + sin^2 az / N
[[nodiscard]] double meridional_radius(double lat, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] double prime_vertical_radius(double lat, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] double radius_along(double lat, double azimuth, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] double gaussian_radius(double lat, const Ellipsoid& e = kWgs84) noexcept;
// IUGG mean radius R1 = (2a + b) / 3
[[nodiscard]] constexpr double mean_radius(const Ellipsoid& e = kWgs84) noexcept { return (2 * e.a + e.b()) / 3; }

// Engine axes: x = east, y = up, z = south (right-handed, the camera looks down -z).
struct LocalFrame {
    Vec3d origin;
    Mat3d enu;  // rows: east, north, up, each a unit vector in ECEF
};
[[nodiscard]] LocalFrame enu_frame(const Geodetic& origin, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] LocalFrame enu_frame_at(const Vec3d& origin_ecef, const Ellipsoid& e = kWgs84) noexcept;  // the level frame at a point
[[nodiscard]] Vec3d to_enu(const LocalFrame& f, const Vec3d& ecef) noexcept;
[[nodiscard]] Vec3d from_enu(const LocalFrame& f, const Vec3d& enu) noexcept;
[[nodiscard]] Vec3d enu_to_engine(const Vec3d& enu) noexcept;     // (e, n, u) -> (e, u, -n)
[[nodiscard]] Vec3d engine_to_enu(const Vec3d& local) noexcept;   // (x, y, z) -> (x, -z, y)
[[nodiscard]] Mat3d engine_rotation(const LocalFrame& f) noexcept;  // ECEF into engine-local axes (rows x, y, z)
[[nodiscard]] Vec3d to_local(const LocalFrame& f, const Vec3d& ecef) noexcept;
[[nodiscard]] Vec3d from_local(const LocalFrame& f, const Vec3d& local) noexcept;
[[nodiscard]] Vec3d transfer(const LocalFrame& from, const LocalFrame& to, const Vec3d& local) noexcept;
[[nodiscard]] Quatd transfer_rotation(const LocalFrame& from, const LocalFrame& to) noexcept;  // the rotation part of transfer

// Karney, J. Geodesy 87, 43-55 (2013), doi 10.1007/s00190-012-0578-z; series of order 6.
struct GeodesicInverse {
    double s12 = 0;   // distance, metres
    double azi1 = 0;  // azimuth at point 1, degrees clockwise from north, (-180, 180]
    double azi2 = 0;  // forward azimuth at point 2
    double a12 = 0;   // arc length on the auxiliary sphere, degrees
    double m12 = 0;   // reduced length, metres
};
struct GeodesicDirect {
    double lat2 = 0, lon2 = 0;  // degrees, longitude in [-180, 180]
    double azi2 = 0;            // forward azimuth at point 2
    double a12 = 0;             // arc length on the auxiliary sphere, degrees
    double m12 = 0;             // reduced length, metres
};
class Geodesic {
public:
    explicit Geodesic(const Ellipsoid& e = kWgs84) noexcept;
    [[nodiscard]] GeodesicInverse inverse(double lat1, double lon1, double lat2, double lon2) const noexcept;
    [[nodiscard]] GeodesicDirect direct(double lat1, double lon1, double azi1, double s12) const noexcept;
    [[nodiscard]] const Ellipsoid& ellipsoid() const noexcept JAGE_LIFETIMEBOUND { return e_; }

private:
    double a3f(double eps) const noexcept;
    void c3f(double eps, double c[]) const noexcept;
    double inverse_start(double sbet1, double cbet1, double dn1, double sbet2, double cbet2, double dn2, double lam12, double slam12,
                         double clam12, double& salp1, double& calp1, double& salp2, double& calp2, double& dnm, double ca[]) const noexcept;
    double lambda12(double sbet1, double cbet1, double dn1, double sbet2, double cbet2, double dn2, double salp1, double calp1,
                    double slam120, double clam120, double& salp2, double& calp2, double& sig12, double& ssig1, double& csig1,
                    double& ssig2, double& csig2, double& eps, double& domg12, bool diffp, double& dlam12, double ca[]) const noexcept;
    void lengths(double eps, double sig12, double ssig1, double csig1, double dn1, double ssig2, double csig2, double dn2,
                 double* s12b, double* m12b, double ca[], double* m0) const noexcept;

    Ellipsoid e_;
    double a_, f_, f1_, e2_, ep2_, n_, b_, etol2_;
    double a3x_[6]{}, c3x_[15]{};
};
[[nodiscard]] const Geodesic& wgs84_geodesic() noexcept;  // a shared WGS84 instance
[[nodiscard]] GeodesicInverse geodesic_inverse(double lat1, double lon1, double lat2, double lon2) noexcept;  // WGS84
[[nodiscard]] GeodesicDirect geodesic_direct(double lat1, double lon1, double azi1, double s12) noexcept;   // WGS84
[[nodiscard]] double distance(const Geodetic& a, const Geodetic& b) noexcept;
[[nodiscard]] double bearing(const Geodetic& a, const Geodetic& b) noexcept;

// Azimuth atan2(dlon, dpsi) with the isometric latitude psi, distance |dm / cos(azimuth)|.
struct RhumbInverse {
    double s12 = 0;    // metres
    double azi12 = 0;  // constant azimuth, degrees (-180, 180]
};
struct RhumbDirect {
    double lat2 = 0, lon2 = 0;
    bool reaches_pole = false;  // the line passes a pole first: lat2 is +-90 and lon2 the start longitude
};
[[nodiscard]] RhumbInverse rhumb_inverse(double lat1, double lon1, double lat2, double lon2, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] RhumbDirect rhumb_direct(double lat1, double lon1, double azi12, double s12, const Ellipsoid& e = kWgs84) noexcept;
[[nodiscard]] double meridian_arc(double lat, const Ellipsoid& e = kWgs84) noexcept;  // metres from the equator, signed

// Effective earth radius R_e = k R (ITU-R P.834-4 section 2); k = 4/3 is the standard atmosphere.
inline constexpr double kStandardRefraction = 4.0 / 3.0;
[[nodiscard]] double effective_radius(double radius, double k) noexcept;
// ITU-R P.834-4 eq. 3: the standard gradient -40 N/km gives k = 1.342 on the mean radius.
[[nodiscard]] double refraction_k(double gradient_n_per_km, double radius = mean_radius()) noexcept;

[[nodiscard]] double horizon_distance(double height, double k = kStandardRefraction, double radius = mean_radius()) noexcept;
[[nodiscard]] double radar_horizon(double antenna_height, double target_height, double k = kStandardRefraction,
                                   double radius = mean_radius()) noexcept;
[[nodiscard]] double horizon_dip(double height, double k = kStandardRefraction, double radius = mean_radius()) noexcept;
// 0 while the target base is inside the horizon
[[nodiscard]] double hidden_height(double height, double distance, double k = kStandardRefraction, double radius = mean_radius()) noexcept;

// A sphere of k times the radius of curvature along the geodesic at its midpoint latitude.
struct LineOfSight {
    bool visible = false;
    double distance = 0;   // geodesic distance, metres
    double clearance = 0;  // lowest height of the straight ray above the effective sphere, metres (negative: blocked)
    double horizon = 0;    // sum of both horizon distances, metres (visible iff distance <= horizon)
    double radius = 0;     // the effective radius used, metres
};
[[nodiscard]] LineOfSight line_of_sight(const Geodetic& a, const Geodetic& b, double k = kStandardRefraction) noexcept;

// `rows` latitude bands from the south pole, max(1, round(2 rows cos(band centre))) columns each.
inline constexpr std::uint32_t kMaxTileRows = 1u << 29;  // 0.34 micro-degree bands; the column count stays below 2^31
struct TileGrid {
    std::uint32_t rows = 18000;  // 0.01 degree bands, about 1.1 km; 0 counts as 1 and more than kMaxTileRows as kMaxTileRows
};
struct TileKey {
    std::int32_t row = 0, col = 0;
    friend bool operator==(const TileKey&, const TileKey&) = default;
};
struct TileBounds {
    double lat0 = 0, lat1 = 0, lon0 = 0, lon1 = 0;  // degrees, [lat0, lat1) x [lon0, lon1)
};
[[nodiscard]] std::int32_t tile_rows(const TileGrid& g) noexcept;  // the row count every tile function uses (clamped)
[[nodiscard]] std::int32_t tile_columns(const TileGrid& g, std::int32_t row) noexcept;  // the row is clamped into the grid
[[nodiscard]] bool tile_valid(const TileGrid& g, const TileKey& k) noexcept;
// {-1, -1} for a non-finite input; bounds, centre and frame of an invalid key are NaN.
[[nodiscard]] TileKey tile_of(const TileGrid& g, double lat, double lon) noexcept;
[[nodiscard]] TileBounds tile_bounds(const TileGrid& g, const TileKey& k) noexcept;
[[nodiscard]] Geodetic tile_center(const TileGrid& g, const TileKey& k) noexcept;
[[nodiscard]] LocalFrame tile_frame(const TileGrid& g, const TileKey& k, const Ellipsoid& e = kWgs84) noexcept;

// Exact reduction in degrees; a NaN or infinite angle gives NaN.
void sincosd(double deg, double& s, double& c) noexcept;
[[nodiscard]] double atan2d(double y, double x) noexcept;  // degrees, (-180, 180]
[[nodiscard]] double normalize_angle(double deg) noexcept;  // [-180, 180], -180 only for a negative argument

}  // namespace jage::core::geo

JAGE_FP_STRICT_END
