// Rooms and portals (manual 30, "Rooms and portals"): one test per acceptance line of the rooms, the portal tree and a voice's path.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "director.hpp"

namespace a = jage::audio;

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
    a::EngineDesc& d = e.impl().desc;
    d.portal_depth = 3;
    d.path_updates_per_frame = 8;
    d.move_threshold = 0.25f;
    return e;
}

template <class X, class Y>
bool near(X x, Y y, double eps = 1e-4) { return std::fabs(static_cast<double>(x) - static_cast<double>(y)) <= eps; }

// A box room centred at (x, 0, z) of size w x 4 x d, a room with Reverb.
a::ZoneState room(std::uint64_t entity, float x, float z, float w, float d, a::ReverbPreset preset = a::ReverbPreset::Hangar) {
    a::ZoneState r;
    r.entity = entity;
    r.shape = a::AudioShape::Box;
    r.world[12] = x;
    r.world[14] = z;
    r.size = {w, 4, d};
    r.blend = 0.1f;
    r.behaviours = a::kZoneReverb;
    r.reverb = preset;
    r.reverb_params = a::reverb_preset(preset);
    r.room = true;
    return r;
}

// A portal at (x, 0, z) of size w x h whose front faces +x (a door in a wall across x) or +z.
a::PortalState door(std::uint64_t entity, float x, float z, bool faces_x, float w = 1, float h = 2) {
    a::PortalState p;
    p.entity = entity;
    if (faces_x) {
        // local x to world -z, local y up, local z (its front) to world +x
        const float m[16] = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, x, 0, z, 1};
        std::copy(m, m + 16, p.world);
    } else {
        p.world[12] = x;
        p.world[14] = z;
    }
    p.size = {w, h};
    p.depth = 0.3f;
    return p;
}

struct Scene {
    std::vector<a::ZoneState> zones;
    std::vector<a::PortalState> portals;
    void apply(a::Engine& e) const {
        a::EnvironmentFrame f;
        f.zones = zones;
        f.portals = portals;
        e.set_environment(f);
    }
};

// Room A x in [-10, 0], room B x in [0, 10], one door between them at z = 4 (it spans z 3.5 to 4.5).
Scene two_rooms() {
    Scene s;
    s.zones = {room(1, -5, 0, 10, 20), room(2, 5, 0, 10, 20, a::ReverbPreset::Room)};
    s.portals = {door(10, 0, 4, true)};
    return s;
}

void listen_at(a::Engine& e, float x, float z) {
    a::Listener l;
    l.position = {x, 0, z};
    e.set_listener(l, true);
}

a::ClipRef tone(const char* name) {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.25f * std::sin(static_cast<float>(i) * 0.0577f);
    std::string error;
    return a::make_clip(c, a::ClipFormat::Float32, name, error);
}

a::GroupId hum(a::Engine& e, bool occludable = false, a::Rolloff rolloff = a::Rolloff::Logarithmic, float max_distance = 50) {
    a::SoundGroupDesc g;
    g.id = "hum";
    g.variations.push_back(a::Variation{tone("hum"), 1, 1, 1, 1, 1});
    g.params.loop = true;
    g.params.spatial = a::SpatialMode::ThreeD;
    g.params.occludable = occludable;
    g.params.rolloff = rolloff;
    g.params.max_distance = max_distance;
    g.voice_limit = 64;
    return e.define_group(g);
}

a::VoiceHandle play_at(a::Engine& e, a::GroupId g, float x, float z) {
    a::PlayOptions o;
    o.position = {x, 0, z};
    return e.play(g, o);
}

void frames(a::Engine& e, const Scene& s, int n) {
    for (int i = 0; i < n; ++i) { s.apply(e); e.frame(1.0 / 60); }
}

const a::RoomInfo* room_of(const a::EnvironmentState& env, std::uint64_t entity) {
    for (const a::RoomInfo& r : env.rooms) if (r.entity == entity) return &r;
    return nullptr;
}

}  // namespace

