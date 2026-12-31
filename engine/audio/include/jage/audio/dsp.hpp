#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/lifetime.hpp"

// The mixer's signal processing (manual chapter 30, "Signal path"): allocation-free after construction, safe on the audio thread.
namespace jage::audio::dsp {

// 4-point cubic Hermite interpolation between y1 and y2 at t in [0, 1).
[[nodiscard]] inline float hermite(float y0, float y1, float y2, float y3, float t) noexcept {
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
}

// RBJ biquad in transposed direct form II; `lowpass` and `highpass` set Butterworth (Q 0.7071) coefficients.
struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;
    void lowpass(float cutoff_hz, float rate) noexcept;
    void highpass(float cutoff_hz, float rate) noexcept;
    void reset() noexcept { z1 = z2 = 0; }
    [[nodiscard]] float process(float x) noexcept {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// One-pole low-pass: y += a (x - y); the head shadow and the reverb's damping.
struct OnePole {
    float a = 1, y = 0;
    void set(float cutoff_hz, float rate) noexcept;
    [[nodiscard]] float process(float x) noexcept { y += a * (x - y); return y; }
};

struct ReverbParams {
    float decay = 1.5f;     // RT60 in seconds
    float wet = 0;          // linear return gain
    float damping = 0.5f;   // high frequencies decay this much faster (0: as fast as the lows, 1: very dull)
    float pre_delay = 0.01f;// seconds
    float size = 1;         // scales the delay lines, 0.3 to 2
    friend bool operator==(const ReverbParams&, const ReverbParams&) = default;
};

// An 8-line feedback delay network with a Householder matrix, stereo in and out.
class Reverb {
public:
    explicit Reverb(float rate);
    void set(const ReverbParams& p) noexcept;
    // Adds the reverb of `in` (interleaved stereo) into `out` (interleaved, `channels` wide; the return goes to the front pair).
    void process(const float* in, float* out, std::uint32_t frames, std::uint32_t channels) noexcept;
    void reset() noexcept;
    [[nodiscard]] const ReverbParams& params() const noexcept JAGE_LIFETIMEBOUND { return params_; }
    // The longest silence its output holds between two sounds of one tail: the pre-delay and the longest line.
    [[nodiscard]] std::uint32_t hold_frames() const noexcept { return pre_len_ + *std::max_element(length_.begin(), length_.end()); }

private:
    static constexpr std::size_t kLines = 8;
    float rate_;
    ReverbParams params_{};
    std::array<std::vector<float>, kLines> lines_;
    std::array<std::uint32_t, kLines> length_{}, pos_{};
    std::array<float, kLines> gain_{};
    std::array<OnePole, kLines> damp_{};
    std::vector<float> pre_;
    std::uint32_t pre_pos_ = 0, pre_len_ = 1;
    float wet_ = 0;
};

// How long a delaying processor still runs after its input: `span` frames past the last input, and past the last output it feeds back.
struct TailHold {
    static constexpr float kSilence = 1e-4f;  // -80 dB
    std::uint32_t left = 0;
    void add(bool in, bool out, std::uint32_t frames, std::uint32_t span) noexcept { left = in || out ? span : left - std::min(left, frames); }
};

// A peak limiter on the master: instant attack to `ceiling`, exponential release.
struct Limiter {
    float ceiling = 0.98f;
    float release = 0.9995f;  // per frame at 48 kHz, about 40 ms
    float gain = 1;
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;
};

// The largest magnitude of `count` samples.
[[nodiscard]] float peak_of(const float* data, std::size_t count) noexcept;

// Peak and RMS of a block, folded into decaying meters (about 300 ms).
struct Meter {
    float peak = 0, rms = 0;
    void add(const float* data, std::uint32_t frames, std::uint32_t channels, float rate) noexcept;
};

}  // namespace jage::audio::dsp
