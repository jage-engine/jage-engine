#include "jage/framework/menu_stack.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/sim/run.hpp"
#include "jage/test/test.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace jage;
using namespace jage::framework;

constexpr auto manifest = R"({"format":"jage-menus","version":1,"start":"main","pause":"pause","screens":[
    {"id":"main","markup":"main.xml","default_focus":"play","back":"ignore"},
    {"id":"pause","markup":"pause.xml","pauses":true,"overlay":true},
    {"id":"options","markup":"options.xml"}]})";

JAGE_TEST(menu_stack, focus_visibility_callbacks_and_closed_cost) {
    MenuManifest defs;
    std::string error;
    JAGE_CHECK(read_manifest(manifest, defs, error));
    PauseRequests pause;
    std::map<int, std::unique_ptr<ui::Document>> docs;
    int next = 0;
    MenuHost host;
    host.open = [&](const ScreenDesc&, int order) {
        auto& doc = docs[++next];
        doc = std::make_unique<ui::Document>();
        doc->set_size(640, 480);
        JAGE_CHECK(doc->load_markup(R"(<UI><Button name="play" text="Play"/><Button name="other" text="Other"/></UI>)"));
        JAGE_CHECK(order >= 1000 && order < 2000);
        return ScreenView{doc.get(), static_cast<std::uint64_t>(next)};
    };
    host.close = [&](ScreenView view) { docs.erase(static_cast<int>(view.handle)); };
    std::string trace;
    for (auto& screen : defs.screens) {
        screen.handler = [&](ScreenEvent event, std::string_view id, ScreenView, std::uint64_t) {
            trace += std::string(id) + std::to_string(static_cast<unsigned>(event)) + " ";
            return BackAnswer::Default;
        };
    }
    MenuStack stack(pause, std::move(host));
    JAGE_CHECK(stack.install(defs));
    JAGE_CHECK(stack.push("main"));
    auto* doc = stack.view().document;
    if (!doc) { JAGE_CHECK(false); return; }
    JAGE_CHECK(doc->focused() && doc->focused() == doc->find("play"));
    doc->focus(doc->find("other"));
    JAGE_CHECK(stack.push("pause"));
    JAGE_CHECK(!doc->root().enabled() && pause.depth() == 1 && stack.depth() == 2);
    JAGE_CHECK(stack.view().document && stack.view().document->modal());
    JAGE_CHECK(stack.dump().find("other") != std::string::npos);
    JAGE_CHECK(stack.back() && doc->focused() && doc->focused() == doc->find("other"));
    JAGE_CHECK(!stack.back() && stack.depth() == 1);
    stack.clear();
    JAGE_CHECK(trace == "main0 main1 main2 pause0 pause1 pause5 pause4 main3 main5 main4 ");
    JAGE_CHECK(docs.empty() && pause.depth() == 0);
    for (int i = 0; i < 1000; ++i) stack.update(0.016f);
    JAGE_CHECK(next == 2 && docs.empty() && !stack.view().document);
    JAGE_CHECK(stack.back() && stack.top() == "pause");
    JAGE_CHECK(stack.replace("main") && pause.depth() == 0 && stack.depth() == 1);
    doc = stack.view().document;
    if (!doc) { JAGE_CHECK(false); return; }
    doc->focus(doc->find("other"));
    JAGE_CHECK(stack.push("options"));
    (void)doc->update(0);
    JAGE_CHECK(doc->root().style().display == ui::Display::None);
    doc->find("other")->set_enabled(false);
    JAGE_CHECK(stack.push("pause") && !stack.pop_to("absent") && stack.pop_to("main"));
    JAGE_CHECK(doc->focused() == doc->find("play") && stack.depth() == 1 && pause.depth() == 0);
    stack.clear();
}

