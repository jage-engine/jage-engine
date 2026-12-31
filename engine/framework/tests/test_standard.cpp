#include "jage/framework/standard_settings.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/voice.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/test/test.hpp"
#include "jage/text/localization.hpp"

#include <cmath>
#include <cstdio>

namespace {
using namespace jage;
using namespace jage::framework;

struct Profile {
    test::TempDir temp{"standard"};
    std::string name = platform::application_name();
    int rate = platform::target_frame_rate(), sync = platform::vsync_count();
    Profile() {
        platform::set_application_name(platform::file_name(temp.path()));
        platform::delete_preference("");
    }
    ~Profile() {
        platform::set_target_frame_rate(rate);
        platform::set_vsync_count(sync);
        platform::delete_preference("");
        const auto dir = platform::persistent_data_path();
        (void)platform::remove_file(platform::join(dir, "preferences.json"));
        (void)platform::remove_file(platform::join(dir, "graphics.json"));
        (void)platform::remove_directory(dir);
        platform::set_application_name(name);
    }
};

JAGE_TEST(standard, one_display_request_before_the_first_frame_and_revert_without_saving) {
    Profile profile;
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;
    std::vector<DisplayChoice> calls;
    options.display = [&](DisplayChoice change) { calls.push_back(change); };
    platform::set_preference("settings/display.mode", "fullscreen");
    StandardSettings early(options);
    std::string error;
    JAGE_CHECK(early.open_window({}, error));
    JAGE_CHECK(calls.size() == 1 && calls.back().mode == platform::WindowMode::FullScreenWindow);
    options.opened = true;
    StandardSettings standard(options);
    Settings s("desktop");
    JAGE_CHECK(s.install({}, error, &standard));
    s.frame(1);
    JAGE_CHECK(calls.size() == 1 && !s.display_seconds());
    JAGE_CHECK(s.set("display.mode", "windowed", error) && s.set("display.resolution", "1600x900", error));
    JAGE_CHECK(s.pending() && calls.size() == 1 && s.apply());
    JAGE_CHECK(calls.size() == 2 && calls.back().width == 1600 && calls.back().height == 900 && s.display_seconds() == 15);
    s.frame(14.99);
    JAGE_CHECK(s.display_seconds() == 1 && s.save() && !platform::preference("settings/display.resolution"));
    s.frame(0.01);
    JAGE_CHECK(s.display_seconds() == 0 && calls.size() == 3 && calls.back() == calls.front());
    JAGE_CHECK(platform::preference("settings/display.mode") == "fullscreen" && !platform::preference("settings/display.resolution"));
    JAGE_CHECK(s.set("display.mode", "windowed", error) && s.apply() && s.keep_display());
    s.frame(16);
    JAGE_CHECK(calls.size() == 4 && calls.back().mode == platform::WindowMode::Windowed);
    JAGE_CHECK(!platform::preference("settings/display.mode") && !s.keep_display());
}

JAGE_TEST(standard, confirming_a_mode_preserves_a_hidden_resolution) {
    Profile profile;
    platform::set_preference("settings/display.resolution", "1600x900");
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    const auto json = R"({"format":"jage-settings","version":1,"settings":[],"standard":{"display.resolution":{"hidden":true}}})";
    JAGE_CHECK(s.install(json, error, &standard) && !s.visible("display.resolution"));
    JAGE_CHECK(s.set("display.mode", "fullscreen", error) && s.apply() && s.keep_display());
    JAGE_CHECK(platform::preference("settings/display.resolution") == "1600x900");
}

// Bug: a default written as a number or a switch refused the whole file, only text was taken.
JAGE_TEST(standard, a_default_is_a_number_or_a_switch_as_well_as_text) {
    Profile profile;
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[],"standard":{"controls.sensitivity":{"default":2.5},
        "controls.invert_y":{"default":true},"controls.vibration":{"default":true,"defaults":{"desktop":false}}}})", error, &standard));
    JAGE_CHECK(standard.controls().sensitivity == 2.5 && standard.controls().invert_y && !standard.controls().vibration);
    StandardSettings again(options);
    Settings wrong("desktop");
    error.clear();
    JAGE_CHECK(!wrong.install(R"({"format":"jage-settings","version":1,"settings":[],"standard":{"controls.sensitivity":{"default":"much"}}})", error, &again));
    JAGE_CHECK(error.starts_with("invalid standard override for controls.sensitivity: "));
}

