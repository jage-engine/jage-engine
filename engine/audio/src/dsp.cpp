#include "jage/audio/dsp.hpp"

#include <algorithm>
#include <cmath>

namespace jage::audio::dsp {
namespace {
constexpr float kPi = 3.14159265358979f;
}

void Biquad::lowpass(float cutoff_hz, float rate) noexcept {
    const float w = 2 * kPi * std::clamp(cutoff_hz, 10.0f, rate * 0.49f) / rate;
    const float cw = std::cos(w), alpha = std::sin(w) / (2 * 0.70710678f);
    const float a0 = 1 + alpha;
    b0 = (1 - cw) / 2 / a0;
    b1 = (1 - cw) / a0;
    b2 = b0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha) / a0;
}

void Biquad::highpass(float cutoff_hz, float rate) noexcept {
    const float w = 2 * kPi * std::clamp(cutoff_hz, 10.0f, rate * 0.49f) / rate;
    const float cw = std::cos(w), alpha = std::sin(w) / (2 * 0.70710678f);
    const float a0 = 1 + alpha;
    b0 = (1 + cw) / 2 / a0;
    b1 = -(1 + cw) / a0;
    b2 = b0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha) / a0;
}

void OnePole::set(float cutoff_hz, float rate) noexcept {
    a = 1 - std::exp(-2 * kPi * std::clamp(cutoff_hz, 1.0f, rate * 0.49f) / rate);
}

Reverb::Reverb(float rate) : rate_(rate) {
    // mutually prime line lengths around 30 to 80 ms at size 1, room for size 2
    static constexpr float kMs[kLines] = {29.7f, 37.1f, 41.1f, 43.7f, 53.3f, 59.9f, 67.1f, 79.3f};
    for (std::size_t i = 0; i < kLines; ++i) {
        lines_[i].assign(static_cast<std::size_t>(kMs[i] * 0.002f * rate) + 8, 0.0f);
        length_[i] = static_cast<std::uint32_t>(kMs[i] * 0.001f * rate);
    }
    pre_.assign(static_cast<std::size_t>(0.2f * rate) + 2, 0.0f);
    set(params_);
}

void Reverb::set(const ReverbParams& p) noexcept {
    static constexpr float kMs[kLines] = {29.7f, 37.1f, 41.1f, 43.7f, 53.3f, 59.9f, 67.1f, 79.3f};
    params_ = p;
    const float size = std::clamp(p.size, 0.3f, 2.0f);
    const float decay = std::max(0.05f, p.decay);
    for (std::size_t i = 0; i < kLines; ++i) {
        length_[i] = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(kMs[i] * 0.001f * size * rate_), 8, static_cast<std::uint32_t>(lines_[i].size()) - 1);
        if (pos_[i] >= length_[i]) pos_[i] = 0;
        const float seconds = static_cast<float>(length_[i]) / rate_;
        gain_[i] = std::pow(10.0f, -3.0f * seconds / decay);
        // damping: the line's loop low-pass, lower with more damping and longer decays
        damp_[i].set(std::clamp(16000.0f * (1.05f - std::clamp(p.damping, 0.0f, 1.0f)), 800.0f, 20000.0f), rate_);
    }
    pre_len_ = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max(0.0f, p.pre_delay) * rate_), 1, static_cast<std::uint32_t>(pre_.size()) - 1);
    if (pre_pos_ >= pre_len_) pre_pos_ = 0;
    wet_ = std::max(0.0f, p.wet);
}

void Reverb::reset() noexcept {
    for (auto& l : lines_) std::fill(l.begin(), l.end(), 0.0f);
    std::fill(pre_.begin(), pre_.end(), 0.0f);
    for (auto& d : damp_) d.y = 0;
}

void Reverb::process(const float* in, float* out, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (wet_ <= 0.00001f) return;
    for (std::uint32_t f = 0; f < frames; ++f) {
        // pre-delay on the mono sum, the stereo difference rides on the input taps
        const float l = in[f * 2], r = in[f * 2 + 1];
        const float delayed = pre_[pre_pos_];
        pre_[pre_pos_] = 0.5f * (l + r);
        pre_pos_ = pre_pos_ + 1 >= pre_len_ ? 0 : pre_pos_ + 1;
        std::array<float, kLines> y{};
        float sum = 0;
        for (std::size_t i = 0; i < kLines; ++i) {
            y[i] = lines_[i][pos_[i]];
            sum += y[i];
        }
        const float house = sum * (2.0f / static_cast<float>(kLines));
        const float side = 0.5f * (l - r);
        for (std::size_t i = 0; i < kLines; ++i) {
            const float fb = (y[i] - house) * gain_[i];
            const float input = delayed + ((i & 1) != 0 ? side : -side) * 0.5f;
            float damped = damp_[i].process(fb);
            if (std::fabs(damped) < 1e-20f) { damped = 0; damp_[i].y = 0; }  // a decaying tail never reaches denormals
            lines_[i][pos_[i]] = damped + input * 0.35f;
            pos_[i] = pos_[i] + 1 >= length_[i] ? 0 : pos_[i] + 1;
        }
        const float ol = (y[0] - y[2] + y[4] - y[6] + y[1] * 0.5f) * 0.4f * wet_;
        const float orr = (y[1] - y[3] + y[5] - y[7] + y[2] * 0.5f) * 0.4f * wet_;
        if (channels >= 2) {
            out[f * channels] += ol;
            out[f * channels + 1] += orr;
        } else {
            out[f * channels] += 0.5f * (ol + orr);
        }
    }
}

void Limiter::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    for (std::uint32_t f = 0; f < frames; ++f) {
        float peak = 0;
        for (std::uint32_t c = 0; c < channels; ++c) peak = std::max(peak, std::fabs(io[f * channels + c]));
        const float need = peak * gain > ceiling ? ceiling / peak : 1.0f;
        gain = need < gain ? need : std::min(1.0f, gain + (1 - release) * (1 - gain) + 1e-6f);
        for (std::uint32_t c = 0; c < channels; ++c) io[f * channels + c] *= gain;
    }
}

float peak_of(const float* data, std::size_t count) noexcept {
    float p = 0;
    for (std::size_t i = 0; i < count; ++i) p = std::max(p, std::fabs(data[i]));
    return p;
}

void Meter::add(const float* data, std::uint32_t frames, std::uint32_t channels, float rate) noexcept {
    float p = 0;
    double sq = 0;
    const std::uint32_t n = frames * channels;
    for (std::uint32_t i = 0; i < n; ++i) {
        const float a = std::fabs(data[i]);
        p = std::max(p, a);
        sq += static_cast<double>(a) * static_cast<double>(a);
    }
    const float block_rms = n == 0 ? 0.0f : static_cast<float>(std::sqrt(sq / n));
    const float fall = std::exp(-static_cast<float>(frames) / (0.3f * rate));
    peak = std::max(p, peak * fall);
    rms = std::max(block_rms, rms * fall);
}

}  // namespace jage::audio::dsp
