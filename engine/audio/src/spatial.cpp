#include "jage/audio/spatial.hpp"

#include <algorithm>
#include <cmath>

namespace jage::audio {
namespace {
constexpr float kPi = 3.14159265358979f;

Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(Vec3 a) noexcept { return std::sqrt(dot(a, a)); }

struct Layout { std::uint32_t count; float azimuth[kMaxOutputChannels]; bool lfe[kMaxOutputChannels]; };
const Layout* layout_of(std::uint32_t channels) noexcept {
    static constexpr Layout kQuad{4, {-45, 45, -135, 135}, {}};
    static constexpr Layout k51{6, {-30, 30, 0, 0, -110, 110}, {false, false, false, true, false, false}};
    static constexpr Layout k71{8, {-30, 30, 0, 0, -150, 150, -90, 90}, {false, false, false, true, false, false, false, false}};
    switch (channels) {
        case 4: return &kQuad;
        case 6: return &k51;
        case 8: return &k71;
        default: return nullptr;
    }
}

float wrap_degrees(float a) noexcept {
    while (a > 180) a -= 360;
    while (a <= -180) a += 360;
    return a;
}
}  // namespace

// v rotated by the conjugate of q
Vec3 inverse_rotate(Quat q, Vec3 v) noexcept {
    const float x = -q.x, y = -q.y, z = -q.z, w = q.w;
    const float tx = 2 * (y * v.z - z * v.y), ty = 2 * (z * v.x - x * v.z), tz = 2 * (x * v.y - y * v.x);
    return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz), v.z + w * tz + (x * ty - y * tx)};
}

bool speaker_direction(std::uint32_t channels, std::uint32_t channel, Vec3& out) noexcept {
    const Layout* const layout = layout_of(channels);
    if (layout == nullptr || channel >= layout->count || layout->lfe[channel]) return false;
    const float a = layout->azimuth[channel] * kPi / 180;
    out = {std::sin(a), 0, -std::cos(a)};
    return true;
}

float distance_gain(Rolloff rolloff, float distance, float min_distance, float max_distance, std::span<const CurvePoint> curve) noexcept {
    const float lo = std::max(0.0001f, min_distance), hi = std::max(lo, max_distance);
    switch (rolloff) {
        case Rolloff::Linear:
            return hi <= lo ? (distance <= lo ? 1.0f : 0.0f) : 1.0f - (std::clamp(distance, lo, hi) - lo) / (hi - lo);
        case Rolloff::Custom: {
            if (curve.empty()) return 1;
            if (distance <= curve.front().distance) return curve.front().gain;
            for (std::size_t i = 1; i < curve.size(); ++i)
                if (distance <= curve[i].distance) {
                    const float span = curve[i].distance - curve[i - 1].distance;
                    const float t = span <= 0 ? 1.0f : (distance - curve[i - 1].distance) / span;
                    return curve[i - 1].gain + (curve[i].gain - curve[i - 1].gain) * t;
                }
            return curve.back().gain;
        }
        case Rolloff::Logarithmic:
        default:
            return lo / std::clamp(distance, lo, hi);
    }
}

Vec3 listener_local(const Listener& l, Vec3 source) noexcept {
    const Vec3 d = sub(source, l.position);
    const float len = length(d);
    if (len < 1e-5f) return {};
    const Vec3 n{d.x / len, d.y / len, d.z / len};
    return inverse_rotate(l.rotation, n);
}

float doppler_factor(const Listener& l, Vec3 source, Vec3 source_velocity, float level) noexcept {
    if (!(level > 0)) return 1;
    const Vec3 d = sub(l.position, source);
    const float len = length(d);
    if (len < 1e-4f) return 1;
    const Vec3 u{d.x / len, d.y / len, d.z / len};
    const float vs = std::clamp(dot(source_velocity, u), -kSpeedOfSound * 0.9f, kSpeedOfSound * 0.9f);
    const float vl = std::clamp(-dot(l.velocity, u), -kSpeedOfSound * 0.9f, kSpeedOfSound * 0.9f);
    const float f = (kSpeedOfSound + vl) / (kSpeedOfSound - vs);
    const float out = 1 + (f - 1) * level;
    return std::isnan(out) ? 1.0f : std::clamp(out, 0.25f, 4.0f);  // a NaN position or velocity: no shift
}

