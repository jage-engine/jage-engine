// `jage input-overrides` and MCP tool `cli.input-overrides` (manual 22, "Overrides").
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"

namespace jage::scripting {
namespace {

int fail_overrides(const std::string& message) {
    core::emit(core::Severity::Error, "scripting", "input-overrides: " + message);
    return 1;
}

void append_arg(std::string& buf, std::string_view key, std::string_view value) {
    buf += '\0';
    buf += key;
    buf += '\0';
    buf += value;
}

void append_flag(std::string& buf, std::string_view key) {
    buf += '\0';
    buf += key;
}

int cmd_input_overrides(std::span<const std::string_view> args) {
    if (args.empty()) return fail_overrides("expected subcommand get, set, reset or apply");
    const std::string_view sub = args[0];
    if (sub != "get" && sub != "set" && sub != "reset" && sub != "apply")
        return fail_overrides("unknown subcommand " + std::string(sub));

    std::string project, assembly, file, map, action, index, path, part, scale, invert, deadzone, policy, in_file;
    bool has_path = false, has_all = false, has_prune = false, has_json = false;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        auto take = [&](std::string& dst, std::string_view flag_name) -> bool {
            if (i + 1 >= args.size()) {
                (void)fail_overrides(std::string(flag_name) + " requires a value");
                return false;
            }
            dst = std::string(args[++i]);
            return true;
        };
        if (a == "--project") { if (!take(project, a)) return 1; }
        else if (a == "--assembly") { if (!take(assembly, a)) return 1; }
        else if (a == "--file") { if (!take(file, a)) return 1; }
        else if (a == "--map") { if (!take(map, a)) return 1; }
        else if (a == "--action") { if (!take(action, a)) return 1; }
        else if (a == "--index") { if (!take(index, a)) return 1; }
        else if (a == "--path") { if (!take(path, a)) return 1; has_path = true; }
        else if (a == "--part") { if (!take(part, a)) return 1; }
        else if (a == "--scale") { if (!take(scale, a)) return 1; }
        else if (a == "--invert") { if (!take(invert, a)) return 1; }
        else if (a == "--deadzone") { if (!take(deadzone, a)) return 1; }
        else if (a == "--policy") { if (!take(policy, a)) return 1; }
        else if (a == "--in") { if (!take(in_file, a)) return 1; }
        else if (a == "--all") has_all = true;
        else if (a == "--prune") has_prune = true;
        else if (a == "--json") has_json = true;
        else if (!a.starts_with("--") && project.empty()) project = std::string(a);
        else return fail_overrides("unknown argument " + std::string(a));
    }

    if (assembly.empty() && project.empty())
        return fail_overrides("a project directory or --assembly <file> is required");
    if (!project.empty() && !platform::is_directory(project))
        return fail_overrides("--project: no folder " + project);

    std::string error;
    if (assembly.empty()) {
        if (!project_code_assembly(project, assembly, error)) return fail_overrides(error);
        if (assembly.empty()) return fail_overrides("project has no C# assembly: " + project);
    }
    if (!platform::exists(assembly)) return fail_overrides("--assembly: no file " + assembly);
    if (!clr_start(default_gc_profile(), error)) return fail_overrides(error);

    const bool bound_project = !project.empty();
    if (bound_project && !bind_project(project))
        return fail_overrides("--project: this build has no engine services to bind a project");
    struct ProjectGuard {
        bool bound;
        ~ProjectGuard() { if (bound) (void)bind_project({}); }
    } project_guard{bound_project};

    const bool started_jobs = !jobs::started();
    if (started_jobs) jobs::start(0);
    struct JobsGuard {
        bool started;
        ~JobsGuard() { if (started) jobs::stop(); }
    } jobs_guard{started_jobs};

    std::string argument(sub);
    if (!file.empty()) append_arg(argument, "--file", file);
    if (!map.empty()) append_arg(argument, "--map", map);
    if (!action.empty()) append_arg(argument, "--action", action);
    if (!index.empty()) append_arg(argument, "--index", index);
    if (has_path) append_arg(argument, "--path", path);
    if (!part.empty()) append_arg(argument, "--part", part);
    if (!scale.empty()) append_arg(argument, "--scale", scale);
    if (!invert.empty()) append_arg(argument, "--invert", invert);
    if (!deadzone.empty()) append_arg(argument, "--deadzone", deadzone);
    if (!policy.empty()) append_arg(argument, "--policy", policy);
    if (!in_file.empty()) append_arg(argument, "--in", in_file);
    if (has_all) append_flag(argument, "--all");
    if (has_prune) append_flag(argument, "--prune");
    if (has_json) append_flag(argument, "--json");

    ecs::World world;
    sim::Simulation sim(world, 60);
    ScriptHost host(world, sim);
    if (!host.load_assembly(assembly, error)) return fail_overrides(error);

    std::int32_t result = 1;
    const bool called = clr_call(clr_status().runtime_assembly, "Jage.Input.InputOverridesCommand, Jage.Runtime", "Run", argument, result, error);
    return called ? static_cast<int>(result) : fail_overrides(error);
}

}  // namespace
}  // namespace jage::scripting

JAGE_COMMAND("input-overrides", "scripting", "inspect, edit, reset and apply jage-input-overrides v1 documents through the game's action maps",
             "get (<project> | --project <dir> | --assembly <file> [--project <dir>]) [--file <overrides.json>] [--json] | "
             "set (<project> | --project <dir> | --assembly <file> [--project <dir>]) --file <overrides.json> --map <map> --action <action> --index <n> [--path <control>] [--part negative|positive] [--scale <float>] [--invert true|false] [--deadzone <float>] [--policy report|refuse|swap|unbind] [--prune] [--json] | "
             "reset (<project> | --project <dir> | --assembly <file> [--project <dir>]) --file <overrides.json> (--map <map> --action <action> [--index <n>] | --all) [--prune] [--json] | "
             "apply (<project> | --project <dir> | --assembly <file> [--project <dir>]) --file <overrides.json> --in <input.json | -> [--prune] [--json]",
             &jage::scripting::cmd_input_overrides, Runs,
             {.values = "map action index path part scale invert deadzone policy", .paths = "project assembly file in", .flags = "json prune all"});
