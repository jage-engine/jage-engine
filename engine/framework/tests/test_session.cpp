#include "menu_game.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/framework/session.hpp"
#include "jage/framework/save_menus.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/speech.hpp"
#include "jage/sim/sim.hpp"
#include <thread>

namespace {
using namespace jage::persist;

JAGE_TEST(boot, invalid_steps_leave_the_manifest_intact) {
    MenuManifest manifest;
    manifest.start = "old";
    std::string error;
    for (const auto* steps : {R"([{"kind":"game"}])", R"([{"kind":"legal","text":"x","skippable":false}])",
                              R"([{"kind":"language"},{"kind":"language"}])", R"([{"kind":"autosave","minimum":-1}])",
                              R"([{"kind":"studio","image":"../logo","alt":"logo"}])"}) {
        const auto json = std::string(R"({"format":"jage-menus","version":1,"screens":[],"boot":)") + steps + "}";
        JAGE_CHECK(!read_manifest(json, manifest, error) && !error.empty() && manifest.start == "old");
    }
    const std::string_view mixed = R"({"format":"jage-menus","version":1,"screens":[],"boot":[{"kind":"legal","text":"x"},{"kind":"previous"},{"kind":"legal","text":"y"},{"kind":"autosave"}]})";
    JAGE_CHECK(!read_manifest(mixed, manifest, error) && error.starts_with("boot step at index 1, kind \"previous\": ") && manifest.start == "old");
    std::vector<std::string> left_out;
    JAGE_CHECK(read_manifest(mixed, manifest, error, &left_out) && manifest.boot.size() == 2 && manifest.boot[1].kind == "autosave");
    JAGE_CHECK(left_out.size() == 2 && left_out[0] == error && left_out[1].starts_with("boot step at index 2, kind \"legal\": "));
    manifest.start = "old";
    JAGE_CHECK(!read_manifest(R"({"format":"jage-menus","version":2,"screens":[]})", manifest, error) && error.find("written by a newer engine") != std::string::npos && manifest.start == "old");
}

JAGE_TEST(boot, narrated_steps_hold_input_and_choose_language_once) {
    Game g;
    MenuManifest manifest;
    std::string error;
    JAGE_CHECK(read_manifest(R"({"format":"jage-menus","version":1,"screens":[],"boot":[
        {"kind":"studio","image":"studio.png","alt":"Studio","fade":0},
        {"kind":"game","image":"game.png","alt":"Game","fade":0,"duration":1,"skippable":false},
        {"kind":"legal","text":"Copyright 2026","fade":0},{"kind":"photosensitivity","fade":0},
        {"kind":"autosave","fade":0},{"kind":"language","fade":0}]})", manifest, error));
    std::vector<std::string> spoken;
    std::string saved;
    BootOptions options;
    options.narrate = [&](std::string_view text, std::string_view) { spoken.emplace_back(text); };
    options.choose_language = [&](std::string_view code) { saved = code; };
    options.language_chosen = [&] { return !saved.empty(); };
    options.finished = [&] { g.stack.push("main"); };
    JAGE_CHECK(run_boot(g.stack, manifest.boot, options));
    if (!g.stack.depth()) return;
    g.frame();
    JAGE_CHECK(g.doc().find("logo")->box().world.width == 320 && spoken.front() == "Studio");
    g.doc().set_size(1920, 1080);
    g.frame();
    JAGE_CHECK(g.doc().find("logo")->box().world.width == 768);
    g.click("continue");
    g.frame(0.25f);
    JAGE_CHECK(g.doc().find("logo")->box().world.width > 320 && spoken.back() == "Game");
    g.stack.back();
    g.frame(0.75f);
    JAGE_CHECK(spoken.back().find("Copyright 2026") != std::string::npos);
    for (const float seconds : {1.0f, 3.0f, 2.0f}) {
        const auto count = spoken.size();
        g.frame(seconds - 0.125f);
        g.stack.back();
        JAGE_CHECK(spoken.size() == count);
        g.frame(0.125f);
        g.click("continue");
    }
    JAGE_CHECK(spoken.size() == 6 && spoken[3].size() > 100 && spoken[4].find("automatically") != std::string::npos);
    JAGE_CHECK(g.doc().find("language-de")->text() == "Deutsch");
    g.stack.back();
    g.frame(0.5f);
    g.click("language-de");
    JAGE_CHECK(saved == "de" && g.language->current_language() == "de" && g.stack.top() == "main");
    g.stack.clear();
    JAGE_CHECK(run_boot(g.stack, {manifest.boot.back()}, options) && g.stack.top() == "main");
}

