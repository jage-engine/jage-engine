#include "../src/hardware_menu.hpp"
#include "../src/hardware_test.hpp"
#include "../../rendergraph/tests/late_spans.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "jage/build/app.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/rhi/gpu_runs.hpp"
#include "jage/test/test.hpp"

namespace hw = jage::player::hardware;
namespace json = jage::core::json;

JAGE_TEST(hardware_stats, stations_sort_follow_a_curve_and_hold_at_the_authored_pose) {
    hw::Route route;
    std::string error;
    JAGE_CHECK(!route.prepare(error));
    route.stations = {{{2}, {2, 0, 0}, {}}, {{1}, {1, 1, 0}, {0, 1, 0, 0}}, {{0}, {0, 0, 0}, {}}};
    JAGE_CHECK(route.prepare(error));
    const auto mid = route.pose(1, 0.5);
    JAGE_CHECK(mid.m[13] > mid.m[12]);
    const auto held = route.pose(1, 2);
    JAGE_CHECK(held.m[12] == 1 && held.m[13] == 1 && held.m[0] == -1);
    route.stations[1].timing.order = 2;
    JAGE_CHECK(!route.prepare(error));
    route.stations[1].timing.order = 1;
    route.stations[1].point = route.stations.front().point;
    JAGE_CHECK(!route.prepare(error));
    route.stations[1].point = {1, 1, 0};
    for (auto& s : route.stations) s.timing.hold_seconds = 0;
    JAGE_CHECK(!route.prepare(error));
    route.stations.resize(129);
    JAGE_CHECK(!route.prepare(error));
}

JAGE_TEST(hardware_stats, nearest_rank_separate_clocks_and_missing_device_readings) {
    hw::Samples samples;
    for (int i = 100; i > 0; --i) samples.cpu.push_back(i);
    const auto report = samples.report("low", 90);
    JAGE_CHECK(report.find("cpu")->find("p50_ms")->as_double() == 50);
    JAGE_CHECK(report.find("cpu")->find("p95_ms")->as_double() == 95);
    JAGE_CHECK(report.find("cpu")->find("p99_ms")->as_double() == 99);
    JAGE_CHECK(report.find("gpu")->find("p95_ms")->is_null());
    JAGE_CHECK(report.find("verdict")->as_string() == "slow");
    samples.gpu = {110, 10};
    JAGE_CHECK(samples.report("medium", 110).find("verdict")->as_string() == "pass");
    JAGE_CHECK(samples.cost() == 110);
}

JAGE_TEST(hardware_stats, highest_passing_or_fastest_fallback_and_settings_scope) {
    const std::array<double, 3> costs{13, 9, 21};
    JAGE_CHECK(hw::recommend(costs, 15) == 1);
    JAGE_CHECK(hw::recommend(costs, 8) == 1);
    JAGE_CHECK(hw::recommend(costs, 21) == 2);
    jage::test::TempDir dir("recommendation");
    const auto path = dir.child("graphics.json");
    jage::renderer::QualitySettings quality;
    jage::renderer::QualityRequest q;
    q.profile = "desktop";
    q.tier = "high";
    quality.configure(q, path, "a");
    JAGE_CHECK(!quality.save_recommendation("unknown"));
    JAGE_CHECK(quality.save_recommendation("medium"));
    JAGE_CHECK(quality.set("shadows.levels", "2", jage::renderer::QualitySource::Player));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "medium" && quality.active().settings.shadow_levels == 2);
    quality.configure(q, path, "a", false);
    JAGE_CHECK(quality.active().tier == "high");
    quality.configure(q, path, "b", true);
    JAGE_CHECK(quality.active().tier == "high");
    q.profile = "other";
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "high");
    q.profile = "desktop";
    q.tier = {};
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.default_tier() == "medium" && quality.project_tier() != "medium" && quality.set_player_tier("high"));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "high" && quality.set_player_tier(quality.default_tier()));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "medium");
    // the first start's advice: a tier with a scale of its own, kept with the picture it was measured at, below every key of the player
    jage::renderer::QualitySettings fresh;
    fresh.configure(q, dir.child("fresh.json"), "a", true);
    JAGE_CHECK(fresh.tier_is_default() && fresh.tier_is_free() && fresh.scale_is_free("high") && fresh.scale_is_free("low") && fresh.advice().tier.empty() && fresh.tier_scale("low") < 1 && fresh.tier_scale("high") == 1);
    fresh.advise({"high", 0.65, 1920 * 1080, 15.5});
    JAGE_CHECK(std::abs(fresh.resolve_change("high", json::Value(json::Object{})).settings.render_scale - 0.65f) < 1e-4f);
    JAGE_CHECK(fresh.resolve_change("medium", json::Value(json::Object{})).settings.render_scale == 1 && fresh.save());
    fresh.configure(q, dir.child("fresh.json"), "a", true);
    JAGE_CHECK(fresh.tier_is_default() && fresh.active().tier == "high" && std::abs(fresh.active().settings.render_scale - 0.65f) < 1e-4f && fresh.advice().pixels == 1920 * 1080 && fresh.advice().lowered_ms == 15.5);
    fresh.configure(q, dir.child("fresh.json"), "a", false);
    JAGE_CHECK(fresh.active().settings.render_scale == 1);
    fresh.configure(q, dir.child("fresh.json"), "a", true);
    JAGE_CHECK(fresh.set("render.scale", "0.9", jage::renderer::QualitySource::Player) && !fresh.scale_is_free("high"));
    fresh.configure(q, dir.child("fresh.json"), "a", true);
    JAGE_CHECK(std::abs(fresh.active().settings.render_scale - 0.9f) < 1e-4f);
    // Bug: the first start lowered what the project itself had set; a tier it names since the check stands too
    const auto project = [](std::string_view text) { json::Value v; json::ParseError e; JAGE_CHECK(json::parse(text, v, e)); return v; };
    const json::Value scaled = project(R"({"renderer": {"render_scale": 0.9}})"), tiered = project(R"({"quality": {"tiers": {"medium": {"render_scale": 0.8}}}})"),
                      named = project(R"({"quality": {"default": "medium"}})");
    q.project_settings = &scaled;
    fresh.configure(q, dir.child("none.json"), "a", true);
    JAGE_CHECK(fresh.tier_is_free() && !fresh.scale_is_free("high") && !fresh.scale_is_free("low"));
    q.project_settings = &tiered;
    fresh.configure(q, dir.child("none.json"), "a", true);
    JAGE_CHECK(fresh.tier_is_free() && fresh.scale_is_free("high") && !fresh.scale_is_free("medium"));
    fresh.advise({"low", 0.6, 1920 * 1080, 14});
    JAGE_CHECK(fresh.save());
    q.project_settings = &named;
    fresh.configure(q, dir.child("none.json"), "a", true);
    JAGE_CHECK(!fresh.tier_is_free() && fresh.active().tier == "medium" && fresh.active().settings.render_scale == 1 && fresh.advice().tier.empty());
    q.project_settings = nullptr;
    q.tier = "high";
    fresh.configure(q, dir.child("other.json"), "a", true);
    JAGE_CHECK(!fresh.tier_is_default());
}

