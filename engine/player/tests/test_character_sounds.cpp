// The player library's hand-over of animation to audio (manual 30, "Drive a character").
#include <algorithm>
#include <string>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/soundscape.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace a = jage::audio;
namespace an = jage::animation;

namespace {
// The mixer without a device and a group of one flat sound.
a::GroupId start_sound(const char* name) {
    jage::scene::link_builtin_components();
    an::link_animation_components();
    a::link_components();
    a::Engine& mixer = a::engine();
    mixer.stop();
    a::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(mixer.start(desc, error));
    mixer.reset();
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(48000, 0.25f);
    a::SoundGroupDesc g;
    g.id = name;
    g.params.spatial = a::SpatialMode::TwoD;
    g.variations.push_back({a::make_clip(pcm, a::ClipFormat::Float32, name, error)});
    return mixer.define_group(g);
}
void cue(a::CharacterSoundProfile& profile, const char* event, const char* group) {
    a::CharacterSoundCue& c = profile.cues.emplace_back();
    c.event = jage::schema::intern(event);
    c.group = jage::schema::intern(group);
    profile.water_depth = 0;
}
// The cues of three frames of two steps, with a marker in the first step of each.
int cues_of_three_frames() {
    const a::GroupId gear = start_sound("gear");
    a::Engine& mixer = a::engine();
    std::string error;
    int sounded = 0;
    {
        jage::ecs::World world;
        a::attach_world(world);
        (void)world.create<jage::scene::Transform, a::AudioListener>();
        const jage::ecs::Entity hero = world.create<jage::scene::Transform, jage::animation::AnimationEvents, a::CharacterSoundProfile>();
        cue(*world.get<a::CharacterSoundProfile>(hero), "draw", "gear");
        jage::sim::Simulation sim(world, 60);
        // stands in for animation.tick: a marker in every first step of two
        jage::ecs::Entity target = hero;
        jage::sim::System marks;
        marks.name = "test.marks";
        marks.group = jage::sim::Group::Predicted;
        marks.order = -1000;
        marks.writes = {jage::ecs::type_id<jage::animation::AnimationEvents>()};
        marks.user = &target;
        marks.main = [](jage::ecs::World& w, const jage::sim::Tick& tick, void* user) {
            auto& events = *w.get<jage::animation::AnimationEvents>(*static_cast<jage::ecs::Entity*>(user));
            events.tick = static_cast<std::uint32_t>(tick.step);
            events.events.clear();
            if (tick.step % 2 == 1) events.events.emplace_back().name = jage::schema::intern("draw");
        };
        JAGE_CHECK(sim.add(std::move(marks), &error) != jage::sim::kNoSystem);
        (void)sim.run(sim.step() % 2);
        for (int f = 0; f < 3; ++f) { (void)sim.run(2); a::host_frame(1.0 / 30); }
        sounded = mixer.active_voices(gear);
        a::detach_world(world);
    }
    mixer.stop();
    return sounded;
}
// player.foot_contacts as the player declares it, or with a phase, which no system that runs once a frame may have.
bool contacts_refused = false;
void declare_foot_contacts(bool refused) {
    contacts_refused = refused;
    jage::schema::register_system("player.foot_contacts", "player", [](jage::schema::SystemBuilder& s) {
        s.group(jage::schema::SystemGroup::Presentation).order(550).phase(contacts_refused ? 1u : 0u).reads<a::SurfaceFootsteps, an::FootLock>();
    });
}
}  // namespace

// Bug: AnimationEvents holds one step's markers and the soundscape read it once a frame, so at 30 frames a second half the cues never sounded.
JAGE_TEST(character_sounds, a_marker_of_a_frames_first_step_sounds) {
    const int cues = cues_of_three_frames();
    std::printf("    three frames of two steps: %d cues\n", cues);
    JAGE_CHECK(cues == 3);
}

// Bug: with player.foot_contacts refused, player.foot_events ran on and wrote its count into memory that was given back.
JAGE_TEST(character_sounds, where_the_foot_contacts_are_refused_the_foot_events_stay_out_too) {
    declare_foot_contacts(true);
    const int without = cues_of_three_frames();
    declare_foot_contacts(false);
    const int with = cues_of_three_frames();
    std::printf("    without the foot contacts: %d cues, with them again: %d\n", without, with);
    JAGE_CHECK(without == 0 && with == 3);
}

// Bug: animation.modifiers and the system that hands events to audio stood at one order, so the signal of a modifier came after the hand-over and was gone in the next step.
JAGE_TEST(character_sounds, a_signal_of_a_movement_modifier_sounds_once) {
    const a::GroupId breath = start_sound("breath");
    a::Engine& mixer = a::engine();
    an::reset_system();
    an::Skeleton rig;
    rig.names = {"Hips"};
    rig.parents = {-1};
    rig.rest = {an::Bone{}};
    an::Avatar avatar;
    avatar.skeleton = rig;
    an::register_avatar(0x51, avatar);
    an::ClipSource still;
    still.name = "still";
    still.duration = 1;
    still.settings.loop = true;
    an::register_clip(0x52, an::compress(still, {}, &rig));
    an::Graph graph;
    an::MoveModifier tired;
    std::vector<std::string> issues;
    const auto read = [](const char* text) {
        jage::core::json::Value v;
        jage::core::json::ParseError fault;
        JAGE_CHECK(jage::core::json::parse(text, v, fault));
        return v;
    };
    JAGE_CHECK(an::graph_from_json(read(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"still","clip":"0000000000000052"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Still","states":[{"name":"Still","motion":0}]}}]})"), graph, issues));
    JAGE_CHECK(an::modifier_from_json(read(R"({"format":"jage-move-modifier","name":"tired","in":0.3,"parts":[{"kind":"signal","event":"breath"}]})"), tired, issues) && issues.empty());
    an::register_graph(0x53, graph);
    an::register_modifier(0x54, tired);
    {
        jage::ecs::World world;
        a::attach_world(world);
        (void)world.create<jage::scene::Transform, a::AudioListener>();
        const jage::ecs::Entity hero = world.create<jage::scene::Transform, an::Animator, a::CharacterSoundProfile, jage::replication::Simulated>();
        world.get<an::Animator>(hero)->graph.id = 0x53;
        world.get<an::Animator>(hero)->avatar.id = 0x51;
        cue(*world.get<a::CharacterSoundProfile>(hero), "breath", "breath");
        jage::sim::Simulation sim(world, 60);
        (void)sim.run(4);
        JAGE_CHECK(mixer.active_voices(breath) == 0 && an::put_modifier(world, hero, 0x54));
        int voices = 0;
        std::ptrdiff_t told = 0;
        const an::MoveModifiers put = *world.get_read<an::MoveModifiers>(hero);
        // frames of two steps, of none and of one, and a correction that runs the step of the start five times again
        for (const std::uint64_t steps : {2u, 0u, 1u, 2u, 0u}) {
            (void)sim.run(steps);
            for (int k = 0; k < 5; ++k) {
                *world.get<an::MoveModifiers>(hero) = put;
                sim.predict(sim.step() - 1);
                told += std::ranges::count(world.get_read<an::AnimationEvents>(hero)->events, jage::schema::intern("breath"), &an::AnimationEventRecord::name);
            }
            a::host_frame(1.0 / 30);
            voices = std::max(voices, mixer.active_voices(breath));
        }
        std::printf("    one start, told in %td steps that ran again: %d voices\n", told, voices);
        JAGE_CHECK(voices == 1 && told == 25);
        a::detach_world(world);
    }
    an::reset_system();
    mixer.stop();
}
