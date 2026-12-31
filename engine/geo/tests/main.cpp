#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/command.hpp"
#include "jage/test/test.hpp"

// `jage_geo_tests geo ...` runs the `geo` command so the CLI test can compare its output
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "geo") {
        std::vector<std::string_view> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        return jage::test::run_command_child("geo", args);
    }
    return jage::test::run(argc, argv);
}
