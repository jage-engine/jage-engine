// source: potts2016, own, manual 13 "Scroll views"
#include "jage/ui/document.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <set>
#include <utility>
#include <cstdio>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/choices.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/vocabulary.hpp"

namespace jage::ui {
namespace {
constexpr float kDisabledOpacity = 0.6f;  // a disabled control's opacity no rule sets
constexpr std::string_view kDefaultSheet = R"(
:root { --jage-ui-bg: #2b2b2b; --jage-ui-panel: #383838; --jage-ui-text: #e6e6e6; --jage-ui-accent: #4c8bf5; --jage-ui-border: #1e1e1e; --jage-ui-check: #ffffff; --jage-ui-check-frame: #a6a6a6; --jage-ui-control: #4a4a4a; --jage-ui-control-hover: #585858; --jage-ui-control-active: #3b6fd1; --jage-ui-disabled: #777777; --jage-ui-radius: 3px; --jage-ui-control-height: 22px; --jage-ui-space: 4px; --jage-ui-touch-height: 44px; --jage-ui-error: #e5534b; --jage-timeline-grid: #a6bddb2e; --jage-timeline-clip: #52a8ff; --jage-timeline-clip-fill: #52a8ff80; --jage-timeline-key: #85e6c4; --jage-timeline-marker: #4dd9a8; --jage-timeline-marker-faint: #4dd9a86b; --jage-timeline-selected: #ffb838; --jage-timeline-selected-fill: #ffb83880; --jage-timeline-playhead: #ffb838; --jage-timeline-box: #66b3ff4d; color: var(--jage-ui-text); }
Label { padding: 2px 4px; }
Button { background-color: var(--jage-ui-control); color: var(--jage-ui-text); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); padding: 2px 8px; min-height: var(--jage-ui-control-height); justify-content: center; align-items: center; margin: 2px; transition: background-color 0.1s; }
Button:hover { background-color: var(--jage-ui-control-hover); }
Button:active { background-color: var(--jage-ui-control-active); }
Button:focus, Dropdown:focus { border-color: var(--jage-ui-accent); }
Button:disabled { color: var(--jage-ui-disabled); }
TextField, NumberField { background-color: var(--jage-ui-bg); color: var(--jage-ui-text); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); padding: 2px 4px; min-height: var(--jage-ui-control-height); margin: 2px; overflow: hidden; white-space: nowrap; cursor: text; }
TextField:focus, NumberField:focus { border-color: var(--jage-ui-accent); }
TextField:disabled, NumberField:disabled { cursor: not-allowed; }
Toggle { flex-direction: row; align-items: center; min-height: var(--jage-ui-control-height); margin: 2px; color: var(--jage-ui-text); }
.jage-toggle__label { padding: 0; }
.jage-toggle__checkmark { width: 14px; height: 14px; background-color: var(--jage-ui-bg); border-color: var(--jage-ui-check-frame); border-width: 1px; border-radius: 2px; margin-right: 4px; color: var(--jage-ui-check); }
Toggle:hover > .jage-toggle__checkmark { border-color: var(--jage-ui-check); }
Toggle:checked > .jage-toggle__checkmark, .jage-toggle--mixed > .jage-toggle__checkmark { background-color: var(--jage-ui-accent); }
Toggle:focus > .jage-toggle__checkmark { border-color: var(--jage-ui-accent); border-width: 2px; }
Toggle:checked:focus > .jage-toggle__checkmark, .jage-toggle--mixed:focus > .jage-toggle__checkmark { border-color: var(--jage-ui-check); }
Slider { min-height: var(--jage-ui-control-height); margin: 2px; justify-content: center; }
.jage-slider__track { position: absolute; left: 0; right: 0; top: 9px; height: 4px; background-color: var(--jage-ui-bg); border-radius: 2px; }
.jage-slider__fill { position: absolute; left: 0; top: 9px; height: 4px; background-color: var(--jage-ui-accent); border-radius: 2px; }
.jage-slider__thumb { position: absolute; top: 4px; width: 14px; height: 14px; background-color: var(--jage-ui-control-hover); border-radius: 7px; border-width: 1px; border-color: var(--jage-ui-border); }
Slider:focus > .jage-slider__thumb { border-color: var(--jage-ui-accent); }
ProgressBar { min-height: 8px; background-color: var(--jage-ui-bg); border-radius: 4px; margin: 2px; overflow: hidden; }
.jage-progress__fill { height: 100%; background-color: var(--jage-ui-accent); }
ScrollView { overflow: hidden; }
.jage-scroll__content { flex-shrink: 0; }
.jage-scroller { position: absolute; top: 0; right: 0; bottom: 0; width: 8px; flex-direction: column; display: none; }
.jage-scroller__low-button, .jage-scroller__high-button { display: none; flex-shrink: 0; color: var(--jage-ui-text); }
.jage-scroller__tracker { flex-grow: 1; }
.jage-scroller__dragger { position: absolute; left: 1px; right: 1px; background-color: var(--jage-ui-control); border-radius: 3px; }
.jage-scroller__dragger:hover { background-color: var(--jage-ui-control-hover); }
.jage-scroller--horizontal { top: auto; left: 0; width: auto; height: 8px; flex-direction: row; }
.jage-scroller--horizontal .jage-scroller__dragger { left: auto; right: auto; top: 1px; bottom: 1px; }
Credits { flex-grow: 1; flex-basis: 0; min-height: 0; }
.jage-credits__page { --jage-credits-speed: 40; --jage-scroll-fade: 70; flex-grow: 1; flex-basis: 0; }
.jage-credits__title, .jage-credits__heading, .jage-credits__job, .jage-credits__name, .jage-credits__line, .jage-credits__made-with, .jage-credits__required { padding: 0; flex-shrink: 0; white-space: normal; overflow-wrap: anywhere; }
.jage-credits__title { margin-top: 58px; margin-bottom: 40px; font-size: 50px; font-weight: bold; letter-spacing: 11px; text-align: center; }
.jage-credits__section { flex-shrink: 0; margin-bottom: 28px; }
.jage-credits__section--plain { margin-top: 28px; text-align: center; }
.jage-credits__heading { margin-bottom: 14px; font-size: 14px; font-weight: bold; letter-spacing: 4px; text-align: center; color: var(--jage-ui-accent); }
.jage-credits__role { flex-direction: row; align-items: flex-start; flex-shrink: 0; margin-bottom: 16px; }
.jage-credits__job { width: 50%; margin-top: 3px; padding-right: 17px; font-size: 17px; text-align: right; opacity: 0.7; }
.jage-credits__people { width: 50%; padding-left: 17px; }
.jage-credits__name { margin-bottom: 3px; font-size: 21px; text-align: left; }
.jage-credits__line { margin-bottom: 5px; font-size: 21px; text-align: center; }
.jage-credits__engine { flex-shrink: 0; align-items: center; margin-top: 51px; margin-bottom: 150px; }
.jage-credits__made-with { margin-bottom: 14px; font-size: 15px; opacity: 0.7; }
.jage-credits__logo { width: 236px; height: 68px; flex-shrink: 0; background-scale: scale-to-fit; }
.jage-credits__required { max-width: 560px; margin-top: 28px; font-size: 14px; text-align: center; opacity: 0.7; }
@media (min-width: 1200px) and (min-height: 1000px) {
    .jage-credits__page { --jage-credits-speed: 60; --jage-scroll-fade: 105; }
    .jage-credits__title { margin-top: 87px; margin-bottom: 60px; font-size: 75px; letter-spacing: 16px; }
    .jage-credits__section { margin-bottom: 42px; }
    .jage-credits__section--plain { margin-top: 42px; }
    .jage-credits__heading { margin-bottom: 21px; font-size: 21px; letter-spacing: 6px; }
    .jage-credits__role { margin-bottom: 24px; }
    .jage-credits__job { margin-top: 5px; padding-right: 26px; font-size: 25px; }
    .jage-credits__people { padding-left: 26px; }
    .jage-credits__name { margin-bottom: 5px; font-size: 31px; }
    .jage-credits__line { margin-bottom: 8px; font-size: 31px; }
    .jage-credits__engine { margin-top: 76px; margin-bottom: 225px; }
    .jage-credits__made-with { margin-bottom: 21px; font-size: 22px; }
    .jage-credits__logo { width: 354px; height: 102px; }
    .jage-credits__required { max-width: 840px; margin-top: 42px; font-size: 21px; }
}
@media (max-width: 640px) {
    .jage-credits__title { margin-top: 84px; font-size: 32px; letter-spacing: 5px; }
    .jage-credits__heading { font-size: 13px; letter-spacing: 3px; }
    .jage-credits__role { flex-direction: column; align-items: stretch; }
    .jage-credits__job { width: 100%; margin-top: 0; margin-bottom: 1px; padding-right: 0; font-size: 14px; text-align: center; }
    .jage-credits__people { width: 100%; padding-left: 0; }
    .jage-credits__name { font-size: 20px; text-align: center; }
    .jage-credits__line { font-size: 18px; }
    .jage-credits__engine { margin-top: 20px; margin-bottom: 170px; }
    .jage-credits__logo { width: 208px; height: 60px; }
    .jage-credits__required { max-width: 90%; }
}
ListView { background-color: var(--jage-ui-bg); border-color: var(--jage-ui-border); border-width: 1px; overflow: hidden; }
.jage-list__item { padding: 2px 4px; color: var(--jage-ui-text); min-height: var(--jage-ui-control-height); }
.jage-list__item:hover { background-color: var(--jage-ui-control-hover); }
.jage-list__item:selected { background-color: var(--jage-ui-accent); }
Dropdown { flex-direction: row; align-items: center; background-color: var(--jage-ui-control); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); min-height: var(--jage-ui-control-height); padding: 0 4px; margin: 2px; }
.jage-dropdown__label { flex-grow: 1; }
.jage-dropdown__arrow { width: 8px; height: 8px; background-color: var(--jage-ui-text); }
.jage-drag-ghost { position: absolute; flex-direction: row; align-items: center; padding: 2px 6px; background-color: var(--jage-ui-panel); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); color: var(--jage-ui-text); }
.jage-drag-ghost--refused { opacity: 0.6; }
.jage-drag-ghost__verb { opacity: 0.6; }
.jage-drag-marker { position: absolute; border-color: var(--jage-ui-accent); border-width: 1px; border-radius: var(--jage-ui-radius); }
.jage-drag-marker--line { background-color: var(--jage-ui-accent); border-radius: 0; }
.jage-drag-marker--refused { border-color: var(--jage-ui-error); }
.jage-dropdown__popup { position: absolute; flex-direction: column; background-color: var(--jage-ui-panel); border-color: var(--jage-ui-border); border-width: 1px; overflow: hidden; }
.jage-dropdown__filter { background-color: var(--jage-ui-bg); color: var(--jage-ui-text); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); padding: 2px 6px; margin: 2px; min-height: var(--jage-ui-control-height); flex-shrink: 0; }
.jage-dropdown__filter--empty { color: var(--jage-ui-disabled); }
.jage-dropdown__list { flex-shrink: 1; min-height: 0px; }
.jage-dropdown__item--active { background-color: var(--jage-ui-accent); }
.jage-dropdown__empty { color: var(--jage-ui-disabled); padding: 4px 6px; }
.jage-menu-layer { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
.jage-menu-panel { position: absolute; left: 0; top: 0; padding: 4px 0; background-color: var(--jage-ui-panel); border-color: var(--jage-ui-border); border-width: 1px; border-radius: var(--jage-ui-radius); visibility: hidden; }
.jage-menu-panel--placed { visibility: visible; }
.jage-menu-panel__list { flex-shrink: 1; min-height: 0; }
.jage-menu-row { flex-direction: row; align-items: center; min-height: var(--jage-ui-control-height); color: var(--jage-ui-text); }
.jage-menu-row--lit { background-color: var(--jage-ui-accent); }
.jage-menu-row:disabled { opacity: 0.45; }
.jage-menu-row__check, .jage-menu-row__arrow { width: 12px; height: 12px; margin: 0 4px; flex-shrink: 0; }
.jage-menu-row__box { border-width: 1px; border-color: var(--jage-ui-text); }
.jage-menu-row__text { flex-grow: 1; white-space: nowrap; }
.jage-menu-row__shortcut { margin-left: 24px; white-space: nowrap; opacity: 0.6; }
.jage-menu-line { height: 1px; margin: 4px 0; background-color: var(--jage-ui-border); }
NumberField { min-height: var(--jage-ui-touch-height); }
.jage-number-pad { position: absolute; width: 280px; padding: var(--jage-ui-space); background-color: var(--jage-ui-panel); border-width: 1px; border-color: var(--jage-ui-border); border-radius: var(--jage-ui-radius); }
.jage-number-pad__value { min-height: var(--jage-ui-touch-height); color: var(--jage-ui-text); white-space: nowrap; }
.jage-number-pad__row { flex-direction: row; }
.jage-number-pad__key { flex-grow: 1; flex-basis: 0px; min-width: 0; min-height: var(--jage-ui-touch-height); padding: var(--jage-ui-space); }
.jage-number-pad--compact > .jage-number-pad__value { flex-grow: 1; flex-basis: 0px; min-height: 0; }
.jage-number-pad--compact > .jage-number-pad__row { flex-grow: 1; flex-basis: 0px; min-height: 0; }
.jage-number-pad--compact .jage-number-pad__key { min-height: 0; padding: 0; }
.jage-number-pad__value--selected, NumberField.jage-number-field--selected { background-color: var(--jage-ui-control-active); }
.jage-number-pad__value--refused { color: var(--jage-ui-error); border-color: var(--jage-ui-error); border-width: 1px; }
Image { min-width: 1px; min-height: 1px; }
InputGlyph { flex-shrink: 0; }
InputPrompt { flex-direction: row; align-items: center; }
)";

float ease(Easing e, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (e) { case Easing::Linear: return t; case Easing::EaseIn: return t * t; case Easing::EaseOut: return 1 - (1 - t) * (1 - t); default: return t < 0.5f ? 2 * t * t : 1 - (-2 * t + 2) * (-2 * t + 2) / 2; }
}
Color lerp(const Color& a, const Color& b, float t) { return Color{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
float lerpf(float a, float b, float t) { return a + (b - a) * t; }
Length lerpl(const Length& a, const Length& b, float t) { if (a.unit != b.unit || a.is_auto()) return b; return Length{b.unit, lerpf(a.value, b.value, t)}; }


std::vector<GradientStop> normalize_stops_for_blend(const BackgroundGradient& g) {
    std::vector<GradientStop> out = g.stops;
    const std::size_t n = out.size();
    if (n == 0) return out;
    if (!out[0].has_position) { out[0].position = 0.0f; out[0].has_position = true; out[0].is_px = false; }
    if (!out[n - 1].has_position) { out[n - 1].position = 1.0f; out[n - 1].has_position = true; out[n - 1].is_px = false; }
    std::size_t i = 0;
    while (i < n) {
        if (!out[i].has_position) {
            std::size_t j = i;
            while (j < n && !out[j].has_position) ++j;
            const float a = out[i - 1].position, b = out[j].position;
            const std::size_t span = j - (i - 1);
            for (std::size_t k = i; k < j; ++k) {
                out[k].position = a + (b - a) * static_cast<float>(k - (i - 1)) / static_cast<float>(span);
                out[k].has_position = true;
                out[k].is_px = false;
            }
            i = j;
        } else {
            ++i;
        }
    }
    for (std::size_t k = 1; k < n; ++k) if (out[k].position < out[k - 1].position) out[k].position = out[k - 1].position;
    return out;
}

Color sample_normalized_stops(const std::vector<GradientStop>& stops, float pos) {
    if (stops.empty()) return Color::transparent();
    if (pos <= stops.front().position) return stops.front().color;
    if (pos >= stops.back().position) return stops.back().color;
    for (std::size_t i = 1; i < stops.size(); ++i) {
        if (pos <= stops[i].position) {
            const float d = stops[i].position - stops[i - 1].position;
            const float u = d > 1e-6f ? (pos - stops[i - 1].position) / d : 1.0f;
            return lerp(stops[i - 1].color, stops[i].color, u);
        }
    }
    return stops.back().color;
}

BackgroundGradient blend_gradient(const BackgroundGradient& a, const BackgroundGradient& b, float t) {
    if (!a.valid() || !b.valid() || a.kind != b.kind) return t < 0.5f ? a : b;
    const auto has_px = [](const BackgroundGradient& g) { return std::any_of(g.stops.begin(), g.stops.end(), [](const GradientStop& s) { return s.has_position && s.is_px; }); };
    const bool paired = std::equal(a.stops.begin(), a.stops.end(), b.stops.begin(), b.stops.end(),
                                   [](const GradientStop& x, const GradientStop& y) { return x.has_position == y.has_position && (!x.has_position || x.is_px == y.is_px); });
    // a pixel and a fraction meet only with the box's size, which a style does not know
    if (!paired && (has_px(a) || has_px(b))) return t < 0.5f ? a : b;
    BackgroundGradient out = b;
    out.angle_deg = lerpf(a.angle_deg, b.angle_deg, t);
    if (a.to_x != b.to_x || a.to_y != b.to_y) { out.to_x = 0; out.to_y = 0; }
    out.center_x = lerpl(a.center_x, b.center_x, t);
    out.center_y = lerpl(a.center_y, b.center_y, t);
    if (paired) {
        for (std::size_t i = 0; i < out.stops.size(); ++i) {
            out.stops[i].color = lerp(a.stops[i].color, b.stops[i].color, t);
            out.stops[i].position = lerpf(a.stops[i].position, b.stops[i].position, t);
        }
        return out;
    }
    const std::vector<GradientStop> sa = normalize_stops_for_blend(a), sb = normalize_stops_for_blend(b);
    out.stops.clear();
    if (sa.size() == sb.size()) {
        out.stops.reserve(sa.size());
        for (std::size_t i = 0; i < sa.size(); ++i)
            out.stops.push_back(GradientStop{lerp(sa[i].color, sb[i].color, t), lerpf(sa[i].position, sb[i].position, t), true, false});
    } else {
        std::vector<float> positions;
        positions.reserve(sa.size() + sb.size());
        for (const GradientStop& s : sa) positions.push_back(s.position);
        for (const GradientStop& s : sb) positions.push_back(s.position);
        std::sort(positions.begin(), positions.end());
        positions.erase(std::unique(positions.begin(), positions.end(), [](float x, float y) { return std::fabs(x - y) < 1e-5f; }), positions.end());
        out.stops.reserve(positions.size());
        for (const float p : positions)
            out.stops.push_back(GradientStop{lerp(sample_normalized_stops(sa, p), sample_normalized_stops(sb, p), t), p, true, false});
    }
    return out;
}

void blend_box_shadows(std::vector<BoxShadow>& out, const std::vector<BoxShadow>& a, const std::vector<BoxShadow>& b, const Color& ca, const Color& cb, float t) {
    const std::size_t n = std::max(a.size(), b.size());
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const bool ha = i < a.size(), hb = i < b.size();
        const bool inset = hb ? b[i].inset : a[i].inset;
        BoxShadow sa = ha ? a[i] : BoxShadow{0, 0, 0, 0, Color::transparent(), true, inset};
        BoxShadow sb = hb ? b[i] : BoxShadow{0, 0, 0, 0, Color::transparent(), true, inset};
        if (!sa.has_color) { sa.color = ca; sa.has_color = true; }
        if (!sb.has_color) { sb.color = cb; sb.has_color = true; }
        if (ha && hb && sa.inset != sb.inset) { out[i] = t < 0.5f ? sa : sb; continue; }
        out[i] = BoxShadow{lerpf(sa.offset_x, sb.offset_x, t), lerpf(sa.offset_y, sb.offset_y, t),
                           std::max(0.0f, lerpf(sa.blur, sb.blur, t)), lerpf(sa.spread, sb.spread, t),
                           lerp(sa.color, sb.color, t), true, inset};
    }
}

// the animatable properties: blend `from` towards `to` for one property name
void blend_property(ComputedStyle& out, const ComputedStyle& from, const ComputedStyle& to, std::string_view property, float t) {
    if (property == "background-color") out.background_color = lerp(from.background_color, to.background_color, t);
    else if (property == "border-color") for (int i = 0; i < 4; ++i) out.border_color[i] = lerp(from.border_color[i], to.border_color[i], t);
    else if (property == "border-top-color") out.border_color[0] = lerp(from.border_color[0], to.border_color[0], t);
    else if (property == "border-right-color") out.border_color[1] = lerp(from.border_color[1], to.border_color[1], t);
    else if (property == "border-bottom-color") out.border_color[2] = lerp(from.border_color[2], to.border_color[2], t);
    else if (property == "border-left-color") out.border_color[3] = lerp(from.border_color[3], to.border_color[3], t);
    else if (property == "color") out.color = lerp(from.color, to.color, t);
    else if (property == "tint") out.tint = lerp(from.tint, to.tint, t);
    else if (property == "opacity") out.opacity = lerpf(from.opacity, to.opacity, t);
    else if (property == "width") out.width = lerpl(from.width, to.width, t);
    else if (property == "height") out.height = lerpl(from.height, to.height, t);
    else if (property == "left") out.left = lerpl(from.left, to.left, t);
    else if (property == "top") out.top = lerpl(from.top, to.top, t);
    else if (property == "font-size") out.font_size = lerpf(from.font_size, to.font_size, t);
    else if (property == "border-radius") for (int i = 0; i < 4; ++i) out.border_radius[i] = lerpf(from.border_radius[i], to.border_radius[i], t);
    else if (property == "padding") for (int i = 0; i < 4; ++i) out.padding[i] = lerpf(from.padding[i], to.padding[i], t);
    else if (property == "border-width") for (int i = 0; i < 4; ++i) out.border_width[i] = lerpf(from.border_width[i], to.border_width[i], t);
    else if (property == "rotate") out.rotate = lerpf(from.rotate, to.rotate, t);
    else if (property == "scale") { out.scale_x = lerpf(from.scale_x, to.scale_x, t); out.scale_y = lerpf(from.scale_y, to.scale_y, t); }
    else if (property == "translate") { out.translate_x = lerpl(from.translate_x, to.translate_x, t); out.translate_y = lerpl(from.translate_y, to.translate_y, t); }
    else if (property == "background-image") out.background_gradient = blend_gradient(from.background_gradient, to.background_gradient, t);
    else if (property == "box-shadow") blend_box_shadows(out.box_shadows, from.box_shadows, to.box_shadows, from.color, to.color, t);
    else if (property == "gap") { out.row_gap = lerpl(from.row_gap, to.row_gap, t); out.column_gap = lerpl(from.column_gap, to.column_gap, t); }
    else if (property == "row-gap") out.row_gap = lerpl(from.row_gap, to.row_gap, t);
    else if (property == "column-gap") out.column_gap = lerpl(from.column_gap, to.column_gap, t);
    else if (property == "aspect-ratio") out.aspect_ratio = (from.aspect_ratio > 0 && to.aspect_ratio > 0) ? lerpf(from.aspect_ratio, to.aspect_ratio, t) : to.aspect_ratio;
}
bool property_differs(const ComputedStyle& a, const ComputedStyle& b, std::string_view property) {
    if (property == "background-color") return !(a.background_color == b.background_color);
    if (property == "border-color") for (int i = 0; i < 4; ++i) if (!(a.border_color[i] == b.border_color[i])) return true;
    if (property == "border-top-color") return !(a.border_color[0] == b.border_color[0]);
    if (property == "border-right-color") return !(a.border_color[1] == b.border_color[1]);
    if (property == "border-bottom-color") return !(a.border_color[2] == b.border_color[2]);
    if (property == "border-left-color") return !(a.border_color[3] == b.border_color[3]);
    if (property == "color") return !(a.color == b.color);
    if (property == "tint") return !(a.tint == b.tint);
    if (property == "opacity") return a.opacity != b.opacity;
    if (property == "width") return !(a.width == b.width);
    if (property == "height") return !(a.height == b.height);
    if (property == "left") return !(a.left == b.left);
    if (property == "top") return !(a.top == b.top);
    if (property == "font-size") return a.font_size != b.font_size;
    if (property == "border-radius") for (int i = 0; i < 4; ++i) if (a.border_radius[i] != b.border_radius[i]) return true;
    if (property == "padding") for (int i = 0; i < 4; ++i) if (a.padding[i] != b.padding[i]) return true;
    if (property == "border-width") for (int i = 0; i < 4; ++i) if (a.border_width[i] != b.border_width[i]) return true;
    if (property == "rotate") return a.rotate != b.rotate;
    if (property == "scale") return a.scale_x != b.scale_x || a.scale_y != b.scale_y;
    if (property == "translate") return !(a.translate_x == b.translate_x) || !(a.translate_y == b.translate_y);
    if (property == "background-image") return !(a.background_gradient == b.background_gradient);
    if (property == "box-shadow") return !(a.box_shadows == b.box_shadows);
    if (property == "gap") return !(a.row_gap == b.row_gap) || !(a.column_gap == b.column_gap);
    if (property == "row-gap") return !(a.row_gap == b.row_gap);
    if (property == "column-gap") return !(a.column_gap == b.column_gap);
    if (property == "aspect-ratio") return a.aspect_ratio != b.aspect_ratio;
    return false;
}
std::string number_text(double v) {
    char buf[64];
    const auto r = v == std::floor(v) && std::fabs(v) < 1e15 ? std::to_chars(buf, buf + sizeof buf, static_cast<long long>(v)) : std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general, 6);
    return std::string(buf, r.ptr);
}
// a bound field's text reads back as the same value: an integer's digits, a float's shortest digits when it is one with a fraction, else the double's
std::string exact_number_text(const core::json::Value& v) {
    if (v.type() == core::json::Type::Int) {
        char buf[32];
        const auto r = v.is_unsigned_int() ? std::to_chars(buf, buf + sizeof buf, v.as_uint()) : std::to_chars(buf, buf + sizeof buf, v.as_int());
        return std::string(buf, r.ptr);
    }
    const double d = v.as_double();
    const auto f = static_cast<float>(d);
    return static_cast<double>(f) == d && d != std::floor(d) ? core::json::shortest_number(f) : core::json::shortest_number(d);
}
// an attribute's number in any locale; the fallback when it is absent or not a finite number
double attr_double(const Element& e, std::string_view name, double fallback) {
    double d = 0;
    return core::json::read_number(e.attribute(name), d) ? d : fallback;
}
float attr_float(const Element& e, std::string_view name, float fallback) {
    const double d = attr_double(e, name, static_cast<double>(fallback));
    return std::fabs(d) <= 3.4028234663852886e38 ? static_cast<float>(d) : fallback;
}

// an attribute's value read in place, empty when absent
constexpr std::string_view kFilterText = "Type to filter...";
std::string_view attribute_view(const Element& e, std::string_view key) { const auto it = e.attributes().find(key); return it == e.attributes().end() ? std::string_view() : std::string_view(it->second); }
// the first word of the table without the attribute, `otherwise` for a text the table lacks
template <class E> E word_of(const Element& e, std::string_view attribute, std::span<const WordValue> words, E otherwise) {
    const auto it = e.attributes().find(attribute);
    return static_cast<E>(it == e.attributes().end() ? words.front().value : word_value(words, it->second, static_cast<std::uint8_t>(otherwise)));
}
ScrollMode scroll_mode_of(const Element& e) { return word_of(e, "mode", scroll_mode_words(), ScrollMode::Vertical); }
TouchScrollMode touch_scroll_of(const Element& e) { return word_of(e, "touch-scroll-type", touch_scroll_words(), TouchScrollMode::Unrestricted); }
ButtonNavigation navigation_of(const Element& e) { return static_cast<ButtonNavigation>(word_value(navigation_words(), attribute_view(e, "navigation"), 0)); }

Element* child_with_class(Element& e, std::string_view c) { for (const ElementPtr& k : e.children()) if (k->has_class(c)) return k.get(); return nullptr; }
bool is_enabled_in_tree(const Element* e) {
    for (const Element* p = e; p != nullptr; p = p->parent()) if (!p->enabled()) return false;
    return e != nullptr;
}
bool is_visible_in_tree(const Element* e) {
    for (const Element* p = e; p != nullptr; p = p->parent())
        if (!p->placement_visible() || p->style().display == Display::None || p->style().visibility == Visibility::Hidden) return false;
    return e != nullptr;
}
bool is_interactive_in_tree(const Element* e) {
    for (const Element* p = e; p != nullptr; p = p->parent())
        if (!p->enabled() || !p->placement_visible() || p->style().display == Display::None || p->style().visibility == Visibility::Hidden) return false;
    return e != nullptr;
}
bool has_dropdown_popup(const Element& root, const Element& dd) {
    const std::string owner = std::to_string(dd.id());
    for (const ElementPtr& c : root.children())
        if (c->has_class("jage-dropdown__popup") && c->attribute("data-owner") == owner) return true;
    return false;
}
float px_of(const Length& l) { return l.unit == LengthUnit::Px ? l.value : 0; }

// a view whose theme sets --jage-scroller-mode: overlay (macOS style): its scrollers lie over the content and take no room from it
bool overlay_scrollers(const Element& view) {
    if (const auto& vars = view.style().variables)
        if (const auto it = vars->find("--jage-scroller-mode"); it != vars->end()) return it->second.find("overlay") != std::string::npos;
    return false;
}

// A scroll view's viewport and what scrolls in it: the view's inner box less its shown scrollers (none under overlay scrollers), the
// content's box with what overflows it (the extent a ScrollView scrolls), and the scrollable lengths.
struct ScrollRange { float view_w = 0, view_h = 0, content_w = 0, content_h = 0, max_x = 0, max_y = 0; };
ScrollRange scroll_range(Element& view) {
    ScrollRange r;
    Element* content = child_with_class(view, "jage-scroll__content");
    if (content == nullptr) return r;
    const auto shown = [&](const char* axis) -> const Element* { Element* bar = child_with_class(view, axis); return bar != nullptr && bar->style().display != Display::None ? bar : nullptr; };
    const bool overlay = overlay_scrollers(view);
    const Element* vbar = overlay ? nullptr : shown("jage-scroller--vertical");
    const Element* hbar = overlay ? nullptr : shown("jage-scroller--horizontal");
    r.view_w = std::max(0.0f, view.box().rect.width - view.style().horizontal_padding_border() - (vbar != nullptr ? vbar->box().rect.width : 0.0f));
    r.view_h = std::max(0.0f, view.box().rect.height - view.style().vertical_padding_border() - (hbar != nullptr ? hbar->box().rect.height : 0.0f));
    // the content's box and its children's, the content's end padding once a child overflows it
    const LayoutBox& c = content->box();
    const ComputedStyle& cs = content->style();
    float right = 0, bottom = 0;
    for (const ElementPtr& k : content->children()) {
        if (k->style().display == Display::None) continue;
        right = std::max(right, k->box().rect.x + k->box().rect.width);
        bottom = std::max(bottom, k->box().rect.y + k->box().rect.height);
    }
    r.content_w = right > c.rect.width ? right + cs.padding[1] + cs.border_width[1] : c.rect.width;
    r.content_h = bottom > c.rect.height ? bottom + cs.padding[2] + cs.border_width[2] : c.rect.height;
    r.max_x = std::max(0.0f, r.content_w - r.view_w);
    r.max_y = std::max(0.0f, r.content_h - r.view_h);
    return r;
}

// A scroll view's viewport height: its inner box less a shown horizontal scroller, none under overlay scrollers (no walk over the content).
float viewport_height(const Element& view) {
    float h = view.box().rect.height - view.style().vertical_padding_border();
    if (overlay_scrollers(view)) return std::max(0.0f, h);
    for (const ElementPtr& c : view.children()) if (c->style().display != Display::None && c->has_class("jage-scroller--horizontal")) h -= c->box().rect.height;
    return std::max(0.0f, h);
}

// how far below a view's viewport top a followed list's rows start while the view is not scrolled, from layout rects
double rows_top_in_view(const Element& list, const Element& view) {
    double offset = static_cast<double>(list.style().padding[0] + list.style().border_width[0]) - static_cast<double>(view.style().padding[0] + view.style().border_width[0]);
    for (const Element* p = &list; p != &view && p != nullptr; p = p->parent()) offset += static_cast<double>(p->box().rect.y);
    return offset;
}

constexpr float kTouchDeadZone = 8.0f;        // pixels a touch travels before it drags the content
constexpr float kVelocityDecay = 0.0198f;     // seconds: the speed estimate's decay time, derived in manual 13
constexpr float kVelocityPull = 0.843f;       // the newest move's share of the speed estimate, derived in manual 13
constexpr float kGlideStop = 5.0f;            // pixels a second under which a glide stops
constexpr float kSpringStop = 1.0f;           // pixels a second under which a spring back stops
constexpr float kElasticMargin = 1.0f;        // pixels a drag's start stays inside the hard limits

// a critically damped spring of frequency 2 / smooth_time (Lowe, Game Programming Gems 4, 2004, 1.10, equations 4 and 5)
float smooth_damp(float current, float target, float& velocity, float smooth_time, float dt) {
    if (dt == 0) return current;
    const float omega = 2.0f / std::max(smooth_time, 1e-4f);
    const float y = omega * dt;
    const float decay = 1.0f / (1.0f + y + 0.48f * y * y + 0.235f * y * y * y);
    const float offset = current - target;
    const float kick = (velocity + omega * offset) * dt;
    const float next = target + (offset + kick) * decay;
    velocity = (velocity - omega * kick) * decay;
    if ((target > current && next > target) || (target < current && next < target)) {
        velocity = 0;
        return target;
    }
    return next;
}

// an elastic axis: its soft limits and the distance s from each soft to its hard limit (one viewport)
struct ElasticAxis { float low = 0, high = 0, span = 0; };

// an excess x past a soft limit shows as s x / (s + x), which never reaches s
float elastic_shown(float excess, float span) { return span * excess / (span + excess); }
// the inverse: the excess that a content shown y past a soft limit stands for
float elastic_excess(float shown, float span) { return span * shown / (span - shown); }

// a drag of the given travel from a start offset: a start past a limit becomes its excess first, then start - travel is shown
float elastic_drag(const ElasticAxis& axis, float start, float travel) {
    if (axis.span <= kElasticMargin) return std::clamp(start - travel, axis.low, axis.high);
    const float reach = axis.span - kElasticMargin;
    float loose = start;
    if (start > axis.high) loose = axis.high + elastic_excess(std::min(start - axis.high, reach), axis.span);
    else if (start < axis.low) loose = axis.low - elastic_excess(std::min(axis.low - start, reach), axis.span);
    loose -= travel;
    if (loose > axis.high) return axis.high + elastic_shown(loose - axis.high, axis.span);
    if (loose < axis.low) return axis.low - elastic_shown(axis.low - loose, axis.span);
    return loose;
}
}  // namespace

