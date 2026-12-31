// Effect chains: their documents and the running chain the mixer calls (manual 30, "Effect chains").
#include "chain.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/audio/spatial.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"

namespace jage::audio {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::uint32_t kMaxBlockFrames = 512;
constexpr float kMinus3Db = 0.70710678f;
constexpr float kFilterRingSeconds = 4;  // a low-pass at 20 Hz with a Q of 18 falls by 80 dB in 2.7 s

std::string hex_id(std::uint64_t id) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id));
    return b;
}

bool finite_number(const Value& v, float& out) {
    if (!v.is_number()) return false;
    const double d = v.as_double();
    if (!std::isfinite(d)) return false;
    out = static_cast<float>(d);
    return true;
}

constexpr std::string_view kBandTypes[] = {"peak", "low_shelf", "high_shelf", "lowpass", "highpass", "notch"};

}  // namespace

EffectDesc default_effect(dsp::EffectType type, std::string_view id) {
    EffectDesc e;
    e.id = std::string(id);
    e.type = type;
    const auto params = dsp::effect_params(type);
    for (std::size_t i = 0; i < params.size() && i < kMaxEffectParams; ++i) e.values[i] = params[i].def;
    return e;
}

bool effect_param_named(dsp::EffectType type, std::string_view name, std::uint32_t& index) {
    if (name == "mix") { index = kEffectMix; return true; }
    if (name == "bypass") { index = kEffectBypass; return true; }
    const int i = dsp::effect_param_index(type, name);
    if (i < 0) return false;
    index = static_cast<std::uint32_t>(i);
    return true;
}

std::string effect_param_name(dsp::EffectType type, std::uint32_t index) {
    if (index == kEffectMix) return "mix";
    if (index == kEffectBypass) return "bypass";
    const auto params = dsp::effect_params(type);
    return index < params.size() ? std::string(params[index].name) : std::string();
}

bool effect_param_switches(dsp::EffectType type, std::uint32_t index) noexcept {
    const auto params = dsp::effect_params(type);
    return index == kEffectBypass || (index < params.size() && params[index].whole);
}

