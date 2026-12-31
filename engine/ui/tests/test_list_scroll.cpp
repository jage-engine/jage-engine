#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"

namespace ui = jage::ui;

namespace {
constexpr std::size_t kItems = 1000;
constexpr float kRow = 20;

// A ScrollView 300 high whose content holds `inside` (markup with a ListView named "l"), the list configured with `count` rows.
struct Scene {
    ui::Document doc;
    ui::Element* view = nullptr;
    ui::Element* list = nullptr;
    Scene(std::string_view inside, std::size_t count = kItems, float row = kRow, const char* parent = "ScrollView", int updates = 4, const char* parent_style = "height: 300px; width: 300px") {
        doc.set_size(400, 600);
        const std::string markup = "<UI><" + std::string(parent) + " name=\"sv\" style=\"" + parent_style + "\">" + std::string(inside) + "</" + std::string(parent) + "></UI>";
        JAGE_CHECK(doc.load_markup(markup));
        view = doc.find("sv");
        list = doc.find("l");
        if (list != nullptr) JAGE_CHECK(list->configure_list(count, row));
        settle(updates);
    }
    void settle(int updates = 4) { for (int i = 0; i < updates; ++i) (void)doc.update(); }
    void wheel_over_list(float units) {
        const ui::Rect r = list->box().world;
        ui::PointerEvent e;
        e.x = r.x + r.width / 2;
        e.y = std::max(r.y, view->box().world.y) + 5;
        e.wheel_y = -units;
        doc.pointer_wheel(e);
        settle();
    }
    [[nodiscard]] std::size_t lowest() const { std::size_t m = static_cast<std::size_t>(-1); for (const auto& c : list->children()) m = std::min(m, c->row_index()); return m; }
    [[nodiscard]] std::size_t highest() const { std::size_t m = 0; for (const auto& c : list->children()) m = std::max(m, c->row_index()); return m; }
    // the view's viewport in canvas coordinates
    [[nodiscard]] float viewport_top() const { return view->box().world.y + view->style().padding[0] + view->style().border_width[0]; }
    [[nodiscard]] float viewport_bottom() const { return view->box().world.y + view->box().rect.height - view->style().padding[2] - view->style().border_width[2]; }
    // exactly `pool` rows, consecutive items that cover the visible part (the list's inner box cut by the view's viewport)
    [[nodiscard]] bool rows_cover_the_visible_part(std::size_t pool) const {
        const ui::Rect l = list->box().world;
        const float top = std::max(viewport_top(), l.y + 1), bottom = std::min(viewport_bottom(), l.y + l.height - 1);
        float lo = 1e30f, hi = -1e30f;
        for (const auto& c : list->children()) {
            lo = std::min(lo, c->box().world.y);
            hi = std::max(hi, c->box().world.y + c->box().world.height);
        }
        return list->child_count() == pool && highest() - lowest() + 1 == pool && lo <= top + 1.5f && hi >= bottom - 1.5f;
    }
};
std::shared_ptr<ui::FontSet> fonts() {
    auto result = std::make_shared<ui::FontSet>();
    (void)result->add_file("Roboto", std::string(JAGE_UI_FIXTURES) + "/../../../assets/tests/fixtures/font/Roboto-Regular.ttf", 32);
    return result;
}
std::size_t elements(const ui::Element& e) { std::size_t n = 0; e.visit([&](const ui::Element&) { ++n; }); return n; }
}  // namespace

// Row 1 of the rule's table: nothing set takes the whole extent and its scroll view windows it.
JAGE_TEST(events, a_list_with_no_size_in_a_scroll_view_takes_its_extent_and_follows_the_view) {
    Scene s(R"(<ListView name="l"/>)");
    JAGE_CHECK(s.list->box().rect.height == kItems * kRow + 2);
    JAGE_CHECK(s.list->child_count() >= 15 && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.view->box().scroll_y == 5000 && s.list->box().scroll_y == 0);
    JAGE_CHECK(s.list->child_count() <= 16 && s.lowest() == 249 && s.highest() == 264 && s.rows_cover_the_visible_part(16));
}

