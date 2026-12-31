// A command refuses a parameter it does not declare, on every way in (manual 14, "Parameters a command does not declare").
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

const char* const kRenderTakes = "viewport.render takes no parameter path; it takes width, height, frames, out";

int warnings(const ed::Session& s, std::string_view text) {
    int n = 0;
    for (const ed::ConsoleEntry& e : s.console()) if (e.severity == jage::core::Severity::Warning && e.message.find(text) != std::string::npos) n += e.count;
    return n;
}

}  // namespace

// Without a project: a refusal that named the missing project would come from behind the check.
JAGE_TEST(commands, every_command_refuses_a_parameter_it_does_not_declare_before_it_runs) {
    ed::Session s;
    s.autosave_enabled = false;
    const j::Value unknown(j::Object{{"no_such_parameter", j::Value(1.0)}});
    std::size_t walked = 0, wrong = 0;
    const auto walk = [&](const std::string& name) {
        const ed::CommandResult r = s.run(name, unknown);
        ++walked;
        if (!r.ok && r.refused && r.error.starts_with(name + " takes no parameter no_such_parameter")) return;
        ++wrong;
        std::printf("    %s: %s\n", name.c_str(), r.ok ? "ran" : r.error.c_str());
    };
    for (const ed::EditorCommand& c : ed::editor_commands()) walk(std::string(c.name));
    for (const jage::core::Command& c : jage::core::commands()) walk("cli." + std::string(c.name));
    JAGE_CHECK(walked > 600 && wrong == 0);
    JAGE_CHECK(!s.has_project() && s.active() == nullptr);
    // the nearest declared name, and each of them
    const std::string nearest = s.run("viewport.render", j::Value(j::Object{{"widht", j::Value(64.0)}})).error;
    JAGE_CHECK(nearest == "viewport.render takes no parameter widht (did you mean width?); it takes width, height, frames, out");
    JAGE_CHECK(warnings(s, nearest) == 1);
}

JAGE_TEST(commands, viewport_render_with_path_is_refused_through_edit_run_and_mcp_and_names_out) {
    const jage::test::TempDir dir("params-render", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "demo", error));
    const std::string png = dir.child("a.png");
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "viewport.render", "--project", dir.path(), "--scene", "main", "path=a.png"}, res, 1));
    JAGE_CHECK(res.stdout_text.find(kRenderTakes) != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "viewport.render", "--project", dir.path(), "--out", png}, res, 2));
    JAGE_CHECK(res.stdout_text.find("--out is no key=value pair") != std::string::npos);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"edit", "viewport.render", "--project", dir.path(), "--scene=main"}, res, 2));
    JAGE_CHECK(res.stdout_text.find("--scene=main is no key=value pair: write --scene main") != std::string::npos);
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error));
    ed::McpServer server(s);
    const std::string answer = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"viewport.render","arguments":{"path":"a.png"}}})");
    JAGE_CHECK(answer.find("\"isError\":true") != std::string::npos && answer.find(kRenderTakes) != std::string::npos);
    JAGE_CHECK(warnings(s, kRenderTakes) == 1);
    const std::string tool = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"cli.version","arguments":{"arg":"--json"}}})");
    JAGE_CHECK(tool.find("cli.version takes no parameter arg (did you mean args?)") != std::string::npos);
    if (jage::test::require_native_backend("jage editor --run")) {
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, std::vector<std::string_view>{"editor", dir.path(), "--headless", "--run", "viewport.render", R"({"path":"a.png"})"}, res, 1));
        JAGE_CHECK(res.stdout_text.find(std::string("--run viewport.render: ") + kRenderTakes) != std::string::npos);
    }
    JAGE_CHECK(!p::exists(png));
}

// The engine that wrote the log ignored the name, so the replay of the entry leaves it out and says so.
JAGE_TEST(commands, a_replayed_entry_runs_without_a_parameter_its_command_does_not_declare) {
    const jage::test::TempDir dir("params-replay", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "demo", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    const std::string log = dir.child("old.log");
    JAGE_CHECK(p::write_text(log, "{\"command\":\"entity.create\",\"params\":{\"name\":\"Old\",\"colour\":\"red\"}}\n"));
    std::size_t applied = 0;
    JAGE_CHECK(s.replay(log, applied, error) && applied == 1);
    const jage::scene::Entity* made = s.active()->doc->find(s.primary());
    JAGE_CHECK(made != nullptr && made->name == "Old");
    JAGE_CHECK(warnings(s, "log entry 1: entity.create takes no parameter colour") == 1);
}
