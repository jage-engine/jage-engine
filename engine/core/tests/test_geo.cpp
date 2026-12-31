#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/test/test.hpp"

namespace g = jage::core::geo;
using jage::core::Quatd;
using jage::core::Vec3d;

namespace {
double dms(double d, double m, double s) { return d + m / 60 + s / 3600; }
double dist(const Vec3d& a, const Vec3d& b) { return g::length(g::sub(a, b)); }
bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }
constexpr double kArcsecond = 1.0 / 3600;
}  // namespace

JAGE_TEST(geo, published_reference_values) {
    // GeographicLib CartConvert(1) examples (geographiclib.sourceforge.io/C++/doc/CartConvert.1.html), printed to 1 cm
    const Vec3d p = g::to_ecef({33.3, 44.4, 6000});
    JAGE_CHECK(near(p.x, 3816209.60, 0.005) && near(p.y, 3737108.55, 0.005) && near(p.z, 3485109.57, 0.005));
    // plain doubles give 37288.97320 33374.29495 5783.64662: the page's up value is 7 mm short
    const Vec3d enu = g::to_enu(g::enu_frame({33, 44, 20}), p);
    JAGE_CHECK(near(enu.x, 37288.97, 0.005) && near(enu.y, 33374.29, 0.005) && near(enu.z, 5783.64, 0.01));
    JAGE_CHECK(near(enu.x, 37288.97319662, 1e-6) && near(enu.y, 33374.29494690, 1e-6) && near(enu.z, 5783.64661552, 1e-6));
    const g::Geodetic r = g::to_geodetic({30000, 30000, 0});
    JAGE_CHECK(near(r.lat, 6.483, 0.0005) && r.lon == 45 && near(r.height, -6335709.73, 0.005));
    // GeodSolve(1): JFK to Singapore Changi, azimuths to 0.1 arcsecond, distance to 1 m
    const double lat1 = dms(40, 38, 23), lon1 = -dms(73, 46, 44), lat2 = dms(1, 21, 33), lon2 = dms(103, 59, 22);
    const g::GeodesicInverse gi = g::geodesic_inverse(lat1, lon1, lat2, lon2);
    JAGE_CHECK(near(gi.azi1, dms(3, 18, 29.9), 0.05 * kArcsecond) && near(gi.azi2, dms(177, 29, 9.2), 0.05 * kArcsecond) && near(gi.s12, 15347628, 0.5));
    // RhumbSolve(1): the same route as a rhumb line, and its waypoints every 2000 km to 0.1 arcsecond
    const g::RhumbInverse ri = g::rhumb_inverse(lat1, lon1, lat2, lon2);
    JAGE_CHECK(near(ri.azi12, dms(103, 34, 58.2), 0.05 * kArcsecond) && near(ri.s12, 18523563, 0.5));
    const double waypoints[][2] = {{dms(40, 38, 23.0), -dms(73, 46, 44.0)}, {dms(36, 24, 30.3), -dms(51, 28, 26.4)}, {dms(32, 10, 26.8), -dms(30, 20, 57.3)},
                                   {dms(27, 56, 13.2), -dms(10, 10, 54.2)}, {dms(23, 41, 50.1), dms(9, 12, 45.5)},   {dms(19, 27, 18.7), dms(27, 59, 22.1)},
                                   {dms(15, 12, 40.2), dms(46, 17, 1.1)},   {dms(10, 57, 55.9), dms(64, 12, 52.8)},  {dms(6, 43, 7.3), dms(81, 53, 28.8)},
                                   {dms(2, 28, 16.2), dms(99, 24, 54.5)},   {-dms(1, 46, 36.0), dms(116, 52, 59.7)}};
    for (int i = 0; i <= 10; ++i) {
        const g::RhumbDirect d = g::rhumb_direct(lat1, lon1, dms(103, 34, 58.2), i * 2e6);
        JAGE_CHECK(!d.reaches_pole && near(d.lat2, waypoints[i][0], 0.051 * kArcsecond) && near(d.lon2, waypoints[i][1], 0.051 * kArcsecond));
    }
    // the WGS84 quarter meridian, 10 001 965.729 m
    JAGE_CHECK(near(g::meridian_arc(90), 10001965.729, 0.001) && g::meridian_arc(-90) == -g::meridian_arc(90) && g::meridian_arc(0) == 0);
    // a rhumb line along a parallel is the parallel: N cos(lat) times the longitude difference, azimuth 90
    const g::RhumbInverse parallel = g::rhumb_inverse(54.5, 10, 54.5, 12);
    double s54 = 0, c54 = 0;
    g::sincosd(54.5, s54, c54);
    JAGE_CHECK(near(parallel.azi12, 90, 1e-12) && near(parallel.s12, g::prime_vertical_radius(54.5) * c54 * 2 * 3.14159265358979323846 / 180, 1e-6));
    // to a pole the rhumb line is the meridian
    const g::RhumbInverse pole = g::rhumb_inverse(80, 20, 90, 0);
    JAGE_CHECK(pole.azi12 == 0 && near(pole.s12, g::meridian_arc(90) - g::meridian_arc(80), 1e-6));
    JAGE_CHECK(g::rhumb_direct(80, 20, 0, 2e6).reaches_pole && g::rhumb_direct(80, 20, 0, 2e6).lat2 == 90);
    // the direct problem inverts the inverse problem, nearly east-west lines included (the divided difference)
    jage::core::Rng rr = jage::core::Rng::stream(108, "core.geo", 2, 0);
    double worst_rhumb = 0;
    for (int i = 0; i < 20000; ++i) {
        const double la1 = rr.uniform(-85, 85), lo1 = rr.uniform(-180, 180);
        const double la2 = i % 3 == 0 ? la1 + rr.uniform(-1e-7, 1e-7) : rr.uniform(-85, 85), lo2 = rr.uniform(-180, 180);
        const g::RhumbInverse inv = g::rhumb_inverse(la1, lo1, std::clamp(la2, -85.0, 85.0), lo2);
        const g::RhumbDirect dir = g::rhumb_direct(la1, lo1, inv.azi12, inv.s12);
        worst_rhumb = std::max({worst_rhumb, std::fabs(dir.lat2 - std::clamp(la2, -85.0, 85.0)), std::fabs(g::normalize_angle(dir.lon2 - lo2))});
    }
    std::printf("    rhumb direct after inverse: worst %.3g degrees\n", worst_rhumb);
    JAGE_CHECK(worst_rhumb < 1e-9);  // 0.1 mm
    // the radar horizon rule of thumb for k = 4/3: d = 4.12 (sqrt(h1) + sqrt(h2)) km with heights in metres
    const double rh = g::radar_horizon(20, 10);
    JAGE_CHECK(near(rh, 4120 * (std::sqrt(20.0) + std::sqrt(10.0)), 0.005 * rh));
    JAGE_CHECK(rh > 20000 && rh < 35000);  // the 20 to 30 km radar ranges
    // ITU-R P.834-4: the standard gradient of -40 N/km gives k close to 4/3
    JAGE_CHECK(near(g::refraction_k(-40), 1.342, 0.001) && g::refraction_k(0) == 1);
}