bool effect_from_json(const Value& v, EffectDesc& out, std::string& error) {
    if (v.type() != Type::Object) { error = "an effect is an object"; return false; }
    const Value* type = v.find("type");
    dsp::EffectType t{};
    if (type == nullptr || type->type() != Type::String || !dsp::effect_type_from_name(type->as_string(), t)) {
        error = "an effect's type is eq, compressor, echo, distortion, chorus, phaser, reverb or convolution";
        return false;
    }
    const Value* id = v.find("id");
    if (id == nullptr || id->type() != Type::String || id->as_string().empty()) { error = "an effect needs an id"; return false; }
    out = default_effect(t, id->as_string());
    const auto params = dsp::effect_params(t);
    for (const auto& [key, value] : v.as_object()) {
        if (key == "type" || key == "id") continue;
        if (key == "mix") {
            if (!finite_number(value, out.mix) || out.mix < 0 || out.mix > 1) { error = "effect " + out.id + ": mix is a number from 0 to 1"; return false; }
            continue;
        }
        if (key == "bypass") {
            if (value.type() != Type::Bool) { error = "effect " + out.id + ": bypass is true or false"; return false; }
            out.bypass = value.as_bool();
            continue;
        }
        if (key == "ir" && t == dsp::EffectType::Convolution) {
            if (value.type() != Type::String || value.as_string().empty()) { error = "effect " + out.id + ": ir names an impulse response asset id or a path under assets/"; return false; }
            const std::string& s = value.as_string();
            std::uint64_t asset = 0;
            bool hex = s.size() == 16;
            for (const char c : s) hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
            if (hex) {
                for (const char c : s) asset = asset * 16 + static_cast<std::uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
                out.ir = asset;
            } else {
                out.ir_path = s;
            }
            continue;
        }
        if (key == "bands" && t == dsp::EffectType::Eq && value.type() == Type::Array) {
            const Array& bands = value.as_array();
            if (bands.size() > dsp::ParametricEq::kBands) { error = "effect " + out.id + ": an eq has at most 8 bands"; return false; }
            for (std::size_t b = 0; b < bands.size(); ++b) {
                const Value& band = bands[b];
                if (band.type() != Type::Object) { error = "effect " + out.id + ": a band is an object"; return false; }
                for (const auto& [bk, bv] : band.as_object()) {
                    std::string name = "b" + std::to_string(b) + "_" + bk;
                    float x = 0;
                    if (bk == "type") {
                        if (bv.type() != Type::String) { error = "effect " + out.id + ": a band's type is a name"; return false; }
                        const auto it = std::find(std::begin(kBandTypes), std::end(kBandTypes), bv.as_string());
                        if (it == std::end(kBandTypes)) { error = "effect " + out.id + ": a band's type is peak, low_shelf, high_shelf, lowpass, highpass or notch"; return false; }
                        x = static_cast<float>(it - std::begin(kBandTypes));
                    } else if (!finite_number(bv, x)) {
                        error = "effect " + out.id + ": band member " + bk + " is no finite number";
                        return false;
                    }
                    const int i = dsp::effect_param_index(t, name);
                    if (i < 0) { error = "effect " + out.id + ": a band has no member " + bk; return false; }
                    if (x < params[static_cast<std::size_t>(i)].min || x > params[static_cast<std::size_t>(i)].max) { error = "effect " + out.id + ": " + name + " is out of its range"; return false; }
                    out.values[static_cast<std::size_t>(i)] = x;
                }
            }
            out.values[static_cast<std::size_t>(dsp::effect_param_index(t, "bands"))] = static_cast<float>(bands.size());
            continue;
        }
        const int i = dsp::effect_param_index(t, key);
        if (i < 0) { error = "effect " + out.id + ": " + std::string(dsp::effect_type_name(t)) + " has no parameter " + key; return false; }
        float x = 0;
        if (!finite_number(value, x)) { error = "effect " + out.id + ": " + key + " is no finite number"; return false; }
        if (x < params[static_cast<std::size_t>(i)].min || x > params[static_cast<std::size_t>(i)].max) {
            char range[96];
            std::snprintf(range, sizeof range, " is out of its range %g to %g", static_cast<double>(params[static_cast<std::size_t>(i)].min), static_cast<double>(params[static_cast<std::size_t>(i)].max));
            error = "effect " + out.id + ": " + key + range;
            return false;
        }
        out.values[static_cast<std::size_t>(i)] = x;
    }
    return true;
}

Value effect_to_json(const EffectDesc& e) {
    Object o;
    o.emplace_back("id", Value(e.id));
    o.emplace_back("type", Value(std::string(dsp::effect_type_name(e.type))));
    const auto params = dsp::effect_params(e.type);
    if (e.type == dsp::EffectType::Eq) {
        const int count_at = dsp::effect_param_index(e.type, "bands");
        const std::uint32_t bands = count_at >= 0 ? static_cast<std::uint32_t>(std::clamp(e.values[static_cast<std::size_t>(count_at)], 0.0f, 8.0f)) : 0;
        Array list;
        for (std::uint32_t b = 0; b < bands; ++b) {
            Object band;
            const std::size_t base = static_cast<std::size_t>(b) * 4;
            const std::uint32_t kind = static_cast<std::uint32_t>(std::clamp(e.values[base], 0.0f, 5.0f));
            band.emplace_back("type", Value(std::string(kBandTypes[kind])));
            band.emplace_back("hz", Value(static_cast<double>(e.values[base + 1])));
            band.emplace_back("gain_db", Value(static_cast<double>(e.values[base + 2])));
            band.emplace_back("q", Value(static_cast<double>(e.values[base + 3])));
            list.emplace_back(Value(std::move(band)));
        }
        o.emplace_back("bands", Value(std::move(list)));
    } else {
        for (std::size_t i = 0; i < params.size() && i < kMaxEffectParams; ++i) o.emplace_back(std::string(params[i].name), Value(static_cast<double>(e.values[i])));
    }
    if (e.type == dsp::EffectType::Convolution) o.emplace_back("ir", Value(!e.ir_path.empty() ? e.ir_path : hex_id(e.ir)));
    o.emplace_back("mix", Value(static_cast<double>(e.mix)));
    o.emplace_back("bypass", Value(e.bypass));
    return Value(std::move(o));
}

