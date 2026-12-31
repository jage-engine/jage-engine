#pragma once
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>

#include "jage/spline/spline.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Double precision vector helpers of the spline library: plain IEEE operations and sqrt, nothing the compiler may contract.
namespace jage::spline::detail {

inline Vec3d operator+(Vec3d a, Vec3d b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3d operator-(Vec3d a, Vec3d b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3d operator*(Vec3d a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline double dot(Vec3d a, Vec3d b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3d cross(Vec3d a, Vec3d b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double length(Vec3d a) noexcept { return std::sqrt(dot(a, a)); }
inline bool is_zero(Vec3d a) noexcept { return a.x == 0 && a.y == 0 && a.z == 0; }
inline Vec3d normalize(Vec3d v) noexcept {
    const double len = length(v);
    return len > 1e-12 ? Vec3d{v.x / len, v.y / len, v.z / len} : Vec3d{};
}
inline Vec3 to_float(Vec3d v) noexcept { return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)}; }
inline Vec3d to_double(Vec3 v) noexcept { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }

#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
inline std::string format(const char* fmt, ...) {
    char text[640];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    return text;
}

// A unit vector perpendicular to `t`, made of `up` (Gram-Schmidt); +x then +y stand in when `t` runs along `up`.
Vec3d seed_normal(Vec3d tangent, Vec3d up) noexcept;
// The vector `n` re-projected perpendicular to `t` and renormalised.
Vec3d reorthogonalize(Vec3d n, Vec3d t) noexcept;
// A frame at a sample from its transported normal.
Frame make_frame(double distance, Vec3d position, Vec3d tangent, Vec3d normal) noexcept;
// Rotation of the frames' normals about their tangents that distributes the closed curve's holonomy by arc length.
void close_holonomy(std::vector<Frame>& frames) noexcept;

}  // namespace jage::spline::detail

JAGE_FP_STRICT_END