JAGE_TEST(hardware_stats, redaction_and_endpoint_policy) {
    JAGE_CHECK(hw::fact("Model 3 (rev 2)") == "Model 3 (rev 2)");
    for (const auto* s : {"", "x@example.org", "10.0.3.142", "device\nname", "/Users/test", "C:\\Users\\test", "12345678901234567"})
        JAGE_CHECK(hw::fact(s) == "unknown");
    const auto configured = [](const char* url) {
        return hw::endpoint(json::Object{{"player", json::Object{{"hardware_test_endpoint", url}}}});
    };
    JAGE_CHECK(hw::endpoint(json::Object{}).empty());
    JAGE_CHECK(configured("http://example.org").empty());
    JAGE_CHECK(configured("https://person@example.org").empty());
    JAGE_CHECK(configured("http://127.0.0.1:8000/test") == "http://127.0.0.1:8000/test");
    JAGE_CHECK(configured("https://example.org/test") == "https://example.org/test");
}

namespace {
jage::rendergraph::FrameData reading(std::uint64_t frame, std::uint64_t ns, std::uint64_t delay = 2) {
    jage::rendergraph::FrameData d;
    d.frame = frame;
    if (frame >= delay) {
        d.gpu_frame = frame - delay;
        d.gpu_frame_ns = ns;
        d.gpu_pending_from = d.gpu_frame + 1;
    }
    return d;
}
}  // namespace

JAGE_TEST(hardware_stats, only_loaded_holds_contribute_even_with_delayed_gpu_readback) {
    using namespace jage;
    scene::link_builtin_components();
    renderer::link_renderer_components();
    spline::link_spline_components();
    ecs::World world;
    (void)world.create<renderer::Camera, scene::Transform>();
    for (std::uint32_t i = 0; i < 3; ++i) {
        const auto station = world.create<spline::JageHardwareStation, scene::Transform, scene::SceneOwner>();
        JAGE_CHECK(world.set(station, scene::SceneOwner{i == 2 ? 2u : 1u}));
        JAGE_CHECK(world.set(station, scene::Transform::from_position({static_cast<float>(i), 0, 0})));
        JAGE_CHECK(world.set(station, spline::JageHardwareStation{i % 2, 0.01f, 0, i == 0 ? 0.05f : 0}));
    }
    std::string error;
    hw::Flight flight;
    const json::Value settings(json::Object{{"player", json::Object{{"hardware_test_target_fps", 50}}}});
    if (!flight.start(world, 1, {"low"}, settings, error)) {
        JAGE_CHECK(false);
        return;
    }
    std::int64_t now = 1;
    JAGE_CHECK(flight.next(now, reading(0, 0), true, true, error));
    for (std::uint64_t frame = 1; frame <= 7 && !flight.complete(); ++frame) {
        flight.submitted(now, frame == 3 ? 5'000'000 : 9'000'000);
        now += frame == 3 ? 60'000'000 : 20'000'000;
        auto data = reading(frame, frame == 7 ? 23'000'000 : 1'000'000, 4);
        JAGE_CHECK(flight.next(now, data, true, frame != 1, error));
        JAGE_CHECK(flight.complete() == (frame == 7));
    }
    JAGE_CHECK(flight.complete());
    if (!flight.complete()) return;
    const auto result = flight.result({}, 640, 480, 60, 10);
    const auto& tier = result.find("tiers")->as_array().front();
    JAGE_CHECK(tier.find("load_ms")->as_double() == 40);
    JAGE_CHECK(tier.find("hitches")->as_int() == 1);
    JAGE_CHECK(tier.find("cpu")->find("frames")->as_int() == 1);
    JAGE_CHECK(tier.find("cpu")->find("p95_ms")->as_double() == 5);
    JAGE_CHECK(tier.find("gpu")->find("frames")->as_int() == 1);
    JAGE_CHECK(tier.find("gpu")->find("p95_ms")->as_double() == 23);
    JAGE_CHECK(tier.find("verdict")->as_string() == "slow");
}

