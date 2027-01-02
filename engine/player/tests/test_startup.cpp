// player.startup (manual 26, "Startup"): the built test game's start, read from its --startup-report.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "built_in_play.hpp"
#if defined(JAGE_TEST_SEND_QUIT)
#include "send_quit.hpp"
#endif
#include "ui_hold.hpp"
#include "window_size.hpp"

namespace p = jage::platform;
namespace pl = jage::player;
using jage::core::json::Value;

namespace {

// The first pixel of a windowed start on the runner, in milliseconds after the kernel created the process.
constexpr double kFirstPixelBudgetMs = 500.0;
// No picture of the loading screen stands longer.
constexpr double kStillMs = 100.0;

bool gui_session() { return jage::test::windows_allowed(); }

// The laid-out test game of this build; the GUI job runs a copy of this executable and of the folder and names the copy.
std::string layout() {
    std::string copy;
    if (p::get_env("JAGE_GUI_TEST_DATA", copy) && !copy.empty()) return copy;
    return p::normalize(p::join(p::executable_directory(), "../../../player/testgame"));
}

struct Start {
    bool ran = false;
    int exit_code = -1;
    Value report;
    std::map<std::string, double, std::less<>> at;  // the marks in milliseconds
    std::string output;
    [[nodiscard]] bool has(std::string_view name) const { return at.contains(name); }
    [[nodiscard]] double ms(std::string_view name) const { const auto it = at.find(name); return it != at.end() ? it->second : -1; }
};

// `app`: the test game as an application bundle, started through LaunchServices as Finder starts it; else the layout's executable.
Start start(std::string_view tag, bool window, std::string_view frames, std::string_view hook, std::string_view app = {}, std::initializer_list<std::string_view> extra = {}, bool splash = true, bool wall_clock = false, int expected_exit = 0) {
    Start s;
    const std::string player = app.empty() ? p::join(layout(), "jage-player") : std::string("/usr/bin/open");
    const jage::test::TempDir report_tmp_1(tag);
    const std::string report = report_tmp_1.child("file.json");
    std::vector<std::string_view> args;
    if (!app.empty()) args = {"-n", "-W", "--env", "CI=1", app, "--args"};  // CI: a start that fails prints its reason and ends, with no box to click
    if (splash) args.emplace_back("--splash");
    if (!frames.empty()) { args.emplace_back("--frames"); args.push_back(frames); }
    for (const std::string_view a : {std::string_view("--size"), std::string_view("640x360"), std::string_view("--startup-report"), std::string_view(report)})
        args.push_back(a);
    for (const std::string_view a : extra) args.push_back(a);
    if (!window) args.emplace_back("--offscreen");
    if (!window && !wall_clock) {
        for (const std::string_view a : {"--fixed-hz", "60"}) args.push_back(a);
    }
    if (!hook.empty()) (void)p::set_env("JAGE_TESTGAME_HOOK", hook);
    p::ProcessResult r;
    s.ran = jage::test::run_process(player, args, r, expected_exit);
    if (!hook.empty()) (void)p::unset_env("JAGE_TESTGAME_HOOK");
    s.output = r.stdout_text + r.stderr_text;
    std::erase(s.output, '\r');  // a C# game's lines end with CR LF on Windows
    s.exit_code = r.exit_code;
    std::string text;
    jage::core::json::ParseError error;
    if (!s.ran || !p::read_text(report, text) || !jage::core::json::parse(text, s.report, error)) { s.ran = false; return s; }
    (void)p::remove_file(report);
    if (const Value* events = s.report.find("events"); events != nullptr && events->type() == jage::core::json::Type::Array)
        for (const Value& e : events->as_array())
            if (const Value* name = e.find("name"), *ms = e.find("ms"); name != nullptr && ms != nullptr) s.at[name->as_string()] = ms->as_double();
    return s;
}

// The user cache of the starts while it lives, under the test's temp folder: macOS reads HOME, Linux XDG_CACHE_HOME, Windows LOCALAPPDATA.
struct PrivateCache {
    struct Var { const char* name; std::string value; bool had = false; };
    jage::test::TempDir dir_owner;
    std::string dir;
    Var vars[5] = {{"HOME", {}}, {"XDG_CACHE_HOME", {}}, {"LOCALAPPDATA", {}}, {"JAGE_USER_CACHE_DIR", {}}, {"JAGE_USER_DATA_DIR", {}}};
    explicit PrivateCache(std::string_view tag) : dir_owner(tag), dir(p::normalize(dir_owner.path())) {
        for (Var& v : vars) { v.had = p::get_env(v.name, v.value); (void)p::set_env(v.name, dir); }
    }
    ~PrivateCache() {
        for (const Var& v : vars) { if (v.had) (void)p::set_env(v.name, v.value); else (void)p::unset_env(v.name); }
    }
    PrivateCache(const PrivateCache&) = delete;
    PrivateCache& operator=(const PrivateCache&) = delete;
};

// Removes the glyph lists that starts left below `dir`, returns how many; their programs and pipeline lists stay.
int remove_glyph_lists(const std::string& dir) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(dir, entries)) return 0;
    int removed = 0;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(dir, e.name);
        if (e.directory) removed += remove_glyph_lists(path);
        else if (e.name.ends_with(".glyphs") && p::remove_file(path)) ++removed;
    }
    return removed;
}

// A copy of the layout's project without its cache, with `font` among its assets as `as`: a project font only the copy has.
bool project_with_font(const std::string& from, const std::string& to, const std::string& font = {}, std::string_view as = {}) {
    std::vector<p::FileInfo> entries;
    if (!p::create_directories(to) || !p::list_directory(from, entries)) return false;
    for (const p::FileInfo& e : entries) {
        if (e.name == "cache") continue;
        const std::string src = p::join(from, e.name), dst = p::join(to, e.name);
        std::vector<std::uint8_t> bytes;
        if (e.directory ? !project_with_font(src, dst) : !p::read_file(src, bytes) || !p::write_file(dst, bytes)) return false;
    }
    if (font.empty()) return true;
    std::vector<std::uint8_t> bytes;
    return p::read_file(font, bytes) && p::create_directories(p::join(to, "assets/ui")) && p::write_file(p::join(to, "assets/ui/" + std::string(as)), bytes);
}

// A case's own copy of the layout's project, with an empty derivation cache, removed when the case ends.
struct PrivateProject {
    jage::test::TempDir dir_owner;
    std::string dir;
    bool ok = false;
    explicit PrivateProject(std::string_view tag) : dir_owner(tag, false), dir(p::normalize(dir_owner.path())), ok(project_with_font(p::join(layout(), "content"), dir)) {}
};

// a number of an object of the report; -1 when it is not there
double number(const Start& s, std::string_view object, std::string_view key) {
    const Value* o = s.report.find(object);
    const Value* v = o != nullptr ? o->find(key) : nullptr;
    return v != nullptr && v->is_number() ? v->as_double() : -1;
}
bool flag(const Start& s, std::string_view object, std::string_view key) {
    const Value* o = s.report.find(object);
    const Value* v = o != nullptr ? o->find(key) : nullptr;
    return v != nullptr && v->as_bool();
}

// The picture followed a quiet frame and every program was ready.
bool ready_after_a_quiet_frame(const Start& s) {
    std::printf("ready at hidden frame %.0f: %.0f objects built by the frame before, %.0f frames and %.1f ms for programs%s, %.0f left; the logos out at frame %.0f\n", number(s, "hidden", "released_frame"),
                number(s, "hidden", "built_before_ready"), number(s, "hidden", "program_held_frames"), number(s, "hidden", "program_held_ms"), flag(s, "hidden", "program_hold_timed_out") ? ", the longest wait" : "",
                number(s, "hidden", "programs_at_release"), number(s, "hidden", "logos_frame"));
    return number(s, "hidden", "built_before_ready") == 0 && !flag(s, "hidden", "program_hold_timed_out") && number(s, "hidden", "programs_at_release") == 0;
}

// the engine's step words of the report's loading object, joined
std::string engine_steps(const Start& s) {
    std::string out;
    const Value* o = s.report.find("loading");
    const Value* a = o != nullptr ? o->find("engine_steps") : nullptr;
    if (a != nullptr && a->type() == jage::core::json::Type::Array)
        for (const Value& w : a->as_array()) out += w.as_string() + "|";
    return out;
}

// An input script of `steps` written for the run, its file's path returned.
struct ScriptFile {
    jage::test::TempDir dir;
    std::string path;
};
ScriptFile input_script(std::string_view tag, jage::core::json::Array steps) {
    jage::test::TempDir dir(tag);
    const std::string file = dir.child("input.json");
    (void)p::write_text(file, jage::core::json::write(Value(std::move(steps))));
    return {std::move(dir), file};
}
Value step(std::int64_t frame, std::string_view kind, std::string_view value) {
    return Value(jage::core::json::Object{{"frame", Value(frame)}, {std::string(kind), Value(std::string(value))}});
}

// how often `what` stands in `text`
std::size_t occurrences(const std::string& text, std::string_view what) {
    std::size_t n = 0;
    for (std::size_t i = text.find(what); i != std::string::npos; i = text.find(what, i + 1)) ++n;
    return n;
}

// each mark exists and none comes before the one named before it
bool in_order(const Start& s, std::initializer_list<std::string_view> names) {
    double last = 0;
    for (const std::string_view n : names) {
        if (!s.has(n) || s.ms(n) < last) { std::printf("mark %.*s at %.1f ms is missing or before %.1f ms\n", static_cast<int>(n.size()), n.data(), s.ms(n), last); return false; }
        last = s.ms(n);
    }
    return true;
}

// A real window is on screen, seen and the key window of the active application where the session gives a start the foreground.
void check_window(const Start& s, const char* started) {
    JAGE_CHECK(in_order(s, {"main", "window_created", "first_frame_presented", "window_shown", "game_loaded"}));
    const Value* state = s.report.find("window_state");
    JAGE_CHECK(state != nullptr);
    if (state == nullptr) return;
    const auto flag = [&](std::string_view key) { const Value* v = state->find(key); return v != nullptr && v->as_bool(); };
    std::string given;  // no alert of the system holds the foreground (tools/ci/macos-gui-test.sh)
    const bool foreground = p::get_env("JAGE_GUI_FOREGROUND", given) && given == "1";
    JAGE_CHECK(flag("visible") && !flag("occluded") && (foreground ? flag("key") && flag("active") : flag("key") || !flag("active")));
    std::printf("%s: window visible %d, key %d, application active %d, occluded %d\n", started, flag("visible") ? 1 : 0, flag("key") ? 1 : 0, flag("active") ? 1 : 0, flag("occluded") ? 1 : 0);
}

}  // namespace

JAGE_TEST(startup, the_splash_is_the_first_frame_and_everything_slow_starts_after_it) {
    const bool window = gui_session();
    if (window) {
        // the system checks a new binary at its first start (1.5 to 2 s before main, measured): the budget is a known binary's
        p::ProcessResult first;
        const std::string_view args[] = {"--headless", "--frames", "1"};
        JAGE_CHECK(jage::test::run_process(p::join(layout(), "jage-player"), args, first));
    }
    // offscreen at 60 Hz fixed: the hidden frames until the game is ready, the fade's 30 and the 60 of the second after it
    const Start s = start("startup-order", window, window ? "900" : "240", {});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find(window ? "played 900 frames" : "played 240 frames") != std::string::npos);
    JAGE_CHECK(s.report.find("splash") != nullptr && s.report.find("splash")->as_bool());
    // the process, the splash's first frame, then the load behind it, the game's first frame, then its first input and the fade's end
    JAGE_CHECK(in_order(s, {"main", "splash_ready", "first_frame_presented", "game_loaded", "first_game_frame", "input_handled"}));
    JAGE_CHECK(!s.has("start_gate"));
    // ready with the first frame after one that built nothing, which the warm-up behind the splash makes the game's first; the
    // frames run hidden from the load on and the fade starts when the logos ran out
    JAGE_CHECK(in_order(s, {"game_loaded", "first_game_frame", "splash_released", "ready", "splash_complete"}) && in_order(s, {"logos_done", "ready"}));
    std::printf("hidden frames %.0f, ready at frame %.0f, the logos out at frame %.0f\n", number(s, "hidden", "frames"), number(s, "hidden", "released_frame"), number(s, "hidden", "logos_frame"));
    JAGE_CHECK(number(s, "loading", "shader_objects") > 0 && number(s, "loading", "warm_objects") > 0);
    // the environment the frames under the cover changed is baked at once there: no frame of the fade records a part of a spread bake
    JAGE_CHECK(number(s, "fade", "environment_bake_frames") == 0);
    std::printf("longest frame %.1f ms of %.0f in the fade, %.1f ms of %.0f in the second after it; %.0f shader objects and pipelines at the renderer's start, %.0f in the warm-up, %.0f from the fade on\n",
                number(s, "fade", "longest_frame_ms"), number(s, "fade", "frames"), number(s, "after_fade", "longest_frame_ms"), number(s, "after_fade", "frames"),
                number(s, "loading", "shader_objects"), number(s, "loading", "warm_objects"), number(s, "after_fade", "late_objects"));
    JAGE_CHECK(in_order(s, {"input_handled", "splash_complete"}));
    if (!window) {
        const Value* settle = s.report.find("splash_settle_frames");
        JAGE_CHECK(settle != nullptr && number(s, "hidden", "released_frame") == settle->as_double() + 1 && number(s, "hidden", "built_before_ready") == 0);
        // the warm-up drew the booted world on the loader thread until a frame built nothing
        JAGE_CHECK(number(s, "loading", "warm_frames") >= 2 && number(s, "loading", "warm_frames") <= 8);
        // with its objects where the scene puts them: no step has run before it
        JAGE_CHECK(number(s, "loading", "warm_placed") > 0);
        JAGE_CHECK(number(s, "after_fade", "late_objects") == 0 && number(s, "fade", "frames") >= 30 && number(s, "after_fade", "frames") == 60);
        // no frame in the fade or play stalls on a late shader, pipeline, GPU wait or upload cap wait; longest_frame_ms above is printed only
        JAGE_CHECK(number(s, "play", "built_objects") == 0 && number(s, "play", "gpu_waits") == 0 &&
                   number(s, "uploads", "cap_waits") == 0 && number(s, "uploads", "store_staging_waits") == 0);
    } else {
        // in a window the fade runs on the clock
        std::printf("first input at %.1f ms, splash complete at %.1f ms\n", s.ms("input_handled"), s.ms("splash_complete"));
    }
    for (const std::string_view slow : {"device_created", "renderer_ready", "audio_ready", "game_code_loaded", "scenes_booted", "assets_bound"})
        JAGE_CHECK(in_order(s, {"first_frame_presented", slow, "game_loaded"}));
    // the scenes of the start name their stages, and those are no longer than the start was
    const Value* loads = s.report.find("scene_loads");
    JAGE_CHECK(loads != nullptr && loads->type() == Value(jage::core::json::Array{}).type() && !loads->as_array().empty());
    double stages = 0;
    if (loads != nullptr) for (const Value& load : loads->as_array())
        for (const std::string_view stage : {"read_ms", "parse_ms", "objects_ms", "prefabs_ms", "beside_ms", "assets_ms", "listeners_ms", "entities_ms", "close_ms"}) {
            const Value* v = load.find(stage);
            JAGE_CHECK(v != nullptr && v->as_double() >= 0);
            if (v != nullptr) stages += v->as_double();
        }
    JAGE_CHECK(stages > 0 && stages <= s.ms("scenes_booted"));
    JAGE_CHECK(s.report.find("splash_held_frames") != nullptr && s.report.find("splash_held_frames")->as_int() == 0);
    if (!window) return;
    // a real window: shown with the first frame in a process a script started, inside the budget
    check_window(s, "the executable from a script");
    const Value* pixel = s.report.find("first_pixel_ms");
    JAGE_CHECK(pixel != nullptr);
    if (pixel == nullptr) return;
    int attempt = 0;
    jage::test::timing_bound("player.startup first pixel", jage::test::Bound::AtMost, kFirstPixelBudgetMs, "ms after the process start", [&] {
        if (attempt++ == 0) return pixel->as_double();
        const Start again = start("startup-pixel-again", true, "150", {});
        const Value* again_pixel = again.ran ? again.report.find("first_pixel_ms") : nullptr;
        return again_pixel != nullptr ? again_pixel->as_double() : 1e9;
    });
}

