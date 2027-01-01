#include "menu_game.hpp"
#include "jage/framework/accessibility.hpp"
#include "jage/framework/credits.hpp"
#include "jage/framework/dialogs.hpp"
#include "jage/framework/menu_assets.hpp"
#include "jage/framework/settings_screen.hpp"
#include "jage/framework/settings.hpp"
#include "java_fake.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/framework/standard_settings.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/java.hpp"
#include "jage/test/test.hpp"
#include "jage/test/csharp.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/check.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/vocabulary.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>

namespace {
using namespace jage;
using namespace jage::framework;

JAGE_TEST(settings_screen, embedded_menu_translations_match_the_files_with_all_voice_rows) {
    for (const auto* name : {"source.json", "en.json", "de.json"}) {
        const auto file = std::string{"loc/"} + name;
        std::string source;
        JAGE_CHECK(platform::read_text("engine/framework/assets/" + file, source));
        const auto embedded = menu_asset("ui/menus/" + file);
        JAGE_CHECK(embedded.find("audio.chat.player4") != std::string_view::npos);
        JAGE_CHECK(embedded == source);
    }
}

JAGE_TEST(settings_screen, root_transition_controls_removal) {
    Game g;
    g.files["main.xml"] = R"(<UI><Style src="fade.uss"/><Button name="a"/></UI>)";
    g.files["fade.uss"] = R"(:root { opacity: 1; transition: opacity 200ms linear, color 100ms linear; }
        .jage-screen--exiting { opacity: 0; color: red; }
        Button { transition: opacity 2s; }
        .jage-screen--exiting Button { opacity: 0; })";
    JAGE_CHECK(g.stack.push("main"));
    JAGE_CHECK(g.stack.pop());
    JAGE_CHECK(g.stack.depth() == 1 && g.pause.depth() == 1);
    if (!g.stack.depth()) return;
    JAGE_CHECK(g.doc().root().has_class("jage-screen--exiting"));
    g.frame(0.12f);
    JAGE_CHECK(g.stack.depth() == 1);
    g.frame(0.09f);
    JAGE_CHECK(g.stack.depth() == 0 && g.pause.depth() == 0);
    g.files["fade.uss"] = ".jage-screen--exiting { opacity: 0; transition: opacity 0ms; }";
    JAGE_CHECK(g.stack.push("main") && g.stack.pop() && !g.stack.depth());
}

JAGE_TEST(settings_screen, paused_move_uses_one_interface_voice) {
    auto& audio = audio::engine();
    audio::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(audio.start(desc, error));
    audio.set_paused(true);
    Game g;
    JAGE_CHECK(g.stack.push("main"));
    g.frame();
    audio.frame(0.4);
    audio.frame(0.4);
    JAGE_CHECK(audio.stats().voices == 0);
    g.doc().set_focus_visible(true);
    g.doc().focus(g.doc().find("b"));
    g.frame();
    audio.frame(0.01);
    const auto* group = audio.group(audio.find_group("jage.ui.move"));
    JAGE_CHECK(group && group->params.ignore_pause && group->params.bus == "interface");
    JAGE_CHECK(group && group->params.spatial == audio::SpatialMode::TwoD);
    JAGE_CHECK(audio.stats().real == 1);
    g.click("b");
    audio.frame(0.01);
    JAGE_CHECK(audio.stats().voices == 1);
    audio.stop();
}
JAGE_TEST(settings_screen, dialogs_are_modal_localized_and_answer_after_exit) {
    Game g;
    JAGE_CHECK(g.stack.push("main"));
    auto& lower = g.doc();
    auto project = std::make_shared<text::LocalizationSource>();
    (void)project->define("game.delete");
    (void)project->define("jage.cancel");
    (void)project->add_language("en");
    (void)project->add_language("de");
    project->tables["en"].entry("game.delete").value = "Delete save?";
    project->tables["de"].entry("game.delete").value = "Spielstand löschen?";
    project->tables["de"].entry("jage.cancel").value = "Behalten";
    g.language->add_source(project);
    JAGE_CHECK(g.language->set_language("en"));
    Dialog remove;
    remove.title = "game.delete";
    remove.body = "jage.settings.ask";
    remove.destructive = true;
    int calls = 0;
    bool result = false;
    auto reply = [&](bool yes) { ++calls; result = yes; JAGE_CHECK(g.stack.top() == "main"); };
    JAGE_CHECK(confirm(g.stack, remove, reply));
    if (g.stack.depth() != 2) return;
    auto& doc = g.doc();
    JAGE_CHECK(doc.modal() && !lower.root().enabled() && doc.find("dimmer")->box().world.width == 800);
    JAGE_CHECK(!lower.submit(*lower.find("a")) && lower.root().has_class("jage-screen--covered"));
    JAGE_CHECK(doc.focused() == doc.find("answer-1"));
    JAGE_CHECK(!doc.navigate(*doc.focused(), ui::NavigationDirection::Up));
    JAGE_CHECK(doc.find("title")->text() == "Delete save?" && doc.find("answer-0")->text() == "Confirm");
    JAGE_CHECK(g.language->set_language("de"));
    g.frame();
    JAGE_CHECK(doc.find("title")->text() == "Spielstand löschen?");
    JAGE_CHECK(doc.find("body")->text() == "Diesen Tab auf die Standardwerte zurücksetzen?");
    JAGE_CHECK(doc.find("answer-0")->text() == "Bestätigen" && doc.find("answer-1")->text() == "Behalten");
    g.click("answer-0");
    JAGE_CHECK(result && calls == 1 && lower.root().enabled());
    JAGE_CHECK(confirm(g.stack, remove, reply) && g.stack.back());
    JAGE_CHECK(!result && calls == 2);
    remove.seconds = 15;
    JAGE_CHECK(confirm(g.stack, remove, reply));
    g.frame(14.5f);
    JAGE_CHECK(calls == 2 && g.doc().find("countdown")->text() == "Verbleibende Sekunden 1");
    g.frame(0.5f);
    JAGE_CHECK(!result && calls == 3 && g.stack.depth() == 1);
    Dialog pick;
    pick.title = "jage.settings.title";
    int answer = -2;
    JAGE_CHECK(message(g.stack, pick, [&](int value) { answer = value; }));
    g.click("answer-0");
    JAGE_CHECK(answer == 0);
    JAGE_CHECK(!choose(g.stack, pick, {}));
    pick.answers = {"jage.back", "jage.ok", "jage.group.game", "jage.group.controls"};
    JAGE_CHECK(choose(g.stack, pick, [&](int value) { answer = value; }));
    g.click("answer-3");
    JAGE_CHECK(answer == 3);
    pick.answers.emplace_back("jage.ok");
    JAGE_CHECK(!choose(g.stack, pick, {}) && g.stack.depth() == 1);
}

