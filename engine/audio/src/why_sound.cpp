#include "why_fields.hpp"

#include <cmath>
#include <mutex>

#include "jage/audio/audio.hpp"
#include "jage/audio/director_lock.hpp"
#include "jage/audio/spatial.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor::why {
namespace {
void sound(WhyQuery& q) {
    auto& s = q.session;
    const auto source = q.component("AudioSource");
    const auto id = q.object.id;
    if (!present(source)) {
        q.cause("sound.source", "Audio Source", q.name() + " has no Audio Source. Add one and choose its Clip.", "Add Audio Source", "component.add",
                Value(Object{{"id", Value(id.str())}, {"type", Value("AudioSource")}}));
        return;
    }
    const auto clip = text(source, "clip");
    const bool group = !none(text(source, "group"));
    const auto asset = q.asset(group ? text(source, "group") : clip);
    const std::string field = group ? "Group" : "Clip";
    if (asset == WhyQuery::Asset::Loading)
        q.pending("sound.loading", field, q.name() + " is still loading its " + field + ".");
    else if (asset != WhyQuery::Asset::Ready)
        q.cause("sound.clip", field, q.name() + " has no playable " + field + ". Choose one on Audio Source.");
    if (number(source, "volume", 1) == 0)
        q.change("sound.volume", "AudioSource", "volume", Value(1.0), q.name() + " is silent because Volume is zero.", "Set Volume to 1");
    if (flag(source, "mute"))
        q.change("sound.muted", "AudioSource", "mute", Value(false), q.name() + " has Mute turned on.", "Turn Off Mute");

    auto* world = s.world();
    schema::Vec3 listener{};
    bool heard = false;
    if (world) heard = audio::world_listener(*world, listener);
    else {
        double priority = 0;
        for (const auto candidate : q.doc.all()) {
            const auto* e = q.doc.find(candidate);
            if (!e || (!e->prefab && !e->components.contains("AudioListener"))) continue;
            const auto mic = q.component(*e, "AudioListener");
            if (!present(mic) || (heard && number(mic, "priority") <= priority)) continue;
            bool on = true;
            for (auto* parent = e; parent; parent = q.doc.find(parent->parent))
                if (!entity_enabled(q.doc, parent->id)) { on = false; break; }
            if (!on) continue;
            heard = true;
            priority = number(mic, "priority");
            listener = prefab_world_matrix(s, q.doc, candidate).transform_point({0, 0, 0});
        }
    }
    if (!heard) {
        q.cause("sound.listener", "Audio Listener", q.name() + " has no active Audio Listener. Adding one here makes this object the listening point.",
                "Add Audio Listener", "component.add", Value(Object{{"id", Value(id.str())}, {"type", Value("AudioListener")}}));
    }
    const std::unique_lock lock(audio::director_mutex(), std::try_to_lock);
    if (!lock.owns_lock()) { q.pending("sound.mix", "Bus", "The mixer is updating " + q.name() + "."); return; }
    auto& mix = audio::engine();
    const auto voice = world ? mix.voice(audio::source_voice(*world, s.play_entity(id).id())) : audio::VoiceState{};
    auto bus = text(source, "bus");
    if (bus.empty() || mix.find_bus(bus) == 0xFFFFFFFFu) bus = "master";
    bool silent = false, master = false;
    for (const auto& b : mix.buses()) {
        if (b.id == bus) silent = b.mute || b.effective == 0;
        if (b.id == "master") master = b.mute || b.effective == 0;
    }
    if (master)
        q.cause("sound.bus", "Bus", q.name() + " goes through the silent master Bus. Check its Volume and Mute in Audio.", "Open Audio",
                "window.show", Value(Object{{"panel", Value("audio")}}));
    else if (silent)
        q.change("sound.bus", "AudioSource", "bus", Value("master"), q.name() + " goes through the silent Bus " + bus + ". Using master bypasses its effects.", "Use Master");
    if (heard && number(source, "spatial_blend") == 1) {
        const auto at = (world ? scene::world_matrix(*world, s.play_entity(id)) : prefab_world_matrix(s, q.doc, id)).transform_point({0, 0, 0});
        const float distance = std::hypot(at.x - listener.x, at.y - listener.y, at.z - listener.z);
        const auto law = text(source, "rolloff") == "Linear" ? audio::Rolloff::Linear : audio::Rolloff::Logarithmic;
        const float gain = voice.active ? voice.distance_gain : audio::distance_gain(law, distance, static_cast<float>(number(source, "min_distance", 1)),
                                                                                   static_cast<float>(number(source, "max_distance", 500)));
        if (gain == 0)
            q.change("sound.distance", "AudioSource", "max_distance", Value(static_cast<double>(distance) * 2 + 1),
                     q.name() + " is too far from the listener. Raising Max Distance lets it carry farther.", "Raise Max Distance");
    }
    if (!q.findings.empty()) return;
    if (!world) { q.cause("sound.stopped", "Play", "Play is stopped. Start it to hear " + q.name() + ".", "Play", "play.start"); return; }
    if (!voice.active) {
        q.change("sound.inactive", "AudioSource", "playing", Value(true), q.name() + " has no active sound in the mixer.", "Turn On Playing");
        return;
    }
    q.proof = Value(Object{{"gain", Value(static_cast<double>(voice.current_gain))}, {"bus", Value(bus)}, {"real", Value(voice.real)}});
    if (voice.real && voice.current_gain > 0) q.observed = "The mixer is playing " + q.name() + " on " + bus + " at gain " + std::to_string(voice.current_gain) + ".";
    else q.cause("sound.voice", "Audio Source", "The mixer gives " + q.name() + " no audible voice.");
}
JAGE_REGISTER(object_check_registry, ObjectCheck{"sound", "10.source", &sound});
}  // namespace
}  // namespace jage::editor::why