// Acceptance: a voice in room A with the listener in room B sends into A's slot at its own-room level and A's reverb is in the output.
JAGE_TEST(rooms, a_voice_excites_its_own_room_heard_from_the_next_room) {
    a::Engine& e = offline();
    const Scene s = two_rooms();
    listen_at(e, 5, -4);
    const a::VoiceHandle v = play_at(e, hum(e), -5, -4);
    frames(e, s, 20);
    const a::EnvironmentState& env = e.environment();
    const a::RoomInfo* hall = room_of(env, 1);
    JAGE_CHECK(env.listener_room == 2 && hall != nullptr && hall->slot >= 0 && hall->return_gain > 0);
    if (hall == nullptr || hall->slot < 0) return;
    const a::VoiceParams p = e.impl().voice_params(e.impl().pool[v.index]);
    float own = 0;
    for (std::uint32_t k = 0; k < a::kVoiceSends; ++k) if (p.send_slot[k] == hall->slot) own = std::max(own, p.send[k]);
    std::printf("    room A slot %d: send %.4f (own-room level 1), return %.4f, slot peak %.5f\n", hall->slot, static_cast<double>(own), static_cast<double>(hall->return_gain),
                static_cast<double>(env.slots[static_cast<std::size_t>(hall->slot)].peak));
    JAGE_CHECK(near(own, 1.0, 1e-5));
    JAGE_CHECK(env.slots[static_cast<std::size_t>(hall->slot)].peak > 1e-4f);
    JAGE_CHECK(e.voice(v).room == 1);
}

// Acceptance: its dry sound comes from the portal's direction with the path's length as distance.
JAGE_TEST(rooms, the_dry_sound_comes_through_the_portal_at_the_paths_length) {
    a::Engine& e = offline();
    const Scene s = two_rooms();
    listen_at(e, 5, -4);
    const a::VoiceHandle v = play_at(e, hum(e), -5, -4);
    frames(e, s, 4);
    // the straight line crosses the wall at z = -4: the crossing is the door's edge nearest to it, (0, 0, 3.5)
    const float expected = 2 * std::sqrt(25.0f + 56.25f);
    const a::VoiceState st = e.voice(v);
    std::printf("    path %.4f m (hand %.4f), straight 10 m, portals %u, distance gain %.4f\n", static_cast<double>(st.path_length), static_cast<double>(expected), st.portals, static_cast<double>(st.distance_gain));
    JAGE_CHECK(st.portals == 1 && near(st.path_length, expected, 1e-3));
    JAGE_CHECK(near(st.distance_gain, a::distance_gain(a::Rolloff::Logarithmic, expected, 1, 50), 1e-5));
    const a::Engine::Impl& m = e.impl();
    JAGE_CHECK(near(m.pool[v.index].path.pan.x, 0) && near(m.pool[v.index].path.pan.z, 3.5f, 1e-4));
    // panned from the crossing, behind on the left of a listener facing -z, not from the source straight to the left
    const a::PanGains from_door = a::pan(a::listener_local(e.listener(), {0, 0, 3.5f}), 2, m.pool[v.index].path.spread);
    const a::VoiceParams p = m.voice_params(m.pool[v.index]);
    JAGE_CHECK(p.gains[0][0] > 0 && near(p.gains[0][0] / (p.gains[0][0] + p.gains[0][1]), from_door.g[0] / (from_door.g[0] + from_door.g[1]), 1e-4));
}

// Acceptance: closing the portal brings gain and low-pass to the closed values.
JAGE_TEST(rooms, closing_the_portal_reaches_its_closed_gain_and_lowpass) {
    a::Engine& e = offline();
    Scene s = two_rooms();
    listen_at(e, 5, -4);
    const a::VoiceHandle v = play_at(e, hum(e), -5, -4);
    frames(e, s, 4);
    const float open_gain = e.voice(v).distance_gain;
    JAGE_CHECK(e.voice(v).lowpass_hz == 0);
    s.portals[0].open = 0;
    frames(e, s, 2);
    const a::VoiceState st = e.voice(v);
    std::printf("    open %.5f, closed %.5f (x %.5f), low-pass %.1f Hz\n", static_cast<double>(open_gain), static_cast<double>(st.distance_gain), static_cast<double>(st.distance_gain / open_gain), static_cast<double>(st.lowpass_hz));
    JAGE_CHECK(near(st.distance_gain / open_gain, std::pow(10.0, -24.0 / 20), 1e-5));
    JAGE_CHECK(near(st.lowpass_hz, 1200, 0.5));
    s.portals[0].open = 0.5f;
    frames(e, s, 2);
    const a::VoiceState half = e.voice(v);
    JAGE_CHECK(near(half.distance_gain / open_gain, std::pow(10.0, -12.0 / 20), 1e-5) && half.lowpass_hz > 1200 && half.lowpass_hz < 20000);
}

