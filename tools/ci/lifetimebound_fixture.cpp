// tools.lifetimebound compiles this against the real spline header; check_lifetimebound.py picks the case with JAGE_FIXTURE_CASE.
#include "jage/core/lifetime.hpp"
#if defined(JAGE_FIXTURE_UNANNOTATED)
#undef JAGE_LIFETIMEBOUND
#define JAGE_LIFETIMEBOUND
#endif
#include "jage/spline/spline.hpp"

namespace sp = jage::spline;
using sp::Vec3d;

namespace {

sp::Curve straight(double length) {
    const Vec3d p[] = {{0, 0, 0}, {length / 2, 0, 0}, {length, 0, 0}};
    return sp::Curve::build(p, false, 0.5, 32);
}

}  // namespace

double fixture_sum();
double fixture_sum() {
    double sum = 0;
#if JAGE_FIXTURE_CASE == 1
    for (const Vec3d& p : straight(40).points()) sum += p.x;  // JAGE_FIXTURE_LINE range-for
#elif JAGE_FIXTURE_CASE == 2
    const std::span<const Vec3d> points = straight(40).points();  // JAGE_FIXTURE_LINE kept view
    for (const Vec3d& p : points) sum += p.x;
#else
    const sp::Curve road = straight(40);
    for (const Vec3d& p : road.points()) sum += p.x;
#endif
    return sum;
}
