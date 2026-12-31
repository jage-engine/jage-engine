// The person's own program as the code editor: what its name says of it, its line of arguments, its terminal (manual 14, "Code editors").
#include <algorithm>
#include <array>
#include <charconv>
#include <iterator>
#include <system_error>

#include "jage/editor/ide.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {

struct KnownProgram {
    std::string_view names;   // of the program, a space between
    std::string_view app;     // the start of the app's name on macOS
    std::string_view inside;  // the app's program that takes arguments
    std::string_view title, ide, arguments;
    bool terminal = false;
};
constexpr std::string_view kProjectAndPlace = "{project} {file}:{line}:{column}";
constexpr std::string_view kVimCursor = "\"+call cursor({line}, {column})\" {file}";
constexpr KnownProgram kPrograms[] = {
    {"code", "Visual Studio Code", "Contents/Resources/app/bin/code", "Visual Studio Code", "vscode", ""},
    {"codium vscodium", "VSCodium", "Contents/Resources/app/bin/codium", "VSCodium", "vscode", ""},
    {"cursor", "Cursor", "Contents/Resources/app/bin/cursor", "Cursor", "cursor", ""},
    {"rider", "Rider", "Contents/MacOS/rider", "JetBrains Rider", "rider", ""},
    {"rider", "JetBrains Rider", "Contents/MacOS/rider", "JetBrains Rider", "rider", ""},
    {"devenv", "", "", "Visual Studio", "vs", ""},
    {"xed", "Xcode", "Contents/Developer/usr/bin/xed", "Xcode", "xcode", ""},
    {"zed zeditor", "Zed", "Contents/MacOS/cli", "Zed", "", kProjectAndPlace},
    {"subl sublime", "Sublime Text", "Contents/SharedSupport/bin/subl", "Sublime Text", "", kProjectAndPlace},
    {"kate", "Kate", "Contents/MacOS/kate", "Kate", "", "{file} --line {line} --column {column}"},
    {"emacs emacsclient runemacs", "Emacs", "Contents/MacOS/Emacs", "Emacs", "", "+{line}:{column} {file}"},
    {"gvim mvim", "MacVim", "Contents/bin/mvim", "gVim", "", kVimCursor},
    {"nvim-qt", "", "", "Neovim Qt", "", "-- \"+call cursor({line}, {column})\" {file}"},
    {"nvim", "", "", "Neovim", "", kVimCursor, true},
    {"vim vi", "", "", "Vim", "", kVimCursor, true},
    {"hx helix", "", "", "Helix", "", "{file}:{line}:{column}", true},
};