// Bug: a station whose impostors take longer than two minutes to capture ended the test as if nothing went on there.
JAGE_TEST(hardware_stats, a_station_is_waited_for_while_something_is_still_made) {
    using namespace jage;
    scene::link_builtin_components();
    renderer::link_renderer_components();
    spline::link_spline_components();
    ecs::World world;
    (void)world.create<renderer::Camera, scene::Transform>();
    const auto station = world.create<spline::JageHardwareStation, scene::Transform>();
    JAGE_CHECK(world.set(station, spline::JageHardwareStation{0, 0.01f, 0, 0.05f}));
    const auto last = world.create<spline::JageHardwareStation, scene::Transform>();  // a route has two stations or more
    JAGE_CHECK(world.set(last, scene::Transform::from_position({1, 0, 0})) && world.set(last, spline::JageHardwareStation{1, 0.01f, 0, 0}));
    std::string error;
    hw::Flight flight;
    JAGE_CHECK(flight.start(world, 0, {"low"}, json::Value(json::Object{}), error));
    std::int64_t now = 1;
    std::uint64_t frame = 0, made = 0;
    const auto pause = [&](bool active) {
        flight.submitted(now, 1'000'000);
        now += 1'200'000'000'000;
        return flight.next(now, reading(++frame, 0), active, false, error);
    };
    JAGE_CHECK(pause(false));
    JAGE_CHECK(flight.next(now, reading(frame, 0), true, true, error));
    JAGE_CHECK(pause(true));
    const auto second = [&] {
        flight.submitted(now, 1'000'000);
        now += 1'000'000'000;
        return flight.next(now, reading(++frame, 1'000'000), true, false, error, made);
    };
    bool waits = true;
    for (int s = 0; s < 400 && waits; ++s) { made += s % 100 == 0 ? 1 : 0; waits = second(); }
    JAGE_CHECK(waits && error.empty());
    int left = 0;
    while (left < 400 && second()) ++left;
    std::printf("    given up %d s after the last step\n", left);
    JAGE_CHECK(left < 125 && error.find("timed out") != std::string::npos);
}

JAGE_TEST(hardware_stats, the_first_start_counts_every_late_frame_after_warmup) {
    using Step = hw::FirstStart::Step;
    jage::rendergraph::testing::LateSpans dev;
    jage::rendergraph::Graph graph(dev);
    graph.set_frame_timer(true);
    hw::FirstStart start({{"low", 1}, {"high", 1}}, {"high", 1}, 16);
    hw::FirstStart once({{"low", 1}, {"high", 1}}, {"high", 1}, 16);
    Step step = Step::Measure, old_step = Step::Measure;
    unsigned frames = 0, old_frames = 0;
    while ((step == Step::Measure || old_step == Step::Measure) && old_frames < 300 && frames < 300) {
        dev.begin_frame();
        graph.begin();
        jage::rendergraph::PassDesc pass;
        pass.name = "draw";
        pass.side_effects = true;
        pass.execute = [](jage::rendergraph::PassContext&) {};
        (void)graph.add_pass(std::move(pass));
        JAGE_CHECK(graph.compile());
        graph.execute();
        const auto& data = graph.frame_data();
        if (old_step == Step::Measure) {
            std::uint64_t ns = 0;
            if (data.frame >= dev.frames_in_flight()) (void)dev.frame_gpu_span(dev.frame_index() - dev.frames_in_flight(), ns);
            old_step = once.next(reading(data.frame, ns), true, true);
            ++old_frames;
        }
        dev.end_frame();
        if (step == Step::Measure) {
            ++frames;
            step = start.next(data, true, true);
        }
    }
    std::printf("    first start: %u frames with one query per frame, %u with late readings, median %.6f ms\n", old_frames, frames, start.last_ms());
    JAGE_CHECK(old_step == Step::Done && old_frames == 135);
    JAGE_CHECK(step == Step::Done && frames == 45 && std::llround(start.last_ms() * 1e6) == 9'000'025);
}

JAGE_TEST(hardware_stats, the_first_start_rejects_readings_from_the_previous_quality) {
    using Step = hw::FirstStart::Step;
    hw::FirstStart start({{"low", 1, true}, {"high", 1, true}}, {"high", 1}, 16);
    for (std::uint64_t f = 0; f < 43; ++f)
        JAGE_CHECK(start.next(reading(f, 80'000'000), true, true) == (f == 42 ? Step::Lower : Step::Measure));
    JAGE_CHECK(start.next(reading(43, 80'000'000), false, true) == Step::Measure);
    for (std::uint64_t f = 44; f <= 88; ++f) {
        const auto d = reading(f, f < 58 ? 80'000'000 : 10'000'000, 4);
        JAGE_CHECK(start.next(d, true, true) == (f == 88 ? Step::Done : Step::Measure));
    }
    JAGE_CHECK(start.choice().tier == "low" && start.last_ms() == 10);
}

