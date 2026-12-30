// The Animation Graph panel and the commands anim.graph.* (manual 32, "Editor").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/animation_preview.hpp"
#include "held_flush.hpp"
#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/components.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/move_parts.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace an = jage::animation;
namespace p = jage::platform;
namespace ui = jage::ui;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

namespace {
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value parse(std::string_view text) { Value v; jage::core::json::ParseError e; if (!jage::core::json::parse(text, v, e)) std::printf("    %s\n", e.message.c_str()); return v; }
constexpr const char* kModel = "animals/adventurer.glb";  // its takes: Idle, Walk, Attack
constexpr const char* kFile = "animation/Body.animgraph.json";

struct Bench {
    jage::test::TempDir dir{"animation-graph", false};
    ed::Session s;
    bool open() {
        std::string error;
        std::vector<std::uint8_t> glb;
        const std::string& root = dir.path();
        if (!jage::scene::Project::create(root, "demo", error) || !p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb)) return false;
        if (!p::create_directories(p::join(root, "assets/animals")) || !p::write_file(p::join(root, "assets/animals/adventurer.glb"), glb)) return false;
        { jage::assets::Database db(root); if (!db.open()) return false; db.scan(); if (!db.save()) return false; }
        return s.open_project(root, error) && s.assets() != nullptr;
    }
    std::string full(const char* path) const { return p::join(dir.path(), std::string("assets/") + path); }
    std::string text(const char* path = kFile) const { std::string t; (void)p::read_text(full(path), t); return t; }
    std::string take(const char* name) { const auto r = s.assets()->find_path(kModel); if (r != nullptr) for (const auto& x : r->subassets) if (x.name == std::string("clip:") + name) return x.id.str(); return {}; }
    bool run(const char* command, std::string_view args, const char* path = kFile) {
        Value v = parse(args);
        v.set("path", Value(path));
        const ed::CommandResult r = s.run(command, v);
        if (!r.ok) std::printf("    %s %.*s: %s\n", command, static_cast<int>(args.size()), args.data(), r.error.c_str());
        return r.ok;
    }
    an::Graph graph(const char* path = kFile) const {
        an::Graph g;
        std::vector<std::string> issues;
        (void)an::graph_from_json(parse(text(path)), g, issues);
        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        return g;
    }
};

// What a graph plays, without the names and the order of its motions.
std::string describe(const an::Graph& g) {
    std::string out;
    const auto n = [](double v) { char t[32]; std::snprintf(t, sizeof t, "%g", v); return std::string(t); };
    const std::function<std::string(int)> motion = [&](int m) -> std::string {
        if (m < 0) return "none";
        const an::Motion& of = g.motions[static_cast<std::size_t>(m)];
        if (!of.is_tree()) return of.clip;
        std::string t = "tree" + std::to_string(static_cast<int>(of.blend)) + "(" + of.parameter + "," + of.parameter_y;
        for (const an::BlendChild& c : of.children) t += "; " + n(static_cast<double>(c.threshold)) + "," + n(static_cast<double>(c.position[0])) + "," + n(static_cast<double>(c.position[1])) + " x" + n(static_cast<double>(c.time_scale)) + " " + motion(static_cast<int>(c.motion));
        return t + ")";
    };
    const auto transitions = [&](const an::Layer& l, const std::vector<an::Transition>& ts) {
        std::string t;
        for (const an::Transition& of : ts) {
            t += "\n      -> " + (of.exit ? std::string("exit") : of.target >= 0 ? l.states[static_cast<std::size_t>(of.target)].path : of.target <= -2 ? l.machines[static_cast<std::size_t>(-2 - of.target)].path : std::string("nothing"));
            t += " " + n(static_cast<double>(of.duration)) + (of.fixed_duration ? "s" : "") + (of.has_exit_time ? " at " + n(static_cast<double>(of.exit_time)) : std::string());
            for (const an::Condition& c : of.conditions) t += " " + c.parameter + "/" + std::to_string(static_cast<int>(c.mode)) + "/" + n(static_cast<double>(c.threshold));
        }
        return t;
    };
    for (const an::Parameter& q : g.parameters) out += q.name + ":" + std::to_string(static_cast<int>(q.type)) + "=" + n(static_cast<double>(q.default_value)) + "\n";
    for (const an::Layer& l : g.layers) {
        out += l.name + " " + n(static_cast<double>(l.weight)) + (l.enabled ? "" : " off") + (l.blending == an::LayerBlending::Additive ? " additive" : "");
        for (const std::string& b : l.body) out += " " + b;
        out += "\n";
        for (const an::State& st : l.states) out += "    " + st.path + " x" + n(static_cast<double>(st.speed)) + " " + motion(st.motion) + transitions(l, st.transitions) + "\n";
        for (const an::Machine& m : l.machines) {
            out += "  [" + m.path + "] starts " + (m.default_state >= 0 ? l.states[static_cast<std::size_t>(m.default_state)].path : "nowhere") + transitions(l, m.any_state) + transitions(l, m.entry) + "\n";
            for (const auto& [c, ts] : m.machine_transitions) out += "    out of " + l.machines[static_cast<std::size_t>(c)].path + transitions(l, ts) + "\n";
        }
    }
    return out;
}

// The poses of a graph over ten seconds of a character that runs, crouches, jumps and draws a weapon.
std::vector<an::Pose> play(const Bench& b, const an::Graph& g) {
    std::vector<an::Clip> takes;
    an::Skeleton rig;
    std::string error;
    std::vector<an::Pose> out;
    if (!an::project_clips_of(b.dir.path(), kModel, takes, &rig, error)) { std::printf("    %s\n", error.c_str()); return out; }
    const auto record = const_cast<ed::Session&>(b.s).assets()->find_path(kModel);
    std::vector<const an::Clip*> clips(g.motions.size(), nullptr);
    for (std::size_t m = 0; m < g.motions.size(); ++m) for (const auto& sub : record->subassets) if (sub.id.str() == g.motions[m].clip) for (const an::Clip& c : takes) if ("clip:" + c.name == sub.name) clips[m] = &c;
    const auto d = an::build_definition(g, 1, rig, clips, {}, {});
    an::AnimatorState s;
    an::reset(*d, s);
    const auto set = [&](const char* name, float v) { (void)an::set_parameter(*d, s, an::parameter_index(*d, name), v); };
    for (int i = 0; i < 600; ++i) {
        set("Speed", static_cast<float>(i % 300) / 60);
        set("MoveX", std::sin(static_cast<float>(i) / 40));
        set("MoveZ", std::cos(static_cast<float>(i) / 40));
        if (i == 200) set("Crouched", 1);
        if (i == 320) set("Crouched", 0);
        if (i == 60 || i == 400) { set("Jump", 1); set("AirPhase", 1); }
        if (i == 120 || i == 460) set("AirPhase", 0);
        if (i == 150) set("Armed", 1);
        if (i == 520) set("Armed", 0);
        an::TickResult tick;
        an::tick(*d, s, 1.0 / 60, false, tick);
        if (i % 3 != 0) continue;
        an::Pose pose;
        an::evaluate(*d, s, 1, false, pose);
        out.push_back(std::move(pose));
    }
    return out;
}
bool same(const std::vector<an::Pose>& a, const std::vector<an::Pose>& b) {
    if (a.size() != b.size() || a.empty()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].size() != b[i].size()) return false;
        for (std::size_t k = 0; k < a[i].size(); ++k) if (std::memcmp(&a[i][k], &b[i][k], sizeof a[i][k]) != 0) return false;
    }
    return true;
}

