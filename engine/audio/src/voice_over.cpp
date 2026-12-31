// Voice-over lines: the clip and the track of a term, one line per speaker, cues and mouth shapes from the voice's own clock.
#include "jage/audio/voice_over.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <utility>

#include "director.hpp"
#include "jage/audio/director_lock.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/text/localization.hpp"

namespace jage::audio {
namespace {
constexpr std::size_t kMaxLineEvents = 256;

// a track that is made on the clip worker
struct TrackLoad {
    std::atomic<bool> done{false};
    bool ok = false;
    assets::SpeechTrack track;
    std::string error;
};

assets::SpeechText text_of(const SpokenLine& l) noexcept { return {l.spoken, l.spoken_language, l.shown, l.shown_language}; }

// A line nobody recorded is read: fifteen characters a second, two seconds at the least.
assets::SpeechTrack read_track(const SpokenLine& l) {
    assets::SpeechEnvelope e;
    const std::size_t windows = std::max<std::size_t>(200, std::size_t{assets::speech_cells(l.shown)} * 100 / 15);
    e.duration_ms = static_cast<std::uint32_t>(windows * 10);
    e.level.assign(windows, 0);
    e.hiss.assign(windows, 0);
    return assets::derive_speech_track(e, {{}, {}, l.shown, l.shown_language});
}

// The table of a built game for a language, held open; empty in a source project and for a language without lines.
std::shared_ptr<const platform::MappedFile> open_table(const std::string& project, std::string_view language) {
    struct Slot { std::uint64_t revision = 0; std::shared_ptr<const platform::MappedFile> file; };
    static std::mutex mutex;
    static auto* slots = new std::map<std::string, Slot, std::less<>>();
    const std::string path = platform::join(project, speech_table_path(language));
    if (platform::read_only_root(path).empty()) return nullptr;
    const std::uint64_t revision = platform::mount_revision(path);
    const std::lock_guard lock(mutex);
    const auto [it, fresh] = slots->try_emplace(path);
    if (fresh || it->second.revision != revision) {
        auto file = std::make_shared<platform::MappedFile>();
        it->second = Slot{revision, file->open(path) ? std::shared_ptr<const platform::MappedFile>(std::move(file)) : nullptr};
    }
    return it->second.file;
}

std::shared_ptr<TrackLoad> load_track(const SpokenLine& line, const std::string& project) {
    auto load = std::make_shared<TrackLoad>();
    if (const auto table = open_table(project, line.language); table != nullptr && assets::find_speech_track(table->bytes(), line.term, load->track)) {
        load->ok = true;
        load->done.store(true, std::memory_order_release);
        return load;
    }
    auto derive = [load, line, project] {
        std::string file;
        assets::DerivationCache cache(platform::join(platform::join(project, "cache"), "derived"));
        load->ok = clip_source_file(project, line.clip, file, load->error) && assets::derive_speech_file(file, text_of(line), cache, load->track, load->error);
        load->done.store(true, std::memory_order_release);
    };
    if (scripting::fixed_clock()) derive();
    else post_clip_job(std::move(derive));
    return load;
}
}  // namespace

struct VoiceOver::State {
    struct Line {
        LineHandle id = 0;
        SpokenLine what;
        LineOptions how;
        ClipRef clip;
        std::shared_ptr<TrackLoad> load;  // until the line starts
        assets::SpeechTrack track;
        VoiceHandle voice{};
        bool started = false, silent = false, unheard = false;  // unheard: the player stood too far away for a voice
        double seconds = 0;
        int cue = -1;
    };
    Engine& engine;
    std::vector<Line> lines;
    LineHandle last = 0;
    bool queueing = false;
    std::vector<LineEvent> events;