std::string lowered(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool has_word(std::string_view words, std::string_view word) {
    for (std::size_t at = 0; at < words.size();) {
        const std::size_t end = std::min(words.find(' ', at), words.size());
        if (words.substr(at, end - at) == word) return true;
        at = end + 1;
    }
    return false;
}

std::string_view without_slash(std::string_view path) {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
    return path;
}

std::string without_ending(std::string_view name, std::string_view ending) {
    std::string out(name);
    if (out.size() > ending.size() && lowered(out).ends_with(ending)) out.resize(out.size() - ending.size());
    return out;
}

// "rider" of rider64.exe, "emacs" of emacs-30.2, "nvim" of nvim-linux-x86_64.appimage: the letters a program's name begins with
std::string first_word(std::string_view name) {
    std::string word = lowered(name);
    const auto end = std::find_if(word.begin(), word.end(), [](char c) { return c < 'a' || c > 'z'; });
    word.erase(end, word.end());
    return word;
}

const KnownProgram* known_app(std::string_view name) {
    const std::string app = lowered(name);
    const auto named = [&app](std::string_view known) {
        return !known.empty() && app.starts_with(lowered(known)) && (app[known.size()] < 'a' || app[known.size()] > 'z');  // "Zed Preview.app", no "Zedd.app"
    };
    for (const KnownProgram& k : kPrograms) if (named(k.app)) return &k;
    return nullptr;
}

constexpr std::string_view kApp = ".app";
bool is_app(std::string_view name) { return name.size() > kApp.size() && lowered(name).ends_with(kApp); }

// the program by its own name, else by the app it lies in
const KnownProgram* known_program(std::string_view path) {
    path = without_slash(path);
    if (is_app(platform::file_name(path))) return known_app(platform::file_name(path));
    const std::string whole = lowered(without_ending(platform::file_name(path), ".exe")), word = first_word(whole);
    for (const std::string& name : {whole, word})
        for (const KnownProgram& k : kPrograms) if (has_word(k.names, name)) return &k;
    for (std::string_view up = platform::parent_path(path); !up.empty(); up = platform::parent_path(up)) {
        if (is_app(platform::file_name(up))) return known_app(platform::file_name(up));
        if (platform::parent_path(up).size() >= up.size()) break;
    }
    return nullptr;
}

bool program_there(const std::string& path) { return platform::exists(path) && !platform::is_directory(path); }

// the text of <string> behind the key of an app's Info.plist, empty for a binary one
std::string plist_text(const std::string& file, std::string_view key) {
    std::string text;
    if (!platform::read_text(file, text)) return {};
    std::size_t at = text.find("<key>" + std::string(key) + "</key>");
    if (at == std::string::npos) return {};
    at = text.find("<string>", at);
    const std::size_t end = at == std::string::npos ? at : text.find("</string>", at);
    return end == std::string::npos ? std::string() : text.substr(at + 8, end - at - 8);
}

std::string program_of_app(const std::string& app) {
    if (const KnownProgram* k = known_app(platform::file_name(app)); k != nullptr)
        if (std::string inside = platform::join(app, k->inside); program_there(inside)) return inside;
    const std::string folder = platform::join(app, "Contents/MacOS");
    const std::string named = plist_text(platform::join(app, "Contents/Info.plist"), "CFBundleExecutable");
    if (!named.empty() && named.find('/') == std::string::npos)
        if (std::string program = platform::join(folder, named); program_there(program)) return program;
    std::string_view title = platform::file_name(app);
    title.remove_suffix(kApp.size());
    if (std::string program = platform::join(folder, title); program_there(program)) return program;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(folder, entries)) return {};
    std::erase_if(entries, [](const platform::FileInfo& e) { return e.directory; });
    return entries.size() == 1 ? platform::join(folder, entries.front().name) : std::string();
}

// a path as the system's programs write it
std::string own_spelling(std::string_view path) {
    std::string out(path);
#if defined(_WIN32)
    std::replace(out.begin(), out.end(), '/', '\\');
#endif
    return out;
}

std::string single_quoted(std::string_view text) {
    std::string out = "'";
    for (const char c : text) {
        if (c == '\'') out += "'\\''"; else out += c;
    }
    return out + "'";
}

struct TerminalForm { std::string_view name; std::array<std::string_view, 2> before; };
// what stands before the command each takes; the person's or the desktop's choice comes first
[[maybe_unused]] constexpr TerminalForm kTerminals[] = {
    {"xdg-terminal-exec", {}},       {"x-terminal-emulator", {"-e"}}, {"gnome-terminal", {"--"}}, {"ptyxis", {"--"}}, {"kgx", {"--"}},
    {"konsole", {"-e"}},             {"xfce4-terminal", {"-x"}},      {"mate-terminal", {"-x"}},  {"terminator", {"-x"}},
    {"lxterminal", {"-e"}},          {"qterminal", {"-e"}},           {"alacritty", {"-e"}},      {"kitty", {}},      {"foot", {}},
    {"wezterm", {"start", "--"}},    {"ghostty", {"-e"}},             {"xterm", {"-e"}},
};

}  // namespace

EditorForm editor_form(std::string_view program) {
    if (const KnownProgram* k = known_program(program); k != nullptr) return {std::string(k->title), k->ide, k->arguments, k->terminal};
    return {without_ending(without_ending(platform::file_name(without_slash(program)), ".exe"), kApp), {}, "{file}", false};
}

