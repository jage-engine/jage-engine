#include <cmath>
#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/timeline.hpp"

namespace ui = jage::ui;

JAGE_TEST(timeline, empty_and_large_trees_only_bind_visible_rows) {
    ui::Timeline timeline;
    ui::Document doc;
    doc.set_size(700, 200);
    timeline.build(doc.root(), "time");
    doc.update();
    auto* list = doc.root().find("time-rows");
    JAGE_CHECK(list && list->virtual_list() && list->item_count() == 0);
    doc.root().clear_children();
    timeline.rows.resize(100000);
    timeline.rows.back().name = "Last";
    timeline.build(doc.root(), "time");
    doc.update();
    list = doc.root().find("time-rows");
    JAGE_CHECK(list && list->item_count() == 100000);
    if (!list) return;
    list->scroll_to_index(99999);
    doc.update();
    JAGE_CHECK(list->children().size() < 15);
    JAGE_CHECK(doc.root().find("time-row-99999") != nullptr);
    JAGE_CHECK(doc.root().find("time-row-0") == nullptr);
}

JAGE_TEST(timeline, ruler_markers_clip_edges_box_and_cancel_use_time_coordinates) {
    ui::Timeline t;
    t.duration = 1000;
    t.rows = {{"cue", {{100,600,"cut"}}}, {"actor", {{200,200,"x",true}, {400,400,"y",true}}}};
    t.markers = {{500,500,"start"}};
    std::vector<ui::TimelineEdit> edits;
    ui::Timeline::Time scrub = 0;
    t.scrub = [&](ui::Timeline::Time at) { scrub = at; };
    t.changed = [&](const ui::TimelineEdit& e) { edits.push_back(e); };
    ui::Document doc;
    doc.set_size(900, 200);
    t.build(doc.root(), "t");
    doc.update();
    auto drag = [&](const char* name, int a, int b, bool cancel = false) {
        auto* el = doc.root().find(name);
        JAGE_CHECK(el != nullptr && el->on_pointer);
        if (!el || !el->on_pointer) return;
        const auto r = el->box().world;
        const float y = r.y + r.height / 2;
        doc.pointer_down({t.x(r, a), y, ui::PointerButton::Left});
        doc.pointer_move({t.x(r, b), y, ui::PointerButton::Left});
        if (cancel) doc.pointer_cancel();
        else doc.pointer_up({t.x(r, b), y, ui::PointerButton::Left});
    };
    drag("t-ruler", 500, 500);
    drag("t-ruler", 750, 850);
    drag("t-row-0", 100, 150);
    drag("t-row-0", 600, 800);
    drag("t-row-0", 300, 450);
    drag("t-row-1", 50, 500);
    drag("t-row-1", 200, 300, true);
    JAGE_CHECK(!t.dragging() && edits.size() == 6);
    if (edits.size() != 6) return;
    using Op = ui::TimelineEdit::Op;
    JAGE_CHECK(edits[0].op == Op::Select && edits[0].row == ui::Timeline::ruler && edits[0].item == 0);
    JAGE_CHECK(edits[1].op == Op::Seek && edits[1].at == 850 && scrub == 850);
    JAGE_CHECK(edits[2].op == Op::TrimStart && edits[2].at == 150);
    JAGE_CHECK(edits[3].op == Op::TrimEnd && edits[3].at == 800);
    JAGE_CHECK(edits[4].op == Op::Move && edits[4].at == 250);
    JAGE_CHECK(edits[5].op == Op::Box && t.selected.size() == 2);
}

