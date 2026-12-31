#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "../src/options.hpp"
#include "jage/build/app.hpp"
#include "jage/build/exporter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/screensaver.hpp"
#include "jage/test/test.hpp"

namespace ss = jage::player::screensaver;
namespace p = jage::platform;
namespace {
bool parse(std::vector<std::string_view> args, ss::Request& out) {
    std::string error;
    return ss::parse_arguments(args, out, error);
}
}  // namespace

JAGE_TEST(screensaver, windows_words_name_the_run_and_its_host) {
    ss::Request r;
    JAGE_CHECK(parse({}, r) && r.mode == ss::Mode::Settings && r.host == nullptr);
    JAGE_CHECK(parse({"/s"}, r) && r.mode == ss::Mode::Full && r.host == nullptr);
    JAGE_CHECK(parse({"-S"}, r) && r.mode == ss::Mode::Full);
    JAGE_CHECK(parse({"/p", "4242"}, r) && r.mode == ss::Mode::Preview && r.host == reinterpret_cast<void*>(std::uintptr_t{4242}));
    JAGE_CHECK(parse({"/P:0x10a0"}, r) && r.mode == ss::Mode::Preview && r.host == reinterpret_cast<void*>(std::uintptr_t{0x10a0}));
    JAGE_CHECK(parse({"/c:77"}, r) && r.mode == ss::Mode::Settings && r.host == reinterpret_cast<void*>(std::uintptr_t{77}));
    JAGE_CHECK(parse({"/c"}, r) && r.mode == ss::Mode::Settings && r.host == nullptr);
    JAGE_CHECK(parse({"/a", "12"}, r) && r.mode == ss::Mode::Password);
    JAGE_CHECK(!parse({"/p"}, r));
    JAGE_CHECK(!parse({"/p", "0"}, r));
    JAGE_CHECK(!parse({"/x"}, r));
    JAGE_CHECK(!parse({"s"}, r));
    JAGE_CHECK(ss::screensaver_executable("C:/Games/SeaGame.SCR") && !ss::screensaver_executable("SeaGame.exe"));
    JAGE_CHECK(ss::saver_name("C:/Games/SeaGame.scr") == "SeaGame" && ss::saver_name("/a/SeaGame.saver/Contents/MacOS/SeaGame") == "SeaGame");
}

JAGE_TEST(screensaver, settings_round_trip_and_a_broken_file_gives_the_defaults) {
    jage::test::TempDir dir("screensaver_settings");
    const std::string file = dir.child("saver/screensaver.json");
    ss::Settings d = ss::read_settings(file);
    JAGE_CHECK(d.quality == "high" && d.sound && d.interaction);
    ss::Settings s{"low", false, false};
    std::string error;
    JAGE_CHECK(ss::write_settings(file, s, error));
    const ss::Settings back = ss::read_settings(file);
    JAGE_CHECK(back.quality == "low" && !back.sound && !back.interaction);
    ss::Settings odd;
    JAGE_CHECK(ss::parse_settings(R"({"quality":"ultra","sound":false})", odd) && odd.quality == "high" && !odd.sound && odd.interaction);
    JAGE_CHECK(p::write_text(file, "{not json"));
    const ss::Settings broken = ss::read_settings(file);
    JAGE_CHECK(broken.quality == "high" && broken.sound && broken.interaction);
}

