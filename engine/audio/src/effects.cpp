#include "jage/audio/effects.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace jage::audio::dsp {
namespace {
constexpr float kPi = 3.14159265358979f;
constexpr double kTwoPi = 6.283185307179586476925;
constexpr std::uint32_t kSub = 32;

constexpr EffectParamInfo kEqParams[] = {
    {"b0_type", 0, 5, 0, true}, {"b0_hz", 20, 20000, 63}, {"b0_gain_db", -24, 24, 0}, {"b0_q", 0.1f, 18, 0.7071f},
    {"b1_type", 0, 5, 0, true}, {"b1_hz", 20, 20000, 125}, {"b1_gain_db", -24, 24, 0}, {"b1_q", 0.1f, 18, 0.7071f},
    {"b2_type", 0, 5, 0, true}, {"b2_hz", 20, 20000, 250}, {"b2_gain_db", -24, 24, 0}, {"b2_q", 0.1f, 18, 0.7071f},
    {"b3_type", 0, 5, 0, true}, {"b3_hz", 20, 20000, 500}, {"b3_gain_db", -24, 24, 0}, {"b3_q", 0.1f, 18, 0.7071f},
    {"b4_type", 0, 5, 0, true}, {"b4_hz", 20, 20000, 1000}, {"b4_gain_db", -24, 24, 0}, {"b4_q", 0.1f, 18, 0.7071f},
    {"b5_type", 0, 5, 0, true}, {"b5_hz", 20, 20000, 2000}, {"b5_gain_db", -24, 24, 0}, {"b5_q", 0.1f, 18, 0.7071f},
    {"b6_type", 0, 5, 0, true}, {"b6_hz", 20, 20000, 4000}, {"b6_gain_db", -24, 24, 0}, {"b6_q", 0.1f, 18, 0.7071f},
    {"b7_type", 0, 5, 0, true}, {"b7_hz", 20, 20000, 8000}, {"b7_gain_db", -24, 24, 0}, {"b7_q", 0.1f, 18, 0.7071f},
    {"bands", 0, 8, 0, true},
};
constexpr EffectParamInfo kCompressorParams[] = {
    {"threshold_db", -60, 0, -18}, {"ratio", 1, 100, 4}, {"knee_db", 0, 24, 6}, {"attack_ms", 0.1f, 200, 10},
    {"release_ms", 1, 2000, 100}, {"makeup_db", 0, 24, 0}, {"rms", 0, 1, 0, true},
};
constexpr EffectParamInfo kEchoParams[] = {
    {"time_ms", 1, 2000, 300}, {"feedback", 0, 0.95f, 0.4f}, {"damping_hz", 500, 20000, 8000}, {"ping_pong", 0, 1, 0, true},
};
constexpr EffectParamInfo kDistortionParams[] = {
    {"drive_db", 0, 48, 12}, {"mode", 0, 1, 0, true}, {"tone_hz", 500, 20000, 12000}, {"level_db", -24, 12, 0},
};
constexpr EffectParamInfo kChorusParams[] = {
    {"rate_hz", 0, 10, 0.8f}, {"depth_ms", 0, 10, 2}, {"delay_ms", 1, 40, 12}, {"feedback", -0.9f, 0.9f, 0},
};
constexpr EffectParamInfo kPhaserParams[] = {
    {"rate_hz", 0, 10, 0.5f}, {"depth", 0, 1, 0.7f}, {"feedback", -0.9f, 0.9f, 0.3f}, {"stages", 2, 12, 4, true},
    {"centre_hz", 100, 8000, 1000}, {"spread", 0, 4, 2},
};
constexpr EffectParamInfo kReverbParams[] = {
    {"decay", 0.1f, 20, 1.5f}, {"damping", 0, 1, 0.5f}, {"pre_delay", 0, 0.2f, 0.01f}, {"size", 0.3f, 2, 1}, {"wet", 0, 4, 1},
};
constexpr EffectParamInfo kConvolutionParams[] = {
    {"wet_db", -60, 12, 0},
};
constexpr EffectParamInfo kSendParams[] = {
    {"level", 0, 2, 1},
};
constexpr std::string_view kTypeNames[] = {"eq", "compressor", "echo", "distortion", "chorus", "phaser", "reverb", "convolution"};

// The channel orders of the mixer: quad L R Ls Rs; 5.1 L R C LFE Ls Rs; 7.1 L R C LFE Lb Rb Ls Rs.
struct ChannelMap {
    int lfe = -1;
    std::array<std::uint8_t, 8> partner{0, 1, 2, 3, 4, 5, 6, 7};  // the other channel of its pair, or itself
    std::array<std::uint8_t, 8> second{};                          // 1 for the second channel of a pair
};

ChannelMap channel_map(std::uint32_t channels) noexcept {
    ChannelMap m;
    auto pair = [&m](std::uint8_t a, std::uint8_t b) {
        m.partner[a] = b;
        m.partner[b] = a;
        m.second[b] = 1;
    };
    switch (channels) {
        case 2: pair(0, 1); break;
        case 4: pair(0, 1); pair(2, 3); break;
        case 6: pair(0, 1); pair(4, 5); m.lfe = 3; break;
        case 8: pair(0, 1); pair(4, 5); pair(6, 7); m.lfe = 3; break;
        default: break;
    }
    return m;
}

float db_to_gain(float db) noexcept { return std::pow(10.0f, db / 20.0f); }

// Bristow-Johnson, Audio EQ Cookbook: 0 peak, 1 low shelf, 2 high shelf, 3 low-pass, 4 high-pass, 5 notch.
void cookbook(Biquad& f, int type, float hz, float gain_db, float q, float rate) noexcept {
    const float w = 2 * kPi * std::clamp(hz, 10.0f, rate * 0.49f) / rate;
    const float cw = std::cos(w), sw = std::sin(w);
    const float a = std::pow(10.0f, gain_db / 40.0f);
    const float alpha = sw / (2 * std::max(q, 0.01f));
    const float sa = 2 * std::sqrt(a) * alpha;
    float b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    switch (type) {
        case 1:
            b0 = a * ((a + 1) - (a - 1) * cw + sa);
            b1 = 2 * a * ((a - 1) - (a + 1) * cw);
            b2 = a * ((a + 1) - (a - 1) * cw - sa);
            a0 = (a + 1) + (a - 1) * cw + sa;
            a1 = -2 * ((a - 1) + (a + 1) * cw);
            a2 = (a + 1) + (a - 1) * cw - sa;
            break;
        case 2:
            b0 = a * ((a + 1) + (a - 1) * cw + sa);
            b1 = -2 * a * ((a - 1) + (a + 1) * cw);
            b2 = a * ((a + 1) + (a - 1) * cw - sa);
            a0 = (a + 1) - (a - 1) * cw + sa;
            a1 = 2 * ((a - 1) - (a + 1) * cw);
            a2 = (a + 1) - (a - 1) * cw - sa;
            break;
        case 3:
            b0 = (1 - cw) / 2; b1 = 1 - cw; b2 = (1 - cw) / 2;
            a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
            break;
        case 4:
            b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2;
            a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
            break;
        case 5:
            b0 = 1; b1 = -2 * cw; b2 = 1;
            a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
            break;
        default:
            b0 = 1 + alpha * a; b1 = -2 * cw; b2 = 1 - alpha * a;
            a0 = 1 + alpha / a; a1 = -2 * cw; a2 = 1 - alpha / a;
            break;
    }
    f.b0 = b0 / a0;
    f.b1 = b1 / a0;
    f.b2 = b2 / a0;
    f.a1 = a1 / a0;
    f.a2 = a2 / a0;
}

int whole(float v) noexcept { return static_cast<int>(v + 0.5f); }

void shape_of(Biquad& f, const Biquad& from) noexcept { f.b0 = from.b0; f.b1 = from.b1; f.b2 = from.b2; f.a1 = from.a1; f.a2 = from.a2; }

// The coefficients a share of the way between two filters: a corner that moves takes no step.
void shape_between(Biquad& f, const Biquad& from, const Biquad& to, float share) noexcept {
    f.b0 = from.b0 + (to.b0 - from.b0) * share;
    f.b1 = from.b1 + (to.b1 - from.b1) * share;
    f.b2 = from.b2 + (to.b2 - from.b2) * share;
    f.a1 = from.a1 + (to.a1 - from.a1) * share;
    f.a2 = from.a2 + (to.a2 - from.a2) * share;
}

// Visits the block in sub-blocks of at most 32 frames with the ramp's positions at their start and end.
template <class F>
void sub_blocks(std::uint32_t frames, F&& f) {
    const float inv = 1.0f / static_cast<float>(frames);
    for (std::uint32_t start = 0; start < frames; start += kSub) {
        const std::uint32_t n = std::min(kSub, frames - start);
        f(start, n, static_cast<float>(start) * inv, static_cast<float>(start + n) * inv);
    }
}

// Zeroes a value that would decay into denormals.
float settle(float v) noexcept { return std::fabs(v) < 1e-20f ? 0.0f : v; }
}  // namespace

