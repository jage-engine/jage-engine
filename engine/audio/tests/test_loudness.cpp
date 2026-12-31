#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "director.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::audio;
namespace j = jage::core::json;

j::Value json(std::string_view text) {
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(j::parse(text, doc, pe));
    return doc;
}

struct Mix {
    a::Engine e;
    std::string error;
    std::vector<float> out;
    Mix() {
        a::EngineDesc d;
        d.device = "offline";
        JAGE_CHECK(e.start(d, error));
        out.reserve(2 * 48000);
        std::uint32_t rate = 0, channels = 0;
        JAGE_CHECK(e.start_tap([this](std::span<const float> block) { out.insert(out.end(), block.begin(), block.end()); }, rate, channels, error));
        JAGE_CHECK(rate == 48000 && channels == 2);
    }
    ~Mix() { e.stop_tap(); }
    Mix(const Mix&) = delete;
    Mix& operator=(const Mix&) = delete;

    a::GroupId group(std::string_view text, float level = 0.25f, bool ramp = false) {
        a::SoundGroupDesc g;
        JAGE_CHECK(a::group_from_json(json(text), {}, {}, g, error));
        jage::assets::AudioClip pcm;
        pcm.sample_rate = 48000;
        pcm.channels = 1;
        pcm.samples.assign(48000, level);
        if (ramp) for (std::size_t i = 0; i < pcm.samples.size(); ++i) pcm.samples[i] *= static_cast<float>(i) / 48000;
        g.variations.push_back({a::make_clip(pcm, a::ClipFormat::Float32, g.id, error)});
        return e.define_group(g);
    }

    a::VoiceHandle play(std::string_view text) { return e.play(group(text)); }
    void run(int steps) { for (int i = 0; i < steps; ++i) e.frame(0.005); }
};

constexpr auto kWindow = R"({"loudness_window":{"enabled":true,"height_db":40,"fall":0.1}})";
constexpr auto kQuiet = R"({"id":"quiet","loudness_db":30,"loop":true,"spatial":"TwoD","stereo_pan":-1})";
constexpr auto kLoud = R"({"id":"loud","loudness_db":90,"loop":true,"spatial":"TwoD","stereo_pan":1})";

std::vector<float> render(bool enabled, bool tags, bool exempt) {
    Mix m;
    auto doc = json(R"({"buses":[{"id":"child","parent":"speech"},{"id":"speech","volume":0.625}]})");
    if (tags) {
        doc.set("loudness_window", json(R"({"height_db":20})")).set("enabled", enabled);
        doc.find("buses")->as_array()[1].set("bypass_window", exempt);
    }
    JAGE_CHECK(m.e.load_mixer(doc, m.error));
    auto left = json(kQuiet);
    left.set("bus", "child");
    auto right = json(kLoud);
    if (!tags) { left.erase("loudness_db"); right.erase("loudness_db"); }
    const auto voice = m.e.play(m.group(j::write(left), 0.25f, true));
    m.run(4);
    (void)m.play(j::write(right));
    m.run(12);
    m.e.set_volume_scale(voice, 0.75f);
    m.run(8);
    return m.out;
}
}

JAGE_TEST(loudness, a_blast_frees_the_mixer_voice_and_the_loop_returns_at_phase_without_a_step) {
    Mix m;
    JAGE_CHECK(m.e.load_mixer(json(kWindow), m.error));
    const auto wind = m.play(kQuiet);
    m.run(20);
    const auto blast = m.play(kLoud);
    m.run(20);
    const auto hidden = m.e.voice(wind);
    JAGE_CHECK(hidden.active && hidden.virtualized && !hidden.real && m.e.stats().real == 1);
    JAGE_CHECK(std::fabs(hidden.time - 0.2) < 0.0001);
    m.e.stop(blast);
    m.run(8);
    JAGE_CHECK(!m.e.voice(wind).real);
    m.run(32);
    JAGE_CHECK(m.e.voice(wind).real && std::fabs(m.e.voice(wind).time - 0.4) < 0.0001);
    JAGE_CHECK(m.out.size() == 38400);
    if (m.out.size() != 38400) return;
    const auto left = [&](std::size_t i) { return m.out[i * 2]; };
    JAGE_CHECK(left(4799) == 0.25f && std::fabs(left(5520) - 0.125f) < 0.001f);
    JAGE_CHECK(left(6240) == 0 && left(9599) == 0 && left(11519) == 0);
    JAGE_CHECK(left(14640) > 0 && left(14640) < 0.17f && left(19199) == 0.25f);
    float jump = 0;
    for (std::size_t i = 4800; i < 19200; ++i) jump = std::max(jump, std::fabs(left(i) - left(i - 1)));
    std::printf("    largest fade step %.7f, returning clock %.7f s\n", static_cast<double>(jump), m.e.voice(wind).time);
    JAGE_CHECK(jump < 0.001f);
}

JAGE_TEST(loudness, disabled_is_byte_identical_and_a_bypassed_branch_keeps_every_sample) {
    const auto plain = render(false, false, false);
    const auto off = render(false, true, false);
    const auto bypass = render(true, true, true);
    const auto on = render(true, true, false);
    const auto same = [&](const auto& data) {
        return !plain.empty() && plain.size() == data.size() && std::memcmp(plain.data(), data.data(), plain.size() * sizeof(float)) == 0;
    };
    JAGE_CHECK(same(off) && same(bypass) && !same(on));
    JAGE_CHECK(!plain.empty() && plain[plain.size() - 2] > 0 && on.size() == plain.size() && on[on.size() - 2] == 0);
}

