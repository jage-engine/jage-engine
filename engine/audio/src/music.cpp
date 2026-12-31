// The music system: tracks of layered stems started on one mixer frame, crossfades and stem fades, transitions on a beat, a bar or a marker,
// stingers, events ahead of the sound, playlists.
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <span>
#include <utility>

#include "director.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/saturate.hpp"

namespace jage::audio {
namespace {
float advance(float value, float target, float speed, double dt) noexcept {
    if (speed <= 0) return target;
    const float step = speed * static_cast<float>(dt);
    return std::fabs(target - value) <= step ? target : value + (target > value ? step : -step);
}
constexpr double kUnknown = std::numeric_limits<double>::quiet_NaN();
constexpr std::size_t kMaxEvents = 256, kMaxStingers = 32;
}  // namespace

struct StemVoice {
    Stem stem;
    int slot = -1;
    float fade = 1, target = 1, speed = 0, gain = 0;
    VoiceCurve curve = VoiceCurve::none();
};

struct Instance {
    TrackId track = 0;
    float fade = 0, target = 0, speed = 0;
    double head = -1;  // the stems' playhead while no output runs them, -1: none was lifted
    std::vector<StemVoice> stems;
    // frames of the music's clock (Engine::Impl::ran)
    double origin = kUnknown;            // the clip's first frame; unknown until a stem has a voice
    std::uint64_t rises = 0, risen = 0;  // a transition's fade-in
    std::uint64_t until = 0;             // a transition took its place: it is silent and goes at this frame; 0: it stays
    double told = 0;                     // its events before this second of its music, counted over the loops, are found
    bool tells = false, announced = false;
};

struct Music::State {
    std::vector<std::unique_ptr<Instance>> instances;
    Instance* current = nullptr;
    PlaylistDesc playlist{};
    bool playlist_active = false;
    std::vector<std::size_t> order;
    std::size_t entry = 0;
    double elapsed = 0, entry_length = 0;
    std::uint64_t calls = 0;     // play_playlist calls since the engine was made or reset
    std::uint64_t call = 0, pass = 0;  // the current playlist's call and its next pass
    TrackId waiting = 0;   // a track asked for while a stem's clip still derives: it starts, all stems together, once every one is made
    float waiting_fade = 0;
    struct Pending {
        bool active = false, scheduled = false;  // scheduled: the mixer has its starts and fades
        TrackId track = 0;
        MusicTransition how;
        Instance* next = nullptr;
        std::uint64_t at = 0;
        std::uint32_t fall = 0;                  // frames the old track fades over
        double origin = kUnknown;                // the playing track's when it was placed
    } pending;
    struct Stinger {
        MusicStinger what;
        int slot = -1;
        std::uint32_t generation = 0;
        double head = -1;                        // where it was when its output went
    };
    std::vector<Stinger> stingers;
    std::function<void(const MusicEvent&)> handler;
    bool queueing = false;
    std::vector<MusicEvent> queue, found;

    [[nodiscard]] bool listened() const noexcept { return handler != nullptr || queueing; }
    void settle(Engine::Impl& e, std::uint64_t now);
    [[nodiscard]] bool schedule(Engine::Impl& e);
    void withdraw(Engine::Impl& e);
    void follow(Engine::Impl& e);
    [[nodiscard]] bool place(Engine::Impl& e, MusicSync sync, std::string_view marker, std::uint64_t earliest, std::uint64_t& at);
    [[nodiscard]] bool play_stinger(Engine::Impl& e, Stinger& s);
    void forget(const Instance* i) { std::erase_if(instances, [i](const std::unique_ptr<Instance>& x) { return x.get() == i; }); }
    void find_events(Engine::Impl& e, Instance& i, std::uint64_t end);
    void tell(Engine::Impl& e);

    [[nodiscard]] const StemVoice* find(std::string_view id) const noexcept {
        if (current == nullptr) return nullptr;
        for (const StemVoice& s : current->stems) if (s.stem.id == id) return &s;
        return nullptr;
    }

