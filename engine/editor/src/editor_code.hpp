#pragma once
#include "jage/editor/session.hpp"
#include "jage/editor/menus.hpp"
#include "jage/ui/stylesheet.hpp"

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
    struct Section {
        std::string scope;
        std::uint64_t opened = 0;
        std::vector<std::string> paths;
        std::vector<scene::LocalId> selection;
        std::uint64_t version = 0;
        bool live = false;
        core::json::Array rows;
        std::vector<ui::Stylesheet> styles;
    };
    std::map<std::string, Section> sections;
    [[nodiscard]] CommandResult invoke(Session& s, std::string_view action, core::json::Object args);
    [[nodiscard]] core::json::Value list(const Session& s) const;
    void collection(std::int32_t handle, bool done);
};

EditorCode& editor_code(Session& s);
bool prepare_editor_code(std::string& error);

}  // namespace jage::editor
