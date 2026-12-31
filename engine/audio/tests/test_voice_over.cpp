// Voice-over (manual chapter 30): a line's clip and track per language, one line per speaker, cues and mouth shapes on the voice's clock, the built game's tables.
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"
#include "jage/text/localization.hpp"

namespace a = jage::audio;
namespace p = jage::platform;

namespace {
// silence and a voiced tone in turn, silence first
jage::assets::AudioClip talk(std::initializer_list<int> pieces_ms) {
    jage::assets::AudioClip clip;
    clip.sample_rate = 16000;
    clip.channels = 1;
    bool loud = false;
    int at = 0;
    for (const int ms : pieces_ms) {
        for (int i = 0; i < ms * 16; ++i, ++at) {
            const int phase = at % 100;
            clip.samples.push_back(loud ? static_cast<float>((phase < 50 ? phase : 100 - phase) * 320 - 8000) / 32768.0f : 0.0f);
        }
        loud = !loud;
    }
    return clip;
}
constexpr double kEnglish = 1.6, kGerman = 2.0;

// Mara's greeting: spoken in English and German, French is read only; a line nobody recorded
struct Story {
    jage::test::TempDir dir{"voice-over"};
    std::string project = dir.path();
    jage::text::LocalizationManager words;
    a::Engine& engine = a::engine();
    bool fixed = jage::scripting::fixed_clock();
    std::vector<std::string> told;