std::string_view default_stylesheet() noexcept { return kDefaultSheet; }

Document::Document() : root_(make_element("VisualElement")) {
    root_->attach(this);
    std::vector<StyleIssue> issues;
    Stylesheet defaults;
    (void)defaults.parse(kDefaultSheet, issues, "jage-default");
    sheets_.push_back(std::move(defaults));
    collect_variables();
    root_->set_name("document");
}

std::unique_ptr<Document> Document::copy_for_load() const {
    auto d = std::make_unique<Document>();
    std::unordered_map<const Element*, Element*> copies;
    d->root_ = root_->clone(copies);
    d->root_->attach(d.get());
    d->name_ = name_;
    d->sheets_ = sheets_;
    d->stylesheet_paths_ = stylesheet_paths_;
    ++d->sheets_revision_;
    d->media_ = media_;
    d->media_active_.clear();
    d->media_variables_.clear();
    d->collect_variables();
    d->width_ = width_;
    d->height_ = height_;
    d->pixel_grid_ = pixel_grid_;
    d->safe_insets_ = safe_insets_;
    d->locale_set_ = locale_set_;
    d->localization_ = localization_;
    *d->warned_issues_ = *warned_issues_;
    for (const auto& [e, items] : list_items_)
        if (const auto it = copies.find(e); it != copies.end()) d->list_items_.emplace(it->second, items);
    d->root_->mark_style_dirty();
    d->root_->mark_layout_dirty();
    return d;
}

void Document::collect_variables() {
    variables_.clear();
    for (std::size_t si = 0; si < sheets_.size(); ++si) {
        const auto& own = si < media_variables_.size() && !media_variables_[si].empty() ? media_variables_[si] : sheets_[si].variables();
        for (const auto& [k, v] : own) variables_[k] = v;
    }
}
namespace {
struct DocumentLifetimeWatch {
    const Document* document = nullptr;
    bool alive = true;
    DocumentLifetimeWatch* previous = nullptr;
};
constinit thread_local DocumentLifetimeWatch* g_document_watch = nullptr;
struct DocumentLifetimeScope {
    explicit DocumentLifetimeScope(const Document& doc) noexcept : watch{&doc, true, g_document_watch} { g_document_watch = &watch; }
    ~DocumentLifetimeScope() { g_document_watch = watch.previous; }
    DocumentLifetimeScope(const DocumentLifetimeScope&) = delete;
    DocumentLifetimeScope& operator=(const DocumentLifetimeScope&) = delete;
    [[nodiscard]] bool alive() const noexcept { return watch.alive; }
    DocumentLifetimeWatch watch;
};
}  // namespace

Document::~Document() {
    for (DocumentLifetimeWatch* watch = g_document_watch; watch != nullptr; watch = watch->previous) if (watch->document == this) watch->alive = false;
    release_all_localized_assets(false);
    menu_.dropped();
    focused_ = nullptr;
    sync_secure_input();
    root_->attach(nullptr);
}

namespace {
std::string issue_text(std::string_view source, int line, std::string_view message) {
    std::string text(source);
    if (line > 0) text += ":" + std::to_string(line);
    text += ": ";
    text += message;
    return text;
}
}  // namespace

void Document::add_issue(DocumentIssue issue) {
    std::string text = issue_text(issue.source, issue.line, issue.message);
    if (warned_issues_->insert(text).second && warns_) core::emit(core::Severity::Warning, "ui", text);
    issues_.push_back(std::move(issue));
}

void Document::add_restyle_issue(DocumentIssue issue) {
    if (style_asked_) return;
    const bool listed = std::ranges::any_of(issues_, [&](const DocumentIssue& i) { return i.line == issue.line && i.source == issue.source && i.message == issue.message; });
    if (!listed) add_issue(std::move(issue));
}

// A sheet read again: what it no longer has may be warned about when it comes back.
void Document::forget_cured_warnings(std::string_view name, const std::vector<StyleIssue>& issues) {
    std::unordered_set<std::string> still;
    for (const StyleIssue& i : issues) still.insert(issue_text(name, i.line, i.message));
    const std::string of = std::string(name) + ":";
    std::erase_if(*warned_issues_, [&](const std::string& text) { return text.starts_with(of) && !still.contains(text); });
}

bool Document::load_markup(std::string_view source, std::string_view name, const FileResolver& resolver) {
    MarkupDocument md;
    const bool ok = parse_markup(source, md, name);
    for (const MarkupIssue& i : md.issues) add_issue(DocumentIssue{std::string(name), i.line, i.message});
    if (!ok) return false;
    if (!name.empty()) name_ = std::string(name);
    Element* old_root = root_.get();
    {
        forgetting_.push_back(old_root);
        struct UnloadGuard { std::vector<Element*>& stack; ~UnloadGuard() { stack.pop_back(); } } guard{forgetting_};
        (void)release_inactive(old_root);
    }
    release_all_localized_assets(false);
    number_field_ = number_popup_ = nullptr;
    menu_.dropped();
    root_->attach(nullptr);
    root_ = std::move(md.root);
    root_->attach(this);
    active_transitions_ = 0;
    ++tree_revision_;
    hover_lost_ = hover_lost_ || hovered_ != nullptr;
    hovered_ = focused_ = rests_on_ = nullptr;
    rest_known_ = false;
    sync_secure_input();
    for (PointerState& ps : pointers_) { const unsigned depth = ps.dispatches; const std::uint32_t id = ps.id; ps = {}; ps.dispatches = depth; ps.id = id; }
    touch_scrolls_.clear();
    list_items_.clear();
    scrolled_at_.clear();
    glides_.clear();
    hide_tooltip();
    localization_dirty_ = true;
    markup_stylesheets_ = md.stylesheets;
    for (const std::string& path : md.stylesheets) {
        if (const auto it = std::find(stylesheet_paths_.begin(), stylesheet_paths_.end(), path); it != stylesheet_paths_.end()) stylesheet_paths_.erase(it);
        stylesheet_paths_.push_back(path);
        std::string text;
        if (resolver && resolver(path, text)) (void)add_stylesheet(text, path);
        else add_issue(DocumentIssue{std::string(name), 0, "stylesheet not found: " + path});
    }
    std::vector<Element*> credits;
    root_->query("Credits", credits);
    std::erase_if(credits, [](const Element* e) { while (e != nullptr && e->type() != "Template") e = e->parent(); return e != nullptr; });
    for (Element* e : credits) {
        std::string problem;
        fill_credits(*e, resolver, problem);
        if (!problem.empty()) add_issue(DocumentIssue{std::string(name), 0, problem});
        glides_[e->child(0)] = Glide{};
        localization_version_ = 0;
    }
    root_->mark_style_dirty();
    return true;
}

std::size_t Document::find_stylesheet(std::string_view name, core::ContentHash hash) const noexcept {
    if (!hash.valid()) return sheets_.size();
    for (std::size_t si = 1; si < sheets_.size(); ++si) if (sheets_[si].name() == name && sheets_[si].content_hash() == hash) return si;
    return sheets_.size();
}

void Document::move_stylesheet_to_end(std::size_t index) {
    if (index + 1 >= sheets_.size()) return;
    const auto at = static_cast<std::ptrdiff_t>(index);
    std::rotate(sheets_.begin() + at, sheets_.begin() + at + 1, sheets_.end());
    if (media_active_.size() == sheets_.size()) std::rotate(media_active_.begin() + at, media_active_.begin() + at + 1, media_active_.end());
    else media_active_.clear();
    if (media_variables_.size() == sheets_.size()) std::rotate(media_variables_.begin() + at, media_variables_.begin() + at + 1, media_variables_.end());
    else media_variables_.clear();
    ++sheets_revision_;
    drop_matches();
    collect_variables();
    root_->mark_style_dirty();
}

bool Document::add_stylesheet(std::string_view source, std::string_view name) {
    const core::ContentHash hash = core::content_hash(source);
    if (const std::size_t existing = find_stylesheet(name, hash); existing < sheets_.size()) {
        const bool ok = sheets_[existing].valid();
        move_stylesheet_to_end(existing);
        return ok;
    }
    Stylesheet sheet;
    std::vector<StyleIssue> issues;
    const bool ok = sheet.parse(source, issues, name);
    for (const StyleIssue& i : issues) add_issue(DocumentIssue{std::string(name), i.line, i.message});
    prewarm_sheet_sounds(sheet);
    sheets_.push_back(std::move(sheet));
    ++sheets_revision_;
    drop_matches();
    collect_variables();
    root_->mark_style_dirty();
    return ok;
}

void Document::add_stylesheet(Stylesheet sheet) {
    if (const std::size_t existing = find_stylesheet(sheet.name(), sheet.content_hash()); existing < sheets_.size()) {
        move_stylesheet_to_end(existing);
        return;
    }
    prewarm_sheet_sounds(sheet);
    sheets_.push_back(std::move(sheet));
    ++sheets_revision_;
    drop_matches();
    collect_variables();
    root_->mark_style_dirty();
}
bool Document::replace_stylesheet(std::string_view name, std::string_view source) {
    std::size_t at = sheets_.size();
    for (std::size_t si = sheets_.size(); si-- > 1;)
        if (sheets_[si].name() == name) { at = si; break; }
    if (at == sheets_.size()) { (void)add_stylesheet(source, name); return true; }
    if (sheets_[at].content_hash() == core::content_hash(source)) return true;
    Stylesheet sheet;
    std::vector<StyleIssue> issues;
    const bool ok = sheet.parse(source, issues, name);
    forget_cured_warnings(name, issues);
    for (const StyleIssue& i : issues) add_issue(DocumentIssue{std::string(name), i.line, i.message});
    const bool unusable = sheet.rules().empty() && sheet.scopes().empty() && sheet.variables().empty();
    if (!ok && (unusable || std::ranges::any_of(issues, [](const StyleIssue& i) { return i.message.starts_with("unterminated "); }))) return false;
    prewarm_sheet_sounds(sheet);
    sheets_[at] = std::move(sheet);
    sheets_changed();
    return true;
}

std::size_t Document::remove_stylesheet(std::string_view name, bool keep_last) {
    std::size_t removed = 0;
    bool kept = !keep_last;
    for (std::size_t si = sheets_.size(); si-- > 1;) {
        if (sheets_[si].name() != name) continue;
        if (!kept) { kept = true; continue; }
        sheets_.erase(sheets_.begin() + static_cast<std::ptrdiff_t>(si));
        ++removed;
    }
    if (!keep_last) std::erase(stylesheet_paths_, name);
    if (removed != 0) sheets_changed();
    return removed;
}

void Document::sheets_changed() {
    media_active_.clear();
    media_variables_.clear();
    ++sheets_revision_;
    drop_matches();
    collect_variables();
    root_->mark_style_dirty();
}
// the kept matches point into the sheets, which an added sheet may move
void Document::drop_matches() { root_->visit([](Element& e) { e.matches_.clear(); e.match_epoch_ = 0; }); }

void Document::set_ui_profile(std::string_view profile) { media_.profile = std::string(profile); root_->mark_style_dirty(); }
void Document::set_media_platform(std::string_view platform) { media_.platform = std::string(platform); root_->mark_style_dirty(); }
void Document::set_media_locale(std::string_view locale) { media_.locale = std::string(locale); locale_set_ = true; root_->mark_style_dirty(); }

// Evaluates every @media condition against the context; a change of any outcome restyles the document.
void Document::refresh_media() {
    MediaContext next = media_;
    next.width = width_;
    next.height = height_;
    next.safe_area = safe_insets_;
    if (!locale_set_ && localization_) next.locale = std::string(localization_->current_language());
    next.right_to_left = localization_ ? localization_->is_right_to_left() : root_->style().direction == TextDirection::Rtl;
    std::vector<std::vector<std::uint8_t>>& active = media_active_next_;
    active.resize(sheets_.size());
    for (std::size_t si = 0; si < sheets_.size(); ++si) {
        const Stylesheet& sheet = sheets_[si];
        active[si].assign(sheet.media().size(), 0);
        for (std::size_t m = 0; m < sheet.media().size(); ++m) active[si][m] = media_matches(sheet.media()[m], next) ? 1 : 0;
    }
    media_ = std::move(next);
    // move_stylesheet_to_end rotates media_active_ and media_variables_ with sheets_, so an unchanged active set keeps its variables
    if (active == media_active_) return;
    std::swap(media_active_, media_active_next_);
    ++media_generation_;
    std::vector<std::map<std::string, std::string>> variables(sheets_.size());
    for (std::size_t si = 0; si < sheets_.size(); ++si) {
        const Stylesheet& sheet = sheets_[si];
        bool any = false;
        for (const MediaVariables& mv : sheet.media_variables()) if (media_active_[si][static_cast<std::size_t>(mv.media)] != 0) any = true;
        if (!any) continue;
        variables[si] = sheet.variables();
        for (const MediaVariables& mv : sheet.media_variables()) if (media_active_[si][static_cast<std::size_t>(mv.media)] != 0) for (const auto& [k, v] : mv.values) variables[si][k] = v;
    }
    media_variables_ = std::move(variables);
    collect_variables();
    root_->mark_style_dirty();
}

void Document::match_rules(const Element& e, std::vector<StyleMatch>& out) {
    if (media_active_.size() != sheets_.size()) refresh_media();
    (void)collect_matches(e, out);
}

void Document::build_rule_index() {
    rule_index_ = RuleIndex{};
    rule_index_.revision = sheets_revision_;
    for (std::uint32_t si = 0; si < sheets_.size(); ++si) {
        for (std::uint32_t li = 0; li < 2; ++li) {
            const std::vector<Rule>& list = li == 0 ? sheets_[si].scopes() : sheets_[si].rules();
            for (std::uint32_t ri = 0; ri < list.size(); ++ri) {
                for (std::uint32_t k = 0; k < list[ri].selectors.size(); ++k) {
                    const Selector& sel = list[ri].selectors[k];
                    if (sel.parts.empty()) continue;
                    const SimpleSelector& last = sel.parts.back();
                    const IndexedSelector entry{si, li, ri, k, sel.specificity()};
                    if (!last.name.empty()) rule_index_.by_name[last.name].push_back(entry);
                    else if (!last.classes.empty()) rule_index_.by_class[last.classes.front()].push_back(entry);
                    else if (!last.type.empty() && last.type != "*") rule_index_.by_type[last.type].push_back(entry);
                    else rule_index_.rest.push_back(entry);
                    rule_index_.subject_pseudo |= last.pseudo;
                    for (const std::string& c : last.classes) rule_index_.subject_classes.insert(c);
                    if (!last.name.empty()) rule_index_.subject_names.insert(last.name);
                    // the keys of the parts to the left: a change of one on an ancestor can change what the subject matches
                    std::uint32_t depth = 0;
                    bool bounded = true;
                    for (std::size_t k2 = sel.parts.size() - 1; k2-- > 0;) {
                        bounded = bounded && sel.child_combinator[k2];
                        ++depth;
                        const SimpleSelector& part = sel.parts[k2];
                        const AncestorPart ap{&part, &last, bounded ? depth : 0};
                        for (int b = 0; b < 8; ++b) if ((part.pseudo & (1u << b)) != 0) rule_index_.ancestor_pseudo[static_cast<std::size_t>(b)].push_back(ap);
                        for (const std::string& c : part.classes) rule_index_.ancestor_classes[c].push_back(ap);
                        if (!part.name.empty()) rule_index_.ancestor_names[part.name].push_back(ap);
                    }
                }
            }
        }
    }
}

namespace {
// Whether `e` matches the part with the changed state bits, classes or name left out: then it is an ancestor that part can stand for.
bool part_holds(const SimpleSelector& p, const Element& e, std::uint8_t pseudo, std::span<const std::string> changed_classes, bool name) {
    if (!p.type.empty() && p.type != "*" && p.type != e.type()) return false;
    if (!name && !p.name.empty() && p.name != e.name()) return false;
    for (const std::string& c : p.classes) if (!e.has_class(c) && std::find(changed_classes.begin(), changed_classes.end(), c) == changed_classes.end()) return false;
    const std::uint8_t want = static_cast<std::uint8_t>(p.pseudo & ~pseudo);
    if (want == 0) return true;
    std::uint8_t state = e.pseudo();
    if (e.parent() == nullptr) state |= static_cast<std::uint8_t>(Pseudo::Root);
    if (!e.has_pseudo(Pseudo::Disabled)) state |= static_cast<std::uint8_t>(Pseudo::Enabled);
    return (state & want) == want;
}
}  // namespace

// Marks the descendants of `e` that a selector with the changed key on an ancestor part can match: each at most its depth down.
void Document::reach(Element& e, std::span<const AncestorPart> parts, std::uint8_t pseudo, std::span<const std::string> classes, bool name) {
    std::vector<AncestorPart>& live = reach_parts_;
    live.clear();
    std::uint32_t deepest = 1;
    bool unbounded = false;
    for (const AncestorPart& ap : parts) {
        if (!part_holds(*ap.part, e, pseudo, classes, name)) continue;
        bool known = false;
        for (const AncestorPart& l : live) if (l.depth == ap.depth && *l.subject == *ap.subject) known = true;
        if (known) continue;
        live.push_back(ap);
        if (ap.depth == 0) unbounded = true; else deepest = std::max(deepest, ap.depth);
    }
    if (live.empty()) return;
    const auto walk = [&](auto&& self, Element& at, std::uint32_t level) -> void {
        for (const ElementPtr& child : at.children()) {
            for (const AncestorPart& ap : live) if ((ap.depth == 0 || level <= ap.depth) && simple_matches(*ap.subject, *child)) { child->mark_restyle(Element::Restyle::Match); break; }
            if (unbounded || level < deepest) self(self, *child, level + 1);
        }
    };
    walk(walk, e, 1);
}

void Document::restyle_state(Element& e, std::uint8_t changed) {
    if ((changed & static_cast<std::uint8_t>(Pseudo::Disabled)) != 0) changed |= static_cast<std::uint8_t>(Pseudo::Enabled);
    if (rule_index_.revision != sheets_revision_) build_rule_index();
    // a disabled control's dimming reads its own state, so a change of it always styles the element
    if ((changed & rule_index_.subject_pseudo) != 0 || (changed & static_cast<std::uint8_t>(Pseudo::Disabled)) != 0) e.mark_restyle(Element::Restyle::Match);
    for (std::size_t b = 0; b < 8; ++b) if ((changed & (1u << b)) != 0 && !rule_index_.ancestor_pseudo[b].empty()) reach(e, rule_index_.ancestor_pseudo[b], changed, {}, false);
}

// Every class that changed at once is left out of each part: with one left in, a part could fail on a class it lost in the same write.
void Document::restyle_classes(Element& e, std::span<const std::string> changed) {
    if (rule_index_.revision != sheets_revision_) build_rule_index();
    for (const std::string& c : changed) {
        if (rule_index_.subject_classes.contains(c)) e.mark_restyle(Element::Restyle::Match);
        if (const auto it = rule_index_.ancestor_classes.find(c); it != rule_index_.ancestor_classes.end()) reach(e, it->second, 0, changed, false);
    }
}

void Document::restyle_name(Element& e, std::string_view name) {
    if (rule_index_.revision != sheets_revision_) build_rule_index();
    if (rule_index_.subject_names.contains(name)) e.mark_restyle(Element::Restyle::Match);
    if (const auto it = rule_index_.ancestor_names.find(name); it != rule_index_.ancestor_names.end()) reach(e, it->second, 0, {}, true);
}

std::uint64_t Document::collect_matches(const Element& e, std::vector<StyleMatch>& out) {
    out.clear();
    if (rule_index_.revision != sheets_revision_) build_rule_index();
    const auto list_of = [&](const IndexedSelector& c) -> const std::vector<Rule>& { return c.list == 0 ? sheets_[c.sheet].scopes() : sheets_[c.sheet].rules(); };
    std::vector<IndexedSelector>& hits = style_hits_;
    hits.clear();
    std::uint64_t tried = 0;
    const auto consider = [&](const std::vector<IndexedSelector>& candidates) {
        for (const IndexedSelector& c : candidates) {
            const Rule& r = list_of(c)[c.rule];
            if (r.media >= 0 && media_active_[c.sheet][static_cast<std::size_t>(r.media)] == 0) continue;
            ++tried;
            if (selector_matches(r.selectors[c.selector], e)) hits.push_back(c);
        }
    };
    const auto lookup = [&](const SelectorBucket& bucket, std::string_view key) { if (const auto it = bucket.find(key); it != bucket.end()) consider(it->second); };
    if (!e.name().empty()) lookup(rule_index_.by_name, e.name());
    const std::vector<std::string>& classes = e.classes();
    for (auto c = classes.begin(); c != classes.end(); ++c) if (std::find(classes.begin(), c, *c) == c) lookup(rule_index_.by_class, *c);  // a class named twice is looked up once
    lookup(rule_index_.by_type, e.type());
    consider(rule_index_.rest);
    // back into the plain loop's order: sheet, scopes before rules, rule; one match per rule at its highest specificity
    std::sort(hits.begin(), hits.end(), [](const IndexedSelector& a, const IndexedSelector& b) { return a.sheet != b.sheet ? a.sheet < b.sheet : a.list != b.list ? a.list < b.list : a.rule != b.rule ? a.rule < b.rule : a.specificity > b.specificity; });
    for (std::size_t h = 0; h < hits.size(); ++h) {
        if (h > 0 && hits[h].sheet == hits[h - 1].sheet && hits[h].list == hits[h - 1].list && hits[h].rule == hits[h - 1].rule) continue;
        const Rule& r = list_of(hits[h])[hits[h].rule];
        out.push_back(StyleMatch{hits[h].specificity, r.order, hits[h].sheet, static_cast<std::uint32_t>(out.size()), &r});
    }
    // the default sheet (0) is the lowest origin; the push index breaks a tie as a stable sort would, without its buffer
    std::sort(out.begin(), out.end(), [](const StyleMatch& a, const StyleMatch& b) { const bool aa = a.sheet != 0, ba = b.sheet != 0; return aa != ba ? ba : a.specificity != b.specificity ? a.specificity < b.specificity : a.sheet != b.sheet ? a.sheet < b.sheet : a.order != b.order ? a.order < b.order : a.push < b.push; });
    return tried;
}

namespace {
void reset_style_for_cascade(ComputedStyle& s, const ComputedStyle* parent) {
    s.display = Display::Flex;
    s.position = Position::Relative;
    s.width = s.height = s.min_width = s.min_height = s.max_width = s.max_height = Length{};
    s.left = s.top = s.right = s.bottom = Length{};
    for (int i = 0; i < 4; ++i) {
        s.margin[i] = Length::px(0);
        s.padding[i] = 0;
        s.padding_declared[i] = Length::px(0);
        s.border_width[i] = 0;
        s.border_radius[i] = 0;
        s.border_color[i] = Color::transparent();
        s.background_slice[i] = 0;
    }
    s.background_slice_set = false;
    s.flex_direction = FlexDirection::Column;
    s.flex_wrap = FlexWrap::NoWrap;
    s.justify_content = Justify::FlexStart;
    s.align_items = Align::Stretch;
    s.align_self = Align::Auto;
    s.align_content = AlignContent::Stretch;
    s.flex_grow = 0;
    s.flex_shrink = 1;
    s.flex_basis = Length{};
    s.aspect_ratio = 0;
    s.row_gap = Length::px(0);
    s.column_gap = Length::px(0);
    if (!s.grid_template_columns.before.empty()) s.grid_template_columns.before.clear();
    if (!s.grid_template_columns.repeat_tracks.empty()) s.grid_template_columns.repeat_tracks.clear();
    if (!s.grid_template_columns.after.empty()) s.grid_template_columns.after.clear();
    s.grid_template_columns.auto_repeat = GridRepeatMode::None;
    if (!s.grid_template_rows.before.empty()) s.grid_template_rows.before.clear();
    if (!s.grid_template_rows.repeat_tracks.empty()) s.grid_template_rows.repeat_tracks.clear();
    if (!s.grid_template_rows.after.empty()) s.grid_template_rows.after.clear();
    s.grid_template_rows.auto_repeat = GridRepeatMode::None;
    if (!s.grid_auto_columns.empty()) s.grid_auto_columns.clear();
    if (!s.grid_auto_rows.empty()) s.grid_auto_rows.clear();
    s.grid_auto_flow = GridAutoFlow::Row;
    s.grid_column_start = s.grid_column_end = s.grid_row_start = s.grid_row_end = GridLine{};
    s.justify_items = Align::Stretch;
    s.justify_self = Align::Auto;
    s.z_index = 0;
    s.z_index_auto = true;
    s.background_color = Color::transparent();
    if (!s.background_image.empty()) s.background_image.clear();
    if (s.background_gradient.kind != GradientKind::None || !s.background_gradient.stops.empty()) s.background_gradient = BackgroundGradient{};
    if (!s.box_shadows.empty()) s.box_shadows.clear();
    s.background_slice_scale = 1;
    s.background_slice_repeat[0] = s.background_slice_repeat[1] = SliceRepeat::Stretch;
    s.background_size[0] = s.background_size[1] = 0;
    s.background_repeat[0] = s.background_repeat[1] = false;
    s.background_scale = ScaleMode::StretchToFill;
    s.tint = Color::rgba(1, 1, 1, 1);
    s.opacity = 1;
    s.rotate = 0;
    s.translate_x = s.translate_y = Length::px(0);
    s.scale_x = s.scale_y = 1;
    s.transform_origin_x = s.transform_origin_y = Length::percent(50);
    s.tooltip_delay = 0.5f;
    s.overflow = Overflow::Visible;
    s.text_overflow = TextOverflow::Clip;
    s.password_mask = U'\u2022';
    // the transitions stay: a declaration assigns them element by element into their kept strings, style_for clears them without one
    if (parent != nullptr) {
        s.color = parent->color; s.font_size = parent->font_size; s.font_family = parent->font_family; s.font_style = parent->font_style; s.font_weight = parent->font_weight;
        s.line_height = parent->line_height; s.letter_spacing = parent->letter_spacing; s.text_align = parent->text_align; s.vertical_align = parent->vertical_align; s.white_space = parent->white_space; s.overflow_wrap = parent->overflow_wrap;
        s.line_break = parent->line_break; s.language = parent->language; s.direction = parent->direction; s.visibility = parent->visibility; s.cursor = parent->cursor;
        s.sounds = parent->sounds;
        s.text_shadow = parent->text_shadow; s.text_shadow_color = parent->text_shadow_color; s.text_shadow_offset[0] = parent->text_shadow_offset[0]; s.text_shadow_offset[1] = parent->text_shadow_offset[1];
        s.text_outline = parent->text_outline; s.text_outline_color = parent->text_outline_color;
        if (s.variables != parent->variables) s.variables = parent->variables;
    } else {
        s.color = Color::rgba(0, 0, 0, 1); s.font_size = 14;
        if (!s.font_family.empty()) s.font_family.clear();
        s.font_style = FontStyle::Normal; s.font_weight = 400; s.line_height = 0; s.letter_spacing = 0; s.text_align = TextAlign::Left; s.vertical_align = VerticalAlign::Top;
        s.white_space = WhiteSpace::Normal; s.overflow_wrap = OverflowWrap::Normal; s.line_break = LineBreakMode::Strict;
        if (!s.language.empty()) s.language.clear();
        s.direction = TextDirection::Auto; s.visibility = Visibility::Visible;
        if (!s.cursor.empty()) s.cursor.clear();
        s.sounds.reset();
        s.text_shadow = false; s.text_shadow_color = Color::rgba(0, 0, 0, 0.5f); s.text_shadow_offset[0] = s.text_shadow_offset[1] = 1;
        s.text_outline = 0; s.text_outline_color = Color::rgba(0, 0, 0, 1);
        s.variables.reset();
    }
}

bool is_sound_clip(PropertyId p) noexcept {
    return p == PropertyId::SoundFocus || p == PropertyId::SoundPress || p == PropertyId::SoundConfirm || p == PropertyId::SoundCancel;
}
}  // namespace

const CompiledDeclaration* Document::prepare_style(Element& e, bool match) {
    if (media_active_.size() != sheets_.size()) refresh_media();
    // the last matches stand while the sheets and the @media outcomes are those they were matched under
    const std::uint64_t epoch = sheets_revision_ + media_generation_;
    if (match || e.match_epoch_ != epoch) { style_stats_.selectors += collect_matches(e, e.matches_); e.match_epoch_ = epoch; }
    const std::vector<StyleMatch>& matches = e.matches_;
    ++style_stats_.elements;
    style_stats_.rules += matches.size();
    // only the last transition declaration counts: earlier ones are skipped, so the kept elements are not cut and rebuilt
    const CompiledDeclaration* last_transition = nullptr;
    for (const StyleMatch& m : matches) if (m.rule->last_transition != 0) last_transition = &m.rule->compiled[m.rule->last_transition - 1];
    for (const CompiledDeclaration& cd : e.inline_compiled_) if (cd.property == PropertyId::Transition) last_transition = &cd;
    return last_transition;
}

// Sheet expressions in the root scope have one value throughout a cascade.
struct Document::RootSubstitutions {
    struct Entry { std::string_view source; std::string value; };
    std::array<Entry, 64> entries;

    const std::string& resolve(Document& doc, std::string_view source) {
        Entry& entry = entries[std::hash<std::string_view>{}(source) % entries.size()];
        if (entry.source == source) return entry.value;
        substitute_variables_into(source, doc.root_->target_style.variables.get(), doc.variables_, doc.var_scratch_);
        if (doc.var_scratch_.size() > entry.value.capacity()) return doc.var_scratch_;
        entry.source = source;
        entry.value = doc.var_scratch_;
        return entry.value;
    }
};

void Document::style_for(Element& e, const ComputedStyle* parent, const CompiledDeclaration* last_transition, ComputedStyle& s, RootSubstitutions* substitutions) {
    static const ComputedStyle kDefaults;
    reset_style_for_cascade(s, parent);
    if (const std::string_view lang = attribute_view(e, "lang"); !lang.empty()) s.language.assign(lang);
    // a disabled control starts dimmed, below every rule: an author's :disabled opacity replaces the dimming
    if (e.has_pseudo(Pseudo::Disabled) && e.type() != "VisualElement") s.opacity = kDisabledOpacity;
    const std::vector<StyleMatch>& matches = e.matches_;
    const ComputedStyle& p = parent != nullptr ? *parent : kDefaults;
    // custom properties first: the element's own, from its rules in cascade order and its inline style, over the inherited ones
    std::shared_ptr<std::map<std::string, std::string, std::less<>>> own;
    bool own_has_var = false;
    const auto declare = [&](const std::string& k, const std::string& v) {
        if (!own) own = s.variables ? std::make_shared<std::map<std::string, std::string, std::less<>>>(*s.variables) : std::make_shared<std::map<std::string, std::string, std::less<>>>();
        if (v.find("var(") != std::string::npos) own_has_var = true;
        (*own)[k] = v;
    };
    for (const StyleMatch& m : matches) for (const auto& [k, v] : m.rule->variables) declare(k, v);
    for (const Declaration& d : e.inline_style()) if (d.property.starts_with("--")) declare(d.property, d.source.empty() ? d.value : d.source);
    const bool declared_any = own != nullptr;
    if (own && own_has_var) {
        enum class VarState : std::uint8_t { Unvisited, Visiting, Valid, Invalid };
        std::map<std::string, VarState, std::less<>> states;
        const auto trim_view = [](std::string_view sv) noexcept {
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\n' || sv.front() == '\r')) sv.remove_prefix(1);
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\n' || sv.back() == '\r')) sv.remove_suffix(1);
            return sv;
        };
        const auto resolve_text = [&](auto&& self_text, auto&& self_key, std::string_view input, int depth, std::string& out, bool& cycle) -> bool {
            if (depth > 16) return false;
            out.clear();
            std::size_t pos = 0;
            while (pos < input.size()) {
                const std::size_t at = input.find("var(", pos);
                if (at == std::string_view::npos) { out.append(input.substr(pos)); return true; }
                out.append(input.substr(pos, at - pos));
                int parens = 0;
                std::size_t end = at + 3;
                for (; end < input.size(); ++end) { if (input[end] == '(') ++parens; else if (input[end] == ')') { if (--parens == 0) break; } }
                if (end >= input.size()) return false;
                const std::string_view inner = trim_view(input.substr(at + 4, end - at - 4));
                const std::size_t comma = inner.find(',');
                const std::string_view ref = trim_view(inner.substr(0, comma));
                const bool has_fallback = comma != std::string_view::npos;
                const std::string_view fallback = has_fallback ? trim_view(inner.substr(comma + 1)) : std::string_view{};
                std::string resolved;
                if (self_key(self_key, ref, depth + 1, resolved, cycle)) {
                    out.append(resolved);
                } else if (cycle) {
                    return false;
                } else if (has_fallback) {
                    std::string fb;
                    if (!self_text(self_text, self_key, fallback, depth + 1, fb, cycle)) return false;
                    out.append(fb);
                } else {
                    return false;
                }
                pos = end + 1;
            }
            return true;
        };
        const auto resolve_key = [&](auto&& self_key, std::string_view key, int depth, std::string& out, bool& cycle) -> bool {
            const auto found = own->find(key);
            if (found == own->end()) return false;
            VarState& st = states[found->first];
            if (st == VarState::Valid) { out = found->second; return true; }
            if (st == VarState::Visiting) { cycle = true; return false; }
            if (st == VarState::Invalid) return false;
            if (found->second.find("var(") == std::string::npos) { st = VarState::Valid; out = found->second; return true; }
            st = VarState::Visiting;
            std::string expanded;
            const std::string raw = found->second;
            if (!resolve_text(resolve_text, self_key, raw, depth, expanded, cycle)) { st = VarState::Invalid; return false; }
            found->second = std::move(expanded);
            st = VarState::Valid;
            out = found->second;
            return true;
        };
        std::vector<std::string> invalid;
        std::string scratch;
        for (const auto& [k, v] : *own) {
            bool cycle = false;
            if (v.find("var(") != std::string::npos && !resolve_key(resolve_key, k, 0, scratch, cycle)) invalid.push_back(k);
        }
        for (const std::string& k : invalid) own->erase(k);
        if (own->empty()) own.reset();
    }
    e.declares_variables_ = declared_any;
    if (own) s.variables = std::move(own);
    else if (declared_any) s.variables.reset();
    e.reads_variables_ = false;
    bool names_clip = false;  // by an inline or var() value, which no sheet's load started
    const auto skipped = [&](const CompiledDeclaration& cd) {
        if (cd.property != PropertyId::Transition || &cd == last_transition) return false;
        if (cd.kind == SetterKind::Var) { ++style_stats_.var_resolutions; e.reads_variables_ = true; }
        return true;
    };
    for (const StyleMatch& m : matches) {
        const Rule& rule = *m.rule;
        style_stats_.declarations += rule.compiled.size();
        for (const CompiledDeclaration& cd : rule.compiled) {
            if (skipped(cd)) continue;
            if (cd.kind == SetterKind::Var) {
                ++style_stats_.var_resolutions;
                e.reads_variables_ = true;
                names_clip = names_clip || is_sound_clip(cd.property);
                const std::string& source = rule.compiled_strings[cd.data.var.source];
                const bool shared = substitutions && parent && !adjust_style && s.variables == root_->target_style.variables;
                if (!shared) substitute_variables_into(source, s.variables.get(), variables_, var_scratch_);
                const std::string& value = shared ? substitutions->resolve(*this, source) : var_scratch_;
                std::string note;
                if (!apply_property(s, cd.property, value, p, &note)) add_restyle_issue(DocumentIssue{std::string(sheets_[m.sheet].name()), cd.data.var.line, "invalid var() declaration value: " + value});
                else if (!note.empty()) add_restyle_issue(DocumentIssue{std::string(sheets_[m.sheet].name()), cd.data.var.line, std::move(note)});
            } else {
                apply_compiled(s, cd, p, rule.compiled_strings, rule.compiled_transitions, &rule.compiled_extras);
            }
        }
    }
    for (const CompiledDeclaration& cd : e.inline_compiled_) {
        ++style_stats_.declarations;
        if (skipped(cd)) continue;
        names_clip = names_clip || is_sound_clip(cd.property);
        if (cd.kind == SetterKind::Var) {
            ++style_stats_.var_resolutions;
            e.reads_variables_ = true;
            substitute_variables_into(e.inline_strings_[cd.data.var.source], s.variables.get(), variables_, var_scratch_);
            (void)apply_property(s, cd.property, var_scratch_, p);
        } else {
            apply_compiled(s, cd, p, e.inline_strings_, e.inline_transitions_, &e.inline_extras_);
        }
    }
    for (const auto& value : e.inline_values_) {
        ++style_stats_.declarations;
        apply_compiled(s, value.setter, p, {}, {});
    }
    if (names_clip && s.sounds && (&s == &e.target_style || !(s.sounds == e.target_style.sounds)))
        for (const std::string* clip : {&s.sounds->focus, &s.sounds->press, &s.sounds->confirm, &s.sounds->cancel}) prewarm_ui_sound(*clip, sound_engine_);
    if (last_transition == nullptr && !s.transitions.empty()) s.transitions.clear();
    if (adjust_style) adjust_style(e, s);
    if (&e == root_.get()) {
        s.padding[0] += safe_insets_.top;
        s.padding[1] += safe_insets_.right;
        s.padding[2] += safe_insets_.bottom;
        s.padding[3] += safe_insets_.left;
    }
    // on a panel's pixel grid padding, borders and pixel margins are whole pixels (14 px at 1.5 points a pixel is 13.5)
    if (pixel_grid_ > 0) {
        const auto snap = [g = pixel_grid_](float v) { return std::round(v * g) / g; };
        for (int i = 0; i < 4; ++i) {
            s.padding[i] = snap(s.padding[i]);
            s.border_width[i] = snap(s.border_width[i]);
            if (s.margin[i].unit == LengthUnit::Px) s.margin[i].value = snap(s.margin[i].value);
        }
    }
    // a percentage padding keeps what the last layout resolved until the next layout resolves it again
    for (int i = 0; i < 4; ++i) if (s.padding_declared[i].unit == LengthUnit::Percent) s.padding[i] = e.box().padding[i];
}

