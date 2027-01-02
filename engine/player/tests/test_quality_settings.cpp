#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../src/options.hpp"
#include "../src/display_output.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace json = jage::core::json;
namespace p = jage::platform;
namespace {
json::Value parsed(std::string_view text) {
    json::Value value;
    json::ParseError error;
    JAGE_CHECK(json::parse(text, value, error));
    return value;
}
struct GraphicsFile {
    jage::test::TempDir dir;
    std::string path;
};
GraphicsFile file_path(std::string_view name) {
    jage::test::TempDir folder(name);
    std::string file = folder.child("graphics.json");
    return {std::move(folder), std::move(file)};
}
const rn::ResolvedFeature& feature(const rn::QualityResolution& r, std::string_view name) {
    for (const auto& f : r.features) if (f.key->key == name) return f;
    JAGE_CHECK(false);
    return r.features.front();
}
struct Diagnostics {
    void* user = nullptr;
    jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&user);
    std::vector<std::string> messages;
    Diagnostics() {
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* state) {
            // the hint on a setting without its renderer feature is no message about the file
            if (d.subsystem == "quality" && d.message.find(" is on and does nothing: ") == std::string_view::npos) static_cast<Diagnostics*>(state)->messages.emplace_back(d.message);
        }, this);
    }
    ~Diagnostics() { jage::core::set_diagnostic_sink(previous, user); }
};
// What a frame draws with after a prepared change to what the settings ask for, over the running frame's.
rn::RenderSettings drawn_after(rn::QualitySettings& settings, const rn::RenderSettings& running) {
    rn::QualityChange change;
    std::vector<std::string> issues;
    const rn::QualityResolution asked = settings.requested();
    change.request(asked);
    settings.set_live_in_flight(true);
    const rn::RenderSettings drawn = change.asked_settings(running, issues);
    settings.commit_live_change(asked);
    JAGE_CHECK(issues.empty());
    return drawn;
}
bool asks_something_else(const rn::QualityResolution& a, const rn::QualityResolution& b) {
    return !(a.settings == b.settings) || json::write(a.renderer) != json::write(b.renderer);
}
// The key at a state that asks for something else than nobody's choice; false where no state does.
bool set_to_another_state(const rn::RenderFeatureKey& key, rn::QualitySettings& settings) {
    std::vector<std::string> states, ends;
    for (std::string_view rest = key.states; !rest.empty();) {
        const std::size_t bar = rest.find('|');
        const std::string_view state = rest.substr(0, bar);
        states.emplace_back(state);
        if (const std::size_t dots = state.find(".."); dots != std::string_view::npos) {
            ends.emplace_back(state.substr(0, dots));
            ends.emplace_back(state.substr(dots + 2, state.find(' ', dots) - dots - 2));
        }
        rest = bar == std::string_view::npos ? std::string_view() : rest.substr(bar + 1);
    }
    for (const char* text : {"1", "2", "8", "64", "0.5", "0", "[0.1,0.3,0.6]", R"({"metres":[8]})"}) states.emplace_back(text);
    states.insert(states.end(), ends.begin(), ends.end());
    const rn::QualityResolution before = settings.requested();
    for (const std::string& state : states) {
        json::Value value;
        std::string why;
        if (rn::quality_value(key.key, state, value, why) && settings.set(key.key, state) && asks_something_else(settings.requested(), before)) return true;
    }
    return false;
}
}

JAGE_TEST(quality_settings, a_prepared_change_brings_the_weathers_and_the_oceans_keys_and_takes_them_back) {
    rn::QualitySettings settings;
    settings.configure({}, {}, "test");
    JAGE_CHECK(settings.set("weather.clouds", "layer") && settings.set("weather.tier", "low") && settings.set("water.ocean_tier", "medium") && settings.set("aa.msaa", "1"));
    JAGE_CHECK(settings.live_change_needed());
    rn::RenderSettings drawn = drawn_after(settings, settings.active().settings);
    JAGE_CHECK(drawn.msaa == 1);
    JAGE_CHECK(drawn.quality_clouds == 1);
    JAGE_CHECK(drawn.quality_weather_tier == static_cast<std::uint8_t>(rn::WaterWeatherTier::Low));
    JAGE_CHECK(drawn.quality_ocean_tier == static_cast<std::uint8_t>(rn::WaterWeatherTier::Medium));
    JAGE_CHECK(settings.unset("weather.clouds") && settings.unset("weather.tier") && settings.unset("water.ocean_tier") && settings.set_tier("medium"));
    drawn = drawn_after(settings, drawn);
    JAGE_CHECK(settings.active().tier == "medium");
    JAGE_CHECK(drawn.quality_clouds == 255 && drawn.quality_weather_tier == 255 && drawn.quality_ocean_tier == 255);
}

