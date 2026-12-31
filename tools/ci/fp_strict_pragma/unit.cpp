// One unit of the fixture; CMake compiles it four times, as a relaxed and a strict unit at -O0 and at the preset's level.
#include "results.hpp"
#include "wrapped.hpp"

namespace JAGE_FP_FIXTURE_UNIT {

namespace {
// review 2's case: one unwrapped inline function, called alone and beside a second use of its product
inline double f(double a, double b, double c) { return a * b + c; }
}  // namespace

double g1(double a, double b, double c);
double g2(double a, double b, double c, double& product);
double g1(double a, double b, double c) { return f(a, b, c); }
double g2(double a, double b, double c, double& product) {
    const double r = f(a, b, c);
    product = a * b;
    return r;
}

FpFixtureResults run(double a, double b, double c) {
    // volatile pointers keep the calls out of line, so they reach this unit's own copies
    double (*volatile inline_pointer)(double, double, double) = &mad_inline;
    double (*volatile forced_pointer)(double, double, double) = &mad_forced;
    double (*volatile template_pointer)(double, double, double) = &mad_template<double>;
    double (Mad<double>::*volatile member_pointer)(double, double, double) const = &Mad<double>::apply;
    double (*volatile g1_pointer)(double, double, double) = &g1;
    double (*volatile g2_pointer)(double, double, double, double&) = &g2;
    FpFixtureResults r;
    r.inline_call = mad_inline(a, b, c);
    r.forced_call = mad_forced(a, b, c);
    r.template_call = mad_template(a, b, c);
    r.member_call = Mad<double>{}.apply(a, b, c);
    r.inline_pointer = inline_pointer(a, b, c);
    r.forced_pointer = forced_pointer(a, b, c);
    r.template_pointer = template_pointer(a, b, c);
    r.member_pointer = (Mad<double>{}.*member_pointer)(a, b, c);
    r.own = a * b + c;
    r.g1 = g1_pointer(a, b, c);
    r.g2 = g2_pointer(a, b, c, r.product);
    return r;
}

}  // namespace JAGE_FP_FIXTURE_UNIT