JAGE_TEST(hardware_stats, the_first_start_pays_for_the_pixels_the_upscaler_really_draws) {
    namespace r = jage::renderer;
    const jage::test::TempDir dir("start-upscaler");
    const auto play = [&](std::string_view backend) {
        const json::Value settings(json::Object{{"renderer", json::Object{{"upscaler", json::Value(backend)}}}});
        r::QualityRequest q;
        q.project_settings = &settings;
        q.profile = "desktop";
        r::QualitySettings quality;
        const std::string file = dir.child(std::string(backend) + ".json");
        quality.configure(q, file, "gpu", true);
        std::vector<hw::FirstStart::Choice> tiers;
        for (const auto& t : quality.tiers()) tiers.push_back(quality.tier_picture(t));
        hw::FirstStart check(std::move(tiers), quality.tier_picture("high"), 1000.0 / 60);
        auto drawn = quality.active().settings;
        for (std::uint64_t frame = 0; frame < 500; ++frame) {
            const double scale = static_cast<double>(drawn.upscaler == r::UpscalerBackend::None ? drawn.render_scale : r::upscaler_scale(drawn.upscaler, drawn.upscaler_mode));
            const auto cost = static_cast<std::uint64_t>(42'000'000 * scale * scale);
            const auto step = check.next(reading(frame, cost), true, true);
            if (step == hw::FirstStart::Step::Measure) continue;
            const auto choice = check.choice();
            std::printf("    %s %s %.4f, %.3f ms\n", r::upscaler_name(drawn.upscaler).data(), choice.tier.c_str(), scale, check.last_ms());
            if (step == hw::FirstStart::Step::Done) {
                JAGE_CHECK(std::abs(choice.scale - scale) < 1e-5);
                JAGE_CHECK(check.last_ms() == static_cast<double>(cost) / 1e6);
                if (backend == "fsr") JAGE_CHECK(drawn.upscaler_mode == r::UpscalerMode::Balanced);
                quality.advise(hw::advice_after(check, {}, "high", 1920 * 1080));
                JAGE_CHECK(quality.save());
                quality.configure(q, file, "gpu", true);
                JAGE_CHECK(quality.active().settings.upscaler_mode == drawn.upscaler_mode);
                return choice.tier;
            }
            quality.advise_meanwhile({choice.tier, check.scaled() ? choice.scale : 0.0, 1920 * 1080});
            drawn = quality.resolve_change(choice.tier, json::Value(json::Object{})).settings;
        }
        return std::string();
    };
    const std::string tier = play("none");
    JAGE_CHECK(tier == "high");
    JAGE_CHECK(play("fsr") == tier);
    JAGE_CHECK(play("xess") == tier);
}

JAGE_TEST(hardware_stats, the_first_start_keeps_an_upscaler_mode_somebody_chose) {
    namespace r = jage::renderer;
    const jage::test::TempDir dir("start-mode");
    const json::Value settings(json::Object{{"renderer", json::Object{{"upscaler", "fsr"}}}});
    r::QualityRequest q;
    q.project_settings = &settings;
    for (const auto source : {r::QualitySource::Game, r::QualitySource::Player}) {
        r::QualitySettings quality;
        quality.configure(q, dir.child("quality.json"), "gpu", true);
        JAGE_CHECK(quality.set("render.upscaler_mode", "native_aa", source));
        quality.advise_meanwhile({"high", 0.5, 1920 * 1080});
        JAGE_CHECK(!quality.scale_is_free("high") && quality.tier_scale("high") == 1);
        JAGE_CHECK(quality.resolve_change("high", json::Object{}).settings.upscaler_mode == r::UpscalerMode::NativeAa);
    }
    const json::Value fixed(json::Object{{"renderer", json::Object{{"upscaler", "fsr"}, {"upscaler_mode", "performance"}}}});
    q.project_settings = &fixed;
    r::QualitySettings quality;
    quality.configure(q, {}, "gpu", true);
    JAGE_CHECK(!quality.scale_is_free("high") && quality.tier_scale("high") == 0.5);
}

