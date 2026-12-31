#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/audio/convolution.hpp"
#include "jage/audio/dsp.hpp"
#include "jage/audio/effects.hpp"
#include "jage/core/json.hpp"

// Effect chains (manual 30, "Effect chains"): up to eight effects on a bus (inserts before its fader) or in a zone's reverb slot
// (a send, fully wet, stereo); their documents, the chain document `jage-audio-effects` and a bus's `effects` in the mixer document.
namespace jage::audio {

inline constexpr std::uint32_t kMaxChainEffects = 8;
inline constexpr std::uint32_t kMaxEffectParams = dsp::ParamRamp::kMax;
// Parameter indices every effect has besides its own: its wet share and its bypass.
inline constexpr std::uint32_t kEffectMix = 250;
inline constexpr std::uint32_t kEffectBypass = 251;

struct EffectDesc {
    std::string id;                                 // unique in its chain
    dsp::EffectType type = dsp::EffectType::Eq;
    std::array<float, kMaxEffectParams> values{};   // by dsp::effect_params(type) index
    float mix = 1;                                  // 0 dry to 1 wet
    bool bypass = false;
    std::uint64_t ir = 0;                           // convolution: the impulse response asset
    std::string ir_path;                            // or its path under assets/
};
struct EffectChainDesc {
    std::string id;
    std::vector<EffectDesc> effects;
};

// The defaults of an effect of `type`, its id set.
[[nodiscard]] EffectDesc default_effect(dsp::EffectType type, std::string_view id);
// A parameter by name, `mix` and `bypass` included; false when the effect has no such parameter.
[[nodiscard]] bool effect_param_named(dsp::EffectType type, std::string_view name, std::uint32_t& index);
[[nodiscard]] std::string effect_param_name(dsp::EffectType type, std::uint32_t index);
[[nodiscard]] bool effect_param_switches(dsp::EffectType type, std::uint32_t index) noexcept;  // bypass and the whole ones

// One effect's entry: {"id", "type", its parameters by name (an eq's also as "bands": [{"type", "hz", "gain_db", "q"}]), "mix",
// "bypass", a convolution's "ir"}; unknown members, non-finite values and an unknown type are refused with the reason.
[[nodiscard]] bool effect_from_json(const core::json::Value& v, EffectDesc& out, std::string& error);
[[nodiscard]] core::json::Value effect_to_json(const EffectDesc& e);
// A list of entries: at most kMaxChainEffects, ids unique.
[[nodiscard]] bool effects_from_json(const core::json::Value& list, std::vector<EffectDesc>& out, std::string& error);
[[nodiscard]] core::json::Value effects_to_json(const std::vector<EffectDesc>& effects);
// The chain document: {"format": "jage-audio-effects", "version": 1, "id", "effects": [...]}.
[[nodiscard]] bool chain_from_json(const core::json::Value& doc, EffectChainDesc& out, std::string& error);
[[nodiscard]] core::json::Value chain_to_json(const EffectChainDesc& chain);

// A chain position's meters after its effect, and a compressor's gain reduction.
struct EffectLevel {
    std::string id;
    dsp::EffectType type = dsp::EffectType::Eq;
    float peak = 0, rms = 0, reduction_db = 0;
    bool bypass = false;
};

// An impulse response ready to play: its spectra (null while it loads or when it failed) and the FDN values its derive stored.
struct ImpulseResponse {
    std::shared_ptr<const dsp::IrSpectra> spectra;
    dsp::ReverbParams fallback{};
    std::uint32_t channels = 0, frames = 0, lead_frames = 0, latency_frames = 0;
    float gain = 1;
    std::array<float, 8> band_decay{};  // RT60 seconds per octave band, 63 Hz to 8 kHz
    std::size_t bytes = 0;
    double load_ms = 0;
    std::string error;
    bool unread = false;  // a file that is there did not read: a later load can succeed
};

}  // namespace jage::audio
