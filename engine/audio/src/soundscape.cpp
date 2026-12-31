#include "jage/audio/soundscape.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "character_motion.hpp"
#include "director.hpp"
#include "jage/animation/components.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"
#include "jage/weather/regions.hpp"

using jage::audio::AmbientLayer;
using jage::audio::AmbientEmitter;
using jage::audio::CharacterSoundCue;
using jage::audio::CharacterSoundProfile;

JAGE_STRUCT_IMPL(AmbientLayer, 1) {
    JAGE_FIELD(group).doc("sound group id, looping for a bed or non-looping for a random one-shot");
    JAGE_FIELD(gain).range(0, 1);
    JAGE_FIELD(weight).range(0, 1000).doc("bed level or relative probability among shots, zero excludes this layer");
}
JAGE_COMPONENT_IMPL(AmbientEmitter, 1) {
    JAGE_FIELD(layers).inspector("table").doc("all looping layers and a weighted choice of shots");
    JAGE_FIELD(distance).doc("keys [metres, gain] in increasing order, empty gives a gain of 1");
    JAGE_FIELD(hours).doc("keys [hour, gain] from 0 to below 24, interpolated across midnight");
    JAGE_FIELD(region).doc("region containing the listener, empty for all regions");
    JAGE_FIELD(zone).doc("audio zone containing the listener, empty for all zones");
    JAGE_FIELD(event).doc("shared event id for the nearest emitter limit, empty for independent emitters");
    JAGE_FIELD(max_emitters).range(1, 1024);
    JAGE_FIELD(interval_min).range(0.01, 86400).doc("shortest wait in seconds between random one-shots");
    JAGE_FIELD(interval_max).range(0.01, 86400);
    JAGE_FIELD(radius).range(0, 1000000).doc("outer cutoff in metres, zero uses the curves and group range alone");
}
JAGE_STRUCT_IMPL(CharacterSoundCue, 1) {
    JAGE_FIELD(event).doc("animation marker, movement or water event name");
    JAGE_FIELD(group).doc("sound group id");
    JAGE_FIELD(gain).range(0, 1);
}
JAGE_COMPONENT_IMPL(CharacterSoundProfile, 1) {
    JAGE_FIELD(cues).inspector("table").doc("each matching row plays one layer");
    JAGE_FIELD(foot_marker).doc("without SurfaceFootsteps, wade on this marker or leave empty to use stride");
    JAGE_FIELD(water_depth).range(-1, 100000).doc("metres above the feet, negative samples the world's water");
    JAGE_FIELD(swim_depth).range(0.06, 100);
    JAGE_FIELD(stride).range(0.05, 100).doc("metres between wading contacts without a foot marker");
    JAGE_FIELD(swim_cycle).range(0.1, 60).doc("seconds between stroke sounds");
    JAGE_FIELD(sprint_cycle).range(0.1, 60);
    JAGE_FIELD(sprint_speed).range(0.1, 100);
    JAGE_FIELD(event_name).doc("game movement event, played once per change of event_serial");
    JAGE_FIELD(event_serial);
}

namespace jage::audio {
namespace {

float level(float value) { return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0; }

float curve(std::span<const schema::Vec2> keys, float x, bool cyclic) {
    if (keys.empty()) return 1;
    float previous = -1;
    for (const auto& k : keys) {
        if (!std::isfinite(k.x) || !std::isfinite(k.y) || k.x < 0 || k.x <= previous || (cyclic && k.x >= 24)) return 0;
        previous = k.x;
    }
    const auto next = std::upper_bound(keys.begin(), keys.end(), x, [](float at, const auto& key) { return at < key.x; });
    if (!cyclic && next == keys.begin()) return level(keys.front().y);
    if (!cyclic && next == keys.end()) return level(keys.back().y);
    const auto& a = next == keys.begin() ? keys.back() : *(next - 1);
    const auto& b = next == keys.end() ? keys.front() : *next;
    const float start = next == keys.begin() ? a.x - 24 : a.x;
    const float end = next == keys.end() ? b.x + 24 : b.x;
    return std::lerp(level(a.y), level(b.y), (x - start) / (end - start));
}

struct Playing {
    GroupId group = 0;
    VoiceHandle voice{};
    std::size_t row = 0;
    bool loop = false;
    bool keep = false;
    double again = -1;  // a bed that lost its voice to another sound: the director's time it may start again
};

constexpr double kBedRest = 1;  // seconds a bed that was stolen from stays silent

struct Track {
    std::vector<Playing> voices;
    bool seen = false;

