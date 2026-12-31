// Code editors: discovery by install location and PATH, the launch that opens a file with its project, script names.
#include "jage/editor/ide.hpp"
#include "jage/editor/tour.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <span>

#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/host.hpp"

namespace jage::editor {
namespace {

struct Place { std::string_view id, rel; };
#if defined(__APPLE__)
constexpr Place kPlaces[] = {
    {"vscode", "Visual Studio Code.app/Contents/Resources/app/bin/code"},
    {"cursor", "Cursor.app/Contents/Resources/app/bin/cursor"},
    {"rider", "Rider.app/Contents/MacOS/rider"},
    {"rider", "rider"},
    {"xcode", "Xcode.app/Contents/Developer/usr/bin/xed"},
    {"xcode", "Xcode-beta.app/Contents/Developer/usr/bin/xed"},
};
constexpr Place kPathNames[] = {{"vscode", "code"}, {"cursor", "cursor"}, {"rider", "rider"}};
#elif defined(_WIN32)
constexpr Place kPlaces[] = {
    {"vscode", "Programs/Microsoft VS Code/Code.exe"},
    {"vscode", "Microsoft VS Code/Code.exe"},
    {"cursor", "Programs/cursor/Cursor.exe"},
    {"rider", "Programs/Rider/bin/rider64.exe"},
    {"rider", "JetBrains/JetBrains Rider */bin/rider64.exe"},
    {"vs", "Microsoft Visual Studio/*/*/Common7/IDE/devenv.exe"},
};
// PATH holds VS Code's bin folder and Cursor's resources/app/bin with a .cmd script; the program is above it
constexpr Place kPathNames[] = {{"vscode", "../Code.exe"}, {"cursor", "../../../Cursor.exe"}, {"rider", "rider64.exe"}, {"vs", "devenv.exe"}};
#else
constexpr Place kPlaces[] = {
    {"vscode", "code/bin/code"},
    {"vscode", "code"},
    {"cursor", "cursor/bin/cursor"},
    {"rider", "rider/bin/rider.sh"},
    {"rider", "rider"},
};
constexpr Place kPathNames[] = {{"vscode", "code"}, {"cursor", "cursor"}, {"rider", "rider"}};
#endif

constexpr std::string_view kAutoOrder[] = {"vscode", "cursor", "rider", "vs", "xcode"};

bool program_file(const std::string& path) {
    const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // the user's own program, at a place this file lists
    return platform::exists(path) && !platform::is_directory(path);
}

// every existing path `pattern` names, a `*` in a part matching any folder name with that part's text around it
void expand(const std::string& base, std::string_view rest, std::vector<std::string>& out) {
    if (rest.empty()) { if (program_file(base)) out.push_back(base); return; }
    const std::size_t slash = rest.find('/');
    const std::string_view part = rest.substr(0, slash);
    const std::string_view tail = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    const std::size_t star = part.find('*');
    if (star == std::string_view::npos) { expand(platform::join(base, part), tail, out); return; }
    const std::string_view before = part.substr(0, star), after = part.substr(star + 1);
    std::vector<platform::FileInfo> entries;
    const platform::EngineRootAccess installed(platform::EngineRoot::Toolchain, base, false);
    if (!platform::list_directory(base, entries)) return;
    std::vector<std::string> names;
    for (const platform::FileInfo& e : entries)
        if (e.directory && e.name.size() >= before.size() + after.size() && e.name.starts_with(before) && e.name.ends_with(after)) names.push_back(e.name);
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return newer_folder(a, b); });
    for (const std::string& n : names) expand(platform::join(base, n), tail, out);
}

std::string first_program(const IdeSearch& where, std::string_view id) {
    for (const std::string& c : ide_candidates(where, id)) {
        const std::size_t star = c.find('*');
        if (star == std::string::npos) { if (program_file(c)) return c; continue; }
        const std::size_t cut = c.rfind('/', star);
        std::vector<std::string> found;
        if (cut != std::string::npos) expand(c.substr(0, cut), std::string_view(c).substr(cut + 1), found);
        if (!found.empty()) return found.front();
    }
    return {};
}

