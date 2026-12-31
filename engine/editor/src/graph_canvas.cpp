#include "jage/editor/graph_canvas.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor::graph {
namespace {
struct Placed {
    ui::Element* box;
    float x, y, width, height;
    std::string id{};

    void place(float dx, float dy) const {
        char style[224];
        const double left = static_cast<double>(x + dx), top = static_cast<double>(y + dy);
        if (height > 0) std::snprintf(style, sizeof style, "left: %.0fpx; top: %.0fpx; width: %.0fpx; height: %.0fpx;",
                                      left, top, static_cast<double>(width), static_cast<double>(height));
        else std::snprintf(style, sizeof style, "left: %.0fpx; top: %.0fpx; width: %.0fpx;", left, top, static_cast<double>(width));
        box->set_inline_style(style);
    }
};

void pan_canvas(ui::Element& canvas, float x, float y) {
    auto& box = canvas.box();
    const float scroll_x = -std::round(x), scroll_y = -std::round(y);
    const float dx = box.scroll_x - scroll_x, dy = box.scroll_y - scroll_y;
    if (dx == 0 && dy == 0) return;
    box.scroll_x = scroll_x;
    box.scroll_y = scroll_y;
    // Keep painting and picking in sync until layout resolves the scroll offset again.
    for (const auto& child : canvas.children()) child->visit([&](ui::Element& e) {
        e.box().world.x += dx;
        e.box().world.y += dy;
    });
    canvas.mark_paint_dirty();
}

struct Pin {
    Socket socket;
    bool output;
    ui::Element* label;
    ui::Element* card;
    ui::Color color;
    bool issue;
    bool wired = false;
};
struct Card {
    std::string id, parent;
    ui::Element* box;
    ui::Element* title;
    ui::Element* fold;
    bool collapsed;
    std::vector<Pin> pins;
};
struct Wire { const Pin* start; const Pin* end; bool issue; };
struct Anchor { float x, y; };
constexpr float kStem = 16;

ui::Color port_color(const Port& p) {
    if (!p.issue.empty()) return ui::Color::rgba(1, 0.65f, 0.18f);
    if (p.flow) return ui::Color::rgba(0.55f, 0.74f, 1);
    const auto& t = p.value_type;
    if (t == "bool") return ui::Color::rgba(1, 0.48f, 0.54f);
    if (t == "float" || t == "int" || t == "uint") return ui::Color::rgba(0.36f, 0.9f, 0.7f);
    if (t == "color" || t == "gradient") return ui::Color::rgba(1, 0.71f, 0.34f);
    if (t.starts_with("vector") || t.starts_with("float") || t == "direction" || t == "position")
        return ui::Color::rgba(0.32f, 0.82f, 1);
    return ui::Color::rgba(0.79f, 0.63f, 1);
}

Anchor anchor(const ui::Rect& r, bool output) {
    return {r.x + (output ? r.width - 8 : 8), r.y + r.height / 2};
}

void draw_pin(ui::DrawList& out, const ui::Rect& r, bool flow, bool output, ui::Color color, bool linked, bool wired, bool armed) {
    const auto [x, y] = anchor(r, output);
    if (out.clips_out({x - kStem, y - 7, 2 * kStem, 14})) return;
    const auto shape = [&](float size, ui::Color fill) {
        if (flow) {
            const float diamond[] = {x, y - size, x + size, y, x, y + size, x - size, y};
            out.polygon(diamond, fill);
        } else {
            const float radii[] = {size, size, size, size};
            out.rect({x - size, y - size, 2 * size, 2 * size}, fill, radii);
        }
    };
    if (wired || armed) out.line(x, y, x + (output ? kStem : -kStem), y, 2, color);
    const auto dark = ui::Color::rgba(0.08f, 0.1f, 0.13f);
    const float radius = flow ? 5.5f : 4.5f;
    shape(radius + 1, armed ? ui::Color::rgba(1, 1, 1) : dark);
    shape(radius, color);
    if (!linked && !armed) shape(radius - 1.75f, dark);
}

bool wire_clipped(const ui::DrawList& out, Anchor a, Anchor b, float bend) {
    const float top = std::min({a.y, b.y, bend}), bottom = std::max({a.y, b.y, bend});
    return out.clips_out({std::min(a.x, b.x) - 2, top - 2, std::fabs(b.x - a.x) + 4, bottom - top + 4});
}

void flow_wire(ui::DrawList& out, Anchor a, Anchor b, ui::Color color, bool preview = false) {
    a.x += kStem;
    if (!preview) b.x -= kStem;
    const float top = b.x < a.x ? std::min(a.y, b.y) - 48 : a.y;
    if (wire_clipped(out, a, b, top)) return;
    if (b.x >= a.x && a.y == b.y) {
        out.line(a.x, a.y, b.x, b.y, 2, color);
    } else if (b.x >= a.x) {
        const float mid = (a.x + b.x) / 2;
        const float points[] = {a.x, a.y, mid, a.y, mid, b.y, b.x, b.y};
        out.polyline(points, 2, color);
    } else {
        const float points[] = {a.x, a.y, a.x, top, b.x, top, b.x, b.y};
        out.polyline(points, 2, color);
    }
}

void draw_fold(ui::Element& el, ui::DrawList& out, bool collapsed) {
    const auto r = el.box().world;
    const float x = r.x + r.width / 2, y = r.y + r.height / 2;
    const float down[] = {x - 4, y - 2, x, y + 2, x + 4, y - 2};
    const float right[] = {x - 2, y - 4, x + 2, y, x - 2, y + 4};
    const auto ink = ui::Color::rgba(0.8f, 0.84f, 0.88f);
    if (collapsed) out.polyline(right, 1.5f, ink);
    else out.polyline(down, 1.5f, ink);
}

float return_lane(const ui::Rect& source, const ui::Rect& target) {
    const float bottom_a = source.y + source.height, bottom_b = target.y + target.height;
    const float upper_bottom = std::min(bottom_a, bottom_b), lower_top = std::max(source.y, target.y);
    if (upper_bottom < lower_top) return upper_bottom + std::min(kStem, (lower_top - upper_bottom) / 2);
    return std::max(bottom_a, bottom_b) + kStem;
}

void data_wire(ui::DrawList& out, Anchor a, Anchor b, ui::Color color, const ui::Rect& source, const ui::Rect* target = nullptr) {
    a.x += kStem;
    if (target) b.x -= kStem;
    const auto stroke = [&](std::span<const float> points) {
        out.polyline(points, 4, ui::Color::rgba(0.06f, 0.08f, 0.1f, 0.8f));
        out.polyline(points, 2, color);
    };
    if (b.x < a.x) {
        const float right = source.x + source.width;
        if (target && right < target->x) {
            // Facing sockets with less than two stems of space share the gap.
            const float mid = (right + target->x) / 2;
            a.x = std::min(a.x, mid);
            b.x = std::max(b.x, mid);
        } else {
            const float y = return_lane(source, target ? *target : ui::Rect{b.x, b.y, 0, 0});
            if (wire_clipped(out, a, b, y)) return;
            const float points[] = {a.x, a.y, a.x, y, b.x, y, b.x, b.y};
            stroke(points);
            return;
        }
    }
    if (wire_clipped(out, a, b, a.y)) return;
    if (a.y == b.y || a.x == b.x) {
        const float points[] = {a.x, a.y, b.x, b.y};
        stroke(points);
        return;
    }
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float reach = std::min(dx * 0.5f, 240.0f);
    // Twelve segments keep the short cubic within a quarter pixel on each axis.
    const std::size_t steps = dx <= 96 && std::fabs(dy) <= 48 ? 12 : 24;
    std::array<float, 50> points;
    for (std::size_t i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps), u = 1 - t;
        const float blend = t * t * (3 - 2 * t);
        points[2 * i] = a.x + dx * blend + 3 * t * u * (u - t) * reach;
        points[2 * i + 1] = a.y + dy * blend;
    }
    stroke(std::span(points).first(2 * (steps + 1)));
}
}  // namespace