// The graph a third-person character runs, as the controller drives it: gaits in a blend tree, a crouch in two directions, the
// air in a machine of its own and an armed upper body.
an::Graph third_person(Bench& b) {
    std::string t = R"({"format": "jage-anim-graph", "name": "Body", "parameters": [{"name": "Speed", "type": "Float"}, {"name": "MoveX", "type": "Float"}, {"name": "MoveZ", "type": "Float"},
        {"name": "Crouched", "type": "Bool"}, {"name": "AirPhase", "type": "Int"}, {"name": "Jump", "type": "Trigger"}, {"name": "Armed", "type": "Bool"}],
      "motions": [{"name": "Idle", "clip": "$Idle"}, {"name": "Walk", "clip": "$Walk"}, {"name": "Attack", "clip": "$Attack"},
        {"name": "Gaits", "blend": "Simple1D", "parameter": "Speed", "children": [{"motion": 0, "threshold": 0}, {"motion": 1, "threshold": 2}, {"motion": 2, "threshold": 5}]},
        {"name": "Crouch", "blend": "FreeformDirectional2D", "parameter": "MoveX", "parameter_y": "MoveZ", "children": [{"motion": 0, "position": [0, 0]}, {"motion": 1, "position": [0, 1]}]}],
      "layers": [{"name": "Base Layer", "weight": 1, "blending": "Override", "machine": {"name": "Base Layer", "default": "Gaits", "states": [
            {"name": "Gaits", "motion": 3, "transitions": [{"destination": "Crouch", "duration": 0.2, "fixed_duration": true, "conditions": [{"parameter": "Crouched", "mode": "If"}]},
                                                          {"destination": "Air", "duration": 0.1, "fixed_duration": true, "conditions": [{"parameter": "Jump", "mode": "If"}]}]},
            {"name": "Crouch", "motion": 4, "transitions": [{"destination": "Gaits", "duration": 0.2, "fixed_duration": true, "conditions": [{"parameter": "Crouched", "mode": "IfNot"}]}]}],
          "machines": [{"name": "Air", "default": "Rise", "states": [
              {"name": "Rise", "motion": 2, "speed": 1.5, "transitions": [{"destination": "Fall", "duration": 0.25, "fixed_duration": true, "has_exit_time": true, "exit_time": 0.75}]},
              {"name": "Fall", "motion": 0, "transitions": [{"exit": true, "duration": 0.25, "fixed_duration": true, "conditions": [{"parameter": "AirPhase", "mode": "Equals", "threshold": 0}]}]}]}],
          "exits": [{"machine": "Air", "transitions": [{"destination": "Gaits", "duration": 0.25, "fixed_duration": true}]}]}},
        {"name": "Arms", "weight": 0.8, "blending": "Override", "body": ["spine", "head", "left_arm", "right_arm", "left_fingers", "right_fingers"], "machine": {"name": "Arms", "default": "Free", "states": [
            {"name": "Free", "motion": -1, "transitions": [{"destination": "Aim", "duration": 0.25, "fixed_duration": true, "conditions": [{"parameter": "Armed", "mode": "If"}]}]},
            {"name": "Aim", "motion": 2, "transitions": [{"destination": "Free", "duration": 0.25, "fixed_duration": true, "conditions": [{"parameter": "Armed", "mode": "IfNot"}]}]}]}}]})";
    for (const char* take : {"Idle", "Walk", "Attack"}) for (std::size_t at = t.find(std::string("$") + take); at != std::string::npos; at = t.find(std::string("$") + take)) t.replace(at, std::strlen(take) + 1, b.take(take));
    an::Graph g;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(parse(t), g, issues) && issues.empty());
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    return g;
}

// A person at the panel: the document's own pointer and key events, and the shell's rebuilds between them.
struct Hand {
    ed::Session& s;
    ui::Document doc;
    // the panel, and the Inspector that shows the settings of what is chosen in it
    struct Seat { std::unique_ptr<ed::Panel> panel; ui::Element* content; };
    std::vector<Seat> seats;
    explicit Hand(ed::Session& session) : s(session) {
        std::string theme;
        JAGE_CHECK(p::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
        doc.set_size(2000, 1500);
        doc.root().add_class("jage-editor");
        for (const auto& [id, left, wide] : {std::tuple{"animgraph", 0, 1600}, std::tuple{"inspector", 1600, 400}}) {
            ui::Element& content = ed::add_child(doc.root(), "VisualElement", std::string("content-") + id);
            char css[96];
            std::snprintf(css, sizeof css, "position: absolute; left: %dpx; width: %dpx; top: 0px; height: 1500px;", left, wide);
            content.set_inline_style(css);
            seats.push_back({ed::make_panel(id), &content});
        }
        settle();
    }
    void settle() {
        for (int i = 0; i < 3; ++i) {
            for (Seat& seat : seats) {
                seat.panel->tick(s, *seat.content, 0.016f);
                if ((!seat.panel->dirty && seat.panel->built_version == s.version()) || seat.panel->holds_pointer(s)) continue;
                doc.rebuild(*seat.content, [&](ui::Element& into) { seat.panel->build(s, into); });
                seat.panel->restored(s, *seat.content);
                seat.panel->built_version = s.version();
                seat.panel->dirty = false;
            }
            (void)doc.update();
        }
    }
    bool lost = false;  // something was not where the hand reached: nothing after it means anything
    void miss(const std::string& what) {
        if (std::exchange(lost, true)) return;
        const ui::Element* status = doc.root().find("animgraph-status");
        std::printf("    no %s; the panel says: %s\n", what.c_str(), status != nullptr ? std::string(status->text()).c_str() : "nothing");
        doc.root().visit([](ui::Element& e) { if (e.name().starts_with("ag-") && !e.name().starts_with("ag-time")) std::printf("      %s at %g %g, %g by %g\n", e.name().c_str(), static_cast<double>(e.box().world.x), static_cast<double>(e.box().world.y), static_cast<double>(e.box().world.width), static_cast<double>(e.box().world.height)); });
        JAGE_CHECK(false);
    }
    ui::Element* find(const std::string& name) { ui::Element* e = doc.root().find(name); if (e == nullptr) miss(name); return e; }
    ui::Rect box(const std::string& name) { const ui::Element* e = find(name); return e != nullptr ? e->box().world : ui::Rect{}; }
    static ui::PointerEvent at(float x, float y, ui::PointerButton b = ui::PointerButton::None) { ui::PointerEvent e; e.x = x; e.y = y; e.button = b; return e; }
    void press(float x, float y, ui::PointerButton b = ui::PointerButton::Left, int clicks = 1) { doc.pointer_move(at(x, y)); ui::PointerEvent e = at(x, y, b); e.clicks = clicks; doc.pointer_down(e); }
    void move(float x, float y) { doc.pointer_move(at(x, y, ui::PointerButton::Left)); settle(); }
    void release(float x, float y, ui::PointerButton b = ui::PointerButton::Left) { doc.pointer_up(at(x, y, b)); settle(); }
    void click(float x, float y, ui::PointerButton b = ui::PointerButton::Left) { if (lost) return; press(x, y, b); release(x, y, b); }
    std::pair<float, float> middle(const std::string& name) { const ui::Rect r = box(name); return {r.x + r.width / 2, r.y + r.height / 2}; }
    void click(const std::string& name) { const auto [x, y] = middle(name); click(x, y); }
    void twice(const std::string& name) { const auto [x, y] = middle(name); click(x, y); if (lost) return; press(x, y, ui::PointerButton::Left, 2); release(x, y); }
    void drag(float x0, float y0, float x1, float y1) { if (lost) return; press(x0, y0); move(x0 + (x1 > x0 ? 7.0f : -7.0f), y0 + 2); move((x0 + x1) / 2, (y0 + y1) / 2); move(x1, y1); release(x1, y1); }
    void type(const std::string& name, const std::string& text) {
        click(name);
        if (lost) return;
        (void)doc.key_down(ui::KeyEvent{ui::Key::A, false, true});
        for (const char c : text) doc.text_input(std::string(1, c));
        (void)doc.key_down(ui::KeyEvent{ui::Key::Enter});
        settle();
    }
    void pick(const std::string& name, const std::string& text) {
        click(name);
        for (ui::Element* item : doc.query(".jage-dropdown__item")) if (std::string(item->text()) == text) { const ui::Rect r = item->box().world; click(r.x + r.width / 2, r.y + r.height / 2); return; }
        miss(name + " with the choice " + text);
    }
    void menu(float x, float y, const std::string& item) { click(x, y, ui::PointerButton::Right); click("menu-item-" + item); }
    std::pair<float, float> on_canvas(float x, float y) { const ui::Rect r = box("animgraph-canvas"); return {r.x + x, r.y + y}; }
    void menu_on_canvas(float x, float y, const std::string& item) { const auto [px, py] = on_canvas(x, y); menu(px, py, item); }
    // the name of the list's row for a take
    std::string clip(const std::string& take) { std::string name; doc.root().visit([&](ui::Element& e) { if (e.has_class("jage-animgraph-clip") && std::string(e.text()) == take) name = e.name(); }); if (name.empty()) miss("clip " + take); return name; }
    void drag_clip(const std::string& take, float x, float y) { const auto [cx, cy] = middle(clip(take)); drag(cx, cy, x, y); }
    // from the edge of one box to the middle of another
    void wire(const std::string& from, const std::string& to) {
        const ui::Rect r = box(from);
        const auto [x, y] = middle(to);
        drag(r.x + r.width - 3, r.y + r.height / 2, x, y);
    }
    void parameter(const std::string& type, const std::string& name, int index) { click("animgraph-parameter-add"); click("menu-item-parameter-" + type); type_name(name, index); }
    void type_name(const std::string& name, int index) { type("animgraph-parameter-name-" + std::to_string(index), name); }
};
}  // namespace