std::span<const EffectParamInfo> effect_params(EffectType type) noexcept {
    switch (type) {
        case EffectType::Eq: return kEqParams;
        case EffectType::Compressor: return kCompressorParams;
        case EffectType::Echo: return kEchoParams;
        case EffectType::Distortion: return kDistortionParams;
        case EffectType::Chorus: return kChorusParams;
        case EffectType::Phaser: return kPhaserParams;
        case EffectType::Reverb: return kReverbParams;
        case EffectType::Convolution: return kConvolutionParams;
        case EffectType::Send: return kSendParams;
    }
    return {};
}

int effect_param_index(EffectType type, std::string_view name) noexcept {
    const auto params = effect_params(type);
    for (std::size_t i = 0; i < params.size(); ++i)
        if (params[i].name == name) return static_cast<int>(i);
    return -1;
}

std::string_view effect_type_name(EffectType type) {
    const auto i = static_cast<std::size_t>(type);
    return i < std::size(kTypeNames) ? kTypeNames[i] : std::string_view{};
}

bool effect_type_from_name(std::string_view name, EffectType& out) {
    for (std::size_t i = 0; i < std::size(kTypeNames); ++i)
        if (kTypeNames[i] == name) {
            out = static_cast<EffectType>(i);
            return true;
        }
    return false;
}