// Acceptance: a listener moved from in line with the door to beside it raises the diffraction and lowers clarity monotonically.
JAGE_TEST(rooms, moving_beside_the_door_raises_diffraction_and_lowers_clarity) {
    a::Engine& e = offline();
    const Scene s = two_rooms();
    listen_at(e, 5, 4);
    const a::VoiceHandle v = play_at(e, hum(e, true), -5, 4);
    frames(e, s, 3);
    float last_d = -1, last_c = 2;
    bool monotonic = true;
    for (float z = 4; z >= -6; z -= 2) {
        listen_at(e, 5, z);
        frames(e, s, 3);
        const a::VoiceState st = e.voice(v);
        std::printf("    listener z %+.0f: diffraction %.4f, clarity target %.4f\n", static_cast<double>(z), static_cast<double>(st.diffraction), static_cast<double>(st.occlusion_target));
        if (z < 4) monotonic &= st.diffraction > last_d && st.occlusion_target < last_c;
        last_d = st.diffraction;
        last_c = st.occlusion_target;
    }
    JAGE_CHECK(monotonic);
    JAGE_CHECK(last_d > 0.3f && last_c < 0.7f);
}

// Acceptance: a chain through two portals at a right angle gives the hand-computed length after two passes.
JAGE_TEST(rooms, two_portals_at_a_right_angle_give_the_hand_computed_length) {
    a::Engine& e = offline();
    Scene s;
    // A x 0..10 z 0..10, B x 10..20 z 0..10, C x 10..20 z 10..20; P1 A-B at x 10 z 5, P2 B-C at z 10 x 15, both 2 x 2
    s.zones = {room(1, 5, 5, 10, 10), room(2, 15, 5, 10, 10), room(3, 15, 15, 10, 10)};
    s.portals = {door(11, 10, 5, true, 2, 2), door(12, 15, 10, false, 2, 2)};
    listen_at(e, 15, 15);
    const a::VoiceHandle v = play_at(e, hum(e), 5, 5);
    frames(e, s, 3);
    // the crossings after two passes: P1's edge at (10, 0, 6), P2's edge at (14, 0, 10)
    const float hand = std::sqrt(26.0f) + std::sqrt(32.0f) + std::sqrt(26.0f);
    a::PathResult p;
    e.path_to({5, 0, 5}, p);
    std::printf("    two portals: %.4f m (hand %.4f), crossings (%.3f %.3f) (%.3f %.3f)\n", static_cast<double>(p.length), static_cast<double>(hand), static_cast<double>(p.points[1].x),
                static_cast<double>(p.points[1].z), static_cast<double>(p.points[0].x), static_cast<double>(p.points[0].z));
    JAGE_CHECK(p.portals == 2 && p.portal_entity[0] == 12 && p.portal_entity[1] == 11);
    JAGE_CHECK(near(p.length, hand, 1e-3));
    JAGE_CHECK(near(p.points[1].x, 10) && near(p.points[1].z, 6) && near(p.points[0].x, 14) && near(p.points[0].z, 10));
    JAGE_CHECK(near(e.voice(v).path_length, hand, 1e-3));
}

// Acceptance: with no chain within the depth the voice is silent at -80 dB and audible at a room's -12 dB.
JAGE_TEST(rooms, beyond_the_portal_depth_the_walls_decide) {
    a::Engine& e = offline();
    e.impl().desc.portal_depth = 1;
    Scene s;
    s.zones = {room(1, 5, 5, 10, 10), room(2, 15, 5, 10, 10), room(3, 15, 15, 10, 10)};
    s.portals = {door(11, 10, 5, true, 2, 2), door(12, 15, 10, false, 2, 2)};
    listen_at(e, 15, 15);
    const a::VoiceHandle v = play_at(e, hum(e), 5, 5);
    frames(e, s, 3);
    a::VoiceState st = e.voice(v);
    std::printf("    walls at -80 dB: through %d, distance gain %.6f\n", st.through_walls ? 1 : 0, static_cast<double>(st.distance_gain));
    JAGE_CHECK(st.through_walls && st.distance_gain == 0.0f);
    s.zones[0].wall_transmission_db = -12;
    s.zones[0].wall_lowpass_hz = 500;
    frames(e, s, 2);
    st = e.voice(v);
    const float straight = std::sqrt(200.0f);
    std::printf("    walls at -12 dB: distance gain %.6f (expected %.6f), low-pass %.1f\n", static_cast<double>(st.distance_gain),
                static_cast<double>(a::distance_gain(a::Rolloff::Logarithmic, straight, 1, 50) * std::pow(10.0f, -12.0f / 20)), static_cast<double>(st.lowpass_hz));
    JAGE_CHECK(near(st.distance_gain, a::distance_gain(a::Rolloff::Logarithmic, straight, 1, 50) * std::pow(10.0f, -12.0f / 20), 1e-6));
    JAGE_CHECK(near(st.lowpass_hz, 500, 0.5));
}