JAGE_TEST(animation_graph, a_third_person_graph_is_built_by_commands_and_by_mouse_and_both_play_as_the_original) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    const an::Graph original = third_person(b);
    const std::string wanted = describe(original);

    // by commands alone
    JAGE_CHECK(b.run("anim.graph.new", "{}"));
    for (const char* q : {R"({"name": "Speed"})", R"({"name": "MoveX"})", R"({"name": "MoveZ"})", R"({"name": "Crouched", "type": "bool"})", R"({"name": "AirPhase", "type": "int"})", R"({"name": "Jump", "type": "trigger"})", R"({"name": "Armed", "type": "bool"})"})
        JAGE_CHECK(b.run("anim.graph.add_parameter", q));
    const std::pair<const char*, const char*> steps[] = {
        {"add_state", R"({"name": "Gaits", "clip": "animals/adventurer.glb", "clip_name": "Idle"})"},
        {"set_blend", R"({"state": "Gaits", "parameter": "Speed"})"},
        {"add_blend_clip", R"({"state": "Gaits", "clip": "animals/adventurer.glb", "clip_name": "Walk", "threshold": 2})"},
        {"add_blend_clip", R"({"state": "Gaits", "clip": "animals/adventurer.glb", "clip_name": "Attack", "threshold": 5})"},
        {"add_state", R"({"name": "Crouch"})"},
        {"set_blend", R"({"state": "Crouch", "type": "2d_freeform_directional", "parameter": "MoveX", "parameter_y": "MoveZ"})"},
        {"add_blend_clip", R"({"state": "Crouch", "clip": "animals/adventurer.glb", "clip_name": "Idle", "position": [0, 0]})"},
        {"add_blend_clip", R"({"state": "Crouch", "clip": "animals/adventurer.glb", "clip_name": "Walk", "position": [0, 1]})"},
        {"add_machine", R"({"name": "Air"})"},
        {"add_state", R"({"name": "Rise", "machine": "Air", "clip": "animals/adventurer.glb", "clip_name": "Attack", "speed": 1.5})"},
        {"add_state", R"({"name": "Fall", "machine": "Air", "clip": "animals/adventurer.glb", "clip_name": "Idle"})"},
        {"add_transition", R"({"from": "Gaits", "to": "Crouch", "duration": 0.2, "conditions": [{"parameter": "Crouched", "mode": "if"}]})"},
        {"add_transition", R"({"from": "Gaits", "to": "Air", "duration": 0.1, "conditions": [{"parameter": "Jump", "mode": "if"}]})"},
        {"add_transition", R"({"from": "Crouch", "to": "Gaits", "duration": 0.2, "conditions": [{"parameter": "Crouched", "mode": "if_not"}]})"},
        {"add_transition", R"({"from": "Rise", "to": "Fall", "duration": 0.25, "has_exit_time": true, "exit_time": 0.75})"},
        {"add_transition", R"({"from": "Fall", "to": "exit", "duration": 0.25, "conditions": [{"parameter": "AirPhase", "mode": "equals", "threshold": 0}]})"},
        {"add_transition", R"({"from": "Air", "to": "Gaits", "duration": 0.25})"},
        {"add_layer", R"({"name": "Arms", "weight": 0.8, "body": ["spine", "head", "left_arm", "right_arm", "left_fingers", "right_fingers"]})"},
        {"add_state", R"({"layer": "Arms", "name": "Free"})"},
        {"add_state", R"({"layer": "Arms", "name": "Aim", "clip": "animals/adventurer.glb", "clip_name": "Attack"})"},
        {"add_transition", R"({"layer": "Arms", "from": "Free", "to": "Aim", "duration": 0.25, "conditions": [{"parameter": "Armed", "mode": "if"}]})"},
        {"add_transition", R"({"layer": "Arms", "from": "Aim", "to": "Free", "duration": 0.25, "conditions": [{"parameter": "Armed", "mode": "if_not"}]})"}};
    std::vector<std::string> texts{b.text()};
    for (const auto& [command, args] : steps) { JAGE_CHECK(b.run((std::string("anim.graph.") + command).c_str(), args)); texts.push_back(b.text()); }
    const an::Graph typed = b.graph();
    if (describe(typed) != wanted) std::printf("wanted\n%s\nby commands\n%s\n", wanted.c_str(), describe(typed).c_str());
    JAGE_CHECK(describe(typed) == wanted);
    const std::vector<an::Pose> plays = play(b, original);
    JAGE_CHECK(same(plays, play(b, typed)));
    // every step has its undo, back to the text before it and forth again
    for (std::size_t i = texts.size(); i-- > 1;) JAGE_CHECK(b.text() == texts[i] && b.run("anim.undo", "{}") && b.text() == texts[i - 1]);
    for (std::size_t i = 1; i < texts.size(); ++i) JAGE_CHECK(b.run("anim.redo", "{}") && b.text() == texts[i]);

    // by mouse alone, from an empty file
    JAGE_CHECK(b.run("anim.graph.new", R"({"name": "Body"})", "animation/Hand.animgraph.json"));
    Hand h(b.s);
    h.pick("animgraph-file", "animation/Hand.animgraph.json");
    int n = 0;
    for (const auto& [type, name] : {std::pair<const char*, const char*>{"float", "Speed"}, {"float", "MoveX"}, {"float", "MoveZ"}, {"bool", "Crouched"}, {"int", "AirPhase"}, {"trigger", "Jump"}, {"bool", "Armed"}}) h.parameter(type, name, n++);
    // a clip becomes a state, the state a blend tree with two more clips on its pad
    { const auto [x, y] = h.on_canvas(300, 80); h.drag_clip("Idle", x, y); }
    h.type("animgraph-state-name", "Gaits");
    h.click("animgraph-state-blend");
    for (const char* take : {"Walk", "Attack"}) { const auto [x, y] = h.middle("animgraph-pad"); h.drag_clip(take, x + 150, y); }
    h.type("animgraph-blend-x-1", "2");
    h.type("animgraph-blend-x-2", "5");
    h.click("animgraph-crumb-0");
    h.menu_on_canvas(560, 80, "add-blend");
    h.type("animgraph-state-name", "Crouch");
    h.twice("ag-state-Crouch");
    h.pick("animgraph-blend-type", "2D Freeform Directional");
    h.pick("animgraph-blend-parameter", "MoveX");
    h.pick("animgraph-blend-parameter-y", "MoveZ");
    for (const char* take : {"Idle", "Walk"}) { const auto [x, y] = h.middle("animgraph-pad"); h.drag_clip(take, x + 60, y + 60); }
    h.type("animgraph-blend-x-0", "0");
    h.type("animgraph-blend-y-0", "0");
    h.type("animgraph-blend-x-1", "0");
    h.type("animgraph-blend-y-1", "1");
    h.click("animgraph-crumb-0");
    // two states put into a group, which a double click opens
    { const auto [x, y] = h.on_canvas(300, 400); h.drag_clip("Attack", x, y); }
    h.type("animgraph-state-name", "Rise");
    h.type("animgraph-speed", "1.5");
    { const auto [x, y] = h.middle("ag-state-Rise"); h.menu(x, y, "group"); }
    h.type("animgraph-machine-name", "Air");
    h.twice("ag-machine:Air");
    { const auto [x, y] = h.on_canvas(560, 300); h.drag_clip("Idle", x, y); }
    h.type("animgraph-state-name", "Fall");
    h.wire("ag-state-Air.Rise", "ag-state-Air.Fall");
    h.wire("ag-state-Air.Fall", "ag-(exit)Air");
    h.click("ag-state-Air.Fall");
    h.click("animgraph-transition-0");
    h.click("animgraph-link-0-condition-add");
    h.pick("animgraph-link-0-condition-0-parameter", "AirPhase");
    h.pick("animgraph-link-0-condition-0-mode", "Equals");
    h.click("animgraph-crumb-0");
    // the transitions, drawn from the edges: a new one is chosen, and the way back gets the opposite condition
    const auto condition = [&](int index, const char* parameter, const char* mode, const char* duration) {
        const std::string id = "animgraph-link-" + std::to_string(index) + "-";
        h.click(id + "condition-add");
        h.pick(id + "condition-0-parameter", parameter);
        if (mode != nullptr) h.pick(id + "condition-0-mode", mode);
        h.type(id + "duration", duration);
    };
    h.wire("ag-state-Gaits", "ag-state-Crouch");
    condition(0, "Crouched", nullptr, "0.2");
    h.wire("ag-state-Gaits", "ag-machine:Air");
    h.click("menu-item-to-machine");
    condition(1, "Jump", nullptr, "0.1");
    h.wire("ag-state-Crouch", "ag-state-Gaits");
    h.wire("ag-machine:Air", "ag-state-Gaits");
    h.type("animgraph-link-0-duration", "0.25");
    // the armed layer over the upper body
    h.click("animgraph-layer-add");
    h.type("animgraph-layer-rename", "Arms");
    h.type("animgraph-layer-weight-value", "0.8");
    h.pick("animgraph-layer-mask", "Upper Body");
    h.menu_on_canvas(300, 80, "add-state");
    h.type("animgraph-state-name", "Free");
    { const auto [x, y] = h.on_canvas(560, 80); h.drag_clip("Attack", x, y); }
    h.type("animgraph-state-name", "Aim");
    h.wire("ag-state-Free", "ag-state-Aim");
    condition(0, "Armed", nullptr, "0.25");
    h.wire("ag-state-Aim", "ag-state-Free");
    const an::Graph drawn = b.graph("animation/Hand.animgraph.json");
    JAGE_CHECK(!h.lost);
    if (describe(drawn) != wanted) std::printf("wanted\n%s\nby hand\n%s\n", wanted.c_str(), describe(drawn).c_str());
    JAGE_CHECK(describe(drawn) == wanted);
    JAGE_CHECK(same(plays, play(b, drawn)));
}