// Row 2: a minimum height no longer makes an element per item.
JAGE_TEST(events, a_min_height_list_in_a_scroll_view_is_windowed) {
    Scene s(R"(<ListView name="l" style="min-height: 200px"/>)");
    JAGE_CHECK(s.list->box().rect.height == kItems * kRow + 2);
    JAGE_CHECK(s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.view->box().scroll_y == 5000 && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
}

// Row 3: a maximum height gives a box smaller than the extent, so the list scrolls itself and takes the wheel.
JAGE_TEST(events, a_max_height_list_in_a_scroll_view_scrolls_itself) {
    Scene s(R"(<ListView name="l" style="max-height: 200px"/>)");
    JAGE_CHECK(s.list->box().rect.height == 200);
    JAGE_CHECK(s.list->child_count() >= 10 && s.list->child_count() <= 11 && s.rows_cover_the_visible_part(11));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.list->box().scroll_y == 5000 && s.view->box().scroll_y == 0);
    JAGE_CHECK(s.lowest() == 250 && s.list->child_count() <= 11 && s.rows_cover_the_visible_part(11));
}

// Row 4: growth has no free space in the scroll view's indefinite content, so the list takes its extent.
JAGE_TEST(events, a_growing_list_in_a_scroll_view_takes_its_extent) {
    Scene s(R"(<ListView name="l" style="flex-grow: 1"/>)");
    JAGE_CHECK(s.list->box().rect.height == kItems * kRow + 2);
    s.wheel_over_list(5000);
    JAGE_CHECK(s.view->box().scroll_y == 5000 && s.list->box().scroll_y == 0 && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
}

// Row 5: a flex basis is a size the layout never asks the content for: today's box, the list scrolls itself.
JAGE_TEST(events, a_flex_basis_list_in_a_scroll_view_keeps_its_box_and_scrolls_itself) {
    Scene s(R"(<ListView name="l" style="flex-basis: 200px"/>)");
    JAGE_CHECK(s.list->box().rect.height == 200 && s.list->child_count() >= 10 && s.list->child_count() <= 11);
    s.wheel_over_list(5000);
    JAGE_CHECK(s.list->box().scroll_y == 5000 && s.view->box().scroll_y == 0 && s.lowest() == 250 && s.rows_cover_the_visible_part(11));
}

// Row 6: a height, the same.
JAGE_TEST(events, a_fixed_height_list_in_a_scroll_view_keeps_its_box_and_scrolls_itself) {
    Scene s(R"(<ListView name="l" style="height: 200px"/>)");
    JAGE_CHECK(s.list->box().rect.height == 200 && s.list->child_count() >= 10 && s.list->child_count() <= 11);
    s.wheel_over_list(5000);
    JAGE_CHECK(s.list->box().scroll_y == 5000 && s.view->box().scroll_y == 0 && s.lowest() == 250 && s.rows_cover_the_visible_part(11));
}

// A zero basis lets the list grow into a fixed panel's free space: 350 beside a 50 high header, scrolling itself.
JAGE_TEST(events, a_growing_list_with_a_zero_basis_fills_a_fixed_panel_and_scrolls_itself) {
    Scene s(R"(<VisualElement name="panel" style="height: 400px"><VisualElement name="head" style="height: 50px"/><ListView name="l" style="flex-basis: 0px; flex-grow: 1"/></VisualElement>)");
    JAGE_CHECK(s.list->box().rect.height == 350 && s.doc.find("head")->box().rect.height == 50);
    JAGE_CHECK(s.list->child_count() <= 19 && s.rows_cover_the_visible_part(16));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.list->box().scroll_y == 5000 && s.view->box().scroll_y == 0);
}

// Without a basis the list enters the panel with its extent and shares the shrink with a shrinkable sibling.
JAGE_TEST(events, a_growing_list_without_a_basis_shares_the_shrink_with_its_siblings) {
    Scene s(R"(<VisualElement name="panel" style="height: 400px"><VisualElement name="head" style="height: 50px"/><ListView name="l" style="flex-grow: 1"/></VisualElement>)");
    JAGE_CHECK(s.list->box().rect.height > 350 && s.doc.find("head")->box().rect.height < 50);
    Scene fixed(R"(<VisualElement name="panel" style="height: 400px"><VisualElement name="head" style="height: 50px; flex-shrink: 0"/><ListView name="l" style="flex-grow: 1"/></VisualElement>)");
    JAGE_CHECK(fixed.list->box().rect.height == 350 && fixed.doc.find("head")->box().rect.height == 50 && fixed.rows_cover_the_visible_part(16));
}

