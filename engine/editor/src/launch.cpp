// The one launcher of the programs the editor starts for a person, and the MCP rule on them (manual 14, "Programs a command starts").
#include "jage/editor/launch.hpp"

#include <algorithm>
#include <memory>
#include <span>

#include "jage/core/diagnostics.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {

constinit thread_local std::uint64_t t_refusals = 0;

std::string& last_refusal() {
    thread_local std::string text;
    return text;
}

std::string refused(std::string why) {
    core::emit(core::Severity::Warning, "editor", why);
    last_refusal() = why;
    ++t_refusals;
    return why;
}

// `full` below the project, the folder itself included
bool below_project(const platform::ResolvedRoot* root, std::string_view full, std::string& checked, std::string& error) {
    if (root == nullptr) { error = "no project is open"; return false; }
    std::string relative;
    return root->relative_of(full, relative, error) && root->inside(relative, checked, error, platform::FolderItself::Allowed);
}

// what each system's opener runs as a program rather than opens as a document; Windows adds what PATHEXT lists
constexpr std::string_view kWindowsRuns[] = {".appref-ms", ".application", ".bat", ".chm", ".cmd", ".com", ".cpl", ".deskthemepack", ".diagcab", ".exe",
                                             ".gadget", ".hta", ".jar", ".js", ".jse", ".library-ms", ".lnk", ".msc", ".msh", ".msi", ".msp", ".pif",
                                             ".ps1", ".psm1", ".py", ".pyw", ".pyz", ".pyzw", ".reg", ".scf", ".scr", ".search-ms", ".searchconnector-ms",
                                             ".settingcontent-ms", ".theme", ".themepack", ".url", ".vb", ".vbe", ".vbs", ".ws", ".wsc", ".wsf", ".wsh"};
constexpr std::string_view kMacRuns[] = {".action", ".app", ".applescript", ".command", ".fileloc", ".inetloc", ".jar", ".mpkg", ".pkg", ".prefpane",
                                         ".py", ".saver", ".scpt", ".scptd", ".term", ".terminal", ".tool", ".webloc", ".workflow"};
constexpr std::string_view kLinuxRuns[] = {".appimage", ".bat", ".com", ".desktop", ".exe", ".jar", ".msi"};
#if defined(_WIN32)
constexpr OpenerSystem kHostOpener = OpenerSystem::Windows;
#elif defined(__APPLE__)
constexpr OpenerSystem kHostOpener = OpenerSystem::MacOS;
#else
constexpr OpenerSystem kHostOpener = OpenerSystem::Linux;
#endif

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// the file name's last suffix in lower case, ".app"; `as_run` on Windows of the name Windows runs: a stream and trailing dots and spaces dropped
std::string lower_suffix(std::string_view path, bool windows, bool as_run = true) {
    while (!path.empty() && (path.back() == '/' || (windows && path.back() == '\\'))) path.remove_suffix(1);
    const std::size_t slash = windows ? path.find_last_of("\\/") : path.find_last_of('/');
    const std::size_t name = slash == std::string_view::npos ? 0 : slash + 1;
    if (windows && as_run) {
        std::size_t stream = path.find(':', name);
        if (slash == std::string_view::npos && stream == 1) stream = path.find(':', 2);  // a drive: C:x.bat
        path = path.substr(0, std::min(stream, path.size()));
        while (path.size() > name && (path.back() == '.' || path.back() == ' ')) path.remove_suffix(1);
    }
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos || dot < name) return {};
    std::string suffix(path.substr(dot));
    for (char& c : suffix) c = lower(c);
    return suffix;
}

// the first bytes of what `resolved` names, read through the project's folder handles, or its own folder's outside the project
bool read_head(const platform::ResolvedRoot* root, const std::string& resolved, std::uint64_t bytes, std::vector<std::uint8_t>& head) {
    std::string relative, error;
    const bool below = root != nullptr && root->relative_of(resolved, relative, error) && !relative.empty();
    return below ? platform::read_file_below(root->resolved(), relative, bytes, head, platform::BelowRead::Head)
                 : platform::read_file_below(platform::parent_path(resolved), platform::file_name(resolved), bytes, head, platform::BelowRead::Head);
}

bool shebang(const platform::ResolvedRoot* root, const std::string& resolved) {
    std::vector<std::uint8_t> head;
    return read_head(root, resolved, 2, head) && head.size() == 2 && head[0] == '#' && head[1] == '!';
}

// a file a text editor shows: no zero byte in its first 64 KiB, or the mark of UTF-16
bool text_file(const platform::ResolvedRoot* root, const std::string& file) {
    std::vector<std::uint8_t> head;
    const std::string resolved = platform::resolved_path(file);
    if (resolved.empty() || !platform::is_regular_file(resolved) || !read_head(root, resolved, std::uint64_t{64} * 1024, head)) return false;
    if (head.size() >= 2 && ((head[0] == 0xFF && head[1] == 0xFE) || (head[0] == 0xFE && head[1] == 0xFF))) return true;
    return std::find(head.begin(), head.end(), std::uint8_t{0}) == head.end();
}