enum class Language : std::uint8_t { CSharp, Cpp, Other };
Language language_of(std::string_view file) {
    if (file.ends_with(".cs")) return Language::CSharp;
    for (const std::string_view e : {".cpp", ".cc", ".hpp", ".h", ".mm"}) if (file.ends_with(e)) return Language::Cpp;
    return Language::Other;
}

#if defined(_WIN32)
constexpr char kPathSeparator = ';';
#else
constexpr char kPathSeparator = ':';
#endif

std::string env(std::string_view name) { std::string v; return platform::get_env(name, v) ? v : std::string(); }

constexpr std::string_view kKeywords[] = {
    "abstract", "as", "base", "bool", "break", "byte", "case", "catch", "char", "checked", "class", "const", "continue", "decimal", "default", "delegate",
    "do", "double", "else", "enum", "event", "explicit", "extern", "false", "finally", "fixed", "float", "for", "foreach", "goto", "if", "implicit", "in",
    "int", "interface", "internal", "is", "lock", "long", "namespace", "new", "null", "object", "operator", "out", "override", "params", "private",
    "protected", "public", "readonly", "ref", "return", "sbyte", "sealed", "short", "sizeof", "stackalloc", "static", "string", "struct", "switch",
    "this", "throw", "true", "try", "typeof", "uint", "ulong", "unchecked", "unsafe", "ushort", "using", "virtual", "void", "volatile", "while",
    "alignas", "alignof", "auto", "concept", "consteval", "constexpr", "constinit", "decltype", "delete", "export", "friend", "inline", "mutable",
    "noexcept", "nullptr", "register", "requires", "signed", "static_assert", "template", "thread_local", "typedef", "typename", "union", "unsigned", "wchar_t",
};
constexpr std::string_view kScriptExtensions[] = {".cs", ".cpp", ".hpp", ".h", ".graph.json"};
// names a game script must not take: the namespaces and the core types of the C# surface (the rest comes from Jage.Runtime.xml)
constexpr std::string_view kEngineTypes[] = {"System", "Jage", "Microsoft", "Entity", "World", "Commands", "Chunk", "Query", "QueryBuilder", "SystemBuilder",
                                             "SystemContext", "ISystem", "IChunkSystem", "Simulation", "Log", "Assets", "Physics", "Input", "Scene", "Scenes",
                                             "Vec2", "Vec3", "Vec4", "Quat", "Color", "Mat4", "Component", "ComponentAttribute", "IGame", "GameSetup"};

constexpr ScriptKind kScriptKinds[] = {{"cs", "C# Script", "New cs"}, {"graph", "Script Graph", "New graph"}, {"cpp", "C++ Script", "New cpp"}};
}  // namespace

std::span<const ScriptKind> script_kinds(bool cpp) noexcept { return std::span<const ScriptKind>(kScriptKinds).first(cpp ? std::size(kScriptKinds) : std::size(kScriptKinds) - 1); }

bool engine_compiles_cpp() {
    const std::string share = share_path("engine.json");  // <engine>/share/jage/engine.json
    return share.empty() || platform::exists(platform::normalize(platform::join(platform::parent_path(share), "../../CMakeCache.txt")));
}

bool known_ide(std::string_view id) noexcept { return std::find(std::begin(kIdeChoices), std::end(kIdeChoices), id) != std::end(kIdeChoices); }

std::string_view ide_display_name(std::string_view id) noexcept {
    if (id == "vscode") return "Visual Studio Code";
    if (id == "cursor") return "Cursor";
    if (id == "rider") return "JetBrains Rider";
    if (id == "vs") return "Visual Studio";
    if (id == "xcode") return "Xcode";
    if (id == "system") return "System Default";
    if (id == kOwnEditor) return "Other Program";
    return "Automatic";
}

