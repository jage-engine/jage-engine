#include "key_presets.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/vfx/curves.hpp"

namespace jage::editor {
namespace {
namespace vg = vfx::graph;
using ui::Element;
using ui::Color;
using core::json::Value;
using vfx::CurveKey;
using vfx::ColorKey;
using vfx::ParticleAlphaKey;
enum class Track { Curve, Color, Alpha };

vfx::ParticleGradientKeys gradient_keys(const vg::GradientKeys& g) {
    vfx::ParticleGradientKeys keys;
    keys.color_count = static_cast<std::uint8_t>(std::min<std::size_t>(g.colors.size(), vfx::kGradientKeys));
    keys.alpha_count = static_cast<std::uint8_t>(std::min<std::size_t>(g.alphas.size(), vfx::kGradientKeys));
    std::copy_n(g.colors.begin(), keys.color_count, keys.colors);
    std::copy_n(g.alphas.begin(), keys.alpha_count, keys.alphas);
    keys.stepped = g.stepped;
    return keys;
}

float sample(const std::vector<CurveKey>& keys, float time) {
    return vfx::evaluate_keys(keys.data(), static_cast<std::uint32_t>(keys.size()), time);
}

// The derivative of the Hermite segment keeps both halves of a split on the original curve.
float slope(const CurveKey& a, const CurveKey& b, float t) {
    const float dt = b.time - a.time;
    if (dt <= 0) return 0;
    const float s = (t - a.time) / dt;
    return 6 * s * (1 - s) * (b.value - a.value) / dt +
           (3 * s * s - 4 * s + 1) * a.out_tangent + (3 * s * s - 2 * s) * b.in_tangent;
}

template<class K>
std::pair<std::size_t, float> insertion(const std::vector<K>& keys) {
    if (keys.empty()) return {std::size_t{0}, 0.0f};
    float start = 0, width = 0;
    std::size_t index = 0;
    for (std::size_t i = 0; i <= keys.size(); ++i) {
        const float a = i ? keys[i - 1].time : 0;
        const float b = i == keys.size() ? 1 : keys[i].time;
        if (b - a > width) { start = a; width = b - a; index = i; }
    }
    if (width == 0) return {std::size_t{0}, keys.front().time};
    if (index == 0) return {std::size_t{0}, 0.0f};
    if (index == keys.size()) return {index, 1.0f};
    return {index, start + width / 2};
}

struct Bounds {
    float first = 0, last = 1, low = 0, high = 1;
    float x(float t) const { return (t - first) / (last - first); }
    float y(float v) const { return (high - v) / (high - low); }
};

struct Editor {
    vg::PortValue value;
    KeyCommit save;
    bool module;
    bool linear;
    // Only rows before the first shifted index still address their original keys.
    std::array<std::size_t, 3> valid_rows{value.curve.size(), value.gradient.colors.size(), value.gradient.alphas.size()};
    Bounds bounds;
    struct Drag {
        Track track;
        std::size_t index;
        float time, level, x, y;
    };
    std::optional<Drag> drag;

    Editor(const vg::PortValue& v, KeyCommit commit, bool fixed, bool linear_rgb) : value(v), save(std::move(commit)), module(fixed), linear(linear_rgb) {
        if (v.form != vg::ValueForm::Curve) return;
        for (const auto& k : v.curve) {
            bounds.first = std::min(bounds.first, k.time);
            bounds.last = std::max(bounds.last, k.time);
            bounds.low = std::min(bounds.low, k.value);
            bounds.high = std::max(bounds.high, k.value);
        }
        for (int i = 0; i <= 96; ++i) {
            const float point = sample(v.curve, std::lerp(bounds.first, bounds.last, static_cast<float>(i) / 96));
            bounds.low = std::min(bounds.low, point);
            bounds.high = std::max(bounds.high, point);
        }
    }

    template<class F>
    auto visit(Track track, F fn) {
        if (track == Track::Curve) return fn(value.curve);
        if (track == Track::Color) return fn(value.gradient.colors);
        return fn(value.gradient.alphas);
    }

    Color preview(const schema::Color& c, float alpha) const {
        if (!linear) return Color::rgba(c.r, c.g, c.b, alpha);
        return Color::rgba(assets::linear_to_srgb(c.r), assets::linear_to_srgb(c.g), assets::linear_to_srgb(c.b), alpha);
    }

    std::size_t count(Track track) {
        return visit(track, [](const auto& keys) { return keys.size(); });
    }

