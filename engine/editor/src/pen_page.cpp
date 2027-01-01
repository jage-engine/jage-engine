// The Pen page of the Preferences (manual 14, "The pen's pressure").
#include "pen_page.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/pen_width.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/platform/pen.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;
using ui::Color;
using ui::Rect;

constexpr float kReach = 10;   // from a point of the curve that a press still takes it
constexpr float kBrush = 24;   // the field's widest stroke
const Color kMine = Color::rgba(0.36f, 0.9f, 0.7f), kRaw = Color::rgba(1, 1, 1, 0.35f);

void send_curve(Session& s, const std::string& tablet, const platform::PressureCurve& curve) {
    core::json::Array points;
    for (const platform::PressurePoint& p : curve) points.emplace_back(core::json::Array{Value(static_cast<double>(p.raw)), Value(static_cast<double>(p.curved))});
    const CommandResult r = s.run("prefs.pen", Value(Object{{"tablet", Value(tablet)}, {"points", Value(std::move(points))}}));
    PreferencesUiState& ui = preferences_ui_state(s);
    ui.conflict_message = r.ok ? std::string() : r.error;
    if (!r.ok) ui.status_message.clear();
}

// What the curve's picture and the field share while the page stands.
struct Page {
    std::string tablet;
    platform::PressureCurve saved, curve;
    std::optional<std::size_t> held;
    void show(Session& s, const std::string& key) {
        const auto& all = user_preferences(s).pen_curves;
        const auto set = all.find(key);
        tablet = key;
        saved = set != all.end() ? set->second.points : platform::PressureCurve{{0, 0}, {1, 1}};
        curve = saved;
        held.reset();
    }
    [[nodiscard]] float brush(const PenTry& at) const { return at.pen ? platform::curved_pressure(curve, at.raw) : 1; }
};

std::string told(const PenTry& at, float brush) {
    if (!at.pen) return "A mouse draws with the whole width";
    char text[64];
    (void)std::snprintf(text, sizeof text, "Pen %.2f, brush %.2f", static_cast<double>(at.raw), static_cast<double>(brush));
    return text;
}

Rect inside(const ui::Element& el) {
    const Rect r = el.box().world;
    return {r.x + 12, r.y + 12, std::max(r.width - 24, 1.0f), std::max(r.height - 24, 1.0f)};
}

void bend(Session& s, Page& page, ui::Element& el, const ui::PointerEventRef& ev) {
    const Rect r = inside(el);
    const float raw = std::clamp((ev.x - r.x) / r.width, 0.0f, 1.0f), curved = std::clamp(1 - (ev.y - r.y) / r.height, 0.0f, 1.0f);
    const float pixel = 1 / r.width;  // two points keep one between them
    platform::PressureCurve& c = page.curve;
    if (ev.kind == "down") {
        std::optional<std::size_t> near;
        float best = kReach * kReach;
        for (std::size_t i = 0; i < c.size(); ++i) {
            const float dx = (c[i].raw - raw) * r.width, dy = (c[i].curved - curved) * r.height;
            if (dx * dx + dy * dy <= best) { best = dx * dx + dy * dy; near = i; }
        }
        if (ev.button == static_cast<int>(ui::PointerButton::Right)) {
            if (near && c.size() > 2) { c.erase(c.begin() + static_cast<std::ptrdiff_t>(*near)); send_curve(s, page.tablet, c); }
            return;
        }
        if (ev.button != static_cast<int>(ui::PointerButton::Left)) return;
        if (!near) {
            const auto after = std::ranges::find_if(c, [&](const platform::PressurePoint& p) { return p.raw > raw - pixel; });
            if (after != c.end() && after->raw < raw + pixel) near = static_cast<std::size_t>(after - c.begin());
            else near = static_cast<std::size_t>(c.insert(after, {raw, curved}) - c.begin());
        }
        page.held = near;
    }
    if (ev.kind == "cancel") { page.held.reset(); c = page.saved; }
    if (page.held && *page.held < c.size() && (ev.kind == "down" || ev.kind == "move" || ev.kind == "up")) {
        const std::size_t i = *page.held;
        const float low = i == 0 ? 0 : c[i - 1].raw + pixel, high = i + 1 == c.size() ? 1 : c[i + 1].raw - pixel;
        c[i] = {std::clamp(raw, std::min(low, high), high), curved};
        if (ev.kind == "up") {
            page.held.reset();
            if (c != page.saved) send_curve(s, page.tablet, c);
        }
    }
    el.mark_paint_dirty();
}

