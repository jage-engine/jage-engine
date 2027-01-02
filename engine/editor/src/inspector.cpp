// The inspector uses the same widget registry for generated fields and project sections.
#include <algorithm>
#include <atomic>
#include <bit>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <numbers>
#include <optional>
#include <tuple>

#include "animation_graph.hpp"
#include "cells_view.hpp"
#include "streamed_world.hpp"
#include "collider_check.hpp"
#include "held_prefabs.hpp"
#include "impostor_switch.hpp"
#include "jage/editor/validators.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/level_meshes.hpp"
#include "jage/assets/light_profile.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/loop_time.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/object_why.hpp"
#include "jage/editor/inspector_ops.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/reflection_probe_captures.hpp"
#include "jage/editor/renderer_features.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/editor/volume_editor.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/post.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/document.hpp"
#include "jage/text/natural.hpp"
#include "calm_numbers.hpp"
#include "color_picker.hpp"
#include "cloth_editor.hpp"
#include "component_source.hpp"
#include "key_editor.hpp"
#include "open_pickers.hpp"
#include "road_window.hpp"
#include "graph_inspector.hpp"
#include "inspector_lock.hpp"
#include "inspector_attributes.hpp"
#include "environment_inspector.hpp"
#include "jage/ui/menu.hpp"
#include "jage/ui/choices.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/weather/weather.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::map<schema::Kind, WidgetBuilder>& registry() { static std::map<schema::Kind, WidgetBuilder> r; return r; }
// the shortest text that reads back as the same float (a double field: the same double)
std::string num_text(double v, bool wide = false) { return wide ? core::json::shortest_number(v) : core::json::shortest_number(static_cast<float>(v)); }
// what the field shows while nobody edits it: 7 digits are what a float carries, 15 a double
std::string num_calm(double v, bool wide = false) { return calm_number(v, wide ? 15 : 7); }
// an integer field's own digits; a U64 is its bits in the JSON value
std::string int_text(const core::json::Value& v, schema::Kind kind) {
    char buf[32];
    const auto r = kind == schema::Kind::U64 ? std::to_chars(buf, buf + sizeof buf, v.as_uint()) : std::to_chars(buf, buf + sizeof buf, v.as_int());
    return std::string(buf, r.ptr);
}
// the shortest text that reads back as the same double: ECEF metres and double quaternions keep every bit through the field
std::string num_text_precise(double v) { return core::json::shortest_number(v); }
bool parse_num(std::string_view s, double& out) { return ui::eval_number_expression(s, out); }
bool parse_num(std::string_view s, double base, double& out) { return ui::eval_number_expression(s, base, out); }
// euler degrees (x, y, z) from the half-angle sums: well conditioned at a pitch of 90 degrees, where yaw is 0
std::array<double, 3> euler_degrees(double x, double y, double z, double w, double pole = 1e-15) {
    const double a = std::hypot(w + y, x - z), b = std::hypot(w - y, x + z);
    double u = std::atan2(x - z, w + y), v = std::atan2(x + z, w - y);
    if (b <= a * pole) v = u;
    else if (a <= b * pole) u = v;
    const auto wrap = [](double r) { const double d = r * 180 / std::numbers::pi; return d > 180 ? d - 360 : d <= -180 ? d + 360 : d; };
    return {wrap(u + v), 2 * std::atan2(a - b, a + b) * 180 / std::numbers::pi, wrap(v - u)};
}
std::array<double, 4> quaternion_of(const std::array<double, 3>& e) {
    const double cr = std::cos(e[0] * std::numbers::pi / 360), sr = std::sin(e[0] * std::numbers::pi / 360), cp = std::cos(e[1] * std::numbers::pi / 360), sp = std::sin(e[1] * std::numbers::pi / 360), cy = std::cos(e[2] * std::numbers::pi / 360), sy = std::sin(e[2] * std::numbers::pi / 360);
    return {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy, cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy};
}
// how far the quaternion of e lands from q, either sign
double quaternion_offset(const std::array<double, 3>& e, const std::array<double, 4>& q) {
    const std::array<double, 4> c = quaternion_of(e);
    double plus = 0, minus = 0;
    for (std::size_t k = 0; k < 4; ++k) { plus = std::max(plus, std::fabs(c[k] - q[k])); minus = std::max(minus, std::fabs(c[k] + q[k])); }
    return std::min(plus, minus);
}
// the shortest text of angle i whose quaternion lands as close to q as the full double's
std::string euler_text(const std::array<double, 3>& e, std::size_t i, const std::array<double, 4>& q) {
    const double full = quaternion_offset(e, q);
    for (int digits = 1; digits < 17; ++digits) {
        char buf[40];
        const auto r = std::to_chars(buf, buf + sizeof buf, e[i], std::chars_format::general, digits);
        double v = 0;
        if (r.ec != std::errc() || !parse_num(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)), v)) continue;
        std::array<double, 3> t = e;
        t[i] = v;
        if (quaternion_offset(t, q) <= full) return num_text_precise(v);
    }
    return num_text_precise(e[i]);
}
// The Euler angles the Inspector showed last for each rotation of one entity: a turn goes on from them.
struct EulerShown { std::string entity; std::map<std::string, std::array<double, 3>, std::less<>> angles; };
EulerShown& euler_shown() { static EulerShown e; return e; }
// The form of the same rotation nearest to `was`: past 90 degrees of yaw x, y, z and x + 180, 180 - y, z + 180 are one turn.
std::array<double, 3> euler_near(const std::array<double, 3>& e, const std::array<double, 3>& was) {
    std::array<double, 3> best = e;
    double least = 1e300;
    for (std::array<double, 3> c : {e, std::array<double, 3>{e[0] + 180, 180 - e[1], e[2] + 180}}) {
        double far = 0;
        for (std::size_t i = 0; i < 3; ++i) { c[i] += 360 * std::round((was[i] - c[i]) / 360); far += std::fabs(c[i] - was[i]); }
        if (far < least - 1e-3) { least = far; best = c; }
    }
    return best;
}
// an integer field's bits from a double, rounded and saturated to the kind's range: NaN and overflow are no cast
std::int64_t int_bits(double v, schema::Kind kind) {
    if (std::isnan(v)) return 0;
    if (kind == schema::Kind::U64) {
        if (v <= 0) return 0;
        if (v >= 18446744073709551616.0) return -1;
        return static_cast<std::int64_t>(jage::core::saturate_cast<std::uint64_t>(std::round(v)));
    }
    if (v >= 9223372036854775807.0) return INT64_MAX;
    if (v < -9223372036854775808.0) return INT64_MIN;
    return jage::core::saturate_cast<long long>(std::round(v));
}
// an integer edit within the field's range, compared as integers so no digit goes through a double
Value int_value(const FieldRef& f, std::int64_t bits) {
    const bool u = f.field->kind == schema::Kind::U64;
    if (f.field->has_min) {
        const std::int64_t lo = int_bits(std::ceil(f.field->min), f.field->kind);
        if (u ? static_cast<std::uint64_t>(bits) < static_cast<std::uint64_t>(lo) : bits < lo) bits = lo;
    }
    if (f.field->has_max) {
        const std::int64_t hi = int_bits(std::floor(f.field->max), f.field->kind);
        if (u ? static_cast<std::uint64_t>(bits) > static_cast<std::uint64_t>(hi) : bits > hi) bits = hi;
    }
    return Value(bits);
}
// an integer field's text: its digits exactly (a U64 up to 2^64 - 1), else a number rounded
bool parse_int(std::string_view s, schema::Kind kind, double base, std::int64_t& out) {
    if (kind == schema::Kind::U64) {
        std::uint64_t u = 0;
        if (const auto r = std::from_chars(s.data(), s.data() + s.size(), u); r.ec == std::errc() && r.ptr == s.data() + s.size()) { out = static_cast<std::int64_t>(u); return true; }
    } else if (const auto r = std::from_chars(s.data(), s.data() + s.size(), out); r.ec == std::errc() && r.ptr == s.data() + s.size()) {
        return true;
    }
    double d = 0;
    if (!parse_num(s, base, d)) return false;
    out = int_bits(d, kind);
    return true;
}
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

const Value* value_at(const Value& v, std::string_view path) {
    const Value* at = &v;
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        const std::string_view part = path.substr(0, dot);
        if (at->type() == core::json::Type::Array) {
            std::size_t i = 0;
            if (std::from_chars(part.data(), part.data() + part.size(), i).ec != std::errc() || i >= at->as_array().size()) return nullptr;
            at = &at->as_array()[i];
        } else at = at->find(part);
        path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    }
    return at;
}

struct FieldMenuContext {
    Session* session = nullptr;
    std::vector<scene::LocalId> ids;  // none: the scene's own values, which have a menu in Play alone
    std::function<std::vector<ui::MenuItem>(const std::string&)> custom_menu;
    std::map<std::string, FieldDiagnostics> diagnostics{};
    const FieldDiagnostics& errors(const std::string& component) {
        auto [it, first] = diagnostics.try_emplace(component);
        if (first && session && !ids.empty()) it->second = invalid_fields(*session, ids, component);
        return it->second;
    }
};
FieldMenuContext& field_menu_ctx() { static FieldMenuContext ctx; return ctx; }
struct FieldMenuScope {
    FieldMenuContext prev;
    FieldMenuScope(Session& s, std::vector<scene::LocalId> ids, std::function<std::vector<ui::MenuItem>(const std::string&)> custom = {}) : prev(field_menu_ctx()) {
        field_menu_ctx() = FieldMenuContext{&s, std::move(ids), std::move(custom)};
    }
    ~FieldMenuScope() { field_menu_ctx() = std::move(prev); }
};

// What this Play changed of a value of the objects, or of the scene itself.
Session::PlayMarks played_marks(const Session& s, const std::vector<scene::LocalId>& ids, std::string_view type, std::string_view field = {}) {
    if (ids.empty()) return s.play_marks({}, type, field);
    Session::PlayMarks all;
    for (const scene::LocalId id : ids) {
        Session::PlayMarks one = s.play_marks(id, type, field);
        all.value = all.changed == 0 ? std::move(one.value) : std::string();
        all.changed += one.changed;
        all.kept += one.kept;
    }
    return all;
}
std::string played_text(const Session::PlayMarks& m) {
    const std::string what = m.value.empty() ? std::to_string(m.changed) + " values changed in Play" : "changed in Play to " + m.value;
    if (m.kept == m.changed) return what + ", kept after Stop";
    return what + (m.kept == 0 ? std::string(", lost on Stop unless kept: right-click, Keep After Stop") : ", " + std::to_string(m.kept) + " of them kept after Stop");
}
// The mark of a changed value on what shows it: `part` names the element's kind in the theme.
void mark_played(ui::Element& e, const Session::PlayMarks& m, const std::string& part, const std::string& tip) {
    if (m.changed == 0) return;
    e.add_class(part + "--" + (m.kept == m.changed ? "kept" : "played"));
    e.set_attribute("tooltip", tip.empty() ? played_text(m) : tip + " (" + played_text(m) + ")");
}

ui::Element& field_row(ui::Element& parent, const FieldRef& f) {
    ui::Element& row = add_child(parent, "VisualElement", "field-" + f.component + "-" + f.path,
                                 f.overridden ? "jage-field jage-field--override" : "jage-field");
    if (f.read_only) row.add_class("jage-field--readonly");
    ui::Element& label = add_child(row, "Label", "", f.overridden ? "jage-field__label jage-field__label--override" : "jage-field__label", f.label.empty() ? readable_label(f.field->name) : f.label);
    // the tooltip names the identifier the CLI, MCP and docs use, then the field's doc
    const std::string tip = std::string(f.field->name) + (f.field->doc.empty() ? std::string() : ": " + std::string(f.field->doc));
    label.set_attribute("tooltip", tip);
    if (f.read_only && f.component == "Sky" && (f.path == "sun_azimuth" || f.path == "sun_peak_elevation")) {
        row.set_enabled(false);
        return row;
    }
    FieldMenuContext& ctx = field_menu_ctx();
    if (ctx.session != nullptr && ctx.custom_menu && !f.component.empty() && !f.path.empty()) {
        Session* s_ptr = ctx.session;
        auto build_menu = ctx.custom_menu;
        const std::string fpath = f.path;
        auto open_menu = [s_ptr, build_menu, fpath](ui::Element& el, const ui::PointerEvent& at) {
            if (el.document() == nullptr) return;
            std::vector<ui::MenuItem> items = build_menu(fpath);
            if (!items.empty()) el.document()->menu().open_at(at.x, at.y, held_menu(*s_ptr, std::move(items)));
        };
        row.set_picking(true);
        row.on_context_menu = open_menu;
        label.set_picking(true);
        label.on_context_menu = open_menu;
    } else if (ctx.session != nullptr && (!ctx.ids.empty() || ctx.session->play_document() != nullptr) && !f.component.empty() && !f.path.empty()) {
        const Session::PlayMarks marks = played_marks(*ctx.session, ctx.ids, f.component, f.path);
        mark_played(row, marks, "jage-field", {});
        mark_played(label, marks, "jage-field__label", tip);
        Session* s_ptr = ctx.session;
        const std::vector<scene::LocalId> ids = ctx.ids;
        const std::string comp = f.component;
        const std::string fpath = f.path;
        const bool ov = f.overridden;
        auto open_menu = [s_ptr, ids, comp, fpath, ov](ui::Element& el, const ui::PointerEvent& at) {
            if (el.document() == nullptr) return;
            el.document()->menu().open_at(at.x, at.y, held_menu(*s_ptr, inspector_field_menu_items(*s_ptr, ids, comp, fpath, ov)));
        };
        row.set_picking(true);
        row.on_context_menu = open_menu;
        label.set_picking(true);
        label.on_context_menu = open_menu;
    }
    if (ctx.session && !ctx.ids.empty()) {
        const auto& errors = ctx.errors(f.component);
        if (const auto it = errors.find(f.path); it != errors.end()) {
            const auto& error = it->second;
            row.toggle_class("jage-field--invalid", true);
            row.set_attribute("invalid", "true");
            row.set_attribute("tooltip", error);
            label.set_attribute("tooltip", tip + "\n" + error);
        }
    }
    return row;
}

// a field valued by a project table (schema choices): its names in table order with their values, empty without a project
std::vector<std::pair<std::string, std::int64_t>> field_choices(const schema::Field& field);

// A slider over more than three decades moves along the logarithm: an end at 0 counts from the step, else from 0.01.
struct SliderScale {
    bool log = false;
    double min = 0, span = 1, decades = 0;
    [[nodiscard]] double to_slider(double v) const { return log ? std::log10(1 + std::clamp((v - min) / span, 0.0, 1.0) * (std::pow(10.0, decades) - 1)) / decades : v; }
    [[nodiscard]] double from_slider(double t) const { return log ? min + (std::pow(10.0, std::clamp(t, 0.0, 1.0) * decades) - 1) / (std::pow(10.0, decades) - 1) * span : t; }
};
SliderScale slider_scale(const schema::Field& field) {
    SliderScale sc;
    sc.min = field.min;
    sc.span = field.max - field.min;
    const double unit = field.has_step && field.step > 0 ? field.step : field.min > 0 ? field.min : 0.01;
    if (sc.span <= 0 || unit <= 0) return sc;
    sc.decades = std::log10(sc.span / unit);
    sc.log = sc.decades > 3;
    return sc;
}

// A number wider than its box shows a shortened text (fit_numbers); the full one comes back on focus and is what a commit reads.
void attach_number_fit(ui::Element& text, const std::string& calm = {}) {
    const std::string full(text.text());
    text.set_attribute("data-number", full);
    if (!calm.empty()) text.set_attribute("data-calm", calm);
    if (!calm.empty() && calm != full) { text.set_attribute("data-short", calm); text.set_attribute("tooltip", full); text.set_text(calm); }
    text.on_focus = [](ui::Element& e) { if (const std::string full = e.attribute("data-number"); !e.attribute("data-short").empty() && e.text() == e.attribute("data-short")) e.set_text(full); };
}
std::string number_full_text(const ui::Element& e) {
    const std::string shown(e.text());
    return !e.attribute("data-short").empty() && shown == e.attribute("data-short") ? e.attribute("data-number") : shown;
}
// numbers: a text field, a slider when the schema gives a range, and a scrub drag on the label; a choices field a dropdown
Session* g_picker_session = nullptr;  // the session the inspector was built for (pickers, colour picker)
PickerScope* g_picker_scope = nullptr;  // of the panel that is being built
std::atomic<std::size_t> g_row_fields{0};  // list-entry fields their rows hold
// The text of a mask: Nothing, Everything, the names of up to three set bits (an unnamed bit as Layer n), else Mixed with the count.
std::string mask_text(std::uint64_t bits, const std::array<std::string, 32>& names) {
    if (bits == 0) return "Nothing";
    if ((bits & 0xFFFFFFFFull) == 0xFFFFFFFFull) return "Everything";
    if (const int set = std::popcount(bits); set > 3) return "Mixed (" + std::to_string(set) + " layers)";
    std::string out;
    for (std::size_t i = 0; i < 32; ++i) {
        if ((bits & (1ull << i)) == 0) continue;
        if (!out.empty()) out += ", ";
        out += names[i].empty() ? "Layer " + std::to_string(i) : names[i];
    }
    return out;
}
// a layer mask: a button with the mask's text whose menu holds Nothing, Everything and a check per named bit; each choice one step
void build_mask(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    std::array<std::string, 32> names;
    names[0] = "Default";
    if (g_picker_session != nullptr && f.field->choices == "render_layers") names = render_layer_names(*g_picker_session);
    const std::uint64_t bits = f.value.is_number() ? static_cast<std::uint64_t>(f.value.as_int()) & 0xFFFFFFFFull : 0;
    ui::Element& button = add_child(row, "Button", "", "jage-field__value jage-grow jage-mask-field");
    add_child(button, "Label", "", "jage-dropdown__label jage-mask-field__label", mask_text(bits, names)).set_picking(false);
    add_child(button, "VisualElement", "", "jage-dropdown__arrow").set_picking(false);
    button.set_attribute("data-mask", std::to_string(bits));
    button.set_attribute("tooltip", "bits " + std::to_string(bits));
    button.set_enabled(!f.read_only);
    button.on_click = [f, commit, names, bits](ui::Element& e) {
        ui::Document* doc = e.document();
        if (doc == nullptr) return;
        std::vector<ui::MenuItem> items;
        const auto item = [&](std::string name, std::string text, bool checked, std::uint64_t next) {
            ui::MenuItem m;
            m.name = std::move(name);
            m.text = std::move(text);
            m.checked = checked;
            m.run = [f, commit, next] { commit(f, int_value(f, static_cast<std::int64_t>(next)), false); };
            items.push_back(std::move(m));
        };
        item("mask-nothing", "Nothing", bits == 0, 0);
        item("mask-everything", "Everything", bits == 0xFFFFFFFFull, 0xFFFFFFFFull);
        items.push_back(ui::MenuItem::line());
        for (std::size_t i = 0; i < names.size(); ++i)
            if (!names[i].empty() || (bits & (1ull << i)) != 0) item("mask-bit-" + std::to_string(i), names[i].empty() ? "Layer " + std::to_string(i) : names[i], (bits & (1ull << i)) != 0, bits ^ (1ull << i));
        doc->menu().open(e.box().world, std::move(items));
    };
}

// The label scrub in progress: the field it changes, the pointer's last x, the value before rounding and limits, and whether it moved.
struct LabelScrub { std::string field; float last_x = 0; double value = 0; bool moved = false; };  // moved: a later step joins the first one's undo step
LabelScrub& label_scrub() { static LabelScrub scrub; return scrub; }

// Multiply the two halves by ten until the binary fraction has no remainder.
std::string phase_text(std::uint64_t bits) {
    if (bits == 0) return "0";
    std::string text = "0.";
    while (bits != 0) {
        const std::uint64_t low = (bits & 0xFFFFFFFFu) * 10;
        const std::uint64_t high = (bits >> 32) * 10 + (low >> 32);
        text.push_back(static_cast<char>('0' + (high >> 32)));
        bits = (high << 32) | (low & 0xFFFFFFFFu);
    }
    return text;
}

// Recover all 64 bits from a displayed decimal, including those below a double's precision.
bool read_phase(std::string_view text, std::uint64_t base, std::uint64_t& bits) {
    if (text.starts_with("0.") && text.size() > 2 && text.size() <= 66 && text.find_first_not_of("0123456789", 2) == std::string_view::npos) {
        std::string digits(text.substr(2));
        bits = 0;
        for (int i = 0; i < 64; ++i) {
            unsigned carry = 0;
            for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
                const unsigned n = 2u * static_cast<unsigned>(*it - '0') + carry;
                *it = static_cast<char>('0' + n % 10);
                carry = n / 10;
            }
            bits = (bits << 1) | carry;
        }
        if (digits.front() >= '5' && bits != UINT64_MAX) ++bits;
        return true;
    }
    double v = 0;
    if (!parse_num(text, core::fraction_of(base), v) || !std::isfinite(v)) return false;
    bits = core::loop_fraction(v);
    return true;
}

void build_number(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    if (f.field->mask) { build_mask(parent, f, commit); return; }
    if (!f.field->choices.empty()) {
        std::vector<std::pair<std::string, std::int64_t>> items = field_choices(*f.field);
        if (!items.empty()) {
            ui::Element& row = field_row(parent, f);
            const std::int64_t current = f.value.is_number() ? f.value.as_int() : 0;
            // a value the table does not hold stays visible as itself (a removed sorting layer's id draws as Default)
            if (std::none_of(items.begin(), items.end(), [current](const auto& it) { return it.second == current; })) items.emplace_back(std::to_string(current) + " (not in the table)", current);
            std::string names;
            std::size_t selected = 0;
            for (std::size_t i = 0; i < items.size(); ++i) { ui::append_choice(names, items[i].first); if (items[i].second == current) selected = i; }
            ui::Element& dd = add_child(row, "Dropdown", "", "jage-field__value jage-grow");
            dd.set_attribute("choices", names);
            dd.set_selected_index(selected);
            dd.set_enabled(!f.read_only);
            dd.on_change = [f, commit, items](ui::Element& e) { if (e.selected_index() < items.size()) commit(f, int_value(f, items[e.selected_index()].second), false); };
            return;
        }
    }
    ui::Element& row = field_row(parent, f);
    const bool integer = f.field->kind != schema::Kind::F32 && f.field->kind != schema::Kind::F64;
    const bool phase = f.field->loop_fraction && f.field->kind == schema::Kind::U64;
    const auto shown = phase ? phase_text(f.value.as_uint()) : integer ? int_text(f.value, f.field->kind) : num_text(f.value.as_double(), f.field->kind == schema::Kind::F64);
    ui::Element& text = add_child(row, "TextField", "", "jage-field__value jage-grow", shown);
    text.set_enabled(!f.read_only);
    attach_number_fit(text, integer ? std::string() : num_calm(f.value.as_double(), f.field->kind == schema::Kind::F64));
    const bool is_int = integer && !phase;
    // the text the value stands for: confirming it commits nothing
    text.on_change = [f, commit, is_int, phase, last = std::make_shared<std::string>(number_full_text(text))](ui::Element& e) {
        const std::string typed = number_full_text(e);
        if (f.mixed == 0 && typed == *last) return;
        *last = typed;
        if (phase) {
            std::uint64_t bits = 0;
            if (read_phase(typed, f.value.as_uint(), bits)) commit(f, Value(bits), false);
            return;
        }
        if (is_int) {
            std::int64_t i = 0;
            if (parse_int(typed, f.field->kind, f.value.as_double(), i)) commit(f, int_value(f, i), false);
            return;
        }
        double v;
        if (!parse_num(typed, f.value.as_double(), v)) return;
        if (f.field->has_min) v = std::max(v, f.field->min);
        if (f.field->has_max) v = std::min(v, f.field->max);
        commit(f, Value(v), false);
    };
    if (f.field->has_min && f.field->has_max) {
        ui::Element& slider = add_child(row, "Slider", "", "jage-field__slider");
        const SliderScale scale = slider_scale(*f.field);
        slider.set_attribute("low", scale.log ? "0" : num_text(f.field->min, true));
        slider.set_attribute("high", scale.log ? "1" : num_text(f.field->max, true));
        if (scale.log) slider.set_attribute("data-scale", "log");
        slider.set_attribute("data-min", num_text(f.field->min, true));
        slider.set_attribute("data-max", num_text(f.field->max, true));
        slider.set_value(scale.to_slider(f.value.as_double()));
        slider.set_enabled(!f.read_only);
        // a drag is one undo step: its first change starts the step, the changes while the press lasts join it
        auto fresh = std::make_shared<bool>(false);
        slider.on_pointer_trickle = [fresh](ui::Element&, ui::PointerEventRef& ev) { if (ev.kind == "down") *fresh = true; };
        slider.on_change = [f, commit, is_int, fresh, scale](ui::Element& e) {
            const double raw = scale.from_slider(e.value());
            const double v = f.field->has_step && f.field->step > 0 ? std::round(raw / f.field->step) * f.field->step : raw;
            const bool merge = e.has_pseudo(ui::Pseudo::Active) && !*fresh;
            *fresh = false;
            commit(f, is_int ? int_value(f, int_bits(v, f.field->kind)) : Value(v), merge);
        };
    }
    // scrub: drag the label horizontally; the drag's state outlives the label, which a commit builds again
    ui::Element* label = row.child(0);
    label->set_picking(true);
    if (!f.read_only) label->add_class("jage-field__label--scrub");
    const std::string key = f.component + "/" + f.path;
    label->on_pointer = [f, commit, is_int, key, phase](ui::Element&, const ui::PointerEventRef& ev) {
        if (f.read_only) return;
        LabelScrub& scrub = label_scrub();
        if (ev.kind == "down") { if (ev.button != static_cast<int>(ui::PointerButton::Left)) return; scrub = LabelScrub{key, ev.x, phase ? core::fraction_of(f.value.as_uint()) : f.value.as_double(), false}; return; }
        if (ev.kind == "up" || ev.kind == "cancel") { if (scrub.field == key) scrub.field.clear(); return; }
        if (ev.kind == "move" && scrub.field == key) {
            const double step = f.field->has_step && f.field->step > 0 ? f.field->step : (is_int ? 1.0 : 0.1);
            scrub.value += static_cast<double>(ev.x - scrub.last_x) * step * (ev.shift ? 10.0 : 1.0);
            scrub.last_x = ev.x;
            double v = scrub.value;
            if (f.field->has_min) v = std::max(v, f.field->min);
            if (f.field->has_max) v = std::min(v, f.field->max);
            commit(f, phase ? Value(core::loop_fraction(v)) : is_int ? int_value(f, int_bits(v, f.field->kind)) : Value(v), scrub.moved);
            scrub.moved = true;
        }
    };
}

void build_vector(ui::Element& parent, const FieldRef& f, const FieldCommit& commit, int components, bool quaternion_as_euler, bool precise = false) {
    ui::Element& row = field_row(parent, f);
    row.add_class("jage-field--vector");
    static constexpr const char* axes[] = {"X", "Y", "Z", "W"};
    static constexpr const char* axis_classes[] = {"jage-axis--x", "jage-axis--y", "jage-axis--z", "jage-axis--w"};
    std::vector<double> values(static_cast<std::size_t>(components), 0.0);
    if (f.value.type() == core::json::Type::Array) { const Array& a = f.value.as_array(); for (std::size_t i = 0; i < values.size() && i < a.size(); ++i) values[i] = a[i].as_double(); }
    int shown = components;
    std::array<double, 4> q{};
    std::array<double, 3> euler{};
    if (quaternion_as_euler) {
        // the quaternion shows as euler degrees (x pitch, y yaw, z roll)
        q = {values[0], values[1], values[2], values[3]};
        euler = euler_degrees(q[0], q[1], q[2], q[3], precise ? 1e-15 : 1e-6);
        if (g_picker_session != nullptr) {
            EulerShown& was = euler_shown();
            const std::string entity = g_picker_session->active() != nullptr ? g_picker_session->active()->name + "/" + g_picker_session->primary().str() : std::string();
            if (was.entity != entity) was = EulerShown{entity, {}};
            const auto it = was.angles.find(f.component + "/" + f.path);
            if (it != was.angles.end()) euler = euler_near(euler, it->second);
            was.angles[f.component + "/" + f.path] = euler;
        }
        values = {euler[0], euler[1], euler[2], 0};
        shown = 3;
    }
    auto shared = std::make_shared<std::vector<double>>(values);
    // the number each field shows: confirming its text unchanged commits nothing
    auto shown_numbers = std::make_shared<std::vector<double>>(values);
    // the axes beside the held one show newer numbers when something else moved them meanwhile: the commit takes those
    auto texts = std::make_shared<std::vector<std::string>>();
    const auto follow = [shared, shown_numbers, texts](const ui::Element& control, std::size_t own) {
        const ui::Element* const box = control.parent() != nullptr ? control.parent()->parent() : nullptr;
        for (std::size_t k = 0; box != nullptr && k < texts->size() && k < box->child_count(); ++k) {
            if (k == own || box->child(k)->child_count() < 2) continue;
            const std::string now = box->child(k)->child(1)->attribute("data-number");
            double v = 0;
            if (now == (*texts)[k] || !parse_num(now, v)) continue;
            (*texts)[k] = now;
            (*shared)[k] = (*shown_numbers)[k] = v;
        }
    };
    // the axes share one container that wraps under the label in a narrow inspector
    ui::Element& axes_box = add_child(row, "VisualElement", "", "jage-vector");
    for (int i = 0; i < shown; ++i) {
        const std::size_t index = static_cast<std::size_t>(i);
        ui::Element& cell = add_child(axes_box, "VisualElement", "", std::string("jage-axis ") + axis_classes[i]);
        ui::Element& axis_label = add_child(cell, "Label", "", "jage-axis__label", axes[i]);
        axis_label.set_picking(true);
        const std::string axis_key = f.component + "/" + f.path + "/" + axes[i];
        axis_label.on_pointer = [f, commit, shared, shown_numbers, follow, index, quaternion_as_euler, components, axis_key](ui::Element& held, const ui::PointerEventRef& ev) {
            if (f.read_only) return;
            LabelScrub& scrub = label_scrub();
            if (ev.kind == "down") { scrub = LabelScrub{axis_key, ev.x, (*shared)[index], false}; return; }
            if (ev.kind == "up" || ev.kind == "cancel") { if (scrub.field == axis_key) scrub.field.clear(); return; }
            if (ev.kind == "move" && scrub.field == axis_key) {
                const double step = quaternion_as_euler ? 1.0 : (f.field->has_step && f.field->step > 0 ? f.field->step : 0.1);
                scrub.value += static_cast<double>(ev.x - scrub.last_x) * step * (ev.shift ? 10.0 : 1.0);
                scrub.last_x = ev.x;
                follow(held, index);
                (*shown_numbers)[index] = scrub.value;
                (*shared)[index] = scrub.value;
                Array out;
                if (quaternion_as_euler) {
                    euler_shown().angles[f.component + "/" + f.path] = {(*shared)[0], (*shared)[1], (*shared)[2]};
                    for (const double c : quaternion_of({(*shared)[0], (*shared)[1], (*shared)[2]})) out.emplace_back(c);
                } else for (int k = 0; k < components; ++k) out.emplace_back((*shared)[static_cast<std::size_t>(k)]);
                commit(f, Value(std::move(out)), scrub.moved);
                scrub.moved = true;
            }
        };
        const std::string text = !precise ? num_text(values[index]) : quaternion_as_euler ? euler_text(euler, index, q) : num_text_precise(values[index]);
        if (double v = 0; parse_num(text, v)) (*shown_numbers)[index] = v;
        ui::Element& t = add_child(cell, "TextField", "", "jage-axis__value", text);
        const LabelScrub& scrubbed = label_scrub();
        const bool moving = !precise && scrubbed.moved && !scrubbed.field.empty() && scrubbed.field == axis_key;
        // beside the largest component a ten-millionth is rounding; a 32 bit rotation holds a ten-thousandth of a degree
        double most = 0;
        for (int k = 0; k < shown; ++k) most = std::max(most, std::fabs(values[static_cast<std::size_t>(k)]));
        const double calm = quaternion_as_euler ? std::round(values[index] * 1e4) / 1e4 : std::fabs(values[index]) < most * 1e-7 ? 0.0 : values[index];
        attach_number_fit(t, precise ? std::string() : moving ? moving_number(values[index]) : num_calm(calm));
        if (moving) t.set_attribute("data-moving", "1");
        texts->push_back(t.attribute("data-number"));
        t.set_enabled(!f.read_only);
        t.on_change = [f, commit, shared, shown_numbers, follow, index, quaternion_as_euler, components](ui::Element& e) {
            double v;
            if (!parse_num(number_full_text(e), (*shown_numbers)[index], v) || v == (*shown_numbers)[index]) return;
            follow(e, index);
            (*shown_numbers)[index] = v;
            (*shared)[index] = v;
            Array out;
            if (quaternion_as_euler) {
                euler_shown().angles[f.component + "/" + f.path] = {(*shared)[0], (*shared)[1], (*shared)[2]};
                for (const double c : quaternion_of({(*shared)[0], (*shared)[1], (*shared)[2]})) out.emplace_back(c);
            } else for (int k = 0; k < components; ++k) out.emplace_back((*shared)[static_cast<std::size_t>(k)]);
            commit(f, Value(std::move(out)), false);
        };
    }
}