bool effects_from_json(const Value& list, std::vector<EffectDesc>& out, std::string& error) {
    out.clear();
    if (list.type() != Type::Array) { error = "effects is a list"; return false; }
    if (list.as_array().size() > kMaxChainEffects) { error = "a chain holds at most 8 effects"; return false; }
    for (const Value& v : list.as_array()) {
        EffectDesc e;
        if (!effect_from_json(v, e, error)) return false;
        for (const EffectDesc& x : out) if (x.id == e.id) { error = "effect id " + e.id + " twice in one chain"; return false; }
        out.push_back(std::move(e));
    }
    return true;
}

Value effects_to_json(const std::vector<EffectDesc>& effects) {
    Array a;
    for (const EffectDesc& e : effects) a.emplace_back(effect_to_json(e));
    return Value(std::move(a));
}

bool chain_from_json(const Value& doc, EffectChainDesc& out, std::string& error) {
    if (doc.type() != Type::Object) { error = "an effect chain document is an object"; return false; }
    const Value* format = doc.find("format");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-audio-effects") { error = "not a jage-audio-effects document"; return false; }
    if (core::newer_format(doc, "jage-audio-effects", error)) return false;
    const Value* version = doc.find("version");
    if (version == nullptr || !version->is_number() || version->as_double() != 1) { error = "jage-audio-effects version 1 only"; return false; }
    for (const auto& [key, value] : doc.as_object())
        if (key != "format" && key != "version" && key != "id" && key != "effects") { error = "an effect chain document has no member " + key; return false; }
    out = EffectChainDesc{};
    if (const Value* id = doc.find("id"); id != nullptr && id->type() == Type::String) out.id = id->as_string();
    const Value* effects = doc.find("effects");
    if (effects == nullptr) { error = "an effect chain document needs effects"; return false; }
    return effects_from_json(*effects, out.effects, error);
}

Value chain_to_json(const EffectChainDesc& chain) {
    Object o;
    o.emplace_back("format", Value("jage-audio-effects"));
    o.emplace_back("version", Value(static_cast<std::int64_t>(1)));
    o.emplace_back("id", Value(chain.id));
    o.emplace_back("effects", effects_to_json(chain.effects));
    return Value(std::move(o));
}

// ---------- the running chain ----------

