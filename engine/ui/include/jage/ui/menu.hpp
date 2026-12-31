#pragma once
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ui/element.hpp"

// The menu of a document: rows with a check mark, a shortcut and submenus over everything else, under an anchor, at a point or from a menu bar (manual 13, "Menus").
namespace jage::ui {

class Document;
struct KeyEvent;

struct MenuItem {
    std::string name;      // the row's element is "menu-item-<name>"; empty: the text
    std::string text;
    std::string shortcut;  // shown at the right
    std::string tooltip;   // why the row is grey, or more about it
    bool separator = false;
    bool enabled = true;
    bool checked = false;
    bool check = false;           // a switch: its box shows also while it is off
    bool stays = false;           // choosing it leaves the menu open, and `run` gives the menu its new rows (Menu::refill)
    std::vector<MenuItem> items;  // a submenu
    std::function<void()> run;    // runs after the menu closed, but for a row that stays
    [[nodiscard]] static MenuItem line() { MenuItem m; m.separator = true; return m; }
};

// One entry of a menu bar: the element the menu opens under (by name, class jage-menu--open while open) and its rows, asked for at each opening.
struct MenuBarEntry {
    std::string element;
    std::function<std::vector<MenuItem>()> items;
};

class Menu {
public:
    explicit Menu(Document& doc) : doc_(doc) {}
    Menu(const Menu&) = delete;
    Menu& operator=(const Menu&) = delete;
    // Under `anchor`, above it when only that side has the room.
    void open(const Rect& anchor, std::vector<MenuItem> items);
    // At the pointer: a context menu.
    void open_at(float x, float y, std::vector<MenuItem> items);
    // The menu of one entry; the pointer over another entry, Left and Right open that one's.
    void open_bar(std::vector<MenuBarEntry> bar, std::size_t index);
    void refill(std::vector<MenuItem> items);  // other rows in the open menu; the lit row and the open submenus stay by name
    void close();
    [[nodiscard]] bool is_open() const noexcept { return layer_ != nullptr; }
    [[nodiscard]] const Element* layer() const noexcept JAGE_LIFETIMEBOUND { return layer_; }  // the overlay that holds the open menus
    bool open_item(std::string_view name);  // opens the submenu of a row of the deepest menu
    [[nodiscard]] std::string_view bar_element() const noexcept JAGE_LIFETIMEBOUND { return bar_at_ < bar_.size() ? std::string_view(bar_[bar_at_].element) : std::string_view(); }  // the open entry of a bar
    [[nodiscard]] const MenuItem* lit() const noexcept JAGE_LIFETIMEBOUND;  // the highlighted row of the deepest menu, null for none
    // The press that opened a menu goes on here from the element that took it, so a drag to a row and its release choose that row.
    void pointer(const PointerEventRef& e);
    // The document's calls.
    bool key_down(const KeyEvent& e);  // true when the menu took the key
    bool tick(float dt);               // a submenu the pointer rests on opens; true when one did
    bool place();                      // true when a menu that just opened took its size and place: lay out again
    [[nodiscard]] double wait() const noexcept { return pending_ ? static_cast<double>(pending_left_) : 1e9; }  // seconds until tick has work
    void dropped() noexcept;           // the layer leaves the tree without close()

private:
    struct Level {
        Element* panel = nullptr;
        const std::vector<MenuItem>* items = nullptr;
        std::size_t lit = kNone, opened = kNone;  // the highlighted row, the row whose submenu is the next level
        bool placed = false;
    };
    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    void show(const Rect& anchor, bool point, std::vector<MenuItem> items);
    void push_level(const std::vector<MenuItem>& items);
    void pop_levels(std::size_t keep);  // closes every menu deeper than the first `keep`
    void light(std::size_t level, std::size_t row);
    void step(int by);                  // the next row a key can light
    void edge(bool last);
    void open_submenu(std::size_t level, std::size_t row, bool light_first);
    void choose(std::size_t level, std::size_t row);
    void side(int by);                  // the bar's entry beside the open one
    void reveal(std::size_t level);     // scrolls the highlighted row into view
    [[nodiscard]] Element* row_element(std::size_t level, std::size_t row) const;
    [[nodiscard]] bool hit(float x, float y, std::size_t& level, std::size_t& row) const;  // false outside every menu
    [[nodiscard]] std::size_t bar_hit(float x, float y) const;
    void mark_bar(bool on);
    Document& doc_;
    Element* layer_ = nullptr;
    std::vector<ElementPtr> gone_;  // closed layers until the next tick: a close may run inside one of their callbacks
    std::vector<MenuItem> items_;
    std::vector<Level> levels_;
    std::vector<MenuBarEntry> bar_;
    std::size_t bar_at_ = kNone;
    Rect anchor_;
    bool point_ = false;
    bool dragged_ = false;          // the pointer moved since the press: its release may choose a row
    float press_x_ = 0, press_y_ = 0;
    float width_ = 0, height_ = 0;  // the document's size the menu opened in
    bool pending_ = false;          // the lit row's submenu opens, or the open one closes, when the rest ends
    float pending_left_ = 0;
};

}  // namespace jage::ui
