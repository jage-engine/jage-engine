// Navigation in the editor (manual 47, "Editor"): every command one undo step through MCP and `jage edit`, the view, a link handle drag,
// a streamed world's bake as `jage nav bake` gives it and its settings on the world document only.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }

struct Ids { std::string floor, wall, agent, crate; };

std::string create(ed::Session& s, const char* name, const char* position, const char* collider) {
    const ed::CommandResult c = s.run("entity.create", parse(std::string(R"({"name": ")") + name + "\"}"));
    const std::string id = c.value.find("created") != nullptr ? c.value.find("created")->as_string() : std::string();
    JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + id + R"(", "type": "Transform", "value": {"position": )" + position + "}}")).ok);
    if (collider != nullptr) JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + id + R"(", "type": "Collider", "value": )" + collider + "}")).ok);
    return id;
}

// a 64 m floor with a wall across its middle (x 31 to 33, z 12 to 52), an agent and a round crate
Ids populate(ed::Session& s) {
    Ids ids;
    ids.floor = create(s, "Floor", "[32, -0.5, 32]", R"({"shape": "Box", "size": [64, 1, 64]})");
    ids.wall = create(s, "Wall", "[32, 1.5, 32]", R"({"shape": "Box", "size": [2, 3, 40]})");
    ids.agent = create(s, "Agent", "[8, 0, 8]", nullptr);
    ids.crate = create(s, "Crate", "[50, 1, 50]", R"({"shape": "Sphere", "size": [2, 2, 2]})");
    return ids;
}

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    Ids ids;
    explicit Open(const char* tag) : root_dir(std::string("navigation-") + tag, false), root(root_dir.path()) {
        std::string error;
        if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
        s.autosave_enabled = false;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", parse(R"({"name": "main"})"));
        ids = populate(s);
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
    j::Value link(const std::string& id) { return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at("NavLink"); }
};

double at(const j::Value& v, const char* key, std::size_t i) { return v.find(key) != nullptr ? v.find(key)->as_array()[i].as_double() : -1e9; }

}  // namespace

