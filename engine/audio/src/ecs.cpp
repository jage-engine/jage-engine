// The attached worlds' audio components, read at each host frame, and the frame hook of hosts without one.
#include <algorithm>
#include <atomic>
#include <optional>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include "director.hpp"
#include "jage/animation/components.hpp"
#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/soundscape.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/water/fall.hpp"
#include "jage/core/profiler.hpp"

namespace jage::audio {
namespace {

struct SourceState {
    VoiceHandle voice{};
    std::uint32_t serial = 0;
    bool seen = false, started = false, last_playing = false;  // last_playing: the last frame's wish (playing or the wake)
    bool woken = false;         // the first enabled read happened (or a stop spent the wake before it)
    bool awake = false;         // play_on_awake started it and nothing ended that yet
    bool flag = false;          // the component's playing at the last read: a fall ends the wake
    bool warned = false;        // a start it asked for could not happen, and it said so
    bool counted = false;       // an enabled read saw it: one of the report's seen
    bool ever_started = false;
    double resume_at = -1;  // a paused source's seconds into its clip, where its next start begins
    bool effects = false;            // it had an AudioSourceEffects at the last read
    bool long_chain = false;         // more effects than apply, and that was said
    std::uint32_t effects_serial = 0;  // every read that found its effects written, added or removed
    Vec3 last{}, velocity{};
    bool has_last = false;
    bool waiting_group = false;
    std::uint64_t waiting_group_asset = 0;
    double waiting_group_elapsed = 0;
};

struct AsyncGroupLoad {
    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    bool ok = false;
    SoundGroupDesc desc;
    std::string error;
};

struct AsyncChainLoad {
    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    bool ok = false;
    EffectChainDesc desc;
    std::string path;
    std::string error;
};

// A one-shot of a source (PlayOneShot, PlayDelayed): placed and started by the world's next read, then it follows its entity.
struct Shot {
    std::uint64_t entity = 0;
    VoiceHandle voice{};
    std::uint32_t effects_serial = 0;  // of its source, when the voice got its effects last
};

// A column's change version a chunk had at the last read, and the read that saw the chunk last.
struct ChunkSeen {
    std::uint32_t version = 0;
    std::uint32_t read = 0;
};

struct WorldAudio {
    explicit WorldAudio(ecs::World& w) : world(w), soundscape(w), origin(w) {}
    ecs::World& world;
    Soundscape soundscape;
    float preview_hour = -1;
    scene::OriginWatch origin;  // a floating origin's move maps the kept positions, so it reads as no motion
    std::string project;
    std::shared_ptr<const platform::ResolvedRoot> project_root;  // the project's, when the host holds one
    std::unique_ptr<ecs::Query> sources, listeners, zones, occluders, probes, rooms, portals;
    std::unordered_map<std::uint64_t, SourceState> states;
    std::unordered_map<std::uint64_t, ClipRef> clips;
    std::unordered_map<std::uint64_t, GroupId> groups;
    std::unordered_map<std::uint64_t, std::uint32_t> chains;  // a zone's effect chain asset to its ChainId
    std::unordered_map<std::uint64_t, std::shared_ptr<AsyncGroupLoad>> pending_groups;
    std::unordered_map<std::uint64_t, std::shared_ptr<AsyncChainLoad>> pending_chains;
    std::uint64_t listener = 0;  // the entity heard last tick and where it was: the listener's velocity
    bool posing = false;
    Vec3 listener_at{};
    std::unordered_set<std::uint64_t> unknown_buses;  // bus names a source named that do not exist, warned once each
    std::uint64_t seen = 0, started = 0, never = 0;   // the report's counts of source states; never: those gone unstarted
    std::vector<std::uint64_t> never_started;         // the first eight of them
    std::vector<Shot> shots;                          // reserved to the pool's size at attach: every shot holds a pool voice
    std::vector<ZoneState> zone_scratch;              // kept between frames
    std::vector<PortalState> portal_scratch;          // kept between frames
    std::vector<OccluderBox> box_scratch;             // kept between frames
    std::unordered_map<std::uint64_t, ChunkSeen> source_versions, effect_versions;  // AudioSource's and AudioSourceEffects', by chunk serial
    std::vector<EffectDesc> effect_scratch;           // kept between frames
    std::uint32_t reads = 0, read_tick = 0;           // reads so far and the world tick of the last
    bool fade_in_first = false;                       // fade in initial voices over kStopFade after a world switch
};

constexpr std::size_t kNeverListed = 8;

std::string source_name(const ecs::World& world, std::uint64_t entity) {
    if (const auto* n = world.get_read<scene::EntityName>(ecs::Entity{static_cast<std::uint32_t>(entity), static_cast<std::uint32_t>(entity >> 32)}); n != nullptr && n->name.hash != 0)
        return std::string(schema::intern_text(n->name));
    char id[24];
    std::snprintf(id, sizeof id, "%016" PRIx64, entity);
    return id;
}

// A bus a source names that does not exist, warned once per name per world: the voice plays on master.
void check_bus(WorldAudio& w, std::uint64_t entity, const AudioSource& s) {
    if (s.bus.hash == 0 || engine().find_bus(schema::intern_text(s.bus)) != 0xFFFFFFFFu || !w.unknown_buses.insert(s.bus.hash).second) return;
    core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(w.world, entity) + ": bus " + std::string(schema::intern_text(s.bus)) + " does not exist; it plays on master");
}

// A source's state left: one that never started joins the report's list.
void forget(WorldAudio& w, std::uint64_t entity, const SourceState& st) {
    engine().stop(st.voice);
    if (!st.counted || st.ever_started) return;
    ++w.never;
    if (w.never_started.size() < kNeverListed) w.never_started.push_back(entity);
}

std::vector<std::unique_ptr<WorldAudio>>& worlds() {
    static auto* w = new std::vector<std::unique_ptr<WorldAudio>>();
    return *w;
}
bool g_detached_world = false;  // under director_mutex(): a previously heard world detached, so the next switch fades in
std::optional<Listener> g_listener_override;  // under director_mutex()

Vec3 position_of(const scene::LocalToWorld* l) noexcept { return l != nullptr ? l->position() : Vec3{}; }

Quat rotation_of(const scene::LocalToWorld& l) noexcept {
    // the rotation of the world matrix's normalised basis
    const float* m = l.value.m;
    auto len = [](float x, float y, float z) { const float n = std::sqrt(x * x + y * y + z * z); return n > 1e-8f ? n : 1.0f; };
    const float sx = len(m[0], m[1], m[2]), sy = len(m[4], m[5], m[6]), sz = len(m[8], m[9], m[10]);
    const float r00 = m[0] / sx, r10 = m[1] / sx, r20 = m[2] / sx, r01 = m[4] / sy, r11 = m[5] / sy, r21 = m[6] / sy, r02 = m[8] / sz, r12 = m[9] / sz, r22 = m[10] / sz;
    Quat q;
    const float trace = r00 + r11 + r22;
    if (trace > 0) {
        const float s = std::sqrt(trace + 1) * 2;
        q = {(r21 - r12) / s, (r02 - r20) / s, (r10 - r01) / s, 0.25f * s};
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1 + r00 - r11 - r22) * 2;
        q = {0.25f * s, (r01 + r10) / s, (r02 + r20) / s, (r21 - r12) / s};
    } else if (r11 > r22) {
        const float s = std::sqrt(1 + r11 - r00 - r22) * 2;
        q = {(r01 + r10) / s, 0.25f * s, (r12 + r21) / s, (r02 - r20) / s};
    } else {
        const float s = std::sqrt(1 + r22 - r00 - r11) * 2;
        q = {(r02 + r20) / s, (r12 + r21) / s, 0.25f * s, (r10 - r01) / s};
    }
    return q;
}