void paint_curve(const Page& page, const std::vector<PenTry>& stroke, const ui::Element& el, ui::DrawList& out) {
    const Rect r = inside(el);
    const auto x = [&](float raw) { return r.x + raw * r.width; };
    const auto y = [&](float curved) { return r.y + (1 - curved) * r.height; };
    for (int i = 0; i <= 4; ++i) {
        const float at = static_cast<float>(i) / 4;
        out.line(x(at), r.y, x(at), r.y + r.height, 1, Color::rgba(1, 1, 1, 0.11f));
        out.line(r.x, y(at), r.x + r.width, y(at), 1, Color::rgba(1, 1, 1, 0.11f));
    }
    out.line(x(0), y(0), x(1), y(1), 1, kRaw);
    std::vector<float> line;
    for (int i = 0; i <= static_cast<int>(r.width); i += 2) {
        const float raw = static_cast<float>(i) / r.width;
        line.push_back(x(raw));
        line.push_back(y(platform::curved_pressure(page.curve, raw)));
    }
    out.polyline(line, 2, kMine);
    for (const platform::PressurePoint& p : page.curve) {
        const float round[4] = {4, 4, 4, 4};
        out.rect({x(p.raw) - 4, y(p.curved) - 4, 8, 8}, Color::rgba(1, 1, 1), round);
    }
    if (stroke.empty() || !stroke.back().pen) return;
    const float raw = stroke.back().raw, brush = page.brush(stroke.back());
    out.line(x(raw), y(0), x(raw), y(brush), 1, kMine);
    out.line(x(0), y(brush), x(raw), y(brush), 1, kMine);
}

void draw(Session& s, Page& page, ui::Element& el, const ui::PointerEventRef& ev) {
    PreferencesUiState& state = preferences_ui_state(s);
    const bool pen = ev.pointer_type == ui::PointerType::Pen;
    if (ev.kind == "down") {
        state.pen_stroke.clear();
        state.pen_draws = true;
        // another tablet draws: its curve is shown at once, the page's list turns to it once the pen is up
        if (const std::string key = platform::pen_tablet(state.pen_last).key; pen && key != page.tablet) { page.show(s, key); state.pen_shown = key; }
    }
    if (state.pen_draws && (ev.kind == "down" || ev.kind == "move")) {
        const Rect r = el.box().world;
        state.pen_stroke.push_back({ev.x - r.x, ev.y - r.y, pen ? ev.raw_pressure : 1, pen});
        ui::Element* const around = el.parent() != nullptr ? el.parent()->parent() : nullptr;
        if (ui::Element* const values = around != nullptr ? around->find("prefs-pen-values") : nullptr; values != nullptr) values->set_text(told(state.pen_stroke.back(), ev.pressure));
        if (ui::Element* const plot = around != nullptr ? around->find("prefs-pen-curve") : nullptr; plot != nullptr) plot->mark_paint_dirty();
    }
    if (ev.kind == "up" || ev.kind == "cancel") state.pen_draws = false;
    el.mark_paint_dirty();
}

// Both widths of the stroke, the wider one below the other.
void paint_stroke(const Page& page, const std::vector<PenTry>& stroke, const ui::Element& el, ui::DrawList& out) {
    const Rect r = el.box().world;
    out.push_clip(r);
    for (const bool wide : {true, false}) {
        for (std::size_t i = 1; i < stroke.size(); ++i) {
            const PenTry &a = stroke[i - 1], &b = stroke[i];
            const float brush = page.brush(b);
            const bool mine = (brush > b.raw) == wide;
            out.line(r.x + a.x, r.y + a.y, r.x + b.x, r.y + b.y, kBrush * pen_width(mine ? brush : b.raw), mine ? kMine : kRaw);
        }
    }
    out.pop_clip();
}

