#include <cstdio>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"

namespace {
void stderr_sink(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Warning) std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}
}  // namespace

// `jage_replication_tests net ...` runs the command (the CLI tests start this binary for the session processes).
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "net") {
        jage::core::set_diagnostic_sink(&stderr_sink, nullptr);
        std::vector<std::string_view> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        return jage::test::run_command_child(argv[1], args);
    }
    return jage::test::run(argc, argv);
}
