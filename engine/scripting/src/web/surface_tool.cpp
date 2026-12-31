// The build host's side of a web build's C#, run under Node: a registered command such as `csharp --out <dir>` (manual 22, "C# in the browser").
#include <cstdio>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: jage_web_tool <command> [args]\n");
        return 2;
    }
    const jage::core::Command* c = jage::core::find_command(argv[1]);
    if (c == nullptr) {
        std::fprintf(stderr, "jage_web_tool: no command %s\n", argv[1]);
        return 2;
    }
    std::vector<std::string_view> args;
    for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
    return jage::core::run_command(*c, args);
}