// A row of definite height stretches the list to it.
JAGE_TEST(events, a_stretched_list_in_a_fixed_row_in_a_scroll_view_keeps_its_box) {
    Scene s(R"(<VisualElement style="flex-direction: row; height: 250px"><ListView name="l" style="width: 100px"/></VisualElement>)");
    JAGE_CHECK(s.list->box().rect.height == 250 && s.list->child_count() <= 14 && s.rows_cover_the_visible_part(14));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.list->box().scroll_y == 5000 && s.view->box().scroll_y == 0);
}

// A box that holds the whole extent follows the view; a list shorter than the view holds every row in its pool.
JAGE_TEST(events, a_short_list_in_a_scroll_view_follows_it_and_its_pool_holds_every_row) {
    Scene s(R"(<VisualElement style="height: 250px"/><ListView name="l" style="height: 200px"/>)", 5);
    JAGE_CHECK(s.list->box().rect.height == 200 && s.list->child_count() == 5 && s.highest() == 4 && s.rows_cover_the_visible_part(5));
    s.wheel_over_list(5000);
    JAGE_CHECK(s.view->box().scroll_y == 150 && s.list->box().scroll_y == 0 && s.list->child_count() == 5);
}

// Outside a ScrollView a list's content height is its borders: nothing set collapses, a min-height or growth gives the box.
JAGE_TEST(events, a_list_outside_a_scroll_view_has_its_borders_as_content) {
    Scene plain(R"(<ListView name="l"/>)", kItems, kRow, "VisualElement");
    JAGE_CHECK(plain.list->box().rect.height == 2 && plain.list->child_count() == 0);
    Scene sized(R"(<ListView name="l" style="height: 200px"/>)", kItems, kRow, "VisualElement");
    JAGE_CHECK(sized.list->box().rect.height == 200 && sized.list->child_count() >= 10 && sized.list->child_count() <= 11 && sized.lowest() == 0);
    Scene least(R"(<ListView name="l" style="min-height: 200px"/>)", kItems, kRow, "VisualElement");
    JAGE_CHECK(least.list->box().rect.height == 200 && least.list->child_count() <= 11);
    Scene panel(R"(<VisualElement style="height: 400px; flex-shrink: 0"><VisualElement name="head" style="height: 50px"/><ListView name="l" style="flex-grow: 1"/></VisualElement>)", kItems, kRow, "VisualElement");
    JAGE_CHECK(panel.list->box().rect.height == 350 && panel.doc.find("head")->box().rect.height == 50);
}

// One update settles every case of the rule: its box equals the box after four.
JAGE_TEST(events, one_update_settles_the_size_of_every_list_case) {
    const char* cases[] = {
        R"(<ListView name="l"/>)",
        R"(<ListView name="l" style="min-height: 200px"/>)",
        R"(<ListView name="l" style="max-height: 200px"/>)",
        R"(<ListView name="l" style="flex-grow: 1"/>)",
        R"(<ListView name="l" style="flex-basis: 200px"/>)",
        R"(<ListView name="l" style="height: 200px"/>)",
        R"(<VisualElement style="height: 400px"><VisualElement style="height: 50px"/><ListView name="l" style="flex-grow: 1"/></VisualElement>)",
        R"(<VisualElement style="flex-direction: row; height: 250px"><ListView name="l" style="width: 100px"/></VisualElement>)",
    };
    for (const char* parent : {"ScrollView", "VisualElement"}) {
        for (const char* inside : cases) {
            Scene once(inside, kItems, kRow, parent, 1);
            Scene settled(inside, kItems, kRow, parent, 4);
            const ui::Rect a = once.list->box().rect, b = settled.list->box().rect;
            const bool same = a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
            if (!same) std::printf("    %s in %s: %g after one update, %g after four\n", inside, parent, static_cast<double>(a.height), static_cast<double>(b.height));
            JAGE_CHECK(same);
        }
    }
}