    std::size_t limit(Track track) const {
        if (track != Track::Curve) return vfx::kGradientKeys;
        return module ? vfx::kCurveKeys : vg::kMaxCurveKeys;
    }

    bool has_row(Track track, std::size_t i) {
        return i < count(track) && i < valid_rows[static_cast<std::size_t>(track)];
    }

    void cancel_drag() {
        if (!drag) return;
        visit(drag->track, [&](auto& keys) { keys[drag->index].time = drag->time; });
        if (drag->track == Track::Curve) value.curve[drag->index].value = drag->level;
        drag.reset();
    }

    void insert(Track track) {
        if (count(track) >= limit(track)) return;
        cancel_drag();
        const auto [i, t] = visit(track, [](const auto& keys) { return insertion(keys); });
        if (track == Track::Curve) {
            auto& keys = value.curve;
            const float tangent = i && i < keys.size() ? slope(keys[i - 1], keys[i], t) : 0;
            const float v = sample(keys, t);
            if (!std::isfinite(tangent) || !std::isfinite(v)) return;
            keys.insert(keys.begin() + static_cast<std::ptrdiff_t>(i), CurveKey{t, v, tangent, tangent});
        } else if (track == Track::Color) {
            auto& keys = value.gradient.colors;
            auto color = vfx::evaluate_keys(gradient_keys(value.gradient), t);
            color.a = 1;
            keys.insert(keys.begin() + static_cast<std::ptrdiff_t>(i), ColorKey{t, color});
        } else {
            auto& keys = value.gradient.alphas;
            const float alpha = vfx::evaluate_keys(gradient_keys(value.gradient), t).a;
            keys.insert(keys.begin() + static_cast<std::ptrdiff_t>(i), ParticleAlphaKey{t, alpha});
        }
        auto& rows = valid_rows[static_cast<std::size_t>(track)];
        rows = std::min(rows, i);
        save(value);
    }

    void remove(Track track, std::size_t i) {
        if (!has_row(track, i) || (!module && count(track) == 1)) return;
        cancel_drag();
        visit(track, [&](auto& keys) { keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(i)); });
        valid_rows[static_cast<std::size_t>(track)] = i;
        save(value);
    }

    void move(Track track, std::size_t i, float t) {
        if (module || track != Track::Curve) t = std::clamp(t, 0.0f, 1.0f);
        visit(track, [&](auto& keys) {
            if (i) t = std::max(t, keys[i - 1].time);
            if (i + 1 < keys.size()) t = std::min(t, keys[i + 1].time);
            keys[i].time = t;
        });
    }

    template<class F>
    void handles(F draw) const {
        for (std::size_t i = 0; i < value.curve.size(); ++i)
            draw(Track::Curve, i, value.curve[i].time, value.curve[i].value);
        for (std::size_t i = 0; i < value.gradient.colors.size(); ++i)
            draw(Track::Color, i, value.gradient.colors[i].time, 0.0f);
        for (std::size_t i = 0; i < value.gradient.alphas.size(); ++i)
            draw(Track::Alpha, i, value.gradient.alphas[i].time, 1.0f);
    }

    static ui::Rect area(const Element& el) {
        auto r = el.box().world;
        return {r.x + 8, r.y + 9, std::max(1.0f, r.width - 16), std::max(1.0f, r.height - 18)};
    }

    void pointer(Element& el, const ui::PointerEventRef& ev) {
        const auto r = area(el);
        if (ev.kind == "down") {
            cancel_drag();
            float best = 100;
            handles([&](Track track, std::size_t i, float t, float v) {
                const float dx = ev.x - r.x - bounds.x(t) * r.width, dy = ev.y - r.y - bounds.y(v) * r.height;
                if (dx * dx + dy * dy <= best) { best = dx * dx + dy * dy; drag = Drag{track, i, t, v, ev.x, ev.y}; }
            });
        } else if (ev.kind == "cancel") {
            cancel_drag();
        } else if (drag && (ev.kind == "move" || ev.kind == "up")) {
            const auto [track, index, time, level, down_x, down_y] = *drag;
            const auto x = std::clamp(bounds.x(time) + (ev.x - down_x) / r.width, 0.0f, 1.0f);
            const auto y = std::clamp(bounds.y(level) + (ev.y - down_y) / r.height, 0.0f, 1.0f);
            move(track, index, ev.x == down_x ? time : std::lerp(bounds.first, bounds.last, x));
            if (track == Track::Curve) value.curve[index].value = ev.y == down_y ? level : std::lerp(bounds.high, bounds.low, y);
            if (ev.kind == "up") {
                drag.reset();
                bool changed = track == Track::Curve && value.curve[index].value != level;
                visit(track, [&](auto& keys) { changed |= keys[index].time != time; });
                if (changed) save(value);
            }
        }
        el.mark_paint_dirty();
    }

