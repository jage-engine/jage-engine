#include "jage/player/annotate_marks.hpp"

#include "annotate_digits.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <utility>

#include "jage/core/saturate.hpp"

namespace jage::player::annotate {
namespace {

constexpr std::size_t kMaxSteps = 200;
constexpr float kPinRadius = 13.0f;       // points, as the saved picture draws it
constexpr float kDragPoints = 3.0f;       // a shorter way is a click
constexpr float kFreehandPoints = 1.5f;   // between two points of a freehand line
constexpr float kReach = 6.0f;            // how far beside a line a press still takes it

struct ToolInfo {
    std::string_view name, title, hint, cursor;
    platform::CursorShape shape;
};
constexpr std::array<ToolInfo, kToolCount> kTools = {{
    {"pin", "Pin", "Click the picture to place a pin", "pin", platform::CursorShape::Pin},
    {"arrow", "Arrow", "Drag on the picture to draw an arrow", "crosshair", platform::CursorShape::Crosshair},
    {"rect", "Rectangle", "Drag on the picture to draw a rectangle", "crosshair", platform::CursorShape::Crosshair},
    {"freehand", "Freehand", "Draw on the picture with the button held", "pen", platform::CursorShape::Pen},
}};
const ToolInfo& info(Tool tool) noexcept { return kTools[std::min(static_cast<std::size_t>(tool), kToolCount - 1)]; }

float unit(float v) noexcept { return std::clamp(v, 0.0f, 1.0f); }
float length(float x, float y) noexcept { return std::sqrt(x * x + y * y); }

float from_segment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    const float t = l2 > 1e-12f ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
    return length(px - (ax + dx * t), py - (ay + dy * t));
}

// Every point that carries a stroke's shape.
template <typename Fn>
void each_point(Stroke& s, Fn fn) {
    if (s.kind == "arrow") { fn(s.from); fn(s.to); }
    else if (s.kind == "rect") { fn(s.min_pt); fn(s.max_pt); }
    else for (std::array<float, 2>& p : s.points) fn(p);
}

// The outline as points of the screen, x0 y0 x1 y1 ...
std::vector<float> outline(const Stroke& s, float x, float y, float w, float h) {
    std::vector<float> out;
    const auto add = [&](float u, float v) { out.push_back(x + u * w); out.push_back(y + v * h); };
    if (s.kind == "arrow") { add(s.from[0], s.from[1]); add(s.to[0], s.to[1]); }
    else if (s.kind == "rect") { add(s.min_pt[0], s.min_pt[1]); add(s.max_pt[0], s.min_pt[1]); add(s.max_pt[0], s.max_pt[1]); add(s.min_pt[0], s.max_pt[1]); add(s.min_pt[0], s.min_pt[1]); }
    else for (const std::array<float, 2>& p : s.points) add(p[0], p[1]);
    return out;
}

ui::Color color_of(std::string_view hex) {
    ui::Color c;
    return ui::parse_color(hex, c) ? c : ui::Color::rgba(1.0f, 0.3f, 0.3f);
}

const ui::Color kDark = ui::Color::rgba(0.08f, 0.09f, 0.10f), kRim = ui::Color::rgba(0.95f, 0.95f, 0.96f), kSelected = ui::Color::rgba(0.30f, 0.62f, 1.0f, 0.75f);

void paint_stroke(ui::DrawList& out, const ui::Rect& r, const Stroke& s, bool selected) {
    std::vector<float> line = outline(s, r.x, r.y, r.width, r.height);
    if (line.size() < 4) return;
    const ui::Color c = color_of(s.color);
    if (selected) out.polyline(line, s.width + 8.0f, kSelected);
    if (s.kind != "arrow") {
        out.polyline(line, s.width + 2.0f, kDark);
        out.polyline(line, s.width, c);
        return;
    }
    const float bx = line[2], by = line[3], dx = bx - line[0], dy = by - line[1], len = length(dx, dy);
    if (len < 1e-3f) return;
    const float ux = dx / len, uy = dy / len;
    const float head = std::min(len * 0.75f, std::max(12.0f, s.width * 4.0f)), half = std::max(6.0f, s.width * 2.0f);
    line[2] = bx - ux * head;
    line[3] = by - uy * head;
    const auto tip = [&](float grow, const ui::Color& fill) {
        const float gx = line[2] - ux * grow, gy = line[3] - uy * grow, side = half + grow * 1.5f;
        const float points[] = {bx + ux * grow * 2.0f, by + uy * grow * 2.0f, gx - uy * side, gy + ux * side, gx + uy * side, gy - ux * side};
        out.polygon(points, fill);
    };
    out.line(line[0], line[1], line[2], line[3], s.width + 2.0f, kDark);
    tip(1.0f, kDark);
    out.line(line[0], line[1], line[2], line[3], s.width, c);
    tip(0.0f, c);
}

void paint_disc(ui::DrawList& out, float x, float y, float radius, const ui::Color& c) {
    const float round[4] = {radius, radius, radius, radius};
    out.rect(ui::Rect{x - radius, y - radius, radius * 2.0f, radius * 2.0f}, c, round);
}

void paint_digit(ui::DrawList& out, std::uint32_t digit, float x, float y, float w, float h) {
    const DigitGlyph& g = kDigits[digit % 10u];
    for (const Seg& s : std::span(g.segs, g.count)) out.line(x + s.x0 * w, y + s.y0 * h, x + s.x1 * w, y + s.y1 * h, kPinRadius * 0.2f, ui::Color::rgba(1, 1, 1));
}

void paint_pin(ui::DrawList& out, const ui::Rect& r, const Pin& p, bool selected) {
    const float x = r.x + p.position[0] * r.width, y = r.y + p.position[1] * r.height;
    if (selected) paint_disc(out, x, y, kPinRadius + 7.0f, kSelected);
    paint_disc(out, x, y, kPinRadius + 3.0f, kDark);
    paint_disc(out, x, y, kPinRadius + 2.0f, kRim);
    paint_disc(out, x, y, kPinRadius, color_of(p.color));
    const float h = kPinRadius * 1.05f, top = y - h * 0.5f;
    if (p.number < 10u) {
        const float w = kPinRadius * 0.65f;
        paint_digit(out, p.number, x - w * 0.5f, top, w, h);
        return;
    }
    const float w = kPinRadius * 0.52f, gap = kPinRadius * 0.12f, left = x - w - gap * 0.5f;
    paint_digit(out, p.number / 10u, left, top, w, h);
    paint_digit(out, p.number, left + w + gap, top, w, h);
}

}  // namespace