JAGE_TEST(quality_settings, a_key_without_a_renderer_name_taken_back_alone_is_at_its_default_from_the_next_frame) {
    rn::QualitySettings settings;
    settings.configure({}, {}, "test");
    const rn::RenderSettings& drawn = settings.active().settings;
    JAGE_CHECK(settings.set("environment.amortised", "false") && settings.set("weather.clouds", "layer") && settings.set("weather.tier", "low") && settings.set("water.ocean_tier", "medium"));
    JAGE_CHECK(settings.frame_boundary() && !drawn.environment_amortised && drawn.quality_clouds == 1);
    for (const char* key : {"environment.amortised", "weather.clouds", "weather.tier", "water.ocean_tier"}) JAGE_CHECK(settings.unset(key));
    JAGE_CHECK(settings.frame_boundary() && drawn.environment_amortised);
    JAGE_CHECK(drawn.quality_clouds == 255 && drawn.quality_weather_tier == 255 && drawn.quality_ocean_tier == 255);
}

JAGE_TEST(quality_settings, every_key_set_beside_a_tier_change_arrives_in_what_is_drawn) {
    const Diagnostics quiet;
    std::size_t walked = 0;
    std::string lost;
    for (const rn::RenderFeatureKey& key : rn::render_feature_keys()) {
        if (key.sw == rn::SwitchKind::None) continue;
        rn::QualitySettings settings;
        settings.configure({}, {}, "test");
        const bool another = set_to_another_state(key, settings);
        if (!another) std::printf("    %s: no other state\n", std::string(key.key).c_str());
        JAGE_CHECK(another || key.sw == rn::SwitchKind::Budget);  // the particle budget lives outside the renderer's settings
        JAGE_CHECK(settings.set_tier("medium"));
        const rn::RenderSettings asked = settings.requested().settings;
        if (!(drawn_after(settings, settings.active().settings) == asked)) lost += " " + std::string(key.key);
        ++walked;
    }
    std::printf("    %zu keys, lost in the change:%s\n", walked, lost.empty() ? " none" : lost.c_str());
    for (const char* name : {"weather.clouds", "weather.tier", "water.ocean_tier"}) JAGE_CHECK(rn::find_render_feature_key(name) != nullptr);
    JAGE_CHECK(lost.empty());
}

JAGE_TEST(quality_settings, what_a_change_reports_after_its_commit_is_what_it_draws) {
    rn::QualitySettings settings;
    settings.configure({}, {}, "test");
    rn::RenderSettings running = settings.active().settings;
    const auto agrees = [&] {
        running = drawn_after(settings, running);
        for (const rn::ResolvedFeature& f : settings.active().features) JAGE_CHECK(f.active_state == feature(settings.requested(), f.key->key).state.state);
        return running == settings.active().settings;
    };
    JAGE_CHECK(settings.set("weather.clouds", "layer") && settings.set_tier("medium") && agrees());
    JAGE_CHECK(settings.set("weather.clouds", "volumetric") && settings.set("water.ocean_tier", "low") && settings.set_tier("low") && agrees());
    JAGE_CHECK(settings.unset("weather.clouds") && settings.set_tier("high") && agrees());
}

JAGE_TEST(quality_settings, display_switch_during_acquire_survives_until_the_next_frame) {
    namespace r = jage::rhi;
    struct Scripted : r::testing::ForwardingDevice {
        using ForwardingDevice::ForwardingDevice;
        r::SwapchainOutput answer{};
        r::SwapchainOutput swapchain_output(r::SwapchainHandle) const override { return answer; }
        r::TextureHandle acquire_image(r::SwapchainHandle) override {
            answer.display.hdr10 = !answer.display.hdr10;
            return {};
        }
    };
    r::DeviceDesc desc;
    desc.prefer_native = false;
    Scripted device(r::create_device(desc), "display");
    jage::player::detail::DisplayOutput display;
    const r::SwapchainHandle chain{1};
    constexpr auto mode = r::OutputMode::HDR10;
    for (bool supported : {false, true, false}) {
        device.answer.active = supported ? mode : r::OutputMode::SDR;
        display.opened(device, chain, mode);
        JAGE_CHECK(!display.needs_reopen(device, chain, mode));
        (void)device.acquire_image(chain);
        display.acquired(device, chain);
        JAGE_CHECK(display.needs_reopen(device, chain, mode));
    }
}