struct Canvas::Layout {
    Actions actions;
    std::vector<Placed> placed;
    std::vector<Card> cards;
    std::vector<Wire> wires;
};

bool Node::can_fold() const {
    return std::any_of(ports.begin(), ports.end(), [](const Port& p) { return p.flow; }) &&
           (!blocks.empty() || !note.empty() || std::any_of(ports.begin(), ports.end(), [](const Port& p) { return !p.flow; }));
}

void Canvas::reset() { *this = Canvas{}; }

void Canvas::build(ui::Element& canvas, const Document& doc, const std::string& prefix, Actions actions) {
    JAGE_PROFILE_ZONE("editor.graph.build", "editor");
    auto layout = std::make_shared<Layout>();
    layout->actions = std::move(actions);
    std::size_t count = doc.nodes.size();
    for (const auto& node : doc.nodes) count += node.blocks.size();
    layout->cards.reserve(count);
    if (layout->actions.move_nodes) {
        std::set<std::string> live;
        for (const auto& n : doc.nodes) {
            live.insert(n.id);
            for (const auto& block : n.blocks) live.insert(block.id);
        }
        std::erase_if(selection, [&](const auto& id) { return !live.contains(id); });
        if (!live.contains(selected)) selected = selection.empty() ? "" : selection.back();
    }
    std::map<std::pair<Socket, bool>, Pin*> labels;
    for (const Annotation& a : doc.annotations) {
        auto& box = add_child(canvas, "Label", "", a.note ? "jage-graph-note" : "jage-graph-group", a.text);
        layout->placed.push_back({&box, a.x, a.y, a.width, a.height});
    }
    const auto card = [&](ui::Element& parent, const Node& n, const std::string& owner) {
        std::string cls = owner.empty() ? "jage-graph-node" : "jage-graph-block";
        if (n.id == selected || std::find(selection.begin(), selection.end(), n.id) != selection.end()) cls += " jage-graph-node--selected";
        auto& box = add_child(parent, "VisualElement", prefix + "node-" + n.id, cls);
        const bool flow = std::any_of(n.ports.begin(), n.ports.end(), [](const Port& p) { return p.flow; });
        const bool foldable = owner.empty() && layout->actions.fold && n.can_fold();
        const bool collapsed = foldable && doc.folded.contains(n.id);
        auto& bar = flow ? add_child(box, "VisualElement", prefix + "header-" + n.id, "jage-graph-header") : box;
        auto& inputs = flow ? add_child(bar, "VisualElement", "", "jage-graph-flow-side") : box;
        ui::Element* fold = nullptr;
        if (foldable) {
            fold = &add_child(bar, "VisualElement", prefix + "fold-" + n.id, "jage-graph-fold");
            fold->set_attribute("tooltip", collapsed ? "Expand node" : "Collapse node");
            fold->on_paint = [collapsed](ui::Element& el, ui::DrawList& out, const ui::Rect&) {
                draw_fold(el, out, collapsed);
            };
        }
        auto& head = add_child(bar, "Label", prefix + "head-" + n.id, "jage-graph-node__title", n.title);
        if (!n.title_class.empty()) head.add_class(n.title_class);
        if (flow) head.set_attribute("tooltip", n.title);
        auto& outputs = flow ? add_child(bar, "VisualElement", "", "jage-graph-flow-side") : box;
        layout->cards.push_back({n.id, owner, &box, &head, fold, collapsed, {}});
        Card& c = layout->cards.back();
        c.pins.reserve(n.ports.size());  // Wires keep pointers to these pins.
        if (!collapsed && !n.note.empty()) add_child(box, "Label", prefix + "note-" + n.id, "jage-hint", n.note);
        if (!n.issue.empty()) add_child(box, "Label", "", "jage-console--warning", n.issue);
        for (const Port& p : n.ports) {
            if (collapsed && !p.flow) continue;
            const Socket socket{n.id, p.id, p.flow, p.field, p.key};
            const std::string key = (p.flow ? (p.output ? "flow-out-" : "flow-in-") : "port-");
            std::string name = prefix + key + n.id + "-" + (p.key.empty() ? std::to_string(p.id) : p.key);
            if (p.field >= 0) name += "-field-" + std::to_string(p.field);
            if (!p.flow && labels.contains({socket, !p.output})) name += p.output ? "-out" : "-in";
            auto& host = p.flow ? (p.output ? outputs : inputs) : box;
            auto& row = add_child(host, "VisualElement", name, p.flow ? "jage-graph-flow-slot" : "jage-graph-socket");
            std::string port_class = "jage-graph-port";
            if (p.flow) port_class += p.output ? " jage-graph-flow-out" : " jage-graph-flow-in";
            else if (p.output) port_class += " jage-graph-port--out";
            if (p.field >= 0) port_class += p.output ? " jage-graph-field-out" : " jage-graph-field-in";
            auto& label = add_child(row, "Label", "", port_class, p.label);
            if (!p.issue.empty()) label.add_class("jage-console--warning");
            const auto& tip = p.issue.empty() ? p.label : p.issue;
            row.set_attribute("tooltip", tip);
            label.set_attribute("tooltip", tip);
            c.pins.push_back({socket, p.output, &row, owner.empty() ? &box : &parent, port_color(p), !p.issue.empty()});
            labels.emplace(std::make_pair(socket, p.output), &c.pins.back());
        }
        if (!collapsed && n.preview) n.preview(box);
        return std::pair{&box, collapsed};
    };
    for (const Node& n : doc.nodes) {
        const auto [box, collapsed] = card(canvas, n, {});
        const auto dropped = carried.find(n.id);
        const std::pair<float, float> at = dropped != carried.end() ? dropped->second : std::pair(n.x, n.y);
        layout->placed.push_back({box, at.first, at.second, n.width, collapsed ? 0 : n.height, n.id});
        if (!collapsed) for (const Node& block : n.blocks) card(*box, block, n.id);
    }
    if (armed_ && !labels.contains({*armed_, true})) { armed_.reset(); wiring_ = false; }
    layout->wires.reserve(doc.edges.size());
    for (const Edge& edge : doc.edges) {
        const auto a = labels.find({edge.from, true}), b = labels.find({edge.to, false});
        if (edge.from.flow != edge.to.flow) continue;
        if (a != labels.end()) a->second->label->add_class("jage-graph-linked");
        if (b != labels.end()) b->second->label->add_class("jage-graph-linked");
        if (a == labels.end() || b == labels.end()) continue;
        a->second->wired = b->second->wired = true;
        layout->wires.push_back({a->second, b->second, a->second->issue || b->second->issue});
    }
    for (const Card& c : layout->cards) for (const Pin& pin : c.pins) {
        const bool linked = pin.label->has_class("jage-graph-linked");
        pin.label->on_paint = [this, socket = pin.socket, output = pin.output, color = pin.color, linked, wired = pin.wired]
            (ui::Element& row, ui::DrawList& out, const ui::Rect&) {
            draw_pin(out, row.box().world, socket.flow, output, color, linked, wired, output && armed_ == socket);
        };
    }
    for (const Placed& box : layout->placed) box.place(0, 0);
    pan_canvas(canvas, pan_x, pan_y);
    canvas.on_paint = [this, layout](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint(*layout, e, out); };
    canvas.set_takes_wheel(true);
    canvas.set_focusable(true);
    canvas.on_pointer = [this, layout](ui::Element& e, const ui::PointerEventRef& ev) { pointer(*layout, e, ev); };
    canvas.on_key = [this, layout](ui::Element& e, ui::KeyboardEvent& ev) { handle_key(*layout, e, ev); };
}