void Document::compute_style(Element& e, const ComputedStyle* parent) {
    style_for(e, parent, prepare_style(e, true), e.target_style, nullptr);
    e.styled_ = true;
    e.styled_inline_hash_ = e.inline_hash();
    e.inline_only_restyle_ = false;
    e.blended_on_ = false;
}

void Document::start_transitions(Element& e, const ComputedStyle& before, const ComputedStyle& after, const std::vector<Transition>& transitions) {
    if (transitions.empty() || root_->has_class("jage-reduced-motion")) return;
    for (const Transition& t : transitions) {
        if (t.duration <= 0 || !property_differs(before, after, t.property)) continue;
        bool replaced = false;
        // from the value on screen, which a running transition has blended
        for (Element::Transitioning& run : e.transitions) if (run.property == t.property) { run.from = e.style(); run.elapsed = 0; run.duration = t.duration; run.delay = t.delay; run.easing = t.easing; replaced = true; }
        if (replaced) continue;
        if (e.transitions_spare_.empty()) e.transitions.emplace_back();
        else { e.transitions.push_back(std::move(e.transitions_spare_.back())); e.transitions_spare_.pop_back(); }
        Element::Transitioning& run = e.transitions.back();
        run.property.assign(t.property);
        run.from = e.style();
        run.elapsed = 0;
        run.duration = t.duration;
        run.delay = t.delay;
        run.easing = t.easing;
        ++active_transitions_;
    }
}

bool Document::tick_transitions(Element& e, float dt) {
    if (e.transitions.empty()) { e.blended_on_ = false; return false; }
    if (root_->has_class("jage-reduced-motion")) {
        active_transitions_ -= static_cast<int>(e.transitions.size());
        e.transitions.clear();
        e.blended_on_ = false;
        return false;
    }
    if (!e.blended_style_) e.blended_style_ = std::make_unique<ComputedStyle>(e.target_style);
    else *e.blended_style_ = e.target_style;
    e.blended_on_ = true;
    ++style_stats_.style_copies;
    ComputedStyle& out = *e.blended_style_;
    for (std::size_t i = 0; i < e.transitions.size();) {
        Element::Transitioning& run = e.transitions[i];
        run.elapsed += static_cast<double>(dt);
        const float t = run.duration > 0 ? static_cast<float>((run.elapsed - static_cast<double>(run.delay)) / static_cast<double>(run.duration)) : 1;
        if (t >= 1) { e.transitions_spare_.push_back(std::move(run)); e.transitions.erase(e.transitions.begin() + static_cast<std::ptrdiff_t>(i)); --active_transitions_; continue; }
        blend_property(out, run.from, e.target_style, run.property, ease(run.easing, std::max(t, 0.0f)));
        ++i;
    }
    if (e.transitions.empty()) e.blended_on_ = false;
    return true;
}

namespace {
// The properties a child takes from its parent's style (compute_style's inherited copy and the 'inherit' keyword).
bool inherited_differ(const ComputedStyle& a, const ComputedStyle& b) {
    return !(a.color == b.color) || a.font_size != b.font_size || a.font_family != b.font_family || a.font_style != b.font_style || a.font_weight != b.font_weight || a.line_height != b.line_height ||
           a.letter_spacing != b.letter_spacing || a.text_align != b.text_align || a.white_space != b.white_space || a.overflow_wrap != b.overflow_wrap || a.line_break != b.line_break ||
           a.language != b.language || a.direction != b.direction || a.visibility != b.visibility || a.cursor != b.cursor || a.text_shadow != b.text_shadow || !(a.text_shadow_color == b.text_shadow_color) ||
           a.text_shadow_offset[0] != b.text_shadow_offset[0] || a.text_shadow_offset[1] != b.text_shadow_offset[1] || a.text_outline != b.text_outline || !(a.text_outline_color == b.text_outline_color) || !(a.sounds == b.sounds);
}
bool variable_maps_differ(const std::shared_ptr<const std::map<std::string, std::string, std::less<>>>& a,
                          const std::shared_ptr<const std::map<std::string, std::string, std::less<>>>& b) {
    if (a == b) return false;
    const bool av = a != nullptr && !a->empty(), bv = b != nullptr && !b->empty();
    return av != bv || (av && *a != *b);
}
bool variables_differ(const ComputedStyle& a, const ComputedStyle& b) {
    return variable_maps_differ(a.variables, b.variables);
}
}  // namespace

void Document::mark_custom_style_dirty(Element& e) noexcept {
    if (!e.on_custom_style_resolved) return;
    e.custom_style_dirty_ = true;
    custom_style_pending_ = true;
}

// Styles what is marked and, below a styled element, its children for as long as what they inherit differs (manual 13, "What a change restyles").
void Document::cascade(Element& e, const ComputedStyle* parent, Inherit from_parent, RootSubstitutions& substitutions) {
    Element::Restyle level = e.restyle_;
    if (level == Element::Restyle::Recompute && e.inline_only_restyle_ && e.styled_ &&
        from_parent == Inherit::None && e.inline_hash() == e.styled_inline_hash_) {
        e.clear_style_dirty();
        level = Element::Restyle::None;
    }
    if (level == Element::Restyle::None && from_parent == Inherit::Fields) level = Element::Restyle::Recompute;
    if (level == Element::Restyle::None && from_parent == Inherit::Variables && (e.reads_variables_ || e.declares_variables_)) level = Element::Restyle::Recompute;
    Inherit to_children = Inherit::None;
    const auto* transition = level == Element::Restyle::None ? nullptr : prepare_style(e, level == Element::Restyle::Match);
    if (level == Element::Restyle::None) {
        // an element that neither reads nor declares variables carries its parent's on to its children
        if (from_parent == Inherit::Variables && parent != nullptr) {
            const bool vars_changed = e.on_custom_style_resolved && variable_maps_differ(e.target_style.variables, parent->variables);
            e.target_style.variables = parent->variables;
            if (e.blended_on_) e.blended_style_->variables = parent->variables;
            to_children = Inherit::Variables;
            if (vars_changed) mark_custom_style_dirty(e);
        }
    } else if (!e.styled_ || (e.children().empty() && transition == nullptr && e.transitions.empty() &&
                              !adjust_style && !e.on_custom_style_resolved && !e.target_style.sounds)) {
        // A leaf without transitions, hooks or sounds needs no previous target.
        style_for(e, parent, transition, e.target_style, &substitutions);
        e.styled_ = true;
        e.styled_inline_hash_ = e.inline_hash();
        e.mark_layout_dirty();
        if (!e.children().empty()) {
            static const ComputedStyle kDefaults;
            to_children = inherited_differ(kDefaults, e.target_style) ? Inherit::Fields : variables_differ(kDefaults, e.target_style) ? Inherit::Variables : Inherit::None;
        }
        e.clear_style_dirty();
        e.blended_on_ = false;
        const bool first_in_panel = !e.custom_style_notified_;
        e.custom_style_notified_ = true;
        if (first_in_panel) mark_custom_style_dirty(e);
    } else {
        const bool first = e.target_style.font_family.empty() && e.target_style.font_size == 14 && e.style().font_size == 14 && e.style().background_color == Color::transparent() && e.box().rect.width == 0 && e.box().rect.height == 0;
        // the styles travel from element to element, the transition list stays with its element: its strings are kept, not rebuilt
        std::swap(style_scratch_.transitions, e.target_style.transitions);
        style_for(e, parent, transition, style_scratch_, &substitutions);
        e.styled_inline_hash_ = e.inline_hash();
        e.mark_layout_dirty();
        const bool vars_changed = variables_differ(e.target_style, style_scratch_);
        // Share an unchanged scope so descendants compare pointers instead of the same two maps.
        if (!vars_changed && e.declares_variables_) style_scratch_.variables = e.target_style.variables;
        to_children = inherited_differ(e.target_style, style_scratch_) ? Inherit::Fields : vars_changed ? Inherit::Variables : Inherit::None;
        const bool first_in_panel = !e.custom_style_notified_;
        e.custom_style_notified_ = true;
        if (first_in_panel || vars_changed) mark_custom_style_dirty(e);
        std::swap(style_scratch_.transitions, e.target_style.transitions);
        // a first style starts no transition
        if (!first) start_transitions(e, e.target_style, style_scratch_, e.target_style.transitions);
        std::swap(e.target_style, style_scratch_);
        std::swap(e.target_style.transitions, style_scratch_.transitions);
        e.clear_style_dirty();
        if (!e.transitions.empty()) (void)tick_transitions(e, 0);
        else e.blended_on_ = false;
    }
    for (const ElementPtr& c : e.children()) cascade(*c, &e.target_style, to_children, substitutions);
}

bool Document::update(float dt) {
    DocumentLifetimeScope document_alive(*this);
    bool changed = menu_.tick(dt);
    const bool repaint = std::exchange(paint_pending_, false);
    for (PointerState& ps : pointers_) {
        // a held arrow or tracker repeats its step
        if (ps.pressed != nullptr && ps.scroll_step != 0 && dt > 0 && (ps.pressed->has_class("jage-scroller__low-button") || ps.pressed->has_class("jage-scroller__high-button") || ps.pressed->has_class("jage-scroller__tracker"))) {
            ps.scroll_hold += dt;
            for (Element* bar = ps.pressed; bar != nullptr; bar = bar->parent())
                if (bar->has_class("jage-scroller") && bar->parent() != nullptr) {
                    const int due = ps.scroll_hold < 0.25f ? 0 : 1 + static_cast<int>((ps.scroll_hold - 0.25f) / 0.03f);
                    for (; ps.scroll_repeats < due; ++ps.scroll_repeats) scroll_view_by(*bar->parent(), ps.scroll_step, ps.scroll_horizontal);
                    break;
                }
        }
    }
    // a touch scroll let go glides on and springs back
    clock_ += static_cast<double>(dt);
    for (auto it = touch_scrolls_.begin(); it != touch_scrolls_.end();) {
        TouchScroll& t = it->second;
        if (t.released && dt > 0) {
            touch_scroll_animate(*it->first, t, dt);
            if (t.vel_x == 0 && t.vel_y == 0 && t.spring_x == 0 && t.spring_y == 0) { it = touch_scrolls_.erase(it); continue; }
        }
        ++it;
    }
    if (dt > 0) for (auto& [view, g] : glides_) glide(*view, g, dt);
    if (drag_.tick(dt)) changed = true;
    const Element* const tooltip_was = tooltip_element();
    update_tooltip(dt);
    changed = changed || (draws_tooltip_ && tooltip_element() != tooltip_was);
    refresh_media();
    if (source_ && source_->version() != source_version_) { pull_bindings(); changed = true; }
    if (asset_resolver_ && localized_assets_pending_) {
        (void)asset_resolver_->poll_pending_loads();
        const std::uint64_t epoch = asset_resolver_->async_completion_epoch();
        if (epoch != localized_asset_epoch_) {
            localized_asset_epoch_ = epoch;
            localization_dirty_ = true;
            changed = true;
        }
    }
    if (localization_ && (localization_->version() != localization_version_ || localization_dirty_)) { pull_localization(); changed = true; }
    if (update_glyphs()) changed = true;
    // another round while geometry handlers dirty the layout again
    bool force = changed, moved = false;
    style_stats_ = {};
    auto run_cascade = [&]() {
        if (!restyle_pending_) return false;
        JAGE_PROFILE_ZONE("ui.style", "ui");
        restyle_pending_ = false;
        const std::uint64_t before = style_stats_.elements;
        RootSubstitutions substitutions;
        cascade(*root_, nullptr, Inherit::None, substitutions);
        return style_stats_.elements > before;
    };
    // Release hover/active/focus on elements newly hidden or disabled by the cascade and restyle their narrow reach in the same update.
    auto settle_inactive = [&]() {
        bool released = false;
        for (int n = 0; n < 4 && release_inactive(); ++n) {
            released = true;
            (void)run_cascade();
        }
        return released;
    };
    int custom_style_rounds = 0;
    auto settle_custom_styles = [&]() {
        bool any = false;
        while (custom_style_pending_ && custom_style_rounds <= kLayoutRounds) {
            ++custom_style_rounds;
            if (send_custom_style()) any = true;
            if (!document_alive.alive()) return true;
            const bool cascaded = run_cascade();
            const bool released = settle_inactive();
            if (cascaded || released) any = true;
            if (!custom_style_pending_) return any;
            if (custom_style_rounds > kLayoutRounds) {
                custom_style_pending_ = false;
                if (!custom_style_struggled_) {
                    custom_style_struggled_ = true;
                    core::emit(core::Severity::Warning, "ui", "custom style handlers changed custom properties in every round of an update: the rounds stopped at the cap");
                }
            }
        }
        return any;
    };
    for (int round = 0; round < kLayoutRounds; ++round) {
        bool laid_out = false;
        // passes while the control visuals (slider thumb, fills, a scroll view's scrollers, then their draggers) depend on the
        // layout of the previous pass
        for (int pass = 0; pass < 4; ++pass) {
            (void)update_controls();
            if (run_cascade()) changed = force = true;
            if (settle_inactive()) changed = force = true;
            if (settle_custom_styles()) {
                if (!document_alive.alive()) return true;
                changed = force = true;
            }
            if (pass == 0 && round == 0 && focus_visible_ && focused_ == nullptr) {
                const bool prev_suppress = suppress_focus_sound_;
                suppress_focus_sound_ = true;
                restore_focus();
                suppress_focus_sound_ = prev_suppress;
                if (run_cascade()) changed = force = true;
                if (settle_custom_styles()) {
                    if (!document_alive.alive()) return true;
                    changed = force = true;
                }
            }
            // transitions advance after the cascade so a transition started this frame sees the frame's time
            if (round == 0 && pass == 0 && active_transitions_ > 0 && dt > 0) { root_->visit([&](Element& e) { if (!e.transitions.empty()) { tick_transitions(e, dt); e.mark_layout_dirty(); } }); changed = force = true; }
            if (!root_->layout_dirty() && !force) break;
            {
                JAGE_PROFILE_ZONE("ui.layout", "ui");
                last_layout_ = layout(*root_, width_, height_, measure_, pixel_grid_, layout_scratch_);
                core::counter("ui.layout_scratch_bytes", "ui", static_cast<std::int64_t>(layout_scratch_.bytes()));
            }
            changed = force = laid_out = moved = true;
            inactive_released_ = false;
            const bool again = update_controls();
            if (!again) break;
        }
        force = false;
        if (!laid_out || !send_geometry()) break;
        if (round + 1 == kLayoutRounds && !layout_struggled_) {
            layout_struggled_ = true;
            core::emit(core::Severity::Warning, "ui", "geometry change handlers changed the layout in every round of an update: the rounds stopped at the cap");
        }
    }
    // a rebuild's focus and presses that stand in rows the lists made in this update
    if (!rebuilt_.empty()) {
        std::vector<Rebuilt> open = std::move(rebuilt_);
        rebuilt_.clear();
        for (Rebuilt& kept : open) (void)settle(kept, true);
        changed = true;
    }
    const bool has_active_state = inactive_released_ || hovered_ != nullptr || focused_ != nullptr || tooltip_element_ != nullptr ||
                                  number_field_ != nullptr || number_popup_ != nullptr ||
                                  std::ranges::any_of(pointers_, [](const PointerState& ps) { return ps.pressed != nullptr || ps.captured != nullptr; });
    if (has_active_state) {
        if (restyle_pending_) (void)run_cascade();
        if (settle_inactive()) inactive_released_ = true;
        if (settle_custom_styles()) {
            if (!document_alive.alive()) return true;
            changed = true;
        }
        if (inactive_released_) {
            changed = true;
            if (root_->layout_dirty()) {
                moved = true;
                JAGE_PROFILE_ZONE("ui.layout", "ui");
                last_layout_ = layout(*root_, width_, height_, measure_, pixel_grid_, layout_scratch_);
                core::counter("ui.layout_scratch_bytes", "ui", static_cast<std::int64_t>(layout_scratch_.bytes()));
            }
        }
    }
    inactive_released_ = false;
    if (moved) look_under_pointer();
    if (menu_.place()) { (void)update(0); return true; }
    last_style_ = style_stats_;
    if (last_style_.elements > 0) {
        core::counter("ui.style_elements", "ui", static_cast<std::int64_t>(last_style_.elements));
        core::counter("ui.style_selectors", "ui", static_cast<std::int64_t>(last_style_.selectors));
        core::counter("ui.style_rules", "ui", static_cast<std::int64_t>(last_style_.rules));
        core::counter("ui.style_declarations", "ui", static_cast<std::int64_t>(last_style_.declarations));
        core::counter("ui.style_name_lookups", "ui", static_cast<std::int64_t>(last_style_.name_lookups));
        core::counter("ui.style_var_resolutions", "ui", static_cast<std::int64_t>(last_style_.var_resolutions));
        core::counter("ui.style_copies", "ui", static_cast<std::int64_t>(last_style_.style_copies));
    }
    return changed || repaint;
}

bool Document::send_custom_style() {
    if (!custom_style_pending_) return false;
    JAGE_PROFILE_ZONE("ui.custom_style", "ui");
    custom_style_pending_ = false;
    struct QueueGuard {
        std::vector<std::pair<Element*, std::uint64_t>>& home;
        std::vector<std::pair<Element*, std::uint64_t>> items;
        const DocumentLifetimeScope& alive;
        QueueGuard(std::vector<std::pair<Element*, std::uint64_t>>& h, const DocumentLifetimeScope& a) : home(h), items(std::move(h)), alive(a) { items.clear(); }
        ~QueueGuard() { if (alive.alive()) home = std::move(items); }
        QueueGuard(const QueueGuard&) = delete;
        QueueGuard& operator=(const QueueGuard&) = delete;
    };
    DocumentLifetimeScope doc_alive(*this);
    QueueGuard guard(custom_style_queue_, doc_alive);
    const auto collect = [&](auto&& self, Element& e) -> void {
        if (e.custom_style_dirty_) guard.items.emplace_back(&e, e.id());
        for (const ElementPtr& c : e.children()) self(self, *c);
    };
    collect(collect, *root_);
    if (guard.items.empty()) return false;
    bool fired = false;
    const std::uint64_t revision = tree_revision_;
    for (const auto& [el, id] : guard.items) {
        if (!doc_alive.alive()) return fired;
        if (tree_revision_ != revision && !still_in_tree(el, id, revision)) continue;
        if (!el->custom_style_dirty_) continue;
        el->custom_style_dirty_ = false;
        const auto callback = el->on_custom_style_resolved;
        if (!callback) continue;
        fired = true;
        callback(*el, CustomStyle(*el));
    }
    return fired;
}

bool Document::send_geometry() {
    bool changed = false;
    const std::uint64_t revision = tree_revision_;
    const auto visit = [&](auto&& self, Element& e) -> void {
        const Rect to = e.box().rect, from = e.geometry;
        e.geometry = to;
        if (e.on_geometry_changed && (to.x != from.x || to.y != from.y || to.width != from.width || to.height != from.height)) {
            changed = true;
            e.on_geometry_changed(e, from, to);
            if (tree_revision_ != revision) return;
        }
        for (std::size_t i = 0; i < e.child_count(); ++i) {
            self(self, *e.child(i));
            if (tree_revision_ != revision) return;
        }
    };
    visit(visit, *root_);
    return changed;
}

// ---- input ------------------------------------------------------------

// Only the net change of :hover is written: the ancestors both chains share keep it (manual 13, "What a change restyles").
void Document::set_hovered(Element* e) {
    hover_lost_ = rest_known_ = false;
    rests_on_ = nullptr;
    if (hovered_ == e) return;
    hide_tooltip();
    tooltip_suppressed_ = false;
    const auto revision = tree_revision_;
    Element* previous = hovered_;
    hovered_ = nullptr;
    const auto on_chain = [](const Element* x, const Element* leaf) { for (const Element* p = leaf; p != nullptr; p = p->parent()) if (p == x) return true; return false; };
    Element* shared = nullptr;
    if (previous != nullptr && e != nullptr) for (Element* p = previous; p != nullptr && shared == nullptr; p = p->parent()) if (on_chain(p, e)) shared = p;
    if (previous != nullptr) {
        for (Element* p = previous; p != shared; p = p->parent()) p->set_pseudo(Pseudo::Hover, false);
        // a callback that changes the tree or the hover ends the move: the shared ancestors lose :hover unless they lead to the hover now
        struct Kept {
            std::vector<std::pair<Element*, std::uint64_t>>& home;
            std::vector<std::pair<Element*, std::uint64_t>> list;
            explicit Kept(std::vector<std::pair<Element*, std::uint64_t>>& h) : home(h), list(std::move(h)) { list.clear(); }
            ~Kept() { home = std::move(list); }
            Kept(const Kept&) = delete;
            Kept& operator=(const Kept&) = delete;
        } guard(hover_kept_);
        std::vector<std::pair<Element*, std::uint64_t>>& kept = guard.list;
        for (Element* p = shared; p != nullptr; p = p->parent()) kept.emplace_back(p, p->id());
        const auto settle = [&] {
            for (const auto& [p, id] : kept) if (still_in_tree(p, id, revision) && (hovered_ == nullptr || !on_chain(p, hovered_))) p->set_pseudo(Pseudo::Hover, false);
        };
        if (previous->on_hover) previous->on_hover(*previous, false);
        if (revision != tree_revision_) { settle(); return; }
        if (on_event) on_event(*previous, "hover-out");
        if (revision != tree_revision_ || hovered_ != nullptr) { settle(); return; }
    }
    hovered_ = e;
    if (e != nullptr) {
        if (has_open_dropdown() && e->has_class("jage-dropdown__item")) {
            const std::string idx_attr = e->attribute("data-index");
            if (!idx_attr.empty()) {
                const std::size_t choice = static_cast<std::size_t>(std::strtoull(idx_attr.c_str(), nullptr, 10));
                for (std::size_t v = 0; v < dropdown_.visible.size(); ++v)
                    if (dropdown_.visible[v] == choice) { dropdown_.active = v; dropdown_.chosen = false; dropdown_sync_active(); break; }
            }
        }
        for (Element* p = e; p != shared; p = p->parent()) p->set_pseudo(Pseudo::Hover, true);
        if (e->on_hover) e->on_hover(*e, true);
        if (revision == tree_revision_ && hovered_ == e && on_event) on_event(*e, "hover");
    }
}

namespace {
PointerEventRef make_pointer_ref(std::string_view kind, const PointerEvent& e, int button) noexcept {
    PointerEventRef r;
    r.kind = kind;
    r.x = e.x;
    r.y = e.y;
    r.button = button;
    r.wheel_x = e.wheel_x;
    r.wheel_y = e.wheel_y;
    r.shift = e.shift;
    r.ctrl = e.ctrl;
    r.alt = e.alt;
    r.pointer_id = e.pointer_id;
    r.pressure = e.pressure;
    r.raw_pressure = e.raw_pressure;
    r.radius = e.radius;
    r.tilt_x = e.tilt_x;
    r.tilt_y = e.tilt_y;
    r.pointer_type = e.pointer_type;
    r.eraser = e.eraser;
    r.clicks = e.clicks;
    r.barrel = e.barrel;
    r.upper = e.upper;
    r.turn = e.turn;
    return r;
}
}  // namespace

void Document::pointer_move(const PointerEvent& e) {
    PointerState* state = pointer_state(e.pointer_id);
    if (state == nullptr) return;
    PointerState& ps = *state;
    struct DispatchScope { unsigned& depth; explicit DispatchScope(unsigned& d) : depth(d) { ++depth; } ~DispatchScope() { --depth; } } scope(ps.dispatches);
    Element* event_target = captured(e.pointer_id);
    if (event_target == nullptr) event_target = pick(*root_, e.x, e.y);
    PointerEventRef event = make_pointer_ref("move", e, static_cast<int>(e.button));
    if (!dispatch_pointer(event_target, event)) return;

    last_pointer_ = e;
    if (e.pointer_id == 0 && drag_.move(e)) return;
    for (Element* p = event_target; p != nullptr; p = p->parent()) if (p->on_pointer) { p->on_pointer(*p, make_pointer_ref("move", e, static_cast<int>(e.button))); break; }
    if (e.touch && ps.touch_view != nullptr) {
        TouchScroll& t = touch_scrolls_[ps.touch_view];
        const bool was = t.moving;
        touch_scroll_move(*ps.touch_view, t, e.x, e.y);
        if (t.moving) {
            // the drag is the view's: a control the touch pressed lets go without a click
            if (!was && ps.pressed != nullptr) { ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; }
            return;
        }
    }
    if (ps.pressed != nullptr) {
        if (ps.pressed->type() == "Slider") {
            const Rect r = ps.pressed->box().world;
            const float lo = attr_float(*ps.pressed, "low", 0.0f), hi = attr_float(*ps.pressed, "high", 1.0f);
            const float t = r.width > 14 ? std::clamp((e.x - r.x - 7) / (r.width - 14), 0.0f, 1.0f) : 0;
            const double v = static_cast<double>(lo + (hi - lo) * t);
            if (v != ps.pressed->value()) { ps.pressed->set_value(v); change(*ps.pressed); }
        } else if (ps.field_scrollbar) {
            Point local;
            Rect track, thumb;
            float max_scroll = 0;
            if (ps.pressed->world_to_local({e.x, e.y}, local) && ps.pressed->multiline_scrollbar(track, thumb, max_scroll)) {
                const float free = track.height - thumb.height;
                if (free > 0 && max_scroll > 0) ps.pressed->box().scroll_y = std::clamp(ps.drag_from_scroll + (local.y - ps.drag_from_y) * max_scroll / free, 0.0f, max_scroll);
            }
        } else if (ps.pressed->type() == "TextField" && !ps.field_scrollbar) {
            if (!ps.field_dragged && std::hypot(e.x - ps.field_down_x, e.y - ps.field_down_y) > 2.0f) {
                ps.field_dragged = true;
                ps.focused_on_press = false;
            }
            Point local;
            if (ps.field_dragged && ps.pressed->world_to_local({e.x, e.y}, local)) {
                const TextHit text_hit = text_caret_at(*ps.pressed, local);
                if (ps.field_click_count <= 1) {
                    ps.pressed->set_selection(text_hit.caret, ps.pressed->selection_anchor());
                    ps.pressed->upstream_ = text_hit.upstream();
                } else {
                    std::size_t lo = 0, hi = 0;
                    text_range(*ps.pressed, text_hit, ps.field_click_count, lo, hi);
                    if (text_hit.caret < ps.field_sel_lo) ps.pressed->set_selection(lo, ps.field_sel_hi);
                    else ps.pressed->set_selection(std::max(hi, ps.field_sel_hi), ps.field_sel_lo);
                    ps.pressed->upstream_ = text_hit.soft && ps.pressed->caret() == text_hit.end;
                }
            }
        } else if (ps.pressed->has_class("jage-scroller__dragger") && ps.pressed->parent() != nullptr && ps.pressed->parent()->parent() != nullptr && ps.pressed->parent()->parent()->parent() != nullptr) {
            // the dragger moves the content by the share it stands for: the tracker's free length is the whole scroll range
            Element& tracker = *ps.pressed->parent();
            Element& view = *tracker.parent()->parent();
            const bool horizontal = ps.scroll_horizontal;
            const float track = horizontal ? tracker.box().rect.width - tracker.style().horizontal_padding_border() : tracker.box().rect.height - tracker.style().vertical_padding_border();
            const float free = track - (horizontal ? ps.pressed->box().rect.width : ps.pressed->box().rect.height);
            const ScrollRange r = scroll_range(view);
            const float at = horizontal ? e.x : e.y, now = horizontal ? view.box().scroll_x : view.box().scroll_y;
            if (free > 0) scroll_view_by(view, ps.drag_from_scroll + (at - ps.drag_from_y) * (horizontal ? r.max_x : r.max_y) / free - now, horizontal);
        }
        return;
    }
    set_hovered(pick(*root_, e.x, e.y));
}

