#pragma once
// A running effect chain: built on the director's thread, run on the mixer's, handed back to the director to be freed.
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/audio/convolution.hpp"
#include "jage/audio/dsp.hpp"
#include "jage/audio/effect_chain.hpp"
#include "jage/audio/effects.hpp"

namespace jage::audio {

class EffectChain {
public:
    EffectChain() = default;
    EffectChain(const EffectChain&) = delete;
    EffectChain& operator=(const EffectChain&) = delete;
    // Allocates everything. `slot`: a reverb slot's chain, stereo and fully wet; else a bus insert `channels` wide.
    // `irs[i]` is effect i's response for a convolution (null: its FDN fallback runs); `convolution` false runs every fallback.
    [[nodiscard]] bool build(const EffectChainDesc& desc, float rate, std::uint32_t channels, bool slot, const std::vector<std::shared_ptr<const ImpulseResponse>>& irs,
                             bool convolution, std::string& error);
    // A parameter's target reached at mixer frame `at` (0: by the end of the next block), ramped per block from where it stands.
    void set(std::uint32_t effect, std::uint32_t param, float value, std::uint64_t at) noexcept;
    // A block in place: interleaved at the build's width (2 for a slot); `frame` the mixer frame of the block's start.
    // `send`: a voice's reverb input, stereo, which the Send stages add their signal to.
    void process(float* io, std::uint32_t frames, std::uint64_t frame, float* send = nullptr) noexcept;
    [[nodiscard]] bool sends() const noexcept { return sends_; }  // a Send stage is in it
    // A slot's block: stereo input to its stereo output, fully wet.
    void process_slot(const float* in, float* out, std::uint32_t frames, std::uint64_t frame) noexcept;
    void reset() noexcept;
    // Sound of its input still on its way through a delay, a reverb or a response.
    [[nodiscard]] bool ringing() const noexcept;
    // A carrier: one convolver with a response that finished loading, for a running chain to take.
    void carry(const ImpulseResponse& ir, float rate);
    // Effect `effect`, a convolution on its fallback, takes the carrier's convolver; the fallback's tail rings out beside it.
    void take_response(std::uint32_t effect, EffectChain& carrier) noexcept;
    EffectChain* next = nullptr;  // the mixer's list of chains the full feedback ring had no place for
    [[nodiscard]] std::uint32_t size() const noexcept { return static_cast<std::uint32_t>(stages_.size()); }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    [[nodiscard]] EffectLevel level(std::uint32_t effect) const;  // the meters after effect `effect`, read on any thread
    [[nodiscard]] const EffectChainDesc& desc() const noexcept { return desc_; }
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
    // The slowest convolution head block of this chain since the last call, and the blocks run (measurement M4).
    void convolution_times(std::uint64_t& blocks, std::uint64_t& total_ns, std::uint64_t& slowest_ns) const noexcept;

private:
    struct Ramp { float value = 0, target = 0; std::uint64_t at = 0; };
    struct Stage {
        dsp::EffectType type = dsp::EffectType::Eq;
        std::unique_ptr<dsp::ParametricEq> eq;
        std::unique_ptr<dsp::Compressor> compressor;
        std::unique_ptr<dsp::Echo> echo;
        std::unique_ptr<dsp::Distortion> distortion;
        std::unique_ptr<dsp::Chorus> chorus;
        std::unique_ptr<dsp::Phaser> phaser;
        std::unique_ptr<dsp::Reverb> reverb;       // the reverb, and a convolution's fallback
        std::unique_ptr<dsp::Convolver> convolver;  // null: the fallback runs
        float ir_gain = 1;
        dsp::TailHold hold{};                       // its input's sound still on its way
        std::uint32_t rung = 0;                     // frames since its last input, up to the longest a filter's ring is heard out
        dsp::TailHold fallback{};                   // the fallback's, once the convolver took over
        bool taken = false;                         // the convolver came this block: the input fades over to it
        std::vector<float> dry_line;                // a distortion's dry signal delayed by its oversampling's latency
        std::uint32_t dry_pos = 0;
        std::array<Ramp, kMaxEffectParams> params{};
        std::uint32_t count = 0;
        Ramp mix{1, 1, 0};
        float bypass_gain = 1;                      // 0 while bypassed, ramped over a block
        bool bypass = false;
        std::atomic<float> peak{0}, rms{0}, reduction{0};
        std::atomic<bool> shown_bypass{false};
        dsp::Meter meter{};
    };
    void advance(Stage& s, std::uint64_t frame, std::uint32_t frames) noexcept;
    void run_stereo(Stage& s, const float* in, float* out, std::uint32_t frames) noexcept;  // a reverb or convolution, wet only
    void run_wet(Stage& s, float* io, std::uint32_t frames, std::uint32_t ch) noexcept;     // any other effect
    void run_off(Stage& s, std::uint32_t frames, std::uint32_t ch) noexcept;                // bypassed or dry: its tail runs out unheard
    [[nodiscard]] std::uint32_t span_of(const Stage& s) const noexcept;                     // frames its input's sound stays inside
    static void delay_dry(Stage& s, float* dry, std::uint32_t frames, std::uint32_t ch) noexcept;
    static void add_send(const float* io, float* send, std::uint32_t frames, std::uint32_t ch, float from, float to) noexcept;
    EffectChainDesc desc_;
    std::vector<std::unique_ptr<Stage>> stages_;
    std::vector<float> dry_, send_, wet_, ring_;  // ring_: a fallback's input and output beside its convolver
    float rate_ = 48000;
    std::uint32_t channels_ = 2;
    bool slot_ = false, sends_ = false;
    std::size_t bytes_ = 0;
};

}  // namespace jage::audio