JAGE_TEST(startup_threads, render_tables_follow_the_loader_to_the_first_game_frame) {
    const Start s = start("render-handover", false, "180", "render-handover", {}, {"--fail-on", "error"});
    JAGE_CHECK(s.ran && s.exit_code == 0);
    JAGE_CHECK(s.output.find("render objects reached the first update") != std::string::npos);
    JAGE_CHECK(s.output.find("Render objects belong to the script thread") == std::string::npos);
}

// The start's asset database opens on a thread of its own beside the device and the renderer, and the game code waits for it.
JAGE_TEST(startup_threads, the_asset_database_opens_beside_the_device_and_the_renderer) {
    const Start s = start("assets-beside", false, "60", {});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const Value* assets = s.report.find("assets");
    const Value* beside = assets != nullptr ? assets->find("opened_beside") : nullptr;
    JAGE_CHECK(beside != nullptr && beside->as_bool());
    JAGE_CHECK(in_order(s, {"main", "assets_opened", "game_code_loaded"}));
    std::printf("device %.1f, renderer %.1f, assets opened %.1f, game code %.1f ms\n", s.ms("device_created"), s.ms("renderer_ready"), s.ms("assets_opened"), s.ms("game_code_loaded"));
}

JAGE_TEST(startup, a_previous_session_notice_takes_input_before_it_covers_the_game) {
    if (!gui_session()) return;
    const jage::test::TempDir dir("jage-splash-notice");
    std::string previous;
    const bool had = p::get_env("JAGE_GAME_DATA_DIR", previous);
    JAGE_CHECK(p::set_env("JAGE_GAME_DATA_DIR", p::normalize(dir.path())));
    const ScriptFile script = input_script("notice-enter", {step(210, "key", "Enter")});
    std::string batch;
    const bool had_batch = p::get_env("JAGE_BATCH", batch);
    JAGE_CHECK(p::set_env("JAGE_BATCH", "0"));
    // the run before leaves its own mark: it is killed once its game speaks
    p::Process killed;
    std::string said;
    const std::string_view args[] = {"--no-splash", "--size", "640x360", "--log-level", "info"};
    JAGE_CHECK(killed.start(p::ProgramClass::Engine, p::join(layout(), "jage-player"), args, {}, true));
    const jage::test::HangDeadline speaks(20);
    while (said.find("testgame: ") == std::string::npos && speaks.open() && killed.read_stderr(said, 200)) {}
    JAGE_CHECK(said.find("testgame: ") != std::string::npos);
    killed.kill();
    (void)killed.wait(5000);
    const Start s = start("startup-notice", true, "240", {}, {}, {"--fixed-hz", "60", "--input", script.path});
    if (had_batch) (void)p::set_env("JAGE_BATCH", batch);
    else (void)p::unset_env("JAGE_BATCH");
    if (had) (void)p::set_env("JAGE_GAME_DATA_DIR", previous);
    else (void)p::unset_env("JAGE_GAME_DATA_DIR");
    JAGE_CHECK(s.ran && in_order(s, {"previous_notice", "input_handled", "splash_complete", "previous_notice_closed"}));
}

JAGE_TEST(startup, a_cold_first_input_cannot_spend_the_fade_under_the_cover) {
    using jage::player::splash_fade_start;
    constexpr std::int64_t origin = 1'000'000'000;
    constexpr std::int64_t poll = origin + 3'000'000'000;
    // no input yet: the fade stands at its first moment, a negative start would show the loading screen of a game that is ready
    JAGE_CHECK(splash_fade_start(1.0, -1, origin, 0, 2.5) == 2.5);
    JAGE_CHECK(splash_fade_start(1.0, poll, origin, 0, 3.5) == 3.0);
    JAGE_CHECK(splash_fade_start(4.0, poll, origin, 0, 4.5) == 4.0);
    JAGE_CHECK(splash_fade_start(-1.0, poll, origin, 0, 3.5) < 0);
    JAGE_CHECK(splash_fade_start(1.0, poll, origin, 60, 3.5) == 1.0);
    JAGE_CHECK(splash_fade_start(1.0, -1, origin, 60, 3.5) == 1.0);
}


JAGE_TEST(startup, a_bundle_started_through_launch_services_shows_its_window) {
    std::string app;
    if (!gui_session() || !p::get_env("JAGE_GUI_TEST_APP", app) || app.empty()) return;
    for (const auto* file : {"manifest.json", "manifest.sig", "player.json", "AppIcon.icns"})
        JAGE_CHECK(p::exists(p::join(p::join(app, "Contents/Resources"), file)));
    JAGE_CHECK(p::exists(p::join(app, "Contents/MacOS/JAGE Test Game")));
    const Start s = start("startup-bundle", true, "150", {}, app);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.report.find("splash") != nullptr && s.report.find("splash")->as_bool());
    JAGE_CHECK(in_order(s, {"first_game_frame", "input_handled", "splash_complete"}));
    check_window(s, "the bundle through LaunchServices");
}