void ParamRamp::init(EffectType t) noexcept {
    type = t;
    const auto params = effect_params(t);
    count = static_cast<std::uint32_t>(std::min<std::size_t>(params.size(), kMax));
    for (std::uint32_t i = 0; i < count; ++i) cur[i] = target[i] = params[i].def;
}

void ParamRamp::set(std::uint32_t param, float value) noexcept {
    if (param >= count || !std::isfinite(value)) return;
    const EffectParamInfo& p = effect_params(type)[param];
    target[param] = std::clamp(value, p.min, p.max);
}

// ---- eq

void ParametricEq::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = channels;
    state_.assign(static_cast<std::size_t>(channels) * kBands, Biquad{});
    old_ = state_;
    reset();
}

void ParametricEq::reset() noexcept {
    params_.snap();
    for (Biquad& b : state_) b.reset();
}

void ParametricEq::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_) return;
    using Values = std::array<float, ParamRamp::kMax>;
    const auto count = [](const Values& v) { return static_cast<std::uint32_t>(std::clamp(whole(v[kBandCount]), 0, static_cast<int>(kBands))); };
    const auto type = [](const Values& v, std::uint32_t b) { return whole(v[param(b, kType)]); };
    const std::uint32_t was = count(params_.cur), bands = count(params_.target);
    const auto kept = [&](std::uint32_t b) { return b < was && type(params_.cur, b) == type(params_.target, b); };
    bool switched = was != bands;
    for (std::uint32_t b = 0; b < bands; ++b) switched = switched || !kept(b);
    if (switched) {
        // the bands of before run on beside the new ones and fade out over the block
        std::copy(state_.begin(), state_.end(), old_.begin());
        for (std::uint32_t c = 0; c < channels; ++c)
            for (std::uint32_t b = 0; b < bands; ++b) if (!kept(b)) state_[static_cast<std::size_t>(c) * kBands + b].reset();
    }
    bool moving = switched;
    for (std::uint32_t i = 0; i < bands * kPerBand; ++i) moving = moving || params_.cur[i] != params_.target[i];
    const auto shape = [&](std::array<Biquad, kBands>& out, const Values& types, std::uint32_t many, float t) {
        for (std::uint32_t b = 0; b < many; ++b)
            cookbook(out[b], type(types, b), params_.at(param(b, kHz), t), params_.at(param(b, kGainDb), t), params_.at(param(b, kQ), t), rate_);
    };
    const float inv = 1.0f / static_cast<float>(frames);
    if (bands > 0 || switched) {
        sub_blocks(frames, [&](std::uint32_t start, std::uint32_t n, float t0, float t1) {
            std::array<Biquad, kBands> from{}, to{}, gone_from{}, gone_to{};
            shape(to, params_.target, bands, t1);
            if (moving) shape(from, params_.target, bands, t0);
            if (switched) { shape(gone_from, params_.cur, was, t0); shape(gone_to, params_.cur, was, t1); }
            for (std::uint32_t c = 0; c < channels; ++c) {
                Biquad* st = state_.data() + static_cast<std::size_t>(c) * kBands;
                Biquad* before = old_.data() + static_cast<std::size_t>(c) * kBands;
                for (std::uint32_t b = 0; b < bands; ++b) shape_of(st[b], to[b]);
                for (std::uint32_t f = start; f < start + n; ++f) {
                    float& sample = io[static_cast<std::size_t>(f) * channels + c];
                    float x = sample;
                    if (!moving) {
                        for (std::uint32_t b = 0; b < bands; ++b) x = st[b].process(x);
                        sample = x;
                        continue;
                    }
                    const float share = static_cast<float>(f - start + 1) / static_cast<float>(n);
                    for (std::uint32_t b = 0; b < bands; ++b) {
                        shape_between(st[b], from[b], to[b], share);
                        x = st[b].process(x);
                    }
                    if (switched) {
                        float y = sample;
                        for (std::uint32_t b = 0; b < was; ++b) {
                            shape_between(before[b], gone_from[b], gone_to[b], share);
                            y = before[b].process(y);
                        }
                        x = y + (x - y) * (static_cast<float>(f + 1) * inv);
                    }
                    sample = x;
                }
                for (std::uint32_t b = 0; b < bands; ++b) {
                    st[b].z1 = settle(st[b].z1);
                    st[b].z2 = settle(st[b].z2);
                }
            }
        });
    }
    params_.snap();
}

