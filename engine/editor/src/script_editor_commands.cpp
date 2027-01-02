// script.* editor commands: units on the play world (manual chapter 22, "Editor and MCP").
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/session.hpp"
#include "jage/player/player.hpp"
#include "script_reload.hpp"
#include "editor_code.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string assembly_of(const Value& result) {
    const Value* path = result.find("assembly");
    return path != nullptr && path->type() == core::json::Type::String ? path->as_string() : std::string();
}

// What script.build's records say of a compile, as far as an answer repeats it.
scripting::CodeResult code_result(const Value& result) {
    scripting::CodeResult r;
    r.assembly = assembly_of(result);
    if (const auto* path = result.find("editor"); path && path->type() == core::json::Type::String) r.editor_assembly = path->as_string();
    if (const auto* why = result.find("editor_error"); why && why->type() == core::json::Type::String) r.editor_error = why->as_string();
    const Value* built = result.find("built");
    r.built = built != nullptr && built->type() == core::json::Type::Bool && built->as_bool();
    if (const Value* seconds = result.find("seconds"); seconds != nullptr && seconds->is_number()) r.seconds = seconds->as_double();
    return r;
}

// The compiler's lines, each a Console entry of its own; `as_play`: of the compile Play makes, whose next good one answers them.
void log_lines(Session& s, std::string_view text, bool as_play) {
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        if (const std::string_view line = text.substr(at, end - at); line.find_first_not_of(" \r") != std::string_view::npos) {
            if (as_play) s.log_compile_error("script", line);
            else s.log(core::Severity::Error, "script", line);
        }
        at = end + 1;
    }
}

const char* kind_name(scripting::UnitKind k) {
    switch (k) {
        case scripting::UnitKind::Module: return "cpp";
        case scripting::UnitKind::Assembly: return "cs";
        case scripting::UnitKind::Static: return "static";
    }
    return "cpp";
}

Value unit_json(const scripting::UnitInfo& u) {
    Object o;
    o.emplace_back("unit", Value(static_cast<std::int64_t>(u.id)));
    o.emplace_back("kind", Value(kind_name(u.kind)));
    o.emplace_back("name", Value(u.name));
    o.emplace_back("path", Value(u.path));
    o.emplace_back("loads", Value(static_cast<std::int64_t>(u.loads)));
    o.emplace_back("last_reload_ms", Value(static_cast<double>(u.last_reload_ns) / 1e6));
    o.emplace_back("collected", Value(u.last_unload_collected));
    return Value(std::move(o));
}

scripting::ScriptHost* host(Session& s, std::string& error) {
    scripting::ScriptHost* h = s.scripts();
    if (h == nullptr) error = "script units run in play mode (play first; a replay runs no scripts)";
    return h;
}

CommandResult script_load(Session& s, const CommandArgs& a) {
    std::string error;
    scripting::ScriptHost* h = host(s, error);
    if (h == nullptr) return CommandResult::fail(error);
    const std::string given = a.str("path");
    const std::string kind = a.str("kind");
    if (given.empty() || (kind != "cpp" && kind != "cs")) return CommandResult::fail("script.load needs path and kind (cpp or cs)");
    std::string path;
    if (!caller_path(s, "path", given, Reach::Read, path, error)) return CommandResult::fail(error);
    const std::string gc_name = a.str("gc", scripting::default_gc_profile().name);
    const scripting::GcProfile* gc = scripting::find_gc_profile(gc_name);
    if (gc == nullptr) return CommandResult::fail(scripting::gc_profile_missing(gc_name));
    if (kind == "cs" && s.game_code_leaves()) return CommandResult::fail("the last game's code is still being unloaded: load the assembly once the game runs");
    const bool ok = kind == "cpp" ? h->load_module(path, error) : h->load_assembly(path, error, gc);
    if (!ok) return CommandResult::fail(error);
    return CommandResult::success(unit_json(h->units().back()));
}