    bool play(GroupId group, std::size_t row, Vec3 point, float gain, bool loop) {
        auto& e = engine();
        if (gain <= 0) return false;
        Playing* lost = nullptr;
        for (auto& v : voices) {
            if (!loop || !v.loop || v.row != row || v.group != group) continue;
            v.keep = true;
            if (e.active(v.voice)) { e.set_volume_scale(v.voice, gain); return true; }
            if (v.again < 0) v.again = e.time() + kBedRest;
            if (e.time() < v.again) return false;
            lost = &v;
            break;
        }
        PlayOptions options;
        options.volume_scale = gain;
        options.position = point;
        options.fade_in = loop;
        const VoiceHandle voice = e.play(group, options);
        if (lost != nullptr) { lost->voice = voice; lost->again = -1; }
        else if (voice.valid()) voices.push_back({group, voice, row, loop, true});
        return voice.valid();
    }

    // A bed's voice of a row: marked to stay; true while it sounds.
    bool hold(GroupId group, std::size_t row) {
        for (auto& v : voices) {
            if (!v.loop || v.row != row || v.group != group) continue;
            v.keep = true;
            return engine().active(v.voice);
        }
        return false;
    }

    void drop_beds() {
        std::erase_if(voices, [](const Playing& v) {
            if (v.loop && !v.keep) engine().stop(v.voice);
            return v.loop && !v.keep;
        });
    }

    void update(Vec3 point, SoundscapeStats& stats) {
        seen = true;
        std::erase_if(voices, [&](Playing& v) {
            if (!engine().active(v.voice)) {
                const bool rests = v.loop && v.keep;
                v.keep = false;
                return !rests;
            }
            if (v.loop && !v.keep) { engine().stop(v.voice); return true; }
            engine().set_position(v.voice, point, {});
            if (v.loop) ++stats.beds;
            else ++stats.shots;
            v.keep = false;
            return false;
        });
    }

    void stop() {
        for (const auto& v : voices) engine().stop(v.voice);
        voices.clear();
    }
};

struct AmbientTrack : Track {
    double wait = -1;
    std::uint64_t roll = 0;
};

struct CharacterTrack : Track {
    CharacterFollower motion;
    std::vector<schema::StringId> markers;  // of the steps since the last frame
    float stride = 0, depth = 0;
    double landed = -1;  // the director's time of the last land cue, and its landing
    std::uint32_t landings = 0;
    double stroke = 0;
    bool started = false, grounded = false, animated = false;
    std::uint32_t tick = 0, queued = 0, serial = 0;  // the newest step of markers played, and queued
    bool has_queued = false;
    bool swimming = false, sprinting = false;
};

struct Choice {
    GroupId group;
    std::size_t row;
    float gain;
    double end;
};

struct Bed {
    GroupId group;
    AmbientTrack* track;
    std::size_t row;
    Vec3 point;
    float distance, gain;
    std::uint64_t key;
    bool chosen = false, sounds = false;
};

constexpr std::size_t kMostMarkers = 64;  // per character and frame

struct Candidate {
    ecs::Entity entity;
    const AmbientEmitter* source;
    Vec3 point;
    float distance, gain;
    std::uint64_t key;
};

template<class Tracks> void retire(Tracks& tracks, bool all = false) {
    for (auto it = tracks.begin(); it != tracks.end();) {
        if (all || !it->second.seen) {
            it->second.stop();
            it = tracks.erase(it);
        } else {
            it->second.seen = false;
            ++it;
        }
    }
}

std::uint64_t stable_key(const ecs::World& world, ecs::Entity entity) {
    const auto* id = world.get_read<ecs::StableId>(entity);
    return id && id->value ? id->value : entity.id();
}

Vec3 point_of(const ecs::World& world, ecs::Entity entity) {
    if (const auto* transform = world.get_read<scene::LocalToWorld>(entity)) return transform->position();
    return {};
}

float separation(Vec3 a, Vec3 b) {
    const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

}  // namespace

struct Soundscape::State {
    ecs::World& world;
    scene::OriginWatch origin;
    ecs::Query emitters, characters;
    std::unordered_map<std::uint64_t, AmbientTrack> beds;
    std::unordered_map<std::uint64_t, CharacterTrack> actors;
    std::vector<Candidate> candidates;
    std::vector<Choice> shots;
    std::vector<Bed> wanted;
    std::vector<std::pair<std::uint64_t, float>> regions, zones;
    ZoneFold fold;
    std::uint64_t step = 0;
    std::uint32_t hz = 60;
    SoundscapeStats stats{};

