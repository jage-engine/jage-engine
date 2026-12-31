#include <cmath>
#include <string>
#include <vector>

#include "director.hpp"
#include "jage/animation/components.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/weather.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/regions.hpp"
#include "jage/spline/spline.hpp"

namespace {
using namespace jage;
namespace a = jage::audio;
namespace j = jage::core::json;

j::Value document(std::string_view text) {
    j::Value doc;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, doc, error));
    return doc;
}

struct Stage {
    a::Engine& mixer = a::engine();
    ecs::World world;
    ecs::Entity ears{};
    a::ClipRef clip;

    Stage() {
        scene::link_builtin_components();
        animation::link_animation_components();
        physics::link_physics_components();
        weather::link_weather_components();
        water::link_water_components();
        mixer.stop();
        a::EngineDesc desc;
        desc.device = "offline";
        std::string error;
        JAGE_CHECK(mixer.start(desc, error));
        mixer.reset();
        assets::AudioClip pcm;
        pcm.sample_rate = 48000;
        pcm.channels = 1;
        pcm.samples.assign(48000, 0.25f);
        clip = a::make_clip(pcm, a::ClipFormat::Float32, "soundscape", error);
        a::attach_world(world);
        ears = world.create<scene::Transform, a::AudioListener>();
    }

    ~Stage() { a::detach_world(world); }

    a::GroupId group(const char* name, bool loop = false) {
        a::SoundGroupDesc g;
        g.id = name;
        g.params.loop = loop;
        g.params.spatial = a::SpatialMode::TwoD;
        g.variations.push_back({clip});
        return mixer.define_group(g);
    }

    bool put(ecs::Entity e, const char* name, std::string_view text) {
        const auto* t = schema::find_type(name);
        std::vector<schema::Issue> issues;
        return t && world.add(e, t->hash) && schema::from_json(*t, document(text), world.get(e, t->hash), issues);
    }

    float gain(a::GroupId group) const {
        for (const auto& voice : mixer.impl().pool) if (voice.active && voice.group == group) return voice.volume_scale;
        return -1;
    }

    void move(ecs::Entity e, float x, float y = 0) {
        world.get<scene::LocalToWorld>(e)->value = scene::Mat4::translation(x, y, 0);
    }
};
}  // namespace

JAGE_TEST(soundscape, beds_and_weighted_shots_follow_distance_and_the_sky_across_midnight) {
    Stage s;
    const auto wind = s.group("wind", true), leaves = s.group("leaves", true);
    const auto bird = s.group("bird"), owl = s.group("owl");
    const auto sky = s.world.create<weather::Sky>();
    s.world.get<weather::Sky>(sky)->time_of_day = 0;
    const auto source = s.world.create<scene::Transform>();
    const bool loaded = s.put(source, "AmbientEmitter", R"({
        "layers":[{"group":"wind","weight":0.5},{"group":"leaves"},{"group":"bird","weight":0},{"group":"owl"}],
        "distance":[[0,1],[10,0]],"hours":[[2,1],[12,0],[22,0]],"interval_min":0.05,"interval_max":0.05})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    s.move(source, 5);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(wind) == 1 && s.mixer.active_voices(leaves) == 1);
    JAGE_CHECK(s.gain(wind) == 0.125f && s.gain(leaves) == 0.25f);
    JAGE_CHECK(s.mixer.active_voices(owl) == 0);
    a::host_frame(0.05);
    JAGE_CHECK(s.mixer.active_voices(bird) == 0 && s.mixer.active_voices(owl) == 1);
    JAGE_CHECK(s.gain(owl) == 0.25f);
    s.move(s.ears, 5);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(owl) == 0.5f && s.mixer.active_voices(owl) == 1);
    s.move(s.ears, -6);
    a::host_frame(0.1);
    JAGE_CHECK(s.mixer.active_voices(wind) == 0 && s.mixer.active_voices(owl) == 0);
    s.move(s.ears, 5);
    s.world.get<weather::Sky>(sky)->time_of_day = 12;
    a::host_frame(0.2);
    JAGE_CHECK(s.mixer.active_voices(leaves) == 0 && s.mixer.active_voices(owl) == 0);
}

