#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "director.hpp"
#include "jage/audio/voice.hpp"
#include "effect_commands.hpp"
#include "jage/audio/components.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/audio/voice_over.hpp"
#include "audio_cli.hpp"
#include "chain.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/command_part.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/timing.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/text/localization.hpp"

namespace jage::audio {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

using namespace command_detail;

// bench: N looping 3D voices with resampling, half of them occlusion-filtered, rendered offline; the mixer's cost per voice
// one reverb slot's FDN over a second of 512-frame blocks, in nanoseconds
double slot_ns_per_second() {
    const std::uint32_t rate = 48000;
    dsp::Reverb r(static_cast<float>(rate));
    r.set(reverb_preset(ReverbPreset::Hangar));
    std::vector<float> in(512 * 2), out(512 * 2);
    for (std::size_t i = 0; i < in.size(); ++i) in[i] = 0.1f * static_cast<float>(std::sin(0.01 * static_cast<double>(i)));
    const int blocks = 4 * static_cast<int>(rate / 512);
    const std::int64_t t0 = platform::monotonic_ns();
    for (int b = 0; b < blocks; ++b) r.process(in.data(), out.data(), 512, 2);
    return static_cast<double>(platform::monotonic_ns() - t0) / 4.0;
}

// a bus whose low-pass and high-pass ramp every block, less the same bus unfiltered, per bus and second
double bus_ramp_ns_per_bus_second() {
    const std::uint32_t rate = 48000, frames = 256;
    constexpr int kBuses = 16;
    auto run = [&](bool filtered) {
        Mixer m(rate, 2);
        Command top;
        top.type = CommandType::Topology;
        top.topology.count = kBuses;
        for (int i = 0; i < kBuses; ++i) top.topology.parent[i] = static_cast<std::int8_t>(i == 0 ? -1 : 0);
        (void)m.commands.push(top);
        std::vector<float> out(frames * 2);
        const int blocks = 4 * static_cast<int>(rate / frames);
        std::int64_t spent = 0;
        for (int b = 0; b < blocks; ++b) {
            for (int i = 0; i < kBuses; ++i) {
                Command c;
                c.type = CommandType::Bus;
                c.at = m.clock.load() + frames * 4;
                c.bus = BusCommand{static_cast<std::uint8_t>(i), false, 1, filtered ? 1000.0f + 40.0f * static_cast<float>(b % 50) : 0.0f, filtered ? 80.0f + static_cast<float>(b % 30) : 0.0f};
                (void)m.commands.push(c);
            }
            const std::int64_t t0 = platform::monotonic_ns();
            m.render(out.data(), frames, 0);
            spent += platform::monotonic_ns() - t0;
        }
        return static_cast<double>(spent) / 4.0;
    };
    const double plain = run(false), ramped = run(true);
    return std::max(0.0, ramped - plain) / kBuses;
}

int cmd_bench(std::span<const std::string_view> args) {
    if (!start(args, "offline")) return 1;
    Engine& e = engine();
    e.reset();
    const int voices = static_cast<int>(num(args, "--voices", 128));
    const double seconds = num(args, "--seconds", 10);
    std::string error;
    const ClipFormat format = arg(args, "--format", "adpcm") == "pcm16" ? ClipFormat::Pcm16 : arg(args, "--format", "adpcm") == "float" ? ClipFormat::Float32 : ClipFormat::Adpcm;
    const ClipRef clip = make_clip(tone(220, 2.0, 44100, 0.2f), format, "bench", error);
    // --effects <type>,...: every voice runs this chain of its own, as an AudioSourceEffects gives it
    AudioSourceEffects chain;
    static constexpr std::pair<std::string_view, SourceEffectType> kEffects[] = {{"lowpass", SourceEffectType::LowPass}, {"highpass", SourceEffectType::HighPass}, {"send", SourceEffectType::ReverbSend},
                                                                                 {"echo", SourceEffectType::Echo}, {"distortion", SourceEffectType::Distortion}, {"chorus", SourceEffectType::Chorus}};
    const std::string names = arg(args, "--effects");
    for (std::string_view rest = names; !rest.empty();) {
        const std::string_view name = rest.substr(0, rest.find(','));
        rest = name.size() < rest.size() ? rest.substr(name.size() + 1) : std::string_view{};
        const auto* const found = std::find_if(std::begin(kEffects), std::end(kEffects), [&](const auto& e) { return e.first == name; });
        if (found == std::end(kEffects) || chain.effects.size() == kMaxSourceEffects) {
            std::fputs("audio bench: --effects names up to 8 of lowpass, highpass, send, echo, distortion and chorus\n", stderr);
            e.stop();
            return 2;
        }
        SourceEffect effect;
        effect.type = found->second;
        chain.effects.push_back(effect);
    }
    e.set_max_voices(voices + 8);
    e.set_real_voices(std::min(voices, static_cast<int>(kMaxSlots)));
    Listener l;
    e.set_listener(l, true);
    PlaybackParams p;
    p.loop = true;
    p.max_distance = 100;
    for (int i = 0; i < voices; ++i) {
        PlayOptions o;
        const float a = static_cast<float>(i) * 0.7f;
        o.position = {std::cos(a) * 5, 0, std::sin(a) * 5};
        o.pitch_scale = 0.8f + 0.4f * static_cast<float>(i % 7) / 7.0f;
        source_effects(chain, o.effects);
        PlaybackParams q = p;
        q.occludable = i % 2 == 0;
        q.occluded_volume = 0.5f;
        const VoiceHandle h = e.play(clip, q, o);
        (void)h;
    }
    // half the voices behind a wall, so their low-pass runs
    OccluderBox wall;
    wall.world[0] = wall.world[5] = wall.world[10] = wall.world[15] = 1;
    wall.center = {0, 0, 2};
    wall.size = {20, 4, 0.2f};
    e.set_occluders(std::vector{wall});
    // --sends N: N nested half-weight reverb zones at the listener, so every voice feeds N slots
    const int sends = std::clamp(static_cast<int>(num(args, "--sends", 0)), 0, static_cast<int>(kVoiceSends));
    std::vector<ZoneState> zones;
    static constexpr ReverbPreset kPresets[] = {ReverbPreset::Hangar, ReverbPreset::Room, ReverbPreset::Cave};
    for (int i = 0; i < sends; ++i) {
        ZoneState z;
        z.entity = static_cast<std::uint64_t>(i + 1);
        z.shape = AudioShape::Sphere;
        z.radius = 20;
        z.blend = 40;
        z.falloff = ZoneFalloff::Linear;
        z.priority = i;
        z.behaviours = kZoneReverb;
        z.reverb = kPresets[i];
        z.reverb_params = reverb_preset(kPresets[i]);
        zones.push_back(z);
    }
    EnvironmentFrame env;
    env.zones = zones;
    e.set_environment(env);
    e.frame(0.1);
    const std::uint64_t frames0 = e.mixer_frames();
    const std::int64_t mixer0 = e.stats().mix_total_ns;
    std::int64_t mix = 0;
    const int frames = static_cast<int>(seconds * 60);
    for (int f = 0; f < frames; ++f) {
        const std::int64_t t0 = platform::monotonic_ns();
        e.frame(1.0 / 60);
        mix += platform::monotonic_ns() - t0;
    }
    const Stats s = e.stats();
    const double rendered = static_cast<double>(e.mixer_frames() - frames0) / e.impl().rate;
    e.stop();
    const double per_voice = static_cast<double>(mix) / std::max(1, s.real) / rendered;  // ns of work per voice per second of audio
    Object o;
    o.emplace_back("voices", voices);
    o.emplace_back("real", s.real);
    o.emplace_back("format", arg(args, "--format", "adpcm"));
    if (!names.empty()) o.emplace_back("effects", names);
    o.emplace_back("rendered_seconds", rendered);
    o.emplace_back("wall_ms", static_cast<double>(mix) / 1e6);
    o.emplace_back("ns_per_voice_second", per_voice);
    o.emplace_back("cpu_percent_per_voice", per_voice / 1e9 * 100);
    o.emplace_back("realtime_factor", rendered / (static_cast<double>(mix) / 1e9));
    const double mixer_per_voice = static_cast<double>(s.mix_total_ns - mixer0) / std::max(1, s.real) / rendered;  // the audio thread's part alone
    o.emplace_back("mixer_ns_per_voice_second", mixer_per_voice);
    o.emplace_back("mixer_cpu_percent_per_voice", mixer_per_voice / 1e9 * 100);
    o.emplace_back("sends", sends);
    o.emplace_back("slot_ns_per_second", slot_ns_per_second());
    o.emplace_back("bus_ramp_ns_per_bus_second", bus_ramp_ns_per_bus_second());
    print(Value(std::move(o)));
    return 0;
}

// --zones N: the zone fold over N zones, the listener inside four of them, in microseconds per fold
int cmd_zone_bench(std::span<const std::string_view> args) {
    const int count = std::clamp(static_cast<int>(num(args, "--zones", 64)), 1, 4096);
    const int folds = std::max(1, static_cast<int>(num(args, "--folds", 20000)));
    std::vector<ZoneState> zones(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        ZoneState& z = zones[static_cast<std::size_t>(i)];
        z.entity = static_cast<std::uint64_t>(i + 1);
        z.shape = i % 2 == 0 ? AudioShape::Box : AudioShape::Sphere;
        const bool near = i < 4;
        z.world[12] = near ? 0.5f * static_cast<float>(i) : 40.0f + 9.0f * static_cast<float>(i % 32);
        z.world[14] = near ? 0.0f : 9.0f * static_cast<float>(i / 32);
        z.size = {6, 4, 6};
        z.radius = 4;
        z.blend = 2;
        z.priority = i % 5;
        z.behaviours = kZoneReverb | kZoneFilter | kZoneBusVolumes;
        z.reverb_params = reverb_preset(ReverbPreset::Room);
        z.lowpass_hz = 2000 + 100 * static_cast<float>(i % 7);
        z.bus_volume_count = 1;
        z.bus_volumes[0] = ZoneBusVolume{schema::StringId{static_cast<std::uint64_t>(1 + i % 3)}, -6};
    }
    ZoneFold fold;
    resolve_zones(zones, Vec3{0.7f, 0, 0.2f}, fold);
    const std::int64_t t0 = platform::monotonic_ns();
    std::size_t held = 0;
    for (int f = 0; f < folds; ++f) {
        resolve_zones(zones, Vec3{0.7f + 1e-4f * static_cast<float>(f % 7), 0, 0.2f}, fold);
        held += fold.zones.size();
    }
    const double us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / folds;
    Object o;
    o.emplace_back("zones", count);
    o.emplace_back("holding", static_cast<std::int64_t>(held / static_cast<std::size_t>(folds)));
    o.emplace_back("us_per_fold", us);
    print(Value(std::move(o)));
    return 0;
}

// --rooms N --portals P: a grid of rooms 10 m apart joined by portals; the tree build, one path update and the director's frame
struct RoomGrid { std::vector<ZoneState> zones; std::vector<PortalState> portals; int cols = 1; };
RoomGrid room_grid(int rooms, int portals) {
    RoomGrid g;
    while (g.cols * g.cols < rooms) ++g.cols;
    for (int i = 0; i < rooms; ++i) {
        ZoneState z;
        z.entity = static_cast<std::uint64_t>(i + 1);
        z.shape = AudioShape::Box;
        z.world[12] = static_cast<float>(i % g.cols) * 10;
        z.world[14] = static_cast<float>(i / g.cols) * 10;
        z.size = {10, 4, 10};
        z.blend = 0.2f;
        z.behaviours = kZoneReverb;
        z.reverb = ReverbPreset::Room;
        z.reverb_params = reverb_preset(ReverbPreset::Room);
        z.room = true;
        g.zones.push_back(z);
    }
    // the doors between neighbours, x walls then z walls, then a second door in each wall
    for (int pass = 0; pass < 4 && static_cast<int>(g.portals.size()) < portals; ++pass)
        for (int i = 0; i < rooms && static_cast<int>(g.portals.size()) < portals; ++i) {
            const int c = i % g.cols, r = i / g.cols;
            const bool x_wall = pass % 2 == 0;
            if (x_wall ? (c + 1 >= g.cols || i + 1 >= rooms) : (i + g.cols >= rooms)) continue;
            PortalState p;
            p.entity = 100000 + g.portals.size();
            const float off = pass < 2 ? -2.0f : 2.0f;
            if (x_wall) {
                const float m[16] = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, static_cast<float>(c) * 10 + 5, 0, static_cast<float>(r) * 10 + off, 1};
                std::copy(m, m + 16, p.world);
            } else {
                p.world[12] = static_cast<float>(c) * 10 + off;
                p.world[14] = static_cast<float>(r) * 10 + 5;
            }
            g.portals.push_back(p);
        }
    return g;
}

