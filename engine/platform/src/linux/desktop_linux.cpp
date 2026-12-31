// Linux backend of desktop.hpp: xdg-open for the file's folder, the desktop's programs for text.
#include <cstdio>
#include <ctime>
#include <unistd.h>
#include <sys/stat.h>
#include <string>

#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform {
namespace backend {
namespace {
std::string escaped(std::string_view path) {
    std::string out;
    for (const char c : path) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) { out.push_back(c); continue; }
        char hex[4];
        std::snprintf(hex, sizeof hex, "%%%02X", static_cast<unsigned>(static_cast<unsigned char>(c)));
        out += hex;
    }
    return out;
}
// Into one trash folder; `named` is the path its note holds.
bool into_trash(std::string_view path, const std::string& trash, std::string_view named, std::string* trashed, std::string& error) {
    const std::string files = join(trash, "files"), info = join(trash, "info");
    if (!create_directories(files) || !create_directories(info)) { error = "cannot make the trash " + trash; return false; }
    const std::string name(file_name(path));
    std::string as = name;
    for (int n = 2; exists(join(files, as)) || exists(join(info, as + ".trashinfo")); ++n) as = name + "." + std::to_string(n);
    const time_t now = ::time(nullptr);
    tm t{};
    ::localtime_r(&now, &t);
    char date[32];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &t);
    const std::string note = join(info, as + ".trashinfo"), to = join(files, as);
    if (!write_text(note, "[Trash Info]\nPath=" + escaped(named) + "\nDeletionDate=" + date + "\n")) { error = "cannot write " + note; return false; }
    if (!rename_new(path, to, nullptr, &error)) { (void)remove_file(note); error = "cannot move into the trash " + trash + ": " + error; return false; }
    if (trashed != nullptr) *trashed = to;
    return true;
}
// The first line xdg-mime answers, empty when it has none.
std::string mime_query(std::string_view what, std::string_view of) {
    ProcessResult r;
    const std::string_view args[] = {"query", what, of};
    if (!run_process(ProgramClass::Toolchain, "xdg-mime", args, r) || r.exit_code != 0) return {};
    return r.stdout_text.substr(0, r.stdout_text.find('\n'));
}
bool device_of(const std::string& path, dev_t& out) { struct stat s {}; if (::lstat(path.c_str(), &s) != 0) return false; out = s.st_dev; return true; }
}  // namespace

bool native_trash(std::string_view path, std::string* trashed, std::string& error) {
    std::string data, home;
    if (!get_env("XDG_DATA_HOME", data) || data.empty()) {
        if (!get_env("HOME", home) || home.empty()) { error = "no home folder, so no trash"; return false; }
        data = join(home, ".local/share");
    }
    if (!create_directories(data)) { error = "cannot make " + data; return false; }
    dev_t file{}, own{}, up{};
    if (!device_of(std::string(path), file)) { error = "is not there"; return false; }
    if (device_of(data, own) && own == file) return into_trash(path, join(data, "Trash"), path, trashed, error);
    // another volume has its own, named after the user, at its top; the note there holds the path below that
    std::string top(parent_path(path));
    while (top.size() > 1 && device_of(std::string(parent_path(top)), up) && up == file) top = std::string(parent_path(top));
    const std::string_view below = path.substr(top.size() == 1 ? 1 : top.size() + 1);
    return into_trash(path, join(top, ".Trash-" + std::to_string(::getuid())), below, trashed, error);
}

bool native_reveal(std::string_view path, std::string& error) {
    if (open_in_default_app(parent_path(path))) return true;
    error = "xdg-open did not open " + std::string(parent_path(path));
    return false;
}
bool native_open_text(std::string_view path, bool text_editor, std::string& program) {
    const std::string type = text_editor ? std::string("text/plain") : mime_query("filetype", path);
    program = type.empty() ? std::string() : mime_query("default", type);
    if (program.ends_with(".desktop")) program.resize(program.size() - std::string_view(".desktop").size());
    if (program.empty()) return false;
    // detached, since xdg-open waits for the program where no desktop environment runs
    const std::string_view named[] = {program, path}, plain[] = {path};
    if (text_editor && launch_detached(ProgramClass::UserSetting, "gtk-launch", named) != 0) return true;
    return launch_detached(ProgramClass::UserSetting, "xdg-open", plain) != 0;
}
bool native_drag_files_out(WindowId, const std::vector<std::string>&, std::string& error) { error = "no window system here to drag files through"; return false; }
}  // namespace backend
std::string_view file_manager_name() noexcept { return "File Manager"; }
bool window_to_screen(WindowId, float&, float&) { return false; }
bool screen_to_window(WindowId, float&, float&) { return false; }
}  // namespace jage::platform
