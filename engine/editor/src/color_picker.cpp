// The colour picker under an Inspector colour field and the colour commands (manual 14, "Colour picker").
#include "color_picker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "inspector_lock.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/commands.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::size_t kRecentColors = 12;

// What the colour commands keep for the session: the recent colours, newest first, and the field the eyedropper writes.
struct ColorState final : CommandState {
    std::vector<Rgba> recent;
    Value eyedropper;       // {ids, type, field} while armed, null otherwise
    std::string eyedropper_scene;  // the scene of those ids
    std::string open_field;  // "<component>/<path>" of the open picker, kept across the Inspector's rebuilds
};
ColorState& color_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("color");
    if (slot == nullptr) slot = std::make_unique<ColorState>();
    return static_cast<ColorState&>(*slot);  // only this file fills the slot
}

Value rgba_value(const Rgba& c) { Array a; for (const double v : {c.r, c.g, c.b, c.a}) a.emplace_back(v); return Value(std::move(a)); }
bool rgba_of(const Value& v, Rgba& out) {
    if (v.type() != core::json::Type::Array || v.as_array().size() < 3) return false;
    const Array& a = v.as_array();
    for (const Value& c : a) if (!c.is_number()) return false;
    out = {a[0].as_double(), a[1].as_double(), a[2].as_double(), a.size() > 3 ? a[3].as_double() : 1.0};
    return true;
}
void remember(Session& s, const Rgba& c) {
    std::vector<Rgba>& r = color_state(s).recent;
    r.erase(std::remove_if(r.begin(), r.end(), [&](const Rgba& o) { return o.r == c.r && o.g == c.g && o.b == c.b && o.a == c.a; }), r.end());
    r.insert(r.begin(), c);
    if (r.size() > kRecentColors) r.resize(kRecentColors);
}
Value parts_value(const Rgba& c) {
    const ColorParts p = split_color(c);
    Object o;
    o.emplace_back("color", rgba_value(c));
    o.emplace_back("hex", Value(hex_of(p)));
    o.emplace_back("hsv", Value(Array{Value(p.h), Value(p.s), Value(p.v)}));
    o.emplace_back("alpha", Value(p.a));
    o.emplace_back("intensity", Value(p.intensity));
    return Value(std::move(o));
}

// the entities a colour command writes: `ids`, else `id`, else the primary
std::vector<scene::LocalId> color_targets(Session& s, const CommandArgs& a) {
    std::vector<scene::LocalId> out;
    if (const Value* ids = a.get("ids"); ids != nullptr && ids->type() == core::json::Type::Array) {
        for (const Value& v : ids->as_array()) if (v.type() == core::json::Type::String) out.push_back(scene::LocalId::parse(v.as_string()));
    } else if (!a.str("id").empty() && a.str("id") != "primary") out.push_back(scene::LocalId::parse(a.str("id")));
    else if (s.primary().valid()) out.push_back(s.primary());
    return out;
}
const Value* field_value(const scene::Entity& e, std::string_view type, std::string_view path) {
    const auto it = e.components.find(std::string(type));
    if (it == e.components.end()) return nullptr;
    const Value* at = &it->second;
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        at = at->find(path.substr(0, dot));
        path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    }
    return at;
}
// Writes `c` into the field of every target as one undo step and keeps it among the recent colours.
CommandResult write_color(Session& s, const std::vector<scene::LocalId>& ids, std::string_view type, std::string_view field, const Rgba& c, bool merge) {
    if (ids.empty()) return CommandResult::fail("no entity: pass id or ids, or select one");
    std::vector<scene::Command> batch;
    for (const scene::LocalId id : ids) batch.push_back(scene::cmd_set_property(id, type, field, rgba_value(c)));
    const scene::Result r = batch.size() == 1 ? s.apply(batch[0], merge) : s.apply(scene::cmd_batch(std::move(batch)), merge);
    if (!r.ok) return CommandResult::fail(r.reason);
    remember(s, c);
    return CommandResult::success(parts_value(c));
}