struct Profile {
    test::TempDir temp{"jage-settings-screen"};
    std::string product = platform::application_name();
    Profile() { platform::set_application_name(platform::file_name(temp.path())); }
    ~Profile() {
        const auto path = platform::persistent_data_path();
        (void)platform::remove_file(platform::join(path, "preferences.json"));
        (void)platform::remove_directory(path);
        platform::set_application_name(product);
    }
};

JAGE_TEST(settings_screen, generated_profile_tabs_live_apply_and_confirmed_resets) {
    Profile isolation;
    for (auto profile : {std::string("desktop"), std::string("handheld")}) {
        Game g(profile);
        std::string error;
        JAGE_CHECK(g.registry.declare(R"({"format":"jage-settings","version":1,"settings":[
          {"key":"game.sound","group":"game","type":"bool","default":false,"label":"jage.group.audio","hint":"controls.vibration.hint"},
          {"key":"game.speed","group":"game","type":"range","min":0,"max":100,"step":10,"unit":"%","default":30},
          {"key":"game.quality","group":"game","type":"choice","choices":[{"value":"no","term":"jage.settings.off"},{"value":"yes","term":"jage.settings.on"}],"default":"no","apply":"confirm"},
          {"key":"game.beta","group":"game","type":"bool","default":false,"apply":"restart"},
          {"key":"controls.jump","type":"binding","map":"play","action":"Jump","device":"Keyboard","slot":0,"group":"controls","default":"<Keyboard>/space"},
          {"key":"display.mode","group":"display","type":"bool","default":false,"profiles":["desktop"]}
        ]})", "test", error));
        int applied = 0;
        SettingDesc volume;
        volume.key = "audio.mute.master";
        volume.group = "audio";
        volume.on_apply = [&](const SettingValue&) { ++applied; };
        JAGE_CHECK(g.registry.add(volume, "test", error));
        g.stack.bind(&g.registry);
        JAGE_CHECK(open_settings(g.stack, "game"));
        if (!g.stack.depth()) continue;
        auto& doc = g.doc();
        JAGE_CHECK(doc.focused() == doc.find("tab.game"));
        JAGE_CHECK((doc.find("tab.display") != nullptr) == (profile == "desktop"));
        JAGE_CHECK((doc.find("display.mode") != nullptr) == (profile == "desktop"));
        JAGE_CHECK(doc.find("controls.jump")->text() == "<Keyboard>/space");
        JAGE_CHECK(doc.find("note.game.beta")->style().display != ui::Display::None);
        JAGE_CHECK(doc.find("apply")->style().display == ui::Display::None);
        JAGE_CHECK(doc.find("game.sound")->box().world.width > 0);
        doc.focus(doc.find("game.sound"));
        g.frame();
        JAGE_CHECK(doc.find("hint")->text() == "Enable vibration on the active controller.");
        JAGE_CHECK(g.language->set_language("de"));
        g.frame();
        JAGE_CHECK(doc.find("label.game.sound")->text() == "Ton" && doc.find("tab.game")->text() == "Spiel");
        JAGE_CHECK(doc.find("game.quality")->attribute("choices") == "Aus,Ein");
        JAGE_CHECK(doc.find("hint")->text() == "Aktiviere Vibration am aktiven Controller.");
        g.click("game.sound");
        JAGE_CHECK(std::get<bool>(*g.registry.get("game.sound")));
        doc.focus(doc.find("game.speed"));
        doc.key_down({ui::Key::Right});
        JAGE_CHECK(std::get<double>(*g.registry.get("game.speed")) == 40 && doc.find("value.game.speed")->text() == "40%");
        doc.focus(doc.find("game.quality"));
        doc.key_down({ui::Key::Right});
        g.frame();
        (void)doc.update();
        JAGE_CHECK(g.registry.pending() && doc.find("apply")->style().display != ui::Display::None);
        g.click("apply");
        JAGE_CHECK(!g.registry.pending() && std::get<std::int64_t>(g.registry.find("game.quality")->applied) == 1);
        g.click("tab.audio");
        doc.focus(doc.find("tab.audio"));
        (void)doc.key_down({ui::Key::Down});
        JAGE_CHECK(doc.focused() == doc.find("audio.mute.master"));
        (void)doc.key_down({ui::Key::Up});
        JAGE_CHECK(doc.focused() == doc.find("tab.audio"));
        g.click("audio.mute.master");
        JAGE_CHECK(applied == 1);
        g.click("restore-group");
        JAGE_CHECK(g.stack.top() == "jage.dialog" && g.stack.back());
        JAGE_CHECK(applied == 1);
        g.click("restore-group");
        g.click("answer-0");
        JAGE_CHECK(applied == 2 && std::get<bool>(*g.registry.get("game.sound")));
        g.click("restore-all");
        g.click("answer-0");
        JAGE_CHECK(!std::get<bool>(*g.registry.get("game.sound")) && g.registry.pending());
        JAGE_CHECK(g.stack.back() && !g.registry.pending());
        g.registry.reset();
        JAGE_CHECK(g.registry.apply());
    }
}