void Document::pointer_down(const PointerEvent& e) {
    SoundBatch sound_batch(*this);
    set_focus_visible(false);
    hide_tooltip();
    tooltip_suppressed_ = true;
    PointerState* state = pointer_state(e.pointer_id);
    if (state == nullptr) return;
    PointerState& ps = *state;
    struct DispatchScope { unsigned& depth; explicit DispatchScope(unsigned& d) : depth(d) { ++depth; } ~DispatchScope() { --depth; } } scope(ps.dispatches);
    Element* event_target = captured(e.pointer_id);
    if (event_target == nullptr) event_target = pick(*root_, e.x, e.y);
    ps.pointer_type = e.pointer_type;
    ps.eraser = e.eraser;
    if (e.pointer_id == 0 && drag_.carries()) { if (e.button == PointerButton::Right) drag_.cancel(); return; }  // the right button gives a drag up
    PointerEventRef event = make_pointer_ref("down", e, static_cast<int>(e.button));
    if (!dispatch_pointer(event_target, event)) return;

    last_pointer_ = e;
    Element* hit = event_target;
    drag_.press(hit, e);
    if (e.button == PointerButton::Right)
        for (Element* p = hit; p != nullptr; p = p->parent()) {
            if (!p->on_context_menu || !is_interactive_in_tree(p)) { if (p->on_pointer) break; continue; }
            const std::uint64_t id = p->id(), revision = tree_revision_;
            for (Element* f = p; f != nullptr; f = f->parent()) if (f->focusable()) { move_focus(f); break; }
            if (still_in_tree(p, id, revision)) p->on_context_menu(*p, e);
            return;
        }
    const auto hover_revision = tree_revision_;
    set_hovered(hit);
    if (hover_revision != tree_revision_) return;
    tooltip_suppressed_ = true;
    bool on_pad = false;
    for (Element* p = hit; p != nullptr; p = p->parent()) if (p == number_popup_) on_pad = true;
    if (number_field_ != nullptr && !on_pad && hit != number_field_) {
        const std::uint64_t hit_id = hit != nullptr ? hit->id() : 0, revision = tree_revision_;
        (void)number_finish(false, false);
        if (number_moved_ && (hit == nullptr || !still_in_tree(hit, hit_id, revision))) return;
    }
    if (hit != nullptr && scroller_press(hit, e)) return;
    if (e.touch && explicit_capture(e.pointer_id) == nullptr)
        for (Element* v = hit; v != nullptr; v = v->parent())
            if (v->type() == "ScrollView") {
                const ScrollRange r = scroll_range(*v);
                const auto old = touch_scrolls_.find(v);
                const bool stops = old != touch_scrolls_.end() && (std::fabs(old->second.vel_x) > 10 || std::fabs(old->second.vel_y) > 10);
                TouchScroll t;
                t.start_x = e.x; t.start_y = e.y; t.from_x = v->box().scroll_x; t.from_y = v->box().scroll_y;
                t.high_x = r.max_x; t.high_y = r.max_y;
                t.sample_x = t.from_x; t.sample_y = t.from_y; t.last_move = clock_;
                t.moving = stops;
                touch_scrolls_[v] = t;
                if (const auto g = glides_.find(v); g != glides_.end()) g->second.state = Glide::State::Still;
                ps.touch_view = v;
                if (stops) return;
                break;
            }
    // close an open dropdown when clicking outside its owner and popup
    for (;;) {
        Element* close = nullptr;
        root_->visit([&](Element& el) {
            if (close != nullptr || el.type() != "Dropdown" || !has_dropdown_popup(*root_, el)) return;
            bool inside = false;
            for (Element* p = hit; p != nullptr; p = p->parent())
                if (p == &el || (p->has_class("jage-dropdown__popup") && p->attribute("data-owner") == std::to_string(el.id()))) inside = true;
            if (!inside) close = &el;
        });
        if (close == nullptr) break;
        dropdown_toggle(*close, false);
        hit = pick(*root_, e.x, e.y);
    }
    bool on_dropdown = false;
    for (Element* p = hit; p != nullptr; p = p->parent()) if (p->has_class("jage-dropdown__popup")) on_dropdown = true;
    const auto bit = [](PointerButton b) { return 1u << static_cast<unsigned>(b); };
    for (Element* p = ps.pressed != nullptr && ps.pressed->on_pointer && (ps.buttons & ~bit(e.button)) != 0 ? ps.pressed : hit; p != nullptr; p = p->parent()) {
        if (!p->on_pointer) continue;
        const std::uint64_t id = p->id(), rev = tree_revision_;
        p->on_pointer(*p, make_pointer_ref("down", e, static_cast<int>(e.button)));
        if (!still_in_tree(p, id, rev) || !is_interactive_in_tree(p)) return;
        if (p->focusable()) {
            const auto focus_rev = tree_revision_;
            move_focus(p);
            if (!still_in_tree(p, id, focus_rev) || !is_interactive_in_tree(p)) return;
        } else if (takes_text()) {
            // a press elsewhere ends typing into a list: its keys are shortcuts again
            bool inside = false;
            for (const Element* f = p; f != nullptr; f = f->parent()) inside = inside || f == focused_;
            const auto focus_rev = tree_revision_;
            if (!inside) focus(nullptr);
            if (!still_in_tree(p, id, focus_rev)) return;
        }
        ps.buttons = (ps.pressed == p ? ps.buttons : 0) | bit(e.button);
        ps.pressed = p;
        return;
    }
    if (hit == nullptr) { focus(nullptr); return; }
    Element* target = hit;
    while (target != nullptr && !target->focusable() && !target->on_click && target->type() != "Button" && target->type() != "Toggle" && !target->has_class("jage-list__item") && !target->has_class("jage-dropdown__item")) target = target->parent();
    if (target == nullptr) { if (!on_pad && !on_dropdown) focus(nullptr); return; }
    if (!is_interactive_in_tree(target)) return;
    const std::uint64_t target_id = target->id();
    Element* to_focus = target;
    while (to_focus != nullptr && !to_focus->focusable()) to_focus = to_focus->parent();
    const bool newly_focused = to_focus != nullptr && to_focus != root_.get() && to_focus != focused_;
    const auto focus_revision = tree_revision_;
    if (to_focus != nullptr && to_focus != root_.get()) move_focus(to_focus);
    if (!still_in_tree(target, target_id, focus_revision) || !is_interactive_in_tree(target)) return;
    target->set_pseudo(Pseudo::Active, true);
    ps.pressed = target;
    const bool press_control = target->type() == "Button" || target->type() == "Toggle" || target->type() == "Dropdown" ||
                               target->type() == "Slider" || target->has_class("jage-dropdown__item") ||
                               target->has_class("jage-number-pad__key") || target->has_class("jage-list__item");
    if (e.button == PointerButton::Left && press_control && !(e.touch && ps.touch_view != nullptr)) (void)trigger_sound(*target, UiSoundEvent::Press);
    ps.focused_on_press = newly_focused && target->type() == "TextField";
    if (target->type() == "Slider") pointer_move(e);
    if (!still_in_tree(target, target_id, focus_revision) || !is_interactive_in_tree(target)) return;
    if (target->text_field()) {
        Point local;
        if (!target->world_to_local({e.x, e.y}, local)) return;
        Rect track, thumb;
        float max_scroll = 0;
        if (target->multiline_scrollbar(track, thumb, max_scroll) &&
            local.x >= track.x && local.x <= track.x + track.width && local.y >= track.y && local.y <= track.y + track.height) {
            if (local.y < thumb.y || local.y > thumb.y + thumb.height) {
                const float page = std::max(0.0f, target->box().world.height - target->style().vertical_padding_border());
                target->box().scroll_y = std::clamp(target->box().scroll_y + (local.y < thumb.y ? -page : page), 0.0f, max_scroll);
            }
            ps.field_scrollbar = true;
            ps.drag_from_y = local.y;
            ps.drag_from_scroll = target->box().scroll_y;
            ps.focused_on_press = false;
            target->reveal_caret_ = false;
            return;
        }
        const TextHit text_hit = text_caret_at(*target, local);
        const std::size_t caret = text_hit.caret;
        if (target->type() != "TextField" || e.button != PointerButton::Left) {
            target->set_caret(caret);
            target->upstream_ = text_hit.upstream();
            return;
        }
        const std::int64_t now_ns = platform::monotonic_ns();
        const bool same_spot = target == text_click_element_ &&
                               std::hypot(e.x - text_click_x_, e.y - text_click_y_) <= 4.0f &&
                               (now_ns - text_click_ns_) <= 450'000'000LL &&
                               (text_click_clock_ < 0.0 || (clock_ - text_click_clock_) <= 0.45);
        const int clicks = e.clicks > 1 ? e.clicks : (same_spot ? (text_click_count_ % 3) + 1 : 1);
        text_click_element_ = target;
        text_click_x_ = e.x;
        text_click_y_ = e.y;
        text_click_ns_ = now_ns;
        text_click_clock_ = clock_;
        text_click_count_ = clicks;
        ps.field_click_count = clicks;
        ps.field_dragged = false;
        ps.field_down_x = e.x;
        ps.field_down_y = e.y;
        if (clicks == 1) {
            if (e.shift && !newly_focused) target->set_selection(caret, target->selection_anchor());
            else target->set_caret(caret);
            target->upstream_ = text_hit.upstream();
            ps.field_sel_lo = caret;
            ps.field_sel_hi = caret;
            return;
        }
        std::size_t lo = 0, hi = 0;
        text_range(*target, text_hit, clicks, lo, hi);
        target->set_selection(hi, lo);
        target->upstream_ = text_hit.soft && hi == text_hit.end;
        ps.field_sel_lo = lo;
        ps.field_sel_hi = hi;
        ps.focused_on_press = false;
    } else {
        text_click_element_ = nullptr;
        text_click_count_ = 0;
    }
}

void Document::pointer_up(const PointerEvent& e) {
    SoundBatch sound_batch(*this);
    PointerState* state = pointer_state(e.pointer_id);
    if (state == nullptr) return;
    PointerState& ps = *state;
    struct DispatchScope { unsigned& depth; explicit DispatchScope(unsigned& d) : depth(d) { ++depth; } ~DispatchScope() { --depth; } } scope(ps.dispatches);
    Element* event_target = captured(e.pointer_id);
    if (event_target == nullptr) event_target = pick(*root_, e.x, e.y);
    // a lifted touch contact hovers nothing; a mouse keeps :hover after its release
    const auto hover_after = [&] { set_hovered(e.touch ? nullptr : pick(*root_, e.x, e.y)); };
    if (e.pointer_id == 0 && drag_.release(e)) { last_pointer_ = e; set_hovered(pick(*root_, e.x, e.y)); return; }
    PointerEventRef event = make_pointer_ref("up", e, static_cast<int>(e.button));
    if (!dispatch_pointer(event_target, event)) {
        if (ps.touch_view) {
            touch_scrolls_.erase(ps.touch_view);
            ps.touch_view = nullptr;
        }
        if (ps.pressed != nullptr) ps.pressed->set_pseudo(Pseudo::Active, false);
        ps.pressed = nullptr; ps.focused_on_press = false; ps.field_scrollbar = false;
        if (e.touch) set_hovered(nullptr);
        return;
    }

    if (e.touch && ps.touch_view != nullptr) {
        Element* view = ps.touch_view;
        ps.touch_view = nullptr;
        TouchScroll& t = touch_scrolls_[view];
        if (t.moving) {
            touch_scroll_move(*view, t, e.x, e.y);  // the release point is the last move: a finger that rested lets its speed fade
            const auto back = [](float v, float low, float high) { return v < low ? low - v : v > high ? high - v : 0.0f; };
            if (touch_scroll_of(*view) == TouchScrollMode::Elastic) { t.spring_x = back(view->box().scroll_x, t.low_x, t.high_x); t.spring_y = back(view->box().scroll_y, t.low_y, t.high_y); }
            t.released = true;
            if (ps.pressed != nullptr) { ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; }
            set_hovered(nullptr);
            return;
        }
        touch_scrolls_.erase(view);
    }
    last_pointer_ = e;
    Element* was = ps.pressed;
    // another button still holds it: its own release comes yet
    if (was != nullptr && was->on_pointer && (ps.buttons &= ~(1u << static_cast<unsigned>(e.button))) != 0) { was->on_pointer(*was, make_pointer_ref("up", e, static_cast<int>(e.button))); hover_after(); return; }
    const bool focused_on_press = ps.focused_on_press;
    const bool was_field_scrollbar = ps.field_scrollbar;
    const bool was_field_dragged = ps.field_dragged;
    const int was_field_clicks = ps.field_click_count;
    ps.pressed = nullptr;
    ps.focused_on_press = false;
    ps.field_scrollbar = false;
    ps.field_dragged = false;
    ps.field_click_count = 0;
    if (was == nullptr) { if (e.touch) set_hovered(nullptr); return; }
    if (was_field_scrollbar) {
        was->set_pseudo(Pseudo::Active, false);
        hover_after();
        return;
    }
    if (was->has_class("jage-scroller__low-button") || was->has_class("jage-scroller__high-button") || was->has_class("jage-scroller__tracker") || was->has_class("jage-scroller__dragger")) {
        was->set_pseudo(Pseudo::Active, false);
        hover_after();
        return;
    }
    if (was->on_pointer) { was->on_pointer(*was, make_pointer_ref("up", e, static_cast<int>(e.button))); hover_after(); return; }
    was->set_pseudo(Pseudo::Active, false);
    Element* hit = pick(*root_, e.x, e.y);
    bool inside = false;
    for (Element* p = hit; p != nullptr; p = p->parent()) if (p == was) inside = true;
    if (!inside && e.touch) {  // a finger rolls off the edge it pressed: the touch dead zone around the element still counts
        const Rect r = was->box().world;
        inside = e.x >= r.x - kTouchDeadZone && e.x <= r.x + r.width + kTouchDeadZone && e.y >= r.y - kTouchDeadZone && e.y <= r.y + r.height + kTouchDeadZone;
    }
    if (inside && focused_on_press && !was_field_dragged && was_field_clicks <= 1 && was == focused_ && was->type() == "TextField" && was->select_all_on_mouse_up()) {
        std::size_t units = 0;
        for (char c : was->text()) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++units;
        was->set_selection(units, 0);
    }
    if (inside && was->type() != "Slider" && is_interactive_in_tree(was)) click(*was, e);
    hover_after();  // picked again: the click may have removed elements
}

void Document::pointer_leave() {
    hide_tooltip();
    set_hovered(nullptr);
}

void Document::pointer_cancel() {
    const bool prev_suppress = suppress_sounds_;
    suppress_sounds_ = true;
    drag_.cancel();
    if (number_field_ != nullptr) (void)number_finish(false, false);
    suppress_sounds_ = prev_suppress;
    for (PointerState& ps : pointers_) if (ps.pressed != nullptr || ps.captured != nullptr || ps.touch_view != nullptr) pointer_cancel(ps.id);
    set_hovered(nullptr);
    hide_tooltip();
}

void Document::pointer_cancel(std::uint32_t pointer_id) {
    if (pointer_id == 0) drag_.cancel();
    PointerState* ps = pointer_state(pointer_id);
    if (ps == nullptr) return;
    struct DispatchScope { unsigned& depth; explicit DispatchScope(unsigned& d) : depth(d) { ++depth; } ~DispatchScope() { --depth; } } scope(ps->dispatches);
    Element* target = captured(pointer_id);
    PointerEventRef event{"cancel", last_pointer_.x, last_pointer_.y, 0, 0, 0, false, false, false, pointer_id};
    event.pointer_type = ps->pointer_type;
    event.eraser = ps->eraser;
    (void)dispatch_pointer(target, event);
    // the element that took the press hears that no release comes
    if (Element* taker = ps->pressed; taker != nullptr && taker->on_pointer) {
        const std::uint64_t id = taker->id(), revision = tree_revision_;
        taker->on_pointer(*taker, event);
        if (!still_in_tree(taker, id, revision)) ps->pressed = nullptr;
    }
    Element* lost = ps->captured;
    const std::uint64_t lost_id = lost != nullptr ? lost->id() : 0;
    const std::uint64_t revision = tree_revision_;
    if (ps->pressed != nullptr) ps->pressed->set_pseudo(Pseudo::Active, false);
    if (ps->touch_view != nullptr) touch_scrolls_.erase(ps->touch_view);
    ps->captured = ps->pressed = ps->touch_view = nullptr;
    ps->focused_on_press = false;
    ps->field_scrollbar = false;
    ps->field_dragged = false;
    ps->field_click_count = 0;
    ps->scroll_step = 0;
    set_hovered(nullptr);
    hide_tooltip();
    if (lost != nullptr && still_in_tree(lost, lost_id, revision) && lost->on_pointer_capture_out) lost->on_pointer_capture_out(*lost, pointer_id);
}

void Document::pointer_wheel(const PointerEvent& e) {
    Element* target = captured(e.pointer_id);
    if (target == nullptr) target = pick(*root_, e.x, e.y);
    PointerEventRef event = make_pointer_ref("wheel", e, 0);
    if (!dispatch_pointer(target, event)) return;
    for (Element* el = target; el != nullptr; el = el->parent()) {
        if (el->on_pointer) { el->on_pointer(*el, make_pointer_ref("wheel", e, 0)); if (el->takes_wheel()) return; }
        if (el->list_follows_) continue;  // its view scrolls it
        if (el->type() == "ScrollView" || el->type() == "ListView" || el->multiline() || el->style().overflow == Overflow::Scroll) {
            LayoutBox& b = el->box();
            const ScrollRange r = el->type() == "ScrollView" ? scroll_range(*el) : ScrollRange{};
            float content_h = b.content_height;
            if (const TextBlock* block = wrapped_block(*el)) content_h = block->height;
            else if (el->multiline() && content_h <= 0.0f) {
                const float lh = el->style().line_height > 0 ? el->style().line_height : el->style().font_size * 1.25f;
                std::size_t lines = 1;
                for (char c : el->display_text()) if (c == '\n') ++lines;
                content_h = static_cast<float>(lines) * lh;
            }
            const float max_y = el->type() == "ScrollView" ? r.max_y : std::max(0.0f, content_h - (b.rect.height - el->style().vertical_padding_border()));
            const float max_x = el->type() == "ScrollView" ? r.max_x : std::max(0.0f, b.content_width - (b.rect.width - el->style().horizontal_padding_border()));
            // wheel-step: the pixels one notch scrolls (an input wheel of kWheelUnitsPerNotch is one notch); without it the wheel's pixels as they come
            const float scale = attr_float(*el, "wheel-step", kWheelUnitsPerNotch) / kWheelUnitsPerNotch;
            float ny = std::clamp(b.scroll_y - e.wheel_y * scale, 0.0f, max_y);
            const float snap = attr_float(*el, "data-row-snap", 0.0f);
            if (snap > 1.0f && ny > 0.0f && ny < max_y) ny = std::clamp(std::round(ny / snap) * snap, 0.0f, max_y);
            const float nx = el->wraps_text() ? 0.0f : std::clamp(b.scroll_x - e.wheel_x * scale, 0.0f, max_x);
            if (ny != b.scroll_y || nx != b.scroll_x) { b.scroll_y = ny; b.scroll_x = nx; el->mark_layout_dirty(); if (!el->text_field()) scrolled(*el); }
            return;
        }
    }
}

void Document::click(Element& e, const PointerEvent& ev) {
    (void)ev;
    SoundBatch sound_batch(*this);
    if (e.type() == "Button" && navigation_of(e) == ButtonNavigation::Back) { (void)cancel(e); return; }
    if (e.has_class("jage-number-pad__key")) { const std::string key = e.attribute("data-key"); number_key(key); return; }
    if (e.text_field() && &e == focused_ && is_enabled_in_tree(&e) && on_text_input_request) {
        const bool is_number = e.type() == "NumberField";
        const Element* ptr = &e;
        if (on_text_input_request(e)) {
            if (is_number && number_field_ == ptr) (void)number_finish(false);
            return;
        }
    }
    const auto revision = tree_revision_;
    bool sound_handled = false;
    if (e.type() == "NumberField") { number_open(e); sound_handled = true; }
    if (e.type() == "Toggle") {
        (void)trigger_sound(e, UiSoundEvent::Confirm);
        sound_handled = true;
        const bool mixed = e.has_class("jage-toggle--mixed");
        e.remove_class("jage-toggle--mixed");
        e.set_checked(mixed || !e.checked());
        change(e);
    }
    else if (e.has_class("jage-dropdown__item")) {
        Element* popup = e.parent();
        while (popup != nullptr && !popup->has_class("jage-dropdown__popup")) popup = popup->parent();
        Element* dd = nullptr;
        if (popup != nullptr) { const std::string owner = popup->attribute("data-owner"); root_->visit([&](Element& el) { if (el.type() == "Dropdown" && std::to_string(el.id()) == owner) dd = &el; }); }
        if (dd != nullptr) {
            if (!is_interactive_in_tree(dd)) { dropdown_toggle(*dd, false); return; }
            std::size_t choice = e.index_in_parent();
            const std::string idx_attr = e.attribute("data-index");
            if (!idx_attr.empty()) choice = static_cast<std::size_t>(std::strtoull(idx_attr.c_str(), nullptr, 10));
            dropdown_select_index(*dd, choice);
        }
        return;
    }
    else if (e.has_class("jage-list__item")) {
        Element* list = e.parent();
        while (list != nullptr && list->type() != "ListView") list = list->parent();
        if (list != nullptr) {
            (void)trigger_sound(e, UiSoundEvent::Confirm);
            sound_handled = true;
            list->set_selected_index(list->virtual_list() ? e.row_index() : e.index_in_parent());
            for (const ElementPtr& c : list->children()) c->set_pseudo(Pseudo::Selected, c.get() == &e);
            change(*list);
        }
    }
    else if (e.type() == "Dropdown") {
        (void)trigger_sound(e, UiSoundEvent::Confirm);
        sound_handled = true;
        dropdown_toggle(e, !has_dropdown_popup(*root_, e));
    }
    if (revision != tree_revision_) return;
    if (!sound_handled && e.type() == "Button") {
        const UiSoundEvent click_sound = e.type() == "Button" && attribute_view(e, "data-cancel") == "true" ? UiSoundEvent::Cancel : UiSoundEvent::Confirm;
        (void)trigger_sound(e, click_sound);
    }
    if (e.on_click) e.on_click(e);
    if (revision == tree_revision_ && on_event) on_event(e, "click");
}

bool Document::still_in_tree(const Element* e, std::uint64_t id, std::uint64_t revision) const {
    if (revision == tree_revision_) return true;
    bool found = false;
    root_->visit([&](const Element& candidate) { if (!found && &candidate == e && candidate.id() == id) found = true; });
    return found;
}

void Document::change(Element& e) {
    const auto revision = tree_revision_;
    update_control_visuals(e);
    if (revision != tree_revision_) return;
    apply_element_to_binding(e);
    if (e.on_change) e.on_change(e);
    if (revision == tree_revision_ && on_event) on_event(e, "change");
}

// A box shown or hidden since the last pass counts as what its rules make of it now: its style and its children's are read anew.
const Element* Document::hidden_by(Element& e) {
    const auto hides = [](const ComputedStyle& s) { return s.display == Display::None || s.visibility == Visibility::Hidden; };
    refresh_media();
    std::vector<Element*> chain;
    const Element* hider = nullptr;
    bool stale = false;
    for (Element* p = &e; p != nullptr; p = p->parent()) {
        chain.push_back(p);
        stale = stale || p->style_dirty();
        if (hides(p->style())) hider = p;
    }
    if (!stale) return hider;
    hider = nullptr;
    ComputedStyle above, own;
    const ComputedStyle* parent = nullptr;
    bool anew = false;
    style_asked_ = true;
    for (auto it = chain.rbegin(); it != chain.rend() && hider == nullptr; ++it) {
        Element& at = **it;
        anew = anew || at.style_dirty();
        if (anew) {
            at.inline_only_restyle_ = false;  // style_for notes what this style reads, so the next pass may not skip the element
            style_for(at, parent, prepare_style(at, at.restyle_ == Element::Restyle::Match), own, nullptr);
            std::swap(above, own);
        }
        parent = anew ? &above : &at.target_style;
        if (hides(*parent)) hider = &at;
    }
    style_asked_ = false;
    return hider;
}

bool Document::may_hold_focus(const Element& e) const {
    if (e.document() != this || !e.focusable()) return false;
    for (const Element* p = &e; p != nullptr; p = p->parent())
        if (!p->enabled() || std::find(forgetting_.begin(), forgetting_.end(), p) != forgetting_.end()) return false;
    return true;
}

bool Document::can_focus(Element& e) { return may_hold_focus(e) && hidden_by(e) == nullptr; }

void Document::focus(Element* e) {
    if (e != nullptr && e != focused_ && may_hold_focus(*e))
        if (const Element* hider = hidden_by(*e); hider != nullptr) {
            const auto called = [](const Element& x) { return std::string(x.type()) + (x.name().empty() ? "" : " #" + x.name()); };
            const std::string text = called(*e) + " did not take the focus: " + (hider == e ? "it" : called(*hider)) + " is hidden (display: none or visibility: hidden)";
            if (warned_issues_->insert(text).second) core::emit(core::Severity::Warning, "ui", text);
            return;
        }
    move_focus(e);
}

void Document::move_focus(Element* e) {
    SoundBatch sound_batch(*this);
    if (focused_ == e || (e != nullptr && !may_hold_focus(*e))) return;
    if (number_field_ != nullptr && e != number_field_) {
        const std::uint64_t id = e != nullptr ? e->id() : 0, revision = tree_revision_;
        (void)number_finish(false, false);
        if (e != nullptr && !still_in_tree(e, id, revision)) return;
    }
    if (focused_ != nullptr) {
        Element* previous = focused_;
        if (text_pending_ == previous) {
            const std::uint64_t id = e != nullptr ? e->id() : 0, revision = tree_revision_;
            (void)commit_text();
            if (focused_ != previous || (e != nullptr && !still_in_tree(e, id, revision))) return;
        }
        focused_ = nullptr;
        sync_secure_input();
        const auto revision = tree_revision_;
        previous->set_pseudo(Pseudo::Focus, false);
        if (previous->password() && previous->attribute("reveal") == "true") previous->set_attribute("reveal", "false");  // revealed only while focused
        if (rebuilding_) return;  // a rebuild takes the element away: nobody left it, no blur is told
        if (previous->on_blur) previous->on_blur(*previous);
        if (tree_revision_ != revision) return;
        if (on_event) on_event(*previous, "blur");
        if (tree_revision_ != revision || focused_ != nullptr) return;
    }
    focused_ = e;
    reset_text_history(e);
    sync_secure_input();
    if (focused_ != nullptr && focused_->type() == "NumberField") number_open(*focused_);
    if (focused_ != nullptr) {
        Element* current = focused_;
        const auto revision = tree_revision_;
        current->set_pseudo(Pseudo::Focus, true);
        current->reveal_caret_ = true;
        if (current->type() == "TextField" && current->select_all_on_focus()) {
            std::size_t units = 0;
            for (char c : current->text()) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++units;
            current->set_selection(units, 0);
        }
        if (!rebuilding_ && !suppress_focus_sound_ && focus_visible_) (void)trigger_sound(*current, UiSoundEvent::Focus);
        if (current->on_focus) current->on_focus(*current);
        if (revision == tree_revision_ && focused_ == current && on_event) on_event(*current, "focus");
        sync_secure_input();
    }
}

std::string_view Document::sound_for(const Element& e JAGE_LIFETIMEBOUND, UiSoundEvent event) const noexcept {
    const UiStyleSounds* sounds = e.style().sounds.get();
    if (sounds == nullptr) return {};
    switch (event) {
        case UiSoundEvent::Focus: return sounds->focus;
        case UiSoundEvent::Press: return sounds->press;
        case UiSoundEvent::Confirm: return sounds->confirm;
        case UiSoundEvent::Cancel: return sounds->cancel;
    }
    return {};
}

bool Document::sound_declared(const Element& e, UiSoundEvent event) const noexcept {
    const UiStyleSounds* sounds = e.style().sounds.get();
    return sounds != nullptr && (sounds->declared & static_cast<std::uint8_t>(1u << static_cast<unsigned>(event))) != 0;
}

std::string_view Document::sound_bus_for(const Element& e JAGE_LIFETIMEBOUND) const noexcept {
    const UiStyleSounds* sounds = e.style().sounds.get();
    const std::string_view bus = sounds != nullptr ? std::string_view(sounds->bus) : std::string_view{};
    return bus.empty() ? kDefaultUiSoundBus : bus;
}

audio::VoiceHandle Document::emit_sound(const Element* e, UiSoundEvent event, std::string_view clip, std::string_view bus) {
    if (clip.empty() || !sounds_enabled_ || suppress_sounds_) return {};
    const std::string_view effective_bus = bus.empty() ? kDefaultUiSoundBus : bus;
    const audio::VoiceHandle voice = play_ui_sound(clip, bus, &sound_stats_, sound_engine_);
    if (e != nullptr && on_sound) on_sound(*e, event, clip, effective_bus);
    return voice;
}

audio::VoiceHandle Document::queue_sound(const Element* e, std::uint64_t id, std::uint64_t rev, UiSoundEvent event, std::string_view clip, std::string_view bus) {
    if (clip.empty() || !sounds_enabled_ || suppress_sounds_) return {};
    if (sound_batch_depth_ <= 0) return emit_sound(e, event, clip, bus);
    const auto rank = [](UiSoundEvent ev) noexcept -> int {
        switch (ev) {
            case UiSoundEvent::Focus: return 0;
            case UiSoundEvent::Press: return 1;
            case UiSoundEvent::Confirm: return 2;
            case UiSoundEvent::Cancel: return 3;
        }
        return 0;
    };
    const bool take = !pending_sound_.active || rank(event) > rank(pending_sound_.event) ||
                      (event == UiSoundEvent::Focus && pending_sound_.event == UiSoundEvent::Focus);
    if (take) {
        pending_sound_.active = true;
        pending_sound_.event = event;
        pending_sound_.element = e;
        pending_sound_.element_id = id;
        pending_sound_.element_rev = rev;
        pending_sound_.clip = std::string(clip);
        pending_sound_.bus = std::string(bus);
    }
    return {};
}

void Document::flush_pending_sound() {
    if (!pending_sound_.active) return;
    PendingSound p = std::move(pending_sound_);
    pending_sound_ = {};
    const Element* live = p.element != nullptr && still_in_tree(p.element, p.element_id, p.element_rev) ? p.element : nullptr;
    (void)emit_sound(live != nullptr ? live : root_.get(), p.event, p.clip, p.bus);
}

void Document::prewarm_sheet_sounds(const Stylesheet& sheet) {
    for (const Rule& rule : sheet.rules()) {
        for (const CompiledDeclaration& d : rule.compiled) {
            if (d.kind != SetterKind::Typed || !is_sound_clip(d.property)) continue;
            if (d.data.aux < rule.compiled_strings.size()) prewarm_ui_sound(rule.compiled_strings[d.data.aux], sound_engine_);
        }
    }
}

audio::VoiceHandle Document::trigger_sound(const Element& e, UiSoundEvent event) {
    const std::string_view clip = sound_for(e, event);
    if (clip.empty()) return {};
    const UiStyleSounds* sounds = e.style().sounds.get();
    const std::string_view bus = sounds != nullptr ? std::string_view(sounds->bus) : std::string_view{};
    return queue_sound(&e, e.id(), tree_revision_, event, clip, bus);
}

void Document::set_focus_visible(bool visible) {
    if (focus_visible_ == visible) return;
    focus_visible_ = visible;
    if (focused_ != nullptr) restyle_state(*focused_, static_cast<std::uint8_t>(Pseudo::Focus));
}

void Document::restore_focus() {
    const auto name = attribute_view(*root_, "default-focus");
    if (name.empty()) return;
    Element* preferred = find(name);
    if (preferred != nullptr && preferred->focusable() && is_interactive_in_tree(preferred)) move_focus(preferred);
    else focus_next();
}

void Document::step_focus(bool backwards, bool tabs) {
    SoundBatch sound_batch(*this);
    struct Order {
        Element* first = nullptr;
        Element* last = nullptr;
        Element* before = nullptr;
        Element* after = nullptr;
        bool found = false;
        void add(Element& e, bool current) {
            if (first == nullptr) first = &e;
            if (current) { before = last; found = true; }
            else if (found && after == nullptr) after = &e;
            last = &e;
        }
    };
    Order all, strip;
    root_->visit([&](Element& e) {
        if (!e.focusable() || !is_interactive_in_tree(&e)) return;
        all.add(e, &e == focused_);
        if (tabs && e.type() == "Button" && navigation_of(e) == ButtonNavigation::Tab) strip.add(e, &e == focused_);
    });
    const auto& order = strip.first != nullptr ? strip : all;
    Element* next = backwards ? (order.before != nullptr ? order.before : order.last) : (order.after != nullptr ? order.after : order.first);
    move_focus(next);
    if (strip.first != nullptr && focused_ == next) (void)submit(*focused_);
}

void Document::focus_next(bool backwards) { step_focus(backwards, false); }

namespace {
NavigationDirection arrow_direction(Key k) {
    switch (k) {
        case Key::Left: return NavigationDirection::Left;
        case Key::Right: return NavigationDirection::Right;
        case Key::Up: return NavigationDirection::Up;
        case Key::Down: return NavigationDirection::Down;
        default: return NavigationDirection::None;
    }
}
// focusable, enabled with its ancestors, displayed with its ancestors, visible and laid out with an area
bool navigable(const Element& e) {
    if (!e.focusable() || e.style().visibility != Visibility::Visible || e.box().world.width <= 0 || e.box().world.height <= 0) return false;
    for (const Element* p = &e; p != nullptr; p = p->parent()) if (!p->enabled() || !p->placement_visible() || p->style().display == Display::None || p->style().visibility == Visibility::Hidden) return false;
    return true;
}
}  // namespace

namespace {
template <typename Event, typename Trickle, typename Bubble>
bool walk_event(Document& document, Element* target, Event& event, Trickle&& trickle, Bubble&& bubble) {
    if (target == nullptr) return true;
    const auto revision = document.tree_revision();
    std::size_t depth = 0;
    for (Element* p = target; p != nullptr; p = p->parent()) ++depth;
    event.trickle_down = true;
    while (depth > 0 && !event.stopped) {
        Element* p = target;
        for (std::size_t i = 1; i < depth; ++i) p = p->parent();
        --depth;
        trickle(*p, event);
        if (document.tree_revision() != revision) return false;
    }
    event.trickle_down = false;
    for (Element* p = target; p != nullptr && !event.stopped; p = p->parent()) {
        bubble(*p, event);
        if (document.tree_revision() != revision) return false;
    }
    return !event.prevented;
}
}

bool Document::dispatch_pointer(Element* target, PointerEventRef& event) {
    const auto revision = tree_revision_;
    if (on_pointer_event) on_pointer_event(target, event);
    if (revision != tree_revision_) return false;
    return walk_event(*this, target, event,
        [](Element& e, PointerEventRef& p) { if (e.on_pointer_trickle) e.on_pointer_trickle(e, p); },
        [](Element& e, PointerEventRef& p) {
            const bool clickable = (p.kind == "down" || p.kind == "up") && p.button == 1 && e.type() == "Button" && is_enabled_in_tree(&e);
            if (e.on_pointer_bubble) e.on_pointer_bubble(e, p);
            if (clickable) p.stopped = true;
        });
}

bool Document::dispatch_key(const KeyEvent& key, bool down) {
    KeyboardEvent event;
    event.key_code = key.key_code;
    event.key = key.key;
    event.down = down;
    event.shift = key.shift; event.ctrl = key.ctrl; event.alt = key.alt; event.super = key.super; event.repeat = key.repeat;
    return walk_event(*this, focused_, event,
        [](Element& e, KeyboardEvent& k) { if (e.on_key_trickle) e.on_key_trickle(e, k); },
        [](Element& e, KeyboardEvent& k) { if (e.on_key) e.on_key(e, k); });
}

bool Document::offer_key(const KeyEvent& e) { return focused_ != nullptr && !dispatch_key(e, true); }

bool Document::takes_text() const noexcept {
    for (const Element* p = focused_; p != nullptr; p = p->parent()) if (p->on_text) return !focused_->text_field();
    return false;
}

bool Document::captures_keyboard() const noexcept {
    return (focused_ != nullptr && focused_->text_field()) || takes_text() || has_open_dropdown() || number_field_ != nullptr;
}

void Document::key_up(const KeyEvent& e) { (void)dispatch_key(e, false); }

