// A format-2 scene with a ReverbZone renders the samples it rendered before audio zones (manual 30, "Audio zones").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"
#include "internal.hpp"

namespace a = jage::audio;

namespace {

// a fresh offline engine per run, so no reverb tail of one run reaches the next
a::Engine& restarted() {
    a::Engine& e = a::engine();
    if (e.running()) e.stop();
    a::EngineDesc d;
    d.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(d, error));
    e.reset();
    return e;
}

// 0.5 s of the master output with the listener at x and a 2D tone feeding the reverb
std::vector<float> render_at(const jage::scene::Document& expanded, float x) {
    a::Engine& e = restarted();
    jage::ecs::World world;
    (void)jage::scene::instantiate(expanded, world);
    const jage::ecs::Entity ears = world.create<jage::scene::Transform, a::AudioListener>();
    world.get<jage::scene::Transform>(ears)->position = {x, 0, 0};
    jage::scene::TransformSystem transforms;
    (void)transforms.update(world);
    a::attach_world(world);
    a::host_frame(1.0 / 60);
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.25f * std::sin(static_cast<float>(i) * 0.037f) * (i < 4800 ? 1.0f : 0.0f);
    std::string error;
    const a::ClipRef clip = a::make_clip(c, a::ClipFormat::Float32, "zone-migration", error);
    std::vector<float> out;
    std::uint32_t rate = 0, channels = 0;
    JAGE_CHECK(e.start_tap([&](std::span<const float> s) { out.insert(out.end(), s.begin(), s.end()); }, rate, channels, error));
    a::PlaybackParams p;
    p.spatial = a::SpatialMode::TwoD;
    p.reverb_send = 1;
    (void)e.play(clip, p);
    for (int f = 0; f < 30; ++f) a::host_frame(1.0 / 60);
    e.stop_tap();
    a::detach_world(world);
    e.reset();
    out.resize(24000 * 2, 0.0f);
    return out;
}

}  // namespace

// Acceptance (manual 30, "Audio zones"): inside min_distance, between the distances and outside, the same samples as before within 1e-4.
JAGE_TEST(zones, a_format_2_reverb_zone_scene_renders_the_samples_it_rendered_before) {
    jage::scene::link_builtin_components();
    a::link_components();
    jage::scene::Project project;
    std::string error;
    JAGE_CHECK(project.open(std::string(JAGE_AUDIO_FIXTURES) + "/zone-migration", error));
    jage::scene::Document doc, expanded;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(project.load_document("main", doc, issues, error));
    jage::scene::PrefabCache cache;
    JAGE_CHECK(jage::scene::expand_prefabs(doc, jage::scene::project_prefab_loader(project, cache), expanded, issues));
    std::vector<float> all;
    for (const float x : {1.0f, 4.0f, 8.0f}) {
        const std::vector<float> run = render_at(expanded, x);
        all.insert(all.end(), run.begin(), run.end());
    }
    double wet = 0;
    for (std::size_t i = 24000 * 2 / 2; i < 24000 * 2; ++i) wet = std::max(wet, static_cast<double>(std::fabs(all[i])));
    JAGE_CHECK(wet > 1e-3);  // inside the hall the tail sounds after the tone ended
    std::vector<std::uint8_t> bytes(all.size() * sizeof(float));
    std::memcpy(bytes.data(), all.data(), bytes.size());
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(std::string(JAGE_AUDIO_REFS) + "/reverb_zone_migration.f32", bytes, ref, true)) {
        JAGE_CHECK(ref.size() == bytes.size());
        double worst = 0;
        for (std::size_t i = 0; i * sizeof(float) < ref.size() && i < all.size(); ++i) {
            float r = 0;
            std::memcpy(&r, ref.data() + i * sizeof(float), sizeof(float));
            worst = std::max(worst, std::fabs(static_cast<double>(r) - static_cast<double>(all[i])));
        }
        std::printf("    worst sample difference %.3g\n", worst);
        JAGE_CHECK(worst < 1e-4);
    }
}

// Acceptance (manual 30, "Bus filters"): a bus low-pass that turns on mid-tone crossfades over a block, no step above the tone's own.
JAGE_TEST(zones, a_bus_filter_turning_on_takes_no_step_above_the_tones_own) {
    a::Mixer m(48000, 2);
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 1;
    c.samples.resize(48000);
    for (std::size_t i = 0; i < c.samples.size(); ++i) c.samples[i] = 0.25f * std::sin(static_cast<float>(i) * 0.26f);
    std::string error;
    const a::ClipRef clip = a::make_clip(c, a::ClipFormat::Float32, "ramp", error);
    a::Command start;
    start.type = a::CommandType::Start;
    start.generation = 1;
    start.start = {clip.get(), nullptr, 0, 0, true, false, false, 0, 1, false, 0, a::VoiceCurve::none(), a::VoiceCurve::none()};
    a::Command params;
    params.type = a::CommandType::Params;
    params.generation = 1;
    params.params.gains[0][0] = params.params.gains[0][1] = 1;
    params.params.step = 1;
    params.params.shadow_hz[0] = params.params.shadow_hz[1] = 20000;
    JAGE_CHECK(m.commands.push(start) && m.commands.push(params));
    std::vector<float> out(256 * 2);
    float last = 0, steady = 0, transition = 0;
    for (int b = 0; b < 8; ++b) {
        m.render(out.data(), 256, 0);
        for (std::uint32_t f = 0; f < 256; ++f) {
            const float d = std::fabs(out[f * 2] - last);
            last = out[f * 2];
            if (b >= 1 && b < 4) steady = std::max(steady, d);
            if (b == 4 || b == 5) transition = std::max(transition, d);
        }
        if (b == 3) {
            a::Command bus;
            bus.type = a::CommandType::Bus;
            bus.bus = {0, false, 1, 1500, 0};
            JAGE_CHECK(m.commands.push(bus));
        }
    }
    std::printf("    steady step %.4f, at the filter's start %.4f\n", static_cast<double>(steady), static_cast<double>(transition));
    JAGE_CHECK(steady > 0.01f);
    JAGE_CHECK(transition <= steady * 1.05f);
}