// Revealing a row of a list that follows its view scrolls the view; the list's own offset stays 0.
JAGE_TEST(events, a_followed_list_reveals_a_row_by_scrolling_its_view) {
    Scene s(R"(<ListView name="l"/>)");
    s.list->scroll_to_index(900);
    s.settle();
    JAGE_CHECK(s.list->box().scroll_y == 0 && s.view->box().scroll_y > 0);
    const auto row_of = [&](std::size_t index) -> const ui::Element* { for (const auto& c : s.list->children()) if (c->row_index() == index) return c.get(); return nullptr; };
    const ui::Element* r900 = row_of(900);
    JAGE_CHECK(r900 != nullptr && r900->box().world.y >= s.viewport_top() - 0.5f && r900->box().world.y + kRow <= s.viewport_bottom() + 0.5f);
    s.doc.focus(s.list);
    s.list->set_selected_index(900);
    for (int i = 0; i < 20; ++i) s.doc.key_down(ui::KeyEvent{ui::Key::Down});
    s.settle();
    const ui::Element* r920 = row_of(920);
    JAGE_CHECK(s.list->selected_index() == 920 && s.list->box().scroll_y == 0 && r920 != nullptr && r920->box().world.y + kRow <= s.viewport_bottom() + 0.5f && s.rows_cover_the_visible_part(16));
}

// A touch drags the view under a followed list past the dead zone and clicks no row.
JAGE_TEST(events, a_touch_drags_a_followed_list_through_its_view) {
    Scene s(R"(<ListView name="l"/>)");
    int changes = 0;
    s.list->on_change = [&](ui::Element&) { ++changes; };
    const float x = s.view->box().world.x + 100, y0 = s.viewport_top() + 250;
    ui::PointerEvent e;
    e.x = x;
    e.y = y0;
    e.button = ui::PointerButton::Left;
    e.touch = true;
    s.doc.pointer_down(e);
    for (int i = 1; i <= 10; ++i) { e.y = y0 - 20.0f * static_cast<float>(i); s.doc.pointer_move(e); (void)s.doc.update(1.0f / 60); }
    s.doc.pointer_up(e);
    s.settle();
    JAGE_CHECK(s.view->box().scroll_y >= 150 && s.list->box().scroll_y == 0 && changes == 0 && s.lowest() >= 7 && s.rows_cover_the_visible_part(16));
}

