#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/assets/speech.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
// A line made of pieces: `v` a voiced tone, `s` a hiss, `p` a soft closure, `_` silence. Whole numbers only, so every machine makes the same clip.
struct Piece { char kind; int ms; };
a::AudioClip line_of(std::initializer_list<Piece> pieces, std::uint32_t rate = 16000) {
    a::AudioClip clip;
    clip.sample_rate = rate;
    clip.channels = 1;
    std::uint32_t noise = 0x12345u;
    int last = 0, at = 0;
    for (const Piece& piece : pieces)
        for (int i = 0; i < piece.ms * static_cast<int>(rate) / 1000; ++i, ++at) {
            noise = noise * 1664525u + 1013904223u;
            const int hiss = static_cast<int>(noise >> 20) - 2048, period = static_cast<int>(rate) / 160, phase = at % period;
            const int tone = (phase < period / 2 ? phase : period - phase) * 32000 / period - 8000;
            const int v = piece.kind == 'v' ? tone : piece.kind == 's' ? hiss - last : piece.kind == 'p' ? tone / 16 : 0;
            last = hiss;
            clip.samples.push_back(static_cast<float>(v) / 32768.0f);
        }
    return clip;
}
// "Das ist so." - a pause - "Oh ja!"
a::AudioClip two_sentences() {
    return line_of({{'_', 100}, {'p', 40}, {'v', 160}, {'s', 90}, {'v', 80}, {'s', 80}, {'p', 40}, {'s', 90}, {'v', 180}, {'_', 400}, {'v', 200}, {'v', 220}, {'_', 200}});
}
constexpr a::SpeechText kGerman{"Das ist so. Oh ja!", "de", "Das ist so. Oh ja!", "de"};
std::uint64_t hash_of(const a::SpeechTrack& t) {
    const std::vector<std::uint8_t> bytes = a::serialize_speech_track(t);
    return jage::core::fnv1a64(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
a::Viseme shape_at(const a::SpeechTrack& t, std::uint32_t ms) {
    a::Viseme shape = a::Viseme::Sil;
    for (const a::VisemeKey& k : t.visemes) if (k.at_ms <= ms) shape = k.shape;
    return shape;
}
void put(std::string& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(v >> (8 * i))); }
// `wav` with the sampler's cue markers at these frames, each with a label
std::vector<std::uint8_t> with_markers(std::vector<std::uint8_t> wav, std::initializer_list<std::uint32_t> frames) {
    std::string cue, labels = "adtl", chunks;
    put(cue, static_cast<std::uint32_t>(frames.size()));
    std::uint32_t id = 0;
    for (const std::uint32_t f : frames) {
        ++id;
        put(cue, id); put(cue, f); cue += "data"; put(cue, 0); put(cue, 0); put(cue, f);
        labels += "labl"; put(labels, 7); put(labels, id); labels += "ab"; labels.push_back('\0'); labels.push_back('\0');
    }
    chunks += "cue "; put(chunks, static_cast<std::uint32_t>(cue.size())); chunks += cue;
    chunks += "LIST"; put(chunks, static_cast<std::uint32_t>(labels.size())); chunks += labels;
    wav.insert(wav.end(), chunks.begin(), chunks.end());
    return wav;
}
}  // namespace

JAGE_TEST(speech, mouth_shapes_and_cues_come_from_the_clip_the_same_on_every_machine) {
    const a::SpeechEnvelope e = a::speech_envelope(two_sentences());
    const std::vector<a::SpeechSpan> spans = a::speech_spans(e);
    JAGE_CHECK(e.duration_ms == 1880 && spans.size() == 2);
    if (spans.size() != 2) return;
    JAGE_CHECK(spans[0].begin >= 10 && spans[0].begin <= 14 && spans[0].end == 86 && spans[1].begin == 126 && spans[1].end == 168);
    const a::SpeechTrack t = a::derive_speech_track(e, kGerman);
    // the three hisses stand at 300, 470 and 590 ms; vowels between them; the mouth rests in the pause and at the end
    for (const std::uint32_t ms : {340u, 510u, 630u}) JAGE_CHECK(shape_at(t, ms) == a::Viseme::SS);
    JAGE_CHECK(shape_at(t, 220) == a::Viseme::AA && shape_at(t, 420) == a::Viseme::IH && shape_at(t, 780) == a::Viseme::OH);
    JAGE_CHECK(shape_at(t, 1000) == a::Viseme::Sil && shape_at(t, 1350) == a::Viseme::OH && shape_at(t, 1620) == a::Viseme::AA && shape_at(t, 1800) == a::Viseme::Sil);
    JAGE_CHECK(t.cues.size() == 2 && t.cues[0].text == "Das ist so." && t.cues[1].text == "Oh ja!");
    if (t.cues.size() == 2) JAGE_CHECK(t.cues[0].start_ms == spans[0].begin * 10 && t.cues[0].end_ms <= t.cues[1].start_ms && t.cues[1].start_ms == 1260 && t.cues[1].end_ms == 1880);
    JAGE_CHECK(hash_of(t) == 0xe13f651b3268274fULL);
    if (hash_of(t) != 0xe13f651b3268274fULL) std::printf("    track 0x%016llx\n", static_cast<unsigned long long>(hash_of(t)));
}

