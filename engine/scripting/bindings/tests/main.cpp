#include <span>
#include <string_view>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/test/test.hpp"

int run_fixture_child(std::string_view method, std::span<const std::string_view> args);

// `--fixture-child <entry> <argument>...` runs one ServicesFixture entry in this process (test_services.cpp kills such children).
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc > 2 && std::string_view(argv[1]) == "--fixture-child") {
        std::vector<std::string_view> args;
        for (int i = 3; i < argc; ++i) args.emplace_back(argv[i]);
        return run_fixture_child(argv[2], args);
    }
    return jage::test::run(argc, argv);
}