CommandResult script_reload(Session& s, const CommandArgs& a) {
    std::string error;
    scripting::ScriptHost* h = host(s, error);
    if (h == nullptr) return CommandResult::fail(error);
    const bool single = a.get("unit") != nullptr;
    std::vector<std::uint32_t> ids;
    if (single) {
        std::uint64_t unit = 0;
        if (!a.whole("unit", 0, 1, 0xFFFFFFFFu, unit, error)) return CommandResult::fail(error);
        ids.push_back(static_cast<std::uint32_t>(unit));
    } else {
        for (const auto& u : h->units()) if (can_reload_script(u)) ids.push_back(u.id);
        if (ids.empty()) return CommandResult::fail("no reloadable script assemblies or modules are loaded");
    }
    Array loaded;
    std::string failures;
    for (const auto id : ids) {
        h->retry_reload_now(id);
        error.clear();
        if (!h->reload(id, error)) {
            if (single) return CommandResult::fail(error);
            if (!failures.empty()) failures += ", ";
            failures += "unit " + std::to_string(id) + " (" + error + ")";
            continue;
        }
        loaded.push_back(unit_json(*h->unit(id)));
    }
    if (!failures.empty()) return CommandResult::fail("reloaded " + std::to_string(loaded.size()) + " of " + std::to_string(ids.size()) + ". Failed " + failures);
    if (single) return CommandResult::success(std::move(loaded.front()));
    return CommandResult::success(Value(Object{{"units", Value(std::move(loaded))}}));
}

CommandResult script_unload(Session& s, const CommandArgs& a) {
    std::string error;
    scripting::ScriptHost* h = host(s, error);
    if (h == nullptr) return CommandResult::fail(error);
    std::uint64_t unit = 0;
    if (!a.whole("unit", 0, 1, 0xFFFFFFFFu, unit, error)) return CommandResult::fail(error);
    if (!h->unload(static_cast<std::uint32_t>(unit), error)) return CommandResult::fail(error);
    return CommandResult::success();
}

CommandResult script_units(Session& s, const CommandArgs&) {
    Object o;
    Array units, systems;
    if (scripting::ScriptHost* h = s.scripts()) {
        for (const scripting::UnitInfo& u : h->units()) units.push_back(unit_json(u));
        for (const scripting::SystemReport& r : scripting::system_reports(h->sim())) {
            Object e;
            e.emplace_back("name", Value(std::string(r.name)));
            e.emplace_back("unit", Value(static_cast<std::int64_t>(r.unit)));
            e.emplace_back("calls", Value(static_cast<std::int64_t>(r.calls)));
            e.emplace_back("managed_bytes", Value(r.total_bytes));
            systems.emplace_back(std::move(e));
        }
    }
    const scripting::ClrStatus clr = scripting::clr_status();
    const scripting::GcTotals gc = scripting::gc_totals();
    o.emplace_back("units", Value(std::move(units)));
    o.emplace_back("systems", Value(std::move(systems)));
    o.emplace_back("clr", Value(clr.started));
    o.emplace_back("gc_profile", Value(clr.gc_profile));
    o.emplace_back("gc_gen0", Value(static_cast<std::int64_t>(gc.gen0)));
    o.emplace_back("gc_gen2", Value(static_cast<std::int64_t>(gc.gen2)));
    o.emplace_back("gc_max_pause_ms", Value(static_cast<double>(gc.max_pause_ns) / 1e6));
    o.emplace_back("managed_heap_bytes", Value(gc.heap_last));
    return CommandResult::success(Value(std::move(o)));
}

// The end of a compile that ran beside the frames, as its operation told it.
struct CompileEnd {
    bool ended = false;
    platform::OperationState state;
};

bool compile_cancelled(const platform::OperationState& o) { return o.stage == platform::OperationState::Stage::Cancelled || o.cancel_asked; }

// Why the compile gave no assembly; empty when it did.
std::string compile_failure(const platform::OperationState& o) {
    if (compile_cancelled(o)) return "the compile of the project's C# was cancelled";
    if (o.stage == platform::OperationState::Stage::Succeeded && !assembly_of(o.result).empty()) return {};
    return o.error.empty() ? std::string("the compile of the project's C# named no assembly") : o.error;
}

bool types_loaded(const Session& s) { return !s.playing() && !s.edit_schemas().empty() && s.schema_error().empty(); }

