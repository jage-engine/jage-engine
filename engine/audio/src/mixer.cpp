// The mixer on the device's real-time thread: no allocation, no lock, no system call after construction.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <utility>

#include "chain.hpp"
#include "internal.hpp"
#include "jage/core/profiler.hpp"

namespace jage::audio {
static_assert(kMaxBlock == kMaxObjectFrames);

struct Mixer::Voice {
    std::uint32_t generation = 0;
    bool active = false, loop = false, pausable = true, fresh = true, stopping = false, started = false;
    const Clip* clip = nullptr;
    Stream* stream = nullptr;
    std::uint64_t start_at = 0;
    std::uint32_t channels = 1;
    std::uint8_t bus = 0;
    std::uint64_t start_frame = 0;     // clip frame at stream frame 0
    // the decoded window: stream frames [base, base + count)
    std::array<float, (kWindow + 4) * 2> window{};
    std::int64_t base = -1;
    std::uint32_t count = 1;
    std::uint64_t source_frame = 0;    // next clip frame a memory clip reads
    ImaState ima[2]{};
    bool ima_valid = false;
    std::uint64_t stream_end = UINT64_MAX;
    std::uint64_t owed = 0;            // stream frames a skip ahead still drops as they arrive
    std::uint64_t pos = 0;             // the read position's stream frame
    std::uint32_t pos_frac = 0;        // and its fraction in 1/2^32
    std::uint64_t step = std::uint64_t{1} << 32, step_target = std::uint64_t{1} << 32;
    float gain[2][kMaxOutputChannels]{}, target[2][kMaxOutputChannels]{};
    std::array<float, kMaxReverbSlots> send{}, send_target{};
    dsp::Biquad lp[2]{};
    float lp_hz = 0, lp_target = 0;
    bool binaural = false;
    float delay[2]{}, delay_target[2]{};
    dsp::OnePole shadow[2]{};
    std::array<float, kItdLine> line{};
    std::uint32_t line_pos = 0;
    bool dry = false;
    float last[2]{}, edge[2]{};
    std::uint32_t ramp = 0;