// ECEF x, y, z plus latitude, longitude, height on WGS84 (suppressed in Flat worlds)
void build_ecef(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    build_vector(parent, f, commit, 3, false, true);
    if (!f.field->ecef || f.space == scene::WorldSpace::Flat) return;
    core::Vec3d e;
    if (f.value.type() == core::json::Type::Array && f.value.as_array().size() == 3) { const Array& a = f.value.as_array(); e = {a[0].as_double(), a[1].as_double(), a[2].as_double()}; }
    const core::geo::Geodetic g = core::geo::to_geodetic(e);
    ui::Element& row = add_child(parent, "VisualElement", "field-" + f.component + "-" + f.path + "-geodetic", "jage-field jage-field--vector");
    add_child(row, "Label", "", "jage-field__label", "Geodetic");
    ui::Element& axes_box = add_child(row, "VisualElement", "", "jage-vector");
    auto shared = std::make_shared<core::geo::Geodetic>(g);
    static constexpr const char* names[] = {"lat", "lon", "h"};
    static constexpr const char* classes[] = {"jage-axis--x", "jage-axis--y", "jage-axis--z"};
    const double values[] = {g.lat, g.lon, g.height};
    for (int i = 0; i < 3; ++i) {
        ui::Element& cell = add_child(axes_box, "VisualElement", "", std::string("jage-axis ") + classes[i]);
        add_child(cell, "Label", "", "jage-axis__label", names[i]);
        char text[48];
        std::snprintf(text, sizeof text, i < 2 ? "%.9f" : "%.4f", values[i]);  // 1e-9 degree is 0.1 mm
        auto shown_number = std::make_shared<double>(values[i]);
        if (double v = 0; parse_num(text, v)) *shown_number = v;
        ui::Element& field = add_child(cell, "TextField", "", "jage-axis__value", text);
        field.set_enabled(!f.read_only);
        field.on_change = [f, commit, shared, shown_number, i](ui::Element& el) {
            double v;
            if (!parse_num(el.text(), *shown_number, v) || v == *shown_number) return;
            *shown_number = v;
            if (i == 0) shared->lat = std::clamp(v, -90.0, 90.0);
            else if (i == 1) shared->lon = v;
            else shared->height = v;
            const core::Vec3d ecef = core::geo::to_ecef(*shared);
            Array out;
            out.emplace_back(ecef.x);
            out.emplace_back(ecef.y);
            out.emplace_back(ecef.z);
            commit(f, Value(std::move(out)), false);
        };
    }
}

void build_bool(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) { ui::Element& row = field_row(parent, f); ui::Element& t = add_child(row, "Toggle", "", "jage-field__value"); t.set_checked(f.value.as_bool()); t.set_enabled(!f.read_only); t.on_change = [f, commit](ui::Element& e) { commit(f, Value(e.checked()), false); }; }
void build_text(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) { ui::Element& row = field_row(parent, f); ui::Element& t = add_child(row, "TextField", "", "jage-field__value jage-grow", f.value.type() == core::json::Type::String ? f.value.as_string() : core::json::write(f.value)); t.set_enabled(!f.read_only); t.on_change = [f, commit](ui::Element& e) { commit(f, Value(e.text()), false); }; }
void build_color(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    row.add_class("jage-field--color");
    // one wide swatch: the colour, the intensity written on it, the alpha as a thin bar below
    ui::Element& swatch = add_child(row, "VisualElement", "color-swatch-" + f.component + "-" + f.path, "jage-field__value jage-grow jage-color-field");
    ui::Element& fill = add_child(swatch, "VisualElement", "", "jage-color-field__fill");
    ui::Element& intensity = add_child(fill, "Label", "", "jage-color-field__intensity");
    ui::Element& track = add_child(swatch, "VisualElement", "", "jage-color-field__alpha-track");
    ui::Element& alpha = add_child(track, "VisualElement", "", "jage-color-field__alpha");
    for (ui::Element* e : {&fill, &intensity, &track, &alpha}) e->set_picking(false);
    paint_color_field(fill, alpha, intensity, f.value, f.field == nullptr || hdr_field(*f.field));
    if (f.mixed != 0) intensity.set_text("-");
    attach_color_picker(row, swatch, f, commit, g_picker_session);
}
void build_enum(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    const schema::Type* et = schema::find_type(f.field->type);
    std::string choices;
    std::size_t selected = 0, i = 0;
    const std::string current = f.value.type() == core::json::Type::String ? f.value.as_string() : std::string();
    if (et != nullptr) for (const schema::EnumEntry& e : et->enum_entries) { ui::append_choice(choices, e.name); if (e.name == current || (f.value.type() != core::json::Type::String && e.value == f.value.as_int())) selected = i; ++i; }
    ui::Element& dd = add_child(row, "Dropdown", "", "jage-field__value jage-grow");
    dd.set_attribute("choices", choices);
    dd.set_selected_index(selected);
    dd.set_enabled(!f.read_only);
    dd.on_change = [f, commit, et](ui::Element& e) { if (et != nullptr && e.selected_index() < et->enum_entries.size()) commit(f, Value(std::string(et->enum_entries[e.selected_index()].name)), false); };
}
// --- pickers: a filtered list of the project's candidates under the field ------------------------

constexpr float kPickerRow = 22;  // --row-h

std::vector<std::pair<std::string, std::int64_t>> field_choices(const schema::Field& field) {
    std::vector<std::pair<std::string, std::int64_t>> out;
    if (field.choices != "sorting_layers" || g_picker_session == nullptr || !g_picker_session->has_project()) return out;
    for (const auto project_sprites = renderer::project_sprite_settings(g_picker_session->project()->settings()); const renderer::SortingLayer& l : project_sprites.sorting_layers)
        out.emplace_back(l.name, static_cast<std::int64_t>(l.id));
    return out;
}

std::string lower(std::string_view s) { std::string r(s); for (char& c : r) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return r; }

std::string asset_stem(const std::string& path);
// the Project window's order: names without case and numbers by value, then the folder
void sort_paths(std::vector<PickerItem>& items) {
    std::vector<std::pair<std::string, PickerItem>> keyed;
    keyed.reserve(items.size());
    for (PickerItem& i : items) { std::string key = text::natural_path_key(i.label) + '\0' + text::natural_path_key(i.detail); keyed.emplace_back(std::move(key), std::move(i)); }
    std::ranges::sort(keyed, [](const auto& a, const auto& b) { return a.first < b.first; });
    for (std::size_t i = 0; i < keyed.size(); ++i) items[i] = std::move(keyed[i].second);
}

std::string thumb_for_record(const assets::AssetRecord& r) {
    return r.kind == assets::Kind::Texture ? "asset:" + r.path : std::string();
}
PickerItems asset_items(Session& s, const FieldRef& f) {
    PickerItems out;
    assets::Database* db = s.assets();
    if (db == nullptr) { out.hint = "no project"; return out; }
    // the tag "sprite" (manual 46): sprites as <path>#<name>, a Single texture's own id, and the pictures the pick makes one
    if (f.field->type == core::fnv1a64("sprite")) {
        const auto manifest = db->manifest_snapshot();
        for (const assets::AssetRecord& r : db->records()) {
            const std::string thumb = thumb_for_record(r);
            const std::string kind(assets::kind_name(r.kind));
            std::size_t sprites = 0;
            for (const assets::SubAsset& sub : r.subassets)
                if (sub.name.starts_with("sprite:")) { out.items.push_back(PickerItem{sub.id.str(), r.path + "#" + sub.name.substr(7), r.path + "#" + sub.name, kind, thumb}); ++sprites; }
            const core::json::Value* table = r.metadata.find("sprites");
            const core::json::Value* mode = table != nullptr ? table->find("mode") : nullptr;
            if (sprites == 1 && mode != nullptr && mode->type() == core::json::Type::String && mode->as_string() == "single") out.items.push_back(PickerItem{r.id.str(), r.path, r.path, kind, thumb});
            else if (sprites == 0 && becomes_sprite(r, manifest.get())) out.items.push_back(PickerItem{r.id.str(), r.path, r.path + " (a picture: picking it makes it a sprite)", kind, thumb});
        }
        sort_paths(out.items);
        if (out.items.empty()) out.hint = "no pictures in the project: put a PNG into its assets folder";
        return out;
    }
    // the UI's tags narrow by the path's ending: their files import as data and stylesheet kinds that other files share
    static constexpr std::pair<std::string_view, std::string_view> kEndings[] = {{"ui_markup", ".xml"}, {"stylesheet", ".uss"}, {"panel_settings", ".panel.json"}, {"diffusion-profile", ".diffusion.json"}};
    for (const auto& [tag, ending] : kEndings) {
        if (core::fnv1a64(tag) != f.field->type) continue;
        for (const assets::AssetRecord& r : db->records()) if (r.path.ends_with(ending)) out.items.push_back(PickerItem{r.id.str(), asset_stem(r.path), r.path, std::string(assets::kind_name(r.kind)), thumb_for_record(r)});
        sort_paths(out.items);
        if (out.items.empty()) out.hint = "no " + std::string(ending) + " files in the project";
        return out;
    }
    // the tag "light_profile": the IES files, whatever the case of their ending
    if (f.field->type == core::fnv1a64("light_profile")) {
        for (const assets::AssetRecord& r : db->records()) if (assets::is_light_profile_path(r.path)) out.items.push_back(PickerItem{r.id.str(), asset_stem(r.path), r.path, "light profile", {}});
        sort_paths(out.items);
        if (out.items.empty()) out.hint = "no .ies files in the project";
        return out;
    }
    // the tag "impulse_response": audio assets whose manifest settings carry that role
    if (f.field->type == core::fnv1a64("impulse_response")) {
        const auto manifest = db->manifest_snapshot();
        for (const assets::AssetRecord& r : db->records()) {
            const assets::ManifestEntry* me = r.kind == assets::Kind::Audio && manifest != nullptr ? manifest->find(r.id) : nullptr;
            const core::json::Value* role = me != nullptr ? me->settings.find("role") : nullptr;
            if (role != nullptr && role->type() == core::json::Type::String && role->as_string() == "impulse_response") out.items.push_back(PickerItem{r.id.str(), asset_stem(r.path), r.path, "audio", {}});
        }
        sort_paths(out.items);
        if (out.items.empty()) out.hint = "no audio asset has the role impulse_response: set it in the asset's inspector";
        return out;
    }
    // the tags of JAGE's own files and of a model's parts: only those, by name, the path as the tooltip
    struct TagFiles { std::string_view tag, ending, part; };
    static constexpr TagFiles kFiles[] = {{"mesh", "", "mesh:"}, {"material", ".material.json", "material:"}, {"prefab", ".prefab", ""}, {"scene", ".scene", ""}, {"anim_graph", ".animgraph.json", ""},
        {"avatar", ".avatar.json", ""}, {"clip", ".clip.json", "clip:"}, {"particles", ".particles.json", ""}, {"vfxgraph", ".vfxgraph.json", ""}, {"point_cache", ".pointcache", ""}, {"sound_group", ".soundgroup.json", ""}, {"audio_mixer", ".mixer.json", ""}, {"surface_table", ".surfacetable.json", ""}, {"effect_chain", ".effectchain.json", ""},
        {"cloth", ".cloth.json", ""}, {"volume-profile", ".volume.json", ""}, {"render_texture", ".rendertexture.json", ""}, {"reflection_probe", ".probe", ""}, {"physics_material", ".physicsmaterial.json", ""},
        {"pose_database", ".posedb.json", ""}, {"avatar_mask", ".avatarmask.json", ""}, {"move_modifier", ".movemod.json", ""}, {"tileset", ".tileset.json", ""}};
    for (const TagFiles& t : kFiles) {
        if (core::fnv1a64(t.tag) != f.field->type) continue;
        for (const assets::AssetRecord& r : db->records()) {
            const std::string kind(assets::kind_name(r.kind)), thumb = thumb_for_record(r);
            if (!t.ending.empty() && r.path.ends_with(t.ending)) out.items.push_back(PickerItem{r.id.str(), asset_stem(r.path), r.path, kind, thumb});
            if (t.part.empty()) continue;
            for (const assets::SubAsset& sub : r.subassets)
                if (sub.name.starts_with(t.part)) out.items.push_back(PickerItem{sub.id.str(), sub.name.substr(t.part.size()) + " (" + asset_stem(r.path) + ")", r.path + "#" + sub.name, kind, thumb});
        }
        sort_paths(out.items);
        if (out.items.empty()) out.hint = "no " + asset_tag_title(f.field->type) + " in the project";
        return out;
    }
    // a tag that names an asset kind ("texture", "model") narrows the list to that kind; a tag JAGE does not know lists every asset
    bool narrow = false;
    for (int k = 0; k <= static_cast<int>(assets::Kind::Other); ++k) narrow = narrow || core::fnv1a64(assets::kind_name(static_cast<assets::Kind>(k))) == f.field->type;
    for (const assets::AssetRecord& r : db->records())
        if (!narrow || core::fnv1a64(assets::kind_name(r.kind)) == f.field->type) out.items.push_back(PickerItem{r.id.str(), asset_stem(r.path), r.path, std::string(assets::kind_name(r.kind)), thumb_for_record(r)});
    sort_paths(out.items);
    if (out.items.empty()) out.hint = "no assets of this type in the project";
    return out;
}

// the entities of the active scene by name, in hierarchy order, the parents' names as the tooltip
PickerItems entity_items(Session& s) {
    PickerItems out;
    OpenDocument* d = s.active();
    if (d == nullptr) { out.hint = "no scene open"; return out; }
    out.items.push_back(PickerItem{"", "None", "no entity", "", {}});
    const scene::Document& doc = *d->doc;
    const std::function<void(scene::LocalId, const std::string&)> walk = [&](scene::LocalId id, const std::string& parents) {
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) return;
        out.items.push_back(PickerItem{id.str(), e->name, parents.empty() ? id.str() : parents + " / " + e->name, "entity", {}});
        for (const scene::LocalId c : e->children) walk(c, parents.empty() ? e->name : parents + " / " + e->name);
    };
    for (const scene::LocalId root : doc.roots()) walk(root, {});
    return out;
}

// the term type a LocalizedAsset tag names, by the tag's text ("texture" and "sprite" are images)
bool tag_names(text::TermType type, std::uint64_t tag) {
    const std::string name = lower(text::term_type_name(type));
    if (core::fnv1a64(name) == tag) return true;
    return type == text::TermType::Image && (tag == core::fnv1a64("texture") || tag == core::fnv1a64("sprite"));
}

PickerItems term_items(Session& s, const FieldRef& f) {
    PickerItems out;
    if (!s.has_project()) { out.hint = "no project"; return out; }
    std::string folder = "localization";  // the project setting "localization" names the folder of the terms (jage loc create <folder> <language>)
    if (const Value* v = s.project()->settings().find("localization"); v != nullptr && v->type() == core::json::Type::String && !v->as_string().empty()) folder = v->as_string();
    text::LocalizationSource source;
    std::string error;
    std::string terms;
    if (const auto root = s.resolved_root(); root == nullptr || !root->inside(folder, terms, error)) { out.hint = "the setting localization names " + folder + ", no folder inside the project"; return out; }
    if (!source.load(terms, error)) { out.hint = "no terms: create the source with jage loc create " + folder + " <language>"; return out; }
    const bool asset = f.field->kind == schema::Kind::LocalizedAsset;
    bool named = false;
    for (const text::TermDefinition& t : source.terms) named = named || (asset && t.type != text::TermType::Text && tag_names(t.type, f.field->type));
    const text::LanguageTable* base = source.table(source.base_language);
    for (const text::TermDefinition& t : source.terms) {
        if (asset ? (t.type == text::TermType::Text || (named && !tag_names(t.type, f.field->type))) : t.type != text::TermType::Text) continue;
        std::string label = t.key;
        if (const text::TermEntry* e = base != nullptr ? base->find(t.key) : nullptr; e != nullptr && !e->value.empty()) label += "  " + e->value.substr(0, 40);
        out.items.push_back(PickerItem{t.key, label, {}, {}, {}});
    }
    if (out.items.empty()) out.hint = "no " + std::string(asset ? "asset" : "text") + " terms in " + folder;
    return out;
}

// A StringId field's picker source from its inspector attributes (picker=audio.bus), empty without one.
std::string picker_source(const schema::Field* field) {
    if (field == nullptr || field->kind != schema::Kind::StringId) return {};
    for (const schema::InspectorItem& item : schema::inspector_items(field->inspector))
        if (item.key == "picker") return std::string(item.value);
    return {};
}

// The buses or snapshots of every mixer document of the project, as the engine loads them, read each time the list opens.
PickerItems mixer_items(Session& s, std::string_view source) {
    PickerItems out;
    if (!s.has_project()) { out.hint = "no project"; return out; }
    const bool buses = source == "audio.bus";
    if (buses) out.items.push_back(PickerItem{"master", "master", "the master bus", {}, {}});
    std::string error;
    for (const std::string& full : asset_files_ending(s, ".mixer.json")) {
        Value doc;
        if (!read_mixer(full, doc, error)) continue;
        const std::string file = full.substr(full.find_last_of('/') + 1);
        if (const Value* list = doc.find(buses ? "buses" : "snapshots"); list != nullptr && list->type() == core::json::Type::Array) {
            for (const Value& entry : list->as_array()) {
                const Value* name = entry.find(buses ? "id" : "name");
                if (name == nullptr || name->type() != core::json::Type::String || name->as_string().empty() || name->as_string() == "master") continue;
                if (std::any_of(out.items.begin(), out.items.end(), [&](const PickerItem& i) { return i.value == name->as_string(); })) continue;
                const Value* parent = entry.find("parent");
                const std::string detail = buses ? "under " + (parent != nullptr && parent->type() == core::json::Type::String ? parent->as_string() : std::string("master")) + " in " + file : "a snapshot of " + file;
                out.items.push_back(PickerItem{name->as_string(), name->as_string(), detail, {}, {}});
            }
        }
    }
    if (out.items.empty()) out.hint = error.empty() ? "no snapshots in the project's mixer documents" : error;
    return out;
}

// The surfaces of every surface table of the project, the default table's first, read each time the list opens.
PickerItems surface_items(Session& s) {
    PickerItems out;
    if (!s.has_project()) { out.hint = "no project"; return out; }
    std::string error;
    std::vector<std::string> tables = asset_files_ending(s, ".surfacetable.json");
    const std::string main = "/" + std::string(audio::kSurfaceTableDocument);
    std::stable_partition(tables.begin(), tables.end(), [&](const std::string& t) { return platform::normalize(t).ends_with(main); });
    for (const std::string& full : tables) {
        Value doc;
        audio::SurfaceTable t;
        if (!read_surface_table(full, doc, error) || !audio::surface_table_from_json(doc, t, error)) continue;
        const std::string file = full.substr(full.find_last_of('/') + 1);
        for (const audio::SurfaceDesc& sd : t.surfaces) {
            if (std::any_of(out.items.begin(), out.items.end(), [&](const PickerItem& i) { return i.value == sd.id; })) continue;
            std::string kinds;
            for (std::size_t k = 0; k < audio::kSurfaceKinds; ++k)
                if (!sd.kinds[k].empty()) kinds += (kinds.empty() ? "" : ", ") + std::string(audio::surface_kind_name(static_cast<audio::SurfaceKind>(k)));
            out.items.push_back(PickerItem{sd.id, sd.id, (sd.id == t.default_surface ? "the default of " : "in ") + file + (kinds.empty() ? std::string() : ": " + kinds), {}, {}});
        }
    }
    if (out.items.empty()) out.hint = error.empty() ? "no surfaces: audio.surface.define or audio.content.add writes the project's surface table" : error;
    return out;
}

// The state an open picker's assets and entities were read from; terms, buses and surfaces lie in files, read when a person opens it.
std::uint64_t picker_revision(const FieldRef& f) {
    if (g_picker_session == nullptr) return 0;
    if (f.field->kind == schema::Kind::AssetRef) return g_picker_session->assets_revision();
    return f.field->kind == schema::Kind::EntityRef ? g_picker_session->version_beyond_values() : 0;
}

// What a picker is opened over: the field's type and value, and with an entry of a list the list.
std::string picker_value(const FieldRef& f, const Value* entries) {
    return std::to_string(static_cast<int>(f.field->kind)) + "|" + std::to_string(f.field->type) + "|" + core::json::write(f.value) + (entries != nullptr ? "|" + core::json::write(*entries) : std::string());
}

// Picker popup below the field row: typed title header, search box, thumbnails/tiles, Clear button, and Up/Down/Enter/Escape navigation.
using PickedShow = std::function<void(const std::string& value)>;
void attach_picker(ui::Element& row, PickedShow show, ui::Element& button, const FieldRef& f, const FieldCommit& commit) {
    auto state = std::make_shared<FieldPicker>();
    ui::Element* row_ptr = &row;
    PickerScope* const scope = PickerScope::current();
    const std::shared_ptr<OpenPickers> kept = scope != nullptr ? scope->pickers : nullptr;
    if (scope != nullptr && scope->list != nullptr && scope->entries == nullptr) scope->entries = std::make_shared<const Value>(*scope->list);
    const std::shared_ptr<const Value> entries = scope != nullptr ? scope->entries : nullptr;
    const std::string field = (scope != nullptr ? scope->card + "|" : std::string()) + f.component + "/" + f.path;
    const std::string id = "picker-" + (scope != nullptr ? scope->panel + "-" : std::string()) + f.component + "-" + f.path;
    button.set_enabled(!f.read_only);
    const auto close_popup = [state, kept]() {
        state->open = false;
        if (kept != nullptr) std::erase_if(kept->open, [&](const OpenPickers::One& one) { return one.picker == state; });
        if (state->popup != nullptr) {
            state->popup->set_inline_property("display", "none");
            state->popup->set_attribute("data-open", "false");
            if (auto* doc = state->popup->document(); doc != nullptr && state->popup->child_count() > 1 && doc->focused() == state->popup->child(1)) doc->focus(nullptr);
        }
    };
    // `was`: the same picker in the panel's build before this one
    const auto open_popup = [state, row_ptr, show, f, commit, kept, entries, field, id, close_popup](FieldPicker* was) {
        if (kept != nullptr) kept->open.push_back(OpenPickers::One{field, picker_value(f, entries.get()), state});
        const std::optional<std::string> lit = was != nullptr && was->active < was->shown.size() ? std::optional(was->items.items[was->shown[was->active]].value) : std::nullopt;
        const std::uint64_t revision = picker_revision(f);
        const bool same = was != nullptr && was->revision == revision;  // with the same text the same rows are found
        state->items = same ? std::move(was->items) : picker_items(f);
        state->shown = same ? std::exchange(was->shown, {}) : std::vector<std::size_t>();
        state->active = same ? was->active : 0;
        state->revision = revision;
        state->typed = was != nullptr ? was->typed : std::string();
        state->chosen = was != nullptr ? was->chosen : std::nullopt;
        state->reveal = was != nullptr && was->reveal;
        const std::string title = picker_title(f);
        const auto pick_value = [show, f, commit, close_popup](const std::string& value) {
            show(value);
            close_popup();
            commit(f, Value(value), false);
        };
        // made anew each time: its rows are those of this moment
        ui::Element* parent = row_ptr->parent();
        if (state->popup != nullptr) (void)parent->remove(state->popup);
        ui::Element& popup = parent->insert(row_ptr->index_in_parent() + 1, ui::make_element("VisualElement"));
        state->popup = &popup;
        state->open = true;
        popup.set_name(id);
        popup.set_attribute("class", "jage-picker");
        popup.set_attribute("data-open", "true");
        ui::Element& head = add_child(popup, "VisualElement", "", "jage-picker__head");
        add_child(head, "Label", "", "jage-picker__title jage-grow", title);
        ui::Element& clear_btn = add_child(head, "Button", id + "-none", "jage-ghost jage-picker__clear", "None");
        clear_btn.set_attribute("tooltip", "Clear reference");
        clear_btn.on_click = [pick_value](ui::Element&) { pick_value(""); };
        ui::Element& close_btn = add_icon_button(head, id + "-close", Icon::Close, "Close picker", "jage-picker__close");
        close_btn.on_click = [close_popup](ui::Element&) { close_popup(); };
        ui::Element* const filter = &add_child(popup, "TextField", id + "-filter", "jage-picker__filter");
        filter->set_attribute("placeholder", "Search " + title + "...");
        ui::Element* const list = &add_child(popup, "ScrollView", id + "-list", "jage-picker__list");
        // the rows the typed text finds; `light`: the value of the row that was lit in the build before
        const auto find_rows = [state](const std::optional<std::string>& light) {
            const std::string needle = lower(state->typed);
            state->shown.clear();
            for (std::size_t i = 0; i < state->items.items.size(); ++i) {
                const PickerItem& item = state->items.items[i];
                if (needle.empty() || lower(item.label).find(needle) != std::string::npos || lower(item.value).find(needle) != std::string::npos || lower(item.detail).find(needle) != std::string::npos ||
                    ui::name_rank(item.label, state->typed) > 0) state->shown.push_back(i);
            }
            const auto row_of = [&](const std::optional<std::string>& value) {
                return static_cast<std::size_t>(std::ranges::find_if(state->shown, [&](std::size_t i) { return value == state->items.items[i].value; }) - state->shown.begin());
            };
            // the row lit before, or one chosen with the arrow keys, stays lit while it is found, else the typed text decides
            if (row_of(state->chosen) == state->shown.size()) state->chosen.reset();
            state->active = row_of(light.has_value() ? light : state->chosen);
            if (state->active == state->shown.size()) {
                state->active = 0;
                for (std::size_t at = 0, best = 0; at < state->shown.size(); ++at)
                    if (const auto rank = static_cast<std::size_t>(ui::name_rank(state->items.items[state->shown[at]].label, state->typed)); rank > best) { best = rank; state->active = at; }
            }
        };
        const auto lay_rows = [state, list, pick_value, id] {
            list->clear_children();
            if (state->shown.empty()) { add_child(*list, "Label", "", "jage-hint", state->items.items.empty() ? state->items.hint : "no match"); return; }
            ui::Element& rows = add_child(*list, "ListView", "", "jage-rows");
            rows.on_bind_row = [state, pick_value, id](ui::Element& entry, std::size_t index) {
                if (index >= state->shown.size()) return;
                const PickerItem& item = state->items.items[state->shown[index]];
                entry.clear_children();
                entry.set_name(id + "-row-" + item.value);  // a press on a row goes on over a build of the panel
                entry.set_text("");
                entry.set_attribute("class", index == state->active ? "jage-picker__row jage-picker__row--active" : "jage-picker__row");
                entry.set_picking(true);
                entry.set_attribute("tooltip", item.detail);
                if (!item.thumbnail.empty()) {
                    ui::Element& img = add_child(entry, "Image", "", "jage-thumb-image");
                    img.set_attribute("src", item.thumbnail);
                    img.set_picking(false);
                } else if (item.kind == "entity") {
                    add_icon(entry, Icon::Entity, "jage-row__icon").set_picking(false);
                } else if (!item.kind.empty()) {
                    add_child(entry, "VisualElement", "", "jage-thumb jage-thumb--" + item.kind).set_picking(false);
                }
                ui::Element& lbl = add_child(entry, "Label", "", "jage-row jage-grow jage-picker__label", item.label);
                lbl.set_picking(false);
                const std::string value = item.value;
                entry.on_click = [pick_value, value](ui::Element&) { pick_value(value); };
                lbl.on_click = [pick_value, value](ui::Element&) { pick_value(value); };
            };
            (void)rows.configure_list(state->shown.size(), kPickerRow);
            if (state->reveal) rows.scroll_to_index(state->active);
            rows.on_geometry_changed = [state](ui::Element&, const ui::Rect&, const ui::Rect&) { state->reveal = false; };
        };
        const auto fill = [state, find_rows, lay_rows](const std::string& typed) {
            state->typed = typed;
            find_rows(std::nullopt);
            state->reveal = true;
            lay_rows();
        };
        filter->set_text(state->typed);
        filter->on_text_changed = [fill](ui::Element& e) { fill(e.text()); };
        filter->on_navigation = [state, fill, pick_value, close_popup](ui::Element& e, ui::NavigationEvent& n) {
            if (n.kind == ui::NavigationEvent::Kind::Cancel) { n.prevented = true; n.stopped = true; close_popup(); return; }
            if (n.kind == ui::NavigationEvent::Kind::Move && !state->shown.empty()) {
                if (n.direction == ui::NavigationDirection::Down) {
                    n.prevented = true; n.stopped = true;
                    state->active = (state->active + 1) % state->shown.size();
                    state->chosen = state->items.items[state->shown[state->active]].value;
                    fill(e.text());
                    return;
                }
                if (n.direction == ui::NavigationDirection::Up) {
                    n.prevented = true; n.stopped = true;
                    state->active = state->active > 0 ? state->active - 1 : state->shown.size() - 1;
                    state->chosen = state->items.items[state->shown[state->active]].value;
                    fill(e.text());
                    return;
                }
            }
            if (n.kind == ui::NavigationEvent::Kind::Submit && !state->shown.empty() && state->active < state->shown.size()) {
                n.prevented = true; n.stopped = true;
                pick_value(state->items.items[state->shown[state->active]].value);
            }
        };
        if (was == nullptr) { fill({}); return; }
        // the list stays as the person scrolled it
        if (!same) {
            find_rows(lit);
            state->reveal = state->reveal || !lit.has_value();
        }
        lay_rows();
    };
    button.on_click = [state, open_popup, close_popup](ui::Element&) {
        if (state->open) { close_popup(); return; }
        open_popup(nullptr);
        if (auto* doc = state->popup->document(); doc != nullptr) doc->focus(state->popup->child(1));
    };
    if (scope == nullptr || f.read_only) return;
    const auto was = std::ranges::find_if(scope->before, [&](const OpenPickers::One& one) { return one.field == field && one.value == picker_value(f, entries.get()); });
    if (was == scope->before.end()) return;
    scope->again.push_back([open_popup, picker = was->picker] { open_popup(picker.get()); });
    scope->before.erase(was);
}

// The entries of a list are being built. An entry's path is only its place, so a picker in one belongs to the whole list as it was.
struct ListEntries {
    explicit ListEntries(const Value& list) : scope(PickerScope::current()), outermost(scope != nullptr && scope->list == nullptr) {
        if (outermost) scope->list = &list;
    }
    ~ListEntries() {
        if (!outermost) return;
        scope->list = nullptr;
        scope->entries.reset();
    }
    ListEntries(const ListEntries&) = delete;
    ListEntries& operator=(const ListEntries&) = delete;
    PickerScope* scope;
    bool outermost;
};