JAGE_TEST(geo, ecef_round_trips_below_a_millimetre_everywhere) {
    jage::core::Rng rng = jage::core::Rng::stream(108, "core.geo", 0, 0);
    double worst = 0, worst_pole = 0;
    for (int i = 0; i < 200000; ++i) {
        g::Geodetic a{rng.uniform(-90, 90), rng.uniform(-180, 180), rng.uniform(-10000, 5000000)};
        if (i % 4 == 0) a.lat = (i % 8 == 0 ? 90 : -90) - std::copysign(std::ldexp(1.0, -(i % 60)), i % 8 == 0 ? 1.0 : -1.0);  // up to the poles
        if (i % 1000 == 0) a.height = rng.uniform(-6000000, -10000);  // deep inside the earth
        const Vec3d e = g::to_ecef(a);
        const Vec3d back = g::to_ecef(g::to_geodetic(e));
        const double d = dist(e, back);
        worst = std::max(worst, d);
        if (std::fabs(a.lat) > 89) worst_pole = std::max(worst_pole, d);
    }
    std::printf("    ECEF round trips: worst %.3g m, within a degree of the poles %.3g m\n", worst, worst_pole);
    JAGE_CHECK(worst < 1e-7 && worst_pole < 1e-7);  // the acceptance asks for 1 mm
    for (const double lat : {90.0, -90.0}) {
        const g::Geodetic b = g::to_geodetic(g::to_ecef({lat, 37, 100}));
        JAGE_CHECK(b.lat == lat && b.lon == 0 && near(b.height, 100, 1e-9));
    }
    const g::Geodetic centre = g::to_geodetic({0, 0, 0});
    JAGE_CHECK(centre.lat == 90 && near(centre.height, -g::kWgs84.b(), 1e-6));
    const g::Geodetic inside = g::to_geodetic({1000, 0, 0});  // on the equatorial plane inside the evolute
    JAGE_CHECK(dist(g::to_ecef(inside), {1000, 0, 0}) < 1e-6);
    const g::Geodetic equator = g::to_geodetic({g::kWgs84.a + 5, 0, 0});
    JAGE_CHECK(equator.lat == 0 && equator.lon == 0 && near(equator.height, 5, 1e-9));
}

