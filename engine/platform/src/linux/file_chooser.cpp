#include "file_chooser.hpp"

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <span>
#include <utility>

#include "dbus_api.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/doctor.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform::linux_desktop {
namespace {

bool letter(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
std::string upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

std::string program_in_path(std::string_view name) {
    std::string path;
    if (!get_env("PATH", path)) return {};
    for (std::size_t at = 0; at <= path.size();) {
        const std::size_t end = std::min(path.find(':', at), path.size());
        const std::string file = join(std::string_view(path).substr(at, end - at), name);
        if (end > at && ::access(file.c_str(), X_OK) == 0 && !is_directory(file)) return file;
        at = end + 1;
    }
    return {};
}

// A program without a UTF-8 locale prints an umlaut as something else.
bool utf8_locale() {
    std::string value;
    for (const char* name : {"LC_ALL", "LC_CTYPE", "LANG"}) {
        if (!get_env(name, value) || value.empty()) continue;
        value = upper(value);
        return value.find("UTF-8") != std::string::npos || value.find("UTF8") != std::string::npos;
    }
    return false;
}

class ProgramChooser final : public Chooser {
public:
    using Paths = std::vector<std::string> (*)(std::string_view printed, bool multiple);
    ProgramChooser(std::string program, Paths paths, bool multiple) : program_(std::move(program)), paths_(paths), multiple_(multiple) {}

    [[nodiscard]] bool start(const std::vector<std::string>& arguments) {
        const std::vector<std::string_view> args(arguments.begin(), arguments.end());
        const std::pair<std::string, std::string> utf8[] = {{"LC_ALL", "C.UTF-8"}};
        const std::span<const std::pair<std::string, std::string>> environment = utf8_locale() ? std::span<const std::pair<std::string, std::string>>() : utf8;
        return child_.start(ProgramClass::Toolchain, program_, args, {}, true, environment);
    }

    State poll(std::vector<std::string>& out) override {
        const bool open = child_.running();
        read();
        if (open) return State::Open;
        const int code = child_.wait(0), signal = child_.term_signal();
        // ended from outside, as at the end of a session: nobody asks again
        if (signal == SIGTERM || signal == SIGKILL || signal == SIGINT || signal == SIGHUP) return State::Cancelled;
        if (signal != 0 || code > 1 || code < 0 || (code == 1 && monotonic_ns() - started_ < kSeenNs)) {
            why = std::string(file_name(program_)) + (signal != 0 ? " ended with signal " + std::to_string(signal) : " ended with exit code " + std::to_string(code));
            if (!said_.empty()) why += ": " + core::finding_text(said_, 300);
            return State::Failed;
        }
        if (code == 0) out = paths_(printed_, multiple_);
        return out.empty() ? State::Cancelled : State::Answered;
    }
    std::uint32_t pid() const noexcept override { return child_.pid(); }

private:
    void read() {
        for (std::size_t before = printed_.size() + 1; before != printed_.size();) {
            before = printed_.size();
            if (!child_.read(printed_, 0)) break;
        }
        (void)child_.read_stderr(said_, 0);
        if (said_.size() > 4096) said_.erase(0, said_.size() - 4096);
    }

    Process child_;
    std::int64_t started_ = monotonic_ns();
    std::string program_, printed_, said_;
    Paths paths_;
    bool multiple_;
};

enum class Which : std::uint8_t { Portal, Zenity, Kdialog };
constexpr std::string_view program_name(Which w) noexcept { return w == Which::Kdialog ? "kdialog" : "zenity"; }

// KDE's own program goes first on its desktop.
std::array<Which, 3> order() {
    std::string desktop;
    if (get_env("XDG_CURRENT_DESKTOP", desktop) && desktop.find("KDE") != std::string::npos) return {Which::Portal, Which::Kdialog, Which::Zenity};
    return {Which::Portal, Which::Zenity, Which::Kdialog};
}

struct Asking {
    FileQuestion question;
    std::array<Which, 3> choosers{};
    std::size_t next = 0;
    std::unique_ptr<Chooser> open;
};
std::unique_ptr<Asking> g_asking;
std::string g_last_folder;       // of the last answer: where a question without a folder opens
bool g_portal_failed = false;    // it answered no question of this process

// The next chooser that starts; false when none is left.
bool start_next(Asking& a) {
    a.open.reset();
    while (a.next < a.choosers.size()) {
        const Which which = a.choosers[a.next++];
        if (which == Which::Portal) {
            const std::string address = g_portal_failed ? std::string() : dbus::session_address();
            if (address.empty() || !dbus::api().error.empty()) continue;
            a.open = ask_portal(a.question, address);
            if (a.open != nullptr) return true;
            continue;
        }
        const std::string program = program_in_path(program_name(which));
        if (program.empty()) continue;
        auto chooser = std::make_unique<ProgramChooser>(program, which == Which::Zenity ? &zenity_paths : &kdialog_paths, a.question.multiple);
        if (!chooser->start(which == Which::Zenity ? zenity_arguments(a.question) : kdialog_arguments(a.question))) continue;
        a.open = std::move(chooser);
        return true;
    }
    return false;
}

std::string folder_or_home(std::string_view wanted) {
    std::string folder(wanted);
    if (folder.empty()) folder = g_last_folder;
    if (folder.empty() || !is_directory(folder)) (void)get_env("HOME", folder);
    folder = absolute_path(folder);
    return folder.empty() ? "/" : folder;
}

// The folder with the trailing slash that makes it a place to start in, not a file to pick.
std::string start_place(const FileQuestion& q) {
    std::string place = q.folder;
    if (!place.ends_with('/')) place += '/';
    return q.kind == FileDialogKind::Save ? place + q.name : place;
}

// A saved file's name without one of the question's endings gets the first, unless that names a file nobody was asked about.
void complete_name(const FileQuestion& q, std::string& path) {
    if (q.kind != FileDialogKind::Save || q.filters.empty()) return;
    const std::string name = upper(std::string(file_name(path)));
    for (const FileQuestion::Filter& f : q.filters)
        for (const std::string& e : f.extensions) if (name.ends_with(upper("." + e))) return;
    const std::string whole = path + "." + q.filters.front().extensions.front();
    if (!exists(whole)) path = whole;
}

std::string without_last_newline(std::string_view printed) {
    if (printed.ends_with('\n')) printed.remove_suffix(1);
    return std::string(printed);
}

}  // namespace

std::string any_case_pattern(std::string_view extension) {
    std::string out = "*.";
    for (const char c : extension) {
        if (!letter(c)) { out += c; continue; }
        out += '[';
        out += static_cast<char>(c | 0x20);
        out += static_cast<char>(c & ~0x20);
        out += ']';
    }
    return out;
}

std::vector<std::string> zenity_arguments(const FileQuestion& q) {
    // given a folder it stands beside it and shows every file, given a name in it, there or not, it opens the folder
    std::vector<std::string> args{"--file-selection", "--title=" + q.title, "--filename=" + start_place(q) + (q.kind == FileDialogKind::Open ? "*" : "")};
    if (q.kind == FileDialogKind::Folder) args.emplace_back("--directory");
    if (q.kind == FileDialogKind::Save) { args.emplace_back("--save"); args.emplace_back("--confirm-overwrite"); }
    if (q.kind == FileDialogKind::Open && q.multiple) { args.emplace_back("--multiple"); args.emplace_back("--separator=//"); }
    for (const FileQuestion::Filter& f : q.filters) {
        std::string filter = f.label;
        std::replace(filter.begin(), filter.end(), '|', ' ');
        filter += " |";
        for (const std::string& e : f.extensions) filter += " " + any_case_pattern(e);
        args.push_back("--file-filter=" + filter);
    }
    return args;
}

std::vector<std::string> kdialog_arguments(const FileQuestion& q) {
    std::vector<std::string> args{"--title", q.title};
    if (q.kind == FileDialogKind::Open && q.multiple) { args.emplace_back("--multiple"); args.emplace_back("--separate-output"); }
    args.emplace_back(q.kind == FileDialogKind::Open ? "--getopenfilename" : q.kind == FileDialogKind::Save ? "--getsavefilename" : "--getexistingdirectory");
    args.push_back(start_place(q));
    if (q.kind == FileDialogKind::Folder || q.filters.empty()) return args;
    // it documents one filter: every type of the question in one
    std::string label, patterns;
    for (const FileQuestion::Filter& f : q.filters) {
        label += (label.empty() ? "" : ", ") + f.label;
        for (const std::string& e : f.extensions) {
            patterns += (patterns.empty() ? "*." : " *.") + e;
            if (const std::string big = upper(e); big != e) patterns += " *." + big;
        }
    }
    std::replace_if(label.begin(), label.end(), [](char c) { return c == '(' || c == ')' || c == '|'; }, ' ');
    args.push_back(label + " (" + patterns + ")");
    return args;
}

// Absolute paths hold no double slash, so a run of slashes is a separator whose last one begins the next path.
std::vector<std::string> zenity_paths(std::string_view printed, bool multiple) {
    const std::string all = without_last_newline(printed);
    if (all.empty()) return {};
    if (!multiple) return {all};
    std::vector<std::string> out;
    std::size_t from = 0;
    for (std::size_t at = 0; at + 1 < all.size(); ++at) {
        if (all[at] != '/' || all[at + 1] != '/') continue;
        if (at > from) out.push_back(all.substr(from, at - from));
        while (at + 1 < all.size() && all[at + 1] == '/') ++at;
        from = at;
    }
    if (from < all.size()) out.push_back(all.substr(from));
    return out;
}

// One path a line; a piece that names nothing goes on with the next line, since a name may hold a line break.
std::vector<std::string> kdialog_paths(std::string_view printed, bool multiple) {
    const std::string all = without_last_newline(printed);
    if (all.empty()) return {};
    if (!multiple) return {all};
    std::vector<std::string> out;
    std::string piece;
    for (std::size_t from = 0; from <= all.size();) {
        const std::size_t end = std::min(all.find('\n', from), all.size());
        piece += all.substr(from, end - from);
        const bool begins = end + 1 < all.size() && all[end + 1] == '/';
        if (end == all.size() || (begins && exists(piece))) {
            if (!piece.empty()) out.push_back(std::exchange(piece, {}));
        } else {
            piece += '\n';
        }
        from = end + 1;
    }
    return out;
}

bool path_of_file_uri(std::string_view uri, std::string& path) {
    path.clear();
    constexpr std::string_view kScheme = "file:";
    if (uri.size() <= kScheme.size() || !std::equal(kScheme.begin(), kScheme.end(), uri.begin(), [](char a, char b) { return a == (letter(b) ? static_cast<char>(b | 0x20) : b); })) return false;
    uri.remove_prefix(kScheme.size());
    if (uri.starts_with("//")) {
        const std::string_view host = uri.substr(2, std::min(uri.find('/', 2), uri.size()) - 2);
        if (!host.empty() && host != "localhost" && host != host_name()) return false;
        uri.remove_prefix(2 + host.size());
    }
    if (!uri.starts_with('/')) return false;
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] != '%') { path += uri[i]; continue; }
        const int high = i + 2 < uri.size() ? digit(uri[i + 1]) : -1, low = i + 2 < uri.size() ? digit(uri[i + 2]) : -1;
        if (high < 0 || low < 0 || high + low == 0) { path.clear(); return false; }
        path += static_cast<char>(high * 16 + low);
        i += 2;
    }
    return true;
}