JAGE_TEST(settings_screen, a_binding_row_is_a_button_for_a_presenter_and_its_message_stays_until_the_player_moves) {
    Profile isolation;
    Game g;
    std::string error;
    JAGE_CHECK(g.registry.declare(R"({"format":"jage-settings","version":1,"settings":[
      {"key":"controls.jump","type":"binding","map":"play","action":"Jump","device":"Keyboard","slot":0,"group":"controls","default":"<Keyboard>/space","hint":"controls.vibration.hint"},
      {"key":"controls.next","type":"bool","group":"controls","default":false,"hint":"controls.invert_y.hint"}
    ]})", "test", error));
    g.stack.bind(&g.registry);
    g.stack.listening_rows = true;
    JAGE_CHECK(open_settings(g.stack, "controls"));
    if (!g.stack.depth()) return;
    auto& doc = g.doc();
    auto* row = doc.find("controls.jump");
    auto* hint = doc.find("hint");
    JAGE_CHECK(row && row->type() == "Button" && row->has_class("jage-settings__binding") && row->attribute("data-jage-path") == "<Keyboard>/space");
    if (!row) return;
    doc.focus(row);
    g.frame();
    const std::string about = hint->text();
    JAGE_CHECK(about == "Enable vibration on the active controller.");
    g.click("controls.jump");
    JAGE_CHECK(std::get<std::string>(*g.registry.get("controls.jump")) == "<Keyboard>/space");
    JAGE_CHECK(g.registry.set("controls.jump", "<Keyboard>/j", error));
    g.frame();
    JAGE_CHECK(row->attribute("data-jage-path") == "<Keyboard>/j");
    // what a screen reader says of the row is the name the presenter gave it
    row->set_attribute("tooltip", "J");
    std::string value;
    for (const auto& node : reader_tree(doc, &g.registry)) if (node.role == "binding") value = node.value;
    JAGE_CHECK(value == "J");

    const auto say = [&](std::string_view state) {
        hint->set_attribute("data-jage-status", state);
        hint->set_attribute("loc", "");
        hint->set_text("Listening");
        g.frame();
    };
    say("listening");
    doc.focus(doc.find("controls.next"));
    g.frame();
    JAGE_CHECK(hint->text() == "Listening");
    doc.focus(row);
    say("shown");
    g.frame();
    JAGE_CHECK(hint->text() == "Listening");
    doc.focus(doc.find("controls.next"));
    g.frame();
    JAGE_CHECK(hint->text() != "Listening" && hint->text() != about && hint->attribute("data-jage-status").empty());
    say("shown");
    doc.focus(row);
    g.frame();
    JAGE_CHECK(hint->text() == about);
    // a press gives a row the focus and starts its message in one frame
    for (const bool listens : {false, true}) {
        doc.focus(doc.find("controls.next"));
        g.frame();
        JAGE_CHECK(hint->text() != "Listening");
        doc.focus(row);
        if (listens) say("listening");
        say("shown");
        g.frame();
        JAGE_CHECK(hint->text() == "Listening");
    }
}

