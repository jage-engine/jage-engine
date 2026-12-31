#include "jage/ui/canvas.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/test_effects.hpp"
#include "jage/assets/image.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/test/rhi.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/vfx/vfx.hpp"
#include <chrono>
#include <thread>
#include "jage/editor/app.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/document.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/commands.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/prefab.hpp"
#include "thread_reads.hpp"
#include "graph_inspector.hpp"
#include "vfx_graph_canvas.hpp"
#include "vfx_graph_preview.hpp"
#include "key_presets.hpp"
#include "jage/vfx/graph_tools.hpp"
#include <algorithm>
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../../vfx/tests/graph_fixtures.hpp"

namespace vg = jage::vfx::graph;
namespace view = jage::editor::graph;
namespace panel = jage::editor::vfx_panel;
using jage::core::json::Value;

namespace {
// A test effect in the project: an empty vfxgraph.new, the effect's operations as one vfxgraph.batch, arranged, and its textures beside it.
bool new_test_effect(jage::editor::Session& s, const std::string& path, std::string_view effect) {
    using jage::core::json::Object;
    Value batch;
    if (!vg::test_effect_ops(effect, batch) || !s.run("vfxgraph.new", Value(Object{{"path", Value(path)}})).ok) return false;
    if (!s.run("vfxgraph.batch", Value(Object{{"path", Value(path)}, {"ops", *batch.find("ops")}})).ok) return false;
    if (!s.run("vfxgraph.arrange", Value(Object{{"path", Value(path)}})).ok) return false;
    const auto folder = jage::platform::join(s.assets()->assets_dir(), jage::platform::parent_path(path));
    for (const auto& texture : vg::test_effect_textures(effect)) {
        jage::assets::Image image;
        const auto target = jage::platform::join(folder, texture);
        if (!vg::test_texture(texture, image) || !jage::platform::create_directories(jage::platform::parent_path(target)) ||
            !jage::platform::write_file(target, jage::assets::encode_png(image)))
            return false;
    }
    s.assets()->scan();
    return true;
}
}  // namespace

#include "controls.inc"
#include "routing.inc"
#include "keys.inc"
#include "preview.inc"
#include "inspector.inc"

JAGE_TEST(panels, vfx_graph_projects_native_blocks_flow_and_field_connections_and_round_trips_edits) {
    std::string error;
    view::Palette p;
    JAGE_CHECK(p.add("vfxgraph", panel::choices));
    const auto offers = [&](const char* context, const char* kind) {
        const auto entries = p.choices("vfxgraph", context);
        return std::any_of(entries.begin(), entries.end(), [&](const auto& k) { return k.kind == kind; });
    };
    JAGE_CHECK(offers("Spawn", "ConstantRate") && !offers("Initialize", "ConstantRate"));
    JAGE_CHECK(offers("Initialize", "PositionSphere") && !offers("Spawn", "PositionSphere"));
    JAGE_CHECK(offers("", "OutputQuad") && !offers("", "Gravity") && offers("Update", "Gravity"));
    auto g = vg::new_graph("Particle test");
    const Value settings(jage::core::json::Object{});
    std::string spawn, init, update, out, rate, burst, sphere;
    JAGE_CHECK(vg::add_context(g, "Spawn", 10, 10, settings, spawn, error));
    JAGE_CHECK(vg::add_context(g, "Initialize", 10, 300, settings, init, error));
    JAGE_CHECK(vg::add_context(g, "Update", 400, 300, settings, update, error));
    JAGE_CHECK(vg::add_context(g, "OutputQuad", 800, 300, settings, out, error));
    JAGE_CHECK(vg::add_block(g, spawn, "ConstantRate", -1, settings, rate, error));
    JAGE_CHECK(vg::add_block(g, spawn, "SingleBurst", -1, settings, burst, error));
    JAGE_CHECK(vg::add_block(g, init, "PositionSphere", -1, settings, sphere, error));
    Value result;
    bool accepted = false;
    auto ui = panel::actions([&](const Value& op) { accepted = vg::apply_edit(g, op, result, error); }, {});
    const auto flow = [&](const std::string& a, const std::string& b) {
        accepted = false;
        ui.connect({a, 0, true}, {b, 0, true});
        return accepted;
    };
    ui.move(spawn, 44, 13);
    JAGE_CHECK(accepted && g.find_node(spawn) && g.find_node(spawn)->x == 44 && g.find_node(spawn)->y == 13);
    JAGE_CHECK(flow(spawn, init) && flow(init, update) && flow(update, out));
    std::string pi;
    JAGE_CHECK(vg::add_node(g, "Pi", 120, 310, settings, pi, error));
    accepted = false;
    ui.connect({pi, 0, false, -1, "out"}, {sphere, 0, false, 1, "sphere"});
    JAGE_CHECK(accepted && g.edges.size() == 1 && g.edges.front().to.field == 1);
    const auto first = g.write();
    ui.reorder(spawn, burst, 0);
    JAGE_CHECK(accepted);
    const auto second = g.write();
    JAGE_CHECK(first != second);
    JAGE_CHECK(vg::read_graph(first, g, error) && g.write() == first);
    JAGE_CHECK(vg::read_graph(second, g, error) && g.write() == second);
    const auto doc = panel::project(g, vg::validate(g));
    JAGE_CHECK(doc.nodes.size() == 5 && doc.edges.size() == 4);
    JAGE_CHECK(std::any_of(doc.edges.begin(), doc.edges.end(), [&](const auto& edge) {
        return !edge.from.flow && edge.from.node == pi && edge.to.node == sphere && edge.to.field == 1 && edge.to.key == "sphere" && edge.from.key == "out";
    }));
    if (doc.nodes.size() < 2 || doc.nodes[1].blocks.empty()) {
        JAGE_CHECK(false);
        return;
    }
    const auto* host = &doc.nodes.front();
    JAGE_CHECK(host->id == spawn && host->blocks.size() == 2 && host->blocks.front().id == burst);
    const auto& shape = doc.nodes[1].blocks.front();
    JAGE_CHECK(std::any_of(shape.ports.begin(), shape.ports.end(), [](const auto& port) { return port.field == 1; }));
    JAGE_CHECK(!flow(out, spawn) && g.write() == second);
}

