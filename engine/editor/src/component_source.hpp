// The way from a component's card to the C# that declares it (manual 14, "Edit in VS Code").
#pragma once

#include <string>
#include <string_view>

#include "jage/editor/session.hpp"

namespace jage::editor {

// Whether the project's last script build found the type in the game's own code; a type of the engine or of a package is not there.
[[nodiscard]] bool has_component_source(Session& s, std::string_view type);
// The file and line that declare the type now: the build's file read again. False with `error` when the file or the type in it is gone.
[[nodiscard]] bool find_component_source(Session& s, std::string_view type, std::string& file, int& line, std::string& error);
// The code editor script.open starts, as a button names it: "VS Code", "Zed", "Code Editor" for the system's program.
[[nodiscard]] std::string code_editor_label(Session& s);
[[nodiscard]] std::string edit_source_label(Session& s);  // "Edit in VS Code"

}  // namespace jage::editor
