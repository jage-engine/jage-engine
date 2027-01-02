#include <array>
#include <limits>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <Carbon/Carbon.h>
#endif
#endif
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/navigation_input.hpp"
#include "jage/ui/painter.hpp"

namespace ui = jage::ui;

namespace {
bool close(float a, float b) { return std::fabs(a - b) < 0.001f; }
ui::Element& box(ui::Document& doc, const char* type, const char* style) {
    ui::Element& e = doc.root().add(ui::make_element(type));
    e.set_inline_style(style);
    return e;
}
std::shared_ptr<ui::FontSet> fonts() {
    auto result = std::make_shared<ui::FontSet>();
    (void)result->add_file("Roboto", std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", 32);
    return result;
}
#if defined(__APPLE__) && TARGET_OS_OSX
// macOS grants secure event input only inside a logged-in Quartz session
bool quartz_login_session() {
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (session == nullptr) return false;
    const void* done = CFDictionaryGetValue(session, kCGSessionLoginDoneKey);
    const bool logged_in = done != nullptr && CFGetTypeID(done) == CFBooleanGetTypeID() && CFBooleanGetValue(static_cast<CFBooleanRef>(done));
    CFRelease(session);
    return logged_in;
}
#endif
}

JAGE_TEST(interaction, pointer_ids_capture_until_release_cancel_or_subtree_removal) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& a = box(doc, "Button", "width: 40px; height: 30px");
    ui::Element& b = box(doc, "Button", "width: 40px; height: 30px");
    (void)doc.update();
    std::array<unsigned, 2> moves{};
    a.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& e) { if (e.kind == "move" && e.pointer_id == 7) ++moves[0]; };
    b.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& e) { if (e.kind == "move" && e.pointer_id == 9) ++moves[1]; };
    JAGE_CHECK(doc.capture_pointer(a, 7) && doc.capture_pointer(b, 9));
    ui::PointerEvent event;
    event.x = 400; event.y = 400; event.pointer_id = 7;
    doc.pointer_move(event);
    doc.pointer_up(event);
    JAGE_CHECK(doc.captured(7) == &a && doc.captured(9) == &b);
    event.pointer_id = 9;
    doc.pointer_move(event);
    JAGE_CHECK(moves[0] == 1 && moves[1] == 1);
    doc.release_pointer(b, 7);
    JAGE_CHECK(doc.captured(7) == &a);
    doc.release_pointer(a, 7);
    JAGE_CHECK(doc.captured(7) == nullptr && doc.captured(9) == &b);
    unsigned cancelled = 0;
    b.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& e) { if (e.kind == "cancel" && e.pointer_id == 9) ++cancelled; };
    doc.pointer_cancel(9);
    JAGE_CHECK(cancelled == 1 && doc.captured(9) == nullptr);
    JAGE_CHECK(doc.capture_pointer(a, 7));
    ui::ElementPtr removed = doc.root().remove(&a);
    JAGE_CHECK(doc.captured(7) == nullptr && !doc.capture_pointer(*removed, 7));
}

// A rebuilt subtree keeps what a person holds in it, and a press always ends for the element that took it: with its release or with "cancel".
JAGE_TEST(interaction, a_rebuild_carries_press_focus_and_scroll_over_and_a_lost_press_is_cancelled) {
    ui::Document doc;
    doc.set_size(300, 400);
    ui::Element& panel = doc.root().add(ui::make_element("VisualElement"));
    std::string log;  // the kinds the canvas of each build heard, tagged with its build
    int builds = 0;
    bool with_canvas = true;
    const auto build = [&](ui::Element& into) {
        const std::string tag = std::to_string(++builds);
        ui::Element& field = into.add(ui::make_element("TextField"));
        field.set_name("search");
        field.set_text("abcd");
        ui::Element& list = into.add(ui::make_element("ScrollView"));
        list.set_name("list");
        list.set_inline_style("height: 100px; width: 200px");
        for (int i = 0; i < 30; ++i) list.add(ui::make_element("VisualElement")).set_inline_style("height: 20px; flex-shrink: 0");
        if (!with_canvas) return;
        ui::Element& canvas = into.add(ui::make_element("VisualElement"));
        canvas.set_name("canvas");
        canvas.set_inline_style("height: 80px; width: 200px");
        canvas.set_picking(true);
        canvas.on_pointer = [&log, tag](ui::Element&, const ui::PointerEventRef& e) { log += tag + std::string(e.kind) + " "; };
    };
    build(panel);
    (void)doc.update();
    // focus with a caret, a scrolled list, and a button held on the canvas
    ui::Element* field = panel.find("search");
    doc.focus(field);
    field->set_selection(3, 1);
    ui::Element* list = panel.find("list");
    const ui::Rect lr = list->box().world;
    doc.pointer_wheel({lr.x + 10, lr.y + 10, ui::PointerButton::None, 0, -60});
    (void)doc.update();
    const float scrolled = list->box().scroll_y;
    JAGE_CHECK(scrolled > 0);
    const ui::Rect cr = panel.find("canvas")->box().world;
    const ui::PointerEvent press{cr.x + 10, cr.y + 10, ui::PointerButton::Left};
    doc.pointer_down(press);
    JAGE_CHECK(log == "1down " && doc.focused() == field);
    doc.rebuild(panel, build);
    (void)doc.update();
    field = panel.find("search");
    list = panel.find("list");
    JAGE_CHECK(doc.focused() == field && field->caret() == 3 && field->selection_anchor() == 1);
    JAGE_CHECK(close(list->box().scroll_y, scrolled));
    // the release reaches the canvas of the new build, and the old one heard nothing more
    doc.pointer_up(press);
    JAGE_CHECK(log == "1down 2up ");
    // a rebuild without the canvas: the press is cancelled for the canvas that took it, and its release reaches nobody
    log.clear();
    doc.pointer_down(press);
    with_canvas = false;
    doc.rebuild(panel, build);
    (void)doc.update();
    JAGE_CHECK(log == "2down 2cancel ");
    doc.pointer_up(press);
    JAGE_CHECK(log == "2down 2cancel ");
    // an element that leaves the tree while it holds a press, and a window that loses focus, end the press the same way
    with_canvas = true;
    doc.rebuild(panel, build);
    (void)doc.update();
    log.clear();
    doc.pointer_down(press);
    (void)panel.remove(panel.find("canvas"));
    JAGE_CHECK(log == "4down 4cancel ");
    doc.rebuild(panel, build);
    (void)doc.update();
    log.clear();
    doc.pointer_down(press);
    doc.window_blur();
    doc.pointer_up(press);
    JAGE_CHECK(log == "5down 5cancel ");
}

// Bug: a second button took the press over and ended it with its own release, and the first one's release reached nobody.
JAGE_TEST(interaction, a_second_button_neither_takes_nor_ends_the_press_of_the_first) {
    ui::Document doc;
    std::string log;
    for (const char* name : {"left", "right"}) {
        ui::Element& canvas = doc.root().add(ui::make_element("VisualElement"));
        canvas.set_name(name);
        canvas.set_inline_style("height: 80px; width: 200px; flex-shrink: 0");
        canvas.set_picking(true);
        canvas.on_pointer = [&log, name](ui::Element&, const ui::PointerEventRef& e) { if (e.kind == "down" || e.kind == "up") log += std::string(name) + " " + std::string(e.kind) + std::to_string(e.button) + ", "; };
    }
    doc.set_size(400, 400);
    (void)doc.update();
    const ui::Rect a = doc.root().find("left")->box().world, b = doc.root().find("right")->box().world;
    doc.pointer_down({a.x + 10, a.y + 10, ui::PointerButton::Left});
    doc.pointer_down({b.x + 10, b.y + 10, ui::PointerButton::Right});
    doc.pointer_up({b.x + 10, b.y + 10, ui::PointerButton::Right});
    doc.pointer_up({b.x + 10, b.y + 10, ui::PointerButton::Left});
    doc.pointer_down({b.x + 10, b.y + 10, ui::PointerButton::Left});
    doc.pointer_up({b.x + 10, b.y + 10, ui::PointerButton::Left});
    JAGE_CHECK(log == "left down1, left down2, left up2, left up1, right down1, right up1, ");
}

JAGE_TEST(interaction, pointer_callbacks_trickle_bubble_stop_and_prevent_defaults) {
    ui::Document doc;
    doc.set_size(100, 100);
    ui::Element& e = box(doc, "VisualElement", "width: 40px; height: 30px");
    e.set_focusable(true);
    (void)doc.update();
    std::array<int, 4> order{};
    std::size_t count = 0;
    int mode = 0;
    doc.root().on_pointer_trickle = [&](ui::Element&, ui::PointerEventRef& p) { order[count++] = 1; if (mode == 1) p.stopped = true; if (mode == 2) p.prevented = true; };
    e.on_pointer_trickle = [&](ui::Element&, ui::PointerEventRef& p) { JAGE_CHECK(p.trickle_down); order[count++] = 2; };
    e.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& p) { JAGE_CHECK(!p.trickle_down); order[count++] = 3; };
    doc.root().on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef&) { order[count++] = 4; };
    doc.pointer_down({5, 5, ui::PointerButton::Left});
    JAGE_CHECK((order == std::array<int, 4>{1, 2, 3, 4}) && doc.focused() == &e);
    doc.blur(e);
    count = 0; mode = 1;
    doc.pointer_down({5, 5, ui::PointerButton::Left});
    JAGE_CHECK(count == 1 && doc.focused() == &e);
    doc.blur(e);
    count = 0; mode = 2;
    doc.pointer_down({5, 5, ui::PointerButton::Left});
    JAGE_CHECK(count == 4 && doc.focused() == nullptr);
    count = 0;
    doc.root().on_pointer_trickle = [&](ui::Element&, ui::PointerEventRef&) { (void)doc.root().remove(&e); };
    doc.pointer_move({5, 5});
    JAGE_CHECK(count == 0);
}

JAGE_TEST(interaction, tooltip_waits_draws_and_hides_on_leave_or_press) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& e = box(doc, "Button", "width: 40px; height: 30px; tooltip-delay: 500ms");
    e.set_attribute("tooltip", "Hint");
    ui::Painter painter(fonts());
    ui::DrawList list;
    (void)doc.update();
    painter.paint(doc, list);
    const auto normal = list.vertices().size();
    doc.pointer_move({10, 10});
    (void)doc.update(0.25f);
    JAGE_CHECK(doc.tooltip_element() == nullptr);
    (void)doc.update(0.25f);
    JAGE_CHECK(doc.tooltip_element() == &e && close(doc.tooltip_position().x, 22));
    painter.paint(doc, list);
    bool text = false;
    for (const auto& v : list.vertices()) text = text || v.mode == static_cast<std::uint32_t>(ui::DrawMode::Text);
    JAGE_CHECK(list.vertices().size() > normal && text);
    doc.pointer_leave();
    JAGE_CHECK(doc.tooltip_element() == nullptr);
    doc.pointer_move({10, 10});
    (void)doc.update(0.5f);
    doc.pointer_down({10, 10, ui::PointerButton::Left});
    (void)doc.update(1);
    JAGE_CHECK(doc.tooltip_element() == nullptr);
}

// Bug: after a scroll the tooltip still had the words of the row that had left the resting pointer
JAGE_TEST(interaction, a_scroll_under_a_resting_pointer_shows_the_tooltip_of_the_row_that_came) {
    ui::Document doc;
    doc.set_size(200, 200);
    ui::Element& view = box(doc, "ScrollView", "width: 100px; height: 60px; flex-shrink: 0");
    ui::Element& rows = *view.child(0);
    for (const char* name : {"one", "two", "three", "four"}) {
        ui::Element& row = rows.add(ui::make_element("VisualElement"));
        row.set_name(name);
        row.set_inline_style("height: 20px; margin-bottom: 10px; flex-shrink: 0; tooltip-delay: 500ms");
        row.set_attribute("tooltip", name);
    }
    (void)doc.update();
    const float x = rows.box().world.x + 10, y = rows.box().world.y + 25;
    const auto scroll = [&](float down) {
        doc.pointer_wheel({x, y, ui::PointerButton::None, 0, -down});
        (void)doc.update(0.1f);
        return doc.update(0.1f);
    };
    // between two rows there is none, and the row that comes shows its own though the pointer never moved
    doc.pointer_move({x, y});
    (void)doc.update(0.6f);
    JAGE_CHECK(doc.tooltip_element() == nullptr);
    (void)scroll(20);
    JAGE_CHECK(close(view.box().scroll_y, 20) && doc.tooltip_element() == nullptr && doc.update(0.6f) && doc.tooltip_element() == doc.root().find("two"));
    // without a delay the next one follows at once, and the update says that there is something to paint
    doc.root().find("three")->set_inline_property("tooltip-delay", "0ms");
    JAGE_CHECK(scroll(30) && close(view.box().scroll_y, 50) && doc.tooltip_element() == doc.root().find("three"));
    (void)scroll(-30);
    JAGE_CHECK(close(view.box().scroll_y, 20) && doc.tooltip_element() == nullptr);
}

// A reload frees what a resting pointer was over: nothing of it is read afterwards.
JAGE_TEST(interaction, a_reload_under_a_resting_pointer_keeps_nothing_of_the_old_tree) {
    constexpr const char* kButton = R"(<UI><Button name="b" tooltip="Hint" style="width: 100px; height: 40px"/></UI>)";
    ui::Document doc;
    doc.set_size(200, 100);
    JAGE_CHECK(doc.load_markup(kButton));
    (void)doc.update();
    doc.pointer_move({20, 20});
    doc.root().mark_layout_dirty();
    (void)doc.update(0.6f);
    JAGE_CHECK(doc.find("b") != nullptr && doc.under_pointer() == doc.find("b") && doc.tooltip_element() == doc.find("b"));
    JAGE_CHECK(doc.load_markup(kButton) && doc.under_pointer() == nullptr);
    (void)doc.update(0.6f);
    JAGE_CHECK(doc.tooltip_element() == nullptr);
}

// The safe rectangle is the panel less its insets; the number pad and the tooltip clamp to it.
JAGE_TEST(events, the_number_pad_and_the_tooltip_stay_inside_the_safe_rect) {
    ui::Document doc;
    doc.set_size(320, 480);
    JAGE_CHECK(doc.safe_rect().x == 0 && doc.safe_rect().width == 320 && doc.safe_rect().height == 480);
    doc.set_safe_insets({40, 20, 40, 10});
    const ui::Rect safe = doc.safe_rect();
    JAGE_CHECK(safe.x == 10 && safe.y == 40 && safe.width == 290 && safe.height == 400);
    // negative and non-finite insets count as 0; insets wider than the panel leave an empty rectangle
    doc.set_safe_insets({-5, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), 0});
    JAGE_CHECK(doc.safe_rect().width == 320 && doc.safe_rect().height == 480);
    doc.set_safe_insets({300, 200, 300, 200});
    JAGE_CHECK(doc.safe_rect().width == 0 && doc.safe_rect().height == 0);
    doc.set_safe_insets({40, 20, 40, 10});
    // a field at the bottom right corner: the pad opens above it, inside the insets
    JAGE_CHECK(doc.load_markup(R"(<UI><NumberField name="n" value="1" style="position: absolute; right: 0; bottom: 0; width: 100px"/><Button name="tip" tooltip="A hint long enough to reach past the right edge" style="position: absolute; left: 280px; top: 0px; width: 40px; height: 40px; tooltip-delay: 0ms"/></UI>)"));
    (void)doc.update();
    doc.focus(doc.find("n"));
    (void)doc.update();
    auto pads = doc.query(".jage-number-pad");
    JAGE_CHECK(pads.size() == 1);
    if (pads.size() != 1) return;
    auto inside = [&](const ui::Rect& r) { return r.x >= safe.x - 0.5f && r.y >= safe.y - 0.5f && r.x + r.width <= safe.x + safe.width + 0.5f && r.y + r.height <= safe.y + safe.height + 0.5f; };
    JAGE_CHECK(inside(pads[0]->box().world));
    // a safe area lower than the pad compacts it to the safe height
    doc.set_safe_insets({200, 20, 120, 10});
    (void)doc.update();
    (void)doc.update();
    pads = doc.query(".jage-number-pad");
    JAGE_CHECK(pads.size() == 1 && pads[0]->has_class("jage-number-pad--compact") && inside(pads[0]->box().world) && pads[0]->box().world.height <= 160.5f);
    doc.focus(nullptr);
    (void)doc.update();
    // beside a field that reaches into the left inset of a low panel: the pad's left edge stays at the inset
    {
        ui::Document low;
        low.set_size(480, 200);
        low.set_safe_insets({0, 0, 0, 40});
        JAGE_CHECK(low.load_markup(R"(<UI><NumberField name="n" value="1" style="position: absolute; left: 0; top: 80px; width: 30px"/></UI>)"));
        (void)low.update();
        low.focus(low.find("n"));
        (void)low.update();
        (void)low.update();
        const auto beside = low.query(".jage-number-pad");
        JAGE_CHECK(beside.size() == 1);
        if (beside.size() == 1) JAGE_CHECK(beside[0]->box().world.x >= 39.5f && beside[0]->box().world.x + beside[0]->box().world.width <= 480.5f);
    }
    // the tooltip under a pointer at the corner stays inside the insets
    doc.set_safe_insets({40, 20, 40, 10});
    ui::Painter painter(fonts());
    ui::DrawList list;
    doc.pointer_move({300, 10});
    (void)doc.update(0.1f);
    (void)doc.update(0.1f);
    JAGE_CHECK(doc.tooltip_element() == doc.find("tip"));
    painter.paint(doc, list);
    JAGE_CHECK(!list.batches().empty());
    if (list.batches().empty()) return;
    const ui::Scissor clip = list.batches().back().scissor;
    JAGE_CHECK(clip.x >= 10 && clip.y >= 40 && clip.x + static_cast<std::int32_t>(clip.width) <= 300 && clip.y + static_cast<std::int32_t>(clip.height) <= 440);
}

