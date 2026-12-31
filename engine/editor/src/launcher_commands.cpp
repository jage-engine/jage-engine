#include "jage/editor/commands.hpp"

#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::editor {

std::string launcher_program() {
    std::string program;
    if (!platform::get_env("JAGE_LAUNCHER", program) || !platform::is_absolute(program) || !platform::is_regular_file(program)) return {};
#if defined(_WIN32)
    if (!program.ends_with(".exe") && !program.ends_with(".EXE")) return {};
#else
    if (!platform::is_executable(program)) return {};
#endif
    return program;
}

namespace {
CommandResult open_launcher(Session& s, const CommandArgs&) {
    using core::json::Object;
    using core::json::Value;
    const std::string program = launcher_program();
    if (program.empty()) return CommandResult::fail("no launcher is configured");
    std::string error;
    const std::uint32_t pid = start_tool(s, ToolStart{"Launcher", program, ToolProgram::Configured, {}, {}}, error);
    if (pid == 0) return CommandResult::fail(error.empty() ? "cannot start " + program : error);
    return CommandResult::success(Value(Object{{"program", Value(program)}, {"pid", Value(static_cast<std::uint64_t>(pid))}}));
}
}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("launcher.open", "Open Launcher", "File", "", "opens the launcher configured by the program that started the editor", {}, &jage::editor::open_launcher, false, false, false, None);