// ---- compressor

void Compressor::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = channels;
    reset();
}

void Compressor::reset() noexcept {
    params_.snap();
    y1_ = yl_ = mean_square_ = reduction_db_ = 0;
}

void Compressor::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_) return;
    const int lfe = channel_map(channels).lfe;
    const float rms0 = whole(params_.cur[kRms]) != 0 ? 1.0f : 0.0f, rms1 = whole(params_.target[kRms]) != 0 ? 1.0f : 0.0f;
    const float inv = 1.0f / static_cast<float>(frames);
    const float rms_coef = std::exp(-1.0f / (0.01f * rate_));
    const std::uint32_t detected = channels - (lfe >= 0 ? 1u : 0u);
    sub_blocks(frames, [&](std::uint32_t start, std::uint32_t n, float t0, float t1) {
        const float threshold = params_.at(kThresholdDb, t1), ratio = params_.at(kRatio, t1), knee = params_.at(kKneeDb, t1);
        const float attack = std::exp(-1.0f / (params_.at(kAttackMs, t1) * 0.001f * rate_));
        const float release = std::exp(-1.0f / (params_.at(kReleaseMs, t1) * 0.001f * rate_));
        const float m0 = params_.at(kMakeupDb, t0), m1 = params_.at(kMakeupDb, t1);
        const float slope = 1.0f / ratio - 1.0f;
        for (std::uint32_t i = 0; i < n; ++i) {
            float* frame = io + static_cast<std::size_t>(start + i) * channels;
            // the mean square runs under the peak detector too, so a switch between them finds its level
            float sum = 0, peak = 0;
            for (std::uint32_t c = 0; c < channels; ++c)
                if (static_cast<int>(c) != lfe) { sum += frame[c] * frame[c]; peak = std::max(peak, std::fabs(frame[c])); }
            mean_square_ = settle(rms_coef * mean_square_ + (1 - rms_coef) * sum / static_cast<float>(std::max(1u, detected)));
            const float rms = rms0 == rms1 ? rms1 : rms0 + (rms1 - rms0) * (static_cast<float>(start + i + 1) * inv);
            const float mean_db = rms > 0 ? 10.0f * std::log10(std::max(mean_square_, 1e-12f)) : 0.0f;
            const float peak_db = rms < 1 ? 20.0f * std::log10(std::max(peak, 1e-6f)) : 0.0f;
            const float level_db = rms <= 0 ? peak_db : rms >= 1 ? mean_db : peak_db + (mean_db - peak_db) * rms;
            const float over = level_db - threshold;
            float out_db;
            if (2 * over < -knee) {
                out_db = level_db;
            } else if (2 * std::fabs(over) <= knee && knee > 0) {
                const float k = over + knee / 2;
                out_db = level_db + slope * k * k / (2 * knee);
            } else {
                out_db = threshold + over / ratio;
            }
            const float xl = level_db - out_db;
            y1_ = std::max(xl, release * y1_ + (1 - release) * xl);
            yl_ = settle(attack * yl_ + (1 - attack) * y1_);
            const float makeup = m0 + (m1 - m0) * (static_cast<float>(i + 1) / static_cast<float>(n));
            const float gain = db_to_gain(makeup - yl_);
            for (std::uint32_t c = 0; c < channels; ++c) frame[c] *= gain;
        }
    });
    reduction_db_ = yl_;
    params_.snap();
}

