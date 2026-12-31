// tools.* editor commands: the project's [Tool] methods in the Tools menu, run without a world (manual chapters 14 and 22, "Tools").
#include <memory>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kMenuBuild = "tools.menu";

// the project the tool reaches: bound as play mode binds it; while the game plays its binding stays and tools.run refuses
void bind(Session& s) {
    if (s.playing()) return;
    scripting::bindings::set_host(true, false);
    scripting::bindings::bind_project_root(s.project()->resolved_root());
    if (s.in_window() && s.assets() != nullptr && scripting::bindings::bound_assets() == s.assets()) s.bind_script_assets();
}

Value listing(const scripting::ToolResult& r) {
    Array tools, problems;
    for (const scripting::ToolInfo& t : r.tools) {
        Object o;
        o.emplace_back("name", Value(t.name));
        o.emplace_back("method", Value(t.method));
        o.emplace_back("assembly", Value(t.assembly));
        o.emplace_back("description", Value(t.description));
        o.emplace_back("arguments", Value(t.arguments));
        tools.emplace_back(std::move(o));
    }
    for (const std::string& p : r.problems) problems.emplace_back(p);
    Object o;
    o.emplace_back("tools", Value(std::move(tools)));
    o.emplace_back("problems", Value(std::move(problems)));
    return Value(std::move(o));
}

CommandResult list_in(Session& s, const std::string& assembly) {
    scripting::ToolRequest request;
    request.project = s.project_folder();
    request.assembly = assembly;
    request.capture = true;
    bind(s);
    scripting::ToolResult r;
    std::string error;
    if (!scripting::run_tools(request, r, error)) {
        s.project_tools.clear();
        s.project_tools_error = error;
        s.touch("tools");
        return CommandResult::fail(error);
    }
    for (const std::string& p : r.problems) s.log(core::Severity::Warning, "tool", p);
    s.project_tools = r.tools;
    s.project_tools_error.clear();
    s.touch("tools");
    return CommandResult::success(listing(r));
}

CommandResult list(Session& s, const CommandArgs& a) { return list_in(s, a.str("assembly")); }

CommandResult tool_list(Session& s, const CommandArgs& a) { return list(s, a); }

// the listing of a build that ended, unless the project changed while it ran
void finish_menu_build(Session& s, const std::string& project, bool built, const std::string& assembly, const std::string& error) {
    if (s.project_folder() != project) return;
    if (!built) {
        s.project_tools.clear();
        s.project_tools_error = error;
        s.touch("tools");
        s.log(core::Severity::Error, "tool", error);
    } else if (assembly.empty()) {
        // a project whose code names its assemblies, or one without C#, has no tools
        s.project_tools.clear();
        s.project_tools_error.clear();
        s.touch("tools");
    } else if (const CommandResult r = list_in(s, assembly); !r.ok) {
        s.log(core::Severity::Error, "tool", r.error);
    }
}

// the Tools menu opened on the list found again; its rows hold the build's progress and the error when none was found
CommandResult tool_menu(Session& s, const CommandArgs& a) {
    const std::string assembly = a.str("assembly");
    s.window_request = "menu:Tools";
    if (!s.frame_loop || !assembly.empty() || !s.has_project()) return list(s, a);
    std::string error;
    if (!start_tool_listing(s, error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("building", Value(true));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult tool_run(Session& s, const CommandArgs& a) {
    scripting::ToolRequest request;
    request.project = s.project_folder();
    request.assembly = a.str("assembly");
    request.name = a.str("name");
    request.capture = true;
    if (request.name.empty()) return CommandResult::fail("tools.run needs name (a [Tool] name or Namespace.Type.Method; tools.list names them)");
    if (s.playing())
        return CommandResult::fail("tools.run refuses while the editor is in play mode: a tool runs without a world, and the play world belongs to the playing game; stop play mode (play.stop) first");
    if (const Value* args = a.get("args"); args != nullptr && !args->is_null()) {
        if (args->type() != core::json::Type::Array) return CommandResult::fail("tools.run: args is an array of strings");
        for (const Value& v : args->as_array()) {
            if (v.type() != core::json::Type::String) return CommandResult::fail("tools.run: args is an array of strings");
            request.args.push_back(v.as_string());
        }
    }
    bind(s);
    scripting::ToolResult r;
    std::string error;
    if (!scripting::run_tools(request, r, error)) return CommandResult::fail(error);
    if (!r.output.empty()) s.log(core::Severity::Info, "tool", r.output);
    Object o;
    o.emplace_back("name", Value(request.name));
    o.emplace_back("exit_code", Value(static_cast<std::int64_t>(r.exit_code)));
    o.emplace_back("output", Value(r.output));
    if (!r.error.empty()) o.emplace_back("error", Value(r.error));
    if (r.exit_code == 0 && !r.bank.empty()) {
        Value params;
        core::json::ParseError issue;
        if (!core::json::parse(r.bank,params,issue)) return CommandResult::fail("invalid water.bank request");
        auto bank = s.run("water.bank",params);
        if (!bank.ok || bank.later) return bank;
        o.emplace_back("bank",std::move(bank.value));
    }
    if (r.exit_code == 0) return CommandResult::success(Value(std::move(o)));
    s.log(core::Severity::Error, "tool", r.error.empty() ? request.name + " ended with exit code " + std::to_string(r.exit_code) : r.error);
    CommandResult failed = CommandResult::fail(r.error.empty() ? "the tool '" + request.name + "' ended with exit code " + std::to_string(r.exit_code) : r.error);
    failed.value = Value(std::move(o));
    return failed;
}

constexpr CommandParam kList[] = {{"assembly", "string", "a compiled game assembly instead of the project's code (source/)", false}};
constexpr CommandParam kRun[] = {
    {"name", "string", "the tool's [Tool] name (\"My Game/Export voice list\") or its method as Namespace.Type.Method", true},
    {"args", "array", "strings the tool's string[] parameter receives", false},
    {"assembly", "string", "a compiled game assembly instead of the project's code (source/)", false},
};

}  // namespace

bool start_tool_listing(Session& s, std::string& error) {
    if (!s.has_project()) { error = "no project is open"; return false; }
    if (s.background_running(kMenuBuild)) return true;
    struct Outcome { bool built = false; std::string assembly, error; };
    auto outcome = std::make_shared<Outcome>();
    const std::string project = s.project_folder();
    return s.start_background(
        kMenuBuild, "Building the project's C#",
        [outcome, project] { outcome->built = scripting::project_code_assembly(project, outcome->assembly, outcome->error); },
        [outcome, project](Session& session) { finish_menu_build(session, project, outcome->built, outcome->assembly, outcome->error); }, error);
}

void link_tool_editor_commands() noexcept {}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("tools.list", "List Tools", "Tools", "", "compiles the project's C# and lists the [Tool] methods of the game and its packages, with the methods that cannot run", jage::editor::kList, &jage::editor::tool_list, true, false, false, Runs);
JAGE_EDITOR_COMMAND("tools.menu", "Tools Menu", "Tools", "", "finds the project's [Tool] methods again and opens the menu bar's Tools menu on them; an open editor builds in the background and returns building: true at once", jage::editor::kList, &jage::editor::tool_menu, true, false, false, Runs);
JAGE_EDITOR_COMMAND("tools.run", "Run Tool", "Tools", "", "runs a [Tool] method of the game or a package without a world; returns its exit code and console output (jage tool run)", jage::editor::kRun, &jage::editor::tool_run, true, false, false, Runs);
