#pragma once
#include "jage/editor/session.hpp"

namespace jage::editor {

// The last answer of the managed table. Reading a panel or listing tools never enters project code.
struct EditorCode final : CommandState {
    std::string path;
    std::uint64_t loads = 0, revision = 0;
    std::int64_t reload_ns = 0;
    std::int32_t active = 0, previous = 0;
    std::optional<bool> collected;
    core::json::Array entries, disabled;
    [[nodiscard]] CommandResult invoke(Session& s, std::string_view action, core::json::Object args);
    [[nodiscard]] core::json::Value list(const Session& s) const;
    void collection(std::int32_t handle, bool done);
};

EditorCode& editor_code(Session& s);
bool prepare_editor_code(std::string& error);

}  // namespace jage::editor