JAGE_TEST(geo, local_frames_and_engine_axes) {
    const g::Geodetic at{54.5, 10.5, 12};
    const g::LocalFrame f = g::enu_frame(at);
    // orthonormal rows, up is the ellipsoid normal, east is horizontal
    const Vec3d east{f.enu.m[0], f.enu.m[1], f.enu.m[2]}, north{f.enu.m[3], f.enu.m[4], f.enu.m[5]}, up{f.enu.m[6], f.enu.m[7], f.enu.m[8]};
    JAGE_CHECK(near(g::dot(east, east), 1, 1e-15) && near(g::dot(north, north), 1, 1e-15) && near(g::dot(up, up), 1, 1e-15));
    JAGE_CHECK(near(g::dot(east, north), 0, 1e-15) && near(g::dot(east, up), 0, 1e-15) && near(g::dot(north, up), 0, 1e-15));
    JAGE_CHECK(dist(g::cross(east, north), up) < 1e-15);  // ENU is right-handed
    // a point 100 m above the origin is +100 up and +100 engine y; 1 km north is -1000 engine z
    const Vec3d above = g::to_ecef({54.5, 10.5, 112});
    JAGE_CHECK(dist(g::to_enu(f, above), {0, 0, 100}) < 1e-8 && dist(g::to_local(f, above), {0, 100, 0}) < 1e-8);
    const g::GeodesicDirect n = g::geodesic_direct(54.5, 10.5, 0, 1000);
    const Vec3d l = g::to_local(f, g::to_ecef({n.lat2, n.lon2, 12}));
    JAGE_CHECK(near(l.z, -1000, 0.01) && near(l.x, 0, 1e-6) && l.y < 0 && l.y > -0.1);  // the earth drops away by d^2 / 2R
    // engine axes are right-handed too (x east, y up, z south)
    const g::Mat3d m = g::engine_rotation(f);
    JAGE_CHECK(dist(g::cross({m.m[0], m.m[1], m.m[2]}, {m.m[3], m.m[4], m.m[5]}), {m.m[6], m.m[7], m.m[8]}) < 1e-15);
    const g::LocalFrame far = g::enu_frame({54.5, 13.6, 0});
    const Vec3d local{123.25, -4.5, 987.125};
    JAGE_CHECK(dist(g::to_local(f, g::from_local(f, local)), local) < 1e-9);
    const Vec3d moved = g::transfer(f, far, local);
    JAGE_CHECK(dist(g::from_local(far, moved), g::from_local(f, local)) < 1e-9);
    const Quatd q = g::transfer_rotation(f, far);
    const Vec3d dir = g::sub(g::transfer(f, far, {1, 0, 0}), g::transfer(f, far, {0, 0, 0}));
    JAGE_CHECK(dist(g::rotate(q, {1, 0, 0}), dir) < 1e-9);
    const Quatd r = g::normalize({0.1, -0.7, 0.2, 0.6});
    const Quatd back = g::to_quat(g::to_matrix(r));
    JAGE_CHECK(near(std::fabs(back.x * r.x + back.y * r.y + back.z * r.z + back.w * r.w), 1, 1e-15));
    JAGE_CHECK(dist(g::rotate(r, {1, 2, 3}), g::mul(g::to_matrix(r), Vec3d{1, 2, 3})) < 1e-14);
    JAGE_CHECK(dist(g::rotate(g::mul(r, q), {1, 2, 3}), g::rotate(r, g::rotate(q, {1, 2, 3}))) < 1e-14);
}

