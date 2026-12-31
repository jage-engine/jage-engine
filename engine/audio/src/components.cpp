#include "jage/audio/voice.hpp"
#include "jage/audio/components.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/scene/document.hpp"

using AudioSource = jage::audio::AudioSource;
using SourceEffectType = jage::audio::SourceEffectType;
using SourceEffect = jage::audio::SourceEffect;
using AudioSourceEffects = jage::audio::AudioSourceEffects;
using AudioListener = jage::audio::AudioListener;
using AudioZone = jage::audio::AudioZone;
using ZoneBusVolume = jage::audio::ZoneBusVolume;
using AudioOccluder = jage::audio::AudioOccluder;
using AudioRoom = jage::audio::AudioRoom;
using AudioPortal = jage::audio::AudioPortal;
using SurfaceFootsteps = jage::audio::SurfaceFootsteps;
using FootstepSource = jage::audio::FootstepSource;
using AudioEnvironmentProbe = jage::audio::AudioEnvironmentProbe;
using SourceRolloff = jage::audio::SourceRolloff;
using ReverbPreset = jage::audio::ReverbPreset;
using AudioShape = jage::audio::AudioShape;
using ZoneFalloff = jage::audio::ZoneFalloff;
JAGE_ENUM(SourceRolloff, {"Logarithmic", 0}, {"Linear", 1}, {"Custom", 2});
JAGE_ENUM(SourceEffectType, {"LowPass", 0}, {"HighPass", 1}, {"ReverbSend", 2}, {"Echo", 3}, {"Distortion", 4}, {"Chorus", 5});
JAGE_ENUM(AudioShape, {"Box", 0}, {"Sphere", 1}, {"Collider", 2});
JAGE_ENUM(ZoneFalloff, {"Smooth", 0}, {"Linear", 1});
JAGE_ENUM(FootstepSource, {"Stride", 0}, {"Contacts", 1}, {"Events", 2});
JAGE_ENUM(ReverbPreset, {"Off", 0}, {"Generic", 1}, {"Room", 2}, {"Bathroom", 3}, {"Hallway", 4}, {"Cave", 5}, {"Arena", 6}, {"Hangar", 7}, {"Forest", 8}, {"City", 9}, {"Mountains", 10}, {"Underwater", 11}, {"User", 12});
JAGE_SCHEMA_IMPL(AudioSource, 1, true) {
    JAGE_FIELD(clip).doc("the audio clip asset it plays");
    JAGE_FIELD(group).doc("a sound group document: plays one of its variations with the group's limits instead of the clip");
    JAGE_FIELD(bus).doc("the bus id it plays on; empty: the group's bus, else master");
    JAGE_FIELD(volume).range(0, 1);
    JAGE_FIELD(pitch).range(-3, 3);
    JAGE_FIELD(loop);
    JAGE_FIELD(play_on_awake).doc("the source starts when the audio system first reads it enabled with a clip or group (manual 11)");
    JAGE_FIELD(mute);
    JAGE_FIELD(playing).doc("simulation data: a rising flag plays, a falling one stops; the engine never writes it");
    JAGE_FIELD(play_serial).doc("each increment restarts the sound (AudioSource.Play)");
    JAGE_FIELD(priority).range(0, 256).doc("lower wins voice fights");
    JAGE_FIELD(spatial_blend).range(0, 1).doc("0 2D, 1 3D");
    JAGE_FIELD(stereo_pan).range(-1, 1);
    JAGE_FIELD(min_distance).range(0, 1000000);
    JAGE_FIELD(max_distance).range(0, 1000000);
    JAGE_FIELD(rolloff);
    JAGE_FIELD(doppler_level).range(0, 5);
    JAGE_FIELD(spread).range(0, 360).doc("degrees");
    JAGE_FIELD(reverb_send).range(0, 1.1).doc("share sent to the reverb");
    JAGE_FIELD(occludable).doc("ray occlusion muffles it");
    JAGE_FIELD(ignore_listener_pause);
}
JAGE_STRUCT_IMPL(SourceEffect, 1) {
    JAGE_FIELD(type).doc("ReverbSend: the reverbs hear the signal as it is at this place; without one they hear the chain's end");
    JAGE_FIELD(bypass).doc("passes the signal unchanged");
    JAGE_FIELD(mix).range(0, 1).doc("0 dry to 1 wet");
    JAGE_FIELD(cutoff_hz).shown_when("type=LowPass|HighPass").range(20, 20000).doc("the filter's corner");
    JAGE_FIELD(resonance).shown_when("type=LowPass|HighPass").range(0.1, 18).doc("the filter's Q; 0.7071 is flat up to the corner");
    JAGE_FIELD(send).shown_when("type=ReverbSend").range(0, 2).doc("the share sent, times the source's reverb_send");
    JAGE_FIELD(time_ms).shown_when("type=Echo").range(1, 2000).doc("between two repeats");
    JAGE_FIELD(feedback).shown_when("type=Echo").range(0, 0.95).doc("a repeat's level over the one before");
    JAGE_FIELD(damping_hz).shown_when("type=Echo").range(500, 20000).doc("the low-pass each repeat takes");
    JAGE_FIELD(ping_pong).shown_when("type=Echo").doc("a stereo clip's repeats change sides");
    JAGE_FIELD(hard).shown_when("type=Distortion").doc("clips hard instead of the soft tanh curve");
    JAGE_FIELD(drive_db).shown_when("type=Distortion").range(0, 48).doc("the gain into the clip");
    JAGE_FIELD(tone_hz).shown_when("type=Distortion").range(500, 20000).doc("a low-pass on the distorted sound");
    JAGE_FIELD(level_db).shown_when("type=Distortion").range(-24, 12).doc("the output level");
    JAGE_FIELD(rate_hz).shown_when("type=Chorus").range(0, 10).doc("the oscillator's rate");
    JAGE_FIELD(depth_ms).shown_when("type=Chorus").range(0, 10).doc("how far the delay swings");
    JAGE_FIELD(delay_ms).shown_when("type=Chorus").range(1, 40).doc("the delay it swings about");
    JAGE_FIELD(chorus_feedback).shown_when("type=Chorus").range(-0.9, 0.9).doc("the share fed back");
}
JAGE_SCHEMA_IMPL(AudioSourceEffects, 1, true) {
    JAGE_FIELD(effects).doc("the effects of the AudioSource's sounds, in order, before distance, occlusion and the bus; the first 8 apply");
}
JAGE_SCHEMA_IMPL(AudioListener, 1, true) {
    JAGE_FIELD(volume).range(0, 1).doc("the listener output gain, multiplied by AudioSettings.ListenerVolume");
    JAGE_FIELD(priority).doc("the enabled listener with the highest priority hears");
}
JAGE_STRUCT_IMPL(ZoneBusVolume, 1) {
    JAGE_FIELD(bus).inspector("picker=audio.bus").doc("the bus the entry pulls; empty: master");
    JAGE_FIELD(volume_db).range(-80, 24).doc("dB at full weight");
}
JAGE_SCHEMA_IMPL(AudioZone, 1, true) {
    JAGE_FIELD(shape).doc("Box, Sphere, or the entity's Collider (its body's convex colliders)");
    JAGE_FIELD(size).shown_when("shape=Box").doc("box edges in the entity's space, times its world scale");
    JAGE_FIELD(radius).shown_when("shape=Sphere").range(0, 1000000).doc("sphere radius, times the largest axis of the world scale");
    JAGE_FIELD(blend).range(0, 1000).doc("metres inside the surface over which the zone rises from 0 to 1; 0: full inside");
    JAGE_FIELD(falloff).doc("Smooth: smoothstep of depth over blend; Linear: the plain ratio");
    JAGE_FIELD(priority).doc("higher zones are applied over lower ones; equal priorities in entity order");
    JAGE_FIELD(behaviours).inspector("bit_foldouts=Reverb:1|Filter:2|Snapshot:4|Ambience:8|Bus Volumes:16|Surfaces:32").doc("the behaviours the zone enables: Reverb 1, Filter 2, Snapshot 4, Ambience 8, Bus Volumes 16, Surfaces 32");
    JAGE_FIELD(reverb).inspector("foldout=Reverb").doc("the reverb's preset; User takes the values below; Off silences the reverbs under it and takes no slot");
    JAGE_FIELD(decay).inspector("foldout=Reverb;show_if=reverb=User").range(0.1, 20).doc("User: RT60 seconds");
    JAGE_FIELD(wet_db).inspector("foldout=Reverb;show_if=reverb=User").range(-100, 6).doc("User: return level");
    JAGE_FIELD(damping).inspector("foldout=Reverb;show_if=reverb=User").range(0, 1).doc("User: high frequencies die faster");
    JAGE_FIELD(pre_delay).inspector("foldout=Reverb;show_if=reverb=User").range(0, 0.2).doc("User: seconds");
    JAGE_FIELD(filter_bus).inspector("foldout=Filter;picker=audio.bus").doc("the bus the filter acts on; empty: master");
    JAGE_FIELD(lowpass_hz).inspector("foldout=Filter").range(0, 22000).doc("low-pass cutoff at full weight; 0: off");
    JAGE_FIELD(highpass_hz).inspector("foldout=Filter").range(0, 22000).doc("high-pass cutoff at full weight; 0: off");
    JAGE_FIELD(gain_db).inspector("foldout=Filter").range(-80, 24).doc("gain at full weight");
    JAGE_FIELD(snapshot).inspector("foldout=Snapshot;picker=audio.snapshot").doc("a mixer snapshot without a weight curve, layered in by the zone's weight");
    JAGE_FIELD(snapshot_weight).inspector("foldout=Snapshot").range(0, 1).doc("the snapshot's weight at full zone weight");
    JAGE_FIELD(ambience).inspector("foldout=Ambience").doc("a sound group that loops while the listener is inside: 2D as a bed, 3D at the zone's entity");
    JAGE_FIELD(ambience_volume).inspector("foldout=Ambience").range(0, 1).doc("the ambience's gain at full weight");
    JAGE_FIELD(bus_volumes).inspector("foldout=Bus Volumes;table").doc("buses pulled by volume_db times the zone's weight; the first 8 apply");
    JAGE_FIELD(surface_override).inspector("foldout=Surfaces;picker=audio.surface").doc("a surface of the project's surface table that surface events play inside the zone where its weight is 0.5 or more; empty: the contact's own");
    JAGE_FIELD(surface_volume_db).inspector("foldout=Surfaces").range(-80, 24).doc("surface events' level at full weight");
    JAGE_FIELD(surface_lowpass_hz).inspector("foldout=Surfaces").range(0, 22000).doc("a low-pass on surface events at full weight; 0: off");
    JAGE_FIELD(surface_pitch).inspector("foldout=Surfaces").range(0.25, 4).doc("surface events' pitch factor at full weight");
    JAGE_FIELD(chain).inspector("foldout=Reverb").doc("an effect chain document (*.effectchain.json) the zone's reverb slot runs in place of the preset: a convolution room, an echo");
}
JAGE_SCHEMA_IMPL(AudioRoom, 1, true) {
    JAGE_FIELD(wall_transmission_db).range(-120, 0).doc("what passes straight through its walls when no portal chain reaches the listener; -80 and below is silence");
    JAGE_FIELD(wall_lowpass_hz).range(0, 22000).doc("the low-pass of sound through its walls; 0: the voice's occluded_lowpass_hz");
    JAGE_FIELD(arrival_send).range(0, 1).doc("how much of the sound arriving through portals excites this room's reverb");
}
JAGE_SCHEMA_IMPL(AudioPortal, 1, true) {
    JAGE_FIELD(size).doc("the opening's width and height in the entity's xy plane, times its world scale; +z is its front");
    JAGE_FIELD(depth).range(0, 100).doc("the wall's thickness; the room on each side is looked up half of it in front and behind");
    JAGE_FIELD(front_room).doc("the AudioRoom on the front side; empty: the room found there, outside when none");
    JAGE_FIELD(back_room).doc("the AudioRoom on the back side; empty: the room found there, outside when none");
    JAGE_FIELD(open).range(0, 1).doc("0 closed to 1 open, written by the game (a door)");
    JAGE_FIELD(open_db).range(-80, 12).doc("the gain through it when open");
    JAGE_FIELD(closed_db).range(-120, 12).doc("the gain through it when closed; -80 and below cuts the way");
    JAGE_FIELD(closed_lowpass_hz).range(0, 22000).doc("the low-pass through it when closed; open is unfiltered");
    JAGE_FIELD(min_distance).range(0, 1000000).doc("a room's reverb heard through it is full within this distance");
    JAGE_FIELD(max_distance).range(0, 1000000).doc("and fades logarithmically to this distance");
}
JAGE_SCHEMA_IMPL(SurfaceFootsteps, 1, true) {
    JAGE_FIELD(source).doc("Stride: a step every stride of a grounded CharacterMotor; Contacts: a foot contact rising above 0.5 (FootLock); Events: the animation event named below");
    JAGE_FIELD(walk_stride).shown_when("source=Stride").range(0.05, 10).doc("metres per step at or below the motor's walk speed");
    JAGE_FIELD(run_stride).shown_when("source=Stride").range(0.05, 10).doc("metres per step above the motor's walk speed");
    JAGE_FIELD(event).shown_when("source=Events").doc("the animation event that is a step");
    JAGE_FIELD(volume).range(0, 4).doc("the steps' volume; landings map their speed through the table's kinds");
    JAGE_FIELD(table).doc("a surface table document; empty: the project's assets/audio/main.surfacetable.json");
}
JAGE_SCHEMA_IMPL(AudioOccluder, 1, true) {
    JAGE_FIELD(center).doc("box centre in the entity's frame");
    JAGE_FIELD(size).doc("box size in the entity's frame");
    JAGE_FIELD(layers).doc("layer bits occlusion and probing rays test");
}
JAGE_SCHEMA_IMPL(AudioEnvironmentProbe, 1, true) {
    JAGE_FIELD(distance).range(0.1, 10000).doc("ray length; the mean free path of an open field");
    JAGE_FIELD(ray_count).range(4, 64).doc("rays in one fan around the listener");
    JAGE_FIELD(rays_per_frame).range(1, 64);
    JAGE_FIELD(smoothing).range(0.01, 10).doc("seconds the reverb follows a new estimate in");
    JAGE_FIELD(layers);
}