int cmd_room_bench(std::span<const std::string_view> args) {
    const int rooms = std::clamp(static_cast<int>(num(args, "--rooms", 32)), 1, 4096);
    const int portals = std::clamp(static_cast<int>(num(args, "--portals", 48)), 0, 8192);
    const int voices = std::clamp(static_cast<int>(num(args, "--voices", 128)), 0, static_cast<int>(kMaxPool) - 8);
    const int repeats = std::max(1, static_cast<int>(num(args, "--repeats", 2000)));
    if (!start(args, "null")) return 1;
    Engine& e = engine();
    e.reset();
    const RoomGrid g = room_grid(rooms, portals);
    EnvironmentFrame env;
    env.zones = g.zones;
    env.portals = g.portals;
    e.set_environment(env);
    Listener l;
    l.position = {1, 0, 1};
    e.set_listener(l, true);
    e.frame(1.0 / 60);
    Engine::Impl& m = e.impl();
    // the tree from the corner room
    std::int64_t t0 = platform::monotonic_ns();
    for (int i = 0; i < repeats; ++i) m.build_tree();
    const double tree_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / repeats;
    std::size_t chains = 0;
    for (const RoomChains& c : m.env.chains) chains += c.count;
    // one path from the farthest room the depth reaches
    Vec3 far{1, 0, 1};
    for (std::size_t n = 1; n < m.env.chains.size(); ++n)
        if (m.env.chains[n].count > 0 && m.env.chains[n].chain[0].count >= m.env.portal_depth) { far = {g.zones[n - 1].world[12] + 1.5f, 0, g.zones[n - 1].world[14] - 1.5f}; break; }
    PathResult path;
    t0 = platform::monotonic_ns();
    for (int i = 0; i < repeats; ++i) resolve_path(m.env, Vec3{far.x + 1e-4f * static_cast<float>(i % 5), far.y, far.z}, path);
    const double path_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / repeats;
    // the director's frame with voices spread over the rooms, standing and with the listener walking
    std::string error;
    const ClipRef clip = make_clip(tone(220, 2.0, 48000, 0.2f), ClipFormat::Adpcm, "bench", error);
    e.set_max_voices(voices + 8);
    e.set_real_voices(std::min(voices, 64));
    PlaybackParams p;
    p.loop = true;
    p.max_distance = 60;
    p.occludable = true;
    for (int i = 0; i < voices; ++i) {
        PlayOptions o;
        const ZoneState& z = g.zones[static_cast<std::size_t>(i % rooms)];
        o.position = {z.world[12] - 3 + static_cast<float>(i % 7), 0, z.world[14] - 3 + static_cast<float>(i % 5)};
        (void)e.play(clip, p, o);
    }
    for (int i = 0; i < 30; ++i) e.frame(1.0 / 60);
    auto run = [&](bool walking) {
        std::vector<double> us;
        const std::uint64_t builds = m.env.tree_builds;
        for (int f = 0; f < 600; ++f) {
            if (walking) {
                l.position = {1 + 0.05f * static_cast<float>(f % 120), 0, 1 + 0.02f * static_cast<float>(f % 120)};
                e.set_listener(l, true);
            }
            e.set_environment(env);
            const std::int64_t a = platform::monotonic_ns();
            e.frame(1.0 / 60);
            us.push_back(static_cast<double>(platform::monotonic_ns() - a) / 1000.0);
        }
        std::sort(us.begin(), us.end());
        Object o;
        o.emplace_back("median_us", us[us.size() / 2]);
        o.emplace_back("p99_us", us[us.size() * 99 / 100]);
        o.emplace_back("tree_builds", static_cast<std::int64_t>(m.env.tree_builds - builds));
        return Value(std::move(o));
    };
    Value standing = run(false), walking = run(true);
    Object o;
    o.emplace_back("rooms", rooms);
    o.emplace_back("portals", static_cast<std::int64_t>(g.portals.size()));
    o.emplace_back("portal_depth", static_cast<std::int64_t>(m.env.portal_depth));
    o.emplace_back("chains", static_cast<std::int64_t>(chains));
    o.emplace_back("tree_us", tree_us);
    o.emplace_back("path_portals", static_cast<std::int64_t>(path.portals));
    o.emplace_back("path_us", path_us);
    o.emplace_back("voices", voices);
    o.emplace_back("frame_standing", std::move(standing));
    o.emplace_back("frame_walking", std::move(walking));
    o.emplace_back("path_updates_per_frame", static_cast<std::int64_t>(e.desc().path_updates_per_frame));
    e.reset();
    e.stop();
    print(Value(std::move(o)));
    return 0;
}