JAGE_TEST(interaction, coordinates_include_ancestor_transforms_translation_and_scroll) {
    ui::Document doc;
    doc.set_size(400, 300);
    ui::Element& parent = box(doc, "VisualElement", "position: absolute; left: 20px; top: 30px; width: 200px; height: 100px; scale: 2 3; transform-origin: 0px 0px");
    parent.box().scroll_y = 10;
    ui::Element& child = parent.add(ui::make_element("VisualElement"));
    child.set_inline_style("position: absolute; left: 5px; top: 6px; width: 20px; height: 20px; translate: 2px 4px; rotate: 90deg; transform-origin: 0px 0px");
    ui::Element& other = box(doc, "VisualElement", "position: absolute; left: 100px; top: 80px; width: 20px; height: 20px");
    (void)doc.update();
    const ui::Point world = child.local_to_world({1, 2});
    JAGE_CHECK(close(world.x, 30) && close(world.y, 33));
    ui::Point local, converted;
    JAGE_CHECK(child.world_to_local(world, local) && close(local.x, 1) && close(local.y, 2));
    JAGE_CHECK(child.change_coordinates_to(other, {1, 2}, converted) && close(converted.x, -70) && close(converted.y, -47));
    other.style().scale_x = 0;
    JAGE_CHECK(!other.world_to_local(world, local));
}

JAGE_TEST(interaction, blur_is_idempotent_and_focus_rejects_ineligible_elements) {
    ui::Document doc;
    doc.set_size(100, 100);
    ui::Element& a = box(doc, "Button", "height: 20px");
    ui::Element& b = box(doc, "Button", "height: 20px");
    (void)doc.update();
    int gained = 0, lost = 0;
    a.on_focus = [&](ui::Element&) { ++gained; };
    a.on_blur = [&](ui::Element&) { ++lost; };
    doc.focus(&a); doc.focus(&a); doc.blur(b);
    JAGE_CHECK(gained == 1 && lost == 0 && doc.focused() == &a);
    doc.blur(a); doc.blur(a);
    JAGE_CHECK(lost == 1 && doc.focused() == nullptr && !a.has_pseudo(ui::Pseudo::Focus));
    a.set_enabled(false); doc.focus(&a);
    JAGE_CHECK(doc.focused() == nullptr);
    a.set_enabled(true); doc.focus(&a);
    (void)doc.root().remove(&a);
    JAGE_CHECK(lost == 2 && doc.focused() == nullptr);
}

namespace {
// a sheet that hides a box by a class of its own, by a class of the root, through a variable and by the size of the document
constexpr const char* kHidingSheet =
    ".shut { display: none; }\n"
    ".veiled { visibility: hidden; }\n"
    ".closed .panel { display: none; }\n"
    ".named { display: var(--shown); }\n"
    "@media (min-width: 400px) { .panel { display: none; } }\n";
struct Hiding {
    const char* name;
    void (*apply)(ui::Document& doc, ui::Element& shell, bool hidden);
};
constexpr Hiding kHidings[] = {
    {"display inline", [](ui::Document&, ui::Element& shell, bool hidden) { shell.set_inline_property("display", hidden ? "none" : "flex"); }},
    {"visibility inline", [](ui::Document&, ui::Element& shell, bool hidden) { shell.set_inline_property("visibility", hidden ? "hidden" : "visible"); }},
    {"display by a class", [](ui::Document&, ui::Element& shell, bool hidden) { shell.toggle_class("shut", hidden); }},
    {"visibility by a class", [](ui::Document&, ui::Element& shell, bool hidden) { shell.toggle_class("veiled", hidden); }},
    {"display by a class of the root", [](ui::Document& doc, ui::Element&, bool hidden) { doc.root().toggle_class("closed", hidden); }},
    {"display by a variable", [](ui::Document& doc, ui::Element& shell, bool hidden) { shell.add_class("named"); doc.root().set_inline_property("--shown", hidden ? "none" : "flex"); }},
    {"display by the size", [](ui::Document& doc, ui::Element&, bool hidden) { doc.set_size(hidden ? 500.0f : 300.0f, 300); }},
};
struct Heard {
    Heard() { jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::vector<std::string>*>(user)->emplace_back(d.message); }, &messages); }
    ~Heard() { jage::core::replace_diagnostic_sink(old, old_user); }
    Heard(const Heard&) = delete;
    Heard& operator=(const Heard&) = delete;
    std::vector<std::string> messages;
    void* old_user = nullptr;
    jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
};
// the field the player types into, and a hidden box with fields two levels down
struct HiddenBox {
    explicit HiddenBox(const Hiding& way) : hiding(way) {
        doc.set_size(300, 300);
        sheet = doc.add_stylesheet(kHidingSheet);
        old = &box(doc, "TextField", "width: 100px; height: 24px");
        shell = &box(doc, "VisualElement", "width: 200px; height: 80px");
        shell->set_name("shell");
        shell->add_class("panel");
        row = &shell->add(ui::make_element("VisualElement"));
        first = &field("first", "TextField");
        second = &field("second", "TextField");
        hiding.apply(doc, *shell, true);
        old->on_focus = [this](ui::Element&) { told += "old+ "; };
        old->on_blur = [this](ui::Element&) { told += "old- "; };
        (void)doc.update();
        doc.focus(old);
        (void)doc.update();
        ready = sheet && doc.focused() == old;
        told.clear();
    }
    ui::Element& field(const char* name, const char* type) {
        ui::Element& e = row->add(ui::make_element(type));
        e.set_name(name);
        e.set_inline_style("width: 100px; height: 24px");
        e.on_focus = [this](ui::Element& x) { told += x.name() + "+ "; };
        e.on_blur = [this](ui::Element& x) { told += x.name() + "- "; };
        return e;
    }
    void show() { hiding.apply(doc, *shell, false); }
    void hide() { hiding.apply(doc, *shell, true); }
    const Hiding& hiding;
    ui::Document doc;
    ui::Element *old = nullptr, *shell = nullptr, *row = nullptr, *first = nullptr, *second = nullptr;
    std::string told;
    bool sheet = false, ready = false;
};
}  // namespace

// Bug: focus judged by the last pass's style, so a field in a box shown in the same step was refused and the letters went to the old one
JAGE_TEST(interaction, a_field_focused_in_the_step_that_shows_its_box_takes_the_letters) {
    for (const Hiding& way : kHidings) {
        HiddenBox b(way);
        JAGE_CHECK(b.ready);
        b.show();
        b.doc.focus(b.first);
        (void)b.doc.update();
        b.doc.text_input("hi");
        std::printf("    %s: told %s, the field holds '%s', the old one '%s'\n", way.name, b.told.c_str(), b.first->text().c_str(), b.old->text().c_str());
        JAGE_CHECK(b.doc.focused() == b.first && b.first->text() == "hi" && b.old->text().empty());
        JAGE_CHECK(b.told == "old- first+ ");
    }
}

JAGE_TEST(interaction, a_number_field_focused_in_the_step_that_shows_its_box_opens_its_pad) {
    HiddenBox b(kHidings[0]);
    ui::Element& number = b.field("number", "NumberField");
    (void)b.doc.update();
    JAGE_CHECK(b.ready && b.doc.query(".jage-number-pad").empty());
    b.show();
    b.doc.focus(&number);
    (void)b.doc.update();
    std::printf("    focused %d, pads %zu\n", b.doc.focused() == &number, b.doc.query(".jage-number-pad").size());
    JAGE_CHECK(b.doc.focused() == &number && b.doc.query(".jage-number-pad").size() == 1);
}

JAGE_TEST(interaction, a_hidden_field_is_refused_and_named_once_in_the_log_and_the_old_focus_stays) {
    for (const Hiding& way : kHidings) {
        Heard heard;
        HiddenBox b(way);
        JAGE_CHECK(b.ready);
        b.doc.focus(b.first);
        b.doc.focus(b.first);
        (void)b.doc.update();
        b.doc.focus(b.first);
        JAGE_CHECK(b.doc.focused() == b.old && b.told.empty());
        // a box this step hides counts as hidden too, before a pass has seen it
        b.show();
        (void)b.doc.update();
        b.hide();
        b.doc.focus(b.first);
        JAGE_CHECK(b.doc.focused() == b.old);
        (void)b.doc.update();
        b.doc.text_input("hi");
        std::size_t named = 0;
        for (const std::string& m : heard.messages) if (m.find("TextField #first") != std::string::npos && m.find("VisualElement #shell") != std::string::npos) ++named;
        std::printf("    %s: told '%s', the old one holds '%s', %zu of %zu messages name the field and its box%s%s\n", way.name, b.told.c_str(), b.old->text().c_str(), named, heard.messages.size(),
                    heard.messages.empty() ? "" : ": ", heard.messages.empty() ? "" : heard.messages.front().c_str());
        JAGE_CHECK(b.doc.focused() == b.old && b.old->text() == "hi" && b.told.empty());
        JAGE_CHECK(named == 1 && heard.messages.size() == 1);
    }
}

JAGE_TEST(interaction, the_last_focus_call_of_a_step_that_is_not_refused_counts) {
    HiddenBox b(kHidings[0]);
    JAGE_CHECK(b.ready);
    b.show();
    b.doc.focus(b.first);
    b.doc.focus(b.second);
    (void)b.doc.update();
    std::printf("    told %s\n", b.told.c_str());
    JAGE_CHECK(b.doc.focused() == b.second && b.told == "old- first+ first- second+ ");
    // a refused call takes nothing away from the one before it
    b.doc.focus(b.old);
    b.second->set_inline_property("display", "none");
    b.doc.focus(b.first);
    b.doc.focus(b.second);
    (void)b.doc.update();
    JAGE_CHECK(b.doc.focused() == b.first);
}

JAGE_TEST(interaction, a_field_whose_box_is_hidden_again_in_the_same_step_gets_nothing) {
    for (const Hiding& way : kHidings) {
        HiddenBox b(way);
        JAGE_CHECK(b.ready);
        b.show();
        b.doc.focus(b.first);
        b.hide();
        (void)b.doc.update();
        b.doc.text_input("hi");
        std::printf("    %s: told %s, the field holds '%s'\n", way.name, b.told.c_str(), b.first->text().c_str());
        JAGE_CHECK(b.doc.focused() != b.first && !b.first->has_pseudo(ui::Pseudo::Focus) && b.first->text().empty());
        JAGE_CHECK(b.told == "old- first+ first- ");
    }
}

// a focus between two writes of its box's inline style reads the first; the pass after it still knows that the second has a variable
JAGE_TEST(interaction, a_focus_between_two_inline_writes_of_its_box_keeps_the_boxs_variables) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& shell = box(doc, "VisualElement", "color: var(--tone)");
    ui::Element& field = shell.add(ui::make_element("TextField"));
    doc.root().set_inline_property("--tone", "#ff0000");
    (void)doc.update();
    shell.set_inline_style("color: #0000ff");
    doc.focus(&field);
    shell.set_inline_style("color: var(--tone)");
    (void)doc.update();
    doc.root().set_inline_property("--tone", "#00ff00");
    (void)doc.update();
    ui::Color green;
    JAGE_CHECK(ui::parse_color("#00ff00", green) && doc.focused() == &field && shell.style().color == green);
}

// a document put together piece by piece: the sheet with the variable comes after the focus
JAGE_TEST(interaction, a_focus_before_the_last_sheet_reports_no_value_that_a_pass_finds_right) {
    Heard heard;
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "height: 20px");
    field.add_class("wide");
    JAGE_CHECK(doc.add_stylesheet(".wide { width: var(--wide); }"));
    doc.focus(&field);
    JAGE_CHECK(doc.add_stylesheet(":root { --wide: 120px; }"));
    (void)doc.update();
    std::printf("    %zu messages%s%s, width %.0f\n", heard.messages.size(), heard.messages.empty() ? "" : ": ", heard.messages.empty() ? "" : heard.messages.front().c_str(), static_cast<double>(field.box().rect.width));
    JAGE_CHECK(heard.messages.empty() && doc.issues().empty() && doc.focused() == &field && field.box().rect.width == 120);
}

// a press goes by what the last pass showed: it ends the typing in the old field although a handler hides the pressed one's box
JAGE_TEST(interaction, a_press_that_hides_its_own_box_ends_the_typing_and_logs_nothing) {
    Heard heard;
    HiddenBox b(kHidings[0]);
    JAGE_CHECK(b.ready);
    b.show();
    (void)b.doc.update();
    b.shell->on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& e) { if (e.kind == "down") b.hide(); };
    const auto& at = b.first->box().world;
    ui::PointerEvent press{};
    press.x = at.x + 4; press.y = at.y + 4;
    b.doc.pointer_down(press);
    (void)b.doc.update();
    std::printf("    told %s, %zu messages\n", b.told.c_str(), heard.messages.size());
    JAGE_CHECK(b.doc.focused() == nullptr && b.told == "old- first+ first- " && heard.messages.empty());
}

JAGE_TEST(interaction, keys_reach_the_focus_with_physical_identity_modifiers_and_both_edges) {
    ui::Document doc;
    doc.set_size(100, 100);
    ui::Element& e = box(doc, "TextField", "height: 30px");
    ui::Element& button = box(doc, "Button", "height: 30px");
    (void)doc.update();
    ui::KeyEvent held{ui::Key::Tab};
    held.repeat = true;
    doc.focus(&button);
    doc.key_down(held);
    JAGE_CHECK(doc.focused() == &button);
    doc.focus(&e);
    e.set_text("ab");
    e.set_caret(2);
    held.key = ui::Key::Left;
    doc.key_down(held);
    JAGE_CHECK(e.caret() == 1);
    int down = 0, up = 0;
    const auto code = static_cast<std::uint32_t>(jage::platform::Key::B);
    e.on_key = [&](ui::Element&, ui::KeyboardEvent& k) {
        JAGE_CHECK(k.key_code == code && k.shift && k.ctrl && k.alt && k.super);
        if (k.down) ++down; else ++up;
    };
    ui::KeyEvent key;
    key.key_code = code; key.shift = key.ctrl = key.alt = key.super = true;
    doc.key_down(key); doc.key_up(key);
    JAGE_CHECK(down == 1 && up == 1);
    doc.root().on_key_trickle = [](ui::Element&, ui::KeyboardEvent& k) { k.prevented = true; };
    e.on_key = nullptr;
    doc.key_down({ui::Key::Tab});
    JAGE_CHECK(doc.focused() == &e);
}

