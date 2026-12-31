#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"

JAGE_FP_STRICT_BEGIN

// Impulse responses (manual 30, "Convolution"): the band-limited resampler, the derive into JAGEIR01 and the room generator. Every bit
// is decided by + - * / sqrt, comparisons and core::detmath, so two machines derive the same bytes.
namespace jage::assets {

// Polyphase windowed-sinc (Kaiser) resampling by the reduced ratio of the two rates, low-pass at the lower Nyquist frequency.
[[nodiscard]] bool resample_bandlimited(std::span<const float> in, std::uint32_t channels, std::uint32_t from_rate, std::uint32_t to_rate,
                                        std::vector<float>& out);

struct ImpulseResponseSettings {
    float length_seconds = 0;  // 0: the whole file, else cut with a 50 ms fade
    bool trim = false;         // cut the leading silence (below -80 dB of the peak) away
    bool normalize = true;     // equal energy between responses
};

struct ImpulseResponseInfo {
    std::uint32_t rate = 48000, channels = 0, frames = 0, lead_frames = 0;
    float gain = 1;
    float fallback_decay = 1.5f, fallback_damping = 0.5f, fallback_pre_delay = 0, fallback_size = 1, fallback_wet = 0.3f;
    std::array<float, 8> band_decay{};  // RT60 in seconds per octave band, 63 Hz to 8 kHz
};

inline constexpr std::uint32_t kImpulseResponseRate = 48000;
inline constexpr std::uint32_t kImpulseResponseVersion = 1;
inline constexpr std::size_t kImpulseResponseHeaderBytes = 84;
inline constexpr std::array<float, 8> kOctaveBandsHz{63, 125, 250, 500, 1000, 2000, 4000, 8000};

// 1, 2 or 4 interleaved channels (4: LL, LR, RL, RR) at any rate into the blob "JAGEIR01": magic, version, rate, channels, frames,
// lead frames, gain, the five fallback reverb values, the eight band decays, then float32 samples, all little endian.
[[nodiscard]] bool derive_impulse_response(std::span<const float> samples, std::uint32_t channels, std::uint32_t rate,
                                           const ImpulseResponseSettings& settings, std::vector<std::uint8_t>& blob,
                                           ImpulseResponseInfo& info, std::string& error);
[[nodiscard]] bool read_impulse_response(std::span<const std::uint8_t> blob, ImpulseResponseInfo& info, std::vector<float>& samples,
                                         std::string& error);
// RT60 per octave band by Schroeder's backward integration: T20 from the -5 and -25 dB crossings, else T10 from -5 and -15 dB, else 0.
void measure_band_decays(std::span<const float> samples, std::uint32_t channels, std::uint32_t rate, std::array<float, 8>& rt60);

// A shoebox room (`jage-room-description`): x runs from the left face to the right, y from the floor to the ceiling, z from the
// front to the back; absorption coefficients per octave band, 63 Hz to 8 kHz.
struct RoomDescription {
    enum Face : std::uint8_t { kFloor, kCeiling, kLeft, kRight, kFront, kBack, kFaces };
    std::string name, description, materials_source;
    std::array<double, 3> size{}, source{}, receiver{};
    std::array<std::array<double, 8>, kFaces> faces{};
    double receiver_spacing = 0.2, length_seconds = 2;
    std::uint64_t seed = 0;
    std::uint32_t rate = 48000;
};
// The impulse response role of an audio asset: its manifest settings' "role", else a file named *.ir.wav or *.ir.flac.
[[nodiscard]] bool impulse_response_role(const core::json::Value* settings, std::string_view relative);
// Its settings (length_seconds, trim, normalize) from the manifest entry's; a wrong value is refused with the reason.
[[nodiscard]] bool impulse_response_settings(const core::json::Value* settings, ImpulseResponseSettings& out, std::string& error);
// A source file derived into JAGEIR01 through the derivation cache, keyed over its bytes, its settings and the blob's version.
class DerivationCache;
[[nodiscard]] bool derive_impulse_response_file(DerivationCache& cache, std::string_view file, const core::json::Value* settings, core::Sha256& key, std::string& error);

[[nodiscard]] bool room_description_from_json(const core::json::Value& doc, RoomDescription& out, std::string& error);
// Eyring's reverberation time per band: 0.161 V / (-S ln(1 - mean absorption)).
[[nodiscard]] std::array<double, 8> room_eyring_seconds(const RoomDescription& room);
// Early reflections by image sources up to 80 ms, a band-filtered noise tail decaying at the Eyring time per band, two receivers;
// interleaved stereo at the description's rate, peak at 0.5.
[[nodiscard]] bool make_room_ir(const RoomDescription& room, std::vector<float>& stereo, std::string& error);

}  // namespace jage::assets

JAGE_FP_STRICT_END