JAGE_TEST(animation_graph, layers_are_switched_ordered_and_masked_by_their_rows) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_layer", R"({"name": "Arms"})") && b.run("anim.graph.add_layer", R"({"name": "Hit", "blending": "additive"})"));
    const std::string plain = b.text();
    JAGE_CHECK(plain.find("enabled") == std::string::npos && plain.find("body") == std::string::npos);
    Hand h(b.s);
    h.click("animgraph-layer-eye-1");
    JAGE_CHECK(!b.graph().layers[1].enabled);
    h.click("animgraph-layer-eye-1");
    JAGE_CHECK(b.text() == plain);
    // the base layer has no switch, and nothing goes before it
    JAGE_CHECK(h.find("animgraph-layer-eye-0") != nullptr && !h.find("animgraph-layer-eye-0")->enabled() && !b.s.run("anim.graph.set_layer", parse(R"({"path": "animation/Body.animgraph.json", "layer": 0, "enabled": false})")).ok);
    JAGE_CHECK(!b.s.run("anim.graph.move_layer", parse(R"({"path": "animation/Body.animgraph.json", "layer": 0, "to": 1})")).ok && b.text() == plain);
    // the last row dragged onto the upper half of the one before it
    { const auto [x, y] = h.middle("animgraph-layer-name-2"); const ui::Rect to = h.box("animgraph-layer-1"); h.drag(x, y, x, to.y + 4); }
    JAGE_CHECK(b.graph().layers.size() == 3 && b.graph().layers[1].name == "Hit" && b.graph().layers[2].name == "Arms");
    JAGE_CHECK(b.run("anim.undo", "{}") && b.text() == plain);
    h.settle();
    // a drag of the weight is one edit, made when it ends
    { const ui::Rect r = h.box("animgraph-layer-weight-1"); h.drag(r.x + r.width - 8, r.y + r.height / 2, r.x + r.width / 2, r.y + r.height / 2); }
    const float weight = b.graph().layers[1].weight;
    JAGE_CHECK(weight > 0.3f && weight < 0.7f);
    JAGE_CHECK(b.run("anim.undo", "{}") && b.text() == plain);
    h.settle();
    // a click on the figure's head takes the head out of the whole body, another puts it back
    h.click("animgraph-layer-name-1");
    const auto head = [&] { const ui::Rect r = h.box("animgraph-layer-body"); const float scale = std::min(r.width / 100, r.height / 200); h.click(r.x + r.width / 2, r.y + (r.height - 200 * scale) / 2 + 18 * scale); };
    head();
    const std::vector<std::string> body = b.graph().layers[1].body;
    JAGE_CHECK(body.size() == 8 && std::ranges::find(body, "head") == body.end());
    head();
    JAGE_CHECK(b.text() == plain);
}