// the first start draws fewer pixels, then takes the next lower tier, until the loaded frames fit; it never goes below half the size of the lowest tier
JAGE_TEST(hardware_stats, the_first_start_lowers_the_scale_then_the_tier_until_the_loaded_frames_fit) {
    using Start = hw::FirstStart;
    using Step = Start::Step;
    jage::build::HardwareTestSettings hardware;
    std::string error;
    JAGE_CHECK(jage::build::read_hardware_test_settings(json::Object{}, hardware, error));
    const double budget = hardware.budget_ms();
    JAGE_CHECK(budget == 1000.0 / 60 && hardware.auto_tier);
    JAGE_CHECK(jage::build::read_hardware_test_settings(json::Object{{"player", json::Object{{"hardware_test_target_fps", 30}, {"auto_tier", false}}}}, hardware, error));
    JAGE_CHECK(hardware.budget_ms() == 1000.0 / 30 && !hardware.auto_tier);
    const std::vector<Start::Choice> tiers{{"low", 0.75}, {"medium", 1}, {"high", 1}};
    // the GPU's answer with the current choice; a run ends at the first answer that is not Measure
    std::uint64_t frame = 0;
    const auto until = [&](Start& f, double ms, bool loaded = true) {
        Step s = Step::Measure;
        for (int i = 0; i < 100 && s == Step::Measure; ++i) s = f.next(reading(frame++, static_cast<std::uint64_t>(ms * 1e6)), true, loaded);
        return s;
    };
    const auto draws = [](const Start& f, std::string_view tier, double scale) { return f.choice().tier == tier && std::abs(f.choice().scale - scale) < 1e-6; };
    Start laptop(tiers, {"high", 1}, budget);  // the measured frames of a built-in graphics chip at 1920x1080
    JAGE_CHECK(laptop.possible() && until(laptop, 80, false) == Step::Measure);  // nothing counts while the scene loads
    JAGE_CHECK(until(laptop, 29) == Step::Lower && draws(laptop, "high", 0.7) && laptop.scaled());
    JAGE_CHECK(laptop.next(reading(frame++, 29'000'000), false, true) == Step::Measure);  // the change is under way
    JAGE_CHECK(until(laptop, 17) == Step::Lower && draws(laptop, "high", 0.65));
    JAGE_CHECK(until(laptop, 15) == Step::Done && draws(laptop, "high", 0.65) && laptop.first_ms() == 29 && laptop.last_ms() == 15);
    Start slow(tiers, {"high", 1}, budget);
    JAGE_CHECK(until(slow, 90) == Step::Lower && draws(slow, "high", 0.6) && slow.scaled());
    JAGE_CHECK(slow.next(reading(frame++, 90'000'000), false, true) == Step::Measure);  // the size is under way, and cannot be enough
    JAGE_CHECK(slow.next(reading(frame++, 80'000'000), true, true) == Step::Lower && draws(slow, "medium", 0.6));
    JAGE_CHECK(until(slow, 40) == Step::Lower && draws(slow, "low", 0.6));
    JAGE_CHECK(until(slow, 30) == Step::Lower && draws(slow, "low", 0.5));
    JAGE_CHECK(until(slow, 20) == Step::Done && draws(slow, "low", 0.5) && slow.lowered());
    Start held(tiers, {"high", static_cast<double>(0.6f)}, budget);  // a size as the settings hold it is not asked for again
    JAGE_CHECK(until(held, 30) == Step::Lower && draws(held, "medium", 0.6));
    // a tier below whose size the project fixed shows no larger picture again
    Start authored({{"low", 0.75, true}, {"medium", 1}, {"high", 1}}, {"high", 1}, budget);
    JAGE_CHECK(until(authored, 90) == Step::Lower && draws(authored, "high", 0.75));
    JAGE_CHECK(until(authored, 60) == Step::Lower && draws(authored, "medium", 0.75) && until(authored, 50) == Step::Lower && draws(authored, "low", 0.75));
    JAGE_CHECK(until(authored, 30) == Step::Done && draws(authored, "low", 0.75));
    Start whole({{"low", 1, true}, {"high", 1}}, {"high", 1}, budget);
    JAGE_CHECK(until(whole, 90) == Step::Lower && draws(whole, "low", 1));
    Start fixed({{"low", 0.75}, {"medium", 0.9, true}, {"high", 1, true}}, {"high", 1}, budget);  // the game, the player or the project set the scale
    JAGE_CHECK(until(fixed, 20) == Step::Lower && draws(fixed, "medium", 0.9));
    JAGE_CHECK(until(fixed, 20) == Step::Lower && draws(fixed, "low", 0.75) && until(fixed, 20) == Step::Lower && draws(fixed, "low", 0.65));
    JAGE_CHECK(!Start({{"high", 0.9, true}}, {"high", 0.9}, budget).possible());  // the project set both
    Start fast(tiers, {"high", 1}, budget);
    JAGE_CHECK(until(fast, 9) == Step::Done && draws(fast, "high", 1));
    Start blind(tiers, {"high", 1}, budget);
    Step s = Step::Measure;
    for (int i = 0; i < 4000 && s == Step::Measure; ++i) s = blind.next(reading(frame++, 0), true, true);
    JAGE_CHECK(s == Step::Unknown && blind.blind() && draws(blind, "high", 1));
    Start loading(tiers, {"high", 1}, budget);  // a first start that derives for minutes is measured once its scene stands
    for (int i = 0; i < 20000; ++i) JAGE_CHECK(loading.next(reading(frame++, 90'000'000), true, false) == Step::Measure);
    JAGE_CHECK(until(loading, 29) == Step::Lower && draws(loading, "high", 0.7) && until(loading, 15) == Step::Done);
    // Bug: a machine that was slow once, on battery or beside a build, stayed at the lowered quality for good.
    Start again(tiers, {"low", 0.5}, budget);
    JAGE_CHECK(until(again, 6) == Step::Done && !again.blind() && again.recovered(15) && !again.recovered(9));
    JAGE_CHECK(!Start(tiers, {"low", 0.5}, budget).possible() && !Start(tiers, {"cinema", 1}, budget).possible());
}

namespace {
// A graphics chip that gets frames without a pause: a frame's work takes `ms`, its first pass begins `early` ms before the frame before is done and waits for it.
class BusyChip {
public:
    std::uint64_t frame(double ms, double early) {
        const auto ns = [](double v) { return static_cast<std::int64_t>(v * 1e6); };
        ++frame_;
        runs_.begin(frame_);
        runs_.begin(frame_);
        runs_.end(frame_, {ns(at_ - early), ns(at_ + 0.1)});
        runs_.end(frame_, {ns(at_), ns(at_ + ms)});
        at_ += ms;
        std::uint64_t time = 0;
        return runs_.time(frame_, time) ? time : 0;
    }

private:
    jage::rhi::FrameRuns runs_;
    std::uint64_t frame_ = 0;
    double at_ = 1000;
};
// The first start on that chip, whose frame takes `fixed` ms and `pixels` ms at the full size; returns what it draws with in the end and the time that takes.
JAGE_TEST(hardware_stats, the_next_tier_a_check_can_come_to_is_the_one_below_its_choice) {
    using Start = hw::FirstStart;
    const std::vector<Start::Choice> tiers{{"low", 0.75}, {"medium", 1}, {"high", 1}};
    JAGE_CHECK(Start(tiers, {"high", 1}, 16).below() == "medium" && Start(tiers, {"medium", 1}, 16).below() == "low");
    JAGE_CHECK(Start(tiers, {"low", 0.75}, 16).below().empty() && Start(tiers, {"absent", 1}, 16).below().empty());
}

struct Started { hw::FirstStart::Choice choice; double ms = 0; int lowered = 0; };
Started first_start_on(double fixed, double pixels, double early, double budget) {
    hw::FirstStart f({{"low", 0.75}, {"medium", 1}, {"high", 1}}, {"high", 1}, budget);
    BusyChip chip;
    Started s;
    const auto cost = [&] { return fixed + pixels * f.choice().scale * f.choice().scale; };
    for (int i = 0; i < 1000; ++i) {
        const auto step = f.next(reading(static_cast<std::uint64_t>(i), chip.frame(cost(), early)), true, true);
        if (step == hw::FirstStart::Step::Lower) ++s.lowered;
        else if (step != hw::FirstStart::Step::Measure) break;
    }
    s.choice = f.choice();
    s.ms = cost();
    return s;
}
}  // namespace