JAGE_TEST(quality_settings, display_transform_stays_constant_between_recorded_frames) {
    using Output = jage::player::detail::DisplayOutput;
    jage::player::detail::PictureAsk ask;
    JAGE_CHECK(!Output::use_sdr(ask, false));
    for (unsigned frame = 0; frame < 6; ++frame) {
        ask.record_due = frame % 2 == 0;
        JAGE_CHECK(Output::use_sdr(ask, true));
        JAGE_CHECK(Output::use_sdr(ask, false) == ask.record_due);
    }
}

JAGE_TEST(quality_settings, clip_recording_stays_in_sdr_between_samples_without_asking_for_a_picture) {
    using namespace jage::player::detail;
    const auto recording = [](auto& request) {
        if constexpr (requires { request.clip_active; }) request.clip_active = true;
    };
    PictureAsk ask;
    recording(ask);
    for (bool due : {false, true, false}) {
        ask.photo = due;
        JAGE_CHECK(DisplayOutput::use_sdr(ask, false) && needs_picture(ask) == due);
    }
}

JAGE_TEST(quality_settings, fixed_clock_capture_reads_sdr_without_a_wall_clock_picture) {
    using namespace jage::player::detail;
    for (auto member : {&PictureAsk::script_capture, &PictureAsk::capture, &PictureAsk::photo, &PictureAsk::screenshot_frame}) {
        PictureAsk ask;
        ask.*member = true;
        JAGE_CHECK(!picture_frame(ask));
        JAGE_CHECK(DisplayOutput::use_sdr(ask, false));
    }
}

JAGE_TEST(quality_settings, a_picture_taken_before_its_shaders_are_made_says_what_it_lacks) {
    using jage::player::detail::unfinished_picture;
    JAGE_CHECK(unfinished_picture("shot.png", 90, 0).empty());
    const std::string text = unfinished_picture("shot.png", 90, 12);
    JAGE_CHECK(text.starts_with("shot.png shows frame 90") && text.find("12 shaders and pipelines") != std::string::npos);
}

JAGE_TEST(quality_settings, a_recording_slot_needs_no_readback_and_a_failed_target_reports_once_until_recovery) {
    using namespace jage::player::detail;
    PictureAsk ask;
    ask.record_due = true;
    JAGE_CHECK(DisplayOutput::use_sdr(ask, true) && !CaptureTarget::needed(ask));
    ask.script_capture = true;
    JAGE_CHECK(CaptureTarget::needed(ask));
    CaptureTarget target;
    JAGE_CHECK(target.report_failure(false));
    JAGE_CHECK(!target.report_failure(false));
    JAGE_CHECK(!target.report_failure(true));
    JAGE_CHECK(target.report_failure(false));
}

JAGE_TEST(quality_settings, annotation_uses_four_byte_sdr_and_restores_the_hdr_frame) {
    using Format = jage::rhi::Format;
    Format target = Format::RGBA16Float;
    float headroom = 5.0f;
    {
        jage::player::detail::AnnotationOutput capture(target, headroom);
        JAGE_CHECK(target == Format::BGRA8Unorm);
        JAGE_CHECK(headroom == 1.0f);
    }
    JAGE_CHECK(target == Format::RGBA16Float && headroom == 5.0f);
}

JAGE_TEST(quality_settings, graphics_file_round_trip_and_restart_state) {
    const auto file = file_path("quality-round-trip");
    const std::string& path = file.path;
    rn::QualityRequest q;
    q.profile = "desktop";
    rn::QualitySettings settings;
    settings.configure(q, path, "test-adapter");
    const auto generation = settings.generation();
    JAGE_CHECK(settings.set("shadows.levels", "2", rn::QualitySource::Player));
    JAGE_CHECK(settings.set("aa.msaa", "1", rn::QualitySource::Player));
    JAGE_CHECK(settings.set("shadows.filter", "1"));
    JAGE_CHECK(settings.set("impostors.frames", "6"));
    JAGE_CHECK(settings.get("shadows.levels")->state.state == "2");
    JAGE_CHECK(settings.active().settings.shadow_levels == 4 && settings.active().settings.msaa == 4);
    JAGE_CHECK(!settings.get("aa.msaa")->restart_required && settings.live_change_pending() && settings.get("aa.msaa")->active_state == "4");
    JAGE_CHECK(settings.get("impostors.frames")->restart_required && settings.get("impostors.frames")->active_state == "12");
    JAGE_CHECK(settings.generation() == generation);
    JAGE_CHECK(settings.frame_boundary());
    JAGE_CHECK(settings.active().settings.shadow_levels == 2 && settings.active().settings.msaa == 4);
    JAGE_CHECK(settings.generation() == generation + 1 && !settings.frame_boundary());
    std::string first, second;
    JAGE_CHECK(p::read_text(path, first));
    const auto doc = parsed(first);
    JAGE_CHECK(doc.find("format")->as_string() == "jage-graphics" && doc.find("version")->as_int() == 1);
    JAGE_CHECK(doc.find("profile")->as_string() == "desktop" && doc.find("adapter")->as_string() == "test-adapter");
    JAGE_CHECK(settings.save() && p::read_text(path, second) && first == second);
    rn::QualitySettings restarted;
    restarted.configure(q, path, "test-adapter");
    JAGE_CHECK(restarted.active().settings.shadow_levels == 2 && restarted.active().settings.msaa == 1);
    JAGE_CHECK(restarted.get("aa.msaa")->state.source == rn::QualitySource::Player && !restarted.get("aa.msaa")->restart_required);
    JAGE_CHECK(restarted.get("shadows.filter")->state.source == rn::QualitySource::Default && doc.find("keys")->find("shadows.filter") == nullptr);
    JAGE_CHECK(!restarted.adapter_changed());
    JAGE_CHECK(p::remove_directory(p::parent_path(path)));
}

