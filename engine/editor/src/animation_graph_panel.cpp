// The Animation Graph panel (manual 32, "Editor"); every action runs a command anim.graph.*.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "animation_docs.hpp"
#include "animation_graph.hpp"
#include "animation_preview.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/distance.hpp"
#include "jage/animation/move_parts.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/menu.hpp"

namespace jage::editor {
namespace {
using namespace anim_docs;
using core::json::Array;
using core::json::Object;
using core::json::Type;
namespace an = animation;

template <typename T> const T& at(const std::vector<T>& v, int i) { return v[static_cast<std::size_t>(i)]; }
template <typename T> bool holds(const std::vector<T>& v, int i) { return i >= 0 && static_cast<std::size_t>(i) < v.size(); }

ui::Color ink(float r, float g, float b, float a = 1) { return ui::Color::rgba(r, g, b, a); }
const ui::Color kGrid = ui::Color::rgba(1, 1, 1, 0.04f), kWire = ui::Color::rgba(0.59f, 0.62f, 0.65f), kChosen = ui::Color::rgba(0.30f, 0.62f, 1), kPlays = ui::Color::rgba(0.88f, 0.65f, 0.24f),
                kOff = ui::Color::rgba(0.26f, 0.29f, 0.33f), kText = ui::Color::rgba(0.84f, 0.85f, 0.87f);

std::string number(double v) {
    char t[32];
    std::snprintf(t, sizeof t, "%.4g", v);
    return t;
}
std::string percent(float share) { return std::to_string(static_cast<int>(share * 100 + 0.5f)) + " %"; }

// --- the figure of a layer's body parts ----------------------------------------------------------------

// Seen from the front, in a box 100 wide and 200 high: its right side is at the left.
struct FigurePart { std::string_view part, title; std::vector<float> outline; };
const std::vector<FigurePart>& figure() {
    static const std::vector<FigurePart> parts = [] {
        std::vector<FigurePart> all;
        FigurePart head{"head", "Head", {}};
        for (int i = 0; i < 14; ++i) {
            const float a = static_cast<float>(i) * 6.2831853f / 14;
            head.outline.insert(head.outline.end(), {50 + 12 * std::sin(a), 18 - 15 * std::cos(a)});
        }
        all.push_back(std::move(head));
        all.push_back({"spine", "Spine", {33, 38, 67, 38, 63, 84, 37, 84}});
        all.push_back({"hips", "Hips", {37, 87, 63, 87, 67, 104, 33, 104}});
        const std::array<std::tuple<std::string_view, std::string_view, std::vector<float>>, 3> right{{
            {"right_arm", "Right Arm", {30, 38, 22, 43, 13, 98, 21, 100, 30, 62}},
            {"right_fingers", "Right Fingers", {12, 101, 21, 103, 18, 117, 10, 115}},
            {"right_leg", "Right Leg", {33, 107, 49, 107, 47, 186, 48, 194, 35, 194, 37, 184}}}};
        for (const auto& [part, title, outline] : right) all.push_back({part, title, outline});
        const std::array<std::pair<std::string_view, std::string_view>, 3> left{{{"left_arm", "Left Arm"}, {"left_fingers", "Left Fingers"}, {"left_leg", "Left Leg"}}};
        for (std::size_t i = 0; i < left.size(); ++i) {
            std::vector<float> outline = std::get<2>(right[i]);
            for (std::size_t x = 0; x < outline.size(); x += 2) outline[x] = 100 - outline[x];
            all.push_back({left[i].first, left[i].second, std::move(outline)});
        }
        return all;
    }();
    return parts;
}
using Body = std::vector<std::string>;  // names of its parts, none: the whole body
bool on_body(const Body& body, std::string_view part) { return body.empty() || std::ranges::find(body, part) != body.end(); }
std::string body_title(const Body& body) {
    if (body.empty()) return "Whole body";
    std::string all;
    for (const FigurePart& p : figure()) if (on_body(body, p.part)) all += (all.empty() ? "" : ", ") + std::string(p.title);
    return all;
}
void paint_figure(ui::DrawList& out, const ui::Rect& r, const Body& body, bool enabled, std::string_view under = {}) {
    const float scale = std::min(r.width / 100, r.height / 200), x0 = r.x + (r.width - 100 * scale) / 2, y0 = r.y + (r.height - 200 * scale) / 2;
    std::vector<float> points;
    for (const FigurePart& p : figure()) {
        points.clear();
        for (std::size_t i = 0; i + 1 < p.outline.size(); i += 2) points.insert(points.end(), {x0 + p.outline[i] * scale, y0 + p.outline[i + 1] * scale});
        const bool on = on_body(body, p.part);
        out.polygon(points, on ? (enabled ? kChosen : ink(0.30f, 0.62f, 1, 0.45f)) : kOff);
        if (p.part == under) out.polyline(points, 1.5f, kText, true);
    }
}
std::string_view part_at(const ui::Rect& r, float px, float py) {
    const float scale = std::min(r.width / 100, r.height / 200);
    if (scale <= 0) return {};
    const float x = (px - r.x - (r.width - 100 * scale) / 2) / scale, y = (py - r.y - (r.height - 200 * scale) / 2) / scale;
    for (const FigurePart& p : figure()) {
        bool in = false;
        const std::vector<float>& o = p.outline;
        for (std::size_t i = 0, j = o.size() - 2; i + 1 < o.size(); j = i, i += 2)
            if ((o[i + 1] > y) != (o[j + 1] > y) && x < (o[j] - o[i]) * (y - o[i + 1]) / (o[j + 1] - o[i + 1]) + o[i]) in = !in;
        if (in) return p.part;
    }
    return {};
}

// --- the panel -------------------------------------------------------------------------------------------

struct ClipRow { std::string path, take, label, id; };

class GraphPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "animgraph"; }
    bool holds_pointer(Session&) override { return turning_ || scrubbing_ || !drag_.empty() || wiring_ || panning_ || puck_held_ || dot_held_ >= 0; }

    void build(Session& s, ui::Element& root) override {
        pick_ = &s.graph_choice;
        const bool moved = project_ != s.project_folder() || view_ != pick().view;
        if (moved) take_view(s);
        const std::vector<std::string> files = assets_ending(s, ".animgraph.json");
        if ((path_.empty() || std::ranges::find(files, path_) == files.end()) && !files.empty()) choose_graph(files.front());
        toolbar(s, root, files);
        if (files.empty()) {
            graph_ = {};
            add_child(root, "Label", "", "jage-hint", s.has_project() ? "This project has no animator graph yet. New Graph makes one: drag clips into it, then draw the transitions between them." : "Open a project to edit animator graphs");
            return;
        }
        find_figure(s);
        std::string error;
        if (!load_graph(s, path_, live_, graph_, error)) {
            graph_ = {};
            add_child(root, "Label", "", "jage-console--warning", error);
            return;
        }
        if (graph_.layers.empty()) return;
        layer_ = std::clamp(layer_, 0, static_cast<int>(graph_.layers.size()) - 1);
        place_view();
        keep_view(s);
        add_child(root, "Label", "animgraph-status", status_.empty() ? "jage-dim" : "jage-console--warning", status_.empty() ? hint() : status_);
        ui::Element& body = add_child(root, "VisualElement", "", "jage-animgraph-body-row jage-grow");
        ui::Element& left = add_child(body, "ScrollView", "animgraph-side", "jage-animgraph-side");
        layers(s, left);
        parameters(s, left);
        parts(s, left);
        clips(s, left);
        ui::Element& middle = add_child(body, "VisualElement", "", "jage-animgraph-middle jage-grow");
        crumbs(middle);
        if (pad_state() != nullptr) pad(s, middle);
        else canvas(s, middle);
        shown_ = {};
        follow_play(s, root);
        preview(s, body);
        // another choice stands in the Inspector from now on
        std::string mark = std::to_string(layer_) + "|" + group_ + "|" + pad_path_ + "|" + node_ + "|" + pick().wire.first + "|" + pick().wire.second + "|" + std::to_string(pick().clip) + "|" + std::to_string(pick().part);
        for (const std::string& key : pick().boxes) mark += "|" + key;
        if (!moved && (mark != mark_ || again_)) {
            pick().shown = pad_state() != nullptr || !pick().boxes.empty() || !pick().wire.first.empty();
            ++pick().serial;
            platform::wake_events();
        }
        again_ = false;
        mark_ = std::move(mark);
    }

    // The settings of what is chosen, for the Inspector; false when nothing is.
    bool settings(Session& s, ui::Element& root) {
        settings_ = true;
        pick_ = &s.graph_choice;
        take_view(s);
        find_figure(s);
        std::string error;
        if (path_.empty() || !load_graph(s, path_, live_, graph_, error) || graph_.layers.empty()) return false;
        layer_ = std::clamp(layer_, 0, static_cast<int>(graph_.layers.size()) - 1);
        place_view();
        (void)project_clips(s);
        lay_out();
        ui::Element& side = add_child(root, "ScrollView", "inspector-scroll", "jage-grow");
        if (!status_.empty()) add_child(side, "Label", "animgraph-settings-status", "jage-console--warning", status_);
        return details(s, side);
    }

    void tick(Session& s, ui::Element& root, float dt) override {
        pick_ = &s.graph_choice;
        if (view_ != pick().view) dirty = true;
        play_preview(s, root, static_cast<double>(dt));
        place_name(root);
        if (!s.playing()) { if (live_ || figure_.valid()) { live_ = false; figure_ = {}; dirty = true; } return; }
        const bool was = live_;
        find_figure(s);
        if (was != live_) { dirty = true; return; }
        if (!dirty) follow_play(s, root);
    }

    void restored(Session&, ui::Element& root) override {
        ui::Document* doc = root.document();
        if (doc == nullptr) return;
        name_place_.clear();
        if (!naming_.empty()) { (void)doc->update(); place_name(root); }
        if (std::exchange(focus_name_, false)) if (ui::Element* field = root.find("animgraph-rename")) { doc->focus(field); field->set_selection(name_.size(), 0); }
        if (std::exchange(focus_canvas_, false)) if (ui::Element* c = root.find("animgraph-canvas")) doc->focus(c);
    }

private:
    GraphChoice& pick() const { return *pick_; }
    void picked() { again_ = dirty = true; }  // the Inspector shows it, also when it was chosen before
    void take_view(Session& s) {
        project_ = s.project_folder();
        view_ = pick().view;
        state = s.animation_graph_view.is_null() ? Value(Object{}) : s.animation_graph_view;
        const auto kept = [this](const char* name) { const Value* v = state.find(name); return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(); };
        pan_x_ = pan_y_ = 0;
        path_ = kept("graph");
        layer_ = 0;
        if (const Value* l = state.find("layer"); l != nullptr && l->is_number()) layer_ = static_cast<int>(l->as_int());
        group_ = kept("group");
        pad_path_ = kept("blend_tree");
        node_ = kept("node");
    }
    void keep_view(Session& s) {
        state.set("layer", Value(layer_));
        state.set("group", Value(group_));
        state.set("blend_tree", Value(pad_path_));
        state.set("node", Value(node_));
        s.animation_graph_view = state;
    }
    // A step to another place, taken in the settings: the panel goes along.
    void turn(Session& s) {
        ++pick().serial;
        pick().shown = true;
        dirty = true;
        if (!settings_) return;
        keep_view(s);
        view_ = ++pick().view;
        s.touch("animation");
    }
    struct Node {
        enum class Kind : std::uint8_t { State, Machine, Entry, Any, Exit, Up } kind = Kind::State;
        int index = -1;
        std::string key;
        float x = 0, y = 0, w = 160, h = 46;
        int parts = 0;
        [[nodiscard]] bool starts() const { return kind != Kind::Exit && kind != Kind::Up; }
    };
    // A transition as the commands name it, and the text of its two ends.
    struct Link { std::string from, machine, source, target; int index = 0; };
    struct Wire { int from = -1, to = -1; bool entry = false; std::vector<Link> links; };
    struct Shown { std::string active, next; std::vector<float> values; float progress = 0; bool valid = false; };

    // --- commands -----------------------------------------------------------------------------------------
    CommandResult run(Session& s, std::string_view command, Value args) {
        args.set("path", Value(path_));
        if (live_ && command != "anim.graph.keep" && command != "anim.graph.discard") args.set("live", Value(true));
        CommandResult r = s.run(command, args);
        status_ = r.ok ? std::string() : r.error;
        dirty = true;
        if (settings_ && !r.ok) s.touch("animation");
        return r;
    }
    // `then` where the command put its part: it says so once it has ended, which it does later while another step's files change
    void run_then(Session& s, std::string_view command, Value args, std::function<void(int)> then) {
        when_answered(s, run(s, command, std::move(args)), [this, then = std::move(then)](Session&, const CommandResult& r) {
            status_ = r.ok ? std::string() : r.error;
            dirty = true;
            if (r.ok) then(static_cast<int>(r.value.find("index")->as_double()));
        });
    }
    Value in_layer(std::initializer_list<std::pair<const char*, Value>> fields) const {
        Value v = obj(fields);
        v.set("layer", Value(graph_.layers.empty() ? std::string() : at(graph_.layers, layer_).name));
        return v;
    }
    Value of_state(const std::string& state_path, std::initializer_list<std::pair<const char*, Value>> fields) const {
        Value v = in_layer(fields);
        v.set("state", Value(state_path));
        return v;
    }
    Value of_tree(std::initializer_list<std::pair<const char*, Value>> fields) const {
        Value v = of_state(pad_path_, fields);
        if (!node_.empty()) v.set("node", Value(node_));
        return v;
    }

    // --- what is shown --------------------------------------------------------------------------------------
    int machine_layer() const {
        const int source = at(graph_.layers, layer_).synced_layer;
        return source != layer_ && holds(graph_.layers, source) ? source : layer_;
    }
    const an::Layer& machines() const { return at(graph_.layers, machine_layer()); }
    bool synced() const { return machine_layer() != layer_; }
    int motion_of(int si) const {
        if (!synced()) return at(machines().states, si).motion;
        const std::vector<int>& own = at(graph_.layers, layer_).synced_motions;
        return holds(own, si) ? at(own, si) : -1;
    }
    std::string below(const std::string& path) const { return path.size() > machines().name.size() ? path.substr(machines().name.size() + 1) : std::string(); }
    std::string state_key(int si) const { return below(at(machines().states, si).path); }
    std::string machine_key(int mi) const { return "machine:" + below(at(machines().machines, mi).path); }
    const an::State* state_at(const std::string& path) const {
        for (const an::State& st : machines().states) if (st.path == path) return &st;
        return nullptr;
    }
    int state_index(const an::State& st) const { return static_cast<int>(&st - machines().states.data()); }
    const an::State* pad_state() const { return pad_path_.empty() ? nullptr : state_at(pad_path_); }
    int pad_tree() const {
        const an::State* st = pad_state();
        int m = st != nullptr ? motion_of(state_index(*st)) : -1;
        if (!holds(graph_.motions, m) || !at(graph_.motions, m).is_tree()) return -1;
        for (std::size_t from = 0; from < node_.size();) {
            const std::size_t end = std::min(node_.find('/', from), node_.size());
            const int child = std::atoi(node_.substr(from, end - from).c_str());
            if (!holds(at(graph_.motions, m).children, child)) return -1;
            m = static_cast<int>(at(at(graph_.motions, m).children, child).motion);
            if (!holds(graph_.motions, m) || !at(graph_.motions, m).is_tree()) return -1;
            from = end + 1;
        }
        return m;
    }
    void choose_graph(const std::string& path) {
        path_ = path;
        state.set("graph", Value(path_));
        layer_ = 0;
        leave();
    }
    void leave() { group_.clear(); pad_path_.clear(); node_.clear(); unpick(); armed_.clear(); pan_x_ = pan_y_ = 0; zoom_ = 1; heard_.clear(); dirty = true; }
    void unpick() { pick().boxes.clear(); pick().wire = {}; pick().part = -1; }
    // an edit from elsewhere may have taken away what the panel shows
    void place_view() {
        machine_ = 0;
        const an::Layer& l = machines();
        for (std::size_t i = 0; i < l.machines.size(); ++i) if (!group_.empty() && l.machines[i].path == group_) machine_ = static_cast<int>(i);
        if (machine_ == 0) group_.clear();
        if (!pad_path_.empty() && pad_tree() < 0) { pad_path_.clear(); node_.clear(); }
        else if (!node_.empty() && pad_tree() < 0) node_.clear();
    }
    std::string hint() const {
        if (live_) return "Changes act on the running figure; the file stays until Keep";
        if (synced()) return "This layer runs the states of " + machines().name + " with clips of its own: drop a clip on a state";
        if (!pad_path_.empty()) return "Drop clips on the pad, drag the puck to try the blend";
        return "Drop a clip for a state, drag from a state's edge for a transition, double-click to open";
    }

    // --- small rows -------------------------------------------------------------------------------------------
    static ui::Element& row(ui::Element& parent, std::string_view label, std::string_view tooltip = {}) {
        ui::Element& r = add_child(parent, "VisualElement", "", "jage-row");
        ui::Element& l = add_child(r, "Label", "", "jage-field__label", label);
        if (!tooltip.empty()) l.set_attribute("tooltip", tooltip);
        return r;
    }
    static ui::Element& text_field(ui::Element& parent, const std::string& name, const std::string& value, std::function<void(const std::string&)> commit) {
        ui::Element& f = add_child(parent, "TextField", name, "jage-grow jage-animgraph-field", value);
        f.set_attribute("is-delayed", "true");
        f.on_change = [value, commit = std::move(commit)](ui::Element& e) { if (std::string(e.text()) != value) commit(std::string(e.text())); };
        return f;
    }
    static ui::Element& number_field(ui::Element& parent, const std::string& name, double value, std::function<void(double)> commit, std::string_view classes = "jage-grow jage-animgraph-field") {
        ui::Element& f = add_child(parent, "TextField", name, classes, number(value));
        f.set_attribute("is-delayed", "true");
        f.on_change = [value, commit = std::move(commit)](ui::Element& e) { double v = 0; if (ui::eval_number_expression(e.text(), value, v) && v != value) commit(v); };
        return f;
    }
    static ui::Element& toggle(ui::Element& parent, const std::string& name, bool value, std::function<void(bool)> commit) {
        ui::Element& t = add_child(parent, "Toggle", name, "");
        t.set_checked(value);
        t.on_change = [commit = std::move(commit)](ui::Element& e) { commit(e.checked()); };
        return t;
    }
    static ui::Element& choice(ui::Element& parent, const std::string& name, const std::vector<std::string>& options, std::size_t selected, std::function<void(std::size_t)> commit) {
        ui::Element& d = add_child(parent, "Dropdown", name, "jage-grow jage-animgraph-field");
        std::string choices;
        for (const std::string& o : options) ui::append_choice(choices, o);
        d.set_attribute("choices", choices);
        d.set_selected_index(selected);
        d.on_change = [count = options.size(), commit = std::move(commit)](ui::Element& e) { if (e.selected_index() < count) commit(e.selected_index()); };
        return d;
    }
    // While the game runs each change of a drag acts and joins one undo step; else the drag is one edit, made when it ends.
    ui::Element& slider(ui::Element& parent, const std::string& name, std::string_view classes, double low, double high, double value, std::function<void(double, bool)> commit) const {
        ui::Element& sl = add_child(parent, "Slider", name, classes);
        sl.set_attribute("low", number(low));
        sl.set_attribute("high", number(high));
        sl.set_value(value);
        struct Hold { bool fresh = false, moved = false; };
        auto hold = std::make_shared<Hold>();
        sl.on_pointer_trickle = [hold, commit](ui::Element& e, ui::PointerEventRef& ev) {
            if (ev.kind == "down") *hold = {true, false};
            if (ev.kind == "up" && std::exchange(hold->moved, false)) commit(e.value(), false);
        };
        sl.on_change = [hold, commit, live = live_](ui::Element& e) {
            const bool held = e.has_pseudo(ui::Pseudo::Active);
            if (held && !live) { hold->moved = true; return; }
            commit(e.value(), held && !std::exchange(hold->fresh, false));
        };
        return sl;
    }
    static ui::Element& title(ui::Element& parent, std::string_view text) {
        ui::Element& head = add_child(parent, "VisualElement", "", "jage-animgraph-head");
        add_child(head, "Label", "", "jage-title jage-grow", text);
        return head;
    }
    static ui::MenuItem item(std::string name, std::string text, std::function<void()> run, bool enabled = true, std::string shortcut = {}) {
        ui::MenuItem m;
        m.name = std::move(name);
        m.text = std::move(text);
        m.shortcut = std::move(shortcut);
        m.enabled = enabled;
        m.run = std::move(run);
        return m;
    }
    static void open_menu(ui::Element& from, float x, float y, std::vector<ui::MenuItem> items) { if (ui::Document* doc = from.document()) doc->menu().open_at(x, y, std::move(items)); }
    static void open_menu(ui::Element& from, std::vector<ui::MenuItem> items) { const ui::Rect r = from.box().world; open_menu(from, r.x, r.y + r.height, std::move(items)); }