// a payload over a reference field: lit when an item fits, else refused with the reason
void answer_references(const FieldReferences& refs, ui::DragEvent& ev, std::string verb) {
    if (refs.values.empty()) { ev.refused = true; ev.verb = refs.refusal; return; }
    ev.accepted = true;
    ev.verb = std::move(verb);
}
// a drop of references: property.assign on a component field of the target (with the selection where the Inspector edits it), else the field's own commit
bool drop_references(Session* s, const InspectorTarget& target, const FieldRef& f, const FieldCommit& commit, schema::Kind kind, const FieldReferences& refs, bool list, std::optional<std::size_t> index) {
    if (refs.values.empty()) return false;
    const std::vector<std::string> values = list ? refs.values : std::vector<std::string>{refs.values.front()};
    if (s != nullptr && !target.entity.empty() && s->active() != nullptr && reference_field(f.component, f.path)) {
        Array ids, items;
        ids.emplace_back(target.entity);
        if (target.selection) for (const scene::LocalId id : s->selection()) if (id.str() != target.entity) ids.emplace_back(id.str());
        for (const std::string& v : values) items.emplace_back(v);
        Object o{{"ids", Value(std::move(ids))}, {"type", Value(f.component)}, {"field", Value(f.path)}, {kind == schema::Kind::AssetRef ? "assets" : "entities", Value(std::move(items))}};
        if (index.has_value()) o.emplace_back("index", Value(static_cast<std::int64_t>(*index)));
        return s->run("property.assign", Value(std::move(o))).ok;
    }
    if (!list) { commit(f, Value(values.front()), false); return true; }
    Array a = f.value.type() == core::json::Type::Array ? f.value.as_array() : Array{};
    const std::size_t at = std::min(index.value_or(a.size()), a.size());
    for (std::size_t i = 0; i < values.size(); ++i) a.insert(a.begin() + static_cast<std::ptrdiff_t>(at + i), Value(values[i]));
    commit(f, Value(std::move(a)), false);
    return true;
}
// what an entity field shows for the id it holds: the entity's name, None, or Missing with the id
struct EntityFieldName { std::string text, state; };
EntityFieldName entity_field_name(const Value& v) {
    const std::string id = v.type() == core::json::Type::String ? v.as_string() : std::string();
    if (id.empty()) return {"None (Entity)", "none"};
    OpenDocument* d = g_picker_session != nullptr ? g_picker_session->active() : nullptr;
    const scene::Entity* e = d != nullptr ? d->doc->find(scene::LocalId::parse(id)) : nullptr;
    if (e == nullptr) return {"Missing (Entity) " + id, "missing"};
    return {e->name.empty() ? id : e->name, "found"};
}
void show_entity_name(ui::Element& value, const Value& v) {
    const EntityFieldName n = entity_field_name(v);
    value.set_attribute("data-entity-id", v.type() == core::json::Type::String ? v.as_string() : std::string());
    value.set_attribute("data-entity-state", n.state);
    value.set_attribute("tooltip", n.state == "found" ? "entity " + v.as_string() : n.state == "missing" ? "no entity of the scene has the id " + v.as_string() : "no entity set");
    const std::string cls = std::string("jage-asset-field__name jage-grow") + (n.state == "found" ? "" : n.state == "missing" ? " jage-asset-field__name--missing" : " jage-asset-field__name--none");
    if (value.child_count() < 2) { (void)add_child(value, "VisualElement", "", "jage-thumb jage-thumb--entity"); (void)add_child(value, "Label", "", cls, n.text); return; }
    value.child(1)->set_attribute("class", cls);
    value.child(1)->set_text(n.text);
}
void build_entity_ref(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    Session* session = g_picker_session;
    ui::Element& value = add_child(row, "VisualElement", "", "jage-field__value jage-grow jage-asset-field jage-entity-field");
    value.set_picking(true);
    show_entity_name(value, f.value);
    ui::Element* value_ptr = &value;
    const auto select_entity = [session, value_ptr](ui::Element&) {
        const std::string id = value_ptr->attribute("data-entity-id");
        if (session == nullptr || value_ptr->attribute("data-entity-state") != "found" || id.empty()) return;
        Array ids; ids.emplace_back(id);
        (void)session->run("selection.set", obj({{"ids", Value(std::move(ids))}, {"primary", Value(id)}}));
    };
    value.on_click = select_entity;
    ui::Element& pick = add_child(row, "Button", "", "jage-eyedropper jage-asset-picker", "...");
    pick.set_attribute("data-entity-picker", f.component + "/" + f.path);
    pick.set_attribute("tooltip", "pick an entity of the scene");
    ui::Element& target = add_icon_button(row, "", Icon::Focus, "Select referenced entity", "jage-ref-target");
    target.set_attribute("data-entity-target", f.component + "/" + f.path);
    target.set_enabled(value.attribute("data-entity-state") == "found");
    target.on_click = select_entity;
    ui::Element* target_ptr = &target;
    if (session != nullptr && !f.read_only) {
        // an entity of the scene from the Hierarchy; of several the first
        value.on_drag_over = [session](ui::Element&, ui::DragEvent& ev) {
            const FieldReferences refs = field_references(*session, ev.data, schema::Kind::EntityRef, 0);
            answer_references(refs, ev, refs.values.empty() ? std::string() : "Refer to " + refs.names.front());
        };
        const InspectorTarget into = inspector_target();
        value.on_drop = [session, into, f, commit, target_ptr](ui::Element& e, ui::DragEvent& ev) {
            const FieldReferences refs = field_references(*session, ev.data, schema::Kind::EntityRef, 0);
            if (!drop_references(session, into, f, commit, schema::Kind::EntityRef, refs, false, std::nullopt)) return;
            show_entity_name(e, Value(refs.values.front()));
            target_ptr->set_enabled(e.attribute("data-entity-state") == "found");
        };
    }
    attach_picker(row, [value_ptr, target_ptr](const std::string& v) {
        show_entity_name(*value_ptr, Value(v));
        target_ptr->set_enabled(value_ptr->attribute("data-entity-state") == "found");
    }, pick, f, commit);
}
// a localisation term key: the text of the key and a picker over the terms of the source (a LocalizedAsset names the asset type its terms hold)
// A StringId field: its text, and with a picker source the `...` list of its candidates; the value written is the interned text.
void build_string_id(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    const std::string source = picker_source(f.field);
    if (source.empty()) { build_text(parent, f, commit); return; }
    ui::Element& row = field_row(parent, f);
    ui::Element& t = add_child(row, "TextField", "", "jage-field__value jage-grow", f.value.type() == core::json::Type::String ? f.value.as_string() : std::string());
    t.set_attribute("placeholder", source == "audio.bus" ? "master" : source == "audio.surface" ? "the contact's own" : "none");
    t.set_enabled(!f.read_only);
    t.on_change = [f, commit](ui::Element& e) { commit(f, Value(e.text()), false); };
    ui::Element& pick = add_child(row, "Button", "", "jage-term-picker", "...");
    pick.set_attribute("tooltip", source == "audio.bus" ? "pick a bus of the project's mixer" : source == "audio.surface" ? "pick a surface of the project's surface table" : "pick a snapshot of the project's mixer");
    pick.set_attribute("data-picker", f.component + "/" + f.path);
    ui::Element* shown = &t;
    attach_picker(row, [shown](const std::string& v) { shown->set_text(v); }, pick, f, commit);
}
void build_term(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    ui::Element& t = add_child(row, "TextField", "", "jage-field__value jage-grow", f.value.type() == core::json::Type::String ? f.value.as_string() : std::string());
    t.set_attribute("placeholder", "term key");
    t.set_enabled(!f.read_only);
    t.on_change = [f, commit](ui::Element& e) { commit(f, Value(e.text()), false); };
    ui::Element& pick = add_child(row, "Button", "", "jage-term-picker", "...");
    pick.set_attribute("tooltip", "pick a term of the localisation source");
    pick.set_attribute("data-term-picker", f.component + "/" + f.path);
    if (f.field->kind == schema::Kind::LocalizedAsset) pick.set_attribute("data-asset-type", std::to_string(f.field->type));
    ui::Element* shown = &t;
    attach_picker(row, [shown](const std::string& v) { shown->set_text(v); }, pick, f, commit);
}
void build_buffer(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& head = field_row(parent, f);
    const std::size_t n = f.value.type() == core::json::Type::Array ? f.value.as_array().size() : 0;
    add_child(head, "Label", "", "jage-dim", std::to_string(n) + " items");
    ui::Element& add = add_child(head, "Button", "", "jage-list-button", "+");
    add.set_enabled(!f.read_only);
    add.on_change = nullptr;
    add.on_click = [f, commit](ui::Element&) { Array a = f.value.type() == core::json::Type::Array ? f.value.as_array() : Array{}; a.emplace_back(Value()); commit(f, Value(std::move(a)), false); };
    ui::Element& list = add_child(parent, "VisualElement", "", "jage-buffer");
    // a list of references takes assets or entities dropped on its head (added at the end) or between its entries
    Session* session = g_picker_session;
    const schema::Kind kind = f.field->element;
    const bool refs = session != nullptr && !f.read_only && (kind == schema::Kind::AssetRef || kind == schema::Kind::EntityRef);
    const InspectorTarget into = inspector_target();
    const std::uint64_t tag = f.field->type;
    const std::string what = readable_label(f.field->name);
    if (refs) {
        head.set_picking(true);
        head.on_drag_over = [session, kind, tag, what](ui::Element&, ui::DragEvent& ev) {
            const FieldReferences r = field_references(*session, ev.data, kind, tag);
            answer_references(r, ev, r.values.size() == 1 ? "Add " + r.names.front() + " to " + what : "Add " + std::to_string(r.values.size()) + " to " + what);
        };
        head.on_drop = [session, into, f, commit, kind, tag](ui::Element&, ui::DragEvent& ev) { (void)drop_references(session, into, f, commit, kind, field_references(*session, ev.data, kind, tag), true, std::nullopt); };
    }
    if (f.value.type() != core::json::Type::Array) return;
    const Array& items = f.value.as_array();
    const ListEntries entries(f.value);
    for (std::size_t i = 0; i < items.size(); ++i) {
        FieldRef item = f;
        item.path = f.path + "." + std::to_string(i);
        item.value = items[i];
        // entry 0 of a first_is buffer shows the field it is (MeshRenderer.materials[0]: material), edited there
        if (i == 0 && !f.field->first_is.empty()) item.read_only = true;
        const bool structs = f.field->element == schema::Kind::Struct;
        // a struct element is a block: a head with "Element i" and the remove button, its fields as rows below
        ui::Element& block = add_child(list, "VisualElement", "", structs ? "jage-buffer__item jage-buffer__item--struct" : "jage-buffer__item");
        ui::Element& row = structs ? add_child(block, "VisualElement", "", "jage-buffer__head") : block;
        if (structs) {
            add_child(row, "Label", "", "jage-dim jage-grow", "Element " + std::to_string(i));
            if (const schema::Type* nt = schema::find_type(f.field->type)) build_component_widgets(add_child(block, "VisualElement", "", "jage-buffer__body"), *nt, f.component, items[i], nullptr, commit, item.path, {}, f.space);
        } else {
            schema::Field elem = *f.field;
            elem.kind = f.field->element;
            elem.count = 1;
            g_row_fields.fetch_add(1, std::memory_order_relaxed);
            item.own = std::shared_ptr<const schema::Field>(new schema::Field(elem), [](const schema::Field* p) { delete p; g_row_fields.fetch_sub(1, std::memory_order_relaxed); });
            item.field = item.own.get();
            item.label = "Element " + std::to_string(i);
            if (const WidgetBuilder* b = widget_for(elem.kind)) (*b)(row, item, commit);
            if (row.child_count() > 0) row.child(row.child_count() - 1)->add_class("jage-grow");  // the entry's row takes the panel's width
        }
        // the order of a list of blocks can be its meaning (an effect chain): a block moves by one place
        const auto move_to = [&](const char* text, std::size_t to) {
            ui::Element& move = add_child(row, "Button", "", "jage-list-button", text);
            move.set_enabled(!item.read_only);
            move.on_click = [f, commit, i, to](ui::Element&) { Array a = f.value.as_array(); std::swap(a[i], a[to]); commit(f, Value(std::move(a)), false); };
        };
        if (structs && i > 0) move_to("Up", i - 1);
        if (structs && i + 1 < items.size()) move_to("Down", i + 1);
        ui::Element& remove = add_child(row, "Button", "", "jage-list-button", "-");
        remove.set_enabled(!item.read_only);
        remove.on_click = [f, commit, i](ui::Element&) { Array a = f.value.as_array(); a.erase(a.begin() + static_cast<std::ptrdiff_t>(i)); commit(f, Value(std::move(a)), false); };
        if (!refs || structs) continue;
        // the upper quarter of an entry inserts in front of it, the lower one behind it; the field between replaces it
        ui::Element* entry = &block;
        const auto edge = [entry](float y) {
            const ui::Rect box = entry->box().world;
            const float at = (y - box.y) / std::max(1.0f, box.height);
            return at < 0.25f ? 1 : at > 0.75f ? 2 : 0;
        };
        block.visit([&](ui::Element& c) {
            if (&c == entry || !c.on_drag_over) return;
            c.on_drag_over = [inner = c.on_drag_over, edge](ui::Element& e, ui::DragEvent& ev) { if (edge(ev.y) == 0) inner(e, ev); };
        });
        block.set_picking(true);
        const std::string first = f.field->first_is.empty() ? std::string() : readable_label(f.field->first_is);
        block.on_drag_over = [session, kind, tag, edge, i, first](ui::Element&, ui::DragEvent& ev) {
            const int side = edge(ev.y);
            if (!first.empty() && i == 0 && side != 2) { ev.refused = true; ev.verb = "Element 0 is " + first + ": drop behind it"; return; }
            const FieldReferences r = field_references(*session, ev.data, kind, tag);
            const std::string many = r.values.size() == 1 ? r.names.front() : std::to_string(r.values.size());
            answer_references(r, ev, side == 0 ? "Use " + (r.values.empty() ? std::string() : r.names.front()) : "Insert " + many + " at " + std::to_string(side == 2 ? i + 1 : i));
            ev.place = side == 1 ? ui::DropPlace::Before : side == 2 ? ui::DropPlace::After : ui::DropPlace::Into;
        };
        block.on_drop = [session, into, f, item, commit, kind, tag, i](ui::Element&, ui::DragEvent& ev) {
            const FieldReferences r = field_references(*session, ev.data, kind, tag);
            if (ev.place == ui::DropPlace::Into) (void)drop_references(session, into, item, commit, kind, r, false, std::nullopt);
            else (void)drop_references(session, into, f, commit, kind, r, true, ev.place == ui::DropPlace::After ? i + 1 : i);
        };
    }
}

bool registered = false;
void ensure_registered() {
    if (registered) return;
    registered = true;
    for (const schema::Kind k : {schema::Kind::I8, schema::Kind::I16, schema::Kind::I32, schema::Kind::I64, schema::Kind::U8, schema::Kind::U16, schema::Kind::U32, schema::Kind::U64, schema::Kind::F32, schema::Kind::F64}) register_widget(k, &build_number);
    register_widget(schema::Kind::Bool, &build_bool);
    register_widget(schema::Kind::Vec2, [](ui::Element& p, const FieldRef& f, const FieldCommit& c) { build_vector(p, f, c, 2, false); });
    register_widget(schema::Kind::Vec3, [](ui::Element& p, const FieldRef& f, const FieldCommit& c) { build_vector(p, f, c, 3, false); });
    register_widget(schema::Kind::Vec4, [](ui::Element& p, const FieldRef& f, const FieldCommit& c) { build_vector(p, f, c, 4, false); });
    register_widget(schema::Kind::Quat, [](ui::Element& p, const FieldRef& f, const FieldCommit& c) { build_vector(p, f, c, 4, true); });
    register_widget(schema::Kind::Vec3d, &build_ecef);  // plain double vectors, with the geodetic row for ECEF fields
    register_widget(schema::Kind::Quatd, [](ui::Element& p, const FieldRef& f, const FieldCommit& c) { build_vector(p, f, c, 4, true, true); });
    register_widget(schema::Kind::Color, &build_color);
    register_widget(schema::Kind::StringId, &build_string_id);
    register_widget(schema::Kind::Enum, &build_enum);
    register_widget(schema::Kind::EntityRef, &build_entity_ref);
    register_widget(schema::Kind::AssetRef, &build_asset_field);
    register_widget(schema::Kind::LocalizedString, &build_term);
    register_widget(schema::Kind::LocalizedAsset, &build_term);
    register_widget(schema::Kind::Buffer, &build_buffer);
}
}  // namespace

std::size_t inspector_row_fields() noexcept { return g_row_fields.load(std::memory_order_relaxed); }
void bind_pickers(Session* session) noexcept { g_picker_session = session; }
void unbind_pickers(const Session* session) noexcept { if (g_picker_session == session) g_picker_session = nullptr; }
PickerScope* PickerScope::current() noexcept { return g_picker_scope; }
PickerScope::PickerScope(Panel& of, const Session& session, std::string_view subject)
    : pickers(of.open_pickers != nullptr ? of.open_pickers : std::make_shared<OpenPickers>()), panel(of.id()), outer_(std::exchange(g_picker_scope, this)) {
    of.open_pickers = pickers;
    const OpenDocument* d = session.active();
    std::string now = session.project_folder() + "|" + (d != nullptr ? d->name + "#" + std::to_string(d->opened) : std::string()) + (session.playing() ? "|play|" : "|edit|");
    now += subject;
    std::vector<OpenPickers::One> open = std::exchange(pickers->open, {});
    if (std::exchange(pickers->subject, now) == now) before = std::move(open);
}
PickerScope::~PickerScope() {
    for (const std::function<void()>& open : again) open();
    g_picker_scope = outer_;
}
PickerItems picker_items(const FieldRef& f) {
    if (g_picker_session == nullptr) return PickerItems{{}, "no project"};
    if (f.field->kind == schema::Kind::AssetRef) return asset_items(*g_picker_session, f);
    if (f.field->kind == schema::Kind::EntityRef) return entity_items(*g_picker_session);
    if (const std::string source = picker_source(f.field); !source.empty()) {
        if (source == "audio.bus" || source == "audio.snapshot") return mixer_items(*g_picker_session, source);
        if (source == "audio.surface") return surface_items(*g_picker_session);
        return PickerItems{{}, "no picker source " + source + ": audio.bus, audio.snapshot or audio.surface"};
    }
    return term_items(*g_picker_session, f);
}
std::string picker_title(const FieldRef& f) {
    if (f.field == nullptr) return "Select";
    if (f.field->kind == schema::Kind::EntityRef) return "Select Entity";
    if (f.field->kind == schema::Kind::AssetRef) return "Select " + asset_tag_title(f.field->type);
    if (const std::string source = picker_source(f.field); !source.empty()) return source == "audio.bus" ? "Select Bus" : source == "audio.snapshot" ? "Select Snapshot" : source == "audio.surface" ? "Select Surface" : "Select";
    return f.field->kind == schema::Kind::LocalizedAsset ? "Select Asset Term" : "Select Term";
}

std::string asset_tag_title(std::uint64_t tag) {
    static constexpr std::string_view kTags[] = {"mesh", "material", "sprite", "prefab", "scene", "ui_markup", "stylesheet", "panel_settings", "diffusion-profile", "cloth", "volume-profile", "render_texture", "cubemap", "reflection_probe", "anim_graph", "avatar", "clip", "part_catalog", "particles", "sound_group", "audio_mixer", "physics_material", "surface_table", "effect_chain", "impulse_response", "light_profile", "pose_database", "avatar_mask", "move_modifier", "tileset"};
    std::string name;
    for (const std::string_view t : kTags) if (core::fnv1a64(t) == tag) name = t;
    for (int k = 0; name.empty() && k <= static_cast<int>(assets::Kind::Other); ++k) if (const std::string_view n = assets::kind_name(static_cast<assets::Kind>(k)); core::fnv1a64(n) == tag) name = n;
    if (name.empty()) return "Asset";
    for (char& c : name) if (c == '-') c = '_';
    return readable_label(name);
}

namespace {
// the file's name without its endings, as the Project panel's search finds it ("materials/hull.material.json" -> "hull")
std::string asset_stem(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const std::size_t dot = name.find('.', 1);
    return dot == std::string::npos ? name : name.substr(0, dot);
}
std::string_view state_name(AssetFieldName::State s) noexcept {
    switch (s) {
        case AssetFieldName::State::Found: return "found"; case AssetFieldName::State::Missing: return "missing";
        case AssetFieldName::State::Unread: return "unread"; case AssetFieldName::State::None: break;
    }
    return "none";
}
// the name, thumbnail or kind tile, and tooltip of an asset field's value element
void show_asset_name(ui::Element& value, const AssetFieldName& n) {
    value.set_attribute("data-asset-id", n.id);
    value.set_attribute("data-asset-state", state_name(n.state));
    value.set_attribute("data-asset-thumb", n.thumbnail);
    value.set_attribute("tooltip", n.state == AssetFieldName::State::Found ? n.path : n.reason);
    const std::string tile = n.kind.empty() ? std::string("jage-thumb") : "jage-thumb jage-thumb--" + n.kind;
    const char* state = n.state == AssetFieldName::State::Found ? "" : n.state == AssetFieldName::State::Missing ? " jage-asset-field__name--missing" : " jage-asset-field__name--none";
    const std::string name = std::string("jage-asset-field__name jage-grow") + state;
    const bool want_img = !n.thumbnail.empty();
    const bool have_img = value.child_count() >= 2 && value.child(0)->type() == "Image";
    if (value.child_count() < 2 || want_img != have_img) {
        value.clear_children();
        if (want_img) {
            ui::Element& img = add_child(value, "Image", "", "jage-thumb-image");
            img.set_attribute("src", n.thumbnail);
        } else {
            (void)add_child(value, "VisualElement", "", tile);
        }
        (void)add_child(value, "Label", "", name, n.text);
        return;
    }
    if (want_img) value.child(0)->set_attribute("src", n.thumbnail);
    else value.child(0)->set_attribute("class", tile);
    value.child(1)->set_attribute("class", name);
    value.child(1)->set_text(n.text);
}
void walk_asset_fields(const assets::Database* db, const schema::Type& type, const Value& value, const std::string& prefix, Object& out) {
    const auto add = [&](const std::string& path, const Value& v, std::uint64_t tag) {
        const AssetFieldName n = asset_field_name(db, v, tag);
        Object o;
        o.emplace_back("name", Value(n.text));
        o.emplace_back("state", Value(std::string(state_name(n.state))));
        o.emplace_back("id", Value(n.id));
        o.emplace_back("path", Value(n.path));
        out.emplace_back(path, Value(std::move(o)));
    };
    for (const schema::Field& field : type.fields) {
        if (field.hidden) continue;
        const std::string path = prefix + "." + std::string(field.name);
        const Value* v = value.find(std::string(field.name));
        const Value none;
        const Value& fv = v != nullptr ? *v : none;
        const bool many = field.count > 1 || field.kind == schema::Kind::Buffer;
        const schema::Kind kind = field.kind == schema::Kind::Buffer ? field.element : field.kind;
        if (kind != schema::Kind::AssetRef && kind != schema::Kind::Struct) continue;
        const schema::Type* nested = kind == schema::Kind::Struct ? schema::find_type(field.type) : nullptr;
        if (kind == schema::Kind::Struct && nested == nullptr) continue;
        if (!many) { if (nested != nullptr) walk_asset_fields(db, *nested, fv, path, out); else add(path, fv, field.type); continue; }
        if (fv.type() != core::json::Type::Array) continue;
        const Array& items = fv.as_array();
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (nested != nullptr) walk_asset_fields(db, *nested, items[i], path + "." + std::to_string(i), out);
            else add(path + "." + std::to_string(i), items[i], field.type);
        }
    }
}
}  // namespace

AssetFieldName asset_field_name(const assets::Database* db, const Value& value, std::uint64_t tag) {
    AssetFieldName n;
    const std::string title = asset_tag_title(tag);
    n.id = value.type() == core::json::Type::String ? value.as_string() : std::string();
    const assets::AssetId id = assets::AssetId::parse(n.id);
    n.reason = n.id.empty() ? std::string("no asset set") : "no asset of the project has the id " + n.id;
    if (!id.valid()) { n.state = n.id.empty() ? AssetFieldName::State::None : AssetFieldName::State::Missing; n.text = n.id.empty() ? "None (" + title + ")" : "Missing (" + title + ") " + n.id; return n; }
    n.id = id.str();
    if (db != nullptr) {
        if (const auto r = db->find(id)) { n.state = AssetFieldName::State::Found; n.text = asset_stem(r->path); n.kind = assets::kind_name(r->kind); n.path = r->path; n.thumbnail = thumb_for_record(*r); n.reason.clear(); return n; }
        if (const auto owner = db->find_subasset_owner(id)) {
            for (const assets::SubAsset& sub : owner->subassets) {
                if (sub.id != id) continue;
                const std::size_t colon = sub.name.find(':');
                n.state = AssetFieldName::State::Found;
                n.text = (colon == std::string::npos ? sub.name : sub.name.substr(colon + 1)) + " (" + asset_stem(owner->path) + ")";
                n.kind = assets::kind_name(owner->kind);
                n.path = owner->path + "#" + sub.name;
                n.thumbnail = thumb_for_record(*owner);
                n.reason.clear();
                return n;
            }
        }
        if (const std::size_t left = db->sources_left(); left != 0) {
            n.state = AssetFieldName::State::Unread;
            n.text = "Not read yet (" + title + ") " + n.id;
            n.reason = std::to_string(left) + (left == 1 ? " source" : " sources") + " of the project not read yet, no asset read so far has the id " + n.id;
            return n;
        }
    }
    n.state = AssetFieldName::State::Missing;
    n.text = "Missing (" + title + ") " + n.id;
    return n;
}

void build_asset_field(ui::Element& parent, const FieldRef& f, const FieldCommit& commit) {
    ui::Element& row = field_row(parent, f);
    const std::uint64_t tag = f.field->type;
    Session* session = g_picker_session;
    const auto named = [session, tag](const Value& v) { return asset_field_name(session != nullptr ? session->assets() : nullptr, v, tag); };
    ui::Element& value = add_child(row, "VisualElement", "", "jage-field__value jage-grow jage-asset-field");
    value.set_picking(true);
    show_asset_name(value, named(f.value));
    ui::Element* value_ptr = &value;
    const auto reveal_asset = [session, value_ptr](ui::Element&) {
        const std::string id = value_ptr->attribute("data-asset-id");
        if (session != nullptr && value_ptr->attribute("data-asset-state") == "found") (void)session->run("asset.show", obj({{"id", Value(id)}}));
    };
    value.on_click = reveal_asset;
    ui::Element& pick = add_child(row, "Button", "", "jage-asset-picker", "...");
    pick.set_attribute("data-asset-picker", f.component + "/" + f.path);
    pick.set_attribute("data-asset-type", std::to_string(tag));
    pick.set_attribute("tooltip", "pick an asset of the project");
    ui::Element& target = add_icon_button(row, "", Icon::Focus, "Select referenced asset in Project", "jage-ref-target");
    target.set_attribute("data-asset-target", f.component + "/" + f.path);
    target.set_enabled(value.attribute("data-asset-state") == "found");
    target.on_click = reveal_asset;
    ui::Element* target_ptr = &target;
    if (session != nullptr && !f.read_only) {
        // an asset of the field's type from the Project window; of several the first that fits
        value.on_drag_over = [session, tag](ui::Element&, ui::DragEvent& ev) {
            const FieldReferences refs = field_references(*session, ev.data, schema::Kind::AssetRef, tag);
            answer_references(refs, ev, refs.values.empty() ? std::string() : "Use " + refs.names.front());
        };
        const InspectorTarget into = inspector_target();
        value.on_drop = [session, tag, into, value_ptr, target_ptr, named, f, commit](ui::Element&, ui::DragEvent& ev) {
            const FieldReferences refs = field_references(*session, ev.data, schema::Kind::AssetRef, tag);
            if (!drop_references(session, into, f, commit, schema::Kind::AssetRef, refs, false, std::nullopt)) return;
            show_asset_name(*value_ptr, named(Value(refs.values.front())));
            target_ptr->set_enabled(value_ptr->attribute("data-asset-state") == "found");
        };
    }
    attach_picker(row, [value_ptr, target_ptr, named](const std::string& v) {
        show_asset_name(*value_ptr, named(Value(v)));
        target_ptr->set_enabled(value_ptr->attribute("data-asset-state") == "found");
    }, pick, f, commit);
    ui::Element& copy = add_child(row, "Button", "", "jage-ghost jage-asset-field__copy", "id");
    copy.set_attribute("tooltip", "Copy the asset id");
    copy.on_click = [value_ptr](ui::Element&) { if (const std::string id = value_ptr->attribute("data-asset-id"); !id.empty()) platform::set_clipboard_text(id); };
}

bool close_open_picker(ui::Element& root) {
    ui::Element* close_btn = nullptr;
    const ui::Element* const focused = root.document() != nullptr ? root.document()->focused() : nullptr;
    root.visit([&](ui::Element& e) {
        if (!e.has_class("jage-picker") || e.attribute("data-open") != "true") return;
        // of several the one a person types in
        const ui::Element* at = focused;
        while (at != nullptr && at != &e) at = at->parent();
        if (close_btn != nullptr && at == nullptr) return;
        e.visit([&](ui::Element& c) { if (c.has_class("jage-picker__close")) close_btn = &c; });
    });
    if (close_btn == nullptr || !close_btn->on_click) return false;
    close_btn->on_click(*close_btn);
    return true;
}

Value entity_asset_names(const assets::Database* db, const scene::Entity& entity) {
    Object out;
    for (const auto& [type, value] : entity.components)
        if (const schema::Type* t = schema::find_type(type)) walk_asset_fields(db, *t, value, type, out);
    return Value(std::move(out));
}

std::string readable_label(std::string_view id) {
    const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    const auto lower_c = [](char c) { return c >= 'a' && c <= 'z'; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto dim_at = [&](std::size_t at) {
        return at + 1 < id.size() && (id[at] == '2' || id[at] == '3') && (id[at + 1] == 'D' || id[at + 1] == 'd') &&
               (at + 2 == id.size() || !lower_c(id[at + 2]));
    };
    std::string out;
    bool start = true;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const char c = id[i];
        if (c == '_' || c == '-' || c == ' ') { start = true; continue; }
        // keep 2D/3D together as one word; otherwise a capital after a small letter or digit starts a word
        const bool after_dim = i > 0 && dim_at(i - 1);
        const bool start_dim = i > 0 && dim_at(i) && (lower_c(id[i - 1]) || upper(id[i - 1]));
        const bool boundary = !after_dim && (start_dim || (i > 0 && upper(c) && (lower_c(id[i - 1]) || digit(id[i - 1]) || (upper(id[i - 1]) && i + 1 < id.size() && lower_c(id[i + 1])))));
        if ((start || boundary) && !out.empty()) out += ' ';
        out += (after_dim || start || boundary) && lower_c(c) ? static_cast<char>(c - 'a' + 'A') : c;
        start = false;
    }
    return out.empty() ? std::string(id) : out;
}

void register_widget(schema::Kind kind, WidgetBuilder builder) { registry()[kind] = std::move(builder); }
const WidgetBuilder* widget_for(schema::Kind kind) { ensure_registered(); const auto it = registry().find(kind); return it == registry().end() ? nullptr : &it->second; }

namespace {
bool shown_as_euler(schema::Kind k) { return k == schema::Kind::Quat || k == schema::Kind::Quatd; }
bool vector_kind(schema::Kind k) { return k == schema::Kind::Vec2 || k == schema::Kind::Vec3 || k == schema::Kind::Vec4 || k == schema::Kind::Color || k == schema::Kind::Vec3d; }
std::array<double, 3> euler_of(const Value& v) {
    if (v.type() != core::json::Type::Array || v.as_array().size() < 4) return {0, 0, 0};
    const Array& a = v.as_array();
    return euler_degrees(a[0].as_double(), a[1].as_double(), a[2].as_double(), a[3].as_double());
}
// which elements of a field differ between `mine` and the other entities' values (bit 0 for a value that is no vector)
std::uint32_t mixed_bits(const schema::Field& field, const Value& mine, std::span<const Value* const> others, std::string_view name) {
    std::uint32_t bits = 0;
    for (const Value* o : others) {
        const Value* theirs = o != nullptr ? o->find(name) : nullptr;
        const Value none;
        const Value& t = theirs != nullptr ? *theirs : none;
        if (t.type() == core::json::Type::Int && mine.type() == core::json::Type::Int) {
            if (t.is_unsigned_int() != mine.is_unsigned_int() || t.as_uint() != mine.as_uint()) return 1;
        } else if (t.type() == core::json::Type::Double && mine.type() == core::json::Type::Double) {
            if (t.as_double() != mine.as_double()) return 1;
        } else if (shown_as_euler(field.kind) && field.count == 1) {
            if (core::json::write(t) == core::json::write(mine)) continue;
            const std::array<double, 3> a = euler_of(mine), b = euler_of(t);
            for (std::size_t i = 0; i < 3; ++i) if (std::fabs(a[i] - b[i]) > 1e-9) bits |= 1u << i;
        } else if (vector_kind(field.kind) && field.count == 1 && mine.type() == core::json::Type::Array && t.type() == core::json::Type::Array && mine.as_array().size() == t.as_array().size()) {
            for (std::size_t i = 0; i < mine.as_array().size() && i < 32; ++i) if (core::json::write(mine.as_array()[i]) != core::json::write(t.as_array()[i])) bits |= 1u << i;
        } else if (core::json::write(t) != core::json::write(mine)) {
            bits |= 1u;
        }
    }
    return bits;
}
// a mixed row: its label marked, a differing value's text a dash
void show_mixed(ui::Element& parent, const FieldRef& f) {
    ui::Element* row = parent.find("field-" + f.component + "-" + f.path);
    if (row == nullptr) return;
    row->add_class("jage-field--mixed");
    std::size_t i = 0;
    row->visit([&](ui::Element& e) {
        if (e.type() == "Toggle" && f.value.type() == core::json::Type::Bool) { e.add_class("jage-toggle--mixed"); return; }
        if (e.type() != "TextField" || !(e.has_class("jage-axis__value") || e.has_class("jage-field__value"))) return;
        if ((f.mixed & (1u << std::min<std::size_t>(i, 31))) != 0) e.set_text("-");
        ++i;
    });
}
}  // namespace