// ---- echo

void Echo::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = std::min<std::uint32_t>(channels, 8);
    length_ = static_cast<std::uint32_t>(kMaxMs * 0.001f * rate) + 4;
    lines_.assign(static_cast<std::size_t>(channels_) * length_, 0.0f);
    reset();
}

std::uint32_t Echo::delay_frames(float ms) const noexcept {
    const float d = ms * 0.001f * rate_ + 0.5f;
    return std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max(d, 1.0f)), 1, length_ - 1);
}

void Echo::reset() noexcept {
    params_.snap();
    std::fill(lines_.begin(), lines_.end(), 0.0f);
    pos_ = 0;
    delay_ = length_ > 1 ? delay_frames(params_.target[kTimeMs]) : 1;
    for (OnePole& d : damp_) d.y = 0;
}

void Echo::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_ || length_ == 0) return;
    const ChannelMap map = channel_map(channels);
    const float cross0 = whole(params_.cur[kPingPong]) != 0 ? 1.0f : 0.0f, cross1 = whole(params_.target[kPingPong]) != 0 ? 1.0f : 0.0f;
    const std::uint32_t old_delay = delay_, new_delay = delay_frames(params_.target[kTimeMs]);
    const float inv = 1.0f / static_cast<float>(frames);
    sub_blocks(frames, [&](std::uint32_t start, std::uint32_t n, float t0, float t1) {
        const float fb0 = params_.at(kFeedback, t0), fb1 = params_.at(kFeedback, t1);
        for (std::uint32_t c = 0; c < channels; ++c) damp_[c].set(params_.at(kDampingHz, t1), rate_);
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint32_t f = start + i;
            float* frame = io + static_cast<std::size_t>(f) * channels;
            const float fb = fb0 + (fb1 - fb0) * (static_cast<float>(i + 1) / static_cast<float>(n));
            const std::uint32_t ra = (pos_ + length_ - old_delay) % length_, rb = (pos_ + length_ - new_delay) % length_;
            const float mix = static_cast<float>(f + 1) * inv;
            std::array<float, 8> tap{};
            for (std::uint32_t c = 0; c < channels; ++c) {
                const float* line = lines_.data() + static_cast<std::size_t>(c) * length_;
                tap[c] = old_delay == new_delay ? line[ra] : line[ra] + (line[rb] - line[ra]) * mix;
            }
            for (std::uint32_t c = 0; c < channels; ++c) {
                const float other = tap[map.partner[c]];
                const float fed = cross0 == cross1 ? (cross1 > 0 ? other : tap[c]) : tap[c] + (other - tap[c]) * (cross0 + (cross1 - cross0) * mix);
                const float back = settle(damp_[c].process(fed));
                damp_[c].y = back;
                lines_[static_cast<std::size_t>(c) * length_ + pos_] = frame[c] + fb * back;
                frame[c] = tap[c];
            }
            pos_ = pos_ + 1 == length_ ? 0 : pos_ + 1;
        }
    });
    delay_ = new_delay;
    params_.snap();
}