std::string_view tool_name(Tool tool) noexcept { return info(tool).name; }
std::string_view tool_title(Tool tool) noexcept { return info(tool).title; }
std::string_view tool_hint(Tool tool) noexcept { return info(tool).hint; }
std::string_view tool_cursor_style(Tool tool) noexcept { return info(tool).cursor; }
platform::CursorShape tool_cursor(Tool tool) noexcept { return info(tool).shape; }

std::optional<Tool> tool_named(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kToolCount; ++i) if (kTools[i].name == name) return static_cast<Tool>(i);
    return std::nullopt;
}

std::optional<Tool> tool_of_key(platform::Key key) noexcept {
    for (const platform::Key first : {platform::Key::D1, platform::Key::Kp1}) {
        const int i = static_cast<int>(key) - static_cast<int>(first);
        if (i >= 0 && i < static_cast<int>(kToolCount)) return static_cast<Tool>(i);
    }
    return std::nullopt;
}

std::string_view text_within_limit(std::string_view text) noexcept {
    if (text.size() <= kMaxTextBytes) return text;
    std::size_t end = kMaxTextBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u) --end;
    return text.substr(0, end);
}

const Pin* Marks::selected_pin() const noexcept {
    return selected_.kind == Mark::Kind::Pin && selected_.index < now_.pins.size() ? &now_.pins[selected_.index] : nullptr;
}

Mark Marks::at(float u, float v, float width, float height) const noexcept {
    const float x = u * width, y = v * height;
    for (std::size_t i = now_.pins.size(); i-- > 0;)
        if (length(now_.pins[i].position[0] * width - x, now_.pins[i].position[1] * height - y) <= kPinRadius + 3.0f) return {Mark::Kind::Pin, i};
    for (std::size_t i = now_.strokes.size(); i-- > 0;) {
        const std::vector<float> line = outline(now_.strokes[i], 0, 0, width, height);
        const float reach = std::max(kReach, now_.strokes[i].width * 0.5f + 4.0f);
        for (std::size_t k = 2; k + 1 < line.size(); k += 2)
            if (from_segment(x, y, line[k - 2], line[k - 1], line[k], line[k + 1]) <= reach) return {Mark::Kind::Stroke, i};
    }
    return {};
}

void Marks::select(Mark mark) noexcept {
    if (mark == selected_) return;
    selected_ = mark;
    noting_.reset();
}

void Marks::step() {
    if (undo_.size() >= kMaxSteps) undo_.erase(undo_.begin());
    undo_.push_back(now_);
    redo_.clear();
    noting_.reset();
}