// Bug: on a chip with no pause between frames the first start read each frame's time with the end of the frame before in it and lowered a picture that fitted.
JAGE_TEST(hardware_stats, the_first_start_keeps_the_quality_of_overlapping_frames_that_fit_and_ends_within_the_budget_where_they_do_not) {
    const double budget = 1000.0 / 60;
    // the measured shapes: one camera that takes 15 ms and begins 7.2 ms early, and one with a second camera that begins 14 ms early
    for (const auto& [ms, early] : {std::pair{15.0, 7.2}, std::pair{15.0, 14.6}, std::pair{16.5, 16.0}}) {
        const Started s = first_start_on(0, ms, early, budget);
        std::printf("    %.1f ms a frame, begun %.1f ms early: tier %s at %.2f\n", ms, early, s.choice.tier.c_str(), s.choice.scale);
        JAGE_CHECK(s.lowered == 0 && s.choice.tier == "high" && s.choice.scale == 1);
    }
    // over the budget it lowers until the frame fits, no further than one step below the largest size that keeps the 8 % of room, overlapping or not
    for (const double share : {0.0, 0.3}) for (const double ms : {17.0, 18.0, 20.0, 24.0, 28.0}) for (const double early : {0.0, 7.2, 14.0}) {
        const Started s = first_start_on(ms * share, ms * (1 - share), early, budget);
        const double larger = s.choice.scale + 0.05, next = ms * share + ms * (1 - share) * larger * larger;
        if (early == 7.2) std::printf("    %.1f ms a frame, %.0f %% of it whatever the size: tier %s at %.2f, %.2f ms\n", ms, share * 100, s.choice.tier.c_str(), s.choice.scale, s.ms);
        JAGE_CHECK(s.lowered > 0 && s.ms <= budget);
        if (s.choice.tier == "high") JAGE_CHECK(next > 0.92 * budget);
    }
}

// Bug: a chip far over the budget drew 31 frames at each size and stepped through the tiers at full size, half a minute at 19 frames a second.
JAGE_TEST(hardware_stats, a_chip_far_over_the_budget_has_a_smaller_picture_after_nine_calm_frames_and_never_a_larger_one_again) {
    using Start = hw::FirstStart;
    const double budget = 1000.0 / 60;
    struct Cost { std::string_view tier; double fixed, pixels; };
    // measured at 1280x720 on a built-in graphics chip: high 51.8 ms and 23.8 at 0.6, medium 49.3, low 23.1 at 0.75 and 16.1 at 0.6; deck lies between
    constexpr std::array<Cost, 4> costs{{{"low", 3.7, 34.5}, {"deck", 6, 39}, {"medium", 7.5, 41.8}, {"high", 8.05, 43.75}}};
    Start f({{"low", 0.75}, {"deck", 0.75}, {"medium", 1}, {"high", 1}}, {"high", 1}, budget);
    const auto cost = [&] {
        const Start::Choice c = f.choice();
        const auto it = std::find_if(costs.begin(), costs.end(), [&](const Cost& at) { return at.tier == c.tier; });
        return it->fixed + it->pixels * c.scale * c.scale;
    };
    double played = 0, size = 1;
    int frames = 0, first = 0, grown = 0;
    Start::Step step = Start::Step::Measure;
    while (step != Start::Step::Done && step != Start::Step::Unknown && frames < 1000) {
        ++frames;
        played += cost();
        step = f.next(reading(static_cast<std::uint64_t>(frames), static_cast<std::uint64_t>(cost() * 1e6)), true, true, true);
        if (step != Start::Step::Lower) continue;
        std::printf("    after %d frames and %.0f ms: tier %s at %.2f\n", frames, played, f.choice().tier.c_str(), f.choice().scale);
        if (first == 0) first = frames;
        grown += f.choice().scale > size ? 1 : 0;
        size = f.choice().scale;
    }
    JAGE_CHECK(step == Start::Step::Done && f.choice().tier == "low" && std::abs(f.choice().scale - 0.6) < 1e-6 && cost() <= budget);
    JAGE_CHECK(first == 12 + 9 && frames < 160 && grown == 0);  // about 1.1 s and 3.7 s of play at those costs
    // near the budget nine frames say too little: 31 decide, calm or not
    for (const bool calm : {false, true}) {
        Start little({{"low", 0.75}, {"high", 1}}, {"high", 1}, budget);
        int waited = 0;
        while (waited < 100 && little.next(reading(static_cast<std::uint64_t>(waited), 29'000'000), true, true, calm) == Start::Step::Measure) ++waited;
        JAGE_CHECK(waited == 12 + 30 && std::abs(little.choice().scale - 0.7) < 1e-6);
    }
}

