#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"

// The Console's model: what its panel, the commands console.* and the MCP twins show (manual 14, "Console").
namespace jage::editor {

struct ConsoleEntry {
    core::Severity severity;
    std::string subsystem, message;
    std::string file;  // the source the message names first (stack_frames), empty when it names none
    int line = 0;
    std::uint32_t count = 1;  // the same message again and again is one entry
    std::uint64_t sequence = 0;
    std::int64_t first_ns = 0, last_ns = 0;  // wall time of the first and the last of `count`
    bool engine_line = false;  // an engine subsystem's own diagnostic, not a sentence of the editor
    bool one_row = false;      // a counter of an attached client's lines: one row without collapse too
    bool of_compile = false;   // an error of the project's code: the next good compile takes it out of the status bar
    bool code_editor = false;  // the person's code editor did not open a file: the row leads to its setting
    int column = 0;            // beside `line`, 0 when the message names none
};

// How the Console shows its entries: kept per project and user, set by console.view.
struct ConsoleView {
    std::string search;     // in message, subsystem and file, without case
    std::string subsystem;  // only this one, empty for all
    bool info = true, warning = true, error = true;
    bool collapse = true;        // equal entries are one row with their count, wherever they came
    bool clear_on_play = false;
    std::uint64_t selected = 0;  // an entry's sequence; not kept
};

// A line of a message that names code: a .NET stack line, a compiler's file(line,column) or file:line:column.
struct StackFrame {
    std::string text;
    std::string file;  // empty for a frame without source
    int line = 0;
    int column = 0;  // 0 when the line names none
};
[[nodiscard]] std::vector<StackFrame> stack_frames(std::string_view message);

struct ConsoleRow {
    std::size_t entry = 0;  // index into the entries
    std::uint64_t count = 1;
};
struct ConsoleRows {
    std::vector<ConsoleRow> rows;
    std::size_t severities[3] = {0, 0, 0};                        // info, warning, error: what each filter would show under the others
    std::vector<std::pair<std::string, std::size_t>> subsystems;  // by name, under the search and the severities
    std::size_t selected = static_cast<std::size_t>(-1);          // the row of the view's selected entry
};
[[nodiscard]] ConsoleRows console_rows(std::span<const ConsoleEntry> entries, const ConsoleView& view);
[[nodiscard]] constexpr std::size_t console_level(core::Severity s) noexcept { return s >= core::Severity::Error ? 2 : s == core::Severity::Warning ? 1 : 0; }
// An entry as the clipboard gets it: time, severity, subsystem and the whole message.
[[nodiscard]] std::string console_text(const ConsoleEntry& e);

}  // namespace jage::editor