// Acceptance: settings, agents, obstacles, modifiers, volumes and links are one undo step each; a link end
// off the mesh is refused naming it; path, sample and ray answer on the kept bake with the document's links; the view draws the bake.
JAGE_TEST(navigation, every_edit_is_one_undo_step_and_queries_answer_on_the_kept_bake) {
    Open o("edits");
    const auto step = [&](const char* name, const std::string& json) {
        const std::uint64_t before = o.s.edit_count();
        const ed::CommandResult r = o.run(name, json);
        if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str());
        JAGE_CHECK(r.ok && o.s.edit_count() == before + 1);
        return r;
    };
    step("nav.profile.set", R"({"radius": 0.5})");
    step("nav.area.set", R"({"area": 5, "name": "mud", "cost": 3})");
    const ed::CommandResult bake = o.run("nav.bake", "{}");
    // four tiles of the floor, each with a second layer for its part of the wall's top
    JAGE_CHECK(bake.ok && bake.value.find("tiles")->as_int() == 8 && bake.value.find("polygons")->as_int() > 8);
    const ed::CommandResult view = o.run("nav.view", R"({"profile": 0})");  // the kept bake switched it on
    std::printf("    bake: %s\n    view: %s\n", j::write(bake.value).c_str(), j::write(view.value).c_str());
    JAGE_CHECK(view.ok && view.value.find("mesh")->as_string() == "kept" && view.value.find("tiles")->as_int() == 8 && view.value.find("polygons")->as_int() == bake.value.find("polygons")->as_int());
    const auto current = [&] { const ed::CommandResult i = o.run("nav.info", "{}"); const j::Value* b = i.value.find("bake"); return b != nullptr && b->find("current") != nullptr && b->find("current")->as_bool(); };
    JAGE_CHECK(current());
    const ed::CommandResult agent = step("nav.agent.add", R"({"id": ")" + o.ids.agent + R"(", "speed": 5})");
    JAGE_CHECK(!current() && o.run("edit.undo", "{}").ok && current() && o.run("edit.redo", "{}").ok);
    JAGE_CHECK(!o.run("nav.agent.add", R"({"id": ")" + o.ids.agent + R"(", "profile": 3})").ok);
    const ed::CommandResult obstacle = step("nav.obstacle.add", R"({"id": ")" + o.ids.crate + R"("})");
    JAGE_CHECK(obstacle.value.find("fitted")->as_bool() && obstacle.value.find("obstacle")->find("shape")->as_string() == "Cylinder" && at(*obstacle.value.find("obstacle"), "size", 1) == 2);
    step("nav.modifier.add", R"({"id": ")" + o.ids.wall + R"(", "area": 5})");
    const ed::CommandResult volume = step("nav.volume.add", R"({"position": [10, 0, 10], "size": [4, 4, 4], "area": 5})");
    JAGE_CHECK(volume.value.find("created") != nullptr);
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult no_id = o.run("nav.link.add", R"({"start": [20, 0, 32], "end": [44, 0, 32], "stable": "12xy"})");
    JAGE_CHECK(!no_id.ok && no_id.error.find("stable: 12xy") != std::string::npos);
    const ed::CommandResult off = o.run("nav.link.add", R"({"start": [20, 0, 32], "end": [44, 30, 32]})");
    std::printf("    off the mesh: %s\n", off.error.c_str());
    JAGE_CHECK(!off.ok && off.error.find("end: no polygon of profile 0") != std::string::npos && o.s.edit_count() == edits);
    const ed::CommandResult link = step("nav.link.add", R"({"start": [20, 0, 32], "end": [44, 0, 32], "cost": 1, "bidirectional": false})");
    JAGE_CHECK(link.value.find("start_polygon")->type() == j::Type::String && link.value.find("end_polygon")->type() == j::Type::String);
    const ed::CommandResult over = o.run("nav.path", R"({"from": [20, 0, 32], "to": [44, 0, 32]})"), back = o.run("nav.path", R"({"from": [44, 0, 32], "to": [20, 0, 32]})");
    std::printf("    over the link: %s\n    back: %zu corners, %.3f m\n", j::write(over.value).c_str(), back.value.find("corners")->as_array().size(), back.value.find("length")->as_double());
    JAGE_CHECK(over.ok && over.value.find("status")->as_string() == "complete" && over.value.find("links")->as_array().size() == 1);
    JAGE_CHECK(over.value.find("links")->as_array()[0].find("link")->as_string() == link.value.find("id")->as_string());
    JAGE_CHECK(back.ok && back.value.find("links")->as_array().empty() && back.value.find("length")->as_double() > 30);
    const ed::CommandResult sample = o.run("nav.sample", R"({"point": [20, 1, 32]})"), ray = o.run("nav.raycast", R"({"from": [20, 0, 20], "to": [44, 0, 20]})");
    JAGE_CHECK(sample.ok && sample.value.find("hit")->as_bool() && std::fabs(at(sample.value, "point", 1)) < 0.3);
    JAGE_CHECK(ray.ok && ray.value.find("hit")->as_bool() && at(ray.value, "point", 0) < 31);
    const ed::CommandResult info = o.run("nav.info", "{}");
    JAGE_CHECK(info.ok && info.value.find("settings")->as_bool() && info.value.find("links")->as_int() == 1 && info.value.find("agents")->as_int() == 1 && info.value.find("bake")->find("tiles")->as_int() == 8);
    // one undo takes the link's entity back; the agent's speed was written
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.s.active()->doc->find(jage::scene::LocalId::parse(link.value.find("id")->as_string())) == nullptr);
    JAGE_CHECK(agent.value.find("agent")->find("speed")->as_double() == 5);
    JAGE_CHECK(!o.run("nav.view", R"({"show": false})").value.find("show")->as_bool());
    // the same scene name in a project opened again: no bake of the one before
    std::string error;
    JAGE_CHECK(o.s.open_project(o.root, error) && o.run("scene.open", R"({"name": "main"})").ok);
    const ed::CommandResult reopened = o.run("nav.info", "{}");
    JAGE_CHECK(reopened.ok && reopened.value.find("bake")->is_null());
}