JAGE_TEST(standard, voice_rows_apply_to_the_local_microphone_and_each_seat) {
    Profile profile;
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;  // desktops alone show the rows
    options.mixer = &audio::engine();
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[],"voice_chat":true})", error, &standard));
    JAGE_CHECK(s.visible("audio.chat.device"));
    JAGE_CHECK(s.set("audio.chat.input", "activity", error));
    JAGE_CHECK(s.set("audio.chat.threshold", "4", error));
    JAGE_CHECK(s.set("audio.chat.mute", "true", error));
    JAGE_CHECK(s.set("audio.chat.player2", "35", error));
    JAGE_CHECK(s.set("audio.chat.mute3", "true", error));
    const auto live = jage::audio::voice_settings();
    JAGE_CHECK(live.activity && live.mute && live.threshold == 0.04f);
    JAGE_CHECK(live.volume[1] == 0.35f && live.muted[2] && !live.muted[1] && live.volume[0] == 1);
    jage::audio::set_voice_settings({});
}

JAGE_TEST(standard, live_bus_language_and_controls) {
    Profile profile;
    StandardOptions options;
    options.mixer = &audio::engine();
    audio::BusDesc music;
    music.id = "music";
    options.mixer->define_bus(music);
    text::LocalizationManager manager;
    auto source = std::make_shared<text::LocalizationSource>();
    source->add_language("en", "English");
    source->add_language("de", "German").native_name = "Deutsch";
    source->add_language("fr", "French").enabled = false;
    manager.add_source(source);
    manager.select_initial_language();
    options.languages = &manager;
    StandardSettings standard(options);
    Settings s;
    std::string error;
    JAGE_CHECK(s.install({}, error, &standard));
    JAGE_CHECK(s.set("audio.volume.music", "65", error) && options.mixer->user_volume("music") == 0.65f);
    JAGE_CHECK(s.set("audio.mute.music", "true", error) && options.mixer->user_volume("music") == 0);
    JAGE_CHECK(s.set("audio.mute.music", "false", error) && options.mixer->user_volume("music") == 0.65f);
    JAGE_CHECK(!s.set("language.code", "fr", error) && s.set("language.code", "de", error));
    JAGE_CHECK(manager.current_language() == "de" && s.find("language.code")->desc.choices[1].term == "Deutsch");
    JAGE_CHECK(s.set("controls.sensitivity", "2", error) && s.set("controls.invert_y", "true", error));
    JAGE_CHECK(s.set("controls.vibration", "false", error) && s.set("accessibility.reduced_motion", "true", error));
    JAGE_CHECK(standard.controls().look(3, true) == -6 && !standard.controls().vibration && standard.reduced_motion());
}

// Bug: with one name in localization/ that could not be looked at, the settings had no language of any folder in it.
JAGE_TEST(standard, the_languages_that_were_read_stay_when_the_folder_does_not_list_to_its_end) {
    Profile profile;
    const test::TempDir project("standard-languages");
    std::string error;
    const std::string folder = platform::join(project.path(), "localization");
    text::LocalizationSource terms;
    terms.base_language = "en";
    (void)terms.add_language("en", "English");
    (void)terms.add_language("de", "German");
    JAGE_CHECK(terms.save(platform::join(folder, "game"), error) && platform::write_text(platform::join(folder, "stray.txt"), "x"));
    JAGE_CHECK(platform::write_text(platform::join(project.path(), "project.json"), "{}"));
    StandardOptions options;
    options.project = project.path();
    platform::detail::set_look_fault([](std::string_view path) { return path.ends_with("/localization/stray.txt"); });
    StandardSettings standard(options);
    Settings s;
    const bool installed = s.install({}, error, &standard);
    platform::detail::set_look_fault(nullptr);
    if (!installed) std::printf("    %s\n", error.c_str());
    const Setting* shown = s.find("language.code");
    JAGE_CHECK(installed && shown != nullptr);
    JAGE_CHECK(shown != nullptr && shown->desc.choices.size() == 2 && s.set("language.code", "de", error));
}

