// The shared part of desktop.hpp: the stand-in trash of tests, the file manager and the files of the running drag.
#include "jage/platform/desktop.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

#include "jage/platform/file.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"

namespace jage::platform {
namespace {
std::mutex g_mutex;
std::string g_trash;
std::vector<std::string> g_dragged;
FileDragOut g_drag_out;
TextOpener g_text_opener;
}  // namespace

void set_trash_folder(std::string_view folder) { const std::lock_guard lock(g_mutex); g_trash = std::string(folder); }

bool move_to_trash(std::string_view path, std::string* trashed, std::string& error) {
    if (trashed != nullptr) trashed->clear();
    if (!exists(path)) { error = "no " + std::string(path); return false; }
    std::string stand_in;
    { const std::lock_guard lock(g_mutex); stand_in = g_trash; }
    if (stand_in.empty()) {
        if (batch_mode()) { error = "batch mode moves nothing to the trash"; return false; }
        return backend::native_trash(path, trashed, error);
    }
    if (!create_directories(stand_in)) { error = "cannot make " + stand_in; return false; }
    std::string to;
    for (int n = 0; to.empty() || exists(to); ++n) to = join(stand_in, std::to_string(n) + "-" + std::string(file_name(path)));
    if (!rename(path, to, &error)) return false;
    if (trashed != nullptr) *trashed = to;
    return true;
}

bool reveal_in_file_manager(std::string_view path, std::string& error) {
    if (!exists(path)) { error = "no " + std::string(path); return false; }
    if (batch_mode()) { error = "batch mode opens no window"; return false; }
    return backend::native_reveal(path, error);
}

void set_text_opener(TextOpener stand_in) { const std::lock_guard lock(g_mutex); g_text_opener = std::move(stand_in); }

bool open_text_file(std::string_view path, TextOpened& by, std::string& error) {
    by = TextOpened{};
    if (!exists(path) || is_directory(path)) { error = "no file " + std::string(path); return false; }
    TextOpener stand_in;
    { const std::lock_guard lock(g_mutex); stand_in = g_text_opener; }
    if (!stand_in && batch_mode()) { error = "batch mode opens no window"; return false; }
    if (!stand_in && detail::refused_default_app(path)) { error = "an MCP call opens nothing in the default application"; return false; }
    for (const bool text_editor : {false, true}) {
        by = TextOpened{{}, text_editor};
        if (stand_in ? stand_in(std::string(path), text_editor, by.program) : backend::native_open_text(path, text_editor, by.program)) return true;
    }
    by = TextOpened{};
    error = "the system opens no program for " + std::string(path);
    return false;
}

std::vector<std::string> dragged_files() { const std::lock_guard lock(g_mutex); return g_dragged; }
void set_dragged_files(std::vector<std::string> files) { const std::lock_guard lock(g_mutex); g_dragged = std::move(files); }

void set_file_drag_out(FileDragOut stand_in) { const std::lock_guard lock(g_mutex); g_drag_out = std::move(stand_in); }

bool drag_files_out(WindowId window, const std::vector<std::string>& files, std::string& error) {
    std::vector<std::string> whole;
    for (const std::string& given : files) {
        const std::string f = normalize(given);
        if (!is_absolute(f) || !exists(f)) { error = "no " + given; return false; }
        const auto below = [&f](const std::string& folder) { return f.size() > folder.size() && f.starts_with(folder) && f[folder.size()] == '/'; };
        if (std::find(whole.begin(), whole.end(), f) != whole.end() || std::any_of(files.begin(), files.end(), [&](const std::string& other) { return below(normalize(other)); })) continue;
        whole.push_back(f);
    }
    if (whole.empty()) { error = "no files to drag"; return false; }
    FileDragOut stand_in;
    { const std::lock_guard lock(g_mutex); stand_in = g_drag_out; }
    if (stand_in) return stand_in(window, whole, error);
    if (batch_mode()) { error = "batch mode drags nothing"; return false; }
    return backend::native_drag_files_out(window, whole, error);
}

}  // namespace jage::platform