#if defined(JAGE_TEST_SEND_QUIT)
// Bug: the quit of the Dock and a logout froze the player inside its event poll
JAGE_TEST(startup, a_quit_event_and_a_logout_end_the_running_game_with_exit_code_0) {
    if (!gui_session()) return;
    for (const char* reason : {"", "rlgo"}) {
        const std::string_view args[] = {"--size", "640x360"};
        p::Process game;
        JAGE_CHECK(game.start(p::ProgramClass::Engine, p::join(layout(), "jage-player"), args));
        p::sleep_ns(5'000'000'000);  // past the splash and the logos, into the game's frames
        JAGE_CHECK(game.running());
        JAGE_CHECK(jage_test_send_quit(game.pid(), reason) == 0);
        const std::int64_t sent = p::monotonic_ns();
        const int code = game.wait(5000);
        std::printf("    the player ended with %d after %lld ms (reason '%s')\n", code, static_cast<long long>((p::monotonic_ns() - sent) / 1'000'000), reason);
        if (code == -1) game.kill();
        JAGE_CHECK(code == 0);
    }
}
#endif

#if !defined(_WIN32)
// Bug: a start that failed in a window waited for a click on its box: with --frames for ever, and deaf to SIGTERM without them.
JAGE_TEST(startup, a_failed_start_in_a_window_ends_by_itself_or_at_a_signal) {
    if (!gui_session()) return;
    constexpr int kHangMs = 60'000;  // a box waits for ever: a hang guard, not a measure
    const std::pair<std::string, std::string> person[] = {{"CI", "0"}, {"JAGE_BATCH", "0"}, {"JAGE_TESTGAME_HOOK", "throw"}};  // under CI no box opens
    const auto ms_since = [](std::int64_t ns) { return static_cast<long long>((p::monotonic_ns() - ns) / 1'000'000); };
    for (const bool frames : {true, false}) {
        const std::string_view args[] = {"--size", "640x360", "--no-splash", "--frames", "600"};
        p::Process game;
        std::string said;
        const std::int64_t begun = p::monotonic_ns();
        JAGE_CHECK(game.start(p::ProgramClass::Engine, p::join(layout(), "jage-player"), std::span(args).first(frames ? 5 : 3), {}, true, person));
        while (said.find("the game did not start") == std::string::npos && p::monotonic_ns() - begun < std::int64_t{kHangMs} * 1'000'000 && game.read_stderr(said, 200)) {}
        const std::int64_t failed = p::monotonic_ns();
        JAGE_CHECK(said.find("JAGE_TESTGAME_HOOK=throw") != std::string::npos);
        if (!frames) {
            p::sleep_ns(2'000'000'000);  // the box opens after its text is logged
            JAGE_CHECK(game.running());  // a run somebody watches keeps its box until it is answered
            p::ask_process_to_end(game.pid());
        }
        const int code = game.wait(kHangMs);
        std::printf("    %s: exit %d, signal %d, %lld ms after the message\n", frames ? "--frames 600" : "a box open and SIGTERM 2 s later", code, game.term_signal(), ms_since(failed));
        if (code == -1) game.kill();
        JAGE_CHECK(code == 3);
    }
}
#endif

// Bug: a windowed player kept every presented drawable and its kernel shared event, one a frame, until the 65535 of the machine were used up
// and no process got a Metal device. The machine's count is every process's, so the bound leaves room for what else runs.
JAGE_TEST(startup, a_windowed_run_ends_with_the_shared_events_of_its_first_frame) {
    if (!gui_session()) return;
    constexpr std::int64_t kFrames = 3000;
    const Start s = start("startup-timeline", true, "3000", {});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find("played 3000 frames") != std::string::npos);
    const Value* timeline = s.report.find("timeline");
    JAGE_CHECK(timeline != nullptr);
    if (timeline == nullptr) return;
    const auto count = [&](std::string_view key) { const Value* v = timeline->find(key); return v != nullptr ? v->as_int() : std::int64_t{-1}; };
    const std::int64_t first = count("system_shared_events_first"), last = count("system_shared_events_last"), drawables = count("drawables_last");
    std::printf("%lld frames in a window: the machine's shared events from %lld to %lld, %lld drawables alive at the end\n", static_cast<long long>(kFrames), static_cast<long long>(first),
                static_cast<long long>(last), static_cast<long long>(drawables));
    JAGE_CHECK(first > 0 && last - first < kFrames / 4);
    JAGE_CHECK(drawables >= 0 && drawables <= 8);
}

JAGE_TEST(startup_threads, the_loading_screen_moves_while_the_loader_works) {
    // on the wall clock: the hook sleeps 3 s in its setup, so the load outlasts the 2 s of logos, and ends 10 play updates after play_started
    const Start s = start("startup-loading", false, {}, "slow-boot", {}, {}, true, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(in_order(s, {"first_frame_presented", "logos_done", "loading_screen_shown", "game_loaded", "first_game_frame", "splash_released", "ready", "splash_complete"}));
    // ready with the first hidden frame after one that built nothing; the UI's wait comes after the handover
    const Value* settle = s.report.find("splash_settle_frames");
    JAGE_CHECK(settle != nullptr && number(s, "hidden", "released_frame") == settle->as_double() + 1);
    JAGE_CHECK(ready_after_a_quiet_frame(s) && number(s, "hidden", "logos_frame") == 1);
    JAGE_CHECK(flag(s, "loading", "shown") && number(s, "loading", "frames") >= 20);
    // one phase: the logo holds with the calm status line under it, the engine's step words by default, and the words are in the report too
    JAGE_CHECK(number(s, "loading", "status_lines") >= 1 && engine_steps(s).find("Loading game") != std::string::npos);
    // the start holds a still logo by design: the pictures are counted by what is drawn (the line's filled pixels, the text), so a
    // stalled step stands still; the frames keep coming, which the count above pins, and the line never goes back (splash.loading, ease_progress)
    std::printf("loading screen: %.0f frames, the longest a picture stood %.1f ms (budget %.0f ms)\n", number(s, "loading", "frames"), number(s, "loading", "longest_still_ms"), kStillMs);
}

// Bug: on Windows' software adapter a start closed by itself when the splash first drew its loading line while the loader used that adapter.
JAGE_TEST(startup_threads, on_d3d12s_software_adapter_the_splash_shows_no_loading_line) {
#if defined(_WIN32)
    std::string before;
    const bool had = p::get_env("JAGE_D3D12_SOFTWARE", before);
    (void)p::set_env("JAGE_D3D12_SOFTWARE", "1");
#endif
    // the hook sleeps 3 s in its setup, so the load outlasts the 2 s of logos
    const Start s = start("startup-no-line", false, {}, "slow-boot", {}, {}, true, true);
#if defined(_WIN32)
    if (had) (void)p::set_env("JAGE_D3D12_SOFTWARE", before);
    else (void)p::unset_env("JAGE_D3D12_SOFTWARE");
#endif
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("the loading screen was up at %.1f ms, its line was drawn at %.1f ms (-1: never), the splash ended at %.1f ms\n", s.ms("loading_screen_shown"), s.ms("loading_line_drawn"), s.ms("splash_complete"));
    JAGE_CHECK(in_order(s, {"first_frame_presented", "logos_done", "loading_screen_shown", "game_loaded", "splash_complete"}));
#if defined(_WIN32)
    JAGE_CHECK(!s.has("loading_line_drawn"));
#else
    JAGE_CHECK(in_order(s, {"logos_done", "loading_line_drawn", "game_loaded"}));  // any other adapter draws it
#endif
}

// Bug: the start picture went in the frame that found the last program made, before any frame had drawn with it.
JAGE_TEST(startup_threads, the_start_picture_stays_for_a_frame_drawn_with_the_last_program) {
    const PrivateCache cache("startup-last-program-cache");
    // Two variants first drawn at updates 3 and 9, with a slow worker and no list of earlier requests.
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    (void)p::set_env("JAGE_PLAYER_SLOW_PROGRAM_MS", "800");
    const Start s = start("startup-last-program", false, {}, "late-build", {}, {"--no-prewarm"}, true, true);
    (void)p::unset_env("JAGE_PLAYER_SLOW_PROGRAM_MS");
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(ready_after_a_quiet_frame(s));
    JAGE_CHECK(number(s, "hidden", "program_held_ms") > 500 && number(s, "after_fade", "late_objects") == 0);
}

// A project turns the start's status line and thin line off: the logo holds alone, the words stay in the report.
JAGE_TEST(startup_threads, the_project_settings_turn_the_start_status_line_off) {
    const PrivateCache cache("startup-engine-status-cache");
    const jage::test::TempDir project_dir("startup-engine-status", false);
    const std::string project = p::normalize(project_dir.path());
    JAGE_CHECK(project_with_font(p::join(layout(), "content"), project));
    std::string text;
    Value doc;
    jage::core::json::ParseError error;
    const std::string file = p::join(project, "project.json");
    JAGE_CHECK(p::read_text(file, text) && jage::core::json::parse(text, doc, error));
    Value* settings = doc.find("settings");
    JAGE_CHECK(settings != nullptr);
    if (settings == nullptr) return;
    settings->set("splash", Value(jage::core::json::Object{{"start_status", Value(false)}, {"start_line", Value(false)}}));
    JAGE_CHECK(p::write_text(file, jage::core::json::write(doc)));
    const Start s = start("startup-engine-status", false, {}, "slow-boot", {}, {"--project", project}, true, true);
    (void)p::remove_directory(project);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(number(s, "loading", "status_lines") == 0 && engine_steps(s).find("Loading game") != std::string::npos);
}

JAGE_TEST(startup, a_game_holds_the_splash_until_it_lets_go_or_its_time_is_up) {
    // the test game's hook holds the splash while it boots and releases it at step 300, after the logos; meanwhile it sets the bar and the status line
    const Start held = start("startup-hold", false, "340", "splash-hold-long");
    JAGE_CHECK(held.ran);
    if (held.ran) {
        const std::int64_t frames = held.report.find("splash_held_frames") != nullptr ? held.report.find("splash_held_frames")->as_int() : -1;
        JAGE_CHECK(frames >= 298 && frames <= 301);
        JAGE_CHECK(in_order(held, {"first_frame_presented", "loading_screen_shown", "ready", "splash_complete"}) && in_order(held, {"game_loaded", "ready"}));
        JAGE_CHECK(in_order(held, {"first_game_frame", "splash_fade_started", "splash_complete"}));
        JAGE_CHECK(held.output.find("held the splash") == std::string::npos);
        JAGE_CHECK(held.output.find("testgame loading: shown True progress 0.50 status Building the world") != std::string::npos);
        JAGE_CHECK(flag(held, "loading", "shown"));  // a held start is a still logo with its lines, no moving picture
        // the game's own status draws over the engine's words
        JAGE_CHECK(number(held, "loading", "status_lines") >= 1);
    }
    // a hold of 0.25 s that the game never ends: 15 frames at 60 Hz, then the log says so and the splash fades when the logos ran out
    const Start timed = start("startup-timeout", false, "200", "splash-timeout");
    JAGE_CHECK(timed.ran);
    if (timed.ran) {
        const std::int64_t frames = timed.report.find("splash_held_frames") != nullptr ? timed.report.find("splash_held_frames")->as_int() : -1;
        JAGE_CHECK(frames >= 14 && frames <= 16);
        JAGE_CHECK(in_order(timed, {"first_game_frame", "splash_fade_started", "splash_complete"}));
        JAGE_CHECK(timed.output.find("held the splash for 0.25") != std::string::npos);
    }
}

// A window built on a held frame at step 11 and the hold released at step 12: the release waits for the window's text by wall time,
// so the first frame of play draws every text whole even when the face read outlasts ten held frames (wall clock, no splash).
JAGE_TEST(startup_threads, a_window_built_at_step_11_and_released_at_step_12_is_whole_in_the_first_frame_of_play) {
    const PrivateCache cache("startup-window-held-cache");
    // a start waits for its programs before its texts: the first makes them all, the second waits for none and has no glyph list, which would bring the window's glyphs ahead
    (void)p::set_env("JAGE_PLAYER_PROGRAM_HOLD_MS", "60000");
    const Start before = start("startup-window-held-before", false, "1000000", "ui-window-held", {}, {}, false, true);
    (void)p::set_env("JAGE_PLAYER_PROGRAM_HOLD_MS", "0");
    JAGE_CHECK(before.ran && remove_glyph_lists(cache.dir) == 1);
    (void)p::set_env("JAGE_PLAYER_DELAY_UI_FACE_READ_MS", "100");  // a cold face read: longer than ten held frames, inside the cap with the two reads in a row
    const Start s = start("startup-window-held", false, "1000000", "ui-window-held", {}, {"--frame-summary"}, false, true);
    (void)p::unset_env("JAGE_PLAYER_DELAY_UI_FACE_READ_MS");
    (void)p::unset_env("JAGE_PLAYER_PROGRAM_HOLD_MS");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("the start before waited %.1f ms for programs\n", number(before, "hold", "program_held_ms"));
    std::printf("a window of 40 texts built at step 11, released at step 12, face reads 100 ms late, %.0f job workers: %.0f loading frames, %.1f ms of them waiting for programs, %.0f frames and %.1f ms waiting for its text, play from frame %.0f; "
                "the first shown frame %.0f with %.0f texts, %.0f waiting; frames of play with a text waiting %.0f; faces on jobs %.0f, glyphs on jobs %.0f, page bands %.0f\n",
                s.report.find("job_workers") != nullptr ? s.report.find("job_workers")->as_double() : -1.0, number(s, "hold", "frames"), number(s, "hold", "program_held_ms"), number(s, "hold", "glyph_held_frames"), number(s, "hold", "glyph_held_ms"), number(s, "hold", "released_frame"), number(s, "first_shown", "frame"),
                number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "play", "text_wait_frames"), number(s, "glyphs", "faces_on_jobs"), number(s, "glyphs", "on_jobs"),
                number(s, "glyphs", "page_bands"));
    if (const std::size_t at = s.output.find("the game held its start for "); at != std::string::npos)
        std::printf("the hold timed out: %s\n", s.output.substr(at, s.output.find('\n', at) - at).c_str());
    JAGE_CHECK(s.output.find("testgame window of 40 texts built at step ") != std::string::npos && s.output.find(" hidden True") != std::string::npos);
    JAGE_CHECK(s.output.find("testgame hold released at step ") != std::string::npos);
    // waited for the late read, and released by the rule before the cap: no glyph pending, no text drawn waiting, no Warning at the cap
    JAGE_CHECK(number(s, "hold", "program_held_ms") == 0 && number(s, "hold", "glyph_held_ms") > 50);
    JAGE_CHECK(number(s, "hold", "glyphs_pending_at_release") == 0 && number(s, "hold", "texts_waiting_at_release") == 0 && s.output.find("held for them") == std::string::npos);
    JAGE_CHECK(!flag(s, "hold", "timed_out") && number(s, "hold", "frames") >= 2 && number(s, "hold", "released_frame") == number(s, "hold", "frames") + 1);
    JAGE_CHECK(number(s, "first_shown", "frame") == number(s, "hold", "released_frame") && number(s, "first_shown", "texts") >= 40);
    JAGE_CHECK(number(s, "first_shown", "texts_waiting") == 0 && number(s, "play", "text_wait_frames") == 0);
    JAGE_CHECK(number(s, "glyphs", "faces_on_jobs") + number(s, "glyphs", "on_jobs") > 0);  // the window's text was made on the held frames, on jobs
}

// Application.HoldSplash without a splash holds the start; its frames are loading frames, not play and not in the frame summary.
JAGE_TEST(startup, a_hold_without_the_splash_runs_loading_frames_until_its_release_or_its_time) {
    // the hook holds while the game boots and releases at step 60; no splash at a fixed 60 Hz
    const Start held = start("startup-hold-plain", false, "240", "splash-hold", {}, {"--frame-summary"}, false);
    JAGE_CHECK(held.ran);
    if (held.ran) {
        const double frames = number(held, "hold", "frames"), released = number(held, "hold", "released_frame"), play = number(held, "play", "frames");
        std::size_t counted = 0, warmup = 0;
        const std::size_t at = held.output.find("frame times: ");
        if (at != std::string::npos) (void)std::sscanf(held.output.c_str() + at, "frame times: %zu frames after %zu", &counted, &warmup);
        std::printf("hold without a splash: %.0f loading frames, play from frame %.0f, %.0f frames of play, the frame summary %zu + %zu warm-up frames of 240\n", frames, released, play, counted, warmup);
        JAGE_CHECK(!flag(held, "hold", "timed_out") && frames >= 59 && frames <= 62 && released == frames + 1);
        JAGE_CHECK(play > 0 && play <= 240 - frames && counted + warmup == static_cast<std::size_t>(240 - frames));
        JAGE_CHECK(held.output.find("testgame hidden True at step 1\n") != std::string::npos && held.output.find("held its start") == std::string::npos);
        // the game's update after the release frame is the first that is not hidden
        JAGE_CHECK(held.output.find("testgame hidden False at step " + std::to_string(static_cast<long long>(released) + 1) + "\n") != std::string::npos);
    }
    // a hold of 0.25 s the game never ends: 15 frames at 60 Hz, then one Warning names the missing release and play begins
    const Start timed = start("startup-hold-plain-timeout", false, "200", "splash-timeout", {}, {}, false);
    JAGE_CHECK(timed.ran);
    if (timed.ran) {
        std::printf("hold without a splash, timed out: %.0f loading frames, play from frame %.0f, %zu warnings\n", number(timed, "hold", "frames"), number(timed, "hold", "released_frame"),
                    occurrences(timed.output, "without Application.ReleaseSplash: play begins now"));
        JAGE_CHECK(flag(timed, "hold", "timed_out") && number(timed, "hold", "frames") >= 14 && number(timed, "hold", "frames") <= 16);
        JAGE_CHECK(occurrences(timed.output, "without Application.ReleaseSplash: play begins now") == 1 && timed.output.find("the game held its start for 0.25") != std::string::npos);
        JAGE_CHECK(number(timed, "play", "frames") > 0);
    }
}

JAGE_TEST(startup, the_next_start_makes_the_pipelines_of_the_last_before_its_first_frame) {
    // a start writes what it made by the end of the second after its fade; the next one's loader makes what its own start did not make
    const PrivateCache cache("startup-list-cache");  // an empty user cache: no list or shader of an earlier case
    const PrivateProject project("startup-list-project");  // no derivation of an earlier case or test
    JAGE_CHECK(project.ok);
    if (!project.ok) return;
    const Start first = start("startup-list-a", false, "240", {}, {}, {"--project", project.dir});
    const Start second = start("startup-list-b", false, "240", {}, {}, {"--project", project.dir, "--prewarm"});  // on a device that draws in software too
    JAGE_CHECK(first.ran && second.ran);
    if (!first.ran || !second.ran) return;
    const Start slow = start("startup-list-beside", false, "240", "slow-boot", {}, {"--project", project.dir, "--prewarm"});
    std::printf("device %.1f ms, first listed pipeline %.1f ms, scenes %.1f ms, assets %.1f ms\n", slow.ms("device_created"), slow.ms("first_listed_pipeline"), slow.ms("scenes_booted"), slow.ms("assets_bound"));
    JAGE_CHECK(slow.ran && !first.has("first_listed_pipeline") && in_order(slow, {"device_created", "first_listed_pipeline", "scenes_booted", "assets_bound", "game_loaded"}));
    JAGE_CHECK(number(slow, "shaders", "replay_lanes") >= 1 && !flag(slow, "shaders", "replay_in_play"));
    std::printf("pipeline list: %.0f listed, %.0f made by boot, %.0f made by replay, %.0f not made\n", number(second, "loading", "listed_pipelines"),
                number(second, "loading", "skipped_pipelines"), number(second, "loading", "replayed_pipelines"), number(second, "loading", "unmade_pipelines"));
    JAGE_CHECK(number(second, "loading", "listed_pipelines") >= 10 && number(second, "loading", "skipped_pipelines") > 0 && number(second, "loading", "replayed_pipelines") > 0 &&
               number(second, "loading", "replayed_pipelines") + number(second, "loading", "skipped_pipelines") + number(second, "loading", "unmade_pipelines") == number(second, "loading", "listed_pipelines"));
    // the splash's composite, whose shaders no replay reads, is made by the start
    JAGE_CHECK(number(second, "loading", "unmade_pipelines") == 0);
    JAGE_CHECK(number(second, "after_fade", "late_objects") == 0);
    // what the start made until its first frame, and how long it took; a laid-out player compiles its Metal source as a development run does
    std::printf("shader objects: %.0f from source, %.0f from libraries in %.1f ms; %.0f pipelines in %.1f ms, the list's replay %.1f ms\n", number(second, "shaders", "from_source"), number(second, "shaders", "from_library"),
                number(second, "shaders", "shader_ms"), number(second, "shaders", "pipelines"), number(second, "shaders", "pipeline_ms"), number(second, "shaders", "replay_ms"));
    JAGE_CHECK(number(second, "shaders", "shader_ms") >= 0 && number(second, "shaders", "pipelines") >= number(second, "loading", "replayed_pipelines") && number(second, "shaders", "replay_ms") >= 0);
    const Value* backend = second.report.find("backend");
    if (backend != nullptr && backend->as_string() == "metal") JAGE_CHECK(number(second, "shaders", "from_source") > 0 && number(second, "shaders", "from_library") == 0);
}

// The per-user list takes the glyphs a start drew that no page set held; the next start reads them.
JAGE_TEST(startup, the_glyphs_a_start_drew_are_in_its_list_and_the_next_start_reads_them) {
    const PrivateCache cache("startup-glyphs-cache");
    const PrivateProject project("startup-glyphs-project");
    JAGE_CHECK(project.ok);
    if (!project.ok) return;
    // the hook's text in play has three glyphs no page set holds: the fixed clock rasterises them on demand
    (void)p::set_env("JAGE_TESTGAME_PLAY_TEXT", "\xE9\xBC\xAF\xE9\xBC\xB7\xE9\xBC\xB9");
    const Start first = start("startup-glyphs-a", false, "400", "upload-in-play", {}, {"--project", project.dir});
    (void)p::unset_env("JAGE_TESTGAME_PLAY_TEXT");
    const Start second = start("startup-glyphs-b", false, "120", {}, {}, {"--project", project.dir});
    JAGE_CHECK(first.ran && second.ran);
    if (!first.ran || !second.ran) return;
    std::printf("glyph list: %.0f glyphs drawn, %.0f of them from no page set; the next start read %.0f records of start %.0f, the first read start %.0f\n", number(first, "loading", "glyphs_drawn"),
                number(first, "loading", "glyphs_on_demand"), number(second, "loading", "glyph_user_records"), number(second, "loading", "glyph_user_start"), number(first, "loading", "glyph_user_start"));
    JAGE_CHECK(number(first, "loading", "glyphs_on_demand") >= 3 && number(first, "loading", "glyphs_on_demand") < number(first, "loading", "glyphs_drawn"));
    JAGE_CHECK(number(first, "loading", "glyph_user_start") == 0 && number(second, "loading", "glyph_user_start") == 1 && number(second, "loading", "glyph_user_records") == number(first, "loading", "glyphs_on_demand"));
}

JAGE_TEST(startup, a_scene_load_with_the_loading_screen_at_the_start_holds_the_splash) {
    // the test game's hook loads a scene with the loading screen in its first update: the splash stays until the load ended
    const Start s = start("startup-boot-screen", false, "240", "boot-screen");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const Value* held = s.report.find("splash_held_frames");
    JAGE_CHECK(held != nullptr && held->as_int() >= 1);
    // and it fades once: the loading screen does not come back over the frames for that load
    JAGE_CHECK(in_order(s, {"first_game_frame", "ready", "splash_complete"}) && number(s, "loading", "play_frames") == 0);
}

JAGE_TEST(startup, scripts_see_both_edges_of_each_cover_on_the_requested_frame) {
    const Start s = start("cover-frames", false, "4", "cover-frames", {}, {"--no-splash", "--cover", "0:1", "--loading-screen", "2:3"}, false);
    JAGE_CHECK(s.ran);
    for (const char* line : {"cover frame 0 hidden True", "cover frame 1 hidden False", "cover frame 2 hidden True", "cover frame 3 hidden False"})
        JAGE_CHECK(s.output.find(line) != std::string::npos);
}

JAGE_TEST(startup, a_second_screen_never_reveals_more_of_the_scene) {
    constexpr double last = 0.25;
    double previous = last;
    for (int frame = 0; frame <= 18; ++frame) {
        const double weight = jage::player::cover_scene_weight(last, (frame / 60.0) / 0.3);
        JAGE_CHECK(weight >= 0.0 && weight <= previous && (frame != 0 || weight == last));
        previous = weight;
    }
    JAGE_CHECK(previous == 0.0);
}

JAGE_TEST(startup, in_play_a_screen_and_an_own_cover_release_independently_and_expire_once) {
    const Start s = start("play-covers", false, "480", "play-covers", {}, {"--loading-screen", "360:390", "--cover", "420:450"});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    for (const char* line : {"cover step 210 hidden True shown True", "cover bar True Binding", "cover step 226 hidden True",
                             "cover step 235 hidden True shown False", "cover step 237 hidden True shown True",
                             "cover step 265 hidden True shown False", "cover reset True", "cover step 271 hidden False shown False",
                             "cover step 300 hidden True", "cover step 340 hidden False shown False", "cover step 375 hidden True shown True",
                             "cover step 430 hidden True shown False", "cover step 465 hidden False shown False"})
        JAGE_CHECK(s.output.find(line) != std::string::npos);
    for (const char* warning : {"timed out without Application.HideLoadingScreen", "timed out without Application.EndCover"}) {
        const auto first = s.output.find(warning);
        JAGE_CHECK(first != std::string::npos && first == s.output.rfind(warning));
    }
}

JAGE_TEST(startup, a_scene_load_in_play_brings_the_loading_screen_back) {
    // the test game's hook loads a scene at step 200, after the start's fade, with the loading screen: over the frames in 0.3 s, out again in 0.5 s
    const Start s = start("startup-scene", false, "300", "scene-screen");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find("testgame scene screen: shown True") != std::string::npos);
    JAGE_CHECK(s.output.find("testgame scene screen: gone, progress -1.00") != std::string::npos);
    JAGE_CHECK(number(s, "loading", "play_frames") >= 48 && number(s, "loading", "static_frames") == 0);
}

