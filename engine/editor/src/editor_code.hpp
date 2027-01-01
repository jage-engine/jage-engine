#pragma once
#include "jage/editor/session.hpp"
#include "jage/editor/menus.hpp"

namespace jage::editor {

// The last answer of the managed table. Reading a panel or listing tools never enters project code.
struct EditorCode final : CommandState {
    std::string path;
    std::uint64_t loads = 0, revision = 0;
    std::int64_t reload_ns = 0;
    std::int32_t active = 0, previous = 0;
    std::optional<bool> collected;
    core::json::Array entries, disabled;
    struct Command {
        core::json::Value schema;
        std::vector<CommandParam> params;
        std::vector<std::string> hints;
        std::vector<CommandAsk> asks;
    };
    std::vector<std::unique_ptr<Command>> commands;
    std::vector<EditorCommand> table;
    void update_commands(Session& s);
    [[nodiscard]] CommandResult invoke(Session& s, std::string_view action, core::json::Object args);
    [[nodiscard]] core::json::Value list(const Session& s) const;
    void collection(std::int32_t handle, bool done);
};

EditorCode& editor_code(Session& s);
bool prepare_editor_code(std::string& error);

}  // namespace jage::editor
