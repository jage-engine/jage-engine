// jage debug: the targets the debug channel can attach to (manual 44, "Targets").
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/debug/channel.hpp"
#include "jage/debug/targets.hpp"
#include "jage/platform/file.hpp"

namespace jage::debug {
namespace {
// jage debug targets [--json] [--dir <dir>]
int cmd_debug(std::span<const std::string_view> args) {
    if (args.empty() || args[0] != "targets") { std::printf("usage: jage debug targets [--json] [--dir <dir>]\n"); return 2; }
    bool json = false;
    std::string dir = discovery_directory();
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--dir" && i + 1 < args.size()) dir = platform::normalize(args[++i]);
        else { std::printf("jage debug targets: unknown argument %.*s\n", static_cast<int>(args[i].size()), args[i].data()); return 2; }
    }
    std::vector<Target> targets;
    std::string error;
    if (!list_targets(dir, targets, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) std::printf("%s", core::json::write_line(targets_json(targets)).c_str());
    else if (targets.empty()) std::printf("no debug targets in %s\n", dir.c_str());
    else std::printf("%s", targets_text(targets).c_str());
    return 0;
}
}  // namespace
}  // namespace jage::debug

JAGE_COMMAND("debug", "debug", "list the live debug targets (the open editors and any other process with a debug channel) with their hello, and the discovery files that are not trusted",
             "targets [--json] [--dir <dir>]", &jage::debug::cmd_debug, None,
             {.paths = "dir", .flags = "json"});