// no suffix an opener types it by: none, a dot only at the name's start (.profile) or only at its end
bool suffixless(std::string_view file) {
    const std::string suffix = lower_suffix(file, false);
    return suffix.size() <= 1 || suffix.size() == platform::file_name(file).size();
}

// why the host's opener would run `file` as a program, empty when it opens it as a document
std::string runs_as_program(const platform::ResolvedRoot* root, const std::string& file) {
    std::string pathext;
    if constexpr (kHostOpener == OpenerSystem::Windows) (void)platform::get_env("PATHEXT", pathext);
    const std::string resolved = platform::resolved_path(file);
    for (const std::string& name : {file, resolved})
        if (std::string type = program_type(name, kHostOpener, pathext); !type.empty()) return "a " + type + " file";
    // a known suffix with the bit opens by its type, as every file of an exFAT, FAT, NTFS or SMB volume has the bit there
    if (platform::is_directory(file) || !platform::is_executable(file)) return {};
    if (suffixless(file) || (!resolved.empty() && suffixless(resolved))) return "a file with the executable bit and no suffix";
    if (shebang(root, resolved.empty() ? file : resolved)) return "a file with the executable bit and a #! line";
    return {};
}

std::string refusal(const platform::ResolvedRoot* root, const ToolStart& start) {
#if defined(_WIN32)
    // cmd.exe reads a batch file's arguments again by rules of its own, so a file name could become a command
    if (!start.program.empty() && batch_program(start.program))
        return refused(start.tool + " " + platform::detail::quoted(start.program) + " is a batch file, which the editor does not start: cmd.exe reads its arguments again by rules of its own");
#endif
    if (!mcp_call()) {
        if (start.from != ToolProgram::DefaultApp) return {};
        for (const std::string& f : start.files)
            if (const std::string what = runs_as_program(root, f); !what.empty())
                return refused(platform::detail::quoted(f) + " is " + what + ", which the system runs as a program: the editor never hands it to " + start.tool +
                               "; open it in the code editor (script.open with a code editor set) or show it in the file manager (asset.reveal)");
        return {};
    }
    if (start.from == ToolProgram::Caller)
        return refused("an MCP caller starts no program it names: " + platform::detail::quoted(start.program) + " is refused; " + start.tool +
                       " comes from the user's settings, the server's environment or its standard install");
    if (start.from == ToolProgram::DefaultApp)
        return refused("an MCP caller never hands a file to the system's default application, which picks the program by the file's type: " + start.tool +
                       " is refused; the user's settings name a code editor (script.ide, JAGE_IDE)");
    if (start.from == ToolProgram::EnginePage) return {};
    for (const std::string& f : start.files) {
        std::string checked, error;
        if (!below_project(root, f, checked, error))
            return refused(platform::detail::quoted(f) + " lies outside the project, and " + start.tool + " opens project files only for an MCP caller (" + error + ")");
    }
    return {};
}

std::uint32_t start_checked(const platform::ResolvedRoot* root, const ToolStart& start, std::string& error, platform::TextOpened* by) {
    if (std::string why = refusal(root, start); !why.empty()) { error = std::move(why); return 0; }
    const std::vector<std::string_view> args(start.args.begin(), start.args.end());
    if (start.from == ToolProgram::FileManager) {
        if (start.files.empty()) { error = "the file manager shows a file, and none was given"; return 0; }
        return platform::reveal_in_file_manager(start.files.front(), error) ? 1 : 0;
    }
    if (start.from == ToolProgram::DefaultApp && start.files.size() == 1 && text_file(root, start.files.front())) {
        platform::TextOpened opened;
        return platform::open_text_file(start.files.front(), by != nullptr ? *by : opened, error) ? 1 : 0;
    }
    if ((start.from == ToolProgram::DefaultApp || start.from == ToolProgram::EnginePage) && start.program.empty()) {
        const std::string target = !start.files.empty() ? start.files.front() : !start.args.empty() ? start.args.front() : std::string();
        if (!target.empty() && platform::open_in_default_app(target)) return 1;
        error = "the system opens no program for " + target;
        return 0;
    }
    platform::DetachedStart how;
    how.watch = start.watch != nullptr ? &start.watch->program : nullptr;
    std::uint32_t pid = 0;
    if (!start.terminal.has_value()) {
        pid = platform::launch_detached(platform::ProgramClass::UserSetting, start.program, args, how);
    } else if (start.terminal->program.empty()) {
        how.own_console = true;  // not in the project's folder: Windows looks there first for a program without a path
        pid = platform::launch_detached(platform::ProgramClass::UserSetting, start.program, args, how);
    } else {
        // the terminal starts the program in the end, so it is held to the rule of a start here
        bool confined = false;
        platform::detail::ChildStart held;
        if (!platform::detail::confine_child(platform::ProgramClass::UserSetting, start.program, {}, {}, confined, held, error)) return 0;
        std::vector<std::string> own = start.terminal->args;
        own.emplace_back();
        if (!write_terminal_start(start, own.back(), error)) return 0;
        const std::vector<std::string_view> given(own.begin(), own.end());
        pid = platform::launch_detached(platform::ProgramClass::UserSetting, start.terminal->program, given, how);
        if (pid == 0) drop_terminal_start(own.back());
        else if (start.watch != nullptr) start.watch->failure = own.back() + std::string(kStartFailure);
    }
    if (start.watch != nullptr) start.watch->started_ns = platform::monotonic_ns();
    if (pid == 0) error = "cannot start " + (start.terminal.has_value() && !start.terminal->program.empty() ? start.terminal->program : start.program);
    return pid;
}

}  // namespace