JAGE_TEST(menu_stack, a_hidden_control_is_passed_over_without_a_word_in_the_log) {
    MenuManifest defs;
    std::string error;
    JAGE_CHECK(read_manifest(manifest, defs, error));
    std::vector<std::unique_ptr<ui::Document>> docs;
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) {
        auto& doc = docs.emplace_back(std::make_unique<ui::Document>());
        doc->set_size(640, 480);
        JAGE_CHECK(doc->load_markup(R"(<UI><Button name="play" text="Play" style="display: none"/><Button name="other" text="Other"/><Button name="third" text="Third"/></UI>)"));
        return ScreenView{doc.get(), static_cast<std::uint64_t>(docs.size())};
    };
    std::vector<std::string> messages;
    void* old_user = nullptr;
    const core::DiagnosticSink old = core::diagnostic_sink(&old_user);
    core::replace_diagnostic_sink([](const core::Diagnostic& d, void* user) { static_cast<std::vector<std::string>*>(user)->emplace_back(d.message); }, &messages);
    PauseRequests pause;
    MenuStack stack(pause, std::move(host));
    JAGE_CHECK(stack.install(defs) && stack.push("main"));
    auto* doc = stack.view().document;
    if (doc != nullptr) {
        JAGE_CHECK(doc->focused() != nullptr && doc->focused() == doc->find("other"));
        // the control that had the focus is hidden while another screen covers it
        doc->focus(doc->find("third"));
        JAGE_CHECK(stack.push("pause"));
        doc->find("third")->set_inline_property("display", "none");
        JAGE_CHECK(stack.pop() && doc->focused() != nullptr && doc->focused() == doc->find("other"));
        stack.update(0.016f);
    }
    core::replace_diagnostic_sink(old, old_user);
    for (const std::string& m : messages) std::printf("    %s\n", m.c_str());
    JAGE_CHECK(doc != nullptr && messages.empty());
    stack.clear();
}

JAGE_TEST(menu_stack, ordered_reentrancy_and_bad_descriptors) {
    MenuManifest defs;
    std::string error;
    JAGE_CHECK(read_manifest(manifest, defs, error));
    for (auto bad : {R"({"format":"jage-menus","version":2,"screens":[]})",
                     R"({"format":"jage-menus","version":1,"screens":[{"id":"a","markup":"../lost"}]})",
                     R"({"format":"jage-menus","version":1,"screens":[{"id":"a","markup":"a"},{"id":"a","markup":"b"}]})",
                     R"({"format":"jage-menus","version":1,"screens":[],"pause":"lost"})"})
        JAGE_CHECK(!read_manifest(bad, defs, error) && !error.empty());
    PauseRequests pause;
    MenuStack stack(pause);
    defs.screens.front().handler = [&](ScreenEvent event, std::string_view, ScreenView, std::uint64_t args) {
        if (event == ScreenEvent::Enter && args == 42) {
            JAGE_CHECK(stack.push("options") && stack.replace("pause") && stack.top() == "main");
        }
        return BackAnswer::Default;
    };
    JAGE_CHECK(stack.install(defs) && !stack.install(defs));
    JAGE_CHECK(!stack.push("unknown") && stack.push("main", 42) && stack.top() == "pause");
    JAGE_CHECK(stack.depth() == 2 && pause.depth() == 1 && stack.pop() && stack.top() == "main");
}

JAGE_TEST(pause, counted_remote_and_existing_pause) {
    ecs::World world;
    sim::Simulation sim(world);
    PauseRequests requests;
    const auto a = requests.acquire("map");
    requests.apply(sim, true);
    JAGE_CHECK(!sim.paused() && !requests.honoured(a));
    const auto b = requests.acquire("private", true);
    requests.apply(sim, true);
    JAGE_CHECK(sim.paused() && requests.honoured(b) && !requests.honoured(a));
    requests.apply(sim, false);
    JAGE_CHECK(requests.honoured(a) && requests.release(b) && !requests.release(b));
    requests.apply(sim, false);
    JAGE_CHECK(sim.paused());
    requests.apply(sim, true);
    JAGE_CHECK(!sim.paused());
    sim.pause(true);
    requests.apply(sim, false);
    JAGE_CHECK(requests.release(a));
    requests.apply(sim, false);
    JAGE_CHECK(sim.paused() && !requests.honoured());
}

sim::Recording record(bool paused) {
    std::string error;
    ecs::World world;
    sim::Simulation simulation(world, 100);
    auto scenario = sim::create_scenario("multirate", simulation, world, 3, 32, error);
    sim::Recording recording;
    auto recorder = sim::Recorder::start(simulation, scenario.get(), {}, error);
    JAGE_CHECK(scenario && recorder);
    if (!recorder) return recording;
    core::json::Value input;
    core::json::ParseError problem;
    JAGE_CHECK(core::json::parse(R"({"op":"create","components":{"MultirateBody":{"px":3,"py":-3},"MultirateDrive":{}}})", input, problem));
    PauseRequests requests;
    MenuStack stack(requests);
    MenuManifest defs;
    JAGE_CHECK(read_manifest(manifest, defs, error) && stack.install(defs));
    for (int frame = 0; frame < (paused ? 150 : 100); ++frame) {
        if (paused && frame == 25) JAGE_CHECK(stack.open_pause());
        if (paused && frame == 75) JAGE_CHECK(stack.pop());
        requests.apply(simulation, false);
        if (!stack.depth() && simulation.step() % 10 == 0) JAGE_CHECK(sim::record_input(world, input, error));
        const auto result = simulation.frame(10'000'000);
        JAGE_CHECK(result.steps == (stack.depth() ? 0u : 1u));
    }
    JAGE_CHECK(recorder->finish(recording, error));
    return recording;
}