// A recording's items are looked at, not edited: a press on one goes to its time and a drag from it scrubs.
JAGE_TEST(timeline, a_read_only_line_seeks_where_it_is_pressed_and_moves_no_item) {
    ui::Timeline t;
    t.read_only = true;
    t.duration = 1000;
    t.rows = {{"take", {{100, 600, "walk"}}}};
    t.markers = {{500, 500, "cut"}};
    std::vector<ui::TimelineEdit> edits;
    std::vector<ui::Timeline::Time> scrubbed;
    t.scrub = [&](ui::Timeline::Time at) { scrubbed.push_back(at); };
    t.changed = [&](const ui::TimelineEdit& e) { edits.push_back(e); };
    ui::Document doc;
    doc.set_size(900, 200);
    t.build(doc.root(), "t");
    doc.update();
    for (const char* name : {"t-ruler", "t-row-0"}) {
        const auto r = doc.root().find(name)->box().world;
        const float y = r.y + r.height / 2;
        doc.pointer_down({t.x(r, 500), y, ui::PointerButton::Left});
        doc.pointer_up({t.x(r, 500), y, ui::PointerButton::Left});
        doc.pointer_down({t.x(r, 100), y, ui::PointerButton::Left});
        doc.pointer_move({t.x(r, 300), y, ui::PointerButton::Left});
        doc.pointer_up({t.x(r, 300), y, ui::PointerButton::Left});
    }
    using Op = ui::TimelineEdit::Op;
    JAGE_CHECK(edits.size() == 4 && scrubbed.size() == 2 && t.selected.empty());
    for (std::size_t i = 0; i < edits.size(); ++i) JAGE_CHECK(edits[i].op == Op::Seek && edits[i].at == (i % 2 == 0 ? 500 : 300));
}

JAGE_TEST(timeline, a_zoomed_drag_by_whole_pixels_lands_a_key_on_each_frame) {
    using Time = ui::Timeline::Time;
    constexpr Time second = 1000000000, fps = 30;
    const auto frame_time = [](Time frame) { return frame * second / fps; };
    const auto on_frame = [&](Time at) { return frame_time((at * fps + second / 2) / second); };
    ui::Timeline t;
    t.duration = 60 * second;
    const Time key = frame_time(900);
    t.rows = {{"actor", {{key, key, "k", true}}}};
    std::vector<ui::TimelineEdit> edits;
    t.changed = [&](const ui::TimelineEdit& e) { edits.push_back(e); };
    ui::Document doc;
    doc.set_size(900, 200);
    t.build(doc.root(), "t");
    doc.update();
    auto* row = doc.root().find("t-row-0");
    JAGE_CHECK(row != nullptr);
    if (!row) return;
    const auto r = row->box().world;
    const float y = r.y + r.height / 2;
    for (int notch = 0; notch < 12; ++notch)
        doc.pointer_wheel({std::round(t.x(r, key)), y, ui::PointerButton::None, 0, ui::kWheelUnitsPerNotch, 1, false, true});
    for (Time frame = 901; frame <= 907; ++frame) {
        const float from = std::round(t.x(r, key)), to = std::round(t.x(r, frame_time(frame)));
        doc.pointer_down({from, y, ui::PointerButton::Left});
        doc.pointer_move({to, y, ui::PointerButton::Left});
        doc.pointer_up({to, y, ui::PointerButton::Left});
        JAGE_CHECK(!edits.empty() && edits.back().op == ui::TimelineEdit::Op::Move && on_frame(edits.back().at) == frame_time(frame));
    }
}