JAGE_TEST(geo, horizon_dip_and_line_of_sight) {
    const double R = g::mean_radius();
    JAGE_CHECK(near(R, 6371008.771, 0.001));
    // without refraction the horizon is the tangent point of the sphere: arc R acos(R / (R + h))
    for (const double h : {1.0, 20.0, 1000.0}) JAGE_CHECK(near(g::horizon_distance(h, 1), R * std::acos(R / (R + h)), 1e-6));
    JAGE_CHECK(near(g::horizon_distance(20) / g::horizon_distance(20, 1), std::sqrt(4.0 / 3.0), 1e-6));
    JAGE_CHECK(g::horizon_distance(0) == 0 && g::horizon_distance(-5) == 0);
    JAGE_CHECK(near(g::horizon_dip(20, 1), std::acos(R / (R + 20)) * 180 / 3.14159265358979323846, 1e-12));
    // the hidden part of a target beyond the horizon grows with the square of the distance past it
    const double d1 = g::horizon_distance(20);
    JAGE_CHECK(g::hidden_height(20, d1 - 1) == 0 && near(g::hidden_height(20, d1 + 10000), 10000.0 * 10000.0 / (2 * R * 4 / 3), 0.01));
    // line of sight: a 20 m antenna sees a 10 m target just inside the radar horizon and not beyond
    const g::Geodetic radar{54.5, 10.5, 20};
    const double horizon = g::radar_horizon(20, 10, g::kStandardRefraction, g::radius_along(54.5, 90));
    for (const double frac : {0.98, 1.02}) {
        const g::GeodesicDirect t = g::geodesic_direct(54.5, 10.5, 90, horizon * frac);
        const g::LineOfSight los = g::line_of_sight(radar, {t.lat2, t.lon2, 10});
        JAGE_CHECK(los.visible == (frac < 1));
        JAGE_CHECK(near(los.horizon, horizon, horizon * 1e-4) && near(los.distance, horizon * frac, 1e-6));
    }
    const g::GeodesicDirect t = g::geodesic_direct(54.5, 10.5, 90, horizon * 1.02);
    JAGE_CHECK(!g::line_of_sight(radar, {t.lat2, t.lon2, 10}, 4.0 / 3.0).visible && g::line_of_sight(radar, {t.lat2, t.lon2, 10}, 1.5).visible);
}