    void shuffle_order() {
        std::iota(order.begin(), order.end(), std::size_t{0});
        core::Rng r = core::Rng::stream(kRollSeed, kPlaylistStream, call, pass++);
        core::shuffle(std::span<std::size_t>(order), r);
    }
    [[nodiscard]] StemVoice* find(std::string_view id) noexcept { return const_cast<StemVoice*>(static_cast<const State*>(this)->find(id)); }
};

Music::Music(Engine::Impl& e) : e_(e), s_(std::make_unique<State>()) {}
Music::~Music() = default;

float Music::crossfade_weight(float progress) noexcept { return std::sin(std::clamp(progress, 0.0f, 1.0f) * 3.14159265358979f * 0.5f); }

namespace {
// what the mixer gets for one stem: 2D, the stem's own share; the bus graph adds the bus chain and its ducking
VoiceParams stem_params(const Engine::Impl& e, const Clip* clip, float gain) {
    VoiceParams p{};
    const std::uint32_t src = clip != nullptr ? clip->info.channels : 1;
    if (clip != nullptr && !clip->parts.empty()) p.gains[0][0] = p.gains[0][1] = p.gains[0][2] = gain;  // a bed's sides and centre, as part_params reads them
    else for (std::uint32_t o = 0; o < e.channels; ++o) {
        if (src == 1) p.gains[0][o] = o < 2 ? gain : 0.0f;
        else if (e.channels == 1) p.gains[0][o] = p.gains[1][o] = gain * 0.5f;
        else { p.gains[0][o] = o == 0 ? gain : 0.0f; p.gains[1][o] = o == 1 ? gain : 0.0f; }
    }
    p.step = clip != nullptr ? static_cast<double>(clip->info.rate) / e.rate : 1.0;
    p.shadow_hz[0] = p.shadow_hz[1] = 20000;
    return p;
}

BusId bus_named(const Engine::Impl& e, std::string_view name) {
    if (!name.empty() && name != "master")
        for (std::size_t i = 1; i < e.buses.size(); ++i) if (e.buses[i].desc.id == name) return static_cast<BusId>(i);
    return kMasterBus;
}
MusicTrackDesc* track_desc(Engine::Impl& e, TrackId track) { return track >= 1 && track <= e.tracks.size() ? &e.tracks[track - 1] : nullptr; }
BusId track_bus(const Engine::Impl& e, const MusicTrackDesc* t) { return t != nullptr ? bus_named(e, t->bus) : kMasterBus; }
std::uint64_t lead_frames(const Engine::Impl& e) { return static_cast<std::uint64_t>(e.desc.schedule_lead * e.rate); }
std::uint64_t frames_of(const Engine::Impl& e, double seconds) { return core::saturate_cast<std::uint64_t>(std::round(std::clamp(seconds, 0.0, 3600.0) * e.rate)); }
double loop_seconds(const Instance& i) { return i.stems.empty() || i.stems[0].stem.clip == nullptr ? 0.0 : clip_info(*i.stems[0].stem.clip).seconds(); }

// Takes the clips that are made by now into the track; false while one still derives.
bool clips_ready(MusicTrackDesc* t) {
    bool ready = true;
    if (t == nullptr) return true;
    for (Stem& stem : t->stems) {
        if (stem.clip == nullptr || stem.clip->pending == nullptr) continue;
        if (ClipRef made = settled_clip(stem.clip); made != nullptr) stem.clip = std::move(made);
        else if (clip_state(*stem.clip) == ClipState::Failed) stem.clip = nullptr;
        else ready = false;
    }
    return ready;
}

// The first frame of its clip as the mixer has it: a late start or a starved stream moves it.
void locate(const Engine::Impl& e, Instance& i) {
    for (const StemVoice& s : i.stems) {
        if (s.slot < 0) continue;
        if (const double o = e.slot_origin(s.slot); std::isfinite(o) && !(std::fabs(o - i.origin) <= 0.5)) i.origin = o;
        return;
    }
}

// The frame of the first such place of a located track at or after `from`, one that rounds onto it included; infinity when it has none.
double next_frame(Engine::Impl& e, const Instance& i, MusicSync sync, std::string_view marker, std::uint64_t from) {
    const MusicTrackDesc* t = track_desc(e, i.track);
    if (t == nullptr) return std::numeric_limits<double>::infinity();
    const double first = static_cast<double>(from);
    return std::max(first, std::round(i.origin + music_next(*t, sync, marker, (first - 0.5 - i.origin) / e.rate, loop_seconds(i)) * e.rate));
}

StemVoice stem_voice(Engine::Impl& e, const Stem& stem) {
    StemVoice v;
    v.stem = stem;
    v.fade = v.target = stem.start_audible ? 1.0f : 0.0f;
    v.curve = e.voice_curve(stem.volume_curve);
    return v;
}
int start_stem(Engine::Impl& e, const StemVoice& s, BusId bus, std::uint64_t start_frame, std::uint64_t at, float gain) {
    return e.start_slot(s.stem.clip, bus, true, true, start_frame, at, stem_params(e, s.stem.clip.get(), gain), now_ns(), s.curve, VoiceCurve::none(), start_frame != 0, true);
}

void apply_gain(Engine::Impl& e, Instance& inst) {
    const BusId bus = track_bus(e, track_desc(e, inst.track));
    const float chain = e.chain_authored(bus) * e.chain_user(bus) * e.chain_duck(bus);
    const float weight = Music::crossfade_weight(inst.fade);
    const std::uint64_t now = e.ran();
    const float rise = now >= inst.risen ? 1.0f : now <= inst.rises ? 0.0f : Music::crossfade_weight(static_cast<float>(now - inst.rises) / static_cast<float>(inst.risen - inst.rises));
    for (StemVoice& s : inst.stems) {
        const float own = s.fade * std::clamp(s.stem.volume, 0.0f, 1.0f) * weight;
        s.gain = own * chain * rise * e.curve_value(s.curve);
        if (s.slot >= 0) e.slot_params(s.slot, stem_params(e, s.stem.clip.get(), own));
    }
}

// Stems that got no mixer voice (no device yet, a full slot table, a clip made later) start on one mixer frame, beside those that play at
// their place; those lifted off an output go on at once. True when some did.
bool start_missing_stems(Engine::Impl& e, Instance& inst) {
    if (e.mixer == nullptr) return false;
    bool missing = false, playing = false;
    for (const StemVoice& s : inst.stems) {
        playing = playing || s.slot >= 0;
        missing = missing || (s.slot < 0 && s.stem.clip != nullptr && s.stem.clip->pending == nullptr);
    }
    if (!missing) return false;
    const bool known = std::isfinite(inst.origin);
    if (playing && !known) return false;  // on a new output, until its first block says where they are
    const double lifted = std::exchange(inst.head, -1.0);
    const std::uint64_t soon = e.ran() + lead_frames(e);
    std::uint64_t at = lifted >= 0 ? 0 : soon;
    double from = std::max(0.0, lifted);
    if (known) {
        at = std::max(soon, core::saturate_cast<std::uint64_t>(std::round(inst.origin)));
        from = std::max(0.0, (static_cast<double>(at) - inst.origin) / e.rate);
    }
    const BusId bus = track_bus(e, track_desc(e, inst.track));
    std::vector<Command> together;
    std::vector<StemVoice*> started;
    e.gathered = &together;
    for (StemVoice& s : inst.stems) {
        if (s.slot >= 0 || s.stem.clip == nullptr || s.stem.clip->pending != nullptr) continue;
        const ClipInfo& info = s.stem.clip->info;
        // the next whole frame of its clip, and as much further on the clock
        const double place = from * info.rate, whole = std::ceil(place - 1e-3);
        const std::uint64_t start = core::saturate_cast<std::uint64_t>(whole), when = at == 0 ? 0 : at + core::saturate_cast<std::uint64_t>(std::round((whole - place) * e.rate / info.rate));
        s.slot = start_stem(e, s, bus, info.frames > 0 ? start % info.frames : start, when, 0);
        if (s.slot >= 0) started.push_back(&s);
    }
    e.gathered = nullptr;
    if (started.empty() || !e.push_all(together.data(), static_cast<std::uint32_t>(together.size()))) {
        for (StemVoice* s : started) s->slot = e.give_back(s->slot, e.slots[static_cast<std::size_t>(s->slot)].parts);
        inst.head = lifted;
        return false;
    }
    if (!known && lifted < 0) inst.origin = static_cast<double>(at);
    return true;
}

void destroy(Engine::Impl& e, Instance& inst) {
    for (StemVoice& s : inst.stems) { e.stop_slot(s.slot); s.slot = -1; }
}
}  // namespace

void Music::State::settle(Engine::Impl& e, std::uint64_t now) {
    if (!pending.active || !pending.scheduled || now < pending.at) return;
    if (current != nullptr) {
        if (listened()) find_events(e, *current, pending.at);
        current->until = pending.at + pending.fall + kMaxBlock;
    }
    current = pending.next;
    pending = {};
}

// The first frame at or after `earliest` that is such a place of the track that plays then; false while that track's clock is not known.
bool Music::State::place(Engine::Impl& e, MusicSync sync, std::string_view marker, std::uint64_t earliest, std::uint64_t& at) {
    at = earliest;
    if (sync == MusicSync::Now || current == nullptr || current->stems.empty()) return true;
    locate(e, *current);
    if (!std::isfinite(current->origin)) return false;
    const Instance* i = current;
    double frame = next_frame(e, *i, sync, marker, earliest);
    if (pending.scheduled && pending.next != nullptr && !(frame < static_cast<double>(pending.at))) {
        i = pending.next;
        frame = next_frame(e, *i, sync, marker, std::max(earliest, pending.at));
    }
    if (std::isfinite(frame)) { at = static_cast<std::uint64_t>(frame); return true; }
    core::emit(core::Severity::Warning, "audio", "music track " + e.tracks[i->track - 1].id + " has no " + std::string(music_sync_name(sync)) + (marker.empty() ? "" : " " + std::string(marker)) + ": what waits for it falls at once");
    return true;
}

// Hands the waiting transition to the mixer in one piece: the new stems' starts and fade-in, the old ones' fade; false: it waits on.
bool Music::State::schedule(Engine::Impl& e) {
    const MusicTrackDesc* const desc = track_desc(e, pending.track);
    if (!clips_ready(track_desc(e, pending.track))) return false;
    if (current != nullptr)
        for (const StemVoice& s : current->stems) if (s.slot >= 0 && e.slots[static_cast<std::size_t>(s.slot)].fade_pending) return false;
    const std::uint64_t pickup = desc != nullptr ? frames_of(e, desc->offset) : 0;
    std::uint64_t at = 0;
    if (!place(e, pending.how.sync, pending.how.marker, e.ran() + lead_frames(e) + pickup, at)) return false;
    std::unique_ptr<Instance> inst;
    std::vector<Command> together;
    e.gathered = &together;
    if (desc != nullptr) {
        inst = std::make_unique<Instance>();
        inst->track = pending.track;
        inst->fade = inst->target = 1;
        inst->rises = at - pickup;
        inst->risen = inst->rises + frames_of(e, static_cast<double>(pending.how.fade_in));
        inst->origin = static_cast<double>(inst->rises);
        inst->tells = true;
        const BusId bus = track_bus(e, desc);
        for (const Stem& stem : desc->stems) {
            if (stem.clip == nullptr) continue;
            StemVoice v = stem_voice(e, stem);
            v.slot = start_stem(e, v, bus, 0, inst->rises, v.fade * std::clamp(stem.volume, 0.0f, 1.0f));
            if (inst->risen > inst->rises) e.slot_fade(v.slot, inst->rises, 0, 1, static_cast<std::uint32_t>(inst->risen - inst->rises));
            inst->stems.push_back(std::move(v));
        }
    }
    pending.fall = std::max<std::uint32_t>(kStopFade, static_cast<std::uint32_t>(frames_of(e, static_cast<double>(pending.how.fade_out))));
    if (current != nullptr) for (const StemVoice& s : current->stems) e.slot_fade(s.slot, at, -1, 0, pending.fall);
    e.gathered = nullptr;
    if (!together.empty() && !e.push_all(together.data(), static_cast<std::uint32_t>(together.size()))) {
        if (inst != nullptr)
            for (StemVoice& s : inst->stems) if (s.slot >= 0) s.slot = e.give_back(s.slot, e.slots[static_cast<std::size_t>(s.slot)].parts);
        return false;
    }
    pending.at = at;
    pending.next = inst.get();
    pending.origin = current != nullptr ? current->origin : kUnknown;
    pending.scheduled = true;
    if (inst != nullptr) instances.push_back(std::move(inst));
    return true;
}

// Takes a scheduled transition back from the mixer.
void Music::State::withdraw(Engine::Impl& e) {
    if (pending.next != nullptr) { destroy(e, *pending.next); forget(pending.next); }
    if (current != nullptr) for (const StemVoice& s : current->stems) e.slot_fade(s.slot, 0, -1, 1, kStopFade, true);
    pending.next = nullptr;
    pending.scheduled = false;
}

// A scheduled transition whose place has moved (a stream that starved) is placed again, unless its first sound is less than a lead away.
void Music::State::follow(Engine::Impl& e) {
    if (!pending.scheduled || pending.how.sync == MusicSync::Now || current == nullptr) return;
    locate(e, *current);
    if (!(std::fabs(current->origin - pending.origin) >= 1)) return;
    if (e.ran() + lead_frames(e) > (pending.next != nullptr ? pending.next->rises : pending.at)) return;
    withdraw(e);
    (void)schedule(e);
}

bool Music::transition(TrackId track, const MusicTransition& how) {
    State& st = *s_;
    if (track > e_.tracks.size()) return false;
    cancel_transition();
    st.waiting = 0;
    st.playlist_active = false;
    if (track == current()) return true;
    if (e_.mixer == nullptr) { play(track, 0); return true; }  // nothing sounds: no bar to wait for
    st.pending.active = true;
    st.pending.track = track;
    st.pending.how = how;
    (void)st.schedule(e_);
    return true;
}

void Music::cancel_transition() {
    State& st = *s_;
    st.settle(e_, e_.ran());
    if (st.pending.scheduled) st.withdraw(e_);
    st.pending = {};
}

bool Music::stinger(const MusicStinger& what) {
    State& st = *s_;
    if (what.clip == nullptr || e_.mixer == nullptr || st.stingers.size() >= kMaxStingers) return false;
    State::Stinger s;
    s.what = what;
    if (!st.play_stinger(e_, s)) return false;
    st.stingers.push_back(std::move(s));
    return true;
}

// Starts a stinger once its clip is made and its place known; false: it has nothing to play.
bool Music::State::play_stinger(Engine::Impl& e, Stinger& s) {
    if (s.what.clip->pending != nullptr) {
        if (ClipRef made = settled_clip(s.what.clip); made != nullptr) s.what.clip = std::move(made);
        else return clip_state(*s.what.clip) != ClipState::Failed;
    }
    const ClipInfo& info = s.what.clip->info;
    std::uint64_t at = 0, start = 0;
    if (s.head >= 0) {
        start = static_cast<std::uint64_t>(s.head * info.rate);
        if (start >= info.frames) return false;
    } else if (s.what.frame != 0) {
        at = e.music_mixer_frame(s.what.frame);
    } else if (!place(e, s.what.sync, s.what.marker, e.ran() + lead_frames(e), at)) {
        return true;
    }
    s.slot = e.start_slot(s.what.clip, s.what.bus.empty() && current != nullptr ? track_bus(e, track_desc(e, current->track)) : bus_named(e, s.what.bus), false, true, start, at, stem_params(e, s.what.clip.get(), std::clamp(s.what.volume, 0.0f, 1.0f)), now_ns(),
                          VoiceCurve::none(), VoiceCurve::none(), start != 0, true);
    if (s.slot >= 0) s.generation = e.slots[static_cast<std::size_t>(s.slot)].generation;
    return true;
}

MusicState Music::state() const noexcept {
    const State& st = *s_;
    MusicState r;
    const double now = static_cast<double>(e_.ran());
    r.transition = st.pending.active;
    r.next = st.pending.track;
    if (st.pending.scheduled) r.until = std::max(0.0, static_cast<double>(st.pending.at) - now) / e_.rate;
    const Instance* const i = st.current;
    if (i == nullptr) return r;
    r.track = i->track;
    const double length = loop_seconds(*i);
    if (!std::isfinite(i->origin) || !(length > 0) || r.track > e_.tracks.size()) return r;
    r.seconds = std::fmod(std::max(0.0, now - i->origin) / e_.rate, length);
    const MusicTrackDesc& t = e_.tracks[r.track - 1];
    const MusicBeat b = music_beat(t, r.seconds);
    if (b.bar == 0) return r;
    r.bar = b.bar;
    r.beat = b.beat;
    r.phase = std::clamp((r.seconds - b.seconds) / (music_seconds(t, b.bar, b.beat + 1) - b.seconds), 0.0, 1.0);
    return r;
}

void Music::on_event(std::function<void(const MusicEvent&)> handler) {
    if (!s_->listened()) for (auto& i : s_->instances) i->tells = false;
    s_->handler = std::move(handler);
}
void Music::queue_events(bool on) {
    if (!s_->listened()) for (auto& i : s_->instances) i->tells = false;
    s_->queueing = on;
    if (!on) s_->queue.clear();
}
std::vector<MusicEvent> Music::take_events() { return std::exchange(s_->queue, {}); }

// The places of a track that round onto a frame before `end` and were not found yet. They count in seconds of its music, so each comes once
// whatever moves the track on the clock.
void Music::State::find_events(Engine::Impl& e, Instance& i, std::uint64_t end) {
    const MusicTrackDesc* const t = track_desc(e, i.track);
    const double length = loop_seconds(i), now = static_cast<double>(e.ran()), rate = e.rate;
    if (t == nullptr || !(length > 0) || !std::isfinite(i.origin)) return;
    if (!i.tells) {  // heard before anyone listened: from here on
        i.tells = true;
        i.told = std::max(0.0, (now - i.origin) / rate);
        i.announced = i.announced || t->offset < i.told;
    }
    const double until = (static_cast<double>(end) - 0.5 - i.origin) / rate;
    const auto add = [&](MusicEventKind kind, double seconds, std::string_view marker) {
        const MusicBeat b = music_beat(*t, std::max(0.0, seconds - std::floor(seconds / length + 1e-9) * length));
        const double frame = std::max(0.0, std::round(i.origin + seconds * rate));
        found.push_back({kind, i.track, b.bar, b.beat, std::string(marker), e.music_frame(static_cast<std::uint64_t>(frame)), (frame - now) / rate});
    };
    if (!i.announced && t->offset < until) { i.announced = true; add(MusicEventKind::Track, t->offset, {}); }
    if (!(until > i.told)) return;
    if (!t->tempo.empty())
        for (double from = i.told;;) {
            const double at = music_next(*t, MusicSync::Beat, {}, from, length);
            if (!(at < until)) break;
            if (at >= i.told) add(MusicEventKind::Beat, at, {});
            from = at + 1e-4;
        }
    for (const MusicMarker& m : t->markers) {
        const double place = m.bar > 0 ? music_seconds(*t, m.bar, m.beat) : m.seconds;
        if (!(place >= 0 && place < length)) continue;
        for (double loop = std::max(0.0, std::floor((i.told - place) / length));; ++loop) {
            const double at = loop * length + place;
            if (!(at < until)) break;
            if (at >= i.told) add(MusicEventKind::Marker, at, m.name);
        }
    }
    i.told = until;
}

// The places of the music up to two leads ahead, in the order they sound.
void Music::State::tell(Engine::Impl& e) {
    if (!listened()) found.clear();
    if (!listened() || e.mixer == nullptr) return;
    const std::uint64_t horizon = e.ran() + 2 * lead_frames(e);
    for (const std::unique_ptr<Instance>& i : instances)
        if (i.get() == current || i.get() == pending.next) find_events(e, *i, i.get() == current && pending.scheduled ? std::min(horizon, pending.at) : horizon);
    if (found.empty()) return;
    std::stable_sort(found.begin(), found.end(), [](const MusicEvent& a, const MusicEvent& b) { return a.frame < b.frame; });
    const std::vector<MusicEvent> events = std::exchange(found, {});
    if (queueing) {
        queue.insert(queue.end(), events.begin(), events.end());
        if (queue.size() > kMaxEvents) queue.erase(queue.begin(), queue.end() - static_cast<std::ptrdiff_t>(kMaxEvents));
    }
    const auto told = handler;  // it may set another
    if (told) for (const MusicEvent& event : events) told(event);
}

void Music::play(TrackId track, float crossfade) {
    State& st = *s_;
    cancel_transition();
    st.waiting = 0;
    if (track == current()) return;
    if (!clips_ready(track_desc(e_, track))) {
        st.waiting = track;
        st.waiting_fade = crossfade;
        return;
    }
    if (track == 0)  // the stingers that wait for a place of the music go with it
        std::erase_if(st.stingers, [&](const State::Stinger& s) {
            if (std::isfinite(e_.slot_origin(s.slot))) return false;
            e_.stop_slot(s.slot);
            return true;
        });
    const float fade = std::max(0.0f, crossfade);
    // a track still fading out is faded back in instead of started twice (two copies would phase)
    Instance* revived = nullptr;
    for (auto& i : st.instances) if (track != 0 && i->track == track) revived = i.get();
    for (std::size_t k = st.instances.size(); k-- > 0;) {
        Instance& i = *st.instances[k];
        if (&i == revived) continue;
        if (fade <= 0) {
            destroy(e_, i);
            st.instances.erase(st.instances.begin() + static_cast<std::ptrdiff_t>(k));
            continue;
        }
        i.target = 0;
        i.speed = 1 / fade;
    }
    st.current = nullptr;
    const MusicTrackDesc* desc = track_desc(e_, track);
    if (desc == nullptr) return;
    if (revived == nullptr) {
        auto inst = std::make_unique<Instance>();
        inst->track = track;
        inst->fade = fade <= 0 ? 1.0f : 0.0f;
        const BusId bus = track_bus(e_, desc);
        // every stem starts on the same mixer frame: the layers share one playhead
        const std::uint64_t at = e_.ran() + lead_frames(e_);
        for (const Stem& stem : desc->stems) {
            if (stem.clip == nullptr) continue;
            StemVoice sv = stem_voice(e_, stem);
            sv.slot = start_stem(e_, sv, bus, 0, at, 0);
            if (sv.slot >= 0) inst->origin = static_cast<double>(at);
            inst->stems.push_back(std::move(sv));
        }
        inst->tells = std::isfinite(inst->origin);
        revived = inst.get();
        st.instances.push_back(std::move(inst));
    } else if (revived->until != 0) {  // a transition had ended it: back from where its fade stands
        for (const StemVoice& s : revived->stems) e_.slot_fade(s.slot, 0, -1, 1, std::max<std::uint32_t>(kStopFade, static_cast<std::uint32_t>(frames_of(e_, static_cast<double>(fade)))), true);
        revived->until = 0;
        revived->tells = false;
    }
    st.current = revived;
    revived->target = 1;
    revived->speed = fade <= 0 ? 0.0f : 1 / fade;
    if (fade <= 0) revived->fade = 1;
    apply_gain(e_, *revived);
}

void Music::stop_immediate() {
    State& st = *s_;
    for (auto& i : st.instances) destroy(e_, *i);
    for (const State::Stinger& s : st.stingers) e_.stop_slot(s.slot);
    st.instances.clear();
    st.stingers.clear();
    st.queue.clear();
    st.found.clear();
    st.pending = {};
    st.current = nullptr;
    st.playlist_active = false;
    st.waiting = 0;
}

void Music::lift(double quiet) {
    State& st = *s_;
    const std::uint64_t ran = e_.ran(), now = ran + frames_of(e_, quiet);
    st.settle(e_, now);
    // where a slot's clip would be by now, -1 before it begins
    const auto reached = [&](int slot) {
        const Engine::Impl::SlotRec& s = e_.slots[static_cast<std::size_t>(slot)];
        const bool begun = std::isfinite(e_.slot_origin(slot));
        const double missed = e_.missed(slot, true), waits = begun || s.at <= ran ? 0.0 : static_cast<double>(s.at - ran) / e_.rate;
        return begun || missed > waits ? e_.slot_seconds(slot) + missed - waits : -1.0;
    };
    // the next mixer counts from 0: a transition that has not begun is placed there anew
    if (st.pending.next != nullptr) st.forget(st.pending.next);
    st.pending.scheduled = false;
    st.pending.next = nullptr;
    std::erase_if(st.instances, [](const std::unique_ptr<Instance>& i) { return i->until != 0; });
    for (auto& i : st.instances) {
        for (const StemVoice& s : i->stems) {
            if (s.slot < 0) continue;
            // one asked for in the quiet was placed on a clock that stood
            if (quiet > 0 && !std::isfinite(e_.slot_origin(s.slot))) i->origin += static_cast<double>(e_.waited(e_.slots[static_cast<std::size_t>(s.slot)]).ran) * e_.rate / 1e9;
            i->head = std::max(e_.slot_seconds(s.slot), reached(s.slot));
            break;
        }
        for (StemVoice& s : i->stems) s.slot = -1;
        const double length = loop_seconds(*i);
        if (quiet > 0 && i.get() == st.current && st.listened()) st.find_events(e_, *i, now);
        // the stems go on in the clip's first loop: the loops they have played are taken from what was told
        if (i->head >= 0 && length > 0 && std::isfinite(i->origin)) i->told -= std::max(0.0, std::round(((static_cast<double>(now) - i->origin) / e_.rate - std::fmod(i->head, length)) / length)) * length;
        i->origin = kUnknown;
        i->rises = i->risen = 0;
    }
    for (State::Stinger& s : st.stingers) {
        if (const double head = s.slot < 0 ? -1.0 : reached(s.slot); head >= 0) s.head = head;
        s.slot = -1;
    }
    for (MusicEvent& event : st.found) event.ahead -= quiet;
}

void Music::set_stem_audible(std::string_view stem, bool audible, float fade) {
    StemVoice* s = s_->find(stem);
    if (s == nullptr) return;
    s->target = audible ? 1.0f : 0.0f;
    const float f = std::max(0.0f, fade);
    s->speed = f <= 0 ? 0.0f : 1 / f;
    if (f <= 0) {
        s->fade = s->target;
        apply_gain(e_, *s_->current);
    }
}

float Music::stem_gain(std::string_view stem) const noexcept { const StemVoice* s = s_->find(stem); return s != nullptr ? s->gain : 0.0f; }
float Music::stem_fade(std::string_view stem) const noexcept { const StemVoice* s = s_->find(stem); return s != nullptr ? s->fade : 0.0f; }
bool Music::stem_playing(std::string_view stem) const noexcept { const StemVoice* s = s_->find(stem); return s != nullptr && e_.slot_playing(s->slot); }
double Music::stem_time(std::string_view stem) const noexcept { const StemVoice* s = s_->find(stem); return s != nullptr ? e_.slot_seconds(s->slot) : 0.0; }
bool Music::stem_looping(std::string_view stem) const noexcept { return s_->find(stem) != nullptr; }
TrackId Music::current() const noexcept { return s_->current != nullptr ? s_->current->track : 0; }

bool Music::fading() const noexcept {
    const std::uint64_t now = e_.ran();
    for (const auto& i : s_->instances) {
        if (i.get() == s_->pending.next && now < i->rises) continue;
        if (i.get() != s_->current) return true;
        if (i->fade != i->target || now < i->risen) return true;
        for (const StemVoice& s : i->stems) if (s.fade != s.target) return true;
    }
    return false;
}

std::size_t Music::active_stems() const noexcept {
    std::size_t n = 0;
    for (const auto& i : s_->instances) n += i->stems.size();
    return n;
}
void Music::reset() {
    stop_immediate();
    s_->calls = 0;
    s_->handler = nullptr;
    s_->queueing = false;
    e_.music_base = 0;
}
std::size_t Music::current_stems() const noexcept { return s_->current != nullptr ? s_->current->stems.size() : 0; }

void Music::play_playlist(const PlaylistDesc& playlist) {
    State& st = *s_;
    st.call = st.calls++;
    st.pass = 0;
    st.playlist = playlist;
    st.order.resize(playlist.tracks.size());
    if (playlist.shuffle) st.shuffle_order();
    else std::iota(st.order.begin(), st.order.end(), std::size_t{0});
    st.playlist_active = !playlist.tracks.empty();
    st.entry = 0;
    st.elapsed = 0;
    if (!st.playlist_active) return;
    const TrackId t = playlist.tracks[st.order[0]];
    double longest = 0;
    if (const MusicTrackDesc* d = e_.tracks.size() >= t && t >= 1 ? &e_.tracks[t - 1] : nullptr)
        for (const Stem& s : d->stems) if (s.clip != nullptr) longest = std::max(longest, clip_info(*s.clip).seconds());
    st.entry_length = playlist.entry_seconds > 0 ? static_cast<double>(playlist.entry_seconds) : longest;
    play(t, playlist.crossfade);
}

void Music::next() {
    State& st = *s_;
    if (!st.playlist_active || st.order.empty()) return;
    ++st.entry;
    if (st.entry >= st.order.size()) {
        if (!st.playlist.repeat) { st.playlist_active = false; stop(st.playlist.crossfade); return; }
        st.entry = 0;
        if (st.playlist.shuffle) st.shuffle_order();
    }
    const TrackId t = st.playlist.tracks[st.order[st.entry]];
    double longest = 0;
    if (const MusicTrackDesc* d = e_.tracks.size() >= t && t >= 1 ? &e_.tracks[t - 1] : nullptr)
        for (const Stem& s : d->stems) if (s.clip != nullptr) longest = std::max(longest, clip_info(*s.clip).seconds());
    st.entry_length = st.playlist.entry_seconds > 0 ? static_cast<double>(st.playlist.entry_seconds) : longest;
    st.elapsed = 0;
    if (t == current()) return;
    play(t, st.playlist.crossfade);
}

bool Music::playlist_active() const noexcept { return s_->playlist_active; }

void Music::update(double dt) {
    State& st = *s_;
    if (st.waiting != 0) play(st.waiting, st.waiting_fade);
    st.settle(e_, e_.ran());
    st.follow(e_);
    if (st.pending.active && e_.mixer == nullptr) play(std::exchange(st.pending, State::Pending{}).track, 0);
    else if (st.pending.active && !st.pending.scheduled) (void)st.schedule(e_);
    for (std::size_t k = st.instances.size(); k-- > 0;) {
        Instance& i = *st.instances[k];
        i.fade = advance(i.fade, i.target, i.speed, dt);
        for (StemVoice& s : i.stems) s.fade = advance(s.fade, s.target, s.speed, dt);
        locate(e_, i);
        if (start_missing_stems(e_, i) && &i == st.current && st.pending.scheduled)
            for (const StemVoice& s : i.stems) e_.slot_fade(s.slot, st.pending.at, -1, 0, st.pending.fall);
        apply_gain(e_, i);
        if ((&i != st.current && i.fade <= 0) || (i.until != 0 && e_.ran() >= i.until)) {
            destroy(e_, i);
            st.instances.erase(st.instances.begin() + static_cast<std::ptrdiff_t>(k));
        }
    }
    std::erase_if(st.stingers, [&](State::Stinger& s) {
        if (s.slot < 0) return e_.mixer != nullptr && !st.play_stinger(e_, s);
        const Engine::Impl::SlotRec& r = e_.slots[static_cast<std::size_t>(s.slot)];
        return !r.used || r.generation != s.generation;
    });
    if (st.playlist_active) {
        st.elapsed += dt;
        if (st.entry_length > 0 && st.elapsed >= std::max(0.0, st.entry_length - static_cast<double>(st.playlist.crossfade))) next();
    }
    core::counter("audio-music", "audio", static_cast<std::int64_t>(active_stems() + st.stingers.size()));
    st.tell(e_);
}

}  // namespace jage::audio
