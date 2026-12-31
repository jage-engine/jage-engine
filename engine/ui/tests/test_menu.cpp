// The document's menu: places, pointer and keyboard walks, the menu bar and a menu taller than the window (manual 13, "Menus").
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ui = jage::ui;

namespace {
struct Fixture {
    ui::Document doc;
    std::vector<std::string> ran;
    Fixture() {
        doc.set_size(400, 300);
        for (const char* name : {"a", "b"}) {
            ui::Element& e = doc.root().add(ui::make_element("VisualElement"));
            e.set_name(name);
            e.set_inline_style("position: absolute; top: 0px; width: 40px; height: 20px");
            e.set_inline_property("left", e.name() == "a" ? "0px" : "40px");
        }
        (void)doc.update();
    }
    ui::MenuItem item(const std::string& name, bool enabled = true) {
        ui::MenuItem m;
        m.name = m.text = name;
        m.enabled = enabled;
        m.run = [this, name] { ran.push_back(name); };
        return m;
    }
    std::vector<ui::MenuItem> rows() {
        std::vector<ui::MenuItem> out{item("new"), item("grey", false), ui::MenuItem::line(), item("more"), item("last")};
        out[3].items = {item("one"), item("two")};
        return out;
    }
    std::vector<ui::MenuBarEntry> bar() { return {{"a", [this] { return rows(); }}, {"b", [this] { return std::vector<ui::MenuItem>{item("other")}; }}}; }
    void move(float x, float y) { doc.pointer_move(ui::PointerEvent{x, y}); (void)doc.update(0.016f); }
    void press(float x, float y) { doc.pointer_down(ui::PointerEvent{x, y, ui::PointerButton::Left}); (void)doc.update(0.016f); }
    void release(float x, float y) { doc.pointer_up(ui::PointerEvent{x, y, ui::PointerButton::Left}); (void)doc.update(0.016f); }
    void key(ui::Key k) { ui::KeyEvent e; e.key = k; (void)doc.key_down(e); (void)doc.update(0.016f); }
    ui::Rect at(const std::string& name) { const ui::Element* e = doc.root().find(name); return e != nullptr ? e->box().world : ui::Rect{-1, -1, 0, 0}; }
    void over(const std::string& row) { const ui::Rect r = at("menu-item-" + row); move(r.x + 10, r.y + r.height / 2); }
    void click(const std::string& row) { const ui::Rect r = at("menu-item-" + row); press(r.x + 10, r.y + r.height / 2); release(r.x + 10, r.y + r.height / 2); }
    [[nodiscard]] std::string lit() const { const ui::MenuItem* m = doc.menu().lit(); return m != nullptr ? m->name : std::string(); }
};
}  // namespace

JAGE_TEST(menu, opens_at_a_point_inside_the_window_and_a_click_runs_a_row_after_it_closed) {
    Fixture f;
    f.doc.menu().open_at(390, 290, f.rows());
    (void)f.doc.update(0.016f);
    const ui::Rect first = f.at("menu-item-new"), last = f.at("menu-item-last");
    JAGE_CHECK(first.width > 20 && first.x >= 0 && last.x + last.width <= 400 && last.y + last.height <= 300 && first.y >= 0);
    // the release of the press that opened it chooses nothing
    f.release(390, 290);
    JAGE_CHECK(f.doc.menu().is_open() && f.ran.empty());
    f.click("grey");
    JAGE_CHECK(f.doc.menu().is_open() && f.ran.empty());
    f.click("new");
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran == std::vector<std::string>{"new"} && f.doc.root().find("menu-item-new") == nullptr);
    // a press outside closes it and reaches nothing below
    f.doc.menu().open(f.at("a"), f.rows());
    (void)f.doc.update(0.016f);
    JAGE_CHECK(f.at("menu-item-new").y >= 20 && f.at("menu-item-new").y < 40);
    f.press(300, 200);
    f.release(300, 200);
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran.size() == 1);
}

JAGE_TEST(menu, the_keyboard_walks_rows_submenus_and_the_bar) {
    Fixture f;
    f.doc.menu().open_bar(f.bar(), 0);
    (void)f.doc.update(0.016f);
    JAGE_CHECK(f.doc.menu().bar_element() == "a" && f.doc.root().find("a")->has_class("jage-menu--open"));
    f.key(ui::Key::Down);
    JAGE_CHECK(f.lit() == "new");
    f.key(ui::Key::Down);  // over the grey row and the line
    JAGE_CHECK(f.lit() == "more");
    f.key(ui::Key::Right);
    JAGE_CHECK(f.lit() == "one" && f.at("menu-item-one").x > f.at("menu-item-more").x);
    f.key(ui::Key::Left);
    JAGE_CHECK(f.lit() == "more" && f.doc.root().find("menu-item-one") == nullptr);
    f.key(ui::Key::Left);
    JAGE_CHECK(f.doc.menu().bar_element() == "b" && f.lit() == "other" && !f.doc.root().find("a")->has_class("jage-menu--open"));
    f.key(ui::Key::Right);
    f.key(ui::Key::End);
    JAGE_CHECK(f.doc.menu().bar_element() == "a" && f.lit() == "last");
    f.key(ui::Key::Enter);
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran == std::vector<std::string>{"last"});
    // a submenu opened with its menu lies beside its row
    f.doc.menu().open_bar(f.bar(), 0);
    JAGE_CHECK(f.doc.menu().open_item("more") && !f.doc.menu().open_item("one"));
    (void)f.doc.update(0.016f);
    JAGE_CHECK(std::fabs(f.at("menu-item-one").y - f.at("menu-item-more").y) < 2);
    f.key(ui::Key::Left);
    f.key(ui::Key::Escape);
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran.size() == 1);
}