// Frames in which something was made, loaded or resized never decide alone, and a chip without a clock lowers nothing.
JAGE_TEST(hardware_stats, a_strong_chip_whose_first_frames_make_and_load_keeps_its_quality) {
    using Start = hw::FirstStart;
    const double budget = 1000.0 / 60;
    const std::vector<Start::Choice> tiers{{"low", 0.75}, {"high", 1}};
    // 26 frames of 40 ms, then the picture's own 9 ms; `calm`: what the player says of those 26
    const auto run = [&](bool calm) {
        Start f(tiers, {"high", 1}, budget);
        for (int i = 0; i < 400; ++i) {
            const bool early = i < 26;
            const Start::Step s = f.next(reading(static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(early ? 40'000'000 : 9'000'000)), true, true, early ? calm : true);
            if (s != Start::Step::Measure) return f.lowered();
        }
        return true;
    };
    JAGE_CHECK(!run(false) && run(true));
    // a time arrives two frames late: a frame that made something in every third leaves no calm one, so 31 decide
    Start mixed(tiers, {"high", 1}, budget);
    int waited = 0;
    while (waited < 100 && mixed.next(reading(static_cast<std::uint64_t>(waited), 40'000'000), true, true, waited % 3 != 0) == Start::Step::Measure) ++waited;
    JAGE_CHECK(waited == 12 + 30);
    Start blind(tiers, {"high", 1}, budget);
    Start::Step s = Start::Step::Measure;
    for (waited = 0; waited < 1000 && s == Start::Step::Measure; ++waited) s = blind.next(reading(static_cast<std::uint64_t>(waited), 0), true, true, true);
    JAGE_CHECK(s == Start::Step::Unknown && waited > 300 && blind.blind() && !blind.lowered() && blind.choice().tier == "high");
}

namespace {
// One start of a game on a chip whose frame takes `cost(tier, scale)` ms, with the player's own rule for a quality an earlier start chose.
struct GameStart { std::string began, tier; double began_scale = 0, scale = 0; bool lowered = false; };
template <typename Cost>
GameStart start_game(jage::renderer::QualitySettings& quality, const jage::renderer::QualityRequest& q, const std::string& path, const Cost& cost) {
    using Size = jage::renderer::QualitySettings::Advice::Size;
    constexpr std::uint64_t kPixels = 1280 * 720;
    quality.configure(q, path, "a", true);
    const jage::renderer::QualitySettings::Advice began = quality.advice();
    GameStart s;
    s.tier = s.began = quality.active().tier;
    s.scale = s.began_scale = jage::renderer::QualitySettings::picture_scale(quality.active().settings);
    std::vector<hw::FirstStart::Choice> tiers;
    for (const std::string& t : quality.tiers()) tiers.push_back(quality.tier_picture(t));
    if (!began.tier.empty() && began.lowered_ms <= 0) return s;  // the game as it is: nothing to measure
    if (began.lowered_ms > 0 && began.size != Size::Computed && cost(s.tier, s.scale) >= 0.6 * began.lowered_ms) return s;
    hw::FirstStart check(std::move(tiers), {s.tier, s.scale}, 1000.0 / 60);
    hw::FirstStart::Step step = hw::FirstStart::Step::Measure;
    for (int i = 0; i < 2000 && (step == hw::FirstStart::Step::Measure || step == hw::FirstStart::Step::Lower); ++i)
        step = check.next(reading(static_cast<std::uint64_t>(i), static_cast<std::uint64_t>(cost(check.choice().tier, check.choice().scale) * 1e6)), true, true, true);
    JAGE_CHECK(step == hw::FirstStart::Step::Done);
    quality.advise(hw::advice_after(check, began, quality.project_tier(), kPixels), check.scaled() ? check.choice().scale : 0.0);
    JAGE_CHECK(quality.save());
    s.tier = check.choice().tier;
    s.scale = check.choice().scale;
    s.lowered = check.lowered();
    return s;
}
}  // namespace