PlaybackParams params_of(const AudioSource& s) {
    PlaybackParams p;
    p.bus = std::string(schema::intern_text(s.bus));
    p.loop = s.loop;
    p.spatial = s.spatial_blend > 0 ? SpatialMode::ThreeD : SpatialMode::TwoD;
    p.spatial_blend = s.spatial_blend;
    p.priority = s.priority;
    p.min_distance = s.min_distance;
    p.max_distance = s.max_distance;
    p.rolloff = static_cast<Rolloff>(s.rolloff);
    p.doppler = s.doppler_level;
    p.spread = s.spread;
    p.stereo_pan = s.stereo_pan;
    p.reverb_send = s.reverb_send;
    p.occludable = s.occludable;
    p.ignore_pause = s.ignore_listener_pause;
    return p;
}

// A clip made in code by its runtime id (never cached: SetData gives the id new data), else the project asset, loaded off-frame once per world
ClipRef clip_for(WorldAudio& w, std::uint64_t asset) {
    if (asset == 0) return nullptr;
    if (ClipRef made = runtime_clip(asset)) return made;
    if (const auto it = w.clips.find(asset); it != w.clips.end()) {
        if (it->second != nullptr && it->second->pending != nullptr) {
            if (ClipRef settled = settled_clip(it->second); settled != nullptr) it->second = std::move(settled);
            else if (clip_state(*it->second) == ClipState::Failed) return nullptr;
        }
        return it->second;
    }
    const std::string proj = w.project.empty() ? project_folder() : w.project;
    ClipRef c = load_clip_asset_async(proj, asset, engine().desc().clips);
    if (c == nullptr)
        core::emit(core::Severity::Warning, "audio", "AudioSource clip " + assets::AssetId{asset}.str() + ": no project bound (or a clip made in code that was released or belongs to another run)");
    else const_cast<Clip&>(*c).info.asset = asset;
    w.clips[asset] = c;
    return c;
}

bool collider_depth(void* user, std::uint64_t entity, Vec3 point, float& depth) {
    return physics::point_depth(*static_cast<ecs::World*>(user), ecs::Entity::from_id(entity), point, depth);
}

dsp::ReverbParams zone_reverb(const AudioZone& a) noexcept {
    if (a.reverb != ReverbPreset::User) return reverb_preset(a.reverb);
    return dsp::ReverbParams{a.decay, std::pow(10.0f, a.wet_db / 20.0f), a.damping, a.pre_delay, 1};
}

void drain_pending_chains(WorldAudio& w) {
    for (auto it = w.pending_chains.begin(); it != w.pending_chains.end();) {
        const std::shared_ptr<AsyncChainLoad>& load = it->second;
        bool done = false, ok = false;
        EffectChainDesc desc;
        std::string path, error;
        {
            const std::lock_guard lock(load->mutex);
            done = load->done;
            if (done) { ok = load->ok; desc = std::move(load->desc); path = std::move(load->path); error = std::move(load->error); }
        }
        if (!done) { ++it; continue; }
        std::uint32_t id = 0;
        if (ok) id = engine().define_chain(desc);
        if (id == 0 && !path.empty())
            core::emit(core::Severity::Warning, "audio", "effect chain assets/" + path + ": " + error + "; the zone runs its preset");
        w.chains.emplace(it->first, id);
        it = w.pending_chains.erase(it);
    }
}

void drain_pending_groups(WorldAudio& w) {
    for (auto it = w.pending_groups.begin(); it != w.pending_groups.end();) {
        const std::shared_ptr<AsyncGroupLoad>& load = it->second;
        bool done = false, ok = false;
        SoundGroupDesc desc;
        std::string error;
        {
            const std::lock_guard lock(load->mutex);
            done = load->done;
            if (done) { ok = load->ok; desc = std::move(load->desc); error = std::move(load->error); }
        }
        if (!done) { ++it; continue; }
        GroupId id = 0;
        if (ok) id = engine().define_group(desc);
        else core::emit(core::Severity::Warning, "audio", "AudioSource group " + std::to_string(it->first) + ": " + (error.empty() ? "the document did not load" : error));
        w.groups[it->first] = id;
        it = w.pending_groups.erase(it);
    }
}

// the effect chain document a zone names, loaded off-frame and defined once per world
std::uint32_t chain_for(WorldAudio& w, std::uint64_t asset, bool sync_wait = false) {
    if (asset == 0) return 0;
    if (const auto it = w.chains.find(asset); it != w.chains.end()) return it->second;
    const std::string proj = w.project.empty() ? project_folder() : w.project;
    if (proj.empty()) { w.chains.emplace(asset, 0); return 0; }
    EffectChainDesc prewarmed;
    if (find_prewarmed_chain(proj, asset, prewarmed)) {
        const std::uint32_t id = engine().define_chain(prewarmed);
        w.chains.emplace(asset, id);
        return id;
    }
    auto it = w.pending_chains.find(asset);
    if (it == w.pending_chains.end()) {
        auto load = std::make_shared<AsyncChainLoad>();
        it = w.pending_chains.emplace(asset, load).first;
        post_clip_job([load, proj, asset] {
            std::string error, manifest_path, path, file, text;
            assets::Manifest manifest;
            EffectChainDesc desc;
            bool ok = false;
            if (project_manifest_file(proj, manifest_path, error) && manifest.load(manifest_path)) {
                if (const assets::ManifestEntry* me = manifest.find(assets::AssetId{asset})) {
                    path = me->path;
                    core::json::Value doc;
                    core::json::ParseError pe;
                    if (!project_asset_file(proj, me->path, file, error)) {
                    } else if (!platform::read_text(file, text) || !core::json::parse(text, doc, pe)) error = "does not read";
                    else if (chain_from_json(doc, desc, error)) {
                        if (desc.id.empty()) desc.id = me->path;
                        ok = true;
                    }
                }
            }
            const std::lock_guard lock(load->mutex);
            load->ok = ok;
            load->desc = std::move(desc);
            load->path = std::move(path);
            load->error = std::move(error);
            load->done = true;
            load->finished.notify_all();
        });
    }
    if (sync_wait || scripting::fixed_clock()) {
        const std::shared_ptr<AsyncChainLoad> load = it->second;
        {
            const core::LoadWait held("audio effect chain", assets::AssetId{asset}.str());
            std::unique_lock lock(load->mutex);
            load->finished.wait(lock, [&] { return load->done; });
        }
        drain_pending_chains(w);
        if (const auto ready = w.chains.find(asset); ready != w.chains.end()) return ready->second;
    }
    return 0;
}