bool EffectChain::build(const EffectChainDesc& desc, float rate, std::uint32_t channels, bool slot, const std::vector<std::shared_ptr<const ImpulseResponse>>& irs, bool convolution,
                        std::string& error) {
    if (desc.effects.size() > kMaxChainEffects) { error = "a chain holds at most 8 effects"; return false; }
    desc_ = desc;
    rate_ = rate;
    slot_ = slot;
    channels_ = slot ? 2 : std::clamp<std::uint32_t>(channels, 1, kMaxOutputChannels);
    stages_.clear();
    sends_ = false;
    bytes_ = 0;
    for (std::size_t k = 0; k < desc.effects.size(); ++k) {
        const EffectDesc& e = desc.effects[k];
        auto s = std::make_unique<Stage>();
        s->type = e.type;
        const auto params = dsp::effect_params(e.type);
        s->count = static_cast<std::uint32_t>(std::min<std::size_t>(params.size(), kMaxEffectParams));
        for (std::uint32_t i = 0; i < s->count; ++i) s->params[i] = Ramp{e.values[i], e.values[i], 0};
        s->mix = Ramp{std::clamp(e.mix, 0.0f, 1.0f), std::clamp(e.mix, 0.0f, 1.0f), 0};
        s->bypass = e.bypass;
        s->bypass_gain = e.bypass ? 0.0f : 1.0f;
        const std::uint32_t ch = channels_;
        switch (e.type) {
            case dsp::EffectType::Eq: s->eq = std::make_unique<dsp::ParametricEq>(); s->eq->prepare(rate, ch, kMaxBlockFrames); break;
            case dsp::EffectType::Compressor: s->compressor = std::make_unique<dsp::Compressor>(); s->compressor->prepare(rate, ch, kMaxBlockFrames); break;
            case dsp::EffectType::Echo: s->echo = std::make_unique<dsp::Echo>(); s->echo->prepare(rate, ch, kMaxBlockFrames); bytes_ += static_cast<std::size_t>(rate * 2) * ch * sizeof(float); break;
            case dsp::EffectType::Distortion:
                s->distortion = std::make_unique<dsp::Distortion>();
                s->distortion->prepare(rate, ch, kMaxBlockFrames);
                s->dry_line.assign(static_cast<std::size_t>(dsp::Distortion::latency_frames()) * ch, 0.0f);
                break;
            case dsp::EffectType::Chorus: s->chorus = std::make_unique<dsp::Chorus>(); s->chorus->prepare(rate, ch, kMaxBlockFrames); break;
            case dsp::EffectType::Phaser: s->phaser = std::make_unique<dsp::Phaser>(); s->phaser->prepare(rate, ch, kMaxBlockFrames); break;
            case dsp::EffectType::Reverb:
            case dsp::EffectType::Convolution: {
                s->reverb = std::make_unique<dsp::Reverb>(rate);
                dsp::ReverbParams p{};
                const std::shared_ptr<const ImpulseResponse> ir = k < irs.size() ? irs[k] : nullptr;
                if (e.type == dsp::EffectType::Reverb) {
                    p = dsp::ReverbParams{e.values[0], e.values[4], e.values[1], e.values[2], e.values[3]};
                } else {
                    p = ir != nullptr ? ir->fallback : dsp::ReverbParams{2.0f, 0.4f, 0.5f, 0.02f, 1.0f};
                    ring_.assign(static_cast<std::size_t>(kMaxBlockFrames) * 4, 0.0f);
                    if (convolution && ir != nullptr && ir->spectra != nullptr) {
                        s->convolver = std::make_unique<dsp::Convolver>();
                        s->convolver->prepare(rate, kMaxBlockFrames);
                        s->convolver->set(ir->spectra);
                        bytes_ += s->convolver->bytes();
                    }
                }
                s->reverb->set(p);
                break;
            }
            case dsp::EffectType::Send: sends_ = true; break;
        }
        for (std::uint32_t i = 0; i < s->count; ++i) {
            if (s->eq) s->eq->set(i, s->params[i].value);
            if (s->compressor) s->compressor->set(i, s->params[i].value);
            if (s->echo) s->echo->set(i, s->params[i].value);
            if (s->distortion) s->distortion->set(i, s->params[i].value);
            if (s->chorus) s->chorus->set(i, s->params[i].value);
            if (s->phaser) s->phaser->set(i, s->params[i].value);
        }
        if (e.type == dsp::EffectType::Convolution) s->ir_gain = std::pow(10.0f, e.values[0] / 20.0f);
        stages_.push_back(std::move(s));
    }
    dry_.assign(static_cast<std::size_t>(kMaxBlockFrames) * channels_, 0.0f);
    send_.assign(static_cast<std::size_t>(kMaxBlockFrames) * 2, 0.0f);
    wet_.assign(static_cast<std::size_t>(kMaxBlockFrames) * 2, 0.0f);
    bytes_ += (dry_.size() + send_.size() + wet_.size()) * sizeof(float);
    reset();  // the first block starts at the values, not on the way from the defaults
    return true;
}

void EffectChain::set(std::uint32_t effect, std::uint32_t param, float value, std::uint64_t at) noexcept {
    if (effect >= stages_.size() || !std::isfinite(value)) return;
    Stage& s = *stages_[effect];
    if (param == kEffectBypass) { s.bypass = value >= 0.5f; return; }
    if (param == kEffectMix) { s.mix.target = std::clamp(value, 0.0f, 1.0f); s.mix.at = at; return; }
    if (param >= s.count) return;
    const auto info = dsp::effect_params(s.type);
    const float v = std::clamp(value, info[param].min, info[param].max);
    // a switch has no way between two values: the effect fades to the new one over the next block
    s.params[param].target = info[param].whole ? std::round(v) : v;
    s.params[param].at = info[param].whole ? 0 : at;
}