JAGE_TEST(settings_screen, a_text_row_keeps_the_line_that_was_typed) {
    Profile isolation;
    std::string error;
    {
        Game g;
        JAGE_CHECK(g.registry.declare(R"({"format":"jage-settings","version":1,"settings":[
          {"key":"player.name","type":"text","default":"","max_length":5}]})", "test", error));
        JAGE_CHECK(!g.registry.set("player.name", "two\nlines", error) && error == "expected one line of text");
        g.stack.bind(&g.registry);
        JAGE_CHECK(open_settings(g.stack, "game"));
        if (!g.stack.depth()) return;
        auto& doc = g.doc();
        auto* field = doc.find("player.name");
        JAGE_CHECK(field != nullptr && field->type() == "TextField" && field->text().empty());
        if (field == nullptr) return;
        doc.focus(field);
        doc.text_input("\xC3\x84nne and more");
        JAGE_CHECK(std::get<std::string>(*g.registry.get("player.name")).empty());
        doc.key_down({ui::Key::Enter});
        g.frame();
        JAGE_CHECK(std::get<std::string>(*g.registry.get("player.name")) == "\xC3\x84nne ");
        JAGE_CHECK(g.registry.save());
    }
    Settings again;
    JAGE_CHECK(again.declare(R"({"format":"jage-settings","version":1,"settings":[{"key":"player.name","type":"text","default":""}]})", "test", error));
    again.load();
    JAGE_CHECK(std::get<std::string>(*again.get("player.name")) == "\xC3\x84nne ");
}

JAGE_TEST(settings_screen, the_engines_quality_tiers_have_names_and_a_projects_tier_shows_its_own) {
    Profile isolation;
    Game g;
    std::string error;
    JAGE_CHECK(g.registry.declare(R"({"format":"jage-settings","version":1,"settings":[
      {"key":"graphics.tier","type":"choice","group":"graphics","choices":[{"value":"low","term":"low"},{"value":"deck","term":"deck"},{"value":"medium","term":"medium"},{"value":"high","term":"high"},{"value":"harbour","term":"harbour"}],"default":"low"}
    ]})", "test", error));
    g.stack.bind(&g.registry);
    JAGE_CHECK(open_settings(g.stack, "graphics"));
    if (!g.stack.depth()) return;
    JAGE_CHECK(g.doc().find("graphics.tier")->attribute("choices") == "Low,Handheld,Medium,High,harbour");
    JAGE_CHECK(g.language->set_language("de"));
    g.frame();
    JAGE_CHECK(g.doc().find("graphics.tier")->attribute("choices") == "Niedrig,Handheld,Mittel,Hoch,harbour");
}

JAGE_TEST(settings_screen, a_dialog_takes_a_title_that_is_a_text) {
    Game g;
    JAGE_CHECK(g.stack.push("main"));
    Dialog named;
    named.title = "Already in use: Play / Move";
    named.titled = true;
    named.answers = {"jage.cancel"};
    JAGE_CHECK(choose(g.stack, named, {}));
    JAGE_CHECK(g.doc().find("title")->text() == named.title && g.doc().find("title")->attribute("loc").empty());
}

JAGE_TEST(settings_screen, a_row_page_with_a_part_the_engine_leaves_out_still_opens) {
    struct Said {
        void* user = nullptr;
        core::DiagnosticSink before = core::diagnostic_sink(&user);
        std::vector<std::string> warnings;
        Said() {
            core::set_diagnostic_sink([](const core::Diagnostic& d, void* self) {
                if (d.severity == core::Severity::Warning) static_cast<Said*>(self)->warnings.emplace_back(d.message);
            }, this);
        }
        ~Said() { core::set_diagnostic_sink(before, user); }
        Said(const Said&) = delete;
        Said& operator=(const Said&) = delete;
    };
    Profile isolation;
    Game g;
    std::string error;
    SettingDesc row;
    row.key = "accessibility.reduced_motion";
    row.label = "jage.group.accessibility";
    JAGE_CHECK(g.registry.add(row, "test", error));
    g.stack.bind(&g.registry);
    g.files["ui/menus/bool.xml"] = "<VisualElement class=\"custom\">\n<Label name=\"label\"/>\n<Label name=\"row.badge\"/>\n<Toggle name=\"control\"/></VisualElement>";
    Said said;
    for (int times = 0; times < 2; ++times) {
        JAGE_CHECK(open_settings(g.stack));
        if (!g.stack.depth()) return;
        JAGE_CHECK(g.doc().find("row.accessibility.reduced_motion")->has_class("custom"));
        g.stack.clear();
        g.frame();
    }
    JAGE_CHECK(std::ranges::count_if(said.warnings, [](const std::string& text) { return text.starts_with("ui/menus/bool.xml:3: the name \"row.badge\""); }) == 1);
}

