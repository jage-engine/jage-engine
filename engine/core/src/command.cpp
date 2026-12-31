#include "jage/core/command_part.hpp"
#include "jage/core/command.hpp"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <string>

#include "jage/core/version.hpp"

namespace jage::core {
namespace {
std::string& program() {
    static std::string p = "jage";
    return p;
}
}  // namespace

void set_program_name(std::string_view name) { program() = name.empty() ? std::string("jage") : std::string(name); }
std::string_view program_name() noexcept { return program(); }

constinit Registry<Command> command_registry{"commands", "core", [](const Command& c) noexcept { return c.name; }, nullptr,
                                              [](const Command& c) noexcept { return c.code == CodeUse::Unstated ? std::string_view("states no code use (None or Runs)") : std::string_view(); }};

constinit Registry<CommandPart> command_parts{"command parts", "core", [](const CommandPart& part) noexcept { return part.verb; },
                                                [](const CommandPart& part) noexcept { return part.command; }};

namespace {
// Only a program with extra verbs needs a combined view of the registered commands.
struct ExtendedCommands {
    std::deque<std::string> strings;
    std::vector<Command> entries;

    void append(std::string_view& dst, std::string_view words, std::string_view separator = " ") {
        if (words.empty()) return;
        if (dst.empty()) { dst = words; return; }
        dst = strings.emplace_back(std::string(dst) + std::string(separator) + std::string(words));
    }

    ExtendedCommands() {
        const auto base = command_registry.all();
        entries.assign(base.begin(), base.end());
        for (const CommandPart& part : command_parts.all()) {
            auto it = std::find_if(entries.begin(), entries.end(), [&](const Command& c) { return c.name == part.command; });
            if (it == entries.end()) continue;
            append(it->usage, part.verb, " | ");
            append(it->usage, part.usage);
            append(it->options.values, part.options.values);
            append(it->options.paths, part.options.paths);
            append(it->options.flags, part.options.flags);
        }
    }
};
}  // namespace

std::span<const Command> commands() noexcept {
    if (command_parts.all().empty()) return command_registry.all();
    static const ExtendedCommands table;
    return table.entries;
}

const Command* find_command(std::string_view name) noexcept {
    if (command_parts.all().empty()) return command_registry.find(name);
    const auto table = commands();
    const auto it = std::lower_bound(table.begin(), table.end(), name, [](const Command& c, std::string_view key) { return c.name < key; });
    return it != table.end() && it->name == name ? &*it : nullptr;
}

OptionKind CommandOptions::kind(std::string_view option) const noexcept {
    if (!option.starts_with("--") || option.size() == 2) return OptionKind::Unknown;
    const std::string_view name = option.substr(2);
    const auto listed = [name](std::string_view names) {
        while (!names.empty()) {
            const auto end = names.find(' ');
            if (names.substr(0, end) == name) return true;
            if (end == std::string_view::npos) break;
            names.remove_prefix(end + 1);
        }
        return false;
    };
    if (listed(paths)) return OptionKind::Path;
    if (listed(values) || name == group.name) return OptionKind::Value;
    if (listed(flags)) return OptionKind::Flag;
    return more ? more(option) : OptionKind::Unknown;
}

bool wants_help(std::span<const std::string_view> args) noexcept {
    for (const std::string_view a : args) {
        if (a == "--") return false;
        if (a == "--help" || a == "-h") return true;
    }
    return false;
}

bool starts_another_engine(std::string_view command, std::span<const std::string_view> args, std::size_t* at) noexcept {
    if (command != "engine") return false;
    std::size_t i = 0;
    while (i < args.size() && (args[i] == "--batch-mode" || args[i] == "--jobs")) i += args[i] == "--jobs" && i + 1 < args.size() && !args[i + 1].starts_with("--") ? 2 : 1;
    if (i >= args.size() || args[i] != "exec") return false;
    if (at != nullptr) *at = i;
    return true;
}

std::string usage_text(const Command& c) {
    std::string text = "usage: " + program() + " " + std::string(c.name);
    if (!c.usage.empty()) text += " " + std::string(c.usage);
    text += "\n\n" + std::string(c.summary) + "\n";
    if (c.more != nullptr) text += "\n" + c.more();
    return text;
}

std::string help_banner() { return std::string(kProductName) + " " + std::string(version_name()) + "\n\n"; }

std::string help_text() {
    std::string text = "usage: " + program() + " <command> [args]\n\n";
    for (const Command& c : commands()) {
        text += "  ";
        text += c.name;
        if (c.name.size() < 14) text.append(14 - c.name.size(), ' ');
        text += ' ';
        text += c.summary;
        text += '\n';
    }
    return text;
}

namespace {
constinit thread_local std::string* result_text = nullptr;
}

void command_result(std::string_view text) {
    if (result_text) result_text->append(text);
    else std::fwrite(text.data(), 1, text.size(), stdout);
}

int run_command(const Command& c, std::span<const std::string_view> args, std::string* help, std::string* result) {
    if (starts_another_engine(c.name, args) || !wants_help(args)) {
        auto* previous = result_text;
        result_text = result;
        const int status = c.fn(args);
        result_text = previous;
        return status;
    }
    std::string text = c.help != nullptr ? c.help(args) : std::string();
    if (text.empty()) text = usage_text(c);
    if (help != nullptr) *help += text;
    else std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
}

}  // namespace jage::core