bool Document::dispatch(NavigationEvent& n) {
    if (n.target == nullptr) return false;
    SoundBatch sound_batch(*this);
    n.stopped = false;
    if (n.kind == NavigationEvent::Kind::Cancel && number_field_ != nullptr) return number_finish(false, true);
    const std::uint64_t target_id = n.target->id(), nav_revision = tree_revision_;
    std::string cancel_clip, cancel_bus;
    if (n.kind == NavigationEvent::Kind::Cancel) {
        cancel_clip = std::string(sound_for(*n.target, UiSoundEvent::Cancel));
        if (const UiStyleSounds* sounds = n.target->style().sounds.get()) cancel_bus = sounds->bus;
    }
    const bool walked = walk_event(*this, n.target, n,
        [](Element& e, NavigationEvent& event) { if (e.on_navigation_trickle) e.on_navigation_trickle(e, event); },
        [](Element& e, NavigationEvent& event) { if (e.on_navigation) e.on_navigation(e, event); });
    if (n.kind == NavigationEvent::Kind::Cancel) {
        const bool handled = n.stopped || n.prevented;
        if (handled && !cancel_clip.empty()) {
            const Element* live = still_in_tree(n.target, target_id, nav_revision) ? n.target : nullptr;
            (void)queue_sound(live, target_id, nav_revision, UiSoundEvent::Cancel, cancel_clip, cancel_bus);
        }
        return handled;
    }
    if (!walked) return false;
    Element& t = *n.target;
    if (n.kind == NavigationEvent::Kind::Submit) {
        if (!is_enabled_in_tree(&t)) return false;
        if (t.text_field() && !n.from_key && on_text_input_request && on_text_input_request(t)) return true;
        if (t.type() != "Button" && t.type() != "Toggle" && t.type() != "Dropdown" && !t.has_class("jage-list__item")) {
            if (n.stopped) (void)trigger_sound(t, UiSoundEvent::Confirm);
            return false;
        }
        click(t, PointerEvent{});
        return true;
    }
    if (n.direction == NavigationDirection::None) return false;
    // from the target when it can hold the focus, else from the focused element, else the first in Tab order
    const Element* from = navigable(t) ? &t : (focused_ != nullptr && navigable(*focused_)) ? focused_ : nullptr;
    Element* next = nullptr;
    if (from != nullptr) next = navigation_neighbour(*from, n.direction);
    else root_->visit([&](Element& e) { if (next == nullptr && navigable(e)) next = &e; });
    if (next == nullptr) return false;
    move_focus(next);
    return true;
}

Element* Document::navigation_neighbour(const Element& from, NavigationDirection d) JAGE_LIFETIMEBOUND {
    if (d == NavigationDirection::None) return nullptr;
    constexpr float kTolerance = 0.5f;
    const Rect f = from.box().world;
    const bool horizontal = d == NavigationDirection::Left || d == NavigationDirection::Right;
    Element* best = nullptr;
    bool best_overlaps = false;
    float best_edge = 0, best_cross = 0;
    root_->visit([&](Element& c) {
        if (&c == &from || !navigable(c)) return;
        const Rect r = c.box().world;
        float edge = 0;
        switch (d) {
            case NavigationDirection::Right: edge = r.x - (f.x + f.width); break;
            case NavigationDirection::Left: edge = f.x - (r.x + r.width); break;
            case NavigationDirection::Down: edge = r.y - (f.y + f.height); break;
            default: edge = f.y - (r.y + r.height); break;
        }
        if (edge < -kTolerance) return;
        edge = std::max(edge, 0.0f);
        const float lo_f = horizontal ? f.y : f.x, hi_f = lo_f + (horizontal ? f.height : f.width);
        const float lo_c = horizontal ? r.y : r.x, hi_c = lo_c + (horizontal ? r.height : r.width);
        const bool overlaps = std::min(hi_f, hi_c) - std::max(lo_f, lo_c) > 0;
        const float cross = std::fabs((lo_c + hi_c) - (lo_f + hi_f)) * 0.5f;
        const bool better = best == nullptr || (overlaps != best_overlaps ? overlaps : edge != best_edge ? edge < best_edge : cross < best_cross);
        if (!better) return;
        best = &c;
        best_overlaps = overlaps;
        best_edge = edge;
        best_cross = cross;
    });
    return best;
}

namespace {
std::size_t text_units(std::string_view text) {
    std::size_t count = 0;
    for (char c : text) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++count;
    return count;
}
std::size_t text_byte(std::string_view text, std::size_t unit) {
    std::size_t at = 0;
    while (at < text.size() && unit > 0) { ++at; while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) ++at; --unit; }
    return at;
}
// the caret one step back or on: a code point, in a password field a grapheme cluster
std::size_t previous_unit(const Element& f, std::size_t caret) {
    if (!f.password()) return caret - 1;
    const MaskedRun& run = f.mask_run();
    const std::size_t at = run.to_display(caret);
    return run.to_real(run.to_real(at) < caret ? at : at - 1);
}
std::size_t next_unit(const Element& f, std::size_t caret) {
    if (!f.password()) return caret + 1;
    const MaskedRun& run = f.mask_run();
    return run.to_real(run.to_display(caret) + 1);
}
}

bool Document::key_down(const KeyEvent& e) {
    SoundBatch sound_batch(*this);
    if (arrow_direction(e.key) != NavigationDirection::None || e.key == Key::Tab || e.key == Key::Enter || e.key == Key::Space || e.key == Key::Escape) {
        set_focus_visible(true);
        if (focused_ == nullptr && e.key != Key::Escape) restore_focus();
    }
    const bool outer = key_taken_;
    key_taken_ = false;
    press_key(e);
    const bool taken = key_taken_;
    key_taken_ = outer;
    return taken;
}