std::string own_editor_line(const OwnEditor& own) {
    return !own.arguments.empty() || own.program.empty() ? own.arguments : std::string(editor_form(own.program).arguments);
}
bool own_editor_in_terminal(const OwnEditor& own) { return own.terminal.value_or(!own.program.empty() && editor_form(own.program).terminal); }

bool own_editor_program(std::string_view chosen, std::string& program, std::string& error) {
    program.clear();
    const std::string path(without_slash(chosen));
    if (path.empty()) { error = "no program is chosen"; return false; }
    if (!platform::is_absolute(path)) { error = path + " is no full path to a program"; return false; }
    const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // the person's own program, wherever it is
    if (!platform::exists(path)) { error = "there is no program " + path; return false; }
    if (platform::is_directory(path)) {
        if (is_app(platform::file_name(path))) program = program_of_app(path);
        if (program.empty()) error = path + (is_app(platform::file_name(path)) ? " holds no program: choose the one inside it" : " is a folder, not a program");
        return !program.empty();
    }
#if defined(_WIN32)
    if (batch_program(path)) { error = path + " is a batch file, which the editor does not start: choose the program itself, an .exe"; return false; }
    const bool runs = lowered(path).ends_with(".exe");
#else
    const bool runs = platform::is_executable(path);
#endif
    if (!runs) { error = path + " is no program: the system does not run it"; return false; }
    program = path;
    return true;
}

bool split_argument_line(std::string_view line, std::vector<std::string>& out, std::string& error) {
    out.clear();
    std::string argument;
    bool begun = false, quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') { argument += '"'; ++i; continue; }
            quoted = !quoted;
            begun = true;
        } else if (!quoted && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (begun) out.push_back(std::move(argument));
            argument.clear();
            begun = false;
        } else {
            argument += c;
            begun = true;
        }
    }
    if (quoted) { error = "a quotation mark in the arguments is not closed: " + std::string(line); return false; }
    if (begun) out.push_back(std::move(argument));
    return true;
}

bool fill_argument_line(std::string_view line, const OpenPlace& at, std::vector<std::string>& out, std::string& error) {
    if (!split_argument_line(line, out, error)) return false;
    const std::string file = own_spelling(at.file), project = own_spelling(at.project.empty() ? platform::parent_path(at.file) : at.project);
    for (std::string& argument : out) {
        // one pass, so braces in a file's own name stay
        std::string filled;
        for (std::size_t i = 0; i < argument.size();) {
            const std::size_t end = argument[i] == '{' ? argument.find('}', i) : std::string::npos;
            const std::string_view word = end == std::string::npos ? std::string_view() : std::string_view(argument).substr(i + 1, end - i - 1);
            if (word.empty() || !std::all_of(word.begin(), word.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; })) { filled += argument[i++]; continue; }
            if (word == "project") filled += project;
            else if (word == "file") filled += file;
            else if (word == "line") filled += std::to_string(std::max(at.line, 1));
            else if (word == "column") filled += std::to_string(std::max(at.column, 1));
            else { error = "the arguments know {project}, {file}, {line} and {column}, not {" + std::string(word) + "}"; return false; }
            i = end + 1;
        }
        argument = std::move(filled);
    }
    return true;
}

bool find_terminal(const IdeSearch& where, ToolTerminal& out, std::string& error) {
    out = ToolTerminal{};
#if defined(_WIN32)
    (void)where;
    (void)error;
    return true;
#elif defined(__APPLE__)
    // the program the person has for .command files, Terminal without another choice
    out.program = where.opener;
    if (out.program.empty()) error = "no terminal was found: this system has no program that opens one";
    return !out.program.empty();
#else
    const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});
    const auto found = [&](std::string_view name) {
        if (platform::is_absolute(name)) return program_there(std::string(name)) ? std::string(name) : std::string();
        if (name.empty() || name.find('/') != std::string_view::npos) return std::string();
        for (const std::string& folder : where.path) if (std::string file = platform::join(folder, name); program_there(file)) return file;
        return std::string();
    };
    const auto take = [&](std::string program, const TerminalForm* form) {
        out.program = std::move(program);
        if (form == nullptr) out.args = {"-e"};
        else for (const std::string_view a : form->before) if (!a.empty()) out.args.emplace_back(a);
        out.args.emplace_back("/bin/sh");
        return true;
    };
    if (std::string own = found(where.terminal); !own.empty()) {
        const std::string name(platform::file_name(own));
        const auto* form = std::find_if(std::begin(kTerminals), std::end(kTerminals), [&](const TerminalForm& t) { return t.name == name; });
        return take(std::move(own), form == std::end(kTerminals) ? nullptr : form);
    }
    for (const TerminalForm& t : kTerminals) if (std::string program = found(t.name); !program.empty()) return take(std::move(program), &t);
    error = "no terminal was found on PATH, and TERMINAL names none";
    return false;