JAGE_TEST(soundscape, client_chunk_residency_owns_every_layer_and_releases_it_on_eviction) {
    Stage s;
    const auto surf = s.group("surf", true);
    scene::Document doc;
    doc.set_name("world/c_0_0");
    auto& entity = doc.create("Surf", {}, {}, 0x12345678abcdULL);
    entity.components["Transform"] = document(R"({"position":[2,0,3]})");
    entity.components["AmbientEmitter"] = document(R"({"layers":[{"group":"surf"}]})");
    const test::TempDir dir("sound-chunk", false);
    scene::WorldGrid grid;
    grid.cell = 64;
    grid.count_x = grid.count_z = 1;
    streaming::ClientStats stats;
    std::vector<scene::Issue> issues;
    std::vector<std::uint8_t> bytes;
    streaming::ClientPackage pkg;
    std::string error;
    const bool baked = streaming::bake_client_package(doc, dir.path(), streaming::ChunkSlot::cell(grid, 0, 0), bytes, stats, issues)
        && streaming::decode_client_package(bytes, pkg, error);
    JAGE_CHECK(baked && pkg.header.rows == 1);
    if (!baked || pkg.header.rows != 1) return;
    std::vector<ecs::Entity> rows;
    JAGE_CHECK(streaming::commit_client_package(s.world, pkg, rows, error));
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(surf) == 1);
    s.world.destroy_entities(rows);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(surf) == 0);
    rows.clear();
    JAGE_CHECK(streaming::commit_client_package(s.world, pkg, rows, error));
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(surf) == 1);
    a::detach_world(s.world);
    JAGE_CHECK(s.mixer.active_voices(surf) == 0);
}

JAGE_TEST(soundscape, character_markers_motor_and_water_change_roles_once_per_transition) {
    Stage s;
    const auto gear = s.group("gear"), jump = s.group("jump"), land = s.group("land");
    const auto shore = s.group("shore"), wade = s.group("wade"), swim = s.group("swim", true), splash = s.group("splash");
    const auto e = s.world.create<scene::Transform, physics::CharacterMotor, animation::AnimationEvents>();
    const bool loaded = s.put(e, "CharacterSoundProfile", R"({
        "cues":[{"event":"draw","group":"gear"},{"event":"jump","group":"jump"},{"event":"land","group":"land"},
            {"event":"shore","group":"shore"},{"event":"wade","group":"wade"},{"event":"swim","group":"swim"},
            {"event":"splash","group":"splash"}],"foot_marker":"step","water_depth":0})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    auto& motor = *s.world.get<physics::CharacterMotor>(e);
    auto& anim = *s.world.get<animation::AnimationEvents>(e);
    motor.grounded = true;
    anim.events.emplace_back().name = schema::intern("draw");
    a::host_frame(0.01);
    motor.grounded = false;
    motor.vertical_velocity = 3;
    a::host_frame(0.01);
    motor.grounded = true;
    motor.vertical_velocity = 0;
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(gear) == 1 && s.mixer.active_voices(jump) == 1 && s.mixer.active_voices(land) == 1);
    const auto depth = [&](float metres) {
        const auto* t = schema::find_type("CharacterSoundProfile");
        void* data = s.world.get(e, t->hash);
        auto profile = schema::to_json(*t, data);
        profile.set("water_depth", j::Value(static_cast<double>(metres)));
        std::vector<schema::Issue> issues;
        JAGE_CHECK(schema::from_json(*t, profile, data, issues));
    };
    depth(0.3f);
    motor.planar_velocity.x = 2;
    anim.events[0].name = schema::intern("step");
    ++anim.tick;
    a::host_frame(0.01);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(wade) == 1 && s.mixer.active_voices(splash) == 1);
    depth(2);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(swim) == 1);
    motor.planar_velocity.x = 0;
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(swim) == 0);
    depth(0);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(shore) == 2);
}