void EffectChain::advance(Stage& s, std::uint64_t frame, std::uint32_t frames) noexcept {
    const std::uint64_t end = frame + frames;
    auto step = [&](Ramp& r) {
        if (r.value == r.target) return false;
        if (r.at <= end) r.value = r.target;
        else r.value += static_cast<float>(static_cast<double>(r.target - r.value) * static_cast<double>(frames) / static_cast<double>(r.at - frame));
        return true;
    };
    bool reverb_moved = false;
    for (std::uint32_t i = 0; i < s.count; ++i) {
        if (!step(s.params[i])) continue;
        const float v = s.params[i].value;
        if (s.eq) s.eq->set(i, v);
        if (s.compressor) s.compressor->set(i, v);
        if (s.echo) s.echo->set(i, v);
        if (s.distortion) s.distortion->set(i, v);
        if (s.chorus) s.chorus->set(i, v);
        if (s.phaser) s.phaser->set(i, v);
        reverb_moved = true;
    }
    if (reverb_moved && s.type == dsp::EffectType::Reverb && s.reverb)
        s.reverb->set(dsp::ReverbParams{s.params[0].value, s.params[4].value, s.params[1].value, s.params[2].value, s.params[3].value});
    if (s.type == dsp::EffectType::Convolution) s.ir_gain = std::pow(10.0f, s.params[0].value / 20.0f);
    (void)step(s.mix);
}

void EffectChain::run_stereo(Stage& s, const float* in, float* out, std::uint32_t frames) noexcept {
    const std::size_t n = static_cast<std::size_t>(frames) * 2;
    const bool fed = dsp::peak_of(in, n) > dsp::TailHold::kSilence;
    if (s.convolver) {
        float* rest = ring_.data();
        float* tail = rest + static_cast<std::size_t>(kMaxBlockFrames) * 2;
        const float inv = 1.0f / static_cast<float>(std::max<std::uint32_t>(1, frames));
        const bool ringing = s.fallback.left > 0;
        if (s.taken) {
            // the input fades from the fallback to the convolver over this block, neither output is cut
            for (std::uint32_t i = 0; i < n; ++i) rest[i] = in[i] * (static_cast<float>(i / 2) + 1) * inv;
            s.convolver->process(rest, out, frames);
            for (std::uint32_t i = 0; i < n; ++i) rest[i] = in[i] - rest[i];
        } else {
            s.convolver->process(in, out, frames);
            if (ringing) std::memset(rest, 0, n * sizeof(float));
        }
        if (ringing) {
            std::memset(tail, 0, n * sizeof(float));
            s.reverb->process(rest, tail, frames, 2);
            s.fallback.add(s.taken && fed, dsp::peak_of(tail, n) > dsp::TailHold::kSilence, frames, s.reverb->hold_frames());
            for (std::uint32_t i = 0; i < n; ++i) out[i] += tail[i];
        }
        s.taken = false;
        for (std::uint32_t i = 0; i < n; ++i) out[i] *= s.ir_gain;
        s.hold.add(fed, false, frames, span_of(s));
        return;
    }
    std::memset(out, 0, n * sizeof(float));
    if (s.reverb) s.reverb->process(in, out, frames, 2);
    s.hold.add(fed, dsp::peak_of(out, n) > dsp::TailHold::kSilence, frames, span_of(s));
    if (s.type == dsp::EffectType::Convolution) for (std::uint32_t i = 0; i < n; ++i) out[i] *= s.ir_gain;
}

std::uint32_t EffectChain::span_of(const Stage& s) const noexcept {
    if (s.convolver) return s.convolver->hold_frames();
    if (s.reverb) return s.reverb->hold_frames();
    if (s.echo) return s.echo->hold_frames();
    // a distortion's delay and a filter's first quiet moment, and the chorus's longest tap
    return static_cast<std::uint32_t>(rate_ * (s.chorus ? 0.08f : 0.02f));
}

void EffectChain::run_wet(Stage& s, float* io, std::uint32_t frames, std::uint32_t ch) noexcept {
    const std::size_t n = static_cast<std::size_t>(frames) * ch;
    const bool in = dsp::peak_of(io, n) > dsp::TailHold::kSilence;
    const std::uint32_t longest = static_cast<std::uint32_t>(rate_ * kFilterRingSeconds);
    s.rung = in ? 0 : std::min(longest, s.rung + frames);
    if (s.eq) s.eq->process(io, frames, ch);
    else if (s.compressor) s.compressor->process(io, frames, ch);
    else if (s.echo) s.echo->process(io, frames, ch);
    else if (s.distortion) s.distortion->process(io, frames, ch);
    else if (s.chorus) s.chorus->process(io, frames, ch);
    else if (s.phaser) s.phaser->process(io, frames, ch);
    const bool rings = s.echo || s.chorus || s.phaser || (s.eq && s.rung < longest);
    s.hold.add(in, rings && dsp::peak_of(io, n) > dsp::TailHold::kSilence, frames, span_of(s));
}