// Runs three start screens against the silent null backend and counts the utterances each one starts.
std::vector<std::size_t> spoken_per_step(Game& g, bool narrate) {
    namespace speech = platform::speech;
    speech::select(speech::Backend::Null);
    speech::null_backend::configure({});
    std::vector<speech::Event> events;
    (void)speech::poll(events);
    MenuManifest manifest;
    std::string error;
    JAGE_CHECK(read_manifest(R"({"format":"jage-menus","version":1,"screens":[],"boot":[{"kind":"language","fade":0},
        {"kind":"legal","text":"Copyright 2026","fade":0},{"kind":"photosensitivity","fade":0}]})", manifest, error));
    BootOptions options;
    narrate_boot(options, narrate);
    options.language_chosen = [] { return false; };
    options.choose_language = [](std::string_view) {};
    JAGE_CHECK(run_boot(g.stack, manifest.boot, options));
    std::vector<std::size_t> counts;
    for (const auto* button : {"language-en", "continue", "continue"}) {
        if (!g.stack.depth()) break;
        g.frame(4);
        events.clear();
        (void)speech::poll(events);
        std::size_t started = 0;
        for (const auto& event : events) started += event.type == speech::EventType::Started;
        counts.push_back(started);
        g.click(button);
    }
    speech::shutdown();
    speech::select(speech::Backend::System);
    return counts;
}

JAGE_TEST(boot, start_screens_speak_only_when_narration_is_asked) {
    Game quiet, narrated;
    JAGE_CHECK(spoken_per_step(quiet, false) == std::vector<std::size_t>({0, 0, 0}));
    JAGE_CHECK(spoken_per_step(narrated, true) == std::vector<std::size_t>({1, 1, 1}));
}

JAGE_TEST(boot, a_running_reader_reads_a_start_screen_once) {
    Game g;
    std::vector<std::string> read;
    g.stack.reader_events.speak = [&](std::string_view text) { read.emplace_back(text); };  // stands for a running reader
    JAGE_CHECK(spoken_per_step(g, true) == std::vector<std::size_t>({0, 0, 0}));
    std::size_t legal = 0;
    for (const auto& line : read) legal += line.find("Copyright 2026") != std::string::npos;
    JAGE_CHECK(legal == 1);
    Game quiet;
    quiet.stack.reader_events.speak = [](std::string_view) {};
    JAGE_CHECK(spoken_per_step(quiet, false) == std::vector<std::size_t>({0, 0, 0}));
}

JAGE_TEST(boot, a_client_that_is_no_screen_reader_leaves_system_speech_on) {
    Game g;
    g.stack.reader_events.speak = [](std::string_view) {};  // announcements are taken
    g.stack.reader_events.confirmed = [] { return false; };  // by no screen reader
    JAGE_CHECK(spoken_per_step(g, true) == std::vector<std::size_t>({1, 1, 1}));
}

JAGE_TEST(controller_loss, only_the_last_used_pad_opens_a_counted_modal) {
    Game g;
    ControllerWatch watch;
    watch.enabled = true;
    watch.update(g.stack, {3, 1}, false, 0);
    watch.update(g.stack, {2}, false, 0);
    JAGE_CHECK(g.stack.depth() == 0);
    watch.update(g.stack, {2, -1, true}, false, 0);
    watch.update(g.stack, {0}, false, 0);
    JAGE_CHECK(g.stack.depth() == 0);
    watch.update(g.stack, {3, 0}, false, 0);
    watch.update(g.stack, {2}, false, 0);
    JAGE_CHECK(g.stack.top() == "jage.reconnect" && g.pause.depth() == 1);
    if (!g.stack.depth()) return;
    JAGE_CHECK(g.doc().modal());
    watch.update(g.stack, {6}, true, 0);
    g.frame();
    JAGE_CHECK(g.pause.depth() == 0 && !g.stack.depth());
    watch.update(g.stack, {2}, false, 0);
    g.click("continue");
    JAGE_CHECK(!g.pause.depth());
    g.stack.push("main");
    watch.update(g.stack, {3, 0}, true, 0);
    watch.update(g.stack, {2}, true, 0);
    JAGE_CHECK(g.stack.top() == "main" && g.pause.depth() == 1);
    watch.while_paused = true;
    watch.delay = 1;
    watch.update(g.stack, {3, 0}, true, 0);
    watch.update(g.stack, {2}, true, 0.5f);
    JAGE_CHECK(g.pause.depth() == 1);
    watch.update(g.stack, {3}, true, 1);
    JAGE_CHECK(g.pause.depth() == 1);
    watch.update(g.stack, {2}, true, 1);
    JAGE_CHECK(g.pause.depth() == 2);
    watch.enabled = false;
    watch.update(g.stack, {2}, true, 0);
    g.frame();
    JAGE_CHECK(g.stack.top() == "main" && g.pause.depth() == 1);
}