namespace {
// a field's shown_when ("kind=Point|Spot") against the struct's value: an enum by its name, a bool as true or false
bool shown_now(const schema::Field& field, const Value& value) {
    if (field.shown_when.empty()) return true;
    const std::size_t eq = field.shown_when.find('=');
    if (eq == std::string_view::npos) return true;
    const Value* v = value.find(field.shown_when.substr(0, eq));
    if (v == nullptr) return true;
    const std::string now = v->type() == core::json::Type::String ? v->as_string() : v->type() == core::json::Type::Bool ? (v->as_bool() ? "true" : "false") : core::json::shortest_number(v->as_double());
    std::string_view rest = field.shown_when.substr(eq + 1);
    while (!rest.empty()) {
        const std::size_t bar = rest.find('|');
        if (rest.substr(0, bar) == now) return true;
        rest = bar == std::string_view::npos ? std::string_view{} : rest.substr(bar + 1);
    }
    return false;
}
}  // namespace

namespace {
int g_lock_depth = 0;  // inside a struct-valued field that is read-only or disabled: every field below is locked too
std::string member_path(std::string_view prefix, std::string_view name) {
    if (prefix.empty()) return std::string(name);
    if (!prefix.ends_with(']')) return std::string(prefix) + "." + std::string(name);
    return std::string(prefix.substr(0, prefix.size() - 1)) + "." + std::string(name) + "]";
}

bool key_member(std::string_view component, std::string_view prefix, const schema::Field& field) {
    if (!prefix.ends_with(']')) return false;
    const auto* type = schema::find_type(component);
    schema::KeyedPath path;
    return type != nullptr && schema::keyed_path(*type, prefix, path) && path.member.empty() && path.list->keyed == field.name;
}

void build_keyed_buffer(ui::Element& parent, const FieldRef& f, const Value* prefab, const FieldCommit& commit) {
    const auto* key = schema::key_field(*f.field);
    const auto* element = schema::find_type(f.field->type);
    auto& head = field_row(parent, f);
    if (key == nullptr || element == nullptr) return;
    const std::string id = f.component + "-" + f.path;
    auto& input = add_child(head, "TextField", "key-" + id, "jage-field__value jage-grow");
    input.set_attribute("tooltip", readable_label(key->name));
    input.set_enabled(!f.read_only);
    auto& add = add_child(head, "Button", "add-" + id, "jage-list-button", "+");
    add.set_enabled(!f.read_only);
    add.on_click = [f, commit, key, element, box = &input](ui::Element&) {
        FieldRef target = f;
        Value entry = schema::to_json(*element, element->defaults, scene::scene_ref_codec());
        entry.set(key->name, Value(box->text()));
        target.path = key->kind == schema::Kind::StringId ? schema::entry_path(*f.field, entry) : f.path + "[" + std::string(box->text()) + "]";
        const auto* type = schema::find_type(f.component);
        schema::KeyedPath path;
        if (type == nullptr || !schema::keyed_path(*type, target.path, path)) {
            core::emit(core::Severity::Warning, "editor", "Invalid key for " + f.path);
            return;
        }
        entry.set(key->name, path.key);
        if (f.value.type() == core::json::Type::Array) {
            const auto& a = f.value.as_array();
            for (std::size_t i = 0; i < a.size(); ++i) if (schema::entry_path(*f.field, a[i]) == target.path) {
                core::emit(core::Severity::Warning, "editor", f.path + "[" + std::to_string(i) + "] and the new entry have the same key " + std::string(box->text()));
                return;
            }
        }
        commit(target, entry, false);
    };
    if (f.value.type() != core::json::Type::Array) return;
    std::map<std::string, const Value*> inherited;
    const auto* base = prefab != nullptr ? prefab->find(f.field->name) : nullptr;
    if (base != nullptr && base->type() == core::json::Type::Array)
        for (const auto& entry : base->as_array()) inherited.emplace(schema::entry_path(*f.field, entry), &entry);
    auto& list = add_child(parent, "VisualElement", "", "jage-buffer");
    const Value absent(Object{});
    for (const auto& entry : f.value.as_array()) {
        FieldRef item;
        item.component = f.component;
        item.field = f.field;
        item.path = schema::entry_path(*f.field, entry);
        item.value = entry;
        const auto at = inherited.find(item.path);
        const auto* original = at != inherited.end() ? at->second : prefab != nullptr ? &absent : nullptr;
        const bool changed = original != nullptr && core::json::write(*original) != core::json::write(entry);
        auto& block = add_child(list, "VisualElement", "entry-" + f.component + "-" + item.path, "jage-buffer__item jage-buffer__item--struct");
        auto& row = add_child(block, "VisualElement", "", "jage-buffer__head");
        if (changed) row.add_class("jage-field--override");
        const auto* value = entry.find(key->name);
        const auto text = value == nullptr ? item.path : value->type() == core::json::Type::String ? value->as_string() : int_text(*value, key->kind);
        add_child(row, "Label", "", changed ? "jage-field__label--override jage-grow" : "jage-dim jage-grow", text);
        auto& remove = add_child(row, "Button", "remove-" + f.component + "-" + item.path, "jage-list-button", "-");
        remove.set_enabled(!f.read_only);
        remove.on_click = [item, commit](ui::Element&) { commit(item, Value{}, false); };
        if (f.read_only) ++g_lock_depth;
        build_component_widgets(add_child(block, "VisualElement", "", "jage-buffer__body"), *element, f.component, entry, original, commit, item.path, {}, f.space);
        if (f.read_only) --g_lock_depth;
    }
}

// One row of a field as the plain path builds it: nested structs, fixed arrays and the kind's widget.
void build_field_row(ui::Element& target, const schema::Field& field, std::string_view component, const Value& value, const Value* prefab_value, const FieldCommit& commit,
                     std::string_view prefix, std::span<const Value* const> others, const std::string& label, bool read_only) {
    FieldRef f;
    f.component = std::string(component);
    f.path = member_path(prefix, field.name);
    f.field = &field;
    f.label = label;
    const Value* v = value.find(std::string(field.name));
    f.value = v != nullptr ? *v : Value();
    f.read_only = field.read_only || read_only || g_lock_depth > 0 || key_member(component, prefix, field);
    if (prefab_value != nullptr) { const Value* pv = prefab_value->find(std::string(field.name)); f.overridden = pv == nullptr || core::json::write(*pv) != core::json::write(f.value); }
    if (!field.keyed.empty()) { build_keyed_buffer(target, f, prefab_value, commit); return; }
    if (field.kind == schema::Kind::Struct && field.count == 1) {
        const schema::Type* nt = schema::find_type(field.type);
        ui::Element& group = add_child(target, "VisualElement", "", "jage-struct");
        add_child(group, "Label", "", "jage-struct__title", label.empty() ? readable_label(field.name) : label);
        std::vector<const Value*> inner;
        for (const Value* o : others) inner.push_back(o != nullptr ? o->find(std::string(field.name)) : nullptr);
        if (nt && nt->widget != schema::WidgetKind::Default && others.empty() && !f.read_only &&
            build_key_field(group, *nt, f, commit, g_picker_session, inspector_target().entity)) return;
        if (f.read_only) ++g_lock_depth;
        if (nt != nullptr) build_component_widgets(group, *nt, component, f.value, prefab_value != nullptr ? prefab_value->find(std::string(field.name)) : nullptr, commit, f.path, inner);
        if (f.read_only) --g_lock_depth;
        return;
    }
    if (!others.empty()) f.mixed = mixed_bits(field, f.value, others, field.name);
    if (field.count > 1) {
        for (std::uint32_t i = 0; i < field.count; ++i) { FieldRef item = f; item.path = f.path + "." + std::to_string(i); item.label = (label.empty() ? readable_label(field.name) : label) + " " + std::to_string(i); item.value = f.value.type() == core::json::Type::Array && i < f.value.as_array().size() ? f.value.as_array()[i] : Value(); if (const WidgetBuilder* b = widget_for(field.kind)) (*b)(target, item, commit); }
        return;
    }
    if (const WidgetBuilder* b = widget_for(field.kind)) (*b)(target, f, commit);
    else build_text(target, f, commit);
    if (f.mixed != 0) show_mixed(target, f);
}

constexpr float kTableRowHeight = 22;  // --row-h
// a list or fixed array of structs as a table: a head row of the element's field names, a row per element with its cells
void build_table(ui::Element& target, const schema::Field& field, std::string_view component, const Value& value, const FieldCommit& commit, std::string_view prefix, const std::string& label, bool read_only) {
    const schema::Type* et = schema::find_type(field.type);
    FieldRef f;
    f.component = std::string(component);
    f.path = member_path(prefix, field.name);
    f.field = &field;
    const Value* v = value.find(std::string(field.name));
    f.value = v != nullptr ? *v : Value();
    f.read_only = field.read_only || read_only || g_lock_depth > 0;
    const bool list = field.kind == schema::Kind::Buffer;
    ui::Element& box = add_child(target, "VisualElement", "table-" + f.component + "-" + f.path, "jage-attr-table");
    ui::Element& top = add_child(box, "VisualElement", "", "jage-buffer__head");
    const auto& errors = field_menu_ctx().errors(f.component);
    if (const auto it = errors.find(f.path); it != errors.end()) {
        top.add_class("jage-field--invalid");
        top.set_attribute("tooltip", it->second);
    }
    const std::size_t n = f.value.type() == core::json::Type::Array ? f.value.as_array().size() : 0;
    add_child(top, "Label", "", "jage-struct__title jage-grow", (label.empty() ? readable_label(field.name) : label) + " (" + std::to_string(n) + ")");
    // one copy of the value for the + button and every row's callbacks: a row holds a pointer, never the list
    struct Table {
        FieldRef f;
        const schema::Type* et;
        FieldCommit commit;
        bool list;
        FieldDiagnostics errors;
    };
    const auto table = std::make_shared<const Table>(Table{std::move(f), et, commit, list, errors});
    if (list) {
        ui::Element& add = add_child(top, "Button", "table-add-" + table->f.component + "-" + table->f.path, "jage-list-button", "+");
        add.set_enabled(!table->f.read_only);
        add.on_click = [table](ui::Element&) { Array a = table->f.value.type() == core::json::Type::Array ? table->f.value.as_array() : Array{}; a.emplace_back(Value(Object{})); table->commit(table->f, Value(std::move(a)), false); };
    }
    if (et == nullptr) return;
    ui::Element& head = add_child(box, "VisualElement", "", "jage-attr-table__row jage-attr-table__head");
    for (const schema::Field& c : et->fields) if (!c.hidden) add_child(head, "Label", "", "jage-attr-table__cell jage-dim", readable_label(c.name));
    if (list) add_child(head, "Label", "", "jage-attr-table__end", "");
    if (n == 0) return;
    // a virtual list in the Inspector's scroll view: only the rows in view hold widgets, bound again as it scrolls
    ui::Element& rows = add_child(box, "ListView", "table-rows-" + table->f.component + "-" + table->f.path, "jage-attr-table__rows");
    rows.on_bind_row = [table](ui::Element& row, std::size_t i) {
        const FieldRef& tf = table->f;
        if (tf.value.type() != core::json::Type::Array || i >= tf.value.as_array().size()) return;
        const Value& item = tf.value.as_array()[i];
        const std::string path = tf.path + "." + std::to_string(i);
        row.clear_children();
        row.set_text("");
        row.set_name("table-row-" + tf.component + "-" + path);
        row.set_attribute("class", "jage-attr-table__row");
        const auto error = table->errors.find(path);
        if (error != table->errors.end()) row.add_class("jage-field--invalid");
        row.set_attribute("tooltip", error == table->errors.end() ? "" : error->second);
        for (const schema::Field& c : table->et->fields) {
            if (c.hidden) continue;
            ui::Element& cell = add_child(row, "VisualElement", "", "jage-attr-table__cell");
            FieldRef cf;
            cf.component = tf.component;
            cf.path = path + "." + std::string(c.name);
            cf.field = &c;
            const Value* cv = item.find(std::string(c.name));
            cf.value = cv != nullptr ? *cv : Value();
            cf.read_only = tf.read_only || c.read_only;
            if (const WidgetBuilder* b = widget_for(c.kind)) (*b)(cell, cf, table->commit);
            else build_text(cell, cf, table->commit);
            cell.visit([](ui::Element& e) {
                if (e.has_class("jage-field__label")) e.set_inline_property("display", "none");
                if (e.type() == "TextField" && (e.has_class("jage-field__value") || e.has_class("jage-axis__value"))) e.set_attribute("is-delayed", "true");
            });
        }
        if (table->list) {
            ui::Element& remove = add_child(row, "Button", "table-remove-" + tf.component + "-" + path, "jage-attr-table__end jage-list-button", "-");
            remove.set_enabled(!tf.read_only);
            remove.on_click = [table, i](ui::Element&) { Array a = table->f.value.as_array(); a.erase(a.begin() + static_cast<std::ptrdiff_t>(i)); table->commit(table->f, Value(std::move(a)), false); };
        }
    };
    (void)rows.configure_list(n, kTableRowHeight);
}

// The layout the inspector attributes describe: containers in the order their first member stands, members inside them.
struct AttrNode {
    InspectorPlace place;
    std::vector<std::string> tabs;                     // a tab strip's pages in order
    std::vector<std::unique_ptr<AttrNode>> nodes;      // children: containers, or a tab strip's pages (one per tab)
    std::vector<std::pair<std::size_t, AttrNode*>> order;  // entry index (npos for a node) and node in showing order
};

AttrNode* child(AttrNode& parent, const InspectorPlace& p) {
    for (const auto& n : parent.nodes) if (n->place.kind == p.kind && n->place.name == p.name) return n.get();
    parent.nodes.push_back(std::make_unique<AttrNode>());
    AttrNode* n = parent.nodes.back().get();
    n->place = InspectorPlace{p.kind, p.name, {}};
    parent.order.emplace_back(std::string::npos, n);
    return n;
}
AttrNode* page(AttrNode& strip, const std::string& tab) {
    for (std::size_t i = 0; i < strip.tabs.size(); ++i) if (strip.tabs[i] == tab) return strip.nodes[i].get();
    strip.tabs.push_back(tab);
    strip.nodes.push_back(std::make_unique<AttrNode>());
    strip.nodes.back()->place = InspectorPlace{"page", tab, {}};
    return strip.nodes.back().get();
}

struct AttrBuild {
    Session* s;
    const schema::Type& type;
    const InspectorLayout& layout;
    std::string_view component;
    const Value& value;
    const Value* prefab_value;
    const FieldCommit& commit;
    std::string_view prefix;
    std::span<const Value* const> others;
    std::uint64_t hash;

    void entry(ui::Element& target, const InspectorEntry& e) const {
        ConditionState st;
        if (s != nullptr) st = evaluate_conditions(*s, type, e, value, hash);
        if (!st.visible) return;
        if (!st.reason.empty()) add_child(target, "Label", "", "jage-attr-condition", st.reason);
        if (!e.title.empty()) add_child(target, "Label", "", "jage-attr-title", e.title);
        for (const auto& [kind, text] : e.notes) add_child(target, "Label", "", "jage-attr-info jage-attr-info--" + kind, text);
        if (e.field == nullptr) { button(target, e, st); return; }
        const bool locked = e.read_only || !st.enabled;
        if (e.table && e.field->keyed.empty()) { build_table(target, *e.field, component, value, commit, prefix, e.field_label, locked); return; }
        const std::size_t before = target.children().size();
        build_field_row(target, *e.field, component, value, prefab_value, commit, prefix, others, e.field_label, locked);
        if (!e.hide_label) return;
        for (std::size_t i = before; i < target.children().size(); ++i)
            for (const auto& c : target.children()[i]->children()) if (c->has_class("jage-field__label")) c->set_inline_property("display", "none");
    }
    void button(ui::Element& target, const InspectorEntry& e, const ConditionState& st) const {
        const InspectorTarget& at = inspector_target();
        ui::Element& b = add_child(target, "Button", "button-" + std::string(component) + "-" + e.method, "jage-attr-button", e.label);
        const bool loaded = scripting::has_inspector_method(type.name, e.method);
        b.set_enabled(loaded && st.enabled && s != nullptr && (!at.entity.empty() || !at.window.empty()));
        b.set_attribute("tooltip", loaded ? std::string(type.name) + "." + e.method : "the game's code is not loaded: it registers " + e.method + " when it loads (play mode)");
        Session* session = s;
        const InspectorTarget where = at;
        const std::string type_name(type.name), method = e.method;
        b.on_click = [session, where, type_name, method](ui::Element&) {
            Object o;
            o.emplace_back("method", Value(method));
            if (!where.window.empty()) o.emplace_back("window", Value(where.window));
            else { o.emplace_back("id", Value(where.entity)); o.emplace_back("type", Value(type_name)); }
            const CommandResult r = session->run("inspector.invoke", Value(std::move(o)));
            if (!r.ok) session->log(core::Severity::Warning, "inspector", r.error);
        };
    }
    // the header's check of one bit of `field`: a click sets or clears that bit alone through the field's commit, one undo step
    void bit_check(ui::Element& head, const std::string& foldout, const schema::Field& field, std::uint32_t bit) const {
        FieldRef f;
        f.component = std::string(component);
        f.path = member_path(prefix, field.name);
        f.field = &field;
        const Value* held = value.find(std::string(field.name));
        f.value = held != nullptr ? *held : Value(0);
        f.read_only = field.read_only || g_lock_depth > 0 || key_member(component, prefix, field);
        const std::uint64_t bits = f.value.is_number() ? static_cast<std::uint64_t>(f.value.as_double()) : 0;
        ui::Element& check = add_child(head, "Toggle", "foldout-check-" + std::string(component) + "-" + foldout, "jage-foldout__check");
        check.set_checked((bits & bit) != 0);
        check.set_enabled(!f.read_only);
        check.set_attribute("tooltip", (bits & bit) != 0 ? "Turn " + foldout + " off" : "Turn " + foldout + " on");
        const FieldCommit commit_bit = commit;
        check.on_change = [f, bits, bit, commit_bit](ui::Element& e) {
            const std::uint64_t next = e.checked() ? (bits | bit) : (bits & ~static_cast<std::uint64_t>(bit));
            if (next != bits) commit_bit(f, Value(static_cast<std::int64_t>(next)), false);
        };
    }
    void node(ui::Element& target, const AttrNode& n) const {
        for (const auto& [index, sub] : n.order) {
            if (sub == nullptr) { entry(target, layout.entries[index]); continue; }
            container(target, *sub);
        }
    }
    void container(ui::Element& target, const AttrNode& n) const {
        const std::string key = std::string(type.name) + "/" + n.place.name;
        if (n.place.kind == "group") {
            ui::Element& box = add_child(target, "VisualElement", "group-" + std::string(component) + "-" + n.place.name, "jage-struct");
            add_child(box, "Label", "", "jage-struct__title", n.place.name);
            node(box, n);
        } else if (n.place.kind == "row") {
            node(add_child(target, "VisualElement", "row-" + std::string(component) + "-" + n.place.name, "jage-attr-row"), n);
        } else if (n.place.kind == "foldout") {
            const bool folded = s != nullptr && std::find(s->folded_components.begin(), s->folded_components.end(), key) != s->folded_components.end();
            ui::Element& box = add_child(target, "VisualElement", "foldout-" + std::string(component) + "-" + n.place.name, "jage-struct jage-section");
            ui::Element& head = add_child(box, "VisualElement", "", "jage-foldout");
            head.set_picking(true);
            add_icon(head, folded ? Icon::ChevronRight : Icon::ChevronDown, "jage-foldout__chevron");
            const schema::Field* bits = nullptr;
            std::uint32_t bit = 0;
            if (bit_foldout(layout, n.place.name, bits, bit)) bit_check(head, n.place.name, *bits, bit);
            add_child(head, "Label", "", "jage-grow jage-struct__title", n.place.name);
            Session* session = s;
            head.on_click = [session, key](ui::Element&) { if (session != nullptr) (void)session->run("inspector.fold", obj({{"type", Value(key)}})); };
            if (!folded) node(box, n);
        } else if (n.place.kind == "tab") {
            std::string active = n.tabs.empty() ? std::string() : n.tabs.front();
            if (s != nullptr) if (const auto it = s->inspector_tabs.find(key); it != s->inspector_tabs.end() && std::find(n.tabs.begin(), n.tabs.end(), it->second) != n.tabs.end()) active = it->second;
            ui::Element& strip = add_child(target, "VisualElement", "tabs-" + std::string(component) + "-" + n.place.name, "jage-tabs jage-attr-tabs");
            for (std::size_t i = 0; i < n.tabs.size(); ++i) {
                const std::string tab = n.tabs[i];
                ui::Element& t = add_child(strip, "Button", "tab-" + std::string(component) + "-" + n.place.name + "-" + tab, tab == active ? "jage-tab jage-tab--active" : "jage-tab", tab);
                Session* session = s;
                const std::string type_name(type.name), strip_name = n.place.name;
                t.on_click = [session, type_name, strip_name, tab](ui::Element&) { if (session != nullptr) (void)session->run("inspector.tab", obj({{"type", Value(type_name)}, {"strip", Value(strip_name)}, {"tab", Value(tab)}})); };
                if (tab == active) node(add_child(target, "VisualElement", "", "jage-attr-page"), *n.nodes[i]);
            }
        }
    }
};

void build_attributed_widgets(ui::Element& parent, const schema::Type& type, std::string_view component, const Value& value, const Value* prefab_value, const FieldCommit& commit, std::string_view prefix, std::span<const Value* const> others) {
    JAGE_PROFILE_ZONE("editor.inspector.attributes", "editor");
    const InspectorLayout layout = inspector_layout(type);
    AttrNode root;
    for (std::size_t i = 0; i < layout.entries.size(); ++i) {
        if (const schema::Field* field = layout.entries[i].field; field != nullptr && !shown_now(*field, value)) continue;
        AttrNode* at = &root;
        for (const InspectorPlace& p : layout.entries[i].place) {
            at = child(*at, p);
            if (p.kind == "tab") at = page(*at, p.tab);
        }
        // a bit field stands as its foldouts, each with the check of its bit in the header
        if (!layout.entries[i].bit_foldouts.empty()) {
            for (const auto& [name, bit] : layout.entries[i].bit_foldouts) (void)child(*at, InspectorPlace{"foldout", name, {}});
            continue;
        }
        at->order.emplace_back(i, nullptr);
    }
    Session* s = g_picker_session;
    const bool methods = std::any_of(layout.entries.begin(), layout.entries.end(), [](const InspectorEntry& e) {
        return std::any_of(e.conditions.begin(), e.conditions.end(), [](const auto& c) { return c.second.ends_with("()"); });
    });
    const std::uint64_t hash = methods ? condition_value_hash(value) : 0;
    if (s != nullptr && methods) {
        // without a frame loop the caller waits for the worker (bounded), so the rows show its answers; with one they arrive with a build after
        for (const InspectorEntry& e : layout.entries) (void)evaluate_conditions(*s, type, e, value, hash);
        run_method_conditions(*s, !s->frame_loop);
    }
    const AttrBuild b{s, type, layout, component, value, prefab_value, commit, prefix, others, hash};
    b.node(parent, root);
}
}  // namespace