void Canvas::paint(const Layout& layout, const ui::Element& canvas, ui::DrawList& out) const {
    JAGE_PROFILE_ZONE("editor.graph.paint", "editor");
    const auto r = canvas.box().world;
    out.push_clip(r);
    const auto grid = ui::Color::rgba(1, 1, 1, 0.04f);
    constexpr float step = 32;
    for (float x = std::fmod(-canvas.box().scroll_x, step); x < r.width; x += step) out.line(r.x + x, r.y, r.x + x, r.y + r.height, 1, grid);
    for (float y = std::fmod(-canvas.box().scroll_y, step); y < r.height; y += step) out.line(r.x, r.y + y, r.x + r.width, r.y + y, 1, grid);
    for (const Wire& w : layout.wires) {
        const auto wire = w.issue ? ui::Color::rgba(1.0f, 0.68f, 0.24f) : w.start->color;
        const auto a = w.start->label->box().world, b = w.end->label->box().world;
        if (a.width <= 0 || b.width <= 0) continue;
        if (w.start->socket.flow) flow_wire(out, anchor(a, true), anchor(b, false), wire);
        else data_wire(out, anchor(a, true), anchor(b, false), wire, w.start->card->box().world, &w.end->card->box().world);
    }
    if (wiring_ && moved_ && armed_) {
        for (const Card& c : layout.cards) {
            if (c.id != armed_->node) continue;
            for (const Pin& pin : c.pins) if (pin.output && pin.socket == *armed_) {
                const auto start = anchor(pin.label->box().world, true);
                if (pin.socket.flow) flow_wire(out, start, {wire_x_, wire_y_}, pin.color, true);
                else data_wire(out, start, {wire_x_, wire_y_}, pin.color, pin.card->box().world);
                break;
            }
            break;
        }
    }
    out.pop_clip();
}

