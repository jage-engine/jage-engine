// Audio zones (manual 30, "Audio zones"): one test per acceptance line of the zone fold, its behaviours and the reverb slots.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/types.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "director.hpp"

namespace a = jage::audio;
namespace sc = jage::schema;

namespace {

a::Engine& offline() {
    a::Engine& e = a::engine();
    if (!e.running() || e.device_info().backend != "offline") {
        a::EngineDesc d;
        d.device = "offline";
        std::string error;
        JAGE_CHECK(e.start(d, error));
    }
    e.reset();
    return e;
}

a::ZoneState sphere(std::uint64_t entity, float x, float radius, float blend, std::int32_t priority, std::uint32_t behaviours) {
    a::ZoneState z;
    z.entity = entity;
    z.shape = a::AudioShape::Sphere;
    z.world[12] = x;
    z.radius = radius;
    z.blend = blend;
    z.falloff = a::ZoneFalloff::Linear;
    z.priority = priority;
    z.behaviours = behaviours;
    z.reverb_params = a::reverb_preset(a::ReverbPreset::Hangar);
    return z;
}

const a::ZoneWeight* weight_of(const a::ZoneFold& f, std::uint64_t entity) {
    for (const a::ZoneWeight& w : f.zones) if (w.entity == entity) return &w;
    return nullptr;
}

template <class X, class Y>
bool near(X x, Y y, double eps = 1e-4) { return std::fabs(static_cast<double>(x) - static_cast<double>(y)) <= eps; }

void listen_at(a::Engine& e, float x) {
    a::Listener l;
    l.position = {x, 0, 0};
    e.set_listener(l, true);
}

a::ClipRef tone(float rad_per_sample, const char* name) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.25f * std::sin(static_cast<float>(i) * rad_per_sample);
    std::string error;
    return a::make_clip(c, a::ClipFormat::Float32, name, error);
}

const a::BusState* bus_named(const std::vector<a::BusState>& buses, std::string_view id) {
    for (const a::BusState& b : buses) if (b.id == id) return &b;
    return nullptr;
}

}  // namespace

// Acceptance: a box and a sphere weigh 1 a blend inside, the falloff between, 0 outside, in world scale.
JAGE_TEST(zones, box_and_sphere_weights_follow_depth_blend_and_scale) {
    a::ZoneState box;
    box.shape = a::AudioShape::Box;
    box.size = {10, 4, 10};
    box.blend = 2;
    box.falloff = a::ZoneFalloff::Smooth;
    float w = 0;
    JAGE_CHECK(a::zone_weight(box, {0, 0, 0}, w) && w == 1.0f);       // 2 m deep: the full blend
    JAGE_CHECK(a::zone_weight(box, {4, 0, 0}, w) && near(w, 0.5));    // 1 m deep of 2: smoothstep 0.5
    JAGE_CHECK(a::zone_weight(box, {4.5f, 0, 0}, w) && near(w, 0.15625));
    JAGE_CHECK(a::zone_weight(box, {6, 0, 0}, w) && w == 0.0f);
    box.world[0] = 2;                                                  // twice as wide along x
    JAGE_CHECK(a::zone_weight(box, {9, 0, 0}, w) && near(w, 0.5));
    a::ZoneState s = sphere(1, 0, 3, 2, 0, a::kZoneReverb);
    s.world[0] = s.world[5] = s.world[10] = 2;                         // radius 3 at scale 2: 6 m
    JAGE_CHECK(a::zone_weight(s, {5, 0, 0}, w) && near(w, 0.5));       // Linear: 1 m deep of 2
    JAGE_CHECK(a::zone_weight(s, {0, 3, 0}, w) && w == 1.0f);
    JAGE_CHECK(a::zone_weight(s, {0, 0, 6.5f}, w) && w == 0.0f);
}