namespace {
std::string solar_date(int day) {
    constexpr int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    constexpr const char* months[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    int month = 0;
    day = std::clamp(day, 1, 365);
    while (day > lengths[month]) day -= lengths[month++];
    return std::to_string(day) + " " + months[month];
}

std::string daylight_text(const weather::Sky& sky) {
    const auto day = weather::daylight(sky);
    const auto clock = [](double hour) {
        const int minutes = static_cast<int>(hour * 60 + 0.5);
        char text[16];
        std::snprintf(text, sizeof text, "%02d:%02d", minutes / 60, minutes % 60);
        return std::string(text);
    };
    char noon[40];
    std::snprintf(noon, sizeof noon, "Noon %.1f degrees", day.noon_height);
    if (day.state == weather::SolarDay::PolarDay) return std::string("Polar day. Sun up all day. ") + noon;
    if (day.state == weather::SolarDay::PolarNight) return std::string("Polar night. Sun down all day. ") + noon;
    return "Sunrise " + clock(day.sunrise) + "   " + noon + "   Sunset " + clock(day.sunset);
}
}  // namespace

void build_component_widgets(ui::Element& parent, const schema::Type& type, std::string_view component, const Value& value, const Value* prefab_value, const FieldCommit& commit, std::string_view prefix, std::span<const Value* const> others, scene::WorldSpace space) {
    ensure_registered();
    if (has_inspector_attributes(type)) {
        build_attributed_widgets(parent, type, component, value, prefab_value, commit, prefix, others);
        if (prefix.empty()) parent.visit([](ui::Element& e) { if (e.type() == "TextField" && (e.has_class("jage-field__value") || e.has_class("jage-axis__value"))) e.set_attribute("is-delayed", "true"); });
        return;
    }
    const bool solar = type.name == "Sky" && prefix.empty();
    weather::Sky sky;
    const auto location_label = [](std::string_view field) -> const char* {
        if (field == "sun_by_location") return "Real Place";
        if (field == "latitude") return "Latitude";
        if (field == "day_of_year") return "Day of Year";
        if (field == "north_degrees") return "North";
        return nullptr;
    };
    if (solar) {
        std::vector<schema::Issue> issues;
        (void)schema::from_json(type, value, &sky, issues, scene::scene_ref_codec());
        const Value settings = schema::to_json(type, &sky, scene::scene_ref_codec());
        for (const auto& field : type.fields) {
            const char* label = location_label(field.name);
            if (label == nullptr) continue;
            build_field_row(parent, field, component, settings, prefab_value, commit, prefix, others, label, false);
            if (field.name == "day_of_year" && others.empty()) {
                if (ui::Element* row = parent.find("field-Sky-day_of_year"))
                    add_child(*row, "Label", "sky-date", "jage-hint", solar_date(sky.day_of_year));
            }
        }
    }
    const bool lock_arc = solar && (sky.sun_by_location || std::ranges::any_of(others, [](const Value* other) {
        const Value* on = other != nullptr ? other->find("sun_by_location") : nullptr;
        return on != nullptr && on->as_bool();
    }));
    std::string_view active_group;
    ui::Element* target = &parent;
    for (const schema::Field& field : type.fields) {
        if (field.hidden || !shown_now(field, value) || (solar && location_label(field.name) != nullptr)) continue;
        if (component == "TileLayer2D" && field.name == "tileset") {
            const Value* ts_asset = value.find("tile_set");
            const bool has_asset = ts_asset != nullptr && ts_asset->type() == core::json::Type::String && !ts_asset->as_string().empty();
            const Value* ts_ent = value.find("tileset");
            const bool has_legacy = ts_ent != nullptr && ts_ent->type() == core::json::Type::String && !ts_ent->as_string().empty();
            if (has_asset && !has_legacy) continue;
        }
        if (field.group != active_group) {
            active_group = field.group;
            if (active_group.empty()) {
                target = &parent;
            } else {
                ui::Element& box = add_child(parent, "VisualElement", "", "jage-struct");
                add_child(box, "Label", "", "jage-struct__title", readable_label(active_group));
                target = &box;
            }
        }
        FieldRef f;
        f.component = std::string(component);
        f.path = member_path(prefix, field.name);
        f.field = &field;
        if (component == "TileLayer2D" && field.name == "tileset") f.label = "Rule Library";
        const Value* v = value.find(std::string(field.name));
        f.value = v != nullptr ? *v : Value();
        f.read_only = field.read_only || g_lock_depth > 0 || key_member(component, prefix, field);
        f.space = space;
        if (solar) {
            if (field.name == "mirror_east") f.label = "East is Left";
            if (lock_arc && (field.name == "sun_azimuth" || field.name == "sun_peak_elevation")) f.read_only = true;
        }
        if (prefab_value != nullptr) { const Value* pv = prefab_value->find(std::string(field.name)); f.overridden = pv == nullptr || core::json::write(*pv) != core::json::write(f.value); }
        if (!field.keyed.empty()) { build_keyed_buffer(*target, f, prefab_value, commit); continue; }
        if (field.kind == schema::Kind::Struct && field.count == 1) {
            const schema::Type* nt = schema::find_type(field.type);
            ui::Element& group = add_child(*target, "VisualElement", "", "jage-struct");
            add_child(group, "Label", "", "jage-struct__title", readable_label(field.name));
            std::vector<const Value*> inner;
            for (const Value* o : others) inner.push_back(o != nullptr ? o->find(std::string(field.name)) : nullptr);
            if (nt && nt->widget != schema::WidgetKind::Default && others.empty() && !f.read_only &&
                build_key_field(group, *nt, f, commit, g_picker_session, inspector_target().entity)) continue;
            if (f.read_only) ++g_lock_depth;
            if (nt != nullptr) build_component_widgets(group, *nt, component, f.value, prefab_value != nullptr ? prefab_value->find(std::string(field.name)) : nullptr, commit, f.path, inner, space);
            if (f.read_only) --g_lock_depth;
            continue;
        }
        if (!others.empty()) f.mixed = mixed_bits(field, f.value, others, field.name);
        if (field.count > 1) {
            // fixed arrays: one widget per element
            for (std::uint32_t i = 0; i < field.count; ++i) { FieldRef item = f; item.path = f.path + "." + std::to_string(i); item.label = readable_label(field.name) + " " + std::to_string(i); item.value = f.value.type() == core::json::Type::Array && i < f.value.as_array().size() ? f.value.as_array()[i] : Value(); if (const WidgetBuilder* b = widget_for(field.kind)) (*b)(*target, item, commit); }
            continue;
        }
        if (const WidgetBuilder* b = widget_for(field.kind)) (*b)(*target, f, commit);
        else build_text(*target, f, commit);
        if (f.mixed != 0) show_mixed(*target, f);
        if (!solar) continue;
        if (field.name == "time_of_day" && others.empty())
            add_child(*target, "Label", "sky-daylight", "jage-attr-info", daylight_text(sky));
        if (field.name == "sun_peak_elevation" && lock_arc)
            add_child(*target, "Label", "sky-free-arc", "jage-attr-info", "Turn off Real Place to edit the free arc. Its values are saved.");
        if (field.name == "mirror_east")
            add_child(*target, "Label", "sky-mirror", "jage-attr-info", std::string(field.doc));
    }
    // a typed value commits at Enter or when the field is left, one undo step per edit; Escape gives the old text back
    if (prefix.empty()) parent.visit([](ui::Element& e) { if (e.type() == "TextField" && (e.has_class("jage-field__value") || e.has_class("jage-axis__value"))) e.set_attribute("is-delayed", "true"); });
}

struct MaterialInspectorCache {
    struct Entry {
        platform::FileIdentity mat_id;
        std::string graph_file;
        platform::FileIdentity graph_id;
        std::uint64_t schema_rev = 0;
        CommandResult result;
    };
    const assets::Database* shaders_db = nullptr;
    std::uint64_t shaders_rev = ~std::uint64_t{0};
    std::vector<std::string> shaders;
    std::map<std::string, Entry, std::less<>> materials;
};

std::string material_preview_src(const Session& s, const std::string& path) {
    const std::string cur_shape = s.material_preview_shape.empty() ? std::string("sphere") : s.material_preview_shape;
    const int yaw_m = core::saturate_cast<int>(std::round(s.material_preview_yaw * 1000.0f));
    const int pitch_m = core::saturate_cast<int>(std::round(s.material_preview_pitch * 1000.0f));
    return "material:" + path + "|" + cur_shape + "|" + std::to_string(yaw_m) + "|" + std::to_string(pitch_m) + "|256x256";
}

void build_material_preview_box(Session& s, ui::Element& parent, const std::string& path, const std::string& id_prefix) {
    ui::Element& box = add_child(parent, "VisualElement", id_prefix + "material-preview", "jage-material-preview");
    ui::Element& bar = add_child(box, "VisualElement", "", "jage-material-preview__bar");
    add_child(bar, "Label", "", "jage-grow jage-dim", "Preview");
    const std::string cur_shape = s.material_preview_shape.empty() ? std::string("sphere") : s.material_preview_shape;
    for (const auto& [shape_id, shape_lbl] : {std::pair<const char*, const char*>{"sphere", "Sphere"}, {"cube", "Cube"}, {"plane", "Plane"}}) {
        const std::string sid(shape_id);
        ui::Element& btn = add_child(bar, "Button", id_prefix + "material-preview-" + sid,
            cur_shape == sid ? "jage-material-preview__btn jage-material-preview__btn--active" : "jage-material-preview__btn", shape_lbl);
        btn.on_click = [&s, sid](ui::Element&) { s.material_preview_shape = sid; s.touch("inspector"); };
    }
    ui::Element& img = add_child(box, "Image", id_prefix + "material-preview-image", "jage-material-preview__img");
    img.set_attribute("src", material_preview_src(s, path));
    img.set_attribute("tooltip", "Drag to orbit material preview");
    img.set_picking(true);
    img.on_pointer = [&s, path](ui::Element& el, const ui::PointerEventRef& ev) {
        if (ev.kind == "down") {
            s.material_preview_drag = {true, ev.x, ev.y, s.material_preview_yaw, s.material_preview_pitch};
            return;
        }
        if (ev.kind == "move" && s.material_preview_drag.active) {
            s.material_preview_yaw = s.material_preview_drag.yaw0 + (ev.x - s.material_preview_drag.x) * 0.015f;
            s.material_preview_pitch = std::clamp(s.material_preview_drag.pitch0 + (ev.y - s.material_preview_drag.y) * 0.015f, -1.25f, 1.25f);
            el.set_attribute("src", material_preview_src(s, path));
            return;
        }
        if (ev.kind == "up" || ev.kind == "cancel") s.material_preview_drag.active = false;
    };
}

void build_st_pair(ui::Element& parent, const std::string& row_id, const std::string& label, const std::string& tooltip,
                   const std::array<double, 2>& val, std::uint32_t mixed_mask,
                   const std::function<void(std::size_t, double, bool)>& apply) {
    ui::Element& row = add_child(parent, "VisualElement", row_id, mixed_mask != 0 ? "jage-field jage-field--mixed" : "jage-field");
    add_child(row, "Label", "", "jage-field__label", label).set_attribute("tooltip", tooltip);
    ui::Element& box = add_child(row, "VisualElement", "", "jage-vector jage-grow");
    static constexpr const char* kAxisName[2] = {"X", "Y"};
    static constexpr const char* kAxisCls[2] = {"jage-axis jage-axis--x", "jage-axis jage-axis--y"};
    for (std::size_t i = 0; i < 2; ++i) {
        ui::Element& cell = add_child(box, "VisualElement", "", kAxisCls[i]);
        add_child(cell, "Label", "", "jage-axis__label", kAxisName[i]);
        const bool is_mixed = (mixed_mask & (1u << i)) != 0;
        const std::string text = is_mixed ? std::string("-") : core::json::shortest_number(val[i]);
        ui::Element& tf = add_child(cell, "TextField", "", "jage-axis__value jage-grow", text);
        tf.set_attribute("is-delayed", "true");
        tf.on_change = [i, apply](ui::Element& e) {
            const std::string txt = e.text();
            if (txt.empty() || txt == "-") return;
            char* end = nullptr;
            const double parsed = std::strtod(txt.c_str(), &end);
            if (end == nullptr || *end != '\0' || !std::isfinite(parsed)) return;
            apply(i, parsed, false);
        };
    }
}

void build_material_inspector_body(Session& s, ui::Element& root, const std::vector<std::string>& paths, bool inline_card, const std::string& id_prefix, MaterialInspectorCache* cache = nullptr) {
    if (paths.empty()) return;
    bind_pickers(&s);
    const assets::Database* db = s.assets();
    const std::uint64_t schema_rev = schema::registration_revision();
    std::vector<CommandResult> loaded;
    std::vector<const schema::Type*> types;
    for (const std::string& p : paths) {
        if (db != nullptr && db->package_asset(p)) {
            add_child(root, "Label", id_prefix + "inspector-material-issue", "jage-hint", p + " belongs to a package and is read-only");
            return;
        }
        CommandResult m;
        bool hit = false;
        const std::string full = db != nullptr ? db->checked_file(p) : std::string();
        platform::FileIdentity fid;
        const bool has_fid = !full.empty() && platform::file_identity(full, fid);
        if (cache != nullptr && has_fid) {
            if (const auto it = cache->materials.find(full); it != cache->materials.end() && it->second.mat_id == fid && it->second.schema_rev == schema_rev) {
                bool graph_ok = true;
                if (!it->second.graph_file.empty()) {
                    platform::FileIdentity gfid;
                    graph_ok = platform::file_identity(it->second.graph_file, gfid) && gfid == it->second.graph_id;
                }
                if (graph_ok) { m = it->second.result; hit = true; }
            }
        }
        if (!hit) {
            m = s.run("material.get", obj({{"path", Value(p)}}));
            if (cache != nullptr && has_fid && m.ok) {
                MaterialInspectorCache::Entry entry;
                entry.mat_id = fid;
                entry.schema_rev = schema::registration_revision();
                if (const Value* g = m.value.find("graph"); g != nullptr && g->type() == core::json::Type::String && !g->as_string().empty() && db != nullptr) {
                    entry.graph_file = db->checked_file(g->as_string());
                    if (!entry.graph_file.empty()) (void)platform::file_identity(entry.graph_file, entry.graph_id);
                }
                entry.result = m;
                if (cache->materials.size() >= 128) cache->materials.clear();
                cache->materials[full] = std::move(entry);
            }
        }
        const schema::Type* t = m.ok && m.value.find("schema") != nullptr ? schema::find_type(m.value.find("schema")->as_string()) : nullptr;
        if (t == nullptr) {
            add_child(root, "Label", id_prefix + "inspector-material-issue", "jage-hint", m.ok ? "material schema type not registered" : m.error);
            return;
        }
        loaded.push_back(std::move(m));
        types.push_back(t);
    }
    const bool multi = paths.size() > 1;
    const std::string& primary = paths.front();
    const CommandResult& m0 = loaded.front();
    const schema::Type* type0 = types.front();
    const std::string shader0 = m0.value.find("shader_display") != nullptr ? m0.value.find("shader_display")->as_string() : m0.value.find("shader")->as_string();
    bool same_shader = true, same_schema = true;
    for (std::size_t i = 1; i < loaded.size(); ++i) {
        const std::string shi = loaded[i].value.find("shader_display") != nullptr ? loaded[i].value.find("shader_display")->as_string() : loaded[i].value.find("shader")->as_string();
        if (shi != shader0) same_shader = false;
        if (types[i] != type0) same_schema = false;
    }

    if (!inline_card) {
        ui::Element& card = add_child(root, "VisualElement", "inspector-entity", "jage-inspector-entity");
        ui::Element& head = add_child(card, "VisualElement", "inspector-head", "jage-inspector-head");
        const std::string title = multi ? std::to_string(paths.size()) + " Materials" : asset_stem(primary);
        add_child(head, "Label", "inspector-material-name", "jage-grow jage-title", title).set_attribute("tooltip", multi ? title : primary);
        add_child(card, "Label", "inspector-material-path", "jage-dim",
            multi ? (same_shader ? "shader " + shader0 : std::string("Mixed Shaders")) : (primary + ", shader " + shader0));
    }
    const auto set = [&s, paths](const std::string& field, const Value& v, bool merge) {
        if (paths.size() == 1) {
            (void)s.run("material.set", obj({{"path", Value(paths.front())}, {"field", Value(field)}, {"value", v}, {"merge", Value(merge)}}));
        } else {
            Array arr;
            for (const std::string& p : paths) arr.emplace_back(p);
            (void)s.run("material.set", obj({{"paths", Value(std::move(arr))}, {"field", Value(field)}, {"value", v}, {"merge", Value(merge)}}));
        }
    };

    // Live rendered material preview (sphere, cube, plane with drag orbit)
    build_material_preview_box(s, root, primary, id_prefix);

    // Shader / ShaderGraph selector (cached per asset DB revision)
    std::vector<std::string> available_shaders;
    const std::uint64_t db_rev = db != nullptr ? db->revision() : 0;
    if (cache != nullptr && cache->shaders_db == db && cache->shaders_rev == db_rev) {
        available_shaders = cache->shaders;
    } else {
        const CommandResult sh_res = s.run("material.shaders");
        if (sh_res.ok && sh_res.value.find("all") != nullptr && sh_res.value.find("all")->type() == core::json::Type::Array)
            for (const Value& sv : sh_res.value.find("all")->as_array()) if (sv.type() == core::json::Type::String) available_shaders.push_back(sv.as_string());
        if (cache != nullptr) { cache->shaders_db = db; cache->shaders_rev = db_rev; cache->shaders = available_shaders; }
    }
    std::vector<std::string> shader_choices;
    if (!same_shader) shader_choices.push_back("Mixed Shaders");
    shader_choices.insert(shader_choices.end(), available_shaders.begin(), available_shaders.end());
    if (same_shader && std::find(shader_choices.begin(), shader_choices.end(), shader0) == shader_choices.end()) shader_choices.push_back(shader0);
    {
        ui::Element& srow = add_child(root, "VisualElement", id_prefix + "field-material-shader", same_shader ? "jage-field" : "jage-field jage-field--mixed");
        add_child(srow, "Label", "", "jage-field__label", "Shader").set_attribute("tooltip", "shader: built-in material shader or ShaderGraph asset (switching keeps existing properties)");
        ui::Element& dd = add_child(srow, "Dropdown", id_prefix + "material-shader", "jage-field__value jage-grow");
        std::string joined_choices;
        std::size_t sel_idx = 0;
        for (std::size_t i = 0; i < shader_choices.size(); ++i) {
            ui::append_choice(joined_choices, shader_choices[i]);
            if (same_shader && shader_choices[i] == shader0) sel_idx = i;
        }
        dd.set_attribute("choices", joined_choices);
        dd.set_selected_index(sel_idx);
        dd.on_change = [set, shader_choices, same_shader](ui::Element& e) {
            const std::size_t idx = e.selected_index();
            if (idx >= shader_choices.size()) return;
            if (!same_shader && idx == 0) return;
            set("shader", Value(shader_choices[idx]), false);
        };
    }
    for (std::size_t i = 0; i < loaded.size(); ++i)
        if (const Value* issues = loaded[i].value.find("issues"); issues != nullptr && issues->type() == core::json::Type::Array)
            for (const Value& issue : issues->as_array())
                add_child(root, "Label", id_prefix + "material-issue", "jage-selectable jage-console--warning", (multi ? asset_stem(paths[i]) + ": " : std::string()) + issue.as_string());

    const std::string schema_name(type0->name);
    const std::uint64_t type_rev = type0->revision;
    const Value schema_defs = schema::to_json(*type0, type0->defaults);
    auto material_field_menu = [set, schema_defs, schema_name, type_rev](const std::string& fpath) -> std::vector<ui::MenuItem> {
        if (fpath.starts_with("textures.")) return {};
        const schema::Type* cur = schema::find_type(schema_name);
        if (cur == nullptr || cur->revision != type_rev) return {};
        const Value* def_val = value_at(schema_defs, fpath);
        if (def_val == nullptr) return {};
        ui::MenuItem reset;
        reset.name = "material-property-reset";
        reset.text = "Reset to Default";
        reset.tooltip = "Reset " + fpath + " to schema default";
        const Value v = *def_val;
        reset.run = [set, fpath, v] { set(fpath, v, false); };
        return {std::move(reset)};
    };
    const FieldMenuScope mat_menu_scope(s, {}, std::move(material_field_menu));
    const FieldCommit commit = [set, schema_name, type_rev](const FieldRef& f, const Value& v, bool merge) {
        if (f.path.starts_with("textures.")) { set(f.path, v, false); return; }
        const schema::Type* cur = schema::find_type(schema_name);
        if (cur == nullptr || cur->revision != type_rev) return;
        set(f.path, v, merge);
    };

    static std::map<std::string, schema::Field, std::less<>> fields;
    // Texture slots shared across selected materials, each with thumbnail, picker, and drag-drop target
    ui::Element& textures = add_child(root, "VisualElement", id_prefix + "material-textures", "jage-component");
    add_child(textures, "Label", "", "jage-title", "Textures");
    const auto slots_of = [](const CommandResult& mr) -> std::vector<std::pair<std::string, std::string>> {
        std::vector<std::pair<std::string, std::string>> out;
        const Value* sl = mr.value.find("texture_slots");
        if (sl == nullptr || sl->type() != core::json::Type::Array) return out;
        for (const Value& entry : sl->as_array()) {
            const std::string slot = entry.find("slot") != nullptr ? entry.find("slot")->as_string() : std::string();
            const std::string tex = entry.find("texture") != nullptr ? entry.find("texture")->as_string() : std::string();
            if (!slot.empty()) out.emplace_back(slot, tex);
        }
        return out;
    };
    const auto resolve_tex_id = [&](std::string tex) {
        if (const assets::Database* db = s.assets(); db != nullptr && !tex.empty() && !assets::AssetId::parse(tex).valid())
            if (const auto r = db->find_path(tex)) tex = r->id.str();
        return tex;
    };
    const auto primary_slots = slots_of(m0);
    std::vector<std::pair<std::string, std::string>> shared_slots;
    std::vector<bool> slot_mixed;
    for (const auto& [slot, tex0] : primary_slots) {
        const std::string id0 = resolve_tex_id(tex0);
        bool present_all = true, mixed_slot = false;
        for (std::size_t i = 1; i < loaded.size(); ++i) {
            const auto other = slots_of(loaded[i]);
            auto it = std::find_if(other.begin(), other.end(), [&](const auto& kv) { return kv.first == slot; });
            if (it == other.end()) { present_all = false; break; }
            if (resolve_tex_id(it->second) != id0) mixed_slot = true;
        }
        if (present_all) { shared_slots.emplace_back(slot, id0); slot_mixed.push_back(mixed_slot); }
    }
    if (shared_slots.empty()) add_child(textures, "Label", "", "jage-hint", "the shader reads no texture");
    for (std::size_t si = 0; si < shared_slots.size(); ++si) {
        const std::string& slot = shared_slots[si].first;
        const std::string& texture = shared_slots[si].second;
        auto it = fields.find(slot);
        if (it == fields.end()) {
            it = fields.emplace(slot, schema::Field{}).first;
            it->second.name = it->first;
            it->second.kind = schema::Kind::AssetRef;
            it->second.type = core::fnv1a64("texture");
            it->second.doc = "a texture of the project for this slot of the shader";
        }
        FieldRef f;
        f.component = id_prefix + "material";
        f.path = "textures." + slot;
        f.field = &it->second;
        f.value = Value(texture);
        f.label = readable_label(slot);
        build_asset_field(textures, f, commit);
        if (ui::Element* row = textures.find("field-" + f.component + "-" + f.path)) {
            row->visit([&](ui::Element& el) {
                if (slot_mixed[si] && el.has_class("jage-asset-field__name")) el.set_text("- (Mixed)");
            });
            if (slot_mixed[si]) row->add_class("jage-field--mixed");
        }
    }

    // Build merged property objects for all selected materials (file values over version-matched schema defaults)
    std::vector<Value> merged_props;
    merged_props.reserve(loaded.size());
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        Value mp = schema::to_json(*types[i], types[i]->defaults);
        const Value* ver = loaded[i].value.find("version");
        const std::int64_t version = ver != nullptr && ver->is_number() ? ver->as_int() : 1;
        if (version < renderer::kMatteDefaultMaterialVersion && mp.find("_Smoothness") != nullptr)
            mp.set("_Smoothness", Value(static_cast<double>(renderer::kLegacyDefaultSmoothness)));
        if (const Value* stated = loaded[i].value.find("properties"); stated != nullptr && stated->type() == core::json::Type::Object)
            for (const auto& [k, v] : stated->as_object()) mp.set(k, v);
        merged_props.push_back(std::move(mp));
    }

    // Tiling & Offset controls paired with textures whenever _BaseMap_ST / _DetailAlbedoMap_ST is shared across all selected materials
    const auto all_have_field = [&](std::string_view fname) {
        for (const schema::Type* t : types) {
            bool found = false;
            for (const schema::Field& sf : t->fields) if (sf.name == fname) { found = true; break; }
            if (!found) return false;
        }
        return true;
    };
    const auto read_st = [&](std::size_t mat_i, std::string_view fname) -> std::array<double, 4> {
        std::array<double, 4> out{1.0, 1.0, 0.0, 0.0};
        if (const Value* v = merged_props[mat_i].find(fname); v != nullptr && v->type() == core::json::Type::Array && v->as_array().size() == 4)
            for (std::size_t k = 0; k < 4; ++k) out[k] = v->as_array()[k].as_double();
        return out;
    };
    if (all_have_field("_BaseMap_ST")) {
        const auto st0 = read_st(0, "_BaseMap_ST");
        std::uint32_t tile_mixed = 0, off_mixed = 0;
        for (std::size_t i = 1; i < merged_props.size(); ++i) {
            const auto sti = read_st(i, "_BaseMap_ST");
            if (std::fabs(sti[0] - st0[0]) > 1e-6) tile_mixed |= 1u;
            if (std::fabs(sti[1] - st0[1]) > 1e-6) tile_mixed |= 2u;
            if (std::fabs(sti[2] - st0[2]) > 1e-6) off_mixed |= 1u;
            if (std::fabs(sti[3] - st0[3]) > 1e-6) off_mixed |= 2u;
        }
        build_st_pair(textures, "field-" + id_prefix + "material-tiling", "Tiling", "_BaseMap_ST.xy: texture repeat along U and V",
            {st0[0], st0[1]}, tile_mixed, [set](std::size_t axis, double v, bool merge) {
                set(axis == 0 ? "tiling.x" : "tiling.y", Value(v), merge);
            });
        build_st_pair(textures, "field-" + id_prefix + "material-offset", "Offset", "_BaseMap_ST.zw: texture UV offset along U and V",
            {st0[2], st0[3]}, off_mixed, [set](std::size_t axis, double v, bool merge) {
                set(axis == 0 ? "offset.x" : "offset.y", Value(v), merge);
            });
    }
    if (all_have_field("_DetailAlbedoMap_ST")) {
        const auto st0 = read_st(0, "_DetailAlbedoMap_ST");
        std::uint32_t tile_mixed = 0, off_mixed = 0;
        for (std::size_t i = 1; i < merged_props.size(); ++i) {
            const auto sti = read_st(i, "_DetailAlbedoMap_ST");
            if (std::fabs(sti[0] - st0[0]) > 1e-6) tile_mixed |= 1u;
            if (std::fabs(sti[1] - st0[1]) > 1e-6) tile_mixed |= 2u;
            if (std::fabs(sti[2] - st0[2]) > 1e-6) off_mixed |= 1u;
            if (std::fabs(sti[3] - st0[3]) > 1e-6) off_mixed |= 2u;
        }
        build_st_pair(textures, "field-" + id_prefix + "material-detail_tiling", "Detail Tiling", "_DetailAlbedoMap_ST.xy: detail texture repeat along U and V",
            {st0[0], st0[1]}, tile_mixed, [set](std::size_t axis, double v, bool merge) {
                set(axis == 0 ? "detail_tiling.x" : "detail_tiling.y", Value(v), merge);
            });
        build_st_pair(textures, "field-" + id_prefix + "material-detail_offset", "Detail Offset", "_DetailAlbedoMap_ST.zw: detail texture UV offset along U and V",
            {st0[2], st0[3]}, off_mixed, [set](std::size_t axis, double v, bool merge) {
                set(axis == 0 ? "detail_offset.x" : "detail_offset.y", Value(v), merge);
            });
    }

    // Keywords section: toggleable shader/graph keywords plus readable badges for genuinely active map features
    const Value* kw0 = m0.value.find("keywords");
    if (kw0 != nullptr && kw0->type() == core::json::Type::Array && !kw0->as_array().empty()) {
        struct KwItem { std::string name; bool enabled = false, read_only = false, mixed = false; };
        std::vector<KwItem> toggles, active_chips;
        for (const Value& kv : kw0->as_array()) {
            const std::string kname = kv.find("name") != nullptr ? kv.find("name")->as_string() : std::string();
            const bool ken = kv.find("enabled") != nullptr && kv.find("enabled")->as_bool();
            const bool kro = kv.find("read_only") != nullptr && kv.find("read_only")->as_bool();
            if (kname.empty()) continue;
            bool present_all = true, mixed_kw = false, any_on = ken;
            for (std::size_t i = 1; i < loaded.size(); ++i) {
                const Value* kwi = loaded[i].value.find("keywords");
                bool found = false;
                if (kwi != nullptr && kwi->type() == core::json::Type::Array) {
                    for (const Value& ov : kwi->as_array()) {
                        if (ov.find("name") != nullptr && ov.find("name")->as_string() == kname) {
                            found = true;
                            const bool oen = ov.find("enabled") != nullptr && ov.find("enabled")->as_bool();
                            if (oen != ken) mixed_kw = true;
                            if (oen) any_on = true;
                            break;
                        }
                    }
                }
                if (!found) { present_all = false; break; }
            }
            if (!present_all) continue;
            if (kro) {
                if (any_on) active_chips.push_back(KwItem{kname, ken, true, mixed_kw});
            } else {
                toggles.push_back(KwItem{kname, ken, false, mixed_kw});
            }
        }
        if (!toggles.empty() || !active_chips.empty()) {
            ui::Element& kw_box = add_child(root, "VisualElement", id_prefix + "material-keywords", "jage-component");
            add_child(kw_box, "Label", "", "jage-title", "Keywords");
            const auto kw_label = [](std::string_view k) -> std::string {
                if (k == "_ALPHATEST_ON") return "Alpha Test";
                if (k == "_SPECULAR_SETUP") return "Specular Setup";
                if (k == "_ALPHAPREMULTIPLY_ON") return "Alpha Premultiply";
                if (k == "_RECEIVE_SHADOWS_OFF") return "No Shadows";
                if (k == "_CLEARCOAT") return "Clear Coat";
                if (k == "_TERRAIN_BLEND_HEIGHT") return "Height Blend";
                if (k == "_TERRAIN_INSTANCED_PERPIXEL_NORMAL") return "Per-Pixel Normal";
                if (k == "_NORMALMAP") return "Normal Map";
                if (k == "_EMISSION") return "Emission";
                if (k == "_OCCLUSIONMAP") return "Occlusion Map";
                if (k == "_DETAIL_MULX2") return "Detail Maps";
                return readable_label(k);
            };
            const auto chip_tooltip = [](std::string_view k) -> std::string {
                if (k == "_NORMALMAP") return "_NORMALMAP: active while _BumpMap is bound";
                if (k == "_EMISSION") return "_EMISSION: active while _EmissionMap is bound or _EmissionColor is non-zero";
                if (k == "_OCCLUSIONMAP") return "_OCCLUSIONMAP: active while _OcclusionMap is bound";
                if (k == "_DETAIL_MULX2") return "_DETAIL_MULX2: active while _DetailAlbedoMap or _DetailNormalMap is bound";
                return std::string(k);
            };
            for (const KwItem& it : toggles) {
                ui::Element& krow = add_child(kw_box, "VisualElement", "field-" + id_prefix + "material-kw-" + it.name, it.mixed ? "jage-field jage-field--mixed" : "jage-field");
                add_child(krow, "Label", "", "jage-field__label", kw_label(it.name)).set_attribute("tooltip", it.name);
                ui::Element& tog = add_child(krow, "Toggle", "", "jage-field__toggle");
                tog.set_checked(it.enabled);
                tog.toggle_class("jage-toggle--mixed", it.mixed);
                const std::string kname = it.name;
                tog.on_change = [set, kname](ui::Element& e) { set("keywords." + kname, Value(e.checked()), false); };
            }
            if (!active_chips.empty()) {
                ui::Element& chips = add_child(kw_box, "VisualElement", "", "jage-material-keywords__chips");
                for (const KwItem& it : active_chips) {
                    const std::string text = it.mixed ? (kw_label(it.name) + " (Mixed)") : kw_label(it.name);
                    add_child(chips, "Label", id_prefix + "material-kw-chip-" + it.name, "jage-keyword-chip jage-keyword-chip--on", text).set_attribute("tooltip", chip_tooltip(it.name));
                }
            }
        }
    }

    // Properties section: shared schema fields with multi-material mixed detection
    ui::Element& props = add_child(root, "VisualElement", id_prefix + "material-properties", "jage-component");
    add_child(props, "Label", "", "jage-title", multi ? (same_shader ? "Material " + shader0 : std::string("Shared Properties")) : ("Material " + m0.value.find("shader")->as_string()));
    std::vector<const Value*> other_props;
    for (std::size_t i = 1; i < merged_props.size(); ++i) other_props.push_back(&merged_props[i]);
    if (same_schema) {
        build_component_widgets(props, *type0, id_prefix + "material", merged_props[0], nullptr, commit, {}, other_props);
    } else {
        // Mixed schemas: render only fields shared by name and kind across all selected materials
        for (const schema::Field& field : type0->fields) {
            bool shared = true;
            for (std::size_t i = 1; i < types.size(); ++i) {
                bool match = false;
                for (const schema::Field& of : types[i]->fields) if (of.name == field.name && of.kind == field.kind && of.count == field.count) { match = true; break; }
                if (!match) { shared = false; break; }
            }
            if (!shared) continue;
            FieldRef f;
            f.component = id_prefix + "material";
            f.path = std::string(field.name);
            f.field = &field;
            if (const Value* v = merged_props[0].find(field.name)) f.value = *v;
            f.mixed = mixed_bits(field, f.value, other_props, field.name);
            if (const WidgetBuilder* b = widget_for(field.kind)) (*b)(props, f, commit);
            if (f.mixed != 0) show_mixed(props, f);
        }
    }

    // Temporal keys (shared across all materials, multi-select aware)
    static constexpr const char* kResponses[] = {"auto", "surface", "reactive", "none", "surface_reactive"};
    const std::string resp0 = m0.value.find("temporal_response") != nullptr ? m0.value.find("temporal_response")->as_string() : std::string("auto");
    bool resp_mixed = false;
    for (std::size_t i = 1; i < loaded.size(); ++i) {
        const std::string ri = loaded[i].value.find("temporal_response") != nullptr ? loaded[i].value.find("temporal_response")->as_string() : std::string("auto");
        if (ri != resp0) resp_mixed = true;
    }
    ui::Element& response_row = add_child(props, "VisualElement", "field-" + id_prefix + "material-temporal_response", resp_mixed ? "jage-field jage-field--mixed" : "jage-field");
    add_child(response_row, "Label", "", "jage-field__label", readable_label("temporal_response")).set_attribute("tooltip", "temporal_response: what the material gives temporal anti-aliasing: its motion, a reactive value, both or neither; auto decides by its surface");
    ui::Element& response = add_child(response_row, "Dropdown", id_prefix + "material-temporal-response", "jage-field__value jage-grow");
    response.set_attribute("choices", "auto,surface,reactive,none,surface_reactive");
    for (std::size_t k = 0; k < std::size(kResponses); ++k) if (resp0 == kResponses[k]) response.set_selected_index(k);
    response.on_change = [set](ui::Element& e) { if (e.selected_index() < std::size(kResponses)) set("temporal_response", Value(std::string(kResponses[e.selected_index()])), false); };

    const double scale0 = m0.value.find("reactive_scale") != nullptr ? m0.value.find("reactive_scale")->as_double() : 1.0;
    bool scale_mixed = false;
    for (std::size_t i = 1; i < loaded.size(); ++i) {
        const double si = loaded[i].value.find("reactive_scale") != nullptr ? loaded[i].value.find("reactive_scale")->as_double() : 1.0;
        if (std::fabs(si - scale0) > 1e-6) scale_mixed = true;
    }
    ui::Element& scale_row = add_child(props, "VisualElement", "field-" + id_prefix + "material-reactive_scale", scale_mixed ? "jage-field jage-field--mixed" : "jage-field");
    add_child(scale_row, "Label", "", "jage-field__label", readable_label("reactive_scale")).set_attribute("tooltip", "reactive_scale: the share of its reactive value the material lays, 0 to 1");
    ui::Element& scale = add_child(scale_row, "Slider", id_prefix + "material-reactive-scale", "jage-field__slider jage-grow");
    scale.set_attribute("low", "0");
    scale.set_attribute("high", "1");
    scale.set_value(scale0);
    auto fresh = std::make_shared<bool>(false);
    scale.on_pointer_trickle = [fresh](ui::Element&, ui::PointerEventRef& ev) { if (ev.kind == "down") *fresh = true; };
    scale.on_change = [set, fresh](ui::Element& e) {
        const bool merge = e.has_pseudo(ui::Pseudo::Active) && !*fresh;
        *fresh = false;
        set("reactive_scale", Value(std::clamp(e.value(), 0.0, 1.0)), merge);
    };

    const auto takes_snow = [](const Value& m) { const Value* v = m.find("lying_snow"); return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool(); };
    const bool snow0 = takes_snow(m0.value);
    const bool snow_mixed = std::any_of(loaded.begin(), loaded.end(), [&](const auto& m) { return takes_snow(m.value) != snow0; });
    ui::Element& snow_row = add_child(props, "VisualElement", "field-" + id_prefix + "material-lying_snow", snow_mixed ? "jage-field jage-field--mixed" : "jage-field");
    add_child(snow_row, "Label", "", "jage-field__label", readable_label("lying_snow")).set_attribute("tooltip", "lying_snow: whether the world's Snow lies on it; off for what moves or stands under a roof. A decal with it off lies over the snow");
    ui::Element& snow = add_child(snow_row, "Toggle", id_prefix + "material-lying-snow", "jage-field__toggle");
    snow.set_checked(snow0);
    snow.toggle_class("jage-toggle--mixed", snow_mixed);
    snow.on_change = [set](ui::Element& e) { set("lying_snow", Value(e.checked()), false); };

    const auto rain_of = [](const Value& m) { const Value* v = m.find("rain_wetness"); return v == nullptr || v->type() != core::json::Type::String ? std::string("full") : v->as_string(); };
    const std::string rain0 = rain_of(m0.value);
    const bool rain_mixed = std::any_of(loaded.begin(), loaded.end(), [&](const auto& m) { return rain_of(m.value) != rain0; });
    ui::Element& rain_row = add_child(props, "VisualElement", "field-" + id_prefix + "material-rain_wetness", rain_mixed ? "jage-field jage-field--mixed" : "jage-field");
    add_child(rain_row, "Label", "", "jage-field__label", readable_label("rain_wetness")).set_attribute("tooltip", "rain_wetness: what the rain leaves on it: full the film and its puddles, film the film alone, none nothing, for what moves or stands under a roof");
    static constexpr const char* kRain[] = {"full", "film", "none"};
    ui::Element& rain = add_child(rain_row, "Dropdown", id_prefix + "material-rain-wetness", "jage-field__value jage-grow");
    rain.set_attribute("choices", "full,film,none");
    for (std::size_t k = 0; k < std::size(kRain); ++k) if (rain0 == kRain[k]) rain.set_selected_index(k);
    rain.on_change = [set](ui::Element& e) { if (e.selected_index() < std::size(kRain)) set("rain_wetness", Value(std::string(kRain[e.selected_index()])), false); };
}

void build_material_inspector(Session& s, ui::Element& root, const std::string& path) {
    build_material_inspector_body(s, root, {path}, false, "");
}