void Document::press_key(const KeyEvent& e) {
    if (drag_.active()) { key_taken_ = true; if (e.key == Key::Escape) drag_.cancel(); return; }  // no key edits what is being dragged
    if (menu_.key_down(e)) { key_taken_ = true; return; }
    if (has_open_dropdown()) { dropdown_key_down(e); return; }
    if (!e.offered && !dispatch_key(e, true)) { key_taken_ = true; return; }
    if (e.repeat && !e.navigation_repeat && (e.key == Key::Escape || focused_ == nullptr || !focused_->text_field())) return;
    if (e.text_supplied && ((e.key >= Key::D0 && e.key <= Key::D9) || e.key == Key::Decimal || e.key == Key::Minus)) return;
    if (e.key == Key::Tab) { step_focus(e.shift, true); key_taken_ = true; return; }
    const NavigationDirection direction = arrow_direction(e.key);
    const bool submit_key = e.key == Key::Enter || e.key == Key::Space;
    const bool cancel_key = e.key == Key::Escape;
    // the key no control took: a navigation event from the focused element (the root without a focus)
    auto navigate_from = [&](Element& target) {
        if (direction == NavigationDirection::None && !submit_key && !cancel_key) return;
        NavigationEvent n;
        n.kind = direction != NavigationDirection::None ? NavigationEvent::Kind::Move : cancel_key ? NavigationEvent::Kind::Cancel : NavigationEvent::Kind::Submit;
        n.direction = direction;
        n.target = &target;
        n.shift = e.shift;
        n.ctrl = e.ctrl;
        n.alt = e.alt;
        n.from_key = true;
        if (dispatch(n) || n.prevented) key_taken_ = true;
    };
    if (focused_ == nullptr) { navigate_from(*root_); return; }
    Element& f = *focused_;
    if (!is_enabled_in_tree(&f)) return;
    if (e.from_gamepad && !e.repeat && !e.ctrl && !e.alt && !e.super && !e.shift &&
        e.key == Key::Enter && f.text_field() && on_text_input_request && on_text_input_request(f)) {
        key_taken_ = true;
        return;
    }
    if (f.type() == "NumberField") {
        if (e.key == Key::Escape && number_field_ != nullptr) { key_taken_ = true; (void)number_finish(false, true); return; }
        if (e.key == Key::Enter) { if (number_field_ == nullptr) number_open(f); else (void)number_finish(true, true); return; }
        if (!e.ctrl && !e.alt && !e.shift && e.key >= Key::D0 && e.key <= Key::D9) {
            number_open(f);
            text_input(std::string(1, static_cast<char>('0' + static_cast<int>(e.key) - static_cast<int>(Key::D0))));
            return;
        }
        if (!e.ctrl && !e.alt && (e.key == Key::Decimal || e.key == Key::Minus)) { number_open(f); text_input(e.key == Key::Minus ? "-" : "."); return; }
        if (e.key == Key::Backspace || e.key == Key::Delete) {
            const std::uint64_t id = f.id(), revision = tree_revision_;
            number_open(f);
            if (!still_in_tree(&f, id, revision)) return;
        }
        if (e.key == Key::Backspace || e.key == Key::Delete || e.key == Key::Left || e.key == Key::Right || e.key == Key::Home || e.key == Key::End) number_replace_ = false;
    }
    if (f.text_field()) {
        if (!f.multiline() && (e.key == Key::Up || e.key == Key::Down)) { navigate_from(f); return; }
        const std::string_view text = f.text();
        const std::size_t size = text_units(text);
        std::size_t caret = std::min(f.caret(), size);
        const std::size_t anchor = std::min(f.selection_anchor(), size);
        const bool has_selection = f.type() == "TextField" && caret != anchor;
        const std::size_t sel_lo = std::min(caret, anchor), sel_hi = std::max(caret, anchor);
        if (f.type() == "TextField" && (e.ctrl || e.super) && !e.alt) {
            const bool password = f.attribute("password") == "true";
            if (e.key == Key::A || e.key == Key::C || e.key == Key::X || e.key == Key::V) key_taken_ = true;
            if (e.key == Key::Z || e.key == Key::Y) { if (undo_text(f, e.key == Key::Y || e.shift)) key_taken_ = true; return; }
            if (e.key == Key::A) { f.set_selection(size, 0); return; }
            if (e.key == Key::C) {
                if (has_selection && !password) {
                    const std::size_t begin = text_byte(text, sel_lo), finish = text_byte(text, sel_hi);
                    const std::string copied(text.substr(begin, finish - begin));
                    if (on_clipboard_write) on_clipboard_write(copied); else platform::set_clipboard_text(copied);
                }
                return;
            }
            if (e.key == Key::X) {
                if (has_selection && !password) {
                    const std::size_t begin = text_byte(text, sel_lo), finish = text_byte(text, sel_hi);
                    const std::string copied(text.substr(begin, finish - begin));
                    const std::string before_text(text);
                    std::string next_value(text);
                    next_value.erase(begin, finish - begin);
                    const std::uint64_t id = f.id(), revision = tree_revision_;
                    const std::size_t before_caret = f.caret(), before_anchor = f.selection_anchor();
                    if (on_clipboard_write) on_clipboard_write(copied); else platform::set_clipboard_text(copied);
                    if (!still_in_tree(&f, id, revision) || focused_ != &f) return;
                    if (f.text() != before_text || f.caret() != before_caret || f.selection_anchor() != before_anchor) return;
                    (void)edit_text(f, next_value, sel_lo);
                }
                return;
            }
            if (e.key == Key::V) {
                std::string clip;
                const bool ok = on_clipboard_read ? on_clipboard_read(clip) : platform::clipboard_text(clip);
                if (ok && !clip.empty()) text_input(clip);
                return;
            }
        }
        const bool page = e.key == Key::PageUp || e.key == Key::PageDown;
        const bool vertical = page || e.key == Key::Up || e.key == Key::Down;
        const bool moving = vertical || e.key == Key::Left || e.key == Key::Right || e.key == Key::Home || e.key == Key::End;
        const TextBlock* block = moving ? wrapped_block(f) : nullptr;
        if (page && !block) return;
        const std::size_t row = block ? block->line_of(static_cast<int>(caret), f.upstream_) : 0;
        std::size_t start = 0, end = 0, first = 0, last = 0;
        bool upstream = false;
        if (block) {
            first = static_cast<std::size_t>(block->lines[row].first_unit);
            last = static_cast<std::size_t>(block->lines[row].end_unit);
        } else if (moving) {
            const std::size_t at = text_byte(text, caret);
            const auto newline = at == 0 ? std::string_view::npos : text.rfind('\n', at - 1);
            start = newline == std::string_view::npos ? 0 : newline + 1;
            const auto end_line = text.find('\n', at);
            end = end_line == std::string_view::npos ? text.size() : end_line;
            first = caret - text_units(text.substr(start, at - start));
            last = caret + text_units(text.substr(at, end - at));
        }
        if (!vertical) f.preferred_column_ = static_cast<std::size_t>(-1);
        switch (e.key) {
            case Key::Left:
                if (has_selection && !e.shift && !e.alt && !e.ctrl && !e.super) caret = sel_lo;
                else if (e.alt && !f.password()) {
                    std::vector<char32_t> cps;
                    text::utf8_decode(text, cps);
                    auto is_word = [](char32_t cp) { return (cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') || cp == U'_' || cp >= 0x80u; };
                    while (caret > 0 && !is_word(cps[caret - 1])) --caret;
                    while (caret > 0 && is_word(cps[caret - 1])) --caret;
                } else if ((e.ctrl || e.super) && !e.alt) caret = first;
                else if (block && row > 0 && caret == first && block->lines[row - 1].soft_break) upstream = true;
                else if (caret > 0) caret = previous_unit(f, caret);
                break;
            case Key::Right:
                if (has_selection && !e.shift && !e.alt && !e.ctrl && !e.super) caret = sel_hi;
                else if (e.alt && !f.password()) {
                    std::vector<char32_t> cps;
                    text::utf8_decode(text, cps);
                    auto is_word = [](char32_t cp) { return (cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') || cp == U'_' || cp >= 0x80u; };
                    while (caret < size && is_word(cps[caret])) ++caret;
                    while (caret < size && !is_word(cps[caret])) ++caret;
                } else if ((e.ctrl || e.super) && !e.alt) {
                    caret = last;
                    upstream = block && block->lines[row].soft_break;
                } else if (caret < size && !(block && caret == last && block->lines[row].soft_break)) {
                    caret = next_unit(f, caret);
                    upstream = block && caret == last && block->lines[row].soft_break;
                }
                break;
            case Key::Home: caret = f.multiline() && !e.ctrl ? first : 0; break;
            case Key::End:
                caret = f.multiline() && !e.ctrl ? last : size;
                upstream = block && !e.ctrl && block->lines[row].soft_break;
                break;
            case Key::PageUp: case Key::PageDown: case Key::Up: case Key::Down: {
                if (block) {
                    if (!f.keep_x_) f.preferred_x_ = block->caret_x(static_cast<int>(caret), row);
                    const float height = f.box().rect.height - f.style().vertical_padding_border();
                    const float step = block->lines[row].height;
                    const auto count = page && step > 0 ? static_cast<std::size_t>(std::max(1.0f, std::floor(height / step))) : 1u;
                    const bool up = e.key == Key::Up || e.key == Key::PageUp;
                    const auto to = up ? row - std::min(row, count) : std::min(row + count, block->lines.size() - 1);
                    const int unit = block->unit_at(f.preferred_x_, to);
                    caret = static_cast<std::size_t>(unit);
                    upstream = block->lines[to].soft_break && unit == block->lines[to].end_unit;
                    break;
                }
                if (f.preferred_column_ == static_cast<std::size_t>(-1)) f.preferred_column_ = caret - first;
                std::size_t next_start = start, next_end = end;
                if (e.key == Key::Up && start > 0) {
                    next_end = start - 1;
                    const auto previous = next_end == 0 ? std::string_view::npos : text.rfind('\n', next_end - 1);
                    next_start = previous == std::string_view::npos ? 0 : previous + 1;
                } else if (e.key == Key::Down && end < text.size()) {
                    next_start = end + 1;
                    const auto next = text.find('\n', next_start);
                    next_end = next == std::string_view::npos ? text.size() : next;
                }
                caret = text_units(text.substr(0, next_start)) + std::min(f.preferred_column_, text_units(text.substr(next_start, next_end - next_start)));
                break;
            }
            case Key::Backspace: case Key::Delete: {
                const std::size_t from = has_selection ? sel_lo : (e.key == Key::Backspace && caret > 0 ? previous_unit(f, caret) : caret);
                const std::size_t to = has_selection ? sel_hi : (e.key == Key::Delete && caret < size ? next_unit(f, caret) : caret);
                key_taken_ = true;
                if (from == to) return;
                std::string value(text);
                const std::size_t begin = text_byte(text, from), finish = text_byte(text, to);
                value.erase(begin, finish - begin);
                (void)edit_text(f, value, from);
                return;
            }
            case Key::Enter:
                key_taken_ = true;
                if (f.multiline()) { text_input("\n"); return; }
            {
                const std::uint64_t id = f.id(), revision = tree_revision_;
                (void)trigger_sound(f, UiSoundEvent::Confirm);
                f.set_text_edited(false);
                if (f.attribute("is-delayed") != "true") change(f);
                else if (text_pending_ == &f) (void)commit_text();
                if (!still_in_tree(&f, id, revision)) return;
                if (f.on_confirm) f.on_confirm(f);
                if (!still_in_tree(&f, id, revision)) return;
                if (on_event) on_event(f, "submit");
                if (still_in_tree(&f, id, revision)) navigate_from(f);
                return;
            }
            case Key::Escape: {
                key_taken_ = true;
                if (text_pending_ == &f) {  // a delayed field gives back the text it had and commits nothing
                    text_pending_ = nullptr;
                    const std::uint64_t id = f.id(), revision = tree_revision_;
                    f.set_text(text_entry_);
                    f.set_caret(text_units(text_entry_));
                    if (f.on_text_changed) f.on_text_changed(f);
                    if (!still_in_tree(&f, id, revision)) return;
                }
                (void)trigger_sound(f, UiSoundEvent::Cancel);
                focus(nullptr);
                return;
            }
            default: return;
        }
        key_taken_ = true;
        if (f.type() == "TextField" && e.shift) f.set_selection(caret, anchor);
        else f.set_caret(caret);
        f.upstream_ = upstream;
        f.keep_x_ = block && vertical;
        return;
    }
    if (f.type() == "Slider") {
        // a horizontal slider takes Left, Right, Home and End; Up and Down navigate
        const double lo = attr_double(f, "low", 0.0), hi = attr_double(f, "high", 1.0);
        if (e.key == Key::Left || e.key == Key::Right || e.key == Key::Home || e.key == Key::End) key_taken_ = true;
        const double specified = attr_double(f, "step", 0);
        const double step = specified > 0 ? specified : (hi - lo) / 20;
        if (e.key == Key::Left) { f.set_value(std::max(lo, f.value() - step)); change(f); return; }
        if (e.key == Key::Right) { f.set_value(std::min(hi, f.value() + step)); change(f); return; }
        if (e.key == Key::Home) { f.set_value(lo); change(f); return; }
        if (e.key == Key::End) { f.set_value(hi); change(f); return; }
    }
    if (e.key == Key::Left || e.key == Key::Right) {
        const bool right = e.key == Key::Right;
        if (f.type() == "Toggle") {
            key_taken_ = true;
            if (f.checked() != right || f.has_class("jage-toggle--mixed")) { (void)trigger_sound(f, UiSoundEvent::Confirm); f.remove_class("jage-toggle--mixed"); f.set_checked(right); change(f); }
            return;
        }
        if (f.type() == "Dropdown") {
            key_taken_ = true;
            if (const std::size_t count = choice_count(attribute_view(f, "choices")); count > 0) {
                const auto index = f.selected_index() % count;
                const auto next = right ? (index + 1) % count : (index + count - 1) % count;
                if (next != f.selected_index()) { (void)trigger_sound(f, UiSoundEvent::Confirm); f.set_selected_index(next); change(f); }
            }
            return;
        }
    }
    if (f.type() == "ListView" && (e.key == Key::Up || e.key == Key::Down || e.key == Key::Home || e.key == Key::End)) {
        // the selection takes Up, Down, Home and End; Left and Right navigate
        const std::size_t n = f.virtual_list() ? f.item_count() : f.child_count();
        if (n == 0) return;
        const std::size_t before = f.selected_index();
        std::size_t sel = before;
        if (e.key == Key::Up && sel > 0) --sel; else if (e.key == Key::Down && sel + 1 < n) ++sel; else if (e.key == Key::Home) sel = 0; else if (e.key == Key::End) sel = n - 1; else return;
        if (sel != before) (void)trigger_sound(f, UiSoundEvent::Focus);
        f.set_selected_index(sel);
        for (const ElementPtr& row : f.children()) row->set_pseudo(Pseudo::Selected, (f.virtual_list() ? row->row_index() : row->index_in_parent()) == sel);
        if (f.virtual_list()) f.scroll_to_index(sel);
        change(f);
        return;
    }
    navigate_from(f);
}

bool Document::edit_text(Element& e, std::string_view value, std::size_t caret, bool typed) {
    if (e.type() == "NumberField") return number_edit(e, value, caret);
    const std::size_t old_caret = e.caret(), old_anchor = e.selection_anchor();
    e.set_caret(caret);
    e.preferred_column_ = static_cast<std::size_t>(-1);
    if (e.text() == value) return true;
    if (&e == focused_ && !e.password()) {
        if (!(typed && text_typing_ && !text_undo_.empty())) text_undo_.push_back(TextStep{std::string(e.text()), old_caret, old_anchor});
        text_redo_.clear();
        text_typing_ = typed;
    }
    e.set_text(value);
    e.set_text_edited(true);
    if (e.password()) e.set_caret(e.mask_run().snap_end(caret));  // an edit that joins clusters leaves the caret after the joined one
    const std::uint64_t id = e.id(), revision = tree_revision_;
    if (e.on_text_changed) e.on_text_changed(e);
    if (!still_in_tree(&e, id, revision)) return true;
    if (e.attribute("is-delayed") == "true" && &e == focused_) text_pending_ = &e;
    else change(e);
    return true;
}

bool Document::undo_text(Element& e, bool redo) {
    std::vector<TextStep>& from = redo ? text_redo_ : text_undo_;
    std::vector<TextStep>& to = redo ? text_undo_ : text_redo_;
    if (&e != focused_ || from.empty()) return false;
    TextStep step = std::move(from.back());
    from.pop_back();
    to.push_back(TextStep{std::string(e.text()), e.caret(), e.selection_anchor()});
    text_typing_ = false;
    e.set_text(step.text);
    e.set_selection(step.caret, step.anchor);
    const std::uint64_t id = e.id(), revision = tree_revision_;
    if (e.on_text_changed) e.on_text_changed(e);
    if (!still_in_tree(&e, id, revision)) return true;
    if (e.attribute("is-delayed") != "true") change(e);
    else text_pending_ = e.text() != text_entry_ ? &e : nullptr;
    return true;
}

void Document::reset_text_history(Element* focused) {
    text_undo_.clear();
    text_redo_.clear();
    text_typing_ = false;
    text_pending_ = nullptr;
    text_entry_ = focused != nullptr && focused->text_field() ? std::string(focused->text()) : std::string();
}

void Document::resume_text(std::string_view text, std::size_t caret, std::size_t anchor) {
    if (focused_ == nullptr || focused_->type() != "TextField") return;
    Element& f = *focused_;
    if (f.text() != text) {
        text_undo_.push_back(TextStep{std::string(f.text()), f.caret(), f.selection_anchor()});
        f.set_text(text);
        if (f.attribute("is-delayed") == "true") text_pending_ = &f;
    }
    f.set_text_edited(true);
    f.set_selection(caret, anchor);
}

bool Document::commit_text() {
    Element* f = text_pending_;
    text_pending_ = nullptr;
    if (f == nullptr || f != focused_) return false;
    text_typing_ = false;
    if (f->text() == text_entry_) return false;
    text_entry_ = std::string(f->text());
    change(*f);
    return true;
}

bool Document::submit_text_entry(Element& field, std::string_view text) {
    if (field.document() != this || !field.text_field() || !is_interactive_in_tree(&field)) return false;
    SoundBatch sound_batch(*this);
    if (field.type() == "NumberField") return number_submit_text(field, text);
    (void)trigger_sound(field, UiSoundEvent::Confirm);
    const std::uint64_t id = field.id(), revision = tree_revision_;
    const std::size_t caret = text_units(text);
    (void)edit_text(field, text, caret, false);
    if (!still_in_tree(&field, id, revision)) return true;
    if (text_pending_ == &field) {
        (void)commit_text();
        if (!still_in_tree(&field, id, revision)) return true;
    }
    field.set_text_edited(false);
    if (focused_ == &field) text_entry_ = std::string(field.text());
    if (field.on_confirm) field.on_confirm(field);
    if (!still_in_tree(&field, id, revision)) return true;
    if (on_event) on_event(field, "confirm");
    return true;
}

void Document::cancel_text_entry(Element& field) {
    if (field.document() != this) return;
    if (field.type() == "NumberField" && number_field_ == &field) (void)number_finish(false);
}

void Document::text_input(std::string_view utf8) {
    if (has_open_dropdown()) {
        Element& field = *dropdown_.filter_field;
        std::vector<char32_t> in;
        text::utf8_decode(utf8, in);
        bool changed = false;
        for (char32_t c : in) {
            if (c < 0x20 || c == 0x7F) continue;
            if (c == U' ' && dropdown_.filter.empty()) continue;
            if (!changed && field.caret() != field.selection_anchor()) {
                dropdown_.filter.clear();
                dropdown_.chosen = false;
            }
            text::utf8_append(dropdown_.filter, c);
            changed = true;
        }
        if (changed) dropdown_apply_filter();
        return;
    }
    if (takes_text() && is_enabled_in_tree(focused_)) {
        for (Element* p = focused_; p != nullptr; p = p->parent()) if (p->on_text) { (void)p->on_text(*p, utf8); return; }
    }
    if (focused_ == nullptr || !focused_->text_field() || !is_enabled_in_tree(focused_)) return;
    Element& f = *focused_;
    if (f.type() == "NumberField") {
        const std::uint64_t id = f.id(), revision = tree_revision_;
        number_open(f);
        if (!still_in_tree(&f, id, revision)) return;
    }
    std::vector<char32_t> cps, in;
    text::utf8_decode(f.text(), cps);
    text::utf8_decode(utf8, in);
    std::size_t caret = std::min(f.caret(), cps.size());
    const std::size_t anchor = std::min(f.selection_anchor(), cps.size());
    const std::size_t max_len = static_cast<std::size_t>(std::strtoul(f.attribute("max-length", "0").c_str(), nullptr, 10));
    const bool number = f.type() == "NumberField";
    bool has_selection = !number && caret != anchor;
    const std::size_t sel_lo = std::min(caret, anchor), sel_hi = std::max(caret, anchor);
    bool replace = number && number_replace_;
    bool carriage_return = false;
    for (char32_t c : in) {
        if (c == '\n' && carriage_return) { carriage_return = false; continue; }
        carriage_return = c == '\r' && f.multiline();
        if (c == '\r' && f.multiline()) c = '\n';
        if ((c < 0x20 && !(c == '\n' && f.multiline())) || c == 0x7F) continue;
        if (has_selection) { cps.erase(cps.begin() + static_cast<std::ptrdiff_t>(sel_lo), cps.begin() + static_cast<std::ptrdiff_t>(sel_hi)); caret = sel_lo; has_selection = false; }
        if (max_len > 0 && cps.size() >= max_len) continue;
        if (number && c == ',') c = '.';
        if (number && c == '-') {  // the sign toggles wherever the caret stands
            if (!cps.empty() && cps.front() == '-') { cps.erase(cps.begin()); caret = caret > 0 ? caret - 1 : 0; }
            else { cps.insert(cps.begin(), c); ++caret; }
            replace = false;
            continue;
        }
        if (replace) { cps.clear(); caret = 0; replace = false; }
        cps.insert(cps.begin() + static_cast<std::ptrdiff_t>(caret), c);
        ++caret;
    }
    if (edit_text(f, text::utf8_encode(cps), caret, in.size() == 1 && in[0] != ' ') && number) number_replace_ = false;
}

Document::PointerState* Document::pointer_state(std::uint32_t id) {
    for (PointerState& ps : pointers_) if (ps.id == id) return &ps;
    for (PointerState& ps : pointers_) if (ps.captured == nullptr && ps.pressed == nullptr && ps.touch_view == nullptr && ps.dispatches == 0) { ps = {}; ps.id = id; return &ps; }
    return nullptr;
}

Element* Document::captured(std::uint32_t id) const noexcept {
    for (const PointerState& ps : pointers_) if (ps.id == id) return ps.captured != nullptr ? ps.captured : ps.pressed != nullptr ? ps.pressed : ps.touch_view;
    return nullptr;
}

platform::CursorShape Document::cursor_shape() const noexcept {
    const Element* active = captured(0);
    const Element* target = active != nullptr ? active : hovered_;
    // the element under a resting pointer was removed: what stands there now decides
    if (target == nullptr && hover_lost_ && !last_pointer_.touch && root_ != nullptr) target = pick(*root_, last_pointer_.x, last_pointer_.y);
    for (const Element* e = target; e != nullptr; e = e->parent()) {
        const std::string& c = e->style().cursor;
        if (!c.empty() && c != "auto") return parse_cursor_shape(c);
    }
    return platform::CursorShape::Arrow;
}

Element* Document::explicit_capture(std::uint32_t id) const noexcept {
    for (const PointerState& ps : pointers_) if (ps.id == id) return ps.captured;
    return nullptr;
}

bool Document::capture_pointer(Element& element, std::uint32_t id) {
    if (element.document() != this || !is_interactive_in_tree(&element)) return false;
    for (Element* p = &element; p != nullptr; p = p->parent())
        if (std::find(forgetting_.begin(), forgetting_.end(), p) != forgetting_.end()) return false;
    PointerState* ps = pointer_state(id);
    if (ps == nullptr) return false;
    Element* previous = ps->captured;
    if (previous == &element) return true;
    ps->captured = &element;
    if (ps->touch_view != nullptr) { touch_scrolls_.erase(ps->touch_view); ps->touch_view = nullptr; }
    if (previous != nullptr && previous->on_pointer_capture_out) previous->on_pointer_capture_out(*previous, id);
    return true;
}

void Document::release_pointer(Element& element, std::uint32_t id) {
    for (PointerState& ps : pointers_) if (ps.id == id) {
        bool lost = false;
        if (ps.captured == &element) { ps.captured = nullptr; lost = true; }
        if (ps.pressed == &element) { ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; ps.focused_on_press = false; ps.field_scrollbar = false; }
        if (lost && element.on_pointer_capture_out) element.on_pointer_capture_out(element, id);
    }
}

// Once per layout: a scroll moves the elements under a pointer that sends no event.
void Document::look_under_pointer() {
    rest_known_ = hovered_ != nullptr && !last_pointer_.touch && !drag_.active() && captured(last_pointer_.pointer_id) == nullptr;
    rests_on_ = rest_known_ ? pick(*root_, last_pointer_.x, last_pointer_.y) : nullptr;
}

void Document::hide_tooltip() {
    tooltip_element_ = nullptr;
    tooltip_visible_ = false;
    tooltip_elapsed_ = 0;
}

void Document::update_tooltip(float dt) {
    const auto owner = [](Element* e) { while (e != nullptr && e->tooltip().empty()) e = e->parent(); return e; };
    Element* target = owner(under_pointer());
    if ((tooltip_suppressed_ && target == owner(hovered_)) || last_pointer_.touch || target == nullptr) { hide_tooltip(); return; }
    for (Element* p = target; p != nullptr; p = p->parent())
        if (!p->placement_visible() || p->style().display == Display::None || p->style().visibility == Visibility::Hidden) { hide_tooltip(); return; }
    if (tooltip_element_ != target) { hide_tooltip(); tooltip_element_ = target; }
    tooltip_elapsed_ += std::max(0.0, static_cast<double>(dt));
    tooltip_visible_ = tooltip_elapsed_ >= static_cast<double>(target->style().tooltip_delay);
}

bool Document::update_controls() {
    bool dirty = false;
    const auto revision = tree_revision_;
    const auto visit = [&](auto&& self, Element& e) -> void {
        update_control_visuals(e);
        if (revision != tree_revision_) return;
        dirty = dirty || e.style_dirty();
        for (std::size_t i = 0; i < e.child_count(); ++i) {
            self(self, *e.child(i));
            if (revision != tree_revision_) return;
        }
    };
    visit(visit, *root_);
    if (dropdown_.popup != nullptr && revision == tree_revision_) update_dropdown_popup(false);
    return dirty || std::exchange(controls_moved_, false) || revision != tree_revision_;
}

void Document::update_virtual_list(Element& e) {
    const auto identity = e.id();
    const auto attached = [&] {
        bool found = false;
        root_->visit([&](const Element& candidate) { if (&candidate == &e && candidate.id() == identity) found = true; });
        return found;
    };
    const float height = std::max(0.0f, e.box().rect.height - e.style().vertical_padding_border());
    const float extent = static_cast<float>(e.item_count_) * e.row_height_;
    if (!std::isfinite(e.box().scroll_y)) e.box().scroll_y = 0;
    // a box that holds the whole extent inside a ScrollView has nothing to scroll: the view windows the rows
    Element* view = enclosing_scroll_view(e);
    const float tolerance = pixel_grid_ > 0 ? 1.0f / pixel_grid_ : 0.5f;
    e.list_follows_ = view != nullptr && height > 0 && height >= extent - tolerance;
    // a pending reveal waits for a box from a layout that saw the current count
    const bool laid_out = !e.layout_dirty() && e.box().content_height == extent;
    const std::size_t reveal = laid_out ? e.list_reveal_ : static_cast<std::size_t>(-1);
    if (laid_out) e.list_reveal_ = static_cast<std::size_t>(-1);
    if (e.list_follows_) {
        e.box().scroll_y = 0;
        if (reveal < e.item_count_) {
            const double offset = rows_top_in_view(e, *view);
            const double view_h = static_cast<double>(viewport_height(*view));
            const double row_top = offset + static_cast<double>(reveal) * static_cast<double>(e.row_height_) - static_cast<double>(view->box().scroll_y);
            const double row_bottom = row_top + static_cast<double>(e.row_height_);
            const double shift = row_top < 0 ? row_top : row_bottom > view_h ? row_bottom - view_h : 0.0;
            const auto revision = tree_revision_;
            if (shift != 0) { scroll_view_by(*view, static_cast<float>(shift)); controls_moved_ = true; }
            if (tree_revision_ != revision && !attached()) return;  // a scroll handler removed the list
        }
    } else {
        if (reveal < e.item_count_) {
            const float row_top = static_cast<float>(reveal) * e.row_height_, before = e.box().scroll_y;
            if (row_top < e.box().scroll_y) e.box().scroll_y = row_top;
            else if (row_top + e.row_height_ > e.box().scroll_y + height) e.box().scroll_y = row_top + e.row_height_ - height;
            if (e.box().scroll_y != before) { e.mark_layout_dirty(); controls_moved_ = true; }
        }
        e.box().scroll_y = std::clamp(e.box().scroll_y, 0.0f, std::max(0.0f, extent - height));
    }
    // the visible span in the list's content coordinates: its own viewport cut by every clipping ancestor up to the panel
    const double own = static_cast<double>(e.box().scroll_y);
    double top = e.list_follows_ ? 0.0 : own, bottom = e.list_follows_ ? static_cast<double>(extent) : own + static_cast<double>(height);
    double origin = static_cast<double>(e.style().padding[0] + e.style().border_width[0]) - own;  // content y 0 in the walked element's box
    double tallest = e.list_follows_ ? static_cast<double>(extent) : static_cast<double>(height);  // the most the rows can show: sizes the pool
    for (const Element* a = &e;;) {
        const ComputedStyle& as = a->style();
        if (as.rotate != 0 || as.scale_x != 1 || as.scale_y != 1) break;  // a transformed ancestor ends the cutting
        origin += static_cast<double>(a->box().rect.y + as.translate_y.resolve(a->box().rect.height));
        const Element* p = a->parent();
        if (p == nullptr) {
            top = std::max(top, -origin);
            bottom = std::min(bottom, static_cast<double>(height_) - origin);
            tallest = std::min(tallest, static_cast<double>(height_));
            break;
        }
        if (!a->has_class("jage-scroller")) origin -= static_cast<double>(p->box().scroll_y);
        const ComputedStyle& ps = p->style();
        if (p->type() == "ScrollView") {
            const double clip = static_cast<double>(ps.padding[0] + ps.border_width[0]), view_h = static_cast<double>(viewport_height(*p));
            top = std::max(top, clip - origin);
            bottom = std::min(bottom, clip + view_h - origin);
            tallest = std::min(tallest, view_h);
        } else if (ps.overflow != Overflow::Visible || p->virtual_list() || p->multiline()) {
            const double clip_h = static_cast<double>(p->box().rect.height - ps.border_width[0] - ps.border_width[2]);
            top = std::max(top, static_cast<double>(ps.border_width[0]) - origin);
            bottom = std::min(bottom, static_cast<double>(ps.border_width[0]) + clip_h - origin);
            tallest = std::min(tallest, clip_h);
        }
        a = p;
    }
    if (bottom <= top && e.child_count() > 0 && !e.list_refresh_) return;  // out of sight: the rows keep their bindings

    // the pool from heights only (scrolling never resizes it); the window moves up at the list's end
    const auto item_total = static_cast<double>(e.item_count_);
    const auto row_height = static_cast<double>(e.row_height_);
    const std::size_t count = tallest <= 0 ? 0 : static_cast<std::size_t>(std::min(item_total, std::ceil(std::max(0.0, tallest) / row_height) + 1.0));
    std::size_t first = static_cast<std::size_t>(std::min(item_total, std::floor(std::max(0.0, top) / row_height)));
    if (first + count > e.item_count_) first = e.item_count_ - count;
    while (e.child_count() > count) {
        const auto revision = tree_revision_;
        (void)e.remove(e.child(e.child_count() - 1));
        if (tree_revision_ != revision + 1 && !attached()) return;
    }
    while (e.child_count() < count) {
        Element& row = e.add(make_element("Label"));
        row.add_class("jage-list__item");
        row.set_picking(true);
    }
    const bool refresh = e.list_refresh_;
    e.list_refresh_ = false;
    for (std::size_t slot = 0; slot < count; ++slot) {
        Element& row = *e.child(slot);
        const std::size_t index = first + (slot + count - first % count) % count;
        const bool bind = refresh || row.row_index_ != index;
        if (row.row_index_ != index) { row.row_index_ = index; row.mark_layout_dirty(); }
        row.set_pseudo(Pseudo::Selected, index == e.selected_index());
        if (bind) {
            const auto items = list_items_.find(&e);
            if (items != list_items_.end() && index < items->second.as_array().size()) {
                const core::json::Value& value = items->second.as_array()[index];
                row.set_text(value.type() == core::json::Type::String ? value.as_string() : value.type() == core::json::Type::Object && value.find("name") != nullptr ? value.find("name")->as_string() : core::json::write(value));
            }
        }
        if (bind && e.on_bind_row) {
            const auto revision = tree_revision_;
            e.on_bind_row(row, index);
            if (revision != tree_revision_ && !attached()) return;
            if (e.child_count() != count || e.child(slot) != &row) { e.refresh_items(); return; }
        }
    }
}

namespace {
bool within(const Element& root, const Element* e) { for (; e != nullptr; e = e->parent()) if (e == &root) return true; return false; }
}  // namespace

Document::Place Document::place_of(const Element& root, const Element& e) {
    Place at{std::string(e.name()), std::string(e.type()), {}};
    for (const Element* p = &e; p != &root && p->parent() != nullptr; p = p->parent()) at.path.push_back(p->index_in_parent());
    std::ranges::reverse(at.path);
    return at;
}

Element* Document::at_place(Element& root, const Place& at) {
    if (!at.name.empty()) { Element* named = root.find(at.name); return named != nullptr && named != &root && named->type() == at.type ? named : nullptr; }
    Element* e = &root;
    for (const std::size_t index : at.path) { if (index >= e->child_count()) return nullptr; e = e->child(index); }
    return e != &root && e->type() == at.type && e->name().empty() ? e : nullptr;
}

void Document::rebuild(Element& parent, const std::function<void(Element&)>& build) {
    struct View { Place at; float x = 0, y = 0; std::size_t selected = 0; };
    Rebuilt kept;
    for (const PointerState& ps : pointers_) {
        const bool pressed = ps.pressed != nullptr && ps.pressed != &parent && within(parent, ps.pressed), captured = ps.captured != nullptr && ps.captured != &parent && within(parent, ps.captured);
        if (!pressed && !captured) continue;
        HeldPress h{ps, {}, {}, pressed && ps.pressed->has_pseudo(Pseudo::Active)};
        // from the root: the press may be settled after the next update, when `parent` is only a name
        if (pressed) h.pressed = place_of(*root_, *ps.pressed); else h.state.pressed = nullptr;
        if (captured) h.captured = place_of(*root_, *ps.captured); else h.state.captured = nullptr;
        kept.presses.push_back(std::move(h));
    }
    if (focused_ != nullptr && focused_ != &parent && within(parent, focused_)) {
        kept.focused = true;
        kept.focus = place_of(*root_, *focused_);
        kept.caret = focused_->caret();
        kept.anchor = focused_->selection_anchor();
        kept.typed = focused_->type() == "TextField" && focused_->text_edited();
        if (kept.typed) kept.text = focused_->text();
    }
    std::vector<View> views;
    parent.visit([&](Element& e) {
        const bool list = e.type() == "ListView";
        if (&e == &parent || (e.type() != "ScrollView" && !list)) return;
        if (e.box().scroll_x != 0 || e.box().scroll_y != 0 || (list && e.selected_index() != 0)) views.push_back({place_of(parent, e), e.box().scroll_x, e.box().scroll_y, e.selected_index()});
    });
    // the old children stay alive until the presses are settled: one that finds no element is cancelled for the one that took it
    rebuilding_ = true;
    Element& host = parent.content_container();
    while (host.child_count() > 0) kept.old.push_back(host.remove(host.child(host.child_count() - 1)));
    rebuilding_ = false;
    build(parent);
    for (const View& v : views) {
        Element* e = at_place(parent, v.at);
        if (e == nullptr) continue;
        e->box().scroll_x = v.x; e->box().scroll_y = v.y;
        e->scroll_held_ = true;
        if (e->type() == "ListView" && v.selected != e->selected_index()) e->set_selected_index(v.selected);
        e->mark_layout_dirty();
    }
    // what stands in a list's row has no element before the list's next update: a named place is settled there
    if (!settle(kept, false)) rebuilt_.push_back(std::move(kept));
}

bool Document::settle(Rebuilt& kept, bool last) {
    bool open = false;
    for (HeldPress& h : kept.presses) {
        PointerState* ps = pointer_state(h.state.id);  // the first slot of the id, as every pointer call finds it
        if (ps == nullptr) continue;
        if (h.state.pressed != nullptr && ps->pressed == nullptr) {
            Element* now = at_place(*root_, h.pressed);
            if (now != nullptr && is_interactive_in_tree(now)) {
                ps->pressed = now;
                if (h.active) now->set_pseudo(Pseudo::Active, true);
                ps->focused_on_press = h.state.focused_on_press; ps->field_scrollbar = h.state.field_scrollbar;
                ps->scroll_step = h.state.scroll_step; ps->scroll_hold = h.state.scroll_hold; ps->scroll_repeats = h.state.scroll_repeats; ps->scroll_horizontal = h.state.scroll_horizontal;
                ps->drag_from_y = h.state.drag_from_y; ps->drag_from_scroll = h.state.drag_from_scroll;
                h.state.pressed = nullptr;
            } else if (!last && !h.pressed.name.empty()) open = true;
            else { Element* gone = std::exchange(h.state.pressed, nullptr); if (gone->on_pointer) gone->on_pointer(*gone, PointerEventRef{"cancel", last_pointer_.x, last_pointer_.y, 0, 0, 0, false, false, false, h.state.id}); }
        }
        if (h.state.captured != nullptr && ps->captured == nullptr) {
            Element* now = at_place(*root_, h.captured);
            if (now != nullptr) { ps->captured = now; h.state.captured = nullptr; }
            else if (!last && !h.captured.name.empty()) open = true;
            else { Element* gone = std::exchange(h.state.captured, nullptr); if (gone->on_pointer_capture_out) gone->on_pointer_capture_out(*gone, h.state.id); }
        }
    }
    if (kept.focused && focused_ == nullptr) {
        Element* e = at_place(*root_, kept.focus);
        if (e != nullptr && e->focusable() && is_interactive_in_tree(e)) {
            const bool prev_suppress = suppress_focus_sound_;
            suppress_focus_sound_ = true;
            move_focus(e);
            suppress_focus_sound_ = prev_suppress;
            if (focused_ == e) { if (kept.typed) resume_text(kept.text, kept.caret, kept.anchor); else e->set_selection(kept.caret, kept.anchor); }
            kept.focused = false;
        }
        else if (!last && !kept.focus.name.empty()) open = true;
    }
    return !open;
}

float Document::list_scroll_offset(const Element& list) const noexcept {
    if (!list.virtual_list()) return 0;
    const Element* view = list.list_follows_ ? enclosing_scroll_view(list) : nullptr;
    if (view == nullptr) return list.box().scroll_y;
    const double extent = static_cast<double>(list.item_count()) * static_cast<double>(list.fixed_row_height());
    const double offset = static_cast<double>(view->box().scroll_y) - rows_top_in_view(list, *view);
    return static_cast<float>(std::clamp(offset, 0.0, std::max(0.0, extent - static_cast<double>(viewport_height(*view)))));
}

bool Document::set_list_scroll_offset(Element& list, float offset) {
    if (!list.virtual_list()) return false;
    if (!std::isfinite(offset)) offset = 0;
    Element* view = list.list_follows_ ? enclosing_scroll_view(list) : nullptr;
    if (view != nullptr) {
        const double target = static_cast<double>(std::max(0.0f, offset)) + rows_top_in_view(list, *view);
        scroll_view_by(*view, static_cast<float>(target - static_cast<double>(view->box().scroll_y)));
        return true;
    }
    const float height = std::max(0.0f, list.box().rect.height - list.style().vertical_padding_border());
    const float extent = static_cast<float>(list.item_count()) * list.fixed_row_height();
    const float clamped = std::clamp(offset, 0.0f, std::max(0.0f, extent - height));
    if (clamped != list.box().scroll_y) { list.box().scroll_y = clamped; list.mark_layout_dirty(); }
    return true;
}

float panel_scale(const PanelScaling& p, float target_width, float target_height, float pixels_per_point) noexcept {
    const float scale = p.scale > 0 ? p.scale : 1.0f;
    if (p.mode == PanelScaleMode::ConstantPhysicalSize) return (pixels_per_point > 0 ? pixels_per_point : 1.0f) * scale;
    if (p.mode != PanelScaleMode::ScaleWithScreenSize || p.reference_width <= 0 || p.reference_height <= 0 || target_width <= 0 || target_height <= 0) return scale;
    const float rw = target_width / p.reference_width, rh = target_height / p.reference_height;
    if (p.match_mode == PanelScreenMatchMode::Shrink) return std::min(rw, rh) * scale;
    if (p.match_mode == PanelScreenMatchMode::Expand) return std::max(rw, rh) * scale;
    return (rw + (rh - rw) * std::clamp(p.match, 0.0f, 1.0f)) * scale;
}

// ---- controls ---------------------------------------------------------

void Document::update_control_visuals(Element& e) {
    if (e.virtual_list()) { update_virtual_list(e); return; }
    if (e.type() == "NumberField") { update_number_field(e); return; }
    if (e.type() == "Slider") {
        const float lo = attr_float(e, "low", 0.0f), hi = attr_float(e, "high", 1.0f);
        const float t = hi > lo ? std::clamp(static_cast<float>((e.value() - static_cast<double>(lo)) / static_cast<double>(hi - lo)), 0.0f, 1.0f) : 0;
        for (const ElementPtr& c : e.children()) {
            if (c->has_class("jage-slider__fill")) { const std::string w = number_text(static_cast<double>(t) * 100) + "%"; if (c->attribute("data-w") != w) { c->set_inline_property("width", w); c->set_attribute("data-w", w); } }
            if (c->has_class("jage-slider__thumb")) { const float px = std::max(0.0f, (e.box().rect.width - 14) * t); const std::string l = number_text(static_cast<double>(px)); if (c->attribute("data-l") != l) { c->set_inline_property("left", l); c->set_attribute("data-l", l); } }
        }
    } else if (e.type() == "Toggle") {
        for (const ElementPtr& c : e.children()) if (c->has_class("jage-toggle__label") && c->text() != e.text()) c->set_text(e.text());
    } else if (e.type() == "InputPrompt") {
        for (const ElementPtr& c : e.children()) if (c->has_class("jage-prompt__label") && c->text() != e.text()) c->set_text(e.text());
    } else if (e.type() == "ProgressBar") {
        const float lo = attr_float(e, "low", 0.0f), hi = attr_float(e, "high", 100.0f);
        const float t = hi > lo ? std::clamp(static_cast<float>((e.value() - static_cast<double>(lo)) / static_cast<double>(hi - lo)), 0.0f, 1.0f) : 0;
        for (const ElementPtr& c : e.children()) if (c->has_class("jage-progress__fill")) { const std::string w = number_text(static_cast<double>(t) * 100) + "%"; if (c->attribute("data-w") != w) { c->set_inline_property("width", w); c->set_attribute("data-w", w); } }
    } else if (e.type() == "ScrollView") {
        update_scroller(e);
    } else if (e.type() == "Dropdown") {
        Element* label = nullptr;
        for (const ElementPtr& c : e.children()) if (c->has_class("jage-dropdown__label")) label = c.get();
        std::string_view rest = attribute_view(e, "choices"), want;
        std::string scratch;
        for (std::size_t index = 0; next_choice(rest, want, scratch) && index != e.selected_index(); ++index) want = {};
        if (label != nullptr && label->text() != want) label->set_text(want);
    }
}


// A ScrollView: the mode lays the content out, a scroller shows while its axis has something to scroll unless hidden and is
// disabled while nothing scrolls, the dragger is the viewport's share at the scroll position (manual 13, "Scroll views")
void Document::update_scroller(Element& e) {
    Element* content = child_with_class(e, "jage-scroll__content");
    Element* vbar = child_with_class(e, "jage-scroller--vertical");
    Element* hbar = child_with_class(e, "jage-scroller--horizontal");
    if (content == nullptr || vbar == nullptr || hbar == nullptr) return;
    const ScrollMode mode = scroll_mode_of(e);
    const std::string_view mode_word = scroll_mode_words()[static_cast<std::size_t>(mode)].name;
    const bool row = mode == ScrollMode::Horizontal, both = mode == ScrollMode::Both;
    if (content->attribute("data-mode") != mode_word) {
        content->set_attribute("data-mode", mode_word);
        for (const char* p : {"position", "left", "top", "flex-direction", "min-width"}) content->remove_inline_property(p);
        if (row || both) { content->set_inline_property("position", "absolute"); content->set_inline_property("left", "0"); content->set_inline_property("top", "0"); }
        if (row) { content->set_inline_property("flex-direction", "row"); content->set_inline_property("min-width", "100%"); }
    }
    const ScrollbarMode want_v = word_of(e, "vertical-scrollbar", scrollbar_words(), ScrollbarMode::Hidden);
    const ScrollbarMode want_h = word_of(e, "horizontal-scrollbar", scrollbar_words(), ScrollbarMode::Hidden);
    const float inner_w = std::max(0.0f, e.box().rect.width - e.style().horizontal_padding_border());
    const float inner_h = std::max(0.0f, e.box().rect.height - e.style().vertical_padding_border());
    const float vbar_w = px_of(vbar->style().width), hbar_h = px_of(hbar->style().height);
    const ScrollRange now = scroll_range(e);
    // overlay scrollers (a theme's --jage-scroller-mode: overlay, macOS style) take no room from the content and show while the
    // view scrolls and for a second after, or while the pointer is over them
    const bool overlay = overlay_scrollers(e);
    // the content as laid out, the viewport as it is with the scrollers about to show (a second pass settles their interplay)
    bool show_v = false, show_h = false;
    float sw = 0, sh = 0;
    for (int pass = 0; pass < 2; ++pass) {
        sw = now.content_w - (inner_w - (show_v && !overlay ? vbar_w : 0.0f));
        sh = now.content_h - (inner_h - (show_h && !overlay ? hbar_h : 0.0f));
        show_v = (mode != ScrollMode::Horizontal && want_v == ScrollbarMode::Always) || (want_v == ScrollbarMode::Auto && sh > 0.001f);
        show_h = (mode != ScrollMode::Vertical && want_h == ScrollbarMode::Always) || (want_h == ScrollbarMode::Auto && sw > 0.001f);
    }
    const auto when = scrolled_at_.find(&e);
    const bool active = overlay && when != scrolled_at_.end() && clock_ - when->second < 1.0;
    for (Element* bar : {vbar, hbar}) if (bar->has_class("jage-scroller--active") != active) { if (active) bar->add_class("jage-scroller--active"); else bar->remove_class("jage-scroller--active"); }
    const std::string state = (overlay ? std::string("o") : std::string()) + (show_v ? "v" : "") + (show_h ? "h" : "") + number_text(static_cast<double>(vbar_w)) + "," + number_text(static_cast<double>(hbar_h));
    if (e.attribute("data-bars") != state) {
        e.set_attribute("data-bars", state);
        const std::string vw = show_v ? number_text(static_cast<double>(vbar_w)) : "0", hh = show_h ? number_text(static_cast<double>(hbar_h)) : "0";
        vbar->set_inline_property("display", show_v ? "flex" : "none");
        hbar->set_inline_property("display", show_h ? "flex" : "none");
        vbar->set_inline_property("bottom", hh);  // the horizontal scroller runs under the vertical one, which ends above it
        hbar->set_inline_property("right", vw);
        if (row || both || overlay) { content->remove_inline_property("margin-right"); content->remove_inline_property("margin-bottom"); }
        else { content->set_inline_property("margin-right", vw); content->set_inline_property("margin-bottom", hh); }
        if (row && !overlay) content->set_inline_property("bottom", hh); else if (row) content->set_inline_property("bottom", "0"); else content->remove_inline_property("bottom");
    }
    if (vbar->enabled() != (sh > 0.001f)) vbar->set_enabled(sh > 0.001f);
    if (hbar->enabled() != (sw > 0.001f)) hbar->set_enabled(sw > 0.001f);
    const ScrollRange r = scroll_range(e);
    // a clamped view stays within its content, an elastic one too once its touch drag has sprung back, an unrestricted one wherever it went
    const TouchScrollMode touch = touch_scroll_of(e);
    if (touch == TouchScrollMode::Clamped || (touch == TouchScrollMode::Elastic && touch_scrolls_.find(&e) == touch_scrolls_.end())) {
        // offsets a rebuild carried over hold until a layout has given the new content its extent
        const bool held = e.scroll_held_ && e.layout_dirty();
        if (!held) e.scroll_held_ = false;
        const float cx = held ? e.box().scroll_x : std::clamp(e.box().scroll_x, 0.0f, r.max_x), cy = held ? e.box().scroll_y : std::clamp(e.box().scroll_y, 0.0f, r.max_y);
        if (cx != e.box().scroll_x || cy != e.box().scroll_y) { e.box().scroll_x = cx; e.box().scroll_y = cy; e.mark_layout_dirty(); }
    }
    for (Element* bar : {vbar, hbar}) {
        if (bar->style().display == Display::None) continue;
        const bool horizontal = bar == hbar;
        Element* tracker = child_with_class(*bar, "jage-scroller__tracker");
        Element* dragger = tracker != nullptr ? child_with_class(*tracker, "jage-scroller__dragger") : nullptr;
        if (dragger == nullptr) continue;
        const ComputedStyle& ts = tracker->style();
        const float track = std::max(0.0f, horizontal ? tracker->box().rect.width - ts.horizontal_padding_border() : tracker->box().rect.height - ts.vertical_padding_border());
        const float view = horizontal ? r.view_w : r.view_h, whole = horizontal ? r.content_w : r.content_h, max = horizontal ? r.max_x : r.max_y;
        const float offset = horizontal ? e.box().scroll_x : e.box().scroll_y;
        // the view's share of the tracker, at least the dragger's own minimum and borders; that minimum when nothing scrolls
        const ComputedStyle& ds = dragger->style();
        const float least = std::max(px_of(horizontal ? ds.min_width : ds.min_height), horizontal ? ds.border_width[1] + ds.border_width[3] : ds.border_width[0] + ds.border_width[2]);
        const Length& longest = horizontal ? ds.max_width : ds.max_height;
        const float most = longest.is_auto() ? track : std::max(least, longest.resolve(track, track));
        const float drag = std::min(most, whole > 0 && view < whole ? std::min(track, std::max(least, track * view / whole)) : (least > 0 ? std::min(track, least) : track));
        const float at = max > 0 ? std::clamp(offset / max, 0.0f, 1.0f) * (track - drag) : 0;
        // the dragger's box is written after the layout as a control visual: no text, no restyle, no relayout
        // rounded as the layout rounds a box: both edges from the tracker's absolute position on the pixel grid
        LayoutBox& db = dragger->box();
        const LayoutBox& tb = tracker->box();
        const float reference = std::max(0.0f, tb.rect.width - ts.horizontal_padding_border());  // percent margins resolve against the width
        const float start = (horizontal ? ts.padding[3] + ts.border_width[3] + ds.margin[3].resolve(reference, 0) : ts.padding[0] + ts.border_width[0] + ds.margin[0].resolve(reference, 0)) + at;
        const double origin = static_cast<double>(horizontal ? tb.world.x : tb.world.y);
        const auto snap = [&](double v) { return pixel_grid_ > 0 ? static_cast<double>(round_to_pixel_grid(v, static_cast<double>(pixel_grid_))) : v; };
        const double lo = snap(origin + static_cast<double>(start)), hi = snap(origin + static_cast<double>(start + drag));
        const float local = static_cast<float>(lo - origin), length = static_cast<float>(hi - lo);
        if (horizontal) { db.rect.x = local; db.rect.width = length; } else { db.rect.y = local; db.rect.height = length; }
        db.world = Rect{tb.world.x + db.rect.x + ds.translate_x.resolve(db.rect.width), tb.world.y + db.rect.y + ds.translate_y.resolve(db.rect.height), db.rect.width, db.rect.height};
    }
}

// A view scrolled now: its overlay scrollers show for a second, and the scroll event goes out.
void Document::scrolled(Element& view) {
    scrolled_at_[&view] = clock_;
    if (const auto g = glides_.find(&view); g != glides_.end()) g->second.state = Glide::State::Still;
    if (on_event) on_event(view, "scroll");
}

void Document::glide_by(Element& view, float d) {
    Glide& g = glides_[&view];
    g.to = std::clamp((g.state == Glide::State::Glides ? g.to : view.box().scroll_y) + d, 0.0f, scroll_range(view).max_y);
    g.state = Glide::State::Glides;
}

// The credits roll until the player scrolls and start anew when they show again; a glide eases to its place.
void Document::glide(Element& view, Glide& g, float dt) {
    constexpr float kPause = 1.5f;
    float& offset = view.box().scroll_y;
    for (const Element* e = &view; e != nullptr; e = e->parent())
        if (e->style().display == Display::None) { offset = 0; g = Glide{}; return; }
    const float speed = style_number(view, "--jage-credits-speed"), before = offset;
    if (g.state == Glide::State::Rolls && (g.shown += dt) > kPause) offset = std::max(offset, std::min(offset + speed * dt, scroll_range(view).max_y));
    if (g.state == Glide::State::Glides) {
        offset += (g.to - offset) * std::min(1.0f, dt * 12);
        if (speed <= 0 || std::fabs(g.to - offset) < 0.5f) { offset = g.to; g.state = Glide::State::Still; }
    }
    if (offset != before) view.mark_layout_dirty();
}

// Scrolls a view by d pixels along an axis inside its content (an arrow, a page, the wheel, the dragger).
void Document::scroll_view_by(Element& view, float d, bool horizontal) {
    const ScrollRange r = scroll_range(view);
    LayoutBox& b = view.box();
    float& offset = horizontal ? b.scroll_x : b.scroll_y;
    const float n = std::clamp(offset + d, 0.0f, horizontal ? r.max_x : r.max_y);
    if (n == offset) return;
    offset = n;
    view.mark_layout_dirty();
    scrolled(view);
}

// A touch moved: past the dead zone the content follows the pointer along the mode's axes, and the speed estimate follows it.
void Document::touch_scroll_move(Element& view, TouchScroll& t, float x, float y) {
    const ScrollMode mode = scroll_mode_of(view);
    const bool free_x = mode != ScrollMode::Vertical, free_y = mode != ScrollMode::Horizontal;
    const float travel_x = free_x ? x - t.start_x : 0.0f, travel_y = free_y ? y - t.start_y : 0.0f;
    if (!t.moving) {
        if (travel_x * travel_x + travel_y * travel_y < kTouchDeadZone * kTouchDeadZone) return;
        t.moving = true;
    }
    const TouchScrollMode touch = touch_scroll_of(view);
    const ScrollRange r = scroll_range(view);
    const auto follow = [&](bool free, float travel, float from, float low, float high, float span) {
        if (!free) return low;
        if (touch == TouchScrollMode::Elastic) return elastic_drag(ElasticAxis{low, high, span}, from, travel);
        return touch == TouchScrollMode::Clamped ? std::clamp(from - travel, low, high) : from - travel;
    };
    LayoutBox& b = view.box();
    const float nx = follow(free_x, travel_x, t.from_x, t.low_x, t.high_x, r.view_w);
    const float ny = follow(free_y, travel_y, t.from_y, t.low_y, t.high_y, r.view_h);
    if (nx != b.scroll_x || ny != b.scroll_y) {
        b.scroll_x = nx;
        b.scroll_y = ny;
        view.mark_layout_dirty();
        scrolled(view);
    }
    const auto elapsed = static_cast<float>(clock_ - t.last_move);
    if (elapsed <= 0) return;
    const float keep = std::exp(-elapsed / kVelocityDecay);
    t.vel_x *= keep;
    t.vel_y *= keep;
    t.vel_x += ((nx - t.sample_x) / elapsed - t.vel_x) * kVelocityPull;
    t.vel_y += ((ny - t.sample_y) / elapsed - t.vel_y) * kVelocityPull;
    t.sample_x = nx;
    t.sample_y = ny;
    t.last_move = clock_;
}

// A released touch scroll: each axis glides on at v r^t (the offset its integral, in closed form), an elastic view's
// content outside its limits springs back to them (manual 13, "Scroll views").
void Document::touch_scroll_animate(Element& view, TouchScroll& t, float dt) {
    const TouchScrollMode touch = touch_scroll_of(view);
    const bool elastic = touch == TouchScrollMode::Elastic, clamped = touch == TouchScrollMode::Clamped;
    const float rate = std::clamp(attr_float(view, "scroll-deceleration-rate", 0.135f), 0.0f, 1.0f);
    const float elasticity = std::max(0.0f, attr_float(view, "elasticity", 0.1f));
    LayoutBox& b = view.box();
    const float was_x = b.scroll_x, was_y = b.scroll_y;
    const auto step = [&](float& o, float& vel, float& spring, float low, float high) {
        if (root_->has_class("jage-reduced-motion")) {
            vel = spring = 0;
            if (elastic || clamped) o = std::clamp(o, low, high);
            return;
        }
        const bool outside = o < low || o > high;
        if (elastic && outside) vel = 0;
        if (vel != 0) {
            if (rate <= 0) vel = 0;
            else if (rate >= 1) o += vel * dt;
            else {
                const float k = std::pow(rate, dt);
                o += vel * (k - 1.0f) / std::log(rate);
                vel *= k;
            }
            if (std::fabs(vel) < kGlideStop) vel = 0;
            if (clamped && (o < low || o > high)) { o = std::clamp(o, low, high); vel = 0; }
            if (elastic && (o < low || o > high)) { vel = 0; spring = (o < low ? low : high) - o; }
            return;
        }
        if (spring == 0) return;
        if (!outside) { spring = 0; return; }
        o = smooth_damp(o, o < low ? low : high, spring, elasticity, dt);
        if (std::fabs(spring) < kSpringStop) spring = 0;
    };
    step(b.scroll_x, t.vel_x, t.spring_x, t.low_x, t.high_x);
    step(b.scroll_y, t.vel_y, t.spring_y, t.low_y, t.high_y);
    if (b.scroll_x != was_x || b.scroll_y != was_y) {
        view.mark_layout_dirty();
        scrolled(view);
    }
}

// A press on a scroller (true when it was one): an arrow steps and repeats while held, the tracker pages
// towards the press, the dragger drags; a disabled scroller takes the press and does nothing
bool Document::scroller_press(Element* hit, const PointerEvent& e) {
    PointerState* state = pointer_state(e.pointer_id);
    if (state == nullptr) return false;
    PointerState& ps = *state;
    struct DispatchScope { unsigned& depth; explicit DispatchScope(unsigned& d) : depth(d) { ++depth; } ~DispatchScope() { --depth; } } scope(ps.dispatches);
    Element* bar = hit;
    while (bar != nullptr && !bar->has_class("jage-scroller")) bar = bar->parent();
    if (bar == nullptr || bar->parent() == nullptr) return false;
    if (!is_enabled_in_tree(bar)) return true;
    Element& view = *bar->parent();
    const bool horizontal = bar->has_class("jage-scroller--horizontal");
    const float step = attr_float(view, "wheel-step", 18.0f);
    const ScrollRange r = scroll_range(view);
    const float page = horizontal ? r.view_w : r.view_h;
    const float at = horizontal ? e.x : e.y;
    ps.pressed = hit;
    ps.scroll_hold = 0;
    ps.scroll_repeats = 0;
    ps.scroll_horizontal = horizontal;
    if (hit->has_class("jage-scroller__low-button")) { ps.scroll_step = -step; scroll_view_by(view, -step, horizontal); }
    else if (hit->has_class("jage-scroller__high-button")) { ps.scroll_step = step; scroll_view_by(view, step, horizontal); }
    else if (hit->has_class("jage-scroller__dragger")) { ps.scroll_step = 0; ps.drag_from_y = at; ps.drag_from_scroll = horizontal ? view.box().scroll_x : view.box().scroll_y; }
    else if (hit->has_class("jage-scroller__tracker")) {
        Element* dragger = child_with_class(*hit, "jage-scroller__dragger");
        const Rect& d = dragger != nullptr ? dragger->box().world : hit->box().world;
        const float mid = dragger != nullptr ? (horizontal ? d.x + d.width / 2 : d.y + d.height / 2) : (horizontal ? d.x : d.y);
        ps.scroll_step = at < mid ? -page : page;
        scroll_view_by(view, ps.scroll_step, horizontal);
    } else { ps.pressed = nullptr; return false; }
    hit->set_pseudo(Pseudo::Active, true);
    return true;
}

bool Document::close_dropdown_popups(Element* subtree) {
    if (!root_) return false;
    std::vector<std::pair<Element*, Element*>> closing;
    for (const ElementPtr& c : root_->children()) {
        if (!c->has_class("jage-dropdown__popup")) continue;
        if (std::find(forgetting_.begin(), forgetting_.end(), c.get()) != forgetting_.end()) continue;
        const std::string owner_id = c->attribute("data-owner");
        Element* owner = nullptr;
        root_->visit([&](Element& el) {
            if (owner == nullptr && std::to_string(el.id()) == owner_id) owner = &el;
        });
        bool drop = owner == nullptr;
        if (!drop) {
            if (subtree != nullptr) {
                for (const Element* q = owner; q != nullptr; q = q->parent())
                    if (q == subtree) { drop = true; break; }
            } else {
                drop = !is_interactive_in_tree(owner);
            }
        }
        if (drop) {
            if (owner == nullptr && subtree != nullptr) {
                subtree->visit([&](Element& el) {
                    if (owner == nullptr && std::to_string(el.id()) == owner_id) owner = &el;
                });
            }
            closing.emplace_back(c.get(), owner);
        }
    }
    if (closing.empty()) return false;
    for (const auto& [popup, owner] : closing) {
        if (dropdown_.popup == popup || dropdown_.owner == owner) dropdown_ = {};
        if (owner != nullptr) owner->set_pseudo(Pseudo::Active, false);
        forget(popup);
        (void)root_->remove(popup);
    }
    return true;
}

bool Document::release_inactive(Element* subtree) {
    const auto inactive = [&](const Element* p) {
        if (p == nullptr) return false;
        if (subtree != nullptr) {
            for (const Element* q = p; q != nullptr; q = q->parent())
                if (q == subtree) return true;
            return false;
        }
        return !is_interactive_in_tree(p);
    };
    bool changed = false;
    if (close_dropdown_popups(subtree)) changed = true;
    if (inactive(number_field_) || inactive(number_popup_)) { (void)number_finish(false, false); changed = true; }
    if (subtree == nullptr && hovered_ != nullptr && !is_visible_in_tree(hovered_)) { set_hovered(nullptr); changed = true; }
    if (subtree == nullptr && tooltip_element_ != nullptr && !is_visible_in_tree(tooltip_element_)) { hide_tooltip(); changed = true; }
    struct PointerNote { Element* el; std::uint64_t id; std::uint32_t pid; };
    std::vector<PointerNote> cancelled;
    std::vector<PointerNote> lost_captures;
    for (PointerState& ps : pointers_) {
        Element* cancel_target = nullptr;
        if (inactive(ps.captured)) {
            cancel_target = ps.captured;
            lost_captures.push_back({ps.captured, ps.captured->id(), ps.id});
            ps.captured = nullptr;
            changed = true;
        }
        if (inactive(ps.pressed)) {
            if (cancel_target == nullptr) cancel_target = ps.pressed;
            ps.pressed->set_pseudo(Pseudo::Active, false);
            ps.pressed = nullptr;
            ps.focused_on_press = false;
            ps.field_scrollbar = false;
            changed = true;
        }
        if (inactive(ps.touch_view)) { touch_scrolls_.erase(ps.touch_view); ps.touch_view = nullptr; changed = true; }
        if (cancel_target != nullptr) cancelled.push_back({cancel_target, cancel_target->id(), ps.id});
    }
    const bool blur_needed = inactive(focused_);
    if (blur_needed) changed = true;
    const auto revision = tree_revision_;
    for (const PointerNote& cn : cancelled) {
        if (still_in_tree(cn.el, cn.id, revision)) {
            PointerEventRef ev{"cancel", last_pointer_.x, last_pointer_.y, 0, 0, 0, false, false, false, cn.pid};
            (void)dispatch_pointer(cn.el, ev);
        }
    }
    for (const PointerNote& lc : lost_captures) {
        if (still_in_tree(lc.el, lc.id, revision) && lc.el->on_pointer_capture_out)
            lc.el->on_pointer_capture_out(*lc.el, lc.pid);
    }
    if (blur_needed && inactive(focused_)) focus(nullptr);
    if (changed) inactive_released_ = true;
    return changed;
}

void Document::forget(Element* e, bool destroying) {
    ++tree_revision_;
    if (e != nullptr) e->visit([&](Element& el) {
        if (el.type() == "InputGlyph" && el.glyph_slot_ != 0) release_glyph(el);
        if (!localized_assets_.empty()) {
            for (LocalizedAssetKind kind : {LocalizedAssetKind::Font, LocalizedAssetKind::Sprite, LocalizedAssetKind::Audio, LocalizedAssetKind::Video}) {
                release_localized_asset(&el, kind, false, !destroying);
            }
        }
        // a removed element's running transitions end at their targets and stop counting toward has_active_transitions
        active_transitions_ -= static_cast<int>(el.transitions.size());
        for (Element::Transitioning& run : el.transitions) el.transitions_spare_.push_back(std::move(run));
        el.transitions.clear();
        el.blended_on_ = false;
    });
    forgetting_.push_back(e);
    struct ForgetGuard { std::vector<Element*>& stack; ~ForgetGuard() { stack.pop_back(); } } guard{forgetting_};
    auto inside = [&](Element* p) { for (; p != nullptr; p = p->parent()) if (p == e) return true; return false; };
    drag_.forget(e);
    if (inside(const_cast<Element*>(menu_.layer()))) { if (destroying) menu_.dropped(); else menu_.close(); }
    if (number_field_ != nullptr && (inside(number_field_) || inside(number_popup_))) (void)number_finish(false, false);
    if (inside(text_click_element_)) { text_click_element_ = nullptr; text_click_count_ = 0; }
    if (inside(dropdown_.popup) || inside(dropdown_.owner)) dropdown_ = {};
    if (!destroying && e != root_.get() && (e == nullptr || !e->has_class("jage-dropdown__popup"))) (void)close_dropdown_popups(e);
    // the hovered element leaving is a hover change: the chain up to the root loses :hover, the next pointer move sets the new one
    if (inside(hovered_)) { Element* chain = hovered_; hovered_ = nullptr; hover_lost_ = true; for (Element* p = chain; p != nullptr; p = p->parent()) p->set_pseudo(Pseudo::Hover, false); }
    if (destroying && inside(text_pending_)) text_pending_ = nullptr;
    if (inside(focused_)) focus(nullptr);
    if (inside(tooltip_element_)) hide_tooltip();
    if (inside(rests_on_)) rests_on_ = nullptr;
    struct LostCapture { Element* el; std::uint64_t id; std::uint32_t pid; };
    std::vector<LostCapture> lost_captures, lost_presses;
    for (PointerState& ps : pointers_) {
        if (inside(ps.captured)) { lost_captures.push_back({ps.captured, ps.captured->id(), ps.id}); ps.captured = nullptr; }
        if (inside(ps.pressed)) {
            // the one that took the press hears that it ends, unless its own handler removes it or a rebuild carries the press on
            if (ps.pressed->on_pointer && ps.dispatches == 0) lost_presses.push_back({ps.pressed, ps.pressed->id(), ps.id});
            ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; ps.focused_on_press = false; ps.field_scrollbar = false;
        }
        if (inside(ps.touch_view)) ps.touch_view = nullptr;
    }
    if (rebuilding_) { lost_captures.clear(); lost_presses.clear(); }
    if (!destroying && (!lost_captures.empty() || !lost_presses.empty())) {
        const auto revision = tree_revision_;
        const auto alive = [&](const LostCapture& lost) {
            bool found = revision == tree_revision_;
            if (!found && e != nullptr) e->visit([&](const Element& cand) { if (&cand == lost.el && cand.id() == lost.id) found = true; });
            return found;
        };
        for (const LostCapture& lc : lost_captures) if (alive(lc) && lc.el->on_pointer_capture_out) lc.el->on_pointer_capture_out(*lc.el, lc.pid);
        for (const LostCapture& lp : lost_presses) if (alive(lp) && lp.el->on_pointer) lp.el->on_pointer(*lp.el, PointerEventRef{"cancel", last_pointer_.x, last_pointer_.y, 0, 0, 0, false, false, false, lp.pid});
        for (PointerState& ps : pointers_) {
            if (inside(ps.captured)) ps.captured = nullptr;
            if (inside(ps.pressed)) { ps.pressed->set_pseudo(Pseudo::Active, false); ps.pressed = nullptr; ps.focused_on_press = false; ps.field_scrollbar = false; }
            if (inside(ps.touch_view)) ps.touch_view = nullptr;
        }
    }
    for (auto it = list_items_.begin(); it != list_items_.end();) it = inside(it->first) ? list_items_.erase(it) : std::next(it);
    for (auto it = scrolled_at_.begin(); it != scrolled_at_.end();) it = inside(it->first) ? scrolled_at_.erase(it) : std::next(it);
    for (auto it = touch_scrolls_.begin(); it != touch_scrolls_.end();) it = inside(it->first) ? touch_scrolls_.erase(it) : std::next(it);
    for (auto it = glides_.begin(); it != glides_.end();) it = inside(it->first) ? glides_.erase(it) : std::next(it);
}

void Document::text_range(const Element& field, const TextHit& hit, int clicks, std::size_t& lo, std::size_t& hi) {
    std::vector<char32_t> cps;
    text::utf8_decode(field.text(), cps);
    const std::size_t n = cps.size();
    lo = 0;
    hi = n;
    if (field.password() || n == 0) return;
    if (clicks >= 3) {
        if (!field.multiline()) return;
        if (field.wraps_text() && (hit.start != 0 || hit.end != 0)) { lo = hit.start; hi = hit.end; return; }
        lo = hi = std::min(hit.caret, n);
        while (lo > 0 && cps[lo - 1] != U'\n') --lo;
        while (hi < n && cps[hi] != U'\n') ++hi;
        return;
    }
    auto kind = [](char32_t cp) -> int {
        if (cp == U'\n' || cp == U'\r') return 0;
        if (cp == U' ' || cp == U'\t' || cp == 0xA0u || cp == 0x3000u) return 1;
        if ((cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') || cp == U'_' || cp >= 0x80u) return 2;
        return 3;
    };
    const std::size_t caret = hit.caret - (hit.upstream() && hit.caret > 0 ? 1u : 0u);
    std::size_t at = std::min(caret, n - 1);
    if (caret < n && kind(cps[caret]) == 2) at = caret;
    else if (caret > 0 && kind(cps[caret - 1]) == 2) at = caret - 1;
    else if (caret < n && kind(cps[caret]) != 0) at = caret;
    else if (caret > 0 && kind(cps[caret - 1]) != 0) at = caret - 1;
    const int k = kind(cps[at]);
    lo = at; while (lo > 0 && kind(cps[lo - 1]) == k) --lo;
    hi = at + 1; while (hi < n && kind(cps[hi]) == k) ++hi;
}

const TextBlock* Document::wrapped_block(const Element& field) const {
    if (!field.wraps_text() || !measure_) return nullptr;
    const float width = text_wrap_width(field);
    const TextBlock* block = nullptr;
    measure_({&field, width, 0, true, false, &block});
    return block && !block->lines.empty() ? block : nullptr;
}

Document::TextHit Document::text_caret_at(const Element& target, Point local) const {
    const ComputedStyle& style = target.style();
    const float cw = std::max(0.001f, style.font_size * 0.6f);
    const float lh = style.line_height > 0 ? style.line_height : style.font_size * 1.25f;
    const float px = local.x - style.padding[3] - style.border_width[3] + target.box().scroll_x;
    const float py = local.y - style.padding[0] - style.border_width[0] + target.box().scroll_y;
    if (const TextBlock* b = wrapped_block(target)) {
        // the painter aligns the block in the box, whatever width it wrapped at
        const float spare = std::max(0.0f, target.box().rect.width - style.horizontal_padding_border()) - text_wrap_width(target);
        const float x = px - spare * align_share(style.text_align, style.direction, *b);
        const auto past = std::upper_bound(b->lines.begin(), b->lines.end(), py, [](float y, const TextLine& l) { return y < l.y; });
        const auto row = past == b->lines.begin() ? 0u : static_cast<std::size_t>(past - b->lines.begin() - 1);
        const TextLine& l = b->lines[row];
        const int unit = py >= l.y + l.height ? l.end_unit : b->unit_at(x, row);
        return {static_cast<std::size_t>(unit), static_cast<std::size_t>(l.first_unit), static_cast<std::size_t>(l.end_unit), l.soft_break};
    }
    std::size_t line = target.multiline() && lh > 0 ? static_cast<std::size_t>(std::max(0.0f, py / lh)) : 0;
    std::size_t column = static_cast<std::size_t>(std::max(0.0f, px / cw + 0.5f)), caret = 0;
    const int located = caret_locator_ ? caret_locator_(target, px, line) : -1;
    if (located >= 0) {
        const std::size_t real = target.real_unit(static_cast<std::size_t>(located));
        return {target.password() ? target.mask_run().snap(real) : real};
    }
    for (char c : target.masked() ? target.display_text() : target.text()) {
        if ((static_cast<unsigned char>(c) & 0xC0) == 0x80) continue;
        if (line == 0 && (column == 0 || c == '\n')) break;
        if (c == '\n') --line;
        else if (line == 0) --column;
        ++caret;
    }
    const std::size_t real = target.real_unit(caret);
    return {target.password() ? target.mask_run().snap(real) : real};
}

namespace {
bool dropdown_matches(std::string_view choice, std::string_view filter) {
    if (filter.empty()) return true;
    auto lower = [](unsigned char c) -> unsigned char { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c; };
    std::size_t pos = 0;
    while (pos < filter.size()) {
        while (pos < filter.size() && filter[pos] == ' ') ++pos;
        const std::size_t end = filter.find(' ', pos);
        const std::string_view tok = filter.substr(pos, end == std::string_view::npos ? filter.size() - pos : end - pos);
        if (!tok.empty()) {
            bool found = false;
            for (std::size_t i = 0; i + tok.size() <= choice.size() && !found; ++i) {
                bool ok = true;
                for (std::size_t j = 0; j < tok.size(); ++j)
                    if (lower(static_cast<unsigned char>(choice[i + j])) != lower(static_cast<unsigned char>(tok[j]))) { ok = false; break; }
                if (ok) found = true;
            }
            if (!found) return false;
        }
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return true;
}
struct ExprParser {
    std::string_view s;
    std::size_t i = 0;
    int depth = 0;
    void skip() noexcept { while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i; }
    bool atom(double& out) noexcept {
        skip();
        if (i >= s.size() || ++depth > 64) return false;
        if (s[i] == '-' || s[i] == '+') {
            const bool negate = s[i++] == '-';
            if (!atom(out)) return false;
            if (negate) out = -out;
            return true;
        }
        if (s[i] == '(') {
            ++i;
            if (!sum(out)) return false;
            skip();
            if (i >= s.size() || s[i] != ')') return false;
            ++i;
            return true;
        }
        const std::size_t from = i;
        const auto exponent = [&] { return s[i - 1] == 'e' || s[i - 1] == 'E'; };
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' ||
               (i > from && (s[i] == 'e' || s[i] == 'E')) ||
               (i > from && (s[i] == '+' || s[i] == '-') && exponent()))) ++i;
        return i > from && core::json::read_number(s.substr(from, i - from), out);
    }
    bool product_tail(double& out) noexcept {
        for (;;) {
            skip();
            if (i >= s.size() || (s[i] != '*' && s[i] != '/')) return true;
            const char op = s[i++];
            double r = 0;
            if (!atom(r)) return false;
            out = op == '*' ? out * r : out / r;
        }
    }
    bool product(double& out) noexcept { return atom(out) && product_tail(out); }
    bool sum_tail(double& out) noexcept {
        for (;;) {
            skip();
            if (i >= s.size() || (s[i] != '+' && s[i] != '-')) return true;
            const char op = s[i++];
            double r = 0;
            if (!product(r)) return false;
            out = op == '+' ? out + r : out - r;
        }
    }
    bool sum(double& out) noexcept { return product(out) && sum_tail(out); }
};
}  // namespace

bool eval_number_expression(std::string_view expr, double& out) noexcept {
    ExprParser p{expr};
    p.skip();
    if (p.i >= expr.size()) return false;
    double v = 0;
    if (core::json::read_number(expr, v) && std::isfinite(v)) { out = v; return true; }
    if (!p.sum(v)) return false;
    p.skip();
    if (p.i != expr.size() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool eval_number_expression(std::string_view expr, double base, double& out) noexcept {
    ExprParser p{expr};
    p.skip();
    if (p.i >= expr.size()) return false;
    const char lead = expr[p.i];
    if (p.i + 1 < expr.size() && expr[p.i + 1] == '=' && (lead == '+' || lead == '-' || lead == '*' || lead == '/')) {
        p.i += 2;
        double rhs = 0;
        if (!p.sum(rhs)) return false;
        p.skip();
        if (p.i != expr.size()) return false;
        const double v = lead == '+' ? base + rhs : lead == '-' ? base - rhs : lead == '*' ? base * rhs : base / rhs;
        if (!std::isfinite(v)) return false;
        out = v;
        return true;
    }
    if (lead == '+') {
        double v = base;
        if (!p.sum_tail(v)) return false;
        p.skip();
        if (p.i != expr.size() || !std::isfinite(v)) return false;
        out = v;
        return true;
    }
    if (lead == '*' || lead == '/') {
        double v = base;
        if (!p.product_tail(v) || !p.sum_tail(v)) return false;
        p.skip();
        if (p.i != expr.size() || !std::isfinite(v)) return false;
        out = v;
        return true;
    }
    return eval_number_expression(expr, out);
}

void Document::dropdown_sync_active() {
    if (dropdown_.list == nullptr) return;
    Element& content = dropdown_.list->content_container();
    const std::size_t active_choice = dropdown_.active < dropdown_.visible.size() ? dropdown_.visible[dropdown_.active] : static_cast<std::size_t>(-1);
    for (std::size_t i = 0; i < content.child_count(); ++i) {
        Element* item = content.child(i);
        const bool on = i == active_choice;
        if (item->has_class("jage-dropdown__item--active") != on) {
            if (on) item->add_class("jage-dropdown__item--active");
            else item->remove_class("jage-dropdown__item--active");
        }
        item->set_pseudo(Pseudo::Selected, on);
    }
}

void Document::dropdown_apply_filter() {
    if (dropdown_.popup == nullptr || dropdown_.list == nullptr) return;
    const std::size_t prev_choice = dropdown_.active < dropdown_.visible.size() ? dropdown_.visible[dropdown_.active] : static_cast<std::size_t>(-1);
    dropdown_.visible.clear();
    Element& content = dropdown_.list->content_container();
    for (std::size_t i = 0; i < dropdown_.choices.size() && i < content.child_count(); ++i) {
        const bool match = dropdown_matches(dropdown_.choices[i], dropdown_.filter) || name_rank(dropdown_.choices[i], dropdown_.filter) > 0;
        Element* item = content.child(i);
        if (match) {
            dropdown_.visible.push_back(i);
            item->remove_inline_property("display");
        } else {
            item->set_inline_property("display", "none");
        }
    }
    if (dropdown_.filter_field != nullptr) {
        dropdown_.filter_field->set_caret(text_units(dropdown_.filter));
        const bool show_filter = !dropdown_.filter.empty() || dropdown_.choices.size() >= 8;
        if (show_filter) dropdown_.filter_field->remove_inline_property("display");
        else dropdown_.filter_field->set_inline_property("display", "none");
        if (dropdown_.filter.empty()) {
            dropdown_.filter_field->set_text(dropdown_.owner->attribute("filter-text", kFilterText));
            dropdown_.filter_field->add_class("jage-dropdown__filter--empty");
        } else {
            dropdown_.filter_field->set_text(dropdown_.filter);
            dropdown_.filter_field->remove_class("jage-dropdown__filter--empty");
        }
    }
    if (dropdown_.empty_label != nullptr) {
        if (dropdown_.visible.empty()) dropdown_.empty_label->remove_inline_property("display");
        else dropdown_.empty_label->set_inline_property("display", "none");
    }
    const auto prev = std::ranges::find(dropdown_.visible, prev_choice);
    dropdown_.chosen = dropdown_.chosen && prev != dropdown_.visible.end();
    dropdown_.active = 0;
    // the typed text decides, but not over a row chosen with the arrow keys
    if (prev != dropdown_.visible.end() && (dropdown_.chosen || dropdown_.filter.empty())) dropdown_.active = static_cast<std::size_t>(prev - dropdown_.visible.begin());
    else for (std::size_t v = 0, best = 0; v < dropdown_.visible.size(); ++v)
        if (const auto rank = static_cast<std::size_t>(name_rank(dropdown_.choices[dropdown_.visible[v]], dropdown_.filter)); rank > best) { best = rank; dropdown_.active = v; }
    dropdown_sync_active();
    dropdown_.list->box().scroll_y = 0;
    dropdown_.list->mark_layout_dirty();
    dropdown_.popup->mark_layout_dirty();
    dropdown_.scroll_pending = true;
    update_dropdown_popup(false);
}

void Document::dropdown_select_index(Element& dd, std::size_t choice_index) {
    dd.set_selected_index(choice_index);
    dropdown_toggle(dd, false);
    const std::uint64_t id = dd.id(), changed_at = tree_revision_;
    (void)trigger_sound(dd, UiSoundEvent::Confirm);
    change(dd);
    if (!still_in_tree(&dd, id, changed_at)) return;
    if (dd.on_click) dd.on_click(dd);
    if (on_event && still_in_tree(&dd, id, changed_at)) on_event(dd, "click");
}

void Document::dropdown_key_down(const KeyEvent& e) {
    if (!has_open_dropdown()) return;
    key_taken_ = true;
    Element* dd = dropdown_.owner;
    Element& field = *dropdown_.filter_field;
    switch (e.key) {
        case Key::A:
            if ((e.ctrl || e.super) && !e.alt && !dropdown_.filter.empty()) {
                field.set_selection(text_units(dropdown_.filter), 0);
                field.mark_paint_dirty();
            }
            return;
        case Key::Escape:
            (void)trigger_sound(*dd, UiSoundEvent::Cancel);
            dropdown_toggle(*dd, false);
            return;
        case Key::Tab:
            dropdown_toggle(*dd, false);
            return;
        case Key::Enter: case Key::Space:
            if (e.key == Key::Space && !dropdown_.filter.empty()) return;  // a letter: its text event brings it
            if (!dropdown_.visible.empty() && dropdown_.active < dropdown_.visible.size())
                dropdown_select_index(*dd, dropdown_.visible[dropdown_.active]);
            else
                dropdown_toggle(*dd, false);
            return;
        case Key::Up:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = dropdown_.active > 0 ? dropdown_.active - 1 : dropdown_.visible.size() - 1;
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::Down:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = (dropdown_.active + 1) % dropdown_.visible.size();
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::Home:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = 0;
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::End:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = dropdown_.visible.size() - 1;
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::PageUp:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = dropdown_.active > 8 ? dropdown_.active - 8 : 0;
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::PageDown:
            if (!dropdown_.visible.empty()) {
                dropdown_.active = std::min(dropdown_.visible.size() - 1, dropdown_.active + 8);
                dropdown_sync_active();
                dropdown_.chosen = dropdown_.scroll_pending = true;
            }
            return;
        case Key::Backspace: case Key::Delete:
            if (field.caret() != field.selection_anchor() || (e.key == Key::Backspace && (e.ctrl || e.super))) {
                if (!dropdown_.filter.empty()) { dropdown_.filter.clear(); dropdown_apply_filter(); }
            } else if (e.key == Key::Backspace && !dropdown_.filter.empty()) {
                while (!dropdown_.filter.empty() && (static_cast<unsigned char>(dropdown_.filter.back()) & 0xC0) == 0x80) dropdown_.filter.pop_back();
                if (!dropdown_.filter.empty()) dropdown_.filter.pop_back();
                dropdown_apply_filter();
            }
            return;
        default:
            return;
    }
}

void Document::update_dropdown_popup(bool initial) {
    if (dropdown_.popup == nullptr || dropdown_.owner == nullptr || dropdown_.list == nullptr) return;
    constexpr float kMargin = 4.0f;
    constexpr float kMaxPopupHeight = 280.0f;
    const float doc_w = width_ > 0 ? width_ : root_->box().world.width;
    const float doc_h = height_ > 0 ? height_ : root_->box().world.height;
    const Rect w = dropdown_.owner->box().world;
    float pw = std::max(w.width, attr_float(*dropdown_.owner, "popup-width", 0.0f));
    if (pw <= 0.0f) pw = 140.0f;
    if (doc_w > kMargin * 2.0f) pw = std::min(pw, doc_w - kMargin * 2.0f);
    float left = w.x;
    if (doc_w > 0.0f && left + pw > doc_w - kMargin) {
        left = w.x + w.width - pw;
        left = std::clamp(left, kMargin, std::max(kMargin, doc_w - pw - kMargin));
    }
    if (doc_w > 0.0f && left < kMargin) left = kMargin;
    const float clamped_y = doc_h > 0.0f ? std::clamp(w.y, kMargin, std::max(kMargin, doc_h - kMargin)) : w.y;
    const float clamped_bot = doc_h > 0.0f ? std::clamp(w.y + w.height, kMargin, std::max(kMargin, doc_h - kMargin)) : (w.y + w.height);
    const float space_below = doc_h > 0.0f ? std::max(0.0f, doc_h - clamped_bot - kMargin) : kMaxPopupHeight;
    const float space_above = doc_h > 0.0f ? std::max(0.0f, clamped_y - kMargin) : kMaxPopupHeight;
    const bool filter_shown = !dropdown_.filter.empty() || dropdown_.choices.size() >= 8;
    const float est_h = (filter_shown ? 28.0f : 0.0f) + static_cast<float>(std::max<std::size_t>(1, dropdown_.visible.size())) * 24.0f + 12.0f;
    const float measured_h = dropdown_.popup->box().world.height;
    if (!dropdown_.side_locked) {
        dropdown_.flipped_up = doc_h > 0.0f && std::min(est_h, kMaxPopupHeight) > space_below && space_above > space_below;
        dropdown_.side_locked = true;
    } else if (!initial && !dropdown_.flipped_up && doc_h > 0.0f && measured_h > 1.0f && clamped_bot + measured_h > doc_h - kMargin && space_above > space_below) {
        dropdown_.flipped_up = true;
    }
    const float avail_h = dropdown_.flipped_up ? space_above : space_below;
    const float max_popup_h = doc_h > 0.0f ? std::min(kMaxPopupHeight, std::max(36.0f, avail_h)) : kMaxPopupHeight;
    const float pad_v = dropdown_.popup->style().vertical_padding_border();
    float filter_h = 0.0f;
    if (filter_shown) {
        float fh = 26.0f;
        if (dropdown_.filter_field != nullptr && dropdown_.filter_field->box().world.height > 0.0f) {
            const ComputedStyle& fs = dropdown_.filter_field->style();
            fh = dropdown_.filter_field->box().world.height + fs.margin[0].resolve(pw, 0) + fs.margin[2].resolve(pw, 0);
        }
        filter_h = std::max(24.0f, fh);
    }
    float row_h = 0.0f;
    if (!initial && !dropdown_.visible.empty()) {
        Element& content = dropdown_.list->content_container();
        const std::size_t first = dropdown_.visible[0];
        if (first < content.child_count() && content.child(first)->box().rect.height > 1.0f)
            row_h = content.child(first)->box().rect.height;
    }
    float max_list_h = std::max(22.0f, max_popup_h - (pad_v > 0.0f ? pad_v : 8.0f) - filter_h);
    if (row_h > 1.0f) {
        const float fit = std::floor(max_list_h / row_h) * row_h;
        if (fit >= row_h) max_list_h = fit;
        dropdown_.list->set_attribute("wheel-step", number_text(static_cast<double>(row_h * 2.0f)));
        dropdown_.list->set_attribute("data-row-snap", number_text(static_cast<double>(row_h)));
    }
    const float ph = !initial && measured_h > 1.0f ? std::min(measured_h, max_popup_h) : std::min(est_h, max_popup_h);
    float top = dropdown_.flipped_up ? (clamped_y - ph) : clamped_bot;
    if (doc_h > 0.0f) top = std::clamp(top, kMargin, std::max(kMargin, doc_h - kMargin - ph));
    auto set_prop = [&](Element& el, const char* key, const char* attr, const std::string& val) {
        if (el.attribute(attr) == val) return;
        el.set_attribute(attr, val);
        el.set_inline_property(key, val);
        controls_moved_ = true;
    };
    set_prop(*dropdown_.popup, "left", "data-dd-l", number_text(static_cast<double>(left)));
    set_prop(*dropdown_.popup, "top", "data-dd-t", number_text(static_cast<double>(top)));
    set_prop(*dropdown_.popup, "width", "data-dd-w", number_text(static_cast<double>(pw)));
    set_prop(*dropdown_.popup, "max-height", "data-dd-mh", number_text(static_cast<double>(max_popup_h)));
    set_prop(*dropdown_.list, "max-height", "data-dd-lmh", number_text(static_cast<double>(max_list_h)));
    // a list whose rows changed has their new boxes after the layout only
    if (dropdown_.scroll_pending && !initial && !dropdown_.list->layout_dirty() && dropdown_.list->box().rect.height > 0.0f) {
        dropdown_.scroll_pending = false;
        if (dropdown_.active < dropdown_.visible.size()) {
            const std::size_t choice = dropdown_.visible[dropdown_.active];
            Element& content = dropdown_.list->content_container();
            if (choice < content.child_count()) {
                const Rect ir = content.child(choice)->box().rect;
                const ScrollRange r = scroll_range(*dropdown_.list);
                if (r.view_h > 0.0f && r.max_y > 0.0f) {
                    float sy = dropdown_.list->box().scroll_y;
                    if (ir.y < sy) sy = ir.y;
                    else if (ir.y + ir.height > sy + r.view_h) sy = ir.y + ir.height - r.view_h;
                    sy = std::clamp(sy, 0.0f, r.max_y);
                    if (std::fabs(sy - dropdown_.list->box().scroll_y) > 0.5f) {
                        dropdown_.list->box().scroll_y = sy;
                        dropdown_.list->mark_layout_dirty();
                        controls_moved_ = true;
                    }
                }
            }
        }
    }
}

void Document::dropdown_toggle(Element& e, bool open) {
    e.set_pseudo(Pseudo::Active, open);
    Element* popup = nullptr;
    const std::string owner = std::to_string(e.id());
    for (const ElementPtr& c : root_->children()) if (c->has_class("jage-dropdown__popup") && c->attribute("data-owner") == owner) popup = c.get();
    if (!open) {
        if (dropdown_.owner == &e || dropdown_.popup == popup) dropdown_ = {};
        if (popup != nullptr) { forget(popup); (void)root_->remove(popup); }
        return;
    }
    if (popup != nullptr) return;
    if (dropdown_.owner != nullptr && dropdown_.owner != &e) dropdown_toggle(*dropdown_.owner, false);
    Element& p = root_->add(make_element("VisualElement"));
    p.add_class("jage-dropdown__popup");
    p.set_attribute("data-owner", owner);
    p.set_inline_property("right", "auto");
    Element& filter_el = p.add(make_element("Label"));
    filter_el.add_class("jage-dropdown__filter");
    filter_el.set_picking(true);
    Element& list = p.add(make_element("ScrollView"));
    list.add_class("jage-dropdown__list");
    list.set_attribute("mode", "vertical");
    list.set_attribute("vertical-scrollbar", "auto");
    list.set_attribute("horizontal-scrollbar", "hidden");
    std::vector<std::string> choices;
    std::string scratch;
    std::string_view rest = attribute_view(e, "choices");
    for (std::string_view text; next_choice(rest, text, scratch);) {
        Element& item = list.add(make_element("Label"));
        item.add_class("jage-list__item");
        item.add_class("jage-dropdown__item");
        item.set_picking(true);
        item.set_attribute("data-index", std::to_string(choices.size()));
        item.set_text(text);
        choices.emplace_back(text);
    }
    Element& empty_el = p.add(make_element("Label"));
    empty_el.add_class("jage-dropdown__empty");
    empty_el.set_text(e.attribute("empty-text", "No matching items"));
    empty_el.set_inline_property("display", "none");
    dropdown_ = {};
    dropdown_.owner = &e;
    dropdown_.popup = &p;
    dropdown_.filter_field = &filter_el;
    dropdown_.list = &list;
    dropdown_.empty_label = &empty_el;
    dropdown_.choices = std::move(choices);
    dropdown_.visible.reserve(dropdown_.choices.size());
    for (std::size_t i = 0; i < dropdown_.choices.size(); ++i) dropdown_.visible.push_back(i);
    dropdown_.active = dropdown_.visible.empty() ? 0 : std::min(e.selected_index(), dropdown_.visible.size() - 1);
    dropdown_.scroll_pending = true;
    const bool show_filter = dropdown_.choices.size() >= 8;
    if (show_filter) {
        filter_el.set_text(e.attribute("filter-text", kFilterText));
        filter_el.add_class("jage-dropdown__filter--empty");
    } else {
        filter_el.set_inline_property("display", "none");
    }
    dropdown_sync_active();
    update_dropdown_popup(true);
    if (on_event) on_event(e, "open");
}

void Document::ensure_list_items(Element& e, const core::json::Value& items) {
    const core::json::Array& arr = items.as_array();
    if (e.virtual_list()) {
        if (e.configure_list(arr.size(), e.fixed_row_height())) list_items_[&e] = items;
        return;
    }
    while (e.child_count() > arr.size()) { Element* last = e.child(e.child_count() - 1); forget(last); (void)e.remove(last); }
    for (std::size_t i = 0; i < arr.size(); ++i) {
        Element* item = e.child(i);
        if (item == nullptr) { item = &e.add(make_element("Label")); item->add_class("jage-list__item"); item->set_picking(true); }
        const core::json::Value& v = arr[i];
        const std::string text = v.type() == core::json::Type::String ? v.as_string() : v.type() == core::json::Type::Object && v.find("name") != nullptr ? v.find("name")->as_string() : core::json::write(v);
        if (item->text() != text) item->set_text(text);
        item->set_pseudo(Pseudo::Selected, i == e.selected_index());
    }
}

// ---- bindings ---------------------------------------------------------

void Document::apply_binding_to_element(Element& e, const core::json::Value& v) {
    const std::string_view type = e.type();
    if (type == "Label" || type == "Button") { const std::string t = v.type() == core::json::Type::String ? v.as_string() : v.type() == core::json::Type::Int ? exact_number_text(v) : v.type() == core::json::Type::Double ? number_text(v.as_double()) : v.type() == core::json::Type::Bool ? (v.as_bool() ? "true" : "false") : core::json::write(v); if (e.text() != t) e.set_text(t); }
    else if (type == "TextField") { const std::string t = v.type() == core::json::Type::String ? v.as_string() : exact_number_text(v); if (e.text() != t && focused_ != &e) { e.set_text(t); e.set_caret(std::min(e.caret(), t.size())); } }
    else if (type == "NumberField") { if (number_field_ != &e) e.set_value(v.as_double()); }
    else if (type == "Toggle") e.set_checked(v.as_bool());
    else if (type == "Slider" || type == "ProgressBar") e.set_value(v.as_double());
    else if (type == "ListView") { if (v.type() == core::json::Type::Array) ensure_list_items(e, v); }
    else if (type == "Dropdown") { if (v.type() == core::json::Type::Int || v.type() == core::json::Type::Double) e.set_selected_index(core::saturate_cast<std::size_t>(v.as_double())); else if (v.type() == core::json::Type::String) { std::string scratch; std::size_t index = 0; std::string_view rest = attribute_view(e, "choices"); for (std::string_view text; next_choice(rest, text, scratch); ++index) if (text == v.as_string()) { e.set_selected_index(index); break; } } }
    else if (type == "Image") { const std::string src = v.as_string(); if (e.attribute("src") != src) e.set_attribute("src", src); }
    else { const std::string t = v.type() == core::json::Type::String ? v.as_string() : core::json::write(v); if (e.text() != t) e.set_text(t); }
}

void Document::apply_element_to_binding(Element& e) {
    if (!source_ || in_pull_ || refuse_binding(e)) return;
    const std::string_view type = e.type();
    const std::string path = type == "ListView" ? e.attribute("bind-selected") : e.attribute("bind");
    if (path.empty()) return;
    core::json::Value v;
    if (type == "TextField") {
        // a number stays a number: the text is read as the bound value's kind, and a text that is no number is not written
        core::json::Value now;
        if (source_->get(path, now) && now.is_number()) {
            std::int64_t i = 0;
            std::uint64_t u = 0;
            double d = 0;
            const std::string& t = e.text();
            const auto whole = [](const std::string& x, auto& out) { const auto r = std::from_chars(x.data(), x.data() + x.size(), out); return !x.empty() && r.ec == std::errc() && r.ptr == x.data() + x.size(); };
            if (now.type() == core::json::Type::Int && whole(t, i)) v = core::json::Value(i);
            else if (now.type() == core::json::Type::Int && whole(t, u)) v = core::json::Value(u);
            else if (core::json::read_number(t, d)) v = core::json::Value(d);
            else return;
        } else {
            v = core::json::Value(e.text());
        }
    }
    else if (type == "Toggle") v = core::json::Value(e.checked());
    else if (type == "Slider" || type == "NumberField") v = core::json::Value(e.value());
    else if (type == "ListView" || type == "Dropdown") v = core::json::Value(static_cast<std::int64_t>(e.selected_index()));
    else return;
    (void)source_->set(path, v);  // the next update pulls it back into every bound element
}

namespace {
bool localizes_placeholder(const Element& e) { return e.text_field() && e.attributes().contains("placeholder"); }
}  // namespace

// A password field's value takes part in no binding.
bool Document::refuse_binding(Element& e) {
    if (!e.password()) return false;
    std::string ignored;
    for (const std::string_view key : {"bind", "bind-loc", "loc"}) {
        if (key == "loc" && localizes_placeholder(e)) continue;
        if (!e.attribute_view(key).empty()) { if (!ignored.empty()) ignored += ", "; ignored += key; }
    }
    if (!ignored.empty() && !e.bind_refused_) {
        e.bind_refused_ = true;
        core::emit(core::Severity::Warning, "ui", "TextField '" + (e.name().empty() ? std::string("(unnamed)") : e.name()) + "' is a password field: its binding (" + ignored + ") is ignored; read TextField.Value");
    }
    return true;
}

namespace {
struct WindowSecureCounts {
    std::mutex mutex;
    std::unordered_map<std::uint32_t, std::uint32_t> refs;
};
WindowSecureCounts& window_secure_counts() {
    static WindowSecureCounts c;
    return c;
}
void acquire_window_secure(std::uint32_t window) {
    bool enable = false;
    {
        WindowSecureCounts& c = window_secure_counts();
        const std::lock_guard lock(c.mutex);
        enable = (++c.refs[window] == 1);
    }
    if (enable) platform::set_secure_text_input(window, true);
}
void release_window_secure(std::uint32_t window) {
    bool disable = false;
    {
        WindowSecureCounts& c = window_secure_counts();
        const std::lock_guard lock(c.mutex);
        if (const auto it = c.refs.find(window); it != c.refs.end() && it->second > 0) {
            if (--it->second == 0) {
                c.refs.erase(it);
                disable = true;
            }
        }
    }
    if (disable) platform::set_secure_text_input(window, false);
}
}  // namespace

void Document::sync_secure_input() {
    const bool want = window_active_ && focused_ != nullptr && focused_->password();
    if (want == secure_input_active_) return;
    secure_input_active_ = want;
    if (on_secure_input) { on_secure_input(want); return; }
    if (want) acquire_window_secure(window_);
    else release_window_secure(window_);
}

void Document::set_window(std::uint32_t window) noexcept {
    if (window_ == window) return;
    const bool held = secure_input_active_ && !on_secure_input;
    const std::uint32_t previous = window_;
    window_ = window;
    if (held) {
        release_window_secure(previous);
        acquire_window_secure(window_);
    }
}

void Document::window_blur() {
    window_active_ = false;
    menu_.close();
    pointer_cancel();
    if (focused_ != nullptr && focused_->password() && focused_->attribute("reveal") == "true") focused_->set_attribute("reveal", "false");
    sync_secure_input();
}

void Document::window_focus() {
    window_active_ = true;
    sync_secure_input();
}

void Document::pull_bindings() {
    if (!source_) return;
    in_pull_ = true;
    bool terms_changed = false;
    root_->visit([&](Element& e) {
        if (refuse_binding(e)) return;
        const std::string path = e.attribute("bind");
        core::json::Value v;
        if (!path.empty() && source_->get(path, v)) apply_binding_to_element(e, v);
        // bind-loc: the term key is a LocalizedString field of the data (its JSON is the key); the text follows the language
        const std::string term_path = e.attribute("bind-loc");
        if (!term_path.empty() && source_->get(term_path, v) && v.type() == core::json::Type::String && e.attribute("loc") != v.as_string()) {
            e.set_attribute("loc", v.as_string());
            if (v.as_string().empty()) {
                if (localizes_placeholder(e)) e.set_attribute("placeholder", "");
                else e.set_text("");
            }
            terms_changed = true;
        }
        // bind-loc-*: the term key is a LocalizedAsset field of the data (its JSON is the key); the resolved asset follows the language
        constexpr std::pair<const char*, const char*> kAssetBinds[] = {
            {"bind-loc-font", "loc-font"},
            {"bind-loc-sprite", "loc-sprite"},
            {"bind-loc-audio", "loc-audio"},
            {"bind-loc-video", "loc-video"},
        };
        for (const auto& [bind_attr, loc_attr] : kAssetBinds) {
            const std::string bpath = e.attribute(bind_attr);
            if (!bpath.empty() && source_->get(bpath, v) && v.type() == core::json::Type::String && e.attribute(loc_attr) != v.as_string()) {
                e.set_attribute(loc_attr, v.as_string());
                terms_changed = true;
            }
        }
        if (e.type() == "ListView") { const std::string sel = e.attribute("bind-selected"); if (!sel.empty() && source_->get(sel, v) && (v.type() == core::json::Type::Int || v.type() == core::json::Type::Double)) { const std::size_t index = core::saturate_cast<std::size_t>(v.as_double()); if (index != e.selected_index()) { e.set_selected_index(index); for (std::size_t i = 0; i < e.child_count(); ++i) e.child(i)->set_pseudo(Pseudo::Selected, (e.virtual_list() ? e.child(i)->row_index() : i) == index); } } }
    });
    in_pull_ = false;
    source_version_ = source_->version();
    if (terms_changed && localization_) pull_localization();
}

void Document::set_localization(std::shared_ptr<text::LocalizationManager> manager) {
    localization_ = std::move(manager);
    localization_version_ = 0;
    localization_dirty_ = true;
    localized_asset_warned_.clear();
}

void Document::set_localized_asset_resolver(std::shared_ptr<LocalizedAssetResolver> resolver) {
    if (asset_resolver_ == resolver) return;
    release_all_localized_assets(true);
    asset_resolver_ = std::move(resolver);
    localized_assets_pending_ = false;
    localized_asset_epoch_ = asset_resolver_ ? asset_resolver_->async_completion_epoch() : 0;
    localization_dirty_ = true;
    localized_asset_warned_.clear();
}

const ResolvedLocalizedAsset* Document::localized_asset(const Element& e, LocalizedAssetKind kind) const noexcept {
    for (const HeldLocalizedAsset& h : localized_assets_) {
        if (h.element == &e && h.kind == kind) return &h.asset;
    }
    return nullptr;
}

void Document::release_localized_asset(Element* e, LocalizedAssetKind kind, bool clear_target, bool clear_detached_font) {
    for (auto it = localized_assets_.begin(); it != localized_assets_.end(); ++it) {
        if (it->element != e || it->kind != kind) continue;
        const std::uint64_t handle = it->asset.handle;
        const bool applied_inline = it->applied_inline;
        localized_assets_.erase(it);
        if (asset_resolver_ != nullptr && handle != 0) asset_resolver_->release(kind, handle);
        if (clear_target && e != nullptr) {
            if (kind == LocalizedAssetKind::Font) {
                if (applied_inline) e->remove_inline_property("font-family");
            } else if (kind == LocalizedAssetKind::Sprite) {
                if (e->type() == "Image") {
                    if (!e->attribute("src").empty()) e->set_attribute("src", "");
                } else if (applied_inline) {
                    e->remove_inline_property("background-image");
                }
            } else if (kind == LocalizedAssetKind::Audio) {
                if (!e->attribute("data-loc-audio").empty()) e->set_attribute("data-loc-audio", "");
            } else if (kind == LocalizedAssetKind::Video) {
                if (!e->attribute("data-loc-video").empty()) e->set_attribute("data-loc-video", "");
            }
            if (on_localized_asset_changed) on_localized_asset_changed(*e, kind, nullptr);
        } else if (clear_detached_font && e != nullptr && kind == LocalizedAssetKind::Font && applied_inline) {
            e->remove_inline_property("font-family");
        }
        return;
    }
}

void Document::release_all_localized_assets(bool clear_targets) {
    while (!localized_assets_.empty()) {
        Element* e = const_cast<Element*>(localized_assets_.back().element);
        const LocalizedAssetKind kind = localized_assets_.back().kind;
        release_localized_asset(e, kind, clear_targets);
    }
}

void Document::pull_localization() {
    if (!localization_) return;
    JAGE_PROFILE_ZONE("ui.pull_localization", "ui");
    const bool version_changed = localization_->version() != localization_version_;
    if (version_changed) localized_asset_warned_.clear();
    localization_dirty_ = false;
    root_->visit([&](Element& e) {
        const std::string term = e.attribute("loc");
        if (term.empty()) return;
        if (localizes_placeholder(e)) {
            const std::string hint = localization_->localize(term);
            if (e.attribute_view("placeholder") != hint) e.set_attribute("placeholder", hint);
            return;
        }
        if (refuse_binding(e)) return;
        const std::string t = localization_->localize(term);
        if (e.text() != t) e.set_text(t);
    });
    root_->visit([&](Element& e) { if (e.type() == "Dropdown") { const std::string choices = e.attribute("loc-choices"); if (choices.empty()) return; std::string out; std::size_t st = 0; while (st <= choices.size()) { std::size_t c = choices.find(',', st); if (c == std::string::npos) c = choices.size(); if (c > st) append_choice(out, localization_->localize(choices.substr(st, c - st))); st = c + 1; } if (e.attribute("choices") != out) e.set_attribute("choices", out); } });
    constexpr std::pair<const char*, LocalizedAssetKind> kAssetAttrs[] = {
        {"loc-font", LocalizedAssetKind::Font},
        {"loc-sprite", LocalizedAssetKind::Sprite},
        {"loc-audio", LocalizedAssetKind::Audio},
        {"loc-video", LocalizedAssetKind::Video},
    };
    bool any_pending = false;
    root_->visit([&](Element& e) {
        for (const auto& [attr, kind] : kAssetAttrs) {
            const std::string term = e.attribute(attr);
            if (term.empty() || !asset_resolver_) {
                release_localized_asset(&e, kind, true);
                continue;
            }
            HeldLocalizedAsset* slot = nullptr;
            for (HeldLocalizedAsset& h : localized_assets_) {
                if (h.element == &e && h.kind == kind) { slot = &h; break; }
            }
            if (!version_changed && slot != nullptr && slot->term == term && !slot->pending) continue;
            ResolvedLocalizedAsset next;
            std::string resolved_raw;
            bool reused_held = false;
            std::vector<std::string> diagnostics;
            const std::string_view held_raw = slot != nullptr ? std::string_view(slot->resolved_raw) : std::string_view();
            const LocalizedAssetResolveStatus status = resolve_localized_asset_term_nonblocking(
                *localization_, *asset_resolver_, term, kind, next, &resolved_raw, held_raw, &reused_held, &diagnostics, false);
            for (const std::string& msg : diagnostics) {
                if (localized_asset_warned_.insert(msg).second) core::emit(core::Severity::Warning, "localization", msg);
            }
            if (status == LocalizedAssetResolveStatus::Pending) {
                any_pending = true;
                if (slot != nullptr) slot->pending = true;
                continue;
            }
            if (status == LocalizedAssetResolveStatus::Failed) {
                release_localized_asset(&e, kind, true);
                continue;
            }
            if (reused_held && slot != nullptr) {
                slot->asset.language = std::move(next.language);
                slot->asset.fallback = next.fallback;
                slot->term = term;
                slot->pending = false;
                continue;
            }
            // Acquire new handle before releasing the previous one so shared resources stay alive across same-asset updates.
            const bool changed = slot == nullptr || slot->asset.asset_id != next.asset_id || slot->asset.value != next.value || slot->asset.language != next.language || slot->term != term;
            const std::uint64_t old_handle = slot != nullptr ? slot->asset.handle : 0;
            if (slot == nullptr) {
                localized_assets_.push_back(HeldLocalizedAsset{&e, kind, std::move(next), term, std::move(resolved_raw), false, false});
                slot = &localized_assets_.back();
            } else {
                slot->asset = std::move(next);
                slot->term = term;
                slot->resolved_raw = std::move(resolved_raw);
                slot->pending = false;
            }
            if (old_handle != 0) asset_resolver_->release(kind, old_handle);
            if (kind == LocalizedAssetKind::Font) {
                e.set_inline_property("font-family", slot->asset.value);
                slot->applied_inline = true;
            } else if (kind == LocalizedAssetKind::Sprite) {
                if (e.type() == "Image") {
                    if (e.attribute("src") != slot->asset.value) e.set_attribute("src", slot->asset.value);
                } else {
                    e.set_inline_property("background-image", "url(" + slot->asset.value + ")");
                    slot->applied_inline = true;
                }
            } else if (kind == LocalizedAssetKind::Audio) {
                if (e.attribute("data-loc-audio") != slot->asset.value) e.set_attribute("data-loc-audio", slot->asset.value);
            } else if (kind == LocalizedAssetKind::Video) {
                if (e.attribute("data-loc-video") != slot->asset.value) e.set_attribute("data-loc-video", slot->asset.value);
            }
            if (changed && on_localized_asset_changed) on_localized_asset_changed(e, kind, &slot->asset);
        }
    });
    localized_assets_pending_ = any_pending;
    if (asset_resolver_ && !any_pending) localized_asset_epoch_ = asset_resolver_->async_completion_epoch();
    localization_version_ = localization_->version();
    if (localization_->is_right_to_left() != (root_->style().direction == TextDirection::Rtl)) root_->set_inline_property("direction", localization_->is_right_to_left() ? "rtl" : "ltr");
    if (const std::string_view language = localization_->current_language(); !language.empty() && root_->style().language != language) root_->set_inline_property("lang", language);  // the Han face and the line breaking follow the language
}

void Document::push_bindings() { root_->visit([&](Element& e) { apply_element_to_binding(e); }); }

void Document::set_safe_insets(const Insets& insets) {
    auto clean = [](float v) { return std::isfinite(v) && v > 0 ? v : 0.0f; };
    const Insets next{clean(insets.top), clean(insets.right), clean(insets.bottom), clean(insets.left)};
    if (next == safe_insets_) return;
    safe_insets_ = next;
    root_->mark_style_dirty();
    root_->mark_layout_dirty();
}

Rect Document::safe_rect() const noexcept {
    const float x = std::min(safe_insets_.left, width_), y = std::min(safe_insets_.top, height_);
    return {x, y, std::max(0.0f, width_ - safe_insets_.left - safe_insets_.right), std::max(0.0f, height_ - safe_insets_.top - safe_insets_.bottom)};
}

std::string Document::dump() const {
    std::string out;
    std::function<void(const Element&, int)> walk = [&](const Element& e, int depth) {
        if (e.style().display == Display::None) return;
        const Rect& r = e.box().world;
        const ComputedStyle& s = e.style();
        std::string classes;
        for (const std::string& c : e.classes()) classes += "." + c;
        char buf[512];
        // a margin as declared: pixels bare, a percentage with its sign, auto by name
        char margins[4][24], paddings[4][24];
        for (int i = 0; i < 4; ++i) {
            const Length& m = s.margin[i];
            if (m.is_auto()) std::snprintf(margins[i], sizeof margins[i], "auto");
            else std::snprintf(margins[i], sizeof margins[i], m.unit == LengthUnit::Percent ? "%g%%" : "%g", static_cast<double>(m.value));
            // a percentage padding as declared, pixels as the style resolved them (on the pixel grid)
            if (s.padding_declared[i].unit == LengthUnit::Percent) std::snprintf(paddings[i], sizeof paddings[i], "%g%%", static_cast<double>(s.padding_declared[i].value));
            else std::snprintf(paddings[i], sizeof paddings[i], "%g", static_cast<double>(s.padding[i]));
        }
        // the rect, then padding and margin top/right/bottom/left, font size and text placement
        std::snprintf(buf, sizeof buf, "%*s%s%s%s [%g %g %g %g] pad %s/%s/%s/%s mar %s/%s/%s/%s fs %g align %d/%d", depth * 2, "", std::string(e.type()).c_str(),
                      e.name().empty() ? "" : ("#" + e.name()).c_str(), classes.c_str(), static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.width),
                      static_cast<double>(r.height), paddings[0], paddings[1], paddings[2], paddings[3], margins[0], margins[1], margins[2], margins[3], static_cast<double>(s.font_size), static_cast<int>(s.text_align),
                      static_cast<int>(s.vertical_align));
        out += buf;
        // the opacity below 1, a disabled element and a text's colour
        if (s.opacity < 1) { std::snprintf(buf, sizeof buf, " op %g", static_cast<double>(s.opacity)); out += buf; }
        if (!e.enabled()) out += " disabled";
        if (!e.text().empty()) { std::snprintf(buf, sizeof buf, " color %.3g/%.3g/%.3g/%.3g", static_cast<double>(s.color.r), static_cast<double>(s.color.g), static_cast<double>(s.color.b), static_cast<double>(s.color.a)); out += buf; }
        if (!e.text().empty() && (e.password() || !e.password_protected())) out += " \"" + (e.password() ? e.mask_run().display : e.text()) + "\"";  // a password field's wrapper shows no text
        if (e.type() == "NumberField") out += " value=" + number_text(e.value()) + " low=" + e.attribute("low", "0") + " high=" + e.attribute("high", "100") + " decimal-places=" + e.attribute("decimal-places", "0") + " unit=\"" + e.attribute("unit") + "\"";
        out += "\n";
        for (const ElementPtr& c : e.children()) walk(*c, depth + 1);
    };
    walk(*root_, 0);
    if (safe_insets_.top != 0 || safe_insets_.right != 0 || safe_insets_.bottom != 0 || safe_insets_.left != 0) {
        const Rect safe = safe_rect();
        char line[128];
        std::snprintf(line, sizeof line, "safe %g %g %g %g\n", static_cast<double>(safe.x), static_cast<double>(safe.y), static_cast<double>(safe.width), static_cast<double>(safe.height));
        const std::size_t after_root = out.find('\n');
        out.insert(after_root == std::string::npos ? out.size() : after_root + 1, line);
    }
    return out;
}

namespace {

int glyph_kind_index(platform::DeviceClass cls) noexcept {
    if (cls == platform::DeviceClass::Touch) return 2;
    if (cls == platform::DeviceClass::KeyboardMouse || cls == platform::DeviceClass::None) return 0;
    return 1;
}

void parse_glyph_list(std::string_view value, GlyphId (&ids)[4], std::string (&unknown)[4], std::uint8_t& count) {
    count = 0;
    for (int i = 0; i < 4; ++i) { ids[i] = GlyphId::None; unknown[i].clear(); }
    std::size_t pos = 0;
    while (pos < value.size() && count < 4) {
        while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t')) ++pos;
        if (pos >= value.size()) break;
        std::size_t end = pos;
        while (end < value.size() && value[end] != ' ' && value[end] != '\t') ++end;
        const std::string_view tok = value.substr(pos, end - pos);
        const GlyphId id = glyph_named(tok);
        ids[count] = id;
        if (id == GlyphId::None) unknown[count] = std::string(tok);
        ++count;
        pos = end;
    }
}

}  // namespace

void Document::attach_glyph(Element& e) {
    if (e.glyph_slot_ != 0) return;
    if (glyph_slots_.empty()) glyph_slots_.emplace_back();
    std::uint16_t slot_idx = 0;
    if (!glyph_free_.empty()) {
        slot_idx = glyph_free_.back();
        glyph_free_.pop_back();
    } else if (glyph_slots_.size() < 65535) {
        slot_idx = static_cast<std::uint16_t>(glyph_slots_.size());
        glyph_slots_.emplace_back();
    } else {
        return;
    }
    GlyphSlot& s = glyph_slots_[slot_idx];
    s = GlyphSlot{};
    s.active = true;
    s.owner = &e;
    s.attrs_dirty = true;
    s.labels_dirty = true;
    e.glyph_slot_ = slot_idx;
    glyphs_attrs_dirty_ = true;
}

void Document::release_glyph(Element& e) {
    const std::uint16_t idx = e.glyph_slot_;
    e.glyph_slot_ = 0;
    if (idx == 0 || idx >= glyph_slots_.size()) return;
    GlyphSlot& s = glyph_slots_[idx];
    if (!s.active) return;
    s = GlyphSlot{};
    glyph_free_.push_back(idx);
}

void Document::dirty_glyph(Element& e) {
    if (e.glyph_slot_ == 0 || e.glyph_slot_ >= glyph_slots_.size()) return;
    GlyphSlot& s = glyph_slots_[e.glyph_slot_];
    s.attrs_dirty = true;
    s.labels_dirty = true;
    glyphs_attrs_dirty_ = true;
}

void Document::parse_glyph_slot(GlyphSlot& slot, const Element& e) const {
    slot.has_any = false;
    for (int k = 0; k < 3; ++k) {
        slot.count[k] = 0;
        for (int i = 0; i < 4; ++i) { slot.ids[k][i] = GlyphId::None; slot.unknown_text[k][i].clear(); }
    }
    const std::string fixed_attr = e.attribute("glyph");
    if (!fixed_attr.empty()) {
        slot.has_any = true;
        parse_glyph_list(fixed_attr, slot.ids[0], slot.unknown_text[0], slot.count[0]);
        for (int k = 1; k < 3; ++k) {
            slot.count[k] = slot.count[0];
            for (int i = 0; i < 4; ++i) {
                slot.ids[k][i] = slot.ids[0][i];
                slot.unknown_text[k][i] = slot.unknown_text[0][i];
            }
        }
    } else {
        parse_glyph_list(e.attribute("glyph-keyboard"), slot.ids[0], slot.unknown_text[0], slot.count[0]);
        parse_glyph_list(e.attribute("glyph-gamepad"), slot.ids[1], slot.unknown_text[1], slot.count[1]);
        parse_glyph_list(e.attribute("glyph-touch"), slot.ids[2], slot.unknown_text[2], slot.count[2]);
    }
    const std::string sep = e.attribute("separator", "/");
    slot.separator = sep;
    const std::string dc = e.attribute("device-class");
    platform::DeviceClass parsed = platform::DeviceClass::None;
    if (!dc.empty() && dc != "active" && platform::device_class_named(dc, parsed)) slot.fixed_class = parsed;
    else slot.fixed_class = platform::DeviceClass::None;
    slot.resolved_class = slot.fixed_class != platform::DeviceClass::None ? slot.fixed_class : platform::active_device_class();
    slot.attrs_dirty = false;
    slot.labels_dirty = true;
}

bool Document::update_glyphs() {
    const std::uint64_t cur_epoch = platform::device_epoch() + glyph_set_epoch() + 1;
    const bool epoch_changed = cur_epoch != glyph_epoch_;
    if (!epoch_changed && !glyphs_attrs_dirty_) return false;
    if (epoch_changed) {
        glyph_epoch_ = cur_epoch;
    }
    glyphs_attrs_dirty_ = false;
    bool changed = false;
    const platform::DeviceClass active = platform::active_device_class();
    for (std::size_t i = 1; i < glyph_slots_.size(); ++i) {
        GlyphSlot& s = glyph_slots_[i];
        if (!s.active || s.owner == nullptr) continue;
        bool dirty = false;
        if (s.attrs_dirty) {
            parse_glyph_slot(s, *s.owner);
            dirty = true;
        }
        const platform::DeviceClass want = s.fixed_class != platform::DeviceClass::None ? s.fixed_class : active;
        if (epoch_changed || want != s.resolved_class) {
            s.resolved_class = want;
            s.labels_dirty = true;
            dirty = true;
        }
        if (dirty) {
            s.owner->mark_layout_dirty();
            detail::note_glyph_relayout();
            changed = true;
        }
    }
    return changed;
}

MeasureResult Document::measure_input_glyph(const Element& e, const FontSet* fonts, float available_height, bool height_definite) const {
    MeasureResult m;
    const std::uint16_t idx = e.glyph_slot_;
    if (idx == 0 || idx >= glyph_slots_.size() || !glyph_slots_[idx].active) return m;
    GlyphSlot& s = glyph_slots_[idx];
    if (s.attrs_dirty) parse_glyph_slot(s, e);
    const platform::DeviceClass cls = s.fixed_class != platform::DeviceClass::None ? s.fixed_class : platform::active_device_class();
    const int kind = glyph_kind_index(cls);
    const std::uint8_t n = s.count[kind];
    if (n == 0) return m;
    float h = 0.0f;
    if (height_definite && available_height > 0.0f) {
        h = available_height;
    } else if (!e.style().height.is_auto() && e.style().height.unit == LengthUnit::Px && e.style().height.value > 0.0f) {
        const float inner = e.style().height.value - e.style().vertical_padding_border();
        h = inner > 0.0f ? inner : e.style().height.value;
    } else {
        h = std::max(8.0f, std::round(e.style().font_size * 1.4f));
    }
    const GlyphSet& set = glyph_set(cls);
    const std::uint64_t cur_epoch = platform::device_epoch() + glyph_set_epoch() + 1;
    if (fonts != nullptr && fonts->count() > 0) {
        const std::uint64_t font_serial = fonts->serial();
        const std::uint64_t face_rev = fonts->face_revision();
        const bool need_build = s.labels_dirty || s.resolved_class != cls || s.built_epoch != cur_epoch
            || s.built_font_serial != font_serial || s.built_face_revision != face_rev
            || std::fabs(s.built_height - h) > 0.5f || s.built_family != e.style().font_family;
        if (need_build) {
            s.resolved_class = cls;
            s.built_epoch = cur_epoch;
            s.built_font_serial = font_serial;
            s.built_face_revision = face_rev;
            s.built_height = h;
            s.built_family = e.style().font_family;
            s.labels_dirty = false;
            for (std::uint8_t i = 0; i < n; ++i) {
                const float gw = glyph_width(fonts, set, s.ids[kind][i], h, s.unknown_text[kind][i]);
                const std::string_view lbl = glyph_display_label(set, s.ids[kind][i], s.unknown_text[kind][i]);
                detail::build_glyph_label_block(lbl, *fonts, h, gw * 0.86f, s.built_family, s.label_blocks[i]);
            }
            if (n > 1 && !s.separator.empty()) {
                detail::build_glyph_label_block(s.separator, *fonts, h * 0.9f, 0.0f, s.built_family, s.sep_block);
            } else {
                s.sep_block.glyphs.clear();
            }
            detail::note_glyph_label_build();
        }
    }
    float total_w = 0.0f;
    const float sep_w = n > 1 ? (s.separator.empty() ? h * 0.25f : std::max(h * 0.35f, s.sep_block.width > 0.0f ? s.sep_block.width + h * 0.18f : static_cast<float>(s.separator.size()) * h * 0.32f + h * 0.16f)) : 0.0f;
    for (std::uint8_t i = 0; i < n; ++i) {
        if (i > 0) total_w += sep_w;
        total_w += glyph_width(fonts, set, s.ids[kind][i], h, s.unknown_text[kind][i]);
    }
    m.width = total_w;
    m.height = h;
    m.baseline = h * 0.8f;
    return m;
}

void Document::paint_input_glyph(const Element& e, DrawList& out, const FontSet& fonts, const Rect& content) const {
    const std::uint16_t idx = e.glyph_slot_;
    if (idx == 0 || idx >= glyph_slots_.size() || !glyph_slots_[idx].active) return;
    GlyphSlot& s = glyph_slots_[idx];
    if (s.attrs_dirty) parse_glyph_slot(s, e);
    const platform::DeviceClass cls = s.fixed_class != platform::DeviceClass::None ? s.fixed_class : platform::active_device_class();
    const int kind = glyph_kind_index(cls);
    const std::uint8_t n = s.count[kind];
    if (n == 0 || content.height <= 0.0f || content.width <= 0.0f) return;
    const float h = content.height;
    const GlyphSet& set = glyph_set(cls);
    const std::uint64_t cur_epoch = platform::device_epoch() + glyph_set_epoch() + 1;
    const std::uint64_t font_serial = fonts.serial();
    const std::uint64_t face_rev = fonts.face_revision();
    const bool need_build = s.labels_dirty || s.resolved_class != cls || s.built_epoch != cur_epoch
        || s.built_font_serial != font_serial || s.built_face_revision != face_rev
        || std::fabs(s.built_height - h) > 0.5f || s.built_family != e.style().font_family;
    if (need_build) {
        s.resolved_class = cls;
        s.built_epoch = cur_epoch;
        s.built_font_serial = font_serial;
        s.built_face_revision = face_rev;
        s.built_height = h;
        s.built_family = e.style().font_family;
        s.labels_dirty = false;
        for (std::uint8_t i = 0; i < n; ++i) {
            const float gw = glyph_width(&fonts, set, s.ids[kind][i], h, s.unknown_text[kind][i]);
            const std::string_view lbl = glyph_display_label(set, s.ids[kind][i], s.unknown_text[kind][i]);
            detail::build_glyph_label_block(lbl, fonts, h, gw * 0.86f, s.built_family, s.label_blocks[i]);
        }
        if (n > 1 && !s.separator.empty()) {
            detail::build_glyph_label_block(s.separator, fonts, h * 0.9f, 0.0f, s.built_family, s.sep_block);
        } else {
            s.sep_block.glyphs.clear();
        }
        detail::note_glyph_label_build();
    } else {
        for (std::uint8_t i = 0; i < n; ++i)
            if (s.label_blocks[i].pending_glyphs > 0) (void)fill_pending(s.label_blocks[i], fonts);
        if (s.sep_block.pending_glyphs > 0) (void)fill_pending(s.sep_block, fonts);
    }
    const GlyphStyle gs{e.style().color, e.style().background_color, 0.0f};
    const float sep_w = n > 1 ? (s.separator.empty() ? h * 0.25f : std::max(h * 0.35f, s.sep_block.width + h * 0.18f)) : 0.0f;
    float x = content.x;
    for (std::uint8_t i = 0; i < n; ++i) {
        if (i > 0) {
            if (!s.sep_block.glyphs.empty() && fonts.count() > 0 && s.sep_block.complete(fonts))
                detail::draw_glyph_label_centered(out, fonts, s.sep_block, Rect{x, content.y, sep_w, h}, gs.ink);
            x += sep_w;
        }
        const float gw = glyph_width(&fonts, set, s.ids[kind][i], h, s.unknown_text[kind][i]);
        draw_glyph(out, &fonts, set, s.ids[kind][i], Rect{x, content.y, gw, h}, gs, &s.label_blocks[i], s.unknown_text[kind][i], s.built_family);
        x += gw;
    }
}

void collect_used_tokens(const Document& doc, const Element& e, std::vector<std::pair<std::string, std::string>>& out) {
    out.clear();
    auto trim_ws = [](std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
        return s;
    };
    auto is_inherited_text = [](std::string_view prop) {
        return prop == "color" || prop == "font-family" || prop == "font-size" ||
               prop == "font-weight" || prop == "letter-spacing" || prop == "line-height";
    };
    std::set<std::string, std::less<>> names;
    auto scan_text = [&](std::string_view text) {
        std::size_t pos = 0;
        while (pos < text.size()) {
            const std::size_t at = text.find("var(", pos);
            if (at == std::string_view::npos) break;
            int depth = 0;
            std::size_t end = at + 3;
            for (; end < text.size(); ++end) {
                if (text[end] == '(') ++depth;
                else if (text[end] == ')') { if (--depth == 0) break; }
            }
            if (end >= text.size()) break;
            const std::string_view inner = trim_ws(text.substr(at + 4, end - at - 4));
            const std::size_t comma = inner.find(',');
            const std::string_view tok = trim_ws(inner.substr(0, comma));
            if (tok.starts_with("--") && tok.size() > 2) names.emplace(tok);
            pos = at + 4;
        }
    };
    std::set<std::string, std::less<>> overridden;
    auto scan_decl = [&](const Declaration& d, bool ancestor_only) {
        if (ancestor_only) {
            if (!is_inherited_text(d.property) || overridden.contains(d.property)) return;
        } else if (is_inherited_text(d.property)) {
            overridden.emplace(d.property);
        }
        const std::string_view raw = !d.source.empty() ? std::string_view(d.source) : std::string_view(d.value);
        scan_text(raw);
    };
    for (const StyleMatch& m : e.style_matches())
        if (m.rule != nullptr)
            for (const Declaration& d : m.rule->declarations) scan_decl(d, false);
    for (const Declaration& d : e.inline_style()) scan_decl(d, false);
    for (const Element* anc = e.parent(); anc != nullptr; anc = anc->parent()) {
        std::set<std::string, std::less<>> seen_here;
        for (const StyleMatch& m : anc->style_matches()) {
            if (m.rule == nullptr) continue;
            for (const Declaration& d : m.rule->declarations) {
                if (!is_inherited_text(d.property) || overridden.contains(d.property)) continue;
                seen_here.emplace(d.property);
                scan_decl(d, true);
            }
        }
        for (const Declaration& d : anc->inline_style()) {
            if (!is_inherited_text(d.property) || overridden.contains(d.property)) continue;
            seen_here.emplace(d.property);
            scan_decl(d, true);
        }
        for (const std::string& p : seen_here) overridden.emplace(p);
    }
    auto resolve_token = [&](std::string_view tok) -> std::string {
        for (const Element* cur = &e; cur != nullptr; cur = cur->parent()) {
            if (cur->style().variables) {
                if (const auto it = cur->style().variables->find(tok); it != cur->style().variables->end()) return it->second;
            }
        }
        if (const auto it = doc.variables_.find(tok); it != doc.variables_.end()) return it->second;
        return {};
    };
    out.reserve(names.size());
    for (const std::string& tok : names) out.emplace_back(tok, resolve_token(tok));
}

}  // namespace jage::ui
