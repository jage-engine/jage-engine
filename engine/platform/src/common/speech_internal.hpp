#pragma once
// What the speech files share beside the public seam: the build's own backend and the pure helpers (tested in platform.speech).
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/adapter.hpp"
#include "jage/platform/speech_backend.hpp"

namespace jage::platform::speech::detail {

inline constexpr double kStartTimeoutSeconds = 10.0;

// The build's own backend (speech_apple.mm, speech_win32.cpp, speech_android.cpp, speech_none.cpp); null with the reason where it has none.
std::unique_ptr<SystemBackend> make_builtin_backend();
[[nodiscard]] std::string_view builtin_backend_name() noexcept;   // "avfoundation", "sapi", "android", "speech-dispatcher", "none"
[[nodiscard]] std::string_view builtin_missing_reason() noexcept;  // why there is none; empty when there is one
// Runs the main thread's run loop up to `seconds` when called on it (Apple); false elsewhere.
bool main_thread_slice(double seconds);
void set_speechd_library(std::string path);  // Linux: the file the speechd backend opens, empty for libspeechd.so.2 (tests)
std::unique_ptr<SystemBackend> make_null_backend();
[[nodiscard]] CapabilityInfo text_to_speech_capability() noexcept;  // the build's backend or the reason, for the adapter

[[nodiscard]] bool thread_running() noexcept;  // the speech thread exists (tests)
void set_start_timeout(double seconds) noexcept;  // the start deadline, 10 s unless a test shortens it
void hold_thread(bool held);  // tests: while held the speech thread takes no mail, so calls queue as before a late wake; shutdown() lets go
void wait_until_idle();  // tests: returns once the speech thread waits with no mail to take, so it takes no lock until a call posts one

// Whether the loop a system's speech events arrive on stands while an utterance waits for them (manual 04, "Apple's main run loop").
class LoopWatch {
public:
    enum class State : std::uint8_t { Fine, Busy, Stands };
    std::uint64_t begin(std::uint64_t frame);     // an utterance started in this frame of the process: its number
    void end();                                   // nothing is spoken any more
    void turned(std::uint64_t utterance);         // the loop ran after that utterance started
    // Busy: the frame that spoke still runs, so nobody could have turned the loop yet; at most kPatience seconds long.
    [[nodiscard]] State check(std::uint64_t utterance, std::uint64_t frame, double seconds) const;
    static constexpr double kPatience = 30.0;
private:
    mutable std::mutex mutex_;
    std::uint64_t last_ = 0, turned_ = 0, frame_ = 0;
    bool open_ = false;
};

// Mailbox and outbox lock counts, for the cost test.
struct LockCounts {
    std::atomic<std::uint64_t> mailbox{0}, outbox{0};
};
LockCounts& lock_counts() noexcept;

[[nodiscard]] std::string normalized_language(std::string_view language);  // lower case, '_' as '-'
[[nodiscard]] bool language_matches(std::string_view voice_language, std::string_view asked);
[[nodiscard]] bool same_primary_language(std::string_view a, std::string_view b);

// A forward cursor over one text that maps UTF-16 positions to UTF-8 ones and back; one pass per utterance.
class OffsetCursor {
public:
    void reset(std::string_view text) noexcept { text_ = text; byte_ = unit_ = 0; }
    std::uint32_t byte_of(std::uint32_t unit) noexcept;
    std::uint32_t unit_of(std::uint32_t byte) noexcept;
private:
    void step() noexcept;  // over one code point
    std::string_view text_;
    std::uint32_t byte_ = 0, unit_ = 0;
};

// Words as runs between ASCII blanks: byte offset and length each.
struct WordRange { std::uint32_t offset, length; };
void split_words(std::string_view text, std::vector<WordRange>& out);

// SAPI: the XML the voice speaks (the pitch prefix and the escaped text) and the map back from its positions.
struct SapiText {
    std::u16string xml;
    std::uint32_t prefix = 0;                // UTF-16 units before the text
    std::vector<std::uint32_t> source_unit;  // per UTF-16 unit of the escaped text: the UTF-16 unit of the source text
};
[[nodiscard]] SapiText sapi_text(std::string_view text, int pitch);
[[nodiscard]] std::uint32_t sapi_source_unit(const SapiText& t, std::uint32_t xml_unit) noexcept;

// speech-dispatcher's SSML: the escaped text in <speak> with <mark name="n"/> before word n.
[[nodiscard]] std::string ssml_with_marks(std::string_view text, const std::vector<WordRange>& words);

// The parameter maps: round(span * log_base(factor)) clamped to +-limit.
[[nodiscard]] int log_scale(float factor, float base, int span, int limit) noexcept;
[[nodiscard]] int sapi_rate(float rate) noexcept;    // -10 to 10
[[nodiscard]] int sapi_pitch(float pitch) noexcept;  // -10 to 10
[[nodiscard]] int sapi_volume(float volume) noexcept;  // 0 to 100
[[nodiscard]] int spd_rate(float rate) noexcept;     // -100 to 100
[[nodiscard]] int spd_pitch(float pitch) noexcept;
[[nodiscard]] int spd_volume(float volume) noexcept;

// Android (speech_android.cpp): JageSpeech's listener entries, read on the speech thread; pure so every platform tests them.
enum class AndroidKind : std::int64_t { Ready = 1, InitFailed, Start, Range, Done, Stopped, Error, Closed };
struct AndroidEntry { std::int64_t kind = 0, key = 0, a = 0, b = 0; };
// The utterance in flight as the system speaks it; key 0 while it is paused or after it ended.
struct AndroidFlight {
    UtteranceId id = 0;
    std::int64_t key = 0;      // the system utterance that speaks it now
    std::uint32_t from16 = 0;  // where that system utterance starts in the text, UTF-16
    std::uint32_t word16 = 0;  // the start of the last reported word in the text, UTF-16: where a resume starts
};
struct AndroidReport {
    enum class Kind : std::uint8_t { None, Started, Word, Finished, Stopped, Failed } kind = Kind::None;
    std::uint32_t offset16 = 0, length16 = 0;  // Word, in the whole text
    Failure failure = Failure::None;
    std::string reason;
};
// The report an entry makes for the flight; None for another key, a stale one or a service entry.
[[nodiscard]] AndroidReport android_translate(AndroidFlight& f, const AndroidEntry& e);
[[nodiscard]] Failure android_failure(std::int64_t code, std::string& name);  // TextToSpeech.ERROR_* and the constant's name
[[nodiscard]] VoiceQuality android_quality(std::int64_t quality) noexcept;     // Voice.QUALITY_*, 100 to 500
void android_voices(std::string_view lines, std::vector<Voice>& out);         // JageSpeech.voices(); a malformed line is skipped

}  // namespace jage::platform::speech::detail
