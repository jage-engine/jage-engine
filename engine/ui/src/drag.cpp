// Drag and drop: the payload, its ghost, the accepting target and the scrolling at a list's edge (manual 13, "Drag and drop").
#include "jage/ui/drag.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "jage/ui/document.hpp"
#include "jage/ui/layout.hpp"

namespace jage::ui {
namespace {
constexpr float kGhostX = 14, kGhostY = 10;

void place_at(Element& e, const Rect& r, bool sized) {
    e.set_inline_property("left", std::to_string(r.x) + "px");
    e.set_inline_property("top", std::to_string(r.y) + "px");
    if (!sized) return;
    e.set_inline_property("width", std::to_string(std::max(0.0f, r.width)) + "px");
    e.set_inline_property("height", std::to_string(std::max(0.0f, r.height)) + "px");
}
}  // namespace

void Drag::press(Element* hit, const PointerEvent& e) {
    source_ = nullptr;
    if (active_ || e.button != PointerButton::Left || e.touch) return;
    for (Element* p = hit; p != nullptr; p = p->parent()) {
        if (p->text_field() || p->type() == "Slider" || !p->enabled()) return;
        if (!p->on_drag_start) { if (p->on_pointer) return; continue; }
        source_ = p;
        press_x_ = e.x;
        press_y_ = e.y;
        return;
    }
}

void Drag::begin(DragData data, bool outside) {
    data_ = std::move(data);
    active_ = true;
    outside_ = outside;
    source_ = nullptr;
    rest_ = 0;
    doc_.hide_tooltip();
    if (outside) return;
    for (Document::PointerState& ps : doc_.pointers_) if (ps.pressed != nullptr) { ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; }
    doc_.set_hovered(nullptr);
}

void Drag::end() {
    active_ = outside_ = false;
    if (Element* old = std::exchange(target_, nullptr); old != nullptr && old->on_drag_leave) old->on_drag_leave(*old);
    target_ = under_ = source_ = refuser_ = nullptr;
    for (Element** own : {&ghost_, &marker_}) if (Element* e = std::exchange(*own, nullptr); e != nullptr && e->parent() != nullptr) (void)e->parent()->remove(e);
    data_ = DragData{};
    verb_.clear();
}

void Drag::cancel() { source_ = nullptr; if (active_) end(); }

void Drag::follow(const PointerEvent& e) {
    x_ = e.x;
    y_ = e.y;
    shift_ = e.shift;
    ctrl_ = e.ctrl;
    alt_ = e.alt;
    track();
    if (active_) show();
}

bool Drag::move(const PointerEvent& e) {
    if (active_) { if (!outside_) follow(e); return !outside_; }
    if (source_ == nullptr || std::fabs(e.x - press_x_) + std::fabs(e.y - press_y_) < kThreshold) return false;
    Element* source = std::exchange(source_, nullptr);
    DragData data;
    if (!source->on_drag_start(*source, data)) return false;
    begin(std::move(data), false);
    follow(e);
    return true;
}

// Drops on the accepting target; its handler may change the tree, so the drag is over before it runs.
bool Drag::finish() {
    Element* target = target_;
    const bool takes = target != nullptr && target->on_drop;
    DragData data = data_;
    DragEvent ev{data, x_, y_, shift_, ctrl_, alt_, rest_, true, place_, indent_, verb_};
    target_ = nullptr;
    end();
    if (takes) target->on_drop(*target, ev);
    return takes;
}

bool Drag::release(const PointerEvent& e) {
    if (e.button != PointerButton::Left) return active_ && !outside_;  // only the button that carries drops
    source_ = nullptr;
    if (!active_ || outside_) return false;
    follow(e);
    if (active_) (void)finish();
    return true;
}

bool Drag::hover(const DragData& data, const PointerEvent& e) {
    if (active_ && !outside_) return false;
    if (!active_) begin(data, true);
    follow(e);
    return active_ && target_ != nullptr;
}

bool Drag::drop(const DragData& data, const PointerEvent& e) { return hover(data, e) && finish(); }
void Drag::leave() { if (active_ && outside_) end(); }

void Drag::track() {
    Element* hit = x_ < 0 || y_ < 0 || x_ >= doc_.width_ || y_ >= doc_.height_ ? nullptr : pick(*doc_.root_, x_, y_);
    Element* under = hit;
    while (under != nullptr && !under->on_drag_over) under = under->parent();
    if (under != under_) { under_ = under; rest_ = 0; }
    Element* found = nullptr;
    refuser_ = nullptr;
    for (Element* p = under; p != nullptr && found == nullptr && refuser_ == nullptr; p = p->parent()) {
        if (!p->on_drag_over) continue;
        DragEvent ev{data_, x_, y_, shift_, ctrl_, alt_, rest_, false, DropPlace::Into, 0, {}};
        const std::uint64_t revision = doc_.tree_revision_;
        p->on_drag_over(*p, ev);
        if (doc_.tree_revision_ != revision) { under_ = nullptr; return; }
        if (ev.refused && !ev.accepted) { refuser_ = p; verb_ = std::move(ev.verb); }
        if (!ev.accepted) continue;
        found = p;
        place_ = ev.place;
        indent_ = ev.indent;
        verb_ = std::move(ev.verb);
    }
    if (found == nullptr && refuser_ == nullptr) verb_.clear();
    if (found == target_) return;
    Element* old = std::exchange(target_, found);
    if (old != nullptr && old->on_drag_leave) old->on_drag_leave(*old);
}

void Drag::show() {
    if (ghost_ == nullptr) {
        ghost_ = &doc_.root_->add(make_element("VisualElement"));
        ghost_->set_name("drag-ghost");
        ghost_->add_class("jage-drag-ghost");
        ghost_->set_picking(false);
        if (data_.dress) data_.dress(*ghost_);
        Element& text = ghost_->add(make_element("VisualElement"));
        text.add_class("jage-drag-ghost__text");
        for (const char* part : {"jage-drag-ghost__label", "jage-drag-ghost__verb"}) text.add(make_element("Label")).add_class(part);
        ghost_->visit([](Element& e) { e.set_picking(false); });
        text.child(0)->set_text(data_.label);
    }
    Element& text = *ghost_->child(ghost_->child_count() - 1);
    if (text.child(1)->text() != verb_) text.child(1)->set_text(verb_);
    text.child(1)->set_inline_property("display", verb_.empty() ? "none" : "flex");
    ghost_->toggle_class("jage-drag-ghost--refused", target_ == nullptr);
    place_at(*ghost_, Rect{x_ + kGhostX, y_ + kGhostY, 0, 0}, false);
    if (marker_ == nullptr) {
        marker_ = &doc_.root_->add(make_element("VisualElement"));
        marker_->set_name("drag-marker");
        marker_->add_class("jage-drag-marker");
        marker_->set_picking(false);
    }
    const Element* marked = target_ != nullptr ? target_ : refuser_;
    marker_->set_inline_property("display", marked != nullptr ? "flex" : "none");
    if (marked == nullptr) return;
    marker_->toggle_class("jage-drag-marker--line", target_ != nullptr && place_ != DropPlace::Into);
    marker_->toggle_class("jage-drag-marker--refused", target_ == nullptr);
    Rect r = marked->box().world;
    // a row half out of its list is marked as far as the list shows it
    float top = r.y, bottom = r.y + r.height;
    for (const Element* v = marked->parent(); v != nullptr; v = v->parent())
        if (v->type() == "ScrollView") { top = std::max(top, v->box().world.y); bottom = std::min(bottom, v->box().world.y + v->box().world.height); break; }
    if (target_ == nullptr || place_ == DropPlace::Into) place_at(*marker_, Rect{r.x, top, r.width, bottom - top}, true);
    else place_at(*marker_, Rect{r.x + indent_, (place_ == DropPlace::Before ? r.y : r.y + r.height) - 1, r.width - indent_, 2}, true);
}

bool Drag::tick(float dt) {
    if (!active_) return false;
    bool scrolled = false;
    rest_ += static_cast<double>(dt);
    Element* view = pick(*doc_.root_, x_, y_);
    while (view != nullptr && view->type() != "ScrollView") view = view->parent();
    if (view != nullptr && dt > 0) {
        const Rect r = view->box().world;
        const float edge = std::min(kScrollEdge, r.height / 4), up = r.y + edge - y_, down = y_ - (r.y + r.height - edge);
        const float before = view->box().scroll_y;
        if (edge > 0 && up > 0) doc_.scroll_view_by(*view, -kScrollSpeed * std::min(1.0f, up / edge) * dt);
        else if (edge > 0 && down > 0) doc_.scroll_view_by(*view, kScrollSpeed * std::min(1.0f, down / edge) * dt);
        if (view->box().scroll_y != before) { scrolled = true; rest_ = 0; }
    }
    track();
    if (active_) show();
    return scrolled;
}

void Drag::forget(const Element* subtree) {
    const auto inside = [&](const Element* e) { for (; e != nullptr; e = e->parent()) if (e == subtree) return true; return false; };
    for (Element** own : {&source_, &target_, &refuser_, &under_, &ghost_, &marker_}) if (inside(*own)) *own = nullptr;
}

}  // namespace jage::ui