ui::Element& head(ui::Element& into, std::string_view title) {
    ui::Element& h = add_child(into, "VisualElement", "", "jage-prefs__sec-head");
    add_child(h, "Label", "", "jage-prefs__sec-title", title);
    add_child(h, "Label", "", "jage-prefs__badge", "User");
    return add_child(into, "VisualElement", "", "jage-prefs__section");
}
}  // namespace

void build_pen_page(Session& s, ui::Element& into) {
    const UserPreferences& p = user_preferences(s);
    const auto page = std::make_shared<Page>();
    page->show(s, pen_shown(s));
    const std::vector<PenTry>& stroke = preferences_ui_state(s).pen_stroke;

    std::vector<std::string> keys;
    std::string choices;
    const auto offer = [&](const std::string& key, const std::string& name) {
        if (std::ranges::find(keys, key) != keys.end()) return;
        keys.push_back(key);
        ui::append_choice(choices, name == key ? name : name + " (" + key + ")");
    };
    for (const platform::PenTablet& t : platform::pen_tablets()) offer(t.key, t.name);
    for (const auto& [key, curve] : p.pen_curves) offer(key, curve.name);
    if (keys.empty() || page->tablet == platform::kPenWithoutTablet) offer(std::string(platform::kPenWithoutTablet), platform::pen_tablet(0u).name);
    offer(page->tablet, page->tablet);

    ui::Element& tablet = head(into, "Tablet");
    ui::Element& row = add_child(tablet, "VisualElement", "", "jage-prefs__row");
    ui::Element& left = add_child(row, "VisualElement", "", "jage-prefs__row-label");
    add_child(left, "Label", "", "jage-prefs__label", "Curve of");
    add_child(left, "Label", "", "jage-meta", "Each tablet has its own; draw below with a pen to choose its tablet");
    ui::Element& which = add_child(row, "Dropdown", "prefs-pen-tablet", "jage-prefs__drop");
    which.set_attribute("choices", choices);
    which.set_selected_index(static_cast<std::size_t>(std::ranges::find(keys, page->tablet) - keys.begin()));
    which.on_change = [&s, keys](ui::Element& e) {
        if (e.selected_index() >= keys.size()) return;
        preferences_ui_state(s).pen_shown = keys[e.selected_index()];
        s.touch("tool");
    };

    ui::Element& pressure = head(into, "Pressure");
    add_child(pressure, "Label", "", "jage-meta", "From left to right what the pen sends, upwards what every brush gets. Drag a point, press beside the curve for a new one, press a point with the right button to take it away.");
    ui::Element& both = add_child(pressure, "VisualElement", "", "jage-prefs__pen");
    ui::Element& plot = add_child(both, "VisualElement", "prefs-pen-curve", "jage-prefs__pen-curve");
    plot.on_paint = [&s, page](ui::Element& el, ui::DrawList& out, const Rect&) { paint_curve(*page, preferences_ui_state(s).pen_stroke, el, out); };
    plot.on_pointer = [&s, page](ui::Element& el, const ui::PointerEventRef& ev) {
        bend(s, *page, el, ev);
        if (ui::Element* const beside = el.parent() != nullptr ? el.parent()->find("prefs-pen-field") : nullptr; beside != nullptr) beside->mark_paint_dirty();
    };
    ui::Element& field = add_child(both, "VisualElement", "prefs-pen-field", "jage-prefs__pen-field");
    field.set_attribute("tooltip", "Draw here: the pen's own width in grey, the brush's in green");
    field.on_paint = [&s, page](ui::Element& el, ui::DrawList& out, const Rect&) { paint_stroke(*page, preferences_ui_state(s).pen_stroke, el, out); };
    field.on_pointer = [&s, page](ui::Element& el, const ui::PointerEventRef& ev) { draw(s, *page, el, ev); };
    add_child(pressure, "Label", "prefs-pen-values", "jage-meta", stroke.empty() ? "Draw in the field with the pen to try it" : told(stroke.back(), page->brush(stroke.back())));

    ui::Element& bar = add_child(into, "VisualElement", "", "jage-prefs__actions");
    ui::Element& straight = add_child(bar, "Button", "prefs-pen-straight", "", "Straight");
    straight.set_enabled(p.pen_curves.contains(page->tablet));
    straight.on_click = [&s, page](ui::Element&) { send_curve(s, page->tablet, {}); };
}

}  // namespace jage::editor