    void blend_gap(float* s, std::uint32_t ch, bool starved, std::atomic<std::uint64_t>& total) noexcept {
        if (starved != dry) {
            dry = starved;
            edge[0] = last[0];
            edge[1] = last[1];
            ramp = kStopFade;
            if (starved && !stopping) {
                stream->dry_spells.fetch_add(1, std::memory_order_relaxed);
                total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (ramp != 0) {
            const float hold = static_cast<float>(--ramp) / kStopFade;
            for (std::uint32_t c = 0; c < ch; ++c) s[c] += (edge[c] - s[c]) * hold;
        }
        last[0] = s[0];
        if (ch == 2) last[1] = s[1];
    }

    std::uint32_t fade = kStopFade, fade_length = kStopFade, rise_length = kStopFade;
    std::uint32_t rise = 0;            // frames of a start's rise left
    float pause_gain = 1;              // 1 sounding, 0 paused: a pause and its release ramp it over kStopFade frames
    // music: its starts and fades count the frames outside a pause; the fade that runs or ran, and one that waits for its frame
    bool music = false;
    struct Fade {
        std::uint64_t at = 0;
        std::uint32_t frames = 0;
        float from = 1, to = 1;
        [[nodiscard]] bool over(std::uint64_t f) const noexcept { return f >= at + frames; }
        [[nodiscard]] float level(std::uint64_t f) const noexcept {
            if (f < at) return from;
            if (over(f)) return to;
            const float s = std::sin(static_cast<float>(f - at) / static_cast<float>(frames) * 1.57079632679f);
            return std::sqrt(from * from + (to * to - from * from) * s * s);
        }
    } fade_now{}, fade_next{};
    bool fade_waits = false;
    [[nodiscard]] float level(std::uint64_t f) const noexcept { return fade_waits && f >= fade_next.at ? fade_next.level(f) : fade_now.level(f); }
    // at full level from f to f + n
    [[nodiscard]] bool full(std::uint64_t f, std::uint32_t n) const noexcept { return fade_now.to == 1 && fade_now.over(f) && (!fade_waits || fade_next.at >= f + n); }
    void turn(std::uint64_t f) noexcept {
        if (fade_waits && f >= fade_next.at) { fade_now = fade_next; fade_waits = false; }
    }
    void take(const FadeCommand& c, std::uint64_t at, std::uint64_t now) noexcept {
        turn(now);
        if (c.drop) {
            const bool waited = std::exchange(fade_waits, false);
            if (waited || (fade_now.to == c.to && fade_now.from <= c.to)) return;
        }
        const std::uint64_t first = std::max(at, now);
        fade_next = {first, std::max<std::uint32_t>(c.frames, 1), c.from >= 0 ? c.from : fade_now.level(first), c.to};
        fade_waits = true;
    }
    // the group's curves over parameters and their factors at the end of the last block
    VoiceCurve volume_curve = VoiceCurve::none(), pitch_curve = VoiceCurve::none();
    float volume_factor = 1, pitch_factor = 1;
    bool curves_fresh = true;
    // its own effect chain (manual 30, "Effects on one source"), before the occlusion low-pass, the gains and the sends
    EffectChain* chain = nullptr;
    EffectChain* fading = nullptr;        // the chain a swap replaces, crossfaded out over this block
    std::uint32_t chain_generation = 0;   // the voice `chain` was made for
    bool swap = false;
    bool tail = false;                    // its clip ended, the chain rings out
    dsp::Biquad lp_send[2]{};             // the occlusion low-pass of what the reverbs hear
    // a bed's channel: its place among `parts` neighbouring voices, its share of the reverbs' two inputs, the frames its ring may give
    std::uint8_t part = 0, parts = 1;
    float side[2]{1, 1};
    bool bed_waiting = false;
    std::uint64_t horizon = UINT64_MAX;
    // the object it sounds from beside or instead of its bus (id + 1, 0: none), where that is and its level, ramped as the gains
    std::uint8_t object = 0;
    Vec3 object_at{}, object_to{};
    float object_level = 0, object_level_to = 0;
};

struct Mixer::Bus {
    std::int8_t parent = -1;
    float gain = 1, target = 1;
    std::uint64_t at = 0;  // the mixer frame the target is reached at; 0: by the end of the next block
    float lowpass_hz = 0, highpass_hz = 0;            // where the cutoffs stand, 0: off
    float lowpass_target = 0, highpass_target = 0;    // reached at `at` with the gain
    bool lp_on = false, hp_on = false;
    dsp::Biquad lp[kMaxOutputChannels]{}, hp[kMaxOutputChannels]{};
    dsp::Meter meter{};
    std::array<float, kMaxBlock * kMaxOutputChannels> buffer{};
    EffectChain* chain = nullptr;   // its inserts before the fader
    EffectChain* fading = nullptr;  // the chain a swap replaces, crossfaded out over this block
    bool swap = false;              // a swap waits for its block: from `fading`, or from the dry bus when there was no chain
    std::array<float, kMaxBlock * kMaxOutputChannels> scratch{};
    // its gain at the block's end: towards the target by its frame, so a snapshot's or a duck's per-frame values ramp over the frame
    [[nodiscard]] float gain_end(std::uint64_t frame, std::uint32_t frames) const noexcept {
        return at > frame + frames ? gain + static_cast<float>(static_cast<double>(target - gain) * static_cast<double>(frames) / static_cast<double>(at - frame)) : target;
    }
};

// A reverb slot: its input summed from the voices' sends, its stereo output added through a ramped matrix into its return bus.
struct Mixer::Slot {
    explicit Slot(float rate) : reverb(rate) {}
    dsp::Reverb reverb;
    std::array<float, kMaxBlock * 2> input{}, output{};
    float ret[2][kMaxOutputChannels]{}, ret_target[2][kMaxOutputChannels]{};
    std::uint8_t bus = 0;
    bool fed = false;      // a send reached it this block
    dsp::TailHold hold{};  // the FDN's sound still on its way to the output
    dsp::Meter meter{};
    EffectChain* chain = nullptr;   // a zone's chain in place of the FDN
    EffectChain* fading = nullptr;
    bool swap = false;              // as a bus's, from the FDN when there was no chain
    std::array<float, kMaxBlock * 2> scratch{};
};

float VoiceCurve::evaluate(float v) const noexcept {
    if (count == 0) return 1;
    if (!(v > x[0])) return y[0];
    const std::uint32_t last = count - 1u;
    if (v >= x[last]) return y[last];
    for (std::uint32_t i = 0; i < last; ++i) {
        if (v >= x[i + 1]) continue;
        const float w = x[i + 1] - x[i];
        return w > 0 ? y[i] + (y[i + 1] - y[i]) * ((v - x[i]) / w) : y[i + 1];
    }
    return y[last];
}

namespace {
// source frames per output frame in 32.32 within [1/64, 64]; NaN plays at the clip's rate
std::uint64_t fixed_step(double s) noexcept {
    if (std::isnan(s)) s = 1.0;
    return static_cast<std::uint64_t>(std::clamp(s, 1.0 / 64, 64.0) * 4294967296.0);
}
std::uint64_t scaled_step(std::uint64_t step, float factor) noexcept {
    if (factor == 1.0f) return step;
    return fixed_step(static_cast<double>(step) / 4294967296.0 * static_cast<double>(factor));
}
constexpr std::size_t kTraceBlocks = 2048;
constexpr float kLowpassOff = 22000, kHighpassOff = 10;
// a cutoff's value at the block's end, ramped in log frequency towards the target reached at `at`; 0 is off
float cutoff_ramp(float now, float target, float off, std::uint64_t at, std::uint64_t frame, std::uint32_t frames) noexcept {
    if (at <= frame + frames) return target;
    const float a = now > 0 ? now : off, b = target > 0 ? target : off;
    const double t = static_cast<double>(frames) / static_cast<double>(at - frame);
    return static_cast<float>(std::exp(std::log(static_cast<double>(a)) + (std::log(static_cast<double>(b)) - std::log(static_cast<double>(a))) * t));
}
// the return of a stereo reverb to the outputs before any matrix: the front pair, a mono output takes the mean
void front_return(float (&ret)[2][kMaxOutputChannels], std::uint32_t channels) noexcept {
    std::memset(ret, 0, sizeof(ret));
    if (channels >= 2) { ret[0][0] = 1; ret[1][1] = 1; } else { ret[0][0] = ret[1][0] = 0.5f; }
}
}  // namespace

Mixer::Mixer(std::uint32_t r, std::uint32_t c, std::uint32_t s) : rate(r), channels(std::clamp<std::uint32_t>(c, 1, kMaxOutputChannels)), reverb_slots(std::clamp<std::uint32_t>(s, 1, kMaxReverbSlots)) {
    voices_.resize(kMaxSlots);
    buses_.resize(kMaxBuses);
    slots_.reserve(reverb_slots);
    for (std::uint32_t i = 0; i < reverb_slots; ++i) {
        slots_.emplace_back(static_cast<float>(rate));
        front_return(slots_.back().ret, channels);
        front_return(slots_.back().ret_target, channels);
    }
    capture_ring.assign(static_cast<std::size_t>(rate) * channels * 8, 0.0f);
    trace_ring.resize(kTraceBlocks);
    order_[0] = 0;
    limiter_.release = std::exp(-1.0f / (0.04f * static_cast<float>(rate)));
    capture_limiter_.release = limiter_.release;
}

void Mixer::set_objects(ObjectRenderer* renderer) {
    objects_ = renderer;
    objects_external_ = renderer != nullptr && renderer->info().external;
    object_samples_.assign(renderer != nullptr ? std::size_t{kMaxObjects} * kMaxBlock : 0, 0.0f);
    object_capture_.assign(objects_external_ ? std::size_t{kMaxBlock} * channels : 0, 0.0f);
}

Mixer::~Mixer() {
    for (Bus& b : buses_) { delete b.chain; delete b.fading; }
    for (Slot& sl : slots_) { delete sl.chain; delete sl.fading; }
    for (Voice& v : voices_) { delete v.chain; delete v.fading; }
    while (retire_list_ != nullptr) { EffectChain* const next = retire_list_->next; delete retire_list_; retire_list_ = next; }
    EffectChain* c = nullptr;
    while (retired.pop(c)) delete c;
    // chains no block took any more
    Command left;
    while (commands.pop(left)) if (left.type == CommandType::Chain) delete left.chain.chain;
}

void Mixer::retire(EffectChain* chain) noexcept {
    if (chain == nullptr) return;
    // the ring full: kept here and handed back in a later block
    if (retired.push(chain)) return;
    chain->next = retire_list_;
    retire_list_ = chain;
}

void Mixer::drop_chain(Voice& v) noexcept {
    retire(v.chain);
    retire(v.fading);
    v.chain = v.fading = nullptr;
    v.swap = false;
}

void Mixer::take_chain(Voice& v, std::uint32_t generation, EffectChain* chain) noexcept {
    const bool coming = v.generation != generation;  // before its Start: the chain runs from the voice's first frame
    if (coming == v.active) { retire(chain); return; }  // the voice ended first
    if (v.chain == nullptr && !v.swap) for (std::size_t c = 0; c < 2; ++c) v.lp_send[c] = v.lp[c];
    if (coming || !v.started) {
        drop_chain(v);
    } else {
        // a second swap before the block: the chain between never ran
        if (v.swap) retire(v.chain);
        else v.fading = v.chain;
        v.swap = true;
        chain_swaps.fetch_add(1, std::memory_order_relaxed);
    }
    v.chain = chain;
    v.chain_generation = generation;
}

const float* Mixer::run_chain(Voice& v, std::uint32_t frames, bool heard, std::uint64_t frame) noexcept {
    const std::size_t ch = v.channels, n = static_cast<std::size_t>(frames) * ch;
    const auto run = [&](EffectChain* chain, float* io, float* send) {
        const bool taps = heard && chain != nullptr && chain->sends();
        if (taps) std::memset(send, 0, static_cast<std::size_t>(frames) * 2 * sizeof(float));
        if (chain != nullptr) chain->process(io, frames, frame, taps ? send : nullptr);
        if (taps || !heard) return;
        for (std::size_t f = 0; f < frames; ++f) { send[f * 2] = io[f * ch]; send[f * 2 + 1] = io[f * ch + ch - 1]; }
    };
    float* const io = fx_dry_.data();
    float* const send = fx_send_.data();
    if (!v.swap) { run(v.chain, io, send); return send; }
    std::memcpy(fx_old_.data(), io, n * sizeof(float));
    run(v.fading, fx_old_.data(), fx_send_old_.data());
    run(v.chain, io, send);
    const float inv = 1.0f / static_cast<float>(frames);
    for (std::size_t f = 0; f < frames; ++f) {
        const float t = (static_cast<float>(f) + 1) * inv;
        for (std::size_t i = f * ch; i < (f + 1) * ch; ++i) io[i] = fx_old_[i] + (io[i] - fx_old_[i]) * t;
        if (heard) for (std::size_t i = f * 2; i < f * 2 + 2; ++i) send[i] = fx_send_old_[i] + (send[i] - fx_send_old_[i]) * t;
    }
    retire(v.fading);
    v.fading = nullptr;
    v.swap = false;
    return send;
}

void Mixer::advance_params(std::uint32_t frames) noexcept {
    // linear towards each target, so a target reaches the mixer at its frame; a target already due is reached by this block's end
    const std::uint64_t end = frame_ + frames;
    for (std::uint32_t i = 0; i < kMaxParameters; ++i) {
        Param& p = params_[i];
        if (p.value != p.target) {
            if (p.at <= end) p.value = p.target;
            else p.value += static_cast<float>(static_cast<double>(p.target - p.value) * static_cast<double>(frames) / static_cast<double>(p.at - frame_));
        }
        param_fb[i].store(p.value, std::memory_order_relaxed);
    }
}

void Mixer::apply(const Command& c) noexcept {
    switch (c.type) {
        case CommandType::Start: {
            Voice& v = voices_[c.slot];
            v.generation = c.generation;
            v.active = true;
            v.started = false;
            v.stopping = false;
            v.fade = v.fade_length = kStopFade;
            v.rise_length = kStopFade;
            v.rise = c.start.fade_in ? kStopFade : 0;
            v.pause_gain = 1;
            v.fresh = true;
            v.clip = c.start.clip;
            v.stream = c.start.stream;
            v.dry = false;
            v.last[0] = v.last[1] = 0;
            v.ramp = 0;
            v.loop = c.start.loop;
            v.pausable = c.start.pausable;
            v.music = c.start.music;
            v.fade_now = v.fade_next = {};
            v.fade_waits = false;
            v.bus = c.start.bus < bus_count_ ? c.start.bus : 0;
            v.channels = v.clip != nullptr ? v.clip->info.channels : 1;
            v.start_frame = c.start.start_frame;
            v.source_frame = c.start.start_frame;
            v.ima_valid = false;
            v.base = -1;
            v.count = 1;
            v.window[0] = v.window[1] = 0;
            v.stream_end = UINT64_MAX;
            v.owed = 0;
            v.pos = 0;
            v.pos_frac = 0;
            v.start_at = std::max(c.at, v.music ? ran_ : frame_);
            v.line.fill(0);
            v.lp[0].reset();
            v.lp[1].reset();
            v.shadow[0].y = v.shadow[1].y = 0;
            v.volume_curve = c.start.volume;
            v.pitch_curve = c.start.pitch;
            v.volume_factor = v.pitch_factor = 1;
            v.curves_fresh = true;
            v.tail = false;
            v.parts = std::max<std::uint8_t>(c.start.parts, 1);
            v.part = c.start.part;
            v.horizon = UINT64_MAX;
            v.side[0] = v.side[1] = 1;
            if (v.parts > 1 && v.part < kMaxBedParts) {
                const Fold stereo = fold(layout_mask(v.parts), layout_mask(2));
                v.side[0] = stereo.g[v.part][0];
                v.side[1] = stereo.g[v.part][1];
            }
            v.object = 0;
            v.object_level = v.object_level_to = 0;
            if (v.chain != nullptr && v.chain_generation != c.generation) drop_chain(v);  // of a start the full ring refused
            if (v.chain != nullptr) for (std::size_t k = 0; k < 2; ++k) v.lp_send[k] = v.lp[k];
            fb[c.slot].issued_ns.store(c.start.issued_ns, std::memory_order_relaxed);
            return;
        }
        case CommandType::WindowStop:
        case CommandType::Stop: {
            Voice& v = voices_[c.slot];
            if (v.active && v.generation == c.generation) {
                if (!v.started) {
                    v.active = false;
                    drop_chain(v);
                    fb[c.slot].ended.store(v.generation, std::memory_order_release);
                } else {
                    if (c.type == CommandType::WindowStop) v.fade = v.fade_length = std::max(kStopFade, rate * 30 / 1000);
                    v.stopping = true;
                }
            }
            return;
        }
        case CommandType::Fade: {
            Voice& v = voices_[c.slot];
            if (v.active && v.generation == c.generation) v.take(c.fade, c.at, ran_);
            return;
        }
        case CommandType::Seek: {
            Voice& v = voices_[c.slot];
            if (v.active && v.generation == c.generation && v.stream == nullptr) {
                v.start_frame = c.seek.frame;
                v.source_frame = c.seek.frame;
                v.ima_valid = false;
                v.base = -1;
                v.count = 1;
                v.window[0] = v.window[1] = 0;
                v.pos = 0;
                v.pos_frac = 0;
                v.stream_end = UINT64_MAX;
            }
            return;
        }
        case CommandType::Params: {
            Voice& v = voices_[c.slot];
            if (v.generation != c.generation) return;
            // a non-finite value (a NaN position upstream) is silence, no delay and no filter: nothing NaN reaches a bus or a cast
            auto finite = [](float x) { return std::isfinite(x) ? x : 0.0f; };
            for (std::size_t si = 0; si < 2; ++si)
                for (std::size_t oi = 0; oi < kMaxOutputChannels; ++oi) v.target[si][oi] = finite(c.params.gains[si][oi]);
            v.step_target = fixed_step(c.params.step);
            v.lp_target = finite(c.params.lowpass_hz);
            v.send_target.fill(0);
            for (std::uint32_t k = 0; k < kVoiceSends; ++k)
                if (c.params.send_slot[k] < reverb_slots) v.send_target[c.params.send_slot[k]] = std::max(v.send_target[c.params.send_slot[k]], std::max(0.0f, finite(c.params.send[k])));
            if (const std::uint8_t object = objects_ != nullptr && c.params.object <= kMaxObjects ? c.params.object : std::uint8_t{0}; object != 0) {
                // the gains come as 0: what its bus still hears fades out in the pan or the ears it had
                v.object_to = {finite(c.params.delay[0]), finite(c.params.delay[1]), finite(c.params.shadow_hz[0])};
                v.object_level_to = std::max(0.0f, finite(c.params.shadow_hz[1]));
                if (v.object != object) { v.object_at = v.object_to; v.object_level = 0; }
                if (v.fresh) { v.object_level = v.object_level_to; v.binaural = false; }
                v.object = object;
            } else {
                v.object_level_to = 0;
                v.binaural = c.params.binaural;
                v.delay_target[0] = finite(c.params.delay[0]) * static_cast<float>(rate);
                v.delay_target[1] = finite(c.params.delay[1]) * static_cast<float>(rate);
                v.shadow[0].set(c.params.shadow_hz[0], static_cast<float>(rate));
                v.shadow[1].set(c.params.shadow_hz[1], static_cast<float>(rate));
            }
            if (v.fresh) {
                if (c.params.return_ms != 0) {
                    const auto frames = static_cast<std::uint32_t>(std::uint64_t{rate} * c.params.return_ms / 1000);
                    v.rise = v.rise_length = std::max(kStopFade, frames);
                }
                std::memcpy(v.gain, v.target, sizeof(v.gain));
                v.step = v.step_target;
                v.send = v.send_target;
                v.delay[0] = v.delay_target[0];
                v.delay[1] = v.delay_target[1];
                v.fresh = false;
            }
            return;
        }
        case CommandType::Bus: {
            if (c.bus.bus >= kMaxBuses) return;
            Bus& b = buses_[c.bus.bus];
            b.target = c.bus.gain;
            b.at = c.at;
            // the cutoffs ramp with the gain; std::isfinite keeps a NaN cutoff off
            b.lowpass_target = std::isfinite(c.bus.lowpass_hz) ? std::max(0.0f, c.bus.lowpass_hz) : 0.0f;
            b.highpass_target = std::isfinite(c.bus.highpass_hz) ? std::max(0.0f, c.bus.highpass_hz) : 0.0f;
            if (c.bus.snap) {
                // a bus's first state since its definition: no ramp, its filters on from the first frame
                b.gain = b.target;
                b.lowpass_hz = b.lowpass_target;
                b.highpass_hz = b.highpass_target;
                for (auto& f : b.lp) f.reset();
                for (auto& f : b.hp) f.reset();
                b.lp_on = b.lowpass_hz > 0 && b.lowpass_hz < 20000;
                b.hp_on = b.highpass_hz > kHighpassOff;
            }
            return;
        }
        case CommandType::Topology: {
            bus_count_ = std::clamp<std::uint32_t>(c.topology.count, 1, kMaxBuses);
            std::array<std::uint8_t, kMaxBuses> depth{};
            for (std::uint32_t i = 0; i < bus_count_; ++i) {
                buses_[i].parent = i == 0 ? std::int8_t{-1} : c.topology.parent[i];
                std::uint8_t d = 0;
                for (std::int32_t p = buses_[i].parent; p > 0 && d < kMaxBuses; p = c.topology.parent[p]) ++d;
                depth[i] = i == 0 ? 0 : static_cast<std::uint8_t>(d + 1);
                order_[i] = static_cast<std::uint8_t>(i);
            }
            // deepest first, so every child is summed into its parent before the parent is processed; master last
            std::sort(order_.begin(), order_.begin() + static_cast<std::ptrdiff_t>(bus_count_), [&](std::uint8_t a, std::uint8_t b) { return depth[a] != depth[b] ? depth[a] > depth[b] : a < b; });
            return;
        }
        case CommandType::Slot: {
            if (c.slot_cmd.slot >= slots_.size()) return;
            Slot& sl = slots_[c.slot_cmd.slot];
            if (c.slot_cmd.reset) { sl.reverb.reset(); sl.hold = {}; sl.meter = dsp::Meter{}; }
            if (c.slot_cmd.set) sl.reverb.set(c.slot_cmd.params);
            sl.bus = c.slot_cmd.bus;
            for (std::size_t si = 0; si < 2; ++si)
                for (std::size_t oi = 0; oi < kMaxOutputChannels; ++oi) sl.ret_target[si][oi] = std::isfinite(c.slot_cmd.ret[si][oi]) ? c.slot_cmd.ret[si][oi] : 0.0f;
            return;
        }
        case CommandType::Master:
            master_target_ = c.master.gain;
            return;
        case CommandType::Pause:
            paused_ = c.pause.paused;
            return;
        case CommandType::EffectParam: {
            if (c.effect.target == 2) {
                Voice& v = voices_[c.slot];
                if (v.chain != nullptr && v.chain_generation == c.generation) v.chain->set(c.effect.effect, c.effect.param, c.effect.value, c.at);
                return;
            }
            EffectChain* chain = c.effect.target == 0 ? (c.effect.index < buses_.size() ? buses_[c.effect.index].chain : nullptr)
                                                      : (c.effect.index < slots_.size() ? slots_[c.effect.index].chain : nullptr);
            if (chain != nullptr) chain->set(c.effect.effect, c.effect.param, c.effect.value, c.at);
            return;
        }
        case CommandType::Chain: {
            if (c.chain.target == 2) { take_chain(voices_[c.slot], c.generation, c.chain.chain); return; }
            EffectChain** live = nullptr;
            EffectChain** fading = nullptr;
            bool* swap = nullptr;
            bool sounding = false;
            if (c.chain.target == 0 && c.chain.index < buses_.size()) {
                Bus& b = buses_[c.chain.index];
                live = &b.chain; fading = &b.fading; swap = &b.swap;
                sounding = b.meter.peak > dsp::TailHold::kSilence;
            }
            if (c.chain.target == 1 && c.chain.index < slots_.size()) {
                Slot& sl = slots_[c.chain.index];
                live = &sl.chain; fading = &sl.fading; swap = &sl.swap;
                sounding = sl.hold.left > 0 || sl.meter.peak > dsp::TailHold::kSilence;
            }
            if (live == nullptr) { retire(c.chain.chain); return; }
            if (c.chain.effect >= 0) {
                if (*live != nullptr && c.chain.chain != nullptr) (*live)->take_response(static_cast<std::uint32_t>(c.chain.effect), *c.chain.chain);
                retire(c.chain.chain);
                return;
            }
            if (*swap) {
                retire(*live);  // a second swap before the block: the chain between never ran
            } else {
                *fading = *live;
                *swap = *live != nullptr || sounding;
            }
            *live = c.chain.chain;
            chain_swaps.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        case CommandType::Param: {
            if (c.param.index >= kMaxParameters) return;
            Param& p = params_[c.param.index];
            p.target = c.param.value;
            p.at = c.at;
            if (c.param.jump) {
                p.value = p.target;
                param_fb[c.param.index].store(p.value, std::memory_order_relaxed);
            }
            return;
        }
    }
}

void Mixer::render_slots(std::uint32_t bus, std::uint32_t frames) noexcept {
    float* data = buses_[bus].buffer.data();
    const float inv = 1.0f / static_cast<float>(frames);
    for (std::uint32_t k = 0; k < slots_.size(); ++k) {
        Slot& sl = slots_[k];
        if (sl.bus != bus) continue;
        const bool ringing = sl.chain != nullptr ? sl.chain->ringing() : sl.hold.left > 0;
        if (!sl.fed && !ringing && sl.meter.peak < dsp::TailHold::kSilence && !sl.swap) {  // an idle slot: no send, nothing on its way, its tail gone
            slot_fb[k].busy.store(false, std::memory_order_relaxed);
            continue;
        }
        const std::size_t samples = static_cast<std::size_t>(frames) * 2;
        const bool from_fdn = sl.swap && sl.fading == nullptr && sl.chain != nullptr;
        if (sl.chain != nullptr) sl.chain->process_slot(sl.input.data(), sl.output.data(), frames, frame_);
        if (sl.chain == nullptr || from_fdn) {
            float* const out = from_fdn ? sl.scratch.data() : sl.output.data();
            std::memset(out, 0, samples * sizeof(float));
            sl.reverb.process(sl.input.data(), out, frames, 2);
            sl.hold.add(sl.fed, dsp::peak_of(out, samples) > dsp::TailHold::kSilence, frames, sl.reverb.hold_frames());
        }
        if (sl.swap) {
            // a structural swap: what ran before fades out over the block as the new one fades in
            if (sl.fading != nullptr) sl.fading->process_slot(sl.input.data(), sl.scratch.data(), frames, frame_);
            for (std::uint32_t f = 0; f < frames && (sl.fading != nullptr || from_fdn); ++f) {
                const float t = (static_cast<float>(f) + 1) * inv;
                for (std::uint32_t k2 = 0; k2 < 2; ++k2) {
                    const std::size_t i = static_cast<std::size_t>(f) * 2 + k2;
                    sl.output[i] = sl.scratch[i] + (sl.output[i] - sl.scratch[i]) * t;
                }
            }
            if (from_fdn) { sl.reverb.reset(); sl.hold = {}; }  // it starts empty when the chain goes again
            retire(sl.fading);
            sl.fading = nullptr;
            sl.swap = false;
        }
        float ret[2][kMaxOutputChannels], dret[2][kMaxOutputChannels];
        for (std::uint32_t si = 0; si < 2; ++si)
            for (std::uint32_t c = 0; c < channels; ++c) { ret[si][c] = sl.ret[si][c]; dret[si][c] = (sl.ret_target[si][c] - sl.ret[si][c]) * inv; }
        for (std::uint32_t f = 0; f < frames; ++f) {
            const float l = sl.output[f * 2], r = sl.output[f * 2 + 1];
            for (std::uint32_t c = 0; c < channels; ++c) {
                data[f * channels + c] += l * ret[0][c] + r * ret[1][c];
                ret[0][c] += dret[0][c];
                ret[1][c] += dret[1][c];
            }
        }
        std::memcpy(sl.ret, sl.ret_target, sizeof(sl.ret));
        sl.meter.add(sl.output.data(), frames, 2, static_cast<float>(rate));
        slot_fb[k].peak.store(sl.meter.peak, std::memory_order_relaxed);
        slot_fb[k].rms.store(sl.meter.rms, std::memory_order_relaxed);
        slot_fb[k].busy.store(sl.fed || (sl.chain != nullptr ? sl.chain->ringing() : sl.hold.left > 0), std::memory_order_relaxed);
    }
}

void Mixer::place_for_test(std::uint32_t slot, std::uint64_t stream_frame) noexcept {
    Voice& v = voices_[slot];
    v.pos = stream_frame;
    v.pos_frac = 0;
    v.base = static_cast<std::int64_t>(stream_frame) - 1;
    v.count = 0;
    v.owed = 0;
    if (v.stream != nullptr || v.clip == nullptr || v.clip->info.frames == 0) return;
    v.source_frame = (v.start_frame + stream_frame - 1) % v.clip->info.frames;
    v.ima_valid = false;
}

bool Mixer::refill(Voice& v) noexcept {
    // keep one frame before the read position for the interpolator, decode the rest of the window
    const std::int64_t ipos = static_cast<std::int64_t>(v.pos);
    const std::int64_t keep_from = std::max<std::int64_t>(v.base, ipos - 1);
    const std::uint32_t drop = static_cast<std::uint32_t>(keep_from - v.base);
    const std::uint32_t ch = v.channels;
    const std::int64_t window_end = v.base + static_cast<std::int64_t>(v.count);
    if (keep_from >= window_end) {
        // a fast pitch ran past the window: skip the source ahead to the read position
        const std::uint64_t skip = static_cast<std::uint64_t>(keep_from - window_end);
        if (v.stream != nullptr) {
            v.owed += skip;
        } else if (v.clip != nullptr && v.clip->info.frames > 0) {
            v.source_frame += skip;
            if (v.loop) v.source_frame %= v.clip->info.frames;
            v.ima_valid = false;
        }
        v.base = keep_from;
        v.count = 0;
    } else if (drop > 0) {
        std::memmove(v.window.data(), v.window.data() + drop * ch, static_cast<std::size_t>(v.count - drop) * ch * sizeof(float));
        v.base = keep_from;
        v.count -= drop;
    }
    const std::uint32_t want = kWindow - v.count;
    if (want == 0) return false;
    float* dst = v.window.data() + static_cast<std::size_t>(v.count) * ch;
    const std::uint64_t first = static_cast<std::uint64_t>(v.base + v.count);  // the stream frame dst starts at
    if (v.stream != nullptr) {
        Stream& s = *v.stream;
        std::uint64_t r = s.read.load(std::memory_order_relaxed);
        std::uint64_t avail = std::max(r, std::min(s.written.load(std::memory_order_acquire), v.horizon)) - r;
        if (v.owed > 0) {
            const std::uint64_t dropped = std::min(avail, v.owed);
            r += dropped;
            avail -= dropped;
            v.owed -= dropped;
            s.read.store(r, std::memory_order_release);
        }
        const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(avail, want));
        for (std::uint32_t i = 0; i < take; ++i) {
            const float* src = s.ring.data() + ((r + i) % s.capacity) * ch;
            for (std::uint32_t c = 0; c < ch; ++c) dst[i * ch + c] = src[c];
        }
        s.read.store(r + take, std::memory_order_release);
        const std::uint64_t end = s.end.load(std::memory_order_acquire);
        if (take < want && end != UINT64_MAX && r + take >= end) {
            std::memset(dst + static_cast<std::size_t>(take) * ch, 0, static_cast<std::size_t>(want - take) * ch * sizeof(float));
            if (v.stream_end == UINT64_MAX) v.stream_end = first + take;
        } else if (take < want) {
            // the streamer is behind: the window holds only real frames, so a starved voice waits instead of skipping ahead
            v.count += take;
            return take > 0;
        }
    } else if (v.clip != nullptr) {
        const std::uint32_t existed = read_memory(*v.clip, v.source_frame, v.ima, v.ima_valid, dst, want, v.loop);
        if (existed < want && v.stream_end == UINT64_MAX) v.stream_end = first + existed;
    } else {
        std::memset(dst, 0, static_cast<std::size_t>(want) * ch * sizeof(float));
        if (v.stream_end == UINT64_MAX) v.stream_end = first;
    }
    v.count += want;
    return true;
}

void Mixer::render_voice(Voice& v, std::uint32_t slot, std::uint32_t frames, std::int64_t output_ns) noexcept {
    const bool generated = v.stream != nullptr && v.stream->generated;
    const std::uint64_t now = v.music ? ran_ : frame_;
    std::uint32_t offset = 0;
    if (!v.started) {
        if (v.start_at >= now + (paused_ && v.pausable ? std::min(frames, pause_left_) : frames)) return;
        if (v.stream != nullptr && !generated && (v.parts > 1 ? v.bed_waiting : v.stream->priming.load(std::memory_order_acquire))) return;
        if (generated && now < v.start_at + v.stream->capacity && v.stream->written.load(std::memory_order_acquire) < kMaxBlock + 2 &&
            !v.stream->closing.load(std::memory_order_acquire)) return;
        offset = static_cast<std::uint32_t>(v.start_at > now ? v.start_at - now : 0);
        v.started = true;
        if (paused_ && v.pausable) v.pause_gain = static_cast<float>(pause_left_ - offset) / kStopFade;
        fb[slot].start_output_ns.store(output_ns == 0 ? 0 : output_ns + static_cast<std::int64_t>(static_cast<double>(offset) * 1e9 / rate), std::memory_order_relaxed);
        fb[slot].started.store(v.generation, std::memory_order_release);
    }
    // a pause and its release ramp a voice over kStopFade frames; its position stands where the ramp ended
    const bool pausing = v.pausable && (paused_ ? v.pause_gain > 0 : v.pause_gain < 1);
    const std::uint32_t n = pausing && paused_ ? std::min(frames - offset, static_cast<std::uint32_t>(v.pause_gain * kStopFade)) : frames - offset;
    if (n == 0) return;
    Bus& bus = buses_[v.bus];
    float* out = bus.buffer.data() + static_cast<std::size_t>(offset) * channels;
    const std::uint32_t ch = v.channels;
    const float inv = 1.0f / static_cast<float>(n);
    // the curves' factors at the block's end from the parameters there, ramped from the last block's; a fresh voice starts on them
    const float volume_end = v.volume_curve.bound() ? std::max(0.0f, v.volume_curve.evaluate(params_[static_cast<std::size_t>(v.volume_curve.param)].value)) : 1.0f;
    const float pitch_end = v.pitch_curve.bound() ? std::max(0.0f, v.pitch_curve.evaluate(params_[static_cast<std::size_t>(v.pitch_curve.param)].value)) : 1.0f;
    if (v.curves_fresh) {
        v.volume_factor = volume_end;
        v.pitch_factor = pitch_end;
        v.curves_fresh = false;
    }
    float gain[2][kMaxOutputChannels];
    float dg[2][kMaxOutputChannels];
    for (std::uint32_t s = 0; s < 2; ++s)
        for (std::uint32_t o = 0; o < channels; ++o) {
            gain[s][o] = v.gain[s][o] * v.volume_factor;
            dg[s][o] = (v.target[s][o] * volume_end - gain[s][o]) * inv;
        }
    float* to_object = nullptr;
    float object_gain = 0, dobject = 0;
    if (v.object != 0 && (v.object_level > 0 || v.object_level_to > 0)) {
        const std::size_t id = v.object - std::size_t{1};
        to_object = object_samples(static_cast<std::uint32_t>(id), frames) + offset;
        object_from_[id] = v.object_at;
        object_to_[id] = v.object_to;
        object_gain = v.object_level * v.volume_factor * chain_from_[v.bus];
        dobject = (v.object_level_to * volume_end * chain_to_[v.bus] - object_gain) * inv;
    }
    // the sends that sound in this block: each slot whose gain or target is above 0
    std::uint32_t sends = 0;
    std::array<float*, kMaxReverbSlots> send_to{};
    std::array<float, kMaxReverbSlots> send_gain{}, dsend{};
    for (std::uint32_t k = 0; k < reverb_slots; ++k) {
        if (v.send[k] == 0 && v.send_target[k] == 0) continue;
        Slot& sl = slots_[k];
        sl.fed = true;
        send_to[sends] = sl.input.data() + static_cast<std::size_t>(offset) * 2;
        send_gain[sends] = v.send[k] * v.volume_factor;
        dsend[sends] = (v.send_target[k] * volume_end - send_gain[sends]) * inv;
        ++sends;
    }
    std::uint64_t step = scaled_step(v.step, v.pitch_factor);
    const std::int64_t dstep = (static_cast<std::int64_t>(scaled_step(v.step_target, pitch_end)) - static_cast<std::int64_t>(step)) / static_cast<std::int64_t>(n);
    const bool chained = v.chain != nullptr || v.swap;
    const std::uint64_t first = now + offset;
    v.turn(first);
    const bool faded = v.music && !v.full(first, n);
    const bool sided = v.parts > 1 && sends > 0;
    const float dd0 = (v.delay_target[0] - v.delay[0]) * inv, dd1 = (v.delay_target[1] - v.delay[1]) * inv;
    if (v.lp_target != v.lp_hz) {
        v.lp_hz = v.lp_target;
        if (v.lp_hz > 0) { v.lp[0].lowpass(v.lp_hz, static_cast<float>(rate)); v.lp[1].lowpass(v.lp_hz, static_cast<float>(rate)); }
        if (v.lp_hz > 0 && chained) { v.lp_send[0].lowpass(v.lp_hz, static_cast<float>(rate)); v.lp_send[1].lowpass(v.lp_hz, static_cast<float>(rate)); }
    }
    const bool filter = v.lp_hz > 0 && v.lp_hz < 20000;
    bool ended = false, starved = false;
    const auto pause_level = [&]() noexcept {
        const float level = v.pause_gain;
        v.pause_gain = std::clamp(level + (paused_ ? -1.0f : 1.0f) / kStopFade, 0.0f, 1.0f);
        return level;
    };
    // the per-frame steps have a body of their own in each of the loops below: one shared by two is called for every frame, not inlined
    struct Bare : std::false_type {};
    struct Plain : std::true_type {};
    struct Chained : std::true_type {};
    // the clip at the read position; false at its end, or when the stream is behind: silence for the rest of the block, the position held
    const auto fetch = [&]<class Kind>(Kind, float* s) noexcept {
        const std::int64_t ipos = static_cast<std::int64_t>(v.pos);
        if (static_cast<std::uint64_t>(ipos) >= v.stream_end) { ended = true; return false; }
        if (!starved && ipos + 2 >= v.base + static_cast<std::int64_t>(v.count)) {
            (void)refill(v);
            if (ipos + 2 >= v.base + static_cast<std::int64_t>(v.count)) starved = true;
        }
        if (starved) {
            if (!generated) return false;
            std::fill_n(s, ch, 0.0f);
            v.blend_gap(s, ch, true, stream_underruns);
            return true;
        }
        const std::uint32_t idx = static_cast<std::uint32_t>(ipos - v.base);
        const float t = static_cast<float>(v.pos_frac) * (1.0f / 4294967296.0f);
        for (std::uint32_t c = 0; c < ch; ++c) {
            const float* w = v.window.data() + c;
            const float y0 = idx > 0 ? w[(idx - 1) * ch] : 0.0f;
            s[c] = dsp::hermite(y0, w[idx * ch], w[(idx + 1) * ch], w[(idx + 2) * ch], t);
        }
        if constexpr (Kind::value)
            if (generated) v.blend_gap(s, ch, false, stream_underruns);
        return true;
    };
    const auto forward = [&]() noexcept {
        step = static_cast<std::uint64_t>(static_cast<std::int64_t>(step) + dstep);
        if (starved) return;
        const std::uint64_t frac = std::uint64_t{v.pos_frac} + (step & 0xFFFFFFFFu);
        v.pos += (step >> 32) + (frac >> 32);
        v.pos_frac = static_cast<std::uint32_t>(frac);
    };
    // frame i of the voice into its bus, and `r` into its reverbs
    const auto place = [&]<class Kind>(Kind, std::uint32_t i, const float* s, [[maybe_unused]] const float* r, float fade) noexcept {
        float* o = out + static_cast<std::size_t>(i) * channels;
        bool ears = false;
        if constexpr (Kind::value) ears = v.binaural && channels >= 2;
        if (ears) {
            const float mono = 0.5f * (s[0] + s[1]);
            v.line[v.line_pos] = mono;
            float ear[2];
            for (int e = 0; e < 2; ++e) {
                const float d = std::clamp(v.delay[e], 0.0f, static_cast<float>(kItdLine - 2));
                const std::uint32_t di = static_cast<std::uint32_t>(d);
                const float frac = d - static_cast<float>(di);
                const float a = v.line[(v.line_pos + kItdLine - di) % kItdLine];
                const float b = v.line[(v.line_pos + kItdLine - di - 1) % kItdLine];
                ear[e] = v.shadow[e].process(a + (b - a) * frac);
            }
            v.line_pos = (v.line_pos + 1) % kItdLine;
            o[0] += ear[0] * gain[0][0] * fade;
            o[1] += ear[1] * gain[0][1] * fade;
            v.delay[0] += dd0;
            v.delay[1] += dd1;
        } else {
            for (std::uint32_t c = 0; c < channels; ++c) o[c] += (s[0] * gain[0][c] + s[1] * gain[1][c]) * fade;
        }
        if constexpr (Kind::value) {
            if (to_object != nullptr) {
                to_object[i] += 0.5f * (s[0] + s[1]) * object_gain * fade;
                object_gain += dobject;
            }
            for (std::uint32_t k = 0; k < sends; ++k) {
                send_to[k][i * 2] += r[0] * send_gain[k] * fade;
                send_to[k][i * 2 + 1] += r[1] * send_gain[k] * fade;
                send_gain[k] += dsend[k];
            }
        }
        for (std::uint32_t c = 0; c < channels; ++c) { gain[0][c] += dg[0][c]; gain[1][c] += dg[1][c]; }
    };
    // a voice that only plays asks nothing per frame about what it does not use
    const bool bare = !chained && !filter && !generated && !faded && !pausing && !v.stopping && v.rise == 0 && sends == 0 && to_object == nullptr && !(v.binaural && channels >= 2);
    if (bare) {
        for (std::uint32_t i = 0; i < n; ++i) {
            float s[2];
            if (!fetch(Bare{}, s)) break;
            if (ch == 1) s[1] = s[0];
            place(Bare{}, i, s, s, 1.0f);
            forward();
        }
    } else if (!chained) {
        for (std::uint32_t i = 0; i < n; ++i) {
            float s[2];
            if (!fetch(Plain{}, s)) break;
            if (filter) for (std::uint32_t c = 0; c < ch; ++c) s[c] = v.lp[c].process(s[c]);
            if (ch == 1) s[1] = s[0];
            float fade = pausing ? pause_level() : 1.0f;
            if (v.stopping || v.rise != 0) {
                if (v.stopping) {
                    if (v.fade == 0) { ended = true; break; }
                    fade *= static_cast<float>(v.fade) / static_cast<float>(v.fade_length);
                    --v.fade;
                }
                if (v.rise != 0) {
                    fade *= 1.0f - static_cast<float>(v.rise) / static_cast<float>(v.rise_length);
                    --v.rise;
                }
            }
            if (faded) fade *= v.level(first + i);
            float side[2] = {0, 0};
            if (sided) for (std::uint32_t c = 0; c < 2; ++c) side[c] = s[c] * v.side[c];
            place(Plain{}, i, s, sided ? side : s, fade);
            forward();
        }
        if (!generated && starved && v.stopping) { ended = true; starved = false; }
    } else {
        // the clip's block, silence once it ended, through the chain; a stop fades the chain's sound with it
        std::uint32_t got = 0;
        for (; !v.tail && got < n; ++got) {
            float* const s = fx_dry_.data() + static_cast<std::size_t>(got) * ch;
            if (!fetch(Chained{}, s)) break;
            if (v.rise != 0) {
                for (std::uint32_t c = 0; c < ch; ++c) s[c] *= 1.0f - static_cast<float>(v.rise) / static_cast<float>(v.rise_length);
                --v.rise;
            }
            forward();
        }
        if (ended) { v.tail = true; ended = false; }
        std::fill(fx_dry_.begin() + static_cast<std::ptrdiff_t>(got * ch), fx_dry_.begin() + static_cast<std::ptrdiff_t>(n * ch), 0.0f);
        const float* const heard = run_chain(v, n, sends > 0, frame_ + offset);
        for (std::uint32_t i = 0; i < n; ++i) {
            float fade = pausing ? pause_level() : 1.0f;
            if (v.stopping) {
                if (v.fade == 0) { ended = true; break; }
                fade *= static_cast<float>(v.fade) / static_cast<float>(v.fade_length);
                --v.fade;
            }
            if (faded) fade *= v.level(first + i);
            float s[2], r[2] = {0, 0};
            for (std::uint32_t c = 0; c < ch; ++c) {
                s[c] = fx_dry_[static_cast<std::size_t>(i) * ch + c];
                if (filter) s[c] = v.lp[c].process(s[c]);
            }
            if (ch == 1) s[1] = s[0];
            for (std::uint32_t c = 0; c < 2 && sends > 0; ++c) {
                r[c] = heard[static_cast<std::size_t>(i) * 2 + c];
                if (filter) r[c] = v.lp_send[c].process(r[c]);
                if (sided) r[c] *= v.side[c];
            }
            place(Chained{}, i, s, r, fade);
        }
        // a whole block of silence went in first, so a distortion's delay is out; the chain says when its filters are quiet
        if (v.tail && got == 0 && (v.chain == nullptr || !v.chain->ringing())) ended = true;
    }
    std::memcpy(v.gain, v.target, sizeof(v.gain));
    v.send = v.send_target;
    v.step = v.step_target;
    v.volume_factor = volume_end;
    v.pitch_factor = pitch_end;
    v.delay[0] = v.delay_target[0];
    v.delay[1] = v.delay_target[1];
    v.object_at = v.object_to;
    v.object_level = v.object_level_to;
    if (v.object_level == 0) v.object = 0;
    if (!generated && starved && v.part == 0) stream_underruns.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t played = v.pos;
    const std::uint64_t frames_total = v.clip != nullptr ? v.clip->info.frames : 0;
    const std::uint64_t at = frames_total == 0 ? 0 : v.loop ? (v.start_frame + played) % frames_total : std::min(v.start_frame + played, frames_total);
    fb[slot].position.store(at, std::memory_order_relaxed);
    fb[slot].end_output_ns.store(output_ns == 0 ? 0 : output_ns + static_cast<std::int64_t>(offset + n) * 1000000000 / rate, std::memory_order_relaxed);
    fb[slot].absolute_frame.store(v.start_frame + played, std::memory_order_release);
    if (v.music) {
        const double at_end = static_cast<double>(v.start_frame + played) + static_cast<double>(v.pos_frac) / 4294967296.0;
        fb[slot].origin.store(static_cast<double>(now + offset + n) - at_end * 4294967296.0 / static_cast<double>(v.step), std::memory_order_relaxed);
    }
    fb[slot].clock_generation.store(v.generation, std::memory_order_release);
    if (ended) {
        v.active = false;
        drop_chain(v);
        fb[slot].ended.store(v.generation, std::memory_order_release);
    }
}

void Mixer::hold_bed(std::uint32_t slot) noexcept {
    // one late ring starves every part at the same frame, so the channels stay together
    const Voice& any = voices_[slot];
    const std::size_t first = slot - std::min<std::uint32_t>(any.part, slot), end = std::min<std::size_t>(first + any.parts, kMaxSlots);
    const std::uint32_t generation = any.generation;
    std::uint64_t horizon = UINT64_MAX;
    bool waiting = false;
    for (std::size_t i = first; i < end; ++i) {
        const Voice& v = voices_[i];
        if (!v.active || v.generation != generation || v.stream == nullptr) continue;
        waiting |= v.stream->priming.load(std::memory_order_acquire);
        horizon = std::min(horizon, v.stream->written.load(std::memory_order_acquire));
    }
    for (std::size_t i = first; i < end; ++i) if (voices_[i].generation == generation) {
        voices_[i].horizon = horizon;
        voices_[i].bed_waiting = waiting;
    }
}

float* Mixer::object_samples(std::uint32_t object, std::uint32_t frames) noexcept {
    float* const data = object_samples_.data() + std::size_t{object} * kMaxBlock;
    if ((object_used_ >> object & 1u) == 0) std::memset(data, 0, frames * sizeof(float));
    object_used_ |= std::uint32_t{1} << object;
    return data;
}

void Mixer::begin_objects(std::uint32_t frames) noexcept {
    object_used_ = 0;
    // an object passes no bus: it carries the product of their gains, the parents' before the children's
    for (std::uint32_t k = bus_count_; k-- > 0;) {
        const std::size_t id = order_[k];
        const Bus& b = buses_[id];
        const std::size_t up = b.parent > 0 && static_cast<std::uint32_t>(b.parent) < bus_count_ ? static_cast<std::size_t>(b.parent) : 0;
        chain_from_[id] = b.gain * (id == 0 ? master_gain_ : chain_from_[up]);
        chain_to_[id] = b.gain_end(frame_, frames) * (id == 0 ? master_target_ : chain_to_[up]);
    }
}

void Mixer::finish_objects(float* master, std::uint32_t frames) noexcept {
    ObjectBlock& block = object_block_;
    block.frames = frames;
    block.count = 0;
    for (std::uint32_t id = 0; id < kMaxObjects; ++id) {
        ObjectFeedback& seen = object_fb[id];
        if ((object_used_ >> id & 1u) == 0) { seen.active.store(false, std::memory_order_relaxed); continue; }
        const std::size_t k = block.count++;
        block.samples[k] = object_samples_.data() + std::size_t{id} * kMaxBlock;
        block.id[k] = static_cast<std::uint8_t>(id);
        block.from[k] = object_from_[id];
        block.to[k] = object_to_[id];
        seen.x.store(object_to_[id].x, std::memory_order_relaxed);
        seen.y.store(object_to_[id].y, std::memory_order_relaxed);
        seen.z.store(object_to_[id].z, std::memory_order_relaxed);
        seen.peak.store(dsp::peak_of(block.samples[k], frames), std::memory_order_relaxed);
        seen.active.store(true, std::memory_order_relaxed);
    }
    objects_->render(block, master, channels);
}

const float* Mixer::with_objects(const float* master, std::uint32_t frames) noexcept {
    float* const out = object_capture_.data();
    std::memcpy(out, master, static_cast<std::size_t>(frames) * channels * sizeof(float));
    const auto panned = [&](Vec3 at) noexcept {
        const float n = std::sqrt(at.x * at.x + at.y * at.y + at.z * at.z);
        return pan(n > 0 ? Vec3{at.x / n, at.y / n, at.z / n} : Vec3{}, channels, 0);
    };
    const float inv = 1.0f / static_cast<float>(frames);
    for (std::uint32_t k = 0; k < object_block_.count; ++k) {
        const PanGains from = panned(object_block_.from[k]), to = panned(object_block_.to[k]);
        for (std::uint32_t f = 0; f < frames; ++f) {
            const float t = static_cast<float>(f) * inv, s = object_block_.samples[k][f];
            for (std::uint32_t c = 0; c < channels; ++c) out[static_cast<std::size_t>(f) * channels + c] += s * (from.g[c] + (to.g[c] - from.g[c]) * t);
        }
    }
    capture_limiter_.process(out, frames, channels);
    return out;
}

void Mixer::render_block(float* out, std::uint32_t frames, std::int64_t output_ns) noexcept {
    advance_params(frames);
    while (retire_list_ != nullptr) {
        EffectChain* const next = retire_list_->next;  // read first: the director frees what it gets
        if (!retired.push(retire_list_)) break;
        retire_list_ = next;
    }
    for (std::uint32_t b = 0; b < bus_count_; ++b) std::memset(buses_[b].buffer.data(), 0, static_cast<std::size_t>(frames) * channels * sizeof(float));
    for (Slot& sl : slots_) { std::memset(sl.input.data(), 0, static_cast<std::size_t>(frames) * 2 * sizeof(float)); sl.fed = false; }
    if (silent_) master_gain_ = master_target_;  // nothing sounds that a step could be heard in
    if (objects_ != nullptr) begin_objects(frames);
    std::uint32_t held = 0;
    for (std::uint32_t s = 0; s < kMaxSlots; ++s) {
        Voice& v = voices_[s];
        // a pause ramps its voices down first: a music voice due in those frames still starts on its frame
        if (!v.active || (paused_ && v.pausable && (v.started ? v.pause_gain <= 0 : !v.music || pause_left_ == 0))) continue;
        if (v.parts > 1 && v.stream != nullptr && v.generation != held) {
            hold_bed(s);
            held = v.generation;
        }
        render_voice(v, s, frames, output_ns);
    }
    const float inv = 1.0f / static_cast<float>(frames);
    for (std::uint32_t k = 0; k < bus_count_; ++k) {
        const std::uint32_t id = order_[k];
        Bus& b = buses_[id];
        float* data = b.buffer.data();
        render_slots(id, frames);
        // the bus's inserts before its fader; a structural swap crossfades the old chain, or the dry bus, out over the block
        if (b.swap) {
            const std::size_t n = static_cast<std::size_t>(frames) * channels;
            std::memcpy(b.scratch.data(), data, n * sizeof(float));
            if (b.fading != nullptr) b.fading->process(b.scratch.data(), frames, frame_);
            if (b.chain != nullptr) b.chain->process(data, frames, frame_);
            for (std::uint32_t f = 0; f < frames; ++f) {
                const float t = (static_cast<float>(f) + 1) * inv;
                for (std::uint32_t c = 0; c < channels; ++c) {
                    const std::size_t i = static_cast<std::size_t>(f) * channels + c;
                    data[i] = b.scratch[i] + (data[i] - b.scratch[i]) * t;
                }
            }
            retire(b.fading);
            b.fading = nullptr;
            b.swap = false;
        } else if (b.chain != nullptr) {
            b.chain->process(data, frames, frame_);
        }
        const float end = b.gain_end(frame_, frames);
        const float dg = (end - b.gain) * inv;
        // the cutoffs at the block's end: new coefficients per block, a filter turning on or off crossfades over the block
        const float lp_end = cutoff_ramp(b.lowpass_hz, b.lowpass_target, kLowpassOff, b.at, frame_, frames);
        const float hp_end = cutoff_ramp(b.highpass_hz, b.highpass_target, kHighpassOff, b.at, frame_, frames);
        const bool lp_now = lp_end > 0 && lp_end < 20000, hp_now = hp_end > kHighpassOff;
        if (lp_now) {
            if (!b.lp_on) for (auto& f : b.lp) f.reset();
            for (auto& f : b.lp) f.lowpass(lp_end, static_cast<float>(rate));
        }
        if (hp_now) {
            if (!b.hp_on) for (auto& f : b.hp) f.reset();
            for (auto& f : b.hp) f.highpass(hp_end, static_cast<float>(rate));
        }
        const bool lp = b.lp_on || lp_now, hp = b.hp_on || hp_now;
        const bool lp_fade = b.lp_on != lp_now, hp_fade = b.hp_on != hp_now;
        for (std::uint32_t f = 0; f < frames; ++f) {
            const float t = (static_cast<float>(f) + 1) * inv;
            for (std::uint32_t c = 0; c < channels; ++c) {
                float x = data[f * channels + c] * b.gain;
                if (lp) { const float y = b.lp[c].process(x); x = lp_fade ? (lp_now ? x + (y - x) * t : y + (x - y) * t) : y; }
                if (hp) { const float y = b.hp[c].process(x); x = hp_fade ? (hp_now ? x + (y - x) * t : y + (x - y) * t) : y; }
                data[f * channels + c] = x;
            }
            b.gain += dg;
        }
        b.gain = end;
        b.lowpass_hz = lp_end;
        b.highpass_hz = hp_end;
        b.lp_on = lp_now;
        b.hp_on = hp_now;
        b.meter.add(data, frames, channels, static_cast<float>(rate));
        bus_fb[id].peak.store(b.meter.peak, std::memory_order_relaxed);
        bus_fb[id].rms.store(b.meter.rms, std::memory_order_relaxed);
        if (id != 0) {
            const std::uint32_t parent = b.parent >= 0 && static_cast<std::uint32_t>(b.parent) < bus_count_ ? static_cast<std::uint32_t>(b.parent) : 0;
            float* dst = buses_[parent].buffer.data();
            for (std::uint32_t i = 0; i < frames * channels; ++i) dst[i] += data[i];
        }
    }
    float* master = buses_[0].buffer.data();
    silent_ = object_used_ == 0 && dsp::peak_of(master, static_cast<std::size_t>(frames) * channels) == 0;
    const float dm = (master_target_ - master_gain_) * inv;
    for (std::uint32_t f = 0; f < frames; ++f) {
        for (std::uint32_t c = 0; c < channels; ++c) master[f * channels + c] *= master_gain_;
        master_gain_ += dm;
    }
    master_gain_ = master_target_;
    if (objects_ != nullptr) finish_objects(master, frames);
    const auto speakers = speaker_channels.load(std::memory_order_relaxed);
    if (speakers && speakers < channels) {
        if (choice_for_ != speakers) {
            choice_ = fold_choice(channels, speakers);
            choice_for_ = speakers;
        }
        fold_frames(choice_, master, master, frames, channels);
    }
    limiter_.process(master, frames, channels);
    dsp::Meter m{master_fb.peak.load(std::memory_order_relaxed), master_fb.rms.load(std::memory_order_relaxed)};
    m.add(master, frames, channels, static_cast<float>(rate));
    master_fb.peak.store(m.peak, std::memory_order_relaxed);
    master_fb.rms.store(m.rms, std::memory_order_relaxed);
    if (trace_on.load(std::memory_order_relaxed)) {
        const std::uint64_t w = trace_written.load(std::memory_order_relaxed);
        if (w - trace_read.load(std::memory_order_acquire) < trace_ring.size()) {
            Engine::ParameterBlock& t = trace_ring[w % trace_ring.size()];
            double sum = 0;
            for (std::size_t i = 0; i < static_cast<std::size_t>(frames) * channels; ++i) sum += static_cast<double>(master[i]) * static_cast<double>(master[i]);
            t.frame = frame_;
            t.frames = frames;
            t.rms = static_cast<float>(std::sqrt(sum / static_cast<double>(std::max<std::size_t>(1, static_cast<std::size_t>(frames) * channels))));
            for (std::uint32_t i = 0; i < kMaxParameters; ++i) t.values[i] = params_[i].value;
            trace_written.store(w + 1, std::memory_order_release);
        }
    }
    std::memcpy(out, master, static_cast<std::size_t>(frames) * channels * sizeof(float));
    if (capture_on.load(std::memory_order_relaxed)) {
        const std::size_t cap = capture_ring.size();
        const std::size_t n = static_cast<std::size_t>(frames) * channels;
        const std::uint64_t w = capture_written.load(std::memory_order_relaxed);
        if (w + n - capture_read.load(std::memory_order_acquire) <= cap) {
            const float* const heard = objects_external_ && object_block_.count > 0 ? with_objects(master, frames) : master;
            for (std::size_t i = 0; i < n; ++i) capture_ring[(w + i) % cap] = heard[i];
            capture_written.store(w + n, std::memory_order_release);
        } else {
            capture_dropped.fetch_add(n, std::memory_order_relaxed);
        }
    }
    frame_ += frames;
    // the frames a pause still lets sound count as music's time, so its bars stay where its voices are
    const std::uint32_t sounded = paused_ ? std::min(frames, pause_left_) : frames;
    pause_left_ = paused_ ? pause_left_ - sounded : std::min(kStopFade, pause_left_ + frames);
    ran_ += sounded;
    ran.store(ran_, std::memory_order_release);
    clock.store(frame_, std::memory_order_release);
}

void Mixer::render(float* out, std::uint32_t frames, std::int64_t output_ns) noexcept {
    const auto mix_start = core::now();
    const std::int64_t t0 = now_ns();
    const std::uint32_t seq = block_seq.load(std::memory_order_relaxed);
    block_seq.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    block_frame.store(frame_, std::memory_order_relaxed);
    block_ns.store(t0, std::memory_order_relaxed);
    block_seq.store(seq + 2, std::memory_order_release);
    Command c;
    while (commands.pop(c)) apply(c);
    if (output_ns != 0) output_ns = std::max(output_ns, now_ns());  // no frame reaches the speaker before the commands that started it were applied
    std::uint32_t done = 0;
    while (done < frames) {
        const std::uint32_t n = std::min(kMaxBlock, frames - done);
        const std::int64_t at = output_ns == 0 ? 0 : output_ns + static_cast<std::int64_t>(static_cast<double>(done) * 1e9 / rate);
        render_block(out + static_cast<std::size_t>(done) * channels, n, at);
        done += n;
    }
    const std::int64_t t1 = now_ns();
    mix_ns.store(t1 - t0, std::memory_order_relaxed);
    mix_total_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    const double budget = static_cast<double>(frames) * 1e9 / rate;
    load_permille.store(static_cast<std::uint32_t>(std::min(1000.0, static_cast<double>(t1 - t0) * 1000.0 / budget)), std::memory_order_relaxed);
    callbacks.fetch_add(1, std::memory_order_relaxed);
    core::record_zone("audio.mix", "audio", mix_start, core::now());
}

}  // namespace jage::audio