// manual 15 "Resolution order": the family and the profile name pick the tier, whose preset lies under the project
JAGE_TEST(quality_settings, every_layer_and_lock_follow_the_one_resolution_order) {
    rn::QualityRequest q;
    const auto check = [&](std::string_view state, rn::QualitySource source) {
        const auto resolved = rn::resolve_quality(q);
        const auto& f = feature(resolved, "shadows.filter");
        JAGE_CHECK(f.state.state == state && f.state.source == source);
        const auto report = rn::quality_report_json(resolved, q);
        bool found = false;
        for (const auto& item : report.find("keys")->as_array()) if (item.find("key")->as_string() == "shadows.filter") {
            found = true;
            JAGE_CHECK(item.find("source")->as_string() == rn::quality_source_name(source));
        }
        JAGE_CHECK(found);
    };
    check("3", rn::QualitySource::Default);
    q.family = "mobile"; check("1", rn::QualitySource::Tier);
    const auto project = parsed(R"({"renderer":{"shadow_filter":2}})");
    q.project_settings = &project; check("2", rn::QualitySource::Project);
    q.family = {}; q.profile = "low"; check("2", rn::QualitySource::Project);
    const auto profile = parsed(R"({"renderer":{"shadow_filter":3}})");
    q.profile_settings = &profile; check("3", rn::QualitySource::Profile);
    const auto game = parsed(R"({"shadows.filter":0})"), player = parsed(R"({"shadows.filter":2})"), command = parsed(R"({"shadows.filter":1})");
    q.game_keys = &game; check("0", rn::QualitySource::Game);
    q.player_keys = &player; check("2", rn::QualitySource::Player);
    const std::vector<std::string> locks{"shadows.filter"};
    q.locked_keys = locks; check("0", rn::QualitySource::Game);
    q.command_keys = &command; check("1", rn::QualitySource::CommandLine);
}

JAGE_TEST(quality_settings, file_validation_is_once_and_adapter_changes_keep_valid_keys) {
    const auto file = file_path("quality-invalid");
    const std::string& path = file.path;
    JAGE_CHECK(p::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"old","keys":{"unknown.key":true,"aa.msaa":3,"post.enabled":false}})"));
    Diagnostics diagnostics;
    rn::QualitySettings settings;
    settings.configure({}, path, "new");
    JAGE_CHECK(settings.adapter_changed() && diagnostics.messages.size() == 2);
    JAGE_CHECK(diagnostics.messages[1] == "graphics.json: ignored 2 keys, the first: quality: unknown key unknown.key");
    JAGE_CHECK(settings.get("unknown.key") == nullptr && settings.active().settings.msaa == 4 && !settings.active().settings.post);
    JAGE_CHECK(settings.set("shadows.levels", "2") && settings.frame_boundary());
    JAGE_CHECK(diagnostics.messages.size() == 2);
    JAGE_CHECK(!settings.set("aa.msaa", "3") && !settings.set("aa.msaa", "3"));
    JAGE_CHECK(diagnostics.messages.size() == 3);
    JAGE_CHECK(p::remove_directory(p::parent_path(path)));
}