// A table of tone groups for the bench and the probe: each surface's kinds play a short tone of their own.
void tone_table(Engine& e, std::span<const std::string_view> surfaces, SurfaceTable& t) {
    std::string error;
    t = SurfaceTable{};
    t.default_surface = std::string(surfaces.front());
    t.kinds[static_cast<std::size_t>(SurfaceKind::Land)] = SurfaceKindRange{true, 1, 8, 0.3f, 1};
    t.kinds[static_cast<std::size_t>(SurfaceKind::Impact)] = SurfaceKindRange{true, 0.5f, 10, 0.1f, 1};
    t.kinds[static_cast<std::size_t>(SurfaceKind::Slide)] = SurfaceKindRange{true, 0.3f, 6, 0.1f, 0.8f};
    for (std::size_t i = 0; i < surfaces.size(); ++i) {
        SurfaceDesc sd;
        sd.id = std::string(surfaces[i]);
        for (std::size_t k = 0; k < kSurfaceKinds; ++k) {
            SoundGroupDesc g;
            g.id = "bench/" + sd.id + "-" + std::string(surface_kind_name(static_cast<SurfaceKind>(k)));
            g.params.loop = k == static_cast<std::size_t>(SurfaceKind::Slide);
            g.params.max_distance = 60;
            g.voice_limit = 16;
            g.variations.push_back(Variation{make_clip(tone(200 + 40.0 * static_cast<double>(i * kSurfaceKinds + k), g.params.loop ? 1.0 : 0.08, 48000, 0.2f), ClipFormat::Pcm16, g.id, error)});
            (void)e.define_group(g);
            sd.kinds[k].stops[0] = SurfaceStop{g.id, 1};
        }
        t.surfaces.push_back(std::move(sd));
    }
}