namespace {
namespace json = jage::core::json;

double number_or(const json::Value* v, double fallback) { return v != nullptr && v->is_number() ? v->as_double() : fallback; }
double largest_scale(const json::Value& entity) {
    const json::Value* t = entity.find("components") != nullptr ? entity.find("components")->find("Transform") : nullptr;
    const json::Value* sc = t != nullptr ? t->find("scale") : nullptr;
    if (sc == nullptr || sc->type() != json::Type::Array || sc->as_array().size() != 3) return 1;
    double m = 0;
    for (const json::Value& c : sc->as_array()) m = std::max(m, std::fabs(number_or(&c, 1)));
    return m > 0 ? m : 1;
}
// A ReverbZone (full inside min_distance, none beyond max_distance, ignoring scale) as the AudioZone sphere it sounds like.
json::Value audio_zone_of(const json::Value& old, double scale) {
    const double lo = number_or(old.find("min_distance"), 10), hi = number_or(old.find("max_distance"), 15);
    json::Object z;
    z.emplace_back("$v", json::Value(static_cast<std::int64_t>(1)));
    z.emplace_back("shape", json::Value(std::string("Sphere")));
    z.emplace_back("radius", json::Value(hi / scale));
    z.emplace_back("blend", json::Value(std::max(0.0, hi - lo)));
    z.emplace_back("falloff", json::Value(std::string("Linear")));
    z.emplace_back("behaviours", json::Value(static_cast<std::int64_t>(jage::audio::kZoneReverb)));
    if (const json::Value* p = old.find("preset")) z.emplace_back("reverb", *p);
    else z.emplace_back("reverb", json::Value(std::string("Generic")));
    z.emplace_back("decay", json::Value(number_or(old.find("decay"), 1.5)));
    z.emplace_back("wet_db", json::Value(number_or(old.find("wet_db"), -6)));
    z.emplace_back("damping", json::Value(number_or(old.find("damping"), 0.5)));
    z.emplace_back("pre_delay", json::Value(number_or(old.find("pre_delay"), 0.01)));
    // what the old component did not declare stays data of the new one
    if (old.type() == json::Type::Object) for (const auto& [name, value] : old.as_object()) {
        const std::string& key = name;
        if (key == "preset" || key == "min_distance" || key == "max_distance" || std::ranges::any_of(z, [&key](const auto& member) { return member.first == key; })) continue;
        z.emplace_back(key, value);
    }
    return json::Value(std::move(z));
}
// "<prefix>ReverbZone/<field>" overrides as "<prefix>AudioZone/<field>"; the scale inside the prefab is not visible here.
void migrate_zone_overrides(json::Value& overrides, const std::string& where) {
    json::Object out;
    struct Pair { std::string prefix; const json::Value* lo = nullptr; const json::Value* hi = nullptr; };
    std::vector<Pair> pairs;
    auto pair_of = [&](const std::string& prefix) -> Pair& {
        for (Pair& p : pairs) if (p.prefix == prefix) return p;
        pairs.push_back(Pair{prefix});
        return pairs.back();
    };
    for (const auto& [path, value] : overrides.as_object()) {
        const std::size_t at = path.find("ReverbZone/");
        if (at == std::string::npos || (at > 0 && path[at - 1] != '/')) continue;
        const std::string field = path.substr(at + 11);
        if (field == "min_distance") pair_of(path.substr(0, at)).lo = &value;
        else if (field == "max_distance") pair_of(path.substr(0, at)).hi = &value;
    }
    for (auto& [path, value] : overrides.as_object()) {
        const std::size_t at = path.find("ReverbZone/");
        if (at == std::string::npos || (at > 0 && path[at - 1] != '/')) { out.emplace_back(path, std::move(value)); continue; }
        const std::string prefix = path.substr(0, at), field = path.substr(at + 11);
        if (field == "min_distance") continue;
        if (field == "max_distance") continue;
        out.emplace_back(prefix + "AudioZone/" + (field == "preset" ? std::string("reverb") : field), std::move(value));
    }
    for (const Pair& p : pairs) {
        if (p.hi != nullptr) out.emplace_back(p.prefix + "AudioZone/radius", json::Value(number_or(p.hi, 15)));
        if (p.hi != nullptr && p.lo != nullptr) out.emplace_back(p.prefix + "AudioZone/blend", json::Value(std::max(0.0, number_or(p.hi, 15) - number_or(p.lo, 10))));
        std::string why = "the override of " + p.prefix + "ReverbZone in " + where;
        if (p.hi != nullptr && p.lo != nullptr) why += " became AudioZone radius and blend; the scale inside the prefab is not visible here: check the zone's size";
        else why += " names one distance; the prefab's other distance and its scale are not visible here: check the zone's radius and blend";
        jage::core::emit(jage::core::Severity::Warning, "audio", why);
    }
    overrides = json::Value(std::move(out));
}
void migrate_reverb_zones(json::Value& entity, double scale) {
    if (entity.type() != json::Type::Object) return;
    const double here = scale * largest_scale(entity);
    if (json::Value* comps = entity.find("components"); comps != nullptr && comps->type() == json::Type::Object)
        if (const json::Value* old = comps->find("ReverbZone")) {
            json::Value zone = audio_zone_of(*old, here);
            comps->erase("ReverbZone");
            comps->set("AudioZone", std::move(zone));
        }
    if (json::Value* prefab = entity.find("prefab"))
        if (json::Value* ov = prefab->find("overrides"); ov != nullptr && ov->type() == json::Type::Object) {
            const json::Value* id = entity.find("id");
            migrate_zone_overrides(*ov, "entity " + (id != nullptr && id->type() == json::Type::String ? id->as_string() : std::string("?")));
        }
    if (json::Value* children = entity.find("children"); children != nullptr && children->type() == json::Type::Array)
        for (json::Value& c : children->as_array()) migrate_reverb_zones(c, here);
}
void migrate_scene_format_2(json::Value& file, bool is_scene_file) {
    if (!is_scene_file) migrate_reverb_zones(file, 1);
}
[[maybe_unused]] const bool kReverbZoneMigrate = (jage::scene::register_format_migration(2, &migrate_scene_format_2), true);
}  // namespace

namespace jage::audio {
void link_components() noexcept {}
}  // namespace jage::audio

using VoiceSpeaker = jage::audio::VoiceSpeaker;
JAGE_SCHEMA_IMPL(VoiceSpeaker, 1, true) {
    JAGE_FIELD(player).doc("the remote player's connection id");
    JAGE_FIELD(seat).range(0, 4).doc("the local audio menu slot, zero for component controls alone");
    JAGE_FIELD(volume).range(0, 2);
    JAGE_FIELD(range).range(1, 1000).doc("proximity radius in metres");
    JAGE_FIELD(mute);
    JAGE_FIELD(radio).doc("the radio bus bypasses distance and walls");
}
