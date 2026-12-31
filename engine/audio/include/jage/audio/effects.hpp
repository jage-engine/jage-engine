#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/audio/dsp.hpp"

// The effects of a chain (manual 30, "Effect chains"): each allocates in prepare only, processes interleaved audio in place and
// fully wet, and ramps every parameter across a block (coefficients per sub-block of at most 32 frames, gains per frame).
namespace jage::audio::dsp {

// Send feeds a voice's reverbs from its place and passes the signal on; elsewhere it only passes, and no document names it.
enum class EffectType : std::uint8_t { Eq, Compressor, Echo, Distortion, Chorus, Phaser, Reverb, Convolution, Send };

struct EffectParamInfo {
    std::string_view name;  // the member of the effect's entry in a document
    float min, max, def;
    bool whole = false;  // a switch or a count: a change fades to the new value over a block and takes none between
};
[[nodiscard]] std::span<const EffectParamInfo> effect_params(EffectType type) noexcept;
[[nodiscard]] int effect_param_index(EffectType type, std::string_view name) noexcept;  // -1 when the effect has no such parameter
[[nodiscard]] std::string_view effect_type_name(EffectType type);
[[nodiscard]] bool effect_type_from_name(std::string_view name, EffectType& out);

// A parameter set's current values and targets; set() clamps into range and ignores non-finite values.
struct ParamRamp {
    static constexpr std::uint32_t kMax = 33;
    std::array<float, kMax> cur{}, target{};
    std::uint32_t count = 0;
    EffectType type = EffectType::Eq;
    void init(EffectType t) noexcept;
    void set(std::uint32_t param, float value) noexcept;
    void snap() noexcept { cur = target; }
    [[nodiscard]] float at(std::uint32_t param, float t) const noexcept { return cur[param] + (target[param] - cur[param]) * t; }
};

// Up to 8 RBJ biquad bands per channel: peak, low shelf, high shelf, low-pass, high-pass, notch.
class ParametricEq {
public:
    static constexpr std::uint32_t kBands = 8;
    enum Band : std::uint32_t { kType, kHz, kGainDb, kQ, kPerBand };
    static constexpr std::uint32_t kBandCount = kBands * kPerBand;  // the `bands` parameter
    [[nodiscard]] static constexpr std::uint32_t param(std::uint32_t band, Band what) noexcept { return band * kPerBand + what; }
    ParametricEq() noexcept { params_.init(EffectType::Eq); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;

private:
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0;
    std::vector<Biquad> state_, old_;  // [channel][band]; old_: the bands before a switch, over the block of its fade
};

// Feed-forward log-domain compressor with a soft knee and the smooth decoupled peak detector; one detector over every channel
// but the LFE, one gain on all.
class Compressor {
public:
    enum Param : std::uint32_t { kThresholdDb, kRatio, kKneeDb, kAttackMs, kReleaseMs, kMakeupDb, kRms, kCount };
    Compressor() noexcept { params_.init(EffectType::Compressor); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;
    [[nodiscard]] float gain_reduction_db() const noexcept { return reduction_db_; }

private:
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0;
    float y1_ = 0, yl_ = 0, mean_square_ = 0, reduction_db_ = 0;
};

// A delay line per channel with feedback through a one-pole low-pass; ping-pong crosses the two channels of each pair; a change of
// time crossfades the old and the new tap over one block.
class Echo {
public:
    enum Param : std::uint32_t { kTimeMs, kFeedback, kDampingHz, kPingPong, kCount };
    static constexpr float kMaxMs = 2000;
    Echo() noexcept { params_.init(EffectType::Echo); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;
    // Frames between an input and its last tap, during a change of time the longer one.
    [[nodiscard]] std::uint32_t hold_frames() const noexcept { return length_ > 1 ? std::max(delay_, delay_frames(params_.target[kTimeMs])) : 0; }

private:
    [[nodiscard]] std::uint32_t delay_frames(float ms) const noexcept;
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0, length_ = 0, pos_ = 0, delay_ = 1;
    std::vector<float> lines_;  // [channel][length_]
    std::array<OnePole, 8> damp_{};
};

// Drive into a soft (tanh) or hard clip at twice the rate through a half-band filter pair, a tone low-pass and a level that keeps a
// small signal's level at 0 dB drive and gives back half the drive in dB.
class Distortion {
public:
    enum Param : std::uint32_t { kDriveDb, kMode, kToneHz, kLevelDb, kCount };
    static constexpr std::uint32_t kHalfK = 11;
    static constexpr std::uint32_t kTaps = 4 * kHalfK + 3;
    Distortion() noexcept { params_.init(EffectType::Distortion); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;
    // The half-band pair's delay of the wet signal.
    [[nodiscard]] static constexpr std::uint32_t latency_frames() noexcept { return 2 * kHalfK + 1; }

private:
    static constexpr std::uint32_t kHist = 2 * kHalfK + 2;
    struct History {
        std::array<float, 2 * kHist> d{};
        std::uint32_t p = 0;
        void push(float v) noexcept {
            p = p == 0 ? kHist - 1 : p - 1;
            d[p] = v;
            d[p + kHist] = v;
        }
        [[nodiscard]] const float* ago() const noexcept { return d.data() + p; }
    };
    struct Channel {
        History x, even, odd;
        Biquad tone;
    };
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0;
    std::array<float, kHist> even_taps_{};  // the half-band's taps at even indices
    std::vector<Channel> state_;
};

// Two modulated taps per channel read with hermite (Dattorro), the oscillator a quarter turn apart in each pair; the LFE passes.
class Chorus {
public:
    enum Param : std::uint32_t { kRateHz, kDepthMs, kDelayMs, kFeedback, kCount };
    Chorus() noexcept { params_.init(EffectType::Chorus); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;

private:
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0, length_ = 0, pos_ = 0;
    double lfo_ = 0;  // turns
    std::vector<float> lines_;
    std::array<float, 8> feedback_tap_{};
};

// First-order all-pass stages swept by one oscillator (Dattorro); the output is the mean of the input and the chain, so the notches
// sit where the chain's phase is an odd multiple of pi. The oscillator is a quarter turn apart in each pair; the LFE passes.
class Phaser {
public:
    enum Param : std::uint32_t { kRateHz, kDepth, kFeedback, kStages, kCentreHz, kSpread, kCount };
    static constexpr std::uint32_t kMaxStages = 12;
    Phaser() noexcept { params_.init(EffectType::Phaser); }
    void prepare(float rate, std::uint32_t channels, std::uint32_t max_block);
    void reset() noexcept;
    void set(std::uint32_t param, float value) noexcept { params_.set(param, value); }
    void process(float* io, std::uint32_t frames, std::uint32_t channels) noexcept;

private:
    struct Channel {
        std::array<float, kMaxStages> s{};
        float last = 0, a = 0;  // the feedback and the coefficient where the last block ended
    };
    ParamRamp params_;
    float rate_ = 48000;
    std::uint32_t channels_ = 0;
    double lfo_ = 0;  // turns
    bool swept_ = false;  // the channels' coefficients are set
    std::vector<Channel> state_;
};

}  // namespace jage::audio::dsp