    // --- the bar -----------------------------------------------------------------------------------------------
    void toolbar(Session& s, ui::Element& root, const std::vector<std::string>& files) {
        ui::Element& bar = add_child(root, "VisualElement", "animgraph-bar", "jage-toolbar");
        if (!files.empty()) {
            const auto i = static_cast<std::size_t>(std::ranges::find(files, path_) - files.begin());
            choice(bar, "animgraph-file", files, i, [this, files](std::size_t n) { choose_graph(files[n]); });
        }
        add_icon_text_button(bar, "animgraph-new", Icon::Plus, "New Graph", "New Animator Graph").on_click = [this, &s, files](ui::Element&) {
            int n = 1;
            std::string path;
            do path = "animation/Graph" + std::to_string(n++) + ".animgraph.json"; while (std::ranges::find(files, path) != files.end());
            const CommandResult r = s.run("anim.graph.new", obj({{"path", Value(path)}}));
            status_ = r.ok ? std::string() : r.error;
            if (r.ok) choose_graph(path);
            dirty = true;
        };
        if (files.empty()) return;
        use_on_selected(s, bar);
        add_icon_button(bar, "animgraph-undo", Icon::Undo, "Undo Animation Edit").on_click = [this, &s](ui::Element&) { (void)run(s, "anim.undo", Value(Object{})); };
        add_icon_button(bar, "animgraph-redo", Icon::Redo, "Redo Animation Edit").on_click = [this, &s](ui::Element&) { (void)run(s, "anim.redo", Value(Object{})); };
        if (!s.playing()) return;
        if (figures_.size() > 1) {
            std::vector<std::string> names;
            std::size_t now = 0;
            for (std::size_t i = 0; i < figures_.size(); ++i) { names.push_back(figures_[i].second); if (figures_[i].first == figure_) now = i; }
            choice(bar, "animgraph-figure", names, now, [this](std::size_t n) { if (n < figures_.size()) figure_ = figures_[n].first; dirty = true; });
        }
        const bool waits = graph_waits_for_keep(s, path_);
        ui::Element& keep = add_child(bar, "Button", "animgraph-keep", "", "Keep");
        keep.set_attribute("tooltip", "Writes the changes made while the game runs into the graph's file");
        keep.set_enabled(waits);
        keep.on_click = [this, &s](ui::Element&) { (void)run(s, "anim.graph.keep", Value(Object{})); };
        ui::Element& discard = add_child(bar, "Button", "animgraph-discard", "", "Discard");
        discard.set_attribute("tooltip", "The running figure goes back to the graph of the file");
        discard.set_enabled(waits);
        discard.on_click = [this, &s](ui::Element&) { (void)run(s, "anim.graph.discard", Value(Object{})); };
    }

    // Gives the open graph to the selected figure.
    void use_on_selected(Session& s, ui::Element& bar) {
        if (s.playing() || s.assets() == nullptr || s.active() == nullptr) return;
        const scene::LocalId id = s.primary();
        const scene::Entity* figure = s.active()->doc->find(id);
        const auto graph = s.assets()->find_path(path_);
        if (figure == nullptr || graph == nullptr) return;
        const auto animator = figure->components.find("Animator");
        if (animator == figure->components.end()) return;
        const Value* has = animator->second.find("graph");
        const bool uses = has != nullptr && has->type() == Type::String && has->as_string() == graph->id.str();
        ui::Element& use = add_child(bar, "Button", "animgraph-use", "jage-animgraph-use", "Use on " + figure->name);
        use.set_enabled(!uses);
        use.set_attribute("tooltip", uses ? figure->name + " plays this graph" : "The Animator of " + figure->name + " plays this graph from now on");
        use.on_click = [this, &s, id = id.str(), graph = graph->id.str()](ui::Element&) {
            const CommandResult r = s.run("property.set", obj({{"id", Value(id)}, {"type", Value("Animator")}, {"field", Value("graph")}, {"value", Value(graph)}}));
            status_ = r.ok ? std::string() : r.error;
            dirty = true;
        };
    }

