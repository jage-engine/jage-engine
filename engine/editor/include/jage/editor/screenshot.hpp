#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"

// The picture a person takes of the Scene view or the Game View (manual 14, "Taking a picture").
namespace jage::ui { class Element; }
namespace jage::editor {
class Session;
struct CommandArgs;
struct CommandResult;

// `name` as a part of a file name on every system: letters, digits, '-', '_' and UTF-8 stay, everything else is a '-'.
[[nodiscard]] std::string picture_name_part(std::string_view name);
// The camera button and the arrow with the picture's choices, in the bar of `view` ("scene" or "game").
void add_picture_buttons(Session& s, ui::Element& bar, std::string_view view);
void add_picture_settings(Session& s, ui::Element& root);  // the Settings panel's row: the folder, Choose and Reset
// The folder of this project's pictures: JAGE/<project> in the person's pictures folder, <project> in a chosen one.
[[nodiscard]] std::string picture_folder(Session& s);
// Takes the pictures whose view has all it shows by now; between two frames. True while others wait on.
[[nodiscard]] bool take_due_pictures(Session& s);
// For a command that writes a picture (`out`) of the view "scene" or "game" it has just drawn: in a window that still loads what the picture shows,
// the answer that comes later. `run` runs again once nothing is missing, 30 s later at the latest, and the frames go on. None: take it now.
[[nodiscard]] std::optional<CommandResult> picture_later(Session& s, std::string_view view, const CommandArgs& a, CommandResult (*run)(Session&, const CommandArgs&));
// `lacks` in the answer and a Warning when the picture just taken lacks something.
void say_lacks(Session& s, std::string_view view, core::json::Object& answer);
// The file the Console entry `sequence` names when it is the note of the last picture, else empty.
[[nodiscard]] std::string picture_of_note(Session& s, std::uint64_t sequence);

}  // namespace jage::editor