IdeSearch IdeSearch::of_this_machine() {
    IdeSearch s;
#if defined(__APPLE__)
    const std::string home = env("HOME");
    s.roots = {"/Applications"};
    if (!home.empty()) for (const char* r : {"Applications", "Library/Application Support/JetBrains/Toolbox/scripts"}) s.roots.push_back(platform::join(home, r));
    s.opener = "/usr/bin/open";
#elif defined(_WIN32)
    for (const char* v : {"LOCALAPPDATA", "ProgramFiles", "ProgramFiles(x86)"}) if (std::string r = env(v); !r.empty()) s.roots.push_back(std::move(r));
#else
    const std::string home = env("HOME");
    s.roots = {"/usr/share", "/opt", "/snap/bin"};
    if (!home.empty()) s.roots.push_back(platform::join(home, ".local/share/JetBrains/Toolbox/scripts"));
#endif
    s.path = search_path_folders(env("PATH"));
#if !defined(__APPLE__) && !defined(_WIN32)
    s.opener = "/usr/bin/xdg-open";
    if (!program_file(s.opener))
        for (const std::string& d : s.path) if (const std::string f = platform::join(d, "xdg-open"); program_file(f)) { s.opener = f; break; }
#endif
    s.env_choice = env("JAGE_IDE");
#if !defined(__APPLE__) && !defined(_WIN32)
    s.terminal = env("TERMINAL");
#endif
    return s;
}

std::vector<std::string> search_path_folders(std::string_view value) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at <= value.size();) {
        const std::size_t end = std::min(value.find(kPathSeparator, at), value.size());
        if (const std::string_view entry = value.substr(at, end - at); !entry.empty() && platform::is_absolute(entry)) out.emplace_back(entry);
        at = end + 1;
    }
    return out;
}

bool newer_folder(std::string_view a, std::string_view b) noexcept {
    // Visual Studio's year folders before its version folders (18 is VS 2026)
    const auto year = [](std::string_view n) -> std::string_view { return n == "2017" ? "15" : n == "2019" ? "16" : n == "2022" ? "17" : n; };
    a = year(a);
    b = year(b);
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (digit(a[i]) && digit(b[j])) {
            std::size_t ie = i, je = j;
            while (ie < a.size() && digit(a[ie])) ++ie;
            while (je < b.size() && digit(b[je])) ++je;
            std::string_view na = a.substr(i, ie - i), nb = b.substr(j, je - j);
            while (na.size() > 1 && na.front() == '0') na.remove_prefix(1);
            while (nb.size() > 1 && nb.front() == '0') nb.remove_prefix(1);
            if (na.size() != nb.size()) return na.size() > nb.size();
            if (na != nb) return na > nb;
            i = ie;
            j = je;
        } else {
            if (a[i] != b[j]) return a[i] > b[j];
            ++i;
            ++j;
        }
    }
    return a.size() - i > b.size() - j;
}

std::vector<std::string> ide_candidates(const IdeSearch& where, std::string_view id) {
    std::vector<std::string> out;
    for (const std::string& root : where.roots) for (const Place& p : kPlaces) if (p.id == id) out.push_back(platform::join(root, p.rel));
    for (const std::string& dir : where.path) for (const Place& p : kPathNames) if (p.id == id) out.push_back(platform::join(dir, p.rel));
    return out;
}

std::vector<IdeInstall> find_ides(const IdeSearch& where) {
    std::vector<IdeInstall> out;
    for (const std::string_view id : kAutoOrder)
        if (std::string program = first_program(where, id); !program.empty()) out.push_back({std::string(id), std::string(ide_display_name(id)), std::move(program)});
    return out;
}

