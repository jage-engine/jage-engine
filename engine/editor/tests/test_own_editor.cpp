// The person's own program as the code editor: the line of arguments, what a program's name says, the terminal's script, who may choose it.
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/mcp_caller.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
using List = std::vector<std::string>;

namespace {
bool file_at(const std::string& path, std::string_view text = {}) { return p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, text) && p::set_executable(path); }
List split(std::string_view line) {
    List out;
    std::string error;
    return ed::split_argument_line(line, out, error) ? out : List{"refused: " + error};
}
List fill(std::string_view line, const ed::OpenPlace& at) {
    List out;
    std::string error;
    return ed::fill_argument_line(line, at, out, error) ? out : List{"refused: " + error};
}
// a path as the programs of this system write it
std::string native(std::string path) {
#if defined(_WIN32)
    for (char& c : path) if (c == '/') c = '\\';
#endif
    return path;
}
}  // namespace

JAGE_TEST(script_ide, a_line_of_arguments_is_parted_at_blanks_and_quotation_marks_alone) {
    JAGE_CHECK(split("").empty() && split("  \t ").empty());
    JAGE_CHECK((split("a  b\tc") == List{"a", "b", "c"}));
    JAGE_CHECK((split(R"("two words" --x="a b" "" 'a b')") == List{"two words", "--x=a b", "", "'a", "b'"}));
    // a backslash is a letter of a path, before a quotation mark too; two quotation marks inside are one
    JAGE_CHECK((split(R"(C:\Tools\x.exe "C:\Program Files\\" "\")") == List{R"(C:\Tools\x.exe)", R"(C:\Program Files\\)", R"(\)"}));
    JAGE_CHECK((split(R"x("say ""hi""" """" $(x) `y` %Z% ; | &)x") == List{R"x(say "hi")x", "\"", "$(x)", "`y`", "%Z%", ";", "|", "&"}));
    JAGE_CHECK(split(R"(a "b c)").front().starts_with("refused: a quotation mark in the arguments is not closed"));
}

JAGE_TEST(script_ide, the_placeholders_of_a_line_are_filled_once_and_an_unknown_one_is_refused) {
    const ed::OpenPlace at{"/games/My {line} Game", "/games/My {line} Game/source/Ü x.cs", 12, 5};
    const std::string project = native(std::string(at.project)), file = native(std::string(at.file));
    JAGE_CHECK((fill("{project} {file} {line} {column}", at) == List{project, file, "12", "5"}));
    JAGE_CHECK((fill(R"x({file}:{line}:{column} "+call cursor({line}, {column})")x", at) == List{file + ":12:5", "+call cursor(12, 5)"}));
    // braces that hold no word are text, as an argument in JSON has them
    JAGE_CHECK((fill(R"({} {1} { "{""a"": 1}" {line)", at) == List{"{}", "{1}", "{", R"({"a": 1})", "{line"}));
    JAGE_CHECK(fill("{file} {row}", at).front() == "refused: the arguments know {project}, {file}, {line} and {column}, not {row}" && fill("{File}", at).front().ends_with("not {File}"));
    // no line and no column are the first, and without a project the file's folder stands for it
    JAGE_CHECK((fill("{project}|{line}|{column}", {{}, "/a b/x.cs", 0, 0}) == List{native("/a b") + "|1|1"}));
}

JAGE_TEST(script_ide, the_name_of_a_program_says_which_editor_it_is_and_what_it_takes) {
    struct Row { const char* path; const char* name; const char* ide; const char* first; bool terminal; };
    constexpr std::string_view kProject = "{project} {file}:{line}:{column}";
    const Row rows[] = {
        {"/opt/zed/zed", "Zed", "", kProject.data(), false}, {"/usr/bin/zeditor", "Zed", "", kProject.data(), false}, {"/Applications/Zed.app", "Zed", "", kProject.data(), false},
        {"/usr/bin/subl", "Sublime Text", "", kProject.data(), false}, {"C:/Apps/sublime_text.exe", "Sublime Text", "", kProject.data(), false},
        {"/usr/bin/kate", "Kate", "", "{file} --line {line} --column {column}", false},
        {"/usr/bin/emacs-30.2", "Emacs", "", "+{line}:{column} {file}", false}, {"/usr/bin/emacsclient", "Emacs", "", "+{line}:{column} {file}", false},
        {"C:/Vim/vim91/gvim.exe", "gVim", "", "\"+call cursor({line}, {column})\" {file}", false}, {"/Applications/MacVim.app/", "gVim", "", "\"+call cursor({line}, {column})\" {file}", false},
        {"/home/me/nvim-linux-x86_64.appimage", "Neovim", "", "\"+call cursor({line}, {column})\" {file}", true}, {"/usr/bin/hx", "Helix", "", "{file}:{line}:{column}", true},
        {"C:/Neovim/nvim-qt.exe", "Neovim Qt", "", "-- \"+call cursor({line}, {column})\" {file}", false},
        {"D:/portable/Code.exe", "Visual Studio Code", "vscode", "", false}, {"/usr/bin/code-insiders", "Visual Studio Code", "vscode", "", false},
        {"/x/Visual Studio Code.app/Contents/MacOS/Electron", "Visual Studio Code", "vscode", "", false}, {"/usr/bin/codium", "VSCodium", "vscode", "", false},
        {"C:/Toolbox/apps/rider/bin/rider64.exe", "JetBrains Rider", "rider", "", false}, {"/x/JetBrains Rider 2026.3.app", "JetBrains Rider", "rider", "", false},
        {"/x/Cursor.app", "Cursor", "cursor", "", false}, {"C:/VS/Common7/IDE/devenv.exe", "Visual Studio", "vs", "", false}, {"/x/Xcode-beta.app", "Xcode", "xcode", "", false},
        {"/usr/bin/codeblocks", "codeblocks", "", "{file}", false}, {"C:/Apps/Notepad4.exe", "Notepad4", "", "{file}", false}, {"/x/Nova.app", "Nova", "", "{file}", false}, {"/x/Katei.app", "Katei", "", "{file}", false},
    };
    for (const Row& r : rows) {
        const ed::EditorForm form = ed::editor_form(r.path);
        const bool as_named = form.name == r.name && form.ide == r.ide && form.arguments == r.first && form.terminal == r.terminal;
        if (!as_named) std::printf("    %s is %s (%s) with %s\n", r.path, form.name.c_str(), std::string(form.ide).c_str(), std::string(form.arguments).c_str());
        JAGE_CHECK(as_named);
    }
    // what a line starts is well formed for each of them
    for (const Row& r : rows) JAGE_CHECK(r.ide[0] != '\0' || !fill(r.first, {"/g", "/g/x.cs", 1, 1}).front().starts_with("refused"));
}

JAGE_TEST(script_ide, a_chosen_path_is_the_program_or_the_one_inside_an_app) {
    const jage::test::TempDir dir("own-program");
    std::string program, error;
    const auto refused = [&](const std::string& path, std::string_view why) {
        const bool ok = !ed::own_editor_program(path, program, error) && program.empty() && error.find(why) != std::string::npos && (path.empty() || error.find(path) != std::string::npos);
        if (!ok) std::printf("    %s: %s\n", path.c_str(), error.c_str());
        return ok;
    };
    JAGE_CHECK(refused("", "no program is chosen") && refused("zed", "no full path") && refused(dir.child("gone"), "there is no program") && refused(dir.path(), "is a folder"));
#if defined(_WIN32)
    const std::string plain = dir.child("tool.exe"), other = dir.child("tool.txt"), batch = dir.child("code.cmd");
    JAGE_CHECK(file_at(batch) && refused(batch, "is a batch file"));
#else
    const std::string plain = dir.child("tool"), other = dir.child("tool.txt");
#endif
    JAGE_CHECK(p::write_text(other, "") && refused(other, "is no program"));
    JAGE_CHECK(file_at(plain) && ed::own_editor_program(plain, program, error) && program == plain);
#if !defined(_WIN32)
    // an app: the program that takes arguments, else the one its description names, else the one of its name, else the only one
    const std::string zed = dir.child("Zed.app"), nova = dir.child("Nova.app"), bare = dir.child("Bare.app"), only = dir.child("Only.app"), hollow = dir.child("Hollow.app");
    JAGE_CHECK(file_at(zed + "/Contents/MacOS/zed") && file_at(zed + "/Contents/MacOS/cli") && ed::own_editor_program(zed + "/", program, error) && program == zed + "/Contents/MacOS/cli");
    JAGE_CHECK(file_at(nova + "/Contents/MacOS/Nova Main") && file_at(nova + "/Contents/MacOS/helper") && p::write_text(nova + "/Contents/Info.plist", "<plist><dict><key>CFBundleExecutable</key>\n\t<string>Nova Main</string></dict></plist>"));
    JAGE_CHECK(ed::own_editor_program(nova, program, error) && program == nova + "/Contents/MacOS/Nova Main");
    JAGE_CHECK(file_at(bare + "/Contents/MacOS/Bare") && file_at(bare + "/Contents/MacOS/helper") && ed::own_editor_program(bare, program, error) && program == bare + "/Contents/MacOS/Bare");
    JAGE_CHECK(file_at(only + "/Contents/MacOS/start") && ed::own_editor_program(only, program, error) && program == only + "/Contents/MacOS/start");
    JAGE_CHECK(p::create_directories(hollow + "/Contents") && refused(hollow, "holds no program"));
#endif
}

// What a terminal runs is a script of the launcher's: every argument in single quotes, where sh reads nothing.
JAGE_TEST(script_ide, a_terminals_script_quotes_every_argument) {
    const List args{"+call cursor(1, 2)", "/g/it's $(x) `y` \"z\".cs", "", "-rf"};
    JAGE_CHECK(ed::terminal_script("/bin/nvim", args, "/g/my game") ==
               "#!/bin/sh\nset -eu\nrm -f -- \"$0\"\ncd -- '/g/my game'\nbegan=$(date +%s)\ncode=0\n"
               "'/bin/nvim' '+call cursor(1, 2)' '/g/it'\\''s $(x) `y` \"z\".cs' '' '-rf' || code=$?\n"
               "if [ \"$code\" -ne 0 ] && [ $(($(date +%s) - began)) -le 5 ]; then echo \"$code\" > \"$0.failed\"; fi\nexit \"$code\"\n");
#if !defined(_WIN32) && !defined(__APPLE__)
    const jage::test::TempDir dir("own-terminal");
    ed::IdeSearch where;
    where.path = {dir.path()};
    ed::ToolTerminal t;
    std::string error;
    const auto found = [&](const char* name, const List& before) { return ed::find_terminal(where, t, error) && t.program == dir.child(name) && t.args == before; };
    JAGE_CHECK(!ed::find_terminal(where, t, error) && error.find("no terminal was found") != std::string::npos);
    JAGE_CHECK(file_at(dir.child("xterm")) && found("xterm", {"-e", "/bin/sh"}));
    JAGE_CHECK(file_at(dir.child("gnome-terminal")) && found("gnome-terminal", {"--", "/bin/sh"}));
    JAGE_CHECK(file_at(dir.child("x-terminal-emulator")) && found("x-terminal-emulator", {"-e", "/bin/sh"}));
    where.terminal = "wezterm";
    JAGE_CHECK(found("x-terminal-emulator", {"-e", "/bin/sh"}) && file_at(dir.child("wezterm")) && found("wezterm", {"start", "--", "/bin/sh"}));
    where.terminal = dir.child("my-term");
    JAGE_CHECK(file_at(where.terminal) && found("my-term", {"-e", "/bin/sh"}));
#endif
}

// The person's own window makes the choice, one undo step each; a client's call is refused also where it reaches the window's code.
JAGE_TEST(script_ide, a_choice_of_ones_own_program_is_checked_stored_and_undone_and_no_clients) {
    const jage::test::TempDir dir("own-choice");
    struct Env {
        std::string name, before;
        bool had = false;
        Env(const char* key, const std::string& value) : name(key) { had = p::get_env(name, before); JAGE_CHECK(p::set_env(name, value)); }
        ~Env() { if (had) (void)p::set_env(name, before); else (void)p::unset_env(name); }
        Env(const Env&) = delete;
        Env& operator=(const Env&) = delete;
    } prefs("JAGE_EDITOR_PREFS", dir.child("editor-preferences.json")), state("JAGE_EDITOR_STATE", dir.child("editor-state.json"));
#if defined(_WIN32)
    const std::string zed = dir.child("zed.exe"), nvim = dir.child("nvim.exe");
#else
    const std::string zed = dir.child("zed"), nvim = dir.child("nvim");
#endif
    JAGE_CHECK(file_at(zed) && file_at(nvim));
    ed::Session s;
    std::string error;
    {
        const jage::core::McpCallScope client;
        JAGE_CHECK(!ed::use_own_editor(s, {zed, {}, {}}, error) && !ed::choose_own_editor(s, zed, error) && error.find("which no client makes") != std::string::npos);
    }
    JAGE_CHECK(s.ide == "auto" && !p::exists(dir.child("editor-preferences.json")));
    JAGE_CHECK(!ed::use_own_editor(s, {dir.child("gone"), {}, {}}, error) && !ed::use_own_editor(s, {zed, "{file} \"", {}}, error) && !ed::use_own_editor(s, {zed, "{path}", {}}, error) && s.ide == "auto");
    // the form of the name is not stored, a line of the person's is, and it stays for another copy of the same editor alone
    JAGE_CHECK(ed::use_own_editor(s, {zed, "{project} {file}:{line}:{column}", false}, error) && s.ide == ed::kOwnEditor && (s.ide_search.own == ed::OwnEditor{zed, {}, {}}));
    JAGE_CHECK(ed::use_own_editor(s, {zed, "--wait {file}", true}, error) && (s.ide_search.own == ed::OwnEditor{zed, "--wait {file}", true}) && ed::own_editor_in_terminal(s.ide_search.own));
    JAGE_CHECK(ed::choose_own_editor(s, zed, error) && s.ide_search.own.arguments == "--wait {file}");
    JAGE_CHECK(ed::choose_own_editor(s, nvim, error) && (s.ide_search.own == ed::OwnEditor{nvim, {}, {}}) && ed::own_editor_in_terminal(s.ide_search.own));
    {
        const ed::Session next;
        JAGE_CHECK(next.ide == ed::kOwnEditor && next.ide_search.own.program == nvim);
    }
    JAGE_CHECK(s.undo().ok && s.ide_search.own.program == zed && s.undo().ok && s.ide_search.own.arguments.empty() && s.undo().ok && s.ide == "auto" && s.ide_search.own.program.empty());
}