namespace {
// Each selected entity's value after an edit of the primary's field to `v`: a vector takes only the changed axes, a rotation only
// the changed euler angles, anything else `v` itself.
Value selection_values(Session& s, const Value& ids, const std::string& type, const FieldRef& f, const Value& v) {
    Array out;
    const OpenDocument* d = s.active();
    const bool euler = shown_as_euler(f.field->kind), vec = vector_kind(f.field->kind);
    std::vector<std::size_t> changed;
    const std::array<double, 3> before = euler ? euler_of(f.value) : std::array<double, 3>{}, after = euler ? euler_of(v) : std::array<double, 3>{};
    if (euler) { for (std::size_t i = 0; i < 3; ++i) if (std::fabs(after[i] - before[i]) > 1e-9) changed.push_back(i); }
    else if (vec && v.type() == core::json::Type::Array) {
        for (std::size_t i = 0; i < v.as_array().size(); ++i) {
            const Value* was = f.value.type() == core::json::Type::Array && i < f.value.as_array().size() ? &f.value.as_array()[i] : nullptr;
            if (was == nullptr || core::json::write(*was) != core::json::write(v.as_array()[i])) changed.push_back(i);
        }
    }
    for (const Value& idv : ids.as_array()) {
        const scene::Entity* e = d != nullptr ? s.inspected_document()->find(scene::LocalId::parse(idv.as_string())) : nullptr;
        const auto it = e != nullptr ? e->components.find(type) : decltype(e->components.end()){};
        const Value* mine = e != nullptr && it != e->components.end() ? value_at(it->second, f.path) : nullptr;
        if ((!euler && !vec) || mine == nullptr || mine->type() != core::json::Type::Array || v.type() != core::json::Type::Array) { out.push_back(v); continue; }
        if (euler) {
            std::array<double, 3> e3 = euler_of(*mine);
            for (const std::size_t i : changed) e3[i] = after[i];
            Array q;
            for (const double c : quaternion_of(e3)) q.emplace_back(c);
            out.emplace_back(Value(std::move(q)));
            continue;
        }
        Array a = mine->as_array();
        for (const std::size_t i : changed) if (i < a.size()) a[i] = v.as_array()[i];
        out.emplace_back(Value(std::move(a)));
    }
    return Value(std::move(out));
}

void build_volume_curve_widget(Session& s, ui::Element& parent, const std::string& path, const std::string& id_prefix,
                               const VolumeCurveDesc& desc, const Value& entry) {
    const std::string cname(desc.name);
    const bool ov = entry.find("override") != nullptr && entry.find("override")->type() == core::json::Type::Bool && entry.find("override")->as_bool();
    std::vector<std::array<double, 4>> keys;
    if (const Value* ks = entry.find("keys"); ks != nullptr && ks->type() == core::json::Type::Array) {
        for (const Value& k : ks->as_array()) {
            if (k.type() != core::json::Type::Array || k.as_array().size() < 2) continue;
            const auto& a = k.as_array();
            keys.push_back({a[0].as_double(), a[1].as_double(), a.size() > 2 ? a[2].as_double() : 0.0, a.size() > 3 ? a[3].as_double() : 0.0});
        }
    }
    const auto commit_keys = [&s, path, cname](const std::vector<std::array<double, 4>>& next) {
        core::json::Array arr;
        for (const auto& k : next) {
            core::json::Array e;
            for (double v : k) e.emplace_back(v);
            arr.emplace_back(std::move(e));
        }
        (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value("ColorCurves")}, {"param", Value(cname)}, {"value", Value(std::move(arr))}, {"override", Value(true)}}));
    };

    ui::Element& box = add_child(parent, "VisualElement", id_prefix + "volume-param-ColorCurves-" + cname, "jage-component");
    ui::Element& head = add_child(box, "VisualElement", "", "jage-row");
    ui::Element& tog = add_child(head, "Toggle", id_prefix + "volume-override-ColorCurves-" + cname, "");
    tog.set_checked(ov);
    tog.set_attribute("tooltip", "Override ColorCurves." + cname);
    tog.on_change = [&s, path, cname](ui::Element& t) {
        (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value("ColorCurves")}, {"param", Value(cname)}, {"override", Value(t.checked())}}));
    };
    add_child(head, "Label", "", "jage-grow", std::string(desc.label));
    ui::Element& add_btn = add_child(head, "Button", id_prefix + "volume-curve-add-" + cname, "jage-ghost", "+ Key");
    add_btn.on_click = [commit_keys, keys](ui::Element&) {
        auto next = keys;
        if (next.empty()) { next.push_back({0.0, 0.0, 1.0, 1.0}); next.push_back({1.0, 1.0, 1.0, 1.0}); }
        else next.push_back({0.5, 0.5, 1.0, 1.0});
        commit_keys(next);
    };
    ui::Element& reset_btn = add_child(head, "Button", id_prefix + "volume-curve-reset-" + cname, "jage-ghost", "Reset");
    reset_btn.on_click = [commit_keys](ui::Element&) { commit_keys({}); };

    // Live Hermite curve preview painted onto a custom VisualElement
    ui::Element& cv = add_child(box, "VisualElement", id_prefix + "volume-value-ColorCurves-" + cname, "");
    cv.set_inline_property("height", "56px");
    cv.set_inline_property("width", "100%");
    renderer::Curve eval;
    for (const auto& k : keys) eval.keys.push_back(renderer::CurveKey{static_cast<float>(k[0]), static_cast<float>(k[1]), static_cast<float>(k[2]), static_cast<float>(k[3])});
    cv.on_paint = [eval, keys](ui::Element&, ui::DrawList& dl, const ui::Rect& r) {
        if (r.width <= 4.0f || r.height <= 4.0f) return;
        const float rad[4] = {3.0f, 3.0f, 3.0f, 3.0f};
        dl.rect(r, ui::Color{0.08f, 0.09f, 0.11f, 1.0f}, rad);
        const ui::Color grid{0.19f, 0.21f, 0.25f, 1.0f};
        for (int g = 1; g < 4; ++g) {
            const float gx = r.x + r.width * (static_cast<float>(g) * 0.25f);
            const float gy = r.y + r.height * (static_cast<float>(g) * 0.25f);
            dl.line(gx, r.y, gx, r.y + r.height, 1.0f, grid);
            dl.line(r.x, gy, r.x + r.width, gy, 1.0f, grid);
        }
        const ui::Color stroke{0.50f, 0.70f, 1.0f, 1.0f};
        constexpr int kSegs = 32;
        float px = r.x, py = r.y + r.height * (1.0f - std::clamp(eval.evaluate(0.0f), 0.0f, 1.0f));
        for (int i = 1; i <= kSegs; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kSegs);
            const float nx = r.x + r.width * t;
            const float ny = r.y + r.height * (1.0f - std::clamp(eval.evaluate(t), 0.0f, 1.0f));
            dl.line(px, py, nx, ny, 1.5f, stroke);
            px = nx;
            py = ny;
        }
        const float krad[4] = {2.0f, 2.0f, 2.0f, 2.0f};
        const ui::Color dot{0.94f, 0.96f, 1.0f, 1.0f};
        for (const auto& k : keys) {
            const float kx = r.x + r.width * static_cast<float>(std::clamp(k[0], 0.0, 1.0));
            const float ky = r.y + r.height * (1.0f - static_cast<float>(std::clamp(k[1], 0.0, 1.0)));
            dl.rect({kx - 3.0f, ky - 3.0f, 6.0f, 6.0f}, dot, krad);
        }
    };

    for (std::size_t ki = 0; ki < keys.size(); ++ki) {
        ui::Element& kr = add_child(box, "VisualElement", "", "jage-row");
        add_child(kr, "Label", "", "jage-dim", "T");
        ui::Element& tf = add_child(kr, "TextField", "", "jage-grow", core::json::shortest_number(keys[ki][0]));
        tf.set_attribute("is-delayed", "true");
        tf.on_change = [commit_keys, keys, ki](ui::Element& e) {
            char* end = nullptr;
            const double v = std::strtod(e.text().c_str(), &end);
            if (end == e.text().c_str() || !std::isfinite(v)) return;
            auto next = keys;
            next[ki][0] = std::clamp(v, 0.0, 1.0);
            commit_keys(next);
        };
        add_child(kr, "Label", "", "jage-dim", "V");
        ui::Element& vf = add_child(kr, "TextField", "", "jage-grow", core::json::shortest_number(keys[ki][1]));
        vf.set_attribute("is-delayed", "true");
        vf.on_change = [commit_keys, keys, ki](ui::Element& e) {
            char* end = nullptr;
            const double v = std::strtod(e.text().c_str(), &end);
            if (end == e.text().c_str() || !std::isfinite(v)) return;
            auto next = keys;
            next[ki][1] = v;
            commit_keys(next);
        };
        ui::Element& del = add_child(kr, "Button", "", "jage-ghost", "x");
        del.on_click = [commit_keys, keys, ki](ui::Element&) {
            auto next = keys;
            next.erase(next.begin() + static_cast<std::ptrdiff_t>(ki));
            commit_keys(next);
        };
    }
}

void build_volume_param_row(Session& s, ui::Element& parent, const std::string& path, const std::string& id_prefix,
                            const std::string& effect, const VolumeParamDesc& desc, const Value& entry) {
    const std::string pname(desc.name);
    const bool ov = entry.find("override") != nullptr && entry.find("override")->type() == core::json::Type::Bool && entry.find("override")->as_bool();
    const Value val = entry.find("value") != nullptr ? *entry.find("value") : Value(0.0);
    const auto set_val = [&s, path, effect, pname](const Value& v, bool merge) {
        (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value(effect)}, {"param", Value(pname)}, {"value", v}, {"merge", Value(merge)}}));
    };
    const auto set_ov = [&s, path, effect, pname](bool on) {
        (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value(effect)}, {"param", Value(pname)}, {"override", Value(on)}}));
    };

    // Synthetic fields for Color and Texture reuse Inspector's native color picker and asset picker.
    static std::map<std::string, schema::Field, std::less<>> synth_fields;

    if (desc.kind == VolumeParamKind::Texture) {
        ui::Element& wrap = add_child(parent, "VisualElement", id_prefix + "volume-param-" + effect + "-" + pname, "jage-row");
        ui::Element& tog = add_child(wrap, "Toggle", id_prefix + "volume-override-" + effect + "-" + pname, "");
        tog.set_checked(ov);
        tog.set_attribute("tooltip", "Override " + effect + "." + pname);
        tog.on_change = [set_ov](ui::Element& t) { set_ov(t.checked()); };
        const std::string fkey = "vol-tex-" + effect + "-" + pname;
        auto it = synth_fields.find(fkey);
        if (it == synth_fields.end()) {
            it = synth_fields.emplace(fkey, schema::Field{}).first;
            it->second.name = it->first;
            it->second.kind = schema::Kind::AssetRef;
            it->second.type = core::fnv1a64("texture");
            it->second.doc = it->first;
        }
        std::string tex = val.type() == core::json::Type::String ? val.as_string() : std::string();
        if (const assets::Database* db = s.assets(); db != nullptr && !tex.empty() && !assets::AssetId::parse(tex).valid())
            if (const auto rec = db->find_path(tex)) tex = rec->id.str();
        ui::Element& holder = add_child(wrap, "VisualElement", id_prefix + "volume-value-" + effect + "-" + pname, "jage-grow");
        FieldRef f;
        f.component = id_prefix + "volume-" + effect;
        f.path = pname;
        f.field = &it->second;
        f.value = Value(tex);
        f.label = std::string(desc.label);
        const FieldCommit commit = [&s, set_val](const FieldRef&, const Value& v, bool) {
            std::string chosen = v.type() == core::json::Type::String ? v.as_string() : std::string();
            if (const assets::Database* db = s.assets(); db != nullptr && !chosen.empty())
                if (const auto rec = db->find(assets::AssetId::parse(chosen))) chosen = rec->path;
            set_val(Value(chosen), false);
        };
        build_asset_field(holder, f, commit);
        return;
    }

    ui::Element& row = add_child(parent, "VisualElement", id_prefix + "volume-param-" + effect + "-" + pname, "jage-field");
    ui::Element& tog = add_child(row, "Toggle", id_prefix + "volume-override-" + effect + "-" + pname, "");
    tog.set_checked(ov);
    tog.set_attribute("tooltip", "Override " + effect + "." + pname);
    tog.on_change = [set_ov](ui::Element& t) { set_ov(t.checked()); };
    add_child(row, "Label", "", "jage-field__label", std::string(desc.label)).set_attribute("tooltip", effect + "." + pname);
    const std::string val_id = id_prefix + "volume-value-" + effect + "-" + pname;

    if (desc.kind == VolumeParamKind::Bool) {
        ui::Element& b = add_child(row, "Toggle", val_id, "");
        b.set_checked(val.type() == core::json::Type::Bool && val.as_bool());
        b.on_change = [set_val](ui::Element& e) { set_val(Value(e.checked()), false); };
        return;
    }
    if (desc.kind == VolumeParamKind::Enum) {
        std::string choices;
        std::size_t selected = 0;
        const std::int64_t cur = val.is_number() ? val.as_int() : 0;
        for (std::size_t i = 0; i < desc.choices.size(); ++i) {
            ui::append_choice(choices, desc.choices[i].name);
            if (desc.choices[i].value == cur) selected = i;
        }
        ui::Element& dd = add_child(row, "Dropdown", val_id, "jage-field__value jage-grow");
        dd.set_attribute("choices", choices);
        dd.set_selected_index(selected);
        dd.on_change = [desc, set_val](ui::Element& e) {
            if (e.selected_index() < desc.choices.size()) set_val(Value(desc.choices[e.selected_index()].value), false);
        };
        return;
    }
    if (desc.kind == VolumeParamKind::Color) {
        row.add_class("jage-field--color");
        const std::string fkey = "vol-col-" + effect + "-" + pname;
        auto it = synth_fields.find(fkey);
        if (it == synth_fields.end()) {
            it = synth_fields.emplace(fkey, schema::Field{}).first;
            it->second.name = it->first;
            it->second.kind = schema::Kind::Color;
            it->second.has_min = !desc.hdr;
            it->second.has_max = !desc.hdr;
            it->second.min = 0.0;
            it->second.max = 1.0;
        }
        FieldRef f;
        f.component = id_prefix + "volume-" + effect;
        f.path = pname;
        f.field = &it->second;
        f.value = val;
        f.label = std::string(desc.label);
        ui::Element& swatch = add_child(row, "VisualElement", val_id, "jage-field__value jage-grow jage-color-field");
        ui::Element& fill = add_child(swatch, "VisualElement", "", "jage-color-field__fill");
        ui::Element& intensity = add_child(fill, "Label", "", "jage-color-field__intensity");
        ui::Element& track = add_child(swatch, "VisualElement", "", "jage-color-field__alpha-track");
        ui::Element& alpha = add_child(track, "VisualElement", "", "jage-color-field__alpha");
        for (ui::Element* e : {&fill, &intensity, &track, &alpha}) e->set_picking(false);
        paint_color_field(fill, alpha, intensity, val, desc.hdr);
        const FieldCommit commit = [set_val](const FieldRef&, const Value& v, bool merge) { set_val(v, merge); };
        attach_color_picker(row, swatch, f, commit, &s);
        return;
    }
    if (desc.kind == VolumeParamKind::Vec2 || desc.kind == VolumeParamKind::Vec4) {
        const std::size_t n = desc.kind == VolumeParamKind::Vec2 ? 2u : 4u;
        std::array<double, 4> cur{0, 0, 0, 0};
        if (val.type() == core::json::Type::Array)
            for (std::size_t i = 0; i < std::min(n, val.as_array().size()); ++i)
                if (val.as_array()[i].is_number()) cur[i] = val.as_array()[i].as_double();
        ui::Element& box = add_child(row, "VisualElement", val_id, "jage-vector jage-grow");
        static constexpr const char* kAxisLbl[4] = {"X", "Y", "Z", "W"};
        static constexpr const char* kAxisCls[4] = {"jage-axis jage-axis--x", "jage-axis jage-axis--y", "jage-axis jage-axis--z", "jage-axis jage-axis--w"};
        for (std::size_t i = 0; i < n; ++i) {
            ui::Element& cell = add_child(box, "VisualElement", "", kAxisCls[i]);
            add_child(cell, "Label", "", "jage-axis__label", kAxisLbl[i]);
            ui::Element& tf = add_child(cell, "TextField", "", "jage-axis__value jage-grow", core::json::shortest_number(cur[i]));
            tf.set_attribute("is-delayed", "true");
            tf.on_change = [cur, n, i, set_val](ui::Element& e) {
                char* end = nullptr;
                const double parsed = std::strtod(e.text().c_str(), &end);
                if (end == e.text().c_str() || *end != '\0' || !std::isfinite(parsed)) return;
                auto next = cur;
                next[i] = parsed;
                core::json::Array arr;
                for (std::size_t k = 0; k < n; ++k) arr.emplace_back(next[k]);
                set_val(Value(std::move(arr)), false);
            };
        }
        return;
    }

    // Float / Int parameter: optional slider + numeric text field
    const bool is_int = desc.kind == VolumeParamKind::Int;
    const double cur = val.is_number() ? val.as_double() : 0.0;
    const std::string cur_text = is_int ? std::to_string(core::saturate_cast<std::int64_t>(std::round(cur))) : core::json::shortest_number(cur);
    ui::Element& text = add_child(row, "TextField", val_id, "jage-field__value jage-grow", cur_text);
    text.set_attribute("is-delayed", "true");
    attach_number_fit(text, is_int ? std::string() : num_calm(cur));
    text.on_change = [is_int, set_val](ui::Element& e) {
        const std::string full = number_full_text(e);
        char* end = nullptr;
        const double parsed = std::strtod(full.c_str(), &end);
        if (end == full.c_str() || *end != '\0' || !std::isfinite(parsed)) return;
        set_val(is_int ? Value(core::saturate_cast<std::int64_t>(std::round(parsed))) : Value(parsed), false);
    };
    if (desc.has_range) {
        ui::Element& slider = add_child(row, "Slider", id_prefix + "volume-slider-" + effect + "-" + pname, "jage-field__slider");
        slider.set_attribute("low", core::json::shortest_number(desc.min));
        slider.set_attribute("high", core::json::shortest_number(desc.max));
        slider.set_value(std::clamp(cur, desc.min, desc.max));
        auto fresh = std::make_shared<bool>(false);
        slider.on_pointer_trickle = [fresh](ui::Element&, ui::PointerEventRef& ev) { if (ev.kind == "down") *fresh = true; };
        slider.on_change = [is_int, fresh, set_val](ui::Element& e) {
            const bool merge = e.has_pseudo(ui::Pseudo::Active) && !*fresh;
            *fresh = false;
            const double v = e.value();
            set_val(is_int ? Value(core::saturate_cast<std::int64_t>(std::round(v))) : Value(v), merge);
        };
    }
}

constexpr std::string_view kPlayHint = "play mode: changes are lost on Stop; right-click a changed value for Keep After Stop";

static void refresh_lod_choice(Session& s, ui::Element& line) {
    auto& view = scene_view(s);
    const auto id = s.primary();
    std::string text;
    if (auto* renderer = view.renderer()) {
        const auto ids = view.world_entities({&id, 1});
        const auto* world = view.shown_world();
        for (const auto entity : ids) {
            if (!world || std::ranges::binary_search(ids, ecs::parent_of(*world, ecs::Entity::from_id(entity)).id())) continue;
            const auto choice = renderer->lod_choice(entity, world->id());
            if (choice.wanted != 0xFFFFFFFFu)
                text = "LOD wanted " + std::to_string(choice.wanted) + ", drawn " + (choice.drawn == 0xFFFFFFFFu ? std::string("none") : std::to_string(choice.drawn));
            break;
        }
    }
    if (line.text() == text) return;
    line.set_inline_property("display", text.empty() ? "none" : "flex");
    line.set_text(text);
}

class InspectorPanel : public Panel {
    static void environment(Session& s, const OpenDocument& d, ui::Element& root) {
        const schema::Type* type = schema::find_type("Environment");
        if (type == nullptr) return;
        const scene::Document* document = s.playing() ? s.play_document() : d.doc.get();
        if (!document) return;
        const Value fields = environment_fields(*document, *type);
        const FieldCommit commit = [&s, document, revision = type->revision](const FieldRef& f, const Value& value, bool merge) {
            const schema::Type* current = schema::find_type("Environment");
            if (current == nullptr || current->revision != revision || s.active() == nullptr || (s.playing() ? s.play_document() : s.active()->doc.get()) != document) return;
            const auto result = s.run("environment.set", obj({{"field", Value(f.path)}, {"value", value}, {"merge", Value(merge)}}));
            if (!result.ok) { s.log(core::Severity::Warning, "editor", result.error); s.touch("environment"); }
        };
        ensure_registered();
        add_child(root, "Label", "inspector-environment", "jage-title", "Environment / " + d.name);
        {
            const EffectiveEnvironment eff = resolve_effective_environment(s);
            const bool self_wins = eff.valid && eff.scene == d.name && eff.entity.empty();
            add_child(root, "Label", "inspector-environment-effective", self_wins ? "jage-dim" : "jage-hint", eff.summary);
        }
        if (s.playing()) add_child(root, "Label", "environment-play-hint", "jage-hint", kPlayHint);
        const FieldMenuScope menu_scope(s, {});
        auto group = [&](const char* title) -> ui::Element& {
            auto& box = add_child(root, "VisualElement", "", "jage-component");
            add_child(box, "Label", "", "jage-struct__title", title);
            return box;
        };
        auto& light = group("Sky and ambient light");
        auto& reflections = group("Reflections");
        auto& fog = group("Fog");
        const auto mode = [&](const char* key, const char* text) {
            const auto* v = fields.find(key);
            return v != nullptr && v->type() == core::json::Type::String && v->as_string() == text;
        };
        const auto* enabled = fields.find("fog");
        const bool fog_on = enabled != nullptr && enabled->type() == core::json::Type::Bool && enabled->as_bool();
        const bool linear = mode("fog_mode", "Linear");
        for (const auto& field : type->fields) {
            const std::string_view key = field.name;
            if (field.hidden) continue;
            if (key == "ambient_intensity" && !mode("ambient_mode", "Skybox")) continue;
            if (key == "ambient_sky_color" && mode("ambient_mode", "Skybox")) continue;
            if ((key == "ambient_equator_color" || key == "ambient_ground_color") && !mode("ambient_mode", "Trilight")) continue;
            if (key == "custom_reflection" && !mode("reflection_mode", "Custom")) continue;
            if (key.starts_with("fog_") && !fog_on) continue;
            if (key == "fog_density" && linear) continue;
            if ((key == "fog_start" || key == "fog_end" || key == "fog_height_scale" || key == "fog_display_mix") && !linear) continue;
            const bool reflection = key.starts_with("reflection_") || key == "custom_reflection";
            auto& target = key.starts_with("fog") ? fog : (reflection ? reflections : light);
            const std::string label = key == "ambient_sky_color" && mode("ambient_mode", "Flat") ? "Ambient Color" : "";
            build_field_row(target, field, "Environment", fields, nullptr, commit, {}, {}, label, false);
        }
    }
    // a world with nothing selected: its vegetation table through the schema-driven widgets, every edit vegetation.table (manual 48, "Editor")
    static void vegetation_table(Session& s, const OpenDocument& d, ui::Element& root) {
        const std::string world = d.name;
        ui::Element& box = add_child(root, "VisualElement", "inspector-vegetation-table", "jage-component");
        add_child(box, "Label", "", "jage-title", "Vegetation Table " + d.doc->vegetation_table());
        // from the open document: reading a large world's again takes a third of a second on every rebuild
        vegetation::Table table;
        std::string error, dir;
        bool present = false;
        const schema::Type* type = schema::find_type("VegetationTable");
        if (s.project() == nullptr || !s.project()->scene_path(world, "", dir, error) || !vegetation::load_world_table(*s.project(), *d.doc, dir, table, present, error) || type == nullptr) { add_child(box, "Label", "", "jage-hint", type == nullptr ? "the VegetationTable schema type is not registered" : error); return; }
        const std::uint64_t type_rev = type->revision;
        const FieldCommit commit = [&s, world, type_rev](const FieldRef& f, const Value& v, bool) {
            const schema::Type* cur = schema::find_type("VegetationTable");
            if (cur == nullptr || cur->revision != type_rev) return;
            const CommandResult r = s.run("vegetation.table", obj({{"world", Value(world)}, {"field", Value(f.path)}, {"value", v}}));
            if (!r.ok) s.log(core::Severity::Warning, "editor", "vegetation.table " + f.path + ": " + r.error);
        };
        build_component_widgets(box, *type, "VegetationTable", vegetation::table_to_json(table.source, true), nullptr, commit);
        const auto* stream = scene_view(s).streamed();
        const auto* live = stream && stream->name == world && stream->cells ? stream->cells->cells.get() : nullptr;
        for (std::size_t p = 0; p < table.source.plants.size(); ++p) {
            const vegetation::VegetationPlant& v = table.source.plants[p];
            const auto& row = table.plants[p];
            const auto drawn = live ? live->levels(p) : std::vector<vegetation::DrawnLevel>{};
            std::string detail = "Plant " + std::to_string(p) + " " + std::string(schema::intern_text(v.name));
            for (std::uint32_t l = 0; l < row.levels; ++l) {
                const auto& key = table.key_meshes[row.first_key + l];
                detail += "   L" + std::to_string(l) + " ";
                const auto triangles = l < drawn.size() && drawn[l].mesh == key.mesh ? drawn[l].triangles :
                    key.level == 0 && s.assets() ? assets::mesh_triangles(*s.assets(), assets::AssetId{key.mesh}) : 0;
                detail += triangles ? std::to_string(triangles) + (triangles == 1 ? " triangle" : " triangles") : assets::AssetId{key.mesh}.str();
                if (l > 0 && row.own) detail += " (one of " + std::to_string(v.own_levels[l - 1].share) + ")";
            }
            auto* levels = box.find("table-VegetationTable-plants." + std::to_string(p) + ".own_levels");
            ui::Element& panel = levels ? *levels : box;
            add_child(panel, "Label", "vegetation-plant-" + std::to_string(p), "jage-hint", detail);
            if (row.own || s.assets() == nullptr || s.writing_assets()) continue;
            const assets::LevelMeshes set = assets::level_meshes_of(*s.assets(), assets::AssetId{v.mesh.id});
            if (set.meshes.empty()) continue;
            if (set.meshes.size() > vegetation::kMaxLevels) {
                add_child(panel, "Label", "", "jage-hint", set.name + " has " + std::to_string(set.meshes.size()) + " levels, a plant takes at most four");
                continue;
            }
            const std::string id = assets::AssetId{v.mesh.id}.str();
            ui::Element& take = add_child(panel, "Button", "vegetation-levels-" + std::to_string(p), "jage-ghost", "Use the " + std::to_string(set.meshes.size()) + " Levels of " + set.name + " for Plant " + std::to_string(p));
            take.on_click = [&s, world, p, id](ui::Element&) {
                const CommandResult r = s.run("vegetation.levels", obj({{"world", Value(world)}, {"plant", Value(static_cast<std::int64_t>(p))}, {"model", Value(id)}}));
                if (!r.ok) s.log(core::Severity::Warning, "editor", "vegetation.levels: " + r.error);
            };
        }
    }
public:
    std::string_view id() const noexcept override { return "inspector"; }
    [[nodiscard]] bool holds_pointer(Session& s) override { return s.material_preview_drag.active || waits_; }
    void tick(Session& s, ui::Element& root, float dt) override {
        s.settle_inspector_lock();
        const std::shared_ptr<const InspectorSubject> lock = s.inspector_lock();
        const InspectorScope scope(s, lock);
        waits_ = false;
        // these build the panel at once, whoever holds a field: its handlers point at what is gone
        const bool moved = lock != built_lock_ || scope.holds() != built_held_ || s.playing() != built_playing_ || scene_of(s) != built_scene_;
        const bool at_once = moved || schema::registration_revision() != built_schema_revision_;
        dirty = dirty || at_once;
        if (!scope.holds()) return;
        if (why_refresh(s)) dirty = true;
        // a set another program or an undo wrote
        if (const auto set = assets::is_texture_set_path(s.asset_selection) && s.assets() != nullptr ? s.assets()->find_path(s.asset_selection) : nullptr; set != nullptr && set->content_hash != shown_set_) { shown_set_ = set->content_hash; dirty = true; }
        refresh_audio_inspector(s, root);
        refresh_reflection_probe_line(s, root);
        if (auto* line = root.find("inspector-lod-choice")) refresh_lod_choice(s, *line);
        refresh_weather_land_line(s, root);
        refresh_weather_sky_notice(s, root);
        if (root.find("inspector-weather-land") != nullptr && (root.find("weather-no-sky") != nullptr) != lacks_sky(s)) dirty = true;
        // the running game gives and takes colliders without an edit
        if (s.playing() && body_card_.valid() && (root.find("rigidbody-no-shape") != nullptr) != lacks_shape(s, body_card_)) dirty = true;
        if (s.graph_choice.serial != built_graph_ && s.inspector_lock() == nullptr) dirty = true;
        if (content_revision(s) != built_content_) dirty = true;
        if (s.schema_work() != built_schema_build_ || s.schema_error() != built_schema_error_) dirty = true;
        if (collect_method_conditions(s)) dirty = true;
        if (ui_key_ != 0 && ui_key_ != ui_issues_key(s)) dirty = true;  // a document made, dropped, reloaded or with other issues
        if (!s.inspected_volume.empty() && s.assets() != nullptr) {
            const std::string full = s.assets()->checked_file(s.inspected_volume);
            platform::FileIdentity fid;
            if (!full.empty() && platform::file_identity(full, fid) && (full != watched_volume_file_ || fid != watched_volume_id_)) {
                watched_volume_file_ = full;
                watched_volume_id_ = fid;
                dirty = true;
                s.touch("volume");
            }
        } else {
            watched_volume_file_.clear();
        }
        // while a press lasts here or in the Scene view, or a field is typed in, new numbers go into the fields that stand; its end builds the panel again
        const Hand hand = hand_of(root);
        const bool other = subject_of(s) != built_subject_;
        if (hand == Hand::None) dirty = dirty || std::exchange(numbers_written_, false);
        else if (!at_once && (hand == Hand::Field || !dirty) && (dirty || built_version != s.version()) && !other) {
            if (hand == Hand::Elsewhere || written_version_ != s.version()) whole_ = write_numbers(s, root, hand == Hand::Field);
            written_version_ = s.version();
            if (whole_ && !dirty) built_version = s.version();
            waits_ = hand == Hand::Field && (dirty || !whole_);
        }
        // a typed text belongs to its object: another one is shown once the field or its window is left, and the press that leaves it does nothing there
        const bool typed = types_in(root);
        if (typed && other && !at_once && root.document()->window_active()) {
            waits_ = over_other_ = true;
        } else if ((std::exchange(over_other_, false) || typed) && other) {
            dirty = true;
            root.document()->release(&root);
        }
        // an open Add Component list is the person's: the panel is built once it closes, and until then nothing that stands in it takes the pointer
        const ui::Element* add = !moved && (dirty || built_version != s.version()) ? root.find("inspector-add") : nullptr;
        if (add != nullptr && root.document() != nullptr && root.document()->has_open_dropdown(*add) && root.document()->window_active()) {
            waits_ = true;
            if (root.find("inspector-waits") == nullptr) {
                ui::Element& cover = add_child(root, "VisualElement", "inspector-waits");
                cover.set_picking(true);
                cover.set_inline_style("position: absolute; left: 0; top: 0; right: 0; bottom: 0;");
            }
        }
        fit_labels(root);
        if (!at_once && !other && !live_ids_.empty() && (!dirty || waits_)) follow_play(s, root, dt, hand);
        fit_numbers(root);
    }
    // the first picture of a rebuild shows the fitted numbers already
    void restored(Session& s, ui::Element& root) override {
        if (root.document() == nullptr) return;
        (void)root.document()->update(0);
        if (!live_ids_.empty()) {
            const InspectorScope scope(s, built_lock_);
            if (scope.holds()) follow_play(s, root, 0, hand_of(root));
            (void)root.document()->update(0);
        }
        fit_labels(root);
        (void)root.document()->update(0);
        fit_numbers(root);
    }
    // Whose hand holds the panel's fields: a press on a field or typing in one, or a press outside the panel.
    // Any other press inside (a button, a curve) builds the panel as ever and goes over to its new element.
    enum class Hand { None, Elsewhere, Field };
    static Hand hand_of(const ui::Element& root) {
        const ui::Document* doc = root.document();
        if (doc == nullptr) return Hand::None;
        const auto inside = [&](const ui::Element* e) { for (; e != nullptr; e = e->parent()) if (e == &root) return true; return false; };
        if (types_in(root)) return Hand::Field;
        const ui::Element* held = doc->captured();
        if (held == nullptr) return Hand::None;
        if (!inside(held)) return Hand::Elsewhere;
        for (const ui::Element* e = held; e != &root; e = e->parent())
            if (e->type() == "TextField" || e->type() == "Slider" || e->has_class("jage-field__label--scrub") || e->has_class("jage-axis__label")) return Hand::Field;
        return Hand::None;
    }
    static bool types_in(const ui::Element& root) {
        const ui::Element* f = root.document() != nullptr ? root.document()->focused() : nullptr;
        if (f == nullptr || !typed_in(*f)) return false;
        while (f != nullptr && f != &root) f = f->parent();
        return f != nullptr;
    }
    // a field that reports each key (a search) is none: what it asks for has to show
    static bool typed_in(const ui::Element& e) { return e.type() == "TextField" && e.text_edited() && e.has_pseudo(ui::Pseudo::Focus) && e.attribute("is-delayed") == "true"; }
    static bool graph_shown(const Session& s) { return s.graph_choice.shown && s.inspector_lock() == nullptr; }
    static const InspectorContent* content_shown(const Session& s) { return s.inspected_content.empty() || s.inspector_lock() != nullptr ? nullptr : inspector_content_registry.find(s.inspected_content); }
    static std::uint64_t content_revision(Session& s) {
        const InspectorContent* c = content_shown(s);
        return c != nullptr && c->revision != nullptr && c->build != nullptr ? c->revision(s) : 0;
    }
    static std::string scene_of(const Session& s) {
        std::string key = s.active() != nullptr ? s.active()->name + "#" + std::to_string(s.active()->opened) : std::string();
        return key;
    }
    // What the fields write to: with another one the panel is built at once under a drag.
    static std::string subject_of(const Session& s) {
        std::string key = scene_of(s) + "|" + s.primary().str();
        for (const scene::LocalId id : s.selection()) key += "," + id.str();
        key += "|" + s.inspected_material + "|" + s.inspected_volume + "|" + s.inspected_texture;
        if (assets::is_texture_set_path(s.asset_selection)) key += "|set " + s.asset_selection;
        if (graph_shown(s)) key += "|graph " + std::to_string(s.graph_choice.serial);
        if (content_shown(s) != nullptr) key += "|content " + s.inspected_content;
        for (const std::string& m : s.inspected_materials) key += "," + m;
        return key;
    }
    // The panel as it would be built now, its numbers written into the fields that stand; false when more than numbers differs,
    // which writes nothing unless `part` asks for what still fits.
    bool write_numbers(Session& s, ui::Element& root, bool part) {
        ui::Element now("VisualElement");
        fill(s, now);
        std::vector<std::pair<ui::Element*, const ui::Element*>> numbers;
        const bool whole = same_children(root.content_container(), now, numbers);
        if (!whole && !part) return false;
        numbers_written_ = true;
        paint_numbers(numbers);
        return whole;
    }
    static void paint_numbers(const std::vector<std::pair<ui::Element*, const ui::Element*>>& numbers) {
        for (const auto& [field, next] : numbers) {
            if (field->type() == "Slider") { field->set_value(next->value()); continue; }
            const std::string full = next->attribute("data-number");
            const bool moves = !next->attribute("data-calm").empty();
            const std::string text = moves ? moving_number(std::strtod(full.c_str(), nullptr)) : full;
            field->set_attribute("data-number", full);
            field->set_attribute("data-calm", text);
            field->set_attribute("data-moving", moves ? "1" : "");
            field->set_attribute("data-short", text == full ? "" : text);
            field->repaint_text(field->has_pseudo(ui::Pseudo::Focus) ? full : text);
        }
    }
    // Side by side without the pickers a person opened, which stand between the rows of the panel alone.
    static bool same_children(const ui::Element& stands, const ui::Element& next, std::vector<std::pair<ui::Element*, const ui::Element*>>& numbers) {
        bool same = true;
        std::size_t at = 0;
        for (std::size_t i = 0; i < stands.child_count(); ++i) {
            if (stands.child(i)->has_class("jage-picker")) continue;
            if (at == next.child_count()) return false;
            same = same_but_numbers(*stands.child(i), *next.child(at), numbers) && same;
            ++at;
        }
        return same && at == next.child_count();
    }
    // Every difference in a number goes into `numbers`, also beside a part that differs in more.
    static bool same_but_numbers(ui::Element& stands, const ui::Element& next, std::vector<std::pair<ui::Element*, const ui::Element*>>& numbers) {
        if (next.has_class("jage-scroller") && stands.has_class("jage-scroller")) return true;  // a scroll view's own scrollers follow its layout
        if (stands.type() != next.type() || stands.name() != next.name() || stands.classes() != next.classes() || stands.enabled() != next.enabled() || stands.checked() != next.checked() ||
            stands.selected_index() != next.selected_index() || (stands.value() != next.value() && next.type() != "Slider")) return false;
        if (typed_in(stands)) return true;  // its text is the person's until Enter or the focus leaves
        const bool number = next.attributes().contains("data-number");
        for (const auto& [key, value] : next.attributes()) if (!(number && (key.starts_with("data-") || key == "tooltip")) && stands.attribute(key) != value) return false;
        // an inline style of the panel's own (a colour's swatch); a label's fitted width is none of them
        for (const ui::Declaration& d : next.inline_style())
            if (std::ranges::none_of(stands.inline_style(), [&](const ui::Declaration& o) { return o.property == d.property && o.value == d.value; })) return false;
        if (number) { if (stands.attribute("data-number") != next.attribute("data-number") || (stands.text() != next.text() && stands.attribute("data-short").empty())) numbers.emplace_back(&stands, &next); }
        else if (stands.text() != next.text()) return false;
        if (next.type() == "Slider" && stands.value() != next.value() && !stands.has_pseudo(ui::Pseudo::Active)) numbers.emplace_back(&stands, &next);
        // a control's children are its own and follow from what is compared above
        if (next.child_count() == 0 || next.type() == "Dropdown" || next.type() == "Slider" || next.type() == "Toggle") return true;
        return same_children(stands, next, numbers);
    }
    // Numbers wider than their box show shortened, the full value in the tooltip; a box grown to hold it shows it whole again.
    static void fit_numbers(ui::Element& root) {
        root.visit([](ui::Element& e) {
            if (e.attribute("data-number").empty() || e.has_pseudo(ui::Pseudo::Focus)) return;
            const std::string full = e.attribute("data-number"), brief = e.attribute("data-short"), shown(e.text());
            const std::string calm = e.attribute("data-calm").empty() ? full : e.attribute("data-calm");
            if (shown != full && shown != calm && (brief.empty() || shown != brief)) return;
            const float box = e.box().world.width;
            if (box <= 0) return;
            // a figure of the editor's font is about 0.6 em wide
            const float figure = 0.6f * e.style().font_size;
            const float room = box - e.style().horizontal_padding_border();
            std::string want = calm;
            if (figure > 0 && figure * static_cast<float>(calm.size()) > room && calm.size() > 1) {
                const std::size_t chars = static_cast<std::size_t>(std::max(1.0f, std::floor(room / figure)));
                want = cut_number(calm, chars);
            }
            if (want == shown && (want == full || want == brief)) return;
            e.set_attribute("data-short", want == full ? "" : want);
            e.set_attribute("tooltip", want == full ? "" : full);
            if (want != shown) e.repaint_text(want);
        });
    }
    // One label column as wide as its widest label, at least the stylesheet's width; a vector's row and a list's entry take their own.
    // A label without room wraps, a reference without room goes below its label.
    void fit_labels(ui::Element& root) {
        const float panel = root.box().world.width;
        if (panel <= 0 || (panel == fitted_panel_ && fitted_build_ == builds_)) return;
        if (fitted_build_ == builds_) {
            // the panel changed width: the labels take the stylesheet's width again, and the next frame fits them
            root.visit([](ui::Element& e) {
                if (!e.has_class("jage-field__label")) return;
                for (const char* p : {"width", "min-width", "max-width", "white-space"}) e.remove_inline_property(p);
                if (e.parent() != nullptr) e.parent()->remove_inline_property("flex-wrap");
            });
            fitted_panel_ = panel;
            fitted_build_ = 0;
            return;
        }
        constexpr float kGap = 6.0f, kControls = 164.0f, kReference = 150.0f;
        const auto alone = [](const ui::Element& row) { return row.has_class("jage-field--vector") || (row.parent() != nullptr && row.parent()->has_class("jage-buffer__item")); };
        const auto wanted = [](const ui::Element& e) { return e.box().measured_width + e.style().horizontal_padding_border() + kGap; };
        float widest = 0;
        std::vector<ui::Element*> labels;
        root.visit([&](ui::Element& e) {
            if (!e.has_class("jage-field__label") || e.parent() == nullptr || e.box().world.width <= 0) return;
            if (e.parent()->parent() != nullptr && e.parent()->parent()->has_class("jage-attr-row")) return;  // a row's labels keep their own width
            labels.push_back(&e);
            if (!alone(*e.parent())) widest = std::max(widest, wanted(e));
        });
        if (labels.empty()) return;
        for (ui::Element* l : labels) {
            ui::Element& row = *l->parent();
            const float room = std::max(0.0f, row.box().world.width - row.style().horizontal_padding_border());
            const float own = wanted(*l), column = alone(row) ? own : widest;
            float width = std::floor(std::min(std::max(l->box().world.width, column), std::clamp(room - kControls, room * 0.4f, room * 0.6f)));
            const ui::Element* control = row.child_count() > 1 ? row.child(1) : nullptr;
            if (control != nullptr && control->has_class("jage-asset-field") && room - width < kReference) {
                width = std::floor(room);
                row.set_inline_property("flex-wrap", "wrap");
            }
            const std::string px = std::to_string(core::saturate_cast<int>(width)) + "px";
            for (const char* p : {"width", "min-width", "max-width"}) l->set_inline_property(p, px);
            if (width + kGap < own) l->set_inline_property("white-space", "normal");
        }
        fitted_panel_ = panel;
        fitted_build_ = builds_;
    }
    void build(Session& s, ui::Element& root) override {
        root.add_class("jage-inspector");
        built_schema_revision_ = schema::registration_revision();
        built_schema_build_ = s.schema_work();
        built_schema_error_ = s.schema_error();
        built_graph_ = s.graph_choice.serial;
        built_content_ = content_revision(s);
        ++builds_;
        numbers_written_ = waits_ = over_other_ = false;
        built_lock_ = s.inspector_lock();
        const InspectorScope scope(s, built_lock_);
        built_playing_ = s.playing();
        built_scene_ = scene_of(s);
        built_subject_ = subject_of(s);
        built_held_ = scope.holds();
        live_cards_.clear();
        live_ids_.clear();
        live_in_ = 0;
        PickerScope pickers(*this, s, built_subject_);
        if (!built_held_) { add_child(root, "Label", "inspector-lock-hint", "jage-hint", "locked to an object of " + built_lock_->document + ": Play runs another scene"); return; }
        if (!built_lock_ && road_window::inspector(s, root)) return;
        fill(s, root, true);
        hold_handlers(s, root);
    }
private:
    struct LiveCard {
        ui::Element* fields;
        std::string type;
        FieldCommit commit;
        std::optional<Value> baseline;
        std::string last;
    };
    std::vector<LiveCard> live_cards_;
    std::vector<scene::LocalId> live_ids_;
    float live_in_ = 0;
    std::uint64_t live_frame_ = 0;
    bool live_paused_ = false;