// GeographicLib's geodtest.c regression cases (MIT) with its tolerances: GeodSolve2, 12, 33, 100
JAGE_TEST(geo, prolate_and_spherical_ellipsoids_follow_geographiclib) {
    struct Case { double a, f, lat1, lon1, lat2, lon2, azi1, azi2, s12, tol_azi, tol_s; bool abs_azi2; };
    const Case cases[] = {
        {6.4e6, -1 / 150.0, 0.07476, 0, -0.07476, 180, 90.00078, 90.00078, 20106193, 0.5e-5, 0.5, false},   // GeodSolve2
        {6.4e6, -1 / 150.0, 0.1, 0, -0.1, 180, 90.00105, 90.00105, 20106193, 0.5e-5, 0.5, false},           // GeodSolve2
        {89.8, -1.83, 0, 0, -10, 160, 120.27, 105.15, 266.7, 1e-2, 1e-1, false},                             // GeodSolve12
        {6378137, 1 / 298.257223563, 0, 0, 0, 179, 90, 90, 19926189, 0.5e-5, 0.5, false},                     // GeodSolve33 WGS84
        {6378137, 1 / 298.257223563, 0, 0, 0, 179.5, 55.96650, 124.03350, 19980862, 0.5e-5, 0.5, false},
        {6378137, 1 / 298.257223563, 0, 0, 0, 180, 0, 180, 20003931, 0.5e-5, 0.5, true},
        {6378137, 1 / 298.257223563, 0, 0, 1, 180, 0, 180, 19893357, 0.5e-5, 0.5, true},
        {6.4e6, 0, 0, 0, 0, 179, 90, 90, 19994492, 0.5e-5, 0.5, false},                                      // GeodSolve33 sphere
        {6.4e6, 0, 0, 0, 0, 180, 0, 180, 20106193, 0.5e-5, 0.5, true},
        {6.4e6, 0, 0, 0, 1, 180, 0, 180, 19994492, 0.5e-5, 0.5, true},
        {6.4e6, -1 / 300.0, 0, 0, 0, 179, 90, 90, 19994492, 0.5e-5, 0.5, false},                             // GeodSolve33 prolate
        {6.4e6, -1 / 300.0, 0, 0, 0, 180, 90, 90, 20106193, 0.5e-5, 0.5, false},
        {6.4e6, -1 / 300.0, 0, 0, 0.5, 180, 33.02493, 146.97364, 20082617, 0.5e-5, 0.5, false},
        {6.4e6, -1 / 300.0, 0, 0, 1, 180, 0, 180, 20027270, 0.5e-5, 0.5, true},
        {1e6, -3, 30, 0, 30, 180, 22.368806, 157.631194, 1074081.6, 1.0, 1e3, false},                        // GeodSolve100
    };
    for (const Case& c : cases) {
        const g::Geodesic geod(g::Ellipsoid{c.a, c.f});
        const g::GeodesicInverse r = geod.inverse(c.lat1, c.lon1, c.lat2, c.lon2);
        const bool ok = near(r.azi1, c.azi1, c.tol_azi) && near(c.abs_azi2 ? std::fabs(r.azi2) : r.azi2, c.azi2, c.tol_azi) && near(r.s12, c.s12, c.tol_s);
        if (!ok) std::printf("    a %g f %g: %.17g %.17g %.17g\n", c.a, c.f, r.azi1, r.azi2, r.s12);
        JAGE_CHECK(ok);
        // and the direct problem returns to the end point on the same ellipsoid
        if (c.f > -1) {
            const g::GeodesicDirect d = geod.direct(c.lat1, c.lon1, r.azi1, r.s12);
            JAGE_CHECK(near(d.lat2, c.lat2, 1e-9) && near(std::fabs(g::normalize_angle(d.lon2 - c.lon2)), 0, 1e-9));
        }
    }
    // prolate ECEF round trips (the swapped branch of Vermeille's solution)
    const g::Ellipsoid prolate{6.4e6, -1 / 150.0};
    for (const g::Geodetic p : {g::Geodetic{0, 0, 0}, g::Geodetic{45, 30, 1000}, g::Geodetic{89.9, -10, -500}, g::Geodetic{-60, 170, 2e6}, g::Geodetic{90, 0, 10}}) {
        const Vec3d e = g::to_ecef(p, prolate);
        JAGE_CHECK(dist(g::to_ecef(g::to_geodetic(e, prolate), prolate), e) < 1e-7);
    }
}

