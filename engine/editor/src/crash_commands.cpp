// crash.list, crash.show and crash.reveal: what `jage crash` answers, for the palette and an MCP client (manual 14, "After a crash").
#include "jage/build/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/crash_view.hpp"

namespace jage::editor {
namespace {

using core::json::Object;
using core::json::Value;

// the engine's own reports, with `game` those of the open project's finished game
bool folders_of(Session& s, const CommandArgs& a, std::vector<std::string>& out, std::string& error) {
    std::string product;
    if (a.flag("game")) {
        build::AppSettings app;
        if (!s.has_project()) { error = "game: no project is open"; return false; }
        if (!build::read_app_settings(s.project()->settings(), s.project()->name(), app, error)) return false;
        product = app.name;
    }
    return platform::crash_folders(product, out, error);
}

// `report` as a name, never as a path: a client reads reports here and no other file
bool report_of(Session& s, const CommandArgs& a, std::string& path, std::string& error) {
    std::vector<std::string> folders;
    return folders_of(s, a, folders, error) && platform::find_crash_report(folders, a.str("report", "last"), path, error);
}

constexpr CommandParam kList[] = {{"game", "bool", "the reports of the open project's finished game in place of the engine's own (default false)", false}};
CommandResult crash_list(Session& s, const CommandArgs& a) {
    std::vector<std::string> folders;
    std::string error;
    if (!folders_of(s, a, folders, error)) return CommandResult::fail(error);
    return CommandResult::success(platform::crash_list_json(folders));
}

constexpr CommandParam kOne[] = {{"report", "string", "a report's name from crash.list, or last (the default)", false},
                                 {"game", "bool", "a report of the open project's finished game in place of the engine's own (default false)", false}};
CommandResult crash_show(Session& s, const CommandArgs& a) {
    std::string path, error;
    platform::CrashReport report;
    if (!report_of(s, a, path, error)) return CommandResult::fail(error);
    if (!platform::read_found_report(path, report)) return CommandResult::fail(path + " is no crash report this version reads");
    if (!s.frame_loop) return CommandResult::success(platform::crash_report_json(path, report, platform::name_crash_frames(report, {})));
    // the names are searched in the symbols of every library of the engine: beside the frames
    struct Reading {
        std::string path;
        platform::CrashReport report;
        std::vector<std::string> names;
        bool done = false;
    };
    const auto reading = std::make_shared<Reading>(Reading{std::move(path), std::move(report), {}, false});
    if (!s.start_background("crash-names", "Reading a crash report", [reading] { reading->names = platform::name_crash_frames(reading->report, {}); },
                            [reading](Session&) { reading->done = true; }, error)) return CommandResult::fail(error);
    CommandResult r = CommandResult::success(Value(Object{{"reading", Value(reading->path)}}));
    r.later = [reading](Session&, CommandResult& out) {
        if (reading->done) out = CommandResult::success(platform::crash_report_json(reading->path, reading->report, reading->names));
        return reading->done;
    };
    return r;
}

CommandResult crash_reveal(Session& s, const CommandArgs& a) {
    std::string path, error;
    if (!report_of(s, a, path, error)) return CommandResult::fail(error);
    const bool open = !platform::batch_mode() && !mcp_call();
    if (open && start_tool(s, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {path}}, error) == 0) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"path", Value(path)}, {"opened", Value(open)}}));
}

JAGE_EDITOR_COMMAND("crash.list", "List Crash Reports", "Help", "", "lists the crash reports on this machine, newest first", kList, &crash_list, false, false, false, None);
JAGE_EDITOR_COMMAND("crash.show", "Read Crash Report", "Help", "", "reads one crash report: its time, project, engine, stack with the function names this program knows, memory and last lines", kOne, &crash_show, false, false, false, None);
JAGE_EDITOR_COMMAND("crash.reveal", "Show Last Crash Report", "Help", "", "selects a crash report in Finder or Explorer; under JAGE_BATCH=1 and for an MCP caller it only names the file", kOne, &crash_reveal, false, false, false, None);

}  // namespace
}  // namespace jage::editor