JAGE_TEST(speech, a_text_in_another_language_moves_the_cues_and_not_the_mouth) {
    const a::SpeechEnvelope e = a::speech_envelope(two_sentences());
    const a::SpeechTrack spoken = a::derive_speech_track(e, kGerman);
    const a::SpeechTrack read = a::derive_speech_track(e, {kGerman.spoken, "de", "That is how it is. Oh yes!", "en"});
    JAGE_CHECK(read.cues.size() == 2 && read.cues[0].text == "That is how it is." && read.cues[1].text == "Oh yes!" && read.cues[1].start_ms == 1260);
    JAGE_CHECK(std::ranges::equal(spoken.visemes, read.visemes, [](const a::VisemeKey& x, const a::VisemeKey& y) { return x.at_ms == y.at_ms && x.shape == y.shape && x.weight == y.weight; }));
    // letters without a spelling rule: the hiss and the vowels are heard all the same
    const a::SpeechTrack heard = a::derive_speech_track(e, {"\xE3\x81\x9D\xE3\x81\x86\xE3\x81\xA7\xE3\x81\x99\xE3\x80\x82\xE3\x81\x82\xE3\x81\x82\xE3\x80\x82", "ja", "", "ja"});
    JAGE_CHECK(shape_at(heard, 350) == a::Viseme::SS && shape_at(heard, 1000) == a::Viseme::Sil && shape_at(heard, 1400) >= a::Viseme::AA && heard.cues.empty());
}

JAGE_TEST(speech, long_lines_become_cues_of_two_rows_at_a_clause) {
    a::SpeechEnvelope e;
    e.duration_ms = 9000;
    e.level.assign(900, 8000);
    e.hiss.assign(900, 0);
    const std::string text = "<b>If we do not reach</b> the station within six minutes, everybody on board will freeze, and nobody will ever know what we found.\nMove!";
    const a::SpeechTrack t = a::derive_speech_track(e, {text, "en", text, "en"});
    std::string joined;
    for (std::size_t i = 0; i < t.cues.size(); ++i) {
        JAGE_CHECK(t.cues[i].text.size() <= a::kCueCells && t.cues[i].end_ms > t.cues[i].start_ms && (i == 0 || t.cues[i].start_ms >= t.cues[i - 1].end_ms));
        joined += (i == 0 ? "" : "|") + t.cues[i].text;
    }
    JAGE_CHECK(joined == "If we do not reach the station within six minutes,|everybody on board will freeze, and nobody will ever know what we found.|Move!");
    // characters, not bytes: tags count nothing, a wide one two
    JAGE_CHECK(a::speech_cells("<b>Halt!</b>") == 5 && a::speech_cells("Дверь") == 5 && a::speech_cells("日本語") == 6 && a::speech_cells("") == 0);
}

JAGE_TEST(speech, markers_of_the_sound_file_set_the_cues) {
    const std::vector<std::uint8_t> wav = with_markers(a::encode_wav(two_sentences()), {20000, 1600, 8000});
    const std::vector<a::WavMarker> markers = a::wav_markers(wav);
    JAGE_CHECK(markers.size() == 3 && markers[0].frame == 1600 && markers[0].label == "ab" && markers[2].frame == 20000);
    a::AudioClip clip;
    std::string error;
    JAGE_CHECK(a::decode_wav(wav, clip, error) && clip.frames() == two_sentences().frames());
    a::SpeechEnvelope e = a::speech_envelope(clip);
    for (const a::WavMarker& m : markers) e.markers_ms.push_back(static_cast<std::uint32_t>(m.frame * 1000 / clip.sample_rate));
    const a::SpeechTrack t = a::derive_speech_track(e, kGerman);
    // 100 ms, 500 ms (inside the sentence, where no rule would cut) and 1250 ms
    JAGE_CHECK(t.cues.size() == 3 && t.cues[0].start_ms == 100 && t.cues[1].start_ms == 500 && t.cues[2].start_ms == 1250 && t.cues[2].text == "Oh ja!");
    for (std::size_t n = 0; n < wav.size(); n += 7) (void)a::wav_markers(std::span(wav).first(n));
}

