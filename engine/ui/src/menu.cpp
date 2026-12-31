#include "jage/ui/menu.hpp"

#include <algorithm>
#include <cmath>

#include "check_mark.hpp"
#include "jage/core/json.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/markup.hpp"

namespace jage::ui {
namespace {
constexpr float kRest = 0.2f;        // seconds the pointer rests on a row before its submenu opens or the open one closes
constexpr float kDragStart = 4;      // points a press moves before its release counts as a choice
constexpr float kMargin = 4;         // between a menu and the window's edge
constexpr float kOverlap = 3;        // a submenu over its parent's border
constexpr float kPointerGap = 2;     // a context menu starts beside the pointer, not under it

Element& add(Element& parent, std::string_view type, std::string_view classes, std::string_view text = {}) {
    Element& e = parent.add(make_element(type));
    e.set_attribute("class", classes);
    if (!text.empty()) e.set_text(text);
    return e;
}
void set_length(Element& e, std::string_view property, float v) { e.set_inline_property(property, core::json::shortest_number(v) + "px"); }
bool selectable(const MenuItem& m) { return !m.separator && m.enabled; }

void paint_check(Element& e, DrawList& out, const Rect& r) {
    detail::draw_sign(out, r, detail::kTick, 0.12f, e.style().color);
}
void paint_arrow(Element& e, DrawList& out, const Rect& r) {
    const float s = std::min(r.width, r.height), x = r.x + (r.width - s) / 2, y = r.y + (r.height - s) / 2;
    const float points[] = {x + s * 0.38f, y + s * 0.22f, x + s * 0.66f, y + s * 0.50f, x + s * 0.38f, y + s * 0.78f};
    out.polyline(points, std::max(1.0f, s * 0.11f), e.style().color);
}
}  // namespace

void Menu::open(const Rect& anchor, std::vector<MenuItem> items) { bar_.clear(); bar_at_ = kNone; show(anchor, false, std::move(items)); }
void Menu::open_at(float x, float y, std::vector<MenuItem> items) {
    bar_.clear();
    bar_at_ = kNone;
    show(Rect{x, y, 0, 0}, true, std::move(items));
    press_x_ = x;
    press_y_ = y;
}

void Menu::open_bar(std::vector<MenuBarEntry> bar, std::size_t index) {
    if (index >= bar.size()) return;
    close();
    const Element* anchor = doc_.root().find(bar[index].element);
    if (anchor == nullptr) return;
    const Rect at = anchor->box().world;
    std::vector<MenuItem> items = bar[index].items ? bar[index].items() : std::vector<MenuItem>{};
    bar_ = std::move(bar);
    bar_at_ = index;
    show(at, false, std::move(items));
    mark_bar(true);
}

void Menu::show(const Rect& anchor, bool point, std::vector<MenuItem> items) {
    std::vector<MenuBarEntry> bar = std::move(bar_);
    const std::size_t at = bar_at_;
    close();
    bar_ = std::move(bar);
    bar_at_ = at;
    doc_.focus(nullptr);  // a field being typed into takes its text before a row acts on it
    items_ = std::move(items);
    anchor_ = anchor;
    point_ = point;
    press_x_ = anchor.x;
    press_y_ = anchor.y;
    width_ = doc_.width();
    height_ = doc_.height();
    layer_ = &add(doc_.root(), "VisualElement", "jage-menu-layer");
    layer_->set_name("menu-layer");
    layer_->set_picking(true);
    layer_->on_pointer = [this](Element&, const PointerEventRef& e) { pointer(e); };
    push_level(items_);
}

void Menu::push_level(const std::vector<MenuItem>& items) {
    Level level;
    level.items = &items;
    level.panel = &add(*layer_, "VisualElement", "jage-menu-panel");
    Element& list = add(*level.panel, "ScrollView", "jage-menu-panel__list");
    for (const MenuItem& m : items) {
        if (m.separator) { (void)add(list, "VisualElement", "jage-menu-line"); continue; }
        Element& row = add(list, "VisualElement", "jage-menu-row");
        row.set_name("menu-item-" + (m.name.empty() ? m.text : m.name));
        row.set_picking(true);
        if (!m.tooltip.empty()) row.set_attribute("tooltip", m.tooltip);
        Element& check = add(row, "VisualElement", m.check ? "jage-menu-row__check jage-menu-row__box" : "jage-menu-row__check");
        if (m.checked) { row.add_class("jage-menu-row--checked"); check.on_paint = paint_check; }
        (void)add(row, "Label", "jage-menu-row__text", m.text);
        (void)add(row, "Label", "jage-menu-row__shortcut", m.shortcut);
        Element& arrow = add(row, "VisualElement", "jage-menu-row__arrow");
        if (!m.items.empty()) arrow.on_paint = paint_arrow;
        row.set_enabled(m.enabled);
    }
    levels_.push_back(level);
}

void Menu::pop_levels(std::size_t keep) {
    while (levels_.size() > keep && layer_ != nullptr) {
        Element* panel = levels_.back().panel;
        levels_.pop_back();
        gone_.push_back(layer_->remove(panel));
    }
    if (!levels_.empty()) levels_.back().opened = kNone;
    pending_ = false;
}

void Menu::close() {
    if (layer_ == nullptr) return;
    mark_bar(false);
    Element* layer = layer_;
    dropped();
    gone_.push_back(doc_.root().remove(layer));
}

void Menu::dropped() noexcept {
    layer_ = nullptr;
    levels_.clear();
    bar_.clear();
    bar_at_ = kNone;
    pending_ = dragged_ = false;
}

void Menu::refill(std::vector<MenuItem> items) {
    if (layer_ == nullptr) return;
    std::vector<std::string> opened;
    const auto label = [](const MenuItem& m) { return m.name.empty() ? m.text : m.name; };
    for (const Level& l : levels_) if (l.opened != kNone) opened.push_back(label((*l.items)[l.opened]));
    const MenuItem* was = lit();
    const std::string lit_name = was != nullptr ? label(*was) : std::string();
    pop_levels(0);
    items_ = std::move(items);
    push_level(items_);
    const auto find = [&](const std::string& name) {
        const std::vector<MenuItem>& in = *levels_.back().items;
        for (std::size_t i = 0; i < in.size(); ++i) if (!in[i].separator && label(in[i]) == name) return i;
        return kNone;
    };
    for (const std::string& name : opened) {
        const std::size_t i = find(name);
        if (i == kNone || (*levels_.back().items)[i].items.empty()) break;
        open_submenu(levels_.size() - 1, i, false);
    }
    if (const std::size_t i = lit_name.empty() ? kNone : find(lit_name); i != kNone && selectable((*levels_.back().items)[i])) light(levels_.size() - 1, i);
}

const MenuItem* Menu::lit() const noexcept {
    for (std::size_t i = levels_.size(); i-- > 0;)
        if (levels_[i].lit != kNone) return &(*levels_[i].items)[levels_[i].lit];
    return nullptr;
}

Element* Menu::row_element(std::size_t level, std::size_t row) const {
    Element* list = level < levels_.size() ? levels_[level].panel->child(0) : nullptr;
    return list != nullptr ? list->content_container().child(row) : nullptr;
}

void Menu::light(std::size_t level, std::size_t row) {
    Level& l = levels_[level];
    if (l.lit == row) return;
    if (Element* e = row_element(level, l.lit)) e->remove_class("jage-menu-row--lit");
    l.lit = row;
    if (Element* e = row_element(level, row)) e->add_class("jage-menu-row--lit");
}

void Menu::open_submenu(std::size_t level, std::size_t row, bool light_first) {
    pop_levels(level + 1);
    light(level, row);
    levels_[level].opened = row;
    push_level((*levels_[level].items)[row].items);
    if (light_first) edge(false);
}

bool Menu::open_item(std::string_view name) {
    if (layer_ == nullptr) return false;
    const std::vector<MenuItem>& items = *levels_.back().items;
    for (std::size_t i = 0; i < items.size(); ++i)
        if (selectable(items[i]) && !items[i].items.empty() && (items[i].name.empty() ? items[i].text : items[i].name) == name) { open_submenu(levels_.size() - 1, i, false); return true; }
    return false;
}

void Menu::choose(std::size_t level, std::size_t row) {
    const MenuItem& m = (*levels_[level].items)[row];
    if (!selectable(m)) return;
    if (!m.items.empty()) { open_submenu(level, row, false); return; }
    const std::function<void()> run = m.run;
    if (!m.stays) close();
    if (run) run();
}

void Menu::step(int by) {
    Level& l = levels_.back();
    const std::size_t n = l.items->size();
    if (n == 0) return;
    std::size_t at = l.lit != kNone ? l.lit : by > 0 ? n - 1 : 0;
    for (std::size_t tries = 0; tries < n; ++tries) {
        at = by > 0 ? (at + 1) % n : (at + n - 1) % n;
        if (selectable((*l.items)[at])) { light(levels_.size() - 1, at); reveal(levels_.size() - 1); return; }
    }
}

void Menu::edge(bool last) {
    light(levels_.size() - 1, kNone);
    step(last ? -1 : 1);
}

void Menu::side(int by) {
    if (bar_.empty() || bar_at_ == kNone) return;
    const std::size_t n = bar_.size(), next = (bar_at_ + (by > 0 ? 1 : n - 1)) % n;
    std::vector<MenuBarEntry> bar = bar_;
    open_bar(std::move(bar), next);
    if (layer_ != nullptr) edge(false);
}

bool Menu::key_down(const KeyEvent& e) {
    if (layer_ == nullptr) return false;
    if (e.ctrl || e.super || e.alt) { close(); return false; }  // a chord is a shortcut
    pending_ = false;
    const std::size_t top = levels_.size() - 1;
    const Level& l = levels_.back();
    const MenuItem* m = l.lit != kNone ? &(*l.items)[l.lit] : nullptr;
    switch (e.key) {
        case Key::Down: step(1); break;
        case Key::Up: step(-1); break;
        case Key::Home: case Key::PageUp: edge(false); break;
        case Key::End: case Key::PageDown: edge(true); break;
        case Key::Right: if (m != nullptr && !m->items.empty()) open_submenu(top, l.lit, true); else side(1); break;
        case Key::Left: if (top > 0) pop_levels(top); else side(-1); break;
        case Key::Escape: if (top > 0) pop_levels(top); else close(); break;
        case Key::Enter: case Key::Space:
            if (e.repeat || m == nullptr) break;
            if (!m->items.empty()) open_submenu(top, l.lit, true); else choose(top, l.lit);
            break;
        default: break;
    }
    return true;
}

bool Menu::hit(float x, float y, std::size_t& level, std::size_t& row) const {
    for (std::size_t i = levels_.size(); i-- > 0;) {
        const Element* list = levels_[i].panel->child(0);
        if (!levels_[i].placed || list == nullptr || !levels_[i].panel->box().world.contains(x, y)) continue;
        level = i;
        row = kNone;
        if (list->box().world.contains(x, y))
            for (std::size_t r = 0; r < levels_[i].items->size() && row == kNone; ++r)
                if (const Element* e = row_element(i, r); e != nullptr && e->box().world.contains(x, y)) row = r;
        return true;
    }
    return false;
}

std::size_t Menu::bar_hit(float x, float y) const {
    for (std::size_t i = 0; i < bar_.size(); ++i)
        if (const Element* e = doc_.root().find(bar_[i].element); e != nullptr && e->box().world.contains(x, y)) return i;
    return kNone;
}

void Menu::mark_bar(bool on) {
    if (bar_at_ >= bar_.size()) return;
    if (Element* e = doc_.root().find(bar_[bar_at_].element)) e->toggle_class("jage-menu--open", on);
}

void Menu::pointer(const PointerEventRef& e) {
    if (layer_ == nullptr) return;
    std::size_t level = 0, row = kNone;
    const bool inside = hit(e.x, e.y, level, row);
    if (e.kind == "move") {
        if (std::fabs(e.x - press_x_) + std::fabs(e.y - press_y_) > kDragStart) dragged_ = true;
        if (!inside) {
            if (const std::size_t other = bar_hit(e.x, e.y); other != kNone && other != bar_at_) {
                std::vector<MenuBarEntry> bar = bar_;
                const bool dragged = dragged_;
                open_bar(std::move(bar), other);
                dragged_ = dragged;
                return;
            }
            if (levels_.back().opened == kNone) light(levels_.size() - 1, kNone);
            pending_ = false;
            return;
        }
        // the way to a submenu keeps it open: the rows it was opened from stay lit
        for (std::size_t i = 0; i < level; ++i) light(i, levels_[i].opened);
        if (level + 1 < levels_.size() && levels_.back().opened == kNone) light(levels_.size() - 1, kNone);
        const bool live = row != kNone && selectable((*levels_[level].items)[row]);
        const std::size_t before = levels_[level].lit;
        light(level, live ? row : levels_[level].opened);
        if (levels_[level].opened != kNone && levels_[level].lit == levels_[level].opened) { pending_ = false; return; }
        if (!live) { pending_ = false; return; }
        const bool opens = !(*levels_[level].items)[row].items.empty(), closes = levels_[level].opened != kNone;
        if (!opens && !closes) pending_ = false;
        else if (!pending_ || before != levels_[level].lit) { pending_ = true; pending_left_ = kRest; }
    } else if (e.kind == "down") {
        dragged_ = true;
        press_x_ = e.x;
        press_y_ = e.y;
        if (inside) return;
        const std::size_t other = bar_hit(e.x, e.y);
        if (other == kNone || other == bar_at_) { close(); return; }
        std::vector<MenuBarEntry> bar = bar_;
        open_bar(std::move(bar), other);
    } else if (e.kind == "up") {
        const bool chooses = dragged_;
        dragged_ = false;
        if (chooses && inside && row != kNone) choose(level, row);
    }
}

bool Menu::tick(float dt) {
    gone_.clear();
    if (layer_ == nullptr) return false;
    if (doc_.width() != width_ || doc_.height() != height_) { close(); return true; }
    if (!pending_) return false;
    pending_left_ -= dt;
    if (pending_left_ > 0) return false;
    pending_ = false;
    // the pointer rests on a row of the deepest menu, or of one whose submenu belongs to another row
    for (std::size_t i = 0; i < levels_.size(); ++i) {
        const std::size_t lit = levels_[i].lit;
        if (lit == kNone || lit == levels_[i].opened) continue;
        if (!(*levels_[i].items)[lit].items.empty()) open_submenu(i, lit, false); else pop_levels(i + 1);
        return true;
    }
    return false;
}

bool Menu::place() {
    if (layer_ == nullptr) return false;
    bool moved = false;
    const Rect safe = doc_.safe_rect();
    const float left = safe.x + kMargin, top = safe.y + kMargin, right = safe.x + safe.width - kMargin, bottom = safe.y + safe.height - kMargin;
    for (std::size_t i = 0; i < levels_.size(); ++i) {
        Level& l = levels_[i];
        if (l.placed) continue;
        if (moved) break;  // beside its parent once that one is laid out in its place
        l.placed = moved = true;
        const Rect size = l.panel->box().world;
        const float w = std::ceil(std::min(size.width, right - left));
        float h = std::ceil(size.height), x = 0, y = 0;
        if (i > 0) {
            const Element* row = row_element(i - 1, levels_[i - 1].opened);
            const Rect from = row != nullptr ? row->box().world : Rect{}, parent = levels_[i - 1].panel->box().world;
            h = std::min(h, bottom - top);
            x = parent.x + parent.width - kOverlap;
            if (x + w > right && parent.x + kOverlap - w >= left) x = parent.x + kOverlap - w;
            y = from.y - l.panel->style().padding[0] - l.panel->style().border_width[0];
        } else if (point_) {
            h = std::min(h, bottom - top);
            x = anchor_.x + kPointerGap;
            y = anchor_.y + kPointerGap;
            if (x + w > right && anchor_.x - kPointerGap - w >= left) x = anchor_.x - kPointerGap - w;
            if (y + h > bottom && anchor_.y - kPointerGap - h >= top) y = anchor_.y - kPointerGap - h;
        } else {
            const float below = bottom - (anchor_.y + anchor_.height), above = anchor_.y - top;
            const bool up = h > below && above > below;
            h = std::min(h, std::max(up ? above : below, 0.0f));
            x = anchor_.x;
            y = up ? anchor_.y - h : anchor_.y + anchor_.height;
        }
        set_length(*l.panel, "left", std::clamp(x, left, std::max(left, right - w)));
        set_length(*l.panel, "top", std::clamp(y, top, std::max(top, bottom - h)));
        set_length(*l.panel, "width", w);
        set_length(*l.panel, "height", h);
        l.panel->add_class("jage-menu-panel--placed");
    }
    return moved;
}

void Menu::reveal(std::size_t level) {
    const Element* row = row_element(level, levels_[level].lit);
    if (row == nullptr || !levels_[level].placed) return;
    Element& list = *levels_[level].panel->child(0);
    const Rect r = row->box().world, v = list.box().world;
    if (r.y < v.y) doc_.scroll_view_by(list, r.y - v.y);
    else if (r.y + r.height > v.y + v.height) doc_.scroll_view_by(list, r.y + r.height - v.y - v.height);
}

}  // namespace jage::ui
