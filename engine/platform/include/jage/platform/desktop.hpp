#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/window.hpp"

JAGE_FP_STRICT_BEGIN

// The desktop around a program: the trash, the file manager and files dragged into and out of a window (manual 04, "Desktop").
namespace jage::platform {

// Moves a file or a folder to the system's trash. `trashed` gets its place there, empty where the system does not say (Windows).
// False, with the file in its place, where it has no trash: nothing is ever deleted for good.
[[nodiscard]] bool move_to_trash(std::string_view path, std::string* trashed, std::string& error);
// Tests: a folder that stands in for the trash of this process; empty gives the system's back.
void set_trash_folder(std::string_view folder);

// Shows the file selected in Finder or Explorer; elsewhere its folder opens.
[[nodiscard]] bool reveal_in_file_manager(std::string_view path, std::string& error);
[[nodiscard]] std::string_view file_manager_name() noexcept;  // "Finder", "Explorer", "File Manager"

// What opened a text file: the program's name, empty where the system does not say it.
struct TextOpened {
    std::string program;
    bool text_editor = false;  // the system's text editor, since no program is set for the file's type
};
// A text file in the program the system starts for its type, else in the system's text editor: Notepad, TextEdit, on Linux the program for
// plain text. Batch mode opens none.
[[nodiscard]] bool open_text_file(std::string_view path, TextOpened& by, std::string& error);
// Tests: what opens in place of the system, asked for the type's program first (`text_editor` false), then for the text editor; null gives the system's back.
using TextOpener = std::function<bool(const std::string& path, bool text_editor, std::string& program)>;
void set_text_opener(TextOpener stand_in);

// Files dragged in from other programs arrive as FileDragMove, FileDragLeave and FileDrop with the pointer in window points. A window
// takes part once set; Refuse and Accept choose the pointer the other program shows, and only an accepted drag is dropped.
enum class FileDrops : std::uint8_t { Off, Refuse, Accept };
void set_file_drops(WindowId window, FileDrops mode);
// The files of the drag over a window, then of its drop, as absolute paths with forward slashes.
[[nodiscard]] std::vector<std::string> dragged_files();
void set_dragged_files(std::vector<std::string> files);  // the window systems, and tests that send the events themselves

// Files dragged out of a window into other programs, which take a copy and leave the files where they are; a file below a listed folder goes
// with its folder. Called on the window's thread while the left button is held; the drag ends with that button's MouseUp for the window.
[[nodiscard]] bool drag_files_out(WindowId window, const std::vector<std::string>& files, std::string& error);
// Tests: what takes the drags in place of the system, with the files as the system would get them; null gives the system's back.
using FileDragOut = std::function<bool(WindowId window, const std::vector<std::string>& files, std::string& error)>;
void set_file_drag_out(FileDragOut stand_in);

// A point in a window's points to the screen's and back, to follow a drag from one window into another; false without a window system.
[[nodiscard]] bool window_to_screen(WindowId window, float& x, float& y);
[[nodiscard]] bool screen_to_window(WindowId window, float& x, float& y);

namespace backend {
[[nodiscard]] bool native_trash(std::string_view path, std::string* trashed, std::string& error);
[[nodiscard]] bool native_reveal(std::string_view path, std::string& error);
[[nodiscard]] bool native_open_text(std::string_view path, bool text_editor, std::string& program);
[[nodiscard]] bool native_drag_files_out(WindowId window, const std::vector<std::string>& files, std::string& error);
}  // namespace backend

}  // namespace jage::platform

JAGE_FP_STRICT_END