// Acceptance: a Collider zone weighs by the depth inside its body's convex collider; without physics it is skipped.
JAGE_TEST(zones, a_collider_zone_weighs_by_depth_inside_its_convex_collider) {
    jage::physics::link_physics_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const jage::ecs::Entity room = world.create<jage::scene::Transform, jage::physics::Collider>();
    jage::physics::Collider& c = *world.get<jage::physics::Collider>(room);
    c.shape = jage::physics::ShapeKind::Box;
    c.size = {8, 4, 8};
    c.trigger = true;
    jage::scene::TransformSystem transforms;
    (void)transforms.update(world);
    a::ZoneState z;
    z.entity = room.id();
    z.shape = a::AudioShape::Collider;
    z.blend = 2;
    z.falloff = a::ZoneFalloff::Linear;
    const a::ZoneDepthFn depth = [](void* user, std::uint64_t entity, a::Vec3 p, float& d) {
        return jage::physics::point_depth(*static_cast<jage::ecs::World*>(user), jage::ecs::Entity::from_id(entity), p, d);
    };
    float w = 0;
    JAGE_CHECK(!a::zone_weight(z, {0, 0, 0}, w, depth, &world));  // no physics yet: skipped
    jage::physics::sync(world);
    JAGE_CHECK(a::zone_weight(z, {0, 0, 0}, w, depth, &world) && near(w, 1, 1e-3));   // 2 m below the top face
    JAGE_CHECK(a::zone_weight(z, {3, 0, 0}, w, depth, &world) && near(w, 0.5, 2e-3)); // 1 m inside the side
    JAGE_CHECK(a::zone_weight(z, {5, 0, 0}, w, depth, &world) && w == 0.0f);
    a::ZoneFold fold;
    const a::ZoneState zones[] = {z};
    a::resolve_zones(zones, {3, 0, 0}, fold, depth, &world);
    JAGE_CHECK(fold.zones.size() == 1 && fold.skipped.empty());
    jage::physics::release(world);
}

// Acceptance: two overlapping reverb zones crossfade by priority: the top one by its weight, the one below by the rest.
JAGE_TEST(zones, two_reverb_zones_crossfade_by_priority) {
    const a::ZoneState zones[] = {sphere(1, 0, 10, 1, 0, a::kZoneReverb), sphere(2, 4, 4, 2, 5, a::kZoneReverb)};
    a::ZoneFold f;
    a::resolve_zones(zones, {1, 0, 0}, f);  // 1 m inside the top zone of blend 2: weight 0.5
    JAGE_CHECK(f.zones.size() == 2 && f.zones[0].entity == 1 && f.zones[1].entity == 2);  // lowest priority first
    JAGE_CHECK(near(weight_of(f, 2)->reverb, 0.5) && near(weight_of(f, 1)->reverb, 0.5) && near(f.base, 0));
    a::resolve_zones(zones, {4, 0, 0}, f);  // deep in the top zone
    JAGE_CHECK(near(weight_of(f, 2)->reverb, 1) && near(weight_of(f, 1)->reverb, 0));
    a::resolve_zones(zones, {-5, 0, 0}, f);  // the low zone alone
    JAGE_CHECK(f.zones.size() == 1 && near(f.zones[0].reverb, 1));
}

// Acceptance: an Off zone silences the reverbs under it and takes no slot.
JAGE_TEST(zones, an_off_zone_silences_the_reverbs_under_it_without_a_slot) {
    a::Engine& e = offline();
    a::ZoneState hall = sphere(1, 0, 20, 1, 0, a::kZoneReverb);
    a::ZoneState booth = sphere(2, 0, 4, 1, 3, a::kZoneReverb);
    booth.reverb = a::ReverbPreset::Off;
    const a::ZoneState zones[] = {hall, booth};
    a::EnvironmentFrame frame;
    frame.zones = zones;
    e.set_environment(frame);
    listen_at(e, 10);
    e.frame(1.0 / 60);
    JAGE_CHECK(e.environment().slots[0].owner == a::SlotOwner::Zone && e.environment().slots[0].entity == 1);  // the hall alone
    listen_at(e, 0);
    e.frame(1.0 / 60);
    const a::EnvironmentState& s = e.environment();
    JAGE_CHECK(near(weight_of(s.listener, 1)->reverb, 0));
    for (const a::SlotState& slot : s.slots) JAGE_CHECK(!(slot.owner == a::SlotOwner::Zone && slot.entity == 2) && !(slot.owner != a::SlotOwner::Free && !slot.releasing));
}

