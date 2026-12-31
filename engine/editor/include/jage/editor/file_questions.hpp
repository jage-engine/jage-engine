#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/platform/dialog.hpp"

namespace jage::editor {

class Panel;
class Session;

// A person's question for files or a folder: the desktop's chooser, and the editor's own list where the desktop has none (manual 14, "Choosing files").
using FilesChosen = std::function<void(Session&, const std::vector<std::string>& paths)>;
// One question at a time. `then` runs at once where the system's chooser blocks, else in a later frame; never after a cancel or once another project is open.
void ask_files(Session& s, platform::FileDialogKind kind, const platform::FileDialogDesc& desc, FilesChosen then);
[[nodiscard]] bool files_asked(const Session& s);

// The shell's part. Once a frame: runs `then` of an answered question, and true when the editor's own list opens now.
[[nodiscard]] bool advance_file_question(Session& s);
void file_list_closed(Session& s);    // the own list is gone: without a choice the question ends
void end_file_question(Session& s);
[[nodiscard]] std::unique_ptr<Panel> make_files_panel();

}  // namespace jage::editor