// A non-finite scroll offset scrolls to the top; a view of 6e31 rows binds the ten there are: no out-of-range conversion.
JAGE_TEST(interaction, virtual_rows_survive_a_nan_offset_and_a_huge_height) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& list = box(doc, "ListView", "width: 100px; height: 60px; border-width: 0px");
    JAGE_CHECK(list.configure_list(10, 20));
    list.on_bind_row = [](ui::Element& row, std::size_t index) { row.set_text(std::to_string(index)); };
    (void)doc.update();
    list.box().scroll_y = std::numeric_limits<float>::quiet_NaN(); list.mark_layout_dirty();
    (void)doc.update();
    JAGE_CHECK(list.box().scroll_y == 0 && list.child_count() == 4);
    list.box().scroll_y = std::numeric_limits<float>::infinity(); list.mark_layout_dirty();
    (void)doc.update();
    JAGE_CHECK(list.box().scroll_y == 0 && list.child_count() == 4);
    ui::Element& tall = box(doc, "ListView", "width: 100px; height: 60px; border-width: 0px");
    JAGE_CHECK(tall.configure_list(10, 1e-30f));
    (void)doc.update();
    JAGE_CHECK(tall.child_count() == 10);
}

JAGE_TEST(interaction, virtual_rows_bind_only_visible_items_and_recycle_on_scroll) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& list = box(doc, "ListView", "width: 100px; height: 60px; border-width: 0px");
    JAGE_CHECK(list.configure_list(400000, 20));
    std::size_t binds = 0;
    list.on_bind_row = [&](ui::Element& row, std::size_t index) {
        ++binds;
        row.set_text(std::to_string(index));
        row.clear_children();
        row.add(ui::make_element("VisualElement"));
    };
    (void)doc.update();
    JAGE_CHECK(list.child_count() == 4 && binds == 4 && close(list.box().content_height, 8000000));
    (void)doc.update();
    JAGE_CHECK(binds == 4);
    std::array<std::uint64_t, 4> ids{list.child(0)->id(), list.child(1)->id(), list.child(2)->id(), list.child(3)->id()};
    list.box().scroll_y = 20; list.mark_layout_dirty();
    (void)doc.update();
    JAGE_CHECK(binds == 5 && list.child(0)->row_index() == 4 && list.child(0)->id() == ids[0]);
    doc.pointer_down({10, 10, ui::PointerButton::Left});
    doc.pointer_up({10, 10, ui::PointerButton::Left});
    JAGE_CHECK(list.selected_index() == 1);
    list.scroll_to_index(399999);
    (void)doc.update();
    JAGE_CHECK(list.child_count() == 4 && close(list.box().scroll_y, 7999940));
    for (const auto& row : list.children()) JAGE_CHECK(row->row_index() >= 399996 && row->row_index() < 400000);
    const auto before_refresh = binds;
    list.refresh_items();
    (void)doc.update();
    JAGE_CHECK(binds == before_refresh + 4);
}

JAGE_TEST(interaction, multiline_edits_move_vertically_and_scroll_the_caret_inside_the_clip) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 100px; height: 24px; padding: 0px; border-width: 0px; font-size: 16px; line-height: 20px");
    field.set_attribute("multiline", "true");
    ui::Painter painter(fonts());
    doc.set_measure(painter.measure());
    (void)doc.update();
    doc.focus(&field);
    doc.text_input("abcd\r\nx\nabcd");
    JAGE_CHECK(field.text() == "abcd\nx\nabcd" && field.caret() == 11);
    doc.key_down({ui::Key::Up});
    JAGE_CHECK(field.caret() == 6);
    doc.key_down({ui::Key::Up});
    JAGE_CHECK(field.caret() == 4);
    doc.key_down({ui::Key::Down}); doc.key_down({ui::Key::Down});
    JAGE_CHECK(field.caret() == 11);
    doc.key_down({ui::Key::Enter}); doc.text_input("z");
    JAGE_CHECK(field.text() == "abcd\nx\nabcd\nz");
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    JAGE_CHECK(close(field.box().scroll_y, 56));
    JAGE_CHECK(!list.batches().empty() && list.batches().back().scissor.height <= 24);
    doc.pointer_wheel({10, 10, ui::PointerButton::None, 0, 40});
    painter.paint(doc, list);
    JAGE_CHECK(close(field.box().scroll_y, 16));
    doc.key_down({ui::Key::Home, false, true});
    painter.paint(doc, list);
    JAGE_CHECK(close(field.box().scroll_y, 0));
}

JAGE_TEST(interaction, transform_origin_is_shared_by_coordinates_picking_and_painting) {
    ui::Document doc;
    doc.set_size(200, 200);
    ui::Element& e = box(doc, "VisualElement", "position: absolute; left: 50px; top: 60px; width: 20px; height: 10px; background-color: red; rotate: 90deg; transform-origin: 0% 0%");
    (void)doc.update();
    const ui::Point corner = e.local_to_world({0, 0});
    JAGE_CHECK(close(corner.x, 50) && close(corner.y, 60) && ui::pick(doc.root(), 45, 65) == &e);
    ui::Painter painter(fonts());
    ui::DrawList list;
    painter.paint(doc, list);
    JAGE_CHECK(!list.vertices().empty() && close(list.vertices()[0].x, 50) && close(list.vertices()[0].y, 60));
}

JAGE_TEST(interaction, pointer_capture_out_fires_on_steal_release_cancel_and_removal) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& a = box(doc, "Button", "width: 40px; height: 30px");
    ui::Element& b = box(doc, "Button", "width: 40px; height: 30px");
    (void)doc.update();
    int lost_a = 0, lost_b = 0;
    std::uint32_t last_id = 0;
    a.on_pointer_capture_out = [&](ui::Element&, std::uint32_t id) { ++lost_a; last_id = id; };
    b.on_pointer_capture_out = [&](ui::Element&, std::uint32_t id) { ++lost_b; last_id = id; };
    JAGE_CHECK(doc.capture_pointer(a, 7));
    JAGE_CHECK(doc.capture_pointer(a, 7) && lost_a == 0);
    JAGE_CHECK(doc.capture_pointer(b, 7) && lost_a == 1 && last_id == 7 && lost_b == 0);
    doc.release_pointer(b, 7);
    doc.release_pointer(b, 7);
    JAGE_CHECK(lost_b == 1);
    JAGE_CHECK(doc.capture_pointer(a, 5));
    doc.pointer_cancel(5);
    JAGE_CHECK(lost_a == 2 && last_id == 5);
    JAGE_CHECK(doc.capture_pointer(a, 3));
    ui::ElementPtr removed = doc.root().remove(&a);
    JAGE_CHECK(lost_a == 3 && last_id == 3 && removed != nullptr);
}

JAGE_TEST(interaction, text_field_selection_replaces_deletes_and_follows_focus_and_mouse_flags) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 120px; height: 24px; font-size: 14px");
    field.set_text("hello");
    field.set_caret(2);
    ui::Painter painter(fonts());
    doc.set_measure(painter.measure());
    (void)doc.update();
    // default flags preserve prior TextField behaviour: neither focus nor click selects all
    JAGE_CHECK(!field.select_all_on_focus() && !field.select_all_on_mouse_up());
    doc.focus(&field);
    JAGE_CHECK(field.caret() == 2 && field.selection_anchor() == 2);
    doc.blur(field);
    const ui::Rect r = field.box().world;
    doc.pointer_down({r.x + 2, r.y + 5, ui::PointerButton::Left});
    doc.pointer_up({r.x + 2, r.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(field.caret() == field.selection_anchor());
    doc.blur(field);
    field.set_attribute("select-all-on-focus", "true");
    doc.focus(&field);
    JAGE_CHECK(field.selection_anchor() == 0 && field.caret() == 5);
    ui::DrawList selected_list, plain_list;
    painter.paint(doc, selected_list);
    doc.text_input("X");
    JAGE_CHECK(field.text() == "X" && field.caret() == 1 && field.selection_anchor() == 1);
    painter.paint(doc, plain_list);
    JAGE_CHECK(selected_list.vertices().size() > plain_list.vertices().size());
    field.set_text("abcd");
    field.set_selection(4, 1);
    doc.key_down({ui::Key::Backspace});
    JAGE_CHECK(field.text() == "a" && field.caret() == 1 && field.selection_anchor() == 1);
    field.set_text("abcd");
    field.set_selection(3, 1);
    doc.key_down({ui::Key::Left});
    JAGE_CHECK(field.caret() == 1 && field.selection_anchor() == 1);
    doc.key_down({ui::Key::Right, true});
    JAGE_CHECK(field.caret() == 2 && field.selection_anchor() == 1);
    doc.key_down({ui::Key::A, false, true});
    JAGE_CHECK(field.caret() == 4 && field.selection_anchor() == 0);
    doc.blur(field);
    field.set_attribute("select-all-on-focus", "false");
    field.set_attribute("select-all-on-mouse-up", "true");
    doc.pointer_down({r.x + 2, r.y + 5, ui::PointerButton::Left});
    doc.pointer_up({r.x + 2, r.y + 5, ui::PointerButton::Left});
    JAGE_CHECK(field.selection_anchor() == 0 && field.caret() == 4);
}

JAGE_TEST(interaction, multiline_text_field_vertical_scrollbar_follows_visibility_attribute) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 100px; height: 24px; padding: 0px; border-width: 0px; font-size: 16px; line-height: 20px");
    field.set_attribute("multiline", "true");
    field.set_text("a\nb\nc\nd");
    ui::Painter painter(fonts());
    doc.set_measure(painter.measure());
    (void)doc.update();
    ui::DrawList default_list, auto_list, hidden_list, always_list, short_auto_list;
    painter.paint(doc, default_list);
    field.set_attribute("vertical-scrollbar", "hidden");
    painter.paint(doc, hidden_list);
    field.set_attribute("vertical-scrollbar", "auto");
    painter.paint(doc, auto_list);
    field.set_text("a");
    field.set_attribute("vertical-scrollbar", "always");
    painter.paint(doc, always_list);
    field.set_attribute("vertical-scrollbar", "auto");
    painter.paint(doc, short_auto_list);
    JAGE_CHECK(default_list.vertices().size() == hidden_list.vertices().size());
    JAGE_CHECK(auto_list.vertices().size() > hidden_list.vertices().size());
    JAGE_CHECK(always_list.vertices().size() > short_auto_list.vertices().size());
}

JAGE_TEST(interaction, computed_flex_direction_and_wheel_notch_constant_match_cascade_and_scroll) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& row = box(doc, "VisualElement", "flex-direction: row; width: 100px; height: 20px");
    ui::Element& col_rev = box(doc, "VisualElement", "flex-direction: column-reverse; width: 100px; height: 20px");
    ui::Element& sv = box(doc, "ScrollView", "width: 100px; height: 40px");
    sv.set_attribute("wheel-step", "20");
    sv.child(0)->add(ui::make_element("VisualElement")).set_inline_style("height: 200px");
    (void)doc.update();
    JAGE_CHECK(row.style().flex_direction == ui::FlexDirection::Row);
    JAGE_CHECK(col_rev.style().flex_direction == ui::FlexDirection::ColumnReverse);
    const ui::Rect r = sv.box().world;
    doc.pointer_wheel({r.x + 5, r.y + 5, ui::PointerButton::None, 0, -ui::kWheelUnitsPerNotch});
    JAGE_CHECK(close(sv.box().scroll_y, 20.0f));
}

JAGE_TEST(interaction, pointer_capture_out_on_removal_rejects_recapture) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& group = box(doc, "VisualElement", "width: 100px; height: 60px");
    ui::Element& a = group.add(ui::make_element("VisualElement"));
    a.set_inline_style("width: 40px; height: 20px");
    ui::Element& b = group.add(ui::make_element("VisualElement"));
    b.set_inline_style("width: 40px; height: 20px");
    (void)doc.update();
    int a_lost = 0, b_lost = 0;
    bool recaptured = true;
    a.on_pointer_capture_out = [&](ui::Element& self, std::uint32_t pid) {
        ++a_lost;
        recaptured = doc.capture_pointer(self, pid);
        (void)group.remove(&b);
    };
    b.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) { ++b_lost; };
    JAGE_CHECK(doc.capture_pointer(a, 0));
    JAGE_CHECK(doc.capture_pointer(b, 1));
    ui::ElementPtr detached = doc.root().remove(&group);
    JAGE_CHECK(a_lost == 1 && !recaptured && b_lost == 0);
    JAGE_CHECK(doc.explicit_capture(0) == nullptr && doc.explicit_capture(1) == nullptr);
    detached.reset();
    doc.pointer_move({10, 10});
    doc.pointer_cancel();
}

JAGE_TEST(interaction, pointer_cancel_releasing_or_transferring_capture_fires_capture_out_once) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& a = box(doc, "VisualElement", "width: 50px; height: 30px");
    ui::Element& b = box(doc, "VisualElement", "width: 50px; height: 30px");
    (void)doc.update();
    int a_lost = 0, b_lost = 0;
    a.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) { ++a_lost; };
    b.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) { ++b_lost; };
    a.on_pointer_bubble = [&](ui::Element& self, ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") doc.release_pointer(self, ev.pointer_id);
    };
    JAGE_CHECK(doc.capture_pointer(a, 0));
    doc.pointer_cancel(0);
    JAGE_CHECK(a_lost == 1 && doc.explicit_capture(0) == nullptr);
    // transferring capture inside cancel fires A on transfer and B once on cancel cleanup
    a.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") (void)doc.capture_pointer(b, ev.pointer_id);
    };
    JAGE_CHECK(doc.capture_pointer(a, 0));
    doc.pointer_cancel(0);
    JAGE_CHECK(a_lost == 2 && b_lost == 1 && doc.explicit_capture(0) == nullptr);
}

JAGE_TEST(interaction, multiline_text_field_scrollbar_drags_pages_and_wheels) {
    ui::Document doc;
    doc.set_size(200, 120);
    ui::Element& field = box(doc, "TextField", "width: 100px; height: 40px; padding: 0px; border-width: 0px; font-size: 14px; line-height: 20px");
    field.set_attribute("multiline", "true");
    field.set_attribute("vertical-scrollbar", "auto");
    field.set_text("1\n2\n3\n4\n5\n6\n7\n8\n9\n10");
    ui::Painter painter(fonts());
    doc.set_measure(painter.measure());
    (void)doc.update();
    ui::DrawList dl;
    painter.paint(doc, dl);
    ui::Rect track, thumb;
    float max_scroll = 0;
    JAGE_CHECK(field.multiline_scrollbar(track, thumb, max_scroll) && max_scroll > 40.0f);
    const ui::Rect w = field.box().world;
    // drag the thumb down to the bottom of the track while unfocused and verify paint keeps the scroll
    const float tx = w.x + thumb.x + thumb.width * 0.5f;
    const float ty = w.y + thumb.y + thumb.height * 0.5f;
    doc.pointer_down({tx, ty, ui::PointerButton::Left});
    doc.pointer_move({tx, w.y + track.y + track.height, ui::PointerButton::Left});
    doc.pointer_up({tx, w.y + track.y + track.height, ui::PointerButton::Left});
    dl.clear();
    painter.paint(doc, dl);
    JAGE_CHECK(close(field.box().scroll_y, max_scroll));
    // click the track above the thumb to page up and verify paint keeps it
    const float before_page = field.box().scroll_y;
    doc.pointer_down({tx, w.y + track.y + 1.0f, ui::PointerButton::Left});
    doc.pointer_up({tx, w.y + track.y + 1.0f, ui::PointerButton::Left});
    dl.clear();
    painter.paint(doc, dl);
    JAGE_CHECK(field.box().scroll_y < before_page);
    // wheel over the field scrolls it as well and survives paint
    const float before_wheel = field.box().scroll_y;
    doc.pointer_wheel({w.x + 10.0f, w.y + 10.0f, ui::PointerButton::None, 0, ui::kWheelUnitsPerNotch});
    dl.clear();
    painter.paint(doc, dl);
    JAGE_CHECK(field.box().scroll_y < before_wheel);
}