    // Keep world ids out of the scene fields, including references inside a script's lists.
    static Value live_value(Session& s, scene::LocalId id, const schema::Type& type, const void* row) {
        schema::RefCodec codec = scene::scene_ref_codec();
        codec.entity_to_text = schema::default_ref_codec().entity_to_text;
        Value value = schema::to_json(type, row, codec);
        scene::visit_entity_refs(type, value, [&](std::string_view path, Value& ref) {
            const auto entity = std::strtoull(ref.as_string().c_str(), nullptr, 10);
            if (entity == 0) { ref = Value(""); return; }
            const auto local = scene_view(s).owner_of(entity);
            if (local.valid() && s.play_entity(local).id() == entity) { ref = Value(local.str()); return; }
            if (const auto* object = s.play_document()->find(id)) {
                const auto it = object->components.find(std::string(type.name));
                if (it != object->components.end())
                    if (const Value* original = value_at(it->second, path)) { ref = *original; return; }
            }
            ref = Value("");
        });
        return value;
    }
    void follow_play(Session& s, ui::Element& root, float dt, Hand hand) {
        if (!s.play_document()) return;
        const bool paused = s.paused();
        live_in_ -= dt;
        if (live_in_ > 0 && !(paused && (!live_paused_ || live_frame_ != s.play_frames()))) return;
        const auto* scroll = root.find("inspector-scroll");
        if (!scroll || !root.document() || scroll->box().world.height <= 0) return;
        JAGE_PROFILE_ZONE("editor.inspector.play", "editor");
        live_in_ = 0.2f;
        live_frame_ = s.play_frames();
        live_paused_ = paused;
        const auto view = scroll->box().world;
        if (auto* on = root.find("inspector-enabled")) {
            const auto enabled = [&](scene::LocalId id) {
                const auto live = s.play_entity(id);
                const auto* row = s.world()->alive(live) ? s.world()->get_read<scene::Enabled>(live) : nullptr;
                return row ? row->value : entity_enabled(*s.play_document(), id);
            };
            on->set_checked(enabled(live_ids_.front()));
            on->toggle_class("jage-toggle--mixed", std::ranges::any_of(live_ids_, [&](auto id) { return enabled(id) != on->checked(); }));
        }
        const FieldMenuScope menus(s, live_ids_);
        const InspectorTargetScope target(InspectorTarget{live_ids_.front().str(), {}, true});
        for (LiveCard& card : live_cards_) {
            const auto box = card.fields->box().world;
            if (box.height <= 0 || box.y >= view.y + view.height || box.y + box.height <= view.y) continue;
            const auto* type = schema::find_type(card.type);
            if (!type) continue;
            std::vector<const void*> rows;
            std::string stamp;
            for (const auto id : live_ids_) {
                const auto live = s.play_entity(id);
                const void* row = s.world()->alive(live) ? s.world()->get_read(live, type->hash) : nullptr;
                if (!row) break;
                schema::append_json(stamp, *type, row);
                rows.push_back(row);
            }
            if (rows.size() != live_ids_.size() || stamp == card.last) continue;
            std::vector<Value> values;
            for (std::size_t i = 0; i < rows.size(); ++i) values.push_back(live_value(s, live_ids_[i], *type, rows[i]));
            std::vector<const Value*> others;
            for (std::size_t i = 1; i < values.size(); ++i) others.push_back(&values[i]);
            const auto build = [&](ui::Element& fields) {
                build_component_widgets(fields, *type, card.type, values.front(), card.baseline ? &*card.baseline : nullptr, card.commit, {}, others, s.active()->doc->space());
                build_inspector_sections(s, fields, card.type, values.front(), live_ids_);
            };
            if (hand == Hand::Field || (open_pickers && !open_pickers->open.empty()) || root.document()->has_open_dropdown()) {
                ui::Element next("VisualElement");
                build(next);
                std::vector<std::pair<ui::Element*, const ui::Element*>> numbers;
                (void)same_children(*card.fields, next, numbers);
                paint_numbers(numbers);
                card.last.clear();
                continue;
            }
            const PickerScope pickers(*this, s, built_subject_);
            root.document()->rebuild(*card.fields, build);
            hold_handlers(s, *card.fields);
            card.last = std::move(stamp);
            ++builds_;
        }
    }
    void fill(Session& s, ui::Element& root, bool remember = false) {
        ui_key_ = 0;
        body_card_ = {};
        bind_pickers(&s);
        if (content_revision(s) != 0) { content_shown(s)->build(s, add_child(root, "ScrollView", "inspector-scroll", "jage-grow")); return; }
        if (graph_shown(s) && graph_settings_.build(s, root)) return;
        OpenDocument* d = s.active();
        const scene::LocalId id = s.primary();
        if ((d == nullptr || !id.valid()) && (!s.inspected_materials.empty() || !s.inspected_material.empty())) {
            const std::vector<std::string> mp = !s.inspected_materials.empty() ? s.inspected_materials : std::vector<std::string>{s.inspected_material};
            ui::Element& scroll = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
            build_material_inspector_body(s, scroll, mp, false, "", &mat_cache_);
            return;
        }
        if ((d == nullptr || !id.valid()) && !s.inspected_volume.empty()) {
            ui::Element& scroll = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
            if (s.assets() != nullptr) {
                watched_volume_file_ = s.assets()->checked_file(s.inspected_volume);
                if (!watched_volume_file_.empty()) (void)platform::file_identity(watched_volume_file_, watched_volume_id_);
            }
            build_volume_inspector_body(s, scroll, s.inspected_volume, false, "");
            return;
        }
        if ((d == nullptr || !id.valid()) && assets::is_texture_set_path(s.asset_selection)) {
            auto& scroll = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
            add_child(scroll, "Label", "inspector-texture-set", "jage-title", s.asset_selection);
            build_texture_set_fields(s, scroll, s.asset_selection, [this] { dirty = true; });
            return;
        }
        if ((d == nullptr || !id.valid()) && !s.inspected_texture.empty() && s.inspected_texture == s.asset_selection) {
            add_child(root, "Label", "inspector-texture", "jage-title", s.inspected_texture);
            add_child(root, "Label", "inspector-texture-format", "jage-dim", s.inspected_texture_summary);
            return;
        }
        if (d != nullptr && !id.valid() && environment_document(*d->doc)) {
            auto& scroll = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
            build_audio_controls(s, scroll, true);
            environment(s, *d, scroll);
            if (!d->doc->vegetation_table().empty()) vegetation_table(s, *d, scroll);
            return;
        }
        if (d == nullptr || !id.valid()) { add_child(root, "Label", "", "jage-hint", "Select an entity"); return; }
        if (s.playing()) s.refresh_play_transform(id);
        const auto& inspected = *s.inspected_document();
        const scene::Entity* e = inspected.find(id);
        if (e == nullptr) { add_child(root, "Label", "", "jage-hint", "Selection gone"); return; }
        const std::string sid = id.str();
        // the selection stays above the scrolling cards
        ui::Element& header = add_child(root, "VisualElement", "inspector-entity", "jage-inspector-entity");
        ui::Element& head = add_child(header, "VisualElement", "inspector-head", "jage-inspector-head");
        ui::Element& on = add_child(head, "Toggle", "inspector-enabled", "jage-inspector-enabled");
        on.set_checked(entity_enabled(inspected, id));
        on.set_attribute("tooltip", "Enabled in the game (saved with the scene)");
        ui::Element& name = add_child(head, "TextField", "inspector-name", "jage-grow", e->name);
        name.set_attribute("is-delayed", "true");
        name.on_change = [&s, sid](ui::Element& t) { (void)s.run("entity.rename", obj({{"id", Value(sid)}, {"name", Value(t.text())}})); };
        // what plays or draws through the Scene view is left out for a locked object of another scene, which that view does not show
        const bool elsewhere = s.inspector_scope() != nullptr && s.inspector_scope()->elsewhere();
        if (elsewhere) add_child(root, "Label", "inspector-lock-scene", "jage-dim", "in " + d->name);
        ui::Element& body_scroll = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
        if (!elsewhere) why_inspector(s, id, head, body_scroll);
        if (!elsewhere) build_audio_controls(s, body_scroll, true);
        // Edit the components common to the selection.
        std::vector<const scene::Entity*> rest;
        std::vector<scene::LocalId> selected_ids;
        selected_ids.push_back(id);
        Array all_ids;
        all_ids.emplace_back(sid);
        for (const scene::LocalId other : s.selection()) if (other != id) if (const scene::Entity* oe = inspected.find(other)) { rest.push_back(oe); selected_ids.push_back(other); all_ids.emplace_back(other.str()); }
        const Value ids(all_ids);
        if (e->prefab != nullptr) {
            add_child(head, "Label", "inspector-prefab-badge", "jage-badge jage-badge--info", "Prefab");
            const std::vector<PrefabOverrideItem> ov_items = prefab_instance_overrides(s, *e);
            const bool has_ov = !ov_items.empty();
            ui::Element& chips = add_child(header, "VisualElement", "inspector-prefab-source", "jage-chips");
            add_child(chips, "Label", "inspector-prefab-path", "jage-chip", e->prefab->path).set_attribute("tooltip", "prefab instance of " + e->prefab->path);
            add_child(chips, "Label", "inspector-prefab-count", "jage-chip", std::to_string(ov_items.size()) + (ov_items.size() == 1 ? " override" : " overrides"));
            ui::Element& pf_bar = add_child(header, "VisualElement", "inspector-prefab-bar", "jage-toolbar");
            const std::string pf_path = e->prefab->path;
            ui::Element& b_open = add_child(pf_bar, "Button", "prefab-open-btn", "", "Open");
            b_open.on_click = [&s, pf_path](ui::Element&) { (void)s.run("prefab.open", obj({{"path", Value(pf_path)}})); };
            ui::Element& b_apply = add_child(pf_bar, "Button", "prefab-apply-btn", "", "Apply All");
            b_apply.set_enabled(has_ov && !s.playing());
            b_apply.on_click = [&s, sid](ui::Element&) { (void)s.run("prefab.apply", obj({{"id", Value(sid)}})); };
            ui::Element& b_revert = add_child(pf_bar, "Button", "prefab-revert-btn", "", "Revert All");
            b_revert.set_enabled(has_ov);
            b_revert.on_click = [&s, ids](ui::Element&) { (void)s.run("prefab.revert", obj({{"ids", ids}})); };
            ui::Element& b_unpack = add_child(pf_bar, "Button", "prefab-unpack-btn", "", "Unpack");
            b_unpack.on_click = [&s, sid](ui::Element&) { (void)s.run("prefab.unpack", obj({{"id", Value(sid)}, {"complete", Value(false)}})); };
            const Value* ov_st = state.find("overrides_open");
            const bool ov_open = ov_st == nullptr || ov_st->as_bool();
            ui::Element& ov_bar = add_child(body_scroll, "VisualElement", "inspector-overrides-bar", "jage-toolbar");
            ui::Element& b_ov = add_child(ov_bar, "Button", "prefab-overrides-btn", "jage-grow", "Overrides (" + std::to_string(ov_items.size()) + ")");
            b_ov.set_enabled(has_ov);
            b_ov.on_click = [this, ov_open](ui::Element&) { state.set("overrides_open", Value(!ov_open)); dirty = true; };
            if (has_ov && ov_open) {
                ui::Element& ov_box = add_child(body_scroll, "VisualElement", "inspector-overrides", "jage-overrides");
                for (std::size_t oi = 0; oi < ov_items.size(); ++oi) {
                    const PrefabOverrideItem& item = ov_items[oi];
                    ui::Element& orow = add_child(ov_box, "VisualElement", "override-row-" + std::to_string(oi), "jage-override-row");
                    add_child(orow, "Label", "", "jage-grow jage-override-row__label", item.label);
                    if (!item.summary.empty()) add_child(orow, "Label", "", "jage-override-row__summary", item.summary);
                    const std::string ipath = item.path, icomp = item.component, ifield = item.field;
                    ui::Element& oa = add_child(orow, "Button", "override-apply-" + std::to_string(oi), "jage-ghost", "Apply");
                    oa.set_enabled(!s.playing());
                    oa.set_attribute("tooltip", "Apply override on primary selection to prefab");
                    oa.on_click = [&s, sid, ipath, icomp, ifield](ui::Element&) {
                        Object p{{"id", Value(sid)}};
                        if (!ipath.empty()) p.emplace_back("path", Value(ipath));
                        else { p.emplace_back("component", Value(icomp)); if (!ifield.empty()) p.emplace_back("field", Value(ifield)); }
                        (void)s.run("prefab.apply", Value(std::move(p)));
                    };
                    ui::Element& orv = add_child(orow, "Button", "override-revert-" + std::to_string(oi), "jage-ghost", "Revert");
                    orv.on_click = [&s, ids, ipath, icomp, ifield](ui::Element&) {
                        Object p{{"ids", ids}};
                        if (!ipath.empty()) p.emplace_back("path", Value(ipath));
                        else { p.emplace_back("component", Value(icomp)); if (!ifield.empty()) p.emplace_back("field", Value(ifield)); }
                        (void)s.run("prefab.revert", Value(std::move(p)));
                    };
                }
            }
        }
        on.on_change = [&s, ids](ui::Element& t) { (void)s.run("component.add", obj({{"ids", ids}, {"type", Value("Enabled")}, {"value", obj({{"value", Value(t.checked())}})}})); };
        if (!rest.empty()) add_child(body_scroll, "Label", "inspector-multi", "jage-dim", std::to_string(rest.size() + 1) + " selected: the components they share, a dash where they differ");
        if (s.playing()) add_child(body_scroll, "Label", "inspector-play-hint", "jage-hint", kPlayHint);
        const auto head_mark = [&](ui::Element& el, std::vector<scene::LocalId> of, const std::string& type, const std::string& field, const std::string& tip) {
            if (s.play_document() == nullptr) return;
            mark_played(el, played_marks(s, of, type, field), "jage-head", tip);
            el.on_context_menu = [&s, of = std::move(of), type, field](ui::Element& at_el, const ui::PointerEvent& at) {
                if (at_el.document() != nullptr) at_el.document()->menu().open_at(at.x, at.y, held_menu(s, inspector_play_menu_items(s, of, type, field)));
            };
        };
        head_mark(name, {id}, {}, "name", "Name");
        head_mark(on, selected_ids, "Enabled", "value", "Enabled in the game");
        const PrefabsNow prefab_docs(s);
        std::map<std::string, Value> prefab_baseline;
        std::map<std::string, Value> shown_components;
        if (e->prefab != nullptr && s.project() != nullptr) {
            const scene::Document* prefab_doc = prefab_docs.load(e->prefab->path);
            if (prefab_doc == nullptr) add_child(body_scroll, "Label", "inspector-prefab-issue", "jage-hint", "prefab " + e->prefab->path + ": " + prefab_docs.cache.issue(e->prefab->path));
            shown_components = prefab_effective_root_components(s, *e, &prefab_baseline);
        } else {
            shown_components = e->components;
        }
        if (const auto en = shown_components.find("Enabled"); en != shown_components.end())
            if (const Value* v = en->second.find("value"); v != nullptr && v->type() == core::json::Type::Bool) on.set_checked(v->as_bool());
        const auto effective = [&](const scene::Entity& o) {
            if (o.prefab == nullptr || s.project() == nullptr) return entity_enabled(inspected, o.id);
            const std::map<std::string, Value> shown = prefab_effective_root_components(s, o, nullptr);
            const auto en = shown.find("Enabled");
            const Value* v = en != shown.end() ? en->second.find("value") : nullptr;
            return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool();
        };
        on.toggle_class("jage-toggle--mixed", std::ranges::any_of(rest, [&](const scene::Entity* o) { return effective(*o) != on.checked(); }));
        std::vector<std::map<std::string, Value>> prefabs;
        std::vector<const std::map<std::string, Value>*> rest_effective;
        prefabs.reserve(rest.size());
        rest_effective.reserve(rest.size());
        for (const scene::Entity* oe : rest)
            rest_effective.push_back(oe->prefab ? &prefabs.emplace_back(prefab_effective_root_components(s, *oe)) : &oe->components);
        const std::vector<std::string> comp_order = inspector_component_order(s, *e);
        if (remember && s.play_document()) live_ids_ = selected_ids;
        const FieldMenuScope menu_scope(s, selected_ids);
        for (const std::string& type : comp_order) {
            const auto sc_it = shown_components.find(type);
            if (sc_it == shown_components.end()) continue;
            const Value& value = sc_it->second;
            std::vector<const Value*> others;
            others.reserve(rest_effective.size());
            for (const auto* re : rest_effective) if (const auto it = re->find(type); it != re->end()) others.push_back(&it->second);
            if (others.size() != rest.size()) continue;
            // Remember each foldout per user.
            const bool folded = std::find(s.folded_components.begin(), s.folded_components.end(), type) != s.folded_components.end();
            ui::Element& box = add_child(body_scroll, "VisualElement", "component-" + type, folded ? "jage-component jage-component--folded" : "jage-component");
            ui::Element& title = add_child(box, "VisualElement", "foldout-" + type, "jage-foldout");
            title.set_picking(true);
            title.set_attribute("tooltip", folded ? "Expand " + type : "Collapse " + type);
            mark_played(title, played_marks(s, selected_ids, type), "jage-foldout", folded ? "Expand " + type : "Collapse " + type);
            const std::string tname = type;
            title.on_click = [&s, tname](ui::Element&) { (void)s.run("inspector.fold", obj({{"type", Value(tname)}})); };
            title.on_context_menu = [&s, selected_ids, tname](ui::Element& el, const ui::PointerEvent& at) {
                if (el.document() != nullptr) el.document()->menu().open_at(at.x, at.y, held_menu(s, inspector_component_menu_items(s, selected_ids, tname)));
            };
            add_icon(title, folded ? Icon::ChevronRight : Icon::ChevronDown, "jage-foldout__chevron");
            const std::string label = readable_label(type);
            add_child(title, "Label", "", label.contains(' ') ? "jage-grow jage-foldout__title jage-foldout__title--card jage-foldout__title--words" : "jage-grow jage-foldout__title jage-foldout__title--card", label);
            ui::Element& tools = add_child(title, "VisualElement", "", "jage-foldout__tools");  // from the right edge, the last one leaves first
            ui::Element& menu_btn = add_icon_button(tools, "menu-" + type, Icon::More, "Component menu for " + type, "jage-ghost");
            menu_btn.on_click = [&s, selected_ids, tname](ui::Element& el) {
                if (el.document() == nullptr) return;
                el.document()->menu().open(el.box().world, held_menu(s, inspector_component_menu_items(s, selected_ids, tname)));
            };
            if (e->components.contains(type)) {
                ui::Element& remove = add_icon_button(tools, "remove-" + type, Icon::Trash, "Remove " + type, "jage-ghost");
                remove.on_click = [&s, ids, tname](ui::Element&) { (void)s.run("component.remove", obj({{"ids", ids}, {"type", Value(tname)}})); };
            }
            if (folded) continue;
            if (const auto c = e->components.find(type); type == "Collider" && c != e->components.end())
                if (const std::string issue = shown_collider_issue(s, c->second); !issue.empty()) add_child(box, "Label", "inspector-collider-issue", "jage-palette-error", "This collider is left out: " + issue);
            if ((type == "LodGroup" || (type == "MeshRenderer" && !e->components.contains("LodGroup"))) && e->components.contains(type)) {
                auto& line = add_child(box, "Label", "inspector-lod-choice", "jage-dim");
                line.set_inline_property("display", "none");
                refresh_lod_choice(s, line);
            }
            if (type == "MeshRenderer" && e->components.contains(type)) {
                if (const auto* st = scene_view(s).render_stats(); st != nullptr && st->triangle_budget != 0) {
                    const auto line = [&](const char* view_label, std::uint64_t asked, std::uint64_t drawn) {
                        add_child(box, "Label", "", "jage-dim", std::string(view_label) + " triangles asked for " + std::to_string(asked) + ", drawn " + std::to_string(drawn));
                    };
                    line("Camera", st->camera_triangles_asked, st->camera_triangles_drawn);
                    line("Shadow", st->shadow_triangles_asked, st->shadow_triangles_drawn);
                    add_child(box, "Label", "triangle-budget", "jage-dim", "Scene error x" + std::to_string(st->triangle_error) + ", over budget " + std::to_string(st->triangle_excess));
                }
            }
            if (type == "DecalProjector" && e->components.contains(type)) add_feature_notice(s, box, "Decal", "This projector draws nothing");
            const schema::Type* st = schema::find_type(type);
            if (st == nullptr) {
                if (s.schema_work() != 0) {
                    add_child(box, "Label", "component-loading-" + type, "jage-hint", "loading script types...");
                } else {
                    add_child(box, "Label", "", "jage-hint", "unknown type, kept as data");
                    if (!s.schema_error().empty()) {
                        const std::size_t nl = s.schema_error().find('\n');
                        add_child(box, "Label", "inspector-script-error-" + type, "jage-hint", s.schema_error().substr(0, nl));
                    }
                    if (!s.playing() && s.project_has_csharp()) {
                        ui::Element& load = add_child(box, "Button", "inspector-load-scripts-" + type, "", "Load Script Types");
                        load.set_attribute("tooltip", "Compile the project's C# and load its component types into the Inspector");
                        load.on_click = [&s](ui::Element&) { (void)s.run("script.schemas", obj({{"background", Value(s.frame_loop)}})); };
                    }
                }
                continue;
            }
            const Value* pv = nullptr;
            if (const auto it = prefab_baseline.find(type); it != prefab_baseline.end()) pv = &it->second;
            const std::uint64_t type_rev = st->revision;
            const FieldCommit commit = held_commit(s, [&s, sid, ids, tname, type_rev](const FieldRef& f, const Value& v, bool merge) {
                const schema::Type* cur = schema::find_type(tname);
                if (cur == nullptr || cur->revision != type_rev) return;
                if (ids.as_array().size() == 1) { (void)s.run("property.set", obj({{"id", Value(sid)}, {"type", Value(tname)}, {"field", Value(f.path)}, {"value", v}, {"merge", Value(merge)}})); return; }
                (void)s.run("property.set", obj({{"ids", ids}, {"type", Value(tname)}, {"field", Value(f.path)}, {"values", selection_values(s, ids, tname, f, v)}, {"merge", Value(merge)}}));
            });
            if (type == "Environment" && others.empty()) {
                const EffectiveEnvironment eff = resolve_effective_environment(s);
                const bool wins = s.playing()
                    ? (eff.valid && eff.world_entity != 0 && eff.world_entity == s.play_entity(id).id())
                    : (eff.valid && eff.scene == d->name && eff.local_id == id);
                add_child(box, "Label", "inspector-environment-component-effective", wins ? "jage-dim" : "jage-hint",
                          wins ? eff.summary : ("Not in effect; " + eff.summary));
            }
            if (type == "RigidBody" && others.empty()) {
                body_card_ = id;
                if (lacks_shape(s, id)) add_body_shape_notice(s, box, id);
            }
            if (type == "Weather" && others.empty()) {
                if (lacks_sky(s)) add_weather_sky_notice(s, box);
                add_child(box, "Label", "inspector-weather-land", "jage-dim", weather_land_line(s));
            }
            {
                const InspectorTargetScope target(InspectorTarget{sid, {}, true});
                auto& fields = s.play_document() ? add_child(box, "VisualElement", "play-fields-" + type) : box;
                if (remember && s.play_document() && st->is_component && !st->internal)
                    live_cards_.push_back({&fields, type, commit, pv ? std::optional<Value>(*pv) : std::nullopt, {}});
                build_component_widgets(fields, *st, type, value, pv, commit, {}, others, d->doc->space());
                build_inspector_sections(s, fields, type, value, selected_ids);
                if (type == "ParticleGraph" && others.empty()) graph_inspector(s, box, id);
            }
            if (type == "UiDocument") ui_document_extras(s, box, sid, value);
            if (others.empty()) component_actions(s, box, type, sid, value);
            if (const auto* kind = value.find("type"); type == "ReflectionProbe" && others.empty() && kind != nullptr && kind->type() == core::json::Type::String && kind->as_string() == "Realtime")
                add_child(box, "Label", "inspector-probe-captured", "jage-hint", reflection_probe_line(s, sid)).set_attribute("data-entity", sid);
        }
        if (!s.playing() && rest.empty() && s.project() != nullptr && (e->prefab != nullptr || shown_components.contains("LodGroup") || (inspected.is_prefab() && !inspected.roots().empty() && inspected.roots().front() == id))) {
            const scene::Document* of = e->prefab != nullptr ? prefab_docs.load(e->prefab->path) : &inspected;
            const scene::LocalId top = e->prefab == nullptr ? id : of != nullptr && !of->roots().empty() ? of->roots().front() : scene::LocalId{};
            if (bool now = false; of != nullptr && of->find(top) != nullptr && offers_impostor_switch(*of, top, now))
                build_impostor_switch(s, body_scroll, e->prefab != nullptr ? ImpostorPlace{e->prefab->path, {}} : ImpostorPlace{{}, id}, now);
        }
        // the model's clips: a click previews one in the viewport (manual 14, "Clip preview")
        if (!s.playing() && !elsewhere) {
            std::string model, why;
            std::vector<std::pair<std::string, float>> clips;
            std::vector<ShapePreview> targets;
            if (scene_view(s).model_clips(id, model, clips, why, &targets, true)) {
                auto& box = add_child(body_scroll, "VisualElement", "inspector-shapes", "jage-component");
                add_child(box, "Label", "", "jage-foldout__title", "Blend shapes");
                const auto it = e->components.find("BlendShapes");
                const auto* weights = it == e->components.end() ? nullptr : it->second.find("weights");
                for (const auto& [channel, initial, thresholds] : targets) {
                    double current = static_cast<double>(initial);
                    if (weights) for (const auto& v : weights->as_array()) {
                        const auto* key = v.find("name");
                        if (key && key->as_string() == channel && v.find("weight")) current = v.find("weight")->as_double();
                    }
                    auto& row = add_child(box, "VisualElement", "", "jage-field");
                    add_child(row, "Label", "", "jage-field__label", channel);
                    auto& slider = add_child(row, "Slider", "shape-" + channel, "jage-field__slider jage-grow");
                    slider.set_attribute("low", num_text(std::min(0.0, current)));
                    slider.set_attribute("high", num_text(std::max({1.0, current, static_cast<double>(thresholds.back())})));
                    slider.set_value(current);
                    auto fresh = std::make_shared<bool>(true);
                    slider.on_pointer_trickle = [fresh](ui::Element&, ui::PointerEventRef& ev) { if (ev.kind == "down") *fresh = true; };
                    slider.on_change = [&s, sid, channel, fresh](ui::Element& control) {
                        const bool merge = control.has_pseudo(ui::Pseudo::Active) && !*fresh;
                        *fresh = false;
                        (void)s.run("anim.shape.set", obj({{"id", Value(sid)}, {"name", Value(channel)}, {"weight", Value(static_cast<double>(control.value()))}, {"merge", Value(merge)}}));
                    };
                    if (thresholds.size() > 1) {
                        auto& frames = add_child(box, "VisualElement", "", "jage-field jage-field--vector");
                        for (float t : thresholds) {
                            add_child(frames, "Button", "", "jage-button", num_text(static_cast<double>(t))).on_click = [&s, sid, channel, t](ui::Element&) {
                                (void)s.run("anim.shape.set", obj({{"id", Value(sid)}, {"name", Value(channel)}, {"weight", Value(static_cast<double>(t))}}));
                            };
                        }
                    }
                    add_child(row, "Button", "", "jage-button", "Reset").on_click = [&s, sid, channel](ui::Element&) {
                        (void)s.run("anim.shape.set", obj({{"id", Value(sid)}, {"name", Value(channel)}}));
                    };
                }
            }
            if (scene_view(s).model_clips(id, model, clips, why, nullptr, true)) {
                ui::Element& box = add_child(body_scroll, "VisualElement", "inspector-clips", "jage-component");
                ui::Element& title = add_child(box, "VisualElement", "", "jage-foldout");
                add_child(title, "Label", "", "jage-grow jage-foldout__title", "Clips of " + model);
                const std::string current = scene_view(s).preview().entity == id ? scene_view(s).preview().clip : std::string();
                for (const auto& entry : clips) {
                    const std::string cname = entry.first;
                    char label[160];
                    std::snprintf(label, sizeof label, "%s  %.2f s", cname.c_str(), static_cast<double>(entry.second));
                    ui::Element& row = add_child(box, "Button", "clip-" + cname, cname == current ? "jage-row jage-row--selected" : "jage-row", label);
                    row.on_click = [&s, sid, cname](ui::Element&) { (void)s.run("preview.clip", obj({{"id", Value(sid)}, {"clip", Value(cname)}, {"play", Value(true)}})); };
                }
            }
        }
        if (!elsewhere && rest.empty() && e->components.contains("MeshRenderer") && e->components.contains("Cloth"))
            cloth_inspector(s, body_scroll, *e);
        // Inline collapsible Material sub-inspector cards for any material assigned to this entity's MeshRenderer
        {
            const std::vector<std::string> mat_paths = editable_materials(s, *e);
            for (std::size_t mi = 0; mi < mat_paths.size(); ++mi) {
                const std::string& mp = mat_paths[mi];
                const bool expanded = std::find(s.expanded_mesh_materials.begin(), s.expanded_mesh_materials.end(), mp) != s.expanded_mesh_materials.end();
                ui::Element& card = add_child(body_scroll, "VisualElement", "inspector-mesh-material-" + std::to_string(mi), "jage-component jage-material-card");
                ui::Element& title = add_child(card, "VisualElement", "mesh-material-fold-" + std::to_string(mi), "jage-foldout");
                title.set_picking(true);
                title.on_click = [&s, mp](ui::Element&) {
                    const auto it = std::find(s.expanded_mesh_materials.begin(), s.expanded_mesh_materials.end(), mp);
                    if (it == s.expanded_mesh_materials.end()) s.expanded_mesh_materials.push_back(mp);
                    else s.expanded_mesh_materials.erase(it);
                    s.touch("inspector");
                };
                add_icon(title, expanded ? Icon::ChevronDown : Icon::ChevronRight, "jage-foldout__chevron");
                add_child(title, "Label", "", "jage-grow jage-foldout__title", "Material: " + asset_stem(mp)).set_attribute("tooltip", mp);
                ui::Element& open_btn = add_child(title, "Button", "mesh-material-open-" + std::to_string(mi), "jage-ghost", "Inspect");
                open_btn.set_attribute("tooltip", "Open material in full Inspector view");
                open_btn.on_click = [&s, mp](ui::Element&) { s.unlock_inspector(); (void)s.run("material.inspect", obj({{"path", Value(mp)}})); };
                if (expanded) {
                    const PickerCard of(mp);
                    build_material_inspector_body(s, card, {mp}, true, "slot-" + std::to_string(mi) + "-", &mat_cache_);
                }
            }
        }
        if (const auto source = e->components.find("AudioSource"); !elsewhere && source != e->components.end() && s.assets()) {
            if (const Value* group = source->second.find("group"); group && group->type() == core::json::Type::String && !group->as_string().empty()) {
                const assets::AssetId aid = assets::AssetId::parse(group->as_string());
                const auto rec = aid.valid() ? s.assets()->find(aid) : s.assets()->find_path(group->as_string());
                if (rec && rec->path.ends_with(".soundgroup.json") && !s.assets()->package_asset(rec->path))
                    build_group_loudness(s, body_scroll, "assets/" + rec->path);
            }
        }
        if (const auto vol = e->components.find(e->components.contains("Volume") ? "Volume" : "EnvironmentRegion"); vol != e->components.end() && s.assets() != nullptr) {
            if (const Value* pv = vol->second.find("profile"); pv != nullptr && pv->type() == core::json::Type::String && !pv->as_string().empty()) {
                const assets::AssetId aid = assets::AssetId::parse(pv->as_string());
                const auto rec = aid.valid() ? s.assets()->find(aid) : s.assets()->find_path(pv->as_string());
                if (rec != nullptr && rec->path.ends_with(".volume.json") && !s.assets()->package_asset(rec->path)) {
                    const std::string vp = rec->path;
                    const bool expanded = std::find(s.expanded_volume_profiles.begin(), s.expanded_volume_profiles.end(), vp) != s.expanded_volume_profiles.end();
                    ui::Element& card = add_child(body_scroll, "VisualElement", "inspector-volume-profile", "jage-component jage-material-card");
                    ui::Element& title = add_child(card, "VisualElement", "volume-profile-fold", "jage-foldout");
                    title.set_picking(true);
                    title.on_click = [&s, vp](ui::Element&) {
                        const auto it = std::find(s.expanded_volume_profiles.begin(), s.expanded_volume_profiles.end(), vp);
                        if (it == s.expanded_volume_profiles.end()) s.expanded_volume_profiles.push_back(vp);
                        else s.expanded_volume_profiles.erase(it);
                        s.touch("inspector");
                    };
                    add_icon(title, expanded ? Icon::ChevronDown : Icon::ChevronRight, "jage-foldout__chevron");
                    add_child(title, "Label", "", "jage-grow jage-foldout__title", "Volume Profile: " + asset_stem(vp)).set_attribute("tooltip", vp);
                    ui::Element& open_btn = add_child(title, "Button", "volume-profile-open", "jage-ghost", "Inspect");
                    open_btn.set_attribute("tooltip", "Open volume profile in full Inspector view");
                    open_btn.on_click = [&s, vp](ui::Element&) { s.unlock_inspector(); (void)s.run("volume.inspect", obj({{"path", Value(vp)}})); };
                    if (expanded) {
                        const PickerCard of(vp);
                        build_volume_inspector_body(s, card, vp, true, "inline-");
                    }
                }
            }
        }
        ui::Element& add = add_child(body_scroll, "Dropdown", "inspector-add", "jage-add-component");
        std::string choices = "Add Component";
        std::vector<std::string> types;
        for (const schema::Type* t : schema::types()) {
            if (!t->is_component || t->internal || e->components.contains(std::string(t->name))) continue;
            if (std::any_of(rest.begin(), rest.end(), [t](const scene::Entity* oe) { return oe->components.contains(std::string(t->name)); })) continue;
            ui::append_choice(choices, t->name);
            types.emplace_back(t->name);
        }
        add.set_attribute("choices", choices);
        add.on_change = [&s, ids, types](ui::Element& dd) {
            const std::size_t i = dd.selected_index();
            if (i == 0 || i > types.size()) return;
            // the list may be older than its object: a component it got meanwhile keeps its values
            const scene::Document* now = s.inspected_document();
            if (now != nullptr && std::ranges::any_of(ids.as_array(), [&](const Value& id) { const scene::Entity* o = now->find(scene::LocalId::parse(id.as_string())); return o != nullptr && o->components.contains(types[i - 1]); })) return;
            (void)s.run("component.add", person_params("component.add", obj({{"ids", ids}, {"type", Value(types[i - 1])}})));
        };
    }
    // the buttons libraries register for a component (extensions.hpp)
    static void component_actions(Session& s, ui::Element& box, const std::string& type, const std::string& sid, const Value& value) {
        ui::Element* row = nullptr;
        for (const InspectorAction& a : inspector_action_registry.all()) {
            Value params;
            if (a.component != type || a.params == nullptr || !a.params(s, sid, value, params)) continue;
            if (row == nullptr) row = &add_child(box, "VisualElement", "inspector-actions-" + type, "jage-toolbar");
            ui::Element& b = add_child(*row, "Button", "inspector-action-" + std::string(a.id), "", a.label);
            b.on_click = [&s, command = std::string(a.command), params = std::move(params)](ui::Element&) {
                const CommandResult r = s.run(command, params);
                if (!r.ok) s.log(core::Severity::Warning, "editor", r.error);
            };
        }
        if (!has_component_source(s, type)) return;
        if (row == nullptr) row = &add_child(box, "VisualElement", "inspector-actions-" + type, "jage-toolbar");
        ui::Element& edit = add_child(*row, "Button", "inspector-edit-source-" + type, "", edit_source_label(s));
        edit.set_attribute("tooltip", "Open the C# that declares " + type);
        edit.on_click = [&s, type](ui::Element&) { (void)s.run("script.open", obj({{"type", Value(type)}})); };
    }
    // A UiDocument's files open in the code editor; the live document's issues follow, each a click away from its line.
    void ui_document_extras(Session& s, ui::Element& box, const std::string& sid, const Value& value) {
        ui::Element& row = add_child(box, "VisualElement", "ui-document-open", "jage-toolbar");
        for (const auto& [which, label] : {std::pair<const char*, const char*>{"markup", "Open Markup"}, {"stylesheet", "Open Style Sheet"}}) {
            const Value* ref = value.find(which);
            const bool set = ref != nullptr && ref->type() == core::json::Type::String && assets::AssetId::parse(ref->as_string()).valid();
            ui::Element& b = add_child(row, "Button", std::string("ui-open-") + which, "", label);
            b.set_enabled(set);
            const std::string w = which;
            b.on_click = [&s, sid, w](ui::Element&) { (void)s.run("ui.open", obj({{"entity", Value(sid)}, {"which", Value(w)}})); };
        }
        ui_key_ = ui_issues_key(s);
        const std::uint64_t doc = ui_document_of(s, scene::LocalId::parse(sid));
        const std::vector<std::string> issues = ui_document_issues(doc);
        if (doc == 0) { add_child(box, "Label", "ui-document-state", "jage-hint", "not live: the Game tab shows it once it is open"); return; }
        if (const ui::Document* live = scripting::bindings::ui_document(doc)) {
            const std::string_view sf = live->sound_for(live->root(), ui::UiSoundEvent::Focus);
            const std::string_view sp = live->sound_for(live->root(), ui::UiSoundEvent::Press);
            const std::string_view sc = live->sound_for(live->root(), ui::UiSoundEvent::Confirm);
            const std::string_view sx = live->sound_for(live->root(), ui::UiSoundEvent::Cancel);
            if (!sf.empty() || !sp.empty() || !sc.empty() || !sx.empty()) {
                std::string summary = "theme sounds (bus " + std::string(live->sound_bus_for(live->root())) + "):";
                if (!sf.empty()) summary += " focus=" + std::string(sf);
                if (!sp.empty()) summary += " press=" + std::string(sp);
                if (!sc.empty()) summary += " confirm=" + std::string(sc);
                if (!sx.empty()) summary += " cancel=" + std::string(sx);
                add_child(box, "Label", "ui-document-sounds", "jage-dim", summary);
            }
        }
        if (issues.empty()) { add_child(box, "Label", "ui-document-state", "jage-badge jage-badge--ok", "no issues"); return; }
        ui::Element& list = add_child(box, "VisualElement", "ui-document-issues", "");
        for (std::size_t i = 0; i < issues.size(); ++i) {
            ui::Element& line = add_child(list, "Label", "ui-issue-" + std::to_string(i), "jage-row jage-console--warning", issues[i]);
            line.set_picking(true);
            const std::string text = issues[i];
            line.on_click = [&s, text](ui::Element&) { open_issue(s, text); };
        }
    }
    // "<path>:<line>: message" opens the path below assets at its line
    static void open_issue(Session& s, const std::string& text) {
        const std::size_t colon = text.find(':');
        if (colon == std::string::npos || s.assets() == nullptr) return;
        const std::size_t second = text.find(':', colon + 1);
        const int line = second == std::string::npos ? 1 : std::atoi(text.substr(colon + 1, second - colon - 1).c_str());
        std::string full, error;
        const std::string path = text.substr(0, colon);
        if (!s.assets()->file(path, full, error)) { s.log(core::Severity::Warning, "ui", "cannot open " + path + ": " + error); return; }
        const CommandResult r = s.run("script.open", obj({{"file", Value(full)}, {"line", Value(static_cast<std::int64_t>(std::max(line, 1)))}}));
        if (!r.ok) s.log(core::Severity::Warning, "ui", "cannot open " + path + ": " + r.error);
    }
    // the scene documents' revision while the selection has a UiDocument; 0 without one
    static std::uint64_t ui_issues_key(Session& s) {
        const OpenDocument* d = s.active();
        const scene::Entity* e = d != nullptr ? s.inspected_document()->find(s.primary()) : nullptr;
        if (e == nullptr || !e->components.contains("UiDocument")) return 0;
        return scripting::bindings::ui_documents_revision() | 1;
    }
    // The documents are read again only after an edit of more than values, not at every step of a slider.
    bool lacks_sky(Session& s) {
        if (live_world_has_sky(s)) return false;
        std::tuple now(s.version_beyond_values(), s.playing(), s.active() != nullptr ? s.active()->name : std::string());
        if (sky_asked_ != now) {
            sky_asked_ = std::move(now);
            no_sky_ = documents_lack_sky(s);
        }
        return no_sky_;
    }
    std::optional<std::tuple<std::uint64_t, bool, std::string>> sky_asked_;
    bool no_sky_ = false;
    // The running game is asked each time, the scene after an edit of more than values.
    bool lacks_shape(Session& s, scene::LocalId id) {
        if (s.playing()) return body_lacks_collider(s, id);
        std::tuple now(s.version_beyond_values(), id, s.active()->name);
        if (shape_asked_ != now) {
            shape_asked_ = std::move(now);
            no_shape_ = body_lacks_collider(s, id);
        }
        return no_shape_;
    }
    std::optional<std::tuple<std::uint64_t, scene::LocalId, std::string>> shape_asked_;
    bool no_shape_ = false;
    std::uint64_t built_schema_revision_ = 0;
    std::uint64_t built_schema_build_ = 0;
    std::string built_schema_error_;
    std::uint64_t builds_ = 0, fitted_build_ = 0;
    float fitted_panel_ = 0;
    std::uint64_t ui_key_ = 0;
    scene::LocalId body_card_;  // the one object whose RigidBody card stands open
    std::shared_ptr<const InspectorSubject> built_lock_;
    bool built_held_ = true;
    bool numbers_written_ = false;  // by write_numbers: the fields' handlers still hold the values they were built with
    bool whole_ = true, waits_ = false;  // what write_numbers found last, and whether the rest of it waits for the hand to let go
    std::uint64_t written_version_ = 0;  // the session's version write_numbers saw last
    std::string built_scene_, built_subject_;
    bool built_playing_ = false, over_other_ = false;  // over_other_: it stands over another object than the session's
    GraphSettings graph_settings_;
    std::uint64_t built_graph_ = 0, built_content_ = 0;
    MaterialInspectorCache mat_cache_;
    core::Sha256 shown_set_;
    std::string watched_volume_file_;
    platform::FileIdentity watched_volume_id_{};
};
}  // namespace

