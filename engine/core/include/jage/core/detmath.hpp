#pragma once
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core::detmath {

// Trigonometry with the same bits on every platform: fdlibm kernels, contraction off, about 2 ulps (manual 02).
[[nodiscard]] double sin(double x) noexcept;
[[nodiscard]] double cos(double x) noexcept;
// sin(x) and cos(x), bit for bit, from one reduction of the angle.
void sincos(double x, double& s, double& c) noexcept;
[[nodiscard]] double tan(double x) noexcept;
[[nodiscard]] double atan(double x) noexcept;
[[nodiscard]] double atan2(double y, double x) noexcept;
// x outside -1..1 gives 0.
[[nodiscard]] double acos(double x) noexcept;

// exp (measured 1.1 ulps), log (3.9) and cbrt (1) with the same bits everywhere; NaN arguments give 0 (manual 02).
[[nodiscard]] double exp(double x) noexcept;
[[nodiscard]] double log(double x) noexcept;
[[nodiscard]] double cbrt(double x) noexcept;
// x^y within 0.54 ulp: a power a double holds comes out as that value. Unlike C's pow, a NaN on either side gives 0 (NaN^0, 1^NaN), so do 1
// and -1 to an infinite y and a negative x without a whole y ((-inf)^0.5), and -0 counts as 0: (-0)^3 is 0, (-0)^-3 is +inf (manual 02).
[[nodiscard]] double pow(double x, double y) noexcept;
// 2^x and log2(x) within 1 ulp of the correctly rounded result; exact at integers and powers of two.
[[nodiscard]] double exp2(double x) noexcept;
[[nodiscard]] double log2(double x) noexcept;
// The exact x - trunc(x / y) * y with the sign of x, as IEEE fmod; x infinite, y zero or a NaN gives 0.
[[nodiscard]] double fmod(double x, double y) noexcept;

[[nodiscard]] double hypot(double x, double y) noexcept;
[[nodiscard]] double asin(double x) noexcept;

// Float forms: the double result rounded once to float, so they share its bits on every platform.
[[nodiscard]] inline float sinf(float x) noexcept { return static_cast<float>(sin(static_cast<double>(x))); }
[[nodiscard]] inline float cosf(float x) noexcept { return static_cast<float>(cos(static_cast<double>(x))); }
[[nodiscard]] inline float tanf(float x) noexcept { return static_cast<float>(tan(static_cast<double>(x))); }
[[nodiscard]] inline float asinf(float x) noexcept { return static_cast<float>(asin(static_cast<double>(x))); }
[[nodiscard]] inline float acosf(float x) noexcept { return static_cast<float>(acos(static_cast<double>(x))); }
[[nodiscard]] inline float atanf(float x) noexcept { return static_cast<float>(atan(static_cast<double>(x))); }
[[nodiscard]] inline float atan2f(float y, float x) noexcept { return static_cast<float>(atan2(static_cast<double>(y), static_cast<double>(x))); }
[[nodiscard]] inline float expf(float x) noexcept { return static_cast<float>(exp(static_cast<double>(x))); }
[[nodiscard]] inline float exp2f(float x) noexcept { return static_cast<float>(exp2(static_cast<double>(x))); }
[[nodiscard]] inline float logf(float x) noexcept { return static_cast<float>(log(static_cast<double>(x))); }
[[nodiscard]] inline float powf(float x, float y) noexcept { return static_cast<float>(pow(static_cast<double>(x), static_cast<double>(y))); }
[[nodiscard]] inline float hypotf(float x, float y) noexcept { return static_cast<float>(hypot(static_cast<double>(x), static_cast<double>(y))); }

}  // namespace jage::core::detmath

JAGE_FP_STRICT_END
