#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/command.hpp"
#include "jage/test/test.hpp"

// `jage_ar_tests ar ...` runs the `ar` command so CLI tests can check its output.
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "ar") {
        std::vector<std::string_view> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        return jage::test::run_command_child("ar", args);
    }
    return jage::test::run(argc, argv);
}