JAGE_TEST(settings_screen, custom_templates_bindings_and_reduced_motion) {
    Profile isolation;
    Game g;
    std::string error;
    SettingDesc row;
    row.key = "accessibility.reduced_motion";
    row.label = "jage.group.accessibility";
    JAGE_CHECK(g.registry.add(row, "test", error));
    g.stack.bind(&g.registry);
    g.files["ui/menus/bool.xml"] = R"(<VisualElement class="custom"><Label name="label"/><Toggle name="control"/></VisualElement>)";
    JAGE_CHECK(open_settings(g.stack));
    if (!g.stack.depth()) return;
    JAGE_CHECK(g.doc().find("row.accessibility.reduced_motion")->has_class("custom"));
    (void)g.doc().key_down({ui::Key::Escape});
    g.frame();
    JAGE_CHECK(!g.stack.depth());
    g.files["main.xml"] = R"(<UI><Style src="fade.uss"/><Toggle name="motion" bind="settings:accessibility.reduced_motion"/></UI>)";
    g.files["fade.uss"] = ":root { transition: opacity 1s; } .jage-reduced-motion { opacity: 0.8; } .jage-screen--exiting { opacity: 0; }";
    JAGE_CHECK(g.stack.push("main"));
    g.click("motion");
    JAGE_CHECK(std::get<bool>(*g.registry.get(row.key)) && g.doc().root().has_class("jage-reduced-motion"));
    g.frame();
    JAGE_CHECK(!g.doc().has_active_transitions());
    JAGE_CHECK(g.registry.set(row.key, "false", error));
    g.frame();
    JAGE_CHECK(!g.doc().find("motion")->checked());
    g.click("motion");
    JAGE_CHECK(g.stack.pop() && !g.stack.depth());
}

JAGE_TEST(settings_screen, feedback_priority_overrides_and_motor_stop) {
    Game g;
    std::vector<std::string> events;
    std::vector<float> motors;
    auto& feedback = g.stack.feedback;
    feedback.play = [&](std::string_view event) { events.emplace_back(event); };
    feedback.gamepad = [] { return 2u; };
    feedback.rumble = [&](std::uint32_t slot, float low, float) { JAGE_CHECK(slot == 2); motors.push_back(low); };
    feedback.sounds["confirm"] = "press";
    g.files["main.xml"] = R"(<UI><Button name="a" sound-click="custom"/><Button name="b"/><Slider name="s" sound-change="slide"/></UI>)";
    JAGE_CHECK(g.stack.push("main"));
    g.frame();
    g.click("a");
    g.click("b");
    g.doc().focus(g.doc().find("s"));
    g.doc().key_down({ui::Key::Right});
    g.frame();
    g.frame(0.2f);
    feedback.request(Cue::Open, {});
    feedback.request(Cue::Error, {});
    feedback.update(0, false);
    JAGE_CHECK(g.stack.back());
    g.frame();
    const std::vector<std::string> expected{"jage.ui.open", "custom", "press", "slide", "jage.ui.error", "jage.ui.back"};
    JAGE_CHECK(events == expected);
    JAGE_CHECK(motors.size() == 3 && motors.front() > 0 && motors.back() == 0);
    feedback.request(Cue::Error, {});
    feedback.update(0, true);
    JAGE_CHECK(motors.back() > 0);
    feedback.update(0, false);
    JAGE_CHECK(motors.back() == 0);
}