// --surfaces N [--contacts M]: the system audio.surfaces a frame with N walking characters and M spheres landing at once (M3)
int cmd_surface_bench(std::span<const std::string_view> args) {
    const int characters = std::clamp(static_cast<int>(num(args, "--surfaces", 64)), 0, 4096);
    const int contacts = std::clamp(static_cast<int>(num(args, "--contacts", 256)), 0, 4096);
    const int rounds = std::max(1, static_cast<int>(num(args, "--rounds", 20)));
    const int frames = std::max(2, static_cast<int>(num(args, "--frames", 60)));
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    d.contact_log = static_cast<std::uint32_t>(std::max(1024, contacts * 2));
    std::string error;
    if (!e.start(d, error)) { std::fprintf(stderr, "audio bench: %s\n", error.c_str()); return 1; }
    e.reset();
    static constexpr std::string_view kSurfaces[] = {"stone", "metal", "wood", "grass"};
    SurfaceTable table;
    tone_table(e, kSurfaces, table);
    set_surface_table(table, 0, {});
    Listener l;
    e.set_listener(l, true);
    scene::link_builtin_components();
    link_components();
    const std::uint64_t ground_material = 0x5f0a0d0000000001ull, sphere_material = 0x5f0a0d0000000002ull;
    physics::bind_material(ground_material, physics::MaterialValues{schema::intern("stone"), 0.7f, 0.1f});
    physics::bind_material(sphere_material, physics::MaterialValues{schema::intern("metal"), 0.4f, 0.2f});
    std::vector<double> frame_us, impact_us;
    std::uint64_t played = 0, impact_played = 0, records = 0, raised = 0;
    for (int round = 0; round < rounds; ++round) {
        ecs::World world;
        const ecs::Entity ground = world.create<scene::Transform, physics::RigidBody, physics::Collider>();
        world.get<physics::RigidBody>(ground)->motion = physics::MotionType::Static;
        physics::Collider& gc = *world.get<physics::Collider>(ground);
        gc.size = {400, 1, 400};
        gc.material.id = ground_material;
        world.get<scene::Transform>(ground)->position = {0, -0.5f, 0};
        int side = 1;
        while (side * side < contacts) ++side;
        for (int i = 0; i < contacts; ++i) {
            const ecs::Entity b = world.create<scene::Transform, physics::RigidBody, physics::Collider>();
            physics::Collider& c = *world.get<physics::Collider>(b);
            c.shape = physics::ShapeKind::Sphere;
            c.size = {0.4f, 0.4f, 0.4f};
            c.material.id = sphere_material;
            world.get<scene::Transform>(b)->position = {static_cast<float>(i % side) * 1.5f - 20, 0.6f, static_cast<float>(i / side) * 1.5f - 20};
        }
        std::vector<ecs::Entity> walkers;
        for (int i = 0; i < characters; ++i) {
            const ecs::Entity c = world.create<scene::Transform, physics::CharacterMotor, SurfaceFootsteps>();
            world.get<scene::Transform>(c)->position = {static_cast<float>(i % 8) * 3 + 40, 0, static_cast<float>(i / 8) * 3};
            physics::CharacterMotor& m = *world.get<physics::CharacterMotor>(c);
            m.grounded = true;
            m.ground_material.id = ground_material;
            m.velocity = {1.5f, 0, 0};
            walkers.push_back(c);
        }
        scene::TransformSystem transforms;
        physics::sync(world);
        const Stats before = e.stats();
        for (int f = 0; f < frames; ++f) {
            physics::step(world, 1.0f / 60);
            for (const ecs::Entity c : walkers) world.get<scene::Transform>(c)->position.x += 1.5f / 60;
            (void)transforms.update(world);
            const Stats at = e.stats();
            const std::int64_t t0 = platform::monotonic_ns();
            surfaces_frame(world, static_cast<std::uint64_t>(f + 1));
            const double us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0;
            const Stats after = e.stats();
            e.frame(1.0 / 60);
            if (contacts > 0 && after.surface_raised - at.surface_raised >= static_cast<std::uint64_t>(contacts)) {
                impact_us.push_back(us);
                impact_played += after.surface_played - at.surface_played;
            } else {
                frame_us.push_back(us);
            }
        }
        const Stats end = e.stats();
        played += end.surface_played - before.surface_played;
        records += end.surface_events - before.surface_events;
        raised += end.surface_raised - before.surface_raised;
        physics::release(world);
    }
    clear_surface_tables();
    e.reset();
    e.stop();
    auto median = [](std::vector<double> v) { if (v.empty()) return 0.0; std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    auto worst = [](const std::vector<double>& v) { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()); };
    Object o;
    o.emplace_back("characters", characters);
    o.emplace_back("contacts", contacts);
    o.emplace_back("rounds", rounds);
    o.emplace_back("frames", frames);
    o.emplace_back("walk_frame_us_median", median(frame_us));
    o.emplace_back("walk_frame_us_max", worst(frame_us));
    o.emplace_back("impact_frames", static_cast<std::int64_t>(impact_us.size()));
    o.emplace_back("impact_frame_us_median", median(impact_us));
    o.emplace_back("impact_frame_us_max", worst(impact_us));
    o.emplace_back("plays_per_impact_frame", impact_us.empty() ? 0.0 : static_cast<double>(impact_played) / static_cast<double>(impact_us.size()));
    o.emplace_back("plays_started", static_cast<std::int64_t>(played));
    o.emplace_back("events_raised", static_cast<std::int64_t>(raised));
    o.emplace_back("events_played", static_cast<std::int64_t>(records));
    o.emplace_back("budget", static_cast<std::int64_t>(d.surface_events_per_frame));
    print(Value(std::move(o)));
    return 0;
}