Marks::Pressed Marks::press(float u, float v, float width, float height, const Pick& pick) {
    (void)cancel_drag();
    start_ = {unit(u), unit(v)};
    if (const Mark hit = at(u, v, width, height)) {
        select(hit);
        before_move_ = now_;
        moving_ = true;
        moved_ = false;
        return Pressed::Selected;
    }
    select({});
    if (tool != Tool::Pin) {
        if (now_.strokes.size() >= kMaxStrokes) return Pressed::Nothing;
        drawing_ = true;
        live_.reset();
        return Pressed::Drawing;
    }
    if (now_.pins.size() >= kMaxPins) return Pressed::Nothing;
    step();
    Pin p;
    p.number = static_cast<std::uint32_t>(now_.pins.size() + 1);
    p.position = start_;
    p.pixel = {core::saturate_cast<std::int32_t>(start_[0] * static_cast<float>(picture_[0])), core::saturate_cast<std::int32_t>(start_[1] * static_cast<float>(picture_[1]))};
    p.color = color;
    if (pick) pick(start_[0], start_[1], p.pick_3d, p.pick_ui);
    now_.pins.push_back(std::move(p));
    selected_ = {Mark::Kind::Pin, now_.pins.size() - 1};
    changed();
    return Pressed::Placed;
}

void Marks::place_selected(float du, float dv) {
    float low[2] = {1, 1}, high[2] = {0, 0};
    const auto bound = [&](const std::array<float, 2>& p) { for (std::size_t k = 0; k < 2; ++k) { low[k] = std::min(low[k], p[k]); high[k] = std::max(high[k], p[k]); } };
    if (selected_.kind == Mark::Kind::Pin) {
        const std::array<float, 2>& from = before_move_.pins[selected_.index].position;
        now_.pins[selected_.index].position = {unit(from[0] + du), unit(from[1] + dv)};
        return;
    }
    Stroke s = before_move_.strokes[selected_.index];
    each_point(s, [&](std::array<float, 2>& p) { bound(p); });
    du = std::clamp(du, std::min(0.0f, -low[0]), std::max(0.0f, 1.0f - high[0]));
    dv = std::clamp(dv, std::min(0.0f, -low[1]), std::max(0.0f, 1.0f - high[1]));
    each_point(s, [&](std::array<float, 2>& p) { p[0] += du; p[1] += dv; });
    now_.strokes[selected_.index] = std::move(s);
}

bool Marks::drag(float u, float v, float width, float height) {
    u = unit(u);
    v = unit(v);
    const float way = length((u - start_[0]) * width, (v - start_[1]) * height);
    if (moving_) {
        if (!moved_) {
            if (way < kDragPoints) return false;
            step();
            moved_ = true;
        }
        place_selected(u - start_[0], v - start_[1]);
        changed();
        return true;
    }
    if (!drawing_ || (!live_.has_value() && way < kDragPoints)) return false;
    if (!live_.has_value()) {
        live_.emplace();
        live_->kind = std::string(tool_name(tool));
        live_->color = color;
        if (tool == Tool::Freehand) live_->points = {start_};
    }
    Stroke& s = *live_;
    if (tool == Tool::Arrow) {
        s.from = start_;
        s.to = {u, v};
    } else if (tool == Tool::Rect) {
        s.min_pt = {std::min(start_[0], u), std::min(start_[1], v)};
        s.max_pt = {std::max(start_[0], u), std::max(start_[1], v)};
    } else {
        const std::array<float, 2>& last = s.points.back();
        if (s.points.size() >= kMaxFreehandPoints || length((u - last[0]) * width, (v - last[1]) * height) < kFreehandPoints) return false;
        s.points.push_back({u, v});
    }
    return true;
}

bool Marks::release(float u, float v, float width, float height, const Pick& pick) {
    if (!dragging()) return false;
    (void)drag(u, v, width, height);
    if (std::exchange(moving_, false)) {
        if (!std::exchange(moved_, false)) return false;
        const bool pin = selected_.kind == Mark::Kind::Pin;
        if (pin) {
            Pin& p = now_.pins[selected_.index];
            p.pixel = {core::saturate_cast<std::int32_t>(p.position[0] * static_cast<float>(picture_[0])), core::saturate_cast<std::int32_t>(p.position[1] * static_cast<float>(picture_[1]))};
            p.pick_3d.reset();
            p.pick_ui.reset();
            if (pick) pick(p.position[0], p.position[1], p.pick_3d, p.pick_ui);
        } else if (Stroke& s = now_.strokes[selected_.index]; s.kind == "arrow") {
            s.pick_3d.reset();
            s.pick_ui.reset();
            if (pick) pick(s.from[0], s.from[1], s.pick_3d, s.pick_ui);
        }
        changed();
        return true;
    }
    drawing_ = false;
    if (!live_.has_value()) return false;
    Stroke s = std::move(*live_);
    live_.reset();
    if (s.kind == "freehand" && s.points.size() < 2) return true;
    if (s.kind == "arrow" && pick) pick(s.from[0], s.from[1], s.pick_3d, s.pick_ui);
    step();
    now_.strokes.push_back(std::move(s));
    select({Mark::Kind::Stroke, now_.strokes.size() - 1});
    changed();
    return true;
}