CommandResult color_set(Session& s, const CommandArgs& a) {
    OpenDocument* d = s.active();
    if (d == nullptr) return CommandResult::fail("no scene open");
    const std::vector<scene::LocalId> ids = color_targets(s, a);
    const scene::Entity* first = ids.empty() ? nullptr : d->doc->find(ids[0]);
    if (first == nullptr) return CommandResult::fail("no such entity");
    const Value* now = field_value(*first, a.str("type"), a.str("field"));
    Rgba c;
    if (now == nullptr || !rgba_of(*now, c)) return CommandResult::fail("no colour field " + a.str("type") + "." + a.str("field") + " on the entity");
    ColorParts p = split_color(c);
    if (const Value* rgb = a.get("rgb")) {
        Rgba in;
        if (!rgba_of(*rgb, in)) return CommandResult::fail("rgb: [r, g, b] or [r, g, b, a]");
        const double alpha = rgb->as_array().size() > 3 ? in.a : p.a;
        p = split_color(in);
        p.a = alpha;
    }
    if (const Value* hsv = a.get("hsv")) {
        if (hsv->type() != core::json::Type::Array || hsv->as_array().size() != 3) return CommandResult::fail("hsv: [hue degrees, saturation 0-1, value 0-1]");
        const Array& h = hsv->as_array();
        p.h = std::fmod(std::fmod(h[0].as_double(), 360.0) + 360.0, 360.0);
        p.s = std::clamp(h[1].as_double(), 0.0, 1.0);
        p.v = std::clamp(h[2].as_double(), 0.0, 1.0);
    }
    if (!a.str("hex").empty()) {
        Rgba in;
        bool has_alpha = false;
        if (!parse_hex(a.str("hex"), in, has_alpha)) return CommandResult::fail("hex: #RGB, #RRGGBB or #RRGGBBAA");
        const ColorParts q = split_color(in);
        p.h = q.h; p.s = q.s; p.v = q.v;
        if (has_alpha) p.a = in.a;
    }
    if (a.get("alpha") != nullptr) p.a = std::clamp(a.num("alpha"), 0.0, 1.0);
    if (a.get("intensity") != nullptr) p.intensity = std::max(0.0, a.num("intensity"));
    return write_color(s, ids, a.str("type"), a.str("field"), join_color(p), a.flag("merge"));
}

CommandResult color_recent(Session& s, const CommandArgs& a) {
    ColorState& st = color_state(s);
    if (a.flag("clear")) st.recent.clear();
    if (const Value* add = a.get("add")) {
        Rgba c;
        if (!rgba_of(*add, c)) return CommandResult::fail("add: [r, g, b, a]");
        remember(s, c);
    }
    Array list;
    for (const Rgba& c : st.recent) list.push_back(rgba_value(c));
    Object o;
    o.emplace_back("recent", Value(std::move(list)));
    return CommandResult::success(Value(std::move(o)));
}

// one pixel of a view's last frame as the colour it shows, alpha 1
bool sample_view(Session& s, std::string_view view, double x, double y, Rgba& out, std::string& error) {
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (view == "game") {
        if (!game_view(s).render_now(error, &rgba, &w, &h)) return false;
    } else if (view == "scene") {
        SceneView& v = scene_view(s);
        if (!v.read_display(rgba, error)) return false;
        w = v.width();
        h = v.height();
    } else {
        error = "view: scene or game";
        return false;
    }
    if (x < 0 || y < 0 || x >= w || y >= h || rgba.size() < static_cast<std::size_t>(w) * h * 4) { error = "the pixel lies outside the view's " + std::to_string(w) + " x " + std::to_string(h) + " pixels"; return false; }
    const std::size_t at = (core::saturate_cast<std::size_t>(y) * w + core::saturate_cast<std::size_t>(x)) * 4;
    out = {rgba[at] / 255.0, rgba[at + 1] / 255.0, rgba[at + 2] / 255.0, 1.0};
    return true;
}

CommandResult color_sample(Session& s, const CommandArgs& a) {
    Rgba c;
    std::string error;
    if (!sample_view(s, a.str("view", "scene"), a.num("x"), a.num("y"), c, error)) return CommandResult::fail(error);
    if (a.str("type").empty()) return CommandResult::success(parts_value(c));
    OpenDocument* d = s.active();
    if (d == nullptr) return CommandResult::fail("no scene open");
    const std::vector<scene::LocalId> ids = color_targets(s, a);
    const scene::Entity* first = ids.empty() ? nullptr : d->doc->find(ids[0]);
    const Value* now = first != nullptr ? field_value(*first, a.str("type"), a.str("field")) : nullptr;
    Rgba was;
    if (now == nullptr || !rgba_of(*now, was)) return CommandResult::fail("no colour field " + a.str("type") + "." + a.str("field") + " on the entity");
    c.a = was.a;  // the eyedropper takes the colour and keeps the alpha
    return write_color(s, ids, a.str("type"), a.str("field"), c, false);
}

