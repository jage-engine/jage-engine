// The dialog front end: scripted answers, the no-window answers and the record, then the backend's native dialog.
#include <atomic>
#include <deque>
#include <mutex>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/start_window.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

struct State {
    std::mutex mutex;
    std::deque<DialogAnswer> answers;
    DialogRecord last;
};

State& state() {
    static State s;
    return s;
}

void record(std::string_view kind, std::string_view title, std::string_view text, bool shown, MessageResult by_return = MessageResult::Ok) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    s.last = DialogRecord{std::string(kind), std::string(title), std::string(text), shown, by_return};
}

bool take_answer(DialogAnswer& out) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (s.answers.empty()) return false;
    out = std::move(s.answers.front());
    s.answers.pop_front();
    return true;
}

// A dialog nobody can answer is reported, not shown.
void report_unshown(std::string_view kind, std::string_view title, std::string_view text, core::Severity severity) {
    std::string line = "no dialog window (";
    line += kind;
    line += "): ";
    line += title;
    if (!text.empty()) { line += ": "; line += text; }
    core::emit(severity, "platform", line);
}

std::atomic<bool> g_native_dialogs{true};
std::atomic<std::int64_t> g_box_closed{0};

bool windowless() { return batch_mode() || !g_native_dialogs.load(std::memory_order_acquire); }

core::Severity severity_of(MessageKind k) {
    return k == MessageKind::Error ? core::Severity::Error : k == MessageKind::Warning ? core::Severity::Warning : core::Severity::Info;
}

constexpr std::string_view kKindNames[] = {"open", "save", "folder"};
std::string_view kind_name(FileDialogKind k) noexcept { return kKindNames[static_cast<std::size_t>(k)]; }

// The hooks and whether a question of theirs is open: the polling thread's.
backend::FileDialogHooks g_hooks;
bool g_asking = false;

FileDialogState native_file_dialog(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out) {
    std::string one;
    const backend::DialogOutcome outcome = kind == FileDialogKind::Open   ? backend::native_open_file(desc, out)
                                           : kind == FileDialogKind::Save ? backend::native_save_file(desc, one)
                                                                          : backend::native_pick_folder(desc, one);
    if (outcome == backend::DialogOutcome::Unavailable) return FileDialogState::Unavailable;
    if (outcome == backend::DialogOutcome::Cancelled) return FileDialogState::Cancelled;
    if (kind != FileDialogKind::Open) out.assign(1, std::move(one));
    return FileDialogState::Answered;
}

// A scripted answer, then no window where none may open, then `native`.
template <typename Native>
FileDialogState ask(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out, Native native) {
    out.clear();
    DialogAnswer answer;
    if (take_answer(answer)) {
        record(kind_name(kind), desc.title, desc.default_name, false);
        if (!answer.accepted || answer.paths.empty()) return FileDialogState::Cancelled;
        out = std::move(answer.paths);
        if ((kind != FileDialogKind::Open || !desc.multiple) && out.size() > 1) out.resize(1);
        return FileDialogState::Answered;
    }
    if (windowless()) {
        record(kind_name(kind), desc.title, desc.default_name, false);
        report_unshown(kind_name(kind), desc.title, "", core::Severity::Info);
        return FileDialogState::Cancelled;
    }
    close_start_window();
    const FileDialogState state = native(kind, desc, out);
    record(kind_name(kind), desc.title, desc.default_name, state != FileDialogState::Unavailable);
    return state;
}

bool ask_and_wait(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out) {
    const FileDialogState state = ask(kind, desc, out, &native_file_dialog);
    if (state == FileDialogState::Unavailable) report_unshown(kind_name(kind), desc.title, "", core::Severity::Info);
    return state == FileDialogState::Answered;
}
bool ask_for_one(FileDialogKind kind, const FileDialogDesc& desc, std::string& out) {
    out.clear();
    std::vector<std::string> paths;
    if (!ask_and_wait(kind, desc, paths) || paths.empty()) return false;
    out = std::move(paths.front());
    return true;
}

}  // namespace

