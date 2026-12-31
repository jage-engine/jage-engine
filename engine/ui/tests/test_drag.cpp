// Drag and drop of a document (manual 13, "Drag and drop").
#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/window_host.hpp"

namespace ui = jage::ui;

namespace {
ui::PointerEvent at(float x, float y) { ui::PointerEvent e; e.x = x; e.y = y; e.button = ui::PointerButton::Left; return e; }
}  // namespace

// A press that moves a few points carries the payload; the inner target refuses, the one around it takes it; Escape and a short press drop nothing.
JAGE_TEST(drag, a_moved_press_carries_its_payload_to_the_target_that_accepts) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"from\" style=\"height: 40px\"/><VisualElement name=\"outer\" style=\"height: 200px\"><VisualElement name=\"inner\" style=\"height: 60px\"/></VisualElement></UI>"));
    (void)doc.update();
    ui::Element *from = doc.find("from"), *outer = doc.find("outer"), *inner = doc.find("inner");
    JAGE_CHECK(from != nullptr && outer != nullptr && inner != nullptr);
    if (from == nullptr || outer == nullptr || inner == nullptr) return;
    int clicks = 0, left = 0;
    std::vector<std::string> dropped;
    for (ui::Element* e : {from, outer, inner}) e->set_picking(true);
    from->on_click = [&](ui::Element&) { ++clicks; };
    from->on_drag_start = [](ui::Element&, ui::DragData& d) { d.type = "things"; d.items = {"a", "b"}; d.label = "2 things"; return true; };
    inner->on_drag_over = [](ui::Element&, ui::DragEvent&) {};
    outer->on_drag_over = [](ui::Element&, ui::DragEvent& e) { e.accepted = e.data.type == "things"; e.verb = "Put here"; };
    outer->on_drop = [&](ui::Element&, ui::DragEvent& e) { dropped = e.data.items; };
    outer->on_drag_leave = [&](ui::Element&) { ++left; };
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(22, 21));
    JAGE_CHECK(!doc.drag().active());
    doc.pointer_up(at(22, 21));
    JAGE_CHECK(clicks == 1 && dropped.empty());
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(30, 30));
    JAGE_CHECK(doc.drag().active() && !doc.drag().accepted() && doc.find("drag-ghost") != nullptr);
    doc.pointer_move(at(30, 60));
    (void)doc.update(0.016f);
    JAGE_CHECK(doc.drag().accepted() && doc.find("drag-marker") != nullptr && doc.find("drag-marker")->box().world.height == outer->box().world.height);
    (void)doc.key_down(ui::KeyEvent{ui::Key::Escape});
    JAGE_CHECK(!doc.drag().active() && left == 1 && doc.find("drag-ghost") == nullptr);
    doc.pointer_up(at(30, 60));
    JAGE_CHECK(dropped.empty());
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(30, 60));
    doc.pointer_up(at(30, 60));
    JAGE_CHECK(dropped == std::vector<std::string>({"a", "b"}) && clicks == 1 && !doc.drag().active());
    // the right button gives the drag up: no drop and no menu, and a release of another button drops nothing
    int menus = 0;
    outer->on_context_menu = [&](ui::Element&, const ui::PointerEvent&) { ++menus; };
    dropped.clear();
    ui::PointerEvent other = at(30, 60);
    other.button = ui::PointerButton::Middle;
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(30, 60));
    doc.pointer_down(other);
    doc.pointer_up(other);
    JAGE_CHECK(doc.drag().active() && dropped.empty());
    other.button = ui::PointerButton::Right;
    doc.pointer_down(other);
    doc.pointer_up(other);
    doc.pointer_up(at(30, 60));
    JAGE_CHECK(!doc.drag().active() && dropped.empty() && menus == 0);
}