JAGE_TEST(controller_loss, an_injected_pad_freezes_the_simulation_until_back) {
    Game g;
    ControllerWatch watch;
    watch.enabled = true;
    ecs::World world;
    sim::Simulation simulation(world);
    std::vector<platform::Event> events;
    const auto pad = platform::add_virtual_gamepad();
    JAGE_CHECK(pad != platform::kNoGamepad);
    if (pad == platform::kNoGamepad) return;
    platform::GamepadState state;
    state.buttons[static_cast<int>(platform::GamepadButton::A)] = true;
    JAGE_CHECK(platform::inject_gamepad_state(pad, state));
    (void)platform::poll_events(events);
    const auto input = controller_input();
    JAGE_CHECK(input.used == static_cast<int>(pad));
    ControllerInput worker;
    std::thread([&] { worker = controller_input(); }).join();
    JAGE_CHECK(worker.connected == input.connected && worker.used == input.used);
    watch.update(g.stack, input, false, 0);
    platform::remove_virtual_gamepad(pad);
    (void)platform::poll_events(events);
    watch.update(g.stack, controller_input(), false, 0);
    g.pause.apply(simulation, true);
    JAGE_CHECK(g.stack.top() == "jage.reconnect" && !simulation.paused());
    g.pause.apply(simulation, false);
    JAGE_CHECK(simulation.paused() && g.stack.pause_honoured());
    g.stack.back();
    g.pause.apply(simulation, false);
    JAGE_CHECK(!simulation.paused() && g.pause.depth() == 0);
}

JAGE_TEST(boot, the_crash_notice_and_the_pad_loss_open_in_the_players_language) {
    platform::ScopedTempDir dir("jage-language");
    const auto log = dir.child("player-prev.log");
    JAGE_CHECK(platform::write_text(dir.child("jage-session-running"), R"({"pid":0,"version":"2.1","start":100})"));
    JAGE_CHECK(platform::write_text(log, "last frame\n"));
    PreviousSession previous;
    JAGE_CHECK(previous.begin(dir.path(), "2.2", log));
    Game g;
    JAGE_CHECK(menu_terms(*g.language) && g.language->set_language("de"));
    const auto page = [&] {
        std::string all;
        g.doc().root().visit([&](ui::Element& e) { if (!e.text().empty()) all += e.text() + "|"; });
        return all;
    };
    BootOptions options;
    options.previous = &previous;
    JAGE_CHECK(run_boot(g.stack, {}, options) && g.stack.depth() == 1);
    if (!g.stack.depth()) return;
    const auto notice = page();
    for (const char* text : {"Letzte Sitzung|", "wurde beim letzten Mal unerwartet beendet", "Weiter|"}) JAGE_CHECK(notice.contains(text));
    for (const char* text : {"Previous", "unexpectedly", "Continue", "Confirm", "Back"}) JAGE_CHECK(!notice.contains(text));
    g.click("continue");
    ControllerWatch watch;
    watch.enabled = true;
    watch.update(g.stack, {1, 0}, false, 0);
    watch.update(g.stack, {}, false, 0);
    JAGE_CHECK(g.stack.top() == "jage.reconnect");
    if (g.stack.top() != "jage.reconnect") return;
    const auto lost = page();
    for (const char* text : {"Controller getrennt|", "Verbinde einen Controller", "Weiter|"}) JAGE_CHECK(lost.contains(text));
    for (const char* text : {"disconnected", "Reconnect", "Continue", "Confirm", "Back"}) JAGE_CHECK(!lost.contains(text));
}