void EffectChain::run_off(Stage& s, std::uint32_t frames, std::uint32_t ch) noexcept {
    if (s.hold.left == 0 && s.fallback.left == 0) return;
    if (s.type == dsp::EffectType::Reverb || s.type == dsp::EffectType::Convolution) {
        std::memset(send_.data(), 0, static_cast<std::size_t>(frames) * 2 * sizeof(float));
        run_stereo(s, send_.data(), wet_.data(), frames);
        return;
    }
    std::memset(dry_.data(), 0, static_cast<std::size_t>(frames) * ch * sizeof(float));
    run_wet(s, dry_.data(), frames, ch);
}

bool EffectChain::ringing() const noexcept {
    for (const auto& s : stages_) if (s->hold.left > 0 || s->fallback.left > 0) return true;
    return false;
}

void EffectChain::carry(const ImpulseResponse& ir, float rate) {
    auto s = std::make_unique<Stage>();
    s->type = dsp::EffectType::Convolution;
    s->convolver = std::make_unique<dsp::Convolver>();
    s->convolver->prepare(rate, kMaxBlockFrames);
    s->convolver->set(ir.spectra);
    stages_.clear();
    stages_.push_back(std::move(s));
}

void EffectChain::take_response(std::uint32_t effect, EffectChain& carrier) noexcept {
    if (effect >= stages_.size() || carrier.stages_.size() != 1) return;
    Stage& s = *stages_[effect];
    if (s.type != dsp::EffectType::Convolution || s.convolver || !s.reverb) return;
    s.convolver.swap(carrier.stages_[0]->convolver);
    s.fallback = s.hold;
    s.fallback.left = std::max<std::uint32_t>(s.fallback.left, 1);  // the block of the change takes the fading input
    s.hold = {};
    s.taken = true;
}

void EffectChain::delay_dry(Stage& s, float* dry, std::uint32_t frames, std::uint32_t ch) noexcept {
    // the dry signal through a line as long as the effect's latency, so a partial mix does not comb
    const std::uint32_t len = static_cast<std::uint32_t>(s.dry_line.size() / std::max<std::uint32_t>(1, ch));
    for (std::uint32_t f = 0; f < frames; ++f) {
        for (std::uint32_t c = 0; c < ch; ++c) {
            float& slot = s.dry_line[static_cast<std::size_t>(s.dry_pos) * ch + c];
            const float x = dry[static_cast<std::size_t>(f) * ch + c];
            dry[static_cast<std::size_t>(f) * ch + c] = slot;
            slot = x;
        }
        s.dry_pos = s.dry_pos + 1 == len ? 0 : s.dry_pos + 1;
    }
}

void EffectChain::add_send(const float* io, float* send, std::uint32_t frames, std::uint32_t ch, float from, float to) noexcept {
    const float inv = 1.0f / static_cast<float>(std::max<std::uint32_t>(1, frames));
    for (std::uint32_t f = 0; f < frames; ++f) {
        const float g = from + (to - from) * (static_cast<float>(f) + 1) * inv;
        const float* x = io + static_cast<std::size_t>(f) * ch;
        send[static_cast<std::size_t>(f) * 2] += x[0] * g;
        send[static_cast<std::size_t>(f) * 2 + 1] += x[ch > 1 ? 1 : 0] * g;
    }
}