JAGE_TEST(animation_graph, states_that_move_and_change_their_names_keep_what_leads_to_them) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_parameter", R"({"name": "Go", "type": "trigger"})"));
    for (const char* name : {"A", "B", "C"}) JAGE_CHECK(b.run("anim.graph.add_state", std::string(R"({"name": ")") + name + "\"}"));
    for (const char* t : {R"({"from": "A", "to": "B", "has_exit_time": true})", R"({"from": "B", "to": "C", "has_exit_time": true})", R"({"from": "any", "to": "C", "conditions": [{"parameter": "Go"}]})"}) JAGE_CHECK(b.run("anim.graph.add_transition", t));
    const std::string before = b.text();
    const auto target = [&](const an::Graph& g, const std::string& from) {
        const int si = g.state(g.layers[0], from);
        if (si < 0) return std::string("no state");
        const auto& ts = g.layers[0].states[static_cast<std::size_t>(si)].transitions;
        return ts.empty() || ts[0].target < 0 ? std::string("nothing") : g.layers[0].states[static_cast<std::size_t>(ts[0].target)].path;
    };
    // the machine starts in A: with A inside the group it starts there still
    JAGE_CHECK(b.run("anim.graph.add_machine", R"({"name": "Group", "states": ["A", "B"]})"));
    an::Graph g = b.graph();
    JAGE_CHECK(target(g, "Group.A") == "Base Layer.Group.B" && target(g, "Group.B") == "Base Layer.C");
    JAGE_CHECK(g.layers[0].machines[0].default_state >= 0 && g.layers[0].states[static_cast<std::size_t>(g.layers[0].machines[0].default_state)].path == "Base Layer.Group.A");
    JAGE_CHECK(b.run("anim.graph.set_machine", R"({"machine": "Group", "name": "Ground"})") && b.run("anim.graph.set_state", R"({"state": "Ground.B", "name": "Walk"})") && b.run("anim.graph.set_state", R"({"state": "C", "name": "Stop"})"));
    g = b.graph();
    JAGE_CHECK(target(g, "Ground.A") == "Base Layer.Ground.Walk" && target(g, "Ground.Walk") == "Base Layer.Stop" && g.layers[0].machines[0].any_state.size() == 1 && g.layers[0].machines[0].any_state[0].target >= 0);
    // what is refused leaves the file alone
    const std::string text = b.text();
    for (const auto& [command, args] : {std::pair<const char*, const char*>{"set_machine", R"({"machine": "Ground", "into": "Ground"})"}, {"set_machine", R"({"machine": "Ground", "name": "Stop"})"}, {"add_machine", R"({"name": "a.b"})"},
                                        {"set_state", R"({"state": "Ground.A", "name": "Walk"})"}, {"remove_layer", R"({"layer": 0})"}, {"add_transition", R"({"from": "any", "to": "Stop"})"},
                                        {"remove_transition", R"({"from": "Ground.A", "index": 0.5})"}, {"remove_transition", R"({"from": "Ground.A"})"}, {"set_blend_clip", R"({"state": "Stop", "index": 0})"}}) {
        Value v = parse(args);
        v.set("path", Value(kFile));
        JAGE_CHECK(!b.s.run(std::string("anim.graph.") + command, v).ok && b.text() == text);
    }
    // a machine goes with its states and everything that leads into it
    JAGE_CHECK(b.run("anim.graph.remove_machine", R"({"machine": "Ground"})"));
    g = b.graph();
    JAGE_CHECK(g.layers[0].states.size() == 1 && g.layers[0].machines.size() == 1 && g.layers[0].machines[0].default_state == 0);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(b.run("anim.undo", "{}"));
    JAGE_CHECK(b.text() == before);
}

JAGE_TEST(animation_graph, an_edit_while_the_game_runs_acts_on_the_figure_at_once_and_reaches_the_file_with_keep) {
    Bench b;
    JAGE_CHECK(b.open());
    std::string error;
    if (b.s.assets() == nullptr || b.s.open_scene("main", error) == nullptr) { JAGE_CHECK(false); return; }
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_parameter", R"({"name": "Speed"})") && b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})")
               && b.run("anim.graph.add_layer", R"({"name": "Arms"})") && b.run("anim.graph.add_state", R"({"layer": "Arms", "name": "Attack", "clip": "animals/adventurer.glb", "clip_name": "Attack"})"));
    const ed::CommandResult placed = b.s.run("model.place", obj({{"path", Value(kModel)}, {"clip", Value("Walk")}}));
    b.s.assets()->scan();
    const auto record = b.s.assets()->find_path(kFile);
    JAGE_CHECK(placed.ok && record != nullptr);
    if (!placed.ok || record == nullptr) return;
    const std::string hero = placed.value.find("created")->as_string();
    JAGE_CHECK(b.s.run("property.set", obj({{"id", Value(hero)}, {"type", Value("Animator")}, {"field", Value("graph")}, {"value", Value(record->id.str())}})).ok);
    const std::string file = b.text();
    JAGE_CHECK(b.s.run("play.start").ok && b.s.world() != nullptr);
    if (b.s.world() == nullptr) return;
    for (int i = 0; i < 5; ++i) JAGE_CHECK(b.s.run("play.step").ok);
    const jage::ecs::Entity figure = b.s.play_entity(jage::scene::LocalId::parse(hero));
    const auto arms = [&] { const auto* st = b.s.world()->get_read<an::AnimatorState>(figure); return st != nullptr && st->layers.size() > 1 ? st->layers[1].weight : -9.0f; };
    JAGE_CHECK(arms() == 1);
    const auto live = [&](const char* command, const char* args) { Value v = parse(args); v.set("path", Value(kFile)); v.set("live", Value(true)); const auto r = b.s.run(command, v); if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str()); return r.ok; };
    // by the row's eye and by command; the file stays
    {
        Hand h(b.s);
        h.pick("animgraph-file", kFile);
        h.click("animgraph-layer-eye-1");
        JAGE_CHECK(std::signbit(arms()) && arms() == -1 && b.text() == file);
        JAGE_CHECK(h.find("animgraph-keep") != nullptr && h.find("animgraph-keep")->enabled());
        h.click("animgraph-undo");
        JAGE_CHECK(arms() == 1 && b.text() == file);
    }
    // the Inspector holds what was chosen last: the state, the object, the state again
    {
        Hand h(b.s);
        const auto shows = [&] { return h.doc.root().find("animgraph-state-name") != nullptr; };
        h.click("ag-state-Walk");
        JAGE_CHECK(shows());
        b.s.select({jage::scene::LocalId::parse(hero)}, jage::scene::LocalId::parse(hero));
        h.settle();
        JAGE_CHECK(!shows() && h.doc.root().find("inspector-name") != nullptr);
        h.click("ag-state-Walk");
        JAGE_CHECK(shows());
    }
    JAGE_CHECK(live("anim.graph.set_layer", R"({"layer": "Arms", "weight": 0.4})") && std::fabs(arms() - 0.4f) < 1e-6f && b.text() == file);
    // a new state while the old one runs on in its place
    const auto time = [&] { return jage::core::normalized(b.s.world()->get_read<an::AnimatorState>(figure)->layers[0].time); };
    const double was = time();
    JAGE_CHECK(live("anim.graph.add_state", R"({"name": "Idle", "clip": "animals/adventurer.glb", "clip_name": "Idle"})") && time() == was && b.text() == file);
    JAGE_CHECK(b.s.run("play.step").ok && time() > was);
    // Discard takes the figure back, Keep writes one step
    JAGE_CHECK(b.run("anim.graph.discard", "{}") && arms() == 1 && b.text() == file);
    JAGE_CHECK(live("anim.graph.set_layer", R"({"layer": "Arms", "enabled": false})") && live("anim.graph.set_layer", R"({"layer": "Arms", "weight": 0.5})") && b.run("anim.graph.keep", "{}"));
    JAGE_CHECK(!b.graph().layers[1].enabled && b.graph().layers[1].weight == 0.5f && arms() == -0.5f);
    JAGE_CHECK(b.run("anim.undo", "{}") && b.text() == file);
    // what waits when the play ends goes with it, and the next play starts from the file
    JAGE_CHECK(live("anim.graph.set_layer", R"({"layer": "Arms", "enabled": false})"));
    JAGE_CHECK(b.s.run("play.stop").ok && b.text() == file && b.s.run("play.start").ok && b.s.run("play.step").ok);
    const auto* again = b.s.world()->get_read<an::AnimatorState>(b.s.play_entity(jage::scene::LocalId::parse(hero)));
    JAGE_CHECK(again != nullptr && again->layers.size() == 2 && again->layers[1].weight == 1);
    JAGE_CHECK(b.s.run("play.stop").ok);
}

