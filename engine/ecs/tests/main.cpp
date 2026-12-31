#include <cstdio>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/entry.hpp"
#include "jage/core/command.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/test/test.hpp"

namespace {
template <unsigned N> void table_hook(jage::ecs::World&) {}
template <unsigned... Is> void fill_hook_table(std::integer_sequence<unsigned, Is...>) { (jage::ecs::on_world_destroy(&table_hook<Is>), ...); }
}  // namespace

// `world` is the determinism tests' second process; `crlf-world` answers with "\r\n" line ends; `hook-table-full` registers one world
// destroy hook more than the table holds and must end with the Fatal line.
int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "hook-table-full") {
        fill_hook_table(std::make_integer_sequence<unsigned, jage::ecs::kMaxWorldDestroyHooks + 1>{});
        std::puts("no abort");
        return jage::test::finish_child(0);
    }
    if (argc > 1 && std::string_view(argv[1]) == "world") {
        std::vector<std::string_view> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        return jage::test::run_command_child("world", args);
    }
    if (argc > 1 && std::string_view(argv[1]) == "crlf-world") {
        std::fputs("workers 4\r\n0 0x0000000000000001\r\n", stdout);
        return jage::test::finish_child(0);
    }
    return jage::test::run(argc, argv);
}
