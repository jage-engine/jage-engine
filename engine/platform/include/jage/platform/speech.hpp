#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// System text-to-speech (manual 04, "Text to speech"): the platform's own voices through its own audio path.
namespace jage::platform::speech {

enum class Backend : std::uint8_t { System, Null };  // System: the platform's service; Null: scripted and silent
enum class Status : std::uint8_t { Ok, NotAvailable, NotReady, InvalidText, InvalidParameter, NotSpeaking };
enum class Failure : std::uint8_t { None, UnknownVoice, UnknownLanguage, Unavailable, System };
enum class VoiceQuality : std::uint8_t { Unknown, Default, Enhanced, Premium };
enum class PauseKind : std::uint8_t { InPlace, AtWord };  // AtWord: speech continues from a word's start
enum class State : std::uint8_t { Unavailable, Starting, Ready };
[[nodiscard]] std::string_view status_name(Status s) noexcept;  // "ok", "not-available", ...
[[nodiscard]] std::string_view failure_name(Failure f) noexcept;
[[nodiscard]] std::string_view quality_name(VoiceQuality q) noexcept;
[[nodiscard]] std::string_view state_name(State s) noexcept;

struct Voice {
    std::string id;        // what Utterance::voice takes; stable across runs on one device
    std::string name;      // the system's display name
    std::string language;  // BCP 47, "de-DE"
    VoiceQuality quality = VoiceQuality::Unknown;
    bool network = false;  // the voice needs a network connection (Android)
};

inline constexpr std::size_t kMaxTextBytes = 4000;
struct Utterance {
    std::string text;        // UTF-8, not empty, at most kMaxTextBytes, spoken as plain text
    std::string language;    // BCP 47 or empty; "de" takes any "de-*" voice, "de-DE" only "de-DE"; '_' reads as '-'
    std::string voice;       // a Voice::id or empty; with a voice, language is empty or the voice's primary language
    float rate = 1.0f;       // 0.5 to 2, 1 is the system's normal rate
    float pitch = 1.0f;      // 0.5 to 2
    float volume = 1.0f;     // 0 to 1, under the system's volume
    bool interrupt = false;  // ends what speaks and what is queued with Stopped first
};
using UtteranceId = std::uint64_t;  // from 1, never reused in a process

// Per utterance: Started, then Word, Paused, Resumed in their order, then exactly one of Finished, Stopped, Failed.
// Stopped and Failed may come without Started. An utterance speak() refused has no events.
enum class EventType : std::uint8_t { Started, Word, Paused, Resumed, Finished, Stopped, Failed };
[[nodiscard]] std::string_view event_name(EventType t) noexcept;
struct Event {
    EventType type = EventType::Started;
    Failure failure = Failure::None;           // Failed
    UtteranceId id = 0;
    std::uint32_t offset = 0, length = 0;      // Word: UTF-8 bytes in Utterance::text
    std::uint32_t offset16 = 0, length16 = 0;  // Word: the same range in UTF-16 code units
    std::string reason;                        // Failed: one line
};

struct Availability {
    State state = State::Unavailable;
    bool word_events = false;
    bool warming = false;  // from prepare(language, voice) until the backend loaded that voice
    PauseKind pause = PauseKind::InPlace;
    std::string_view backend;  // "avfoundation", "android", "sapi", "speech-dispatcher", "null", "none"
    std::string reason;        // Unavailable: why, in one line
};

// One thread at a time, the consumer (the frame thread or a tool's main thread):
void select(Backend b);  // open utterances of the old backend end with Stopped; System at start
[[nodiscard]] Backend selected() noexcept;
// Starts or retries the backend and warms the voice the rule picks for `voice` or `language` (neither: the default), so the
// first utterance starts at once; an unknown one warms nothing (manual 04). speak() and voices() also start the backend.
void prepare(std::string_view language = {}, std::string_view voice = {});
[[nodiscard]] Status speak(const Utterance& u, UtteranceId* id = nullptr);
Status stop();    // every open utterance ends with Stopped; NotSpeaking when none is open
// pause() and resume() answer by the consumer's last accepted request; paused() follows the polled events.
Status pause();   // NotSpeaking when none is open or a pause is asked or polled
Status resume();  // NotSpeaking when no pause is asked or polled
[[nodiscard]] bool speaking() noexcept;  // an utterance is open: accepted, its last event not yet polled
[[nodiscard]] bool paused() noexcept;    // by the events polled so far
std::size_t poll(std::vector<Event>& out);  // appends the events since the last call, oldest first
bool poll_one(Event& out);                  // takes the oldest event; false when none
// Until poll() has an event; on Apple's main thread it turns the main run loop meanwhile, wait(0) one zero-time pass.
bool wait(double timeout_seconds);
void shutdown();  // ends speech, closes the backend, joins the speech thread; a later call starts again

// Any thread, never a system call:
struct Flags {
    State state = State::Unavailable;
    bool word_events = false, warming = false;
    PauseKind pause = PauseKind::InPlace;
};
[[nodiscard]] Flags flags() noexcept;  // no lock, no string, starts nothing; Starting before the first use of a build with a backend
[[nodiscard]] int has_voice(std::string_view language);  // a ready voice matches by match_voice: 1, none: 0, not ready: -1; starts nothing
[[nodiscard]] Availability availability();  // starts nothing: before the first use, Starting and the backend the use opens
[[nodiscard]] Status voices(std::vector<Voice>& out);  // the snapshot taken when the backend became ready; NotReady while Starting
State wait_ready(double timeout_seconds);              // for tools: until the state is not Starting and no warm-up runs
// The voice the speech thread takes for a language: local before network, then the higher quality, then list order; -1 for none.
[[nodiscard]] int match_voice(const std::vector<Voice>& voices, std::string_view language) noexcept;

// The device report of `jage play --tts-report` (manual 26): state, voices, a sentence at three rates, pause, stop, an unknown language.
// One line per check, "FAILED" in a check that failed; `between` runs on the calling thread between waits of at most 10 ms (the player turns its events).
struct Report {
    std::vector<std::string> lines;
    bool failed = false;
};
[[nodiscard]] Report device_report(void (*between)(void*) = nullptr, void* context = nullptr);

}  // namespace jage::platform::speech

namespace jage::platform::speech::null_backend {  // tests, servers, `jage tts --backend null`

enum class Mode : std::uint8_t { Immediate, Stepped };  // Immediate: Started, every word, Finished at once
struct Config {
    bool available = true;
    bool ready = true;
    std::string reason;  // why it is unavailable
    Mode mode = Mode::Immediate;
    PauseKind pause = PauseKind::InPlace;
    bool refuse_pause = false, refuse_resume = false;  // the backend answers a pause or a resume with false
    std::vector<Voice> voices;  // empty: "jage.null.en-US" (en-US) and "jage.null.de-DE" (de-DE)
};
void configure(const Config& c);  // open utterances end with Stopped when null is selected
void set_ready();
void set_unavailable(std::string_view reason);  // a start that ends badly: waiting utterances fail with Unavailable
bool step();  // Stepped: the next event of the utterance in flight; false when none or paused
bool fail_current(std::string_view reason);
struct Received {
    std::string text, voice;  // the voice as resolved
    std::string warmed;       // the voice the last prepare() warmed
    float rate = 1.0f, pitch = 1.0f, volume = 1.0f;
};
[[nodiscard]] Received last_received();

}  // namespace jage::platform::speech::null_backend

JAGE_FP_STRICT_END
