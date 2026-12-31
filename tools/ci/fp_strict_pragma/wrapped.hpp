// A strict public header in miniature: four bodies of a * b + c under the strict pair (manual 02, "Floating point").
#pragma once
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

#if defined(__clang__)
#define JAGE_FP_FIXTURE_FORCED __attribute__((always_inline)) inline
#else
#define JAGE_FP_FIXTURE_FORCED __forceinline
#endif

namespace JAGE_FP_FIXTURE_UNIT {

inline double mad_inline(double a, double b, double c) { return a * b + c; }
JAGE_FP_FIXTURE_FORCED double mad_forced(double a, double b, double c) { return a * b + c; }
template <class T> T mad_template(T a, T b, T c) { return a * b + c; }
template <class T> struct Mad {
    T apply(T a, T b, T c) const { return a * b + c; }
};

}  // namespace JAGE_FP_FIXTURE_UNIT

JAGE_FP_STRICT_END