// The schema and `jage ui check` know the sound attribute of every cue, and the menus' own classes and terms.
JAGE_TEST(settings_screen, the_words_of_the_menus_are_known_to_the_check) {
    Feedback feedback;
    std::string played;
    feedback.play = [&](std::string_view event) { played = event; };
    for (const Cue cue : {Cue::Move, Cue::Tick, Cue::Open, Cue::Back, Cue::Confirm, Cue::Error}) {
        feedback.request(cue, {});
        feedback.update(0, false);
        const std::string attribute = "sound-" + played.substr(std::min(played.size(), std::string_view("jage.ui.").size()));
        JAGE_CHECK(ui::attribute_info("Button", attribute) != nullptr);
    }
    const test::TempDir dir("menu-words");
    ui::UiCheck found;
    std::string error;
    JAGE_CHECK(platform::write_text(dir.path() + "/project.json", "{}") && platform::create_directories(dir.path() + "/assets"));
    JAGE_CHECK(platform::write_text(dir.path() + "/assets/menu.xml", "<UI><Button class=\"jage-menu__button jage-menu__buton\" loc=\"jage.settings.title\"/></UI>"));
    JAGE_CHECK(ui::check_ui(dir.path(), found, error));
    JAGE_CHECK(found.findings.size() == 1 && found.findings[0].message.find("jage-menu__buton (did you mean jage-menu__button?)") != std::string::npos);
    // a project that replaces the menus' own files gets no word about what they hold
    JAGE_CHECK(platform::write_text(dir.path() + "/assets/menu.xml", "<UI/>"));
    for (const char* name : {"binding-key", "binding", "bool", "boot", "choice", "credits", "dialog", "lobby-room", "lobby", "range", "reconnect", "saves", "settings", "text"}) {
        const std::string file = std::string("ui/menus/") + name + ".xml";
        JAGE_CHECK(!menu_asset(file).empty() && platform::create_directories(dir.path() + "/assets/ui/menus") && platform::write_text(dir.path() + "/assets/" + file, menu_asset(file)));
    }
    JAGE_CHECK(ui::check_ui(dir.path(), found, error) && found.findings.empty());
    for (const ui::UiFinding& f : found.findings) std::printf("    %s:%d: %s\n", f.file.c_str(), f.place.line, f.message.c_str());
}

JAGE_TEST(settings_screen, theme_sounds_play_once_through_feedback_including_cancel) {
    Game g;
    std::vector<std::string> played;
    g.stack.feedback.play = [&](std::string_view id) { played.emplace_back(id); };
    g.files["main.xml"] = R"(<UI><Button name="a"/><Button name="b"/><Button name="quiet" class="quiet"/></UI>)";
    JAGE_CHECK(g.stack.push("main"));
    JAGE_CHECK(!g.doc().sounds_enabled());
    JAGE_CHECK(g.doc().add_stylesheet(":root { sound-focus: theme/focus; sound-confirm: theme/confirm; sound-cancel: theme/cancel; } .quiet { sound-confirm: none; }", "theme#sounds"));
    g.frame();
    played.clear();
    int doc_sounds = 0;
    g.doc().on_sound = [&](const ui::Element&, ui::UiSoundEvent, std::string_view, std::string_view) { ++doc_sounds; };
    g.click("a");
    JAGE_CHECK(doc_sounds == 0 && played == std::vector<std::string>{"theme/confirm"});
    played.clear();
    g.click("quiet");
    JAGE_CHECK(doc_sounds == 0 && played.empty());
    g.doc().set_focus_visible(true);
    g.doc().focus(g.doc().find("b"));
    g.frame();
    JAGE_CHECK(doc_sounds == 0 && played == std::vector<std::string>{"theme/focus"});
    played.clear();
    g.doc().key_down({ui::Key::Escape});
    g.frame();
    JAGE_CHECK(doc_sounds == 0 && played == std::vector<std::string>{"theme/cancel"});
}
#include "accessibility_cases.hpp"

JAGE_TEST(settings_screen, credits_open_from_the_menu_read_aloud_and_go_back) {
    Game g;
    g.files["ui/credits.json"] = R"({"format":"jage-credits","version":1,"title":"Quiet Valley","sections":[{"title":"Harbour","roles":[{"role":"Music","names":["Ada"]}]}]})";
    JAGE_CHECK(g.stack.push("main") && open_credits(g.stack));
    if (g.stack.depth() != 2) return;
    g.frame();
    auto& doc = g.doc();
    JAGE_CHECK(doc.modal() && doc.focused() == doc.find("credits-page"));
    std::vector<std::string> said;
    ScreenReader reader;
    reader.speak = [&](std::string_view line) { said.emplace_back(line); };
    reader.update(doc, nullptr, "Credits", true);
    JAGE_CHECK(said.size() == 1 && said[0] == "Quiet Valley, Harbour, Music, Ada, Made with JAGE Engine");
    // Back is the hint alone, in the game's language
    JAGE_CHECK(doc.find("jage-confirm")->style().display == ui::Display::None && doc.find("jage-back")->text() == "Back");
    JAGE_CHECK(g.language->set_language("de"));
    g.frame();
    JAGE_CHECK(doc.find("jage-back")->text() == "Zurück" && doc.find("credits-engine")->text() == ui::kEngineLine);
    JAGE_CHECK(g.stack.back() && g.stack.top() == "main");
}