enum class GroupLookup : std::uint8_t { Missing, Ready, Pending };

// the group document an AudioSource or AudioZone names, loaded off-frame and defined once per world
GroupLookup group_for(WorldAudio& w, std::uint64_t asset, GroupId& out, bool sync_wait = false) {
    out = 0;
    if (asset == 0) return GroupLookup::Missing;
    if (const auto it = w.groups.find(asset); it != w.groups.end()) {
        out = it->second;
        return out != 0 ? GroupLookup::Ready : GroupLookup::Missing;
    }
    const std::string proj = w.project.empty() ? project_folder() : w.project;
    if (proj.empty()) {
        core::emit(core::Severity::Warning, "audio", "AudioSource group " + std::to_string(asset) + ": no project bound");
        w.groups[asset] = 0;
        return GroupLookup::Missing;
    }
    SoundGroupDesc prewarmed;
    if (find_prewarmed_group(proj, asset, prewarmed)) {
        out = engine().define_group(prewarmed);
        w.groups[asset] = out;
        return out != 0 ? GroupLookup::Ready : GroupLookup::Missing;
    }
    auto it = w.pending_groups.find(asset);
    if (it == w.pending_groups.end()) {
        auto load = std::make_shared<AsyncGroupLoad>();
        it = w.pending_groups.emplace(asset, load).first;
        const ClipPolicy policy = engine().desc().clips;
        post_clip_job([load, proj, asset, policy] {
            std::string error, path, manifest_path;
            assets::Manifest manifest;
            if (project_manifest_file(proj, manifest_path, error) && manifest.load(manifest_path)) {
                std::vector<std::string> taken;
                if (std::string refused; !platform::read_only_root(manifest_path).empty() && !assets::add_manifest_parts(platform::parent_path(manifest_path), manifest, taken, refused)) core::emit(core::Severity::Error, "audio", refused);
                if (const assets::ManifestEntry* e = manifest.find(assets::AssetId{asset})) (void)project_asset_file(proj, e->path, path, error);
            }
            std::string text;
            core::json::Value doc;
            core::json::ParseError pe;
            SoundGroupDesc g;
            const bool ok = !path.empty() && platform::read_text(path, text) && core::json::parse(text, doc, pe) && group_from_json(doc, proj, policy, g, error);
            const std::lock_guard lock(load->mutex);
            load->ok = ok;
            load->desc = std::move(g);
            load->error = std::move(error);
            load->done = true;
            load->finished.notify_all();
        });
    }
    if (sync_wait || scripting::fixed_clock()) {
        const std::shared_ptr<AsyncGroupLoad> load = it->second;
        {
            const core::LoadWait held("audio sound group", assets::AssetId{asset}.str());
            std::unique_lock lock(load->mutex);
            load->finished.wait(lock, [&] { return load->done; });
        }
        drain_pending_groups(w);
        if (const auto ready = w.groups.find(asset); ready != w.groups.end()) {
            out = ready->second;
            return out != 0 ? GroupLookup::Ready : GroupLookup::Missing;
        }
        return GroupLookup::Missing;
    }
    return GroupLookup::Pending;
}

// The chunk's column was written since the last read; a write at that read's tick may have come after it.
bool column_changed(const WorldAudio& w, std::unordered_map<std::uint64_t, ChunkSeen>& versions, const ecs::ChunkView& v, ecs::TypeId type, std::uint32_t previous_tick) {
    const std::uint32_t version = v.change_version(type);
    ChunkSeen& seen = versions[v.chunk_serial()];
    const bool changed = seen.read == 0 || seen.version != version || version == previous_tick;
    seen.version = version;
    seen.read = w.reads;
    return changed;
}

// The one-shots: a held one is placed at its entity and started, a playing one follows it; one whose entity went finishes in place.
void update_shots(WorldAudio& w) {
    Engine& e = engine();
    std::size_t kept = 0;
    for (std::size_t k = 0; k < w.shots.size(); ++k) {
        Shot sh = w.shots[k];
        if (!e.active(sh.voice)) continue;
        const auto it = w.states.find(sh.entity);
        const bool here = it != w.states.end() && it->second.seen && it->second.has_last;
        if (here) e.set_position(sh.voice, it->second.last, it->second.velocity);
        if (here && sh.effects_serial != it->second.effects_serial) {
            sh.effects_serial = it->second.effects_serial;
            w.effect_scratch.clear();
            if (const auto* fx = w.world.get_read<AudioSourceEffects>(ecs::Entity::from_id(sh.entity))) source_effects(*fx, w.effect_scratch);
            (void)e.set_effects(sh.voice, w.effect_scratch);
        }
        if (!e.start_held(sh.voice) || !here) continue;
        w.shots[kept++] = sh;
    }
    w.shots.resize(kept);
}

// Where a source whose river's falls sound is heard from, its gain there (manual 37, "Waterfalls"); its own place without a fall.
Vec3 place_at_fall(WorldAudio& w, ecs::Entity river, Vec3 own, std::optional<Vec3>& ear, float& gain) {
    if (!ear) {
        Vec3 at{};
        if (g_listener_override) at = g_listener_override->position;
        else (void)world_listener(w.world, at);
        ear = at;
    }
    water::FallPlace place;
    if (!water::fall_place(w.world, river, *ear, place)) return own;
    gain = place.loudness;
    return place.position;
}