// A metal room's reverb and a muffled room's filter on a footsteps bus: the listener in each hears its zone, between them neither.
bool probe_zones() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    BusDesc steps;
    steps.id = "footsteps";
    (void)e.define_bus(steps);
    bool ok = true;
    {
        ecs::World world;
        scene::link_builtin_components();
        link_components();
        const ecs::Entity metal = world.create<scene::Transform, AudioZone>();
        AudioZone& m = *world.get<AudioZone>(metal);
        m.size = {8, 4, 8};
        m.blend = 1;
        m.behaviours = kZoneReverb;
        m.reverb = ReverbPreset::Hangar;
        const ecs::Entity soft = world.create<scene::Transform, AudioZone>();
        world.get<scene::Transform>(soft)->position = {20, 0, 0};
        AudioZone& s = *world.get<AudioZone>(soft);
        s.shape = AudioShape::Sphere;
        s.radius = 4;
        s.blend = 1;
        s.behaviours = kZoneFilter;
        s.filter_bus = schema::intern("footsteps");
        s.lowpass_hz = 800;
        const ecs::Entity ears = world.create<scene::Transform, AudioListener>();
        scene::TransformSystem transforms;
        attach_world(world, std::string_view{});
        auto at = [&](float x) {
            world.get<scene::Transform>(ears)->position = {x, 0, 0};
            (void)transforms.update(world);
            host_frame(1.0 / 60);
            return &e.environment();
        };
        const EnvironmentState* env = at(0);
        ok &= check(env->listener.zones.size() == 1 && env->listener.zones[0].entity == metal.id() && env->listener.zones[0].reverb == 1.0f, "the listener in the metal room hears its reverb at full weight");
        ok &= check(!env->slots.empty() && env->slots[0].owner == SlotOwner::Zone && env->slots[0].entity == metal.id(), "the metal room's reverb takes a slot");
        env = at(20);
        ok &= check(env->listener.filters.size() == 1 && std::fabs(env->listener.filters[0].lowpass_hz - 800) < 1, "the listener in the muffled room has the footsteps bus at 800 Hz");
        env = at(10);
        ok &= check(env->listener.zones.empty() && env->listener.filters.empty(), "between the rooms no zone holds the listener");
        detach_world(world);
    }
    e.reset();
    e.stop();
    return ok;
}

// Rooms offline: a hum in a hangar heard from the room next door comes through the door, its hangar reverb in the output, and a shut door muffles it.
bool probe_rooms() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    bool ok = true;
    {
        ecs::World world;
        scene::link_builtin_components();
        link_components();
        auto room = [&](float x, ReverbPreset preset) {
            const ecs::Entity r = world.create<scene::Transform, AudioZone, AudioRoom>();
            world.get<scene::Transform>(r)->position = {x, 0, 0};
            AudioZone& z = *world.get<AudioZone>(r);
            z.size = {10, 4, 20};
            z.blend = 0.1f;
            z.behaviours = kZoneReverb;
            z.reverb = preset;
            return r;
        };
        const ecs::Entity hangar = room(-5, ReverbPreset::Hangar);
        (void)room(5, ReverbPreset::Room);
        const ecs::Entity gate = world.create<scene::Transform, AudioPortal>();
        scene::Transform& gt = *world.get<scene::Transform>(gate);
        gt.position = {0, 0, 4};
        gt.rotation = {0, 0.70710678f, 0, 0.70710678f};  // its front to +x
        const ecs::Entity ears = world.create<scene::Transform, AudioListener>();
        world.get<scene::Transform>(ears)->position = {5, 0, -4};
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        attach_world(world, std::string_view{});
        PlaybackParams p;
        p.loop = true;
        p.max_distance = 50;
        PlayOptions o;
        o.position = {-5, 0, -4};
        const VoiceHandle v = e.play(make_clip(tone(220, 1.0, 48000, 0.2f), ClipFormat::Float32, "probe", error), p, o);
        for (int i = 0; i < 20; ++i) host_frame(1.0 / 60);
        const EnvironmentState& env = e.environment();
        const VoiceState st = e.voice(v);
        int slot = -1;
        for (const RoomInfo& r : env.rooms) if (r.entity == hangar.id()) slot = r.slot;
        ok &= check(env.rooms.size() == 2 && env.portals.size() == 1 && env.portals[0].edge, "two rooms and one door between them");
        ok &= check(st.room == hangar.id() && st.portals == 1 && st.path_length > 10.5f, "the hum stands in the hangar and comes through the door, a longer way than the 10 m straight line");
        ok &= check(slot >= 0 && env.slots[static_cast<std::size_t>(slot)].peak > 1e-4f, "the hangar's reverb sounds while the listener stands next door");
        const float open_gain = st.distance_gain;
        world.get<AudioPortal>(gate)->open = 0;
        for (int i = 0; i < 3; ++i) host_frame(1.0 / 60);
        ok &= check(e.voice(v).distance_gain < open_gain * 0.1f && e.voice(v).lowpass_hz > 0, "the shut door lowers and muffles it");
        detach_world(world);
    }
    e.reset();
    e.stop();
    return ok;
}