JAGE_TEST(interaction, text_field_clipboard_copy_cut_and_paste_respect_selection_and_max_length) {
    ui::Document doc;
    doc.set_size(200, 100);
    std::string clip;
    doc.on_clipboard_write = [&](std::string_view s) { clip = std::string(s); };
    doc.on_clipboard_read = [&](std::string& out) { out = clip; return true; };
    ui::Element& field = box(doc, "TextField", "width: 120px; height: 24px; font-size: 14px");
    field.set_text("hello world");
    (void)doc.update();
    doc.focus(&field);
    field.set_selection(5, 0);
    doc.key_down({ui::Key::C, false, true});
    JAGE_CHECK(clip == "hello" && field.text() == "hello world");
    field.set_selection(11, 6);
    doc.key_down({ui::Key::X, false, true});
    JAGE_CHECK(clip == "world" && field.text() == "hello " && field.caret() == 6);
    doc.key_down({ui::Key::V, false, true});
    JAGE_CHECK(field.text() == "hello world" && field.caret() == 11);
    // paste replaces selection and obeys max-length and single-line filtering
    field.set_attribute("max-length", "8");
    clip = "12\n3456";
    field.set_selection(11, 5);
    doc.key_down({ui::Key::V, false, true});
    JAGE_CHECK(field.text() == "hello123" && field.caret() == 8);
    // password fields ignore copy and cut while still allowing paste
    field.set_attribute("max-length", "0");
    field.set_attribute("password", "true");
    field.set_text("secret");
    clip = "kept";
    field.set_selection(6, 0);
    doc.key_down({ui::Key::C, false, true});
    JAGE_CHECK(clip == "kept" && field.text() == "secret");
    doc.key_down({ui::Key::X, false, true});
    JAGE_CHECK(clip == "kept" && field.text() == "secret");
    doc.key_down({ui::Key::V, false, true});
    JAGE_CHECK(field.text() == "kept" && field.caret() == 4);
}

namespace {
// four grapheme clusters: a letter, e with a combining acute, a family joined by ZWJ, a flag of two regional indicators
const std::string kClusters = "W" "e\xCC\x81" "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7" "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA";
std::size_t code_points(const std::string& s) { std::size_t n = 0; for (char c : s) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n; return n; }
ui::Element& password_field(ui::Document& doc, const std::string& text) {
    ui::Element& field = box(doc, "TextField", "width: 160px; height: 24px; font-size: 20px; padding: 0px; border-width: 0px");
    field.set_attribute("password", "true");
    field.set_text(text);
    (void)doc.update();
    doc.focus(&field);
    field.set_caret(code_points(text));
    return field;
}
}  // namespace

// Backspace, Delete and the arrows take a whole grapheme cluster of a password field's real text
JAGE_TEST(interaction, a_password_field_moves_and_deletes_by_cluster) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, kClusters);
    doc.key_down({ui::Key::Backspace});
    std::printf("    after one backspace: %zu code points of %zu\n", code_points(field.text()), code_points(kClusters));
    JAGE_CHECK(field.text() == "W" "e\xCC\x81" "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7");  // the flag
    doc.key_down({ui::Key::Left});
    JAGE_CHECK(field.caret() == 3);  // before the family, after e and its accent
    doc.key_down({ui::Key::Backspace});
    JAGE_CHECK(field.text() == "W" "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7" && field.caret() == 1);
    doc.key_down({ui::Key::Delete});
    JAGE_CHECK(field.text() == "W" && field.caret() == 1);
    doc.key_down({ui::Key::Right});
    JAGE_CHECK(field.caret() == 1);
}

// Typing, a selection replaced by a paste that holds the mask character, and a combining sequence edit the real text
JAGE_TEST(interaction, a_password_field_edits_the_real_text) {
    ui::Document doc;
    doc.set_size(200, 100);
    std::string clip = "\xE2\x80\xA2" "x";
    doc.on_clipboard_read = [&](std::string& out) { out = clip; return true; };
    ui::Element& field = password_field(doc, "hunter2");
    field.set_selection(4, 1);
    doc.key_down({ui::Key::V, false, true});
    JAGE_CHECK(field.text() == "h\xE2\x80\xA2xer2" && field.caret() == 3);
    doc.text_input("e");
    doc.text_input("\xCC\x81");
    JAGE_CHECK(field.text() == "h\xE2\x80\xA2xe\xCC\x81" "er2" && field.caret() == 5);
    doc.key_down({ui::Key::Backspace});
    std::printf("    after the combining sequence and one backspace: %s\n", field.text().c_str());
    JAGE_CHECK(field.text() == "h\xE2\x80\xA2xer2" && field.caret() == 3);
    std::string copied = "kept";
    doc.on_clipboard_write = [&](std::string_view s) { copied = std::string(s); };
    field.set_attribute("reveal", "true");
    field.set_selection(6, 0);
    doc.key_down({ui::Key::C, false, true});
    doc.key_down({ui::Key::X, false, true});
    JAGE_CHECK(copied == "kept" && field.text() == "h\xE2\x80\xA2xer2");  // revealed, it still copies and cuts nothing
}

JAGE_TEST(interaction, a_focused_password_field_enters_and_leaves_secure_text_input) {
#if defined(__APPLE__) && TARGET_OS_OSX
    const bool os_before = IsSecureEventInputEnabled() != 0;
    const bool os_grants = quartz_login_session();
    std::printf("    macOS secure event input: %s\n", os_grants ? "logged-in session, OS flag checked" : "no logged-in session, OS flag not checked");
#endif
    std::uint64_t e0 = 0, d0 = 0, e1 = 0, d1 = 0;
    jage::platform::secure_text_input_counts(e0, d0);
    JAGE_CHECK(jage::platform::secure_text_input_balance() == 0);
    {
        ui::Document doc;
        doc.set_size(200, 100);
        ui::Element& plain = box(doc, "TextField", "width: 120px; height: 24px");
        ui::Element& pw = box(doc, "TextField", "width: 120px; height: 24px");
        pw.set_attribute("password", "true");
        (void)doc.update();
        // focusing a plain field does not enter secure input
        doc.focus(&plain);
        JAGE_CHECK(jage::platform::secure_text_input_balance() == 0 && !doc.secure_text_input());
        // focusing a password field enters secure input (and macOS SecureEventInput)
        doc.focus(&pw);
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(doc.secure_text_input() && jage::platform::secure_text_input_balance() == 1 && e1 == e0 + 1 && d1 == d0);
#if defined(__APPLE__) && TARGET_OS_OSX
        JAGE_CHECK(jage::platform::backend::macos_secure_event_input_held());
        if (os_grants) JAGE_CHECK(IsSecureEventInputEnabled() != 0);
#endif
        // blur leaves secure input
        doc.blur(pw);
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(!doc.secure_text_input() && jage::platform::secure_text_input_balance() == 0 && e1 == d1);
#if defined(__APPLE__) && TARGET_OS_OSX
        JAGE_CHECK(!jage::platform::backend::macos_secure_event_input_held());
        if (!os_before) JAGE_CHECK(IsSecureEventInputEnabled() == 0);
#endif
        // window deactivation leaves secure input even though the field keeps logical focus; window focus re-enters it
        doc.focus(&pw);
        JAGE_CHECK(jage::platform::secure_text_input_balance() == 1);
        doc.window_blur();
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(doc.focused() == &pw && !doc.secure_text_input() && jage::platform::secure_text_input_balance() == 0 && e1 == d1);
        doc.window_focus();
        JAGE_CHECK(doc.secure_text_input() && jage::platform::secure_text_input_balance() == 1);
        // toggling password attribute off/on while focused leaves and re-enters secure input
        pw.set_attribute("password", "false");
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(!doc.secure_text_input() && jage::platform::secure_text_input_balance() == 0 && e1 == d1);
        pw.set_attribute("password", "true");
        JAGE_CHECK(doc.secure_text_input() && jage::platform::secure_text_input_balance() == 1);
        // removing the focused password field leaves secure input
        (void)doc.root().remove(&pw);
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(!doc.secure_text_input() && jage::platform::secure_text_input_balance() == 0 && e1 == d1);
        // reloading markup while focused leaves secure input
        ui::Element& pw_reload = box(doc, "TextField", "width: 120px; height: 24px");
        pw_reload.set_attribute("password", "true");
        (void)doc.update();
        doc.focus(&pw_reload);
        JAGE_CHECK(jage::platform::secure_text_input_balance() == 1);
        JAGE_CHECK(doc.load_markup("<UI><TextField name=\"pw\" password=\"true\"/></UI>"));
        jage::platform::secure_text_input_counts(e1, d1);
        JAGE_CHECK(!doc.secure_text_input() && jage::platform::secure_text_input_balance() == 0 && e1 == d1);
        // two documents on the same window balance independently without stomping each other
        ui::Document other;
        other.set_size(200, 100);
        ui::Element& other_plain = box(other, "TextField", "width: 120px; height: 24px");
        (void)doc.update();
        (void)other.update();
        doc.focus(doc.find("pw"));
        other.focus(&other_plain);
        other.blur(other_plain);
        JAGE_CHECK(jage::platform::secure_text_input_balance() == 1);
        // destroying the Document while a password field is focused leaves secure input
    }
    jage::platform::secure_text_input_counts(e1, d1);
    JAGE_CHECK(jage::platform::secure_text_input_balance() == 0 && e1 == d1);
#if defined(__APPLE__) && TARGET_OS_OSX
    JAGE_CHECK(!jage::platform::backend::macos_secure_event_input_held());
    if (!os_before) JAGE_CHECK(IsSecureEventInputEnabled() == 0);
#endif
}

JAGE_TEST(interaction, supplementary_plane_text_from_platform_arrives_as_four_utf8_bytes) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 120px; height: 24px; font-size: 14px");
    (void)doc.update();
    doc.focus(&field);
    std::vector<jage::platform::Event> events;
    (void)jage::platform::poll_events(events);
    const std::uint16_t smile[] = {0xD83Du, 0xDE00u};
#if defined(__APPLE__) && TARGET_OS_OSX
    jage::platform::backend::macos_deliver_key_text(0, smile);
#else
    jage::platform::backend::queue_utf16_text(0, smile);
#endif
    (void)jage::platform::poll_events(events);
    doc.text_input(jage::platform::frame_text());
    JAGE_CHECK(field.text().size() == 4 && field.text() == "\xF0\x9F\x98\x80");
    doc.key_down({ui::Key::Backspace});
    JAGE_CHECK(field.text().empty());
    // a password field stores the same four UTF-8 bytes and deletes the whole cluster on one Backspace
    field.set_attribute("password", "true");
#if defined(__APPLE__) && TARGET_OS_OSX
    jage::platform::backend::macos_deliver_key_text(0, smile);
#else
    jage::platform::backend::queue_utf16_text(0, smile);
#endif
    (void)jage::platform::poll_events(events);
    doc.text_input(jage::platform::frame_text());
    JAGE_CHECK(field.text().size() == 4 && field.text() == "\xF0\x9F\x98\x80");
    doc.key_down({ui::Key::Backspace});
    JAGE_CHECK(field.text().empty());
}

// A password field is one line: multiline is ignored, Enter and pasted line breaks add nothing
JAGE_TEST(interaction, a_password_field_is_one_line) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 160px; height: 24px; font-size: 20px");
    field.set_attribute("multiline", "true");
    field.set_attribute("password", "true");
    (void)doc.update();
    doc.focus(&field);
    doc.text_input("a\nb");
    doc.key_down({ui::Key::Enter});
    doc.text_input("c");
    std::printf("    text: %zu code points, multiline %d\n", code_points(field.text()), field.multiline());
    JAGE_CHECK(field.text() == "abc" && !field.multiline());
}

// A click lands by the masked run: one column per cluster, the caret on the cluster's real boundary
JAGE_TEST(interaction, a_password_field_maps_a_pointer_hit_by_its_masked_run) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "e\xCC\x81" "e\xCC\x81" "e\xCC\x81");
    const ui::Rect r = field.box().world;
    doc.pointer_down({r.x + 24, r.y + 12, ui::PointerButton::Left});  // the third column at 0.6 em of 20 px
    doc.pointer_up({r.x + 24, r.y + 12, ui::PointerButton::Left});
    std::printf("    caret after the click: %zu\n", field.caret());
    JAGE_CHECK(field.caret() == 4);
}

// The UI dump (jage ui layout, an input script's ui step) shows the masked run, also while the field is revealed
JAGE_TEST(interaction, a_password_field_dump_shows_the_masked_run_also_revealed) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "s3cr" "e\xCC\x81" "t");
    const std::string masked = "\"\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\"";
    const std::string dump = doc.dump();
    std::printf("    dump holds the text: %d, the masked run: %d\n", dump.find("s3cr") != std::string::npos, dump.find(masked) != std::string::npos);
    JAGE_CHECK(dump.find("s3cr") == std::string::npos && dump.find(masked) != std::string::npos);
    field.set_attribute("reveal", "true");
    (void)doc.update();
    const std::string revealed = doc.dump();
    JAGE_CHECK(revealed.find("s3cr") == std::string::npos && revealed.find(masked) != std::string::npos);
}

// Laying out and painting a password field rasterises its mask glyph and none of its characters
JAGE_TEST(interaction, a_password_field_rasterises_only_its_mask_glyph) {
    auto set = fonts();
    ui::Painter painter(set);
    ui::Document doc;
    doc.set_measure(painter.measure());
    doc.set_size(200, 100);
    (void)password_field(doc, "QZJK");
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    std::size_t glyphs = 0;
    for (std::size_t i = 0; i < set->count(); ++i) glyphs += set->face(i).glyphs_rasterised();
    std::printf("    glyphs rasterised: %zu\n", glyphs);
    JAGE_CHECK(glyphs == 1);
}

// Losing focus hides a revealed password field again
JAGE_TEST(interaction, a_password_field_clears_reveal_when_it_loses_focus) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "s3cr3t");
    ui::Element& other = box(doc, "TextField", "width: 100px; height: 24px");
    field.set_attribute("reveal", "true");
    JAGE_CHECK(!field.masked());
    doc.focus(&other);
    std::printf("    reveal after the blur: %s\n", field.attribute("reveal").c_str());
    JAGE_CHECK(field.attribute("reveal") == "false" && field.masked());
}

// A password field's caret stands between clusters: after a click while revealed and after password mode is switched on
JAGE_TEST(interaction, a_password_fields_caret_never_stands_inside_a_cluster) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "e\xCC\x81" "x");
    field.set_attribute("reveal", "true");
    const ui::Rect r = field.box().world;
    doc.pointer_down({r.x + 12, r.y + 12, ui::PointerButton::Left});  // the second code point, the accent
    doc.pointer_up({r.x + 12, r.y + 12, ui::PointerButton::Left});
    const std::size_t clicked = field.caret();
    doc.key_down({ui::Key::Delete});
    std::printf("    caret after a revealed click %zu, text after Delete %zu code points\n", clicked, code_points(field.text()));
    JAGE_CHECK(clicked == 0 && field.text() == "x");
    ui::Element& plain = box(doc, "TextField", "width: 160px; height: 24px; font-size: 20px");
    plain.set_text("ae\xCC\x81");
    plain.set_selection(2, 3);
    plain.set_attribute("password", "true");
    std::printf("    caret and anchor after switching on: %zu %zu\n", plain.caret(), plain.selection_anchor());
    JAGE_CHECK(plain.caret() == 1 && plain.selection_anchor() == 3);
}

// A password field shows no scrollbar, multiline and vertical-scrollbar notwithstanding
JAGE_TEST(interaction, a_password_field_shows_no_scrollbar) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 160px; height: 24px; font-size: 20px");
    field.set_attribute("multiline", "true");
    field.set_attribute("vertical-scrollbar", "always");
    field.set_attribute("password", "true");
    field.set_text("a\nb\nc\nd");
    (void)doc.update();
    ui::Rect track, thumb;
    float max_scroll = 0;
    const bool bar = field.multiline_scrollbar(track, thumb, max_scroll);
    std::printf("    scrollbar: %d\n", bar);
    JAGE_CHECK(!bar);
}

// Switching a painted field to password at run time: the dump masks at once and painting rasterises no glyph of its text
JAGE_TEST(interaction, a_field_switched_to_password_shows_only_its_mask_at_once) {
    auto set = fonts();
    ui::Painter painter(set);
    ui::Document doc;
    doc.set_measure(painter.measure());
    doc.set_size(200, 100);
    ui::Element& field = box(doc, "TextField", "width: 160px; height: 24px; font-size: 20px");
    field.set_text("QZ");
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    const auto rasterised = [&] { std::size_t n = 0; for (std::size_t i = 0; i < set->count(); ++i) n += set->face(i).glyphs_rasterised(); return n; };
    const std::size_t clear = rasterised();
    field.set_attribute("password", "true");
    const bool dump_masked = doc.dump().find("QZ") == std::string::npos;
    field.set_text("QZJK");
    (void)doc.update();
    list.clear();
    painter.paint(doc, list);
    std::printf("    glyphs before the switch %zu, after %zu, dump masked %d\n", clear, rasterised(), dump_masked);
    JAGE_CHECK(dump_masked && clear == 2 && rasterised() == 3);  // the bullet only: J and K are never rasterised
}

