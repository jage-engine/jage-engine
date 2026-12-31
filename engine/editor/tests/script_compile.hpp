// A C# compile of a test through its command, its seconds in the log: one cut by its limit shows where the time went.
#pragma once
#include <cstdio>
#include <string_view>

#include "jage/editor/session.hpp"
#include "jage/platform/time.hpp"

inline jage::editor::CommandResult run_compile(jage::editor::Session& s, std::string_view command) {
    const std::int64_t start = jage::platform::monotonic_ns();
    jage::editor::CommandResult r = s.run(command);
    std::printf("    %.*s took %.1f s\n", static_cast<int>(command.size()), command.data(), static_cast<double>(jage::platform::monotonic_ns() - start) / 1e9);
    return r;
}