JAGE_TEST(speech, weights_move_without_a_jump) {
    const a::SpeechTrack t = a::derive_speech_track(a::speech_envelope(two_sentences()), kGerman);
    std::array<float, a::kVisemeCount> before{}, now{};
    a::viseme_weights(t.visemes, 0, before);
    float worst = 0, most = 0;
    for (int ms = 1; ms < 1880; ++ms) {
        a::viseme_weights(t.visemes, ms * 0.001, now);
        float sum = 0;
        for (std::size_t i = 0; i < now.size(); ++i) { worst = std::max(worst, std::fabs(now[i] - before[i])); sum += now[i]; }
        most = std::max(most, sum);
        before = now;
    }
    JAGE_CHECK(worst <= 0.021f && most <= 1.0001f && most > 0.8f);
    a::viseme_weights(t.visemes, 0.51, now);
    JAGE_CHECK(std::ranges::max_element(now) - now.begin() == static_cast<std::ptrdiff_t>(a::Viseme::SS));
    a::viseme_weights({}, 1, now);
    JAGE_CHECK(std::ranges::all_of(now, [](float w) { return w == 0; }));
}

JAGE_TEST(speech, a_table_finds_a_line_by_its_term_and_refuses_a_torn_file) {
    const a::SpeechEnvelope e = a::speech_envelope(two_sentences());
    std::map<std::string, a::SpeechTrack, std::less<>> tracks;
    for (const char* term : {"npc/a", "npc/b", "npc/c"}) tracks.emplace(term, a::derive_speech_track(e, {kGerman.spoken, "de", term, "de"}));
    const std::vector<std::uint8_t> table = a::speech_table(tracks);
    for (const auto& [term, track] : tracks) {
        a::SpeechTrack found;
        JAGE_CHECK(a::find_speech_track(table, term, found) && found.cues.size() == 1 && found.cues[0].text == term && hash_of(found) == hash_of(track));
    }
    a::SpeechTrack none;
    JAGE_CHECK(!a::find_speech_track(table, "npc", none) && !a::find_speech_track(table, "npc/d", none) && !a::find_speech_track({}, "npc/a", none));
    JAGE_CHECK(!a::find_speech_track(std::span(table).first(table.size() - 1), "npc/c", none));
    for (std::size_t n = 0; n < table.size(); ++n) (void)a::find_speech_track(std::span(table).first(n), "npc/b", none);
    std::vector<std::uint8_t> torn = a::serialize_speech_track(tracks.begin()->second);
    torn[12] = 0xFF;  // the count of cues
    JAGE_CHECK(!a::deserialize_speech_track(torn, none));
}

JAGE_TEST(speech_file, a_clip_file_derives_once_and_a_new_text_does_not_decode_it_again) {
    const jage::test::TempDir scratch("speech");
    const std::string file = p::join(scratch.path(), "line.wav");
    JAGE_CHECK(p::write_file(file, with_markers(a::encode_wav(two_sentences()), {1600})));
    a::DerivationCache cache(p::join(scratch.path(), "derived"));
    a::SpeechTrack first, second, other;
    std::string error;
    JAGE_CHECK(a::derive_speech_file(file, kGerman, cache, first, error) && cache.hits() == 0);
    JAGE_CHECK(a::derive_speech_file(file, kGerman, cache, second, error) && cache.hits() == 1 && hash_of(first) == hash_of(second));
    JAGE_CHECK(a::derive_speech_file(file, {kGerman.spoken, "de", "It is.", "en"}, cache, other, error) && cache.hits() == 2 && other.cues.size() == 1 && other.cues[0].start_ms == 100);
    JAGE_CHECK(!a::derive_speech_file(p::join(scratch.path(), "none.wav"), kGerman, cache, other, error) && !error.empty());
}