// Ten and a thousand items cost the same, and steady frames and scroll steps allocate nothing: over plain rows, with a selected
// row scrolled in and out, with the hovered row changing every frame (restyles) and over rows bound to distinct texts (shaping).
JAGE_TEST(events, a_followed_list_costs_the_same_for_ten_and_a_thousand_items_and_allocates_nothing) {
    enum class Mode { Plain, Selected, Hovered, Distinct };
    struct Cost { std::size_t elements = 0, rows = 0, batches = 0; std::uint64_t steady = 0, scrolling = 0; double steady_us = 0, scroll_us = 0; int moved = 0, bound = 0; std::size_t bytes = 0; };
    const auto measure = [](std::size_t count, Mode mode) {
        Cost c;
        Scene s(R"(<ListView name="l"/>)", count, 40);
        int binds = 0;
        if (mode == Mode::Distinct) s.list->on_bind_row = [&binds](ui::Element& row, std::size_t index) { ++binds; char text[24]; std::snprintf(text, sizeof text, "Item %zu", index); row.set_text(text); };
        else s.list->on_bind_row = [&binds](ui::Element& row, std::size_t) { ++binds; row.set_text("Item"); };
        if (mode != Mode::Selected) s.list->set_selected_index(static_cast<std::size_t>(-1));
        s.list->refresh_items();
        ui::Painter painter(fonts());
        ui::DrawList draw;
        s.settle();
        painter.paint(s.doc, draw);
        painter.paint(s.doc, draw);
        c.elements = elements(s.doc.root());
        c.rows = s.list->child_count();
        c.batches = draw.draw_count();
        auto frame = [&] { (void)s.doc.update(1.0f / 60); painter.paint(s.doc, draw); };
        for (int i = 0; i < 10; ++i) frame();
        jage::test_alloc::count = 0;
        jage::test_alloc::watch = true;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 120; ++i) frame();
        auto stop = std::chrono::steady_clock::now();
        jage::test_alloc::watch = false;
        c.steady = jage::test_alloc::count.load();
        c.steady_us = std::chrono::duration<double, std::micro>(stop - start).count() / 120;
        ui::PointerEvent wheel;
        wheel.x = s.view->box().world.x + 100;
        wheel.y = s.viewport_top() + 100;
        // one row (40 units) down per frame, then back, within what the ten items scroll; the hovered mode moves the pointer
        // between two rows each frame instead of resting outside the list
        ui::PointerEvent away;
        away.x = 390;
        away.y = 590;
        int moved = 0;
        auto scroll_frame = [&](int i) {
            wheel.wheel_y = (i / 2) % 2 == 0 ? -40.0f : 40.0f;
            const float before = s.view->box().scroll_y;
            s.doc.pointer_wheel(wheel);
            moved += s.view->box().scroll_y != before ? 1 : 0;
            if (mode == Mode::Hovered) { ui::PointerEvent at = wheel; at.y = s.viewport_top() + (i % 2 == 0 ? 50.0f : 130.0f); s.doc.pointer_move(at); }
            else s.doc.pointer_move(away);
            frame();
        };
        s.view->box().scroll_y = 1;  // rows start below a 1-unit border: from 1, every 40-unit step crosses a row boundary
        s.view->mark_layout_dirty();
        for (int i = 0; i < 8; ++i) scroll_frame(i);
        moved = 0;
        binds = 0;
        jage::test_alloc::count = 0;
        jage::test_alloc::watch = true;
        start = std::chrono::steady_clock::now();
        for (int i = 0; i < 120; ++i) scroll_frame(i);
        stop = std::chrono::steady_clock::now();
        jage::test_alloc::watch = false;
        c.scrolling = jage::test_alloc::count.load();
        c.bytes = s.doc.layout_scratch().bytes();
        c.moved = moved;
        c.bound = binds;
        c.scroll_us = std::chrono::duration<double, std::micro>(stop - start).count() / 120;
        return c;
    };
    if (!jage::test_alloc::counts()) std::printf("    this build does not count allocations (Linux thread sanitizer)\n");
    for (const Mode mode : {Mode::Plain, Mode::Selected, Mode::Hovered, Mode::Distinct}) {
        const char* name = mode == Mode::Plain ? "plain" : mode == Mode::Selected ? "selected row" : mode == Mode::Hovered ? "hovered row" : "distinct texts";
        const Cost ten = measure(10, mode), thousand = measure(1000, mode);
        for (const auto& [items, c] : {std::pair<int, const Cost&>{10, ten}, std::pair<int, const Cost&>{1000, thousand}})
            std::printf("    %s, %d items: %zu elements, %zu rows, %zu batches; steady %.1f us, %llu allocations; scrolling %.1f us, %llu allocations, %d rows bound over 120 frames; layout scratch %zu bytes\n", name,
                        items, c.elements, c.rows, c.batches, c.steady_us, static_cast<unsigned long long>(c.steady), c.scroll_us, static_cast<unsigned long long>(c.scrolling), c.bound, c.bytes);
        // every step moved the view; ten items rebind on half the steps (the window sits at the list's end for 40 and 80)
        JAGE_CHECK(ten.rows == 9 && ten.batches >= 1 && ten.moved == 120 && thousand.moved == 120 && ten.bound >= 60 && thousand.bound >= 120);
        JAGE_CHECK(ten.elements == thousand.elements && ten.rows == thousand.rows && ten.batches == thousand.batches);
        JAGE_CHECK(!jage::test_alloc::counts() || (ten.steady == 0 && thousand.steady == 0));
        if (mode == Mode::Distinct) {
            const double per_ten = static_cast<double>(ten.scrolling) / ten.bound, per_thousand = static_cast<double>(thousand.scrolling) / thousand.bound;
            std::printf("    distinct texts: %.1f and %.1f allocations per newly bound row\n", per_ten, per_thousand);
        }
        JAGE_CHECK(!jage::test_alloc::counts() || (ten.scrolling == 0 && thousand.scrolling == 0));
    }
}

// A reveal asked before the list's first layout is kept until a layout has seen the list, then scrolls its view.
JAGE_TEST(events, a_reveal_before_the_first_layout_scrolls_the_view_on_the_first_update) {
    Scene s(R"(<ListView name="l"/>)", kItems, kRow, "ScrollView", 0);
    s.list->scroll_to_index(900);
    (void)s.doc.update();
    JAGE_CHECK(s.view->box().scroll_y > 0 && s.lowest() <= 900 && s.highest() >= 900 && s.rows_cover_the_visible_part(16));
}