// Acceptance: a voice behind a closed door whose room is heard through a second door stays real, and one with both silent parks.
JAGE_TEST(rooms, a_room_heard_through_a_second_door_keeps_its_voice_real) {
    a::Engine& e = offline();
    Scene s = two_rooms();
    s.portals.push_back(door(20, 0, -8, true));  // the second door
    s.portals[0].open = 0;
    s.portals[0].closed_db = -120;               // the first door cuts the way
    listen_at(e, 5, -4);
    // its dry sound ends at 5 m: only the room's reverb, which comes out of the second door, carries it to the listener
    const a::VoiceHandle v = play_at(e, hum(e, false, a::Rolloff::Linear, 5), -5, -4);
    frames(e, s, 20);
    a::VoiceState st = e.voice(v);
    const a::RoomInfo* hall = room_of(e.environment(), 1);
    std::printf("    second door open: real %d, distance gain %.5f, room return %.5f\n", st.real ? 1 : 0, static_cast<double>(st.distance_gain), hall != nullptr ? static_cast<double>(hall->return_gain) : -1.0);
    JAGE_CHECK(st.distance_gain == 0.0f && hall != nullptr && hall->return_gain > 0 && hall->slot >= 0);
    JAGE_CHECK(st.real);
    s.portals[1].open = 0;
    s.portals[1].closed_db = -120;
    frames(e, s, 30);
    st = e.voice(v);
    std::printf("    both doors cut: real %d, virtualized %d\n", st.real ? 1 : 0, st.virtualized ? 1 : 0);
    JAGE_CHECK(st.active && !st.real && st.virtualized);
}

// Acceptance: a voice in the listener's room still casts its occlusion ray and one in another room casts none.
JAGE_TEST(rooms, only_a_voice_in_the_listeners_room_casts_an_occlusion_ray) {
    a::Engine& e = offline();
    const Scene s = two_rooms();
    struct Count { int near = 0, far = 0; } count;
    a::set_ray_query([](void* user, a::Vec3 origin, a::Vec3 dir, float, std::uint32_t, float&) {
        auto& c = *static_cast<Count*>(user);
        // the listener stands at x 5: a ray towards -x points at room A
        if (origin.x > 4 && dir.x < -0.5f) ++c.far;
        else ++c.near;
        return false;
    }, &count);
    listen_at(e, 5, -4);
    frames(e, s, 1);
    const a::GroupId g = hum(e, true);
    (void)play_at(e, g, 5, 4);    // the listener's room, ahead along +z
    (void)play_at(e, g, -5, -4);  // room A
    frames(e, s, 30);
    a::set_ray_query(nullptr, nullptr);
    std::printf("    rays: listener's room %d, other room %d\n", count.near, count.far);
    JAGE_CHECK(count.near > 0 && count.far == 0);
}

