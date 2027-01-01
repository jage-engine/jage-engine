#include "jage/editor/graph_canvas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <span>

#include "jage/core/profiler.hpp"
#include "jage/editor/panels.hpp"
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
    bool more = false;  // the chevron shows extra ports
    std::vector<Pin> pins;
};
struct Wire {
    const Pin* start;
    const Pin* end;
    bool issue;
    std::string from, to;  // the nodes its ends stand in
};
struct Framed {
    std::string group;
    ui::Element* title;
    std::vector<const Placed*> members;
};
struct Anchor { float x, y; };
constexpr float kStem = 16;
constexpr float kRead = 0.75f;  // names and sockets are read well
constexpr float kFar = 0.5f;  // below it a node shows its name and picture alone
constexpr std::size_t kSteps = 20000;  // places the wires' search visits in one frame

ui::Color port_color(const Port& p) {
    if (!p.issue.empty()) return ui::Color::rgba(1, 0.65f, 0.18f);
    if (p.color) return *p.color;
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

void draw_fold(ui::Element& el, ui::DrawList& out, bool collapsed) {
    const auto r = el.box().world;
    const float x = r.x + r.width / 2, y = r.y + r.height / 2;
    const float down[] = {x - 4, y - 2, x, y + 2, x + 4, y - 2};
    const float right[] = {x - 2, y - 4, x + 2, y, x - 2, y + 4};
    const auto ink = ui::Color::rgba(0.8f, 0.84f, 0.88f);
    if (collapsed) out.polyline(right, 1.5f, ink);
    else out.polyline(down, 1.5f, ink);
}

const ui::Color kInk = ui::Color::rgba(0.06f, 0.08f, 0.1f, 0.8f);

// A line in points of the graph, drawn at the view's zoom and as thick as at 100 %.
void draw_wire(ui::DrawList& out, std::span<const float> points, ui::Point corner, float zoom, ui::Color color, bool flow, bool dashed) {
    std::vector<float> line(points.size());
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (std::size_t i = 0; i + 1 < points.size(); i += 2) {
        line[i] = corner.x + points[i] * zoom;
        line[i + 1] = corner.y + points[i + 1] * zoom;
        x0 = std::min(x0, line[i]); x1 = std::max(x1, line[i]);
        y0 = std::min(y0, line[i + 1]); y1 = std::max(y1, line[i + 1]);
    }
    if (line.size() < 4 || out.clips_out({x0 - 2, y0 - 2, x1 - x0 + 4, y1 - y0 + 4})) return;
    const float width = zoom < kFar ? 1.0f : 2.0f;
    if (!dashed) {
        if (!flow && zoom >= kFar) out.polyline(line, 2 * width, kInk);
        out.polyline(line, width, color);
        return;
    }
    float along = 0;
    for (std::size_t i = 0; i + 3 < line.size(); i += 2) {
        const float dx = line[i + 2] - line[i], dy = line[i + 3] - line[i + 1], length = std::hypot(dx, dy);
        for (float at = 0; at < length;) {
            const float phase = std::fmod(along + at, 12.0f), part = std::min((phase < 7 ? 7.0f : 12.0f) - phase + 0.01f, length - at);
            if (phase < 7) out.line(line[i] + dx * at / length, line[i + 1] + dy * at / length, line[i] + dx * (at + part) / length, line[i + 1] + dy * (at + part) / length, width, color);
            at += part;
        }
        along += length;
    }
}

std::string socket_key(const Socket& s, bool output) {
    return s.node + (output ? ">" : "<") + (s.flow ? "f" : "") + std::to_string(s.port) + "." + std::to_string(s.field) + "." + s.key;
}
}  // namespace

struct Canvas::Layout {
    Actions actions;
    ui::Element* canvas = nullptr;
    ui::Element* surface = nullptr;
    std::vector<Placed> placed;
    std::vector<Card> cards;
    std::vector<Wire> wires;
    std::vector<Framed> frames;
    std::vector<Obstacle> obstacles;
    std::vector<Link> links;
    std::vector<float> measured;
    std::vector<bool> away;