JAGE_TEST(startup, a_loading_screen_in_play_stays_until_the_environment_its_load_brought_is_shown) {
    // the hook of the test before, and the update that finds the load done changes the ambient light: the bake of that change is spread over frames
    const Start s = start("startup-scene-sky", false, "300", "scene-screen-sky");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find("testgame scene screen: environment changed at step") != std::string::npos);
    std::printf("environment behind the screen: %.0f frames held for it, %.0f bake(s) in %.0f frames of play\n", number(s, "play", "screen_environment_held_frames"),
                number(s, "play", "environment_bakes"), number(s, "play", "environment_bake_frames"));
    // the screen stays for the bake's frames and the frames in flight after them, and goes with the first frame that shades with the change
    JAGE_CHECK(number(s, "play", "environment_bakes") == 1 && number(s, "play", "screen_environment_held_frames") >= number(s, "play", "environment_bake_frames"));
    JAGE_CHECK(s.output.find("the loading screen goes with the environment") == std::string::npos);
}

// Acceptance (manual 26): a game whose air changes every frame holds no loading screen to its cap, and a fixed-rate run shows each air at
// the same frame whatever its workers did: the screen's frames and the last picture are those of a run with other workers.
JAGE_TEST(startup, an_air_that_changes_every_frame_holds_no_loading_screen_and_shows_at_the_same_frames) {
    const jage::test::TempDir pictures("startup-scene-air-pictures");
    double held[2] = {};
    std::vector<std::uint8_t> last[2];
    for (const int run : {0, 1}) {
        const std::string picture = pictures.child(run == 0 ? "one.png" : "four.png");
        const Start s = start("startup-scene-air", false, "300", "scene-screen-air", {}, {"--jobs", run == 0 ? "1" : "4", "--screenshot", picture});
        JAGE_CHECK(s.ran);
        if (!s.ran) return;
        held[run] = number(s, "play", "screen_environment_held_frames");
        JAGE_CHECK(s.output.find("testgame scene screen: gone") != std::string::npos);
        JAGE_CHECK(s.output.find("the loading screen goes with the environment") == std::string::npos);
        JAGE_CHECK(p::read_file(picture, last[run]) && !last[run].empty());
    }
    std::printf("an air that changes every frame: %.0f and %.0f frames held for the screen's, with one worker and four; the last pictures %s\n", held[0], held[1], last[0] == last[1] ? "equal" : "differ");
    JAGE_CHECK(held[0] > 0 && held[0] == held[1]);
    JAGE_CHECK(last[0] == last[1]);
}

JAGE_TEST(startup, the_loading_screen_recipe_switches_scenes_behind_the_screen) {
    // the test game's hook at step 200: a camera kept, Arena prepared and held under the screen, activated, made active, Main unloaded
    const Start s = start("startup-scene-flow", false, "300", "scene-flow");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::size_t at = 0;
    for (const char* line : {"kept True", "ready True progress 0.90 in False", "event loaded Arena Additive", "event active Main -> Arena", "event unloaded Main",
                             "done active Arena, Main loaded False, camera True, unload progress 1.00"}) {
        const std::size_t found = s.output.find(std::string("testgame scene flow: ") + line, at);
        std::printf("scene flow: %s %s\n", line, found != std::string::npos ? "seen" : "missing");
        JAGE_CHECK(found != std::string::npos);
        if (found != std::string::npos) at = found;
    }
    JAGE_CHECK(number(s, "loading", "play_frames") >= 1);
}

JAGE_TEST(startup, a_game_that_needs_60_frames_under_the_splash_is_ready_when_the_logos_end) {
    // the hold ends 60 hidden frames after the load, inside the logos a fixed-rate splash starts with the load
    const Start s = start("startup-hidden", false, "240", "splash-hold");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const double hidden = number(s, "hidden", "frames"), released = number(s, "hidden", "released_frame"), logos = number(s, "hidden", "logos_frame");
    std::printf("hidden frames %.0f, released at frame %.0f, the logos out at frame %.0f\n", hidden, released, logos);
    JAGE_CHECK(released >= 59 && released <= 62 && hidden == released && logos == released + 1);
    JAGE_CHECK(in_order(s, {"game_loaded", "first_game_frame", "splash_released", "logos_done", "ready", "splash_complete"}));
    // the game saw its frames hidden from its first update to the fade's start (one step a frame, the fade's at released + 1), and its audio paused all along
    JAGE_CHECK(s.output.find("testgame hidden True at step 1\n") != std::string::npos);
    const std::string shown = "testgame hidden False at step " + std::to_string(static_cast<long long>(released) + 1) + "\n";
    JAGE_CHECK(s.output.find(shown) != std::string::npos);
    JAGE_CHECK(flag(s, "hidden", "audio_paused"));
    JAGE_CHECK(!flag(s, "loading", "shown"));
}

JAGE_TEST(startup, no_key_of_the_window_system_reaches_the_hidden_frames) {
    // the hook holds the splash for 100 frames: a key the window system sends at frame 5 is the splash's, one at frame 260 the game's
    const ScriptFile script_file = input_script("startup-hidden-input", {step(5, "system-key", "W"), step(260, "system-key", "W")});
    const std::string& script = script_file.path;
    const Start s = start("startup-hidden-input", false, "300", "hidden-input", {}, {"--input", script});
    (void)p::remove_file(script);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(number(s, "hidden", "frames") >= 100);
    JAGE_CHECK(s.output.find("testgame key W while hidden True") == std::string::npos);
    JAGE_CHECK(s.output.find("testgame key W while hidden False at step 260") != std::string::npos);
}

JAGE_TEST(startup, a_fixed_rate_scripted_run_is_the_same_with_and_without_the_splash) {
    // the hidden frames are the game's frames 1 to n: an injected key and the world at frame 150 do not depend on the logos
    std::string dumps[2];
    for (int i = 0; i < 2; ++i) {
        const std::string tag = i == 0 ? "startup-trace-plain" : "startup-trace-splash";
        const jage::test::TempDir dump_tmp_3(tag);
        const std::string dump = dump_tmp_3.child("world.jsonl");
        const ScriptFile script_file = input_script(tag, {step(10, "key", "W"), step(40, "down", "Space"), step(90, "up", "Space"), step(150, "dump", dump)});
        const std::string& script = script_file.path;
        const Start s = start(tag, false, "150", {}, {}, {"--input", script}, i == 1);
        (void)p::remove_file(script);
        JAGE_CHECK(s.ran && (i == 0 || number(s, "hidden", "frames") > 0));
        JAGE_CHECK(p::read_text(dump, dumps[i]) && !dumps[i].empty());
        JAGE_CHECK(dumps[i].find("camera_triangles_asked") != std::string::npos && dumps[i].find("shadow_triangles_drawn") != std::string::npos);
        (void)p::remove_file(dump);
    }
    JAGE_CHECK(dumps[0] == dumps[1]);
}

