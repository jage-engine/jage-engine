#include "jage/editor/bar_fit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/menu.hpp"

namespace jage::editor {
namespace {
constexpr std::string_view kHidden = "jage-bar-hidden", kMore = "jage-bar-more";

float outer_width(const ui::Element& e) { return e.box().rect.width + e.box().margin[1] + e.box().margin[3]; }

struct Control { ui::Element* element; float width; };
struct Fit {
    std::vector<Control> controls;  // in the order of the row
    std::vector<ui::Element*> groups;
    float around = 0;  // the margins and borders of the groups
    bool measured = false;
};

std::string label_of(const ui::Element& e) {
    if (!e.text().empty()) return e.text();
    for (const ui::ElementPtr& c : e.children()) if (c->type() == "Label" && !c->text().empty()) return c->text();
    return {};
}

std::vector<std::string> choices_of(const ui::Element& e) {
    std::vector<std::string> out;
    const std::string list(e.attribute(e.type() == "Dropdown" ? "choices" : "values"));
    std::string_view rest = list, text;
    for (std::string scratch; ui::next_choice(rest, text, scratch);) out.emplace_back(text);
    return out;
}

// The row of a control: its tooltip's first phrase and shortcut, its mark, and what a press or a chosen value does.
ui::MenuItem row_of(ui::Element& e) {
    ui::MenuItem m;
    m.name = "more:" + e.name();
    m.tooltip = e.attribute("tooltip");
    m.enabled = e.enabled();
    m.checked = e.has_class("jage-seg--on") || e.has_class("jage-seg--set");
    std::string title = m.tooltip;
    if (const std::size_t open = title.rfind(" ("); title.ends_with(')') && open != std::string::npos) {
        m.shortcut = title.substr(open + 2, title.size() - open - 3);
        title.resize(open);
    }
    title.resize(std::min(title.size(), title.find_first_of(":.;,")));
    const std::string shown = label_of(e);
    m.text = title.empty() ? shown : shown.empty() || shown == title ? title : title + ": " + shown;
    ui::Document* doc = e.document();
    // the bar may be built again while the menu is open: the control is found by its name when the row is chosen
    const auto with = [doc, name = e.name()](const std::function<void(ui::Element&)>& act) { if (ui::Element* now = doc->root().find(name); now != nullptr) act(*now); };
    if (e.on_click) { m.run = [with] { with([](ui::Element& now) { if (now.on_click) now.on_click(now); }); }; return m; }
    if (e.type() == "Slider") {  // its range in quarters; the slider itself takes any value
        const double low = std::strtod(e.attribute("low", "0").c_str(), nullptr), high = std::strtod(e.attribute("high", "1").c_str(), nullptr);
        for (int i = 0; i <= 4; ++i) {
            const double at = low + (high - low) * i / 4;
            char text[32];
            std::snprintf(text, sizeof text, "%.2f", at);
            ui::MenuItem v;
            v.name = m.name + ":" + text;
            v.text = text;
            v.checked = std::fabs(e.value() - at) <= (high - low) * 0.005;
            v.run = [with, at] { with([at](ui::Element& now) { now.set_value(at); if (now.on_change) now.on_change(now); }); };
            m.items.push_back(std::move(v));
        }
        return m;
    }
    const std::vector<std::string> values = choices_of(e);
    const bool list = e.type() == "Dropdown";
    for (std::size_t i = 0; i < values.size(); ++i) {
        ui::MenuItem v;
        v.name = m.name + ":" + values[i];
        v.text = values[i];
        v.checked = list ? i == e.selected_index() : values[i] == shown;
        v.run = [with, list, i, value = values[i]] {
            with([&](ui::Element& now) {
                if (list) now.set_selected_index(i); else now.set_text(value);
                if (now.on_change) now.on_change(now);
            });
        };
        m.items.push_back(std::move(v));
    }
    return m;
}

void apply(Fit& fit, const ui::Element& row, ui::Element& room, ui::Element& end) {
    if (!fit.measured) {
        for (Control& c : fit.controls) c.width = outer_width(*c.element);
        for (const ui::Element* g : fit.groups) {
            fit.around += outer_width(*g);
            for (const Control& c : fit.controls) if (c.element->parent() == g) fit.around -= c.width;
        }
        fit.measured = true;
    }
    float all = fit.around;
    for (const Control& c : fit.controls) all += c.width;
    const ui::ComputedStyle& s = row.style();
    const float inside = row.box().rect.width - s.padding[1] - s.padding[3];
    const float one = outer_width(*end.child(end.child_count() - 1)), kept = static_cast<float>(end.child_count() - 1) * one;
    const bool more = all > inside - kept;
    float left = inside - kept - (more ? one : 0) - fit.around;
    bool fits = true;
    for (const Control& c : fit.controls) {
        fits = fits && c.width <= left;
        if (fits) left -= c.width;
        c.element->toggle_class(kHidden, !fits);
    }
    for (ui::Element* g : fit.groups) g->toggle_class(kHidden, std::ranges::all_of(g->children(), [](const ui::ElementPtr& c) { return c->has_class(kHidden); }));
    end.child(0)->toggle_class(kHidden, !more);
    room.toggle_class("jage-bar-room--more", more);
    end.toggle_class("jage-bar-end--more", more);
}
}  // namespace

ui::Rect bar_anchor(ui::Element& e) {
    for (ui::Element* p = &e; p != nullptr; p = p->parent()) {
        std::vector<ui::Element*> found;
        if (p == &e && !e.has_class(kHidden)) return e.box().world;
        p->query("." + std::string(kMore), found);
        if (!found.empty()) return found.front()->box().world;
    }
    return e.box().world;
}

void fit_bar(ui::Element& row, ui::Element& room, ui::Element& end) {
    auto fit = std::make_shared<Fit>();
    const auto control = [&fit](ui::Element& e) { e.set_inline_property("flex-shrink", "0"); fit->controls.push_back({&e, 0}); };
    for (const ui::ElementPtr& c : row.children()) {
        if (c.get() == &room || c.get() == &end || c->has_class("jage-grow") || c->type() == "Label") continue;
        if (!c->has_class("jage-segment")) { control(*c); continue; }
        c->set_inline_property("flex-shrink", "0");
        fit->groups.push_back(c.get());
        for (const ui::ElementPtr& part : c->children()) control(*part);
    }
    ui::Element& more = add_icon_button(end, row.name() + "-more", Icon::More, "More tools", kMore);
    (void)end.move(0, more);
    more.on_click = [fit](ui::Element& b) {
        std::vector<ui::MenuItem> rows;
        const ui::Element* group = nullptr;
        for (const Control& c : fit->controls) {
            if (!c.element->has_class(kHidden)) continue;
            if (!rows.empty() && c.element->parent() != group) rows.push_back(ui::MenuItem::line());
            group = c.element->parent();
            rows.push_back(row_of(*c.element));
        }
        b.document()->menu().open(b.box().world, std::move(rows));
    };
    row.on_geometry_changed = [fit, &room, &end](ui::Element& e, const ui::Rect&, const ui::Rect& now) { if (now.width > 0) apply(*fit, e, room, end); };
}
}  // namespace jage::editor