// A key selection between layouts is revealed on the next update.
JAGE_TEST(events, a_key_selection_before_the_next_layout_is_revealed_on_it) {
    Scene s(R"(<ListView name="l"/>)", kItems, kRow, "ScrollView", 0);
    s.doc.focus(s.list);
    s.list->set_selected_index(500);
    s.doc.key_down(ui::KeyEvent{ui::Key::Down});
    (void)s.doc.update();
    JAGE_CHECK(s.list->selected_index() == 501 && s.view->box().scroll_y > 0 && s.lowest() <= 501 && s.highest() >= 501 && s.rows_cover_the_visible_part(16));
}

// A reveal in the frame the list grows waits for the layout that saw the new count.
JAGE_TEST(events, a_reveal_in_the_frame_a_list_grows_is_kept_until_the_layout_sees_the_new_count) {
    Scene s(R"(<ListView name="l"/>)", 5);
    JAGE_CHECK(s.list->configure_list(1000, kRow));
    s.list->scroll_to_index(900);
    (void)s.doc.update();
    JAGE_CHECK(s.view->box().scroll_y > 0 && s.lowest() <= 900 && s.highest() >= 900 && s.rows_cover_the_visible_part(16));
}

// A scroll handler that removes the list during a reveal leaves the document unharmed.
JAGE_TEST(events, a_scroll_handler_that_removes_the_list_during_a_reveal_touches_no_freed_list) {
    Scene s(R"(<ListView name="l"/>)");
    int scrolls = 0;
    s.doc.on_event = [&](ui::Element&, std::string_view what) { if (what == "scroll") { ++scrolls; s.doc.root().clear_children(); } };
    s.list->scroll_to_index(900);
    s.settle();
    JAGE_CHECK(scrolls == 1 && s.doc.find("l") == nullptr);
}

// The nearest scroll container decides: a list inside an element with overflow: scroll has its borders as content.
JAGE_TEST(events, a_list_inside_an_overflow_scroll_element_in_a_scroll_view_has_its_borders_as_content) {
    Scene s(R"(<VisualElement style="height: 200px; overflow: scroll"><ListView name="l"/></VisualElement>)");
    JAGE_CHECK(s.list->box().rect.height == 2 && s.list->child_count() == 0);
}