std::vector<std::string> files_of_uri_list(std::string_view list) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < list.size();) {
        const std::size_t end = std::min(list.find_first_of("\r\n", at), list.size());
        const std::string_view line = list.substr(at, end - at);
        std::string path;
        if (!line.starts_with('#') && path_of_file_uri(line, path)) out.push_back(std::move(path));
        at = end + 1;
    }
    return out;
}

FileDialogState begin_chooser(FileDialogKind kind, const FileDialogDesc& desc, unsigned long parent) {
    end_chooser();
    auto a = std::make_unique<Asking>();
    a->question.kind = kind;
    a->question.title = desc.title;
    a->question.folder = folder_or_home(desc.directory);
    a->question.name = desc.default_name;
    a->question.multiple = desc.multiple && kind == FileDialogKind::Open;
    a->question.parent = parent;
    for (const FileFilter& f : desc.filters) {
        FileQuestion::Filter filter{std::string(f.label), {}};
        for (std::size_t at = 0; at < f.extensions.size();) {
            const std::size_t end = std::min(f.extensions.find(',', at), f.extensions.size());
            if (end > at) filter.extensions.emplace_back(f.extensions.substr(at, end - at));
            at = end + 1;
        }
        if (kind != FileDialogKind::Folder && !filter.extensions.empty()) a->question.filters.push_back(std::move(filter));
    }
    a->choosers = order();
    if (!start_next(*a)) return FileDialogState::Unavailable;
    g_asking = std::move(a);
    return FileDialogState::Open;
}