void EffectChain::process(float* io, std::uint32_t frames, std::uint64_t frame, float* send) noexcept {
    if (frames > kMaxBlockFrames) {
        for (std::uint32_t done = 0; done < frames;) {
            const std::uint32_t n = std::min(kMaxBlockFrames, frames - done);
            process(io + static_cast<std::size_t>(done) * channels_, n, frame + done, send != nullptr ? send + static_cast<std::size_t>(done) * 2 : nullptr);
            done += n;
        }
        return;
    }
    const std::uint32_t ch = channels_;
    const std::size_t n = static_cast<std::size_t>(frames) * ch;
    const float inv = 1.0f / static_cast<float>(std::max<std::uint32_t>(1, frames));
    for (auto& sp : stages_) {
        Stage& s = *sp;
        const float mix0 = s.mix.value * s.bypass_gain;
        const float level0 = s.params[0].value;
        advance(s, frame, frames);
        const float bypass_end = s.bypass ? 0.0f : 1.0f;
        const float mix1 = s.mix.value * bypass_end;
        if (s.type == dsp::EffectType::Send) {
            if (send != nullptr) add_send(io, send, frames, ch, level0 * mix0, s.params[0].value * mix1);
            s.bypass_gain = bypass_end;
            continue;
        }
        if (mix0 <= 0 && mix1 <= 0) {
            run_off(s, frames, ch);
            if (!s.dry_line.empty()) delay_dry(s, io, frames, ch);
            s.bypass_gain = bypass_end;
            s.shown_bypass.store(s.bypass, std::memory_order_relaxed);
            s.meter.add(io, frames, ch, rate_);
            s.peak.store(s.meter.peak, std::memory_order_relaxed);
            s.rms.store(s.meter.rms, std::memory_order_relaxed);
            continue;
        }
        std::memcpy(dry_.data(), io, n * sizeof(float));
        const bool stereo = s.type == dsp::EffectType::Reverb || s.type == dsp::EffectType::Convolution;
        if (!stereo) {
            run_wet(s, io, frames, ch);
            if (!s.dry_line.empty()) delay_dry(s, dry_.data(), frames, ch);
            // dry to wet by the wet share, ramped across the block
            for (std::uint32_t f = 0; f < frames; ++f) {
                const float m = mix0 + (mix1 - mix0) * (static_cast<float>(f) + 1) * inv;
                for (std::uint32_t c = 0; c < ch; ++c) {
                    const std::size_t i = static_cast<std::size_t>(f) * ch + c;
                    io[i] = dry_[i] + (io[i] - dry_[i]) * m;
                }
            }
        } else {
            // the front pair, the centre and each side's surrounds at -3 dB, no LFE; a mono bus feeds both inputs
            for (std::uint32_t f = 0; f < frames; ++f) {
                const float* x = dry_.data() + static_cast<std::size_t>(f) * ch;
                float l = 0, r = 0;
                if (ch == 1) { l = r = x[0]; }
                else if (ch == 2) { l = x[0]; r = x[1]; }
                else if (ch == 4) { l = x[0] + kMinus3Db * x[2]; r = x[1] + kMinus3Db * x[3]; }
                else if (ch == 6) { l = x[0] + kMinus3Db * (x[2] + x[4]); r = x[1] + kMinus3Db * (x[2] + x[5]); }
                else { l = x[0] + kMinus3Db * (x[2] + x[4] + x[6]); r = x[1] + kMinus3Db * (x[2] + x[5] + x[7]); }
                send_[static_cast<std::size_t>(f) * 2] = l;
                send_[static_cast<std::size_t>(f) * 2 + 1] = r;
            }
            run_stereo(s, send_.data(), wet_.data(), frames);
            for (std::uint32_t f = 0; f < frames; ++f) {
                const float m = mix0 + (mix1 - mix0) * (static_cast<float>(f) + 1) * inv;
                const float l = wet_[static_cast<std::size_t>(f) * 2] * m, r = wet_[static_cast<std::size_t>(f) * 2 + 1] * m;
                float* y = io + static_cast<std::size_t>(f) * ch;
                if (ch == 1) y[0] += 0.5f * (l + r);
                else { y[0] += l; y[1] += r; }
            }
        }
        s.bypass_gain = bypass_end;
        s.shown_bypass.store(s.bypass, std::memory_order_relaxed);
        s.meter.add(io, frames, ch, rate_);
        s.peak.store(s.meter.peak, std::memory_order_relaxed);
        s.rms.store(s.meter.rms, std::memory_order_relaxed);
        if (s.compressor) s.reduction.store(s.compressor->gain_reduction_db(), std::memory_order_relaxed);
    }
}