JAGE_TEST(startup_threads, the_loading_screen_moves_while_a_hidden_frame_runs_long) {
    // on the wall clock: the hook holds the splash for 3.5 s of frames, one of them a quarter second long every half second, so
    // the loading screen is up after the logos while the game's frames stall; the splash's own thread presents it meanwhile
    const Start s = start("startup-slow-frames", false, {}, "slow-frames", {}, {}, true, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(in_order(s, {"logos_done", "loading_screen_shown", "splash_released", "ready"}) && flag(s, "loading", "shown"));
    JAGE_CHECK(s.output.find("testgame slow frames: ") != std::string::npos);
    // the splash presents at least two pictures while one 250 ms game frame runs
    const double under = number(s, "hidden", "frames") - number(s, "hidden", "logos_frame") + 1;
    std::printf("loading screen under long hidden frames: %.0f pictures over %.0f game frames, %.0f in the longest (%.0f ms), the longest a picture stood %.1f ms\n", number(s, "loading", "frames"), under,
                number(s, "hidden", "longest_frame_pictures"), number(s, "hidden", "longest_frame_ms"), number(s, "loading", "longest_still_ms"));
    JAGE_CHECK(under >= 7 && number(s, "hidden", "longest_frame_pictures") >= 2);
    // the hook's long frames are in the report, and no warning that --fail-on ends a run for names one
    std::printf("frames of the start that stood: %.0f\n", number(s, "stood", "frames"));
    JAGE_CHECK(number(s, "stood", "frames") > 0);
    JAGE_CHECK(s.output.find("[warning] startup: frame ") == std::string::npos);
}

JAGE_TEST(startup, a_failed_handover_ends_the_start_with_its_reason) {
    // the window's swapchain on the game's device fails to open (injected): the start fails as a start does, with its message and code
    (void)p::set_env("JAGE_PLAYER_FAIL_HANDOVER", "1");
    const Start s = start("startup-handover-failure", false, "240", {}, {}, {}, true, false, 3);
    (void)p::unset_env("JAGE_PLAYER_FAIL_HANDOVER");
    JAGE_CHECK(s.ran && s.exit_code == 3);
    JAGE_CHECK(s.output.find("the game did not start") != std::string::npos && s.output.find("JAGE_PLAYER_FAIL_HANDOVER") != std::string::npos);
    JAGE_CHECK(!s.has("ready") && s.has("run_ended"));
}

// The GPU removed under the running game (D3D12, injected at a submit): the run stops through the fatal exit with the reason, never a crash.
JAGE_TEST(startup, a_lost_graphics_device_ends_the_run_with_its_reason) {
#if defined(_WIN32)
    (void)p::set_env("JAGE_D3D12_REMOVE_AT_SUBMIT", "60");
    const Start s = start("startup-device-lost", false, "600", {}, {}, {}, true, false, 3);
    (void)p::unset_env("JAGE_D3D12_REMOVE_AT_SUBMIT");
    std::printf("device lost: exit code %d, %s\n", s.exit_code, s.output.find("stopped: the graphics device was lost") != std::string::npos ? "fatal stop" : "no fatal stop");
    JAGE_CHECK(s.ran && s.exit_code == 3);
    JAGE_CHECK(s.output.find("stopped: the graphics device was lost") != std::string::npos && s.output.find("DXGI_ERROR_") != std::string::npos);
    JAGE_CHECK(s.has("run_ended"));
#elif defined(__APPLE__)
    // one hang pauses the run, a second one right after it ends the run; without the splash, whose device is another one
    (void)p::set_env("JAGE_METAL_HANG_AT_SUBMIT", "60");
    const Start once = start("startup-gpu-pause", false, "600", {}, {}, {}, false);
    (void)p::set_env("JAGE_METAL_HANG_AT_SUBMIT", "60,61");
    const Start twice = start("startup-device-lost", false, "20000", {}, {}, {}, false, false, 3);
    (void)p::unset_env("JAGE_METAL_HANG_AT_SUBMIT");
    const auto line = [](const Start& s, std::string_view text) {
        const std::size_t at = s.output.find(text);
        return at == std::string::npos ? std::string("no ") + std::string(text) : s.output.substr(at, s.output.find('\n', at) - at);
    };
    std::printf("one hang: exit code %d, %s\ntwo hangs: exit code %d, %s\n", once.exit_code, line(once, "the graphics card stopped answering once").c_str(), twice.exit_code,
                line(twice, "the graphics card stopped answering 2 times in a row").c_str());
    JAGE_CHECK(once.ran && once.exit_code == 0 && once.output.find("the graphics card stopped answering once, drawing waited ") != std::string::npos);
    JAGE_CHECK(once.output.find("the graphics card answers again at ") != std::string::npos && once.output.find("stopped: the graphics device was lost") == std::string::npos);
    JAGE_CHECK(twice.ran && twice.exit_code == 3 && twice.output.find("stopped: the graphics device was lost") != std::string::npos);
    JAGE_CHECK(twice.output.find("the graphics card stopped answering 2 times in a row with ") != std::string::npos && twice.has("run_ended"));
#else
    std::printf("    D3D12 and Metal only: skipped\n");
#endif
}

// offscreen everywhere, and in the GUI session also in a real window: the splash's thread presents to it and gives it up
JAGE_TEST(startup_threads, the_splash_thread_presents_the_logos_and_hands_the_window_over) {
    for (const bool window : {false, true}) {
        if (window && !gui_session()) continue;
        const Start s = start(window ? "startup-handover-window" : "startup-handover", window, window ? "600" : "240", "splash-hold");
        JAGE_CHECK(s.ran);
        if (!s.ran) continue;
        JAGE_CHECK(in_order(s, {"first_frame_presented", "game_loaded", "first_game_frame", "splash_released", "ready", "splash_complete", "run_ended"}));
        JAGE_CHECK(in_order(s, {"logos_done", "ready"}) && number(s, "hidden", "splash_pictures") >= 1);
        if (window) check_window(s, "the handover in a window");
    }
}

JAGE_TEST(startup, a_resize_during_the_logos_reaches_the_splash_and_the_game) {
    // the hook holds the splash for 60 frames; the window becomes 800 x 450 points at frame 5, while the splash's thread presents
    const jage::test::TempDir script_tmp_4("startup-resize");
    const std::string script = script_tmp_4.child("input.json");
    (void)p::write_text(script, "[{\"frame\": 5, \"resize\": [800, 450]}]");
    for (const bool window : {false, true}) {
        if (window && !gui_session()) continue;
        const Start s = start(window ? "startup-resize-window" : "startup-resize", window, window ? "600" : "240", "splash-hold", {}, {"--input", script});
        JAGE_CHECK(s.ran);
        if (!s.ran) continue;
        std::printf("resize during the logos: %.0f splash resizes, frame %.0f x %.0f\n", number(s, "hidden", "splash_resizes"), number(s, "frame", "width"), number(s, "frame", "height"));
        JAGE_CHECK(number(s, "hidden", "splash_resizes") >= 1 && in_order(s, {"splash_released", "ready", "splash_complete"}));
        // a window's frame has its pixels per point, an offscreen one one
        JAGE_CHECK(window ? number(s, "frame", "width") >= 800 : number(s, "frame", "width") == 800 && number(s, "frame", "height") == 450);
    }
    (void)p::remove_file(script);
}

JAGE_TEST(startup, a_close_during_the_logos_ends_the_run) {
    // the hook holds the splash for 100 frames: the window closes at frame 10, under the logos; the run ends at once, no fade
    const jage::test::TempDir script_tmp_5("startup-close");
    const std::string script = script_tmp_5.child("input.json");
    (void)p::write_text(script, "[{\"frame\": 10, \"close\": true}]");
    for (const bool window : {false, true}) {
        if (window && !gui_session()) continue;
        const Start s = start(window ? "startup-close-window" : "startup-close", window, "300", "hidden-input", {}, {"--input", script});
        JAGE_CHECK(s.ran && s.exit_code == 0);
        if (!s.ran) continue;
        JAGE_CHECK(in_order(s, {"game_loaded", "first_game_frame", "run_ended"}) && !s.has("ready") && number(s, "hidden", "frames") <= 10);
    }
    (void)p::remove_file(script);
}

JAGE_TEST(startup, the_game_is_ready_after_its_first_updates_have_run_hidden) {
    // at 240 Hz over a 60 Hz simulation three of four hidden frames run no step; new Lit variants at the 3rd and 9th update
    const Start s = start("startup-late-build", false, "600", "late-build", {}, {"--fixed-hz", "240"}, true, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("late-build: ready at hidden frame %.0f, %.0f objects built from the fade on\n", number(s, "hidden", "released_frame"), number(s, "after_fade", "late_objects"));
    JAGE_CHECK(number(s, "hidden", "released_frame") > 36 && number(s, "hidden", "built_before_ready") == 0);
    const Value* fade = s.report.find("after_fade");
    const Value* late = fade != nullptr ? fade->find("late") : nullptr;
    JAGE_CHECK(number(s, "after_fade", "late_objects") == 0 && late != nullptr && late->as_array().empty());
}

JAGE_TEST(startup, two_hundred_streamed_meshes_warn_once_by_kind_unless_declared) {
    for (const bool declared : {false, true}) {
        const PrivateProject project("stream-project");
        JAGE_CHECK(project.ok);
        if (!project.ok) return;
        if (declared) {
            const std::string file = p::join(project.dir, "project.json");
            std::string text;
            Value doc;
            jage::core::json::ParseError error;
            JAGE_CHECK(p::read_text(file, text) && jage::core::json::parse(text, doc, error));
            Value* settings = doc.find("settings");
            JAGE_CHECK(settings != nullptr);
            if (!settings) return;
            if (!settings->find("player")) settings->set("player", Value(jage::core::json::Object{}));
            settings->find("player")->set("intended_streaming", Value(jage::core::json::Array{Value("mesh upload")}));
            JAGE_CHECK(p::write_text(file, jage::core::json::write(doc)));
        }
        const jage::test::TempDir game("stream-data");
        std::string previous;
        const bool had = p::get_env("JAGE_GAME_DATA_DIR", previous);
        JAGE_CHECK(p::set_env("JAGE_GAME_DATA_DIR", p::normalize(game.path())));
        const Start s = start("startup-stream", false, "420", "stream-meshes", {}, {"--project", project.dir});
        if (had) (void)p::set_env("JAGE_GAME_DATA_DIR", previous);
        else (void)p::unset_env("JAGE_GAME_DATA_DIR");
        JAGE_CHECK(s.ran && s.output.find("streamed 200 meshes") != std::string::npos);
        const Value* fade = s.report.find("after_fade");
        const auto meshes = [fade](std::string_view key) {
            const Value* counts = fade ? fade->find(key) : nullptr;
            const Value* v = counts ? counts->find("mesh upload") : nullptr;
            return v ? v->as_double() : 0.0;
        };
        const double count = meshes(declared ? "intended" : "late_counts");
        JAGE_CHECK(count >= 50 && count < 200 && meshes(declared ? "late_counts" : "intended") == 0);
        std::string log;
        const std::string data = p::join(game.path(), "data");
        std::vector<p::FileInfo> products;
        JAGE_CHECK(p::list_directory(data, products));
        for (const auto& entry : products)
            if (entry.directory && p::read_text(p::join(p::join(data, entry.name), "client/player.log"), log)) break;
        JAGE_CHECK(!log.empty());
        int details = 0, summaries = 0;
        for (std::size_t at = 0; at < log.size();) {
            const std::size_t end = log.find('\n', at);
            const auto line = std::string_view(log).substr(at, end - at);
            if (line.starts_with("[warning] startup: built after the fade began, frame ") && line.find(": mesh upload ") != std::string_view::npos) ++details;
            if (line.starts_with("[warning] startup: late builds by kind") && line.find("mesh upload=") != std::string_view::npos) ++summaries;
            if (end == std::string::npos) break;
            at = end + 1;
        }
        JAGE_CHECK(details == (declared ? 0 : 1) && summaries == details);
    }
}

JAGE_TEST(startup, what_the_frames_after_the_fade_build_is_named_with_what_asked_for_it) {
    // the hook draws a new Lit variant in its first update that is not hidden: its shaders and pipeline come in the fade (made cold:
    // the last start's list would make them ahead)
    const jage::test::TempDir logs("startup-shown-log");
    const std::string path = logs.child("player.log");
    const Start s = start("startup-shown-build", false, "240", "shown-build", {}, {"--no-prewarm", "--log", path});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const Value* fade = s.report.find("after_fade");
    const Value* late = fade != nullptr ? fade->find("late") : nullptr;
    JAGE_CHECK(late != nullptr && late->type() == jage::core::json::Type::Array);
    if (late == nullptr || late->type() != jage::core::json::Type::Array) return;
    double compiled = 0;
    bool shader = false, pipeline = false, ordered = true;
    double last = number(s, "after_fade", "late_first_frame");
    for (const Value& o : late->as_array()) {
        const std::string kind = o.find("kind") != nullptr ? o.find("kind")->as_string() : std::string();
        const std::string name = o.find("name") != nullptr ? o.find("name")->as_string() : std::string();
        const std::string cause = o.find("cause") != nullptr ? o.find("cause")->as_string() : std::string();
        const Value* keys = o.find("keys");
        const double frame = o.find("frame") != nullptr ? o.find("frame")->as_double() : -1;
        ordered = ordered && frame >= last;
        last = frame;
        std::printf("late: frame %.0f %s %s for %s\n", frame, kind.c_str(), name.c_str(), cause.c_str());
        if (kind == "shader" || kind == "pipeline" || kind == "compute pipeline") ++compiled;
        const bool keyed = keys != nullptr && !keys->as_array().empty() && keys->as_array()[0].as_string().size() == 16;
        shader = shader || (kind == "shader" && name.starts_with("lit.slang") && cause.starts_with("material program lit.slang variant") && keyed);
        pipeline = pipeline || (kind == "pipeline" && name == "renderer-Lit" && cause.starts_with("material Lit variant") && keys != nullptr && keys->as_array().size() == 2);
    }
    JAGE_CHECK(number(s, "after_fade", "late_objects") > 0 && compiled == number(s, "after_fade", "late_objects"));
    JAGE_CHECK(shader && pipeline && ordered);
    std::string log;
    JAGE_CHECK(p::read_text(path, log) && log.find("first requested after the hidden frames: shader lit.slang") != std::string::npos &&
               log.find("first requested after the hidden frames: pipeline renderer-Lit") != std::string::npos);
}

JAGE_TEST(startup, a_scene_load_with_the_loading_screen_a_few_steps_in_holds_the_hidden_frames) {
    // the hook loads a scene with the loading screen at its fifth update and draws a new Lit variant once it is in
    const Start s = start("startup-screen-early", false, "300", "screen-early");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find("testgame scene screen: loaded at step 6, hidden True") != std::string::npos);
    JAGE_CHECK(number(s, "loading", "play_frames") == 0 && s.report.find("splash_held_frames")->as_double() > 0);
    JAGE_CHECK(number(s, "hidden", "built_before_ready") == 0 && number(s, "fade", "restarts") == 0 && number(s, "after_fade", "late_objects") == 0);
}

JAGE_TEST(startup, a_scene_load_with_the_loading_screen_in_the_fade_holds_it_until_the_load_is_in) {
    // the hook loads a scene with the loading screen at its 15th shown update, half through the fade, and draws a new Lit variant once it is in
    const Start s = start("startup-screen-fade", false, "300", "screen-in-fade");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("screen in the fade: %.0f restart, %.0f fade frames after it, %.0f objects built from then on\n", number(s, "fade", "restarts"), number(s, "fade", "frames"), number(s, "after_fade", "late_objects"));
    JAGE_CHECK(s.output.find("testgame scene screen: loaded at step") != std::string::npos && s.output.find("hidden False") != std::string::npos);
    JAGE_CHECK(in_order(s, {"ready", "splash_fade_held", "splash_fade_restarted", "splash_complete"}));
    JAGE_CHECK(number(s, "fade", "restarts") == 1 && number(s, "fade", "frames") >= 30 && number(s, "after_fade", "late_objects") == 0);
    // the load is in while the cover still comes back: the fade goes on from there without a jump
    std::printf("screen in the fade: largest step of the scene's weight %.3f\n", number(s, "fade", "largest_weight_step"));
    JAGE_CHECK(number(s, "fade", "largest_weight_step") >= 0 && number(s, "fade", "largest_weight_step") <= 0.1);
}

JAGE_TEST(startup, a_long_scene_load_under_the_splash_is_followed_by_the_settle_rule) {
    // the hook's load waits for its activation from step 5 to 40, then draws a new Lit variant once it is in
    const Start s = start("startup-screen-long", false, "300", "screen-long");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    JAGE_CHECK(s.output.find("testgame scene screen: loaded at step") != std::string::npos && s.output.find(", hidden True") != std::string::npos);
    JAGE_CHECK(s.report.find("splash_held_frames")->as_double() > 30 && number(s, "hidden", "built_before_ready") == 0 && number(s, "after_fade", "late_objects") == 0);
}

JAGE_TEST(startup, a_held_fade_lets_go_at_the_latest_ten_frames_after_its_load_is_in) {
    // the hook builds a new Lit variant in each of the 15 updates after its load in the fade is in; no replay, which would hand over what an earlier run listed
    const Start s = start("startup-screen-busy", false, "300", "screen-in-fade-busy", {}, {"--no-prewarm"});
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("busy after the load: %.0f frames under the held fade\n", number(s, "fade", "held_frames"));
    JAGE_CHECK(number(s, "fade", "restarts") == 1 && number(s, "fade", "held_frames") >= 11 && number(s, "fade", "held_frames") <= 14);
}

JAGE_TEST(startup, no_key_of_the_window_system_reaches_the_game_under_the_held_fade) {
    // the frame numbers of the busy hook's held fade, then a key the window system sends in the middle of it
    const Start first = start("startup-screen-key-0", false, "300", "screen-in-fade-key", {}, {"--no-prewarm"});
    JAGE_CHECK(first.ran && number(first, "hidden", "logos_frame") > 0);
    if (!first.ran) return;
    const auto at = static_cast<std::int64_t>(number(first, "hidden", "logos_frame")) + 6;
    const ScriptFile script_file = input_script("startup-screen-key", {step(at, "system-key", "W")});
    const std::string& script = script_file.path;
    const Start s = start("startup-screen-key", false, "300", "screen-in-fade-key", {}, {"--input", script, "--no-prewarm"});
    (void)p::remove_file(script);
    JAGE_CHECK(s.ran && number(s, "fade", "held_frames") > 6);
    JAGE_CHECK(s.output.find("testgame key W") == std::string::npos || s.output.find(" screen True") == std::string::npos);
}

// After the handover the splash covers the game's frames until their UI is whole (an image held by the fault: the whole cap, at a
// fixed 60 Hz): a key the window system sends then does not reach the game, which already reads IsHidden false; one after does.
JAGE_TEST(startup, no_key_of_the_window_system_reaches_the_game_while_the_splash_covers_its_frames) {
    (void)p::set_env("JAGE_PLAYER_HOLD_UI_IMAGES", "1");
    const Start first = start("startup-cover-key-0", false, "600", "ui-cover-key", {}, {"--no-prewarm"});
    const double hidden_frames = number(first, "hidden", "frames"), shown = number(first, "first_shown", "frame");
    const auto covered = static_cast<std::int64_t>((hidden_frames + shown) / 2), after = static_cast<std::int64_t>(shown) + 20;
    const ScriptFile script_file = input_script("startup-cover-key", {step(covered, "system-key", "W"), step(after, "system-key", "W")});
    const std::string& script = script_file.path;
    const Start s = start("startup-cover-key", false, "600", "ui-cover-key", {}, {"--input", script, "--no-prewarm"});
    (void)p::remove_file(script);
    (void)p::unset_env("JAGE_PLAYER_HOLD_UI_IMAGES");
    JAGE_CHECK(first.ran && s.ran);
    if (!first.ran || !s.ran) return;
    std::printf("the splash covering after the handover: hidden frames %.0f, first shown frame %.0f, keys at frames %lld and %lld; %zu reached the game\n", hidden_frames, shown,
                static_cast<long long>(covered), static_cast<long long>(after), occurrences(s.output, "testgame key W"));
    JAGE_CHECK(shown - hidden_frames > 4 && number(s, "hidden", "frames") == hidden_frames && number(s, "first_shown", "frame") == shown);
    JAGE_CHECK(s.output.find("testgame hidden False") != std::string::npos && occurrences(s.output, "testgame key W") == 1);
    JAGE_CHECK(s.output.find("testgame key W while hidden False at step") != std::string::npos);
}

// Android's window has no surface when it opens; the loader waits for the size the surface brings before the game's code reads Screen.
JAGE_TEST(startup, the_loader_waits_for_a_late_surfaces_size_before_the_games_code) {
    std::atomic<std::uint64_t> surface{0};
    std::thread system([&] { std::this_thread::sleep_for(std::chrono::milliseconds(40)); surface.store((std::uint64_t{1080} << 32) | 2400); });
    const auto probe = [&](std::uint32_t& w, std::uint32_t& h) { const std::uint64_t s = surface.load(); w = static_cast<std::uint32_t>(s >> 32); h = static_cast<std::uint32_t>(s & 0xFFFFFFFFu); };
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(jage::player::await_window_size(probe, 2'000'000'000, w, h) && w == 1080 && h == 2400);
    system.join();
    std::uint32_t none_w = 7, none_h = 7;
    JAGE_CHECK(!jage::player::await_window_size([](std::uint32_t& x, std::uint32_t& y) { x = y = 0; }, 20'000'000, none_w, none_h) && none_w == 0);
}

// Bug: the player baked each environment at once, under the cover and in its first frame, and waited there for the ambient probe
JAGE_TEST(startup, the_first_light_of_a_start_is_made_beside_the_frames) {
    const PrivateCache cache("startup-light-cache");
    for (const bool splash : {false, true}) {
        const Start s = start(splash ? "startup-light-cover" : "startup-light", false, "240", {}, {}, {}, splash, true);
        JAGE_CHECK(s.ran);
        if (!s.ran) return;
        const double without = number(s, "first_shown", "frames_without_light");
        std::printf("%s: %.0f shown frames without the first light, the cover held %.0f frames for it; %.0f gpu waits in %.0f frames of play\n", splash ? "splash" : "no cover", without,
                    number(s, splash ? "hidden" : "hold", "environment_held_frames"), number(s, "play", "gpu_waits"), number(s, "play", "frames"));
        JAGE_CHECK(number(s, "play", "gpu_waits") == 0 && s.output.find("with its light in the making") == std::string::npos);
        // without a cover the clear colour stands in for the world until its light is in, which may be before the first frame; a cover waits for it
        JAGE_CHECK(splash ? without == 0 && number(s, "hidden", "environment_held_frames") >= 0 : without >= 0 && without < 60 && number(s, "first_shown", "frame") == 1);
    }
}

// Bug: only a start behind the splash waited, so a scripted start on a phone loaded the game with a screen of 0x0 and no HUD.
JAGE_TEST(startup, every_start_with_a_window_waits_for_its_size_splash_or_not) {
    JAGE_CHECK(jage::player::waits_for_window_size(true, 0, 0) && jage::player::waits_for_window_size(true, 1080, 0));
    JAGE_CHECK(!jage::player::waits_for_window_size(true, 1080, 2400) && !jage::player::waits_for_window_size(false, 0, 0));
    // a start closed during the wait ends it at once
    const std::atomic<bool> cancel{true};
    std::uint32_t w = 0, h = 0;
    bool ended = true;
    JAGE_CHECK(jage::test::timing_bound("player.startup a cancelled wait for a window's size", jage::test::Bound::Below, 0.5, "s", [&] {
        const auto before = std::chrono::steady_clock::now();
        ended = !jage::player::await_window_size([](std::uint32_t& x, std::uint32_t& y) { x = y = 0; }, 2'000'000'000, w, h, &cancel);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
    }));
    JAGE_CHECK(ended && w == 0);
}

JAGE_TEST(startup, a_frame_of_play_waits_for_no_gpu) {
    // the hook shows a HUD image from the boot on, and 15 updates into play makes a mesh, a texture, particles and a new HUD image
    const Start s = start("startup-upload-in-play", false, "600", "upload-in-play");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const Value* play = s.report.find("play");
    const Value* waited = play != nullptr ? play->find("gpu_wait_frames") : nullptr;
    const Value* built = play != nullptr ? play->find("built") : nullptr;
    std::size_t named = 0;
    if (built != nullptr && built->type() == jage::core::json::Type::Array)
        for (const Value& o : built->as_array())
            if (o.find("kind") != nullptr && o.find("kind")->as_string() == "create with data") ++named;
    std::printf("upload in play: %.0f frames of play, %.0f gpu waits in %zu frames, %.0f creates with data, %zu named in the play journal, %.0f UI images uploaded in play; released with %.0f images pending after %.0f frames held for them\n",
                number(s, "play", "frames"), number(s, "play", "gpu_waits"), waited != nullptr && waited->type() == jage::core::json::Type::Array ? waited->as_array().size() : 0,
                number(s, "play", "creates_with_data"), named, number(s, "play", "ui_images_uploaded"), number(s, "hidden", "images_pending_at_release"), number(s, "hidden", "image_held_frames"));
    JAGE_CHECK(in_order(s, {"splash_complete", "play_started"}));
    JAGE_CHECK(s.output.find("testgame: a mesh, a texture, particles and a HUD image switched on at play update 15") != std::string::npos);
    JAGE_CHECK(number(s, "play", "frames") > 60 && number(s, "play", "gpu_waits") == 0 && waited != nullptr && waited->as_array().empty());
    JAGE_CHECK(number(s, "play", "creates_with_data") >= 1 && named >= 1 && number(s, "play", "ui_images_uploaded") >= 1);
    JAGE_CHECK(number(s, "hidden", "released_frame") > 0 && number(s, "hidden", "images_pending_at_release") == 0);
    // a wait on the thread that records the frame, not the one that opened it: counted and named with its frame
    std::int64_t at = 0;
    if (built != nullptr && built->type() == jage::core::json::Type::Array)
        for (const Value& o : built->as_array())
            if (at == 0 && o.find("kind") != nullptr && o.find("kind")->as_string() == "create with data" && o.find("frame") != nullptr) at = o.find("frame")->as_int() + 10;
    JAGE_CHECK(at > 10);
    // and a screenshot five frames before it: its readback waits by its nature, counted apart in readback_waits, not in gpu_waits
    const jage::test::TempDir shot_tmp_6("startup-upload-in-play-shot");
    const std::string shot = shot_tmp_6.child("file.png");
    const ScriptFile script_file = input_script("startup-upload-in-play-wait", {step(at - 5, "screenshot", shot)});
    const std::string& script = script_file.path;
    (void)p::set_env("JAGE_PLAYER_WAIT_IN_PLAY", std::to_string(at));
    const Start w = start("startup-upload-in-play-wait", false, "600", "upload-in-play", {}, {"--input", script});
    (void)p::unset_env("JAGE_PLAYER_WAIT_IN_PLAY");
    (void)p::remove_file(script);
    (void)p::remove_file(shot);
    JAGE_CHECK(w.ran);
    if (!w.ran) return;
    const Value* wplay = w.report.find("play");
    const Value* wframes = wplay != nullptr ? wplay->find("gpu_wait_frames") : nullptr;
    std::int64_t named_frame = -1, named_waits = 0;
    if (wframes != nullptr && wframes->type() == jage::core::json::Type::Array) {
        for (const Value& o : wframes->as_array()) {
            if (o.find("frame") != nullptr && o.find("frame")->as_int() == at && o.find("waits") != nullptr) {
                named_frame = at;
                named_waits = o.find("waits")->as_int();
                break;
            }
        }
    }
    std::printf("a wait injected on the recording thread at frame %lld: %.0f gpu waits (%zu frames), named frame %lld with %lld; the screenshot's readback waits %.0f\n", static_cast<long long>(at),
                number(w, "play", "gpu_waits"), wframes != nullptr && wframes->type() == jage::core::json::Type::Array ? wframes->as_array().size() : 0, static_cast<long long>(named_frame),
                static_cast<long long>(named_waits), number(w, "play", "readback_waits"));
    // the injected wait must be counted and named by its frame even if another frame also waited under machine load
    JAGE_CHECK(number(w, "play", "gpu_waits") >= static_cast<double>(named_waits) && named_frame == at && named_waits >= 1 && number(w, "play", "readback_waits") >= 1);
    JAGE_CHECK(number(s, "play", "readback_waits") == 0);
    // on the fixed clock the text in play settles before the paint: two runs take the same screenshot
    std::vector<std::uint8_t> shots[2];
    for (int i = 0; i < 2; ++i) {
        const std::string tag = "startup-upload-in-play-shot-" + std::to_string(i);
        const jage::test::TempDir file_tmp_7(tag);
        const std::string file = file_tmp_7.child("file.png");
        const ScriptFile steps_file = input_script(tag, {step(at - 5, "screenshot", file)});
        const std::string& steps = steps_file.path;
        const Start r = start(tag, false, "600", "upload-in-play", {}, {"--input", steps});
        (void)p::remove_file(steps);
        JAGE_CHECK(r.ran && p::read_file(file, shots[i]) && !shots[i].empty());
        (void)p::remove_file(file);
    }
    std::printf("the fixed clock's screenshot at frame %lld with the text in play: %zu and %zu bytes, %s\n", static_cast<long long>(at - 5), shots[0].size(), shots[1].size(), shots[0] == shots[1] ? "equal" : "different");
    JAGE_CHECK(!shots[0].empty() && shots[0] == shots[1]);
    // a wall-clock text in play outside the sets, in the runs' own user cache: made on jobs, no frame of play makes or waits for it
    const std::string text = "\xE9\xBC\xAF\xE9\xBC\xB7\xE9\xBC\xB9";  // U+9F2F U+9F37 U+9F39
    std::printf("the text in play on the wall clock: U+9F2F U+9F37 U+9F39\n");
    const PrivateCache cache("startup-upload-in-play-cache");
    (void)p::set_env("JAGE_TESTGAME_PLAY_TEXT", text);
    const Start g = start("startup-upload-in-play-wall", false, "100000", "upload-in-play", {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_PLAY_TEXT");
    JAGE_CHECK(g.ran);
    if (!g.ran) return;
    std::printf("a missed glyph in play on the wall clock: %.0f frames of play, %.0f gpu waits, %.0f glyphs rasterised and %.0f font files read on the frame, %.0f glyphs on jobs; texts waited in %.0f frames, %.0f to %.0f\n",
                number(g, "play", "frames"), number(g, "play", "gpu_waits"), number(g, "play", "glyphs_rasterised_on_frame"), number(g, "play", "font_files_read_on_frame"), number(g, "play", "glyphs_rasterised_on_jobs"),
                number(g, "play", "text_wait_frames"), number(g, "play", "text_wait_first"), number(g, "play", "text_wait_last"));
    JAGE_CHECK(g.output.find("switched on at play update 15") != std::string::npos && number(g, "play", "gpu_waits") == 0);
    JAGE_CHECK(number(g, "play", "glyphs_rasterised_on_frame") == 0 && number(g, "play", "font_files_read_on_frame") == 0 && number(g, "play", "glyphs_rasterised_on_jobs") >= 3);
    JAGE_CHECK(number(g, "play", "text_wait_frames") >= 1 && number(g, "play", "text_wait_last") - number(g, "play", "text_wait_first") + 1 == number(g, "play", "text_wait_frames"));
    JAGE_CHECK(number(g, "play", "picture_glyphs_rasterised") == 0);
    // a picture of that frame makes the missed glyphs for the picture; the frames' own counters stay 0
    const PrivateCache shot_cache("startup-upload-in-play-shot-cache");
    (void)p::set_env("JAGE_TESTGAME_PLAY_TEXT", text);
    (void)p::set_env("JAGE_TESTGAME_PLAY_SHOT", "1");
    const Start c = start("startup-upload-in-play-wall-shot", false, "100000", "upload-in-play", {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_PLAY_SHOT");
    (void)p::unset_env("JAGE_TESTGAME_PLAY_TEXT");
    JAGE_CHECK(c.ran);
    if (!c.ran) return;
    std::printf("a picture of the missed glyph's frame: %.0f glyphs rasterised and %.0f font files read on the frames, %.0f and %.0f for the picture, %.0f on jobs; texts waited in %.0f frames; %s\n",
                number(c, "play", "glyphs_rasterised_on_frame"), number(c, "play", "font_files_read_on_frame"), number(c, "play", "picture_glyphs_rasterised"), number(c, "play", "picture_font_files_read"),
                number(c, "play", "glyphs_rasterised_on_jobs"), number(c, "play", "text_wait_frames"), c.output.find("the picture of the play text done") != std::string::npos ? "picture done" : "picture missing");
    JAGE_CHECK(number(c, "play", "glyphs_rasterised_on_frame") == 0 && number(c, "play", "font_files_read_on_frame") == 0 && number(c, "play", "gpu_waits") == 0);
    JAGE_CHECK(number(c, "play", "picture_glyphs_rasterised") >= 3 && number(c, "play", "text_wait_frames") == 0 && c.output.find("the picture of the play text done") != std::string::npos);
}

namespace {
std::int64_t prelude_create_count(const Start& s, std::string_view object_name) {
    const Value* glyphs = s.report.find("glyphs");
    const Value* creates = glyphs != nullptr ? glyphs->find("prelude_creates") : nullptr;
    if (creates == nullptr || creates->type() != jage::core::json::Type::Object) return 0;
    const Value* count = creates->find(object_name);
    return count != nullptr && count->is_number() ? count->as_int() : 0;
}

// The device's creates with data on the frames before play by object name, "name count" joined by ", "; `glyph_pages` those of a glyph page.
std::string prelude_creates(const Start& s, double& total, double& glyph_pages) {
    const Value* glyphs = s.report.find("glyphs");
    const Value* creates = glyphs != nullptr ? glyphs->find("prelude_creates") : nullptr;
    std::string out;
    total = glyph_pages = 0;
    if (creates == nullptr || creates->type() != jage::core::json::Type::Object) return out;
    for (const auto& [name, count] : creates->as_object()) {
        out += (out.empty() ? "" : ", ") + name + " " + std::to_string(count.as_int());
        total += static_cast<double>(count.as_int());
        if (name.starts_with("ui-glyph")) glyph_pages += static_cast<double>(count.as_int());
    }
    return out;
}

// The names of the UI images the splash released with, from the report, joined by ", ".
std::string pending_names(const Start& s) {
    const Value* hidden = s.report.find("hidden");
    const Value* names = hidden != nullptr ? hidden->find("images_pending_names") : nullptr;
    std::string out;
    if (names != nullptr && names->type() == jage::core::json::Type::Array)
        for (const Value& n : names->as_array()) out += (out.empty() ? "" : ", ") + n.as_string();
    return out;
}

// A held run of `hook`, ended after the fade: every image it shows waits, and every UI image of the run is one the hook made (its decodes started by the release).
void held_release(std::string_view tag, std::string_view hook, std::size_t images, std::string_view names) {
    (void)p::set_env("JAGE_PLAYER_HOLD_UI_IMAGES", "1");
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    const Start h = start(tag, false, {}, hook, {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    (void)p::unset_env("JAGE_PLAYER_HOLD_UI_IMAGES");
    JAGE_CHECK(h.ran);
    if (!h.ran) return;
    const std::string warning = "the splash releases with " + std::to_string(images) + " UI images pending after " + std::to_string(pl::kUiHoldCapMs) + " ms held for them: " + std::string(names);
    std::printf("%s held: %.0f decodes started, released with %.0f pending (%s) after %.0f frames and %.1f ms held, %zu warnings, %.0f frames of play\n", std::string(hook).c_str(),
                number(h, "hidden", "image_decodes_at_release"), number(h, "hidden", "images_pending_at_release"), pending_names(h).c_str(), number(h, "hidden", "image_held_frames"),
                number(h, "hidden", "image_held_ms"), occurrences(h.output, "the splash releases with"), number(h, "play", "frames"));
    JAGE_CHECK(number(h, "hidden", "image_decodes_at_release") == static_cast<double>(images) && pending_names(h) == names);
    JAGE_CHECK(number(h, "hidden", "released_frame") > 0 && number(h, "hidden", "image_held_ms") >= static_cast<double>(pl::kUiHoldCapMs) && number(h, "hidden", "images_pending_at_release") == static_cast<double>(images));
    JAGE_CHECK(occurrences(h.output, "the splash releases with") == 1 && h.output.find(warning) != std::string::npos && in_order(h, {"splash_released", "splash_complete"}));
}
}  // namespace

JAGE_TEST(startup, the_splash_waits_its_cap_at_most_for_a_ui_image_on_its_way) {
    // the hook shows the HUD image of the asset ui/held-icon.png from the boot on; the wall clock decodes it on a background job
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    const Start s = start("startup-ui-asset-image", false, {}, "ui-asset-image", {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("ui asset image: %.0f decodes started, released with %.0f images pending after %.0f frames held, %zu warnings, %.0f frames of play\n", number(s, "hidden", "image_decodes_at_release"),
                number(s, "hidden", "images_pending_at_release"), number(s, "hidden", "image_held_frames"), occurrences(s.output, "the splash releases with"), number(s, "play", "frames"));
    JAGE_CHECK(number(s, "hidden", "released_frame") > 0 && number(s, "hidden", "images_pending_at_release") == 0 && number(s, "hidden", "image_held_frames") == 0);
    JAGE_CHECK(number(s, "hidden", "image_decodes_at_release") == 1 && pending_names(s).empty());
    JAGE_CHECK(occurrences(s.output, "the splash releases with") == 0);
    JAGE_CHECK(number(s, "play", "frames") > 0 && s.output.find("did not load") == std::string::npos);
    // the fault holds every UI image decode: the splash waits kUiHoldCapMs for it, then releases with one Warning naming the element
    held_release("startup-ui-asset-image-held", "ui-asset-image", 1, "Image 'held-icon'");
    // on a fixed clock the cap counts held frames by the step, so the count is the same on every machine: 30 frames at 60 Hz for 500 ms
    (void)p::set_env("JAGE_PLAYER_HOLD_UI_IMAGES", "1");
    const Start f = start("startup-ui-asset-image-held-fixed", false, "600", "ui-asset-image", {}, {}, true, false);
    (void)p::unset_env("JAGE_PLAYER_HOLD_UI_IMAGES");
    JAGE_CHECK(f.ran);
    if (!f.ran) return;
    std::printf("ui asset image held at a fixed 60 Hz: released after %.0f frames held, %.1f ms on the fixed clock, %zu warnings\n", number(f, "hidden", "image_held_frames"), number(f, "hidden", "image_held_ms"),
                occurrences(f.output, "the splash releases with"));
    JAGE_CHECK(number(f, "hidden", "image_held_frames") == static_cast<double>(pl::kUiHoldCapMs * 60 / 1000) && number(f, "hidden", "image_held_ms") == static_cast<double>(pl::kUiHoldCapMs));
    JAGE_CHECK(occurrences(f.output, "the splash releases with 1 UI images pending after " + std::to_string(pl::kUiHoldCapMs) + " ms held for them") == 1);
}

// A release that waits, is held again by the game for longer than the cap and released again: the cap counts only the frames the
// release itself waits, so it waits the whole cap again instead of releasing at once with the Warning.
JAGE_TEST(startup, a_release_held_again_by_the_game_waits_its_whole_cap_after_the_second_release) {
    (void)p::set_env("JAGE_PLAYER_HOLD_UI_IMAGES", "1");
    // the second hold lasts six caps, so a deadline that kept it would release at once on every build
    const std::string steps = std::to_string(pl::kUiHoldCapMs * 6 * 60 / 1000);
    (void)p::set_env("JAGE_TESTGAME_REHOLD_STEPS", steps);
    const Start s = start("startup-ui-image-rehold", false, "1000000", "ui-image-rehold", {}, {}, false, true);
    (void)p::unset_env("JAGE_TESTGAME_REHOLD_STEPS");
    (void)p::unset_env("JAGE_PLAYER_HOLD_UI_IMAGES");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("an image held, released at step 12, held again at 14 for %s steps: %.0f loading frames, %.0f of them and %.1f ms waiting for the image after the last release, %zu warnings\n",
                steps.c_str(), number(s, "hold", "frames"), number(s, "hold", "image_held_frames"), number(s, "hold", "image_held_ms"), occurrences(s.output, "play begins with"));
    JAGE_CHECK(s.output.find("testgame hold taken again at step 14") != std::string::npos);
    JAGE_CHECK(s.output.find("testgame hold released again at step " + std::to_string(14 + pl::kUiHoldCapMs * 6 * 60 / 1000)) != std::string::npos);
    JAGE_CHECK(occurrences(s.output, "play begins with 1 UI images pending after " + std::to_string(pl::kUiHoldCapMs) + " ms held for them: Image 'held-icon'") == 1);
    // the six caps held again stay out of the release's wait: it ends at the cap, not at once with the hold's time in it
    JAGE_CHECK(number(s, "hold", "image_held_ms") >= static_cast<double>(pl::kUiHoldCapMs) && number(s, "hold", "image_held_ms") < 4.0 * static_cast<double>(pl::kUiHoldCapMs));
}

JAGE_TEST(startup_threads, the_splash_names_every_ui_image_it_releases_with) {
    // two HUD images of two assets, held: both counted once and named, sorted by name
    held_release("startup-ui-asset-image-pair-held", "ui-asset-image-pair", 2, "Image 'held-flag', Image 'held-icon'");
}

// A wall-clock start without the splash and without a hold: the first frame is the first one shown, so the faces and glyphs of its
// default-face text are made at load on a copy of the HUD; that frame draws every text whole and no page comes in bands.
JAGE_TEST(startup, a_wall_clock_start_without_the_splash_draws_its_default_face_text_on_the_first_frame) {
    const PrivateCache cache("startup-wall-no-splash-cache");  // no glyph list of an earlier start reads the face at load
    const Start s = start("startup-wall-no-splash", false, "240", {}, {}, {}, false, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    double total = 0, glyph_pages = 0;
    const std::string creates = prelude_creates(s, total, glyph_pages);
    std::printf("no splash, wall clock: first shown frame %.0f with %.0f texts, %.0f waiting, whole from shown frame %.0f; at load %.0f faces, %.0f glyphs in %.1f ms on %.0f documents; "
                "faces on jobs %.0f; glyph pages %.0f at load, %.0f in bands; creates with data before play %.0f (%s)\n",
                number(s, "first_shown", "frame"), number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "first_shown", "texts_whole_frame"),
                number(s, "glyphs", "faces_at_load"), number(s, "glyphs", "glyphs_at_load"), number(s, "glyphs", "text_at_load_ms"), number(s, "glyphs", "text_at_load_documents"),
                number(s, "glyphs", "faces_on_jobs"), number(s, "glyphs", "pages_at_load"), number(s, "glyphs", "page_bands"), number(s, "glyphs", "prelude_creates_with_data"), creates.c_str());
    JAGE_CHECK(number(s, "first_shown", "frame") == 1 && number(s, "first_shown", "texts") > 0 && number(s, "first_shown", "texts_waiting") == 0 && number(s, "first_shown", "texts_whole_frame") == 1);
    JAGE_CHECK(number(s, "glyphs", "faces_at_load") >= 1 && number(s, "glyphs", "text_at_load_documents") >= 1 && number(s, "glyphs", "faces_on_jobs") == 0);
    JAGE_CHECK(number(s, "glyphs", "pages_at_load") >= 1 && number(s, "glyphs", "page_bands") == 0 && number(s, "glyphs", "pages_unseen") == 0);
    JAGE_CHECK(glyph_pages == 0 && total + number(s, "glyphs", "pages_at_load") == number(s, "glyphs", "prelude_creates_with_data"));
    JAGE_CHECK(number(s, "play", "creates_with_data") == 0);
}

// The same with a second default face: kana under lang ja (NotoSansJP) beside the Latin text (NotoSansSC), both read at load.

// First frame creates the screen canvas in its target format and the HDR canvas once each: two ui-white and two ui-error creates, never four.
JAGE_TEST(startup, the_first_frame_makes_the_screen_and_hdr_ui_canvases_once) {
    const PrivateCache cache("startup-canvas-once-cache");
    const Start s = start("startup-canvas-once", false, "240", {}, {}, {}, false, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    double total = 0, glyph_pages = 0;
    const std::string creates = prelude_creates(s, total, glyph_pages);
    const std::int64_t whites = prelude_create_count(s, "ui-white");
    const std::int64_t errors = prelude_create_count(s, "ui-error");
    std::printf("first frame UI canvases: ui-white=%lld, ui-error=%lld (%s)\n",
                static_cast<long long>(whites), static_cast<long long>(errors), creates.c_str());
    JAGE_CHECK(whites == 2);
    JAGE_CHECK(errors == 2);
    JAGE_CHECK(glyph_pages == 0 && total + number(s, "glyphs", "pages_at_load") == number(s, "glyphs", "prelude_creates_with_data"));
    JAGE_CHECK(number(s, "play", "creates_with_data") == 0);
}

JAGE_TEST(startup, a_wall_clock_start_without_the_splash_reads_a_second_default_face_at_load) {
    const PrivateCache cache("startup-wall-kana-cache");
    const Start s = start("startup-wall-kana", false, "240", "ui-kana", {}, {}, false, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("kana and Latin, no splash, wall clock: %.0f texts, %.0f waiting on the first shown frame; at load %.0f faces, %.0f glyphs in %.1f ms; faces on jobs %.0f, page bands %.0f\n",
                number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "glyphs", "faces_at_load"), number(s, "glyphs", "glyphs_at_load"),
                number(s, "glyphs", "text_at_load_ms"), number(s, "glyphs", "faces_on_jobs"), number(s, "glyphs", "page_bands"));
    JAGE_CHECK(number(s, "first_shown", "texts") >= 4 && number(s, "first_shown", "texts_waiting") == 0 && number(s, "first_shown", "texts_whole_frame") == 1);
    JAGE_CHECK(number(s, "glyphs", "faces_at_load") >= 2 && number(s, "glyphs", "faces_on_jobs") == 0 && number(s, "glyphs", "page_bands") == 0);
}

// A text the game first sets in its update, in a face nothing read at load, goes the way of every miss: its face on a job, its set in
// bands, no error and no read on a frame; the game ends the run 60 updates after the face arrived, however long the read takes.
JAGE_TEST(startup, a_default_face_first_asked_by_the_game_s_update_goes_on_a_job) {
    const PrivateCache cache("startup-wall-hangul-cache");
    const Start s = start("startup-wall-hangul", false, "1000000", "ui-late-hangul", {}, {}, false, true);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("a Hangul text set in the update: faces at load %.0f, on jobs %.0f, inline %.0f; page bands %.0f; exit %d\n", number(s, "glyphs", "faces_at_load"),
                number(s, "glyphs", "faces_on_jobs"), number(s, "glyphs", "faces_inline"), number(s, "glyphs", "page_bands"), s.exit_code);
    JAGE_CHECK(s.exit_code == 0 && number(s, "glyphs", "faces_at_load") >= 1 && number(s, "glyphs", "faces_on_jobs") >= 1 && number(s, "glyphs", "faces_inline") == 0);
    JAGE_CHECK(number(s, "glyphs", "page_bands") >= 1 && s.output.find("[error]") == std::string::npos);
    // a start neither the splash nor the game holds never waits for its UI: the first frame is the first shown one
    JAGE_CHECK(number(s, "first_shown", "frame") == 1 && number(s, "hold", "frames") == 0 && number(s, "hold", "glyph_held_frames") == 0);
    JAGE_CHECK(number(s, "glyphs", "inline") == 0 && number(s, "play", "picture_glyphs_rasterised") == 0);  // nothing made on the main thread for it
}

// On a fixed clock the step changes no frame: the same start with it (a test's fault) and without it shows the same picture.
JAGE_TEST(startup, the_text_step_at_load_leaves_a_fixed_clock_frame_unchanged) {
    const PrivateCache cache("startup-fixed-text-step-cache");
    const jage::test::TempDir shot_dir("startup-text-step");
    const std::string with_png = shot_dir.child("with.png"), without_png = shot_dir.child("without.png");
    (void)p::set_env("JAGE_PLAYER_TEXT_AT_LOAD", "1");
    const Start with = start("startup-text-step-with", false, "3", "ui-kana", {}, {"--screenshot", with_png}, false, false);
    (void)p::unset_env("JAGE_PLAYER_TEXT_AT_LOAD");
    const Start without = start("startup-text-step-without", false, "3", "ui-kana", {}, {"--screenshot", without_png}, false, false);
    JAGE_CHECK(with.ran && without.ran);
    if (!with.ran || !without.ran) return;
    std::vector<std::uint8_t> a, b;
    const bool read = p::read_file(with_png, a) && p::read_file(without_png, b);
    std::printf("fixed clock, the third frame with and without the step: %zu and %zu bytes, %s; the step ran on %.0f and %.0f documents\n", a.size(), b.size(), a == b ? "the same" : "different",
                number(with, "glyphs", "text_at_load_documents"), number(without, "glyphs", "text_at_load_documents"));
    JAGE_CHECK(read && !a.empty() && a == b);
    JAGE_CHECK(number(with, "glyphs", "text_at_load_documents") >= 1 && number(without, "glyphs", "text_at_load_documents") == 0);
    (void)p::remove_file(with_png);
    (void)p::remove_file(without_png);
}

// A project font's pages are made with their pixels at load: none in bands, none on a frame, its text whole on the first shown frame.
JAGE_TEST(startup, a_project_fonts_pages_are_made_at_load_and_its_text_is_whole_on_the_first_shown_frame) {
    const PrivateCache cache("startup-project-font-cache");
    const jage::test::TempDir project_dir("startup-project-font", false);
    const std::string project = p::normalize(project_dir.path());
    JAGE_CHECK(project_with_font(p::join(layout(), "content"), project, p::join(layout(), "fonts/NotoSansThai-Regular.ttf"), "ProjectThai.ttf"));
    const Start s = start("startup-project-font", false, "240", "ui-project-font", {}, {"--project", project}, false, true);
    (void)p::remove_directory(project);
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    double total = 0, glyph_pages = 0;
    const std::string creates = prelude_creates(s, total, glyph_pages);
    std::printf("project font, no splash, wall clock: %.0f glyph pages created with data at load, %.0f taken in bands on a frame, %.0f band copies; creates with data before play %.0f (%s), "
                "in play %.0f; first shown frame %.0f with %.0f texts, %.0f waiting, %.0f glyph quads; texts waited in %.0f frames of play; %.0f glyphs from page sets, %.0f on jobs, %.0f inline\n",
                number(s, "glyphs", "pages_at_load"), number(s, "glyphs", "pages_unseen"), number(s, "glyphs", "page_bands"), number(s, "glyphs", "prelude_creates_with_data"), creates.c_str(),
                number(s, "play", "creates_with_data"), number(s, "first_shown", "frame"), number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "first_shown", "glyphs"),
                number(s, "play", "text_wait_frames"), number(s, "glyphs", "from_sets"), number(s, "glyphs", "on_jobs"), number(s, "glyphs", "inline"));
    JAGE_CHECK(s.output.find("glyph pages of") == std::string::npos);
    JAGE_CHECK(number(s, "glyphs", "pages_at_load") >= 1 && number(s, "glyphs", "pages_unseen") == 0);
    // the frames name no glyph page; the device's first frame, opened by the load's render gate, also counts the load's pages
    JAGE_CHECK(glyph_pages == 0 && total + number(s, "glyphs", "pages_at_load") == number(s, "glyphs", "prelude_creates_with_data") && number(s, "play", "creates_with_data") == 0);
    // the hook's one text, four Thai consonants in the project font: four quads on the first shown frame, no frame of play waits
    JAGE_CHECK(number(s, "first_shown", "texts") == 1 && number(s, "first_shown", "texts_waiting") == 0 && number(s, "first_shown", "glyphs") == 4);
    JAGE_CHECK(number(s, "first_shown", "texts_whole_frame") == number(s, "first_shown", "frame"));
    JAGE_CHECK(number(s, "play", "text_wait_frames") == 0 && number(s, "glyphs", "on_jobs") == 0 && number(s, "glyphs", "inline") == 0 && number(s, "glyphs", "from_sets") >= 4);
}

// The game changes a text in the update of the first frame after the handover, in a face no frame read before, its read 100 ms late:
// the release check runs on that frame after its update and layout, so the splash stays alone over it until its text is whole.
JAGE_TEST(startup, a_text_the_game_changes_in_the_first_frame_after_the_handover_is_whole_when_shown) {
    const PrivateCache cache("startup-text-on-show-cache");  // no glyph list of an earlier start reads the face ahead
    (void)p::set_env("JAGE_PLAYER_DELAY_UI_FACE_READ_MS", "100");
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    const Start s = start("startup-text-on-show", false, {}, "ui-text-on-show", {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    (void)p::unset_env("JAGE_PLAYER_DELAY_UI_FACE_READ_MS");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    std::printf("a Hangul text set by the first update not hidden: settled at hidden frame %.0f, the splash alone for %.0f frames and %.1f ms, released and first shown at frame %.0f with %.0f "
                "texts, %.0f waiting; glyphs inline %.0f, faces inline %.0f\n", number(s, "hidden", "released_frame"), number(s, "hidden", "glyph_held_frames"), number(s, "hidden", "glyph_held_ms"),
                number(s, "first_shown", "frame"), number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "glyphs", "inline"), number(s, "glyphs", "faces_inline"));
    JAGE_CHECK(s.output.find("testgame text set on the first update not hidden") != std::string::npos);
    JAGE_CHECK(number(s, "hidden", "ui_released_frame") == number(s, "first_shown", "frame"));  // the frame checked is the frame shown
    JAGE_CHECK(number(s, "first_shown", "texts") >= 3 && number(s, "first_shown", "texts_waiting") == 0 && s.output.find("held for them") == std::string::npos);
    JAGE_CHECK(number(s, "glyphs", "inline") == 0 && number(s, "glyphs", "faces_inline") == 0);  // nothing made on the main thread for it
}

// On the wall clock the splash releases with the texts whole; a glyph held back holds it kUiHoldCapMs at most.
JAGE_TEST(startup, the_splash_releases_on_the_wall_clock_with_the_texts_whole) {
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    const Start s = start("startup-wall-glyphs", false, {}, {}, {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    JAGE_CHECK(s.ran);
    if (!s.ran) return;
    const Value* clock = s.report.find("glyph_clock");
    std::printf("wall clock: glyphs %s; released with %.0f glyphs pending after %.0f frames held; first shown frame %.0f with %.0f texts, %.0f waiting; play: %.0f frames, %.0f glyphs rasterised and %.0f font files read on the frame, %.0f and %.0f on jobs, %.0f gpu waits\n",
                clock != nullptr ? clock->as_string().c_str() : "?", number(s, "hidden", "glyphs_pending_at_release"), number(s, "hidden", "glyph_held_frames"), number(s, "first_shown", "frame"),
                number(s, "first_shown", "texts"), number(s, "first_shown", "texts_waiting"), number(s, "play", "frames"), number(s, "play", "glyphs_rasterised_on_frame"), number(s, "play", "font_files_read_on_frame"),
                number(s, "play", "glyphs_rasterised_on_jobs"), number(s, "play", "font_files_read_on_jobs"), number(s, "play", "gpu_waits"));
    std::printf("wall clock, the whole run: %.0f glyphs from page sets, %.0f rasterised on jobs, %.0f inline; %.0f face files read on jobs, %.0f inline\n", number(s, "glyphs", "from_sets"),
                number(s, "glyphs", "on_jobs"), number(s, "glyphs", "inline"), number(s, "glyphs", "faces_on_jobs"), number(s, "glyphs", "faces_inline"));
    std::printf("glyph pages: %.0f created with data at load, %.0f taken in bands on a frame, %.0f band copies; creates with data on the frames before play %.0f, in play %.0f; the first shown frame drew %.0f glyph quads\n",
                number(s, "glyphs", "pages_at_load"), number(s, "glyphs", "pages_unseen"), number(s, "glyphs", "page_bands"), number(s, "glyphs", "prelude_creates_with_data"),
                number(s, "play", "creates_with_data"), number(s, "first_shown", "glyphs"));
    JAGE_CHECK(number(s, "glyphs", "pages_unseen") == 0);
    JAGE_CHECK(number(s, "glyphs", "prelude_creates_with_data") == 0 && number(s, "play", "creates_with_data") == 0 && number(s, "first_shown", "glyphs") > 0);
    double total = 0, glyph_pages = 0;
    (void)prelude_creates(s, total, glyph_pages);
    JAGE_CHECK(glyph_pages == 0);
    JAGE_CHECK(clock != nullptr && clock->as_string() == "wall");
    JAGE_CHECK(number(s, "glyphs", "inline") == 0 && number(s, "glyphs", "faces_inline") == 0 && number(s, "glyphs", "faces_on_jobs") >= 1);
    // the release rule on both sides, whatever the jobs' time: whole when they finished within the bound, else once warned after it
    const auto released_by_the_rule = [](const Start& r) {
        const double held = number(r, "hidden", "glyph_held_ms"), pending = number(r, "hidden", "glyphs_pending_at_release") + number(r, "hidden", "texts_waiting_at_release");
        const std::size_t warnings = occurrences(r.output, "ms held for them");
        std::printf("the release: %.0f frames and %.1f ms held, %.0f pending, %zu warnings, %.0f texts waiting on the first shown frame: %s\n", number(r, "hidden", "glyph_held_frames"), held, pending, warnings,
                    number(r, "first_shown", "texts_waiting"), pending == 0 ? "released whole" : "released at the cap");
        JAGE_CHECK(number(r, "hidden", "released_frame") > 0 && number(r, "first_shown", "texts") > 0);
        if (pending == 0) JAGE_CHECK(warnings == 0 && held < static_cast<double>(pl::kUiHoldCapMs) && number(r, "first_shown", "texts_waiting") == 0);
        else JAGE_CHECK(held >= static_cast<double>(pl::kUiHoldCapMs) && warnings == 1);
    };
    released_by_the_rule(s);
    JAGE_CHECK(number(s, "play", "frames") > 0 && number(s, "play", "glyphs_rasterised_on_frame") == 0 && number(s, "play", "font_files_read_on_frame") == 0 && number(s, "play", "gpu_waits") == 0);
    // the fault holds every glyph job and face read: the splash waits kUiHoldCapMs for them, then releases with one Warning naming the faces
    (void)p::set_env("JAGE_PLAYER_HOLD_UI_GLYPHS", "1");
    (void)p::set_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH", "1");
    const Start h = start("startup-wall-glyphs-held", false, {}, {}, {}, {}, true, true);
    (void)p::unset_env("JAGE_TESTGAME_QUIT_AFTER_SPLASH");
    (void)p::unset_env("JAGE_PLAYER_HOLD_UI_GLYPHS");
    JAGE_CHECK(h.ran);
    if (!h.ran) return;
    const std::size_t at = h.output.find("the splash releases with ");
    const std::string warning = at != std::string::npos ? h.output.substr(at, h.output.find('\n', at) - at) : std::string();
    std::printf("held glyph jobs: released with %.0f pending after %.0f ms held, %zu warnings: %s; first shown frame %.0f texts, %.0f waiting\n", number(h, "hidden", "glyphs_pending_at_release"),
                number(h, "hidden", "glyph_held_ms"), occurrences(h.output, "UI glyphs pending"), warning.c_str(), number(h, "first_shown", "texts"), number(h, "first_shown", "texts_waiting"));
    released_by_the_rule(h);
    JAGE_CHECK(number(h, "hidden", "glyph_held_ms") >= static_cast<double>(pl::kUiHoldCapMs) && number(h, "hidden", "glyphs_pending_at_release") > 0 && occurrences(h.output, "UI glyphs pending") == 1);
    JAGE_CHECK(warning.find("UI glyphs pending after " + std::to_string(pl::kUiHoldCapMs) + " ms held for them: ") != std::string::npos && warning.find("JAGE test game") == std::string::npos);
    JAGE_CHECK(number(h, "first_shown", "texts_waiting") > 0 && number(h, "play", "frames") > 0);
}

// The test game's alpha-clip hook waits for this line's pipeline form (manual 15, "Pipelines off the frame"): its start and the kind after the colon.
JAGE_TEST(startup, a_pipeline_built_in_play_is_named_in_the_form_the_test_game_reads) {
    const std::uint64_t key = 0x1d;
    const std::string plain = jage::player::built_in_play_line(12, "", "pipeline", "renderer-Lit", {}, "material Lit variant 0x800010a0 layout 0");
    const std::string hitch = jage::player::built_in_play_line(12, "41.5", "pipeline", "renderer-Lit", std::span<const std::uint64_t>(&key, 1), "");
    std::printf("    %s\n    %s\n", plain.c_str(), hitch.c_str());
    JAGE_CHECK(plain == "built in play, frame 12: pipeline renderer-Lit for material Lit variant 0x800010a0 layout 0");
    JAGE_CHECK(hitch.starts_with("built in play, ") && hitch.find(": pipeline ") != std::string::npos && hitch.starts_with("built in play, frame 12 of 41.5 ms: pipeline renderer-Lit key "));
}