// Bug: a part put on a state while another step's files change comes later, and the panel read its place out of the answer that it waits
JAGE_TEST(animation_graph, a_part_that_waits_for_another_steps_files_is_chosen_once_it_is_there) {
    using jage::editor::test::HeldSave;
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})") && b.run("anim.graph.add_state", R"({"name": "Rest"})"));
    JAGE_CHECK(b.s.run("asset.scan").ok);
    const auto parts = [&](std::size_t state) { return b.graph().layers[0].states[state].parts.size(); };
    jage::jobs::start();
    {
        Hand h(b.s);
        b.s.frame_loop = b.s.watch_in_background = true;
        const auto frames = [&](const std::function<bool()>& over) {
            const jage::test::HangDeadline wait(120);
            for (; !over() && wait.open(); p::sleep_ns(1'000'000)) b.s.tick(1.0f / 60.0f);
            return over();
        };
        const auto shows = [&](const std::string& name) { return frames([&] { h.settle(); return h.doc.root().find(name) != nullptr; }); };
        // the part is let go while the copy of a file is made
        const auto waits = [&](const std::string& from, float right, const std::string& to, std::size_t state) {
            JAGE_CHECK(shows(from));
            const HeldSave held("journal");
            const ed::CommandResult copy = b.s.run("asset.duplicate", obj({{"path", Value(kModel)}}));
            JAGE_CHECK(copy.ok && copy.later != nullptr && frames([] { return HeldSave::there.load(); }));
            h.settle();
            const ui::Rect r = h.box(from);
            const auto [x, y] = h.middle(to);
            h.drag(right > 0 ? r.x + right : r.x + r.width / 2, r.y + r.height / 2, x, y);
            JAGE_CHECK(parts(state) == 0);
            HeldSave::go = true;
            return frames([&] { return parts(state) == 1; }) && !h.lost && shows("animgraph-part-weight");
        };
        JAGE_CHECK(waits("animgraph-kind-layer", 0, "ag-state-Walk", 0));
        JAGE_CHECK(waits("ag-part-Walk-0", 60, "ag-state-Rest", 1) && parts(0) == 0);
    }
    b.s.close_project();
    b.s.finish_background();
    b.s.frame_loop = b.s.watch_in_background = false;
    jage::jobs::stop();
}

JAGE_TEST(animation_graph, parts_are_dropped_on_states_switched_and_set_like_layers) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})") && b.run("anim.graph.add_state", R"({"name": "Rest"})"));
    const std::string plain = b.text();
    const auto parts = [&](std::size_t state) { return b.graph().layers[0].states[state].parts; };
    Hand h(b.s);
    // a kind from the list dropped on the state's box, a take dropped on the part, its strength in the Inspector
    { const auto [x, y] = h.middle("animgraph-kind-layer"); const auto [tx, ty] = h.middle("ag-state-Walk"); h.drag(x, y, tx, ty); }
    JAGE_CHECK(parts(0).size() == 1 && parts(0)[0].kind != nullptr && parts(0)[0].kind->name == "layer");
    if (h.lost || parts(0).empty()) return;
    { const auto [x, y] = h.middle("ag-part-Walk-0"); h.drag_clip("Attack", x, y); }
    h.click("ag-part-Walk-0");
    h.type("animgraph-part-weight", "0.6");
    {
        const an::MovePart part = parts(0)[0];
        const auto* layer = static_cast<const an::LayerPart*>(part.fields.get());
        JAGE_CHECK(layer->clip.id != 0 && std::fabs(layer->weight.at(1) - 0.6f) < 1e-5f);
    }
    // the eye on the chip: it rests, keeps its place, and the file says so
    const std::string lit = b.text();
    const auto eye = [&] { const ui::Rect r = h.box("ag-part-Walk-0"); h.click(r.x + 10, r.y + r.height / 2); };
    eye();
    JAGE_CHECK(!parts(0)[0].enabled && b.text() != lit);
    eye();
    JAGE_CHECK(b.text() == lit);
    // carried to the other state, and out with a key
    { const ui::Rect r = h.box("ag-part-Walk-0"); const auto [tx, ty] = h.middle("ag-state-Rest"); h.drag(r.x + 60, r.y + r.height / 2, tx, ty); }
    JAGE_CHECK(parts(0).empty() && parts(1).size() == 1);
    { const auto [x, y] = h.middle("ag-part-Rest-0"); h.click(x, y); }
    (void)h.doc.key_down(ui::KeyEvent{ui::Key::Delete});
    h.settle();
    JAGE_CHECK(b.text() == plain);
    // every step back again
    for (int i = 0; i < 7; ++i) JAGE_CHECK(b.run("anim.undo", "{}"));
    JAGE_CHECK(b.text() == plain);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(b.run("anim.redo", "{}"));
    JAGE_CHECK(b.text() == lit);
    // by command as by hand
    JAGE_CHECK(b.run("anim.graph.add_part", R"({"state": "Rest", "part": {"kind": "pace", "walk": 0.5}})") && b.run("anim.graph.set_part", R"({"state": "Rest", "index": 0, "part": {"run": 0.25}})"));
    const std::vector<an::MovePart> rest = parts(1);
    const auto* pace = static_cast<const an::PacePart*>(rest[0].fields.get());
    JAGE_CHECK(pace->walk.at(1) == 0.5f && pace->run.at(1) == 0.25f);
    const std::string held = b.text();
    for (const auto& [command, args] : {std::pair<const char*, const char*>{"anim.graph.add_part", R"({"state": "Rest", "part": {"kind": "wings"}})"}, {"anim.graph.set_part", R"({"state": "Rest", "index": 3, "part": {}})"}, {"anim.graph.move_part", R"({"state": "Rest", "index": 0, "to_state": "Nobody"})"}}) {
        Value v = parse(args);
        v.set("path", Value(kFile));
        JAGE_CHECK(!b.s.run(command, v).ok && b.text() == held);
    }
    // the parts of the body a layer part works on: the usual ones from the list, one more by a click on the figure
    JAGE_CHECK(b.run("anim.graph.add_part", R"({"state": "Walk", "part": {"kind": "layer", "clip": "animals/adventurer.glb"}, "clip_name": "Attack", "at": 0})"));
    h.settle();
    h.click("ag-part-Walk-0");
    h.pick("animgraph-part-body", "Right Arm");
    using enum an::BodyPart;
    const auto body = [&] { std::vector<an::BodyPart> out; for (const an::MovePart& p : parts(0)) if (p.kind != nullptr && p.kind->name == "layer") for (const an::BodyPart one : static_cast<const an::LayerPart*>(p.fields.get())->body) out.push_back(one); return out; };
    JAGE_CHECK((body() == std::vector{RightArm, RightFingers}));
    { const ui::Rect r = h.box("animgraph-part-figure"); const float scale = std::min(r.width / 100, r.height / 200); h.click(r.x + r.width / 2, r.y + (r.height - 200 * scale) / 2 + 18 * scale); }
    JAGE_CHECK((body() == std::vector{Head, RightArm, RightFingers}));
    // a clip dropped half on a box gets a box of its own beside it
    { const auto [x, y] = h.middle("ag-state-Walk"); h.drag_clip("Idle", x + 95, y - 60); }
    JAGE_CHECK(b.graph().layers[0].states.size() == 3);
    const ui::Rect walk = h.box("ag-state-Walk"), made = h.box("ag-state-" + b.graph().layers[0].states.back().name);
    JAGE_CHECK(made.x >= walk.x + walk.width || made.x + made.width <= walk.x || made.y >= walk.y + walk.height || made.y + made.height <= walk.y);
}

