#include "jage/ui/timeline.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"

namespace jage::ui {
namespace {
using Time = Timeline::Time;
constexpr float height = 24;
constexpr std::size_t labels = 5;
float indent(const Rect& r) { return std::min(r.width * 0.40f, 160.0f); }
float extent(const Rect& r) { return std::max(1.0f, r.width - indent(r) - 8); }
Time plus(Time a, Time b) { return b > 0 && a > INT64_MAX - b ? INT64_MAX : a + b; }
Time minus(Time a, Time b) { return b > 0 && a < INT64_MIN + b ? INT64_MIN : a - b; }
Element& child(Element& parent, std::string_view type, std::string_view name, std::string_view style) {
    auto& el = parent.add(std::make_unique<Element>(type));
    el.set_name(name);
    el.set_inline_style(style);
    return el;
}

std::string_view trimmed(std::string_view s) {
    const auto first = s.find_first_not_of(" \t");
    return first == std::string_view::npos ? std::string_view{} : s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

Color token(const Element& e, std::string_view name) {
    Color found = Color::transparent();
    const auto& vars = e.style().variables;
    for (int depth = 0; vars && depth < 4; ++depth) {
        const auto it = vars->find(name);
        if (it == vars->end()) break;
        const std::string_view value = it->second;
        if (!value.starts_with("var(") || !value.ends_with(")")) {
            if (Color parsed; parse_color(value, parsed)) found = parsed;
            break;
        }
        name = trimmed(value.substr(4, value.size() - 5));
    }
    return found;
}

struct Palette {
    Color grid, clip, clip_fill, key, marker, marker_faint, selected, selected_fill, playhead, box;
    explicit Palette(const Element& e)
        : grid(token(e, "--jage-timeline-grid")), clip(token(e, "--jage-timeline-clip")),
          clip_fill(token(e, "--jage-timeline-clip-fill")), key(token(e, "--jage-timeline-key")),
          marker(token(e, "--jage-timeline-marker")), marker_faint(token(e, "--jage-timeline-marker-faint")),
          selected(token(e, "--jage-timeline-selected")), selected_fill(token(e, "--jage-timeline-selected-fill")),
          playhead(token(e, "--jage-timeline-playhead")), box(token(e, "--jage-timeline-box")) {}
};

// The smallest 1, 2 or 5 times a power of ten that splits the span into at most four steps.
Time tick_step(Time span) {
    for (Time decade = 1;; decade *= 10) {
        for (const Time m : {1, 2, 5})
            if (span / (decade * m) <= 4) return decade * m;
        if (decade > INT64_MAX / 100) return decade * 10;
    }
}
Time first_step(Time from, Time step) { return from % step == 0 ? from : plus(from / step * step, step); }
}  // namespace

Time Timeline::span() const noexcept {
    const Time whole = std::max<Time>(duration, 0);
    if (span_ <= 0 || span_ >= whole) return std::max<Time>(whole, 1);
    return std::max(span_, std::min(finest, whole));
}

Time Timeline::start() const noexcept {
    const Time whole = std::max<Time>(duration, 0), shown = span();
    return shown >= whole ? 0 : std::clamp<Time>(start_, 0, whole - shown);
}

void Timeline::show(Time first, Time length) {
    start_ = first;
    span_ = length;
    span_ = this->span() >= duration ? 0 : this->span();
    start_ = this->start();
}

void Timeline::zoom(double factor, Time anchor) {
    if (!(factor > 0) || !std::isfinite(factor)) return;
    const Time from = start(), shown = span(), held = std::clamp(anchor, from, plus(from, shown));
    const double place = static_cast<double>(held - from) / static_cast<double>(shown);
    span_ = std::max<Time>(1, core::saturate_cast<Time>(std::round(static_cast<double>(shown) / factor)));
    const Time next = span();
    show(minus(held, core::saturate_cast<Time>(std::round(place * static_cast<double>(next)))), next);
}

void Timeline::scroll(Time by) {
    const Time from = start();
    show(from + std::clamp<Time>(by, -from, std::max<Time>(duration, 0) - from), span());
}

float Timeline::x(const Rect& r, Time at) const {
    const double offset = static_cast<double>(at) - static_cast<double>(start());
    return r.x + indent(r) + extent(r) * static_cast<float>(offset / static_cast<double>(span()));
}

Time Timeline::time_at(const Rect& r, float px) const {
    const double fraction = std::clamp(static_cast<double>(px - r.x - indent(r)) / static_cast<double>(extent(r)), 0.0, 1.0);
    return std::min(duration, plus(start(), core::saturate_cast<Time>(std::round(fraction * static_cast<double>(span())))));
}

Time Timeline::pixels(const Rect& r, float px) const {
    return core::saturate_cast<Time>(std::ceil(static_cast<double>(px) * static_cast<double>(span()) / static_cast<double>(extent(r))));
}

const std::vector<TimelineItem>& Timeline::items_of(std::size_t row) const { return row == ruler ? markers : rows[row].items; }

std::pair<std::size_t, std::size_t> Timeline::visible(std::size_t row, Time from, Time to) const {
    const auto& items = items_of(row);
    auto [found, fresh] = reach_.try_emplace(row);
    auto& reach = found->second;
    if (fresh) {
        reach.ends.reserve(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) {
            reach.sorted = reach.sorted && (i == 0 || items[i - 1].start <= items[i].start);
            reach.ends.push_back(i == 0 ? items[i].end : std::max(reach.ends.back(), items[i].end));
        }
    }
    if (!reach.sorted || reach.ends.size() != items.size()) return {0, items.size()};
    const auto lo = static_cast<std::size_t>(std::ranges::partition_point(reach.ends, [from](Time end) { return end < from; }) - reach.ends.begin());
    const auto hi = static_cast<std::size_t>(std::ranges::partition_point(items, [to](const TimelineItem& item) { return item.start <= to; }) - items.begin());
    return {lo, std::max(lo, hi)};
}

void Timeline::ticks(Element& head, const Rect& r) const {
    const Time from = start(), shown = span(), step = tick_step(shown), first = first_step(from, step);
    constexpr float kLabel = 46;  // the least a label keeps from the next
    float free = -kLabel;
    for (std::size_t i = 0; i < head.child_count() && i < labels; ++i) {
        Element& label = *head.child(i);
        const Time at = plus(first, step * static_cast<Time>(i));
        const float u = indent(r) + extent(r) * static_cast<float>(static_cast<double>(at - from) / static_cast<double>(shown));
        const float left = u + kLabel > r.width ? u - 42 : u + 2;
        const bool inside = at <= plus(from, shown) && left >= free;
        label.set_inline_property("display", inside ? "flex" : "none");
        if (!inside) continue;
        free = left + kLabel;
        label.set_text(format ? format(at) : std::to_string(at));
        label.set_inline_property("left", std::to_string(left) + "px");
    }
}

void Timeline::build(Element& parent, const std::string& id) {
    active_ = false;
    duration = std::max<Time>(0, duration);
    id_ = id;
    reach_.clear();
    const auto bind = [this](Element& el, std::size_t row) {
        el.set_picking(true);
        el.on_paint = [this, row](Element& e, DrawList& out, const Rect&) { paint(row, e, out, e.box().world); };
        el.on_pointer = [this, row](Element& e, const PointerEventRef& ev) { pointer(row, e, ev); };
        el.on_pointer_bubble = [this, row](Element& e, PointerEventRef& ev) {
            if (ev.kind == "wheel" && wheel(row, e, ev)) ev.prevented = ev.stopped = true;
        };
    };
    auto& head = child(parent, "VisualElement", id + "-ruler", "height:24px;flex-shrink:0;overflow:hidden;");
    head.add_class("jage-timeline-ruler");
    bind(head, ruler);
    for (std::size_t i = 0; i < labels; ++i) child(head, "Label", "", "position:absolute;top:0px;").set_picking(false);
    ticks(head, head.box().rect);
    head.on_geometry_changed = [this](Element& e, const Rect&, const Rect& r) { ticks(e, r); };
    auto& list = child(parent, "ListView", id + "-rows", "flex-grow:1;flex-basis:0px;min-height:0px;overflow:scroll;");
    list.add_class("jage-timeline-rows");
    list.set_focusable(true);
    list.on_key = [this](Element& e, KeyboardEvent& ev) { key(e, ev); };
    list.on_bind_row = [this, id, bind](Element& row, std::size_t index) {
        if (index >= rows.size()) return;
        row.set_name(id + "-row-" + std::to_string(index));
        row.set_text(rows[index].name);
        row.set_attribute("tooltip", rows[index].name);
        row.toggle_class("jage-timeline-active", index == focus);
        bind(row, index);
    };
    list.configure_list(rows.size(), height);
}

Timeline::Time Timeline::target() const {
    if (drag_.op != Op::Move) return to_;
    const auto& item = items_of(drag_.row)[drag_.item];
    const auto delta = std::clamp(to_ - from_, -item.start, std::max(-item.start, duration - item.end));
    return item.start + delta;
}

void Timeline::paint(std::size_t row, const Element& el, DrawList& out, const Rect& r) const {
    if (row != ruler && row >= rows.size()) return;
    const Palette ink(el);
    const float top = r.y, bottom = r.y + r.height, mid = (top + bottom) / 2;
    const float lane = r.x + indent(r), lane_end = lane + extent(r);
    const Time from = start(), shown = span(), until = plus(from, shown), pad = pixels(r, 6);
    out.push_clip(r);
    out.line(r.x, bottom - 1, r.x + r.width, bottom - 1, 1, ink.grid);
    out.push_clip({lane - 6, top, r.x + r.width - lane + 6, r.height});
    const Time step = tick_step(shown), minor = std::max<Time>(1, step / 5);
    for (Time t = first_step(from, minor); t <= until; t = plus(t, minor)) {
        const bool major = t % step == 0;
        const float u = x(r, t);
        if (row == ruler || major) out.line(u, major ? top : bottom - 5, u, bottom, 1, ink.grid);
        if (t > INT64_MAX - minor) break;
    }
    const auto [first_marker, past_marker] = visible(ruler, minus(from, pad), plus(until, pad));
    for (std::size_t i = first_marker; i < past_marker; ++i) {
        const float pos = x(r, markers[i].start);
        out.line(pos, top, pos, bottom, 1, row == ruler ? ink.marker : ink.marker_faint);
    }
    const auto& items = items_of(row);
    const auto [lo, hi] = visible(row, minus(from, pad), plus(until, pad));
    examined_ = past_marker - first_marker + (hi - lo);
    const bool dragged_here = active_ && moved_ && drag_.row == row && drag_.item < items.size();
    float last_px = -1;
    bool last_picked = false, any = false;
    const auto draw = [&](std::size_t i, bool dragged) {
        const auto& item = items[i];
        Time a = item.start, b = item.end;
        if (dragged) {
            if (drag_.op == Op::Move) { a = target(); b += a - item.start; }
            if (drag_.op == Op::TrimStart) a = std::min(b, to_);
            if (drag_.op == Op::TrimEnd) b = std::max(a, to_);
        }
        const bool picked = selected.contains({row, i});
        const float left = x(r, a);
        if (item.start == item.end) {
            if (!dragged && any && picked == last_picked && std::floor(left) == last_px) return;
            any = true;
            last_px = std::floor(left);
            last_picked = picked;
            const float y = row == ruler ? bottom - 5 : mid;
            const float diamond[]{left, y - 5, left + 5, y, left, y + 5, left - 5, y};
            out.polygon(diamond, picked ? ink.selected : ink.key);
            return;
        }
        const float l = std::max(left, lane - 8), right = std::min(x(r, b), lane_end + 8);
        out.rect({l, top + 3, std::max(1.0f, right - l), r.height - 6}, picked ? ink.selected_fill : ink.clip_fill);
        for (float u : {left, x(r, b)})
            if (u >= lane - 8 && u <= lane_end + 8) out.line(u, top + 3, u, bottom - 3, 2, picked ? ink.selected : ink.clip);
    };
    for (std::size_t i = lo; i < hi; ++i)
        if (!dragged_here || i != drag_.item) draw(i, false);
    if (dragged_here) draw(drag_.item, true);
    if (active_ && drag_.op == Op::Box && row >= std::min(drag_.row, last_) && row <= std::max(drag_.row, last_))
        out.rect({x(r, std::min(from_, to_)), top, std::abs(x(r, from_) - x(r, to_)), r.height}, ink.box);
    out.line(x(r, playhead), top, x(r, playhead), bottom, 2, ink.playhead);
    out.pop_clip();
    out.pop_clip();
}

void Timeline::moved_view(Element& el) {
    if (auto* doc = el.document())
        if (auto* head = doc->root().find(id_ + "-ruler")) ticks(*head, head->box().rect);
    el.mark_paint_dirty();
    if (viewed) viewed();
}

bool Timeline::wheel(std::size_t row, Element& el, const PointerEventRef& ev) {
    if (active_ || (row != ruler && row >= rows.size())) return false;
    const auto r = el.box().world;
    const Time was_start = start(), was_span = span();
    const float across = ev.wheel_x != 0 ? ev.wheel_x : ev.shift ? ev.wheel_y : 0.0f;
    if (ev.ctrl || (row == ruler && across == 0)) {
        if (ev.wheel_y == 0) return false;
        zoom(std::pow(1.25, static_cast<double>(ev.wheel_y) / static_cast<double>(kWheelUnitsPerNotch)), time_at(r, ev.x));
    } else if (across != 0 && (ev.shift || std::abs(ev.wheel_x) > std::abs(ev.wheel_y))) {
        scroll(core::saturate_cast<Time>(std::round(-static_cast<double>(across) * static_cast<double>(span()) / static_cast<double>(extent(r)))));
    } else {
        return false;
    }
    if (start() != was_start || span() != was_span) moved_view(el);
    return true;
}

void Timeline::key(Element& el, KeyboardEvent& ev) {
    if (!ev.down || ev.prevented || ev.alt || active_) return;
    const bool command = ev.ctrl || ev.super;
    const Time from = start(), shown = span();
    if (ev.key == Key::Left || ev.key == Key::Right) {
        const bool forward = ev.key == Key::Right;
        if (command) zoom(forward ? 2.0 : 0.5, playhead >= from && playhead <= plus(from, shown) ? playhead : from + shown / 2);
        else scroll((forward ? 1 : -1) * (ev.shift ? shown : std::max<Time>(1, shown / 10)));
    } else if (ev.key == Key::F && !command && !ev.shift) {
        show(0, 0);
    } else {
        return;
    }
    ev.prevented = true;
    if (start() != from || span() != shown) moved_view(el);
}

void Timeline::pointer(std::size_t row, Element& el, const PointerEventRef& ev) {
    if (ev.kind == "cancel") { active_ = false; el.mark_paint_dirty(); return; }
    if (row != ruler && row >= rows.size()) return;
    const auto r = el.box().world;
    const auto at = time_at(r, ev.x);
    const auto& items = items_of(row);
    const auto near = [&](const TimelineItem& item) { return ev.x >= x(r, item.start) - 5 && ev.x <= x(r, item.end) + 5; };
    const auto window = [&] {
        const Time slack = pixels(r, 6);
        const auto range = visible(row, minus(at, slack), plus(at, slack));
        examined_ = range.second - range.first;
        return range;
    };
    if (ev.kind == "move" && !active_) {
        std::string_view tip = row == ruler ? "Seek" : std::string_view(rows[row].name);
        const auto [lo, hi] = window();
        for (std::size_t i = lo; i < hi; ++i)
            if (near(items[i])) tip = items[i].label;
        if (el.tooltip() != tip) el.set_attribute("tooltip", tip);
        return;
    }
    if (ev.kind == "down" && ev.button == static_cast<int>(PointerButton::Left) && !active_) {
        active_ = true;
        pointer_ = ev.pointer_id;
        moved_ = false;
        from_ = to_ = at;
        down_x_ = ev.x;
        down_y_ = ev.y;
        last_ = row;
        drag_ = {row == ruler ? Op::Seek : Op::Box, row, SIZE_MAX, at};
        if (ev.x < r.x + indent(r) - 5) drag_.op = Op::Select;
        else if (read_only) drag_.op = Op::Seek;
        else {
            const auto [lo, hi] = window();
            for (std::size_t i = hi; i-- > lo;) {
                const auto& item = items[i];
                if (!near(item)) continue;
                const float left = x(r, item.start), right = x(r, item.end);
                drag_.item = i;
                drag_.op = Op::Move;
                if (item.start != item.end && std::abs(ev.x - left) <= 4) drag_.op = Op::TrimStart;
                else if (item.start != item.end && std::abs(ev.x - right) <= 4) drag_.op = Op::TrimEnd;
                break;
            }
        }
        if (auto* doc = el.document())
            if (auto* list = doc->root().find(id_ + "-rows"); list && doc->focused() != list) doc->focus(list);
        return;
    }
    if (!active_ || ev.pointer_id != pointer_ || (ev.kind != "move" && ev.kind != "up")) return;
    if (row != drag_.row || (drag_.item != SIZE_MAX && drag_.item >= items.size())) {
        active_ = false;
        return;
    }
    if (drag_.op == Op::Seek && ev.kind == "move" && at != to_ && scrub) scrub(at);
    to_ = at;
    moved_ = moved_ || std::abs(ev.x - down_x_) > 2 || std::abs(ev.y - down_y_) > 2;
    if (drag_.op == Op::Box)
        last_ = std::min(rows.size() - 1, core::saturate_cast<std::size_t>(static_cast<double>(drag_.row) + std::floor(static_cast<double>(ev.y - r.y) / 24.0)));
    el.mark_paint_dirty();
    if (ev.kind != "up") return;
    active_ = false;
    auto edit = drag_;
    if (!moved_ && edit.op != Op::Seek) edit.op = edit.op == Op::Box ? Op::Seek : Op::Select;
    if (edit.op == Op::Box) {
        selected.clear();
        const Time a = std::min(from_, to_), b = std::max(from_, to_);
        for (auto line = std::min(edit.row, last_); line <= std::max(edit.row, last_); ++line) {
            const auto& list = rows[line].items;
            const auto [lo, hi] = visible(line, a, b);
            for (std::size_t i = lo; i < hi; ++i)
                if (list[i].key && list[i].start >= a && list[i].start <= b) selected.emplace(line, i);
        }
    } else if (edit.op != Op::Seek) {
        const auto pick = std::pair{edit.row, edit.item};
        if (!ev.shift && !ev.ctrl && !(edit.op == Op::Move && selected.contains(pick))) selected.clear();
        if (edit.item != SIZE_MAX && !selected.insert(pick).second && edit.op == Op::Select && (ev.shift || ev.ctrl)) selected.erase(pick);
    }
    edit.at = edit.op == Op::Select && edit.item != SIZE_MAX ? items_of(edit.row)[edit.item].start : target();
    if (changed) changed(edit);
}
}  // namespace jage::ui