#endif
}

std::string terminal_script(std::string_view program, std::span<const std::string> args, std::string_view folder) {
    std::string text = "#!/bin/sh\nset -eu\nrm -f -- \"$0\"\n";
    if (!folder.empty()) text += "cd -- " + single_quoted(folder) + "\n";
    text += "began=$(date +%s)\ncode=0\n" + single_quoted(program);
    for (const std::string& a : args) text += " " + single_quoted(a);
    text += " || code=$?\nif [ \"$code\" -ne 0 ] && [ $(($(date +%s) - began)) -le 5 ]; then echo \"$code\" > \"$0" + std::string(kStartFailure) + "\"; fi\nexit \"$code\"\n";
    return text;
}

namespace {
std::string starts_folder() { return platform::join(platform::engine_data_directory(), "terminal"); }
}  // namespace

bool write_terminal_start(const ToolStart& start, std::string& path, std::string& error) {
    static std::uint32_t count = 0;
    const std::string folder = starts_folder();
    path = platform::join(folder, "start-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(++count) + ".command");
    const platform::EngineRootAccess own(platform::EngineRoot::EditorState, folder, platform::EngineFolderOnly{});
    // one whose terminal never ran it
    constexpr std::int64_t kDay = std::int64_t{24} * 3600 * 1'000'000'000;
    std::vector<platform::FileInfo> left;
    if (platform::exists(folder) && platform::list_directory(folder, left))
        for (const platform::FileInfo& f : left) if (!f.directory && platform::wall_ns() - f.modified_ns > kDay) (void)platform::remove_file(platform::join(folder, f.name));
    if (platform::make_folder_of(path) && platform::write_text(path, terminal_script(start.program, start.args, start.folder)) && platform::set_executable(path)) return true;
    error = "cannot write " + path;
    return false;
}

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kStartNs = 5 * kSecond;      // a program that ends in it with an error did not start; terminal_script counts the same
constexpr std::int64_t kTerminalNs = 30 * kSecond;  // in which a slow terminal has started its program and that one has failed

bool StartWatch::listening() const { return asked_ns_ - started_ns <= (failure.empty() ? kStartNs : kTerminalNs); }

bool StartWatch::failed(int& exit_code) {
    if (!listening()) return false;
    const bool at_start = asked_ns_ - started_ns <= kStartNs;
    asked_ns_ = platform::monotonic_ns();
    if (at_start && program.ended(exit_code) && exit_code != 0) return true;
    if (failure.empty()) return false;
    const platform::EngineRootAccess own(platform::EngineRoot::EditorState, starts_folder(), platform::EngineFolderOnly{});
    std::string text;
    if (!platform::exists(failure) || !platform::read_text(failure, text) || !text.ends_with('\n')) return false;
    const auto [end, why] = std::from_chars(text.data(), text.data() + text.size(), exit_code);
    (void)platform::remove_file(failure);
    failure.clear();
    return why == std::errc{} && exit_code != 0;
}

bool StartWatch::over() {
    int code = 0;
    return program.ended(code) && (failure.empty() || !listening());
}

void drop_terminal_start(const std::string& path) {
    const platform::EngineRootAccess own(platform::EngineRoot::EditorState, starts_folder(), platform::EngineFolderOnly{});
    (void)platform::remove_file(path);
}

}  // namespace jage::editor