// An element that refuses with a reason ends the question: the one around it is not asked, the mark and the ghost say refused, the release drops nothing.
JAGE_TEST(drag, a_refusal_with_a_reason_marks_the_element_and_keeps_the_payload_from_the_one_around_it) {
    ui::Document doc;
    doc.set_size(400, 300);
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"from\" style=\"height: 40px\"/><VisualElement name=\"outer\" style=\"height: 200px\"><VisualElement name=\"inner\" style=\"height: 60px\"/></VisualElement></UI>"));
    (void)doc.update();
    ui::Element *from = doc.find("from"), *outer = doc.find("outer"), *inner = doc.find("inner");
    JAGE_CHECK(from != nullptr && outer != nullptr && inner != nullptr);
    if (from == nullptr || outer == nullptr || inner == nullptr) return;
    int asked = 0, dropped = 0;
    for (ui::Element* e : {from, outer, inner}) e->set_picking(true);
    from->on_drag_start = [](ui::Element&, ui::DragData& d) { d.type = "things"; d.items = {"a"}; d.label = "a"; return true; };
    inner->on_drag_over = [](ui::Element&, ui::DragEvent& e) { e.refused = true; e.verb = "a is no thing of this kind"; };
    outer->on_drag_over = [&](ui::Element&, ui::DragEvent& e) { ++asked; e.accepted = true; e.verb = "Put here"; };
    outer->on_drop = [&](ui::Element&, ui::DragEvent&) { ++dropped; };
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(30, 70));
    (void)doc.update(0.016f);
    ui::Element* marker = doc.find("drag-marker");
    ui::Element* ghost = doc.find("drag-ghost");
    std::string verb;
    if (ghost != nullptr) ghost->visit([&](ui::Element& e) { if (e.has_class("jage-drag-ghost__verb")) verb = std::string(e.text()); });
    JAGE_CHECK(doc.drag().active() && !doc.drag().accepted() && asked == 0);
    JAGE_CHECK(marker != nullptr && marker->has_class("jage-drag-marker--refused") && marker->box().world.height == inner->box().world.height);
    JAGE_CHECK(ghost != nullptr && ghost->has_class("jage-drag-ghost--refused") && verb == "a is no thing of this kind");
    doc.pointer_up(at(30, 70));
    JAGE_CHECK(!doc.drag().active() && dropped == 0);
    // below the refusing element the one around it takes the payload, its mark not refused
    doc.pointer_down(at(20, 20));
    doc.pointer_move(at(30, 160));
    (void)doc.update(0.016f);
    marker = doc.find("drag-marker");
    JAGE_CHECK(doc.drag().accepted() && asked > 0 && marker != nullptr && !marker->has_class("jage-drag-marker--refused"));
    doc.pointer_up(at(30, 160));
    JAGE_CHECK(dropped == 1);
}

// At a scroll view's lower edge the view scrolls on, and the recycled row the drag began on does not end it.
JAGE_TEST(drag, a_list_scrolls_while_the_pointer_rests_at_its_edge) {
    ui::Document doc;
    doc.set_size(300, 200);
    JAGE_CHECK(doc.load_markup("<UI><ScrollView name=\"sv\" style=\"height: 200px\"><ListView name=\"l\"/></ScrollView></UI>"));
    ui::Element *view = doc.find("sv"), *list = doc.find("l");
    JAGE_CHECK(view != nullptr && list != nullptr);
    if (view == nullptr || list == nullptr) return;
    list->on_bind_row = [](ui::Element& row, std::size_t i) { row.on_drag_start = [i](ui::Element&, ui::DragData& d) { d.type = "row"; d.items = {std::to_string(i)}; return true; }; };
    JAGE_CHECK(list->configure_list(500, 20));
    for (int i = 0; i < 3; ++i) (void)doc.update(0.016f);
    doc.pointer_down(at(20, 30));
    doc.pointer_move(at(20, 195));
    JAGE_CHECK(doc.drag().active());
    for (int i = 0; i < 60; ++i) (void)doc.update(0.016f);
    JAGE_CHECK(view->box().scroll_y > 200 && doc.drag().active() && doc.drag().data()->items.front() == "1");
}

// Files leave the program only beyond the box around all its windows: the gap between two of them is the way from one to the other.
JAGE_TEST(drag, files_leave_beyond_the_box_around_all_windows) {
    const ui::Rect one[] = {{0, 0, 800, 600}};
    JAGE_CHECK(!ui::beyond_windows(one, 400, 300, 24) && !ui::beyond_windows(one, -20, 300, 24) && ui::beyond_windows(one, -30, 300, 24) && ui::beyond_windows(one, 400, 630, 24));
    const ui::Rect two[] = {{0, 0, 800, 600}, {1000, 100, 300, 300}};
    JAGE_CHECK(!ui::beyond_windows(two, 900, 300, 24) && !ui::beyond_windows(two, 1310, 50, 24) && ui::beyond_windows(two, 1330, 300, 24) && ui::beyond_windows(two, 900, -30, 24));
    JAGE_CHECK(!ui::beyond_windows({}, 5000, 5000, 24));
}