    void send(LineEventKind kind, const Line& l, std::string_view text = {}) {
        if (!queueing) return;
        if (events.size() == kMaxLineEvents) events.erase(events.begin());
        events.push_back({kind, l.id, l.what.term, l.what.speaker, std::string(text)});
    }
    [[nodiscard]] const Line* find(LineHandle id) const noexcept {
        const auto it = std::ranges::find(lines, id, &Line::id);
        return id != 0 && it != lines.end() ? &*it : nullptr;
    }
    void end(Line& l) {
        if (l.cue >= 0) send(LineEventKind::Cue, l);
        l.cue = -1;
        engine.stop(l.voice);
        send(LineEventKind::Ended, l);
    }
    // the clip and the track are there: the voice starts, or the line is read
    void start(Line& l) {
        l.started = true;
        if (l.load != nullptr && l.load->ok) l.track = std::move(l.load->track);
        if (l.clip != nullptr) {
            PlaybackParams p;
            p.bus = l.how.bus;
            p.spatial = l.how.positional ? SpatialMode::ThreeD : SpatialMode::TwoD;
            p.spatial_blend = l.how.positional ? 1.0f : 0.0f;
            p.min_distance = l.how.min_distance;
            p.max_distance = l.how.max_distance;
            p.priority = 32;
            PlayOptions o;
            o.position = l.how.position;
            o.volume_scale = l.how.volume;
            l.voice = engine.play(l.clip, p, o);
            if (l.load == nullptr || !l.load->ok) {
                l.track = read_track(l.what);
                l.track.duration_ms = static_cast<std::uint32_t>(clip_facts(*l.clip).seconds() * 1000);
            }
        }
        l.silent = l.clip == nullptr || !l.voice.valid();
        l.unheard = l.clip != nullptr && l.silent && !in_earshot(l);
        if (l.clip == nullptr) l.track = read_track(l.what);
        l.load = nullptr;
        send(LineEventKind::Started, l);
    }
    [[nodiscard]] bool in_earshot(const Line& l) const {
        const Vec3 at = engine.listener().position;
        const float x = at.x - l.how.position.x, y = at.y - l.how.position.y, z = at.z - l.how.position.z;
        return !l.how.positional || x * x + y * y + z * z <= l.how.max_distance * l.how.max_distance;
    }
};

VoiceOver::VoiceOver(Engine& engine) : s_(new State{engine, {}, 0, false, {}}) {}
VoiceOver::~VoiceOver() = default;

bool spoken_line(const text::LocalizationManager& words, std::string_view term, SpokenLine& out) {
    text::VoicedLine v;
    out = SpokenLine{};
    if (words.voice(term, v)) {
        out = {v.term, v.speaker, v.clip, std::string(words.current_language()), v.spoken, v.spoken_language, v.shown, v.shown_language};
    } else {
        text::LookupOptions options;
        options.not_found_as_empty = true;
        out.term = std::string(term);
        out.shown = words.localize(term, options);
        out.language = out.shown_language = std::string(words.current_language());
        for (const auto& source : words.sources()) if (const text::TermDefinition* d = source->term(term); d != nullptr && !d->speaker.empty()) { out.speaker = d->speaker; break; }
        if (out.shown.empty()) return false;
    }
    if (!out.speaker.empty() && words.has_term(out.speaker)) {
        out.speaker_term = out.speaker;
        out.speaker = words.localize(out.speaker);
    }
    return true;
}

LineHandle VoiceOver::say(const SpokenLine& line, const LineOptions& options) {
    State& s = *s_;
    if (line.clip.empty() && line.shown.empty()) return 0;
    // a speaker is one over a change of the language, which changes the name
    const auto speaks = [&](const SpokenLine& before) { return before.speaker == line.speaker || (before.language != line.language && !line.speaker_term.empty() && before.speaker_term == line.speaker_term); };
    for (std::size_t i = 0; i < s.lines.size(); ++i) {
        const State::Line& l = s.lines[i];
        const bool same = options.entity != 0 || l.how.entity != 0 ? l.how.entity == options.entity && l.how.world == options.world : speaks(l.what);
        if (!same) continue;
        s.end(s.lines[i]);
        s.lines.erase(s.lines.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
    State::Line l;
    l.id = s.last = s.last == 0xFFFFFFFFu ? 1 : s.last + 1;
    l.what = line;
    l.how = options;
    l.how.positional = options.positional || options.entity != 0;
    if (!line.clip.empty()) {
        std::string error;
        const std::string project = options.project.empty() ? project_folder() : options.project;
        l.clip = load_clip_ref(project, line.clip, s.engine.desc().clips, error);
        if (l.clip != nullptr) l.load = load_track(line, project);
        else core::emit(core::Severity::Warning, "audio", "voice-over " + line.term + " [" + line.spoken_language + "]: " + error + ": it is read, not heard");
    }
    s.lines.push_back(std::move(l));
    return s.last;
}

void VoiceOver::stop(LineHandle line) {
    const auto it = std::ranges::find(s_->lines, line, &State::Line::id);
    if (line == 0 || it == s_->lines.end()) return;
    s_->end(*it);
    s_->lines.erase(it);
}
void VoiceOver::stop_all() {
    for (State::Line& l : s_->lines) s_->end(l);
    s_->lines.clear();
}

bool VoiceOver::active(LineHandle line) const noexcept { return s_->find(line) != nullptr; }
LineHandle VoiceOver::line_of(std::uint64_t entity) const noexcept {
    for (const State::Line& l : s_->lines) if (entity != 0 && l.how.entity == entity) return l.id;
    return 0;
}

std::vector<LineState> VoiceOver::lines() const {
    std::vector<LineState> out;
    for (const State::Line& l : s_->lines)
        out.push_back({l.id, l.what.term, l.what.speaker, l.what.spoken_language, l.cue >= 0 ? l.track.cues[static_cast<std::size_t>(l.cue)].text : std::string(), l.how.entity, l.started, l.silent && l.started,
                       l.seconds, l.track.duration_ms * 0.001});
    return out;
}

bool VoiceOver::clock(LineHandle line, LineClock& out) const noexcept {
    const State::Line* l = s_->find(line);
    out = l != nullptr ? LineClock{l->seconds, l->track.duration_ms * 0.001, l->started, l->silent && l->started} : LineClock{};
    return l != nullptr;
}

bool VoiceOver::visemes(LineHandle line, std::span<float, assets::kVisemeCount> out) const noexcept {
    std::ranges::fill(out, 0.0f);
    const State::Line* l = s_->find(line);
    if (l == nullptr || !l->started || l->silent) return false;
    assets::viseme_weights(l->track.visemes, s_->engine.audible_seconds(l->voice), out);
    return true;
}
const assets::SpeechTrack* VoiceOver::track(LineHandle line) const noexcept JAGE_LIFETIMEBOUND {
    const State::Line* l = s_->find(line);
    return l != nullptr && l->started ? &l->track : nullptr;
}

void VoiceOver::queue_events(bool on) {
    s_->queueing = on;
    if (!on) s_->events.clear();
}
std::vector<LineEvent> VoiceOver::take_events() { return std::exchange(s_->events, {}); }

void VoiceOver::update(double dt) {
    State& s = *s_;
    core::counter("audio-lines", "audio", static_cast<std::int64_t>(s.lines.size()));
    if (s.lines.empty()) return;
    JAGE_PROFILE_ZONE("audio.lines", "audio");
    for (std::size_t i = 0; i < s.lines.size();) {
        State::Line& l = s.lines[i];
        if (!l.started) {
            if (l.clip != nullptr) {
                const ClipState state = clip_state(*l.clip);
                if (state == ClipState::Pending || (l.load != nullptr && !l.load->done.load(std::memory_order_acquire))) { ++i; continue; }
                if (ClipRef made = settled_clip(l.clip); state == ClipState::Ready && made != nullptr) l.clip = std::move(made);
                else l.clip = nullptr;
                if (l.clip == nullptr || !l.load->ok)
                    core::emit(core::Severity::Warning, "audio", "voice-over " + l.what.term + " [" + l.what.spoken_language + "]: " + (l.clip == nullptr ? "its clip does not play: it is read, not heard" : l.load->error + ": it has no mouth shapes"));
            }
            s.start(l);
        } else if (l.silent) {
            if (!s.engine.silenced()) l.seconds += dt;
        }
        bool over = l.silent && l.seconds * 1000 >= static_cast<double>(l.track.duration_ms);
        if (!l.silent) {
            over = !s.engine.active(l.voice);
            if (!over) l.seconds = s.engine.audible_seconds(l.voice);
        }
        const int cue = over || l.unheard || !s.in_earshot(l) ? -1 : assets::subtitle_at(l.track.cues, l.seconds);
        if (cue != l.cue) {
            l.cue = cue;
            s.send(LineEventKind::Cue, l, cue >= 0 ? std::string_view(l.track.cues[static_cast<std::size_t>(cue)].text) : std::string_view());
        }
        if (over) {
            s.end(l);
            s.lines.erase(s.lines.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void VoiceOver::place(ecs::World& world) {
    for (std::size_t i = s_->lines.size(); i-- > 0;) {
        State::Line& l = s_->lines[i];
        if (l.how.entity == 0 || l.how.world != world.id()) continue;
        const ecs::Entity e{static_cast<std::uint32_t>(l.how.entity), static_cast<std::uint32_t>(l.how.entity >> 32)};
        if (!world.alive(e)) {
            s_->end(l);
            s_->lines.erase(s_->lines.begin() + static_cast<std::ptrdiff_t>(i));
        } else if (const scene::LocalToWorld* at = world.get_read<scene::LocalToWorld>(e); at != nullptr) {
            l.how.position = at->position();
            s_->engine.set_position(l.voice, l.how.position);
        }
    }
}

void VoiceOver::leave(std::uint64_t world) {
    for (State::Line& l : s_->lines) if (l.how.entity != 0 && l.how.world == world) s_->end(l);
    std::erase_if(s_->lines, [world](const State::Line& l) { return l.how.entity != 0 && l.how.world == world; });
}

namespace {
std::atomic<LineSourceFn> g_line_source{nullptr};
}  // namespace
void set_line_source(LineSourceFn fn) noexcept { g_line_source.store(fn, std::memory_order_release); }
LineHandle say(std::string_view term, const LineOptions& options) {
    // the source has a lock of its own, which is never asked for under the director's
    const LineSourceFn source = g_line_source.load(std::memory_order_acquire);
    SpokenLine line;
    if (source == nullptr || !source(term, line)) {
        core::emit(core::Severity::Warning, "audio", "voice-over: the localisation has no line " + std::string(term));
        return 0;
    }
    const std::lock_guard lock(director_mutex());
    return engine().voice_over().say(line, options);
}

void VoiceOver::reset() {
    stop_all();
    s_->queueing = false;
    s_->events.clear();
}

core::json::Value line_event_value(const LineEvent& e) {
    constexpr const char* kKinds[] = {"started", "cue", "ended"};
    using core::json::Value;
    return Value(core::json::Object{{"kind", Value(kKinds[static_cast<std::size_t>(e.kind)])}, {"line", Value(static_cast<std::int64_t>(e.line))}, {"term", Value(e.term)}, {"speaker", Value(e.speaker)}, {"text", Value(e.text)}});
}

core::json::Value lines_value(const VoiceOver& voices) {
    using core::json::Value;
    core::json::Array out;
    const std::vector<LineState> lines = voices.lines();
    for (const LineState& l : lines)
        out.emplace_back(core::json::Object{{"line", Value(static_cast<std::int64_t>(l.line))}, {"term", Value(l.term)}, {"speaker", Value(l.speaker)}, {"language", Value(l.language)}, {"text", Value(l.text)}, {"started", Value(l.started)},
                                            {"silent", Value(l.silent)}, {"seconds", Value(l.seconds)}, {"length", Value(l.length)}});
    return Value(std::move(out));
}

bool load_project_words(std::string_view project, text::LocalizationManager& out, std::string& error) {
    const std::string root = platform::join(project, "localization");
    std::vector<std::string> folders;
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(root, entries))
        for (const platform::FileInfo& e : entries)
            if (e.directory && !e.link && platform::exists(platform::join(platform::join(root, e.name), "source.json"))) folders.push_back(platform::join(root, e.name));
    std::ranges::sort(folders);
    if (platform::exists(platform::join(root, "source.json"))) folders.insert(folders.begin(), root);
    if (folders.empty()) error = "the project has no localisation source";
    bool any = false;
    for (const std::string& folder : folders) {
        auto source = std::make_shared<text::LocalizationSource>();
        if (!source->load(folder, error)) continue;
        out.add_source(std::move(source));
        any = true;
    }
    return any;
}

std::string speech_table_path(std::string_view language) { return "cache/speech/" + std::string(language) + ".speech"; }

bool write_speech_tables(std::string_view project, std::span<const std::string> localization, assets::DerivationCache& cache, SpeechTables& out, std::string& error) {
    text::LocalizationManager words;
    for (const std::string& folder : localization) {
        auto source = std::make_shared<text::LocalizationSource>();
        std::string reason;
        // a source that does not load is the loader's own report
        if (source->load(platform::join(project, folder), reason)) words.add_source(std::move(source));
    }
    const std::vector<std::string> languages = words.languages();
    std::set<std::string, std::less<>> refused;  // term and clip, told once for all the languages that fall back to it
    for (const std::string& language : languages) {
        if (!words.set_language(language)) continue;
        std::map<std::string, assets::SpeechTrack, std::less<>> tracks;
        for (const auto& source : words.sources()) {
            for (const text::TermDefinition& term : source->terms) {
                SpokenLine line;
                if (term.type != text::TermType::Text || tracks.contains(term.key) || !spoken_line(words, term.key, line) || line.clip.empty()) continue;
                std::string file, reason;
                assets::SpeechTrack track;
                if (clip_source_file(project, line.clip, file, reason) && assets::derive_speech_file(file, text_of(line), cache, track, reason)) tracks.emplace(term.key, std::move(track));
                else if (refused.insert(term.key + "|" + line.clip).second) out.issues.push_back("voice " + term.key + " [" + line.spoken_language + "], " + line.clip + ": " + reason);
            }
        }
        const std::string file = speech_table_path(language), full = platform::join(project, file);
        if (tracks.empty()) {
            (void)platform::remove_file(full);
            continue;
        }
        if (!platform::create_directories(std::string(platform::parent_path(full))) || !platform::write_file(full, assets::speech_table(tracks))) {
            error = "cannot write " + full;
            return false;
        }
        out.files.push_back(file);
        out.lines += tracks.size();
    }
    return true;
}

}  // namespace jage::audio