// ---- distortion

void Distortion::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = channels;
    state_.assign(channels, Channel{});
    // half-band low-pass: windowed sinc at a quarter of the doubled rate, Kaiser beta 8
    constexpr double kBeta = 8.0;
    auto bessel_i0 = [](double x) {
        double sum = 1, term = 1;
        for (int k = 1; k < 30; ++k) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    const double centre = static_cast<double>(kTaps - 1) / 2;
    double total = 0;
    for (std::uint32_t m = 0; m < kHist; ++m) {
        const double n = 2.0 * m - centre;
        const double r = n / centre;
        const double window = bessel_i0(kBeta * std::sqrt(std::max(0.0, 1 - r * r))) / bessel_i0(kBeta);
        const double h = std::sin(kTwoPi * n / 4) / (kTwoPi * n / 2) * window;
        even_taps_[m] = static_cast<float>(h);
        total += h;
    }
    for (float& t : even_taps_) t = static_cast<float>(static_cast<double>(t) * (0.5 / total));
    reset();
}

void Distortion::reset() noexcept {
    params_.snap();
    for (Channel& c : state_) c = Channel{};
}

void Distortion::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_) return;
    const float hard0 = whole(params_.cur[kMode]) != 0 ? 1.0f : 0.0f, hard1 = whole(params_.target[kMode]) != 0 ? 1.0f : 0.0f;
    const float inv = 1.0f / static_cast<float>(frames);
    const auto shape = [](float v, float hard) noexcept {
        if (hard <= 0) return std::tanh(v);
        const float clipped = std::clamp(v, -1.0f, 1.0f);
        return hard >= 1 ? clipped : clipped * hard + std::tanh(v) * (1 - hard);
    };
    sub_blocks(frames, [&](std::uint32_t start, std::uint32_t n, float t0, float t1) {
        const float d0 = params_.at(kDriveDb, t0), d1 = params_.at(kDriveDb, t1);
        const float l0 = params_.at(kLevelDb, t0), l1 = params_.at(kLevelDb, t1);
        const float g0 = db_to_gain(d0), g1 = db_to_gain(d1);
        const float o0 = db_to_gain(l0 - 0.5f * d0), o1 = db_to_gain(l1 - 0.5f * d1);
        const bool sweeps = params_.cur[kToneHz] != params_.target[kToneHz];
        Biquad tone0, tone1;
        tone1.lowpass(params_.at(kToneHz, t1), rate_);
        if (sweeps) tone0.lowpass(params_.at(kToneHz, t0), rate_);
        for (std::uint32_t c = 0; c < channels; ++c) {
            Channel& ch = state_[c];
            shape_of(ch.tone, tone1);
            for (std::uint32_t i = 0; i < n; ++i) {
                const float t = static_cast<float>(i + 1) / static_cast<float>(n);
                const float drive = g0 + (g1 - g0) * t, level = o0 + (o1 - o0) * t;
                float& sample = io[static_cast<std::size_t>(start + i) * channels + c];
                ch.x.push(sample);
                const float* xa = ch.x.ago();
                float v0 = 0;
                for (std::uint32_t m = 0; m < kHist; ++m) v0 += even_taps_[m] * xa[m];
                v0 *= 2;
                const float v1 = xa[kHalfK];
                const float hard = hard0 == hard1 ? hard1 : hard0 + (hard1 - hard0) * (static_cast<float>(start + i + 1) * inv);
                const float w0 = shape(drive * v0, hard), w1 = shape(drive * v1, hard);
                ch.even.push(w0);
                ch.odd.push(w1);
                const float* we = ch.even.ago();
                float y = 0.5f * ch.odd.ago()[kHalfK + 1];
                for (std::uint32_t m = 0; m < kHist; ++m) y += even_taps_[m] * we[m];
                if (sweeps) shape_between(ch.tone, tone0, tone1, t);
                sample = ch.tone.process(y) * level;
            }
            ch.tone.z1 = settle(ch.tone.z1);
            ch.tone.z2 = settle(ch.tone.z2);
        }
    });
    params_.snap();
}