    // --- the left side ------------------------------------------------------------------------------------------
    void layers(Session& s, ui::Element& side) {
        ui::Element& head = title(side, "Layers");
        add_icon_button(head, "animgraph-layer-add", Icon::Plus, "Add Animator Layer").on_click = [this, &s](ui::Element&) {
            const std::string name = free_name("Layer", [&](const std::string& n) { return std::ranges::find(graph_.layers, n, &an::Layer::name) == graph_.layers.end(); });
            if (run(s, "anim.graph.add_layer", obj({{"name", Value(name)}})).ok) { layer_ = static_cast<int>(graph_.layers.size()); leave(); }
        };
        for (std::size_t i = 0; i < graph_.layers.size(); ++i) {
            const an::Layer& l = graph_.layers[i];
            const std::string n = std::to_string(i);
            const int li = static_cast<int>(i);
            ui::Element& r = add_child(side, "VisualElement", "animgraph-layer-" + n, li == layer_ ? "jage-animgraph-layer jage-animgraph-layer--on" : "jage-animgraph-layer");
            ui::Element& eye = add_icon_button(r, "animgraph-layer-eye-" + n, l.enabled ? Icon::Eye : Icon::EyeOff, i == 0 ? "The base layer always plays" : l.enabled ? "Turn the layer off" : "Turn the layer on");
            eye.set_enabled(i != 0);
            eye.on_click = [this, &s, li](ui::Element&) { (void)run(s, "anim.graph.set_layer", obj({{"layer", num(li)}, {"enabled", Value(!at(graph_.layers, li).enabled)}})); };
            add_child(r, "Label", "animgraph-layer-name-" + n, l.enabled ? "jage-animgraph-name" : "jage-animgraph-name jage-dim", l.name);
            if (i != 0) slider(r, "animgraph-layer-weight-" + n, "jage-animgraph-weight", 0, 1, static_cast<double>(l.weight), [this, &s, li](double v, bool merge) {
                (void)run(s, "anim.graph.set_layer", obj({{"layer", num(li)}, {"weight", num(std::round(v * 100) / 100)}, {"merge", Value(merge)}}));
            }).set_attribute("tooltip", "Weight " + percent(l.weight));
            ui::Element& figure = add_child(r, "Canvas", "animgraph-layer-figure-" + n, "jage-animgraph-figure");
            figure.set_attribute("tooltip", body_title(l.body));
            figure.on_paint = [this, li](ui::Element& e, ui::DrawList& out, const ui::Rect&) { if (holds(graph_.layers, li)) paint_figure(out, e.box().world, at(graph_.layers, li).body, at(graph_.layers, li).enabled); };
            r.on_click = [this, li](ui::Element&) { if (layer_ != li) { layer_ = li; leave(); } };
            if (i != 0) r.on_drag_start = [li, name = l.name](ui::Element&, ui::DragData& d) { d.type = "anim.layer"; d.items = {std::to_string(li)}; d.label = name; return true; };
            const auto place = [li](ui::Element& e, float y) { return li == 0 || y > e.box().world.y + e.box().world.height / 2 ? ui::DropPlace::After : ui::DropPlace::Before; };
            r.on_drag_over = [place](ui::Element& e, ui::DragEvent& ev) {
                if (ev.data.type != "anim.layer") return;
                ev.accepted = true;
                ev.place = place(e, ev.y);
                ev.verb = "Move the layer here";
            };
            r.on_drop = [this, &s, li, place](ui::Element& e, ui::DragEvent& ev) {
                if (ev.data.type != "anim.layer") return;
                const int from = std::atoi(ev.data.items.front().c_str());
                int to = place(e, ev.y) == ui::DropPlace::After ? li + 1 : li;
                if (from < to) --to;
                if (to == from) return;
                if (run(s, "anim.graph.move_layer", obj({{"layer", num(from)}, {"to", num(to)}})).ok) follow_layer(from, to);
            };
        }
        layer_details(s, side);
    }
    // the chosen layer stays the chosen one when another moves past it
    void follow_layer(int from, int to) {
        if (layer_ == from) layer_ = to;
        else if (from < layer_ && to >= layer_) --layer_;
        else if (from > layer_ && to <= layer_) ++layer_;
    }
    template <typename F> static std::string free_name(const std::string& base, F&& is_free) {
        std::string name = base;
        for (int n = 2; !is_free(name); ++n) name = base + " " + std::to_string(n);
        return name;
    }
    // The parts of the body something works on: a list of the usual ones, and the figure whose parts a click switches.
    void body_choice(ui::Element& box, const std::string& label, const std::string& list, const std::string& picture, const Body& body, bool enabled, const std::function<void(Value)>& commit) {
        static const std::vector<std::pair<std::string, std::vector<std::string_view>>> presets{
            {"Whole Body", {}}, {"Upper Body", {"spine", "head", "left_arm", "right_arm", "left_fingers", "right_fingers"}}, {"Lower Body", {"hips", "left_leg", "right_leg"}},
            {"Arms", {"left_arm", "right_arm", "left_fingers", "right_fingers"}}, {"Left Arm", {"left_arm", "left_fingers"}}, {"Right Arm", {"right_arm", "right_fingers"}}, {"Head", {"head"}}};
        std::vector<std::string> names;
        std::size_t now = presets.size();
        for (std::size_t i = 0; i < presets.size(); ++i) {
            names.push_back(presets[i].first);
            if (std::set<std::string_view>(presets[i].second.begin(), presets[i].second.end()) == std::set<std::string_view>(body.begin(), body.end())) now = i;
        }
        names.emplace_back("Chosen Parts");
        const auto give = [commit](const std::vector<std::string_view>& parts) { Array a; for (const std::string_view p : parts) a.emplace_back(std::string(p)); commit(Value(std::move(a))); };
        choice(row(box, label, "The parts of the body it shows on"), list, names, now, [give](std::size_t i) { if (i < presets.size()) give(presets[i].second); });
        ui::Element& shape = add_child(box, "Canvas", picture, "jage-animgraph-body");
        shape.set_attribute("tooltip", body_title(body));
        shape.on_paint = [this, body, enabled](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint_figure(out, e.box().world, body, enabled, part_); };
        shape.on_pointer = [this, body, give](ui::Element& e, const ui::PointerEventRef& ev) {
            const std::string_view part = part_at(e.box().world, ev.x, ev.y);
            if (ev.kind == "move" && part != part_) { part_ = part; e.mark_paint_dirty(); }
            if (ev.kind != "down" || ev.button != static_cast<int>(ui::PointerButton::Left) || part.empty()) return;
            std::vector<std::string_view> parts;
            for (const std::string_view p : an::body_parts()) if (on_body(body, p) != (p == part)) parts.push_back(p);
            if (!parts.empty()) give(parts);  // the last part stays: no part at all would read as the whole body
        };
        shape.on_hover = [this](ui::Element& e, bool in) { if (!in && !part_.empty()) { part_ = {}; e.mark_paint_dirty(); } };
    }
    void layer_details(Session& s, ui::Element& side) {
        const an::Layer& l = at(graph_.layers, layer_);
        const auto set = [this, &s](std::initializer_list<std::pair<const char*, Value>> fields) { (void)run(s, "anim.graph.set_layer", in_layer(fields)); };
        ui::Element& box = add_child(side, "VisualElement", "animgraph-layer-detail", "jage-animgraph-card");
        text_field(row(box, "Name"), "animgraph-layer-rename", l.name, [this, &s, from = l.name](const std::string& v) { rename_layer(s, from, v); });
        if (layer_ == 0) return;
        ui::Element& w = row(box, "Weight", "How strongly the layer shows over the ones before it");
        slider(w, "animgraph-layer-weight", "jage-grow", 0, 1, static_cast<double>(l.weight), [this, &s](double v, bool merge) {
            (void)run(s, "anim.graph.set_layer", in_layer({{"weight", num(std::round(v * 100) / 100)}, {"merge", Value(merge)}}));
        });
        number_field(w, "animgraph-layer-weight-value", static_cast<double>(l.weight), [set](double v) { set({{"weight", num(v)}}); }, "jage-animgraph-number");
        choice(row(box, "Blending", "Override takes the place of the layers before it, Additive goes on top of them"), "animgraph-layer-blending", {"Override", "Additive"}, l.blending == an::LayerBlending::Additive ? 1 : 0,
               [set](std::size_t i) { set({{"blending", Value(i == 1 ? "additive" : "override")}}); });
        body_choice(box, "Mask", "animgraph-layer-mask", "animgraph-layer-body", l.body, l.enabled, [set](Value parts) { set({{"body", std::move(parts)}}); });
        std::vector<std::string> sources{"None"};
        std::size_t source = 0;
        for (int i = 0; i < layer_; ++i) if (at(graph_.layers, i).synced_layer < 0) { sources.push_back(at(graph_.layers, i).name); if (l.synced_layer == i) source = sources.size() - 1; }
        choice(row(box, "Sync", "Runs the states of another layer with clips of its own"), "animgraph-layer-sync", sources, source, [this, set, sources](std::size_t i) { set({{"synced_layer", Value(i == 0 ? std::string() : sources[i])}}); leave(); });
        if (l.synced_layer >= 0) toggle(row(box, "Sync Timing", "The lengths of this layer's clips count in the timing"), "animgraph-layer-timing", l.sync_timing, [set](bool on) { set({{"sync_timing", Value(on)}}); });
        add_icon_text_button(box, "animgraph-layer-remove", Icon::Trash, "Remove Layer", "Remove Animator Layer").on_click = [this, &s](ui::Element&) { if (run(s, "anim.graph.remove_layer", in_layer({})).ok) { layer_ = std::max(0, layer_ - 1); leave(); } };
    }
    void parameters(Session& s, ui::Element& side) {
        ui::Element& head = title(side, "Parameters");
        add_icon_button(head, "animgraph-parameter-add", Icon::Plus, "Add Animator Parameter").on_click = [this, &s](ui::Element& e) {
            std::vector<ui::MenuItem> items;
            for (const auto& [type, text] : {std::pair<const char*, const char*>{"float", "Float"}, {"int", "Int"}, {"bool", "Bool"}, {"trigger", "Trigger"}})
                items.push_back(item(std::string("parameter-") + type, text, [this, &s, kind = std::string(type), base = std::string("New ") + text] {
                    const std::string name = free_name(base, [&](const std::string& n) { return graph_.parameter(n) < 0; });
                    (void)run(s, "anim.graph.add_parameter", obj({{"name", Value(name)}, {"type", Value(kind)}}));
                }));
            open_menu(e, std::move(items));
        };
        for (std::size_t i = 0; i < graph_.parameters.size(); ++i) {
            const an::Parameter& p = graph_.parameters[i];
            const std::string n = std::to_string(i), name = p.name;
            ui::Element& r = add_child(side, "VisualElement", "animgraph-parameter-" + n, "jage-animgraph-parameter");
            text_field(r, "animgraph-parameter-name-" + n, p.name, [this, &s, name](const std::string& v) { (void)run(s, "anim.graph.set_parameter", obj({{"name", Value(name)}, {"new_name", Value(v)}})); });
            const auto give = [this, &s, name](double v) { give_parameter(s, name, v); };
            if (p.type == an::ParameterType::Bool) toggle(r, "animgraph-parameter-value-" + n, p.default_value != 0, [give](bool on) { give(on ? 1 : 0); });
            else if (p.type == an::ParameterType::Trigger) {
                ui::Element& fire = add_child(r, "Button", "animgraph-parameter-value-" + n, "", "Fire");
                fire.set_enabled(live_);
                fire.set_attribute("tooltip", live_ ? "Fires the trigger on the running figure" : "Fires while the game runs");
                fire.on_click = [give](ui::Element&) { give(1); };
            } else number_field(r, "animgraph-parameter-value-" + n, static_cast<double>(p.default_value), [give, whole = p.type == an::ParameterType::Int](double v) { give(whole ? std::round(v) : v); }, "jage-animgraph-number");
            add_icon_button(r, "animgraph-parameter-remove-" + n, Icon::Trash, "Remove Animator Parameter").on_click = [this, &s, name](ui::Element&) { (void)run(s, "anim.graph.remove_parameter", obj({{"name", Value(name)}})); };
        }
    }
    // the running figure's value while the game runs, else the default
    void give_parameter(Session& s, const std::string& name, double v) {
        if (!live_) { (void)run(s, "anim.graph.set_parameter", obj({{"name", Value(name)}, {"default", num(v)}})); return; }
        const CommandResult r = s.run("anim.set", obj({{"entity", num(static_cast<double>(figure_.id()))}, {"parameter", Value(name)}, {"value", num(v)}}));
        if (!r.ok) { status_ = r.error; dirty = true; }
    }
    const std::vector<ClipRow>& project_clips(Session& s) {
        if (s.assets() == nullptr) { clips_.clear(); return clips_; }
        const assets::Database::Contents of = s.assets()->contents();
        if (of.revision == clips_of_ && clips_project_ == s.project_revision()) return clips_;
        clips_of_ = of.revision;
        clips_project_ = s.project_revision();
        clips_.clear();
        clip_names_.clear();
        for (const auto& record : of.records) {
            if (record == nullptr) continue;
            const std::string file(platform::file_name(record->path));
            if (file.ends_with(".clip.json")) {
                clips_.push_back({record->path, {}, file.substr(0, file.size() - 10), record->id.str()});
                clip_names_[record->id.str()] = clips_.back().label;
                continue;
            }
            for (const assets::SubAsset& sub : record->subassets) if (sub.name.starts_with("clip:")) {
                clips_.push_back({record->path, sub.name.substr(5), sub.name.substr(5), sub.id.str()});
                clip_names_[sub.id.str()] = clips_.back().label;
            }
        }
        std::ranges::sort(clips_, {}, [](const ClipRow& c) { return std::tie(c.label, c.path); });
        return clips_;
    }
    // The kinds of parts a state can carry: drag one onto a state.
    static void parts(Session&, ui::Element& side) {
        title(side, "Parts").set_attribute("tooltip", "What changes how the figure moves while a state plays: drag one onto a state");
        const auto all = an::move_part_kinds().all();
        for (const an::MovePartKind& k : all) {
            if (!k.on_state) continue;
            ui::Element& r = add_child(side, "Label", "animgraph-kind-" + std::string(k.name), "jage-animgraph-clip", k.title);
            r.set_picking(true);
            r.set_attribute("tooltip", std::string(k.doc));
            r.on_drag_start = [&k](ui::Element&, ui::DragData& d) { d.type = "anim.part"; d.items = {std::string(k.name)}; d.label = std::string(k.title); return true; };
        }
    }
    // What a part does, in a word: its clip, its event or the first number that is not the usual one.
    std::string part_text(const an::MovePart& p) const {
        if (p.kind == nullptr) return "Unknown part";
        std::string more;
        const Value brief = an::part_to_json(p);
        for (const auto& [key, v] : brief.as_object()) {
            if (key == "kind" || key == "from" || key == "while" || key == "only_without_takes" || key == "enabled" || !more.empty()) continue;
            if (v.type() == Type::String) {
                const auto named = clip_names_.find(v.as_string());
                more = named != clip_names_.end() ? named->second : is_asset_id(v.as_string()) ? readable_label(key) : v.as_string();
            } else if (v.is_number()) more = readable_label(key) + " " + number(v.as_double());
            else if (v.type() == Type::Array && !v.as_array().empty() && v.as_array().front().type() == Type::String) more = v.as_array().front().as_string();
            else more = readable_label(key);
        }
        return std::string(p.kind->title) + (more.empty() ? "" : ": " + more);
    }
    const std::vector<an::MovePart>* parts_of(const Node& n) const { return n.kind == Node::Kind::State && holds(machines().states, n.index) ? &at(machines().states, n.index).parts : nullptr; }
    // The part of a box under a point, -1 for none; `eye`: over its switch.
    static int part_at_point(const Node& n, float x, float y, bool& eye) {
        const float top = y - n.y - kPartsTop;
        eye = x - n.x < 24;
        const int i = top < 0 ? -1 : static_cast<int>(top / kPartRow);
        return i < n.parts && x >= n.x + 3 && x < n.x + n.w - 3 ? i : -1;
    }
    Value of_part(const std::string& state_path, int index, std::initializer_list<std::pair<const char*, Value>> fields) const {
        Value v = of_state(state_path, fields);
        v.set("index", num(index));
        return v;
    }
    void part_rows(ui::Element& box, const Node& n) const {
        const std::vector<an::MovePart>* all = parts_of(n);
        for (int i = 0; all != nullptr && i < n.parts; ++i) {
            const an::MovePart& p = at(*all, i);
            std::string classes = "jage-animgraph-part";
            if (chosen(n.key) && pick().boxes.size() == 1 && pick().part == i) classes += " jage-animgraph-layer--on";
            if (!p.enabled || p.kind == nullptr) classes += " jage-animgraph-part--off";
            ui::Element& r = add_child(box, "VisualElement", "ag-part-" + n.key + "-" + std::to_string(i), classes);
            char css[64];
            std::snprintf(css, sizeof css, "top: %.0fpx; height: %.0fpx;", static_cast<double>(kPartsTop + kPartRow * static_cast<float>(i)), static_cast<double>(kPartRow));
            r.set_inline_style(css);
            add_icon(r, p.enabled ? Icon::Eye : Icon::EyeOff, "jage-animgraph-part__eye");
            add_child(r, "Label", "", "jage-animgraph-name", part_text(p));
        }
    }
    void clips(Session& s, ui::Element& side) {
        title(side, "Clips");
        ui::Element& search = add_child(side, "VisualElement", "", "jage-search jage-animgraph-search");
        ui::Element& find = add_child(search, "TextField", "animgraph-clip-search", "jage-search__field jage-grow", search_);
        add_icon(search, Icon::Search, "jage-search__icon");
        find.set_attribute("tooltip", "Search clips by name or file");
        find.on_text_changed = [this](ui::Element& e) { search_ = e.text(); dirty = true; };
        std::string folded = search_;
        const auto fold = [](std::string& t) { for (char& c : t) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); };
        fold(folded);
        constexpr std::size_t kRows = 100;
        std::size_t shown = 0, more = 0;
        const std::vector<ClipRow>& all = project_clips(s);
        for (std::size_t i = 0; i < all.size(); ++i) {
            const ClipRow& c = all[i];
            std::string text = c.label + " " + c.path;
            fold(text);
            if (!folded.empty() && text.find(folded) == std::string::npos) continue;
            if (shown++ >= kRows) { ++more; continue; }
            const bool heard = !heard_.empty() && heard_ == c.id;
            ui::Element& r = add_child(side, "Label", "animgraph-clip-" + std::to_string(i), heard ? "jage-animgraph-clip jage-animgraph-layer--on" : "jage-animgraph-clip", c.label);
            r.set_picking(true);
            r.set_attribute("tooltip", c.path + "\nClick to see it, drag it onto the canvas");
            r.on_click = [this, id = c.id, label = c.label](ui::Element&) { heard_ = heard_ == id ? std::string() : id; heard_name_ = label; dirty = true; };
            r.on_drag_start = [c](ui::Element&, ui::DragData& d) { d.type = "anim.clip"; d.items = {c.path, c.take}; d.label = c.label; return true; };
        }
        if (more != 0) add_child(side, "Label", "", "jage-dim", "and " + std::to_string(more) + " more: search to see them");
        if (all.empty()) add_child(side, "Label", "", "jage-hint", "Import a model with animations, its clips appear here");
    }

    // --- the way to what the middle shows ------------------------------------------------------------------------
    void crumbs(ui::Element& parent) {
        ui::Element& bar = add_child(parent, "VisualElement", "animgraph-crumbs", "jage-animgraph-crumbs");
        int n = 0;
        const auto crumb = [&](const std::string& text, bool last, std::function<void()> go) {
            if (n != 0) add_icon(bar, Icon::ChevronRight, "jage-animgraph-crumb-sep");
            ui::Element& b = add_child(bar, "Button", "animgraph-crumb-" + std::to_string(n++), last ? "jage-animgraph-crumb jage-animgraph-crumb--on" : "jage-animgraph-crumb", text);
            b.on_click = [go = std::move(go)](ui::Element&) { go(); };
        };
        std::vector<int> way;
        for (int m = machine_; m >= 0; m = at(machines().machines, m).parent) way.insert(way.begin(), m);
        for (std::size_t i = 0; i < way.size(); ++i) {
            const an::Machine& m = at(machines().machines, way[i]);
            crumb(i == 0 ? at(graph_.layers, layer_).name : m.name, pad_path_.empty() && i + 1 == way.size(), [this, to = i == 0 ? std::string() : m.path] { leave(); group_ = to; });
        }
        if (const an::State* st = pad_state()) {
            crumb(st->name, node_.empty(), [this] { node_.clear(); pick().clip = -1; dirty = true; });
            for (std::size_t from = 0; from < node_.size();) {
                const std::size_t end = std::min(node_.find('/', from), node_.size());
                crumb("Blend Tree " + node_.substr(from, end - from), end == node_.size(), [this, to = node_.substr(0, end)] { node_ = to; pick().clip = -1; dirty = true; });
                from = end + 1;
            }
        }
    }

    // --- the states --------------------------------------------------------------------------------------------------
    const Value* placed(const std::string& key) const {
        const Value* all = state.find("layout");
        const Value* p = all != nullptr ? all->find(path_ + "/" + machines().name + "/" + key) : nullptr;
        return p != nullptr && p->type() == Type::Array && p->as_array().size() == 2 ? p : nullptr;
    }
    void place(const std::string& key, float x, float y) {
        Value all = state.find("layout") != nullptr ? *state.find("layout") : Value(Object{});
        all.set(path_ + "/" + machines().name + "/" + key, Value(Array{num(std::round(static_cast<double>(x))), num(std::round(static_cast<double>(y)))}));
        state.set("layout", std::move(all));
    }
    // A new box in the middle of a point, or as near to it as it lies on no other box.
    void place_new(const std::string& key, float px, float py, const std::vector<std::string>& gone = {}) {
        constexpr float kWide = 160, kHigh = 46, kGap = 20;
        std::vector<float> xs{px - kWide / 2}, ys{py - kHigh / 2};
        const auto lies = [&](const Node& n) { return n.key != key && std::ranges::find(gone, n.key) == gone.end(); };
        for (const Node& n : nodes_) if (lies(n)) { xs.insert(xs.end(), {n.x + n.w + kGap, n.x - kWide - kGap}); ys.insert(ys.end(), {n.y + n.h + kGap, n.y - kHigh - kGap}); }
        float best = std::numeric_limits<float>::max(), bx = xs[0], by = ys[0];
        for (const float x : xs) for (const float y : ys) {
            const float away = (x - xs[0]) * (x - xs[0]) + (y - ys[0]) * (y - ys[0]);
            if (away < best && std::ranges::none_of(nodes_, [&](const Node& n) { return lies(n) && x < n.x + n.w && n.x < x + kWide && y < n.y + n.h && n.y < y + kHigh; })) { best = away; bx = x; by = y; }
        }
        place(key, bx, by);
    }
    void rename_layer(Session& s, const std::string& from, const std::string& to) {
        if (!run(s, "anim.graph.set_layer", in_layer({{"name", Value(to)}})).ok) return;
        const auto follow = [&](std::string& path) { if (path == from || path.starts_with(from + ".")) path.replace(0, from.size(), to); };
        follow(group_);
        follow(pad_path_);
        const Value* all = state.find("layout");
        if (all == nullptr) return;
        Value next = *all;
        const std::string old = path_ + "/" + from + "/";
        for (const auto& [key, place] : all->as_object()) if (key.starts_with(old)) next.set(path_ + "/" + to + "/" + key.substr(old.size()), place);
        state.set("layout", std::move(next));
    }
    // a renamed or moved state keeps its place
    void carry_place(const std::string& from, const std::string& to) {
        if (const Value* p = placed(from)) place(to, static_cast<float>(p->as_array()[0].as_double()), static_cast<float>(p->as_array()[1].as_double()));
    }
    std::string special(std::string_view what) const { return "(" + std::string(what) + ")" + (machine_ == 0 ? std::string() : below(at(machines().machines, machine_).path)); }

    int node_of(int target) const {  // a state, or -2 - machine: its box in this view, the one of the machine around it, or the way up
        int m = -1;
        if (target >= 0) {
            m = at(machines().states, target).machine;
            if (m == machine_) return find_node(Node::Kind::State, target);
        } else if (target <= -2) {
            m = -2 - target;
            if (m == machine_) return find_node(Node::Kind::Entry, -1);
        }
        for (; m >= 0; m = at(machines().machines, m).parent) if (at(machines().machines, m).parent == machine_) return find_node(Node::Kind::Machine, m);
        return find_node(Node::Kind::Up, -1);
    }
    int find_node(Node::Kind kind, int index) const {
        for (std::size_t i = 0; i < nodes_.size(); ++i) if (nodes_[i].kind == kind && (index < 0 || nodes_[i].index == index)) return static_cast<int>(i);
        return -1;
    }
    int find_node(const std::string& key) const {
        for (std::size_t i = 0; i < nodes_.size(); ++i) if (nodes_[i].key == key) return static_cast<int>(i);
        return -1;
    }
    std::string name_of(int target, const an::Transition& t) const {
        return t.exit ? "Exit" : target >= 0 ? at(machines().states, target).name : target <= -2 ? at(machines().machines, -2 - target).name : t.destination.empty() ? std::string("nothing") : t.destination + " (missing)";
    }
    void link(int from, int to, Link l) {
        if (from < 0 || to < 0) return;
        for (Wire& w : wires_) if (!w.entry && w.from == from && w.to == to) { w.links.push_back(std::move(l)); return; }
        wires_.push_back({from, to, false, {std::move(l)}});
    }
    void lay_out() {
        nodes_.clear();
        wires_.clear();
        const an::Layer& l = machines();
        const an::Machine& view = at(l.machines, machine_);
        const auto add = [&](Node::Kind kind, int index, std::string key, float w, float h) { nodes_.push_back({kind, index, std::move(key), 0, 0, w, h}); };
        add(Node::Kind::Entry, -1, special("entry"), 110, 28);
        add(Node::Kind::Any, -1, special("any"), 110, 28);
        if (machine_ != 0) add(Node::Kind::Up, -1, special("up"), 110, 28);
        add(Node::Kind::Exit, -1, special("exit"), 110, 28);
        for (const int si : view.states) {
            const std::size_t carried = synced() ? 0 : at(l.states, si).parts.size();
            add(Node::Kind::State, si, state_key(si), 160, carried == 0 ? 46 : kPartsTop + kPartRow * static_cast<float>(carried) + 5);
            nodes_.back().parts = static_cast<int>(carried);
        }
        for (const int mi : view.machines) add(Node::Kind::Machine, mi, machine_key(mi), 160, 46);
        const int exit = find_node(Node::Kind::Exit, -1);
        const auto links = [&](int from, const std::vector<an::Transition>& ts, const std::string& name, const std::string& source, const std::string& machine) {
            for (std::size_t i = 0; i < ts.size(); ++i) {
                // out of a machine inside: its own business but where it ends outside of it
                const int to = ts[i].exit ? exit : ts[i].target == -1 ? -1 : node_of(ts[i].target);
                if (from == to && !(from >= 0 && nodes_[static_cast<std::size_t>(from)].kind == Node::Kind::State)) continue;
                link(from, to, {name, machine, source, name_of(ts[i].target, ts[i]), static_cast<int>(i)});
            }
        };
        if (view.default_state >= 0) if (const int to = node_of(view.default_state); to >= 0) wires_.push_back({find_node(Node::Kind::Entry, -1), to, true, {}});
        links(find_node(Node::Kind::Entry, -1), view.entry, "entry", "Entry", view.path);
        links(find_node(Node::Kind::Any, -1), view.any_state, "any", "Any State", view.path);
        for (std::size_t si = 0; si < l.states.size(); ++si) {
            const int from = node_of(static_cast<int>(si));
            if (from < 0) continue;
            const bool here = l.states[si].machine == machine_;
            // the exit of a machine inside is not this one's
            std::vector<an::Transition> outside;
            if (here) links(from, l.states[si].transitions, l.states[si].path, l.states[si].name, {});
            else for (std::size_t i = 0; i < l.states[si].transitions.size(); ++i) {
                const an::Transition& t = l.states[si].transitions[i];
                const int to = t.exit || t.target == -1 ? -1 : node_of(t.target);
                if (to >= 0 && to != from) link(from, to, {l.states[si].path, {}, l.states[si].name, name_of(t.target, t), static_cast<int>(i)});
            }
        }
        for (const auto& [c, ts] : view.machine_transitions) links(find_node(Node::Kind::Machine, c), ts, at(l.machines, c).path, at(l.machines, c).name, {});
        arrange();
    }
    // Boxes nobody placed yet stand in columns by the way from the entry, and stay where they stand from then on.
    void arrange() {
        std::vector<int> depth(nodes_.size(), -1);
        std::vector<int> queue;
        const auto reach = [&](int start, int at_depth) {
            if (start < 0 || depth[static_cast<std::size_t>(start)] >= 0 || nodes_[static_cast<std::size_t>(start)].kind > Node::Kind::Machine) return;
            depth[static_cast<std::size_t>(start)] = at_depth;
            queue = {start};
            for (std::size_t q = 0; q < queue.size(); ++q) for (const Wire& w : wires_) {
                if (w.from != queue[q] || nodes_[static_cast<std::size_t>(w.to)].kind > Node::Kind::Machine || depth[static_cast<std::size_t>(w.to)] >= 0) continue;
                depth[static_cast<std::size_t>(w.to)] = depth[static_cast<std::size_t>(queue[q])] + 1;
                queue.push_back(w.to);
            }
        };
        for (const Wire& w : wires_) if (w.entry) reach(w.to, 0);
        for (const Wire& w : wires_) if (nodes_[static_cast<std::size_t>(w.from)].kind == Node::Kind::Any) reach(w.to, 1);
        for (std::size_t i = 0; i < nodes_.size(); ++i) reach(static_cast<int>(i), 0);
        const float top = machine_ != 0 ? 72.0f : 0.0f;  // the way up stands over the entry
        std::map<int, int> rows;
        int last = 0;
        const auto free = [&](const Node& n, std::size_t self) {
            for (std::size_t j = 0; j < nodes_.size(); ++j) if (j != self && nodes_[j].x > 0 && std::fabs(nodes_[j].x - n.x) < 150 && std::fabs(nodes_[j].y - n.y) < 56) return false;
            return true;
        };
        for (Node& n : nodes_) if (const Value* p = placed(n.key)) { n.x = static_cast<float>(p->as_array()[0].as_double()); n.y = static_cast<float>(p->as_array()[1].as_double()); }
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const int column = std::max(0, depth[i]);
            if (nodes_[i].kind <= Node::Kind::Machine) last = std::max(last, column);
            const int in_column = nodes_[i].kind <= Node::Kind::Machine ? rows[column]++ : 0;
            if (placed(nodes_[i].key) != nullptr || nodes_[i].kind > Node::Kind::Machine) continue;
            nodes_[i].x = 180 + static_cast<float>(column) * 220;
            nodes_[i].y = top + 24 + static_cast<float>(in_column) * 72;
            while (!free(nodes_[i], i)) nodes_[i].y += 72;
            place(nodes_[i].key, nodes_[i].x, nodes_[i].y);
        }
        for (Node& n : nodes_) if (n.kind > Node::Kind::Machine && placed(n.key) == nullptr) {
            n.x = n.kind == Node::Kind::Exit ? 180 + static_cast<float>(last + 1) * 220 : 24;
            n.y = n.kind == Node::Kind::Any ? top + 105 : n.kind == Node::Kind::Up ? 33 : top + 33;
            place(n.key, n.x, n.y);
        }
    }
    static std::string box_name(const Node& n) { return n.kind == Node::Kind::State ? "ag-state-" + n.key : "ag-" + n.key; }
    void style(ui::Element& box, const Node& n, float dx = 0, float dy = 0) const {
        char css[128];
        std::snprintf(css, sizeof css, "left: %.0fpx; top: %.0fpx; width: %.0fpx; height: %.0fpx;", static_cast<double>(n.x + dx), static_cast<double>(n.y + dy), static_cast<double>(n.w), static_cast<double>(n.h));
        box.set_inline_style(css);
    }
    void style_surface(ui::Element& surface) const {
        char css[160];
        std::snprintf(css, sizeof css, "left: %.1fpx; top: %.1fpx; scale: %.4f %.4f;", static_cast<double>(pan_x_), static_cast<double>(pan_y_), static_cast<double>(zoom_), static_cast<double>(zoom_));
        surface.set_inline_style(css);
    }
    std::pair<float, float> on_surface(const ui::Element& c, float px, float py) const {
        const ui::Rect r = c.box().world;
        return {(px - r.x - pan_x_) / zoom_, (py - r.y - pan_y_) / zoom_};
    }
    // All boxes in the picture, never larger than they are.
    void frame_all(ui::Element& c) {
        if (nodes_.empty()) return;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (const Node& n : nodes_) { x0 = std::min(x0, n.x); y0 = std::min(y0, n.y); x1 = std::max(x1, n.x + n.w); y1 = std::max(y1, n.y + n.h); }
        const ui::Rect r = c.box().world;
        zoom_ = std::clamp(std::min((r.width - 32) / std::max(1.0f, x1 - x0), (r.height - 32) / std::max(1.0f, y1 - y0)), 0.2f, 1.0f);
        pan_x_ = (r.width - (x0 + x1) * zoom_) / 2;
        pan_y_ = (r.height - (y0 + y1) * zoom_) / 2;
        place_boxes(c);
    }
    void zoom_at(ui::Element& c, float px, float py, float by) {
        const ui::Rect r = c.box().world;
        const auto [x, y] = on_surface(c, px, py);
        zoom_ = std::clamp(zoom_ * by, 0.2f, 2.0f);
        pan_x_ = px - r.x - x * zoom_;
        pan_y_ = py - r.y - y * zoom_;
        place_boxes(c);
    }
    std::string plays(int motion) const {
        if (!holds(graph_.motions, motion)) return "No clip";
        const an::Motion& m = at(graph_.motions, motion);
        if (m.is_tree()) return "Blend Tree, " + std::to_string(m.children.size()) + (m.children.size() == 1 ? " clip" : " clips");
        const auto named = clip_names_.find(m.clip);
        return named != clip_names_.end() ? named->second : m.name;
    }
    bool chosen(const std::string& key) const { return std::ranges::find(pick().boxes, key) != pick().boxes.end(); }

    void canvas(Session& s, ui::Element& parent) {
        lay_out();
        std::erase_if(pick().boxes, [&](const std::string& key) { return find_node(key) < 0; });
        ui::Element& c = add_child(parent, "VisualElement", "animgraph-canvas", "jage-grow jage-graph-canvas jage-animgraph-canvas");
        ui::Element& surface = add_child(c, "VisualElement", "animgraph-surface", "jage-animgraph-surface");
        style_surface(surface);
        const an::Machine& view = at(machines().machines, machine_);
        for (const Node& n : nodes_) {
            std::string classes = "jage-graph-node", text, under;
            switch (n.kind) {
                case Node::Kind::State:
                    text = at(machines().states, n.index).name;
                    under = plays(motion_of(n.index));
                    if (view.default_state == n.index) classes += " jage-animgraph-node--default";
                    break;
                case Node::Kind::Machine:
                    classes += " jage-animgraph-node--machine";
                    text = at(machines().machines, n.index).name;
                    under = "Sub-State Machine, " + std::to_string(at(machines().machines, n.index).states.size()) + (at(machines().machines, n.index).states.size() == 1 ? " state" : " states");
                    break;
                case Node::Kind::Entry: classes += " jage-animgraph-node--entry"; text = "Entry"; break;
                case Node::Kind::Any: classes += " jage-animgraph-node--any"; text = "Any State"; break;
                case Node::Kind::Exit: classes += " jage-animgraph-node--exit"; text = "Exit"; break;
                case Node::Kind::Up: classes += " jage-animgraph-node--machine"; text = "Up to " + (view.parent > 0 ? at(machines().machines, view.parent).name : at(graph_.layers, layer_).name); break;
            }
            if (chosen(n.key)) classes += " jage-graph-node--selected";
            ui::Element& box = add_child(surface, "VisualElement", box_name(n), classes);
            style(box, n);
            add_child(box, "Label", "", "jage-graph-node__title", text);
            if (!under.empty()) add_child(box, "Label", "", "jage-animgraph-plays", under);
            part_rows(box, n);
            if (n.kind == Node::Kind::State && live_) add_child(box, "VisualElement", "ag-time-" + n.key, "jage-animgraph-time");
        }
        if (const int i = naming_.empty() || synced() ? -1 : find_node(naming_); i >= 0) name_field(s, parent, nodes_[static_cast<std::size_t>(i)]);
        else naming_.clear();
        c.set_takes_wheel(true);
        c.set_focusable(true);
        c.on_paint = [this](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint(e, out); };
        c.on_pointer = [this, &s](ui::Element& e, const ui::PointerEventRef& ev) { pointer(s, e, ev); };
        c.on_key = [this, &s](ui::Element& e, ui::KeyboardEvent& ev) { on_key(s, e, ev); };
        c.on_context_menu = [this, &s](ui::Element& e, const ui::PointerEvent& ev) { canvas_menu(s, e, ev.x, ev.y); };
        c.on_drag_over = [this, &s](ui::Element& e, ui::DragEvent& ev) { over(s, e, ev); };
        c.on_drop = [this, &s](ui::Element& e, ui::DragEvent& ev) { drop(s, e, ev); };
        if (at(machines().machines, 0).states.empty() && machines().machines.size() == 1 && !synced()) add_child(c, "Label", "", "jage-animgraph-empty", "Drag a clip from the left onto this canvas. It becomes the first state, and the layer starts in it.");
    }

    // Both ends of a wire on the edges of its boxes, a little aside so that the two directions between two boxes show.
    static bool ends(const Node& a, const Node& b, float& x0, float& y0, float& x1, float& y1) {
        float ax = a.x + a.w / 2, ay = a.y + std::min(a.h, 46.0f) / 2, bx = b.x + b.w / 2, by = b.y + std::min(b.h, 46.0f) / 2;  // the upper part of a box with parts
        const float dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy);
        if (len < 1) return false;
        const float nx = -dy / len * 6, ny = dx / len * 6;
        const auto out_of = [&](const Node& n, float cx, float cy, float ux, float uy, float& x, float& y) {
            const float tx = ux > 0 ? (n.x + n.w - cx) / ux : ux < 0 ? (n.x - cx) / ux : 1e9f, ty = uy > 0 ? (n.y + n.h - cy) / uy : uy < 0 ? (n.y - cy) / uy : 1e9f;
            const float t = std::max(0.0f, std::min(tx, ty));
            x = cx + ux * t;
            y = cy + uy * t;
        };
        out_of(a, ax + nx, ay + ny, dx / len, dy / len, x0, y0);
        out_of(b, bx + nx, by + ny, -dx / len, -dy / len, x1, y1);
        return (x1 - x0) * dx + (y1 - y0) * dy > 0;
    }
    static void arrow(ui::DrawList& out, float x0, float y0, float x1, float y1, float width, const ui::Color& c) {
        const float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
        if (len < 1) return;
        const float ux = dx / len, uy = dy / len;
        out.line(x0, y0, x1 - ux * 6, y1 - uy * 6, width, c);
        const float head[] = {x1, y1, x1 - ux * 9 - uy * 4.5f, y1 - uy * 9 + ux * 4.5f, x1 - ux * 9 + uy * 4.5f, y1 - uy * 9 - ux * 4.5f};
        out.polygon(head, c);
    }
    Node moved(const Node& n) const {
        Node m = n;
        if (!drag_.empty() && chosen(n.key)) { m.x += drag_x_; m.y += drag_y_; }
        return m;
    }
    void paint(ui::Element& e, ui::DrawList& out) {
        const ui::Rect r = e.box().world;
        out.push_clip(r);
        const float grid = 32 * zoom_ * (zoom_ < 0.5f ? 4.0f : 1.0f);
        for (float x = std::fmod(pan_x_, grid); x < r.width; x += grid) if (x >= 0) out.line(r.x + x, r.y, r.x + x, r.y + r.height, 1, kGrid);
        for (float y = std::fmod(pan_y_, grid); y < r.height; y += grid) if (y >= 0) out.line(r.x, r.y + y, r.x + r.width, r.y + y, 1, kGrid);
        const float ox = r.x + pan_x_, oy = r.y + pan_y_, z = zoom_;
        for (const Wire& w : wires_) {
            const Node a = moved(nodes_[static_cast<std::size_t>(w.from)]), b = moved(nodes_[static_cast<std::size_t>(w.to)]);
            const bool on = !w.entry && pick().wire.first == a.key && pick().wire.second == b.key;
            const bool runs = !w.entry && !shown_.next.empty() && a.key == shown_.active && b.key == shown_.next;
            const ui::Color c = runs ? kPlays : on ? kChosen : w.entry ? ink(0.37f, 0.75f, 0.45f) : kWire;
            const float width = on || runs ? 2.5f : 1.5f;
            if (w.from == w.to) {
                const float x = ox + (a.x + a.w - 24) * z, y = oy + a.y * z;
                const float loop[] = {x - 12, y, x - 12, y - 12, x + 4, y - 12};
                out.polyline(loop, width, c);
                arrow(out, x + 4, y - 12, x + 4, y, width, c);
                continue;
            }
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (!ends(a, b, x0, y0, x1, y1)) continue;
            arrow(out, ox + x0 * z, oy + y0 * z, ox + x1 * z, oy + y1 * z, width, c);
            if (!runs) continue;
            // how far the transition has come
            const float px = ox + (x0 + (x1 - x0) * shown_.progress) * z, py = oy + (y0 + (y1 - y0) * shown_.progress) * z;
            const float round[4] = {5, 5, 5, 5};
            out.line(ox + x0 * z, oy + y0 * z, px, py, 4, kPlays);
            out.rect(ui::Rect{px - 5, py - 5, 10, 10}, kText, round);
        }
        if (wiring_ || !armed_.empty()) if (const int from = find_node(armed_); from >= 0) {
            const Node& a = nodes_[static_cast<std::size_t>(from)];
            Node b;
            b.x = wire_x_; b.y = wire_y_; b.w = b.h = 0;
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (ends(a, b, x0, y0, x1, y1)) arrow(out, ox + x0 * z, oy + y0 * z, ox + wire_x_ * z, oy + wire_y_ * z, 2, kChosen);
        }
        out.pop_clip();
    }
    int node_at(float x, float y) const {
        for (std::size_t i = nodes_.size(); i-- > 0;) { const Node& n = nodes_[i]; if (x >= n.x && x < n.x + n.w && y >= n.y && y < n.y + n.h) return static_cast<int>(i); }
        return -1;
    }
    static bool at_edge(const Node& n, float x, float y) {
        const float band = n.h < 40 ? 6.0f : 9.0f;
        return n.starts() && (x < n.x + band || x >= n.x + n.w - band || y < n.y + band || y >= n.y + n.h - band);
    }
    int wire_at(float x, float y) const {
        int best = -1;
        float nearest = 6;
        for (std::size_t i = 0; i < wires_.size(); ++i) {
            const Wire& w = wires_[i];
            if (w.entry) continue;
            const Node &a = nodes_[static_cast<std::size_t>(w.from)], &b = nodes_[static_cast<std::size_t>(w.to)];
            float x0 = a.x + a.w - 36, y0 = a.y - 12, x1 = a.x + a.w - 20, y1 = a.y - 12;
            if (w.from != w.to && !ends(a, b, x0, y0, x1, y1)) continue;
            const float dx = x1 - x0, dy = y1 - y0, t = std::clamp(((x - x0) * dx + (y - y0) * dy) / std::max(1.0f, dx * dx + dy * dy), 0.0f, 1.0f);
            const float d = std::hypot(x - x0 - dx * t, y - y0 - dy * t);
            if (d < nearest) { nearest = d; best = static_cast<int>(i); }
        }
        return best;
    }
    void light(ui::Element& c, const std::string& key, std::string_view cls, bool on) const {
        if (const int i = find_node(key); i >= 0) if (ui::Element* box = c.find(box_name(nodes_[static_cast<std::size_t>(i)]))) box->toggle_class(cls, on);
    }
    void hover(ui::Element& c, const std::string& key) {
        if (key == hover_) return;
        light(c, hover_, "jage-animgraph-node--edge", false);
        hover_ = key;
        light(c, hover_, "jage-animgraph-node--edge", true);
    }
    void choose(ui::Element& c, const std::string& key, bool more) {
        if (chosen(key) && !more) { if (!pick().shown || !heard_.empty()) { heard_.clear(); picked(); } return; }
        if (!more) for (const std::string& k : std::exchange(pick().boxes, {})) light(c, k, "jage-graph-node--selected", false);
        if (chosen(key)) std::erase(pick().boxes, key); else pick().boxes.push_back(key);
        light(c, key, "jage-graph-node--selected", chosen(key));
        pick().wire = {};
        pick().part = -1;
        heard_.clear();
        picked();
    }
    // a machine a drag of `pick().boxes` may go into, -1 for none
    int into_at(float x, float y) const {
        for (std::size_t i = nodes_.size(); i-- > 0;) {
            const Node& n = nodes_[i];
            if (n.kind != Node::Kind::Machine && n.kind != Node::Kind::Up) continue;
            if (!chosen(n.key) && x >= n.x && x < n.x + n.w && y >= n.y && y < n.y + n.h) return static_cast<int>(i);
        }
        return -1;
    }
    std::string machine_path(const Node& n) const { return n.kind == Node::Kind::Up ? at(machines().machines, at(machines().machines, machine_).parent).path : at(machines().machines, n.index).path; }
    void move_into(Session& s, const std::string& path) {
        Array states, inside;
        for (const std::string& key : pick().boxes) if (const int i = find_node(key); i >= 0) {
            const Node& n = nodes_[static_cast<std::size_t>(i)];
            if (n.kind == Node::Kind::State) states.emplace_back(at(machines().states, n.index).path);
            else if (n.kind == Node::Kind::Machine) inside.emplace_back(at(machines().machines, n.index).path);
        }
        if (states.empty() && inside.empty()) return;
        (void)run(s, "anim.graph.set_machine", in_layer({{"machine", Value(path)}, {"states", Value(std::move(states))}, {"machines", Value(std::move(inside))}}));
        pick().boxes.clear();
    }
    void connect(Session& s, ui::Element& c, const Node& a, const Node& b, float px, float py) {
        const an::Layer& l = machines();
        if (synced() || !a.starts()) return;
        const std::string from = a.kind == Node::Kind::State ? at(l.states, a.index).path : a.kind == Node::Kind::Machine ? at(l.machines, a.index).path : a.kind == Node::Kind::Any ? "any" : "entry";
        const auto wire = [this, &s, from, kind = a.kind, view = at(l.machines, machine_).path, keys = std::pair(a.key, b.key)](const std::string& to) {
            Value args = in_layer({{"from", Value(from)}, {"to", Value(to)}});
            if (kind == Node::Kind::Any) {
                if (graph_.parameters.empty()) { status_ = "Any State needs a condition: add a parameter at the left first"; dirty = true; return; }
                args.set("machine", Value(view));
                args.set("conditions", Value(Array{first_condition()}));
                args.set("duration", num(0.25));
            } else if (const std::optional<std::pair<Value, double>> back = kind == Node::Kind::State ? way_back(from, to) : std::nullopt) {
                args.set("conditions", Value(Array{back->first}));
                args.set("duration", num(back->second));
            } else if (kind == Node::Kind::State) { args.set("has_exit_time", Value(true)); args.set("exit_time", num(0.75)); args.set("duration", num(0.25)); }
            if (!run(s, "anim.graph.add_transition", args).ok) return;
            pick().boxes.clear();
            pick().wire = keys;
            pick().part = -1;
            picked();
        };
        if (a.kind == Node::Kind::Entry) {  // the entry's wire is the default state
            if (b.kind == Node::Kind::State) (void)run(s, "anim.graph.set_state", of_state(at(l.states, b.index).path, {{"default", Value(true)}}));
            else if (b.kind == Node::Kind::Machine) (void)run(s, "anim.graph.set_machine", in_layer({{"machine", Value(at(l.machines, b.index).path)}, {"default", Value(true)}}));
            return;
        }
        if (b.kind == Node::Kind::State) wire(at(l.states, b.index).path);
        else if (b.kind == Node::Kind::Exit) wire("exit");
        else if (b.kind == Node::Kind::Machine || b.kind == Node::Kind::Up) {
            // into the machine as a whole or one state of it
            const int m = b.kind == Node::Kind::Up ? at(l.machines, machine_).parent : b.index;
            std::vector<ui::MenuItem> items;
            const std::string name = m == 0 ? at(graph_.layers, layer_).name : at(l.machines, m).name;
            items.push_back(item("to-machine", name + " (its Entry)", [wire, path = at(l.machines, m).path] { wire(path); }, m != 0));
            if (!at(l.machines, m).states.empty()) items.push_back(ui::MenuItem::line());
            for (const int si : at(l.machines, m).states) items.push_back(item("to-" + at(l.states, si).name, at(l.states, si).name, [wire, path = at(l.states, si).path] { wire(path); }));
            open_menu(c, px, py, std::move(items));
        }
    }
    // The opposite of the one condition that leads from `to` to `from`, and how long that transition takes.
    std::optional<std::pair<Value, double>> way_back(const std::string& from, const std::string& to) const {
        const an::State *here = state_at(from), *there = state_at(to);
        if (here == nullptr || there == nullptr || here == there) return std::nullopt;
        for (const an::Transition& t : there->transitions) {
            if (t.exit || t.target != state_index(*here) || t.conditions.size() != 1) continue;
            const an::Condition& c = t.conditions.front();
            const int p = graph_.parameter(c.parameter);
            if (p < 0 || at(graph_.parameters, p).type == an::ParameterType::Trigger) continue;
            const an::ConditionMode turned[] = {an::ConditionMode::IfNot, an::ConditionMode::If, an::ConditionMode::Less, an::ConditionMode::Greater, an::ConditionMode::NotEqual, an::ConditionMode::Equals};
            const an::ConditionMode modes[] = {an::ConditionMode::If, an::ConditionMode::IfNot, an::ConditionMode::Greater, an::ConditionMode::Less, an::ConditionMode::Equals, an::ConditionMode::NotEqual};
            an::ConditionMode mode = c.mode;
            for (std::size_t i = 0; i < std::size(modes); ++i) if (modes[i] == c.mode) mode = turned[i];
            Value back = obj({{"parameter", Value(c.parameter)}, {"mode", Value(mode_name(mode))}});
            if (mode != an::ConditionMode::If && mode != an::ConditionMode::IfNot) back.set("threshold", num(static_cast<double>(c.threshold)));
            return std::pair(std::move(back), static_cast<double>(t.duration));
        }
        return std::nullopt;
    }
    // a trigger when there is one: what a person asks for from anywhere
    Value first_condition() const {
        const an::Parameter* p = graph_.parameters.empty() ? nullptr : &graph_.parameters.front();
        for (const an::Parameter& o : graph_.parameters) if (o.type == an::ParameterType::Trigger) { p = &o; break; }
        const bool value = p != nullptr && (p->type == an::ParameterType::Float || p->type == an::ParameterType::Int);
        return obj({{"parameter", Value(p != nullptr ? p->name : std::string())}, {"mode", Value(value ? "greater" : "if")}, {"threshold", num(0)}});
    }
    // --- a name on the box ---------------------------------------------------------------------------------------
    bool rename_state(Session& s, const std::string& path, const std::string& old, const std::string& to) {
        if (!run(s, "anim.graph.set_state", of_state(path, {{"name", Value(to)}})).ok) return false;
        carry_place(old, key_in_view(to));
        pick().boxes = {key_in_view(to)};
        return true;
    }
    bool rename_machine(Session& s, const std::string& path, const std::string& old, const std::string& to) {
        if (!run(s, "anim.graph.set_machine", in_layer({{"machine", Value(path)}, {"name", Value(to)}})).ok) return false;
        carry_place(old, "machine:" + key_in_view(to));
        pick().boxes = {"machine:" + key_in_view(to)};
        return true;
    }
    bool start_naming(int i) {
        if (synced() || i < 0) return false;
        const Node& n = nodes_[static_cast<std::size_t>(i)];
        if (n.kind != Node::Kind::State && n.kind != Node::Kind::Machine) return false;
        naming_ = n.key;
        name_ = name_of(n);
        focus_name_ = dirty = true;
        return true;
    }
    // The field lies over the canvas and not in it, which takes every press on itself.
    void name_field(Session& s, ui::Element& over, const Node& n) {
        ui::Element& field = add_child(over, "TextField", "animgraph-rename", "jage-rename jage-animgraph-rename", name_);
        const bool is_state = n.kind == Node::Kind::State;
        field.on_text_changed = [this](ui::Element& e) { name_ = e.text(); };
        const auto finish = [this, &s, is_state, path = is_state ? at(machines().states, n.index).path : at(machines().machines, n.index).path, was = name_of(n)](ui::Element& e) {
            const std::string key = std::exchange(naming_, {}), to = e.text();
            if (key.empty()) return;
            if (!to.empty() && to != was) (void)(is_state ? rename_state(s, path, key, to) : rename_machine(s, path, key, to));
            focus_canvas_ = true;
            picked();
        };
        field.on_confirm = finish;
        field.on_blur = finish;
        field.on_key_trickle = [this](ui::Element&, ui::KeyboardEvent& k) { if (k.key == ui::Key::Escape) { naming_.clear(); focus_canvas_ = dirty = true; } };
    }
    void place_name(ui::Element& root) {
        if (naming_.empty()) return;
        ui::Element *field = root.find("animgraph-rename"), *c = root.find("animgraph-canvas");
        const int i = find_node(naming_);
        if (field == nullptr || c == nullptr || i < 0 || field->parent() == nullptr) return;
        const Node& n = nodes_[static_cast<std::size_t>(i)];
        const ui::Rect &in = c->box().world, &from = field->parent()->box().world;
        char css[128];
        std::snprintf(css, sizeof css, "left: %.0fpx; top: %.0fpx; width: %.0fpx;", static_cast<double>(in.x - from.x + pan_x_ + n.x * zoom_), static_cast<double>(in.y - from.y + pan_y_ + n.y * zoom_), static_cast<double>(n.w * zoom_));
        if (name_place_ == css) return;
        name_place_ = css;
        field->set_inline_style(css);
    }
    const std::string& name_of(const Node& n) const { return n.kind == Node::Kind::State ? at(machines().states, n.index).name : at(machines().machines, n.index).name; }

    bool open(int i) {
        const Node& n = nodes_[static_cast<std::size_t>(i)];
        if (n.kind == Node::Kind::Machine) { const std::string to = at(machines().machines, n.index).path; leave(); group_ = to; }
        else if (n.kind == Node::Kind::Up) { const int up = at(machines().machines, machine_).parent; const std::string to = up > 0 ? at(machines().machines, up).path : std::string(); leave(); group_ = to; }
        else if (n.kind == Node::Kind::State) {
            const int m = motion_of(n.index);
            if (!holds(graph_.motions, m) || !at(graph_.motions, m).is_tree()) return false;
            pad_path_ = at(machines().states, n.index).path;
            node_.clear();
            pick().clip = -1;
            picked();
        } else return false;
        return true;
    }
    void pointer(Session& s, ui::Element& c, const ui::PointerEventRef& ev) {
        const auto [x, y] = on_surface(c, ev.x, ev.y);
        if (ev.kind == "wheel") {
            if (holds_pointer(s)) return;
            if (ev.ctrl) { zoom_at(c, ev.x, ev.y, std::exp(-ev.wheel_y * 0.01f)); return; }
            pan_x_ -= ev.wheel_x;
            pan_y_ -= ev.wheel_y;
            place_boxes(c);
            return;
        }
        if (ev.kind == "cancel") { drop_hold(); dirty = true; return; }
        if (ev.kind == "down") {
            if (ev.button == static_cast<int>(ui::PointerButton::Middle)) { panning_ = true; went_ = false; down_x_ = x; down_y_ = y; return; }
            if (ev.button != static_cast<int>(ui::PointerButton::Left)) return;
            const bool naming = !naming_.empty();
            if (ui::Document* doc = c.document()) doc->focus(&c);
            if (naming) return;  // the press ends the name
            const int i = node_at(x, y);
            if (!armed_.empty()) {  // begun from the menu: this click ends it
                const int from = find_node(std::exchange(armed_, {}));
                if (from >= 0 && i >= 0) connect(s, c, nodes_[static_cast<std::size_t>(from)], nodes_[static_cast<std::size_t>(i)], ev.x, ev.y);
                dirty = true;
                return;
            }
            down_x_ = x; down_y_ = y;
            went_ = false;
            if (i >= 0) {
                const Node& n = nodes_[static_cast<std::size_t>(i)];
                bool eye = false;
                if (const int part = part_at_point(n, x, y, eye); part >= 0 && !ev.shift && !ev.ctrl) {
                    const std::string path = at(machines().states, n.index).path;
                    if (eye) { switch_part(s, path, part); return; }
                    pick().part = part;
                    choose(c, n.key, false);
                    pick().part = part;
                    picked();
                    part_held_ = part;
                    drag_ = n.key;
                    drag_x_ = drag_y_ = 0;
                    return;
                }
                if (twice_.click(n.key, ev.clicks)) {
                    if (open(i)) return;
                    if (start_naming(i)) { pick().part = -1; choose(c, n.key, false); picked(); return; }
                }
                if (pick().part >= 0) { pick().part = -1; picked(); }
                choose(c, n.key, ev.shift || ev.ctrl);
                if (!synced() && at_edge(n, x, y)) { armed_ = n.key; wiring_ = true; wire_x_ = x; wire_y_ = y; }
                else { drag_ = n.key; drag_x_ = drag_y_ = 0; }
                return;
            }
            panning_ = true;
            const int w = wire_at(x, y);
            for (const std::string& k : std::exchange(pick().boxes, {})) light(c, k, "jage-graph-node--selected", false);
            pick().wire = w >= 0 ? std::pair(nodes_[static_cast<std::size_t>(wires_[static_cast<std::size_t>(w)].from)].key, nodes_[static_cast<std::size_t>(wires_[static_cast<std::size_t>(w)].to)].key) : std::pair<std::string, std::string>{};
            pick().part = -1;
            picked();
            c.mark_paint_dirty();
            return;
        }
        if (ev.kind == "move") {
            if (std::fabs(x - down_x_) + std::fabs(y - down_y_) > 3) went_ = true;
            if (wiring_ || !armed_.empty()) {
                wire_x_ = x; wire_y_ = y;
                const int i = node_at(x, y);
                hover(c, i >= 0 && nodes_[static_cast<std::size_t>(i)].key != armed_ ? nodes_[static_cast<std::size_t>(i)].key : std::string());
                c.mark_paint_dirty();
            } else if (part_held_ >= 0) {
                const int i = went_ ? node_at(x, y) : -1;
                hover(c, i >= 0 && nodes_[static_cast<std::size_t>(i)].kind == Node::Kind::State ? nodes_[static_cast<std::size_t>(i)].key : std::string());
            } else if (!drag_.empty() && went_) {
                drag_x_ = x - down_x_; drag_y_ = y - down_y_;
                for (const Node& n : nodes_) if (chosen(n.key)) if (ui::Element* box = c.find(box_name(n))) style(*box, n, drag_x_, drag_y_);
                const int into = synced() ? -1 : into_at(x, y);
                hover(c, into >= 0 ? nodes_[static_cast<std::size_t>(into)].key : std::string());
                c.mark_layout_dirty();
            } else if (panning_ && went_) {
                pan_x_ += (x - down_x_) * zoom_;
                pan_y_ += (y - down_y_) * zoom_;
                place_boxes(c);
            } else if (!panning_ && drag_.empty()) {
                const int i = node_at(x, y);
                hover(c, i >= 0 && !synced() && at_edge(nodes_[static_cast<std::size_t>(i)], x, y) ? nodes_[static_cast<std::size_t>(i)].key : std::string());
            }
            return;
        }
        if (ev.kind != "up") return;
        if (went_) twice_ = {};  // a press after a drag is no double click
        if (part_held_ >= 0) { drop_part(s, x, y); return; }
        const std::string from = armed_;
        const bool wired = wiring_ && went_;
        if (!drag_.empty() && went_) {
            if (const int into = synced() ? -1 : into_at(x, y); into >= 0) { const std::string path = machine_path(nodes_[static_cast<std::size_t>(into)]); drop_hold(); move_into(s, path); return; }
            for (const Node& n : nodes_) if (chosen(n.key)) place(n.key, n.x + x - down_x_, n.y + y - down_y_);
        }
        const bool held = holds_pointer(s);
        drop_hold();
        if (wired) if (const int a = find_node(from), b = node_at(x, y); a >= 0 && b >= 0 && (a != b || !at_edge(nodes_[static_cast<std::size_t>(a)], x, y) || std::hypot(x - down_x_, y - down_y_) > 24))
            connect(s, c, nodes_[static_cast<std::size_t>(a)], nodes_[static_cast<std::size_t>(b)], ev.x, ev.y);
        if (held) dirty = true;
    }
    void drop_hold() { drag_.clear(); armed_.clear(); wiring_ = panning_ = puck_held_ = false; dot_held_ = part_held_ = -1; drag_x_ = drag_y_ = 0; }
    void switch_part(Session& s, const std::string& path, int part) {
        const an::State* st = state_at(path);
        if (st == nullptr || !holds(st->parts, part)) return;
        (void)run(s, "anim.graph.set_part", of_part(path, part, {{"part", obj({{"enabled", Value(!at(st->parts, part).enabled)}})}}));
    }
    // A part let go: at another place of its state, or on another state.
    void drop_part(Session& s, float x, float y) {
        const int from = find_node(drag_), part = part_held_, to = node_at(x, y);
        const bool went = went_;
        drop_hold();
        dirty = true;
        if (!went || from < 0 || to < 0 || synced() || nodes_[static_cast<std::size_t>(to)].kind != Node::Kind::State) return;
        const Node &a = nodes_[static_cast<std::size_t>(from)], &b = nodes_[static_cast<std::size_t>(to)];
        const std::string path = at(machines().states, a.index).path;
        if (from != to) {
            run_then(s, "anim.graph.move_part", of_part(path, part, {{"to_state", Value(at(machines().states, b.index).path)}}), [this, key = b.key](int place) {
                pick().boxes = {key};
                pick().part = place;
                picked();
            });
            return;
        }
        const int place = std::clamp(static_cast<int>((y - a.y - kPartsTop) / kPartRow), 0, a.parts - 1);
        if (place != part && run(s, "anim.graph.move_part", of_part(path, part, {{"to", num(place)}})).ok) { pick().part = place; picked(); }
    }
    void place_boxes(ui::Element& c) {
        for (const Node& n : nodes_) if (ui::Element* box = c.find(box_name(n))) style(*box, n);
        if (ui::Element* surface = c.find("animgraph-surface")) style_surface(*surface);
        c.mark_layout_dirty();
        c.mark_paint_dirty();
    }
    void remove_selected(Session& s) {
        if (synced()) return;
        if (const Wire* w = chosen_wire()) {
            // from the last to the first, so the indices of the ones before stay
            std::vector<Link> links = w->links;
            std::ranges::sort(links, std::greater<>{}, &Link::index);
            for (const Link& l : links) if (!run(s, "anim.graph.remove_transition", link_args(l, {})).ok) return;
            pick().wire = {};
            return;
        }
        if (pick().part >= 0 && pick().boxes.size() == 1) if (const int i = find_node(pick().boxes.front()); i >= 0 && nodes_[static_cast<std::size_t>(i)].kind == Node::Kind::State) {
            if (run(s, "anim.graph.remove_part", of_part(at(machines().states, nodes_[static_cast<std::size_t>(i)].index).path, pick().part, {})).ok) { pick().part = -1; turn(s); }
            return;
        }
        for (const std::string& key : std::vector<std::string>(pick().boxes)) if (const int i = find_node(key); i >= 0) {
            const Node& n = nodes_[static_cast<std::size_t>(i)];
            if (n.kind == Node::Kind::State && !run(s, "anim.graph.remove_state", of_state(at(machines().states, n.index).path, {})).ok) return;
            if (n.kind == Node::Kind::Machine && !run(s, "anim.graph.remove_machine", in_layer({{"machine", Value(at(machines().machines, n.index).path)}})).ok) return;
        }
        pick().boxes.clear();
    }
    void on_key(Session& s, ui::Element& c, ui::KeyboardEvent& ev) {
        using ui::Key;
        if (!ev.down || ev.prevented || ev.alt || (c.document() != nullptr && c.document()->focused() != &c)) return;
        const bool command = ev.ctrl || ev.super;
        if (command && ev.key == Key::Z) { ev.prevented = true; if (!holds_pointer(s)) (void)run(s, ev.shift ? "anim.redo" : "anim.undo", Value(Object{})); return; }
        if (command && ev.key == Key::A) { ev.prevented = true; pick().boxes.clear(); for (const Node& n : nodes_) if (n.kind <= Node::Kind::Machine) pick().boxes.push_back(n.key); pick().wire = {}; dirty = true; return; }
        if (command || ev.shift || holds_pointer(s)) { if (ev.key == Key::Escape) { ev.prevented = true; drop_hold(); dirty = true; } return; }
        if (ev.key == Key::F && pad_path_.empty()) { ev.prevented = true; frame_all(c); }
        else if (ev.key == Key::Delete || ev.key == Key::Backspace) { ev.prevented = true; if (pad_path_.empty()) remove_selected(s); else remove_dot(s); }
        else if (ev.key == Key::F2 && pick().boxes.size() == 1 && pick().part < 0) { ev.prevented = true; (void)start_naming(find_node(pick().boxes.front())); }
        else if (ev.key == Key::Enter && pick().boxes.size() == 1) { ev.prevented = true; if (const int i = find_node(pick().boxes.front()); i >= 0) open(i); }
        else if (ev.key == Key::Escape) {  // out of a wire, a selection, then the way up
            ev.prevented = true;
            if (!armed_.empty()) armed_.clear();
            else if (!node_.empty()) node_ = node_.find('/') == std::string::npos ? std::string() : node_.substr(0, node_.rfind('/'));
            else if (!pad_path_.empty()) pad_path_.clear();
            else if (!pick().boxes.empty() || !pick().wire.first.empty()) unpick();
            else if (machine_ != 0) { const int up = at(machines().machines, machine_).parent; const std::string to = up > 0 ? at(machines().machines, up).path : std::string(); leave(); group_ = to; }
            dirty = true;
        }
    }
    std::string free_state(const std::string& base) const {
        const an::Machine& view = at(machines().machines, machine_);
        return free_name(base, [&](const std::string& n) {
            return std::ranges::none_of(view.states, [&](int i) { return at(machines().states, i).name == n; }) && std::ranges::none_of(view.machines, [&](int i) { return at(machines().machines, i).name == n; });
        });
    }
    std::string key_in_view(const std::string& name) const { return (machine_ == 0 ? std::string() : below(at(machines().machines, machine_).path) + ".") + name; }
    void add_state(Session& s, const std::string& name, const std::string& clip, const std::string& take, float x, float y) {
        Value args = in_layer({{"name", Value(name)}, {"machine", Value(at(machines().machines, machine_).path)}});
        if (!clip.empty()) args.set("clip", Value(clip));
        if (!take.empty()) args.set("clip_name", Value(take));
        if (!run(s, "anim.graph.add_state", args).ok) return;
        place_new(key_in_view(name), x, y);
        focus_canvas_ = true;  // F2, Delete and F work on it at once
        pick().boxes = {key_in_view(name)};
        pick().wire = {};
    }
    void canvas_menu(Session& s, ui::Element& c, float px, float py) {
        if (synced()) return;
        const auto [x, y] = on_surface(c, px, py);
        const int i = node_at(x, y);
        std::vector<ui::MenuItem> items;
        bool eye = false;
        if (const int part = i >= 0 ? part_at_point(nodes_[static_cast<std::size_t>(i)], x, y, eye) : -1; part >= 0) {
            const Node& n = nodes_[static_cast<std::size_t>(i)];
            const std::string path = at(machines().states, n.index).path;
            choose(c, n.key, false);
            pick().part = part;
            picked();
            const bool on = at(at(machines().states, n.index).parts, part).enabled;
            items.push_back(item("part-enabled", on ? "Turn Off" : "Turn On", [this, &s, path, part] { switch_part(s, path, part); }));
            items.push_back(item("part-remove", "Remove Part", [this, &s, path, part] { if (run(s, "anim.graph.remove_part", of_part(path, part, {})).ok) { pick().part = -1; picked(); } }, true, "Delete"));
            open_menu(c, px, py, std::move(items));
            return;
        }
        if (i < 0) {
            items.push_back(item("frame-all", "Show All", [this, &c] { frame_all(c); }, true, "F"));
            items.push_back(ui::MenuItem::line());
            items.push_back(item("add-state", "Add State", [this, &s, x, y] { add_state(s, free_state("New State"), {}, {}, x, y); }));
            items.push_back(item("add-blend", "Add Blend Tree", [this, &s, x, y] {
                const std::string name = free_state("Blend Tree");
                add_state(s, name, {}, {}, x, y);
                (void)run(s, "anim.graph.set_blend", of_state(at(machines().machines, machine_).path + "." + name, {}));
            }));
            items.push_back(item("add-machine", "Add Sub-State Machine", [this, &s, x, y] { add_machine(s, x, y, {}); }));
            open_menu(c, px, py, std::move(items));
            return;
        }
        const Node n = nodes_[static_cast<std::size_t>(i)];
        choose(c, n.key, chosen(n.key) && pick().boxes.size() > 1);
        if (!chosen(n.key)) pick().boxes.push_back(n.key);
        if (n.starts() && n.kind != Node::Kind::Entry) items.push_back(item("add-transition", "Add Transition", [this, key = n.key, x, y] { armed_ = key; wire_x_ = x; wire_y_ = y; dirty = true; }));
        if (n.kind == Node::Kind::State) {
            const std::string path = at(machines().states, n.index).path;
            const bool tree = holds(graph_.motions, motion_of(n.index)) && at(graph_.motions, motion_of(n.index)).is_tree();
            items.push_back(item("set-default", "Set as Default State", [this, &s, path] { (void)run(s, "anim.graph.set_state", of_state(path, {{"default", Value(true)}})); }, at(machines().machines, machine_).default_state != n.index));
            items.push_back(ui::MenuItem::line());
            {
                std::vector<ui::MenuItem> kinds;
                const auto all = an::move_part_kinds().all();
                for (const an::MovePartKind& k : all) if (k.on_state) kinds.push_back(item("part-" + std::string(k.name), std::string(k.title), [this, &s, path, kind = std::string(k.name)] { add_part(s, path, kind); }));
                ui::MenuItem sub;
                sub.name = "add-part";
                sub.text = "Add Part";
                sub.items = std::move(kinds);
                items.push_back(std::move(sub));
            }
            items.push_back(tree ? item("open", "Open Blend Tree", [this, i] { open(i); }) : item("to-blend", "Turn into Blend Tree", [this, &s, path] { if (run(s, "anim.graph.set_blend", of_state(path, {})).ok) { pad_path_ = path; node_.clear(); } }));
        }
        if (n.kind == Node::Kind::Machine) {
            items.push_back(item("set-default", "Set as Default", [this, &s, path = at(machines().machines, n.index).path] { (void)run(s, "anim.graph.set_machine", in_layer({{"machine", Value(path)}, {"default", Value(true)}})); }));
            items.push_back(item("open", "Open", [this, i] { open(i); }));
        }
        if (n.kind <= Node::Kind::Machine) {
            items.push_back(item("rename", "Rename", [this, i] { (void)start_naming(i); }, !synced(), "F2"));
            items.push_back(item("group", "Group into Sub-State Machine", [this, &s, left = n.x, top = n.y] { add_machine(s, left + 80, top + 23, pick().boxes); }));
            items.push_back(ui::MenuItem::line());
            items.push_back(item("remove", "Remove", [this, &s] { remove_selected(s); }, true, "Delete"));
        }
        if (!items.empty()) open_menu(c, px, py, std::move(items));
    }
    void add_machine(Session& s, float x, float y, const std::vector<std::string>& keys) {
        const std::string name = free_state("Group");
        Array states, inside;
        for (const std::string& key : keys) if (const int i = find_node(key); i >= 0) {
            const Node& n = nodes_[static_cast<std::size_t>(i)];
            if (n.kind == Node::Kind::State) states.emplace_back(at(machines().states, n.index).path);
            if (n.kind == Node::Kind::Machine) inside.emplace_back(at(machines().machines, n.index).path);
        }
        Value args = in_layer({{"name", Value(name)}, {"machine", Value(at(machines().machines, machine_).path)}});
        if (!states.empty()) args.set("states", Value(std::move(states)));
        if (!inside.empty()) args.set("machines", Value(std::move(inside)));
        if (!run(s, "anim.graph.add_machine", args).ok) return;
        place_new("machine:" + key_in_view(name), x, y, keys);
        focus_canvas_ = true;  // F2, Delete and F work on it at once
        pick().boxes = {"machine:" + key_in_view(name)};
        pick().wire = {};
    }

    // --- clips dropped --------------------------------------------------------------------------------------------------------
    // the clips a drag carries: one from the list at the left, or the ones of files from the Project panel
    std::vector<ClipRow> carried(Session& s, const ui::DragData& d) {
        if (d.type == "anim.clip" && d.items.size() == 2) return {{d.items[0], d.items[1], d.label, {}}};
        std::vector<ClipRow> out;
        if (d.type == "assets") for (const ClipRow& c : project_clips(s)) if (std::ranges::find(d.items, c.path) != d.items.end()) out.push_back(c);
        return out;
    }
    void add_part(Session& s, const std::string& path, const std::string& kind) {
        run_then(s, "anim.graph.add_part", of_state(path, {{"part", obj({{"kind", Value(kind)}})}}), [this, path](int place) {
            const an::State* st = state_at(path);
            if (st == nullptr) return;
            pick().boxes = {state_key(state_index(*st))};
            pick().wire = {};
            pick().part = place;
            picked();
        });
    }
    // the part's field a clip dropped on it goes into
    static bool takes_clip(const an::MovePart& p) {
        const schema::Type* t = p.kind != nullptr ? schema::find_type(p.kind->fields) : nullptr;
        return t != nullptr && std::ranges::any_of(t->fields, [](const schema::Field& f) { return f.name == "clip" && f.kind == schema::Kind::AssetRef; });
    }
    int clip_part_at(const Node& n, float x, float y) const {
        bool eye = false;
        const int part = part_at_point(n, x, y, eye);
        const std::vector<an::MovePart>* all = parts_of(n);
        return part >= 0 && all != nullptr && takes_clip(at(*all, part)) ? part : -1;
    }
    void over(Session& s, ui::Element& c, ui::DragEvent& ev) {
        if (ev.data.type == "anim.part") {
            const auto [x, y] = on_surface(c, ev.x, ev.y);
            const int i = node_at(x, y);
            const bool takes = i >= 0 && nodes_[static_cast<std::size_t>(i)].kind == Node::Kind::State && !synced();
            hover(c, takes ? nodes_[static_cast<std::size_t>(i)].key : std::string());
            if (!takes) { ev.refused = true; ev.verb = synced() ? "The states belong to " + machines().name : "Drop it on a state"; return; }
            ev.accepted = true;
            ev.verb = "Add " + ev.data.label + " to " + at(machines().states, nodes_[static_cast<std::size_t>(i)].index).name;
            return;
        }
        if (ev.data.type != "anim.clip" && ev.data.type != "assets") return;
        const std::vector<ClipRow> what = carried(s, ev.data);
        if (what.empty()) { ev.refused = true; ev.verb = "No animation clip in it"; return; }
        const auto [x, y] = on_surface(c, ev.x, ev.y);
        const int i = node_at(x, y);
        const bool on_state = i >= 0 && nodes_[static_cast<std::size_t>(i)].kind == Node::Kind::State;
        hover(c, on_state ? nodes_[static_cast<std::size_t>(i)].key : std::string());
        if (!on_state && synced()) { ev.refused = true; ev.verb = "This layer has the states of " + machines().name + ": drop it on one"; return; }
        ev.accepted = true;
        if (on_state) if (const Node& n = nodes_[static_cast<std::size_t>(i)]; clip_part_at(n, x, y) >= 0) { ev.verb = "Play it in this part"; return; }
        ev.verb = on_state ? "Play it in " + at(machines().states, nodes_[static_cast<std::size_t>(i)].index).name : what.size() == 1 ? "New state " + free_state(what.front().label) : "New state";
    }
    void drop(Session& s, ui::Element& c, ui::DragEvent& ev) {
        const auto [x, y] = on_surface(c, ev.x, ev.y);
        const int i = node_at(x, y);
        const std::string on = i >= 0 && nodes_[static_cast<std::size_t>(i)].kind == Node::Kind::State ? at(machines().states, nodes_[static_cast<std::size_t>(i)].index).path : std::string();
        if (ev.data.type == "anim.part") { if (!on.empty() && !ev.data.items.empty()) add_part(s, on, ev.data.items.front()); return; }
        const std::vector<ClipRow> what = carried(s, ev.data);
        if (what.empty()) return;
        const int part = on.empty() ? -1 : clip_part_at(nodes_[static_cast<std::size_t>(i)], x, y);
        const auto take = [this, &s, on, part, x, y](const ClipRow& clip) {
            if (part >= 0) {
                Value args = of_part(on, part, {{"part", obj({{"clip", Value(clip.path)}})}});
                if (!clip.take.empty()) args.set("clip_name", Value(clip.take));
                (void)run(s, "anim.graph.set_part", args);
                return;
            }
            if (on.empty()) { add_state(s, free_state(clip.label), clip.path, clip.take, x, y); return; }
            Value args = of_state(on, {{"clip", Value(clip.path)}});
            if (!clip.take.empty()) args.set("clip_name", Value(clip.take));
            (void)run(s, "anim.graph.set_state", args);
        };
        one_of(c, what, ev.x, ev.y, take);
    }
    static void one_of(ui::Element& c, const std::vector<ClipRow>& what, float x, float y, const std::function<void(const ClipRow&)>& take) {
        if (what.size() == 1) { take(what.front()); return; }
        std::vector<ui::MenuItem> items;
        for (const ClipRow& clip : what) items.push_back(item("clip-" + clip.label, clip.label, [take, clip] { take(clip); }));
        open_menu(c, x, y, std::move(items));
    }

    // --- the blend tree's pad -----------------------------------------------------------------------------------------------------
    bool flat(const an::Motion& m) const { return m.blend != an::BlendType::Simple1D && m.blend != an::BlendType::Direct; }
    double value_of(const std::string& parameter) const {
        const int p = graph_.parameter(parameter);
        if (p < 0) return 0;
        if (live_ && holds(shown_.values, p)) return static_cast<double>(at(shown_.values, p));
        const auto it = tried_.find(parameter);
        return it != tried_.end() ? it->second : static_cast<double>(at(graph_.parameters, p).default_value);
    }
    void measure(const an::Motion& m) {
        if (puck_held_ || dot_held_ >= 0) return;  // a drag keeps the scale it began on
        const auto range = [](std::vector<float> v, float& low, float& high) {
            low = std::ranges::min(v);
            high = std::ranges::max(v);
            if (high - low < 1e-4f) { low -= 1; high += 1; }
            const float pad = (high - low) * 0.12f;
            low -= pad;
            high += pad;
        };
        std::vector<float> xs{static_cast<float>(value_of(m.parameter))}, ys{static_cast<float>(value_of(m.parameter_y))};
        for (const an::BlendChild& c : m.children) { xs.push_back(flat(m) ? c.position[0] : c.threshold); ys.push_back(c.position[1]); }
        range(xs, low_x_, high_x_);
        range(ys, low_y_, high_y_);
    }
    static constexpr float kPadEdge = 28;
    float to_x(const ui::Rect& r, float v) const { return r.x + kPadEdge + (v - low_x_) / (high_x_ - low_x_) * std::max(1.0f, r.width - 2 * kPadEdge); }
    float to_y(const ui::Rect& r, float v) const { return r.y + r.height - kPadEdge - (v - low_y_) / (high_y_ - low_y_) * std::max(1.0f, r.height - 2 * kPadEdge); }
    float from_x(const ui::Rect& r, float x) const { return low_x_ + (x - r.x - kPadEdge) / std::max(1.0f, r.width - 2 * kPadEdge) * (high_x_ - low_x_); }
    float from_y(const ui::Rect& r, float y) const { return low_y_ + (r.y + r.height - kPadEdge - y) / std::max(1.0f, r.height - 2 * kPadEdge) * (high_y_ - low_y_); }
    static float line_y(const ui::Rect& r) { return r.y + r.height * 0.62f; }
    std::pair<float, float> dot_at(const ui::Rect& r, const an::Motion& m, int i) const {
        const an::BlendChild& c = at(m.children, i);
        if (i == dot_held_) return {to_x(r, dot_x_), flat(m) ? to_y(r, dot_y_) : line_y(r)};
        return {to_x(r, flat(m) ? c.position[0] : c.threshold), flat(m) ? to_y(r, c.position[1]) : line_y(r)};
    }
    std::pair<float, float> puck_at(const ui::Rect& r, const an::Motion& m) const { return {to_x(r, static_cast<float>(value_of(m.parameter))), flat(m) ? to_y(r, static_cast<float>(value_of(m.parameter_y))) : line_y(r) + 34}; }
    std::vector<float> shares(const an::Motion& m) const {
        std::vector<float> values, out;
        for (const an::Parameter& p : graph_.parameters) values.push_back(static_cast<float>(value_of(p.name)));
        an::blend_weights(m, values, out);
        return out;
    }
    std::string child_name(const an::BlendChild& c) const {
        const int m = static_cast<int>(c.motion);
        return !holds(graph_.motions, m) ? std::string("Nothing") : at(graph_.motions, m).is_tree() ? std::string("Blend Tree") : plays(m);
    }
    void pad(Session& s, ui::Element& parent) {
        const int mi = pad_tree();
        if (mi < 0) return;
        const an::Motion& m = at(graph_.motions, mi);
        if (pick().clip >= static_cast<int>(m.children.size())) pick().clip = -1;
        measure(m);
        ui::Element& c = add_child(parent, "VisualElement", "animgraph-pad", "jage-grow jage-graph-canvas jage-animgraph-canvas");
        if (m.blend != an::BlendType::Direct) {
            for (std::size_t i = 0; i < m.children.size(); ++i) add_child(c, "Label", "animgraph-pad-name-" + std::to_string(i), "jage-animgraph-pad-name", child_name(m.children[i]));
            add_child(c, "Label", "animgraph-pad-x", "jage-animgraph-pad-axis", m.parameter);
            if (flat(m)) add_child(c, "Label", "animgraph-pad-y", "jage-animgraph-pad-axis jage-animgraph-pad-axis--y", m.parameter_y);
            c.on_paint = [this](ui::Element& e, ui::DrawList& out, const ui::Rect&) { paint_pad(e, out); };
            c.on_pointer = [this, &s](ui::Element& e, const ui::PointerEventRef& ev) { pad_pointer(s, e, ev); };
            c.on_geometry_changed = [this](ui::Element& e, const ui::Rect&, const ui::Rect&) { place_names(e); };
        } else {
            // a direct tree has no place: one slider per clip's own parameter
            for (std::size_t i = 0; i < m.children.size(); ++i) {
                const std::string p = m.children[i].direct_parameter;
                ui::Element& r = row(c, child_name(m.children[i]));
                slider(r, "animgraph-direct-" + std::to_string(i), "jage-grow", 0, 1, value_of(p), [this, &s, p](double v, bool) { try_value(s, p, v); });
            }
        }
        c.set_focusable(true);
        c.on_key = [this, &s](ui::Element& e, ui::KeyboardEvent& ev) { on_key(s, e, ev); };
        c.on_drag_over = [this, &s](ui::Element&, ui::DragEvent& ev) {
            if (ev.data.type != "anim.clip" && ev.data.type != "assets") return;
            if (carried(s, ev.data).empty()) { ev.refused = true; ev.verb = "No animation clip in it"; return; }
            ev.accepted = true;
            ev.verb = "Add it to the blend";
        };
        c.on_drop = [this, &s](ui::Element& e, ui::DragEvent& ev) {
            const int tree = pad_tree();
            if (tree < 0) return;
            const ui::Rect r = e.box().world;
            const float x = rounded(from_x(r, ev.x)), y = rounded(from_y(r, ev.y));
            const bool two = flat(at(graph_.motions, tree)), line = at(graph_.motions, tree).blend == an::BlendType::Simple1D;
            one_of(e, carried(s, ev.data), ev.x, ev.y, [this, &s, x, y, two, line](const ClipRow& clip) {
                Value args = of_tree({{"clip", Value(clip.path)}});
                if (!clip.take.empty()) args.set("clip_name", Value(clip.take));
                if (two) args.set("position", Value(Array{num(static_cast<double>(x)), num(static_cast<double>(y))}));
                else if (line) args.set("threshold", num(static_cast<double>(x)));
                const CommandResult r = run(s, "anim.graph.add_blend_clip", args);
                if (r.ok && r.value.find("index") != nullptr) pick().clip = static_cast<int>(r.value.find("index")->as_double());
            });
        };
        if (m.children.empty()) add_child(c, "Label", "", "jage-animgraph-empty", "Drag clips from the left onto this pad. Each plays alone where it lies, between them they blend.");
    }
    // a place set by hand lands on hundredths of the pad's width
    float rounded(float v) const { const float step = std::pow(10.0f, std::floor(std::log10(std::max(1e-3f, high_x_ - low_x_))) - 1); return std::round(v / step) * step; }
    void place_names(ui::Element& c) {
        const int tree = pad_tree();
        if (tree < 0) return;
        const an::Motion& m = at(graph_.motions, tree);
        const ui::Rect r = c.box().world;
        const std::vector<float> share = shares(m);
        for (std::size_t i = 0; i < m.children.size(); ++i) if (ui::Element* label = c.find("animgraph-pad-name-" + std::to_string(i))) {
            const auto [x, y] = dot_at(r, m, static_cast<int>(i));
            char css[96];
            // on the line the names alternate in height, so neighbours do not cover each other
            std::snprintf(css, sizeof css, "left: %.0fpx; top: %.0fpx;", static_cast<double>(x - r.x - 50), static_cast<double>(y - r.y - (flat(m) ? 26 : 26 + 16 * static_cast<float>(i % 2))));
            label->set_inline_style(css);
            label->set_text(child_name(m.children[i]) + "  " + percent(i < share.size() ? share[i] : 0));
            label->toggle_class("jage-animgraph-pad-name--on", i < share.size() && share[i] > 0.005f);
        }
    }
    void paint_pad(ui::Element& e, ui::DrawList& out) {
        const int tree = pad_tree();
        if (tree < 0) return;
        const an::Motion& m = at(graph_.motions, tree);
        const ui::Rect r = e.box().world;
        out.push_clip(r);
        for (int i = 0; i <= 8; ++i) {
            const float x = r.x + kPadEdge + static_cast<float>(i) / 8 * (r.width - 2 * kPadEdge), y = r.y + kPadEdge + static_cast<float>(i) / 8 * (r.height - 2 * kPadEdge);
            out.line(x, r.y, x, r.y + r.height, 1, kGrid);
            if (flat(m)) out.line(r.x, y, r.x + r.width, y, 1, kGrid);
        }
        if (flat(m)) {
            if (low_x_ < 0 && high_x_ > 0) out.line(to_x(r, 0), r.y, to_x(r, 0), r.y + r.height, 1, kOff);
            if (low_y_ < 0 && high_y_ > 0) out.line(r.x, to_y(r, 0), r.x + r.width, to_y(r, 0), 1, kOff);
        } else out.line(r.x + kPadEdge, line_y(r), r.x + r.width - kPadEdge, line_y(r), 2, kOff);
        const std::vector<float> share = shares(m);
        const auto disc = [&](float x, float y, float size, const ui::Color& c) { const float radii[] = {size, size, size, size}; out.rect({x - size, y - size, 2 * size, 2 * size}, c, radii); };
        const auto [px, py] = puck_at(r, m);
        for (std::size_t i = 0; i < m.children.size(); ++i) {
            const auto [x, y] = dot_at(r, m, static_cast<int>(i));
            const float w = i < share.size() ? std::clamp(share[i], 0.0f, 1.0f) : 0;
            if (w > 0.005f && flat(m)) out.line(px, py, x, y, 1 + 2 * w, ink(0.88f, 0.65f, 0.24f, 0.25f + 0.6f * w));
            if (static_cast<int>(i) == pick().clip) disc(x, y, 9, kChosen);
            disc(x, y, 6.5f, ink(0.30f + 0.58f * w, 0.34f + 0.31f * w, 0.38f - 0.14f * w));
        }
        if (!flat(m)) out.line(px, line_y(r) - 10, px, py, 1.5f, kPlays);
        disc(px, py, 8, ink(0.1f, 0.11f, 0.13f));
        disc(px, py, 6.5f, kPlays);
        out.pop_clip();
    }
    void try_value(Session& s, const std::string& parameter, double v) {
        if (live_) give_parameter(s, parameter, v);
        else tried_[parameter] = v;
    }
    void pad_pointer(Session& s, ui::Element& c, const ui::PointerEventRef& ev) {
        const int tree = pad_tree();
        if (tree < 0) return;
        const an::Motion& m = at(graph_.motions, tree);
        const ui::Rect r = c.box().world;
        const auto puck = [&] {
            try_value(s, m.parameter, static_cast<double>(std::clamp(from_x(r, ev.x), low_x_, high_x_)));
            if (flat(m)) try_value(s, m.parameter_y, static_cast<double>(std::clamp(from_y(r, ev.y), low_y_, high_y_)));
            place_names(c);
            c.mark_paint_dirty();
        };
        if (ev.kind == "cancel") { drop_hold(); dirty = true; return; }
        if (ev.kind == "down") {
            if (ev.button != static_cast<int>(ui::PointerButton::Left)) return;
            if (ui::Document* doc = c.document()) doc->focus(&c);
            const auto [px, py] = puck_at(r, m);
            went_ = false;
            down_x_ = ev.x; down_y_ = ev.y;
            int hit = -1;
            for (std::size_t i = 0; i < m.children.size(); ++i) { const auto [x, y] = dot_at(r, m, static_cast<int>(i)); if (std::hypot(ev.x - x, ev.y - y) < 11) hit = static_cast<int>(i); }
            if (std::hypot(ev.x - px, ev.y - py) < 12 || hit < 0) { pick().clip = hit < 0 && std::hypot(ev.x - px, ev.y - py) >= 12 ? -1 : pick().clip; puck_held_ = true; puck(); return; }
            if (twice_.click("dot" + std::to_string(hit), ev.clicks) && holds(graph_.motions, static_cast<int>(at(m.children, hit).motion)) && at(graph_.motions, static_cast<int>(at(m.children, hit).motion)).is_tree()) {
                node_ += (node_.empty() ? "" : "/") + std::to_string(hit);
                pick().clip = -1;
                dirty = true;
                return;
            }
            pick().clip = dot_held_ = hit;
            dot_x_ = flat(m) ? at(m.children, hit).position[0] : at(m.children, hit).threshold;
            dot_y_ = at(m.children, hit).position[1];
            dirty = true;
            c.mark_paint_dirty();
            return;
        }
        if (ev.kind == "move") {
            if (puck_held_) { puck(); return; }
            if (dot_held_ < 0) return;
            if (std::fabs(ev.x - down_x_) + std::fabs(ev.y - down_y_) > 3) went_ = true;
            if (!went_) return;
            dot_x_ = rounded(from_x(r, ev.x));
            dot_y_ = rounded(from_y(r, ev.y));
            place_names(c);
            c.mark_paint_dirty();
            return;
        }
        if (ev.kind != "up") return;
        if (went_) twice_ = {};
        const int dot = dot_held_;
        const bool move = dot >= 0 && went_, held = puck_held_ || dot >= 0;
        const float x = dot_x_, y = dot_y_;
        const bool two = flat(m);
        drop_hold();
        if (move) (void)run(s, "anim.graph.set_blend_clip", two ? of_tree({{"index", num(dot)}, {"position", Value(Array{num(static_cast<double>(x)), num(static_cast<double>(y))})}}) : of_tree({{"index", num(dot)}, {"threshold", num(static_cast<double>(x))}}));
        if (held) dirty = true;
    }
    void remove_dot(Session& s) {
        if (pick().clip >= 0 && run(s, "anim.graph.remove_blend_clip", of_tree({{"index", num(pick().clip)}})).ok) pick().clip = -1;
    }

    // --- the right side -------------------------------------------------------------------------------------------------------------
    std::vector<std::string> names_of(bool numbers, bool none) const {
        std::vector<std::string> out;
        if (none) out.emplace_back("None");
        for (const an::Parameter& p : graph_.parameters) if (!numbers || p.type == an::ParameterType::Float) out.push_back(p.name);
        return out;
    }
    static std::size_t place_in(const std::vector<std::string>& names, const std::string& name) { const auto it = std::ranges::find(names, name); return it == names.end() ? 0 : static_cast<std::size_t>(it - names.begin()); }

    bool details(Session& s, ui::Element& side) {
        const bool tree = pad_state() != nullptr;
        const Wire* w = tree ? nullptr : chosen_wire();
        const int i = tree || w != nullptr || pick().boxes.size() != 1 ? -1 : find_node(pick().boxes.front());
        const Node::Kind kind = i >= 0 ? nodes_[static_cast<std::size_t>(i)].kind : Node::Kind::Exit;
        if (!tree && w == nullptr && (i < 0 || kind >= Node::Kind::Exit)) return false;
        if (tree) tree_details(s, side);
        else if (w != nullptr) for (const Link& l : std::vector<Link>(w->links)) transition_details(s, side, l);
        else if (kind == Node::Kind::State && holds(at(machines().states, nodes_[static_cast<std::size_t>(i)].index).parts, pick().part) && !synced()) part_details(s, side, nodes_[static_cast<std::size_t>(i)].index, pick().part);
        else if (kind == Node::Kind::State) state_details(s, side, nodes_[static_cast<std::size_t>(i)].index);
        else if (kind == Node::Kind::Machine) machine_details(s, side, nodes_[static_cast<std::size_t>(i)].index);
        else start_details(s, side, kind == Node::Kind::Any);
        return true;
    }
    const Wire* chosen_wire() const {
        if (pick().wire.first.empty()) return nullptr;
        for (const Wire& w : wires_) if (!w.entry && nodes_[static_cast<std::size_t>(w.from)].key == pick().wire.first && nodes_[static_cast<std::size_t>(w.to)].key == pick().wire.second) return &w;
        return nullptr;
    }
    Value link_args(const Link& l, std::initializer_list<std::pair<const char*, Value>> fields) const {
        Value v = in_layer(fields);
        v.set("from", Value(l.from));
        v.set("index", num(l.index));
        if (!l.machine.empty()) v.set("machine", Value(l.machine));
        return v;
    }
    const an::Transition* transition(const Link& l) const {
        const an::Layer& of = machines();
        const std::vector<an::Transition>* list = nullptr;
        for (const an::Machine& m : of.machines) {
            if (m.path == l.machine && !l.machine.empty()) list = l.from == "any" ? &m.any_state : &m.entry;
            for (const auto& [c, ts] : m.machine_transitions) if (at(of.machines, c).path == l.from) list = &ts;
        }
        if (const an::State* st = state_at(l.from)) list = &st->transitions;
        return list != nullptr && holds(*list, l.index) ? &at(*list, l.index) : nullptr;
    }
    void state_details(Session& s, ui::Element& side, int si) {
        const an::State& st = at(machines().states, si);
        const std::string path = st.path;
        const auto set = [this, &s, path](std::initializer_list<std::pair<const char*, Value>> fields) { return run(s, "anim.graph.set_state", of_state(path, fields)).ok; };
        ui::Element& head = title(side, st.name);
        if (!synced()) add_icon_button(head, "animgraph-remove", Icon::Trash, "Remove Animator State").on_click = [this, &s](ui::Element&) { remove_selected(s); };
        if (!synced()) text_field(row(side, "Name"), "animgraph-state-name", st.name, [this, &s, path, old = state_key(si)](const std::string& v) { if (rename_state(s, path, old, v)) turn(s); });
        const int motion = motion_of(si);
        const bool tree = holds(graph_.motions, motion) && at(graph_.motions, motion).is_tree();
        ui::Element& clip = row(side, "Motion", "Drop a clip on the state to change it");
        add_child(clip, "Label", "animgraph-state-motion", "jage-animgraph-name", plays(motion));
        ui::Element& blend = add_child(clip, "Button", "animgraph-state-blend", "", tree ? "Open" : "Blend Tree");
        blend.set_attribute("tooltip", tree ? "Opens the blend tree's pad" : "Turns the state into a blend tree, its clip the first one in it");
        blend.on_click = [this, &s, path, tree](ui::Element&) { if (tree || run(s, "anim.graph.set_blend", of_state(path, {})).ok) { pad_path_ = path; node_.clear(); pick().clip = -1; turn(s); } };
        if (synced()) return;
        number_field(row(side, "Speed"), "animgraph-speed", static_cast<double>(st.speed), [set](double v) { set({{"speed", num(v)}}); });
        const std::vector<std::string> floats = names_of(true, true), all = names_of(false, true);
        const auto pick = [&](std::string_view label, const char* key, const std::string& now, const std::vector<std::string>& from, std::string_view tip) {
            choice(row(side, label, tip), std::string("animgraph-state-") + key, from, place_in(from, now), [set, key, from](std::size_t i) { set({{key, Value(i == 0 ? std::string() : from[i])}}); });
        };
        pick("Speed Parameter", "speed_parameter", st.speed_parameter, floats, "Multiplies the speed");
        pick("Time Parameter", "time_parameter", st.time_parameter, floats, "Is the state's time, 0 at the start of the clip and 1 at its end");
        number_field(row(side, "Cycle Offset", "Where in the clip the state starts, 0 to 1"), "animgraph-state-cycle", static_cast<double>(st.cycle_offset), [set](double v) { set({{"cycle_offset", num(v)}}); });
        toggle(row(side, "Mirror", "Left and right swapped"), "animgraph-state-mirror", st.mirror, [set](bool on) { set({{"mirror", Value(on)}}); });
        pick("Mirror Parameter", "mirror_parameter", st.mirror_parameter, all, "Swaps left and right while it is on");
        toggle(row(side, "Root Motion", "The state moves the character when the animator applies root motion"), "animgraph-state-root", st.root_motion, [set](bool on) { set({{"root_motion", Value(on)}}); });
        toggle(row(side, "Write Defaults", "What no clip of the state moves goes back to its start value"), "animgraph-state-defaults", st.write_defaults, [set](bool on) { set({{"write_defaults", Value(on)}}); });
        text_field(row(side, "Tag", "A word game code can ask for"), "animgraph-state-tag", st.tag, [set](const std::string& v) { set({{"tag", Value(v)}}); });
        if (layer_ == 0 && holds(graph_.motions, motion) && !tree) {
            std::vector<std::string> modes{"Timed"};
            for (const std::string_view mode : an::distance_modes) modes.emplace_back(mode);
            choice(row(side, "Distance", "Plays by the way to a marker of the clip in place of time"), "jage-animgraph-distance", modes, place_in(modes, st.distance), [set, modes](std::size_t i) { set({{"distance", Value(i == 0 ? std::string() : modes[i])}}); });
        }
        part_list(s, side, st);
        transitions(s, side, st.transitions, {path, {}, st.name, {}, 0});
    }
    void part_list(Session& s, ui::Element& side, const an::State& st) {
        ui::Element& head = title(side, "Parts");
        head.set_attribute("tooltip", "They work while the state plays, with its weight");
        add_icon_button(head, "animgraph-part-add", Icon::Plus, "Add Animator State Part").on_click = [this, &s, path = st.path](ui::Element& e) {
            std::vector<ui::MenuItem> kinds;
            const auto all = an::move_part_kinds().all();
            for (const an::MovePartKind& k : all) if (k.on_state) kinds.push_back(item("part-" + std::string(k.name), std::string(k.title), [this, &s, path, kind = std::string(k.name)] { add_part(s, path, kind); turn(s); }));
            open_menu(e, std::move(kinds));
        };
        if (st.parts.empty()) add_child(side, "Label", "", "jage-hint", "Drag one from the panel onto the state");
        for (std::size_t i = 0; i < st.parts.size(); ++i) {
            const int index = static_cast<int>(i);
            const an::MovePart& p = st.parts[i];
            ui::Element& r = add_child(side, "VisualElement", "animgraph-part-" + std::to_string(i), "jage-animgraph-layer");
            add_icon_button(r, "animgraph-part-eye-" + std::to_string(i), p.enabled ? Icon::Eye : Icon::EyeOff, p.enabled ? "Turn the part off" : "Turn the part on").on_click = [this, &s, path = st.path, index](ui::Element&) { switch_part(s, path, index); };
            add_child(r, "Label", "", p.enabled ? "jage-animgraph-name" : "jage-animgraph-name jage-dim", part_text(p));
            r.on_click = [this, &s, index](ui::Element&) { pick().part = index; turn(s); };
            add_icon_button(r, "animgraph-part-remove-" + std::to_string(i), Icon::Trash, "Remove Animator State Part").on_click = [this, &s, path = st.path, index](ui::Element&) { (void)run(s, "anim.graph.remove_part", of_part(path, index, {})); };
        }
    }
    static bool of_body(const schema::Field& f) { return f.kind == schema::Kind::Buffer && f.type == core::fnv1a64("BodyPart"); }
    // The fields of a part with the Inspector's own rows; a value over the strength is one number, since a state's part works at strength 1.
    void part_details(Session& s, ui::Element& side, int si, int index) {
        const an::State& st = at(machines().states, si);
        const an::MovePart& p = at(st.parts, index);
        const std::string path = st.path;
        ui::Element& head = title(side, (p.kind != nullptr ? std::string(p.kind->title) : std::string("Unknown part")) + " on " + st.name);
        add_icon_button(head, "animgraph-part-back", Icon::ChevronUp, "Back to the state").on_click = [this, &s](ui::Element&) { pick().part = -1; turn(s); };
        add_icon_button(head, "animgraph-remove", Icon::Trash, "Remove Animator State Part").on_click = [this, &s](ui::Element&) { remove_selected(s); };
        const schema::Type* t = p.kind != nullptr ? schema::find_type(p.kind->fields) : nullptr;
        if (t == nullptr) { add_child(side, "Label", "", "jage-hint", "No part of this kind is in this version: it does nothing and stays in the file as it is"); return; }
        add_child(side, "Label", "", "jage-hint", std::string(p.kind->doc));
        const auto set = [this, &s, path, index](Value part, bool merge = false) {
            Value args = of_part(path, index, {{"part", std::move(part)}});
            if (merge && live_) args.set("merge", Value(true));
            (void)run(s, "anim.graph.set_part", args);
        };
        toggle(row(side, "On", "Off: the part does nothing and stays"), "animgraph-part-on", p.enabled, [set](bool on) { set(obj({{"enabled", Value(on)}})); });
        const Value fields = an::part_fields_json(p);
        const auto kept = std::make_shared<schema::Type>(*t);  // the rows' handlers point into it
        schema::Type& others = *kept;
        const bool takes = p.kind->name == "takes";
        std::erase_if(others.fields, [takes](const schema::Field& f) { return (takes && f.name == "replace") || (f.kind == schema::Kind::Struct && f.type == schema::type_hash_of<an::StrengthValue>()) || of_body(f); });
        for (const schema::Field& f : t->fields) {
            if (f.kind != schema::Kind::Struct || f.type != schema::type_hash_of<an::StrengthValue>()) continue;
            const auto& v = *reinterpret_cast<const an::StrengthValue*>(static_cast<const std::byte*>(p.fields.get()) + f.offset);
            number_field(row(side, readable_label(f.name), f.doc), "animgraph-part-" + std::string(f.name), static_cast<double>(v.at(1)), [set, name = std::string(f.name)](double to) { Value part(Object{}); part.set(name, num(to)); set(std::move(part)); });
        }
        for (const schema::Field& f : t->fields) {
            if (!of_body(f)) continue;
            Body body;
            const Value brief = an::part_to_json(p);
            if (const Value* named = brief.find(f.name); named != nullptr && named->type() == Type::Array) for (const Value& v : named->as_array()) if (v.type() == Type::String) body.push_back(v.as_string());
            body_choice(side, "Body", "animgraph-part-body", "animgraph-part-figure", body, p.enabled, [set, name = std::string(f.name)](Value parts) { Value part(Object{}); part.set(name, std::move(parts)); set(std::move(part)); });
        }
        build_component_widgets(side, others, p.kind->fields, fields, nullptr, [set, fields, kept](const FieldRef& f, const Value& v, bool merge) {
            // the whole top field goes to the command, with the one value in it changed
            const std::size_t dot = f.path.find('.');
            const std::string name = f.path.substr(0, dot);
            Value part(Object{});
            if (dot == std::string::npos) part.set(name, v);
            else {
                Value top = fields.find(name) != nullptr ? *fields.find(name) : Value(Object{});
                Value* in = &top;
                for (std::size_t from = dot + 1; in != nullptr;) {
                    const std::size_t to = f.path.find('.', from);
                    const std::string key = f.path.substr(from, to == std::string::npos ? std::string::npos : to - from);
                    if (in->type() == Type::Array) in = std::strtoul(key.c_str(), nullptr, 10) < in->as_array().size() ? &in->as_array()[std::strtoul(key.c_str(), nullptr, 10)] : nullptr;
                    else if (to == std::string::npos) { in->set(key, v); break; }
                    else in = const_cast<Value*>(in->find(key));
                    if (to == std::string::npos) { if (in != nullptr) *in = v; break; }
                    from = to + 1;
                }
                part.set(name, std::move(top));
            }
            set(std::move(part), merge);
        });
        if (p.kind->name == "signal") if (ui::Element* field = side.find("field-" + std::string(p.kind->fields) + "-event")) event_names(s, *field, [set](Value part) { set(std::move(part)); });
    }
    // The names of the project's signals beside an event's field: signals of graphs and movement modifiers, events of clips.
    void event_names(Session& s, ui::Element& field, const std::function<void(Value)>& set) {
        read_event_names(s);
        add_icon_button(field, "animgraph-event-names", Icon::List, "Events of This Project").on_click = [this, set](ui::Element& e) {
            std::set<std::string> names;
            for (const an::Layer& l : graph_.layers) for (const an::State& st : l.states) for (const an::MovePart& p : st.parts) signals_in(an::part_to_json(p), names);
            { const std::lock_guard lock(events_->mutex); names.insert(events_->names.begin(), events_->names.end()); }
            std::vector<ui::MenuItem> items;
            for (const std::string& name : names) items.push_back(item("event-" + name, name, [set, name] { set(obj({{"event", Value(name)}})); }));
            if (items.empty()) items.push_back(item("no-event", "No signal in this project yet", [] {}, false));
            open_menu(e, std::move(items));
        };
    }
    static void signals_in(const Value& v, std::set<std::string>& names) {
        if (v.type() == Type::Array) { for (const Value& one : v.as_array()) signals_in(one, names); return; }
        if (v.type() != Type::Object) return;
        const Value *kind = v.find("kind"), *event = v.find("event");
        if (kind != nullptr && event != nullptr && kind->type() == Type::String && event->type() == Type::String && kind->as_string() == "signal" && !event->as_string().empty()) names.insert(event->as_string());
        for (const auto& [key, one] : v.as_object()) if (one.type() == Type::Array || one.type() == Type::Object) signals_in(one, names);
    }
    void read_event_names(Session& s) {
        if (s.assets() == nullptr) return;
        const assets::Database::Contents of = s.assets()->contents();
        if (events_of_ == std::pair(of.revision, s.project_revision())) return;
        events_of_ = {of.revision, s.project_revision()};
        std::vector<std::string> files;
        for (const auto& r : of.records)
            if (r != nullptr && (r->path.ends_with(".animgraph.json") || r->path.ends_with(".movemod.json") || r->path.ends_with(".clip.json")))
                if (std::string full = s.assets()->checked_file(r->path); !full.empty()) files.push_back(std::move(full));
        auto work = [into = events_, files = std::move(files)] {
            std::set<std::string> names;
            for (const std::string& file : files) {
                std::string text;
                Value doc;
                core::json::ParseError error;
                if (!platform::read_text(file, text) || !core::json::parse(text, doc, error)) continue;
                if (!file.ends_with(".clip.json")) { signals_in(doc, names); continue; }
                if (const Value* events = doc.find("events"); events != nullptr && events->type() == Type::Array)
                    for (const Value& e : events->as_array()) if (const Value* name = e.find("name"); name != nullptr && name->type() == Type::String && !name->as_string().empty()) names.insert(name->as_string());
            }
            const std::lock_guard lock(into->mutex);
            into->names = std::move(names);
        };
        if (!jobs::started()) { work(); return; }
        jobs::JobDesc job;
        job.name = "animation-event-names";
        job.subsystem = "editor";
        job.top_level = true;
        job.background = true;
        job.fn = std::move(work);
        jobs::run(std::move(job));
    }
    void transitions(Session& s, ui::Element& side, const std::vector<an::Transition>& ts, const Link& of) {
        title(side, "Transitions");
        if (ts.empty()) add_child(side, "Label", "", "jage-hint", "Drag from its edge to another state");
        for (std::size_t i = 0; i < ts.size(); ++i) {
            Link l = of;
            l.index = static_cast<int>(i);
            l.target = name_of(ts[i].target, ts[i]);
            ui::Element& r = add_child(side, "VisualElement", "animgraph-transition-" + std::to_string(i), "jage-animgraph-layer");
            add_child(r, "Label", "", ts[i].mute ? "jage-animgraph-name jage-dim" : "jage-animgraph-name", l.target);
            r.on_click = [this, &s, l](ui::Element&) {
                for (const Wire& w : wires_) for (const Link& o : w.links) if (o.from == l.from && o.machine == l.machine && o.index == l.index) { pick().wire = {nodes_[static_cast<std::size_t>(w.from)].key, nodes_[static_cast<std::size_t>(w.to)].key}; pick().boxes.clear(); turn(s); return; }
            };
            add_icon_button(r, "animgraph-transition-remove-" + std::to_string(i), Icon::Trash, "Remove Animator Transition").on_click = [this, &s, l](ui::Element&) { (void)run(s, "anim.graph.remove_transition", link_args(l, {})); };
        }
    }
    void transition_details(Session& s, ui::Element& side, const Link& l) {
        const an::Transition* t = transition(l);
        if (t == nullptr) return;
        const std::string id = "animgraph-link-" + std::to_string(l.index) + "-";
        const auto set = [this, &s, l](std::initializer_list<std::pair<const char*, Value>> fields) { (void)run(s, "anim.graph.set_transition", link_args(l, fields)); };
        ui::Element& head = title(side, l.source + " to " + l.target);
        add_icon_button(head, id + "remove", Icon::Trash, "Remove Animator Transition").on_click = [this, &s, l](ui::Element&) { if (run(s, "anim.graph.remove_transition", link_args(l, {})).ok) pick().wire = {}; };
        // the conditions: all of them have to hold
        const std::vector<an::Condition> conditions = t->conditions;
        const auto write = [set, first = conditions.empty() && t->has_exit_time](const std::vector<an::Condition>& cs) {
            Array out;
            for (const an::Condition& c : cs) out.push_back(obj({{"parameter", Value(c.parameter)}, {"mode", Value(mode_name(c.mode))}, {"threshold", num(static_cast<double>(c.threshold))}}));
            if (first) set({{"conditions", Value(std::move(out))}, {"has_exit_time", Value(false)}});  // from now on the condition decides
            else set({{"conditions", Value(std::move(out))}});
        };
        for (std::size_t i = 0; i < conditions.size(); ++i) {
            const an::Condition& c = conditions[i];
            const std::string n = id + "condition-" + std::to_string(i) + "-";
            ui::Element& r = add_child(side, "VisualElement", "", "jage-animgraph-parameter");
            const std::vector<std::string> names = names_of(false, false);
            const int p = graph_.parameter(c.parameter);
            std::vector<std::string> shown = names;
            if (p < 0) shown.push_back(c.parameter + " (missing)");
            choice(r, n + "parameter", shown, p < 0 ? names.size() : static_cast<std::size_t>(p), [this, conditions, i, write](std::size_t to) {
                if (to >= graph_.parameters.size()) return;
                std::vector<an::Condition> next = conditions;
                const an::Parameter& of = graph_.parameters[to];
                next[i].parameter = of.name;
                const bool value = of.type == an::ParameterType::Float || of.type == an::ParameterType::Int, was = next[i].mode != an::ConditionMode::If && next[i].mode != an::ConditionMode::IfNot;
                if (value != was) next[i].mode = value ? an::ConditionMode::Greater : an::ConditionMode::If;
                write(next);
            });
            const an::ParameterType type = p >= 0 ? at(graph_.parameters, p).type : an::ParameterType::Float;
            if (type == an::ParameterType::Trigger) { condition_remove(r, n, conditions, i, write); continue; }
            static const std::vector<std::pair<std::string, an::ConditionMode>> values{{"Greater", an::ConditionMode::Greater}, {"Less", an::ConditionMode::Less}, {"Equals", an::ConditionMode::Equals}, {"Not Equal", an::ConditionMode::NotEqual}};
            static const std::vector<std::pair<std::string, an::ConditionMode>> flags{{"True", an::ConditionMode::If}, {"False", an::ConditionMode::IfNot}};
            const auto& modes = type == an::ParameterType::Bool ? flags : values;
            std::vector<std::string> texts;
            std::size_t now = 0;
            for (std::size_t k = 0; k < modes.size(); ++k) { texts.push_back(modes[k].first); if (modes[k].second == c.mode) now = k; }
            choice(r, n + "mode", texts, now, [conditions, i, write, &modes](std::size_t to) { std::vector<an::Condition> next = conditions; next[i].mode = modes[to].second; write(next); });
            if (type != an::ParameterType::Bool) number_field(r, n + "threshold", static_cast<double>(c.threshold), [conditions, i, write](double v) { std::vector<an::Condition> next = conditions; next[i].threshold = static_cast<float>(v); write(next); }, "jage-animgraph-number");
            condition_remove(r, n, conditions, i, write);
        }
        ui::Element& more = add_icon_text_button(side, id + "condition-add", Icon::Plus, "Condition", "Adds a condition; all of them have to hold. The first one takes the place of the exit time");
        more.set_enabled(!graph_.parameters.empty());
        more.on_click = [this, conditions, write](ui::Element&) {
            std::vector<an::Condition> next = conditions;
            const Value first = first_condition();
            an::Condition c;
            c.parameter = first.find("parameter")->as_string();
            c.mode = first.find("mode")->as_string() == "if" ? an::ConditionMode::If : an::ConditionMode::Greater;
            next.push_back(std::move(c));
            write(next);
        };
        if (l.from == "entry") return;
        const bool of_machine = l.from != "any" && state_at(l.from) == nullptr;
        if (!of_machine) {
            toggle(row(side, "Has Exit Time", "Waits until the state has played this far"), id + "has_exit_time", t->has_exit_time, [set](bool on) { set({{"has_exit_time", Value(on)}}); });
            if (t->has_exit_time) number_field(row(side, "Exit Time", "1 is the end of the clip"), id + "exit_time", static_cast<double>(t->exit_time), [set](double v) { set({{"exit_time", num(v)}}); });
        }
        number_field(row(side, t->fixed_duration ? "Duration (s)" : "Duration (share)", "How long both states blend"), id + "duration", static_cast<double>(t->duration), [set](double v) { set({{"duration", num(std::max(0.0, v))}}); });
        toggle(row(side, "In Seconds", "Off: a share of the source state's length"), id + "fixed_duration", t->fixed_duration, [set](bool on) { set({{"fixed_duration", Value(on)}}); });
        number_field(row(side, "Offset", "Where in the next state it begins, 0 to 1"), id + "offset", static_cast<double>(t->offset), [set](double v) { set({{"offset", num(v)}}); });
        static const std::vector<std::string> who{"None", "Source", "Destination", "Source then Destination", "Destination then Source"}, words{"none", "source", "destination", "source_then_destination", "destination_then_source"};
        choice(row(side, "Interruption", "Whose transitions may break this one off"), id + "interruption", who, static_cast<std::size_t>(t->interruption), [set](std::size_t i) { set({{"interruption", Value(words[i])}}); });
        if (l.from == "any") toggle(row(side, "To Itself", "Also while its target plays already"), id + "can_transition_to_self", t->can_transition_to_self, [set](bool on) { set({{"can_transition_to_self", Value(on)}}); });
        toggle(row(side, "Mute", "It never fires"), id + "mute", t->mute, [set](bool on) { set({{"mute", Value(on)}}); });
        toggle(row(side, "Solo", "Of its source only the solo ones fire"), id + "solo", t->solo, [set](bool on) { set({{"solo", Value(on)}}); });
    }
    static void condition_remove(ui::Element& r, const std::string& n, const std::vector<an::Condition>& conditions, std::size_t i, const std::function<void(const std::vector<an::Condition>&)>& write) {
        add_icon_button(r, n + "remove", Icon::Trash, "Remove the condition").on_click = [conditions, i, write](ui::Element&) { std::vector<an::Condition> next = conditions; next.erase(next.begin() + static_cast<std::ptrdiff_t>(i)); write(next); };
    }
    static std::string mode_name(an::ConditionMode m) {
        switch (m) {
            case an::ConditionMode::If: return "if";
            case an::ConditionMode::IfNot: return "if_not";
            case an::ConditionMode::Greater: return "greater";
            case an::ConditionMode::Less: return "less";
            case an::ConditionMode::Equals: return "equals";
            case an::ConditionMode::NotEqual: return "not_equal";
        }
        return "if";
    }
    void machine_details(Session& s, ui::Element& side, int mi) {
        const an::Machine& m = at(machines().machines, mi);
        ui::Element& head = title(side, m.name);
        add_icon_button(head, "animgraph-remove", Icon::Trash, "Remove Sub-State Machine").on_click = [this, &s](ui::Element&) { remove_selected(s); };
        text_field(row(side, "Name"), "animgraph-machine-name", m.name, [this, &s, path = m.path, old = machine_key(mi)](const std::string& v) { if (rename_machine(s, path, old, v)) turn(s); });
        add_child(side, "Button", "animgraph-machine-open", "", "Open").on_click = [this, &s, path = m.path](ui::Element&) { leave(); group_ = path; turn(s); };
        for (const auto& [c, ts] : at(machines().machines, m.parent).machine_transitions) if (c == mi) transitions(s, side, ts, {m.path, {}, m.name, {}, 0});
    }
    void start_details(Session& s, ui::Element& side, bool any) {
        const an::Machine& view = at(machines().machines, machine_);
        title(side, any ? "Any State" : "Entry");
        add_child(side, "Label", "", "jage-hint", any ? "Its transitions fire from whatever state plays" : view.default_state >= 0 ? "Starts in " + at(machines().states, view.default_state).name + " unless a transition below fires" : "No state to start in yet");
        transitions(s, side, any ? view.any_state : view.entry, {any ? "any" : "entry", view.path, any ? "Any State" : "Entry", {}, 0});
        if (any || graph_.parameters.empty() || view.states.empty()) return;
        std::vector<std::string> names{"Add on a condition to..."}, paths{{}};
        for (const int si : view.states) { names.push_back(at(machines().states, si).name); paths.push_back(at(machines().states, si).path); }
        choice(side, "animgraph-entry-to", names, 0, [this, &s, paths, path = view.path](std::size_t i) {
            if (i != 0) (void)run(s, "anim.graph.add_transition", in_layer({{"from", Value("entry")}, {"machine", Value(path)}, {"to", Value(paths[i])}, {"conditions", Value(Array{first_condition()})}}));
        });
    }
    void tree_details(Session& s, ui::Element& side) {
        const int mi = pad_tree();
        if (mi < 0) return;
        const an::Motion& m = at(graph_.motions, mi);
        const auto set = [this, &s](std::initializer_list<std::pair<const char*, Value>> fields) { (void)run(s, "anim.graph.set_blend", of_tree(fields)); };
        title(side, "Blend Tree");
        static const std::vector<std::string> types{"1D", "2D Simple Directional", "2D Freeform Directional", "2D Freeform Cartesian", "Direct"}, words{"1d", "2d_directional", "2d_freeform_directional", "2d_freeform_cartesian", "direct"};
        choice(row(side, "Type"), "animgraph-blend-type", types, static_cast<std::size_t>(m.blend), [set](std::size_t i) { set({{"type", Value(words[i])}}); });
        const std::vector<std::string> floats = names_of(true, false);
        if (m.blend != an::BlendType::Direct) choice(row(side, flat(m) ? "Parameter X" : "Parameter"), "animgraph-blend-parameter", floats, place_in(floats, m.parameter), [set, floats](std::size_t i) { set({{"parameter", Value(floats[i])}}); });
        if (flat(m)) choice(row(side, "Parameter Y"), "animgraph-blend-parameter-y", floats, place_in(floats, m.parameter_y), [set, floats](std::size_t i) { set({{"parameter_y", Value(floats[i])}}); });
        if (m.blend == an::BlendType::Direct) toggle(row(side, "Normalized", "Shares over 1 in all are scaled to 1"), "animgraph-blend-normalized", m.normalized_blend, [set](bool on) { set({{"normalized", Value(on)}}); });
        ui::Element& head = title(side, "Clips");
        add_icon_button(head, "animgraph-blend-add-tree", Icon::Plus, "Add a blend tree inside this one").on_click = [this, &s](ui::Element&) { (void)run(s, "anim.graph.add_blend_clip", of_tree({{"tree", Value(true)}})); };
        for (std::size_t i = 0; i < m.children.size(); ++i) {
            const an::BlendChild& c = m.children[i];
            const std::string n = std::to_string(i);
            const int index = static_cast<int>(i);
            const auto child = [this, &s, index](std::initializer_list<std::pair<const char*, Value>> fields) { Value v = of_tree(fields); v.set("index", num(index)); (void)run(s, "anim.graph.set_blend_clip", v); };
            ui::Element& r = add_child(side, "VisualElement", "animgraph-blend-clip-" + n, index == pick().clip ? "jage-animgraph-layer jage-animgraph-layer--on" : "jage-animgraph-layer");
            add_child(r, "Label", "", "jage-animgraph-name", child_name(c));
            r.on_click = [this, &s, index](ui::Element&) { pick().clip = index; turn(s); };
            if (flat(m)) {
                number_field(r, "animgraph-blend-x-" + n, static_cast<double>(c.position[0]), [child, y = c.position[1]](double v) { child({{"position", Value(Array{num(v), num(static_cast<double>(y))})}}); }, "jage-animgraph-number");
                number_field(r, "animgraph-blend-y-" + n, static_cast<double>(c.position[1]), [child, x = c.position[0]](double v) { child({{"position", Value(Array{num(static_cast<double>(x)), num(v)})}}); }, "jage-animgraph-number");
            } else if (m.blend == an::BlendType::Simple1D) number_field(r, "animgraph-blend-x-" + n, static_cast<double>(c.threshold), [child](double v) { child({{"threshold", num(v)}}); }, "jage-animgraph-number");
            else choice(r, "animgraph-blend-direct-" + n, floats, place_in(floats, c.direct_parameter), [child, floats](std::size_t k) { child({{"parameter", Value(floats[k])}}); });
            if (index != pick().clip) continue;
            ui::Element& more = add_child(side, "VisualElement", "", "jage-animgraph-card");
            number_field(row(more, "Speed"), "animgraph-blend-speed", static_cast<double>(c.time_scale), [child](double v) { child({{"time_scale", num(v)}}); });
            number_field(row(more, "Cycle Offset"), "animgraph-blend-cycle", static_cast<double>(c.cycle_offset), [child](double v) { child({{"cycle_offset", num(v)}}); });
            toggle(row(more, "Mirror"), "animgraph-blend-mirror", c.mirror, [child](bool on) { child({{"mirror", Value(on)}}); });
            if (holds(graph_.motions, static_cast<int>(c.motion)) && at(graph_.motions, static_cast<int>(c.motion)).is_tree())
                add_child(more, "Button", "animgraph-blend-open", "", "Open").on_click = [this, &s, n](ui::Element&) { node_ += (node_.empty() ? "" : "/") + n; pick().clip = -1; turn(s); };
            add_icon_text_button(more, "animgraph-blend-remove", Icon::Trash, "Remove", "Remove Blend Tree Clip").on_click = [this, &s](ui::Element&) { remove_dot(s); };
        }
    }

    // --- the small figure -------------------------------------------------------------------------------------------------------------
    MotionSubject subject(std::string& name) const {
        MotionSubject what;
        what.layer = layer_;
        const an::Layer& l = machines();
        if (!heard_.empty()) { what.clip = heard_; what.key = "clip|" + heard_; name = heard_name_; return what; }
        const an::State* st = pad_state();
        if (const Wire* w = st == nullptr ? chosen_wire() : nullptr; w != nullptr && !w->links.empty()) {
            const Link& of = w->links.front();
            name = of.source + " to " + of.target;
            if (subject_of_transition(graph_, layer_, of.from, of.machine, of.index, what)) return what;
        }
        int machine = machine_;
        if (st == nullptr && pick().boxes.size() == 1) if (const int i = find_node(pick().boxes.front()); i >= 0) {
            const Node& n = nodes_[static_cast<std::size_t>(i)];
            if (n.kind == Node::Kind::State) st = &at(l.states, n.index);
            else if (n.kind == Node::Kind::Machine) machine = n.index;
        }
        what.state = st != nullptr ? state_index(*st) : at(l.machines, machine).default_state;
        if (!holds(l.states, what.state)) what.state = l.states.empty() ? -1 : 0;
        name = holds(l.states, what.state) ? at(l.states, what.state).name : std::string();
        what.key = std::to_string(layer_) + "|state|" + (holds(l.states, what.state) ? at(l.states, what.state).path : std::string());
        return what;
    }
    std::map<std::string, double> preview_values() const {
        std::map<std::string, double> out = tried_;
        for (std::size_t i = 0; live_ && i < graph_.parameters.size() && i < shown_.values.size(); ++i) if (graph_.parameters[i].type != an::ParameterType::Trigger) out[graph_.parameters[i].name] = static_cast<double>(shown_.values[i]);
        return out;
    }
    std::string preview_figure() const {
        const Value* all = state.find("figures");
        const Value* own = all != nullptr ? all->find(path_) : nullptr;
        return own != nullptr && own->type() == Type::String ? own->as_string() : std::string();
    }
    void set_figure(Session& s, const std::string& model) {
        Value all = state.find("figures") != nullptr ? *state.find("figures") : Value(Object{});
        all.set(path_, Value(model));
        state.set("figures", std::move(all));
        s.animation_graph_view = state;
        dirty = true;
    }
    static std::string model_in(Session& s, const ui::DragData& d) {
        if (d.type == "assets" && s.assets() != nullptr) for (const std::string& path : d.items) if (const auto r = s.assets()->find_path(path); r != nullptr && r->kind == assets::Kind::Model) return path;
        return {};
    }
    void preview(Session& s, ui::Element& body) {
        MotionPreview& p = motion_preview(s);
        std::string name;
        MotionSubject what = subject(name);
        p.show(s, graph_, path_, std::move(what), preview_values(), preview_figure());
        ui::Element& side = add_child(body, "VisualElement", "animgraph-preview-side", "jage-animgraph-detail jage-col");
        title(side, name.empty() ? "Preview" : name);
        ui::Element& view = add_child(side, "Image", "animgraph-preview", "jage-animgraph-view");
        view.set_attribute("src", "motion:figure");
        view.set_attribute("tooltip", (p.figure().empty() ? std::string("The bones of the clip") : "Played on " + p.figure()) + "\nDrag to turn it. Drop a model here to play on that one");
        view.on_pointer = [this, &p](ui::Element&, const ui::PointerEventRef& ev) {
            if (ev.kind == "down" && ev.button == static_cast<int>(ui::PointerButton::Left)) { turning_ = true; down_x_ = ev.x; down_y_ = ev.y; }
            else if (ev.kind == "move" && turning_) {
                p.look(p.yaw - (ev.x - down_x_) * 0.01f, p.pitch + (ev.y - down_y_) * 0.01f);
                down_x_ = ev.x;
                down_y_ = ev.y;
            } else if (ev.kind == "up" || ev.kind == "cancel") turning_ = false;
        };
        view.on_drag_over = [&s](ui::Element&, ui::DragEvent& ev) {
            if (ev.data.type != "assets") return;
            const std::string model = model_in(s, ev.data);
            ev.accepted = !model.empty();
            ev.refused = model.empty();
            ev.verb = model.empty() ? "No model in it" : "Play on " + std::string(platform::file_name(model));
        };
        view.on_drop = [this, &s](ui::Element&, ui::DragEvent& ev) { if (const std::string model = model_in(s, ev.data); !model.empty()) set_figure(s, model); };
        view.on_context_menu = [this, &s, &p](ui::Element& e, const ui::PointerEvent& ev) {
            open_menu(e, ev.x, ev.y, {item("preview-front", "From the Front", [&p] { p.look(0, 0.1f); }), item("preview-side", "From the Side", [&p] { p.look(1.5708f, 0.1f); }), ui::MenuItem::line(),
                                      item("preview-own", "Play on the Scene's Character", [this, &s] { set_figure(s, {}); }, !preview_figure().empty())});
        };
        add_child(view, "Label", "animgraph-preview-line", "jage-animgraph-empty", p.line());
        ui::Element& bar = add_child(side, "VisualElement", "", "jage-toolbar");
        add_icon_button(bar, "animgraph-preview-play", p.playing ? Icon::Pause : Icon::Play, p.playing ? "Pause the preview" : "Play the preview").on_click = [this, &p](ui::Element&) { p.playing = !p.playing; dirty = true; };
        ui::Element& time = add_child(bar, "Canvas", "animgraph-preview-time", "jage-grow jage-animgraph-scrub");
        time.set_attribute("tooltip", "Drag to a moment. The bright stretch is the transition");
        time.on_paint = [&p](ui::Element& e, ui::DrawList& out, const ui::Rect&) {
            const ui::Rect r = e.box().world;
            const float w = r.width - 8, mid = r.y + r.height / 2, round[4] = {2, 2, 2, 2}, disc[4] = {5, 5, 5, 5};
            const auto x_of = [&](double at_time) { return r.x + 4 + w * static_cast<float>(p.seconds() > 0 ? std::clamp(at_time / p.seconds(), 0.0, 1.0) : 0.0); };
            out.rect(ui::Rect{r.x + 4, mid - 2, w, 4}, kOff, round);
            if (p.blend_to() > p.blend_from()) out.rect(ui::Rect{x_of(p.blend_from()), mid - 2, std::max(2.0f, x_of(p.blend_to()) - x_of(p.blend_from())), 4}, kPlays, round);
            else out.rect(ui::Rect{r.x + 4, mid - 2, x_of(p.time()) - r.x - 4, 4}, kChosen, round);
            out.rect(ui::Rect{x_of(p.time()) - 5, mid - 5, 10, 10}, kText, disc);
        };
        time.on_pointer = [this, &p](ui::Element& e, const ui::PointerEventRef& ev) {
            if (ev.kind == "up" || ev.kind == "cancel") { if (scrubbing_) dirty = true; scrubbing_ = false; return; }
            if (ev.kind == "down" && ev.button == static_cast<int>(ui::PointerButton::Left)) scrubbing_ = true;
            if (!scrubbing_ || (ev.kind != "down" && ev.kind != "move")) return;
            const ui::Rect r = e.box().world;
            p.playing = false;
            p.seek(std::clamp(static_cast<double>((ev.x - r.x - 4) / std::max(1.0f, r.width - 8)), 0.0, 1.0) * p.seconds());
            e.mark_paint_dirty();
        };
        add_child(side, "Label", "animgraph-preview-clock", "jage-dim", clock(p));
    }
    static std::string clock(const MotionPreview& p) {
        char text[64];
        std::snprintf(text, sizeof text, "%.2f of %.2f s", p.time(), p.seconds());
        return p.ready() ? text : std::string();
    }
    void play_preview(Session& s, ui::Element& root, double dt) {
        ui::Element* view = root.find("animgraph-preview");
        if (view == nullptr || dirty) return;
        MotionPreview& p = motion_preview(s);
        p.set_size(static_cast<std::uint32_t>(std::max(0.0f, view->box().world.width * 2)));
        const double was = p.time();
        const bool stood = p.ready();
        p.advance(s, dt);
        if (p.ready() != stood || p.time() != was) {
            if (ui::Element* line = view->find("animgraph-preview-line")) line->set_text(p.line());
            if (ui::Element* time = root.find("animgraph-preview-clock")) time->set_text(clock(p));
            if (ui::Element* time = root.find("animgraph-preview-time")) time->mark_paint_dirty();
        }
    }

    // --- the running figure ---------------------------------------------------------------------------------------------------------
    void find_figure(Session& s) {
        ecs::World* w = s.playing() ? s.world() : nullptr;
        if (w == nullptr || path_.empty()) { live_ = false; figure_ = {}; figures_.clear(); return; }
        const auto runs = [&](ecs::Entity e) { return e.valid() && w->alive(e) && w->has<an::Animator>(e) && graph_path_of(s, w->get_read<an::Animator>(e)->graph.id) == path_; };
        if (!dirty && runs(figure_)) { live_ = true; return; }
        const ecs::Entity was = figure_;
        figures_.clear();
        const an::NameOf name = an::name_resolver();
        ecs::Query q(*w, ecs::QueryDesc{{ecs::type_id<an::Animator>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (const ecs::Entity e = v.entities()[r]; runs(e)) figures_.emplace_back(e, name ? name(*w, e) : std::to_string(e.id()));
        figure_ = figures_.empty() ? ecs::Entity{} : figures_.front().first;
        for (const auto& [e, n] : figures_) if (e == was) figure_ = was;
        live_ = figure_.valid();
    }
    // The state that plays, its time, a transition under way, the parameters and the pad's puck, shown in the elements that are there.
    void follow_play(Session& s, ui::Element& root) {
        if (!live_ || s.world() == nullptr) return;
        const auto def = an::definition_of(*s.world(), figure_);
        const auto* st = s.world()->get_read<an::AnimatorState>(figure_);
        if (def == nullptr || st == nullptr || !holds(def->graph.layers, layer_) || st->layers.size() != def->graph.layers.size()) return;
        const an::Layer& of = machine_layer() < static_cast<int>(def->graph.layers.size()) ? at(def->graph.layers, machine_layer()) : at(def->graph.layers, layer_);
        const an::AnimatorLayerState& ls = st->layers[static_cast<std::size_t>(layer_)];
        const auto shown_key = [&](int i) {
            if (!holds(of.states, i)) return std::string();
            const an::State* here = state_at(at(of.states, i).path);
            const int box = here != nullptr && pad_path_.empty() ? node_of(state_index(*here)) : -1;
            return box >= 0 ? nodes_[static_cast<std::size_t>(box)].key : std::string();
        };
        Shown now;
        now.active = shown_key(ls.state);
        now.next = shown_key(ls.next);
        now.progress = ls.next >= 0 ? std::clamp(ls.progress, 0.0f, 1.0f) : 0;
        now.values.assign(st->parameters.data(), st->parameters.data() + st->parameters.size());
        ui::Element* c = root.find("animgraph-canvas");
        if (c != nullptr) {
            if (now.active != shown_.active || now.next != shown_.next || !shown_.valid) {
                for (const Node& n : nodes_) light(*c, n.key, "jage-graph-node--active", !n.key.empty() && (n.key == now.active || n.key == now.next));
                c->mark_paint_dirty();
            } else if (now.progress != shown_.progress) c->mark_paint_dirty();
            for (const auto& [key, time] : {std::pair<const std::string&, double>{now.active, core::normalized(ls.time)}, {now.next, core::normalized(ls.next_time)}})
                if (ui::Element* bar = key.empty() ? nullptr : c->find("ag-time-" + key)) {
                    char css[48];
                    std::snprintf(css, sizeof css, "width: %.0f%%;", (time - std::floor(time)) * 100);
                    bar->set_inline_style(css);
                }
        }
        const bool values = now.values != shown_.values || !shown_.valid;
        shown_ = std::move(now);
        shown_.valid = true;
        if (!values) return;
        const ui::Document* doc = root.document();
        for (std::size_t i = 0; i < graph_.parameters.size() && i < shown_.values.size(); ++i) if (ui::Element* f = root.find("animgraph-parameter-value-" + std::to_string(i)); f != nullptr && (doc == nullptr || doc->focused() != f)) {
            if (graph_.parameters[i].type == an::ParameterType::Bool) f->set_checked(shown_.values[i] != 0);
            else if (graph_.parameters[i].type != an::ParameterType::Trigger) f->set_text(number(static_cast<double>(shown_.values[i])));
        }
        if (ui::Element* p = root.find("animgraph-pad")) { place_names(*p); p->mark_paint_dirty(); }
    }

    an::Graph graph_;
    std::string path_, status_, search_, project_;
    int layer_ = 0;
    std::string group_, pad_path_, node_;  // the sub-state machine that is open, the state whose blend tree is, the tree inside that one
    int machine_ = 0;                      // group_'s index
    std::vector<Node> nodes_;
    std::vector<Wire> wires_;
    std::string drag_, armed_, hover_;
    std::string_view part_;
    bool wiring_ = false, panning_ = false, went_ = false, puck_held_ = false;
    int dot_held_ = -1;  // a clip of the blend tree
    float dot_x_ = 0, dot_y_ = 0, down_x_ = 0, down_y_ = 0, drag_x_ = 0, drag_y_ = 0, wire_x_ = 0, wire_y_ = 0, pan_x_ = 0, pan_y_ = 0;
    float low_x_ = 0, high_x_ = 1, low_y_ = 0, high_y_ = 1;
    std::map<std::string, double> tried_;  // the puck's values while nothing runs
    DoubleClick twice_;
    std::string naming_, name_, name_place_;  // the box whose name is being typed, the text so far, where its field lies
    bool focus_name_ = false, focus_canvas_ = false;
    struct EventNames { std::mutex mutex; std::set<std::string> names; };
    std::shared_ptr<EventNames> events_ = std::make_shared<EventNames>();
    std::pair<std::uint64_t, std::uint64_t> events_of_{};
    static constexpr float kPartsTop = 43, kPartRow = 20;  // the rows of a state's parts below its clip
    GraphChoice none_;
    GraphChoice* pick_ = &none_;
    std::uint64_t view_ = 0;
    std::string mark_;                     // what was chosen at the last build
    bool again_ = false;
    bool settings_ = false;                // it fills the Inspector in place of the panel
    int part_held_ = -1;
    float zoom_ = 1;
    bool turning_ = false, scrubbing_ = false;
    std::string heard_, heard_name_;       // a clip of the list, played alone
    std::vector<ClipRow> clips_;
    std::map<std::string, std::string> clip_names_;  // by asset id
    std::uint64_t clips_of_ = 0, clips_project_ = 0;
    bool live_ = false;
    ecs::Entity figure_;
    std::vector<std::pair<ecs::Entity, std::string>> figures_;
    Shown shown_;
};
}  // namespace

std::unique_ptr<Panel> make_animation_graph_panel() { return std::make_unique<GraphPanel>(); }

struct GraphSettings::Of { GraphPanel panel; };
GraphSettings::GraphSettings() : of_(std::make_unique<Of>()) {}
GraphSettings::~GraphSettings() = default;
bool GraphSettings::build(Session& s, ui::Element& root) { return of_->panel.settings(s, root); }

}  // namespace jage::editor