bool open_file_dialog(const FileDialogDesc& desc, std::vector<std::string>& out) { return ask_and_wait(FileDialogKind::Open, desc, out); }
bool save_file_dialog(const FileDialogDesc& desc, std::string& out) { return ask_for_one(FileDialogKind::Save, desc, out); }
bool pick_folder_dialog(const FileDialogDesc& desc, std::string& out) { return ask_for_one(FileDialogKind::Folder, desc, out); }

void backend::set_file_dialog_hooks(const FileDialogHooks& hooks) noexcept {
    end_file_dialog();
    g_hooks = hooks;
}
backend::FileDialogHooks backend::file_dialog_hooks() noexcept { return g_hooks; }

FileDialogState begin_file_dialog(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out) {
    out.clear();
    if (g_asking) return FileDialogState::Cancelled;
    const FileDialogState state = ask(kind, desc, out, g_hooks.begin != nullptr ? g_hooks.begin : &native_file_dialog);
    g_asking = state == FileDialogState::Open;
    return state;
}

FileDialogState poll_file_dialog(std::vector<std::string>& out) {
    out.clear();
    if (!g_asking) return FileDialogState::Cancelled;
    const FileDialogState state = g_hooks.poll != nullptr ? g_hooks.poll(out) : FileDialogState::Cancelled;
    g_asking = state == FileDialogState::Open;
    return state;
}

void end_file_dialog() noexcept {
    if (std::exchange(g_asking, false) && g_hooks.end != nullptr) g_hooks.end();
}

MessageResult message_box(const MessageBoxDesc& desc) {
    DialogAnswer answer;
    if (take_answer(answer)) {
        record("message", desc.title, desc.text, false, default_answer(desc));
        g_box_closed.store(monotonic_ns(), std::memory_order_relaxed);
        return answer.accepted ? answer.result : safe_answer(desc.buttons);
    }
    if (!windowless()) {
        MessageResult result = MessageResult::Ok;
        close_start_window();
        if (backend::native_message_box(desc, false, result)) {
            record("message", desc.title, desc.text, true, default_answer(desc));
            g_box_closed.store(monotonic_ns(), std::memory_order_relaxed);
            return result;
        }
    }
    record("message", desc.title, desc.text, false, default_answer(desc));
    report_unshown("message", desc.title, desc.text, severity_of(desc.kind));
    return safe_answer(desc.buttons);
}

std::int64_t message_box_closed_ns() noexcept { return g_box_closed.load(std::memory_order_relaxed); }

bool fatal_message_box(std::string_view title, std::string_view text) {
    DialogAnswer answer;
    if (take_answer(answer)) {
        record("fatal", title, text, false);
        return true;
    }
    if (!windowless()) {
        MessageBoxDesc desc;
        desc.title = title;
        desc.text = text;
        desc.kind = MessageKind::Error;
        MessageResult unused = MessageResult::Ok;
        close_start_window();
        if (backend::native_message_box(desc, true, unused)) {
            record("fatal", title, text, true);
            return true;
        }
    }
    record("fatal", title, text, false);
    report_unshown("fatal", title, text, core::Severity::Error);
    return false;
}

void set_native_dialogs(bool allowed) noexcept { g_native_dialogs.store(allowed, std::memory_order_release); }

void queue_dialog_answer(DialogAnswer answer) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    s.answers.push_back(std::move(answer));
}

void clear_dialog_answers() noexcept {
    State& s = state();
    std::lock_guard lock(s.mutex);
    s.answers.clear();
}

std::size_t dialog_answers_pending() noexcept {
    State& s = state();
    std::lock_guard lock(s.mutex);
    return s.answers.size();
}

DialogRecord last_dialog() {
    State& s = state();
    std::lock_guard lock(s.mutex);
    return s.last;
}

}  // namespace jage::platform