void EffectChain::process_slot(const float* in, float* out, std::uint32_t frames, std::uint64_t frame) noexcept {
    if (frames > kMaxBlockFrames) {
        for (std::uint32_t done = 0; done < frames;) {
            const std::uint32_t n = std::min(kMaxBlockFrames, frames - done);
            process_slot(in + static_cast<std::size_t>(done) * 2, out + static_cast<std::size_t>(done) * 2, n, frame + done);
            done += n;
        }
        return;
    }
    // the slot's input runs through every stage; a reverb or convolution replaces its input by its wet signal, by its wet share
    std::memcpy(out, in, static_cast<std::size_t>(frames) * 2 * sizeof(float));
    const float inv = 1.0f / static_cast<float>(std::max<std::uint32_t>(1, frames));
    for (auto& sp : stages_) {
        Stage& s = *sp;
        const float mix0 = s.mix.value * s.bypass_gain;
        advance(s, frame, frames);
        const float bypass_end = s.bypass ? 0.0f : 1.0f;
        const float mix1 = s.mix.value * bypass_end;
        if (mix0 > 0 || mix1 > 0) {
            std::memcpy(dry_.data(), out, static_cast<std::size_t>(frames) * 2 * sizeof(float));
            if (s.type == dsp::EffectType::Reverb || s.type == dsp::EffectType::Convolution) run_stereo(s, dry_.data(), out, frames);
            else run_wet(s, out, frames, 2);
            if (!s.dry_line.empty()) delay_dry(s, dry_.data(), frames, 2);
            for (std::uint32_t f = 0; f < frames; ++f) {
                const float m = mix0 + (mix1 - mix0) * (static_cast<float>(f) + 1) * inv;
                for (std::uint32_t c = 0; c < 2; ++c) {
                    const std::size_t i = static_cast<std::size_t>(f) * 2 + c;
                    out[i] = dry_[i] + (out[i] - dry_[i]) * m;
                }
            }
        } else {
            run_off(s, frames, 2);
            if (!s.dry_line.empty()) delay_dry(s, out, frames, 2);
        }
        s.bypass_gain = bypass_end;
        s.shown_bypass.store(s.bypass, std::memory_order_relaxed);
        s.meter.add(out, frames, 2, rate_);
        s.peak.store(s.meter.peak, std::memory_order_relaxed);
        s.rms.store(s.meter.rms, std::memory_order_relaxed);
        if (s.compressor) s.reduction.store(s.compressor->gain_reduction_db(), std::memory_order_relaxed);
    }
}

void EffectChain::reset() noexcept {
    for (auto& sp : stages_) {
        Stage& s = *sp;
        if (s.eq) s.eq->reset();
        if (s.compressor) s.compressor->reset();
        if (s.echo) s.echo->reset();
        if (s.distortion) s.distortion->reset();
        if (s.chorus) s.chorus->reset();
        if (s.phaser) s.phaser->reset();
        if (s.reverb) s.reverb->reset();
        if (s.convolver) s.convolver->reset();
        std::fill(s.dry_line.begin(), s.dry_line.end(), 0.0f);
        s.hold = {};
        s.rung = 0;
        s.fallback = {};
        s.meter = dsp::Meter{};
    }
}

EffectLevel EffectChain::level(std::uint32_t effect) const {
    EffectLevel l;
    if (effect >= stages_.size()) return l;
    const Stage& s = *stages_[effect];
    l.id = effect < desc_.effects.size() ? desc_.effects[effect].id : std::string();
    l.type = s.type;
    l.peak = s.peak.load(std::memory_order_relaxed);
    l.rms = s.rms.load(std::memory_order_relaxed);
    l.reduction_db = s.reduction.load(std::memory_order_relaxed);
    l.bypass = s.shown_bypass.load(std::memory_order_relaxed);
    return l;
}

void EffectChain::convolution_times(std::uint64_t& blocks, std::uint64_t& total_ns, std::uint64_t& slowest_ns) const noexcept {
    blocks = total_ns = slowest_ns = 0;
    for (const auto& sp : stages_) {
        if (!sp->convolver) continue;
        const dsp::ConvolverTimes& t = sp->convolver->times();
        blocks += t.blocks;
        total_ns += t.total_ns;
        slowest_ns = std::max(slowest_ns, t.slowest_ns);
    }
}

}  // namespace jage::audio