// Acceptance: a filter zone masks the filters below it on its own bus only.
JAGE_TEST(zones, a_filter_zone_masks_filters_on_its_own_bus_only) {
    a::ZoneState sfx = sphere(1, 0, 20, 1, 0, a::kZoneFilter);
    sfx.filter_bus = sc::intern("sfx");
    sfx.lowpass_hz = 1000;
    a::ZoneState music = sphere(2, 0, 20, 1, 1, a::kZoneFilter);
    music.filter_bus = sc::intern("music");
    music.lowpass_hz = 500;
    a::ZoneState over = sphere(3, 0, 5, 1, 2, a::kZoneFilter);
    over.filter_bus = sc::intern("sfx");
    over.lowpass_hz = 4000;
    const a::ZoneState zones[] = {sfx, music, over};
    a::ZoneFold f;
    a::resolve_zones(zones, {10, 0, 0}, f);
    JAGE_CHECK(near(weight_of(f, 1)->filter, 1) && near(weight_of(f, 2)->filter, 1) && f.filters.size() == 2);
    a::resolve_zones(zones, {0, 0, 0}, f);
    JAGE_CHECK(near(weight_of(f, 1)->filter, 0) && near(weight_of(f, 2)->filter, 1) && near(weight_of(f, 3)->filter, 1));
    for (const a::ZoneFilter& x : f.filters) {
        if (x.bus == sc::intern("sfx")) JAGE_CHECK(near(x.lowpass_hz, 4000, 0.5));
        if (x.bus == sc::intern("music")) JAGE_CHECK(near(x.lowpass_hz, 500, 0.5));
    }
}

// Acceptance: a filter zone lowers the tone above its cutoff on the bus it names and leaves the other buses alone.
JAGE_TEST(zones, a_filter_zone_lowers_the_tone_above_its_cutoff_on_its_bus_only) {
    auto level = [](const char* bus_playing, bool inside) {
        a::Engine& e = offline();
        for (const char* id : {"steps", "music"}) {
            a::BusDesc b;
            b.id = id;
            (void)e.define_bus(b);
        }
        a::ZoneState muffle = sphere(1, 0, 10, 1, 0, a::kZoneFilter);
        muffle.filter_bus = sc::intern("steps");
        muffle.lowpass_hz = 400;
        const a::ZoneState zones[] = {muffle};
        a::EnvironmentFrame frame;
        frame.zones = zones;
        e.set_environment(frame);
        listen_at(e, inside ? 0.0f : 30.0f);
        e.frame(1.0 / 60);
        std::vector<float> out;
        std::uint32_t rate = 0, channels = 0;
        std::string error;
        JAGE_CHECK(e.start_tap([&](std::span<const float> s) { out.insert(out.end(), s.begin(), s.end()); }, rate, channels, error));
        a::PlaybackParams p;
        p.spatial = a::SpatialMode::TwoD;
        p.loop = true;
        p.bus = bus_playing;
        p.reverb_send = 0;
        (void)e.play(tone(0.39f, "3k"), p);  // about 3 kHz
        for (int f = 0; f < 12; ++f) e.frame(1.0 / 60);
        e.stop_tap();
        double sum = 0;
        std::size_t n = 0;
        for (std::size_t i = out.size() / 2; i < out.size(); ++i, ++n) sum += static_cast<double>(out[i]) * static_cast<double>(out[i]);
        e.reset();
        return std::sqrt(sum / static_cast<double>(std::max<std::size_t>(1, n)));
    };
    const double steps_out = level("steps", false), steps_in = level("steps", true);
    const double music_out = level("music", false), music_in = level("music", true);
    std::printf("    steps %.4f -> %.4f, music %.4f -> %.4f\n", steps_out, steps_in, music_out, music_in);
    JAGE_CHECK(steps_in < steps_out * 0.1);   // more than 20 dB down three octaves above the cutoff
    JAGE_CHECK(near(music_in, music_out, music_out * 0.01));
}