// Acceptance (row editor, a link handle drag included): a drag of a selected link's end in the viewport ends in one nav.link.set, one undo
// step; a drag to where no polygon lies within the snap box is refused naming the reason and changes nothing.
JAGE_TEST(navigation, a_link_handle_drag_is_one_undo_step_and_an_end_off_the_mesh_is_refused) {
    Open o("drag");
    JAGE_CHECK(o.run("nav.bake", "{}").ok);
    const ed::CommandResult link = o.run("nav.link.add", R"({"start": [20, 0, 32], "end": [44, 0, 32]})");
    JAGE_CHECK(link.ok);
    if (!link.ok) return;
    const std::string id = link.value.find("id")->as_string();
    JAGE_CHECK(o.run("selection.set", R"({"ids": [")" + id + R"("]})").ok);
    JAGE_CHECK(o.run("view.camera", R"({"x": 32, "y": 40, "z": 80, "yaw": 0, "pitch": -0.6, "fov": 60})").ok);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("viewport");
    jage::ui::Document doc;
    panel->build(o.s, doc.root());
    jage::ui::Element* canvas = doc.root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr && canvas->on_pointer);
    if (canvas == nullptr || !canvas->on_pointer) return;
    canvas->set_inline_style("width: 800px; height: 600px; flex-shrink: 0");
    doc.set_size(800, 700);
    (void)doc.update();
    const jage::ui::Rect r = canvas->box().world;
    JAGE_CHECK(r.width == 800 && r.height == 600);
    const auto screen = [&](float x, float y, float z, float& sx, float& sy) { const float w[3] = {x, y, z}; float d = 0; JAGE_CHECK(ed::world_to_view(o.s.camera, r.width, r.height, w, sx, sy, d)); sx += r.x; sy += r.y; };
    const auto drag = [&](float tx, float tz) {
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        screen(20, 0, 32, x0, y0);
        screen(tx, 0, tz, x1, y1);
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", x0, y0, 1});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", (x0 + x1) / 2, (y0 + y1) / 2, 1});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", x1, y1, 1});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", x1, y1, 1});
    };
    const std::uint64_t edits = o.s.edit_count();
    drag(24, 40);
    const j::Value moved = o.link(id);
    std::printf("    dragged start: %.4f %.4f %.4f, %llu edits\n", at(moved, "start", 0), at(moved, "start", 1), at(moved, "start", 2), static_cast<unsigned long long>(o.s.edit_count() - edits));
    JAGE_CHECK(o.s.edit_count() == edits + 1 && std::fabs(at(moved, "start", 0) - 24) < 0.05 && std::fabs(at(moved, "start", 2) - 40) < 0.05 && std::fabs(at(moved, "start", 1)) < 1e-4);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && std::fabs(at(o.link(id), "start", 0) - 20) < 1e-5);
    // past the floor's edge: no polygon within the snap box
    o.s.clear_console();
    drag(70, 40);
    bool named = false;
    for (const ed::ConsoleEntry& c : o.s.console()) named = named || c.message.find("start: no polygon of profile 0") != std::string::npos;
    JAGE_CHECK(named && o.s.edit_count() == edits + 2 && std::fabs(at(o.link(id), "start", 0) - 20) < 1e-5);
}