JAGE_TEST(timeline, a_row_of_ten_thousand_keys_paints_and_hit_tests_only_the_visible_ones) {
    using Time = ui::Timeline::Time;
    constexpr Time ms = 1000000;
    ui::Timeline t;
    t.duration = 10000 * ms;
    t.rows.resize(1);
    for (Time i = 0; i < 10000; ++i) t.rows[0].items.push_back({i * ms, i * ms, "k" + std::to_string(i), true});
    std::vector<ui::TimelineEdit> edits;
    t.changed = [&](const ui::TimelineEdit& e) { edits.push_back(e); };
    ui::Document doc;
    doc.set_size(900, 200);
    t.build(doc.root(), "t");
    doc.update();
    auto* row = doc.root().find("t-row-0");
    JAGE_CHECK(row && row->on_paint);
    if (!row || !row->on_paint) return;
    const auto paint = [&] {
        ui::DrawList out;
        row->on_paint(*row, out, row->box().world);
        return out.triangle_count();
    };
    const auto whole = paint();
    JAGE_CHECK(t.examined() == 10000 && whole > 1000 && whole < 3000);
    t.show(5000 * ms, 50 * ms);
    const auto zoomed = paint();
    JAGE_CHECK(t.start() == 5000 * ms && t.span() == 50 * ms);
    JAGE_CHECK(t.examined() == 51 && zoomed >= 100 && zoomed < 400);
    const auto r = row->box().world;
    const float y = r.y + r.height / 2, at = t.x(r, 5020 * ms);
    doc.pointer_move({at, y});
    JAGE_CHECK(row->tooltip() == "k5020" && t.examined() == 1);
    doc.pointer_down({at, y, ui::PointerButton::Left});
    doc.pointer_up({at, y, ui::PointerButton::Left});
    JAGE_CHECK(t.examined() == 1 && edits.size() == 1 && t.selected.contains({0, 5020}));
    if (edits.size() == 1) JAGE_CHECK(edits[0].op == ui::TimelineEdit::Op::Select && edits[0].item == 5020 && edits[0].at == 5020 * ms);
}

JAGE_TEST(timeline, keys_and_wheels_zoom_scroll_and_fit_inside_the_duration) {
    using Time = ui::Timeline::Time;
    constexpr Time second = 1000000000;
    ui::Timeline t;
    t.duration = 8 * second;
    t.rows = {{"actor", {}}};
    int viewed = 0;
    t.viewed = [&] { ++viewed; };
    ui::Document doc;
    doc.set_size(900, 200);
    t.build(doc.root(), "t");
    doc.update();
    auto* row = doc.root().find("t-row-0");
    auto* list = doc.root().find("t-rows");
    auto* head = doc.root().find("t-ruler");
    JAGE_CHECK(row && list && head && head->child_count() == 5);
    if (!row || !list || !head || head->child_count() != 5) return;
    JAGE_CHECK(head->child(0)->text() == "0" && head->child(4)->text() == "8000000000");
    const auto r = row->box().world, h = head->box().world;
    const float x = r.x + r.width - 20, y = r.y + r.height / 2;
    doc.pointer_down({x, y, ui::PointerButton::Left});
    doc.pointer_up({x, y, ui::PointerButton::Left});
    JAGE_CHECK(doc.focused() == list);
    doc.key_down({ui::Key::Right, false, true});
    JAGE_CHECK(t.start() == 0 && t.span() == 4 * second);
    doc.key_down({ui::Key::Right, true});
    JAGE_CHECK(t.start() == 4 * second && head->child(0)->text() == "4000000000");
    doc.key_down({ui::Key::Right});
    JAGE_CHECK(t.start() == 4 * second && t.span() == 4 * second);
    doc.pointer_wheel({x, y, ui::PointerButton::None, ui::kWheelUnitsPerNotch, 0});
    JAGE_CHECK(t.start() < 4 * second && t.start() > 3 * second);
    doc.pointer_wheel({h.x + h.width / 2, h.y + h.height / 2, ui::PointerButton::None, 0, -30 * ui::kWheelUnitsPerNotch});
    JAGE_CHECK(t.start() == 0 && t.span() == 8 * second);
    doc.pointer_wheel({x, y, ui::PointerButton::None, 0, 200 * ui::kWheelUnitsPerNotch, 1, false, true});
    JAGE_CHECK(t.span() == ui::Timeline::finest && t.start() + t.span() <= t.duration);
    doc.key_down({ui::Key::F});
    JAGE_CHECK(t.start() == 0 && t.span() == 8 * second && viewed == 6);
}