namespace {
// An [InspectorWindow] type as a panel: its fields and buttons over the window's value, every edit inspector.window.
class AttributeWindowPanel : public Panel {
public:
    explicit AttributeWindowPanel(std::string id) : id_(std::move(id)), type_(id_.substr(std::string_view("window:").size())) {}
    std::string_view id() const noexcept override { return id_; }
    void tick(Session& s, ui::Element&, float) override {
        if (schema::registration_revision() != built_schema_revision_ || s.schema_work() != built_schema_build_) dirty = true;
        if (collect_method_conditions(s)) dirty = true;
    }
    void build(Session& s, ui::Element& root) override {
        root.add_class("jage-inspector");
        built_schema_revision_ = schema::registration_revision();
        built_schema_build_ = s.schema_work();
        bind_pickers(&s);
        PickerScope pickers(*this, s, type_);
        const schema::Type* t = schema::find_type(type_);
        const InspectorLayout layout = t != nullptr ? inspector_layout(*t) : InspectorLayout{};
        if (t == nullptr || layout.window.empty()) {
            add_child(root, "Label", "window-missing", "jage-hint",
                      s.schema_work() != 0 ? "loading script types..." : "no attribute window " + type_ + ": sync script components or start Play");
            return;
        }
        ui::Element& body = add_child(root, "VisualElement", "window-" + type_, "jage-component");
        add_child(body, "Label", "window-title", "jage-title", layout.window);
        const std::string type = type_;
        const FieldCommit commit = [&s, type](const FieldRef& f, const Value& v, bool) {
            const CommandResult r = s.run("inspector.window", obj({{"type", Value(type)}, {"field", Value(f.path)}, {"value", v}}));
            if (!r.ok) s.log(core::Severity::Warning, "inspector", r.error);
        };
        const InspectorTargetScope target(InspectorTarget{{}, type_});
        build_component_widgets(body, *t, type_, inspector_window_value(s, *t), nullptr, commit);
    }

private:
    std::string id_, type_;
    std::uint64_t built_schema_revision_ = 0;
    std::uint64_t built_schema_build_ = 0;
};
}  // namespace

std::unique_ptr<Panel> make_attribute_window_panel(std::string_view id) { return std::make_unique<AttributeWindowPanel>(std::string(id)); }

void build_volume_inspector_body(Session& s, ui::Element& root, const std::string& path, bool inline_card, const std::string& id_prefix) {
    if (path.empty()) return;
    bind_pickers(&s);
    if (const assets::Database* db = s.assets(); db != nullptr && db->package_asset(path)) {
        add_child(root, "Label", id_prefix + "inspector-volume-issue", "jage-hint", path + " belongs to a package and is read-only");
        return;
    }
    const CommandResult got = s.run("volume.get", obj({{"path", Value(path)}}));
    if (!got.ok) {
        add_child(root, "Label", id_prefix + "inspector-volume-issue", "jage-hint", got.error);
        return;
    }
    const std::string prof_name = got.value.find("name") != nullptr && !got.value.find("name")->as_string().empty()
                                      ? got.value.find("name")->as_string()
                                      : asset_stem(path);
    if (!inline_card) {
        ui::Element& card = add_child(root, "VisualElement", "inspector-entity", "jage-inspector-entity");
        ui::Element& head = add_child(card, "VisualElement", "inspector-head", "jage-inspector-head");
        add_child(head, "Label", "inspector-volume-name", "jage-grow jage-title", prof_name).set_attribute("tooltip", path);
        add_child(card, "Label", "inspector-volume-path", "jage-dim", path);
    }

    const Value* effects = got.value.find("effects");
    std::vector<const VolumeEffectDesc*> active, available;
    for (const VolumeEffectDesc& d : volume_effect_descs()) {
        if (effects != nullptr && effects->type() == core::json::Type::Object && effects->find(d.name) != nullptr) active.push_back(&d);
        else available.push_back(&d);
    }

    ui::Element& add_bar = add_child(root, "VisualElement", "", "jage-toolbar");
    ui::Element& add_dd = add_child(add_bar, "Dropdown", id_prefix + "volume-add-effect", "jage-grow");
    std::string choices = "Add Override...";
    for (const VolumeEffectDesc* d : available) ui::append_choice(choices, d->title);
    add_dd.set_attribute("choices", choices);
    add_dd.set_selected_index(0);
    add_dd.set_enabled(!available.empty());
    add_dd.on_change = [&s, path, available](ui::Element& e) {
        if (e.selected_index() == 0 || e.selected_index() > available.size()) return;
        const std::string ename(available[e.selected_index() - 1]->name);
        (void)s.run("volume.effect.add", obj({{"path", Value(path)}, {"effect", Value(ename)}}));
    };

    if (active.empty()) {
        add_child(root, "Label", id_prefix + "volume-empty", "jage-hint", "No overrides in this profile: choose Add Override...");
        return;
    }

    for (const VolumeEffectDesc* d : active) {
        const std::string ename(d->name);
        const std::string fold_key = path + ":" + ename;
        const bool folded = std::find(s.folded_volume_effects.begin(), s.folded_volume_effects.end(), fold_key) != s.folded_volume_effects.end();
        ui::Element& card = add_child(root, "VisualElement", id_prefix + "volume-effect-" + ename, "jage-component");
        ui::Element& header = add_child(card, "VisualElement", id_prefix + "volume-effect-fold-" + ename, "jage-foldout");
        header.set_picking(true);
        header.on_click = [&s, fold_key](ui::Element&) {
            const auto it = std::find(s.folded_volume_effects.begin(), s.folded_volume_effects.end(), fold_key);
            if (it == s.folded_volume_effects.end()) s.folded_volume_effects.push_back(fold_key);
            else s.folded_volume_effects.erase(it);
            s.touch("inspector");
        };
        add_icon(header, folded ? Icon::ChevronRight : Icon::ChevronDown, "jage-foldout__chevron");
        add_child(header, "Label", "", "jage-grow jage-foldout__title", std::string(d->title));
        ui::Element& all_btn = add_child(header, "Button", id_prefix + "volume-effect-all-" + ename, "jage-ghost", "All");
        all_btn.on_click = [&s, path, ename](ui::Element&) {
            (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value(ename)}, {"all_overrides", Value(true)}}));
        };
        ui::Element& none_btn = add_child(header, "Button", id_prefix + "volume-effect-none-" + ename, "jage-ghost", "None");
        none_btn.on_click = [&s, path, ename](ui::Element&) {
            (void)s.run("volume.set", obj({{"path", Value(path)}, {"effect", Value(ename)}, {"all_overrides", Value(false)}}));
        };
        ui::Element& rem_btn = add_child(header, "Button", id_prefix + "volume-effect-remove-" + ename, "jage-ghost", "Remove");
        rem_btn.on_click = [&s, path, ename](ui::Element&) {
            (void)s.run("volume.effect.remove", obj({{"path", Value(path)}, {"effect", Value(ename)}}));
        };
        if (folded) continue;
        if (ename == "AmbientOcclusion") add_feature_notice(s, card, ename, "This override does nothing", "ao.form");
        const Value* eobj = effects != nullptr ? effects->find(ename) : nullptr;
        for (const VolumeParamDesc& p : d->params) {
            const Value* pv = eobj != nullptr ? eobj->find(p.name) : nullptr;
            build_volume_param_row(s, card, path, id_prefix, ename, p, pv != nullptr ? *pv : Value(core::json::Object{}));
        }
        for (const VolumeCurveDesc& c : d->curves) {
            const Value* cv = eobj != nullptr ? eobj->find(c.name) : nullptr;
            build_volume_curve_widget(s, card, path, id_prefix, c, cv != nullptr ? *cv : Value(core::json::Object{}));
        }
    }
}

std::unique_ptr<Panel> make_inspector_panel() { return std::make_unique<InspectorPanel>(); }
bool show_in_inspector(Session& s, std::string_view id) {
    if (!id.empty() && inspector_content_registry.find(id) == nullptr) return false;
    if (s.inspected_content == id) return true;
    s.inspected_content = id;
    s.graph_choice.shown = false;
    s.touch("selection");
    return true;
}

}  // namespace jage::editor

namespace jage::editor {
namespace {
CommandResult inspector_read(Session& s, const CommandArgs& args) {
    const auto* document = s.inspected_document();
    if (!document) return CommandResult::fail("Open a scene to read its Inspector.");
    const auto primary = args.get("entity") ? scene::LocalId::parse(args.str("entity")) : s.primary();
    const auto* entity = document->find(primary);
    if (!entity) return CommandResult::fail("Select an entity or give its local id in entity.");
    std::vector<scene::LocalId> ids{primary};
    if (!args.get("entity")) for (const auto id : s.selection()) if (id != primary && document->find(id)) ids.push_back(id);
    using Components = std::map<std::string, Value>;
    std::vector<Components> prefabs;
    prefabs.reserve(ids.size());
    std::vector<const Components*> inputs;
    Components baseline;
    for (const auto id : ids) {
        const auto* source = document->find(id);
        if (!source->prefab) inputs.push_back(&source->components);
        else inputs.push_back(&prefabs.emplace_back(prefab_effective_root_components(s, *source, id == primary ? &baseline : nullptr)));
    }
    const InspectorTargetScope target(InspectorTarget{primary.str(), {}, true});
    auto* previous = g_picker_session;
    bind_pickers(&s);
    Array cards;
    for (const auto& type : inspector_component_order(s, *entity)) {
        const auto first = inputs.front()->find(type);
        if (first == inputs.front()->end()) continue;
        const auto& value = first->second;
        std::vector<const Value*> others;
        others.reserve(ids.size() - 1);
        for (std::size_t i = 1; i < inputs.size(); ++i)
            if (const auto found = inputs[i]->find(type); found != inputs[i]->end()) others.push_back(&found->second);
        if (others.size() + 1 != ids.size()) continue;
        const auto prefab = baseline.find(type);
        const auto* original = prefab == baseline.end() ? nullptr : &prefab->second;
        Array sections, fields;
        if (const auto* component_type = schema::find_type(type)) {
            ui::Document page;
            auto& box = page.root();
            build_component_widgets(box, *component_type, type, value, original, [](const FieldRef&, const Value&, bool) {}, {}, others, document->space());
            build_inspector_sections(s, box, type, value, ids, &sections);
            const auto prefix = "field-" + type + "-";
            box.visit([&](ui::Element& row) {
                if (!row.has_class("jage-field") || !row.name().starts_with(prefix)) return;
                const auto path = row.name().substr(prefix.size());
                const auto* current = value_at(value, path);
                fields.emplace_back(Object{{"path", Value(path)}, {"value", current ? *current : Value()}, {"mixed", Value(row.has_class("jage-field--mixed"))},
                                           {"overridden", Value(row.has_class("jage-field--override"))}, {"read_only", Value(row.has_class("jage-field--readonly"))}});
            });
        }
        cards.emplace_back(Object{{"type", Value(type)}, {"fields", Value(std::move(fields))}, {"sections", Value(std::move(sections))},
                                  {"folded", Value(std::ranges::find(s.folded_components, type) != s.folded_components.end())}});
    }
    bind_pickers(previous);
    return CommandResult::success(Value(Object{{"entity", Value(primary.str())}, {"count", Value(static_cast<std::int64_t>(ids.size()))}, {"components", Value(std::move(cards))}}));
}
constexpr CommandParam kReadInspector[] = {{"entity", "string", "local entity id, or omit to read the selection", false, true}};
}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("inspector.read", "Read Inspector", "Entity", "", "reads common component fields, their values and state, and project sections with command buttons", jage::editor::kReadInspector, &jage::editor::inspector_read, true, true, false, Runs);