JAGE_TEST(loudness, the_soft_edge_and_rise_follow_arrival_and_untagged_groups_stay_out) {
    Mix m;
    JAGE_CHECK(m.e.load_mixer(json(R"({"loudness_window":{"enabled":true,"height_db":20,"rise":0.1,"fall":0}})"), m.error));
    const auto low = m.play(kQuiet);
    const auto high = m.play(R"({"id":"high","loudness_db":50,"loop":true,"spatial":"TwoD"})");
    const auto plain = m.play(R"({"id":"plain","loop":true,"spatial":"TwoD"})");
    m.run(10);
    JAGE_CHECK(std::fabs(m.e.voice(low).current_gain - 0.316228f) < 0.0001f);
    m.run(7);
    JAGE_CHECK(std::fabs(m.e.voice(low).current_gain - 0.070627f) < 0.0001f);
    m.run(4);
    JAGE_CHECK(!m.e.voice(low).real && m.e.voice(plain).current_gain == 1);
    m.e.set_volume_scale(high, 0.95f);
    m.run(2);
    JAGE_CHECK(!m.e.voice(low).real);
    m.e.set_volume_scale(high, 0.5f);
    m.run(2);
    JAGE_CHECK(m.e.voice(low).real && std::fabs(m.e.voice(low).current_gain - 0.2f) < 0.0001f);
    m.e.set_volume_scale(high, 0);
    m.run(2);
    JAGE_CHECK(m.e.voice(low).current_gain == 1);
}

JAGE_TEST(loudness, distance_and_occlusion_decide_what_reaches_the_listener) {
    Mix m;
    m.e.set_listener({});
    JAGE_CHECK(m.e.load_mixer(json(kWindow), m.error));
    const auto low = m.play(kQuiet);
    const auto far = m.group(R"({"id":"far","loop":true,"loudness_db":75,"occluded_volume":0.1})");
    a::PlayOptions opts;
    opts.position = {10, 0, 0};
    const auto loud = m.e.play(far, opts);
    m.run(2);
    JAGE_CHECK(m.e.voice(low).real);
    m.e.set_position(loud, {1, 0, 0});
    m.run(2);
    JAGE_CHECK(!m.e.voice(low).real);
    a::OccluderBox wall;
    wall.world[0] = 0.1f;
    wall.world[5] = wall.world[10] = wall.world[15] = 1;
    wall.world[12] = 0.5f;
    m.e.set_occluders(std::span(&wall, 1));
    m.run(100);
    std::printf("    behind the wall: quiet voice real %d, loud voice clarity %.4f\n", m.e.voice(low).real ? 1 : 0, static_cast<double>(m.e.voice(loud).occlusion_clarity));
    JAGE_CHECK(m.e.voice(low).real && m.e.voice(loud).occlusion_clarity < 0.1f);
}

JAGE_TEST(loudness, a_held_one_shot_starts_below_the_floor_and_expires_on_its_own_clock) {
    Mix m;
    JAGE_CHECK(m.e.load_mixer(json(kWindow), m.error));
    (void)m.play(kLoud);
    a::PlayOptions opts;
    opts.hold = true;
    opts.pitch_scale = 2;
    const auto shot = m.e.play(m.group(R"({"id":"shot","loudness_db":20,"spatial":"TwoD"})"), opts);
    JAGE_CHECK(m.e.start_held(shot) && !m.e.voice(shot).real && m.e.voice(shot).virtualized);
    m.run(20);
    const double before = m.e.voice(shot).time;
    m.e.set_paused(true);
    m.run(10);
    JAGE_CHECK(std::fabs(before - 0.2) < 0.0001 && m.e.voice(shot).time == before);
    m.e.set_paused(false);
    m.run(81);
    JAGE_CHECK(!m.e.active(shot) && m.e.stats().real == 1);
}

JAGE_TEST(loudness, authored_values_round_trip_and_bad_settings_are_rejected) {
    Mix m;
    auto doc = json(kWindow);
    doc.set("buses", json(R"([{"id":"voice","bypass_window":true}])"));
    JAGE_CHECK(m.e.load_mixer(doc, m.error));
    const auto saved = m.e.mixer_json();
    JAGE_CHECK(saved.find("loudness_window") && saved.find("buses")->as_array().back().find("bypass_window"));
    const auto id = m.group(kQuiet);
    const auto group = a::group_to_json(*m.e.group(id));
    JAGE_CHECK(group.find("loudness_db") && group.find("loudness_db")->as_double() == 30);
    a::SoundGroupDesc invalid;
    JAGE_CHECK(!a::group_from_json(json(R"({"id":"bad","loudness_db":"big"})"), {}, {}, invalid, m.error));
    for (const char* bad : {R"({"height_db":0})", R"({"rise":-1})", R"({"fall":61})", R"({"enabled":1})"}) {
        doc.set("loudness_window", json(bad));
        JAGE_CHECK(!m.e.load_mixer(doc, m.error));
    }
    JAGE_CHECK(!m.e.load_mixer(json(R"({"buses":[{"id":"bad","bypass_window":1}]})"), m.error));
}

JAGE_TEST(loudness, the_mixer_allocates_nothing_on_the_way_out_or_back) {
    Mix m;
    JAGE_CHECK(m.e.load_mixer(json(kWindow), m.error));
    const auto high = m.group(kLoud);
    (void)m.play(kQuiet);
    m.run(4);
    const auto blast = m.e.play(high);
    jage::test_alloc::start();
    m.run(10);
    m.e.stop(blast);
    m.run(40);
    const auto count = jage::test_alloc::stop().thread_count;
    if (jage::test_alloc::counts()) JAGE_CHECK(count == 0);
    JAGE_CHECK(m.e.stats().real == 1);
}
