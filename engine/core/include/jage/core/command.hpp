#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/registry.hpp"

namespace jage::core {

// The command registry: every editor action is a command with a CLI and MCP twin (manual 02).
using CommandFn = int (*)(std::span<const std::string_view> args);
using CommandMoreFn = std::string (*)();
using CommandHelpFn = std::string (*)(std::span<const std::string_view> args);

// Whether a command runs code of the project (its C#, C++ modules, build or built game); `jage mcp --no-code` refuses what does (manual 14).
enum class CodeUse : std::uint8_t { Unstated = 0, None, Runs };

enum class OptionKind : std::uint8_t { Unknown, Flag, Value, Path };

struct CommandOptions {
    std::string_view values{};  // Space-separated names without --, each taking one non-file value.
    std::string_view paths{};   // Includes values that can name a file in any form of the command.
    std::string_view flags{};
    struct Group {
        std::string_view name{};
        std::size_t values = 0, paths = 0;  // Consecutive values followed by paths.
    } group{};
    std::size_t first = 0;  // Fixed operands before the options, or start(args) when it depends on the subcommand.
    std::size_t (*start)(std::span<const std::string_view>) = nullptr;
    OptionKind (*more)(std::string_view) = nullptr;

    [[nodiscard]] OptionKind kind(std::string_view option) const noexcept;
};

struct Command {
    std::string_view name;
    std::string_view subsystem;
    std::string_view summary;  // one line for `jage help` and the generated docs
    std::string_view usage;    // argument synopsis, e.g. "--out <file>"
    CommandFn fn;              // raw handler: call it through run_command, never with arguments a user typed
    CodeUse code = CodeUse::Unstated;  // Unstated: the registry refuses the command
    CommandMoreFn more = nullptr;  // text the usage adds from what the program registered (jage build's platforms); never in the generated docs
    CommandHelpFn help = nullptr;  // the help of what the arguments name (jage edit <command> --help); empty: the usage
    CommandOptions options{};
};

extern Registry<Command> command_registry;

[[nodiscard]] std::span<const Command> commands() noexcept;  // sorted by name
[[nodiscard]] const Command* find_command(std::string_view name) noexcept;

// The entry of `names` an option's value means: the same text, else the one that differs in the case of its letters alone; empty for none.
template <typename Names>
[[nodiscard]] std::string_view named_choice(const Names& names, std::string_view value) noexcept {
    constexpr auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    for (const std::string_view n : names) if (n == value) return n;
    for (const std::string_view n : names) if (std::ranges::equal(n, value, {}, lower, lower)) return n;
    return {};
}

// True when the arguments ask for the usage: --help or -h anywhere before a bare "--".
[[nodiscard]] bool wants_help(std::span<const std::string_view> args) noexcept;
// `jage engine exec <commit> <command>...`: the process becomes another engine, and every argument from `exec` on, whose place `at` gets, belongs to
// that one. The program's own --batch-mode and --jobs may stand before it.
[[nodiscard]] bool starts_another_engine(std::string_view command, std::span<const std::string_view> args, std::size_t* at = nullptr) noexcept;
// The program the usage lines and the help name: "jage" until a program on the engine sets its own ("jage-tool"), once, before any command runs.
void set_program_name(std::string_view name);
[[nodiscard]] std::string_view program_name() noexcept;
// "usage: <program> <name> <usage>", a blank line, the summary and what `more` adds.
[[nodiscard]] std::string usage_text(const Command& c);
// "usage: <program> <command> [args]", a blank line and one line per command with its summary (`help`).
[[nodiscard]] std::string help_text();
// The first lines `jage help` prints: the product name and the version, then a blank line.
[[nodiscard]] std::string help_banner();
// The entry every dispatcher uses: --help and -h write the usage, or what the command's `help` says of the arguments, to stdout (or into *help) and return 0 without calling the handler (manual 02).
int run_command(const Command& c, std::span<const std::string_view> args, std::string* help = nullptr, std::string* result = nullptr);
// Writes a command's result to the requesting tool or to the command line.
void command_result(std::string_view text);

}  // namespace jage::core

// `code_use` is None or Runs, a name of CodeUse.
#define JAGE_COMMAND(name, subsystem, summary, usage, fn, code_use, ...) \
    JAGE_REGISTER(::jage::core::command_registry, ::jage::core::Command{name, subsystem, summary, usage, fn, ::jage::core::CodeUse::code_use, nullptr, nullptr, __VA_ARGS__})
#define JAGE_COMMAND_MORE(name, subsystem, summary, usage, fn, more, code_use, ...) \
    JAGE_REGISTER(::jage::core::command_registry, ::jage::core::Command{name, subsystem, summary, usage, fn, ::jage::core::CodeUse::code_use, more, nullptr, __VA_ARGS__})
#define JAGE_COMMAND_HELP(name, subsystem, summary, usage, fn, help, code_use, ...) \
    JAGE_REGISTER(::jage::core::command_registry, ::jage::core::Command{name, subsystem, summary, usage, fn, ::jage::core::CodeUse::code_use, nullptr, help, __VA_ARGS__})