JAGE_TEST(standard, pacing_platforms_startup_and_display_changes) {
    Profile profile;
    platform::set_vsync_count(1);
    platform::set_target_frame_rate(-1);
    platform::set_preference("settings/display.frame_rate", "display");
    platform::set_preference("settings/display.vsync", "off");
    double refresh = 59.94;
    StandardOptions options;
    options.platform = platform::PlatformId::Windows;
    options.refresh = [&] { return refresh; };
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    JAGE_CHECK(s.install({}, error, &standard));
    JAGE_CHECK(platform::target_frame_rate() == 60 && platform::vsync_count() == 0);
    JAGE_CHECK(s.set("display.vsync", "half", error) && !s.find("display.frame_rate")->desc.enabled());
    JAGE_CHECK(platform::vsync_count() == 2 && s.set("display.vsync", "off", error));
    refresh = 0;
    s.frame(1);
    JAGE_CHECK(platform::target_frame_rate() == 60);
    refresh = 120;
    s.frame(1);
    JAGE_CHECK(platform::target_frame_rate() == 120);
    s.reset("display");
    JAGE_CHECK(platform::target_frame_rate() == -1 && platform::vsync_count() == 1);
    for (auto id : {platform::PlatformId::Android, platform::PlatformId::IOS, platform::PlatformId::Web, platform::PlatformId::Unknown}) {
        options.platform = id;
        StandardSettings other(options);
        Settings device("desktop");
        JAGE_CHECK(device.install({}, error, &other));
        JAGE_CHECK(device.visible("display.vsync") == (id == platform::PlatformId::Web));
        JAGE_CHECK(device.visible("display.frame_rate") == (id != platform::PlatformId::Unknown));
        JAGE_CHECK(!device.visible("display.mode") && !device.set("display.frame_rate", "unlimited", error));
        JAGE_CHECK(!device.set("display.frame_rate", "144", error));
    }
}

JAGE_TEST(standard, untouched_pacing_keeps_the_game_baseline) {
    Profile profile;
    platform::set_target_frame_rate(75);
    platform::set_vsync_count(3);
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    JAGE_CHECK(s.install({}, error, &standard));
    JAGE_CHECK(platform::target_frame_rate() == 75 && platform::vsync_count() == 3);
    JAGE_CHECK(s.set("display.vsync", "off", error) && s.set("display.frame_rate", "144", error));
    s.reset("display");
    JAGE_CHECK(platform::target_frame_rate() == 75 && platform::vsync_count() == 3);
}

JAGE_TEST(standard, explicit_pacing_can_match_the_nearest_default_step) {
    Profile profile;
    platform::set_target_frame_rate(75);
    platform::set_vsync_count(3);
    StandardOptions options;
    options.platform = platform::PlatformId::MacOS;
    StandardSettings standard(options);
    Settings s("desktop");
    std::string error;
    JAGE_CHECK(s.install({}, error, &standard));
    JAGE_CHECK(s.set("display.vsync", "half", error) && s.set("display.frame_rate", "60", error));
    JAGE_CHECK(platform::vsync_count() == 2 && platform::target_frame_rate() == 60);
    JAGE_CHECK(s.save() && platform::preference("settings/display.frame_rate") == "60");
    platform::set_target_frame_rate(75);
    platform::set_vsync_count(3);
    s.load();
    JAGE_CHECK(platform::vsync_count() == 2 && platform::target_frame_rate() == 60);
    s.reset("display");
    JAGE_CHECK(s.save() && !platform::preference("settings/display.frame_rate") && !platform::preference("settings/display.vsync"));
    JAGE_CHECK(platform::vsync_count() == 3 && platform::target_frame_rate() == 75);
}