// Surface events offline: a character's strides on a metal floor play the metal profile, inside a carpet zone the carpet one, muffled.
bool probe_surfaces() {
    Engine& e = engine();
    EngineDesc d;
    d.device = "offline";
    std::string error;
    if (!check(e.start(d, error), "the offline engine starts")) return false;
    e.reset();
    static constexpr std::string_view kSurfaces[] = {"stone", "metal", "carpet"};
    SurfaceTable table;
    tone_table(e, kSurfaces, table);
    set_surface_table(table, 0, {});
    const std::uint64_t metal = 0x5f0a0d0000000101ull;
    physics::bind_material(metal, physics::MaterialValues{schema::intern("metal"), 0.4f, 0.1f});
    bool ok = true;
    {
        ecs::World world;
        scene::link_builtin_components();
        link_components();
        const ecs::Entity walker = world.create<scene::Transform, physics::CharacterMotor, SurfaceFootsteps>();
        physics::CharacterMotor& m = *world.get<physics::CharacterMotor>(walker);
        m.grounded = true;
        m.ground_material.id = metal;
        m.velocity = {1, 0, 0};
        world.get<SurfaceFootsteps>(walker)->walk_stride = 0.5f;
        const ecs::Entity room = world.create<scene::Transform, AudioZone>();
        world.get<scene::Transform>(room)->position = {10, 0, 0};
        AudioZone& z = *world.get<AudioZone>(room);
        z.size = {4, 4, 4};
        z.blend = 0;
        z.behaviours = kZoneSurfaces;
        z.surface_override = schema::intern("carpet");
        z.surface_lowpass_hz = 900;
        const ecs::Entity ears = world.create<scene::Transform, AudioListener>();
        (void)ears;
        scene::TransformSystem transforms;
        attach_world(world, std::string_view{});
        std::uint64_t step = 0;
        auto walk = [&](float from, float to) {
            for (int k = 0; from + 0.12f * static_cast<float>(k) <= to + 1e-4f; ++k) {
                world.get<scene::Transform>(walker)->position = {from + 0.12f * static_cast<float>(k), 0, 0};
                (void)transforms.update(world);
                host_frame(1.0 / 60);
                surfaces_frame(world, ++step);
            }
        };
        const std::size_t before = recent_surface_events(1e9).size();
        walk(0, 1.68f);
        std::vector<SurfaceEventRecord> events = recent_surface_events(1e9);
        ok &= check(events.size() == before + 3, "1.68 m at a 0.5 m stride raise three steps");
        ok &= check(!events.empty() && schema::intern_text(events.back().contact.surface[0]) == "metal" && events.back().voices == 1, "the steps on the metal floor play the metal profile");
        walk(9, 10.56f);
        events = recent_surface_events(1e9);
        ok &= check(!events.empty() && events.back().overridden && schema::intern_text(events.back().contact.surface[0]) == "carpet", "inside the zone the carpet profile plays");
        ok &= check(!events.empty() && events.back().lowpass_hz > 800 && events.back().lowpass_hz < 1000, "and the zone's low-pass is on the step");
        detach_world(world);
    }
    clear_surface_tables();
    e.reset();
    e.stop();
    return ok;
}

// The bundled content: share/jage/audio of an installed engine, engine/audio/content of a checkout's build
std::string content_dir() {
    const std::string exe = platform::executable_directory();
    for (const char* up : {"../share/jage/audio", "../../share/jage/audio", "../../../share/jage/audio", "../../../../share/jage/audio", "../../../engine/audio/content", "../../../../engine/audio/content"}) {
        const std::string n = platform::normalize(platform::join(exe, up));
        if (platform::is_directory(n)) return n;
    }
    return {};
}

struct EnvironmentBenchReport {
    int voices = 0, real = 0;
    std::uint32_t rooms = 0, portals = 0, convolution_slots = 0;
    double director_median_us = 0, director_p99_us = 0, cpu_permille_median = 0, cpu_permille_max = 0;
    std::uint64_t underruns = 0;
};
// The M5 setup on a started engine, then `seconds` of real-time frames measured (0: the setup alone).
bool run_environment_bench(Engine& e, const std::string& content, double seconds, EnvironmentBenchReport& out, std::string& error);