JAGE_TEST(settings_screen, rolling_credits_wrap_and_fade_above_back) {
    Game g;
    std::string error;
    // The test game also asks for 200 percent, beyond the standard menu's last step.
    JAGE_CHECK(g.registry.declare(R"({"format":"jage-settings","version":1,"settings":[
        {"key":"accessibility.text_size","type":"range","min":100,"max":200,"step":25,"default":100}]})", "menu", error));
    g.stack.bind(&g.registry);
    const std::string credits = R"({"format":"jage-credits","version":1,"title":"Am Meer","sections":[
        {"title":"Gestaltung","names":["Figuren","Landschaft","Licht","Kleidung","Bewegung","Kamera"]},
        {"title":"Ton","names":["Stimmen","Musik","Geräusche","Aufnahme","Schnitt","Mischung"]},
        {"title":"Mitwirkung","names":["Übersetzung","Lektorat","Sprachtests","Untertitel","Danke!",
        "Wir danken allen, die uns beim Spielen der ersten Fassungen mit ihren Beobachtungen und Vorschlägen geholfen haben, die Geschichte und die Welt am Meer zu gestalten."]}]})";
    const ui::PictureScope picture;
    auto fonts = std::make_shared<ui::FontSet>();
    JAGE_CHECK(ui::load_default_fonts(*fonts, error));
    ui::Painter painter(fonts);
    auto check = [&](ui::Document& doc, std::string_view button, bool mobile = false) {
        auto* page = doc.find("credits-page");
        auto* back = doc.find(button);
        const auto lines = doc.query(".jage-credits__line");
        JAGE_CHECK(page && back && lines.size() >= 2);
        if (!page || !back || lines.size() < 2) return;
        doc.set_measure(painter.measure());
        doc.set_pixel_grid(1);
        if (mobile) doc.set_size(390, 844);
        else doc.set_size(1280, 720);
        const float margin = mobile ? 22.0f : doc.width() * 0.05f;
        for (int percent : {175, 100, 150, 200}) {
            doc.scroll_by(*page, -page->box().scroll_y);
            JAGE_CHECK(g.registry.set("accessibility.text_size", std::to_string(percent), error));
            apply_readability(doc, &g.registry);
            (void)doc.update();
            const auto view = page->box().world;
            const float bottom = view.y + view.height;
            const float fade = ui::style_number(*page, "--jage-scroll-fade");
            const auto& line = lines.back()->box().world;
            JAGE_CHECK(lines.back()->style().font_size >= 22.0f * static_cast<float>(percent) / 100);
            JAGE_CHECK(line.height > lines.front()->box().world.height && line.width <= view.width);
            doc.scroll_by(*page, line.y + line.height / 2 - (bottom - fade / 2));
            (void)doc.update();
            const float distance = bottom - (line.y + line.height / 2);
            JAGE_CHECK(page->box().scroll_y > 0 && distance > 0 && distance < fade);
            const auto row = back->box().world;
            JAGE_CHECK(row.x >= 0 && row.width > 0 && row.height > 0 && row.x + row.width <= doc.width() && row.y + row.height <= doc.height());
            JAGE_CHECK(page->style().overflow == ui::Overflow::Hidden && (mobile ? row.y + row.height <= view.y : bottom <= row.y));
            // Bring the whole sentence into view.
            doc.scroll_by(*page, line.y + line.height / 2 - (view.y + view.height / 2));
            (void)doc.update();
            fonts->settle();
            ui::DrawList list;
            painter.paint(doc, list);
            float left = doc.width(), right = 0;
            for (const auto& v : list.vertices()) {
                if (v.mode != static_cast<std::uint32_t>(ui::DrawMode::Text) || v.y < line.y || v.y >= line.y + line.height) continue;
                // render_outline_sdf pads each side by the radius plus one atlas texel.
                const float padding = v.p0 + v.p0 / ui::kDefaultFaceSdfRadius - v.p1;
                left = std::min(left, v.x + padding);
                right = std::max(right, v.x - padding);
            }
            std::printf("    %.0f wide, text %d%%, column %.0f to %.0f, glyphs %.2f to %.2f\n",
                        double(doc.width()), percent, double(line.x), double(line.x + line.width), double(left), double(right));
            JAGE_CHECK(line.x == margin && line.x + line.width == doc.width() - margin);
            JAGE_CHECK(left < right && left >= margin && right <= doc.width() - margin);
        }
    };
    g.files["ui/credits.json"] = credits;
    JAGE_CHECK(open_credits(g.stack) && g.language->set_language("de"));
    if (!g.stack.depth()) return;
    g.frame();
    check(g.doc(), "jage-back");
    JAGE_CHECK(g.doc().find("jage-back") && g.doc().find("jage-back")->text() == "Zurück");
    for (const std::string name : {"game", "2d", "portrait"}) {
        const bool mobile = name == "portrait";
        const auto folder = mobile ? "engine/player/tests/fixtures/portrait/assets/ui/" : "templates/" + name + "/assets/ui/";
        ui::Document doc;
        std::string xml;
        if (mobile) {
            std::string sheet;
            JAGE_CHECK(platform::read_text(folder + "app.uss", sheet) && doc.add_stylesheet(sheet, "app.uss"));
        }
        JAGE_CHECK(platform::read_text(folder + "credits.xml", xml));
        JAGE_CHECK(doc.load_markup(xml, "credits.xml", [&](std::string_view path, std::string& data) {
            if (path == ui::kCreditsFile) { data = credits; return true; }
            return platform::read_text(folder + std::string(path), data);
        }));
        check(doc, "credits-back", mobile);
    }
}