JAGE_TEST(standard, saved_rate_uses_the_nearest_supported_step) {
    Profile profile;
    platform::set_target_frame_rate(-1);
    platform::set_preference("settings/display.frame_rate", "90");
    StandardOptions options;
    options.platform = platform::PlatformId::Android;
    options.refresh = [] { return 120.0; };
    StandardSettings standard(options);
    Settings s("phone");
    std::string error;
    JAGE_CHECK(s.install({}, error, &standard));
    JAGE_CHECK(platform::target_frame_rate() == 120);
    JAGE_CHECK(!s.set("display.frame_rate", "90", error));
    platform::set_preference("settings/display.frame_rate", "unlimited");
    s.load();
    JAGE_CHECK(platform::target_frame_rate() == 120);
}

JAGE_TEST(standard, quality_player_layer_only) {
    Profile profile;
    const auto file = platform::join(profile.temp.path(), "graphics.json");
    renderer::QualitySettings quality;
    quality.configure({}, file, "device");
    StandardOptions options;
    options.quality = &quality;
    StandardSettings standard(options);
    Settings s;
    std::string error;
    JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[],"quality_keys":["shadows.enabled"]})", error, &standard));
    JAGE_CHECK(s.set("graphics.tier", "medium", error) && s.set("graphics.shadows.enabled", "false", error));
    JAGE_CHECK(s.set("display.render_scale", "0.75", error) && s.save());
    JAGE_CHECK(!platform::preference("settings/graphics.tier") && !platform::preference("settings/graphics.shadows.enabled"));
    renderer::QualitySettings loaded;
    loaded.configure({}, file, "device");
    JAGE_CHECK(loaded.active().tier == "medium" && !loaded.active().settings.shadows && loaded.active().settings.render_scale == 0.75f);
    renderer::QualityRequest forced;
    forced.tier = "high";
    loaded.configure(forced, file, "device");
    JAGE_CHECK(loaded.active().tier == "high");
}

JAGE_TEST(standard, a_scale_the_first_start_lowered_installs_and_shows_its_step) {
    Profile profile;
    const auto file = platform::join(profile.temp.path(), "graphics.json");
    for (const double scale : {0.6, 0.65, 0.7, 0.75, 0.8, 0.85, 0.9, 0.95}) {
        renderer::QualitySettings first;
        first.configure({}, file, "device");
        first.advise({"high", scale, 1920 * 1080});
        JAGE_CHECK(first.save());
        renderer::QualitySettings later;
        later.configure({}, file, "device", true);
        StandardOptions options;
        options.quality = &later;
        StandardSettings standard(options);
        Settings s;
        std::string error;
        JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[]})", error, &standard));
        const auto* row = s.find("display.render_scale");
        const auto* shown = row ? std::get_if<double>(&row->value) : nullptr;
        JAGE_CHECK(shown && std::abs(*shown - scale) < 1e-9);
        JAGE_CHECK(later.active().settings.render_scale == static_cast<float>(scale));
    }
}