    void paint(const Element& el, ui::DrawList& out) const {
        const auto r = area(el);
        out.push_clip(el.box().world);
        const auto mint = Color::rgba(0.36f, 0.9f, 0.7f);
        if (value.form == vg::ValueForm::Curve) {
            const auto grid = Color::rgba(1, 1, 1, 0.11f);
            for (int i = 0; i <= 4; ++i) {
                const float t = static_cast<float>(i) / 4;
                const float x = r.x + t * r.width, y = r.y + t * r.height;
                out.line(x, r.y, x, r.y + r.height, 1, grid);
                out.line(r.x, y, r.x + r.width, y, 1, grid);
            }
            std::array<float, 194> line{};
            for (std::size_t i = 0; i <= 96; ++i) {
                const float t = static_cast<float>(i) / 96;
                line[2 * i] = r.x + t * r.width;
                line[2 * i + 1] = r.y + bounds.y(sample(value.curve, std::lerp(bounds.first, bounds.last, t))) * r.height;
            }
            out.polyline(line, 2, mint);
        } else {
            const auto keys = gradient_keys(value.gradient);
            for (int row = 0; row < 6; ++row) for (int col = 0; col < 20; ++col) {
                const float gray = (row + col) % 2 == 0 ? 0.26f : 0.42f;
                out.rect({r.x + static_cast<float>(col) * r.width / 20, r.y + static_cast<float>(row) * r.height / 6,
                          r.width / 20 + 0.5f, r.height / 6 + 0.5f}, Color::rgba(gray, gray, gray));
            }
            const float pixels = std::ceil(r.width);
            for (float i = 0; i < pixels; ++i) {
                const auto c = vfx::evaluate_keys(keys, i / std::max(1.0f, pixels - 1));
                out.rect({r.x + i, r.y, 1, r.height}, preview(c, c.a));
            }
        }
        if (!save) { out.pop_clip(); return; }
        handles([&](Track track, std::size_t i, float t, float v) {
            const float x = r.x + bounds.x(t) * r.width, y = r.y + bounds.y(v) * r.height;
            Color fill = mint;
            if (track == Track::Color) {
                const auto c = value.gradient.colors[i].color;
                fill = preview(c, 1);
            } else if (track == Track::Alpha) {
                const float a = value.gradient.alphas[i].alpha;
                fill = Color::rgba(a, a, a);
            }
            const bool active = drag && track == drag->track && i == drag->index;
            const auto ring = active ? mint : Color::rgba(0.92f, 0.94f, 0.98f);
            const float radii[] = {5, 5, 5, 5};
            out.rect({x - 6, y - 6, 12, 12}, Color::rgba(0.06f, 0.08f, 0.1f), radii);
            out.rect({x - 5, y - 5, 10, 10}, ring, radii);
            out.rect({x - 3, y - 3, 6, 6}, fill, radii);
        });
        out.pop_clip();
    }
};

void track_controls(Element& parent, const std::string& id, const std::shared_ptr<Editor>& editor, Track track) {
    const bool curve = track == Track::Curve, alpha = track == Track::Alpha;
    const auto count = editor->count(track);
    auto& bar = add_child(parent, "VisualElement", "", "jage-keys-row");
    auto& add = add_child(bar, "Button", id + "-add", "jage-grow", curve ? "+ Key" : alpha ? "+ Alpha" : "+ Color");
    add.set_enabled(count < editor->limit(track));
    add.on_click = [editor, track](Element&) { editor->insert(track); };
    if (track == Track::Color) {
        add_child(bar, "Label", "", "jage-dim", editor->linear ? "Linear RGB" : "sRGB");
        add_child(bar, "Label", "", "jage-dim", "Step");
        auto& step = add_child(bar, "Toggle", id + "-step", "");
        step.set_checked(editor->value.gradient.stepped);
        step.on_change = [editor](Element& el) {
            editor->cancel_drag();
            editor->value.gradient.stepped = el.checked();
            editor->save(editor->value);
        };
    }
    if (count == 0) return;
    auto& legend = add_child(parent, "VisualElement", "", "jage-keys-row");
    const auto labels = curve ? std::array{"Time", "Value", "In", "Out"} :
                        alpha ? std::array{"Time", "Alpha", "", ""} : std::array{"Time", "R", "G", "B"};
    const std::size_t columns = alpha ? 2 : 4;
    for (std::size_t c = 0; c < columns; ++c) add_child(legend, "Label", "", "jage-keys-cell jage-dim", labels[c]);
    add_child(legend, "VisualElement", "", "jage-keys-remove");
    for (std::size_t i = 0; i < count; ++i) {
        auto& row = add_child(parent, "VisualElement", "", "jage-keys-row");
        const auto key = id + "-" + std::to_string(i);
        std::array<float, 4> values{};
        if (curve) {
            const auto& k = editor->value.curve[i];
            values = {k.time, k.value, k.in_tangent, k.out_tangent};
        } else if (alpha) {
            const auto& k = editor->value.gradient.alphas[i];
            values = {k.time, k.alpha, 0, 0};
        } else {
            const auto& k = editor->value.gradient.colors[i];
            values = {k.time, k.color.r, k.color.g, k.color.b};
        }
        for (std::size_t c = 0; c < columns; ++c) {
            auto& field = add_child(row, "TextField", key + "-" + labels[c], "jage-keys-cell", core::json::shortest_number(values[c]));
            field.set_attribute("is-delayed", "true");
            field.set_attribute("tooltip", labels[c]);
            field.on_change = [editor, track, i, c, old = values[c]](Element& el) {
                if (!editor->has_row(track, i)) return;
                double number = 0;
                if (!ui::eval_number_expression(el.text(), static_cast<double>(old), number) || !std::isfinite(number) ||
                    std::fabs(number) > static_cast<double>(std::numeric_limits<float>::max())) {
                    el.set_text(core::json::shortest_number(old));
                    return;
                }
                const auto v = static_cast<float>(number);
                if (v == old) return;
                editor->cancel_drag();
                if (c == 0) editor->move(track, i, v);
                else if (track == Track::Curve) {
                    auto& k = editor->value.curve[i];
                    if (c == 1) k.value = v;
                    else if (c == 2) k.in_tangent = v;
                    else k.out_tangent = v;
                } else if (track == Track::Alpha) editor->value.gradient.alphas[i].alpha = std::clamp(v, 0.0f, 1.0f);
                else {
                    auto& color = editor->value.gradient.colors[i].color;
                    if (c == 1) color.r = v;
                    else if (c == 2) color.g = v;
                    else color.b = v;
                }
                editor->save(editor->value);
            };
        }
        auto& remove = add_child(row, "Button", key + "-remove", "jage-keys-remove", "-");
        remove.set_attribute("tooltip", "Remove key");
        remove.set_enabled(count > 1 || editor->module);
        remove.on_click = [editor, i, track](Element&) { editor->remove(track, i); };
    }
}

template<class T>
bool read(const schema::Type& type, const Value& value, T& out) {
    if (type.size != sizeof(T) || !type.trivial) return false;
    std::vector<schema::Issue> issues;
    return schema::from_json(type, value, &out, issues);
}
}  // namespace