// Acceptance (D26 section 6): every navigation command is an MCP tool and a `jage edit` command with the same answer, each edit one undo step.
JAGE_TEST(navigation, every_command_is_an_mcp_tool_and_a_cli_command) {
    Open o("mcp");
    std::string cli_root;
    jage::test::TempDir cli_dir("navigation-cli", false);
    {
        cli_root = cli_dir.path();
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(cli_root, "demo", error));
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(cli_root, error) && s.run("scene.open", parse(R"({"name": "main"})")).ok);
        const Ids ids = populate(s);
        JAGE_CHECK(ids.agent == o.ids.agent && ids.crate == o.ids.crate && s.run("scene.save", parse("{}")).ok);
    }
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    const std::vector<std::pair<const char*, std::string>> calls = {
        {"nav.profile.set", R"({"radius": 0.5})"},
        {"nav.area.set", R"({"area": 5, "name": "mud", "cost": 3})"},
        {"nav.agent.add", R"({"id": ")" + o.ids.agent + R"(", "speed": 5})"},
        {"nav.obstacle.add", R"({"id": ")" + o.ids.crate + R"("})"},
        {"nav.modifier.add", R"({"id": ")" + o.ids.wall + R"(", "area": 5})"},
        {"nav.volume.add", R"({"position": [10, 0, 10], "area": 5, "stable": "00000000000000b1"})"},
        {"nav.bake", R"({})"},
        {"nav.link.add", R"({"start": [20, 0, 32], "end": [44, 0, 32], "cost": 1, "bidirectional": false, "stable": "00000000000000b2"})"},
        {"nav.link.set", ""},
        {"nav.path", R"({"from": [20, 0, 32], "to": [44, 0, 32]})"},
        {"nav.sample", R"({"point": [20, 1, 32]})"},
        {"nav.raycast", R"({"from": [20, 0, 20], "to": [44, 0, 20]})"},
        {"nav.view", R"({"show": true})"},
        {"nav.info", R"({})"},
    };
    const std::vector<std::string> edits = {"nav.profile.set", "nav.area.set", "nav.agent.add", "nav.obstacle.add", "nav.modifier.add", "nav.volume.add", "nav.link.add", "nav.link.set"};
    std::string link_id;
    int rpc = 10;
    for (auto [name, json] : calls) {
        JAGE_CHECK(tools.find(std::string("\"name\":\"") + name + "\"") != std::string::npos);
        if (std::string(name) == "nav.link.set") json = R"({"id": ")" + link_id + R"(", "end": [44, 0, 28]})";
        const std::uint64_t before = o.s.edit_count();
        const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(rpc++) + R"(,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + json + "}}");
        const j::Value rv = parse(reply);
        const j::Value* content = rv.find("result") != nullptr ? rv.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content == nullptr) { std::printf("    %s: %s\n", name, reply.c_str()); continue; }
        const bool edit = std::find(edits.begin(), edits.end(), name) != edits.end();
        JAGE_CHECK(o.s.edit_count() == before + (edit ? 1u : 0u));
        j::Value mcp = parse(content->as_array()[0].find("text")->as_string());
        if (std::string(name) == "nav.link.add") link_id = mcp.find("id")->as_string();
        std::vector<std::string> args = {"edit", name, "--project", cli_root, "--scene", "main"};
        const j::Value params = parse(json);
        for (const auto& [k, v] : params.as_object()) {
            std::string text = v.type() == j::Type::String ? v.as_string() : j::write(v);
            std::erase_if(text, [](char ch) { return ch == '\n' || ch == ' '; });
            args.push_back(k + "=" + text);
        }
        std::vector<std::string_view> views(args.begin(), args.end());
        p::ProcessResult res;
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, views, res));
        j::Value cli = parse(res.stdout_text);
        // the session keeps its bake where each process bakes again: timings, the kept bake and what the view draws of it differ
        for (j::Value* v : {&cli, &mcp}) {
            for (const char* k : {"edits", "mesh", "seconds", "bake"}) v->erase(k);
            if (std::string(name) == "nav.view")
                for (const char* k : {"tiles", "polygons", "open_edges", "links", "ends_off_mesh", "obstacles"}) v->erase(k);
        }
        JAGE_CHECK(j::write(cli) == j::write(mcp));
        if (j::write(cli) != j::write(mcp)) std::printf("    %s\n      cli %s\n      mcp %s\n", name, j::write(cli).c_str(), j::write(mcp).c_str());
    }
}