namespace {
// what each known editor takes to open `f` with its project
void known_arguments(std::string_view id, const std::string& root, const std::string& proj, const std::string& f, int line, int column, bool reuse, std::vector<std::string>& args) {
    const std::string n = std::to_string(std::max(line, 1));
    if (id == "vscode" || id == "cursor") {
        if (!root.empty()) args.push_back(root);
        args.insert(args.end(), {"--goto", f + ":" + n + (column > 0 ? ":" + std::to_string(column) : std::string())});
    } else if (id == "rider") {
        if (!proj.empty() || !root.empty()) args.push_back(proj.empty() ? root : proj);
        args.insert(args.end(), {"--line", n});
        if (column > 0) args.insert(args.end(), {"--column", std::to_string(column)});
        args.push_back(f);
    } else if (id == "vs") {
        const std::string target = proj.empty() ? root : proj;
        if (target.empty() || reuse) args = {"/Edit", f};
        else args = {target, "/Command", "File.OpenFile " + (f.find(' ') == std::string::npos ? f : "\"" + f + "\"")};
    } else {
        args = {"-l", n, f};
    }
}
}  // namespace

bool ide_launch(std::string_view choice, const IdeSearch& where, std::string_view project, std::string_view project_file, std::string_view file, int line,
                IdeLaunch& out, std::string& error, bool reuse, int column) {
    out = IdeLaunch{};
    const std::string f(file), root(project), proj(project_file);
    if (choice == kOwnEditor) {
        const EditorForm form = editor_form(where.own.program);
        out.own = true;
        out.ide = form.ide.empty() ? kOwnEditor : form.ide;
        out.name = form.name;
        if (!own_editor_program(where.own.program, out.program, error)) return false;
        if (where.own.arguments.empty() && !form.ide.empty()) known_arguments(form.ide, root, proj, f, line, column, reuse, out.args);
        else if (!fill_argument_line(where.own.arguments.empty() ? form.arguments : std::string_view(where.own.arguments), {root, f, line, column}, out.args, error)) return false;
        return !where.own.terminal.value_or(form.terminal) || find_terminal(where, out.terminal.emplace(), error);
    }
    if (!known_ide(choice)) { error = "unknown code editor " + std::string(choice) + " (auto, vscode, cursor, rider, vs, xcode, system)"; return false; }
    std::string id(choice);
    if (id == "auto" && known_ide(where.env_choice) && where.env_choice != "auto") id = where.env_choice;
    if (id == "auto") {
        id = "system";
        for (const std::string_view c : kAutoOrder) {
            if (c == "xcode" && language_of(f) == Language::CSharp) continue;
            if (!first_program(where, c).empty()) { id = std::string(c); break; }
        }
    }
    out.ide = id;
    out.name = std::string(ide_display_name(id));
    if (id == "system") {
        out.default_app = where.opener.empty();
        out.program = where.opener;
        out.args = {f};
        return true;
    }
    out.program = first_program(where, id);
    if (out.program.empty()) {
        error = out.name + " is not installed: no program at its install locations or on PATH";
        return false;
    }
    known_arguments(id, root, proj, f, line, column, reuse, out.args);
    return true;
}