CommandResult color_eyedropper(Session& s, const CommandArgs& a) {
    ColorState& st = color_state(s);
    if (a.flag("cancel")) { st.eyedropper = Value(); s.touch("eyedropper"); return CommandResult::success(Value(Object{{"armed", Value(false)}})); }
    if (a.str("type").empty() || a.str("field").empty()) return CommandResult::fail("type and field name the colour the next click in the Scene or Game view writes");
    Array ids;
    for (const scene::LocalId id : color_targets(s, a)) ids.emplace_back(id.str());
    if (ids.empty()) return CommandResult::fail("no entity: pass id or ids, or select one");
    st.eyedropper = Value(Object{{"ids", Value(std::move(ids))}, {"type", Value(a.str("type"))}, {"field", Value(a.str("field"))}});
    st.eyedropper_scene = s.active()->name;
    s.touch("eyedropper");
    return CommandResult::success(Value(Object{{"armed", Value(true)}}));
}

constexpr CommandParam kColorSet[] = {{"id", "string", "local id (the primary by default)", false}, {"ids", "array", "local ids: each gets the colour, one undo step", false}, {"type", "string", "component type", true}, {"field", "string", "dotted path of the colour field", true},
    {"rgb", "array", "[r, g, b] or [r, g, b, a]: the colour, an HDR one with components above 1", false}, {"hsv", "array", "[hue degrees, saturation 0-1, value 0-1] of the colour without its intensity", false}, {"hex", "string", "#RRGGBB or #RRGGBBAA of the colour without its intensity", false},
    {"alpha", "number", "0 to 1", false}, {"intensity", "number", "HDR intensity in stops: the colour is multiplied by 2^intensity", false}, {"merge", "bool", "join the previous edit of the field (a drag)", false}};
constexpr CommandParam kColorRecent[] = {{"add", "array", "[r, g, b, a] to put first", false}, {"clear", "bool", "forget every recent colour first", false}};
constexpr CommandParam kColorSample[] = {{"view", "string", "scene (default) or game", false}, {"x", "number", "pixel column of the view's target", true}, {"y", "number", "pixel row of the view's target", true},
    {"id", "string", "local id (the primary by default)", false}, {"ids", "array", "local ids", false}, {"type", "string", "component type: with field, the sampled colour is written there", false}, {"field", "string", "dotted path of the colour field", false}};
constexpr CommandParam kColorEyedropper[] = {{"id", "string", "local id (the primary by default)", false}, {"ids", "array", "local ids", false}, {"type", "string", "component type", false}, {"field", "string", "dotted path of the colour field", false}, {"cancel", "bool", "disarm", false}};
}  // namespace

JAGE_EDITOR_COMMAND("color.set", "Set Colour", "Entity", "", "sets a colour field from rgb, hsv or hex with alpha and HDR intensity, one undo step; answers the colour in every form", kColorSet, &color_set, true, true, true, None);
JAGE_EDITOR_COMMAND("color.recent", "Recent Colours", "Entity", "", "the colours set last, newest first (twelve at most)", kColorRecent, &color_recent, false, false, false, None);
JAGE_EDITOR_COMMAND("color.sample", "Sample Colour", "Entity", "", "the colour of a pixel of the Scene or Game view; with type and field it is written there (alpha kept), one undo step", kColorSample, &color_sample, true, true, true, None);
JAGE_EDITOR_COMMAND("color.eyedropper", "Colour Eyedropper", "Entity", "", "arms the eyedropper: the next click in the Scene or Game view samples its pixel into the colour field", kColorEyedropper, &color_eyedropper, true, true, false, None);

