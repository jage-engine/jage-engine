#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/speech.hpp"
#include "jage/audio/audio.hpp"

namespace jage::text { class LocalizationManager; }

// Voice-over (manual 30): a line plays its clip in the player's language with timed subtitles and the speaker's mouth shapes.
namespace jage::audio {

// A line as it is spoken and read. Without a clip it is read only, for as long as its text takes.
struct SpokenLine {
    std::string term, speaker;     // the speaker as the player reads it
    std::string clip;              // an asset id or a path under assets/
    std::string language;          // the player's, whose table of a built game holds the track
    std::string spoken, spoken_language, shown, shown_language;
    std::string speaker_term{};    // the key of the speaker's name; empty: the name has none
};
// The line of a term in the current language, its clip along the language's fallbacks; false for a term without a text.
[[nodiscard]] bool spoken_line(const text::LocalizationManager& words, std::string_view term, SpokenLine& out);

struct LineOptions {
    std::string bus = "voice";     // a bus the mixer document has, else the master
    float volume = 1;
    bool positional = false;       // heard from `position`; an entity's line always is
    Vec3 position{};
    float min_distance = 2, max_distance = 30;
    std::uint64_t world = 0, entity = 0;  // the voice follows this entity of an attached world and ends with it
    std::string project;           // a tool's: the folder the clip lies in; empty: the running game's
};
using LineHandle = std::uint32_t;
enum class LineEventKind : std::uint8_t { Started = 0, Cue = 1, Ended = 2 };
struct LineEvent {
    LineEventKind kind = LineEventKind::Started;
    LineHandle line = 0;
    std::string term, speaker;
    std::string text;              // of a cue; empty when the words go
};
struct LineState {
    LineHandle line = 0;
    std::string term, speaker, language, text;  // the language it is spoken in and the cue that shows now
    std::uint64_t entity = 0;
    bool started = false;          // false while its clip or its track is made
    bool silent = false;           // no clip, or one that does not play: read only
    double seconds = 0, length = 0;
};
struct LineClock { double seconds = 0, length = 0; bool started = false, silent = false; };  // LineState's, for a call per frame and line

class VoiceOver {
public:
    explicit VoiceOver(Engine& engine);
    ~VoiceOver();
    VoiceOver(const VoiceOver&) = delete;
    VoiceOver& operator=(const VoiceOver&) = delete;

    // Starts the line once its clip and its track are ready, on a fixed clock at once. One line per speaker, the entity or else the
    // name: the one before ends. 0: a line without a clip and without words.
    LineHandle say(const SpokenLine& line, const LineOptions& options = {});
    void stop(LineHandle line);
    void stop_all();
    [[nodiscard]] bool active(LineHandle line) const noexcept;
    [[nodiscard]] LineHandle line_of(std::uint64_t entity) const noexcept;  // what the entity says now, 0: nothing
    [[nodiscard]] std::vector<LineState> lines() const;
    [[nodiscard]] bool clock(LineHandle line, LineClock& out) const noexcept;  // false: ended or unknown
    // The fifteen mouth shapes' weights (assets::Viseme) at what is heard now; false without a line that is spoken.
    [[nodiscard]] bool visemes(LineHandle line, std::span<float, assets::kVisemeCount> out) const noexcept;
    [[nodiscard]] const assets::SpeechTrack* track(LineHandle line) const noexcept JAGE_LIFETIMEBOUND;  // null while it is made

    // Starts, cues and ends since the last call while queue_events is on; it keeps the last 256.
    void queue_events(bool on);
    [[nodiscard]] std::vector<LineEvent> take_events();

    void update(double dt);        // from Engine::frame
    void place(ecs::World& world); // the entities' lines move with them (host_frame)
    void leave(std::uint64_t world);  // the world goes: its entities fall silent
    void reset();

private:
    struct State;
    std::unique_ptr<State> s_;
};

// The line of a term in the language the game runs in, on engine(); it takes the director's lock itself. The script host names the source.
LineHandle say(std::string_view term, const LineOptions& options = {});
using LineSourceFn = bool (*)(std::string_view term, SpokenLine& out);
void set_line_source(LineSourceFn fn) noexcept;

[[nodiscard]] core::json::Value line_event_value(const LineEvent& event);
[[nodiscard]] core::json::Value lines_value(const VoiceOver& voices);  // `jage audio stats`, audio.stats and the script functions

// A language's tracks of a built game, one file a line is found in by its term.
[[nodiscard]] std::string speech_table_path(std::string_view language);
// Writes the tables of every enabled language of these localisation folders, named as in the project, into its cache/; the files come
// back by their path in the project, a line that has no track with its reason.
struct SpeechTables { std::vector<std::string> files, issues; std::size_t lines = 0; };
[[nodiscard]] bool write_speech_tables(std::string_view project, std::span<const std::string> localization, assets::DerivationCache& cache, SpeechTables& out, std::string& error);
// The localisation of a project folder as the game loads it, for a tool that says a line; false without a source that loads.
[[nodiscard]] bool load_project_words(std::string_view project, text::LocalizationManager& out, std::string& error);

}  // namespace jage::audio