    [[nodiscard]] ui::Point corner() const { return {surface->box().world.x, surface->box().world.y}; }
    // A point of the window in the frame of the unscaled boxes.
    [[nodiscard]] ui::Point point(float x, float y, float zoom) const {
        const auto c = corner();
        return {c.x + (x - c.x) / zoom, c.y + (y - c.y) / zoom};
    }
    // Places the title of each frame; the boxes of `dragged` are (dx, dy) away from their place.
    void place_frames(const std::function<bool(const std::string&)>& dragged, float dx, float dy) const {
        for (const Framed& f : frames) {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f;
            for (const Placed* m : f.members) {
                const bool off = dragged && dragged(m->id);
                x0 = std::min(x0, m->x + (off ? dx : 0));
                y0 = std::min(y0, m->y + (off ? dy : 0));
                x1 = std::max(x1, m->x + m->width + (off ? dx : 0));
            }
            Placed{f.title, x0 - 10, y0 - 30, x1 - x0 + 20, 20}.place(0, 0);
        }
    }
};

void Canvas::reset() { *this = Canvas{}; }

bool Canvas::chosen(const std::string& node) const {
    return node == selected || std::find(selection.begin(), selection.end(), node) != selection.end();
}

void Canvas::set_picture(const std::string& node, ui::TextureRef picture) {
    pictures_[node] = picture;
    if (const auto layout = live_.lock()) layout->canvas->mark_paint_dirty();
}

const ui::TextureRef* Canvas::picture(const std::string& node) const {
    const auto it = pictures_.find(node);
    return it == pictures_.end() ? nullptr : &it->second;
}

void Canvas::tools(ui::Element& bar, const std::string& prefix) {
    auto& all = add_child(bar, "Button", prefix + "show-all", "", "Show All");
    all.set_attribute("tooltip", "All nodes in the picture (F)");
    all.on_click = [this](ui::Element&) { show_all(); };
    auto& sort = add_child(bar, "Button", prefix + "tidy", "", "Tidy Up");
    sort.set_attribute("tooltip", "Order the selected nodes, or all when none is selected");
    sort.on_click = [this](ui::Element&) {
        if (const auto layout = live_.lock(); layout && layout->actions.tidy) layout->actions.tidy(selection);
    };
}

void Canvas::tick() {
    if (fit_) result_ ? show_result() : show_all();
    if (!router_.waiting() || dragging()) return;
    if (const auto layout = live_.lock()) layout->canvas->mark_paint_dirty();
}

void Canvas::show_all() {
    const auto layout = live_.lock();
    fit_ = !layout || layout->canvas->box().world.width <= 0 || (!layout->cards.empty() && layout->cards.front().box->box().world.width <= 0);  // a new canvas waits for its sizes
    result_ = false;
    if (!fit_) { show(*layout, {}); looked(*layout); }
}

void Canvas::show_result() {
    show_all();
    result_ = fit_;
    const auto layout = live_.lock();
    if (fit_ || !layout || layout->cards.empty() || view.zoom >= kFar) return;
    const auto corner = layout->corner();
    const ui::Rect room = layout->canvas->box().world;
    float top = 1e9f, bottom = -1e9f, right = -1e9f, middle = 0;
    for (const Card& c : layout->cards) {
        const ui::Rect r = c.box->box().world;
        top = std::min(top, r.y - corner.y);
        bottom = std::max(bottom, r.y - corner.y + r.height);
        if (r.x - corner.x + r.width > right) { right = r.x - corner.x + r.width; middle = r.y - corner.y + r.height / 2; }
    }
    constexpr float margin = 32;
    view.zoom = kRead;
    view.x = room.width - margin - right * kRead;
    view.y = room.height / 2 - middle * kRead;
    const float lowest = room.height - margin - bottom * kRead, highest = margin - top * kRead;  // no empty half beside a full one
    view.y = lowest < highest ? std::clamp(view.y, lowest, highest) : (lowest + highest) / 2;
    looked(*layout);
}

void Canvas::show_selection() {
    const auto layout = live_.lock();
    if (!layout) return;
    auto nodes = selection;
    if (nodes.empty() && !selected.empty()) nodes.push_back(selected);
    show(*layout, nodes);
    looked(*layout);
}