void Canvas::handle_key(const Layout& layout, ui::Element& canvas, ui::KeyboardEvent& ev) {
    using ui::Key;
    if (!ev.down || ev.prevented || ev.alt || (ev.shift && ev.key != Key::Z)) return;
    if (canvas.document() && canvas.document()->focused() != &canvas) return;
    const auto& actions = layout.actions;
    const bool command = ev.ctrl || ev.super;
    const auto invoke = [&](const std::function<void()>& action) {
        // A missing or disabled graph action must not fall through to the scene.
        ev.prevented = true;
        if (!ev.repeat && !dragging() && action) action();
    };
    if (command) {
        switch (ev.key) {
            case Key::C: invoke(actions.copy); break;
            case Key::V: invoke(actions.paste); break;
            case Key::D: invoke(actions.duplicate); break;
            case Key::Z: invoke(ev.shift ? actions.redo : actions.undo); break;
#ifdef __APPLE__
            case Key::Backspace: invoke(actions.remove); break;
#endif
            case Key::A:
                ev.prevented = true;
                if (ev.repeat || dragging() || !actions.move_nodes) return;
                selection.clear();
                for (const Card& card : layout.cards) selection.push_back(card.id);
                selected = selection.empty() ? "" : selection.front();
                if (actions.changed) actions.changed();
                break;
            default: break;
        }
    } else if (ev.key == Key::Delete || ev.key == Key::Backspace) {
        invoke(actions.remove);
    } else if (ev.key == Key::Escape) {
        ev.prevented = true;
        if (ev.repeat) return;
        if (dragging() || armed_) pointer(layout, canvas, {"cancel"});
        else {
            selected.clear();
            selection.clear();
            if (actions.changed) actions.changed();
        }
    }
}