// A long password scrolls to keep the caret in view and draws only its mask
JAGE_TEST(interaction, a_long_password_scrolls_to_its_caret) {
    auto set = fonts();
    ui::Painter painter(set);
    ui::Document doc;
    doc.set_measure(painter.measure());
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, std::string(60, 'Q'));
    (void)doc.update();
    ui::DrawList list;
    painter.paint(doc, list);
    std::size_t glyphs = 0;
    for (std::size_t i = 0; i < set->count(); ++i) glyphs += set->face(i).glyphs_rasterised();
    const float inner = field.box().world.width, content = field.box().content_width, scroll = field.box().scroll_x;
    std::printf("    content %.1f in %.1f, scrolled %.1f, glyphs %zu\n", static_cast<double>(content), static_cast<double>(inner), static_cast<double>(scroll), glyphs);
    JAGE_CHECK(content > inner && scroll > 0 && scroll >= content - inner - 1.0f && glyphs == 1);
}

// The wrapper of a labelled password field is protected like the field: the dump omits its text, the caption stays
JAGE_TEST(interaction, a_password_fields_wrapper_dump_omits_its_text) {
    ui::Document doc;
    doc.set_size(300, 100);
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"w\" class=\"jage-text-field\" text=\"q29-authored-secret\"><Label text=\"Password\"/><TextField name=\"pw\" password=\"true\" style=\"width: 120px\"/></VisualElement></UI>"));
    if (ui::Element* w = doc.find("w")) { w->mark_field_wrapper(); w->set_attribute("class", "other"); }  // the class protects nothing, the mark does
    (void)doc.update();
    doc.focus(doc.find("pw"));
    doc.text_input("q29-typed");
    (void)doc.update();
    const std::string dump = doc.dump();
    std::printf("    dump holds the authored text %d, the typed text %d, the caption %d\n", dump.find("q29-authored") != std::string::npos, dump.find("q29-typed") != std::string::npos, dump.find("\"Password\"") != std::string::npos);
    JAGE_CHECK(dump.find("q29-") == std::string::npos && dump.find("\"Password\"") != std::string::npos);
}

// A held selection snaps to the new text's clusters when the text changes, so typing replaces whole clusters
JAGE_TEST(interaction, a_password_field_snaps_a_held_selection_when_its_text_changes) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "abcdefgh");
    field.set_selection(1, 5);
    field.set_text("e\xCC\x81" "x");
    doc.text_input("Q");
    std::printf("    after typing over the held selection: %s\n", field.text().c_str());
    JAGE_CHECK(field.text() == "Q");
}

// Only the labelled field's wrapper (class jage-text-field) is protected: any other parent of a password field keeps its text
JAGE_TEST(interaction, a_label_holding_a_password_field_keeps_its_text) {
    ui::Document doc;
    doc.set_size(300, 100);
    JAGE_CHECK(doc.load_markup("<UI><Label name=\"l\" text=\"Sign in\"><TextField password=\"true\" text=\"abc\"/></Label></UI>"));
    (void)doc.update();
    const std::string dump = doc.dump(), markup = ui::serialize_markup(doc.root());
    std::printf("    dump keeps the label %d, markup keeps it %d, the field's text in either %d\n", dump.find("\"Sign in\"") != std::string::npos, markup.find("Sign in") != std::string::npos,
                dump.find("abc") != std::string::npos || markup.find("abc") != std::string::npos);
    JAGE_CHECK(dump.find("\"Sign in\"") != std::string::npos && markup.find("Sign in") != std::string::npos && dump.find("abc") == std::string::npos && markup.find("abc") == std::string::npos);
}

// A joiner typed between two emoji makes one cluster: the caret stands after it, not before
JAGE_TEST(interaction, a_password_fields_caret_follows_an_insertion_that_joins_clusters) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "\xF0\x9F\x91\xA8\xF0\x9F\x91\xA9");
    field.set_caret(1);
    doc.text_input("\xE2\x80\x8D");
    std::printf("    caret after the joiner: %zu of %zu\n", field.caret(), code_points(field.text()));
    JAGE_CHECK(field.caret() == 3);
}

// Deactivating the window hides a revealed password field again; the field keeps its focus
JAGE_TEST(interaction, a_password_field_clears_reveal_when_the_window_loses_focus) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& field = password_field(doc, "s3cr3t");
    field.set_attribute("reveal", "true");
    doc.window_blur();
    std::printf("    reveal after the window blur: %s, focused %d\n", field.attribute("reveal").c_str(), doc.focused() == &field);
    JAGE_CHECK(field.attribute("reveal") == "false" && field.masked() && doc.focused() == &field);
}

