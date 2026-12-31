// Surface events (manual 30, "Surface table and events"): one test per acceptance line of the surface table, its events and the zones' share.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/types.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/test.hpp"
#include "director.hpp"

namespace a = jage::audio;
namespace ph = jage::physics;
namespace sc = jage::schema;
namespace ec = jage::ecs;

namespace {

// the motor's translation unit registers CharacterMotor: referenced here so the test links it
bool (*volatile g_motor_step)(ec::World&, ec::Entity, const ph::MotorInput&, float) = &ph::motor_step;

constexpr std::uint64_t kStone = 0x5f0a0d0000000201ull, kMetal = 0x5f0a0d0000000202ull, kGrass = 0x5f0a0d0000000203ull, kCarpet = 0x5f0a0d0000000204ull;

a::Engine& offline() {
    a::Engine& e = a::engine();
    if (!e.running() || e.device_info().backend != "offline") {
        a::EngineDesc d;
        d.device = "offline";
        std::string error;
        JAGE_CHECK(e.start(d, error));
    }
    e.reset();
    a::clear_surface_tables();
    a::set_surface_moisture(0);
    a::Listener l;
    e.set_listener(l, true);
    return e;
}

a::ClipRef tone(float hz, float seconds, const std::string& name) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(static_cast<std::size_t>(48000 * seconds));
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.2f * std::sin(static_cast<float>(i) * hz * 6.2831853f / 48000.0f);
    std::string error;
    return a::make_clip(c, a::ClipFormat::Pcm16, name, error);
}

// a group "t/<name>" of `variations` tones; a looping one for slides
std::string group(a::Engine& e, const std::string& name, int variations = 1, bool loop = false) {
    a::SoundGroupDesc g;
    g.id = "t/" + name;
    g.params.loop = loop;
    g.params.max_distance = 100;
    g.voice_limit = 32;
    for (int v = 0; v < variations; ++v) g.variations.push_back(a::Variation{tone(300.0f + 50.0f * static_cast<float>(v), loop ? 1.0f : 0.2f, g.id + "#" + std::to_string(v))});
    (void)e.define_group(g);
    return g.id;
}

// each surface's every kind a group of its own; `wet` has distinct dry, damp and wet groups for walking
void table(a::Engine& e, std::initializer_list<const char*> surfaces) {
    a::SurfaceTable t;
    t.default_surface = *surfaces.begin();
    t.kinds[static_cast<std::size_t>(a::SurfaceKind::Land)] = a::SurfaceKindRange{true, 1, 8, 0.3f, 1};
    t.kinds[static_cast<std::size_t>(a::SurfaceKind::Impact)] = a::SurfaceKindRange{true, 0.5f, 10, 0.1f, 1};
    t.kinds[static_cast<std::size_t>(a::SurfaceKind::Slide)] = a::SurfaceKindRange{true, 0.2f, 6, 0.2f, 0.8f};
    for (const char* s : surfaces) {
        a::SurfaceDesc sd;
        sd.id = s;
        for (std::size_t k = 0; k < a::kSurfaceKinds; ++k) {
            const std::string kind(a::surface_kind_name(static_cast<a::SurfaceKind>(k)));
            const bool slide = k == static_cast<std::size_t>(a::SurfaceKind::Slide);
            if (sd.id == "wet" && k == 0) {
                for (std::size_t st = 0; st < 3; ++st) sd.kinds[k].stops[st] = a::SurfaceStop{group(e, sd.id + "-" + kind + "-" + std::to_string(st)), 1};
                continue;
            }
            sd.kinds[k].stops[0] = a::SurfaceStop{group(e, sd.id + "-" + kind, sd.id == "varied" ? 4 : 1, slide), 1};
        }
        t.surfaces.push_back(std::move(sd));
    }
    a::set_surface_table(t, 0, {});
}

void bind_surfaces() {
    ph::bind_material(kStone, ph::MaterialValues{sc::intern("stone"), 0.7f, 0.1f});
    ph::bind_material(kMetal, ph::MaterialValues{sc::intern("metal"), 0.4f, 0.2f});
    ph::bind_material(kGrass, ph::MaterialValues{sc::intern("grass"), 0.6f, 0.1f});
    ph::bind_material(kCarpet, ph::MaterialValues{sc::intern("carpet"), 0.8f, 0.05f});
}

// the group ids of the engine's active voices with their volume scales and low-passes
struct Playing { std::string group; float volume = 0, lowpass = 0; std::string clip; };
std::vector<Playing> playing(a::Engine& e) {
    std::vector<Playing> out;
    const a::Engine::Impl& m = e.impl();
    for (const auto& v : m.pool) {
        if (!v.active) continue;
        const a::SoundGroupDesc* g = e.group(v.group);
        out.push_back(Playing{g != nullptr ? g->id : std::string(), v.volume_scale, v.lowpass, v.clip != nullptr ? a::clip_info(*v.clip).name : std::string()});
    }
    return out;
}