JAGE_TEST(animation_graph, a_number_typed_for_a_part_keeps_to_the_limits_of_its_field) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_state", R"({"name": "Rest"})") && b.run("anim.graph.add_part", R"({"state": "Rest", "part": {"kind": "balance"}})"));
    const auto sway = [&] {
        const an::Graph g = b.graph();
        const Value part = an::part_to_json(g.layers[0].states[0].parts.at(0));
        const Value* v = part.find("sway_seconds");
        return v != nullptr ? v->as_double() : -1;
    };
    Hand h(b.s);
    h.click("ag-part-Rest-0");
    for (const auto& [typed, kept] : {std::pair<const char*, double>{"100", 60}, {"0.05", 0.2}, {"7.5", 7.5}}) {
        ui::Element* row = h.find("field-BalancePart-sway_seconds");
        ui::Element* text = nullptr;
        if (row != nullptr) row->visit([&](ui::Element& e) { if (e.type() == "TextField") text = &e; });
        JAGE_CHECK(text != nullptr);
        if (text == nullptr) return;
        const ui::Rect r = text->box().world;
        h.click(r.x + r.width / 2, r.y + r.height / 2);
        (void)h.doc.key_down(ui::KeyEvent{ui::Key::A, false, true});
        for (const char* c = typed; *c != 0; ++c) h.doc.text_input(std::string(1, *c));
        (void)h.doc.key_down(ui::KeyEvent{ui::Key::Enter});
        h.settle();
        if (std::fabs(sway() - kept) > 1e-6) std::printf("    typed %s, kept %g\n", typed, sway());
        JAGE_CHECK(std::fabs(sway() - kept) <= 1e-6);
    }
}

JAGE_TEST(animation_graph, a_box_is_named_in_place_an_event_from_the_project_and_the_selected_figure_gets_the_graph) {
    Bench b;
    JAGE_CHECK(b.open());
    std::string error;
    if (b.s.assets() == nullptr || b.s.open_scene("main", error) == nullptr) { JAGE_CHECK(false); return; }
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})")
               && b.run("anim.graph.add_part", R"({"state": "Walk", "part": {"kind": "signal", "event": "hurt"}})") && b.run("anim.graph.add_part", R"({"state": "Walk", "part": {"kind": "signal"}})"));
    const ed::CommandResult placed = b.s.run("model.place", obj({{"path", Value(kModel)}, {"clip", Value("Walk")}}));
    b.s.assets()->scan();
    const auto record = b.s.assets()->find_path(kFile);
    JAGE_CHECK(placed.ok && record != nullptr);
    if (!placed.ok || record == nullptr) return;
    const auto hero = jage::scene::LocalId::parse(placed.value.find("created")->as_string());
    const auto plays = [&] { const Value* g = b.s.active()->doc->find(hero)->components.at("Animator").find("graph"); return g != nullptr && g->type() == jage::core::json::Type::String && g->as_string() == record->id.str(); };
    b.s.select({hero}, hero);
    Hand h(b.s);
    h.pick("animgraph-file", kFile);
    // the selected figure plays the graph by one button, and one step of undo takes it back
    JAGE_CHECK(!plays() && h.find("animgraph-use")->enabled());
    h.click("animgraph-use");
    JAGE_CHECK(plays() && !h.find("animgraph-use")->enabled());
    JAGE_CHECK(b.s.run("edit.undo").ok && !plays());
    h.settle();
    JAGE_CHECK(h.find("animgraph-use")->enabled());
    // a double click opens the name on the box; its place stays
    const ui::Rect was = h.box("ag-state-Walk");
    for (int i = 0; i < 2; ++i) h.click(was.x + was.width / 2, was.y + 12);
    h.type("animgraph-rename", "Limp");
    JAGE_CHECK(b.graph().layers[0].states[0].name == "Limp" && h.doc.root().find("animgraph-rename") == nullptr);
    const ui::Rect now = h.box("ag-state-Limp");
    JAGE_CHECK(now.x == was.x && now.y == was.y);
    // F2 does too, and Escape leaves the name as it was
    (void)h.doc.key_down(ui::KeyEvent{ui::Key::F2});
    h.settle();
    JAGE_CHECK(h.doc.root().find("animgraph-rename") != nullptr);
    h.doc.text_input("x");
    (void)h.doc.key_down(ui::KeyEvent{ui::Key::Escape});
    h.settle();
    JAGE_CHECK(b.graph().layers[0].states[0].name == "Limp" && h.doc.root().find("animgraph-rename") == nullptr);
    // a state from a dropped clip takes the keys at once
    { const auto [x, y] = h.on_canvas(400, 400); h.drag_clip("Idle", x, y); }
    (void)h.doc.key_down(ui::KeyEvent{ui::Key::F2});
    h.settle();
    JAGE_CHECK(h.doc.root().find("animgraph-rename") != nullptr);
    (void)h.doc.key_down(ui::KeyEvent{ui::Key::Escape});
    h.settle();
    // the second signal takes the name the first one uses
    h.click("ag-part-Limp-1");
    h.click("animgraph-event-names");
    h.click("menu-item-event-hurt");
    JAGE_CHECK(static_cast<const an::SignalPart*>(b.graph().layers[0].states[0].parts[1].fields.get())->event == static_cast<const an::SignalPart*>(b.graph().layers[0].states[0].parts[0].fields.get())->event);
}