JAGE_TEST(standard, a_saved_scale_shows_its_step_and_a_projects_own_number_stays) {
    Profile profile;
    const auto file = platform::join(profile.temp.path(), "graphics.json");
    core::json::Value project;
    core::json::ParseError parse;
    JAGE_CHECK(core::json::parse(R"({"renderer":{"render_scale":0.667}})", project, parse));
    renderer::QualityRequest q;
    q.project_settings = &project;
    for (const char* chosen : {"", "0.6"}) {
        renderer::QualitySettings quality;
        quality.configure(q, file, "device");
        StandardOptions options;
        options.quality = &quality;
        StandardSettings standard(options);
        Settings s;
        std::string error;
        JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[]})", error, &standard));
        if (*chosen) JAGE_CHECK(s.set("display.render_scale", chosen, error));
        JAGE_CHECK(s.save());
        renderer::QualitySettings loaded;
        loaded.configure(q, file, "device");
        options.quality = &loaded;
        StandardSettings again(options);
        Settings later;
        JAGE_CHECK(later.install(R"({"format":"jage-settings","version":1,"settings":[]})", error, &again));
        const auto* row = later.find("display.render_scale");
        const auto* shown = row ? std::get_if<double>(&row->value) : nullptr;
        JAGE_CHECK(shown && std::abs(*shown - (*chosen ? 0.6 : 0.65)) < 1e-9);
        JAGE_CHECK(loaded.active().settings.render_scale == (*chosen ? 0.6f : 0.667f));
    }
}

JAGE_TEST(standard, sun_levels_offer_auto_and_the_projects_distinct_placements) {
    Profile profile;
    const auto file = platform::join(profile.temp.path(), "graphics.json");
    core::json::Value project;
    core::json::ParseError parse;
    JAGE_CHECK(core::json::parse(R"({"renderer":{"shadow_level_ends":{"metres":[8,24,60]}},
        "quality":{"tiers":{"low":{"shadows.level_ends":{"shares":[0.1,0.4]}}}}})", project, parse));
    renderer::QualityRequest q;
    q.project_settings = &project;
    renderer::QualitySettings quality;
    quality.configure(q, file, "device");
    StandardOptions options;
    options.quality = &quality;
    StandardSettings standard(options);
    Settings s;
    std::string error;
    JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[],"quality_keys":["shadows.level_ends"]})", error, &standard));
    const auto* row = s.find("graphics.shadows.level_ends");
    JAGE_CHECK(row && row->desc.choices.size() == 3);
    if (!row || row->desc.choices.size() != 3) return;
    const auto& choices = row->desc.choices;
    JAGE_CHECK(choices[0].value == "auto" && choices[1].term == "0.1 / 0.4 shares" && choices[2].term == "8 / 24 / 60 m");
    JAGE_CHECK(s.set("graphics.shadows.level_ends", "auto", error) && quality.requested().settings.shadow_level_ends == renderer::ShadowLevelEnds{});
    JAGE_CHECK(s.set("graphics.shadows.level_ends", choices[1].value, error) && s.save());
    renderer::QualitySettings loaded;
    loaded.configure(q, file, "device");
    JAGE_CHECK(loaded.active().settings.shadow_level_ends.shares && loaded.active().settings.shadow_level_ends.inner[1] == 0.4);
}

JAGE_TEST(standard, a_quality_key_with_a_name_and_a_range_offers_the_name_and_steps_of_the_range) {
    Profile profile;
    const auto file = platform::join(profile.temp.path(), "graphics.json");
    renderer::QualitySettings quality;
    quality.configure({}, file, "device");
    StandardOptions options;
    options.quality = &quality;
    StandardSettings standard(options);
    Settings s;
    std::string error;
    JAGE_CHECK(s.install(R"({"format":"jage-settings","version":1,"settings":[],"quality_keys":["render.mip_bias"]})", error, &standard));
    const auto* row = s.find("graphics.render.mip_bias");
    JAGE_CHECK(row != nullptr && row->desc.choices.size() == 6);
    if (row == nullptr || row->desc.choices.size() != 6) return;
    JAGE_CHECK(row->desc.choices[0].value == "auto" && std::get<std::int64_t>(row->applied) == 0);
    const std::string level = row->desc.choices[3].value;  // auto, -2, -1.5, -1
    JAGE_CHECK(s.set("graphics.render.mip_bias", level, error) && s.save());
    renderer::QualitySettings loaded;
    loaded.configure({}, file, "device");
    JAGE_CHECK(loaded.active().settings.mip_bias == -1.0f);
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