void Canvas::show(const Layout& layout, const std::vector<std::string>& nodes) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    const auto corner = layout.corner();
    for (const Card& c : layout.cards) {
        if (!nodes.empty() && std::find(nodes.begin(), nodes.end(), c.id) == nodes.end()) continue;
        const auto r = c.box->box().world;
        x0 = std::min(x0, r.x - corner.x); x1 = std::max(x1, r.x - corner.x + r.width);
        y0 = std::min(y0, r.y - corner.y); y1 = std::max(y1, r.y - corner.y + r.height);
    }
    if (x0 > x1) return;
    if (nodes.empty() && !layout.frames.empty()) { x0 -= 10; y0 -= 30; x1 += 10; y1 += 10; }
    const auto r = layout.canvas->box().world;
    view.show({x0, y0, x1 - x0, y1 - y0}, r.width, r.height);
}

void Canvas::zoom_at(float x, float y, float by) {
    const auto layout = live_.lock();
    if (!layout) return;
    const auto r = layout->canvas->box().world;
    view.zoom_at(x - r.x, y - r.y, by);
    looked(*layout);
}

// The elements follow the view: only the scale of the surface and the nodes that enter or leave the picture change.
void Canvas::looked(Layout& layout) {
    pan_canvas(*layout.canvas, view.x, view.y);
    const float scale[] = {view.zoom, view.zoom};
    (void)layout.surface->set_inline_value(ui::PropertyId::Scale, scale);
    layout.surface->toggle_class("jage-graph-surface--far", view.zoom < kFar);
    if (const auto r = layout.canvas->box().world; r.width > 0) { width_ = r.width; height_ = r.height; }
    layout.away.resize(layout.placed.size(), false);
    if (width_ > 0) for (std::size_t i = 0; i < layout.placed.size(); ++i) {
        const Placed& p = layout.placed[i];
        const float height = std::max(p.height, p.box->box().world.height), x = view.x + p.x * view.zoom, y = view.y + p.y * view.zoom;
        const bool away = x > width_ || y > height_ || x + p.width * view.zoom < 0 || (height > 0 && y + height * view.zoom < 0);
        if (away == layout.away[i]) continue;
        layout.away[i] = away;
        p.box->toggle_class("jage-graph-away", away);
    }
    layout.canvas->mark_paint_dirty();
}