std::vector<a::SurfaceEventRecord> events_since(std::size_t& seen) {
    const std::vector<a::SurfaceEventRecord> all = a::recent_surface_events(1e9);
    std::vector<a::SurfaceEventRecord> fresh(all.begin() + static_cast<std::ptrdiff_t>(std::min(seen, all.size())), all.end());
    seen = all.size();
    return fresh;
}
std::string surface_of(const a::SurfaceEventRecord& r, std::uint32_t i = 0) { return i < r.contact.count ? std::string(sc::intern_text(r.contact.surface[i])) : std::string(); }

// A world with a walker: Transform, CharacterMotor (grounded, standing on `material`) and SurfaceFootsteps.
struct Walker {
    ec::World world;
    ec::Entity entity;
    jage::scene::TransformSystem transforms;
    std::uint64_t step = 0;
    double seconds = 1.0 / 60;
    explicit Walker(std::uint64_t material, a::FootstepSource source = a::FootstepSource::Stride) {
        jage::scene::link_builtin_components();
        ph::link_physics_components();
        a::link_components();
        JAGE_CHECK(g_motor_step != nullptr && sc::find_type("CharacterMotor") != nullptr && sc::find_type("SurfaceFootsteps") != nullptr);
        entity = world.create<jage::scene::Transform, ph::CharacterMotor, a::SurfaceFootsteps>();
        ph::CharacterMotor& m = *world.get<ph::CharacterMotor>(entity);
        m.grounded = true;
        m.ground_material.id = material;
        m.velocity = {1.2f, 0, 0};
        a::SurfaceFootsteps& f = *world.get<a::SurfaceFootsteps>(entity);
        f.source = source;
        f.walk_stride = 0.5f;
    }
    void at(float x) {
        world.get<jage::scene::Transform>(entity)->position = {x, 0, 0};
        (void)transforms.update(world);
    }
    void frame() { a::surfaces_frame(world, ++step, seconds); }
    // frames 0.12 m apart: no stride boundary falls within rounding of a frame's distance
    void walk(float from, float to) {
        for (int k = 0; from + 0.12f * static_cast<float>(k) <= to + 1e-4f; ++k) { at(from + 0.12f * static_cast<float>(k)); frame(); }
    }
};

}  // namespace