JAGE_TEST(quality_settings, command_line_wins_over_file_and_locks_but_not_capabilities) {
    const auto file = file_path("quality-command-line");
    const std::string& path = file.path;
    JAGE_CHECK(p::write_text(path, R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"aa.msaa":2,"shadows.levels":2}})"));
    jage::player::Options options;
    const std::string_view args[] = {"--set", "aa.msaa=8", "--set", "shadows.levels=3", "--set", "shadows.levels=1"};
    std::string error;
    for (std::size_t i = 0; i < std::size(args); ++i) {
        bool consumed = false;
        JAGE_CHECK(jage::player::detail::parse_option(args, i, options, consumed, error) && consumed);
    }
    rn::QualityRequest q;
    q.command_keys = &options.quality_keys;
    jage::rhi::Capabilities caps;
    caps.sample_counts = 1;
    q.capabilities = &caps;
    rn::QualitySettings settings;
    settings.configure(q, path, "test");
    JAGE_CHECK(settings.lock("shadows.levels") && settings.set("shadows.levels", "4"));
    JAGE_CHECK(settings.get("shadows.levels")->state.state == "1" && settings.get("shadows.levels")->state.source == rn::QualitySource::CommandLine);
    JAGE_CHECK(settings.get("aa.msaa")->state.state == "1" && settings.get("aa.msaa")->state.source == rn::QualitySource::Capability);
    JAGE_CHECK(settings.get("aa.msaa")->state.reason.find("device limits") != std::string::npos);
    JAGE_CHECK(settings.save());
    std::string text;
    JAGE_CHECK(p::read_text(path, text));
    const auto saved = parsed(text);
    JAGE_CHECK(saved.find("keys")->find("aa.msaa")->as_int() == 2 && saved.find("keys")->find("shadows.levels")->as_int() == 2);
    JAGE_CHECK(p::remove_directory(p::parent_path(path)));
}

JAGE_TEST(quality_settings, invalid_command_line_values_are_usage_errors) {
    for (const auto assignment : {"unknown.key=1", "aa.msaa=3", "post.enabled=2", "shadows.levels=", "=1", "aa.msaa", "hlod.triangle_budget=12.5"}) {
        const std::string_view args[] = {"--set", assignment};
        std::size_t i = 0;
        bool consumed = false;
        std::string error;
        jage::player::Options options;
        JAGE_CHECK(!jage::player::detail::parse_option(args, i, options, consumed, error) && !error.empty());
        JAGE_CHECK(options.quality_keys.as_object().empty());
    }
    const std::string_view missing[] = {"--set"};
    std::size_t i = 0;
    bool consumed = false;
    std::string error;
    jage::player::Options options;
    JAGE_CHECK(!jage::player::detail::parse_option(missing, i, options, consumed, error) && error == "--set requires key=value");
}

JAGE_TEST(quality_settings, a_player_choice_changes_a_saved_key_and_respects_the_game_lock) {
    const auto file = file_path("quality-player-choice");
    const std::string& path = file.path;
    rn::QualitySettings settings;
    settings.configure({}, path, "test");
    JAGE_CHECK(settings.set("shadows.levels", "2", rn::QualitySource::Player));
    rn::QualitySettings restarted;
    restarted.configure({}, path, "test");
    JAGE_CHECK(restarted.set("shadows.levels", "3", rn::QualitySource::Player));
    JAGE_CHECK(restarted.set("shadows.levels", "4") && restarted.lock("shadows.levels"));
    JAGE_CHECK(restarted.get("shadows.levels")->state.state == "4");
    JAGE_CHECK(restarted.set("shadows.levels", "1", rn::QualitySource::Player));
    JAGE_CHECK(restarted.get("shadows.levels")->state.state == "4");
    JAGE_CHECK(restarted.lock("shadows.levels", false));
    JAGE_CHECK(restarted.get("shadows.levels")->state.state == "1" && restarted.get("shadows.levels")->state.source == rn::QualitySource::Player);
    rn::QualitySettings again;
    again.configure({}, path, "test");
    JAGE_CHECK(again.active().settings.shadow_levels == 1);
    JAGE_CHECK(p::remove_directory(p::parent_path(path)));
}