// ---- chorus

void Chorus::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = std::min<std::uint32_t>(channels, 8);
    length_ = static_cast<std::uint32_t>(0.051f * rate) + 8;
    lines_.assign(static_cast<std::size_t>(channels_) * length_, 0.0f);
    reset();
}

void Chorus::reset() noexcept {
    params_.snap();
    std::fill(lines_.begin(), lines_.end(), 0.0f);
    feedback_tap_.fill(0);
    pos_ = 0;
    lfo_ = 0;
}

void Chorus::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_ || length_ == 0) return;
    const ChannelMap map = channel_map(channels);
    const float to_frames = 0.001f * rate_;
    const float max_delay = static_cast<float>(length_ - 4);
    const double turns_per_frame = static_cast<double>(params_.target[kRateHz]) / static_cast<double>(rate_);
    const double rate0 = static_cast<double>(params_.cur[kRateHz]) / static_cast<double>(rate_);
    const float depth0 = params_.cur[kDepthMs] * to_frames, depth1 = params_.target[kDepthMs] * to_frames;
    const float delay0 = params_.cur[kDelayMs] * to_frames, delay1 = params_.target[kDelayMs] * to_frames;
    // a slow change glides; one that would bend the pitch by more than a quarter fades between two taps
    const bool jump = std::fabs(depth1 - depth0) + std::fabs(delay1 - delay0) > 0.25f * static_cast<float>(frames);
    for (std::uint32_t f = 0; f < frames; ++f) {
        const float t = static_cast<float>(f + 1) / static_cast<float>(frames);
        const float depth = jump ? depth1 : depth0 + (depth1 - depth0) * t, delay = jump ? delay1 : delay0 + (delay1 - delay0) * t, fb = params_.at(kFeedback, t);
        float* frame = io + static_cast<std::size_t>(f) * channels;
        for (std::uint32_t c = 0; c < channels; ++c) {
            if (static_cast<int>(c) == map.lfe) continue;
            float* line = lines_.data() + static_cast<std::size_t>(c) * length_;
            const auto read = [&](float at) noexcept {
                const float d = std::clamp(at, 3.0f, max_delay);
                const float back = std::floor(d);
                const float frac = d - back;
                const std::uint32_t i = (pos_ + length_ - static_cast<std::uint32_t>(back)) % length_;
                // samples at delays back - 1, back, back + 1, back + 2, read between the middle two
                return hermite(line[(i + 1) % length_], line[i], line[(i + length_ - 1) % length_], line[(i + length_ - 2) % length_], frac);
            };
            float taps[2];
            for (int k = 0; k < 2; ++k) {
                const float swing = static_cast<float>(std::sin(kTwoPi * (lfo_ + 0.25 * map.second[c] + 0.5 * k)));
                taps[k] = read(delay + depth * swing);
                if (jump) {
                    const float before = read(delay0 + depth0 * swing);
                    taps[k] = before + (taps[k] - before) * t;
                }
            }
            feedback_tap_[c] = settle(taps[0]);
            line[pos_] = frame[c] + fb * feedback_tap_[c];
            frame[c] = 0.5f * (taps[0] + taps[1]);
        }
        pos_ = pos_ + 1 == length_ ? 0 : pos_ + 1;
        lfo_ += rate0 + (turns_per_frame - rate0) * static_cast<double>(t);
        if (lfo_ >= 1) lfo_ -= 1;
    }
    params_.snap();
}