// script.build where frames go on: the compile is an operation with its row and its Cancel, the types load beside the frames once it ended.
CommandResult build_beside(Session& s, const scripting::CodeBuild& build, bool loads, bool at_once) {
    std::string program, error;
    if (!s.tool_program(program, error)) return CommandResult::fail(error);
    std::vector<std::string> args = {"script", "build"};
    if (build.csproj.empty()) args.push_back(build.project);
    else { args.emplace_back("--csproj"); args.push_back(build.csproj); }
    if (build.editor) args.emplace_back("--editor");
    if (build.tests) args.emplace_back("--tests");
    if (build.force) args.emplace_back("--force");
    if (build.server) args.emplace_back("--server");
    if (!build.target_os.empty()) { args.emplace_back("--platform"); args.push_back(build.target_os); }
    if (build.debug) { args.emplace_back("--code"); args.emplace_back("debug"); }
    const bool project = build.csproj.empty();
    const std::string title = "Compile " + std::string(platform::file_name(project ? build.project : build.csproj)) + (project ? "'s C#" : "");
    const auto here = [loads, folder = s.project_folder()](const Session& to) { return loads && !to.playing() && to.project_folder() == folder; };
    const auto end = std::make_shared<CompileEnd>();
    CommandResult r = start_operation(s, platform::OperationDesc{title, platform::ProgramClass::Engine, std::move(program), std::move(args), "script-build"}, false,
                                      [end, here, loads, as_play = loads && !build.tests](Session& to, const platform::OperationState& o) {
        *end = {true, o};
        const std::string why = compile_failure(o);
        if (compile_cancelled(o)) to.log(core::Severity::Info, "script", why);
        else if (!why.empty()) log_lines(to, why, as_play);
        else {
            if (loads) to.compiled_well();
            to.log(core::Severity::Info, "script", (code_result(o.result).built ? "compiled " : "reused ") + assembly_of(o.result));
            if (here(to)) {
                std::string ignored;
                (void)to.take_script_build(code_result(o.result), ignored);
            }
        }
    });
    if (!r.ok || at_once) return r;
    r.later = [end, here, project](Session& to, CommandResult& out) {
        if (!end->ended) return false;
        if (const std::string why = compile_failure(end->state); !why.empty()) { out = CommandResult::fail(why); return true; }
        const bool waits = here(to) && to.script_types_loading();
        if (waits && !to.game_code_leaves()) return false;
        Object o = end->state.result.as_object();
        if (project) {
            o.emplace_back("schemas_loaded", Value(here(to) && !waits && types_loaded(to)));
            if (waits) o.emplace_back("schemas_wait", Value(std::string(Session::kTypesWaitForGame)));
        }
        out = CommandResult::success(Value(std::move(o)));
        return true;
    };
    return r;
}

// the open project's C# compiled with the engine's SDK, as `jage script build` does (manual 39)
CommandResult script_build(Session& s, const CommandArgs& a) {
    scripting::CodeBuild build;
    scripting::CodeResult r;
    std::string error;
    if (const std::string given = a.str("csproj"); !given.empty() && !caller_path(s, "csproj", given, Reach::Read, build.csproj, error)) return CommandResult::fail(error);
    if (build.csproj.empty()) build.project = s.project_folder();
    build.tests = a.flag("tests");
    build.force = a.flag("force");
    build.server = a.flag("server");
    build.target_os = a.str("platform");
    if (!build.target_os.empty() && !scripting::check_target_os(build.target_os, error)) return CommandResult::fail("platform: " + error);
    // Edit Mode's types are this host's client's: another role's or OS's assembly is compiled and not loaded
    const bool host_client = !build.server && (build.target_os.empty() || build.target_os == scripting::host_target_os());
    build.debug = s.debug_code && build.csproj.empty() && host_client;  // what Play runs
    build.editor = build.csproj.empty() && host_client && s.extensions_allowed();
    if (s.frame_loop) return build_beside(s, build, build.csproj.empty() && host_client, a.flag("background"));
    if (!scripting::build_project_code(build, r, error)) return CommandResult::fail(error);
    bool schemas_loaded = false;
    std::string schemas_wait;
    if (build.csproj.empty() && host_client && !s.playing() && !r.assembly.empty()) {
        std::string schema_error;
        schemas_loaded = s.take_script_build(r, schema_error);
        if (!schemas_loaded && s.game_code_leaves()) schemas_wait = schema_error;
    }
    Object o;
    o.emplace_back("assembly", Value(r.assembly));
    if (!r.editor_assembly.empty()) o.emplace_back("editor", Value(r.editor_assembly));
    if (!r.editor_error.empty()) o.emplace_back("editor_error", Value(r.editor_error));
    if (build.tests) o.emplace_back("tests", Value(r.test_assembly));
    o.emplace_back("code", Value(build.debug ? "debug" : "release"));
    o.emplace_back("built", Value(r.built));
    if (!r.notes.empty()) o.emplace_back("notes", Value(Array(r.notes.begin(), r.notes.end())));
    if (build.csproj.empty()) {
        o.emplace_back("inputs", Value(r.inputs.empty() ? std::string("untrusted") : r.inputs));
        o.emplace_back("content", Value(r.content));
        o.emplace_back("sources", Value(r.sources.empty() ? std::string("untrusted") : r.sources));
        o.emplace_back("schemas_loaded", Value(schemas_loaded));
        if (!schemas_wait.empty()) o.emplace_back("schemas_wait", Value(schemas_wait));
    }
    o.emplace_back("seconds", Value(r.seconds));
    return CommandResult::success(Value(std::move(o)));
}