std::string script_name_error(std::string_view name) {
    const auto word = [](char c) { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (name.empty() || name.size() > 64 || (name[0] >= '0' && name[0] <= '9') || !std::all_of(name.begin(), name.end(), word))
        return "a script name is an identifier: a letter or _, then letters, digits or _, at most 64";
    if (std::find(std::begin(kKeywords), std::end(kKeywords), name) != std::end(kKeywords)) return std::string(name) + " is a keyword of C# or C++";
    return {};
}

namespace {
// Every type the engine's C# documentation names; the file is read once.
const std::set<std::string, std::less<>>& documented_type_names() {
    static const std::set<std::string, std::less<>> names = [] {
        std::set<std::string, std::less<>> s;
        scripting::Toolchain tc;
        std::string unused, xml;
        if (scripting::find_csharp(tc, unused) && platform::read_text(platform::join(tc.csharp, "Jage.Runtime.xml"), xml))
            for (std::size_t at = xml.find("name=\"T:"); at != std::string::npos; at = xml.find("name=\"T:", at + 1)) {
                const std::size_t end = xml.find('"', at + 8);
                if (end == std::string::npos) break;
                std::string full = xml.substr(at + 8, end - at - 8);
                if (const std::size_t tick = full.find('`'); tick != std::string::npos) full.resize(tick);
                s.emplace(full.substr(full.rfind('.') + 1));
            }
        return s;
    }();
    return names;
}
}  // namespace

ScriptNames read_script_names(std::string_view source_folder) {
    (void)documented_type_names();
    ScriptNames out;
    const std::function<void(const std::string&, int)> walk = [&](const std::string& dir, int depth) {
        std::vector<platform::FileInfo> entries;
        if (depth > 8 || !platform::list_directory(dir, entries)) return;
        for (const platform::FileInfo& e : entries) {
            std::string full = platform::join(dir, e.name);
            if (e.directory) { if (e.name != "bin" && e.name != "obj" && !e.name.starts_with('.')) walk(full, depth + 1); continue; }
            if (std::ranges::none_of(kScriptExtensions, [&](std::string_view x) { return e.name.ends_with(x); })) continue;
            std::string text;
            ScriptNames::File file{std::move(full), e.name, {}};
            if (!e.name.ends_with(".graph.json") && platform::read_text(file.path, text)) file.types = declared_types(text);
            out.files.push_back(std::move(file));
        }
    };
    walk(std::string(source_folder), 0);
    return out;
}

std::string script_name_clash(std::string_view name, const ScriptNames& scripts, const std::set<std::string, std::less<>>& engine_types) {
    const std::string n(name), system = n + "System";
    if (engine_types.contains(n) || engine_types.contains(system))
        return (engine_types.contains(n) ? n : system) + " is a type of JAGE Engine: a script that declares it hides the engine's in every script";
    for (const ScriptNames::File& f : scripts.files) {
        for (const std::string_view x : kScriptExtensions) if (f.name == n + std::string(x)) return "a script named " + n + " exists: " + f.path;
        for (const std::string& declared : f.types)
            if (declared == n || declared == system) return f.path + " declares " + declared + " already: the new script would declare it twice";
    }
    return {};
}
std::string script_name_clash(std::string_view name, std::string_view source_folder, const std::set<std::string, std::less<>>& engine_types) {
    return script_name_clash(name, read_script_names(source_folder), engine_types);
}

std::string free_script_name(const ScriptNames& scripts, std::string_view base) {
    for (int i = 1;; ++i) {
        const std::string name = i == 1 ? std::string(base) : std::string(base) + std::to_string(i);
        if (script_name_clash(name, scripts, engine_type_names()).empty()) return name;
    }
}
std::string free_script_name(std::string_view source_folder, std::string_view base) { return free_script_name(read_script_names(source_folder), base); }

std::vector<std::string> declared_types(std::string_view source) {
    std::vector<std::string> out;
    const auto word = [](char c) { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    for (const std::string_view kw : {"class", "struct", "interface", "enum", "record"}) {
        for (std::size_t at = source.find(kw); at != std::string_view::npos; at = source.find(kw, at + kw.size())) {
            if ((at > 0 && word(source[at - 1])) || at + kw.size() >= source.size() || (source[at + kw.size()] != ' ' && source[at + kw.size()] != '\t')) continue;
            std::size_t b = at + kw.size();
            while (b < source.size() && (source[b] == ' ' || source[b] == '\t')) ++b;
            std::size_t e = b;
            while (e < source.size() && word(source[e])) ++e;
            if (e > b && !(source[b] >= '0' && source[b] <= '9')) out.emplace_back(source.substr(b, e - b));
        }
    }
    return out;
}

const std::set<std::string, std::less<>>& engine_type_names() {
    static const std::set<std::string, std::less<>> names = [] {
        std::set<std::string, std::less<>> s(std::begin(kEngineTypes), std::end(kEngineTypes));
        for (const schema::Type* t : schema::types()) s.emplace(t->name);
        s.insert(documented_type_names().begin(), documented_type_names().end());
        return s;
    }();
    return names;
}

}  // namespace jage::editor