JAGE_TEST(soundscape, region_and_zone_multiply_and_only_the_nearest_resident_emitter_wins) {
    Stage s;
    const auto near_group = s.group("near", true), far_group = s.group("far", true);
    (void)s.world.create<weather::Weather>();
    const auto region = s.world.create<scene::Transform, weather::WeatherZone>();
    auto& weather_zone = *s.world.get<weather::WeatherZone>(region);
    weather_zone.size = {20, 20, 20};
    weather_zone.blend = 4;
    const auto zone = s.world.create<scene::Transform>();
    JAGE_CHECK(s.put(zone, "AudioZone", R"({"shape":"Sphere","radius":10,"blend":4})"));
    s.move(zone, 0);
    const auto place = [&](const char* group, float x) {
        const auto e = s.world.create<scene::Transform>();
        s.move(e, x);
        const auto text = std::string(R"({"event":"wind","max_emitters":1,"region":")") + std::to_string(region.id())
            + R"(","zone":")" + std::to_string(zone.id()) + R"(","layers":[{"group":")" + group + R"("}]})";
        JAGE_CHECK(s.put(e, "AmbientEmitter", text));
        return e;
    };
    (void)place("far", 0);
    const auto nearest = place("near", 7);
    s.move(s.ears, 8);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(near_group) == 0.25f && s.gain(far_group) < 0);
    s.world.set_enabled(nearest, false);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(near_group) < 0 && s.gain(far_group) == 0.25f);
    s.world.set_enabled(zone, false);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(far_group) < 0);
    s.world.set_enabled(zone, true);
    s.world.set_enabled(region, false);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(far_group) < 0);
}

JAGE_TEST(soundscape, sampled_lake_drives_wade_and_swim_strokes_and_a_serial_drives_a_game_cue) {
    Stage s;
    const auto paddle = s.group("paddle"), wade = s.group("wade"), dash = s.group("dash");
    const auto lake = s.world.create<scene::Transform, water::Water>();
    s.move(lake, 0);
    const auto e = s.world.create<scene::Transform, physics::CharacterMotor>();
    const bool loaded = s.put(e, "CharacterSoundProfile", R"({"stride":0.1,"swim_cycle":0.2,"event_name":"dash","event_serial":1,
        "cues":[{"event":"swim","group":"paddle"},{"event":"dash","group":"dash"},{"event":"wade","group":"wade"}]})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    auto& motor = *s.world.get<physics::CharacterMotor>(e);
    motor.grounded = true;
    motor.planar_velocity.x = 2;
    s.move(e, 0, 0.6f);
    a::host_frame(0.06);
    JAGE_CHECK(s.mixer.active_voices(wade) == 1 && s.mixer.active_voices(paddle) == 0);
    s.move(e, 0, -0.5f);
    a::host_frame(0.01);
    a::host_frame(0.21);
    JAGE_CHECK(s.mixer.active_voices(paddle) == 2 && s.mixer.active_voices(dash) == 1);
    s.world.destroy(e);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(paddle) == 0 && s.mixer.active_voices(dash) == 0);
}

JAGE_TEST(soundscape, a_swimmer_makes_no_stroke_in_a_lakes_dry_notch) {
    Stage s;
    const auto paddle = s.group("paddle");
    const auto lake = s.world.create<scene::Transform, water::Water, water::LakeOutline>();
    s.move(lake, 0);
    s.world.get<water::LakeOutline>(lake)->points = {{-5,-5},{5,-5},{5,-2},{0,-2},{0,5},{-5,5}};
    const auto e = s.world.create<scene::Transform, physics::CharacterMotor>();
    JAGE_CHECK(s.put(e, "CharacterSoundProfile", R"({"swim_cycle":0.2,"cues":[{"event":"swim","group":"paddle"}]})"));
    auto& motor = *s.world.get<physics::CharacterMotor>(e);
    motor.grounded = true;
    motor.planar_velocity.x = 2;
    s.move(e, 3, -0.5f);
    a::host_frame(0.01);
    a::host_frame(0.21);
    JAGE_CHECK(s.mixer.active_voices(paddle) == 0);
    s.move(e, -3, -0.5f);
    a::host_frame(0.01);
    a::host_frame(0.21);
    JAGE_CHECK(s.mixer.active_voices(paddle) > 0);
}