bool batch_program(std::string_view program) noexcept {
    const std::string suffix = lower_suffix(program, true);
    return suffix == ".cmd" || suffix == ".bat";
}

std::string program_type(std::string_view file, OpenerSystem system, std::string_view pathext) {
    const auto listed = [system, pathext](const std::string& suffix) {
        if (suffix.empty()) return false;
        const std::span<const std::string_view> list = system == OpenerSystem::Windows ? std::span<const std::string_view>(kWindowsRuns)
                                                       : system == OpenerSystem::MacOS ? std::span<const std::string_view>(kMacRuns)
                                                                                         : std::span<const std::string_view>(kLinuxRuns);
        if (std::find(list.begin(), list.end(), suffix) != list.end()) return true;
        for (std::size_t from = 0; system == OpenerSystem::Windows && from < pathext.size();) {
            const std::size_t end = std::min(pathext.find(';', from), pathext.size());
            const std::string_view entry = pathext.substr(from, end - from);
            bool same = entry.size() == suffix.size();
            for (std::size_t i = 0; same && i < entry.size(); ++i) same = lower(entry[i]) == suffix[i];
            if (same) return true;
            from = end + 1;
        }
        return false;
    };
    const bool windows = system == OpenerSystem::Windows;
    // Windows: the name it runs, and the shell's last suffix of the whole string (doc.txt:evil.lnk is a .lnk to ShellExecute)
    for (const std::string& suffix : {lower_suffix(file, windows), lower_suffix(file, windows, false)})
        if (listed(suffix)) return suffix;
    return {};
}

RefusalWatch::RefusalWatch() noexcept : before_(t_refusals) {}
bool RefusalWatch::shown(std::string_view error) const noexcept { return t_refusals != before_ && !error.empty() && error == last_refusal(); }

std::string tool_start_refusal(const Session& s, const ToolStart& start) { return refusal(s.resolved_root().get(), start); }
std::uint32_t start_tool(const Session& s, const ToolStart& start, std::string& error, platform::TextOpened* by) { return start_checked(s.resolved_root().get(), start, error, by); }
std::uint32_t start_tool(const ToolStart& start, std::string& error) { return start_checked(nullptr, start, error, nullptr); }

std::string opened_line(std::string_view file, const platform::TextOpened& by) {
    const std::string suffix = lower_suffix(file, false), kind = suffix.size() > 1 ? suffix + " files" : std::string("this file");
    const std::string in = !by.program.empty() ? by.program : by.text_editor ? std::string("the system's text editor") : "the system's program for " + kind;
    return "opened " + std::string(file) + " in " + in + (by.text_editor ? ", since the system has no program for " + kind : std::string());
}

bool tool_file(const Session& s, std::string_view key, std::string_view value, std::string& full, std::string& error) {
    full.clear();
    const bool mcp = mcp_call();
    if (value.empty()) { error = std::string(key) + ": a file is required"; return false; }
    if (!platform::is_absolute(value)) {
        if (!s.has_project() && !mcp) { full = std::string(value); return true; }
        std::string folded;
        if (project_path(s, key, value, full, error) && platform::fold_relative(value, folded, error, platform::FolderItself::Allowed)) {
            full = platform::join(s.project_folder(), folded);  // checked; in the spelling the project was opened with, as the program's project folder
            return true;
        }
        if (mcp) (void)refused(error);
        return false;
    }
    if (!mcp) { full = std::string(value); return true; }
    if (std::string checked; below_project(s.resolved_root().get(), value, checked, error)) { full = platform::normalize_as_used(value); return true; }
    error = refused(std::string(key) + ": " + platform::detail::quoted(value) + " lies outside the project, and an MCP caller hands project files only to a program (" + error + ")");
    return false;
}

bool caller_program_allowed(std::string_view command, std::string_view key, std::string_view value, std::string& error) {
    if (value.empty() || !mcp_call()) return true;
    error = refused(std::string(command) + " " + std::string(key) + "=" + platform::detail::quoted(value) +
                    " is refused: an MCP caller starts no program or tool folder it names, only the one the user's settings, the server's environment or the standard install give");
    return false;
}

}  // namespace jage::editor