PanGains pan(Vec3 local, std::uint32_t channels, float spread_degrees) noexcept {
    PanGains out;
    const float horizontal = std::sqrt(local.x * local.x + local.z * local.z);
    const float azimuth = horizontal < 1e-5f ? 0.0f : std::atan2(local.x, -local.z) * 180 / kPi;  // 0 ahead, 90 right
    const float spread = std::clamp(spread_degrees, 0.0f, 360.0f) / 360.0f;
    // a source overhead or below centres: its horizontal share is small
    const float focus = std::clamp(horizontal * 1.5f, 0.0f, 1.0f) * (1 - spread);
    if (channels <= 1) {
        out.g[0] = 1;
        return out;
    }
    const Layout* layout = layout_of(channels);
    if (layout == nullptr) {
        const float p = std::sin(azimuth * kPi / 180) * focus;  // front and back fold onto the stereo line
        const float a = (p + 1) * kPi / 4;
        out.g[0] = std::cos(a);
        out.g[1] = std::sin(a);
        return out;
    }
    // pairwise equal-power panning between the two speakers around the azimuth
    int best_left = -1, best_right = -1;
    float left_gap = 361, right_gap = 361;
    for (std::uint32_t i = 0; i < layout->count; ++i) {
        if (layout->lfe[i]) continue;
        const float d = wrap_degrees(layout->azimuth[i] - azimuth);
        if (d <= 0 && -d < left_gap) { left_gap = -d; best_left = static_cast<int>(i); }
        if (d >= 0 && d < right_gap) { right_gap = d; best_right = static_cast<int>(i); }
    }
    std::uint32_t speakers = 0;
    for (std::uint32_t i = 0; i < layout->count; ++i) speakers += layout->lfe[i] ? 0 : 1;
    const float omni = 1.0f / std::sqrt(static_cast<float>(speakers));
    if (best_left >= 0 && best_right >= 0) {
        const float total = left_gap + right_gap;
        const float t = total <= 0 ? 0.0f : left_gap / total;
        out.g[static_cast<std::size_t>(best_left)] += std::cos(t * kPi / 2);
        out.g[static_cast<std::size_t>(best_right)] += std::sin(t * kPi / 2);
    }
    for (std::uint32_t i = 0; i < layout->count; ++i) out.g[i] = layout->lfe[i] ? 0.0f : out.g[i] * focus + omni * (1 - focus);
    return out;
}

PanGains balance(float p, std::uint32_t channels) noexcept {
    PanGains out;
    const float b = std::clamp(p, -1.0f, 1.0f);
    for (std::uint32_t i = 0; i < std::min(channels, kMaxOutputChannels); ++i) out.g[i] = 1;
    if (channels >= 2) {
        out.g[0] = b > 0 ? 1 - b : 1.0f;
        out.g[1] = b < 0 ? 1 + b : 1.0f;
    }
    if (const Layout* layout = layout_of(channels))
        for (std::uint32_t i = 2; i < layout->count; ++i) out.g[i] = 0;  // 2D sound stays on the front pair
    return out;
}

Binaural binaural(Vec3 local) noexcept {
    Binaural b;
    const float lateral = std::clamp(local.x, -1.0f, 1.0f);
    const float theta = std::asin(std::fabs(lateral));
    const float itd = kHeadRadius / kSpeedOfSound * (theta + std::sin(theta));
    const float shade = std::fabs(lateral);
    const float contra_hz = 20000.0f * std::pow(1500.0f / 20000.0f, shade);
    // behind the head both ears lose some air: the front and back cue
    const float rear = local.z > 0 ? std::clamp(local.z, 0.0f, 1.0f) : 0.0f;
    const float rear_hz = 20000.0f * std::pow(9000.0f / 20000.0f, rear);
    if (lateral >= 0) {
        b.delay_left = itd;
        b.shadow_left_hz = std::min(contra_hz, rear_hz);
        b.shadow_right_hz = rear_hz;
        b.gain_left = 1 - 0.3f * shade;
    } else {
        b.delay_right = itd;
        b.shadow_right_hz = std::min(contra_hz, rear_hz);
        b.shadow_left_hz = rear_hz;
        b.gain_right = 1 - 0.3f * shade;
    }
    return b;
}

}  // namespace jage::audio
