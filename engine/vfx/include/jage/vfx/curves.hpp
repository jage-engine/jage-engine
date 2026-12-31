#pragma once
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <span>

#include "jage/core/detmath.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/vfx/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Curves, gradients, the particle random streams and vector helpers of the VFX simulation (manual chapter 31).
namespace jage::vfx {

// ---- vectors: plain IEEE float arithmetic and detmath's functions, the same bits on every platform ----
inline float dsin(float x) noexcept { return static_cast<float>(core::detmath::sin(static_cast<double>(x))); }
inline float dcos(float x) noexcept { return static_cast<float>(core::detmath::cos(static_cast<double>(x))); }
inline float dpow(float x, float y) noexcept { return static_cast<float>(core::detmath::pow(static_cast<double>(x), static_cast<double>(y))); }
inline float dexp(float x) noexcept { return static_cast<float>(core::detmath::exp(static_cast<double>(x))); }
inline float dacos(float x) noexcept { return static_cast<float>(core::detmath::acos(static_cast<double>(x))); }
inline float datan2(float y, float x) noexcept { return static_cast<float>(core::detmath::atan2(static_cast<double>(y), static_cast<double>(x))); }
inline schema::Vec3 operator+(const schema::Vec3& a, const schema::Vec3& b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline schema::Vec3 operator-(const schema::Vec3& a, const schema::Vec3& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline schema::Vec3 operator-(const schema::Vec3& a) noexcept { return {-a.x, -a.y, -a.z}; }
inline schema::Vec3 operator*(const schema::Vec3& a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline schema::Vec3 operator*(float s, const schema::Vec3& a) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline schema::Vec3 mul(const schema::Vec3& a, const schema::Vec3& b) noexcept { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline schema::Vec3& operator+=(schema::Vec3& a, const schema::Vec3& b) noexcept { a.x += b.x; a.y += b.y; a.z += b.z; return a; }
inline schema::Vec3& operator-=(schema::Vec3& a, const schema::Vec3& b) noexcept { a.x -= b.x; a.y -= b.y; a.z -= b.z; return a; }
inline schema::Vec3& operator*=(schema::Vec3& a, float s) noexcept { a.x *= s; a.y *= s; a.z *= s; return a; }
using scene::cross;
using scene::dot;
using scene::length;
using scene::normalize;
inline schema::Vec3 lerp(const schema::Vec3& a, const schema::Vec3& b, float t) noexcept { return a + (b - a) * t; }
inline schema::Color mul(const schema::Color& a, const schema::Color& b) noexcept { return {a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a}; }
inline schema::Color lerp(const schema::Color& a, const schema::Color& b, float t) noexcept { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
[[nodiscard]] schema::Vec3 rotate(const schema::Quat& q, const schema::Vec3& v) noexcept;
[[nodiscard]] schema::Quat multiply(const schema::Quat& a, const schema::Quat& b) noexcept;
// Turns about z, then x, then y, in degrees
[[nodiscard]] schema::Quat euler_degrees(const schema::Vec3& e) noexcept;
[[nodiscard]] schema::Quat rotation_of(const scene::Mat4& m) noexcept;  // scale removed
[[nodiscard]] schema::Vec3 scale_of(const scene::Mat4& m) noexcept;     // the columns' lengths
[[nodiscard]] schema::Vec3 transform_vector(const scene::Mat4& m, const schema::Vec3& v) noexcept;

// ---- random: one 32-bit stream per particle, numbered channels; the same values on the CPU and in vfx_particles.slang ----
[[nodiscard]] constexpr std::uint32_t hash32(std::uint32_t x) noexcept {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
[[nodiscard]] constexpr std::uint32_t hash32(std::uint32_t a, std::uint32_t b) noexcept { return hash32(a ^ hash32(b + 0x9e3779b9u)); }
// a value in [0, 1) with 24 bits
[[nodiscard]] constexpr float random01(std::uint32_t seed, std::uint32_t channel) noexcept { return static_cast<float>(hash32(seed, channel) >> 8) * (1.0f / 16777216.0f); }
namespace channel {
inline constexpr std::uint32_t kLifetime = 1, kSpeed = 2, kSize = 3, kSizeY = 4, kSizeZ = 5, kRotation = 6, kRotationX = 7, kRotationY = 8, kFlip = 9, kColor = 10,
    kShape = 11, kShape2 = 12, kShape3 = 13, kShape4 = 14, kShape5 = 15, kVelocity = 16, kOrbital = 17, kRadial = 18, kSpeedModifier = 19, kLimit = 20, kDrag = 21,
    kForce = 22, kGravity = 23, kColorLife = 24, kColorSpeed = 25, kSizeLife = 26, kSizeSpeed = 27, kRotationLife = 28, kRotationSpeed = 29, kNoise = 30, kNoiseX = 31,
    kNoiseY = 32, kNoiseZ = 33, kSheetRow = 34, kSheetStart = 35, kSheetFrame = 36, kFlipU = 37, kFlipV = 38, kTrail = 39, kTrailLife = 40, kCollision = 41, kSub = 42,
    kInherit = 43, kRendererFlipX = 44, kRendererFlipY = 45, kRendererFlipZ = 46, kBurst = 47, kDelay = 48, kWidth = 49, kTrailColor = 50, kAngular = 51,
    kDecal = 52, kDecalRoll = 53, kDecalSize = 54;
}

// Hermite segments with tangents per unit time, clamped ends, infinite tangents as steps.
[[nodiscard]] float evaluate_keys(const CurveKey* keys, std::uint32_t count, float t) noexcept;
// A particle value at normalised time t, `r` the particle's random pick between the two values or curves.
[[nodiscard]] float evaluate(const ParticleCurve& c, float t, float r) noexcept;
[[nodiscard]] float curve_max(const ParticleCurve& c) noexcept;  // the largest absolute value it reaches (bounds)
// The stop rule's bound (strict): the largest absolute value over [0, 1] from the keys and each segment's extrema, times the multiplier.
[[nodiscard]] float curve_bound(const ParticleCurve& c) noexcept;
// The keys' largest absolute value over [0, 1]: the keys, each segment's ends and its extrema (strict).
[[nodiscard]] float keys_bound(const CurveKey* keys, std::uint32_t count) noexcept;
[[nodiscard]] bool curve_zero(const ParticleCurve& c) noexcept;  // zero everywhere
[[nodiscard]] schema::Color evaluate_keys(const ParticleGradientKeys& g, float t) noexcept;
[[nodiscard]] schema::Color evaluate(const ParticleGradient& g, float t, float r) noexcept;
// the same with the pick drawn from the particle's stream (seed, channel) only by the modes that read it
inline float evaluate_drawn(const ParticleCurve& c, float t, std::uint32_t seed, std::uint32_t ch) noexcept {
    if (c.mode == ParticleCurveMode::Constant) return c.constant;
    return evaluate(c, t, c.mode == ParticleCurveMode::Curve ? 0.0f : random01(seed, ch));
}
inline schema::Color evaluate_drawn(const ParticleGradient& g, float t, std::uint32_t seed, std::uint32_t ch) noexcept {
    if (g.mode == ParticleGradientMode::Color) return g.color;
    return evaluate(g, t, g.mode == ParticleGradientMode::Gradient ? 0.0f : random01(seed, ch));
}

// Builders for code and tests.
[[nodiscard]] ParticleCurve constant(float v) noexcept;
[[nodiscard]] ParticleCurve between(float lo, float hi) noexcept;
[[nodiscard]] ParticleCurve curve(std::initializer_list<CurveKey> keys, float multiplier = 1) noexcept;
[[nodiscard]] ParticleCurve linear(float from, float to) noexcept;  // a straight line over the lifetime
[[nodiscard]] ParticleGradient solid(const schema::Color& c) noexcept;
[[nodiscard]] ParticleGradient gradient(std::initializer_list<ColorKey> colors, std::initializer_list<ParticleAlphaKey> alphas) noexcept;

// ---- noise: smooth value noise in [-1, 1], deterministic ----
[[nodiscard]] float noise3(float x, float y, float z, std::uint32_t seed) noexcept;
// the same scrolled along z by `cells_z` whole cells and `scroll_z` in [0, 1): the scroll is exact at any z
[[nodiscard]] float noise3(float x, float y, float z, std::int32_t cells_z, float scroll_z, std::uint32_t seed) noexcept;
// the turbulence's three channels: noise3 at (x, y, z), (x + 31.4, y, z) and (x, y + 17.3, z) with seed ^ 1, ^ 2 and ^ 3
[[nodiscard]] schema::Vec3 noise3_channels(float x, float y, float z, std::int32_t cells_z, float scroll_z, std::uint32_t seed) noexcept;
// the same for many points with one seed, the bits of one call per point; eight points at a time on a CPU with AVX2
void noise3_channels(std::span<const schema::Vec3> points, std::span<const std::int32_t> cells_z, std::span<const float> scroll_z, std::uint32_t seed, std::span<schema::Vec3> out) noexcept;
// whether the batched noise3_channels takes its eight-wide path on this CPU
[[nodiscard]] bool noise_batch_vectorised() noexcept;
// a floored coordinate as a lattice index modulo 2^32: NaN, infinity and any magnitude without an undefined cast
[[nodiscard]] std::int32_t lattice_index(double floored) noexcept;

}  // namespace jage::vfx

JAGE_FP_STRICT_END