JAGE_TEST(geo, nan_and_infinity_reach_no_undefined_behaviour) {
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    const double specials[] = {nan, inf, -inf, 1e300, -1e300};
    double sink = 0;
    auto eat = [&](double v) { sink += std::isnan(v) ? 1 : 0; };
    auto eat3 = [&](const Vec3d& v) { eat(v.x); eat(v.y); eat(v.z); };
    for (const double x : specials) {
        double s = 0, c = 0;
        g::sincosd(x, s, c);
        JAGE_CHECK(!std::isfinite(x) ? std::isnan(s) && std::isnan(c) : (s >= -1 && s <= 1 && c >= -1 && c <= 1));
        eat(g::atan2d(x, 1)); eat(g::atan2d(1, x)); eat(g::normalize_angle(x));
        const double args[4][4] = {{x, 10, 20, 30}, {10, x, 20, 30}, {10, 20, x, 30}, {10, 20, 30, x}};
        for (const auto& a : args) {
            const g::Geodetic p{a[0], a[1], a[2]};
            eat3(g::to_ecef(p));
            const g::Geodetic back = g::to_geodetic({a[0], a[1], a[2]});
            eat(back.lat); eat(back.lon); eat(back.height);
            eat(g::meridional_radius(a[0])); eat(g::prime_vertical_radius(a[0])); eat(g::radius_along(a[0], a[1])); eat(g::gaussian_radius(a[0]));
            const g::LocalFrame f = g::enu_frame(p);
            const g::LocalFrame fa = g::enu_frame_at({a[0], a[1], a[2]});
            eat3(g::to_enu(f, {a[3], 1, 2})); eat3(g::from_enu(fa, {1, a[3], 2})); eat3(g::to_local(f, {1, 2, a[3]})); eat3(g::from_local(fa, {a[3], 2, 1}));
            eat3(g::transfer(f, fa, {1, 2, 3}));
            const Quatd q = g::transfer_rotation(f, fa);
            eat(q.w);
            const Quatd qq = g::to_quat(g::engine_rotation(f));
            eat(qq.x);
            const g::GeodesicInverse gi = g::geodesic_inverse(a[0], a[1], a[2], a[3]);
            eat(gi.s12); eat(gi.azi1);
            const g::GeodesicDirect gd = g::geodesic_direct(a[0], a[1], a[2], a[3]);
            eat(gd.lat2); eat(gd.lon2);
            const g::RhumbInverse ri = g::rhumb_inverse(a[0], a[1], a[2], a[3]);
            eat(ri.s12);
            const g::RhumbDirect rd = g::rhumb_direct(a[0], a[1], a[2], a[3]);
            eat(rd.lat2); eat(rd.lon2);
            eat(g::distance(p, {a[3], 1, 0})); eat(g::bearing(p, {a[3], 1, 0}));
            const g::LineOfSight los = g::line_of_sight(p, {a[3], 10, 5}, a[0] == x ? 4.0 / 3.0 : a[1]);
            eat(los.clearance);
            eat(g::meridian_arc(a[0]));
            eat(g::horizon_distance(a[0], a[1], a[2])); eat(g::radar_horizon(a[0], a[1], a[2], a[3])); eat(g::horizon_dip(a[0], a[1], a[2]));
            eat(g::hidden_height(a[0], a[1], a[2], a[3])); eat(g::refraction_k(a[0], a[1])); eat(g::effective_radius(a[0], a[1]));
            const g::TileKey k = g::tile_of(g::TileGrid{}, a[0], a[1]);
            JAGE_CHECK(std::isfinite(a[0]) && std::isfinite(a[1]) ? g::tile_valid(g::TileGrid{}, k) : (k.row == -1 && k.col == -1 && !g::tile_valid(g::TileGrid{}, k)));
            const g::TileBounds b = g::tile_bounds(g::TileGrid{}, k);
            eat(b.lat0);
            eat(g::tile_center(g::TileGrid{}, k).lat);
            eat3(g::tile_frame(g::TileGrid{}, k).origin);
        }
        const Vec3d v{x, 1, 2};
        eat3(g::add(v, v)); eat3(g::sub(v, v)); eat3(g::scale(v, x)); eat(g::dot(v, v)); eat3(g::cross(v, v)); eat(g::length(v));
        eat3(g::rotate(g::normalize({x, 0, 0, 1}), v)); eat3(g::mul(g::to_matrix({x, 0, 0, 1}), v)); eat3(g::mul_transposed(g::Mat3d{}, v));
    }
    const g::Geodetic n = g::to_geodetic({nan, 1, 2});
    JAGE_CHECK(std::isnan(n.lat) && std::isnan(n.height));
    JAGE_CHECK(std::isnan(g::to_ecef({10, nan, 0}).x) && std::isnan(g::to_ecef({nan, 10, 0}).z));
    JAGE_CHECK(std::isnan(g::geodesic_inverse(nan, 0, 0, 90).s12) && std::isnan(g::geodesic_inverse(0, 0, 1, nan).azi1));  // GeodSolve14, 55
    JAGE_CHECK(std::isnan(g::geodesic_direct(10, 20, nan, 1000).lat2) && std::isnan(g::rhumb_inverse(10, nan, 20, 30).s12));
    JAGE_CHECK(std::isnan(g::tile_bounds(g::TileGrid{}, g::TileKey{0, 5}).lat0));  // row 0 (a pole cap) has 3 columns
    std::printf("    %g NaN results over the special values\n", sink);
    JAGE_CHECK(sink > 0);
}

