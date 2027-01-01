#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/window_host.hpp"

namespace ui = jage::ui;
namespace p = jage::platform;

namespace {

p::Event key_down(p::Key key, bool command) {
    p::Event e;
    e.type = p::EventType::KeyDown;
    e.key = key;
    e.mods.super = command;
    return e;
}

}  // namespace

JAGE_TEST(window_host, a_headless_host_paints_a_change_once_idles_without_a_paint_runs_shortcuts_and_writes_a_screenshot) {
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.headless = true;
    desc.stylesheets = {std::string(JAGE_UI_FIXTURES) + "/theme.uss"};
    ui::WindowHost host(desc);
    std::string error;
    if (!host.init(error)) { std::printf("    init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    std::vector<std::string> ran;
    ui::WindowHostHooks hooks;
    hooks.shortcut = [&](const ui::Shortcut& s) { ran.push_back(ui::shortcut_text(s, true)); return s.ctrl && s.key == "n"; };
    host.set_hooks(std::move(hooks));
    host.set_size(160, 100);
    ui::HostWindow& w = host.main_window();
    JAGE_CHECK(w.window == 0 && w.width == 160 && w.height == 100 && host.theme_text().find(".red {") != std::string::npos);
    ui::Element& box = w.doc->root().add(ui::make_element("VisualElement"));
    box.set_attribute("class", "box red");
    box.set_attribute("tooltip", "a red box");
    ui::Element& field = w.doc->root().add(ui::make_element("TextField"));
    field.set_name("field");

    // the first frame paints, an unchanged one does not, and the idle wait is the heartbeat
    JAGE_CHECK(host.frame(0.016f) && host.repaints() == 1 && host.painted() && host.idle_wait(0.5) == 0);
    JAGE_CHECK(host.frame(0.016f) && host.repaints() == 1 && !host.painted() && host.idle_wait(0.5) == 0.5);
    // the pointer resting on the box: one paint for the move, then a wait no longer than the tooltip's delay, then the tooltip
    p::Event move;
    move.type = p::EventType::MouseMove;
    move.x = 20; move.y = 20;
    host.handle_event(move);
    JAGE_CHECK(host.frame(0.016f) && host.repaints() == 2 && host.frame(0.1f) && host.repaints() == 2);
    JAGE_CHECK(host.idle_wait(0.5) > 0 && host.idle_wait(0.5) <= static_cast<double>(ui::kTooltipDelay));
    JAGE_CHECK(host.frame(0.4f) && host.repaints() == 3 && w.doc->root().find("tooltip") != nullptr && w.doc->root().find("tooltip")->text() == "a red box");
    // a chord reaches the shortcut hook; a plain key with nothing bound goes on to the focused field
    host.handle_event(key_down(p::Key::N, true));
    host.handle_event(key_down(p::Key::A, false));
    JAGE_CHECK(ran.size() == 2 && ran[0] == "Cmd+N" && ran[1] == "A");
    w.doc->focus(&field);
    host.handle_event(key_down(p::Key::N, false));
    JAGE_CHECK(ran.size() == 2);
    // a screenshot at the framebuffer's size: the box red, the corner the clear colour
    if (jage::test::require_native_backend("the window host's screenshot")) {
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(host.screenshot(w, pixels, error) && pixels.size() == 160u * 100u * 4u);
        if (pixels.size() == 160u * 100u * 4u) {
            const std::uint8_t* inside = &pixels[(24u * 160u + 24u) * 4u];
            const std::uint8_t* corner = &pixels[(99u * 160u + 159u) * 4u];
            JAGE_CHECK(inside[0] > 200 && inside[1] < 100 && corner[0] < 80 && corner[1] < 80);
        }
    }
    p::Event quit;
    quit.type = p::EventType::Quit;
    host.handle_event(quit);
    JAGE_CHECK(!host.frame(0.016f) && host.quit_requested() && host.idle_wait(0.5) == 0);
}

// Bug: the host showed a tooltip below the element and the document's painter drew the same words again at the pointer
JAGE_TEST(window_host, a_tooltip_is_drawn_once_by_the_host_and_by_the_document_without_one) {
    const std::string words = "nothing copied";
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.headless = true;
    ui::WindowHost host(desc);
    std::string error;
    if (!host.init(error)) { std::printf("    init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    host.set_size(480, 300);
    ui::Document& doc = *host.main_window().doc;
    ui::Painter& painter = host.painter();
    const auto painted = [&painter](const ui::Document& of) {
        ui::DrawList list;
        for (int i = 0; i < 2; ++i) { painter.fonts().settle(); painter.paint(of, list); }
        return list.vertices().size();
    };
    std::size_t once = 0;  // what the words alone draw
    {
        ui::Document plain;
        plain.set_size(480, 300);
        plain.set_measure(painter.measure());
        plain.root().add(ui::make_element("Label")).set_text(words);
        (void)plain.update();
        once = painted(plain);
    }
    JAGE_CHECK(once > 0);
    ui::Element& button = doc.root().add(ui::make_element("Button"));
    button.set_name("paste");
    button.set_text("Paste");
    button.set_attribute("tooltip", words);
    JAGE_CHECK(host.frame(0.016f));
    const auto rest_on = [&](std::string_view name) {
        const ui::Element* at = doc.root().find(name);
        JAGE_CHECK(at != nullptr);
        if (at == nullptr) return;
        const ui::Rect r = at->box().world;
        p::Event move;
        move.type = p::EventType::MouseMove;
        move.x = r.x + r.width / 2; move.y = r.y + r.height / 2;
        host.handle_event(move);
        JAGE_CHECK(host.frame(0.016f) && host.frame(0.2f) && doc.root().find("tooltip") == nullptr);
        const std::size_t before = painted(doc);
        JAGE_CHECK(host.frame(0.5f));
        const ui::Element* tip = doc.root().find("tooltip");
        const std::size_t drawn = painted(doc) - before;
        std::printf("    %.*s: %zu vertices for the tooltip, %zu for its words\n", static_cast<int>(name.size()), name.data(), drawn, once);
        JAGE_CHECK(tip != nullptr && tip->text() == words && drawn == once);
        JAGE_CHECK(doc.tooltip_element() == at);
    };
    rest_on("paste");
    ui::MenuItem grey;
    grey.name = "paste";
    grey.text = "Paste";
    grey.tooltip = words;
    grey.enabled = false;
    doc.menu().open_at(200, 100, {grey});
    JAGE_CHECK(host.frame(0.016f) && host.frame(0.016f));
    rest_on("menu-item-paste");

    // a game's document has no host: its painter draws the tooltip and its box
    ui::Document game;
    game.set_size(480, 300);
    game.set_measure(painter.measure());
    ui::Element& own = game.root().add(ui::make_element("Button"));
    own.set_text("Paste");
    own.set_attribute("tooltip", words);
    (void)game.update();
    ui::PointerEvent over;
    over.x = own.box().world.x + 4; over.y = own.box().world.y + 4;
    game.pointer_move(over);
    (void)game.update(0.1f);
    const std::size_t before = painted(game);
    JAGE_CHECK(game.tooltip_element() == nullptr && game.update(1.0f) && game.tooltip_element() == &own);
    JAGE_CHECK(painted(game) > before + once);
}

// Bug: the wheel brought another row under a resting pointer, and the tooltip of the first row stayed where that one had been
JAGE_TEST(window_host, a_tooltip_goes_with_its_row_and_ends_when_a_scroll_brings_another_under_the_pointer) {
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.headless = true;
    ui::WindowHost host(desc);
    std::string error;
    if (!host.init(error)) { std::printf("    init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    host.set_size(480, 300);
    ui::Document& doc = *host.main_window().doc;
    JAGE_CHECK(doc.add_stylesheet(".jage-tooltip { position: absolute; }"));
    ui::Element& view = doc.root().add(ui::make_element("ScrollView"));
    view.set_inline_style("width: 200px; height: 90px; flex-shrink: 0");
    for (const char* name : {"one", "two", "three", "four", "five", "six"}) {
        ui::Element& row = view.child(0)->add(ui::make_element("VisualElement"));
        row.set_name(name);
        row.set_inline_style("height: 30px; flex-shrink: 0");
        row.set_attribute("tooltip", std::string("about ") + name);
    }
    JAGE_CHECK(host.frame(0.016f));
    const ui::Element& one = *doc.root().find("one");
    const ui::Element& two = *doc.root().find("two");
    p::Event move;
    move.type = p::EventType::MouseMove;
    move.x = one.box().world.x + 20; move.y = one.box().world.y + 15;
    host.handle_event(move);
    // the row whose tooltip stands right below it; none when no tooltip does
    const auto shown = [&]() -> const ui::Element* {
        const ui::Element* const tip = doc.root().find("tooltip");
        if (tip == nullptr) return nullptr;
        for (const ui::Element* row : {&one, &two})
            if (tip->text() == row->tooltip() && std::fabs(tip->box().world.y - (row->box().world.y + row->box().world.height + 4)) < 1) return row;
        std::printf("    \"%s\" stands at %.0f\n", tip->text().c_str(), static_cast<double>(tip->box().world.y));
        return &view;
    };
    const auto wheel = [&](float down) {
        doc.pointer_wheel({move.x, move.y, ui::PointerButton::None, 0, -down});
        return host.frame(0.016f) && host.frame(0.016f);
    };
    JAGE_CHECK(host.frame(0.016f) && host.frame(0.5f) && shown() == &one);
    JAGE_CHECK(wheel(10) && view.box().scroll_y == 10 && shown() == &one);  // still under the pointer
    JAGE_CHECK(wheel(20) && view.box().scroll_y == 30 && shown() == nullptr);
    JAGE_CHECK(host.frame(0.5f) && shown() == &two);
}

JAGE_TEST(window_host, sixty_still_frames_and_one_new_letter) {
    ui::WindowHostDesc desc;
    desc.headless = !jage::test::windows_allowed();
    desc.width = 160;
    desc.height = 64;
    ui::WindowHost host(desc);
    std::string error;
    if (!host.init(error)) { std::printf("    init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    if (!jage::test::require_native_backend("the window's submissions")) return;
    auto& w = host.main_window();
    auto& label = w.doc->root().add(ui::make_element("Label"));
    label.set_text("7");
    int submits = 0;
    std::vector<std::uint8_t> pixels;
    const auto frame = [&] {
        const auto before = host.device()->submitted_value(jage::rhi::QueueType::Graphics);
        const bool changed = host.present(w, 1.0f / 60.0f, false);
        if (changed && host.headless()) JAGE_CHECK(host.screenshot(w, pixels, error));
        if (host.device()->submitted_value(jage::rhi::QueueType::Graphics) != before) ++submits;
    };
    for (int i = 0; i < 60; ++i) frame();
    JAGE_CHECK(host.repaints() == 1 && submits == 1);
    label.set_text("7\xE5\xAD\x97");
    frame();
    JAGE_CHECK(host.repaints() == 2 && submits == 2 && host.painter().texts_waiting() == 0);
    frame();
    JAGE_CHECK(host.repaints() == 2 && submits == 2);
}

// Once the first frame is shown the two large fallback faces are read on jobs: the first arrow and the first emoji read no file on the window's thread.
JAGE_TEST(window_host, the_first_arrow_and_the_first_emoji_find_their_faces_read_beside_the_frames) {
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(2); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.headless = true;
    ui::WindowHost host(desc);
    std::string error;
    JAGE_CHECK(host.init(error));
    host.set_size(320, 100);
    ui::Element& label = host.main_window().doc->root().add(ui::make_element("Label"));
    label.set_text("plain");
    ui::FontSet& set = host.painter().fonts();
    const auto read = [&](std::string_view family) {
        for (std::size_t i = 0; i < set.count(); ++i) if (set.face(i).family == family) return set.face(i).font_read();
        return false;
    };
    // the first frame begins nothing; a read that has ended waits for the text that takes it
    JAGE_CHECK(host.frame(0.016f) && host.repaints() == 1);
    p::sleep_ns(20'000'000);
    JAGE_CHECK(set.stats().faces_read_on_jobs == 0);
    const jage::test::HangDeadline deadline(60.0);
    while (set.stats().faces_read_on_jobs < 2 && deadline.open()) {
        JAGE_CHECK(host.frame(0.016f));
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(set.stats().faces_read_on_jobs == 2 && !read("NotoSansSC") && !read("NotoColorEmoji"));
    // the files this thread reads in the frame that shows `text`
    const auto files_read = [&](std::string_view text) {
        label.set_text(std::string(text));
        jage::core::reset();
        { JAGE_PROFILE_ZONE("test.first", "test"); JAGE_CHECK(host.frame(0.016f)); }
        std::size_t n = 0;
        const auto shot = jage::core::capture();
        for (const auto& t : shot.zones) if (t.name == "test.first")
            for (const auto& z : shot.zones) if (z.name == "file.read" && z.thread == t.thread && z.start >= t.start && z.end <= t.end) ++n;
        return n;
    };
    const std::uint64_t inline_before = set.stats().faces_read_inline;
    const std::size_t arrow = files_read("a \xE2\x86\x92 b"), emoji = files_read("\xF0\x9F\x98\x80");
    std::printf("    files read on the window's thread: %zu at the first arrow, %zu at the first emoji; faces read there %llu, on jobs %llu\n", arrow, emoji,
                static_cast<unsigned long long>(set.stats().faces_read_inline - inline_before), static_cast<unsigned long long>(set.stats().faces_read_on_jobs));
    JAGE_CHECK(arrow == 0 && emoji == 0 && set.stats().faces_read_inline == inline_before && read("NotoSansSC") && read("NotoColorEmoji"));
}

JAGE_TEST(window_host, a_missing_chrome_font_is_an_error_that_names_the_folder_it_read) {
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.headless = true;
    desc.font_directory = JAGE_UI_FIXTURES;
    std::string error;
    {
        ui::WindowHost missing(desc);
        JAGE_CHECK(!missing.init(error) && error.find(std::string(ui::kChromeLatinFont) + " in " + JAGE_UI_FIXTURES) != std::string::npos);
    }
    JAGE_CHECK(ui::chrome_font_path(JAGE_UI_FIXTURES, false).empty());
    JAGE_CHECK(ui::chrome_font_path(ui::engine_font_directory(), false) == p::join(ui::engine_font_directory(), ui::kChromeLatinFont));
    desc.font_directory = ui::engine_font_directory();
    ui::WindowHost named(desc);
    error.clear();
    JAGE_CHECK(named.init(error) && error.empty());
}

JAGE_TEST(window_host, a_shortcut_names_a_mouse_button_and_the_key_held_beside_it) {
    jage::ui::Shortcut s;
    JAGE_CHECK(jage::ui::parse_shortcut("Ctrl+Shift+S+Right Mouse", s) && s.ctrl && s.shift && !s.alt && s.held == "s" && s.key == "right mouse" && jage::ui::mouse_shortcut(s));
    JAGE_CHECK(jage::ui::shortcut_text(s, false) == "Ctrl+Shift+S+Right Mouse" && jage::ui::shortcut_text(s, true) == "Cmd+Shift+S+Right Mouse");
    JAGE_CHECK(jage::ui::parse_shortcut("alt+leftmouse", s) && s.alt && s.held.empty() && jage::ui::shortcut_text(s, false) == "Alt+Left Mouse");
    JAGE_CHECK(!jage::ui::parse_shortcut("Left Mouse+Right Mouse", s) && jage::ui::parse_shortcut("Ctrl+M", s) && !jage::ui::mouse_shortcut(s));
}