void Canvas::build(ui::Element& canvas, const Document& doc, const std::string& prefix, Actions actions) {
    JAGE_PROFILE_ZONE("editor.graph.build", "editor");
    auto layout = std::make_shared<Layout>();
    layout->actions = std::move(actions);
    layout->canvas = &canvas;
    auto& surface = add_child(canvas, "VisualElement", prefix + "surface", "jage-graph-surface");
    surface.set_inline_style("position: absolute; left: 0px; top: 0px; width: 100%; height: 100%; transform-origin: 0px 0px;");
    layout->surface = &surface;
    std::size_t count = doc.nodes.size();
    for (const auto& node : doc.nodes) count += node.blocks.size();
    layout->cards.reserve(count);
    std::set<std::string> live;
    for (const auto& n : doc.nodes) {
        live.insert(n.id);
        for (const auto& block : n.blocks) live.insert(block.id);
    }
    std::erase_if(pictures_, [&](const auto& entry) { return !live.contains(entry.first); });
    if (layout->actions.move_nodes) {
        std::erase_if(selection, [&](const auto& id) { return !live.contains(id); });
        if (!live.contains(selected)) selected = selection.empty() ? "" : selection.back();
    }
    std::set<std::pair<Socket, bool>> linked;
    for (const Edge& e : doc.edges) { linked.emplace(e.from, true); linked.emplace(e.to, false); }
    std::map<std::pair<Socket, bool>, Pin*> labels;
    for (const Annotation& a : doc.annotations) {
        auto& box = add_child(surface, "Label", "", a.note ? "jage-graph-note" : "jage-graph-group", a.text);
        layout->placed.push_back({&box, a.x, a.y, a.width, a.height});
    }
    const auto card = [&](ui::Element& parent, const Node& n, const std::string& owner) {
        std::string cls = owner.empty() ? "jage-graph-node" : "jage-graph-block";
        if (chosen(n.id)) cls += " jage-graph-node--selected";
        auto& box = add_child(parent, "VisualElement", prefix + "node-" + n.id, cls);
        const bool flow = std::any_of(n.ports.begin(), n.ports.end(), [](const Port& p) { return p.flow; });
        const bool foldable = owner.empty() && layout->actions.fold && n.can_fold();
        const bool collapsed = foldable && doc.folded.contains(n.id);
        const bool opened = doc.opened.contains(n.id);
        const auto hidden = [&](const Port& p) { return p.extra && !linked.contains({Socket{n.id, p.id, p.flow, p.field, p.key}, p.output}); };
        const bool more = !foldable && layout->actions.open && std::any_of(n.ports.begin(), n.ports.end(), hidden);
        auto& bar = flow || more || !n.kind.empty() ? add_child(box, "VisualElement", prefix + "header-" + n.id, "jage-graph-header") : box;
        auto& inputs = flow ? add_child(bar, "VisualElement", "", "jage-graph-flow-side") : box;
        ui::Element* fold = nullptr;
        if (foldable || more) {
            const bool closed = more ? !opened : collapsed;
            fold = &add_child(bar, "VisualElement", prefix + (more ? "more-" : "fold-") + n.id, "jage-graph-fold");
            fold->set_attribute("tooltip", more ? (closed ? "Show all sockets" : "Show the main sockets") : closed ? "Expand node" : "Collapse node");
            fold->on_paint = [closed](ui::Element& el, ui::DrawList& out, const ui::Rect&) { draw_fold(el, out, closed); };
        }
        auto& head = add_child(bar, "Label", prefix + "head-" + n.id, "jage-graph-node__title", n.title);
        if (!n.title_class.empty()) head.add_class(n.title_class);
        if (flow) head.set_attribute("tooltip", n.title);
        if (!n.kind.empty()) {
            head.add_class("jage-graph-node__title--named");
            head.set_attribute("tooltip", n.title + " - " + n.kind);
            add_child(bar, "Label", prefix + "kind-" + n.id, "jage-graph-node__kind", n.kind).set_picking(false);
        }
        auto& outputs = flow ? add_child(bar, "VisualElement", "", "jage-graph-flow-side") : box;
        layout->cards.push_back({n.id, owner, &box, &head, fold, more ? !opened : collapsed, more, {}});
        Card& c = layout->cards.back();
        c.pins.reserve(n.ports.size());  // Wires keep pointers to these pins.
        if (!collapsed && n.picture > 0) {
            auto& area = add_child(box, "VisualElement", prefix + "picture-" + n.id, "jage-graph-picture");
            area.set_inline_property("height", std::to_string(static_cast<int>(n.picture)) + "px");
            area.on_paint = [this, id = n.id](ui::Element& el, ui::DrawList& out, const ui::Rect&) {
                if (const auto* shown = picture(id); shown != nullptr && shown->key != 0) out.image(el.box().world, *shown, ui::Color::rgba(1, 1, 1));
            };
        }
        if (!collapsed && !n.note.empty()) add_child(box, "Label", prefix + "note-" + n.id, "jage-hint", n.note);
        if (!n.issue.empty()) add_child(box, "Label", "", "jage-console--warning", n.issue);
        std::vector<ui::Element*> lines;
        std::size_t taken[2] = {0, 0};
        const auto line = [&](bool output) -> ui::Element& {
            const std::size_t at = taken[output ? 1 : 0]++;
            if (at == lines.size()) lines.push_back(&add_child(box, "VisualElement", "", "jage-graph-pair"));
            return *lines[at];
        };
        // in pairs the inputs come first, so each stands left of its output
        for (const bool second : {false, true}) for (const Port& p : n.ports) {
            if (n.paired ? p.output != second : second) continue;
            if ((collapsed && !p.flow) || (more && !opened && hidden(p))) continue;
            const Socket socket{n.id, p.id, p.flow, p.field, p.key};
            const std::string key = (p.flow ? (p.output ? "flow-out-" : "flow-in-") : "port-");
            std::string name = prefix + key + n.id + "-" + (p.key.empty() ? std::to_string(p.id) : p.key);
            if (p.field >= 0) name += "-field-" + std::to_string(p.field);
            if (!p.flow && labels.contains({socket, !p.output})) name += p.output ? "-out" : "-in";
            auto& host = p.flow ? (p.output ? outputs : inputs) : n.paired ? line(p.output) : box;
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
    std::map<std::string, std::vector<std::size_t>> members;
    std::vector<std::string> groups;
    for (const Node& n : doc.nodes) {
        const auto [box, collapsed] = card(surface, n, {});
        const auto dropped = carried.find(n.id);
        const std::pair<float, float> at = dropped != carried.end() ? dropped->second : std::pair(n.x, n.y);
        if (!n.group.empty()) {
            auto& list = members[n.group];
            if (list.empty()) groups.push_back(n.group);
            list.push_back(layout->placed.size());
        }
        layout->placed.push_back({box, at.first, at.second, n.width, collapsed ? 0 : n.height, n.id});
        if (!collapsed) for (const Node& block : n.blocks) card(*box, block, n.id);
    }
    for (const std::string& group : groups) {
        auto& title = add_child(surface, "Label", prefix + "frame-" + group, "jage-graph-frame__title", group);
        auto& frame = layout->frames.emplace_back(Framed{group, &title, {}});
        for (const std::size_t i : members[group]) frame.members.push_back(&layout->placed[i]);
    }
    if (armed_ && !labels.contains({*armed_, true})) { armed_.reset(); wiring_ = false; }
    std::map<std::string, std::string> owner;
    for (const Card& c : layout->cards) owner.emplace(c.id, c.parent.empty() ? c.id : c.parent);
    layout->wires.reserve(doc.edges.size());
    for (const Edge& edge : doc.edges) {
        const auto a = labels.find({edge.from, true}), b = labels.find({edge.to, false});
        if (edge.from.flow != edge.to.flow) continue;
        if (a != labels.end()) a->second->label->add_class("jage-graph-linked");
        if (b != labels.end()) b->second->label->add_class("jage-graph-linked");
        if (a == labels.end() || b == labels.end()) continue;
        a->second->wired = b->second->wired = true;
        layout->wires.push_back({a->second, b->second, a->second->issue || b->second->issue, owner.at(edge.from.node), owner.at(edge.to.node)});
    }
    for (const Card& c : layout->cards) for (const Pin& pin : c.pins) {
        const bool filled = pin.label->has_class("jage-graph-linked");
        pin.label->on_paint = [this, socket = pin.socket, output = pin.output, color = pin.color, filled, wired = pin.wired]
            (ui::Element& row, ui::DrawList& out, const ui::Rect&) {
            if (view.zoom >= kFar) draw_pin(out, row.box().world, socket.flow, output, color, filled, wired, output && armed_ == socket);
        };
    }
    for (const Placed& box : layout->placed) box.place(0, 0);
    layout->place_frames({}, 0, 0);
    live_ = layout;
    looked(*layout);
    canvas.on_paint = [this, layout](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint(*layout, e, out); };
    canvas.set_takes_wheel(true);
    canvas.set_focusable(true);
    canvas.on_pointer = [this, layout](ui::Element& e, const ui::PointerEventRef& ev) { pointer(*layout, e, ev); };
    canvas.on_key = [this, layout](ui::Element& e, ui::KeyboardEvent& ev) { handle_key(*layout, e, ev); };
}

// Hands the router what the boxes measure now. Nothing is copied while no box changed, so moving the view costs it nothing.
void Canvas::measure(Layout& layout) {
    const auto corner = layout.corner();
    std::vector<float> now;
    now.reserve(4 * layout.cards.size() + 4 * layout.wires.size());
    const auto put = [&](const ui::Rect& r) { now.insert(now.end(), {r.x - corner.x, r.y - corner.y, r.width, r.height}); };
    for (const Card& c : layout.cards) if (c.parent.empty()) put(c.box->box().world);
    for (const Framed& f : layout.frames) put(f.title->box().world);
    for (const Wire& w : layout.wires) { put(w.start->label->box().world); put(w.end->label->box().world); }
    // The corner is a sum of whole and broken numbers: a hundredth of a point is no change.
    for (float& v : now) v = std::round(v * 64) / 64;
    if (now == layout.measured) return;
    layout.measured = now;
    std::size_t at = 0;
    const auto take = [&] { const ui::Rect r{now[at], now[at + 1], now[at + 2], now[at + 3]}; at += 4; return r; };
    std::vector<Obstacle> obstacles;
    for (const Card& c : layout.cards) if (c.parent.empty()) obstacles.push_back({c.id, take()});
    for (const Framed& f : layout.frames) obstacles.push_back({"frame>" + f.group, take()});
    std::vector<Link> links;
    for (const Wire& w : layout.wires) {
        const auto a = anchor(take(), true), b = anchor(take(), false);
        links.push_back({w.from, w.to, socket_key(w.start->socket, true), socket_key(w.end->socket, false), a.x, a.y, b.x, b.y, w.start->socket.flow});
    }
    router_.set(std::move(obstacles), std::move(links));
}

void Canvas::paint(Layout& layout, const ui::Element& canvas, ui::DrawList& out) {
    JAGE_PROFILE_ZONE("editor.graph.paint", "editor");
    const auto r = canvas.box().world;
    width_ = r.width;
    height_ = r.height;
    const bool held = !drag_.empty() && moved_;
    if (!held) {
        measure(layout);
        (void)router_.step(kSteps);
    }
    out.push_clip(r);
    const auto grid = ui::Color::rgba(1, 1, 1, 0.04f);
    const float step = 32 * view.zoom * (view.zoom < kFar ? 4.0f : 1.0f);
    for (float x = std::fmod(-canvas.box().scroll_x, step); x < r.width; x += step) out.line(r.x + x, r.y, r.x + x, r.y + r.height, 1, grid);
    for (float y = std::fmod(-canvas.box().scroll_y, step); y < r.height; y += step) out.line(r.x, r.y + y, r.x + r.width, r.y + y, 1, grid);
    const auto corner = layout.corner();
    const auto local = [&](const ui::Rect& b) { return ui::Rect{b.x - corner.x, b.y - corner.y, b.width, b.height}; };
    for (const Framed& f : layout.frames) {
        const auto title = local(f.title->box().world);
        float bottom = title.y + title.height;
        for (const Placed* m : f.members) { const auto b = local(m->box->box().world); bottom = std::max(bottom, b.y + b.height + 10); }
        const ui::Rect box{corner.x + title.x * view.zoom, corner.y + title.y * view.zoom, title.width * view.zoom, (bottom - title.y) * view.zoom};
        const float one[] = {1, 1, 1, 1}, radii[] = {4, 4, 4, 4};
        out.rect(box, ui::Color::rgba(1, 1, 1, 0.03f), radii);
        out.border(box, ui::Color::rgba(1, 1, 1, 0.16f), one, radii);
    }
    std::set<std::string_view> picked(selection.begin(), selection.end());
    if (!selected.empty()) picked.insert(selected);
    const bool dim = !picked.empty();
    const auto& routes = router_.routes();
    for (const bool front : {false, true}) for (std::size_t i = 0; i < layout.wires.size(); ++i) {
        const Wire& w = layout.wires[i];
        const bool lit = !dim || picked.contains(w.from) || picked.contains(w.to) || picked.contains(w.start->socket.node) || picked.contains(w.end->socket.node);
        if (lit != front) continue;
        const auto a = w.start->label->box().world, b = w.end->label->box().world;
        if (a.width <= 0 || b.width <= 0) continue;
        auto color = w.issue ? ui::Color::rgba(1.0f, 0.68f, 0.24f) : w.start->color;
        if (!lit) color.a *= 0.4f;
        const bool flow = w.start->socket.flow;
        const Route* route = i < routes.size() && router_.links().size() == layout.wires.size() && !(held && lit) ? &routes[i] : nullptr;
        if (route != nullptr && route->form == Route::Form::Around) {
            draw_wire(out, rounded(route->points, 8), corner, view.zoom, color, flow, false);
            continue;
        }
        const auto from = local(w.start->card->box().world), to = local(w.end->card->box().world);
        const auto start = anchor(local(a), true), end = anchor(local(b), false);
        draw_wire(out, plain_wire({start.x, start.y}, {end.x, end.y}, from, &to, flow), corner, view.zoom, color, flow,
                  route != nullptr && route->form == Route::Form::Below);
    }
    if (wiring_ && moved_ && armed_) for (const Card& c : layout.cards) {
        if (c.id != armed_->node) continue;
        for (const Pin& pin : c.pins) if (pin.output && pin.socket == *armed_) {
            const auto start = anchor(local(pin.label->box().world), true);
            const auto end = layout.point(wire_x_, wire_y_, view.zoom);
            draw_wire(out, plain_wire({start.x, start.y}, {end.x - corner.x, end.y - corner.y}, local(pin.card->box().world), nullptr, pin.socket.flow),
                      corner, view.zoom, pin.color, pin.socket.flow, false);
            break;
        }
        break;
    }
    if (boxing_ && moved_) {
        const ui::Rect box{std::min(down_x_, wire_x_), std::min(down_y_, wire_y_), std::fabs(wire_x_ - down_x_), std::fabs(wire_y_ - down_y_)};
        const float one[] = {1, 1, 1, 1};
        out.rect(box, ui::Color::rgba(0.32f, 0.62f, 1, 0.12f));
        out.border(box, ui::Color::rgba(0.32f, 0.62f, 1, 0.8f), one);
    }
    out.pop_clip();
}

void Canvas::handle_key(Layout& layout, ui::Element& canvas, ui::KeyboardEvent& ev) {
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
    } else if (ev.key == Key::F) {
        ev.prevented = true;
        if (!ev.repeat && !dragging()) show_selection();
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

void Canvas::pointer(Layout& layout, ui::Element& canvas, const ui::PointerEventRef& ev) {
    const auto& actions = layout.actions;
    const auto changed = [&] { if (actions.changed) actions.changed(); };
    const auto [px, py] = layout.point(ev.x, ev.y, view.zoom);
    if (ev.kind == "wheel" && !dragging()) {
        if (ev.ctrl) { zoom_at(ev.x, ev.y, std::exp(-ev.wheel_y * 0.01f)); return; }
        view.x -= ev.wheel_x;
        view.y -= ev.wheel_y;
        looked(layout);
        return;
    }
    if (ev.kind == "down") {
        const bool middle = ev.button == static_cast<int>(ui::PointerButton::Middle);
        if (!middle && ev.button != static_cast<int>(ui::PointerButton::Left)) return;
        if (auto* doc = canvas.document()) {
            doc->focus(&canvas);
            if (doc->focused() != &canvas) return;
        }
        wiring_ = false;
        down_x_ = ev.x;
        down_y_ = ev.y;
        moved_ = panning_ = boxing_ = false;
        drag_.clear();
        parent_.clear();
        if (middle) {
            panning_ = true;
            origin_x_ = view.x;
            origin_y_ = view.y;
            return;
        }
        for (auto it = layout.cards.rbegin(); it != layout.cards.rend(); ++it) {
            if (!it->box->box().world.contains(px, py)) continue;
            if (it->fold && it->fold->box().world.contains(px, py)) {
                armed_.reset();
                if (it->more) actions.open(it->id, it->collapsed);
                else actions.fold(it->id, !it->collapsed);
                changed();
                return;
            }
            for (const Pin& pin : it->pins) {
                if (!pin.label->box().world.contains(px, py)) continue;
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
            if (it->title->box().world.contains(px, py)) {
                drag_ = it->id;
                parent_ = it->parent;
            }
            changed();
            return;
        }
        armed_.reset();
        if (actions.move_nodes) for (const Framed& f : layout.frames) {
            if (!f.title->box().world.contains(px, py)) continue;
            selection.clear();
            for (const Placed* m : f.members) selection.push_back(m->id);
            selected = drag_ = selection.front();
            changed();
            return;
        }
        if (ev.shift && actions.move_nodes) {
            boxing_ = true;
            return;
        }
        if (actions.add_at && twice_.click("canvas", ev.clicks)) {
            const auto corner = layout.corner();
            actions.add_at(px - corner.x, py - corner.y);
            return;
        }
        panning_ = true;
        origin_x_ = view.x;
        origin_y_ = view.y;
        return;
    }
    if (ev.kind == "cancel" && armed_) {
        armed_.reset();
        canvas.mark_paint_dirty();
    }
    if (!dragging()) return;
    const float dx = ev.x - down_x_, dy = ev.y - down_y_, gx = dx / view.zoom, gy = dy / view.zoom;
    if (boxing_) {
        if (ev.kind == "move" || ev.kind == "up") {
            wire_x_ = ev.x;
            wire_y_ = ev.y;
            moved_ = moved_ || std::fabs(dx) + std::fabs(dy) > 3;
            canvas.mark_paint_dirty();
        }
        if (ev.kind != "up" && ev.kind != "cancel") return;
        boxing_ = false;
        canvas.mark_paint_dirty();
        if (ev.kind == "cancel" || !moved_) return;
        const auto from = layout.point(down_x_, down_y_, view.zoom);
        const float x0 = std::min(from.x, px), x1 = std::max(from.x, px), y0 = std::min(from.y, py), y1 = std::max(from.y, py);
        for (const Card& c : layout.cards) {
            const auto r = c.box->box().world;
            if (c.parent.empty() && r.x < x1 && x0 < r.x + r.width && r.y < y1 && y0 < r.y + r.height && std::find(selection.begin(), selection.end(), c.id) == selection.end())
                selection.push_back(c.id);
        }
        selected = selection.empty() ? "" : selection.back();
        changed();
        return;
    }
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
            if (!it->box->box().world.contains(px, py)) continue;
            for (const Pin& pin : it->pins) {
                if (pin.output || pin.socket.flow != source.flow || !pin.label->box().world.contains(px, py)) continue;
                if (actions.connect) actions.connect(source, pin.socket);
                changed();
                return;
            }
            return;
        }
        if (actions.wire_dropped && canvas.box().world.contains(ev.x, ev.y)) {
            const auto corner = layout.corner();
            actions.wire_dropped(source, px - corner.x, py - corner.y);
        }
        return;
    }
    if (ev.kind == "cancel") {
        if (panning_) {
            view.x = origin_x_;
            view.y = origin_y_;
            looked(layout);
        } else {
            for (const Placed& box : layout.placed) box.place(0, 0);
            layout.place_frames({}, 0, 0);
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
            view.x = origin_x_ + dx;
            view.y = origin_y_ + dy;
            looked(layout);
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
                    if (std::find(selection.begin(), selection.end(), box.id) != selection.end()) carried[box.id] = {std::round(box.x + std::round(gx)), std::round(box.y + std::round(gy))};
                actions.move_nodes(selection, std::round(gx), std::round(gy));
                drag_.clear();
                changed();
            } else {
                for (const Placed& box : layout.placed)
                    if (std::find(selection.begin(), selection.end(), box.id) != selection.end()) box.place(gx, gy);
                layout.place_frames([&](const std::string& id) { return std::find(selection.begin(), selection.end(), id) != selection.end(); }, gx, gy);
                canvas.mark_layout_dirty();
            }
            return;
        }
        const auto item = std::find_if(layout.cards.begin(), layout.cards.end(), [&](const Card& c) { return c.id == drag_; });
        if (item != layout.cards.end()) for (const Placed& box : layout.placed) if (box.box == item->box) {
            if (ev.kind == "up") {
                carried[drag_] = {std::round(box.x + gx), std::round(box.y + gy)};
                if (actions.move) actions.move(drag_, std::round(box.x + gx), std::round(box.y + gy));
            } else {
                box.place(gx, gy);
                layout.place_frames([&](const std::string& id) { return id == drag_; }, gx, gy);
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
            if (py > middle || (found && py == middle)) ++index;
        }
        if (found && old_index != index) actions.reorder(parent_, drag_, index);
    }
    if (ev.kind == "up") {
        drag_.clear();
        changed();
    }
}

}  // namespace jage::editor::graph