JAGE_TEST(interaction, disabling_or_hiding_an_element_or_ancestor_releases_capture_press_and_focus) {
    ui::Document doc;
    doc.set_size(240, 140);
    ui::Element& container = box(doc, "VisualElement", "width: 220px; height: 120px");
    ui::Element& btn = container.add(ui::make_element("Button"));
    btn.set_inline_style("width: 100px; height: 40px");
    int clicks = 0, blurs = 0, cap_out = 0;
    btn.on_click = [&](ui::Element&) { ++clicks; };
    btn.on_blur = [&](ui::Element&) { ++blurs; };
    btn.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) { ++cap_out; };
    (void)doc.update();

    // 1. Disabling the element itself releases capture, press (without click), and focus.
    doc.pointer_down({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(doc.focused() == &btn && btn.has_pseudo(ui::Pseudo::Active));
    JAGE_CHECK(doc.capture_pointer(btn, 0) && doc.captured(0) == &btn);
    btn.set_enabled(false);
    JAGE_CHECK(doc.focused() == nullptr && blurs == 1);
    JAGE_CHECK(doc.captured(0) == nullptr && cap_out == 1 && !btn.has_pseudo(ui::Pseudo::Active));
    JAGE_CHECK(!doc.capture_pointer(btn, 0));
    doc.pointer_up({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(clicks == 0);

    // 2. Disabling an ancestor releases a descendant's capture, press (without click), and focus, and blocks clicks.
    btn.set_enabled(true);
    (void)doc.update();
    doc.pointer_down({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(doc.focused() == &btn && doc.capture_pointer(btn, 0));
    container.set_enabled(false);
    JAGE_CHECK(doc.focused() == nullptr && blurs == 2);
    JAGE_CHECK(doc.captured(0) == nullptr && cap_out == 2 && !btn.has_pseudo(ui::Pseudo::Active));
    doc.pointer_up({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(clicks == 0);
    doc.pointer_down({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    doc.pointer_up({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(doc.focused() == nullptr && clicks == 0);

    // 3. Hiding a container via display: none clears focus, capture and press during Document::update and emits blur.
    container.set_enabled(true);
    (void)doc.update();
    doc.pointer_down({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(doc.focused() == &btn && doc.capture_pointer(btn, 0));
    container.set_inline_property("display", "none");
    (void)doc.update();
    JAGE_CHECK(doc.focused() == nullptr && blurs == 3);
    JAGE_CHECK(doc.captured(0) == nullptr && cap_out == 3 && !btn.has_pseudo(ui::Pseudo::Active));
    doc.pointer_up({20, 20, ui::PointerButton::Left, 0, 0, 1, false, false, false, false, 0});
    JAGE_CHECK(clicks == 0);

    // 4. Setting visibility: hidden on an ancestor clears focus and emits blur during Document::update.
    container.set_inline_property("display", "flex");
    (void)doc.update();
    doc.focus(&btn);
    JAGE_CHECK(doc.focused() == &btn);
    container.set_inline_property("visibility", "hidden");
    (void)doc.update();
    JAGE_CHECK(doc.focused() == nullptr && blurs == 4);
}

JAGE_TEST(interaction, clicking_an_open_dropdown_header_closes_its_popup) {
    ui::Document doc;
    doc.set_size(240, 200);
    ui::Element& dd = box(doc, "Dropdown", "width: 120px; height: 28px");
    dd.set_attribute("choices", "Alpha,Beta,Gamma");
    (void)doc.update();
    auto popup_open = [&] {
        for (const ui::ElementPtr& c : doc.root().children())
            if (c->has_class("jage-dropdown__popup")) return true;
        return false;
    };
    const ui::Rect r = dd.box().world;
    doc.pointer_down({r.x + 10, r.y + 10, ui::PointerButton::Left});
    doc.pointer_up({r.x + 10, r.y + 10, ui::PointerButton::Left});
    (void)doc.update();
    JAGE_CHECK(popup_open());
    doc.pointer_down({r.x + 10, r.y + 10, ui::PointerButton::Left});
    doc.pointer_up({r.x + 10, r.y + 10, ui::PointerButton::Left});
    (void)doc.update();
    JAGE_CHECK(!popup_open());
}

JAGE_TEST(interaction, a_dropdowns_choice_may_hold_a_comma) {
    std::string list;
    for (const char* text : {"1,280 x 800", "", "C:\\", "a|b"}) ui::append_choice(list, text);
    JAGE_CHECK(list == "1\\,280 x 800,C:\\\\,a|b" && ui::choice_count(list) == 3 && ui::choice_count(",a,,b\\c,") == 2);
    ui::Document doc;
    doc.set_size(240, 200);
    ui::Element& dd = box(doc, "Dropdown", "width: 120px; height: 28px");
    dd.set_attribute("choices", list);
    const auto label = [&] { (void)doc.update(); return std::string(dd.children()[0]->text()); };
    JAGE_CHECK(label() == "1,280 x 800");
    doc.focus(&dd);
    doc.key_down({ui::Key::Right});
    JAGE_CHECK(dd.selected_index() == 1 && label() == "C:\\");
    doc.key_down({ui::Key::Right});
    JAGE_CHECK(dd.selected_index() == 2 && label() == "a|b");
    doc.key_down({ui::Key::Right});
    JAGE_CHECK(dd.selected_index() == 0);
}

JAGE_TEST(interaction, open_dropdown_popup_closes_when_owner_is_disabled_hidden_removed_or_unloaded) {
    auto popup_of = [](ui::Document& d) -> ui::Element* {
        for (const ui::ElementPtr& c : d.root().children())
            if (c->has_class("jage-dropdown__popup")) return c.get();
        return nullptr;
    };
    auto open_popup = [&](ui::Document& d, ui::Element& dd, ui::Point& item_pt) {
        const ui::Rect r = dd.box().world;
        d.pointer_down({r.x + 10, r.y + 10, ui::PointerButton::Left});
        d.pointer_up({r.x + 10, r.y + 10, ui::PointerButton::Left});
        (void)d.update();
        ui::Element* pop = popup_of(d);
        const std::vector<ui::Element*> items = d.query(".jage-dropdown__item");
        JAGE_CHECK(pop != nullptr && items.size() >= 2);
        if (pop != nullptr && items.size() >= 2) {
            const ui::Rect ir = items[1]->box().world;
            item_pt = {ir.x + ir.width * 0.5f, ir.y + ir.height * 0.5f};
        }
    };
    auto click_at = [](ui::Document& d, ui::Point pt) {
        d.pointer_down({pt.x, pt.y, ui::PointerButton::Left});
        d.pointer_up({pt.x, pt.y, ui::PointerButton::Left});
    };

    ui::Document doc;
    doc.set_size(240, 200);
    ui::Element& container = box(doc, "VisualElement", "width: 200px; height: 100px");
    ui::Element& dd = container.add(ui::make_element("Dropdown"));
    dd.set_inline_style("width: 120px; height: 28px");
    dd.set_attribute("choices", "Alpha,Beta,Gamma");
    int changes = 0;
    dd.on_change = [&](ui::Element&) { ++changes; };
    (void)doc.update();

    // 1. Disabling the owner closes the popup immediately and blocks clicks where it stood.
    ui::Point pt{};
    open_popup(doc, dd, pt);
    dd.set_enabled(false);
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    // 2. Disabling an ancestor closes the popup immediately.
    dd.set_enabled(true);
    (void)doc.update();
    open_popup(doc, dd, pt);
    container.set_enabled(false);
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    // 3. Hiding the owner via display: none closes the popup on update.
    container.set_enabled(true);
    (void)doc.update();
    open_popup(doc, dd, pt);
    dd.set_inline_property("display", "none");
    (void)doc.update();
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    // 4. Hiding an ancestor via visibility: hidden closes the popup on update.
    dd.set_inline_property("display", "flex");
    (void)doc.update();
    open_popup(doc, dd, pt);
    container.set_inline_property("visibility", "hidden");
    (void)doc.update();
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    // 5. Hiding the panel root (display: none and visibility: hidden) closes the popup on update.
    container.set_inline_property("visibility", "visible");
    (void)doc.update();
    open_popup(doc, dd, pt);
    doc.root().set_inline_property("display", "none");
    (void)doc.update();
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    doc.root().set_inline_property("display", "flex");
    (void)doc.update();
    open_popup(doc, dd, pt);
    doc.root().set_inline_property("visibility", "hidden");
    (void)doc.update();
    JAGE_CHECK(popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd.selected_index() == 0 && changes == 0);

    // 6. Removing the owner closes the popup immediately.
    doc.root().set_inline_property("visibility", "visible");
    (void)doc.update();
    open_popup(doc, dd, pt);
    ui::ElementPtr removed_dd = container.remove(&dd);
    JAGE_CHECK(removed_dd != nullptr && popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(removed_dd->selected_index() == 0 && changes == 0);

    // 7. Removing an ancestor of the owner closes the popup immediately.
    ui::Element& dd2 = container.add(std::move(removed_dd));
    (void)doc.update();
    open_popup(doc, dd2, pt);
    ui::ElementPtr removed_container = doc.root().remove(&container);
    JAGE_CHECK(removed_container != nullptr && popup_of(doc) == nullptr);
    click_at(doc, pt);
    JAGE_CHECK(dd2.selected_index() == 0 && changes == 0);

    // 8. Unloading/reloading the document closes any open popup.
    (void)doc.root().add(std::move(removed_container));
    (void)doc.update();
    open_popup(doc, dd2, pt);
    JAGE_CHECK(doc.load_markup("<UI/>"));
    (void)doc.update();
    JAGE_CHECK(popup_of(doc) == nullptr);
}

JAGE_TEST(interaction, hiding_panel_root_or_unloading_document_releases_focus) {
    ui::Document doc;
    doc.set_size(240, 140);
    JAGE_CHECK(doc.load_markup(R"(<UI><TextField name="tf" style="width: 120px; height: 28px"/></UI>)"));
    ui::Element* tf = doc.find("tf");
    JAGE_CHECK(tf != nullptr);
    int blurs = 0;
    tf->on_blur = [&](ui::Element&) { ++blurs; };
    (void)doc.update();

    doc.focus(tf);
    JAGE_CHECK(doc.focused() == tf);
    doc.root().set_inline_property("display", "none");
    (void)doc.update();
    JAGE_CHECK(doc.focused() == nullptr && blurs == 1);

    doc.root().set_inline_property("display", "flex");
    (void)doc.update();
    doc.focus(tf);
    JAGE_CHECK(doc.focused() == tf);
    doc.root().set_inline_property("visibility", "hidden");
    (void)doc.update();
    JAGE_CHECK(doc.focused() == nullptr && blurs == 2);

    doc.root().set_inline_property("visibility", "visible");
    (void)doc.update();
    doc.focus(tf);
    JAGE_CHECK(doc.focused() == tf);
    JAGE_CHECK(doc.load_markup("<UI/>"));
    JAGE_CHECK(doc.focused() == nullptr && blurs == 3);
}

JAGE_TEST(interaction, native_pointer_down_handler_removing_element_does_not_touch_freed_element_or_reinstall_press) {
    // 1. Destroying the element in its own native on_pointer down handler must not dereference it or reinstall press.
    {
        ui::Document doc;
        doc.set_size(240, 140);
        ui::Element& container = box(doc, "VisualElement", "width: 200px; height: 100px");
        ui::Element& btn = container.add(ui::make_element("Button"));
        btn.set_inline_style("width: 100px; height: 40px");
        int downs = 0;
        btn.on_pointer = [&](ui::Element&, const ui::PointerEventRef& ev) {
            if (ev.kind == "down") { ++downs; container.clear_children(); }
        };
        (void)doc.update();
        doc.pointer_down({20, 20, ui::PointerButton::Left});
        JAGE_CHECK(downs == 1 && doc.captured(0) == nullptr && doc.focused() == nullptr);
        doc.pointer_up({20, 20, ui::PointerButton::Left});
    }
    // 2. Detaching and retaining the element in on_pointer down must not leave it installed as pressed or focused.
    {
        ui::Document doc;
        doc.set_size(240, 140);
        ui::Element& container = box(doc, "VisualElement", "width: 200px; height: 100px");
        ui::Element& btn = container.add(ui::make_element("Button"));
        btn.set_inline_style("width: 100px; height: 40px");
        ui::ElementPtr retained;
        btn.on_pointer = [&](ui::Element& self, const ui::PointerEventRef& ev) {
            if (ev.kind == "down") retained = container.remove(&self);
        };
        (void)doc.update();
        doc.pointer_down({20, 20, ui::PointerButton::Left});
        JAGE_CHECK(retained != nullptr && doc.captured(0) == nullptr && doc.focused() == nullptr);
    }
}

JAGE_TEST(interaction, disabling_element_from_on_focus_does_not_reinstall_press_or_fire_click) {
    ui::Document doc;
    doc.set_size(240, 140);
    ui::Element& btn = box(doc, "Button", "width: 100px; height: 40px");
    int clicks = 0, blurs = 0;
    btn.on_focus = [&](ui::Element& self) { self.set_enabled(false); };
    btn.on_blur = [&](ui::Element&) { ++blurs; };
    btn.on_click = [&](ui::Element&) { ++clicks; };
    (void)doc.update();

    doc.pointer_down({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(doc.focused() == nullptr && blurs == 1);
    JAGE_CHECK(doc.captured(0) == nullptr && !btn.has_pseudo(ui::Pseudo::Active));
    doc.pointer_up({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 0);
}

JAGE_TEST(interaction, disabling_or_hiding_a_captured_or_pressed_element_cancels_releases_capture_then_blurs_in_order) {
    ui::Document doc;
    doc.set_size(240, 140);
    ui::Element& container = box(doc, "VisualElement", "width: 220px; height: 120px");
    ui::Element& btn = container.add(ui::make_element("Button"));
    btn.set_inline_style("width: 100px; height: 40px");
    std::vector<std::string> order;
    bool saw_stale_state = false;
    int clicks = 0;
    auto check_clean = [&] {
        if (doc.captured(0) != nullptr || btn.has_pseudo(ui::Pseudo::Active)) saw_stale_state = true;
    };
    btn.on_pointer_bubble = [&](ui::Element&, ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") { check_clean(); order.emplace_back("cancel"); }
    };
    btn.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) {
        check_clean();
        order.emplace_back("capture-out");
    };
    btn.on_blur = [&](ui::Element&) {
        check_clean();
        order.emplace_back("blur");
    };
    btn.on_click = [&](ui::Element&) { ++clicks; };
    (void)doc.update();

    // 1. Disabling while pressed, focused and explicitly captured: state cleared first, then cancel -> capture-out -> blur.
    doc.pointer_down({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(doc.focused() == &btn && doc.capture_pointer(btn, 0));
    btn.set_enabled(false);
    JAGE_CHECK(!saw_stale_state);
    JAGE_CHECK(order == std::vector<std::string>({"cancel", "capture-out", "blur"}));
    doc.pointer_up({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 0);

    // 2. Hiding an ancestor via display: none + update emits the exact same clean sequence.
    btn.set_enabled(true);
    order.clear();
    saw_stale_state = false;
    (void)doc.update();
    doc.pointer_down({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(doc.focused() == &btn && doc.capture_pointer(btn, 0));
    container.set_inline_property("display", "none");
    (void)doc.update();
    JAGE_CHECK(!saw_stale_state);
    JAGE_CHECK(order == std::vector<std::string>({"cancel", "capture-out", "blur"}));
    doc.pointer_up({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 0);
}

JAGE_TEST(interaction, unloading_document_during_drag_cancels_releases_capture_then_blurs_before_destruction) {
    ui::Document doc;
    doc.set_size(240, 140);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="drag" style="width: 100px; height: 40px"/><TextField name="tf" style="width: 120px; height: 28px"/></UI>)"));
    ui::Element* drag = doc.find("drag");
    ui::Element* tf = doc.find("tf");
    JAGE_CHECK(drag != nullptr && tf != nullptr);
    if (drag == nullptr || tf == nullptr) return;
    std::vector<std::string> order;
    bool state_clean = true;
    bool alive_during_callbacks = true;
    int clicks = 0;
    drag->on_pointer_bubble = [&](ui::Element& self, ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") {
            if (doc.captured(0) != nullptr || self.has_pseudo(ui::Pseudo::Active)) state_clean = false;
            if (self.document() != &doc || self.name() != "drag" || doc.focused() != tf) alive_during_callbacks = false;
            if (doc.capture_pointer(self, 0)) state_clean = false;
            order.emplace_back("cancel:drag");
        }
    };
    drag->on_pointer_capture_out = [&](ui::Element& self, std::uint32_t pid) {
        if (pid != 0 || doc.captured(0) != nullptr || self.has_pseudo(ui::Pseudo::Active)) state_clean = false;
        if (self.document() != &doc || self.name() != "drag" || doc.focused() != tf) alive_during_callbacks = false;
        order.emplace_back("capture-out:drag");
    };
    drag->on_click = [&](ui::Element&) { ++clicks; };
    tf->on_blur = [&](ui::Element& self) {
        if (doc.captured(0) != nullptr || doc.focused() != nullptr) state_clean = false;
        if (self.document() != &doc || self.name() != "tf") alive_during_callbacks = false;
        order.emplace_back("blur:tf");
    };
    (void)doc.update();

    // Begin a drag with explicit capture while another element holds focus.
    doc.pointer_down({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(doc.capture_pointer(*drag, 0));
    doc.focus(tf);
    doc.pointer_move({60, 25});
    JAGE_CHECK(doc.captured(0) == drag && doc.focused() == tf);

    // Unload the document: cancel -> capture-out -> blur before old elements are destroyed.
    JAGE_CHECK(doc.load_markup("<UI/>"));
    JAGE_CHECK(state_clean && alive_during_callbacks);
    JAGE_CHECK(order == std::vector<std::string>({"cancel:drag", "capture-out:drag", "blur:tf"}));
    JAGE_CHECK(doc.captured(0) == nullptr && doc.focused() == nullptr);
    doc.pointer_up({60, 25, ui::PointerButton::Left});
    JAGE_CHECK(clicks == 0);
}

JAGE_TEST(interaction, reloading_document_during_drag_cancels_releases_capture_then_blurs_before_destruction) {
    ui::Document doc;
    doc.set_size(240, 140);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="drag" style="width: 100px; height: 40px"/></UI>)"));
    ui::Element* drag = doc.find("drag");
    JAGE_CHECK(drag != nullptr);
    if (drag == nullptr) return;
    std::vector<std::string> order;
    bool state_clean = true;
    bool alive_during_callbacks = true;
    int old_clicks = 0;
    drag->on_pointer_bubble = [&](ui::Element& self, ui::PointerEventRef& ev) {
        if (ev.kind == "cancel") {
            if (doc.captured(0) != nullptr || self.has_pseudo(ui::Pseudo::Active)) state_clean = false;
            if (self.document() != &doc || self.name() != "drag" || doc.focused() != &self) alive_during_callbacks = false;
            order.emplace_back("cancel");
        }
    };
    drag->on_pointer_capture_out = [&](ui::Element& self, std::uint32_t pid) {
        if (pid != 0 || doc.captured(0) != nullptr || self.has_pseudo(ui::Pseudo::Active)) state_clean = false;
        if (self.document() != &doc || self.name() != "drag" || doc.focused() != &self) alive_during_callbacks = false;
        order.emplace_back("capture-out");
    };
    drag->on_blur = [&](ui::Element& self) {
        if (doc.captured(0) != nullptr || doc.focused() != nullptr) state_clean = false;
        if (self.document() != &doc || self.name() != "drag") alive_during_callbacks = false;
        order.emplace_back("blur");
    };
    drag->on_click = [&](ui::Element&) { ++old_clicks; };
    (void)doc.update();

    doc.pointer_down({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(doc.capture_pointer(*drag, 0) && doc.focused() == drag);
    doc.pointer_move({80, 20});

    // Reload with new markup while the old button holds capture, press and focus.
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="next" style="width: 100px; height: 40px"/></UI>)"));
    JAGE_CHECK(state_clean && alive_during_callbacks);
    JAGE_CHECK(order == std::vector<std::string>({"cancel", "capture-out", "blur"}));
    JAGE_CHECK(doc.captured(0) == nullptr && doc.focused() == nullptr);
    doc.pointer_up({80, 20, ui::PointerButton::Left});
    JAGE_CHECK(old_clicks == 0);

    ui::Element* next = doc.find("next");
    JAGE_CHECK(next != nullptr);
    if (next == nullptr) return;
    int next_clicks = 0;
    next->on_click = [&](ui::Element&) { ++next_clicks; };
    (void)doc.update();
    doc.pointer_down({20, 20, ui::PointerButton::Left});
    doc.pointer_up({20, 20, ui::PointerButton::Left});
    JAGE_CHECK(next_clicks == 1);
}

JAGE_TEST(interaction, a_lifted_touch_leaves_no_hover_and_a_mouse_release_keeps_it) {
    ui::Document doc;
    doc.set_size(200, 100);
    (void)doc.add_stylesheet("Button { background-color: #222222; } Button:hover { background-color: #444444; }");
    ui::Element& a = box(doc, "Button", "width: 80px; height: 40px");
    (void)doc.update();
    unsigned clicks = 0;
    a.on_click = [&](ui::Element&) { ++clicks; };
    ui::PointerEvent finger;
    finger.x = 40; finger.y = 20; finger.pointer_id = 3; finger.touch = true; finger.button = ui::PointerButton::Left;
    finger.pointer_type = ui::PointerType::Touch;
    doc.pointer_down(finger);
    JAGE_CHECK(doc.hovered() == &a && a.has_pseudo(ui::Pseudo::Hover));
    doc.pointer_up(finger);
    (void)doc.update();
    JAGE_CHECK(clicks == 1 && doc.hovered() == nullptr && !a.has_pseudo(ui::Pseudo::Hover) && !doc.root().has_pseudo(ui::Pseudo::Hover));
    ui::Color rest;
    JAGE_CHECK(ui::parse_color("#222222", rest) && a.style().background_color == rest);
    // a touch whose press nothing took ends without hover too
    finger.x = 150;
    doc.pointer_down(finger);
    doc.pointer_up(finger);
    JAGE_CHECK(doc.hovered() == nullptr && !doc.root().has_pseudo(ui::Pseudo::Hover));
    ui::PointerEvent mouse;
    mouse.x = 40; mouse.y = 20; mouse.button = ui::PointerButton::Left;
    doc.pointer_move(mouse);
    doc.pointer_down(mouse);
    doc.pointer_up(mouse);
    (void)doc.update();
    JAGE_CHECK(clicks == 2 && doc.hovered() == &a && a.has_pseudo(ui::Pseudo::Hover));
}


JAGE_TEST(interaction, cursor_style_resolves_from_hovered_and_captured_elements) {
    using CS = jage::platform::CursorShape;
    JAGE_CHECK(ui::parse_cursor_shape("") == CS::Arrow);
    JAGE_CHECK(ui::parse_cursor_shape("auto") == CS::Arrow);
    JAGE_CHECK(ui::parse_cursor_shape("default") == CS::Arrow);
    JAGE_CHECK(ui::parse_cursor_shape("text") == CS::Text);
    JAGE_CHECK(ui::parse_cursor_shape("pointer") == CS::Hand);
    JAGE_CHECK(ui::parse_cursor_shape("hand") == CS::Hand);
    JAGE_CHECK(ui::parse_cursor_shape("ew-resize") == CS::ResizeHorizontal);
    JAGE_CHECK(ui::parse_cursor_shape("col-resize") == CS::ResizeHorizontal);
    JAGE_CHECK(ui::parse_cursor_shape("ns-resize") == CS::ResizeVertical);
    JAGE_CHECK(ui::parse_cursor_shape("row-resize") == CS::ResizeVertical);
    JAGE_CHECK(ui::parse_cursor_shape("nwse-resize") == CS::ResizeDiagNWSE);
    JAGE_CHECK(ui::parse_cursor_shape("nesw-resize") == CS::ResizeDiagNESW);
    JAGE_CHECK(ui::parse_cursor_shape("move") == CS::Move);
    JAGE_CHECK(ui::parse_cursor_shape("not-allowed") == CS::NotAllowed);
    JAGE_CHECK(ui::parse_cursor_shape("crosshair") == CS::Crosshair);
    JAGE_CHECK(ui::parse_cursor_shape("pen") == CS::Pen);
    JAGE_CHECK(ui::parse_cursor_shape("pin") == CS::Pin);
    JAGE_CHECK(ui::parse_cursor_shape("unknown-value") == CS::Arrow);

    ui::Document doc;
    doc.set_size(400, 120);
    JAGE_CHECK(doc.add_stylesheet(
        ".row { flex-direction: row; width: 400px; height: 60px; }"
        ".split-h { width: 40px; height: 60px; cursor: ew-resize; }"
        ".split-v { width: 40px; height: 60px; cursor: ns-resize; }"
        ".diag-a { width: 40px; height: 60px; cursor: nwse-resize; }"
        ".diag-b { width: 40px; height: 60px; cursor: nesw-resize; }"
        ".link-box { width: 60px; height: 60px; cursor: pointer; }"
        ".link-child { width: 60px; height: 60px; }"
        ".drag-box { width: 40px; height: 60px; cursor: move; }"
        ".deny-box { width: 40px; height: 60px; cursor: not-allowed; }"
        ".tf { width: 80px; height: 40px; }"));
    ui::Element& row = doc.root().add(ui::make_element("VisualElement"));
    row.add_class("row");
    ui::Element& sh = row.add(ui::make_element("VisualElement")); sh.add_class("split-h"); sh.set_picking(true);
    sh.on_pointer = [](ui::Element&, const ui::PointerEventRef&) {};
    ui::Element& sv = row.add(ui::make_element("VisualElement")); sv.add_class("split-v"); sv.set_picking(true);
    ui::Element& da = row.add(ui::make_element("VisualElement")); da.add_class("diag-a"); da.set_picking(true);
    ui::Element& db = row.add(ui::make_element("VisualElement")); db.add_class("diag-b"); db.set_picking(true);
    ui::Element& lb = row.add(ui::make_element("VisualElement")); lb.add_class("link-box"); lb.set_picking(true);
    ui::Element& lc = lb.add(ui::make_element("Label")); lc.add_class("link-child"); lc.set_picking(true);
    ui::Element& mv = row.add(ui::make_element("VisualElement")); mv.add_class("drag-box"); mv.set_picking(true);
    ui::Element& dn = row.add(ui::make_element("VisualElement")); dn.add_class("deny-box"); dn.set_picking(true);
    ui::Element& tf = row.add(ui::make_element("TextField")); tf.add_class("tf");
    (void)doc.update();

    const auto mid = [](const ui::Element& e) {
        const ui::Rect r = e.box().world;
        return ui::PointerEvent{r.x + r.width * 0.5f, r.y + r.height * 0.5f};
    };

    JAGE_CHECK(doc.cursor_shape() == CS::Arrow);
    doc.pointer_move(mid(sh)); JAGE_CHECK(doc.cursor_shape() == CS::ResizeHorizontal);
    doc.pointer_move(mid(sv)); JAGE_CHECK(doc.cursor_shape() == CS::ResizeVertical);
    doc.pointer_move(mid(da)); JAGE_CHECK(doc.cursor_shape() == CS::ResizeDiagNWSE);
    doc.pointer_move(mid(db)); JAGE_CHECK(doc.cursor_shape() == CS::ResizeDiagNESW);
    doc.pointer_move(mid(lc)); JAGE_CHECK(doc.cursor_shape() == CS::Hand);  // inherited from .link-box
    doc.pointer_move(mid(mv)); JAGE_CHECK(doc.cursor_shape() == CS::Move);
    doc.pointer_move(mid(dn)); JAGE_CHECK(doc.cursor_shape() == CS::NotAllowed);
    doc.pointer_move(mid(tf)); JAGE_CHECK(doc.cursor_shape() == CS::Text);

    // Dragging the horizontal splitter off onto the TextField keeps ResizeHorizontal until mouse up
    ui::PointerEvent down = mid(sh); down.button = ui::PointerButton::Left;
    doc.pointer_move(down);
    doc.pointer_down(down);
    JAGE_CHECK(doc.cursor_shape() == CS::ResizeHorizontal);
    ui::PointerEvent drag = mid(tf); drag.button = ui::PointerButton::Left;
    doc.pointer_move(drag);
    JAGE_CHECK(doc.cursor_shape() == CS::ResizeHorizontal);
    doc.pointer_up(drag);
    JAGE_CHECK(doc.cursor_shape() == CS::Text);

    doc.pointer_leave();
    JAGE_CHECK(doc.cursor_shape() == CS::Arrow);
}

JAGE_TEST(interaction, text_field_double_click_selects_word_and_triple_click_selects_line) {
    ui::Document doc;
    doc.set_size(400, 200);
    ui::Element& tf = box(doc, "TextField", "width: 300px; height: 24px; font-size: 14px; padding: 2px 4px");
    tf.set_text("alpha beta_2 gamma");
    (void)doc.update();
    const ui::Rect r = tf.box().world;
    const float cw = tf.style().font_size * 0.6f;
    // click inside "beta_2" (column ~8)
    const float bx = r.x + tf.style().padding[3] + tf.style().border_width[3] + 8.0f * cw;
    const float by = r.y + r.height * 0.5f;
    auto click_at = [&](float x, float y) {
        doc.pointer_down({x, y, ui::PointerButton::Left});
        doc.pointer_up({x, y, ui::PointerButton::Left});
    };
    click_at(bx, by);
    click_at(bx, by);
    JAGE_CHECK(tf.selection_anchor() == 6 && tf.caret() == 12);
    doc.text_input("XY");
    JAGE_CHECK(tf.text() == "alpha XY gamma");
    // triple click selects the entire single-line text
    (void)doc.update(0.6f);
    click_at(bx, by);
    click_at(bx, by);
    click_at(bx, by);
    JAGE_CHECK(tf.selection_anchor() == 0 && tf.caret() == 14);
    // drag selection on an unfocused field selects the dragged span without select-all overwriting it
    doc.focus(nullptr);
    (void)doc.update(0.6f);
    const float x0 = r.x + tf.style().padding[3] + tf.style().border_width[3] + 2.0f * cw;
    const float x1 = r.x + tf.style().padding[3] + tf.style().border_width[3] + 7.0f * cw;
    doc.pointer_down({x0, by, ui::PointerButton::Left});
    doc.pointer_move({x1, by, ui::PointerButton::Left});
    doc.pointer_up({x1, by, ui::PointerButton::Left});
    JAGE_CHECK(tf.selection_anchor() == 2 && tf.caret() == 7);

    // multiline field: double click selects word, triple click selects only that line
    ui::Element& ml = box(doc, "TextField", "width: 300px; height: 90px; font-size: 14px; padding: 2px 4px");
    ml.set_attribute("multiline", "true");
    ml.set_text("first line\nsecond word line\nthird");
    (void)doc.update(0.6f);
    const ui::Rect mr = ml.box().world;
    const float lh = ml.style().line_height > 0 ? ml.style().line_height : ml.style().font_size * 1.25f;
    const float mx = mr.x + ml.style().padding[3] + ml.style().border_width[3] + 8.0f * cw;
    const float my = mr.y + ml.style().padding[0] + ml.style().border_width[0] + 1.5f * lh;
    click_at(mx, my);
    click_at(mx, my);
    JAGE_CHECK(ml.selection_anchor() == 18 && ml.caret() == 22);  // "word"
    click_at(mx, my);
    JAGE_CHECK(ml.selection_anchor() == 11 && ml.caret() == 27);  // "second word line"

    // password field: double click selects the whole field so word boundaries never leak
    ui::Element& pw = box(doc, "TextField", "width: 200px; height: 24px; font-size: 14px; padding: 2px 4px");
    pw.set_attribute("password", "true");
    pw.set_text("secret phrase");
    (void)doc.update(0.6f);
    const ui::Rect pr = pw.box().world;
    click_at(pr.x + 20.0f, pr.y + pr.height * 0.5f);
    click_at(pr.x + 20.0f, pr.y + pr.height * 0.5f);
    JAGE_CHECK(pw.selection_anchor() == 0 && pw.caret() == 13);
}

JAGE_TEST(interaction, eval_number_expression_evaluates_arithmetic_and_relative_deltas) {
    double v = 0;
    JAGE_CHECK(ui::eval_number_expression("2*3", v) && std::fabs(v - 6.0) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("1/4", v) && std::fabs(v - 0.25) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("(1+2)*-1.5", v) && std::fabs(v + 4.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("+0.5", v) && std::fabs(v - 0.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("+0.5", 10.0, v) && std::fabs(v - 10.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("+0.5", 0.0, v) && std::fabs(v - 0.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("+0.5*2", 10.0, v) && std::fabs(v - 11.0) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("-0.5", 10.0, v) && std::fabs(v + 0.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("-=0.5", 10.0, v) && std::fabs(v - 9.5) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("*2", 10.0, v) && std::fabs(v - 20.0) < 1e-9);
    JAGE_CHECK(ui::eval_number_expression("/2", 10.0, v) && std::fabs(v - 5.0) < 1e-9);
    JAGE_CHECK(!ui::eval_number_expression("2*", 10.0, v));
    JAGE_CHECK(!ui::eval_number_expression("1/0", 10.0, v));
    JAGE_CHECK(!ui::eval_number_expression("", 10.0, v));
    JAGE_CHECK(!ui::eval_number_expression("abc", 10.0, v));
}

JAGE_TEST(interaction, dropdown_popup_flips_up_at_bottom_edge_and_left_at_right_edge) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& bottom = box(doc, "Dropdown", "position: absolute; left: 20px; top: 368px; width: 140px; height: 24px");
    bottom.set_attribute("choices", "One,Two,Three,Four,Five,Six,Seven,Eight,Nine,Ten,Eleven,Twelve");
    ui::Element& right = box(doc, "Dropdown", "position: absolute; left: 260px; top: 20px; width: 52px; height: 24px");
    right.set_attribute("popup-width", "180");
    right.set_attribute("choices", "Alpha,Beta,Gamma,Delta");
    (void)doc.update();

    auto click = [&](const ui::Element& el) {
        const ui::Rect r = el.box().world;
        doc.pointer_down({r.x + r.width * 0.5f, r.y + r.height * 0.5f, ui::PointerButton::Left});
        doc.pointer_up({r.x + r.width * 0.5f, r.y + r.height * 0.5f, ui::PointerButton::Left});
        (void)doc.update();
    };
    auto popup = [&]() -> ui::Element* {
        for (const ui::ElementPtr& c : doc.root().children())
            if (c->has_class("jage-dropdown__popup")) return c.get();
        return nullptr;
    };

    JAGE_CHECK(!doc.captures_keyboard());
    click(bottom);
    ui::Element* pb = popup();
    JAGE_CHECK(pb != nullptr && doc.has_open_dropdown() && doc.captures_keyboard());
    if (pb != nullptr) {
        const ui::Rect pr = pb->box().world;
        const ui::Rect br = bottom.box().world;
        JAGE_CHECK(pr.y >= 3.5f && pr.y + pr.height <= br.y + 1.5f && pr.y + pr.height <= 396.5f);
    }
    (void)doc.key_down({ui::Key::Escape});
    (void)doc.update();
    JAGE_CHECK(popup() == nullptr && !doc.has_open_dropdown() && !doc.captures_keyboard());

    click(right);
    ui::Element* pr_el = popup();
    JAGE_CHECK(pr_el != nullptr && doc.has_open_dropdown());
    if (pr_el != nullptr) {
        const ui::Rect pr = pr_el->box().world;
        JAGE_CHECK(pr.x >= 3.5f && pr.x + pr.width <= 316.5f && pr.width >= 175.0f);
    }
}

JAGE_TEST(interaction, dropdown_popup_scrolls_many_entries) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& dd = box(doc, "Dropdown", "position: absolute; left: 20px; top: 20px; width: 180px; height: 24px");
    std::string choices;
    for (int i = 1; i <= 40; ++i) {
        if (!choices.empty()) choices += ",";
        choices += "Item " + std::to_string(i);
    }
    dd.set_attribute("choices", choices);
    (void)doc.update();
    const ui::Rect dr = dd.box().world;
    doc.pointer_down({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
    doc.pointer_up({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
    (void)doc.update();

    const std::vector<ui::Element*> lists = doc.query(".jage-dropdown__list");
    JAGE_CHECK(lists.size() == 1);
    if (lists.empty()) return;
    ui::Element* list = lists[0];
    const ui::Rect lr = list->box().world;
    JAGE_CHECK(lr.height > 40.0f && lr.height <= 282.0f && list->box().scroll_y == 0.0f);
    doc.pointer_wheel({lr.x + 20.0f, lr.y + 20.0f, ui::PointerButton::None, 0.0f, -80.0f});
    (void)doc.update();
    JAGE_CHECK(list->box().scroll_y > 0.0f);
    (void)doc.key_down({ui::Key::End});
    (void)doc.update();
    JAGE_CHECK(list->box().scroll_y > 200.0f);
    (void)doc.key_down({ui::Key::Enter});
    (void)doc.update();
    JAGE_CHECK(dd.selected_index() == 39 && !doc.has_open_dropdown());
}

JAGE_TEST(interaction, dropdown_popup_filters_by_typing_and_navigates_with_keyboard) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& dd = box(doc, "Dropdown", "position: absolute; left: 20px; top: 20px; width: 200px; height: 24px");
    dd.set_attribute("choices", "AudioSource,BoxCollider,Camera,DirectionalLight,Light,MeshFilter,MeshRenderer,PointLight,RigidBody,SpotLight,SpriteRenderer,Terrain,Transform,UiDocument,Water");
    int changes = 0;
    dd.on_change = [&](ui::Element&) { ++changes; };
    (void)doc.update();

    auto open = [&] {
        const ui::Rect dr = dd.box().world;
        doc.pointer_down({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
        doc.pointer_up({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
        (void)doc.update();
    };
    auto visible_items = [&] {
        std::vector<ui::Element*> out;
        for (ui::Element* item : doc.query(".jage-dropdown__item"))
            if (item->style().display != ui::Display::None) out.push_back(item);
        return out;
    };

    open();
    JAGE_CHECK(doc.has_open_dropdown() && visible_items().size() == 15);
    doc.text_input("light");
    (void)doc.update();
    const std::vector<ui::Element*> filtered = visible_items();
    JAGE_CHECK(doc.dropdown_filter() == "light" && filtered.size() == 4);
    JAGE_CHECK(filtered.size() == 4 && filtered[0]->text() == "DirectionalLight" && filtered[1]->text() == "Light");
    for (const auto erase : {ui::Key::Backspace, ui::Key::Delete}) {
        (void)doc.key_down({.key = ui::Key::A, .ctrl = true});
        doc.text_input("café");
        JAGE_CHECK(doc.dropdown_filter() == "café");
        (void)doc.key_down({.key = ui::Key::A, .super = true});
        const auto fields = doc.query(".jage-dropdown__filter");
        JAGE_CHECK(fields.size() == 1 && fields[0]->caret() == 4 && fields[0]->selection_anchor() == 0);
        (void)doc.key_down({erase});
        (void)doc.update();
        JAGE_CHECK(doc.dropdown_filter().empty() && visible_items().size() == 15 && changes == 0);
        doc.text_input("light");
    }
    (void)doc.key_down({ui::Key::Enter});
    (void)doc.update();
    JAGE_CHECK(!doc.has_open_dropdown() && dd.selected_index() == 4 && changes == 1);

    // zero matches shows empty label, Backspace restores items, Escape cancels without changing selection
    open();
    doc.text_input("zzz");
    (void)doc.update();
    const std::vector<ui::Element*> empty = doc.query(".jage-dropdown__empty");
    JAGE_CHECK(visible_items().empty() && !empty.empty() && empty[0]->style().display != ui::Display::None);
    for (int i = 0; i < 3; ++i) (void)doc.key_down({ui::Key::Backspace});
    (void)doc.update();
    JAGE_CHECK(doc.dropdown_filter().empty() && visible_items().size() == 15);
    (void)doc.key_down({ui::Key::Down});
    (void)doc.key_down({ui::Key::Escape});
    (void)doc.update();
    JAGE_CHECK(!doc.has_open_dropdown() && dd.selected_index() == 4 && changes == 1);
}

// Bug: the space bar chose the lit row in the middle of a name of two words
JAGE_TEST(interaction, a_space_in_the_filter_of_an_open_dropdown_is_a_letter_and_chooses_only_without_a_filter) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& dd = box(doc, "Dropdown", "position: absolute; left: 20px; top: 20px; width: 200px; height: 24px");
    dd.set_attribute("choices", "Camera,MeshCollider,MeshRenderer,SpriteAnimator,SpriteRenderer,World Space");
    int changes = 0;
    dd.on_change = [&](ui::Element&) { ++changes; };
    (void)doc.update();
    const auto open = [&] {
        const ui::Rect r = dd.box().world;
        doc.pointer_down({r.x + 10.0f, r.y + 10.0f, ui::PointerButton::Left});
        doc.pointer_up({r.x + 10.0f, r.y + 10.0f, ui::PointerButton::Left});
        (void)doc.update();
        return doc.has_open_dropdown();
    };
    const auto type = [&](std::string_view text) {
        for (const char c : text) {
            if (c == ' ') JAGE_CHECK(doc.key_down({ui::Key::Space}));
            doc.text_input(std::string_view(&c, 1));
        }
        (void)doc.update();
    };
    const auto rows = [&] {
        std::string out;
        for (const ui::Element* row : doc.query(".jage-dropdown__item"))
            if (row->style().display != ui::Display::None) out += (out.empty() ? "" : ",") + std::string(row->text());
        return out;
    };
    // the first word and the space leave the list open, and a space at the end changes nothing
    for (const auto& [typed, found, index] : {std::tuple<const char*, const char*, std::size_t>{"mesh ren", "MeshRenderer", 2}, {"sprite renderer ", "SpriteRenderer", 4}, {"spriterenderer", "SpriteRenderer", 4}, {"world space", "World Space", 5}}) {
        const int before = changes;
        JAGE_CHECK(open());
        type(typed);
        JAGE_CHECK(doc.has_open_dropdown() && doc.dropdown_filter() == typed && rows() == found && changes == before);
        (void)doc.key_down({ui::Key::Enter});
        (void)doc.update();
        JAGE_CHECK(!doc.has_open_dropdown() && dd.selected_index() == index && changes == before + 1);
    }
    // nothing typed: the space bar chooses the lit row
    const int before = changes;
    JAGE_CHECK(open());
    (void)doc.key_down({ui::Key::Up});
    type(" ");
    JAGE_CHECK(!doc.has_open_dropdown() && dd.selected_index() == 4 && changes == before + 1);
}

// Bug: a row stayed lit for as long as it matched, so Enter chose another one than the row whose name was typed
JAGE_TEST(interaction, a_typed_name_lights_its_row_of_an_open_dropdown_but_not_over_a_row_chosen_with_the_arrow_keys) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& dd = box(doc, "Dropdown", "position: absolute; left: 20px; top: 20px; width: 200px; height: 24px");
    dd.set_attribute("choices", "ArCamera,Camera,CameraLookAt,LookAt,Mesh,World Space,Props/Crate,Crate Lid");
    (void)doc.update();
    const auto open = [&] {
        const ui::Rect r = dd.box().world;
        doc.pointer_down({r.x + 10.0f, r.y + 10.0f, ui::PointerButton::Left});
        doc.pointer_up({r.x + 10.0f, r.y + 10.0f, ui::PointerButton::Left});
        (void)doc.update();
        return doc.has_open_dropdown();
    };
    const auto type = [&](std::string_view text) {
        for (const char c : text) doc.text_input(std::string_view(&c, 1));
        (void)doc.update();
    };
    const auto lit = [&] {
        std::string out;
        for (const ui::Element* row : doc.query(".jage-dropdown__item--active")) out += row->text();
        return out;
    };
    const auto clear = [&] {
        ui::KeyEvent e;
        e.key = ui::Key::Backspace;
        e.ctrl = true;
        (void)doc.key_down(e);
    };
    // the first one leaves a row chosen that matches the second one too
    const char* const names[] = {"ArCamera", "Camera", "CameraLookAt", "LookAt", "Mesh", "World Space", "Props/Crate", "Crate Lid"};
    for (const auto& [typed, index] : {std::pair<const char*, std::size_t>{"am", 0}, {"camera", 1}, {"CAMERA l", 2}, {"look at", 3}, {"lookat", 3}, {"cam", 1}, {"worldspace", 5}, {"crate", 6}, {"crate l", 7}}) {
        JAGE_CHECK(open());
        type(typed);
        const std::string row = lit();
        if (row != names[index]) std::printf("    '%s' lights '%s'\n", typed, row.c_str());
        JAGE_CHECK(row == names[index]);
        (void)doc.key_down({ui::Key::Enter});
        (void)doc.update();
        JAGE_CHECK(!doc.has_open_dropdown() && dd.selected_index() == index);
    }

    // the arrow keys' row stays while it matches, and the text decides again once it does not
    JAGE_CHECK(open());
    type("cam");
    (void)doc.key_down({ui::Key::Down});
    JAGE_CHECK(lit() == "CameraLookAt");
    type("era");
    JAGE_CHECK(lit() == "CameraLookAt");
    clear();
    JAGE_CHECK(doc.dropdown_filter().empty() && lit() == "CameraLookAt");
    type("mesh");
    JAGE_CHECK(lit() == "Mesh");
    clear();
    type("camera");
    JAGE_CHECK(lit() == "Camera");
    clear();
    (void)doc.key_down({ui::Key::End});
    type("crate");
    JAGE_CHECK(lit() == "Crate Lid");
    // the pointer's row is only looked at
    clear();
    type("a");
    for (const ui::Element* row : doc.query(".jage-dropdown__item"))
        if (row->text() == "CameraLookAt") doc.pointer_move({row->box().world.x + 5.0f, row->box().world.y + 5.0f});
    JAGE_CHECK(lit() == "CameraLookAt");
    clear();
    type("camera");
    JAGE_CHECK(lit() == "Camera");
}

// Bug: the list scrolled by the boxes its rows had before the typed letter, so Enter chose a row nobody saw
JAGE_TEST(interaction, the_row_a_typed_text_lights_lies_in_view_of_a_long_open_dropdown) {
    ui::Document doc;
    doc.set_size(320, 400);
    ui::Element& dd = box(doc, "Dropdown", "position: absolute; left: 20px; top: 20px; width: 200px; height: 24px");
    std::string choices;
    for (int i = 1; i <= 60; ++i) choices += (i <= 40 ? "Door " : "Case ") + std::to_string(i) + ",";
    choices += "Sail,Sail Loft";
    for (int i = 1; i <= 40; ++i) choices += ",Rose " + std::to_string(i);
    dd.set_attribute("choices", choices);
    (void)doc.update();
    const ui::Rect dr = dd.box().world;
    doc.pointer_down({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
    doc.pointer_up({dr.x + 10.0f, dr.y + 10.0f, ui::PointerButton::Left});
    (void)doc.update();
    const std::vector<ui::Element*> lists = doc.query(".jage-dropdown__list");
    JAGE_CHECK(lists.size() == 1);
    if (lists.empty()) return;
    const auto lit_in_view = [&](std::string_view name) {
        const std::vector<ui::Element*> rows = doc.query(".jage-dropdown__item--active");
        if (rows.size() != 1 || rows[0]->text() != name) return false;
        const ui::Rect row = rows[0]->box().world, shown = lists[0]->box().world;
        return row.height > 0.0f && row.y >= shown.y - 1.0f && row.y + row.height <= shown.y + shown.height + 1.0f;
    };
    doc.text_input("s");
    (void)doc.update();
    JAGE_CHECK(lit_in_view("Sail") && lists[0]->box().scroll_y > 0.0f);
    // and the row of the arrow keys once the letters that left two rows are gone
    doc.text_input("ail");
    (void)doc.update();
    (void)doc.key_down({ui::Key::Down});
    ui::KeyEvent clear;
    clear.key = ui::Key::Backspace;
    clear.ctrl = true;
    (void)doc.key_down(clear);
    (void)doc.update();
    JAGE_CHECK(doc.dropdown_filter().empty() && lit_in_view("Sail Loft"));
}

JAGE_TEST(navigation, horizontal_steps_keep_focus_and_vertical_moves_leave_the_control) {
    ui::Document doc;
    doc.set_size(320, 400);
    JAGE_CHECK(doc.load_markup(R"(<UI><Toggle name="check"/><Dropdown name="choice" choices="one,two,three"/><Slider name="level" low="0" high="20"/></UI>)"));
    (void)doc.update();
    auto* check = doc.find("check");
    auto* choice = doc.find("choice");
    auto* level = doc.find("level");
    doc.focus(check);
    (void)doc.key_down({ui::Key::Right});
    JAGE_CHECK(check->checked() && doc.focused() == check);
    (void)doc.key_down({ui::Key::Left});
    JAGE_CHECK(!check->checked() && doc.focused() == check);
    (void)doc.key_down({ui::Key::Down});
    JAGE_CHECK(doc.focused() == choice);
    (void)doc.key_down({ui::Key::Left});
    JAGE_CHECK(choice->selected_index() == 2 && doc.focused() == choice);
    (void)doc.key_down({ui::Key::Right});
    JAGE_CHECK(choice->selected_index() == 0 && doc.focused() == choice);
    (void)doc.key_down({ui::Key::Down});
    (void)doc.key_down({ui::Key::Right});
    JAGE_CHECK(!doc.has_open_dropdown() && doc.focused() == level && level->value() == 1);
    level->set_attribute("step", "4");
    (void)doc.key_down({ui::Key::Right});
    JAGE_CHECK(level->value() == 5);
    level->set_attribute("step", "-2");
    (void)doc.key_down({ui::Key::Right});
    JAGE_CHECK(level->value() == 6);
    (void)doc.key_down({ui::Key::Up});
    (void)doc.key_down({ui::Key::Enter});
    JAGE_CHECK(doc.has_open_dropdown());
    JAGE_CHECK(doc.key_down({ui::Key::Escape}));
    JAGE_CHECK(!doc.has_open_dropdown() && doc.focused() == choice);
}

JAGE_TEST(navigation, safe_content_and_media_leave_the_background_and_dimmer_full_size) {
    ui::Document doc;
    doc.set_size(400, 300);
    auto& content = box(doc, "VisualElement", "flex-grow: 1");
    auto& dimmer = box(doc, "VisualElement", "position: absolute; top: 0; left: 0; bottom: 0; right: 0");
    JAGE_CHECK(doc.add_stylesheet("@media (safe-area: inset) { :root { opacity: 0.75; } }"));
    doc.set_safe_insets({40, 0, 40, 20});
    (void)doc.update();
    const auto& r = content.box().world;
    JAGE_CHECK(r.x == 20 && r.y == 40 && r.width == 380 && r.height == 220);
    JAGE_CHECK(doc.root().style().opacity == 0.75f);
    for (const auto* e : {&doc.root(), &dimmer}) {
        const auto& rect = e->box().world;
        JAGE_CHECK(rect.x == 0 && rect.y == 0 && rect.width == 400 && rect.height == 300);
    }
    doc.root().set_inline_style("padding: 5px 10%;");
    (void)doc.update();
    JAGE_CHECK(r.x == 60 && r.y == 45 && r.width == 300 && r.height == 210);
    doc.set_safe_insets({});
    (void)doc.update();
    JAGE_CHECK(r.x == 40 && r.y == 5 && r.width == 320 && r.height == 290 && doc.root().style().opacity == 1);
}

JAGE_TEST(navigation, pointer_hides_the_focus_cue_without_losing_focus_or_the_next_key) {
    ui::Document doc;
    doc.set_size(240, 120);
    auto& button = box(doc, "Button", "width: 100px; height: 50px");
    JAGE_CHECK(doc.add_stylesheet("Button:focus { opacity: 0.5; }"));
    (void)doc.update();
    doc.pointer_down({10, 10, ui::PointerButton::Left});
    doc.pointer_up({10, 10, ui::PointerButton::Left});
    (void)doc.update();
    JAGE_CHECK(doc.focused() == &button && button.style().opacity == 1);
    (void)doc.key_down({ui::Key::Right});
    (void)doc.update();
    JAGE_CHECK(doc.focused() == &button && button.style().opacity == 0.5f);
}

JAGE_TEST(navigation, named_focus_recovers_and_tab_steps_only_through_the_screens_tabs) {
    ui::Document doc;
    doc.set_size(320, 400);
    JAGE_CHECK(doc.load_markup(R"(<UI default-focus="play">
        <Button name="one" navigation="tab"/><Button name="play"/><Button name="two" navigation="tab"/>
        <Button name="skip" navigation="tab" style="display: none"/>
    </UI>)"));
    (void)doc.update();
    JAGE_CHECK(doc.focused() == doc.find("play"));
    int visits = 0;
    doc.find("one")->on_click = [&](ui::Element&) { ++visits; };
    (void)doc.key_down({ui::Key::Tab});
    JAGE_CHECK(doc.focused() == doc.find("one") && visits == 1);
    (void)doc.key_down({ui::Key::Tab, true});
    JAGE_CHECK(doc.focused() == doc.find("two"));
    doc.find("two")->set_enabled(false);
    (void)doc.update();
    JAGE_CHECK(doc.focused() == doc.find("play"));
}

JAGE_TEST(navigation, the_on_screen_back_button_sends_one_cancel_from_touch_or_mouse) {
    ui::Document doc;
    doc.set_size(200, 80);
    JAGE_CHECK(doc.load_markup(R"(<UI><Button name="back" navigation="back" text="Back" style="height: 50px"/></UI>)"));
    (void)doc.update();
    std::string order;
    doc.root().on_navigation_trickle = [&](ui::Element&, ui::NavigationEvent& e) {
        if (e.kind == ui::NavigationEvent::Kind::Cancel && e.target == doc.find("back")) order += "down ";
    };
    doc.root().on_navigation = [&](ui::Element&, ui::NavigationEvent& e) {
        if (e.kind == ui::NavigationEvent::Kind::Cancel) { order += "up "; e.prevented = true; }
    };
    ui::PointerEvent click{15, 15, ui::PointerButton::Left};
    doc.pointer_down(click);
    doc.pointer_up(click);
    click.touch = true;
    click.pointer_id = 4;
    doc.pointer_down(click);
    doc.pointer_up(click);
    JAGE_CHECK(order == "down up down up ");
}

JAGE_TEST(navigation, the_clock_starts_at_the_press_and_never_repeats_into_another_screen) {
    using Key = jage::platform::Key;
    ui::NavigationHold hold;
    JAGE_CHECK(!hold.repeat(Key::Left, 1, 0.1f));
    JAGE_CHECK(!hold.repeat(Key::Left, 1, 0.399f));
    JAGE_CHECK(hold.repeat(Key::Left, 1, 0.001f));
    JAGE_CHECK(!hold.repeat(Key::Left, 1, 0.099f));
    JAGE_CHECK(hold.repeat(Key::Left, 1, 0.001f));
    JAGE_CHECK(!hold.repeat(Key::Left, 2, 0.1f));
    JAGE_CHECK(!hold.repeat(Key::Left, 1, 0.5f));
    JAGE_CHECK(!hold.repeat(Key::Right, 1, 0.5f));
    JAGE_CHECK(hold.repeat(Key::Right, 1, 0.4f));
    JAGE_CHECK(!hold.repeat(Key::Right, 1, 0.1f, true));
    JAGE_CHECK(!hold.repeat(Key::Unknown, 1, 0.4f));
}

// A point hits an element only inside its rounded corners (0, 4, 8, 12), and its children only inside the inner ones.
JAGE_TEST(interaction, pick_respects_per_corner_radii_and_rounded_child_clip) {
    ui::Document doc;
    doc.set_size(200, 100);
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<VisualElement name=\"card\" style=\"position: absolute; left: 10px; top: 10px; width: 60px; height: 40px; border-radius: 0px 4px 8px 12px; border-width: 2px 6px 2px 6px; overflow: hidden\">"
        "  <VisualElement name=\"child\" style=\"width: 100%; height: 100%\"/>"
        "</VisualElement>"
        "</UI>"));
    (void)doc.update();
    ui::Element* card = doc.find("card");
    ui::Element* child = doc.find("child");
    JAGE_CHECK(card != nullptr && child != nullptr);
    // TL r=0: outer corner hits card border, inside (6, 2) hits child
    JAGE_CHECK(ui::pick(doc.root(), 10.5f, 10.5f) == card);
    JAGE_CHECK(ui::pick(doc.root(), 16.5f, 12.5f) == child);
    // TR r=4: outside 4px arc misses card, inside 4px arc hits card
    JAGE_CHECK(ui::pick(doc.root(), 69.5f, 10.5f) == &doc.root());
    JAGE_CHECK(ui::pick(doc.root(), 67.5f, 12.5f) == card);
    // BR r=8: outside 8px arc misses card, inside 8px arc hits card
    JAGE_CHECK(ui::pick(doc.root(), 68.5f, 48.5f) == &doc.root());
    JAGE_CHECK(ui::pick(doc.root(), 66.5f, 46.5f) == card);
    // BL r=12: outside 12px arc misses card, between outer 12px arc and inner (rx=6, ry=10) ellipse hits card, inside inner ellipse hits child
    JAGE_CHECK(ui::pick(doc.root(), 12.5f, 47.5f) == &doc.root());
    JAGE_CHECK(ui::pick(doc.root(), 18.5f, 46.5f) == card);
    JAGE_CHECK(ui::pick(doc.root(), 20.5f, 45.5f) == child);
}

JAGE_TEST(interaction, pointer_cancel_skips_capture_out_when_hover_out_removes_captured_element) {
    ui::Document doc;
    doc.set_size(200, 100);
    ui::Element& target = box(doc, "Panel", "width: 80px; height: 40px");
    int capture_out = 0;
    target.on_pointer_capture_out = [&](ui::Element&, std::uint32_t) { ++capture_out; };
    target.on_hover = [&](ui::Element& self, bool entered) {
        if (!entered && self.parent() != nullptr) (void)self.parent()->remove(&self);
    };
    (void)doc.update();
    doc.pointer_move({10, 10});
    JAGE_CHECK(doc.capture_pointer(target, 1));
    doc.pointer_cancel(1);
    JAGE_CHECK(capture_out == 0 && doc.captured(1) == nullptr);
}

JAGE_TEST(interaction, text_field_cut_survives_clipboard_hook_mutating_or_removing_field) {
    ui::Document doc;
    doc.set_size(200, 100);
    // heap-allocated string (> SSO) whose buffer reallocates when the clipboard hook mutates the field
    ui::Element& field = box(doc, "TextField", "width: 120px; height: 24px; font-size: 14px");
    field.set_text("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    (void)doc.update();
    doc.focus(&field);
    field.set_selection(16, 0);
    std::string clip;
    const std::string replacement(256, 'z');
    doc.on_clipboard_write = [&](std::string_view s) {
        clip = std::string(s);
        field.set_text(replacement);
    };
    doc.key_down({ui::Key::X, false, true});
    JAGE_CHECK(clip == "0123456789abcdef" && field.text() == replacement);
    // clipboard hook removes and destroys the focused field mid-cut
    ui::Element& doomed = box(doc, "TextField", "width: 120px; height: 24px; font-size: 14px");
    doomed.set_text("abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz");
    (void)doc.update();
    doc.focus(&doomed);
    doomed.set_selection(10, 0);
    clip.clear();
    doc.on_clipboard_write = [&](std::string_view s) {
        clip = std::string(s);
        if (doomed.parent() != nullptr) (void)doomed.parent()->remove(&doomed);
    };
    doc.key_down({ui::Key::X, false, true});
    JAGE_CHECK(clip == "abcdefghij" && doc.focused() == nullptr);
}