JAGE_TEST(pause, fifty_paused_frames_replay_the_same_step_inputs) {
    auto paused = record(true);
    auto plain = record(false);
    JAGE_CHECK(paused.manifest.last_step == 100 && paused.manifest.input_steps == 10);
    JAGE_CHECK(plain.manifest.final_hash == paused.manifest.final_hash);
    std::string error;
    auto replay = sim::Replay::open(std::move(paused), {}, error);
    JAGE_CHECK(replay && replay->build(error));
    if (!replay || !replay->world()) return;
    (void)replay->run_to_end();
    JAGE_CHECK(!replay->diverged() && replay->checked_steps() == 100 && replay->applied_inputs() == 10);
    JAGE_CHECK(ecs::world_hash(*replay->world()) == plain.manifest.final_hash);
}

JAGE_TEST(menu_stack, handheld_text_field_requests_steam_keyboard_and_handles_submit_cancel_focus_password_and_fallback) {
    PauseRequests pause;
    PlatformServices services;
    bool handheld = true, allow_open = true, open = false, answered = false;
    int show_count = 0, dismiss_count = 0;
    TextInputRequest seen{};
    TextInputReply pending{};
    SteamGateway gw;
    gw.user = [] { return PlatformUser{"1", "DeckUser", 1}; };
    gw.text_input.handheld = [&] { return handheld; };
    gw.text_input.show = [&](const TextInputRequest& req) {
        if (!allow_open) return false;
        ++show_count;
        seen = req;
        open = true;
        answered = false;
        return true;
    };
    gw.text_input.poll = [&](TextInputReply& out) {
        if (!open || !answered) return false;
        open = false;
        out = pending;
        return true;
    };
    gw.text_input.dismiss = [&] {
        if (open) { open = false; ++dismiss_count; }
    };
    services.steam(std::move(gw));

    jage::ui::Document doc;
    doc.set_size(640, 480);
    JAGE_CHECK(doc.load_markup(
        R"(<UI>)"
        R"(<Button name="start" text="Start" style="width: 120px; height: 32px"/>)"
        R"(<TextField name="captain" text="Init" placeholder="Captain name" max-length="16" style="width: 240px; height: 32px"/>)"
        R"(<TextField name="ship" text="Endeavour" style="width: 240px; height: 32px"/>)"
        R"(<TextField name="secret" password="true" text="oldpass" placeholder="Password" style="width: 240px; height: 32px"/>)"
        R"(<TextField name="notes" multiline="true" text="line1" style="width: 240px; height: 64px"/>)"
        R"(</UI>)"));
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    stack.bind(&services);
    std::vector<std::string> cues;
    stack.feedback.play = [&](std::string_view cue) { cues.emplace_back(cue); };
    std::vector<std::string> fallbacks;
    stack.on_text_input_fallback = [&](jage::ui::Document&, jage::ui::Element& el) { fallbacks.emplace_back(el.name()); };

    ScreenDesc desc;
    desc.id = "profile";
    desc.markup = "profile.xml";
    desc.default_focus = "start";
    JAGE_CHECK(stack.register_screen(desc) && stack.push("profile"));
    JAGE_CHECK(!open && show_count == 0 && doc.focused() == doc.find("start"));

    // 1. Successful entry: focusing TextField opens Steam keyboard, blur during overlay returns focus without re-opening loop
    int changes = 0, confirms = 0;
    auto* captain = doc.find("captain");
    JAGE_CHECK(captain != nullptr);
    captain->on_change = [&](jage::ui::Element&) { ++changes; };
    captain->on_confirm = [&](jage::ui::Element&) { ++confirms; };
    doc.focus(captain);
    JAGE_CHECK(open && show_count == 1 && seen.mode == TextInputMode::SingleLine && seen.initial == "Init" && seen.description == "Captain name" && seen.max_chars == 16 && seen.width > 0);
    doc.focus(nullptr);  // overlay takes focus away while open
    pending = {true, "Blackbeard"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && captain->text() == "Blackbeard" && changes == 1 && confirms == 1);
    JAGE_CHECK(doc.focused() == captain && doc.focus_visible() && show_count == 1);  // focus returned, no re-open loop
    JAGE_CHECK(!cues.empty() && cues.back() == "jage.ui.confirm");

    // 2. Cancellation: preserves original text, fires no change/confirm, returns focus without popping screen
    auto* ship = doc.find("ship");
    JAGE_CHECK(ship != nullptr);
    int ship_changes = 0, ship_confirms = 0;
    ship->on_change = [&](jage::ui::Element&) { ++ship_changes; };
    ship->on_confirm = [&](jage::ui::Element&) { ++ship_confirms; };
    doc.focus(ship);
    JAGE_CHECK(open && show_count == 2 && seen.initial == "Endeavour");
    doc.focus(nullptr);
    pending = {false, "DiscardMe"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && ship->text() == "Endeavour" && ship_changes == 0 && ship_confirms == 0);
    JAGE_CHECK(stack.depth() == 1 && doc.focused() == ship && show_count == 2);
    JAGE_CHECK(!cues.empty() && cues.back() == "jage.ui.back");
    // Explicit request re-opens on the still-focused field
    JAGE_CHECK(stack.request_text_input() == PlatformResult::Ok && open && show_count == 3);
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && doc.focused() == ship);

    // 3. Protected password field: sends Password mode with empty initial, preserves on cancel, updates & stays masked on submit
    auto* secret = doc.find("secret");
    JAGE_CHECK(secret != nullptr && secret->password_protected());
    doc.focus(secret);
    JAGE_CHECK(open && seen.mode == TextInputMode::Password && seen.initial.empty() && services.text_input_protected());
    pending = {false, "wrong"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && secret->text() == "oldpass" && secret->display_text().find("oldpass") == std::string::npos);
    JAGE_CHECK(stack.request_text_input() == PlatformResult::Ok && open && seen.initial.empty());
    pending = {true, "newpass"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && secret->text() == "newpass" && secret->display_text().find("newpass") == std::string::npos);
    JAGE_CHECK(doc.focused() == secret);

    // 4. Multiline field requests MultiLine mode
    auto* notes = doc.find("notes");
    JAGE_CHECK(notes != nullptr);
    doc.focus(notes);
    JAGE_CHECK(open && seen.mode == TextInputMode::MultiLine);
    pending = {true, "line1\nline2"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && notes->text() == "line1\nline2");

    // 5. Fallback when provider refuses or is unavailable: focus stays on field and fallback fires, typing still works
    allow_open = false;
    doc.focus(captain);
    JAGE_CHECK(!open && fallbacks.size() == 1 && fallbacks.back() == "captain" && doc.focused() == captain);
    doc.text_input("!");
    JAGE_CHECK(captain->text() == "Blackbeard!");
    // Bug: an Enter that confirmed the field asked for the keyboard once more, so the fallback ran twice
    jage::ui::KeyEvent pad_confirm;
    pad_confirm.key = jage::ui::Key::Enter;
    pad_confirm.offered = pad_confirm.from_gamepad = true;
    JAGE_CHECK(doc.key_down(pad_confirm) && fallbacks.size() == 2 && confirms == 2);
    services.text_input({});
    JAGE_CHECK(stack.request_text_input() == PlatformResult::NotSupported && fallbacks.size() == 3 && doc.focused() == captain);

    // 6. Non-handheld desktop session does not auto-open keyboard on focus
    allow_open = true;
    handheld = false;
    SteamGateway desk;
    desk.text_input.handheld = [&] { return handheld; };
    desk.text_input.show = [&](const TextInputRequest& req) { ++show_count; seen = req; open = true; return true; };
    desk.text_input.poll = [&](TextInputReply& out) { if (!open || !answered) return false; open = false; out = pending; return true; };
    desk.text_input.dismiss = [&] { if (open) { open = false; ++dismiss_count; } };
    services.steam(std::move(desk));
    const int before_desk = show_count;
    doc.focus(ship);
    JAGE_CHECK(!open && show_count == before_desk);

    // 7. Closing screen while keyboard active dismisses provider cleanly
    handheld = true;
    doc.focus(captain);
    JAGE_CHECK(open);
    JAGE_CHECK(stack.pop() && !open && dismiss_count == 1 && stack.depth() == 0);
}