// Acceptance: a motor walking from stone onto metal plays the stone profile and then the metal profile at the stride.
JAGE_TEST(surfaces, a_motor_walking_from_stone_onto_metal_plays_each_profile_at_the_stride) {
    a::Engine& e = offline();
    table(e, {"stone", "metal"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone);
    w.walk(0, 1.2f);
    w.world.get<ph::CharacterMotor>(w.entity)->ground_material.id = kMetal;
    w.walk(1.32f, 2.4f);
    const std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    std::vector<std::string> order;
    for (const a::SurfaceEventRecord& r : ev) order.push_back(surface_of(r));
    std::string line;
    for (const std::string& s : order) line += s + " ";
    std::printf("    steps: %s\n", line.c_str());
    JAGE_CHECK(order.size() == 4);
    JAGE_CHECK(order.size() == 4 && order[0] == "stone" && order[1] == "stone" && order[2] == "metal" && order[3] == "metal");
    for (const a::SurfaceEventRecord& r : ev) JAGE_CHECK(r.kind == a::SurfaceKind::FootstepWalk && r.voices == 1);
    bool metal_voice = false;
    for (const Playing& p : playing(e)) metal_voice |= p.group == "t/metal-footstep_walk";
    JAGE_CHECK(metal_voice);
}

// Acceptance: on a border of two surfaces both play with the gains mix_surface gives for the contact's weights.
JAGE_TEST(surfaces, a_border_plays_both_surfaces_with_the_gains_mix_surface_gives) {
    a::Engine& e = offline();
    table(e, {"grass", "stone"});
    a::SurfaceEventDesc d;
    d.contact.include(sc::intern("grass"), 0.25f);
    d.contact.include(sc::intern("stone"), 0.75f);
    d.strength = 0.8f;
    JAGE_CHECK(a::play_surface_event(d) == 2);
    const a::SurfaceLayer layers[2] = {{0.25f, {1, 1}, {}, {}}, {0.75f, {2, 1}, {}, {}}};
    const a::SurfaceMix mix = a::mix_surface(layers, 0);
    float grass = 0, stone = 0;
    for (const Playing& p : playing(e)) {
        if (p.group == "t/grass-footstep_walk") grass = p.volume;
        if (p.group == "t/stone-footstep_walk") stone = p.volume;
    }
    std::printf("    grass %.4f (mix %.4f), stone %.4f (mix %.4f), times the strength 0.8\n", static_cast<double>(grass), static_cast<double>(mix.voices[0].gain), static_cast<double>(stone), static_cast<double>(mix.voices[1].gain));
    JAGE_CHECK(mix.count == 2);
    JAGE_CHECK(std::fabs(grass - 0.8f * mix.voices[0].gain) < 1e-5f && std::fabs(stone - 0.8f * mix.voices[1].gain) < 1e-5f);
}

// Acceptance: a moisture of 0.5 plays the damp stop alone.
JAGE_TEST(surfaces, a_moisture_of_one_half_plays_the_damp_stop) {
    a::Engine& e = offline();
    table(e, {"wet"});
    a::SurfaceEventDesc d;
    d.contact.include(sc::intern("wet"), 1);
    d.moisture = 0.5f;
    JAGE_CHECK(a::play_surface_event(d) == 1);
    const std::vector<Playing> p = playing(e);
    JAGE_CHECK(p.size() == 1 && p[0].group == "t/wet-footstep_walk-1" && std::fabs(p[0].volume - 1) < 1e-5f);
    a::set_surface_moisture(1);
    d.moisture = -1;
    e.stop_all();
    JAGE_CHECK(a::play_surface_event(d) == 1);
    bool wet = false;
    for (const Playing& q : playing(e)) wet |= q.group == "t/wet-footstep_walk-2";
    JAGE_CHECK(wet);
}

// Acceptance: a frame of three fixed steps with an animation event in the first raises one step; a frame without a step raises none;
// a re-simulated step raises nothing again, and three steps with an event each lose none.
JAGE_TEST(surfaces, animation_events_raise_one_step_per_tick_and_none_twice) {
    a::Engine& e = offline();
    table(e, {"stone"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone, a::FootstepSource::Events);
    w.world.get<a::SurfaceFootsteps>(w.entity)->event = sc::intern("Footstep");
    w.at(0);
    a::queue_foot_event(w.world, w.entity.id(), 1);
    w.frame();
    JAGE_CHECK(events_since(seen).size() == 1);
    w.frame();
    JAGE_CHECK(events_since(seen).empty());
    a::queue_foot_event(w.world, w.entity.id(), 1);
    w.frame();
    JAGE_CHECK(events_since(seen).empty());
    for (std::uint32_t tick = 2; tick <= 4; ++tick) a::queue_foot_event(w.world, w.entity.id(), tick);
    w.frame();
    JAGE_CHECK(events_since(seen).size() == 3);
}

// Acceptance: foot contacts as FootLock gives them in Markers mode raise a step where one rises above 0.5, once per plant.
JAGE_TEST(surfaces, foot_contacts_rising_above_one_half_raise_steps) {
    a::Engine& e = offline();
    table(e, {"stone"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone, a::FootstepSource::Contacts);
    w.at(0);
    const float levels[][2] = {{0, 0}, {1, 0}, {1, 0}, {1, 0.4f}, {0.2f, 1}, {0, 1}, {0.9f, 0.6f}};
    std::size_t raised = 0;
    for (const auto& l : levels) {
        a::report_foot_contacts(w.world, w.entity.id(), l[0], l[1]);
        w.frame();
        raised += events_since(seen).size();
    }
    JAGE_CHECK(raised == 3);
}

// Acceptance: a character on streamed terrain reports the painted layer's surface, and both layers on the border between them.
JAGE_TEST(surfaces, a_character_on_streamed_terrain_reports_the_painted_layers_surface) {
    a::Engine& e = offline();
    table(e, {"grass", "stone"});
    bind_surfaces();
    ec::World world;
    jage::scene::link_builtin_components();
    ph::link_physics_components();
    a::link_components();
    constexpr std::uint32_t kSamples = 9;
    std::vector<float> heights(kSamples * kSamples, 0.0f);
    std::vector<std::uint8_t> paint((kSamples - 1) * (kSamples - 1));
    for (std::uint32_t z = 0; z + 1 < kSamples; ++z)
        for (std::uint32_t x = 0; x + 1 < kSamples; ++x) paint[z * (kSamples - 1) + x] = x < 4 ? 0 : 1;
    const ph::TerrainLayerMaterial layers[2] = {{kGrass, 0.6f, 0.1f}, {kStone, 0.7f, 0.1f}};
    ph::StaticBlockDesc desc;
    desc.chunk = 0;
    desc.terrain.stable_id = 77;
    desc.terrain.samples = kSamples;
    desc.terrain.spacing = 1;
    desc.terrain.heights = heights;
    desc.terrain.paint = paint;
    desc.terrain.layers = layers;
    ph::PreparedBlock block;
    std::string error;
    JAGE_CHECK(ph::prepare_static_block(desc, block, error));
    JAGE_CHECK(ph::reserve_static_blocks(world, 1, 1, error));
    JAGE_CHECK(ph::commit_static_blocks(world, std::span(&block, 1), error));
    const a::SurfaceContact on_grass = a::surface_contact_at(world, {1.5f, 0, 2.5f});
    const a::SurfaceContact on_stone = a::surface_contact_at(world, {6.5f, 0, 2.5f});
    const a::SurfaceContact border = a::surface_contact_at(world, {4.0f, 0, 2.5f});
    JAGE_CHECK(on_grass.count == 1 && sc::intern_text(on_grass.surface[0]) == "grass");
    JAGE_CHECK(on_stone.count == 1 && sc::intern_text(on_stone.surface[0]) == "stone");
    JAGE_CHECK(border.count == 2);
    // a motor that stands on the terrain takes the blend under it
    std::size_t seen = a::recent_surface_events(1e9).size();
    const ec::Entity walker = world.create<jage::scene::Transform, ph::CharacterMotor, a::SurfaceFootsteps>();
    ph::CharacterMotor& m = *world.get<ph::CharacterMotor>(walker);
    m.grounded = true;
    m.ground_terrain = true;
    world.get<a::SurfaceFootsteps>(walker)->walk_stride = 0.5f;
    jage::scene::TransformSystem transforms;
    for (int k = 0; k <= 5; ++k) {
        world.get<jage::scene::Transform>(walker)->position = {1.0f + 0.12f * static_cast<float>(k), 0, 2.5f};
        (void)transforms.update(world);
        a::surfaces_frame(world, static_cast<std::uint64_t>(k + 1));
    }
    const std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    JAGE_CHECK(ev.size() == 1 && surface_of(ev[0]) == "grass");
    ph::release(world);
}

// SurfaceSounds.ContactAt and PlayHit read the world's bodies, so they are refused during a sync like every script query.
JAGE_TEST(surfaces, a_contact_asked_during_a_sync_is_none_and_reports_an_error) {
    constexpr std::uint64_t kMesh = 0x5f0a0d0000000901ull;
    ec::World world;
    ph::link_physics_components();
    (void)world.create<jage::scene::Transform, ph::Collider>();
    ph::sync(world);
    const JageApi& api = jage::scripting::api();
    JageWorld* handle = jage::scripting::handle(world);
    std::uint64_t surfaces[4]{};
    float weights[4]{};
    std::uint32_t during = 99, played = 99;
    ph::set_mesh_binder([&](std::uint64_t id) {
        if (id != kMesh) return false;
        during = api.audio_surface_contact_at(handle, 0, 0.5, 0, surfaces, weights, 4);
        const JagePhysicsHit hit{};
        played = api.audio_surface_play_hit(handle, 0, &hit, 1, 0);
        return false;
    });
    const ec::Entity mesh = world.create<jage::scene::Transform, ph::Collider>();
    world.get<jage::scene::Transform>(mesh)->position = {8, 0, 0};
    world.get<ph::Collider>(mesh)->shape = ph::ShapeKind::Mesh;
    world.get<ph::Collider>(mesh)->mesh.id = kMesh;
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    ph::sync(world);
    ph::set_mesh_binder(nullptr);
    JAGE_CHECK(during == 0 && played == 0 && jage::core::diagnostic_counts().error >= errors + 2);
    JAGE_CHECK(api.audio_surface_contact_at(handle, 0, 0.5, 0, surfaces, weights, 4) == 1);
    ph::release(world);
}

// Acceptance: a landing plays land louder for the higher fall, once.
JAGE_TEST(surfaces, a_landing_plays_land_louder_for_the_higher_fall_once) {
    a::Engine& e = offline();
    table(e, {"stone"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone);
    w.at(0);
    w.frame();
    ph::CharacterMotor& m = *w.world.get<ph::CharacterMotor>(w.entity);
    m.landings = 1;
    m.land_speed = 3;
    w.frame();
    w.frame();
    m.landings = 2;
    m.land_speed = 7;
    w.frame();
    const std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    JAGE_CHECK(ev.size() == 2);
    JAGE_CHECK(ev.size() == 2 && ev[0].kind == a::SurfaceKind::Land && ev[1].kind == a::SurfaceKind::Land && ev[1].volume > ev[0].volume);
    // the strength law: 3 m/s of [1, 8] onto [0.3, 1]
    JAGE_CHECK(!ev.empty() && std::fabs(ev[0].volume - (0.3f + 0.7f * 2.0f / 7.0f)) < 1e-4f);
}

// Acceptance: an impact below the kind's lower speed plays nothing; above it the contact log's record plays both materials' surfaces.
JAGE_TEST(surfaces, an_impact_below_the_lower_speed_plays_nothing) {
    a::Engine& e = offline();
    table(e, {"stone", "metal"});
    bind_surfaces();
    a::SurfaceEventDesc d;
    d.kind = a::SurfaceKind::Impact;
    d.contact.include(sc::intern("metal"), 1);
    d.strength = 0.3f;
    JAGE_CHECK(a::play_surface_event(d) == 0);
    d.strength = 4;
    JAGE_CHECK(a::play_surface_event(d) == 1);
    // a crate dropped from 1 m: its CollisionEnter record of a step plays once
    e.stop_all();
    std::size_t seen = a::recent_surface_events(1e9).size();
    ec::World world;
    jage::scene::link_builtin_components();
    ph::link_physics_components();
    a::link_components();
    const ec::Entity ground = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::RigidBody>(ground)->motion = ph::MotionType::Static;
    world.get<ph::Collider>(ground)->size = {20, 1, 20};
    world.get<ph::Collider>(ground)->material.id = kStone;
    world.get<jage::scene::Transform>(ground)->position = {0, -0.5f, 0};
    const ec::Entity crate = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::Collider>(crate)->size = {0.5f, 0.5f, 0.5f};
    world.get<ph::Collider>(crate)->material.id = kMetal;
    world.get<jage::scene::Transform>(crate)->position = {0, 1.25f, 0};
    ph::sync(world);
    a::surfaces_frame(world, 0);
    for (std::uint64_t s = 1; s <= 90; ++s) {
        ph::step(world, 1.0f / 60);
        a::surfaces_frame(world, s);
    }
    std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    std::size_t impacts = 0;
    for (const a::SurfaceEventRecord& r : ev) {
        if (r.kind != a::SurfaceKind::Impact || r.volume < 0.3f) continue;
        ++impacts;
        JAGE_CHECK(r.contact.count == 2);
    }
    std::printf("    %zu surface events, %zu loud impacts\n", ev.size(), impacts);
    JAGE_CHECK(impacts == 1);
    ph::release(world);
}

// Acceptance: a slide loops while the pair slides and ends when it stops.
JAGE_TEST(surfaces, a_slide_loops_while_the_pair_slides_and_ends_when_it_stops) {
    a::Engine& e = offline();
    table(e, {"stone", "metal"});
    bind_surfaces();
    ec::World world;
    jage::scene::link_builtin_components();
    ph::link_physics_components();
    a::link_components();
    const ec::Entity ground = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::RigidBody>(ground)->motion = ph::MotionType::Static;
    world.get<ph::Collider>(ground)->size = {200, 1, 200};
    world.get<ph::Collider>(ground)->material.id = kStone;
    world.get<jage::scene::Transform>(ground)->position = {0, -0.5f, 0};
    const ec::Entity crate = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::Collider>(crate)->size = {0.5f, 0.5f, 0.5f};
    world.get<ph::Collider>(crate)->material.id = kMetal;
    world.get<jage::scene::Transform>(crate)->position = {0, 0.25f, 0};
    world.get<ph::RigidBody>(crate)->allow_sleep = false;
    ph::sync(world);
    a::surfaces_frame(world, 0);
    for (std::uint64_t s = 1; s <= 10; ++s) { ph::step(world, 1.0f / 60); a::surfaces_frame(world, s); }
    world.get<ph::RigidBody>(crate)->linear_velocity = {4, 0, 0};
    auto slides = [&] {
        int n = 0;
        for (const Playing& p : playing(e)) n += p.group.ends_with("-slide") ? 1 : 0;
        return n;
    };
    int sliding_frames = 0, most = 0;
    std::uint64_t s = 11;
    for (int k = 0; k < 20; ++k, ++s) {
        ph::step(world, 1.0f / 60);
        a::surfaces_frame(world, s);
        e.frame(1.0 / 60);
        const int n = slides();
        sliding_frames += n > 0 ? 1 : 0;
        most = std::max(most, n);
    }
    for (int k = 0; k < 240; ++k, ++s) { ph::step(world, 1.0f / 60); a::surfaces_frame(world, s); e.frame(1.0 / 60); }
    std::printf("    %d of 20 frames with a slide loop, at most %d at once; %d after it stopped\n", sliding_frames, most, slides());
    JAGE_CHECK(sliding_frames >= 15 && most >= 1);
    JAGE_CHECK(slides() == 0);
    ph::release(world);
}

// Bug: a slide loop took its zone's volume, low-pass and override at its start alone and ran at full level from its second frame on.
JAGE_TEST(surfaces, a_slide_follows_the_zone_it_slides_through) {
    a::Engine& e = offline();
    table(e, {"stone", "carpet"});
    bind_surfaces();
    ec::World world;
    jage::scene::link_builtin_components();
    ph::link_physics_components();
    a::link_components();
    const ec::Entity ground = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::RigidBody>(ground)->motion = ph::MotionType::Static;
    world.get<ph::Collider>(ground)->size = {200, 1, 200};
    world.get<ph::Collider>(ground)->material.id = kStone;
    world.get<jage::scene::Transform>(ground)->position = {0, -0.5f, 0};
    const ec::Entity crate = world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    world.get<ph::Collider>(crate)->size = {0.5f, 0.5f, 0.5f};
    world.get<ph::Collider>(crate)->material.id = kStone;
    world.get<jage::scene::Transform>(crate)->position = {0, 0.25f, 0};
    world.get<ph::RigidBody>(crate)->allow_sleep = false;
    a::ZoneState z;
    z.entity = 9;
    z.shape = a::AudioShape::Sphere;
    z.radius = 50;
    z.blend = 0;
    z.behaviours = a::kZoneSurfaces;
    z.surface_volume_db = -12;
    z.surface_lowpass_hz = 800;
    a::EnvironmentFrame frame;
    frame.zones = std::span(&z, 1);
    e.set_environment(frame);
    ph::sync(world);
    std::uint64_t s = 0;
    // the slide voices' loudest volume and low-pass over `n` frames at 5 m/s
    std::string group_playing;
    auto slide = [&](int n, float& volume, float& lowpass) {
        volume = lowpass = 0;
        for (int k = 0; k < n; ++k) {
            world.get<ph::RigidBody>(crate)->linear_velocity = {5, 0, 0};
            ph::step(world, 1.0f / 60);
            a::surfaces_frame(world, ++s);
            for (const Playing& p : playing(e)) if (p.group.ends_with("-slide")) { volume = std::max(volume, p.volume); lowpass = p.lowpass; group_playing = p.group; }
            e.frame(1.0 / 60);
        }
    };
    float inside = 0, outside = 0, lowpass = 0, open = 0;
    slide(6, inside, lowpass);
    std::printf("    in the zone at most %.4f, low-pass %.0f Hz\n", static_cast<double>(inside), static_cast<double>(lowpass));
    JAGE_CHECK(inside > 0 && inside <= 0.8f * std::pow(10.0f, -12.0f / 20) + 1e-4f && std::fabs(lowpass - 800) < 1);
    e.set_environment(a::EnvironmentFrame{});
    slide(3, outside, open);
    JAGE_CHECK(outside > 2 * inside && open == 0);
    z.surface_override = sc::intern("carpet");
    e.set_environment(frame);
    slide(3, outside, open);
    JAGE_CHECK(group_playing == "t/carpet-slide");
    e.set_environment(a::EnvironmentFrame{});
    ph::release(world);
}

// Bug: a character standing on a moving body walked at the body's speed for its stride.
JAGE_TEST(surfaces, a_character_at_rest_on_a_moving_body_takes_no_step) {
    a::Engine& e = offline();
    table(e, {"metal"});
    bind_surfaces();
    Walker w(kMetal);
    const ec::Entity deck = w.world.create<jage::scene::Transform>();
    w.world.get<ph::CharacterMotor>(w.entity)->ground.id = deck.id();
    w.world.get<ph::CharacterMotor>(w.entity)->velocity = {6, 0, 0};
    std::size_t seen = a::recent_surface_events(1e9).size();
    const float turn = 0.02f;
    auto ride = [&](int from, int n, float walked) {
        for (int k = from; k < from + n; ++k) {
            const float t = static_cast<float>(k), a = turn * t;
            jage::scene::Transform& d = *w.world.get<jage::scene::Transform>(deck);
            d.position = {0.1f * t, 0, 0};
            d.rotation = {0, std::sin(a / 2), 0, std::cos(a / 2)};
            // 3 m from the deck's middle along its x, plus what it walked there
            const float r = 3 + walked * static_cast<float>(k - from);
            w.world.get<jage::scene::Transform>(w.entity)->position = {d.position.x + r * std::cos(a), 0, -r * std::sin(a)};
            (void)w.transforms.update(w.world);
            w.frame();
        }
    };
    ride(0, 60, 0);
    JAGE_CHECK(events_since(seen).empty());
    ride(60, 11, 0.12f);  // 1.2 m along the deck at a 0.5 m stride
    const std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    JAGE_CHECK(ev.size() == 2 && ev[0].kind == a::SurfaceKind::FootstepWalk);
}

// Bug: a predicted landing sounded again when a rollback took it back and a third time when it was confirmed.
JAGE_TEST(surfaces, a_landing_taken_back_and_confirmed_sounds_once) {
    a::Engine& e = offline();
    table(e, {"stone"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone);
    w.at(0);
    ph::CharacterMotor& m = *w.world.get<ph::CharacterMotor>(w.entity);
    m.land_speed = 5;
    for (const std::uint32_t landings : {4u, 5u, 4u, 5u}) {
        m.landings = landings;
        w.frame();
        e.frame(1.0 / 60);
    }
    JAGE_CHECK(events_since(seen).size() == 1);
    // the same number a second later is another landing: the first one never came
    m.landings = 4;
    w.frame();
    e.frame(1);
    m.landings = 5;
    w.frame();
    JAGE_CHECK(a::recent_surface_events(0.5).size() == 1);
}

// Bug: another player's character, whose motor's owner-only fields never arrive, took no steps, landed silently and stood on the default.
JAGE_TEST(surfaces, another_players_character_steps_and_lands_on_what_is_under_it) {
    a::Engine& e = offline();
    table(e, {"stone", "grass"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(0);
    ph::CharacterMotor& motor = *w.world.get<ph::CharacterMotor>(w.entity);
    motor = ph::CharacterMotor{};
    w.world.add(w.entity, ec::type_id<jage::replication::NetGhost>());
    const ec::Entity meadow = w.world.create<jage::scene::Transform, ph::RigidBody, ph::Collider>();
    w.world.get<ph::RigidBody>(meadow)->motion = ph::MotionType::Static;
    w.world.get<ph::Collider>(meadow)->size = {100, 1, 100};
    w.world.get<ph::Collider>(meadow)->material.id = kGrass;
    w.world.get<jage::scene::Transform>(meadow)->position = {0, -0.5f, 0};
    ph::sync(w.world);
    w.seconds = 0.1;
    w.walk(0, 1.2f);
    std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    JAGE_CHECK(ev.size() == 2);
    for (const a::SurfaceEventRecord& r : ev) JAGE_CHECK(surface_of(r) == "grass" && r.kind == a::SurfaceKind::FootstepWalk);
    w.seconds = 1.0 / 60;
    // a jump of 1 m and back down at up to 4.4 m/s
    for (int k = 0; k <= 54; ++k) {
        const float t = static_cast<float>(k) / 60;
        w.world.get<jage::scene::Transform>(w.entity)->position = {1.2f, std::max(0.0f, 4.43f * t - 0.5f * 9.81f * t * t), 0};
        (void)w.transforms.update(w.world);
        w.frame();
    }
    ev = events_since(seen);
    std::printf("    %zu events of the jump, the landing's volume %.3f\n", ev.size(), ev.empty() ? 0.0 : static_cast<double>(ev.back().volume));
    JAGE_CHECK(ev.size() == 1 && ev[0].kind == a::SurfaceKind::Land && surface_of(ev[0]) == "grass" && ev[0].volume > 0.55f && ev[0].volume < 0.7f);
    ph::release(w.world);
}

// Bug: after a restore to an earlier step impacts and foot events stayed silent until the step they were left at.
JAGE_TEST(surfaces, foot_events_sound_again_after_the_world_went_back) {
    a::Engine& e = offline();
    table(e, {"stone"});
    bind_surfaces();
    std::size_t seen = a::recent_surface_events(1e9).size();
    Walker w(kStone, a::FootstepSource::Events);
    w.at(0);
    w.step = 100;
    a::queue_foot_event(w.world, w.entity.id(), 101);
    w.frame();
    JAGE_CHECK(events_since(seen).size() == 1);
    w.step = 9;
    w.frame();
    a::queue_foot_event(w.world, w.entity.id(), 11);
    w.frame();
    JAGE_CHECK(events_since(seen).size() == 1);
}

// Acceptance: inside a zone with surface_override the override's profile plays, and the zone's low-pass is on the voice.
JAGE_TEST(surfaces, inside_a_zone_with_an_override_the_overrides_profile_plays_low_passed) {
    a::Engine& e = offline();
    table(e, {"stone", "carpet"});
    a::ZoneState z;
    z.entity = 9;
    z.shape = a::AudioShape::Sphere;
    z.radius = 5;
    z.blend = 2;
    z.falloff = a::ZoneFalloff::Linear;
    z.behaviours = a::kZoneSurfaces;
    z.surface_override = sc::intern("carpet");
    z.surface_volume_db = -6;
    z.surface_lowpass_hz = 800;
    a::EnvironmentFrame frame;
    frame.zones = std::span(&z, 1);
    e.set_environment(frame);
    a::SurfaceEventDesc d;
    d.contact.include(sc::intern("stone"), 1);
    JAGE_CHECK(a::play_surface_event(d) == 1);
    std::vector<Playing> p = playing(e);
    JAGE_CHECK(p.size() == 1 && p[0].group == "t/carpet-footstep_walk" && std::fabs(p[0].lowpass - 800) < 1 && std::fabs(p[0].volume - std::pow(10.0f, -6.0f / 20)) < 1e-4f);
    // at 0.4 of the weight the contact's own surface plays, the zone's share by the effective weight
    e.stop_all();
    d.position = {4.2f, 0, 0};
    JAGE_CHECK(a::play_surface_event(d) == 1);
    p = playing(e);
    const float lp = std::exp(0.4f * std::log(800.0f) + 0.6f * std::log(22000.0f));
    JAGE_CHECK(p.size() == 1 && p[0].group == "t/stone-footstep_walk" && std::fabs(p[0].lowpass - lp) < 2);
    e.set_environment(a::EnvironmentFrame{});
}

// Acceptance: the n-th step's variation is the pinned one: the group's roll stream, in the frame's fixed event order.
JAGE_TEST(surfaces, the_nth_steps_variation_is_the_pinned_one) {
    a::Engine& e = offline();
    table(e, {"varied"});
    std::string picks;
    for (int n = 0; n < 8; ++n) {
        a::SurfaceEventDesc d;
        JAGE_CHECK(a::play_surface_event(d) == 1);
        for (const Playing& p : playing(e)) picks += p.clip.substr(p.clip.size() - 1);
        e.stop_all();
        e.frame(0.01);
    }
    std::printf("    variations of steps 1 to 8: %s\n", picks.c_str());
    JAGE_CHECK(picks == "00023031");
}

// Acceptance: the budget starts the strongest surface_events_per_frame events of a frame and plays them in their fixed order.
JAGE_TEST(surfaces, the_budget_starts_the_strongest_events_in_their_fixed_order) {
    a::Engine& e = offline();
    table(e, {"stone"});
    ec::World world;
    std::size_t seen = a::recent_surface_events(1e9).size();
    for (int i = 0; i < 12; ++i) {
        a::SurfaceEventDesc d;
        d.entity = static_cast<std::uint64_t>(100 - i);
        d.strength = 0.1f + 0.05f * static_cast<float>(i);
        a::raise_surface_event(world, d);
    }
    a::surfaces_frame(world, 1);
    const std::vector<a::SurfaceEventRecord> ev = events_since(seen);
    JAGE_CHECK(ev.size() == e.desc().surface_events_per_frame);
    bool ascending = true, strongest = true;
    for (std::size_t i = 1; i < ev.size(); ++i) ascending &= ev[i - 1].volume > ev[i].volume;
    for (const a::SurfaceEventRecord& r : ev) strongest &= r.volume >= 0.1f + 0.05f * 4 - 1e-4f;
    JAGE_CHECK(ascending && strongest);
}

// Acceptance: PlayOptions::lowpass_hz joins the occlusion low-pass by the lower cutoff.
JAGE_TEST(surfaces, a_voices_own_low_pass_joins_occlusion_by_the_lower_cutoff) {
    a::Engine& e = offline();
    a::SoundGroupDesc g;
    g.id = "t/lp";
    g.params.loop = true;
    g.params.occluded_lowpass_hz = 1200;
    g.variations.push_back(a::Variation{tone(440, 1, "lp")});
    const a::GroupId id = e.define_group(g);
    a::PlayOptions o;
    o.position = {0, 0, 5};
    o.lowpass_hz = 3000;
    const a::VoiceHandle v = e.play(id, o);
    JAGE_CHECK(v.valid() && std::fabs(e.voice(v).lowpass_hz - 3000) < 1);
    a::OccluderBox wall;
    wall.world[0] = wall.world[5] = wall.world[10] = wall.world[15] = 1;
    wall.world[14] = 2.5f;
    wall.size = {10, 10, 0.2f};
    e.set_occluders(std::span(&wall, 1));
    for (int k = 0; k < 60; ++k) e.frame(1.0 / 30);
    JAGE_CHECK(e.active(v) && std::fabs(e.voice(v).lowpass_hz - 1200) < 1);
    e.set_occluders({});
}

// Acceptance: SurfaceAudio.MixMaterial and MixTerrain return what they returned before: mix_surface's results, pinned.
JAGE_TEST(surfaces, mix_surface_keeps_its_results) {
    const a::SurfaceLayer one{1, {3, 0.8f}, {4, 1}, {5, 0.7f}};
    const a::SurfaceMix m = a::mix_surface({&one, 1}, 0.25f);
    JAGE_CHECK(m.count == 2 && m.voices[0].id == 3 && m.voices[1].id == 4);
    JAGE_CHECK(std::fabs(m.voices[0].gain - 0.5656854f) < 1e-6f && std::fabs(m.voices[1].gain - 0.7071068f) < 1e-6f);
    const a::SurfaceLayer four[4] = {{0.1f, {1, 1}, {}, {2, 1}}, {0.2f, {3, 0.5f}, {}, {}}, {0.3f, {1, 0.9f}, {6, 1}, {7, 1}}, {0.4f, {8, 1}, {}, {2, 0.6f}}};
    const a::SurfaceMix t = a::mix_surface(four, 0.6f);
    std::string ids;
    for (std::uint32_t i = 0; i < t.count; ++i) ids += std::to_string(t.voices[i].id) + ",";
    JAGE_CHECK(ids == "1,2,3,6,7,8,");
    const float want[6] = {0.2f, 0.3826225f, 0.2236068f, 0.4898979f, 0.2449490f, 0.4f};
    for (std::uint32_t i = 0; i < t.count && i < 6; ++i) JAGE_CHECK(std::fabs(t.voices[i].gain - want[i]) < 1e-5f);
}