    Story() {
        std::string error;
        for (const char* folder : {"assets/voice/en", "assets/voice/de", "localization"}) JAGE_CHECK(p::create_directories(p::join(project, folder)));
        JAGE_CHECK(p::write_file(p::join(project, "assets/voice/en/greet.wav"), jage::assets::encode_wav(talk({100, 500, 400, 400, 200}))));
        JAGE_CHECK(p::write_file(p::join(project, "assets/voice/de/greet.wav"), jage::assets::encode_wav(talk({100, 700, 400, 600, 200}))));
        JAGE_CHECK(p::write_text(p::join(project, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": []})"));
        jage::text::LocalizationSource source;
        for (const char* code : {"en", "de", "fr"}) (void)source.add_language(code);
        (void)source.define("names/mara");
        (void)source.define("greet");
        source.define("greet").speaker = "names/mara";
        (void)source.define("note");
        const auto put = [&](const char* code, const char* term, const char* text, const char* clip) {
            jage::text::TermEntry& e = source.table(code)->entry(term);
            e.value = text;
            if (*clip != 0) e.voice = {clip, jage::text::voice_text_hash(text)};
        };
        put("en", "greet", "Welcome aboard. Sit down!", "voice/en/greet.wav");
        put("de", "greet", "Willkommen an Bord. Setz dich!", "voice/de/greet.wav");
        put("fr", "greet", "Bienvenue. Prends place !", "");
        put("en", "names/mara", "Mara", "");
        put("de", "names/mara", "Mara, Pilotin", "");
        put("en", "note", "The sign says \"ДВЕРЬ ЗАПЕРТА\", so nobody goes", "");
        JAGE_CHECK(source.save(p::join(project, "localization"), error));
        JAGE_CHECK(a::load_project_words(project, words, error));
        if (engine.running()) engine.stop();
        a::EngineDesc d;
        d.device = "offline";
        JAGE_CHECK(engine.start(d, error));
        engine.reset();
        a::set_project_folder(project);
        jage::scripting::set_fixed_clock(true);
        voices().queue_events(true);
    }
    ~Story() {
        engine.reset();
        a::set_project_folder("");
        jage::scripting::set_fixed_clock(fixed);
    }
    Story(const Story&) = delete;
    Story& operator=(const Story&) = delete;

    a::VoiceOver& voices() { return engine.voice_over(); }
    a::SpokenLine line(const char* language, const char* term) {
        a::SpokenLine l;
        JAGE_CHECK(words.set_language(language) && a::spoken_line(words, term, l));
        return l;
    }
    void hear() {
        const std::vector<a::LineEvent> events = voices().take_events();
        for (const a::LineEvent& e : events) told.push_back(e.kind == a::LineEventKind::Started ? "started " + e.speaker : e.kind == a::LineEventKind::Ended ? "ended " + e.speaker : e.speaker + ": " + e.text);
    }
    // frames of 10 ms until the line ends; its seconds
    double run(a::LineHandle line) {
        int frames = 0;
        for (; frames < 1000 && voices().active(line); ++frames) { engine.frame(0.01); hear(); }
        return frames * 0.01;
    }
    // what was told, the cues that went left out
    std::string story() {
        std::string s;
        for (const std::string& t : told) if (!t.ends_with(": ")) s += (s.empty() ? "" : "|") + t;
        told.clear();
        return s;
    }
};
bool close(double x, double y, double tolerance) { return std::fabs(x - y) <= tolerance; }
std::vector<std::uint8_t> bytes_of(const jage::assets::SpeechTrack* t) { return t != nullptr ? jage::assets::serialize_speech_track(*t) : std::vector<std::uint8_t>(); }
}  // namespace

JAGE_TEST(voice_over, a_line_speaks_the_players_language_and_its_words_follow_the_voice) {
    Story s;
    const a::LineHandle english = s.voices().say(s.line("en", "greet"));
    double at = 0, second = 0;
    float mouth = 0, sum = 0;
    for (; at < 3 && s.voices().active(english); at += 0.01) {
        s.engine.frame(0.01);
        s.hear();
        float w[jage::assets::kVisemeCount];
        if (s.voices().visemes(english, w)) {
            float all = 0;
            for (const float x : w) all += x;
            sum = std::max(sum, all);
            mouth = std::max(mouth, 1 - w[0]);
        }
        if (second == 0 && !s.told.empty() && s.told.back() == "Mara: Sit down!") second = at;
    }
    const std::string told = s.story();
    std::printf("    %.2f s, the second sentence at %.2f s, the mouth opens to %.2f: %s\n", at, second, static_cast<double>(mouth), told.c_str());
    JAGE_CHECK(told == "started Mara|Mara: Welcome aboard.|Mara: Sit down!|ended Mara");
    JAGE_CHECK(close(at, kEnglish, 0.1) && close(second, 1.0, 0.1) && mouth > 0.3f && sum < 1.01f);
    const double german = s.run(s.voices().say(s.line("de", "greet")));
    JAGE_CHECK(close(german, kGerman, 0.1) && s.story() == "started Mara, Pilotin|Mara, Pilotin: Willkommen an Bord.|Mara, Pilotin: Setz dich!|ended Mara, Pilotin");
    // French has no clip: the English one speaks, the French words show
    const a::SpokenLine french = s.line("fr", "greet");
    JAGE_CHECK(french.clip == "voice/en/greet.wav" && french.spoken_language == "en" && french.shown_language == "fr");
    const a::LineHandle read = s.voices().say(french);
    s.engine.frame(0.01);
    JAGE_CHECK(s.voices().lines().size() == 1 && s.voices().lines()[0].language == "en" && !s.voices().lines()[0].silent);
    JAGE_CHECK(close(s.run(read), kEnglish, 0.1));
    s.hear();
    JAGE_CHECK(s.story() == "started Mara|Mara: Bienvenue.|Mara: Prends place !|ended Mara");
}

JAGE_TEST(voice_over, a_speaker_says_one_line_at_a_time) {
    Story s;
    const a::SpokenLine mara = s.line("en", "greet");
    a::SpokenLine other = mara;
    other.speaker = "Tom";
    const a::LineHandle first = s.voices().say(mara), second = s.voices().say(other);
    s.engine.frame(0.01);
    const a::LineHandle third = s.voices().say(mara);
    JAGE_CHECK(!s.voices().active(first) && s.voices().active(second) && s.voices().active(third) && first != third);
    s.engine.frame(0.01);
    JAGE_CHECK(s.engine.stats().voices == 2);
    s.hear();
    JAGE_CHECK(s.story() == "started Mara|started Tom|ended Mara|started Mara");
    s.voices().stop(second);
    s.voices().stop_all();
    s.hear();
    JAGE_CHECK(s.voices().lines().empty() && s.story() == "ended Tom|ended Mara" && s.voices().say({}) == 0);
}

JAGE_TEST(voice_over, a_line_nobody_recorded_is_read_for_its_length_and_stands_in_a_pause) {
    Story s;
    const a::SpokenLine note = s.line("de", "note");
    JAGE_CHECK(note.clip.empty() && jage::assets::speech_cells(note.shown) == 45 && note.shown_language == "de");
    const a::LineHandle line = s.voices().say(note);
    for (int i = 0; i < 50; ++i) s.engine.frame(0.01);
    s.engine.set_paused(true);
    for (int i = 0; i < 100; ++i) s.engine.frame(0.01);
    float w[jage::assets::kVisemeCount];
    JAGE_CHECK(s.voices().active(line) && s.voices().lines()[0].silent && close(s.voices().lines()[0].seconds, 0.5, 0.02) && !s.voices().visemes(line, w));
    s.engine.set_paused(false);
    // 45 characters at fifteen a second, half a second of them before the pause
    JAGE_CHECK(close(s.run(line), 2.5, 0.05));
    JAGE_CHECK(s.story() == "started |: " + note.shown + "|ended ");
}

JAGE_TEST(voice_over, an_entitys_line_moves_with_it_and_its_words_stay_in_earshot) {
    Story s;
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    (void)world.create<jage::scene::Transform, jage::scene::LocalToWorld, a::AudioListener>();
    const jage::ecs::Entity mara = world.create<jage::scene::Transform, jage::scene::LocalToWorld>();
    const auto stand = [&](float x) { world.get<jage::scene::LocalToWorld>(mara)->value = jage::scene::Mat4::trs({x, 0, 0}, {}, {1, 1, 1}); };
    stand(3);
    a::attach_world(world);
    a::host_frame(0.01);
    a::LineOptions o;
    o.world = world.id();
    o.entity = mara.id();
    o.position = {3, 0, 0};
    o.max_distance = 20;
    const a::LineHandle line = s.voices().say(s.line("en", "greet"), o);
    for (int i = 0; i < 30; ++i) a::host_frame(0.01);
    JAGE_CHECK(s.voices().line_of(mara.id()) == line && s.voices().lines()[0].text == "Welcome aboard.");
    stand(21);
    for (int i = 0; i < 2; ++i) a::host_frame(0.01);
    JAGE_CHECK(s.voices().active(line) && s.voices().lines()[0].text.empty());
    stand(3);
    for (int i = 0; i < 2; ++i) a::host_frame(0.01);
    JAGE_CHECK(s.voices().active(line) && s.voices().lines()[0].text == "Welcome aboard.");
    world.destroy(mara);
    for (int i = 0; i < 2; ++i) a::host_frame(0.01);
    JAGE_CHECK(!s.voices().active(line) && s.voices().line_of(mara.id()) == 0);
    const jage::ecs::Entity tom = world.create<jage::scene::Transform, jage::scene::LocalToWorld>();
    o.entity = tom.id();
    const a::LineHandle last = s.voices().say(s.line("en", "greet"), o);
    a::host_frame(0.01);
    JAGE_CHECK(s.voices().active(last));
    a::detach_world(world);
    JAGE_CHECK(!s.voices().active(last));
}

namespace {
struct BuiltTree final : p::MountedTree {
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> files;
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(r);
        if (it != files.end()) out = it->second;
        return it != files.end();
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        out = p::FileInfo{};
        out.name = std::string(p::file_name(r));
        if (const auto it = files.find(r); it != files.end()) { out.size = it->second.size(); return true; }
        out.directory = r.empty() || std::ranges::any_of(files, [&](const auto& f) { return f.first.starts_with(std::string(r) + "/"); });
        return out.directory;
    }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
};
}  // namespace