JAGE_TEST(menu, the_pointer_opens_a_submenu_after_a_rest_and_another_entry_of_the_bar_at_once) {
    Fixture f;
    f.doc.menu().open_bar(f.bar(), 0);
    (void)f.doc.update(0.016f);
    f.over("more");
    JAGE_CHECK(f.lit() == "more" && f.doc.root().find("menu-item-one") == nullptr && f.doc.menu().wait() < 1);
    for (int i = 0; i < 20; ++i) (void)f.doc.update(0.016f);
    JAGE_CHECK(f.doc.root().find("menu-item-one") != nullptr);
    // the way over a neighbour row does not close it, a rest there does
    f.over("last");
    JAGE_CHECK(f.doc.root().find("menu-item-one") != nullptr);
    f.over("two");
    for (int i = 0; i < 20; ++i) (void)f.doc.update(0.016f);
    JAGE_CHECK(f.lit() == "two" && f.doc.root().find("menu-item-more")->has_class("jage-menu-row--lit"));
    f.over("last");
    for (int i = 0; i < 20; ++i) (void)f.doc.update(0.016f);
    JAGE_CHECK(f.doc.root().find("menu-item-one") == nullptr && f.lit() == "last");
    f.move(60, 10);
    JAGE_CHECK(f.doc.menu().bar_element() == "b" && f.doc.root().find("menu-item-other") != nullptr && f.doc.root().find("menu-item-last") == nullptr);
    f.press(60, 10);
    JAGE_CHECK(!f.doc.menu().is_open());
}

JAGE_TEST(menu, a_menu_taller_than_the_window_scrolls_to_the_row_a_key_lights) {
    Fixture f;
    std::vector<ui::MenuItem> many;
    for (int i = 0; i < 40; ++i) many.push_back(f.item("row-" + std::to_string(i)));
    f.doc.menu().open(f.at("a"), std::move(many));
    (void)f.doc.update(0.016f);
    const ui::Rect first = f.at("menu-item-row-0");
    JAGE_CHECK(f.at("menu-item-row-39").y > 300);
    f.key(ui::Key::End);
    const ui::Rect last = f.at("menu-item-row-39");
    JAGE_CHECK(f.lit() == "row-39" && last.y + last.height <= 300 && last.y > first.y);
    // a refill keeps the lit row by its name
    f.doc.menu().refill({f.item("before"), f.item("row-39")});
    (void)f.doc.update(0.016f);
    JAGE_CHECK(f.lit() == "row-39");
    f.doc.root().clear_children();
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran.empty());
}

JAGE_TEST(menu, a_row_that_stays_takes_click_after_click_and_its_box_shows_while_it_is_off) {
    Fixture f;
    bool on = false;
    std::function<std::vector<ui::MenuItem>()> rows = [&] {
        ui::MenuItem fog = f.item("fog");
        fog.check = fog.stays = true;
        fog.checked = on;
        fog.run = [&] { on = !on; f.ran.push_back("fog"); f.doc.menu().refill(rows()); };
        return std::vector<ui::MenuItem>{std::move(fog), f.item("last")};
    };
    const auto boxes = [&](const char* row) {
        const ui::Element* e = f.doc.root().find(row);
        int n = 0;
        if (e != nullptr) for (const ui::ElementPtr& c : e->children()) n += c->has_class("jage-menu-row__box") ? 1 : 0;
        return n;
    };
    const auto marked = [&] { const ui::Element* e = f.doc.root().find("menu-item-fog"); return e != nullptr && e->has_class("jage-menu-row--checked"); };
    f.doc.menu().open(f.at("a"), rows());
    (void)f.doc.update(0.016f);
    JAGE_CHECK(boxes("menu-item-fog") == 1 && boxes("menu-item-last") == 0 && !marked());
    f.click("fog");
    JAGE_CHECK(f.doc.menu().is_open() && on && marked() && boxes("menu-item-fog") == 1);
    f.click("fog");
    JAGE_CHECK(f.doc.menu().is_open() && !on && !marked());
    f.click("last");
    JAGE_CHECK(!f.doc.menu().is_open() && f.ran == (std::vector<std::string>{"fog", "fog", "last"}));
}