// The picture that runs keeps its size and the next start takes a larger one that fits; where that one does not hold, the size shown then is final.
JAGE_TEST(hardware_stats, a_larger_size_is_the_next_starts_and_three_starts_in_a_row_never_swing) {
    using Size = jage::renderer::QualitySettings::Advice::Size;
    jage::renderer::QualityRequest q;
    q.profile = "desktop";
    for (const bool holds : {true, false}) {
        jage::test::TempDir dir(holds ? "computed-size-holds" : "computed-size-fails");
        const auto path = dir.child("graphics.json");
        jage::renderer::QualitySettings quality;
        quality.configure(q, path, "a", true);
        const std::string own = quality.project_tier();
        // the game's own tier misses by far, every lower one is all pixels and fits at 0.6; a picture above 0.65 costs half as much again where the size fails
        const auto cost = [&](std::string_view tier, double scale) {
            return (tier == own ? 90.0 : 28.0) * scale * scale * (!holds && scale > 0.65 ? 1.5 : 1.0);
        };
        const GameStart first = start_game(quality, q, path, cost);
        std::printf("    %s: the first start ends at %s %.2f, saves %.2f\n", holds ? "holds" : "fails", first.tier.c_str(), first.scale, quality.advice().render_scale);
        JAGE_CHECK(first.lowered && first.tier != own && std::abs(first.scale - 0.6) < 1e-6);
        JAGE_CHECK(quality.advice().size == Size::Computed && quality.advice().tier == first.tier);
        const GameStart second = start_game(quality, q, path, cost);
        std::printf("    the second begins at %s %.2f and ends at %s %.2f\n", second.began.c_str(), second.began_scale, second.tier.c_str(), second.scale);
        JAGE_CHECK(second.began == first.tier && second.began_scale > first.scale + 0.01 && second.lowered == !holds);
        JAGE_CHECK(quality.advice().size == (holds ? Size::Shown : Size::Kept));
        for (int more = 0; more < 3; ++more) {
            const GameStart later = start_game(quality, q, path, cost);
            JAGE_CHECK(later.began == second.tier && std::abs(later.began_scale - second.scale) < 1e-4 && !later.lowered);
            JAGE_CHECK(later.tier == second.tier && std::abs(later.scale - second.scale) < 1e-4);
        }
    }
    // a window that grew after the picture was lowered is judged again in that run, and the larger size stays the next start's
    hw::FirstStart grown({{"low", 0.75}, {"high", 1}}, {"high", 0.6}, 1000.0 / 60);
    hw::FirstStart::Step step = hw::FirstStart::Step::Measure;
    for (int i = 0; i < 100 && step == hw::FirstStart::Step::Measure; ++i) step = grown.next(reading(static_cast<std::uint64_t>(i), 8'000'000), true, true, true);
    JAGE_CHECK(step == hw::FirstStart::Step::Done && !grown.lowered());
    const auto left = hw::advice_after(grown, {}, "high", 1920 * 1080, true), alone = hw::advice_after(grown, {}, "high", 1920 * 1080);
    JAGE_CHECK(left.size == Size::Computed && std::abs(left.render_scale - 0.8) < 1e-6 && left.lowered_ms == 8);
    JAGE_CHECK(alone.size == Size::Shown && std::abs(alone.render_scale - 0.6) < 1e-6);
}

// A quality saved by a measure that counted a frame's time twice is chosen again once; what this measure chose stays.
JAGE_TEST(hardware_stats, a_saved_choice_of_an_earlier_measure_is_measured_again) {
    jage::test::TempDir dir("earlier-measure");
    const auto path = dir.child("graphics.json");
    jage::renderer::QualityRequest q;
    q.profile = "desktop";
    jage::renderer::QualitySettings quality;
    quality.configure(q, path, "a", true);
    quality.advise({"low", 0.6, 1920 * 1080, 14});
    JAGE_CHECK(quality.set("shadows.levels", "2", jage::renderer::QualitySource::Player) && quality.save());
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "low" && quality.advice().lowered_ms == 14);
    std::string text;
    json::Value doc;
    json::ParseError error;
    JAGE_CHECK(jage::platform::read_text(path, text) && json::parse(text, doc, error));
    JAGE_CHECK(doc.find("recommended_measure") != nullptr);
    doc.set("recommended_measure", 3);
    JAGE_CHECK(jage::platform::write_text(path, json::write(doc)));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.advice().tier.empty() && quality.active().settings.shadow_levels == 2);
    json::Object earlier;
    for (const auto& [key, value] : doc.as_object()) if (key != "recommended_measure") earlier.emplace_back(key, value);
    JAGE_CHECK(jage::platform::write_text(path, json::write(json::Value(std::move(earlier)))));
    quality.configure(q, path, "a", true);
    // no advice, so the start measures from the game's own quality; the player's keys stay
    JAGE_CHECK(quality.advice().tier.empty() && quality.advice().lowered_ms == 0 && quality.active().tier == quality.project_tier() && quality.active().settings.shadow_levels == 2);
    JAGE_CHECK(quality.save_recommendation("low"));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(jage::platform::read_text(path, text) && json::parse(text, doc, error));
    doc.set("recommended_measure", 3);
    JAGE_CHECK(jage::platform::write_text(path, json::write(doc)));
    quality.configure(q, path, "a", true);
    JAGE_CHECK(quality.active().tier == "low");
}

JAGE_TEST(hardware_menu, the_start_and_share_actions_draw_text_on_the_first_frame) {
    namespace ui = jage::ui;
    hw::Menu menu;
    for (bool share : {false, true}) {
        menu.show("Hardware test", share, share ? "https://example.org/results" : "");
        const auto& list = menu.layout(800, 450);
        std::size_t text = 0;
        for (const auto& vertex : list.vertices()) {
            if (vertex.mode == static_cast<std::uint32_t>(ui::DrawMode::Text)) ++text;
        }
        JAGE_CHECK(text >= 4 * 30);
    }
}

JAGE_TEST(hardware_menu, the_menu_reuses_only_a_canvas_of_the_attachment_format) {
    namespace r = jage::rhi;
    r::DeviceDesc desc;
    desc.prefer_native = false;
    auto device = r::create_device(desc);
    hw::Menu menu;
    auto* hdr = &menu.canvas_for(*device, r::Format::RGBA16Float);
    auto* sdr = &menu.canvas_for(*device, r::Format::BGRA8Unorm);
    JAGE_CHECK(hdr != sdr);
    JAGE_CHECK(&menu.canvas_for(*device, r::Format::RGBA16Float) == hdr);
    JAGE_CHECK(&menu.canvas_for(*device, r::Format::BGRA8Unorm) == sdr);
    JAGE_CHECK(&hdr->textures() == &sdr->textures());  // one letter page for both
}