// Acceptance: an origin shift starts no tree build.
JAGE_TEST(rooms, an_origin_shift_starts_no_tree_build) {
    (void)offline();
    jage::ecs::World world;
    jage::scene::link_builtin_components();
    a::link_components();
    const jage::ecs::Entity origin = world.create<jage::scene::SceneOrigin>();
    world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(world);
    (void)watch.moved();
    std::vector<jage::ecs::Entity> placed;
    auto room_entity = [&](float x, float z) {
        const jage::ecs::Entity r = world.create<jage::scene::Transform, a::AudioZone, a::AudioRoom>();
        a::AudioZone& zone = *world.get<a::AudioZone>(r);
        zone.size = {10, 4, 20};
        zone.blend = 0.1f;
        zone.behaviours = a::kZoneReverb;
        world.get<jage::scene::LocalToWorld>(r)->value = jage::scene::Mat4::translation(x, 0, z);
        placed.push_back(r);
    };
    room_entity(-5, 0);
    room_entity(5, 0);
    const jage::ecs::Entity gate = world.create<jage::scene::Transform, a::AudioPortal>();
    const a::PortalState d = door(0, 0, 4, true);
    std::copy(d.world, d.world + 16, world.get<jage::scene::LocalToWorld>(gate)->value.m);
    placed.push_back(gate);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::LocalToWorld>(ears)->value = jage::scene::Mat4::translation(5, 0, -4);
    placed.push_back(ears);
    a::attach_world(world);
    a::Engine& e = a::engine();
    const a::VoiceHandle v = play_at(e, hum(e), -5, -4);
    for (int i = 0; i < 5; ++i) a::host_frame(1.0 / 60);
    const std::uint64_t builds = e.environment().tree_builds;
    const float before = e.voice(v).path_length;
    // the origin moves 300 m east; every position the world holds is re-expressed in the new frame
    world.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 300.0, 0};
    JAGE_CHECK(watch.moved());
    for (const jage::ecs::Entity en : placed) watch.map_matrix(world.get<jage::scene::LocalToWorld>(en)->value.m);
    const a::Vec3 at = watch.map(a::Vec3{-5, 0, -4});
    e.set_position(v, at);
    for (int i = 0; i < 5; ++i) a::host_frame(1.0 / 60);
    std::printf("    tree builds %llu before, %llu after; path %.4f m before, %.4f after\n", static_cast<unsigned long long>(builds), static_cast<unsigned long long>(e.environment().tree_builds),
                static_cast<double>(before), static_cast<double>(e.voice(v).path_length));
    JAGE_CHECK(e.environment().tree_builds == builds);
    JAGE_CHECK(near(e.voice(v).path_length, before, 1e-2));
    a::detach_world(world);
}

// Acceptance: a frame's path updates never exceed the setting.
JAGE_TEST(rooms, a_frames_path_updates_never_exceed_the_setting) {
    a::Engine& e = offline();
    e.impl().desc.path_updates_per_frame = 8;
    e.set_max_voices(64);
    const Scene s = two_rooms();
    listen_at(e, 5, -4);
    const a::GroupId g = hum(e);
    for (int i = 0; i < 40; ++i) (void)play_at(e, g, -9 + static_cast<float>(i % 8), -8 + static_cast<float>(i / 8) * 3);
    frames(e, s, 3);
    std::uint32_t most = 0, frames_spent = 0;
    listen_at(e, 6, -2);  // the listener moved: a new tree, every path waits
    for (int i = 0; i < 10; ++i) {
        frames(e, s, 1);
        most = std::max(most, e.environment().path_updates);
        if (e.environment().path_updates > 0) ++frames_spent;
    }
    std::printf("    40 voices: at most %u path updates a frame over %u frames, %u still waiting\n", most, frames_spent, e.environment().paths_waiting);
    JAGE_CHECK(most == 8 && frames_spent == 5 && e.environment().paths_waiting == 0);
}

// Acceptance: a steady frame with rooms, portals and voices allocates nothing.
JAGE_TEST(rooms, a_steady_frame_allocates_nothing) {
    a::Engine& e = offline();
    e.set_max_voices(64);
    Scene s;
    for (int i = 0; i < 16; ++i) s.zones.push_back(room(static_cast<std::uint64_t>(i + 1), static_cast<float>(i % 4) * 10, static_cast<float>(i / 4) * 10, 10, 10));
    for (int i = 0; i < 12; ++i) s.portals.push_back(door(static_cast<std::uint64_t>(100 + i), static_cast<float>(i % 3) * 10 + 5, static_cast<float>(i / 3) * 10, true));
    for (int i = 0; i < 12; ++i) s.portals.push_back(door(static_cast<std::uint64_t>(200 + i), static_cast<float>(i % 4) * 10, static_cast<float>(i / 4) * 10 + 5, false));
    listen_at(e, 1, 1);
    const a::GroupId g = hum(e, true);
    for (int i = 0; i < 32; ++i) (void)play_at(e, g, static_cast<float>(i % 8) * 5 + 1, static_cast<float>(i / 8) * 9 + 1);
    frames(e, s, 12);
    jage::test_alloc::start();
    frames(e, s, 30);
    const std::uint64_t allocations = jage::test_alloc::stop().thread_count;
    std::printf("    16 rooms, 24 portals, 32 voices: %llu allocations in 30 frames, %zu chains from the listener's room\n", static_cast<unsigned long long>(allocations), e.environment().chains.size());
    JAGE_CHECK(e.environment().rooms.size() == 16 && e.environment().portals.size() == 24);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocations == 0);
}