void build_key_preview(Element& parent, const std::string& id, const vg::PortValue& value, bool linear) {
    auto& plot = add_child(parent, "VisualElement", id, "jage-keys-preview");
    plot.set_picking(false);
    plot.on_paint = [preview = Editor(value, {}, false, linear)](Element& el, ui::DrawList& out, const ui::Rect&) {
        preview.paint(el, out);
    };
}

void build_key_editor(Element& parent, const std::string& id, const vg::PortValue& value, bool module, KeyCommit commit,
                      Session* session, Value target) {
    if (session && session->has_project()) commit = build_key_library(*session, parent, id, value, module, target, std::move(commit));
    auto editor = std::make_shared<Editor>(value, std::move(commit), module, linear_gradient(module, target));
    auto& plot = add_child(parent, "VisualElement", id + "-plot", "jage-keys-plot");
    const bool curve = value.form == vg::ValueForm::Curve;
    plot.set_attribute("tooltip", curve ? "Drag a key to edit time and value" : "Drag alpha keys above and color keys below");
    plot.on_paint = [editor](Element& el, ui::DrawList& out, const ui::Rect&) { editor->paint(el, out); };
    plot.on_pointer = [editor](Element& el, const ui::PointerEventRef& ev) { editor->pointer(el, ev); };
    track_controls(parent, id, editor, curve ? Track::Curve : Track::Color);
    if (!curve) track_controls(parent, id + "-alpha", editor, Track::Alpha);
}