// Bug: a setting saved while a check still measured put the choice so far into the file as if the check had ended.
JAGE_TEST(quality_settings, a_choice_of_a_check_under_way_is_drawn_and_the_file_keeps_the_last_ended_one) {
    const auto file = file_path("quality-check-under-way");
    constexpr std::uint64_t kPixels = 1920 * 1080;
    rn::QualityRequest q;
    q.profile = "desktop";
    const auto later = [&] {
        rn::QualitySettings start;
        start.configure(q, file.path, "test", true);
        return start;
    };
    rn::QualitySettings settings = later();
    const auto draws = [&](std::string_view tier, float scale) { return std::abs(settings.resolve_change(tier, json::Value(json::Object{})).settings.render_scale - scale) < 1e-4f; };
    settings.advise_meanwhile({"medium", 0.7, kPixels});
    JAGE_CHECK(draws("medium", 0.7f) && settings.set("shadows.levels", "2", rn::QualitySource::Player));
    JAGE_CHECK(later().advice().tier.empty() && later().active().tier == settings.project_tier() && later().active().settings.shadow_levels == 2);
    settings.advise({"medium", 0.65, kPixels, 15});
    JAGE_CHECK(settings.save() && later().advice().lowered_ms == 15);
    // a later check began: neither the player's next setting nor the game's own save touches the ended choice
    settings.advise_meanwhile({"low", 0.6, kPixels, 30, rn::QualitySettings::Advice::Size::Computed});
    JAGE_CHECK(draws("low", 0.6f) && settings.set("aa.msaa", "1", rn::QualitySource::Player) && settings.save());
    const rn::QualitySettings next = later();
    JAGE_CHECK(next.active().tier == "medium" && std::abs(next.active().settings.render_scale - 0.65f) < 1e-4f && next.advice().lowered_ms == 15 && next.advice().pixels == kPixels);
    JAGE_CHECK(next.active().settings.shadow_levels == 2 && next.active().settings.msaa == 1);
    // the player picks the tier that check had reached: the next start draws the size this run shows; a pick taken back leaves the ended choice
    JAGE_CHECK(settings.set_player_tier("low") && draws("low", 0.6f));
    JAGE_CHECK(later().active().tier == "low" && std::abs(later().active().settings.render_scale - 0.6f) < 1e-4f);
    JAGE_CHECK(settings.clear_player_tier() && later().tier_is_default() && later().advice().tier == "medium" && later().advice().lowered_ms == 15);
    JAGE_CHECK(settings.save_recommendation("high") && later().active().tier == "high");
}

// A player on a device that draws in software (manual 26): low where nobody names a tier, a named tier as it is, and the clouds' layer at every one of them.
JAGE_TEST(quality_settings, a_software_device_begins_at_low_unless_a_tier_is_named_and_marches_clouds_only_for_the_command_line) {
    const auto file = file_path("quality-software-device");
    json::Value project(json::Object{});
    rn::QualityRequest q;
    q.project_settings = &project;
    const auto start = [&](std::string_view tier = {}, const json::Value* command = nullptr) {
        q.tier = tier;
        q.command_keys = command;
        rn::QualitySettings s;
        s.configure(q, file.path, "test", tier.empty());
        return s;
    };
    const json::Value none(json::Object{}), marched = parsed(R"({"weather.clouds": "volumetric"})"), as_the_tier = parsed(R"({"weather.clouds": "auto"})");
    JAGE_CHECK(start().active().tier == "high" && !start().active().settings.clouds_as_layer);
    JAGE_CHECK(start({}, &marched).active().settings.quality_clouds == 2);

    q.software_tier = q.software_clouds = true;
    for (const std::string_view profile : {"desktop", "deck", "low"}) {
        q.profile = profile;
        const rn::QualitySettings s = start();
        JAGE_CHECK(s.active().tier == "low" && s.default_tier() == "low" && s.project_tier() == "low" && s.tier_is_default() && s.tier_is_free() && s.active().settings.clouds_as_layer);
        JAGE_CHECK(start("auto").active().tier == "low");
    }
    q.profile = "desktop";
    JAGE_CHECK(start().active().tier_source == rn::QualitySource::Capability);
    const std::vector<std::string> offered = start().tiers();
    for (const std::string& tier : offered) {
        const rn::QualitySettings named = start(tier);
        JAGE_CHECK(named.active().tier == tier && named.active().settings.clouds_as_layer && start().resolve_change(tier, none).settings.clouds_as_layer);
    }
    // a run nobody watches keeps the project's tier, with the layer
    q.software_tier = false;
    JAGE_CHECK(start().active().tier == "high" && start().active().settings.clouds_as_layer);
    q.software_tier = true;
    project = parsed(R"({"quality": {"default": "medium"}})");
    JAGE_CHECK(start().active().tier == "medium" && start().default_tier() == "medium" && !start().tier_is_free() && start().active().settings.clouds_as_layer);
    project = none;
    const json::Value names_medium = parsed(R"({"quality": {"default": "medium"}})"), offers_high = parsed(R"({"quality": {"tiers": ["high"]}})");
    q.profile_settings = &names_medium;
    JAGE_CHECK(start().active().tier == "medium" && start().active().settings.clouds_as_layer);
    q.profile_settings = &offers_high;  // the nearest tier on offer
    JAGE_CHECK(start().active().tier == "high" && start().active().settings.clouds_as_layer);
    q.profile_settings = nullptr;

    // no choice in a menu or of the game marches them, and the state says so
    for (const rn::QualitySource by : {rn::QualitySource::Game, rn::QualitySource::Player}) {
        rn::QualitySettings s = start("high");
        JAGE_CHECK(s.set("weather.clouds", "volumetric", by) && s.requested().settings.clouds_as_layer && s.requested().settings.quality_clouds == 1);
        const rn::ResolvedFeature& clouds = feature(s.requested(), "weather.clouds");
        JAGE_CHECK(clouds.state.state == "layer" && clouds.state.source == rn::QualitySource::Capability);
        JAGE_CHECK(s.set("weather.clouds", "off", by) && s.requested().settings.quality_clouds == 3 && s.unset("weather.clouds", by));
    }
    JAGE_CHECK(!start("high", &marched).active().settings.clouds_as_layer && start("high", &marched).active().settings.quality_clouds == 2);
    JAGE_CHECK(start("high", &as_the_tier).active().settings.clouds_as_layer);

    // the player's pick is the tier in force and stays in the file; taken back, low is the default again
    rn::QualitySettings menu = start();
    JAGE_CHECK(menu.set_player_tier("high"));
    std::string before, after;
    JAGE_CHECK(p::read_text(file.path, before));
    rn::QualitySettings picked = start();
    JAGE_CHECK(picked.active().tier == "high" && picked.requested().tier == "high" && !picked.tier_is_default() && picked.active().settings.clouds_as_layer);
    JAGE_CHECK(p::read_text(file.path, after) && before == after && before.find("\"tier\": \"high\"") != std::string::npos);
    JAGE_CHECK(picked.default_tier() == "low" && picked.clear_player_tier() && picked.requested().tier == "low" && start().active().tier == "low");
    // what was measured on this machine goes before the rule
    JAGE_CHECK(picked.save_recommendation("medium") && start().active().tier == "medium" && start().active().settings.clouds_as_layer);
}