// Acceptance (section 4, N3): an edited streamed world bakes through the section baker as `jage nav bake` does, chunk by chunk, and its
// settings are edited on the world document only.
JAGE_TEST(navigation, a_world_bakes_as_jage_nav_bake_and_its_settings_stay_on_the_world_document) {
    jage::test::TempDir dir("navigation-world", false);
    const std::string root = dir.path();
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 3;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{4, 8, 8, 8, 40};
    spec.colliders = jage::scene::Distribution{2, 4, 4, 4, 20};
    spec.terrain = 9;
    jage::scene::WorldReport report;
    std::string error;
    const bool made = jage::scene::generate_synthetic_world(root, spec, report, error);
    if (!made) std::printf("    world: %s\n", error.c_str());
    JAGE_CHECK(made);
    if (!made) return;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("world", error) != nullptr);
    s.begin_world_editing("world");
    const ed::CommandResult none = s.run("nav.bake", parse("{}"));
    JAGE_CHECK(!none.ok && none.error.find("has no NavSettings singleton") != std::string::npos);
    JAGE_CHECK(s.run("nav.profile.set", parse(R"({"radius": 0.5})")).ok && s.run("scene.save", parse("{}")).ok);
    const ed::CommandResult bake = s.run("nav.bake", parse("{}"));
    JAGE_CHECK(bake.ok);
    const std::string_view args[] = {"nav", "bake", root, "world", "--json"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    j::Value cli = parse(res.stdout_text), mine = bake.value;
    std::printf("    editor %s\n    cli    %s\n", j::write(mine).c_str(), res.stdout_text.c_str());
    for (j::Value* v : {&cli, &mine}) {
        v->erase("seconds");
        v->erase("profiles");
        v->erase("unsaved");
        if (j::Value* units = v->find("units")) for (j::Value& u : units->as_array()) u.erase("seconds");
    }
    JAGE_CHECK(bake.ok && j::write(cli) == j::write(mine) && bake.value.find("tiles")->as_int() > 0);
    {
        // a window reads the world beside its frames, and a query without a mesh bakes one first
        struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } pool;
        ed::Session w;
        w.autosave_enabled = false;
        w.frame_loop = w.watch_in_background = w.open_world_in_background = true;
        JAGE_CHECK(w.open_project(root, error) && w.open_scene("world", error) != nullptr);
        w.begin_world_editing("world");
        const jage::test::HangDeadline deadline(300);
        const auto answered = [&](std::string_view command, const char* params) {
            ed::CommandResult r = w.run(command, parse(params));
            const bool beside = r.later != nullptr;
            for (bool over = !beside; !over && deadline.open();) {
                w.tick(1.0f / 60.0f);
                const auto later = r.later;
                if (ed::CommandResult out; later(w, out)) { r = std::move(out); over = true; }
                p::sleep_ns(1'000'000);
            }
            if (!r.ok) std::printf("    %.*s: %s\n", static_cast<int>(command.size()), command.data(), r.error.c_str());
            return std::pair(std::move(r), beside);
        };
        const char* const at = R"({"point": [32, 1, 32]})";
        const auto [first, asked] = answered("nav.sample", at);
        JAGE_CHECK(asked && first.ok && first.value.find("mesh")->as_string() == "baked");
        const auto [second, again] = answered("nav.sample", at);
        JAGE_CHECK(!again && second.ok && second.value.find("mesh")->as_string() == "kept");
        auto [whole, beside] = answered("nav.bake", "{}");
        for (const char* key : {"seconds", "profiles", "unsaved"}) whole.value.erase(key);
        if (j::Value* units = whole.value.find("units")) for (j::Value& u : units->as_array()) u.erase("seconds");
        JAGE_CHECK(beside && whole.ok && j::write(whole.value) == j::write(mine));
        w.shutdown();
    }
    // a chunk of the world holds no settings
    JAGE_CHECK(s.load_scene("world/000_000", false, error) != nullptr);
    s.set_active("world/000_000");
    const ed::CommandResult chunk = s.run("nav.profile.set", parse(R"({"radius": 0.6})"));
    JAGE_CHECK(!chunk.ok && chunk.error.find("world document only") != std::string::npos);
    JAGE_CHECK(s.run("nav.info", parse("{}")).value.find("world")->as_bool());
}