JAGE_TEST(panels, a_new_graph_is_one_indexed_session_edit_and_takes_no_preset) {
    namespace p = jage::platform;
    using jage::core::json::Object;
    jage::test::TempDir root("graph-transaction", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    jage::editor::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    JAGE_CHECK(s.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    const std::string path = "vfx/FX/Fire.vfxgraph.json";
    const auto file = s.assets()->checked_file(path);
    const Value args(Object{{"path", Value(path)}});
    const auto mark = s.undo_mark();
    JAGE_CHECK(!s.run("vfxgraph.new", Value(Object{{"path", Value(path)}, {"preset", Value("graph-sparks")}})).ok && !p::exists(file));
    JAGE_CHECK(s.run("vfxgraph.new", args).ok);
    vg::Graph empty;
    JAGE_CHECK(vg::load_graph(file, empty, error) && empty.nodes.empty() && !p::exists(p::join(s.assets()->assets_dir(), "vfx/FX/textures")));
    JAGE_CHECK(s.undo_mark() == mark + 1 && s.assets()->find_path(path));
    JAGE_CHECK(s.run("edit.undo").ok && !p::exists(file) && !s.assets()->find_path(path));
    JAGE_CHECK(s.run("edit.redo").ok && p::exists(file) && s.assets()->find_path(path));
    const auto add = [&] { return s.run("vfxgraph.add_context", Value(Object{{"path", Value(path)}, {"kind", Value("Spawn")}})); };
    JAGE_CHECK(add().ok);
    std::string edited, actual;
    JAGE_CHECK(p::read_text(file, edited));
    const std::string foreign = "\xEF\xBB\xBF" + edited + "\n";
    JAGE_CHECK(p::write_text(file, foreign));
    JAGE_CHECK(!s.run("vfxgraph.undo", args).ok && p::read_text(file, actual) && actual == foreign);
    JAGE_CHECK(add().ok && s.run("edit.undo").ok && p::read_text(file, actual) && actual == foreign);
    JAGE_CHECK(s.run("vfxgraph.redo", args).ok);
    JAGE_CHECK(s.play(error));
    JAGE_CHECK(!add().ok);
    s.stop();
}

JAGE_TEST(panels, vfx_graph_commands_refuse_invalid_edits_and_restore_the_exact_effect) {
    namespace ed = jage::editor;
    using jage::core::json::Object;
    jage::test::TempDir root("editor-vfx-graph", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    for (const auto& op : vg::edit_ops()) {
        const auto* c = ed::find_editor_command("vfxgraph." + std::string(op.name));
        JAGE_CHECK(c && c->needs_project && c->records == (op.name != "copy_nodes"));
    }
    const auto run = [&](std::string_view op, Object params = {}) {
        params.emplace_back("path", Value("vfx/demo.vfxgraph.json"));
        return session.run("vfxgraph." + std::string(op), Value(std::move(params)));
    };
    JAGE_CHECK(session.run("vfxgraph.nodes", Value(Object{})).ok);
    JAGE_CHECK(!session.run("vfxgraph.new", Value(Object{{"path", Value("vfx/../outside.vfxgraph.json")}})).ok);
    JAGE_CHECK(run("new").ok);
    JAGE_CHECK(!run("new").ok);
    const auto bytes = [&] {
        std::string data;
        JAGE_CHECK(jage::platform::read_text(jage::platform::join(session.assets()->assets_dir(), "vfx/demo.vfxgraph.json"), data));
        return data;
    };
    const auto empty = bytes();
    const auto compiled = run("compile");
    JAGE_CHECK(compiled.ok && compiled.value.find("ok") && compiled.value.find("program") &&
               compiled.value.find("program")->find("issues") && bytes() == empty);
    JAGE_CHECK(!run("undo").ok);
    auto made = run("add_context", {{"kind", Value("Spawn")}});
    JAGE_CHECK(made.ok && made.value.find("id"));
    if (!made.ok || !made.value.find("id")) return;
    const auto id = *made.value.find("id");
    const auto spawn = bytes();
    JAGE_CHECK(spawn != empty);
    JAGE_CHECK(!run("add_block", {{"context", id}, {"kind", Value("Gravity")}}).ok && bytes() == spawn);
    JAGE_CHECK(run("undo").ok && bytes() == empty);
    JAGE_CHECK(!run("undo").ok && run("redo").ok && bytes() == spawn);
    JAGE_CHECK(run("get").ok && run("add_block", {{"context", id}, {"kind", Value("ConstantRate")}}).ok);
    JAGE_CHECK(run("undo").ok && bytes() == spawn);
    auto window = ed::make_panel("vfxgraph");
    JAGE_CHECK(window && window->id() == "vfxgraph");
    if (!window) return;
    jage::ui::Document doc;
    doc.set_size(1100, 680);
    window->build(session, doc.root());
    (void)doc.update();
    JAGE_CHECK(doc.root().find("vfxgraph-canvas") && doc.root().find("vfx-head-" + id.as_string()));
    auto* compile = doc.root().find("vfxgraph-compile");
    JAGE_CHECK(compile && compile->on_click);
    if (compile && compile->on_click) compile->on_click(*compile);
    jage::ui::Document report;
    report.set_size(1100, 680);
    window->build(session, report.root());
    JAGE_CHECK(report.root().find("vfxgraph-result") && bytes() == spawn);
    const auto fold = [&](bool hide) { return run("fold", {{"node", id}, {"folded", Value(hide)}}); };
    JAGE_CHECK(!run("fold", {{"node", Value("missing")}, {"folded", Value(true)}}).ok);
    JAGE_CHECK(fold(true).ok && bytes() == spawn);
    jage::ui::Document compact;
    compact.set_size(1100, 680);
    window->build(session, compact.root());
    const auto name = id.as_string();
    JAGE_CHECK(compact.root().find("vfx-fold-" + name) && compact.root().find("vfx-flow-out-" + name + "-0"));
    JAGE_CHECK(doc.root().find("vfx-port-" + name + "-loop_duration") && !compact.root().find("vfx-port-" + name + "-loop_duration"));
    JAGE_CHECK(fold(false).ok && bytes() == spawn);
    auto* picker = doc.root().find("vfxgraph-property");
    JAGE_CHECK(picker && picker->on_change);
    if (!picker || !picker->on_change) return;
    picker->set_selected_index(1);
    picker->on_change(*picker);
    vg::Graph read;
    JAGE_CHECK(vg::read_graph(bytes(), read, error) && read.properties.size() == 1);
    if (read.properties.empty()) return;
    jage::ui::Document fields;
    fields.set_size(1100, 680);
    window->build(session, fields.root());
    (void)fields.update();
    JAGE_CHECK(!fields.root().find("vfxgraph-result"));
    auto* exposed = fields.root().find("vfx-expose-" + read.properties.front().id);
    JAGE_CHECK(exposed && exposed->on_change && exposed->checked() == read.properties.front().exposed);
    if (exposed && exposed->on_change) {
        const auto initial = read.properties.front().exposed;
        const auto saved = bytes();
        exposed->set_checked(!initial);
        exposed->on_change(*exposed);
        vg::Graph after;
        JAGE_CHECK(vg::read_graph(bytes(), after, error) && !after.properties.empty() && after.properties.front().exposed != initial);
        if (bytes() != saved) JAGE_CHECK(run("undo").ok && bytes() == saved);
    }
    auto* value = fields.root().find("vfx-default-" + read.properties.front().id);
    JAGE_CHECK(value && value->text() == "0" && value->on_change);
    if (!value || !value->on_change) return;
    value->set_text("2.5");
    value->on_change(*value);
    JAGE_CHECK(vg::read_graph(bytes(), read, error) && !read.properties.empty() &&
               read.properties.front().value.numbers == std::vector<double>{2.5});
    JAGE_CHECK(run("undo").ok);
    const auto choices = session.graphs.palette.choices("vfxgraph");
    const auto property = std::find_if(choices.begin(), choices.end(), [](const auto& k) { return k.kind == "Property"; });
    auto* add = fields.root().find("vfxgraph-add");
    JAGE_CHECK(property != choices.end() && add && add->on_change);
    if (!add || !add->on_change || property == choices.end()) return;
    add->set_selected_index(static_cast<std::size_t>(property - choices.begin()) + 1);
    add->on_change(*add);
    JAGE_CHECK(vg::read_graph(bytes(), read, error) && !read.properties.empty() &&
               std::any_of(read.nodes.begin(), read.nodes.end(), [&](const auto& node) {
                   return node.kind == "Property" && node.setting("property") == read.properties.front().id;
               }));
    JAGE_CHECK(run("undo").ok);
    JAGE_CHECK(run("undo").ok && bytes() == spawn);
    const std::string path = "vfx/FX/First.vfxgraph.json";
    JAGE_CHECK(new_test_effect(session, path, "test-sparks"));
    const auto file = session.assets()->checked_file(path);
    vg::Graph arranged;
    JAGE_CHECK(vg::load_graph(file, arranged, error) && !arranged.flow.empty());
    for (const auto& edge : arranged.flow) {
        const auto* left = arranged.find_node(edge.from_node);
        const auto* right = arranged.find_node(edge.to_node);
        JAGE_CHECK(left && right && left->x + 224 < right->x);
    }
    for (const auto& context : arranged.contexts) {
        const auto* node = arranged.find_node(context.node);
        if (node && (node->kind == "Spawn" || node->kind == "Initialize" || node->kind == "Update")) JAGE_CHECK(node->y == 18);
    }
    if (arranged.flow.empty()) return;
    const auto first = arranged.flow.front().from_node;
    const auto original = arranged.write();
    JAGE_CHECK(session.run("vfxgraph.move_node", Value(Object{{"path", Value(path)}, {"node", Value(first)}, {"x", Value(1.0)}, {"y", Value(3.0)}})).ok);
    JAGE_CHECK(session.run("vfxgraph.arrange", Value(Object{{"path", Value(path)}})).ok);
    JAGE_CHECK(vg::load_graph(file, arranged, error) && arranged.write() == original);
    JAGE_CHECK(session.run("vfxgraph.undo", Value(Object{{"path", Value(path)}})).ok);
    JAGE_CHECK(vg::load_graph(file, arranged, error) && arranged.find_node(first)->x == 1);
}

JAGE_TEST(panels, vfx_graph_resolves_subgraph_keys_and_pastes_selection_as_one_undo_step) {
    namespace ed = jage::editor;
    using jage::core::json::Object;
    using jage::core::json::Array;
    jage::test::TempDir root("vfx-subgraphs", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    const auto run = [&](std::string_view op, Object args = {}) {
        args.emplace_back("path", Value("vfx/check.vfxgraph.json"));
        return session.run("vfxgraph." + std::string(op), Value(std::move(args)));
    };
    JAGE_CHECK(run("new").ok);
    auto sub = vg::new_graph("Glow", vg::GraphKind::Operator);
    std::string key, output;
    JAGE_CHECK(vg::add_property(sub, "float", "Power", key, error));
    JAGE_CHECK(vg::add_node(sub, "SubgraphOutput", 0, 0, Value(Object{{"outputs", Value("glow:float")}}), output, error));
    const auto dir = session.assets()->assets_dir();
    JAGE_CHECK(vg::save_graph(jage::platform::join(dir, "vfx/glow.vfxsubgraph.json"), sub, error));
    const auto path = jage::platform::join(dir, "vfx/check.vfxgraph.json");
    const auto resolve = panel::resolver(*session.assets(), "vfx/check.vfxgraph.json");
    JAGE_CHECK(!resolve("../glow.vfxsubgraph.json") && resolve("glow.vfxsubgraph.json"));
    const auto added = run("add_node", {{"kind", Value("Subgraph")}, {"settings", Value(Object{{"graph", Value("glow.vfxsubgraph.json")}})}});
    const auto pi = run("add_node", {{"kind", Value("Pi")}, {"x", Value(320)}});
    JAGE_CHECK(added.ok && pi.ok);
    if (!added.ok || !pi.ok) return;
    const auto id = *added.value.find("id");
    const auto source = *pi.value.find("id");
    JAGE_CHECK(run("set_input", {{"node", id}, {"port", Value(key)}, {"value", Value(Object{{"value", Value(Array{Value(3)})}})}}).ok);
    JAGE_CHECK(!run("set_input", {{"node", id}, {"port", Value(0)}, {"value", Value()}}).ok);
    JAGE_CHECK(run("connect", {{"from", Value(Array{source, Value("out")})}, {"to", Value(Array{id, Value(key)})}}).ok);
    vg::Graph read;
    JAGE_CHECK(vg::load_graph(path, read, error) && read.input_edge(id.as_string(), key));
    vg::Issue problem;
    problem.node = id.as_string();
    problem.port = key;
    problem.message = "Input issue";
    const auto projected = panel::project(read, {problem}, &resolve);
    JAGE_CHECK(std::any_of(projected.nodes.begin(), projected.nodes.end(), [&](const auto& node) {
        return node.id == id.as_string() && std::any_of(node.ports.begin(), node.ports.end(), [&](const auto& port) {
            return port.key == key && port.label.starts_with("Power") && port.issue == problem.message;
        });
    }));
    const auto original = read.write();
    auto window = ed::make_panel("vfxgraph");
    jage::ui::Document doc;
    std::string theme;
    JAGE_CHECK(jage::platform::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    doc.set_size(1200, 680);
    window->build(session, doc.root());
    (void)doc.update();
    auto* surface = doc.root().find("vfxgraph-canvas");
    auto* a = doc.root().find("vfx-head-" + id.as_string());
    auto* b = doc.root().find("vfx-head-" + source.as_string());
    JAGE_CHECK(surface && a && b && surface->on_pointer && doc.root().find("vfx-port-" + id.as_string() + "-" + key));
    if (surface && a && b && surface->on_pointer) {
        const auto first = a->box().world, second = b->box().world;
        surface->on_pointer(*surface, {"down", first.x + 5, first.y + 5, 1});
        surface->on_pointer(*surface, {"up", first.x + 5, first.y + 5, 1});
        surface->on_pointer(*surface, {"down", second.x + 5, second.y + 5, 1, 0, 0, true});
        surface->on_pointer(*surface, {"up", second.x + 5, second.y + 5, 1});
        surface->on_pointer(*surface, {"down", first.x + 5, first.y + 5, 1});
        surface->on_pointer(*surface, {"move", first.x + 25, first.y + 15, 1});
        surface->on_pointer(*surface, {"up", first.x + 25, first.y + 15, 1});
        JAGE_CHECK(vg::load_graph(path, read, error) && read.find_node(id.as_string()) && read.find_node(source.as_string()) &&
                   read.find_node(id.as_string())->x == 20 &&
                   read.find_node(source.as_string())->x == 340);
        JAGE_CHECK(run("undo").ok && vg::load_graph(path, read, error) && read.write() == original);
    }
    const Value ids(Array{id, source});
    JAGE_CHECK(run("move_nodes", {{"nodes", ids}, {"dx", Value(15)}, {"dy", Value(4)}}).ok);
    const auto copied = run("copy_nodes", {{"nodes", ids}});
    JAGE_CHECK(copied.ok && copied.value.find("fragment"));
    if (!copied.ok || !copied.value.find("fragment")) return;
    JAGE_CHECK(run("undo").ok && vg::load_graph(path, read, error) && read.write() == original);
    JAGE_CHECK(run("paste", {{"fragment", *copied.value.find("fragment")}, {"dy", Value(200)}}).ok);
    JAGE_CHECK(vg::load_graph(path, read, error) && read.nodes.size() == 4 && read.edges.size() == 2);
    JAGE_CHECK(run("undo").ok && vg::load_graph(path, read, error) && read.write() == original);
    JAGE_CHECK(run("duplicate", {{"nodes", ids}, {"dx", Value(200)}}).ok);
    JAGE_CHECK(run("undo").ok && vg::load_graph(path, read, error) && read.write() == original);
    JAGE_CHECK(run("add_property", {{"name", Value("A")}, {"type", Value("float")}}).ok);
    JAGE_CHECK(run("add_property", {{"name", Value("B")}, {"type", Value("float")}}).ok);
    JAGE_CHECK(run("move_property", {{"property", Value("B")}, {"index", Value(0)}}).ok);
    JAGE_CHECK(vg::load_graph(path, read, error) && read.properties.size() == 2 && read.properties.front().name == "B");
}

JAGE_TEST(panels, particle_module_curve_and_gradient_edit_the_nested_value_once) {
    namespace ed = jage::editor;
    namespace sc = jage::schema;
    const auto* type = sc::find_type("ParticleEmitter");
    JAGE_CHECK(type);
    if (!type) return;
    jage::vfx::ParticleEmitter emitter;
    emitter.start_lifetime = jage::vfx::ramp();
    emitter.start_color.mode = jage::vfx::ParticleGradientMode::Gradient;
    emitter.start_color.gradient.color_count = 1;
    emitter.start_color.gradient.alpha_count = 1;
    auto data = sc::to_json(*type, &emitter);
    jage::ui::Document doc;
    int edits = 0;
    ed::build_component_widgets(doc.root(), *type, "ParticleEmitter", data, nullptr,
        [&](const ed::FieldRef& f, const Value& value, bool merge) {
            JAGE_CHECK(!merge && (f.path == "start_lifetime" || f.path == "start_color"));
            ++edits;
            data.set(f.path, value);
        });
    auto* curve = doc.root().find("keys-start_lifetime-plot");
    auto* color = doc.root().find("keys-start_color-plot");
    auto* add = doc.root().find("keys-start_lifetime-add");
    auto* step = doc.root().find("keys-start_color-step");
    JAGE_CHECK(curve && curve->on_paint && curve->on_pointer && color && color->on_paint && color->on_pointer);
    JAGE_CHECK(add && add->on_click && step && step->on_change);
    if (!add || !step || !add->on_click || !step->on_change) return;
    add->on_click(*add);
    step->set_checked(true);
    step->on_change(*step);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(edits == 2 && sc::from_json(*type, data, &emitter, issues));
    const auto& c = emitter.start_lifetime;
    JAGE_CHECK(c.count == 3 && c.keys[1].time == 0.5f && c.keys[1].value == 0.5f && c.keys[1].in_tangent == 1);
    JAGE_CHECK(emitter.start_color.gradient.stepped && emitter.start_color.gradient.color_count == 1);
}

JAGE_TEST(panels, vfx_key_drag_commits_once_cancel_keeps_bytes_and_undo_restores_the_original) {
    namespace ed = jage::editor;
    using jage::core::json::Object;
    jage::test::TempDir root("editor-vfx-keys", false);
    std::string error, theme;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Keys", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    const std::string path = "vfx/keys.vfxgraph.json";
    const auto run = [&](std::string_view op, Object params = {}) {
        params.emplace_back("path", Value(path));
        return session.run("vfxgraph." + std::string(op), Value(std::move(params)));
    };
    JAGE_CHECK(run("new").ok);
    JAGE_CHECK(run("add_property", {{"type", Value("curve")}, {"name", Value("Scale")}}).ok);
    JAGE_CHECK(run("add_property", {{"type", Value("gradient")}, {"name", Value("Tint")}}).ok);
    const auto read = [&] {
        vg::Graph graph;
        JAGE_CHECK(vg::load_graph(jage::platform::join(session.assets()->assets_dir(), path), graph, error));
        return graph;
    };
    const auto before = read();
    if (before.properties.size() != 2) { JAGE_CHECK(false); return; }
    auto example = before;
    std::string property;
    JAGE_CHECK(vg::add_node(example, "Property", 0, 0, Value(Object{{"property", Value(before.properties[0].id)}}), property, error));
    const auto projected = panel::project(example, {});
    JAGE_CHECK(projected.nodes.size() == 1 && projected.nodes[0].preview);
    const auto scale = "vfx-default-" + before.properties[0].id;
    const auto tint = "vfx-default-" + before.properties[1].id;
    auto window = ed::make_panel("vfxgraph");
    jage::ui::Document doc;
    JAGE_CHECK(jage::platform::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    doc.set_size(1100, 900);
    window->build(session, doc.root());
    (void)doc.update();
    auto* plot = doc.root().find(scale + "-plot");
    auto* alpha = doc.root().find(tint + "-alpha-0-Alpha");
    JAGE_CHECK(plot && plot->on_pointer && alpha && alpha->on_change && doc.root().find(tint + "-plot"));
    if (!plot || !plot->on_pointer || !alpha || !alpha->on_change) return;
    const auto r = plot->box().world;
    JAGE_CHECK(r.width > 40 && r.height > 32);
    const auto drag = [&](const char* release) {
        plot->on_pointer(*plot, {"down", r.x + 8, r.y + r.height - 9, 1});
        plot->on_pointer(*plot, {"move", r.x + r.width / 2, r.y + r.height / 2, 1});
        JAGE_CHECK(read().write() == before.write());
        plot->on_pointer(*plot, {release, r.x + r.width / 2, r.y + r.height / 2, 1});
    };
    drag("cancel");
    JAGE_CHECK(read().write() == before.write());
    drag("up");
    const auto changed = read();
    JAGE_CHECK(changed.properties.size() == 2 && changed.properties[0].value.curve.size() == 2 &&
               changed.properties[0].value.curve[0].time == 0.5f && changed.properties[0].value.curve[0].value == 0.5f);
    JAGE_CHECK(run("undo").ok && read().write() == before.write());
    alpha->set_text("bad");
    alpha->on_change(*alpha);
    JAGE_CHECK(read().write() == before.write() && alpha->text() == "1");
    alpha->set_text("0.25");
    alpha->on_change(*alpha);
    const auto result = read();
    JAGE_CHECK(result.properties.size() == 2 && result.properties[1].value.gradient.alphas.size() == 2 &&
               result.properties[1].value.gradient.alphas.front().alpha == 0.25f);
    JAGE_CHECK(run("undo").ok && read().write() == before.write());
}

JAGE_TEST(panels, curve_key_limits_are_specific_to_the_host_and_gradient_tracks_are_independent) {
    jage::ui::Document doc;
    vg::PortValue v;
    v.form = vg::ValueForm::Curve;
    v.curve.resize(jage::vfx::kCurveKeys);
    int edits = 0;
    const auto commit = [&](const vg::PortValue&) { ++edits; };
    jage::editor::build_key_editor(doc.root(), "module", v, true, commit);
    jage::editor::build_key_editor(doc.root(), "graph", v, false, commit);
    v.curve.resize(vg::kMaxCurveKeys);
    jage::editor::build_key_editor(doc.root(), "full", v, false, commit);
    v = {};
    v.form = vg::ValueForm::Gradient;
    v.gradient.colors.resize(jage::vfx::kGradientKeys);
    v.gradient.alphas.resize(1);
    jage::editor::build_key_editor(doc.root(), "tint", v, false, commit);
    const auto check = [&](const char* name, bool enabled) {
        auto* button = doc.root().find(name);
        JAGE_CHECK(button && button->enabled() == enabled);
    };
    check("module-add", false);
    check("graph-add", true);
    check("full-add", false);
    check("tint-add", false);
    check("tint-alpha-add", true);
    check("tint-alpha-0-remove", false);
    JAGE_CHECK(edits == 0);
}

JAGE_TEST(viewport, the_scene_view_warms_a_graph_while_its_cpu_preview_plays) {
    namespace ed = jage::editor;
    using jage::core::json::Object;
    if (!jage::test::require_native_backend("VFX preview")) return;
    jage::test::TempDir root("editor-vfx-preview", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    const char* path = "vfx/Sparks.vfxgraph.json";
    JAGE_CHECK(new_test_effect(session, path, "test-sparks"));
    vg::Graph graph;
    const auto file = session.assets()->checked_file(path);
    JAGE_CHECK(vg::load_graph(file, graph, error));
    std::vector<std::string> ids;
    for (const auto& node : graph.nodes) if (node.kind == "Initialize") ids.push_back(node.id);
    for (const auto& id : ids) JAGE_CHECK(vg::set_setting(graph, id, "path", Value("gpu"), error));
    JAGE_CHECK(jage::platform::write_text(file, graph.write()));
    session.assets()->scan();
    const auto asset = session.assets()->find_path(path);
    JAGE_CHECK(asset && !ids.empty());
    if (!asset || ids.empty()) return;
    const auto ref = asset->id.str();
    auto window = ed::make_panel("vfxgraph");
    jage::ui::Document doc;
    doc.set_size(1400, 780);
    window->build(session, doc.root());
    auto* button = doc.root().find("vfxgraph-compile");
    JAGE_CHECK(button && button->on_click);
    if (button && button->on_click) button->on_click(*button);
    jage::ui::Document report;
    report.set_size(1400, 780);
    window->build(session, report.root());
    const auto* cost = report.root().find("vfx-note-" + ids.front());
    JAGE_CHECK(cost && cost->text().find("B/particle") != std::string::npos);
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("sparks")}})).ok);
    const auto created = session.run("entity.create", Value(Object{{"name", Value("Sparks")}}));
    JAGE_CHECK(created.ok);
    if (!created.ok) return;
    const auto id = *created.value.find("created");
    for (const auto* type : {"Transform", "ParticleGraph"})
        JAGE_CHECK(session.run("component.add", Value(Object{{"id", id}, {"type", Value(type)}})).ok);
    JAGE_CHECK(session.run("property.set", Value(Object{{"id", id}, {"type", Value("ParticleGraph")}, {"field", Value("asset")}, {"value", Value(ref)}})).ok);
    auto& scene = ed::scene_view(session);
    scene.set_size(320, 180);
    const auto revision = session.active()->revision;
    const auto start = session.run("vfxgraph.preview", Value(Object{{"play", Value(true)}}));
    JAGE_CHECK(start.ok);
    if (!start.ok) return;
    auto& fx = ed::graph_preview(session);
    fx.advance(session, 0.1f);
    const auto cpu = fx.report();
    JAGE_CHECK(cpu.find("systems")->as_array().size() == ids.size());
    for (const auto& system : cpu.find("systems")->as_array()) JAGE_CHECK(system.find("form")->as_string() == "CPU");
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(scene.read_display(pixels, error) && !pixels.empty());
    if (!error.empty()) std::printf("    preview: %s\n", error.c_str());
    if (scene.renderer() && jage::vfx::gpu_simulates(*scene.renderer())) {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (fx.enabled && fx.report().find("compile_ms")->as_double() == 0 && std::chrono::steady_clock::now() < limit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            fx.advance(session, 1.0f / 60);
        }
        const auto ready = fx.report();
        const double ms = ready.find("compile_ms")->as_double();
        std::printf("    preview test-sparks: %zu systems, shader batch %.2f ms\n", ids.size(), ms);
        JAGE_CHECK(ms > 0 && ready.find("systems")->as_array().size() == ids.size());
        for (const auto& system : ready.find("systems")->as_array()) JAGE_CHECK(system.find("form")->as_string() == "GPU");
        JAGE_CHECK(scene.read_display(pixels, error) && !pixels.empty());
    }
    JAGE_CHECK(session.active()->revision == revision);
}

JAGE_TEST(panels, vfx_recorded_bounds_include_padding_and_undo_in_one_step) {
    using jage::core::json::Object;
    jage::test::TempDir root("editor-vfx-bounds", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    jage::editor::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    auto g = vg::new_graph("Jet");
    vg::Property flow;
    flow.name = "Flow";
    flow.id = "p0";
    flow.value.numbers = {1};
    flow.category = "Water";
    flow.has_range = true;
    flow.range_max = 10;
    g.properties.push_back(flow);
    vg::Property glow;
    glow.name = "Glow";
    glow.id = "p1";
    glow.type = vg::PropertyType::Gradient;
    glow.exposed = true;
    glow.value.form = vg::ValueForm::Gradient;
    glow.value.gradient.colors = {{0, {1, 0, 0, 1}}};
    glow.value.gradient.alphas = {{0, 1}};
    g.properties.push_back(glow);
    Value settings(Object{});
    std::string spawn, init, update, output, rate;
    JAGE_CHECK(vg::add_context(g, "Spawn", 0, 0, settings, spawn, error));
    JAGE_CHECK(vg::add_context(g, "Initialize", 250, 0, settings, init, error));
    JAGE_CHECK(vg::add_context(g, "Update", 500, 0, settings, update, error));
    JAGE_CHECK(vg::add_context(g, "OutputQuad", 750, 0, settings, output, error));
    JAGE_CHECK(vg::add_block(g, spawn, "ConstantRate", -1, settings, rate, error));
    JAGE_CHECK(vg::connect_flow(g, spawn, 0, init, 0, error));
    JAGE_CHECK(vg::connect_flow(g, init, 0, update, 0, error));
    JAGE_CHECK(vg::connect_flow(g, update, 0, output, 0, error));
    const auto run = [&](const char* command, double padding) {
        return session.run(command, Value(Object{{"path", Value("vfx/Jet.vfxgraph.json")}, {"padding", Value(padding)}}));
    };
    JAGE_CHECK(session.run("vfxgraph.new", Value(Object{{"path", Value("vfx/Jet.vfxgraph.json")}})).ok);
    const auto file = session.assets()->checked_file("vfx/Jet.vfxgraph.json");
    JAGE_CHECK(jage::platform::write_text(file, g.write()));
    JAGE_CHECK(!run("vfxgraph.record_bounds", -1).ok);
    JAGE_CHECK(run("vfxgraph.record_bounds", 2).ok);
    vg::Graph after;
    JAGE_CHECK(vg::load_graph(file, after, error));
    const auto* node = after.find_node(init);
    JAGE_CHECK(node && node->setting("bounds") == "recorded");
    JAGE_CHECK(node && node->inputs.contains("bounds_size") && node->inputs.at("bounds_size").numbers.front() >= 4);
    JAGE_CHECK(session.run("vfxgraph.undo", Value(Object{{"path", Value("vfx/Jet.vfxgraph.json")}})).ok);
    JAGE_CHECK(vg::load_graph(file, after, error) && after.write() == g.write());
    session.assets()->scan();
    const auto rec = session.assets()->find_path("vfx/Jet.vfxgraph.json");
    JAGE_CHECK(rec != nullptr);
    if (!rec) return;
    for (int i = 0; i < 2; ++i) {
        const auto created = session.run("entity.create", Value(Object{{"name", Value(i ? "Jet B" : "Jet A")}}));
        JAGE_CHECK(created.ok);
        if (!created.ok) return;
        const auto id = *created.value.find("created");
        JAGE_CHECK(session.run("component.add", Value(Object{{"id", id}, {"type", Value("Transform")}})).ok);
        JAGE_CHECK(session.run("component.add", Value(Object{{"id", id}, {"type", Value("ParticleGraph")}})).ok);
        JAGE_CHECK(session.run("property.set", Value(Object{{"id", id}, {"type", Value("ParticleGraph")}, {"field", Value("asset")}, {"value", Value(rec->id.str())}})).ok);
    }
    const auto revision = session.active()->revision;
    const auto preview = [&](Object args) { return session.run("vfxgraph.preview", Value(std::move(args))); };
    JAGE_CHECK(!preview({{"speed", Value(-1.0)}}).ok);
    const auto a = preview({{"time", Value(0.5)}});
    JAGE_CHECK(a.ok);
    if (!a.ok) return;
    const auto& systems = a.value.find("systems")->as_array();
    JAGE_CHECK(systems.size() == 1);
    if (systems.size() != 1) return;
    JAGE_CHECK(systems[0].find("alive")->as_int() > 0);
    JAGE_CHECK(systems[0].find("bytes")->as_int() >= systems[0].find("capacity")->as_int() * 6);
    auto& fx = jage::editor::graph_preview(session);
    fx.advance(session, 0.1f);
    JAGE_CHECK(!fx.playing && fx.time == 0.5);
    const auto two = preview({{"all", Value(true)}, {"restart", Value(true)}, {"play", Value(true)}, {"speed", Value(2.0)}});
    JAGE_CHECK(two.ok && fx.time == 0);
    fx.advance(session, 0.25f);
    JAGE_CHECK(fx.time == 0.5 && fx.report().find("systems")->as_array().size() == 2);
    JAGE_CHECK(preview({{"enabled", Value(false)}}).ok && !fx.enabled && !fx.frame);
    JAGE_CHECK(session.active()->revision == revision);
    const auto set = [&](double number) {
        vg::PortValue v;
        v.numbers = {number};
        return session.run("vfxgraph.set_override", Value(Object{{"property", Value("Flow")}, {"value", vg::port_value_json(v)}}));
    };
    JAGE_CHECK(!set(11).ok && session.active()->revision == revision);
    JAGE_CHECK(set(4).ok && session.active()->revision > revision);
    const auto* entity = session.active()->doc->find(session.primary());
    JAGE_CHECK(entity && entity->components.at("ParticleGraph").find("overrides") &&
        entity->components.at("ParticleGraph").find("overrides")->as_array().size() == 1);
    JAGE_CHECK(session.run("vfxgraph.set_override", Value(Object{{"property", Value("p0")}, {"reset", Value(true)}})).ok);
    JAGE_CHECK(vg::load_graph(file, after, error) && after.write() == g.write());
    JAGE_CHECK(preview({{"all", Value(true)}, {"time", Value(0.5)}}).ok);
    const Value target(Object{{"scene", Value(session.active()->name)}, {"id", Value(session.primary().str())}, {"property", Value("p1")}});
    JAGE_CHECK(session.run("keys.save", Value(Object{{"name", Value("Glow")}, {"value", vg::port_value_json(glow.value)}})).ok);
    JAGE_CHECK(session.run("keys.apply", Value(Object{{"name", Value("Glow")}, {"target", target}, {"link", Value(true)}})).ok);
    JAGE_CHECK(session.active()->doc->find(session.primary())->components.contains("ParticleGraphCurves"));
    const auto reset = [&] { return session.run("vfxgraph.set_override", Value(Object{{"property", Value("p1")}, {"reset", Value(true)}})); };
    JAGE_CHECK(!reset().ok);
    JAGE_CHECK(session.run("keys.detach", Value(Object{{"target", target}})).ok && reset().ok);
    session.shutdown();
    JAGE_CHECK(!session.command_state("vfxgraph.preview"));
}

namespace {
// A project with a graph of one float property, Flow, and the Inspector of an effect that plays it.
struct FlowGraph {
    const jage::test::TempDir root;
    jage::editor::Session s;
    Value entity;
    std::uint64_t asset = 0;
    std::string row, hint;

    explicit FlowGraph(const char* tag) : root(tag, false) {
        using jage::core::json::Object;
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root.path(), error));
        if (!s.active()) JAGE_CHECK(s.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
        JAGE_CHECK(s.run("vfxgraph.new", Value(Object{{"path", Value("vfx/Jet.vfxgraph.json")}})).ok);
        const auto flow = s.run("vfxgraph.add_property", Value(Object{{"path", Value("vfx/Jet.vfxgraph.json")}, {"type", Value("float")}, {"name", Value("Flow")}}));
        JAGE_CHECK(flow.ok && s.run("asset.scan").ok);
        if (flow.ok) row = "field-ParticleGraph-vfx-override-" + std::string(flow.value.find("id")->as_string());
    }
    void in_window() { s.frame_loop = s.open_world_in_background = true; }
    bool place(const char* path) {
        using jage::core::json::Object;
        const auto rec = s.assets()->find_path(path);
        const auto created = s.run("entity.create", Value(Object{{"name", Value("Jet")}}));
        if (rec == nullptr || !created.ok) return false;
        entity = *created.value.find("created");
        asset = rec->id.value;
        return s.run("component.add", Value(Object{{"id", entity}, {"type", Value("ParticleGraph")}, {"value", Value(Object{{"asset", Value(rec->id.str())}})}})).ok;
    }
    bool shown() {
        jage::ui::Document doc;
        jage::editor::graph_inspector(s, doc.root(), jage::scene::LocalId::parse(entity.as_string()));
        hint = doc.root().children().empty() ? std::string() : std::string(doc.root().children().front()->text());
        return doc.root().find(row) != nullptr;
    }
    // Frames until the Inspector shows Flow, first with the graph bound and its read still open, then with the read over; or it says anything but that it reads.
    bool read() {
        for (const jage::test::HangDeadline deadline; deadline.open();) {
            s.finish_background();
            jage::editor::step_graph_reads(s);
            while (s.background_running("vfxgraph.read") && jage::vfx::bound_graph(asset) == nullptr && deadline.open()) jage::platform::sleep_ns(200'000);
            if (shown()) { s.finish_background(); return shown(); }
            if (hint != kReading) break;
        }
        std::printf("    the Inspector says: %s\n", hint.c_str());
        return false;
    }
    static constexpr std::string_view kReading = "The effect's graph is being read";
};
}  // namespace

#include "particle_colors.inc"

// Bug: the Inspector read the graph of the effect it shows, with its meshes and point caches, on the window's thread at every build.
JAGE_TEST(asset_reads, the_inspector_of_a_graph_effect_waits_for_no_file) {
    using jage::core::json::Object;
    FlowGraph g("editor-reads-graph");
    jage::editor::Session& s = g.s;
    JAGE_CHECK(g.place("vfx/Jet.vfxgraph.json"));
    g.in_window();
    s.touch("assets");
    JAGE_CHECK(!g.shown() && g.hint == FlowGraph::kReading);
    JAGE_CHECK(g.read());
    // a drag of the shown value reads nothing: the graph's file is as it was read
    vg::PortValue flow;
    flow.numbers = {2.0};
    const auto drag = s.run("vfxgraph.set_override", Value(Object{{"property", Value("Flow")}, {"value", vg::port_value_json(flow)}}));
    if (!drag.ok) std::printf("    %s\n", drag.error.c_str());
    JAGE_CHECK(drag.ok && s.background().empty());
}

// Bug: the read began beside the write of the index it opens, and what it missed there stayed the Inspector's answer until the next change.
JAGE_TEST(asset_reads, a_graph_added_in_the_window_is_read_after_the_index_that_names_it) {
    namespace p = jage::platform;
    FlowGraph g("editor-reads-added");
    g.in_window();
    p::FileLock index;
    JAGE_CHECK(index.acquire(p::join(g.root.path(), "cache/index.lock")));
    const std::string folder = p::join(g.root.path(), "assets/vfx");
    std::string text;
    JAGE_CHECK(p::read_text(p::join(folder, "Jet.vfxgraph.json"), text) && p::write_text(p::join(folder, "Late.vfxgraph.json"), text));
    g.s.assets()->scan();
    g.s.touch("assets");
    JAGE_CHECK(g.place("vfx/Late.vfxgraph.json"));
    JAGE_CHECK(!g.shown() && g.hint == FlowGraph::kReading);
    std::thread writes([&] { p::sleep_ns(100'000'000); index.release(); });
    JAGE_CHECK(g.read());
    writes.join();
}

// Bug: a command on an effect whose graph nobody had read, and the start of its preview, read it on the window's thread.
JAGE_TEST(asset_reads, a_command_on_an_effect_and_its_preview_wait_beside_the_frames_for_the_graph) {
    using jage::core::json::Object;
    using jage::editor::test::ThreadReads;
    FlowGraph g("editor-reads-command");
    jage::editor::Session& s = g.s;
    JAGE_CHECK(g.place("vfx/Jet.vfxgraph.json"));
    const std::uint64_t id = s.assets()->find_path("vfx/Jet.vfxgraph.json")->id.value;
    g.in_window();
    s.watch_in_background = true;
    const auto answers = [&](std::string_view command, Value params) {
        jage::vfx::unbind_graph(id);
        s.touch("assets");
        jage::editor::CommandResult now, out;
        ThreadReads all = jage::editor::test::thread_reads([&] { now = s.run(command, std::move(params)); });
        const bool waits = static_cast<bool>(now.later);
        bool ended = !waits;
        for (const jage::test::HangDeadline deadline; !ended && deadline.open(); jage::platform::sleep_ns(200'000))
            all += jage::editor::test::thread_reads([&] { s.tick(1.0f / 60); ended = now.later(s, out); });
        if (!waits) out = now;
        std::printf("    %.*s: waited %d, %zu files read on the window's thread %s\n", static_cast<int>(command.size()), command.data(), waits ? 1 : 0, all.files, out.error.c_str());
        return waits && ended && out.ok && all.files == 0;
    };
    vg::PortValue flow;
    flow.numbers = {2.0};
    JAGE_CHECK(answers("vfxgraph.set_override", Value(Object{{"property", Value("Flow")}, {"value", vg::port_value_json(flow)}})));
    JAGE_CHECK(answers("vfxgraph.preview", Value(Object{{"play", Value(true)}})) && jage::editor::graph_preview(s).enabled);
    s.finish_background();
    s.shutdown();
}

JAGE_TEST(panels, key_presets_keep_tangents_across_projects_and_update_only_linked_effects) {
    using namespace jage;
    using core::json::Object;
    test::TempDir first("keys-source", false), second("keys-target", false);
    std::string error;
    editor::Session s;
    s.autosave_enabled = false;
    const auto run = [&](std::string_view op, Object args) { return s.run("keys." + std::string(op), Value(std::move(args))); };
    const auto open = [&](const std::string& path) {
        JAGE_CHECK(scene::Project::create(path, "Keys", error) && s.open_project(path, error));
    };
    open(first.path());
    vg::PortValue a;
    a.form = vg::ValueForm::Curve;
    a.curve = {{0, 0, -2, 3}, {1, 2, 5, 6}};
    const auto save = [&](bool replace) {
        return run("save", {{"name", Value("Kick")}, {"category", Value("Motion")}, {"value", vg::port_value_json(a)}, {"replace", Value(replace)}});
    };
    JAGE_CHECK(save(false).ok && !save(false).ok);
    JAGE_CHECK(!run("save", {{"name", Value("Bad")}, {"value", Value(Object{})}}).ok);
    JAGE_CHECK(!run("save", {{"scope", Value("engine")}, {"name", Value("Linear")}, {"value", vg::port_value_json(a)}}).ok);
    auto exported = run("export", {{"name", Value("Kick")}});
    JAGE_CHECK(exported.ok);
    if (!exported.ok) return;
    open(second.path());
    JAGE_CHECK(!run("export", {{"name", Value("Kick")}}).ok);
    JAGE_CHECK(run("import", {{"document", exported.value}}).ok);
    auto bad = exported.value;
    bad.set("version", Value(999.0));
    JAGE_CHECK(!run("import", {{"name", Value("Unexpected")}, {"document", bad}}).ok);
    const auto target = [](const char* path) { return Value(Object{{"path", Value(path)}, {"property", Value("Scale")}}); };
    const auto apply = [&](const char* path, bool link) {
        return run("apply", {{"name", Value("Kick")}, {"target", target(path)}, {"link", Value(link)}});
    };
    const char* x = "vfx/a.vfxgraph.json";
    const char* y = "vfx/b.vfxgraph.json";
    const char* z = "vfx/c.vfxgraph.json";
    for (const char* path : {x, y, z}) {
        JAGE_CHECK(s.run("vfxgraph.new", Value(Object{{"path", Value(path)}})).ok);
        JAGE_CHECK(s.run("vfxgraph.add_property", Value(Object{{"path", Value(path)}, {"type", Value("curve")}, {"name", Value("Scale")}})).ok);
        JAGE_CHECK(apply(path, path != z).ok);
    }
    const auto slope = [&](const char* path) {
        vg::Graph graph;
        JAGE_CHECK(vg::load_graph(s.assets()->checked_file(path), graph, error));
        auto* p = graph.find_property("Scale");
        return p && p->value.curve.size() == 2 ? p->value.curve[1].in_tangent : -1.0f;
    };
    JAGE_CHECK(!apply("vfx/../c.vfxgraph.json", true).ok);
    JAGE_CHECK(slope(x) == 5 && slope(y) == 5 && slope(z) == 5);
    std::string before;
    const auto path_y = s.assets()->checked_file(y);
    JAGE_CHECK(platform::read_text(path_y, before) && platform::write_text(path_y, "{}"));
    a.curve[1].in_tangent = 10;
    JAGE_CHECK(!save(true).ok && slope(x) == 5);
    JAGE_CHECK(platform::write_text(path_y, before));
    a.curve[1].in_tangent = 11;
    JAGE_CHECK(save(true).ok && slope(x) == 11 && slope(y) == 11 && slope(z) == 5);
    JAGE_CHECK(run("detach", {{"target", target(y)}}).ok);
    a.curve[1].in_tangent = 12;
    JAGE_CHECK(save(true).ok && slope(x) == 12 && slope(y) == 11);
    JAGE_CHECK(s.open_project(second.path(), error));
    a.curve[1].in_tangent = 13;
    JAGE_CHECK(save(true).ok && slope(x) == 13 && slope(y) == 11);
}

JAGE_TEST(panels, personal_gradients_keep_hdr_step_alpha_and_favorites_and_render_in_other_projects) {
    using namespace jage;
    using core::json::Object;
    test::TempDir first("keys-project-a", false), second("keys-project-b", false), personal("keys-home");
    std::string error;
    editor::Session s;
    s.autosave_enabled = false;
    const auto open = [&](const std::string& path) {
        JAGE_CHECK(scene::Project::create(path, "Keys", error) && s.open_project(path, error));
        editor::key_library(s).personal_root = personal.path();
    };
    open(first.path());
    vg::PortValue a;
    a.form = vg::ValueForm::Gradient;
    a.gradient.colors = {{0, {3, 0.25f, 0.75f, 1}}, {1, {0, 0, 1, 1}}};
    a.gradient.alphas = {{0, 0}, {0.5f, 0.75f}, {1, 1}};
    a.gradient.stepped = true;
    const auto value = vg::port_value_json(a);
    const Value args(Object{{"scope", Value("personal")}, {"name", Value("Glow")}});
    auto save = args;
    save.set("category", Value("Lighting"));
    save.set("value", value);
    JAGE_CHECK(s.run("keys.save", save).ok && s.run("keys.favorite", args).ok);
    open(second.path());
    const auto result = s.run("keys.export", args);
    JAGE_CHECK(result.ok);
    if (!result.ok) return;
    JAGE_CHECK(core::json::write(*result.value.find("value")) == core::json::write(value));
    JAGE_CHECK(s.run("keys.import", Value(Object{{"document", result.value}})).ok);
    JAGE_CHECK(s.run("keys.open", Value(Object{{"field", Value("glow")}})).ok);
    ui::Document doc;
    auto& library = editor::key_library(s);
    library.filter = "Lighting";
    library.favorites = true;
    bool loaded = false;
    editor::build_key_editor(doc.root(), "glow", a, false, [&](const vg::PortValue& v) {
        loaded = v.gradient.stepped && v.gradient.alphas.size() == 3 && v.gradient.colors[0].color.r == 3;
    }, &s);
    auto* load = doc.root().find("glow-preset-0-load");
    JAGE_CHECK(doc.root().find("glow-preset-0-preview") && !doc.root().find("glow-preset-1-preview"));
    if (load && load->on_click) load->on_click(*load);
    JAGE_CHECK(loaded);
    JAGE_CHECK(platform::write_text(platform::join(personal.path(), "key-presets.json"), "corrupt"));
    save.set("replace", Value(true));
    JAGE_CHECK(!s.run("keys.save", save).ok);
}

JAGE_TEST(panels, linked_module_keys_undo_as_one_edit_and_reject_seven_keys) {
    using namespace jage;
    using core::json::Object;
    test::TempDir dir("keys-entity", false);
    std::string error;
    editor::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(scene::Project::create(dir.path(), "Keys", error) && s.open_project(dir.path(), error));
    if (!s.active()) JAGE_CHECK(s.run("scene.open", Value(Object{{"name", Value("main")}})).ok);
    const auto created = s.run("entity.create", Value(Object{{"name", Value("Spark")}}));
    JAGE_CHECK(created.ok);
    if (!created.ok || !s.active()) return;
    const auto id = scene::LocalId::parse(created.value.find("created")->as_string());
    vfx::ParticleEmitter emitter;
    emitter.start_lifetime = vfx::ramp();
    emitter.start_lifetime.mode = vfx::ParticleCurveMode::TwoCurves;
    emitter.start_lifetime.multiplier = 3;
    const auto* type = schema::find_type("ParticleEmitter");
    Value whole = schema::to_json(*type, &emitter, scene::scene_ref_codec());
    whole.set("sparkle", Value(7));  // no loaded code declares it
    const auto added = s.apply(scene::cmd_set_component(id, "ParticleEmitter", std::move(whole)));
    if (!added.ok) std::printf("    keys: %s\n", added.reason.c_str());
    JAGE_CHECK(added.ok);
    Value target(Object{{"scene", Value(s.active()->name)}, {"id", Value(id.str())}, {"component", Value("ParticleEmitter")},
                        {"field", Value("start_lifetime")}, {"lower", Value(true)}});
    const auto check = [&](float expected) {
        std::vector<schema::Issue> issues;
        auto& current = s.active()->doc->find(id)->components;
        if (!current.contains("ParticleEmitter") || !schema::from_json(*type, current.at("ParticleEmitter"), &emitter, issues, scene::scene_ref_codec())) return false;
        if (const Value* sparkle = current.at("ParticleEmitter").find("sparkle"); sparkle == nullptr || sparkle->as_int() != 7) return false;
        const auto& c = emitter.start_lifetime;
        return c.count == 2 && c.count_min == 2 && c.multiplier == 3 && c.keys[1].value == 1 && c.keys_min[1].value == expected;
    };
    vg::PortValue a;
    a.form = vg::ValueForm::Curve;
    a.curve = {{0, 0, 0, 0}, {1, 2, 1, 1}};
    const auto save = [&] {
        return s.run("keys.save", Value(Object{{"name", Value("Pulse")}, {"value", vg::port_value_json(a)}, {"replace", Value(true)}}));
    };
    JAGE_CHECK(save().ok);
    const auto applied = s.run("keys.apply", Value(Object{{"target", target}, {"name", Value("Pulse")}, {"link", Value(true)}}));
    if (!applied.ok) std::printf("    keys: %s\n", applied.error.c_str());
    JAGE_CHECK(applied.ok);
    if (!applied.ok) return;
    JAGE_CHECK(check(2) && editor::linked_preset(s, target) == "Pulse");
    a.curve[1].value = 4;
    JAGE_CHECK(save().ok && check(4));
    JAGE_CHECK(s.undo().ok && check(2));
    JAGE_CHECK(s.redo().ok && check(4));
    a.curve.resize(7, a.curve.back());
    JAGE_CHECK(!save().ok && check(4));
    JAGE_CHECK(s.save_all(error) && s.open_project(dir.path(), error));
    a.curve.resize(2);
    a.curve[1].value = 5;
    const auto saved = save();
    if (!saved.ok) std::printf("    keys: %s\n", saved.error.c_str());
    JAGE_CHECK(saved.ok);
    JAGE_CHECK(s.run("scene.open", Value(Object{{"name", Value("main")}})).ok);
    if (s.active() && s.active()->doc->find(id)) JAGE_CHECK(check(5));
    else JAGE_CHECK(false);
}