// Bug: the keyboard was asked for by the style of the last pass, so a field in a box shown in the same step had the focus and no keyboard
JAGE_TEST(menu_stack, the_handheld_keyboard_opens_for_a_field_focused_in_the_step_that_shows_its_box) {
    PauseRequests pause;
    PlatformServices services;
    bool open = false, handheld = true;
    int shown = 0, dismissed = 0;
    TextInputRequest seen{};
    SteamGateway gw;
    gw.text_input.handheld = [&] { return handheld; };
    gw.text_input.show = [&](const TextInputRequest& req) { ++shown; seen = req; open = true; return true; };
    gw.text_input.poll = [](TextInputReply&) { return false; };
    gw.text_input.dismiss = [&] { if (std::exchange(open, false)) ++dismissed; };
    services.steam(std::move(gw));

    jage::ui::Document doc;
    doc.set_size(640, 480);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="start" text="Start" style="width: 120px; height: 32px"/>
        <VisualElement name="chat" style="display: none">
            <TextField name="line" text="Hello" style="width: 240px; height: 32px"/>
            <NumberField name="amount" value="5" low="0" high="100" style="width: 160px; height: 32px"/>
        </VisualElement></UI>)"));
    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    stack.bind(&services);
    ScreenDesc desc;
    desc.id = "game";
    desc.markup = "game.xml";
    desc.default_focus = "start";
    JAGE_CHECK(stack.register_screen(desc) && stack.push("game"));
    auto *start = doc.find("start"), *chat = doc.find("chat"), *line = doc.find("line"), *amount = doc.find("amount");
    if (!start || !chat || !line || !amount) { JAGE_CHECK(false); return; }
    const auto show = [&](bool on) { chat->set_inline_property("display", on ? "flex" : "none"); };
    const auto close = [&] { doc.focus(start); show(false); (void)doc.update(0); };

    show(true);
    doc.focus(line);
    stack.update(0.016f);
    std::printf("    shown and focused: asked %d times, box %d x %d at y %d, text '%s'\n", shown, seen.width, seen.height, seen.y, seen.initial.c_str());
    JAGE_CHECK(open && shown == 1 && doc.focused() == line && seen.initial == "Hello" && seen.width == 240 && seen.height == 32 && seen.y >= 32);
    stack.update(0.016f);
    JAGE_CHECK(open && shown == 1 && dismissed == 0);

    // hidden again in the same step, or left for another control: nobody waits for a keyboard
    close();
    JAGE_CHECK(!open && dismissed == 1);
    show(true);
    doc.focus(line);
    show(false);
    stack.update(0.016f);
    JAGE_CHECK(!open && shown == 1 && doc.focused() == start);
    show(true);
    doc.focus(line);
    doc.focus(start);
    stack.update(0.016f);
    stack.update(0.016f);
    JAGE_CHECK(!open && shown == 1 && doc.focused() == start);

    // a number field's pad gives way to the keyboard
    close();
    show(true);
    doc.focus(amount);
    stack.update(0.016f);
    (void)doc.update(0);
    std::printf("    number field: asked %d times, box %d wide, text '%s', pads %zu\n", shown, seen.width, seen.initial.c_str(), doc.query(".jage-number-pad").size());
    JAGE_CHECK(open && shown == 2 && doc.focused() == amount && seen.width == 160 && seen.initial == "5" && doc.query(".jage-number-pad").empty());

    // a field added in the step has no box either
    close();
    show(true);
    (void)doc.update(0);
    auto& added = chat->add(jage::ui::make_element("TextField"));
    added.set_inline_style("width: 200px; height: 32px");
    doc.focus(&added);
    stack.update(0.016f);
    JAGE_CHECK(open && shown == 3 && seen.width == 200);

    // a screen that leaves in the pass takes its field with it, after the pass
    close();
    std::size_t depth = 0;
    line->set_inline_property("width", "250px");
    line->on_geometry_changed = [&](jage::ui::Element&, const jage::ui::Rect&, const jage::ui::Rect&) { (void)stack.pop(); depth = stack.depth(); };
    show(true);
    doc.focus(line);
    stack.update(0.016f);
    JAGE_CHECK(!open && shown == 3 && depth == 1 && stack.depth() == 0);
    line->on_geometry_changed = nullptr;

    // a game that asks itself, outside a handheld session, with a provider and without one
    JAGE_CHECK(stack.push("game"));
    close();
    handheld = false;
    show(true);
    doc.focus(line);
    JAGE_CHECK(stack.request_text_input() == PlatformResult::Ok);
    stack.update(0.016f);
    JAGE_CHECK(open && shown == 4 && seen.width == 250);
    close();
    stack.bind(static_cast<PlatformServices*>(nullptr));
    int fallbacks = 0;
    float width = 0;
    stack.on_text_input_fallback = [&](jage::ui::Document&, jage::ui::Element& e) { ++fallbacks; width = e.box().world.width; };
    show(true);
    doc.focus(line);
    JAGE_CHECK(stack.request_text_input() == PlatformResult::NotSupported && fallbacks == 0);
    stack.update(0.016f);
    stack.update(0.016f);
    JAGE_CHECK(fallbacks == 1 && width == 250 && doc.focused() == line);
}