// Acceptance: a zone's snapshot at half weight holds the bus at half the snapshot's dB in the same frame.
JAGE_TEST(zones, a_zone_snapshot_at_half_weight_holds_the_bus_at_half_its_db_in_the_same_frame) {
    a::Engine& e = offline();
    a::BusDesc b;
    b.id = "music";
    (void)e.define_bus(b);
    a::Snapshot indoor;
    indoor.name = "indoor";
    indoor.buses.push_back(a::SnapshotBus{"music", -20, 0, 0, {}});
    e.define_snapshot(indoor);
    a::ZoneState z = sphere(1, 0, 10, 2, 0, a::kZoneSnapshot);
    z.snapshot = sc::intern("indoor");
    const a::ZoneState zones[] = {z};
    a::EnvironmentFrame frame;
    frame.zones = zones;
    e.set_environment(frame);
    listen_at(e, 9);  // 1 m deep of a 2 m blend
    e.frame(1.0 / 60);
    JAGE_CHECK(near(bus_named(e.buses(), "music")->snapshot_db, -10, 1e-3));
    listen_at(e, 0);
    e.frame(1.0 / 60);
    JAGE_CHECK(near(bus_named(e.buses(), "music")->snapshot_db, -20, 1e-3));
    a::Snapshot curved = indoor;
    curved.name = "curved";
    curved.weight.parameter = "rain";
    curved.weight.points = {{0, 0}, {1, 1}};
    e.define_snapshot(curved);
    z.snapshot = sc::intern("curved");
    const a::ZoneState refused[] = {z};
    frame.zones = refused;
    e.set_environment(frame);  // a snapshot with its own weight curve is refused with a warning
    JAGE_CHECK(!e.environment().issues.empty());
}

// Acceptance: bus volumes follow the zone's weight.
JAGE_TEST(zones, bus_volumes_follow_the_zones_weight) {
    a::Engine& e = offline();
    a::BusDesc b;
    b.id = "wind";
    (void)e.define_bus(b);
    a::ZoneState z = sphere(1, 0, 10, 4, 0, a::kZoneBusVolumes);
    z.bus_volumes[0] = a::ZoneBusVolume{sc::intern("wind"), -24};
    z.bus_volume_count = 1;
    const a::ZoneState zones[] = {z};
    a::EnvironmentFrame frame;
    frame.zones = zones;
    e.set_environment(frame);
    for (const float x : {12.0f, 9.0f, 8.0f, 0.0f}) {
        listen_at(e, x);
        e.frame(1.0 / 60);
        const float expect = x >= 10 ? 0.0f : -24.0f * std::min(1.0f, (10 - x) / 4);
        JAGE_CHECK(near(bus_named(e.buses(), "wind")->zone_db, expect, 1e-3));
    }
}

// Acceptance: an ambience starts when the listener enters, follows the weight, and stops 0.1 s after the weight reached 0.
JAGE_TEST(zones, an_ambience_starts_follows_the_weight_and_stops_after_the_hold) {
    a::Engine& e = offline();
    a::SoundGroupDesc g;
    g.id = "hum";
    g.variations.push_back(a::Variation{tone(0.05f, "hum")});
    g.params.spatial = a::SpatialMode::TwoD;
    const a::GroupId hum = e.define_group(g);
    a::ZoneState z = sphere(7, 0, 10, 4, 0, a::kZoneAmbience);
    z.ambience = hum;
    z.ambience_volume = 0.8f;
    const a::ZoneState zones[] = {z};
    a::EnvironmentFrame frame;
    frame.zones = zones;
    e.set_environment(frame);
    listen_at(e, 20);
    e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().voices == 0);
    auto ambience = [&]() { return e.impl().ambiences.empty() ? a::VoiceState{} : e.voice(e.impl().ambiences[0].voice); };
    listen_at(e, 8);  // weight 0.5
    e.frame(1.0 / 60);
    JAGE_CHECK(e.stats().voices == 1 && ambience().active && ambience().looping && near(ambience().volume_scale, 0.4, 1e-4));
    listen_at(e, 0);
    e.frame(1.0 / 60);
    JAGE_CHECK(near(ambience().volume_scale, 0.8, 1e-4));
    listen_at(e, 20);
    e.frame(0.05);
    JAGE_CHECK(ambience().active && ambience().volume_scale == 0.0f);  // held silent
    e.frame(0.06);
    JAGE_CHECK(!ambience().active && e.stats().voices == 0);  // gone 0.1 s after the weight reached 0
}

