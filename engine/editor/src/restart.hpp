#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

// editor.restart (manual 14, "Restarting the editor"): what the next editor is started with and opens as this one left it.
namespace jage::editor {
class Session;

// The file one editor leaves for the next: the starter reads how to start, the new editor what to open, and removes it once it is up.
struct RestartState {
    std::string engine;                  // the program that starts
    std::string previous;                // the one that wrote this
    std::vector<std::string> arguments;  // of `engine`, "editor" first
    std::string log;                     // the console log the new editor writes, for the message when it does not come up
    bool person = false;                 // someone sits in front of it: a failure gets a message box
    std::int64_t serial = 0;             // one more with each restart
    std::uint32_t starter = 0;           // the process that waits for the editor and starts the next one; 0: none
    core::json::Value view;              // capture_view
};
[[nodiscard]] bool write_restart(const std::string& file, const RestartState& state, std::string& error);
[[nodiscard]] bool read_restart(const std::string& file, RestartState& state, std::string& error);

// The program behind engine=<path>: a jage, an installed engine's folder or a JAGE.app; run once to see that it starts and knows a restart.
[[nodiscard]] bool restart_engine(std::string_view given, std::string& program, std::string& error);
// The next start's arguments: what `given` says of the window, the log, the channel and the project, without what ran once (--run, --play, --show).
[[nodiscard]] std::vector<std::string> restart_arguments(std::span<const std::string> given, const std::string& project, const std::string& size);

// Documents, world, camera and selection as they stand; the preferences hold the panels, the layout and the tools.
[[nodiscard]] core::json::Value capture_view(Session& s);
// The other half, in the new editor: before the project opens, once it is open, and each frame until it answers true.
void before_open(Session& s, const core::json::Value& view);
void after_open(Session& s, const core::json::Value& view);
[[nodiscard]] bool finish_view(Session& s, const core::json::Value& view);

// Starts what `file` says, waits for it and for each restart after it; the last editor's exit code, 128 + n when signal n ended it.
[[nodiscard]] int run_starter(const std::string& file);
// The same in this process's place, so whoever waits for it goes on waiting; where the system cannot do that, in this process.
[[nodiscard]] int start_again(const std::string& file);
}  // namespace jage::editor