// An absolute list without a height takes its content height: the extent under a ScrollView.
JAGE_TEST(events, an_absolute_list_without_a_height_in_a_scroll_view_takes_its_extent) {
    Scene s(R"(<ListView name="l" style="position: absolute; top: 0; width: 100px"/>)");
    JAGE_CHECK(s.list->box().rect.height == kItems * kRow + 2 && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
}

// In a row without stretch the list's cross size is its content height: the extent under a ScrollView.
JAGE_TEST(events, a_list_in_a_row_without_stretch_in_a_scroll_view_takes_its_extent) {
    Scene s(R"(<VisualElement style="flex-direction: row; align-items: flex-start"><ListView name="l" style="width: 100px"/></VisualElement>)");
    JAGE_CHECK(s.list->box().rect.height == kItems * kRow + 2 && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
}

// A content-sized ScrollView inside another: the outer viewport cuts the list's rows.
JAGE_TEST(events, a_list_in_a_content_sized_scroll_view_is_cut_by_the_outer_view) {
    Scene s(R"(<ScrollView name="inner"><ListView name="l"/></ScrollView>)");
    JAGE_CHECK(s.doc.find("inner")->box().rect.height >= kItems * kRow && s.list->child_count() <= 16 && s.rows_cover_the_visible_part(16));
    s.view->box().scroll_y = 5000;
    s.view->mark_layout_dirty();
    s.settle();
    JAGE_CHECK(s.list->child_count() <= 16 && s.lowest() == 249 && s.highest() == 264 && s.rows_cover_the_visible_part(16));
}

// An ancestor with hidden overflow cuts the rows of a list whose own view grew to its content.
JAGE_TEST(events, a_list_is_cut_by_an_ancestor_with_hidden_overflow) {
    Scene s(R"(<ScrollView name="inner" style="flex-shrink: 0"><ListView name="l"/></ScrollView>)", kItems, kRow, "VisualElement", 4, "height: 300px; width: 300px; overflow: hidden");
    JAGE_CHECK(s.list->follows_scroll_view() && s.list->child_count() <= 16 && s.highest() <= 15);
}

// A list that runs past the panel's bottom binds the rows on the panel and the pool's one more.
JAGE_TEST(events, a_list_below_the_panels_edge_binds_the_rows_on_the_panel_and_one_more) {
    Scene s(R"(<ScrollView name="inner" style="flex-shrink: 0"><ListView name="l"/></ScrollView>)", kItems, kRow, "VisualElement", 4, "width: 300px; flex-shrink: 0");
    JAGE_CHECK(s.list->follows_scroll_view() && s.list->child_count() == 31 && s.lowest() == 0 && s.highest() == 30);
    int past = 0;  // the pool's one extra row may start past the edge
    for (const auto& row : s.list->children()) past += row->box().world.y >= 600 ? 1 : 0;
    JAGE_CHECK(past <= 1);
}

// A list scrolled out of sight keeps its rows and binds nothing.
JAGE_TEST(events, a_list_scrolled_out_of_sight_rebinds_nothing) {
    Scene s(R"(<VisualElement style="height: 100px"/><ListView name="l"/><VisualElement style="height: 2000px"/>)", 50);
    int binds = 0;
    s.list->on_bind_row = [&](ui::Element&, std::size_t) { ++binds; };
    s.list->refresh_items();
    s.settle();
    const std::size_t rows = s.list->child_count();
    JAGE_CHECK(rows > 0);
    s.view->box().scroll_y = 1500;
    s.view->mark_layout_dirty();
    s.settle();
    const int bound = binds;
    s.view->box().scroll_y = 2000;
    s.view->mark_layout_dirty();
    s.settle();
    JAGE_CHECK(binds == bound && s.list->child_count() > 0);
}

// A scaled ancestor ends the cutting: the window may be larger than what is seen, never smaller.
JAGE_TEST(events, a_scaled_ancestor_never_hides_a_visible_row) {
    Scene s(R"(<VisualElement style="scale: 0.5"><ListView name="l"/></VisualElement>)");
    JAGE_CHECK(s.list->follows_scroll_view() && s.lowest() == 0 && s.highest() == kItems - 1);
}

// The extent limit: the last rows of a list at 2^23 units sit exactly, followed and scrolling itself.
JAGE_TEST(events, a_list_at_its_extent_limit_places_its_last_rows_exactly) {
    constexpr std::size_t kLimitRows = 419'430;
    for (const char* inside : {R"(<ListView name="l"/>)", R"(<ListView name="l" style="height: 200px"/>)"}) {
        Scene s(inside, kLimitRows);
        s.list->scroll_to_index(kLimitRows - 1);
        s.settle();
        float previous = -1e30f;
        const ui::Element* last = nullptr;
        for (std::size_t index = s.lowest(); index <= s.highest(); ++index)
            for (const auto& row : s.list->children())
                if (row->row_index() == index) {
                    if (previous > -1e30f) JAGE_CHECK(row->box().world.y - previous == kRow);
                    previous = row->box().world.y;
                    last = row.get();
                }
        JAGE_CHECK(last != nullptr && last->row_index() == kLimitRows - 1);
        const float bottom = s.list->follows_scroll_view() ? s.viewport_bottom() : s.list->box().world.y + s.list->box().rect.height - 1;
        if (last != nullptr) JAGE_CHECK(last->box().world.y + kRow == bottom);
        ui::Element* scroller = s.list->follows_scroll_view() ? s.view : s.list;
        const float before = scroller->box().scroll_y;
        s.wheel_over_list(-40);
        JAGE_CHECK(before - scroller->box().scroll_y == 40);
    }
}

// Over the extent limit configure_list refuses, keeps the previous configuration and says why.
JAGE_TEST(events, a_list_over_its_extent_limit_is_refused) {
    Scene s(R"(<ListView name="l"/>)");
    const std::uint64_t warnings = jage::core::diagnostic_counts().warning;
    JAGE_CHECK(!s.list->configure_list(419'431, kRow) && !s.list->configure_list(16'777'216, 1));
    JAGE_CHECK(s.list->item_count() == kItems && s.list->fixed_row_height() == kRow && jage::core::diagnostic_counts().warning == warnings + 2);
    JAGE_CHECK(s.list->configure_list(419'430, kRow));
}

// The rows' offset in the viewport that shows them: a followed list's offset moves and reads its view.
JAGE_TEST(events, the_scroll_offset_of_a_followed_list_moves_its_view_and_reads_back) {
    Scene s(R"(<ListView name="l"/>)");
    JAGE_CHECK(s.doc.set_list_scroll_offset(*s.list, 5000));
    s.settle();
    JAGE_CHECK(s.view->box().scroll_y == 5001 && s.doc.list_scroll_offset(*s.list) == 5000 && s.list->box().scroll_y == 0);
    JAGE_CHECK(s.lowest() == 250 && s.highest() == 265 && s.rows_cover_the_visible_part(16));
    JAGE_CHECK(s.doc.set_list_scroll_offset(*s.list, 1e9f));
    s.settle();
    JAGE_CHECK(s.doc.list_scroll_offset(*s.list) == kItems * kRow - 300 && !s.doc.set_list_scroll_offset(*s.view, 10));
    Scene own(R"(<ListView name="l" style="height: 200px"/>)");
    JAGE_CHECK(own.doc.set_list_scroll_offset(*own.list, 5000));
    own.settle();
    JAGE_CHECK(own.list->box().scroll_y == 5000 && own.doc.list_scroll_offset(*own.list) == 5000 && own.view->box().scroll_y == 0);
}

// A layout sizes its per-unit arrays before filling them: six and fifteen units (inside every standard library's short string)
// allocate the same, so no growth factor makes a longer row text cost more; wrapped too.
JAGE_TEST(events, a_text_layout_allocates_the_same_for_six_and_fifteen_units) {
    const auto set = fonts();
    const auto allocations = [&](std::string_view text, float max_width) {
        ui::TextStyle style;
        style.font_size = 14;
        style.max_width = max_width;
        (void)ui::layout_text(text, style, *set);
        set->settle();  // a fixed clock's misses wait for the settle: the counted layout finds every glyph placed
        jage::test_alloc::count = 0;
        jage::test_alloc::watch = true;
        (void)ui::layout_text(text, style, *set);
        jage::test_alloc::watch = false;
        return jage::test_alloc::count.load();
    };
    const std::uint64_t six = allocations("Item 0", 0), fifteen = allocations("Item 0123456789", 0);
    const std::uint64_t six_wrapped = allocations("Item 0", 200), fifteen_wrapped = allocations("Item 0123456789", 200);
    std::printf("    layout allocations: %llu for six units, %llu for fifteen; wrapped %llu and %llu\n", static_cast<unsigned long long>(six), static_cast<unsigned long long>(fifteen),
                static_cast<unsigned long long>(six_wrapped), static_cast<unsigned long long>(fifteen_wrapped));
    JAGE_CHECK(!jage::test_alloc::counts() || (six == fifteen && six_wrapped == fifteen_wrapped));
}

// Rows outside a scroll view's clip add nothing to the draw list, and a paint-dirty element paints without a layout.
JAGE_TEST(events, rows_outside_the_clip_are_not_drawn_and_a_paint_dirty_element_lays_out_nothing) {
    const auto vertices_of = [](int rows) {
        ui::Document doc;
        doc.set_size(400, 600);
        std::string markup = "<UI><VisualElement name=\"sv\" style=\"height: 200px; width: 300px; overflow: hidden\">";
        for (int i = 0; i < rows; ++i) markup += "<VisualElement style=\"height: 20px; flex-shrink: 0; background-color: #336699; overflow: hidden\"><Label text=\"row " + std::to_string(i) + "\" /></VisualElement>";
        markup += "</VisualElement></UI>";
        JAGE_CHECK(doc.load_markup(markup));
        for (int i = 0; i < 4; ++i) (void)doc.update();
        ui::Painter painter(fonts());
        ui::DrawList draw;
        painter.paint(doc, draw);
        return draw.vertices().size();
    };
    const std::size_t shown = vertices_of(10), many = vertices_of(1000);
    JAGE_CHECK(shown > 0 && many == shown);

    Scene s("<ListView name=\"l\" />");
    jage::core::reset();
    JAGE_CHECK(!s.doc.update());
    s.list->mark_paint_dirty();
    JAGE_CHECK(s.doc.update() && !s.doc.update());
    std::size_t layouts = 0;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == "ui.layout") ++layouts;
    JAGE_CHECK(layouts == 0);
}