bool Marks::cancel_drag() {
    if (!dragging()) return false;
    drawing_ = moving_ = false;
    live_.reset();
    if (std::exchange(moved_, false)) {
        now_ = std::move(undo_.back());
        undo_.pop_back();
        changed();
    }
    return true;
}

const std::string* Marks::selected_note() const noexcept {
    if (const Pin* pin = selected_pin()) return &pin->note;
    if (selected_.kind == Mark::Kind::Stroke && selected_.index < now_.strokes.size()) return &now_.strokes[selected_.index].note;
    return nullptr;
}

bool Marks::set_note(std::string_view text) {
    if (!selected_note()) return false;
    text = text_within_limit(text);
    const std::size_t i = selected_.index;
    std::string& note = selected_.kind == Mark::Kind::Pin ? now_.pins[i].note : now_.strokes[i].note;
    if (note == text) return false;
    if (noting_ != i) step();
    noting_ = i;
    note = text;
    changed();
    return true;
}

bool Marks::erase_selected() {
    (void)cancel_drag();
    const Mark gone = std::exchange(selected_, Mark{});
    if (!gone) return false;
    step();
    if (gone.kind == Mark::Kind::Stroke) {
        now_.strokes.erase(now_.strokes.begin() + static_cast<std::ptrdiff_t>(gone.index));
    } else {
        now_.pins.erase(now_.pins.begin() + static_cast<std::ptrdiff_t>(gone.index));
        for (std::size_t i = gone.index; i < now_.pins.size(); ++i) now_.pins[i].number = static_cast<std::uint32_t>(i + 1);
    }
    changed();
    return true;
}

void Marks::restore(std::vector<State>& from, std::vector<State>& to) {
    to.push_back(std::move(now_));
    now_ = std::move(from.back());
    from.pop_back();
    noting_.reset();
    const std::size_t of = selected_.kind == Mark::Kind::Pin ? now_.pins.size() : now_.strokes.size();
    if (selected_ && selected_.index >= of) selected_ = {};
    changed();
}

bool Marks::undo() {
    if (cancel_drag()) return true;
    if (undo_.empty()) return false;
    restore(undo_, redo_);
    return true;
}

bool Marks::redo() {
    if (redo_.empty()) return false;
    (void)cancel_drag();
    restore(redo_, undo_);
    return true;
}

void Marks::load(std::vector<Stroke> strokes, std::vector<Pin> pins) {
    (void)cancel_drag();
    now_ = {std::move(strokes), std::move(pins)};
    undo_.clear();
    redo_.clear();
    selected_ = {};
    noting_.reset();
    changed();
}

bool DraftDesk::discard() {
    if (draft.empty()) return false;
    (void)draft.marks.cancel_drag();
    discarded = draft;
    Marks fresh;
    fresh.tool = draft.marks.tool;
    fresh.color = draft.marks.color;
    fresh.set_picture(draft.info.image.width, draft.info.image.height);
    draft.marks = std::move(fresh);
    draft.summary.clear();
    changed();
    return true;
}

bool DraftDesk::undo() {
    if (draft.marks.undo()) return true;
    if (!discarded.has_value()) return false;
    draft = std::move(*discarded);
    discarded.reset();
    changed();
    return true;
}

ui::Rect fit_picture(const ui::Rect& view, std::uint32_t width, std::uint32_t height) noexcept {
    if (width == 0 || height == 0 || view.width <= 0 || view.height <= 0) return view;
    const float w = static_cast<float>(width), h = static_cast<float>(height), k = std::min(view.width / w, view.height / h);
    const ui::Rect r{view.x + (view.width - w * k) * 0.5f, view.y + (view.height - h * k) * 0.5f, w * k, h * k};
    // less than a point beside the view is the view itself: its pixels stay on the screen's
    return view.width - r.width < 1.0f && view.height - r.height < 1.0f ? view : r;
}

void paint_marks(ui::DrawList& out, const ui::Rect& r, const Marks& marks) {
    const Mark sel = marks.selected();
    for (std::size_t i = 0; i < marks.strokes().size(); ++i) paint_stroke(out, r, marks.strokes()[i], sel == Mark{Mark::Kind::Stroke, i});
    if (const Stroke* live = marks.live()) paint_stroke(out, r, *live, false);
    for (std::size_t i = 0; i < marks.pins().size(); ++i) paint_pin(out, r, marks.pins()[i], sel == Mark{Mark::Kind::Pin, i});
}

}  // namespace jage::player::annotate
