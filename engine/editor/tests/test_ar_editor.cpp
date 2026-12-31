// AR route stations in the editor (manual 40, "Track and stations"): one test per editor acceptance line.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/ar/ride.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

jage::test::TempDir project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    const std::string& root = root_dir.path();
    std::string error;
    if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
    // the marker map beside the scene: four markers in two stations, 15 and 35 m along -z
    JAGE_CHECK(p::write_text(p::join(root, "route.markermap.json"), jage::ar::marker_list_json(jage::ar::route_markers(4, 20, 15))));
    return root_dir;
}
j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }
std::string field(const j::Value& v, const char* key) { const j::Value* f = v.find(key); return f == nullptr ? std::string() : f->type() == j::Type::String ? f->as_string() : j::write(*f); }

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    explicit Open(const char* tag) : root_dir(project(tag)), root(root_dir.path()) {
        s.autosave_enabled = false;
        std::string error;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", parse(R"({"name": "main"})"));
    }
    ed::CommandResult run(const char* name, const std::string& json) {
        ed::CommandResult r = s.run(name, parse(json));
        if (!r.ok) std::printf("    %s: %s\n", name, r.error.c_str());
        return r;
    }
    double value(const std::string& id, const char* type, const char* key) {
        const jage::scene::Entity* e = s.active()->doc->find(jage::scene::LocalId::parse(id));
        const j::Value* v = e != nullptr && e->components.contains(type) ? e->components.at(type).find(key) : nullptr;
        return v != nullptr && v->is_number() ? v->as_double() : -1e300;
    }
    std::string component_text(const std::string& id, const char* type) {
        const jage::scene::Entity* e = s.active()->doc->find(jage::scene::LocalId::parse(id));
        return e != nullptr && e->components.contains(type) ? j::write(e->components.at(type)) : std::string("-");
    }
};

// A route with a 100 m track along -z at 1.2 m and the map.
std::string route(Open& o) {
    const ed::CommandResult r = o.run("entity.create", R"({"name": "Route"})");
    const std::string id = field(r.value, "created");
    const ed::CommandResult t = o.run("spline.add", R"({"name": "Track", "parent": ")" + id + R"(", "points": [[0, 1.2, 0], [0, 1.2, -50], [0, 1.2, -100]]})");
    const std::string track = field(t.value, "created");
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + id + R"(", "type": "ArRoute", "value": {"map": "route.markermap.json", "track": ")" + track + R"("}})").ok);
    return id;
}

}  // namespace

// Acceptance: stations are added, moved and removed as single undoable edits on the route's track, the gizmo list places
// them on it and lists the map's markers, and bad input is refused by name.
JAGE_TEST(ar, stations_are_single_undoable_edits_on_the_track_and_the_gizmo_list_places_them) {
    Open o("undo");
    const std::string r = route(o);
    const ed::CommandResult a = o.run("ar.station.add", R"({"start": 20, "length": 4, "name": "Deer"})");
    JAGE_CHECK(a.ok);
    const std::string st = field(a.value, "created");
    const std::string added = o.component_text(st, "RouteStation");
    JAGE_CHECK(o.value(st, "RouteStation", "start") == 20 && o.value(st, "RouteStation", "length") == 4);
    JAGE_CHECK(o.run("ar.station.move", R"({"id": ")" + st + R"(", "by": 5})").ok && o.value(st, "RouteStation", "start") == 25);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(st, "RouteStation") == added);
    const ed::CommandResult list = o.run("ar.stations", "{}");
    JAGE_CHECK(list.ok);
    const j::Value* stations = list.value.find("stations");
    JAGE_CHECK(stations != nullptr && stations->as_array().size() == 1);
    if (stations != nullptr && stations->as_array().size() == 1) {
        const j::Value* at = stations->as_array()[0].find("at");
        JAGE_CHECK(at != nullptr && std::fabs(at->as_array()[2].as_double() + 20) < 0.01 && std::fabs(at->as_array()[1].as_double() - 1.2) < 0.01);
    }
    const j::Value* markers = list.value.find("markers");
    JAGE_CHECK(markers != nullptr && markers->as_array().size() == 4 && list.value.find("map_error") == nullptr);
    JAGE_CHECK(field(list.value, "route") == r && list.value.find("track") != nullptr && std::fabs(list.value.find("track")->find("length")->as_double() - 100) < 0.01);
    JAGE_CHECK(o.run("ar.station.remove", R"({"id": ")" + st + R"("})").ok && o.component_text(st, "RouteStation") == "-");
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.component_text(st, "RouteStation") == added);
    // refused by name
    JAGE_CHECK(!o.s.run("ar.station.add", parse(R"({"start": 140})")).ok);
    JAGE_CHECK(!o.s.run("ar.station.add", parse(R"({})")).ok);
    JAGE_CHECK(!o.s.run("ar.station.move", parse(R"({"id": ")" + r + R"(", "by": 1})")).ok);
    JAGE_CHECK(!o.s.run("ar.station.add", parse(R"({"start": 5, "target": "zzzzzz"})")).ok);
}

// Acceptance (D26 section 6): every station command is an MCP tool and a `jage edit` command with the same answer.
JAGE_TEST(ar, every_station_command_is_an_mcp_tool_and_a_cli_command) {
    Open o("mcp");
    Open c("cli");
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* n : {"ar.station.add", "ar.station.move", "ar.station.remove", "ar.stations"}) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    const std::vector<std::pair<const char*, std::string>> setup = {
        {"entity.create", R"({"name": "Route", "id": "aaaaab", "stable": "00000000000000a1"})"},
        {"spline.add", R"({"name": "Track", "parent": "aaaaab", "id": "aaaaac", "stable": "00000000000000a2", "points": [[0, 1.2, 0], [0, 1.2, -50], [0, 1.2, -100]]})"},
        {"component.add", R"({"id": "aaaaab", "type": "ArRoute", "value": {"map": "route.markermap.json", "track": "aaaaac"}})"},
        {"ar.station.add", R"({"start": 20, "length": 4, "id": "aaaaad", "stable": "00000000000000a3", "trigger": "Wave"})"},
        {"ar.station.move", R"({"id": "aaaaad", "start": 30})"},
        {"ar.stations", R"({})"},
        {"ar.station.remove", R"({"id": "aaaaad"})"},
    };
    int id = 10;
    for (const auto& [name, json] : setup) {
        std::vector<std::string> args = {"edit", name, "--project", c.root, "--scene", "main"};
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
        const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":)" + std::to_string(id++) + R"(,"method":"tools/call","params":{"name":")" + name + R"(","arguments":)" + json + "}}");
        const j::Value rv = parse(reply);
        const j::Value* content = rv.find("result") != nullptr ? rv.find("result")->find("content") : nullptr;
        JAGE_CHECK(content != nullptr && reply.find("\"isError\":false") != std::string::npos);
        if (content == nullptr) { std::printf("    %s: %s\n      cli %s\n", name, reply.c_str(), res.stdout_text.c_str()); continue; }
        j::Value mcp = parse(content->as_array()[0].find("text")->as_string());
        for (j::Value* v : {&cli, &mcp}) v->erase("edits");
        JAGE_CHECK(j::write(cli) == j::write(mcp));
        if (j::write(cli) != j::write(mcp)) std::printf("    %s\n      cli %s\n      mcp %s\n", name, j::write(cli).c_str(), j::write(mcp).c_str());
    }
}