// A source starts on a rising playing flag or play serial, stops when it falls; nothing is written back (world hashes stay the game's).
void update_sources(WorldAudio& w, double dt) {
    Engine& e = engine();
    drain_pending_groups(w);
    for (auto& [id, st] : w.states) st.seen = false;
    std::optional<Vec3> ear;  // the listener, read for the first source at a fall
    const float inv = static_cast<float>(1.0 / std::max(dt, 1e-4));
    const std::uint32_t previous_tick = w.read_tick;
    ++w.reads;
    w.read_tick = w.world.tick();
    for (ecs::ChunkView& v : w.sources->chunks()) {
        const auto entities = v.entities();
        const auto sources = v.get_read<AudioSource>();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        const bool changed = column_changed(w, w.source_versions, v, ecs::type_id<AudioSource>(), previous_tick);
        const auto* effects = static_cast<const AudioSourceEffects*>(v.column_read(ecs::type_id<AudioSourceEffects>()));
        const auto* falls = static_cast<const water::WaterFall*>(v.column_read(ecs::type_id<water::WaterFall>()));
        const bool effects_changed = effects != nullptr && column_changed(w, w.effect_versions, v, ecs::type_id<AudioSourceEffects>(), previous_tick);
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;  // unseen: a state it had goes in the sweep below
            const AudioSource& s = sources[i];
            SourceState& st = w.states[entities[i].id()];
            st.seen = true;
            // the wake: play_on_awake with something to play at the first enabled read; a stop, a pause or a fall of playing ends it
            if (!st.counted) {
                st.counted = true;
                ++w.seen;
            }
            if (!st.woken) {
                st.woken = true;
                st.awake = s.play_on_awake && (s.clip.id != 0 || s.group.id != 0);
            }
            if (st.flag && !s.playing) st.awake = false;
            st.flag = s.playing;
            const bool wants = s.playing || st.awake;
            const bool start = wants && (!st.started || !st.last_playing || s.play_serial != st.serial);
            const bool at_fall = falls != nullptr && falls[i].sound;
            float gain = 1;
            Vec3 p = position_of(l2w != nullptr ? &l2w[i] : nullptr);
            if (at_fall) p = place_at_fall(w, entities[i], p, ear, gain);
            // the place glides along the foot with the listener: that is no motion of the water
            const Vec3 vel = st.has_last && !at_fall ? Vec3{(p.x - st.last.x) * inv, (p.y - st.last.y) * inv, (p.z - st.last.z) * inv} : Vec3{};
            st.last = p;
            st.velocity = vel;
            st.has_last = true;
            const bool new_effects = effects != nullptr ? effects_changed || !st.effects : st.effects;
            st.effects = effects != nullptr;
            st.effects_serial += new_effects ? 1 : 0;
            if (new_effects && !st.long_chain && effects != nullptr && effects[i].effects.size() > kMaxSourceEffects) {
                st.long_chain = true;
                core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(w.world, entities[i].id()) + ": " + std::to_string(effects[i].effects.size()) + " effects, of which the first " +
                           std::to_string(kMaxSourceEffects) + " apply");
            }
            if (start || (st.waiting_group && wants)) {
                if (start) {
                    if (e.active(st.voice)) e.stop(st.voice);
                    st.waiting_group = false;
                    st.waiting_group_asset = 0;
                    st.waiting_group_elapsed = 0;
                } else if (st.waiting_group && s.group.id != st.waiting_group_asset) {
                    st.waiting_group = false;
                    st.waiting_group_asset = 0;
                    st.waiting_group_elapsed = 0;
                }
                GroupId g = 0;
                const GroupLookup gl = group_for(w, s.group.id, g);
                if (gl == GroupLookup::Pending) {
                    if (!st.waiting_group) {
                        st.waiting_group = true;
                        st.waiting_group_asset = s.group.id;
                        st.waiting_group_elapsed = 0;
                    } else {
                        st.waiting_group_elapsed += dt;
                    }
                } else {
                    const double group_waited = st.waiting_group ? st.waiting_group_elapsed : 0.0;
                    st.waiting_group = false;
                    st.waiting_group_asset = 0;
                    st.waiting_group_elapsed = 0;
                    const SoundGroupDesc* gd = g != 0 ? e.group(g) : nullptr;
                    const bool group_late = gd != nullptr && !gd->params.loop && !s.loop && group_waited > kOneShotPendingLimitSeconds;
                    if (group_late) {
                        if (!st.warned) {
                            st.warned = true;
                            core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(w.world, entities[i].id()) + ": one-shot sound group " + gd->id + " was left out: it did not finish loading within the one-shot limit");
                        }
                    } else {
                        PlayOptions o;
                        o.position = p;
                        o.volume_scale = s.mute ? 0.0f : s.volume * gain;
                        o.pitch_scale = std::max(0.01f, std::fabs(s.pitch));
                        o.start_time = std::max(0.0, st.resume_at);
                        o.fade_in = w.fade_in_first;
                        if (effects != nullptr) source_effects(effects[i], o.effects);
                        st.resume_at = -1;
                        const ClipRef clip = g == 0 ? clip_for(w, s.clip.id) : nullptr;
                        if (g == 0) check_bus(w, entities[i].id(), s);
                        st.voice = g != 0 ? e.play(g, o) : e.play(clip, params_of(s), o);
                        if (st.voice.valid()) {
                            if (!st.ever_started) ++w.started;
                            st.ever_started = true;
                        } else if (!st.warned) {
                            // an unresolved clip or group said why where it was looked up; a refused one-shot is the engine's culling
                            const bool loop = gd != nullptr ? gd->params.loop : s.loop;
                            if (s.clip.id == 0 && s.group.id == 0) {
                                st.warned = true;
                                core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(w.world, entities[i].id()) + ": asked to play with no clip and no group");
                            } else if (loop && (gd != nullptr || clip != nullptr)) {
                                st.warned = true;
                                core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(w.world, entities[i].id()) + ": the play was refused (voice cap " +
                                           std::to_string(e.impl().max_voices) + " or its group's limit); the loop does not start");
                            }
                        }
                    }
                }
            } else if (!wants && (st.last_playing || st.waiting_group)) {
                e.stop(st.voice);
                st.voice = {};
                st.waiting_group = false;
                st.waiting_group_asset = 0;
                st.waiting_group_elapsed = 0;
            } else if (e.active(st.voice)) {
                if (changed && s.group.id == 0) {
                    check_bus(w, entities[i].id(), s);
                    e.set_params(st.voice, params_of(s));
                }
                if (new_effects) {
                    w.effect_scratch.clear();
                    if (effects != nullptr) source_effects(effects[i], w.effect_scratch);
                    (void)e.set_effects(st.voice, w.effect_scratch);
                }
                e.set_volume_scale(st.voice, s.mute ? 0.0f : s.volume * gain);
                e.set_pitch_scale(st.voice, std::max(0.01f, std::fabs(s.pitch)));
                e.set_position(st.voice, p, vel);
            }
            st.started = true;
            st.last_playing = wants;
            st.serial = s.play_serial;
        }
    }
    update_shots(w);
    // entities that went away or were disabled take their voices with them
    for (auto it = w.states.begin(); it != w.states.end();) {
        if (!it->second.seen) { forget(w, it->first, it->second); it = w.states.erase(it); }
        else ++it;
    }
    for (auto* versions : {&w.source_versions, &w.effect_versions})
        for (auto it = versions->begin(); it != versions->end();) {
            if (it->second.read != w.reads) it = versions->erase(it);
            else ++it;
        }
    w.fade_in_first = false;
}

