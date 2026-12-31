// What one unit of the fixture computes from a, b and c, and the four units (two classes at two optimisation levels).
#pragma once

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

struct FpFixtureResults {
    double inline_call = 0, forced_call = 0, template_call = 0, member_call = 0;
    double inline_pointer = 0, forced_pointer = 0, template_pointer = 0, member_pointer = 0;
    double own = 0, g1 = 0, g2 = 0, product = 0;
};

namespace fp_relaxed_o0 { FpFixtureResults run(double a, double b, double c); }
namespace fp_relaxed_opt { FpFixtureResults run(double a, double b, double c); }
namespace fp_strict_o0 { FpFixtureResults run(double a, double b, double c); }
namespace fp_strict_opt { FpFixtureResults run(double a, double b, double c); }

JAGE_FP_STRICT_END