// ---- phaser

void Phaser::prepare(float rate, std::uint32_t channels, std::uint32_t) {
    rate_ = rate;
    channels_ = channels;
    state_.assign(channels, Channel{});
    reset();
}

void Phaser::reset() noexcept {
    params_.snap();
    for (Channel& c : state_) c = Channel{};
    lfo_ = 0;
    swept_ = false;
}

void Phaser::process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept {
    if (frames == 0 || channels != channels_) return;
    const ChannelMap map = channel_map(channels);
    const auto count = [](float v) { return static_cast<std::uint32_t>(std::clamp(whole(v * 0.5f) * 2, 2, static_cast<int>(kMaxStages))); };
    const std::uint32_t was = count(params_.cur[kStages]), stages = count(params_.target[kStages]);
    const std::uint32_t few = std::min(was, stages), most = std::max(was, stages);
    // the stages of before and the new ones share their first; the added ones begin at rest and fade in over the block
    for (Channel& ch : state_) for (std::uint32_t s = was; s < stages; ++s) ch.s[s] = 0;
    const float inv = 1.0f / static_cast<float>(frames);
    const double rate0 = static_cast<double>(params_.cur[kRateHz]) / static_cast<double>(rate_);
    const double rate1 = static_cast<double>(params_.target[kRateHz]) / static_cast<double>(rate_);
    const auto coefficient = [&](double lfo, float t, std::uint32_t c) noexcept {
        const float sweep = static_cast<float>(std::sin(kTwoPi * (lfo + 0.25 * map.second[c])));
        const float hz = std::min(params_.at(kCentreHz, t) * std::exp2(0.5f * params_.at(kSpread, t) * params_.at(kDepth, t) * sweep), 0.45f * rate_);
        const float tn = std::tan(kPi * hz / rate_);
        return (tn - 1) / (tn + 1);
    };
    if (!swept_) for (std::uint32_t c = 0; c < channels; ++c) state_[c].a = coefficient(lfo_, 0, c);
    swept_ = true;
    sub_blocks(frames, [&](std::uint32_t start, std::uint32_t n, float t0, float t1) {
        const float fb0 = params_.at(kFeedback, t0), fb1 = params_.at(kFeedback, t1);
        const double step = rate0 + (rate1 - rate0) * static_cast<double>(0.5f * (t0 + t1));
        lfo_ += step * static_cast<double>(n);
        if (lfo_ >= 1) lfo_ -= std::floor(lfo_);
        for (std::uint32_t c = 0; c < channels; ++c) {
            if (static_cast<int>(c) == map.lfe) continue;
            Channel& ch = state_[c];
            const float a0 = ch.a, a1 = coefficient(lfo_, t1, c);
            ch.a = a1;
            for (std::uint32_t i = 0; i < n; ++i) {
                float& sample = io[static_cast<std::size_t>(start + i) * channels + c];
                const float part = static_cast<float>(i + 1) / static_cast<float>(n);
                const float fb = fb0 + (fb1 - fb0) * part, a = a0 + (a1 - a0) * part;
                float u = sample + fb * ch.last;
                const auto run = [&](std::uint32_t from, std::uint32_t to) noexcept {
                    for (std::uint32_t s = from; s < to; ++s) {
                        const float y = a * u + ch.s[s];
                        ch.s[s] = settle(u - a * y);
                        u = y;
                    }
                };
                run(0, few);
                if (few != most) {
                    const float low = u;
                    run(few, most);
                    const float t = static_cast<float>(start + i + 1) * inv;
                    u = low + (u - low) * (stages > was ? t : 1 - t);
                }
                ch.last = settle(u);
                sample = 0.5f * (sample + u);
            }
        }
    });
    params_.snap();
}

}  // namespace jage::audio::dsp