// The world's enabled AudioZones as the engine takes them, sound groups and chains loaded off-frame once per world.
void gather_zones(WorldAudio& w, std::vector<ZoneState>& zones, bool sync_wait = false) {
    drain_pending_groups(w);
    drain_pending_chains(w);
    zones.clear();
    for (ecs::ChunkView& v : w.zones->chunks()) {
        const auto zs = v.get_read<AudioZone>();
        const auto entities = v.entities();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        const AudioRoom* rooms = static_cast<const AudioRoom*>(v.column_read(ecs::type_id<AudioRoom>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            const AudioZone& a = zs[i];
            ZoneState z;
            z.entity = entities[i].id();
            z.shape = a.shape;
            if (l2w != nullptr) std::copy(l2w[i].value.m, l2w[i].value.m + 16, z.world);
            z.size = a.size;
            z.radius = a.radius;
            z.blend = a.blend;
            z.falloff = a.falloff;
            z.priority = a.priority;
            z.behaviours = a.behaviours;
            z.reverb = a.reverb;
            z.reverb_params = zone_reverb(a);
            z.filter_bus = a.filter_bus;
            z.lowpass_hz = a.lowpass_hz;
            z.highpass_hz = a.highpass_hz;
            z.gain_db = a.gain_db;
            z.snapshot = a.snapshot;
            z.snapshot_weight = a.snapshot_weight;
            if ((a.behaviours & kZoneAmbience) != 0) (void)group_for(w, a.ambience.id, z.ambience, sync_wait);
            z.ambience_volume = a.ambience_volume;
            z.bus_volume_count = std::min<std::uint32_t>(static_cast<std::uint32_t>(a.bus_volumes.size()), kMaxZoneBusVolumes);
            for (std::uint32_t k = 0; k < z.bus_volume_count; ++k) z.bus_volumes[k] = a.bus_volumes[k];
            z.surface_override = a.surface_override;
            z.surface_volume_db = a.surface_volume_db;
            z.surface_lowpass_hz = a.surface_lowpass_hz;
            z.surface_pitch = a.surface_pitch;
            z.chain = (a.behaviours & kZoneReverb) != 0 ? chain_for(w, a.chain.id, sync_wait) : 0;
            if (rooms != nullptr) {
                z.room = true;
                z.wall_transmission_db = rooms[i].wall_transmission_db;
                z.wall_lowpass_hz = rooms[i].wall_lowpass_hz;
                z.arrival_send = rooms[i].arrival_send;
            }
            zones.push_back(z);
        }
    }
}

// The world's enabled AudioPortals; an AudioRoom without an AudioZone is said once and ignored.
void gather_portals(WorldAudio& w, std::vector<PortalState>& portals, bool warn = true) {
    portals.clear();
    if (w.portals == nullptr) return;
    for (ecs::ChunkView& v : w.portals->chunks()) {
        const auto ps = v.get_read<AudioPortal>();
        const auto entities = v.entities();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            const AudioPortal& a = ps[i];
            PortalState p;
            p.entity = entities[i].id();
            if (l2w != nullptr) std::copy(l2w[i].value.m, l2w[i].value.m + 16, p.world);
            p.size = a.size;
            p.depth = a.depth;
            p.front_room = a.front_room.id;
            p.back_room = a.back_room.id;
            p.open = a.open;
            p.open_db = a.open_db;
            p.closed_db = a.closed_db;
            p.closed_lowpass_hz = a.closed_lowpass_hz;
            p.min_distance = a.min_distance;
            p.max_distance = a.max_distance;
            portals.push_back(p);
        }
    }
    if (w.rooms == nullptr || !warn) return;
    for (ecs::ChunkView& v : w.rooms->chunks()) {
        if (v.column_read(ecs::type_id<AudioZone>()) != nullptr) continue;
        for (const ecs::Entity e : v.entities()) engine().impl().zone_issue(e.id(), "an AudioRoom without an AudioZone with Reverb is ignored");
    }
}

void update_scene(WorldAudio& w, double dt, const ListenerPose* pose) {
    Engine& e = engine();
    // the listener: the enabled one with the highest priority
    bool found = false;
    std::int32_t best = 0;
    std::uint64_t heard = 0;
    Listener l;
    for (ecs::ChunkView& v : w.listeners->chunks()) {
        const auto ls = v.get_read<AudioListener>();
        const auto entities = v.entities();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i) || (found && ls[i].priority <= best)) continue;
            found = true;
            heard = entities[i].id();
            best = ls[i].priority;
            l.volume = ls[i].volume;
            if (l2w != nullptr) { l.position = l2w[i].position(); l.rotation = rotation_of(l2w[i]); }
        }
    }
    const bool posing = pose && pose->world == &w.world && found;
    if (posing) {
        l.position = pose->position;
        l.rotation = pose->rotation;
    }
    if (g_listener_override.has_value()) {
        // a host's listener (the editor's audition) outranks every AudioListener
        l = *g_listener_override;
        found = true;
        heard = ~std::uint64_t{0};
    }
    if (found) {
        const bool same = w.listener == heard && w.posing == posing && !(posing && pose->cut);
        const Vec3 old = same ? w.listener_at : l.position;
        const float inv = static_cast<float>(1.0 / std::max(dt, 1e-4));
        l.velocity = {(l.position.x - old.x) * inv, (l.position.y - old.y) * inv, (l.position.z - old.z) * inv};
        e.set_listener(l, true);
    }
    w.posing = posing;
    w.listener = found ? heard : 0;
    w.listener_at = l.position;
    std::vector<ZoneState>& zones = w.zone_scratch;
    gather_zones(w, zones);
    std::vector<PortalState>& portals = w.portal_scratch;
    gather_portals(w, portals);
    EnvironmentFrame frame;
    frame.zones = zones;
    frame.portals = portals;
    frame.depth = &collider_depth;
    frame.depth_user = &w.world;
    frame.world = w.world.id();
    e.set_environment(frame);
    std::vector<OccluderBox>& boxes = w.box_scratch;
    boxes.clear();
    for (ecs::ChunkView& v : w.occluders->chunks()) {
        const auto os = v.get_read<AudioOccluder>();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            OccluderBox b;
            if (l2w != nullptr) std::copy(l2w[i].value.m, l2w[i].value.m + 16, b.world);
            else { b.world[0] = b.world[5] = b.world[10] = b.world[15] = 1; }
            b.center = os[i].center;
            b.size = os[i].size;
            b.layers = os[i].layers;
            boxes.push_back(b);
        }
    }
    e.set_occluders(boxes);
    for (ecs::ChunkView& v : w.probes->chunks()) {
        const auto ps = v.get_read<AudioEnvironmentProbe>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            ProbeDesc d;
            d.enabled = true;
            d.distance = ps[i].distance;
            d.ray_count = ps[i].ray_count;
            d.rays_per_frame = ps[i].rays_per_frame;
            d.smoothing = ps[i].smoothing;
            d.layers = ps[i].layers;
            e.set_probe(d);
        }
    }
}

