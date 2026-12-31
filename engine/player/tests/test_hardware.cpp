#include "../src/hardware_menu.hpp"
#include "../src/hardware_test.hpp"

#include <array>
#include <cmath>
#include <cstdio>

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
    JAGE_CHECK(flight.next(now, 0, 0, 2, true, true, error));
    for (std::uint64_t frame = 1; frame <= 5 && !flight.complete(); ++frame) {
        flight.submitted(now, frame == 3 ? 5'000'000 : 9'000'000);
        now += frame == 3 ? 60'000'000 : 20'000'000;
        JAGE_CHECK(flight.next(now, frame, frame == 5 ? 23'000'000 : 1'000'000, 2, true, frame != 1, error));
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
        return flight.next(now, ++frame, 0, 2, active, false, error);
    };
    JAGE_CHECK(pause(false));
    JAGE_CHECK(flight.next(now, frame, 0, 2, true, true, error));
    JAGE_CHECK(pause(true));
    const auto second = [&] {
        flight.submitted(now, 1'000'000);
        now += 1'000'000'000;
        return flight.next(now, ++frame, 1'000'000, 2, true, false, error, made);
    };
    bool waits = true;
    for (int s = 0; s < 400 && waits; ++s) { made += s % 100 == 0 ? 1 : 0; waits = second(); }
    JAGE_CHECK(waits && error.empty());
    int left = 0;
    while (left < 400 && second()) ++left;
    std::printf("    given up %d s after the last step\n", left);
    JAGE_CHECK(left < 125 && error.find("timed out") != std::string::npos);
}

// the first start draws fewer pixels, then takes the next lower tier, until the loaded frames fit; it never goes below half the size of the lowest tier
JAGE_TEST(hardware_stats, the_first_start_lowers_the_scale_then_the_tier_until_the_loaded_frames_fit) {
    using Start = hw::FirstStart;
    using Step = Start::Step;
    const double budget = hw::budget_ms(json::Value(json::Object{}));
    JAGE_CHECK(budget == 1000.0 / 60);
    JAGE_CHECK(hw::budget_ms(json::Value(json::Object{{"player", json::Value(json::Object{{"hardware_test_target_fps", json::Value(30)}})}})) == 1000.0 / 30);
    const std::vector<Start::Choice> tiers{{"low", 0.75}, {"medium", 1}, {"high", 1}};
    // the GPU's answer with the current choice; a run ends at the first answer that is not Measure
    const auto until = [](Start& f, double ms, bool loaded = true) {
        Step s = Step::Measure;
        for (int i = 0; i < 100 && s == Step::Measure; ++i) s = f.next(static_cast<std::uint64_t>(ms * 1e6), 2, true, loaded);
        return s;
    };
    const auto draws = [](const Start& f, std::string_view tier, double scale) { return f.choice().tier == tier && std::abs(f.choice().scale - scale) < 1e-6; };
    Start laptop(tiers, {"high", 1}, budget);  // the measured frames of a built-in graphics chip at 1920x1080
    JAGE_CHECK(laptop.possible() && until(laptop, 80, false) == Step::Measure);  // nothing counts while the scene loads
    JAGE_CHECK(until(laptop, 29) == Step::Lower && draws(laptop, "high", 0.7) && laptop.scaled());
    JAGE_CHECK(laptop.next(29'000'000, 2, false, true) == Step::Measure);  // the change is under way
    JAGE_CHECK(until(laptop, 17) == Step::Lower && draws(laptop, "high", 0.65));
    JAGE_CHECK(until(laptop, 15) == Step::Done && draws(laptop, "high", 0.65) && laptop.first_ms() == 29 && laptop.last_ms() == 15);
    Start slow(tiers, {"high", 1}, budget);
    JAGE_CHECK(until(slow, 90) == Step::Lower && draws(slow, "medium", 1) && !slow.scaled());
    JAGE_CHECK(until(slow, 80) == Step::Lower && draws(slow, "low", 0.75) && !slow.scaled());
    JAGE_CHECK(until(slow, 40) == Step::Lower && draws(slow, "low", 0.5));
    JAGE_CHECK(until(slow, 20) == Step::Done && draws(slow, "low", 0.5));
    Start fixed({{"low", 0.75}, {"medium", 0.9, true}, {"high", 1, true}}, {"high", 1}, budget);  // the game, the player or the project set the scale
    JAGE_CHECK(until(fixed, 20) == Step::Lower && draws(fixed, "medium", 0.9));
    JAGE_CHECK(until(fixed, 20) == Step::Lower && draws(fixed, "low", 0.75) && until(fixed, 20) == Step::Lower && draws(fixed, "low", 0.65));
    JAGE_CHECK(!Start({{"high", 0.9, true}}, {"high", 0.9}, budget).possible());  // the project set both
    Start fast(tiers, {"high", 1}, budget);
    JAGE_CHECK(until(fast, 9) == Step::Done && draws(fast, "high", 1));
    Start blind(tiers, {"high", 1}, budget);
    Step s = Step::Measure;
    for (int i = 0; i < 4000 && s == Step::Measure; ++i) s = blind.next(0, 2, true, true);
    JAGE_CHECK(s == Step::Unknown && blind.blind() && draws(blind, "high", 1));
    Start loading(tiers, {"high", 1}, budget);  // a first start that derives for minutes is measured once its scene stands
    for (int i = 0; i < 20000; ++i) JAGE_CHECK(loading.next(90'000'000, 2, true, false) == Step::Measure);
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
struct Started { hw::FirstStart::Choice choice; double ms = 0; int lowered = 0; };
Started first_start_on(double fixed, double pixels, double early, double budget) {
    hw::FirstStart f({{"low", 0.75}, {"medium", 1}, {"high", 1}}, {"high", 1}, budget);
    BusyChip chip;
    Started s;
    const auto cost = [&] { return fixed + pixels * f.choice().scale * f.choice().scale; };
    for (int i = 0; i < 1000; ++i) {
        const auto step = f.next(chip.frame(cost(), early), 2, true, true);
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
    json::Object earlier;
    for (const auto& [key, value] : doc.as_object()) if (key != "recommended_measure") earlier.emplace_back(key, value);
    JAGE_CHECK(jage::platform::write_text(path, json::write(json::Value(std::move(earlier)))));
    quality.configure(q, path, "a", true);
    // no advice, so the start measures from the game's own quality; the player's keys stay
    JAGE_CHECK(quality.advice().tier.empty() && quality.advice().lowered_ms == 0 && quality.active().tier == quality.project_tier() && quality.active().settings.shadow_levels == 2);
    JAGE_CHECK(quality.save_recommendation("low"));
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
}