bool build_key_field(Element& parent, const schema::Type& type, const FieldRef& f, const FieldCommit& commit,
                     Session* session, const std::string& entity) {
    const auto target = [&](bool lower) {
        if (!session || !session->active() || entity.empty() || f.mixed || f.read_only) return Value{};
        return Value(core::json::Object{{"scene", Value(session->active()->name)}, {"id", Value(entity)},
            {"component", Value(f.component)}, {"field", Value(f.path)}, {"lower", Value(lower)}});
    };
    const auto child = [&](std::string_view name) {
        for (const auto& field : type.fields) {
            if (field.name != name) continue;
            FieldRef sub = f;
            sub.field = &field;
            if (field.kind == schema::Kind::Color) sub.label = readable_label(field.name) + " (sRGB)";
            sub.path += "." + std::string(name);
            const auto* v = f.value.find(name);
            if (v) sub.value = *v;
            else {
                const auto defaults = schema::to_json(type, type.defaults);
                if (const auto* item = defaults.find(name)) sub.value = *item;
                else return;
            }
            if (const auto* widget = widget_for(field.kind)) (*widget)(parent, sub, commit);
        }
    };
    const auto id = "keys-" + f.path;
    if (type.widget == schema::WidgetKind::Curve) {
        vfx::ParticleCurve c;
        if (!read(type, f.value, c)) return false;
        child("mode");
        using Mode = vfx::ParticleCurveMode;
        if (c.mode == Mode::Constant || c.mode == Mode::TwoConstants) {
            child("constant");
            if (c.mode == Mode::TwoConstants) child("constant_min");
            return true;
        }
        child("multiplier");
        for (bool lower : {false, true}) {
            if (lower && c.mode != Mode::TwoCurves) break;
            if (c.mode == Mode::TwoCurves) add_child(parent, "Label", "", "jage-dim", lower ? "Lower" : "Upper");
            vg::PortValue port;
            port.form = vg::ValueForm::Curve;
            const auto* keys = lower ? c.keys_min : c.keys;
            port.curve.assign(keys, keys + std::min<std::uint32_t>(lower ? c.count_min : c.count, vfx::kCurveKeys));
            build_key_editor(parent, id + (lower ? "-min" : ""), port, true,
                [c, lower, &type, f, commit](const vg::PortValue& edited) mutable {
                    auto& count = lower ? c.count_min : c.count;
                    count = static_cast<std::uint8_t>(std::min<std::size_t>(edited.curve.size(), vfx::kCurveKeys));
                    std::copy_n(edited.curve.begin(), count, lower ? c.keys_min : c.keys);
                    commit(f, schema::to_json(type, &c), false);
                }, session, target(lower));
        }
        return true;
    }
    if (type.widget == schema::WidgetKind::Gradient) {
        vfx::ParticleGradient g;
        if (!read(type, f.value, g)) return false;
        child("mode");
        using Mode = vfx::ParticleGradientMode;
        if (g.mode == Mode::Color || g.mode == Mode::TwoColors) {
            child("color");
            if (g.mode == Mode::TwoColors) child("color_min");
            return true;
        }
        for (bool lower : {false, true}) {
            if (lower && g.mode != Mode::TwoGradients) break;
            if (g.mode == Mode::TwoGradients) add_child(parent, "Label", "", "jage-dim", lower ? "Lower" : "Upper");
            vg::PortValue port;
            port.form = vg::ValueForm::Gradient;
            const auto& keys = lower ? g.gradient_min : g.gradient;
            port.gradient.stepped = keys.stepped;
            port.gradient.colors.assign(keys.colors, keys.colors + std::min<std::uint32_t>(keys.color_count, vfx::kGradientKeys));
            port.gradient.alphas.assign(keys.alphas, keys.alphas + std::min<std::uint32_t>(keys.alpha_count, vfx::kGradientKeys));
            build_key_editor(parent, id + (lower ? "-min" : ""), port, true,
                [g, lower, &type, f, commit](const vg::PortValue& edited) mutable {
                    (lower ? g.gradient_min : g.gradient) = gradient_keys(edited.gradient);
                    commit(f, schema::to_json(type, &g), false);
                }, session, target(lower));
        }
        return true;
    }
    return false;
}

}  // namespace jage::editor