JAGE_TEST(geo, tile_grids_at_the_ends_of_the_row_range) {
    for (const std::uint32_t rows : {0u, 1u, 2u, g::kMaxTileRows - 1, g::kMaxTileRows, g::kMaxTileRows + 1, 0xFFFFFFFFu}) {
        const g::TileGrid grid{rows};
        JAGE_CHECK(g::tile_rows(grid) == static_cast<std::int32_t>(std::clamp(rows, 1u, g::kMaxTileRows)));
        for (const double lat : {-90.0, -89.9999999, -33.3, 0.0, 54.5, 89.99999999, 90.0})
            for (const double lon : {-180.0, -0.5, 10.5, 179.9999999}) {
                const g::TileKey k = g::tile_of(grid, lat, lon);
                JAGE_CHECK(g::tile_valid(grid, k));
                const g::TileBounds b = g::tile_bounds(grid, k);
                JAGE_CHECK(lat >= b.lat0 - 1e-9 && lat <= b.lat1 + 1e-9 && lon >= b.lon0 - 1e-9 && lon <= b.lon1 + 1e-9);
            }
        JAGE_CHECK(g::tile_columns(grid, g::tile_rows(grid) / 2) >= 1);  // the equator row, 2^30 columns at the largest grid, fits int32
    }
    JAGE_CHECK(!g::tile_valid(g::TileGrid{}, g::TileKey{18000, 0}) && !g::tile_valid(g::TileGrid{}, g::TileKey{9000, 36000}));
}

JAGE_TEST(geo, tiles_cover_the_globe_with_their_own_frames) {
    const g::TileGrid grid;  // 0.01 degree bands
    jage::core::Rng rng = jage::core::Rng::stream(108, "core.geo", 1, 0);
    for (int i = 0; i < 20000; ++i) {
        const double lat = rng.uniform(-90, 90), lon = rng.uniform(-180, 180);
        const g::TileKey k = g::tile_of(grid, lat, lon);
        const g::TileBounds b = g::tile_bounds(grid, k);
        JAGE_CHECK(lat >= b.lat0 - 1e-9 && lat <= b.lat1 + 1e-9 && lon >= b.lon0 - 1e-9 && lon <= b.lon1 + 1e-9);
        if (std::fabs(lat) < 80) {
            // nearly square tiles of about 1.1 km, and a point of the tile stays within a tile diagonal of its frame's origin
            const Vec3d local = g::to_local(g::tile_frame(grid, k), g::to_ecef({lat, lon, 0}));
            JAGE_CHECK(std::fabs(local.x) < 1200 && std::fabs(local.z) < 1200 && std::fabs(local.y) < 1);
        }
    }
    JAGE_CHECK(g::tile_columns(grid, 0) == 3 && g::tile_columns(grid, 9000) == 36000 && g::tile_columns(grid, 17999) == 3);  // the pole caps and the equator
    JAGE_CHECK(g::tile_of(grid, 90, 0).row == 17999 && g::tile_of(grid, -90, 0).row == 0);
    JAGE_CHECK(g::tile_of(grid, 0, 180) == g::tile_of(grid, 0, -180));
    const g::TileKey k = g::tile_of(grid, 54.5, 10.5);
    JAGE_CHECK(dist(g::to_local(g::tile_frame(grid, k), g::to_ecef(g::tile_center(grid, k))), {0, 0, 0}) < 1e-9);
}