ColorParts split_color(const Rgba& c) noexcept {
    ColorParts p;
    const double peak = std::max({c.r, c.g, c.b});
    const double scale = peak > 1 ? peak : 1.0;
    p.intensity = peak > 1 ? std::log2(peak) : 0.0;
    const double r = std::max(0.0, c.r / scale), g = std::max(0.0, c.g / scale), b = std::max(0.0, c.b / scale);
    const double hi = std::max({r, g, b}), lo = std::min({r, g, b}), span = hi - lo;
    p.v = hi;
    p.s = hi > 0 ? span / hi : 0;
    if (span > 0) {
        double h = hi == r ? (g - b) / span : hi == g ? 2 + (b - r) / span : 4 + (r - g) / span;
        h *= 60;
        p.h = h < 0 ? h + 360 : h;
    }
    p.a = c.a;
    return p;
}

Rgba join_color(const ColorParts& p) noexcept {
    const double h = std::fmod(std::fmod(p.h, 360.0) + 360.0, 360.0) / 60.0, s = std::clamp(p.s, 0.0, 1.0), v = std::clamp(p.v, 0.0, 1.0);
    const double c = v * s, x = c * (1 - std::fabs(std::fmod(h, 2.0) - 1)), m = v - c;
    double r = 0, g = 0, b = 0;
    switch (static_cast<int>(h) % 6) {
        case 0: r = c; g = x; break;
        case 1: r = x; g = c; break;
        case 2: g = c; b = x; break;
        case 3: g = x; b = c; break;
        case 4: r = x; b = c; break;
        default: r = c; b = x; break;
    }
    const double scale = std::exp2(std::max(0.0, p.intensity));
    return {(r + m) * scale, (g + m) * scale, (b + m) * scale, std::clamp(p.a, 0.0, 1.0)};
}

std::string hex_of(const ColorParts& p) {
    ColorParts flat = p;
    flat.intensity = 0;
    const Rgba c = join_color(flat);
    const auto byte = [](double v) { return core::saturate_cast<unsigned>(std::round(std::clamp(v, 0.0, 1.0) * 255)); };
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02X%02X%02X", byte(c.r), byte(c.g), byte(c.b));
    return buf;
}

bool parse_hex(std::string_view text, Rgba& out, bool& alpha) {
    if (!text.empty() && text[0] == '#') text.remove_prefix(1);
    if (text.size() != 3 && text.size() != 6 && text.size() != 8) return false;
    unsigned v[8] = {};
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= '0' && c <= '9') v[i] = static_cast<unsigned>(c - '0');
        else if (c >= 'a' && c <= 'f') v[i] = static_cast<unsigned>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v[i] = static_cast<unsigned>(c - 'A' + 10);
        else return false;
    }
    const auto pair = [&](std::size_t i) { return (v[i] * 16 + v[i + 1]) / 255.0; };
    alpha = text.size() == 8;
    if (text.size() == 3) out = {v[0] * 17 / 255.0, v[1] * 17 / 255.0, v[2] * 17 / 255.0, 1.0};
    else out = {pair(0), pair(2), pair(4), alpha ? pair(6) : 1.0};
    return true;
}

bool hdr_field(const schema::Field& f) noexcept { return !(f.has_max && f.max <= 1); }

bool eyedropper_click(Session& s, std::string_view view, double x, double y) {
    ColorState& st = color_state(s);
    if (st.eyedropper.type() != core::json::Type::Object) return false;
    Value args = st.eyedropper;
    st.eyedropper = Value();
    CommandResult r;
    if (s.active() != nullptr && s.active()->name == st.eyedropper_scene) {
        args.set("view", Value(std::string(view)));
        args.set("x", Value(std::floor(x)));
        args.set("y", Value(std::floor(y)));
        r = s.run("color.sample", args);
    } else {
        // armed for an object of another scene: the pixel is this view's, the field that scene's
        Rgba c;
        std::string error;
        auto place = std::make_shared<InspectorSubject>();
        place->document = st.eyedropper_scene;
        if (sample_view(s, view, std::floor(x), std::floor(y), c, error)) {
            args.set("rgb", Value(Array{Value(c.r), Value(c.g), Value(c.b)}));
            const InspectorScope in(s, place);
            r = in.holds() ? s.run("color.set", args) : CommandResult::fail("scene " + place->document + " is not open");
        } else {
            r = CommandResult::fail(error);
        }
    }
    if (!r.ok) s.log(core::Severity::Warning, "editor", "eyedropper: " + r.error);
    return true;
}