// Bug: a sound shorter than the reverb's pre-delay had no tail, and the next sound brought the old one out.
JAGE_TEST(zones, a_click_shorter_than_the_reverbs_delay_keeps_its_tail_and_leaves_none_behind) {
    a::Engine& e = offline();
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    for (std::size_t i = 0; i < 1440; ++i) c.samples.push_back(0.5f * std::sin(static_cast<float>(i) * 0.05f));
    std::string error;
    const a::ClipRef click = a::make_clip(c, a::ClipFormat::Float32, "click", error);
    a::ZoneState z = sphere(7, 0, 10, 1, 0, a::kZoneReverb);
    z.reverb_params = {0.4f, 1.0f, 0.5f, 0.12f, 1.0f};
    a::EnvironmentFrame frame;
    frame.zones = std::span(&z, 1);
    e.set_environment(frame);
    listen_at(e, 0);
    e.frame(1.0 / 60);
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    const a::Mixer& mixer = *e.impl().mixer;
    auto peaks = [&] {
        std::vector<float> out;
        (void)e.play(click, p);
        for (int i = 0; i < 300; ++i) { e.frame(1.0 / 60); out.push_back(mixer.slot_fb[0].peak.load()); }
        return out;
    };
    const std::vector<float> first = peaks();
    const bool rested = !mixer.slot_fb[0].busy.load();
    const std::vector<float> second = peaks();
    float loudest = 0, apart = 0;
    for (std::size_t i = 0; i < first.size(); ++i) { loudest = std::max(loudest, first[i]); apart = std::max(apart, std::fabs(first[i] - second[i])); }
    std::printf("    tail peak %.5f, the second click's peaks differ by at most %.6f, idle between %d\n", static_cast<double>(loudest), static_cast<double>(apart), rested ? 1 : 0);
    JAGE_CHECK(loudest > 0.01f && rested);
    JAGE_CHECK(apart < 1e-3f);
}

// Bug: a slot let go before its delayed sound came out was freed at once and its tail lost.
JAGE_TEST(zones, a_released_slot_stays_until_its_delayed_sound_is_out) {
    a::Engine& e = offline();
    a::ZoneState z = sphere(7, 0, 10, 1, 0, a::kZoneReverb);
    z.reverb_params = {0.4f, 1.0f, 0.5f, 0.15f, 1.0f};
    a::EnvironmentFrame frame;
    frame.zones = std::span(&z, 1);
    e.set_environment(frame);
    listen_at(e, 0);
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    (void)e.play(tone(0.05f, "short"), p);
    for (int i = 0; i < 4; ++i) e.frame(1.0 / 60);
    listen_at(e, 50);  // the zone left before the pre-delay passed
    float loudest = 0;
    for (int i = 0; i < 30; ++i) { e.frame(1.0 / 60); loudest = std::max(loudest, e.environment().slots[0].peak); }
    JAGE_CHECK(loudest > 0.01f);
    for (int i = 0; i < 300; ++i) e.frame(1.0 / 60);
    JAGE_CHECK(e.environment().slots[0].owner == a::SlotOwner::Free);
}