JAGE_TEST(menu_stack, handheld_keyboard_covers_number_field_bindings_reopen_field_lifetime_and_removal) {
    PauseRequests pause;
    PlatformServices services;
    bool open = false, answered = false, handheld = true;
    int show_count = 0, dismiss_count = 0;
    TextInputRequest seen{};
    TextInputReply pending{};

    SteamGateway gw;
    gw.text_input.handheld = [&] { return handheld; };
    gw.text_input.show = [&](const TextInputRequest& req) {
        ++show_count;
        seen = req;
        open = true;
        answered = false;
        return true;
    };
    gw.text_input.poll = [&](TextInputReply& out) {
        if (!open || !answered) return false;
        open = false;
        out = pending;
        return true;
    };
    gw.text_input.dismiss = [&] {
        if (open) ++dismiss_count;
        open = false;
    };
    services.steam(std::move(gw));

    jage::ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        R"(<UI>)"
        R"(<Button name="start" text="Start" style="width: 120px; height: 32px"/>)"
        R"(<TextField name="captain" text="Init" bind="captain" style="width: 160px; height: 32px"/>)"
        R"(<TextField name="delayed" text="Old" is-delayed="true" bind="delayed" style="width: 160px; height: 32px"/>)"
        R"(<NumberField name="gold" value="5" low="0" high="100" decimal-places="1" bind="gold" style="width: 160px; height: 32px"/>)"
        R"(<TextField name="notes" multiline="true" style="width: 160px; height: 48px"/>)"
        R"(<TextField name="removable" text="Temp" style="width: 160px; height: 32px"/>)"
        R"(</UI>)"));
    auto source = std::make_shared<jage::ui::JsonSource>(
        jage::core::json::Object{{"captain", "Init"}, {"delayed", "Old"}, {"gold", 5.0}});
    doc.set_data_source(source);
    doc.set_size(400, 320);
    JAGE_CHECK(doc.update());

    MenuHost host;
    host.open = [&](const ScreenDesc&, int) { return ScreenView{&doc, 1}; };
    MenuStack stack(pause, std::move(host));
    stack.bind(&services);
    std::vector<std::string> cues;
    stack.feedback.play = [&](std::string_view sound) { cues.emplace_back(sound); };

    ScreenDesc desc;
    desc.id = "form";
    desc.markup = "form.xml";
    desc.default_focus = "start";
    JAGE_CHECK(stack.register_screen(desc) && stack.push("form"));

    // Bound TextField writes data source and fires on_text_changed, on_change and on_confirm.
    auto* captain = doc.find("captain");
    auto* delayed = doc.find("delayed");
    auto* gold = doc.find("gold");
    auto* start = doc.find("start");
    auto* notes = doc.find("notes");
    auto* removable = doc.find("removable");
    JAGE_CHECK(captain && delayed && gold && start && notes && removable);
    int cap_text_changed = 0, cap_changed = 0, cap_confirmed = 0;
    captain->on_text_changed = [&](jage::ui::Element&) { ++cap_text_changed; };
    captain->on_change = [&](jage::ui::Element&) { ++cap_changed; };
    captain->on_confirm = [&](jage::ui::Element&) { ++cap_confirmed; };
    doc.focus(captain);
    JAGE_CHECK(open && show_count == 1);
    pending = {true, "Drake"};
    answered = true;
    stack.update(0.016f);
    jage::core::json::Value bound;
    JAGE_CHECK(!open && captain->text() == "Drake" && cap_text_changed == 1 && cap_changed == 1 && cap_confirmed == 1);
    JAGE_CHECK(source->get("captain", bound) && bound.type() == jage::core::json::Type::String && bound.as_string() == "Drake");

    // Delayed bound TextField also writes its binding on submit.
    doc.focus(delayed);
    JAGE_CHECK(open);
    pending = {true, "Fresh"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && delayed->text() == "Fresh");
    JAGE_CHECK(source->get("delayed", bound) && bound.as_string() == "Fresh");

    // NumberField validates low/high/decimal-places, writes binding, closes its pad and keeps value after focus leaves.
    int gold_changes = 0, gold_confirms = 0;
    gold->on_change = [&](jage::ui::Element&) { ++gold_changes; };
    gold->on_confirm = [&](jage::ui::Element&) { ++gold_confirms; };
    doc.focus(gold);
    JAGE_CHECK(open);
    pending = {true, "42.5"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && gold->value() == 42.5 && gold_changes == 1 && gold_confirms == 1);
    JAGE_CHECK(source->get("gold", bound) && bound.as_double() == 42.5);
    doc.focus(start);
    JAGE_CHECK(gold->value() == 42.5 && source->get("gold", bound) && bound.as_double() == 42.5);

    // Out-of-range and excessive-decimal NumberField submissions are refused without confirming.
    doc.focus(gold);
    JAGE_CHECK(open);
    cues.clear();
    pending = {true, "999"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && gold->value() == 42.5 && gold_confirms == 1 && !cues.empty() && cues.back() == "jage.ui.error");
    JAGE_CHECK(stack.request_text_input() == PlatformResult::Ok && open);
    pending = {true, "12.345"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && gold->value() == 42.5 && gold_confirms == 1);

    // Overwriting root trickle handlers (as C# el_listen / el_listen_trickle do) must not disable keyboard reopen.
    doc.root().on_key_trickle = nullptr;
    doc.root().on_navigation_trickle = nullptr;

    // After cancel, physical keyboard Enter confirms single-line fields and inserts newlines in multiline fields;
    // gamepad Enter, NavigationEvent::Submit and tapping the focused field re-open without running on_confirm.
    doc.focus(captain);
    JAGE_CHECK(open);
    pending = {false, "Discard"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && doc.focused() == captain && cap_confirmed == 1);

    jage::ui::KeyEvent kb_enter;
    kb_enter.key = jage::ui::Key::Enter;
    JAGE_CHECK(doc.key_down(kb_enter) && !open && cap_confirmed == 2);

    jage::ui::KeyEvent pad_enter;
    pad_enter.key = jage::ui::Key::Enter;
    pad_enter.offered = true;
    pad_enter.from_gamepad = true;
    JAGE_CHECK(doc.key_down(pad_enter) && open && cap_confirmed == 2);
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && cap_confirmed == 2);

    jage::ui::NavigationEvent nav;
    nav.kind = jage::ui::NavigationEvent::Kind::Submit;
    nav.target = captain;
    JAGE_CHECK(doc.dispatch(nav) && open && cap_confirmed == 2);
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && cap_confirmed == 2);

    // Multiline field: physical keyboard Enter inserts a newline; gamepad Enter re-opens the keyboard without inserting.
    doc.focus(notes);
    JAGE_CHECK(open);
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && doc.focused() == notes);
    doc.text_input("a");
    JAGE_CHECK(doc.key_down(kb_enter) && !open);
    doc.text_input("b");
    JAGE_CHECK(notes->text() == "a\nb");
    JAGE_CHECK(doc.key_down(pad_enter) && open && notes->text() == "a\nb");
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open);

    // Tapping a focused NumberField after cancel re-opens the Steam keyboard instead of the in-game number pad.
    doc.focus(gold);
    JAGE_CHECK(open && doc.query(".jage-number-pad").empty());
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && doc.focused() == gold && doc.query(".jage-number-pad").empty());
    JAGE_CHECK(doc.update());
    const jage::ui::Rect gb = gold->box().world;
    jage::ui::PointerEvent gtap;
    gtap.button = jage::ui::PointerButton::Left;
    gtap.x = gb.x + gb.width * 0.5f;
    gtap.y = gb.y + gb.height * 0.5f;
    doc.pointer_down(gtap);
    doc.pointer_up(gtap);
    JAGE_CHECK(open && doc.query(".jage-number-pad").empty() && gold_confirms == 1);
    pending = {true, "55.5"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && gold->value() == 55.5 && gold_confirms == 2);

    // Tapping a focused TextField after cancel also re-opens the Steam keyboard.
    doc.focus(captain);
    JAGE_CHECK(open);
    pending = {false, ""};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && doc.focused() == captain);
    JAGE_CHECK(doc.update());
    const jage::ui::Rect cb = captain->box().world;
    jage::ui::PointerEvent tap;
    tap.button = jage::ui::PointerButton::Left;
    tap.x = cb.x + cb.width * 0.5f;
    tap.y = cb.y + cb.height * 0.5f;
    doc.pointer_down(tap);
    doc.pointer_up(tap);
    JAGE_CHECK(open && cap_confirmed == 2);

    // Focusing another field dismisses the first keyboard and opens the second immediately (no Busy).
    const int dismiss_before = dismiss_count;
    doc.focus(delayed);
    JAGE_CHECK(open && dismiss_count == dismiss_before + 1 && seen.initial == "Fresh");
    pending = {true, "Switched"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && delayed->text() == "Switched" && captain->text() == "Drake");

    // Hiding, disabling or removing a field while the keyboard is open dismisses it and ignores any stale reply.
    doc.focus(captain);
    JAGE_CHECK(open);
    const int d_hide = dismiss_count;
    captain->set_inline_property("display", "none");
    JAGE_CHECK(doc.update());
    pending = {true, "Ghost"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && dismiss_count == d_hide + 1 && captain->text() == "Drake");
    captain->remove_inline_property("display");
    JAGE_CHECK(doc.update());

    doc.focus(captain);
    JAGE_CHECK(open);
    const int d_dis = dismiss_count;
    captain->set_enabled(false);
    stack.update(0.016f);
    JAGE_CHECK(!open && dismiss_count == d_dis + 1);
    captain->set_enabled(true);

    // Handler removing the field inside on_change stops dispatch safely and never calls on_confirm on freed storage.
    bool removed_confirmed = false;
    removable->on_change = [&](jage::ui::Element& el) { (void)doc.root().remove(&el); };
    removable->on_confirm = [&](jage::ui::Element&) { removed_confirmed = true; };
    doc.focus(removable);
    JAGE_CHECK(open);
    pending = {true, "Bye"};
    answered = true;
    stack.update(0.016f);
    JAGE_CHECK(!open && !removed_confirmed && doc.find("removable") == nullptr);

    // Removing an open field directly before update dismisses its keyboard cleanly.
    doc.focus(delayed);
    JAGE_CHECK(open);
    const int d_rm = dismiss_count;
    JAGE_CHECK(doc.root().remove(delayed));
    stack.update(0.016f);
    JAGE_CHECK(!open && dismiss_count == d_rm + 1);

    // Native handler popping the screen inside submit_text_entry defers close while apply_text_input is busy.
    std::string closed_value;
    int destroyed = 0;
    std::vector<std::unique_ptr<jage::ui::Document>> owned;
    PauseRequests pop_pause;
    MenuHost pop_host;
    pop_host.open = [&](const ScreenDesc& dsc, int) {
        auto d = std::make_unique<jage::ui::Document>();
        if (!d->load_markup(R"(<UI><Button name="ok" text="Ok" style="width: 80px; height: 32px"/><TextField name="bye" placeholder="Bye" style="width: 160px; height: 32px"/></UI>)", dsc.id))
            return ScreenView{};
        d->set_size(400.0f, 320.0f);
        (void)d->update();
        ScreenView v{d.get(), static_cast<std::uint64_t>(owned.size() + 1)};
        owned.push_back(std::move(d));
        return v;
    };
    pop_host.close = [&](ScreenView v) {
        if (v.handle > 0 && static_cast<std::size_t>(v.handle) <= owned.size() && owned[static_cast<std::size_t>(v.handle - 1)]) {
            owned[static_cast<std::size_t>(v.handle - 1)].reset();
            ++destroyed;
        }
    };
    MenuStack pop_stack(pop_pause, std::move(pop_host));
    pop_stack.bind(&services);
    ScreenDesc closing;
    closing.id = "closing";
    closing.markup = "closing.xml";
    closing.default_focus = "ok";
    JAGE_CHECK(pop_stack.register_screen(closing) && pop_stack.push("closing"));
    auto* pop_doc = pop_stack.view().document;
    JAGE_CHECK(pop_doc != nullptr);
    auto* bye = pop_doc->find("bye");
    JAGE_CHECK(bye != nullptr);
    bye->on_confirm = [&](jage::ui::Element& el) {
        closed_value = el.text();
        (void)pop_stack.pop();
        JAGE_CHECK(destroyed == 0);
    };
    pop_doc->focus(bye);
    JAGE_CHECK(open);
    pending = {true, "Done"};
    answered = true;
    pop_stack.update(0.016f);
    JAGE_CHECK(!open && closed_value == "Done" && pop_stack.depth() == 0 && destroyed == 1);
}

}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