std::atomic<bool> g_host_ticked{false};
std::int64_t g_last_frame_ns = 0;

void frame_end_hook() {
    // hosts that tick the director themselves (jage play, the editor) set the flag; the rest run on the wall clock
    if (g_host_ticked.exchange(false)) return;
    const std::lock_guard lock(director_mutex());
    engine().take_opened();
    if (!engine().running() && !engine().opening()) return;
    const std::int64_t now = now_ns();
    const double dt = g_last_frame_ns == 0 ? 0.0 : std::clamp(static_cast<double>(now - g_last_frame_ns) / 1e9, 0.0, 0.25);
    g_last_frame_ns = now;
    engine().frame(dt);
}

void world_released(JageWorld* world) {
    const std::lock_guard lock(director_mutex());
    auto& ws = worlds();
    for (auto it = ws.begin(); it != ws.end();) {
        if (&(*it)->world == &scripting::world_of(world)) {
            for (auto& [id, st] : (*it)->states) engine().stop(st.voice);
            it = ws.erase(it);
            g_detached_world = true;
        } else {
            ++it;
        }
    }
}

const schema::Registration g_hooks{[] {
    scripting::on_frame_end(&frame_end_hook);
    scripting::on_world_released(&world_released);
    // a world destroyed without detach_world stops its voices and drops its queries with it
    ecs::on_world_destroy(&detach_world);
}};

}  // namespace

void source_effects(const AudioSourceEffects& component, std::vector<EffectDesc>& out) {
    out.clear();
    const auto put = [&](std::uint32_t param, float value) {
        EffectDesc& d = out.back();
        const dsp::EffectParamInfo& info = dsp::effect_params(d.type)[param];
        if (std::isfinite(value)) d.values[param] = std::clamp(value, info.min, info.max);
    };
    const std::size_t count = std::min<std::size_t>(component.effects.size(), kMaxSourceEffects);
    for (std::size_t i = 0; i < count; ++i) {
        const SourceEffect& e = component.effects[i];
        const std::string at = std::to_string(i);  // the place names the effect, a filter's kind with it: another kind is another structure
        switch (e.type) {
            case SourceEffectType::LowPass:
            case SourceEffectType::HighPass: {
                const bool low = e.type == SourceEffectType::LowPass;
                out.push_back(default_effect(dsp::EffectType::Eq, (low ? "low" : "high") + at));
                put(dsp::ParametricEq::param(0, dsp::ParametricEq::kType), low ? 3.0f : 4.0f);
                put(dsp::ParametricEq::param(0, dsp::ParametricEq::kHz), e.cutoff_hz);
                put(dsp::ParametricEq::param(0, dsp::ParametricEq::kQ), e.resonance);
                put(dsp::ParametricEq::kBandCount, 1);
                break;
            }
            case SourceEffectType::ReverbSend:
                out.push_back(default_effect(dsp::EffectType::Send, at));
                put(0, e.send);
                break;
            case SourceEffectType::Echo:
                out.push_back(default_effect(dsp::EffectType::Echo, at));
                put(dsp::Echo::kTimeMs, e.time_ms);
                put(dsp::Echo::kFeedback, e.feedback);
                put(dsp::Echo::kDampingHz, e.damping_hz);
                put(dsp::Echo::kPingPong, e.ping_pong ? 1.0f : 0.0f);
                break;
            case SourceEffectType::Distortion:
                out.push_back(default_effect(dsp::EffectType::Distortion, at));
                put(dsp::Distortion::kDriveDb, e.drive_db);
                put(dsp::Distortion::kMode, e.hard ? 1.0f : 0.0f);
                put(dsp::Distortion::kToneHz, e.tone_hz);
                put(dsp::Distortion::kLevelDb, e.level_db);
                break;
            case SourceEffectType::Chorus:
                out.push_back(default_effect(dsp::EffectType::Chorus, at));
                put(dsp::Chorus::kRateHz, e.rate_hz);
                put(dsp::Chorus::kDepthMs, e.depth_ms);
                put(dsp::Chorus::kDelayMs, e.delay_ms);
                put(dsp::Chorus::kFeedback, e.chorus_feedback);
                break;
            default: continue;  // a value no type has
        }
        out.back().mix = std::isfinite(e.mix) ? std::clamp(e.mix, 0.0f, 1.0f) : 1.0f;
        out.back().bypass = e.bypass;
    }
}

bool attached(const ecs::World& world) noexcept {
    const std::lock_guard lock(director_mutex());
    for (const auto& w : worlds()) if (w->world.id() == world.id()) return true;
    return false;
}

bool world_listener(ecs::World& world, Vec3& position) {
    // the enabled listener with the highest priority, as the frame's listener is chosen
    bool found = false;
    std::int32_t best = 0;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<AudioListener>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks()) {
        const auto ls = v.get_read<AudioListener>();
        const scene::LocalToWorld* l2w = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i) || (found && ls[i].priority <= best)) continue;
            found = true;
            best = ls[i].priority;
            position = position_of(l2w != nullptr ? &l2w[i] : nullptr);
        }
    }
    return found;
}

const ecs::World* listener_world() {
    const std::lock_guard lock(director_mutex());
    const auto& ws = worlds();
    for (auto it = ws.rbegin(); it != ws.rend(); ++it)
        for (ecs::ChunkView& v : (*it)->listeners->chunks())
            for (std::uint32_t i = 0; i < v.count; ++i) if (v.enabled(i)) return &(*it)->world;
    return nullptr;
}