JAGE_TEST(quality_settings, a_hostile_graphics_file_is_reported_once_and_ignored) {
    const auto file = file_path("quality-hostile");
    const std::string& path = file.path;
    std::string many = R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{)";
    for (int i = 0; i < 2000; ++i) many += "\"unknown." + std::to_string(i) + "\":" + std::to_string(i) + ",";
    many += R"("aa.msaa":"4","shadows.distance":1e300,"lights.cluster_cap":100000,"shadows.cascade_split":[0.5,0.2,0.9],"post.lut_size":-1,"shadows.levels":2}})";
    const std::string files[] = {
        std::string(4 * 1024 * 1024, ' ') + R"({"format":"jage-graphics","version":1,"profile":"desktop","adapter":"test","keys":{"shadows.levels":2}})",
        "[1,2,3]",
        "{\"format\":7,\"version\":\"1\",\"profile\":[],\"adapter\":{},\"keys\":[]}",
        R"({"format":"jage-graphics","version":2,"profile":"desktop","adapter":"test","keys":{"shadows.levels":2}})",
        "{\"format\":\"jage-graphics\",\"keys\":{",
        many,
    };
    for (const std::string& text : files) {
        JAGE_CHECK(!p::exists(path) || p::remove_file(path));  // the file of a newer engine is not written over
        JAGE_CHECK(p::write_text(path, text));
        Diagnostics diagnostics;
        rn::QualitySettings settings;
        settings.configure({}, path, "test");
        JAGE_CHECK(diagnostics.messages.size() == 1);
        if (&text == &files[0]) JAGE_CHECK(!diagnostics.messages.empty() && diagnostics.messages[0] == "graphics.json: ignored, larger than 65536 bytes");
        const bool valid_key_kept = &text == &files[5];
        JAGE_CHECK(settings.active().settings.shadow_levels == (valid_key_kept ? 2u : 4u) && settings.active().settings.msaa == 4);
        JAGE_CHECK(settings.active().settings.shadow_distance < 1.0e6f && settings.active().settings.max_lights_per_cluster <= 64 && settings.active().settings.lut_size == 32);
        for (const auto& f : settings.active().features)
            if (f.key->key != "shadows.levels") JAGE_CHECK(f.state.source != rn::QualitySource::Player);
    }
    JAGE_CHECK(p::remove_directory(p::parent_path(path)));
}