JAGE_TEST(previous_session, a_stale_marker_warns_once_and_a_live_writer_keeps_ownership) {
    platform::ScopedTempDir dir("jage-session");
    const auto path = dir.child("jage-session-running");
    const auto log = dir.child("player-prev.log");
    JAGE_CHECK(platform::write_text(path, R"({"pid":0,"version":"2.1","start":100})"));
    JAGE_CHECK(platform::write_text(log, "last frame\n"));
    {
        PreviousSession previous, other;
        const std::uint64_t left = core::game_lines_left_out();
        core::keep_recent_lines({});
        JAGE_CHECK(previous.begin(dir.path(), "2.2", log));
        JAGE_CHECK(core::game_lines_left_out() == left + 1);  // no line of the last run goes into a crash report
        core::stop_recent_lines();
        JAGE_CHECK(previous.unexpected() && previous.version() == "2.1" && previous.start() == 100);
        JAGE_CHECK(!other.begin(dir.path(), "2.2", log) && !other.unexpected());
        Game g;
        BootOptions options;
        options.previous = &previous;
        JAGE_CHECK(run_boot(g.stack, {}, options));
        if (!g.stack.depth()) return;
        JAGE_CHECK(g.doc().find("body")->text().find(log) != std::string::npos);
        g.click("continue");
        JAGE_CHECK(run_boot(g.stack, {}, options) && g.stack.depth() == 0);
    }
    JAGE_CHECK(!platform::exists(path));
    PreviousSession clean;
    JAGE_CHECK(clean.begin(dir.path(), "2.3", log) && !clean.unexpected());
    Game game;
    BootOptions options;
    options.previous = &clean;
    BootStep reserved;
    reserved.kind = reserved.id = "previous";
    JAGE_CHECK(!run_boot(game.stack, {reserved}, options) && game.stack.depth() == 0);
}

struct SavesGame {
    platform::ScopedTempDir dir{"jage-saves"};
    KvStore store;
    SaveSystem saves{store, SaveOptions{}};
    std::string error, title = "Harbour";
    SaveMenuGame game;
    Game g;
    explicit SavesGame() {
        JAGE_CHECK(store.open(dir.path(), error));
        game.capture = [this] {
            SavePayload p;
            p.title = title;
            return p;
        };
        game.apply = [this](const SavePayload& p) {
            JAGE_CHECK(saves.guard().blocked());
            title = p.title;
            return true;
        };
    }
};

JAGE_TEST(save_menus, manual_slots_overwrite_and_delete_only_after_confirmation) {
    SavesGame f;
    auto& g = f.g;
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Save));
    if (!g.stack.depth()) return;
    JAGE_CHECK(g.doc().find("manual-9") && !g.doc().find("auto-0"));
    g.click("manual-0");
    JAGE_CHECK(f.saves.info({}).title == "Harbour");
    f.title = "Island";
    g.click("manual-0");
    JAGE_CHECK(g.stack.top() == "jage.dialog" && g.doc().focused()->name() == "answer-1");
    g.stack.back();
    JAGE_CHECK(f.saves.info({}).title == "Harbour");
    g.click("manual-0");
    g.click("answer-0");
    JAGE_CHECK(f.saves.info({}).title == "Island");
    g.frame();
    g.click("delete-manual-0");
    g.click("answer-0");
    JAGE_CHECK(f.saves.info({}).empty);
    g.stack.pop();
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Load));
    JAGE_CHECK(g.doc().find("empty") && !g.doc().find("manual-0"));
}

