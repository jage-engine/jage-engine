// The player library's surface systems: animation's foot events and foot contacts handed to audio's surface events (manual 30).
#include <array>
#include <memory>
#include <string>

#include "jage/animation/components.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/soundscape.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

namespace jage::player {
namespace {

// After each animation.modifiers: the step's named events of entities whose steps come from Events, keyed by the step's tick. `heard`: the number of the signal handed over last.
void foot_events(ecs::World& w, std::uint64_t& heard) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<audio::SurfaceFootsteps>(), ecs::type_id<animation::AnimationEvents>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks()) {
        const auto feet = v.get_read<audio::SurfaceFootsteps>();
        const auto events = v.get_read<animation::AnimationEvents>();
        const auto entities = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i) || feet[i].source != audio::FootstepSource::Events || feet[i].event.empty()) continue;
            for (std::size_t k = 0; k < events[i].events.size(); ++k)
                if (events[i].events[k].name == feet[i].event && events[i].events[k].kind == animation::AnimationEventKind::Moment) { audio::queue_foot_event(w, entities[i].id(), events[i].tick); break; }
        }
    }
    // the markers a character's sound profile may name: AnimationEvents holds this step's alone, a frame may run several
    ecs::Query characters(w, ecs::QueryDesc{{ecs::type_id<audio::CharacterSoundProfile>(), ecs::type_id<animation::AnimationEvents>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : characters.chunks()) {
        const auto events = v.get_read<animation::AnimationEvents>();
        for (std::uint32_t i = 0; i < v.count; ++i) if (v.enabled(i)) audio::queue_character_markers(w, v.entities()[i], events[i]);
    }
    // what began and ended comes from the machine's own list: a step that runs again tells it again in AnimationEvents
    for (const animation::SignalShown& s : animation::signals_shown(w, heard)) {
        heard = s.number;
        if (s.weight > 0 && w.alive(s.figure) && w.has<audio::CharacterSoundProfile>(s.figure)) audio::queue_character_signal(w, s.figure, s.name);
    }
}

// Once a frame: the two foot contact levels of entities whose steps come from Contacts; audio raises a step where one rises above 0.5.
void foot_contacts(ecs::World& w) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<audio::SurfaceFootsteps>(), ecs::type_id<animation::FootLock>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks()) {
        const auto feet = v.get_read<audio::SurfaceFootsteps>();
        const auto entities = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i) || feet[i].source != audio::FootstepSource::Contacts) continue;
            std::array<float, 2> contact{};
            if (animation::foot_contacts(w, entities[i], contact)) audio::report_foot_contacts(w, entities[i].id(), contact[0], contact[1]);
        }
    }
}

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    std::string error;
    // the contacts first: no system stays behind that writes to what is given back here
    sim::System contacts = sim::declared("player.foot_contacts");
    contacts.main = [](ecs::World& w, const sim::Tick&, void*) { foot_contacts(w); };
    if (simulation.add(std::move(contacts), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "player", "player.foot_contacts: " + error); return nullptr; }
    sim::System events = sim::declared("player.foot_events");
    auto heard = std::make_shared<std::uint64_t>(0);
    events.user = heard.get();
    events.main = [](ecs::World& w, const sim::Tick&, void* user) { foot_events(w, *static_cast<std::uint64_t*>(user)); };
    if (simulation.add(std::move(events), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "player", "player.foot_events: " + error); return nullptr; }
    return heard;
}

}  // namespace

}  // namespace jage::player

JAGE_SYSTEM("player.foot_events", "player") {
    s.group(jage::schema::SystemGroup::Predicted).order(-998).reads<jage::audio::SurfaceFootsteps, jage::audio::CharacterSoundProfile, jage::animation::AnimationEvents>()
        .doc("after animation.tick and animation.modifiers, which both write events: the step's animation event a SurfaceFootsteps names, handed with its tick to audio's surface events, which drop a tick they took, the markers of a CharacterSoundProfile to its cues, and what parts of movement modifiers began and ended from the machine's own list, once each (manual 30)");
}
JAGE_SYSTEM("player.foot_contacts", "player") {
    s.group(jage::schema::SystemGroup::Presentation).order(550).reads<jage::audio::SurfaceFootsteps, jage::animation::FootLock>()
        .doc("once a frame: the foot contacts of animation::foot_contacts for a SurfaceFootsteps of source Contacts; a contact rising above 0.5 is a step (manual 30)");
}

static const jage::schema::Registration jage_player_foot_registration{[] { jage::sim::register_world_systems(&jage::player::attach); }};