// --environment: the whole of M5 on the null device in real time: 128 voices in 32 rooms with 48 portals, 4 slots of which two run
// convolution, a compressor and an EQ on 4 buses; the director's frame, the mixer's share of the audio thread and underruns
int cmd_environment_bench(std::span<const std::string_view> args) {
    const double seconds = std::max(1.0, num(args, "--seconds", 60));
    std::string content = arg(args, "--content", content_dir());
    Engine& e = engine();
    EngineDesc d = e.desc();
    d.device = arg(args, "--device", "null");
    d.reverb_slots = 4;
    d.real_voices = 64;
    d.max_voices = 160;
    std::string error;
    if (!e.start(d, error)) { std::fprintf(stderr, "audio bench: %s\n", error.c_str()); return 1; }
    e.reset();
    EnvironmentBenchReport r;
    if (!run_environment_bench(e, content, seconds, r, error)) { std::fprintf(stderr, "audio bench --environment: %s\n", error.c_str()); e.stop(); return 1; }
    e.stop();
    Object o;
    o.emplace_back("seconds", Value(seconds));
    o.emplace_back("voices", Value(static_cast<std::int64_t>(r.voices)));
    o.emplace_back("real", Value(static_cast<std::int64_t>(r.real)));
    o.emplace_back("rooms", Value(static_cast<std::int64_t>(r.rooms)));
    o.emplace_back("portals", Value(static_cast<std::int64_t>(r.portals)));
    o.emplace_back("convolution_slots", Value(static_cast<std::int64_t>(r.convolution_slots)));
    o.emplace_back("director_median_us", Value(r.director_median_us));
    o.emplace_back("director_p99_us", Value(r.director_p99_us));
    o.emplace_back("cpu_permille_median", Value(r.cpu_permille_median));
    o.emplace_back("cpu_permille_max", Value(r.cpu_permille_max));
    o.emplace_back("underruns", Value(static_cast<std::int64_t>(r.underruns)));
    o.emplace_back("content", Value(content));
    print(Value(std::move(o)));
    return 0;
}

bool run_environment_bench(Engine& e, const std::string& content, double seconds, EnvironmentBenchReport& out, std::string& error) {
    out = EnvironmentBenchReport{};
    const std::string ir_dir = platform::join(content, "impulse_responses");
    const std::string metal = platform::join(ir_dir, "metal-room.ir.wav"), church = platform::join(ir_dir, "church.ir.wav");
    if (!platform::exists(metal) || !platform::exists(church)) { error = "no bundled impulse responses under " + ir_dir; return false; }
    // four buses, each with a compressor and an eq
    for (int b = 0; b < 4; ++b) {
        BusDesc bd;
        bd.id = "bus" + std::to_string(b);
        EffectDesc eq = default_effect(dsp::EffectType::Eq, "eq");
        eq.values[static_cast<std::size_t>(dsp::effect_param_index(dsp::EffectType::Eq, "bands"))] = 4;
        bd.effects = {default_effect(dsp::EffectType::Compressor, "comp"), eq};
        (void)e.define_bus(bd);
    }
    // 32 rooms in a grid, two of them with convolution chains, joined by 48 doors
    EffectChainDesc metal_chain, church_chain;
    metal_chain.id = "metal";
    church_chain.id = "church";
    EffectDesc cm = default_effect(dsp::EffectType::Convolution, "ir");
    cm.ir_path = metal;
    metal_chain.effects = {cm};
    EffectDesc cc = default_effect(dsp::EffectType::Convolution, "ir");
    cc.ir_path = church;
    church_chain.effects = {cc};
    const Engine::ChainId metal_id = e.define_chain(metal_chain), church_id = e.define_chain(church_chain);
    std::vector<ZoneState> zones;
    std::vector<PortalState> portals;
    constexpr int kCols = 8, kRooms = 32;
    for (int i = 0; i < kRooms; ++i) {
        ZoneState z;
        z.entity = static_cast<std::uint64_t>(i + 1);
        z.shape = AudioShape::Box;
        z.world[12] = static_cast<float>(i % kCols) * 10;
        z.world[14] = static_cast<float>(i / kCols) * 10;
        z.size = {10, 4, 10};
        z.blend = 0.2f;
        z.behaviours = kZoneReverb;
        z.reverb = ReverbPreset::Room;
        z.reverb_params = reverb_preset(ReverbPreset::Room);
        z.room = true;
        z.chain = i == 0 ? metal_id : i == 1 ? church_id : 0;
        zones.push_back(z);
    }
    for (int i = 0; i < kRooms && portals.size() < 48; ++i) {
        const int c = i % kCols, r = i / kCols;
        if (c + 1 < kCols) {
            PortalState p;
            p.entity = 1000 + portals.size();
            const float m[16] = {0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, static_cast<float>(c) * 10 + 5, 0, static_cast<float>(r) * 10, 1};
            std::copy(m, m + 16, p.world);
            portals.push_back(p);
        }
        if (i + kCols < kRooms && portals.size() < 48) {
            PortalState p;
            p.entity = 1000 + portals.size();
            p.world[12] = static_cast<float>(c) * 10;
            p.world[14] = static_cast<float>(r) * 10 + 5;
            portals.push_back(p);
        }
    }
    EnvironmentFrame env;
    env.zones = zones;
    env.portals = portals;
    // the listener between the two convolution rooms, so both are heard: one inside, one next door
    Listener l;
    l.position = {3, 0, 0};
    e.set_listener(l, true);
    jage::assets::AudioClip tone;
    tone.sample_rate = 48000;
    tone.channels = 1;
    tone.samples.resize(48000);
    for (std::size_t i = 0; i < tone.samples.size(); ++i) tone.samples[i] = 0.1f * std::sin(static_cast<float>(i) * 0.03f + static_cast<float>(i % 97) * 0.001f);
    const ClipRef clip = make_clip(tone, ClipFormat::Adpcm, "bench", error);
    if (clip == nullptr) return false;
    for (int v = 0; v < 128; ++v) {
        PlaybackParams p;
        p.loop = true;
        p.bus = "bus" + std::to_string(v % 4);
        p.max_distance = 60;
        p.occludable = true;
        PlayOptions o;
        const ZoneState& z = zones[static_cast<std::size_t>(v % kRooms)];
        o.position = {z.world[12] - 3 + static_cast<float>(v % 7), 0, z.world[14] - 3 + static_cast<float>(v % 5)};
        (void)e.play(clip, p, o);
    }
    // let the responses load on the clip worker before the measured span
    for (int i = 0; i < 600; ++i) {
        e.set_environment(env);
        e.frame(1.0 / 60);
        int conv = 0;
        for (const SlotState& s : e.environment().slots) conv += s.chain != 0 && !s.levels.empty() ? 1 : 0;
        const auto& irs = e.impl().irs;
        if (conv >= 2 && std::any_of(irs.begin(), irs.end(), [](const auto& x) { return x.ir != nullptr; })) break;
        platform::sleep_ns(5'000'000);
    }
    const Stats before = e.stats();
    std::vector<double> director, permille;
    const std::int64_t start = platform::monotonic_ns();
    const std::int64_t frame_ns = 1'000'000'000 / 60;
    std::int64_t next = start;
    while (platform::monotonic_ns() - start < static_cast<std::int64_t>(seconds * 1e9)) {
        e.set_environment(env);
        const std::int64_t t0 = platform::monotonic_ns();
        e.frame(1.0 / 60);
        director.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1000.0);
        permille.push_back(static_cast<double>(e.impl().mixer != nullptr ? e.impl().mixer->load_permille.load(std::memory_order_relaxed) : 0));
        next += frame_ns;
        const std::int64_t wait = next - platform::monotonic_ns();
        if (wait > 0) platform::sleep_ns(wait);
    }
    const Stats after = e.stats();
    std::sort(director.begin(), director.end());
    std::sort(permille.begin(), permille.end());
    out.voices = after.voices;
    out.real = after.real;
    out.rooms = static_cast<std::uint32_t>(e.environment().rooms.size());
    out.portals = static_cast<std::uint32_t>(e.environment().portals.size());
    for (const SlotState& s : e.environment().slots) out.convolution_slots += s.chain == metal_id || s.chain == church_id ? 1 : 0;
    out.director_median_us = director.empty() ? 0 : director[director.size() / 2];
    out.director_p99_us = director.empty() ? 0 : director[director.size() * 99 / 100];
    out.cpu_permille_median = permille.empty() ? 0 : permille[permille.size() / 2];
    out.cpu_permille_max = permille.empty() ? 0 : permille.back();
    out.underruns = after.underruns - before.underruns;
    return true;
}