JAGE_TEST(save_menus, ring_quicksave_and_unsaved_progress_share_the_load_guard) {
    SavesGame f;
    auto& g = f.g;
    auto& saves = f.saves;
    const auto guard = saves.guard().begin("Cutscene");
    JAGE_CHECK(open_saves(g.stack, saves, f.game, SavePage::Save));
    if (!g.stack.depth()) return;
    g.click("manual-0");
    JAGE_CHECK(g.stack.top() == "jage.dialog" && g.doc().find("body")->text() == "Cutscene" && saves.info({}).empty);
    g.stack.back();
    g.click("quick-0");
    JAGE_CHECK(g.stack.top() == "jage.dialog" && saves.info({SlotKind::Quicksave, 0}).empty);
    g.stack.back();
    JAGE_CHECK(saves.autosave(f.game.capture, "checkpoint", 0, f.error) == SaveResult::Queued);
    saves.guard().end(guard);
    saves.tick(1, 23);
    for (int i = 0; i < 3; ++i) {
        f.title = "Auto " + std::to_string(i);
        JAGE_CHECK(saves.autosave(f.game.capture, "checkpoint", i + 2, f.error) == SaveResult::Saved);
    }
    f.title = "Quick";
    g.click("quick-0");
    g.stack.pop();
    f.title = "Unsaved";
    f.game.dirty = [] { return true; };
    JAGE_CHECK(open_saves(g.stack, saves, f.game, SavePage::Load));
    JAGE_CHECK(g.doc().find("auto-0") && g.doc().find("auto-2") && !g.doc().find("auto-3"));
    g.click("quick-0");
    g.stack.back();
    JAGE_CHECK(f.title == "Unsaved");
    g.click("quick-0");
    g.click("answer-0");
    JAGE_CHECK(f.title == "Quick" && !saves.guard().blocked() && !g.stack.depth());
}

JAGE_TEST(save_menus, a_changed_generation_needs_an_explicit_choice) {
    SavesGame f;
    auto& g = f.g;
    SaveSystem other(f.store, {});
    JAGE_CHECK(f.saves.save({}, *f.game.capture(), 0, f.error) == SaveResult::Saved);
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Save));
    if (!g.stack.depth()) return;
    g.click("manual-0");
    f.title = "Other";
    JAGE_CHECK(other.save({}, *f.game.capture(), 1, f.error) == SaveResult::Saved);
    f.title = "Mine";
    g.click("answer-0");
    JAGE_CHECK(g.stack.top() == "jage.dialog" && g.doc().focused()->name() == "answer-0");
    g.stack.back();
    JAGE_CHECK(f.saves.info({}).title == "Other");
    g.frame();
    g.click("manual-0");
    g.click("answer-1");
    JAGE_CHECK(f.saves.info({}).title == "Mine");
    g.frame();
    g.click("delete-manual-0");
    f.title = "Latest";
    const auto latest = f.game.capture();
    JAGE_CHECK(other.resolve_conflict({}, true, &*latest, 2, f.error));
    g.click("answer-0");
    JAGE_CHECK(f.saves.info({}).title == "Latest");
}
JAGE_TEST(save_menus, a_merge_preserves_both_sides_and_recovery_uses_the_last_good_copy) {
    SavesGame f;
    auto& g = f.g;
    SaveSystem other(f.store, {});
    JAGE_CHECK(f.saves.save({}, *f.game.capture(), 0, f.error) == SaveResult::Saved);
    f.title = "Dock";
    JAGE_CHECK(other.save({}, *f.game.capture(), 1, f.error) == SaveResult::Saved);
    f.title = "Island";
    f.game.merge = [](const SavePayload& mine, const SavePayload& stored) {
        SavePayload merged;
        merged.title = mine.title + " + " + stored.title;
        return merged;
    };
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Save));
    if (!g.stack.depth()) return;
    g.click("manual-0");
    g.click("answer-3");
    JAGE_CHECK(f.saves.info({}).title == "Island + Dock");
    g.stack.back();
    JAGE_CHECK(f.store.put("save/manual/0", "{bad", f.error));
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Load));
    g.click("manual-0");
    JAGE_CHECK(f.title == "Dock" && g.stack.top() == "jage.dialog" && !f.saves.guard().blocked());
}

JAGE_TEST(save_menus, failed_apply_releases_the_guard_and_keeps_the_load_page) {
    SavesGame f;
    auto& g = f.g;
    f.game.apply = [](const SavePayload&) { return false; };
    JAGE_CHECK(f.saves.save({}, *f.game.capture(), 0, f.error) == SaveResult::Saved);
    JAGE_CHECK(open_saves(g.stack, f.saves, f.game, SavePage::Load));
    if (!g.stack.depth()) return;
    g.click("manual-0");
    JAGE_CHECK(g.stack.top() == "jage.dialog" && !f.saves.guard().blocked());
    g.stack.back();
    JAGE_CHECK(g.stack.top() == "jage.load");
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