FileDialogState poll_chooser(std::vector<std::string>& out) {
    if (g_asking == nullptr) return FileDialogState::Cancelled;
    out.clear();
    switch (g_asking->open->poll(out)) {
        case Chooser::State::Open: return FileDialogState::Open;
        case Chooser::State::Cancelled: end_chooser(); return FileDialogState::Cancelled;
        case Chooser::State::Answered:
            if (!g_asking->question.multiple && out.size() > 1) out.resize(1);
            complete_name(g_asking->question, out.front());
            g_last_folder = g_asking->question.kind == FileDialogKind::Folder ? out.front() : std::string(parent_path(out.front()));
            end_chooser();
            return FileDialogState::Answered;
        case Chooser::State::Failed: break;
    }
    core::emit(core::Severity::Info, "platform", "a file chooser did not ask, the next one does: " + g_asking->open->why);
    if (g_asking->choosers[g_asking->next - 1] == Which::Portal) g_portal_failed = true;
    if (start_next(*g_asking)) return FileDialogState::Open;
    end_chooser();
    return FileDialogState::Unavailable;
}

void end_chooser() noexcept { g_asking.reset(); }

std::uint32_t chooser_pid() noexcept { return g_asking != nullptr && g_asking->open != nullptr ? g_asking->open->pid() : 0; }

