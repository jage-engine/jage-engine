#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// A spoken line's mouth shapes and subtitle cues from its clip and its texts, the same bytes on every machine (manual 30, "Voice-over").
namespace jage::assets {

// The fifteen mouth shapes face rigs are commonly built with.
enum class Viseme : std::uint8_t { Sil, PP, FF, TH, DD, KK, CH, SS, NN, RR, AA, E, IH, OH, OU };
inline constexpr std::size_t kVisemeCount = 15;
[[nodiscard]] std::string_view viseme_name(Viseme shape) noexcept;  // "sil", "PP", ... "ou"

struct VisemeKey { std::uint32_t at_ms = 0; Viseme shape = Viseme::Sil; std::uint8_t weight = 0; };  // holds until the next key
struct SubtitleCue { std::uint32_t start_ms = 0, end_ms = 0; std::string text; };
struct SpeechTrack {
    std::uint32_t duration_ms = 0;
    std::vector<VisemeKey> visemes;
    std::vector<SubtitleCue> cues;
};
// The shapes' weights, 0 to 1, at a moment of the clip: the keys' mean over 50 ms, so the mouth leads the sound a little.
void viseme_weights(std::span<const VisemeKey> keys, double seconds, std::span<float, kVisemeCount> out) noexcept;
// The cue shown at a moment of the clip; -1 between two cues.
[[nodiscard]] int subtitle_at(std::span<const SubtitleCue> cues, double seconds) noexcept;

// What the derivation hears of a clip: whole numbers per 10 ms of its channels' mean, and the cue markers a WAV file carries.
struct SpeechEnvelope {
    std::uint32_t duration_ms = 0;
    std::vector<std::uint16_t> level;       // RMS, 0 to 32767
    std::vector<std::uint8_t> hiss;         // the energy above about 3 kHz against the whole
    std::vector<std::uint32_t> markers_ms;  // ascending
};
[[nodiscard]] SpeechEnvelope speech_envelope(const AudioClip& clip);
// The stretches somebody speaks in, in windows of 10 ms: pauses under 150 ms belong to them.
struct SpeechSpan { std::uint32_t begin = 0, end = 0; };
[[nodiscard]] std::vector<SpeechSpan> speech_spans(const SpeechEnvelope& envelope);

// The line as it is spoken, which shapes the mouth, and as the player reads it, which the cues hold; both are often one.
struct SpeechText { std::string_view spoken, spoken_language, shown, shown_language; };
inline constexpr std::uint32_t kCueCells = 84;  // the most characters of a cue, two lines of 42; an East Asian one counts double
[[nodiscard]] SpeechTrack derive_speech_track(const SpeechEnvelope& envelope, const SpeechText& text);
[[nodiscard]] std::uint32_t speech_cells(std::string_view text);  // its characters as kCueCells counts them, without markup tags
inline constexpr std::uint32_t kSpeechVersion = 1;
// The track of a clip file: its envelope through the cache, keyed by the file's bytes.
[[nodiscard]] bool derive_speech_file(std::string_view path, const SpeechText& text, DerivationCache& cache, SpeechTrack& out, std::string& error);

[[nodiscard]] core::json::Value speech_track_json(const SpeechTrack& track);  // cues and visemes, in seconds
[[nodiscard]] std::vector<std::uint8_t> serialize_speech_track(const SpeechTrack& track);
[[nodiscard]] bool deserialize_speech_track(std::span<const std::uint8_t> bytes, SpeechTrack& out);
// A language's tracks in one file, sorted by their terms: a built game finds one by its term without a parse.
[[nodiscard]] std::vector<std::uint8_t> speech_table(const std::map<std::string, SpeechTrack, std::less<>>& tracks);
[[nodiscard]] bool find_speech_track(std::span<const std::uint8_t> table, std::string_view term, SpeechTrack& out);

}  // namespace jage::assets

JAGE_FP_STRICT_END
