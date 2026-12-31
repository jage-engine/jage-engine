#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/launch.hpp"

// Code editors: where they install, which one opens a script, and the command that opens it with the project (manual 14, "Code editors").
namespace jage::editor {

// The choices of the IDE preference, `auto` first.
inline constexpr std::string_view kIdeChoices[] = {"auto", "vscode", "cursor", "rider", "vs", "xcode", "system"};
[[nodiscard]] bool known_ide(std::string_view id) noexcept;
// The choice of a program of the person's own: made in the editor's windows alone, so no command takes it.
inline constexpr std::string_view kOwnEditor = "other";
[[nodiscard]] std::string_view ide_display_name(std::string_view id) noexcept;  // "Visual Studio Code" for vscode

// What New Script makes; `button` is the Script panel's label.
struct ScriptKind { std::string_view id, title, button; };
// Every kind with `cpp`, else those an installed engine compiles: it ships no headers for a C++ module.
[[nodiscard]] std::span<const ScriptKind> script_kinds(bool cpp) noexcept;
// False in an installed engine, true in a build tree.
[[nodiscard]] bool engine_compiles_cpp();

// The person's own program as the code editor, from the preferences of this machine.
struct OwnEditor {
    std::string program;           // a full path, on macOS also an app
    std::string arguments;         // the person's line; empty: the form of the program's name
    std::optional<bool> terminal;  // whether it runs in a terminal; empty: as its name says
    bool operator==(const OwnEditor&) const = default;
};
// What the name of a program says of it.
struct EditorForm {
    std::string name;            // "Zed", else the program's own name
    std::string_view ide;        // the known editor it is, whose launch and project files it gets; empty for none
    std::string_view arguments;  // the line that is filled in; empty with `ide`
    bool terminal = false;
};
[[nodiscard]] EditorForm editor_form(std::string_view program);
[[nodiscard]] std::string own_editor_line(const OwnEditor& own);  // the line in effect: the person's, else the form's
[[nodiscard]] bool own_editor_in_terminal(const OwnEditor& own);
// The program a choice starts: an app of macOS gives the program inside it. False with `error` naming the path when there is none to start.
[[nodiscard]] bool own_editor_program(std::string_view chosen, std::string& program, std::string& error);

// A line of arguments as a list: blanks part them, quotation marks hold one together, two of them inside are one, a backslash is a plain character.
[[nodiscard]] bool split_argument_line(std::string_view line, std::vector<std::string>& out, std::string& error);
// Where a file opens. No project: the file's folder stands for it; a line or column of 0 is the first.
struct OpenPlace {
    std::string_view project, file;
    int line = 0, column = 0;
};
// split_argument_line, then {project}, {file}, {line} and {column} inside each argument; another word in braces is an error.
[[nodiscard]] bool fill_argument_line(std::string_view line, const OpenPlace& at, std::vector<std::string>& out, std::string& error);

// Where code editors are looked for: the system's install folders (manual 14, "Code editors"), the folders of PATH, JAGE_IDE, and
// the program that opens a file in its default app (empty on Windows, which hands the file to the shell).
struct IdeSearch {
    std::vector<std::string> roots;
    std::vector<std::string> path;
    std::string env_choice;
    std::string opener;
    std::string terminal = {};  // TERMINAL, the person's terminal on Linux
    OwnEditor own = {};
    [[nodiscard]] static IdeSearch of_this_machine();
};

// The absolute folders of a PATH value; a relative entry would name the editor's working folder and is left out.
[[nodiscard]] std::vector<std::string> search_path_folders(std::string_view value);
// Whether install folder `a` names a newer version than `b`: digit runs compare as numbers, Visual Studio's year folders as their versions.
[[nodiscard]] bool newer_folder(std::string_view a, std::string_view b) noexcept;

// Every place an editor's program may be, in the order it is looked for; a `*` part names any folder (the newest by name wins).
[[nodiscard]] std::vector<std::string> ide_candidates(const IdeSearch& where, std::string_view id);
struct IdeInstall { std::string id, name, program; };
// The editors installed, in the order `auto` tries them.
[[nodiscard]] std::vector<IdeInstall> find_ides(const IdeSearch& where);

// The system's terminal on a script of the launcher's. False with `error` on a system without one.
[[nodiscard]] bool find_terminal(const IdeSearch& where, ToolTerminal& out, std::string& error);
// The script a terminal of macOS or Linux runs: the program and its arguments each in single quotes, which sh reads as they are. An error in
// the first seconds goes into the file of its own name and kStartFailure.
inline constexpr std::string_view kStartFailure = ".failed";
[[nodiscard]] std::string terminal_script(std::string_view program, std::span<const std::string> args, std::string_view folder);
// That script of a start as a new file in the engine's own folder of the user; it removes itself as it runs, and drop_ one that never does.
[[nodiscard]] bool write_terminal_start(const ToolStart& start, std::string& path, std::string& error);
void drop_terminal_start(const std::string& path);

// What opening a file runs: `program` with `args`, started detached through start_tool; `default_app` hands the file to the system instead (Windows).
struct IdeLaunch {
    std::string ide;
    std::string name;  // what a message calls it: "Visual Studio Code", "Zed"
    std::string program;
    std::vector<std::string> args;
    std::optional<ToolTerminal> terminal;  // a program for a terminal runs in this one
    std::string note;                      // why the person's own program did not open the file
    bool default_app = false;
    bool own = false;       // the program of the person's own, whose path and arguments no client is told
    std::uint32_t pid = 0;  // set once it started
    std::string opened_in;  // the program the system opened the file in, once it did and says it
};
// The launch of `choice` for `file` at `line` with `project` and its solution or game project file (manual 14, "Code editors");
// `reuse`: a Visual Studio this editor started still runs and takes the file (/Edit).
[[nodiscard]] bool ide_launch(std::string_view choice, const IdeSearch& where, std::string_view project, std::string_view project_file, std::string_view file, int line,
                              IdeLaunch& out, std::string& error, bool reuse = false, int column = 0);

// Whether files like this one bring settings of their own for a code editor, beside C# (src/ide_support.cpp).
[[nodiscard]] bool ide_supports(std::string_view file) noexcept;
// What the code editor `ide` reads of the project beside its C# files: the links below cache/code and, for VS Code and Cursor, .vscode, each for the
// kinds of files the project holds, `file` among them; `program`, the jage of this machine, is what its tasks run, empty: no task. From any thread.
bool write_ide_files(const std::string& project, std::string_view ide, std::string_view file, std::string_view program, std::string& error);

// Why `name` is no script name, empty when it is one: a letter or _, then letters, digits or _, at most 64.
[[nodiscard]] std::string script_name_error(std::string_view name);
// Why a new script `name` would break the project, empty when it would not: an engine type of that name or of `name`System, a script
// file of that name below `source_folder`, or a script there that declares `name` or `name`System.
[[nodiscard]] std::string script_name_clash(std::string_view name, std::string_view source_folder, const std::set<std::string, std::less<>>& engine_types);
// The scripts below a folder with the types they declare, read once for every name that is tried.
struct ScriptNames {
    struct File { std::string path, name; std::vector<std::string> types; };
    std::vector<File> files;
};
[[nodiscard]] ScriptNames read_script_names(std::string_view source_folder);
[[nodiscard]] std::string script_name_clash(std::string_view name, const ScriptNames& scripts, const std::set<std::string, std::less<>>& engine_types);
// The type names of the engine: its schema types, the core C# types, and every type Jage.Runtime.xml documents.
[[nodiscard]] const std::set<std::string, std::less<>>& engine_type_names();
// The class, struct, interface, enum and record names a source text declares.
[[nodiscard]] std::vector<std::string> declared_types(std::string_view source);
// `base`, else `base`2, `base`3 ...: the first name script_name_clash accepts.
[[nodiscard]] std::string free_script_name(std::string_view source_folder, std::string_view base = "NewScript");
[[nodiscard]] std::string free_script_name(const ScriptNames& scripts, std::string_view base = "NewScript");

}  // namespace jage::editor