namespace {
// The picker's working colour: a drag in the field or the hue strip moves it and commits once at the release.
struct PickerState {
    ColorParts parts;
    bool hdr = true;
    bool dragging_field = false, dragging_hue = false;
    ui::Element* popup = nullptr;
};

// a swatch shows the colour without its intensity, as the hex code reads
ui::Color swatch_color(const Rgba& c) { ColorParts p = split_color(c); p.intensity = 0; const Rgba flat = join_color(p); return ui::Color{static_cast<float>(flat.r), static_cast<float>(flat.g), static_cast<float>(flat.b), 1}; }
ui::Color ui_color(const Rgba& c) { return ui::Color{static_cast<float>(std::clamp(c.r, 0.0, 1.0)), static_cast<float>(std::clamp(c.g, 0.0, 1.0)), static_cast<float>(std::clamp(c.b, 0.0, 1.0)), 1}; }
ui::MeshVertex vertex(float x, float y, const ui::Color& c) { ui::MeshVertex v; v.x = x; v.y = y; v.tint = c; return v; }
void gradient_quad(ui::DrawList& out, const ui::Rect& r, const ui::Color& tl, const ui::Color& tr, const ui::Color& br, const ui::Color& bl) {
    const ui::MeshVertex v[] = {vertex(r.x, r.y, tl), vertex(r.x + r.width, r.y, tr), vertex(r.x + r.width, r.y + r.height, br), vertex(r.x, r.y + r.height, bl)};
    const std::uint32_t idx[] = {0, 1, 2, 0, 2, 3};
    out.mesh(v, idx, 0);
}
void mark(ui::DrawList& out, float x, float y) {
    const float widths[4] = {1, 1, 1, 1}, radii[4] = {4, 4, 4, 4};
    out.border(ui::Rect{x - 4, y - 4, 8, 8}, ui::Color{1, 1, 1, 1}, widths, radii);
}

void fill_picker(const std::shared_ptr<PickerState>& st, const FieldRef& f, const FieldCommit& commit, Session* session);

// the text fields and the preview after the working colour moved, without committing
void show_parts(PickerState& st) {
    if (st.popup == nullptr) return;
    const Rgba c = join_color(st.parts);
    const auto set = [&](const char* name, const std::string& text) { if (ui::Element* e = st.popup->find(name); e != nullptr && st.popup->document() != nullptr && st.popup->document()->focused() != e) e->set_text(text); };
    const auto num = [](double v, int digits) {
        char b[32];
        std::snprintf(b, sizeof b, "%.*f", digits, v);
        std::string t(b);
        while (t.size() > 1 && t.back() == '0') t.pop_back();
        if (t.back() == '.') t.pop_back();
        return t;
    };
    set("color-h", num(st.parts.h, 1));
    set("color-s", num(st.parts.s * 100, 1));
    set("color-v", num(st.parts.v * 100, 1));
    set("color-r", num(c.r, 3));
    set("color-g", num(c.g, 3));
    set("color-b", num(c.b, 3));
    set("color-a", num(st.parts.a, 3));
    set("color-hex", hex_of(st.parts));
    set("color-intensity", num(st.parts.intensity, 2));
    if (ui::Element* preview = st.popup->find("color-preview")) preview->set_inline_property("background-color", ui::color_text(swatch_color(c)));
    if (ui::Element* field = st.popup->find("color-field")) field->mark_layout_dirty();
}

void commit_parts(PickerState& st, const FieldRef& f, const FieldCommit& commit, Session* session) {
    const Rgba c = join_color(st.parts);
    commit(f, rgba_value(c), false);
    if (session != nullptr) remember(*session, c);
}

void fill_picker(const std::shared_ptr<PickerState>& st, const FieldRef& f, const FieldCommit& commit, Session* session) {
    ui::Element& popup = *st->popup;
    std::weak_ptr<PickerState> weak = st;
    ui::Element& top = add_child(popup, "VisualElement", "", "jage-color-picker__top");
    ui::Element& field = add_child(top, "VisualElement", "color-field", "jage-color-picker__field");
    field.set_picking(true);
    field.on_paint = [weak](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        const auto s = weak.lock();
        if (s == nullptr) return;
        ColorParts pure{s->parts.h, 1, 1, 1, 0};
        const ui::Color hue = ui_color(join_color(pure)), white{1, 1, 1, 1}, clear{0, 0, 0, 0}, black{0, 0, 0, 1};
        gradient_quad(out, r, white, hue, hue, white);
        gradient_quad(out, r, clear, clear, black, black);
        mark(out, r.x + static_cast<float>(s->parts.s) * r.width, r.y + (1 - static_cast<float>(s->parts.v)) * r.height);
    };
    field.on_pointer = [weak, f, commit, session](ui::Element& e, const ui::PointerEventRef& ev) {
        const auto s = weak.lock();
        if (s == nullptr || f.read_only) return;
        const ui::Rect r = e.box().world;
        const auto move = [&] {
            s->parts.s = r.width > 0 ? std::clamp(static_cast<double>((ev.x - r.x) / r.width), 0.0, 1.0) : 0;
            s->parts.v = r.height > 0 ? std::clamp(1 - static_cast<double>((ev.y - r.y) / r.height), 0.0, 1.0) : 0;
            show_parts(*s);
        };
        if (ev.kind == "down") { s->dragging_field = true; if (e.document() != nullptr) (void)e.document()->capture_pointer(e, ev.pointer_id); move(); return; }
        if (ev.kind == "move" && s->dragging_field) { move(); return; }
        if (ev.kind == "cancel") { s->dragging_field = false; return; }
        if (ev.kind == "up" && s->dragging_field) {
            s->dragging_field = false;
            if (e.document() != nullptr) e.document()->release_pointer(e, ev.pointer_id);
            commit_parts(*s, f, commit, session);
        }
    };
    ui::Element& hue = add_child(top, "VisualElement", "color-hue", "jage-color-picker__hue");
    hue.set_picking(true);
    hue.on_paint = [weak](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        const auto s = weak.lock();
        if (s == nullptr) return;
        for (int i = 0; i < 6; ++i) {
            const ui::Color a = ui_color(join_color(ColorParts{i * 60.0, 1, 1, 1, 0})), b = ui_color(join_color(ColorParts{(i + 1) * 60.0, 1, 1, 1, 0}));
            gradient_quad(out, ui::Rect{r.x, r.y + r.height * static_cast<float>(i) / 6, r.width, r.height / 6}, a, a, b, b);
        }
        mark(out, r.x + r.width / 2, r.y + static_cast<float>(s->parts.h / 360) * r.height);
    };
    hue.on_pointer = [weak, f, commit, session](ui::Element& e, const ui::PointerEventRef& ev) {
        const auto s = weak.lock();
        if (s == nullptr || f.read_only) return;
        const ui::Rect r = e.box().world;
        const auto move = [&] { s->parts.h = r.height > 0 ? std::clamp(static_cast<double>((ev.y - r.y) / r.height), 0.0, 1.0) * 359.9 : 0; show_parts(*s); };
        if (ev.kind == "down") { s->dragging_hue = true; if (e.document() != nullptr) (void)e.document()->capture_pointer(e, ev.pointer_id); move(); return; }
        if (ev.kind == "move" && s->dragging_hue) { move(); return; }
        if (ev.kind == "cancel") { s->dragging_hue = false; return; }
        if (ev.kind == "up" && s->dragging_hue) {
            s->dragging_hue = false;
            if (e.document() != nullptr) e.document()->release_pointer(e, ev.pointer_id);
            commit_parts(*s, f, commit, session);
        }
    };
    ui::Element& head = add_child(popup, "VisualElement", "", "jage-color-picker__row");
    add_child(head, "VisualElement", "color-preview", "jage-swatch");
    ui::Element& hex = add_child(head, "TextField", "color-hex", "jage-grow");
    hex.set_attribute("is-delayed", "true");
    hex.set_attribute("tooltip", "#RRGGBB or #RRGGBBAA");
    hex.set_enabled(!f.read_only);
    hex.on_change = [weak, f, commit, session](ui::Element& e) {
        const auto s = weak.lock();
        Rgba in;
        bool alpha = false;
        if (s == nullptr || !parse_hex(e.text(), in, alpha)) return;
        const ColorParts q = split_color(in);
        s->parts.h = q.h; s->parts.s = q.s; s->parts.v = q.v;
        if (alpha) s->parts.a = in.a;
        commit_parts(*s, f, commit, session);
    };
    ui::Element& drop = add_child(head, "Button", "color-eyedropper", "", "Pick");
    drop.set_attribute("tooltip", "Sample a colour: click a pixel in the Scene or Game view");
    drop.set_enabled(!f.read_only && session != nullptr);
    drop.on_click = [f, session](ui::Element&) {
        if (session == nullptr) return;
        Array ids;
        for (const scene::LocalId id : session->selection()) ids.emplace_back(id.str());
        Object args{{"ids", Value(std::move(ids))}, {"type", Value(f.component)}, {"field", Value(f.path)}};
        (void)session->run("color.eyedropper", Value(std::move(args)));
    };
    // number rows: each a delayed field that commits the working colour with its own part changed
    struct Part { const char* name; const char* label; int kind; };  // kind: 0 h, 1 s, 2 v, 3 r, 4 g, 5 b, 6 a, 7 intensity
    static constexpr Part kRows[3][3] = {{{"color-h", "H", 0}, {"color-s", "S", 1}, {"color-v", "V", 2}}, {{"color-r", "R", 3}, {"color-g", "G", 4}, {"color-b", "B", 5}}, {{"color-a", "A", 6}, {"color-intensity", "Intensity", 7}, {nullptr, nullptr, 0}}};
    for (const auto& row_parts : kRows) {
        ui::Element& row = add_child(popup, "VisualElement", "", "jage-color-picker__row");
        for (const Part& part : row_parts) {
            if (part.name == nullptr || (part.kind == 7 && !st->hdr)) continue;
            ui::Element& lbl = add_child(row, "Label", "", "jage-color-picker__label", part.label);
            lbl.set_picking(true);
            ui::Element& t = add_child(row, "TextField", part.name, "jage-color-picker__value jage-grow");
            t.set_attribute("is-delayed", "true");
            t.set_enabled(!f.read_only);
            const int kind = part.kind;
            const auto read_part = [kind](const ColorParts& p) -> double {
                if (kind == 0) return p.h;
                if (kind == 1) return p.s * 100.0;
                if (kind == 2) return p.v * 100.0;
                if (kind <= 5) { const Rgba c = join_color(p); return kind == 3 ? c.r : kind == 4 ? c.g : c.b; }
                return kind == 6 ? p.a : p.intensity;
            };
            const auto apply_part = [kind](ColorParts& p, double v) {
                if (kind == 0) p.h = std::fmod(std::fmod(v, 360.0) + 360.0, 360.0);
                else if (kind == 1) p.s = std::clamp(v / 100.0, 0.0, 1.0);
                else if (kind == 2) p.v = std::clamp(v / 100.0, 0.0, 1.0);
                else if (kind <= 5) {
                    Rgba c = join_color(p);
                    (kind == 3 ? c.r : kind == 4 ? c.g : c.b) = std::max(0.0, v);
                    const double alpha = p.a;
                    p = split_color(c);
                    p.a = alpha;
                } else if (kind == 6) p.a = std::clamp(v, 0.0, 1.0);
                else p.intensity = std::max(0.0, v);
            };
            struct ColorScrub { bool active = false; float last_x = 0; double value = 0; };
            auto scrub = std::make_shared<ColorScrub>();
            lbl.on_pointer = [weak, f, commit, session, kind, read_part, apply_part, scrub](ui::Element&, const ui::PointerEventRef& ev) {
                const auto s = weak.lock();
                if (s == nullptr || f.read_only) return;
                if (ev.kind == "down") { *scrub = {true, ev.x, read_part(s->parts)}; return; }
                if (ev.kind == "up" || ev.kind == "cancel") { scrub->active = false; return; }
                if (ev.kind == "move" && scrub->active) {
                    const double step = (kind <= 2 ? 1.0 : 0.01) * (ev.shift ? 10.0 : 1.0);
                    scrub->value += static_cast<double>(ev.x - scrub->last_x) * step;
                    scrub->last_x = ev.x;
                    apply_part(s->parts, scrub->value);
                    commit_parts(*s, f, commit, session);
                }
            };
            t.on_change = [weak, f, commit, session, read_part, apply_part](ui::Element& e) {
                const auto s = weak.lock();
                double v = 0;
                if (s == nullptr || !ui::eval_number_expression(e.text(), read_part(s->parts), v)) return;
                apply_part(s->parts, v);
                commit_parts(*s, f, commit, session);
            };
        }
    }
    // the recent colours: a click sets one
    ui::Element& recent = add_child(popup, "VisualElement", "color-recent", "jage-color-picker__recent");
    if (session != nullptr) {
        const std::vector<Rgba> colors = color_state(*session).recent;
        for (std::size_t i = 0; i < colors.size(); ++i) {
            ui::Element& sw = add_child(recent, "VisualElement", "color-recent-" + std::to_string(i), "jage-swatch");
            sw.set_inline_property("background-color", ui::color_text(swatch_color(colors[i])));
            sw.set_picking(true);
            const Rgba c = colors[i];
            sw.on_click = [weak, f, commit, session, c](ui::Element&) {
                const auto s = weak.lock();
                if (s == nullptr || f.read_only) return;
                s->parts = split_color(c);
                commit_parts(*s, f, commit, session);
            };
        }
    }
    if (recent.child_count() == 0) add_child(recent, "Label", "", "jage-dim", "no recent colours");
    show_parts(*st);
}

std::weak_ptr<PickerState> g_open_picker;  // one picker is open at a time

void close_picker(PickerState& st) {
    ui::Element* popup = st.popup;
    st.popup = nullptr;
    if (popup == nullptr) return;
    if (popup->document() != nullptr) popup->document()->release(popup);
    if (ui::Element* parent = popup->parent()) (void)parent->remove(popup);
}

void open_picker(const std::shared_ptr<PickerState>& st, ui::Element& row, const FieldRef& f, const FieldCommit& commit, Session* session) {
    ui::Element* parent = row.parent();
    if (parent == nullptr) return;
    if (const auto other = g_open_picker.lock(); other != nullptr && other != st) close_picker(*other);
    g_open_picker = st;
    std::size_t at = 0;
    while (at < parent->child_count() && parent->child(at) != &row) ++at;
    st->popup = &parent->insert(at + 1, ui::make_element("VisualElement"));
    st->popup->set_name("color-picker");
    st->popup->add_class("jage-color-picker");
    fill_picker(st, f, commit, session);
    if (session != nullptr) hold_handlers(*session, *st->popup);
}
}  // namespace