JAGE_TEST(soundscape, polygon_region_sets_the_local_hour_and_weight) {
    Stage s;
    spline::link_spline_components();
    const auto rain = s.group("rain", true);
    const auto region = s.world.create<scene::Transform, spline::Spline, weather::EnvironmentRegion>();
    auto& shape = *s.world.get<spline::Spline>(region);
    shape.closed = true;
    shape.tension = 0;
    shape.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
    s.world.get<weather::EnvironmentRegion>(region)->time_of_day = 18;
    const auto e = s.world.create<scene::Transform>();
    const auto text = std::string(R"({"region":")") + std::to_string(region.id()) + R"(","layers":[{"group":"rain"}],"hours":[[10,0],[18,1]]})";
    JAGE_CHECK(s.put(e, "AmbientEmitter", text));
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(rain) == 1);
    s.move(s.ears, 80);
    a::host_frame(0.01);
    JAGE_CHECK(s.gain(rain) < 0);
}

JAGE_TEST(soundscape, queued_surface_steps_become_wades_only_while_wet) {
    Stage s;
    const auto wade = s.group("wade");
    const auto e = s.world.create<scene::Transform, a::SurfaceFootsteps>();
    s.world.get<a::SurfaceFootsteps>(e)->source = a::FootstepSource::Events;
    const bool loaded = s.put(e, "CharacterSoundProfile", R"({"water_depth":0.4,"cues":[{"event":"wade","group":"wade"}]})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto before = s.mixer.stats().surface_raised;
    a::queue_foot_event(s.world, e.id(), 1);
    a::queue_foot_event(s.world, e.id(), 1);
    a::queue_foot_event(s.world, e.id(), 2);
    a::surfaces_frame(s.world, 2);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.active_voices(wade) == 2 && s.mixer.stats().surface_raised == before);
    s.world.remove(e, schema::find_type("CharacterSoundProfile")->hash);
    a::queue_foot_event(s.world, e.id(), 3);
    a::surfaces_frame(s.world, 3);
    JAGE_CHECK(s.mixer.stats().surface_raised == before + 1);
}

// Bug: beds beyond their group's voice limit stole each other's voice every frame and none held its level.
JAGE_TEST(soundscape, beds_above_the_voice_limit_leave_the_nearest_ones_playing) {
    Stage s;
    const auto wind = s.group("wind", true);
    std::vector<ecs::Entity> placed;
    for (int i = 0; i < 9; ++i) {
        const auto e = s.world.create<scene::Transform>();
        const bool loaded = s.put(e, "AmbientEmitter", R"({"layers":[{"group":"wind"}]})");
        JAGE_CHECK(loaded);
        if (!loaded) return;
        s.move(e, static_cast<float>(10 - i));
        placed.push_back(e);
    }
    for (int f = 0; f < 60; ++f) a::host_frame(1.0 / 60);
    const std::uint64_t starts = s.mixer.impl().group_plays[wind - 1];
    std::printf("    nine beds, a limit of eight: %llu starts in 60 frames\n", static_cast<unsigned long long>(starts));
    JAGE_CHECK(starts == 8 && s.mixer.active_voices(wind) == 8);
    // the far one comes near: it takes the place of the farthest
    s.move(placed[0], 0);
    for (int f = 0; f < 60; ++f) a::host_frame(1.0 / 60);
    JAGE_CHECK(s.mixer.impl().group_plays[wind - 1] == 9 && s.mixer.active_voices(wind) == 8);
}

