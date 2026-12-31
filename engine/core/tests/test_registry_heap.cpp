#include <cstdio>
#include <optional>

#include "jage/core/command.hpp"
#include "jage/core/registry.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;
namespace ta = jage::test_alloc;

JAGE_TEST(registry_heap, a_thousand_commands_allocate_only_on_the_first_read) {
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    static char names[1000][16];
    static std::optional<core::Registration<core::Command>> nodes[1000];
    for (int i = 0; i < 1000; ++i) std::snprintf(names[i], sizeof names[i], "entry-%04d", i);

    ta::start();
    for (int i = 0; i < 1000; ++i)
        nodes[i].emplace(core::command_registry, core::Command{names[i], "test", "", "", [](std::span<const std::string_view>) { return 0; }, core::CodeUse::None});
    const auto add = ta::stop();
    ta::start();
    const auto commands = core::commands();
    const auto read = ta::stop();

    std::printf("    1000 registrations: %llu allocations, first read: %llu\n",
                static_cast<unsigned long long>(add.count), static_cast<unsigned long long>(read.count));
    JAGE_CHECK(add.count == 0 && read.count == 2);
    JAGE_CHECK(commands.size() >= 1000 && core::find_command(names[0]) && core::find_command(names[999]));
}
