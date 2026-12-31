#include <cstdio>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/test/test.hpp"

namespace jage::persist::test_detail {
void clear_temp_dirs();
}  // namespace jage::persist::test_detail

int android_data_child(int argc, char** argv);

namespace {
struct PersistTempGuard {
    ~PersistTempGuard() { jage::persist::test_detail::clear_temp_dirs(); }
};
void stderr_sink(const jage::core::Diagnostic& d, void*) {
    if (d.severity >= jage::core::Severity::Info) std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}
}  // namespace

// `jage_persist_tests save ...` runs the command (persist.shipped_saves); `--command <name> ...` runs any command, also one named like a suite.
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    const PersistTempGuard temp_guard;
    if (argc > 1 && std::string_view(argv[1]) == "android-data") return android_data_child(argc, argv);
    const bool named = argc > 2 && std::string_view(argv[1]) == "--command";
    if (named || (argc > 1 && std::string_view(argv[1]) == "save")) {
        jage::core::set_diagnostic_sink(&stderr_sink, nullptr);
        const int first = named ? 2 : 1;
        std::vector<std::string_view> args;
        for (int i = first + 1; i < argc; ++i) args.emplace_back(argv[i]);
        return jage::test::run_command_child(argv[first], args);
    }
    return jage::test::run(argc, argv);
}