void Canvas::pointer(const Layout& layout, ui::Element& canvas, const ui::PointerEventRef& ev) {
    const auto& actions = layout.actions;
    const auto changed = [&] { if (actions.changed) actions.changed(); };
    if (ev.kind == "wheel" && !dragging()) {
        pan_x -= ev.wheel_x;
        pan_y -= ev.wheel_y;
        pan_canvas(canvas, pan_x, pan_y);
        return;
    }
    if (ev.kind == "down") {
        if (ev.button != static_cast<int>(ui::PointerButton::Left)) return;
        if (auto* doc = canvas.document()) {
            doc->focus(&canvas);
            if (doc->focused() != &canvas) return;
        }
        wiring_ = false;
        down_x_ = ev.x;
        down_y_ = ev.y;
        moved_ = panning_ = false;
        drag_.clear();
        parent_.clear();
        for (auto it = layout.cards.rbegin(); it != layout.cards.rend(); ++it) {
            if (!it->box->box().world.contains(ev.x, ev.y)) continue;
            if (it->fold && it->fold->box().world.contains(ev.x, ev.y)) {
                armed_.reset();
                actions.fold(it->id, !it->collapsed);
                changed();
                return;
            }
            for (const Pin& pin : it->pins) {
                if (!pin.label->box().world.contains(ev.x, ev.y)) continue;
                if (pin.output) {
                    armed_ = pin.socket;
                    wiring_ = true;
                    canvas.mark_paint_dirty();
                    return;
                }
                if (armed_) {
                    const Socket source = *armed_;
                    armed_.reset();
                    if (source.flow == pin.socket.flow && actions.connect) actions.connect(source, pin.socket);
                    changed();
                    return;
                }
            }
            if (actions.move_nodes) {
                auto pos = std::find(selection.begin(), selection.end(), it->id);
                if (ev.shift || ev.ctrl) {
                    if (pos == selection.end()) selection.push_back(it->id);
                    else selection.erase(pos);
                    selected = selection.empty() ? "" : selection.back();
                    changed();
                    return;
                }
                if (pos == selection.end()) selection = {it->id};
            }
            selected = it->id;
            if (it->title->box().world.contains(ev.x, ev.y)) {
                drag_ = it->id;
                parent_ = it->parent;
            }
            changed();
            return;
        }
        armed_.reset();
        panning_ = true;
        origin_x_ = pan_x;
        origin_y_ = pan_y;
        return;
    }
    if (ev.kind == "cancel" && armed_) {
        armed_.reset();
        canvas.mark_paint_dirty();
    }
    if (!dragging()) return;
    const float dx = ev.x - down_x_, dy = ev.y - down_y_;
    if (wiring_) {
        if (ev.kind == "cancel") {
            wiring_ = false;
            return;
        }
        if (ev.kind != "move" && ev.kind != "up") return;
        wire_x_ = ev.x;
        wire_y_ = ev.y;
        moved_ = moved_ || std::fabs(dx) + std::fabs(dy) > 3;
        canvas.mark_paint_dirty();
        if (ev.kind != "up") return;
        wiring_ = false;
        if (!moved_ || !armed_) return;
        const Socket source = *armed_;
        armed_.reset();
        for (auto it = layout.cards.rbegin(); it != layout.cards.rend(); ++it) {
            if (!it->box->box().world.contains(ev.x, ev.y)) continue;
            for (const Pin& pin : it->pins) {
                if (pin.output || pin.socket.flow != source.flow || !pin.label->box().world.contains(ev.x, ev.y)) continue;
                if (actions.connect) actions.connect(source, pin.socket);
                changed();
                return;
            }
            break;
        }
        return;
    }
    if (ev.kind == "cancel") {
        if (panning_) {
            pan_x = origin_x_;
            pan_y = origin_y_;
            pan_canvas(canvas, pan_x, pan_y);
        } else {
            for (const Placed& box : layout.placed) box.place(0, 0);
            canvas.mark_layout_dirty();
        }
        panning_ = false;
        drag_.clear();
        changed();
        return;
    }
    if (ev.kind != "move" && ev.kind != "up") return;
    if (std::fabs(dx) + std::fabs(dy) > 2) moved_ = true;
    if (panning_) {
        if (moved_) {
            pan_x = origin_x_ + dx;
            pan_y = origin_y_ + dy;
            pan_canvas(canvas, pan_x, pan_y);
        }
        if (ev.kind == "up") {
            panning_ = false;
            if (!moved_) { selected.clear(); selection.clear(); armed_.reset(); changed(); }
        }
        return;
    }
    if (moved_ && parent_.empty()) {
        if (actions.move_nodes && selection.size() > 1) {
            if (ev.kind == "up") {
                for (const Placed& box : layout.placed)
                    if (std::find(selection.begin(), selection.end(), box.id) != selection.end()) carried[box.id] = {std::round(box.x + std::round(dx)), std::round(box.y + std::round(dy))};
                actions.move_nodes(selection, std::round(dx), std::round(dy));
                drag_.clear();
                changed();
            } else {
                for (const Placed& box : layout.placed)
                    if (std::find(selection.begin(), selection.end(), box.id) != selection.end()) box.place(dx, dy);
                canvas.mark_layout_dirty();
            }
            return;
        }
        const auto item = std::find_if(layout.cards.begin(), layout.cards.end(), [&](const Card& c) { return c.id == drag_; });
        if (item != layout.cards.end()) for (const Placed& box : layout.placed) if (box.box == item->box) {
            if (ev.kind == "up") {
                carried[drag_] = {std::round(box.x + dx), std::round(box.y + dy)};
                if (actions.move) actions.move(drag_, std::round(box.x + dx), std::round(box.y + dy));
            } else {
                box.place(dx, dy);
                canvas.mark_layout_dirty();
            }
            break;
        }
    } else if (moved_ && ev.kind == "up" && actions.reorder) {
        std::size_t old_index = 0, index = 0;
        bool found = false;
        for (const Card& c : layout.cards) if (c.parent == parent_) {
            if (c.id == drag_) { found = true; continue; }
            if (!found) ++old_index;
            const auto r = c.title->box().world;
            const float middle = r.y + r.height / 2;
            if (ev.y > middle || (found && ev.y == middle)) ++index;
        }
        if (found && old_index != index) actions.reorder(parent_, drag_, index);
    }
    if (ev.kind == "up") {
        drag_.clear();
        changed();
    }
}

}  // namespace jage::editor::graph
