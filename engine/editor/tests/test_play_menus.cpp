// A framework game's menus in the editor's Play: the first screen, the game's pause beside the editor's own, and what Stop and a reload leave (manual 51).
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include "jage/framework/menu_stack.hpp"
#include "jage/framework/runtime.hpp"
#include "jage/framework/settings_screen.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// The open screens from the lowest to the top one, or what the top one has in `key`.
std::string screens(const char* key = nullptr) {
    j::Value rows;
    j::ParseError why;
    if (!j::parse(jage::scripting::bindings::menu_dump(), rows, why) || rows.type() != j::Type::Array) return "no list";
    std::string out;
    for (const j::Value& row : rows.as_array()) {
        if (key != nullptr) out.clear();
        out += (out.empty() ? "" : ",") + row.find(key != nullptr ? key : "id")->as_string();
    }
    return out;
}

// A project whose menus.json names its screens and that has no code: `coop` pauses in none of them, the framework's starter in both.
struct Game {
    jage::test::TempDir dir;
    std::string root;
    ed::Session s;
    bool ok = false;
    Game(const char* tag, const char* game_template, bool framework) : dir(tag, false), root(p::join(dir.path(), "Crew")) {
        std::string error;
        ok = ed::new_project(root, "Crew", game_template, error, framework) && p::remove_directory(p::join(root, "source"));
        if (!ok) std::printf("    %s\n", error.c_str());
    }
    bool open() {
        s.autosave_enabled = false;
        s.install_console_sink();
        ok = ok && s.run("project.open", obj({{"folder", j::Value(root)}})).ok && s.run("scene.open", obj({{"name", j::Value("main")}})).ok;
        JAGE_CHECK(ok);
        return ok;
    }
    bool play() {
        const ed::CommandResult r = s.run("play.start");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        return r.ok && s.playing();
    }
    // The steps the game made in `frames` frames.
    std::uint64_t steps(int frames) {
        const std::uint64_t before = s.simulation()->step();
        for (int i = 0; i < frames; ++i) s.tick(1.0f / 60.0f);
        return s.simulation()->step() - before;
    }
    std::size_t said(std::string_view text) const {
        std::size_t n = 0;
        for (const ed::ConsoleEntry& e : s.console()) n += e.message.find(text) != std::string::npos ? e.count : 0;
        return n;
    }
};
}  // namespace

// Bug: only the player's loop asked the menus, so a Play in the editor never opened the first screen of a game and nobody could start it there.
JAGE_TEST(play_menus, every_play_begins_with_the_games_first_screen_and_stop_closes_it) {
    for (const auto& [name, framework] : {std::pair<const char*, bool>{"coop", false}, {"game", true}}) {
        Game g("play-menus-first", name, framework);
        if (!g.open()) continue;
        JAGE_CHECK(screens().empty());
        for (int play = 1; play <= 2; ++play) {
            JAGE_CHECK(g.play());
            if (!g.s.playing()) break;
            (void)g.steps(3);
            std::printf("    %s, play %d: open %s, focus %s\n", name, play, screens().c_str(), screens("focus").c_str());
            JAGE_CHECK(screens() == "main" && screens("focus") == "play" && !g.s.paused());
            JAGE_CHECK(g.s.run("play.stop").ok && screens().empty());
            for (int i = 0; i < 3; ++i) g.s.tick(1.0f / 60.0f);
            JAGE_CHECK(screens().empty());
        }
        g.s.shutdown();
    }
}

// A pause screen stops the game as in the player: its sound goes on. The editor's Pause is another one, which holds both and outlives the screen.
JAGE_TEST(play_menus, a_pause_screen_stops_the_game_beside_the_editors_own_pause) {
    Game g("play-menus-pause", "game", true);
    if (!g.open() || !g.play()) return;
    const auto pressed = [&](bool on) { return g.s.run("play.pause", obj({{"paused", j::Value(on)}})).ok && g.s.paused() == on; };
    const auto sounds = [] { return !jage::audio::engine().paused(); };
    JAGE_CHECK(g.steps(20) == 0 && screens() == "main" && !g.s.paused() && sounds());  // the starter's first screen pauses
    jage::framework::MenuStack* menus = jage::framework::menus();
    JAGE_CHECK(menus != nullptr);
    if (menus == nullptr) return;
    menus->clear();
    JAGE_CHECK(g.steps(20) > 5 && screens().empty());
    JAGE_CHECK(menus->push("pause") && g.steps(20) == 0 && screens() == "pause" && !g.s.paused() && sounds());
    // the editor's own Pause and Resume behind the screen
    JAGE_CHECK(pressed(true) && g.steps(5) == 0 && !sounds());
    JAGE_CHECK(pressed(false) && g.steps(5) == 0 && sounds());
    // Step is the person's: one step, also behind the screen, and the editor stays paused
    std::uint64_t at = g.s.simulation()->step();
    JAGE_CHECK(g.s.run("play.step").ok && g.s.simulation()->step() == at + 1 && g.s.paused() && g.steps(5) == 0);
    // the screen closes: the game stands until the person lets it go on
    JAGE_CHECK(menus->pop() && g.steps(20) == 0 && screens().empty() && g.s.paused() && !sounds());
    JAGE_CHECK(pressed(false) && g.steps(20) > 5 && sounds());
    // paused by the person first, then by the screen
    JAGE_CHECK(pressed(true) && menus->push("pause") && g.steps(5) == 0 && screens() == "pause" && pressed(false) && g.steps(5) == 0);
    JAGE_CHECK(menus->pop() && g.steps(20) > 5);
    JAGE_CHECK(menus->push("pause") && g.steps(5) == 0 && g.s.run("play.stop").ok && screens().empty());
    JAGE_CHECK(g.play() && !g.s.paused() && g.steps(3) == 0 && screens() == "main");
    g.s.shutdown();
}