void paint_color_field(ui::Element& fill, ui::Element& alpha, ui::Element& intensity, const core::json::Value& value, bool hdr) {
    Rgba c;
    if (!rgba_of(value, c)) return;
    const ui::Color shown = swatch_color(c);
    fill.set_inline_property("background-color", ui::color_text(shown));
    alpha.set_inline_property("width", std::to_string(core::saturate_cast<int>(std::round(std::clamp(c.a, 0.0, 1.0) * 100))) + "%");
    const ColorParts p = split_color(c);
    char text[32] = "";
    if (hdr && p.intensity > 0) std::snprintf(text, sizeof text, "Intensity %.2f", p.intensity);
    intensity.set_text(text);
    // dark text on a light colour, light text on a dark one
    const float luma = 0.2126f * shown.r + 0.7152f * shown.g + 0.0722f * shown.b;
    intensity.set_inline_property("color", luma > 0.5f ? "#000000" : "#ffffff");
}

void attach_color_picker(ui::Element& row, ui::Element& swatch, const FieldRef& f, const FieldCommit& commit, Session* session) {
    auto st = std::make_shared<PickerState>();
    Rgba c;
    if (rgba_of(f.value, c)) st->parts = split_color(c);
    st->hdr = f.field == nullptr || hdr_field(*f.field);
    const std::string key = f.component + "/" + f.path;
    swatch.set_picking(true);
    swatch.set_attribute("tooltip", "Open the colour picker");
    ui::Element* row_ptr = &row;
    // the popup lives as long as the row's panel content; the swatch's handler owns the state
    swatch.on_click = [st, row_ptr, f, commit, session, key](ui::Element&) {
        const bool open = st->popup == nullptr;
        if (open) open_picker(st, *row_ptr, f, commit, session);
        else close_picker(*st);
        if (session != nullptr) color_state(*session).open_field = open ? key : std::string();
    };
    if (session != nullptr && color_state(*session).open_field == key) open_picker(st, row, f, commit, session);
}

}  // namespace jage::editor