// The script types Edit Mode holds after a load. A load that waits for the last game's code to be unloaded is no failure: it comes by itself.
CommandResult types_answer(Session& s, bool ok, const std::string& error, const scripting::CodeResult* build = nullptr) {
    if (!ok && !s.game_code_leaves()) return CommandResult::fail(error);
    Array list;
    for (const std::string& path : s.edit_schema_assemblies()) list.emplace_back(path);
    Object o;
    o.emplace_back("loaded", Value(!list.empty()));
    o.emplace_back("built", Value(build != nullptr && build->built));
    if (build != nullptr) {
        o.emplace_back("assembly", Value(build->assembly));
        if (!build->editor_assembly.empty()) o.emplace_back("editor", Value(build->editor_assembly));
        if (!build->editor_error.empty()) o.emplace_back("editor_error", Value(build->editor_error));
    }
    o.emplace_back("assemblies", Value(std::move(list)));
    if (build != nullptr) o.emplace_back("seconds", Value(build->seconds));
    if (!ok) o.emplace_back("reason", Value(error));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult script_schemas(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("stop play mode to sync script components, or use script.reload");
    const bool compile = a.flag("compile", true);
    const bool force = a.flag("force", false);
    const player::GameCode code = player::project_game_code(s.project_folder());
    std::string error;
    if (!code.assemblies.empty()) {
        const bool ok = s.load_edit_schemas(code.assemblies, error);
        return types_answer(s, ok, error);
    }
    if (!scripting::project_has_code(s.project_folder())) {
        (void)s.refresh_edit_schemas_from_disk();
        Object o;
        o.emplace_back("loaded", Value(false));
        o.emplace_back("built", Value(false));
        o.emplace_back("assemblies", Value(Array{}));
        o.emplace_back("reason", Value("the project has no C#"));
        return CommandResult::success(Value(std::move(o)));
    }
    if (!compile) {
        const bool ok = s.refresh_edit_schemas_from_disk(&error);
        return types_answer(s, ok, error);
    }
    if (s.frame_loop) {  // the frames go on; an attached client's call is answered once the types are there
        const std::uint64_t id = s.start_schema_build(force, &error);
        if (id == 0) return CommandResult::fail(error.empty() ? std::string("could not start C# compile for Inspector") : error);
        CommandResult r = CommandResult::success(Value(Object{{"building", Value(true)}, {"operation", Value(id)}}));
        if (a.flag("background")) return r;
        const auto end = std::make_shared<CompileEnd>();
        s.after_operation(id, [end](Session&, const platform::OperationState& o) { *end = {true, o}; });
        r.later = [end](Session& to, CommandResult& out) {
            if (!end->ended) return false;
            if (const std::string why = compile_failure(end->state); !why.empty()) { out = CommandResult::fail(why); return true; }
            const bool waits = to.script_types_loading();
            if (waits && !to.game_code_leaves()) return false;
            const scripting::CodeResult build = code_result(end->state.result);
            const std::string why = waits                          ? std::string(Session::kTypesWaitForGame)
                                    : to.playing()                 ? std::string("a Play started before the script types were loaded: stop it to sync them")
                                    : !to.schema_error().empty()   ? to.schema_error()
                                                                   : "the script types of " + build.assembly + " were not loaded";
            out = types_answer(to, !waits && types_loaded(to), why, &build);
            return true;
        };
        return r;
    }
    s.cancel_schema_build();
    scripting::CodeBuild build;
    build.project = s.project_folder();
    build.force = force;
    build.debug = s.debug_code;
    build.editor = s.extensions_allowed();
    scripting::CodeResult r;
    if (!scripting::build_project_code(build, r, error)) return CommandResult::fail(error);
    const bool ok = s.take_script_build(r, error);
    return types_answer(s, ok, error, &r);
}

CommandResult extension_trust(Session& s, const CommandArgs& a) {
    if (s.playing() || s.play_starting()) return CommandResult::fail("Stop Play before changing editor extensions.");
    const bool allow = a.flag("allow", true);
    if (s.asks_nobody() || s.replaying() || core::mcp_call())
        return CommandResult::fail("Only a person can change editor permissions.");
    if (allow && (!s.ask_extensions || !s.ask_extensions(s.extension_question())))
        return CommandResult::fail("Permission unchanged. Choose Tools > Trust Editor Extensions or run extension.trust in an interactive terminal.");
    std::string error;
    if (!s.trust_extensions(allow, error)) return CommandResult::fail(error);
    if (allow) editor_code(s).start_packages(s);
    else editor_code(s).stop_packages(s);
    s.cancel_schema_build();
    if (allow && scripting::project_has_editor_code(s.project_folder())) return script_schemas(s, CommandArgs{});
    if (!s.no_extensions) s.refresh_edit_schemas_beside_frame();
    return CommandResult::success(Value(Object{{"trusted", Value(allow)}}));
}

constexpr CommandParam kTrust[] = {
    {"allow", "bool", "allow editor extensions for this project folder (default true), or turn them off with false", false},
};
constexpr CommandParam kBuild[] = {
    {"tests", "bool", "compile the tests folder's assembly as well", false},
    {"force", "bool", "compile even when no input changed", false},
    {"csproj", "string", "instead of the project's code folder: one project file on the JAGE Engine surface, compiled as it stands", false},
    {"server", "bool", "the dedicated server's role, which defines JAGE_SERVER", false},
    {"platform", "string", "the OS the C# is compiled for: macos, windows or linux (default: this machine's)", false},
    {"background", "bool", "in an editor with a window: answer at once with the operation, not once the compile and the load of the types ended", false},
};
constexpr CommandParam kLoad[] = {
    {"path", "string", "the module's shared library (cpp) or the game assembly (cs)", true},
    {"kind", "string", "cpp or cs", true},
    {"gc", "string", "GC profile when this starts the runtime (default: the build's, `jage script gc --all`)", false},
};
constexpr CommandParam kReload[] = {{"unit", "number", "one unit id from script.units, omitted for all reloadable units", false}};
constexpr CommandParam kUnit[] = {{"unit", "number", "the unit id script.load returned", true}};
constexpr CommandParam kSchemas[] = {
    {"compile", "bool", "compile the project's C# if out of date before loading types (default: true)", false},
    {"force", "bool", "recompile even when no input changed", false},
    {"background", "bool", "in an editor with a window: answer at once with the operation, not once the compile and the load of the types ended", false},
};
constexpr CommandParam kNone[] = {{"", "", "", false}};

}  // namespace
void link_script_editor_commands() noexcept {}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("extension.trust", "Trust Editor Extensions", "Script", "", "remembers whether to compile and run this folder's editor extensions", jage::editor::kTrust, &jage::editor::extension_trust, true, false, false, Runs);
JAGE_EDITOR_COMMAND("script.build", "Build Scripts", "Script", "", "compiles the project's C# (source/, with tests: tests/) or one project file with the engine's SDK and returns the assembly path", jage::editor::kBuild, &jage::editor::script_build, true, false, false, Runs);
JAGE_EDITOR_COMMAND("script.load", "Load Script Unit", "Script", "", "loads a C++ gameplay module or a C# game assembly into the play world; it reloads when its file changes", jage::editor::kLoad, &jage::editor::script_load, true, false, true, Runs);
JAGE_EDITOR_COMMAND("script.reload", "Reload Scripts", "Script", "Ctrl+Shift+R", "reloads the compiled assemblies and dynamic modules in Play, keeping the world and entities", jage::editor::kReload, &jage::editor::script_reload, true, false, true, Runs);
JAGE_EDITOR_COMMAND("script.unload", "Unload Script Unit", "Script", "", "removes a unit's systems and unloads it", jage::editor::kUnit, &jage::editor::script_unload, true, false, true, None);
JAGE_EDITOR_COMMAND("script.schemas", "Sync Script Components", "Script", "", "compiles the project's C# and loads its [Component], [SchemaStruct], [SchemaEnum], inspector attribute methods and migrations into Edit Mode without starting Play", jage::editor::kSchemas, &jage::editor::script_schemas, true, false, false, Runs);
JAGE_EDITOR_COMMAND("script.units", "Script Units", "Script", "", "the loaded units, their systems with calls and managed bytes, the GC report", jage::editor::kNone, &jage::editor::script_units, false, false, false, None);
