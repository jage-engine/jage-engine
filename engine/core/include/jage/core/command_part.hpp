#pragma once
#include "jage/core/command.hpp"

namespace jage::core {

// An optional verb of an existing command, with the same code-use policy.
struct CommandPart {
    std::string_view command, verb, usage;
    CommandFn run;
    CommandOptions options{};  // Additional option names, declared once across all verbs.
};

extern Registry<CommandPart> command_parts;

[[nodiscard]] inline CommandFn command_part(std::string_view command, std::span<const std::string_view> args) noexcept {
    const auto* part = args.empty() ? nullptr : command_parts.find(command, args.front());
    return part ? part->run : nullptr;
}

}  // namespace jage::core