// Every row of the starter's main menu keeps the distance of the row above it, in every shipped theme
JAGE_TEST(settings_screen, the_starters_main_menu_keeps_one_gap_between_its_rows) {
    const std::string assets = "engine/framework/starter/assets/ui/";
    for (const std::string theme : {"base", "sci-fi", "fantasy", "minimal", "pixel", "mobile"}) {
        AccessibleGame g;
        std::string colours, sheet;
        JAGE_CHECK(platform::read_text(assets + "menus/main.xml", g.files["main.xml"]) && g.stack.push("main"));
        JAGE_CHECK(platform::read_text(assets + "themes/" + theme + ".uss", colours) && g.doc().add_stylesheet(colours, theme));
        JAGE_CHECK(platform::read_text(assets + "menus/starter.uss", sheet) && g.doc().add_stylesheet(sheet, "starter"));
        g.frame();
        g.frame();
        const auto* play = g.doc().find("play");
        const auto* options = g.doc().find("options");
        const auto* credits = g.doc().find("credits");
        JAGE_CHECK(play && options && credits);
        if (!play || !options || !credits) return;
        const auto above = play->box().world, row = options->box().world, last = credits->box().world;
        const float gap = row.y - (above.y + above.height);
        JAGE_CHECK(gap > 0 && std::abs(last.y - (row.y + row.height) - gap) < 0.01f);
    }
}

// Hover, focus and press recolour a menu item in every shipped theme; its box, frame, text size and scale stay, and no shape is drawn
JAGE_TEST(settings_screen, a_menu_item_is_marked_by_its_colours_alone) {
    for (const std::string theme : {"", "base", "sci-fi", "fantasy", "minimal", "pixel", "mobile"}) {
        AccessibleGame g;
        g.files["main.xml"] = R"(<UI><Button name="a" class="jage-menu__button" text="Options"/><Button name="b" class="jage-menu__button starter__primary" text="Play"/></UI>)";
        JAGE_CHECK(g.stack.push("main"));
        std::string css;
        if (!theme.empty()) JAGE_CHECK(platform::read_text("engine/framework/starter/assets/ui/themes/" + theme + ".uss", css) && g.doc().add_stylesheet(css, theme));
        for (const auto* name : {"a", "b"}) {
            auto* item = g.doc().find(name);
            if (!item) return;
            g.doc().focus(nullptr);
            g.frame();
            g.frame();
            const ui::ComputedStyle rest = item->style();
            const auto box = item->box().world;
            for (const auto state : {ui::Pseudo::Hover, ui::Pseudo::Focus, ui::Pseudo::Active}) {
                if (state == ui::Pseudo::Focus) g.doc().focus(item);
                else item->set_pseudo(state, true);
                g.frame();
                g.frame();
                const auto& now = item->style();
                const auto at = item->box().world;
                JAGE_CHECK(!(now.background_color == rest.background_color));
                for (int side = 0; side < 4; ++side) {
                    JAGE_CHECK(now.border_color[side] == now.background_color);
                    JAGE_CHECK(now.border_width[side] == rest.border_width[side]);
                }
                JAGE_CHECK(at.x == box.x && at.y == box.y && at.width == box.width && at.height == box.height);
                JAGE_CHECK(now.font_size == rest.font_size && now.scale_x == 1 && now.scale_y == 1);
                ui::DrawList shapes;
                g.doc().paint_decoration(*item, shapes, at);
                JAGE_CHECK(shapes.triangle_count() == 0);
                if (state == ui::Pseudo::Focus) g.doc().focus(nullptr);
                else item->set_pseudo(state, false);
            }
        }
    }
    AccessibleGame high;
    high.files["main.xml"] = R"(<UI><Button name="a" class="jage-menu__button" text="Options"/></UI>)";
    high.set("accessibility.contrast", "high");
    JAGE_CHECK(high.stack.push("main"));
    high.doc().focus(high.doc().find("a"));
    high.frame();
    high.frame();
    const auto& framed = high.doc().find("a")->style();
    JAGE_CHECK(!(framed.border_color[0] == framed.background_color));
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
