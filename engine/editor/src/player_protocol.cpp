#include "jage/editor/commands.hpp"
#include "jage/player/protocol.hpp"

namespace jage::editor {
namespace {

CommandResult protocol_summary(Session& s, const CommandArgs& args) {
    core::json::Value summary;
    std::string file = args.str("file"), error;
    if (const std::string given = file; !given.empty() && !caller_path(s, "file", given, Reach::Read, file, error)) return CommandResult::fail(error);
    if (!player::read_protocol_summary(file, summary, error)) return CommandResult::fail(error);
    return CommandResult::success(std::move(summary));
}

constexpr CommandParam kProtocol[] = {{"file", "string", "the player run protocol CSV to read", true}};

}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("player.protocol.summary", "Read Run Protocol", "Play", "", "reads interval counts and the final summary from a player run protocol, including incomplete runs", jage::editor::kProtocol, &jage::editor::protocol_summary, false, false, false, None);