// Acceptance: the tables a build writes hold what a source run derives, and a built game reads them in place of the clip.
JAGE_TEST(voice_over, a_built_game_finds_the_track_a_source_run_derives) {
    Story s;
    std::string error;
    a::SpeechTables tables;
    jage::assets::DerivationCache cache(p::join(s.project, "cache/derived"));
    const std::vector<std::string> folders{"localization"};
    JAGE_CHECK(a::write_speech_tables(s.project, folders, cache, tables, error));
    JAGE_CHECK(tables.lines == 3 && tables.issues.empty() && tables.files == std::vector<std::string>({"cache/speech/en.speech", "cache/speech/de.speech", "cache/speech/fr.speech"}));
    for (const char* code : {"en", "de", "fr"}) {
        std::vector<std::uint8_t> table;
        jage::assets::SpeechTrack built;
        JAGE_CHECK(p::read_file(p::join(s.project, a::speech_table_path(code)), table) && jage::assets::find_speech_track(table, "greet", built) && !jage::assets::find_speech_track(table, "note", built));
        const a::LineHandle line = s.voices().say(s.line(code, "greet"));
        s.engine.frame(0.01);
        JAGE_CHECK(!bytes_of(&built).empty() && bytes_of(&built) == bytes_of(s.voices().track(line)));
    }
    // the mounted game's table names other words than the clip and its text would give
    const std::string root = p::normalize(s.dir.child("built"));
    auto tree = std::make_shared<BuiltTree>();
    JAGE_CHECK(p::read_file(p::join(s.project, "assets/voice/en/greet.wav"), tree->files["assets/voice/en/greet.wav"]));
    jage::assets::SpeechTrack track;
    track.duration_ms = 1600;
    track.cues.push_back({0, 1600, "from the table"});
    tree->files[a::speech_table_path("en")] = jage::assets::speech_table({{"greet", track}});
    p::mount(root, tree);
    a::set_project_folder(root);
    (void)s.voices().say(s.line("en", "greet"));
    s.engine.frame(0.01);
    JAGE_CHECK(s.voices().lines().size() == 1 && s.voices().lines()[0].text == "from the table" && !s.voices().lines()[0].silent);
    s.voices().stop_all();
    a::set_project_folder(s.project);
    p::unmount(root);
    // a clip that is gone is told once, whatever languages fall back to it, and the build goes on
    JAGE_CHECK(p::remove_file(p::join(s.project, "assets/voice/en/greet.wav")));
    a::SpeechTables less;
    JAGE_CHECK(a::write_speech_tables(s.project, folders, cache, less, error));
    JAGE_CHECK(less.issues.size() == 1 && less.issues[0].find("voice/en/greet.wav") != std::string::npos && less.files == std::vector<std::string>{"cache/speech/de.speech"} && !p::exists(p::join(s.project, "cache/speech/en.speech")));
}
