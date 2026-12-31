#pragma once
#include <optional>
#include "jage/editor/commands.hpp"

namespace jage::editor {

// None for a command that only asks, shows or moves the view. Every command that records has an answer (ctest editor.commands).
[[nodiscard]] std::optional<UndoAnswer> undo_answer(const EditorCommand& command) noexcept;

}  // namespace jage::editor