    explicit State(ecs::World& w) : world(w), origin(w),
        emitters(w, ecs::QueryDesc{{ecs::type_id<AmbientEmitter>()}, {}, {}, {}, true}),
        characters(w, ecs::QueryDesc{{ecs::type_id<CharacterSoundProfile>()}, {}, {}, {}, true}) {}

    float water_depth(const CharacterSoundProfile& profile, Vec3 point);
    void environment(Vec3 listener, float hour);
    void ambient(Vec3 listener, double seconds);
    void layers(const Candidate& c, double seconds);
    void start_beds();
    void character(ecs::Entity entity, const CharacterSoundProfile& profile, double seconds);
    std::uint32_t cue(CharacterTrack& track, const CharacterSoundProfile& profile, Vec3 point, std::string_view event, bool stroke = true);
};

void Soundscape::State::environment(Vec3 listener, float hour) {
    weather::Sky sky;
    if (const auto* authored = weather::find_sky(world)) sky = *authored;
    regions.clear();
    zones.clear();
    if (weather::has_regions(world)) {
        const auto blend = weather::regions_at(world, listener);
        blend.apply(sky);
        for (const auto& layer : blend.layers) regions.emplace_back(layer.entity.id(), static_cast<float>(layer.weight));
    }
    const auto weather_zones = weather::zones_at(world, step, hz, false);
    const schema::Vec3d heard_at = weather::zone_position(world, listener);
    float rest = 1;
    for (auto it = weather_zones.rbegin(); it != weather_zones.rend(); ++it) {
        const float weight = static_cast<float>(weather::zone_weight(*it, heard_at.x, heard_at.y, heard_at.z));
        regions.emplace_back(it->entity.id(), weight * rest);
        rest *= 1 - weight;
    }
    stats.hour = hour >= 0 ? hour : static_cast<float>(weather::hours_at(sky, step, hz));
    engine().zones_at(listener, fold);
    rest = 1;
    for (auto it = fold.zones.rbegin(); it != fold.zones.rend(); ++it) {
        zones.emplace_back(it->entity, it->weight * rest);
        rest *= 1 - it->weight;
    }
}

void Soundscape::State::ambient(Vec3 listener, double seconds) {
    candidates.clear();
    wanted.clear();
    const auto share = [](const auto& weights, schema::EntityRef ref) {
        if (!ref.id) return 1.0f;
        for (const auto& [id, weight] : weights) if (id == ref.id) return weight;
        return 0.0f;
    };
    for (auto& view : emitters.chunks()) {
        const auto data = view.get_read<AmbientEmitter>();
        for (std::uint32_t i = 0; i < view.count; ++i) {
            if (!view.enabled(i)) continue;
            const auto entity = view.entities()[i];
            const auto& a = data[i];
            const Vec3 point = point_of(world, entity);
            const float distance = separation(listener, point);
            if (!std::isfinite(distance) || (a.radius > 0 && distance > a.radius)) continue;
            const float gain = curve(a.distance, distance, false) * curve(a.hours, stats.hour, true) * share(regions, a.region) * share(zones, a.zone);
            if (gain > 0) candidates.push_back({entity, &a, point, distance, gain, stable_key(world, entity)});
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.source->event.hash != b.source->event.hash) return a.source->event.hash < b.source->event.hash;
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.key < b.key;
    });
    std::uint64_t event = 0;
    std::uint32_t count = 0;
    for (const auto& c : candidates) {
        if (event != c.source->event.hash) { event = c.source->event.hash; count = 0; }
        if (event && count++ >= c.source->max_emitters) continue;
        ++stats.emitters;
        layers(c, seconds);
    }
    start_beds();
    for (const auto& c : candidates) if (const auto it = beds.find(c.entity.id()); it != beds.end() && it->second.seen) it->second.update(c.point, stats);
    retire(beds);
}

// The nearest beds of each group up to its voice limit, less the voices others play in it: one more would steal, and lose, a voice every frame.
void Soundscape::State::start_beds() {
    std::sort(wanted.begin(), wanted.end(), [](const Bed& a, const Bed& b) {
        if (a.group != b.group) return a.group < b.group;
        if (a.distance != b.distance) return a.distance < b.distance;
        return a.key != b.key ? a.key < b.key : a.row < b.row;
    });
    for (std::size_t i = 0; i < wanted.size();) {
        const GroupId id = wanted[i].group;
        int own = 0;
        for (const auto& [entity, track] : beds) for (const auto& v : track.voices) own += v.loop && v.group == id && engine().active(v.voice) ? 1 : 0;
        int room = engine().group(id)->voice_limit - (engine().active_voices(id) - own);
        for (; i < wanted.size() && wanted[i].group == id; ++i) {
            Bed& bed = wanted[i];
            bed.chosen = bed.gain > 0 && room-- > 0;
            if (bed.chosen) bed.sounds = bed.track->hold(id, bed.row);
        }
    }
    // the ones that give way go first, so a new one steals nothing; with the pool at its cap it waits
    for (auto& [entity, track] : beds) track.drop_beds();
    for (const Bed& bed : wanted)
        if (bed.chosen && (bed.sounds || !engine().impl().full(engine().group(bed.group)))) bed.track->play(bed.group, bed.row, bed.point, bed.gain, true);
}

void Soundscape::State::layers(const Candidate& c, double seconds) {
    auto& track = beds[c.entity.id()];
    track.seen = true;
    const auto& a = *c.source;
    shots.clear();
    double total = 0;
    for (std::size_t i = 0; i < a.layers.size(); ++i) {
        const auto& layer = a.layers[i];
        if (!std::isfinite(layer.weight) || layer.weight <= 0 || level(layer.gain) == 0) continue;
        const auto id = engine().find_group(schema::intern_text(layer.group));
        const auto* group = engine().group(id);
        if (!group) { ++stats.missing; continue; }
        const float gain = c.gain * level(layer.gain);
        if (group->params.loop) wanted.push_back({id, &track, i, c.point, c.distance, gain * level(layer.weight), c.key});
        else {
            total += static_cast<double>(layer.weight);
            shots.push_back({id, i, gain, total});
        }
    }
    for (const auto& voice : track.voices) {
        if (voice.loop || voice.row >= a.layers.size()) continue;
        engine().set_volume_scale(voice.voice, c.gain * level(a.layers[voice.row].gain));
    }
    if (!shots.empty() && std::isfinite(a.interval_min) && std::isfinite(a.interval_max) && a.interval_min > 0 && a.interval_max >= a.interval_min) {
        auto draw_unit = [&] { return core::Rng::stream(kRollSeed, core::fnv1a64("audio.soundscape"), c.key, track.roll++).uniform_f32(); };
        auto interval = [&] { return static_cast<double>(std::lerp(a.interval_min, a.interval_max, draw_unit())); };
        if (track.wait < 0) track.wait = interval();
        track.wait -= seconds;
        if (track.wait <= 0) {
            const double draw = total * static_cast<double>(draw_unit());
            for (const auto& shot : shots) {
                if (draw >= shot.end) continue;
                track.play(shot.group, shot.row, c.point, shot.gain, false);
                break;
            }
            track.wait = std::max(0.0, track.wait + interval());
        }
    } else track.wait = -1;
}

std::uint32_t Soundscape::State::cue(CharacterTrack& track, const CharacterSoundProfile& profile, Vec3 point, std::string_view event, bool stroke) {
    std::uint32_t matched = 0;
    for (std::size_t row = 0; row < profile.cues.size(); ++row) {
        const auto& c = profile.cues[row];
        if (event.empty() || schema::intern_text(c.event) != event || level(c.gain) == 0) continue;
        const auto id = engine().find_group(schema::intern_text(c.group));
        const auto* group = engine().group(id);
        // a loop lasts as long as its movement: only the strokes have one
        if (!group || (group->params.loop && event != "swim" && event != "swimSprint")) { ++stats.missing; continue; }
        if ((!group->params.loop && !stroke) || track.play(id, row, point, level(c.gain), group->params.loop)) ++matched;
    }
    return matched;
}

float Soundscape::State::water_depth(const CharacterSoundProfile& profile, Vec3 point) {
    if (profile.water_depth >= 0) return profile.water_depth;
    water::SurfaceSample surface;
    return water::sample_water(world, point, step, hz, surface) ? surface.height - point.y : 0;
}

bool Soundscape::water_steps(ecs::Entity entity, std::uint32_t count) {
    const std::lock_guard lock(director_mutex());
    auto& s = *state_;
    const auto* profile = s.world.get_read<CharacterSoundProfile>(entity);
    if (!profile) return false;
    const Vec3 point = point_of(s.world, entity);
    const float depth = s.water_depth(*profile, point);
    if (!(depth > 0.05f)) return false;
    if (depth < profile->swim_depth) {
        const bool wades = std::any_of(profile->cues.begin(), profile->cues.end(), [](const CharacterSoundCue& c) { return schema::intern_text(c.event) == "wade" && level(c.gain) > 0; });
        if (!wades) return false;
        for (std::uint32_t i = 0; i < count; ++i) s.cue(s.actors[entity.id()], *profile, point, "wade");
    }
    return true;
}

void Soundscape::queue_markers(ecs::Entity entity, const animation::AnimationEvents& events) {
    auto& track = state_->actors[entity.id()];
    const auto newer = [&](std::uint32_t than) { return static_cast<std::int32_t>(events.tick - than) > 0; };
    if ((track.has_queued && !newer(track.queued)) || (track.animated && !newer(track.tick))) return;
    track.queued = events.tick;
    track.has_queued = true;
    for (const auto& marker : events.events)
        if (marker.weight > 0 && marker.kind == animation::AnimationEventKind::Moment && track.markers.size() < kMostMarkers) track.markers.push_back(marker.name);
}
void Soundscape::queue_signal(ecs::Entity entity, schema::StringId name) {
    auto& track = state_->actors[entity.id()];
    if (track.markers.size() < kMostMarkers) track.markers.push_back(name);
}

void Soundscape::State::character(ecs::Entity entity, const CharacterSoundProfile& profile, double seconds) {
    ++stats.characters;
    auto& track = actors[entity.id()];
    const Vec3 point = point_of(world, entity);
    const auto* motor = world.get_read<physics::CharacterMotor>(entity);
    const float dt = static_cast<float>(seconds);
    const CharacterMotion motion = track.motion.look(world, entity, motor, point, seconds);
    const float speed = motion.planar;
    const float depth = water_depth(profile, point);
    const auto* feet = world.get_read<SurfaceFootsteps>(entity);
    const bool wet = depth > 0.05f, was_wet = track.depth > 0.05f;
    const bool swim = wet && depth >= profile.swim_depth;
    const auto fire = [&](std::string_view name) { return cue(track, profile, point, name); };
    if (track.started) {
        if (wet != was_wet) {
            fire("shore");
            if (wet && (speed > 1 || motion.vertical < -1)) fire("splash");
        }
        if (motor && !wet && track.grounded && !motion.grounded && motion.vertical > 0) fire("jump");
        if (motor && !wet && !track.grounded && motion.grounded && (track.landed < 0 || engine().time() - track.landed > kSameLanding || static_cast<std::int32_t>(motion.landings - track.landings) > 0)) {
            fire("land");
            track.landed = engine().time();
            track.landings = motion.landings;
        }
    }

    const auto marker = [&](schema::StringId name) {
        const bool step_marker = feet && feet->source == FootstepSource::Events && name == feet->event;
        if (wet && (step_marker || (profile.foot_marker.hash && name == profile.foot_marker))) {
            if (!feet && !swim) fire("wade");
        } else fire(schema::intern_text(name));
    };
    for (const schema::StringId m : track.markers) marker(m);
    if (track.has_queued && (!track.animated || static_cast<std::int32_t>(track.queued - track.tick) > 0)) { track.tick = track.queued; track.animated = true; }
    track.markers.clear();
    // a host without the player's systems: the last step's alone
    if (const auto* animation = world.get_read<animation::AnimationEvents>(entity)) {
        if (!track.animated || animation->tick != track.tick) {
            for (const auto& m : animation->events) if (m.weight > 0 && m.kind == animation::AnimationEventKind::Moment) marker(m.name);
            track.tick = animation->tick;
            track.animated = true;
        }
    } else track.animated = false;
    if (profile.event_serial != track.serial) fire(schema::intern_text(profile.event_name));
    track.serial = profile.event_serial;

    if (wet && !swim && !feet && !profile.foot_marker.hash && (!motor || motion.grounded)) {
        const float stride = std::max(0.05f, profile.stride);
        track.stride += speed * dt;
        if (track.stride >= stride) {
            track.stride = std::fmod(track.stride, stride);
            fire("wade");
        }
    } else track.stride = 0;
    if (swim && speed > 0.1f) {
        const bool sprint = speed >= profile.sprint_speed;
        const auto role = sprint ? "swimSprint" : "swim";
        if (!track.swimming || track.sprinting != sprint) track.stroke = 0;
        track.swimming = true;
        track.sprinting = sprint;
        track.stroke -= seconds;
        const bool stroke = track.stroke <= 0;
        if (!cue(track, profile, point, role, stroke) && sprint) cue(track, profile, point, "swim", stroke);
        if (stroke) track.stroke += static_cast<double>(std::max(0.1f, sprint ? profile.sprint_cycle : profile.swim_cycle));
    } else track.swimming = false;
    track.started = true;
    track.depth = depth;
    track.grounded = motion.grounded;
    track.update(point, stats);
}

Soundscape::Soundscape(ecs::World& world) : state_(std::make_unique<State>(world)) {}
Soundscape::~Soundscape() { clear(); }

void Soundscape::clock(std::uint64_t step, std::uint32_t hz) {
    // a world restored to an earlier step: its markers are new ones
    if (step < state_->step) for (auto& [id, track] : state_->actors) track.animated = track.has_queued = false;
    state_->step = step;
    state_->hz = std::max(1u, hz);
}

SoundscapeStats Soundscape::frame(Vec3 listener, double seconds, float hour, ecs::Entity character, std::string_view event) {
    auto& s = *state_;
    s.stats = {};
    const bool ambient = s.emitters.any();
    if (s.beds.empty() && s.actors.empty() && !ambient && !s.characters.any()) {
        if (hour >= 0) s.stats.hour = hour;
        return s.stats;
    }
    JAGE_PROFILE_ZONE("audio.soundscape", "audio");
    const std::lock_guard lock(director_mutex());
    if (s.origin.moved()) for (auto& [id, track] : s.actors) track.motion.shift([&](Vec3 p) { return s.origin.map(p); });
    const double dt = std::isfinite(seconds) && seconds > 0 ? seconds : 0;
    if (ambient) {
        s.environment(listener, hour);
        s.ambient(listener, dt);
    } else {
        if (hour >= 0) s.stats.hour = hour;
        retire(s.beds, true);
    }
    for (auto& view : s.characters.chunks()) {
        const auto profiles = view.get_read<CharacterSoundProfile>();
        for (std::uint32_t i = 0; i < view.count; ++i) {
            if (!view.enabled(i)) continue;
            const auto entity = view.entities()[i];
            if (!event.empty() && entity == character)
                s.stats.triggered = s.cue(s.actors[entity.id()], profiles[i], point_of(s.world, entity), event);
            s.character(entity, profiles[i], dt);
        }
    }
    retire(s.actors);
    return s.stats;
}

void Soundscape::clear() {
    const std::lock_guard lock(director_mutex());
    retire(state_->beds, true);
    retire(state_->actors, true);
}

}  // namespace jage::audio
