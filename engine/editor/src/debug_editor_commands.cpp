// debug.* editor commands: the debug targets of this user, the twin of `jage debug targets` (manual 44, "Targets").
#include <string>
#include <vector>

#include "jage/debug/channel.hpp"
#include "jage/debug/targets.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
CommandResult debug_targets(Session& s, const CommandArgs& a) {
    const std::string given = a.str("dir");
    std::string dir, error;
    if (!given.empty() && !caller_path(s, "dir", given, Reach::Read, dir, error)) return CommandResult::fail(error);
    std::vector<debug::Target> targets;
    if (!debug::list_targets(dir.empty() ? debug::discovery_directory() : platform::normalize(dir), targets, error)) return CommandResult::fail(error);
    return CommandResult::success(debug::targets_json(targets));
}

constexpr CommandParam kTargets[] = {{"dir", "string", "the discovery directory (default: the debug channel's, or JAGE_DEBUG_DIR)", false}};
}  // namespace
void link_debug_editor_commands() noexcept {}
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("debug.targets", "Debug Targets", "Debug", "", "lists the live debug targets of this user with their hello, and the discovery files that are not trusted", jage::editor::kTargets, &jage::editor::debug_targets, false, false, false, None);