bool world_ray(Vec3 o, Vec3 d, float max_distance, std::uint32_t mask, float& distance) {
    const std::lock_guard lock(director_mutex());
    const ecs::World* w = listener_world();
    if (w == nullptr && !worlds().empty()) w = &worlds().back()->world;
    physics::Hit hit;
    if (w == nullptr || !physics::static_ray(*w, {o.x, o.y, o.z}, {d.x, d.y, d.z}, max_distance, mask, hit)) return false;
    distance = hit.distance;
    return true;
}

void link_weather_source() noexcept;

void attach_world(ecs::World& world, std::shared_ptr<const platform::ResolvedRoot> project) {
    attach_world(world, project != nullptr ? std::string_view(project->as_given()) : std::string_view());
    const std::lock_guard lock(director_mutex());
    for (auto& w : worlds()) if (w->world.id() == world.id()) w->project_root = std::move(project);
}

void attach_world(ecs::World& world, std::string_view project) {
    link_components();
    link_abi();
    link_weather_source();
    link_surfaces();
    scene::link_builtin_components();
    const std::lock_guard lock(director_mutex());
    g_detached_world = false;
    for (auto& w : worlds()) if (w->world.id() == world.id()) return;
    auto w = std::make_unique<WorldAudio>(world);
    w->project = std::string(project);
    w->sources = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioSource>()}, {}, {}, {}, true});
    w->listeners = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioListener>()}, {}, {}, {}, true});
    w->zones = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioZone>()}, {}, {}, {}, true});
    w->occluders = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioOccluder>()}, {}, {}, {}, true});
    w->probes = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioEnvironmentProbe>()}, {}, {}, {}, true});
    w->rooms = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioRoom>()}, {}, {}, {}, true});
    w->portals = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioPortal>()}, {}, {}, {}, true});
    w->shots.reserve(kMaxPool);
    worlds().push_back(std::move(w));
}

void prewarm_world(ecs::World& world) {
    const std::lock_guard lock(director_mutex());
    for (const auto& w : worlds()) {
        if (w->world.id() != world.id()) continue;
        std::vector<std::uint64_t> ids;
        for (ecs::ChunkView& v : w->sources->chunks())
            for (const AudioSource& s : v.get_read<AudioSource>()) ids.insert(ids.end(), {s.clip.id, s.group.id});
        for (ecs::ChunkView& v : w->zones->chunks())
            for (const AudioZone& z : v.get_read<AudioZone>()) ids.insert(ids.end(), {z.ambience.id, z.chain.id});
        prewarm_assets(w->project.empty() ? project_folder() : w->project, ids);
        return;
    }
}

void detach_world(ecs::World& world) {
    detach_world_id(world.id());
}

void detach_world_id(std::uint64_t world_id) {
    if (world_id == 0) return;
    const std::lock_guard lock(director_mutex());
    auto& ws = worlds();
    for (auto it = ws.begin(); it != ws.end(); ++it) {
        if ((*it)->world.id() != world_id) continue;
        for (auto& [id, st] : (*it)->states) engine().stop(st.voice);
        for (const Shot& sh : (*it)->shots) engine().stop(sh.voice);
        engine().voice_over().leave(world_id);
        if (engine().impl().zone_world == world_id) engine().set_environment(EnvironmentFrame{});  // its depth callback holds the world
        ws.erase(it);
        g_detached_world = true;
        return;
    }
}

void set_listener_override(const Listener* listener) {
    const std::lock_guard lock(director_mutex());
    if (listener != nullptr) g_listener_override = *listener;
    else g_listener_override.reset();
}

void fold_world_zones(ecs::World& world, std::string_view project, Vec3 point, ZoneFold& out, std::vector<ZoneState>& zones) {
    link_components();
    scene::link_builtin_components();
    const std::lock_guard lock(director_mutex());
    WorldAudio* attached_to = nullptr;
    for (auto& w : worlds()) if (w->world.id() == world.id()) attached_to = w.get();
    std::unique_ptr<WorldAudio> own;
    if (attached_to == nullptr) {
        own = std::make_unique<WorldAudio>(world);
        own->project = std::string(project);
        own->zones = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioZone>()}, {}, {}, {}, true});
    }
    gather_zones(attached_to != nullptr ? *attached_to : *own, zones, attached_to == nullptr);
    for (ZoneState& z : zones) engine().impl().check_zone_names(z, false);
    resolve_zones(zones, point, out, &collider_depth, &world);
}

void world_path(ecs::World& world, std::string_view project, Vec3 listener, Vec3 source, PathResult& out, EnvironmentState& env, std::vector<ZoneState>& zones) {
    link_components();
    scene::link_builtin_components();
    const std::lock_guard lock(director_mutex());
    WorldAudio* attached_to = nullptr;
    for (auto& w : worlds()) if (w->world.id() == world.id()) attached_to = w.get();
    std::unique_ptr<WorldAudio> own;
    if (attached_to == nullptr) {
        own = std::make_unique<WorldAudio>(world);
        own->project = std::string(project);
        own->zones = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioZone>()}, {}, {}, {}, true});
        own->portals = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<AudioPortal>()}, {}, {}, {}, true});
    }
    WorldAudio& w = attached_to != nullptr ? *attached_to : *own;
    gather_zones(w, zones, attached_to == nullptr);
    std::vector<PortalState> portals;
    gather_portals(w, portals, false);
    resolve_zones(zones, listener, env.listener, &collider_depth, &world);
    (void)resolve_rooms(zones, portals, listener, env, &collider_depth, &world);
    share_listener_rooms(env);
    build_portal_tree(env, engine().desc().portal_depth);
    resolve_path(env, source, out, PathParams{}, &collider_depth, &world);
}

void switch_world(std::uint64_t from_world_id, ecs::World& to, std::string_view project) {
    if (from_world_id == to.id() && attached(to)) return;
    const bool switching = from_world_id != 0 && from_world_id != to.id();
    if (switching) detach_world_id(from_world_id);
    link_components();
    link_abi();
    link_weather_source();
    link_surfaces();
    scene::link_builtin_components();
    const std::lock_guard lock(director_mutex());
    for (auto& w : worlds()) if (w->world.id() == to.id()) return;
    auto w = std::make_unique<WorldAudio>(to);
    w->project = std::string(project);
    w->fade_in_first = switching || g_detached_world;
    g_detached_world = false;
    w->sources = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioSource>()}, {}, {}, {}, true});
    w->listeners = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioListener>()}, {}, {}, {}, true});
    w->zones = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioZone>()}, {}, {}, {}, true});
    w->occluders = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioOccluder>()}, {}, {}, {}, true});
    w->probes = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioEnvironmentProbe>()}, {}, {}, {}, true});
    w->rooms = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioRoom>()}, {}, {}, {}, true});
    w->portals = std::make_unique<ecs::Query>(to, ecs::QueryDesc{{ecs::type_id<AudioPortal>()}, {}, {}, {}, true});
    w->shots.reserve(kMaxPool);
    worlds().push_back(std::move(w));
}

