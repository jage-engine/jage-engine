// `jage tool`: the [Tool] methods of a game and its packages, run without a world (manual chapter 22, "Tools").
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"

namespace jage::scripting {
namespace {

std::string_view option(std::span<const std::string_view> args, std::string_view name) {
    for (std::size_t i = 0; i + 1 < args.size() && args[i] != "--"; ++i)
        if (args[i] == name) return args[i + 1];
    return {};
}

int fail(const std::string& message) {
    core::emit(core::Severity::Error, "scripting", "tool: " + message);
    return 2;
}

constexpr std::string_view kUsage = "list [--project <dir>] [--assembly <file>] [--json] | run <name> [--project <dir>] [--assembly <file>] [-- <args>...]";

int cmd_tool(std::span<const std::string_view> args) {
    if (args.empty() || (args[0] != "list" && args[0] != "run")) return fail(std::string(kUsage));
    const bool run = args[0] == "run";
    ToolRequest request;
    bool json = false;
    std::size_t i = 1;
    if (run) {
        if (args.size() < 2 || args[1].starts_with("--")) return fail("run <name>: the tool's name or Namespace.Type.Method");
        request.name = std::string(args[1]);
        i = 2;
    }
    for (; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--" && run) {
            for (++i; i < args.size(); ++i) request.args.emplace_back(args[i]);
            break;
        }
        if (a == "--json" && !run) json = true;
        else if ((a == "--project" || a == "--assembly") && i + 1 < args.size()) ++i;
        else return fail("unknown argument " + std::string(a) + " (" + std::string(kUsage) + ")");
    }
    const std::string_view project = option(args, "--project");
    request.assembly = std::string(option(args, "--assembly"));
    request.project = project.empty() ? platform::current_directory() : std::string(project);
    const bool has_project = platform::exists(platform::join(request.project, "project.json"));
    if (!has_project) {
        if (!project.empty() || request.assembly.empty()) return fail("no JAGE project (project.json) in " + request.project + " (--project <dir>)");
        request.project.clear();  // an assembly alone: no project is bound
    }
    if (has_project && !bind_project(request.project)) return fail("this build has no engine services to bind a project");
    const bool started = jobs::started();
    if (!started) {
        (void)apply_gc_environment(default_gc_profile());
        std::string diag_error;
        if (!prepare_clr_diagnostics(diag_error)) return fail(diag_error);
        jobs::start(0);
    }
    ToolResult result;
    std::string error;
    const bool ok = run_tools(request, result, error);
    if (!started) jobs::stop();
    if (!ok) return fail(error);
    if (!run) {
        for (const std::string& p : result.problems) core::emit(core::Severity::Warning, "scripting", "tool: " + p);
        if (json) {
            core::json::Array tools, problems;
            for (const ToolInfo& t : result.tools) {
                core::json::Object o;
                o.emplace_back("name", core::json::Value(t.name));
                o.emplace_back("method", core::json::Value(t.method));
                o.emplace_back("assembly", core::json::Value(t.assembly));
                o.emplace_back("description", core::json::Value(t.description));
                o.emplace_back("arguments", core::json::Value(t.arguments));
                tools.emplace_back(std::move(o));
            }
            for (const std::string& p : result.problems) problems.emplace_back(p);
            core::json::Object o;
            o.emplace_back("tools", core::json::Value(std::move(tools)));
            o.emplace_back("problems", core::json::Value(std::move(problems)));
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            for (const ToolInfo& t : result.tools)
                std::printf("%s\t%s (%s)%s%s\n", t.name.c_str(), t.method.c_str(), t.assembly.c_str(), t.description.empty() ? "" : "\t", t.description.c_str());
        }
        return result.exit_code;
    }
    if (!result.error.empty()) core::emit(core::Severity::Error, "scripting", "tool run: " + result.error);
    return result.exit_code;
}

}  // namespace
}  // namespace jage::scripting

JAGE_COMMAND("tool", "scripting", "list or run a game's and its packages' [Tool] methods headless, without a world, as the editor's Tools menu does",
             jage::scripting::kUsage, &jage::scripting::cmd_tool, Runs,
             {.paths = "project assembly", .flags = "json"});
