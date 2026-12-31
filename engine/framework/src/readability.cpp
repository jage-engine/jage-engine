#include "jage/framework/accessibility.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include <algorithm>
#include <cmath>

namespace jage::framework {
namespace {
using namespace jage::ui;
struct Profile {
    float scale = 1, minimum = 0;
    bool high = false, maximum = false, opaque = false;
    bool marker = false, underline = false;

    void style(const Element& e, ComputedStyle& s) const {
        if (e.name() == "subtitle-preview" || e.name().starts_with("swatch.")) return;
        const bool reads = e.focusable() || e.type() == "Label" || !e.text().empty();
        if (reads && minimum > 0) {
            const bool inherited = e.parent() && e.parent()->target_style.font_size == s.font_size &&
                (e.parent()->focusable() || !e.parent()->text().empty());
            const float size = inherited ? s.font_size : s.font_size * scale;
            s.font_size = std::max(minimum, std::round(size));
            if (e.focusable() && s.min_height.unit == LengthUnit::Px)
                s.min_height.value = std::max(s.min_height.value, s.font_size + 12);
        }
        if (e.has_class("jage-settings__tabs") && minimum > 0) s.height = Length::px(std::max(54.0f, minimum + 32));
        if (opaque && (!e.parent() || e.has_class("jage-dialog__dimmer") || e.has_class("jage-settings__row")))
            s.background_color = Color::rgba(0.06f, 0.07f, 0.09f);
        if (!high && !opaque) return;
        s.opacity = 1;
        if (reads) {
            s.color = Color::rgba(1, 1, 1);
            s.background_color = maximum ? Color::rgba(0, 0, 0) : Color::rgba(0.12f, 0.14f, 0.18f);
            s.transitions.clear();
        }
    }

    void decorate(const Element& e, DrawList& out, const Rect& r) const {
        const auto role = e.attribute("role");
        if ((!e.focusable() && role != "binding") || role == "document") return;
        const bool focused = e.document()->focused() == &e;
        const auto ink = e.style().color;
        if (!e.enabled()) out.rect({r.x, r.y + r.height * 0.5f, r.width, 3}, ink);
        if ((focused && underline) || e.has_pseudo(Pseudo::Selected))
            out.rect({r.x, r.y + r.height - 4, r.width, 4}, ink);
        if (focused && marker) {
            const float y = r.y + r.height * 0.5f;
            const float triangle[] = {r.x, y - 9, r.x + 10, y, r.x, y + 9};
            out.polygon(triangle, ink);
        }
    }
};
}  // namespace

void apply_readability(Document& doc, const Settings* settings) {
    auto value = [&](std::string_view key) {
        const auto* row = settings ? settings->find(key) : nullptr;
        return row && row->visible ? setting_text(row->desc, row->value) : std::string{};
    };
    const bool handheld = settings && settings->handheld();
    const auto contrast = value("accessibility.contrast"), focus = value("accessibility.focus");
    const auto* size = settings ? settings->find("accessibility.text_size") : nullptr;
    const auto* percent = size && size->visible ? std::get_if<double>(&size->value) : nullptr;
    Profile p;
    const float screen = std::max(1.0f, doc.height() / 1080);
    p.scale = static_cast<float>(percent ? *percent / 100 : 1) * screen;
    p.minimum = (handheld || percent || p.scale > 1) ? std::round((handheld ? 23.0f : 22.0f) * p.scale) : 0;
    p.maximum = contrast == "maximum";
    p.high = p.maximum || contrast == "high";
    p.opaque = handheld || p.maximum || value("accessibility.opaque") == "true";
    p.marker = p.maximum || focus == "marker";
    p.underline = !p.maximum && focus == "underline";
    auto& root = doc.root();
    const auto revision = std::to_string(p.scale) + "/" + std::to_string(p.minimum) + contrast + focus + (p.opaque ? ".opaque" : "");
    if (root.attribute("data-jage-reading") == revision) return;
    root.set_attribute("data-jage-reading", revision);
    root.toggle_class("jage-opaque", p.opaque);
    root.toggle_class("jage-high", p.high);
    root.toggle_class("jage-maximum", p.maximum);
    root.toggle_class("jage-focus-marker", p.marker);
    root.toggle_class("jage-focus-underline", p.underline);
    root.toggle_class("jage-handheld", handheld);
    doc.adjust_style = [p](const Element& e, ComputedStyle& s) { p.style(e, s); };
    doc.paint_decoration = [p](const Element& e, DrawList& out, const Rect& r) { p.decorate(e, out, r); };
    root.mark_style_dirty();
}
}  // namespace jage::framework