// The same digest on macOS arm64, Linux x86-64 (FMA available) and Windows.
JAGE_TEST(geo, results_are_pinned_bit_for_bit) {
    std::vector<double> out;
    auto put = [&](double v) { out.push_back(v); };
    auto put3 = [&](const Vec3d& v) { put(v.x); put(v.y); put(v.z); };
    const g::Geodetic points[] = {{33.3, 44.4, 6000}, {54.5, 10.5, 12.5}, {-33.8568, 151.2153, 40}, {89.9999999, -170, 3}, {-90, 0, 0}, {0, 180, -50}, {1e-10, -1e-10, 1e7}};
    for (const g::Geodetic& p : points) {
        const Vec3d e = g::to_ecef(p);
        put3(e);
        const g::Geodetic b = g::to_geodetic(e);
        put(b.lat); put(b.lon); put(b.height);
        const g::LocalFrame f = g::enu_frame(p);
        for (const double v : f.enu.m) put(v);
        put3(g::to_local(f, g::to_ecef({p.lat + 0.01, p.lon - 0.02, p.height + 7})));
        put(g::radius_along(p.lat, 37)); put(g::gaussian_radius(p.lat)); put(g::meridian_arc(p.lat));
    }
    const double pairs[][4] = {{40.6397, -73.7789, 1.3592, 103.9894}, {54.5, 10.5, 54.6, 10.7}, {0, 0, 0.5, 179.5}, {-30, 0, 29.9, 179.8}, {89, 10, -89, 190}, {10, 20, 10, 20.0000001}};
    for (const auto& q : pairs) {
        const g::GeodesicInverse gi = g::geodesic_inverse(q[0], q[1], q[2], q[3]);
        put(gi.s12); put(gi.azi1); put(gi.azi2); put(gi.a12); put(gi.m12);
        const g::GeodesicDirect gd = g::geodesic_direct(q[0], q[1], gi.azi1 + 0.5, gi.s12 * 0.75);
        put(gd.lat2); put(gd.lon2); put(gd.azi2); put(gd.a12); put(gd.m12);
        const g::RhumbInverse ri = g::rhumb_inverse(q[0], q[1], q[2], q[3]);
        put(ri.s12); put(ri.azi12);
        const g::RhumbDirect rd = g::rhumb_direct(q[0], q[1], ri.azi12, ri.s12 * 0.5);
        put(rd.lat2); put(rd.lon2);
    }
    put(g::horizon_distance(20)); put(g::radar_horizon(25, 8, 1.2)); put(g::horizon_dip(15)); put(g::hidden_height(10, 30000)); put(g::refraction_k(-57));
    const g::LineOfSight los = g::line_of_sight({54.5, 10.5, 30}, {54.7, 10.9, 12});
    put(los.distance); put(los.clearance); put(los.horizon); put(los.radius);
    const g::LocalFrame tf = g::tile_frame(g::TileGrid{}, g::tile_of(g::TileGrid{}, 54.5, 10.5));
    put3(tf.origin);
    const Quatd tq = g::transfer_rotation(g::enu_frame({54.5, 10.5, 0}), g::enu_frame({54.5, 13.6, 0}));
    put(tq.x); put(tq.y); put(tq.z); put(tq.w);
    double s = 0, c = 0;
    g::sincosd(30, s, c);
    put(s); put(c); put(g::atan2d(1, 1)); put(g::normalize_angle(-540));
    std::vector<std::uint64_t> bits;
    for (const double v : out) bits.push_back(std::bit_cast<std::uint64_t>(v));
    const std::uint64_t digest = jage::core::xxh64(bits.data(), bits.size() * sizeof(std::uint64_t));
    std::printf("    %zu results, digest 0x%016llx\n", out.size(), static_cast<unsigned long long>(digest));
    // exact values first: multiples of 90 degrees reduce exactly
    JAGE_CHECK(s == 0.49999999999999994 || s == 0.5);
    JAGE_CHECK(g::atan2d(1, 1) == 45 && g::normalize_angle(-540) == -180 && g::normalize_angle(540) == 180);
    JAGE_CHECK(digest == 0xf36607b9fece42e4ull);
}