int cmd_acoustics(std::span<const std::string_view> args) {
    const auto rest = args.subspan(1);
    if (!arg(rest, "--zones").empty()) return cmd_zone_bench(rest);
    if (!arg(rest, "--surfaces").empty()) return cmd_surface_bench(rest);
    if (!arg(rest, "--rooms").empty()) return cmd_room_bench(rest);
    if (!arg(rest, "--effect").empty()) return cmd_effect_bench(rest);
    if (std::find(rest.begin(), rest.end(), std::string_view("--environment")) != rest.end()) return cmd_environment_bench(rest);
    return cmd_bench(rest);
}

}  // namespace

namespace {
constexpr core::BenchParameter kEnvironmentParams[] = {{"content", "", "the bundled audio content folder (default: share/jage/audio of the engine)"}};
core::BenchOutcome environment_scene(core::BenchSession& session, const void*, std::string& error) {
    Engine& e = engine();
    EngineDesc d = e.desc();
    d.device = "null";
    d.reverb_slots = 4;
    d.real_voices = 64;
    d.max_voices = 160;
    if (!e.start(d, error)) return core::BenchOutcome::Unsupported;
    e.reset();
    EnvironmentBenchReport r;
    const std::string content = content_dir();
    if (!run_environment_bench(e, content, 0, r, error)) { e.stop(); return core::BenchOutcome::Unsupported; }
    while (session.begin_step()) {
        e.frame(1.0 / 60);
        session.end_step();
        session.counter("audio-cpu-permille", static_cast<std::int64_t>(e.impl().mixer != nullptr ? e.impl().mixer->load_permille.load(std::memory_order_relaxed) : 0));
    }
    session.fact("underruns", Value(static_cast<std::int64_t>(e.stats().underruns)));
    e.reset();
    e.stop();
    return core::BenchOutcome::Ran;
}
}  // namespace

JAGE_BENCH_SCENE({"audio/environment", "audio", "engine", "128 voices in 32 rooms with 48 portals, two convolution rooms, a compressor and an eq on four buses, on the null device",
                  600, 60, 0, 0, {}, {}, kEnvironmentParams, &environment_scene, nullptr});

}  // namespace jage::audio

JAGE_TEST_SCENE_PROBE("zones", "audio", &jage::audio::probe_zones);
JAGE_TEST_SCENE_PROBE("surfaces", "audio", &jage::audio::probe_surfaces);
JAGE_TEST_SCENE_PROBE("rooms", "audio", &jage::audio::probe_rooms);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"audio", "bench",
              "[--device <backend>] [--period <frames>] [--rate <hz>] [--voices N] [--seconds S] [--format adpcm|pcm16|float] [--sends 0-3] [--effects <type>,...] | bench --zones N [--folds N] | bench --surfaces N [--contacts M] [--rounds R] [--frames F] | bench --rooms N [--portals P] [--voices V] [--repeats R] | bench --environment [--seconds S] [--content <dir>]",
              &jage::audio::cmd_acoustics, {.values = "voices format sends effects zones folds surfaces contacts rounds frames rooms portals repeats",
                                               .paths = "content", .flags = "environment"}});
