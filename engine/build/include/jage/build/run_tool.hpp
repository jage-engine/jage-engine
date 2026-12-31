#pragma once
#include <atomic>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/process.hpp"

// A host tool called with a time limit (manual 28, "Tools with a time limit"): platform::run_process has none.
namespace jage::build {

struct ToolRun {
    int exit_code = -1;
    std::string output;      // stdout and stderr as read in turn: each stream in its order, a line of one may pass a line of the other
    std::string stdout_text; // stdout alone, for a value the tool prints (kept to the tail as `output`)
    bool timed_out = false;
    bool stopped = false;    // ended by the run's own stop, ToolOptions::stop_seconds after `echo` said so
};
struct ToolOptions {
    // each chunk as it comes, with the output so far; true stops the run `stop_seconds` later
    std::function<bool(std::string_view chunk, const std::string& output)> echo;
    int stop_seconds = 10;
    std::vector<std::pair<std::string, std::string>> environment;  // added to the child's
    std::size_t keep = 0;    // the output kept to its tail of about this many bytes; 0: all
    // a client of a server it may start (adb): the call stays in the caller's process tree, its kill reaches the call alone
    bool client = false;
    bool server_start = false;  // the call starts that server (adb start-server): on Windows it leaves the caller's jobs where they allow it
    const std::atomic<bool>* stop = nullptr;  // stop the tool as soon as the caller requests it
    std::string_view working_directory{};
    bool exact_environment = false;
};
// Both pipes read until the tool ends or `seconds` pass (`seconds <= 0`: no time limit), then its whole tree (a client's call alone) is killed;
// false when it does not start, ran over, was stopped or is a .bat or .cmd program, the error naming the call, its last line and the limit.
[[nodiscard]] bool run_tool(platform::ProgramClass program_class, std::string_view program, std::span<const std::string> args, int seconds, ToolRun& out, std::string& error, const ToolOptions& options = {});
// The call as a shell would read it, for an error.
[[nodiscard]] std::string command_line(std::string_view program, std::span<const std::string> args);
// The last line of a tool's output, for an error.
[[nodiscard]] std::string last_line(std::string_view text);

}  // namespace jage::build