JAGE_TEST(animation_graph, the_small_figure_plays_the_state_or_the_transition_that_is_chosen) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_parameter", R"({"name": "Go", "type": "trigger"})"));
    JAGE_CHECK(b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})") && b.run("anim.graph.add_state", R"({"name": "Attack", "clip": "animals/adventurer.glb", "clip_name": "Attack", "speed": 2})"));
    JAGE_CHECK(b.run("anim.graph.add_transition", R"({"from": "Walk", "to": "Attack", "duration": 0.2, "conditions": [{"parameter": "Go", "mode": "if"}]})"));
    const std::string file = b.text();
    const auto look = [&](const char* args) { Value v = parse(args); v.set("path", Value(kFile)); const auto r = b.s.run("anim.graph.preview", v); if (!r.ok) std::printf("    %s\n", r.error.c_str()); JAGE_CHECK(r.ok); return r.value; };
    const auto number = [](const Value& v, const char* key) { const Value* n = v.find(key); return n != nullptr ? n->as_double() : -1; };
    const auto states = [](const Value& v) { std::vector<std::pair<std::string, double>> out; if (const Value* l = v.find("layers"); l != nullptr && !l->as_array().empty()) for (const Value& s : l->as_array()[0].find("states")->as_array()) out.emplace_back(s.find("state")->as_string(), s.find("weight")->as_double()); return out; };
    const Value walk = look(R"({"state": "Walk"})"), take = look(R"({"clip": "animals/adventurer.glb", "clip_name": "Walk"})"), attack = look(R"({"state": "Attack"})"), slow = look(R"({"clip": "animals/adventurer.glb", "clip_name": "Attack"})");
    JAGE_CHECK(number(walk, "seconds") > 0.1 && std::fabs(number(walk, "seconds") - number(take, "seconds")) < 0.02);
    JAGE_CHECK(std::fabs(number(attack, "seconds") * 2 - number(slow, "seconds")) < 0.05);
    // a transition nobody asks for in a game plays too: before it, half way and behind it
    const Value begins = look(R"({"from": "Walk", "index": 0})");
    const Value* band = begins.find("transition");
    JAGE_CHECK(band != nullptr);
    if (band == nullptr) return;
    const double from = band->as_array()[0].as_double(), to = band->as_array()[1].as_double();
    JAGE_CHECK(from > 0 && std::fabs(to - from - 0.2) < 0.03 && number(begins, "seconds") > to);
    JAGE_CHECK(states(begins).size() == 1 && states(begins)[0].first == "Base Layer.Walk");
    const auto half = states(look(("{\"from\": \"Walk\", \"index\": 0, \"time\": " + std::to_string((from + to) / 2) + "}").c_str()));
    JAGE_CHECK(half.size() == 2 && half[0].first == "Base Layer.Walk" && half[1].first == "Base Layer.Attack" && half[1].second > 0.2 && half[1].second < 0.8 && std::fabs(half[0].second + half[1].second - 1) < 1e-6);
    const auto after = states(look(("{\"from\": \"Walk\", \"index\": 0, \"time\": " + std::to_string(to + 0.1) + "}").c_str()));
    JAGE_CHECK(after.size() == 1 && after[0].first == "Base Layer.Attack" && b.text() == file);
    // a part of the state is seen on the figure, on the parts of the body it is kept to, and an off one is not
    const auto picture = [&](const char* name) {
        const std::string to = p::join(b.dir.path(), name);
        std::vector<std::uint8_t> bytes;
        Value v = parse(R"({"state": "Walk", "time": 0.4, "size": 128})");
        v.set("path", Value(kFile));
        v.set("out", Value(to));
        const auto r = b.s.run("anim.graph.preview", v);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok && p::read_file(to, bytes) && bytes.size() > 500);
        return bytes;
    };
    const auto bare = picture("bare.png");
    JAGE_CHECK(bare == picture("again.png"));
    JAGE_CHECK(b.run("anim.graph.add_part", R"({"state": "Walk", "part": {"kind": "layer", "clip": "animals/adventurer.glb"}, "clip_name": "Attack"})"));
    const auto whole = picture("whole.png");
    JAGE_CHECK(whole != bare);
    JAGE_CHECK(b.run("anim.graph.set_part", R"({"state": "Walk", "index": 0, "part": {"enabled": false}})") && picture("off.png") == bare);
    for (int i = 0; i < 2; ++i) JAGE_CHECK(b.run("anim.undo", "{}"));
    // in the panel it stands beside the canvas for what is clicked there
    Hand h(b.s);
    const auto title = [&] { for (ui::Element* e : h.doc.query(".jage-animgraph-detail .jage-title")) return std::string(e->text()); return std::string(); };
    h.click("ag-state-Attack");
    JAGE_CHECK(title() == "Attack" && h.find("animgraph-preview") != nullptr);
    h.click(h.clip("Idle"));
    JAGE_CHECK(title() == "Idle" && b.text() == file);
}

// Bug: the job that loads the small figure dropped what every animator plays, while the thread that steps them went on with it.
JAGE_TEST(animation_graph, the_load_of_the_small_figure_leaves_the_animators_to_the_thread_that_steps_them) {
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } const pool;
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.graph.new", "{}") && b.run("anim.graph.add_state", R"({"name": "Walk", "clip": "animals/adventurer.glb", "clip_name": "Walk"})"));
    // a figure of another world, bound before an import writes the index anew
    an::bind_project(b.s.project_folder());
    constexpr std::uint64_t kStands = 0x77, kBones = 0x78;
    an::Avatar bones;
    bones.skeleton.names = {"Hips"};
    bones.skeleton.parents = {-1};
    bones.skeleton.rest = {an::Bone{}};
    an::register_avatar(kBones, bones);
    an::Graph stands;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(parse(R"({"format": "jage-anim-graph", "name": "g", "layers": [{"name": "Base", "machine": {"name": "Base", "default": "Stand", "states": [{"name": "Stand"}]}}]})"), stands, issues) && issues.empty());
    an::register_graph(kStands, stands);
    jage::ecs::World world;
    const auto figure = world.create<jage::scene::Transform, an::Animator>();
    world.get<an::Animator>(figure)->graph.id = kStands;
    world.get<an::Animator>(figure)->avatar.id = kBones;
    const auto plays = an::definition_of(world, figure);
    JAGE_CHECK(plays != nullptr);
    const std::string index = p::join(b.dir.path(), "cache/index.json");
    std::string text;
    (void)p::read_text(index, text);
    JAGE_CHECK(p::write_text(index, text + "\n"));
    const auto settled = [] {
        const jage::test::HangDeadline wait;
        while (jage::jobs::outstanding() != 0 && wait.open()) p::sleep_ns(1'000'000);
        return jage::jobs::outstanding() == 0;
    };
    // every worker is held until show is back: a load that ends sooner is taken inside it, and this thread binds there
    std::atomic<bool> go{false};
    for (unsigned i = 0; i < jage::jobs::worker_count(); ++i)
        jage::jobs::run({.name = "held", .fn = [&go] { const jage::test::HangDeadline held; while (!go.load() && held.open()) p::sleep_ns(1'000'000); }, .background = true});
    ed::MotionPreview& small = ed::motion_preview(b.s);
    small.show(b.s, b.graph(), kFile, {.state = 0, .key = "Walk"}, {}, {});
    go.store(true);
    JAGE_CHECK(settled() && an::definition_of(world, figure) == plays);
    // the thread that steps the worlds binds it, and the figure comes
    small.advance(b.s, 0);
    JAGE_CHECK(settled());
    small.advance(b.s, 0);
    JAGE_CHECK(settled() && small.ready());
}