// Bug: a point in a wall's opening was in no room, so what sounded in a doorway was silent in both rooms.
JAGE_TEST(rooms, a_sound_on_the_portals_plane_is_heard_from_both_rooms) {
    a::Engine& e = offline();
    const Scene s = two_rooms();
    const a::GroupId g = hum(e);
    for (const float x : {-3.0f, 3.0f}) {
        listen_at(e, x, 4);
        const a::VoiceHandle v = play_at(e, g, 0, 4);
        frames(e, s, 4);
        const a::VoiceState st = e.voice(v);
        std::printf("    listener at x %.0f: distance gain %.4f, room %llu of %llu\n", static_cast<double>(x), static_cast<double>(st.distance_gain), static_cast<unsigned long long>(st.room), static_cast<unsigned long long>(e.environment().listener_room));
        JAGE_CHECK(near(st.distance_gain, a::distance_gain(a::Rolloff::Logarithmic, 3, 1, 50), 1e-3) && st.room != 0);
        e.stop(v);
        frames(e, s, 4);
    }
}

// Bug: rooms that end at the faces of the wall between them had no portal, and a listener in the doorway heard neither.
JAGE_TEST(rooms, a_listener_walking_through_a_wall_never_loses_a_sound) {
    a::Engine& e = offline();
    Scene s;
    s.zones = {room(1, -5.15f, 0, 10, 20), room(2, 5.15f, 0, 10, 20, a::ReverbPreset::Room)};
    s.portals = {door(10, 0, 4, true)};
    listen_at(e, -2, 4);
    const a::GroupId g = hum(e);
    const a::VoiceHandle left = play_at(e, g, -4, 4), right = play_at(e, g, 4, 4);
    frames(e, s, 10);
    const a::EnvironmentState& env = e.environment();
    JAGE_CHECK(env.portals.size() == 1 && env.portals[0].front == 2 && env.portals[0].back == 1 && env.portals[0].edge);
    const std::size_t issues = env.issues.size();
    float quietest = 1, share = 1;
    for (int k = 0; k <= 200; ++k) {
        const float x = -2 + 0.02f * static_cast<float>(k);
        listen_at(e, x, 4);
        frames(e, s, 1);
        for (const a::VoiceHandle v : {left, right}) quietest = std::min(quietest, e.voice(v).distance_gain);
        if (std::fabs(x) < 0.14f && env.rooms.size() == 2) share = std::min(share, env.rooms[0].listener_share + env.rooms[1].listener_share);
    }
    std::printf("    at most quiet %.4f (6 m: %.4f), the rooms' reverbs at the listener in the opening %.3f\n", static_cast<double>(quietest),
                static_cast<double>(a::distance_gain(a::Rolloff::Logarithmic, 6, 1, 50)), static_cast<double>(share));
    JAGE_CHECK(quietest > 0.9f * a::distance_gain(a::Rolloff::Logarithmic, 6, 1, 50));
    JAGE_CHECK(near(share, 1, 1e-4) && env.listener_room == 2 && env.issues.size() == issues);
}

// Bug: a resting sound kept the rooms it had before a portal moved over it, so it stayed silent in the opening.
JAGE_TEST(rooms, a_portal_that_moves_over_a_resting_sound_opens_it) {
    a::Engine& e = offline();
    Scene s;
    s.zones = {room(1, -5.15f, 0, 10, 20), room(2, 5.15f, 0, 10, 20, a::ReverbPreset::Room)};
    s.portals = {door(10, 0, -4, true)};
    listen_at(e, -3, 4);
    const a::VoiceHandle v = play_at(e, hum(e), 0, 4);
    frames(e, s, 30);
    const float inside_the_wall = e.voice(v).distance_gain;
    s.portals = {door(10, 0, 4, true)};
    frames(e, s, 30);
    const a::VoiceState st = e.voice(v);
    std::printf("    in the wall %.4f, in the opening %.4f\n", static_cast<double>(inside_the_wall), static_cast<double>(st.distance_gain));
    JAGE_CHECK(inside_the_wall == 0 && near(st.distance_gain, a::distance_gain(a::Rolloff::Logarithmic, 3, 1, 50), 1e-3));
}