namespace {

// Which chooser a question of this session opens (manual 01, "jage doctor").
void check_dialogs(const core::DoctorScope&, std::vector<core::Finding>& out) {
    core::Finding f;
    f.id = "dialogs.files";
    std::string display, why;
    if (!get_env("DISPLAY", display) || display.empty()) {
        f.summary = "no file chooser opens: this session has no display";
        out.push_back(std::move(f));
        return;
    }
    const std::string address = dbus::session_address();
    if (address.empty()) why = "this session has no D-Bus session bus";
    constexpr int kPortalWaitMs = 2000;
    if (const std::uint32_t version = address.empty() ? 0 : portal_version(address, kPortalWaitMs, why); version != 0) {
        f.summary = "files and folders are chosen in the desktop portal's file chooser";
        f.detail = "org.freedesktop.portal.FileChooser, version " + std::to_string(version);
        out.push_back(std::move(f));
        return;
    }
    f.detail = "the desktop portal does not answer: " + why;
    for (const Which w : order()) {
        const std::string program = w == Which::Portal ? std::string() : program_in_path(program_name(w));
        if (program.empty()) continue;
        f.summary = "files and folders are chosen in " + std::string(program_name(w));
        f.detail = program + "; " + f.detail;
        out.push_back(std::move(f));
        return;
    }
    f.summary = "files and folders are chosen in the editor's own list";
    f.detail += "; neither zenity nor kdialog is in PATH";
    out.push_back(std::move(f));
}

}  // namespace

JAGE_DOCTOR_CHECK("dialogs", "platform", &check_dialogs, nullptr);

}  // namespace jage::platform::linux_desktop