// Bug: a reload of the code closed every open screen for good, so a game that stood in its first screen had nothing left to press.
JAGE_TEST(play_menus, a_reload_of_the_code_opens_the_screens_again) {
    Game g("play-menus-reload", "coop", false);
    if (!g.open() || !g.play()) return;
    (void)g.steps(3);
    jage::framework::MenuStack* menus = jage::framework::menus();
    JAGE_CHECK(menus != nullptr && screens() == "main" && menus->push("pause") && g.steps(2) != 0 && screens() == "main,pause");
    jage::scripting::code_left();
    JAGE_CHECK(screens().empty());
    (void)g.steps(2);
    std::printf("    open after the reload: %s\n", screens().c_str());
    JAGE_CHECK(screens() == "main,pause");
    // a settings page over the running game goes with the code, and the game does not fall back to its first screen
    menus->clear();
    JAGE_CHECK(jage::framework::open_settings(*menus, "audio") && screens() == "jage.settings");
    jage::scripting::code_left();
    JAGE_CHECK(g.steps(2) != 0 && screens().empty());
    JAGE_CHECK(g.s.run("play.stop").ok && screens().empty());
    g.s.shutdown();
}

// A game whose first screen cannot open ends in the player; in the editor it goes on, and the Console names the file once.
JAGE_TEST(play_menus, a_first_screen_that_cannot_open_is_one_error_in_the_console) {
    Game g("play-menus-broken", "coop", false);
    JAGE_CHECK(p::write_text(p::join(g.root, "assets/ui/menus/main.xml"), "<UI><VisualElement></UI>"));
    if (!g.open() || !g.play()) return;
    const std::uint64_t made = g.steps(30);
    std::printf("    %zu errors after %llu steps\n", g.said("cannot load screen main from ui/menus/main.xml"), static_cast<unsigned long long>(made));
    JAGE_CHECK(g.s.playing() && made > 5 && screens().empty() && g.said("cannot load screen main from ui/menus/main.xml") == 1);
    JAGE_CHECK(g.s.run("play.stop").ok);
    g.s.shutdown();
}

// In a window the first screen takes the keys and the pointer of the focused Game view.
JAGE_TEST(play_menus, the_first_screen_takes_the_keyboard_and_the_mouse_of_the_game_view) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Game g("play-menus-window", "coop", false);
    JAGE_CHECK(g.ok);
    if (!g.ok) return;
    g.s.autosave_enabled = false;
    ed::EditorApp app(g.s, true);
    std::string error;
    const bool up = app.init(error) && app.open_project(g.root, error) && (g.s.active() != nullptr || g.s.open_scene("main", error) != nullptr);
    if (!up) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(up);
    if (!up) return;
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app.frame(0.016f)) return false; return true; };
    app.set_size(1280, 800);
    JAGE_CHECK(g.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && frames(2) && g.s.run("play.start").ok);
    for (const jage::test::HangDeadline wait(120); wait.open() && (g.s.play_frames() < 3 || screens().empty());) JAGE_CHECK(frames(1));
    JAGE_CHECK(screens() == "main" && screens("focus") == "play" && g.s.run("game.focus", obj({{"on", j::Value(true)}})).ok && frames(2));
    const auto press = [&](const char* key) {
        bool ok = true;
        for (const bool down : {true, false}) ok = g.s.run("game.key", obj({{"key", j::Value(key)}, {"down", j::Value(down)}})).ok && frames(2) && ok;
        return ok;
    };
    JAGE_CHECK(press("Down"));
    const std::string by_key = screens("focus");
    jage::framework::MenuStack* menus = jage::framework::menus();
    const jage::ui::Element* play = menus != nullptr && menus->view().document != nullptr ? menus->view().document->find("play") : nullptr;
    JAGE_CHECK(play != nullptr);
    if (play == nullptr) return;
    const jage::ui::Rect box = play->box().world;
    const j::Value x(static_cast<double>(box.x + box.width / 2)), y(static_cast<double>(box.y + box.height / 2));
    for (const char* state : {"move", "down", "up"}) JAGE_CHECK(g.s.run("game.pointer", obj({{"x", x}, {"y", y}, {"state", j::Value(state)}})).ok && frames(2));
    std::printf("    focus after Down: %s, after a click on Play: %s\n", by_key.c_str(), screens("focus").c_str());
    JAGE_CHECK(by_key == "options" && screens("focus") == "play");
    JAGE_CHECK(g.s.run("play.stop").ok && screens().empty() && frames(3) && screens().empty());
    g.s.shutdown();
}
