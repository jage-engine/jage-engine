#pragma once
#include <array>
#include <cstdint>
#include <span>

#include "jage/schema/types.hpp"

// 3D spatialisation (manual chapter 30, "Spatialisation"): distance models, Doppler, speaker panning and the binaural head model.
namespace jage::audio {

using schema::Quat;
using schema::Vec2;
using schema::Vec3;

constexpr std::uint32_t kMaxOutputChannels = 8;
constexpr float kSpeedOfSound = 343.0f;

enum class Rolloff : std::uint8_t { Logarithmic = 0, Linear = 1, Custom = 2 };

struct CurvePoint { float distance = 0, gain = 1; };

struct Listener {
    Vec3 position{};
    Quat rotation{};   // JAGE's frame: right +x, up +y, forward -z
    Vec3 velocity{};
    float volume = 1;  // AudioListener.volume
};

// Gain over distance: Logarithmic is min / d (held from max on), Linear falls from 1 at min to 0 at max, Custom interpolates the points.
[[nodiscard]] float distance_gain(Rolloff rolloff, float distance, float min_distance, float max_distance, std::span<const CurvePoint> curve = {}) noexcept;
// The pitch factor of the Doppler shift for a source and listener moving along their line; `level` scales it (Unity's dopplerLevel).
[[nodiscard]] float doppler_factor(const Listener& l, Vec3 source, Vec3 source_velocity, float level) noexcept;
// The direction to the source in the listener's frame (x right, y up, z back), normalised; zero when they coincide.
[[nodiscard]] Vec3 listener_local(const Listener& l, Vec3 source) noexcept;

// v out of the frame q turns into: a world direction as someone turned by q sees it.
[[nodiscard]] Vec3 inverse_rotate(Quat q, Vec3 v) noexcept;

// Speaker layouts by channel count: 1 mono, 2 stereo, 4 quad, 6 5.1, 8 7.1 (LFE gets no direct sound).
struct PanGains { std::array<float, kMaxOutputChannels> g{}; };
// Equal-power pairwise panning (VBAP in the horizontal plane) of a listener-local direction; `spread` in degrees widens it toward all speakers.
[[nodiscard]] PanGains pan(Vec3 local, std::uint32_t channels, float spread_degrees) noexcept;
// Where a channel's speaker stands around the listener, as a unit vector of the listener's frame; false for the LFE and a count without a layout.
[[nodiscard]] bool speaker_direction(std::uint32_t channels, std::uint32_t channel, Vec3& out) noexcept;
// Stereo pan (-1 left, 1 right) for 2D playback as a balance law: the centre keeps both channels at full gain.
[[nodiscard]] PanGains balance(float pan, std::uint32_t channels) noexcept;

// The spherical-head binaural model (Woodworth ITD, one-pole head shadow): per ear delay in seconds and shadow cutoff.
struct Binaural {
    float delay_left = 0, delay_right = 0;
    float shadow_left_hz = 20000, shadow_right_hz = 20000;
    float gain_left = 1, gain_right = 1;
};
constexpr float kHeadRadius = 0.0875f;
[[nodiscard]] Binaural binaural(Vec3 local) noexcept;

}  // namespace jage::audio