// Bug: another player's character, whose motor's owner-only fields never arrive, had no jump, land or stride of its own. The body of
// its own chest, where it stood, is no floor to it, and nor is the solid plate that hangs below it.
JAGE_TEST(soundscape, another_players_character_jumps_lands_and_wades) {
    Stage s;
    const auto jump = s.group("jump"), land = s.group("land"), wade = s.group("wade");
    const auto floor = s.world.create<scene::Transform, physics::RigidBody, physics::Collider>();
    s.world.get<physics::RigidBody>(floor)->motion = physics::MotionType::Static;
    s.world.get<physics::Collider>(floor)->size = {100, 1, 100};
    s.world.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    s.world.get<scene::LocalToWorld>(floor)->value = scene::Mat4::translation(0, -0.5f, 0);
    const auto e = s.world.create<scene::Transform, physics::CharacterMotor, replication::NetGhost>();
    const auto chest = s.world.create<scene::Transform, physics::RigidBody, physics::Collider, animation::RagdollBone>();
    s.world.get<physics::RigidBody>(chest)->motion = physics::MotionType::Kinematic;
    s.world.get<physics::Collider>(chest)->size = {0.3f, 0.3f, 0.3f};
    s.world.get<scene::Transform>(chest)->position = {0, 1.2f, 0};
    s.world.get<scene::LocalToWorld>(chest)->value = scene::Mat4::translation(0, 1.2f, 0);
    s.world.get<animation::RagdollBone>(chest)->character.id = e.id();
    const auto plate = s.world.create<scene::Transform, physics::Collider>();
    s.world.get<physics::Collider>(plate)->size = {0.6f, 1.6f, 0.6f};
    s.world.get<scene::Transform>(plate)->position = {0, 0.9f, 0};
    JAGE_CHECK(ecs::set_parent(s.world, plate, e));
    s.world.get<scene::LocalToWorld>(plate)->value = scene::Mat4::translation(0, 0.9f, 0);
    physics::sync(s.world);
    const bool loaded = s.put(e, "CharacterSoundProfile", R"({"water_depth":0,"stride":0.5,
        "cues":[{"event":"jump","group":"jump"},{"event":"land","group":"land"},{"event":"wade","group":"wade"}]})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    for (int k = 0; k < 5; ++k) { s.move(e, 0); a::host_frame(1.0 / 60); }
    for (int k = 0; k <= 60; ++k) {
        const float t = static_cast<float>(k) / 60;
        s.move(e, 0, std::max(0.0f, 4.43f * t - 0.5f * 9.81f * t * t));
        a::host_frame(1.0 / 60);
    }
    const auto& plays = s.mixer.impl().group_plays;
    std::printf("    %llu jump, %llu land\n", static_cast<unsigned long long>(plays[jump - 1]), static_cast<unsigned long long>(plays[land - 1]));
    JAGE_CHECK(plays[jump - 1] == 1 && plays[land - 1] == 1);
    {
        const auto* t = schema::find_type("CharacterSoundProfile");
        void* data = s.world.get(e, t->hash);
        auto value = schema::to_json(*t, data);
        value.set("water_depth", j::Value(0.4));
        std::vector<schema::Issue> issues;
        JAGE_CHECK(schema::from_json(*t, value, data, issues));
    }
    for (int k = 0; k <= 40; ++k) { s.move(e, 0.05f * static_cast<float>(k)); a::host_frame(1.0 / 60); }
    JAGE_CHECK(plays[wade - 1] == 3 || plays[wade - 1] == 4);
    physics::release(s.world);
}

// A wet step without a wade cue is the material's; a looping group on a one-time cue has no movement to last with and is refused.
JAGE_TEST(soundscape, a_profile_without_a_wade_cue_leaves_wet_steps_to_the_surface_table) {
    Stage s;
    const auto drone = s.group("drone", true);
    const auto e = s.world.create<scene::Transform, a::SurfaceFootsteps>();
    s.world.get<a::SurfaceFootsteps>(e)->source = a::FootstepSource::Events;
    const bool loaded = s.put(e, "CharacterSoundProfile", R"({"water_depth":0.4,"event_name":"cast","event_serial":1,"cues":[{"event":"cast","group":"drone"}]})");
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto before = s.mixer.stats().surface_raised;
    a::queue_foot_event(s.world, e.id(), 1);
    a::surfaces_frame(s.world, 2);
    a::host_frame(0.01);
    JAGE_CHECK(s.mixer.stats().surface_raised == before + 1 && s.mixer.active_voices(drone) == 0);
}