JAGE_TEST(screensaver, a_run_gets_its_window_tier_sound_and_the_game_its_words) {
    jage::player::Options full;
    ss::apply({ss::Mode::Full, nullptr}, {"medium", true, true}, full);
    JAGE_CHECK(full.cover_displays && full.host_window == nullptr && full.tier == "medium" && full.splash == jage::player::SplashMode::Off && full.audio_device.empty());
    jage::player::Options preview;
    ss::apply({ss::Mode::Preview, reinterpret_cast<void*>(std::uintptr_t{99})}, {"low", true, true}, preview);
    JAGE_CHECK(!preview.cover_displays && preview.host_window == reinterpret_cast<void*>(std::uintptr_t{99}) && preview.audio_device == "none");
    jage::player::Options hosted_full;
    ss::apply({ss::Mode::Full, reinterpret_cast<void*>(std::uintptr_t{7})}, {"high", false, true}, hosted_full);
    JAGE_CHECK(!hosted_full.cover_displays && hosted_full.host_window == reinterpret_cast<void*>(std::uintptr_t{7}) && hosted_full.audio_device == "none");
    JAGE_CHECK((ss::game_arguments(ss::Mode::Full, {"high", true, true}, true) == std::vector<std::string>{"--screensaver"}));
    JAGE_CHECK((ss::game_arguments(ss::Mode::Preview, {"high", true, true}, true) == std::vector<std::string>{"--screensaver", "--screensaver-preview"}));
    JAGE_CHECK((ss::game_arguments(ss::Mode::Full, {"high", true, false}, true) == std::vector<std::string>{"--screensaver", "--interaction=off"}));
    JAGE_CHECK((ss::game_arguments(ss::Mode::Full, {"high", true, true}, false) == std::vector<std::string>{"--screensaver", "--interaction=off"}));
}

JAGE_TEST(screensaver, host_window_and_cover_displays_are_player_options) {
    std::vector<std::string_view> args{"--host-window", "0x2a", "--cover-displays"};
    jage::player::Options o;
    std::string error;
    std::size_t i = 0;
    bool consumed = false;
    const bool hosted = p::hosted_windows_supported();
    const bool first = jage::player::detail::parse_option(args, i, o, consumed, error);
    JAGE_CHECK(first == hosted);
    if (hosted) JAGE_CHECK(consumed && i == 1 && o.host_window == reinterpret_cast<void*>(std::uintptr_t{0x2a}));
    else JAGE_CHECK(error.find("macOS and Windows only") != std::string::npos);
    i = 2;
    JAGE_CHECK(jage::player::detail::parse_option(args, i, o, consumed, error) && consumed && o.cover_displays);
    std::vector<std::string_view> bad{"--host-window", "0"};
    i = 0;
    JAGE_CHECK(!jage::player::detail::parse_option(bad, i, o, consumed, error) && error.find("--host-window takes") != std::string::npos);
}

JAGE_TEST(screensaver, a_screensaver_run_holds_its_frame_cap_over_vsync_and_the_app_of_its_build_gets_its_word) {
    ss::Settings settings;
    jage::player::Options plain, full, preview;
    ss::apply({ss::Mode::Full, nullptr}, settings, full);
    ss::apply({ss::Mode::Preview, nullptr}, settings, preview);
    JAGE_CHECK(!plain.cap_over_vsync && full.cap_over_vsync && preview.cap_over_vsync);
    // vsync on a 120 Hz display would draw 120 frames: the saver's target rate paces it instead
    const int rate = p::target_frame_rate();
    p::set_target_frame_rate(-1);
    JAGE_CHECK(ss::paced_by_display(plain, 7) && !ss::paced_by_display(full, 7) && !ss::paced_by_display(preview, 7) && !ss::paced_by_display(plain, 0));
    p::set_target_frame_rate(rate);
    const std::vector<std::string_view> bare{"SeaGame"}, more{"SeaGame", "--frames", "5", "--", "--tour"};
    JAGE_CHECK((ss::application_arguments(bare) == std::vector<std::string>{"SeaGame", "--", "--screensaver-app"}));
    JAGE_CHECK((ss::application_arguments(more) == std::vector<std::string>{"SeaGame", "--frames", "5", "--", "--tour", "--screensaver-app"}));
    const jage::build::LayoutFile marker = jage::build::screensaver_marker();
    JAGE_CHECK(marker.path == jage::build::kScreensaverMarker && !marker.bytes.empty());
}
