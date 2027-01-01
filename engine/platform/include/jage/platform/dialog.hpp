#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform {

// Native dialogs; in batch mode or with an answer queued none opens, and the call is recorded in `last_dialog`.

// A file type filter: a label and its extensions without dots, comma separated ("png,jpg").
struct FileFilter {
    std::string_view label;
    std::string_view extensions;
};

struct FileDialogDesc {
    std::string_view title;
    std::string_view directory;     // where it opens, empty: the system's choice
    std::string_view default_name;  // save: the suggested file name
    std::span<const FileFilter> filters;
    bool multiple = false;          // open: more than one file
    WindowId parent = 0;            // the window it sits on, 0: none
};

// True with the chosen paths (UTF-8, forward slashes); false when the user cancelled or no dialog could open.
[[nodiscard]] bool open_file_dialog(const FileDialogDesc& desc, std::vector<std::string>& out);
[[nodiscard]] bool save_file_dialog(const FileDialogDesc& desc, std::string& out);
[[nodiscard]] bool pick_folder_dialog(const FileDialogDesc& desc, std::string& out);

// The same question for a window that goes on drawing: one at a time, asked and polled by the thread that polls the window events.
// Where the system's dialog blocks (macOS, Windows), begin returns with the answer; on Linux it stays Open until poll says how it ended.
enum class FileDialogKind : std::uint8_t { Open, Save, Folder };
// Unavailable: the desktop has no chooser that runs, so the program draws its own.
enum class FileDialogState : std::uint8_t { Open, Answered, Cancelled, Unavailable };
[[nodiscard]] FileDialogState begin_file_dialog(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out);
[[nodiscard]] FileDialogState poll_file_dialog(std::vector<std::string>& out);
void end_file_dialog() noexcept;  // drops the question and closes its chooser

enum class MessageKind : std::uint8_t { Info, Warning, Error, Question };
enum class MessageButtons : std::uint8_t { Ok, OkCancel, YesNo, YesNoCancel, RetryCancel, SaveChanges, Recover, Reload, ProjectPin };
// What the Yes and No answers of a ProjectPin box are called on this system.
#if defined(_WIN32)
inline constexpr std::string_view kProjectPinUpdate = "Yes", kProjectPinOpen = "No";
#else
inline constexpr std::string_view kProjectPinUpdate = "Update", kProjectPinOpen = "Open with its engine";
#endif
enum class MessageResult : std::uint8_t { Ok, Cancel, Yes, No, Retry };

// What the buttons for the answers Yes, No and Cancel are called; empty for a box with the system's own names.
struct ButtonNames { std::string_view yes, no, cancel; };
[[nodiscard]] constexpr ButtonNames button_names(MessageButtons b) noexcept {
    switch (b) {
        case MessageButtons::SaveChanges: return {"Save", "Don't Save", "Cancel"};
        case MessageButtons::Recover: return {"Recover", "Discard", "Later"};
        case MessageButtons::Reload: return {"Reload", "Keep Mine", "Cancel"};
        case MessageButtons::ProjectPin: return {kProjectPinUpdate, kProjectPinOpen, "Cancel"};
        default: return {};
    }
}

struct MessageBoxDesc {
    std::string_view title;
    std::string_view text;
    MessageKind kind = MessageKind::Info;
    MessageButtons buttons = MessageButtons::Ok;
    WindowId parent = 0;
    bool safe_default = false;  // Return answers safe_answer instead of the first button: for a box that may open while a person types
};

// What closing the box answers, and what message_box answers with nothing to show.
[[nodiscard]] constexpr MessageResult safe_answer(MessageButtons b) noexcept {
    return b == MessageButtons::Ok ? MessageResult::Ok : b == MessageButtons::YesNo ? MessageResult::No : MessageResult::Cancel;
}
// What the Return key answers: the default button's result.
[[nodiscard]] constexpr MessageResult default_answer(const MessageBoxDesc& d) noexcept {
    if (d.safe_default) return safe_answer(d.buttons);
    if (d.buttons == MessageButtons::Ok || d.buttons == MessageButtons::OkCancel) return MessageResult::Ok;
    return d.buttons == MessageButtons::RetryCancel ? MessageResult::Retry : MessageResult::Yes;
}

// Blocks until a button is pressed; closing answers safe_answer, as does a process that can show nothing.
[[nodiscard]] MessageResult message_box(const MessageBoxDesc& desc);
// When the newest message box closed (monotonic_ns), 0 before the first: the focus it gives back is no return from another program.
[[nodiscard]] std::int64_t message_box_closed_ns() noexcept;

// The fatal-exit box, needs no init() or window; false when nothing could be shown (the caller writes stderr and the log).
[[nodiscard]] bool fatal_message_box(std::string_view title, std::string_view text);

// Scripted dialogs for tests and agents: queued answers are returned in order, one per dialog, and nothing opens.
struct DialogAnswer {
    bool accepted = true;                  // false: the user cancelled
    std::vector<std::string> paths;        // open, save and folder dialogs
    MessageResult result = MessageResult::Ok;  // message boxes
};
void queue_dialog_answer(DialogAnswer answer);
// Off: no native dialog opens in this process, as in batch mode; test executables turn it off unless their run declares windows.
void set_native_dialogs(bool allowed) noexcept;
void clear_dialog_answers() noexcept;
[[nodiscard]] std::size_t dialog_answers_pending() noexcept;

// The newest dialog asked for: kind "open", "save", "folder", "message" or "fatal"; `shown` says a native window opened.
struct DialogRecord {
    std::string kind, title, text;
    bool shown = false;
    MessageResult default_answer = MessageResult::Ok;  // a message box: what Return answers
};
[[nodiscard]] DialogRecord last_dialog();

}  // namespace jage::platform