JAGE_TEST(quality_settings, a_run_keeps_what_it_asked_over_its_hosts_and_the_next_one_starts_without_it) {
    rn::QualitySettings settings;
    settings.configure({}, {}, {});  // before a device is there
    const std::string own_tier = settings.active().tier;
    settings.begin_run();
    JAGE_CHECK(settings.set("shadows.levels", "2") && settings.set("shadows.levels", "3"));
    JAGE_CHECK(settings.set_tier("low") && settings.set("shadows.filter", "1", rn::QualitySource::Player) && settings.lock("shadows.filter"));
    settings.run_opened();
    JAGE_CHECK(settings.requested().settings.shadow_levels == 3 && settings.live_change_pending());
    // the host it gets starts on all of it: nothing is left to change
    settings.configure_host({}, {}, "device");
    JAGE_CHECK(settings.active().tier == "low" && settings.active().settings.shadow_levels == 3 && !settings.live_change_pending() && !settings.frame_boundary());
    const rn::ResolvedFeature* filter = settings.get("shadows.filter");
    JAGE_CHECK(filter != nullptr && filter->state.source != rn::QualitySource::Player && settings.lock("shadows.filter", false) && settings.get("shadows.filter")->state.source == rn::QualitySource::Player);
    // the next run asks the same: until its code has asked, nothing changes, and then nothing is left to change
    (void)settings.frame_boundary();
    settings.begin_run();
    JAGE_CHECK(settings.requested().tier == own_tier && settings.requested().settings.shadow_levels != 3 && !settings.live_change_needed() && !settings.frame_boundary());
    JAGE_CHECK(settings.set_tier("low") && settings.set("shadows.levels", "3"));
    settings.run_opened();
    JAGE_CHECK(!settings.live_change_needed() && settings.active().settings.shadow_levels == 3);
    // a run that asks nothing goes back to the project's values, live
    const std::uint64_t before = settings.live_request_version();
    settings.begin_run();
    settings.run_opened();
    JAGE_CHECK(settings.live_change_needed() && settings.live_request_version() != before && settings.requested().tier == own_tier);
}

// Bug: a player's choice made in a run without a file went on into the next one with the same settings object, and not with a new one.
JAGE_TEST(quality_settings, a_players_choice_without_a_file_ends_with_its_run_and_with_one_it_stays) {
    using enum rn::QualitySource;
    const auto file = file_path("quality-run");
    for (const std::string& path : {std::string(), file.path}) {
        const bool keeps = !path.empty();
        rn::QualitySettings settings;
        settings.configure({}, path, "device");
        const std::string own_tier = settings.active().tier;
        JAGE_CHECK(own_tier != "low" && settings.active().settings.shadow_levels != 2 && settings.asked().empty());
        settings.begin_run();
        settings.run_opened();
        JAGE_CHECK(settings.set("shadows.levels", "2", Player) && settings.set("aa.msaa", "8") && settings.set_player_tier("low"));
        JAGE_CHECK(settings.asked() == "aa.msaa, shadows.levels, tier low");
        // the next host of the same run keeps the player's tier with the keys
        settings.configure_host({}, path, "device");
        JAGE_CHECK(settings.active().tier == "low" && settings.active().tier_source == Player && settings.active().settings.shadow_levels == 2 && !settings.live_change_pending());
        settings.begin_run();
        settings.run_opened();
        JAGE_CHECK(settings.requested().tier == (keeps ? std::string("low") : own_tier) && (settings.requested().settings.shadow_levels == 2) == keeps && settings.requested().settings.msaa != 8);
        JAGE_CHECK(settings.live_change_needed() && settings.asked() == (keeps ? "shadows.levels, tier low" : ""));
    }
    JAGE_CHECK(p::remove_directory(p::parent_path(file.path)));
}

JAGE_TEST(quality_settings, runs_that_write_or_compare_images_take_no_player_file) {
    jage::player::Options o;
    JAGE_CHECK(jage::player::detail::graphics_file(o) == p::join(p::persistent_data_path(), "graphics.json"));
    const auto none = [](void (*set)(jage::player::Options&)) {
        jage::player::Options run;
        set(run);
        return jage::player::detail::graphics_file(run).empty();
    };
    JAGE_CHECK(none([](jage::player::Options& run) { run.screenshot = "frame.png"; }));
    JAGE_CHECK(none([](jage::player::Options& run) { run.test_scene_image = "frame.rgba"; }));
    JAGE_CHECK(none([](jage::player::Options& run) { run.record = "run.mp4"; }));
    JAGE_CHECK(none([](jage::player::Options& run) { run.shader_census = true; }));
    JAGE_CHECK(none([](jage::player::Options& run) { run.bench_record = "r.json"; }));
    JAGE_CHECK(jage::player::detail::graphics_file(o, true).empty());
}

// A shader's uniformity check follows its use where somebody plays, and comes first in the build's census, a measurement and a scripted run.
JAGE_TEST(quality_settings, a_census_and_a_measured_run_finish_what_they_make_before_they_go_on) {
    const auto exact = [](void (*set)(jage::player::Options&)) {
        jage::player::Options run;
        set(run);
        return jage::player::detail::exact_run(run);
    };
    JAGE_CHECK(!exact([](jage::player::Options&) {}));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.shader_census = true; }));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.fixed_hz = 60; }));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.input = "play.json"; }));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.headless = true; }));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.bench_record = "r.json"; }));
    JAGE_CHECK(exact([](jage::player::Options& run) { run.frame_times = "t.csv"; }));
}
