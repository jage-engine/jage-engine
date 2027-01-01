// The shared graph canvas: the ways of the wires and Tidy Up without a window, then the canvas as a module opens it, then both graph files.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>

#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/graph_canvas.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"

namespace view = jage::editor::graph;
namespace ui = jage::ui;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

namespace {
view::Link link(const view::Obstacle& a, const view::Obstacle& b, const std::string& socket, float ay, float by) {
    return {a.id, b.id, a.id + socket, b.id + socket, a.rect.x + a.rect.width - 8, a.rect.y + ay, b.rect.x + 8, b.rect.y + by};
}
bool inside(const std::vector<float>& line, const ui::Rect& r) {
    for (std::size_t i = 0; i + 3 < line.size(); i += 2) {
        const float x0 = std::min(line[i], line[i + 2]), x1 = std::max(line[i], line[i + 2]), y0 = std::min(line[i + 1], line[i + 3]), y1 = std::max(line[i + 1], line[i + 3]);
        if (x1 > r.x && x0 < r.x + r.width && y1 > r.y && y0 < r.y + r.height) return true;
    }
    return false;
}
// The place of the one upright piece that passes this height.
float lane_at(const std::vector<float>& line, float y) {
    for (std::size_t i = 0; i + 3 < line.size(); i += 2)
        if (line[i] == line[i + 2] && std::min(line[i + 1], line[i + 3]) <= y && std::max(line[i + 1], line[i + 3]) >= y) return line[i];
    return -1;
}
view::Document chain(int nodes, int columns) {
    view::Document doc;
    for (int i = 0; i < nodes; ++i) {
        auto& n = doc.nodes.emplace_back();
        n.id = "n" + std::to_string(i);
        n.title = "Node " + std::to_string(i);
        n.x = static_cast<float>(i % columns) * 280;
        n.y = static_cast<float>(i / columns) * 160;
        n.ports = {{0, "In", false}, {1, "Side", false}, {2, "Out", true}};
        if (i % columns > 0) doc.edges.push_back({{"n" + std::to_string(i - 1), 2}, {n.id, 0}});
        if (i % columns > 1 && i >= columns) doc.edges.push_back({{"n" + std::to_string(i - columns - 2), 2}, {n.id, 1}});
    }
    return doc;
}
struct Opened {
    ui::Document doc;
    view::Canvas canvas;
    ui::Element* surface = nullptr;
    int rebuilds = 0;
    void build(const view::Document& graph, view::Actions actions = {}) {
        std::string theme;
        JAGE_CHECK(surface != nullptr || (jage::platform::read_text(jage::editor::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor")));
        doc.set_size(800, 600);
        doc.root().clear_children();
        surface = &jage::editor::add_child(doc.root(), "VisualElement", "canvas");
        surface->set_inline_style("width: 800px; height: 600px;");
        actions.changed = [this] { ++rebuilds; };
        canvas.build(*surface, graph, "t-", std::move(actions));
        (void)doc.update();
        paint();
    }
    void paint() {
        ui::DrawList list;
        surface->on_paint(*surface, list, surface->box().world);
    }
    void point(std::string_view kind, float x, float y, bool shift = false, int button = 1) { surface->on_pointer(*surface, {kind, x, y, button, 0, 0, shift}); }
};
}  // namespace

JAGE_TEST(graph_canvas, a_wire_goes_around_blocks_and_titles_and_is_plain_without_them) {
    const view::Obstacle a{"a", {0, 0, 100, 60}}, c{"c", {400, 0, 100, 60}};
    view::Obstacle b{"b", {200, -20, 100, 100}}, title{"title", {180, -60, 140, 20}};
    view::Router router;
    router.set({a, b, title, c}, {link(a, c, "0", 30, 30)});
    JAGE_CHECK(router.step(1000000) && router.routes().size() == 1);
    const auto& route = router.routes().front();
    JAGE_CHECK(route.form == view::Route::Form::Around && !inside(route.points, {193, -27, 114, 114}) && !inside(route.points, {173, -67, 154, 34}));
    b.rect.y = title.rect.y = 400;
    router.set({a, b, title, c}, {link(a, c, "0", 30, 30)});
    JAGE_CHECK(router.step(1000000) && router.routes().front().form == view::Route::Form::Plain);
}

JAGE_TEST(graph_canvas, wires_of_one_lane_keep_their_distance_and_those_of_one_output_share_it) {
    const view::Obstacle a{"a", {0, 0, 100, 60}}, b{"b", {200, -200, 100, 320}}, c{"c", {400, 0, 100, 60}}, d{"d", {400, 90, 100, 60}};
    auto first = link(a, c, "0", 20, 30), second = link(a, c, "1", 40, 45), twin = link(a, d, "0", 20, 30);
    view::Router router;
    router.set({a, b, c, d}, {first, second, twin});
    JAGE_CHECK(router.step(1000000));
    const auto& routes = router.routes();
    for (const auto& r : routes) JAGE_CHECK(r.form == view::Route::Form::Around && !inside(r.points, {193, -207, 114, 334}));
    const float one = lane_at(routes[0].points, 80), other = lane_at(routes[1].points, 80), shared = lane_at(routes[2].points, 80);
    JAGE_CHECK(one > 0 && other > 0 && std::fabs(one - other) >= 5.9f && one == shared);
}

JAGE_TEST(graph_canvas, a_wire_whose_socket_is_covered_has_no_way) {
    const view::Obstacle a{"a", {0, 0, 100, 60}}, over{"over", {60, -40, 200, 160}}, c{"c", {400, 0, 100, 60}};
    view::Router router;
    router.set({a, over, c}, {link(a, c, "0", 30, 30)});
    JAGE_CHECK(router.step(1000000) && router.routes().front().form == view::Route::Form::Below);
}

JAGE_TEST(graph_canvas, a_move_among_five_hundred_nodes_searches_only_the_wires_it_reaches) {
    const auto doc = chain(500, 25);
    const auto sizes = view::estimate(doc);
    std::vector<view::Obstacle> blocks;
    std::map<std::string, std::size_t> at;
    for (const auto& n : doc.nodes) { at[n.id] = blocks.size(); blocks.push_back({n.id, {n.x, n.y, n.width, sizes.at(n.id).height}}); }
    const auto links = [&] {
        std::vector<view::Link> out;
        for (const auto& e : doc.edges) {
            auto l = link(blocks[at[e.from.node]], blocks[at[e.to.node]], "", 80, e.to.port == 0 ? 38.0f : 59.0f);
            l.target += std::to_string(e.to.port);
            out.push_back(l);
        }
        return out;
    };
    view::Router router;
    router.set(blocks, links());
    int frames = 1;
    std::size_t most = 0, before = 0;
    for (bool done = false; !done; ++frames) {
        done = router.step(2000);
        most = std::max(most, router.work.steps - before);
        before = router.work.steps;
    }
    const auto whole = router.work;
    JAGE_CHECK(whole.routed == doc.edges.size() && most < 6000);
    JAGE_CHECK(frames > 1);
    router.work = {};
    blocks[262].rect.x += 30;
    blocks[262].rect.y += 20;
    router.set(blocks, links());
    JAGE_CHECK(router.step(1000000));
    JAGE_CHECK(router.work.routed >= 2 && router.work.routed * 10 < whole.routed && router.work.steps * 5 < whole.steps);
    router.work = {};
    router.set(blocks, links());
    JAGE_CHECK(router.step(20000) && router.work.routed == 0 && router.work.steps == 0);
}

JAGE_TEST(graph_canvas, the_search_for_one_long_way_is_split_over_frames_and_ends_the_same) {
    // no way leads to the covered socket, so every window is searched through up to the whole graph
    std::vector<view::Obstacle> blocks{{"from", {-300, 300, 120, 80}}, {"to", {1500, 500, 120, 80}}, {"cap", {1460, 440, 60, 200}}};
    for (int i = 0; i < 100; ++i) blocks.push_back({"b" + std::to_string(i), {static_cast<float>(i % 10 * 130 + i * 37 % 41), static_cast<float>(i / 10 * 90 + i * 53 % 31), 80, 40}});
    const std::vector<view::Link> wires{link(blocks[0], blocks[1], "0", 30, 30), link(blocks[0], blocks.back(), "1", 30, 20)};
    view::Router whole, split;
    whole.set(blocks, wires);
    split.set(blocks, wires);
    JAGE_CHECK(whole.step(100000000) && whole.routes().front().form == view::Route::Form::Below);
    std::size_t most = 0, before = 0;
    int frames = 0;
    for (bool done = false; !done; ++frames) {
        done = split.step(1000);
        most = std::max(most, split.work.steps - before);
        before = split.work.steps;
        split.set(blocks, wires);  // the panel was built again
    }
    std::printf("    %zu places in one go, at most %zu in each of %d frames\n", whole.work.steps, most, frames);
    JAGE_CHECK(frames > 4 && most * 4 < whole.work.steps && split.routes().front().form == view::Route::Form::Below);
    JAGE_CHECK(split.routes()[1].form == whole.routes()[1].form && split.routes()[1].points == whole.routes()[1].points);
}

JAGE_TEST(graph_canvas, tidy_up_runs_every_wire_to_the_right_with_the_output_last_and_gives_the_same_picture_again) {
    auto doc = chain(12, 4);
    doc.nodes[1].last = true;
    doc.edges.erase(std::remove_if(doc.edges.begin(), doc.edges.end(), [](const auto& e) { return e.from.node == "n1"; }), doc.edges.end());
    const auto sizes = view::estimate(doc);
    const auto places = view::tidy(doc, sizes);
    JAGE_CHECK(places.size() == doc.nodes.size());
    std::map<std::string, view::Place> at;
    float right = 0;
    for (const auto& p : places) {
        at[p.node] = p;
        right = std::max(right, p.x);
        JAGE_CHECK(std::fmod(p.x, 10.0f) == 0 && std::fmod(p.y, 10.0f) == 0);
    }
    for (const auto& e : doc.edges) JAGE_CHECK(at[e.from.node].x + sizes.at(e.from.node).width + 40 <= at[e.to.node].x);
    for (const auto& p : places) JAGE_CHECK(p.node == "n1" ? p.x == right : p.x < right);
    for (const auto& p : places) for (const auto& q : places)
        if (p.node < q.node && p.x == q.x) JAGE_CHECK(p.y + sizes.at(p.node).height <= q.y || q.y + sizes.at(q.node).height <= p.y);
    for (auto& n : doc.nodes) { n.x = -n.y; n.y = 7; }
    JAGE_CHECK(view::tidy(doc, sizes) == places);
}

JAGE_TEST(graph_canvas, tidy_up_keeps_a_group_together_under_its_title_and_moves_only_the_selection) {
    auto doc = chain(12, 4);
    for (const std::size_t i : {std::size_t{1}, std::size_t{2}, std::size_t{9}}) doc.nodes[i].group = "Bark";
    const auto sizes = view::estimate(doc);
    for (const auto& p : view::tidy(doc, sizes)) for (auto& n : doc.nodes) if (n.id == p.node) { n.x = p.x; n.y = p.y; }
    const auto frames = view::frames(doc, sizes);
    JAGE_CHECK(frames.size() == 1 && frames.front().nodes.size() == 3 && frames.front().title.height == 20);
    const auto& r = frames.front().rect;
    for (const auto& n : doc.nodes) if (n.group.empty())
        JAGE_CHECK(n.x >= r.x + r.width || n.x + n.width <= r.x || n.y >= r.y + r.height || n.y + sizes.at(n.id).height <= r.y);
    const std::vector<std::string> two{"n4", "n5"};
    const auto some = view::tidy(doc, sizes, two);
    JAGE_CHECK(some.size() == 2 && some[0].node == "n4" && some[0].x < some[1].x);
}

JAGE_TEST(graph_canvas, tidy_up_of_five_hundred_nodes_looks_at_each_wire_a_few_times) {
    const auto doc = chain(500, 25);
    view::TidyWork work;
    JAGE_CHECK(view::tidy(doc, view::estimate(doc), {}, &work).size() == 500);
    JAGE_CHECK(work.visits < 20 * (doc.nodes.size() + doc.edges.size()));
}

JAGE_TEST(graph_canvas, the_view_zooms_around_the_pointer_and_shows_the_selection_or_all) {
    Opened o;
    o.build(chain(8, 4));
    const auto under = o.canvas.view.at(300, 200);
    o.surface->on_pointer(*o.surface, {"wheel", 300, 200, 0, 0, -40, false, true});
    const auto still = o.canvas.view.at(300, 200);
    JAGE_CHECK(o.canvas.view.zoom > 1.4f && std::fabs(under.x - still.x) < 0.1f && std::fabs(under.y - still.y) < 0.1f);
    for (int i = 0; i < 40; ++i) o.canvas.zoom_at(300, 200, 0.8f);
    JAGE_CHECK(std::fabs(o.canvas.view.zoom - 0.2f) < 0.001f);
    o.canvas.show_all();
    const auto& v = o.canvas.view;
    JAGE_CHECK(v.x >= 0 && v.y >= 0 && v.x + (3 * 280 + 190) * v.zoom <= 800 && v.zoom < 1);
    o.canvas.selected = "n7";
    ui::KeyboardEvent f;
    f.key = ui::Key::F;
    f.down = true;
    o.doc.focus(o.surface);
    o.surface->on_key(*o.surface, f);
    const auto middle = v.at(400, 300);
    JAGE_CHECK(f.prevented && v.zoom == 1 && middle.x > 840 && middle.x < 1030 && middle.y > 160 && middle.y < 330);
}

JAGE_TEST(graph_canvas, moving_and_zooming_five_hundred_nodes_searches_no_wire_and_lays_out_no_node) {
    Opened o;
    o.build(chain(500, 25));
    for (int i = 0; i < 1000 && o.canvas.router().waiting(); ++i) o.paint();
    JAGE_CHECK(!o.canvas.router().waiting());
    const auto before = o.canvas.router().work;
    int laid = 0;
    for (const auto& child : o.surface->children().front()->children()) child->on_geometry_changed = [&](ui::Element&, const ui::Rect&, const ui::Rect&) { ++laid; };
    (void)o.doc.update();
    laid = 0;
    for (int i = 0; i < 10; ++i) {
        o.surface->on_pointer(*o.surface, {"wheel", 300, 200, 0, 12, 9});
        o.surface->on_pointer(*o.surface, {"wheel", 300, 200, 0, 0, 6, false, true});
        (void)o.doc.update();
        o.paint();
    }
    JAGE_CHECK(laid == 0 && o.rebuilds == 0);
    JAGE_CHECK(o.canvas.router().work.routed == before.routed && o.canvas.router().work.steps == before.steps);
}

JAGE_TEST(graph_canvas, a_node_in_pairs_has_its_kind_beside_the_title_and_each_input_left_of_an_output) {
    auto doc = chain(1, 1);
    auto& n = doc.nodes[0];
    n.kind = "Noise";
    n.paired = true;
    n.ports = {{0, "Out", true}, {1, "In"}, {2, "Side"}, {3, "More", true}, {4, "Last"}};
    Opened o;
    o.build(doc);
    const auto box = [&](const char* name) { const ui::Element* e = o.doc.root().find(name); JAGE_CHECK(e != nullptr); return e != nullptr ? e->box().world : ui::Rect{}; };
    const ui::Rect card = box("t-node-n0"), title = box("t-head-n0"), kind = box("t-kind-n0");
    JAGE_CHECK(kind.width > 0 && std::fabs(kind.y + kind.height / 2 - title.y - title.height / 2) < 2 && kind.x >= title.x + title.width && kind.x + kind.width <= card.x + card.width);
    const ui::Rect in = box("t-port-n0-1"), out = box("t-port-n0-0"), side = box("t-port-n0-2"), more = box("t-port-n0-3"), last = box("t-port-n0-4");
    JAGE_CHECK(in.y == out.y && in.x < out.x && in.x + in.width <= out.x && side.y == more.y && side.y > in.y && last.y > side.y);
    JAGE_CHECK(std::fabs(out.x + out.width - more.x - more.width) < 0.5f && std::fabs(last.width - in.width - out.width) < 0.5f);
    const float guess = view::estimate(doc).at("n0").height;
    JAGE_CHECK(guess >= card.height && guess < card.height + 24);
}

// A panel asks for the whole graph as it opens it, before anything has a size.
JAGE_TEST(graph_canvas, the_whole_graph_shows_once_a_new_canvas_has_its_size) {
    Opened o;
    o.build(chain(40, 20));
    ui::Element& fresh = jage::editor::add_child(o.doc.root(), "VisualElement", "later", "jage-grow jage-graph-canvas");
    view::Canvas canvas;
    canvas.build(fresh, chain(40, 20), "l-", {});
    canvas.show_all();
    JAGE_CHECK(canvas.view.zoom == 1);
    (void)o.doc.update();
    canvas.tick();
    JAGE_CHECK(canvas.view.zoom < 0.5f);
    // a graph just opened shows its end where all of it would be too small to read, a small one shows whole
    view::Canvas opened;
    opened.build(fresh, chain(40, 20), "l-", {});
    opened.show_result();
    JAGE_CHECK(opened.view.zoom == 1);
    (void)o.doc.update();
    opened.tick();
    const auto room = fresh.box().world;
    const auto edge = opened.view.at(room.width, room.height / 2);
    JAGE_CHECK(opened.view.zoom == 0.75f && edge.x > 19 * 280 + 190 && edge.x < 19 * 280 + 190 + 60);
    opened.build(fresh, chain(2, 2), "l-", {});
    (void)o.doc.update();
    opened.show_result();
    JAGE_CHECK(opened.view.zoom == 1);
}

JAGE_TEST(graph_canvas, a_module_draws_its_own_nodes_and_hears_of_a_dropped_wire_a_double_click_and_a_box) {
    auto doc = chain(2, 2);
    doc.nodes[0].picture = 60;
    doc.nodes[0].ports[2].color = ui::Color::rgba(1, 0, 0);
    doc.nodes[1].ports[1].extra = true;
    Opened o;
    std::string dropped, opened;
    float x = 0, y = 0, add = 0;
    const auto actions = [&] {
        view::Actions a;
        a.wire_dropped = [&](const view::Socket& from, float px, float py) { dropped = from.node; x = px; y = py; };
        a.add_at = [&](float px, float) { add = px; };
        a.open = [&](const std::string& id, bool) { opened = id; };
        a.move_nodes = [](const std::vector<std::string>&, float, float) {};
        return a;
    };
    o.canvas.set_picture("n0", {77, 64, 64});
    o.build(doc, actions());
    JAGE_CHECK(o.doc.root().find("t-port-n1-0") != nullptr && o.doc.root().find("t-port-n1-1") == nullptr);
    const auto chevron = o.doc.root().find("t-more-n1")->box().world;
    o.point("down", chevron.x + 3, chevron.y + 3);
    JAGE_CHECK(opened == "n1");
    doc.opened.insert("n1");
    o.build(doc, actions());
    JAGE_CHECK(o.doc.root().find("t-port-n1-1") != nullptr);
    JAGE_CHECK(o.canvas.picture("n0") != nullptr && o.canvas.picture("n0")->key == 77);
    const auto pin = o.doc.root().find("t-port-n0-2")->box().world;
    o.point("down", pin.x + pin.width - 4, pin.y + 4);
    o.point("move", 240, 400);
    o.point("up", 240, 400);
    JAGE_CHECK(dropped == "n0" && std::fabs(x - 240) < 1 && std::fabs(y - 400) < 1);
    o.point("down", 50, 500);
    o.point("up", 50, 500);
    o.point("down", 50, 500);
    o.point("up", 50, 500);
    JAGE_CHECK(std::fabs(add - 50) < 1);
    o.point("down", 600, 500, true);
    o.point("move", 300, 10, true);
    o.point("up", 300, 10, true);
    JAGE_CHECK(o.canvas.selection == std::vector<std::string>{"n1"});
    doc.nodes.erase(doc.nodes.begin());
    doc.edges.clear();
    o.build(doc, actions());
    JAGE_CHECK(o.canvas.picture("n0") == nullptr);
}

JAGE_TEST(graph_canvas, a_selection_of_a_shader_graph_moves_copies_groups_and_tidies_in_one_undo_step_each) {
    namespace ed = jage::editor;
    jage::test::TempDir root("graph-canvas", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root.path(), "Graph", error));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(root.path(), error));
    if (!session.active()) JAGE_CHECK(session.run("scene.new", Value(Object{{"name", Value("graph")}})).ok);
    const std::string path = "shaders/check.shadergraph.json";
    const auto run = [&](const std::string& op, Object args = {}) {
        args.emplace_back("path", Value(path));
        return session.run("shadergraph." + op, Value(std::move(args)));
    };
    const auto bytes = [&] { std::string text; (void)jage::platform::read_text(jage::platform::join(session.assets()->assets_dir(), path), text); return text; };
    const auto count = [&] { return run("get").value.find("nodes")->as_array().size(); };
    JAGE_CHECK(run("new").ok);
    const auto property = run("add_property", {{"type", Value("float")}, {"name", Value("Wear")}, {"reference", Value("_Wear")}});
    if (!property.ok) std::printf("    %s\n", property.error.c_str());
    JAGE_CHECK(property.ok);
    if (!property.ok) return;
    const auto source = run("add_node", {{"kind", Value("Property")}, {"settings", Value(Object{{"property", *property.value.find("property")}})}});
    const auto product = run("add_node", {{"kind", Value("Multiply")}, {"x", Value(40)}});
    JAGE_CHECK(property.ok && source.ok && product.ok);
    if (!source.ok || !product.ok) return;
    const Value ids(Array{*source.value.find("node"), *product.value.find("node")});
    const auto original = bytes();
    const auto nodes = count();
    const auto undone = [&] { return bytes() != original && run("undo").ok && bytes() == original; };
    JAGE_CHECK(run("move_nodes", {{"nodes", ids}, {"dx", Value(15)}, {"dy", Value(4)}}).ok && undone());
    JAGE_CHECK(run("set_group", {{"nodes", ids}, {"group", Value("Wear")}}).ok && undone());
    JAGE_CHECK(run("tidy").ok && undone());
    JAGE_CHECK(run("remove_nodes", {{"nodes", ids}}).ok && count() == nodes - 2 && undone());
    const auto copied = run("copy_nodes", {{"nodes", ids}});
    JAGE_CHECK(copied.ok && bytes() == original);
    if (!copied.ok) return;
    const auto pasted = run("paste", {{"fragment", *copied.value.find("fragment")}, {"dy", Value(200)}});
    JAGE_CHECK(pasted.ok && pasted.value.find("ids")->as_array().size() == 2 && count() == nodes + 2 && undone());
    JAGE_CHECK(run("duplicate", {{"nodes", ids}}).ok && count() == nodes + 2 && undone());
    const Value twice(Array{*source.value.find("node"), *product.value.find("node"), *source.value.find("node")});
    JAGE_CHECK(run("remove_nodes", {{"nodes", twice}}).ok && count() == nodes - 2 && undone());
    // a keyword of the same reference joins the graph's own only when it is of its kind
    const auto keyword = run("add_keyword", {{"kind", Value("enum")}, {"name", Value("Wet")}, {"reference", Value("_WET")}});
    const auto branch = run("add_node", {{"kind", Value("Keyword")}, {"settings", Value(Object{{"keyword", *keyword.value.find("keyword")}})}});
    JAGE_CHECK(keyword.ok && branch.ok);
    const auto wet = run("copy_nodes", {{"nodes", Value(Array{*branch.value.find("node")})}});
    JAGE_CHECK(wet.ok && run("paste", {{"fragment", *wet.value.find("fragment")}}).ok && run("undo").ok && run("undo").ok && run("undo").ok && bytes() == original);
    JAGE_CHECK(run("add_keyword", {{"kind", Value("boolean")}, {"name", Value("Wet")}, {"reference", Value("_WET")}}).ok);
    const auto other = run("paste", {{"fragment", *wet.value.find("fragment")}});
    JAGE_CHECK(!other.ok && other.error.find("_WET") != std::string::npos && run("undo").ok && bytes() == original);
    JAGE_CHECK(!run("move_nodes", {{"nodes", Value(Array{Value("none")})}, {"dx", Value(1)}, {"dy", Value(1)}}).ok && bytes() == original);

    const auto vfx = [&](const std::string& op, Object args = {}) {
        args.emplace_back("path", Value("vfx/check.vfxgraph.json"));
        return session.run("vfxgraph." + op, Value(std::move(args)));
    };
    JAGE_CHECK(vfx("new").ok && vfx("add_node", {{"kind", Value("Add")}, {"x", Value(333)}, {"y", Value(77)}}).ok);
    const auto placed = vfx("get").value.find("graph")->find("nodes")->as_array().size();
    JAGE_CHECK(placed == 1 && vfx("tidy").ok && vfx("undo").ok);
}