// Bug: a live zone's new ambience group kept the old loop; a point that is no number weighed 1 in a box.
JAGE_TEST(zones, a_new_ambience_group_restarts_the_loop_and_a_point_that_is_no_number_weighs_nothing) {
    a::Engine& e = offline();
    a::GroupId groups[2]{};
    for (int i = 0; i < 2; ++i) {
        a::SoundGroupDesc g;
        g.id = i == 0 ? "wind" : "rain";
        g.variations.push_back(a::Variation{tone(0.05f, "loop")});
        g.params.spatial = a::SpatialMode::TwoD;
        groups[i] = e.define_group(g);
    }
    a::ZoneState z = sphere(7, 0, 10, 1, 0, a::kZoneAmbience);
    listen_at(e, 0);
    for (const a::GroupId g : groups) {
        z.ambience = g;
        a::EnvironmentFrame frame;
        frame.zones = std::span(&z, 1);
        e.set_environment(frame);
        e.frame(1.0 / 60);
        JAGE_CHECK(e.active_voices(g) == 1);
    }
    JAGE_CHECK(e.active_voices(groups[0]) == 0);
    z.shape = a::AudioShape::Box;
    z.size = {4, 4, 4};
    float weight = 1;
    JAGE_CHECK(a::zone_weight(z, {std::nanf(""), 0, 0}, weight) && weight == 0);
}

// Acceptance: a steady frame of 256 zones allocates nothing.
JAGE_TEST(zones, a_steady_frame_of_256_zones_allocates_nothing) {
    a::Engine& e = offline();
    a::BusDesc b;
    b.id = "fx";
    (void)e.define_bus(b);
    std::vector<a::ZoneState> zones;
    for (int i = 0; i < 256; ++i) {
        a::ZoneState z = sphere(static_cast<std::uint64_t>(i + 1), static_cast<float>(i % 16) * 3, 4, 2, i % 5, a::kZoneReverb | a::kZoneFilter | a::kZoneBusVolumes);
        z.world[14] = static_cast<float>(i / 16) * 3;
        z.filter_bus = sc::intern("fx");
        z.lowpass_hz = 2000;
        z.bus_volumes[0] = a::ZoneBusVolume{sc::intern("fx"), -6};
        z.bus_volume_count = 1;
        zones.push_back(z);
    }
    a::EnvironmentFrame frame;
    frame.zones = zones;
    listen_at(e, 7);
    for (int f = 0; f < 8; ++f) { e.set_environment(frame); e.frame(1.0 / 60); }
    jage::test_alloc::start();
    for (int f = 0; f < 30; ++f) { e.set_environment(frame); e.frame(1.0 / 60); }
    const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
    std::printf("    %zu zones hold the listener, %llu allocations in 30 frames\n", e.environment().listener.zones.size(), static_cast<unsigned long long>(allocations));
    JAGE_CHECK(e.environment().listener.zones.size() >= 2);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
}

// Acceptance: the format-2 scene's ReverbZone and its prefab override load as AudioZone spheres.
JAGE_TEST(zones, a_format_2_reverb_zone_and_its_prefab_override_load_as_audio_zones) {
    jage::scene::link_builtin_components();
    a::link_components();
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(std::string(JAGE_AUDIO_FIXTURES) + "/zone-migration", error));
    jage::scene::Document doc, expanded;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(project.load_document("main", doc, issues, error));
    // a field neither component declares goes over as it is
    const jage::scene::Entity* const hall = doc.find_name("Hall");
    JAGE_CHECK(hall != nullptr && hall->components.at("AudioZone").find("echo_colour") != nullptr && hall->components.at("AudioZone").find("echo_colour")->as_int() == 7);
    jage::scene::PrefabCache cache;
    JAGE_CHECK(jage::scene::expand_prefabs(doc, jage::scene::project_prefab_loader(project, cache), expanded, issues));
    jage::ecs::World world;
    const jage::scene::Instantiated made = jage::scene::instantiate(expanded, world);
    int found = 0;
    for (std::size_t i = 0; i < made.order.size(); ++i) {
        const a::AudioZone* z = world.get_read<a::AudioZone>(made.order[i]);
        if (z == nullptr) continue;
        ++found;
        JAGE_CHECK(z->shape == a::AudioShape::Sphere && z->falloff == a::ZoneFalloff::Linear && z->behaviours == a::kZoneReverb);
        if (made.names[i] == "Hall") JAGE_CHECK(near(z->radius, 3) && near(z->blend, 4) && z->reverb == a::ReverbPreset::Hangar);  // 6 m at scale 2
        else JAGE_CHECK(near(z->radius, 4) && near(z->blend, 3) && z->reverb == a::ReverbPreset::Room);                          // the override's distances
    }
    JAGE_CHECK(found == 2);
}
