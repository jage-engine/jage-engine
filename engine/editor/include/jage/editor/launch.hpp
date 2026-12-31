#pragma once
// The one launcher of the programs the editor starts for a person: the code editor, Blender, a launcher, the system's opener, the browser
// and the file manager (manual 14, "Programs a command starts"). Under an MCP call it starts only the configured program on project files.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/mcp_caller.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform { struct TextOpened; }

namespace jage::editor {

class Session;
struct CommandArgs;

using core::McpCallScope;
using core::mcp_call;

// Where the program of a start comes from.
enum class ToolProgram : std::uint8_t {
    Configured,   // the user's settings, the starter's environment or a standard install: the code editor, Blender, a launcher
    Caller,       // a path a command parameter names (blender.open blender)
    DefaultApp,   // the system's opener, which picks a program by the file's type
    EnginePage,   // the system's browser on a page the engine ships (help.manual)
    FileManager,  // the system's file manager showing a file
};

// The terminal a program runs in: `program` with `args` and then a script of the launcher's. Empty on Windows, where the system gives a
// console program its window.
struct ToolTerminal {
    std::string program;
    std::vector<std::string> args;
};

// Whether a started program ended with an error at its start, asked again and again. A terminal ends well whatever its program does, so the
// launcher's script leaves the program's error in a file.
class StartWatch {
public:
    [[nodiscard]] bool failed(int& exit_code);  // an end is heard until one call after the first seconds, however long a frame took
    [[nodiscard]] bool listening() const;       // failed() may still say so
    [[nodiscard]] bool over();                  // it has ended, and nothing more is to hear of it

    platform::DetachedProgram program;  // or its terminal
    std::string failure;                // that file, empty without a terminal
    std::int64_t started_ns = 0;

private:
    std::int64_t asked_ns_ = 0;
};

struct ToolStart {
    std::string tool;     // the name a message uses: "Blender", "Visual Studio Code"
    std::string program;  // what starts; empty for DefaultApp, EnginePage and FileManager
    ToolProgram from = ToolProgram::Configured;
    std::vector<std::string> args;   // each one argv entry as it is; no shell reads them
    std::vector<std::string> files;  // full paths the program opens: below the project under an MCP call
    std::optional<ToolTerminal> terminal = {};
    std::string folder = {};                      // the working folder in a terminal
    StartWatch* watch = nullptr;
};

// Why `start` may not start, empty when it may (emitted once as a Warning): under an MCP call a Caller program, the system's opener and a
// file outside the project; for any caller the system's opener on a file the system runs (program_type, the executable bit).
[[nodiscard]] std::string tool_start_refusal(const Session& s, const ToolStart& start);
// tool_start_refusal, then the start without waiting: the pid (1 for a hand-over to the system), 0 with `error`. A text file for DefaultApp
// opens in the system's text editor where its type has no program; `by` gets what opened it.
[[nodiscard]] std::uint32_t start_tool(const Session& s, const ToolStart& start, std::string& error, platform::TextOpened* by = nullptr);
// start_tool before a session exists (the editor's own start): under an MCP call a file of the start is refused, there being no project.
[[nodiscard]] std::uint32_t start_tool(const ToolStart& start, std::string& error);
// The console's line on a text file the system opened: the program, and why it was the text editor.
[[nodiscard]] std::string opened_line(std::string_view file, const platform::TextOpened& by);
// A file a command hands to a program, as `key`: a relative value through project_path; an absolute one as given for a typed caller and
// below the project under an MCP call. `full` is the full path.
[[nodiscard]] bool tool_file(const Session& s, std::string_view key, std::string_view value, std::string& full, std::string& error);
// A program or tool folder a parameter `key` of `command` names: refused under an MCP call, which starts the configured one only.
[[nodiscard]] bool caller_program_allowed(std::string_view command, std::string_view key, std::string_view value, std::string& error);

// Whether Windows runs `program` as a batch file, which cmd.exe reads again: .cmd or .bat once a stream (x.bat::$DATA) and trailing dots
// and spaces are dropped, as Windows drops them.
[[nodiscard]] bool batch_program(std::string_view program) noexcept;
// The systems whose opener a file may reach; what each runs as a program is one list per system in launch.cpp.
enum class OpenerSystem : std::uint8_t { Windows, MacOS, Linux };
// The suffix (".command") by which `system`'s default application runs `file` as a program, empty when it opens it as a document:
// case-insensitive, on Windows of the name Windows runs and with every suffix PATHEXT (`pathext`) lists. The executable bit is the launcher's.
[[nodiscard]] std::string program_type(std::string_view file, OpenerSystem system, std::string_view pathext = {});
// The refusals the launcher emits on this thread while one lives: shown(error) when `error` is the last of them, which the console shows already.
class RefusalWatch {
public:
    RefusalWatch() noexcept;
    [[nodiscard]] bool shown(std::string_view error) const noexcept;

private:
    std::uint64_t before_ = 0;
};

// Whether a build of the open project for `platform` is a test build (--development --coreclr, which needs no linker): `test_build` of the
// arguments, else the choice of the platform's last Build And Run, else where this machine makes no finished game for it, which only a look at its tools tells.
struct TestBuild {
    std::optional<bool> said;
    std::string platform, project;
    [[nodiscard]] bool decided() const;  // any thread
};
[[nodiscard]] TestBuild test_build_of(const Session& s, const CommandArgs& a, const std::string& platform);

}  // namespace jage::editor