void host_frame(double dt, const ListenerPose* pose) {
    g_host_ticked.store(true);
    const std::lock_guard lock(director_mutex());
    g_last_frame_ns = now_ns();
    // a device that opened is taken before the worlds' sources are read; while it opens they play without output
    engine().take_opened();
    if (!engine().running() && !engine().opening()) return;
    JAGE_PROFILE_ZONE("audio.worlds", "audio");
    for (auto& w : worlds()) {
        if (w->origin.moved()) {
            for (auto& [id, st] : w->states) st.last = w->origin.map(st.last);
            w->listener_at = w->origin.map(w->listener_at);
            if (engine().impl().zone_world == w->world.id())
                engine().impl().map_kept([](void* user, Vec3 p) { return static_cast<const scene::OriginWatch*>(user)->map(p); }, &w->origin);
        }
        update_scene(*w, dt, pose);
        update_sources(*w, dt);
        engine().voice_over().place(w->world);
        if (w->listener) w->soundscape.frame(w->listener_at, dt, w->preview_hour);
        else w->soundscape.clear();
    }
    engine().frame(dt);
}

SoundscapeStats preview_soundscape(ecs::World& world, float hour, ecs::Entity character, std::string_view event) {
    const std::lock_guard lock(director_mutex());
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        w->preview_hour = hour;
        auto stats = w->soundscape.frame(w->listener_at, 0, hour, character, event);
        engine().frame(0);
        return stats;
    }
    return {};
}

bool water_steps(ecs::World& world, ecs::Entity entity, std::uint32_t count) {
    const std::lock_guard lock(director_mutex());
    for (auto& w : worlds()) if (&w->world == &world) return w->soundscape.water_steps(entity, count);
    return false;
}

void queue_character_markers(ecs::World& world, ecs::Entity entity, const animation::AnimationEvents& events) {
    if (events.events.empty()) return;
    const std::lock_guard lock(director_mutex());
    if (!engine().running()) return;  // no frame would play them
    for (auto& w : worlds()) if (&w->world == &world) w->soundscape.queue_markers(entity, events);
}

void queue_character_signal(ecs::World& world, ecs::Entity entity, schema::StringId name) {
    const std::lock_guard lock(director_mutex());
    if (!engine().running()) return;
    for (auto& w : worlds()) if (&w->world == &world) w->soundscape.queue_signal(entity, name);
}

void soundscape_clock(ecs::World& world, std::uint64_t step, std::uint32_t hz) {
    const std::lock_guard lock(director_mutex());
    for (auto& w : worlds()) if (&w->world == &world) w->soundscape.clock(step, hz);
}

VoiceHandle source_voice(ecs::World& world, std::uint64_t entity) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        const auto it = w->states.find(entity);
        return it != w->states.end() ? it->second.voice : VoiceHandle{};
    }
    return {};
}

std::int32_t source_hold(ecs::World& world, std::uint64_t entity, std::uint32_t op) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        if (op == 0 && !w->states.contains(entity)) return 0;
        if (world.get_read<AudioSource>(ecs::Entity{static_cast<std::uint32_t>(entity), static_cast<std::uint32_t>(entity >> 32)}) == nullptr) return 0;
        // a stop or pause ends the wake; before the first read it spends it
        const auto [it, created] = w->states.try_emplace(entity);
        SourceState& st = it->second;
        if (created) st.woken = true;
        if (op != 0) st.awake = false;
        if (created) return 0;
        if (op == 1) {
            if (!engine().active(st.voice)) return 0;
            st.resume_at = engine().voice(st.voice).time;
            return 1;
        }
        if (op == 2) { st.resume_at = -1; st.waiting_group = false; st.waiting_group_asset = 0; st.waiting_group_elapsed = 0; }
        return st.resume_at >= 0 ? 1 : 0;
    }
    return 0;
}

void source_shot_check(ecs::World& world, std::uint64_t entity, const AudioSource& source, bool has_clip) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        check_bus(*w, entity, source);
        if (has_clip || source.clip.id != 0) return;
        SourceState& st = w->states[entity];
        if (st.warned) return;
        st.warned = true;
        core::emit(core::Severity::Warning, "audio", "AudioSource " + source_name(world, entity) + ": asked to play a one-shot with no clip");
        return;
    }
}

bool source_shot(ecs::World& world, std::uint64_t entity, VoiceHandle voice) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        if (w->shots.size() < w->shots.capacity()) w->shots.push_back(Shot{entity, voice, 0});
        else (void)engine().start_held(voice);  // untracked: it plays where the call put it
        return true;
    }
    return false;
}

bool source_shot_playing(ecs::World& world, std::uint64_t entity) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        for (const Shot& sh : w->shots) if (sh.entity == entity && engine().active(sh.voice)) return true;
        return false;
    }
    return false;
}

ClipRef source_clip(ecs::World& world, std::uint64_t asset) {
    for (auto& w : worlds()) if (&w->world == &world) return clip_for(*w, asset);
    if (ClipRef made = runtime_clip(asset)) return made;
    return asset == 0 ? nullptr : load_clip_asset_async(project_folder(), asset, engine().desc().clips);
}

bool source_pending(ecs::World& world, std::uint64_t entity, const AudioSource& source) {
    for (auto& w : worlds()) {
        if (&w->world != &world) continue;
        const auto it = w->states.find(entity);
        if (it == w->states.end()) return source.playing || (source.play_on_awake && (source.clip.id != 0 || source.group.id != 0));
        return it->second.waiting_group || (source.playing && (!it->second.last_playing || it->second.serial != source.play_serial));
    }
    return false;
}

core::json::Value source_report() {
    const std::lock_guard lock(director_mutex());
    std::uint64_t seen = 0, started = 0, never = 0;
    core::json::Array listed;
    for (const auto& w : worlds()) {
        seen += w->seen;
        started += w->started;
        never += w->never;
        for (const std::uint64_t entity : w->never_started) if (listed.size() < kNeverListed) listed.emplace_back(source_name(w->world, entity));
        for (const auto& [entity, st] : w->states) {
            if (!st.counted || st.ever_started) continue;
            ++never;
            if (listed.size() < kNeverListed) listed.emplace_back(source_name(w->world, entity));
        }
    }
    core::json::Object o;
    o.emplace_back("seen", seen);
    o.emplace_back("started", started);
    o.emplace_back("never_started", never);
    o.emplace_back("never_started_first", core::json::Value(std::move(listed)));
    return core::json::Value(std::move(o));
}

}  // namespace jage::audio
